#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

struct MigotoMeshDefinition {
  std::string key;
  uint32_t model = 0;
  uint32_t part = 0;
  uint32_t count = 0;
  uint32_t stride = 0;
  uint32_t start = 0;
  uint64_t vbHash = 0;
  uint64_t ibHash = 0;
  uint32_t vbFirst = 0;
  uint32_t vbVertexCount = 0;
  std::filesystem::path fmt;
  std::filesystem::path vb;
  std::filesystem::path ib;
  bool hide = false;
};

struct MigotoTextureDefinition {
  uint32_t asset = 0;
  std::filesystem::path path;
  bool packed = false;
};

struct MigotoModDefinition {
  bool enabled = true;
  bool recognized = false;
  std::vector<MigotoMeshDefinition> meshes;
  std::vector<MigotoTextureDefinition> textures;
  std::vector<std::string> warnings;
};

bool ParseMigotoIniText(std::string_view text, const std::filesystem::path& root,
                        const std::string& sourceKey, MigotoModDefinition& result,
                        std::string& error);
