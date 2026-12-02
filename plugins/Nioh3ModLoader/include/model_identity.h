#pragma once

#include "draw_table.h"
#include "mesh_asset.h"

struct ModelDrawIdentity {
  uint32_t modelHash = 0;
  uint32_t part = 0;
  uint32_t partCount = 0;
};

void RegisterModelDrawIdentity(uint32_t modelHash, const std::vector<MeshAssetPart>& parts);
ModelDrawIdentity FindModelDrawIdentity(const Row& row);
ModelDrawIdentity FindModelDrawIdentity(const DrawSample& sample, uint32_t count, uint32_t start);
