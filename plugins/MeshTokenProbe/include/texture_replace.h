#pragma once

#include "plugin.h"

// If plugins/MeshTokenProbe_textures/0x<hash>.dds exists, replaces the resolved texture.
// A layout change creates a new resource and swaps the pointer stored at resourceSlot.
// The copy is submitted on a private direct queue and mip 0 is read back for verification.
bool ReplaceTextureFromDds(uint32_t assetHash, uintptr_t resource, uintptr_t resourceSlot);
