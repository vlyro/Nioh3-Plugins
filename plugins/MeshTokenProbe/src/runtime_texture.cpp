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
  uint64_t nextAttempt = 0;
};

CachedLink g_cachedLinks[128];

// Resolution currently fails for every asset in the session (log: "resolved 0/1" on all 77
// attempts). The chain has four conditions, and without counters it is impossible to tell which
// one rejects: the object block may hold no pointer back to the asset at all, the pointers it does
// hold may carry a different vtable (the hardcoded RVA below would then be stale for this game
// build), or the texture/SRV may be unreadable. These counters answer that directly.
std::atomic<uint32_t> g_linkDiagnostics{0};
constexpr uint32_t kMaxLinkDiagnostics = 12;

struct ScanStats {
  uint32_t candidates = 0;
  uint32_t vtableMatches = 0;
  uint32_t vtables = 0;
  uintptr_t samples[4] = {};
};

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
      entry.nextAttempt = 0;
      return;
    }
  }
  for (auto& entry : g_cachedLinks) {
    if (entry.hash == 0) {
      entry.hash = asset.hash;
      entry.asset = asset.asset;
      ReadAt(asset.asset + 0x10, entry.object);
      entry.link = asset.link;
      entry.nextAttempt = 0;
      return;
    }
  }
}

void RememberFailure(const RuntimeTextureAsset& asset) {
  for (auto& entry : g_cachedLinks) {
    if (entry.hash == asset.hash && entry.asset == asset.asset) {
      ReadAt(asset.asset + 0x10, entry.object);
      entry.link = 0;
      entry.nextAttempt = GetTickCount64() + 5000;
      return;
    }
  }
  for (auto& entry : g_cachedLinks) {
    if (entry.hash == 0) {
      entry.hash = asset.hash;
      entry.asset = asset.asset;
      ReadAt(asset.asset + 0x10, entry.object);
      entry.link = 0;
      entry.nextAttempt = GetTickCount64() + 5000;
      return;
    }
  }
}

bool HasRecentFailure(const RuntimeTextureAsset& asset) {
  for (const auto& entry : g_cachedLinks) {
    if (entry.hash != asset.hash || entry.asset != asset.asset) continue;
    uintptr_t object = 0;
    return ReadAt(asset.asset + 0x10, object) && entry.object == object && entry.link == 0 &&
           GetTickCount64() < entry.nextAttempt;
  }
  return false;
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
    if (entry.link != 0 && ReadAt(entry.link, value) && value == asset.asset &&
        ResolveLink(asset, entry.link, expectedVtable)) {
      DiagnosticCheckpoint("runtime-links.cached", asset.hash, entry.link);
      return true;
    }
    entry.link = 0;
    return false;
  }
  return false;
}

bool ScanAssetBlock(RuntimeTextureAsset& asset, uintptr_t expectedVtable, uintptr_t base,
                    ScanStats& stats) {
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
      if (value != asset.asset) continue;
      ++stats.candidates;
      uintptr_t candidateVtable = 0;
      if (ReadAt(cursor + 0x10, candidateVtable)) {
        if (candidateVtable == expectedVtable) {
          ++stats.vtableMatches;
        } else if (stats.vtables < 4) {
          bool seen = false;
          for (uint32_t index = 0; index < stats.vtables; ++index) {
            if (stats.samples[index] == candidateVtable) seen = true;
          }
          if (!seen) stats.samples[stats.vtables++] = candidateVtable;
        }
      }
      if (ResolveLink(asset, cursor, expectedVtable)) {
        DiagnosticCheckpoint("runtime-links.found", asset.hash, cursor);
        return true;
      }
    }
  } catch (...) {
  }
  return false;
}

bool ResolveAssetNearObject(RuntimeTextureAsset& asset, uintptr_t expectedVtable) {
  if (HasRecentFailure(asset)) return false;
  if (ResolveCachedLink(asset, expectedVtable)) return true;
  uintptr_t object = 0;
  if (!ReadAt(asset.asset + 0x10, object) || object == 0) return false;
  DiagnosticCheckpoint("runtime-links.asset.begin", asset.hash, object);
  ScanStats stats;
  const uintptr_t base = object & ~(kAllocationBlockSize - 1);
  if (ScanAssetBlock(asset, expectedVtable, base, stats)) {
    RememberLink(asset);
    return true;
  }

  for (uintptr_t distance = 1; distance <= kSearchRadiusBlocks; ++distance) {
    const uintptr_t delta = distance * kAllocationBlockSize;
    if (base >= delta && ScanAssetBlock(asset, expectedVtable, base - delta, stats)) {
      RememberLink(asset);
      return true;
    }
    const uintptr_t upper = base + delta;
    if (upper >= base && ScanAssetBlock(asset, expectedVtable, upper, stats)) {
      RememberLink(asset);
      return true;
    }
  }
  DiagnosticCheckpoint("runtime-links.not-found", asset.hash, object);
  const uint32_t index = g_linkDiagnostics.fetch_add(1, std::memory_order_relaxed);
  if (index < kMaxLinkDiagnostics) {
    const uintptr_t module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    _MESSAGE("%s: runtime link miss hash=0x%08X object=0x%llX candidates=%u vtable-match=%u expected-rva=0x%llX seen=%u"
             " [0x%llX 0x%llX 0x%llX 0x%llX]",
             kPluginName, asset.hash, static_cast<unsigned long long>(object), stats.candidates,
             stats.vtableMatches, static_cast<unsigned long long>(expectedVtable - module),
             stats.vtables,
             static_cast<unsigned long long>(stats.vtables > 0 ? stats.samples[0] - module : 0),
             static_cast<unsigned long long>(stats.vtables > 1 ? stats.samples[1] - module : 0),
             static_cast<unsigned long long>(stats.vtables > 2 ? stats.samples[2] - module : 0),
             static_cast<unsigned long long>(stats.vtables > 3 ? stats.samples[3] - module : 0));
  }
  RememberFailure(asset);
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

uint32_t FindRuntimeTextureHashByResource(uintptr_t resource) {
  if (resource == 0) return 0;
  for (const auto& entry : g_cachedLinks) {
    if (entry.hash == 0 || entry.link == 0) continue;
    uintptr_t texture = 0;
    uintptr_t current = 0;
    if (ReadAt(entry.link + 0x18, texture) && texture != 0 &&
        ReadAt(texture, current) && current == resource) {
      return entry.hash;
    }
  }
  return 0;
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
