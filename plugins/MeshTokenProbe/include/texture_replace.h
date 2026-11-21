#pragma once

#include "plugin.h"

// Uses a Mesh_Mods DDS/G1T/G1TS source, or the legacy plugins/MeshTokenProbe_textures DDS.
// Packed sources select a known reserved resource in textureData when one is unambiguous.
// Layout changes and packed G1T sources create a new resource and swap resourceSlot.
// New resources also update a valid SRV descriptor stored at resourceSlot+0x18.
// Unchanged packed sources skip duplicate GPU writes. Mip 0 is read back for verification.
bool ReplaceTextureFromDds(uint32_t assetHash, uintptr_t resource, uintptr_t resourceSlot,
                           uintptr_t streamEntry);
