#include "texture_write.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "bc_convert.h"
#include "config.h"
#include "d3d12_texture.h"
#include "texture_subresource.h"


// --- texture writes --------------------------------------------------------

uint32_t CompressedBlockBytes(uint32_t format) {
  switch (static_cast<DXGI_FORMAT>(format)) {
    case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC4_TYPELESS:
    case DXGI_FORMAT_BC4_UNORM:
    case DXGI_FORMAT_BC4_SNORM:
      return 8;
    case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC5_TYPELESS:
    case DXGI_FORMAT_BC5_UNORM:
    case DXGI_FORMAT_BC5_SNORM:
    case DXGI_FORMAT_BC6H_TYPELESS:
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
    case DXGI_FORMAT_BC7_TYPELESS:
    case DXGI_FORMAT_BC7_UNORM:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
      return 16;
    default:
      return 0;
  }
}

uint32_t ConcreteFormat(uint32_t format) {
  switch (format) {
    case 1: return 2;    // R32G32B32A32_TYPELESS -> FLOAT
    case 10: return 11;  // R16G16B16A16_TYPELESS -> FLOAT
    case 15: return 16;  // R32G32_TYPELESS -> FLOAT
    case 23: return 24;  // R10G10B10A2_TYPELESS -> UNORM
    case 27: return 28;  // R8G8B8A8_TYPELESS -> UNORM
    case 34: return 35;  // R16G16_TYPELESS -> FLOAT
    case 48: return 49;  // R8G8_TYPELESS -> UNORM
    case 70: return 71;  // BC1_TYPELESS -> UNORM
    case 73: return 74;  // BC2_TYPELESS -> UNORM
    case 76: return 77;  // BC3_TYPELESS -> UNORM
    case 79: return 80;  // BC4_TYPELESS -> UNORM
    case 82: return 83;  // BC5_TYPELESS -> UNORM
    case 90: return 91;  // B8G8R8A8_TYPELESS -> UNORM
    case 94: return 95;  // BC6H_TYPELESS -> UF16
    case 97: return 98;  // BC7_TYPELESS -> UNORM
    default: return 0;
  }
}

// The view desc a replacement texture needs: its own format and shape, with a typeless DDS variant
// mapped to the concrete member of its family (a typeless SRV is invalid and removes the device).
bool BuildReplacementViewDesc(const TextureOverrideArm& arm, D3D12_SHADER_RESOURCE_VIEW_DESC& view,
                              std::string& error) {
  DXGI_FORMAT format = static_cast<DXGI_FORMAT>(arm.replaceFormat);
  if (IsTypelessFormat(arm.replaceFormat)) {
    const uint32_t concrete = ConcreteFormat(arm.replaceFormat);
    if (concrete == 0) {
      error = "replacement format is typeless";
      return false;
    }
    format = static_cast<DXGI_FORMAT>(concrete);
  }
  view = D3D12_SHADER_RESOURCE_VIEW_DESC{};
  view.Format = format;
  view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  const uint32_t layers =
      arm.replaceCube ? std::max(1u, arm.replaceArraySize / 6) : std::max(1u, arm.replaceArraySize);
  if (arm.replaceCube) {
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    view.TextureCube.MipLevels = std::max(1u, arm.replaceMips);
  } else if (layers > 1) {
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    view.Texture2DArray.MipLevels = std::max(1u, arm.replaceMips);
    view.Texture2DArray.ArraySize = layers;
  } else {
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = std::max(1u, arm.replaceMips);
  }
  return true;
}

std::atomic<uint64_t> g_diagUploadsDropped{0};
// Copies into a tracked texture that were let through (the target was not ready, had failed, or the
// address no longer describes what was written). Non-zero means the engine still overwrites us.
std::atomic<uint64_t> g_diagUploadsPassed{0};

bool ShouldDropEngineUpload(uintptr_t destination) {
  if (destination == 0 || !g_config.textureDropEngineUploads) return false;
  if (g_tiledTargetCount.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard lock(g_tiledMutex);
  const auto found = g_tiledTargets.find(destination);
  if (found == g_tiledTargets.end()) return false;
  const TiledTarget& target = found->second;
  // Only a target that actually holds the mod's pixels may swallow the engine's copy. A target that
  // failed to write, or one that has never been written, still needs the engine's own upload.
  if (target.failed || !target.ready || target.writes == 0 || target.height == 0) {
    g_diagUploadsPassed.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  auto* resource = reinterpret_cast<ID3D12Resource*>(destination);
  if (resource == nullptr) return false;
  // The address may have been recycled onto a different texture: only swallow the copy while the live
  // description is still the one the mod's pixels were written for.
  const D3D12_RESOURCE_DESC live = resource->GetDesc();
  if (live.Width != target.width || live.Height != target.height ||
      static_cast<uint32_t>(live.Format) != target.format) {
    g_diagUploadsPassed.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  static std::atomic<uint64_t> dropLog{0};
  if (dropLog.fetch_add(1, std::memory_order_relaxed) < 8) {
    _MESSAGE("%s: engine upload into a replaced texture dropped resource=0x%llX", kPluginName,
             static_cast<unsigned long long>(destination));
  }
  g_diagUploadsDropped.fetch_add(1, std::memory_order_relaxed);
  return true;
}

// Texture-to-texture copy of every subresource. This is what the engine itself does for linear
// textures; for the 64KB swizzled ones it is a no-op, which the copy verification measures.
bool CopyReplacementIntoOriginal(ID3D12Resource* destination, ID3D12Resource* source,
                                 const D3D12_RESOURCE_DESC& desc, std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || destination == nullptr || source == nullptr) {
    error = "device or resource missing";
    return false;
  }
  UploadSession session(error);
  if (!session.ok()) return false;
  auto* list = session.list();
  Transition(list, source, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  Transition(list, destination, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_COPY_DEST);
  for (uint32_t layer = 0; layer < desc.DepthOrArraySize; ++layer) {
    for (uint32_t mip = 0; mip < desc.MipLevels; ++mip) {
      D3D12_TEXTURE_COPY_LOCATION dst{};
      dst.pResource = destination;
      dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      dst.SubresourceIndex = mip + layer * desc.MipLevels;
      D3D12_TEXTURE_COPY_LOCATION src{};
      src.pResource = source;
      src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      src.SubresourceIndex = dst.SubresourceIndex;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
  }
  Transition(list, destination, D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  Transition(list, source, D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  return session.Submit("in-place copy", error);
}

// Reads the first `mipCount` mip levels of layer 0 into CPU memory, one MipData per level, each
// padded to its own row pitch. Multi-mip on purpose: the engine samples the reduced levels at a
// distance, so filling only mip 0 shows the mod up close and the original far away.
bool ReadMipsInto(ID3D12Resource* resource, uint32_t mipCount, uint32_t layerCount,
                  std::vector<MipData>& out, std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || resource == nullptr) {
    error = "device or resource missing";
    return false;
  }
  const D3D12_RESOURCE_DESC desc = resource->GetDesc();
  const uint32_t levels = std::min<uint32_t>(mipCount == 0 ? 1 : mipCount,
                                             std::max<uint32_t>(1, desc.MipLevels));
  const uint32_t available = std::max<uint32_t>(1, desc.DepthOrArraySize);
  const uint32_t layers = std::min<uint32_t>(std::max<uint32_t>(1, layerCount),
                                             std::min<uint32_t>(available, kMaxTextureSlices));
  struct Sub {
    uint32_t layer = 0;
    uint32_t level = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowSize = 0;
    uint64_t offset = 0;
    uint64_t bytes = 0;
  };
  std::vector<Sub> subs;
  uint64_t totalBytes = 0;
  for (uint32_t layer = 0; layer < layers; ++layer) {
    for (uint32_t level = 0; level < levels; ++level) {
      Sub sub;
      sub.layer = layer;
      sub.level = level;
      uint64_t bytes = 0;
      device->GetCopyableFootprints(&desc, TextureSubresourceIndex(level, layer, levels), 1, 0,
                                    &sub.footprint, &sub.rows,
                                    &sub.rowSize, &bytes);
      if (bytes == 0 || sub.rows == 0 || sub.rowSize == 0) {
        error = "mip level has no copyable footprint";
        return false;
      }
      // The row fill below writes `RowPitch * rows` bytes for this subresource, so that is what the
      // slot has to be. D3D12 sizes TotalBytes for the last row only ((rows-1)*RowPitch + last row's
      // data), so every multi-row subresource is short by up to RowPitch - rowBytes - allocating
      // from it is what overran the readback buffer (read AV in the row fill). Sizing by the larger
      // of the two makes that impossible.
      const uint64_t needed =
          static_cast<uint64_t>(sub.footprint.Footprint.RowPitch) * sub.rows;
      const uint64_t slotBytes = std::max<uint64_t>(bytes, needed);
      if (needed > bytes) {
        // Expected D3D12 behaviour, not a fault: report it once per session (the first case is
        // enough to show the guard is active) instead of once per subresource.
        static std::atomic<bool> shortfallReported{false};
        if (!shortfallReported.exchange(true, std::memory_order_relaxed)) {
          _MESSAGE("%s: readback slots sized by RowPitch*rows (D3D12 reports %llu bytes less than that for this subresource's last row)",
                   kPluginName, static_cast<unsigned long long>(needed - bytes));
        }
      }
      sub.offset = totalBytes;
      sub.bytes = slotBytes;
      totalBytes += slotBytes;
      subs.push_back(sub);
    }
  }
  if (totalBytes == 0 || totalBytes > (512ull << 20)) {
    error = "mip chain is too large to read back";
    return false;
  }
  UploadSession session(error);
  if (!session.ok()) return false;
  ComPtr<ID3D12Resource> readback;
  if (FAILED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, totalBytes,
                          D3D12_RESOURCE_STATE_COPY_DEST, readback)) ||
      readback.value == nullptr) {
    error = "CreateCommittedResource(readback) failed";
    return false;
  }
  auto* list = session.list();
  Transition(list, resource, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (const Sub& sub : subs) {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed = sub.footprint;
    placed.Offset = sub.offset;
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback.value;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = placed;
    D3D12_TEXTURE_COPY_LOCATION origin{};
    origin.pResource = resource;
    origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    origin.SubresourceIndex = TextureSubresourceIndex(sub.level, sub.layer, levels);
    list->CopyTextureRegion(&destination, 0, 0, 0, &origin, nullptr);
  }
  Transition(list, resource, D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  if (!session.Submit("mip readback", error)) return false;
  uint8_t* mapped = nullptr;
  D3D12_RANGE range{0, static_cast<SIZE_T>(totalBytes)};
  if (FAILED(readback.value->Map(0, &range, reinterpret_cast<void**>(&mapped))) ||
      mapped == nullptr) {
    error = "readback Map failed";
    return false;
  }
  out.clear();
  out.resize(subs.size());
  for (size_t index = 0; index < subs.size(); ++index) {
    const Sub& sub = subs[index];
    MipData& mip = out[index];
    mip.layer = sub.layer;
    mip.rowPitch = sub.footprint.Footprint.RowPitch;
    mip.rows = sub.rows;
    mip.pixels.resize(static_cast<size_t>(mip.rowPitch) * mip.rows);
    for (uint32_t row = 0; row < mip.rows; ++row) {
      std::memcpy(mip.pixels.data() + static_cast<size_t>(row) * mip.rowPitch,
                  mapped + sub.offset + static_cast<size_t>(row) * mip.rowPitch,
                  static_cast<size_t>(mip.rowPitch));
    }
  }
  readback.value->Unmap(0, nullptr);
  return true;
}


// Fills every mip level of the engine's texture the way the engine fills it: placed-footprint copies
// from a linear buffer. That is the only copy form that reaches a 64KB swizzled resource (the
// runtime swizzles buffer->texture copies; a texture->texture copy into one is a no-op).
//
// All levels go into one command list and one fence wait: this runs on the replay thread, so a wait
// per mip would stall the frame.
bool WriteMipsFromBuffer(ID3D12Resource* destination, const D3D12_RESOURCE_DESC& desc,
                         const TiledTarget& target, std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || destination == nullptr) {
    error = "device or resource missing";
    return false;
  }
  const uint32_t sourceLevels = target.chain != nullptr ? target.chain->levels : 0;
  const uint32_t sourceLayers =
      target.chain != nullptr ? std::max<uint32_t>(1, target.chain->layers) : 1;
  if (target.chain == nullptr || sourceLevels == 0 ||
      target.chain->mips.size() < static_cast<size_t>(sourceLevels) * sourceLayers) {
    error = "replacement mips are not loaded";
    return false;
  }
  const std::vector<MipData>& source = target.chain->mips;
  const uint32_t declaredLevels = std::max<uint32_t>(1, desc.MipLevels);
  const uint32_t levels = std::min<uint32_t>(sourceLevels, declaredLevels);
  if (declaredLevels > levels) {
    // The engine's texture has more mips than the export: the tail levels keep the engine's pixels,
    // and those are exactly the ones a distant view samples.
    static std::atomic<uint64_t> shortChainLog{0};
    if (shortChainLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: texture write covers %u of %u mip levels (export is shorter than the engine's chain)",
               kPluginName, levels, declaredLevels);
    }
  }
  const uint32_t slices =
      std::min<uint32_t>(std::max<uint32_t>(1, desc.DepthOrArraySize), kMaxTextureSlices);
  // One upload region per (layer, level) of the replacement; the destination slices reuse the
  // replacement slice they can, and the last one when the engine has more slices than the export.
  struct Region {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowSize = 0;
    uint64_t offset = 0;
    uint64_t bytes = 0;
  };
  std::vector<Region> regions(static_cast<size_t>(sourceLayers) * levels);
  uint64_t totalBytes = 0;
  for (uint32_t layer = 0; layer < sourceLayers; ++layer) {
    for (uint32_t level = 0; level < levels; ++level) {
      Region& region = regions[static_cast<size_t>(layer) * levels + level];
      uint64_t bytes = 0;
      device->GetCopyableFootprints(&desc, level, 1, 0, &region.footprint, &region.rows,
                                    &region.rowSize, &bytes);
      const MipData& mip = source[static_cast<size_t>(layer) * sourceLevels + level];
      if (bytes == 0 || region.rows == 0 || region.rowSize == 0) {
        error = "mip level has no copyable footprint";
        return false;
      }
      if (region.rows > mip.rows) {
        error = "replacement has fewer rows than the original";
        return false;
      }
      if (region.footprint.Footprint.RowPitch < region.rowSize || mip.rowPitch < region.rowSize) {
        error = "mip row pitch is too small";
        return false;
      }
      region.offset = totalBytes;
      region.bytes = bytes;
      totalBytes += bytes;
    }
  }
  if (totalBytes == 0) {
    error = "mip chain is empty";
    return false;
  }
  UploadSession session(error);
  if (!session.ok()) return false;
  ID3D12Resource* upload = session.Staging(totalBytes, error);
  if (upload == nullptr) return false;
  void* mapped = nullptr;
  D3D12_RANGE noRead{0, 0};
  if (FAILED(upload->Map(0, &noRead, &mapped)) || mapped == nullptr) {
    error = "upload Map failed";
    return false;
  }
  for (uint32_t layer = 0; layer < sourceLayers; ++layer) {
    for (uint32_t level = 0; level < levels; ++level) {
      const Region& region = regions[static_cast<size_t>(layer) * levels + level];
      const MipData& mip = source[static_cast<size_t>(layer) * sourceLevels + level];
      const uint32_t destinationPitch = region.footprint.Footprint.RowPitch;
      auto* destinationBytes = static_cast<uint8_t*>(mapped) + region.offset;
      for (uint32_t row = 0; row < region.rows; ++row) {
        std::memcpy(destinationBytes + static_cast<size_t>(row) * destinationPitch,
                    mip.pixels.data() + static_cast<size_t>(row) * mip.rowPitch,
                    static_cast<size_t>(region.rowSize));
      }
    }
  }
  upload->Unmap(0, nullptr);
  auto* list = session.list();
  Transition(list, destination, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_COPY_DEST);
  // Array textures hold one image per slice; only slice 0 used to be written (the weapon's t17 and
  // t18 are 9 and 12 slice arrays), so every other slice kept the engine's pixels, which is what
  // "part of the weapon is still the original texture" looks like.
  for (uint32_t slice = 0; slice < slices; ++slice) {
    const uint32_t sourceLayer = std::min(slice, sourceLayers - 1);
    for (uint32_t level = 0; level < levels; ++level) {
      const Region& region = regions[static_cast<size_t>(sourceLayer) * levels + level];
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed = region.footprint;
      placed.Offset = region.offset;
      D3D12_TEXTURE_COPY_LOCATION targetLocation{};
      targetLocation.pResource = destination;
      targetLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      targetLocation.SubresourceIndex = TextureSubresourceIndex(level, slice, declaredLevels);
      D3D12_TEXTURE_COPY_LOCATION sourceLocation{};
      sourceLocation.pResource = upload;
      sourceLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      sourceLocation.PlacedFootprint = placed;
      list->CopyTextureRegion(&targetLocation, 0, 0, 0, &sourceLocation, nullptr);
    }
  }
  Transition(list, destination, D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  return session.Submit("texture write", error);
}





// Writes the mod's pixels into the engine's texture through the buffer path, reading the mod's own
// texture back once so the rows are in the layout the copy wants. Returns true when the resource
// currently holds the mod's pixels.
// The same slot can be BC1 in one appearance and BC4 in another (measured on ps-t3: export BC1,
// runtime BC4 after a glamour). Both are 4 bits per pixel with identical block layout, so the mod's
// blocks can be re-encoded in place instead of the slot being given up.
constexpr uint32_t kFormatBc1 = 71;
constexpr uint32_t kFormatBc1Srgb = 72;
constexpr uint32_t kFormatBc4 = 80;

bool IsBc1Family(uint32_t format) {
  return format == kFormatBc1 || format == kFormatBc1Srgb;
}

bool CanAdaptFormat(uint32_t runtimeFormat, uint32_t exportFormat) {
  if (!g_config.textureFormatAdapt) return false;
  if (IsBc1Family(runtimeFormat) && exportFormat == kFormatBc4) return true;
  if (runtimeFormat == kFormatBc4 && IsBc1Family(exportFormat)) return true;
  return false;
}

// Rewrites the mod's encoded blocks into the runtime format, in place.
void AdaptMipFormat(std::vector<MipData>& mips, uint32_t runtimeFormat, uint32_t exportFormat) {
  const bool toBc4 = runtimeFormat == kFormatBc4;
  for (MipData& mip : mips) {
    const size_t blocks = mip.pixels.size() / kBlockBytes;
    if (blocks == 0) continue;
    std::vector<uint8_t> converted(mip.pixels.size(), 0);
    if (toBc4) {
      ConvertBc1ToBc4(mip.pixels.data(), blocks, converted.data());
    } else {
      ConvertBc4ToBc1(mip.pixels.data(), blocks, converted.data());
    }
    mip.pixels.swap(converted);
  }
}

// --- replacement mip chain cache -------------------------------------------
//
// Two layers, because the readback and the format adaptation have different keys:
//
//   raw     keyed by (resource, effective mip count, layers)  - one GPU readback per texture
//   adapted keyed by the raw key + the destination format     - CPU-only block re-encoding
//
// The effective shape is resolved from the resource itself, so a prime done with the DDS's own mip
// count and a lookup done with the destination's mip count hit the same entry. That is what lets
// the worker read the chain back at upload time and keeps the replay thread off the GPU entirely.

namespace {

struct MipChainKey {
  uintptr_t replacement = 0;
  uint32_t levels = 0;
  uint32_t layers = 0;
  uint32_t runtimeFormat = 0;  // 0 = the raw chain
};

struct MipChainKeyHash {
  size_t operator()(const MipChainKey& key) const {
    uint64_t value = key.replacement;
    value ^= static_cast<uint64_t>(key.levels) * 0x9E3779B97F4A7C15ull;
    value ^= static_cast<uint64_t>(key.layers) * 0xC2B2AE3D27D4EB4Full;
    value ^= static_cast<uint64_t>(key.runtimeFormat) * 0x165667B19E3779F9ull;
    value ^= value >> 33;
    value *= 0xFF51AFD7ED558CCDull;
    value ^= value >> 33;
    return static_cast<size_t>(value);
  }
};

struct MipChainKeyEqual {
  bool operator()(const MipChainKey& a, const MipChainKey& b) const {
    return a.replacement == b.replacement && a.levels == b.levels && a.layers == b.layers &&
           a.runtimeFormat == b.runtimeFormat;
  }
};

std::mutex g_mipChainMutex;
std::unordered_map<MipChainKey, MipChainPtr, MipChainKeyHash, MipChainKeyEqual> g_mipChains;
// Each entry holds a full chain (a 2K BC7 texture is ~2.8MB of CPU memory), so the cache is capped
// rather than kept for the whole session.
constexpr size_t kMaxCachedMipChains = 96;

// The shape ReadMipsInto will actually produce, which is what both keys must use.
bool ResolveChainShape(uintptr_t replacement, uint32_t requestedLevels, uint32_t requestedLayers,
                       uint32_t& levels, uint32_t& layers) {
  auto* resource = reinterpret_cast<ID3D12Resource*>(replacement);
  if (resource == nullptr) return false;
  const D3D12_RESOURCE_DESC desc = resource->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return false;
  levels = std::min<uint32_t>(std::max<uint32_t>(1, requestedLevels),
                              std::max<uint32_t>(1, desc.MipLevels));
  layers = std::min<uint32_t>(std::max<uint32_t>(1, requestedLayers),
                              std::min<uint32_t>(std::max<uint32_t>(1, desc.DepthOrArraySize),
                                                 kMaxTextureSlices));
  return levels != 0 && layers != 0;
}

MipChainPtr LookupChain(const MipChainKey& key) {
  std::lock_guard lock(g_mipChainMutex);
  const auto found = g_mipChains.find(key);
  return found != g_mipChains.end() ? found->second : MipChainPtr();
}

void StoreChain(const MipChainKey& key, const MipChainPtr& chain) {
  std::lock_guard lock(g_mipChainMutex);
  if (g_mipChains.find(key) != g_mipChains.end()) return;
  // Drop the oldest generation wholesale when full: chains are cheap to re-read compared with
  // letting the plugin hold every texture it has ever seen.
  if (g_mipChains.size() >= kMaxCachedMipChains) g_mipChains.clear();
  g_mipChains.emplace(key, chain);
}

// Reads the raw chain, using the cache. Returns null on failure.
MipChainPtr AcquireRawChain(uintptr_t replacement, uint32_t levels, uint32_t layers,
                            std::string& error) {
  const MipChainKey key{replacement, levels, layers, 0};
  if (MipChainPtr cached = LookupChain(key)) return cached;
  // Read outside the lock: this is a GPU round trip with a fence wait.
  auto chain = std::make_shared<MipChain>();
  if (!ReadMipsInto(reinterpret_cast<ID3D12Resource*>(replacement), levels, layers, chain->mips,
                    error)) {
    return nullptr;
  }
  chain->layers = layers;
  chain->levels = static_cast<uint32_t>(chain->mips.size()) / chain->layers;
  if (chain->levels == 0) {
    error = "replacement read returned no mip levels";
    return nullptr;
  }
  MipChainPtr stored = chain;
  StoreChain(key, stored);
  // Another thread may have won the race; prefer the alpha-named one for consistency.
  if (MipChainPtr cached = LookupChain(key)) return cached;
  return stored;
}

}  // namespace

bool PrimeMipChain(uintptr_t replacement, uint32_t mipLevels, uint32_t layerCount,
                   std::string& error) {
  if (replacement == 0) {
    error = "no replacement resource";
    return false;
  }
  uint32_t levels = 0;
  uint32_t layers = 0;
  if (!ResolveChainShape(replacement, mipLevels, layerCount, levels, layers)) {
    error = "replacement resource shape is not a 2D texture";
    return false;
  }
  return AcquireRawChain(replacement, levels, layers, error) != nullptr;
}

bool AcquireMipChain(uintptr_t replacement, uint32_t mipLevels, uint32_t layerCount,
                     uint32_t runtimeFormat, uint32_t exportFormat, MipChainPtr& out,
                     std::string& error) {
  out.reset();
  if (replacement == 0) {
    error = "no replacement resource";
    return false;
  }
  uint32_t levels = 0;
  uint32_t layers = 0;
  if (!ResolveChainShape(replacement, mipLevels, layerCount, levels, layers)) {
    error = "replacement resource shape is not a 2D texture";
    return false;
  }
  const MipChainKey adaptedKey{replacement, levels, layers, runtimeFormat};
  if (MipChainPtr cached = LookupChain(adaptedKey)) {
    out = cached;
    return true;
  }
  MipChainPtr raw = AcquireRawChain(replacement, levels, layers, error);
  if (raw == nullptr) return false;
  if (!CanAdaptFormat(runtimeFormat, exportFormat)) {
    out = raw;
    return true;
  }
  // Pure CPU work: re-encode the blocks for a slot whose runtime format differs from the export.
  auto adapted = std::make_shared<MipChain>(*raw);
  AdaptMipFormat(adapted->mips, runtimeFormat, exportFormat);
  MipChainPtr stored = adapted;
  StoreChain(adaptedKey, stored);
  static std::atomic<uint64_t> adaptLog{0};
  if (adaptLog.fetch_add(1, std::memory_order_relaxed) < 8) {
    _MESSAGE("%s: texture format adapted %u -> %u for resource=0x%llX", kPluginName, exportFormat,
             runtimeFormat, static_cast<unsigned long long>(replacement));
  }
  out = stored;
  return true;
}

bool EnsureTiledWrite(uintptr_t original, const TextureOverrideArm& arm,
                      const D3D12_RESOURCE_DESC& desc, std::string& error) {
  // The cheap case is a tracked, already-written, clean target: it must stay a couple of atomic
  // loads. Only the paths that can block are timed, so the five-second line can attribute frame
  // cost to this function instead of leaving it to guesswork.
  const uint64_t entered = NowMicros();
  struct Timer {
    uint64_t started = 0;
    std::atomic<uint64_t>* total = nullptr;
    ~Timer() {
      if (total != nullptr) total->fetch_add(NowMicros() - started, std::memory_order_relaxed);
    }
  } timer{entered, &g_diagTiledWriteUs};
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width == 0 ||
      desc.Height == 0) {
    error = "original is not a 2D texture";
    return false;
  }
  // Only the replay thread inserts entries, so a pointer taken here stays valid; the GPU work below
  // must not run under the lock or the upload hook would stall behind a fence wait.
  TiledTarget* target = nullptr;
  const uint32_t generation = g_tiledGeneration.load(std::memory_order_acquire);
  {
    std::lock_guard lock(g_tiledMutex);
    // A rescan bumps the generation instead of clearing the table (see ScanMods); resetting the
    // entry here is what actually invalidates it, and it happens on the thread that uses it.
    if (g_tiledTargets.size() > 512) {
      g_tiledTargets.clear();
      g_tiledTargetCount.store(0, std::memory_order_release);
    }
    const bool fresh = g_tiledTargets.find(original) == g_tiledTargets.end();
    target = &g_tiledTargets[original];
    if (fresh) {
      target->generation = generation;
      g_tiledTargetCount.store(static_cast<uint32_t>(g_tiledTargets.size()),
                               std::memory_order_release);
    } else if (target->generation != generation) {
      target->Reset(generation);
    }
    // A recycled address can carry a different texture now. Without this the entry would either
    // claim "our pixels are already there" for a texture the mod never wrote, or write the mod's
    // chain into an unrelated one - the "the replacement landed on another model" report. The shape
    // is what identifies the texture behind the address (the copy path tracks the same fields).
    if (target->width != desc.Width || target->height != desc.Height ||
        target->format != static_cast<uint32_t>(desc.Format) ||
        target->mips != desc.MipLevels || target->arraySize != desc.DepthOrArraySize) {
      target->Reset(generation);
      target->width = desc.Width;
      target->height = desc.Height;
      target->format = static_cast<uint32_t>(desc.Format);
      target->mips = desc.MipLevels;
      target->arraySize = desc.DepthOrArraySize;
    }
    // After Reset(), which clears it.
    target->blockBytes = CompressedBlockBytes(static_cast<uint32_t>(desc.Format));
  }
  if (target->failed) {
    error = "previous attempt failed";
    return false;
  }
  if (target->replacement != arm.resource) {
    // A different package owns this texture now: reload its mips instead of keeping the previous
    // package's pixels on screen.
    if (target->replacement != 0) {
      static std::atomic<uint64_t> sharedLog{0};
      if (sharedLog.fetch_add(1, std::memory_order_relaxed) < 8) {
        _MESSAGE("%s: texture resource=0x%llX is shared between two packages - following the draw",
                 kPluginName, static_cast<unsigned long long>(original));
      }
    }
    target->replacement = arm.resource;
    target->chain.reset();
    target->ready = false;
    target->writes = 0;
    target->dirty.store(true, std::memory_order_relaxed);
  }
  if (!target->ready) {
    // The whole chain, not just mip 0: the engine shows the reduced levels at a distance. Reading it
    // is cached per replacement resource, so a package rescan (glamour switch, scene change) does not
    // pay for another GPU readback of every texture.
    const uint32_t readLayers2 = arm.replaceArraySize != 0 ? arm.replaceArraySize : 1;
    MipChainPtr chain;
    if (!AcquireMipChain(arm.resource, desc.MipLevels, readLayers2,
                         static_cast<uint32_t>(desc.Format), arm.replaceFormat, chain, error)) {
      target->failed = true;
      g_diagTiledFailures.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (chain == nullptr || chain->levels == 0) {
      target->failed = true;
      error = "replacement read returned no mip levels";
      g_diagTiledFailures.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    target->chain = std::move(chain);
    target->ready = true;
  }
  const uint64_t now = GetTickCount64();
  if (target->writes > 0 &&
      (!target->dirty.load(std::memory_order_relaxed) || now < target->nextWrite)) {
    return true;  // our pixels are the most recent write
  }
  std::string writeError;
  if (!WriteMipsFromBuffer(reinterpret_cast<ID3D12Resource*>(original), desc, *target,
                           writeError)) {
    error = writeError;
    target->dirty.store(true, std::memory_order_relaxed);
    target->nextWrite = now + 1000;
    g_diagTiledFailures.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  target->dirty.store(false, std::memory_order_relaxed);
  target->dirtyMips = 0;
  // Re-write on the very next draw that finds the target dirty. The dirty flag is the throttle: in a
  // steady state 99.8% of draws find a clean target and skip, and during a stream burst the write has
  // to land in the same frame the engine uploaded, otherwise the original tile is on screen for a
  // frame - which is exactly the flicker this path exists to remove.
  target->nextWrite = now;
  ++target->writes;
  g_diagTiledWrites.fetch_add(1, std::memory_order_relaxed);
  // A target written more than twice means the engine put its own pixels back after us - the
  // streaming race that shows up as the surface reverting for a frame or two. Counting how often it
  // happens is what tells "the write landed late" apart from "the engine replaced the texture".
  if (target->writes >= 3 && target->writes <= 8) {
    static std::atomic<uint64_t> rewriteLog{0};
    if (rewriteLog.fetch_add(1, std::memory_order_relaxed) < 32) {
      _MESSAGE("%s: texture target rewritten resource=0x%llX writes=%u", kPluginName,
               static_cast<unsigned long long>(original), target->writes);
    }
  }
  if (target->writes == 1) {
    _MESSAGE("%s: texture chain written resource=0x%llX levels=%zu layers=%u slices=%u (original mips=%u)",
             kPluginName, static_cast<unsigned long long>(original), target->chain->mips.size(),
             target->chain->layers,
             std::min<uint32_t>(std::max<uint32_t>(1, desc.DepthOrArraySize), kMaxTextureSlices),
             desc.MipLevels);
  }
  if (target->writes == 20 || target->writes == 100) {
    _MESSAGE("%s: texture resource=0x%llX rewritten %u times (engine tile uploads seen: %llu)",
             kPluginName, static_cast<unsigned long long>(original), target->writes,
             static_cast<unsigned long long>(g_diagTiledDirty.load(std::memory_order_relaxed)));
  }
  return true;
}
