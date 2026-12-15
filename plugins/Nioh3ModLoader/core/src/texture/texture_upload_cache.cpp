#include "texture_upload_cache.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>

namespace {

constexpr uint64_t kMaxCacheBytes = 512ull * 1024 * 1024;

struct CacheEntry {
  uintptr_t resource = 0;
  uint32_t subresource = 0;
  uint32_t format = 0;
  uint32_t columns = 0;
  uint32_t rows = 0;
  uint32_t rowBytes = 0;
  uint64_t tick = 0;
  std::vector<uint8_t> bytes;
  std::vector<uint8_t> coverage;

  bool Complete(uint32_t x, uint32_t y, uint32_t width, uint32_t height) const {
    if (x >= columns || y >= rows || width > columns - x || height > rows - y) return false;
    for (uint32_t row = 0; row < height; ++row) {
      for (uint32_t column = 0; column < width; ++column) {
        if (coverage[(y + row) * columns + x + column] == 0) return false;
      }
    }
    return true;
  }
};

std::mutex g_mutex;
std::map<std::pair<uintptr_t, uint32_t>, CacheEntry> g_cache;
uint64_t g_cachedBytes = 0;
std::map<std::pair<uintptr_t, uint32_t>, ID3D12Resource*> g_sources;

uint32_t BlockBytes(uint32_t format) {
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

bool SameCompressionFamily(uint32_t a, uint32_t b) {
  if (a == b) return true;
  const auto family = [](uint32_t format) {
    if (format >= 70 && format <= 72) return 70;
    if (format >= 73 && format <= 75) return 73;
    if (format >= 76 && format <= 78) return 76;
    if (format >= 79 && format <= 81) return 79;
    if (format >= 82 && format <= 84) return 82;
    if (format >= 94 && format <= 96) return 94;
    if (format >= 97 && format <= 99) return 97;
    return static_cast<int>(format);
  };
  return family(a) == family(b);
}

void RecordSource(uintptr_t destination, uint32_t subresource, ID3D12Resource* source,
                  const TextureInfo& info) {
  if (source == nullptr || reinterpret_cast<uintptr_t>(source) == destination) return;
  const D3D12_RESOURCE_DESC desc = source->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width != info.width ||
      desc.Height != info.height || desc.MipLevels != info.mips ||
      desc.DepthOrArraySize != info.arraySize || !SameCompressionFamily(desc.Format, info.format)) {
    return;
  }
  {
    std::lock_guard lock(g_mutex);
    const auto key = std::make_pair(destination, subresource);
    const auto found = g_sources.find(key);
    if (found != g_sources.end() && found->second == source) return;
    source->AddRef();
    if (found != g_sources.end()) {
      found->second->Release();
      found->second = source;
    } else {
      g_sources.emplace(key, source);
    }
  }
}

struct UploadRegion {
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  bool texels = true;
};

bool Region(const D3D12_SUBRESOURCE_FOOTPRINT& footprint, uint32_t x, uint32_t y,
            uint32_t columns, uint32_t rows, uint32_t blockBytes, bool texels,
            UploadRegion& region) {
  if (texels && ((x | y) & 3) != 0) return false;
  region.x = texels ? x / 4 : x;
  region.y = texels ? y / 4 : y;
  const uint64_t width = (static_cast<uint64_t>(footprint.Width) + (texels ? 3 : 0)) /
                         (texels ? 4 : 1);
  const uint64_t height = (static_cast<uint64_t>(footprint.Height) + (texels ? 3 : 0)) /
                          (texels ? 4 : 1);
  if (width == 0 || height == 0 || width > columns || height > rows ||
      region.x > columns - width || region.y > rows - height) {
    return false;
  }
  region.width = static_cast<uint32_t>(width);
  region.height = static_cast<uint32_t>(height);
  region.texels = texels;
  return region.width * blockBytes <= footprint.RowPitch;
}

void RemoveOldest(uint64_t needed) {
  while (g_cachedBytes + needed > kMaxCacheBytes && !g_cache.empty()) {
    auto oldest = g_cache.begin();
    for (auto it = g_cache.begin(); it != g_cache.end(); ++it) {
      if (it->second.tick < oldest->second.tick) oldest = it;
    }
    g_cachedBytes -= oldest->second.bytes.size();
    g_cache.erase(oldest);
  }
}

}  // namespace

void CaptureTextureResourceCopy(uintptr_t destination, ID3D12Resource* source,
                                const TextureInfo& info) {
  if (source == nullptr || info.mips == 0 || info.arraySize == 0) return;
  for (uint32_t subresource = 0; subresource < info.mips * info.arraySize; ++subresource) {
    RecordSource(destination, subresource, source, info);
  }
}

void CaptureTextureUpload(uintptr_t destination, uint32_t subresource, uint32_t x, uint32_t y,
                          const D3D12_TEXTURE_COPY_LOCATION& source, const TextureInfo& info) {
  if (destination == 0 || source.pResource == nullptr || info.mips == 0 ||
      info.heapType != 4 && !IsSwizzledTextureLayout(info.layout)) {
    return;
  }
  if (source.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
    RecordSource(destination, subresource, source.pResource, info);
    return;
  }
  if (source.Type != D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) return;
  const uint32_t blockBytes = BlockBytes(info.format);
  if (blockBytes == 0) return;
  const uint32_t mip = subresource % info.mips;
  const uint32_t width = (std::max)(1u, info.width >> mip);
  const uint32_t height = (std::max)(1u, info.height >> mip);
  const uint32_t columns = (width + 3) / 4;
  const uint32_t rows = (height + 3) / 4;
  const uint32_t rowBytes = columns * blockBytes;
  UploadRegion region;
  if (!Region(source.PlacedFootprint.Footprint, x, y, columns, rows, blockBytes, true, region) &&
      !Region(source.PlacedFootprint.Footprint, x, y, columns, rows, blockBytes, false, region)) {
    return;
  }

  auto* resource = source.pResource;
  const D3D12_RESOURCE_DESC sourceDesc = resource->GetDesc();
  if (sourceDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
      source.PlacedFootprint.Footprint.Width == width &&
      source.PlacedFootprint.Footprint.Height == height) {
    RecordSource(destination, subresource, resource, info);
    return;
  }
  const uint64_t span = static_cast<uint64_t>(source.PlacedFootprint.Footprint.RowPitch) *
                        (region.texels ? (region.height * 4) : region.height);
  if (sourceDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER ||
      source.PlacedFootprint.Offset > sourceDesc.Width ||
      span > sourceDesc.Width - source.PlacedFootprint.Offset ||
      region.width * blockBytes > source.PlacedFootprint.Footprint.RowPitch) {
    return;
  }
  void** vtable = *reinterpret_cast<void***>(resource);
  if (vtable == nullptr) return;
  using FnMap = long (*)(void*, uint32_t, const D3D12_RANGE*, void**);
  using FnUnmap = void (*)(void*, uint32_t, const D3D12_RANGE*);
  const auto map = reinterpret_cast<FnMap>(vtable[0x40 / sizeof(void*)]);
  const auto unmap = reinterpret_cast<FnUnmap>(vtable[0x48 / sizeof(void*)]);
  const D3D12_RANGE range{static_cast<SIZE_T>(source.PlacedFootprint.Offset),
                          static_cast<SIZE_T>(source.PlacedFootprint.Offset + span)};
  void* mapped = nullptr;
  if (map(resource, 0, &range, &mapped) < 0 || mapped == nullptr) return;
  const auto* bytes = static_cast<const uint8_t*>(mapped) + source.PlacedFootprint.Offset;
  {
    std::lock_guard lock(g_mutex);
    const auto key = std::make_pair(destination, subresource);
    auto found = g_cache.find(key);
    if (found == g_cache.end()) {
      RemoveOldest(static_cast<uint64_t>(rowBytes) * rows);
      if (g_cachedBytes + static_cast<uint64_t>(rowBytes) * rows > kMaxCacheBytes) {
        unmap(resource, 0, nullptr);
        return;
      }
      CacheEntry entry;
      entry.resource = destination;
      entry.subresource = subresource;
      entry.format = info.format;
      entry.columns = columns;
      entry.rows = rows;
      entry.rowBytes = rowBytes;
      entry.bytes.assign(static_cast<size_t>(rowBytes) * rows, 0);
      entry.coverage.assign(static_cast<size_t>(columns) * rows, 0);
      found = g_cache.emplace(key, std::move(entry)).first;
      g_cachedBytes += found->second.bytes.size();
    }
    CacheEntry& entry = found->second;
    if (entry.rowBytes != rowBytes || entry.rows != rows || entry.columns != columns) {
      unmap(resource, 0, nullptr);
      return;
    }
    for (uint32_t row = 0; row < region.height; ++row) {
      const uint32_t copyBytes = region.width * blockBytes;
      uint8_t* destinationBytes = entry.bytes.data() +
                                  (static_cast<size_t>(region.y + row) * rowBytes) +
                                  region.x * blockBytes;
      std::memcpy(destinationBytes, bytes + static_cast<uint64_t>(row) *
                                                   source.PlacedFootprint.Footprint.RowPitch,
                  copyBytes);
      std::fill_n(entry.coverage.begin() + (region.y + row) * columns + region.x, region.width, 1);
    }
    entry.tick = GetTickCount64();
  }
  unmap(resource, 0, nullptr);
}

TextureUploadRestoreResult RestoreTextureUploads(uintptr_t resource, const D3D12_RESOURCE_DESC& desc,
                                                 uint32_t format, bool cube,
                                                 std::vector<uint8_t>& pixels) {
  TextureUploadRestoreResult result;
  const uint32_t blockBytes = BlockBytes(format);
  if (!IsSwizzledTextureLayout(desc.Layout) || blockBytes == 0 ||
      desc.MipLevels == 0 || desc.DepthOrArraySize == 0) {
    return result;
  }
  const uint32_t tileWidth = 1024 / blockBytes;
  constexpr uint32_t kTileHeight = 64;
  std::lock_guard lock(g_mutex);
  size_t mipOffset = 0;
  for (uint32_t layer = 0; layer < desc.DepthOrArraySize / (cube ? 6 : 1); ++layer) {
    for (uint32_t mip = 0; mip < desc.MipLevels; ++mip) {
      const uint32_t width = (std::max)(1u, static_cast<uint32_t>(desc.Width) >> mip);
      const uint32_t height = (std::max)(1u, desc.Height >> mip);
      const uint32_t columns = (width + 3) / 4;
      const uint32_t rows = (height + 3) / 4;
      const uint32_t rowBytes = columns * blockBytes;
      const size_t mipBytes = static_cast<size_t>(rowBytes) * rows;
      if (mipOffset > pixels.size() || mipBytes > pixels.size() - mipOffset) return result;
      const auto found = g_cache.find({resource, mip + layer * desc.MipLevels});
      if (found != g_cache.end() && found->second.rowBytes == rowBytes &&
          found->second.columns == columns && found->second.rows == rows) {
        const CacheEntry& entry = found->second;
        for (uint32_t ty = 0; ty < (rows + kTileHeight - 1) / kTileHeight; ++ty) {
          for (uint32_t tx = 0; tx < (columns + tileWidth - 1) / tileWidth; ++tx) {
            const uint32_t x = tx * tileWidth;
            const uint32_t y = ty * kTileHeight;
            const uint32_t tileColumns = (std::min)(tileWidth, columns - x);
            const uint32_t tileRows = (std::min)(kTileHeight, rows - y);
            const uint32_t copyBytes = tileColumns * blockBytes;
            bool empty = true;
            for (uint32_t row = 0; row < tileRows; ++row) {
              const size_t offset = mipOffset + (y + row) * rowBytes + x * blockBytes;
              empty = std::all_of(pixels.begin() + offset, pixels.begin() + offset + copyBytes,
                                  [](uint8_t value) { return value == 0; }) &&
                      empty;
            }
            if (!empty) continue;
            ++result.emptyTiles;
            if (!entry.Complete(x, y, tileColumns, tileRows)) continue;
            for (uint32_t row = 0; row < tileRows; ++row) {
              const size_t offset = mipOffset + (y + row) * rowBytes + x * blockBytes;
              std::memcpy(pixels.data() + offset,
                          entry.bytes.data() + (y + row) * rowBytes + x * blockBytes, copyBytes);
            }
            ++result.restoredTiles;
            --result.emptyTiles;
          }
        }
      }
      mipOffset += mipBytes;
    }
  }
  return result;
}

uintptr_t FindTextureUploadSource(uintptr_t destination, uint32_t subresource) {
  std::lock_guard lock(g_mutex);
  const auto found = g_sources.find({destination, subresource});
  if (found == g_sources.end() || found->second == nullptr) return 0;
  found->second->AddRef();
  return reinterpret_cast<uintptr_t>(found->second);
}

// Walks a readback image and copies every 64KB tile that carries data into the per-texture cache.
// A tile that reads as zeros is either transparent or not resident; both cases leave the cache
// untouched, so a later view that does have it resident still wins.
void AccumulateTextureReadback(uintptr_t resource, const D3D12_RESOURCE_DESC& desc,
                               uint32_t format, bool cube, const std::vector<uint8_t>& pixels) {
  const uint32_t blockBytes = BlockBytes(format);
  if (!IsSwizzledTextureLayout(desc.Layout) || blockBytes == 0 || desc.MipLevels == 0 ||
      desc.DepthOrArraySize == 0) {
    return;
  }
  const uint32_t tileWidth = 1024 / blockBytes;
  constexpr uint32_t kTileHeight = 64;
  size_t mipOffset = 0;
  std::lock_guard lock(g_mutex);
  for (uint32_t layer = 0; layer < desc.DepthOrArraySize / (cube ? 6 : 1); ++layer) {
    for (uint32_t mip = 0; mip < desc.MipLevels; ++mip) {
      const uint32_t width = (std::max)(1u, static_cast<uint32_t>(desc.Width) >> mip);
      const uint32_t height = (std::max)(1u, desc.Height >> mip);
      const uint32_t columns = (width + 3) / 4;
      const uint32_t rows = (height + 3) / 4;
      const uint32_t rowBytes = columns * blockBytes;
      const size_t mipBytes = static_cast<size_t>(rowBytes) * rows;
      if (mipOffset > pixels.size() || mipBytes > pixels.size() - mipOffset) return;
      const uint32_t subresource = mip + layer * desc.MipLevels;
      for (uint32_t ty = 0; ty < (rows + kTileHeight - 1) / kTileHeight; ++ty) {
        for (uint32_t tx = 0; tx < (columns + tileWidth - 1) / tileWidth; ++tx) {
          const uint32_t x = tx * tileWidth;
          const uint32_t y = ty * kTileHeight;
          const uint32_t tileColumns = (std::min)(tileWidth, columns - x);
          const uint32_t tileRows = (std::min)(kTileHeight, rows - y);
          const uint32_t copyBytes = tileColumns * blockBytes;
          bool empty = true;
          for (uint32_t row = 0; row < tileRows && empty; ++row) {
            const size_t offset = mipOffset + static_cast<size_t>(y + row) * rowBytes +
                                  static_cast<size_t>(x) * blockBytes;
            for (uint32_t index = 0; index < copyBytes; ++index) {
              if (pixels[offset + index] != 0) {
                empty = false;
                break;
              }
            }
          }
          if (empty) continue;
          const auto key = std::make_pair(resource, subresource);
          auto found = g_cache.find(key);
          if (found == g_cache.end()) {
            RemoveOldest(static_cast<uint64_t>(rowBytes) * rows);
            if (g_cachedBytes + static_cast<uint64_t>(rowBytes) * rows > kMaxCacheBytes) continue;
            CacheEntry entry;
            entry.resource = resource;
            entry.subresource = subresource;
            entry.format = format;
            entry.columns = columns;
            entry.rows = rows;
            entry.rowBytes = rowBytes;
            entry.bytes.assign(static_cast<size_t>(rowBytes) * rows, 0);
            entry.coverage.assign(static_cast<size_t>(columns) * rows, 0);
            found = g_cache.emplace(key, std::move(entry)).first;
            g_cachedBytes += found->second.bytes.size();
          }
          CacheEntry& entry = found->second;
          if (entry.rowBytes != rowBytes || entry.rows != rows || entry.columns != columns) continue;
          for (uint32_t row = 0; row < tileRows; ++row) {
            const size_t offset = mipOffset + static_cast<size_t>(y + row) * rowBytes +
                                  static_cast<size_t>(x) * blockBytes;
            std::memcpy(entry.bytes.data() + static_cast<size_t>(y + row) * rowBytes +
                            static_cast<size_t>(x) * blockBytes,
                        pixels.data() + offset, copyBytes);
            std::fill_n(entry.coverage.begin() + (y + row) * columns + x, tileColumns, 1);
          }
          entry.tick = GetTickCount64();
        }
      }
      mipOffset += mipBytes;
    }
  }
}

uint32_t MergeTextureTiles(const D3D12_RESOURCE_DESC& desc, uint32_t format, bool cube,
                           const std::vector<uint8_t>& source, std::vector<uint8_t>& destination) {
  const uint32_t blockBytes = BlockBytes(format);
  if (!IsSwizzledTextureLayout(desc.Layout) || blockBytes == 0 ||
      source.size() != destination.size()) {
    return 0;
  }
  const uint32_t tileWidth = 1024 / blockBytes;
  constexpr uint32_t kTileHeight = 64;
  uint32_t restored = 0;
  size_t mipOffset = 0;
  for (uint32_t layer = 0; layer < desc.DepthOrArraySize / (cube ? 6 : 1); ++layer) {
    for (uint32_t mip = 0; mip < desc.MipLevels; ++mip) {
      const uint32_t width = (std::max)(1u, static_cast<uint32_t>(desc.Width) >> mip);
      const uint32_t height = (std::max)(1u, desc.Height >> mip);
      const uint32_t columns = (width + 3) / 4;
      const uint32_t rows = (height + 3) / 4;
      const uint32_t rowBytes = columns * blockBytes;
      const size_t mipBytes = static_cast<size_t>(rowBytes) * rows;
      if (mipOffset > destination.size() || mipBytes > destination.size() - mipOffset) return restored;
      for (uint32_t ty = 0; ty < (rows + kTileHeight - 1) / kTileHeight; ++ty) {
        for (uint32_t tx = 0; tx < (columns + tileWidth - 1) / tileWidth; ++tx) {
          const uint32_t x = tx * tileWidth;
          const uint32_t y = ty * kTileHeight;
          const uint32_t tileColumns = (std::min)(tileWidth, columns - x);
          const uint32_t tileRows = (std::min)(kTileHeight, rows - y);
          const uint32_t copyBytes = tileColumns * blockBytes;
          bool empty = true;
          bool sourceEmpty = true;
          for (uint32_t row = 0; row < tileRows; ++row) {
            const size_t offset = mipOffset + (y + row) * rowBytes + x * blockBytes;
            empty = std::all_of(destination.begin() + offset, destination.begin() + offset + copyBytes,
                                [](uint8_t value) { return value == 0; }) &&
                    empty;
            sourceEmpty = std::all_of(source.begin() + offset, source.begin() + offset + copyBytes,
                                      [](uint8_t value) { return value == 0; }) &&
                          sourceEmpty;
          }
          if (!empty || sourceEmpty) continue;
          for (uint32_t row = 0; row < tileRows; ++row) {
            const size_t offset = mipOffset + (y + row) * rowBytes + x * blockBytes;
            std::memcpy(destination.data() + offset, source.data() + offset, copyBytes);
          }
          ++restored;
        }
      }
      mipOffset += mipBytes;
    }
  }
  return restored;
}

bool IsSwizzledTextureLayout(uint32_t layout) {
  // 2 = 64KB_UNDEFINED_SWIZZLE (what this engine actually uses), 3 = 64KB_STANDARD_SWIZZLE.
  return layout == D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE ||
         layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE;
}

// ---------------------------------------------------------------------------------------------
// Upload snapshots.
// ---------------------------------------------------------------------------------------------
namespace {

constexpr uint64_t kSnapshotCapacity = 256ull * 1024 * 1024;
constexpr uint32_t kMaxSnapshots = 262144;

struct Snapshot {
  uintptr_t destination = 0;
  uint32_t subresource = 0;
  uint32_t blockX = 0;
  uint32_t blockY = 0;
  uint32_t columns = 0;
  uint32_t rows = 0;
  uint32_t rowPitch = 0;
  uint64_t offset = 0;
};

std::mutex g_snapshotMutex;
std::vector<Snapshot> g_snapshots;
uint64_t g_snapshotUsed = 0;
ID3D12Resource* g_snapshotBuffer = nullptr;
bool g_snapshotUnavailable = false;
std::atomic<uint64_t> g_snapshotDropped{0};

uint64_t Align256(uint64_t value) { return (value + 255) & ~static_cast<uint64_t>(255); }

}  // namespace

ID3D12Resource* BeginTextureSnapshot(uint32_t rowPitch, uint32_t rows, uint64_t& offset) {
  offset = 0;
  if (rowPitch == 0 || rows == 0) return nullptr;
  std::lock_guard lock(g_snapshotMutex);
  if (g_snapshotUnavailable) return nullptr;
  if (g_snapshotBuffer == nullptr) {
    auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
    if (device == nullptr) return nullptr;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                               D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = kSnapshotCapacity;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buffer = nullptr;
    if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&buffer))) ||
        buffer == nullptr) {
      g_snapshotUnavailable = true;
      _MESSAGE("%s: texture snapshot buffer could not be created; upload capture is off",
               kPluginName);
      return nullptr;
    }
    g_snapshotBuffer = buffer;
    _MESSAGE("%s: texture snapshot buffer ready (%llu bytes)", kPluginName,
             static_cast<unsigned long long>(kSnapshotCapacity));
  }
  const uint64_t bytes = static_cast<uint64_t>(rowPitch) * rows;
  if (g_snapshotUsed + bytes > kSnapshotCapacity || g_snapshots.size() >= kMaxSnapshots) {
    g_snapshotDropped.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  offset = g_snapshotUsed;
  g_snapshotUsed += Align256(bytes);
  return g_snapshotBuffer;
}

void CommitTextureSnapshot(uintptr_t destination, uint32_t subresource, uint32_t blockX,
                           uint32_t blockY, uint32_t columns, uint32_t rows, uint32_t rowPitch,
                           uint64_t offset) {
  if (destination == 0 || columns == 0 || rows == 0) return;
  std::lock_guard lock(g_snapshotMutex);
  if (g_snapshots.size() >= kMaxSnapshots) return;
  Snapshot snapshot;
  snapshot.destination = destination;
  snapshot.subresource = subresource;
  snapshot.blockX = blockX;
  snapshot.blockY = blockY;
  snapshot.columns = columns;
  snapshot.rows = rows;
  snapshot.rowPitch = rowPitch;
  snapshot.offset = offset;
  g_snapshots.push_back(snapshot);
}

void DrainTextureSnapshots() {
  std::vector<Snapshot> pending;
  ID3D12Resource* buffer = nullptr;
  {
    std::lock_guard lock(g_snapshotMutex);
    if (g_snapshots.empty() || g_snapshotBuffer == nullptr) return;
    pending.swap(g_snapshots);
    buffer = g_snapshotBuffer;
  }
  uint8_t* mapped = nullptr;
  const D3D12_RANGE range{0, static_cast<SIZE_T>(g_snapshotUsed)};
  if (FAILED(buffer->Map(0, &range, reinterpret_cast<void**>(&mapped))) || mapped == nullptr) {
    _MESSAGE("%s: texture snapshot drain failed to map the readback buffer", kPluginName);
    return;
  }
  uint32_t merged = 0;
  {
    std::lock_guard lock(g_mutex);
    for (const Snapshot& snapshot : pending) {
      TextureInfo info{};
      if (!GetTextureInfoForResource(snapshot.destination, &info) || info.mips == 0) continue;
      const uint32_t blockBytes = BlockBytes(info.format);
      if (blockBytes == 0) continue;
      const uint32_t mip = snapshot.subresource % info.mips;
      const uint32_t width = (std::max)(1u, info.width >> mip);
      const uint32_t height = (std::max)(1u, info.height >> mip);
      const uint32_t columns = (width + 3) / 4;
      const uint32_t rows = (height + 3) / 4;
      const uint32_t rowBytes = columns * blockBytes;
      if (snapshot.blockX >= columns || snapshot.blockY >= rows ||
          snapshot.columns > columns - snapshot.blockX ||
          snapshot.rows > rows - snapshot.blockY) {
        continue;
      }
      const auto key = std::make_pair(snapshot.destination, snapshot.subresource);
      auto found = g_cache.find(key);
      if (found == g_cache.end()) {
        RemoveOldest(static_cast<uint64_t>(rowBytes) * rows);
        if (g_cachedBytes + static_cast<uint64_t>(rowBytes) * rows > kMaxCacheBytes) continue;
        CacheEntry entry;
        entry.resource = snapshot.destination;
        entry.subresource = snapshot.subresource;
        entry.format = info.format;
        entry.columns = columns;
        entry.rows = rows;
        entry.rowBytes = rowBytes;
        entry.bytes.assign(static_cast<size_t>(rowBytes) * rows, 0);
        entry.coverage.assign(static_cast<size_t>(columns) * rows, 0);
        found = g_cache.emplace(key, std::move(entry)).first;
        g_cachedBytes += found->second.bytes.size();
      }
      CacheEntry& entry = found->second;
      if (entry.rowBytes != rowBytes || entry.rows != rows || entry.columns != columns) continue;
      for (uint32_t row = 0; row < snapshot.rows; ++row) {
        const uint8_t* source = mapped + snapshot.offset +
                                static_cast<uint64_t>(row) * snapshot.rowPitch;
        uint8_t* destinationBytes = entry.bytes.data() +
                                     static_cast<size_t>(snapshot.blockY + row) * rowBytes +
                                     snapshot.blockX * blockBytes;
        std::memcpy(destinationBytes, source, static_cast<size_t>(snapshot.columns) * blockBytes);
        std::fill_n(entry.coverage.begin() + (snapshot.blockY + row) * columns + snapshot.blockX,
                    snapshot.columns, 1);
      }
      entry.tick = GetTickCount64();
      ++merged;
    }
  }
  buffer->Unmap(0, nullptr);
  _MESSAGE("%s: texture snapshots drained %zu entr(ies), %u merged, %llu dropped", kPluginName,
           pending.size(), merged,
           static_cast<unsigned long long>(g_snapshotDropped.load()));
}
