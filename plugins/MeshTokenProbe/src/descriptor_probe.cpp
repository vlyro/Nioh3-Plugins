#include "descriptor_probe.h"

#include "d3d12_texture.h"

namespace {

// ID3D12GraphicsCommandList
constexpr uintptr_t kVtableSetDescriptorHeaps = 0xE0;
constexpr uintptr_t kVtableSetGraphicsRootDescriptorTable = 0x100;

// ID3D12DescriptorHeap
constexpr uintptr_t kVtableHeapGetDesc = 0x40;
constexpr uintptr_t kVtableHeapCpuStart = 0x48;
constexpr uintptr_t kVtableHeapGpuStart = 0x50;

// ID3D12Device
constexpr uintptr_t kVtableGetIncrementSize = 0x78;

constexpr uint32_t kDescriptorHeapTypeCbvSrvUav = 0;

using FnSetDescriptorHeaps = void (*)(void* self, uint32_t count, void** heaps);
using FnSetGraphicsRootDescriptorTable = void (*)(void* self, uint32_t rootParameterIndex,
                                                  uint64_t baseDescriptor);
using FnHeapGetDesc = void (*)(void* self, void* desc);
using FnHeapGetHandleStart = uint64_t (*)(void* self);
using FnGetIncrementSize = uint32_t (*)(void* self, uint32_t heapType);

FnSetDescriptorHeaps g_origSetDescriptorHeaps = nullptr;
FnSetGraphicsRootDescriptorTable g_origSetGraphicsRootDescriptorTable = nullptr;

std::atomic<uint32_t> g_setHeapsCalls{0};
std::atomic<uint32_t> g_setTableCalls{0};
std::atomic<uint32_t> g_resolvedDescriptors{0};
std::atomic<uint32_t> g_matches{0};
std::atomic<uint32_t> g_matchesLogged{0};
std::atomic<bool> g_patched{false};

// The heaps a command list was told to bind. A GPU handle is only an offset into one of
// them, so resolving a table starts here.
constexpr uint32_t kMaxHeaps = 4;
std::atomic<void*> g_heaps[kMaxHeaps];
std::atomic<uint32_t> g_heapCount{0};

struct HeapInfo {
  void* heap = nullptr;
  uint64_t gpuBase = 0;
  uintptr_t cpuBase = 0;
  uint32_t descriptors = 0;
  uint32_t increment = 0;
};
HeapInfo g_heapInfo[kMaxHeaps];

// D3D12_DESCRIPTOR_HEAP_DESC is { Type, NumDescriptors, Flags, NodeMask } = 16 bytes.
struct HeapDesc {
  uint32_t type;
  uint32_t numDescriptors;
  uint32_t flags;
  uint32_t nodeMask;
};

uint32_t DescriptorIncrement() {
  const uintptr_t device = D3D12Device();
  if (device == 0) return 0;
  void** vtable = nullptr;
  std::memcpy(&vtable, reinterpret_cast<const void*>(device), sizeof(vtable));
  if (vtable == nullptr) return 0;
  FnGetIncrementSize getIncrement = nullptr;
  std::memcpy(&getIncrement, reinterpret_cast<const uint8_t*>(vtable) + kVtableGetIncrementSize,
              sizeof(getIncrement));
  if (getIncrement == nullptr) return 0;
  return getIncrement(reinterpret_cast<void*>(device), kDescriptorHeapTypeCbvSrvUav);
}

// Reads the heap's bases once and caches them.
bool EnsureHeapInfo(uint32_t index) {
  HeapInfo& info = g_heapInfo[index];
  if (info.heap != nullptr) return true;
  void* heap = g_heaps[index].load(std::memory_order_acquire);
  if (heap == nullptr) return false;

  void** vtable = nullptr;
  std::memcpy(&vtable, heap, sizeof(vtable));
  if (vtable == nullptr) return false;
  FnHeapGetDesc getDesc = nullptr;
  FnHeapGetHandleStart cpuStart = nullptr;
  FnHeapGetHandleStart gpuStart = nullptr;
  std::memcpy(&getDesc, reinterpret_cast<const uint8_t*>(vtable) + kVtableHeapGetDesc,
              sizeof(getDesc));
  std::memcpy(&cpuStart, reinterpret_cast<const uint8_t*>(vtable) + kVtableHeapCpuStart,
              sizeof(cpuStart));
  std::memcpy(&gpuStart, reinterpret_cast<const uint8_t*>(vtable) + kVtableHeapGpuStart,
              sizeof(gpuStart));
  if (getDesc == nullptr || cpuStart == nullptr || gpuStart == nullptr) return false;

  HeapDesc desc{};
  getDesc(heap, &desc);
  if (desc.numDescriptors == 0) return false;

  info.heap = heap;
  info.descriptors = desc.numDescriptors;
  info.cpuBase = cpuStart(heap);
  info.gpuBase = gpuStart(heap);
  info.increment = DescriptorIncrement();
  if (info.increment == 0) return false;
  _MESSAGE("%s: descriptor heap %u 0x%llX type %u count %u cpu 0x%llX gpu 0x%llX inc %u", kPluginName,
           index, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(heap)), desc.type,
           desc.numDescriptors, static_cast<unsigned long long>(info.cpuBase),
           static_cast<unsigned long long>(info.gpuBase), info.increment);
  return true;
}

// A GPU handle is an offset into a heap: find which one contains it and turn it into a CPU
// address so the descriptor can be read.
bool ResolveGpuHandle(uint64_t gpuHandle, uintptr_t* cpuOut, uint32_t* indexOut) {
  const uint32_t count = g_heapCount.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count && i < kMaxHeaps; ++i) {
    if (!EnsureHeapInfo(i)) continue;
    const HeapInfo& info = g_heapInfo[i];
    const uint64_t span = static_cast<uint64_t>(info.descriptors) * info.increment;
    if (gpuHandle < info.gpuBase || gpuHandle >= info.gpuBase + span) continue;
    const uint64_t offset = gpuHandle - info.gpuBase;
    if ((offset % info.increment) != 0) continue;
    const uint32_t index = static_cast<uint32_t>(offset / info.increment);
    *cpuOut = info.cpuBase + static_cast<uintptr_t>(offset);
    if (indexOut != nullptr) *indexOut = index;
    return true;
  }
  return false;
}

void HookSetDescriptorHeaps(void* self, uint32_t count, void** heaps) {
  try {
    uint32_t stored = 0;
    for (uint32_t i = 0; i < count && i < kMaxHeaps; ++i) {
      g_heaps[i].store(heaps != nullptr ? heaps[i] : nullptr, std::memory_order_release);
      g_heapInfo[i] = HeapInfo{};
      ++stored;
    }
    g_heapCount.store(stored, std::memory_order_release);
    const uint32_t heapsCall = g_setHeapsCalls.fetch_add(1, std::memory_order_relaxed);
    if (heapsCall < 2) {
      _MESSAGE("%s: descriptor probe - SetDescriptorHeaps call #%u count=%u", kPluginName,
               heapsCall + 1, count);
    }
  } catch (...) {
  }
  if (g_origSetDescriptorHeaps != nullptr) g_origSetDescriptorHeaps(self, count, heaps);
}

// Reads the descriptors a table points at and reports any that are one of our textures.
// An SRV descriptor starts with the resource the view was created for, so the walk is
// direct: no GPU readback, no guessing.
void InspectTable(uint32_t rootParameterIndex, uint64_t gpuHandle) {
  uintptr_t cpu = 0;
  uint32_t index = 0;
  if (!ResolveGpuHandle(gpuHandle, &cpu, &index)) return;

  const uint32_t increment = g_heapInfo[0].increment;
  if (increment == 0) return;
  const uint32_t heaps = g_heapCount.load(std::memory_order_acquire);
  uint32_t used = 0;
  for (uint32_t i = 0; i < heaps && i < kMaxHeaps; ++i) {
    if (g_heapInfo[i].heap != nullptr && cpu >= g_heapInfo[i].cpuBase) {
      used = i;
      break;
    }
  }

  for (uint32_t step = 0; step < 8; ++step) {
    const uintptr_t descriptor = cpu + static_cast<uintptr_t>(step) * increment;
    uintptr_t resource = 0;
    std::memcpy(&resource, reinterpret_cast<const void*>(descriptor), sizeof(resource));
    if (resource == 0) break;
    uint32_t width = 0, height = 0, mips = 0, format = 0;
    if (!IsKnownTexture(resource, &width, &height, &mips, &format)) continue;
    g_matches.fetch_add(1, std::memory_order_relaxed);
    if (g_matchesLogged.fetch_add(1, std::memory_order_relaxed) < 40) {
      _MESSAGE("%s: desc root=%u heap=%u idx=%u res=0x%llX %ux%u fmt %u mips %u", kPluginName,
               rootParameterIndex, used, index + step,
               static_cast<unsigned long long>(resource), width, height, format, mips);
    }
    g_resolvedDescriptors.fetch_add(1, std::memory_order_relaxed);
  }
}

void HookSetGraphicsRootDescriptorTable(void* self, uint32_t rootParameterIndex,
                                        uint64_t baseDescriptor) {
  try {
    const uint32_t call = g_setTableCalls.fetch_add(1, std::memory_order_relaxed);
    if (call < 3) {
      _MESSAGE("%s: descriptor probe - SetGraphicsRootDescriptorTable call #%u list=0x%llX root=%u gpu=0x%llX",
               kPluginName, call + 1, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(self)),
               rootParameterIndex, static_cast<unsigned long long>(baseDescriptor));
    }
    if (call < 4000) InspectTable(rootParameterIndex, baseDescriptor);
  } catch (...) {
  }
  if (g_origSetGraphicsRootDescriptorTable != nullptr) {
    g_origSetGraphicsRootDescriptorTable(self, rootParameterIndex, baseDescriptor);
  }
}

// D3D12 exposes ID3D12GraphicsCommandList and its 1..8 revisions as separate vtables that
// all point at the same implementations for inherited methods. Patching only the base
// table therefore misses every list the renderer created through a newer interface - which
// is exactly what happened: the base slot was patched and never called once.
//
// Measured with CE on a live process: the original SetGraphicsRootDescriptorTable address
// appears at four places, three of them vtables inside D3D12Core. So instead of guessing at
// table shapes, this scans for the address itself and patches every slot that holds it.
uint32_t PatchEverySlotHolding(uintptr_t functionValue, void* replacement, uintptr_t from,
                               uintptr_t to) {
  if (functionValue == 0) return 0;
  uint32_t patched = 0;
  for (uintptr_t address = from; address + sizeof(void*) <= to; address += sizeof(void*)) {
    uintptr_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    if (value != functionValue) continue;
    DWORD previous = 0;
    if (VirtualProtect(reinterpret_cast<void*>(address), sizeof(void*), PAGE_READWRITE,
                       &previous) == 0) {
      continue;
    }
    *reinterpret_cast<void**>(address) = replacement;
    VirtualProtect(reinterpret_cast<void*>(address), sizeof(void*), previous, &previous);
    ++patched;
    _MESSAGE("%s: descriptor probe - slot at 0x%llX patched (table 0x%llX)", kPluginName,
             static_cast<unsigned long long>(address),
             static_cast<unsigned long long>(address - kVtableSetGraphicsRootDescriptorTable));
  }
  return patched;
}

}  // namespace

void PatchDescriptorProbe(void** vtable, uintptr_t d3d12Start, uintptr_t d3d12End) {
  if (vtable == nullptr || d3d12Start == 0 || g_patched.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  auto patch = [&](uintptr_t slotOffset, void* replacement, void** originalOut) {
    void* fn = vtable[slotOffset / sizeof(void*)];
    const uintptr_t value = reinterpret_cast<uintptr_t>(fn);
    if (fn == nullptr || value < d3d12Start || value >= d3d12End) return;
    if (*originalOut != nullptr) return;
    *originalOut = fn;
    DWORD previous = 0;
    if (VirtualProtect(&vtable[slotOffset / sizeof(void*)], sizeof(void*), PAGE_READWRITE,
                       &previous) == 0) {
      return;
    }
    vtable[slotOffset / sizeof(void*)] = replacement;
    VirtualProtect(&vtable[slotOffset / sizeof(void*)], sizeof(void*), previous, &previous);
    _MESSAGE("%s: descriptor probe - slot 0x%llX hooked (original %p)", kPluginName,
             static_cast<unsigned long long>(slotOffset), fn);
  };
  _MESSAGE("%s: descriptor probe - our hooks: heaps=%p table=%p", kPluginName,
           reinterpret_cast<void*>(&HookSetDescriptorHeaps),
           reinterpret_cast<void*>(&HookSetGraphicsRootDescriptorTable));
  patch(kVtableSetDescriptorHeaps, reinterpret_cast<void*>(&HookSetDescriptorHeaps),
        reinterpret_cast<void**>(&g_origSetDescriptorHeaps));
  patch(kVtableSetGraphicsRootDescriptorTable,
        reinterpret_cast<void*>(&HookSetGraphicsRootDescriptorTable),
        reinterpret_cast<void**>(&g_origSetGraphicsRootDescriptorTable));
  // Patch every table that holds the same SetGraphicsRootDescriptorTable implementation -
  // the base interface and its revisions are separate tables.
  if (g_origSetGraphicsRootDescriptorTable != nullptr) {
    const uint32_t extra = PatchEverySlotHolding(
        reinterpret_cast<uintptr_t>(g_origSetGraphicsRootDescriptorTable),
        reinterpret_cast<void*>(&HookSetGraphicsRootDescriptorTable), d3d12Start, d3d12End);
    _MESSAGE("%s: descriptor probe - 0x100 slot also patched in %u extra tables", kPluginName,
             extra);
  }
  if (g_origSetDescriptorHeaps != nullptr) {
    const uint32_t extra =
        PatchEverySlotHolding(reinterpret_cast<uintptr_t>(g_origSetDescriptorHeaps),
                              reinterpret_cast<void*>(&HookSetDescriptorHeaps), d3d12Start,
                              d3d12End);
    _MESSAGE("%s: descriptor probe - 0xE0 slot also patched in %u extra tables", kPluginName,
             extra);
  }
}

void LogDescriptorProbe() {
  _MESSAGE("%s: descriptor probe - %u SetDescriptorHeaps, %u SetGraphicsRootDescriptorTable, "
           "%u descriptors resolved, %u matched our textures",
           kPluginName, g_setHeapsCalls.load(std::memory_order_relaxed),
           g_setTableCalls.load(std::memory_order_relaxed),
           g_resolvedDescriptors.load(std::memory_order_relaxed),
           g_matches.load(std::memory_order_relaxed));
}
