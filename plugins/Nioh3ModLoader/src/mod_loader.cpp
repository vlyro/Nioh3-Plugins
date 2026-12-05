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
#include <unordered_set>
#include <vector>

#include "config.h"
#include "d3d12_texture.h"
#include "geometry_signature.h"
#include "ktgl_views.h"
#include "own_mesh.h"
#include "plugin.h"
#include "texture_content.h"

namespace {

constexpr uint32_t kMaxTextureRules = 128;
constexpr uint32_t kMaxArmedOverrides = 16;
constexpr uintptr_t kGpuBufferResourceOffset = 0x18;
constexpr uintptr_t kCtxBoundIb = 0x30;
constexpr uintptr_t kCtxVertexBuffer = 0x260;
constexpr uintptr_t kCtxVbStride = 0x360;
constexpr uintptr_t kCtxVbOffset = 0x3E0;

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
  std::atomic<uintptr_t> fromVb{0};
  std::atomic<uintptr_t> fromIb{0};
  // The engine can hand the same mesh through more than one view object (double buffering);
  // every source view observed on a matching draw is remembered so every bind is redirected.
  uintptr_t sourceVbs[8] = {};
  int sourceVbCount = 0;
  uintptr_t sourceIbs[8] = {};
  int sourceIbCount = 0;
  std::atomic<uintptr_t> vb{0};
  std::atomic<uintptr_t> ib{0};
  std::atomic<uint64_t> vbBytes{0};
  std::atomic<uint64_t> ibBytes{0};
  std::atomic<uint32_t> indexCount{0};
  std::atomic<bool> index32{false};
  uint64_t stamp = 0;
  uint64_t loadedStamp = 0;
  bool buildFailed = false;
  MeshView vbView;
  MeshView ibView;
  // The reference view used to construct ours is pinned after the first build: the engine
  // may alternate its own view object per frame, and rebuilding on every switch overwrote
  // a view that the GPU could still be reading (visible as frame-to-frame flicker).
  uintptr_t vbViewRef = 0;
  uintptr_t ibViewRef = 0;
  std::vector<HideSpec> hides;
  std::vector<std::shared_ptr<TextureRule>> textures;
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
uint64_t g_lastDiagLog = 0;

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

  if (g_uploadQueue == nullptr) {
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&g_uploadQueue));
    if (FAILED(hr) || g_uploadQueue == nullptr) {
      error = "CreateCommandQueue failed";
      return false;
    }
  }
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
  hr = list->Close();
  if (FAILED(hr)) {
    error = "command list Close failed";
    return false;
  }
  ID3D12CommandList* lists[] = {list.value};
  g_uploadQueue->ExecuteCommandLists(1, lists);
  ComPtr<ID3D12Fence> fence;
  hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.value));
  if (FAILED(hr)) {
    error = "CreateFence failed";
    return false;
  }
  HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (event == nullptr) {
    error = "CreateEvent failed";
    return false;
  }
  hr = g_uploadQueue->Signal(fence.value, 1);
  if (FAILED(hr)) {
    CloseHandle(event);
    error = "queue Signal failed";
    return false;
  }
  if (fence->GetCompletedValue() < 1) {
    hr = fence->SetEventOnCompletion(1, event);
    if (FAILED(hr)) {
      CloseHandle(event);
      error = "SetEventOnCompletion failed";
      return false;
    }
    const DWORD wait = WaitForSingleObject(event, 30000);
    if (wait != WAIT_OBJECT_0) {
      CloseHandle(event);
      error = "GPU upload wait timed out";
      return false;
    }
  }
  CloseHandle(event);

  *resource = reinterpret_cast<uintptr_t>(target.Detach());
  out->width = dds.width;
  out->height = dds.height;
  out->mips = dds.mips;
  out->arraySize = dds.arraySize;
  out->format = dds.format;
  out->cube = dds.cube;
  return true;
}

// --- parsing ---------------------------------------------------------------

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

// --- scanning / building ----------------------------------------------------

bool IsModsRoot(const std::filesystem::path& root) {
  std::error_code error;
  return std::filesystem::exists(root, error) && std::filesystem::is_directory(root, error);
}

std::mutex g_copiedMutex;
std::unordered_set<uintptr_t> g_copiedTextures;

void ScanMods() {
  {
    std::lock_guard lock(g_copiedMutex);
    g_copiedTextures.clear();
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
      if (row.count != slot->count || row.stride != slot->stride || row.start != slot->start) continue;
      uint64_t vbHash = 0;
      uint64_t ibHash = 0;
      std::string error;
      if (!ReadGeometrySignatures(row.vb[0], row.ib, row.count, row.stride, row.start,
                                  slot->firstVertex, slot->vertexCount, vbHash, ibHash, error)) {
        continue;
      }
      if (vbHash != slot->vbHash || ibHash != slot->ibHash) continue;
      slot->fromVb.store(row.vb[0], std::memory_order_release);
      slot->fromIb.store(row.ib, std::memory_order_release);
      slot->verified.store(true, std::memory_order_release);
      _MESSAGE("%s: mod verified: %s | count=%u stride=%u start=%u vb=0x%llX ib=0x%llX",
               kPluginName, slot->key.c_str(), slot->count, slot->stride, slot->start,
               static_cast<unsigned long long>(row.vb[0]),
               static_cast<unsigned long long>(row.ib));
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
      if (!UploadDds(texture->path, &resource, &loaded, error)) {
        texture->failedStamp.store(texture->stamp, std::memory_order_release);
        _MESSAGE("%s: texture upload failed %s: %s", kPluginName,
                 texture->path.filename().string().c_str(), error.c_str());
        continue;
      }
      texture->loaded = loaded;
      texture->resource.store(resource, std::memory_order_release);
      texture->ready.store(true, std::memory_order_release);
      _MESSAGE("%s: texture ready %s | ps=t%u space=%u %ux%u fmt %u mips %u array %u", kPluginName,
               texture->path.filename().string().c_str(), texture->shaderRegister,
               texture->registerSpace, loaded.width, loaded.height, loaded.format, loaded.mips,
               loaded.arraySize);
    }
  }
}

// --- runtime ----------------------------------------------------------------

bool MatchesDraw(const ModSlot& slot, const DrawSample& sample, uint32_t count, uint32_t start) {
  if (!sample.ok) return false;
  if (slot.count != count || start != slot.start) return false;
  if (sample.stride != slot.stride) return false;
  return true;
}

bool HasSource(const uintptr_t* list, int count, uintptr_t value) {
  for (int i = 0; i < count; ++i) {
    if (list[i] == value) return true;
  }
  return false;
}

void RememberSource(uintptr_t* list, int& count, uintptr_t value) {
  if (value == 0 || count >= 8 || HasSource(list, count, value)) return;
  list[count++] = value;
}

}  // namespace

void InitializeModLoader() {
  if (g_initialized) return;
  g_initialized = true;
  ScanMods();
}

void PollMods(bool force) {
  if (force || !g_initialized) {
    g_initialized = true;
    ScanMods();
  }
  VerifyPending();
  BuildPending();
  const uint64_t now = GetTickCount64();
  if (now - g_lastDiagLog >= 5000) {
    g_lastDiagLog = now;
    _MESSAGE("%s: mod diag: vbSwap=%llu ibSwap=%llu drawApplied=%llu drawMissed=%llu", kPluginName,
             static_cast<unsigned long long>(g_diagVbSwaps.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_diagIbSwaps.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_diagDrawApplied.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_diagDrawMissed.load(std::memory_order_relaxed)));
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
    _MESSAGE("%s: mod %s | count=%u stride=%u start=%u verified=%d ready=%d textures=%zu",
             kPluginName, slot->key.c_str(), slot->count, slot->stride, slot->start,
             slot->verified.load() ? 1 : 0, slot->ready.load() ? 1 : 0, slot->textures.size());
  }
}

bool ApplyModVertexBinding(uint32_t* payload) {
  if (!g_config.applyGeometry) return false;
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3C) return false;
  uint64_t bound = 0;
  std::memcpy(&bound, payload + 2, sizeof(bound));
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled || !slot->ready.load(std::memory_order_acquire) ||
        !slot->verified.load(std::memory_order_acquire)) {
      continue;
    }
    const uintptr_t fromVb = slot->fromVb.load(std::memory_order_acquire);
    if (bound == 0) continue;
    if (bound != fromVb && !HasSource(slot->sourceVbs, slot->sourceVbCount,
                                       static_cast<uintptr_t>(bound))) {
      continue;
    }
    uintptr_t replacement = slot->vb.load(std::memory_order_acquire);
    if (replacement == 0) continue;
    g_ownVbBytes.store(slot->vbBytes.load(std::memory_order_acquire), std::memory_order_release);
    if (slot->vbViewRef == 0) slot->vbViewRef = bound;
    const uintptr_t view = EnsureMeshView(slot->vbView, replacement, slot->vbViewRef);
    if (view == 0) return false;
    const uint64_t value = view;
    std::memcpy(payload + 2, &value, sizeof(value));
    payload[1] = 0;
    g_diagVbSwaps.fetch_add(1, std::memory_order_relaxed);
    if (!slot->appliedLogged.exchange(true, std::memory_order_acq_rel)) {
      _MESSAGE("%s: mod applied: %s | vb=0x%llX view=0x%llX", kPluginName, slot->key.c_str(),
               static_cast<unsigned long long>(replacement),
               static_cast<unsigned long long>(view));
    }
    return true;
  }
  return false;
}

bool ApplyModIndexBinding(uint32_t* payload) {
  if (!g_config.applyGeometry) return false;
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3D) return false;
  uint64_t bound = 0;
  std::memcpy(&bound, payload + 1, sizeof(bound));
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled || !slot->ready.load(std::memory_order_acquire) ||
        !slot->verified.load(std::memory_order_acquire)) {
      continue;
    }
    if (bound == 0) continue;
    if (bound != slot->fromIb.load(std::memory_order_acquire) &&
        !HasSource(slot->sourceIbs, slot->sourceIbCount, static_cast<uintptr_t>(bound))) {
      continue;
    }
    const uintptr_t replacement = slot->ib.load(std::memory_order_acquire);
    if (replacement == 0) continue;
    g_ownIbBytes.store(slot->ibBytes.load(std::memory_order_acquire), std::memory_order_release);
    g_ownIbFormat.store(slot->index32.load(std::memory_order_acquire) ? 42u : 57u,
                        std::memory_order_release);
    if (slot->ibViewRef == 0) slot->ibViewRef = bound;
    const uintptr_t view = EnsureMeshIbView(slot->ibView, replacement, slot->ibViewRef);
    if (view == 0) return false;
    const uint64_t value = view;
    std::memcpy(payload + 1, &value, sizeof(value));
    g_diagIbSwaps.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  return false;
}

bool ApplyModDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload) {
  if (!g_config.applyGeometry) return false;
  if (payload == nullptr) return false;
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    if (!MatchesDraw(*slot, sample, count, start)) continue;
    if (!slot->ready.load(std::memory_order_acquire) ||
        !slot->verified.load(std::memory_order_acquire)) {
      continue;
    }
    const uintptr_t ownVb = slot->vb.load(std::memory_order_acquire);
    const uintptr_t ownVbView = slot->vbView.view.load(std::memory_order_acquire);
    const uintptr_t ownIb = slot->ib.load(std::memory_order_acquire);
    const uintptr_t ownIbView = slot->ibView.view.load(std::memory_order_acquire);
    RememberSource(slot->sourceVbs, slot->sourceVbCount, sample.vb0);
    RememberSource(slot->sourceIbs, slot->sourceIbCount, sample.ib);
    const bool vbBound = sample.vb0 == ownVb || (ownVbView != 0 && sample.vb0 == ownVbView);
    const bool ibBound = sample.ib == ownIb || (ownIbView != 0 && sample.ib == ownIbView);
    if (!vbBound || !ibBound) {
      g_diagDrawMissed.fetch_add(1, std::memory_order_relaxed);
      static std::atomic<uint64_t> mismatchLog{0};
      if (mismatchLog.fetch_add(1, std::memory_order_relaxed) < 12) {
        _MESSAGE("%s: mod draw mismatch: sample vb=0x%llX ib=0x%llX own vb=0x%llX view=0x%llX ib=0x%llX view=0x%llX",
                 kPluginName, static_cast<unsigned long long>(sample.vb0),
                 static_cast<unsigned long long>(sample.ib),
                 static_cast<unsigned long long>(ownVb),
                 static_cast<unsigned long long>(ownVbView),
                 static_cast<unsigned long long>(ownIb),
                 static_cast<unsigned long long>(ownIbView));
      }
      continue;
    }
    payload[3] = 0;
    payload[4] = slot->indexCount.load(std::memory_order_acquire);
    g_diagDrawApplied.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  return false;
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
        if (hide.verified) {
          if (hide.verifiedVb != sample.vb0 || hide.verifiedIb != sample.ib) continue;
        } else {
          uint64_t vbHash = 0;
          uint64_t ibHash = 0;
          std::string error;
          if (!ReadGeometrySignatures(sample.vb0, sample.ib, count, sample.stride, start,
                                      hide.firstVertex, hide.vertexCount, vbHash, ibHash, error)) {
            continue;
          }
          if (vbHash != hide.vbHash || ibHash != hide.ibHash) continue;
          hide.verified = true;
          hide.verifiedVb = sample.vb0;
          hide.verifiedIb = sample.ib;
        }
      }
      payload[3] = 0;
      payload[4] = 0;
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

void ArmTextureOverrides(const DrawSample& sample, uint32_t count, uint32_t start) {  g_armedCount = 0;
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
      arm.psHash = texture->psHash != 0 ? texture->psHash : slot->psHash;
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

bool CopyReplacementIntoOriginal(ID3D12Resource* destination, ID3D12Resource* source,
                                 const D3D12_RESOURCE_DESC& desc, std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || destination == nullptr || source == nullptr) {
    error = "device or resource missing";
    return false;
  }
  if (g_uploadQueue == nullptr) {
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&g_uploadQueue)))) {
      error = "CreateCommandQueue failed";
      return false;
    }
  }
  ComPtr<ID3D12CommandAllocator> allocator;
  if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&allocator.value)))) {
    error = "CreateCommandAllocator failed";
    return false;
  }
  ComPtr<ID3D12GraphicsCommandList> list;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.value,
                                       nullptr, IID_PPV_ARGS(&list.value)))) {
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
  if (FAILED(g_uploadQueue->Signal(fence.value, 1))) {
    CloseHandle(event);
    error = "queue Signal failed";
    return false;
  }
  if (fence.value->GetCompletedValue() < 1) {
    if (FAILED(fence.value->SetEventOnCompletion(1, event))) {
      CloseHandle(event);
      error = "SetEventOnCompletion failed";
      return false;
    }
    if (WaitForSingleObject(event, 30000) != WAIT_OBJECT_0) {
      CloseHandle(event);
      error = "GPU copy wait timed out";
      return false;
    }
  }
  CloseHandle(event);
  return true;
}

bool ApplyTextureOverride(const TextureOverrideArm& arm, uintptr_t descriptor, std::string& error) {
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr || arm.resource == 0 || descriptor == 0) {
    error = "device or resource missing";
    return false;
  }
  const uintptr_t currentSrv = FindShaderResourceViewResource(descriptor);
  if (currentSrv == arm.resource) return true;  // already points at our replacement
  if (arm.shaderRegister == 3) {
    static std::atomic<uint64_t> t3Log{0};
    if (t3Log.fetch_add(1, std::memory_order_relaxed) < 24) {
      _MESSAGE("%s: t3 descriptor=0x%llX current=0x%llX ours=0x%llX", kPluginName,
               static_cast<unsigned long long>(descriptor),
               static_cast<unsigned long long>(currentSrv),
               static_cast<unsigned long long>(arm.resource));
    }
  }
  D3D12_RESOURCE_DESC originalDesc{};
  bool haveOriginal = false;
  if (arm.hasOriginal) {
    const uintptr_t bound = FindShaderResourceViewResource(descriptor);
    if (bound == 0) {
      error = "original texture is not tracked";
      return false;
    }
    originalDesc = reinterpret_cast<ID3D12Resource*>(bound)->GetDesc();
    haveOriginal = true;
    if (arm.shaderRegister != 0) {
    if (originalDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
      error = "original is not a 2D texture";
      return false;
    }
    if (arm.originalWidth != 0 && originalDesc.Width != arm.originalWidth) {
      error = "original width mismatch";
      return false;
    }
    if (arm.originalHeight != 0 && originalDesc.Height != arm.originalHeight) {
      error = "original height mismatch";
      return false;
    }
    if (arm.originalMips != 0 && originalDesc.MipLevels != arm.originalMips) {
      error = "original mip count mismatch";
      return false;
    }
    if (arm.originalArraySize != 0 && originalDesc.DepthOrArraySize != arm.originalArraySize) {
      error = "original array size mismatch";
      return false;
    }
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
  if (haveOriginal && originalDesc.Format == arm.replaceFormat &&
      originalDesc.Width == arm.replaceWidth && originalDesc.Height == arm.replaceHeight &&
      originalDesc.MipLevels == arm.replaceMips &&
      originalDesc.DepthOrArraySize == arm.replaceArraySize) {    const uintptr_t boundResource = FindShaderResourceViewResource(descriptor);
    bool alreadyCopied = false;
    {
      std::lock_guard lock(g_copiedMutex);
      alreadyCopied = g_copiedTextures.count(boundResource) != 0;
    }
    if (alreadyCopied) return true;
    std::string copyError;
    if (CopyReplacementIntoOriginal(reinterpret_cast<ID3D12Resource*>(boundResource),
                                    reinterpret_cast<ID3D12Resource*>(arm.resource),
                                    originalDesc, copyError)) {
      {
        std::lock_guard lock(g_copiedMutex);
        g_copiedTextures.insert(boundResource);
      }
      _MESSAGE("%s: texture copied into original resource ps=t%u resource=0x%llX", kPluginName,
               arm.shaderRegister, static_cast<unsigned long long>(boundResource));
      return true;
    }
    error = "in-place copy failed: " + copyError;
    static std::atomic<uint64_t> copyFailLog{0};
    if (copyFailLog.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: in-place copy failed ps=t%u: %s", kPluginName, arm.shaderRegister,
               copyError.c_str());
    }
  }
  DXGI_FORMAT srvFormat = static_cast<DXGI_FORMAT>(arm.replaceFormat);
  if (IsTypelessFormat(arm.replaceFormat)) {
    // A DDS DX10 header may carry the typeless variant (t16 does); a typeless SRV is invalid
    // and would remove the device, so use the concrete variant of the replacement's own family.
    const uint32_t concrete = ConcreteFormat(arm.replaceFormat);
    if (concrete == 0) {
      error = "replacement format is typeless";
      return false;
    }
    srvFormat = static_cast<DXGI_FORMAT>(concrete);
  }
  D3D12_SHADER_RESOURCE_VIEW_DESC view{};
  view.Format = srvFormat;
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
  device->CreateShaderResourceView(reinterpret_cast<ID3D12Resource*>(arm.resource), &view,
                                   D3D12_CPU_DESCRIPTOR_HANDLE{descriptor});
  return true;
}
