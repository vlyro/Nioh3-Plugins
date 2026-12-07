#include "config.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>

Config g_config;
char g_iniPath[MAX_PATH] = {};

namespace {

constexpr const char* kSection = NIOH3_CONFIG_SECTION;

std::string Trim(std::string text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.erase(0, 1);
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
  return text;
}

}  // namespace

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

void LoadConfig(const char* pluginsDirectory) {
  const std::string directory = pluginsDirectory != nullptr && pluginsDirectory[0] != '\0'
                                    ? std::string(pluginsDirectory)
                                    : std::string(".");
  const std::string ini = directory + "\\" + kPluginName + ".ini";
  std::strncpy(g_iniPath, ini.c_str(), sizeof(g_iniPath) - 1);

  g_config.enabled = GetPrivateProfileIntA(kSection, "Enabled", 1, g_iniPath) != 0;
  char value[64] = {};
  GetPrivateProfileStringA(kSection, "Hotkey", "F9", value, sizeof(value), g_iniPath);
  const int hotkey = ParseHotkey(Trim(value));
  if (hotkey != 0) g_config.hotkey = hotkey;
  GetPrivateProfileStringA(kSection, "ExportHotkey", "F12", value, sizeof(value), g_iniPath);
  const int exportHotkey = ParseHotkey(Trim(value));
  if (exportHotkey != 0) g_config.exportHotkey = exportHotkey;
  GetPrivateProfileStringA(kSection, "SelectPreviousHotkey", "F7", value, sizeof(value),
                           g_iniPath);
  const int previous = ParseHotkey(Trim(value));
  if (previous != 0) g_config.selectPreviousHotkey = previous;
  GetPrivateProfileStringA(kSection, "SelectNextHotkey", "F8", value, sizeof(value), g_iniPath);
  const int next = ParseHotkey(Trim(value));
  if (next != 0) g_config.selectNextHotkey = next;
  GetPrivateProfileStringA(kSection, "CycleBatchHotkey", "F5", value, sizeof(value), g_iniPath);
  const int cycleBatch = ParseHotkey(Trim(value));
  if (cycleBatch != 0) g_config.cycleBatchHotkey = cycleBatch;
  GetPrivateProfileStringA(kSection, "ToggleSelectedHotkey", "F6", value, sizeof(value), g_iniPath);
  const int toggleSelected = ParseHotkey(Trim(value));
  if (toggleSelected != 0) g_config.toggleSelectedHotkey = toggleSelected;
  GetPrivateProfileStringA(kSection, "CopyMatchHotkey", "F10", value, sizeof(value), g_iniPath);
  const int copyMatch = ParseHotkey(Trim(value));
  if (copyMatch != 0) g_config.copyMatchHotkey = copyMatch;
  g_config.probeIndexed = GetPrivateProfileIntA(kSection, "ProbeIndexed", 1, g_iniPath) != 0;
  g_config.probeNonIndexed =
      GetPrivateProfileIntA(kSection, "ProbeNonIndexed", 0, g_iniPath) != 0;
  g_config.minCount = static_cast<uint32_t>(
      std::max<int>(0, GetPrivateProfileIntA(kSection, "MinCount", 64, g_iniPath)));

  g_config.applyGeometry = GetPrivateProfileIntA(kSection, "ApplyGeometry", 1, g_iniPath) != 0;
  g_config.applyTextures = GetPrivateProfileIntA(kSection, "ApplyTextures", 1, g_iniPath) != 0;
  g_config.textureDescriptorFix =
      GetPrivateProfileIntA(kSection, "TextureDescriptorFix", 0, g_iniPath) != 0;
  g_config.textureTileWrite =
      GetPrivateProfileIntA(kSection, "TextureTileWrite", 0, g_iniPath) != 0;
  g_config.textureVerifyLog =
      GetPrivateProfileIntA(kSection, "TextureVerifyLog", 0, g_iniPath) != 0;
  g_config.srvStackLog = GetPrivateProfileIntA(kSection, "SrvStackLog", 0, g_iniPath) != 0;
  g_config.materialPatch = GetPrivateProfileIntA(kSection, "MaterialPatch", 0, g_iniPath) != 0;
  g_config.textureSrvSubstitute =
      GetPrivateProfileIntA(kSection, "TextureSrvSubstitute", 1, g_iniPath) != 0;
  g_config.textureFormatAdapt =
      GetPrivateProfileIntA(kSection, "TextureFormatAdapt", 1, g_iniPath) != 0;
  g_config.textureBlockEngineUploads =
      GetPrivateProfileIntA(kSection, "TextureBlockEngineUploads", 0, g_iniPath) != 0;
  g_config.materialViewPatch =
      GetPrivateProfileIntA(kSection, "MaterialViewPatch", 0, g_iniPath) != 0;
  g_config.materialProbe = GetPrivateProfileIntA(kSection, "MaterialProbe", 0, g_iniPath) != 0;

  // Print the switches that change behaviour: an unparsed ini (for example one saved with a BOM)
  // silently falls back to the defaults, which is impossible to see otherwise.
  _MESSAGE("%s: config flags geometry=%d textures=%d tileWrite=%d descriptorFix=%d srvStack=%d materialViewPatch=%d materialProbe=%d materialPatch=%d",
           kPluginName, g_config.applyGeometry ? 1 : 0, g_config.applyTextures ? 1 : 0,
           g_config.textureTileWrite ? 1 : 0, g_config.textureDescriptorFix ? 1 : 0,
           g_config.srvStackLog ? 1 : 0, g_config.materialViewPatch ? 1 : 0,
           g_config.materialProbe ? 1 : 0, g_config.materialPatch ? 1 : 0);
  _MESSAGE("%s: config flags srvSubstitute=%d blockEngineUploads=%d viewPatch=%d formatAdapt=%d",
           kPluginName, g_config.textureSrvSubstitute ? 1 : 0,
           g_config.textureBlockEngineUploads ? 1 : 0, g_config.materialViewPatch ? 1 : 0,
           g_config.textureFormatAdapt ? 1 : 0);
  _MESSAGE("%s: config %s | F9=%d F12=%d F7=%d F8=%d F5=%d F6=%d F10=%d", kPluginName, g_iniPath,
           g_config.hotkey, g_config.exportHotkey, g_config.selectPreviousHotkey,
           g_config.selectNextHotkey, g_config.cycleBatchHotkey, g_config.toggleSelectedHotkey,
           g_config.copyMatchHotkey);
}
