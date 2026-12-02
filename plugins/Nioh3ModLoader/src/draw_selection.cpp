#include "draw_selection.h"

#include <algorithm>
#include <memory>

#include "model_identity.h"

namespace {

std::atomic<int> g_selectedRow{-1};
std::atomic<uint32_t> g_selectedModel{0};
std::atomic<bool> g_selectedHidden{false};
std::atomic<bool> g_g1mMode{false};
std::atomic<uint32_t> g_selectedPosition{0};
std::atomic<uint32_t> g_candidateCount{0};
std::atomic<uint32_t> g_batchSize{1};
std::atomic<std::shared_ptr<const std::vector<uint32_t>>> g_batchRows{
    std::make_shared<const std::vector<uint32_t>>()};
std::atomic<bool> g_flashActive{false};
std::atomic<uint64_t> g_selectedSkipCount{0};
ULONGLONG g_flashDeadline = 0;
uint32_t g_flashRemainingHides = 0;

void StartFlash() {
  g_selectedSkipCount.store(0, std::memory_order_release);
  g_flashRemainingHides = 2;
  g_flashDeadline = GetTickCount64() + 600;
  g_flashActive.store(true, std::memory_order_release);
  g_selectedHidden.store(true, std::memory_order_release);
}

void CancelFlash() {
  g_flashActive.store(false, std::memory_order_release);
  g_flashDeadline = 0;
  g_flashRemainingHides = 0;
}

struct Candidate {
  uint32_t modelHash = 0;
  ModelDrawIdentity identity;
  std::vector<uint32_t> rows;
  uint64_t hits = 0;
  uint32_t representative = 0;
};

std::vector<Candidate> BuildCandidates() {
  std::vector<Candidate> candidates;
  const ULONGLONG now = GetTickCount64();
  for (uint32_t i = 0; i < kRowCount; ++i) {
    const Row& row = g_rows[i];
    if (row.state.load(std::memory_order_acquire) != kRowReady || row.kind != 1 ||
        row.lastSeen.load(std::memory_order_acquire) + 2000 < now) {
      continue;
    }
    const ModelDrawIdentity identity = FindModelDrawIdentity(row);
    Candidate* candidate = nullptr;
    if (g_g1mMode.load(std::memory_order_acquire) && identity.modelHash != 0) {
      for (Candidate& current : candidates) {
        if (current.modelHash == identity.modelHash) {
          candidate = &current;
          break;
        }
      }
    }
    if (candidate == nullptr) {
      candidates.push_back({});
      candidate = &candidates.back();
      candidate->modelHash = g_g1mMode.load(std::memory_order_acquire) ? identity.modelHash : 0;
      candidate->identity = identity;
      candidate->representative = i;
    }
    if (candidate->rows.empty() || identity.part < candidate->identity.part) {
      candidate->identity = identity;
      candidate->representative = i;
    }
    candidate->rows.push_back(i);
    candidate->hits += row.hits;
  }
  std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
    if (a.hits != b.hits) return a.hits > b.hits;
    return a.representative < b.representative;
  });
  return candidates;
}

uint32_t CountModelRows(uint32_t modelHash) {
  uint32_t count = 0;
  for (uint32_t i = 0; i < kRowCount; ++i) {
    const Row& row = g_rows[i];
    if (row.state.load(std::memory_order_acquire) == kRowReady &&
        FindModelDrawIdentity(row).modelHash == modelHash) {
      ++count;
    }
  }
  return count;
}

void PublishBatchRows(const std::vector<Candidate>& candidates, size_t position) {
  auto rows = std::make_shared<std::vector<uint32_t>>();
  const size_t batchSize = g_batchSize.load(std::memory_order_acquire);
  for (size_t i = 0; i < batchSize && position + i < candidates.size(); ++i) {
    rows->push_back(candidates[position + i].representative);
  }
  g_batchRows.store(rows, std::memory_order_release);
}

void SelectDraw(int direction) {
  const std::vector<Candidate> candidates = BuildCandidates();
  if (candidates.empty()) {
    _MESSAGE("%s: selection: no indexed draws recorded yet", kPluginName);
    return;
  }
  const int selectedRow = g_selectedRow.load(std::memory_order_acquire);
  const uint32_t selectedModel = g_selectedModel.load(std::memory_order_acquire);
  const auto current = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate& candidate) {
    if (selectedModel != 0) return candidate.modelHash == selectedModel;
    return candidate.modelHash == 0 &&
           std::find(candidate.rows.begin(), candidate.rows.end(), selectedRow) != candidate.rows.end();
  });
  size_t position = 0;
  if (current == candidates.end()) {
    position = direction < 0 ? candidates.size() - 1 : 0;
  } else {
    const ptrdiff_t currentPosition = current - candidates.begin();
    position = static_cast<size_t>((currentPosition + direction + static_cast<ptrdiff_t>(candidates.size())) %
                                   static_cast<ptrdiff_t>(candidates.size()));
  }
  const Candidate& candidate = candidates[position];
  PublishBatchRows(candidates, position);
  g_selectedRow.store(static_cast<int>(candidate.representative), std::memory_order_release);
  g_selectedModel.store(candidate.modelHash, std::memory_order_release);
  StartFlash();
  g_selectedPosition.store(static_cast<uint32_t>(position + 1), std::memory_order_release);
  g_candidateCount.store(static_cast<uint32_t>(candidates.size()), std::memory_order_release);
  SelectedDraw draw;
  GetSelectedDraw(draw);
  if (draw.modelHash != 0) {
    _MESSAGE("%s: selection %zu/%zu row=%u model=0x%08X part=%u/%u draws=%u hits=%llu", kPluginName,
             position + 1, candidates.size(), draw.rowIndex, draw.modelHash, draw.modelPart + 1,
             draw.modelPartCount, draw.groupDrawCount, static_cast<unsigned long long>(candidate.hits));
  } else {
    _MESSAGE("%s: selection %zu/%zu row=%u hits=%llu count=%u start=%u stride=%u vb=0x%llX ib=0x%llX",
             kPluginName, position + 1, candidates.size(), draw.rowIndex,
             static_cast<unsigned long long>(draw.hits), draw.count, draw.start, draw.stride,
             static_cast<unsigned long long>(draw.vb[0]), static_cast<unsigned long long>(draw.ib));
  }
}

}  // namespace

void SelectNextDraw() {
  SelectDraw(1);
}

void SelectPreviousDraw() {
  SelectDraw(-1);
}

void ToggleSelectionMode() {
  g_g1mMode.store(!g_g1mMode.load(std::memory_order_acquire), std::memory_order_release);
  SelectDraw(0);
}

bool IsG1mSelectionMode() {
  return g_g1mMode.load(std::memory_order_acquire);
}

void CycleSelectionBatchSize() {
  const uint32_t current = g_batchSize.load(std::memory_order_acquire);
  g_batchSize.store(current == 1 ? 10 : current == 10 ? 25 : 1, std::memory_order_release);
  SelectDraw(0);
}

void UpdateSelectionFlash() {
  if (!g_flashActive.load(std::memory_order_acquire)) return;
  const ULONGLONG now = GetTickCount64();
  if (now < g_flashDeadline) return;
  const bool hidden = !g_selectedHidden.load(std::memory_order_acquire);
  g_selectedHidden.store(hidden, std::memory_order_release);
  if (!hidden) {
    if (g_flashRemainingHides > 0) --g_flashRemainingHides;
    if (g_flashRemainingHides == 0) {
      CancelFlash();
      return;
    }
  }
  g_flashDeadline = now + (hidden ? 600 : 350);
}

void ToggleSelectedDraw() {
  if (!HasSelectedDraw()) {
    SelectNextDraw();
    return;
  }
  CancelFlash();
  const bool hidden = !g_selectedHidden.load(std::memory_order_acquire);
  g_selectedHidden.store(hidden, std::memory_order_release);
  _MESSAGE("%s: selected model/draw is now %s", kPluginName, hidden ? "HIDDEN" : "VISIBLE");
  LogSelectedDraw();
}

void ClearDrawSelection() {
  CancelFlash();
  g_batchRows.store(std::make_shared<const std::vector<uint32_t>>(), std::memory_order_release);
  g_selectedHidden.store(false, std::memory_order_release);
  g_selectedModel.store(0, std::memory_order_release);
  g_selectedRow.store(-1, std::memory_order_release);
  g_selectedPosition.store(0, std::memory_order_release);
  g_candidateCount.store(0, std::memory_order_release);
}

bool HasSelectedDraw() {
  return g_selectedRow.load(std::memory_order_acquire) >= 0;
}

bool IsSelectedDrawHidden() {
  return g_selectedHidden.load(std::memory_order_acquire);
}

bool IsSelectionFlashActive() {
  return g_flashActive.load(std::memory_order_acquire);
}

uint32_t GetSelectedBatchSize() {
  const auto rows = g_batchRows.load(std::memory_order_acquire);
  return static_cast<uint32_t>(rows->size());
}

uint64_t GetSelectedSkipCount() {
  return g_selectedSkipCount.load(std::memory_order_acquire);
}

uint32_t GetSelectedModelHash() {
  return g_selectedModel.load(std::memory_order_acquire);
}

bool GetSelectedDraw(SelectedDraw& draw) {
  const int selected = g_selectedRow.load(std::memory_order_acquire);
  if (selected < 0 || static_cast<uint32_t>(selected) >= kRowCount) return false;
  const Row& row = g_rows[selected];
  if (row.state.load(std::memory_order_acquire) != kRowReady) return false;
  draw = SelectedDraw{};
  draw.rowIndex = static_cast<uint32_t>(selected);
  draw.kind = row.kind;
  draw.count = row.count;
  draw.start = row.start;
  draw.topology = row.topology;
  draw.stride = row.stride;
  draw.ib = row.ib;
  draw.hits = row.hits;
  for (int i = 0; i < kStreamSlots; ++i) draw.vb[i] = row.vb[i];
  const ModelDrawIdentity identity = FindModelDrawIdentity(row);
  draw.modelHash = identity.modelHash;
  draw.modelPart = identity.part;
  draw.modelPartCount = identity.partCount;
  draw.groupDrawCount = draw.modelHash != 0 ? CountModelRows(draw.modelHash) : 1;
  draw.selectionPosition = g_selectedPosition.load(std::memory_order_acquire);
  draw.selectionCount = g_candidateCount.load(std::memory_order_acquire);
  return true;
}

void LogSelectedDraw() {
  SelectedDraw draw;
  if (!GetSelectedDraw(draw)) {
    _MESSAGE("%s: selection is no longer valid", kPluginName);
    return;
  }
  if (draw.modelHash != 0) {
    _MESSAGE("%s: selected model=0x%08X part=%u/%u draws=%u row=%u count=%u start=%u stride=%u",
             kPluginName, draw.modelHash, draw.modelPart + 1, draw.modelPartCount,
             draw.groupDrawCount, draw.rowIndex, draw.count, draw.start, draw.stride);
  } else {
    _MESSAGE("%s: selected row=%u hits=%llu count=%u start=%u stride=%u topology=%u vb=0x%llX ib=0x%llX",
             kPluginName, draw.rowIndex, static_cast<unsigned long long>(draw.hits), draw.count,
             draw.start, draw.stride, draw.topology, static_cast<unsigned long long>(draw.vb[0]),
             static_cast<unsigned long long>(draw.ib));
  }
}

bool SkipSelectedDraw(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload) {
  if (payload == nullptr || !sample.ok || !g_selectedHidden.load(std::memory_order_acquire)) return false;
  const auto rows = g_batchRows.load(std::memory_order_acquire);
  const bool g1mMode = g_g1mMode.load(std::memory_order_acquire);
  const ModelDrawIdentity sampleIdentity = g1mMode ? FindModelDrawIdentity(sample, count, start)
                                                   : ModelDrawIdentity{};
  for (const uint32_t index : *rows) {
    if (index >= kRowCount) continue;
    const Row& row = g_rows[index];
    if (row.state.load(std::memory_order_acquire) != kRowReady || row.kind != 1) continue;
    if (g1mMode) {
      const ModelDrawIdentity rowIdentity = FindModelDrawIdentity(row);
      if (rowIdentity.modelHash != 0 && rowIdentity.modelHash == sampleIdentity.modelHash) {
        payload[4] = 0;
        g_selectedSkipCount.fetch_add(1, std::memory_order_relaxed);
        return true;
      }
    } else if (count == row.count && start == row.start && sample.stride == row.stride &&
               sample.ib == row.ib && sample.vb0 == row.vb[0]) {
      payload[4] = 0;
      g_selectedSkipCount.fetch_add(1, std::memory_order_relaxed);
      return true;
    }
  }
  return false;
}
