#pragma once

#include "plugin.h"

// Resolves a mod-package DDS/G1T/G1TS source, or the legacy per-plugin texture directory.
// Packed sources and layout changes create a full resource and update the verified runtime Tex.
// Unchanged packed sources skip duplicate GPU writes. Mip 0 is read back for verification.
bool ReplaceTextureFromDds(uint32_t assetHash, uintptr_t resource, uintptr_t texture,
                           uint64_t runtimeSignature);
