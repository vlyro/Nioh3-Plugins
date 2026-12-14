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
  // The engine resource's own description at the moment it was registered for SRV substitution.
  // A raw resource address is not an identity - the engine frees a texture and hands the address to
  // the next one - so the substitution is only valid while the resource at that address still has
  // this description. Filled by ApplyTextureOverride, checked by SubstituteModTexture.
  uint32_t registeredFormat = 0;
  uint64_t registeredWidth = 0;
  uint32_t registeredHeight = 0;
  uint32_t registeredMips = 0;
  uint32_t registeredArraySize = 0;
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
