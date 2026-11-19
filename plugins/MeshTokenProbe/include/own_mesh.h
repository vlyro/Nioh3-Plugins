// Own geometry: buffers we allocate and fill ourselves.
//
// This is the only path that supports a topology change - the engine's buffers are
// pooled and shared, so re-pointing one mesh at another's buffer draws the same mesh.
//
// The engine calls involved, all confirmed from live calls:
//   GpuBufferCreate(dev, 0, size, stride, usage=0 DEFAULT, flags=0x88) -> Buffer*
//   GpuBufferMapMode(buf, void** out, mode=3) -> capacity, *out = writable pointer
//   GpuBufferUnmapRange(buf) -> the engine copies the mapped range to the GPU and waits
//
// Everything here runs on the worker thread. The unmap waits for a GPU copy, so it must
// not run on the replay thread.
#pragma once

#include "plugin.h"

using FnBufferCreate = void* (*)(void* device, uint64_t p2, uint64_t size, uint32_t stride,
                                 uint32_t usage, uint32_t flags);
using FnBufferMapMode = uint64_t (*)(void* buffer, void** out, int mode);
using FnBufferUnmap = void (*)(void* buffer);

// The GfxDevice captured from a real GpuBufferCreate caller. GpuBufferCreate wants it,
// and it is not reachable from a Buffer object.
extern std::atomic<uintptr_t> g_gfxDevice;
extern FnBufferCreate g_origBufferCreate;

// Hooks GpuBufferCreate (and GpuBufferMapMode when ProbeArgs is set) and resolves the
// map/unmap entries. Called once at initialize.
void InstallBufferHooks();

// Builds our buffers as soon as the device is known, and rebuilds them when `allowReload`
// is set (the dump hotkey was pressed) and the two .bin files changed.
void MaybeBuildOrReloadOwnMesh(bool allowReload);

// Shared by Mesh_Mods parts. Runs on the worker thread; size/stride describe the raw buffer.
void* UploadMeshBuffer(const void* data, uint64_t size, uint32_t stride);
