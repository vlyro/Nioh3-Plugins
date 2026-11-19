// Texture inventory: what the engine actually creates.
//
// Replacing a texture at run time needs its ID3D12Resource. The engine does not keep the
// asset hash next to it (verified with CE: the hash only appears in the rdb asset tables),
// so the only way in is the creation call itself: hook the device's
// CreateCommittedResource, record every 2D texture it makes, and correlate afterwards.
//
// This file only observes. Nothing is written and no resource is touched.
#pragma once

#include "plugin.h"

// Installed once the GfxDevice pointer is known (captured by the buffer factory hook).
// Safe to call repeatedly.
void MaybeInstallTextureInventory();

// True once the creation hook is in place (so a late install can be spotted: textures
// created before this point are not recorded).
bool TextureInventoryInstalled();

// One line: how many 2D textures were recorded / created in total.
void LogTextureInventorySummary();

// Writes every recorded texture to the log: index, format, size, mips, resource.
void LogTextureInventory();
