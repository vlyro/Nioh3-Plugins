// Asset index: the engine's own hash -> object lookup.
//
// The asset id manager keeps a sorted fileKtid array plus the resolved items:
//
//   GetResIdByFileKtid(fileKtid) -> resId
//   GetResItemById(resId)        -> GameAsset*   (its +0x10 is the created runtime object)
//
// StreamingTexContext leads through +0x08 -> +0x10 -> +0x28 to a texture-data object.
// Its first field is only the base resource; a packed texture may instead use a reserved
// resource in the same object. The query validates the base pointer with GetDesc.
//
// Both are resolved by signature (the same ones LooseFileLoader uses), so a rebuild that
// moves them is survivable, and both are CALLS INTO THE ENGINE. They therefore only ever
// run on the replay thread: the asset manager is not thread safe, and calling it from a
// worker crashed the game before (see the note in ktgl_views.h).
//
// The lookup is on demand: a hotkey marks a request, the next draw token executes it.
#pragma once

#include "plugin.h"

// Resolves the two lookups and the GameManager global. Called once at initialize.
void InstallAssetIndex();

// Watches file opens for asset names (0x<HEX>.g1t/.g1ts/.fdata) and remembers the hash
// briefly, so the texture created right afterwards can be attributed to it.
void InstallFileWatch();

// The asset hash of the most recent file open that no texture has claimed yet, or 0.
uint32_t ClaimAssetHashForTexture();

// Marks "the hotkey was pressed": the next token hook resolves configured model/texture assets.
void RequestAssetLookup();

// Executes a pending lookup. Runs on the replay thread, inside a token hook.
void RunPendingAssetLookup();
