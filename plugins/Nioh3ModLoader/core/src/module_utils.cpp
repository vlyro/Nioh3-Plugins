// Address resolution for the plugin.
//
// Everything the plugin calls or hooks lives at a fixed rva from the game module,
// resolved once at initialize. Two rules keep that honest:
//   * an address is only accepted when it lies inside .text, so a moved rva fails
//     loudly instead of pointing into data;
//   * a byte signature is preferred where one exists (see ResolveFn), because a
//     signature survives a rebuild that shifts the function.
#include "plugin.h"

#include <HookUtils.h>

#include <cstdio>

extern char g_iniPath[MAX_PATH];

std::filesystem::path PluginDirectory() {
  return std::filesystem::path(g_iniPath).parent_path();
}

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

// True when the IDA-style pattern matches at exactly this address. `?` (or `??`) is one wildcard
// byte, everything else is hex. Compiled at runtime rather than with a regex because it runs once.
bool PatternMatchesAt(uintptr_t address, const char* pattern) {
  if (address == 0 || pattern == nullptr || pattern[0] == 0) return false;
  const auto hex = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  try {
    const auto* bytes = reinterpret_cast<const uint8_t*>(address);
    const char* cursor = pattern;
    size_t index = 0;
    while (*cursor != 0) {
      while (*cursor == ' ') ++cursor;
      if (*cursor == 0) break;
      if (*cursor == '?') {
        while (*cursor == '?') ++cursor;
        ++index;
        continue;
      }
      const int high = hex(cursor[0]);
      const int low = hex(cursor[1]);
      if (high < 0 || low < 0) return false;  // malformed pattern: never report a match
      if (bytes[index] != static_cast<uint8_t>((high << 4) | low)) return false;
      cursor += 2;
      ++index;
    }
    return index > 0;
  } catch (...) {
    return false;
  }
}

// Resolve by rva, but only accept the address when the function still carries the bytes the
// signature starts with. A moved rva almost always lands inside .text - pointing at whatever
// function took that spot - and calling or hooking that is far worse than not resolving at all.
uintptr_t ResolveGuarded(uintptr_t rva, const char* name, const char* pattern) {
  const uintptr_t address = Resolve(rva, name);
  if (address == 0) return 0;
  if (pattern != nullptr && pattern[0] != 0 && !PatternMatchesAt(address, pattern)) {
    _MESSAGE("%s: %s at 0x%llX (rva 0x%llX) no longer matches its signature - skipped", kPluginName,
             name, static_cast<unsigned long long>(address),
             static_cast<unsigned long long>(rva));
    return 0;
  }
  return address;
}

// A pattern that is not unique is never used: it would point at a different copy of the function,
// and hooking a copy that nothing calls looks exactly like a hook that stopped working. Callers
// treat 0 as "no answer" and fall back to their own table or rva.
uintptr_t ResolveBySignature(const char* name, const char* pattern) {
  if (pattern == nullptr || pattern[0] == 0) return 0;
  const size_t matches = HookUtils::CountIDAPatternMatches(pattern, 2);
  if (matches != 1) {
    if (matches > 1) {
      _MESSAGE("%s: signature for %s matches %zu times - ignored", kPluginName, name, matches);
    }
    return 0;
  }
  const uintptr_t address = HookUtils::ScanIDAPattern(pattern, 0, 0, 0);
  if (address == 0 || !InsideText(address)) return 0;
  return address;
}

uintptr_t ResolveFn(const char* name, const char* pattern, uintptr_t rva) {
  const uintptr_t bySignature = ResolveBySignature(name, pattern);
  if (bySignature != 0) {
    _MESSAGE("%s: %s via signature at 0x%llX", kPluginName, name,
             static_cast<unsigned long long>(bySignature));
    return bySignature;
  }
  if (rva == 0) return 0;  // no fallback: base+0 points at the headers, not at code
  const uintptr_t guarded = ResolveGuarded(rva, name, pattern);
  if (guarded != 0) LogEntryBytes(name, guarded);
  return guarded;
}

// Logs the first bytes of a resolved function. Called only when the signature stopped matching, so
// a game update prints exactly what is needed to write the new pattern and nothing in between.
//
// A pattern can only be taken from the live process: the exe ships with .text encrypted on disk,
// so reading the file gives noise. It also has to be taken before the hook goes in, because the
// detour overwrites the entry - hence the call sites sit in front of create_inline.
void LogEntryBytes(const char* name, uintptr_t address) {
  if (address == 0) return;
  try {
    const auto* bytes = reinterpret_cast<const uint8_t*>(address);
    char text[3 * 32] = {};
    size_t used = 0;
    for (int i = 0; i < 32; ++i) {
      used += static_cast<size_t>(
          std::snprintf(text + used, sizeof(text) - used, "%02X ", bytes[i]));
      if (used >= sizeof(text) - 4) break;
    }
    _MESSAGE("%s: %s entry bytes: %s", kPluginName, name, text);
  } catch (...) {
  }
}
