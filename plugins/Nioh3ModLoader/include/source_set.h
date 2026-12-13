#pragma once

#include <cstdint>
#include <cstring>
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
//
// A pointer match alone was measured to be wrong: during one glamour round trip the sheath's
// vertex-bind object address was handed to the hilt, so a bind that still carried the adopted
// pointer was redirected to the sheath's replacement view while the draw behind it was the
// hilt's - the engine then read our vertices with the hilt's count and drew garbage. The fields
// that identify the buffer a view points at are captured with each pair and compared on every
// match, so a recycled object is no longer mistaken for the mesh that was hashed:
//   vertex view: +10 resource, +58 size
//   index view:  +10 resource, +48 size, +4C format
// Only fields that are fixed for the life of a view are used. The GPU address (+40) and the byte
// offset (+50) are not: a streaming update could move either in place without the mesh changing,
// and a re-created buffer already changes the resource pointer.
struct SourcePair {
  uintptr_t vb = 0;
  uintptr_t ib = 0;
  // All zeros means "no fingerprint": the pair was added without one (unit tests, or a caller
  // that could not read the object) and a pointer match is accepted as before.
  uintptr_t vbResource = 0;
  uint64_t vbSize = 0;
  uintptr_t ibResource = 0;
  uint32_t ibSize = 0;
  uint32_t ibFormat = 0;

  bool HasVbFingerprint() const {
    return vbResource != 0 || vbSize != 0;
  }
  bool HasIbFingerprint() const {
    return ibResource != 0 || ibSize != 0 || ibFormat != 0;
  }
};

constexpr uint32_t kSourcePairSlots = 8;

namespace source_detail {

// A field of a view object, read as an unaligned byte copy. Callers only pass objects that are
// live (the bind the engine is about to issue, or a draw the engine is about to record) or that
// were just read back successfully, so no page probing is done here.
inline uint64_t Field(uintptr_t object, uintptr_t offset, uint32_t bytes) {
  uint64_t value = 0;
  if (object == 0) return 0;
  std::memcpy(&value, reinterpret_cast<const void*>(object + offset), bytes);
  return value;
}

}  // namespace source_detail

struct SourceSet {
  SourcePair pairs[kSourcePairSlots];
  uint32_t count = 0;
  uint32_t next = 0;  // ring cursor, only used once the set is full

  bool Empty() const { return count == 0; }

  // Reads the identity fields of a live pair into a SourcePair. Used after a readback of the same
  // two objects succeeded, which is what makes the reads here safe.
  static SourcePair Capture(uintptr_t vb, uintptr_t ib) {
    SourcePair pair;
    pair.vb = vb;
    pair.ib = ib;
    pair.vbResource =
        static_cast<uintptr_t>(source_detail::Field(vb, 0x10, sizeof(uintptr_t)));
    pair.vbSize = source_detail::Field(vb, 0x58, sizeof(uint64_t));
    pair.ibResource =
        static_cast<uintptr_t>(source_detail::Field(ib, 0x10, sizeof(uintptr_t)));
    pair.ibSize = static_cast<uint32_t>(source_detail::Field(ib, 0x48, sizeof(uint32_t)));
    pair.ibFormat = static_cast<uint32_t>(source_detail::Field(ib, 0x4C, sizeof(uint32_t)));
    return pair;
  }

  static bool VbStillLive(const SourcePair& pair) {
    if (!pair.HasVbFingerprint()) return true;
    return static_cast<uintptr_t>(source_detail::Field(pair.vb, 0x10, sizeof(uintptr_t))) ==
               pair.vbResource &&
           source_detail::Field(pair.vb, 0x58, sizeof(uint64_t)) == pair.vbSize;
  }

  static bool IbStillLive(const SourcePair& pair) {
    if (!pair.HasIbFingerprint()) return true;
    return static_cast<uintptr_t>(source_detail::Field(pair.ib, 0x10, sizeof(uintptr_t))) ==
               pair.ibResource &&
           static_cast<uint32_t>(source_detail::Field(pair.ib, 0x48, sizeof(uint32_t))) ==
               pair.ibSize &&
           static_cast<uint32_t>(source_detail::Field(pair.ib, 0x4C, sizeof(uint32_t))) ==
               pair.ibFormat;
  }

  bool ContainsVb(uintptr_t vb) const {
    if (vb == 0) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (pairs[i].vb == vb && VbStillLive(pairs[i])) return true;
    }
    return false;
  }

  bool ContainsIb(uintptr_t ib) const {
    if (ib == 0) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (pairs[i].ib == ib && IbStillLive(pairs[i])) return true;
    }
    return false;
  }

  bool Contains(uintptr_t vb, uintptr_t ib) const {
    for (uint32_t i = 0; i < count; ++i) {
      if (pairs[i].vb == vb && pairs[i].ib == ib && VbStillLive(pairs[i]) &&
          IbStillLive(pairs[i])) {
        return true;
      }
    }
    return false;
  }

  // Returns false when the pair is already present. When the set is full the oldest pair is
  // replaced: view objects are recycled and the oldest one is the least likely to still be
  // bound.
  bool Add(const SourcePair& pair) {
    if (pair.vb == 0 || pair.ib == 0) return false;
    if (Contains(pair.vb, pair.ib)) return false;
    uint32_t index = count;
    if (count == kSourcePairSlots) {
      index = next;
      next = (next + 1) % kSourcePairSlots;
    } else {
      ++count;
    }
    pairs[index] = pair;
    return true;
  }

  // A pair without a fingerprint: kept for callers that have no view objects to read.
  bool Add(uintptr_t vb, uintptr_t ib) {
    if (vb == 0 || ib == 0) return false;
    SourcePair pair;
    pair.vb = vb;
    pair.ib = ib;
    return Add(pair);
  }
};

using SourceSetPtr = std::shared_ptr<const SourceSet>;
