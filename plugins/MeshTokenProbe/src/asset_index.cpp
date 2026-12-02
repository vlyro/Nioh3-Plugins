#include "asset_index.h"

#include <HookUtils.h>
#include <safetyhook.hpp>

#include <algorithm>
#include <mutex>

#include "config.h"
#include "d3d12_texture.h"
#include "diagnostics.h"
#include "mesh_asset.h"
#include "mesh_mods.h"
#include "runtime_texture.h"
#include "texture_replace.h"

#ifdef NIOH3_MOD_LOADER
#include "model_identity.h"
#include "resource_export.h"
#endif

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
std::atomic<bool> g_initialLookupPending{true};
uint64_t g_nextInitialLookup = 0;
uint64_t g_nextLazyLookup = 0;
uint64_t g_nextGeometryWatch = 0;

struct MeshCacheEntry {
  uint32_t hash = 0;
  uintptr_t asset = 0;
  uintptr_t object = 0;
  uint64_t signature = 0;
  std::vector<MeshAssetPart> parts;
};

MeshCacheEntry g_meshCache[128];
struct ModelWorkItem {
  uint32_t hash = 0;
  uintptr_t asset = 0;
};
std::mutex g_textureWorkMutex;
std::vector<ModelWorkItem> g_modelWork;
std::vector<RuntimeTextureAsset> g_textureWork;
bool g_textureWorkLazy = false;
std::atomic<bool> g_textureWorkPending{false};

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

constexpr uint32_t kAssetActivitySlots = 256;
struct AssetActivityEntry {
  std::atomic<uint32_t> hash{0};
  std::atomic<uint64_t> tick{0};
};
AssetActivityEntry g_assetActivity[kAssetActivitySlots];

void NoteAssetActivity(uint32_t hash) {
  auto& entry = g_assetActivity[hash % kAssetActivitySlots];
  entry.tick.store(GetTickCount64(), std::memory_order_release);
  entry.hash.store(hash, std::memory_order_release);
}

uint64_t AssetActivityTick(uint32_t hash) {
  const auto& entry = g_assetActivity[hash % kAssetActivitySlots];
  return entry.hash.load(std::memory_order_acquire) == hash
             ? entry.tick.load(std::memory_order_acquire)
             : 0;
}

struct AssetCacheEntry {
  uint32_t hash = 0;
  uintptr_t asset = 0;
  uintptr_t object = 0;
  uint64_t activity = 0;
};

AssetCacheEntry g_assetCache[128];

bool FindCachedAsset(uint32_t hash, uintptr_t& asset) {
  for (const auto& entry : g_assetCache) {
    if (entry.hash != hash) continue;
    if (entry.asset == 0) {
      asset = 0;
      return AssetActivityTick(hash) <= entry.activity;
    }
    if (AssetActivityTick(hash) > entry.activity) return false;
    asset = entry.asset;
    return true;
  }
  return false;
}

void RememberAsset(uint32_t hash, uintptr_t asset) {
  for (auto& entry : g_assetCache) {
    if (entry.hash == hash) {
      entry.asset = asset;
      entry.object = Read<uintptr_t>(asset + kGameAssetObject);
      entry.activity = AssetActivityTick(hash);
      return;
    }
  }
  for (auto& entry : g_assetCache) {
    if (entry.hash == 0) {
      entry.hash = hash;
      entry.asset = asset;
      entry.object = Read<uintptr_t>(asset + kGameAssetObject);
      entry.activity = AssetActivityTick(hash);
      return;
    }
  }
}

void RememberMissingAsset(uint32_t hash) {
  for (auto& entry : g_assetCache) {
    if (entry.hash == hash) {
      entry.asset = 0;
      entry.object = 0;
      entry.activity = AssetActivityTick(hash);
      return;
    }
  }
  for (auto& entry : g_assetCache) {
    if (entry.hash == 0) {
      entry.hash = hash;
      entry.asset = 0;
      entry.object = 0;
      entry.activity = AssetActivityTick(hash);
      return;
    }
  }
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
    NoteAssetActivity(hash);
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

namespace {

bool InitialLookupReady(const std::vector<uint32_t>& hashes,
                        const std::vector<uint32_t>& modelHashes, uintptr_t archive) {
  const uint64_t now = GetTickCount64();
  if (archive == 0 || g_getResIdByFileKtid == nullptr || g_getResItemById == nullptr ||
      now < g_nextInitialLookup) return false;
  g_nextInitialLookup = now + 1000;
  const uintptr_t idManager = archive + kArchiveAssetManager + kAssetManagerIdManager;
  auto findAsset = [&](uint32_t hash) {
    const uint32_t resId = g_getResIdByFileKtid(reinterpret_cast<void*>(idManager), hash);
    return resId == 0 ? uintptr_t{0}
                      : reinterpret_cast<uintptr_t>(
                          g_getResItemById(reinterpret_cast<void*>(idManager), resId));
  };

  if (!modelHashes.empty()) {
    std::vector<MeshAssetPart> parts;
    for (const uint32_t hash : modelHashes) {
      const uintptr_t asset = findAsset(hash);
      if (asset != 0 && ReadMeshAsset(asset, parts) == MeshAssetStatus::kReady) return true;
    }
  } else {
    for (const uint32_t hash : hashes) {
      const uintptr_t asset = findAsset(hash);
      if (asset != 0 && Read<uintptr_t>(asset + kGameAssetObject) != 0) return true;
    }
  }
  static bool loggedWaiting = false;
  if (!loggedWaiting) {
    _MESSAGE("%s: startup mod lookup is waiting for loaded assets", kPluginName);
    loggedWaiting = true;
  }
  return false;
}

}  // namespace

void RequestAssetLookup() {
  g_pending.store(true, std::memory_order_release);
}

void RunPendingAssetLookup() {
  const bool manual = g_pending.exchange(false, std::memory_order_acq_rel);
#ifdef NIOH3_MOD_LOADER
  const bool exporting = AssetExportPending();
#else
  const bool exporting = false;
#endif
  const bool startup = g_initialLookupPending.load(std::memory_order_acquire);
  bool lazyOnly = false;
  bool watchAll = false;
  std::vector<uint32_t> lazyModels;
  if (!manual && !startup) {
    const uint64_t now = GetTickCount64();
    if (now < g_nextLazyLookup) return;
    g_nextLazyLookup = now + 1000;
    if (now >= g_nextGeometryWatch) {
      watchAll = true;
      g_nextGeometryWatch = now + 2000;
      AppendMeshModModelHashes(lazyModels);
    } else {
      AppendPendingMeshModModelHashes(lazyModels);
    }
    if (lazyModels.empty() && !watchAll) return;
    lazyOnly = true;
  }
  RefreshDiagnosticModules();

  try {
    if (g_d3d12.start == 0) g_d3d12 = FindModule(L"D3D12Core.dll");
    const uintptr_t archive = g_archiveManager.load(std::memory_order_acquire);
    if (lazyOnly && archive == 0) return;

    std::vector<uint32_t> modelHashes;
    if (lazyOnly) {
      modelHashes = std::move(lazyModels);
    } else {
      AppendMeshModModelHashes(modelHashes);
#ifdef NIOH3_MOD_LOADER
      if (exporting) {
        modelHashes.insert(modelHashes.end(), g_config.exportModelHashes.begin(),
                           g_config.exportModelHashes.end());
      }
#endif
    }
    std::sort(modelHashes.begin(), modelHashes.end());
    modelHashes.erase(std::unique(modelHashes.begin(), modelHashes.end()), modelHashes.end());

    std::vector<uint32_t> hashes;
    if (lazyOnly) {
      hashes = modelHashes;
      if (watchAll) AppendMeshModTextureHashes(hashes);
    } else {
      hashes = g_config.textureHashes;
      AppendMeshModTextureHashes(hashes);
#ifdef NIOH3_MOD_LOADER
      if (exporting) {
        hashes.insert(hashes.end(), g_config.exportTextureHashes.begin(),
                      g_config.exportTextureHashes.end());
      }
#endif
      hashes.insert(hashes.end(), modelHashes.begin(), modelHashes.end());
    }
    std::sort(hashes.begin(), hashes.end());
    hashes.erase(std::unique(hashes.begin(), hashes.end()), hashes.end());
    if (hashes.empty()) {
      g_initialLookupPending.store(false, std::memory_order_release);
      return;
    }
    if (manual) {
      g_initialLookupPending.store(false, std::memory_order_release);
    } else if (startup) {
      if (!InitialLookupReady(hashes, modelHashes, archive)) return;
      g_initialLookupPending.store(false, std::memory_order_release);
      DiagnosticCheckpoint("startup-lookup.begin");
      _MESSAGE("%s: startup mod lookup triggered", kPluginName);
    } else {
      DiagnosticCheckpoint("lazy-lookup.begin", 0, hashes.size());
      _MESSAGE("%s: lazy model lookup triggered for %zu asset(s)", kPluginName, hashes.size());
    }
    DiagnosticCheckpoint("asset-lookup.begin");
    _MESSAGE("%s: asset lookup - %u handlers seen, ArchiveManager=0x%llX, D3D12Core=0x%llX..0x%llX",
             kPluginName, g_handlerCount.load(std::memory_order_relaxed),
             static_cast<unsigned long long>(archive),
             static_cast<unsigned long long>(g_d3d12.start),
             static_cast<unsigned long long>(g_d3d12.end));

    std::vector<ModelWorkItem> modelWork;
    std::vector<RuntimeTextureAsset> runtimeTextures;
    modelWork.reserve(hashes.size());
    runtimeTextures.reserve(hashes.size());
    auto lookupCheckpoint = [&](const char* phase, uint32_t hash, uintptr_t detail = 0) {
      if (!manual) DiagnosticStage(phase, hash, detail);
      else DiagnosticCheckpoint(phase, hash, detail);
    };

    size_t cacheHits = 0;
    const uint64_t lookupStarted = GetTickCount64();
    for (const uint32_t hash : hashes) {
      const bool isModel = std::binary_search(modelHashes.begin(), modelHashes.end(), hash);
      if ((lazyOnly || manual) && !exporting) {
        uintptr_t cachedAsset = 0;
        if (FindCachedAsset(hash, cachedAsset)) {
          ++cacheHits;
          if (cachedAsset != 0) {
            if (isModel) modelWork.push_back({hash, cachedAsset});
            else runtimeTextures.push_back({hash, cachedAsset, 0});
          } else if (isModel) {
            ApplyMeshModAssetMapping(hash, nullptr, 0);
          }
          continue;
        }
      }
      if (archive == 0 || g_getResIdByFileKtid == nullptr || g_getResItemById == nullptr) continue;
      if (lazyOnly && AssetActivityTick(hash) == 0) continue;
      if (lazyOnly && GetTickCount64() - lookupStarted >= 4) continue;
      const uintptr_t idManager = archive + kArchiveAssetManager + kAssetManagerIdManager;
      const uint64_t t0 = GetTickCount64();
      lookupCheckpoint("asset.get-res-id.begin", hash);
      const uint32_t resId = g_getResIdByFileKtid(reinterpret_cast<void*>(idManager), hash);
      const uint64_t t1 = GetTickCount64();
      lookupCheckpoint("asset.get-res-id.end", hash, resId);
      if (resId == 0) {
        RememberMissingAsset(hash);
        ApplyMeshModAssetMapping(hash, nullptr, 0);
        if (!lazyOnly) _MESSAGE("%s: asset 0x%08X - not loaded", kPluginName, hash);
        continue;
      }
      lookupCheckpoint("asset.get-item.begin", hash, resId);
      const uintptr_t asset = reinterpret_cast<uintptr_t>(
          g_getResItemById(reinterpret_cast<void*>(idManager), resId));
      const uint64_t t2 = GetTickCount64();
      lookupCheckpoint("asset.get-item.end", hash, asset);
      if (asset == 0) {
        RememberMissingAsset(hash);
        ApplyMeshModAssetMapping(hash, nullptr, 0);
        continue;
      }
      RememberAsset(hash, asset);
      if (manual) {
        const uintptr_t object = Read<uintptr_t>(asset + kGameAssetObject);
        _MESSAGE("%s: asset 0x%08X -> resId 0x%X item=0x%llX object=0x%llX (resId %llu ms, item %llu ms)",
                 kPluginName, hash, resId, static_cast<unsigned long long>(asset),
                 static_cast<unsigned long long>(object),
                 static_cast<unsigned long long>(t1 - t0),
                 static_cast<unsigned long long>(t2 - t1));
      }

      if (isModel) {
        modelWork.push_back({hash, asset});
      } else {
        runtimeTextures.push_back({hash, asset, 0});
      }
    }

    const uint32_t modelCount = static_cast<uint32_t>(modelWork.size());
    const uint32_t workCount = static_cast<uint32_t>(runtimeTextures.size());
    if (modelCount != 0 || workCount != 0) {
      {
        std::lock_guard lock(g_textureWorkMutex);
        const bool hadWork = g_textureWorkPending.load(std::memory_order_relaxed);
        auto appendUnique = [](auto& destination, const auto& source) {
          for (const auto& item : source) {
            const auto found = std::find_if(destination.begin(), destination.end(), [&](const auto& current) {
              return current.hash == item.hash && current.asset == item.asset;
            });
            if (found == destination.end()) destination.push_back(item);
          }
        };
        appendUnique(g_modelWork, modelWork);
        appendUnique(g_textureWork, runtimeTextures);
        g_textureWorkLazy = hadWork ? (g_textureWorkLazy && lazyOnly) : lazyOnly;
        g_textureWorkPending.store(true, std::memory_order_release);
      }
      DiagnosticCheckpoint("texture-work.queued", modelCount, workCount);
    }
    if (lazyOnly) {
      _MESSAGE("%s: lazy asset lookup finished in %llu ms (%zu/%zu cached)", kPluginName,
               static_cast<unsigned long long>(GetTickCount64() - lookupStarted), cacheHits,
               hashes.size());
    }
    DiagnosticCheckpoint("asset-lookup.end");
  } catch (const std::exception& exception) {
    DiagnosticCheckpoint("asset-lookup.exception");
    _MESSAGE("%s: asset lookup raised - %s", kPluginName, exception.what());
  } catch (...) {
    DiagnosticCheckpoint("asset-lookup.exception");
    _MESSAGE("%s: asset lookup raised - see native diagnostics", kPluginName);
  }
}

void ProcessPendingTextureWork() {
  if (!g_textureWorkPending.exchange(false, std::memory_order_acq_rel)) return;
  std::vector<ModelWorkItem> modelWork;
  std::vector<RuntimeTextureAsset> work;
  bool lazyOnly = false;
  {
    std::lock_guard lock(g_textureWorkMutex);
    modelWork.swap(g_modelWork);
    work.swap(g_textureWork);
    lazyOnly = g_textureWorkLazy;
  }

#ifdef NIOH3_MOD_LOADER
  const bool exporting = AssetExportPending();
#else
  const bool exporting = false;
#endif
  const uint64_t started = GetTickCount64();
#ifdef NIOH3_MOD_LOADER
  const bool exportDiagnostics =
      GetPrivateProfileIntA(kConfigSection, "ExportDiagnostics", 0, g_iniPath) != 0;
#endif
  DiagnosticCheckpoint("texture-work.begin", static_cast<uint32_t>(modelWork.size()), work.size());
  try {
    for (const ModelWorkItem& item : modelWork) {
      const uintptr_t object = Read<uintptr_t>(item.asset + kGameAssetObject);
      MeshCacheEntry* cached = nullptr;
      for (auto& entry : g_meshCache) {
        if (entry.hash == item.hash) {
          cached = &entry;
          break;
        }
      }

      std::vector<MeshAssetPart> meshParts;
      uint64_t signature = 0;
      DiagnosticCheckpoint("asset.read-mesh.begin", item.hash, item.asset);
      const MeshAssetStatus meshStatus = ReadMeshAsset(item.asset, meshParts, &signature);
      DiagnosticCheckpoint("asset.read-mesh.end", item.hash, static_cast<uintptr_t>(meshStatus));
      if (meshStatus == MeshAssetStatus::kNotModel) {
        work.push_back({item.hash, item.asset, 0});
        continue;
      }
      if (meshStatus != MeshAssetStatus::kReady) {
        if (cached != nullptr) *cached = {};
#ifdef NIOH3_MOD_LOADER
        RegisterModelDrawIdentity(item.hash, {});
#endif
        ApplyMeshModAssetMapping(item.hash, nullptr, 0);
        if (!lazyOnly) {
          _MESSAGE("%s: model map 0x%08X - geometry is not ready or uses an unsupported layout",
                   kPluginName, item.hash);
        }
        continue;
      }

#ifdef NIOH3_MOD_LOADER
      RegisterModelDrawIdentity(item.hash, meshParts);
#endif
      if (cached != nullptr && cached->asset == item.asset && cached->object == object &&
          cached->signature == signature && !cached->parts.empty()) {
#ifdef NIOH3_MOD_LOADER
        if (exporting) ExportModelForMod(item.hash, cached->parts);
#endif
        if (!lazyOnly || MeshModAssetNeedsMapping(item.hash)) {
          DiagnosticCheckpoint("asset.read-mesh.cached", item.hash, cached->parts.size());
          ApplyMeshModAssetMapping(item.hash, cached->parts.data(),
                                   static_cast<uint32_t>(cached->parts.size()));
        }
        continue;
      }

#ifdef NIOH3_MOD_LOADER
      if (exporting) ExportModelForMod(item.hash, meshParts);
#endif
      ApplyMeshModAssetMapping(item.hash, meshParts.data(), static_cast<uint32_t>(meshParts.size()));
      if (cached == nullptr) {
        for (auto& entry : g_meshCache) {
          if (entry.hash == 0) {
            cached = &entry;
            break;
          }
        }
      }
      if (cached != nullptr) {
        *cached = {};
        cached->hash = item.hash;
        cached->asset = item.asset;
        cached->object = object;
        cached->signature = signature;
        cached->parts = std::move(meshParts);
      }
    }

    DiagnosticCheckpoint("runtime-links.begin", 0, work.size());
    ResolveRuntimeTextureRecords(work.data(), static_cast<uint32_t>(work.size()));
    DiagnosticCheckpoint("runtime-links.end");
    for (const RuntimeTextureAsset& mapped : work) {
#ifdef NIOH3_MOD_LOADER
      if (exporting && exportDiagnostics) {
        _MESSAGE("%s: export work item begin 0x%08X texture=0x%llX", kPluginName, mapped.hash,
                 static_cast<unsigned long long>(mapped.texture));
      }
#endif
      if (mapped.texture == 0) {
        if (!lazyOnly) {
          _MESSAGE("%s: runtime texture 0x%08X has no verified runtime link", kPluginName, mapped.hash);
        }
        continue;
      }
      const uint64_t signature = RuntimeTextureSignature(mapped);
#ifdef NIOH3_MOD_LOADER
      if (exporting) {
        ExportTextureForMod(mapped);
        if (exportDiagnostics) _MESSAGE("%s: export work item end 0x%08X", kPluginName, mapped.hash);
        continue;
      }
#endif
      if (!MeshModTextureNeedsApply(mapped.hash, mapped.texture, signature)) continue;
      const uintptr_t resource = Read<uintptr_t>(mapped.texture);
      _MESSAGE("%s: runtime texture 0x%08X tex=0x%llX resource=0x%llX srv[0]=0x%llX srv[1]=0x%llX",
               kPluginName, mapped.hash, static_cast<unsigned long long>(mapped.texture),
               static_cast<unsigned long long>(resource),
               static_cast<unsigned long long>(Read<uintptr_t>(mapped.texture + 0x18)),
               static_cast<unsigned long long>(Read<uintptr_t>(mapped.texture + 0x20)));
      DiagnosticCheckpoint("texture.replace.begin", mapped.hash, resource);
      const bool replaced = ReplaceTextureFromDds(mapped.hash, resource, mapped.texture, signature);
      DiagnosticCheckpoint("texture.replace.end", mapped.hash, replaced ? 1 : 0);
    }
  } catch (const std::exception& exception) {
    DiagnosticCheckpoint("texture-work.exception");
    _MESSAGE("%s: background texture work failed: %s", kPluginName, exception.what());
  } catch (...) {
    DiagnosticCheckpoint("texture-work.exception");
    _MESSAGE("%s: background texture work failed: see native diagnostics", kPluginName);
  }
  DiagnosticCheckpoint("texture-work.end");
  _MESSAGE("%s: background texture work finished in %llu ms", kPluginName,
           static_cast<unsigned long long>(GetTickCount64() - started));
}
