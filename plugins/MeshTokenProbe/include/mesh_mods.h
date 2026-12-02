#pragma once

#include <filesystem>

#include "draw_table.h"
#include "mesh_asset.h"
#include "plugin.h"

inline std::filesystem::path ModPackageRoot(const std::filesystem::path& assetPath) {
  const std::filesystem::path directory = assetPath.parent_path();
  const std::filesystem::path name = directory.filename();
  return name == "g1m" || name == "g1t" ? directory.parent_path() : directory;
}

void InitializeMeshMods();
void PollMeshMods(bool force);
bool MeshModsNeedBuffers();

struct MeshModBufferRegistration {
  std::string key;
  std::filesystem::path packageRoot;
  std::filesystem::path fmtPath;
  std::filesystem::path vbPath;
  std::filesystem::path ibPath;
  uint32_t assetHash = 0;
  uint32_t assetPart = 0;
  uint32_t fromCount = 0;
  uint32_t fromStride = 0;
  uint32_t fromStart = 0;
  uint64_t fromVbHash = 0;
  uint64_t fromIbHash = 0;
  uint32_t fromVbFirst = 0;
  uint32_t fromVbVertexCount = 0;
  bool enabled = true;
  bool hide = false;
};

void RegisterMeshModBuffers(const MeshModBufferRegistration& registration);
void RegisterMeshModTexture(const std::filesystem::path& path, uint32_t hash, bool enabled,
                            const std::filesystem::path& packageRoot, bool packed = false);

bool ApplyMeshModReplacement(const DrawSample& sample, uint32_t count, uint32_t start,
                             uint32_t* payload);
bool ApplyMeshModVertexBinding(uint32_t* payload);
bool ApplyMeshModIndexBinding(uint32_t* payload);

std::filesystem::path FindMeshModTexture(uint32_t assetHash);
void AppendMeshModTextureHashes(std::vector<uint32_t>& hashes);
void AppendMeshModModelHashes(std::vector<uint32_t>& hashes);
void AppendPendingMeshModModelHashes(std::vector<uint32_t>& hashes);
bool MeshModAssetNeedsMapping(uint32_t assetHash);
void ApplyMeshModAssetMapping(uint32_t assetHash, const MeshAssetPart* parts, uint32_t partCount);
bool MeshModTextureNeedsApply(uint32_t assetHash, uintptr_t texture, uint64_t signature);
void MarkMeshModTextureApplied(uint32_t assetHash, uintptr_t texture, uint64_t signature);
void MarkMeshModTextureRejected(uint32_t assetHash);
void LogMeshMods();
