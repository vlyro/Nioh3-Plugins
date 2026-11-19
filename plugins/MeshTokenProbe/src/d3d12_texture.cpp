#include "d3d12_texture.h"

#include <safetyhook.hpp>

#include "own_mesh.h"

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
  uint16_t mips = 0;
  uint16_t arraySize = 0;
};

constexpr uint32_t kMaxRecords = 4096;

SafetyHookInline g_hookCreateCommitted;
FnCreateCommittedResource g_origCreateCommitted = nullptr;
std::atomic<bool> g_installed{false};

TextureRecord g_textures[kMaxRecords];
std::atomic<uint32_t> g_textureCount{0};
std::atomic<uint32_t> g_textureTotal{0};   // every 2D creation, counted even past the cap
std::atomic<uint32_t> g_nonTextureTotal{0};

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
  record.mips = desc->mipLevels;
  record.arraySize = desc->depthOrArraySize;
  g_textureCount.store(index + 1, std::memory_order_release);

  // Announcing every texture would flood the log on a level load; the summary and the
  // full list (LogTextureInventory) are enough, this line only marks the interesting
  // first few so a live session can be matched against the load order.
  if (total < 40) {
    _MESSAGE("%s: texture #%u 0x%llX %llux%u fmt=%u mips=%u array=%u", kPluginName, total,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(record.resource)),
             static_cast<unsigned long long>(record.width), record.height, record.format,
             record.mips, record.arraySize);
  }
  return result;
}

}  // namespace

void MaybeInstallTextureInventory() {
  if (g_installed.load(std::memory_order_acquire)) return;
  const uintptr_t device = g_gfxDevice.load(std::memory_order_acquire);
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
    _MESSAGE("%s: tex %u | 0x%llX | %llux%u | fmt %u | mips %u | array %u", kPluginName, i,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(record.resource)),
             static_cast<unsigned long long>(record.width), record.height, record.format,
             record.mips, record.arraySize);
  }
}

bool TextureInventoryInstalled() {
  return g_hookCreateCommitted ? true : false;
}

void LogTextureInventorySummary() {
  _MESSAGE("%s: texture inventory - %u recorded, %u 2D created, %u other resources%s", kPluginName,
           g_textureCount.load(std::memory_order_acquire),
           g_textureTotal.load(std::memory_order_relaxed),
           g_nonTextureTotal.load(std::memory_order_relaxed),
           TextureInventoryInstalled() ? "" : " (hook not installed yet)");
}
