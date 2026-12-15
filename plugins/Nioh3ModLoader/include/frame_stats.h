#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

enum class BenchMode { Normal, A, B, C };
inline std::atomic<BenchMode> g_benchMode{BenchMode::Normal};
constexpr bool BenchTextures(BenchMode mode) {
  return mode == BenchMode::Normal || mode == BenchMode::A;
}
constexpr BenchMode NextBenchMode(BenchMode mode) {
  switch (mode) {
    case BenchMode::Normal: return BenchMode::A;
    case BenchMode::A: return BenchMode::B;
    case BenchMode::B: return BenchMode::C;
    default: return BenchMode::Normal;
  }
}

struct PresentWindow {
  std::array<int64_t, 4096> intervals{};
  size_t count = 0;
  int64_t previous = 0;
  int64_t total = 0;

  void Record(int64_t now) {
    if (previous && now > previous && count < intervals.size()) {
      intervals[count++] = now - previous;
      total += now - previous;
    }
    previous = now;
  }

  double Fps(int64_t frequency) const {
    return total ? static_cast<double>(frequency) * count / total : 0;
  }

  double P99Ms(int64_t frequency) {
    if (!count) return 0;
    const size_t index = (99 * count - 1) / 100;
    std::nth_element(intervals.begin(), intervals.begin() + index, intervals.begin() + count);
    return 1000.0 * intervals[index] / frequency;
  }
};

void InstallFrameStats();
void PollFrameStats();
void CancelBenchmark(const char* reason);
