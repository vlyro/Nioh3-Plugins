#include "tokens.h"

#include <safetyhook.hpp>

#include "asset_index.h"
#include "config.h"
#include "d3d12_texture.h"
#include "draw_table.h"
#include "ktgl_views.h"
#include "mesh_mods.h"
#include "mesh_walk.h"
#include "replacement.h"
#include "texture_content.h"

namespace {

// ---- token handlers -------------------------------------------------------
// The canonical way to find a handler is the token table: a 185-entry pointer array
// indexed by the token opcode. It survives handler relocations, so it is tried first and
// the per-handler rva below is only the fallback.
constexpr uintptr_t kRvaTokenTable = 0x3C02220;
constexpr uint32_t kTokenEntries = 185;

// Fallback rvas, verified on game 2.0.2.0.
constexpr uintptr_t kRvaTokDraw = 0x6BE12C;           // tok 69  non-indexed draw
constexpr uintptr_t kRvaTokDrawIndexed = 0x1167D4;    // tok 6A  indexed draw
constexpr uintptr_t kRvaTokSetVb = 0x116260;          // tok 3C  vertex buffer bind
constexpr uintptr_t kRvaTokSetIb = 0x114A20;          // tok 3D  index buffer bind
constexpr uintptr_t kRvaTokMarkerAnsi = 0x2F0E318;    // tok A1  ASCII marker, channel A
constexpr uintptr_t kRvaTokMarkerWide = 0x2F0E39C;    // tok A2  UTF-16 marker, channel A
constexpr uintptr_t kRvaTokMarkerAnsiB = 0x2F0E4A4;   // tok A3  ASCII marker, channel B
constexpr uintptr_t kRvaTokMarkerWideB = 0x2F0E528;   // tok A4  UTF-16 marker, channel B
constexpr uintptr_t kRvaTokMarkerReplay = 0xA96D70;   // tok A0  "markers enabled" switch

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

void MarkerAnsiBody(void** stream, uint32_t op, std::atomic<uint64_t>& counter) {
  counter.fetch_add(1, std::memory_order_relaxed);
  if (!g_config.logMarkers) return;
  try {
    const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
    if (payload != nullptr && (payload[0] & 0xFF) == op) {
      const uint32_t length = payload[0] >> 16;
      if (length > 0 && length < kMarkerChars) {
        SetCurrentMarker(InternMarker(reinterpret_cast<const char*>(payload + 2), length));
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
        SetCurrentMarker(InternMarker(narrow, used));
      }
    }
  } catch (...) {
  }
}

// tok 3C {hdr(slot<<16), u32 offset, u64 vb}: redirect the "from" vertex buffer.
// Layout confirmed by disassembling the handler: it assembles the 64-bit buffer from
// [payload+8] (low dword) and [payload+12] (high dword) and compares it with
// ctx->vb[(hdr>>16)&0x1F] at +260h.
void HookSetVertexBuffer(void* ctx, void** stream) {
  // The replay context holds the command list; its CopyTextureRegion is where a texture's
  // uploaded bytes become visible (see texture_content.h). One atomic read after the first.
  try {
    ObserveCommandListForTextures(*reinterpret_cast<void**>(static_cast<uint8_t*>(ctx) +
                                                            kCtxCommandList));
    // Installed here rather than from the worker: the worker wakes every 10 s, and by then
    // a level's textures have already been uploaded, which is why only 17 of 509 were ever
    // hashed. The patch is an atomic slot write with the original published first, so it is
    // safe from this thread.
    if (g_config.textureContentHash) InstallTextureContentHook();
  } catch (...) {
  }
  bool meshModApplied = false;
  try {
    meshModApplied = ApplyMeshModVertexBinding(reinterpret_cast<uint32_t*>(*stream));
  } catch (...) {
  }
  if (!meshModApplied &&
      (g_config.replaceEnabled || g_ownActive.load(std::memory_order_acquire)) &&
      g_config.ownSwapVb) {
    try {
      const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpSetVb) {
        uint64_t bound = 0;
        std::memcpy(&bound, payload + 2, sizeof(bound));
        const uintptr_t target = g_repl.fromVb.load(std::memory_order_acquire);
        uintptr_t replacement = g_repl.withVb.load(std::memory_order_acquire);
        if (bound != 0 && bound == target && replacement != 0 && replacement != target) {
          // The raw buffer has no GPU address in the fields 3C reads, so hand it a KTGL
          // view built around the same ID3D12Resource instead.
          // The token carries the engine's buffer for this frame: use it as the
          // reference, not the learned fromVb. Once the bind has been redirected the
          // context holds our view, so the draw token can no longer sample the engine's
          // pointer and fromVb would stay frozen at a stale object.
          if (g_config.ownView && g_ownActive.load(std::memory_order_acquire)) {
            const uintptr_t view = EnsureOwnView(replacement, bound);
            if (view != 0) replacement = view;
          }
          const uint64_t value = replacement;
          std::memcpy(const_cast<uint32_t*>(payload) + 2, &value, sizeof(value));
          // The engine binds its pooled buffer at a byte offset (payload[1]); ours starts
          // at 0, so the old offset would point past the data and nothing would draw.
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
  bool meshModApplied = false;
  try {
    meshModApplied = ApplyMeshModIndexBinding(reinterpret_cast<uint32_t*>(*stream));
  } catch (...) {
  }
  if (!meshModApplied &&
      (g_config.replaceEnabled || g_ownActive.load(std::memory_order_acquire)) &&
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
        MeshWalkObserve(sample, vertexCount, startVertex);
        if (sample.ok && vertexCount != 0 && SkipMatches(vertexCount, sample.stride, startVertex)) {
          const_cast<uint32_t*>(payload)[2] = 0;  // this frame only
        }
        if (sample.ok && vertexCount != 0 && MeshWalkShouldHide(sample, vertexCount, startVertex)) {
          const_cast<uint32_t*>(payload)[2] = 0;
        }
      }
    } catch (...) {
      // a malformed payload must never take the replay thread down
    }
  }
  g_origDraw(ctx, stream);
}

void HookDrawIndexed(void* ctx, void** stream) {
  // A hotkey asks for a texture hash to be resolved; the engine's asset lookups must run
  // on this thread, so the request is serviced here.
  RunPendingAssetLookup();
  if (g_config.enabled && g_config.probeIndexed) {
    try {
      const uint32_t* payload = reinterpret_cast<const uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpDrawIndexed) {
        const uint32_t topology = payload[0] >> 16;
        const uint32_t startIndex = payload[3];
        const uint32_t indexCount = payload[4];
        const DrawSample sample = RecordDraw(1, ctx, topology, startIndex, indexCount);
        MeshWalkObserve(sample, indexCount, startIndex);
        const bool replaced =
            ApplyReplacement(sample, indexCount, startIndex, const_cast<uint32_t*>(payload));
        if (!replaced && sample.ok && indexCount != 0 &&
            SkipMatches(indexCount, sample.stride, startIndex)) {
          const_cast<uint32_t*>(payload)[4] = 0;  // this frame only
        }
        // The walk hides one candidate so the part it draws disappears: the only signal
        // that says "this is the mesh I want" without a debugger.
        if (!replaced && sample.ok && indexCount != 0 &&
            MeshWalkShouldHide(sample, indexCount, startIndex)) {
          const_cast<uint32_t*>(payload)[4] = 0;
        }
      }
    } catch (...) {
    }
  }
  g_origDrawIndexed(ctx, stream);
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

// tok A0 only carries the "markers on/off" byte; counting it tells us whether the engine
// even enables the marker path in this build.
void HookMarkerReplay(void* ctx, void** stream) {
  g_tokA0.fetch_add(1, std::memory_order_relaxed);
  g_origMarkerReplay(ctx, stream);
}

// ---- resolution -----------------------------------------------------------

struct TokenTarget {
  const char* name;
  uint32_t opcode;
  uintptr_t fallbackRva;
  FnTok detour;
  FnTok* orig;
  SafetyHookInline* hook;
  bool marker;  // installed only when LogMarkers is on
};

TokenTarget g_targets[] = {
    {"SynTokDrawIndexed (tok 6A)", kOpDrawIndexed, kRvaTokDrawIndexed, &HookDrawIndexed,
     &g_origDrawIndexed, &g_hookDrawIndexed, false},
    {"SynTokDraw (tok 69)", kOpDraw, kRvaTokDraw, &HookDraw, &g_origDraw, &g_hookDraw, false},
    {"SynTokSetVertexBufferTracked (tok 3C)", kOpSetVb, kRvaTokSetVb, &HookSetVertexBuffer,
     &g_origSetVb, &g_hookSetVb, false},
    {"SynTokSetIndexBuffer (tok 3D)", kOpSetIb, kRvaTokSetIb, &HookSetIndexBuffer, &g_origSetIb,
     &g_hookSetIb, false},
    {"SynTokSetMarkerReplay (tok A0)", kOpMarkerReplay, kRvaTokMarkerReplay, &HookMarkerReplay,
     &g_origMarkerReplay, &g_hookMarkerReplay, true},
    {"SynTokSetMarkerAnsiA1 (tok A1)", kOpMarkerAnsi, kRvaTokMarkerAnsi, &HookMarkerAnsi,
     &g_origMarker, &g_hookMarker, true},
    {"SynTokSetMarkerWideA2 (tok A2)", kOpMarkerWide, kRvaTokMarkerWide, &HookMarkerWide,
     &g_origMarkerWide, &g_hookMarkerWide, true},
    {"SynTokSetMarkerAnsiA3 (tok A3)", kOpMarkerAnsiB, kRvaTokMarkerAnsiB, &HookMarkerAnsiB,
     &g_origMarkerB, &g_hookMarkerB, true},
    {"SynTokSetMarkerWideA4 (tok A4)", kOpMarkerWideB, kRvaTokMarkerWideB, &HookMarkerWideB,
     &g_origMarkerWideB, &g_hookMarkerWideB, true},
};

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

}  // namespace

bool InstallTokenHooks() {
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
    return true;
  } catch (const std::exception& exception) {
    _MESSAGE("%s: install failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: install failed: unknown exception", kPluginName);
  }
  return false;
}
