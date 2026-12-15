#pragma once

#include "plugin.h"

struct D3D12_SHADER_RESOURCE_VIEW_DESC;
struct ID3D12Device;

// Original view parameters and resource captured before a texture is replaced.
bool FindShaderResourceViewDesc(uintptr_t handle, D3D12_SHADER_RESOURCE_VIEW_DESC* desc);
uintptr_t FindShaderResourceViewResource(uintptr_t handle);

// Hooks D3D12CreateDevice and the engine view constructor to track SRV creation and copies.
void InstallTextureContentAtDeviceCreation();

void InstallResourceConstructorHooks(ID3D12Device* device);
bool D3D12DeviceHookLive();
void ResetTableCandidate();
void ObserveMaterialBinding(void* list, uintptr_t cpu);
void ConfirmTableCandidate(void* list, uint64_t psHash, uint32_t mask);
void LogTableRouting();
uint64_t ConfirmedTextureDraws();
void ResumeTableTracking();

// Exclude our own DDS transfers from export tracking; copies still execute.
void SetTextureCopySuppressed(bool suppressed);

// Content inventory helpers used by the export path.
uint64_t HashTextureContent(const void* data, uint32_t width, uint32_t height, uint32_t format,
                            uint32_t rowPitch);
