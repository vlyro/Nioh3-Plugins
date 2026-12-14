#pragma once

#include "draw_table.h"

struct SelectedDraw {
  uint32_t rowIndex = 0;
  uint32_t kind = 1;
  uint32_t count = 0;
  uint32_t start = 0;
  uint32_t stride = 0;
  uintptr_t ib = 0;
  uintptr_t vb[kStreamSlots] = {};
  uint64_t hits = 0;
  uint32_t selectionPosition = 0;
  uint32_t selectionCount = 0;
};

void SelectNextDraw();
void SelectPreviousDraw();
void CycleSelectionBatchSize();
void ToggleSelectedDraw();
void UpdateSelectionFlash();
void ClearDrawSelection();
bool HasSelectedDraw();
bool IsSelectedDrawHidden();
bool IsSelectionFlashActive();
uint32_t GetSelectedBatchSize();
bool GetSelectedDraw(SelectedDraw& draw);
// Fills `out` with the draws of the selected batch, in draw order, and returns how many were written.
// This is exactly the set F5 sizes and F6 hides, so an export covers what the modder is looking at.
uint32_t GetSelectedBatchDraws(SelectedDraw* out, uint32_t capacity);

// Called on the replay thread from the draw token: zeroes the index count of every draw
// in the selected batch while it is hidden.
bool SkipSelectedDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload);
