#include "model_texture_map.h"

#include <algorithm>
#include <fstream>
#include <map>

#include <nlohmann/json.hpp>

namespace {

constexpr const char* kDefaultMapPath = "D:/RDBExplorer_v1.0.4/RDBExplorer/Databases/model_texture_map.json";

bool LoadMap(std::map<uint32_t, std::vector<uint32_t>>& textures) {
  char path[MAX_PATH] = {};
  GetPrivateProfileStringA(kConfigSection, "ModelTextureMap", kDefaultMapPath, path, sizeof(path),
                           g_iniPath);
  std::ifstream stream(path, std::ios::binary);
  if (!stream) {
    _MESSAGE("%s: model-texture map is unavailable: %s", kPluginName, path);
    return false;
  }
  try {
    const nlohmann::json root = nlohmann::json::parse(stream);
    const auto& mappings = root.at("mappings");
    for (const auto& mapping : mappings) {
      const uint32_t model = mapping.at("g1m_hash").get<std::string>().empty()
                                 ? 0
                                 : std::stoul(mapping.at("g1m_hash").get<std::string>(), nullptr, 0);
      if (model == 0) continue;
      std::vector<uint32_t> hashes;
      for (const auto& texture : mapping.at("g1t_hashes").items()) {
        hashes.push_back(std::stoul(texture.value().get<std::string>(), nullptr, 0));
      }
      std::sort(hashes.begin(), hashes.end());
      hashes.erase(std::unique(hashes.begin(), hashes.end()), hashes.end());
      textures[model] = std::move(hashes);
    }
  } catch (const std::exception& exception) {
    _MESSAGE("%s: model-texture map parse failed: %s", kPluginName, exception.what());
    return false;
  }
  _MESSAGE("%s: model-texture map loaded: %zu models (%s)", kPluginName, textures.size(), path);
  return true;
}

}  // namespace

std::vector<uint32_t> GetAssociatedTextureHashes(uint32_t modelHash) {
  static std::map<uint32_t, std::vector<uint32_t>> textures;
  static bool loaded = false;
  if (!loaded) {
    loaded = true;
    LoadMap(textures);
  }
  const auto found = textures.find(modelHash);
  return found == textures.end() ? std::vector<uint32_t>{} : found->second;
}
