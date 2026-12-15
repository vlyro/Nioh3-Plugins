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
void ArmTextureOverrides(const DrawSample& sample, uint32_t count, uint32_t start);
uint32_t ArmedTextureOverrides(TextureOverrideArm* arms, uint32_t capacity);
void DisarmTextureOverrides();
bool HasArmedTextures();

// Legacy match-only packages use token-layer replacement.
//
// The 3C/3D payload's view pointer is replaced with our own KTGL view, so the engine's own bind
// handler issues the D3D12 call and the draw token only rewrites the index range. The rewritten
// payload stays consistent with the replay context, which is what the engine's "already bound, skip
// the bind" fast path compares.
//
// A vertex bind additionally requires the token's offset to be zero (VertexBindOffsetOk): the engine
// computes BufferLocation from our view's +0x40 plus the token offset, and our view cannot express a
// non-zero one. The stride is validated on the draw instead, where the engine's own value is known.
bool ApplyModVertexBinding(uint32_t* payload);
bool ApplyModIndexBinding(uint32_t* payload);
bool ApplyModDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload,
                  void* ctx);
bool SkipModDraws(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload);
