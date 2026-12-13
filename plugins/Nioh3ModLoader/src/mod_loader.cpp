#include "mod_loader.h"
#include "texture_write.h"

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


constexpr uint32_t kMaxTextureRules = 128;
constexpr uint32_t kMaxArmedOverrides = 16;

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

// One hide rule: the duplicate/merged draw that has to be suppressed once the package's replacement
// geometry is drawn.
//
// Which view pair the engine uses for that duplicate changes on a resource reload, so the rule is
// verified against the *content* of the pair, exactly like ModSlot::sources. The verification used
// to run inline in the draw hook, on the replay thread, and a readback there is a GPU round trip in
// the middle of a frame; the draw hook now only asks, and the worker answers.
struct HideSpec {
  uint32_t count = 0;
  uint32_t stride = 0;
  uint32_t start = 0;
  uint64_t vbHash = 0;
  uint64_t ibHash = 0;
  uint32_t firstVertex = 0;
  uint32_t vertexCount = 0;
  // Pairs whose bytes were hashed and matched. `verified` stays as the "has ever matched" flag the
  // diagnostics report; the accepted set is what the draw hook tests.
  std::atomic<SourceSetPtr> sources{std::shared_ptr<const SourceSet>()};
  std::atomic<bool> verified{false};
  std::atomic<bool> everAccepted{false};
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
    const bool added = next->Add(vb, ib);
    if (!added) return false;
    sources.store(SourceSetPtr(next), std::memory_order_release);
    verified.store(true, std::memory_order_release);
    return true;
  }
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
  // deque, not vector: HideSpec holds atomics (no copy/move), and the set is only ever appended to
  // while the package is being parsed.
  std::deque<HideSpec> hides;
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
  // VerifyPending rounds are throttled and budgeted: a package whose mesh is not in the scene
  // (a weapon mod while the weapon is sheathed, an outfit mod in a menu) would otherwise scan the
  // draw table and read geometry back every 50ms for as long as the game runs. Each round is a GPU
  // readback with a fence wait, so an unverifiable package used to cost frames continuously.
  uint64_t verifyNotBefore = 0;
  uint32_t verifyRounds = 0;
  uint64_t lastAdoptTick = 0;
  uint32_t rejectionNext = 0;
  ProbeRejection rejections[8];
  uint32_t mismatchLogs = 0;
  uint32_t bindFailLogs = 0;
  // Last time this slot actually replaced a draw. The unverified-pair hide only runs while this is
  // recent, so a pair the worker never accepts cannot keep the mesh invisible indefinitely.
  std::atomic<uint64_t> lastAppliedTick{0};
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
std::atomic<uint64_t> g_diagHideUnverified{0};
std::atomic<uint64_t> g_diagBindFail{0};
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
std::atomic<uint64_t> g_diagSubmitCount{0};
std::atomic<uint64_t> g_diagSubmitWaitUs{0};
std::atomic<uint64_t> g_diagTiledWriteUs{0};
std::atomic<uint64_t> g_diagPrefetchAttempts{0};
std::atomic<uint64_t> g_diagPrefetchHits{0};
std::atomic<uint64_t> g_diagPrefetchMisses{0};
std::atomic<uint64_t> g_diagPrefetchFailures{0};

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
// Set when a resource reload is detected; the worker then runs the same rescan the F9 hotkey does.
std::atomic<bool> g_rescanRequested{false};
uint64_t g_lastRescan = 0;

ID3D12CommandQueue* g_uploadQueue = nullptr;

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

// --- upload executor -------------------------------------------------------
//
// Every upload/copy/readback the plugin performs (DDS upload, in-place texture copy, mip-chain
// write, mip readback) goes through one command allocator, one command list, one fence and one
// event, and reuses one grow-only upload buffer.
//
// Creating those objects per operation was the plugin's dominant frame cost: a texture the engine
// had just streamed cost a D3D12 allocation plus five kernel objects, on the replay thread, in the
// middle of a frame. They are all re-usable; only the reset is per operation.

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
  // Every copy recorded through this session is the plugin's own upload, not an engine upload. The
  // engine copy hook would otherwise inspect each of them: a mip-chain write records slices*mips
  // copies and each inspection costs an O(asset inventory) lookup plus, for a swizzled source, a
  // snapshot copy. That made a level load cost ~750ms of replay-thread time.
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

// Worker thread: validate the pairs the replay thread published for the hide rules.
void ProcessHideProbes() {
  const auto snapshot = GetSnapshot();
  const uint64_t now = GetTickCount64();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled) continue;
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
      const bool wasAccepted = hide.everAccepted.load(std::memory_order_acquire);
      if (!hide.AddAccepted(vb, ib)) continue;
      hide.everAccepted.store(true, std::memory_order_release);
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

// One entry per engine texture the mod wrote into in place. The engine streams these textures and
// overwrites the pixels after the fact, so the number of engine writes is tracked and the copy is
// repeated when it changed.
// Array slices handled at once: the weapon's largest texture arrays are 9 and 12 slices.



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
std::atomic<uint32_t> g_tiledGeneration{1};
std::atomic<uint64_t> g_diagTiledWrites{0};
std::atomic<uint64_t> g_diagTiledDirty{0};
std::atomic<uint64_t> g_diagTiledFailures{0};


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
    // Not a clear(): the replay thread holds TiledTarget* across a GPU submission, and clearing the
    // map underneath it was a use-after-free. Bumping the generation makes the entry reset on the
    // next replay-thread visit instead, and keeps the bookkeeping that survives a reload.
    g_tiledGeneration.fetch_add(1, std::memory_order_release);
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

// Worker thread: read the replacement's mip chain back now, so the frame that first draws it does
// not pay for the readback. Lazy, that readback landed on the replay thread and cost 717ms + 337ms
// of replay-thread time in the two five-second windows where a level's textures were first used.
// Opt-in through TexturePrefetch because the first version of this crashed the worker in
// ReadMipsInto's row fill; ReadMipsInto now sizes each readback slot by RowPitch*rows so that
// overrun cannot happen, but the default stays on the path that is known to work.
void PrimeMipChainForTexture(uintptr_t resource, const LoadedTexture& loaded) {
  if (!g_config.texturePrefetch || resource == 0 || loaded.mips == 0) return;
  g_diagPrefetchAttempts.fetch_add(1, std::memory_order_relaxed);
  const uint64_t started = NowMicros();
  std::string error;
  if (!PrimeMipChain(resource, loaded.mips, std::max<uint32_t>(1, loaded.arraySize), error)) {
    g_diagPrefetchFailures.fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint64_t> prefetchFailures{0};
    if (prefetchFailures.fetch_add(1, std::memory_order_relaxed) < 8) {
      _MESSAGE("%s: texture mip prefetch failed for 0x%llX: %s", kPluginName,
               static_cast<unsigned long long>(resource), error.c_str());
    }
    return;
  }
  const uint64_t elapsed = NowMicros() - started;
  // A real readback costs hundreds of microseconds; a cache hit is a couple. Counting them apart is
  // what tells "the prefetch ran" from "the replay thread had already read this chain lazily".
  if (elapsed < 50) {
    g_diagPrefetchHits.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_diagPrefetchMisses.fetch_add(1, std::memory_order_relaxed);
    _MESSAGE("%s: texture mip prefetched 0x%llX (%u mips, %u slices) in %llu us", kPluginName,
             static_cast<unsigned long long>(resource), loaded.mips,
             std::max<uint32_t>(1, loaded.arraySize), static_cast<unsigned long long>(elapsed));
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
    // The KTGL view builders size the view from these globals, and nothing ever wrote them: every
    // view build bailed out with size=0, so the bind-token substitution could never produce one.
    g_ownVbBytes.store(vb.size(), std::memory_order_release);
    g_ownIbBytes.store(ib.size(), std::memory_order_release);
    g_ownIbFormat.store(index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT,
                        std::memory_order_release);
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
        {
          std::lock_guard lock(g_textureMutex);
          g_replacementTextures.insert(resource);
        }
        PrimeMipChainForTexture(resource, loaded);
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
      PrimeMipChainForTexture(resource, loaded);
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
//   +0x40: 64-bit GPU base of the heap the buffer lives in (measured: 0xF53E00000, 0xF4A400000, ...)
//   +0x50: 32-bit offset into that base
//   +0x58: SizeInBytes
// The two fields were previously read the other way round - the base from +0x50, which only holds
// 32 bits, and the offset from +0x40 truncated to a uint32_t. That dropped the base entirely: the
// restore bound BufferLocation 0x548E4310 where the engine's own view said 0xF548E4310, 64 GB off
// (captured live on the scabbard with CE). The engine's "already bound" fast path then skipped the
// bind that would have repaired it, so the bad view stayed in effect.
bool EngineVertexView(uintptr_t object, uint32_t offset, uint32_t stride,
                      D3D12_VERTEX_BUFFER_VIEW& view) {
  if (object == 0) return false;
  uint64_t base = 0;
  uint32_t bufferOffset = 0;
  uint32_t size = 0;
  std::memcpy(&base, reinterpret_cast<const void*>(object + 0x40), sizeof(base));
  std::memcpy(&bufferOffset, reinterpret_cast<const void*>(object + 0x50), sizeof(bufferOffset));
  // The 3C handler builds SizeInBytes from this field, and D3D12's SizeInBytes is 32 bit.
  std::memcpy(&size, reinterpret_cast<const void*>(object + 0x58), sizeof(size));
  if (base == 0) return false;
  view.BufferLocation = base + bufferOffset + offset;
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



// Registered as the SRV substitution callback; defined below.
bool SubstituteModTexture(uintptr_t resource, D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                          uintptr_t& replacement);

void InitializeModLoader() {
  if (g_initialized) return;
  g_initialized = true;
  // The engine's own writes tell us when an in-place copy went stale (see CopiedTexture).
  SetTextureUploadObserver(&ObserveTextureUpload);
  // Building the engine's SRVs for the replacement keeps them stable for every frame.
  SetSrvSubstitutionCallback(&SubstituteModTexture);
  // Re-pointing the engine's copied descriptors is opt-in: writing into its descriptor heaps from
  // that hook crashed the game.
  // Tile uploads invalidate whatever the mod wrote into a streamed texture.
  SetTiledUploadObserver(&ObserveTiledUpload);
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
  ProcessSourceProbes();
  ProcessHideProbes();
  VerifyPending();
  BuildPending();
  const uint64_t now = GetTickCount64();
  if (now - g_lastDiagLog < 5000) return;
  g_lastDiagLog = now;
  _MESSAGE("%s: mod diag: vbSwap=%llu ibSwap=%llu drawApplied=%llu drawMissed=%llu hideUnverified=%llu bindFail=%llu adopt=%llu probe=%llu probeMiss=%llu hide=%llu hideVerify=%llu texRewrite=%llu texUnknown=%llu descCopy=%llu tileWrite=%llu tileDirty=%llu tileFail=%llu texPathWrite=%llu texPathCopy=%llu texPathView=%llu gpuSubmit=%llu gpuWaitUs=%llu texWriteUs=%llu prefetch=%llu/%llu/%llu/%llu",
           kPluginName, static_cast<unsigned long long>(g_diagVbSwaps.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagIbSwaps.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDrawApplied.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDrawMissed.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHideUnverified.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagBindFail.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagAdopted.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagProbes.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagProbeMisses.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHides.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagHideReverified.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureRewrites.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureUnknown.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagDescriptorCopies.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledWrites.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledDirty.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledFailures.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureWrites.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureCopies.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTextureViews.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagSubmitCount.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagSubmitWaitUs.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagTiledWriteUs.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagPrefetchAttempts.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagPrefetchMisses.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagPrefetchHits.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_diagPrefetchFailures.load(std::memory_order_relaxed)));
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

// Declared in core/include/ktgl_views.h; repeated here so this file does not have to pull the
// header in for these symbols.
uintptr_t EnsureMeshView(MeshView& state, uintptr_t buffer, uintptr_t reference, uint64_t size,
                         bool forceRebuild);
uintptr_t EnsureMeshIbView(MeshView& state, uintptr_t buffer, uintptr_t reference, uint64_t size,
                           uint32_t format);
extern std::atomic<uint64_t> g_ownVbBytes;
extern std::atomic<uint64_t> g_ownIbBytes;
extern std::atomic<uint32_t> g_ownIbFormat;

// Maps one of a slot's accepted source views to the KTGL view wrapping our buffer. The engine's own
// constructor built that view, so its +40/+50/+58 layout is exactly what the 3C/3D handlers read.
uintptr_t SubstituteBindView(uintptr_t object, bool indexBuffer) {
  if (object == 0) return 0;
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled || !slot->ready.load(std::memory_order_acquire)) continue;
    const auto sources = slot->sources.load(std::memory_order_acquire);
    if (sources == nullptr) continue;
    if (!(indexBuffer ? sources->ContainsIb(object) : sources->ContainsVb(object))) continue;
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
  g_boundVb[0].object = static_cast<uintptr_t>(object);
  g_boundVb[0].offset = payload[1];
  g_boundVb[0].stride = 0;
  g_engineVbOffset = payload[1];
  g_engineVbOffsetValid = true;
  // Rewriting the payload only works when the replacement is a KTGL view: the engine's handler
  // reads +40/+50/+58 itself, so a GpuBuffer (0 at +40/+50, a pointer at +58) would bind a garbage
  // address. Off by default because the engine's "payload equals context, skip the bind" fast path
  // has to stay consistent with whatever is really bound.
  if (g_config.nativeBindSubstitution) {
    const uintptr_t replacement = SubstituteBindView(static_cast<uintptr_t>(object), false);
    if (replacement != 0) {
      object = replacement;
      std::memcpy(payload + 2, &object, sizeof(object));
      g_boundVb[0].object = replacement;
      return true;
    }
  }
  return false;
}

bool ApplyModIndexBinding(uint32_t* payload) {
  if (payload == nullptr || (payload[0] & 0xFF) != 0x3D) return false;
  uint64_t object = 0;
  std::memcpy(&object, payload + 1, sizeof(object));
  g_boundIb = static_cast<uintptr_t>(object);
  if (g_config.nativeBindSubstitution) {
    const uintptr_t replacement = SubstituteBindView(static_cast<uintptr_t>(object), true);
    if (replacement != 0) {
      object = replacement;
      std::memcpy(payload + 1, &object, sizeof(object));
      g_boundIb = replacement;
      return true;
    }
  }
  return false;
}

// How long after a slot last replaced a draw its unverified pairs may still be hidden. Long enough
// to cover a resource reload plus the worker's readback round trip, short enough that a slot which
// stops matching altogether cannot hide its range forever.
constexpr uint64_t kHideUnverifiedWindowMs = 3000;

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
    // Bind substitution already put our view into the token, so this draw arrives bound to our
    // geometry: only the index range is left to rewrite and nothing has to be restored.
    if (g_config.nativeBindSubstitution) {
      const uintptr_t ownView = slot->vbView.view.load(std::memory_order_acquire);
      const uint32_t substituted = slot->indexCount.load(std::memory_order_acquire);
      if (ownView != 0 && sample.vb0 == ownView && substituted != 0) {
        payload[3] = 0;
        payload[4] = substituted;
        g_diagDrawApplied.fetch_add(1, std::memory_order_relaxed);
        slot->lastAppliedTick.store(GetTickCount64(), std::memory_order_relaxed);
        if (!slot->appliedLogged.exchange(true, std::memory_order_acq_rel)) {
          _MESSAGE("%s: mod applied (native bind): %s | view=0x%llX indices=%u", kPluginName,
                   slot->key.c_str(), static_cast<unsigned long long>(ownView), substituted);
        }
        return false;
      }
    }
    const auto sources = slot->sources.load(std::memory_order_acquire);
    const bool known = sources != nullptr && sources->Contains(sample.vb0, sample.ib);
    if (!known) {
      // A pair that was never hashed may be this package after a resource reload; only a readback
      // can tell, so ask the worker for one.
      RequestSourceProbe(*slot, sample, count, sample.stride, start);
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
    const uint32_t indexCount = slot->indexCount.load(std::memory_order_acquire);
    if (indexCount == 0) continue;
    std::string error;
    // A bind that fails here falls through to the engine's own draw, which is the same visible
    // result as an unverified pair: one frame of the un-modded mesh. Count it, or the flicker has
    // no metric at all (drawMissed only covers the !known branch).
    if (!BindOwnGeometry(*slot, ctx, 0, error)) {
      g_diagBindFail.fetch_add(1, std::memory_order_relaxed);
      if (slot->bindFailLogs < 4) {
        ++slot->bindFailLogs;
        _MESSAGE("%s: mod bind failed: %s | %s", kPluginName, slot->key.c_str(), error.c_str());
      }
      continue;
    }
    // Index range of the draw: from the first index, the whole replacement mesh.
    payload[3] = 0;
    payload[4] = indexCount;
    g_diagDrawApplied.fetch_add(1, std::memory_order_relaxed);
    slot->lastAppliedTick.store(GetTickCount64(), std::memory_order_relaxed);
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
  const auto snapshot = GetSnapshot();
  for (ModSlot* slot : *snapshot) {
    if (!slot->enabled || !slot->verified.load(std::memory_order_acquire)) continue;
    for (HideSpec& hide : slot->hides) {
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
