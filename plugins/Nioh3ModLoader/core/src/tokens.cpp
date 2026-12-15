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

// Signatures come first because they survive a rebuild that moves the handler; the token table
// and the rvas above are the fallbacks. Taken from the live process: the exe ships .text
// encrypted, so these bytes can not be read from the file. The two draw handlers differ by one
// byte (add rax, 0Ch versus 04h - 6A skips the topology word in the stream), which is what keeps
// their patterns apart.
constexpr const char* kSigTokDrawIndexed =
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 8B 02 4C 8B C2 48 8B D9 8B 10 "
    "48 83 C0 0C 49 89 00 C1 EA 10 8B 38 48 83 C0 04 49 89 00 8B 30";
constexpr const char* kSigTokDraw =
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 8B 02 4C 8B C2 48 8B D9 8B 10 "
    "48 83 C0 04 49 89 00 C1 EA 10 8B 38 48 83 C0 04 49 89 00 8B 30";
constexpr const char* kSigTokSetVb =
    "48 89 5C 24 18 55 56 57 41 56 41 57 48 83 EC 50 48 8B 05 ? ? ? ? 48 33 C4 "
    "48 89 44 24 40 48 8B 02 48 8B D9 8B 28 4C 8D 40 04 4C 89 02";
constexpr const char* kSigTokSetIb =
    "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 40 48 83 02 04 48 8B F9 "
    "48 8B 02 8B 58 04 44 8B 00 48 83 C0 08 48 C1 E3 20 49 0B D8 48 89 02 48 39 59 30";

// Opcode bytes as observed in the stream; a wrong function fails this test.
constexpr uint32_t kOpDraw = 0x69;
constexpr uint32_t kOpDrawIndexed = 0x6A;
constexpr uint32_t kOpSetVb = 0x3C;
constexpr uint32_t kOpSetIb = 0x3D;

using FnTok = void (*)(void* ctx, void** stream);
FnTok g_origDraw = nullptr;
FnTok g_origDrawIndexed = nullptr;
FnTok g_origSetVb = nullptr;
FnTok g_origSetIb = nullptr;

SafetyHookInline g_hookDraw;
SafetyHookInline g_hookDrawIndexed;
SafetyHookInline g_hookSetVb;
SafetyHookInline g_hookSetIb;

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
        const uint32_t startVertex = payload[1];
        const uint32_t vertexCount = payload[2];
        RecordDraw(2, ctx, startVertex, vertexCount);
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
  if (g_config.enabled && g_config.probeIndexed) {
    try {
      payload = reinterpret_cast<uint32_t*>(*stream);
      if (payload != nullptr && (payload[0] & 0xFF) == kOpDrawIndexed) {
        const uint32_t startIndex = payload[3];
        const uint32_t indexCount = payload[4];
        savedStart = startIndex;
        savedCount = indexCount;
        const DrawSample sample = RecordDraw(1, ctx, startIndex, indexCount);
        ArmDrawTextureCapture(sample, indexCount, startIndex);
        if (g_config.geometryKeyRouting) ArmGeometryKey(sample, indexCount, startIndex, ctx);
        ArmTextureOverrides(sample, indexCount, startIndex);
        if (g_config.textureTableRouting && HasArmedTextures()) ResetTableCandidate();
        ApplyModDraw(sample, indexCount, startIndex, payload, ctx);
        SkipSelectedDraw(sample, indexCount, startIndex, payload);
        SkipModDraws(sample, indexCount, startIndex, payload);
        payloadChanged = payload[3] != savedStart || payload[4] != savedCount;
      }
    } catch (...) {
    }
  }
  g_origDrawIndexed(ctx, stream);
  if (g_config.geometryKeyRouting) DisarmGeometryKey();
  DisarmTextureOverrides();
  // The token stream is the engine's recorded data: leave it exactly as it was, or a later
  // replay of the same token sees a rewritten pointer/count and the engine's "already bound"
  // fast path skips a bind that is no longer in effect (the weapon parts then cross-draw).
  if (payloadChanged) {
    payload[3] = savedStart;
    payload[4] = savedCount;
  }
  DisarmDrawTextureCapture();
}

// ---- resolution -----------------------------------------------------------

struct TokenTarget {
  const char* name;
  const char* pattern;
  uint32_t opcode;
  uintptr_t fallbackRva;
  FnTok detour;
  FnTok* orig;
  SafetyHookInline* hook;
};

TokenTarget g_targets[] = {
    {"SynTokDrawIndexed (tok 6A)", kSigTokDrawIndexed, kOpDrawIndexed, kRvaTokDrawIndexed,
     &HookDrawIndexed, &g_origDrawIndexed, &g_hookDrawIndexed},
    {"SynTokDraw (tok 69)", kSigTokDraw, kOpDraw, kRvaTokDraw, &HookDraw, &g_origDraw, &g_hookDraw},
    {"SynTokSetVertexBufferTracked (tok 3C)", kSigTokSetVb, kOpSetVb, kRvaTokSetVb,
     &HookSetVertexBuffer, &g_origSetVb, &g_hookSetVb},
    {"SynTokSetIndexBuffer (tok 3D)", kSigTokSetIb, kOpSetIb, kRvaTokSetIb, &HookSetIndexBuffer,
     &g_origSetIb, &g_hookSetIb},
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

uintptr_t ResolveToken(const TokenTarget& t, const char*& how, bool& usedSignature) {
  usedSignature = false;
  const uintptr_t bySignature = ResolveBySignature(t.name, t.pattern);
  if (bySignature != 0) {
    how = "signature";
    usedSignature = true;
    return bySignature;
  }
  const uintptr_t address = FromTokenTable(t);
  if (address != 0) {
    how = "token table";
    return address;
  }
  how = "rva";
  return ResolveGuarded(t.fallbackRva, t.name, t.pattern);
}

}  // namespace

bool InstallTokenHooks() {
  try {
    int hooked = 0;
    for (const TokenTarget& t : g_targets) {
      const char* how = "?";
      bool usedSignature = false;
      const uintptr_t address = ResolveToken(t, how, usedSignature);
      if (address == 0) {
        _MESSAGE("%s: %s not found (%s) - not hooked", kPluginName, t.name, how);
        continue;
      }
      const uintptr_t base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
      _MESSAGE("%s: %s via %s at 0x%llX (rva 0x%llX)", kPluginName, t.name, how,
               static_cast<unsigned long long>(address),
               static_cast<unsigned long long>(address - base));
      // Only when the pattern stopped matching: these are the bytes a new pattern is built from.
      if (!usedSignature) LogEntryBytes(t.name, address);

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

    _MESSAGE("%s: hooked %d handler(s); 6A=%s 69=%s 3C=%s 3D=%s", kPluginName, hooked,
             g_origDrawIndexed ? "yes" : "no", g_origDraw ? "yes" : "no",
             g_origSetVb ? "yes" : "no", g_origSetIb ? "yes" : "no");
    return true;
  } catch (const std::exception& exception) {
    _MESSAGE("%s: install failed: %s", kPluginName, exception.what());
  } catch (...) {
    _MESSAGE("%s: install failed: unknown exception", kPluginName);
  }
  return false;
}
