#pragma once

#include "mesh_asset.h"
#include "plugin.h"
#include "runtime_texture.h"

void RequestAssetExport();
void RequestAssetExportForModel(uint32_t modelHash);
bool AssetExportPending();
void PollAssetExport();
bool AssetExportIncludesModel(uint32_t hash);
bool AssetExportIncludesTexture(uint32_t hash);
std::filesystem::path AssetExportDirectory();

void ExportModelForMod(uint32_t hash, const std::vector<MeshAssetPart>& parts);
void ExportTextureForMod(const RuntimeTextureAsset& asset);
void ExportSelectedModel();
void ExportSelectedDraw();
void FinishAssetExport();
