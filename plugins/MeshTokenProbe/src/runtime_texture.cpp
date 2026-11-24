#include "runtime_texture.h"

#include <d3d12.h>

#include <cstring>

#include "texture_content.h"
#include "diagnostics.h"

namespace {

constexpr uintptr_t kRuntimeTextureLinkVtableRva = 0x3904BA8;
constexpr uintptr_t kAllocationBlockSize = 0x10000;
constexpr uintptr_t kSearchRadiusBlocks = 8;

struct CachedLink {
  uint32_t hash = 0;
  uintptr_t asset = 0;
  uintptr_t object = 0;
  uintptr_t link = 0;
};

CachedLink g_cachedLinks[128];

template <class T>
bool ReadAt(uintptr_t address, T& value) {
  try {
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    return true;
  } catch (...) {
    return false;
  }
}

bool ResolveLink(RuntimeTextureAsset& asset, uintptr_t link, uintptr_t expectedVtable) {
  uintptr_t vtable = 0;
  uintptr_t texture = 0;
  if (!ReadAt(link + 0x10, vtable) || vtable != expectedVtable ||
      !ReadAt(link + 0x18, texture) || texture == 0) return false;

  uintptr_t resource = 0;
  uintptr_t srv[2] = {};
  if (!ReadAt(texture, resource) || resource == 0 ||
      !ReadAt(texture + 0x18, srv[0]) || !ReadAt(texture + 0x20, srv[1])) return false;
  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  const bool hasView = (srv[0] != 0 && FindShaderResourceViewDesc(srv[0], &view)) ||
                       (srv[1] != 0 && FindShaderResourceViewDesc(srv[1], &view));
  if (!hasView) return false;

  asset.link = link;
  asset.texture = texture;
  return true;
}

void RememberLink(const RuntimeTextureAsset& asset) {
  for (auto& entry : g_cachedLinks) {
    if (entry.hash == asset.hash && entry.asset == asset.asset) {
      ReadAt(asset.asset + 0x10, entry.object);
      entry.link = asset.link;
      return;
    }
  }
  for (auto& entry : g_cachedLinks) {
    if (entry.hash == 0) {
      entry.hash = asset.hash;
      entry.asset = asset.asset;
      ReadAt(asset.asset + 0x10, entry.object);
      entry.link = asset.link;
      return;
    }
  }
}

bool ResolveCachedLink(RuntimeTextureAsset& asset, uintptr_t expectedVtable) {
  for (auto& entry : g_cachedLinks) {
    if (entry.hash != asset.hash || entry.asset != asset.asset) continue;
    uintptr_t object = 0;
    if (!ReadAt(asset.asset + 0x10, object) || entry.object != object) {
      entry.object = 0;
      entry.link = 0;
      return false;
    }
    uintptr_t value = 0;
    if (ReadAt(entry.link, value) && value == asset.asset &&
        ResolveLink(asset, entry.link, expectedVtable)) {
      DiagnosticCheckpoint("runtime-links.cached", asset.hash, entry.link);
      return true;
    }
    entry.link = 0;
    return false;
  }
  return false;
}

bool ScanAssetBlock(RuntimeTextureAsset& asset, uintptr_t expectedVtable, uintptr_t base) {
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<const void*>(base), &info, sizeof(info)) == 0 ||
      info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) return false;
  const uintptr_t region = reinterpret_cast<uintptr_t>(info.BaseAddress);
  if (base < region || base - region >= info.RegionSize) return false;
  const size_t available = info.RegionSize - (base - region);
  const size_t span = available < kAllocationBlockSize ? available : kAllocationBlockSize;

  try {
    for (uintptr_t cursor = base; cursor + sizeof(uintptr_t) <= base + span;
         cursor += sizeof(uintptr_t)) {
      uintptr_t value = 0;
      std::memcpy(&value, reinterpret_cast<const void*>(cursor), sizeof(value));
      if (value == asset.asset && ResolveLink(asset, cursor, expectedVtable)) {
        DiagnosticCheckpoint("runtime-links.found", asset.hash, cursor);
        return true;
      }
    }
  } catch (...) {
  }
  return false;
}

bool ResolveAssetNearObject(RuntimeTextureAsset& asset, uintptr_t expectedVtable) {
  if (ResolveCachedLink(asset, expectedVtable)) return true;
  uintptr_t object = 0;
  if (!ReadAt(asset.asset + 0x10, object) || object == 0) return false;
  DiagnosticCheckpoint("runtime-links.asset.begin", asset.hash, object);
  const uintptr_t base = object & ~(kAllocationBlockSize - 1);
  if (ScanAssetBlock(asset, expectedVtable, base)) {
    RememberLink(asset);
    return true;
  }

  for (uintptr_t distance = 1; distance <= kSearchRadiusBlocks; ++distance) {
    const uintptr_t delta = distance * kAllocationBlockSize;
    if (base >= delta && ScanAssetBlock(asset, expectedVtable, base - delta)) {
      RememberLink(asset);
      return true;
    }
    const uintptr_t upper = base + delta;
    if (upper >= base && ScanAssetBlock(asset, expectedVtable, upper)) {
      RememberLink(asset);
      return true;
    }
  }
  DiagnosticCheckpoint("runtime-links.not-found", asset.hash, object);
  return false;
}

}  // namespace

uint32_t ResolveRuntimeTextureRecords(RuntimeTextureAsset* assets, uint32_t count) {
  if (assets == nullptr || count == 0) return 0;
  const uintptr_t module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  const uintptr_t expectedVtable = module + kRuntimeTextureLinkVtableRva;
  const uint64_t started = GetTickCount64();
  uint32_t resolved = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (ResolveAssetNearObject(assets[i], expectedVtable)) ++resolved;
  }
  _MESSAGE("%s: runtime texture links resolved %u/%u in %llu ms", kPluginName, resolved, count,
           static_cast<unsigned long long>(GetTickCount64() - started));
  return resolved;
}

uint64_t RuntimeTextureSignature(const RuntimeTextureAsset& asset) {
  uint64_t hash = 0xCBF29CE484222325ull;
  auto mix = [&](uint64_t value) {
    hash ^= value;
    hash *= 0x100000001B3ull;
  };
  uintptr_t object = 0;
  uintptr_t resource = 0;
  uintptr_t srv[2] = {};
  ReadAt(asset.asset + 0x10, object);
  ReadAt(asset.texture, resource);
  ReadAt(asset.texture + 0x18, srv[0]);
  ReadAt(asset.texture + 0x20, srv[1]);
  mix(asset.asset);
  mix(object);
  mix(asset.link);
  mix(asset.texture);
  mix(resource);
  mix(srv[0]);
  mix(srv[1]);
  return hash;
}
