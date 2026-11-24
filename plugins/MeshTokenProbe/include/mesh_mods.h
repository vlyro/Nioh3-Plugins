#pragma once

#include "draw_table.h"
#include "mesh_asset.h"
#include "plugin.h"

void InitializeMeshMods();
void PollMeshMods(bool force);
bool MeshModsNeedBuffers();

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
void LogMeshMods();
