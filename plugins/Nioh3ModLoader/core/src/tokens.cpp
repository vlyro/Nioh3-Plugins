#include "tokens.h"

#include <safetyhook.hpp>

#include "config.h"
#include "d3d12_texture.h"
#include "descriptor_probe.h"
#include "draw_selection.h"
#include "draw_table.h"
#include "mod_loader.h"
#include "ktgl_views.h"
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
  return;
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
  return;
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
  try {
    ApplyModVertexBinding(reinterpret_cast<uint32_t*>(*stream));
  } catch (...) {
  }
  g_origSetVb(ctx, stream);
}

// tok 3D {hdr, u64 ib}: redirect the "from" index buffer.
void HookSetIndexBuffer(void* ctx, void** stream) {
  try {
    ApplyModIndexBinding(reinterpret_cast<uint32_t*>(*stream));
  } catch (...) {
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
        RecordDraw(2, ctx, topology, startVertex, vertexCount);
      }
    } catch (...) {
      // a malformed payload must never take the replay thread down
    }
  }
  g_origDraw(ctx, stream);
}

void HookDrawIndexed(void* ctx, void** stream) {
  try {
    void* commandList = nullptr;
    std::memcpy(&commandList, static_cast<const uint8_t*>(ctx) + kCtxCommandList,
                sizeof(commandList));
    ObserveDrawBindingCommandList(commandList);
  } catch (...) {
  }
  uint32_t* payload = nullptr;
  uint32_t savedStart = 0;
  uint32_t savedCount = 0;
  bool payloadChanged = false;
  bool modApplied = false;
  DrawSample appliedSample;
  if (g_config.enabled && g_config.probeIndexed) {
    try {
      payload = reinterpret_cast<uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpDrawIndexed) {
        const uint32_t topology = payload[0] >> 16;
        const uint32_t startIndex = payload[3];
        const uint32_t indexCount = payload[4];
        savedStart = startIndex;
        savedCount = indexCount;
        const DrawSample sample = RecordDraw(1, ctx, topology, startIndex, indexCount);
        ArmDrawTextureCapture(sample, indexCount, startIndex);
        ArmTextureOverrides(sample, indexCount, startIndex);
        modApplied = ApplyModDraw(sample, indexCount, startIndex, payload, ctx);
        if (modApplied) appliedSample = sample;
        SkipSelectedDraw(sample, indexCount, startIndex, payload);
        SkipModDraws(sample, indexCount, startIndex, payload);
        payloadChanged = payload[3] != savedStart || payload[4] != savedCount;
      }
    } catch (...) {
    }
  }
  g_origDrawIndexed(ctx, stream);
  // The token stream is the engine's recorded data: leave it exactly as it was, or a later
  // replay of the same token sees a rewritten pointer/count and the engine's "already bound"
  // fast path skips a bind that is no longer in effect (the weapon parts then cross-draw).
  if (payloadChanged) {
    payload[3] = savedStart;
    payload[4] = savedCount;
  }
  if (modApplied) {
    try {
      RestoreModDrawBinding(ctx, appliedSample);
    } catch (...) {
    }
  }
  DisarmDrawTextureCapture();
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
      if (t.marker) continue;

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
