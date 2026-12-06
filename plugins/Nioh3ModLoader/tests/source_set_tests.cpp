#include <cstdlib>
#include <iostream>

#include "source_set.h"

namespace {

void CheckSourceSet(bool condition, const char* message) {
  if (!condition) {
    std::cerr << "FAILED: " << message << '\n';
    std::exit(1);
  }
}

}  // namespace

void RunSourceSetTests() {
  SourceSet empty;
  CheckSourceSet(empty.Empty(), "a fresh set is empty");
  CheckSourceSet(!empty.ContainsVb(1) && !empty.ContainsIb(1), "an empty set contains nothing");

  SourceSet set;
  CheckSourceSet(!set.Add(0, 0x10), "a zero vertex view is not a pair");
  CheckSourceSet(!set.Add(0x10, 0), "a zero index view is not a pair");
  CheckSourceSet(set.Add(0x10, 0x20), "a pair is added");
  CheckSourceSet(!set.Add(0x10, 0x20), "the same pair is not added twice");
  CheckSourceSet(set.Add(0x10, 0x21), "the same vertex view can pair with another index view");
  CheckSourceSet(set.ContainsVb(0x10) && set.ContainsIb(0x21),
                 "each half is visible on its own");
  CheckSourceSet(set.Contains(0x10, 0x21) && !set.Contains(0x11, 0x21),
                 "pairs are matched as a whole");
  CheckSourceSet(set.count == 2, "both pairs are kept");

  // Fill exactly to capacity: no eviction yet, so every pair stays addressable.
  SourceSet full;
  for (uint32_t i = 0; i < kSourcePairSlots; ++i) {
    full.Add(0x100 + i, 0x200 + i);
  }
  CheckSourceSet(full.count == kSourcePairSlots, "the set fills up to its capacity");
  CheckSourceSet(full.Contains(0x100, 0x200), "the first pair is present at capacity");
  CheckSourceSet(full.Contains(0x100 + kSourcePairSlots - 1, 0x200 + kSourcePairSlots - 1),
                 "the last pair is present at capacity");
  CheckSourceSet(!full.Contains(0xFF, 0xFF), "an unknown pair is not found");

  full.Add(0x900, 0x901);  // one past capacity: replaces the oldest pair
  CheckSourceSet(!full.Contains(0x100, 0x200), "a full set evicts the oldest pair");
  CheckSourceSet(!full.ContainsVb(0x100) && !full.ContainsIb(0x200),
                 "an evicted pair leaves no half behind");
  CheckSourceSet(full.Contains(0x900, 0x901), "the new pair is present");
  CheckSourceSet(full.count == kSourcePairSlots, "the capacity is unchanged");
  CheckSourceSet(full.Contains(0x101, 0x201), "the next oldest pair survives one eviction");

  // A pair evicted long ago is remembered again when the engine hands the mesh back.
  full.Add(0x100, 0x200);
  CheckSourceSet(full.Contains(0x100, 0x200), "a re-adopted pair is remembered");
  CheckSourceSet(full.count == kSourcePairSlots, "re-adding keeps the capacity");
}
