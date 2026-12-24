#include "records.h"

#include "bossrush.h"

#include <algorithm>
#include <string>

namespace bossrush {

void SelectActiveBosses() {
  const std::uint32_t poolCount = g.bossKeyCount.load(std::memory_order_acquire);
  const std::uint32_t perRoom = g.randomPerRoom.load(std::memory_order_acquire);
  std::uint32_t active = 0;

  if (perRoom > 0 && poolCount > 0) {
    // Chain length is always RandomPerRoom: draw without replacement while the
    // pool lasts, then draw with replacement from the full pool to fill slots
    // (a 1-key BossKeys still spawns perRoom bosses instead of 1 final boss).
    active = std::min<std::uint32_t>(perRoom, kMaxBossKeys);
    const std::uint32_t uniqueDraws =
        std::min<std::uint32_t>(active, poolCount);
    struct Candidate {
      std::uint32_t key;
      float weight;
      std::uint32_t poolIndex;
    } candidates[kMaxBossPoolKeys];
    for (std::uint32_t i = 0; i < poolCount; ++i) {
      candidates[i] = {g.bossKeys[i].load(std::memory_order_acquire),
                       g.bossWeights[i].load(std::memory_order_acquire), i};
    }

    const float decay = g.bossWeightDecay.load(std::memory_order_acquire);
    for (std::uint32_t i = 0; i < active; ++i) {
      if (i >= uniqueDraws) {
        double total = 0.0;
        for (std::uint32_t j = 0; j < poolCount; ++j) {
          if (g.bossWeights[j].load(std::memory_order_acquire) > 0.0f) {
            total += g.bossWeights[j].load(std::memory_order_acquire);
          }
        }
        std::uint32_t pick = i % poolCount;
        if (total > 0.0) {
          const double u = static_cast<double>(NextRandom() >> 11) *
                           (1.0 / 9007199254740992.0);
          double acc = 0.0;
          for (std::uint32_t j = 0; j < poolCount; ++j) {
            const float w = g.bossWeights[j].load(std::memory_order_acquire);
            if (w <= 0.0f) continue;
            acc += w;
            pick = j;
            if (acc >= u * total) break;
          }
        } else {
          pick = NextRandom() % poolCount;
        }
        const float oldW = g.bossWeights[pick].load(std::memory_order_acquire);
        const float newW = oldW * decay;
        g.bossWeights[pick].store(newW, std::memory_order_release);
        g.activeKeys[i].store(g.bossKeys[pick].load(std::memory_order_acquire),
                              std::memory_order_release);
        Log("boss draw (%u/%u, pool wrap): key=0x%X weight %.2f->%.2f", i + 1,
            active, g.activeKeys[i].load(std::memory_order_acquire), oldW, newW);
        continue;
      }
      double total = 0.0;
      for (std::uint32_t j = i; j < poolCount; ++j) {
        if (candidates[j].weight > 0.0f) total += candidates[j].weight;
      }
      std::uint32_t pick = i;
      if (total > 0.0) {
        const double u = static_cast<double>(NextRandom() >> 11) *
                         (1.0 / 9007199254740992.0);
        const double target = u * total;
        double acc = 0.0;
        for (std::uint32_t j = i; j < poolCount; ++j) {
          const float w = candidates[j].weight;
          if (w <= 0.0f) continue;
          acc += w;
          pick = j;
          if (acc >= target) break;
        }
      } else {
        pick = i + static_cast<std::uint32_t>(NextRandom() % (poolCount - i));
      }
      std::swap(candidates[i], candidates[pick]);

      const float oldW = candidates[i].weight;
      const float newW = oldW * decay;
      candidates[i].weight = newW;
      g.bossWeights[candidates[i].poolIndex].store(newW,
                                                   std::memory_order_release);
      g.activeKeys[i].store(candidates[i].key, std::memory_order_release);
      Log("boss draw (%u/%u): key=0x%X weight %.2f->%.2f", i + 1, active,
          candidates[i].key, oldW, newW);
    }
  } else if (poolCount > 0) {
    active = std::min<std::uint32_t>(poolCount, kMaxBossKeys);
    for (std::uint32_t i = 0; i < active; ++i) {
      g.activeKeys[i].store(g.bossKeys[i].load(std::memory_order_acquire),
                            std::memory_order_release);
    }
  }
  for (std::uint32_t i = active; i < kMaxBossKeys; ++i) {
    g.activeKeys[i].store(0, std::memory_order_release);
  }
  g.activeCount.store(active, std::memory_order_release);

  std::string sequence;
  char part[24]{};
  for (std::uint32_t i = 0; i < active; ++i) {
    std::snprintf(part, sizeof(part), "%s0x%X", i == 0 ? "" : ",",
                  g.activeKeys[i].load(std::memory_order_acquire));
    sequence += part;
  }
  Log("room boss sequence (%u): %s (pool=%u randomPerRoom=%u)", active,
      sequence.c_str(), poolCount, perRoom);
}

}  // namespace bossrush
