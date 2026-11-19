#include "texture_content.h"

#include "d3d12_texture.h"

namespace {

// ID3D12GraphicsCommandList::CopyTextureRegion. The header order puts Close at 0x48,
// Reset 0x50, ClearState 0x58, DrawInstanced 0x60 ... CopyTextureRegion 0x80.
constexpr uintptr_t kVtableCopyTextureRegion = 0x80;

// A mirror of D3D12_TEXTURE_COPY_LOCATION (only the fields used here). The union at +0x10
// holds either a subresource index (Type 0) or a placed footprint (Type 1); the placed
// form is what an upload uses.
struct CopyLocation {
  void* resource;      // +00
  uint32_t type;       // +08 0 = subresource, 1 = placed footprint
  uint32_t reserved;   // +0C
  uint64_t offset;     // +10 (placed footprint)
  uint32_t format;     // +18
  uint32_t width;      // +1C
  uint32_t height;     // +20
  uint32_t depth;      // +24
  uint32_t rowPitch;   // +28
  uint32_t padding;    // +2C
};

using FnCopyTextureRegion = void (*)(void* self, const void* dst, uint32_t dstX, uint32_t dstY,
                                     uint32_t dstZ, const void* src, const void* box);
using FnMap = long (*)(void* self, uint32_t subresource, const void* readRange, void** data);
using FnUnmap = void (*)(void* self, uint32_t subresource, const void* writtenRange);

constexpr uintptr_t kVtableResourceMap = 0x40;
constexpr uintptr_t kVtableResourceUnmap = 0x48;

// The original is taken from the vtable slot itself and the slot is then overwritten, so
// there is no trampoline and no window in which the function is live but its original is
// not yet known (an inline patch on this function killed the process: D3D12Core's
// CopyTextureRegion is called from several threads, and safetyhook makes the patch live
// before it publishes the trampoline pointer).
FnCopyTextureRegion g_origCopyTextureRegion = nullptr;
// Retries are allowed: the first attempts can run before the device is ready, and latching
// on the first failure disabled the whole feature for the session.
std::atomic<uint32_t> g_attempts{0};
constexpr uint32_t kMaxAttempts = 40;
std::atomic<void*> g_commandList{nullptr};

// Set of texture resources, so the hot path is one probe instead of a scan plus two
// VirtualQuery calls. Rebuilt by the worker whenever the inventory grew.
constexpr uint32_t kSetSlots = 8192;  // power of two, > 2x the expected texture count
std::atomic<uintptr_t> g_textureSet[kSetSlots];
std::atomic<uint32_t> g_setBuiltCount{0xFFFFFFFFu};

struct ContentEntry {
  std::atomic<uintptr_t> resource{0};
  uint64_t hash = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t mips = 0;
};

constexpr uint32_t kMaxEntries = 2048;
ContentEntry g_entries[kMaxEntries];
std::atomic<uint32_t> g_count{0};
std::atomic<uint32_t> g_copies{0};
std::atomic<uint64_t> g_hashedBytes{0};

// Hashing megabytes on the copy thread must not happen for every copy, only for the few
// hundred texture uploads. This caps the damage if a driver ever re-uploads a texture: the
// same resource is only hashed once.
constexpr uint64_t kMaxHashBytes = 8ull * 1024 * 1024;

// Block size of the BC formats the game uses (all created as *_TYPELESS, so both the
// TYPELESS and the concrete value have to be recognised). 0 = not BC.
uint32_t BlockBytesForFormat(uint32_t format) {
  switch (format) {
    case 70: case 71: case 72:   // BC1 TYPELESS / UNORM / SRGB
    case 79: case 80: case 81:   // BC4
      return 8;
    case 73: case 74: case 75:   // BC2
    case 76: case 77: case 78:   // BC3
    case 82: case 83: case 84:   // BC5
    case 94: case 95: case 96:   // BC6H
    case 97: case 98: case 99:   // BC7
      return 16;
    default:
      return 0;
  }
}

// FNV-1a 64, mixed in the same order the offline tool uses: every block row of the mip in
// order, without the row padding the copy needs.
void MixBytes(uint64_t& hash, const uint8_t* data, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    hash ^= data[i];
    hash *= 0x100000001B3ull;
  }
}

bool InTextureSet(uintptr_t resource) {
  if (resource == 0) return false;
  uint32_t slot = static_cast<uint32_t>((resource >> 4) & (kSetSlots - 1));
  for (uint32_t probe = 0; probe < 8; ++probe) {
    const uintptr_t value = g_textureSet[slot].load(std::memory_order_acquire);
    if (value == resource) return true;
    if (value == 0) return false;
    slot = (slot + 1) & (kSetSlots - 1);
  }
  return false;
}

bool AlreadyRecorded(uintptr_t resource) {
  const uint32_t count = g_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    if (g_entries[i].resource.load(std::memory_order_relaxed) == resource) return true;
  }
  return false;
}

// CopyTextureRegion.
//
// The hot path must cost almost nothing: this is called for every copy in the process,
// including the ones the renderer issues every frame. So it only probes a set of known
// texture pointers and returns; the expensive part (mapping the upload buffer and hashing
// a few megabytes) runs once per texture, and only for BC formats at mip 0.
//
// g_origCopyTextureRegion is loaded once into a local and null-checked: safetyhook makes
// the patch live before the trampoline pointer is published, so for a few microseconds
// after installation another thread can already be running this function. Calling through
// a null pointer there killed the process (black screen) the first time this hook went in.
void HookCapture(void* self, const void* dst, uint32_t dstX, uint32_t dstY, uint32_t dstZ,
                 const void* src, const void* box) {
  const FnCopyTextureRegion original = g_origCopyTextureRegion;
  if (original == nullptr) return;

  try {
    if (dst != nullptr && src != nullptr) {
      const auto* dstLocation = static_cast<const CopyLocation*>(dst);
      // A texture upload always targets a subresource; the placed-footprint form is used
      // for buffers, which are not interesting here.
      if (dstLocation->type == 0 && InTextureSet(reinterpret_cast<uintptr_t>(dstLocation->resource))) {
        const auto* srcLocation = static_cast<const CopyLocation*>(src);
        const uint32_t subresource =
            *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(dst) + 0x10);
        const uintptr_t dstResource = reinterpret_cast<uintptr_t>(dstLocation->resource);

        if (srcLocation->type == 1 && srcLocation->resource != nullptr && subresource == 0 &&
            !AlreadyRecorded(dstResource)) {
          uint32_t width = 0, height = 0, mips = 0, format = 0;
          if (IsKnownTexture(dstResource, &width, &height, &mips, &format) &&
              BlockBytesForFormat(format) != 0) {
            const uint64_t rowPitch = srcLocation->rowPitch;
            const uint64_t rows = srcLocation->height;
            const uint64_t span = rowPitch * rows;
            if (span != 0 && span <= kMaxHashBytes) {
              void* vtable = nullptr;
              std::memcpy(&vtable, srcLocation->resource, sizeof(vtable));
              FnMap map = nullptr;
              FnUnmap unmap = nullptr;
              if (vtable != nullptr) {
                std::memcpy(&map, static_cast<const uint8_t*>(vtable) + kVtableResourceMap,
                            sizeof(map));
                std::memcpy(&unmap, static_cast<const uint8_t*>(vtable) + kVtableResourceUnmap,
                            sizeof(unmap));
              }
              if (map != nullptr) {
                struct Range {
                  size_t begin;
                  size_t end;
                } range{};
                range.begin = static_cast<size_t>(srcLocation->offset);
                range.end = static_cast<size_t>(srcLocation->offset + span);
                void* mapped = nullptr;
                if (map(srcLocation->resource, 0, &range, &mapped) >= 0 && mapped != nullptr) {
                  const auto* base = static_cast<const uint8_t*>(mapped) + srcLocation->offset;
                  const uint64_t hash = HashTextureContent(base, width, height, format,
                                                           static_cast<uint32_t>(rowPitch));
                  if (unmap != nullptr) unmap(srcLocation->resource, 0, nullptr);

                  const uint32_t index = g_count.load(std::memory_order_relaxed);
                  if (hash != 0 && index < kMaxEntries) {
                    ContentEntry& entry = g_entries[index];
                    entry.hash = hash;
                    entry.width = width;
                    entry.height = height;
                    entry.format = format;
                    entry.mips = mips;
                    entry.resource.store(dstResource, std::memory_order_release);
                    g_count.store(index + 1, std::memory_order_release);
                    g_hashedBytes.fetch_add(span, std::memory_order_relaxed);
                  }
                }
              }
            }
          }
        }
      }
      g_copies.fetch_add(1, std::memory_order_relaxed);
    }
  } catch (...) {
  }
  original(self, dst, dstX, dstY, dstZ, src, box);
}

}  // namespace

uint64_t HashTextureContent(const void* data, uint32_t width, uint32_t height, uint32_t format,
                            uint32_t rowPitch) {
  if (data == nullptr) return 0;
  const uint32_t blockBytes = BlockBytesForFormat(format);
  if (blockBytes == 0) return 0;

  const auto* bytes = static_cast<const uint8_t*>(data);
  const uint32_t blockColumns = (width + 3) / 4;
  const uint32_t blockRows = (height + 3) / 4;
  const uint32_t rowBytes = blockColumns * blockBytes;

  // Fold the shape in first so two textures with the same bytes but a different layout do
  // not collide.
  uint64_t hash = 0xCBF29CE484222325ull;
  const uint32_t shape[4] = {width, height, format, rowBytes};
  MixBytes(hash, reinterpret_cast<const uint8_t*>(shape), sizeof(shape));

  for (uint32_t row = 0; row < blockRows; ++row) {
    MixBytes(hash, bytes + static_cast<size_t>(row) * rowPitch, rowBytes);
  }
  return hash;
}

void ObserveCommandListForTextures(void* commandList) {
  // Only remembers the pointer: patching a function the copy queue is running has to
  // happen from the worker, not from the replay thread in the middle of recording.
  if (commandList != nullptr && g_commandList.load(std::memory_order_relaxed) == nullptr) {
    g_commandList.store(commandList, std::memory_order_release);
  }
}

void EnsureTextureContentSet() {
  const uint32_t known = TextureInventoryCount();
  if (g_setBuiltCount.load(std::memory_order_acquire) == known) return;

  for (uint32_t i = 0; i < kSetSlots; ++i) g_textureSet[i].store(0, std::memory_order_relaxed);
  uint32_t inserted = 0;
  for (uint32_t i = 0; i < known; ++i) {
    uintptr_t resource = 0;
    if (!GetTextureResource(i, &resource) || resource == 0) continue;
    uint32_t slot = static_cast<uint32_t>((resource >> 4) & (kSetSlots - 1));
    for (uint32_t probe = 0; probe < 8; ++probe) {
      if (g_textureSet[slot].load(std::memory_order_relaxed) == 0) {
        g_textureSet[slot].store(resource, std::memory_order_release);
        ++inserted;
        break;
      }
      slot = (slot + 1) & (kSetSlots - 1);
    }
  }
  g_setBuiltCount.store(known, std::memory_order_release);
  _MESSAGE("%s: texture content - set rebuilt with %u of %u textures", kPluginName, inserted, known);
}

void InstallTextureContentHook() {
  if (g_origCopyTextureRegion != nullptr) return;  // already live
  const uintptr_t device = D3D12Device();
  if (device == 0) return;
  if (g_attempts.fetch_add(1, std::memory_order_acq_rel) >= kMaxAttempts) return;
  {
    try {
      struct Guid {
        uint32_t data1;
        uint16_t data2;
        uint16_t data3;
        uint8_t data4[8];
      };
      // IID_IUnknown {00000000-0000-0000-C000-000000000046}. The concrete interface ids
      // are not needed: all this wants is the class vtable, and a virtual table in COM
      // single inheritance always lives at offset 0 of the object regardless of which
      // interface the query asked for. Asking for ID3D12CommandAllocator by its own iid
      // came back E_NOINTERFACE (0x80004002), which is exactly what this avoids.
      const Guid iidUnknown = {0x00000000, 0x0000, 0x0000,
                               {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
      using FnCreateAllocator = long (*)(void* self, uint32_t type, const Guid* iid, void** out);
      using FnCreateList = long (*)(void* self, uint32_t nodeMask, uint32_t type, void* allocator,
                                    void* initialState, const Guid* iid, void** out);

      void** deviceVtable = nullptr;
      std::memcpy(&deviceVtable, reinterpret_cast<const void*>(device), sizeof(deviceVtable));
      if (deviceVtable == nullptr) {
        _MESSAGE("%s: texture content - device has no vtable", kPluginName);
        return;
      }
      FnCreateAllocator createAllocator = nullptr;
      FnCreateList createList = nullptr;
      std::memcpy(&createAllocator, reinterpret_cast<const uint8_t*>(deviceVtable) + 0x48,
                  sizeof(createAllocator));
      std::memcpy(&createList, reinterpret_cast<const uint8_t*>(deviceVtable) + 0x60,
                  sizeof(createList));
      if (createAllocator == nullptr || createList == nullptr) {
        _MESSAGE("%s: texture content - device vtable slots missing", kPluginName);
        return;
      }

      _MESSAGE("%s: texture content - device=0x%llX vtable=0x%llX allocator=%p list=%p",
               kPluginName, static_cast<unsigned long long>(device),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(deviceVtable)),
               reinterpret_cast<void*>(createAllocator), reinterpret_cast<void*>(createList));

      // A command list of our own is only a handle on the class: its vtable is the shared
      // D3D12Core one, so patching that slot covers every command list of the same class -
      // including the engine's, whose pointer we could not locate in the replay context
      // (ctx+0x580 turned out not to be a vtable object at all).
      void* allocator = nullptr;
      const long allocatorResult = createAllocator(reinterpret_cast<void*>(device), 0 /* DIRECT */,
                                                   &iidUnknown, &allocator);
      if (allocatorResult < 0 || allocator == nullptr) {
        _MESSAGE("%s: texture content - command allocator failed hr=0x%08lX out=%p (attempt %u)",
                 kPluginName, static_cast<unsigned long>(allocatorResult), allocator,
                 g_attempts.load(std::memory_order_relaxed));
        return;
      }
      void* list = nullptr;
      const long result = createList(reinterpret_cast<void*>(device), 0, 0 /* DIRECT */, allocator,
                                     nullptr, &iidUnknown, &list);
      if (result < 0 || list == nullptr) {
        _MESSAGE("%s: texture content - command list failed hr=0x%08lX out=%p", kPluginName,
                 static_cast<unsigned long>(result), list);
        return;
      }

      void** vtable = nullptr;
      std::memcpy(&vtable, list, sizeof(vtable));
      const uintptr_t slot = kVtableCopyTextureRegion / sizeof(void*);
      if (vtable == nullptr || vtable[slot] == nullptr) {
        _MESSAGE("%s: texture content - command list has no CopyTextureRegion", kPluginName);
        return;
      }
      void* original = vtable[slot];
      _MESSAGE("%s: texture content - list=0x%llX vtable=0x%llX slot=0x%llX original=%p",
               kPluginName, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(list)),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vtable)),
               static_cast<unsigned long long>(kVtableCopyTextureRegion), original);

      // The original is published before the slot is overwritten: the store below is what
      // makes the hook reachable, so it must never be reachable with a null original.
      g_origCopyTextureRegion = reinterpret_cast<FnCopyTextureRegion>(original);

      DWORD previous = 0;
      if (VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &previous) == 0) {
        _MESSAGE("%s: texture content - vtable not writable (%lu)", kPluginName, GetLastError());
        return;
      }
      vtable[slot] = reinterpret_cast<void*>(&HookCapture);
      VirtualProtect(&vtable[slot], sizeof(void*), previous, &previous);
      _MESSAGE("%s: texture content - hook live via vtable (original %p)", kPluginName, original);

      // The objects are not needed any more: the vtable lives in D3D12Core's read-only data,
      // so it stays valid after the instances go away.
      using FnRelease = unsigned long (*)(void* self);
      FnRelease release = nullptr;
      std::memcpy(&release, reinterpret_cast<const uint8_t*>(vtable) + 0x10, sizeof(release));
      if (release != nullptr) {
        release(list);
        void** allocatorVtable = nullptr;
        std::memcpy(&allocatorVtable, allocator, sizeof(allocatorVtable));
        FnRelease releaseAllocator = nullptr;
        if (allocatorVtable != nullptr) {
          std::memcpy(&releaseAllocator, reinterpret_cast<const uint8_t*>(allocatorVtable) + 0x10,
                      sizeof(releaseAllocator));
        }
        if (releaseAllocator != nullptr) releaseAllocator(allocator);
      }
    } catch (...) {
      _MESSAGE("%s: texture content - install raised", kPluginName);
    }
  }
}

void LogTextureContentTable() {
  const uint32_t count = g_count.load(std::memory_order_acquire);
  _MESSAGE("%s: texture content - %u textures hashed (%llu bytes, %u copies seen)", kPluginName,
           count, static_cast<unsigned long long>(g_hashedBytes.load(std::memory_order_relaxed)),
           g_copies.load(std::memory_order_relaxed));
  for (uint32_t i = 0; i < count; ++i) {
    const ContentEntry& entry = g_entries[i];
    _MESSAGE("%s: content 0x%016llX | res 0x%llX | %ux%u fmt %u mips %u", kPluginName,
             static_cast<unsigned long long>(entry.hash),
             static_cast<unsigned long long>(entry.resource.load(std::memory_order_relaxed)),
             entry.width, entry.height, entry.format, entry.mips);
  }
}

uintptr_t FindResourceByContentHash(uint64_t hash) {
  const uint32_t count = g_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    if (g_entries[i].hash == hash) return g_entries[i].resource.load(std::memory_order_relaxed);
  }
  return 0;
}
