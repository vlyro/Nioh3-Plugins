#include "resolver.h"

#include "bossrush.h"

#include <HookUtils.h>

#include <cstring>

namespace bossrush {
namespace {

int HexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

std::size_t ParsePattern(const char* pattern, unsigned char* bytes,
                         bool* fixed, std::size_t cap) {
  std::size_t n = 0;
  const char* p = pattern;
  while (*p && n < cap) {
    while (*p == ' ') ++p;
    if (!*p) break;
    if (p[0] == '?' && (p[1] == '?' || p[1] == ' ' || p[1] == '\0')) {
      fixed[n] = false;
      bytes[n] = 0;
      p += (p[1] == '?') ? 2 : 1;
    } else {
      const int hi = HexNibble(p[0]);
      const int lo = HexNibble(p[1]);
      if (hi < 0 || lo < 0) break;
      fixed[n] = true;
      bytes[n] = static_cast<unsigned char>((hi << 4) | lo);
      p += 2;
    }
    ++n;
  }
  return n;
}

}  // namespace

bool MatchIdaPatternAt(std::uintptr_t addr, const char* pattern) {
  unsigned char expected[256]{};
  bool fixed[256]{};
  const std::size_t len = ParsePattern(pattern, expected, fixed, 256);
  if (len == 0 || !IsRangeReadable(addr, len)) {
    return false;
  }
  unsigned char actual[256]{};
  std::memcpy(actual, reinterpret_cast<const void*>(addr), len);
  for (std::size_t i = 0; i < len; ++i) {
    if (fixed[i] && actual[i] != expected[i]) {
      return false;
    }
  }
  return true;
}

std::uintptr_t ResolveCodeAddress(const char* name, const char* pattern,
                                  std::uintptr_t fallbackRva, bool& ambiguous) {
  ambiguous = false;
  const std::size_t count = HookUtils::CountIDAPatternMatches(pattern, 2);
  if (count == 1) {
    return HookUtils::ScanIDAPattern(pattern);
  }
  if (count > 1) {
    ambiguous = true;
    Log("%s pattern is not unique (%zu+ matches); refusing to patch it", name,
        count);
    return 0;
  }

  const std::uintptr_t exeBase = g.exeBase.load(std::memory_order_acquire);
  if (exeBase == 0 || fallbackRva == 0) {
    return 0;
  }
  const std::uintptr_t candidate = exeBase + fallbackRva;
  if (MatchIdaPatternAt(candidate, pattern)) {
    Log("%s: AOB miss, using RVA fallback 0x%llX (entry bytes verified)",
        name, static_cast<unsigned long long>(fallbackRva));
    return candidate;
  }

  unsigned char actual[16]{};
  std::string hex;
  if (IsRangeReadable(candidate, sizeof(actual))) {
    std::memcpy(actual, reinterpret_cast<const void*>(candidate), sizeof(actual));
    char part[4]{};
    for (unsigned char b : actual) {
      std::snprintf(part, sizeof(part), "%02X ", b);
      hex += part;
    }
  } else {
    hex = "unreadable";
  }
  static std::int64_t lastFailLogMs = 0;
  const std::int64_t now = NowSteadyMs();
  if (now - lastFailLogMs >= 15000) {
    Log("%s: AOB miss and RVA fallback 0x%llX entry mismatch: %s", name,
        static_cast<unsigned long long>(fallbackRva), hex.c_str());
    lastFailLogMs = now;
  }
  return 0;
}

}  // namespace bossrush
