#include "mesh_asset.h"

#include <limits>

namespace {

constexpr uint32_t kModelDataType = 0x563BDEF1;
constexpr uintptr_t kGameAssetObject = 0x10;
constexpr uintptr_t kModelContext = 0x08;
constexpr uintptr_t kContextIbBlock = 0x48;
constexpr uintptr_t kContextVbBlock = 0x50;
constexpr uintptr_t kIbEntrySize = 0x18;
constexpr uintptr_t kVbEntrySize = 0x28;
constexpr uintptr_t kVbViewRva = 0x38F6770;
constexpr uintptr_t kIbViewRva = 0x38F6790;

struct RegionCache {
  uintptr_t base = 0;
  size_t size = 0;
  DWORD protect = PAGE_NOACCESS;
};

thread_local RegionCache g_region;

void ResetRegionCache() {
  g_region = {};
}

bool CachedReadable(uintptr_t address, size_t size) {
  if (g_region.size == 0 || address < g_region.base) return false;
  const uintptr_t offset = address - g_region.base;
  const DWORD protect = g_region.protect & 0xFF;
  return offset <= g_region.size && size <= g_region.size - offset &&
         protect != PAGE_NOACCESS && protect != PAGE_EXECUTE;
}

bool Readable(uintptr_t address, size_t size) {
  if (address == 0) return false;
  if (CachedReadable(address, size)) return true;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0) {
    ResetRegionCache();
    return false;
  }
  g_region.base = reinterpret_cast<uintptr_t>(info.BaseAddress);
  g_region.size = info.RegionSize;
  g_region.protect = info.State == MEM_COMMIT ? info.Protect : PAGE_NOACCESS;
  return CachedReadable(address, size);
}

template <class T>
T Read(uintptr_t address, T fallback = T{}) {
  if (!Readable(address, sizeof(T))) return fallback;
  T value{};
  std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
  return value;
}

}  // namespace

MeshAssetStatus ReadMeshAsset(uintptr_t asset, std::vector<MeshAssetPart>& parts,
                              uint64_t* signature) {
  ResetRegionCache();
  parts.clear();
  if (Read<uint32_t>(asset + 0x08) != kModelDataType) return MeshAssetStatus::kNotModel;

  const uintptr_t object = Read<uintptr_t>(asset + kGameAssetObject);
  const uintptr_t context = Read<uintptr_t>(object + kModelContext);
  const uintptr_t ibBlock = Read<uintptr_t>(context + kContextIbBlock);
  const uintptr_t vbBlock = Read<uintptr_t>(context + kContextVbBlock);
  const uint64_t ibCount = Read<uint64_t>(ibBlock);
  const uint64_t vbCount = Read<uint64_t>(vbBlock);
  uint64_t hash = 0xCBF29CE484222325ull;
  auto mix = [&](uint64_t value) {
    hash ^= value;
    hash *= 0x100000001B3ull;
  };
  mix(context);
  mix(ibBlock);
  mix(vbBlock);
  mix(ibCount);
  mix(vbCount);
  if (ibCount == 0 || ibCount != vbCount ||
      ibCount > std::numeric_limits<uint32_t>::max() ||
      ibCount > (std::numeric_limits<size_t>::max() - 8) / kVbEntrySize) {
    return MeshAssetStatus::kNotReady;
  }
  const size_t ibBytes = 8 + static_cast<size_t>(ibCount) * kIbEntrySize;
  const size_t vbBytes = 8 + static_cast<size_t>(ibCount) * kVbEntrySize;
  if (!Readable(ibBlock, ibBytes) || !Readable(vbBlock, vbBytes) || ibCount > parts.max_size()) {
    return MeshAssetStatus::kNotReady;
  }
  parts.resize(static_cast<size_t>(ibCount));

  const uintptr_t module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  const uintptr_t vbVtable = module + kVbViewRva;
  const uintptr_t ibVtable = module + kIbViewRva;
  const uint32_t count = static_cast<uint32_t>(ibCount);
  for (uint32_t i = 0; i < count; ++i) {
    const uintptr_t ibEntry = ibBlock + 8 + static_cast<uintptr_t>(i) * kIbEntrySize;
    const uintptr_t vbEntry = vbBlock + 8 + static_cast<uintptr_t>(i) * kVbEntrySize;
    MeshAssetPart part{};
    part.index = i;
    part.indexStart = Read<uint32_t>(ibEntry);
    part.indexCount = Read<uint32_t>(ibEntry + 4);
    mix(part.index);
    mix(part.indexCount);
    if (part.indexCount == 0) {
      parts[i] = part;
      continue;
    }
    part.ib = Read<uintptr_t>(ibEntry + 8);
    const uint64_t stride = Read<uint64_t>(vbEntry);
    const uint64_t vertices = Read<uint64_t>(vbEntry + 0x20);
    if (stride == 0 || stride > 0xFF || vertices == 0 || vertices > 0xFFFFFFFFull ||
        part.indexCount > 0x0FFFFFFFu) {
      return MeshAssetStatus::kNotReady;
    }
    part.stride = static_cast<uint32_t>(stride);
    part.vertexCount = static_cast<uint32_t>(vertices);
    for (uint32_t stream = 0; stream < kStreamSlots; ++stream) {
      part.vb[stream] = Read<uintptr_t>(vbEntry + 8 + stream * 8);
      if (part.vb[stream] != 0 && Read<uintptr_t>(part.vb[stream]) != vbVtable) {
        return MeshAssetStatus::kNotReady;
      }
    }
    if (part.vb[0] == 0 || Read<uintptr_t>(part.ib) != ibVtable) return MeshAssetStatus::kNotReady;
    if (Read<uint64_t>(part.vb[0] + 0x58) != stride * vertices) {
      return MeshAssetStatus::kNotReady;
    }

    const uint32_t format = Read<uint32_t>(part.ib + 0x4C);
    if (format != 42 && format != 57) return MeshAssetStatus::kNotReady;
    part.index32 = format == 42;
    mix(part.indexStart);
    mix(part.ib);
    for (const uintptr_t vb : part.vb) mix(vb);
    mix(part.stride);
    mix(part.vertexCount);
    mix(part.index32 ? 1 : 0);
    const uint64_t indexBytes = part.index32 ? 4 : 2;
    const uint64_t ibSize = Read<uint32_t>(part.ib + 0x48);
    const uint64_t end = static_cast<uint64_t>(part.indexStart) + part.indexCount;
    if (end * indexBytes > ibSize) return MeshAssetStatus::kNotReady;
    parts[i] = part;
  }
  if (signature != nullptr) *signature = hash;
  return MeshAssetStatus::kReady;
}
