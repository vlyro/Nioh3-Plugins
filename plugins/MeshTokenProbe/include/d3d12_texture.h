// Texture inventory: what the engine actually creates.
//
// Replacing a texture at run time needs its ID3D12Resource. This inventory hooks resource
// creation to record its dimensions and lifetime; asset_index.cpp separately resolves a
// configured StreamingTexContext hash to its resource.
//
// The device is not the GfxDevice the buffer factory receives - that one is the engine's
// own wrapper and holds no D3D12 pointer at all. The reachable handle is the replay
// thread's command list (draw_table.h: kCtxCommandList), and GetDevice on it (vtable
// +0x38) returns the real ID3D12Device.
//
// This file only observes. Nothing is written and no resource is touched.
#pragma once

#include "plugin.h"

// Called with an ID3D12Resource (ours: the GpuBuffer at +0x18). The first call resolves
// the device with GetDevice and installs the creation hook; later calls cost one atomic
// read. A resource is used rather than the replay context's command list because the
// command list the engine holds is a wrapper whose vtable is shifted by three slots - a
// guessed GetDevice offset there calls an unrelated method.
void ObserveResource(void* resource);

// Fallback installer for the case where the device pointer is already known.
void MaybeInstallTextureInventory();

// True once the creation hook is in place (so a late install can be spotted: textures
// created before this point are not recorded).
bool TextureInventoryInstalled();

// Looks a recorded texture up by its ID3D12Resource. Used to decide whether a
// CopyTextureRegion destination is a texture worth hashing.
bool IsKnownTexture(uintptr_t resource, uint32_t* width, uint32_t* height, uint32_t* mips,
                    uint32_t* format);

// One recorded texture, for callers that need more than the resource pointer.
struct TextureInfo {
  uintptr_t resource = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mips = 0;
  uint32_t format = 0;
  uint32_t layout = 0;
  uint32_t arraySize = 0;
  uint32_t heapType = 0;  // 1 = DEFAULT, 2 = UPLOAD, 3 = READBACK, 4 = reserved
  uint64_t tick = 0;      // GetTickCount64 at creation
  uint32_t assetHint = 0; // asset hash of the file opened just before creation
};

// Records a texture created outside CreateCommittedResource (placed resource), so the
// inventory covers the staging textures too.
void RecordTextureResource(void* resource, const void* resourceDesc, uint32_t heapType,
                           uintptr_t resourceSlot = 0);

// The real ID3D12Device, resolved from one of our own resources. 0 until a buffer exists.
uintptr_t D3D12Device();

// Records the device discovered before the first resource exists (D3D12CreateDevice).
void SetD3D12Device(uintptr_t device);

// Number of recorded textures, and the resource of one of them.
uint32_t TextureInventoryCount();
bool GetTextureResource(uint32_t index, uintptr_t* resource);
bool GetTextureInfo(uint32_t index, TextureInfo* info);
bool GetTextureInfoForResource(uintptr_t resource, TextureInfo* info);

// One line: how many 2D textures were recorded / created in total.
void LogTextureInventorySummary();

// Writes every recorded texture to the log: index, format, size, mips, resource.
void LogTextureInventory();
