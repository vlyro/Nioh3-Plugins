#pragma once

#include "draw_table.h"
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
void MarkMeshModTextureApplied(uint32_t assetHash);
void LogMeshMods();
