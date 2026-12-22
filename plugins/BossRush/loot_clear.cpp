#include "loot_clear.h"

#define NOMINMAX
#include <Windows.h>

#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace bossrush_loot {
namespace {

LogFn g_log = nullptr;

void LogMsg(const char* fmt, ...) {
  if (g_log == nullptr) {
    return;
  }
  char buf[512]{};
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  g_log("loot_clear: %s", buf);
}

struct Iter {
  uint64_t cur;
  uint64_t sent;
  uint64_t bucket;
  uint64_t bucketEnd;
};

using GetFn = void(__fastcall*)(Iter*);
using BindFn = Iter*(__fastcall*)(Iter*, uint64_t, uint64_t);
using NextFn = void(__fastcall*)(Iter*);
using KillFn = void(__fastcall*)(void*, void*);

template <typename T>
bool SafeReadVal(uint64_t addr, T& out) {
  if (addr == 0) {
    return false;
  }
  MEMORY_BASIC_INFORMATION mbi{};
  if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) {
    return false;
  }
  if (mbi.State != MEM_COMMIT ||
      (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
    return false;
  }
  memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
  return true;
}

struct Pat {
  const uint8_t* b;
  const uint8_t* m;
  size_t n;
};

bool MatchAt(const uint8_t* p, const Pat& pt) {
  for (size_t i = 0; i < pt.n; ++i) {
    const bool fixed = pt.m == nullptr || pt.m[i] != 0;
    if (fixed && p[i] != pt.b[i]) {
      return false;
    }
  }
  return true;
}

int Scan(const Pat& pt, const uint8_t** hit, int cap) {
  const HMODULE game = GetModuleHandleW(L"Nioh3.exe");
  if (!game || cap <= 0) {
    return -1;
  }
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(game);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
      reinterpret_cast<const uint8_t*>(game) + dos->e_lfanew);
  const auto* sh = IMAGE_FIRST_SECTION(nt);
  int n = 0;
  for (int i = 0; i < nt->FileHeader.NumberOfSections && n < cap; ++i) {
    if (!(sh[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) {
      continue;
    }
    const auto* lo =
        reinterpret_cast<const uint8_t*>(game) + sh[i].VirtualAddress;
    const auto* hi = lo + sh[i].Misc.VirtualSize;
    if (hi < lo + pt.n) {
      continue;
    }
    for (const uint8_t* cur = lo; cur + pt.n <= hi && n < cap;) {
      const void* f =
          memchr(cur, pt.b[0], static_cast<size_t>(hi - cur) - pt.n + 1);
      if (!f) {
        break;
      }
      cur = static_cast<const uint8_t*>(f);
      if (MatchAt(cur, pt)) {
        hit[n++] = cur;
      }
      ++cur;
    }
  }
  return n;
}

// Drop-list head getter; RIP-relative disp32 at +10, instruction end at +14.
const uint8_t kGetB[] = {
    0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0xD1, 0x48, 0x8B, 0x0D, 0, 0, 0, 0, 0xE8,
    0, 0, 0, 0, 0x48, 0x8B, 0xC2, 0x48, 0x83, 0xC4, 0x28, 0xC3};
constexpr auto kGetM = [] {
  std::array<uint8_t, sizeof(kGetB)> m{};
  for (size_t i = 0; i < m.size(); ++i) m[i] = 1;
  for (size_t i = 10; i <= 13; ++i) m[i] = 0;
  for (size_t i = 15; i <= 18; ++i) m[i] = 0;
  return m;
}();

const uint8_t kBindB[] = {
    0x48, 0x83, 0x21, 0x00, 0x48, 0x83, 0x61, 0x08, 0x00, 0x48, 0x89, 0x51, 0x10,
    0x4C, 0x89, 0x41, 0x18, 0x49, 0x3B, 0xD0, 0x74, 0x06, 0x48, 0x8B, 0x02, 0x48,
    0x89, 0x01, 0x48, 0x8B, 0xC1, 0xC3};

const uint8_t kNextB[] = {
    0x48, 0x8B, 0x01, 0x45, 0x33, 0xC0, 0x48, 0x8B, 0x10, 0x48, 0x89, 0x11, 0x48,
    0x8B, 0x41, 0x08, 0x48, 0x3B, 0xD0, 0x74, 0x01, 0xC3, 0x48, 0x8B, 0x51, 0x10,
    0x48, 0x83, 0xC2, 0x10, 0x48, 0x89, 0x51, 0x10, 0x48, 0x3B, 0x51, 0x18, 0x74,
    0x0F, 0x48, 0x8B, 0x12, 0x49, 0x8B, 0xC0, 0x48, 0x89, 0x11, 0x4C, 0x89, 0x41,
    0x08, 0xEB, 0xD9, 0x4C, 0x89, 0x41, 0x08, 0x4C, 0x89, 0x01, 0xC3};

const uint8_t kKillB[] = {
    0x48, 0x85, 0xD2, 0x0F, 0x84, 0, 0, 0, 0, 0x53, 0x57, 0x48, 0x83, 0xEC, 0x28,
    0x44, 0x8B, 0x02, 0x48, 0x8B, 0xDA, 0x41, 0x83, 0xE0, 0xF0, 0x48, 0x89, 0x6C,
    0x24, 0x40, 0x41, 0xC1, 0xE0, 0x0C, 0x48, 0x8B, 0xF9, 0x44, 0x0B, 0x42, 0x04,
    0x48, 0x81, 0xC2, 0xE0, 0x00, 0x00, 0x00};
constexpr auto kKillM = [] {
  std::array<uint8_t, sizeof(kKillB)> m{};
  for (size_t i = 0; i < m.size(); ++i) m[i] = 1;
  for (size_t i = 5; i <= 8; ++i) m[i] = 0;
  return m;
}();

int RcxGlobalsBeforeCall(const uint8_t* target, uint64_t* out, int cap) {
  const HMODULE game = GetModuleHandleW(L"Nioh3.exe");
  if (!game || cap <= 0) {
    return 0;
  }
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(game);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
      reinterpret_cast<const uint8_t*>(game) + dos->e_lfanew);
  const auto* sh = IMAGE_FIRST_SECTION(nt);
  int n = 0;
  for (int i = 0; i < nt->FileHeader.NumberOfSections && n < cap; ++i) {
    if (!(sh[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) {
      continue;
    }
    const auto* lo =
        reinterpret_cast<const uint8_t*>(game) + sh[i].VirtualAddress;
    const auto* hi = lo + sh[i].Misc.VirtualSize;
    for (const uint8_t* cur = lo + 7; cur + 5 <= hi && n < cap;) {
      const void* f = memchr(cur, 0xE8, static_cast<size_t>(hi - cur) - 4);
      if (!f) {
        break;
      }
      cur = static_cast<const uint8_t*>(f);
      int32_t rel = 0;
      memcpy(&rel, cur + 1, 4);
      if (cur + 5 + rel == target && cur[-7] == 0x48 && cur[-6] == 0x8B &&
          cur[-5] == 0x0D) {
        int32_t d = 0;
        memcpy(&d, cur - 4, 4);
        out[n++] = reinterpret_cast<uint64_t>(cur) + d;
      }
      ++cur;
    }
  }
  return n;
}

struct Fns {
  GetFn get = nullptr;
  BindFn bind = nullptr;
  NextFn next = nullptr;
  KillFn kill = nullptr;
  uint64_t mgrSlot = 0;
  bool ok = false;
};

Fns g_fns;
bool g_initAttempted = false;

int ClearOnce(const Fns& f, void* mgr) {
  Iter raw{};
  f.get(&raw);
  Iter it{};
  f.bind(&it, raw.cur, raw.sent);
  void* objs[64];
  int n = 0;
  for (int steps = 0; it.cur && steps < 512; ++steps) {
    const uint64_t p = it.cur;
    f.next(&it);
    uint32_t ty = 0;
    if (!SafeReadVal(p - 0xE0, ty) || (ty & 0xFFFFFFF0u) != 0x10u) {
      continue;
    }
    if (n < 64) {
      objs[n++] = reinterpret_cast<void*>(p - 0xE0);
    }
  }
  int killed = 0;
  for (int i = 0; i < n; ++i) {
    uint32_t ty = 0;
    if (!SafeReadVal(reinterpret_cast<uint64_t>(objs[i]), ty) ||
        (ty & 0xFFFFFFF0u) != 0x10u) {
      continue;
    }
    f.kill(mgr, objs[i]);
    ++killed;
  }
  return killed;
}

}  // namespace

void SetLogger(LogFn fn) {
  g_log = fn;
}

bool Init() {
  if (g_initAttempted) {
    return g_fns.ok;
  }
  g_initAttempted = true;

  Fns f;
  const uint8_t* hit[8] = {};

  const Pat kill{kKillB, kKillM.data(), sizeof kKillB};
  const int nk = Scan(kill, hit, 8);
  if (nk != 1) {
    LogMsg("remove pattern matched %d times (want 1), disabled", nk);
    return false;
  }
  f.kill = reinterpret_cast<KillFn>(const_cast<uint8_t*>(hit[0]));
  uint64_t killMgr[32] = {};
  const int nkm = RcxGlobalsBeforeCall(hit[0], killMgr, 32);

  const Pat get{kGetB, kGetM.data(), sizeof kGetB};
  const int ng = Scan(get, hit, 8);
  if (ng < 1) {
    LogMsg("drop-list head pattern matched 0 times, disabled");
    return false;
  }
  int pick = -1;
  int picks = 0;
  for (int i = 0; i < ng; ++i) {
    int32_t disp = 0;
    if (!SafeReadVal(reinterpret_cast<uint64_t>(hit[i] + 10), disp)) {
      continue;
    }
    const uint64_t slot = reinterpret_cast<uint64_t>(hit[i] + 14) + disp;
    int uses = 0;
    for (int k = 0; k < nkm; ++k) {
      uses += (killMgr[k] == slot) ? 1 : 0;
    }
    if (uses > 0) {
      pick = i;
      ++picks;
      f.mgrSlot = slot;
    }
  }
  if (picks != 1) {
    LogMsg("drop-list manager not uniquely identified (%d of %d), disabled",
           picks, ng);
    return false;
  }
  f.get = reinterpret_cast<GetFn>(const_cast<uint8_t*>(hit[pick]));

  const Pat bind{kBindB, nullptr, sizeof kBindB};
  const int nb = Scan(bind, hit, 8);
  if (nb < 1) {
    LogMsg("iterator bind pattern matched 0 times, disabled");
    return false;
  }
  f.bind = reinterpret_cast<BindFn>(const_cast<uint8_t*>(hit[0]));

  const Pat next{kNextB, nullptr, sizeof kNextB};
  const int nn = Scan(next, hit, 8);
  if (nn < 1) {
    LogMsg("iterator next pattern matched 0 times, disabled");
    return false;
  }
  f.next = reinterpret_cast<NextFn>(const_cast<uint8_t*>(hit[0]));

  g_fns = f;
  g_fns.ok = true;
  LogMsg("ready (get matches=%d, remove calls on mgr=%d, bind=%d, next=%d)", ng,
         nkm, nb, nn);
  return true;
}

int ClearRemaining() {
  if (!Init() || !g_fns.ok) {
    return -1;
  }
  void* mgr = nullptr;
  if (!SafeReadVal(g_fns.mgrSlot, mgr) || mgr == nullptr) {
    return 0;
  }
  __try {
    return ClearOnce(g_fns, mgr);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    LogMsg("exception %08lX during clear",
           static_cast<unsigned long>(GetExceptionCode()));
    return -2;
  }
}

}  // namespace bossrush_loot
