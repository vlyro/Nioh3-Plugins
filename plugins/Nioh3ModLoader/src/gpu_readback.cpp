#include "gpu_readback.h"

#include <d3d12.h>

#include <limits>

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

  ~State() {
    if (event != nullptr) CloseHandle(event);
    Release(fence);
    Release(list);
    Release(allocator);
    Release(queue);
    Release(device);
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
  delete state_;
}

bool GpuReadback::Initialize(std::string& error) {
  error.clear();
  if (state_ != nullptr && state_->device != nullptr) return true;
  if (state_ == nullptr) state_ = new State;
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr) return Fail(error, "D3D12 device is not available yet");
  state_->device = device;
  state_->device->AddRef();

  D3D12_COMMAND_QUEUE_DESC queueDesc{};
  queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  HRESULT result = state_->device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&state_->queue));
  if (FAILED(result)) return Fail(error, HResultError("CreateCommandQueue", result));
  result = state_->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&state_->allocator));
  if (FAILED(result)) return Fail(error, HResultError("CreateCommandAllocator", result));
  result = state_->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, state_->allocator,
                                             nullptr, IID_PPV_ARGS(&state_->list));
  if (FAILED(result)) return Fail(error, HResultError("CreateCommandList", result));
  result = state_->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state_->fence));
  if (FAILED(result)) return Fail(error, HResultError("CreateFence", result));
  state_->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (state_->event == nullptr) return Fail(error, "CreateEvent failed");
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

  ID3D12Resource* readback = state_->CreateBuffer(size, error);
  if (readback == nullptr) return false;
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
  state_->list->CopyBufferRegion(readback, 0, resource, offset, size);
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
  if (!state_->Execute(error)) {
    Release(readback);
    return false;
  }

  uint8_t* mapped = nullptr;
  D3D12_RANGE range{0, static_cast<SIZE_T>(size)};
  const HRESULT result = readback->Map(0, &range, reinterpret_cast<void**>(&mapped));
  if (FAILED(result) || mapped == nullptr) {
    error = HResultError("readback Map", result);
    Release(readback);
    return false;
  }
  data.resize(static_cast<size_t>(size));
  std::memcpy(data.data(), mapped, data.size());
  readback->Unmap(0, nullptr);
  Release(readback);
  return true;
}

bool GpuReadback::ReadTextureOnce(uintptr_t resourceAddress, DdsImage& image, std::string& error) {
  image.pixels.clear();
  error.clear();
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  if (resource == nullptr || state_ == nullptr || state_->device == nullptr) {
    return Fail(error, "readback is not initialized or the texture is null");
  }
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
  const TextureUploadRestoreResult restored =
      RestoreTextureUploads(resourceAddress, desc, image.format, image.cube, image.pixels);
  if (restored.restoredTiles != 0) {
    _MESSAGE("%s: restored %u tile(s) from captured upload bytes; %u empty tile(s) remain",
             kPluginName, restored.restoredTiles, restored.emptyTiles);
  }
  for (uint32_t depth = 0; depth < 3; ++depth) {
    const uintptr_t sourceResource = FindTextureUploadSource(resourceAddress, 0);
    if (sourceResource == 0) break;
    DdsImage sourceImage = image;
    const bool readSource = ReadTextureOnce(sourceResource, sourceImage, error);
    if (!readSource) {
      _MESSAGE("%s: source texture readback failed 0x%llX -> 0x%llX: %s", kPluginName,
               static_cast<unsigned long long>(sourceResource),
               static_cast<unsigned long long>(resourceAddress), error.c_str());
      error.clear();
      reinterpret_cast<ID3D12Resource*>(sourceResource)->Release();
      break;
    }
    const uint32_t merged =
        MergeTextureTiles(desc, image.format, image.cube, sourceImage.pixels, image.pixels);
    _MESSAGE("%s: source texture readback 0x%llX -> 0x%llX restored=%u", kPluginName,
             static_cast<unsigned long long>(sourceResource),
             static_cast<unsigned long long>(resourceAddress), merged);
    reinterpret_cast<ID3D12Resource*>(sourceResource)->Release();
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
