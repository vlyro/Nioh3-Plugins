#pragma once

#include <cstdint>

#include "draw_table.h"

// Draw-scoped texture binding for the single-draw mod packages written by F12.
struct TextureOverrideArm {
  uint64_t packagePsHash = 0;
  uintptr_t packageId = 0;
  uint64_t psHash = 0;
  uint32_t shaderRegister = 0;
  uint32_t registerSpace = 0;
  uintptr_t resource = 0;
  uint32_t replaceFormat = 0;
  uint32_t replaceMips = 1;
  uint32_t replaceArraySize = 1;
  bool replaceCube = false;
};

void InitializeModLoader();
bool ModsEnabled();
void ToggleMods();
void PollMods(bool force);
void LogMods();

// Keyed draws resolve the original packet at token replay. Only the matching
// DrawIndexedInstanced call binds our buffers, then restores the engine views.
void ArmGeometryKey(const DrawSample& sample, uint32_t count, uint32_t start, void* ctx);
void DisarmGeometryKey();
bool BeginGeometryKeyDraw(void* list, uint32_t& count, uint32_t& start, int32_t baseVertex);
void EndGeometryKeyDraw(void* list);

// Called on the replay thread from the draw token, consumed by descriptor_probe in the
// D3D12 DrawIndexedInstanced hook on the same thread.
void ArmTextureOverrides();
uint32_t ArmedTextureOverrides(TextureOverrideArm* arms, uint32_t capacity);
void DisarmTextureOverrides();
bool HasArmedTextures();

void SkipModDraws(uint32_t* payload);
