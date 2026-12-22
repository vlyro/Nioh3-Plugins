#pragma once

namespace bossrush {

// Background thread maintaining spawn-record discovery, preload and delayed
// transitions between bosses of the room.
void RecordWorker();

// Game-thread maintenance called from existing hooks.
void FlushPendingLootClear();
void EnsureLevelBossBuffApplied();
void StartImmediateNextBoss(int nextPhase);

}  // namespace bossrush
