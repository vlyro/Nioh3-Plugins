#pragma once

#include "draw_table.h"

struct SelectedDraw {
  uint32_t rowIndex = 0;
  uint32_t kind = 1;
  uint32_t count = 0;
  uint32_t start = 0;
  uint32_t topology = 0;
  uint32_t stride = 0;
  uintptr_t ib = 0;
  uintptr_t vb[kStreamSlots] = {};
  uint64_t hits = 0;
  uint32_t modelHash = 0;
  uint32_t modelPart = 0;
  uint32_t modelPartCount = 0;
  uint32_t groupDrawCount = 0;
  uint32_t selectionPosition = 0;
  uint32_t selectionCount = 0;
};

void SelectNextDraw();
void SelectPreviousDraw();
void ToggleSelectionMode();
bool IsG1mSelectionMode();
void CycleSelectionBatchSize();
void UpdateSelectionFlash();
void ToggleSelectedDraw();
void ClearDrawSelection();
bool HasSelectedDraw();
bool IsSelectedDrawHidden();
bool IsSelectionFlashActive();
uint32_t GetSelectedBatchSize();
uint64_t GetSelectedSkipCount();
uint32_t GetSelectedModelHash();
bool GetSelectedDraw(SelectedDraw& draw);
void LogSelectedDraw();

bool SkipSelectedDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload);
