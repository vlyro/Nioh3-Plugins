#pragma once

#include "plugin.h"

// Nioh3ModLoader.ini: entry points only. Mod packages live in <game>/mods.
struct Config {
  bool enabled = true;
  int hotkey = VK_F9;               // reload mods
  int exportHotkey = VK_F12;        // export the selected draw
  int selectPreviousHotkey = VK_F7; // previous candidate draw
  int selectNextHotkey = VK_F8;     // next candidate draw
  int cycleBatchHotkey = VK_F5;     // batch 1 / 10 / 25
  int toggleSelectedHotkey = VK_F6; // hide / show the selected batch
  int copyMatchHotkey = VK_F10;     // copy the selected draw's match string
  bool probeIndexed = true;
  bool probeNonIndexed = false;
  uint32_t minCount = 64;  // ignore UI quads and other tiny draws

  bool applyGeometry = true;
  bool applyTextures = true;
  // Re-point the engine's copied descriptors at the mod's textures right after the engine copies
  // them. Kept off by default - every variant of writing into the engine's own descriptor heaps
  // from that hook crashed the game shortly after launch.
  bool textureDescriptorFix = false;
  // Write a 64KB-swizzled texture with CopyTiles instead of CopyTextureRegion. Off means the
  // in-place copy is used for those textures as well, which is the thing being measured.
  bool textureTileWrite = false;
  // Opt-in: read the written texture back and log the comparison. The readback of a 64KB
  // swizzled resource is not a defined operation, so its verdict is not used to pick a path.
  bool textureVerifyLog = false;
  // Diagnostic: log the caller stack of every SRV creation (material-level investigation).
  bool srvStackLog = false;
  // Diagnostic: find the memory locations that hold an engine texture pointer (material table).
  bool materialProbe = false;
  // Rebuild the engine's descriptor from the mod's texture when it creates the SRV, instead of
  // writing the descriptor on every draw (that write is what races with the engine).
  bool textureSrvSubstitute = true;
  // Opt-in: replace the texture pointers inside the engine's material structures.
  bool materialPatch = false;
  // Re-encode the mod's blocks when the slot's runtime format differs but has the same footprint
  // (BC1 <-> BC4), instead of leaving that slot on the engine's texture.
  bool textureFormatAdapt = true;
  // Opt-in: drop the engine's streaming uploads into textures the mod already wrote, so nothing can
  // put the original tiles back.
  bool textureBlockEngineUploads = false;
  // Material-level: re-point the engine's own texture view objects at the mod's textures.
  bool materialViewPatch = false;
};

extern Config g_config;
extern char g_iniPath[MAX_PATH];

int ParseHotkey(std::string_view text);
void LoadConfig(const char* pluginsDirectory);
