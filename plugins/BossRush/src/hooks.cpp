#include "hooks.h"

#include "bossrush.h"
#include "loot_clear.h"
#include "records.h"
#include "resolver.h"

#include <cstring>
#include <intrin.h>
#include <safetyhook.hpp>

namespace bossrush {
namespace {

constexpr const char kApplyDamagePattern[] =
    "48 89 5C 24 08 57 48 83 EC 20 83 79 10 01 48 8B D9 48 63 FA "
    "75 04 32 C0 EB 4D 8B 43 20 33 C9 2B C7 89 4B 48 85 C0 7E 05 "
    "48 63 D0 EB 10 45 84 C0";
constexpr std::uintptr_t kApplyDamageRva = 0xA97408;

constexpr const char kActivateRecordPattern[] =
    "40 53 48 83 EC 20 48 8B D9 C6 81 12 01 00 00 01 33 C9 88 8B 13 01 00 00 "
    "38 4B 52 75 22 48 8B 05 ?? ?? ?? ?? 48 8B 10 38 8A 91 26 00 00 74 10";
constexpr std::uintptr_t kActivateRecordRva = 0x7388BC;

constexpr const char kSpawnByIdPattern[] =
    "48 89 5C 24 08 55 56 57 41 56 41 57 48 8D 6C 24 F0 48 81 EC 10 01 00 00 "
    "8B D9 8B D1 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 45 33 FF 48 8B F8 48 85 C0";
constexpr std::uintptr_t kSpawnByIdRva = 0x1E26BB0;
constexpr std::size_t kSpawnGlobalDispOffset = 31;
constexpr std::size_t kSpawnGlobalRipOffset = 35;

constexpr const char kLevelBossModePattern[] =
    "48 81 EC 58 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 "
    "48 89 84 24 40 01 00 00 48 8B D1 48 8D 4C 24 30 E8 ?? ?? ?? ?? "
    "48 8B 05 ?? ?? ?? ?? 32 D2 48 8B 08 38 91 26 30 00 00 74 13 "
    "48 8B 05 ?? ?? ?? ?? 48 8B 48 08 80 79 4D 03 75 02 B2 01 88 54 24 20";
constexpr std::uintptr_t kIsLevelBossModeRva = 0x26630D4;
constexpr std::size_t kShuraGlobalDispOffset = 0x3D;
constexpr std::size_t kShuraGlobalRipOffset = 0x41;

constexpr const char kSetMissionClearPattern[] =
    "48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 48 89 78 20 "
    "41 54 41 56 41 57 48 81 EC B0 00 00 00 8B F9 8B D1 "
    "48 8B 0D ?? ?? ?? ?? 48 8B 09 E8";
constexpr std::uintptr_t kSetMissionClearRva = 0x1E365D0;

constexpr const char kRecordDieOrDyingPattern[] =
    "48 8B 01 48 85 C0 75 ?? 8A 81 1B 01 00 00 C3 48 8B C8 E9 ?? ?? ?? ??";
constexpr std::uintptr_t kRecordDieOrDyingRva = 0x738608;

// ApplyTierParams(entity, edxArg, flagR8, flagR9): native Shura tier params &
// difficulty trait bit setup (sets bits 7/8 and bit 14/15 in comp+0x37B4).
constexpr const char kApplyTierParamsPattern[] =
    "48 85 C9 0F 84 ?? ?? ?? ?? 48 8B C4 48 89 58 08 48 89 68 10 48 89 70 20 "
    "44 88 40 18 57 41 54 41 55";
constexpr std::uintptr_t kApplyTierParamsRva = 0x2303FD4;

// Low-level character spawn factory entry (single argument: rcx = params, where
// params+0x00 is u32 spawn key and params+0x04 is u32 spawn record ID). Entry
// itself moves params to rdx, loads factory mgr into rcx and jumps to 0x3C2AA8.
constexpr const char kSpawnFactoryPattern[] =
    "48 8B D1 48 8B 0D ?? ?? ?? ?? 48 85 C9 0F 85 ?? ?? ?? ?? "
    "33 C0 C3 CC CC 83 7A 04 00";
constexpr std::uintptr_t kSpawnFactoryRva = 0x3C2924;

// Restores record+0x28/+0x30 to initial source key without touching +0x118.
constexpr const char kSyncRecordKeyPattern[] =
    "48 83 EC 28 48 8B 81 98 00 00 00 48 85 C0 74 ?? 8B 50 04 EB ?? "
    "48 8B 81 A8 00 00 00 48 85 C0 75 ?? 48 8B 81 B8 00 00 00 48 85 C0 74 ?? "
    "8B 10 E8 ?? ?? ?? ?? 48 83 C4 28 C3";
constexpr std::uintptr_t kSyncRecordKeyRva = 0x1E3C2D0;

constexpr const char kDeactivateRecordPattern[] =
    "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 80 B9 18 01 00 00 00";
constexpr std::uintptr_t kDeactivateRecordRva = 0x1E388F4;

safetyhook::InlineHook g_applyDamageHook;
safetyhook::InlineHook g_setMissionClearHook;
safetyhook::InlineHook g_recordDieOrDyingHook;
safetyhook::InlineHook g_spawnFactoryHook;
safetyhook::InlineHook g_syncRecordKeyHook;

std::uint32_t CurrentPhaseBossKey(std::uint32_t fallbackKey) {
  const std::uint32_t count = g.activeCount.load(std::memory_order_acquire);
  int idx = g.phase.load(std::memory_order_acquire);
  if (g.transitioning.load(std::memory_order_acquire)) {
    const int pend = g.pendingPhase.load(std::memory_order_acquire);
    if (pend >= 0 && pend < static_cast<int>(count)) idx = pend;
  }
  const std::uint32_t want =
      (idx >= 0 && static_cast<std::uint32_t>(idx) < count &&
       static_cast<std::uint32_t>(idx) < kMaxBossKeys)
          ? g.activeKeys[idx].load(std::memory_order_acquire)
          : 0;
  return want != 0 ? want : fallbackKey;
}

bool HookApplyDamage(void* status, int damage, std::uint8_t flagR8,
                     std::uint8_t flagR9) {
  FlushPendingLootClear();
  EnsureLevelBossBuffApplied();
  const FnApplyDamage original = g.origApplyDamage.load(std::memory_order_acquire);
  if (original == nullptr) return false;

  bool isOurBoss = false;
  if (status != nullptr && g.enabled.load(std::memory_order_acquire) &&
      g.preloaded.load(std::memory_order_acquire)) {
    std::uintptr_t entity = 0, comp = 0;
    const std::uintptr_t record = g.record.load(std::memory_order_acquire);
    if (record != 0 && SafeRead(record, entity) && entity != 0 &&
        SafeRead(entity + kEntityStatusComp, comp) && comp != 0) {
      isOurBoss =
          (reinterpret_cast<std::uintptr_t>(status) ==
           comp + kStatusSubobjectOffset);
    }
  }

  const bool result = original(status, damage, flagR8, flagR9);
  if (!isOurBoss) return result;

  std::uint32_t dead = 0, hp = 1;
  const std::uintptr_t stAddr = reinterpret_cast<std::uintptr_t>(status);
  SafeRead(stAddr + kStatusDeadFlag, dead);
  SafeRead(stAddr + kStatusHp, hp);
  if (dead != 1 && hp != 0) return result;

  const int nextPhase = g.phase.load(std::memory_order_acquire) + 1;
  const std::uint32_t count = g.activeCount.load(std::memory_order_acquire);
  if (static_cast<std::uint32_t>(nextPhase) >= count) {
    // Final boss: hand over to vanilla completion and seal the room so the
    // worker never re-arms/reloads the record during mission teardown.
    g.missionDone.store(true, std::memory_order_release);
    g.transitioning.store(false, std::memory_order_release);
    g.delayDeadlineMs.store(0, std::memory_order_release);
    if (g.phase.exchange(count, std::memory_order_acq_rel) < count) {
      Log("final boss defeated by damage %d: leaving vanilla completion", damage);
    }
    return result;
  }

  bool expected = false;
  if (!g.transitioning.compare_exchange_strong(expected, true,
                                                std::memory_order_acq_rel)) {
    return result;
  }
  const std::uint32_t minSec = g.nextDelayMinSec.load(std::memory_order_acquire);
  std::uint32_t maxSec = g.nextDelayMaxSec.load(std::memory_order_acquire);
  if (maxSec < minSec) maxSec = minSec;
  std::uint32_t sec = 0;
  if (maxSec > 0) {
    sec = minSec + static_cast<std::uint32_t>(
                       NextRandom() % (maxSec - minSec + 1));
  }
  const std::uint32_t delayMs = sec * 1000u;
  Log("boss phase %d defeated by damage %d: next phase %d key=0x%X after %u ms",
      nextPhase - 1, damage, nextPhase,
      g.activeKeys[nextPhase].load(std::memory_order_acquire), delayMs);

  if (delayMs > 0) {
    g.pendingPhase.store(nextPhase, std::memory_order_release);
    g.delayDeadlineMs.store(NowSteadyMs() + delayMs, std::memory_order_release);
  } else {
    StartImmediateNextBoss(nextPhase);
  }
  return result;
}

void HookSetMissionClearFlag(std::uint32_t missionId) {
  const FnSetMissionClear original =
      g.origSetMissionClear.load(std::memory_order_acquire);
  if (ShouldHoldBossDeath()) {
    const std::uintptr_t caller =
        reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    const std::uintptr_t exeBase = g.exeBase.load(std::memory_order_acquire);
    const std::uintptr_t callerRva = caller >= exeBase ? caller - exeBase : caller;
    Log("suppressed mission clear during wait: SetMissionClear(0x%X) from "
        "exe+0x%llX",
        missionId, static_cast<unsigned long long>(callerRva));
    return;
  }
  if (original != nullptr) original(missionId);
}

bool HookRecordIsDieOrDying(void* record) {
  FlushPendingLootClear();
  EnsureLevelBossBuffApplied();
  const FnRecordDieOrDying original =
      g.origRecordDieOrDying.load(std::memory_order_acquire);
  const bool result = original != nullptr ? original(record) : false;
  if (result && ShouldHoldBossDeath() &&
      reinterpret_cast<std::uintptr_t>(record) ==
          g.record.load(std::memory_order_acquire)) {
    return false;
  }
  return result;
}

void* HookSpawnFactory(void* params) {
  const FnSpawnFactory original =
      g.origSpawnFactory.load(std::memory_order_acquire);
  if (original == nullptr) return nullptr;

  const std::uintptr_t paramAddr = reinterpret_cast<std::uintptr_t>(params);
  const std::uintptr_t targetRec = g.record.load(std::memory_order_acquire);
  std::uint32_t paramRecId = 0, targetRecId = 0, origParamKey = 0;
  if (paramAddr != 0) SafeRead(paramAddr + 4, paramRecId);
  if (targetRec != 0) {
    SafeRead(targetRec + 0x20, targetRecId);
    SafeRead(paramAddr, origParamKey);
  }
  const bool isTarget =
      (paramAddr != 0 && paramRecId != 0 && paramRecId == targetRecId);
  bool swapKey = false;
  std::uint32_t wantKey = origParamKey;
  if (isTarget && g.enabled.load(std::memory_order_acquire) &&
      g.preloaded.load(std::memory_order_acquire) &&
      !g.missionDone.load(std::memory_order_acquire)) {
    // Fallback only: normal paths already carry wantKey via record+0x28.
    wantKey = CurrentPhaseBossKey(origParamKey);
    swapKey = (wantKey != origParamKey);
  }

  if (swapKey) SafeWrite<std::uint32_t>(paramAddr, wantKey);
  void* ent = original(params);
  if (swapKey) SafeWrite<std::uint32_t>(paramAddr, origParamKey);
  if (isTarget) {
    const std::uintptr_t caller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    const std::uintptr_t exeBase = g.exeBase.load(std::memory_order_acquire);
    Log("spawn factory: recordId=0x%X key 0x%X -> 0x%X (preloaded=%d phase=%d "
        "trans=%d ent=0x%llX caller=0x%llX)",
        paramRecId, origParamKey, wantKey,
        static_cast<int>(g.preloaded.load(std::memory_order_acquire)),
        g.phase.load(std::memory_order_acquire),
        static_cast<int>(g.transitioning.load(std::memory_order_acquire)),
        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ent)),
        static_cast<unsigned long long>(caller >= exeBase ? caller - exeBase
                                                          : caller));
  }
  return ent;
}

void HookSyncRecordKeyFromSource(void* record) {
  const FnSyncRecordKey original =
      g.origSyncRecordKey.load(std::memory_order_acquire);
  if (original != nullptr) original(record);

  const std::uintptr_t rec = reinterpret_cast<std::uintptr_t>(record);
  if (rec == 0 || !g.enabled.load(std::memory_order_acquire) ||
      !g.preloaded.load(std::memory_order_acquire) ||
      g.missionDone.load(std::memory_order_acquire) ||
      rec != g.record.load(std::memory_order_acquire)) {
    return;
  }
  std::uint32_t srcKey = 0;
  if (!SafeRead(rec + kRecKey, srcKey)) return;
  const std::uint32_t wantKey = CurrentPhaseBossKey(srcKey);
  if (wantKey != srcKey) {
    const std::uint64_t packed =
        kPackedGroup3Base | static_cast<std::uint64_t>(wantKey);
    if (SafeWrite<std::uint32_t>(rec + kRecKey, wantKey) &&
        SafeWrite<std::uint64_t>(rec + kRecPackedKey, packed)) {
      Log("sync record key: source 0x%X -> phase key 0x%X (phase=%d)",
          srcKey, wantKey, g.phase.load(std::memory_order_acquire));
    }
  }
}

bool ReadRipGlobal(std::uintptr_t func, std::size_t dispOffset,
                   std::size_t ripOffset, std::uintptr_t& out) {
  std::int32_t disp = 0;
  if (!SafeRead(func + dispOffset, disp)) return false;
  out = func + ripOffset + static_cast<std::intptr_t>(disp);
  return out != 0;
}

}  // namespace

void InstallerThread() {
  try {
    bossrush_loot::Init();
    int missingLogs = 0;

    while (!g.shutdown.load(std::memory_order_acquire) &&
           g.enabled.load(std::memory_order_acquire)) {
      bool ambiguous = false;

      if (g.recordMgrGlobal.load(std::memory_order_acquire) == 0) {
        const std::uintptr_t spawn = ResolveCodeAddress(
            "spawnById", kSpawnByIdPattern, kSpawnByIdRva, ambiguous);
        if (ambiguous) return;
        if (spawn != 0) {
          std::uintptr_t global = 0;
          if (ReadRipGlobal(spawn, kSpawnGlobalDispOffset, kSpawnGlobalRipOffset,
                            global)) {
            g.recordMgrGlobal.store(global, std::memory_order_release);
            Log("resolved spawnById=0x%llX -> record manager global 0x%llX",
                static_cast<unsigned long long>(spawn),
                static_cast<unsigned long long>(global));
          }
        }
      }

      if (g.shuraGlobal.load(std::memory_order_acquire) == 0) {
        const std::uintptr_t modeFn = ResolveCodeAddress(
            "isLevelBossMode", kLevelBossModePattern, kIsLevelBossModeRva,
            ambiguous);
        if (ambiguous) return;
        if (modeFn != 0) {
          std::uintptr_t global = 0;
          if (ReadRipGlobal(modeFn, kShuraGlobalDispOffset, kShuraGlobalRipOffset,
                            global)) {
            g.shuraGlobal.store(global, std::memory_order_release);
            Log("resolved isLevelBossMode=0x%llX -> shura state global 0x%llX",
                static_cast<unsigned long long>(modeFn),
                static_cast<unsigned long long>(global));
          }
        }
      }

      if (g.activateRecord.load(std::memory_order_acquire) == nullptr) {
        const std::uintptr_t fn = ResolveCodeAddress(
            "activateRecord", kActivateRecordPattern, kActivateRecordRva,
            ambiguous);
        if (ambiguous) return;
        if (fn != 0) {
          g.activateRecord.store(reinterpret_cast<FnActivateRecord>(fn),
                                 std::memory_order_release);
          Log("resolved activateRecord=0x%llX", static_cast<unsigned long long>(fn));
        }
      }

      if (g.applyTierParams.load(std::memory_order_acquire) == nullptr) {
        bool tierAmbiguous = false;
        const std::uintptr_t fn = ResolveCodeAddress(
            "applyTierParams", kApplyTierParamsPattern, kApplyTierParamsRva,
            tierAmbiguous);
        if (fn != 0) {
          g.applyTierParams.store(reinterpret_cast<FnApplyTierParams>(fn),
                                  std::memory_order_release);
          Log("resolved applyTierParams=0x%llX",
              static_cast<unsigned long long>(fn));
        }
      }

      if (!g.applyDamageHooked.load(std::memory_order_acquire)) {
        const std::uintptr_t fn = ResolveCodeAddress(
            "applyDamage", kApplyDamagePattern, kApplyDamageRva, ambiguous);
        if (ambiguous) return;
        if (fn != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(fn),
              reinterpret_cast<void*>(&HookApplyDamage));
          if (hook) {
            g.origApplyDamage.store(
                reinterpret_cast<FnApplyDamage>(hook.trampoline().address()),
                std::memory_order_release);
            g_applyDamageHook = std::move(hook);
            g.applyDamageHooked.store(true, std::memory_order_release);
            Log("installed applyDamage hook at 0x%llX",
                static_cast<unsigned long long>(fn));
          }
        }
      }

      if (!g.setMissionClearHooked.load(std::memory_order_acquire)) {
        const std::uintptr_t fn = ResolveCodeAddress(
            "setMissionClear", kSetMissionClearPattern, kSetMissionClearRva,
            ambiguous);
        if (ambiguous) return;
        if (fn != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(fn),
              reinterpret_cast<void*>(&HookSetMissionClearFlag));
          if (hook) {
            g.origSetMissionClear.store(
                reinterpret_cast<FnSetMissionClear>(hook.trampoline().address()),
                std::memory_order_release);
            g_setMissionClearHook = std::move(hook);
            g.setMissionClearHooked.store(true, std::memory_order_release);
            Log("installed setMissionClear hook at 0x%llX",
                static_cast<unsigned long long>(fn));
          }
        }
      }

      if (!g.recordDieOrDyingHooked.load(std::memory_order_acquire)) {
        const std::uintptr_t fn = ResolveCodeAddress(
            "recordDieOrDying", kRecordDieOrDyingPattern, kRecordDieOrDyingRva,
            ambiguous);
        if (ambiguous) return;
        if (fn != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(fn),
              reinterpret_cast<void*>(&HookRecordIsDieOrDying));
          if (hook) {
            g.origRecordDieOrDying.store(
                reinterpret_cast<FnRecordDieOrDying>(
                    hook.trampoline().address()),
                std::memory_order_release);
            g_recordDieOrDyingHook = std::move(hook);
            g.recordDieOrDyingHooked.store(true, std::memory_order_release);
            Log("installed recordDieOrDying hook at 0x%llX",
                static_cast<unsigned long long>(fn));
          }
        }
      }

      if (!g.spawnFactoryHooked.load(std::memory_order_acquire)) {
        const std::uintptr_t fn = ResolveCodeAddress(
            "spawnFactory", kSpawnFactoryPattern, kSpawnFactoryRva, ambiguous);
        if (ambiguous) return;
        if (fn != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(fn),
              reinterpret_cast<void*>(&HookSpawnFactory));
          if (hook) {
            g.origSpawnFactory.store(
                reinterpret_cast<FnSpawnFactory>(hook.trampoline().address()),
                std::memory_order_release);
            g_spawnFactoryHook = std::move(hook);
            g.spawnFactoryHooked.store(true, std::memory_order_release);
            Log("installed spawnFactory hook at 0x%llX",
                static_cast<unsigned long long>(fn));
          }
        }
      }

      if (!g.syncRecordKeyHooked.load(std::memory_order_acquire)) {
        const std::uintptr_t fn = ResolveCodeAddress(
            "syncRecordKey", kSyncRecordKeyPattern, kSyncRecordKeyRva, ambiguous);
        if (ambiguous) return;
        if (fn != 0) {
          auto hook = safetyhook::create_inline(
              reinterpret_cast<void*>(fn),
              reinterpret_cast<void*>(&HookSyncRecordKeyFromSource));
          if (hook) {
            g.origSyncRecordKey.store(
                reinterpret_cast<FnSyncRecordKey>(hook.trampoline().address()),
                std::memory_order_release);
            g_syncRecordKeyHook = std::move(hook);
            g.syncRecordKeyHooked.store(true, std::memory_order_release);
            Log("installed syncRecordKey hook at 0x%llX",
                static_cast<unsigned long long>(fn));
          }
        }
      }

      if (g.deactivateRecord.load(std::memory_order_acquire) == nullptr) {
        const std::uintptr_t fn = ResolveCodeAddress(
            "deactivateRecord", kDeactivateRecordPattern, kDeactivateRecordRva,
            ambiguous);
        if (ambiguous) return;
        if (fn != 0) {
          g.deactivateRecord.store(reinterpret_cast<FnDeactivateRecord>(fn),
                                   std::memory_order_release);
          Log("resolved deactivateRecord=0x%llX",
              static_cast<unsigned long long>(fn));
        }
      }

      if (g.recordMgrGlobal.load(std::memory_order_acquire) != 0 &&
          g.shuraGlobal.load(std::memory_order_acquire) != 0 &&
          g.activateRecord.load(std::memory_order_acquire) != nullptr &&
          g.deactivateRecord.load(std::memory_order_acquire) != nullptr &&
          g.applyDamageHooked.load(std::memory_order_acquire) &&
          g.setMissionClearHooked.load(std::memory_order_acquire) &&
          g.recordDieOrDyingHooked.load(std::memory_order_acquire) &&
          g.spawnFactoryHooked.load(std::memory_order_acquire) &&
          g.syncRecordKeyHooked.load(std::memory_order_acquire)) {
        Log("all code hooks ready");
        return;
      }

      if (++missingLogs % 20 == 0) {
        Log("still resolving/installing hooks (recordMgr=%d shura=%d activate=%d "
            "apply=%d clear=%d die=%d spawn=%d syncKey=%d)",
            g.recordMgrGlobal.load() != 0, g.shuraGlobal.load() != 0,
            g.activateRecord.load() != nullptr,
            g.applyDamageHooked.load(), g.setMissionClearHooked.load(),
            g.recordDieOrDyingHooked.load(), g.spawnFactoryHooked.load(),
            g.syncRecordKeyHooked.load());
      }
      Sleep(500);
    }
  } catch (...) {
    Log("InstallerThread terminated by an exception");
  }
}

}  // namespace bossrush
