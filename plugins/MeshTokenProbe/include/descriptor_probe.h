// Descriptor probe: find out which textures a draw actually binds.
//
// The frame capture settled that this engine does bind descriptors per draw after all -
// Nsight counted 3275 ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable calls in one
// frame - while the token handlers never issue one. So the binding happens in the renderer,
// on the same command list our mesh hooks already touch, and slot 0x100 of that vtable is
// the call to intercept.
//
// The probe is read-only: it counts the calls (which must land near the capture's 3275, or
// the slot is wrong) and, for each bound table, resolves the descriptors back to resources
// and reports the ones that are one of our textures.
//
// Resolving a D3D12_GPU_DESCRIPTOR_HANDLE needs the owning heap, because the handle is just
// an offset into it. The heaps are captured from SetDescriptorHeaps (0xE0); each one is
// asked once for its GPU base, CPU base and size, and the device for the descriptor
// increment. Nothing here writes anything.
#pragma once

#include "plugin.h"

// Patches slots 0xE0 and 0x100 of a command list vtable. Called once, from the code that
// already patches that list for the copy hooks.
void PatchDescriptorProbe(void** vtable, uintptr_t d3d12Start, uintptr_t d3d12End);

// One line per counter, plus the matches found so far.
void LogDescriptorProbe();
