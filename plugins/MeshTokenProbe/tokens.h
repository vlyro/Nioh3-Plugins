// The token handler hooks.
//
// The engine does not call D3D12 from the game thread. It records a token stream
// (KtglContext + 0x3C40) which the single "SynergisticDispatcherTask" replay thread
// turns into D3D12 calls. Those tokens are exactly the D3D11-style calls a 3DMigoto
// user knows:
//
//   tok 3C  SynTokSetVertexBufferTracked  IASetVertexBuffers   {hdr slot|stride, u32 off, u64 vb}
//   tok 3D  SynTokSetIndexBuffer          IASetIndexBuffer     {hdr, u64 ib}
//   tok 6A  SynTokDrawIndexed             DrawIndexedInstanced {hdr topology, u32, u32, u32 start, u32 count}
//   tok 69  SynTokDraw                    DrawInstanced        {hdr topology, u32 startVertex, u32 vertexCount}
//
// So "which vertex buffer / which index count does this draw use" is readable at the
// draw token itself: the bindings are already in the context (see draw_table.h for the
// offsets) and the counts are in the token payload.
#pragma once

#include "plugin.h"

// Hooks 3C/3D/69/6A (and the marker tokens when LogMarkers is on). Returns false when no
// draw token could be hooked - the probe would report nothing in that case.
bool InstallTokenHooks();
