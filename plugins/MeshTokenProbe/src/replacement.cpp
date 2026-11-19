#include "replacement.h"

#include "config.h"
#include "ktgl_views.h"
#include "mesh_mods.h"

ReplacementState g_repl;
std::atomic<bool> g_ownActive{false};

bool SkipMatches(uint32_t count, uint32_t stride, uint32_t start) {
  if (!g_config.skipEnabled) return false;
  const int active = g_skipActive.load(std::memory_order_acquire);
  const uint32_t rules = g_skipCount[active].load(std::memory_order_acquire);
  const SkipRule* list = g_skipBuf[active];
  for (uint32_t i = 0; i < rules && i < kMaxSkipRules; ++i) {
    const SkipRule& rule = list[i];
    if (rule.count != 0 && rule.count != count) continue;
    if (rule.stride != 0 && rule.stride != stride) continue;
    if (rule.start != 0 && rule.start != start) continue;
    return true;
  }
  return false;
}

bool ApplyReplacement(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload) {
  if (ApplyMeshModReplacement(sample, count, start, payload)) return true;
  const bool ownActive = g_ownActive.load(std::memory_order_acquire);
  if (!(g_config.replaceEnabled || ownActive) || !sample.ok) return false;
  // Different strides mean a different vertex format; the shader would read the
  // wrong bytes, so this is never allowed.
  if (g_config.fromStride != g_config.withStride) return false;

  const bool isFrom = sample.stride == g_config.fromStride && count == g_config.fromCount;
  // With our own buffers there is no "with" draw to learn from: the buffers were
  // created up front and g_repl already holds them.
  const bool isWith =
      !ownActive && sample.stride == g_config.withStride && count == g_config.withCount;

  if (isFrom) {
    // Never learn our own buffer as the "from" one. Once the bind has been
    // redirected, the draw still matches this row, so sampling unconditionally
    // would overwrite fromVb with withVb and the substitution would stop matching.
    const uintptr_t sampled = sample.vb0;
    const uintptr_t ours = g_repl.withVb.load(std::memory_order_acquire);
    // The KTGL view we bind in place of our raw buffer is ours as well: the draw token
    // reports whatever 3C left in the context, so without this the view would be
    // learned as the "from" buffer and the substitution would stop matching.
    const uintptr_t view = CurrentOwnView();
    if (sampled != 0 && sampled != ours && sampled != view) {
      g_repl.fromVb.store(sampled, std::memory_order_release);
      g_repl.fromIb.store(sample.ib, std::memory_order_release);
    }
  }
  if (isWith) {
    g_repl.withVb.store(sample.vb0, std::memory_order_release);
    g_repl.withIb.store(sample.ib, std::memory_order_release);
    g_repl.withIndexCount.store(count, std::memory_order_release);
    g_repl.withStart.store(start, std::memory_order_release);
  }
  if (!isFrom) return false;

  const uint32_t replacementCount = g_repl.withIndexCount.load(std::memory_order_acquire);
  if (replacementCount == 0) return false;
  payload[3] = g_repl.withStart.load(std::memory_order_acquire);
  payload[4] = replacementCount;
  g_repl.swappedDraws.fetch_add(1, std::memory_order_relaxed);
  return true;
}
