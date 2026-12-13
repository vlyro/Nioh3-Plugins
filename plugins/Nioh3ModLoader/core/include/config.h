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
  // While a draw that matches a slot is still waiting for its vertex/index pair to be accepted
  // (a resource reload hands the engine new view objects), hide that draw instead of letting the
  // engine draw the original mesh: one empty frame beats one frame of the un-modded model, which is
  // the flicker. Bounded to a few seconds after the slot last replaced a draw, so a pair that is
  // never accepted cannot erase the geometry for good.
  bool hideUnverifiedDraw = true;
  // Bind the mod's own KTGL view inside the 3C/3D bind token instead of swapping the command list
  // around every draw: the engine binds and draws our geometry itself, so a draw only rewrites its
  // index range - no per-draw bind/restore and no "already bound" fast path to fight. Verified in
  // game: vbSwap/ibSwap stay at 0 and the engine's own views never reach the stream.
  bool nativeBindSubstitution = true;
  bool applyTextures = true;
  // Force the buffer write for linear textures too. Swizzled textures are always written that way;
  // this only exists to compare the two paths on a linear resource.
  bool textureTileWrite = false;
  // Let the engine build the descriptor from the mod's texture when it creates the SRV, instead of
  // writing the descriptor on every draw (that write is what races with the engine).
  bool textureSrvSubstitute = true;
  // Re-encode the mod's blocks when the slot's runtime format differs but has the same footprint
  // (BC1 <-> BC4), instead of leaving that slot on the engine's texture.
  bool textureFormatAdapt = true;
  // Read a replacement's mip chain back on the worker right after the DDS upload, instead of
  // lazily on the replay thread the first time the texture is drawn. Removes the load-time hitch
  // (measured 717ms + 337ms of replay-thread time) but is opt-in: the first attempt crashed the
  // worker, so the default stays on the path that is known to work.
  bool texturePrefetch = false;
};

extern Config g_config;
extern char g_iniPath[MAX_PATH];

int ParseHotkey(std::string_view text);
void LoadConfig(const char* pluginsDirectory);
