#pragma once

#include <cstdint>
#include <memory>

// The view objects a mod package may redirect.
//
// A package identifies its mesh by the bytes of the exported geometry (`vbHash` / `ibHash` in
// mod.ini), so a draw's current view pair is a valid replacement target exactly when both
// halves still hash to those bytes. Content is the only reliable identity here: after a
// resource reload the engine hands the same mesh through brand new view objects, and the
// engine also draws unrelated meshes with a leftover bind from the previous mesh (the
// count/stride/start can match by accident), so a pointer seen at a matching draw is not
// automatically a source.
//
// Pairs are stored and evicted together. The vertex and index binds are two separate tokens,
// and redirecting one half without the other draws the mod's indices against the engine's
// vertices - the "model explodes" failure.
struct SourcePair {
  uintptr_t vb = 0;
  uintptr_t ib = 0;
};

constexpr uint32_t kSourcePairSlots = 8;

struct SourceSet {
  SourcePair pairs[kSourcePairSlots];
  uint32_t count = 0;
  uint32_t next = 0;  // ring cursor, only used once the set is full

  bool Empty() const { return count == 0; }

  bool ContainsVb(uintptr_t vb) const {
    if (vb == 0) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (pairs[i].vb == vb) return true;
    }
    return false;
  }

  bool ContainsIb(uintptr_t ib) const {
    if (ib == 0) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (pairs[i].ib == ib) return true;
    }
    return false;
  }

  bool Contains(uintptr_t vb, uintptr_t ib) const {
    for (uint32_t i = 0; i < count; ++i) {
      if (pairs[i].vb == vb && pairs[i].ib == ib) return true;
    }
    return false;
  }

  // Returns false when the pair is already present. When the set is full the oldest pair is
  // replaced: view objects are recycled and the oldest one is the least likely to still be
  // bound.
  bool Add(uintptr_t vb, uintptr_t ib) {
    if (vb == 0 || ib == 0) return false;
    if (Contains(vb, ib)) return false;
    uint32_t index = count;
    if (count == kSourcePairSlots) {
      index = next;
      next = (next + 1) % kSourcePairSlots;
    } else {
      ++count;
    }
    pairs[index] = SourcePair{vb, ib};
    return true;
  }
};

using SourceSetPtr = std::shared_ptr<const SourceSet>;
