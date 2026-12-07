#pragma once

#include "plugin.h"

struct D3D12_SHADER_RESOURCE_VIEW_DESC;
struct ID3D12Device;

// Original view parameters and resource captured before a texture is replaced.
bool FindShaderResourceViewDesc(uintptr_t handle, D3D12_SHADER_RESOURCE_VIEW_DESC* desc);
uintptr_t FindShaderResourceViewResource(uintptr_t handle);
void FreezeShaderResourceView(uintptr_t handle);

// Hooks D3D12CreateDevice and the engine view constructor to track SRV creation and copies.
void InstallTextureContentAtDeviceCreation();

// Re-points the engine's own texture view objects that still reference `original` at
// `replacement`, so the engine builds its SRVs from the mod's texture from now on.
// Returns the number of views patched.
uint32_t PatchEngineMaterialViews(uintptr_t original, uintptr_t replacement);

// Same, but only for the engine view that produced `descriptor`.
uint32_t PatchEngineDescriptorView(uintptr_t descriptor, uintptr_t original,
                                   uintptr_t replacement);
void InstallResourceConstructorHooks(ID3D12Device* device);
bool D3D12DeviceHookLive();
void RetryDeviceHook();

// The engine builds a material's shader resource views on whatever thread is recording. A mod that
// rewrites those descriptors at draw time races with that work (the GPU can end up reading the
// original again), which shows up as flicker. Substituting the resource once, when the view is
// created, keeps every copy of the descriptor pointing at the replacement.
// Called before the engine's CreateShaderResourceView; return true to create the view for
// `replacement` with the (possibly rewritten) `desc`.
using SrvSubstitutionCallback = bool (*)(uintptr_t resource,
                                         D3D12_SHADER_RESOURCE_VIEW_DESC& desc,
                                         uintptr_t& replacement);
void SetSrvSubstitutionCallback(SrvSubstitutionCallback callback);

// The engine also fills descriptor heaps by copying views from a template heap. A mod that
// discovered a target resource only after the template was built has to re-point both the copied
// descriptor and the template entry, or every frame the copy puts the original back.
// `destination`/`source` are CPU handles and `count` * `increment` is the copied byte range.
using DescriptorCopyObserver = void (*)(uintptr_t destination, uintptr_t source, uint32_t count,
                                        uint32_t increment);
void SetDescriptorCopyObserver(DescriptorCopyObserver observer);

// The plugin copies engine tables into its own heap every frame; recording those copies would
// flood the SRV cache with transient plugin handles (and feed them to the copy observer).
void SetDescriptorCopySuppressed(bool suppressed);

// The engine fills 64KB swizzled textures with CopyTiles and streams over whatever a mod wrote
// there. Called for every tile upload with the destination resource.
using TiledUploadObserver = void (*)(uintptr_t tiledResource, uint32_t subresource);
void SetTiledUploadObserver(TiledUploadObserver observer);

// Returns true when an upload into that resource should be dropped (the mod owns its pixels).
using TiledUploadBlocker = bool (*)(uintptr_t tiledResource);
void SetTiledUploadBlocker(TiledUploadBlocker blocker);

// Legacy content inventory helpers used by the diagnostic log.
uint64_t HashTextureContent(const void* data, uint32_t width, uint32_t height, uint32_t format,
                            uint32_t rowPitch);
void LogTextureContentTable();
uintptr_t FindResourceByContentHash(uint64_t hash);
