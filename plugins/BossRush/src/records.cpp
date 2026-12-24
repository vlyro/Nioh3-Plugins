#include "records.h"

#include "bossrush.h"
#include "loot_clear.h"

#include <algorithm>
#include <string>

namespace bossrush {
namespace {

constexpr std::uint32_t kShuraMissionId = 0x7B58;

bool WriteRecordKey(std::uintptr_t record, std::uint32_t key) {
  const std::uint64_t packed = kPackedGroup3Base | static_cast<std::uint64_t>(key);
  return SafeWrite<std::uint32_t>(record + kRecKey, key) &&
         SafeWrite<std::uint64_t>(record + kRecPackedKey, packed);
}

std::uint8_t ReadMgrTableByte(std::uintptr_t offset) {
  std::uint8_t value = 0xFF;
  std::uintptr_t manager = 0, table = 0;
  const std::uintptr_t global = g.recordMgrGlobal.load(std::memory_order_acquire);
  if (global != 0 && SafeRead(global, manager) && manager != 0 &&
      SafeRead(manager, table) && table != 0) {
    SafeRead(table + offset, value);
  }
  return value;
}

void SelectActiveBosses() {
  const std::uint32_t poolCount = g.bossKeyCount.load(std::memory_order_acquire);
  const std::uint32_t perRoom = g.randomPerRoom.load(std::memory_order_acquire);
  std::uint32_t active = 0;

  if (perRoom > 0 && poolCount > 0) {
    // Chain length is always RandomPerRoom: draw without replacement while the
    // pool lasts, then draw with replacement from the full pool to fill slots
    // (a 1-key BossKeys still spawns perRoom bosses instead of 1 final boss).
    active = std::min<std::uint32_t>(perRoom, kMaxBossKeys);
    const std::uint32_t uniqueDraws =
        std::min<std::uint32_t>(active, poolCount);
    struct Candidate {
      std::uint32_t key;
      float weight;
      std::uint32_t poolIndex;
    } candidates[kMaxBossPoolKeys];
    for (std::uint32_t i = 0; i < poolCount; ++i) {
      candidates[i] = {g.bossKeys[i].load(std::memory_order_acquire),
                       g.bossWeights[i].load(std::memory_order_acquire), i};
    }

    const float decay = g.bossWeightDecay.load(std::memory_order_acquire);
    for (std::uint32_t i = 0; i < active; ++i) {
      if (i >= uniqueDraws) {
        double total = 0.0;
        for (std::uint32_t j = 0; j < poolCount; ++j) {
          if (g.bossWeights[j].load(std::memory_order_acquire) > 0.0f) {
            total += g.bossWeights[j].load(std::memory_order_acquire);
          }
        }
        std::uint32_t pick = i % poolCount;
        if (total > 0.0) {
          const double u = static_cast<double>(NextRandom() >> 11) *
                           (1.0 / 9007199254740992.0);
          double acc = 0.0;
          for (std::uint32_t j = 0; j < poolCount; ++j) {
            const float w = g.bossWeights[j].load(std::memory_order_acquire);
            if (w <= 0.0f) continue;
            acc += w;
            pick = j;
            if (acc >= u * total) break;
          }
        } else {
          pick = NextRandom() % poolCount;
        }
        const float oldW = g.bossWeights[pick].load(std::memory_order_acquire);
        const float newW = oldW * decay;
        g.bossWeights[pick].store(newW, std::memory_order_release);
        g.activeKeys[i].store(g.bossKeys[pick].load(std::memory_order_acquire),
                              std::memory_order_release);
        Log("boss draw (%u/%u, pool wrap): key=0x%X weight %.2f->%.2f", i + 1,
            active, g.activeKeys[i].load(std::memory_order_acquire), oldW, newW);
        continue;
      }
      double total = 0.0;
      for (std::uint32_t j = i; j < poolCount; ++j) {
        if (candidates[j].weight > 0.0f) total += candidates[j].weight;
      }
      std::uint32_t pick = i;
      if (total > 0.0) {
        const double u = static_cast<double>(NextRandom() >> 11) *
                         (1.0 / 9007199254740992.0);
        const double target = u * total;
        double acc = 0.0;
        for (std::uint32_t j = i; j < poolCount; ++j) {
          const float w = candidates[j].weight;
          if (w <= 0.0f) continue;
          acc += w;
          pick = j;
          if (acc >= target) break;
        }
      } else {
        pick = i + static_cast<std::uint32_t>(NextRandom() % (poolCount - i));
      }
      std::swap(candidates[i], candidates[pick]);

      const float oldW = candidates[i].weight;
      const float newW = oldW * decay;
      candidates[i].weight = newW;
      g.bossWeights[candidates[i].poolIndex].store(newW,
                                                   std::memory_order_release);
      g.activeKeys[i].store(candidates[i].key, std::memory_order_release);
      Log("boss draw (%u/%u): key=0x%X weight %.2f->%.2f", i + 1, active,
          candidates[i].key, oldW, newW);
    }
  } else if (poolCount > 0) {
    active = std::min<std::uint32_t>(poolCount, kMaxBossKeys);
    for (std::uint32_t i = 0; i < active; ++i) {
      g.activeKeys[i].store(g.bossKeys[i].load(std::memory_order_acquire),
                            std::memory_order_release);
    }
  }
  for (std::uint32_t i = active; i < kMaxBossKeys; ++i) {
    g.activeKeys[i].store(0, std::memory_order_release);
  }
  g.activeCount.store(active, std::memory_order_release);

  std::string sequence;
  char part[24]{};
  for (std::uint32_t i = 0; i < active; ++i) {
    std::snprintf(part, sizeof(part), "%s0x%X", i == 0 ? "" : ",",
                  g.activeKeys[i].load(std::memory_order_acquire));
    sequence += part;
  }
  Log("room boss sequence (%u): %s (pool=%u randomPerRoom=%u)", active,
      sequence.c_str(), poolCount, perRoom);
}

int GetShuraRoomMode(std::uint8_t* levelOut = nullptr) {
  const std::uintptr_t recordGlobal =
      g.recordMgrGlobal.load(std::memory_order_acquire);
  const std::uintptr_t shuraGlobal =
      g.shuraGlobal.load(std::memory_order_acquire);
  if (recordGlobal == 0 || shuraGlobal == 0) {
    return -1;
  }
  std::uintptr_t manager = 0, table = 0;
  if (!SafeRead(recordGlobal, manager) || manager == 0 ||
      !SafeRead(manager, table) || table == 0) {
    return -1;
  }
  std::uint8_t active = 0;
  if (!SafeRead(table + kShuraActiveOffset, active) || active == 0) {
    return -1;
  }
  std::uintptr_t outer = 0, shura = 0;
  if (!SafeRead(shuraGlobal, outer) || outer == 0 ||
      !SafeRead(outer + 8, shura) || shura == 0) {
    return -1;
  }
  std::uint8_t level = 0, mode = 0;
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
  const std::uintptr_t global = g.recordMgrGlobal.load(std::memory_order_acquire);
  if (global == 0) return 0;
  std::uintptr_t manager = 0, table = 0, wrapper = 0, array = 0;
  std::uint64_t count = 0;
  if (!SafeRead(global, manager) || manager == 0 ||
      !SafeRead(manager, table) || table == 0 ||
      !SafeRead(table + 0x48, wrapper) || wrapper == 0 ||
      !SafeRead(wrapper, array) || !SafeRead(wrapper + 8, count) ||
      array == 0 || count == 0 || count > 4096) {
    return 0;
  }

  const std::uint32_t targetId = g.recordId.load(std::memory_order_acquire);
  for (std::uint64_t i = 0; i < count; ++i) {
    if (targetId != 0) break;
    std::uint32_t id = 0, recordId = 0;
    std::uintptr_t record = 0;
    if (!SafeRead(array + i * 16, id) || !SafeRead(array + i * 16 + 8, record)) {
      return 0;
    }
    if (record != 0 && id == kFloorMasterRecordId &&
        SafeRead(record + 0x20, recordId) && recordId == kFloorMasterRecordId) {
      return record;
    }
  }

  std::uintptr_t poolFallback = 0;
  for (std::uint64_t i = 0; i < count; ++i) {
    const std::uintptr_t entry = array + i * 16;
    std::uint32_t id = 0, recordId = 0;
    std::uintptr_t record = 0;
    if (!SafeRead(entry, id) || !SafeRead(entry + 8, record)) return 0;
    if (record == 0) continue;
    if (targetId != 0) {
      if (id == targetId && SafeRead(record + 0x20, recordId) &&
          recordId == targetId) {
        return record;
      }
      continue;
    }

    std::uint32_t missionId = 0, key = 0;
    if (!SafeRead(record + 0x20, recordId) || recordId != id ||
        !SafeRead(record + 0x24, missionId) ||
        missionId != kShuraMissionId ||
        !SafeRead(record + 0x28, key)) {
      continue;
    }
    bool inPool = false;
    const std::uint32_t poolCount =
        g.bossKeyCount.load(std::memory_order_acquire);
    for (std::uint32_t k = 0; k < poolCount; ++k) {
      if (g.bossKeys[k].load(std::memory_order_acquire) == key) {
        inPool = true;
        break;
      }
    }
    if (!inPool) continue;
    // Area-boss rooms (mode 2) use records in the 0xDB6..0xDBF group.
    if (id >= 0xDB6 && id <= 0xDBF) return record;
    if (poolFallback == 0) poolFallback = record;
  }
  return poolFallback;
}

void ResetSequenceState() {
  g.preloaded.store(false, std::memory_order_release);
  g.phase.store(0, std::memory_order_release);
  g.transitioning.store(false, std::memory_order_release);
  g.delayDeadlineMs.store(0, std::memory_order_release);
  g.pendingLootClear.store(false, std::memory_order_release);
  g.buffAppliedEntity.store(0, std::memory_order_release);
  g.missionDone.store(false, std::memory_order_release);
  g.preloadAborted.store(false, std::memory_order_release);
  g.roomMode.store(0, std::memory_order_release);
}

bool RecordIsSafeToTouch(std::uintptr_t record) {
  if (g.shutdown.load(std::memory_order_acquire) ||
      g.missionDone.load(std::memory_order_acquire)) {
    return false;
  }
  std::uint8_t state = 0xFF;
  if (!SafeRead(record + kRecState, state) || state > 2) return false;
  return FindTargetRecord() == record;
}

bool PreloadAllKeys(std::uintptr_t record) {
  const std::uint32_t count = g.activeCount.load(std::memory_order_acquire);
  if (count == 0 || count > kMaxBossKeys || !RecordIsSafeToTouch(record)) {
    return false;
  }

  Sleep(200);
  auto loadKey = [&](std::uint32_t key) {
    if (key == 0 || !RecordIsSafeToTouch(record)) return false;
    if (!WriteRecordKey(record, key) ||
        !SafeWrite<std::uint8_t>(record + kRecLoaded, 0)) {
      Log("preload failed: cannot write key 0x%X to record 0x%llX", key,
          static_cast<unsigned long long>(record));
      return false;
    }
    for (int attempt = 0; attempt < 800; ++attempt) {
      if (g.shutdown.load(std::memory_order_acquire)) return false;
      Sleep(5);
      std::uint8_t flag = 0, st = 0;
      if (!SafeRead(record + kRecLoaded, flag) ||
          !SafeRead(record + kRecState, st)) {
        return false;
      }
      if (st != 0) {
        // st > 2 means torn-down/reused memory (e.g. 191 observed after mission
        // clear); never write to the record again in this case.
        if (st > 2) g.preloadAborted.store(true, std::memory_order_release);
        Log("preload aborted: key 0x%X record state %u", key,
            static_cast<unsigned>(st));
        return false;
      }
      if (flag == 1) {
        if (RecordIsSafeToTouch(record)) return true;
        g.preloadAborted.store(true, std::memory_order_release);
        return false;
      }
      if ((attempt % 20) == 19 && !RecordIsSafeToTouch(record)) {
        g.preloadAborted.store(true, std::memory_order_release);
        Log("preload cancelled: record no longer a valid target");
        return false;
      }
    }
    Log("preload timed out for key 0x%X", key);
    return false;
  };

  std::uint32_t prevLoaded = 0;
  for (std::uint32_t i = 0; i < count; ++i) {
    std::uint8_t state = 0;
    if (!SafeRead(record + kRecState, state) || state != 0 ||
        !RecordIsSafeToTouch(record)) {
      Log("preload aborted: record state became %u", static_cast<unsigned>(state));
      return false;
    }
    const std::uint32_t k = g.activeKeys[i].load(std::memory_order_acquire);
    if (k != prevLoaded) {
      if (!loadKey(k)) return false;
      prevLoaded = k;
      Log("preloaded key 0x%X (%u/%u)", k, i + 1, count);
      Sleep(15);
    }
  }

  // Leave the first boss's resources resolved last.
  const std::uint32_t first = g.activeKeys[0].load(std::memory_order_acquire);
  return first == prevLoaded || loadKey(first);
}

// Re-run the record's per-record asset loader for the newly written key so
// +0x18 param row and group-3/4 resources match the new boss before activation.
bool LoadPreparedRecordAssets(std::uintptr_t record) {
  if (!SafeWrite<std::uint8_t>(record + kRecLoaded, 0)) return false;
  for (int attempt = 0; attempt < 600; ++attempt) {
    if (g.shutdown.load(std::memory_order_acquire) ||
        g.missionDone.load(std::memory_order_acquire)) {
      return false;
    }
    Sleep(5);
    std::uint8_t loaded = 0, st = 0;
    if (!SafeRead(record + kRecLoaded, loaded) ||
        !SafeRead(record + kRecState, st)) {
      return false;
    }
    if (st != 0) {
      Log("asset reload aborted: record state became %u",
          static_cast<unsigned>(st));
      return false;
    }
    if (loaded == 1) {
      Log("next boss assets loaded (flag118=1 after %d ms)", (attempt + 1) * 5);
      return true;
    }
  }
  Log("next boss asset reload timed out after 3000 ms; activating anyway");
  return false;
}

bool PrepareRecordForNextBoss(int nextPhase) {
  const std::uintptr_t record = g.record.load(std::memory_order_acquire);
  const std::uint32_t count = g.activeCount.load(std::memory_order_acquire);
  if (record == 0 || nextPhase < 0 ||
      static_cast<std::uint32_t>(nextPhase) >= count) {
    Log("rearm failed: invalid record or phase %d", nextPhase);
    return false;
  }
  const std::uint32_t key = g.activeKeys[nextPhase].load(std::memory_order_acquire);
  if (!WriteRecordKey(record, key)) {
    Log("rearm failed: cannot write key 0x%X", key);
    return false;
  }

  // Reset state/flag bytes only. Never zero record pointer fields such as
  // +0x18 (native param-row pointer dereferenced by concurrent game code).
  bool ok = true;
  ok = SafeWrite<std::uint8_t>(record + kRecState, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 0, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 1, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 8, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecActiveFlags + 9, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + 0x12B, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + 0x12E, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecTimerFlag, 0) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecTierTraitEligible, 1) && ok;
  ok = SafeWrite<std::uint8_t>(record + kRecTierTraitSuppress, 0) && ok;
  if (!ok) {
    Log("rearm failed: could not reset record fields for phase %d", nextPhase);
  }
  return ok;
}

void ActivatePreparedRecord(const char* source) {
  const std::uintptr_t record = g.record.load(std::memory_order_acquire);
  const FnActivateRecord activate =
      g.activateRecord.load(std::memory_order_acquire);
  if (record == 0 || activate == nullptr) {
    Log("activation skipped (%s): no record or routine", source);
    return;
  }
  std::uint32_t key = 0;
  std::uint8_t state = 0;
  SafeRead(record + kRecKey, key);
  SafeRead(record + kRecState, state);
  Log("activating phase %d (%s): record=0x%llX key=0x%X state=%u",
      g.phase.load(std::memory_order_acquire), source,
      static_cast<unsigned long long>(record), key, static_cast<unsigned>(state));

  activate(reinterpret_cast<void*>(record));
  // Vanilla ShuraIkusaba::CreateBoss and Chara::Create both clear +0x126 after
  // activateRecord (clears distance/auto-despawn check flag).
  SafeWrite<std::uint8_t>(record + kRecCreateFlag, 0);
  SafeWrite<std::uint8_t>(record + kRecTierTraitSuppress, 0);

  std::uint8_t loaded = 0;
  std::uint32_t nowKey = 0;
  std::uintptr_t entity = 0;
  SafeRead(record + kRecState, state);
  SafeRead(record + kRecLoaded, loaded);
  SafeRead(record + kRecKey, nowKey);
  SafeRead(record, entity);
  Log("activation returned (%s): state=%u loaded=%u key=0x%X entity=0x%llX",
      source, static_cast<unsigned>(state), static_cast<unsigned>(loaded), nowKey,
      static_cast<unsigned long long>(entity));
}

void TickTransition(std::uintptr_t record, std::uint8_t state, std::uint32_t key,
                    std::uintptr_t entity) {
  if (g.missionDone.load(std::memory_order_acquire)) return;
  const std::int64_t nowMs = NowSteadyMs();
  const std::int64_t deadline = g.delayDeadlineMs.load(std::memory_order_acquire);
  if (deadline <= 0) return;

  static thread_local std::int64_t lastDelayLogMs = 0;
  if (nowMs - lastDelayLogMs >= 1000) {
    lastDelayLogMs = nowMs;
    Log("boss transition wait: %.1fs left, record state=%u key=0x%X entity=0x%llX "
        "canActivate=%u clearState=%u shuraMode=%d",
        (deadline - nowMs) / 1000.0, static_cast<unsigned>(state), key,
        static_cast<unsigned long long>(entity),
        static_cast<unsigned>(ReadMgrTableByte(kMgrCanActivateOffset)),
        static_cast<unsigned>(ReadMgrTableByte(kMgrClearStateOffset)),
        GetShuraRoomMode());
  }
  if (nowMs < deadline) return;

  const int nextPhase = g.pendingPhase.load(std::memory_order_acquire);
  if (g.record.load(std::memory_order_acquire) == record &&
      FindTargetRecord() == record) {
    bool liveSpawned = false;
    for (int attempt = 0; attempt < 2 && !liveSpawned &&
                          !g.shutdown.load(std::memory_order_acquire);
         ++attempt) {
      Log("boss transition delay elapsed: activating phase %d key=0x%X "
          "(attempt %d/2)",
          nextPhase, g.activeKeys[nextPhase].load(std::memory_order_acquire),
          attempt + 1);
      if (!PrepareRecordForNextBoss(nextPhase)) break;
      // Keep g.transitioning held through asset reload and live confirmation
      // so RecordIsDieOrDying stays suppressed while the new boss initializes.
      LoadPreparedRecordAssets(record);
      ActivatePreparedRecord("delayed");
      g.phase.store(nextPhase, std::memory_order_release);
      g.buffAppliedEntity.store(0, std::memory_order_release);
      if (g.clearLootOnNextBoss.load(std::memory_order_acquire)) {
        g.pendingLootClear.store(true, std::memory_order_release);
      }
      for (int i = 0; i < 100 && !g.shutdown.load(std::memory_order_acquire); ++i) {
        Sleep(50);
        std::uintptr_t ent = 0;
        std::uint8_t st = 0;
        std::uint32_t hp = 0, deadFlag = 0;
        if (!SafeRead(record, ent) || !SafeRead(record + kRecState, st)) break;
        if (ent != 0) {
          std::uintptr_t comp = 0;
          if (SafeRead(ent + kEntityStatusComp, comp) && comp != 0) {
            SafeRead(comp + kStatusSubobjectOffset + kStatusHp, hp);
            SafeRead(comp + kStatusSubobjectOffset + kStatusDeadFlag, deadFlag);
          }
        }
        if (ent != 0 && st != 0 && deadFlag == 0 && hp > 0) {
          liveSpawned = true;
          Log("delayed boss live after %d ms: phase=%d entity=0x%llX state=%u "
              "hp=%u",
              (i + 1) * 50, nextPhase, static_cast<unsigned long long>(ent),
              static_cast<unsigned>(st), hp);
          break;
        }
        if ((i % 40) == 39) {
          Log("waiting for delayed boss live (phase=%d): state=%u entity=0x%llX "
              "hp=%u dead=%u",
              nextPhase, static_cast<unsigned>(st),
              static_cast<unsigned long long>(ent), hp, deadFlag);
        }
      }
    }
    if (!liveSpawned) {
      std::uint8_t st = 0;
      std::uintptr_t ent = 0;
      SafeRead(record + kRecState, st);
      SafeRead(record, ent);
      Log("delayed boss did NOT become live after 2 attempts: state=%u "
          "entity=0x%llX",
          static_cast<unsigned>(st), static_cast<unsigned long long>(ent));
    }
  } else {
    Log("boss transition cancelled: record moved away");
  }
  g.delayDeadlineMs.store(0, std::memory_order_release);
  g.transitioning.store(false, std::memory_order_release);
}

}  // namespace

void FlushPendingLootClear() {
  if (!g.pendingLootClear.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  const int removed = bossrush_loot::ClearRemaining();
  Log("next boss spawn: cleared remaining ground loot (removed=%d)", removed);
}

void StartImmediateNextBoss(int nextPhase) {
  g.phase.store(nextPhase, std::memory_order_release);
  g.buffAppliedEntity.store(0, std::memory_order_release);
  if (PrepareRecordForNextBoss(nextPhase)) {
    ActivatePreparedRecord("immediate");
  }
  g.delayDeadlineMs.store(0, std::memory_order_release);
  g.transitioning.store(false, std::memory_order_release);
}

void EnsureLevelBossBuffApplied() {
  if (!g.ensureLevelBossBuff.load(std::memory_order_acquire) ||
      g.missionDone.load(std::memory_order_acquire) ||
      g.phase.load(std::memory_order_acquire) <= 0 ||
      !g.preloaded.load(std::memory_order_acquire)) {
    return;
  }
  const std::uintptr_t rec = g.record.load(std::memory_order_acquire);
  if (rec == 0) return;

  std::uint8_t suppress = 0;
  if (SafeRead(rec + kRecTierTraitSuppress, suppress) && suppress != 0) {
    SafeWrite<std::uint8_t>(rec + kRecTierTraitSuppress, 0);
  }

  std::uintptr_t entity = 0, comp = 0;
  if (!SafeRead(rec, entity) || entity == 0 ||
      !SafeRead(entity + kEntityStatusComp, comp) || comp == 0) {
    return;
  }

  const std::int64_t now = NowSteadyMs();
  const bool firstForEntity =
      (entity != g.buffAppliedEntity.load(std::memory_order_acquire));
  if (firstForEntity) {
    g.buffAppliedEntity.store(entity, std::memory_order_release);
    g.buffTrackUntilMs.store(now + 5000, std::memory_order_release);
  }
  if (now > g.buffTrackUntilMs.load(std::memory_order_acquire)) return;

  static thread_local std::int64_t lastApplyMs = 0;
  if (!firstForEntity && now - lastApplyMs < 100) return;
  lastApplyMs = now;

  std::uint8_t enBefore = 0;
  std::uint32_t bitsBefore = 0;
  SafeRead(comp + kCompTraitEnable, enBefore);
  SafeRead(comp + kCompTraitBits, bitsBefore);

  // HUD icon builder (0x1F31460) only builds the 0x86/0x40 trait icon when bit
  // 14 or 15 of comp+0x37B4 is set while comp+0x37B2 is enabled. Area-boss
  // records (mode 2) may skip native ApplyTierParams, so run it whenever those
  // gate bits are missing (idempotent multipliers), then OR bit 0xB on top.
  const FnApplyTierParams applyTier =
      g.applyTierParams.load(std::memory_order_acquire);
  if (applyTier != nullptr && (enBefore == 0 || (bitsBefore & 0xC000u) == 0)) {
    constexpr std::uintptr_t kMgrTraitFlagOffset = 0x2C38;
    const std::uint8_t r8b = ReadMgrTableByte(kMgrTraitFlagOffset);
    const std::uint8_t r9b = ReadMgrTableByte(kShuraActiveOffset) != 0 ? 1 : 0;
    applyTier(reinterpret_cast<void*>(entity), 0, r8b, r9b);
  }

  SafeWrite<std::uint8_t>(comp + kCompTraitEnable, 1);
  std::uint8_t enAfter = 0;
  std::uint32_t bitsAfter = 0;
  SafeRead(comp + kCompTraitBits, bitsAfter);
  SafeWrite<std::uint32_t>(comp + kCompTraitBits, bitsAfter | kTraitNiohBitMask);
  SafeRead(comp + kCompTraitEnable, enAfter);
  SafeRead(comp + kCompTraitBits, bitsAfter);
  if (firstForEntity) {
    Log("level boss trait ensure (phase %d entity=0x%llX): enable %u->%u bits "
        "0x%X->0x%X",
        g.phase.load(std::memory_order_acquire),
        static_cast<unsigned long long>(entity), static_cast<unsigned>(enBefore),
        static_cast<unsigned>(enAfter), bitsBefore, bitsAfter);
  }
}

void RecordWorker() {
  try {
    std::uintptr_t lastRecord = 0, lastEntity = 0;
    std::uint8_t lastState = 0xFF, lastLoaded = 0xFF;
    std::uint32_t lastKey = 0;
    int preloadFails = 0;

    auto resetTracking = [&]() {
      ResetSequenceState();
      lastState = lastLoaded = 0xFF;
      lastKey = 0;
      lastEntity = 0;
      preloadFails = 0;
    };

    while (!g.shutdown.load(std::memory_order_acquire)) {
      if (!g.enabled.load(std::memory_order_acquire) ||
          g.recordMgrGlobal.load(std::memory_order_acquire) == 0) {
        Sleep(100);
        continue;
      }

      const std::uintptr_t record = FindTargetRecord();
      if (record == 0) {
        if (lastRecord != 0 || g.record.load(std::memory_order_acquire) != 0) {
          Log("Shura boss record not present; waiting for level load");
        }
        g.record.store(0, std::memory_order_release);
        resetTracking();
        lastRecord = 0;
        Sleep(50);
        continue;
      }

      if (record != g.record.load(std::memory_order_acquire)) {
        std::uint32_t recordId = 0, missionId = 0, recordKey = 0;
        SafeRead(record + 0x20, recordId);
        SafeRead(record + 0x24, missionId);
        SafeRead(record + 0x28, recordKey);
        Log("found spawn record 0x%llX (id 0x%X mission 0x%X key 0x%X)",
            static_cast<unsigned long long>(record), recordId, missionId,
            recordKey);
        g.record.store(record, std::memory_order_release);
        resetTracking();
      }
      lastRecord = record;

      std::uint8_t state = 0, loaded = 0;
      std::uint32_t key = 0;
      std::uintptr_t entity = 0;
      if (!SafeRead(record + kRecState, state) ||
          !SafeRead(record + kRecKey, key) ||
          !SafeRead(record + kRecEntity, entity) ||
          !SafeRead(record + kRecLoaded, loaded)) {
        Sleep(50);
        continue;
      }

      // State byte is 0/1/2 on a live record; garbage like 191 means the slot is
      // being freed/reused. Drop our reference immediately and never write to it.
      if (state > 2) {
        Log("record state=%u invalid (slot reused); releasing record reference",
            static_cast<unsigned>(state));
        g.record.store(0, std::memory_order_release);
        resetTracking();
        lastRecord = 0;
        Sleep(100);
        continue;
      }

      const bool missionDone = g.missionDone.load(std::memory_order_acquire);
      if (!missionDone && g.preloaded.load(std::memory_order_acquire)) {
        const std::uint32_t activeCount =
            g.activeCount.load(std::memory_order_acquire);
        const std::uint32_t phase =
            static_cast<std::uint32_t>(g.phase.load(std::memory_order_acquire));
        const std::uint32_t expected =
            (phase < activeCount && phase < kMaxBossKeys)
                ? g.activeKeys[phase].load(std::memory_order_acquire)
                : 0;
        if (state == 0 && phase < activeCount && expected != 0 && key != expected) {
          Log("boss room reset (state=0 key=0x%X, expected 0x%X at phase %u); "
              "rolling a fresh room",
              key, expected, phase);
          g.preloaded.store(false, std::memory_order_release);
          g.phase.store(0, std::memory_order_release);
          g.transitioning.store(false, std::memory_order_release);
          g.delayDeadlineMs.store(0, std::memory_order_release);
          g.pendingLootClear.store(false, std::memory_order_release);
          g.buffAppliedEntity.store(0, std::memory_order_release);
          g.preloadAborted.store(false, std::memory_order_release);
          g.roomMode.store(0, std::memory_order_release);
          preloadFails = 0;
          lastState = lastLoaded = 0xFF;
          lastKey = 0;
          lastEntity = 0;
        }
      }

      if (state != lastState || key != lastKey || entity != lastEntity ||
          loaded != lastLoaded) {
        std::uint32_t hp = 0, dead = 0;
        std::uintptr_t comp = 0;
        if (entity != 0 && SafeRead(entity + kEntityStatusComp, comp) &&
            comp != 0) {
          SafeRead(comp + kStatusSubobjectOffset + kStatusHp, hp);
          SafeRead(comp + kStatusSubobjectOffset + kStatusDeadFlag, dead);
        }
        Log("record state=%u key=0x%X loaded=%u entity=0x%llX hp=%u dead=%u phase=%d",
            static_cast<unsigned>(state), key, static_cast<unsigned>(loaded),
            static_cast<unsigned long long>(entity), hp, dead,
            g.phase.load(std::memory_order_acquire));
        lastState = state;
        lastKey = key;
        lastEntity = entity;
        lastLoaded = loaded;
      }

      // Room eligibility: Shura floor master (mode 3), plus area bosses (mode 2)
      // only when FloorMasterOnly=0. Never open fields (mode 1) or non-Shura (-1).
      if (!missionDone && !g.preloaded.load(std::memory_order_acquire) &&
          !g.preloadAborted.load(std::memory_order_acquire) &&
          g.roomMode.load(std::memory_order_acquire) == 0 && state == 0) {
        std::uint8_t shuraLevel = 0;
        const int shuraMode = GetShuraRoomMode(&shuraLevel);
        const bool floorOnly = g.floorMasterOnly.load(std::memory_order_acquire);
        const bool eligible = (shuraMode == 3 || (!floorOnly && shuraMode == 2));
        if (eligible) {
          g.roomMode.store(1, std::memory_order_release);
          Log("room filter accepted: shura level %u mode %d key 0x%X",
              static_cast<unsigned>(shuraLevel), shuraMode, key);
        } else {
          g.roomMode.store(2, std::memory_order_release);
          Log("room filter skipped: shura level %u mode %d (3=floor master, "
              "2=area boss, 1=open field); leaving key 0x%X vanilla",
              static_cast<unsigned>(shuraLevel), shuraMode, key);
        }
      }
      if (!missionDone && !g.preloaded.load(std::memory_order_acquire) &&
          !g.preloadAborted.load(std::memory_order_acquire) &&
          g.roomMode.load(std::memory_order_acquire) == 1) {
        if (state == 0) {
          SelectActiveBosses();
          if (PreloadAllKeys(record)) {
            if (FindTargetRecord() != record) {
              Log("preload finished but record moved; will retry");
            } else {
              preloadFails = 0;
              g.phase.store(0, std::memory_order_release);
              g.preloaded.store(true, std::memory_order_release);
              Log("preload complete: record 0x%llX armed for the first boss",
                  static_cast<unsigned long long>(record));
            }
          } else {
            std::uint8_t st = 0;
            SafeRead(record + kRecState, st);
            ++preloadFails;
            if (st != 0 || preloadFails >= 3 ||
                g.preloadAborted.load(std::memory_order_acquire)) {
              g.preloadAborted.store(true, std::memory_order_release);
              Log("preload stopped for this room (state=%u fails=%d); will not "
                  "re-arm until room reloads",
                  static_cast<unsigned>(st), preloadFails);
            } else {
              Log("preload retry %d/3 after backoff", preloadFails);
              Sleep(1000);
            }
          }
        } else {
          g.preloadAborted.store(true, std::memory_order_release);
          Log("record is already active (state=%u) before preload; not touching it",
              static_cast<unsigned>(state));
        }
      }

      if (!missionDone && g.transitioning.load(std::memory_order_acquire)) {
        TickTransition(record, state, key, entity);
      }
      Sleep(50);
    }
  } catch (...) {
    Log("RecordWorker terminated by an exception");
  }
}

}  // namespace bossrush
