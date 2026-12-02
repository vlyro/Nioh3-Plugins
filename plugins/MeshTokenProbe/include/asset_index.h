// Asset index: the engine's own hash -> object lookup.
//
// The asset id manager keeps a sorted fileKtid array plus the resolved items:
//
//   GetResIdByFileKtid(fileKtid) -> resId
//   GetResItemById(resId)        -> GameAsset*   (its +0x10 is the created runtime object)
//
// Runtime texture links are resolved after the engine lookup, in the background worker.
// The two engine calls above only run on the replay thread: the asset manager is not
// thread safe, and calling it from a worker crashed the game before (see ktgl_views.h).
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

// Marks a reload/export request: the next token hook resolves configured model/texture assets.
void RequestAssetLookup();

// Executes a pending reload/export lookup. Runs on the replay thread, inside a token hook.
void RunPendingAssetLookup();

// Resolves runtime links and uploads textures outside the replay thread.
void ProcessPendingTextureWork();
