#include "descriptor_probe.h"

#include <HookUtils.h>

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
// Finds the sibling command list tables structurally instead of by scanning for a function
// address: every table whose 0x68 slot holds the same DrawIndexedInstanced and whose
// 0x158/0x160 slots are D3D12Core code is a command list interface. Scanning for the address
// of an already-patched slot is what went wrong before - it can find our own hooks.
uint32_t PatchSiblingTables(uintptr_t d3d12Start, uintptr_t d3d12End, uintptr_t drawIndexed,
                            uintptr_t heapsOriginal, uintptr_t tableOriginal) {
  if (drawIndexed == 0) return 0;
  uint32_t patched = 0;
  for (uintptr_t address = d3d12Start; address + sizeof(void*) <= d3d12End; address += sizeof(void*)) {
    uintptr_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(value));
    if (value != drawIndexed) continue;
    if (address < 0x68) continue;
    const uintptr_t table = address - 0x68;
    // 0x158 (IASetIndexBuffer) and 0x160 (IASetVertexBuffers) must both be D3D12Core code.
    bool plausible = true;
    for (const uintptr_t slot : {uintptr_t{0x158}, uintptr_t{0x160}}) {
      uintptr_t fn = 0;
      std::memcpy(&fn, reinterpret_cast<const void*>(table + slot), sizeof(fn));
      if (fn < d3d12Start || fn >= d3d12End) {
        plausible = false;
        break;
      }
    }
    if (!plausible) continue;

    auto patchOne = [&](uintptr_t slotOffset, uintptr_t original, void* replacement,
                        const char* name) {
      void* current = *reinterpret_cast<void**>(table + slotOffset);
      const uintptr_t currentValue = reinterpret_cast<uintptr_t>(current);
      // Either it still holds the D3D12 original, or an earlier build left its own hook
      // there. Anything else is not a command list table.
      const bool holdsOriginal = original != 0 && currentValue == original;
      const bool holdsOurCode = currentValue >= d3d12End;  // outside D3D12Core
      if (!holdsOriginal && !holdsOurCode) return;
      DWORD previous = 0;
      if (VirtualProtect(reinterpret_cast<void*>(table + slotOffset), sizeof(void*),
                         PAGE_READWRITE, &previous) == 0) {
        return;
      }
      *reinterpret_cast<void**>(table + slotOffset) = replacement;
      VirtualProtect(reinterpret_cast<void*>(table + slotOffset), sizeof(void*), previous,
                     &previous);
      ++patched;
      _MESSAGE("%s: descriptor probe - table 0x%llX %s 0x%llX -> %p (was %p)", kPluginName,
               static_cast<unsigned long long>(table), name,
               static_cast<unsigned long long>(slotOffset), replacement, current);
    };
    patchOne(kVtableSetDescriptorHeaps, heapsOriginal,
             reinterpret_cast<void*>(&HookSetDescriptorHeaps), "0xE0");
    patchOne(kVtableSetGraphicsRootDescriptorTable, tableOriginal,
             reinterpret_cast<void*>(&HookSetGraphicsRootDescriptorTable), "0x100");
  }
  return patched;
}

}  // namespace

namespace {

// Signature scan for the engine's own binding code.
//
// Fighting over D3D12's vtables did not work out: the hooks are provably in every command
// list table and are still never called, so whatever the renderer calls is not reached that
// way. The call sites themselves are visible as bytes though, and a signature is what this
// codebase uses everywhere else - so the engine functions that issue these calls are located
// here and reported, ready to be hooked directly.
//
// A call site only counts when the same function also calls slot 0x160 (IASetVertexBuffers)
// within a short window: that is what makes it a command-list recording function rather than
// one of the many other interfaces that happen to use offset 0x100.
struct BindSites {
  uint32_t callSites = 0;
  uint32_t candidates = 0;
};

bool ByteIsSimpleCall(uintptr_t address, uintptr_t functionStart, uintptr_t functionEnd) {
  return address >= functionStart && address < functionEnd;
}

BindSites ScanEngineBindSites() {
  BindSites result;
  const HMODULE module = GetModuleHandleW(nullptr);
  if (module == nullptr) return result;
  const auto text = HookUtils::GetModuleTextSectionRange(module);
  if (!text.has_value()) return result;

  const auto* bytes = reinterpret_cast<const uint8_t*>(text->start);
  const size_t size = text->size;
  // call qword ptr [rax+0x100]  /  [rcx+0x100]  /  [rdx+0x100]
  const uint8_t kSlot100[][6] = {{0xFF, 0x90, 0x00, 0x01, 0x00, 0x00},
                                 {0xFF, 0x91, 0x00, 0x01, 0x00, 0x00},
                                 {0xFF, 0x92, 0x00, 0x01, 0x00, 0x00}};
  const uint8_t kSlot160[][6] = {{0xFF, 0x90, 0x60, 0x01, 0x00, 0x00},
                                 {0xFF, 0x91, 0x60, 0x01, 0x00, 0x00},
                                 {0xFF, 0x92, 0x60, 0x01, 0x00, 0x00}};

  for (size_t offset = 0; offset + 6 <= size; ++offset) {
    bool isTable = false;
    for (const auto& pattern : kSlot100) {
      if (std::memcmp(bytes + offset, pattern, 6) == 0) {
        isTable = true;
        break;
      }
    }
    if (!isTable) continue;
    ++result.callSites;

    // Look for the vertex-buffer call nearby, in either direction.
    const size_t window = 0x800;
    const size_t from = offset > window ? offset - window : 0;
    const size_t to = (offset + window < size) ? offset + window : size - 6;
    bool foundVertexBuffers = false;
    for (size_t probe = from; probe <= to; ++probe) {
      for (const auto& pattern : kSlot160) {
        if (std::memcmp(bytes + probe, pattern, 6) == 0) {
          foundVertexBuffers = true;
          break;
        }
      }
      if (foundVertexBuffers) break;
    }
    if (!foundVertexBuffers) continue;
    ++result.candidates;
    if (result.candidates <= 12) {
      _MESSAGE("%s: bind site candidate at rva 0x%llX (module+0x%llX)", kPluginName,
               static_cast<unsigned long long>(text->start + offset - reinterpret_cast<uintptr_t>(module)),
               static_cast<unsigned long long>(text->start + offset));
    }
  }
  return result;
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
  // The command list interface and its 1..8 revisions are separate vtables. They are found
  // structurally, anchored on the DrawIndexedInstanced slot that is never patched.
  uintptr_t drawIndexed = 0;
  std::memcpy(&drawIndexed, &vtable[0x68 / sizeof(void*)], sizeof(drawIndexed));
  const uint32_t total =
      PatchSiblingTables(d3d12Start, d3d12End, drawIndexed,
                         reinterpret_cast<uintptr_t>(g_origSetDescriptorHeaps),
                         reinterpret_cast<uintptr_t>(g_origSetGraphicsRootDescriptorTable));
  _MESSAGE("%s: descriptor probe - %u sibling slots patched (anchor DrawIndexedInstanced=%p)",
           kPluginName, total, reinterpret_cast<void*>(drawIndexed));

  // Signature pass over the engine's own code: where the renderer really issues these calls.
  const BindSites sites = ScanEngineBindSites();
  _MESSAGE("%s: descriptor probe - engine scan: %u call sites to slot 0x100, %u in command-list "
           "recording functions",
           kPluginName, sites.callSites, sites.candidates);
}

void LogDescriptorProbe() {
  _MESSAGE("%s: descriptor probe - %u SetDescriptorHeaps, %u SetGraphicsRootDescriptorTable, "
           "%u descriptors resolved, %u matched our textures",
           kPluginName, g_setHeapsCalls.load(std::memory_order_relaxed),
           g_setTableCalls.load(std::memory_order_relaxed),
           g_resolvedDescriptors.load(std::memory_order_relaxed),
           g_matches.load(std::memory_order_relaxed));
}
