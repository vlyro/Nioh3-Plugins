#include "texture_content.h"

#include <safetyhook.hpp>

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

// ID3D12Resource
using FnCopyTextureRegion = void (*)(void* self, const void* dst, uint32_t dstX, uint32_t dstY,
                                     uint32_t dstZ, const void* src, const void* box);
using FnMap = long (*)(void* self, uint32_t subresource, const void* readRange, void** data);
using FnUnmap = void (*)(void* self, uint32_t subresource, const void* writtenRange);

constexpr uintptr_t kVtableResourceMap = 0x40;
constexpr uintptr_t kVtableResourceUnmap = 0x48;

SafetyHookInline g_hookCopyTextureRegion;
FnCopyTextureRegion g_origCopyTextureRegion = nullptr;
std::atomic<bool> g_installed{false};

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
std::atomic<uint32_t> g_hashed{0};
std::atomic<uint64_t> g_hashedBytes{0};

bool Readable(const void* address, size_t size) {
  if (address == nullptr) return false;
  MEMORY_BASIC_INFORMATION info{};
  if (VirtualQuery(address, &info, sizeof(info)) == 0) return false;
  if (info.State != MEM_COMMIT) return false;
  const DWORD protect = info.Protect & 0xFF;
  if (protect == PAGE_NOACCESS || protect == PAGE_EXECUTE) return false;
  const uintptr_t begin = reinterpret_cast<uintptr_t>(address);
  const uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
  return begin + size <= end;
}

bool AlreadyRecorded(uintptr_t resource) {
  const uint32_t count = g_count.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < count; ++i) {
    if (g_entries[i].resource.load(std::memory_order_relaxed) == resource) return true;
  }
  return false;
}

// Block size of the BC formats the game uses (they are all created as *_TYPELESS, so both
// the TYPELESS and the concrete value have to be recognised). 0 = not a BC format, which
// means the content hash is skipped: hashing raw 32-bit texels is not what a .dds carries.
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

// CopyTextureRegion. Both ends are known here, and the source is an UPLOAD-heap buffer, so
// the bytes that end up in the texture pass through memory we may read.
void HookCapture(void* self, const void* dst, uint32_t dstX, uint32_t dstY, uint32_t dstZ,
                 const void* src, const void* box) {
  try {
    if (dst != nullptr && src != nullptr && Readable(dst, sizeof(CopyLocation)) &&
        Readable(src, sizeof(CopyLocation))) {
      const auto* dstLocation = static_cast<const CopyLocation*>(dst);
      const auto* srcLocation = static_cast<const CopyLocation*>(src);
      const uint32_t subresource =
          *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(dst) + 0x10);

      uint32_t width = 0, height = 0, mips = 0, format = 0;
      const uintptr_t dstResource = reinterpret_cast<uintptr_t>(dstLocation->resource);
      if (dstLocation->type == 0 && subresource == 0 && srcLocation->type == 1 &&
          srcLocation->resource != nullptr &&
          IsKnownTexture(dstResource, &width, &height, &mips, &format) &&
          BlockBytesForFormat(format) != 0 && !AlreadyRecorded(dstResource)) {
        void* vtable = nullptr;
        std::memcpy(&vtable, srcLocation->resource, sizeof(vtable));
        FnMap map = nullptr;
        FnUnmap unmap = nullptr;
        if (vtable != nullptr) {
          std::memcpy(&map, static_cast<const uint8_t*>(vtable) + kVtableResourceMap, sizeof(map));
          std::memcpy(&unmap, static_cast<const uint8_t*>(vtable) + kVtableResourceUnmap,
                      sizeof(unmap));
        }
        if (map != nullptr) {
          // Read range covering the whole placed placement, as the copy will.
          struct Range {
            size_t begin;
            size_t end;
          } range{};
          const uint64_t rowPitch = srcLocation->rowPitch;
          const uint64_t rows = srcLocation->height;
          range.begin = static_cast<size_t>(srcLocation->offset);
          range.end = static_cast<size_t>(srcLocation->offset + rowPitch * rows);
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
              g_hashedBytes.fetch_add(static_cast<uint64_t>(rowPitch) * rows,
                                      std::memory_order_relaxed);
            }
          }
        }
      }
      g_hashed.fetch_add(1, std::memory_order_relaxed);
    }
  } catch (...) {
  }
  g_origCopyTextureRegion(self, dst, dstX, dstY, dstZ, src, box);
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
  if (commandList == nullptr) return;
  if (g_installed.load(std::memory_order_acquire)) return;
  if (!g_installed.exchange(true, std::memory_order_acq_rel)) {
    try {
      void* vtable = nullptr;
      std::memcpy(&vtable, commandList, sizeof(vtable));
      void* target = nullptr;
      if (vtable != nullptr) {
        std::memcpy(&target, static_cast<const uint8_t*>(vtable) + kVtableCopyTextureRegion,
                    sizeof(target));
      }
      if (target == nullptr) {
        _MESSAGE("%s: texture content - no CopyTextureRegion in the command list vtable",
                 kPluginName);
        return;
      }
      _MESSAGE("%s: texture content - commandList=0x%llX CopyTextureRegion=%p", kPluginName,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(commandList)), target);
      g_hookCopyTextureRegion = safetyhook::create_inline(
          target, reinterpret_cast<void*>(&HookCapture));
      if (g_hookCopyTextureRegion) {
        g_origCopyTextureRegion =
            reinterpret_cast<FnCopyTextureRegion>(g_hookCopyTextureRegion.trampoline().address());
      } else {
        _MESSAGE("%s: texture content - hook creation failed", kPluginName);
      }
    } catch (...) {
      _MESSAGE("%s: texture content - hook raised", kPluginName);
    }
  }
}

void LogTextureContentTable() {
  const uint32_t count = g_count.load(std::memory_order_acquire);
  _MESSAGE("%s: texture content - %u textures hashed (%llu bytes, %u copies seen)", kPluginName,
           count, static_cast<unsigned long long>(g_hashedBytes.load(std::memory_order_relaxed)),
           g_hashed.load(std::memory_order_relaxed));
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
