#include "descriptor_probe.h"

#include <d3d12.h>
#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <mutex>

#include "d3d12_texture.h"
#include "draw_table.h"
#include "mod_loader.h"
#include "root_signature_capture.h"
#include "texture_content.h"

namespace {

constexpr uintptr_t kVtableSetPipelineState = 0xC8;
constexpr uintptr_t kVtableDrawIndexed = 0x68;
constexpr uintptr_t kVtableSetDescriptorHeaps = 0xE0;
constexpr uintptr_t kVtableSetGraphicsRootDescriptorTable = 0x100;
constexpr uint32_t kMaxRootParameters = 64;

using FnSetPipelineState = void (*)(void* self, void* pipeline);
using FnDrawIndexed = void (*)(void* self, uint32_t count, uint32_t instances, uint32_t start,
                               int32_t baseVertex, uint32_t startInstance);
using FnSetDescriptorHeaps = void (*)(void* self, uint32_t count, void** heaps);
using FnSetGraphicsRootDescriptorTable = void (*)(void* self, uint32_t rootParameterIndex,
                                                  uint64_t baseDescriptor);

FnSetPipelineState g_origSetPipelineState = nullptr;
FnDrawIndexed g_origDrawIndexed = nullptr;
FnSetDescriptorHeaps g_origSetDescriptorHeaps = nullptr;
FnSetGraphicsRootDescriptorTable g_origSetGraphicsRootDescriptorTable = nullptr;
SafetyHookInline g_pipelineHook;
SafetyHookInline g_drawHook;
SafetyHookInline g_heapsHook;
SafetyHookInline g_tableHook;
uintptr_t g_pipelineTarget = 0;
uintptr_t g_drawTarget = 0;
uintptr_t g_heapsTarget = 0;
uintptr_t g_tableTarget = 0;
std::atomic<void*> g_observedVtable{nullptr};

struct HeapState {
  void* heap = nullptr;
  uint64_t gpuBase = 0;
  uintptr_t cpuBase = 0;
  uint32_t descriptors = 0;
  uint32_t increment = 0;
  bool resolved = false;
};

struct CommandListState {
  void* list = nullptr;
  HeapState heaps[4];
  uint32_t heapCount = 0;
  uint64_t tables[kMaxRootParameters] = {};
  uint64_t validTables = 0;
  void* pipeline = nullptr;
  std::shared_ptr<const PixelShaderLayout> pixelLayout;
};

thread_local CommandListState g_states[8];
thread_local bool g_captureArmed = false;
thread_local DrawTextureCaptureRequest g_armedRequest;

// Per slot outcome counters, dumped every ten seconds. "The texture is still the original" can
// mean three very different things (the override never ran, it was skipped, or it ran and was
// overwritten), and this line separates them without a per-draw log.
std::atomic<uint32_t> g_overrideApplied[16];
std::atomic<uint32_t> g_overrideSkipped[16];
std::atomic<uint32_t> g_overrideDraws{0};
std::atomic<uint64_t> g_overrideDumpTick{0};

struct PendingCapture {
  DrawTextureCaptureRequest request;
  bool completed = false;
  std::vector<void*> pipelines;
  uint64_t lastCapture = 0;
};

std::atomic<bool> g_capturePending{false};
std::atomic<bool> g_captureCompleted{false};
std::mutex g_captureMutex;
std::vector<PendingCapture> g_captureRequests;
std::vector<DrawBoundTexture> g_captured;
std::vector<std::string> g_captureSummaries;
std::atomic<uint64_t> g_drawCalls{0};
std::atomic<uint64_t> g_tableCalls{0};
std::atomic<uint64_t> g_heapCalls{0};
std::atomic<uint64_t> g_pipelineCalls{0};

CommandListState& StateFor(void* list) {
  for (auto& state : g_states) {
    if (state.list == list) return state;
  }
  for (auto& state : g_states) {
    if (state.list == nullptr) {
      state = CommandListState{};
      state.list = list;
      return state;
    }
  }
  g_states[0] = CommandListState{};
  g_states[0].list = list;
  return g_states[0];
}

bool ResolveHeap(HeapState& state) {
  if (state.resolved) return state.increment != 0;
  state.resolved = true;
  auto* heap = static_cast<ID3D12DescriptorHeap*>(state.heap);
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (heap == nullptr || device == nullptr) return false;
  const D3D12_DESCRIPTOR_HEAP_DESC desc = heap->GetDesc();
  if (desc.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || desc.NumDescriptors == 0) return false;
  state.descriptors = desc.NumDescriptors;
  state.cpuBase = heap->GetCPUDescriptorHandleForHeapStart().ptr;
  state.gpuBase = heap->GetGPUDescriptorHandleForHeapStart().ptr;
  state.increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  return state.increment != 0;
}

bool ResolveDescriptor(CommandListState& state, uint64_t gpuHandle, uintptr_t& cpuHandle,
                       uint32_t& heapIndex) {
  for (uint32_t i = 0; i < state.heapCount; ++i) {
    HeapState& heap = state.heaps[i];
    if (!ResolveHeap(heap)) continue;
    const uint64_t span = static_cast<uint64_t>(heap.descriptors) * heap.increment;
    if (gpuHandle < heap.gpuBase || gpuHandle >= heap.gpuBase + span) continue;
    const uint64_t offset = gpuHandle - heap.gpuBase;
    if (offset % heap.increment != 0) continue;
    cpuHandle = heap.cpuBase + static_cast<uintptr_t>(offset);
    heapIndex = static_cast<uint32_t>(offset / heap.increment);
    return true;
  }
  return false;
}

uint32_t AssetHashForResource(uintptr_t) { return 0; }

void CaptureDraw(void* list) {
  std::vector<DrawBoundTexture> captured;
  uint32_t missing = 0;
  size_t mapped = 0;
  uint32_t reflected = 0;
  bool known = false;
  bool complete = false;
  void* pipeline = nullptr;
  try {
    CommandListState& state = StateFor(list);
    pipeline = state.pipeline;
    const auto layout = state.pixelLayout;
    if (layout != nullptr) {
      known = layout->known;
      complete = layout->complete;
      reflected = layout->reflectedSrvCount;
      mapped = layout->bindings.size();
    }
    if (layout != nullptr && layout->known) {
      for (const PixelSrvBinding& binding : layout->bindings) {
        if (binding.rootParameter >= kMaxRootParameters ||
            (state.validTables & (1ull << binding.rootParameter)) == 0) {
          ++missing;
          continue;
        }
        uintptr_t cpuBase = 0;
        uint32_t heapIndex = 0;
        if (!ResolveDescriptor(state, state.tables[binding.rootParameter], cpuBase, heapIndex)) {
          ++missing;
          continue;
        }
        HeapState* boundHeap = nullptr;
        for (auto& heap : state.heaps) {
          if (heap.resolved && heap.increment != 0 && cpuBase >= heap.cpuBase &&
              cpuBase < heap.cpuBase + static_cast<uintptr_t>(heap.descriptors) * heap.increment) {
            boundHeap = &heap;
            break;
          }
        }
        if (boundHeap == nullptr) {
          ++missing;
          continue;
        }
        const uint64_t absoluteIndex = static_cast<uint64_t>(heapIndex) + binding.descriptorOffset;
        if (absoluteIndex >= boundHeap->descriptors) {
          ++missing;
          continue;
        }
        const uintptr_t descriptor =
            cpuBase + static_cast<uintptr_t>(binding.descriptorOffset) * boundHeap->increment;
        const uintptr_t resource = FindShaderResourceViewResource(descriptor);
        if (resource == 0) {
          ++missing;
          continue;
        }
        const auto found = std::find_if(captured.begin(), captured.end(), [resource](const DrawBoundTexture& item) {
          return item.resource == resource;
        });
        if (found != captured.end()) continue;
        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        FindShaderResourceViewDesc(descriptor, &view);
        DrawBoundTexture texture;
        texture.rootParameter = binding.rootParameter;
        texture.descriptorIndex = static_cast<uint32_t>(absoluteIndex);
        texture.shaderRegister = binding.shaderRegister;
        texture.registerSpace = binding.registerSpace;
        texture.assetHash = AssetHashForResource(resource);
        texture.format = view.Format;
        texture.resource = resource;
        texture.descriptor = descriptor;
        texture.cube = view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBE ||
                       view.ViewDimension == D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
        texture.drawCount = g_armedRequest.count;
        texture.drawStart = g_armedRequest.start;
        texture.drawVb = g_armedRequest.vb;
        texture.drawIb = g_armedRequest.ib;
        texture.modelPart = g_armedRequest.modelPart;
        texture.pipeline = reinterpret_cast<uintptr_t>(pipeline);
        texture.psHash = layout != nullptr ? layout->pixelShaderHash : 0;
        texture.resourceName = binding.resourceName;
        texture.pixelShaderExact = true;
        captured.push_back(texture);
      }
    }
  } catch (...) {
    known = false;
    complete = false;
    captured.clear();
  }
  char summary[384] = {};
  std::snprintf(summary, sizeof(summary),
                "draw=%u:%u part=%u filter=pixel_shader_reflection pso=0x%llX known=%d complete=%d "
                "reflected=%u mapped=%zu captured=%zu missing=%u",
                g_armedRequest.count, g_armedRequest.start, g_armedRequest.modelPart,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pipeline)), known ? 1 : 0,
                complete ? 1 : 0, reflected, mapped, captured.size(), missing);
  {
    std::lock_guard lock(g_captureMutex);
    PendingCapture* matched = nullptr;
    for (auto& pending : g_captureRequests) {
      const auto& request = pending.request;
      if (request.count == g_armedRequest.count && request.start == g_armedRequest.start &&
          (request.vb == 0 || request.vb == g_armedRequest.vb) &&
          (request.ib == 0 || request.ib == g_armedRequest.ib)) {
        matched = &pending;
        break;
      }
    }
    const uint64_t now = GetTickCount64();
    bool newCapture = true;
    if (matched != nullptr) {
      if (matched->request.collectVariants) {
        if (std::find(matched->pipelines.begin(), matched->pipelines.end(), pipeline) !=
            matched->pipelines.end()) {
          newCapture = false;
        } else {
          matched->pipelines.push_back(pipeline);
          matched->lastCapture = now;
          if (matched->pipelines.size() >= 8) matched->completed = true;
        }
      } else {
        matched->completed = true;
      }
    }
    if (newCapture) {
      for (const DrawBoundTexture& texture : captured) {
        const auto found = std::find_if(g_captured.begin(), g_captured.end(), [&](const DrawBoundTexture& item) {
          return item.resource == texture.resource && item.shaderRegister == texture.shaderRegister &&
                 item.registerSpace == texture.registerSpace && item.modelPart == texture.modelPart &&
                 item.pipeline == texture.pipeline;
        });
        if (found == g_captured.end()) g_captured.push_back(texture);
      }
      g_captureSummaries.push_back(summary);
    }
    bool allComplete = true;
    for (auto& pending : g_captureRequests) {
      bool done = pending.completed;
      if (pending.request.collectVariants && !done && !pending.pipelines.empty() &&
          now - pending.lastCapture >= 250) {
        done = true;
      }
      allComplete = allComplete && done;
    }
    g_capturePending.store(!allComplete, std::memory_order_release);
    g_captureCompleted.store(allComplete, std::memory_order_release);
  }
}

// A layer of indirection the plugin cannot use: D3D12 lets only one shader-visible heap of each
// type be bound, so binding a second CBV/SRV/UAV heap would invalidate every table the engine
// bound from its own heap. Overriding therefore has to happen inside the engine's heap (see
// ApplyDrawTextureOverrides) and the fix belongs where the engine's views are created or copied.

void ApplyDrawTextureOverrides(void* list) {
  TextureOverrideArm arms[16];
  const uint32_t armed = ArmedTextureOverrides(arms, 16);
  if (armed == 0) return;
  g_overrideDraws.fetch_add(1, std::memory_order_relaxed);
  const uint64_t dumpNow = GetTickCount64();
  if (dumpNow - g_overrideDumpTick.load(std::memory_order_relaxed) >= 10000) {
    g_overrideDumpTick.store(dumpNow, std::memory_order_relaxed);
    char text[512] = {};
    size_t used = 0;
    for (uint32_t slot = 0; slot < 16; ++slot) {
      const uint32_t applied = g_overrideApplied[slot].load(std::memory_order_relaxed);
      const uint32_t skipped = g_overrideSkipped[slot].load(std::memory_order_relaxed);
      if (applied == 0 && skipped == 0) continue;
      const int written = std::snprintf(text + used, sizeof(text) - used, " t%u=%u/%u", slot,
                                        applied, skipped);
      if (written <= 0 || used + static_cast<size_t>(written) >= sizeof(text)) break;
      used += static_cast<size_t>(written);
    }
    _MESSAGE("%s: texture override stats (applied/skipped):%s draws=%llu", kPluginName,
             used > 0 ? text : " none",
             static_cast<unsigned long long>(g_overrideDraws.load(std::memory_order_relaxed)));
  }
  try {
    CommandListState& state = StateFor(list);
    const auto layout = state.pixelLayout;
    if (layout == nullptr || !layout->known) return;
    for (uint32_t i = 0; i < armed; ++i) {
      if (arms[i].psHash != 0 && layout->pixelShaderHash != arms[i].psHash) continue;
      const uint32_t slotIndex = arms[i].shaderRegister < 16 ? arms[i].shaderRegister : 15;
      const PixelSrvBinding* binding = nullptr;
      for (const auto& candidate : layout->bindings) {
        if (candidate.shaderRegister == arms[i].shaderRegister &&
            candidate.registerSpace == arms[i].registerSpace) {
          binding = &candidate;
          break;
        }
      }
      if (binding == nullptr || binding->rootParameter >= kMaxRootParameters) continue;
      if ((state.validTables & (1ull << binding->rootParameter)) == 0) continue;
      uintptr_t cpuBase = 0;
      uint32_t heapIndex = 0;
      if (!ResolveDescriptor(state, state.tables[binding->rootParameter], cpuBase, heapIndex)) {
        continue;
      }
      HeapState* boundHeap = nullptr;
      for (auto& heap : state.heaps) {
        if (heap.resolved && heap.increment != 0 && cpuBase >= heap.cpuBase &&
            cpuBase < heap.cpuBase + static_cast<uintptr_t>(heap.descriptors) * heap.increment) {
          boundHeap = &heap;
          break;
        }
      }
      if (boundHeap == nullptr) continue;
      if (static_cast<uint64_t>(heapIndex) + binding->descriptorOffset >= boundHeap->descriptors) {
        continue;
      }
      const uintptr_t descriptor =
          cpuBase + static_cast<uintptr_t>(binding->descriptorOffset) * boundHeap->increment;
      const uintptr_t original = FindShaderResourceViewResource(descriptor);
      std::string error;
      if (!ApplyTextureOverride(arms[i], descriptor, original, error)) {
        g_overrideSkipped[slotIndex].fetch_add(1, std::memory_order_relaxed);
        static uint64_t reported = 0;
        if (reported++ < 8) {
          _MESSAGE("%s: texture override skipped ps=t%u: %s", kPluginName,
                   arms[i].shaderRegister, error.c_str());
        }
      } else {
        g_overrideApplied[slotIndex].fetch_add(1, std::memory_order_relaxed);
        static uint64_t applied = 0;
        if (applied++ < 8) {
          _MESSAGE("%s: texture override applied ps=t%u descriptor=0x%llX", kPluginName,
                   arms[i].shaderRegister, static_cast<unsigned long long>(descriptor));
        }
      }
    }
  } catch (...) {
  }
}

void HookSetPipelineState(void* self, void* pipeline) {
  g_pipelineCalls.fetch_add(1, std::memory_order_relaxed);
  try {
    CommandListState& state = StateFor(self);
    if (state.pipeline != pipeline) {
      auto layout = FindPixelShaderLayout(pipeline);
      const void* previousRoot = state.pixelLayout != nullptr ? state.pixelLayout->rootSignature : nullptr;
      const void* nextRoot = layout != nullptr ? layout->rootSignature : nullptr;
      if (previousRoot != nextRoot) state.validTables = 0;
      state.pipeline = pipeline;
      state.pixelLayout = std::move(layout);
    }
  } catch (...) {
  }
  if (g_origSetPipelineState != nullptr) g_origSetPipelineState(self, pipeline);
}

void HookDrawIndexed(void* self, uint32_t count, uint32_t instances, uint32_t start,
                     int32_t baseVertex, uint32_t startInstance) {
  g_drawCalls.fetch_add(1, std::memory_order_relaxed);
  const bool capturing = g_captureArmed;
  if (capturing) {
    g_captureArmed = false;
    CaptureDraw(self);
  }
  if (!capturing) ApplyDrawTextureOverrides(self);
  if (g_origDrawIndexed != nullptr) {
    g_origDrawIndexed(self, count, instances, start, baseVertex, startInstance);
  }
}

void HookSetDescriptorHeaps(void* self, uint32_t count, void** heaps) {
  g_heapCalls.fetch_add(1, std::memory_order_relaxed);
  try {
    CommandListState& state = StateFor(self);
    state.heapCount = std::min<uint32_t>(count, 4);
    for (uint32_t i = 0; i < state.heapCount; ++i) {
      state.heaps[i] = HeapState{};
      state.heaps[i].heap = heaps != nullptr ? heaps[i] : nullptr;
    }
  } catch (...) {
  }
  if (g_origSetDescriptorHeaps != nullptr) g_origSetDescriptorHeaps(self, count, heaps);
}

void HookSetGraphicsRootDescriptorTable(void* self, uint32_t rootParameterIndex,
                                        uint64_t baseDescriptor) {
  g_tableCalls.fetch_add(1, std::memory_order_relaxed);
  try {
    if (rootParameterIndex < kMaxRootParameters) {
      CommandListState& state = StateFor(self);
      state.tables[rootParameterIndex] = baseDescriptor;
      state.validTables |= 1ull << rootParameterIndex;
    }
  } catch (...) {
  }
  if (g_origSetGraphicsRootDescriptorTable != nullptr) {
    g_origSetGraphicsRootDescriptorTable(self, rootParameterIndex, baseDescriptor);
  }
}

}  // namespace

void ObserveDrawBindingCommandList(void* commandList) {
  if (commandList == nullptr) return;
  try {
    void* vtable = nullptr;
    std::memcpy(&vtable, commandList, sizeof(vtable));
    if (vtable != nullptr) g_observedVtable.store(vtable, std::memory_order_release);
  } catch (...) {
  }
}

void InstallDrawBindingHooks() {
  void** vtable = static_cast<void**>(g_observedVtable.load(std::memory_order_acquire));
  if (vtable == nullptr) return;
  try {
    if (g_pipelineTarget == 0) {
      void* target = vtable[kVtableSetPipelineState / sizeof(void*)];
      if (target != nullptr) {
        auto hook = safetyhook::create_inline(target, reinterpret_cast<void*>(&HookSetPipelineState));
        if (hook) {
          g_origSetPipelineState = reinterpret_cast<FnSetPipelineState>(hook.trampoline().address());
          g_pipelineHook = std::move(hook);
          g_pipelineTarget = reinterpret_cast<uintptr_t>(target);
        }
      }
    }
    if (g_drawTarget == 0) {
      void* target = vtable[kVtableDrawIndexed / sizeof(void*)];
      if (target != nullptr) {
        auto hook = safetyhook::create_inline(target, reinterpret_cast<void*>(&HookDrawIndexed));
        if (hook) {
          g_origDrawIndexed = reinterpret_cast<FnDrawIndexed>(hook.trampoline().address());
          g_drawHook = std::move(hook);
          g_drawTarget = reinterpret_cast<uintptr_t>(target);
        }
      }
    }
    if (g_heapsTarget == 0) {
      void* target = vtable[kVtableSetDescriptorHeaps / sizeof(void*)];
      if (target != nullptr) {
        auto hook = safetyhook::create_inline(target, reinterpret_cast<void*>(&HookSetDescriptorHeaps));
        if (hook) {
          g_origSetDescriptorHeaps = reinterpret_cast<FnSetDescriptorHeaps>(hook.trampoline().address());
          g_heapsHook = std::move(hook);
          g_heapsTarget = reinterpret_cast<uintptr_t>(target);
        }
      }
    }
    if (g_tableTarget == 0) {
      void* target = vtable[kVtableSetGraphicsRootDescriptorTable / sizeof(void*)];
      if (target != nullptr) {
        auto hook = safetyhook::create_inline(
            target, reinterpret_cast<void*>(&HookSetGraphicsRootDescriptorTable));
        if (hook) {
          g_origSetGraphicsRootDescriptorTable =
              reinterpret_cast<FnSetGraphicsRootDescriptorTable>(hook.trampoline().address());
          g_tableHook = std::move(hook);
          g_tableTarget = reinterpret_cast<uintptr_t>(target);
        }
      }
    }
    if (g_pipelineTarget != 0 && g_drawTarget != 0 && g_heapsTarget != 0 && g_tableTarget != 0) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        _MESSAGE("%s: draw texture capture hooks live: pso=%p draw=%p heaps=%p tables=%p", kPluginName,
                 reinterpret_cast<void*>(g_pipelineTarget), reinterpret_cast<void*>(g_drawTarget),
                 reinterpret_cast<void*>(g_heapsTarget), reinterpret_cast<void*>(g_tableTarget));
      }
    }
  } catch (...) {
  }
}

void RequestDrawTextureCaptures(const std::vector<DrawTextureCaptureRequest>& requests) {
  std::lock_guard lock(g_captureMutex);
  g_captureRequests.clear();
  g_captured.clear();
  g_captureSummaries.clear();
  for (const DrawTextureCaptureRequest& request : requests) {
    if (request.count == 0) continue;
    const auto duplicate = std::find_if(g_captureRequests.begin(), g_captureRequests.end(),
                                        [&](const PendingCapture& existing) {
      return existing.request.count == request.count && existing.request.start == request.start &&
             existing.request.vb == request.vb && existing.request.ib == request.ib;
    });
    if (duplicate == g_captureRequests.end()) g_captureRequests.push_back({request, false});
  }
  const bool empty = g_captureRequests.empty();
  g_capturePending.store(!empty, std::memory_order_release);
  g_captureCompleted.store(empty, std::memory_order_release);
}

void RequestDrawTextureCapture(uint32_t count, uint32_t start, uintptr_t vb, uintptr_t ib) {
  RequestDrawTextureCaptures({{count, start, vb, ib, UINT32_MAX}});
}

void ArmDrawTextureCapture(const DrawSample& sample, uint32_t count, uint32_t start) {
  if (!sample.ok || !g_capturePending.load(std::memory_order_acquire)) return;
  for (const auto& pending : g_captureRequests) {
    const auto& request = pending.request;
    if (!pending.completed && request.count == count && request.start == start &&
        (request.vb == 0 || request.vb == sample.vb0) &&
        (request.ib == 0 || request.ib == sample.ib)) {
      g_armedRequest = request;
      g_captureArmed = true;
      return;
    }
  }
}

void DisarmDrawTextureCapture() {
  g_captureArmed = false;
}

bool WaitDrawTextureCapture(uint32_t timeoutMs) {
  const uint64_t deadline = GetTickCount64() + timeoutMs;
  while (GetTickCount64() < deadline) {
    if (g_captureCompleted.load(std::memory_order_acquire)) return true;
    Sleep(5);
  }
  g_capturePending.store(false, std::memory_order_release);
  return g_captureCompleted.load(std::memory_order_acquire);
}

std::vector<DrawBoundTexture> CapturedDrawTextures() {
  std::lock_guard lock(g_captureMutex);
  return g_captured;
}

std::string DrawTextureCaptureSummary() {
  std::lock_guard lock(g_captureMutex);
  std::string result;
  for (const std::string& summary : g_captureSummaries) {
    if (!result.empty()) result += " | ";
    result += summary;
  }
  return result;
}

void PatchDescriptorProbe(void**, uintptr_t, uintptr_t) {}

void LogDescriptorProbe() {
  _MESSAGE("%s: draw texture capture: %llu draws, %llu PSO binds, %llu tables, %llu heap binds",
           kPluginName, static_cast<unsigned long long>(g_drawCalls.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_pipelineCalls.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tableCalls.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_heapCalls.load(std::memory_order_relaxed)));
  LogRootSignatureCapture();
}
