#pragma once

#include "plugin.h"

struct RuntimeTextureAsset {
  uint32_t hash = 0;
  uintptr_t asset = 0;
  uintptr_t texture = 0;
  uintptr_t link = 0;
};

uint32_t ResolveRuntimeTextureRecords(RuntimeTextureAsset* assets, uint32_t count);
uint64_t RuntimeTextureSignature(const RuntimeTextureAsset& asset);
uint32_t FindRuntimeTextureHashByResource(uintptr_t resource);
