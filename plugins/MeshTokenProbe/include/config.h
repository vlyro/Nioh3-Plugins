// Configuration: the ini keys, the skip rule list and the live reload.
//
// Two groups of keys behave differently:
//   * static ones (Enabled, Hotkey, DumpIntervalSec, TopN, MinCount, LogMarkers,
//     Probe*) are read once at initialize and need a restart;
//   * live ones (Skip*, Replace*, Own*) are re-read by ReloadSkip on every dump and
//     on the hotkey, so a row can be retargeted while the game runs.
#pragma once

#include "plugin.h"

struct Config {
  bool enabled = true;
  int hotkey = VK_F9;
  int exportHotkey = VK_F10;
  int selectPreviousHotkey = VK_F7;
  int selectNextHotkey = VK_F8;
  int toggleSelectedHotkey = VK_F6;
  int cycleBatchHotkey = VK_F5;
  int selectionModeHotkey = VK_F4;
  int dumpIntervalSec = 10;
  int topN = 40;
  uint32_t minCount = 64;  // ignore draws below this count (UI quads are 6)
  bool logMarkers = true;
  bool probeIndexed = true;
  bool probeNonIndexed = false;
  bool skipEnabled = false;

  // Replacement: draw one existing mesh in place of another by swapping the buffer
  // objects in the bind tokens. Only allowed between meshes with the same vertex
  // stride, so the vertex format the shader expects is unchanged.
  bool replaceEnabled = false;
  uint32_t fromCount = 0, fromStride = 0;  // the mesh on screen we want to hide
  uint32_t withCount = 0, withStride = 0;  // the mesh to show instead

  // Own geometry: build our own buffers from MeshTokenProbe_vb.bin / _ib.bin and
  // draw them where the From row used to be. This is what allows a topology change.
  bool ownEnabled = false;
  uint32_t ownStride = 0;
  bool ownIndex32 = false;
  bool ownSwapVb = true;  // bisect helpers: swap only one of the two buffers
  bool ownSwapIb = true;
  // Build a KTGL view over our own buffer instead of binding the raw GpuBuffer.
  // Without it the 3C handler reads zero VA/size fields and nothing draws.
  bool ownView = true;
  // 1 = view around our own buffer (normal). 2 = diagnostic: a byte copy of the
  // engine's own view, which points at the engine's resource and data. If 2 renders
  // and 1 does not, the view mechanism is fine and the problem is our buffer.
  int ownViewMode = 1;

  // Diagnostic: record every 2D texture the engine creates and list them on the hotkey.
  bool textureInventory = true;

  // Texture assets to resolve on the hotkey (TextureHashes=0x4DCA9955,...). The engine's
  // own asset lookup turns each into the object it created, and from there into the
  // ID3D12Resource that the replacement would write into.
  std::vector<uint32_t> textureHashes;

  // Assets exported by Nioh3ModLoader's export hotkey. Empty in the probe plugin.
  std::vector<uint32_t> exportModelHashes;
  std::vector<uint32_t> exportTextureHashes;
};

struct SkipRule {
  uint32_t count = 0;   // 0 = any
  uint32_t stride = 0;  // 0 = any
  uint32_t start = 0;   // 0 = any
};

constexpr uint32_t kMaxSkipRules = 32;

extern Config g_config;

// The skip list is re-read from the ini at every dump (and on the hotkey), so a
// mesh can be toggled without restarting the game. Two buffers are swapped with a
// release store: the replay thread reads one while the worker fills the other, and
// a rule that is one reload stale for a frame costs nothing.
extern SkipRule g_skipBuf[2][kMaxSkipRules];
extern std::atomic<uint32_t> g_skipCount[2];
extern std::atomic<int> g_skipActive;

int ParseHotkey(std::string_view text);
void ParsePair(const char* text, uint32_t& count, uint32_t& stride);
uint32_t ParseSkipRules(std::string_view text);

// Re-reads every live key. Returns the number of skip rules now active.
uint32_t ReloadSkip();

// Reads the static keys, then delegates the live ones to ReloadSkip.
void LoadConfig(const char* pluginsDirectory);

// Re-reads export target lists without disturbing active mesh replacements.
void ReloadExportConfig();
