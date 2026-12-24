#pragma once

namespace bossrush {

// Draws the room's boss sequence from BossKeys with per-pick weight decay.
void SelectActiveBosses();

// Background thread maintaining spawn-record discovery, preload and delayed
// transitions between bosses of the room.
void RecordWorker();

// Game-thread maintenance called from existing hooks.
void FlushPendingLootClear();
void EnsureLevelBossBuffApplied();
void StartImmediateNextBoss(int nextPhase);

}  // namespace bossrush
