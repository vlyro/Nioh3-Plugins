// BossRush - sequential boss fights in the Nioh 3 v3.0.2.0 boss room.
//
// The boss room spawns a boss from its spawn record (id 0xDBA in this save).
// The record carries the enemy key at +0x28 and the packed group-3 key at
// +0x30.  Loading a different boss is done by writing the key and clearing the
// record's resource-loaded byte (+0x118); the game's own per-record loader then
// resolves the group-3 + group-4 resources (verified live: Gozuki, Mezuki and
// Kamaitachi assets all load through this path).
//
// The plugin hooks the engine's HP/damage routine (located by a unique AOB
// signature) so that when the boss that owns the current spawn record takes a
// lethal hit, it re-arms the same record for the next configured boss and calls
// the engine's own record activation routine immediately.  The last boss is
// left to the vanilla death path so the mission completes normally.
//
// No hardcoded RVAs are used for code: every function address is found through
// an IDA-style AOB pattern, and the spawn-record manager global is derived from
// the RIP-relative displacement in the spawnById prologue.

#define NOMINMAX
#include <Windows.h>
#include <intrin.h>

#include <LogUtils.h>
#include <PluginAPI.h>
#include <HookUtils.h>

#include "loot_clear.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr const char* kPluginName = "BossRush";
constexpr const char* kConfigSection = "BossRush";

constexpr std::uint64_t kPackedGroup3Base = 0x300000000ull;
// 0 = auto-detect the floor boss record (recommended; every floor has its own
// record id).  A non-zero SpawnRecordId in the ini forces the old fixed-id
// lookup.
constexpr std::uint32_t kDefaultSpawnRecordId = 0;
constexpr std::size_t kMaxBossPoolKeys = 256;
constexpr std::size_t kMaxBossKeys = 16;

// Spawn-record layout (Nioh 3 v3.0.2.0).
constexpr std::uintptr_t kRecKey = 0x28;
constexpr std::uintptr_t kRecPackedKey = 0x30;
constexpr std::uintptr_t kRecState = 0x52;
constexpr std::uintptr_t kRecActiveFlags = 0x112;
constexpr std::uintptr_t kRecLoaded = 0x118;
constexpr std::uintptr_t kRecTimerFlag = 0x17C;
constexpr std::uintptr_t kRecEntity = 0x00;
constexpr std::uintptr_t kRecExtra08 = 0x08;
constexpr std::uintptr_t kRecExtra10 = 0x10;
constexpr std::uintptr_t kRecExtra18 = 0x18;

// Entity / status-object layout.
constexpr std::uintptr_t kEntityStatusComp = 0x3A0;
constexpr std::uintptr_t kStatusSubobjectOffset = 0x38;
constexpr std::uintptr_t kStatusDeadFlag = 0x10;
constexpr std::uintptr_t kStatusHp = 0x20;

// --- AOB signatures (all verified unique in this build's .text) -------------
// HP setter / damage entry:
//   48 89 5C 24 08 57 48 83 EC 20 83 79 10 01 48 8B D9 48 63 FA 75 04 32 C0
//   EB 4D 8B 43 20 33 C9 2B C7 89 4B 48 85 C0 7E 05 48 63 D0 EB 10 45 84 C0
constexpr const char kApplyDamagePattern[] =
    "48 89 5C 24 08 57 48 83 EC 20 83 79 10 01 48 8B D9 48 63 FA "
    "75 04 32 C0 EB 4D 8B 43 20 33 C9 2B C7 89 4B 48 85 C0 7E 05 "
    "48 63 D0 EB 10 45 84 C0";

// Spawn-record activation helper:
//   40 53 48 83 EC 20 48 8B D9 C6 81 12 01 00 00 01 33 C9 88 8B 13 01 00 00
//   38 4B 52 75 22 48 8B 05 ?? ?? ?? ?? 48 8B 10 38 8A 91 26 00 00 74 10
constexpr const char kActivateRecordPattern[] =
    "40 53 48 83 EC 20 48 8B D9 C6 81 12 01 00 00 01 33 C9 88 8B 13 01 00 00 "
    "38 4B 52 75 22 48 8B 05 ?? ?? ?? ?? 48 8B 10 38 8A 91 26 00 00 74 10";

// spawnById prologue.  This both resolves a harmless function start and gives
// us the RIP-relative record-manager global inside its first instructions.
constexpr const char kSpawnByIdPattern[] =
    "48 89 5C 24 08 55 56 57 41 56 41 57 48 8D 6C 24 F0 48 81 EC 10 01 00 00 "
    "8B D9 8B D1 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 45 33 FF 48 8B F8 48 85 C0";

constexpr std::size_t kSpawnGlobalDispOffset = 31;
constexpr std::size_t kSpawnGlobalRipOffset = 35;

// Mission::ShuraIkusaba::IsLevelBossMode script wrapper.  The wrapper checks
// the record-manager's Shura-active byte, then compares *(*g_shuraGlobal+8)
// byte +0x4D against 3.  The TARGET of the second RIP-relative load is the
// Shura state global.
constexpr const char kLevelBossModePattern[] =
    "48 81 EC 58 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
    "48 89 84 24 40 01 00 00 48 8B D1 48 8D 4C 24 30 E8 ?? ?? ?? ?? "
    "48 8B 05 ?? ?? ?? ?? 32 D2 48 8B 08 38 91 26 30 00 00 74 13 "
    "48 8B 05 ?? ?? ?? ?? 48 8B 48 08 80 79 4D 03 75 02 B2 01 88 54 24 20";
constexpr std::size_t kShuraGlobalDispOffset = 0x3D;
constexpr std::size_t kShuraGlobalRipOffset = 0x41;
constexpr std::size_t kShuraActiveOffset = 0x3026;
constexpr std::size_t kShuraLevelOffset = 0x4C;
constexpr std::size_t kShuraModeOffset = 0x4D;

// Native mission-clear routine called by Mission::SetMissionClearFlag and
// Mission::EndMissionParallelStream (signature: void fn(uint32_t missionId)).
constexpr const char kSetMissionClearPattern[] =
    "48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 48 89 78 20 "
    "41 54 41 56 41 57 48 81 EC B0 00 00 00 8B F9 8B D1 "
    "48 8B 0D ?? ?? ?? ?? 48 8B 09 E8";

// bool RecordIsDieOrDying(record*): returns record->0x11B when entity is null,
// else tail-calls the entity die/dying status query. Polled by the Shura
// floor-master script coroutine via Character::IsDieOrDying.
constexpr const char kRecordDieOrDyingPattern[] =
    "48 8B 01 48 85 C0 75 ?? 8A 81 1B 01 00 00 C3 48 8B C8 E9 ?? ?? ?? ??";

// Difficulty trait ("一難") flags on the spawn record and status component:
// record+0x122 != 0 makes a per-frame check (0x1B5A29C via 0x3209C8) force
// comp+0x37B2 = 0; with comp+0x37B2 == 1 and bit 0xB in comp+0x37B4 set, the
// boss HUD shows status 0x40 (仁王一難) and trait multipliers stay enabled.
constexpr std::uintptr_t kRecTierTraitSuppress = 0x122;
constexpr std::uintptr_t kCompTraitEnable = 0x37B2;
constexpr std::uintptr_t kCompTraitBits = 0x37B4;
constexpr std::uint32_t kTraitNiohBitMask = 0x800;

constexpr std::uint32_t kFloorMasterRecordId = 0xDC0;
constexpr std::uintptr_t kMgrCanActivateOffset = 0x2691;
constexpr std::uintptr_t kMgrClearStateOffset = 0x2725;

// --- globals ----------------------------------------------------------------
std::atomic_bool g_shutdown{false};
std::atomic_bool g_enabled{false};
std::atomic<std::uint32_t> g_recordId{kDefaultSpawnRecordId};

// g_bossKeys is the configured pool (all bosses that may be rolled).
// g_activeKeys is the sequence for the current room: either the configured
// order (RandomPerRoom=0) or RandomPerRoom distinct picks from the pool.
std::atomic<std::uint32_t> g_bossKeys[kMaxBossPoolKeys];
std::atomic<std::uint32_t> g_bossKeyCount{0};
std::atomic<std::uint32_t> g_activeKeys[kMaxBossKeys];
std::atomic<std::uint32_t> g_activeCount{0};
std::atomic<std::uint32_t> g_randomPerRoom{0};
std::atomic<std::uint64_t> g_rngState{0x9E3779B97F4A7C15ull};
std::atomic_bool g_floorMasterOnly{true};
// Address of the global that points to the ShuraIkusaba state block; resolved
// from Mission::ShuraIkusaba::IsLevelBossMode.
std::atomic<std::uintptr_t> g_shuraGlobal{0};
// 0 = this record's role is not decided yet, 1 = randomize this room,
// 2 = leave the room vanilla (a 阵将 room when FloorMasterOnly is on).
std::atomic_int g_roomMode{0};

std::atomic<std::uintptr_t> g_recordMgrGlobal{0};
std::atomic<std::uintptr_t> g_activateRecordAddr{0};
std::atomic<std::uintptr_t> g_applyDamageAddr{0};
std::atomic<std::uintptr_t> g_setMissionClearAddr{0};
std::atomic<std::uintptr_t> g_exeBase{0};

using FnApplyDamage = bool (*)(void* status, int damage, std::uint8_t flagR8,
                              std::uint8_t flagR9);
using FnActivateRecord = void (*)(void* record);
using FnSetMissionClear = void (*)(std::uint32_t missionId);
using FnRecordDieOrDying = bool (*)(void* record);

std::atomic<FnApplyDamage> g_origApplyDamage{nullptr};
std::atomic<FnActivateRecord> g_activateRecord{nullptr};
std::atomic<FnSetMissionClear> g_origSetMissionClear{nullptr};
std::atomic<FnRecordDieOrDying> g_origRecordDieOrDying{nullptr};
safetyhook::InlineHook g_applyDamageHook;
safetyhook::InlineHook g_setMissionClearHook;
safetyhook::InlineHook g_recordDieOrDyingHook;
std::atomic_bool g_applyDamageHooked{false};
std::atomic_bool g_setMissionClearHooked{false};
std::atomic_bool g_recordDieOrDyingHooked{false};
std::atomic<std::uintptr_t> g_recordDieOrDyingAddr{0};
std::atomic_bool g_ensureLevelBossBuff{true};
std::atomic<std::uintptr_t> g_buffAppliedEntity{0};
std::atomic<std::int64_t> g_buffTrackUntilMs{0};

// Delay between consecutive bosses. g_transitioning is held for the whole
// pending delay so HookSetMissionClearFlag can hold off mission clear while
// there is no live boss on the spawn record.
std::atomic<std::uint32_t> g_nextDelayMinSec{5};
std::atomic<std::uint32_t> g_nextDelayMaxSec{10};
std::atomic_int g_pendingPhase{0};
std::atomic<std::int64_t> g_delayDeadlineMs{0};
std::atomic_bool g_clearLootOnNextBoss{true};
std::atomic_bool g_pendingLootClear{false};

std::atomic<std::uintptr_t> g_record{0};
std::atomic_bool g_preloaded{false};
std::atomic_int g_phase{0};
std::atomic_bool g_transitioning{false};
std::atomic_bool g_finalLogged{false};
std::atomic_bool g_hooksReadyLogged{false};
std::atomic_bool g_preloadAborted{false};

std::string g_logPath;
std::mutex g_logMutex;

void Log(const char* fmt, ...) {
  char msg[1024]{};
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(msg, sizeof(msg), fmt, args);
  va_end(args);

  SYSTEMTIME st{};
  GetLocalTime(&st);
  std::lock_guard<std::mutex> lock(g_logMutex);
  if (!g_logPath.empty()) {
    std::ofstream file(g_logPath, std::ios::app);
    if (file) {
      char stamp[64]{};
      std::snprintf(stamp, sizeof(stamp), "%02u:%02u:%02u.%03u ",
                    st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
      file << stamp << msg << '\n';
    }
  }
  _MESSAGE("%s: %s", kPluginName, msg);
}

bool IsRangeReadable(std::uintptr_t address, std::size_t size) {
  if (address == 0 || size == 0) {
    return false;
  }
  const std::uintptr_t end = address + size;
  if (end < address) {
    return false;
  }
  std::uintptr_t cur = address;
  while (cur < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
      return false;
    }
    if (mbi.State != MEM_COMMIT) {
      return false;
    }
    if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
      return false;
    }
    const std::uintptr_t regionEnd =
        reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (regionEnd <= cur) {
      return false;
    }
    cur = regionEnd;
  }
  return true;
}

bool IsRangeWritable(std::uintptr_t address, std::size_t size) {
  if (address == 0 || size == 0) {
    return false;
  }
  const std::uintptr_t end = address + size;
  if (end < address) {
    return false;
  }
  std::uintptr_t cur = address;
  while (cur < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
      return false;
    }
    if (mbi.State != MEM_COMMIT) {
      return false;
    }
    if ((mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
      return false;
    }
    const DWORD protect = mbi.Protect & 0xFF;
    if (protect != PAGE_READWRITE && protect != PAGE_WRITECOPY &&
        protect != PAGE_EXECUTE_READWRITE && protect != PAGE_EXECUTE_WRITECOPY) {
      return false;
    }
    const std::uintptr_t regionEnd =
        reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    if (regionEnd <= cur) {
      return false;
    }
    cur = regionEnd;
  }
  return true;
}

template <typename T>
bool SafeRead(std::uintptr_t address, T& out) {
  if (!IsRangeReadable(address, sizeof(T))) {
    return false;
  }
  std::memcpy(&out, reinterpret_cast<const void*>(address), sizeof(T));
  return true;
}

template <typename T>
bool SafeWrite(std::uintptr_t address, const T& value) {
  if (!IsRangeWritable(address, sizeof(T))) {
    return false;
  }
  std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
  return true;
}

bool WriteRecordKey(std::uintptr_t record, std::uint32_t key) {
  const std::uint64_t packed = kPackedGroup3Base | static_cast<std::uint64_t>(key);
  return SafeWrite<std::uint32_t>(record + kRecKey, key) &&
         SafeWrite<std::uint64_t>(record + kRecPackedKey, packed);
}

std::int64_t NowSteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool ShouldHoldBossDeath() {
  const std::int64_t deadline =
      g_delayDeadlineMs.load(std::memory_order_acquire);
  return g_enabled.load(std::memory_order_acquire) &&
         g_transitioning.load(std::memory_order_acquire) && deadline > 0 &&
         NowSteadyMs() <= deadline + 20000;
}

std::uint8_t ReadMgrTableByte(std::uintptr_t offset) {
  std::uintptr_t manager = 0;
  std::uintptr_t table = 0;
  std::uint8_t value = 0xFF;
  const std::uintptr_t global =
      g_recordMgrGlobal.load(std::memory_order_acquire);
  if (global != 0 && SafeRead(global, manager) && manager != 0 &&
      SafeRead(manager, table) && table != 0) {
    SafeRead(table + offset, value);
  }
  return value;
}

std::uint64_t NextRandom() {
  std::uint64_t x = g_rngState.load(std::memory_order_relaxed);
  do {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  } while (x == 0);
  g_rngState.store(x, std::memory_order_relaxed);
  return x;
}

// Build the boss sequence for the room that is about to load.  With
// RandomPerRoom > 0 this is a fresh set of distinct bosses from the pool;
// with RandomPerRoom = 0 it is the configured BossKeys order.
void SelectActiveBosses() {
  const std::uint32_t poolCount = g_bossKeyCount.load(std::memory_order_acquire);
  const std::uint32_t perRoom = g_randomPerRoom.load(std::memory_order_acquire);
  std::uint32_t active = 0;

  if (perRoom > 0 && poolCount > 0) {
    active = std::min<std::uint32_t>(
        std::min<std::uint32_t>(perRoom, poolCount),
        static_cast<std::uint32_t>(kMaxBossKeys));
    std::uint32_t candidates[kMaxBossPoolKeys];
    for (std::uint32_t i = 0; i < poolCount; ++i) {
      candidates[i] = g_bossKeys[i].load(std::memory_order_acquire);
    }
    for (std::uint32_t i = 0; i < active; ++i) {
      const std::uint32_t span = poolCount - i;
      const std::uint32_t j = i + static_cast<std::uint32_t>(NextRandom() % span);
      std::swap(candidates[i], candidates[j]);
      g_activeKeys[i].store(candidates[i], std::memory_order_release);
    }
  } else if (poolCount > 0) {
    active = std::min<std::uint32_t>(
        poolCount, static_cast<std::uint32_t>(kMaxBossKeys));
    for (std::uint32_t i = 0; i < active; ++i) {
      g_activeKeys[i].store(g_bossKeys[i].load(std::memory_order_acquire),
                            std::memory_order_release);
    }
  }
  for (std::uint32_t i = active; i < kMaxBossKeys; ++i) {
    g_activeKeys[i].store(0, std::memory_order_release);
  }
  g_activeCount.store(active, std::memory_order_release);

  std::string sequence;
  char part[24]{};
  for (std::uint32_t i = 0; i < active; ++i) {
    std::snprintf(part, sizeof(part), "%s0x%X", i == 0 ? "" : ",",
                  g_activeKeys[i].load(std::memory_order_acquire));
    sequence += part;
  }
  Log("room boss sequence (%u): %s (pool=%u randomPerRoom=%u)", active,
      sequence.c_str(), poolCount, perRoom);
}

// Walk the spawn-record manager's sorted { id, record* } table and return the
// record matching g_recordId.  With no configured id (the default), the
// Shura-battlefield floor boss is found by its record fields instead:
//   +0x20 record id == table id, +0x24 mission id != 0, +0x28 key in BossKeys.
// The floor boss record has a different table id on every floor.
bool IsKeyInBossPool(std::uint32_t key) {
  const std::uint32_t count = g_bossKeyCount.load(std::memory_order_acquire);
  for (std::uint32_t i = 0; i < count; ++i) {
    if (g_bossKeys[i].load(std::memory_order_acquire) == key) {
      return true;
    }
  }
  return false;
}

// Returns the game's own Shura room mode: 1 = open field, 2 = area boss
// (阵将), 3 = level boss (楼层之主); -1 = unknown / not in a Shura mission.
// This is the exact value checked by Mission::ShuraIkusaba::IsLevelBossMode.
int GetShuraRoomMode(std::uint8_t* levelOut = nullptr) {
  const std::uintptr_t recordGlobal =
      g_recordMgrGlobal.load(std::memory_order_acquire);
  const std::uintptr_t shuraGlobal =
      g_shuraGlobal.load(std::memory_order_acquire);
  if (recordGlobal == 0 || shuraGlobal == 0) {
    return -1;
  }
  std::uintptr_t manager = 0;
  std::uintptr_t table = 0;
  if (!SafeRead(recordGlobal, manager) || manager == 0 ||
      !SafeRead(manager, table) || table == 0) {
    return -1;
  }
  std::uint8_t active = 0;
  if (!SafeRead(table + kShuraActiveOffset, active) || active == 0) {
    return -1;
  }
  std::uintptr_t outer = 0;
  std::uintptr_t shura = 0;
  if (!SafeRead(shuraGlobal, outer) || outer == 0 ||
      !SafeRead(outer + 8, shura) || shura == 0) {
    return -1;
  }
  std::uint8_t level = 0;
  std::uint8_t mode = 0;
  if (!SafeRead(shura + kShuraLevelOffset, level) ||
      !SafeRead(shura + kShuraModeOffset, mode)) {
    return -1;
  }
  if (levelOut != nullptr) {
    *levelOut = level;
  }
  return static_cast<int>(mode);
}

std::uintptr_t FindTargetRecord() {
  const std::uintptr_t global = g_recordMgrGlobal.load(std::memory_order_acquire);
  if (global == 0) {
    return 0;
  }
  std::uintptr_t manager = 0;
  if (!SafeRead(global, manager) || manager == 0) {
    return 0;
  }
  std::uintptr_t table = 0;
  if (!SafeRead(manager, table) || table == 0) {
    return 0;
  }
  std::uintptr_t wrapper = 0;
  if (!SafeRead(table + 0x48, wrapper) || wrapper == 0) {
    return 0;
  }
  std::uintptr_t array = 0;
  std::uint64_t count = 0;
  if (!SafeRead(wrapper, array) || !SafeRead(wrapper + 8, count)) {
    return 0;
  }
  if (array == 0 || count == 0 || count > 4096) {
    return 0;
  }
  const std::uint32_t targetId = g_recordId.load(std::memory_order_acquire);
  if (targetId == 0 && GetShuraRoomMode() == 3) {
    // In level-boss mode the game's own ShuraIkusaba::CreateBoss activates
    // spawn record 0xDC0 (IsAreaBossMode records like 0xDBA belong to mode 2).
    for (std::uint64_t i = 0; i < count; ++i) {
      const std::uintptr_t entry = array + static_cast<std::uintptr_t>(i * 16);
      std::uint32_t id = 0;
      std::uintptr_t record = 0;
      if (!SafeRead(entry, id) || !SafeRead(entry + 8, record)) {
        return 0;
      }
      if (id == kFloorMasterRecordId && record != 0) {
        std::uint32_t recordId = 0;
        if (SafeRead(record + 0x20, recordId) &&
            recordId == kFloorMasterRecordId) {
          return record;
        }
      }
    }
  }
  std::uintptr_t fallback = 0;
  int fallbackCount = 0;
  for (std::uint64_t i = 0; i < count; ++i) {
    const std::uintptr_t entry = array + static_cast<std::uintptr_t>(i * 16);
    std::uint32_t id = 0;
    std::uintptr_t record = 0;
    if (!SafeRead(entry, id) || !SafeRead(entry + 8, record)) {
      return 0;
    }
    if (record == 0) {
      continue;
    }
    if (targetId != 0) {
      if (id != targetId) {
        continue;
      }
      std::uint32_t recordId = 0;
      if (SafeRead(record + 0x20, recordId) && recordId == targetId) {
        return record;
      }
      continue;
    }

    // Auto mode: the floor boss is the mission-owned record whose key is in
    // the boss pool.  Only if none matches, accept a single mission-owned
    // record with any non-zero key (covers a pool that has not been updated
    // for a newly added boss).
    std::uint32_t recordId = 0;
    std::uint32_t missionId = 0;
    std::uint32_t key = 0;
    if (!SafeRead(record + 0x20, recordId) || recordId != id ||
        !SafeRead(record + 0x24, missionId) ||
        !SafeRead(record + 0x28, key)) {
      continue;
    }
    if (missionId == 0 || key == 0) {
      continue;
    }
    if (IsKeyInBossPool(key)) {
      return record;
    }
    if (fallback == 0) {
      fallback = record;
    }
    ++fallbackCount;
  }
  return fallbackCount == 1 ? fallback : 0;
}

std::uintptr_t ResolveUniquePattern(const char* name, const char* pattern,
                                    bool& ambiguous) {
  ambiguous = false;
  const std::size_t count = HookUtils::CountIDAPatternMatches(pattern, 2);
  if (count == 0) {
    return 0;
  }
  if (count > 1) {
    ambiguous = true;
    Log("%s pattern is not unique (%zu+ matches) - refusing to patch it", name,
        count);
    return 0;
  }
  return HookUtils::ScanIDAPattern(pattern);
}

bool PreloadAllKeys(std::uintptr_t record) {
  const std::uint32_t count = g_activeCount.load(std::memory_order_acquire);
  if (count == 0 || count > kMaxBossKeys) {
    return false;
  }

  // Let a freshly loaded level settle before we touch the record.
  Sleep(200);

  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint8_t state = 0;
    if (!SafeRead(record + kRecState, state) || state != 0) {
      Log("preload aborted: record state became %u", static_cast<unsigned>(state));
      return false;
    }
    const std::uint32_t key = g_activeKeys[i].load(std::memory_order_acquire);
    if (key == 0 || !WriteRecordKey(record, key)) {
      Log("preload failed: cannot write key 0x%X to record 0x%llX", key,
          static_cast<unsigned long long>(record));
      return false;
    }
    if (!SafeWrite<std::uint8_t>(record + kRecLoaded, 0)) {
      Log("preload failed: cannot clear record +0x118");
      return false;
    }

    const auto start = std::chrono::steady_clock::now();
    bool loaded = false;
    for (int attempt = 0; attempt < 800; ++attempt) {
      Sleep(5);
      std::uint8_t flag = 0;
      std::uint8_t st = 0;
      if (!SafeRead(record + kRecLoaded, flag) ||
          !SafeRead(record + kRecState, st)) {
        return false;
      }
      if (st != 0) {
        Log("preload aborted mid-key 0x%X: record state %u", key,
            static_cast<unsigned>(st));
        return false;
      }
      if (flag == 1) {
        loaded = true;
        break;
      }
    }
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();
    if (!loaded) {
      Log("preload timed out for key 0x%X after %lld ms", key,
          static_cast<long long>(elapsedMs));
      return false;
    }
    Log("preloaded key 0x%X (%u/%u), flag118=1 after %lld ms", key, i + 1, count,
        static_cast<long long>(elapsedMs));
    Sleep(15);
  }

  // Leave the record pointing at the first boss.  Re-arm its loaded flag once
  // more so the configured first boss is guaranteed to have been resolved last.
  const std::uint32_t firstKey = g_activeKeys[0].load(std::memory_order_acquire);
  if (!WriteRecordKey(record, firstKey)) {
    return false;
  }
  if (!SafeWrite<std::uint8_t>(record + kRecLoaded, 0)) {
    return false;
  }
  for (int attempt = 0; attempt < 800; ++attempt) {
    Sleep(5);
    std::uint8_t flag = 0;
    std::uint8_t st = 0;
    if (!SafeRead(record + kRecLoaded, flag) ||
        !SafeRead(record + kRecState, st)) {
      return false;
    }
    if (st != 0) {
      Log("preload aborted while re-arming first key: record state %u",
          static_cast<unsigned>(st));
      return false;
    }
    if (flag == 1) {
      return true;
    }
  }
  Log("preload timed out while re-arming first key 0x%X", firstKey);
  return false;
}

bool PrepareRecordForNextBoss(int nextPhase);
void ActivatePreparedRecord(const char* source);

void RecordWorker() {
  try {
    std::uintptr_t lastRecord = 0;
    std::uint8_t lastState = 0xFF;
    std::uint32_t lastKey = 0;
    std::uintptr_t lastEntity = 0;
    std::uint8_t lastLoaded = 0xFF;
    std::int64_t lastDelayLogMs = 0;

    while (!g_shutdown.load(std::memory_order_acquire)) {
      if (!g_enabled.load(std::memory_order_acquire) ||
          g_recordMgrGlobal.load(std::memory_order_acquire) == 0) {
        Sleep(100);
        continue;
      }

      const std::uintptr_t record = FindTargetRecord();
      if (record == 0) {
        if (lastRecord != 0 || g_record.load(std::memory_order_acquire) != 0) {
          const std::uint32_t configuredId =
              g_recordId.load(std::memory_order_acquire);
          if (configuredId != 0) {
            Log("spawn record %u not present; waiting for level load",
                configuredId);
          } else {
            Log("Shura boss record not present; waiting for level load");
          }
        }
        g_record.store(0, std::memory_order_release);
        g_preloaded.store(false, std::memory_order_release);
        g_phase.store(0, std::memory_order_release);
        g_transitioning.store(false, std::memory_order_release);
        g_delayDeadlineMs.store(0, std::memory_order_release);
        g_pendingLootClear.store(false, std::memory_order_release);
        g_buffAppliedEntity.store(0, std::memory_order_release);
        g_finalLogged.store(false, std::memory_order_release);
        g_preloadAborted.store(false, std::memory_order_release);
        g_roomMode.store(0, std::memory_order_release);
        lastRecord = 0;
        lastState = 0xFF;
        lastKey = 0;
        lastEntity = 0;
        lastLoaded = 0xFF;
        Sleep(50);
        continue;
      }

      const std::uintptr_t currentRecord = g_record.load(std::memory_order_acquire);
      if (record != currentRecord) {
        std::uint32_t recordId = 0;
        std::uint32_t missionId = 0;
        std::uint32_t recordKey = 0;
        SafeRead(record + 0x20, recordId);
        SafeRead(record + 0x24, missionId);
        SafeRead(record + 0x28, recordKey);
        Log("found spawn record 0x%llX (id 0x%X mission 0x%X key 0x%X)",
            static_cast<unsigned long long>(record), recordId, missionId,
            recordKey);
        g_record.store(record, std::memory_order_release);
        g_preloaded.store(false, std::memory_order_release);
        g_phase.store(0, std::memory_order_release);
        g_transitioning.store(false, std::memory_order_release);
        g_delayDeadlineMs.store(0, std::memory_order_release);
        g_pendingLootClear.store(false, std::memory_order_release);
        g_buffAppliedEntity.store(0, std::memory_order_release);
        g_finalLogged.store(false, std::memory_order_release);
        g_preloadAborted.store(false, std::memory_order_release);
        g_roomMode.store(0, std::memory_order_release);
        lastState = 0xFF;
        lastKey = 0;
        lastEntity = 0;
        lastLoaded = 0xFF;
      }

      std::uint8_t state = 0;
      std::uint32_t key = 0;
      std::uintptr_t entity = 0;
      std::uint8_t loaded = 0;
      if (!SafeRead(record + kRecState, state) || !SafeRead(record + kRecKey, key) ||
          !SafeRead(record, entity) || !SafeRead(record + kRecLoaded, loaded)) {
        Sleep(50);
        continue;
      }

      // The room can put the record back to its vanilla key (for example when
      // the player dies or backs out of the boss gate).  In that case the
      // current room sequence is stale: roll a fresh room and preload it again.
      if (g_preloaded.load(std::memory_order_acquire)) {
        const std::uint32_t activeCount =
            g_activeCount.load(std::memory_order_acquire);
        const std::uint32_t phase = g_phase.load(std::memory_order_acquire);
        const std::uint32_t expected =
            (phase < activeCount && phase < kMaxBossKeys)
                ? g_activeKeys[phase].load(std::memory_order_acquire)
                : 0;
        if (state == 0 && phase < activeCount && expected != 0 &&
            key != expected) {
          Log("boss room reset (state=0 key=0x%X, expected 0x%X at phase %u); "
              "rolling a fresh room",
              key, expected, phase);
          g_preloaded.store(false, std::memory_order_release);
          g_phase.store(0, std::memory_order_release);
          g_transitioning.store(false, std::memory_order_release);
          g_delayDeadlineMs.store(0, std::memory_order_release);
          g_pendingLootClear.store(false, std::memory_order_release);
        g_buffAppliedEntity.store(0, std::memory_order_release);
          g_finalLogged.store(false, std::memory_order_release);
          g_roomMode.store(0, std::memory_order_release);
          lastState = 0xFF;
          lastKey = 0;
          lastEntity = 0;
          lastLoaded = 0xFF;
        }
      }

      if (state != lastState || key != lastKey || entity != lastEntity ||
          loaded != lastLoaded) {
        std::uint32_t hp = 0;
        std::uint32_t dead = 0;
        if (entity != 0) {
          std::uintptr_t comp = 0;
          if (SafeRead(entity + kEntityStatusComp, comp) && comp != 0) {
            SafeRead(comp + kStatusSubobjectOffset + kStatusHp, hp);
            SafeRead(comp + kStatusSubobjectOffset + kStatusDeadFlag, dead);
          }
        }
        Log("record state=%u key=0x%X loaded=%u entity=0x%llX hp=%u dead=%u phase=%d",
            static_cast<unsigned>(state), key, static_cast<unsigned>(loaded),
            static_cast<unsigned long long>(entity), hp, dead,
            g_phase.load(std::memory_order_acquire));
        lastState = state;
        lastKey = key;
        lastEntity = entity;
        lastLoaded = loaded;
      }

      if (!g_preloaded.load(std::memory_order_acquire) &&
          !g_preloadAborted.load(std::memory_order_acquire)) {
        if (g_roomMode.load(std::memory_order_acquire) == 0 && state == 0) {
          std::uint8_t shuraLevel = 0;
          const int shuraMode = GetShuraRoomMode(&shuraLevel);
          if (g_floorMasterOnly.load(std::memory_order_acquire) &&
              shuraMode != 3) {
            g_roomMode.store(2, std::memory_order_release);
            Log("floor-master filter: shura level %u mode %d "
                "(3=floor master, 2=area boss); leaving key 0x%X vanilla",
                static_cast<unsigned>(shuraLevel), shuraMode, key);
          } else {
            g_roomMode.store(1, std::memory_order_release);
            Log("room filter accepted: shura level %u mode %d key 0x%X",
                static_cast<unsigned>(shuraLevel), shuraMode, key);
          }
        }
      }
      if (!g_preloaded.load(std::memory_order_acquire) &&
          !g_preloadAborted.load(std::memory_order_acquire) &&
          g_roomMode.load(std::memory_order_acquire) == 1) {
        if (state == 0) {
          SelectActiveBosses();
          Log("starting preload of %u boss keys",
              g_activeCount.load(std::memory_order_acquire));
          if (PreloadAllKeys(record)) {
            if (FindTargetRecord() != record) {
              Log("preload finished but record moved; will retry");
            } else {
              g_phase.store(0, std::memory_order_release);
              g_preloaded.store(true, std::memory_order_release);
              Log("preload complete: record 0x%llX armed for the first boss",
                  static_cast<unsigned long long>(record));
            }
          } else {
            // Do not hammer the record if the player already entered the fight.
            std::uint8_t st = 0;
            if (SafeRead(record + kRecState, st) && st != 0) {
              g_preloadAborted.store(true, std::memory_order_release);
              Log("preload stopped: boss already active before preload finished");
            }
            Sleep(200);
          }
        } else {
          g_preloadAborted.store(true, std::memory_order_release);
          Log("record is already active (state=%u) before preload; not touching it",
              static_cast<unsigned>(state));
        }
      }

      if (g_transitioning.load(std::memory_order_acquire)) {
        const std::int64_t nowMs = NowSteadyMs();
        const std::int64_t deadline =
            g_delayDeadlineMs.load(std::memory_order_acquire);
        if (deadline > 0) {
          if (nowMs - lastDelayLogMs >= 1000) {
            lastDelayLogMs = nowMs;
            Log("boss transition wait: %.1fs left, record state=%u key=0x%X "
                "entity=0x%llX canActivate=%u clearState=%u shuraMode=%d",
                (deadline - nowMs) / 1000.0,
                static_cast<unsigned>(state), key,
                static_cast<unsigned long long>(entity),
                static_cast<unsigned>(ReadMgrTableByte(kMgrCanActivateOffset)),
                static_cast<unsigned>(ReadMgrTableByte(kMgrClearStateOffset)),
                GetShuraRoomMode());
          }
          if (nowMs >= deadline) {
            const int nextPhase = g_pendingPhase.load(std::memory_order_acquire);
            if (g_record.load(std::memory_order_acquire) == record &&
                FindTargetRecord() == record) {
              Log("boss transition delay elapsed: activating phase %d key=0x%X",
                  nextPhase,
                  g_activeKeys[nextPhase].load(std::memory_order_acquire));
              if (PrepareRecordForNextBoss(nextPhase)) {
                ActivatePreparedRecord("delayed");
                g_phase.store(nextPhase, std::memory_order_release);
                g_buffAppliedEntity.store(0, std::memory_order_release);
                if (g_clearLootOnNextBoss.load(std::memory_order_acquire)) {
                  g_pendingLootClear.store(true, std::memory_order_release);
                }
                bool liveSpawned = false;
                for (int i = 0; i < 100 && !g_shutdown.load(); ++i) {
                  Sleep(50);
                  std::uintptr_t ent = 0;
                  std::uint8_t st = 0;
                  std::uint32_t hp = 0, dead = 0;
                  if (!SafeRead(record, ent) ||
                      !SafeRead(record + kRecState, st)) {
                    break;
                  }
                  if (ent != 0) {
                    std::uintptr_t comp = 0;
                    if (SafeRead(ent + kEntityStatusComp, comp) && comp != 0) {
                      SafeRead(comp + kStatusSubobjectOffset + kStatusHp, hp);
                      SafeRead(comp + kStatusSubobjectOffset + kStatusDeadFlag,
                               dead);
                    }
                  }
                  if (ent != 0 && st != 0 && dead == 0) {
                    liveSpawned = true;
                    Log("delayed boss live after %d ms: phase=%d entity=0x%llX "
                        "state=%u hp=%u",
                        (i + 1) * 50, nextPhase,
                        static_cast<unsigned long long>(ent),
                        static_cast<unsigned>(st), hp);
                    break;
                  }
                }
                if (!liveSpawned) {
                  std::uint8_t st = 0;
                  std::uintptr_t ent = 0;
                  SafeRead(record + kRecState, st);
                  SafeRead(record, ent);
                  Log("delayed boss did NOT become live within 5s: state=%u "
                      "entity=0x%llX",
                      static_cast<unsigned>(st),
                      static_cast<unsigned long long>(ent));
                }
              }
            } else {
              Log("boss transition cancelled: record moved away");
            }
            g_delayDeadlineMs.store(0, std::memory_order_release);
            g_transitioning.store(false, std::memory_order_release);
          }
        }
      }

      Sleep(50);
    }
  } catch (...) {
    Log("RecordWorker terminated by an exception");
  }
}

bool PrepareRecordForNextBoss(int nextPhase) {
  const std::uintptr_t record = g_record.load(std::memory_order_acquire);
  if (record == 0) {
    Log("rearm failed: no record");
    return false;
  }
  const std::uint32_t count = g_activeCount.load(std::memory_order_acquire);
  if (nextPhase < 0 || static_cast<std::uint32_t>(nextPhase) >= count) {
    Log("rearm failed: next phase %d out of range", nextPhase);
    return false;
  }
  const std::uint32_t key =
      g_activeKeys[nextPhase].load(std::memory_order_acquire);
  if (!WriteRecordKey(record, key)) {
    Log("rearm failed: cannot write key 0x%X", key);
    return false;
  }

  // Put the record back into the exact dormant shape the engine cleans it to on
  // deactivation before invoking its activation routine again.
  bool ok = true;
  ok = SafeWrite<std::uint64_t>(record + kRecEntity, 0) && ok;
  ok = SafeWrite<std::uint64_t>(record + kRecExtra08, 0) && ok;
  ok = SafeWrite<std::uint64_t>(record + kRecExtra10, 0) && ok;
  ok = SafeWrite<std::uint64_t>(record + kRecExtra18, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecState, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 0, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 1, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 8, 0) && ok;  // +0x11A
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 9, 0) && ok;  // +0x11B
  ok = SafeWrite<std::uint8_t>(record + 0x12B, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + 0x12E, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecTimerFlag, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecTierTraitSuppress, 0) && ok;
  if (!ok) {
    Log("rearm failed: could not reset record fields for phase %d", nextPhase);
  }
  return ok;
}

void ActivatePreparedRecord(const char* source) {
  const std::uintptr_t record = g_record.load(std::memory_order_acquire);
  if (record == 0) {
    Log("activation skipped (%s): no record", source);
    return;
  }
  std::uint32_t key = 0;
  std::uint8_t state = 0;
  SafeRead(record + kRecKey, key);
  SafeRead(record + kRecState, state);
  const FnActivateRecord activate =
      g_activateRecord.load(std::memory_order_acquire);
  Log("activating phase %d (%s): record=0x%llX key=0x%X state=%u activate=%p",
      g_phase.load(std::memory_order_acquire), source,
      static_cast<unsigned long long>(record), key,
      static_cast<unsigned>(state), reinterpret_cast<void*>(activate));
  if (activate == nullptr) {
    Log("activation skipped (%s): activation routine unavailable", source);
    return;
  }
  activate(reinterpret_cast<void*>(record));
  SafeWrite<std::uint8_t>(record + kRecTierTraitSuppress, 0);

  std::uint8_t loaded = 0;
  std::uint32_t nowKey = 0;
  std::uintptr_t entity = 0;
  SafeRead(record + kRecState, state);
  SafeRead(record + kRecLoaded, loaded);
  SafeRead(record + kRecKey, nowKey);
  SafeRead(record, entity);
  Log("activation returned (%s): state=%u loaded=%u key=0x%X entity=0x%llX",
      source, static_cast<unsigned>(state), static_cast<unsigned>(loaded),
      nowKey, static_cast<unsigned long long>(entity));
}

void FlushPendingLootClear() {
  if (!g_pendingLootClear.load(std::memory_order_acquire)) {
    return;
  }
  if (!g_pendingLootClear.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  const int removed = bossrush_loot::ClearRemaining();
  Log("next boss spawn: cleared remaining ground loot (removed=%d)", removed);
}

// Called on the game thread (from existing hooks). Later bosses on record
// 0xDC0 get record+0x122 set to 1 and their trait enable byte cleared; keep
// record+0x122 == 0 and re-assert comp+0x37B2 = 1 plus bit 0xB for a few
// seconds after spawn so async entity init cannot leave them disabled.
void EnsureLevelBossBuffApplied() {
  if (!g_ensureLevelBossBuff.load(std::memory_order_acquire) ||
      g_phase.load(std::memory_order_acquire) <= 0 ||
      !g_preloaded.load(std::memory_order_acquire)) {
    return;
  }
  const std::uintptr_t rec = g_record.load(std::memory_order_acquire);
  if (rec == 0) {
    return;
  }

  std::uint8_t suppress = 0;
  if (SafeRead(rec + kRecTierTraitSuppress, suppress) && suppress != 0) {
    SafeWrite<std::uint8_t>(rec + kRecTierTraitSuppress, 0);
  }

  std::uintptr_t entity = 0;
  if (!SafeRead(rec, entity) || entity == 0) {
    return;
  }
  std::uintptr_t comp = 0;
  if (!SafeRead(entity + kEntityStatusComp, comp) || comp == 0) {
    return;
  }

  const std::int64_t now = NowSteadyMs();
  bool firstForEntity = false;
  if (entity != g_buffAppliedEntity.load(std::memory_order_acquire)) {
    g_buffAppliedEntity.store(entity, std::memory_order_release);
    g_buffTrackUntilMs.store(now + 5000, std::memory_order_release);
    firstForEntity = true;
  }
  if (now > g_buffTrackUntilMs.load(std::memory_order_acquire)) {
    return;
  }

  static thread_local std::int64_t lastApplyMs = 0;
  if (!firstForEntity && now - lastApplyMs < 100) {
    return;
  }
  lastApplyMs = now;

  std::uint8_t enBefore = 0;
  std::uint32_t bitsBefore = 0;
  SafeRead(comp + kCompTraitEnable, enBefore);
  SafeRead(comp + kCompTraitBits, bitsBefore);
  if (enBefore != 1) {
    SafeWrite<std::uint8_t>(comp + kCompTraitEnable, 1);
  }
  if ((bitsBefore & kTraitNiohBitMask) == 0) {
    SafeWrite<std::uint32_t>(comp + kCompTraitBits,
                             bitsBefore | kTraitNiohBitMask);
  }
  if (firstForEntity) {
    Log("level boss trait ensure (phase %d entity=0x%llX): enable %u->1 bits "
        "0x%X->0x%X",
        g_phase.load(std::memory_order_acquire),
        static_cast<unsigned long long>(entity), static_cast<unsigned>(enBefore),
        bitsBefore, bitsBefore | kTraitNiohBitMask);
  }
}

bool HookApplyDamage(void* status, int damage, std::uint8_t flagR8,
                     std::uint8_t flagR9) {
  FlushPendingLootClear();
  EnsureLevelBossBuffApplied();
  const FnApplyDamage original = g_origApplyDamage.load(std::memory_order_acquire);
  if (original == nullptr) {
    return false;
  }

  bool isOurBoss = false;
  if (status != nullptr && g_enabled.load(std::memory_order_acquire) &&
      g_preloaded.load(std::memory_order_acquire)) {
    const std::uintptr_t record = g_record.load(std::memory_order_acquire);
    if (record != 0) {
      std::uintptr_t entity = 0;
      if (SafeRead(record, entity) && entity != 0) {
        std::uintptr_t comp = 0;
        if (SafeRead(entity + kEntityStatusComp, comp) && comp != 0) {
          const std::uintptr_t statusAddress = comp + kStatusSubobjectOffset;
          isOurBoss = (reinterpret_cast<std::uintptr_t>(status) == statusAddress);
        }
      }
    }
  }

  const bool result = original(status, damage, flagR8, flagR9);

  if (isOurBoss) {
    std::uint32_t dead = 0;
    std::uint32_t hp = 1;
    SafeRead(reinterpret_cast<std::uintptr_t>(status) + kStatusDeadFlag, dead);
    SafeRead(reinterpret_cast<std::uintptr_t>(status) + kStatusHp, hp);
    if (dead == 1 || hp == 0) {
      const int nextPhase = g_phase.load(std::memory_order_acquire) + 1;
      const std::uint32_t count = g_activeCount.load(std::memory_order_acquire);
      if (static_cast<std::uint32_t>(nextPhase) < count) {
        bool expected = false;
        if (g_transitioning.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel)) {
          const std::uint32_t minSec =
              g_nextDelayMinSec.load(std::memory_order_acquire);
          std::uint32_t maxSec =
              g_nextDelayMaxSec.load(std::memory_order_acquire);
          if (maxSec < minSec) {
            maxSec = minSec;
          }
          std::uint32_t sec = 0;
          if (maxSec > 0) {
            sec = minSec + (maxSec > minSec
                                ? static_cast<std::uint32_t>(
                                      NextRandom() % (maxSec - minSec + 1))
                                : 0u);
          }
          const std::uint32_t delayMs = sec * 1000u;
          Log("boss phase %d defeated by damage %d: next phase %d key=0x%X after "
              "%u ms",
              nextPhase - 1, damage, nextPhase,
              g_activeKeys[nextPhase].load(std::memory_order_acquire), delayMs);
          if (delayMs == 0) {
            g_phase.store(nextPhase, std::memory_order_release);
            g_buffAppliedEntity.store(0, std::memory_order_release);
            if (PrepareRecordForNextBoss(nextPhase)) {
              ActivatePreparedRecord("immediate");
            }
            g_delayDeadlineMs.store(0, std::memory_order_release);
            g_transitioning.store(false, std::memory_order_release);
          } else {
            g_pendingPhase.store(nextPhase, std::memory_order_release);
            g_delayDeadlineMs.store(NowSteadyMs() + delayMs,
                                    std::memory_order_release);
          }
        }
      } else if (!g_finalLogged.exchange(true, std::memory_order_acq_rel)) {
        Log("final boss defeated by damage %d: leaving vanilla completion",
            damage);
      }
    }
  }

  return result;
}

void HookSetMissionClearFlag(std::uint32_t missionId) {
  const FnSetMissionClear original =
      g_origSetMissionClear.load(std::memory_order_acquire);
  if (ShouldHoldBossDeath()) {
    const std::uintptr_t caller =
        reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    const std::uintptr_t exeBase = g_exeBase.load(std::memory_order_acquire);
    const std::uintptr_t callerRva = caller >= exeBase ? caller - exeBase : caller;
    Log("suppressed mission clear during wait: SetMissionClear(0x%X) from "
        "exe+0x%llX",
        missionId, static_cast<unsigned long long>(callerRva));
    return;
  }
  if (original != nullptr) {
    original(missionId);
  }
}

bool HookRecordIsDieOrDying(void* record) {
  FlushPendingLootClear();
  EnsureLevelBossBuffApplied();
  const FnRecordDieOrDying original =
      g_origRecordDieOrDying.load(std::memory_order_acquire);
  bool result = original != nullptr ? original(record) : false;
  if (result && ShouldHoldBossDeath() &&
      reinterpret_cast<std::uintptr_t>(record) ==
          g_record.load(std::memory_order_acquire)) {
    return false;
  }
  return result;
}

void InstallerThread() {
  try {
    bossrush_loot::Init();
    int missingLogs = 0;
    while (!g_shutdown.load(std::memory_order_acquire) &&
           g_enabled.load(std::memory_order_acquire)) {
      bool ambiguous = false;

      if (g_recordMgrGlobal.load(std::memory_order_acquire) == 0) {
        const std::uintptr_t spawn =
            ResolveUniquePattern("spawnById", kSpawnByIdPattern, ambiguous);
        if (ambiguous) {
          Log("spawnById pattern ambiguous; stopping installer");
          return;
        }
        if (spawn != 0) {
          std::int32_t disp = 0;
          std::memcpy(&disp, reinterpret_cast<const void*>(spawn + kSpawnGlobalDispOffset),
                      sizeof(disp));
          const std::uintptr_t global =
              spawn + kSpawnGlobalRipOffset + static_cast<std::intptr_t>(disp);
          g_recordMgrGlobal.store(global, std::memory_order_release);
          Log("resolved spawnById=0x%llX -> record manager global 0x%llX",
              static_cast<unsigned long long>(spawn),
              static_cast<unsigned long long>(global));
        }
      }

      if (g_shuraGlobal.load(std::memory_order_acquire) == 0) {
        const std::uintptr_t levelBossMode = ResolveUniquePattern(
            "isLevelBossMode", kLevelBossModePattern, ambiguous);
        if (ambiguous) {
          Log("isLevelBossMode pattern ambiguous; stopping installer");
          return;
        }
        if (levelBossMode != 0) {
          std::int32_t disp = 0;
          std::memcpy(&disp,
                      reinterpret_cast<const void*>(levelBossMode +
                                                    kShuraGlobalDispOffset),
                      sizeof(disp));
          const std::uintptr_t global =
              levelBossMode + kShuraGlobalRipOffset +
              static_cast<std::intptr_t>(disp);
          g_shuraGlobal.store(global, std::memory_order_release);
          Log("resolved isLevelBossMode=0x%llX -> shura state global 0x%llX",
              static_cast<unsigned long long>(levelBossMode),
              static_cast<unsigned long long>(global));
        }
      }

      if (g_activateRecordAddr.load(std::memory_order_acquire) == 0) {
        const std::uintptr_t activate =
            ResolveUniquePattern("activateRecord", kActivateRecordPattern, ambiguous);
        if (ambiguous) {
          Log("activateRecord pattern ambiguous; stopping installer");
          return;
        }
        if (activate != 0) {
          g_activateRecordAddr.store(activate, std::memory_order_release);
          g_activateRecord.store(reinterpret_cast<FnActivateRecord>(activate),
                                 std::memory_order_release);
          Log("resolved activateRecord=0x%llX",
              static_cast<unsigned long long>(activate));
        }
      }

      if (!g_applyDamageHooked.load(std::memory_order_acquire)) {
        if (g_applyDamageAddr.load(std::memory_order_acquire) == 0) {
          const std::uintptr_t apply =
              ResolveUniquePattern("applyDamage", kApplyDamagePattern, ambiguous);
          if (ambiguous) {
            Log("applyDamage pattern ambiguous; stopping installer");
            return;
          }
          if (apply != 0) {
            g_applyDamageAddr.store(apply, std::memory_order_release);
            Log("resolved applyDamage=0x%llX",
                static_cast<unsigned long long>(apply));
          }
        }
        const std::uintptr_t apply = g_applyDamageAddr.load(std::memory_order_acquire);
        if (apply != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(apply),
              reinterpret_cast<void*>(&HookApplyDamage));
          if (hook) {
            g_origApplyDamage.store(
                reinterpret_cast<FnApplyDamage>(hook.trampoline().address()),
                std::memory_order_release);
            g_applyDamageHook = std::move(hook);
            g_applyDamageHooked.store(true, std::memory_order_release);
            Log("installed applyDamage hook at 0x%llX (orig=0x%llX)",
                static_cast<unsigned long long>(apply),
                static_cast<unsigned long long>(
                    reinterpret_cast<std::uintptr_t>(g_origApplyDamage.load())));
          } else {
            Log("create_inline failed for applyDamage=0x%llX; retrying",
                static_cast<unsigned long long>(apply));
          }
        }
      }

      if (!g_setMissionClearHooked.load(std::memory_order_acquire)) {
        if (g_setMissionClearAddr.load(std::memory_order_acquire) == 0) {
          const std::uintptr_t clearFn =
              ResolveUniquePattern("setMissionClear", kSetMissionClearPattern,
                                   ambiguous);
          if (ambiguous) {
            Log("setMissionClear pattern ambiguous; stopping installer");
            return;
          }
          if (clearFn != 0) {
            g_setMissionClearAddr.store(clearFn, std::memory_order_release);
            Log("resolved setMissionClear=0x%llX",
                static_cast<unsigned long long>(clearFn));
          }
        }
        const std::uintptr_t clearFn =
            g_setMissionClearAddr.load(std::memory_order_acquire);
        if (clearFn != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(clearFn),
              reinterpret_cast<void*>(&HookSetMissionClearFlag));
          if (hook) {
            g_origSetMissionClear.store(
                reinterpret_cast<FnSetMissionClear>(hook.trampoline().address()),
                std::memory_order_release);
            g_setMissionClearHook = std::move(hook);
            g_setMissionClearHooked.store(true, std::memory_order_release);
            Log("installed setMissionClear hook at 0x%llX",
                static_cast<unsigned long long>(clearFn));
          } else {
            Log("create_inline failed for setMissionClear=0x%llX; retrying",
                static_cast<unsigned long long>(clearFn));
          }
        }
      }

      if (!g_recordDieOrDyingHooked.load(std::memory_order_acquire)) {
        if (g_recordDieOrDyingAddr.load(std::memory_order_acquire) == 0) {
          const std::uintptr_t dieFn = ResolveUniquePattern(
              "recordDieOrDying", kRecordDieOrDyingPattern, ambiguous);
          if (ambiguous) {
            Log("recordDieOrDying pattern ambiguous; stopping installer");
            return;
          }
          if (dieFn != 0) {
            g_recordDieOrDyingAddr.store(dieFn, std::memory_order_release);
            Log("resolved recordDieOrDying=0x%llX",
                static_cast<unsigned long long>(dieFn));
          }
        }
        const std::uintptr_t dieFn =
            g_recordDieOrDyingAddr.load(std::memory_order_acquire);
        if (dieFn != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(dieFn),
              reinterpret_cast<void*>(&HookRecordIsDieOrDying));
          if (hook) {
            g_origRecordDieOrDying.store(
                reinterpret_cast<FnRecordDieOrDying>(
                    hook.trampoline().address()),
                std::memory_order_release);
            g_recordDieOrDyingHook = std::move(hook);
            g_recordDieOrDyingHooked.store(true, std::memory_order_release);
            Log("installed recordDieOrDying hook at 0x%llX",
                static_cast<unsigned long long>(dieFn));
          } else {
            Log("create_inline failed for recordDieOrDying=0x%llX; retrying",
                static_cast<unsigned long long>(dieFn));
          }
        }
      }

      const bool allReady =
          g_recordMgrGlobal.load(std::memory_order_acquire) != 0 &&
          g_shuraGlobal.load(std::memory_order_acquire) != 0 &&
          g_activateRecordAddr.load(std::memory_order_acquire) != 0 &&
          g_applyDamageHooked.load(std::memory_order_acquire) &&
          g_setMissionClearHooked.load(std::memory_order_acquire) &&
          g_recordDieOrDyingHooked.load(std::memory_order_acquire);
      if (allReady) {
        if (!g_hooksReadyLogged.exchange(true, std::memory_order_acq_rel)) {
          Log("all code hooks ready");
        }
        return;
      }

      if (++missingLogs % 20 == 0) {
        Log("still resolving patterns (global=%d shura=%d activate=%d "
            "applyHooked=%d clearHooked=%d dieHooked=%d)",
            g_recordMgrGlobal.load(std::memory_order_acquire) != 0,
            g_shuraGlobal.load(std::memory_order_acquire) != 0,
            g_activateRecordAddr.load(std::memory_order_acquire) != 0,
            g_applyDamageHooked.load(std::memory_order_acquire),
            g_setMissionClearHooked.load(std::memory_order_acquire),
            g_recordDieOrDyingHooked.load(std::memory_order_acquire));
      }
      Sleep(500);
    }
  } catch (...) {
    Log("InstallerThread terminated by an exception");
  }
}

std::string ConfigFilePath(const Nioh3PluginInitializeParam* param) {
  std::string dir;
  if (param != nullptr && param->plugins_dir != nullptr) {
    dir = param->plugins_dir;
  }
  while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) {
    dir.pop_back();
  }
  if (dir.empty()) {
    dir = "plugins";
  }
  return dir + "\\BossRush.ini";
}

std::string MakePluginFile(const Nioh3PluginInitializeParam* param, const char* file) {
  std::string dir;
  if (param != nullptr && param->plugins_dir != nullptr) {
    dir = param->plugins_dir;
  }
  while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) {
    dir.pop_back();
  }
  if (dir.empty()) {
    dir = "plugins";
  }
  return dir + "\\" + file;
}

}  // namespace

extern "C" __declspec(dllexport) bool nioh3_plugin_initialize(
    const Nioh3PluginInitializeParam* param) {
  try {
    if (param != nullptr) {
      g_logPath = MakePluginFile(param, "BossRush.log");
    }
    Log("initializing BossRush (game=%s)",
        (param && param->game_version_string) ? param->game_version_string : "?");

    if (param == nullptr) {
      Log("null host parameter; disabled");
      return true;
    }
    const std::string iniPath = ConfigFilePath(param);
    char enabledText[32]{};
    GetPrivateProfileStringA(kConfigSection, "Enabled", "1", enabledText,
                             static_cast<DWORD>(sizeof(enabledText)), iniPath.c_str());
    const bool enabled = std::strcmp(enabledText, "0") != 0;
    g_enabled.store(enabled, std::memory_order_release);

    char recordIdText[64]{};
    GetPrivateProfileStringA(kConfigSection, "SpawnRecordId", "0", recordIdText,
                             static_cast<DWORD>(sizeof(recordIdText)), iniPath.c_str());
    const unsigned long recordId =
        std::strtoul(recordIdText, nullptr, 0);
    g_recordId.store(static_cast<std::uint32_t>(recordId),
                     std::memory_order_release);

    char randomText[32]{};
    GetPrivateProfileStringA(kConfigSection, "RandomPerRoom", "3", randomText,
                             static_cast<DWORD>(sizeof(randomText)), iniPath.c_str());
    const unsigned long randomPerRoom = std::strtoul(randomText, nullptr, 0);
    g_randomPerRoom.store(static_cast<std::uint32_t>(std::min<unsigned long>(
                              randomPerRoom, kMaxBossKeys)),
                          std::memory_order_release);

    char floorOnlyText[32]{};
    GetPrivateProfileStringA(kConfigSection, "FloorMasterOnly", "1",
                             floorOnlyText, static_cast<DWORD>(sizeof(floorOnlyText)),
                             iniPath.c_str());
    g_floorMasterOnly.store(std::strcmp(floorOnlyText, "0") != 0,
                            std::memory_order_release);

    g_exeBase.store(reinterpret_cast<std::uintptr_t>(GetModuleHandleA(nullptr)),
                    std::memory_order_release);

    char minDelayText[32]{};
    GetPrivateProfileStringA(kConfigSection, "NextBossDelayMinSec", "5",
                             minDelayText, static_cast<DWORD>(sizeof(minDelayText)),
                             iniPath.c_str());
    char maxDelayText[32]{};
    GetPrivateProfileStringA(kConfigSection, "NextBossDelayMaxSec", "10",
                             maxDelayText, static_cast<DWORD>(sizeof(maxDelayText)),
                             iniPath.c_str());
    g_nextDelayMinSec.store(static_cast<std::uint32_t>(std::min<unsigned long>(
                                std::strtoul(minDelayText, nullptr, 0), 300)),
                            std::memory_order_release);
    g_nextDelayMaxSec.store(static_cast<std::uint32_t>(std::min<unsigned long>(
                                std::strtoul(maxDelayText, nullptr, 0), 300)),
                            std::memory_order_release);

    char clearLootText[32]{};
    GetPrivateProfileStringA(kConfigSection, "ClearLootOnNextBoss", "1",
                             clearLootText, static_cast<DWORD>(sizeof(clearLootText)),
                             iniPath.c_str());
    g_clearLootOnNextBoss.store(std::strcmp(clearLootText, "0") != 0,
                                std::memory_order_release);

    char keysText[16384]{};
    GetPrivateProfileStringA(kConfigSection, "BossKeys",
                             "0xA263C,0x782F6,0xC76B4", keysText,
                             static_cast<DWORD>(sizeof(keysText)), iniPath.c_str());
    std::vector<std::uint32_t> keys;
    {
      const char* p = keysText;
      while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',' || *p == ';') {
          ++p;
        }
        if (!*p) {
          break;
        }
        char* end = nullptr;
        const unsigned long long value = std::strtoull(p, &end, 0);
        if (end == p) {
          while (*p && *p != ',' && *p != ';') {
            ++p;
          }
          continue;
        }
        if (value != 0 && value <= 0xFFFFFFFFull &&
            keys.size() < kMaxBossPoolKeys) {
          keys.push_back(static_cast<std::uint32_t>(value));
        }
        p = end;
      }
    }
    for (std::size_t i = 0; i < kMaxBossPoolKeys; ++i) {
      g_bossKeys[i].store(i < keys.size() ? keys[i] : 0, std::memory_order_release);
    }
    g_bossKeyCount.store(keys.size(), std::memory_order_release);

    const std::uint64_t seed =
        static_cast<std::uint64_t>(GetTickCount64()) ^
        (static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) ^
        reinterpret_cast<std::uintptr_t>(&g_rngState) ^
        static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
    g_rngState.store(seed != 0 ? seed : 0x9E3779B97F4A7C15ull,
                     std::memory_order_release);

    Log("config=%s enabled=%d recordId=0x%X bossKeys=%zu randomPerRoom=%u "
        "floorMasterOnly=%d nextDelay=%u-%u sec",
        iniPath.c_str(), enabled ? 1 : 0,
        g_recordId.load(std::memory_order_acquire), keys.size(),
        g_randomPerRoom.load(std::memory_order_acquire),
        g_floorMasterOnly.load(std::memory_order_acquire) ? 1 : 0,
        g_nextDelayMinSec.load(std::memory_order_acquire),
        g_nextDelayMaxSec.load(std::memory_order_acquire));

    if (!enabled) {
      Log("disabled by config");
      return true;
    }
    if (keys.empty()) {
      Log("no BossKeys configured; disabled");
      return true;
    }

    bossrush_loot::SetLogger(&Log);
    char lvlBuffText[32]{};
    GetPrivateProfileStringA(kConfigSection, "EnsureLevelBossBuff", "1",
                             lvlBuffText, static_cast<DWORD>(sizeof(lvlBuffText)),
                             iniPath.c_str());
    g_ensureLevelBossBuff.store(std::strcmp(lvlBuffText, "0") != 0,
                                std::memory_order_release);

    std::thread(InstallerThread).detach();
    std::thread(RecordWorker).detach();
    Log("worker threads started");
    return true;
  } catch (const std::exception& e) {
    _MESSAGE("%s: initialization exception: %s", kPluginName, e.what());
    return true;
  } catch (...) {
    _MESSAGE("%s: initialization unknown exception", kPluginName);
    return true;
  }
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(module);
  } else if (reason == DLL_PROCESS_DETACH) {
    g_shutdown.store(true, std::memory_order_release);
  }
  (void)reserved;
  return TRUE;
}
