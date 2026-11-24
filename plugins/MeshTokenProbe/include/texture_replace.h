#pragma once

#include "plugin.h"

// Resolves a Mesh_Mods DDS/G1T/G1TS source, or the legacy plugins/MeshTokenProbe_textures DDS.
// Packed sources and layout changes create a full resource and update the verified runtime Tex.
// Unchanged packed sources skip duplicate GPU writes. Mip 0 is read back for verification.
bool ReplaceTextureFromDds(uint32_t assetHash, uintptr_t resource, uintptr_t texture,
                           uint64_t runtimeSignature);
