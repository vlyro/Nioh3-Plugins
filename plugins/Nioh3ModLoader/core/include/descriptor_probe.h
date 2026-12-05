#pragma once

#include <string>
#include <vector>

#include "plugin.h"

struct DrawTextureCaptureRequest {
  uint32_t count = 0;
  uint32_t start = 0;
  uintptr_t vb = 0;
  uintptr_t ib = 0;
  uint32_t modelPart = UINT32_MAX;
  bool collectVariants = false;
};

struct DrawSample;

struct DrawBoundTexture {
  uint32_t rootParameter = 0;
  uint32_t descriptorIndex = 0;
  uint32_t shaderRegister = 0;
  uint32_t registerSpace = 0;
  uint32_t assetHash = 0;
  uint32_t format = 0;
  uintptr_t resource = 0;
  uintptr_t descriptor = 0;
  uint32_t drawCount = 0;
  uint32_t drawStart = 0;
  uintptr_t drawVb = 0;
  uintptr_t drawIb = 0;
  uintptr_t pipeline = 0;
  uint64_t psHash = 0;
  uint32_t modelPart = UINT32_MAX;
  std::string resourceName;
  bool cube = false;
  bool pixelShaderExact = false;
};

void ObserveDrawBindingCommandList(void* commandList);
void InstallDrawBindingHooks();
void RequestDrawTextureCapture(uint32_t count, uint32_t start, uintptr_t vb = 0, uintptr_t ib = 0);
void RequestDrawTextureCaptures(const std::vector<DrawTextureCaptureRequest>& requests);
void ArmDrawTextureCapture(const DrawSample& sample, uint32_t count, uint32_t start);
void DisarmDrawTextureCapture();
bool WaitDrawTextureCapture(uint32_t timeoutMs);
std::vector<DrawBoundTexture> CapturedDrawTextures();
std::string DrawTextureCaptureSummary();

void PatchDescriptorProbe(void** vtable, uintptr_t d3d12Start, uintptr_t d3d12End);
void LogDescriptorProbe();
