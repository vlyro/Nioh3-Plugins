// Asset index: the engine's own hash -> object lookup.
//
// The rdb asset tables only map a hash to a *file* record; the runtime object that a
// hash produced is not stored next to it, so a hash cannot be turned into an
// ID3D12Resource by reading memory alone. The engine can do it, though: its asset id
// manager keeps a sorted fileKtid array plus the resolved items, and the two lookups
// below are the engine's own functions for exactly that:
//
//   GetResIdByFileKtid(fileKtid) -> resId
//   GetResItemById(resId)        -> GameAsset*   (its +0x10 is the created runtime object)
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

// Marks "the hotkey was pressed": the next token hook runs the lookup.
void RequestAssetLookup();

// Executes a pending lookup. Runs on the replay thread, inside a token hook.
void RunPendingAssetLookup();
