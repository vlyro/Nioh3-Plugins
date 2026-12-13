// The aggregated draw table.
//
// Every draw token contributes one sample: the buffers that the bind tokens left in
// the replay context plus the stride/count from the token itself. Identical samples
// increment one row's hit counter instead of creating a new row, so
// a level with tens of thousands of draws collapses into a few hundred rows.
//
// Single writer (the replay thread). The background thread only reads rows whose state
// is kRowReady; a row is never modified after publication except for its hit counter,
// so a reader can never observe a half-built row.
#pragma once

#include "plugin.h"

// Offsets inside the replay context (SynCtx) that the bind tokens write and the draw
// token reads. See analysis/ktgl-token-mesh.md.
constexpr uintptr_t kCtxBoundIb = 0x30;        // tok 3D stores the bound index buffer
constexpr uintptr_t kCtxVertexBuffer = 0x260;  // + slot*8, tok 3C stores the VB object
constexpr uintptr_t kCtxVbStride = 0x360;      // current vertex stride
constexpr uintptr_t kCtxVbOffset = 0x3E0;      // current vertex offset
constexpr uintptr_t kCtxVbHeader = 0x484;      // + slot*4, packed {.., stride in b3}
// The D3D12 command list the replay thread executes into (the bind handlers call
// [ctx+0x580] -> IASetIndexBuffer / IASetVertexBuffers). It is also the handle for the
// device: ID3D12GraphicsCommandList::GetDevice is vtable slot +0x38.
constexpr uintptr_t kCtxCommandList = 0x580;

constexpr int kStreamSlots = 3;  // vertex streams reported per draw
constexpr uint32_t kRowCount = 8192;
constexpr uint32_t kProbeLimit = 96;  // linear probe depth before a sample is dropped

enum : uint32_t { kRowEmpty = 0, kRowBuilding = 1, kRowReady = 2 };

struct Row {
  std::atomic<uint32_t> state{kRowEmpty};
  uint64_t hits = 0;
  std::atomic<uint64_t> lastSeen{0};

  uint32_t kind = 0;    // 1 = indexed (6A), 2 = non-indexed (69)
  uint32_t count = 0;   // index count (6A) / vertex count (69)
  uint32_t start = 0;   // start index (6A) / start vertex (69)
  uint32_t stride = 0;
  uintptr_t ib = 0;
  uintptr_t vb[kStreamSlots] = {};
};

extern Row g_rows[kRowCount];
extern std::atomic<uint64_t> g_droppedSamples;
extern std::atomic<uint64_t> g_totalDraws;
extern std::atomic<uint64_t> g_filteredDraws;  // below MinCount, not put in the table

// What a draw token contributed, so the caller can reuse it for the skip/replace
// decision without reading the context a second time.
struct DrawSample {
  uint32_t stride = 0;
  uintptr_t ib = 0;
  uintptr_t vb0 = 0;
  bool ok = false;
};

// Records one draw token. Replay thread only: no allocation, no locks, no logger.
DrawSample RecordDraw(uint32_t kind, const void* ctx, uint32_t start, uint32_t count);
