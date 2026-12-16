#pragma once

#include <cstdint>

void InitializeSelectionOverlay();
void ShowModToggleStatus();
void UpdateSelectionOverlay();
void CopySelectedKeyToClipboard();

// Clears the previous export's result before a new texture export starts.
void ResetTextureCoverageReport();

// Final coverage result for an export. zeroTiles only describes all-zero 64KB tiles; it does not
// prove that source pixels were missing. failed is reserved for actual readback or file-write
// failures. totalTiles is the mip 0 tile grid size.
void SetTextureCoverageReport(uint64_t resource, uint32_t zeroTiles, uint32_t totalTiles,
                              bool failed);
