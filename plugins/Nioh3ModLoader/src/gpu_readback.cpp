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

// Counts contiguous chunks (64KB tiles) that contain no data at all.
uint32_t CountZeroChunks(const uint8_t* data, uint64_t bytes, uint64_t chunk) {
  if (data == nullptr || chunk == 0 || bytes < chunk) return 0;
  uint32_t zero = 0;
  for (uint64_t offset = 0; offset + chunk <= bytes; offset += chunk) {
    bool empty = true;
    for (uint64_t index = 0; index < chunk; ++index) {
      if (data[offset + index] != 0) {
        empty = false;
        break;
      }
    }
    if (empty) ++zero;
  }
  return zero;
}

// A 64KB standard swizzle tile is always 1024 bytes wide and 64 block rows tall.
uint32_t CountZeroTiles(const uint8_t* mip, uint32_t columns, uint32_t rows, uint32_t blockBytes) {  const uint32_t tileWidth = 1024 / blockBytes;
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

// Cross-check used before the tiled read is allowed to replace anything: every tile that carries
// pixels in both reads must be byte identical. A zero conflict count proves both reads agree on
// the layout, so the tiles that are non-zero in only one of them are genuinely missing from the
// other rather than misplaced.
void CompareMipTiles(const uint8_t* linear, const uint8_t* tiled, uint32_t columns, uint32_t rows,
                     uint32_t blockBytes, uint32_t& agreed, uint32_t& conflicted) {
  agreed = 0;
  conflicted = 0;
  const uint32_t tileWidth = 1024 / blockBytes;
  const uint32_t rowBytes = columns * blockBytes;
  for (uint32_t ty = 0; ty * 64 < rows; ++ty) {
    for (uint32_t tx = 0; tx * tileWidth < columns; ++tx) {
      const uint32_t x = tx * tileWidth;
      const uint32_t y = ty * 64;
      const uint32_t tileColumns = (std::min)(tileWidth, columns - x);
      const uint32_t tileRows = (std::min)(64u, rows - y);
      bool linearEmpty = true;
      bool tiledEmpty = true;
      bool equal = true;
      for (uint32_t row = 0; row < tileRows; ++row) {
        const size_t offset = static_cast<size_t>(y + row) * rowBytes + x * blockBytes;
        const uint32_t bytes = tileColumns * blockBytes;
        for (uint32_t index = 0; index < bytes; ++index) {
          const uint8_t a = linear[offset + index];
          const uint8_t b = tiled[offset + index];
          if (a != 0) linearEmpty = false;
          if (b != 0) tiledEmpty = false;
          if (a != b) equal = false;
        }
      }
      if (linearEmpty || tiledEmpty) continue;
      if (equal) {
        ++agreed;
      } else {
        ++conflicted;
      }
    }
  }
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

// --- Sampling probe ---------------------------------------------------------------------------
// CopyTextureRegion out of a resource created with D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE is
// not a defined operation, so a zero in the copy could mean either "the tile holds zeros" or "the
// copy did not un-swizzle it". Shading with the resource is the only path the game itself uses, so
// it is the one that settles the question.
using D3DCompileFn = long(__stdcall*)(const void* source, size_t size, const char* name,
                                      const void* defines, void* include, const char* entry,
                                      const char* target, unsigned flags1, unsigned flags2,
                                      void** code, void** errors);

D3DCompileFn GetD3DCompile() {
  static D3DCompileFn cached = nullptr;
  static bool tried = false;
  if (tried) return cached;
  tried = true;
  HMODULE module = GetModuleHandleW(L"d3dcompiler_47.dll");
  if (module == nullptr) module = LoadLibraryW(L"d3dcompiler_47.dll");
  if (module == nullptr) return nullptr;
  cached = reinterpret_cast<D3DCompileFn>(GetProcAddress(module, "D3DCompile"));
  return cached;
}

// Resolved from d3d12.dll instead of linking d3d12.lib, which this target does not pull in.
using SerializeSignatureFn = long(__stdcall*)(const D3D12_ROOT_SIGNATURE_DESC*, int, ID3DBlob**,
                                              ID3DBlob**);

SerializeSignatureFn GetSerializeRootSignature() {
  static SerializeSignatureFn cached = nullptr;
  static bool tried = false;
  if (tried) return cached;
  tried = true;
  HMODULE module = GetModuleHandleW(L"d3d12.dll");
  if (module == nullptr) return nullptr;
  cached = reinterpret_cast<SerializeSignatureFn>(
      GetProcAddress(module, "D3D12SerializeRootSignature"));
  return cached;
}

void ReleaseDelegate(void* object) {
  if (object == nullptr) return;
  auto** vtable = *reinterpret_cast<void***>(object);
  using Fn = unsigned long(__stdcall*)(void*);
  reinterpret_cast<Fn>(vtable[2])(object);
}

const void* BlobData(void* blob) {
  auto** vtable = *reinterpret_cast<void***>(blob);
  using Fn = const void*(__stdcall*)(void*);
  return reinterpret_cast<Fn>(vtable[3])(blob);
}

size_t BlobSize(void* blob) {
  auto** vtable = *reinterpret_cast<void***>(blob);
  using Fn = size_t(__stdcall*)(void*);
  return reinterpret_cast<Fn>(vtable[4])(blob);
}

DXGI_FORMAT SampledFormat(DXGI_FORMAT format) {
  switch (format) {
    case DXGI_FORMAT_BC1_TYPELESS: return DXGI_FORMAT_BC1_UNORM;
    case DXGI_FORMAT_BC2_TYPELESS: return DXGI_FORMAT_BC2_UNORM;
    case DXGI_FORMAT_BC3_TYPELESS: return DXGI_FORMAT_BC3_UNORM;
    case DXGI_FORMAT_BC4_TYPELESS: return DXGI_FORMAT_BC4_UNORM;
    case DXGI_FORMAT_BC5_TYPELESS: return DXGI_FORMAT_BC5_UNORM;
    case DXGI_FORMAT_BC6H_TYPELESS: return DXGI_FORMAT_BC6H_UF16;
    case DXGI_FORMAT_BC7_TYPELESS: return DXGI_FORMAT_BC7_UNORM;
    default: return format;
  }
}

constexpr char kProbeSource[] = R"(
static const float2 g_pos[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };
struct VSOut { float4 pos : SV_Position; };
VSOut VSMain(uint id : SV_VertexID) {
  VSOut o;
  o.pos = float4(g_pos[id], 0.0, 1.0);
  return o;
}
Texture2D<float4> Tex : register(t0);
SamplerState Smp : register(s0);
float4 PSMain(float4 pos : SV_POSITION) : SV_Target {
  uint w = 0, h = 0, mips = 0;
  Tex.GetDimensions(0, w, h, mips);
  // SV_Position is already the pixel centre (x + 0.5), so floor() yields the texel index and the
  // extra half texel puts the fetch exactly on that texel. Adding 0.5 to pos instead would shift
  // the image by one texel and pull a neighbouring tile's data into an empty tile's edge.
  float2 uv = (floor(pos.xy) + 0.5) / float2(max(w, 1u), max(h, 1u));
  return Tex.SampleLevel(Smp, uv, 0.0);
}
)";

}  // namespace


struct GpuReadback::State {
  ID3D12Device* device = nullptr;
  ID3D12CommandQueue* queue = nullptr;
  ID3D12CommandAllocator* allocator = nullptr;
  ID3D12GraphicsCommandList* list = nullptr;
  ID3D12Fence* fence = nullptr;
  HANDLE event = nullptr;
  uint64_t fenceValue = 0;

  // One readback at a time. Recursive because a public entry point (ReadTextureOnce) re-enters
  // private helpers (ReadTiledMip0 / ProbeMip0Tiles) that take the same lock.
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
                                uint32_t format, uint32_t layout, std::vector<uint8_t>& out,
                                std::string& error) {
  out.clear();
  error.clear();
  if (state_ == nullptr || state_->device == nullptr || resourceAddress == 0) return false;
  // The queue/allocator/fence are shared, so one readback runs at a time.
  std::lock_guard lock(state_->mutex);
  // The engine uses D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE (2); the standard flag below is
  // only defined for 64KB_STANDARD_SWIZZLE (3), so for 2 the tiles are copied unchanged. That is
  // still a legal CopyTiles and answers whether the "missing" tiles hold data at all.
  if (!IsSwizzledTextureLayout(layout)) return false;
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
                          layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE
                              ? D3D12_TILE_COPY_FLAG_SWIZZLED_TILED_RESOURCE_TO_LINEAR_BUFFER
                              : D3D12_TILE_COPY_FLAG_NONE);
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

bool GpuReadback::ProbeMip0Tiles(uintptr_t resourceAddress, uint32_t blockBytes,
                                 std::vector<uint8_t>& tileNonZero, uint32_t& gridX,
                                 uint32_t& gridY, std::string& error) {
  tileNonZero.clear();
  gridX = 0;
  gridY = 0;
  error.clear();
  if (state_ == nullptr || state_->device == nullptr || resourceAddress == 0) return false;
  if (blockBytes != 8 && blockBytes != 16) return false;
  // The queue/allocator/fence are shared, so one readback runs at a time.
  std::lock_guard lock(state_->mutex);
  auto* resource = reinterpret_cast<ID3D12Resource*>(resourceAddress);
  const D3D12_RESOURCE_DESC desc = resource->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width == 0 ||
      desc.Width > 4096 || desc.Height == 0 || desc.Height > 4096) {
    return false;
  }
  const uint32_t width = static_cast<uint32_t>(desc.Width);
  const uint32_t height = desc.Height;

  ID3D12RootSignature* signature = nullptr;
  ID3D12PipelineState* pipeline = nullptr;
  ID3D12DescriptorHeap* viewHeap = nullptr;
  ID3D12DescriptorHeap* targetHeap = nullptr;
  ID3D12Resource* target = nullptr;
  ID3D12Resource* readback = nullptr;
  void* vertexShader = nullptr;
  void* pixelShader = nullptr;
  auto cleanup = [&]() {
    Release(readback);
    Release(target);
    Release(targetHeap);
    Release(viewHeap);
    Release(pipeline);
    Release(signature);
    ReleaseDelegate(vertexShader);
    ReleaseDelegate(pixelShader);
  };

  const D3DCompileFn compile = GetD3DCompile();
  if (compile == nullptr) {
    return Fail(error, "D3DCompile is not available; sampling probe skipped");
  }
  if (compile(kProbeSource, sizeof(kProbeSource) - 1, "texture_probe", nullptr, nullptr, "VSMain",
              "vs_5_1", 0, 0, &vertexShader, nullptr) < 0 ||
      vertexShader == nullptr ||
      compile(kProbeSource, sizeof(kProbeSource) - 1, "texture_probe", nullptr, nullptr, "PSMain",
              "ps_5_1", 0, 0, &pixelShader, nullptr) < 0 ||
      pixelShader == nullptr) {
    cleanup();
    return Fail(error, "texture probe shaders did not compile");
  }

  D3D12_DESCRIPTOR_RANGE range{};
  range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  range.NumDescriptors = 1;
  range.BaseShaderRegister = 0;
  range.RegisterSpace = 0;
  range.OffsetInDescriptorsFromTableStart = 0;
  D3D12_ROOT_PARAMETER parameter{};
  parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  parameter.DescriptorTable.NumDescriptorRanges = 1;
  parameter.DescriptorTable.pDescriptorRanges = &range;
  parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_STATIC_SAMPLER_DESC sampler{};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
  sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  sampler.MaxAnisotropy = 1;
  sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
  sampler.MinLOD = 0;
  sampler.MaxLOD = D3D12_FLOAT32_MAX;
  sampler.ShaderRegister = 0;
  sampler.RegisterSpace = 0;
  sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  D3D12_ROOT_SIGNATURE_DESC signatureDesc{};
  signatureDesc.NumParameters = 1;
  signatureDesc.pParameters = &parameter;
  signatureDesc.NumStaticSamplers = 1;
  signatureDesc.pStaticSamplers = &sampler;
  signatureDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

  ID3DBlob* serialized = nullptr;
  ID3DBlob* signatureErrors = nullptr;
  const SerializeSignatureFn serializeRootSignature = GetSerializeRootSignature();
  const HRESULT serialize =
      serializeRootSignature != nullptr
          ? serializeRootSignature(&signatureDesc, D3D_ROOT_SIGNATURE_VERSION_1_0, &serialized,
                                   &signatureErrors)
          : E_FAIL;
  if (FAILED(serialize) || serialized == nullptr) {
    if (signatureErrors != nullptr) signatureErrors->Release();
    cleanup();
    return Fail(error, HResultError("D3D12SerializeRootSignature", serialize));
  }
  HRESULT result = state_->device->CreateRootSignature(
      0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&signature));
  serialized->Release();
  if (signatureErrors != nullptr) signatureErrors->Release();
  if (FAILED(result)) {
    cleanup();
    return Fail(error, HResultError("probe CreateRootSignature", result));
  }

  D3D12_GRAPHICS_PIPELINE_STATE_DESC pipelineDesc{};
  pipelineDesc.pRootSignature = signature;
  pipelineDesc.VS = {BlobData(vertexShader), BlobSize(vertexShader)};
  pipelineDesc.PS = {BlobData(pixelShader), BlobSize(pixelShader)};
  pipelineDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pipelineDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pipelineDesc.RasterizerState.DepthClipEnable = TRUE;
  pipelineDesc.RasterizerState.MultisampleEnable = FALSE;
  pipelineDesc.BlendState.RenderTarget[0].BlendEnable = FALSE;
  pipelineDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pipelineDesc.DepthStencilState.DepthEnable = FALSE;
  pipelineDesc.DepthStencilState.StencilEnable = FALSE;
  pipelineDesc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
  pipelineDesc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
  pipelineDesc.SampleMask = UINT_MAX;
  pipelineDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pipelineDesc.NumRenderTargets = 1;
  pipelineDesc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  pipelineDesc.SampleDesc.Count = 1;
  result = state_->device->CreateGraphicsPipelineState(&pipelineDesc, IID_PPV_ARGS(&pipeline));
  if (FAILED(result)) {
    cleanup();
    return Fail(error, HResultError("probe CreateGraphicsPipelineState", result));
  }

  D3D12_HEAP_PROPERTIES heapProperties{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                       D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
  D3D12_RESOURCE_DESC targetDesc{};
  targetDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  targetDesc.Width = width;
  targetDesc.Height = height;
  targetDesc.DepthOrArraySize = 1;
  targetDesc.MipLevels = 1;
  targetDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  targetDesc.SampleDesc.Count = 1;
  targetDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  targetDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  result = state_->device->CreateCommittedResource(
      &heapProperties, D3D12_HEAP_FLAG_NONE, &targetDesc, D3D12_RESOURCE_STATE_RENDER_TARGET,
      nullptr, IID_PPV_ARGS(&target));
  if (FAILED(result)) {
    cleanup();
    return Fail(error, HResultError("probe CreateCommittedResource(target)", result));
  }

  D3D12_DESCRIPTOR_HEAP_DESC viewHeapDesc{};
  viewHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  viewHeapDesc.NumDescriptors = 1;
  viewHeapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
  result = state_->device->CreateDescriptorHeap(&viewHeapDesc, IID_PPV_ARGS(&viewHeap));
  if (FAILED(result)) {
    cleanup();
    return Fail(error, HResultError("probe CreateDescriptorHeap(view)", result));
  }
  D3D12_DESCRIPTOR_HEAP_DESC targetHeapDesc{};
  targetHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  targetHeapDesc.NumDescriptors = 1;
  result = state_->device->CreateDescriptorHeap(&targetHeapDesc, IID_PPV_ARGS(&targetHeap));
  if (FAILED(result)) {
    cleanup();
    return Fail(error, HResultError("probe CreateDescriptorHeap(rtv)", result));
  }

  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  view.Format = SampledFormat(desc.Format);
  view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  view.Texture2D.MostDetailedMip = 0;
  view.Texture2D.MipLevels = 1;
  state_->device->CreateShaderResourceView(resource, &view, viewHeap->GetCPUDescriptorHandleForHeapStart());
  state_->device->CreateRenderTargetView(target, nullptr,
                                         targetHeap->GetCPUDescriptorHandleForHeapStart());

  D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
  uint32_t rowCount = 0;
  uint64_t rowSize = 0;
  uint64_t totalBytes = 0;
  state_->device->GetCopyableFootprints(&targetDesc, 0, 1, 0, &layout, &rowCount, &rowSize,
                                        &totalBytes);
  if (layout.Footprint.RowPitch == 0 || rowCount == 0 || totalBytes == 0) {
    cleanup();
    return Fail(error, "probe target has no copyable footprint");
  }
  readback = state_->CreateBuffer(totalBytes, error);
  if (readback == nullptr) {
    cleanup();
    return false;
  }

  Transition(state_->list, resource, D3D12_RESOURCE_STATE_COMMON,
             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
  ID3D12DescriptorHeap* heaps[] = {viewHeap};
  state_->list->SetDescriptorHeaps(1, heaps);
  state_->list->SetGraphicsRootSignature(signature);
  state_->list->SetPipelineState(pipeline);
  state_->list->SetGraphicsRootDescriptorTable(0, viewHeap->GetGPUDescriptorHandleForHeapStart());
  D3D12_VIEWPORT viewport{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f,
                          1.0f};
  D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
  state_->list->RSSetViewports(1, &viewport);
  state_->list->RSSetScissorRects(1, &scissor);
  const D3D12_CPU_DESCRIPTOR_HANDLE renderTarget =
      targetHeap->GetCPUDescriptorHandleForHeapStart();
  state_->list->OMSetRenderTargets(1, &renderTarget, FALSE, nullptr);
  state_->list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  state_->list->DrawInstanced(3, 1, 0, 0);
  Transition(state_->list, resource, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_COMMON);
  Transition(state_->list, target, D3D12_RESOURCE_STATE_RENDER_TARGET,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  D3D12_TEXTURE_COPY_LOCATION destination{};
  destination.pResource = readback;
  destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  destination.PlacedFootprint = layout;
  D3D12_TEXTURE_COPY_LOCATION source{};
  source.pResource = target;
  source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  source.SubresourceIndex = 0;
  state_->list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
  if (!state_->Execute(error)) {
    cleanup();
    return false;
  }

  uint8_t* mapped = nullptr;
  D3D12_RANGE mapRange{0, static_cast<SIZE_T>(totalBytes)};
  result = readback->Map(0, &mapRange, reinterpret_cast<void**>(&mapped));
  if (FAILED(result) || mapped == nullptr) {
    cleanup();
    return Fail(error, HResultError("probe Map", result));
  }
  const uint32_t tileWide = (1024 / blockBytes) * 4;
  const uint32_t tileHigh = 64 * 4;
  gridX = (width + tileWide - 1) / tileWide;
  gridY = (height + tileHigh - 1) / tileHigh;
  tileNonZero.assign(static_cast<size_t>(gridX) * gridY, 0);
  const uint32_t pixelStride = 4;
  for (uint32_t ty = 0; ty < gridY; ++ty) {
    for (uint32_t tx = 0; tx < gridX; ++tx) {
      const uint32_t x0 = tx * tileWide;
      const uint32_t y0 = ty * tileHigh;
      const uint32_t x1 = (std::min)(x0 + tileWide, width);
      const uint32_t y1 = (std::min)(y0 + tileHigh, height);
      bool found = false;
      for (uint32_t y = y0; y < y1 && !found; ++y) {
        const uint8_t* row = mapped + static_cast<uint64_t>(y) * layout.Footprint.RowPitch;
        for (uint32_t x = x0; x < x1; ++x) {
          const uint8_t* pixel = row + static_cast<uint64_t>(x) * pixelStride;
          if (pixel[0] != 0 || pixel[1] != 0 || pixel[2] != 0) {
            found = true;
            break;
          }
        }
      }
      tileNonZero[static_cast<size_t>(ty) * gridX + tx] = found ? 1 : 0;
    }
  }
  readback->Unmap(0, nullptr);
  cleanup();
  return true;
}

bool GpuReadback::ReadTextureOnce(uintptr_t resourceAddress, DdsImage& image, std::string& error) {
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

  // Diagnostics for the texture export investigation: everything below is about a single texture,
  // so the upload cache and tile-residency counters are pointed at it here.
  SetDiagnosticTextureResource(resourceAddress);
  LogTextureUploadStats(resourceAddress);
  uint32_t coverageTotal = 0;
  if (IsSwizzledTextureLayout(desc.Layout) && desc.MipLevels >= 1) {
    const uint32_t blockBytes = BlockByteCount(image.format);
    if (blockBytes != 0) {
      const uint32_t columns = ((std::max)(1u, static_cast<uint32_t>(desc.Width)) + 3) / 4;
      const uint32_t rows = ((std::max)(1u, desc.Height) + 3) / 4;
      const uint64_t mipBytes = static_cast<uint64_t>(columns) * blockBytes * rows;
      const uint32_t linearZero = CountZeroTiles(image.pixels.data(), columns, rows, blockBytes);
      const uint32_t tileColumnsWide = (std::max)(1u, 1024u / blockBytes);
      const uint32_t coverageGridX = (columns + tileColumnsWide - 1) / tileColumnsWide;
      const uint32_t coverageGridY = (rows + 63) / 64;
      coverageTotal = coverageGridX * coverageGridY;
      std::vector<uint8_t> tiled;
      std::string tiledError;
      // Only pay for the second submission when the first read actually lost something.
      if (linearZero != 0 &&
          ReadTiledMip0(resourceAddress, static_cast<uint32_t>(desc.Width), desc.Height, image.format,
                        desc.Layout, tiled, tiledError)) {
        if (tiled.size() == mipBytes) {
          if (desc.Layout == D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE) {
            const uint32_t tiledZero = CountZeroTiles(tiled.data(), columns, rows, blockBytes);
            uint32_t agreed = 0;
            uint32_t conflicted = 0;
            CompareMipTiles(image.pixels.data(), tiled.data(), columns, rows, blockBytes, agreed,
                            conflicted);
            _MESSAGE("%s: texture tiled read mip0 resource=0x%llX layout=%u zero-tiles region=%u tiled=%u agree=%u conflict=%u",
                     kPluginName, static_cast<unsigned long long>(resourceAddress), desc.Layout,
                     linearZero, tiledZero, agreed, conflicted);
            if (tiledZero < linearZero && conflicted == 0) {
              std::memcpy(image.pixels.data(), tiled.data(), static_cast<size_t>(mipBytes));
              _MESSAGE("%s: texture tiled read replaced mip0 resource=0x%llX (%u -> %u zero tiles)",
                       kPluginName, static_cast<unsigned long long>(resourceAddress), linearZero,
                       tiledZero);
            } else if (conflicted != 0) {
              _MESSAGE("%s: texture tiled read rejected resource=0x%llX: %u tile(s) disagree with the copy-region read",
                       kPluginName, static_cast<unsigned long long>(resourceAddress), conflicted);
            }
          } else {
            // Undefined swizzle: the 64KB tiles come back unswizzled only as opaque blobs, so the
            // useful measurement is how many of them carry any data at all.
            const uint32_t linearChunks = CountZeroChunks(image.pixels.data(), mipBytes, 65536);
            const uint32_t tiledChunks = CountZeroChunks(tiled.data(), mipBytes, 65536);
            _MESSAGE("%s: texture tiled read probe resource=0x%llX layout=%u zero-64k region=%u tiled=%u",
                     kPluginName, static_cast<unsigned long long>(resourceAddress), desc.Layout,
                     linearChunks, tiledChunks);
          }
        } else {
          _MESSAGE("%s: texture tiled read size mismatch resource=0x%llX got=%zu want=%llu",
                   kPluginName, static_cast<unsigned long long>(resourceAddress), tiled.size(),
                   static_cast<unsigned long long>(mipBytes));
        }
      } else if (linearZero != 0) {
        _MESSAGE("%s: texture tiled read unavailable resource=0x%llX layout=%u size=%ux%u zero=%u: %s",
                 kPluginName, static_cast<unsigned long long>(resourceAddress), desc.Layout,
                 static_cast<uint32_t>(desc.Width), desc.Height, linearZero,
                 tiledError.empty() ? "not tile aligned" : tiledError.c_str());
      }

      // Sampling probe. CopyTextureRegion out of a resource with an undefined swizzle layout is not
      // a defined operation, so "the copy returned zeros" and "the tile holds zeros" are different
      // claims, and only shading tells them apart - shading is the path the game itself uses.
      // It runs for every exported texture, including the ones with no zeros at all, because a
      // texture the copy read completely is the control that proves this probe samples the texture
      // instead of returning black for some unrelated reason.
      {
        std::vector<uint8_t> sampled;
        uint32_t gridX = 0;
        uint32_t gridY = 0;
        std::string probeError;
        if (ProbeMip0Tiles(resourceAddress, blockBytes, sampled, gridX, gridY, probeError)) {
          const uint32_t tileWidthBlocks = 1024 / blockBytes;
          const uint32_t rowBytes = columns * blockBytes;
          uint32_t bothZero = 0;
          uint32_t copyZeroSampleData = 0;
          uint32_t copyDataSampleZero = 0;
          uint32_t bothData = 0;
          uint32_t logged = 0;
          char losses[48] = {};
          size_t lossesLength = 0;
          for (uint32_t ty = 0; ty < gridY; ++ty) {
            for (uint32_t tx = 0; tx < gridX; ++tx) {
              const uint32_t x = tx * tileWidthBlocks;
              const uint32_t y = ty * 64;
              const uint32_t tileColumns = x >= columns ? 0 : (std::min)(tileWidthBlocks, columns - x);
              const uint32_t tileRows = y >= rows ? 0 : (std::min)(64u, rows - y);
              bool copyEmpty = true;
              for (uint32_t row = 0; row < tileRows && copyEmpty; ++row) {
                const uint8_t* bytes =
                    image.pixels.data() + static_cast<size_t>(y + row) * rowBytes + x * blockBytes;
                for (uint32_t index = 0; index < tileColumns * blockBytes; ++index) {
                  if (bytes[index] != 0) {
                    copyEmpty = false;
                    break;
                  }
                }
              }
              const bool sampleEmpty = sampled[static_cast<size_t>(ty) * gridX + tx] == 0;
              if (copyEmpty && sampleEmpty) {
                ++bothZero;
              } else if (copyEmpty) {
                ++copyZeroSampleData;
                if (logged < 6 && lossesLength + 12 < sizeof(losses)) {
                  const int written = std::snprintf(losses + lossesLength,
                                                    sizeof(losses) - lossesLength, "%s%u,%u",
                                                    logged == 0 ? "" : " ", tx, ty);
                  if (written > 0) lossesLength += static_cast<size_t>(written);
                  ++logged;
                }
              } else if (sampleEmpty) {
                ++copyDataSampleZero;
              } else {
                ++bothData;
              }
            }
          }
          _MESSAGE("%s: texture sample probe resource=0x%llX layout=%u grid=%ux%u both-zero=%u copy-zero-but-sampled=%u sampled-zero-but-copy=%u both-data=%u losses=[%s]",
                   kPluginName, static_cast<unsigned long long>(resourceAddress), desc.Layout, gridX,
                   gridY, bothZero, copyZeroSampleData, copyDataSampleZero, bothData, losses);
          if (copyZeroSampleData != 0) {
            _MESSAGE("%s: READBACK LOSS CONFIRMED resource=0x%llX: %u tile(s) hold pixels when shaded but read back as zeros",
                     kPluginName, static_cast<unsigned long long>(resourceAddress),
                     copyZeroSampleData);
          }
          if (bothData == 0 && linearZero == 0) {
            _MESSAGE("%s: SAMPLE PROBE SUSPECT resource=0x%llX: the copy read real data but the probe saw none, so the probe is not usable yet",
                     kPluginName, static_cast<unsigned long long>(resourceAddress));
          }
        } else if (!probeError.empty()) {
          _MESSAGE("%s: texture sample probe unavailable resource=0x%llX: %s", kPluginName,
                   static_cast<unsigned long long>(resourceAddress), probeError.c_str());
        }
      }
    }
  }
  // Replay every texture-to-texture upload captured during the session into the tile cache, and
  // fold this readback into it as well: the streaming texture only holds the tiles the current
  // view needed, so coverage grows every time the camera sees another part of it.
  DrainTextureSnapshots();
  const uint32_t accumulated =
      AccumulateTextureReadback(resourceAddress, desc, image.format, image.cube, image.pixels);
  const TextureUploadRestoreResult restored =
      RestoreTextureUploads(resourceAddress, desc, image.format, image.cube, image.pixels);
  if (accumulated != 0) {
    _MESSAGE("%s: texture accumulate resource=0x%llX this-read=%u cached-tiles=%u restored=%u remaining-empty=%u",
             kPluginName, static_cast<unsigned long long>(resourceAddress), accumulated,
             TextureCacheCoveredTiles(resourceAddress, desc, image.format, image.cube),
             restored.restoredTiles, restored.emptyTiles);
  }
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
