# BossRush (Nioh 3 v3.0.2.0)

在修罗战场里修改 Boss 房挑战的插件。

修罗战场共 100 层，每层有 4 个阵将房 + 1 个楼层之主房（打倒至少一个阵将后才开放楼层之主）。
本插件默认只对**楼层之主房**生效：从 114 个真实 Boss 的 key 池中随机抽 3 只，逐只击破，最后一只死亡后走原版完成流程；阵将房保持原版 Boss 不动。

注意：**同一个 Boss 既可能出现在阵将房，也可能出现在楼层之主房**。房间类型不是由 Boss key 或 Boss 名录的 category 决定的，必须读游戏自己的修罗战场房间状态。

## 配置

游戏目录下的 `plugins\BossRush.ini`：

```ini
[BossRush]
Enabled=1
; 每个楼层之主房随机抽几只；0 = 关闭随机、按 BossKeys 顺序依次出场
RandomPerRoom=3
; 1 = 只在楼层之主房随机，阵将房保持原版；0 = 阵将房也随机
FloorMasterOnly=1
; 非最后一只 Boss 死亡后延迟多少秒刷下一只（在 [Min, Max] 秒里随机，相同值=固定秒数；都 0=立即刷）
NextBossDelayMinSec=5
NextBossDelayMaxSec=10
; 下一只 Boss 刷出来时清理地上剩余未捡装备（等待期间保留可捡；0 关闭清理）
ClearLootOnNextBoss=1
; 第 2、3 只 Boss 生成后补挂楼层之主难度被动（仁王一難等；0 关闭）
EnsureLevelBossBuff=1
; 随机池：114 个真实 Boss key
BossKeys=...
; 0/不写 = 自动查找本层 Boss 出生记录；一般不要写死
; SpawnRecordId=0xDC0
```

- 是否楼层之主房由游戏 `ShuraIkusaba` 状态里的 mode 决定：`3 = 楼层之主`，`2 = 阵将`，`1 = 开放场地`。
- `FloorMasterOnly=1` 时只有 mode==3 的楼层之主房随机；mode==2 的阵将房不碰记录，原版 Boss 正常出场。设为 `0` 时阵将房和楼层之主房都随机，但只碰修罗战场任务（`missionId=0x7B58`）的 mode 2/3 记录，**绝不碰 mode 1 开放场地和非修罗任务记录**。
- 日志只写一份：`<游戏>/logs/BossRush.log`（统一与其他插件日志放在 `logs/` 目录，通过 `_MESSAGE` 输出，不在 `plugins/` 下另写日志文件）。
- 每进一个房间抽 `RandomPerRoom` 只依次出场；池子 key 数够时不重复抽取，池子小于 `RandomPerRoom` 时（例如只填 1 个 key 做测试）从池里继续按权重补足到 `RandomPerRoom` 只，保证连战只数不变。房间被重置（死亡/退出 Boss 门）后会重新抽。
- 旧的固定顺序模式仍保留：`RandomPerRoom=0` 时按 `BossKeys` 顺序依次出场。

### Boss 抽取权重（随机模式）

- `BossKeys` 每项可写 `0xKey:权重`（如 `0x684:20`）指定初始权重；不写默认 `10`，写 `0` 表示不抽这只（全为 0 时退回均匀随机）。
- `BossWeightDecay`（默认 `0.5`，范围 `0.05~1.0`）：每被抽中一次，这只 Boss 的当前权重乘该系数（默认 0.5 即抽中一次减半）。权重在本次游戏进程内跨房间持续降低，重开游戏恢复初始权重；设为 `1` 即不衰减。
- 同一组连战仍不放回抽（同一组 3 只互不重复）；日志打 `boss draw (i/N): key=0x... weight 旧->新` 供核对。
- 进入 Boss 房后请等约 1 秒，让插件完成预载再开门。日志：`<游戏>/logs/BossRush.log`。

## BossKey 来源

`BossRush.bosskeys.tsv` 共 114 行，每行：

```
key<TAB>英文名<TAB>中文名<TAB>日文名<TAB>来源
```

- 数据来自当前游戏 LFM 数据里的 Boss 名录表（file id `0x4902`，551 条 × 28 字节）：记录 `+0x04` 是 key，`+0x08 != 0xFFFFFFFF` 且 `+0x0C == 4.0` 的行才是 Boss；其余行是普通敌人。英文名从 chara 参数表（stride `0x39C`，key `+0x64`，name id `+0xA0`）解析。
- 名录里的 `+0x14` / `+0x18` 分类字段只表示 Boss 自身类型，实测**不能**用来区分阵将房和楼层之主房；同一个 Boss 会出现在两种房间。之前按 category 筛选的方案是错的，已移除。
- 之前 184 个 key 的池子来自“任务敌人表带 boss flag（+0x9C bit 0x04）”，会把小海坊主 `0x1B70C`、朱盆 `0x53347` 等小怪算进来，现已剔除。
- `0x358F8 = Yamahime = 山姬`。

## 代码结构

头文件在 `include/`，实现文件在 `src/`，入口 `main.cpp` 留在根目录：

- `include/bossrush.h`：共享常量、`State`（全局状态）与内联安全内存读写、随机数、延迟判定工具。
- `src/resolver.cpp`：AOB + RVA 兜底统一解析器。
- `src/boss_draw.cpp`：按权重抽取本房 Boss 序列（抽中后权重乘 `BossWeightDecay`）。
- `src/records.cpp`：出生记录查找、预载、延迟切下一只（重刷前若旧实体句柄未回收先调原生 `deactivateRecord` 清理）、仁王一難标志保持与工作线程。
- `src/hooks.cpp`：扣血、`RecordIsDieOrDying`、`SetMissionClear`、key 还原 `syncRecordKey`、角色生成工厂 `spawnFactory`（兜底替换刷怪 key）五个 inline hook 与安装线程；另解析直调 `activateRecord` / `deactivateRecord` / `applyTierParams`。
- `src/loot_clear.cpp`：下一只刷出时清理地上未捡装备。
- `main.cpp`：插件入口与 `BossRush.ini` 配置读取。

## 实际机制

1. 代码地址解析规则（`resolver.cpp` / `loot_clear.cpp`）：**AOB 特征码优先（唯一命中才用，多重命中拒绝）→ AOB 未命中时用已知 RVA 兜底，并在 `exeBase + RVA` 原地校验同一特征码（通配 RIP/E8 位移字节）→ 失配则不使用并打实际入口字节日志**。掉落清理用的 `get/bind/next` 在特征码多重命中时沿用第一个命中的原有行为。当前 v3.0.2.0 兜底 RVA：`applyDamage=0xA97408`、`activateRecord=0x7388BC`、`spawnById=0x1E26BB0`、`isLevelBossMode=0x26630D4`、`setMissionClear=0x1E365D0`、`recordDieOrDying=0x738608`、`spawnFactory=0x3C2924`、`syncRecordKey=0x1E3C2D0`、`deactivateRecord=0x1E388F4`；掉落清理 `kill=0x138F1D0`、`get=0x72C4F4`、`bind=0x898EE8`、`next=0x551AC8`。
   - `spawnById`：从函数内的 RIP 相对位移推导出生记录管理器全局地址；
   - `Mission::ShuraIkusaba::IsLevelBossMode`：从函数内的 RIP 相对位移取 Shura 状态全局地址，用于判断当前房间是阵将还是楼层之主；
   - 记录激活函数（`activateRecord`）与扣血函数（`applyDamage`）等地址同样经上述规则解析。
2. Shura 房间状态（游戏原版 `IsLevelBossMode` 的读法）：
   - `record manager = *(spawnById_global)` → `table = *record_manager`；`table+0x3026 != 0` 表示当前处于修罗战场任务；
   - `Shura 全局 -> +0x8 -> Shura 实例`；实例 `+0x4C` 是楼层（1..100），`+0x4D` 是 mode：`1=开放场地，2=阵将，3=楼层之主`。
3. 出生记录管理器 → 排序表 → 自动找 Boss 记录：
   - 楼层之主房（mode 3）由游戏 `ShuraIkusaba::CreateBoss` 固定激活记录 `0xDC0`；`0xDBA`/`0xDB9` 这类是阵将房（mode 2）记录；
   - 自动模式在 `shura mode == 3` 时优先锁定记录 `0xDC0`，其余情况按 `+0x20 == 表 id`、`+0x24`（任务 id，修罗战场为 `0x7B58`）非 0、`+0x28` key 在 `BossKeys` 池里定位；
   - 进入房间、记录 `state==0` 时先读 Shura 实例 mode：仅当 `mode==3`（或 `FloorMasterOnly=0` 时的 `mode==2`）且记录属于修罗任务（`missionId=0x7B58`）才标记为可替换；`mode==1`（开放场地）或其他值一律保持原版。
   - **任务完成封房保护（`missionDone`）**：最后一只 Boss 死亡触发连战结束（交还原版通关）时立即置 `missionDone=true`，在记录从管理器移除或换到新记录指针之前，插件不再对该记录做任何预载、重置或激活（也不再做仁王一難标志写入），防止原版结算期还原记录 key 时误触发“房间重置”重载正在销毁的记录。同时所有记录状态字节读取若出现 `>2`（非法垃圾值，如回收复用时的 191）会立即放弃该记录引用；`PrepareRecordForNextBoss` 只写状态/标志字节，绝不清零 `record+0x00/+0x08/+0x10/+0x18` 指针字段；预载每步校验记录仍有效，连续失败最多 3 次即熔断到换房。
4. 楼层之主房载入时从 `BossKeys` 池洗牌抽 N 只（默认 3），只预载这 N 只：写 key/打包 key、清零 `记录+0x118`，由游戏自身的逐记录加载器载入组-3 + 组-4 资源，最后把记录设回第一只。
5. 扣血函数 inline hook：当前记录实体（`entity+0x3A0` 组件 `+0x38`）受到致命伤害时，按 `NextBossDelayMinSec`~`NextBossDelayMaxSec` 决定延迟：
   - 延迟为 0：立即把记录切到下一只并调用游戏自己的记录激活函数生成。
   - 延迟 > 0：扣血 hook 里只记录 `pendingPhase` 和截止时间（不 Sleep，避免卡住游戏主线程），由 worker 线程等到时间后再重置记录休眠字段、调用 `activateRecord` 并补 `record+0x126=0`（与原生 `ShuraIkusaba::CreateBoss` / `Chara::Create` 一致，清距离/自动停用检查标志）。每次激活后最多等 5 秒确认 Boss 存活（entity 非空、state 非 0、HP>0、dead=0），未存活会在保持拦截的前提下自动重试一次完整预载+激活（最多 2 轮）。
6. 延迟等待期间不能让原版脚本发现 Boss 已死。实测楼层之主脚本协程在 `CreateBoss` 后循环轮询 `Character::IsDieOrDying`（内部调用原生 `RecordIsDieOrDying(record)`，AOB 定位），Boss 一死立刻往下执行 `StopBossBGM → BossBattleModeEnd → UI::RequestMissionClearEffect` 等收尾并退出协程，后续 Boss 就会处于任务已通关状态无法攻击。插件因此 inline hook `RecordIsDieOrDying`：在非最后一只的延迟窗口内（`ShouldHoldBossDeath()`，带截止后 30 秒兜底过期，覆盖两轮刷出确认）且查询的是当前目标记录 `g_record` 时返回 `false`，让脚本一直留在自己的等待循环里；下一只确认存活后 `transitioning` 才释放，自然继续返回 `false`。同时保留对原生 `SetMissionClear` 的兜底拦截。
7. 最后一只不重新激活、也不拦截任务完成，交还原版死亡流程，正常弹出任务完成。
   - 掉落清理（`ClearLootOnNextBoss=1` 默认开）：等待期间掉落保留可捡，下一只刷出后由下一次游戏线程上的 hook 调 `loot_clear.cpp`（移植自 `Nioh3BossRematch`）清掉剩余未捡装备（不发给玩家）。
   - 原生刷怪与重置兼容（`syncRecordKey` 保持记录 key 与阶段 Boss 一致 + `spawnFactory` 兜底）：带“战界修罗”的楼层之主（`0xDC0` 初始 key 如 `0xBB7A1`）在传送回家/批重置 `0x4ACEC8` 时，原生会先释放实体句柄把记录退回 `state=0`，再调 `SyncRecordKeyFromSource`（RVA `0x1E3C2D0`，全模块唯一直接调用点 `0x4AD53E`）把 `record+0x28/+0x30` 还原为初始 key（不改 `+0x118` loaded），随后原生重刷 Boss。纯原版基准证实原生活跃记录 `+0x11D=1`（绝不可清），`+0x126` 用于距离/自动停用回收（worker 不周期写它，只在 `ActivatePreparedRecord` 后按 `CreateBoss` 补 0）。
     - 插件 inline hook `syncRecordKey`：先调原函数还原 key，再在当前目标记录 `enabled && preloaded && !missionDone` 时把 `record+0x28` 与 `record+0x30`（`0x300000000 | key`）写成当前阶段 Boss key（`transitioning` 时取 `pendingPhase`）。这样后续 `spawnById` 读到的 `record->key`、传入工厂的 `params+0`、工厂创建的实体 key、`SetRecordEntity` 回写的 key 四者完全一致（避免只在工厂临时改 `params` 再恢复，导致 `spawnById` 后续初始化混用原版 key 参数行而刷出不动 Boss）。
     - `spawnFactory`（RVA `0x3C2924`，单参数 `rcx = params`：`params+0x00` 为生成 key、`params+0x04` 为 `recordId`）保留为兜底替换：仅当 `params->recordId` 匹配目标记录且传入 key 不等于当前阶段 key 时才临时替换并恢复，日志 `spawn factory: ... caller=0x...` 记录调用来源。非死亡重置（传送回家或玩家死亡，Boss 未死而记录退回 `state==0, entity==0`）时，worker 先把记录 key 保持为当前阶段 key 并清 `+0x11A/+0x11B` 让记录休眠；若连续休眠满 **2 秒**（期间玩家未提前触发，一旦 `state!=0` 或 `entity!=0` 立即取消重开），则 `ResetSequenceState()` 回到 `phase=0` 并**沿用本房已抽好的同一组 3 个 Boss（不重抽 `activeKeys`）**重新预载（保持本记录 `roomMode=1` 准入），玩家回来触发时从原来的第 1 只开始连战。最后一只死亡后 `missionDone=1`，不触发重开，两个 key hook 也完全放行原生行为。
     - 切下一只时旧实体句柄未回收兜底：`PrepareRecordForNextBoss` 在强制 `state=0` 前若发现 `record->entity` 仍非空（旧死实体句柄未被原生回收），先调用原生 `deactivateRecord`（`0x1E388F4`）释放旧句柄再写新 key/重载资产/激活，避免 `activateRecord` 复用死实体导致刷出 `hp=0, dead=1`。
   - 楼层之主被动补齐（`EnsureLevelBossBuff=1` 默认开）：实测楼层之主的“仁王一難”（Status ID `0x40`）不在普通 buff 链里，而是难度特性标志驱动：`comp+0x37B4` 位图第 `0xB` 位（`0x800`）控制仁王一難覆盖图标，`comp+0x37B2` 是启用字节；而血条图标构建器（`0x1F31460`）还要求 **bit 14 或 bit 15（`0xC000`）至少有一位置上** 且 `comp+0x3110` 的 dword 为 0 才会生成该图标。此外当 `record+0x122 != 0` 时，游戏的周期检查（`0x3209C8` → `0x1B5A29C`）会每帧把 `comp+0x37B2` 清回 `0`；第 2、3 只由插件重新激活时 `record+0x122` 容易变成 `1`（阵将记录原生 `record+0x121` 也常为 0，不会触发 `ApplyTierParams`）。插件因此在重置记录时写 `record+0x121=1, +0x122=0`，并在第 2、3 只存活后的前 5 秒内（于 `RecordIsDieOrDying` / `applyDamage` 游戏线程 hook 内，100ms 节流）保持 `record+0x122 = 0`；若启用字节为 0 或 `0xC000` 门槛位缺失则调用一次原版 `ApplyTierParams`（幂等），再保持 `comp+0x37B2 = 1` 和 `0x800` 位，日志打 `level boss trait ensure` 供核对。
8. 传送回家或玩家死亡导致 Boss 未死而记录退回休眠（`state==0, entity==0`）：连续休眠满 2 秒后沿用本房原来的 3 只（不重抽）从第 1 只重新开始 `1→2→3`；若玩家在 2 秒内已触发刷出，则取消重开。记录指针变化或 Shura 楼层变化才会重新抽序列。

## 游戏更新后修复指南

游戏版本更新导致 AOB/RVA、结构体偏移或机制失效时，先看完整维护手册（含全部偏移表、指针链层级、症状对照表和只读重新定位脚本）：

- [`analysis/game-update-maintenance.md`](analysis/game-update-maintenance.md)

## 游戏更新后重新生成 Boss 表

```powershell
python plugins\BossRush\tools\update_bosskeys.py
```

脚本只读 `<游戏>\archive` 的 LFM 数据，按结构自动查找 Boss 名录表、chara 参数表和文本表，不依赖文件 id / hash。它会：

- 重写 `plugins\BossRush\BossRush.bosskeys.tsv`（已有键的中文/日文名保留，新 Boss 取英文名）；
- 更新 `plugins\BossRush\BossRush.template.ini` 的 `BossKeys=`；
- 更新 `<游戏>\plugins\BossRush.ini` 的 `BossKeys=`。

可选参数：`--game <Nioh3目录>`、`--ini <BossRush.ini>`、`--out <tsv>`、`--no-game-ini`。

## 说明

- 出生记录布局/实体布局是本版本的固定结构偏移；代码地址优先用 `.text` 唯一 AOB 解析，AOB 未命中时用 RVA + 原地特征码校验兜底，多重命中则拒绝安装对应钩子并写日志（详见 `analysis/game-update-maintenance.md`）。
- 自动模式：楼层之主房（mode 3）锁定记录 `0xDC0`；放开阵将房时也只匹配修罗任务（`missionId=0x7B58`）且 key 在 `BossKeys` 池里的记录；需要固定某一层时仍可用 `SpawnRecordId` 覆盖。
- 早期直接延迟生成会让游戏在等待期间由脚本判定 Boss 死亡并触发通关；现在通过延迟期间对当前目标记录拦截 `RecordIsDieOrDying`（外加 `SetMissionClear` 兜底）解决这个问题，`NextBossDelayMinSec=0` 且 `NextBossDelayMaxSec=0` 可恢复旧的立即刷新行为。
