#pragma once

#include <cstdint>
#include <string>

#include "draw_table.h"

// Draw-scoped texture binding for the single-draw mod packages written by F12.
struct TextureOverrideArm {
  uint64_t psHash = 0;
  uint32_t shaderRegister = 0;
  uint32_t registerSpace = 0;
  uintptr_t resource = 0;
  uint32_t replaceFormat = 0;
  uint32_t replaceWidth = 0;
  uint32_t replaceHeight = 0;
  uint32_t replaceMips = 1;
  uint32_t replaceArraySize = 1;
  bool replaceCube = false;
  uint32_t originalFormat = 0;
  uint32_t originalWidth = 0;
  uint32_t originalHeight = 0;
  uint32_t originalMips = 0;
  uint32_t originalArraySize = 0;
  bool hasOriginal = false;
};

void InitializeModLoader();
void PollMods(bool force);
void LogMods();

// Called on the replay thread from the draw token, consumed by descriptor_probe in the
// D3D12 DrawIndexedInstanced hook on the same thread.
void ArmTextureOverrides(const DrawSample& sample, uint32_t count, uint32_t start);
uint32_t ArmedTextureOverrides(TextureOverrideArm* arms, uint32_t capacity);
// `descriptor` is the CPU handle the replacement view must be written to (the plugin's own heap
// slice), `original` is the resource the engine's own descriptor binds for that slot.
bool ApplyTextureOverride(const TextureOverrideArm& arm, uintptr_t descriptor, uintptr_t original,
                          std::string& error);

// Token-layer replacement for the draws that match a package.
//
// The bind tokens are only observed: the engine's bind handler has an "already bound" fast
// path that compares the token payload with the replay context, so rewriting a payload
// leaves a value the engine will trust on a later replay and skip a bind that is no longer
// in effect (the weapon parts then draw with each other's buffers). Geometry is swapped at
// the draw token instead, and RestoreModDrawBinding puts the engine's own binding back.
bool ApplyModVertexBinding(uint32_t* payload);
bool ApplyModIndexBinding(uint32_t* payload);
bool ApplyModDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload,
                  void* ctx);
void RestoreModDrawBinding(void* ctx, const DrawSample& sample);
bool SkipModDraws(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload);
