#pragma once

#include <cstdint>

void InitializeSelectionOverlay();
void UpdateSelectionOverlay();
void CopySelectedMatchToClipboard();

// Result of the most recent texture readback, shown under the selection overlay. missingTiles is
// mip 0's all-zero 64KB tile count: the engine only maps the tiles it needs, and an unmapped tile
// reads back as zeros, so a non-zero value means the exported DDS is incomplete because of the
// current view rather than because of the exporter. totalTiles is the mip 0 tile grid size.
void SetTextureCoverageReport(uint64_t resource, uint32_t missingTiles, uint32_t totalTiles);
