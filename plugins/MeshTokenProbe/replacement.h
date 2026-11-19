// Skip rules and the from/with substitution.
//
// Both work on the draw token, which is where the counts live:
//   * Skip sets a matching draw's count to 0 for that frame only (the stream is
//     re-recorded every frame, nothing is patched permanently) - the same hunting
//     flow as 3DMigoto's handling=skip;
//   * Replace rewrites the draw's start/count and redirects the buffer objects in
//     the bind tokens (see tokens.cpp), so a different mesh is drawn where this one
//     used to be.
#pragma once

#include "draw_table.h"
#include "plugin.h"

// Learned at draw time: the buffer objects that belong to the "from" row and the
// "with" row. The bind tokens then redirect one to the other. Pointers are cached
// per session; if a mesh is unloaded they simply stop matching.
struct ReplacementState {
  std::atomic<uintptr_t> fromVb{0};
  std::atomic<uintptr_t> fromIb{0};
  std::atomic<uintptr_t> withVb{0};
  std::atomic<uintptr_t> withIb{0};
  std::atomic<uint32_t> withIndexCount{0};
  std::atomic<uint32_t> withStart{0};
  std::atomic<uint64_t> swappedVb{0};
  std::atomic<uint64_t> swappedIb{0};
  std::atomic<uint64_t> swappedDraws{0};
};

extern ReplacementState g_repl;
extern std::atomic<bool> g_ownActive;  // our own buffers are ready and should be bound

bool SkipMatches(uint32_t count, uint32_t stride, uint32_t start);

// Learns the From/With buffer objects from a draw and, when this draw is the one being
// replaced, rewrites its start/count. Returns true when the draw was rewritten.
bool ApplyReplacement(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload);
