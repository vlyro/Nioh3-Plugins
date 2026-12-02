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
void InstallResourceConstructorHooks(ID3D12Device* device);
bool D3D12DeviceHookLive();
void RetryDeviceHook();

// Legacy content inventory helpers used by the diagnostic log.
uint64_t HashTextureContent(const void* data, uint32_t width, uint32_t height, uint32_t format,
                            uint32_t rowPitch);
void LogTextureContentTable();
uintptr_t FindResourceByContentHash(uint64_t hash);
