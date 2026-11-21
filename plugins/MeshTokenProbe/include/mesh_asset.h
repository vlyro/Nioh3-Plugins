#pragma once

#include "draw_table.h"

constexpr uint32_t kMaxMeshAssetParts = 64;

struct MeshAssetPart {
  uint32_t index = 0;
  uint32_t stride = 0;
  uint32_t vertexCount = 0;
  uint32_t indexStart = 0;
  uint32_t indexCount = 0;
  uintptr_t vb[kStreamSlots] = {};
  uintptr_t ib = 0;
  bool index32 = false;
};

enum class MeshAssetStatus { kNotModel, kNotReady, kReady };

MeshAssetStatus ReadMeshAsset(uintptr_t asset, MeshAssetPart* parts, uint32_t capacity,
                              uint32_t* partCount);
