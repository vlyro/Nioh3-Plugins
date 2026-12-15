#include "mod_loader.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "d3d12_texture.h"
#include "geometry_signature.h"
#include "geometry_probe.h"
#include "frame_stats.h"
#include "ktgl_views.h"
#include "own_mesh.h"
#include "plugin.h"
#include "source_set.h"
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

// Keyed hides use the current assembly generation. Only legacy hide rules need
// the range, accepted sources and asynchronous signature probes below.
struct HideSpec {
  uint64_t geometryKey = 0;
  std::atomic<uint64_t> generation{};
  uint32_t count = 0;
  uint32_t stride = 0;
  uint32_t start = 0;
  uint64_t vbHash = 0;
  uint64_t ibHash = 0;
  uint32_t firstVertex = 0;
  uint32_t vertexCount = 0;
  std::atomic<SourceSetPtr> sources{std::shared_ptr<const SourceSet>()};
  // Probe handoff: the replay thread publishes the pair it just saw, the worker validates it.
  // requestThrottle is replay-thread-only, probeSeen/validateNotBefore are worker-only, so no
  // field here is written by both threads.
  std::atomic<uint32_t> probeSeq{0};
  std::atomic<uintptr_t> probeVb{0};
  std::atomic<uintptr_t> probeIb{0};
  uint32_t probeSeen = 0;
  uint64_t requestThrottle = 0;
  uint64_t validateNotBefore = 0;

  bool Matches(uint32_t drawCount, uint32_t drawStride, uint32_t drawStart) const {
    return count == drawCount && stride == drawStride && start == drawStart;
  }

  bool Accepts(uintptr_t vb, uintptr_t ib) const {
    const auto accepted = sources.load(std::memory_order_acquire);
    return accepted != nullptr && accepted->Contains(vb, ib);
  }

  // Returns true when the pair was newly accepted (so the caller can log a first match or a
  // re-adoption after a resource change).
  bool AddAccepted(uintptr_t vb, uintptr_t ib) {
    auto previous = sources.load(std::memory_order_acquire);
    auto next = std::make_shared<SourceSet>();
    if (previous != nullptr) *next = *previous;
    const bool added = next->Add(SourceSet::Capture(vb, ib));
    if (!added) return false;
    sources.store(SourceSetPtr(next), std::memory_order_release);
    return true;
  }
};

struct GeometryAudit {
  uint64_t generation;
  uint8_t vb[0x60], ib[0x50];
  Microsoft::WRL::ComPtr<ID3D12Resource> vertex, index;
};

struct ModSlot {
  struct ProbeRejection {
    uintptr_t vb = 0;
    uintptr_t ib = 0;
    uint64_t nextTry = 0;
  };

  std::string key;
  std::filesystem::path vbPath;
  std::filesystem::path ibPath;
  std::filesystem::path fmtPath;
  bool enabled = true;
  uint64_t geometryKey = 0;
  std::atomic<uint64_t> generation{}, audited{}, appliedGeneration{};
  std::atomic<std::shared_ptr<GeometryAudit>> audit;
  D3D12_VERTEX_BUFFER_VIEW directVb{};
  D3D12_INDEX_BUFFER_VIEW directIb{};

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
  // Legacy packages retain accepted view pairs across resource reloads.
  std::atomic<SourceSetPtr> sources{std::shared_ptr<const SourceSet>()};
  std::atomic<uintptr_t> vb{0};
  std::atomic<uintptr_t> ib{0};
  std::atomic<uint64_t> vbBytes{0};
  std::atomic<uint64_t> ibBytes{0};
  std::atomic<uint32_t> indexCount{0};
  std::atomic<bool> index32{false};
  bool buildFailed = false;
  MeshView vbView;
  MeshView ibView;
  // deque, not vector: HideSpec holds atomics (no copy/move), and the set is only ever appended to
  // while the package is being parsed.
  std::deque<HideSpec> hides;
  std::vector<std::shared_ptr<TextureRule>> textures;

  // Probe handoff from the replay thread (which sees the live draw) to the worker (which can do a
  // GPU readback). The replay thread only ever publishes a request; the worker validates it.
  std::atomic<uint32_t> probeSeq{0};
  std::atomic<uintptr_t> probeVb{0};
  std::atomic<uintptr_t> probeIb{0};
  uint32_t probeSeen = 0;
  uint64_t probeNotBefore = 0;
  uint32_t probeLogs = 0;
  // VerifyPending rounds are throttled and budgeted: a package whose mesh is not in the scene
  // (a weapon mod while the weapon is sheathed, an outfit mod in a menu) would otherwise scan the
  // draw table and read geometry back every 50ms for as long as the game runs. Each round is a GPU
  // readback with a fence wait, so an unverifiable package used to cost frames continuously.
  uint64_t verifyNotBefore = 0;
  uint32_t verifyRounds = 0;
  std::atomic<uint64_t> lastAdoptTick{0};
  uint32_t rejectionNext = 0;
  ProbeRejection rejections[8];
  uint32_t mismatchLogs = 0;
  // Last time this slot actually replaced a draw. The unverified-pair hide only runs while this is
  // recent, so a pair the worker never accepts cannot keep the mesh invisible indefinitely.
  std::atomic<uint64_t> lastAppliedTick{0};
};

std::mutex g_mutex;
std::deque<std::unique_ptr<ModSlot>> g_storage;
struct ModSnapshot : std::vector<ModSlot*> {
  std::vector<ModSlot*> legacy, hides;
  std::unordered_map<uint64_t, ModSlot*> keyed;
  std::unordered_map<uint64_t, std::pair<ModSlot*, HideSpec*>> keyedHides;
};
struct Route { ModSlot* slot; geometry_probe::Record record; HideSpec* hide = nullptr; };
using Routes = std::unordered_map<geometry_probe::PacketBinding, Route, geometry_probe::Hash>;
std::atomic<std::shared_ptr<const Routes>> g_routes;
std::atomic<uint64_t> g_direct{}, g_guarded{}, g_auditOk{}, g_auditFailed{}, g_auditMismatch{};
std::atomic<size_t> g_ambiguous{};
std::atomic<uint64_t> g_directHides{};
std::atomic<size_t> g_activeHides{};
std::atomic<std::shared_ptr<const ModSnapshot>> g_snapshot{
    std::make_shared<const ModSnapshot>()};
bool g_initialized = false;

thread_local TextureOverrideArm g_armed[kMaxArmedOverrides];
thread_local uint32_t g_armedCount = 0;

std::atomic<uint64_t> g_diagDrawApplied{0};
std::atomic<uint64_t> g_diagDrawMissed{0};
std::atomic<uint64_t> g_diagHideUnverified{0};
std::atomic<uint64_t> g_diagAdopted{0};
std::atomic<uint64_t> g_diagProbes{0};
std::atomic<uint64_t> g_diagProbeMisses{0};
std::atomic<uint64_t> g_diagHides{0};
std::atomic<uint64_t> g_diagHideReverified{0};
std::atomic<uint64_t> g_diagSubmitCount{0};
std::atomic<uint64_t> g_diagSubmitWaitUs{0};
// A bind token that matches a package but cannot be substituted safely (see VertexBindOffsetOk).
// Counted because the result would otherwise be an invisible garbage draw: nothing else in the
// pipeline notices that the pair was rejected.
std::atomic<uint64_t> g_diagBindGuards{0};
// A draw that matched a package before any own view existed for it. Only the frames between "the
// package is ready" and "the first bind was substituted" can be in that state.
std::atomic<uint64_t> g_diagNativeViewMissing{0};
// A draw that arrives bound to our view but does not match the package: the engine reads our
// vertices with this draw's own count/stride, which cannot be undone from the draw token.
std::atomic<uint64_t> g_diagWrongBoundDraw{0};
// A draw bound to one of our views that belongs to another package (or to a pair that has since
// stopped being live). Hashing such a pair can only fail - the range the package wants is larger
// than the other slot's buffer - so the probe is skipped and this counts how often it mattered.
std::atomic<uint64_t> g_diagForeignView{0};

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
      slot->verified.store(r != nullptr);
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
    if (!slot->enabled) continue;
    bool legacyHide = false;
    for (auto& hide : slot->hides) {
      if (!hide.geometryKey) legacyHide = true;
      else if (!next->keyedHides.try_emplace(hide.geometryKey, slot.get(), &hide).second) {
        next->keyedHides[hide.geometryKey] = {};
        _MESSAGE("%s: duplicate HideGeometryKey=%016llX disabled", kPluginName, hide.geometryKey);
      }
    }
    if (legacyHide) next->hides.push_back(slot.get());
    if (!slot->geometryKey) next->legacy.push_back(slot.get());
    else if (!next->keyed.emplace(slot->geometryKey, slot.get()).second) {
      next->keyed[slot->geometryKey] = nullptr;
      _MESSAGE("%s: duplicate GeometryKey=%016llX disabled", kPluginName, slot->geometryKey);
    }
  }
  std::erase_if(next->keyedHides, [&](const auto& entry) {
    return !entry.second.first || next->keyed.contains(entry.first);
  });
  std::erase_if(next->keyed, [](const auto& entry) { return !entry.second; });
  g_snapshot.store(next, std::memory_order_release);
  if (g_config.geometryKeyRouting) {
    g_routes.store(nullptr);
    geometry_probe::Watch(RefreshRoutes);
  }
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
  if (ReadIni(ini, "Mod", "match").empty() && ReadIni(ini, "Mod", "vb").empty()) return false;
  auto slot = std::make_unique<ModSlot>();
  slot->key = ini.string();
  slot->enabled = ReadIni(ini, "Mod", "Enabled") != "0";
  if (g_config.geometryKeyRouting) {
    char value[64]{};
    GetPrivateProfileStringA("Mod", "GeometryKey", "!missing!", value, sizeof(value), slot->key.c_str());
    if (std::string_view(value) != "!missing!") {
      slot->geometryKey = geometry_probe::ParseKey(value);
      if (!slot->geometryKey) {
        _MESSAGE("%s: invalid GeometryKey: %s", kPluginName, slot->key.c_str());
        return false;
      }
      _MESSAGE("%s: GeometryKey=%016llX package=%s", kPluginName, slot->geometryKey, slot->key.c_str());
    }
  }
  const auto match = ReadIni(ini, "Mod", "match");
  slot->vbPath = Resolve(ini.parent_path(), ReadIni(ini, "Mod", "vb"));
  slot->ibPath = Resolve(ini.parent_path(), ReadIni(ini, "Mod", "ib"));
  slot->fmtPath = Resolve(ini.parent_path(), ReadIni(ini, "Mod", "fmt"));
  if (slot->geometryKey && match.empty()) {
    bool index32 = false;
    if (!ParseFmt(slot->fmtPath, slot->stride, index32)) {
      _MESSAGE("%s: GeometryKey without match requires fmt stride: %s", kPluginName, slot->key.c_str());
      return false;
    }
    _MESSAGE("%s: geometry key-only=%016llX fmtStride=%u", kPluginName, slot->geometryKey, slot->stride);
  } else if (!ParseMatch(match, slot->count, slot->stride, slot->start, slot->vbHash,
                         slot->ibHash, slot->firstVertex, slot->vertexCount)) return false;
  slot->psHash = ParseNumber64(ReadIni(ini, "Mod", "ps_hash"));
  for (uint32_t i = 0; i < 8; ++i) {
    const std::string suffix = i == 0 ? "" : std::to_string(i + 1);
    const std::string key = "hide" + suffix;
    if (slot->geometryKey) {
      const auto name = "HideGeometryKey" + suffix;
      char text[64]{};
      GetPrivateProfileStringA("Mod", name.c_str(), "!missing!", text, sizeof(text), slot->key.c_str());
      if (std::string_view(text) != "!missing!") {
        const auto hideKey = geometry_probe::ParseKey(text);
        if (!hideKey || hideKey == slot->geometryKey) {
          _MESSAGE("%s: invalid %s: %s", kPluginName, name.c_str(), slot->key.c_str());
          continue;
        }
        slot->hides.emplace_back().geometryKey = hideKey;
        _MESSAGE("%s: %s=%016llX owner=%016llX", kPluginName, name.c_str(), hideKey, slot->geometryKey);
        continue;
      }
    }
    const std::string value = ReadIni(ini, "Mod", key.c_str());
    if (value.empty()) continue;
    slot->hides.emplace_back();
    HideSpec& spec = slot->hides.back();
    unsigned long long vbHash = 0;
    unsigned long long ibHash = 0;
    const int fields = std::sscanf(value.c_str(), "%u:%u:%u:%llx:%llx:%u:%u", &spec.count,
                                   &spec.stride, &spec.start, &vbHash, &ibHash,
                                   &spec.firstVertex, &spec.vertexCount);
    if (fields >= 5) {
      spec.vbHash = vbHash;
      spec.ibHash = ibHash;
    }
    if (fields < 3) slot->hides.pop_back();
  }
  if (slot->vbPath.empty() || slot->ibPath.empty()) return false;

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

// --- legacy source probes --------------------------------------------------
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

void AdoptSourcePair(ModSlot& slot, uintptr_t vb, uintptr_t ib) {
  auto previous = slot.sources.load(std::memory_order_acquire);
  auto next = std::make_shared<SourceSet>();
  if (previous != nullptr) *next = *previous;
  // The pair is captured, not just its addresses: the engine reuses view objects across a resource
  // reload, so the pointer that hashed to this package's bytes can later describe another mesh.
  const bool added = next->Add(SourceSet::Capture(vb, ib));
  slot.sources.store(SourceSetPtr(next), std::memory_order_release);
  const bool first = !slot.verified.exchange(true, std::memory_order_acq_rel);
  if (!first && !added) return;
  if (g_config.geometryIdentityProbe)
    geometry_probe::Compare({{vb, ib}, slot.start, slot.count}, {slot.vbHash, slot.ibHash}, true);
  slot.lastAdoptTick = GetTickCount64();
  g_diagAdopted.fetch_add(1, std::memory_order_relaxed);
  if (first) {
    _MESSAGE("%s: mod verified: %s | count=%u stride=%u start=%u vb=0x%llX ib=0x%llX", kPluginName,
             slot.key.c_str(), slot.count, slot.stride, slot.start,
             static_cast<unsigned long long>(vb), static_cast<unsigned long long>(ib));
  } else {
    _MESSAGE("%s: mod source re-adopted: %s | vb=0x%llX ib=0x%llX", kPluginName, slot.key.c_str(),
             static_cast<unsigned long long>(vb), static_cast<unsigned long long>(ib));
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
  for (ModSlot* slot : snapshot->legacy) {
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
    ReadGeometrySignatures(vb, ib, slot->count, slot->stride, slot->start, slot->firstVertex,
                           slot->vertexCount, vbHash, ibHash, error);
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
      if (g_config.geometryIdentityProbe && (ibHash != slot->ibHash || vbHash != 0))
        geometry_probe::Compare({{vb, ib}, slot->start, slot->count}, {slot->vbHash, slot->ibHash}, false);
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
void RequestSourceProbe(ModSlot& slot, const DrawSample& sample) {
  const uint64_t now = GetTickCount64();
  for (const auto& recent : g_recentProbes) {
    if (recent.vb != sample.vb0 || recent.ib != sample.ib) continue;
    if (now - recent.tick < 1500) return;  // asked recently; do not flood the worker
  }
  g_recentProbes[g_recentProbeNext++ & 7] = RecentProbe{sample.vb0, sample.ib, now};
  slot.probeVb.store(sample.vb0, std::memory_order_relaxed);
  slot.probeIb.store(sample.ib, std::memory_order_relaxed);
  slot.probeSeq.fetch_add(1, std::memory_order_release);
}

// Worker thread: validate the pairs the replay thread published for the hide rules.
void ProcessHideProbes() {
  const auto snapshot = GetSnapshot();
  const uint64_t now = GetTickCount64();
  for (ModSlot* slot : snapshot->hides) {
    for (HideSpec& hide : slot->hides) {
      if (hide.vbHash == 0 || hide.ibHash == 0) continue;
      const uint32_t seq = hide.probeSeq.load(std::memory_order_acquire);
      if (seq == hide.probeSeen) continue;
      const uintptr_t vb = hide.probeVb.load(std::memory_order_acquire);
      const uintptr_t ib = hide.probeIb.load(std::memory_order_acquire);
      if (vb == 0 || ib == 0) {
        hide.probeSeen = seq;
        continue;
      }
      if (now < hide.validateNotBefore) continue;
      hide.probeSeen = seq;
      hide.validateNotBefore = now + 100;
      uint64_t vbHash = 0;
      uint64_t ibHash = 0;
      std::string error;
      if (!ReadGeometrySignatures(vb, ib, hide.count, hide.stride, hide.start, hide.firstVertex,
                                  hide.vertexCount, vbHash, ibHash, error)) {
        continue;
      }
      if (vbHash != hide.vbHash || ibHash != hide.ibHash) continue;
      const bool wasAccepted = hide.sources.load(std::memory_order_acquire) != nullptr;
      if (!hide.AddAccepted(vb, ib)) continue;
      if (wasAccepted) {
        g_diagHideReverified.fetch_add(1, std::memory_order_relaxed);
        _MESSAGE("%s: mod hide re-verified after a resource change: %s | count=%u stride=%u vb=0x%llX ib=0x%llX",
                 kPluginName, slot->key.c_str(), hide.count, hide.stride,
                 static_cast<unsigned long long>(vb), static_cast<unsigned long long>(ib));
      } else {
        _MESSAGE("%s: mod hide verified: %s | count=%u stride=%u start=%u",
                 kPluginName, slot->key.c_str(), hide.count, hide.stride, hide.start);
      }
    }
  }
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

// Before the mod has ever seen a matching draw, find one pair by hashing the rows that are live in
// the draw table. Runs on the worker thread; the replay thread never reads geometry back.
//
// Each candidate costs one GPU readback with a fence wait, so the search is budgeted per round and
// the rounds are backed off: a package that does not match anything in the current scene must stay
// cheap, because "the mesh is not on screen right now" is the normal state most of the time.
constexpr uint32_t kMaxVerifyReadbacksPerRound = 4;
constexpr uint64_t kVerifyBackoffMs = 500;
// Capped low on purpose: once the package's mesh does appear, this is the worst-case delay before
// it is applied. The per-pair rejection backoff is what actually keeps a long-running scene cheap.
constexpr uint64_t kVerifyBackoffMaxMs = 2000;

void VerifyPending() {
  const auto snapshot = GetSnapshot();
  bool any = false;
  for (ModSlot* slot : snapshot->legacy) {
    if (slot->enabled && slot->vbHash != 0 && slot->ibHash != 0 &&
        !slot->verified.load(std::memory_order_acquire)) {
      any = true;
      break;
    }
  }
  if (!any) return;
  const uint64_t now = GetTickCount64();
  for (ModSlot* slot : snapshot->legacy) {
    if (!slot->enabled || slot->verified.load(std::memory_order_acquire)) continue;
    if (slot->vbHash == 0 || slot->ibHash == 0) {
      slot->verified.store(true, std::memory_order_release);
      continue;
    }
    if (now < slot->verifyNotBefore) continue;
    uint32_t readbacks = 0;
    bool matched = false;
    for (const Row& row : g_rows) {
      if (readbacks >= kMaxVerifyReadbacksPerRound) break;
      if (row.state.load(std::memory_order_acquire) != kRowReady || row.kind != 1 ||
          row.vb[0] == 0 || row.ib == 0 ||
          row.lastSeen.load(std::memory_order_acquire) + 2000 < now) {
        continue;
      }
      if (row.count != slot->count || row.stride != slot->stride || row.start != slot->start) {
        continue;
      }
      // A pair this package already rejected is not re-read until its backoff expires.
      uint64_t notBefore = 0;
      if (!ProbeAllowed(*slot, row.vb[0], row.ib, now, notBefore)) continue;
      ++readbacks;
      uint64_t vbHash = 0;
      uint64_t ibHash = 0;
      std::string error;
      if (!ReadGeometrySignatures(row.vb[0], row.ib, row.count, row.stride, row.start,
                                  slot->firstVertex, slot->vertexCount, vbHash, ibHash, error)) {
        RememberProbeRejection(*slot, row.vb[0], row.ib, now);
        continue;
      }
      if (vbHash != slot->vbHash || ibHash != slot->ibHash) {
        if (g_config.geometryIdentityProbe)
          geometry_probe::Compare({{row.vb[0], row.ib}, row.start, row.count}, {slot->vbHash, slot->ibHash}, false);
        RememberProbeRejection(*slot, row.vb[0], row.ib, now);
        continue;
      }
      AdoptSourcePair(*slot, row.vb[0], row.ib);
      matched = true;
      break;
    }
    if (!matched) {
      const uint64_t backoff = std::min<uint64_t>(
          kVerifyBackoffMs << std::min<uint32_t>(slot->verifyRounds, 4), kVerifyBackoffMaxMs);
      slot->verifyNotBefore = now + backoff;
      if (slot->verifyRounds < 64) ++slot->verifyRounds;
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
    if (slot->geometryKey && (!stride || stride != slot->stride || vb.empty() || ib.empty() ||
        vb.size() > UINT32_MAX || ib.size() > UINT32_MAX || vb.size() % stride || ib.size() % indexBytes)) {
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
    slot->vb.store(reinterpret_cast<uintptr_t>(vertexBuffer), std::memory_order_release);
    slot->ib.store(reinterpret_cast<uintptr_t>(indexBuffer), std::memory_order_release);
    slot->vbBytes.store(vb.size(), std::memory_order_release);
    slot->ibBytes.store(ib.size(), std::memory_order_release);
    slot->indexCount.store(static_cast<uint32_t>(ib.size() / indexBytes),
                           std::memory_order_release);
    slot->index32.store(index32, std::memory_order_release);
    if (slot->geometryKey) {
      auto address = [](uintptr_t buffer) -> uint64_t {
        auto* resource = reinterpret_cast<ID3D12Resource*>(source_detail::Field(buffer, kGpuBufferResourceOffset, 8));
        return resource ? resource->GetGPUVirtualAddress() : 0;
      };
      slot->directVb = {address(slot->vb.load()), static_cast<UINT>(vb.size()), stride};
      slot->directIb = {address(slot->ib.load()), static_cast<UINT>(ib.size()),
                        index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
      if (!slot->directVb.BufferLocation || !slot->directIb.BufferLocation) {
        slot->buildFailed = true;
        continue;
      }
    }
    slot->ready.store(true, std::memory_order_release);
    _MESSAGE("%s: mod buffers ready: %s | stride=%u index32=%d indices=%u", kPluginName,
             slot->key.c_str(), stride, index32 ? 1 : 0, slot->indexCount.load());
  }

  if (!g_config.applyTextures || !g_config.textureTableRouting) return;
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

// --- replay-context helpers -------------------------------------------------

bool MatchesDraw(const ModSlot& slot, const DrawSample& sample, uint32_t count, uint32_t start) {
  if (!sample.ok) return false;
  if (slot.count != count || start != slot.start) return false;
  if (sample.stride != slot.stride) return false;
  return true;
}

void InitializeModLoader() {
  if (g_initialized) return;
  g_initialized = true;
  ScanMods();
}

// The worker owns copies of the view fields and COM references, never a model pointer.
void AuditGeometryKeys() {
  const auto mods = GetSnapshot();
  for (auto [key, slot] : mods->keyed) {
    auto request = slot->audit.exchange(nullptr);
    if (!request || request->generation != slot->generation.load()) continue;
    uint64_t vb = 0, ib = 0;
    std::string error;
    const bool ok = ReadGeometrySignatures(reinterpret_cast<uintptr_t>(request->vb),
        reinterpret_cast<uintptr_t>(request->ib), slot->count, slot->stride, slot->start,
        slot->firstVertex, slot->vertexCount, vb, ib, error);
    if (request->generation != slot->generation.load()) continue;
    const bool mismatch = (ib && ib != slot->ibHash) || (ok && vb != slot->vbHash);
    if (mismatch) ++g_auditMismatch;
    else if (ok) ++g_auditOk;
    else ++g_auditFailed;
    _MESSAGE("%s: geometry audit key=%016llX generation=%llu result=%s vb=%llX ib=%llX %s",
             kPluginName, key, request->generation, mismatch ? "mismatch" : ok ? "ok" : "failed",
             vb, ib, error.c_str());
  }
}

void PollMods(bool force) {
  if (force || !g_initialized) {
    g_initialized = true;
    ScanMods();
  }
  ProcessSourceProbes();
  ProcessHideProbes();
  VerifyPending();
  BuildPending();
  if (g_config.geometryKeyRouting && g_config.geometryKeyAudit) AuditGeometryKeys();
  const uint64_t now = GetTickCount64();
  if (now - g_lastDiagLog < 5000) return;
  g_lastDiagLog = now;
  if (g_config.textureTableRouting) LogTableRouting();
  if (g_config.geometryIdentityProbe || g_config.geometryKeyRouting) geometry_probe::Log();
  if (g_config.geometryKeyRouting) {
    const auto routes = g_routes.load();
    const auto mods = GetSnapshot();
    const auto active = routes ? std::count_if(routes->begin(), routes->end(),
        [](const auto& entry) { return !entry.second.hide; }) : size_t{0};
    _MESSAGE("%s: geometry v4 active=%zu configured=%zu ambiguous=%zu directApplied=%llu guarded=%llu auditOK=%llu auditMismatch=%llu auditFailed=%llu hideActive=%zu/%zu directHide=%llu",
             kPluginName, active, mods->keyed.size(), g_ambiguous.load(), g_direct.load(), g_guarded.load(),
             g_auditOk.load(), g_auditMismatch.load(), g_auditFailed.load(), g_activeHides.load(),
             mods->keyedHides.size(), g_directHides.load());
  }
  _MESSAGE("%s: mod diag: drawApplied=%llu drawMissed=%llu hideUnverified=%llu adopt=%llu probe=%llu probeMiss=%llu hide=%llu hideVerify=%llu gpuSubmit=%llu gpuWaitUs=%llu bindGuard=%llu nativeMiss=%llu wrongBind=%llu foreignView=%llu",
           kPluginName, static_cast<unsigned long long>(g_diagDrawApplied.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDrawMissed.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHideUnverified.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagAdopted.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagProbes.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagProbeMisses.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHides.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHideReverified.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagSubmitCount.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagSubmitWaitUs.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagBindGuards.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagNativeViewMissing.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagWrongBoundDraw.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagForeignView.load(std::memory_order_relaxed)));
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

// The engine's 3C handler builds BufferLocation from the token, not from our view object:
//   BufferLocation = [our view +40] + [our view +50] + token offset   (our +50 is 0)
// so a non-zero token offset shifts the whole replacement mesh, and our view has no way to express
// it. Keeping the engine's geometry for that frame is strictly better than drawing a shifted one.
// It has been 0 in every measured bind.
//
// The header's top byte is *not* the stride: treating it as one was measured to drop 8-12 binds of
// a working package on every resource reload (the byte read 116 while the package and every other
// bind of the same package read 32), and the draw token - which sees the stride the engine actually
// uses - never reported a mismatch. The stride is therefore validated where it is authoritative:
// MatchesDraw compares sample.stride with the package's stride on every draw.
bool VertexBindOffsetOk(const ModSlot& slot, uint32_t offset) {
  if (offset == 0) return true;
  g_diagBindGuards.fetch_add(1, std::memory_order_relaxed);
  static std::atomic<uint64_t> logs{0};
  if (logs.fetch_add(1, std::memory_order_relaxed) < 8) {
    _MESSAGE("%s: bind left on the engine view: %s | token offset=%u is not zero", kPluginName,
             slot.key.c_str(), offset);
  }
  return false;
}

// Maps one of a slot's accepted source views to the KTGL view wrapping our buffer. The engine's own
// constructor built that view, so its +40/+50/+58 layout is exactly what the 3C/3D handlers read.
// `offset` is the bind token's own offset, checked for a vertex bind only: the index token carries
// none (the 3D handler passes &obj[0x40] to IASetIndexBuffer verbatim).
uintptr_t SubstituteBindView(uintptr_t object, bool indexBuffer, uint32_t offset) {
  if (object == 0) return 0;
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : snapshot->legacy) {
    if (!slot->enabled || !slot->ready.load(std::memory_order_acquire)) continue;
    const auto sources = slot->sources.load(std::memory_order_acquire);
    if (sources == nullptr) continue;
    if (indexBuffer) {
      if (!sources->ContainsIb(object)) continue;
    } else {
      if (!sources->ContainsVb(object)) continue;
      if (!VertexBindOffsetOk(*slot, offset)) continue;
    }
    const uintptr_t buffer = (indexBuffer ? slot->ib : slot->vb).load(std::memory_order_acquire);
    if (buffer == 0) continue;
    // Per-slot view storage, so two packages never share one view object.
    const uintptr_t view =
        indexBuffer
            ? EnsureMeshIbView(slot->ibView, buffer, object,
                               slot->ibBytes.load(std::memory_order_acquire),
                               slot->index32.load(std::memory_order_acquire) ? DXGI_FORMAT_R32_UINT
                                                                           : DXGI_FORMAT_R16_UINT)
            : EnsureMeshView(slot->vbView, buffer, object,
                             slot->vbBytes.load(std::memory_order_acquire));
    if (view != 0) return view;
  }
  return 0;
}

bool ApplyModVertexBinding(uint32_t* payload) {
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3C) return false;
  uint64_t object = 0;
  std::memcpy(&object, payload + 2, sizeof(object));
  // Rewriting the payload only works when the replacement is a KTGL view: the engine's handler
  // reads +40/+50/+58 itself, so a GpuBuffer (0 at +40/+50, a pointer at +58) would bind a garbage
  // address. The rewrite is kept rather than restored because the engine's "payload equals
  // context, skip the bind" fast path compares the two: they stay consistent only while the
  // payload keeps pointing at the view that is actually bound.
  const uintptr_t replacement =
      SubstituteBindView(static_cast<uintptr_t>(object), false, payload[1]);
  if (replacement != 0) {
    object = replacement;
    std::memcpy(payload + 2, &object, sizeof(object));
    return true;
  }
  return false;
}

bool ApplyModIndexBinding(uint32_t* payload) {
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3D) return false;
  uint64_t object = 0;
  std::memcpy(&object, payload + 1, sizeof(object));
  const uintptr_t replacement = SubstituteBindView(static_cast<uintptr_t>(object), true, 0);
  if (replacement != 0) {
    object = replacement;
    std::memcpy(payload + 1, &object, sizeof(object));
    return true;
  }
  return false;
}

// How long after a slot last replaced a draw its unverified pairs may still be hidden. Long enough
// to cover a resource reload plus the worker's readback round trip, short enough that a slot which
// stops matching altogether cannot hide its range forever.
constexpr uint64_t kHideUnverifiedWindowMs = 3000;

// True for either of the two build slots of either view of any package. A draw carrying one of these
// is already bound to a replacement, so the pair cannot be an engine source: the range a package
// wants is measured in its own mesh's vertices, and hashing another slot's buffer can only fail with
// "geometry range is outside its view" - a failed probe per second, per package, forever.
bool IsOwnViewPointer(uintptr_t pointer) {
  if (pointer == 0) return false;
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    for (uint32_t i = 0; i < 2; ++i) {
      if (reinterpret_cast<uintptr_t>(slot->vbView.storage[i]) == pointer) return true;
      if (reinterpret_cast<uintptr_t>(slot->ibView.storage[i]) == pointer) return true;
    }
  }
  return false;
}

struct KeyDraw {
  ModSlot* slot = nullptr;
  uint64_t generation;
  void* list;
  uint32_t count, start;
  D3D12_VERTEX_BUFFER_VIEW vb;
  D3D12_INDEX_BUFFER_VIEW ib;
};
thread_local KeyDraw g_keyDraw{};
thread_local HideSpec* g_keyHide = nullptr;
thread_local ModSlot* g_hideOwner = nullptr;
thread_local uint64_t g_hideGeneration = 0;

void DisarmGeometryKey() {
  g_keyDraw.slot = nullptr;
  g_keyHide = nullptr;
}

void ArmGeometryKey(const DrawSample& sample, uint32_t count, uint32_t start, void* ctx) {
  DisarmGeometryKey();
  if (!sample.ok || !sample.vb0 || !sample.ib || !ctx) return;
  const auto routes = g_routes.load();
  if (!routes || routes->empty()) return;
  const auto it = routes->find({{sample.vb0, sample.ib}, start, count});
  if (it == routes->end()) return;
  const auto& [slot, r, hide] = it->second;
  if (!slot->configured.load() || !slot->ready.load()) return;
  if (!hide && slot->generation.load() != r.generation) return;
  using source_detail::Field;
  const auto context = reinterpret_cast<uintptr_t>(ctx);
  if (!r.Allows(count, start, sample.stride, static_cast<uint32_t>(Field(context, kCtxVbOffset, 4))) ||
      (!hide && !r.FitsPackage(slot->stride, slot->count, slot->start, sample.stride)) ||
      !SourceSet::VbStillLive(r.source) ||
      !SourceSet::IbStillLive(r.source)) {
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
  draw.vb = {Field(sample.vb0, 0x40, 8) + Field(sample.vb0, 0x50, 4),
             static_cast<UINT>(r.source.vbSize), sample.stride};
  std::memcpy(&draw.ib, reinterpret_cast<const void*>(sample.ib + 0x40), sizeof(draw.ib));
  if (!draw.list || !draw.vb.BufferLocation || !draw.ib.BufferLocation) return;
  g_keyDraw = draw;
  if (g_config.geometryKeyAudit && slot->vbHash && slot->ibHash && slot->audited.load() != r.generation &&
      slot->audited.exchange(r.generation) != r.generation) {
    try {
      auto request = std::make_shared<GeometryAudit>();
      request->generation = r.generation;
      request->vertex = reinterpret_cast<ID3D12Resource*>(r.source.vbResource);
      request->index = reinterpret_cast<ID3D12Resource*>(r.source.ibResource);
      std::memcpy(request->vb, reinterpret_cast<const void*>(sample.vb0), sizeof(request->vb));
      std::memcpy(request->ib, reinterpret_cast<const void*>(sample.ib), sizeof(request->ib));
      slot->audit.store(request);
    } catch (...) { ++g_auditFailed; }
  }
}

// Bind only for this D3D12 call. Neither engine bind token nor context is modified.
bool BeginGeometryKeyDraw(void* list, uint32_t& count, uint32_t& start, int32_t baseVertex) {
  auto* slot = g_keyDraw.slot;
  if (!slot || !g_config.applyGeometry || list != g_keyDraw.list || baseVertex ||
      !slot->configured.load() || slot->generation.load() != g_keyDraw.generation ||
      count != g_keyDraw.count || start != g_keyDraw.start) return false;
  auto* cmd = static_cast<ID3D12GraphicsCommandList*>(list);
  cmd->IASetVertexBuffers(0, 1, &slot->directVb);
  cmd->IASetIndexBuffer(&slot->directIb);
  count = slot->indexCount.load();
  start = 0;
  slot->appliedGeneration.store(g_keyDraw.generation);
  ++g_direct;
  ++g_diagDrawApplied;
  return true;
}

void EndGeometryKeyDraw(void* list) {
  auto* cmd = static_cast<ID3D12GraphicsCommandList*>(list);
  cmd->IASetVertexBuffers(0, 1, &g_keyDraw.vb);
  cmd->IASetIndexBuffer(&g_keyDraw.ib);
}

bool ApplyModDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload,
                  void* ctx) {
  if (!g_config.applyGeometry) return false;
  if (g_keyDraw.slot || g_keyHide) return false;
  if (payload == nullptr || ctx == nullptr) return false;
  if (sample.vb0 == 0 || sample.ib == 0) return false;
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : snapshot->legacy) {
    if (!slot->enabled) continue;
    if (!MatchesDraw(*slot, sample, count, start)) {
      // The one state this path cannot back out of: the bind token was substituted, so the draw is
      // about to read our vertices, but the draw's own count/start/stride disagree with the package.
      // Nothing is restorable (the payload is the engine's recorded data), so name it - this is the
      // only way a wrong bind shows up as anything but silent garbage.
      const uintptr_t boundView = slot->vbView.view.load(std::memory_order_acquire);
      if (boundView != 0 && sample.vb0 == boundView && sample.ok) {
        g_diagWrongBoundDraw.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<uint64_t> logs{0};
        if (logs.fetch_add(1, std::memory_order_relaxed) < 8) {
          _MESSAGE("%s: draw is bound to our view but does not match the package: %s | draw "
                   "count=%u stride=%u start=%u, package count=%u stride=%u start=%u",
                   kPluginName, slot->key.c_str(), count, sample.stride, start, slot->count,
                   slot->stride, slot->start);
        }
      }
      continue;
    }
    if (!slot->ready.load(std::memory_order_acquire)) continue;
    // The bind token already points at our view, so this draw arrives bound to the replacement
    // geometry: the index range is all that is left to rewrite.
    const uintptr_t ownView = slot->vbView.view.load(std::memory_order_acquire);
    const uint32_t substituted = slot->indexCount.load(std::memory_order_acquire);
    if (ownView != 0 && sample.vb0 == ownView && substituted != 0) {
      payload[3] = 0;
      payload[4] = substituted;
      g_diagDrawApplied.fetch_add(1, std::memory_order_relaxed);
      slot->lastAppliedTick.store(GetTickCount64(), std::memory_order_relaxed);
      if (!slot->appliedLogged.exchange(true, std::memory_order_acq_rel)) {
        _MESSAGE("%s: mod applied: %s | view=0x%llX indices=%u", kPluginName, slot->key.c_str(),
                 static_cast<unsigned long long>(ownView), substituted);
      }
      return false;
    }
    // No view has ever been built for this slot. Only the first frames after the package finished
    // loading can be in that state (the bind was recorded before a source pair was accepted), and
    // the pair is not accepted yet either, so nothing further is done for this draw.
    if (ownView == 0) {
      g_diagNativeViewMissing.fetch_add(1, std::memory_order_relaxed);
      static std::atomic<uint64_t> logs{0};
      if (logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        _MESSAGE("%s: no own view yet for %s - the token replacement has not run once",
                 kPluginName, slot->key.c_str());
      }
    }
    const auto sources = slot->sources.load(std::memory_order_acquire);
    const bool known = sources != nullptr && sources->Contains(sample.vb0, sample.ib);
    if (!known) {
      // Bound to another package's view (or to a pair whose object no longer holds the hashed
      // buffer): this draw is not this package's source, and a readback of it cannot succeed. Skip
      // the probe so the failure does not keep re-arming the worker every second.
      if (IsOwnViewPointer(sample.vb0) || IsOwnViewPointer(sample.ib)) {
        g_diagForeignView.fetch_add(1, std::memory_order_relaxed);
        static std::atomic<uint64_t> foreignLog{0};
        if (foreignLog.fetch_add(1, std::memory_order_relaxed) < 8) {
          _MESSAGE("%s: draw bound to another package's view, not probing it: %s | vb=0x%llX ib=0x%llX",
                   kPluginName, slot->key.c_str(), static_cast<unsigned long long>(sample.vb0),
                   static_cast<unsigned long long>(sample.ib));
        }
        continue;
      }
      // A pair that was never hashed may be this package after a resource reload; only a readback
      // can tell, so ask the worker for one.
      RequestSourceProbe(*slot, sample);
      g_diagDrawMissed.fetch_add(1, std::memory_order_relaxed);
      // Meanwhile the engine would draw the un-modded mesh for exactly these frames, which is the
      // flicker. Hide the draw instead, but only while this slot is demonstrably live: the window
      // starts at its last real replacement, so a pair the worker never accepts cannot keep the
      // range invisible.
      const uint64_t lastApplied = slot->lastAppliedTick.load(std::memory_order_relaxed);
      if (g_config.hideUnverifiedDraw && lastApplied != 0 &&
          GetTickCount64() - lastApplied < kHideUnverifiedWindowMs) {
        payload[3] = 0;
        payload[4] = 0;
        g_diagHideUnverified.fetch_add(1, std::memory_order_relaxed);
      }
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
    // The pair is accepted but this draw still carries the engine's view: the bind token was
    // recorded before the source pair was adopted, so the next frame picks it up. Nothing to do.
    continue;
  }
  return false;
}

// Replay thread. Never reads geometry back: that is a GPU round trip, and doing it here put a full
// fence wait in the middle of a frame every time the engine handed the duplicate a new view pair
// (which is exactly what a resource reload does). A pair that was hashed before hides immediately;
// a new pair is published for the worker and hides from the moment it is accepted.
void RequestHideProbe(HideSpec& hide, const DrawSample& sample) {
  if (sample.vb0 == 0 || sample.ib == 0) return;
  const uint64_t now = GetTickCount64();
  // The first request goes out immediately so a reload only shows the duplicate for one worker tick;
  // repeats are throttled so a pair that keeps failing cannot flood the queue.
  if (hide.requestThrottle != 0 && now < hide.requestThrottle) return;
  hide.requestThrottle = now + 100;
  hide.probeVb.store(sample.vb0, std::memory_order_relaxed);
  hide.probeIb.store(sample.ib, std::memory_order_relaxed);
  hide.probeSeq.fetch_add(1, std::memory_order_release);
}

bool SkipModDraws(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload) {
  if (!g_config.applyGeometry) return false;
  if (payload == nullptr || !sample.ok) return false;
  if (g_keyHide) {
    if (!g_hideOwner->configured.load() || !geometry_probe::CanHide(g_hideOwner->generation.load(),
        g_hideOwner->appliedGeneration.load(), g_keyHide->generation.load(), g_hideGeneration)) return false;
    payload[3] = payload[4] = 0;
    ++g_directHides;
    ++g_diagHides;
    return true;
  }
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : snapshot->hides) {
    if (!slot->enabled || !slot->verified.load(std::memory_order_acquire)) continue;
    if (slot->geometryKey && (!slot->ready.load() || !slot->generation.load() ||
        slot->generation.load() != slot->appliedGeneration.load())) continue;
    for (HideSpec& hide : slot->hides) {
      if (hide.geometryKey) continue;
      if (!hide.Matches(count, sample.stride, start)) continue;
      if (hide.vbHash != 0 && hide.ibHash != 0) {
        // The recorded pair identifies the duplicate after a reload too, so a pair that is not in
        // the accepted set is re-hashed instead of dropping the hide: hiding nothing leaves the
        // original geometry drawn on top of the mod (visible as z-fighting flicker).
        if (!hide.Accepts(sample.vb0, sample.ib)) {
          RequestHideProbe(hide, sample);
          continue;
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
  if (!g_config.applyTextures || !g_config.textureTableRouting ||
      !BenchTextures(g_benchMode.load(std::memory_order_relaxed))) return;
  const auto snapshot = GetSnapshot();
  if (snapshot->empty() || !sample.ok) return;
  auto armSlot = [](ModSlot* slot) {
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
  };
  if (g_keyDraw.slot) return armSlot(g_keyDraw.slot);
  if (g_keyHide) return;
  for (ModSlot* slot : snapshot->legacy) {
    if (!MatchesDraw(*slot, sample, count, start)) continue;
    if (slot->textures.empty() || !sample.vb0 || !sample.ib) continue;
    const bool own = sample.vb0 == slot->vbView.view.load(std::memory_order_acquire) &&
                     sample.ib == slot->ibView.view.load(std::memory_order_acquire);
    if (!own) {
      const auto sources = slot->sources.load(std::memory_order_acquire);
      if (!sources || !sources->Contains(sample.vb0, sample.ib)) continue;
    }
    armSlot(slot);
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
