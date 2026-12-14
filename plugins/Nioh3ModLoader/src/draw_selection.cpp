#include "draw_selection.h"

#include <algorithm>
#include <iterator>
#include <atomic>
#include <mutex>
#include <vector>

#include "config.h"
#include "plugin.h"

namespace {

constexpr uint64_t kRecentWindowMs = 2000;
constexpr uint32_t kMaxCandidates = 512;
constexpr uint32_t kBatchSizes[] = {1, 10, 25};
constexpr uint64_t kFlashHideMs = 600;
constexpr uint64_t kFlashShowMs = 350;
constexpr int kFlashCycles = 2;

std::mutex g_mutex;
std::atomic<uint32_t> g_selectedRow{UINT32_MAX};
std::atomic<uint32_t> g_selectedPosition{0};
std::atomic<uint32_t> g_selectedCount{0};
std::atomic<uint32_t> g_configuredBatch{1};
std::atomic<bool> g_hidden{false};
std::atomic<bool> g_flashActive{false};
std::atomic<bool> g_flashHidden{false};
std::atomic<uint64_t> g_flashStart{0};
std::vector<uint32_t> g_candidates;
uint64_t g_candidatesAt = 0;

void StartFlashLocked() {
  g_flashStart.store(GetTickCount64(), std::memory_order_release);
  g_flashHidden.store(true, std::memory_order_release);
  g_flashActive.store(true, std::memory_order_release);
}

std::vector<uint32_t> BuildCandidates() {
  const uint64_t now = GetTickCount64();
  std::vector<uint32_t> rows;
  for (uint32_t i = 0; i < kRowCount; ++i) {
    const Row& row = g_rows[i];
    if (row.state.load(std::memory_order_acquire) != kRowReady) continue;
    if (row.kind != 1 || row.vb[0] == 0 || row.ib == 0 || row.count < g_config.minCount) continue;
    if (row.lastSeen.load(std::memory_order_acquire) + kRecentWindowMs < now) continue;
    rows.push_back(i);
  }
  std::sort(rows.begin(), rows.end(), [](uint32_t a, uint32_t b) {
    // Hit count is stable while a mesh keeps drawing, so the list does not reshuffle on
    // every key press (lastSeen changes every frame and made F7/F8 jump around).
    const uint64_t hitsA = g_rows[a].hits;
    const uint64_t hitsB = g_rows[b].hits;
    if (hitsA != hitsB) return hitsA > hitsB;
    return a < b;
  });
  if (rows.size() > kMaxCandidates) rows.resize(kMaxCandidates);
  return rows;
}

void PublishSelectionLocked(uint32_t start) {
  if (g_candidates.empty()) {
    g_selectedRow.store(UINT32_MAX, std::memory_order_release);
    g_selectedPosition.store(0, std::memory_order_release);
    g_selectedCount.store(0, std::memory_order_release);
    return;
  }
  const uint32_t batch = std::min<uint32_t>(g_configuredBatch.load(std::memory_order_acquire),
                                            static_cast<uint32_t>(g_candidates.size()));
  start = std::min(start, static_cast<uint32_t>(g_candidates.size()) - batch);
  g_selectedRow.store(g_candidates[start], std::memory_order_release);
  g_selectedPosition.store(start, std::memory_order_release);
  g_selectedCount.store(batch, std::memory_order_release);
}

void SelectBy(int direction) {
  std::lock_guard lock(g_mutex);
  const uint64_t now = GetTickCount64();
  bool rebuild = g_candidates.empty() || now - g_candidatesAt > 1500;
  if (!rebuild && g_selectedRow.load(std::memory_order_acquire) != UINT32_MAX &&
      std::find(g_candidates.begin(), g_candidates.end(),
                g_selectedRow.load(std::memory_order_acquire)) == g_candidates.end()) {
    rebuild = true;
  }
  if (rebuild) {
    g_candidates = BuildCandidates();
    g_candidatesAt = now;
  }
  if (g_candidates.empty()) return;
  const int64_t candidateCount = static_cast<int64_t>(g_candidates.size());
  const int64_t batch = std::min<int64_t>(
      g_configuredBatch.load(std::memory_order_acquire), candidateCount);
  int64_t start = 0;
  if (g_selectedRow.load(std::memory_order_acquire) != UINT32_MAX) {
    const auto found = std::find(g_candidates.begin(), g_candidates.end(),
                                 g_selectedRow.load(std::memory_order_acquire));
    if (found != g_candidates.end()) {
      start = static_cast<int64_t>(found - g_candidates.begin()) + direction;
    } else {
      start = direction >= 0 ? 0 : candidateCount - batch;
    }
  } else {
    start = direction >= 0 ? 0 : candidateCount - batch;
  }
  if (start < 0) start = candidateCount - batch;
  if (start >= candidateCount) start = 0;
  PublishSelectionLocked(static_cast<uint32_t>(start));
  g_hidden.store(false, std::memory_order_release);
  StartFlashLocked();
  const uint32_t position = g_selectedPosition.load(std::memory_order_acquire);
  const uint32_t count = g_selectedCount.load(std::memory_order_acquire);
  const uint32_t rowIndex = g_selectedRow.load(std::memory_order_acquire);
  const Row& row = g_rows[rowIndex];
  _MESSAGE("%s: selection %u/%zu batch=%u row=%u count=%u start=%u stride=%u", kPluginName,
           position + 1, g_candidates.size(), count, rowIndex, row.count, row.start, row.stride);
}

}  // namespace

void SelectNextDraw() { SelectBy(1); }

void SelectPreviousDraw() { SelectBy(-1); }

void CycleSelectionBatchSize() {
  std::lock_guard lock(g_mutex);
  uint32_t current = g_configuredBatch.load(std::memory_order_acquire);
  size_t index = 0;
  for (size_t i = 0; i < std::size(kBatchSizes); ++i) {
    if (kBatchSizes[i] == current) {
      index = (i + 1) % std::size(kBatchSizes);
      break;
    }
  }
  current = kBatchSizes[index];
  g_configuredBatch.store(current, std::memory_order_release);
  if (!g_candidates.empty()) {
    uint32_t start = g_selectedPosition.load(std::memory_order_acquire);
    if (g_selectedRow.load(std::memory_order_acquire) != UINT32_MAX) {
      const auto found = std::find(g_candidates.begin(), g_candidates.end(),
                                   g_selectedRow.load(std::memory_order_acquire));
      if (found != g_candidates.end()) {
        start = static_cast<uint32_t>(found - g_candidates.begin());
      }
    }
    PublishSelectionLocked(start);
  }
  _MESSAGE("%s: selection batch = %u (row=%u start=%u count=%u)", kPluginName, current,
           g_selectedRow.load(std::memory_order_acquire), g_selectedPosition.load(),
           g_selectedCount.load());
}

void ToggleSelectedDraw() {
  std::lock_guard lock(g_mutex);
  if (g_selectedRow.load(std::memory_order_acquire) == UINT32_MAX) return;
  g_flashActive.store(false, std::memory_order_release);
  g_flashHidden.store(false, std::memory_order_release);
  const bool hidden = !g_hidden.load(std::memory_order_acquire);
  g_hidden.store(hidden, std::memory_order_release);
  _MESSAGE("%s: selected batch is now %s (row=%u start=%u batch=%u)", kPluginName,
           hidden ? "hidden" : "visible", g_selectedRow.load(), g_selectedPosition.load(),
           g_selectedCount.load());
}

void ClearDrawSelection() {
  std::lock_guard lock(g_mutex);
  g_candidates.clear();
  g_candidatesAt = 0;
  g_selectedRow.store(UINT32_MAX, std::memory_order_release);
  g_selectedPosition.store(0, std::memory_order_release);
  g_selectedCount.store(0, std::memory_order_release);
  g_hidden.store(false, std::memory_order_release);
  g_flashActive.store(false, std::memory_order_release);
  g_flashHidden.store(false, std::memory_order_release);
}

void UpdateSelectionFlash() {
  if (!g_flashActive.load(std::memory_order_acquire)) return;
  const uint64_t now = GetTickCount64();
  const uint64_t elapsed = now - g_flashStart.load(std::memory_order_acquire);
  const uint64_t period = kFlashHideMs + kFlashShowMs;
  if (elapsed >= period * kFlashCycles) {
    g_flashActive.store(false, std::memory_order_release);
    g_flashHidden.store(false, std::memory_order_release);
    return;
  }
  g_flashHidden.store((elapsed % period) < kFlashHideMs, std::memory_order_release);
}

bool HasSelectedDraw() { return g_selectedRow.load(std::memory_order_acquire) != UINT32_MAX; }

bool IsSelectedDrawHidden() {
  return HasSelectedDraw() && (g_hidden.load(std::memory_order_acquire) ||
                               (g_flashActive.load(std::memory_order_acquire) &&
                                g_flashHidden.load(std::memory_order_acquire)));
}

bool IsSelectionFlashActive() { return g_flashActive.load(std::memory_order_acquire); }

uint32_t GetSelectedBatchSize() { return g_selectedCount.load(std::memory_order_acquire); }

bool GetSelectedDraw(SelectedDraw& draw) {
  const uint32_t rowIndex = g_selectedRow.load(std::memory_order_acquire);
  if (rowIndex == UINT32_MAX || rowIndex >= kRowCount) return false;
  const Row& row = g_rows[rowIndex];
  if (row.state.load(std::memory_order_acquire) != kRowReady) return false;
  draw = SelectedDraw{};
  draw.rowIndex = rowIndex;
  draw.kind = row.kind;
  draw.count = row.count;
  draw.start = row.start;
  draw.stride = row.stride;
  draw.ib = row.ib;
  for (int i = 0; i < kStreamSlots; ++i) draw.vb[i] = row.vb[i];
  draw.hits = row.hits;
  draw.selectionPosition = g_selectedPosition.load(std::memory_order_acquire);
  draw.selectionCount = g_selectedCount.load(std::memory_order_acquire);
  return true;
}

uint32_t GetSelectedBatchDraws(SelectedDraw* out, uint32_t capacity) {
  if (out == nullptr || capacity == 0) return 0;
  std::lock_guard lock(g_mutex);
  const uint32_t position = g_selectedPosition.load(std::memory_order_acquire);
  const uint32_t batch = g_selectedCount.load(std::memory_order_acquire);
  uint32_t written = 0;
  for (uint32_t i = 0; i < batch && written < capacity && position + i < g_candidates.size(); ++i) {
    const uint32_t rowIndex = g_candidates[position + i];
    if (rowIndex >= kRowCount) continue;
    const Row& row = g_rows[rowIndex];
    if (row.state.load(std::memory_order_acquire) != kRowReady) continue;
    SelectedDraw& draw = out[written++];
    draw = SelectedDraw{};
    draw.rowIndex = rowIndex;
    draw.kind = row.kind;
    draw.count = row.count;
    draw.start = row.start;
    draw.stride = row.stride;
    draw.ib = row.ib;
    for (int slot = 0; slot < kStreamSlots; ++slot) draw.vb[slot] = row.vb[slot];
    draw.hits = row.hits;
    draw.selectionPosition = position;
    draw.selectionCount = batch;
  }
  return written;
}

bool SkipSelectedDraw(const DrawSample& sample, uint32_t count, uint32_t start,
                      uint32_t* payload) {
  if (payload == nullptr || !IsSelectedDrawHidden() || !sample.ok) return false;
  std::lock_guard lock(g_mutex);
  const uint32_t position = g_selectedPosition.load(std::memory_order_acquire);
  const uint32_t batch = g_selectedCount.load(std::memory_order_acquire);
  for (uint32_t i = 0; i < batch && position + i < g_candidates.size(); ++i) {
    const Row& row = g_rows[g_candidates[position + i]];
    if (row.state.load(std::memory_order_acquire) != kRowReady) continue;
    if (row.kind != 1 || row.count != count || row.start != start) continue;
    if (row.vb[0] != sample.vb0 || row.ib != sample.ib) continue;
    payload[4] = 0;
    return true;
  }
  return false;
}
