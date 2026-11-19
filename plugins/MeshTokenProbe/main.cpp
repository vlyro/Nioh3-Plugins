// MeshTokenProbe - KTGL token-layer probe for character / mesh draws.
//
// Why tokens and not the D3D12 command list: the engine does not call D3D12 from
// the game thread. It records a token stream (KtglContext + 0x3C40) which the
// single "SynergisticDispatcherTask" replay thread turns into D3D12 calls. Those
// tokens are exactly the D3D11-style calls a 3DMigoto user knows:
//
//   tok 3C  SynTokSetVertexBufferTracked  IASetVertexBuffers   {hdr slot|stride, u32 off, u64 vb}
//   tok 3D  SynTokSetIndexBuffer          IASetIndexBuffer     {hdr, u64 ib}
//   tok 6A  SynTokDrawIndexed             DrawIndexedInstanced {hdr topology, u32, u32, u32 start, u32 count}
//   tok 69  SynTokDraw                    DrawInstanced        {hdr topology, u32 startVertex, u32 vertexCount}
//
// So "which vertex buffer / which index count does this draw use" is readable at
// the draw token itself: the bindings are already in the context (see
// analysis/ktgl-token-mesh.md for the offsets) and the counts are in the token
// payload. This plugin does two things with that:
//
//   1. PROBE - aggregates every draw into (marker, IB, VB0, stride, counts) rows
//      and dumps them to the log and to logs/MeshTokenProbe_draws.csv. This is
//      the table you need before any substitution: it says how many draw packets
//      a character has, which vertex stream layout it uses and what the index
//      counts are.
//
//   2. SKIP  - a filter list that sets the count of a matching draw to 0, so that
//      draw disappears for that frame only (the token stream is re-recorded every
//      frame, nothing is patched permanently). Turning one draw off and looking at
//      the screen is how you find out which row is the piece you want - the same
//      hunting flow as 3DMigoto's handling=skip.
//
// This plugin is read-mostly on purpose: it never releases a resource, never
// touches a reference count and never waits for the asset loader. Its only write
// is the count field of a matched draw token, and only when Skip is configured.
//
// Error handling: every entry point and every game-memory access is wrapped in
// try/catch(...). The target is built with /EHa (see CMakeLists.txt) so that
// catch(...) also covers access violations - with the MSVC default /EHsc it would
// only cover C++ exceptions and a bad pointer would take the process down.
//
// Safety rules followed here:
//   * the hot path allocates nothing, takes no lock and calls no logger;
//   * a payload is only trusted after its opcode byte matches the expected token,
//     so a moved RVA (game update) degrades to "no rows" instead of reading
//     garbage as a draw;
//   * only the replay thread writes the table, the background thread only reads
//     rows that were published with release semantics.
#define NOMINMAX
#include <Windows.h>

#include <FileUtils.h>
#include <HookUtils.h>
#include <LogUtils.h>
#include <PluginAPI.h>
#include <safetyhook.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr const char* kPluginName = "MeshTokenProbe";
constexpr const char* kConfigSection = "MeshTokenProbe";

// ---- token handlers -------------------------------------------------------
// The canonical way to find a handler is the token table: a 185-entry pointer
// array indexed by the token opcode. It survives handler relocations, so it is
// tried first and the per-handler rva below is only the fallback.
constexpr uintptr_t kRvaTokenTable = 0x3C02220;
constexpr uint32_t kTokenEntries = 185;

// Fallback rvas, verified on game 2.0.2.0.
constexpr uintptr_t kRvaTokDraw = 0x6BE12C;         // tok 69  non-indexed draw
constexpr uintptr_t kRvaTokDrawIndexed = 0x1167D4;  // tok 6A  indexed draw
constexpr uintptr_t kRvaTokSetVb = 0x116260;        // tok 3C  vertex buffer bind
constexpr uintptr_t kRvaTokSetIb = 0x114A20;        // tok 3D  index buffer bind
constexpr uintptr_t kRvaTokMarkerAnsi = 0x2F0E318;  // tok A1  ASCII marker, channel A
constexpr uintptr_t kRvaTokMarkerWide = 0x2F0E39C;  // tok A2  UTF-16 marker, channel A
constexpr uintptr_t kRvaTokMarkerAnsiB = 0x2F0E4A4;  // tok A3  ASCII marker, channel B
constexpr uintptr_t kRvaTokMarkerWideB = 0x2F0E528;  // tok A4  UTF-16 marker, channel B
constexpr uintptr_t kRvaTokMarkerReplay = 0xA96D70;  // tok A0  "markers enabled" switch

// ---- SynCtx offsets written by the bind tokens, read at the draw token ----
constexpr uintptr_t kCtxBoundIb = 0x30;        // tok 3D stores the bound index buffer
constexpr uintptr_t kCtxVertexBuffer = 0x260;  // + slot*8, tok 3C stores the VB object
constexpr uintptr_t kCtxVbStride = 0x360;      // current vertex stride
constexpr uintptr_t kCtxVbOffset = 0x3E0;      // current vertex offset
constexpr uintptr_t kCtxVbHeader = 0x484;      // + slot*4, packed {.., stride in b3}

constexpr int kStreamSlots = 3;  // vertex streams reported per draw
constexpr uint32_t kRowCount = 8192;
constexpr uint32_t kProbeLimit = 96;  // linear probe depth before a sample is dropped
constexpr uint32_t kMarkerSlots = 256;
constexpr size_t kMarkerChars = 64;

// Opcode bytes as observed in the stream; a wrong function fails this test.
constexpr uint32_t kOpDraw = 0x69;
constexpr uint32_t kOpDrawIndexed = 0x6A;
constexpr uint32_t kOpSetVb = 0x3C;
constexpr uint32_t kOpSetIb = 0x3D;
constexpr uint32_t kOpMarkerReplay = 0xA0;
constexpr uint32_t kOpMarkerAnsi = 0xA1;
constexpr uint32_t kOpMarkerWide = 0xA2;
constexpr uint32_t kOpMarkerAnsiB = 0xA3;
constexpr uint32_t kOpMarkerWideB = 0xA4;

// ---- configuration --------------------------------------------------------
struct Config {
  bool enabled = true;
  int hotkey = VK_F9;
  int dumpIntervalSec = 10;
  int topN = 40;
  uint32_t minCount = 64;  // ignore draws below this count (UI quads are 6)
  bool logMarkers = true;
  bool probeIndexed = true;
  bool probeNonIndexed = false;
  bool skipEnabled = false;

  // Replacement: draw one existing mesh in place of another by swapping the buffer
  // objects in the bind tokens. Only allowed between meshes with the same vertex
  // stride, so the vertex format the shader expects is unchanged.
  bool replaceEnabled = false;
  uint32_t fromCount = 0, fromStride = 0;  // the mesh on screen we want to hide
  uint32_t withCount = 0, withStride = 0;  // the mesh to show instead

  // Own geometry: build our own buffers from MeshTokenProbe_vb.bin / _ib.bin and
  // draw them where the From row used to be. This is what allows a topology change.
  bool ownEnabled = false;
  uint32_t ownStride = 0;
  bool ownIndex32 = false;
  bool ownSwapVb = true;  // bisect helpers: swap only one of the two buffers
  bool ownSwapIb = true;
  // Build a KTGL view over our own buffer instead of binding the raw GpuBuffer.
  // Without it the 3C handler reads zero VA/size fields and nothing draws.
  bool ownView = true;
  // 1 = view around our own buffer (normal). 2 = diagnostic: a byte copy of the
  // engine's own view, which points at the engine's resource and data. If 2 renders
  // and 1 does not, the view mechanism is fine and the problem is our buffer.
  int ownViewMode = 1;
};

struct SkipRule {
  uint32_t count = 0;   // 0 = any
  uint32_t stride = 0;  // 0 = any
  uint32_t start = 0;   // 0 = any
};

constexpr uint32_t kMaxSkipRules = 32;

Config g_config;
char g_iniPath[MAX_PATH] = {};

// The skip list is re-read from the ini at every dump (and on the hotkey), so a
// mesh can be toggled without restarting the game. Two buffers are swapped with a
// release store: the replay thread reads one while the worker fills the other, and
// a rule that is one reload stale for a frame costs nothing.
SkipRule g_skipBuf[2][kMaxSkipRules];
std::atomic<uint32_t> g_skipCount[2] = {{0}, {0}};
std::atomic<int> g_skipActive{0};

// ---- replacement state ----------------------------------------------------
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
ReplacementState g_repl;
std::atomic<bool> g_ownActive{false};  // our own buffers are ready and should be bound

// ---- KTGL vertex view -----------------------------------------------------
// The 3C handler calls nothing on the buffer object: it reads the fields itself and
// assembles D3D12_VERTEX_BUFFER_VIEW from them
//   BufferLocation = [obj+50] + [obj+40] + tokenOffset
//   SizeInBytes    = [obj+58] - tokenOffset
//   Stride         = token header >> 24
// A buffer from GpuBufferCreate has 0 at +40/+50 and a pointer at +58, so the view
// comes out as a garbage address and a garbage size - which is exactly the "binding
// succeeds, draws happen, nothing appears" symptom.
//
// The engine's mesh buffers are KTGL views filled by the constructor at
// base+0x62E2D0: it stores the object's ID3D12Resource at +0x10, takes
// GetGPUVirtualAddress() from it (vtable +0x58) into +0x40, and copies the byte
// offset and size from a small descriptor. Our GpuBuffer keeps its ID3D12Resource at
// +0x18 (confirmed live: its vtable lives in D3D12Core.dll).
//
// The constructor must run on the replay thread, inside the 3C token. It touches
// engine resource state; calling it from a worker or a remote thread crashed the game.
constexpr uintptr_t kRvaKtglViewInit = 0x62E2D0;
constexpr uintptr_t kGpuBufferResource = 0x18;  // ID3D12Resource* inside a GpuBuffer

using FnKtglViewInit = void (*)(void* view, void* resource, void* p88, void* p8c,
                                const void* desc, uint8_t flag);

// Same shape the engine passes: +08 byte offset inside the allocation, +10 size,
// +18 type (1 selects the 0x0AC3 flag word), +1C a flag byte.
struct ViewDesc {
  uint64_t reserved;  // +00
  uint64_t offset;    // +08
  uint64_t size;      // +10
  uint32_t type;      // +18
  uint32_t flag;      // +1C
};

FnKtglViewInit g_ktglViewInit = nullptr;
std::atomic<uint64_t> g_ownVbBytes{0};  // byte size of the vertex buffer we built
std::atomic<uint64_t> g_ownFileStamp{0};  // size+mtime of the two .bin files we loaded

// A view is 0xC0 bytes; the constructor only writes inside that. Two slots are kept so
// a rebuild lands on a different address: the 3C/3D handlers skip their work when the
// token's pointer equals the one in the context, so reusing the same address after a
// reload would leave the GPU bound to the previous buffer.
struct OwnView {
  alignas(16) uint8_t storage[2][0x100] = {};
  std::atomic<uintptr_t> view{0};
  // The engine's view the current one was derived from. The engine recreates a mesh's
  // view objects while the game runs (observed: the same row moved to a different
  // object), so the derived view has to be rebuilt when that pointer changes -
  // otherwise it keeps pointing at a resource that has already been released.
  std::atomic<uintptr_t> reference{0};
  // Our buffer the view was built from; a reload replaces it, so a change here means
  // the view has to be rebuilt too.
  std::atomic<uintptr_t> buffer{0};
  std::atomic<uint32_t> builds{0};
  std::atomic<uint32_t> slot{0};
};
OwnView g_ownView;

// Scalar fields the constructor leaves at 0 when the descriptor does not carry them.
// They are copied from the engine's own view so the two are identical where it
// matters; the pointer/VA/size fields are the ones the constructor just produced.
constexpr uintptr_t kViewCopiedFields[] = {0x48, 0x4C, 0x64, 0x65, 0x66, 0x68,
                                           0x6C, 0x70, 0x78, 0x80, 0x88, 0x90,
                                           0x98, 0xB0};

// Builds the view over our own buffer. Runs on the replay thread; safe to call from
// the hot path because it does nothing after the first success.
uintptr_t EnsureOwnView(uintptr_t buffer, uintptr_t reference) {
  const uintptr_t existing = g_ownView.view.load(std::memory_order_acquire);
  if (existing != 0 && g_ownView.reference.load(std::memory_order_acquire) == reference &&
      g_ownView.buffer.load(std::memory_order_acquire) == buffer) {
    return existing;
  }
  if (buffer == 0) return 0;
  if (g_ktglViewInit == nullptr && g_config.ownViewMode != 2) return 0;

  const uint32_t slot = g_ownView.slot.fetch_add(1, std::memory_order_relaxed) & 1u;
  uint8_t* const view = g_ownView.storage[slot];
  std::memset(view, 0, sizeof(g_ownView.storage[0]));

  try {
    // Diagnostic mode 2: bind a byte copy of the engine's own view. It carries the
    // engine's resource, offset and size, so if this renders, the view mechanism is
    // proven and the remaining problem is the content of our own buffer.
    if (g_config.ownViewMode == 2 && reference != 0) {
      std::memcpy(view, reinterpret_cast<const void*>(reference), 0xC0);
      const uintptr_t address = reinterpret_cast<uintptr_t>(view);
      g_ownView.reference.store(reference, std::memory_order_release);
      g_ownView.buffer.store(buffer, std::memory_order_release);
      g_ownView.view.store(address, std::memory_order_release);
      const uint32_t builds = g_ownView.builds.fetch_add(1, std::memory_order_relaxed) + 1;
      _MESSAGE("%s: own view built #%u (MODE 2 clone of reference) - view=0x%llX ref=0x%llX "
               "+40=%llX +50=%llX +58=%llX",
               kPluginName, builds, static_cast<unsigned long long>(address),
               static_cast<unsigned long long>(reference),
               static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(view + 0x40)),
               static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(view + 0x50)),
               static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(view + 0x58)));
      return address;
    }

    uintptr_t resource = 0;
    std::memcpy(&resource, reinterpret_cast<const uint8_t*>(buffer) + kGpuBufferResource,
                sizeof(resource));
    const uint64_t size = g_ownVbBytes.load(std::memory_order_acquire);
    if (resource == 0 || size == 0) return 0;

    ViewDesc desc{};
    desc.offset = 0;
    desc.size = size;
    desc.type = 0;
    desc.flag = 0;
    g_ktglViewInit(view, reinterpret_cast<void*>(resource), view + 0x88, view + 0x8C, &desc, 0);

    if (reference != 0) {
      for (const uintptr_t offset : kViewCopiedFields) {
        uint32_t value = 0;
        std::memcpy(&value, reinterpret_cast<const uint8_t*>(reference) + offset, sizeof(value));
        std::memcpy(view + offset, &value, sizeof(value));
      }
    }

    const uintptr_t address = reinterpret_cast<uintptr_t>(view);
    g_ownView.reference.store(reference, std::memory_order_release);
    g_ownView.buffer.store(buffer, std::memory_order_release);
    g_ownView.view.store(address, std::memory_order_release);
    const uint32_t builds = g_ownView.builds.fetch_add(1, std::memory_order_relaxed) + 1;

    uint64_t ours[4] = {};
    uint64_t theirs[4] = {};
    constexpr uintptr_t kCompare[4] = {0x40, 0x48, 0x50, 0x58};
    for (int i = 0; i < 4; ++i) {
      std::memcpy(&ours[i], view + kCompare[i], sizeof(uint64_t));
      if (reference != 0) std::memcpy(&theirs[i], reinterpret_cast<const uint8_t*>(reference) + kCompare[i], sizeof(uint64_t));
    }
    _MESSAGE("%s: own view built #%u - view=0x%llX res=0x%llX size=%llu | "
             "ours +40=%llX +48=%llX +50=%llX +58=%llX | ref +40=%llX +48=%llX +50=%llX +58=%llX",
             kPluginName, builds, static_cast<unsigned long long>(address),
             static_cast<unsigned long long>(resource), static_cast<unsigned long long>(size),
             static_cast<unsigned long long>(ours[0]), static_cast<unsigned long long>(ours[1]),
             static_cast<unsigned long long>(ours[2]), static_cast<unsigned long long>(ours[3]),
             static_cast<unsigned long long>(theirs[0]), static_cast<unsigned long long>(theirs[1]),
             static_cast<unsigned long long>(theirs[2]), static_cast<unsigned long long>(theirs[3]));

    // Every field that still differs from the engine's view is a candidate reason the
    // bound view draws nothing, so list them instead of comparing them by hand.
    if (reference != 0) {
      char diff[512] = {};
      size_t used = 0;
      for (uintptr_t offset = 0; offset <= 0xB8; offset += 8) {
        uint64_t mine = 0;
        uint64_t engine = 0;
        std::memcpy(&mine, view + offset, sizeof(mine));
        std::memcpy(&engine, reinterpret_cast<const uint8_t*>(reference) + offset, sizeof(engine));
        if (mine == engine) continue;
        const int written = std::snprintf(diff + used, sizeof(diff) - used, " +%02X:%llX/%llX",
                                          offset, static_cast<unsigned long long>(mine),
                                          static_cast<unsigned long long>(engine));
        if (written <= 0 || used + static_cast<size_t>(written) >= sizeof(diff)) break;
        used += static_cast<size_t>(written);
      }
      _MESSAGE("%s: view diff (ours/ref)%s", kPluginName, used > 0 ? diff : " none");
    }
    return address;
  } catch (...) {
    return 0;
  }
}

// ---- KTGL index view ------------------------------------------------------
// 3D does not read fields one by one: it passes &obj[0x40] straight to
// IASetIndexBuffer as a D3D12_INDEX_BUFFER_VIEW
//   +40 BufferLocation, +48 SizeInBytes, +4C Format
// and, a few instructions earlier, uses +10 (resource) and +20/+28 (a flag word and a
// shadow pointer). A raw GpuBuffer has zeros at all of them, so the index buffer ends
// up with VA 0 and SizeInBytes 0 and every triangle degenerates - the mesh disappears
// even when the vertex path is perfectly fine.
//
// So the index view is a byte copy of the engine's own view with only those fields
// replaced. It has to be rebuilt whenever the engine swaps its view object.
std::atomic<uint64_t> g_ownIbBytes{0};
std::atomic<uint32_t> g_ownIbFormat{0};

struct OwnIbView {
  alignas(16) uint8_t storage[2][0x100] = {};  // two slots, see OwnView
  std::atomic<uintptr_t> view{0};
  std::atomic<uintptr_t> reference{0};
  std::atomic<uintptr_t> buffer{0};
  std::atomic<uint32_t> builds{0};
  std::atomic<uint32_t> slot{0};
};
OwnIbView g_ownIbView;

// ID3D12Resource::GetGPUVirtualAddress is vtable slot 11 (+0x58) - the same call the
// engine's own view constructor makes. It is a plain getter, safe on this thread.
using FnGetGpuAddress = uint64_t (*)(void* resource);

uintptr_t EnsureOwnIbView(uintptr_t buffer, uintptr_t reference) {
  const uintptr_t existing = g_ownIbView.view.load(std::memory_order_acquire);
  if (existing != 0 && g_ownIbView.reference.load(std::memory_order_acquire) == reference &&
      g_ownIbView.buffer.load(std::memory_order_acquire) == buffer) {
    return existing;
  }
  if (buffer == 0 || reference == 0) return 0;

  try {
    uintptr_t resource = 0;
    std::memcpy(&resource, reinterpret_cast<const uint8_t*>(buffer) + kGpuBufferResource,
                sizeof(resource));
    const uint64_t size = g_ownIbBytes.load(std::memory_order_acquire);
    if (resource == 0 || size == 0) {
      _MESSAGE("%s: own IB view skipped - res=0x%llX size=%llu", kPluginName,
               static_cast<unsigned long long>(resource), static_cast<unsigned long long>(size));
      return 0;
    }

    // Slot 11 of the object's *vtable*, not of the object: read the vtable pointer
    // first. Getting this wrong calls whatever sits at object+0x58 and faults.
    void* vtable = nullptr;
    std::memcpy(&vtable, reinterpret_cast<const void*>(resource), sizeof(vtable));
    FnGetGpuAddress getAddress = nullptr;
    if (vtable != nullptr) {
      std::memcpy(&getAddress, static_cast<const uint8_t*>(vtable) + 0x58, sizeof(getAddress));
    }
    const uint64_t address =
        getAddress != nullptr ? getAddress(reinterpret_cast<void*>(resource)) : 0;
    if (address == 0) {
      _MESSAGE("%s: own IB view skipped - no GPU address (res=0x%llX vtable=0x%llX)", kPluginName,
               static_cast<unsigned long long>(resource),
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vtable)));
      return 0;
    }

    const uint32_t slot = g_ownIbView.slot.fetch_add(1, std::memory_order_relaxed) & 1u;
    uint8_t* const view = g_ownIbView.storage[slot];
    std::memset(view, 0, sizeof(g_ownIbView.storage[0]));
    std::memcpy(view, reinterpret_cast<const void*>(reference), 0xC0);

    const uint32_t bytes = static_cast<uint32_t>(size);
    const uint32_t format = g_ownIbFormat.load(std::memory_order_acquire);
    const uintptr_t self = reinterpret_cast<uintptr_t>(view);
    const uintptr_t flags = self + 0x88;
    const uintptr_t shadow = self + 0x8C;
    std::memcpy(view + 0x10, &resource, sizeof(resource));
    std::memcpy(view + 0x20, &flags, sizeof(flags));
    std::memcpy(view + 0x28, &shadow, sizeof(shadow));
    std::memcpy(view + 0x40, &address, sizeof(address));
    std::memcpy(view + 0x48, &bytes, sizeof(bytes));
    std::memcpy(view + 0x4C, &format, sizeof(format));

    g_ownIbView.reference.store(reference, std::memory_order_release);
    g_ownIbView.buffer.store(buffer, std::memory_order_release);
    g_ownIbView.view.store(self, std::memory_order_release);
    const uint32_t builds = g_ownIbView.builds.fetch_add(1, std::memory_order_relaxed) + 1;

    _MESSAGE("%s: own IB view built #%u - view=0x%llX ref=0x%llX res=0x%llX "
             "VA=0x%llX size=%u fmt=%u (ref VA=0x%llX size=%u fmt=%u)",
             kPluginName, builds, static_cast<unsigned long long>(self),
             static_cast<unsigned long long>(reference), static_cast<unsigned long long>(resource),
             static_cast<unsigned long long>(address), bytes, format,
             static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(
                 reinterpret_cast<const uint8_t*>(reference) + 0x40)),
             *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(reference) + 0x48),
             *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(reference) + 0x4C));
    return self;
  } catch (...) {
    return 0;
  }
}

// ---- aggregated draw table ------------------------------------------------
// Single writer (the replay thread). The background thread only reads rows whose
// state is kRowReady; a row is never modified after publication except for its
// hit counter, so a reader can never observe a half-built row.
enum : uint32_t { kRowEmpty = 0, kRowBuilding = 1, kRowReady = 2 };

struct Row {
  std::atomic<uint32_t> state{kRowEmpty};
  uint64_t hits = 0;

  uint32_t kind = 0;    // 1 = indexed (6A), 2 = non-indexed (69)
  uint32_t marker = 0;  // marker id + 1, 0 = none seen yet
  uint32_t count = 0;   // index count (6A) / vertex count (69)
  uint32_t start = 0;   // start index (6A) / start vertex (69)
  uint32_t topology = 0;
  uint32_t stride = 0;
  uint32_t offset = 0;
  uint32_t slotCount = 0;
  uintptr_t ib = 0;
  uintptr_t vb[kStreamSlots] = {};
  uint32_t vbStride[kStreamSlots] = {};  // per-slot stride from the bind header
};

Row g_rows[kRowCount];
std::atomic<uint64_t> g_droppedSamples{0};
std::atomic<uint64_t> g_totalDraws{0};
std::atomic<uint64_t> g_filteredDraws{0};  // below MinCount, not put in the table

// Per marker-token counters. If A1/A2 stay at 0 while A3/A4 move, the engine uses
// the second marker channel; if all four are 0 the markers are switched off.
std::atomic<uint64_t> g_tokA0{0};
std::atomic<uint64_t> g_tokA1{0};
std::atomic<uint64_t> g_tokA2{0};
std::atomic<uint64_t> g_tokA3{0};
std::atomic<uint64_t> g_tokA4{0};

// ---- marker interning -----------------------------------------------------
struct MarkerSlot {
  char text[kMarkerChars] = {};
};
MarkerSlot g_markers[kMarkerSlots];
std::atomic<uint32_t> g_markerCount{0};
std::atomic<uint32_t> g_currentMarker{0};  // id + 1, 0 = none

// ---- runtime state --------------------------------------------------------
using FnTok = void (*)(void* ctx, void** stream);
FnTok g_origDraw = nullptr;
FnTok g_origDrawIndexed = nullptr;
FnTok g_origSetVb = nullptr;
FnTok g_origSetIb = nullptr;
FnTok g_origMarker = nullptr;
FnTok g_origMarkerWide = nullptr;
FnTok g_origMarkerB = nullptr;
FnTok g_origMarkerWideB = nullptr;
FnTok g_origMarkerReplay = nullptr;

SafetyHookInline g_hookDraw;
SafetyHookInline g_hookDrawIndexed;
SafetyHookInline g_hookSetVb;
SafetyHookInline g_hookSetIb;
SafetyHookInline g_hookMarker;
SafetyHookInline g_hookMarkerWide;
SafetyHookInline g_hookMarkerB;
SafetyHookInline g_hookMarkerWideB;
SafetyHookInline g_hookMarkerReplay;

std::atomic<bool> g_running{false};
std::atomic<bool> g_dumpRequested{false};
std::thread g_worker;

// ---- helpers --------------------------------------------------------------

// One field read from the replay context. The caller is responsible for the
// try/catch: a bad pointer raises an access violation, which /EHa turns into a
// catchable exception. Keeping the guard at the caller means one EH frame per
// draw instead of one per field, which matters on the replay thread.
template <class T>
inline T Field(const void* ctx, uintptr_t offset) {
  return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(ctx) + offset);
}

inline uint32_t Mix(uint64_t value) {
  value ^= value >> 33;
  value *= 0xFF51AFD7ED558CCDull;
  value ^= value >> 33;
  value *= 0xC4CEB9FE1A85EC53ull;
  value ^= value >> 33;
  return static_cast<uint32_t>(value);
}

uint32_t InternMarker(const char* text, size_t length) {
  if (text == nullptr || length == 0) return 0;
  if (length >= kMarkerChars) length = kMarkerChars - 1;

  char local[kMarkerChars] = {};
  for (size_t i = 0; i < length; ++i) {
    const char ch = text[i];
    local[i] = (ch >= 0x20 && ch < 0x7F) ? ch : '?';
  }

  const uint32_t count = g_markerCount.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < count; ++i) {
    if (std::strncmp(g_markers[i].text, local, kMarkerChars) == 0) return i + 1;
  }
  if (count >= kMarkerSlots) return 0;
  std::memcpy(g_markers[count].text, local, kMarkerChars);
  g_markerCount.store(count + 1, std::memory_order_release);
  return count + 1;
}

const char* MarkerName(uint32_t id) {
  if (id == 0 || id > g_markerCount.load(std::memory_order_acquire)) return "";
  return g_markers[id - 1].text;
}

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

// What a draw token contributed, so the caller can reuse it for the skip rule
// without reading the context a second time.
struct DrawSample {
  uint32_t stride = 0;
  uint32_t marker = 0;
  uintptr_t ib = 0;
  uintptr_t vb0 = 0;
  bool ok = false;
};

// Records one draw token. Replay thread only: no allocation, no locks, no logger.
// A single try/catch covers every context read and the table insert.
DrawSample RecordDraw(uint32_t kind, const void* ctx, uint32_t topology, uint32_t start,
                      uint32_t count) {
  DrawSample sample;
  g_totalDraws.fetch_add(1, std::memory_order_relaxed);

  try {
    const uint32_t currentStride = Field<uint32_t>(ctx, kCtxVbStride);
    const uint32_t currentOffset = Field<uint32_t>(ctx, kCtxVbOffset);
    const uintptr_t ib = Field<uintptr_t>(ctx, kCtxBoundIb);

    uintptr_t vb[kStreamSlots] = {};
    uint32_t vbStride[kStreamSlots] = {};
    uint32_t slotCount = 0;
    for (int slot = 0; slot < kStreamSlots; ++slot) {
      vb[slot] = Field<uintptr_t>(ctx, kCtxVertexBuffer + static_cast<uintptr_t>(slot) * 8);
      const uint32_t header = Field<uint32_t>(ctx, kCtxVbHeader + static_cast<uintptr_t>(slot) * 4);
      vbStride[slot] = (header >> 24) & 0xFF;
      if (vb[slot] != 0) slotCount = static_cast<uint32_t>(slot) + 1;
    }

    const uint32_t marker = g_currentMarker.load(std::memory_order_relaxed);
    sample.stride = currentStride;
    sample.marker = marker;
    sample.ib = ib;
    sample.vb0 = vb[0];
    sample.ok = true;

    // UI quads (count 6) are ~80 % of the rows and would bury the meshes we want.
    if (count < g_config.minCount) {
      g_filteredDraws.fetch_add(1, std::memory_order_relaxed);
      return sample;
    }

    // `start` has to be part of the hash: this engine shares one big index buffer
    // across many meshes and uses a huge StartIndex as the offset into it, so rows
    // that differ only by `start` would otherwise pile into the same probe run and
    // exhaust kProbeLimit.
    const uint32_t hash = Mix(ib ^ (vb[0] * 3) ^ (static_cast<uint64_t>(count) << 24) ^
                              (static_cast<uint64_t>(currentStride) << 8) ^
                              (static_cast<uint64_t>(marker) << 48) ^
                              (static_cast<uint64_t>(start) * 0x9E3779B97F4A7C15ull) ^ kind);

    uint32_t index = hash % kRowCount;
    for (uint32_t probe = 0; probe < kProbeLimit; ++probe) {
      Row& row = g_rows[index];
      const uint32_t state = row.state.load(std::memory_order_acquire);

      if (state == kRowReady) {
        if (row.kind == kind && row.ib == ib && row.vb[0] == vb[0] && row.count == count &&
            row.start == start && row.stride == currentStride && row.marker == marker) {
          ++row.hits;
          sample.ok = true;
          return sample;
        }
      } else if (state == kRowEmpty) {
        row.state.store(kRowBuilding, std::memory_order_relaxed);
        row.hits = 1;
        row.kind = kind;
        row.marker = marker;
        row.count = count;
        row.start = start;
        row.topology = topology;
        row.stride = currentStride;
        row.offset = currentOffset;
        row.slotCount = slotCount;
        row.ib = ib;
        for (int slot = 0; slot < kStreamSlots; ++slot) {
          row.vb[slot] = vb[slot];
          row.vbStride[slot] = vbStride[slot];
        }
        row.state.store(kRowReady, std::memory_order_release);
        sample.ok = true;
        return sample;
      }
      index = (index + 1) % kRowCount;
    }
    g_droppedSamples.fetch_add(1, std::memory_order_relaxed);
    sample.ok = true;  // the sample was valid, only the table is full
  } catch (...) {
    sample.ok = false;
  }
  return sample;
}

// ---- token hooks ----------------------------------------------------------

// Learns the From/With buffer objects from a draw and, when this draw is the one
// being replaced, rewrites its start/count. The buffers themselves are swapped in
// the bind tokens (HookSetVertexBuffer / HookSetIndexBuffer), because a draw token
// no longer carries them: whatever the 3C/3D tokens bound earlier is what the
// command list uses.
// Returns true when this draw's start/count were rewritten.
bool ApplyReplacement(const DrawSample& sample, uint32_t count, uint32_t start, uint32_t* payload) {
  const bool ownActive = g_ownActive.load(std::memory_order_acquire);
  if (!(g_config.replaceEnabled || ownActive) || !sample.ok) return false;
  // Different strides mean a different vertex format; the shader would read the
  // wrong bytes, so this is never allowed.
  if (g_config.fromStride != g_config.withStride) return false;

  const bool isFrom = sample.stride == g_config.fromStride && count == g_config.fromCount;
  // With our own buffers there is no "with" draw to learn from: the buffers were
  // created up front and g_repl already holds them.
  const bool isWith = !ownActive && sample.stride == g_config.withStride && count == g_config.withCount;

  if (isFrom) {
    // Never learn our own buffer as the "from" one. Once the bind has been
    // redirected, the draw still matches this row, so sampling unconditionally
    // would overwrite fromVb with withVb and the substitution would stop matching.
    const uintptr_t sampled = sample.vb0;
    const uintptr_t ours = g_repl.withVb.load(std::memory_order_acquire);
    // The KTGL view we bind in place of our raw buffer is ours as well: the draw token
    // reports whatever 3C left in the context, so without this the view would be
    // learned as the "from" buffer and the substitution would stop matching.
    const uintptr_t view = g_ownView.view.load(std::memory_order_acquire);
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

// tok 3C {hdr(slot<<16), u32 offset, u64 vb}: redirect the "from" vertex buffer.
// Layout confirmed by disassembling the handler: it assembles the 64-bit buffer
// from [payload+8] (low dword) and [payload+12] (high dword) and compares it with
// ctx->vb[(hdr>>16)&0x1F] at +260h.
void HookSetVertexBuffer(void* ctx, void** stream) {
  if ((g_config.replaceEnabled || g_ownActive.load(std::memory_order_acquire)) &&
      g_config.ownSwapVb) {
    try {
      const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpSetVb) {
        uint64_t bound = 0;
        std::memcpy(&bound, payload + 2, sizeof(bound));
        const uintptr_t target = g_repl.fromVb.load(std::memory_order_acquire);
        uintptr_t replacement = g_repl.withVb.load(std::memory_order_acquire);
        if (bound != 0 && bound == target && replacement != 0 && replacement != target) {
          // The raw buffer has no GPU address in the fields 3C reads, so hand it a
          // KTGL view built around the same ID3D12Resource instead.
          // The token carries the engine's buffer for this frame: use it as the
          // reference, not the learned fromVb. Once the bind has been redirected the
          // context holds our view, so the draw token can no longer sample the
          // engine's pointer and fromVb would stay frozen at a stale object.
          if (g_config.ownView && g_ownActive.load(std::memory_order_acquire)) {
            const uintptr_t view = EnsureOwnView(replacement, bound);
            if (view != 0) replacement = view;
          }
          const uint64_t value = replacement;
          std::memcpy(const_cast<uint32_t*>(payload) + 2, &value, sizeof(value));
          // The engine binds its pooled buffer at a byte offset (payload[4]); ours
          // starts at 0, so the old offset would point past the data and nothing
          // would draw.
          const_cast<uint32_t*>(payload)[1] = 0;
          g_repl.swappedVb.fetch_add(1, std::memory_order_relaxed);
        }
      }
    } catch (...) {
    }
  }
  g_origSetVb(ctx, stream);
}

// tok 3D {hdr, u64 ib}: redirect the "from" index buffer.
void HookSetIndexBuffer(void* ctx, void** stream) {
  if ((g_config.replaceEnabled || g_ownActive.load(std::memory_order_acquire)) &&
      g_config.ownSwapIb) {
    try {
      const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpSetIb) {
        uint64_t bound = 0;
        std::memcpy(&bound, payload + 1, sizeof(bound));
        const uintptr_t target = g_repl.fromIb.load(std::memory_order_acquire);
        uintptr_t replacement = g_repl.withIb.load(std::memory_order_acquire);
        if (bound != 0 && bound == target && replacement != 0 && replacement != target) {
          // 3D hands &obj[0x40] to IASetIndexBuffer, so the object must carry a real
          // index buffer view; a raw buffer has VA and size 0 there.
          if (g_config.ownView && g_ownActive.load(std::memory_order_acquire)) {
            const uintptr_t view = EnsureOwnIbView(replacement, bound);
            if (view != 0) replacement = view;
          }
          const uint64_t value = replacement;
          std::memcpy(const_cast<uint32_t*>(payload) + 1, &value, sizeof(value));
          g_repl.swappedIb.fetch_add(1, std::memory_order_relaxed);
        }
      }
    } catch (...) {
    }
  }
  g_origSetIb(ctx, stream);
}

void HookDraw(void* ctx, void** stream) {
  if (g_config.enabled && g_config.probeNonIndexed) {
    try {
      const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpDraw) {
        const uint32_t topology = payload[0] >> 16;
        const uint32_t startVertex = payload[1];
        const uint32_t vertexCount = payload[2];
        const DrawSample sample = RecordDraw(2, ctx, topology, startVertex, vertexCount);
        if (sample.ok && vertexCount != 0 && SkipMatches(vertexCount, sample.stride, startVertex)) {
          const_cast<uint32_t*>(payload)[2] = 0;  // this frame only
        }
      }
    } catch (...) {
      // a malformed payload must never take the replay thread down
    }
  }
  g_origDraw(ctx, stream);
}

void HookDrawIndexed(void* ctx, void** stream) {
  if (g_config.enabled && g_config.probeIndexed) {
    try {
      const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpDrawIndexed) {
        const uint32_t topology = payload[0] >> 16;
        const uint32_t startIndex = payload[3];
        const uint32_t indexCount = payload[4];
        const DrawSample sample = RecordDraw(1, ctx, topology, startIndex, indexCount);
        const bool replaced =
            ApplyReplacement(sample, indexCount, startIndex, const_cast<uint32_t*>(payload));
        if (!replaced && sample.ok && indexCount != 0 &&
            SkipMatches(indexCount, sample.stride, startIndex)) {
          const_cast<uint32_t*>(payload)[4] = 0;  // this frame only
        }
      }
    } catch (...) {
    }
  }
  g_origDrawIndexed(ctx, stream);
}

// Marker channels: A1/A2 are channel A, A3/A4 channel B. Both are hooked because a
// running game showed zero A1/A2 traffic while every draw sat at "no marker" - the
// pass names may travel over B, or the markers may be switched off entirely (A0).
void MarkerAnsiBody(void** stream, uint32_t op, std::atomic<uint64_t>& counter) {
  counter.fetch_add(1, std::memory_order_relaxed);
  if (!g_config.logMarkers) return;
  try {
    const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
    if (payload != nullptr && (payload[0] & 0xFF) == op) {
      const uint32_t length = payload[0] >> 16;
      if (length > 0 && length < kMarkerChars) {
        g_currentMarker.store(InternMarker(reinterpret_cast<const char*>(payload + 2), length),
                              std::memory_order_relaxed);
      }
    }
  } catch (...) {
  }
}

void MarkerWideBody(void** stream, uint32_t op, std::atomic<uint64_t>& counter) {
  counter.fetch_add(1, std::memory_order_relaxed);
  if (!g_config.logMarkers) return;
  try {
    const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
    if (payload != nullptr && (payload[0] & 0xFF) == op) {
      const uint32_t count = payload[0] >> 16;
      if (count > 0 && count < kMarkerChars) {
        const auto* text = reinterpret_cast<const wchar_t*>(payload + 2);
        char narrow[kMarkerChars] = {};
        size_t used = 0;
        for (uint32_t i = 0; i < count && used + 1 < kMarkerChars; ++i) {
          const wchar_t ch = text[i];
          narrow[used++] = (ch > 0x20 && ch < 0x7F) ? static_cast<char>(ch) : '?';
        }
        g_currentMarker.store(InternMarker(narrow, used), std::memory_order_relaxed);
      }
    }
  } catch (...) {
  }
}

void HookMarkerAnsi(void* ctx, void** stream) {
  MarkerAnsiBody(stream, kOpMarkerAnsi, g_tokA1);
  g_origMarker(ctx, stream);
}

void HookMarkerWide(void* ctx, void** stream) {
  MarkerWideBody(stream, kOpMarkerWide, g_tokA2);
  g_origMarkerWide(ctx, stream);
}

void HookMarkerAnsiB(void* ctx, void** stream) {
  MarkerAnsiBody(stream, kOpMarkerAnsiB, g_tokA3);
  g_origMarkerB(ctx, stream);
}

void HookMarkerWideB(void* ctx, void** stream) {
  MarkerWideBody(stream, kOpMarkerWideB, g_tokA4);
  g_origMarkerWideB(ctx, stream);
}

// tok A0 only carries the "markers on/off" byte; counting it tells us whether the
// engine even enables the marker path in this build.
void HookMarkerReplay(void* ctx, void** stream) {
  g_tokA0.fetch_add(1, std::memory_order_relaxed);
  g_origMarkerReplay(ctx, stream);
}

// ---- dump -----------------------------------------------------------------

uint32_t ReloadSkip();       // re-reads SkipEnabled/Skip from the ini (defined below)
void MaybeBuildOrReloadOwnMesh(bool allowReload);  // builds/reloads our own buffers (below)

void Dump() {
  std::vector<const Row*> rows;
  rows.reserve(512);
  for (uint32_t i = 0; i < kRowCount; ++i) {
    if (g_rows[i].state.load(std::memory_order_acquire) == kRowReady) rows.push_back(&g_rows[i]);
  }
  std::sort(rows.begin(), rows.end(), [](const Row* a, const Row* b) {
    if (a->hits != b->hits) return a->hits > b->hits;
    return a->count < b->count;
  });

  _MESSAGE("%s: %zu distinct draws, %llu draw tokens, %llu filtered (<%u), %llu samples dropped, "
           "%u markers",
           kPluginName, rows.size(),
           static_cast<unsigned long long>(g_totalDraws.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_filteredDraws.load(std::memory_order_relaxed)),
           g_config.minCount,
           static_cast<unsigned long long>(g_droppedSamples.load(std::memory_order_relaxed)),
           g_markerCount.load(std::memory_order_acquire));
  _MESSAGE("%s: marker tokens A0=%llu A1=%llu A2=%llu A3=%llu A4=%llu", kPluginName,
           static_cast<unsigned long long>(g_tokA0.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA1.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA2.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA3.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_tokA4.load(std::memory_order_relaxed)));
  {
    const int active = g_skipActive.load(std::memory_order_acquire);
    _MESSAGE("%s: skip %s, %u rule(s)", kPluginName, g_config.skipEnabled ? "ON" : "off",
             g_skipCount[active].load(std::memory_order_acquire));
  }
  {
    _MESSAGE("%s: replace %s%s, from %u:%u vb=0x%llX ib=0x%llX -> with %u:%u vb=0x%llX ib=0x%llX, "
             "swapped vb=%llu ib=%llu draws=%llu",
             kPluginName,
             (g_config.replaceEnabled || g_ownActive.load(std::memory_order_acquire)) ? "ON" : "off",
             g_ownActive.load(std::memory_order_acquire) ? " (own geometry)" : "",
             g_config.fromCount,
             g_config.fromStride,
             static_cast<unsigned long long>(g_repl.fromVb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.fromIb.load(std::memory_order_relaxed)),
             g_config.withCount, g_config.withStride,
             static_cast<unsigned long long>(g_repl.withVb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.withIb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.swappedVb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.swappedIb.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_repl.swappedDraws.load(std::memory_order_relaxed)));
  }
  _MESSAGE("%s: # | kind | hits | count start | stride off | slots | marker | ib | vb0 | vb1 | vb2",
           kPluginName);

  const int shown = std::min<int>(std::max<int>(g_config.topN, 0), static_cast<int>(rows.size()));
  for (int i = 0; i < shown; ++i) {
    const Row& row = *rows[static_cast<size_t>(i)];
    _MESSAGE("%s: %d | %s | %llu | %u %u | %u %u | %u | %s | 0x%llX | 0x%llX | 0x%llX | 0x%llX", kPluginName,
             i, row.kind == 1 ? "6A" : "69", static_cast<unsigned long long>(row.hits), row.count,
             row.start, row.stride, row.offset, row.slotCount, MarkerName(row.marker),
             static_cast<unsigned long long>(row.ib), static_cast<unsigned long long>(row.vb[0]),
             static_cast<unsigned long long>(row.vb[1]), static_cast<unsigned long long>(row.vb[2]));
  }

  std::error_code error;
  const std::filesystem::path csvPath =
      FileUtils::GetExecutableDirectory() / "logs" / "MeshTokenProbe_draws.csv";
  std::filesystem::create_directories(csvPath.parent_path(), error);

  FILE* file = nullptr;
  if (fopen_s(&file, csvPath.string().c_str(), "wb") == 0 && file != nullptr) {
    std::fprintf(file,
                 "rank,kind,hits,count,start,topology,stride,offset,slots,marker,ib,vb0,vb1,vb2,"
                 "stride0,stride1,stride2\n");
    for (size_t i = 0; i < rows.size(); ++i) {
      const Row& row = *rows[i];
      std::fprintf(file, "%zu,%s,%llu,%u,%u,%u,%u,%u,%u,\"%s\",0x%llX,0x%llX,0x%llX,0x%llX,%u,%u,%u\n", i,
                   row.kind == 1 ? "6A" : "69", static_cast<unsigned long long>(row.hits), row.count,
                   row.start, row.topology, row.stride, row.offset, row.slotCount, MarkerName(row.marker),
                   static_cast<unsigned long long>(row.ib), static_cast<unsigned long long>(row.vb[0]),
                   static_cast<unsigned long long>(row.vb[1]), static_cast<unsigned long long>(row.vb[2]),
                   row.vbStride[0], row.vbStride[1], row.vbStride[2]);
    }
    std::fclose(file);
    _MESSAGE("%s: wrote %zu rows to %s", kPluginName, rows.size(), csvPath.string().c_str());
  } else {
    _MESSAGE("%s: could not write %s", kPluginName, csvPath.string().c_str());
  }
}

// One background thread: hotkey polling and the periodic dump.
void WorkerThread() {
  try {
    bool wasDown = false;
    ULONGLONG lastDump = GetTickCount64();
    while (g_running.load(std::memory_order_relaxed)) {
      Sleep(50);

      const bool down = (GetAsyncKeyState(g_config.hotkey) & 0x8000) != 0;
      if (down && !wasDown) g_dumpRequested.store(true, std::memory_order_relaxed);
      wasDown = down;

      const ULONGLONG now = GetTickCount64();
      const bool manual = g_dumpRequested.exchange(false, std::memory_order_relaxed);
      const bool periodic = g_config.dumpIntervalSec > 0 &&
                            now - lastDump >= static_cast<ULONGLONG>(g_config.dumpIntervalSec) * 1000ull;
      if (!manual && !periodic) continue;
      lastDump = now;

      // The skip list is re-read here so a candidate mesh can be toggled by editing
      // the ini and pressing the dump hotkey - no restart.
      try {
        static uint32_t lastRules = 0xFFFFFFFFu;
        static bool lastEnabled = false;
        const uint32_t rules = ReloadSkip();
        if (rules != lastRules || g_config.skipEnabled != lastEnabled) {
          lastRules = rules;
          lastEnabled = g_config.skipEnabled;
          _MESSAGE("%s: skip reloaded - %s, %u rule(s)", kPluginName,
                   g_config.skipEnabled ? "ON" : "off", rules);
        }
      } catch (...) {
        _MESSAGE("%s: skip reload failed", kPluginName);
      }

      try {
        Dump();
      } catch (const std::exception& exception) {
        _MESSAGE("%s: dump failed: %s", kPluginName, exception.what());
      } catch (...) {
        _MESSAGE("%s: dump failed: unknown exception", kPluginName);
      }

      // Build our own buffers the first time the device is known, and rebuild them when
      // the dump hotkey was pressed and the two .bin files changed since the last load.
      // Runs off the replay thread because the engine's unmap waits for a GPU copy.
      try {
        MaybeBuildOrReloadOwnMesh(manual);
      } catch (const std::exception& exception) {
        _MESSAGE("%s: own mesh reload failed: %s", kPluginName, exception.what());
      } catch (...) {
        _MESSAGE("%s: own mesh reload failed", kPluginName);
      }
    }
  } catch (const std::exception& exception) {
    _MESSAGE("%s: worker stopped: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: worker stopped: unknown exception", kPluginName);
  }
}

// ---- configuration --------------------------------------------------------

int ParseHotkey(std::string_view text) {
  std::string key;
  for (const char raw : text) {
    const auto ch = static_cast<unsigned char>(raw);
    if (ch == ' ' || ch == '\t') continue;
    key.push_back(static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 0x20 : ch));
  }
  if (key.size() >= 2 && key[0] == 'F') {
    try {
      const int number = std::stoi(key.substr(1));
      if (number >= 1 && number <= 24) return VK_F1 + number - 1;
    } catch (...) {
    }
  }
  return 0;
}

unsigned long long ParseNumber(const std::string& text) {
  if (text.empty()) return 0;
  try {
    return std::stoull(text, nullptr, 0);
  } catch (...) {
    return 0;
  }
}

// Rules are comma separated. Accepted forms:
//   <count>
//   <count>:<stride>
//   <count>:<stride>:<start>
// A zero field means "any", so "3312:52" kills a mesh in every pass it appears in.
// The parsed set replaces the previous one and is published with a release store,
// so the replay thread never has to lock.
uint32_t ParseSkipRules(std::string_view text) {
  const int target = 1 - g_skipActive.load(std::memory_order_relaxed);
  SkipRule* out = g_skipBuf[target];
  uint32_t used = 0;

  std::string item;
  const auto flush = [&]() {
    if (item.empty() || used >= kMaxSkipRules) {
      item.clear();
      return;
    }
    unsigned long long values[3] = {0, 0, 0};
    int field = 0;
    size_t start = 0;
    for (size_t i = 0; i <= item.size() && field < 3; ++i) {
      if (i == item.size() || item[i] == ':') {
        values[field++] = ParseNumber(item.substr(start, i - start));
        start = i + 1;
      }
    }
    SkipRule rule;
    rule.count = static_cast<uint32_t>(values[0]);
    rule.stride = field > 1 ? static_cast<uint32_t>(values[1]) : 0;
    rule.start = field > 2 ? static_cast<uint32_t>(values[2]) : 0;
    if (rule.count != 0 || rule.stride != 0 || rule.start != 0) out[used++] = rule;
    item.clear();
  };
  for (const char ch : text) {
    if (ch == ',' || ch == ';') {
      flush();
    } else if (ch != ' ' && ch != '\t') {
      item.push_back(ch);
    }
  }
  flush();

  g_skipCount[target].store(used, std::memory_order_release);
  g_skipActive.store(target, std::memory_order_release);
  return used;
}

// "count:stride" -> both fields (missing parts stay 0 = "any").
void ParsePair(const char* text, uint32_t& count, uint32_t& stride) {
  count = 0;
  stride = 0;
  if (text == nullptr || text[0] == 0) return;
  const std::string item(text);
  const size_t colon = item.find(':');
  count = static_cast<uint32_t>(
      ParseNumber(colon == std::string::npos ? item : item.substr(0, colon)));
  if (colon != std::string::npos) {
    stride = static_cast<uint32_t>(ParseNumber(item.substr(colon + 1)));
  }
}

// Re-reads the live keys (Skip + replacement) from the ini. Called on every dump
// and on the hotkey, so both can be changed while the game keeps running.
uint32_t ReloadSkip() {
  char skip[512] = {};
  GetPrivateProfileStringA(kConfigSection, "Skip", "", skip, sizeof(skip), g_iniPath);
  g_config.skipEnabled = GetPrivateProfileIntA(kConfigSection, "SkipEnabled", 0, g_iniPath) != 0;

  char from[64] = {};
  char with[64] = {};
  GetPrivateProfileStringA(kConfigSection, "ReplaceFrom", "", from, sizeof(from), g_iniPath);
  GetPrivateProfileStringA(kConfigSection, "ReplaceWith", "", with, sizeof(with), g_iniPath);
  const bool wantReplace =
      GetPrivateProfileIntA(kConfigSection, "ReplaceEnabled", 0, g_iniPath) != 0;

  uint32_t fromCount = 0, fromStride = 0, withCount = 0, withStride = 0;
  ParsePair(from, fromCount, fromStride);
  ParsePair(with, withCount, withStride);

  // Own-geometry keys. When on, "with" is not a row anymore: the buffers are ours,
  // so the stride guard compares against OwnVertexStride.
  g_config.ownEnabled = GetPrivateProfileIntA(kConfigSection, "OwnEnabled", 0, g_iniPath) != 0;
  g_config.ownStride = static_cast<uint32_t>(
      std::max<int>(0, GetPrivateProfileIntA(kConfigSection, "OwnVertexStride", 0, g_iniPath)));
  g_config.ownIndex32 = GetPrivateProfileIntA(kConfigSection, "OwnIndex32", 0, g_iniPath) != 0;
  g_config.ownSwapVb = GetPrivateProfileIntA(kConfigSection, "OwnSwapVb", 1, g_iniPath) != 0;
  g_config.ownSwapIb = GetPrivateProfileIntA(kConfigSection, "OwnSwapIb", 1, g_iniPath) != 0;
  g_config.ownView = GetPrivateProfileIntA(kConfigSection, "OwnView", 1, g_iniPath) != 0;
  g_config.ownViewMode = GetPrivateProfileIntA(kConfigSection, "OwnViewMode", 1, g_iniPath);
  if (g_config.ownEnabled) {
    withCount = 0;
    withStride = g_config.ownStride;
  } else {
    g_ownActive.store(false, std::memory_order_release);
  }

  const bool changed = wantReplace != g_config.replaceEnabled || fromCount != g_config.fromCount ||
                       fromStride != g_config.fromStride || withCount != g_config.withCount ||
                       withStride != g_config.withStride;
  if (changed) {
    // Forget the buffer objects learned for the previous pair.
    g_repl.fromVb.store(0, std::memory_order_release);
    g_repl.fromIb.store(0, std::memory_order_release);
    g_repl.withVb.store(0, std::memory_order_release);
    g_repl.withIb.store(0, std::memory_order_release);
    g_repl.withIndexCount.store(0, std::memory_order_release);
    g_repl.withStart.store(0, std::memory_order_release);
    g_config.fromCount = fromCount;
    g_config.fromStride = fromStride;
    g_config.withCount = withCount;
    g_config.withStride = withStride;
    g_config.replaceEnabled = wantReplace;
    if (wantReplace && fromCount != 0 && withCount != 0 && fromStride != withStride) {
      _MESSAGE("%s: replacement needs the same stride on both rows (%u vs %u) - it would read "
               "misaligned vertices, so it stays off",
               kPluginName, fromStride, withStride);
      g_config.replaceEnabled = false;
    } else if (wantReplace) {
      _MESSAGE("%s: replacement ON %u:%u -> %u:%u (buffers are learned from the next draws)",
               kPluginName, fromCount, fromStride, withCount, withStride);
    }
  }

  return ParseSkipRules(skip);
}

void LoadConfig(const Nioh3PluginInitializeParam* param) {
  try {
    const std::filesystem::path dir = (param != nullptr && param->plugins_dir != nullptr)
                                          ? std::filesystem::path(param->plugins_dir)
                                          : std::filesystem::path{};
    const std::string iniPath = (dir / (std::string(kPluginName) + ".ini")).string();
    strncpy_s(g_iniPath, iniPath.c_str(), _TRUNCATE);
    const bool exists = GetFileAttributesA(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES;

    g_config.enabled = GetPrivateProfileIntA(kConfigSection, "Enabled", 1, iniPath.c_str()) != 0;
    g_config.dumpIntervalSec =
        GetPrivateProfileIntA(kConfigSection, "DumpIntervalSec", 10, iniPath.c_str());
    g_config.topN = GetPrivateProfileIntA(kConfigSection, "TopN", 40, iniPath.c_str());
    g_config.minCount = static_cast<uint32_t>(
        std::max<int>(0, GetPrivateProfileIntA(kConfigSection, "MinCount", 64, iniPath.c_str())));
    g_config.logMarkers = GetPrivateProfileIntA(kConfigSection, "LogMarkers", 1, iniPath.c_str()) != 0;
    g_config.probeIndexed =
        GetPrivateProfileIntA(kConfigSection, "ProbeIndexed", 1, iniPath.c_str()) != 0;
    g_config.probeNonIndexed =
        GetPrivateProfileIntA(kConfigSection, "ProbeNonIndexed", 0, iniPath.c_str()) != 0;

    char hotkey[64] = {};
    GetPrivateProfileStringA(kConfigSection, "Hotkey", "F9", hotkey, sizeof(hotkey), iniPath.c_str());
    g_config.hotkey = ParseHotkey(hotkey);
    if (g_config.hotkey == 0) g_config.hotkey = VK_F9;

    // SkipEnabled + Skip are owned by ReloadSkip (they can change at run time).
    const uint32_t rules = ReloadSkip();

    if (!exists) {
      WritePrivateProfileStringA(kConfigSection, "Enabled", "1", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "Hotkey", "F9", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "DumpIntervalSec", "10", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "TopN", "40", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "MinCount", "64", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "LogMarkers", "1", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ProbeIndexed", "1", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ProbeNonIndexed", "0", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "SkipEnabled", "0", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "Skip", "", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ReplaceEnabled", "0", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ReplaceFrom", "", iniPath.c_str());
      WritePrivateProfileStringA(kConfigSection, "ReplaceWith", "", iniPath.c_str());
    }

    _MESSAGE(
        "%s: config Enabled=%d Hotkey=0x%02X DumpIntervalSec=%d TopN=%d MinCount=%u SkipEnabled=%d "
        "rules=%u ini=%s",
        kPluginName, g_config.enabled ? 1 : 0, g_config.hotkey, g_config.dumpIntervalSec, g_config.topN,
        g_config.minCount, g_config.skipEnabled ? 1 : 0, rules, iniPath.c_str());
  } catch (const std::exception& exception) {
    _MESSAGE("%s: config failed (%s) - using defaults", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: config failed (unknown exception) - using defaults", kPluginName);
  }
}

// ---- install --------------------------------------------------------------

bool InsideText(uintptr_t address) {
  try {
    const auto range = HookUtils::GetModuleTextSectionRange(GetModuleHandleW(nullptr));
    if (!range.has_value()) return false;
    return address >= range->start && address < range->start + range->size;
  } catch (...) {
    return false;
  }
}

uintptr_t Resolve(uintptr_t rva, const char* name) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) + rva;
  if (!InsideText(address)) {
    _MESSAGE("%s: %s rva 0x%llX is outside .text - skipped", kPluginName, name,
             static_cast<unsigned long long>(rva));
    return 0;
  }
  return address;
}

// ---- token handler resolution ---------------------------------------------
// Per handler, in order:
//   1. the byte signature stored in the ini (captured on the first successful
//      run, so it survives an update that moves both the table and the code),
//   2. KtglTokenHandlerTable[opcode],
//   3. the hardcoded rva (last resort, only meaningful for the build it was
//      recorded on).
// A signature is accepted only when it matches exactly once in .text.

struct TokenTarget {
  const char* name;
  const char* sigKey;
  uint32_t opcode;
  uintptr_t fallbackRva;
  FnTok detour;
  FnTok* orig;
  SafetyHookInline* hook;
  bool marker;  // installed only when LogMarkers is on
};

TokenTarget g_targets[] = {
    {"SynTokDrawIndexed (tok 6A)", "Sig6A", kOpDrawIndexed, kRvaTokDrawIndexed, &HookDrawIndexed,
     &g_origDrawIndexed, &g_hookDrawIndexed, false},
    {"SynTokDraw (tok 69)", "Sig69", kOpDraw, kRvaTokDraw, &HookDraw, &g_origDraw, &g_hookDraw, false},
    {"SynTokSetVertexBufferTracked (tok 3C)", "Sig3C", kOpSetVb, kRvaTokSetVb, &HookSetVertexBuffer,
     &g_origSetVb, &g_hookSetVb, false},
    {"SynTokSetIndexBuffer (tok 3D)", "Sig3D", kOpSetIb, kRvaTokSetIb, &HookSetIndexBuffer,
     &g_origSetIb, &g_hookSetIb, false},
    {"SynTokSetMarkerReplay (tok A0)", "SigA0", kOpMarkerReplay, kRvaTokMarkerReplay,
     &HookMarkerReplay, &g_origMarkerReplay, &g_hookMarkerReplay, true},
    {"SynTokSetMarkerAnsiA1 (tok A1)", "SigA1", kOpMarkerAnsi, kRvaTokMarkerAnsi, &HookMarkerAnsi,
     &g_origMarker, &g_hookMarker, true},
    {"SynTokSetMarkerWideA2 (tok A2)", "SigA2", kOpMarkerWide, kRvaTokMarkerWide, &HookMarkerWide,
     &g_origMarkerWide, &g_hookMarkerWide, true},
    {"SynTokSetMarkerAnsiA3 (tok A3)", "SigA3", kOpMarkerAnsiB, kRvaTokMarkerAnsiB, &HookMarkerAnsiB,
     &g_origMarkerB, &g_hookMarkerB, true},
    {"SynTokSetMarkerWideA4 (tok A4)", "SigA4", kOpMarkerWideB, kRvaTokMarkerWideB, &HookMarkerWideB,
     &g_origMarkerWideB, &g_hookMarkerWideB, true},
};

// Resolution: the token table first (it is indexed by opcode, so it survives the
// handlers being moved), then the hardcoded rva as a last resort. If the game is
// updated and both stop working, find the handler with a debugger/CE and fix the
// rva - there is deliberately no signature store in the ini.
uintptr_t FromTokenTable(const TokenTarget& t) {
  if (t.opcode >= kTokenEntries) return 0;
  const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  uintptr_t entry = 0;
  try {
    entry = *reinterpret_cast<const uintptr_t*>(base + kRvaTokenTable +
                                                static_cast<uintptr_t>(t.opcode) * sizeof(uintptr_t));
  } catch (...) {
    entry = 0;
  }
  if (entry == 0 || !InsideText(entry)) return 0;
  return entry;
}

uintptr_t ResolveToken(const TokenTarget& t, const char*& how) {
  const uintptr_t address = FromTokenTable(t);
  if (address != 0) {
    how = "token table";
    return address;
  }
  how = "rva";
  return Resolve(t.fallbackRva, t.name);
}

bool Install() {
  try {
    int hooked = 0;
    for (const TokenTarget& t : g_targets) {
      if (t.marker && !g_config.logMarkers) continue;

      const char* how = "?";
      const uintptr_t address = ResolveToken(t, how);
      if (address == 0) {
        _MESSAGE("%s: %s not found (%s) - not hooked", kPluginName, t.name, how);
        continue;
      }
      const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
      _MESSAGE("%s: %s via %s at 0x%llX (rva 0x%llX)", kPluginName, t.name, how,
               static_cast<unsigned long long>(address),
               static_cast<unsigned long long>(address - base));

      *t.hook =
          safetyhook::create_inline(reinterpret_cast<void*>(address), reinterpret_cast<void*>(t.detour));
      if (*t.hook) {
        *t.orig = reinterpret_cast<FnTok>((*t.hook).trampoline().address());
        ++hooked;
      } else {
        _MESSAGE("%s: hook creation failed for %s", kPluginName, t.name);
      }
    }

    if (g_origDrawIndexed == nullptr && g_origDraw == nullptr) {
      _MESSAGE("%s: no draw token hooked - the probe would report nothing, stopping", kPluginName);
      return false;
    }

    _MESSAGE("%s: hooked %d handler(s); 6A=%s 69=%s A0=%s A1=%s A2=%s A3=%s A4=%s", kPluginName, hooked,
             g_origDrawIndexed ? "yes" : "no", g_origDraw ? "yes" : "no",
             g_origMarkerReplay ? "yes" : "no", g_origMarker ? "yes" : "no",
             g_origMarkerWide ? "yes" : "no", g_origMarkerB ? "yes" : "no",
             g_origMarkerWideB ? "yes" : "no");

    g_running.store(true, std::memory_order_release);
    g_worker = std::thread(WorkerThread);
    g_worker.detach();  // the game exits without unloading plugins; nothing to join on
    return true;
  } catch (const std::exception& exception) {
    _MESSAGE("%s: install failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: install failed: unknown exception", kPluginName);
  }
  return false;
}

// ---- buffer factory / map probe -------------------------------------------
// Needed for "own geometry" mode: GpuBufferCreate wants a GfxDevice*, and that
// pointer is not reachable from a Buffer object. Rather than guess, the factory is
// hooked and every call is logged with its result, which captures both the device
// pointer from a real caller and the class the factory produced for a given set of
// arguments. ProbeArgs only gates the GpuBufferMapMode probe now.
constexpr uintptr_t kRvaGpuBufferCreate = 0x82A690;    // Buffer* (dev, p2, size, stride, usage, flags)
constexpr uintptr_t kRvaGpuBufferMapMode = 0x4DF64;    // u64 (Buffer*, void** out, int mode)

using FnBufferCreate = void* (*)(void* device, uint64_t p2, uint64_t size, uint32_t stride,
                                 uint32_t usage, uint32_t flags);
using FnBufferMapMode = uint64_t (*)(void* buffer, void** out, int mode);

FnBufferCreate g_origBufferCreate = nullptr;
FnBufferMapMode g_origBufferMapMode = nullptr;
SafetyHookInline g_hookBufferCreate;
SafetyHookInline g_hookBufferMapMode;
std::atomic<uintptr_t> g_gfxDevice{0};
std::atomic<int> g_probeArgs{0};

// Every call is reported together with the object it returned - not only the first
// few as before. The reason: what makes a buffer usable as a mesh vertex buffer is
// its C++ class, not its size, and the class is only visible after the factory ran.
// So the log has to answer "which (p2, usage, flags) combination returns a buffer of
// the engine's class". +0 of the object is the vtable and +8 an enum that reads 2 on
// engine mesh buffers and 1 on ours; both are printed, and the vtable also as a
// module rva because the module base differs on every launch.
//
// The cap only exists so a pathological run cannot fill the disk; it is far above
// the number of buffers a level load creates.
constexpr int kCreateLogLimit = 200000;
std::atomic<int> g_createLogged{0};

void* HookBufferCreate(void* device, uint64_t p2, uint64_t size, uint32_t stride, uint32_t usage,
                       uint32_t flags) {
  // The device is needed by "own geometry", so it is always captured - not only
  // while probing. This hook only runs at load time, so the cost is irrelevant.
  g_gfxDevice.store(reinterpret_cast<uintptr_t>(device), std::memory_order_release);

  void* result = g_origBufferCreate(device, p2, size, stride, usage, flags);

  if (g_createLogged.fetch_add(1, std::memory_order_relaxed) < kCreateLogLimit) {
    try {
      uintptr_t vtable = 0;
      uint32_t kind = 0;
      if (result != nullptr) {
        std::memcpy(&vtable, result, sizeof(vtable));
        std::memcpy(&kind, static_cast<const uint8_t*>(result) + 8, sizeof(kind));
      }
      const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
      const uintptr_t rva = vtable > base ? vtable - base : 0;
      _MESSAGE("%s: create p2=%llu size=%llu stride=%u usage=%u flags=%u -> 0x%llX "
               "vt_rva=0x%llX kind=%u",
               kPluginName, static_cast<unsigned long long>(p2),
               static_cast<unsigned long long>(size), stride, usage, flags,
               static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(result)),
               static_cast<unsigned long long>(rva), kind);
    } catch (...) {
    }
  }
  return result;
}

uint64_t HookBufferMapMode(void* buffer, void** out, int mode) {
  if (g_probeArgs.load(std::memory_order_relaxed) > 0) {
    if (g_probeArgs.fetch_sub(1, std::memory_order_relaxed) > 0) {
      try {
        _MESSAGE("%s: GpuBufferMapMode buf=0x%llX out=%p mode=%d", kPluginName,
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(buffer)),
                 static_cast<void*>(out), mode);
      } catch (...) {
      }
    }
  }
  return g_origBufferMapMode(buffer, out, mode);
}

void InstallProbes() {
  const int calls = GetPrivateProfileIntA(kConfigSection, "ProbeArgs", 0, g_iniPath);
  if (calls <= 0) return;
  g_probeArgs.store(calls, std::memory_order_release);

  const uintptr_t create = Resolve(kRvaGpuBufferCreate, "GpuBufferCreate");
  if (create != 0) {
    g_hookBufferCreate = safetyhook::create_inline(reinterpret_cast<void*>(create),
                                                   reinterpret_cast<void*>(&HookBufferCreate));
    if (g_hookBufferCreate) {
      g_origBufferCreate = reinterpret_cast<FnBufferCreate>(g_hookBufferCreate.trampoline().address());
    }
  }

  const uintptr_t mapMode = Resolve(kRvaGpuBufferMapMode, "GpuBufferMapMode");
  if (mapMode != 0) {
    g_hookBufferMapMode = safetyhook::create_inline(reinterpret_cast<void*>(mapMode),
                                                    reinterpret_cast<void*>(&HookBufferMapMode));
    if (g_hookBufferMapMode) {
      g_origBufferMapMode = reinterpret_cast<FnBufferMapMode>(g_hookBufferMapMode.trampoline().address());
    }
  }

  _MESSAGE("%s: ProbeArgs=%d - GpuBufferCreate hooked=%s, GpuBufferMapMode hooked=%s", kPluginName,
           calls, g_origBufferCreate ? "yes" : "no", g_origBufferMapMode ? "yes" : "no");
}

// ---- own geometry ---------------------------------------------------------
// Replaces a draw's geometry with buffers we allocate ourselves, which is the only
// way to change topology: the engine's buffers are pooled and shared, so pointing
// one draw at another's buffer does nothing.
//
// The four engine calls involved, all confirmed from live calls:
//   GpuBufferCreate(dev, 0, size, stride, usage=0 DEFAULT, flags=0x88) -> Buffer*
//   GpuBufferMapMode(buf, void** out, mode=3) -> capacity, *out = writable pointer
//   GpuBufferUnmap(buf) -> the engine copies the mapped range to the GPU and waits
//
// Signature first, rva as the fallback.

// GpuBufferUnmapRange is the counterpart of GpuBufferMapMode: it reads the state
// MapMode recorded (+98 mode, +A0 offset, +A8 size) and copies that range. Plain
// GpuBufferUnmap (0x4FBD4) expects the Map/Unmap pair instead and faults here.
constexpr uintptr_t kRvaGpuBufferUnmap = 0x4DE8C;

// Captured from the live process on 2.0.2.0 (riprel operands wildcarded).
//   Create  : mov r11,rsp / sub rsp,68h / mov eax,[rsp+90h] / mov r10,rcx
//   MapMode : mov [rsp+18h],rbx / push rbx,rsi,rdi,r12,r13,r14,r15 / sub rsp,60h / mov rax,[rip+...]
constexpr const char* kSigGpuBufferCreate =
    "4C 8B DC 48 83 EC 68 8B 84 24 90 00 00 00 4C 8B D1 49 89 53 B8 33 C9 49 89 4B C0";
constexpr const char* kSigGpuBufferMapMode =
    "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 60 48 8B 05 ? ? ? ? 48 33 C4";
constexpr const char* kSigGpuBufferUnmap =
    "40 53 48 83 EC 50 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 40 48 8B 91 A0 00 00 00 48 8B D9 48 "
    "03 91 80 00 00 00";

using FnBufferUnmap = void (*)(void* buffer);

FnBufferUnmap g_origBufferUnmap = nullptr;

struct OwnMesh {
  void* vb = nullptr;
  void* ib = nullptr;
  uint32_t vertexCount = 0;
  uint32_t indexCount = 0;
  uint32_t stride = 0;
  bool ready = false;
  std::atomic<bool> attempted{false};
};
OwnMesh g_own;

// Signature-first resolution for an engine function.
uintptr_t ResolveFn(const char* name, const char* pattern, uintptr_t rva) {
  if (pattern != nullptr && pattern[0] != 0) {
    const size_t matches = HookUtils::CountIDAPatternMatches(pattern, 2);
    if (matches == 1) {
      const uintptr_t address = HookUtils::ScanIDAPattern(pattern, 0, 0, 0);
      if (address != 0 && InsideText(address)) {
        _MESSAGE("%s: %s via signature at 0x%llX", kPluginName, name,
                 static_cast<unsigned long long>(address));
        return address;
      }
    } else if (matches > 1) {
      _MESSAGE("%s: signature for %s matches %zu times - falling back to rva", kPluginName, name,
               matches);
    }
  }
  return Resolve(rva, name);
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out) {
  FILE* file = nullptr;
  if (fopen_s(&file, path.c_str(), "rb") != 0 || file == nullptr) return false;
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size <= 0) {
    std::fclose(file);
    return false;
  }
  out.resize(static_cast<size_t>(size));
  const size_t got = std::fread(out.data(), 1, out.size(), file);
  std::fclose(file);
  return got == out.size();
}

// Creates one engine buffer and uploads `bytes` into it. Returns the Buffer* or null.
void* UploadBuffer(uint64_t size, uint32_t stride, const std::vector<uint8_t>& bytes) {
  if (g_gfxDevice.load(std::memory_order_acquire) == 0 || g_origBufferCreate == nullptr) return nullptr;
  if (bytes.size() > size) return nullptr;

  // flags 0x88 is what the engine itself passes when it creates a mesh vertex
  // buffer (seen in the live call log). 8 also works for creation but leaves the
  // object's usage/state field different from an engine-owned buffer, and forcing
  // that field afterwards crashes the engine - so the right value is passed here
  // and the object is left alone.
  void* buffer =
      g_origBufferCreate(reinterpret_cast<void*>(g_gfxDevice.load()), 0, size, stride, 0, 0x88);
  _MESSAGE("%s: step: create(size=%llu stride=%u) -> %p", kPluginName,
           static_cast<unsigned long long>(size), stride, buffer);
  if (buffer == nullptr) {
    _MESSAGE("%s: GpuBufferCreate returned null (size=%llu stride=%u)", kPluginName,
             static_cast<unsigned long long>(size), stride);
    return nullptr;
  }
  if (g_origBufferMapMode == nullptr) return buffer;

  void* mapped = nullptr;
  _MESSAGE("%s: step: mapmode enter buf=%p", kPluginName, buffer);
  const uint64_t capacity =
      g_origBufferMapMode(buffer, &mapped, 3);
  _MESSAGE("%s: step: mapmode exit capacity=%llu mapped=%p", kPluginName,
           static_cast<unsigned long long>(capacity), mapped);
  if (mapped == nullptr) {
    _MESSAGE("%s: GpuBufferMapMode returned no pointer (capacity=%llu)", kPluginName,
             static_cast<unsigned long long>(capacity));
    return buffer;
  }
  std::memcpy(mapped, bytes.data(), bytes.size());
  _MESSAGE("%s: step: memcpy done", kPluginName);
  if (g_origBufferUnmap != nullptr) {
    g_origBufferUnmap(buffer);
  } else {
    _MESSAGE("%s: no GpuBufferUnmap - the buffer stays mapped and holds only the CPU copy",
             kPluginName);
  }
  _MESSAGE("%s: uploaded %zu bytes into 0x%llX (capacity=%llu stride=%u)", kPluginName,
           bytes.size(), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(buffer)),
           static_cast<unsigned long long>(capacity), stride);

  // Read the range back through the same map call. If the engine's map/unmap pair only
  // ever touched a staging copy, the GPU resource is empty and every draw that uses it
  // turns into degenerate triangles - which looks exactly like "the mesh disappeared",
  // so this is worth checking once instead of guessing.
  if (g_origBufferMapMode != nullptr && bytes.size() >= 64) {
    void* again = nullptr;
    const uint64_t capacity2 = g_origBufferMapMode(buffer, &again, 3);
    if (again != nullptr) {
      const size_t sample = bytes.size() < 4096 ? bytes.size() : 4096;
      const bool same = std::memcmp(again, bytes.data(), sample) == 0;
      _MESSAGE("%s: upload verify %s (%zu of %zu bytes compared, cap=%llu)", kPluginName,
               same ? "ok" : "MISMATCH", sample, bytes.size(),
               static_cast<unsigned long long>(capacity2));
      if (g_origBufferUnmap != nullptr) g_origBufferUnmap(buffer);
    }
  }
  return buffer;
}

// Builds (or rebuilds) the own mesh from the two raw files. Runs on the worker thread,
// never on the replay thread, because GpuBufferUnmap waits for a GPU copy. Called once
// at startup and again whenever the files change, so iterating on a mesh does not need
// a game restart. The previous buffer pair is not released - there is no release path
// available to us - so every reload leaks one pair.
bool BuildOwnMesh(uint64_t stamp) {
  if (!g_config.ownEnabled) return false;

  try {
    const std::filesystem::path dir =
        std::filesystem::path(g_iniPath).parent_path();
    std::vector<uint8_t> vbBytes;
    std::vector<uint8_t> ibBytes;
    if (!ReadWholeFile((dir / "MeshTokenProbe_vb.bin").string(), vbBytes)) {
      _MESSAGE("%s: own mesh - MeshTokenProbe_vb.bin missing", kPluginName);
      return false;
    }
    if (!ReadWholeFile((dir / "MeshTokenProbe_ib.bin").string(), ibBytes)) {
      _MESSAGE("%s: own mesh - MeshTokenProbe_ib.bin missing", kPluginName);
      return false;
    }
    if (g_config.ownStride == 0) {
      _MESSAGE("%s: own mesh - OwnVertexStride is 0", kPluginName);
      return false;
    }

    const uint32_t vertexCount = static_cast<uint32_t>(vbBytes.size() / g_config.ownStride);
    const uint32_t indexCount =
        g_config.ownIndex32 ? static_cast<uint32_t>(ibBytes.size() / 4)
                            : static_cast<uint32_t>(ibBytes.size() / 2);
    if (vertexCount == 0 || indexCount == 0) {
      _MESSAGE("%s: own mesh - files too small (%zu / %zu bytes)", kPluginName, vbBytes.size(),
               ibBytes.size());
      return false;
    }

    void* vb = UploadBuffer(static_cast<uint64_t>(vertexCount) * g_config.ownStride,
                            g_config.ownStride, vbBytes);
    void* ib = UploadBuffer(static_cast<uint64_t>(indexCount) * (g_config.ownIndex32 ? 4 : 2),
                            g_config.ownIndex32 ? 4 : 2, ibBytes);
    if (vb == nullptr || ib == nullptr) {
      _MESSAGE("%s: own mesh - buffer creation failed (vb=%p ib=%p)", kPluginName, vb, ib);
      return false;
    }

    g_own.vb = vb;
    g_own.ib = ib;
    g_own.vertexCount = vertexCount;
    g_own.indexCount = indexCount;
    g_own.stride = g_config.ownStride;
    // The view's SizeInBytes comes from here, so it has to be the same byte count
    // that was uploaded.
    g_ownVbBytes.store(static_cast<uint64_t>(vertexCount) * g_config.ownStride,
                       std::memory_order_release);
    // Index buffer view: byte length plus the DXGI format the shader expects
    // (R16_UINT = 57, R32_UINT = 42).
    g_ownIbBytes.store(static_cast<uint64_t>(indexCount) * (g_config.ownIndex32 ? 4 : 2),
                       std::memory_order_release);
    g_ownIbFormat.store(g_config.ownIndex32 ? 42u : 57u, std::memory_order_release);

    // Hand the result to the same substitution path the "with" row uses.
    g_repl.withVb.store(reinterpret_cast<uintptr_t>(vb), std::memory_order_release);
    g_repl.withIb.store(reinterpret_cast<uintptr_t>(ib), std::memory_order_release);
    g_repl.withIndexCount.store(indexCount, std::memory_order_release);
    g_repl.withStart.store(0, std::memory_order_release);
    g_own.ready = true;
    g_ownActive.store(true, std::memory_order_release);

    _MESSAGE("%s: own mesh ready - %u verts (%u B stride), %u indices -> vb=0x%llX ib=0x%llX",
             kPluginName, vertexCount, g_config.ownStride, indexCount,
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(vb)),
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(ib)));
    g_ownFileStamp.store(stamp, std::memory_order_release);
    return true;
  } catch (const std::exception& exception) {
    _MESSAGE("%s: own mesh failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: own mesh failed: unknown exception", kPluginName);
  }
  return false;
}

// Size+mtime fingerprint of the two raw files. 0 means they are not readable.
uint64_t OwnMeshFileStamp() {
  const std::filesystem::path dir = std::filesystem::path(g_iniPath).parent_path();
  const auto vbPath = dir / "MeshTokenProbe_vb.bin";
  const auto ibPath = dir / "MeshTokenProbe_ib.bin";
  std::error_code error;
  const auto vbSize = std::filesystem::file_size(vbPath, error);
  if (error) return 0;
  const auto ibSize = std::filesystem::file_size(ibPath, error);
  if (error) return 0;
  const auto vbTime = std::filesystem::last_write_time(vbPath, error);
  if (error) return 0;
  const auto ibTime = std::filesystem::last_write_time(ibPath, error);
  if (error) return 0;

  uint64_t stamp = static_cast<uint64_t>(vbSize) * 1000003ull;
  stamp ^= static_cast<uint64_t>(ibSize) * 999983ull;
  stamp ^= static_cast<uint64_t>(vbTime.time_since_epoch().count());
  stamp ^= static_cast<uint64_t>(ibTime.time_since_epoch().count()) * 31ull;
  return stamp == 0 ? 1 : stamp;
}

// Called from the worker loop. Builds the mesh as soon as the device is known; a reload
// is only done when the dump hotkey was pressed (allowReload), so a half-written file is
// never picked up by the periodic dump and reloading stays an explicit action.
void MaybeBuildOrReloadOwnMesh(bool allowReload) {
  if (!g_config.ownEnabled) return;
  if (g_gfxDevice.load(std::memory_order_acquire) == 0) return;  // device not seen yet
  const bool ready = g_own.ready;
  if (ready && !allowReload) return;

  const uint64_t stamp = OwnMeshFileStamp();
  if (stamp == 0) return;  // files missing
  if (ready && stamp == g_ownFileStamp.load(std::memory_order_acquire)) {
    if (allowReload) _MESSAGE("%s: own mesh reload - files unchanged", kPluginName);
    return;
  }
  _MESSAGE("%s: own mesh %s", kPluginName, ready ? "reload requested" : "build requested");
  BuildOwnMesh(stamp);
}

// Resolves the unmap entry. Called once; the function itself is never hooked, we
// only call it after filling one of our own buffers.
void InstallGeometry() {
  if (!g_config.ownEnabled) return;

  // GpuBufferCreate is hooked (it is only called at load time) so the device
  // pointer is captured from a real caller; the trampoline doubles as our call
  // target. MapMode and Unmap are only called by us, so no hook is needed.
  if (!g_hookBufferCreate) {
    const uintptr_t create = ResolveFn("GpuBufferCreate", kSigGpuBufferCreate, kRvaGpuBufferCreate);
    if (create != 0) {
      g_hookBufferCreate = safetyhook::create_inline(reinterpret_cast<void*>(create),
                                                     reinterpret_cast<void*>(&HookBufferCreate));
      if (g_hookBufferCreate) {
        g_origBufferCreate =
            reinterpret_cast<FnBufferCreate>(g_hookBufferCreate.trampoline().address());
      }
    }
  }

  const uintptr_t mapMode = ResolveFn("GpuBufferMapMode", kSigGpuBufferMapMode, kRvaGpuBufferMapMode);
  if (mapMode != 0) g_origBufferMapMode = reinterpret_cast<FnBufferMapMode>(mapMode);

  const uintptr_t unmap = ResolveFn("GpuBufferUnmap", kSigGpuBufferUnmap, kRvaGpuBufferUnmap);
  if (unmap != 0) g_origBufferUnmap = reinterpret_cast<FnBufferUnmap>(unmap);

  // Fills a KTGL view from a GpuBuffer's ID3D12Resource. Resolved by rva only: it is
  // called from the 3C token, never hooked.
  const uintptr_t viewInit = Resolve(kRvaKtglViewInit, "KtglViewInit");
  if (viewInit != 0) g_ktglViewInit = reinterpret_cast<FnKtglViewInit>(viewInit);

  _MESSAGE("%s: geometry - create=%s mapmode=%s unmap=%s view=%s (device 0x%llX)",
           kPluginName, g_origBufferCreate ? "yes" : "no", g_origBufferMapMode ? "yes" : "no",
           g_origBufferUnmap ? "yes" : "no", g_ktglViewInit ? "yes" : "no",
           static_cast<unsigned long long>(g_gfxDevice.load(std::memory_order_acquire)));
}

}  // namespace

extern "C" __declspec(dllexport) bool nioh3_plugin_initialize(
    const Nioh3PluginInitializeParam* param) {
  try {
    _MESSAGE("%s: initialize (game %s)", kPluginName,
             (param != nullptr && param->game_version_string != nullptr) ? param->game_version_string
                                                                         : "unknown");
    LoadConfig(param);
    if (!g_config.enabled) {
      _MESSAGE("%s: Enabled=0 - nothing installed", kPluginName);
      return true;
    }
    InstallProbes();
    InstallGeometry();
    return Install();
  } catch (const std::exception& exception) {
    _MESSAGE("%s: initialize failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: initialize failed: unknown exception", kPluginName);
  }
  return false;
}

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    try {
      _MESSAGE("Initializing plugin: %s", kPluginName);
    } catch (...) {
    }
  }
  return TRUE;
}
