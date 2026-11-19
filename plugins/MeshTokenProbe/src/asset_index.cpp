#include "asset_index.h"

#include <HookUtils.h>
#include <safetyhook.hpp>

#include "config.h"
#include "d3d12_texture.h"

namespace {

// ---- entry points --------------------------------------------------------
// Signatures are the ones LooseFileLoader uses on this game; the rvas are only a fallback
// and 0 means "signature only" (a wrong rva would silently point into the headers).
constexpr uintptr_t kRvaGetResIdByFileKtid = 0x0773EAC;
constexpr uintptr_t kRvaGetResItemById = 0x09CF148;

constexpr const char* kSigGetResIdByFileKtid = "E8 ? ? ? ? 8B D0 48 8B CB E8 ? ? ? ? BB";
constexpr const char* kSigGetResItemById = "E8 ? ? ? ? 49 8B 95 ? ? ? ? 4C 8B C0 E8";
constexpr const char* kSigRegisterAssetHandler =
    "E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? 83 65 ? 00 48 8D 15";

// Layout, from LooseFileLoader/include/Common.h:
//   ArchiveManager  +0x210 -> AssetManager
//   AssetManager    +0x008 -> AssetIdManager (the `this` of the two lookups)
//   GameAsset       +0x010 -> created runtime object
constexpr uintptr_t kArchiveAssetManager = 0x210;
constexpr uintptr_t kAssetManagerIdManager = 0x08;
constexpr uintptr_t kGameAssetObject = 0x10;

using FnGetResIdByFileKtid = uint32_t (*)(void* self, uint32_t fileKtid);
using FnGetResItemById = void* (*)(void* self, uint32_t resId);
using FnRegisterAssetHandler = bool (*)(void* archiveManager, uint32_t assetHash,
                                        void* assetHandler);

FnGetResIdByFileKtid g_getResIdByFileKtid = nullptr;
FnGetResItemById g_getResItemById = nullptr;

FnRegisterAssetHandler g_origRegisterAssetHandler = nullptr;
SafetyHookInline g_hookRegisterAssetHandler;
bool g_hookInstalled = false;

std::atomic<uintptr_t> g_archiveManager{0};
std::atomic<bool> g_pending{false};

// hash -> asset handler, filled by the RegisterAssetHandler hook. A hash always lands in
// the same slot, so two threads writing the same hash write the same value and no lock is
// needed; the reader treats "the slot still holds my hash" as valid.
constexpr uint32_t kHandlerSlots = 16384;  // 4x the assets a level registers, so probing is short
struct HandlerEntry {
  std::atomic<uint32_t> hash{0};
  std::atomic<uintptr_t> handler{0};
  std::atomic<uint64_t> tick{0};
};
HandlerEntry g_handlers[kHandlerSlots];
std::atomic<uint32_t> g_handlerCount{0};

// ---- safety helpers ------------------------------------------------------

bool Readable(const void* address, size_t size) {
  if (address == nullptr) return false;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(address, &info, sizeof(info)) == 0) return false;
  if (info.State != MEM_COMMIT) return false;
  const DWORD protect = info.Protect & 0xFF;
  if (protect == PAGE_NOACCESS || protect == PAGE_EXECUTE) return false;
  const uintptr_t begin = reinterpret_cast<uintptr_t>(address);
  const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
  return begin + size <= end;
}

template <class T>
T Read(uintptr_t address, T fallback = T{}) {
  if (!Readable(reinterpret_cast<const void*>(address), sizeof(T))) return fallback;
  T value{};
  std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
  return value;
}

struct ModuleRange {
  uintptr_t start = 0;
  uintptr_t end = 0;
};
ModuleRange g_d3d12;

ModuleRange FindModule(const wchar_t* name) {
  ModuleRange range;
  const HMODULE module = GetModuleHandleW(name);
  if (module == nullptr) return range;
  const auto info = HookUtils::GetModuleSize(module);
  if (!info.has_value()) return range;
  range.start = reinterpret_cast<uintptr_t>(module);
  range.end = range.start + *info;
  return range;
}

bool IsD3D12Object(uintptr_t address) {
  if (g_d3d12.start == 0) return false;
  return address >= g_d3d12.start && address < g_d3d12.end;
}

// Walks one object's bytes and reports every pointer that leads to a D3D12 object. That is
// how a texture's ID3D12Resource is located without knowing the class layout; nothing is
// dereferenced beyond the vtable check.
void ReportD3D12Pointers(const char* label, uintptr_t object, size_t span) {
  // One readability probe for the whole window: this used to call VirtualQuery per field,
  // i.e. ~64 syscalls per object, on the replay thread.
  if (!Readable(reinterpret_cast<const void*>(object), span)) return;
  for (uintptr_t offset = 0; offset + sizeof(uintptr_t) <= span; offset += sizeof(uintptr_t)) {
    uintptr_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(object + offset), sizeof(value));
    if (value == 0) continue;
    const uintptr_t vtable = Read<uintptr_t>(value);
    if (!IsD3D12Object(vtable)) continue;
    _MESSAGE("%s: %s +0x%02X -> 0x%llX (d3d12 vtable 0x%llX)", kPluginName, label,
             static_cast<unsigned>(offset), static_cast<unsigned long long>(value),
             static_cast<unsigned long long>(vtable));
  }
}

// Linear probing. Plain 'hash % slots' silently dropped an entry whenever two hashes
// landed in the same slot, and with 2158 registrations in 4096 slots that was most of them
// (the log showed 2158 handlers seen but none of the requested hashes found).
HandlerEntry* SlotFor(uint32_t hash, bool forInsert) {
  uint32_t slot = hash % kHandlerSlots;
  for (uint32_t probe = 0; probe < 32; ++probe) {
    HandlerEntry& entry = g_handlers[slot];
    const uint32_t stored = entry.hash.load(std::memory_order_acquire);
    if (stored == hash) return &entry;
    if (stored == 0 && forInsert) return &entry;
    if (stored == 0) return nullptr;
    slot = (slot + 1) % kHandlerSlots;
  }
  return nullptr;
}

uint64_t HandlerTick(uint32_t hash) {
  HandlerEntry* entry = SlotFor(hash, false);
  if (entry == nullptr) return 0;
  return entry->tick.load(std::memory_order_acquire);
}

uintptr_t FindHandler(uint32_t hash) {
  HandlerEntry* entry = SlotFor(hash, false);
  if (entry == nullptr) return 0;
  return entry->handler.load(std::memory_order_acquire);
}

bool HookRegisterAssetHandler(void* archiveManager, uint32_t assetHash, void* assetHandler) {
  if (archiveManager != nullptr) {
    g_archiveManager.store(reinterpret_cast<uintptr_t>(archiveManager), std::memory_order_release);
  }
  if (assetHash != 0 && assetHandler != nullptr) {
    HandlerEntry* entry = SlotFor(assetHash, true);
    if (entry != nullptr) {
      entry->handler.store(reinterpret_cast<uintptr_t>(assetHandler), std::memory_order_release);
      entry->tick.store(GetTickCount64(), std::memory_order_release);
      entry->hash.store(assetHash, std::memory_order_release);
      g_handlerCount.fetch_add(1, std::memory_order_relaxed);
    }
  }
  return g_origRegisterAssetHandler(archiveManager, assetHash, assetHandler);
}

// ---- file watch ----------------------------------------------------------
// A g1ts file is named after the asset hash it holds, so opening it names the asset that is
// about to be turned into a GPU texture. The registration table cannot do this (the game
// registers type handlers there, not per-asset entries), and the content hash did not match
// either, so the file name is the one place the hash is still visible at load time.
constexpr uint32_t kRecentFiles = 8;
struct RecentFile {
  std::atomic<uint32_t> hash{0};
  std::atomic<uint64_t> tick{0};
  std::atomic<bool> claimed{false};
};
RecentFile g_recentFiles[kRecentFiles];
std::atomic<uint32_t> g_recentIndex{0};
std::atomic<bool> g_fileWatchInstalled{false};

using FnCreateFileW = void* (*)(const wchar_t* path, uint32_t access, uint32_t share, void* sa,
                                uint32_t disposition, uint32_t flags, void* templateFile);
FnCreateFileW g_origCreateFileW = nullptr;

// "0x1A2B3C4D.g1ts" -> 0x1A2B3C4D
uint32_t HashFromFileName(const wchar_t* path) {
  if (path == nullptr) return 0;
  const wchar_t* name = path;
  for (const wchar_t* p = path; *p != 0; ++p) {
    if (*p == L'\\' || *p == L'/') name = p + 1;
  }
  if (name[0] != L'0' || (name[1] != L'x' && name[1] != L'X')) return 0;
  uint32_t value = 0;
  uint32_t digits = 0;
  for (const wchar_t* p = name + 2; digits < 8; ++p, ++digits) {
    const wchar_t c = *p;
    uint32_t nibble = 0;
    if (c >= L'0' && c <= L'9') nibble = static_cast<uint32_t>(c - L'0');
    else if (c >= L'a' && c <= L'f') nibble = static_cast<uint32_t>(c - L'a' + 10);
    else if (c >= L'A' && c <= L'F') nibble = static_cast<uint32_t>(c - L'A' + 10);
    else break;
    value = (value << 4) | nibble;
  }
  if (digits != 8) return 0;
  // Only asset containers matter; a .dds or .ini next to them is not interesting.
  const wchar_t* dot = name + 2 + digits;
  if (*dot != L'.') return 0;
  return value;
}

void* HookCreateFileW(const wchar_t* path, uint32_t access, uint32_t share, void* sa,
                      uint32_t disposition, uint32_t flags, void* templateFile) {
  const uint32_t hash = HashFromFileName(path);
  if (hash != 0) {
    const uint32_t slot = g_recentIndex.fetch_add(1, std::memory_order_relaxed) % kRecentFiles;
    RecentFile& entry = g_recentFiles[slot];
    entry.hash.store(hash, std::memory_order_release);
    entry.tick.store(GetTickCount64(), std::memory_order_release);
    entry.claimed.store(false, std::memory_order_release);
  }
  return g_origCreateFileW(path, access, share, sa, disposition, flags, templateFile);
}

}  // namespace

void InstallFileWatch() {
  if (g_fileWatchInstalled.exchange(true, std::memory_order_acq_rel)) return;
  const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
  if (kernel == nullptr) return;
  void* target = reinterpret_cast<void*>(GetProcAddress(kernel, "CreateFileW"));
  if (target == nullptr) return;
  SafetyHookInline hook = safetyhook::create_inline(target,
                                                    reinterpret_cast<void*>(&HookCreateFileW));
  if (hook) {
    g_origCreateFileW = reinterpret_cast<FnCreateFileW>(hook.trampoline().address());
    _MESSAGE("%s: file watch installed (CreateFileW=%p)", kPluginName, target);
  } else {
    _MESSAGE("%s: file watch failed to install", kPluginName);
  }
}

uint32_t ClaimAssetHashForTexture() {
  const uint64_t now = GetTickCount64();
  uint32_t best = 0;
  uint64_t bestTick = 0;
  for (uint32_t i = 0; i < kRecentFiles; ++i) {
    RecentFile& entry = g_recentFiles[i];
    if (entry.hash.load(std::memory_order_acquire) == 0) continue;
    if (entry.claimed.load(std::memory_order_acquire)) continue;
    const uint64_t tick = entry.tick.load(std::memory_order_acquire);
    if (tick + 2000 < now) continue;
    if (tick > bestTick) {
      bestTick = tick;
      best = entry.hash.load(std::memory_order_acquire);
    }
  }
  if (best == 0) return 0;
  // Claim it, so a burst of textures after one file does not all take the same hash.
  for (uint32_t i = 0; i < kRecentFiles; ++i) {
    RecentFile& entry = g_recentFiles[i];
    if (entry.hash.load(std::memory_order_acquire) == best) {
      entry.claimed.store(true, std::memory_order_release);
      break;
    }
  }
  return best;
}

void InstallAssetIndex() {
  g_d3d12 = FindModule(L"D3D12Core.dll");
  _MESSAGE("%s: D3D12Core range 0x%llX..0x%llX", kPluginName,
           static_cast<unsigned long long>(g_d3d12.start),
           static_cast<unsigned long long>(g_d3d12.end));

  const uintptr_t getResId =
      ResolveCall(kRvaGetResIdByFileKtid, kSigGetResIdByFileKtid, "GetResIdByFileKtid");
  if (getResId != 0) g_getResIdByFileKtid = reinterpret_cast<FnGetResIdByFileKtid>(getResId);

  const uintptr_t getItem = ResolveCall(kRvaGetResItemById, kSigGetResItemById, "GetResItemById");
  if (getItem != 0) g_getResItemById = reinterpret_cast<FnGetResItemById>(getItem);

  // The handler registration is the only place the engine hands out both the hash and the
  // object it created for it, and its first argument is the ArchiveManager - which saves
  // resolving the GameManager global (that rva is stale on this build).
  const uintptr_t registerHandler =
      ResolveCall(0, kSigRegisterAssetHandler, "RegisterAssetHandler");
  if (registerHandler != 0) {
    g_hookRegisterAssetHandler =
        safetyhook::create_inline(reinterpret_cast<void*>(registerHandler),
                                  reinterpret_cast<void*>(&HookRegisterAssetHandler));
    if (g_hookRegisterAssetHandler) {
      g_origRegisterAssetHandler =
          reinterpret_cast<FnRegisterAssetHandler>(g_hookRegisterAssetHandler.trampoline().address());
      g_hookInstalled = true;
    }
  }

  _MESSAGE("%s: asset index - GetResIdByFileKtid=%s GetResItemById=%s registerHook=%s", kPluginName,
           g_getResIdByFileKtid ? "yes" : "no", g_getResItemById ? "yes" : "no",
           g_hookInstalled ? "yes" : "no");
}

void RequestAssetLookup() {
  g_pending.store(true, std::memory_order_release);
}

void RunPendingAssetLookup() {
  if (!g_pending.exchange(false, std::memory_order_acq_rel)) return;

  try {
    const uintptr_t archive = g_archiveManager.load(std::memory_order_acquire);
    _MESSAGE("%s: asset lookup - %u handlers seen, ArchiveManager=0x%llX", kPluginName,
             g_handlerCount.load(std::memory_order_relaxed),
             static_cast<unsigned long long>(archive));

    for (const uint32_t hash : g_config.textureHashes) {
      // Pair the asset registration with the textures created right after it. A streaming
      // texture is created by the loader that just registered it, so the first plausible
      // texture after the registration tick is the one belonging to this hash.
      const uint64_t registered = HandlerTick(hash);
      uint32_t shown = 0;
      if (registered == 0) {
        _MESSAGE("%s: pair 0x%08X - no registration seen (hook installed after it loaded?)",
                 kPluginName, hash);
      }
      for (uint32_t i = 0; i < TextureInventoryCount() && shown < 10; ++i) {
        TextureInfo info;
        if (!GetTextureInfo(i, &info)) continue;
        if (registered == 0) continue;
        if (info.tick + 2000 < registered || info.tick > registered + 20000) continue;
        _MESSAGE("%s: pair 0x%08X (asset at t=%llu) -> tex %u 0x%llX %ux%u fmt %u mips %u t=%llu dt=%lld",
                 kPluginName, hash, static_cast<unsigned long long>(registered), i,
                 static_cast<unsigned long long>(info.resource), info.width, info.height,
                 info.format, info.mips, static_cast<unsigned long long>(info.tick),
                 static_cast<long long>(static_cast<int64_t>(info.tick) -
                                        static_cast<int64_t>(registered)));
        ++shown;
      }

      const uintptr_t handler = FindHandler(hash);
      if (handler != 0) {
        _MESSAGE("%s: asset 0x%08X -> handler=0x%llX", kPluginName, hash,
                 static_cast<unsigned long long>(handler));
        ReportD3D12Pointers("handler", handler, 0x200);
      }

      if (archive == 0 || g_getResIdByFileKtid == nullptr || g_getResItemById == nullptr) continue;
      const uintptr_t idManager = archive + kArchiveAssetManager + kAssetManagerIdManager;
      // Timed, because the whole lookup runs on the replay thread: if one of these engine
      // calls blocks, the game freezes and the log has to say which stage it was.
      const uint64_t t0 = GetTickCount64();
      const uint32_t resId = g_getResIdByFileKtid(reinterpret_cast<void*>(idManager), hash);
      const uint64_t t1 = GetTickCount64();
      if (resId == 0) {
        if (handler == 0) _MESSAGE("%s: asset 0x%08X - not loaded", kPluginName, hash);
        continue;
      }
      const uintptr_t asset = reinterpret_cast<uintptr_t>(
          g_getResItemById(reinterpret_cast<void*>(idManager), resId));
      const uint64_t t2 = GetTickCount64();
      if (asset == 0) continue;
      const uintptr_t object = Read<uintptr_t>(asset + kGameAssetObject);
      _MESSAGE("%s: asset 0x%08X -> resId 0x%X item=0x%llX object=0x%llX (resId %llu ms, item %llu ms)",
               kPluginName, hash, resId, static_cast<unsigned long long>(asset),
               static_cast<unsigned long long>(object),
               static_cast<unsigned long long>(t1 - t0),
               static_cast<unsigned long long>(t2 - t1));
      if (object != 0) ReportD3D12Pointers("asset object", object, 0x200);
    }
  } catch (...) {
    _MESSAGE("%s: asset lookup raised - engine call aborted", kPluginName);
  }
}
