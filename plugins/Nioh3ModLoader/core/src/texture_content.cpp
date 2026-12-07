#include "texture_content.h"

#include <HookUtils.h>

#include <d3d12.h>

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "config.h"
#include "descriptor_probe.h"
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
// Slot 18 of ID3D12GraphicsCommandList. This is the only API that is legal for uploading into a
// D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE (tiled) resource, so if the engine's streaming
// uploads are not going through CopyTextureRegion this is where they have to be.
constexpr uintptr_t kVtableCopyTiles = 0x90;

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
using FnCopyTiles = void (*)(void* self, void* tiledResource, const void* startCoordinate,
                             const void* regionSize, void* buffer, uint64_t bufferOffset,
                             uint32_t flags);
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
FnCopyTiles g_origCopyTiles = nullptr;
std::atomic<uint64_t> g_copyTilesCalls{0};
std::atomic<uint32_t> g_copyTilesLog{0};
TiledUploadObserver g_tiledUploadObserver = nullptr;
// Asked before an engine upload into a texture the mod has written: returning true drops the
// upload, so the engine cannot put its own tiles back.
TiledUploadBlocker g_tiledUploadBlocker = nullptr;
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
std::atomic<uint32_t> g_copies{0};
// Where the destination that IS in our texture set gets filtered out. Without these the log
// only said '0 hashed' and there was no way to tell which condition rejected the copies.
std::atomic<uint32_t> g_inSet{0};
std::atomic<uint32_t> g_inSetType1{0};
std::atomic<uint32_t> g_inSetSub0{0};
std::atomic<uint32_t> g_inSetBc{0};
std::atomic<uint32_t> g_srcType0{0};

// Resource-to-resource copies: dst <- src. The data chain for a texture is
// buffer -> staging texture -> the texture the shader samples, so knowing who copied from
// whom is what turns a hashed staging texture into the final resource.
struct Derivation {
  uintptr_t dst;
  uintptr_t src;
};
constexpr uint32_t kMaxDerivations = 32768;  // one level's copies alone filled 8192
Derivation g_derivations[kMaxDerivations];
std::atomic<uint32_t> g_derivationCount{0};

void RecordDerivation(uintptr_t dst, uintptr_t src) {
  if (dst == 0 || src == 0 || dst == src) return;
  const uint32_t index = g_derivationCount.load(std::memory_order_relaxed);
  if (index >= kMaxDerivations) return;
  g_derivations[index].dst = dst;
  g_derivations[index].src = src;
  g_derivationCount.store(index + 1, std::memory_order_release);
}
std::atomic<uint32_t> g_srcNull{0};
std::atomic<uint32_t> g_partial{0};
std::atomic<uint32_t> g_notKnown{0};
std::atomic<uint32_t> g_hashZero{0};
std::atomic<uint32_t> g_ok{0};
std::atomic<uint32_t> g_geometryLogged{0};
std::atomic<uint32_t> g_inSetTooBig{0};
std::atomic<uint32_t> g_alreadyDone{0};
std::atomic<uint64_t> g_hashedBytes{0};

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
      if (inSet) g_inSet.fetch_add(1, std::memory_order_relaxed);
      if (inSet && dstLocation->type != 0) g_inSetType1.fetch_add(1, std::memory_order_relaxed);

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
        if (subresource != 0) {
          g_inSetSub0.fetch_add(1, std::memory_order_relaxed);
        } else if (srcLocation->type != 1) {
          g_srcType0.fetch_add(1, std::memory_order_relaxed);  // copy from another resource
          RecordDerivation(dstResource, reinterpret_cast<uintptr_t>(srcLocation->resource));
        } else if (srcLocation->resource == nullptr) {
          g_srcNull.fetch_add(1, std::memory_order_relaxed);
        } else if (AlreadyRecorded(dstResource)) {
          g_alreadyDone.fetch_add(1, std::memory_order_relaxed);
        } else {
          uint32_t width = 0, height = 0, mips = 0, format = 0;
          if (!IsKnownTexture(dstResource, &width, &height, &mips, &format)) {
            g_notKnown.fetch_add(1, std::memory_order_relaxed);
          } else if (BlockBytesForFormat(format) == 0) {
            g_inSetBc.fetch_add(1, std::memory_order_relaxed);
          } else if (g_geometryLogged.fetch_add(1, std::memory_order_relaxed) < 24) {
            _MESSAGE("%s: copy dst=0x%llX %ux%u fmt %u mips %u | src %ux%u off=0x%llX pitch=%u sub=%u",
                     kPluginName, static_cast<unsigned long long>(dstResource), width, height,
                     format, mips, srcLocation->width, srcLocation->height,
                     static_cast<unsigned long long>(srcLocation->offset), srcLocation->rowPitch,
                     subresource);
          }
          if (srcLocation->width != width || srcLocation->height != height) {
            // The engine splits a large upload into several copies (row bands or blocks).
            // Hashing the first one would hash a fragment, so only a footprint that covers
            // the whole mip 0 is accepted.
            g_partial.fetch_add(1, std::memory_order_relaxed);
          } else {
            const uint64_t rowPitch = srcLocation->rowPitch;
            const uint64_t span = rowPitch * srcLocation->height;
            if (span == 0 || span > kMaxHashBytes) {
              g_inSetTooBig.fetch_add(1, std::memory_order_relaxed);
            } else {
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
                    g_hashedBytes.fetch_add(span, std::memory_order_relaxed);
                    g_ok.fetch_add(1, std::memory_order_relaxed);
                  } else {
                    g_hashZero.fetch_add(1, std::memory_order_relaxed);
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
  if (g_tiledUploadBlocker != nullptr && g_config.textureBlockEngineUploads && dst != nullptr) {
    const auto* dstLocation = static_cast<const CopyLocation*>(dst);
    const auto blockedResource = reinterpret_cast<uintptr_t>(dstLocation->resource);
    if (blockedResource != 0 && g_tiledUploadBlocker(blockedResource)) {
      static std::atomic<uint64_t> blockedLog{0};
      if (blockedLog.fetch_add(1, std::memory_order_relaxed) < 16) {
        _MESSAGE("%s: blocked engine upload into mod texture resource=0x%llX", kPluginName,
                 static_cast<unsigned long long>(blockedResource));
      }
      return;
    }
  }
  original(self, dst, dstX, dstY, dstZ, src, box);
}

// CopyResource / CopyBufferRegion. Neither carries a footprint, so they cannot be hashed,
// but they do tell us that the destination came from the source - which is what links a
// hashed staging resource to the texture a shader samples.
void HookCopyResource(void* self, void* dst, void* src) {
  const FnCopyResource original = g_origCopyResource;
  if (original == nullptr) return;
  try {
    const uintptr_t dstResource = reinterpret_cast<uintptr_t>(dst);
    bool inSet = InTextureSet(dstResource);
    if (!inSet && g_setBuiltCount.load(std::memory_order_acquire) != TextureInventoryCount()) {
      ::EnsureTextureContentSet();
      inSet = InTextureSet(dstResource);
    }
    if (inSet) {
      RecordDerivation(dstResource, reinterpret_cast<uintptr_t>(src));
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
  try {
    const uintptr_t dstResource = reinterpret_cast<uintptr_t>(dst);
    if (InTextureSet(dstResource)) {
      RecordDerivation(dstResource, reinterpret_cast<uintptr_t>(src));
      g_copyResourceEdges.fetch_add(1, std::memory_order_relaxed);
    }
  } catch (...) {
  }
  original(self, dst, dstOffset, src, srcOffset, bytes);
}

// CopyTiles carries the data for tiled (64KB swizzled) resources. Nothing else can populate them,
// so seeing these is what would explain - and let us fix - mip 0 tiles that read back as zeros.
void HookCopyTiles(void* self, void* tiledResource, const void* startCoordinate,
                   const void* regionSize, void* buffer, uint64_t bufferOffset, uint32_t flags) {
  const FnCopyTiles original = g_origCopyTiles;
  if (original == nullptr) return;
  const uintptr_t resource = reinterpret_cast<uintptr_t>(tiledResource);
  try {
    g_copyTilesCalls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t index = g_copyTilesLog.fetch_add(1, std::memory_order_relaxed);
    if (index < 24 || resource == DiagnosticTextureResource()) {
      uint32_t tiles = 0;
      uint32_t subresource = 0;
      if (regionSize != nullptr) {
        const auto* size = static_cast<const D3D12_TILE_REGION_SIZE*>(regionSize);
        tiles = size->UseBox != 0 ? size->Width * size->Height * size->Depth : size->NumTiles;
      }
      if (startCoordinate != nullptr) {
        subresource =
            static_cast<const D3D12_TILED_RESOURCE_COORDINATE*>(startCoordinate)->Subresource;
      }
      _MESSAGE("%s: copy tiles resource=0x%llX sub=%u tiles=%u buffer=0x%llX offset=0x%llX flags=0x%X total=%llu",
               kPluginName, static_cast<unsigned long long>(resource), subresource, tiles,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(buffer)),
               static_cast<unsigned long long>(bufferOffset), flags,
               static_cast<unsigned long long>(g_copyTilesCalls.load()));
    }
  } catch (...) {
  }
  uint32_t uploadedSubresource = UINT32_MAX;
  if (startCoordinate != nullptr) {
    uploadedSubresource =
        static_cast<const D3D12_TILED_RESOURCE_COORDINATE*>(startCoordinate)->Subresource;
  }
  original(self, tiledResource, startCoordinate, regionSize, buffer, bufferOffset, flags);
  if (g_tiledUploadObserver != nullptr) g_tiledUploadObserver(resource, uploadedSubresource);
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
  // Only remembers the pointer: the patch is applied by the worker, never from the replay
  // thread in the middle of recording. Kept up to date rather than latched, so a field that
  // was still empty on the first token is not remembered as the answer.
  if (commandList == nullptr) return;
  void* vtable = nullptr;
  std::memcpy(&vtable, commandList, sizeof(vtable));
  if (vtable == nullptr) return;
  g_commandList.store(commandList, std::memory_order_release);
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
  _MESSAGE("%s: texture content - set rebuilt with %u of %u textures", kPluginName, inserted, known);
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
  patchSlot(kVtableCopyTiles, reinterpret_cast<void*>(&HookCopyTiles),
            reinterpret_cast<void**>(&g_origCopyTiles));

  // The renderer binds descriptors per draw on this same list; the probe watches that.
  PatchDescriptorProbe(vtable, d3d12.start, d3d12.end);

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
        // A reserved resource gets its pixels from whatever tiles are mapped right now. When the
        // engine re-maps a region it can therefore put the original image back without copying
        // anything at all, which is why the mod reverted with no upload to observe. Tell the mod
        // that this texture has to be written again.
        if (g_tiledUploadObserver != nullptr) {
          g_tiledUploadObserver(reinterpret_cast<uintptr_t>(resource), subresource);
        }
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
constexpr uint32_t kSrvSlots = 65536;

struct SrvRecord {
  std::atomic<uintptr_t> handle{0};
  std::atomic<uintptr_t> resource{0};
  std::atomic<bool> valid{false};
  std::atomic<bool> busy{false};
  D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
};

SrvRecord g_srvRecords[kSrvSlots];
std::atomic<uint32_t> g_srvDescriptorSize{0};

struct OriginalSrvRecord {
  uintptr_t resource = 0;
  D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
};

std::mutex g_originalSrvMutex;
std::unordered_map<uintptr_t, OriginalSrvRecord> g_originalSrv;
std::unordered_set<uintptr_t> g_frozenSrv;

void RememberOriginalShaderResourceView(uintptr_t handle, uintptr_t resource,
                                        const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
  if (handle == 0 || resource == 0 || desc == nullptr) return;
  std::lock_guard lock(g_originalSrvMutex);
  if (g_frozenSrv.contains(handle)) return;
  g_originalSrv[handle] = {resource, *desc};
}

bool FindOriginalShaderResourceView(uintptr_t handle, D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                    uintptr_t* resource) {
  std::lock_guard lock(g_originalSrvMutex);
  const auto it = g_originalSrv.find(handle);
  if (it == g_originalSrv.end()) return false;
  if (desc != nullptr) *desc = it->second.desc;
  if (resource != nullptr) *resource = it->second.resource;
  return true;
}

void FreezeCachedShaderResourceView(uintptr_t handle) {
  if (handle == 0) return;
  std::lock_guard lock(g_originalSrvMutex);
  g_frozenSrv.insert(handle);
}

using FnCreateShaderResourceView = void (*)(void* self, void* resource,
                                            const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                            uint64_t destination);
using FnCopyDescriptorsSimple = void (*)(void* self, uint32_t count, uint64_t destination,
                                         uint64_t source, uint32_t heapType);
using FnGetDescriptorHandleIncrementSize = uint32_t (*)(void* self, uint32_t heapType);
FnCreateShaderResourceView g_origCreateShaderResourceView = nullptr;
FnCopyDescriptorsSimple g_origCopyDescriptorsSimple = nullptr;
SrvSubstitutionCallback g_srvSubstitution = nullptr;
DescriptorCopyObserver g_descriptorCopyObserver = nullptr;
thread_local bool g_copySuppressed = false;

void StoreShaderResourceView(uintptr_t destination, uintptr_t resource,
                             const D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
  if (destination == 0 || resource == 0 || desc == nullptr) return;
  RememberOriginalShaderResourceView(destination, resource, desc);
  uint32_t slot = static_cast<uint32_t>((destination >> 5) & (kSrvSlots - 1));
  for (uint32_t probe = 0; probe < 256; ++probe) {
    SrvRecord& record = g_srvRecords[slot];
    const uintptr_t stored = record.handle.load(std::memory_order_acquire);
    if (stored != 0 && stored != destination && record.valid.load(std::memory_order_acquire)) {
      slot = (slot + 1) & (kSrvSlots - 1);
      continue;
    }
    while (record.busy.exchange(true, std::memory_order_acquire)) YieldProcessor();
    const uintptr_t current = record.handle.load(std::memory_order_relaxed);
    if (current == 0 || current == destination ||
        !record.valid.load(std::memory_order_relaxed)) {
      record.valid.store(false, std::memory_order_relaxed);
      record.handle.store(destination, std::memory_order_relaxed);
      record.resource.store(resource, std::memory_order_relaxed);
      std::memcpy(&record.desc, desc, sizeof(record.desc));
      record.valid.store(true, std::memory_order_release);
      record.busy.store(false, std::memory_order_release);
      return;
    }
    record.busy.store(false, std::memory_order_release);
    slot = (slot + 1) & (kSrvSlots - 1);
  }
}

void HookCreateShaderResourceView(void* self, void* resource,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                  uint64_t destination) {
  const FnCreateShaderResourceView original = g_origCreateShaderResourceView;
  if (original == nullptr) return;
  void* created = resource;
  D3D12_SHADER_RESOURCE_VIEW_DESC substituted{};
  const D3D12_SHADER_RESOURCE_VIEW_DESC* createdDesc = desc;
  if (g_srvSubstitution != nullptr && resource != nullptr && desc != nullptr) {
    substituted = *desc;
    uintptr_t replacement = 0;
    if (g_srvSubstitution(reinterpret_cast<uintptr_t>(resource), substituted, replacement) &&
        replacement != 0) {
      created = reinterpret_cast<void*>(replacement);
      createdDesc = &substituted;
      if (g_config.srvStackLog) {
        static std::atomic<uint64_t> substituteLog{0};
        if (substituteLog.fetch_add(1, std::memory_order_relaxed) < 24) {
          _MESSAGE("%s: srv substituted 0x%llX -> 0x%llX dst=0x%llX", kPluginName,
                   static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resource)),
                   static_cast<unsigned long long>(replacement),
                   static_cast<unsigned long long>(destination));
        }
      }
    }
  }
  if (g_config.srvStackLog) {
    static std::atomic<uint64_t> stackLog{0};
    static const uintptr_t gameBase = []() -> uintptr_t {
      return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    }();
    static std::atomic<bool> baseLogged{false};
    if (!baseLogged.exchange(true, std::memory_order_acq_rel)) {
      _MESSAGE("%s: srv stack log on, game base=0x%llX", kPluginName,
               static_cast<unsigned long long>(gameBase));
    }
    if (stackLog.fetch_add(1, std::memory_order_relaxed) < 600) {
      void* frames[10] = {};
      const USHORT depth = CaptureStackBackTrace(2, 10, frames, nullptr);
      char text[512] = {};
      size_t used = 0;
      for (USHORT i = 0; i < depth && i < 10; ++i) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(frames[i]);
        int written = 0;
        if (gameBase != 0 && address > gameBase && address - gameBase < (256ull << 20)) {
          written = std::snprintf(text + used, sizeof(text) - used, " +%llX",
                                  static_cast<unsigned long long>(address - gameBase));
        } else {
          written = std::snprintf(text + used, sizeof(text) - used, " %llX",
                                  static_cast<unsigned long long>(address));
        }
        if (written <= 0 || used + static_cast<size_t>(written) >= sizeof(text)) break;
        used += static_cast<size_t>(written);
      }
      // Callee-saved registers still hold the caller's values here, and the engine's material
      // builder keeps its material object in one of them; dumping them (plus a little memory at the
      // most pointer-like ones) identifies the structure without a debugger.
      CONTEXT context{};
      RtlCaptureContext(&context);
      const uint64_t candidates[6] = {context.Rbx, context.Rsi, context.Rdi, context.R12,
                                      context.R13, context.R14};
      char regs[256] = {};
      size_t regUsed = 0;
      for (int i = 0; i < 6; ++i) {
        regUsed += static_cast<size_t>(std::snprintf(regs + regUsed, sizeof(regs) - regUsed,
                                                     " r%d=0x%llX", i,
                                                     static_cast<unsigned long long>(candidates[i])));
      }
      char dump[640] = {};
      size_t dumpUsed = 0;
      for (int i = 0; i < 6 && dumpUsed + 48 < sizeof(dump); ++i) {
        const auto address = static_cast<uintptr_t>(candidates[i]);
        if (address < 0x10000 || (address & 7) != 0) continue;
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) != sizeof(info) ||
            info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0 ||
            (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                             PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) == 0) {
          continue;
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(address);
        dumpUsed += static_cast<size_t>(std::snprintf(dump + dumpUsed, sizeof(dump) - dumpUsed,
                                                      " r%d[", i));
        for (int k = 0; k < 4 && dumpUsed + 24 < sizeof(dump); ++k) {
          uint64_t value = 0;
          std::memcpy(&value, bytes + k * 8, sizeof(value));
          dumpUsed += static_cast<size_t>(std::snprintf(dump + dumpUsed, sizeof(dump) - dumpUsed,
                                                        " %llX",
                                                        static_cast<unsigned long long>(value)));
        }
        dumpUsed += static_cast<size_t>(std::snprintf(dump + dumpUsed, sizeof(dump) - dumpUsed,
                                                      " ]"));
      }
      _MESSAGE("%s: srv create res=0x%llX fmt=%u dim=%u dst=0x%llX regs:%s mem:%s frames:%s",
               kPluginName,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(resource)),
               createdDesc != nullptr ? static_cast<uint32_t>(createdDesc->Format) : 0u,
               createdDesc != nullptr ? static_cast<uint32_t>(createdDesc->ViewDimension) : 0u,
               static_cast<unsigned long long>(destination), regs, dump, text);
    }
  }
  original(self, created, createdDesc, destination);
  StoreShaderResourceView(static_cast<uintptr_t>(destination),
                          reinterpret_cast<uintptr_t>(created), createdDesc);
}

bool FindCachedShaderResourceView(uintptr_t handle, D3D12_SHADER_RESOURCE_VIEW_DESC* desc,
                                  uintptr_t* resource) {
  if (handle == 0) return false;
  uint32_t slot = static_cast<uint32_t>((handle >> 5) & (kSrvSlots - 1));
  for (uint32_t probe = 0; probe < 256; ++probe) {
    SrvRecord& record = g_srvRecords[slot];
    const uintptr_t stored = record.handle.load(std::memory_order_acquire);
    if (stored == 0) return false;
    if (stored == handle) {
      while (record.busy.exchange(true, std::memory_order_acquire)) YieldProcessor();
      const bool found = record.handle.load(std::memory_order_relaxed) == handle &&
                         record.valid.load(std::memory_order_relaxed);
      if (found) {
        if (desc != nullptr) std::memcpy(desc, &record.desc, sizeof(*desc));
        if (resource != nullptr) *resource = record.resource.load(std::memory_order_relaxed);
      }
      record.busy.store(false, std::memory_order_release);
      return found;
    }
    slot = (slot + 1) & (kSrvSlots - 1);
  }
  return false;
}

void InvalidateCachedShaderResourceView(uintptr_t handle) {
  if (handle == 0) return;
  uint32_t slot = static_cast<uint32_t>((handle >> 5) & (kSrvSlots - 1));
  for (uint32_t probe = 0; probe < 256; ++probe) {
    SrvRecord& record = g_srvRecords[slot];
    const uintptr_t stored = record.handle.load(std::memory_order_acquire);
    if (stored == 0) return;
    if (stored == handle) {
      while (record.busy.exchange(true, std::memory_order_acquire)) YieldProcessor();
      if (record.handle.load(std::memory_order_relaxed) == handle) {
        record.valid.store(false, std::memory_order_relaxed);
        record.resource.store(0, std::memory_order_relaxed);
      }
      record.busy.store(false, std::memory_order_release);
      return;
    }
    slot = (slot + 1) & (kSrvSlots - 1);
  }
}

void HookCopyDescriptorsSimple(void* self, uint32_t count, uint64_t destination, uint64_t source,
                               uint32_t heapType) {
  const FnCopyDescriptorsSimple original = g_origCopyDescriptorsSimple;
  if (original == nullptr) return;
  original(self, count, destination, source, heapType);
  if (g_copySuppressed) return;
  if (heapType != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) return;
  const uint32_t increment = g_srvDescriptorSize.load(std::memory_order_acquire);
  if (increment == 0) return;

  for (uint32_t i = 0; i < count; ++i) {
    const uintptr_t dst = static_cast<uintptr_t>(destination + i * increment);
    const uintptr_t src = static_cast<uintptr_t>(source + i * increment);
    if (dst == src) continue;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    uintptr_t resource = 0;
    if (FindCachedShaderResourceView(src, &desc, &resource) ||
        FindOriginalShaderResourceView(src, &desc, &resource)) {
      StoreShaderResourceView(dst, resource, &desc);
    } else {
      InvalidateCachedShaderResourceView(dst);
    }
  }
  if (g_descriptorCopyObserver != nullptr) {
    g_descriptorCopyObserver(static_cast<uintptr_t>(destination), static_cast<uintptr_t>(source),
                             count, increment);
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

void SetSrvSubstitutionCallback(SrvSubstitutionCallback callback) {
  g_srvSubstitution = callback;
}

void SetDescriptorCopyObserver(DescriptorCopyObserver observer) {
  g_descriptorCopyObserver = observer;
}

void SetDescriptorCopySuppressed(bool suppressed) {
  g_copySuppressed = suppressed;
}

void SetTiledUploadObserver(TiledUploadObserver observer) {
  g_tiledUploadObserver = observer;
}

void SetTiledUploadBlocker(TiledUploadBlocker blocker) {
  g_tiledUploadBlocker = blocker;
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

void InstallTextureContentHook() {
  if (g_origCopyTextureRegion != nullptr) return;  // already live
  void* commandList = g_commandList.load(std::memory_order_acquire);
  if (commandList == nullptr) return;  // the token hook has not run yet
  if (g_attempts.fetch_add(1, std::memory_order_acq_rel) >= kMaxAttempts) return;
  try {
    // Verified against the engine's own bind handler (rva 0x116260):
    //   mov rcx,[rbx+0x580] / mov rax,[rcx] / call qword ptr [rax+0x160]
    // so the replay context really does hold the command list at +0x580.
    void** vtable = nullptr;
    std::memcpy(&vtable, commandList, sizeof(vtable));
    if (vtable == nullptr) {
      _MESSAGE("%s: texture content - command list 0x%llX has no vtable", kPluginName,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(commandList)));
      return;
    }
    // Only patch when this really is a D3D12 command list: slot 0x160 (IASetVertexBuffers)
    // must be code inside D3D12Core. Patching a wrapper's table would redirect a method
    // that is not CopyTextureRegion.
    const ModuleRange d3d12 = FindD3D12Range();
    void* setVertexBuffers = vtable[0x160 / sizeof(void*)];
    if (d3d12.start == 0 || reinterpret_cast<uintptr_t>(setVertexBuffers) < d3d12.start ||
        reinterpret_cast<uintptr_t>(setVertexBuffers) >= d3d12.end) {
      _MESSAGE("%s: texture content - command list 0x%llX is not a D3D12 object (slot 0x160=%p)",
               kPluginName, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(commandList)),
               setVertexBuffers);
      return;
    }

    const uintptr_t slot = kVtableCopyTextureRegion / sizeof(void*);
    void* original = vtable[slot];
    if (original == nullptr) {
      _MESSAGE("%s: texture content - CommandList vtable slot 0x80 is empty", kPluginName);
      return;
    }
    _MESSAGE("%s: texture content - commandList=0x%llX vtable=0x%llX slot160=%p slot80=%p",
             kPluginName, static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(commandList)),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vtable)), setVertexBuffers,
             original);

    // The original is published before the slot is overwritten: the store below is what
    // makes the hook reachable, so it must never be reachable with a null original.
    g_origCopyTextureRegion = reinterpret_cast<FnCopyTextureRegion>(original);

    DWORD previous = 0;
    if (VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &previous) == 0) {
      _MESSAGE("%s: texture content - vtable not writable (%lu)", kPluginName, GetLastError());
      g_origCopyTextureRegion = nullptr;
      return;
    }
    vtable[slot] = reinterpret_cast<void*>(&HookCapture);
    VirtualProtect(&vtable[slot], sizeof(void*), previous, &previous);
    _MESSAGE("%s: texture content - hook live via command list vtable (original %p)", kPluginName,
             original);

    // The list in the replay context is only one of the classes the engine uses; a texture
    // upload may run on a copy-queue list, whose vtable is a different one. Every vtable
    // that holds the same CopyTextureRegion implementation at slot 0x80 is patched too -
    // the shape (QI/AddRef/Release at 0,0x8,0x10 and IASetVertexBuffers at 0x160 all inside
    // D3D12Core) is what makes a candidate a command list table and not some random array
    // of function pointers.
    uint32_t candidates = 0;
    uint32_t patched = 0;
    const auto* bytes = reinterpret_cast<const uint8_t*>(d3d12.start);
    const size_t size = d3d12.end - d3d12.start;
    for (size_t offset = 0; offset + sizeof(void*) <= size; offset += sizeof(void*)) {
      uintptr_t value = 0;
      std::memcpy(&value, bytes + offset, sizeof(value));
      if (value != reinterpret_cast<uintptr_t>(original)) continue;
      ++candidates;
      const uintptr_t slotAddress = d3d12.start + offset;
      if (slotAddress < kVtableCopyTextureRegion) continue;
      const uintptr_t table = slotAddress - kVtableCopyTextureRegion;
      bool plausible = true;
      for (const uintptr_t check : {uintptr_t{0x00}, uintptr_t{0x08}, uintptr_t{0x10},
                                    uintptr_t{0x160}}) {
        if (!CanReadKernel(table + check, sizeof(void*))) { plausible = false; break; }
        uintptr_t fn = 0;
        std::memcpy(&fn, reinterpret_cast<const void*>(table + check), sizeof(fn));
        if (fn < d3d12.start || fn >= d3d12.end) { plausible = false; break; }
      }
      if (!plausible) continue;
      DWORD old = 0;
      if (VirtualProtect(reinterpret_cast<void*>(slotAddress), sizeof(void*), PAGE_READWRITE,
                         &old) == 0) {
        continue;
      }
      *reinterpret_cast<void**>(slotAddress) = reinterpret_cast<void*>(&HookCapture);
      VirtualProtect(reinterpret_cast<void*>(slotAddress), sizeof(void*), old, &old);
      ++patched;
    }
    _MESSAGE("%s: texture content - CopyTextureRegion tables: %u candidates, %u patched",
             kPluginName, candidates, patched);
  } catch (...) {
    _MESSAGE("%s: texture content - install raised", kPluginName);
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

void RetryDeviceHook() {
  if (D3D12DeviceHookLive()) return;
  HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
  if (d3d12 != nullptr) HookD3D12Module(d3d12);
}

void LogTextureContentTable() {
  HashUploadHeapTextures();
  const uint32_t count = g_count.load(std::memory_order_acquire);
  _MESSAGE("%s: texture content - %u textures hashed (%llu bytes, %u copies seen)", kPluginName,
           count, static_cast<unsigned long long>(g_hashedBytes.load(std::memory_order_relaxed)),
           g_copies.load(std::memory_order_relaxed));
  _MESSAGE("%s: texture content - dst in set=%u (type1=%u) mip0=%u srcType0=%u srcNull=%u partial=%u already=%u notKnown=%u nonBC=%u tooBig=%u hashZero=%u ok=%u",
           kPluginName, g_inSet.load(std::memory_order_relaxed),
           g_inSetType1.load(std::memory_order_relaxed),
           g_inSetSub0.load(std::memory_order_relaxed),
           g_srcType0.load(std::memory_order_relaxed), g_srcNull.load(std::memory_order_relaxed),
           g_partial.load(std::memory_order_relaxed),
           g_alreadyDone.load(std::memory_order_relaxed), g_notKnown.load(std::memory_order_relaxed),
           g_inSetBc.load(std::memory_order_relaxed), g_inSetTooBig.load(std::memory_order_relaxed),
           g_hashZero.load(std::memory_order_relaxed), g_ok.load(std::memory_order_relaxed));
  // Follow each hashed resource forward through the copy graph (up to three steps): the hash
  // identifies whatever the bytes were uploaded into, and the texture the shader samples is
  // the end of the chain that was copied from it.
  uint32_t linked = 0;
  const uint32_t derivations = g_derivationCount.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    const uintptr_t seed = g_entries[i].resource.load(std::memory_order_relaxed);
    uintptr_t frontier[16] = {seed};
    uint32_t frontierSize = 1;
    for (uint32_t depth = 1; depth <= 3 && frontierSize != 0; ++depth) {
      uintptr_t next[16] = {};
      uint32_t nextSize = 0;
      for (uint32_t f = 0; f < frontierSize; ++f) {
        for (uint32_t d = 0; d < derivations; ++d) {
          if (g_derivations[d].src != frontier[f]) continue;
          const uintptr_t target = g_derivations[d].dst;
          uint32_t width = 0, height = 0, mips = 0, format = 0;
          if (!IsKnownTexture(target, &width, &height, &mips, &format)) continue;
          _MESSAGE("%s: derived 0x%016llX -> res 0x%llX | %ux%u fmt %u mips %u | step %u",
                   kPluginName, static_cast<unsigned long long>(g_entries[i].hash),
                   static_cast<unsigned long long>(target), width, height, format, mips, depth);
          ++linked;
          if (nextSize < 16) next[nextSize++] = target;
        }
      }
      for (uint32_t n = 0; n < nextSize; ++n) frontier[n] = next[n];
      frontierSize = nextSize;
    }
  }
  _MESSAGE("%s: texture content - %u derivations recorded, %u links from hashed textures, %u copy-resource edges",
           kPluginName, derivations, linked, g_copyResourceEdges.load(std::memory_order_relaxed));

  for (uint32_t i = 0; i < count; ++i) {
    const ContentEntry& entry = g_entries[i];
    _MESSAGE("%s: content 0x%016llX | res 0x%llX | %ux%u fmt %u mips %u | t=%llu", kPluginName,
             static_cast<unsigned long long>(entry.hash),
             static_cast<unsigned long long>(entry.resource.load(std::memory_order_relaxed)),
             entry.width, entry.height, entry.format, entry.mips,
             static_cast<unsigned long long>(entry.tick));
  }
}

uintptr_t FindResourceByContentHash(uint64_t hash) {
  const uint32_t count = g_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    if (g_entries[i].hash == hash) return g_entries[i].resource.load(std::memory_order_relaxed);
  }
  return 0;
}


bool FindShaderResourceViewDesc(uintptr_t handle, D3D12_SHADER_RESOURCE_VIEW_DESC* desc) {
  return FindOriginalShaderResourceView(handle, desc, nullptr) ||
         FindCachedShaderResourceView(handle, desc, nullptr);
}

uintptr_t FindShaderResourceViewResource(uintptr_t handle) {
  uintptr_t resource = 0;
  if (!FindOriginalShaderResourceView(handle, nullptr, &resource)) {
    FindCachedShaderResourceView(handle, nullptr, &resource);
  }
  return resource;
}


void FreezeShaderResourceView(uintptr_t handle) {
  FreezeCachedShaderResourceView(handle);
}

namespace {

using FnEngineCreateShaderResourceView = int64_t (*)(uintptr_t destination, uintptr_t view);
FnEngineCreateShaderResourceView g_origEngineCreateShaderResourceView = nullptr;
SafetyHookInline g_engineCreateShaderResourceViewHook;

// The engine keeps one view object per material texture slot and builds its SRV from the resource
// pointer stored at view+0x08. Recording every (view, resource) pair lets the mod re-point those slots
// at its own textures: the engine then builds the SRV from the mod's resource on every later rebuild,
// which is the material-level replacement (no descriptor writes, no per-frame race).
constexpr uint32_t kMaxRecordedViews = 8192;
struct RecordedView {
  uintptr_t view = 0;
  uintptr_t resource = 0;
};
RecordedView g_recordedViews[kMaxRecordedViews];
std::atomic<uint32_t> g_recordedViewCount{0};

// descriptor handle -> the engine view it was built from, so the mod can re-point exactly the slot it
// is overriding instead of every view that happens to reference the same texture.
constexpr uint32_t kMaxRecordedDescriptors = 4096;
struct RecordedDescriptor {
  uintptr_t descriptor = 0;
  uintptr_t view = 0;
};
RecordedDescriptor g_recordedDescriptors[kMaxRecordedDescriptors];
std::atomic<uint32_t> g_recordedDescriptorCount{0};

void RecordDescriptorView(uintptr_t destination, uintptr_t view) {
  if (destination == 0 || view == 0) return;
  const uint32_t count = g_recordedDescriptorCount.load(std::memory_order_relaxed);
  if (count >= kMaxRecordedDescriptors) return;
  g_recordedDescriptors[count].descriptor = destination;
  g_recordedDescriptors[count].view = view;
  g_recordedDescriptorCount.store(count + 1, std::memory_order_release);
}

void RecordEngineView(uintptr_t view, uintptr_t resource) {
  if (view == 0 || resource == 0) return;
  const uint32_t count = g_recordedViewCount.load(std::memory_order_relaxed);
  if (count >= kMaxRecordedViews) return;
  g_recordedViews[count].view = view;
  g_recordedViews[count].resource = resource;
  g_recordedViewCount.store(count + 1, std::memory_order_release);
}

bool WritableSlot(uintptr_t address) {
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) != sizeof(info)) {
    return false;
  }
  return info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD) == 0 &&
         (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE)) != 0;
}

int64_t HookEngineCreateShaderResourceView(uintptr_t destination, uintptr_t view) {
  const FnEngineCreateShaderResourceView original = g_origEngineCreateShaderResourceView;
  if (original == nullptr) return 0;
  if (view != 0) {
    uintptr_t resource = 0;
    std::memcpy(&resource, reinterpret_cast<const void*>(view + 0x08), sizeof(resource));
    RememberOriginalShaderResourceView(
        destination, resource,
        reinterpret_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(view + 0x50));
    // Only while the view patch is enabled: these tables exist for it, and the SRV creation hook is
    // otherwise a hot path (hundreds of calls per second) that must stay cheap.
    if (g_config.materialViewPatch) {
      RecordEngineView(view, resource);
      RecordDescriptorView(destination, view);
    }
    if (g_config.srvStackLog) {
      static std::atomic<uint64_t> viewLog{0};
      if (viewLog.fetch_add(1, std::memory_order_relaxed) < 40) {
        const auto* desc = reinterpret_cast<const D3D12_SHADER_RESOURCE_VIEW_DESC*>(view + 0x50);
        // Dump the view object: identifying a stable asset id inside it is what lets the mod
        // recognise "the same texture" after a material rebuild, when the resource pointer changed.
        char words[400] = {};
        size_t used = 0;
        for (int k = 0; k < 16 && used + 20 < sizeof(words); ++k) {
          uint64_t value = 0;
          std::memcpy(&value, reinterpret_cast<const void*>(view + k * 8), sizeof(value));
          used += static_cast<size_t>(std::snprintf(words + used, sizeof(words) - used, " %llX",
                                                    static_cast<unsigned long long>(value)));
        }
        _MESSAGE("%s: engine view view=0x%llX res=0x%llX fmt=%u dim=%u dst=0x%llX words:%s",
                 kPluginName, static_cast<unsigned long long>(view),
                 static_cast<unsigned long long>(resource),
                 desc != nullptr ? static_cast<uint32_t>(desc->Format) : 0u,
                 desc != nullptr ? static_cast<uint32_t>(desc->ViewDimension) : 0u,
                 static_cast<unsigned long long>(destination), words);
      }
    }
  }
  return original(destination, view);
}

// Re-points every recorded view that still holds `original` at `replacement`. Runs on the replay
// thread (same thread that records), so the table needs no lock.
uint32_t PatchRecordedViews(uintptr_t original, uintptr_t replacement) {
  if (!g_config.materialViewPatch || original == 0 || replacement == 0) return 0;
  const uint32_t count = g_recordedViewCount.load(std::memory_order_acquire);
  uint32_t patched = 0;
  for (uint32_t i = 0; i < count && patched < 32; ++i) {
    RecordedView& record = g_recordedViews[i];
    if (record.resource != original || record.view == 0) continue;
    if (!WritableSlot(record.view + 0x08)) continue;
    uintptr_t current = 0;
    std::memcpy(&current, reinterpret_cast<const void*>(record.view + 0x08), sizeof(current));
    if (current != original) continue;
    const uintptr_t value = replacement;
    std::memcpy(reinterpret_cast<void*>(record.view + 0x08), &value, sizeof(value));
    record.resource = replacement;
    ++patched;
    if (patched <= 8) {
      _MESSAGE("%s: material view patched view=0x%llX 0x%llX -> 0x%llX", kPluginName,
               static_cast<unsigned long long>(record.view),
               static_cast<unsigned long long>(original),
               static_cast<unsigned long long>(replacement));
    }
  }
  if (patched > 0) {
    _MESSAGE("%s: material view patched 0x%llX -> 0x%llX in %u view(s)", kPluginName,
             static_cast<unsigned long long>(original),
             static_cast<unsigned long long>(replacement), patched);
  }
  return patched;
}

}  // namespace

uint32_t PatchEngineMaterialViews(uintptr_t original, uintptr_t replacement) {
  return PatchRecordedViews(original, replacement);
}

// Re-points the one engine view that built the descriptor being overridden. Precise: no other object
// that shares the texture is touched.
uint32_t PatchEngineDescriptorView(uintptr_t descriptor, uintptr_t original, uintptr_t replacement) {
  if (!g_config.materialViewPatch || descriptor == 0 || original == 0 || replacement == 0) return 0;
  const uint32_t count = g_recordedDescriptorCount.load(std::memory_order_acquire);
  uint32_t patched = 0;
  for (uint32_t i = 0; i < count && patched < 8; ++i) {
    RecordedDescriptor& record = g_recordedDescriptors[i];
    if (record.descriptor != descriptor || record.view == 0) continue;
    if (!WritableSlot(record.view + 0x08)) continue;
    uintptr_t current = 0;
    std::memcpy(&current, reinterpret_cast<const void*>(record.view + 0x08), sizeof(current));
    if (current != original) continue;
    const uintptr_t value = replacement;
    std::memcpy(reinterpret_cast<void*>(record.view + 0x08), &value, sizeof(value));
    ++patched;
    if (patched <= 4) {
      _MESSAGE("%s: material view patched for dst=0x%llX view=0x%llX 0x%llX -> 0x%llX", kPluginName,
               static_cast<unsigned long long>(descriptor),
               static_cast<unsigned long long>(record.view),
               static_cast<unsigned long long>(original),
               static_cast<unsigned long long>(replacement));
    }
  }
  return patched;
}

void InstallEngineViewHooks() {
  static bool attempted = false;
  if (attempted) return;
  attempted = true;
  const uintptr_t target = Resolve(0x2F03FA8, "GfxCreateShaderResourceView");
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
