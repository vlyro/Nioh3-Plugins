#pragma once

#define NOMINMAX
#include <Windows.h>

#include <LogUtils.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace bossrush {

inline constexpr const char* kPluginName = "BossRush";
inline constexpr const char* kConfigSection = "BossRush";

inline constexpr std::uint64_t kPackedGroup3Base = 0x300000000ull;
inline constexpr std::size_t kMaxBossPoolKeys = 256;
inline constexpr std::size_t kMaxBossKeys = 16;
inline constexpr std::uint32_t kFloorMasterRecordId = 0xDC0;

// Spawn-record layout (Nioh 3 v3.0.2.0).
inline constexpr std::uintptr_t kRecEntity = 0x00;
inline constexpr std::uintptr_t kRecKey = 0x28;
inline constexpr std::uintptr_t kRecPackedKey = 0x30;
inline constexpr std::uintptr_t kRecState = 0x52;
inline constexpr std::uintptr_t kRecActiveFlags = 0x112;
inline constexpr std::uintptr_t kRecLoaded = 0x118;
inline constexpr std::uintptr_t kRecTierTraitEligible = 0x121;
inline constexpr std::uintptr_t kRecTierTraitSuppress = 0x122;
inline constexpr std::uintptr_t kRecCreateFlag = 0x126;
inline constexpr std::uintptr_t kRecTimerFlag = 0x17C;

// Entity / status-object layout.
inline constexpr std::uintptr_t kEntityStatusComp = 0x3A0;
inline constexpr std::uintptr_t kStatusSubobjectOffset = 0x38;
inline constexpr std::uintptr_t kStatusDeadFlag = 0x10;
inline constexpr std::uintptr_t kStatusHp = 0x20;

// Difficulty trait ("一難") flags: bit 0xB of comp+0x37B4 drives status 0x40
// (仁王一難); comp+0x37B2 is the enable byte forced to 0 while record+0x122 != 0.
inline constexpr std::uintptr_t kCompTraitEnable = 0x37B2;
inline constexpr std::uintptr_t kCompTraitBits = 0x37B4;
inline constexpr std::uint32_t kTraitNiohBitMask = 0x800;

inline constexpr std::uintptr_t kMgrCanActivateOffset = 0x2691;
inline constexpr std::uintptr_t kMgrClearStateOffset = 0x2725;
inline constexpr std::uintptr_t kShuraActiveOffset = 0x3026;
inline constexpr std::uintptr_t kShuraLevelOffset = 0x4C;
inline constexpr std::uintptr_t kShuraModeOffset = 0x4D;

using FnApplyDamage = bool (*)(void* status, int damage, std::uint8_t flagR8,
                              std::uint8_t flagR9);
using FnActivateRecord = void (*)(void* record);
using FnSetMissionClear = void (*)(std::uint32_t missionId);
using FnRecordDieOrDying = bool (*)(void* record);
using FnDeactivateRecord = void (*)(void* record);
using FnSpawnFactory = void* (*)(void* params);
using FnSyncRecordKey = void (*)(void* record);
using FnApplyTierParams = void (*)(void* entity, std::uint32_t edxArg,
                                  std::uint8_t flagR8, std::uint8_t flagR9);

struct State {
  std::atomic_bool shutdown{false};
  std::atomic_bool enabled{false};
  std::atomic<std::uint32_t> recordId{0};

  std::atomic<std::uint32_t> bossKeys[kMaxBossPoolKeys]{};
  std::atomic<float> bossWeights[kMaxBossPoolKeys]{};
  std::atomic<std::uint32_t> bossKeyCount{0};
  std::atomic<std::uint32_t> activeKeys[kMaxBossKeys]{};
  std::atomic<std::uint32_t> activeCount{0};
  std::atomic<std::uint32_t> randomPerRoom{0};
  std::atomic<float> bossWeightDecay{0.5f};
  std::atomic<std::uint64_t> rngState{0x9E3779B97F4A7C15ull};
  std::atomic_bool floorMasterOnly{true};
  // 0 = undecided, 1 = randomize this room, 2 = leave vanilla.
  std::atomic_int roomMode{0};

  std::atomic<std::uintptr_t> recordMgrGlobal{0};
  std::atomic<std::uintptr_t> shuraGlobal{0};
  std::atomic<std::uintptr_t> exeBase{0};
  std::atomic<FnActivateRecord> activateRecord{nullptr};
  std::atomic<FnDeactivateRecord> deactivateRecord{nullptr};

  std::atomic<FnApplyDamage> origApplyDamage{nullptr};
  std::atomic<FnSetMissionClear> origSetMissionClear{nullptr};
  std::atomic<FnRecordDieOrDying> origRecordDieOrDying{nullptr};
  std::atomic<FnSpawnFactory> origSpawnFactory{nullptr};
  std::atomic<FnSyncRecordKey> origSyncRecordKey{nullptr};
  std::atomic<FnApplyTierParams> applyTierParams{nullptr};
  std::atomic_bool applyDamageHooked{false};
  std::atomic_bool setMissionClearHooked{false};
  std::atomic_bool recordDieOrDyingHooked{false};
  std::atomic_bool spawnFactoryHooked{false};
  std::atomic_bool syncRecordKeyHooked{false};

  std::atomic_bool ensureLevelBossBuff{true};
  std::atomic<std::uintptr_t> buffAppliedEntity{0};
  std::atomic<std::int64_t> buffTrackUntilMs{0};

  std::atomic<std::uint32_t> nextDelayMinSec{5};
  std::atomic<std::uint32_t> nextDelayMaxSec{10};
  std::atomic_int pendingPhase{0};
  std::atomic<std::int64_t> delayDeadlineMs{0};
  std::atomic_bool clearLootOnNextBoss{true};
  std::atomic_bool pendingLootClear{false};

  std::atomic<std::uintptr_t> record{0};
  std::atomic_bool preloaded{false};
  std::atomic_int phase{0};
  std::atomic_bool transitioning{false};
  std::atomic_bool missionDone{false};
  std::atomic_bool preloadAborted{false};
};

inline State g{};

// Single log destination via common_lib spdlog -> <game>/logs/BossRush.log.
inline void Log(const char* fmt, ...) {
  char msg[1024]{};
  va_list args;
  va_start(args, fmt);
  std::vsnprintf(msg, sizeof(msg), fmt, args);
  va_end(args);
  _MESSAGE("%s: %s", kPluginName, msg);
}

inline bool IsRangeReadable(std::uintptr_t address, std::size_t size) {
  if (address == 0 || size == 0 || address + size < address) {
    return false;
  }
  std::uintptr_t cur = address;
  const std::uintptr_t end = address + size;
  while (cur < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
      return false;
    }
    if (mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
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

inline bool IsRangeWritable(std::uintptr_t address, std::size_t size) {
  if (address == 0 || size == 0 || address + size < address) {
    return false;
  }
  std::uintptr_t cur = address;
  const std::uintptr_t end = address + size;
  while (cur < end) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
      return false;
    }
    if (mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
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
inline bool SafeRead(std::uintptr_t address, T& out) {
  if (!IsRangeReadable(address, sizeof(T))) {
    return false;
  }
  std::memcpy(&out, reinterpret_cast<const void*>(address), sizeof(T));
  return true;
}

template <typename T>
inline bool SafeWrite(std::uintptr_t address, const T& value) {
  if (!IsRangeWritable(address, sizeof(T))) {
    return false;
  }
  std::memcpy(reinterpret_cast<void*>(address), &value, sizeof(T));
  return true;
}

inline std::int64_t NowSteadyMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline std::uint64_t NextRandom() {
  std::uint64_t x = g.rngState.load(std::memory_order_relaxed);
  do {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  } while (x == 0);
  g.rngState.store(x, std::memory_order_relaxed);
  return x;
}

inline bool ShouldHoldBossDeath() {
  const std::int64_t deadline = g.delayDeadlineMs.load(std::memory_order_acquire);
  return g.enabled.load(std::memory_order_acquire) &&
         g.transitioning.load(std::memory_order_acquire) && deadline > 0 &&
         NowSteadyMs() <= deadline + 30000;
}

}  // namespace bossrush
