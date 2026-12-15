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

  // Each exported draw needs its own binding, even when two parts share a material.
  bool SameCapture(const DrawBoundTexture& other) const {
    return drawCount == other.drawCount && drawStart == other.drawStart &&
           drawVb == other.drawVb && drawIb == other.drawIb && modelPart == other.modelPart &&
           resource == other.resource && shaderRegister == other.shaderRegister &&
           registerSpace == other.registerSpace && pipeline == other.pipeline;
  }
};

void ObserveDrawBindingCommandList(void* commandList);
void InstallDrawBindingHooks();
void RequestDrawTextureCaptures(const std::vector<DrawTextureCaptureRequest>& requests);
void ArmDrawTextureCapture(const DrawSample& sample, uint32_t count, uint32_t start);
void DisarmDrawTextureCapture();
bool WaitDrawTextureCapture(uint32_t timeoutMs);
std::vector<DrawBoundTexture> CapturedDrawTextures();
