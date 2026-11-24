#pragma once

#include "draw_table.h"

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

MeshAssetStatus ReadMeshAsset(uintptr_t asset, std::vector<MeshAssetPart>& parts,
                              uint64_t* signature = nullptr);
