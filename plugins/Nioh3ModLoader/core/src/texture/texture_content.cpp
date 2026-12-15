#include "texture_content.h"

#include <HookUtils.h>

#include <d3d12.h>

#include <cstring>
#include <mutex>

#include "descriptor_probe.h"
#include "mod_loader.h"
#include "frame_stats.h"
#include "table_route.h"
#include "d3d12_texture.h"
#include "texture_upload_cache.h"

void InstallEngineViewHooks();
void EnsureTextureContentSet();

namespace {

struct ModuleRange;
ModuleRange FindD3D12Range();

// ID3D12GraphicsCommandList::CopyTextureRegion. The header order puts Close at 0x48,
// Reset 0x50, ClearState 0x58, DrawInstanced 0x60 ... CopyTextureRegion 0x80.
constexpr uintptr_t kVtableCopyTextureRegion = 0x80;
constexpr uintptr_t kVtableCopyBufferRegion = 0x78;
constexpr uintptr_t kVtableCopyResource = 0x88;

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
using FnCopyResource = void (*)(void* self, void* dst, void* src);
using FnCopyBufferRegion = void (*)(void* self, void* dst, uint64_t dstOffset, void* src,
                                    uint64_t srcOffset, uint64_t bytes);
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
// The other two copies carry no footprint, so they cannot be hashed - but they do tell us
// that the destination came from the source, which links a hashed staging resource to the
// texture a shader samples.
FnCopyResource g_origCopyResource = nullptr;
FnCopyBufferRegion g_origCopyBufferRegion = nullptr;
std::atomic<uint32_t> g_copyResourceEdges{0};
// Retries are allowed: the first attempts can run before the device is ready, and latching
// on the first failure disabled the whole feature for the session.
std::atomic<uint32_t> g_attempts{0};
constexpr uint32_t kMaxAttempts = 40;
std::atomic<void*> g_commandList{nullptr};

// Set of texture resources, so the hot path is one probe instead of a scan plus two
// VirtualQuery calls. Rebuilt by the worker whenever the inventory grew.
constexpr uint32_t kSetSlots = 65536;  // power of two; 8192 lost 22 of 3203 textures to probe depth
std::atomic<uintptr_t> g_textureSet[kSetSlots];
std::atomic<uint32_t> g_setBuiltCount{0xFFFFFFFFu};
std::mutex g_setMutex;

// Set while this thread is recording the plugin's own uploads (see SetTextureCopySuppressed); the
// copy hooks then go straight to the real implementation.
thread_local bool g_textureCopySuppressed = false;

struct ContentEntry {
  std::atomic<uintptr_t> resource{0};
  uint64_t hash = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t mips = 0;
  uint64_t tick = 0;
};

constexpr uint32_t kMaxEntries = 2048;
ContentEntry g_entries[kMaxEntries];
std::atomic<uint32_t> g_count{0};
std::atomic<uint32_t> g_geometryLogged{0};

// Hashing megabytes on the copy thread must not happen for every copy, only for the few
// hundred texture uploads. This caps the damage if a driver ever re-uploads a texture: the
// same resource is only hashed once.
constexpr uint64_t kMaxHashBytes = 32ull * 1024 * 1024;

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

// The concrete member of a typeless family. A placed-footprint copy needs a real format, so a
// TYPELESS texture description cannot be used verbatim.
uint32_t ConcreteFormat(uint32_t format) {
  switch (format) {
    case 70: return 71;   // BC1
    case 73: return 74;   // BC2
    case 76: return 77;   // BC3
    case 79: return 80;   // BC4
    case 82: return 83;   // BC5
    case 94: return 95;   // BC6H
    case 97: return 98;   // BC7
    case 28: return 29;   // R8G8B8A8
    case 90: return 91;   // B8G8R8A8
    default: return format;
  }
}

uint32_t ConcreteBlockBytes(uint32_t format) { return BlockBytesForFormat(ConcreteFormat(format)); }

// FNV-1a 64, mixed in the same order the offline tool uses: every block row of the mip in
// order, without the row padding the copy needs.
void MixBytes(uint64_t& hash, const uint8_t* data, size_t size) {
  for (size_t i = 0; i < size; ++i) {
    hash ^= data[i];
    hash *= 0x100000001B3ull;
  }
}

struct ModuleRange {
  uintptr_t start = 0;
  uintptr_t end = 0;
};

// Range of D3D12Core.dll: used to prove that a pointer is a real D3D12 object before it is
// treated as one.
ModuleRange FindD3D12Range() {
  ModuleRange range;
  const HMODULE module = GetModuleHandleW(L"D3D12Core.dll");
  if (module == nullptr) return range;
  const auto info = HookUtils::GetModuleSize(module);
  if (!info.has_value()) return range;
  range.start = reinterpret_cast<uintptr_t>(module);
  range.end = range.start + *info;
  return range;
}

bool CanReadKernel(uintptr_t address, size_t size) {
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) == 0) return false;
  if (info.State != MEM_COMMIT) return false;
  const DWORD protect = info.Protect & 0xFF;
  if (protect == PAGE_NOACCESS || protect == PAGE_EXECUTE) return false;
  return address + size <= reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
}

bool InTextureSet(uintptr_t resource) {
  if (resource == 0) return false;
  uint32_t slot = static_cast<uint32_t>((resource >> 4) & (kSetSlots - 1));
  for (uint32_t probe = 0; probe < 64; ++probe) {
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
  if (g_textureCopySuppressed) {
    original(self, dst, dstX, dstY, dstZ, src, box);
    return;
  }
  try {
    if (dst != nullptr && src != nullptr) {
      const auto* dstLocation = static_cast<const CopyLocation*>(dst);
      // A texture upload always targets a subresource; the placed-footprint form is used
      // for buffers, which are not interesting here.
      const uintptr_t dstResource = reinterpret_cast<uintptr_t>(dstLocation->resource);
      bool inSet = InTextureSet(dstResource);
      if (!inSet && g_setBuiltCount.load(std::memory_order_acquire) != TextureInventoryCount()) {
        ::EnsureTextureContentSet();
        inSet = InTextureSet(dstResource);
      }
      if (inSet && dstLocation->type == 0) {
        const auto* srcLocation = static_cast<const CopyLocation*>(src);
        const uint32_t subresource =
            *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(dst) + 0x10);
        TextureInfo uploadInfo{};
        const bool known = GetTextureInfoForResource(dstResource, &uploadInfo);
        if (known) {
          CaptureTextureUpload(dstResource, subresource, dstX, dstY,
                               *static_cast<const D3D12_TEXTURE_COPY_LOCATION*>(src), uploadInfo);
        }
        // A tiled streaming texture keeps only the tiles it currently needs, so anything not
        // resident at export time is lost. Texture-to-texture copies are the one upload path the
        // footprint cache cannot see (the source is a texture, not a mappable buffer), so the same
        // source region is copied a second time into a persistent readback buffer and replayed
        // into the tile cache when the export runs.
        if (known && srcLocation->type == 0 && srcLocation->resource != nullptr &&
            IsSwizzledTextureLayout(uploadInfo.layout) && uploadInfo.mips > 1 &&
            uploadInfo.width >= 1024) {
          auto* sourceTexture = static_cast<ID3D12Resource*>(srcLocation->resource);
          if (sourceTexture != nullptr) {
            const D3D12_RESOURCE_DESC sourceDesc = sourceTexture->GetDesc();
            // Both block sizes must agree, otherwise this is not a plain block copy and the
            // snapshot footprint would be invalid. The source's own format is used because the
            // inventory description can be stale for a reused address.
            const uint32_t blockBytes = ConcreteBlockBytes(sourceDesc.Format);
            if (blockBytes != 0 && blockBytes == BlockBytesForFormat(uploadInfo.format)) {
              const auto* sourceBox = static_cast<const D3D12_BOX*>(box);
              uint32_t copyWidth = 0;
              uint32_t copyHeight = 0;
              if (sourceBox != nullptr && sourceBox->right > sourceBox->left &&
                  sourceBox->bottom > sourceBox->top) {
                copyWidth = sourceBox->right - sourceBox->left;
                copyHeight = sourceBox->bottom - sourceBox->top;
              } else {
                copyWidth = static_cast<uint32_t>(sourceDesc.Width);
                copyHeight = sourceDesc.Height;
              }
              const uint32_t columns = (copyWidth + 3) / 4;
              const uint32_t rows = (copyHeight + 3) / 4;
              const uint32_t rowPitch = static_cast<uint32_t>(
                  (static_cast<uint64_t>(columns) * blockBytes + 255) & ~255ull);
              uint64_t offset = 0;
              ID3D12Resource* snapshotBuffer = BeginTextureSnapshot(rowPitch, rows, offset);
              if (snapshotBuffer != nullptr) {
                D3D12_TEXTURE_COPY_LOCATION snapshotDestination{};
                snapshotDestination.pResource = snapshotBuffer;
                snapshotDestination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                snapshotDestination.PlacedFootprint.Offset = offset;
                snapshotDestination.PlacedFootprint.Footprint.Format =
                    static_cast<DXGI_FORMAT>(ConcreteFormat(sourceDesc.Format));
                snapshotDestination.PlacedFootprint.Footprint.Width = copyWidth;
                snapshotDestination.PlacedFootprint.Footprint.Height = copyHeight;
                snapshotDestination.PlacedFootprint.Footprint.Depth = 1;
                snapshotDestination.PlacedFootprint.Footprint.RowPitch = rowPitch;
                original(self, &snapshotDestination, 0, 0, 0, src, box);
                CommitTextureSnapshot(dstResource, subresource, dstX / 4, dstY / 4, columns, rows,
                                      rowPitch, offset);
              }
            }
          }
        }
        // Content is only worth hashing when this is mip 0 of a BC texture we know, the copy comes
        // from a mappable buffer rather than another resource, and the destination was not hashed
        // already. The conditions used to be counted instead of documented, which is what these
        // read as now.
        if (subresource == 0 && srcLocation->type == 1 && srcLocation->resource != nullptr &&
            !AlreadyRecorded(dstResource)) {
          uint32_t width = 0, height = 0, mips = 0, format = 0;
          const bool known = IsKnownTexture(dstResource, &width, &height, &mips, &format);
          if (known && BlockBytesForFormat(format) != 0 &&
              g_geometryLogged.fetch_add(1, std::memory_order_relaxed) < 24) {
            _MESSAGE("%s: copy dst=0x%llX %ux%u fmt %u mips %u | src %ux%u off=0x%llX pitch=%u sub=%u",
                     kPluginName, static_cast<unsigned long long>(dstResource), width, height,
                     format, mips, srcLocation->width, srcLocation->height,
                     static_cast<unsigned long long>(srcLocation->offset), srcLocation->rowPitch,
                     subresource);
          }
          if (known && srcLocation->width == width && srcLocation->height == height) {
            // The engine splits a large upload into several copies (row bands or blocks).
            // Hashing the first one would hash a fragment, so only a footprint that covers
            // the whole mip 0 is accepted.
            const uint64_t rowPitch = srcLocation->rowPitch;
            const uint64_t span = rowPitch * srcLocation->height;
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
                    entry.tick = GetTickCount64();
                    entry.resource.store(dstResource, std::memory_order_release);
                    g_count.store(index + 1, std::memory_order_release);
                  }
                }
              }
            }
          }
        }
      }
    }
  } catch (...) {
  }
  original(self, dst, dstX, dstY, dstZ, src, box);
}

// CopyResource / CopyBufferRegion. Neither carries a footprint, so they cannot be hashed,
// but they do tell us that the destination came from the source - which is what links a
// hashed staging resource to the texture a shader samples.
void HookCopyResource(void* self, void* dst, void* src) {
  const FnCopyResource original = g_origCopyResource;
  if (original == nullptr) return;
  if (g_textureCopySuppressed) {
    original(self, dst, src);
    return;
  }
  try {
    const uintptr_t dstResource = reinterpret_cast<uintptr_t>(dst);
    bool inSet = InTextureSet(dstResource);
    if (!inSet && g_setBuiltCount.load(std::memory_order_acquire) != TextureInventoryCount()) {
      ::EnsureTextureContentSet();
      inSet = InTextureSet(dstResource);
    }
    if (inSet) {
      TextureInfo info{};
      if (GetTextureInfoForResource(dstResource, &info)) {
        CaptureTextureResourceCopy(dstResource, static_cast<ID3D12Resource*>(src), info);
      }
      g_copyResourceEdges.fetch_add(1, std::memory_order_relaxed);
    }
  } catch (...) {
  }
  original(self, dst, src);
}

void HookCopyBufferRegion(void* self, void* dst, uint64_t dstOffset, void* src, uint64_t srcOffset,
                          uint64_t bytes) {
  const FnCopyBufferRegion original = g_origCopyBufferRegion;
  if (original == nullptr) return;
  if (g_textureCopySuppressed) {
    original(self, dst, dstOffset, src, srcOffset, bytes);
    return;
  }
  try {
    const uintptr_t dstResource = reinterpret_cast<uintptr_t>(dst);
    if (InTextureSet(dstResource)) {
      g_copyResourceEdges.fetch_add(1, std::memory_order_relaxed);
    }
  } catch (...) {
  }
  original(self, dst, dstOffset, src, srcOffset, bytes);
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

void EnsureTextureContentSet() {
  std::lock_guard lock(g_setMutex);
  const uint32_t known = TextureInventoryCount();
  if (g_setBuiltCount.load(std::memory_order_acquire) == known) return;

  for (uint32_t i = 0; i < kSetSlots; ++i) g_textureSet[i].store(0, std::memory_order_relaxed);
  uint32_t inserted = 0;
  for (uint32_t i = 0; i < known; ++i) {
    uintptr_t resource = 0;
    if (!GetTextureResource(i, &resource) || resource == 0) continue;
    uint32_t slot = static_cast<uint32_t>((resource >> 4) & (kSetSlots - 1));
    bool placed = false;
    for (uint32_t probe = 0; probe < 64; ++probe) {
      if (g_textureSet[slot].load(std::memory_order_relaxed) == 0) {
        g_textureSet[slot].store(resource, std::memory_order_release);
        ++inserted;
        placed = true;
        break;
      }
      slot = (slot + 1) & (kSetSlots - 1);
    }
    if (!placed) {
      // Never silent: a texture missing from the set is a texture whose copies are never
      // inspected, which is exactly the kind of gap that hides the one we are looking for.
      _MESSAGE("%s: texture content - set is full, 0x%llX not inserted", kPluginName,
               static_cast<unsigned long long>(resource));
    }
  }
  g_setBuiltCount.store(known, std::memory_order_release);
  // Rebuilt on every inventory change, which during streaming is several times a second: log the
  // first few, then only when the set grows by another 256 textures.
  {
    static std::atomic<uint32_t> rebuilds{0};
    static std::atomic<uint32_t> lastStep{0};
    const uint32_t attempt = rebuilds.fetch_add(1, std::memory_order_relaxed);
    const uint32_t step = known / 256;
    if (attempt < 5 || step != lastStep.load(std::memory_order_relaxed)) {
      lastStep.store(step, std::memory_order_relaxed);
      _MESSAGE("%s: texture content - set rebuilt with %u of %u textures", kPluginName, inserted,
               known);
    }
  }
}

namespace {

// Hooking D3D12CreateDevice is what makes this work at all. Every other route to a command
// list arrives after the level's textures have been uploaded (ctx+0x580 needs a draw token,
// and creating a list out of the device failed), so the copies were never seen: the run
// showed 14739 copies to mip 0 of known textures and only 11 uploads from a buffer.
//
// The device exists before anything else, and every command list is created through it, so:
//   1. D3D12CreateDevice gives the ID3D12Device
//   2. the device vtable slot 0x60 (CreateCommandList) is patched to catch each list
//   3. each new list's slot 0x80 (CopyTextureRegion) is patched before it is ever used
// Nothing is guessed: the slot numbers are the canonical ones, verified earlier against
// this engine's own handler (call [rax+0x160] = SetVertexBuffers).
struct Guid {
  uint32_t data1;
  uint16_t data2;
  uint16_t data3;
  uint8_t data4[8];
};

constexpr uintptr_t kVtableCreateCommandList = 0x60;

using FnD3D12CreateDevice = long (*)(void* adapter, uint32_t minFeatureLevel, const Guid* iid,
                                     void** device);
using FnCreateCommandList = long (*)(void* self, uint32_t nodeMask, uint32_t type, void* allocator,
                                     void* initialState, const Guid* iid, void** out);

FnD3D12CreateDevice g_origCreateDevice = nullptr;
FnCreateCommandList g_origCreateCommandList = nullptr;
std::atomic<bool> g_deviceHooked{false};
std::atomic<bool> g_listHooked{false};

void PatchCommandListCopy(void* list);

// CreatePlacedResource. The inventory only recorded CreateCommittedResource, yet 31375 of the
// copies into known textures take their data from another resource and only 9 ever came from
// a buffer - so the staging textures the data is uploaded into are created some other way,
// and placed resources are the constructor that was missing.
constexpr uintptr_t kVtableCreatePlacedResource = 0xE8;
constexpr uintptr_t kVtableCreateReservedResource = 0xF0;

using FnCreatePlacedResource = long (*)(void* self, void* heap, uint64_t heapOffset,
                                        const void* desc, uint32_t initialState,
                                        const void* optimizedClearValue, const Guid* iid,
                                        void** out);
FnCreatePlacedResource g_origCreatePlacedResource = nullptr;

// Streaming textures use reserved resources with separately mapped tile storage.
using FnCreateReservedResource = long (*)(void* self, const void* desc, uint32_t initialState,
                                          const void* optimizedClearValue, const Guid* iid,
                                          void** out);
FnCreateReservedResource g_origCreateReservedResource = nullptr;

long HookCreateReservedResource(void* self, const void* desc, uint32_t initialState,
                                const void* optimizedClearValue, const Guid* iid, void** out) {
  const FnCreateReservedResource original = g_origCreateReservedResource;
  if (original == nullptr) return -1;
  const long result = original(self, desc, initialState, optimizedClearValue, iid, out);
  if (result >= 0 && out != nullptr && *out != nullptr && desc != nullptr) {
    RecordTextureResource(*out, desc, 4 /* reserved */, reinterpret_cast<uintptr_t>(out));
  }
  return result;
}

long HookCreatePlacedResource(void* self, void* heap, uint64_t heapOffset, const void* desc,
                              uint32_t initialState, const void* optimizedClearValue,
                              const Guid* iid, void** out) {
  const FnCreatePlacedResource original = g_origCreatePlacedResource;
  if (original == nullptr) return -1;
  const long result = original(self, heap, heapOffset, desc, initialState, optimizedClearValue, iid,
                               out);
  if (result >= 0 && out != nullptr && *out != nullptr && desc != nullptr) {
    RecordTextureResource(*out, desc, 1 /* DEFAULT heap */);
  }
  return result;
}

long HookCreateCommandList(void* self, uint32_t nodeMask, uint32_t type, void* allocator,
                           void* initialState, const Guid* iid, void** out) {
  const FnCreateCommandList original = g_origCreateCommandList;
  if (original == nullptr) return -1;
  const long result = original(self, nodeMask, type, allocator, initialState, iid, out);
  if (result >= 0 && out != nullptr && *out != nullptr) {
    PatchCommandListCopy(*out);  // patched before the engine can record anything into it
  }
  return result;
}

// Writes slot 0x80 of a command list's vtable. The original is published first, so the hook
// is never reachable with a null original.
void PatchCommandListCopy(void* list) {
  if (list == nullptr) return;
  void** vtable = nullptr;
  std::memcpy(&vtable, list, sizeof(vtable));
  if (vtable == nullptr) return;
  const uintptr_t slot = kVtableCopyTextureRegion / sizeof(void*);
  void* existing = vtable[slot];
  if (existing == nullptr || existing == reinterpret_cast<void*>(&HookCapture)) return;
  const ModuleRange d3d12 = FindD3D12Range();
  const uintptr_t value = reinterpret_cast<uintptr_t>(existing);
  if (d3d12.start == 0 || value < d3d12.start || value >= d3d12.end) return;

  g_origCopyTextureRegion = reinterpret_cast<FnCopyTextureRegion>(existing);
  DWORD previous = 0;
  if (VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &previous) == 0) return;
  vtable[slot] = reinterpret_cast<void*>(&HookCapture);
  VirtualProtect(&vtable[slot], sizeof(void*), previous, &previous);
  // Same treatment for the two copies that carry no footprint: they cannot be hashed but
  // they do create the derivation edges used to follow a hash to its final texture.
  auto patchSlot = [&](uintptr_t slotOffset, void* replacement, void** originalOut) {
    void* fn = vtable[slotOffset / sizeof(void*)];
    if (fn == nullptr || *originalOut != nullptr) return;
    const uintptr_t value = reinterpret_cast<uintptr_t>(fn);
    if (d3d12.start == 0 || value < d3d12.start || value >= d3d12.end) return;
    *originalOut = fn;
    DWORD old = 0;
    if (VirtualProtect(&vtable[slotOffset / sizeof(void*)], sizeof(void*), PAGE_READWRITE,
                       &old) == 0) {
      return;
    }
    vtable[slotOffset / sizeof(void*)] = replacement;
    VirtualProtect(&vtable[slotOffset / sizeof(void*)], sizeof(void*), old, &old);
  };
  patchSlot(kVtableCopyResource, reinterpret_cast<void*>(&HookCopyResource),
            reinterpret_cast<void**>(&g_origCopyResource));
  patchSlot(kVtableCopyBufferRegion, reinterpret_cast<void*>(&HookCopyBufferRegion),
            reinterpret_cast<void**>(&g_origCopyBufferRegion));
  if (!g_listHooked.exchange(true, std::memory_order_acq_rel)) {
    _MESSAGE("%s: texture content - command list 0x%llX hooked at creation (CopyTextureRegion=%p)",
             kPluginName, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(list)),
             existing);
  }
}

void PatchReservedResource(void* device) {
  if (device == nullptr) return;
  void** vtable = nullptr;
  std::memcpy(&vtable, device, sizeof(vtable));
  if (vtable == nullptr) return;
  const ModuleRange d3d12 = FindD3D12Range();
  if (d3d12.start == 0) return;
  if (g_origCreateReservedResource == nullptr) {
    void* target = vtable[kVtableCreateReservedResource / sizeof(void*)];
    const uintptr_t value = reinterpret_cast<uintptr_t>(target);
    if (target == nullptr || value < d3d12.start || value >= d3d12.end) return;
    g_origCreateReservedResource = reinterpret_cast<FnCreateReservedResource>(target);
    DWORD previous = 0;
    if (VirtualProtect(&vtable[kVtableCreateReservedResource / sizeof(void*)], sizeof(void*),
                       PAGE_READWRITE, &previous) == 0) {
      g_origCreateReservedResource = nullptr;
      return;
    }
    vtable[kVtableCreateReservedResource / sizeof(void*)] =
        reinterpret_cast<void*>(&HookCreateReservedResource);
    VirtualProtect(&vtable[kVtableCreateReservedResource / sizeof(void*)], sizeof(void*), previous,
                   &previous);
    _MESSAGE("%s: texture content - CreateReservedResource hooked on device at %p", kPluginName,
             target);
  }
  if (g_origCreatePlacedResource == nullptr) {
    void* target = vtable[kVtableCreatePlacedResource / sizeof(void*)];
    const uintptr_t value = reinterpret_cast<uintptr_t>(target);
    if (target == nullptr || value < d3d12.start || value >= d3d12.end) return;
    g_origCreatePlacedResource = reinterpret_cast<FnCreatePlacedResource>(target);
    DWORD previous = 0;
    if (VirtualProtect(&vtable[kVtableCreatePlacedResource / sizeof(void*)], sizeof(void*),
                       PAGE_READWRITE, &previous) == 0) {
      g_origCreatePlacedResource = nullptr;
      return;
    }
    vtable[kVtableCreatePlacedResource / sizeof(void*)] =
        reinterpret_cast<void*>(&HookCreatePlacedResource);
    VirtualProtect(&vtable[kVtableCreatePlacedResource / sizeof(void*)], sizeof(void*), previous,
                   &previous);
    _MESSAGE("%s: texture content - CreatePlacedResource hooked on device at %p", kPluginName,
             target);
  }
}

// ID3D12CommandQueue::UpdateTileMappings. Reserved resources only receive pixels through tiles
// that have been mapped into a heap, so this is the other half of the residency question: a tile
// that was never mapped cannot be read back no matter how the copy is done.
constexpr uintptr_t kVtableCreateCommandQueue = 0x40;
constexpr uintptr_t kVtableQueueUpdateTileMappings = 0x40;

using FnCreateCommandQueue = long (*)(void* self, const void* desc, const Guid* iid, void** out);
using FnUpdateTileMappings = void (*)(void* self, void* resource, uint32_t regions,
                                      const void* startCoords, const void* regionSizes, void* heap,
                                      uint32_t ranges, const void* rangeFlags,
                                      const void* heapStartOffsets, const void* rangeTileCounts,
                                      uint32_t flags);

FnCreateCommandQueue g_origCreateCommandQueue = nullptr;
FnUpdateTileMappings g_origUpdateTileMappings = nullptr;

void HookUpdateTileMappings(void* self, void* resource, uint32_t regions, const void* startCoords,
                            const void* regionSizes, void* heap, uint32_t ranges,
                            const void* rangeFlags, const void* heapStartOffsets,
                            const void* rangeTileCounts, uint32_t flags) {
  const FnUpdateTileMappings original = g_origUpdateTileMappings;
  if (original == nullptr) return;
  try {
    if (resource != nullptr && regions != 0 && regionSizes != nullptr) {
      const auto* sizes = static_cast<const D3D12_TILE_REGION_SIZE*>(regionSizes);
      const auto* coords = static_cast<const D3D12_TILED_RESOURCE_COORDINATE*>(startCoords);
      for (uint32_t index = 0; index < regions; ++index) {
        const uint32_t width = sizes[index].UseBox != 0 ? sizes[index].Width : sizes[index].NumTiles;
        const uint32_t height = sizes[index].UseBox != 0 ? sizes[index].Height : 1;
        const uint32_t subresource = coords != nullptr ? coords[index].Subresource : 0;
        const uint32_t x = coords != nullptr ? coords[index].X : 0;
        const uint32_t y = coords != nullptr ? coords[index].Y : 0;
        RecordTiledResourceMapping(reinterpret_cast<uintptr_t>(resource), subresource, x, y, width,
                                   height, heap != nullptr);
      }
    }
  } catch (...) {
  }
  original(self, resource, regions, startCoords, regionSizes, heap, ranges, rangeFlags,
           heapStartOffsets, rangeTileCounts, flags);
}

void PatchCommandQueue(void* queue) {
  if (queue == nullptr || g_origUpdateTileMappings != nullptr) return;
  void** vtable = nullptr;
  std::memcpy(&vtable, queue, sizeof(vtable));
  if (vtable == nullptr) return;
  const ModuleRange d3d12 = FindD3D12Range();
  void* target = vtable[kVtableQueueUpdateTileMappings / sizeof(void*)];
  const uintptr_t value = reinterpret_cast<uintptr_t>(target);
  if (target == nullptr || d3d12.start == 0 || value < d3d12.start || value >= d3d12.end) return;
  DWORD previous = 0;
  if (VirtualProtect(&vtable[kVtableQueueUpdateTileMappings / sizeof(void*)], sizeof(void*),
                     PAGE_READWRITE, &previous) == 0) {
    return;
  }
  g_origUpdateTileMappings = reinterpret_cast<FnUpdateTileMappings>(target);
  vtable[kVtableQueueUpdateTileMappings / sizeof(void*)] =
      reinterpret_cast<void*>(&HookUpdateTileMappings);
  VirtualProtect(&vtable[kVtableQueueUpdateTileMappings / sizeof(void*)], sizeof(void*), previous,
                 &previous);
  _MESSAGE("%s: texture content - UpdateTileMappings hooked on queue at %p", kPluginName, target);
}

long HookCreateCommandQueue(void* self, const void* desc, const Guid* iid, void** out) {
  const FnCreateCommandQueue original = g_origCreateCommandQueue;
  if (original == nullptr) return -1;
  const long result = original(self, desc, iid, out);
  if (result >= 0 && out != nullptr && *out != nullptr) PatchCommandQueue(*out);
  return result;
}

void PatchCommandListCreation(void* device) {
  if (device == nullptr || g_origCreateCommandList != nullptr) return;
  void** vtable = nullptr;
  std::memcpy(&vtable, device, sizeof(vtable));
  if (vtable == nullptr) return;
  const ModuleRange d3d12 = FindD3D12Range();
  void* target = vtable[kVtableCreateCommandList / sizeof(void*)];
  const uintptr_t value = reinterpret_cast<uintptr_t>(target);
  if (target == nullptr || d3d12.start == 0 || value < d3d12.start || value >= d3d12.end) return;
  g_origCreateCommandList = reinterpret_cast<FnCreateCommandList>(target);
  DWORD previous = 0;
  if (VirtualProtect(&vtable[kVtableCreateCommandList / sizeof(void*)], sizeof(void*),
                     PAGE_READWRITE, &previous) == 0) {
    g_origCreateCommandList = nullptr;
    return;
  }
  vtable[kVtableCreateCommandList / sizeof(void*)] = reinterpret_cast<void*>(&HookCreateCommandList);
  VirtualProtect(&vtable[kVtableCreateCommandList / sizeof(void*)], sizeof(void*), previous,
                 &previous);
  _MESSAGE("%s: texture content - CreateCommandList hooked on device at %p", kPluginName, target);

  if (g_origCreateCommandQueue == nullptr) {
    void* queueTarget = vtable[kVtableCreateCommandQueue / sizeof(void*)];
    const uintptr_t queueValue = reinterpret_cast<uintptr_t>(queueTarget);
    if (queueTarget != nullptr && queueValue >= d3d12.start && queueValue < d3d12.end) {
      DWORD old = 0;
      if (VirtualProtect(&vtable[kVtableCreateCommandQueue / sizeof(void*)], sizeof(void*),
                         PAGE_READWRITE, &old) != 0) {
        g_origCreateCommandQueue = reinterpret_cast<FnCreateCommandQueue>(queueTarget);
        vtable[kVtableCreateCommandQueue / sizeof(void*)] =
            reinterpret_cast<void*>(&HookCreateCommandQueue);
        VirtualProtect(&vtable[kVtableCreateCommandQueue / sizeof(void*)], sizeof(void*), old,
                       &old);
        _MESSAGE("%s: texture content - CreateCommandQueue hooked on device at %p", kPluginName,
                 queueTarget);
      }
    }
  }
}

constexpr uintptr_t kVtableGetDescriptorHandleIncrementSize = 0x78;
constexpr uintptr_t kVtableCreateShaderResourceView = 0x90;
constexpr uintptr_t kVtableCopyDescriptorsSimple = 0xC0;
std::atomic<uint32_t> g_srvDescriptorSize{0};

uint64_t g_srvGeneration = 0;

std::mutex g_originalSrvMutex;
table_route::ViewPages g_viewPages;

bool FindOriginalShaderResourceView(uintptr_t handle, D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                    uintptr_t* resource) {
  std::lock_guard lock(g_originalSrvMutex);
  const auto step = g_srvDescriptorSize.load(std::memory_order_relaxed);
  if (!step) return false;
  const auto* view = g_viewPages.Find(handle, step);
  if (!view || !view->resource) return false;
  if (desc) *desc = view->desc;
  if (resource) *resource = view->resource;
  return true;
}

using FnCreateShaderResourceView = void (*)(void* self, void* resource,
                                            const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                            uint64_t destination);
using FnCopyDescriptorsSimple = void (*)(void* self, uint32_t count, uint64_t destination,
                                         uint64_t source, uint32_t heapType);
using FnGetDescriptorHandleIncrementSize = uint32_t (*)(void* self, uint32_t heapType);
FnCreateShaderResourceView g_origCreateShaderResourceView = nullptr;
FnCopyDescriptorsSimple g_origCopyDescriptorsSimple = nullptr;

void RememberOriginalShaderResourceView(uintptr_t destination, uintptr_t resource,
                                        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
  const auto step = g_srvDescriptorSize.load(std::memory_order_acquire);
  if (!step || !destination) return;
  try {
    std::lock_guard lock(g_originalSrvMutex);
    table_route::View view{};
    if (resource && desc) view = {resource, *desc, ++g_srvGeneration};
    g_viewPages.Store(destination, step, view);
  } catch (...) {}
}

void HookCreateShaderResourceView(void* self, void* resource,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                  uint64_t destination) {
  const FnCreateShaderResourceView original = g_origCreateShaderResourceView;
  if (original == nullptr) return;
  original(self, resource, desc, destination);
  RememberOriginalShaderResourceView(destination, reinterpret_cast<uintptr_t>(resource), desc);
}

// The staging table is mutable. Learn its identity during an armed token, then
// confirm the exact destination and reflected pass at DrawIndexedInstanced.
struct RoutePlan {
  table_route::Table table;
  uintptr_t package = 0;
  uint64_t psHash = 0;
  uint32_t mask = 0;
  uint32_t readyCount = 0;
};
struct RouteState {
  table_route::Candidates pending;
  table_route::TokenBinding binding;
  RoutePlan plans[16];
  uint32_t next = 0;
  ID3D12DescriptorHeap* heap = nullptr;
  uintptr_t base = 0;
  ~RouteState() { if (heap) heap->Release(); }
};
thread_local RouteState g_route;
std::atomic<uint64_t> g_candidates{}, g_confirmed{}, g_routed{}, g_mismatch{}, g_unmatched{};
std::atomic<uint64_t> g_noTable{}, g_badBind{}, g_badPass{}, g_multiple{}, g_short{}, g_long{};
std::atomic<uint64_t> g_variants{}, g_extraCopies{};
std::atomic<uint64_t> g_multiOK{}, g_overflow{};

uintptr_t PrepareTable(void* device, uintptr_t dst, uintptr_t src, uint32_t count, uint32_t step) {
  auto& state = g_route;
  table_route::Table table;
  table.source = src;
  table.destination = dst;
  table.count = count;
  {
    std::lock_guard lock(g_originalSrvMutex);
    for (uint32_t i = 0; i < count; ++i) {
      if (!(table_route::Mask(count) & (1u << i))) continue;
      if (const auto* view = g_viewPages.Find(src + step * i, step)) table.views[i] = *view;
    }
  }
  // CBV copies of length two precede both material passes.
  if (!table.IsMaterial()) return src;
  if (state.pending.size) ++g_extraCopies;
  auto* candidate = state.pending.Add(table);
  if (!candidate) { ++g_overflow; return src; }
  ++g_candidates;
  if (!state.base) return src;
  TextureOverrideArm arms[16];
  const auto n = ArmedTextureOverrides(arms, 16);
  if (!n) return src;
  for (uint32_t j = 0; j < 16; ++j) {
    const auto& plan = state.plans[j];
    if (!plan.mask || plan.readyCount != n || plan.package != arms[0].packageId ||
        !plan.table.Matches(table)) continue;
    // Copy unmodified slots (including the t5 buffer) from the live CPU source.
    const uintptr_t scratch = state.base + 16 * table_route::kMax * step;
    g_origCopyDescriptorsSimple(device, count, scratch, src, 0);
    for (uint32_t i = 0; i < count; ++i) {
      if (!(plan.mask & (1u << i))) continue;
      const auto view = state.base + (j * table_route::kMax + i) * step;
      g_origCopyDescriptorsSimple(device, 1, scratch + step * i, view, 0);
    }
    candidate->applied = static_cast<int>(j);
    ++g_routed;
    return scratch;
  }
  return src;
}

void TrackTableCopy(uintptr_t dst, uintptr_t src, uint32_t count, uint32_t step) {
  // One lock per range, no saturated linear-probe cache. Preserve original
  // provenance even for a redirected copy, so F12 sees the engine resources.
  std::lock_guard lock(g_originalSrvMutex);
  g_viewPages.Copy(dst, src, count, step);
}

void HookCopyDescriptorsSimple(void* self, uint32_t count, uint64_t destination, uint64_t source,
                               uint32_t heapType) {
  const FnCopyDescriptorsSimple original = g_origCopyDescriptorsSimple;
  if (original == nullptr) return;
  if (heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV ||
      g_benchMode.load(std::memory_order_acquire) == BenchMode::C) {
    original(self, count, destination, source, heapType);
    return;
  }
  const auto step = g_srvDescriptorSize.load(std::memory_order_acquire);
  uintptr_t selected = source;
  try {
    if (step && table_route::Mask(count) && HasArmedTextures()) {
      selected = PrepareTable(self, destination, source, count, step);
    }
  } catch (...) { selected = source; }
  original(self, count, destination, selected, heapType);
  // F12 needs the engine source, never the temporary replacement table.
  if (step && source != destination) {
    try { TrackTableCopy(destination, source, count, step); } catch (...) {}
  }
}

void PatchShaderResourceView(void* device) {
  if (device == nullptr || g_origCreateShaderResourceView != nullptr) return;
  void** vtable = nullptr;
  std::memcpy(&vtable, device, sizeof(vtable));
  if (vtable == nullptr) return;
  const ModuleRange d3d12 = FindD3D12Range();
  void* target = vtable[kVtableCreateShaderResourceView / sizeof(void*)];
  void* copy = vtable[kVtableCopyDescriptorsSimple / sizeof(void*)];
  const uintptr_t value = reinterpret_cast<uintptr_t>(target);
  const uintptr_t copyValue = reinterpret_cast<uintptr_t>(copy);
  if (target == nullptr || copy == nullptr || d3d12.start == 0 || value < d3d12.start ||
      value >= d3d12.end || copyValue < d3d12.start || copyValue >= d3d12.end) return;

  const auto getIncrement = reinterpret_cast<FnGetDescriptorHandleIncrementSize>(
      vtable[kVtableGetDescriptorHandleIncrementSize / sizeof(void*)]);
  if (getIncrement == nullptr) return;
  g_srvDescriptorSize.store(getIncrement(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV),
                            std::memory_order_release);

  g_origCreateShaderResourceView = reinterpret_cast<FnCreateShaderResourceView>(target);
  DWORD previous = 0;
  if (VirtualProtect(&vtable[kVtableCreateShaderResourceView / sizeof(void*)], sizeof(void*),
                     PAGE_READWRITE, &previous) == 0) {
    g_origCreateShaderResourceView = nullptr;
    return;
  }
  vtable[kVtableCreateShaderResourceView / sizeof(void*)] =
      reinterpret_cast<void*>(&HookCreateShaderResourceView);
  VirtualProtect(&vtable[kVtableCreateShaderResourceView / sizeof(void*)], sizeof(void*), previous,
                 &previous);

  g_origCopyDescriptorsSimple = reinterpret_cast<FnCopyDescriptorsSimple>(copy);
  if (VirtualProtect(&vtable[kVtableCopyDescriptorsSimple / sizeof(void*)], sizeof(void*),
                     PAGE_READWRITE, &previous) == 0) {
    g_origCopyDescriptorsSimple = nullptr;
    return;
  }
  vtable[kVtableCopyDescriptorsSimple / sizeof(void*)] =
      reinterpret_cast<void*>(&HookCopyDescriptorsSimple);
  VirtualProtect(&vtable[kVtableCopyDescriptorsSimple / sizeof(void*)], sizeof(void*), previous,
                 &previous);
  _MESSAGE("%s: texture content - SRV creation/copy hooked at %p / %p, increment=%u", kPluginName,
           target, copy, g_srvDescriptorSize.load(std::memory_order_acquire));
}

long HookD3D12CreateDevice(void* adapter, uint32_t minFeatureLevel, const Guid* iid,
                           void** device) {
  const FnD3D12CreateDevice original = g_origCreateDevice;
  if (original == nullptr) return -1;
  const long result = original(adapter, minFeatureLevel, iid, device);
  if (result >= 0 && device != nullptr && *device != nullptr) {
    PatchShaderResourceView(*device);
    SetD3D12Device(reinterpret_cast<uintptr_t>(*device));
  }
  return result;
}

}  // namespace

void ResetTableCandidate() {
  g_route.pending.Reset();
  g_route.binding = {};
}

void ObserveMaterialBinding(void* list, uintptr_t cpu) {
  g_route.binding = {list, cpu};
}

void ConfirmTableCandidate(void* list, uint64_t psHash, uint32_t mask) {
  auto& state = g_route;
  const auto* selected = state.pending.Bound(state.binding, list);
  const bool multiple = state.pending.size > 1;
  if (!selected) {
    ++g_unmatched;
    if (!state.pending.size) { ++g_noTable; return; }
    for (uint32_t i = 0; i < state.pending.size; ++i) {
      const int slot = state.pending.entries[i].applied;
      if (slot < 0) continue;
      state.plans[slot].mask = 0;
      ++g_mismatch;
      if (multiple) ++g_multiple;
      else ++g_badBind;
    }
    return;
  }
  const auto& table = selected->table;
  const bool exact = psHash && mask == table_route::Mask(table.count);
  const auto materialPass = table_route::MaterialPass(psHash, table.count, mask);
  if (selected->applied >= 0) {
    auto& used = state.plans[selected->applied];
    if (!exact || used.psHash != materialPass) {
      ++g_badPass;
      if (g_mismatch.fetch_add(1) < 12) {
        _MESSAGE("%s: route mismatch n=%u multiple=%d bound=1 mask=%X ps=%llX expected=%llX",
                 kPluginName, table.count, multiple, mask, psHash, used.psHash);
      }
      used.mask = 0;
    } else {
      if (multiple) ++g_multiOK;
      if (psHash != materialPass) ++g_variants;
      if (table.count == 2) ++g_short;
      else ++g_long;
    }
    return;
  }
  if (!exact) { ++g_unmatched; return; }
  TextureOverrideArm arms[16];
  const uint32_t n = ArmedTextureOverrides(arms, 16);
  auto* device = reinterpret_cast<ID3D12Device*>(D3D12Device());
  if (!n || !device || !g_origCreateShaderResourceView) return;
  if (!state.heap) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 17 * table_route::kMax;
    if (FAILED(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&state.heap)))) return;
    state.base = state.heap->GetCPUDescriptorHandleForHeapStart().ptr;
  }
  const uint32_t slot = state.next++ % 16;
  auto& plan = state.plans[slot];
  plan = {};
  plan.package = arms[0].packageId;
  plan.readyCount = n;
  plan.psHash = materialPass;
  plan.table = table;
  const auto step = g_srvDescriptorSize.load(std::memory_order_relaxed);
  for (uint32_t j = 0; j < n; ++j) {
    const auto& arm = arms[j];
    const auto i = arm.shaderRegister;
    if (arm.packageId != plan.package || i >= table.count || arm.registerSpace ||
        arm.replaceCube || !(mask & (1u << i)) || i == 5) continue;
    if (arm.psHash != psHash && arm.psHash != materialPass &&
        !(i == 0 && (arm.packagePsHash == psHash || arm.packagePsHash == materialPass))) continue;
    auto view = table.views[i].desc;
    if (!table_route::ReplacementView(view, static_cast<DXGI_FORMAT>(arm.replaceFormat),
                                      arm.replaceArraySize, arm.replaceMips)) continue;
    g_origCreateShaderResourceView(device, reinterpret_cast<void*>(arm.resource), &view,
        state.base + (slot * table_route::kMax + i) * step);
    plan.mask |= 1u << i;
  }
  if (plan.mask && g_confirmed.fetch_add(1) < 24) {
    _MESSAGE("%s: table learned ps=%llX count=%u replacementMask=%X", kPluginName,
             psHash, table.count, plan.mask);
  }
}

uint64_t ConfirmedTextureDraws() {
  return g_short.load(std::memory_order_relaxed) + g_long.load(std::memory_order_relaxed);
}

void ResumeTableTracking() {
  std::lock_guard lock(g_originalSrvMutex);
  g_viewPages.ClearCopies();
  g_benchMode.store(BenchMode::Normal, std::memory_order_release);
}

void LogTableRouting() {
  _MESSAGE("%s: table route candidates=%llu learned=%llu routed=%llu unmatched=%llu mismatch=%llu noTable=%llu badBind=%llu badPass=%llu multiple=%llu shortOK=%llu longOK=%llu variantOK=%llu extraCopies=%llu multiOK=%llu overflow=%llu",
           kPluginName, g_candidates.load(), g_confirmed.load(), g_routed.load(),
           g_unmatched.load(), g_mismatch.load(), g_noTable.load(), g_badBind.load(),
           g_badPass.load(), g_multiple.load(), g_short.load(), g_long.load(),
           g_variants.load(), g_extraCopies.load(), g_multiOK.load(), g_overflow.load());
}

void SetTextureCopySuppressed(bool suppressed) {
  g_textureCopySuppressed = suppressed;
}

// Installs the device hook for one already-loaded d3d12 module. Called as soon as the
// module exists (from the loader hook) and again from the worker as a fallback.
bool HookD3D12Module(void* module) {
  if (module == nullptr || g_deviceHooked.load(std::memory_order_acquire)) return false;
  void* target = reinterpret_cast<void*>(
      GetProcAddress(reinterpret_cast<HMODULE>(module), "D3D12CreateDevice"));
  if (target == nullptr) return false;
  if (g_deviceHooked.exchange(true, std::memory_order_acq_rel)) return true;
  SafetyHookInline hook =
      safetyhook::create_inline(target, reinterpret_cast<void*>(&HookD3D12CreateDevice));
  if (hook) {
    g_origCreateDevice = reinterpret_cast<FnD3D12CreateDevice>(hook.trampoline().address());
    _MESSAGE("%s: texture content - D3D12CreateDevice hooked in 0x%llX at %p", kPluginName,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(module)), target);
    return true;
  }
  _MESSAGE("%s: texture content - D3D12CreateDevice hook failed", kPluginName);
  g_deviceHooked.store(false, std::memory_order_release);
  return false;
}

// The plugin loads before d3d12.dll, so the device hook has to be armed from the loader:
// polling would race the game's own call to D3D12CreateDevice right after the load.
using FnLoadLibraryExW = void* (*)(const wchar_t* name, void* file, uint32_t flags);
using FnLoadLibraryW = void* (*)(const wchar_t* name);
FnLoadLibraryExW g_origLoadLibraryExW = nullptr;
FnLoadLibraryW g_origLoadLibraryW = nullptr;
std::atomic<bool> g_loaderHooked{false};

bool LooksLikeD3D12(const wchar_t* name) {
  if (name == nullptr) return false;
  const wchar_t* base = name;
  for (const wchar_t* p = name; *p != 0; ++p) {
    if (*p == L'\\' || *p == L'/') base = p + 1;
  }
  return _wcsicmp(base, L"d3d12.dll") == 0;
}

void* HookLoadLibraryExW(const wchar_t* name, void* file, uint32_t flags) {
  const FnLoadLibraryExW original = g_origLoadLibraryExW;
  if (original == nullptr) return nullptr;
  void* module = original(name, file, flags);
  if (module != nullptr && LooksLikeD3D12(name)) HookD3D12Module(module);
  return module;
}

void* HookLoadLibraryW(const wchar_t* name) {
  const FnLoadLibraryW original = g_origLoadLibraryW;
  if (original == nullptr) return nullptr;
  void* module = original(name);
  if (module != nullptr && LooksLikeD3D12(name)) HookD3D12Module(module);
  return module;
}

void InstallLoaderWatch() {
  if (g_loaderHooked.exchange(true, std::memory_order_acq_rel)) return;
  const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
  if (kernel == nullptr) return;
  if (void* target = reinterpret_cast<void*>(GetProcAddress(kernel, "LoadLibraryExW"))) {
    SafetyHookInline hook = safetyhook::create_inline(target,
                                                      reinterpret_cast<void*>(&HookLoadLibraryExW));
    if (hook) {
      g_origLoadLibraryExW = reinterpret_cast<FnLoadLibraryExW>(hook.trampoline().address());
      _MESSAGE("%s: texture content - LoadLibraryExW watched", kPluginName);
    }
  }
  if (void* target = reinterpret_cast<void*>(GetProcAddress(kernel, "LoadLibraryW"))) {
    SafetyHookInline hook =
        safetyhook::create_inline(target, reinterpret_cast<void*>(&HookLoadLibraryW));
    if (hook) {
      g_origLoadLibraryW = reinterpret_cast<FnLoadLibraryW>(hook.trampoline().address());
      _MESSAGE("%s: texture content - LoadLibraryW watched", kPluginName);
    }
  }
}

namespace {

// The game does not reach d3d12.dll through LoadLibrary (its loader call never fired for
// it), and by the time the worker retried, the device already existed. The import table,
// however, is in the exe from the first instruction: patching the D3D12CreateDevice thunk
// gives the device at the exact call, before any resource exists. That is the only entry
// point that is early enough for the copy hook to see a level's texture uploads.
FnD3D12CreateDevice g_realCreateDevice = nullptr;

FnD3D12CreateDevice ResolveRealCreateDevice() {
  if (g_realCreateDevice != nullptr) return g_realCreateDevice;
  HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
  if (d3d12 == nullptr) d3d12 = LoadLibraryW(L"d3d12.dll");
  if (d3d12 == nullptr) return nullptr;
  g_realCreateDevice =
      reinterpret_cast<FnD3D12CreateDevice>(GetProcAddress(d3d12, "D3D12CreateDevice"));
  return g_realCreateDevice;
}

long HookCreateDeviceViaIat(void* adapter, uint32_t minFeatureLevel, const Guid* iid,
                            void** device) {
  const FnD3D12CreateDevice original = ResolveRealCreateDevice();
  if (original == nullptr) return -1;
  const long result = original(adapter, minFeatureLevel, iid, device);
  if (result >= 0 && device != nullptr && *device != nullptr) {
    HookD3D12Module(nullptr);
    g_origCreateDevice = original;
    PatchShaderResourceView(*device);
    SetD3D12Device(reinterpret_cast<uintptr_t>(*device));
  }
  return result;
}

// Walks the import and delay-import tables of the main module and replaces the thunk whose
// name matches. Returns how many slots were patched.
uint32_t PatchImportSlot(const char* functionName, void* replacement) {
  const HMODULE exe = GetModuleHandleW(nullptr);
  if (exe == nullptr) return 0;
  auto* base = reinterpret_cast<uint8_t*>(exe);
  auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
  auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
  if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

  uint32_t patched = 0;
  auto patchThunks = [&](IMAGE_THUNK_DATA* original, IMAGE_THUNK_DATA* iat) {
    if (original == nullptr || iat == nullptr) return;
    for (; original->u1.AddressOfData != 0; ++original, ++iat) {
      if ((original->u1.Ordinal & IMAGE_ORDINAL_FLAG) != 0) continue;
      auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + original->u1.AddressOfData);
      if (import == nullptr || import->Name[0] == 0) continue;
      if (std::strcmp(reinterpret_cast<const char*>(import->Name), functionName) != 0) continue;
      DWORD previous = 0;
      if (VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &previous) == 0) continue;
      iat->u1.Function = reinterpret_cast<uintptr_t>(replacement);
      VirtualProtect(&iat->u1.Function, sizeof(void*), previous, &previous);
      ++patched;
    }
  };

  const auto& importDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (importDir.VirtualAddress != 0) {
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + importDir.VirtualAddress);
    for (; descriptor->Name != 0; ++descriptor) {
      auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
      auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(
          descriptor->OriginalFirstThunk != 0 ? base + descriptor->OriginalFirstThunk : nullptr);
      patchThunks(names, iat);
    }
  }

  const auto& delayDir =
      nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT];
  if (delayDir.VirtualAddress != 0) {
    auto* descriptor = reinterpret_cast<IMAGE_DELAYLOAD_DESCRIPTOR*>(base + delayDir.VirtualAddress);
    for (; descriptor->DllNameRVA != 0; ++descriptor) {
      auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->ImportAddressTableRVA);
      auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->ImportNameTableRVA);
      patchThunks(names, iat);
    }
  }
  return patched;
}

}  // namespace

void InstallTextureContentAtDeviceCreation() {
  InstallEngineViewHooks();
  const uint32_t patched =
      PatchImportSlot("D3D12CreateDevice", reinterpret_cast<void*>(&HookCreateDeviceViaIat));
  _MESSAGE("%s: texture content - D3D12CreateDevice import slots patched: %u", kPluginName, patched);
  InstallLoaderWatch();
  // d3d12.dll may already be there (or the hook may have missed it): try once now, and
  // keep trying from the worker until the device is hooked.
  HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
  if (d3d12 != nullptr) {
    HookD3D12Module(d3d12);
  } else {
    _MESSAGE("%s: texture content - d3d12.dll not loaded yet, loader is watched", kPluginName);
  }
}

namespace {

// A UPLOAD-heap texture is written by the CPU, so CopyTextureRegion never runs for it and
// the copy hook can not see its content. It can simply be read instead: Map, hash the block
// rows, Unmap. Called from the worker on the hotkey (Map/Unmap are safe from any thread).
void HashUploadHeapTextures() {
  const uintptr_t device = D3D12Device();
  if (device == 0) return;
  void** deviceVtable = nullptr;
  std::memcpy(&deviceVtable, reinterpret_cast<const void*>(device), sizeof(deviceVtable));
  if (deviceVtable == nullptr) return;
  using FnGetCopyableFootprints = void (*)(void* self, const void* desc, uint32_t first,
                                           uint32_t count, uint64_t baseOffset, void* layouts,
                                           uint32_t* numRows, uint64_t* rowSize,
                                           uint64_t* totalBytes);
  FnGetCopyableFootprints footprints = nullptr;
  std::memcpy(&footprints, reinterpret_cast<const uint8_t*>(deviceVtable) + 0x130,
              sizeof(footprints));
  if (footprints == nullptr) return;

  const uint32_t total = TextureInventoryCount();
  uint32_t upload = 0;
  uint32_t hashed = 0;
  uint32_t mapFailed = 0;
  uint32_t mapped_ok = 0;
  for (uint32_t i = 0; i < total; ++i) {
    TextureInfo info;
    if (!GetTextureInfo(i, &info)) continue;
    // Only UPLOAD-heap textures are mapped. Trying every texture was measured: a
    // DEFAULT-heap resource returns E_INVALIDARG (0x80070057) for Map, and some placed
    // resources in the inventory were already released, so dereferencing them raised inside
    // this loop and aborted the whole dump.
    if (info.heapType != 2 || info.resource == 0) continue;  // 2 = D3D12_HEAP_TYPE_UPLOAD
    ++upload;
    if (AlreadyRecorded(info.resource)) continue;
    if (BlockBytesForFormat(info.format) == 0) continue;

    // Rebuild the description from the inventory to ask D3D12 for the row pitch.
    struct LocalDesc {
      uint32_t dimension, alignment0;
      uint64_t alignment;
      uint64_t width;
      uint32_t height;
      uint16_t depthOrArraySize;
      uint16_t mipLevels;
      uint32_t format, sampleCount, sampleQuality, layout, flags;
    } desc{};
    desc.dimension = 3;  // TEXTURE2D
    desc.width = info.width;
    desc.height = info.height;
    desc.depthOrArraySize = 1;
    desc.mipLevels = static_cast<uint16_t>(info.mips);
    desc.format = info.format;
    desc.sampleCount = 1;
    desc.layout = 0;  // UNKNOWN

    struct Footprint {
      uint32_t format, width, height, depth, rowPitch;
    } footprint{};
    struct Layout {
      uint64_t offset;
      Footprint footprint;
    } layout{};
    uint32_t numRows = 0;
    uint64_t rowSize = 0;
    uint64_t totalBytes = 0;
    footprints(reinterpret_cast<void*>(device), &desc, 0, 1, 0, &layout, &numRows, &rowSize,
                &totalBytes);
    if (layout.footprint.rowPitch == 0) continue;

    void* vtable = nullptr;
    std::memcpy(&vtable, reinterpret_cast<const void*>(info.resource), sizeof(vtable));
    if (vtable == nullptr) continue;
    FnMap map = nullptr;
    FnUnmap unmap = nullptr;
    std::memcpy(&map, reinterpret_cast<const uint8_t*>(vtable) + kVtableResourceMap, sizeof(map));
    std::memcpy(&unmap, reinterpret_cast<const uint8_t*>(vtable) + kVtableResourceUnmap,
                sizeof(unmap));
    if (map == nullptr) continue;
    void* mapped = nullptr;
    const long mapResult = map(reinterpret_cast<void*>(info.resource), 0, nullptr, &mapped);
    if (mapResult < 0 || mapped == nullptr) {
      if (mapFailed < 6) {
        _MESSAGE("%s: readback 0x%llX %ux%u fmt %u heap %u -> map hr=0x%08lX data=%p", kPluginName,
                 static_cast<unsigned long long>(info.resource), info.width, info.height,
                 info.format, info.heapType, static_cast<unsigned long>(mapResult), mapped);
      }
      ++mapFailed;
      continue;
    }
    ++mapped_ok;
    const uint64_t hash = HashTextureContent(static_cast<const uint8_t*>(mapped) + layout.offset,
                                             info.width, info.height, info.format,
                                             layout.footprint.rowPitch);
    if (unmap != nullptr) unmap(reinterpret_cast<void*>(info.resource), 0, nullptr);
    if (hash == 0) continue;

    const uint32_t index = g_count.load(std::memory_order_relaxed);
    if (index < kMaxEntries) {
      ContentEntry& entry = g_entries[index];
      entry.hash = hash;
      entry.width = info.width;
      entry.height = info.height;
      entry.format = info.format;
      entry.mips = info.mips;
      entry.resource.store(info.resource, std::memory_order_release);
      g_count.store(index + 1, std::memory_order_release);
      ++hashed;
    }
  }
  if (upload != 0) {
    _MESSAGE("%s: texture content - readback: %u textures, %u mapped, %u hashed, %u map failed",
             kPluginName, upload, mapped_ok, hashed, mapFailed);
  }
}

}  // namespace

void InstallResourceConstructorHooks(ID3D12Device* device) {
  PatchReservedResource(device);
  PatchCommandListCreation(device);
}

bool D3D12DeviceHookLive() {
  return g_deviceHooked.load(std::memory_order_acquire) && g_origCreateDevice != nullptr;
}

bool FindShaderResourceViewDesc(uintptr_t handle, D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
  return FindOriginalShaderResourceView(handle, desc, nullptr);
}

uintptr_t FindShaderResourceViewResource(uintptr_t handle) {
  uintptr_t resource = 0;
  FindOriginalShaderResourceView(handle, nullptr, &resource);
  return resource;
}


namespace {

using FnEngineCreateShaderResourceView = int64_t (*)(uintptr_t destination, uintptr_t view);
FnEngineCreateShaderResourceView g_origEngineCreateShaderResourceView = nullptr;
SafetyHookInline g_engineCreateShaderResourceViewHook;

int64_t HookEngineCreateShaderResourceView(uintptr_t destination, uintptr_t view) {
  const FnEngineCreateShaderResourceView original = g_origEngineCreateShaderResourceView;
  if (original == nullptr) return 0;
  if (view != 0) {
    uintptr_t resource = 0;
    std::memcpy(&resource, reinterpret_cast<const void*>(view + 0x08), sizeof(resource));
    RememberOriginalShaderResourceView(
        destination, resource,
        reinterpret_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(view + 0x50));
  }
  return original(destination, view);
}

}  // namespace

void InstallEngineViewHooks() {
  static bool attempted = false;
  if (attempted) return;
  attempted = true;
  // The wrapper that forwards a view creation to the D3D12 vtable. Its body is duplicated once in
  // the image with identical bytes, so the pattern runs past the ret into the next function to
  // stay unique - a copy that nothing calls would look like a hook that never fires.
  constexpr const char* kSigEngineCreateSrv =
      "48 83 EC 28 48 8B 02 4C 8D 42 50 48 8B 52 08 4C 8B C9 48 8B C8 4C 8B 10 "
      "41 FF 92 90 00 00 00 33 C0 48 83 C4 28 C3 CC CC 48 83 EC 38 48 8B 02 4C";
  const uintptr_t target =
      ResolveFn("GfxCreateShaderResourceView", kSigEngineCreateSrv, 0x2F03FA8);
  if (target == 0) return;
  g_engineCreateShaderResourceViewHook = safetyhook::create_inline(
      reinterpret_cast<void*>(target), reinterpret_cast<void*>(&HookEngineCreateShaderResourceView));
  if (g_engineCreateShaderResourceViewHook) {
    g_origEngineCreateShaderResourceView =
        reinterpret_cast<FnEngineCreateShaderResourceView>(
            g_engineCreateShaderResourceViewHook.trampoline().address());
    _MESSAGE("%s: engine SRV view hook installed at 0x%llX", kPluginName,
             static_cast<unsigned long long>(target));
  } else {
    _MESSAGE("%s: engine SRV view hook failed", kPluginName);
  }
}
