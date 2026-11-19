// Texture content hash: identify a texture by the bytes the engine uploaded into it.
//
// This is the mechanism 3DMigoto uses, and it is the only one that generalises: the asset
// hash never reaches D3D12 (see asset_index.h) and the created object does not reference
// its resource, but the *data* does travel through a place we can see.
//
// The engine uploads a texture the only way D3D12 allows: CopyTextureRegion from an
// UPLOAD-heap buffer into the texture. That buffer is CPU readable, so at the moment of
// the copy both ends are known:
//
//   pSrc->pResource : upload buffer (mapped, readable)
//   pDst->pResource : the texture we want
//
// Hashing the uploaded bytes therefore produces a value that can be computed offline from
// the .dds / .g1ts we want to install, and matching the two is exact for any model.
//
// The command list vtable offsets used here are the canonical ID3D12GraphicsCommandList
// ones; they were verified against this engine (SetIndexBuffer 0x158, SetVertexBuffers
// 0x160, ResourceBarrier 0xD0, SetPipelineState 0xC8 all land where the header order
// says), so CopyTextureRegion is 0x80 as usual.
#pragma once

#include "plugin.h"

// Called from a token hook with the replay context's command list. Only remembers the
// pointer: the patch itself is applied by the worker, never from the replay thread.
void ObserveCommandListForTextures(void* commandList);

// Hooks D3D12CreateDevice and, through it, every command list at creation, so the copy hook
// is live before the first texture is uploaded. Must be called from plugin init.
void InstallTextureContentAtDeviceCreation();

// True once D3D12CreateDevice is hooked. The worker keeps retrying until it is.
bool D3D12DeviceHookLive();

// One retry from the worker, in case d3d12.dll appeared without going through a watched
// loader call.
void RetryDeviceHook();

// Rebuilds the texture pointer set the hot path probes. Call from the worker.
void EnsureTextureContentSet();

// Applies the CopyTextureRegion hook once the command list is known. Call from the worker.
void InstallTextureContentHook();

// FNV-1a 64 over the block rows of a mip, in the layout the engine sees.
uint64_t HashTextureContent(const void* data, uint32_t width, uint32_t height, uint32_t format,
                            uint32_t rowPitch);

// One line per recorded texture (content hash -> resource), plus a summary.
void LogTextureContentTable();

// Looks up a resource by the content hash computed offline. 0 when not recorded yet.
uintptr_t FindResourceByContentHash(uint64_t hash);
