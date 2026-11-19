#include "ktgl_views.h"

#include <cstring>

#include "config.h"

namespace {

constexpr uintptr_t kRvaKtglViewInit = 0x62E2D0;
constexpr uintptr_t kGpuBufferResource = 0x18;  // ID3D12Resource* inside a GpuBuffer

using FnKtglViewInit = void (*)(void* view, void* resource, void* p88, void* p8c,
                                const void* desc, uint8_t flag);

// Same shape the engine passes: +08 byte offset inside the allocation, +10 size,
// +18 type (1 selects the 0x0AC3 flag word), +1C a flag byte.
struct ViewDesc {
  uint64_t reserved;  // +00
  uint64_t offset;    // +08
  uint64_t size;      // +10
  uint32_t type;      // +18
  uint32_t flag;      // +1C
};

FnKtglViewInit g_ktglViewInit = nullptr;

// A view is 0xC0 bytes; the constructor only writes inside that. Two slots are kept so
// a rebuild lands on a different address: the 3C/3D handlers skip their work when the
// token's pointer equals the one in the context, so reusing the same address after a
// reload would leave the GPU bound to the previous buffer.
struct OwnView {
  alignas(16) uint8_t storage[2][0x100] = {};
  std::atomic<uintptr_t> view{0};
  // The engine's view the current one was derived from. The engine recreates a mesh's
  // view objects while the game runs (observed: the same row moved to a different
  // object), so the derived view has to be rebuilt when that pointer changes -
  // otherwise it keeps pointing at a resource that has already been released.
  std::atomic<uintptr_t> reference{0};
  // Our buffer the view was built from; a reload replaces it, so a change here means
  // the view has to be rebuilt too.
  std::atomic<uintptr_t> buffer{0};
  std::atomic<uint32_t> builds{0};
  std::atomic<uint32_t> slot{0};
};

OwnView g_ownView;

// Scalar fields the constructor leaves at 0 when the descriptor does not carry them.
// They are copied from the engine's own view so the two are identical where it matters;
// the pointer/VA/size fields are the ones the constructor just produced.
constexpr uintptr_t kViewCopiedFields[] = {0x48, 0x4C, 0x64, 0x65, 0x66, 0x68,
                                           0x6C, 0x70, 0x78, 0x80, 0x88, 0x90,
                                           0x98, 0xB0};

struct OwnIbView {
  alignas(16) uint8_t storage[2][0x100] = {};  // two slots, see OwnView
  std::atomic<uintptr_t> view{0};
  std::atomic<uintptr_t> reference{0};
  std::atomic<uintptr_t> buffer{0};
  std::atomic<uint32_t> builds{0};
  std::atomic<uint32_t> slot{0};
};

OwnIbView g_ownIbView;

// ID3D12Resource::GetGPUVirtualAddress is vtable slot 11 (+0x58) - the same call the
// engine's own view constructor makes. It is a plain getter, safe on this thread.
using FnGetGpuAddress = uint64_t (*)(void* resource);

uintptr_t ReadResource(uintptr_t buffer) {
  uintptr_t resource = 0;
  std::memcpy(&resource, reinterpret_cast<const uint8_t*>(buffer) + kGpuBufferResource,
              sizeof(resource));
  return resource;
}

}  // namespace

std::atomic<uint64_t> g_ownVbBytes{0};
std::atomic<uint64_t> g_ownIbBytes{0};
std::atomic<uint32_t> g_ownIbFormat{0};

void InstallKtglViews() {
  // Fills a KTGL view from a GpuBuffer's ID3D12Resource. Resolved by rva only: it is
  // called from the 3C token, never hooked.
  const uintptr_t viewInit = Resolve(kRvaKtglViewInit, "KtglViewInit");
  if (viewInit != 0) g_ktglViewInit = reinterpret_cast<FnKtglViewInit>(viewInit);
}

uintptr_t CurrentOwnView() {
  return g_ownView.view.load(std::memory_order_acquire);
}

uintptr_t EnsureOwnView(uintptr_t buffer, uintptr_t reference) {
  const uintptr_t existing = g_ownView.view.load(std::memory_order_acquire);
  if (existing != 0 && g_ownView.reference.load(std::memory_order_acquire) == reference &&
      g_ownView.buffer.load(std::memory_order_acquire) == buffer) {
    return existing;
  }
  if (buffer == 0) return 0;
  if (g_ktglViewInit == nullptr && g_config.ownViewMode != 2) return 0;

  const uint32_t slot = g_ownView.slot.fetch_add(1, std::memory_order_relaxed) & 1u;
  uint8_t* const view = g_ownView.storage[slot];
  std::memset(view, 0, sizeof(g_ownView.storage[0]));

  try {
    // Diagnostic mode 2: bind a byte copy of the engine's own view. It carries the
    // engine's resource, offset and size, so if this renders, the view mechanism is
    // proven and the remaining problem is the content of our own buffer.
    if (g_config.ownViewMode == 2 && reference != 0) {
      std::memcpy(view, reinterpret_cast<const void*>(reference), 0xC0);
      const uintptr_t address = reinterpret_cast<uintptr_t>(view);
      g_ownView.reference.store(reference, std::memory_order_release);
      g_ownView.buffer.store(buffer, std::memory_order_release);
      g_ownView.view.store(address, std::memory_order_release);
      const uint32_t builds = g_ownView.builds.fetch_add(1, std::memory_order_relaxed) + 1;
      _MESSAGE("%s: own view built #%u (MODE 2 clone of reference) - view=0x%llX ref=0x%llX "
               "+40=%llX +50=%llX +58=%llX",
               kPluginName, builds, static_cast<unsigned long long>(address),
               static_cast<unsigned long long>(reference),
               static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(view + 0x40)),
               static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(view + 0x50)),
               static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(view + 0x58)));
      return address;
    }

    const uintptr_t resource = ReadResource(buffer);
    const uint64_t size = g_ownVbBytes.load(std::memory_order_acquire);
    if (resource == 0 || size == 0) return 0;

    ViewDesc desc{};
    desc.offset = 0;
    desc.size = size;
    desc.type = 0;
    desc.flag = 0;
    g_ktglViewInit(view, reinterpret_cast<void*>(resource), view + 0x88, view + 0x8C, &desc, 0);

    if (reference != 0) {
      for (const uintptr_t offset : kViewCopiedFields) {
        uint32_t value = 0;
        std::memcpy(&value, reinterpret_cast<const uint8_t*>(reference) + offset, sizeof(value));
        std::memcpy(view + offset, &value, sizeof(value));
      }
    }

    const uintptr_t address = reinterpret_cast<uintptr_t>(view);
    g_ownView.reference.store(reference, std::memory_order_release);
    g_ownView.buffer.store(buffer, std::memory_order_release);
    g_ownView.view.store(address, std::memory_order_release);
    const uint32_t builds = g_ownView.builds.fetch_add(1, std::memory_order_relaxed) + 1;

    uint64_t ours[4] = {};
    uint64_t theirs[4] = {};
    constexpr uintptr_t kCompare[4] = {0x40, 0x48, 0x50, 0x58};
    for (int i = 0; i < 4; ++i) {
      std::memcpy(&ours[i], view + kCompare[i], sizeof(uint64_t));
      if (reference != 0) {
        std::memcpy(&theirs[i], reinterpret_cast<const uint8_t*>(reference) + kCompare[i],
                    sizeof(uint64_t));
      }
    }
    _MESSAGE("%s: own view built #%u - view=0x%llX res=0x%llX size=%llu | "
             "ours +40=%llX +48=%llX +50=%llX +58=%llX | ref +40=%llX +48=%llX +50=%llX +58=%llX",
             kPluginName, builds, static_cast<unsigned long long>(address),
             static_cast<unsigned long long>(resource), static_cast<unsigned long long>(size),
             static_cast<unsigned long long>(ours[0]), static_cast<unsigned long long>(ours[1]),
             static_cast<unsigned long long>(ours[2]), static_cast<unsigned long long>(ours[3]),
             static_cast<unsigned long long>(theirs[0]), static_cast<unsigned long long>(theirs[1]),
             static_cast<unsigned long long>(theirs[2]), static_cast<unsigned long long>(theirs[3]));

    // Every field that still differs from the engine's view is a candidate reason the
    // bound view draws nothing, so list them instead of comparing them by hand.
    if (reference != 0) {
      char diff[512] = {};
      size_t used = 0;
      for (uintptr_t offset = 0; offset <= 0xB8; offset += 8) {
        uint64_t mine = 0;
        uint64_t engine = 0;
        std::memcpy(&mine, view + offset, sizeof(mine));
        std::memcpy(&engine, reinterpret_cast<const uint8_t*>(reference) + offset, sizeof(engine));
        if (mine == engine) continue;
        const int written = std::snprintf(diff + used, sizeof(diff) - used, " +%02X:%llX/%llX",
                                          offset, static_cast<unsigned long long>(mine),
                                          static_cast<unsigned long long>(engine));
        if (written <= 0 || used + static_cast<size_t>(written) >= sizeof(diff)) break;
        used += static_cast<size_t>(written);
      }
      _MESSAGE("%s: view diff (ours/ref)%s", kPluginName, used > 0 ? diff : " none");
    }
    return address;
  } catch (...) {
    return 0;
  }
}

uintptr_t EnsureOwnIbView(uintptr_t buffer, uintptr_t reference) {
  const uintptr_t existing = g_ownIbView.view.load(std::memory_order_acquire);
  if (existing != 0 && g_ownIbView.reference.load(std::memory_order_acquire) == reference &&
      g_ownIbView.buffer.load(std::memory_order_acquire) == buffer) {
    return existing;
  }
  if (buffer == 0 || reference == 0) return 0;

  try {
    const uintptr_t resource = ReadResource(buffer);
    const uint64_t size = g_ownIbBytes.load(std::memory_order_acquire);
    if (resource == 0 || size == 0) {
      _MESSAGE("%s: own IB view skipped - res=0x%llX size=%llu", kPluginName,
               static_cast<unsigned long long>(resource), static_cast<unsigned long long>(size));
      return 0;
    }

    // Slot 11 of the object's *vtable*, not of the object: read the vtable pointer
    // first. Getting this wrong calls whatever sits at object+0x58 and faults.
    void* vtable = nullptr;
    std::memcpy(&vtable, reinterpret_cast<const void*>(resource), sizeof(vtable));
    FnGetGpuAddress getAddress = nullptr;
    if (vtable != nullptr) {
      std::memcpy(&getAddress, static_cast<const uint8_t*>(vtable) + 0x58, sizeof(getAddress));
    }
    const uint64_t address =
        getAddress != nullptr ? getAddress(reinterpret_cast<void*>(resource)) : 0;
    if (address == 0) {
      _MESSAGE("%s: own IB view skipped - no GPU address (res=0x%llX vtable=0x%llX)", kPluginName,
               static_cast<unsigned long long>(resource),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vtable)));
      return 0;
    }

    const uint32_t slot = g_ownIbView.slot.fetch_add(1, std::memory_order_relaxed) & 1u;
    uint8_t* const view = g_ownIbView.storage[slot];
    std::memset(view, 0, sizeof(g_ownIbView.storage[0]));
    std::memcpy(view, reinterpret_cast<const void*>(reference), 0xC0);

    const uint32_t bytes = static_cast<uint32_t>(size);
    const uint32_t format = g_ownIbFormat.load(std::memory_order_acquire);
    const uintptr_t self = reinterpret_cast<uintptr_t>(view);
    const uintptr_t flags = self + 0x88;
    const uintptr_t shadow = self + 0x8C;
    std::memcpy(view + 0x10, &resource, sizeof(resource));
    std::memcpy(view + 0x20, &flags, sizeof(flags));
    std::memcpy(view + 0x28, &shadow, sizeof(shadow));
    std::memcpy(view + 0x40, &address, sizeof(address));
    std::memcpy(view + 0x48, &bytes, sizeof(bytes));
    std::memcpy(view + 0x4C, &format, sizeof(format));

    g_ownIbView.reference.store(reference, std::memory_order_release);
    g_ownIbView.buffer.store(buffer, std::memory_order_release);
    g_ownIbView.view.store(self, std::memory_order_release);
    const uint32_t builds = g_ownIbView.builds.fetch_add(1, std::memory_order_relaxed) + 1;

    _MESSAGE("%s: own IB view built #%u - view=0x%llX ref=0x%llX res=0x%llX "
             "VA=0x%llX size=%u fmt=%u (ref VA=0x%llX size=%u fmt=%u)",
             kPluginName, builds, static_cast<unsigned long long>(self),
             static_cast<unsigned long long>(reference), static_cast<unsigned long long>(resource),
             static_cast<unsigned long long>(address), bytes, format,
             static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(
                 reinterpret_cast<const uint8_t*>(reference) + 0x40)),
             *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(reference) + 0x48),
             *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(reference) + 0x4C));
    return self;
  } catch (...) {
    return 0;
  }
}
