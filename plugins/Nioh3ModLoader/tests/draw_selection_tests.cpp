#include <cstdlib>
#include <iostream>

#include "draw_selection.h"

Row g_rows[kRowCount];
uint64_t g_nowTicks = 0;

void _MESSAGE(const char*, ...) {}

namespace {

void CheckSelection(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAILED: " << message << '\n';
    std::exit(1);
  }
}

}  // namespace

void RunDrawSelectionTests() {
  ClearDrawSelection();

  g_rows[0].state.store(kRowReady, std::memory_order_release);
  g_rows[0].kind = 1;
  g_rows[0].count = 999;
  g_rows[0].lastSeen.store(0, std::memory_order_release);
  SelectNextDraw();
  CheckSelection(!HasSelectedDraw(), "stale rows are not candidates");
  g_rows[0].state.store(kRowEmpty, std::memory_order_release);

  Row& row = g_rows[7];
  row.state.store(kRowReady, std::memory_order_release);
  row.kind = 1;
  row.count = 456;
  row.start = 12;
  row.stride = 56;
  row.ib = 0x1000;
  row.vb[0] = 0x2000;
  row.hits = 100;
  row.lastSeen.store(GetTickCount64(), std::memory_order_release);

  SelectNextDraw();
  CheckSelection(HasSelectedDraw(), "next selects a candidate");
  SelectedDraw selected;
  CheckSelection(GetSelectedDraw(selected) && selected.rowIndex == 7 && selected.count == 456 &&
                     selected.start == 12 && selected.stride == 56 && selected.ib == 0x1000 &&
                     selected.vb[0] == 0x2000,
                 "selected draw metadata");

  SelectPreviousDraw();
  CheckSelection(GetSelectedDraw(selected) && selected.rowIndex == 7,
                 "previous wraps to the only candidate");

  Row& second = g_rows[8];
  second.state.store(kRowReady, std::memory_order_release);
  second.kind = 1;
  second.count = 100;
  second.start = 0;
  second.stride = 56;
  second.ib = 0x3000;
  second.vb[0] = 0x4000;
  second.lastSeen.store(GetTickCount64(), std::memory_order_release);
  Sleep(1600);  // let the candidate snapshot expire so F8 rebuilds it
  SelectNextDraw();
  CheckSelection(GetSelectedDraw(selected) && selected.rowIndex == 8,
                 "F8 advances to the next candidate");
  CycleSelectionBatchSize();
  CheckSelection(GetSelectedBatchSize() == 2, "F5 batch covers both recent candidates");
  SelectedDraw batchDraws[4] = {};
  const uint32_t batchCount = GetSelectedBatchDraws(batchDraws, 4);
  CheckSelection(batchCount == 2, "the export enumerates the whole batch");
  CheckSelection(batchDraws[0].rowIndex == 7 && batchDraws[1].rowIndex == 8,
                 "batch draws come out in candidate order");
  CheckSelection(batchDraws[0].count == 456 && batchDraws[1].count == 100,
                 "each batch draw carries its own geometry");
  CheckSelection(batchDraws[0].ib == 0x1000 && batchDraws[1].ib == 0x3000,
                 "each batch draw carries its own index buffer");
  CheckSelection(batchDraws[0].selectionCount == 2 && batchDraws[1].selectionCount == 2,
                 "batch draws report the batch they belong to");
  CheckSelection(GetSelectedBatchDraws(batchDraws, 1) == 1, "capacity limits how many are written");
  CheckSelection(IsSelectionFlashActive(), "selection starts the locate flash");
  ToggleSelectedDraw();
  CheckSelection(IsSelectedDrawHidden(), "F6 stops the flash and hides the batch");
  uint32_t payload[8] = {};
  payload[4] = 100;
  DrawSample sample;
  sample.ok = true;
  sample.stride = 56;
  sample.ib = 0x3000;
  sample.vb0 = 0x4000;
  CheckSelection(SkipSelectedDraw(sample, 100, 0, payload) && payload[4] == 0,
                 "hidden batch zeroes the draw count");
  ToggleSelectedDraw();
  CheckSelection(!IsSelectedDrawHidden(), "F6 restores the batch");
  second.state.store(kRowEmpty, std::memory_order_release);

  ClearDrawSelection();
  CheckSelection(!HasSelectedDraw(), "selection clears");
  row.state.store(kRowEmpty, std::memory_order_release);
}
