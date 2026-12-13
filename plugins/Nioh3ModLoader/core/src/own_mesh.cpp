#include "own_mesh.h"

#include <safetyhook.hpp>

#include <cstring>
#include <limits>
#include <vector>

#include "d3d12_texture.h"

namespace {

constexpr uintptr_t kRvaGpuBufferCreate = 0x82A690;  // Buffer* (dev, p2, size, stride, usage, flags)
constexpr uintptr_t kRvaGpuBufferMapMode = 0x4DF64;  // u64 (Buffer*, void** out, int mode)
constexpr uintptr_t kRvaGpuBufferUnmap = 0x4DE8C;    // unmap range recorded by MapMode
constexpr const char* kSigGpuBufferCreate =
    "4C 8B DC 48 83 EC 68 8B 84 24 90 00 00 00 4C 8B D1 49 89 53 B8 33 C9 49 89 4B C0";
// Four functions in the image open with this prologue and the stack-cookie load; they part at the
// first real instruction after it (only this one reads [rcx+70h]), so the pattern runs past that
// point. Stopping at the cookie left four candidates, which is why this one used to fall back to
// its rva.
constexpr const char* kSigGpuBufferMapMode =
    "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 60 48 8B 05 ? ? ? ? 48 33 C4 "
    "48 89 44 24 50 8B 69 70 33 DB 48 89 1A 4C 8B F2";
constexpr const char* kSigGpuBufferUnmap =
    "40 53 48 83 EC 50 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 40 48 8B 91 A0 00 00 00 48 8B D9 48 "
    "03 91 80 00 00 00";

SafetyHookInline g_hookBufferCreate;
FnBufferMapMode g_origBufferMapMode = nullptr;
FnBufferUnmap g_origBufferUnmap = nullptr;

void* UploadBuffer(uint64_t size, uint32_t stride, const std::vector<uint8_t>& bytes) {
  if (g_gfxDevice.load(std::memory_order_acquire) == 0 || g_origBufferCreate == nullptr) return nullptr;
  if (bytes.size() > size) return nullptr;
  void* buffer = g_origBufferCreate(reinterpret_cast<void*>(g_gfxDevice.load()), 0, size, stride, 0,
                                   0x88);
  if (buffer == nullptr) return nullptr;
  if (g_origBufferMapMode == nullptr) return nullptr;
  void* mapped = nullptr;
  const uint64_t capacity = g_origBufferMapMode(buffer, &mapped, 3);
  if (mapped == nullptr || capacity < bytes.size()) {
    if (g_origBufferUnmap != nullptr) g_origBufferUnmap(buffer);
    return nullptr;
  }
  std::memcpy(mapped, bytes.data(), bytes.size());
  if (g_origBufferUnmap != nullptr) g_origBufferUnmap(buffer);
  return buffer;
}

void* HookBufferCreate(void* device, uint64_t p2, uint64_t size, uint32_t stride, uint32_t usage,
                       uint32_t flags) {
  g_gfxDevice.store(reinterpret_cast<uintptr_t>(device), std::memory_order_release);
  void* result = g_origBufferCreate(device, p2, size, stride, usage, flags);
  if (result != nullptr) {
    try {
      void* resource = nullptr;
      std::memcpy(&resource, static_cast<const uint8_t*>(result) + kGpuBufferResourceOffset,
                  sizeof(resource));
      if (resource != nullptr) ObserveResource(resource);
    } catch (...) {
    }
  }
  return result;
}

}  // namespace

std::atomic<uintptr_t> g_gfxDevice{0};
FnBufferCreate g_origBufferCreate = nullptr;

void InstallBufferHooks() {
  if (g_origBufferCreate == nullptr) {
    const uintptr_t create = ResolveFn("GpuBufferCreate", kSigGpuBufferCreate, kRvaGpuBufferCreate);
    if (create != 0) {
      g_hookBufferCreate = safetyhook::create_inline(reinterpret_cast<void*>(create),
                                                     reinterpret_cast<void*>(&HookBufferCreate));
      if (g_hookBufferCreate) {
        g_origBufferCreate =
            reinterpret_cast<FnBufferCreate>(g_hookBufferCreate.trampoline().address());
      }
    }
  }
  if (g_origBufferMapMode == nullptr) {
    const uintptr_t mapMode =
        ResolveFn("GpuBufferMapMode", kSigGpuBufferMapMode, kRvaGpuBufferMapMode);
    if (mapMode != 0) g_origBufferMapMode = reinterpret_cast<FnBufferMapMode>(mapMode);
  }
  if (g_origBufferUnmap == nullptr) {
    const uintptr_t unmap = ResolveFn("GpuBufferUnmapRange", kSigGpuBufferUnmap, kRvaGpuBufferUnmap);
    if (unmap != 0) g_origBufferUnmap = reinterpret_cast<FnBufferUnmap>(unmap);
  }
  _MESSAGE("%s: buffer factory create=%s mapmode=%s unmap=%s", kPluginName,
           g_origBufferCreate ? "yes" : "no", g_origBufferMapMode ? "yes" : "no",
           g_origBufferUnmap ? "yes" : "no");
}

void* UploadMeshBuffer(const void* data, uint64_t size, uint32_t stride) {
  if (data == nullptr || size == 0 || size > std::numeric_limits<size_t>::max()) return nullptr;
  const auto* begin = static_cast<const uint8_t*>(data);
  std::vector<uint8_t> bytes(begin, begin + static_cast<size_t>(size));
  return UploadBuffer(size, stride, bytes);
}

bool MeshBufferUploadReady() {
  return g_gfxDevice.load(std::memory_order_acquire) != 0 && g_origBufferCreate != nullptr &&
         g_origBufferMapMode != nullptr && g_origBufferUnmap != nullptr;
}
