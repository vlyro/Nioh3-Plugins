#include "d3d12_texture.h"
#include "root_signature_capture.h"
#include "texture_content.h"

#include <safetyhook.hpp>

namespace {

// ID3D12Device vtable index for CreateCommittedResource. Slots before it:
// IUnknown 3, ID3D12Object 4, then GetNodeCount, CreateCommandQueue,
// CreateCommandAllocator, CreateGraphicsPipelineState, CreateComputePipelineState,
// CreateCommandList, CheckFeatureSupport, CreateDescriptorHeap,
// GetDescriptorHandleIncrementSize, CreateRootSignature, CreateConstantBufferView,
// CreateShaderResourceView, CreateUnorderedAccessView, CreateRenderTargetView,
// CreateDepthStencilView, CreateSampler, CopyDescriptors, CopyDescriptorsSimple,
// GetResourceAllocationInfo, GetCustomHeapProperties -> CreateCommittedResource.
constexpr uintptr_t kVtableCreateCommittedResource = 0xD8;

// D3D12_RESOURCE_DIMENSION
constexpr uint32_t kDimensionTexture1D = 2;
constexpr uint32_t kDimensionTexture2D = 3;

// A mirror of D3D12_RESOURCE_DESC, declared here so the plugin does not have to link
// against d3d12.lib just to read a struct.
struct ResourceDesc {
  uint32_t dimension;  // +00
  uint32_t reserved;   // +04 padding
  uint64_t alignment;  // +08
  uint64_t width;      // +10
  uint32_t height;     // +18
  uint16_t depthOrArraySize;  // +1C
  uint16_t mipLevels;         // +1E
  uint32_t format;            // +20
  uint32_t sampleCount;       // +24
  uint32_t sampleQuality;     // +28
  uint32_t layout;            // +2C
  uint32_t flags;             // +30
};

using FnCreateCommittedResource = long (*)(void* self, const void* heapProperties,
                                          uint32_t heapFlags, const ResourceDesc* desc,
                                          uint32_t initialState, const void* optimizedClearValue,
                                          const void* iid, void** resource);

struct TextureRecord {
  void* resource = nullptr;
  uint64_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t layout = 0;
  uint16_t mips = 0;
  uint16_t arraySize = 0;
  uint32_t heapType = 0;  // D3D12_HEAP_TYPE: 1 = DEFAULT, 2 = UPLOAD, 3 = READBACK
  uint64_t tick = 0;      // GetTickCount64 at creation, for pairing with asset loads
  uint32_t assetHint = 0; // asset hash of the file opened just before this texture was made
};

constexpr uint32_t kMaxRecords = 4096;

SafetyHookInline g_hookCreateCommitted;
FnCreateCommittedResource g_origCreateCommitted = nullptr;
std::atomic<bool> g_installed{false};

TextureRecord g_textures[kMaxRecords];
std::atomic<uint32_t> g_textureCount{0};
std::atomic<uint32_t> g_textureTotal{0};   // every 2D creation, counted even past the cap
std::atomic<uint32_t> g_nonTextureTotal{0};
// The real ID3D12Device, resolved from the replay thread's command list. Not the pointer
// the buffer factory passes: that is the engine's own wrapper and holds no D3D12 object.
std::atomic<uintptr_t> g_d3dDevice{0};

long HookCreateCommittedResource(void* self, const void* heapProperties, uint32_t heapFlags,
                                 const ResourceDesc* desc, uint32_t initialState,
                                 const void* optimizedClearValue, const void* iid, void** resource) {
  const long result = g_origCreateCommitted(self, heapProperties, heapFlags, desc, initialState,
                                            optimizedClearValue, iid, resource);
  if (result < 0 || desc == nullptr || resource == nullptr) return result;
  if (desc->dimension != kDimensionTexture2D && desc->dimension != kDimensionTexture1D) {
    g_nonTextureTotal.fetch_add(1, std::memory_order_relaxed);
    return result;
  }

  const uint32_t total = g_textureTotal.fetch_add(1, std::memory_order_relaxed);
  const uint32_t index = g_textureCount.load(std::memory_order_relaxed);
  if (index >= kMaxRecords) return result;

  TextureRecord& record = g_textures[index];
  record.resource = *resource;
  record.width = desc->width;
  record.height = desc->height;
  record.format = desc->format;
  record.layout = desc->layout;
  record.mips = desc->mipLevels;
  record.arraySize = desc->depthOrArraySize;
  // D3D12_HEAP_PROPERTIES::Type: 1 = DEFAULT, 2 = UPLOAD, 3 = READBACK. A UPLOAD-heap
  // texture is written by the CPU and never uploaded with CopyTextureRegion, so the copy
  // hook can never see it - it has to be read back directly.
  record.heapType = heapProperties != nullptr ? *static_cast<const uint32_t*>(heapProperties) : 0;
  record.tick = GetTickCount64();
  // Which asset file was opened right before this texture was created. That is the only
  // place the hash is still visible: the registration table holds type handlers, and the
  // uploaded bytes did not match the exported .dds.
  record.assetHint = 0;
  g_textureCount.store(index + 1, std::memory_order_release);

  // Announcing every texture would flood the log on a level load; the summary and the
  // full list (LogTextureInventory) are enough, this line only marks the interesting
  // first few so a live session can be matched against the load order.
  if (total < 40) {
    _MESSAGE("%s: texture #%u 0x%llX %llux%u fmt=%u mips=%u array=%u", kPluginName, total,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(record.resource)),
             static_cast<unsigned long long>(record.width), record.height, record.format,
             record.mips, record.arraySize);
    if (record.assetHint != 0) {
      _MESSAGE("%s: texture #%u belongs to asset 0x%08X", kPluginName, total, record.assetHint);
    }
  }
  return result;
}

}  // namespace

void ObserveResource(void* resource) {
  if (resource == nullptr) return;
  if (g_installed.load(std::memory_order_acquire)) return;

  struct Guid {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
  };
  // IID_ID3D12Device {189819f1-1db6-4b57-be54-1821339b85f7}
  const Guid kIidD3D12Device = {0x189819F1, 0x1DB6, 0x4B57,
                                {0xBE, 0x54, 0x18, 0x21, 0x33, 0x9B, 0x85, 0xF7}};
  using FnGetDevice = long (*)(void* self, const Guid* iid, void** device);

  try {
    void* vtable = nullptr;
    std::memcpy(&vtable, resource, sizeof(vtable));
    FnGetDevice getDevice = nullptr;
    if (vtable != nullptr) {
      std::memcpy(&getDevice, static_cast<const uint8_t*>(vtable) + kVtableGetDevice,
                  sizeof(getDevice));
    }
    if (getDevice == nullptr) return;

    void* device = nullptr;
    const long result = getDevice(resource, &kIidD3D12Device, &device);
    if (result < 0 || device == nullptr) {
      _MESSAGE("%s: texture inventory - GetDevice failed (hr=0x%08lX)", kPluginName,
               static_cast<unsigned long>(result));
      return;
    }
    _MESSAGE("%s: texture inventory - resource=0x%llX device=0x%llX", kPluginName,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resource)),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(device)));
    SetD3D12Device(reinterpret_cast<uintptr_t>(device));
    MaybeInstallTextureInventory();
  } catch (...) {
  }
}

void MaybeInstallTextureInventory() {
  if (g_installed.load(std::memory_order_acquire)) return;
  const uintptr_t device = g_d3dDevice.load(std::memory_order_acquire);
  if (device == 0) return;
  if (!g_installed.exchange(true, std::memory_order_acq_rel)) {
    try {
      // The vtable entry is the real implementation (D3D12Core.dll); hooking the function
      // itself covers every device in the process, which is what we want here.
      void* vtable = nullptr;
      std::memcpy(&vtable, reinterpret_cast<const void*>(device), sizeof(vtable));
      void* target = nullptr;
      if (vtable != nullptr) {
        std::memcpy(&target, static_cast<const uint8_t*>(vtable) + kVtableCreateCommittedResource,
                    sizeof(target));
      }
      if (target == nullptr) {
        _MESSAGE("%s: texture inventory - no CreateCommittedResource in the device vtable",
                 kPluginName);
        return;
      }
      _MESSAGE("%s: texture inventory - device=0x%llX CreateCommittedResource=%p", kPluginName,
               static_cast<unsigned long long>(device), target);
      g_hookCreateCommitted = safetyhook::create_inline(
          target, reinterpret_cast<void*>(&HookCreateCommittedResource));
      if (g_hookCreateCommitted) {
        g_origCreateCommitted =
            reinterpret_cast<FnCreateCommittedResource>(g_hookCreateCommitted.trampoline().address());
      } else {
        _MESSAGE("%s: texture inventory - hook creation failed", kPluginName);
      }
    } catch (const std::exception& exception) {
      _MESSAGE("%s: texture inventory failed: %s", kPluginName, exception.what());
    } catch (...) {
      _MESSAGE("%s: texture inventory failed: unknown exception", kPluginName);
    }
  }
}

void LogTextureInventory() {
  const uint32_t count = g_textureCount.load(std::memory_order_acquire);
  _MESSAGE("%s: texture inventory - %u 2D textures recorded, %u created in total, "
           "%u non-texture resources",
           kPluginName, count, g_textureTotal.load(std::memory_order_relaxed),
           g_nonTextureTotal.load(std::memory_order_relaxed));
  for (uint32_t i = 0; i < count; ++i) {
    const TextureRecord& record = g_textures[i];
    if (record.assetHint != 0) {
      _MESSAGE("%s: tex %u | 0x%llX | %llux%u | fmt %u | mips %u | array %u | asset 0x%08X",
               kPluginName, i,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(record.resource)),
               static_cast<unsigned long long>(record.width), record.height, record.format,
               record.mips, record.arraySize, record.assetHint);
    } else {
      _MESSAGE("%s: tex %u | 0x%llX | %llux%u | fmt %u | mips %u | array %u", kPluginName, i,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(record.resource)),
               static_cast<unsigned long long>(record.width), record.height, record.format,
               record.mips, record.arraySize);
    }
  }
}

void RecordTextureResource(void* resource, const void* resourceDesc, uint32_t heapType,
                           uintptr_t resourceSlot) {
  if (resource == nullptr || resourceDesc == nullptr) return;
  const auto* desc = static_cast<const ResourceDesc*>(resourceDesc);
  if (desc->dimension != kDimensionTexture2D && desc->dimension != kDimensionTexture1D) return;
  const uint32_t index = g_textureCount.load(std::memory_order_relaxed);
  if (index >= kMaxRecords) return;
  TextureRecord& record = g_textures[index];
  record.resource = resource;
  record.width = desc->width;
  record.height = desc->height;
  record.format = desc->format;
  record.layout = desc->layout;
  record.mips = desc->mipLevels;
  record.arraySize = desc->depthOrArraySize;
  record.heapType = heapType;
  record.tick = GetTickCount64();
  g_textureCount.store(index + 1, std::memory_order_release);
  if (heapType == 4) {
    // The game creates hundreds of these while it streams; the first ones are enough to see that the
    // inventory works, and the rest only push the useful lines out of the log.
    static std::atomic<uint32_t> reservedLogged{0};
    if (reservedLogged.fetch_add(1, std::memory_order_relaxed) < 24) {
      _MESSAGE("%s: reserved texture 0x%llX slot=0x%llX | %llux%u fmt=%u mips=%u array=%u",
               kPluginName, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resource)),
               static_cast<unsigned long long>(resourceSlot),
               static_cast<unsigned long long>(record.width), record.height, record.format,
               record.mips, record.arraySize);
    }
  }
}

bool TextureInventoryInstalled() {
  return g_hookCreateCommitted ? true : false;
}

bool IsKnownTexture(uintptr_t resource, uint32_t* width, uint32_t* height, uint32_t* mips,
                    uint32_t* format) {
  if (resource == 0) return false;
  const uint32_t count = g_textureCount.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    const TextureRecord& record = g_textures[i];
    if (reinterpret_cast<uintptr_t>(record.resource) != resource) continue;
    if (width) *width = static_cast<uint32_t>(record.width);
    if (height) *height = record.height;
    if (mips) *mips = record.mips;
    if (format) *format = record.format;
    return true;
  }
  return false;
}

void SetD3D12Device(uintptr_t device) {
  if (device != 0) {
    g_d3dDevice.store(device, std::memory_order_release);
    InstallResourceConstructorHooks(reinterpret_cast<ID3D12Device*>(device));
    InstallRootSignatureCaptureHooks(reinterpret_cast<void*>(device));
  }
}

uintptr_t D3D12Device() {
  return g_d3dDevice.load(std::memory_order_acquire);
}

uint32_t TextureInventoryCount() {
  return g_textureCount.load(std::memory_order_acquire);
}

bool GetTextureResource(uint32_t index, uintptr_t* resource) {
  if (resource == nullptr || index >= g_textureCount.load(std::memory_order_acquire)) return false;
  *resource = reinterpret_cast<uintptr_t>(g_textures[index].resource);
  return true;
}

bool GetTextureInfo(uint32_t index, TextureInfo* info) {
  if (info == nullptr || index >= g_textureCount.load(std::memory_order_acquire)) return false;
  const TextureRecord& record = g_textures[index];
  info->resource = reinterpret_cast<uintptr_t>(record.resource);
  info->width = static_cast<uint32_t>(record.width);
  info->height = record.height;
  info->mips = record.mips;
  info->format = record.format;
  info->layout = record.layout;
  info->arraySize = record.arraySize;
  info->heapType = record.heapType;
  info->tick = record.tick;
  info->assetHint = record.assetHint;
  return true;
}

bool GetTextureInfoForResource(uintptr_t resource, TextureInfo* info) {
  if (info == nullptr || resource == 0) return false;
  const uint32_t count = g_textureCount.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    if (!GetTextureInfo(i, info)) continue;
    if (info->resource == resource) return true;
  }
  return false;
}

void LogTextureInventorySummary() {
  _MESSAGE("%s: texture inventory - %u recorded, %u 2D created, %u other resources%s", kPluginName,
           g_textureCount.load(std::memory_order_acquire),
           g_textureTotal.load(std::memory_order_relaxed),
           g_nonTextureTotal.load(std::memory_order_relaxed),
           TextureInventoryInstalled() ? "" : " (hook not installed yet)");
}
