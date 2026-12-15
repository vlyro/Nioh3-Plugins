#include "gpu_readback.h"

#include <d3d12.h>

#include <algorithm>
#include <limits>
#include <mutex>

#include "d3d12_texture.h"
#include "texture_upload_cache.h"

namespace {

constexpr uint64_t kMaxReadbackBytes = 2ull * 1024 * 1024 * 1024;

template <class T>
void Release(T*& value) {
  if (value != nullptr) {
    value->Release();
    value = nullptr;
  }
}

std::string HResultError(const char* operation, HRESULT result) {
  char text[128] = {};
  std::snprintf(text, sizeof(text), "%s failed (hr=0x%08lX)", operation,
                static_cast<unsigned long>(result));
  return text;
}

uint32_t BlockByteCount(uint32_t format) {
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

// A 64KB standard swizzle tile is always 1024 bytes wide and 64 block rows tall.
uint32_t CountZeroTiles(const uint8_t* mip, uint32_t columns, uint32_t rows, uint32_t blockBytes) {
  const uint32_t tileWidth = 1024 / blockBytes;
  const uint32_t rowBytes = columns * blockBytes;
  uint32_t zero = 0;
  for (uint32_t ty = 0; ty * 64 < rows; ++ty) {
    for (uint32_t tx = 0; tx * tileWidth < columns; ++tx) {
      const uint32_t x = tx * tileWidth;
      const uint32_t y = ty * 64;
      const uint32_t tileColumns = (std::min)(tileWidth, columns - x);
      const uint32_t tileRows = (std::min)(64u, rows - y);
      bool empty = true;
      for (uint32_t row = 0; row < tileRows && empty; ++row) {
        const uint8_t* bytes = mip + static_cast<size_t>(y + row) * rowBytes + x * blockBytes;
        for (uint32_t index = 0; index < tileColumns * blockBytes; ++index) {
          if (bytes[index] != 0) {
            empty = false;
            break;
          }
        }
      }
      if (empty) ++zero;
    }
  }
  return zero;
}

// A fallback may fill empty tiles, but cannot change or discard any non-empty tile.
bool PreservesMipTiles(const uint8_t* linear, const uint8_t* tiled, uint32_t columns, uint32_t rows,
                       uint32_t blockBytes) {
  const uint32_t tileWidth = 1024 / blockBytes;
  const uint32_t rowBytes = columns * blockBytes;
  for (uint32_t ty = 0; ty * 64 < rows; ++ty) {
    for (uint32_t tx = 0; tx * tileWidth < columns; ++tx) {
      const uint32_t x = tx * tileWidth;
      const uint32_t y = ty * 64;
      const uint32_t tileColumns = (std::min)(tileWidth, columns - x);
      const uint32_t tileRows = (std::min)(64u, rows - y);
      bool linearEmpty = true;
      bool equal = true;
      for (uint32_t row = 0; row < tileRows; ++row) {
        const size_t offset = static_cast<size_t>(y + row) * rowBytes + x * blockBytes;
        const uint32_t bytes = tileColumns * blockBytes;
        for (uint32_t index = 0; index < bytes; ++index) {
          const uint8_t a = linear[offset + index];
          const uint8_t b = tiled[offset + index];
          if (a != 0) linearEmpty = false;
          if (a != b) equal = false;
        }
      }
      if (!linearEmpty && !equal) return false;
    }
  }
  return true;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
  D3D12_RESOURCE_BARRIER barrier{};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Transition.pResource = resource;
  barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  barrier.Transition.StateBefore = before;
  barrier.Transition.StateAfter = after;
  list->ResourceBarrier(1, &barrier);
}

bool Fail(std::string& error, const std::string& message) {
  error = message;
  return false;
}

}  // namespace


struct GpuReadback::State {
  ID3D12Device* device = nullptr;
  ID3D12CommandQueue* queue = nullptr;
  ID3D12CommandAllocator* allocator = nullptr;
  ID3D12GraphicsCommandList* list = nullptr;
  ID3D12Fence* fence = nullptr;
  HANDLE event = nullptr;
  uint64_t fenceValue = 0;

  // Source textures reuse the same queue while the destination readback holds the lock.
  std::recursive_mutex mutex;
  // Reused by ReadBuffer, which is the only hot caller (the geometry signature probe reads the
  // index and the vertex range of every draw it verifies). Creating a READBACK resource per read
  // put a GPU allocation in the middle of the replay thread; the buffer only ever grows.
  ID3D12Resource* staging = nullptr;
  uint64_t stagingCapacity = 0;

  ~State() {
    if (event != nullptr) CloseHandle(event);
    Release(staging);
    Release(fence);
    Release(list);
    Release(allocator);
    Release(queue);
    Release(device);
  }

  ID3D12Resource* AcquireStaging(uint64_t size, std::string& error) {
    if (staging != nullptr && stagingCapacity >= size) return staging;
    Release(staging);
    stagingCapacity = 0;
    staging = CreateBuffer(size, error);
    if (staging == nullptr) return nullptr;
    stagingCapacity = size;
    return staging;
  }

  ID3D12Resource* CreateBuffer(uint64_t size, std::string& error) {
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                               D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* buffer = nullptr;
    const HRESULT result = device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&buffer));
    if (FAILED(result)) {
      error = HResultError("CreateCommittedResource(readback)", result);
      return nullptr;
    }
    return buffer;
  }

  bool Execute(std::string& error) {
    HRESULT result = list->Close();
    if (FAILED(result)) return Fail(error, HResultError("command list Close", result));
    ID3D12CommandList* lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    const uint64_t completed = ++fenceValue;
    result = queue->Signal(fence, completed);
    if (FAILED(result)) return Fail(error, HResultError("queue Signal", result));
    if (fence->GetCompletedValue() < completed) {
      result = fence->SetEventOnCompletion(completed, event);
      if (FAILED(result)) return Fail(error, HResultError("SetEventOnCompletion", result));
      if (WaitForSingleObject(event, 30000) != WAIT_OBJECT_0) {
        return Fail(error, "GPU readback timed out");
      }
    }
    result = allocator->Reset();
    if (FAILED(result)) return Fail(error, HResultError("command allocator Reset", result));
    result = list->Reset(allocator, nullptr);
    if (FAILED(result)) return Fail(error, HResultError("command list Reset", result));
    return true;
  }
};

GpuReadback::GpuReadback() = default;

GpuReadback::~GpuReadback() {
  // The state is shared and lives for the process lifetime: a fresh command queue per readback cost
  // more than every readback it was used for, and tearing D3D12 objects down during DLL/process
  // shutdown is a crash risk with no upside.
  state_ = nullptr;
}

bool GpuReadback::Initialize(std::string& error) {
  error.clear();
  if (state_ != nullptr && state_->device != nullptr) return true;
  // Everything the plugin reads back goes through one queue, one allocator, one fence and one
  // event. Creating them per call was the single most expensive part of verifying a draw.
  static std::mutex initMutex;
  static State* shared = nullptr;
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr) return Fail(error, "D3D12 device is not available yet");
  {
    std::lock_guard lock(initMutex);
    if (shared == nullptr) {
      auto state = std::make_unique<State>();
      state->device = device;
      state->device->AddRef();
      D3D12_COMMAND_QUEUE_DESC queueDesc{};
      queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
      HRESULT result = state->device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&state->queue));
      if (FAILED(result)) return Fail(error, HResultError("CreateCommandQueue", result));
      result = state->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                     IID_PPV_ARGS(&state->allocator));
      if (FAILED(result)) return Fail(error, HResultError("CreateCommandAllocator", result));
      result = state->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                state->allocator, nullptr,
                                                IID_PPV_ARGS(&state->list));
      if (FAILED(result)) return Fail(error, HResultError("CreateCommandList", result));
      result = state->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence));
      if (FAILED(result)) return Fail(error, HResultError("CreateFence", result));
      state->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (state->event == nullptr) return Fail(error, "CreateEvent failed");
      shared = state.release();
      _MESSAGE("%s: gpu readback - single shared queue/fence ready", kPluginName);
    } else if (shared->device != device) {
      return Fail(error, "the D3D12 device changed");
    }
  }
  state_ = shared;
  return true;
}

bool GpuReadback::ReadBuffer(uintptr_t resourceAddress, uint64_t offset, uint64_t size,
                             std::vector<uint8_t>& data, std::string& error) {
  data.clear();
  error.clear();
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  if (resource == nullptr || state_ == nullptr || state_->device == nullptr) {
    return Fail(error, "readback is not initialized or the source is null");
  }
  if (size == 0 || size > kMaxReadbackBytes || size > std::numeric_limits<size_t>::max()) {
    return Fail(error, "invalid buffer readback size");
  }
  const D3D12_RESOURCE_DESC desc = resource->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || offset > desc.Width ||
      size > desc.Width - offset) {
    return Fail(error, "buffer readback range is outside the resource");
  }

  // One readback at a time, on the one shared queue (see Initialize).
  std::lock_guard lock(state_->mutex);
  ID3D12Resource* readback = state_->AcquireStaging(size, error);
  if (readback == nullptr) return false;
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  state_->list->CopyBufferRegion(readback, 0, resource, offset, size);
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  if (!state_->Execute(error)) return false;

  uint8_t* mapped = nullptr;
  D3D12_RANGE range{0, static_cast<SIZE_T>(size)};
  const HRESULT result = readback->Map(0, &range, reinterpret_cast<void**>(&mapped));
  if (FAILED(result) || mapped == nullptr) {
    error = HResultError("readback Map", result);
    return false;
  }
  data.resize(static_cast<size_t>(size));
  std::memcpy(data.data(), mapped, data.size());
  readback->Unmap(0, nullptr);
  return true;
}

bool GpuReadback::ReadTiledMip0(uintptr_t resourceAddress, uint32_t width, uint32_t height,
                                uint32_t format, std::vector<uint8_t>& out,
                                std::string& error) {
  out.clear();
  error.clear();
  if (state_ == nullptr || state_->device == nullptr || resourceAddress == 0) return false;
  // The queue/allocator/fence are shared, so one readback runs at a time.
  std::lock_guard lock(state_->mutex);
  const uint32_t blockBytes = BlockByteCount(format);
  if (blockBytes == 0) return false;
  const uint32_t columns = (width + 3) / 4;
  const uint32_t rows = (height + 3) / 4;
  const uint32_t tileWidth = 1024 / blockBytes;
  constexpr uint32_t kTileHeight = 64;
  // Only a mip that is made of whole 64KB tiles has a linear layout we can name. Smaller mips are
  // packed into shared tiles with their neighbours, so they are left to the copy-region path.
  if (columns % tileWidth != 0 || rows % kTileHeight != 0) return false;
  const uint64_t bytes = static_cast<uint64_t>(columns) * blockBytes * rows;
  if (bytes == 0 || bytes > kMaxReadbackBytes || bytes > std::numeric_limits<size_t>::max()) {
    return false;
  }
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  ID3D12Resource* readback = state_->CreateBuffer(bytes, error);
  if (readback == nullptr) return false;
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TILED_RESOURCE_COORDINATE coordinate{};
  coordinate.Subresource = 0;
  D3D12_TILE_REGION_SIZE region{};
  region.UseBox = TRUE;
  region.Width = columns / tileWidth;
  region.Height = rows / kTileHeight;
  region.Depth = 1;
  state_->list->CopyTiles(resource, &coordinate, &region, readback, 0,
                          D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER);
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  if (!state_->Execute(error)) {
    Release(readback);
    return false;
  }
  uint8_t* mapped = nullptr;
  D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)};
  const HRESULT result = readback->Map(0, &range, reinterpret_cast<void**>(&mapped));
  if (FAILED(result) || mapped == nullptr) {
    error = HResultError("tiled readback Map", result);
    Release(readback);
    return false;
  }
  out.assign(mapped, mapped + bytes);
  readback->Unmap(0, nullptr);
  Release(readback);
  return true;
}

bool GpuReadback::ReadTextureOnce(uintptr_t resourceAddress, DdsImage& image, std::string& error,
                                  unsigned depth) {
  image.pixels.clear();
  image.zeroMip0Tiles = 0;
  image.mip0TileCount = 0;
  error.clear();
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  if (resource == nullptr || state_ == nullptr || state_->device == nullptr) {
    return Fail(error, "readback is not initialized or the texture is null");
  }
  // The queue/allocator/fence are shared, so one readback runs at a time.
  std::lock_guard lock(state_->mutex);
  const D3D12_RESOURCE_DESC desc = resource->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width > UINT32_MAX ||
      desc.Height == 0 || desc.MipLevels == 0 || desc.DepthOrArraySize == 0) {
    return Fail(error, "only non-empty 2D textures can be exported");
  }
  if (image.cube && desc.DepthOrArraySize % 6 != 0) {
    return Fail(error, "cube texture does not contain a multiple of six layers");
  }
  image.width = static_cast<uint32_t>(desc.Width);
  image.height = desc.Height;
  image.mips = desc.MipLevels;
  image.arraySize = desc.DepthOrArraySize / (image.cube ? 6 : 1);
  image.format = DdsFormatFromResource(image.format != 0 ? image.format : desc.Format);

  struct Copy {
    uint32_t subresource = 0;
    uint32_t rows = 0;
    uint64_t rowSize = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
  };
  std::vector<Copy> copies;
  copies.reserve(static_cast<size_t>(desc.MipLevels) * desc.DepthOrArraySize);
  uint64_t readbackBytes = 0;
  for (uint32_t layer = 0; layer < desc.DepthOrArraySize; ++layer) {
    for (uint32_t mip = 0; mip < desc.MipLevels; ++mip) {
      Copy copy{};
      copy.subresource = mip + layer * desc.MipLevels;
      readbackBytes = (readbackBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                      ~static_cast<uint64_t>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
      uint64_t totalBytes = 0;
      state_->device->GetCopyableFootprints(&desc, copy.subresource, 1, readbackBytes, &copy.layout,
                                            &copy.rows, &copy.rowSize, &totalBytes);
      if (copy.layout.Footprint.RowPitch == 0 || copy.rows == 0 || copy.rowSize == 0 ||
          copy.layout.Offset > UINT64_MAX - totalBytes) {
        return Fail(error, "invalid texture subresource footprint");
      }
      readbackBytes = copy.layout.Offset + totalBytes;
      if (readbackBytes > kMaxReadbackBytes || readbackBytes > std::numeric_limits<size_t>::max()) {
        return Fail(error, "texture is too large to export");
      }
      copies.push_back(copy);
    }
  }
  if (copies.empty() || readbackBytes == 0) return Fail(error, "texture has no copyable subresources");

  ID3D12Resource* readback = state_->CreateBuffer(readbackBytes, error);
  if (readback == nullptr) return false;
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  for (const Copy& copy : copies) {
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = copy.layout;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = resource;
    source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    source.SubresourceIndex = copy.subresource;
    state_->list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
  }
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  if (!state_->Execute(error)) {
    Release(readback);
    return false;
  }

  uint8_t* mapped = nullptr;
  D3D12_RANGE range{0, static_cast<SIZE_T>(readbackBytes)};
  const HRESULT result = readback->Map(0, &range, reinterpret_cast<void**>(&mapped));
  if (FAILED(result) || mapped == nullptr) {
    error = HResultError("texture readback Map", result);
    Release(readback);
    return false;
  }
  for (const Copy& copy : copies) {
    const uint8_t* source = mapped + copy.layout.Offset;
    for (uint32_t row = 0; row < copy.rows; ++row) {
      const uint8_t* bytes = source + static_cast<uint64_t>(row) * copy.layout.Footprint.RowPitch;
      image.pixels.insert(image.pixels.end(), bytes, bytes + copy.rowSize);
    }
  }
  readback->Unmap(0, nullptr);
  Release(readback);

  uint32_t coverageTotal = 0;
  if (IsSwizzledTextureLayout(desc.Layout) && desc.MipLevels >= 1) {
    const uint32_t blockBytes = BlockByteCount(image.format);
    if (blockBytes != 0) {
      const uint32_t columns = ((std::max)(1u, static_cast<uint32_t>(desc.Width)) + 3) / 4;
      const uint32_t rows = ((std::max)(1u, desc.Height) + 3) / 4;
      const uint64_t mipBytes = static_cast<uint64_t>(columns) * blockBytes * rows;
      const uint32_t tileColumnsWide = (std::max)(1u, 1024u / blockBytes);
      const uint32_t coverageGridX = (columns + tileColumnsWide - 1) / tileColumnsWide;
      const uint32_t coverageGridY = (rows + 63) / 64;
      coverageTotal = coverageGridX * coverageGridY;
      if (desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
        const auto zeros = CountZeroTiles(image.pixels.data(), columns, rows, blockBytes);
        std::vector<uint8_t> tiled;
        std::string tiledError;
        if (zeros && ReadTiledMip0(resourceAddress, image.width, image.height, image.format, tiled, tiledError) &&
            tiled.size() == mipBytes && CountZeroTiles(tiled.data(), columns, rows, blockBytes) < zeros &&
            PreservesMipTiles(image.pixels.data(), tiled.data(), columns, rows, blockBytes)) {
          std::memcpy(image.pixels.data(), tiled.data(), tiled.size());
        }
      }
    }
  }
  // Replay every texture-to-texture upload captured during the session into the tile cache, and
  // fold this readback into it as well: the streaming texture only holds the tiles the current
  // view needed, so coverage grows every time the camera sees another part of it.
  DrainTextureSnapshots();
  AccumulateTextureReadback(resourceAddress, desc, image.format, image.cube, image.pixels);
  const TextureUploadRestoreResult restored =
      RestoreTextureUploads(resourceAddress, desc, image.format, image.cube, image.pixels);
  if (restored.restoredTiles != 0) {
    _MESSAGE("%s: restored %u tile(s) from captured upload bytes; %u empty tile(s) remain",
             kPluginName, restored.restoredTiles, restored.emptyTiles);
  }
  const uintptr_t sourceResource = depth < 3 ? FindTextureUploadSource(resourceAddress, 0) : 0;
  if (sourceResource) {
    DdsImage sourceImage;
    sourceImage.format = image.format;
    sourceImage.cube = image.cube;
    const bool readSource = ReadTextureOnce(sourceResource, sourceImage, error, depth + 1);
    reinterpret_cast<ID3D12Resource*>(sourceResource)->Release();
    if (!readSource) {
      _MESSAGE("%s: source texture readback failed 0x%llX -> 0x%llX: %s", kPluginName,
               static_cast<unsigned long long>(sourceResource),
               static_cast<unsigned long long>(resourceAddress), error.c_str());
      error.clear();
    } else {
      MergeTextureTiles(desc, image.format, image.cube, sourceImage.pixels, image.pixels);
    }
  }
  if (coverageTotal != 0) {
    const uint32_t blockBytes = BlockByteCount(image.format);
    const uint32_t columns = (image.width + 3) / 4;
    const uint32_t rows = (image.height + 3) / 4;
    image.zeroMip0Tiles = CountZeroTiles(image.pixels.data(), columns, rows, blockBytes);
    image.mip0TileCount = coverageTotal;
  }
  return true;
}

bool GpuReadback::ReadTexture(uintptr_t resourceAddress, DdsImage& image, std::string& error) {
  if (state_ == nullptr || state_->device == nullptr || resourceAddress == 0) {
    image.pixels.clear();
    return Fail(error, "readback is not initialized or the source is null");
  }
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  resource->AddRef();
  struct ResourceGuard {
    ID3D12Resource* resource;
    ~ResourceGuard() { resource->Release(); }
  } guard{resource};

  const DdsImage requested = image;
  DdsImage previous;
  for (uint32_t attempt = 0; attempt < 4; ++attempt) {
    DdsImage candidate = requested;
    if (!ReadTextureOnce(resourceAddress, candidate, error)) {
      image.pixels.clear();
      return false;
    }
    const bool same = attempt != 0 && candidate.width == previous.width &&
                      candidate.height == previous.height && candidate.mips == previous.mips &&
                      candidate.arraySize == previous.arraySize &&
                      candidate.format == previous.format && candidate.cube == previous.cube &&
                      candidate.zeroMip0Tiles == previous.zeroMip0Tiles &&
                      candidate.mip0TileCount == previous.mip0TileCount &&
                      candidate.pixels == previous.pixels;
    if (same) {
      image = std::move(candidate);
      _MESSAGE("%s: stable texture readback resource=0x%llX snapshots=%u", kPluginName,
               static_cast<unsigned long long>(resourceAddress), attempt + 1);
      return true;
    }
    previous = std::move(candidate);
    Sleep(100);
  }
  image.pixels.clear();
  return Fail(error, "texture changed throughout four readback snapshots; export was not written");
}
