#include "own_mesh.h"

#include <safetyhook.hpp>

#include <algorithm>
#include <limits>

#include "config.h"
#include "d3d12_texture.h"
#include "ktgl_views.h"
#include "replacement.h"
#include "mesh_mods.h"

namespace {

// ---- factory entries ------------------------------------------------------
constexpr uintptr_t kRvaGpuBufferCreate = 0x82A690;  // Buffer* (dev, p2, size, stride, usage, flags)
constexpr uintptr_t kRvaGpuBufferMapMode = 0x4DF64;  // u64 (Buffer*, void** out, int mode)

// GpuBufferUnmapRange is the counterpart of GpuBufferMapMode: it reads the state
// MapMode recorded (+98 mode, +A0 offset, +A8 size) and copies that range. Plain
// GpuBufferUnmap (0x4FBD4) expects the Map/Unmap pair instead and faults here.
constexpr uintptr_t kRvaGpuBufferUnmap = 0x4DE8C;

// Captured from the live process on 2.0.2.0 (riprel operands wildcarded).
//   Create  : mov r11,rsp / sub rsp,68h / mov eax,[rsp+90h] / mov r10,rcx
//   MapMode : mov [rsp+18h],rbx / push rbx,rsi,rdi,r12,r13,r14,r15 / sub rsp,60h / mov rax,[rip+...]
constexpr const char* kSigGpuBufferCreate =
    "4C 8B DC 48 83 EC 68 8B 84 24 90 00 00 00 4C 8B D1 49 89 53 B8 33 C9 49 89 4B C0";
constexpr const char* kSigGpuBufferMapMode =
    "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 60 48 8B 05 ? ? ? ? 48 33 C4";
constexpr const char* kSigGpuBufferUnmap =
    "40 53 48 83 EC 50 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 40 48 8B 91 A0 00 00 00 48 8B D9 48 "
    "03 91 80 00 00 00";

SafetyHookInline g_hookBufferCreate;
SafetyHookInline g_hookBufferMapMode;

FnBufferMapMode g_origBufferMapMode = nullptr;
FnBufferUnmap g_origBufferUnmap = nullptr;
std::atomic<int> g_probeArgs{0};

// Every call is reported together with the object it returned. The reason: what makes a
// buffer usable as a mesh vertex buffer is its C++ class, not its size, and the class is
// only visible after the factory ran. +0 of the object is the vtable and +8 an enum that
// reads 2 on engine mesh buffers and 1 on ours; both are printed, and the vtable also as
// a module rva because the module base differs on every launch.
//
// The cap only exists so a pathological run cannot fill the disk; it is far above the
// number of buffers a level load creates.
constexpr int kCreateLogLimit = 200000;
std::atomic<int> g_createLogged{0};

// Size+mtime fingerprint of the two raw files. 0 means they are not readable.
uint64_t OwnMeshFileStamp() {
  const std::filesystem::path dir = PluginDirectory();
  const auto vbPath = dir / "MeshTokenProbe_vb.bin";
  const auto ibPath = dir / "MeshTokenProbe_ib.bin";
  std::error_code error;
  const auto vbSize = std::filesystem::file_size(vbPath, error);
  if (error) return 0;
  const auto ibSize = std::filesystem::file_size(ibPath, error);
  if (error) return 0;
  const auto vbTime = std::filesystem::last_write_time(vbPath, error);
  if (error) return 0;
  const auto ibTime = std::filesystem::last_write_time(ibPath, error);
  if (error) return 0;

  uint64_t stamp = static_cast<uint64_t>(vbSize) * 1000003ull;
  stamp ^= static_cast<uint64_t>(ibSize) * 999983ull;
  stamp ^= static_cast<uint64_t>(vbTime.time_since_epoch().count());
  stamp ^= static_cast<uint64_t>(ibTime.time_since_epoch().count()) * 31ull;
  return stamp == 0 ? 1 : stamp;
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out) {
  FILE* file = nullptr;
  if (fopen_s(&file, path.c_str(), "rb") != 0 || file == nullptr) return false;
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size <= 0) {
    std::fclose(file);
    return false;
  }
  out.resize(static_cast<size_t>(size));
  const size_t got = std::fread(out.data(), 1, out.size(), file);
  std::fclose(file);
  return got == out.size();
}

// Creates one engine buffer and uploads `bytes` into it. Returns the Buffer* or null.
void* UploadBuffer(uint64_t size, uint32_t stride, const std::vector<uint8_t>& bytes) {
  if (g_gfxDevice.load(std::memory_order_acquire) == 0 || g_origBufferCreate == nullptr) return nullptr;
  if (bytes.size() > size) return nullptr;

  // flags 0x88 is what the engine itself passes when it creates a mesh vertex buffer
  // (seen in the live call log). 8 also works for creation but leaves the object's
  // usage/state field different from an engine-owned buffer, and forcing that field
  // afterwards crashes the engine - so the right value is passed here and the object is
  // left alone.
  void* buffer =
      g_origBufferCreate(reinterpret_cast<void*>(g_gfxDevice.load()), 0, size, stride, 0, 0x88);
  _MESSAGE("%s: step: create(size=%llu stride=%u) -> %p", kPluginName,
           static_cast<unsigned long long>(size), stride, buffer);
  if (buffer == nullptr) {
    _MESSAGE("%s: GpuBufferCreate returned null (size=%llu stride=%u)", kPluginName,
             static_cast<unsigned long long>(size), stride);
    return nullptr;
  }
  if (g_origBufferMapMode == nullptr) return buffer;

  void* mapped = nullptr;
  _MESSAGE("%s: step: mapmode enter buf=%p", kPluginName, buffer);
  const uint64_t capacity = g_origBufferMapMode(buffer, &mapped, 3);
  _MESSAGE("%s: step: mapmode exit capacity=%llu mapped=%p", kPluginName,
           static_cast<unsigned long long>(capacity), mapped);
  if (mapped == nullptr) {
    _MESSAGE("%s: GpuBufferMapMode returned no pointer (capacity=%llu)", kPluginName,
             static_cast<unsigned long long>(capacity));
    return buffer;
  }
  std::memcpy(mapped, bytes.data(), bytes.size());
  _MESSAGE("%s: step: memcpy done", kPluginName);
  if (g_origBufferUnmap != nullptr) {
    g_origBufferUnmap(buffer);
  } else {
    _MESSAGE("%s: no GpuBufferUnmap - the buffer stays mapped and holds only the CPU copy",
             kPluginName);
  }
  _MESSAGE("%s: uploaded %zu bytes into 0x%llX (capacity=%llu stride=%u)", kPluginName,
           bytes.size(), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(buffer)),
           static_cast<unsigned long long>(capacity), stride);

  // Read the range back through the same map call. If the engine's map/unmap pair only
  // ever touched a staging copy, the GPU resource is empty and every draw that uses it
  // turns into degenerate triangles - which looks exactly like "the mesh disappeared", so
  // this is worth checking once instead of guessing.
  if (g_origBufferMapMode != nullptr && bytes.size() >= 64) {
    void* again = nullptr;
    const uint64_t capacity2 = g_origBufferMapMode(buffer, &again, 3);
    if (again != nullptr) {
      const size_t sample = bytes.size() < 4096 ? bytes.size() : 4096;
      const bool same = std::memcmp(again, bytes.data(), sample) == 0;
      _MESSAGE("%s: upload verify %s (%zu of %zu bytes compared, cap=%llu)", kPluginName,
               same ? "ok" : "MISMATCH", sample, bytes.size(),
               static_cast<unsigned long long>(capacity2));
      if (g_origBufferUnmap != nullptr) g_origBufferUnmap(buffer);
    }
  }
  return buffer;
}

}  // namespace

std::atomic<uintptr_t> g_gfxDevice{0};
FnBufferCreate g_origBufferCreate = nullptr;

namespace {

// The device is needed by "own geometry", so it is always captured - not only while
// probing. This hook only runs at load time, so the cost is irrelevant.
// Note: this is the engine's own wrapper, not ID3D12Device (it holds no D3D12 pointer at
// all - a live check of +0x80..+0xA0 came back zero). The real device comes from the
// replay thread's command list, see d3d12_texture.h.
void* HookBufferCreate(void* device, uint64_t p2, uint64_t size, uint32_t stride, uint32_t usage,
                       uint32_t flags) {
  g_gfxDevice.store(reinterpret_cast<uintptr_t>(device), std::memory_order_release);

  void* result = g_origBufferCreate(device, p2, size, stride, usage, flags);

  // The buffer we just got keeps a real ID3D12Resource at +0x18; that is the safe handle
  // for the D3D12 device (the factory's own argument is an engine wrapper). Doing it here
  // means the texture inventory is armed at the very first buffer creation, which is
  // before a level creates its textures.
  if (result != nullptr) {
    try {
      void* resource = nullptr;
      std::memcpy(&resource, static_cast<const uint8_t*>(result) + kGpuBufferResourceOffset,
                  sizeof(resource));
      if (resource != nullptr) ObserveResource(resource);
    } catch (...) {
    }
  }

  if (g_createLogged.fetch_add(1, std::memory_order_relaxed) < kCreateLogLimit) {
    try {
      uintptr_t vtable = 0;
      uint32_t kind = 0;
      if (result != nullptr) {
        std::memcpy(&vtable, result, sizeof(vtable));
        std::memcpy(&kind, static_cast<const uint8_t*>(result) + 8, sizeof(kind));
      }
      const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
      const uintptr_t rva = vtable > base ? vtable - base : 0;
      _MESSAGE("%s: create p2=%llu size=%llu stride=%u usage=%u flags=%u -> 0x%llX "
               "vt_rva=0x%llX kind=%u",
               kPluginName, static_cast<unsigned long long>(p2),
               static_cast<unsigned long long>(size), stride, usage, flags,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(result)),
               static_cast<unsigned long long>(rva), kind);
    } catch (...) {
    }
  }
  return result;
}

uint64_t HookBufferMapMode(void* buffer, void** out, int mode) {
  if (g_probeArgs.load(std::memory_order_relaxed) > 0) {
    if (g_probeArgs.fetch_sub(1, std::memory_order_relaxed) > 0) {
      try {
        _MESSAGE("%s: GpuBufferMapMode buf=0x%llX out=%p mode=%d", kPluginName,
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(buffer)),
                 static_cast<void*>(out), mode);
      } catch (...) {
      }
    }
  }
  return g_origBufferMapMode(buffer, out, mode);
}

struct OwnMesh {
  void* vb = nullptr;
  void* ib = nullptr;
  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;
  uint32_t stride = 0;
  bool ready = false;
};

OwnMesh g_own;
std::atomic<uint64_t> g_ownFileStamp{0};  // size+mtime of the two .bin files we loaded

// Builds (or rebuilds) the own mesh from the two raw files. The previous buffer pair is
// not released - there is no release path available to us - so every reload leaks one
// pair.
bool BuildOwnMesh(uint64_t stamp) {
  if (!g_config.ownEnabled) return false;

  try {
    const std::filesystem::path dir = PluginDirectory();
    std::vector<uint8_t> vbBytes;
    std::vector<uint8_t> ibBytes;
    if (!ReadWholeFile((dir / "MeshTokenProbe_vb.bin").string(), vbBytes)) {
      _MESSAGE("%s: own mesh - MeshTokenProbe_vb.bin missing", kPluginName);
      return false;
    }
    if (!ReadWholeFile((dir / "MeshTokenProbe_ib.bin").string(), ibBytes)) {
      _MESSAGE("%s: own mesh - MeshTokenProbe_ib.bin missing", kPluginName);
      return false;
    }
    if (g_config.ownStride == 0) {
      _MESSAGE("%s: own mesh - OwnVertexStride is 0", kPluginName);
      return false;
    }

    const uint32_t vertexCount = static_cast<uint32_t>(vbBytes.size() / g_config.ownStride);
    const uint32_t indexCount =
        g_config.ownIndex32 ? static_cast<uint32_t>(ibBytes.size() / 4)
                            : static_cast<uint32_t>(ibBytes.size() / 2);
    if (vertexCount == 0 || indexCount == 0) {
      _MESSAGE("%s: own mesh - files too small (%zu / %zu bytes)", kPluginName, vbBytes.size(),
               ibBytes.size());
      return false;
    }

    void* vb = UploadBuffer(static_cast<uint64_t>(vertexCount) * g_config.ownStride,
                            g_config.ownStride, vbBytes);
    void* ib = UploadBuffer(static_cast<uint64_t>(indexCount) * (g_config.ownIndex32 ? 4 : 2),
                            g_config.ownIndex32 ? 4 : 2, ibBytes);
    if (vb == nullptr || ib == nullptr) {
      _MESSAGE("%s: own mesh - buffer creation failed (vb=%p ib=%p)", kPluginName, vb, ib);
      return false;
    }

    g_own.vb = vb;
    g_own.ib = ib;
    g_own.vertexCount = vertexCount;
    g_own.indexCount = indexCount;
    g_own.stride = g_config.ownStride;
    // The view's SizeInBytes comes from here, so it has to be the same byte count that
    // was uploaded.
    g_ownVbBytes.store(static_cast<uint64_t>(vertexCount) * g_config.ownStride,
                       std::memory_order_release);
    // Index buffer view: byte length plus the DXGI format the shader expects
    // (R16_UINT = 57, R32_UINT = 42).
    g_ownIbBytes.store(static_cast<uint64_t>(indexCount) * (g_config.ownIndex32 ? 4 : 2),
                       std::memory_order_release);
    g_ownIbFormat.store(g_config.ownIndex32 ? 42u : 57u, std::memory_order_release);

    // Hand the result to the same substitution path the "with" row uses.
    g_repl.withVb.store(reinterpret_cast<uintptr_t>(vb), std::memory_order_release);
    g_repl.withIb.store(reinterpret_cast<uintptr_t>(ib), std::memory_order_release);
    g_repl.withIndexCount.store(indexCount, std::memory_order_release);
    g_repl.withStart.store(0, std::memory_order_release);
    g_own.ready = true;
    g_ownActive.store(true, std::memory_order_release);

    _MESSAGE("%s: own mesh ready - %u verts (%u B stride), %u indices -> vb=0x%llX ib=0x%llX",
             kPluginName, vertexCount, g_config.ownStride, indexCount,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vb)),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ib)));
    g_ownFileStamp.store(stamp, std::memory_order_release);
    return true;
  } catch (const std::exception& exception) {
    _MESSAGE("%s: own mesh failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: own mesh failed: unknown exception", kPluginName);
  }
  return false;
}

}  // namespace

void InstallBufferHooks() {
  const int probeArgs = GetPrivateProfileIntA(kConfigSection, "ProbeArgs", 0, g_iniPath);
#ifdef NIOH3_MOD_LOADER
  const bool needBuffers = true;
#else
  const bool needBuffers = g_config.ownEnabled || MeshModsNeedBuffers();
#endif
  const bool wantCreate = needBuffers || probeArgs > 0;
  if (probeArgs > 0) g_probeArgs.store(probeArgs, std::memory_order_release);

  if (wantCreate && !g_hookBufferCreate) {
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

  if (probeArgs > 0) {
    const uintptr_t mapMode = ResolveFn("GpuBufferMapMode", kSigGpuBufferMapMode, kRvaGpuBufferMapMode);
    if (mapMode != 0) {
      g_hookBufferMapMode = safetyhook::create_inline(reinterpret_cast<void*>(mapMode),
                                                      reinterpret_cast<void*>(&HookBufferMapMode));
      if (g_hookBufferMapMode) {
        g_origBufferMapMode =
            reinterpret_cast<FnBufferMapMode>(g_hookBufferMapMode.trampoline().address());
      }
    }
  }

  if (needBuffers) {
    // MapMode and Unmap are only called by us, so no hook is needed for them; MapMode is
    // resolved directly and only hooked in the ProbeArgs case above.
    if (g_origBufferMapMode == nullptr) {
      const uintptr_t mapMode =
          ResolveFn("GpuBufferMapMode", kSigGpuBufferMapMode, kRvaGpuBufferMapMode);
      if (mapMode != 0) g_origBufferMapMode = reinterpret_cast<FnBufferMapMode>(mapMode);
    }
    const uintptr_t unmap = ResolveFn("GpuBufferUnmap", kSigGpuBufferUnmap, kRvaGpuBufferUnmap);
    if (unmap != 0) g_origBufferUnmap = reinterpret_cast<FnBufferUnmap>(unmap);
  }

  if (wantCreate || g_config.ownEnabled) {
    _MESSAGE("%s: buffer factory - create=%s mapmode=%s unmap=%s ProbeArgs=%d (device 0x%llX)",
             kPluginName, g_origBufferCreate ? "yes" : "no", g_origBufferMapMode ? "yes" : "no",
             g_origBufferUnmap ? "yes" : "no", probeArgs,
             static_cast<unsigned long long>(g_gfxDevice.load(std::memory_order_acquire)));
  }
}

void MaybeBuildOrReloadOwnMesh(bool allowReload) {
  if (!g_config.ownEnabled) return;
  if (g_gfxDevice.load(std::memory_order_acquire) == 0) return;  // device not seen yet
  const bool ready = g_own.ready;
  if (ready && !allowReload) return;

  const uint64_t stamp = OwnMeshFileStamp();
  if (stamp == 0) return;  // files missing
  if (ready && stamp == g_ownFileStamp.load(std::memory_order_acquire)) {
    if (allowReload) _MESSAGE("%s: own mesh reload - files unchanged", kPluginName);
    return;
  }
  _MESSAGE("%s: own mesh %s", kPluginName, ready ? "reload requested" : "build requested");
  BuildOwnMesh(stamp);
}

void* UploadMeshBuffer(const void* data, uint64_t size, uint32_t stride) {
  if (data == nullptr || size == 0 || size > std::numeric_limits<size_t>::max()) return nullptr;
  const auto* begin = static_cast<const uint8_t*>(data);
  std::vector<uint8_t> bytes(begin, begin + static_cast<size_t>(size));
  return UploadBuffer(size, stride, bytes);
}
