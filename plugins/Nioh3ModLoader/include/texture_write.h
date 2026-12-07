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

// One entry per engine texture the mod filled through the buffer path. Every mip the
// replacement has is kept: filling only mip 0 leaves the engine's own reduced mips in place,
// and the engine samples those at a distance.
struct TiledTarget {
  std::vector<MipData> mips;
  uint32_t sourceLevels = 0;
  uint32_t sourceLayers = 1;
  uintptr_t replacement = 0;
  uint32_t blockBytes = 0;
  uint32_t writes = 0;
  bool ready = false;
  bool failed = false;
  std::atomic<bool> dirty{true};
  uint32_t dirtyMips = 0;
  uint64_t nextWrite = 0;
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

extern std::mutex g_tiledMutex;
extern std::unordered_map<uintptr_t, TiledTarget> g_tiledTargets;
extern std::atomic<uint32_t> g_tiledTargetCount;
extern std::atomic<uint64_t> g_diagTiledWrites;
extern std::atomic<uint64_t> g_diagTiledDirty;
extern std::atomic<uint64_t> g_diagTiledFailures;

// The engine's own device, resolved through one of our resources (0 until a buffer exists).
uintptr_t D3D12Device();
bool IsTypelessFormat(uint32_t format);

constexpr uint32_t kMaxTextureSlices = 16;

HRESULT CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, uint64_t size,
                     D3D12_RESOURCE_STATES state, ComPtr<ID3D12Resource>& out);
bool EnsureUploadQueue(ID3D12Device* device, std::string& error);

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
bool SubmitAndWait(ID3D12Device* device, ID3D12GraphicsCommandList* list, const char* what,
                   std::string& error);


uint32_t CompressedBlockBytes(uint32_t format);
uint32_t ConcreteFormat(uint32_t format);
bool BuildReplacementViewDesc(const TextureOverrideArm& arm, D3D12_SHADER_RESOURCE_VIEW_DESC& view, std::string& error);
bool CopyReplacementIntoOriginal(ID3D12Resource* destination, ID3D12Resource* source, const D3D12_RESOURCE_DESC& desc, std::string& error);
bool ReadMipsInto(ID3D12Resource* resource, uint32_t mipCount, uint32_t layerCount, std::vector<MipData>& out, std::string& error);
bool WriteMipsFromBuffer(ID3D12Resource* destination, const D3D12_RESOURCE_DESC& desc, const TiledTarget& target, std::string& error);
bool IsBc1Family(uint32_t format);
bool CanAdaptFormat(uint32_t runtimeFormat, uint32_t exportFormat);
void AdaptMipFormat(std::vector<MipData>& mips, uint32_t runtimeFormat, uint32_t exportFormat);
bool EnsureTiledWrite(uintptr_t original, const TextureOverrideArm& arm, const D3D12_RESOURCE_DESC& desc, std::string& error);
