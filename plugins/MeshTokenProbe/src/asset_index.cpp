#include "asset_index.h"

#include <HookUtils.h>

#include "config.h"

namespace {

// ---- engine entry points -------------------------------------------------
// rvas are the fallback; the signatures are the ones LooseFileLoader uses on this game.
constexpr uintptr_t kRvaGetResIdByFileKtid = 0x0773EAC;
constexpr uintptr_t kRvaGetResItemById = 0x09CF148;
constexpr uintptr_t kRvaGameManagerGlobal = 0x4566990;

constexpr const char* kSigGetResIdByFileKtid = "E8 ? ? ? ? 8B D0 48 8B CB E8 ? ? ? ? BB";
constexpr const char* kSigGetResItemById = "E8 ? ? ? ? 49 8B 95 ? ? ? ? 4C 8B C0 E8";
constexpr const char* kSigGameManager = "48 8B 05 ? ? ? ? 44 0F 28 D3";

// Layout, from the same source (see LooseFileLoader/include/Common.h):
//   GameManager            +0x530 -> ArchiveManager*
//   ArchiveManager        +0x210 -> AssetManager
//   AssetManager          +0x008 -> AssetIdManager  (the `this` of both lookups)
//   GameAsset             +0x010 -> created runtime object
constexpr uintptr_t kGameManagerArchive = 0x530;
constexpr uintptr_t kArchiveAssetManager = 0x210;
constexpr uintptr_t kAssetManagerIdManager = 0x08;
constexpr uintptr_t kGameAssetObject = 0x10;

using FnGetResIdByFileKtid = uint32_t (*)(void* self, uint32_t fileKtid);
using FnGetResItemById = void* (*)(void* self, uint32_t resId);

FnGetResIdByFileKtid g_getResIdByFileKtid = nullptr;
FnGetResItemById g_getResItemById = nullptr;
uintptr_t g_gameManagerGlobal = 0;  // address of the GameManager* global
std::atomic<bool> g_pending{false};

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

// Range of D3D12Core.dll, so a pointer inside an object can be identified as a D3D12
// object (and only then dereferenced as one).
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

// D3D12_RESOURCE_DESC, only the fields worth logging.
struct ResourceDesc {
  uint32_t dimension;
  uint32_t reserved;
  uint64_t alignment;
  uint64_t width;
  uint32_t height;
  uint16_t depthOrArraySize;
  uint16_t mipLevels;
  uint32_t format;
  uint32_t sampleCount;
  uint32_t sampleQuality;
  uint32_t layout;
  uint32_t flags;
};

// Walks the bytes of one object and reports every pointer that leads to a D3D12 object.
// That is how the texture's ID3D12Resource is found without knowing the class layout.
void ReportD3D12Pointers(const char* label, uintptr_t object, size_t span) {
  for (uintptr_t offset = 0; offset + sizeof(uintptr_t) <= span; offset += sizeof(uintptr_t)) {
    const uintptr_t value = Read<uintptr_t>(object + offset);
    if (value == 0) continue;
    const uintptr_t vtable = Read<uintptr_t>(value);
    if (!IsD3D12Object(vtable)) continue;

    char detail[160] = {};
    // A texture keeps its description at a fixed offset; log width/height/format when the
    // object at least looks like a resource (GetDesc is not called here - no engine call).
    _MESSAGE("%s: %s +0x%02X -> 0x%llX (d3d12 vtable 0x%llX)%s", kPluginName, label,
             static_cast<unsigned>(offset), static_cast<unsigned long long>(value),
             static_cast<unsigned long long>(vtable), detail);
  }
}

}  // namespace

void InstallAssetIndex() {
  g_d3d12 = FindModule(L"D3D12Core.dll");
  _MESSAGE("%s: D3D12Core range 0x%llX..0x%llX", kPluginName,
           static_cast<unsigned long long>(g_d3d12.start),
           static_cast<unsigned long long>(g_d3d12.end));

  const uintptr_t getResId =
      ResolveFn("GetResIdByFileKtid", kSigGetResIdByFileKtid, kRvaGetResIdByFileKtid);
  if (getResId != 0) g_getResIdByFileKtid = reinterpret_cast<FnGetResIdByFileKtid>(getResId);

  const uintptr_t getItem = ResolveFn("GetResItemById", kSigGetResItemById, kRvaGetResItemById);
  if (getItem != 0) g_getResItemById = reinterpret_cast<FnGetResItemById>(getItem);

  // mov rax,[rip+disp]: the resolved address is the instruction, the global sits at
  // instruction + 7 + disp.
  const uintptr_t instruction =
      ResolveFn("GameManager", kSigGameManager, kRvaGameManagerGlobal);
  if (instruction != 0) {
    const int32_t displacement = Read<int32_t>(instruction + 3);
    g_gameManagerGlobal = instruction + 7 + static_cast<uintptr_t>(static_cast<intptr_t>(displacement));
    _MESSAGE("%s: GameManager global at 0x%llX", kPluginName,
             static_cast<unsigned long long>(g_gameManagerGlobal));
  }

  _MESSAGE("%s: asset index - GetResIdByFileKtid=%s GetResItemById=%s manager=%s", kPluginName,
           g_getResIdByFileKtid ? "yes" : "no", g_getResItemById ? "yes" : "no",
           g_gameManagerGlobal != 0 ? "yes" : "no");
}

void RequestAssetLookup() {
  g_pending.store(true, std::memory_order_release);
}

void RunPendingAssetLookup() {
  if (!g_pending.exchange(false, std::memory_order_acq_rel)) return;
  if (g_getResIdByFileKtid == nullptr || g_getResItemById == nullptr || g_gameManagerGlobal == 0) {
    _MESSAGE("%s: asset lookup skipped - unresolved entries", kPluginName);
    return;
  }

  try {
    const uintptr_t gameManager = Read<uintptr_t>(g_gameManagerGlobal);
    if (gameManager == 0) {
      _MESSAGE("%s: asset lookup - GameManager is null (not initialised yet)", kPluginName);
      return;
    }
    const uintptr_t archive = Read<uintptr_t>(gameManager + kGameManagerArchive);
    if (archive == 0) {
      _MESSAGE("%s: asset lookup - ArchiveManager is null", kPluginName);
      return;
    }
    const uintptr_t idManager = archive + kArchiveAssetManager + kAssetManagerIdManager;
    _MESSAGE("%s: asset lookup - GameManager=0x%llX ArchiveManager=0x%llX idManager=0x%llX",
             kPluginName, static_cast<unsigned long long>(gameManager),
             static_cast<unsigned long long>(archive), static_cast<unsigned long long>(idManager));

    for (const uint32_t hash : g_config.textureHashes) {
      const uint32_t resId =
          g_getResIdByFileKtid(reinterpret_cast<void*>(idManager), hash);
      if (resId == 0) {
        _MESSAGE("%s: asset 0x%08X - not loaded (resId 0)", kPluginName, hash);
        continue;
      }
      const uintptr_t asset = reinterpret_cast<uintptr_t>(
          g_getResItemById(reinterpret_cast<void*>(idManager), resId));
      if (asset == 0) {
        _MESSAGE("%s: asset 0x%08X - resId 0x%X but no item", kPluginName, hash, resId);
        continue;
      }
      const uintptr_t object = Read<uintptr_t>(asset + kGameAssetObject);
      const uint32_t typeInfo = Read<uint32_t>(asset + 0x08);
      _MESSAGE("%s: asset 0x%08X -> resId 0x%X asset=0x%llX type=0x%08X object=0x%llX", kPluginName,
               hash, resId, static_cast<unsigned long long>(asset), typeInfo,
               static_cast<unsigned long long>(object));
      if (object != 0) ReportD3D12Pointers("asset object", object, 0x200);
    }
  } catch (...) {
    _MESSAGE("%s: asset lookup raised - engine call aborted", kPluginName);
  }
}
