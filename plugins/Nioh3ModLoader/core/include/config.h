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
  int copyKeyHotkey = VK_F10;       // copy GeometryKey
  bool probeIndexed = true;
  bool probeNonIndexed = false;
  uint32_t minCount = 64;  // ignore UI quads and other tiny draws

  bool applyGeometry = true;
  bool applyTextures = true;
  bool textureTableRouting = true;
  bool frameStats = false;
};

extern Config g_config;
extern char g_iniPath[MAX_PATH];

int ParseHotkey(std::string_view text);
void LoadConfig(const char* pluginsDirectory);
