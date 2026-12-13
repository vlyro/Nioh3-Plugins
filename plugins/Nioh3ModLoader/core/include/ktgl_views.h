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

// `size` (and `format` for the index view) describe our own buffer and are required. The view is
// cached per slot: it is rebuilt only when the engine's reference view object changes (a resource
// reload) or when our buffer was rebuilt.
uintptr_t EnsureMeshView(MeshView& state, uintptr_t buffer, uintptr_t reference, uint64_t size);
uintptr_t EnsureMeshIbView(MeshView& state, uintptr_t buffer, uintptr_t reference, uint64_t size,
                           uint32_t format);

// Resolves the engine's vertex view constructor. Called once at initialize. Optional: when the
// rva does not resolve, EnsureMeshView builds the vertex view by copying the engine's own
// reference view (the way the index view is always built) and logs the downgrade once.
void InstallKtglViews();
