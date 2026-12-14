#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <d3d12.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "mod_loader.h"
#include "texture_upload_cache.h"
#include "plugin.h"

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

// The engine's in-place copy of a mod texture: it tracks that resource's uploads so the copy is
// refreshed whenever the engine streams over it again.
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

// The replacement texture's pixels, read back once.
//
// A resource reload (glamour switch, load, scene change) rescans the packages, and the mip chain of
// a replacement texture does not change with it. Reading every chain back per reload put a full GPU
// readback - with a fence wait - behind every appearance switch, so the chains are cached by
// (resource, mip count, layers, destination format) and shared between targets.
struct MipChain {
  std::vector<MipData> mips;
  uint32_t levels = 0;
  uint32_t layers = 1;
};

using MipChainPtr = std::shared_ptr<const MipChain>;

// One entry per engine texture the mod filled through the buffer path. Every mip the
// replacement has is kept: filling only mip 0 leaves the engine's own reduced mips in place,
// and the engine samples those at a distance.
struct TiledTarget {
  MipChainPtr chain;
  uintptr_t replacement = 0;
  uint32_t blockBytes = 0;
  uint32_t writes = 0;
  bool ready = false;
  bool failed = false;
  std::atomic<bool> dirty{true};
  uint32_t dirtyMips = 0;
  uint64_t nextWrite = 0;
  // The shape of the resource this entry was written for. A raw resource address is not an identity:
  // the engine frees a streamed texture and hands the same address to the next one, and the entry
  // would then either claim our pixels are already in a texture we never touched, or write the mod's
  // chain into an unrelated one. The copy path tracks the same thing (`CopiedTexture`).
  uint64_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t mips = 0;
  uint32_t arraySize = 0;
  // A package rescan (glamour switch, load, scene change) bumps the generation instead of clearing
  // the table. Clearing it from the worker while the replay thread held a pointer into the map was
  // a use-after-free, and it also threw away state that survives the reload.
  uint32_t generation = 0;

  void Reset(uint32_t nextGeneration) {
    chain.reset();
    replacement = 0;
    blockBytes = 0;
    writes = 0;
    ready = false;
    failed = false;
    dirty.store(true, std::memory_order_relaxed);
    dirtyMips = 0;
    nextWrite = 0;
    width = 0;
    height = 0;
    format = 0;
    mips = 0;
    arraySize = 0;
    generation = nextGeneration;
  }
};

extern ID3D12CommandQueue* g_uploadQueue;
extern std::mutex g_textureMutex;
extern std::unordered_map<uintptr_t, CopiedTexture> g_copiedTextures;
extern std::atomic<uint32_t> g_copiedTextureCount;
extern std::unordered_map<uintptr_t, TextureOverrideArm> g_textureTargets;
extern std::unordered_map<uintptr_t, TextureOverrideArm> g_overriddenDescriptors;
extern std::atomic<uint32_t> g_overriddenCount;
extern std::atomic<uintptr_t> g_overriddenLow;
extern std::atomic<uintptr_t> g_overriddenHigh;
extern std::atomic<uint64_t> g_diagTextureRewrites;
extern std::atomic<uint64_t> g_diagTextureUnknown;
extern std::atomic<uint64_t> g_diagTextureWrites;
extern std::atomic<uint64_t> g_diagTextureCopies;
extern std::atomic<uint64_t> g_diagTextureViews;
// GetTickCount64 deadline set by a resource reload. Until it passes, a written slot is also published
// for SRV substitution, so a freshly re-created (streamed, tiled) engine texture does not show its
// unmapped zero tiles while the in-place write catches up with the engine's tile mappings.
extern std::atomic<uint64_t> g_substituteWindowUntil;
// Engine copies into a texture the mod has already written, dropped instead of racing them.
extern std::atomic<uint64_t> g_diagUploadsDropped;
extern std::atomic<uint64_t> g_diagUploadsPassed;

extern std::mutex g_tiledMutex;
extern std::unordered_map<uintptr_t, TiledTarget> g_tiledTargets;
extern std::atomic<uint32_t> g_tiledTargetCount;
// Bumped by a package rescan. Entries from an older generation are reset on the replay thread, so
// the table is never cleared underneath a pointer the replay thread is holding.
extern std::atomic<uint32_t> g_tiledGeneration;
extern std::atomic<uint64_t> g_diagTiledWrites;
extern std::atomic<uint64_t> g_diagTiledDirty;
extern std::atomic<uint64_t> g_diagTiledFailures;

// Frame-cost accounting, reported in the five-second diagnostic line.
//
// "The plugin drops frames" is not observable from the counters it used to print: they counted what
// was done, not what it cost. A timer around every draw would itself cost frames, so only the two
// paths that can actually block are measured: the GPU submissions (with their fence waits) and the
// textured-write path that drives them.
extern std::atomic<uint64_t> g_diagSubmitCount;  // GPU submissions the plugin made
extern std::atomic<uint64_t> g_diagSubmitWaitUs; // microseconds blocked on them
extern std::atomic<uint64_t> g_diagTiledWriteUs; // microseconds spent in EnsureTiledWrite

uint64_t NowMicros();

// The engine's own device, resolved through one of our resources (0 until a buffer exists).
uintptr_t D3D12Device();
bool IsTypelessFormat(uint32_t format);

constexpr uint32_t kMaxTextureSlices = 16;

HRESULT CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, uint64_t size,
                     D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out);
bool EnsureUploadQueue(ID3D12Device* device, std::string& error);

// One serialised upload/copy submission on the plugin's own queue.
//
// The plugin performs four kinds of GPU upload (DDS upload, in-place texture copy, mip-chain write,
// mip readback) and every one of them used to create a command allocator, a command list, a fence,
// an event and an upload buffer of its own. Those objects are reusable, and the allocations were the
// plugin's dominant cost inside a frame, so a session takes the shared executor for its lifetime and
// hands out the recyclable pieces.
//
// The executor lock is held until the session is submitted or destroyed, so a session must not be
// kept alive across a blocking wait on another thread.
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

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
bool SubmitAndWait(ID3D12Device* device, ID3D12GraphicsCommandList* list, const char* what,
                   std::string& error);


uint32_t CompressedBlockBytes(uint32_t format);
uint32_t ConcreteFormat(uint32_t format);
bool BuildReplacementViewDesc(const TextureOverrideArm& arm, D3D12_SHADER_RESOURCE_VIEW_DESC& view, std::string& error);
bool CopyReplacementIntoOriginal(ID3D12Resource* destination, ID3D12Resource* source, const D3D12_RESOURCE_DESC& desc, std::string& error);
bool ReadMipsInto(ID3D12Resource* resource, uint32_t mipCount, uint32_t layerCount, std::vector<MipData>& out, std::string& error);
// Returns the cached chain for this replacement, reading it back on a miss. `runtimeFormat` is the
// destination format, because a BC1/BC4 family slot needs the blocks re-encoded.
bool AcquireMipChain(uintptr_t replacement, uint32_t mipLevels, uint32_t layerCount,
                     uint32_t runtimeFormat, uint32_t exportFormat, MipChainPtr& out,
                     std::string& error);
// Reads the replacement's chain into the cache without using it. Called on the worker right after a
// DDS upload so the replay thread never pays for the readback: doing it lazily cost ~18-36ms per
// texture on the frame the weapon first appeared, which is the one remaining measured hitch.
bool PrimeMipChain(uintptr_t replacement, uint32_t mipLevels, uint32_t layerCount,
                   std::string& error);
bool WriteMipsFromBuffer(ID3D12Resource* destination, const D3D12_RESOURCE_DESC& desc, const TiledTarget& target, std::string& error);
bool IsBc1Family(uint32_t format);
bool CanAdaptFormat(uint32_t runtimeFormat, uint32_t exportFormat);
void AdaptMipFormat(std::vector<MipData>& mips, uint32_t runtimeFormat, uint32_t exportFormat);
bool EnsureTiledWrite(uintptr_t original, const TextureOverrideArm& arm, const D3D12_RESOURCE_DESC& desc, std::string& error);
// True when `destination` is a texture this plugin has already filled with the mod's pixels and the
// live description still matches what was written (a recycled address is refused).
bool ShouldDropEngineUpload(uintptr_t destination);
