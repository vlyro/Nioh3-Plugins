#include "config.h"

#include <algorithm>

#include "replacement.h"

Config g_config;

SkipRule g_skipBuf[2][kMaxSkipRules];
std::atomic<uint32_t> g_skipCount[2] = {{0}, {0}};
std::atomic<int> g_skipActive{0};

int ParseHotkey(std::string_view text) {
  std::string key;
  for (const char raw : text) {
    const auto ch = static_cast<unsigned char>(raw);
    if (ch == ' ' || ch == '\t') continue;
    key.push_back(static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 0x20 : ch));
  }
  if (key.size() >= 2 && key[0] == 'F') {
    try {
      const int number = std::stoi(key.substr(1));
      if (number >= 1 && number <= 24) return VK_F1 + number - 1;
    } catch (...) {
    }
  }
  return 0;
}

unsigned long long ParseNumber(const std::string& text) {
  if (text.empty()) return 0;
  try {
    return std::stoull(text, nullptr, 0);
  } catch (...) {
    return 0;
  }
}

std::vector<uint32_t> ParseHashList(const std::string& text) {
  std::vector<uint32_t> hashes;
  std::string token;
  auto flush = [&]() {
    if (!token.empty()) {
      const auto value = ParseNumber(token);
      if (value != 0 && value <= 0xFFFFFFFFull) hashes.push_back(static_cast<uint32_t>(value));
      token.clear();
    }
  };
  for (const char ch : text) {
    if (ch == ',' || ch == ';' || ch == ' ' || ch == '\t') flush();
    else token.push_back(ch);
  }
  flush();
  return hashes;
}

// Rules are comma separated. Accepted forms:
//   <count>
//   <count>:<stride>
//   <count>:<stride>:<start>
// A zero field means "any", so "3312:52" kills a mesh in every pass it appears in.
// The parsed set replaces the previous one and is published with a release store,
// so the replay thread never has to lock.
uint32_t ParseSkipRules(std::string_view text) {
  const int target = 1 - g_skipActive.load(std::memory_order_relaxed);
  SkipRule* out = g_skipBuf[target];
  uint32_t used = 0;

  std::string item;
  const auto flush = [&]() {
    if (item.empty() || used >= kMaxSkipRules) {
      item.clear();
      return;
    }
    unsigned long long values[3] = {0, 0, 0};
    int field = 0;
    size_t start = 0;
    for (size_t i = 0; i <= item.size() && field < 3; ++i) {
      if (i == item.size() || item[i] == ':') {
        values[field++] = ParseNumber(item.substr(start, i - start));
        start = i + 1;
      }
    }
    SkipRule rule;
    rule.count = static_cast<uint32_t>(values[0]);
    rule.stride = field > 1 ? static_cast<uint32_t>(values[1]) : 0;
    rule.start = field > 2 ? static_cast<uint32_t>(values[2]) : 0;
    if (rule.count != 0 || rule.stride != 0 || rule.start != 0) out[used++] = rule;
    item.clear();
  };
  for (const char ch : text) {
    if (ch == ',' || ch == ';') {
      flush();
    } else if (ch != ' ' && ch != '\t') {
      item.push_back(ch);
    }
  }
  flush();

  g_skipCount[target].store(used, std::memory_order_release);
  g_skipActive.store(target, std::memory_order_release);
  return used;
}

// "count:stride" -> both fields (missing parts stay 0 = "any").
void ParsePair(const char* text, uint32_t& count, uint32_t& stride) {
  count = 0;
  stride = 0;
  if (text == nullptr || text[0] == 0) return;
  const std::string item(text);
  const size_t colon = item.find(':');
  count = static_cast<uint32_t>(
      ParseNumber(colon == std::string::npos ? item : item.substr(0, colon)));
  if (colon != std::string::npos) {
    stride = static_cast<uint32_t>(ParseNumber(item.substr(colon + 1)));
  }
}

void ReloadExportConfig() {
  char hashes[2048] = {};
  GetPrivateProfileStringA(kConfigSection, "ExportModels", "", hashes, sizeof(hashes), g_iniPath);
  g_config.exportModelHashes = ParseHashList(hashes);
  GetPrivateProfileStringA(kConfigSection, "ExportTextures", "", hashes, sizeof(hashes), g_iniPath);
  g_config.exportTextureHashes = ParseHashList(hashes);
}

// Re-reads the live keys (Skip + replacement) from the ini. Called on every dump
// and on the hotkey, so both can be changed while the game keeps running.
uint32_t ReloadSkip() {
  char skip[512] = {};
  GetPrivateProfileStringA(kConfigSection, "Skip", "", skip, sizeof(skip), g_iniPath);
  g_config.skipEnabled = GetPrivateProfileIntA(kConfigSection, "SkipEnabled", 0, g_iniPath) != 0;

  char from[64] = {};
  char with[64] = {};
  GetPrivateProfileStringA(kConfigSection, "ReplaceFrom", "", from, sizeof(from), g_iniPath);
  GetPrivateProfileStringA(kConfigSection, "ReplaceWith", "", with, sizeof(with), g_iniPath);
  const bool wantReplace =
      GetPrivateProfileIntA(kConfigSection, "ReplaceEnabled", 0, g_iniPath) != 0;

  uint32_t fromCount = 0, fromStride = 0, withCount = 0, withStride = 0;
  ParsePair(from, fromCount, fromStride);
  ParsePair(with, withCount, withStride);

  // Own-geometry keys. When on, "with" is not a row anymore: the buffers are ours,
  // so the stride guard compares against OwnVertexStride.
  g_config.ownEnabled = GetPrivateProfileIntA(kConfigSection, "OwnEnabled", 0, g_iniPath) != 0;
  g_config.ownStride = static_cast<uint32_t>(
      std::max<int>(0, GetPrivateProfileIntA(kConfigSection, "OwnVertexStride", 0, g_iniPath)));
  g_config.ownIndex32 = GetPrivateProfileIntA(kConfigSection, "OwnIndex32", 0, g_iniPath) != 0;
  g_config.ownSwapVb = GetPrivateProfileIntA(kConfigSection, "OwnSwapVb", 1, g_iniPath) != 0;
  g_config.ownSwapIb = GetPrivateProfileIntA(kConfigSection, "OwnSwapIb", 1, g_iniPath) != 0;
  g_config.ownView = GetPrivateProfileIntA(kConfigSection, "OwnView", 1, g_iniPath) != 0;
  g_config.ownViewMode = GetPrivateProfileIntA(kConfigSection, "OwnViewMode", 1, g_iniPath);
  if (g_config.ownEnabled) {
    withCount = 0;
    withStride = g_config.ownStride;
  } else {
    g_ownActive.store(false, std::memory_order_release);
  }

  const bool changed = wantReplace != g_config.replaceEnabled || fromCount != g_config.fromCount ||
                       fromStride != g_config.fromStride || withCount != g_config.withCount ||
                       withStride != g_config.withStride;
  if (changed) {
    // Forget the buffer objects learned for the previous pair.
    g_repl.fromVb.store(0, std::memory_order_release);
    g_repl.fromIb.store(0, std::memory_order_release);
    g_repl.withVb.store(0, std::memory_order_release);
    g_repl.withIb.store(0, std::memory_order_release);
    g_repl.withIndexCount.store(0, std::memory_order_release);
    g_repl.withStart.store(0, std::memory_order_release);
    g_config.fromCount = fromCount;
    g_config.fromStride = fromStride;
    g_config.withCount = withCount;
    g_config.withStride = withStride;
    g_config.replaceEnabled = wantReplace;
    if (wantReplace && fromCount != 0 && withCount != 0 && fromStride != withStride) {
      _MESSAGE("%s: replacement needs the same stride on both rows (%u vs %u) - it would read "
               "misaligned vertices, so it stays off",
               kPluginName, fromStride, withStride);
      g_config.replaceEnabled = false;
    } else if (wantReplace) {
      _MESSAGE("%s: replacement ON %u:%u -> %u:%u (buffers are learned from the next draws)",
               kPluginName, fromCount, fromStride, withCount, withStride);
    }
  }

  return ParseSkipRules(skip);
}

void LoadConfig(const char* pluginsDirectory) {
  try {
    const std::filesystem::path dir =
        pluginsDirectory != nullptr ? std::filesystem::path(pluginsDirectory)
                                    : std::filesystem::path{};
    const std::string iniPath = (dir / (std::string(kPluginName) + ".ini")).string();
    strncpy_s(g_iniPath, iniPath.c_str(), _TRUNCATE);
    const bool exists = GetFileAttributesA(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES;

    g_config.enabled = GetPrivateProfileIntA(kConfigSection, "Enabled", 1, iniPath.c_str()) != 0;
    g_config.dumpIntervalSec =
        GetPrivateProfileIntA(kConfigSection, "DumpIntervalSec", 10, iniPath.c_str());
    g_config.topN = GetPrivateProfileIntA(kConfigSection, "TopN", 40, iniPath.c_str());
    g_config.minCount = static_cast<uint32_t>(
        std::max<int>(0, GetPrivateProfileIntA(kConfigSection, "MinCount", 64, iniPath.c_str())));
    g_config.logMarkers = GetPrivateProfileIntA(kConfigSection, "LogMarkers", 1, iniPath.c_str()) != 0;
    g_config.probeIndexed =
        GetPrivateProfileIntA(kConfigSection, "ProbeIndexed", 1, iniPath.c_str()) != 0;
    g_config.probeNonIndexed =
        GetPrivateProfileIntA(kConfigSection, "ProbeNonIndexed", 0, iniPath.c_str()) != 0;
    g_config.textureInventory =
        GetPrivateProfileIntA(kConfigSection, "TextureInventory", 1, iniPath.c_str()) != 0;

    // TextureHashes=0x4DCA9955,0xB18E6DC7 - the assets to resolve on the hotkey.
    char hashes[2048] = {};
    GetPrivateProfileStringA(kConfigSection, "TextureHashes", "", hashes, sizeof(hashes),
                             iniPath.c_str());
    g_config.textureHashes = ParseHashList(hashes);
    GetPrivateProfileStringA(kConfigSection, "ExportModels", "", hashes, sizeof(hashes),
                             iniPath.c_str());
    g_config.exportModelHashes = ParseHashList(hashes);
    GetPrivateProfileStringA(kConfigSection, "ExportTextures", "", hashes, sizeof(hashes),
                             iniPath.c_str());
    g_config.exportTextureHashes = ParseHashList(hashes);

    char hotkey[64] = {};
    GetPrivateProfileStringA(kConfigSection, "Hotkey", "F9", hotkey, sizeof(hotkey), iniPath.c_str());
    g_config.hotkey = ParseHotkey(hotkey);
    if (g_config.hotkey == 0) g_config.hotkey = VK_F9;
    GetPrivateProfileStringA(kConfigSection, "ExportHotkey", "F10", hotkey, sizeof(hotkey),
                             iniPath.c_str());
    g_config.exportHotkey = ParseHotkey(hotkey);
    if (g_config.exportHotkey == 0) g_config.exportHotkey = VK_F10;
    GetPrivateProfileStringA(kConfigSection, "SelectPreviousHotkey", "F7", hotkey, sizeof(hotkey),
                             iniPath.c_str());
    g_config.selectPreviousHotkey = ParseHotkey(hotkey);
    if (g_config.selectPreviousHotkey == 0) g_config.selectPreviousHotkey = VK_F7;
    GetPrivateProfileStringA(kConfigSection, "SelectNextHotkey", "F8", hotkey, sizeof(hotkey),
                             iniPath.c_str());
    g_config.selectNextHotkey = ParseHotkey(hotkey);
    if (g_config.selectNextHotkey == 0) g_config.selectNextHotkey = VK_F8;
    GetPrivateProfileStringA(kConfigSection, "ToggleSelectedHotkey", "F6", hotkey, sizeof(hotkey),
                             iniPath.c_str());
    g_config.toggleSelectedHotkey = ParseHotkey(hotkey);
    if (g_config.toggleSelectedHotkey == 0) g_config.toggleSelectedHotkey = VK_F6;
    GetPrivateProfileStringA(kConfigSection, "CycleBatchHotkey", "F5", hotkey, sizeof(hotkey),
                             iniPath.c_str());
    g_config.cycleBatchHotkey = ParseHotkey(hotkey);
    if (g_config.cycleBatchHotkey == 0) g_config.cycleBatchHotkey = VK_F5;
    GetPrivateProfileStringA(kConfigSection, "SelectionModeHotkey", "F4", hotkey, sizeof(hotkey),
                             iniPath.c_str());
    g_config.selectionModeHotkey = ParseHotkey(hotkey);
    if (g_config.selectionModeHotkey == 0) g_config.selectionModeHotkey = VK_F4;

    // SkipEnabled + Skip are owned by ReloadSkip (they can change at run time).
    const uint32_t rules = ReloadSkip();

    if (!exists) {
      WritePrivateProfileStringA(kConfigSection, "Enabled", "1", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "Hotkey", "F9", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ExportHotkey", "F10", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "SelectPreviousHotkey", "F7", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "SelectNextHotkey", "F8", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ToggleSelectedHotkey", "F6", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "CycleBatchHotkey", "F5", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "SelectionModeHotkey", "F4", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ExportModels", "", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ExportTextures", "", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "DumpIntervalSec", "10", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "TopN", "40", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "MinCount", "64", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "LogMarkers", "1", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ProbeIndexed", "1", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ProbeNonIndexed", "0", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "SkipEnabled", "0", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "Skip", "", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ReplaceEnabled", "0", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ReplaceFrom", "", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ReplaceWith", "", iniPath.c_str());
    }

    _MESSAGE(
        "%s: config Enabled=%d Hotkey=0x%02X DumpIntervalSec=%d TopN=%d MinCount=%u SkipEnabled=%d "
        "rules=%u ini=%s",
        kPluginName, g_config.enabled ? 1 : 0, g_config.hotkey, g_config.dumpIntervalSec, g_config.topN,
        g_config.minCount, g_config.skipEnabled ? 1 : 0, rules, iniPath.c_str());
  } catch (const std::exception& exception) {
    _MESSAGE("%s: config failed (%s) - using defaults", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: config failed (unknown exception) - using defaults", kPluginName);
  }
}
