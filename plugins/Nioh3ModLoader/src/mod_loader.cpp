#include "mod_loader.h"

#include <d3d12.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "d3d12_texture.h"
#include "geometry_probe.h"
#include "frame_stats.h"
#include "own_mesh.h"
#include "plugin.h"
#include "texture_content.h"

constexpr uint32_t kMaxTextureRules = 128;
constexpr uint32_t kMaxArmedOverrides = 16;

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
  std::filesystem::path path;
  uint64_t stamp = 0;
  LoadedTexture loaded;
};

struct HideSpec {
  uint64_t geometryKey;
  std::atomic<uint64_t> generation{};
};

struct ModSlot {
  std::string key;
  std::filesystem::path vbPath, ibPath;
  uint64_t geometryKey = 0, psHash = 0;
  uint32_t stride = 0, indexCount = 0;
  bool index32 = false, buildFailed = false;
  std::atomic<bool> configured{}, ready{};
  std::atomic<uint64_t> generation{}, appliedGeneration{};
  std::atomic<uint64_t> armed{}, applied{}, noDraw{}, rejected{}, invalidView{};
  std::atomic<uint64_t> switched{};
  D3D12_VERTEX_BUFFER_VIEW directVb{};
  D3D12_INDEX_BUFFER_VIEW directIb{};
  std::deque<HideSpec> hides;
  std::vector<std::shared_ptr<TextureRule>> textures;
};

std::mutex g_mutex;
std::deque<std::unique_ptr<ModSlot>> g_storage;
struct ModSnapshot : std::vector<ModSlot*> {
  std::unordered_map<uint64_t, ModSlot*> keyed;
  std::unordered_map<uint64_t, std::pair<ModSlot*, HideSpec*>> keyedHides;
};
struct Route { ModSlot* slot; geometry_probe::Record record; HideSpec* hide = nullptr; };
using Routes = std::unordered_map<geometry_probe::PacketBinding, Route, geometry_probe::Hash>;
std::atomic<std::shared_ptr<const Routes>> g_routes;
static std::atomic<bool> g_modsEnabled{true};

bool ModsEnabled() { return g_modsEnabled.load(std::memory_order_relaxed); }

void ToggleMods() {
  const bool enabled = !ModsEnabled();
  g_modsEnabled.store(enabled, std::memory_order_relaxed);
  _MESSAGE("%s: F2 mods %s", kPluginName, enabled ? "ON" : "OFF");
}
std::atomic<uint64_t> g_diagDrawApplied{}, g_guarded{};
std::atomic<size_t> g_ambiguous{};
std::atomic<uint64_t> g_directHides{};
std::atomic<size_t> g_activeHides{};
std::atomic<std::shared_ptr<const ModSnapshot>> g_snapshot{
    std::make_shared<const ModSnapshot>()};
bool g_initialized = false;

thread_local TextureOverrideArm g_armed[kMaxArmedOverrides];
thread_local uint32_t g_armedCount = 0;

std::atomic<uint64_t> g_diagSubmitCount{0};
std::atomic<uint64_t> g_diagSubmitWaitUs{0};
uint64_t NowMicros() {
  static const double scale = [] {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart != 0 ? 1e6 / static_cast<double>(frequency.QuadPart) : 0.0;
  }();
  LARGE_INTEGER counter{};
  QueryPerformanceCounter(&counter);
  return static_cast<uint64_t>(static_cast<double>(counter.QuadPart) * scale);
}
uint64_t g_lastDiagLog = 0;

ID3D12CommandQueue* g_uploadQueue = nullptr;

std::shared_ptr<const ModSnapshot> GetSnapshot() {
  return g_snapshot.load(std::memory_order_acquire);
}

// Serialized by the model registry. Rebuild only when a configured binding changes.
void RefreshRoutes(const geometry_probe::Index& index) {
  const auto mods = GetSnapshot();
  size_t ambiguous = 0;
  bool dirty = !g_routes.load();
  for (auto [key, slot] : mods->keyed) {
    const auto* r = index.Unique(key);
    if (!r && index.Present(key)) ++ambiguous;
    const auto generation = r ? r->generation : 0;
    if (slot->generation.load() != generation) {
      slot->generation.store(generation);
      dirty = true;
    }
  }
  size_t activeHides = 0;
  for (const auto& [key, target] : mods->keyedHides) {
    const auto* r = index.Unique(key);
    if (!r && index.Present(key)) ++ambiguous;
    if (r) ++activeHides;
    const auto generation = r ? r->generation : 0;
    if (target.second->generation.exchange(generation) != generation) dirty = true;
  }
  g_activeHides.store(activeHides);
  g_ambiguous.store(ambiguous);
  if (!dirty) return;
  auto routes = std::make_shared<Routes>();
  for (auto [key, slot] : mods->keyed) {
    if (const auto* r = index.Unique(key)) routes->emplace(r->Binding(), Route{slot, *r});
  }
  for (const auto& [key, target] : mods->keyedHides) {
    if (const auto* r = index.Unique(key)) routes->emplace(r->Binding(), Route{target.first, *r, target.second});
  }
  g_routes.store(routes);
}

void Publish() {
  auto next = std::make_shared<ModSnapshot>();
  for (auto& slot : g_storage) {
    if (!slot->configured.load()) continue;
    next->push_back(slot.get());
    for (auto& hide : slot->hides) {
      if (!next->keyedHides.try_emplace(hide.geometryKey, slot.get(), &hide).second) {
        next->keyedHides[hide.geometryKey] = {};
        _MESSAGE("%s: duplicate HideGeometryKey=%016llX disabled", kPluginName, hide.geometryKey);
      }
    }
    if (!next->keyed.emplace(slot->geometryKey, slot.get()).second) {
      next->keyed[slot->geometryKey] = nullptr;
      _MESSAGE("%s: duplicate GeometryKey=%016llX disabled", kPluginName, slot->geometryKey);
    }
  }
  std::erase_if(next->keyedHides, [&](const auto& entry) {
    return !entry.second.first || next->keyed.contains(entry.first);
  });
  std::erase_if(next->keyed, [](const auto& entry) { return !entry.second; });
  g_snapshot.store(next, std::memory_order_release);
  g_routes.store(nullptr);
  geometry_probe::Watch(RefreshRoutes);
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

// Serialize DDS uploads and reuse staging after the fence completes.
class UploadSession {
 public:
  explicit UploadSession(std::string& error);
  ~UploadSession();
  UploadSession(const UploadSession&) = delete;
  UploadSession& operator=(const UploadSession&) = delete;

  bool ok() const { return list_ != nullptr; }
  ID3D12GraphicsCommandList* list() const { return list_; }
  // Grow-only UPLOAD-heap buffer. Safe to reuse: the previous submission completed before the lock
  // was released, so nothing is still reading it.
  ID3D12Resource* Staging(uint64_t bytes, std::string& error);
  bool Submit(const char* what, std::string& error);

 private:
  std::unique_lock<std::mutex> lock_;
  ID3D12GraphicsCommandList* list_ = nullptr;
  bool submitted_ = false;
};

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

namespace {

struct UploadExecutor {
  ID3D12CommandAllocator* allocator = nullptr;
  ID3D12GraphicsCommandList* list = nullptr;
  ID3D12Fence* fence = nullptr;
  HANDLE event = nullptr;
  uint64_t fenceValue = 0;
  ID3D12Resource* staging = nullptr;
  uint64_t stagingCapacity = 0;
  std::mutex mutex;
};

UploadExecutor g_uploadExecutor;

}  // namespace

// Caller must hold g_uploadExecutor.mutex.
static bool PrepareUploadList(ID3D12Device* device, ID3D12GraphicsCommandList** list,
                              std::string& error) {
  UploadExecutor& executor = g_uploadExecutor;
  if (list == nullptr) {
    error = "no command list out parameter";
    return false;
  }
  if (executor.allocator == nullptr) {
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              IID_PPV_ARGS(&executor.allocator)))) {
      error = "CreateCommandAllocator failed";
      return false;
    }
  }
  if (executor.list == nullptr) {
    if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, executor.allocator,
                                         nullptr, IID_PPV_ARGS(&executor.list)))) {
      error = "CreateCommandList failed";
      return false;
    }
    if (FAILED(executor.list->Close())) {
      error = "command list initial Close failed";
      return false;
    }
  }
  if (FAILED(executor.allocator->Reset()) || FAILED(executor.list->Reset(executor.allocator, nullptr))) {
    error = "command allocator/list Reset failed";
    return false;
  }
  *list = executor.list;
  return true;
}

// Caller must hold g_uploadExecutor.mutex. The buffer is only reused after the previous submission
// completed, which SubmitAndWait guarantees, so a pending copy never reads recycled bytes.
static ID3D12Resource* AcquireUploadStaging(ID3D12Device* device, uint64_t bytes,
                                            std::string& error) {
  UploadExecutor& executor = g_uploadExecutor;
  if (executor.staging != nullptr && executor.stagingCapacity >= bytes) return executor.staging;
  if (executor.staging != nullptr) {
    executor.staging->Release();
    executor.staging = nullptr;
    executor.stagingCapacity = 0;
  }
  ComPtr<ID3D12Resource> buffer;
  if (FAILED(CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes,
                          D3D12_RESOURCE_STATE_GENERIC_READ, buffer)) ||
      buffer.value == nullptr) {
    error = "CreateCommittedResource(upload) failed";
    return nullptr;
  }
  executor.staging = buffer.Detach();
  executor.stagingCapacity = bytes;
  return executor.staging;
}

// Serialises one upload/copy submission on the plugin's own queue and waits for it, so the caller
// can release the source buffer (and the executor can recycle it) right afterwards.
bool SubmitAndWait(ID3D12Device* device, ID3D12GraphicsCommandList* list, const char* what,
                   std::string& error) {
  UploadExecutor& executor = g_uploadExecutor;
  if (FAILED(list->Close())) {
    error = std::string(what) + ": command list Close failed";
    return false;
  }
  ID3D12CommandList* lists[] = {list};
  g_uploadQueue->ExecuteCommandLists(1, lists);
  if (executor.fence == nullptr) {
    if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&executor.fence)))) {
      error = std::string(what) + ": CreateFence failed";
      return false;
    }
  }
  if (executor.event == nullptr) {
    executor.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (executor.event == nullptr) {
      error = std::string(what) + ": CreateEvent failed";
      return false;
    }
  }
  const uint64_t value = ++executor.fenceValue;
  bool completed = false;
  const uint64_t waitStart = NowMicros();
  if (SUCCEEDED(g_uploadQueue->Signal(executor.fence, value))) {
    if (executor.fence->GetCompletedValue() >= value) {
      completed = true;
    } else if (SUCCEEDED(executor.fence->SetEventOnCompletion(value, executor.event))) {
      completed = WaitForSingleObject(executor.event, 30000) == WAIT_OBJECT_0;
    }
  }
  const uint64_t waited = NowMicros() - waitStart;
  g_diagSubmitCount.fetch_add(1, std::memory_order_relaxed);
  g_diagSubmitWaitUs.fetch_add(waited, std::memory_order_relaxed);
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

UploadSession::UploadSession(std::string& error) : lock_(g_uploadExecutor.mutex) {
  // Exclude plugin DDS transfers from the engine upload history used by F12.
  SetTextureCopySuppressed(true);
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (device == nullptr) {
    error = "D3D12 device is not ready";
    return;
  }
  if (!EnsureUploadQueue(device, error)) return;
  if (!PrepareUploadList(device, &list_, error)) list_ = nullptr;
}

UploadSession::~UploadSession() {
  // A list left open would keep the shared allocator from being reset for the next session.
  if (list_ != nullptr && !submitted_) list_->Close();
  SetTextureCopySuppressed(false);
}

ID3D12Resource* UploadSession::Staging(uint64_t bytes, std::string& error) {
  if (list_ == nullptr) {
    error = "upload session is not ready";
    return nullptr;
  }
  return AcquireUploadStaging(reinterpret_cast<ID3D12Device*>(D3D12Device()), bytes, error);
}

bool UploadSession::Submit(const char* what, std::string& error) {
  if (list_ == nullptr) {
    error = "upload session is not ready";
    return false;
  }
  submitted_ = true;
  if (!SubmitAndWait(reinterpret_cast<ID3D12Device*>(D3D12Device()), list_, what, error)) {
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

  UploadSession session(error);
  if (!session.ok()) return false;
  ID3D12Resource* upload = session.Staging(uploadBytes, error);
  if (upload == nullptr) return false;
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

  auto* list = session.list();
  Transition(list, target.value, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
  for (const Copy& copy : copies) {
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = target.value;
    destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    destination.SubresourceIndex = copy.subresource;
    D3D12_TEXTURE_COPY_LOCATION source{};
    source.pResource = upload;
    source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    source.PlacedFootprint = copy.layout;
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
  }
  Transition(list, target.value, D3D12_RESOURCE_STATE_COPY_DEST,
             D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
  if (!session.Submit("DDS upload", error)) return false;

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
    if (geometry_probe::IsStrideField(key)) {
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
  const auto vb = ReadIni(ini, "Mod", "vb");
  if (vb.empty() || ReadIni(ini, "Mod", "Enabled") == "0") return false;
  auto slot = std::make_unique<ModSlot>();
  slot->key = ini.string();
  slot->geometryKey = geometry_probe::ParseKey(ReadIni(ini, "Mod", "GeometryKey"));
  if (!slot->geometryKey) {
    _MESSAGE("%s: missing or invalid GeometryKey, skipping %s", kPluginName, slot->key.c_str());
    return false;
  }
  const auto ib = ReadIni(ini, "Mod", "ib");
  const auto fmt = ReadIni(ini, "Mod", "fmt");
  if (ib.empty() || fmt.empty() || !ParseFmt(Resolve(ini.parent_path(), fmt), slot->stride, slot->index32)) {
    _MESSAGE("%s: missing IB or invalid FMT: %s", kPluginName, slot->key.c_str());
    return false;
  }
  slot->vbPath = Resolve(ini.parent_path(), vb);
  slot->ibPath = Resolve(ini.parent_path(), ib);
  slot->psHash = ParseNumber64(ReadIni(ini, "Mod", "ps_hash"));
  for (uint32_t i = 1; i <= 8; ++i) {
    const std::string name = i == 1 ? "HideGeometryKey" : "HideGeometryKey" + std::to_string(i);
    const auto text = ReadIni(ini, "Mod", name.c_str());
    if (text.empty()) continue;
    const auto key = geometry_probe::ParseKey(text);
    if (!key || key == slot->geometryKey) {
      _MESSAGE("%s: invalid %s: %s", kPluginName, name.c_str(), slot->key.c_str());
      continue;
    }
    slot->hides.emplace_back().geometryKey = key;
  }
  for (uint32_t i = 0; i < kMaxTextureRules; ++i) {
    const std::string section = "Texture" + std::to_string(i);
    const std::string filename = ReadIni(ini, section.c_str(), "filename");
    if (filename.empty()) break;
    auto texture = std::make_shared<TextureRule>();
    texture->path = Resolve(ini.parent_path(), filename);
    uint32_t space = 0;
    texture->shaderRegister = ParseRegister(ReadIni(ini, section.c_str(), "ps"), space);
    const auto explicitSpace = ReadIni(ini, section.c_str(), "space");
    texture->registerSpace = explicitSpace.empty() ? space : static_cast<uint32_t>(ParseNumber64(explicitSpace));
    texture->psHash = ParseNumber64(ReadIni(ini, section.c_str(), "ps_hash"));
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

// --- texture state ---------------------------------------------------------

// Uploaded replacements keyed by file path, so a rescan (reload detection) reuses the resource
// instead of leaking one upload per reload.
struct UploadedTexture {
  uint64_t stamp = 0;
  uintptr_t resource = 0;
  LoadedTexture loaded{};
};
std::unordered_map<std::string, UploadedTexture> g_uploadedTextures;

void ScanMods() {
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

void BuildPending() {
  const auto snapshot = GetSnapshot();
  if (D3D12Device() == 0 || !MeshBufferUploadReady()) return;
  for (ModSlot* slot : *snapshot) {
    if (slot->ready.load(std::memory_order_acquire) || slot->buildFailed) continue;
    if (slot->vbPath.empty() || slot->ibPath.empty()) continue;
    std::vector<uint8_t> vb;
    std::vector<uint8_t> ib;
    if (!ReadWholeFile(slot->vbPath, vb) || !ReadWholeFile(slot->ibPath, ib)) {
      slot->buildFailed = true;
      _MESSAGE("%s: mod buffers missing: %s", kPluginName, slot->key.c_str());
      continue;
    }
    const uint32_t stride = slot->stride;
    const bool index32 = slot->index32;
    const uint32_t indexBytes = index32 ? 4 : 2;
    if (!stride || vb.empty() || ib.empty() || vb.size() > UINT32_MAX || ib.size() > UINT32_MAX ||
        vb.size() % stride || ib.size() % indexBytes) {
      slot->buildFailed = true;
      _MESSAGE("%s: incompatible geometry buffers: %s", kPluginName, slot->key.c_str());
      continue;
    }
    void* vertexBuffer = UploadMeshBuffer(vb.data(), vb.size(), stride);
    void* indexBuffer = UploadMeshBuffer(ib.data(), ib.size(), indexBytes);
    if (vertexBuffer == nullptr || indexBuffer == nullptr) {
      slot->buildFailed = true;
      _MESSAGE("%s: mod buffer creation failed: %s", kPluginName, slot->key.c_str());
      continue;
    }
    auto address = [](void* buffer) -> uint64_t {
      const auto ptr = geometry_probe::Field(reinterpret_cast<uintptr_t>(buffer), kGpuBufferResourceOffset, 8);
      return ptr ? reinterpret_cast<ID3D12Resource*>(ptr)->GetGPUVirtualAddress() : 0;
    };
    slot->directVb = {address(vertexBuffer), static_cast<UINT>(vb.size()), stride};
    slot->directIb = {address(indexBuffer), static_cast<UINT>(ib.size()),
                      index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
    if (!slot->directVb.BufferLocation || !slot->directIb.BufferLocation) {
      slot->buildFailed = true;
      continue;
    }
    slot->indexCount = static_cast<uint32_t>(ib.size() / indexBytes);
    slot->ready.store(true, std::memory_order_release);
    _MESSAGE("%s: mod buffers ready: %s | stride=%u index32=%d indices=%u", kPluginName,
             slot->key.c_str(), stride, index32 ? 1 : 0, slot->indexCount);
  }

  if (!g_config.applyTextures || !g_config.textureTableRouting) return;
  for (ModSlot* slot : *snapshot) {
    for (const auto& texture : slot->textures) {
      if (texture->ready.load(std::memory_order_acquire)) continue;
      if (texture->stamp == 0 ||
          texture->failedStamp.load(std::memory_order_acquire) == texture->stamp) {
        continue;
      }
      uintptr_t resource = 0;
      LoadedTexture loaded;
      std::string error;
      // Worker-owned cache: unchanged DDS files survive F9.
      const std::string cacheKey = texture->path.string();
      const auto found = g_uploadedTextures.find(cacheKey);
      const bool reused = found != g_uploadedTextures.end() && found->second.stamp == texture->stamp;
      if (reused) {
        resource = found->second.resource;
        loaded = found->second.loaded;
      } else if (!UploadDds(texture->path, &resource, &loaded, error)) {
        texture->failedStamp.store(texture->stamp, std::memory_order_release);
        _MESSAGE("%s: texture upload failed %s: %s", kPluginName,
                 texture->path.filename().string().c_str(), error.c_str());
        continue;
      }
      texture->loaded = loaded;
      texture->resource.store(resource, std::memory_order_release);
      texture->ready.store(true, std::memory_order_release);
      if (reused) continue;
      g_uploadedTextures[cacheKey] = UploadedTexture{texture->stamp, resource, loaded};
      _MESSAGE("%s: texture ready %s | ps=t%u space=%u %ux%u fmt %u mips %u array %u", kPluginName,
               texture->path.filename().string().c_str(), texture->shaderRegister,
               texture->registerSpace, loaded.width, loaded.height, loaded.format, loaded.mips,
               loaded.arraySize);
    }
  }
}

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
  BuildPending();
  const uint64_t now = GetTickCount64();
  if (now - g_lastDiagLog < 5000) return;
  g_lastDiagLog = now;
  if (g_config.textureTableRouting) LogTableRouting();
  geometry_probe::Log();
  const auto routes = g_routes.load();
  const auto mods = GetSnapshot();
  const size_t active = routes ? std::count_if(routes->begin(), routes->end(),
      [](const auto& entry) { return !entry.second.hide; }) : 0;
  _MESSAGE("%s: geometry v4 active=%zu configured=%zu ambiguous=%zu directApplied=%llu guarded=%llu hideActive=%zu/%zu directHide=%llu gpuSubmit=%llu gpuWaitUs=%llu",
           kPluginName, active, mods->keyed.size(), g_ambiguous.load(), g_diagDrawApplied.load(), g_guarded.load(),
           g_activeHides.load(), mods->keyedHides.size(), g_directHides.load(), g_diagSubmitCount.load(),
           g_diagSubmitWaitUs.load());
  if (g_config.applyGeometry) {
    for (const auto& [key, slot] : mods->keyed) {
      if (!slot->generation.load() && !slot->armed.load()) continue;
      _MESSAGE("%s: key draw key=%016llX gen=%llu armed=%llu applied=%llu noDraw=%llu rejected=%llu invalidView=%llu switched=%llu",
               kPluginName, key, slot->generation.load(), slot->armed.load(), slot->applied.load(),
               slot->noDraw.load(), slot->rejected.load(), slot->invalidView.load(), slot->switched.load());
    }
  }
}

void LogMods() {
  const auto snapshot = GetSnapshot();
  for (const auto* slot : *snapshot) {
    _MESSAGE("%s: mod %s GeometryKey=%016llX generation=%llu ready=%d hides=%zu textures=%zu",
             kPluginName, slot->key.c_str(), slot->geometryKey, slot->generation.load(),
             slot->ready.load(), slot->hides.size(), slot->textures.size());
  }
}

struct KeyDraw {
  ModSlot* slot = nullptr;
  uint64_t generation;
  void* list;
  uint32_t count, start;
  D3D12_VERTEX_BUFFER_VIEW vb;
  D3D12_INDEX_BUFFER_VIEW ib;
  bool sawDraw = false;
  uintptr_t context{};
  geometry_probe::Pair pair{};
};
thread_local KeyDraw g_keyDraw{};
thread_local HideSpec* g_keyHide = nullptr;
thread_local ModSlot* g_hideOwner = nullptr;
thread_local uint64_t g_hideGeneration = 0;

void DisarmGeometryKey() {
  if (g_keyDraw.slot && !g_keyDraw.sawDraw) ++g_keyDraw.slot->noDraw;
  g_keyDraw.slot = nullptr;
  g_keyHide = nullptr;
}

void ArmGeometryKey(const DrawSample& sample, uint32_t count, uint32_t start, void* ctx) {
  DisarmGeometryKey();
  // Sample once per draw so geometry, hide rules and textures switch together.
  if (!ModsEnabled()) return;
  if (!sample.ok || !sample.vb0 || !sample.ib || !ctx) return;
  const auto routes = g_routes.load();
  if (!routes || routes->empty()) return;
  const auto it = routes->find({{sample.vb0, sample.ib}, start, count});
  if (it == routes->end()) return;
  const auto& [slot, r, hide] = it->second;
  if (!slot->configured.load() || !slot->ready.load()) return;
  if (!hide && slot->generation.load() != r.generation) return;
  using geometry_probe::Field;
  const auto context = reinterpret_cast<uintptr_t>(ctx);
  if (!r.Allows(count, start, sample.stride, static_cast<uint32_t>(Field(context, kCtxVbOffset, 4))) ||
      (!hide && slot->stride != sample.stride) || geometry_probe::Fingerprint::Capture(r.pair) != r.source) {
    ++g_guarded;
    return;
  }
  if (hide) {
    g_keyHide = hide;
    g_hideOwner = slot;
    g_hideGeneration = r.generation;
    return;
  }
  KeyDraw draw{slot, r.generation, reinterpret_cast<void*>(Field(context, kCtxCommandList, 8)), count, start};
  draw.context = context;
  draw.pair = r.pair;
  draw.vb = {Field(sample.vb0, 0x40, 8) + Field(sample.vb0, 0x50, 4),
             static_cast<UINT>(r.source.vbSize), sample.stride};
  std::memcpy(&draw.ib, reinterpret_cast<const void*>(sample.ib + 0x40), sizeof(draw.ib));
  if (!draw.list || !draw.vb.BufferLocation || !draw.ib.BufferLocation) {
    ++slot->invalidView;
    return;
  }
  ++slot->armed;
  g_keyDraw = draw;
}

// Bind only for this D3D12 call. Neither engine bind token nor context is modified.
bool BeginGeometryKeyDraw(void* list, uint32_t& count, uint32_t& start, int32_t baseVertex) {
  auto* slot = g_keyDraw.slot;
  if (!slot) return false;
  g_keyDraw.sawDraw = true;
  if (!g_config.applyGeometry) return false;
  // The engine can rotate command lists inside the same draw token.
  const bool switched = list != g_keyDraw.list;
  const auto ctx = g_keyDraw.context;
  using geometry_probe::Field;
  const bool validList = !switched || geometry_probe::MatchesListSwitch(
      reinterpret_cast<uintptr_t>(list), Field(ctx, kCtxCommandList, 8), g_keyDraw.pair,
      {Field(ctx, kCtxVertexBuffer, 8), Field(ctx, kCtxBoundIb, 8)}, g_keyDraw.vb.StrideInBytes,
      static_cast<uint32_t>(Field(ctx, kCtxVbStride, 4)), static_cast<uint32_t>(Field(ctx, kCtxVbOffset, 4)));
  if (!validList || baseVertex ||
      !slot->configured.load() || slot->generation.load() != g_keyDraw.generation ||
      count != g_keyDraw.count || start != g_keyDraw.start) {
    if (slot->rejected.fetch_add(1) < 5) {
      _MESSAGE("%s: key reject key=%016llX sameList=%d base=%d count=%u/%u start=%u/%u gen=%llu/%llu",
               kPluginName, slot->geometryKey, list == g_keyDraw.list, baseVertex, count, g_keyDraw.count,
               start, g_keyDraw.start, slot->generation.load(), g_keyDraw.generation);
    }
    return false;
  }
  auto* cmd = static_cast<ID3D12GraphicsCommandList*>(list);
  cmd->IASetVertexBuffers(0, 1, &slot->directVb);
  cmd->IASetIndexBuffer(&slot->directIb);
  count = slot->indexCount;
  start = 0;
  slot->appliedGeneration.store(g_keyDraw.generation);
  ++slot->applied;
  if (switched) ++slot->switched;
  ++g_diagDrawApplied;
  return true;
}

void EndGeometryKeyDraw(void* list) {
  auto* cmd = static_cast<ID3D12GraphicsCommandList*>(list);
  cmd->IASetVertexBuffers(0, 1, &g_keyDraw.vb);
  cmd->IASetIndexBuffer(&g_keyDraw.ib);
}

void SkipModDraws(uint32_t* payload) {
  if (!g_config.applyGeometry || !g_keyHide || !g_hideOwner->configured.load()) return;
  if (!geometry_probe::CanHide(g_hideOwner->generation.load(), g_hideOwner->appliedGeneration.load(),
                               g_keyHide->generation.load(), g_hideGeneration)) return;
  payload[3] = payload[4] = 0;
  ++g_directHides;
}

void ArmTextureOverrides() {
  g_armedCount = 0;
  if (!g_config.applyTextures || !g_config.textureTableRouting ||
      !BenchTextures(g_benchMode.load(std::memory_order_relaxed))) return;
  if (auto* slot = g_keyDraw.slot) {
    for (const auto& texture : slot->textures) {
      if (g_armedCount >= kMaxArmedOverrides) return;
      if (!texture->ready.load(std::memory_order_acquire)) continue;
      const uintptr_t resource = texture->resource.load(std::memory_order_acquire);
      if (resource == 0) continue;
      TextureOverrideArm& arm = g_armed[g_armedCount++];
      arm = TextureOverrideArm{};
      arm.packagePsHash = slot->psHash;
      arm.packageId = reinterpret_cast<uintptr_t>(slot);
      arm.psHash = texture->psHash != 0 ? texture->psHash : slot->psHash;
      arm.shaderRegister = texture->shaderRegister;
      arm.registerSpace = texture->registerSpace;
      arm.resource = resource;
      arm.replaceFormat = texture->loaded.format;
      arm.replaceMips = texture->loaded.mips;
      arm.replaceArraySize = texture->loaded.arraySize;
      arm.replaceCube = texture->loaded.cube;
    }
  }
}

void DisarmTextureOverrides() { g_armedCount = 0; }
bool HasArmedTextures() { return g_armedCount != 0; }

uint32_t ArmedTextureOverrides(TextureOverrideArm* arms, uint32_t capacity) {
  if (arms == nullptr || capacity == 0 || g_armedCount == 0) return 0;
  const uint32_t count = std::min(g_armedCount, capacity);
  std::memcpy(arms, g_armed, static_cast<size_t>(count) * sizeof(TextureOverrideArm));
  return count;
}
