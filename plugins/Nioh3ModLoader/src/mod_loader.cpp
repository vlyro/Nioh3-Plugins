#include "mod_loader.h"

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bc_convert.h"
#include "config.h"
#include "texture_subresource.h"
#include "d3d12_texture.h"
#include "geometry_signature.h"
#include "ktgl_views.h"
#include "own_mesh.h"
#include "plugin.h"
#include "source_set.h"
#include "texture_content.h"
#include "texture_upload_cache.h"
#include "tile_layout.h"

namespace {

constexpr uint32_t kMaxTextureRules = 128;
constexpr uint32_t kMaxArmedOverrides = 16;
constexpr uintptr_t kGpuBufferResourceOffset = 0x18;

bool IsTypelessFormat(uint32_t format) {
  switch (format) {
    case 1:   // R32G32B32A32_TYPELESS
    case 10:  // R16G16B16A16_TYPELESS
    case 15:  // R32G32_TYPELESS
    case 23:  // R10G10B10A2_TYPELESS
    case 27:  // R8G8B8A8_TYPELESS
    case 34:  // R16G16_TYPELESS
    case 48:  // R8G8_TYPELESS
    case 70:  // BC1_TYPELESS
    case 73:  // BC2_TYPELESS
    case 76:  // BC3_TYPELESS
    case 79:  // BC4_TYPELESS
    case 82:  // BC5_TYPELESS
    case 90:  // B8G8R8A8_TYPELESS
    case 94:  // BC6H_TYPELESS
    case 97:  // BC7_TYPELESS
      return true;
    default:
      return false;
  }
}

struct LoadedTexture {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mips = 1;
  uint32_t arraySize = 1;  // total slices, cube sources report layers * 6
  uint32_t format = 0;
  bool cube = false;
};

struct TextureRule {
  std::atomic<bool> ready{false};
  std::atomic<uintptr_t> resource{0};
  std::atomic<uint64_t> failedStamp{0};
  uint32_t shaderRegister = 0;
  uint32_t registerSpace = 0;
  uint64_t psHash = 0;
  uint32_t format = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mips = 0;
  uint32_t arraySize = 0;
  bool cube = false;
  std::filesystem::path path;
  uint64_t stamp = 0;
  LoadedTexture loaded;
};

struct HideSpec {
  uint32_t count = 0;
  uint32_t stride = 0;
  uint32_t start = 0;
  uint64_t vbHash = 0;
  uint64_t ibHash = 0;
  uint32_t firstVertex = 0;
  uint32_t vertexCount = 0;
  bool verified = false;
  uintptr_t verifiedVb = 0;
  uintptr_t verifiedIb = 0;
};

struct ModSlot {
  struct ProbeRejection {
    uintptr_t vb = 0;
    uintptr_t ib = 0;
    uint64_t nextTry = 0;
  };

  std::string key;
  std::filesystem::path iniPath;
  std::filesystem::path vbPath;
  std::filesystem::path ibPath;
  std::filesystem::path fmtPath;
  bool enabled = true;

  uint32_t count = 0;
  uint32_t stride = 0;
  uint32_t start = 0;
  uint32_t firstVertex = 0;
  uint32_t vertexCount = 0;
  uint64_t vbHash = 0;
  uint64_t ibHash = 0;
  uint64_t psHash = 0;

  std::atomic<bool> verified{false};
  std::atomic<bool> ready{false};
  std::atomic<bool> configured{false};
  std::atomic<bool> appliedLogged{false};
  // The engine hands the same mesh through view objects that change on a resource reload, so the
  // package is identified by the content hash of the pair that is being drawn and every accepted
  // pair is remembered here. `Contains` is the whole test: a pair the probe never accepted is not
  // the mesh this package replaces.
  std::atomic<SourceSetPtr> sources{std::shared_ptr<const SourceSet>()};
  std::atomic<uintptr_t> vb{0};
  std::atomic<uintptr_t> ib{0};
  std::atomic<uint64_t> vbBytes{0};
  std::atomic<uint64_t> ibBytes{0};
  std::atomic<uint32_t> indexCount{0};
  std::atomic<bool> index32{false};
  uint32_t builtStride = 0;  // vertex stride used to build the buffers (from the .fmt when present)
  uint64_t stamp = 0;
  bool buildFailed = false;
  MeshView vbView;
  MeshView ibView;
  // The reference view used to construct ours is pinned after the first build: the engine may
  // alternate its own view object per frame, and rebuilding on every switch overwrote a view that
  // the GPU could still be reading (visible as frame-to-frame flicker).
  uintptr_t vbViewRef = 0;
  uintptr_t ibViewRef = 0;
  std::atomic<bool> forceVbRebuild{false};
  std::atomic<bool> forceIbRebuild{false};
  // A reload replaces the engine's buffers but not their content. Re-adopting the pair keeps the
  // views alive without rebuilding them from scratch: the old view object is still valid.
  std::vector<HideSpec> hides;
  std::vector<std::shared_ptr<TextureRule>> textures;

  // Probe handoff from the replay thread (which sees the live draw) to the worker (which can do a
  // GPU readback). The replay thread only ever publishes a request; the worker validates it.
  std::atomic<uint32_t> probeSeq{0};
  std::atomic<uintptr_t> probeVb{0};
  std::atomic<uintptr_t> probeIb{0};
  std::atomic<uint32_t> probeCount{0};
  std::atomic<uint32_t> probeStride{0};
  std::atomic<uint32_t> probeStart{0};
  uint32_t probeSeen = 0;
  uint64_t probeNotBefore = 0;
  uint32_t probeLogs = 0;
  uint64_t lastAdoptTick = 0;
  uint32_t rejectionNext = 0;
  ProbeRejection rejections[8];
  uint32_t mismatchLogs = 0;
};

std::mutex g_mutex;
std::deque<std::unique_ptr<ModSlot>> g_storage;
using ModSnapshot = std::vector<ModSlot*>;
std::atomic<std::shared_ptr<const ModSnapshot>> g_snapshot{
    std::make_shared<const ModSnapshot>()};
bool g_initialized = false;

thread_local TextureOverrideArm g_armed[kMaxArmedOverrides];
thread_local uint32_t g_armedCount = 0;

std::atomic<uint64_t> g_diagVbSwaps{0};
std::atomic<uint64_t> g_diagIbSwaps{0};
std::atomic<uint64_t> g_diagDrawApplied{0};
std::atomic<uint64_t> g_diagDrawMissed{0};
std::atomic<uint64_t> g_diagAdopted{0};
std::atomic<uint64_t> g_diagProbes{0};
std::atomic<uint64_t> g_diagProbeMisses{0};
std::atomic<uint64_t> g_diagHides{0};
std::atomic<uint64_t> g_diagHideReverified{0};
std::atomic<uint64_t> g_diagTextureRewrites{0};
std::atomic<uint64_t> g_diagTextureUnknown{0};
std::atomic<uint64_t> g_diagTextureWrites{0};
std::atomic<uint64_t> g_diagTextureCopies{0};
std::atomic<uint64_t> g_diagTextureViews{0};
std::atomic<uint64_t> g_diagDescriptorCopies{0};
std::atomic<uint64_t> g_diagDescriptorFixes{0};
uint64_t g_lastDiagLog = 0;
// Set when a resource reload is detected; the worker then runs the same rescan the F9 hotkey does.
std::atomic<bool> g_rescanRequested{false};
uint64_t g_lastRescan = 0;

ID3D12CommandQueue* g_uploadQueue = nullptr;

template <class T>
struct ComPtr {
  T* value = nullptr;
  ~ComPtr() {
    if (value != nullptr) value->Release();
  }
  T* operator->() const { return value; }
  T* Detach() {
    T* result = value;
    value = nullptr;
    return result;
  }
};

std::shared_ptr<const ModSnapshot> GetSnapshot() {
  return g_snapshot.load(std::memory_order_acquire);
}

void Publish() {
  auto next = std::make_shared<ModSnapshot>();
  for (auto& slot : g_storage) {
    if (slot->configured.load(std::memory_order_acquire)) next->push_back(slot.get());
  }
  g_snapshot.store(next, std::memory_order_release);
}

uint64_t FileStamp(const std::filesystem::path& path) {
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error) return 0;
  const auto time = std::filesystem::last_write_time(path, error);
  if (error) return 0;
  uint64_t stamp = static_cast<uint64_t>(size);
  stamp ^= static_cast<uint64_t>(time.time_since_epoch().count()) * 1000003ull;
  return stamp == 0 ? 1 : stamp;
}

std::string ReadIni(const std::filesystem::path& ini, const char* section, const char* key) {
  char value[1024] = {};
  GetPrivateProfileStringA(section, key, "", value, sizeof(value), ini.string().c_str());
  return value;
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<uint8_t>& data) {
  std::ifstream stream(path, std::ios::binary);
  if (!stream) return false;
  stream.seekg(0, std::ios::end);
  const std::streamoff size = stream.tellg();
  if (size <= 0) return false;
  stream.seekg(0, std::ios::beg);
  data.resize(static_cast<size_t>(size));
  stream.read(reinterpret_cast<char*>(data.data()), size);
  return stream.good() || stream.eof();
}

std::string Lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return text;
}

uint64_t ParseNumber64(const std::string& text) {
  try {
    return std::stoull(text, nullptr, 0);
  } catch (...) {
    return 0;
  }
}

bool ParseMatch(const std::string& text, uint32_t& count, uint32_t& stride, uint32_t& start,
                uint64_t& vbHash, uint64_t& ibHash, uint32_t& first, uint32_t& vertices) {
  count = stride = start = first = vertices = 0;
  vbHash = ibHash = 0;
  std::vector<std::string> fields;
  size_t begin = 0;
  while (begin <= text.size()) {
    const size_t colon = text.find(':', begin);
    fields.push_back(text.substr(begin, colon == std::string::npos ? colon : colon - begin));
    if (colon == std::string::npos) break;
    begin = colon + 1;
  }
  if (fields.size() != 3 && fields.size() != 5 && fields.size() != 7) return false;
  count = static_cast<uint32_t>(ParseNumber64(fields[0]));
  stride = fields.size() > 1 ? static_cast<uint32_t>(ParseNumber64(fields[1])) : 0;
  start = fields.size() > 2 ? static_cast<uint32_t>(ParseNumber64(fields[2])) : 0;
  if (fields.size() >= 5) {
    vbHash = ParseNumber64(fields[3]);
    ibHash = ParseNumber64(fields[4]);
  }
  if (fields.size() == 7) {
    first = static_cast<uint32_t>(ParseNumber64(fields[5]));
    vertices = static_cast<uint32_t>(ParseNumber64(fields[6]));
  }
  return count != 0;
}

uint32_t ParseRegister(const std::string& text, uint32_t& space) {
  std::string value = Lower(text);
  if (!value.empty() && value[0] == 't') value.erase(0, 1);
  const size_t dash = value.find("-space");
  space = 0;
  if (dash != std::string::npos) {
    space = static_cast<uint32_t>(ParseNumber64(value.substr(dash + 6)));
    value.erase(dash);
  }
  return static_cast<uint32_t>(ParseNumber64(value));
}

// --- DDS -------------------------------------------------------------------

struct DdsInfo {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mips = 1;
  uint32_t arraySize = 1;
  uint32_t format = 0;
  size_t dataOffset = 128;
  bool cube = false;
};

uint32_t Read32(const std::vector<uint8_t>& data, size_t offset) {
  uint32_t value = 0;
  if (offset + sizeof(value) <= data.size()) std::memcpy(&value, data.data() + offset, sizeof(value));
  return value;
}

bool ParseDds(const std::vector<uint8_t>& data, DdsInfo& info, std::string& error) {
  if (data.size() < 128 || Read32(data, 0) != 0x20534444 || Read32(data, 4) != 124) {
    error = "not a DDS file";
    return false;
  }
  info.height = Read32(data, 12);
  info.width = Read32(data, 16);
  info.mips = std::max(1u, Read32(data, 28));
  const uint32_t fourCc = Read32(data, 84);
  if (fourCc == 0x30315844) {
    if (data.size() < 148 || Read32(data, 132) != 3) {
      error = "only 2D DDS textures are supported";
      return false;
    }
    info.format = Read32(data, 128);
    info.arraySize = std::max(1u, Read32(data, 140));
    info.cube = (Read32(data, 136) & 0x4) != 0;
    if (info.cube) info.arraySize *= 6;
    info.dataOffset = 148;
  } else {
    switch (fourCc) {
      case 0x31545844: info.format = DXGI_FORMAT_BC1_UNORM; break;
      case 0x33545844: info.format = DXGI_FORMAT_BC2_UNORM; break;
      case 0x35545844: info.format = DXGI_FORMAT_BC3_UNORM; break;
      case 0x31495441:
      case 0x55344342: info.format = DXGI_FORMAT_BC4_UNORM; break;
      case 0x32495441:
      case 0x55354342: info.format = DXGI_FORMAT_BC5_UNORM; break;
      default:
        error = "unsupported legacy DDS pixel format";
        return false;
    }
  }
  if (info.width == 0 || info.height == 0 || info.format == 0 || info.dataOffset >= data.size()) {
    error = "DDS has no usable pixel payload";
    return false;
  }
  return true;
}

HRESULT CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, uint64_t size,
                     D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out) {
  D3D12_HEAP_PROPERTIES heap{heapType, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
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
  return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr,
                                         IID_PPV_ARGS(&out.value));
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

// Serialises one upload/copy submission on the plugin's own queue and waits for it, so the caller
// can release the source buffer right afterwards.
bool SubmitAndWait(ID3D12Device* device, ID3D12GraphicsCommandList* list, const char* what,
                   std::string& error) {
  if (FAILED(list->Close())) {
    error = std::string(what) + ": command list Close failed";
    return false;
  }
  ID3D12CommandList* lists[] = {list};
  g_uploadQueue->ExecuteCommandLists(1, lists);
  ComPtr<ID3D12Fence> fence;
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.value)))) {
    error = std::string(what) + ": CreateFence failed";
    return false;
  }
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (event == nullptr) {
    error = std::string(what) + ": CreateEvent failed";
    return false;
  }
  bool completed = false;
  if (SUCCEEDED(g_uploadQueue->Signal(fence.value, 1))) {
    if (fence.value->GetCompletedValue() >= 1) {
      completed = true;
    } else if (SUCCEEDED(fence.value->SetEventOnCompletion(1, event))) {
      completed = WaitForSingleObject(event, 30000) == WAIT_OBJECT_0;
    }
  }
  CloseHandle(event);
  if (!completed) {
    error = std::string(what) + ": GPU wait timed out";
    return false;
  }
  return true;
}

bool EnsureUploadQueue(ID3D12Device* device, std::string& error) {
  if (g_uploadQueue != nullptr) return true;
  D3D12_COMMAND_QUEUE_DESC queueDesc{};
  queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&g_uploadQueue))) ||
      g_uploadQueue == nullptr) {
    error = "CreateCommandQueue failed";
    return false;
  }
  return true;
}

bool UploadDds(const std::filesystem::path& path, uintptr_t* resource, LoadedTexture* out,
               std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr) {
    error = "D3D12 device is not ready";
    return false;
  }
  std::vector<uint8_t> data;
  if (!ReadWholeFile(path, data)) {
    error = "cannot read file";
    return false;
  }
  DdsInfo dds{};
  if (!ParseDds(data, dds, error)) return false;

  D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                             D3D12_MEMORY_POOL_UNKNOWN, 0, 0};
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = dds.width;
  desc.Height = dds.height;
  desc.DepthOrArraySize = static_cast<uint16_t>(dds.arraySize);
  desc.MipLevels = static_cast<uint16_t>(dds.mips);
  desc.Format = static_cast<DXGI_FORMAT>(dds.format);
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  ComPtr<ID3D12Resource> target;
  HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                               D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&target.value));
  if (FAILED(hr) || target.value == nullptr) {
    error = "CreateCommittedResource(texture) failed";
    return false;
  }

  struct Copy {
    uint32_t subresource = 0;
    uint64_t bytes = 0;
    uint64_t fileOffset = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    uint32_t rows = 0;
    uint64_t rowSize = 0;
  };
  std::vector<Copy> copies;
  uint64_t uploadBytes = 0;
  uint64_t fileOffset = dds.dataOffset;
  for (uint32_t layer = 0; layer < dds.arraySize; ++layer) {
    for (uint32_t mip = 0; mip < dds.mips; ++mip) {
      Copy copy{};
      copy.subresource = mip + layer * dds.mips;
      uploadBytes = (uploadBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
                    ~static_cast<uint64_t>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
      uint64_t total = 0;
      device->GetCopyableFootprints(&desc, copy.subresource, 1, uploadBytes, &copy.layout,
                                    &copy.rows, &copy.rowSize, &total);
      if (copy.layout.Footprint.RowPitch == 0 || copy.rows == 0 || copy.rowSize == 0) {
        error = "invalid subresource footprint";
        return false;
      }
      copy.fileOffset = fileOffset;
      copy.bytes = copy.rowSize * copy.rows;
      if (copy.fileOffset > data.size() || copy.bytes > data.size() - copy.fileOffset) {
        error = "DDS pixel payload is truncated";
        return false;
      }
      fileOffset += copy.bytes;
      uploadBytes = copy.layout.Offset + total;
      copies.push_back(copy);
    }
  }

  ComPtr<ID3D12Resource> upload;
  hr = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, uploadBytes,
                    D3D12_RESOURCE_STATE_GENERIC_READ, upload);
  if (FAILED(hr) || upload.value == nullptr) {
    error = "CreateCommittedResource(upload) failed";
    return false;
  }
  uint8_t* mapped = nullptr;
  D3D12_RANGE noRead{0, 0};
  hr = upload->Map(0, &noRead, reinterpret_cast<void**>(&mapped));
  if (FAILED(hr) || mapped == nullptr) {
    error = "upload Map failed";
    return false;
  }
  for (const Copy& copy : copies) {
    uint8_t* destination = mapped + copy.layout.Offset;
    const uint8_t* source = data.data() + copy.fileOffset;
    for (uint32_t row = 0; row < copy.rows; ++row) {
      std::memcpy(destination + static_cast<uint64_t>(row) * copy.layout.Footprint.RowPitch,
                  source + static_cast<uint64_t>(row) * copy.rowSize,
                  static_cast<size_t>(copy.rowSize));
    }
  }
  upload->Unmap(0, nullptr);

  if (!EnsureUploadQueue(device, error)) return false;
  ComPtr<ID3D12CommandAllocator> allocator;
  hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                      IID_PPV_ARGS(&allocator.value));
  if (FAILED(hr)) {
    error = "CreateCommandAllocator failed";
    return false;
  }
  ComPtr<ID3D12GraphicsCommandList> list;
  hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.value, nullptr,
                                 IID_PPV_ARGS(&list.value));
  if (FAILED(hr)) {
    error = "CreateCommandList failed";
    return false;
  }
  Transition(list.value, target.value, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  for (const Copy& copy : copies) {
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = target.value;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = copy.subresource;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = upload.value;
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = copy.layout;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
  }
  Transition(list.value, target.value, D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  if (!SubmitAndWait(device, list.value, "DDS upload", error)) return false;

  *resource = reinterpret_cast<uintptr_t>(target.Detach());
  out->width = dds.width;
  out->height = dds.height;
  out->mips = dds.mips;
  out->arraySize = dds.arraySize;
  out->format = dds.format;
  out->cube = dds.cube;
  return true;
}

// --- package parsing -------------------------------------------------------

bool ParseFmt(const std::filesystem::path& path, uint32_t& stride, bool& index32) {
  std::ifstream stream(path);
  if (!stream) return false;
  std::string line;
  index32 = false;
  while (std::getline(stream, line)) {
    const size_t separator = line.find_first_of(":=");
    if (separator == std::string::npos) continue;
    std::string key = line.substr(0, separator);
    std::string value = line.substr(separator + 1);
    key.erase(std::remove_if(key.begin(), key.end(),
                             [](unsigned char ch) { return std::isspace(ch) != 0; }),
              key.end());
    value.erase(0, value.find_first_not_of(" \t"));
    if (key == "stride") {
      stride = static_cast<uint32_t>(ParseNumber64(value));
    } else if (key == "format" || key == "index_format") {
      if (value.find("R32") != std::string::npos || value == "42") index32 = true;
    }
  }
  return stride != 0;
}

std::filesystem::path Resolve(const std::filesystem::path& root, const std::string& value) {
  const std::filesystem::path path(value);
  return path.is_absolute() ? path : root / path;
}

bool ParseModIni(const std::filesystem::path& ini, std::unique_ptr<ModSlot>& out) {
  if (ReadIni(ini, "Mod", "match").empty() && ReadIni(ini, "Mod", "vb").empty()) return false;
  auto slot = std::make_unique<ModSlot>();
  slot->key = ini.string();
  slot->iniPath = ini;
  slot->enabled = ReadIni(ini, "Mod", "Enabled") != "0";
  if (!ParseMatch(ReadIni(ini, "Mod", "match"), slot->count, slot->stride, slot->start,
                  slot->vbHash, slot->ibHash, slot->firstVertex, slot->vertexCount)) {
    return false;
  }
  slot->vbPath = Resolve(ini.parent_path(), ReadIni(ini, "Mod", "vb"));
  slot->ibPath = Resolve(ini.parent_path(), ReadIni(ini, "Mod", "ib"));
  slot->fmtPath = Resolve(ini.parent_path(), ReadIni(ini, "Mod", "fmt"));
  slot->psHash = ParseNumber64(ReadIni(ini, "Mod", "ps_hash"));
  for (uint32_t i = 0; i < 8; ++i) {
    const std::string key = i == 0 ? "hide" : "hide" + std::to_string(i + 1);
    const std::string value = ReadIni(ini, "Mod", key.c_str());
    if (value.empty()) {
      if (i == 0) continue;
      break;
    }
    HideSpec spec;
    unsigned long long vbHash = 0;
    unsigned long long ibHash = 0;
    const int fields = std::sscanf(value.c_str(), "%u:%u:%u:%llx:%llx:%u:%u", &spec.count,
                                   &spec.stride, &spec.start, &vbHash, &ibHash,
                                   &spec.firstVertex, &spec.vertexCount);
    if (fields >= 3) {
      if (fields >= 5) {
        spec.vbHash = vbHash;
        spec.ibHash = ibHash;
      }
      slot->hides.push_back(spec);
    }
  }
  slot->stamp = FileStamp(slot->iniPath);
  if (slot->vbPath.empty() || slot->ibPath.empty()) return false;

  for (uint32_t i = 0; i < kMaxTextureRules; ++i) {
    const std::string section = "Texture" + std::to_string(i);
    const std::string filename = ReadIni(ini, section.c_str(), "filename");
    if (filename.empty()) break;
    auto texture = std::make_shared<TextureRule>();
    texture->path = Resolve(ini.parent_path(), filename);
    uint32_t space = 0;
    texture->shaderRegister = ParseRegister(ReadIni(ini, section.c_str(), "ps"), space);
    texture->registerSpace = space;
    texture->psHash = ParseNumber64(ReadIni(ini, section.c_str(), "ps_hash"));
    texture->format = static_cast<uint32_t>(ParseNumber64(ReadIni(ini, section.c_str(), "format")));
    texture->width = static_cast<uint32_t>(ParseNumber64(ReadIni(ini, section.c_str(), "width")));
    texture->height = static_cast<uint32_t>(ParseNumber64(ReadIni(ini, section.c_str(), "height")));
    texture->mips = static_cast<uint32_t>(ParseNumber64(ReadIni(ini, section.c_str(), "mips")));
    texture->arraySize =
        static_cast<uint32_t>(ParseNumber64(ReadIni(ini, section.c_str(), "array")));
    texture->cube = ReadIni(ini, section.c_str(), "cube") == "1";
    texture->stamp = FileStamp(texture->path);
    slot->textures.push_back(std::move(texture));
  }
  out = std::move(slot);
  return true;
}

bool IsModsRoot(const std::filesystem::path& root) {
  std::error_code error;
  return std::filesystem::exists(root, error) && std::filesystem::is_directory(root, error);
}

// --- source probes ---------------------------------------------------------
//
// A package replaces one mesh. The engine hands that mesh to the GPU through view objects that are
// replaced on a resource reload (a glamour switch), so "the view I saw when the package was
// verified" stops matching. The package is instead identified by the content hash of the vertex and
// index data of the pair that is being drawn; a pair is adopted once those hashes match, and every
// adopted pair is remembered so the draw token can swap geometry again without another readback.

struct RecentProbe {
  uintptr_t vb = 0;
  uintptr_t ib = 0;
  uint64_t tick = 0;
};
thread_local RecentProbe g_recentProbes[8];
thread_local uint32_t g_recentProbeNext = 0;

uint64_t HashSourcePair(const ModSlot& slot, uintptr_t vb, uintptr_t ib, uint64_t& vbHash,
                        uint64_t& ibHash, std::string& error) {
  vbHash = 0;
  ibHash = 0;
  if (!ReadGeometrySignatures(vb, ib, slot.count, slot.stride, slot.start, slot.firstVertex,
                              slot.vertexCount, vbHash, ibHash, error)) {
    return 0;
  }
  return vbHash ^ ibHash;
}

void AdoptSourcePair(ModSlot& slot, uintptr_t vb, uintptr_t ib) {
  auto previous = slot.sources.load(std::memory_order_acquire);
  auto next = std::make_shared<SourceSet>();
  if (previous != nullptr) *next = *previous;
  const bool added = next->Add(vb, ib);
  slot.sources.store(SourceSetPtr(next), std::memory_order_release);
  const bool first = !slot.verified.exchange(true, std::memory_order_acq_rel);
  if (!first && !added) return;
  slot.forceVbRebuild.store(true, std::memory_order_release);
  slot.forceIbRebuild.store(true, std::memory_order_release);
  slot.lastAdoptTick = GetTickCount64();
  g_diagAdopted.fetch_add(1, std::memory_order_relaxed);
  if (first) {
    _MESSAGE("%s: mod verified: %s | count=%u stride=%u start=%u vb=0x%llX ib=0x%llX", kPluginName,
             slot.key.c_str(), slot.count, slot.stride, slot.start,
             static_cast<unsigned long long>(vb), static_cast<unsigned long long>(ib));
  } else {
    _MESSAGE("%s: mod source re-adopted: %s | vb=0x%llX ib=0x%llX", kPluginName, slot.key.c_str(),
             static_cast<unsigned long long>(vb), static_cast<unsigned long long>(ib));
    // A re-adoption means the game reloaded this mesh's resources. Measured in game: pressing F9 after
    // a reload restores geometry *and* textures, because the rescan drops the stale per-resource state
    // (copied/written texture bookkeeping, verified view pairs) and re-uploads the replacements. Do the
    // same automatically instead of asking the player to press F9.
    g_rescanRequested.store(true, std::memory_order_release);
  }
}

// Rejection bookkeeping: a pair that hashes wrong is remembered with a backoff so a streamed-in
// level does not re-read every mismatching draw every frame.
void RememberProbeRejection(ModSlot& slot, uintptr_t vb, uintptr_t ib, uint64_t now) {
  ModSlot::ProbeRejection* entry = nullptr;
  for (auto& candidate : slot.rejections) {
    if (candidate.vb == vb && candidate.ib == ib) {
      entry = &candidate;
      break;
    }
  }
  if (entry == nullptr) {
    entry = &slot.rejections[slot.rejectionNext++ & 7];
    entry->vb = vb;
    entry->ib = ib;
    entry->nextTry = 0;
  }
  const uint64_t previous = entry->nextTry;
  const uint64_t backoff = previous == 0 ? 1000 : std::min<uint64_t>(previous, 15000) * 2;
  entry->nextTry = now + std::min<uint64_t>(backoff, 15000);
}

bool ProbeAllowed(const ModSlot& slot, uintptr_t vb, uintptr_t ib, uint64_t now,
                  uint64_t& notBefore) {
  notBefore = slot.probeNotBefore;
  for (const auto& entry : slot.rejections) {
    if (entry.vb != vb || entry.ib != ib) continue;
    if (entry.nextTry > now) return false;
  }
  return notBefore <= now;
}

// Worker thread: turn the pairs the replay thread published into accepted sources.
void ProcessSourceProbes() {
  const auto snapshot = GetSnapshot();
  const uint64_t now = GetTickCount64();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled) continue;
    const uint32_t seq = slot->probeSeq.load(std::memory_order_acquire);
    if (seq == slot->probeSeen) continue;
    const uintptr_t vb = slot->probeVb.load(std::memory_order_acquire);
    const uintptr_t ib = slot->probeIb.load(std::memory_order_acquire);
    if (vb == 0 || ib == 0) {
      slot->probeSeen = seq;
      continue;
    }
    uint64_t notBefore = 0;
    if (!ProbeAllowed(*slot, vb, ib, now, notBefore)) continue;
    slot->probeSeen = seq;
    slot->probeNotBefore = now + 200;  // one readback per package per 200ms at most
    g_diagProbes.fetch_add(1, std::memory_order_relaxed);
    uint64_t vbHash = 0;
    uint64_t ibHash = 0;
    std::string error;
    HashSourcePair(*slot, vb, ib, vbHash, ibHash, error);
    if (vbHash == 0 && ibHash == 0) {
      g_diagProbeMisses.fetch_add(1, std::memory_order_relaxed);
      if (slot->probeLogs++ < 8) {
        _MESSAGE("%s: mod source probe failed: %s | vb=0x%llX ib=0x%llX: %s", kPluginName,
                 slot->key.c_str(), static_cast<unsigned long long>(vb),
                 static_cast<unsigned long long>(ib), error.c_str());
      }
      RememberProbeRejection(*slot, vb, ib, now);
      continue;
    }
    if (vbHash != slot->vbHash || ibHash != slot->ibHash) {
      g_diagProbeMisses.fetch_add(1, std::memory_order_relaxed);
      if (slot->probeLogs++ < 8) {
        _MESSAGE("%s: mod source probe rejected: %s | vb=0x%llX ib=0x%llX vbHash=0x%llX (want 0x%llX) ibHash=0x%llX (want 0x%llX)",
                 kPluginName, slot->key.c_str(), static_cast<unsigned long long>(vb),
                 static_cast<unsigned long long>(ib), static_cast<unsigned long long>(vbHash),
                 static_cast<unsigned long long>(slot->vbHash),
                 static_cast<unsigned long long>(ibHash),
                 static_cast<unsigned long long>(slot->ibHash));
      }
      RememberProbeRejection(*slot, vb, ib, now);
      continue;
    }
    AdoptSourcePair(*slot, vb, ib);
  }
}

// Replay thread: publish a pair for the worker to validate. Never blocks and never read-backs.
void RequestSourceProbe(ModSlot& slot, const DrawSample& sample, uint32_t count, uint32_t stride,
                        uint32_t start) {
  const uint64_t now = GetTickCount64();
  for (const auto& recent : g_recentProbes) {
    if (recent.vb != sample.vb0 || recent.ib != sample.ib) continue;
    if (now - recent.tick < 1500) return;  // asked recently; do not flood the worker
  }
  g_recentProbes[g_recentProbeNext++ & 7] = RecentProbe{sample.vb0, sample.ib, now};
  slot.probeVb.store(sample.vb0, std::memory_order_relaxed);
  slot.probeIb.store(sample.ib, std::memory_order_relaxed);
  slot.probeCount.store(count, std::memory_order_relaxed);
  slot.probeStride.store(stride, std::memory_order_relaxed);
  slot.probeStart.store(start, std::memory_order_relaxed);
  slot.probeSeq.fetch_add(1, std::memory_order_release);
}

// --- texture state ---------------------------------------------------------

// One entry per engine texture the mod wrote into in place. The engine streams these textures and
// overwrites the pixels after the fact, so the number of engine writes is tracked and the copy is
// repeated when it changed.
// Array slices handled at once: the weapon's largest texture arrays are 9 and 12 slices.
constexpr uint32_t kMaxTextureSlices = 16;

struct CopiedTexture {
  bool copied = false;
  uint32_t uploads = 0;
  uint32_t copiedUploads = 0;
  uint64_t nextCopy = 0;
  uint64_t width = 0;
  uint64_t height = 0;
  uint32_t format = 0;
  uint32_t mips = 0;
  uint32_t arraySize = 0;
};

// One mip level of the replacement, rows padded to rowPitch (its readback layout).
struct MipData {
  std::vector<uint8_t> pixels;
  uint32_t rowPitch = 0;
  uint32_t rows = 0;
  uint32_t layer = 0;
};

// One entry per engine texture the mod filled through the buffer path (see EnsureTiledWrite).
// Every mip the replacement has is kept: filling only mip 0 leaves the engine's own reduced mips in
// place, and the engine samples those at a distance (measured: "far away it looks original, close up
// it is the mod").
struct TiledTarget {
  std::vector<MipData> mips;
  // How the replacement was read: the chain is stored layer-major (layer * sourceLevels + level).
  uint32_t sourceLevels = 0;
  uint32_t sourceLayers = 1;
  // Two packages can name the same engine texture (a shared mask, the 1x1 dummies). The cache has to
  // follow the replacement, or the first package to write owns that resource for every part.
  uintptr_t replacement = 0;
  uint32_t blockBytes = 0;
  uint32_t writes = 0;
  bool ready = false;   // mips were read back from the replacement
  bool failed = false;  // the writes are measured to do nothing; leave it to the SRV override
  std::atomic<bool> dirty{true};
  // Subresources the engine uploaded into since the last write: tells "the whole chain is streamed"
  // apart from "only the generated mips are rewritten".
  uint32_t dirtyMips = 0;
  uint64_t nextWrite = 0;
};

std::mutex g_textureMutex;
std::unordered_map<uintptr_t, CopiedTexture> g_copiedTextures;
std::atomic<uint32_t> g_copiedTextureCount{0};
// Textures the mod uploaded itself: they are the source of its own copies, so they must never be
// counted as an engine write (every copy would immediately mark itself stale).
std::unordered_set<uintptr_t> g_replacementTextures;
// Uploaded replacements keyed by file path, so a rescan (reload detection) reuses the resource
// instead of leaking one upload per reload.
struct UploadedTexture {
  uint64_t stamp = 0;
  uintptr_t resource = 0;
  LoadedTexture loaded{};
};
std::unordered_map<std::string, UploadedTexture> g_uploadedTextures;
// Original texture resource -> the view the mod binds in its place, used by the SRV-creation hook.
std::unordered_map<uintptr_t, TextureOverrideArm> g_textureTargets;
// Descriptors the mod wrote an override into (only used by the opt-in descriptor-copy fix).
std::unordered_map<uintptr_t, TextureOverrideArm> g_overriddenDescriptors;
std::atomic<uint32_t> g_overriddenCount{0};
std::atomic<uintptr_t> g_overriddenLow{0};
std::atomic<uintptr_t> g_overriddenHigh{0};

std::mutex g_tiledMutex;
std::unordered_map<uintptr_t, TiledTarget> g_tiledTargets;  // key: the engine's original resource
std::atomic<uint32_t> g_tiledTargetCount{0};
std::atomic<uint64_t> g_diagTextureMismatch{0};
std::atomic<uint64_t> g_diagTiledWrites{0};
std::atomic<uint64_t> g_diagTiledCalls{0};
std::atomic<uint64_t> g_diagTiledSkipClean{0};
std::atomic<uint64_t> g_diagTiledSkipThrottle{0};
std::atomic<uint64_t> g_diagTiledDirty{0};
std::atomic<uint64_t> g_diagTiledFailures{0};

std::mutex g_verifyMutex;
std::unordered_set<uintptr_t> g_verifiedTiledCopies;
std::mutex g_copyIneffectiveMutex;
std::unordered_set<uintptr_t> g_copyIneffective;
std::atomic<uint32_t> g_copyIneffectiveCount{0};

// Called from the engine's CopyTiles hook for every tile upload; the engine streams constantly, so
// this has to be free until a resource of ours is involved.
void ObserveTiledUpload(uintptr_t resource, uint32_t subresource) {
  if (resource == 0) return;
  if (g_tiledTargetCount.load(std::memory_order_relaxed) == 0) return;
  bool tracked = false;
  {
    std::lock_guard lock(g_tiledMutex);
    const auto found = g_tiledTargets.find(resource);
    if (found != g_tiledTargets.end()) {
      found->second.dirty.store(true, std::memory_order_relaxed);
      // Bit 31 means "a whole-resource copy": every mip is fresh, not just the named one.
      if (subresource >= 32) {
        found->second.dirtyMips |= 0x80000000u;
      } else {
        found->second.dirtyMips |= (1u << subresource);
      }
      tracked = true;
    }
  }
  if (tracked) g_diagTiledDirty.fetch_add(1, std::memory_order_relaxed);
}

// The engine writes textures in two forms: a texture-to-texture copy and a placed-footprint copy
// from a buffer. Both are engine writes, so both stale a copy the mod made and both invalidate the
// tiles it wrote.
bool BlockEngineUploadIntoModTexture(uintptr_t destination) {
  if (!g_config.textureBlockEngineUploads || destination == 0) return false;
  if (g_tiledTargetCount.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard lock(g_tiledMutex);
  const auto found = g_tiledTargets.find(destination);
  // Only after our pixels are in: before that the engine's upload is the only source of data.
  return found != g_tiledTargets.end() && found->second.writes > 0;
}

void ObserveTextureUpload(uintptr_t destination, uintptr_t source, uint32_t subresource) {
  if (destination == 0) return;
  ObserveTiledUpload(destination, subresource);
  // The engine streams constantly, so stay free until one of our resources is involved.
  if (g_copiedTextureCount.load(std::memory_order_relaxed) == 0) return;
  std::lock_guard lock(g_textureMutex);
  if (source != 0 && g_replacementTextures.count(source) != 0) return;  // the mod's own copy
  const auto found = g_copiedTextures.find(destination);
  if (found == g_copiedTextures.end()) return;  // nothing of ours in that resource
  ++found->second.uploads;
}

// --- material record probe ---------------------------------------------------
//
// Diagnostic for the material-level rewrite: given an engine texture resource, find the places in
// writable memory that hold its pointer and dump the surrounding bytes, so the owning structure (the
// material's texture table) can be identified offline. Runs on the worker thread only.

struct MaterialProbeRequest {
  uint32_t slot = 0;
  uintptr_t resource = 0;
};

std::mutex g_probeMutex;
std::vector<MaterialProbeRequest> g_probeQueue;
std::unordered_set<uintptr_t> g_probeDone;

void QueueMaterialProbe(uint32_t slot, uintptr_t resource) {
  if ((!g_config.materialProbe && !g_config.materialPatch) || resource == 0) return;
  std::lock_guard lock(g_probeMutex);
  if (g_probeDone.size() >= 8 || !g_probeDone.insert(resource).second) return;
  g_probeQueue.push_back(MaterialProbeRequest{slot, resource});
}

const char* protectName(DWORD protect) {
  switch (protect & 0xFF) {
    case PAGE_READONLY: return "r";
    case PAGE_READWRITE: return "rw";
    case PAGE_WRITECOPY: return "rwc";
    case PAGE_EXECUTE_READ: return "rx";
    case PAGE_EXECUTE_READWRITE: return "rwx";
    case PAGE_EXECUTE_WRITECOPY: return "rwxc";
    default: return "?";
  }
}

// Walks the committed, readable, writable regions and reports every 8-byte slot equal to `needle`.
void RunMaterialProbe(const MaterialProbeRequest& request) {
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  auto* cursor = static_cast<uint8_t*>(info.lpMinimumApplicationAddress);
  auto* end = static_cast<uint8_t*>(info.lpMaximumApplicationAddress);
  uint32_t hits = 0;
  uint64_t scanned = 0;
  MEMORY_BASIC_INFORMATION region{};
  while (cursor < end && hits < 6 && VirtualQuery(cursor, &region, sizeof(region)) == sizeof(region)) {
    auto* base = static_cast<uint8_t*>(region.BaseAddress);
    const size_t size = region.RegionSize;
    const bool usable = region.State == MEM_COMMIT && (region.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0 &&
                        (region.Protect & PAGE_GUARD) == 0 && (region.Type == MEM_PRIVATE || region.Type == MEM_MAPPED);
    if (usable && size >= 8) {
      const uint8_t* data = base;
      const size_t limit = size - 8;
      for (size_t i = 0; i <= limit; i += 8) {
        if (*reinterpret_cast<const uintptr_t*>(data + i) != request.resource) continue;
        ++hits;
        const uintptr_t address = reinterpret_cast<uintptr_t>(data + i);
        // 48 bytes before / 48 after, so the record layout is readable from the log alone.
        char before[400] = {};
        char after[400] = {};
        size_t used = 0;
        for (int k = 6; k >= 1; --k) {
          const uintptr_t at = address - static_cast<uintptr_t>(k) * 8;
          uintptr_t value = 0;
          std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof(value));
          used += static_cast<size_t>(std::snprintf(before + used, sizeof(before) - used, " %llX",
                                                    static_cast<unsigned long long>(value)));
        }
        used = 0;
        for (int k = 1; k <= 6; ++k) {
          const uintptr_t at = address + static_cast<uintptr_t>(k) * 8;
          uintptr_t value = 0;
          std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof(value));
          used += static_cast<size_t>(std::snprintf(after + used, sizeof(after) - used, " %llX",
                                                    static_cast<unsigned long long>(value)));
        }
        _MESSAGE("%s: material probe ps=t%u resource=0x%llX hit=0x%llX [%s | %llX |%s]",
                 kPluginName, request.slot, static_cast<unsigned long long>(request.resource),
                 static_cast<unsigned long long>(address), before,
                 static_cast<unsigned long long>(request.resource), after);
        if (hits >= 6) break;
        if (i > limit - 8) break;
      }
      scanned += size;
    }
    cursor = base + size;
  }
  _MESSAGE("%s: material probe ps=t%u resource=0x%llX done, hits=%u scanned=%lluMB", kPluginName,
           request.slot, static_cast<unsigned long long>(request.resource), hits,
           static_cast<unsigned long long>(scanned >> 20));
}

// Material-level replacement (opt-in): write the replacement texture pointer into every structure
// that holds the engine's original pointer, so the engine builds its own SRVs from our resource.
// Only 8-byte aligned atomic stores inside other modules' writable memory are used, and every patch
// is logged with its address so it can be reverted.

struct MaterialPatchEntry {
  uintptr_t address = 0;
  uintptr_t original = 0;
};

std::mutex g_patchMutex;
std::vector<MaterialPatchEntry> g_patched;

bool AddressInOurModule(uintptr_t address) {
  static const uintptr_t moduleBase =
      reinterpret_cast<uintptr_t>(GetModuleHandleW(L"Nioh3ModLoader.dll"));
  if (moduleBase == 0) return true;  // unknown: be conservative
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) != sizeof(info)) {
    return true;
  }
  return reinterpret_cast<uintptr_t>(info.AllocationBase) == moduleBase;
}

uint32_t PatchMaterialRecords(uint32_t slot, uintptr_t original, uintptr_t replacement) {
  if (!g_config.materialPatch || original == 0 || replacement == 0) return 0;
  uint32_t patched = 0;
  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  auto* cursor = static_cast<uint8_t*>(info.lpMinimumApplicationAddress);
  auto* end = static_cast<uint8_t*>(info.lpMaximumApplicationAddress);
  MEMORY_BASIC_INFORMATION region{};
  while (cursor < end && patched < 16) {
    if (VirtualQuery(cursor, &region, sizeof(region)) != sizeof(region)) break;
    auto* base = static_cast<uint8_t*>(region.BaseAddress);
    const size_t size = region.RegionSize;
    const bool writable = region.State == MEM_COMMIT && region.Type == MEM_PRIVATE &&
                          (region.Protect & PAGE_READWRITE) != 0 && (region.Protect & PAGE_GUARD) == 0;
    if (writable && size >= 8) {
      for (size_t i = 0; i + 8 <= size; i += 8) {
        auto* cell = reinterpret_cast<uintptr_t*>(base + i);
        if (*cell != original) continue;
        const uintptr_t address = reinterpret_cast<uintptr_t>(cell);
        if (AddressInOurModule(address)) continue;
        *cell = replacement;  // aligned 8-byte store
        {
          std::lock_guard lock(g_patchMutex);
          g_patched.push_back(MaterialPatchEntry{address, original});
        }
        ++patched;
        if (patched <= 8) {
          _MESSAGE("%s: material patch ps=t%u at 0x%llX 0x%llX -> 0x%llX", kPluginName, slot,
                   static_cast<unsigned long long>(address),
                   static_cast<unsigned long long>(original),
                   static_cast<unsigned long long>(replacement));
        }
        if (patched >= 16) break;
      }
    }
    cursor = base + size;
  }
  if (patched > 0) {
    _MESSAGE("%s: material patch ps=t%u resource=0x%llX -> 0x%llX in %u location(s)", kPluginName,
             slot, static_cast<unsigned long long>(original),
             static_cast<unsigned long long>(replacement), patched);
  }
  return patched;
}

void DrainMaterialProbes() {
  MaterialProbeRequest request;
  {
    std::lock_guard lock(g_probeMutex);
    if (g_probeQueue.empty()) return;
    request = g_probeQueue.front();
    g_probeQueue.erase(g_probeQueue.begin());
  }
  if (g_config.materialPatch) {
    // The replacement for this resource is recorded by ApplyTextureOverride via materialPatchTargets.
    uintptr_t replacement = 0;
    {
      std::lock_guard lock(g_textureMutex);
      const auto found = g_textureTargets.find(request.resource);
      if (found != g_textureTargets.end()) replacement = found->second.resource;
    }
    if (replacement != 0) PatchMaterialRecords(request.slot, request.resource, replacement);
  }
  RunMaterialProbe(request);
}

// --- scanning / building ----------------------------------------------------

void ScanMods() {
  // Any scan satisfies a pending reload rescan, whoever asked for it (the automatic path or the
  // reload hotkey): otherwise pressing the hotkey right after a detected reload left the request
  // set and the worker ran one more redundant scan two seconds later.
  g_rescanRequested.store(false, std::memory_order_release);
  {
    std::lock_guard lock(g_textureMutex);
    g_copiedTextures.clear();
    g_copiedTextureCount.store(0, std::memory_order_release);
    g_replacementTextures.clear();
    g_textureTargets.clear();
    g_overriddenDescriptors.clear();
    g_overriddenCount.store(0, std::memory_order_release);
    g_overriddenLow.store(0, std::memory_order_relaxed);
    g_overriddenHigh.store(0, std::memory_order_relaxed);
  }
  {
    std::lock_guard lock(g_tiledMutex);
    g_tiledTargets.clear();
    g_tiledTargetCount.store(0, std::memory_order_release);
  }
  {
    std::lock_guard lock(g_verifyMutex);
    g_verifiedTiledCopies.clear();
  }
  {
    std::lock_guard lock(g_copyIneffectiveMutex);
    g_copyIneffective.clear();
    g_copyIneffectiveCount.store(0, std::memory_order_release);
  }
  const std::filesystem::path root = PluginDirectory().parent_path() / kModsDirectory;
  std::vector<std::unique_ptr<ModSlot>> parsed;
  if (IsModsRoot(root)) {
    std::error_code error;
    std::filesystem::recursive_directory_iterator iterator(root, error);
    const std::filesystem::recursive_directory_iterator end;
    while (!error && iterator != end) {
      const auto& entry = *iterator;
      if (entry.is_regular_file(error) && entry.path().extension() == ".ini") {
        std::unique_ptr<ModSlot> slot;
        if (ParseModIni(entry.path(), slot)) parsed.push_back(std::move(slot));
      }
      iterator.increment(error);
    }
  }
  {
    std::lock_guard lock(g_mutex);
    for (auto& existing : g_storage) existing->configured.store(false, std::memory_order_release);
    for (auto& slot : parsed) {
      slot->configured.store(true, std::memory_order_release);
      g_storage.push_back(std::move(slot));
    }
    Publish();
  }
  _MESSAGE("%s: mod scan found %zu package(s)", kPluginName, parsed.size());
}

// Before the mod has ever seen a matching draw, find one pair by hashing the rows that are live in
// the draw table. Runs on the worker thread; the replay thread never reads geometry back.
void VerifyPending() {
  const auto snapshot = GetSnapshot();
  bool any = false;
  for (ModSlot* slot : *snapshot) {
    if (slot->enabled && slot->vbHash != 0 && slot->ibHash != 0 &&
        !slot->verified.load(std::memory_order_acquire)) {
      any = true;
      break;
    }
  }
  if (!any) return;
  const uint64_t now = GetTickCount64();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled || slot->verified.load(std::memory_order_acquire)) continue;
    if (slot->vbHash == 0 || slot->ibHash == 0) {
      slot->verified.store(true, std::memory_order_release);
      continue;
    }
    for (const Row& row : g_rows) {
      if (row.state.load(std::memory_order_acquire) != kRowReady || row.kind != 1 ||
          row.vb[0] == 0 || row.ib == 0 ||
          row.lastSeen.load(std::memory_order_acquire) + 2000 < now) {
        continue;
      }
      if (row.count != slot->count || row.stride != slot->stride || row.start != slot->start) {
        continue;
      }
      uint64_t vbHash = 0;
      uint64_t ibHash = 0;
      std::string error;
      if (!ReadGeometrySignatures(row.vb[0], row.ib, row.count, row.stride, row.start,
                                  slot->firstVertex, slot->vertexCount, vbHash, ibHash, error)) {
        continue;
      }
      if (vbHash != slot->vbHash || ibHash != slot->ibHash) continue;
      AdoptSourcePair(*slot, row.vb[0], row.ib);
      break;
    }
  }
}

void BuildPending() {
  const auto snapshot = GetSnapshot();
  if (D3D12Device() == 0 || !MeshBufferUploadReady()) return;
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled) continue;
    if (slot->ready.load(std::memory_order_acquire) || slot->buildFailed) continue;
    if (slot->vbPath.empty() || slot->ibPath.empty()) continue;
    std::vector<uint8_t> vb;
    std::vector<uint8_t> ib;
    if (!ReadWholeFile(slot->vbPath, vb) || !ReadWholeFile(slot->ibPath, ib)) {
      slot->buildFailed = true;
      _MESSAGE("%s: mod buffers missing: %s", kPluginName, slot->key.c_str());
      continue;
    }
    uint32_t stride = slot->stride;
    bool index32 = false;
    if (!slot->fmtPath.empty()) {
      uint32_t fmtStride = 0;
      if (ParseFmt(slot->fmtPath, fmtStride, index32) && fmtStride != 0) stride = fmtStride;
    }
    const uint32_t indexBytes = index32 ? 4 : 2;
    void* vertexBuffer = UploadMeshBuffer(vb.data(), vb.size(), stride);
    void* indexBuffer = UploadMeshBuffer(ib.data(), ib.size(), indexBytes);
    if (vertexBuffer == nullptr || indexBuffer == nullptr) {
      slot->buildFailed = true;
      _MESSAGE("%s: mod buffer creation failed: %s", kPluginName, slot->key.c_str());
      continue;
    }
    slot->vb.store(reinterpret_cast<uintptr_t>(vertexBuffer), std::memory_order_release);
    slot->ib.store(reinterpret_cast<uintptr_t>(indexBuffer), std::memory_order_release);
    slot->vbBytes.store(vb.size(), std::memory_order_release);
    slot->ibBytes.store(ib.size(), std::memory_order_release);
    slot->indexCount.store(static_cast<uint32_t>(ib.size() / indexBytes),
                           std::memory_order_release);
    slot->index32.store(index32, std::memory_order_release);
    slot->builtStride = stride;
    slot->ready.store(true, std::memory_order_release);
    _MESSAGE("%s: mod buffers ready: %s | stride=%u index32=%d indices=%u", kPluginName,
             slot->key.c_str(), stride, index32 ? 1 : 0, slot->indexCount.load());
  }

  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled) continue;
    for (const auto& texture : slot->textures) {
      if (texture->ready.load(std::memory_order_acquire)) continue;
      if (texture->stamp == 0 ||
          texture->failedStamp.load(std::memory_order_acquire) == texture->stamp) {
        continue;
      }
      uintptr_t resource = 0;
      LoadedTexture loaded;
      std::string error;
      // Reuse an already uploaded replacement for the same file + stamp. A resource reload rescans
      // the mods (that is what the reload hotkey does), and re-uploading every texture on each rescan
      // would leak a resource per texture per reload - the old slots are retired, never freed.
      const std::string cacheKey = texture->path.string();
      bool reused = false;
      {
        std::lock_guard lock(g_textureMutex);
        const auto found = g_uploadedTextures.find(cacheKey);
        if (found != g_uploadedTextures.end() && found->second.stamp == texture->stamp) {
          resource = found->second.resource;
          loaded = found->second.loaded;
          reused = true;
        }
      }
      if (reused) {
        texture->loaded = loaded;
        texture->resource.store(resource, std::memory_order_release);
        texture->ready.store(true, std::memory_order_release);
        std::lock_guard lock(g_textureMutex);
        g_replacementTextures.insert(resource);
        continue;
      }
      if (!UploadDds(texture->path, &resource, &loaded, error)) {
        texture->failedStamp.store(texture->stamp, std::memory_order_release);
        _MESSAGE("%s: texture upload failed %s: %s", kPluginName,
                 texture->path.filename().string().c_str(), error.c_str());
        continue;
      }
      texture->loaded = loaded;
      texture->resource.store(resource, std::memory_order_release);
      texture->ready.store(true, std::memory_order_release);
      {
        std::lock_guard lock(g_textureMutex);
        g_replacementTextures.insert(resource);
        g_uploadedTextures[cacheKey] = UploadedTexture{texture->stamp, resource, loaded};
      }
      _MESSAGE("%s: texture ready %s | ps=t%u space=%u %ux%u fmt %u mips %u array %u", kPluginName,
               texture->path.filename().string().c_str(), texture->shaderRegister,
               texture->registerSpace, loaded.width, loaded.height, loaded.format, loaded.mips,
               loaded.arraySize);
    }
  }
}

// --- replay-context helpers -------------------------------------------------

bool MatchesDraw(const ModSlot& slot, const DrawSample& sample, uint32_t count, uint32_t start) {
  if (!sample.ok) return false;
  if (slot.count != count || start != slot.start) return false;
  if (sample.stride != slot.stride) return false;
  return true;
}

ID3D12GraphicsCommandList* ContextCommandList(void* ctx) {
  if (ctx == nullptr) return nullptr;
  return *reinterpret_cast<ID3D12GraphicsCommandList**>(static_cast<uint8_t*>(ctx) +
                                                        kCtxCommandList);
}

uint32_t ReadContextU32(void* ctx, uintptr_t offset) {
  uint32_t value = 0;
  if (ctx != nullptr) std::memcpy(&value, static_cast<uint8_t*>(ctx) + offset, sizeof(value));
  return value;
}

void WriteContextU32(void* ctx, uintptr_t offset, uint32_t value) {
  if (ctx == nullptr) return;
  std::memcpy(static_cast<uint8_t*>(ctx) + offset, &value, sizeof(value));
}

void WriteContextPointer(void* ctx, uintptr_t offset, uintptr_t value) {
  if (ctx == nullptr) return;
  std::memcpy(static_cast<uint8_t*>(ctx) + offset, &value, sizeof(value));
}

// The last vertex/index bind the engine recorded, so the engine's own view can be put back after a
// swapped draw.
struct BoundVertexView {
  uintptr_t object = 0;
  uint32_t offset = 0;
  uint32_t stride = 0;
};
thread_local BoundVertexView g_boundVb[3];
thread_local uintptr_t g_boundIb = 0;
thread_local uint32_t g_engineVbOffset = 0;
thread_local bool g_engineVbOffsetValid = false;

// Rebuilds the view the engine's 3C handler would have produced for `object`:
//   BufferLocation = [obj+50] + [obj+40] + offset, SizeInBytes = [obj+58] - offset.
bool EngineVertexView(uintptr_t object, uint32_t offset, uint32_t stride,
                      D3D12_VERTEX_BUFFER_VIEW& view) {
  if (object == 0) return false;
  uint64_t gpu = 0;
  uint32_t objectOffset = 0;
  uint32_t size = 0;
  std::memcpy(&gpu, reinterpret_cast<const void*>(object + 0x50), sizeof(gpu));
  std::memcpy(&objectOffset, reinterpret_cast<const void*>(object + 0x40), sizeof(objectOffset));
  // The 3C handler builds SizeInBytes from this field, and D3D12's SizeInBytes is 32 bit.
  std::memcpy(&size, reinterpret_cast<const void*>(object + 0x58), sizeof(size));
  if (gpu == 0) return false;
  view.BufferLocation = gpu + objectOffset + offset;
  view.SizeInBytes = size > offset ? size - offset : 0;
  view.StrideInBytes = stride;
  return view.SizeInBytes != 0;
}

// Our own buffers are engine buffer objects; the resource sits at +0x18 (see ktgl_views.h).
ID3D12Resource* OwnBufferResource(uintptr_t object) {
  if (object == 0) return nullptr;
  return *reinterpret_cast<ID3D12Resource**>(object + kGpuBufferResourceOffset);
}

uint32_t OurVertexStride(const ModSlot& slot) {
  // Recorded when the buffers were built: this runs on the replay thread, so no file access here.
  return slot.builtStride != 0 ? slot.builtStride : slot.stride;
}

// Swaps the geometry of one draw: the engine's views are replaced on the command list and the
// replay context is pointed at our buffers so a later bind of the same mesh is not skipped.
bool BindOwnGeometry(ModSlot& slot, void* ctx, uint32_t indexOffset, std::string& error) {
  auto* list = ContextCommandList(ctx);
  if (list == nullptr) {
    error = "no command list";
    return false;
  }
  const uintptr_t ownVb = slot.vb.load(std::memory_order_acquire);
  const uintptr_t ownIb = slot.ib.load(std::memory_order_acquire);
  auto* vbResource = OwnBufferResource(ownVb);
  auto* ibResource = OwnBufferResource(ownIb);
  if (vbResource == nullptr || ibResource == nullptr) {
    error = "buffers not ready";
    return false;
  }
  const uint64_t vbBytes = slot.vbBytes.load(std::memory_order_acquire);
  const uint64_t ibBytes = slot.ibBytes.load(std::memory_order_acquire);
  if (vbBytes == 0 || ibBytes == 0) {
    error = "buffers are empty";
    return false;
  }
  D3D12_VERTEX_BUFFER_VIEW vertex{};
  vertex.BufferLocation = vbResource->GetGPUVirtualAddress();
  vertex.SizeInBytes = static_cast<uint32_t>(vbBytes);
  vertex.StrideInBytes = OurVertexStride(slot);
  D3D12_INDEX_BUFFER_VIEW indices{};
  indices.BufferLocation = ibResource->GetGPUVirtualAddress();
  indices.SizeInBytes = static_cast<uint32_t>(ibBytes);
  indices.Format =
      slot.index32.load(std::memory_order_acquire) ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
  list->IASetVertexBuffers(0, 1, &vertex);
  list->IASetIndexBuffer(&indices);
  WriteContextPointer(ctx, kCtxVertexBuffer, ownVb);
  WriteContextPointer(ctx, kCtxBoundIb, ownIb);
  WriteContextU32(ctx, kCtxVbOffset, 0);
  slot.forceVbRebuild.store(false, std::memory_order_release);
  slot.forceIbRebuild.store(false, std::memory_order_release);
  g_diagVbSwaps.fetch_add(1, std::memory_order_relaxed);
  g_diagIbSwaps.fetch_add(1, std::memory_order_relaxed);
  (void)indexOffset;
  return true;
}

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

// Texture-to-texture copy of every subresource. This is what the engine itself does for linear
// textures; for the 64KB swizzled ones it is a no-op, which the copy verification measures.
bool CopyReplacementIntoOriginal(ID3D12Resource* destination, ID3D12Resource* source,
                                 const D3D12_RESOURCE_DESC& desc, std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || destination == nullptr || source == nullptr) {
    error = "device or resource missing";
    return false;
  }
  if (!EnsureUploadQueue(device, error)) return false;
  ComPtr<ID3D12CommandAllocator> allocator;
  if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&allocator.value)))) {
    error = "CreateCommandAllocator failed";
    return false;
  }
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.value, nullptr,
                                       IID_PPV_ARGS(&list.value)))) {
    error = "CreateCommandList failed";
    return false;
  }
  Transition(list.value, source, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
             D3D12_RESOURCE_STATE_COPY_SOURCE);
  Transition(list.value, destination, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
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
      list.value->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
  }
  Transition(list.value, destination, D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  Transition(list.value, source, D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  return SubmitAndWait(device, list.value, "in-place copy", error);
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
      sub.offset = totalBytes;
      sub.bytes = bytes;
      totalBytes += bytes;
      subs.push_back(sub);
    }
  }
  if (totalBytes == 0 || totalBytes > (512ull << 20)) {
    error = "mip chain is too large to read back";
    return false;
  }
  if (!EnsureUploadQueue(device, error)) return false;
  ComPtr<ID3D12Resource> readback;
  if (FAILED(CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, totalBytes,
                          D3D12_RESOURCE_STATE_COPY_DEST, readback)) ||
      readback.value == nullptr) {
    error = "CreateCommittedResource(readback) failed";
    return false;
  }
  ComPtr<ID3D12CommandAllocator> allocator;
  if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&allocator.value)))) {
    error = "CreateCommandAllocator failed";
    return false;
  }
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.value, nullptr,
                                       IID_PPV_ARGS(&list.value)))) {
    error = "CreateCommandList failed";
    return false;
  }
  Transition(list.value, resource, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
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
    list.value->CopyTextureRegion(&destination, 0, 0, 0, &origin, nullptr);
  }
  Transition(list.value, resource, D3D12_RESOURCE_STATE_COPY_SOURCE,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  if (FAILED(list.value->Close())) {
    error = "command list Close failed";
    return false;
  }
  ID3D12CommandList* lists[] = {list.value};
  g_uploadQueue->ExecuteCommandLists(1, lists);
  ComPtr<ID3D12Fence> fence;
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.value)))) {
    error = "CreateFence failed";
    return false;
  }
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (event == nullptr) {
    error = "CreateEvent failed";
    return false;
  }
  bool completed = false;
  if (SUCCEEDED(g_uploadQueue->Signal(fence.value, 1))) {
    if (fence.value->GetCompletedValue() >= 1) {
      completed = true;
    } else if (SUCCEEDED(fence.value->SetEventOnCompletion(1, event))) {
      completed = WaitForSingleObject(event, 10000) == WAIT_OBJECT_0;
    }
  }
  CloseHandle(event);
  if (!completed) {
    error = "GPU readback wait timed out";
    return false;
  }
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

bool ReadMip0Into(ID3D12Resource* resource, std::vector<uint8_t>& pixels, uint32_t& rowPitch,
                  uint32_t& rows, std::string& error) {
  std::vector<MipData> mips;
  if (!ReadMipsInto(resource, 1, 1, mips, error)) return false;
  if (mips.empty()) {
    error = "no mip levels were read";
    return false;
  }
  pixels = std::move(mips[0].pixels);
  rowPitch = mips[0].rowPitch;
  rows = mips[0].rows;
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
  const uint32_t sourceLevels = target.sourceLevels;
  const uint32_t sourceLayers = std::max<uint32_t>(1, target.sourceLayers);
  if (sourceLevels == 0 || target.mips.size() < static_cast<size_t>(sourceLevels) * sourceLayers) {
    error = "replacement mips are not loaded";
    return false;
  }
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
      const MipData& mip = target.mips[static_cast<size_t>(layer) * sourceLevels + level];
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
  if (!EnsureUploadQueue(device, error)) return false;
  ComPtr<ID3D12Resource> upload;
  if (FAILED(CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, totalBytes,
                          D3D12_RESOURCE_STATE_GENERIC_READ, upload)) ||
      upload.value == nullptr) {
    error = "CreateCommittedResource(upload) failed";
    return false;
  }
  void* mapped = nullptr;
  D3D12_RANGE noRead{0, 0};
  if (FAILED(upload.value->Map(0, &noRead, &mapped)) || mapped == nullptr) {
    error = "upload Map failed";
    return false;
  }
  for (uint32_t layer = 0; layer < sourceLayers; ++layer) {
    for (uint32_t level = 0; level < levels; ++level) {
      const Region& region = regions[static_cast<size_t>(layer) * levels + level];
      const MipData& mip = target.mips[static_cast<size_t>(layer) * sourceLevels + level];
      const uint32_t destinationPitch = region.footprint.Footprint.RowPitch;
      auto* destinationBytes = static_cast<uint8_t*>(mapped) + region.offset;
      for (uint32_t row = 0; row < region.rows; ++row) {
        std::memcpy(destinationBytes + static_cast<size_t>(row) * destinationPitch,
                    mip.pixels.data() + static_cast<size_t>(row) * mip.rowPitch,
                    static_cast<size_t>(region.rowSize));
      }
    }
  }
  upload.value->Unmap(0, nullptr);
  ComPtr<ID3D12CommandAllocator> allocator;
  if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&allocator.value)))) {
    error = "CreateCommandAllocator failed";
    return false;
  }
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.value, nullptr,
                                       IID_PPV_ARGS(&list.value)))) {
    error = "CreateCommandList failed";
    return false;
  }
  Transition(list.value, destination, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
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
      sourceLocation.pResource = upload.value;
      sourceLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      sourceLocation.PlacedFootprint = placed;
      list.value->CopyTextureRegion(&targetLocation, 0, 0, 0, &sourceLocation, nullptr);
    }
  }
  Transition(list.value, destination, D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  return SubmitAndWait(device, list.value, "texture write", error);
}

// One-shot check per attempt: does the engine's texture now hold the mod's pixels? Returns
// 1 (landed), 0 (did not land), -1 (unknown / already measured).
int VerifyTiledCopy(uintptr_t original, const TextureOverrideArm& arm, const char* attempt) {
  {
    std::lock_guard lock(g_verifyMutex);
    if (!g_verifiedTiledCopies.insert(original).second) return -1;
  }
  std::vector<uint8_t> expected;
  std::vector<uint8_t> actual;
  uint32_t expectedPitch = 0;
  uint32_t expectedRows = 0;
  uint32_t actualPitch = 0;
  uint32_t actualRows = 0;
  std::string error;
  if (!ReadMip0Into(reinterpret_cast<ID3D12Resource*>(arm.resource), expected, expectedPitch,
                    expectedRows, error) ||
      !ReadMip0Into(reinterpret_cast<ID3D12Resource*>(original), actual, actualPitch, actualRows,
                    error)) {
    _MESSAGE("%s: %s verify ps=t%u unavailable: %s", kPluginName, attempt, arm.shaderRegister,
             error.c_str());
    return -1;
  }
  if (expectedPitch != actualPitch || expectedRows != actualRows) {
    _MESSAGE("%s: %s verify ps=t%u shape differs (rows=%u pitch=%u vs rows=%u pitch=%u)", kPluginName,
             attempt, arm.shaderRegister, expectedRows, expectedPitch, actualRows, actualPitch);
    return -1;
  }
  size_t differing = 0;
  size_t firstDifference = 0;
  size_t expectedNonZero = 0;
  size_t actualNonZero = 0;
  for (size_t i = 0; i < expected.size(); ++i) {
    if (expected[i] != 0) ++expectedNonZero;
    if (actual[i] != 0) ++actualNonZero;
    if (expected[i] == actual[i]) continue;
    if (differing == 0) firstDifference = i;
    ++differing;
  }
  // The readback of a 64KB swizzled resource is not a defined operation, so the numbers alone do
  // not say whether the write or the read is at fault: the nonzero counts say whether either side
  // carries data at all, and the mapped tile count says whether the resource is even resident.
  _MESSAGE("%s: %s verify ps=t%u resource=0x%llX differing=%zu/%zu first=%zu landed=%d expected-nonzero=%zu actual-nonzero=%zu mapped-tiles=%u",
           kPluginName, attempt, arm.shaderRegister, static_cast<unsigned long long>(original),
           differing, expected.size(), firstDifference, differing == 0 ? 1 : 0, expectedNonZero,
           actualNonZero, TiledResourceMappedTiles(original));
  return differing == 0 ? 1 : 0;
}

bool CopyKnownIneffective(uintptr_t resource) {
  if (g_copyIneffectiveCount.load(std::memory_order_relaxed) == 0) return false;
  std::lock_guard lock(g_copyIneffectiveMutex);
  return g_copyIneffective.contains(resource);
}

void MarkCopyIneffective(uintptr_t resource, uint32_t shaderRegister) {
  {
    // The copy was already measured; let the next attempt be measured on its own.
    std::lock_guard lock(g_verifyMutex);
    g_verifiedTiledCopies.erase(resource);
  }
  std::lock_guard lock(g_copyIneffectiveMutex);
  if (!g_copyIneffective.insert(resource).second) return;
  g_copyIneffectiveCount.store(static_cast<uint32_t>(g_copyIneffective.size()),
                               std::memory_order_release);
  _MESSAGE("%s: in-place copy does not reach ps=t%u resource=0x%llX - switching that texture to buffer writes",
           kPluginName, shaderRegister, static_cast<unsigned long long>(resource));
}

void MarkTiledWriteFailed(uintptr_t original) {
  std::lock_guard lock(g_tiledMutex);
  const auto found = g_tiledTargets.find(original);
  if (found == g_tiledTargets.end() || found->second.failed) return;
  found->second.failed = true;
  _MESSAGE("%s: texture write does not land for resource=0x%llX - leaving it to the SRV override",
           kPluginName, static_cast<unsigned long long>(original));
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

bool EnsureTiledWrite(uintptr_t original, const TextureOverrideArm& arm,
                      const D3D12_RESOURCE_DESC& desc, std::string& error) {
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.Width == 0 ||
      desc.Height == 0) {
    error = "original is not a 2D texture";
    return false;
  }
  // Only the replay thread inserts entries, so a pointer taken here stays valid; the GPU work below
  // must not run under the lock or the upload hook would stall behind a fence wait.
  TiledTarget* target = nullptr;
  {
    std::lock_guard lock(g_tiledMutex);
    const bool fresh = g_tiledTargets.find(original) == g_tiledTargets.end();
    target = &g_tiledTargets[original];
    target->blockBytes = CompressedBlockBytes(static_cast<uint32_t>(desc.Format));
    if (fresh) {
      g_tiledTargetCount.store(static_cast<uint32_t>(g_tiledTargets.size()),
                               std::memory_order_release);
    }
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
    target->mips.clear();
    target->ready = false;
    target->writes = 0;
    target->dirty.store(true, std::memory_order_relaxed);
  }
  if (!target->ready) {
    // The whole chain, not just mip 0: the engine shows the reduced levels at a distance.
    const uint32_t readLayers2 = arm.replaceArraySize != 0 ? arm.replaceArraySize : 1;
    if (!ReadMipsInto(reinterpret_cast<ID3D12Resource*>(arm.resource), desc.MipLevels, readLayers2,
                      target->mips, error)) {
      target->failed = true;
      g_diagTiledFailures.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (CanAdaptFormat(static_cast<uint32_t>(desc.Format), arm.replaceFormat)) {
      AdaptMipFormat(target->mips, static_cast<uint32_t>(desc.Format), arm.replaceFormat);
      static std::atomic<uint64_t> adaptLog{0};
      if (adaptLog.fetch_add(1, std::memory_order_relaxed) < 8) {
        _MESSAGE("%s: texture format adapted %u -> %u for resource=0x%llX",
                 kPluginName, arm.replaceFormat, static_cast<uint32_t>(desc.Format),
                 static_cast<unsigned long long>(original));
      }
    }
    // The chain is layer-major; the writer needs both counts to address it.
    target->sourceLayers = std::max<uint32_t>(1, readLayers2);
    target->sourceLevels = static_cast<uint32_t>(target->mips.size()) / target->sourceLayers;
    if (target->sourceLevels == 0) {
      target->failed = true;
      error = "replacement read returned no mip levels";
      g_diagTiledFailures.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    target->ready = true;
  }
  const uint64_t now = GetTickCount64();
  g_diagTiledCalls.fetch_add(1, std::memory_order_relaxed);
  if (target->writes > 0 &&
      (!target->dirty.load(std::memory_order_relaxed) || now < target->nextWrite)) {
    if (!target->dirty.load(std::memory_order_relaxed)) {
      g_diagTiledSkipClean.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_diagTiledSkipThrottle.fetch_add(1, std::memory_order_relaxed);
    }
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
  if (target->writes == 1) {
    _MESSAGE("%s: texture chain written resource=0x%llX levels=%zu layers=%u slices=%u (original mips=%u)",
             kPluginName, static_cast<unsigned long long>(original), target->mips.size(),
             target->sourceLayers,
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

}  // namespace

// Registered as the SRV substitution callback; defined below.
bool SubstituteModTexture(uintptr_t resource, D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                          uintptr_t& replacement);
// Registered as the descriptor-copy observer; defined below.
void ObserveDescriptorCopy(uintptr_t destination, uintptr_t source, uint32_t count,
                           uint32_t increment);

void InitializeModLoader() {
  if (g_initialized) return;
  g_initialized = true;
  // The engine's own writes tell us when an in-place copy went stale (see CopiedTexture).
  SetTextureUploadObserver(&ObserveTextureUpload);
  // Building the engine's SRVs for the replacement keeps them stable for every frame.
  SetSrvSubstitutionCallback(&SubstituteModTexture);
  // Re-pointing the engine's copied descriptors is opt-in: writing into its descriptor heaps from
  // that hook crashed the game.
  if (g_config.textureDescriptorFix) SetDescriptorCopyObserver(&ObserveDescriptorCopy);
  // Tile uploads invalidate whatever the mod wrote into a streamed texture.
  SetTiledUploadObserver(&ObserveTiledUpload);
  SetTiledUploadBlocker(&BlockEngineUploadIntoModTexture);
  ScanMods();
}

void PollMods(bool force) {
  if (force || !g_initialized) {
    g_initialized = true;
    ScanMods();
  }
  // A detected resource reload runs the F9 path (measured in game: F9 after a reload restores both
  // geometry and textures). Throttled so a burst of re-adoptions does not re-upload every texture.
  if (g_rescanRequested.load(std::memory_order_acquire)) {
    const uint64_t now = GetTickCount64();
    if (now - g_lastRescan >= 2000) {
      g_rescanRequested.store(false, std::memory_order_release);
      g_lastRescan = now;
      _MESSAGE("%s: resource reload detected - rescanning the mods (same as pressing the reload hotkey)",
               kPluginName);
      ScanMods();
    }
  }
  DrainMaterialProbes();
  ProcessSourceProbes();
  VerifyPending();
  BuildPending();
  const uint64_t now = GetTickCount64();
  if (now - g_lastDiagLog < 5000) return;
  g_lastDiagLog = now;
  _MESSAGE("%s: mod diag: vbSwap=%llu ibSwap=%llu drawApplied=%llu drawMissed=%llu adopt=%llu probe=%llu probeMiss=%llu hide=%llu hideVerify=%llu texRewrite=%llu texUnknown=%llu descCopy=%llu descFix=%llu tileWrite=%llu tileDirty=%llu tileFail=%llu texPathWrite=%llu texPathCopy=%llu texPathView=%llu",
           kPluginName, static_cast<unsigned long long>(g_diagVbSwaps.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagIbSwaps.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDrawApplied.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDrawMissed.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagAdopted.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagProbes.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagProbeMisses.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHides.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHideReverified.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureRewrites.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureUnknown.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDescriptorCopies.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDescriptorFixes.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledWrites.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledDirty.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledFailures.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureWrites.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureCopies.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureViews.load(std::memory_order_relaxed)));
  _MESSAGE("%s: texture slots left to the engine (format/shape mismatch): %llu", kPluginName,
           static_cast<unsigned long long>(g_diagTextureMismatch.load(std::memory_order_relaxed)));
  _MESSAGE("%s: tile write calls=%llu wrote=%llu skipClean=%llu skipThrottle=%llu dirtyMarks=%llu",
           kPluginName,
           static_cast<unsigned long long>(g_diagTiledCalls.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledWrites.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledSkipClean.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledSkipThrottle.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledDirty.load(std::memory_order_relaxed)));
  // Which written texture is still being streamed by the engine: the dirty count only ever grows
  // while it uploads, so a target whose writes stop but whose dirty count is far above the number of
  // writes is the one that "sometimes looks original".
  {
    std::lock_guard lock(g_tiledMutex);
    char text[512] = {};
    size_t used = 0;
    for (const auto& entry : g_tiledTargets) {
      if (entry.second.writes == 0) continue;
      const int written = std::snprintf(text + used, sizeof(text) - used, " 0x%llX:w%u:m%X",
                                        static_cast<unsigned long long>(entry.first),
                                        entry.second.writes, entry.second.dirtyMips);
      if (written <= 0 || used + static_cast<size_t>(written) >= sizeof(text)) break;
      used += static_cast<size_t>(written);
    }
    if (used > 0) {
      _MESSAGE("%s: texture targets written:%s", kPluginName, text);
    }
  }
}

void LogMods() {
  const auto snapshot = GetSnapshot();
  uint32_t verified = 0;
  uint32_t ready = 0;
  uint32_t textures = 0;
  for (ModSlot* slot : *snapshot) {
    if (slot->verified.load(std::memory_order_acquire)) ++verified;
    if (slot->ready.load(std::memory_order_acquire)) ++ready;
    for (const auto& texture : slot->textures) {
      if (texture->ready.load(std::memory_order_acquire)) ++textures;
    }
  }
  _MESSAGE("%s: mod loader: %zu package(s), %u verified, %u ready, %u texture(s) ready", kPluginName,
           snapshot->size(), verified, ready, textures);
  for (ModSlot* slot : *snapshot) {
    const auto sources = slot->sources.load(std::memory_order_acquire);
    _MESSAGE("%s: mod %s | count=%u stride=%u start=%u verified=%d ready=%d sources=%zu textures=%zu",
             kPluginName, slot->key.c_str(), slot->count, slot->stride, slot->start,
             slot->verified.load() ? 1 : 0, slot->ready.load() ? 1 : 0,
             sources != nullptr ? sources->count : 0, slot->textures.size());
  }
}

bool ApplyModVertexBinding(uint32_t* payload) {
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3C) return false;
  uint64_t object = 0;
  std::memcpy(&object, payload + 2, sizeof(object));
  g_boundVb[0].object = static_cast<uintptr_t>(object);
  g_boundVb[0].offset = payload[1];
  g_boundVb[0].stride = 0;
  g_engineVbOffset = payload[1];
  g_engineVbOffsetValid = true;
  // Observation only: the engine's bind handler skips a bind when the token payload equals the
  // value in the replay context, so a rewritten payload makes it skip a bind that is no longer in
  // effect and the parts draw with each other's buffers.
  return false;
}

bool ApplyModIndexBinding(uint32_t* payload) {
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3D) return false;
  uint64_t object = 0;
  std::memcpy(&object, payload + 1, sizeof(object));
  g_boundIb = static_cast<uintptr_t>(object);
  return false;
}

bool ApplyModDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload,
                  void* ctx) {
  if (!g_config.applyGeometry) return false;
  if (payload == nullptr || ctx == nullptr) return false;
  if (sample.vb0 == 0 || sample.ib == 0) return false;
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled) continue;
    if (!MatchesDraw(*slot, sample, count, start)) continue;
    if (!slot->ready.load(std::memory_order_acquire)) continue;
    const auto sources = slot->sources.load(std::memory_order_acquire);
    const bool known = sources != nullptr && sources->Contains(sample.vb0, sample.ib);
    if (!known) {
      // A pair that was never hashed may be this package after a resource reload; only a readback
      // can tell, so ask the worker for one and let the engine's draw through unchanged meanwhile.
      RequestSourceProbe(*slot, sample, count, sample.stride, start);
      g_diagDrawMissed.fetch_add(1, std::memory_order_relaxed);
      const uint64_t now = GetTickCount64();
      static std::atomic<uint64_t> mismatchLog{0};
      if (slot->mismatchLogs < 8 || now - slot->lastAdoptTick > 5000) {
        ++slot->mismatchLogs;
        if (mismatchLog.fetch_add(1, std::memory_order_relaxed) < 12) {
          _MESSAGE("%s: mod draw mismatch: %s | vb=0x%llX src=%d ib=0x%llX src=%d", kPluginName,
                   slot->key.c_str(), static_cast<unsigned long long>(sample.vb0),
                   sources != nullptr && sources->ContainsVb(sample.vb0) ? 1 : 0,
                   static_cast<unsigned long long>(sample.ib),
                   sources != nullptr && sources->ContainsIb(sample.ib) ? 1 : 0);
        }
      }
      continue;
    }
    const uint32_t indexCount = slot->indexCount.load(std::memory_order_acquire);
    if (indexCount == 0) continue;
    std::string error;
    if (!BindOwnGeometry(*slot, ctx, 0, error)) continue;
    // Index range of the draw: from the first index, the whole replacement mesh.
    payload[3] = 0;
    payload[4] = indexCount;
    g_diagDrawApplied.fetch_add(1, std::memory_order_relaxed);
    if (!slot->appliedLogged.exchange(true, std::memory_order_acq_rel)) {
      _MESSAGE("%s: mod applied: %s | vb=0x%llX view=0x%llX", kPluginName, slot->key.c_str(),
               static_cast<unsigned long long>(slot->vb.load(std::memory_order_acquire)),
               static_cast<unsigned long long>(sample.vb0));
    }
    return true;
  }
  return false;
}

void RestoreModDrawBinding(void* ctx, const DrawSample& sample) {
  if (ctx == nullptr) return;
  auto* list = ContextCommandList(ctx);
  if (list == nullptr) return;
  D3D12_VERTEX_BUFFER_VIEW vertex{};
  uint32_t offset = 0;
  uint32_t stride = sample.stride;
  if (g_boundVb[0].object == sample.vb0) {
    offset = g_boundVb[0].offset;
    if (g_boundVb[0].stride != 0) stride = g_boundVb[0].stride;
  }
  if (EngineVertexView(sample.vb0, offset, stride, vertex)) {
    list->IASetVertexBuffers(0, 1, &vertex);
  }
  if (sample.ib != 0) {
    // The engine's 3D handler hands &object[0x40] to IASetIndexBuffer, so the view is stored inline
    // at that offset.
    list->IASetIndexBuffer(reinterpret_cast<const D3D12_INDEX_BUFFER_VIEW*>(sample.ib + 0x40));
  }
  WriteContextPointer(ctx, kCtxVertexBuffer, sample.vb0);
  WriteContextPointer(ctx, kCtxBoundIb, sample.ib);
  if (g_engineVbOffsetValid) {
    WriteContextU32(ctx, kCtxVbOffset, g_engineVbOffset);
    g_engineVbOffsetValid = false;
  }
}

bool SkipModDraws(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload) {
  if (!g_config.applyGeometry) return false;
  if (payload == nullptr || !sample.ok) return false;
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled || !slot->verified.load(std::memory_order_acquire)) continue;
    for (HideSpec& hide : slot->hides) {
      if (hide.count != count || hide.stride != sample.stride || hide.start != start) continue;
      if (hide.vbHash != 0 && hide.ibHash != 0) {
        // The recorded pair identifies the duplicate after a reload too, so a stored pair that no
        // longer matches is re-hashed instead of dropping the hide: hiding nothing leaves the
        // original geometry drawn on top of the mod (visible as z-fighting flicker).
        if (!hide.verified || hide.verifiedVb != sample.vb0 || hide.verifiedIb != sample.ib) {
          uint64_t vbHash = 0;
          uint64_t ibHash = 0;
          std::string error;
          if (!ReadGeometrySignatures(sample.vb0, sample.ib, count, sample.stride, start,
                                      hide.firstVertex, hide.vertexCount, vbHash, ibHash, error)) {
            continue;
          }
          if (vbHash != hide.vbHash || ibHash != hide.ibHash) continue;
          const bool reverified = hide.verified;
          hide.verified = true;
          hide.verifiedVb = sample.vb0;
          hide.verifiedIb = sample.ib;
          if (reverified) {
            g_diagHideReverified.fetch_add(1, std::memory_order_relaxed);
            _MESSAGE("%s: mod hide re-verified after a resource change: %s | count=%u stride=%u vb=0x%llX ib=0x%llX",
                     kPluginName, slot->key.c_str(), count, sample.stride,
                     static_cast<unsigned long long>(sample.vb0),
                     static_cast<unsigned long long>(sample.ib));
          }
        }
      }
      payload[3] = 0;
      payload[4] = 0;
      g_diagHides.fetch_add(1, std::memory_order_relaxed);
      static std::atomic<uint64_t> hideLog{0};
      if (hideLog.fetch_add(1, std::memory_order_relaxed) < 8) {
        _MESSAGE("%s: mod hide draw: %s | count=%u stride=%u start=%u", kPluginName,
                 slot->key.c_str(), count, sample.stride, start);
      }
      return true;
    }
  }
  return false;
}

void ArmTextureOverrides(const DrawSample& sample, uint32_t count, uint32_t start) {
  g_armedCount = 0;
  if (!g_config.applyTextures) return;
  const auto snapshot = GetSnapshot();
  if (snapshot->empty() || !sample.ok) return;
  for (ModSlot* slot : *snapshot) {
    if (!MatchesDraw(*slot, sample, count, start)) continue;
    for (const auto& texture : slot->textures) {
      if (g_armedCount >= kMaxArmedOverrides) return;
      if (!texture->ready.load(std::memory_order_acquire)) continue;
      const uintptr_t resource = texture->resource.load(std::memory_order_acquire);
      if (resource == 0) continue;
      TextureOverrideArm& arm = g_armed[g_armedCount++];
      arm = TextureOverrideArm{};
      // A texture exported from a different pass of the same mesh carries that pass's PSO hash, so
      // demanding it at draw time drops the slot (measured on the sheath: its albedo never applied).
      // The draw itself already matched this package, so a hash that cannot match is relaxed to
      // "any PSO" instead of losing the texture.
      const uint64_t textureHash = texture->psHash != 0 ? texture->psHash : slot->psHash;
      if (slot->psHash != 0 && textureHash != slot->psHash) {
        static std::atomic<uint64_t> relaxedLog{0};
        if (relaxedLog.fetch_add(1, std::memory_order_relaxed) < 8) {
          _MESSAGE("%s: texture ps_hash differs from the package (ps=t%u 0x%llX vs 0x%llX) - applying it on this draw anyway",
                   kPluginName, texture->shaderRegister,
                   static_cast<unsigned long long>(textureHash),
                   static_cast<unsigned long long>(slot->psHash));
        }
        arm.psHash = 0;
      } else {
        arm.psHash = textureHash;
      }
      arm.shaderRegister = texture->shaderRegister;
      arm.registerSpace = texture->registerSpace;
      arm.resource = resource;
      arm.replaceFormat = texture->loaded.format;
      arm.replaceWidth = texture->loaded.width;
      arm.replaceHeight = texture->loaded.height;
      arm.replaceMips = texture->loaded.mips;
      arm.replaceArraySize = texture->loaded.arraySize;
      arm.replaceCube = texture->loaded.cube;
      arm.originalFormat = texture->format;
      arm.originalWidth = texture->width;
      arm.originalHeight = texture->height;
      arm.originalMips = texture->mips;
      arm.originalArraySize = texture->arraySize;
      arm.hasOriginal = texture->width != 0 || texture->height != 0;
    }
  }
}

uint32_t ArmedTextureOverrides(TextureOverrideArm* arms, uint32_t capacity) {
  if (arms == nullptr || capacity == 0 || g_armedCount == 0) return 0;
  const uint32_t count = std::min(g_armedCount, capacity);
  std::memcpy(arms, g_armed, static_cast<size_t>(count) * sizeof(TextureOverrideArm));
  return count;
}

bool ApplyTextureOverride(const TextureOverrideArm& arm, uintptr_t descriptor, uintptr_t original,
                          std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || arm.resource == 0 || descriptor == 0) {
    error = "device or resource missing";
    return false;
  }
  if (original == arm.resource) return true;  // already points at our replacement
  if (original == 0) g_diagTextureUnknown.fetch_add(1, std::memory_order_relaxed);
  if (arm.shaderRegister == 3) {
    static std::atomic<uint64_t> t3Log{0};
    if (t3Log.fetch_add(1, std::memory_order_relaxed) < 24) {
      _MESSAGE("%s: t3 descriptor=0x%llX current=0x%llX ours=0x%llX", kPluginName,
               static_cast<unsigned long long>(descriptor),
               static_cast<unsigned long long>(original),
               static_cast<unsigned long long>(arm.resource));
    }
  }
  D3D12_RESOURCE_DESC originalDesc{};
  bool haveOriginal = false;
  if (arm.hasOriginal) {
    if (original == 0) {
      error = "original texture is not tracked";
      return false;
    }
    originalDesc = reinterpret_cast<ID3D12Resource*>(original)->GetDesc();
    haveOriginal = true;
    if (arm.shaderRegister != 0 &&
        originalDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
      error = "original is not a 2D texture";
      return false;
    }
    // The recorded properties guard the in-place copy, not the SRV override: a reload can hand the
    // same material slot a different mip chain, and refusing to override then leaves the original.
    const bool shapeMatches =
        (arm.originalWidth == 0 || originalDesc.Width == arm.originalWidth) &&
        (arm.originalHeight == 0 || originalDesc.Height == arm.originalHeight) &&
        (arm.originalMips == 0 || originalDesc.MipLevels == arm.originalMips) &&
        (arm.originalArraySize == 0 || originalDesc.DepthOrArraySize == arm.originalArraySize);
    if (!shapeMatches) {
      static std::atomic<uint64_t> shapeLog{0};
      if (shapeLog.fetch_add(1, std::memory_order_relaxed) < 24) {
        _MESSAGE("%s: texture override ps=t%u: original differs from export (fmt=%u %llux%llu mips=%u array=%u vs fmt=%u %ux%u mips=%u array=%u) - using SRV override",
                 kPluginName, arm.shaderRegister, static_cast<uint32_t>(originalDesc.Format),
                 static_cast<unsigned long long>(originalDesc.Width),
                 static_cast<unsigned long long>(originalDesc.Height), originalDesc.MipLevels,
                 originalDesc.DepthOrArraySize, arm.originalFormat, arm.originalWidth,
                 arm.originalHeight, arm.originalMips, arm.originalArraySize);
      }
    }
  }
  if (haveOriginal && arm.resource != 0) {
    QueueMaterialProbe(arm.shaderRegister, original);
    // Remember original -> replacement so SRVs the engine builds from now on start out pointing at
    // the replacement instead of being rewritten at every draw.
    std::lock_guard lock(g_textureMutex);
    const auto found = g_textureTargets.find(original);
    if (found == g_textureTargets.end() || found->second.resource != arm.resource) {
      g_textureTargets[original] = arm;
      // Material level: re-point the engine's own view object for this descriptor at the replacement,
      // so every later SRV it builds from that view already uses the mod's texture.
      PatchEngineDescriptorView(descriptor, original, arm.resource);
    }
  }
  if (haveOriginal && arm.shaderRegister == 3) {
    static std::atomic<uint64_t> copyCheckLog{0};
    if (copyCheckLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: copy check ps=t3 original fmt=%u %llux%llu mips=%u array=%u | replacement fmt=%u %ux%u mips=%u array=%u",
               kPluginName, static_cast<uint32_t>(originalDesc.Format),
               static_cast<unsigned long long>(originalDesc.Width),
               static_cast<unsigned long long>(originalDesc.Height), originalDesc.MipLevels,
               originalDesc.DepthOrArraySize, arm.replaceFormat, arm.replaceWidth,
               arm.replaceHeight, arm.replaceMips, arm.replaceArraySize);
    }
  }
  // A typeless original and a concrete replacement of the same family have identical block layout,
  // so they can be written in place too; comparing the raw enum would send those to the SRV
  // override, which is the path that flickers.
  const auto familyOf = [](uint32_t format) {
    const uint32_t concrete = ConcreteFormat(format);
    return concrete != 0 ? concrete : format;
  };
  const bool sameShape =
      haveOriginal &&
      familyOf(static_cast<uint32_t>(originalDesc.Format)) == familyOf(arm.replaceFormat) &&
      originalDesc.Width == arm.replaceWidth && originalDesc.Height == arm.replaceHeight &&
      originalDesc.MipLevels == arm.replaceMips &&
      originalDesc.DepthOrArraySize == arm.replaceArraySize;
  const bool swizzled = haveOriginal && IsSwizzledTextureLayout(originalDesc.Layout);
  const bool copyWorks = original != 0 && !CopyKnownIneffective(original);
  // The buffer write fills mip 0 only, so it does not need matching mip/array counts: those come
  // from the engine's own mip chain and our extra layers simply go unused. Requiring them sent
  // half of the slots to the per-draw SRV override, which is the path that flickers.
  const bool convertible =
      haveOriginal &&
      CanAdaptFormat(static_cast<uint32_t>(originalDesc.Format), arm.replaceFormat) &&
      originalDesc.Width == arm.replaceWidth && originalDesc.Height == arm.replaceHeight &&
      originalDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  const bool writableShape =
      haveOriginal &&
      (familyOf(static_cast<uint32_t>(originalDesc.Format)) == familyOf(arm.replaceFormat) ||
       convertible) &&
      originalDesc.Width == arm.replaceWidth && originalDesc.Height == arm.replaceHeight &&
      originalDesc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  // The buffer write is what replaces the useless texture-to-texture copy for swizzled resources, so
  // it must not be gated on the copy path: a resource where the copy was measured to do nothing is
  // exactly the one that needs the buffer write, not the SRV override.
  const bool bufferWrite =
      writableShape && haveOriginal && original != 0 && (swizzled || g_config.textureTileWrite);
  const bool copyable = sameShape && copyWorks && !bufferWrite;
  if (bufferWrite) {
    std::string writeError;
    if (EnsureTiledWrite(original, arm, originalDesc, writeError)) {
      static std::atomic<uint64_t> writeLog{0};
      if (writeLog.fetch_add(1, std::memory_order_relaxed) < 16) {
        _MESSAGE("%s: texture written into original resource ps=t%u resource=0x%llX", kPluginName,
                 arm.shaderRegister, static_cast<unsigned long long>(original));
      }
      // The write is trusted on purpose: reading a 64KB swizzled resource back is not a defined
      // operation, so the comparison cannot say whether the write or the read failed, and a false
      // "did not land" falls back to the per-draw SRV override, which is what flickers. Measured in
      // game: the buffer write does put the mod's pixels on screen, while the readback disagrees.
      g_diagTextureWrites.fetch_add(1, std::memory_order_relaxed);
      if (g_config.textureVerifyLog) VerifyTiledCopy(original, arm, "texture write");
      return true;
    }
    static std::atomic<uint64_t> writeFailLog{0};
    if (writeFailLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: texture write unavailable ps=t%u: %s - using SRV override", kPluginName,
               arm.shaderRegister, writeError.c_str());
    }
  }
  if (copyable) {
    const uintptr_t boundResource = original;
    if (boundResource == 0) {
      error = "original texture is not tracked";
      return false;
    }
    const uint64_t now = GetTickCount64();
    uint32_t uploads = 0;
    bool upToDate = false;
    bool throttled = false;
    {
      std::lock_guard lock(g_textureMutex);
      const bool fresh = g_copiedTextures.find(boundResource) == g_copiedTextures.end();
      CopiedTexture& state = g_copiedTextures[boundResource];
      if (fresh) {
        g_copiedTextureCount.store(static_cast<uint32_t>(g_copiedTextures.size()),
                                   std::memory_order_release);
      }
      // A recycled address can carry a different texture now; the recorded shape tells us.
      if (state.width != originalDesc.Width || state.height != originalDesc.Height ||
          state.format != static_cast<uint32_t>(originalDesc.Format) ||
          state.mips != originalDesc.MipLevels ||
          state.arraySize != originalDesc.DepthOrArraySize) {
        state = CopiedTexture{};
        state.width = originalDesc.Width;
        state.height = originalDesc.Height;
        state.format = static_cast<uint32_t>(originalDesc.Format);
        state.mips = originalDesc.MipLevels;
        state.arraySize = originalDesc.DepthOrArraySize;
      }
      uploads = state.uploads;
      upToDate = state.copied && state.copiedUploads == state.uploads;
      throttled = !upToDate && now < state.nextCopy;
    }
    if (upToDate || throttled) return true;
    std::string copyError;
    if (CopyReplacementIntoOriginal(reinterpret_cast<ID3D12Resource*>(boundResource),
                                    reinterpret_cast<ID3D12Resource*>(arm.resource),
                                    originalDesc, copyError)) {
      {
        std::lock_guard lock(g_textureMutex);
        CopiedTexture& state = g_copiedTextures[boundResource];
        state.copied = true;
        state.copiedUploads = uploads;  // an upload during the copy leaves uploads ahead
        state.nextCopy = now + 400;
      }
      _MESSAGE("%s: texture copied into original resource ps=t%u resource=0x%llX (uploads=%u layout=%u)",
               kPluginName, arm.shaderRegister, static_cast<unsigned long long>(boundResource),
               uploads, static_cast<uint32_t>(originalDesc.Layout));
      g_diagTextureCopies.fetch_add(1, std::memory_order_relaxed);
      if (g_config.textureVerifyLog) {
        const int landed = VerifyTiledCopy(boundResource, arm, "copy");
        if (landed == 0) MarkCopyIneffective(boundResource, arm.shaderRegister);
      }
      return true;
    }
    error = "in-place copy failed: " + copyError;
    static std::atomic<uint64_t> copyFailLog{0};
    if (copyFailLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: in-place copy failed ps=t%u: %s", kPluginName, arm.shaderRegister,
               copyError.c_str());
    }
  }
  // The override replaces the view the engine built for its own resource, so it has to describe the
  // same shape and format family. Binding a 9-layer view where the shader indexes 12 reads past the
  // end of the array, which shows up as a garbage texture, and because the engine rewrites that
  // descriptor every frame it also flickers. Measured on the sheath's t17 (export BC6H array 9,
  // runtime BC7 array 12).
  if (haveOriginal &&
      (originalDesc.DepthOrArraySize != std::max(1u, arm.replaceArraySize) ||
       (familyOf(static_cast<uint32_t>(originalDesc.Format)) != familyOf(arm.replaceFormat) &&
        !convertible))) {
    g_diagTextureMismatch.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> mismatchLog{0};
    if (mismatchLog.fetch_add(1, std::memory_order_relaxed) < 16) {
      _MESSAGE("%s: leaving the engine's texture for ps=t%u: array/format differs from the export (runtime fmt=%u array=%u, export fmt=%u array=%u)",
               kPluginName, arm.shaderRegister, static_cast<uint32_t>(originalDesc.Format),
               originalDesc.DepthOrArraySize, arm.replaceFormat, arm.replaceArraySize);
    }
    return false;
  }
  // The engine creates the SRV for this resource itself (measured: hundreds of creations within
  // seconds), and the substitution callback hands it the mod's texture when it does. Writing the
  // descriptor here as well is what raced with the engine, so leave the descriptor to the engine.
  if (g_config.textureSrvSubstitute && haveOriginal) {
    static std::atomic<uint64_t> substituteOnlyLog{0};
    if (substituteOnlyLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: texture ps=t%u left to the engine's own SRV creation (resource=0x%llX)",
               kPluginName, arm.shaderRegister, static_cast<unsigned long long>(original));
    }
    return true;
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  if (!BuildReplacementViewDesc(arm, view, error)) return false;
  {
    // Why the resource write was not used: this is the only path that writes into a descriptor the
    // engine also writes, so every occurrence is worth naming.
    const char* reason = "no original resource";    if (haveOriginal) {
      if (!writableShape) reason = "shape or format cannot be written";
      else if (!swizzled && !g_config.textureTileWrite) reason = "original is linear";
      else reason = "no original";
    }
    static std::atomic<uint64_t> srvLog{0};
    if (srvLog.fetch_add(1, std::memory_order_relaxed) < 32) {
      _MESSAGE("%s: SRV override ps=t%u (%s) resource=0x%llX fmt=%u %llux%llu mips=%u array=%u",
               kPluginName, arm.shaderRegister, reason,
               static_cast<unsigned long long>(original),
               static_cast<uint32_t>(originalDesc.Format),
               static_cast<unsigned long long>(originalDesc.Width),
               static_cast<unsigned long long>(originalDesc.Height), originalDesc.MipLevels,
               originalDesc.DepthOrArraySize);
    }
  }
  device->CreateShaderResourceView(reinterpret_cast<ID3D12Resource*>(arm.resource), &view,
                                   D3D12_CPU_DESCRIPTOR_HANDLE{descriptor});
  {
    std::lock_guard lock(g_textureMutex);
    if (g_overriddenDescriptors.size() < 512 &&
        g_overriddenDescriptors.find(descriptor) == g_overriddenDescriptors.end()) {
      g_overriddenDescriptors[descriptor] = arm;
      g_overriddenCount.store(static_cast<uint32_t>(g_overriddenDescriptors.size()),
                              std::memory_order_release);
      const uintptr_t low = g_overriddenLow.load(std::memory_order_relaxed);
      if (low == 0 || descriptor < low) g_overriddenLow.store(descriptor, std::memory_order_relaxed);
      if (descriptor > g_overriddenHigh.load(std::memory_order_relaxed)) {
        g_overriddenHigh.store(descriptor, std::memory_order_relaxed);
      }
    }
  }
  g_diagTextureRewrites.fetch_add(1, std::memory_order_relaxed);
  g_diagTextureViews.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool SubstituteModTexture(uintptr_t resource, D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                          uintptr_t& replacement) {
  if (resource == 0) return false;
  TextureOverrideArm arm;
  {
    std::lock_guard lock(g_textureMutex);
    const auto found = g_textureTargets.find(resource);
    if (found == g_textureTargets.end()) return false;
    arm = found->second;
  }
  if (arm.resource == 0) return false;
  std::string error;
  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  if (!BuildReplacementViewDesc(arm, view, error)) return false;
  desc = view;
  replacement = arm.resource;
  return true;
}

// Only used when TextureDescriptorFix is enabled: re-point the descriptors the mod owns in a copy
// right after the engine made it. Writing into the engine's descriptor heaps can crash the game, so
// this stays opt-in.
void ObserveDescriptorCopy(uintptr_t destination, uintptr_t source, uint32_t count,
                           uint32_t increment) {
  (void)source;
  if (count == 0 || increment == 0 || destination == 0) return;
  g_diagDescriptorCopies.fetch_add(1, std::memory_order_relaxed);
  if (g_overriddenCount.load(std::memory_order_relaxed) == 0) return;
  const uint64_t span = static_cast<uint64_t>(count - 1) * increment;
  if (span > UINTPTR_MAX) return;
  const uintptr_t last = destination + static_cast<uintptr_t>(span);
  if (last < g_overriddenLow.load(std::memory_order_relaxed) ||
      destination > g_overriddenHigh.load(std::memory_order_relaxed)) {
    return;
  }
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr) return;
  constexpr uint32_t kMaxFixes = 16;
  uintptr_t handles[kMaxFixes] = {};
  TextureOverrideArm arms[kMaxFixes];
  uint32_t found = 0;
  {
    std::lock_guard lock(g_textureMutex);
    for (const auto& entry : g_overriddenDescriptors) {
      if (found == kMaxFixes) break;
      const uintptr_t handle = entry.first;
      if (handle < destination || handle > last) continue;
      if ((handle - destination) % increment != 0) continue;
      handles[found] = handle;
      arms[found] = entry.second;
      ++found;
    }
  }
  for (uint32_t i = 0; i < found; ++i) {
    if (arms[i].resource == 0) continue;
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    std::string error;
    if (!BuildReplacementViewDesc(arms[i], view, error)) continue;
    auto* resource = reinterpret_cast<ID3D12Resource*>(arms[i].resource);
    if (resource == nullptr) continue;
    D3D12_CPU_DESCRIPTOR_HANDLE copied{handles[i]};
    device->CreateShaderResourceView(resource, &view, copied);
    g_diagDescriptorFixes.fetch_add(1, std::memory_order_relaxed);
  }
}
