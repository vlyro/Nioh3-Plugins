// KTGL views: the two objects the token handlers actually read.
//
// The 3C handler (vertex buffer bind) calls nothing on the object. It reads the fields
// itself and assembles D3D12_VERTEX_BUFFER_VIEW from them
//   BufferLocation = [obj+50] + [obj+40] + tokenOffset
//   SizeInBytes    = [obj+58] - tokenOffset
//   Stride         = token header >> 24
// A buffer from GpuBufferCreate has 0 at +40/+50 and a pointer at +58, so that view
// comes out as a garbage address and a garbage size - the "binding works, draws happen,
// nothing appears" symptom.
//
// The engine's mesh buffers are KTGL views filled by the constructor at base+0x62E2D0:
// it stores the ID3D12Resource at +0x10, takes GetGPUVirtualAddress() from it into
// +0x40 and copies the byte offset/size from a small descriptor. Our GpuBuffer keeps
// its ID3D12Resource at +0x18.
//
// The 3D handler (index buffer bind) is different: it passes &obj[0x40] straight to
// IASetIndexBuffer, so the object must carry a real D3D12_INDEX_BUFFER_VIEW
// (+40 BufferLocation, +48 SizeInBytes, +4C Format). There is no need for the engine's
// index constructor - a byte copy of the engine's own view with those fields replaced
// is enough.
//
// Both are built on the replay thread, inside the token. Calling the constructor from a
// worker or a remote thread crashed the game: it touches engine resource state.
#pragma once

#include "plugin.h"

struct MeshView {
  alignas(16) uint8_t storage[2][0x100] = {};
  std::atomic<uintptr_t> view{0};
  std::atomic<uintptr_t> reference{0};
  std::atomic<uintptr_t> buffer{0};
  std::atomic<uint32_t> builds{0};
  std::atomic<uint32_t> slot{0};
};

// `size` (and `format` for the index view) describe our own buffer. Passing 0 falls back to the
// legacy g_ownVbBytes / g_ownIbBytes / g_ownIbFormat globals, which only make sense for a single
// package - pass the slot's own values when more than one package can be loaded.
uintptr_t EnsureMeshView(MeshView& state, uintptr_t buffer, uintptr_t reference, uint64_t size = 0,
                         bool forceRebuild = false);
uintptr_t EnsureMeshIbView(MeshView& state, uintptr_t buffer, uintptr_t reference, uint64_t size = 0,
                           uint32_t format = 0);

extern std::atomic<uint64_t> g_ownVbBytes;   // byte size of our vertex buffer
extern std::atomic<uint64_t> g_ownIbBytes;   // byte size of our index buffer
extern std::atomic<uint32_t> g_ownIbFormat;  // DXGI_FORMAT_R16_UINT / R32_UINT

// Resolves the engine's vertex view constructor. Called once at initialize.
void InstallKtglViews();

// Returns the view to bind in place of `buffer`, rebuilding it when the engine swapped
// its own view object (`reference`) or when our buffer changed (a mesh reload).
uintptr_t EnsureOwnView(uintptr_t buffer, uintptr_t reference);
uintptr_t EnsureOwnIbView(uintptr_t buffer, uintptr_t reference);

// The vertex view currently in use, or 0. Lets the replacement code ignore the views it
// created itself when it samples the bound buffer.
uintptr_t CurrentOwnView();
