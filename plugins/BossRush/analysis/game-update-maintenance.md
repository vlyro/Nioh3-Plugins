# BossRush 游戏更新维护手册（逆向与修复指南）

> 本文基于 **Nioh3 v3.0.2.0** 实测逆向结果整理，目标是游戏更新后能快速判断失效原因、重新定位地址/偏移并修复插件。
> 所有逆向事实均来自运行内存只读分析与实机验证。不要在不确认偏移的情况下直接改内存硬试。

## 0. 维护时的安全与工程约束

- **只读分析优先**：用 `ReadProcessMemory`（RPM）读运行中的游戏内存分析代码与数据，不要下 CE 调试断点、不要外部线程调游戏实体/物理函数、不要整块转储几十 GB 或写超大内存 dump 文件。游戏 100GB+，大扫描请限制在 `.text` 段。
- **磁盘上的 `Nioh3.exe` `.text` 是加密的**：反汇编和搜 AOB 必须读**运行中进程**的 `.text`；`.rdata` / `.pdata` 在磁盘上是明文，可用 `pefile` 读 `.pdata`（12 字节 `{beginRva, endRva, unwindRva}`）切函数边界、找函数引用。
- **被 BossRush hook 的函数入口字节已被改写**：`applyDamage`、`setMissionClear`、`recordDieOrDying`、`spawnFactory`（`0x3C2924`）这四个函数在插件加载后序言被 inline hook 覆盖。用 AOB 脚本重扫地址时，要么**先临时移走 `plugins/BossRush.dll` 再启动游戏**，要么在 Hook 安装前扫，否则这 4 个函数会因入口字节被改而扫不到。
- **只本地提交、不推送**：提交只包含 `plugins/BossRush` 下的文件，不要顺手提交工作区里 `MeshTokenProbe`、`Nioh3ModLoader` 等其他插件的改动。
- **构建与部署**：游戏运行时会锁住 `BossRush.dll`，导致编译最后一步 `cmake -E copy` 报错（编译本身已成功但旧 DLL 仍在游戏里）。必须先正常退出游戏再执行：
  ```bash
  cmake --build build --target BossRush --config Release
  ```
  需要重开游戏时用 Steam `steam://run/3681010` 拉起即可；取 PID 用 PowerShell `Get-Process Nioh3` 的 `Id`（Git Bash `ps -W` 第一列是 cygwin pid，不是 Windows PID）。

## 1. 地址与偏移的解析策略（先懂机制再排查）

BossRush 对**代码地址**有双层保护，对**结构体字段偏移**没有自动保护：

1. **代码地址（AOB + RVA 兜底，`src/resolver.cpp`）**：
   - 先用 IDA 风格特征码（AOB）在 `.text` 扫：`CountIDAPatternMatches(pattern, 2)` 恰好为 1 → 直接用；
   - AOB 命中 **>1 次** → 拒绝打补丁并在日志报 `pattern is not unique`（防止误改相似函数）；
   - AOB 命中 **0 次** → 走 `exeBase + kXxxRva` 兜底，并在该地址**原地匹配同一条 AOB 特征码**（RIP/E8 位移用 `??` 通配，不受 ASLR/地址变动影响）。原地匹配也失败则每 15 秒打一条 `AOB miss and RVA fallback ... entry mismatch: <实际前16字节>` 并返回 0（不挂 hook）。
2. **结构体字段偏移（硬编码在 `include/bossrush.h`、`src/records.cpp`、`src/loot_clear.cpp`）**：
   - 如 `record+0x52`、`comp+0x37B2`、`record+0x122`、`p - 0xE0` 等，游戏更新若改类布局，**特征码全绿但逻辑会错**。所以“日志 `all code hooks ready` 但行为不对”时，优先怀疑结构体偏移。
3. **全局地址（从 AOB/兜底函数体里的 RIP 相对位移算）**：
   - `recordMgrGlobal`：在 `spawnById` 里 `+31` 读 disp32、`+35` 为 RIP 基准（`spawn + 35 + disp`）。
   - `shuraGlobal`：在 `isLevelBossMode` 里 `+0x3D` 读 disp32、`+0x41` 为 RIP 基准。
   - 若编译器调整函数内指令顺序导致 `mov reg, [rip+disp]` 不再落在这两个偏移，即使函数 AOB 对了全局地址也会算错！修的时候改 `src/hooks.cpp` 里的 `kSpawnGlobalDispOffset` / `kSpawnGlobalRipOffset` / `kShuraGlobalDispOffset` / `kShuraGlobalRipOffset`，并反汇编确认指令长度。

## 2. 代码文件职责速查

| 文件 | 职责 | 更新后常改的内容 |
|---|---|---|
| `main.cpp` | 插件入口、`BossRush.ini` 读取、启动两个 worker 线程 | 基本不用动 |
| `include/bossrush.h` | 全部结构体字段偏移常量、`State` 全局状态、`SafeRead/SafeWrite`、`ShouldHoldBossDeath`、`NextRandom` | **最常改**：record / comp 偏移 |
| `src/resolver.cpp` | `ResolveCodeAddress`（AOB + RVA 原地校验）、`MatchIdaPatternAt` | 一般不改（pattern 上限 256 字节） |
| `src/hooks.cpp` | 10 个函数的 AOB 字符串与兜底 RVA、RIP 全局偏移、5 个 inline hook（`applyDamage`、`SetMissionClear`、`RecordIsDieOrDying`、`spawnFactory`、`syncRecordKey`）以及仅解析函数指针直接调用的 `activateRecord` / `applyTierParams` / `deactivateRecord` | 函数 AOB / 兜底 RVA / RIP 偏移 / 死亡检测参数 |
| `src/boss_draw.cpp` | 按权重抽本房 Boss 序列并做抽中权重衰减 `SelectActiveBosses`（无 AOB/RVA） | 纯配置逻辑 |
| `src/records.cpp` | 记录查找 `FindTargetRecord`、Shura 模式读取、预载 `PreloadAllKeys`、切下一只 `PrepareRecordForNextBoss`（开头若发现 `record->entity` 旧实体句柄未回收，先调原生 `deactivateRecord` `0x1E388F4` 释放再写 key，防 `activateRecord` 复用死实体）/ `ActivatePreparedRecord` / `TickTransition`、仁王一難保持 `EnsureLevelBossBuffApplied`、房间状态机 `RecordWorker` | 记录字段、`deactivateRecord` AOB/RVA（在 `hooks.cpp`）、切换时清零字段、预载等待字段 |
| `src/loot_clear.cpp` | 4 个掉落迭代/删除函数 pattern 与 RVA、`mgrSlot` 定位、`ClearOnce` 遍历删除 | 4 个 pattern/RVA、`killMgr` 调用特征、`p - 0xE0` 与类型掩码 |
| `tools/update_bosskeys.py` | 从游戏 LFM 数据重建 Boss 池 `BossKeys` | Boss 名录/chara 表结构变化时看 |

配置与日志路径（`<游戏>/plugins/`）：
- `BossRush.dll`：插件本体。
- `BossRush.ini`：`Enabled`、`FloorMasterOnly`、`RandomPerRoom`、`NextBossDelayMinSec`/`MaxSec`、`ClearLootOnNextBoss`、`EnsureLevelBossBuff`、`SpawnRecordId`（默认 0 = 自动找）、`BossKeys`、`BossWeightDecay`（抽中降权系数，默认 0.5；`BossKeys` 支持 `0xKey:权重`）。
- `<游戏>/logs/BossRush.log`：唯一运行日志（排障第一入口，与其他插件日志同目录）。`Log()` 只调 `_MESSAGE`（由 `common_lib` 的 spdlog 写这里），**不要再额外用 `ofstream` 往 `plugins/` 目录写一份 `BossRush.log`**，否则会出现两份日志。另外 `NIOH3PluginLoader`（`dinput8`）自带 `SetUnhandledExceptionFilter`，游戏崩掉但 Windows 事件查看器没记录时，去看 `<游戏>/logs/NIOH3PluginLoader.log` 末尾的 `Unhandled exception captured` 块（有精确 ExceptionAddress RVA、寄存器和调用栈 RVA，极好用）。

## 3. v3.0.2.0 代码地址与兜底 RVA 清单

### 3.1 主模块 10 个函数（定义在 `src/hooks.cpp`，5 个 inline hook + 3 个解析直调 + 2 个取全局）

| 名称常量 / 日志名 | 作用与调用方式 | v3.0.2.0 RVA | 安装方式 | 关键特征 |
|---|---|---|---|---|
| `applyDamage` | 扣血/HP setter，`rcx = status`（= `comp+0x38`），`edx = damage`，`r8b/r9b` 标志 | `0xA97408` | inline hook（`HookApplyDamage`） | 被 3 个 hook 之一；`status` 用来和 Boss 的 `comp+0x38` 对比 |
| `activateRecord` | 激活出生记录，`rcx = record`（`record+0x112=1`、`+0x113=0`，state==0 且 manager 可激活时走创建流程） | `0x7388BC` | 普通调用（`FnActivateRecord`） | 不在 `.text` 扫不到时才走 RVA，已实测唯一 |
| `spawnById` | 出生记录相关函数；插件只用它的 RIP 位移推 `recordMgrGlobal` | `0x1E26BB0` | 不 hook，只取 RIP 全局 | disp 在 `+31`，RIP 末尾 `+35`（`48 8B 0D`） |
| `isLevelBossMode` | `Mission::ShuraIkusaba::IsLevelBossMode` 包装；插件只用 RIP 位移推 `shuraGlobal` | `0x26630D4` | 不 hook，只取 RIP 全局 | Shura 全局 disp 在 `+0x3D`，RIP 末尾 `+0x41` |
| `setMissionClear` | 原生任务通关函数 `void(uint32_t missionId)`（Shura 实测不调用它，仅兜底保险） | `0x1E365D0` | inline hook（`HookSetMissionClearFlag`） | 等待期若被调用则拦截并打 `suppressed mission clear` |
| `recordDieOrDying` | `bool RecordIsDieOrDying(record*)`：entity 为空返回 `record+0x11B`，否则尾调 entity 死亡状态查询 | `0x738608` | inline hook（`HookRecordIsDieOrDying`） | 由 `Character::IsDieOrDying` 脚本 handler（v3.0.2.0 RVA `0x738470`）调用 |
| `spawnFactory` | `void* (params*)`（**单参数**，调用方 `rcx` = `params`；函数入口 `mov rdx, rcx` 再把 `rcx` 换成工厂管理器后跳内部实现 `0x3C2AA8`，**hook 若误写成双参数 `(mgr, params)` 会读到 `rdx` 垃圾值导致永不匹配**）：底层角色生成工厂（`params+0x00` = `u32` 生成 key，`params+0x04` = `u32` 生成 recordId），返回实体指针 | `0x3C2924` | inline hook（`HookSpawnFactory`，兜底） | 全模块仅 25 个 E8 调用点，汇入自 `spawnById`（`0x1E26C51` 调它）、记录更新器生成包装 `0x6F42F8`（`0x6F4362` 调它）等。仅当 `paramRecId` 匹配且 `params->key != CurrentPhaseBossKey` 时才临时替换并恢复原参数（主路径 `record->key` 已是阶段 key，故 `params+0` 全程不被改动） |
| `syncRecordKey` | `void SyncRecordKeyFromSource(record*)`：从 `record+0x98/+0xA8`（`+4`）或 `+0xB8`（`+0`）取初始 key，写 `record+0x28` 与 `+0x30` packedKey，不改 `+0x118` loaded | `0x1E3C2D0` | inline hook（`HookSyncRecordKeyFromSource`） | AOB `48 83 EC 28 48 8B 81 98 00 00 00 48 85 C0 74 ?? ...`（已验证全 `.text` 唯一）；全 `.text` 唯一直接调用点 `0x4AD53E`（批重置 `0x4ACEC8` 内）。先调原函数，再对 `g.record` 且 `enabled && preloaded && !missionDone` 写入当前阶段 Boss key（`+0x28` 与 `+0x30 = 0x300000000\|key`），保证 `spawnById` 后续初始化与实体 key 一致 |
| `deactivateRecord` | `void DeactivateRecord(record*)`：释放 `record->entity` 句柄（`0x158CA8`）、通知管理器并置 `loaded=0, state=0, +0x126=0` | `0x1E388F4` | 仅解析地址直接调用（不 hook） | 在 `PrepareRecordForNextBoss` 开头若旧 `entity` 句柄残留则调用它清理，防 `activateRecord` 复用死实体 |

补充参考（插件不直接调用，逆向时用得上）：
- `spawnById` 内部用 RIP 读 `48 8B 0D disp32`（`[rip+31]` 位置，`+35` 结束），得出全局变量地址 `recordMgrGlobal`。
- 掉落清理用的 4 个函数（`src/loot_clear.cpp`）：

| 代码名 | 含义 | v3.0.2.0 RVA | AOB 匹配数（v3.0.2.0） | 选取规则与通配位置 |
|---|---|---|---|---|
| `kill` (`kKillB`) | 掉落移除 `kill(mgr, itemObj)` | `0x138F1D0` | **1（唯一）** | 必须 `nk==1`；通配字节 `+5..+8`（`0F 84` 后的 jz rel32） |
| `get` (`kGetB`) | 取掉落链表头填充 `Iter(32B)`，`rcx` 入参、`rax` 返回或写栈上 Iter | `0x72C4F4` | 2（另一处 `0x4E94C4`） | 通配 `+10..+13`（RIP disp32）和 `+15..+18`（call rel32）；再用“其 RIP 全局槽位 ∈ `killMgr`”交叉筛唯一；槽位为 `get+14+disp` |
| `bind` (`kBindB`) | `bind(&it, raw.cur, raw.sent)` 迭代器绑定 | `0x898EE8` | 5 | 33 字节全固定；`nb>=1` 取 `hit[0]`，**仅 `nb==0`** 走 RVA 兜底 |
| `next` (`kNextB`) | `next(&it)` 迭代器步进 | `0x551AC8` | 3 | 55 字节全固定；`nn>=1` 取 `hit[0]`，**仅 `nn==0`** 走 RVA 兜底 |

> 注意 `bind`/`next` 多重命中取第一个的做法：更新后若 `Scan` 还能在别处扫到多个匹配，可能选错函数而**不会触发兜底**。如果掉落清理行为异常但 `loot_clear: ready` 显示 `bind`/`next` 匹配数与旧版不同，应优先怀疑这两个。更可靠的重新定位方法：**找 `get` 的调用点**，它们调用 `get` 后紧接着调用 `bind` 和 `next`（三个函数同属一个迭代器模式，可直接交叉验证）。

## 4. 结构体布局与全局指针链（无兜底，更新重点核对）

### 4.1 出生记录（Spawn Record）布局

| 偏移 | 类型 | 含义 / 插件用法 | 位置 |
|---|---|---|---|
| `+0x00` | `ptr` | 当前 Boss 实体指针 `entity`；插件只读（原版死亡回收自己清零），**切 Boss 前不要清零** | `records.cpp` / `hooks.cpp` |
| `+0x04` | `u32` | 实体上的对应字段是记录 ID（Boss 实体 `[entity+4] = 0xDC0`）；不是 `record+4` 记录 ID | 分析用 |
| `+0x08, +0x10` | `qword` | 内部指针字段，插件**不写** | 原生内部字段 |
| `+0x18` | `qword` | **参数行指针**（原生 `0x6F5D20`、`0x1E35A0C` 会 `mov rax,[rec+0x18]` 直接解引用；为 0 时退化去读 `record+0x98`）。**绝不清零、绝不动写它！** | 原生内部指针 |
| `+0x20` | `u32` | 记录 ID（应与表里的 `id` 一致，楼层之主为 `0xDC0`） | `FindTargetRecord` |
| `+0x24` | `u32` | missionId（修罗战场为 `0x7B58`；插件要求非 0） | `FindTargetRecord` |
| `+0x28` | `u32` | **Boss 的 group-3 key**（如 `0xB68FA`） | `WriteRecordKey` |
| `+0x98, +0xA8, +0xB8` | `ptr` | **出生来源描述指针**：`+0xB8` 指向的 dword 即初始 key（`+0x98/+0xA8` 指向结构的 `+4` 处是 key）。原生 `SyncRecordKeyFromSource`（`0x1E3C2D0`）据此把 `+0x28` key 改回初始值。**插件绝不写这三个指针本身或其指向的共享内存**；插件 hook `SyncRecordKeyFromSource` 在原函数跑完后把 `+0x28/+0x30` 改写为当前阶段 Boss key（`spawnFactory` 只作兜底），保证刷出 Boss 为当前阶段 key | 只读（源指针） |
| `+0x30` | `u64` | **packedKey** = `0x300000000 \| key`（group 3 标记） | `WriteRecordKey` |
| `+0x52` | `u8` | 状态：`0=休眠`、`1=加载中`、`2=活跃` | 全程核心状态 |
| `+0x112` / `+0x113` | `u8` | 激活标志（`activateRecord` 会写 `+0x112=1, +0x113=0`）；重置时清 0 | `PrepareRecordForNextBoss` |
| `+0x118` | `u8` | 资源已加载标志：写 key 后清零，游戏加载器载入完写回 `1`；非死亡重置后 `syncRecordKey` 保持 key 为已预载的阶段 key，worker 不再清它也不再 1.8s 兜底预刷（只写回 key 并清 `+0x11A/+0x11B`，等玩家再触发由原生脚本现场刷出） | `PreloadAllKeys` |
| `+0x11A` / `+0x11B` | `u8` | 状态标志字节；`+0x11B` 被 `RecordIsDieOrDying` 在 entity 为空时返回；重置时清 0 | `records.cpp` |
| `+0x11D` | `u8` | **原生区域重载/重置标志（原生活跃 Boss 记录上为 `1`）**：`0x4ACEC8` 第一遍循环（`0x4AD06B`）检查 `+0x11D != 0`（或描述符 `+0x08 & 2`）时，调 `0x158CA8` 释放实体句柄并调 `0xA8828C`（清 `+0x112/+0x113/+0x11A`），使记录短暂退回 `state=0`（`entity=0, loaded=1, key` 不变），随后原生重刷满血 Boss 回 `state=2`。**绝不可清零 `+0x11D`**（插件曾强制清 0 导致传送回家再回来旧 Boss 不被原生重置而残留原地）。纯原版只读基准已验证该 `2→0(ent=0,100ms)→2(满血)` 时序 | 只读 / 不可写铁律 |
| `+0x12B` / `+0x12E` / `+0x17C` | `u8` | 休眠重置时清 0 的计时/状态标志 | `PrepareRecordForNextBoss` |
| `+0x121` | `u8` | 难度特性（tier/一難）资格标记（原生 `0x1E40F34` 会给 `0xDC0` 置 1；`0x6F5748` 检查它来决定是否跑 `ApplyTierParams`）；楼层之主记录原本就是 1，阵将记录常为 0，插件在 `PrepareRecordForNextBoss` 里写 1 | `PrepareRecordForNextBoss` |
| `+0x122` | `u8` | **仁王一難压制字节**：非 0 时游戏周期函数强制清 `comp+0x37B2=0`；插件在重置、激活后、以及游戏线程 hook 里清 0 | `EnsureLevelBossBuffApplied` |
| `+0x126` | `u8` | 距离/区域重置停用请求标志：原生 `ShuraIkusaba::CreateBoss`（RVA `0x262EBC4`）和 `Chara::Create` 在 `call activateRecord` 后都会写 `mov byte [record+0x126], 0`。记录管理器循环 `0xEE31F0`（`0xEE330F`/`0xEE3342`）在 `+0x126 != 0` 且距离超阈值时、以及 `0x4ACEC8`（`0x4AD0A2`→`0x4AD0AE`）在 `+0x126 != 0` 时都会调 `0x1E388F4` 停用记录（释放实体、`+0x118=0`、`state=0`）。插件**只在** `ActivatePreparedRecord` 里 `activate` 后补写一次 `0`（`kRecCreateFlag`），**worker 绝不清它**（否则传送回家再回来 Boss 仍活着、门外显示血条名字） | `ActivatePreparedRecord` |

楼层之主记录 ID：`0xDC0`（`kFloorMasterRecordId`）。`mode=3` 的楼层之主房原版 `ShuraIkusaba::CreateBoss` 固定激活 `0xDC0`；`0xDBA` / `0xDB9` 属于 `mode=2` 阵将房（`0xDB6..0xDBF` 一组）。若游戏更新改了楼层之主记录 ID，改 `include/bossrush.h` 的 `kFloorMasterRecordId`。

### 4.2 全局指针链层级（精确按代码解引用层数）

记 `recordGlobal = g.recordMgrGlobal`（`spawnById` 里 RIP 推出的**全局变量地址**）：

```
manager = *recordGlobal
table   = *manager                 // 代码里变量名叫 table，实为 manager 的第一个成员结构
wrapper = *(table + 0x48)          // 记录容器包装对象
array   = *wrapper                 // 排序后的记录数组首地址
count   = *(wrapper + 8)           // u64 元素数（插件要求 1..4096）
每个元素 16 字节: { u32 id, u32 pad, record* ptr }   // 按 id 二分有序
```
- `table + 0x3026`（u8）：Shura 任务激活标记（`kShuraActiveOffset`，非 0 才认为在修罗任务里）。
- `table + 0x2691` / `table + 0x2725`：`canActivate` / `clearState`，**只用于日志打印**，不参与插件分支判断（`kMgrCanActivateOffset` / `kMgrClearStateOffset`）。
- Shura 状态实例链（`shuraGlobal` 是 `isLevelBossMode` 里第二条 RIP 加载推出的**全局变量地址**）：
  ```
  outer = *shuraGlobal
  shura = *(outer + 8)
  level = *(shura + 0x4C)   // u8 楼层号
  mode  = *(shura + 0x4D)   // u8: 1=开放场地, 2=阵将, 3=楼层之主
  ```
  只有 `g_floorMasterOnly=1` 且 `mode != 3` 时房间被标记 `roomMode=2` 保持原版。

### 4.3 实体与 Status 组件（`comp`）偏移

| 偏移 | 含义 | 插件用途 |
|---|---|---|
| `entity + 0x3A0` | `status` / 属性组件指针 `comp` | 定位 Boss 的 HP 与特性容器 |
| `comp + 0x38` | status 子对象基址（`kStatusSubobjectOffset`） | 扣血 hook 的第一个参数 `status` 等于它才认定是“当前目标 Boss” |
| `comp + 0x38 + 0x20`（= `comp+0x58`） | 当前 HP（u32） | 判死亡与日志（`kStatusHp`） |
| `comp + 0x38 + 0x10`（= `comp+0x48`） | 死亡标志（u32，`1`=死） | 判死亡（`kStatusDeadFlag`） |
| `comp + 0x37B1` | 特性参数启用子标志（`ApplyTierParams` 相关） | 分析参考 |
| `comp + 0x37B2` | **一難特性总启用字节**：为 0 时整套特性标志与图标关闭 | 插件置 1（`kCompTraitEnable`） |
| `comp + 0x37B4` | **一難特性位图**（u32）：bit7/8 对应战界组，bit `0xB`（`0x800`）对应仁王一難图标覆盖 | 插件置 `0x800`（`kCompTraitBits` / `kTraitNiohBitMask`） |

## 5. 各核心机制原理与失效现象对照

### 5.1 预载与随机三连战
- 记录 `state==0` 且判定为可替换房间（`roomMode=1`）后，`SelectActiveBosses` 抽取 **`activeCount = min(RandomPerRoom, kMaxBossKeys)`** 个 key：先不放回抽 `min(active, poolCount)` 个，池子不够 `RandomPerRoom` 时再从全池按权重补足剩余槽位（`PreloadAllKeys` 对连续相同 key 跳过重载）。调 `PreloadAllKeys` 依次：写 `key`/`packedKey` → 清 `+0x118` → 每 5ms 轮询直到 `+0x118 == 1`（最多 800 次 = 4s 超时）且 `state` 保持 0；最后保证第 1 只 key 资源已加载。
- 第 1 只仍由**原版脚本**自己调 `activateRecord` 刷出（插件不替它刷第 1 只）。
- `applyDamage` hook 里确认是目标 Boss（`status == comp+0x38`）且原版扣血执行后 `dead==1 || hp==0`：非最后一只且 `g.transitioning` CAS 成功 → 生成延迟毫秒数；`delayMs > 0` 只设 `pendingPhase` 和 `delayDeadlineMs`（**绝不在扣血 hook 里 Sleep**，会卡死游戏主线程）；worker 线程每秒打等待日志，到期后进入最多 **2 轮**的 `PrepareRecordForNextBoss`（重置字段+清 `+0x122`）→ `LoadPreparedRecordAssets` → `ActivatePreparedRecord("delayed")`（含 `activateRecord` + `record+0x126=0`）→ 最多 5s 等实体存活（`entity!=0 && state!=0 && dead==0 && hp>0`），两轮期间 `g.transitioning` 一直保持 `true`，确认存活（或两轮都失败）后才统一清 `delayDeadlineMs` 和 `transitioning`。

### 5.2 等待期不误触发任务完成（`RecordIsDieOrDying`）
- 原版楼层之主脚本协程在 `CreateBoss` 后循环调 `Character::IsDieOrDying`（内部调 `RecordIsDieOrDying`）。Boss 一死约 11ms 内脚本就继续执行 `StopBossBGM → BossBattleModeEnd → UI::RequestMissionClearEffect` 并退出协程，之后任务标记完成，后续刷出的 Boss 无法战斗或打不了第 2 只。
- 插件 hook `RecordIsDieOrDying`：当原版返回 `true` 且 `ShouldHoldBossDeath()`（`g.enabled && g.transitioning && deadline > 0 && now <= deadline + 30000`）且入参 `record == g.record` 时返回 `false`，让脚本继续停在它自己的等待循环里。下一只确认存活、释放 `transitioning` 后 `g.record` 指向新活 Boss，自然返回 `false`。`SetMissionClear` 的 hook 只是兜底保险（Shura 实测不走它；弹 UI 的是 `UI::RequestMissionClearEffect`，handler RVA `0x2638FD8`，它直接写 UI 全局 `+0x2BD0=1`，不走 `SetMissionClear`）。
- **正常尸体/记录回收（不是异常）**：Boss 死亡后约 6 秒，原生每帧记录更新器 `0x1F40E4` 会清理尸体并把 `record->entity` 置 0、`state` 清 0、`record+0x11B` 置 1。entity 为 0 时 `RecordIsDieOrDying`（RVA `0x738608`）直接返回 `record+0x11B`（即为真），因此**在延迟到期刷出下一只之前必须一直靠 `transitioning` 拦截它**。`0x1F40E4` 里 `call 0x1F46F8`（`ShouldDespawn`）返回真走 `0x1F41E5 call 0x158CA8` 分支也属于这套实体清理逻辑；`record+0x18` 在健康存活的 Boss 记录上也可以为 0（实测 `0x9920E` 全程 `+0x18=0`），不要写它。
- **误判复盘（小池测试陷阱）**：旧 `SelectActiveBosses` 用 `active = min(perRoom, poolCount)` 不放回抽。排查时若把 `BossKeys` 缩到 1～2 个 key 做测试，`activeCount` 会变成 1～2，导致第 1 只（或第 2 只）直接被 `HookApplyDamage` 当成最后一只放行原版通关，表现为“打死第一只立刻弹任务完成 / key 不是 Boss”。`0x83AB9`（Fourth Blood-spurting Ogin）、`0x9920E`（Beatrice the Prudent）等均已实测是正常可刷出的 Boss。修正为 `activeCount = min(RandomPerRoom, kMaxBossKeys)` 后，实测 `FloorMasterOnly=0`、`NextBossDelay=10s` 在 mode 2（记录 `0xDBA`）连续 4 组三连战均正常切换，通关标志 `managerTable+0x2725`（同时监控 `+0x2BD0`）全程为 0，只在第 3 只 Boss 死亡那一帧变 1。

### 5.3 掉落清理（`ClearLootOnNextBoss=1`）
- 目的：击杀后的掉落保留给玩家在 5–10 秒延迟期间捡；下一只出来时清掉剩下的，避免越积越多，且不把装备发给玩家（调用 manager 的 remove 而不是拾取接口）。
- `loot_clear.cpp` 遍历 `get`/`bind`/`next` 迭代器：每一步先取当前节点游标 `p = it.cur` 再 `next(&it)`，**真实掉落对象地址 = `p - 0xE0`**，对象首 dword `ty` 需满足 `(ty & 0xFFFFFFF0) == 0x10` 才收集；每次最多收集 64 个、最多走 512 步；收集完再逐个复核类型并调 `f.kill(mgr, obj)`，其中 `mgr = *(f.mgrSlot)`。
- 清理在**游戏线程**执行（`HookApplyDamage` / `HookRecordIsDieOrDying` 里 `FlushPendingLootClear`），带 SEH `__try/__except` 保护。**不要**改到 worker 线程直接调 `ClearRemaining`（迭代器/删除不是线程安全的）。

### 5.4 第 2、3 只的“仁王一難”被动（`EnsureLevelBossBuff=1`）
- 仁王一難（`t_status` 中 Status ID `0x40`）**不在普通 buff 链表/红黑树（`comp+0x3128`）里**，而是难度特性标志驱动：
  - `t_status` 表：`paramMgr = *([paramMgrHolder])`（holder 全局 RVA `0x48EC640`），`t_status = *(paramMgr + 0x7A0)`；行步长 `0x1C`、数据从 `*[t_status] + 8` 开始，`+0x00` nameId、`+0x04` descId、`+0x08` 标志字节（`0x40` 行该字节为 `0x68`，带 `0x20` 特性图标位）、`+0x14` u16 statusId（`0x40`）；哈希桶在 `t_status+0x20`（查找函数 `0x3560F0` / `0x356140`）。
  - `comp+0x37B4` 位图：bit7+bit8 对应 `0x86`（战界的一難）组标志；bit `0xB`（`0x800`）是更高一档的覆盖位。原生 `ApplyTierParams`（`0x2303FD4`）只在 `TierFunc()`（`0x230E0F4`）返回 2 时置 `0xB` 位；当前第 8 层 `TierFunc` 返回 1，所以只靠调 `ApplyTierParams` **不会**给 `0xB` 位（这是实测走通的坑，不要退回那个方案）。
  - 血条图标选择器 `0x1F31460`（**有两道前置门槛**，缺一不可）：① `TestFlag(15)` 或 `TestFlag(14)` 为真（即 `comp+0x37B2==1` 且 `comp+0x37B4` 的 **bit 15 `0x8000` 或 bit 14 `0x4000` 至少一位为 1**），否则 `dl=0` 直接跳过整个 `0x86/0x40` 图标分支；② `dword [comp+0x3110] == 0`（`0xA52E04` 实际等价于读这一个 dword，非 0 时 `r14b=1` 不 append 图标）。两道门槛都过后才按：bit7&8 → `0x86`，bit `0xB` 覆盖为 `0x40`。**阵将记录 `+0x121` 常为 0，原生不会跑 `ApplyTierParams`，导致位图只有插件补的 `0x800` 而缺 `0x4000/0x8000`（实测模式 2 下位图 `0x800` 无图标、补成 `0x8980` 立即出图标）**，因此插件在 `en==0` 或 `(bits & 0xC000)==0` 时调用一次原生 `ApplyTierParams`（AOB + RVA `0x2303FD4` 解析，参数 `edx=0, r8b=managerTable+0x2C38, r9b=(managerTable+0x3026!=0)`，内部倍率是幂等的不会叠乘），再置 `en=1` 和 `|0x800`。
  - 压制源：游戏每帧/周期调用的 `0x3209C8`（内部跳到冷块 `0x1B5A29C`）检查：若 `comp+0x37B1 != 0` 且 `comp+0x37B2 != 0`，再根据实体/记录找到记录并检查 `record+0x122 != 0` → 强制把 `comp+0x37B2` 清成 0！
  - 延迟重新激活时 `record+0x122` 会变成 1（Boss 1 原版出场时为 0），导致第 2、3 只一启用就被清。
- 插件现方案（已实测整局稳定）：重置/激活记录后把 `record+0x122` 清 0；在新 Boss 实体出现后前 5 秒内（`applyDamage` / `RecordIsDieOrDying` 游戏线程 hook 内，100ms 节流）保持 `record+0x122=0`、`comp+0x37B2=1`、置 `comp+0x37B4 |= 0x800`。日志 `level boss trait ensure` 会打印首次的 `enable` 与 `bits` 变化。
- 血量说明（供对照判断倍率是否正常）：实际 HP = `t_chara` 基础血量（`t_chara+0x18`）× 楼层倍率。实测酒吞童子 `0xB68FA` 与 Boarhead Demon `0x684` 基础都是 20000、HP 都是 `329954`；亲鸾 `0xC36C2` 基础是 9000、HP 为 `148479`（恰为 0.45 倍），楼层倍率三者一致，属正常现象。

### 5.5 症状 → 定位方向速查表

| 现象 / 日志特征 | 最可能原因 | 查哪里、改哪里 |
|---|---|---|
| 启动卡在 `still resolving/installing hooks` 或出现 `entry mismatch` | AOB 失效且 RVA 已变 | 用第 6 节脚本在未加载 BossRush 的进程里重定位函数，更新 `src/hooks.cpp` 的 AOB 和 `kXxxRva` |
| 启动有 `resolved ...` 但运行时找不到 Boss 记录（`Shura boss record not present` 一直刷） | `recordMgrGlobal` 的 RIP 位置偏移不对；`table+0x48` 或记录 `+0x20` 字段偏移变了；楼层之主记录不再是 `0xDC0` | 核对 `spawnById` 反汇编里的 `mov rcx,[rip+disp]` 位置与 `kSpawnGlobalDispOffset/RipOffset`；用内存浏览工具核对 `recordGlobal` 指针链（4.2 节）；查新记录 ID |
| 阵将房也被替换 / 楼层之主房提示 mode 不对 | `shuraGlobal` 的 RIP 位置（`+0x3D/+0x41`）不对，或 `Shura` `+0x4C/+0x4D/+0x3026` 偏移变了 | 反汇编 `isLevelBossMode` 确认 `48 8B 05`（或对应 `mov reg,[rip]`）位置；在楼层之主房读 Shura 实例附近字节找值为 `3` 的 mode 字节 |
| 预载超时 `preload timed out` 或刷出来还是原版 Boss | key/packedKey（`+0x28/+0x30`）或 loaded 字节 `+0x118` 偏移变了，或 packed 前缀不再是 `0x300000000` | 找记录结构里原 key 所在位置（用 `BossKeys` 里已知 key 搜 `record` 周边 0x200 字节），同步改 `WriteRecordKey` 和 `kRecLoaded` |
| 打死 Boss 完全不进入下一只（原版又刷别的或卡死） | `applyDamage` 原型或 `status` 指针层级变了（`comp+0x3A0` / `comp+0x38`），或 `kStatusHp`/`kStatusDeadFlag` 偏移变了 | 用 CE 内存查看（只读，不设断点）确认 Boss 实体 `+0x3A0` 指向的对象、`+0x38` 子对象、HP 所在位置；确认 `applyDamage` hook 有没有被触发（临时看 `record state` 日志或打一条计数日志） |
| 第 1 只死后立刻弹“任务完成”，第 2 只无法打 | `recordDieOrDying` AOB 失效/RVA 变了，或脚本协程改成直接调 entity 死亡查询而不走 `RecordIsDieOrDying` | 先核对 `recordDieOrDying` hook 是否安装成功；反汇编脚本 handler `Character::IsDieOrDying`（v3.0.2.0 RVA `0x738470`）确认它调的是哪个查询函数，必要时 hook 那个更底层的死亡查询函数（注意只对本记录/本 Boss 且只在延迟窗口内返回 false） |
| 第 2/3 只刷出后很快报错或卡死、不进入下一状态 | `PrepareRecordForNextBoss` 写的休眠标志字节（`+0x112/+0x113/+0x11A/+0x11B/+0x12B/+0x12E/+0x17C`）在新版偏移变了，残留旧状态导致 `activateRecord` 不重建 | 对比一次原版 Boss 死亡回收后 `record` 的 0x180 字节内容与插件重置后的差异，只调整这些**字节**标志位偏移（绝不清指针槽！）；日志看 `activation returned (delayed)` 的 `state/loaded/entity` |
| 刷出的是原版初始 Boss 而非随机 Boss（或批重置/传送重刷后变回原版 Boss），或某次原生刷怪路径没走到 `spawnFactory`（RVA `0x3C2924`）导致没换 key | `spawnFactory` AOB/RVA 失效或参数布局（`params+0` key、`params+4` recordId）变了；或某条生成路径绕过了 `0x3C2924`（如直接调工厂内部目标） | 确认启动日志有 `installed spawnFactory hook` 且无 `entry mismatch`，触发/传送重刷时看有无 `spawn factory: recordId=... key 0x... -> 0x...`。若版本更新：①用 `0x1E26BB0`（`spawnById`）里 `mov edx,[rec+0x28]` 之后构造参数块并 `call` 的目标定位 `0x3C2924`（并核对 `0x6F42F8` 内 `call` 也指向它）；②在 `0x3C2924` 的直接调用点里核对 `spawnById`/`0x6F42F8` 来源；③核对 `params+4` 的 recordId 与 `record+0x20` 一致；④传送重刷若出现“换 key 成功但 Boss 站着不动/不战斗”，检查 `syncRecordKey` hook 是否装上、`spawn factory` 日志里 `key` 前后是否相等（经 `spawnById` 时 `caller` 恒为 `0x1E26C56`；要区分 `spawnById` 的上层来源看其两个直接调用点：`0x4AD56B` 是 `0x4ACEC8` 立即预刷，`0x1B330DA` 是 `0x1F5FBC` 正常生成路径）。**切勿**用“写 `record+0x28` 后过一段时间再改回”的时间窗补丁（会与原生重刷错拍），也绝不可清 `+0x11D` |
| 第 2/3 只没有仁王一難图标（日志有 `level boss trait ensure`） | `record+0x122` 或 `comp+0x37B2/0x37B4` 偏移变了；或 `0xB` 位含义变了 | 看日志里 `bits` 读数是否合理（正常应是 `0x8xxx` 或 `0x4xxx` 附近，而不是离谱的大数）；找新的清启用字节的函数（v3.0.2.0 的 `0x1B5A29C` 与 `0x6F831E` 等写 `+0x37B2` 的位置，按特征搜 `C6 8? B2 37 00 00 00` 类机器码）重新确认三个字段偏移 |
| 下一只出来后掉落没清 / `loot_clear` 报 `disabled` / `not uniquely identified` | 4 个 pattern 或 RVA 失效，或 `RcxGlobalsBeforeCall` 找不到 `mov rcx,[rip]`（比如改成用别的寄存器装 manager 槽位） | 用脚本重定位 `kill`（唯一匹配最好找）；若 `remove calls on mgr=0`，反汇编 `kill` 的调用点看加载全局槽位用了哪个寄存器，修改 `RcxGlobalsBeforeCall` 匹配（如 `48 8B 1D` = `mov rbx` 对应使用寄存器校验）；若清理范围不对查 `p - 0xE0` 与 `(ty & 0xFFFFFFF0) == 0x10` |

### 5.6 任务完成后偶发崩溃复盘与代码铁律（勿回退）

v3.0.2.0 曾出现“最后一只打完弹出任务完成后偶尔崩溃”。通过 `NIOH3PluginLoader.log` 的 `Unhandled exception captured` 报告与 `BossRush.log` 时间戳交叉比对，实锤了三处根因（当时的旧代码）：

1. **任务完成后重新预载正在销毁的记录（最主要原因）**
   - 旧逻辑把“记录 `state==0` 且 key 变回非当前预期值”一律当成“玩家死亡/退出 Boss 门，房间重置”。但**任务完成后原版也会把记录 key 还原成初始 key**，于是插件在结算/卸载阶段调 `PreloadAllKeys` 重写 key、清 `+0x118` 并触发异步加载器加载正在回收的记录。
   - 实证 A：`22:11:55` 最后一只死 → `22:12:07.659` `boss room reset` 开始写 key 预载 → **68ms 后 `22:12:07.730` 崩溃**（`0xC0000005`，崩点 `Nioh3.exe+0x158F8C`，栈穿过 `spawnById` 邻域 `+0x1E279E1 / +0x1E27BBF / +0x1E38923`）。
   - 实证 B：`22:37:32` 同样 `boss room reset` → `22:37:43` 预载完第 1 个 key 开始写第 2 个 key（`0x431DA`）→ `22:37:45` 崩在 `Nioh3.exe+0x1DF61B5`，`RCX=0x3000000431DA`（刚写入的 packedKey 被当成指针/非法结构用）。
   - 实证 C：任务完成后另一次预载读到 `record state=191`（`0xBF` 垃圾值），证明 worker 在记录槽位已被释放/复用后还在写它的内存。
2. **清零记录指针槽导致主线程解引用空指针/野指针**
   - 旧 `PrepareRecordForNextBoss` 把 `record+0x00/+0x08/+0x10/+0x18` 四个 `u64` 槽清零。`+0x18` 是原生参数行指针（`0x6F5D20` 与 `0x1E35A0C` 直接读），被清零后原生逻辑退化去读 `record+0x98`，把它当成参数结构指针解引用 `[rax+0xD]`——实测 `17:05` 崩在 `Nioh3.exe+0x6F5D4E`（`mov al, [rax+0xd]`），`RAX=0xB605B`（一个 Boss key 数值，根本不是指针）。
3. **`FloorMasterOnly=0` 时房间准入没有下限**
   - 旧代码 `FloorMasterOnly=0` 时连 `mode==1`（开放场地）甚至非修罗任务记录（日志实例 `mission 0xAC5B`）都会接受预载，连续 4 秒超时、反复重写 key/`+0x118`，把非 Boss 生命周期记录改乱；并与同进程的 `RandomBoss.dll` 改写地图实例冲突。

现行代码对应的**不可回退铁律**（改代码或适配新版本时务必保留）：
- **封房标志 `g.missionDone`**：最后一只 Boss 死亡（`HookApplyDamage` 里 `nextPhase >= count`）时立刻 `missionDone=true` 并清 `transitioning`/`delayDeadlineMs`（同时 `phase` 置为 `count`）。在 `record == 0`（记录离开管理器）或记录指针换成新地址之前，`RecordWorker`、`TickTransition`、`PreloadAllKeys`、`EnsureLevelBossBuffApplied` 全部跳过对该记录的写操作。绝不能再用“key 还原”在 `missionDone=true` 后重开预载。
- **只写状态字节、不碰指针槽**：`PrepareRecordForNextBoss` 只写 `kRecState` 与 `+0x112/+0x113/+0x11A/+0x11B/+0x12B/+0x12E/+0x17C/+0x122` 与 `+0x121` 这些 `u8` 字段，再 `WriteRecordKey`；不写 `+0x00/+0x08/+0x10/+0x18`。`RecordIsSafeToTouch` 在每次写 key 和轮询里检查 `state <= 2`、`!missionDone`、`!shutdown` 和 `FindTargetRecord() == record`；读到 `state > 2` 立即 `g.record=0` 放弃引用。预载连续失败最多 3 次就 `preloadAborted` 熔断到换房。
- **房间准入下限**：`mode` 只接受 `3`（楼层之主，固定 `0xDC0`）或 `FloorMasterOnly=0` 时的 `2`（阵将房，且 `record->missionId == 0x7B58`、key 在池内、优先 `id` 在 `0xDB6..0xDBF`）；`mode==1`（开放场地）与 `-1` 一律 `roomMode=2` 不碰。已删掉旧的 `fallbackCount==1` 非池内记录兜底。
- **连战只数恒定**：`SelectActiveBosses` 产生的 `activeCount` 必须等于 `min(RandomPerRoom, kMaxBossKeys)`（`RandomPerRoom>0` 时），绝不能再乘 `poolCount` 上限；否则小 `BossKeys` 池会把非最后一只误判成最终 Boss 直接通关。
- **激活后对齐原生 `CreateBoss` 收尾**：`ActivatePreparedRecord` 在调完 `activateRecord` 后必须写 `record+0x126 = 0`（`kRecCreateFlag`），并清 `record+0x122`（仁王一難压制字节）。延迟切下一只在确认新 Boss 存活（`entity!=0 && state!=0 && dead==0 && hp>0`）之前绝不释放 `g.transitioning`。
- **单一日志文件**：`Log()` 只调 `_MESSAGE` 写到 `<游戏>/logs/BossRush.log`（统一放在 logs 目录），不在 `plugins/` 下另写日志文件。

### 5.7 传送回家 / 非死亡重置与生成管线（v3.0.2.0 已实机验收）

- **生成调用链与 key 一致性**：`spawnById`（`0x1E26BB0`）从 `[rec+0x28]` 取 key 放进栈上 `params+0`（`params+4 = recordId`），在 `0x1E26C51` 调单参数工厂 `0x3C2924`（返回地址 `0x1E26C56`）。工厂返回后 `spawnById` 在 `0x1E26C67` **再次读取 `params+0`** 调 `0x21D458` 取参数行做后续初始化。所以**不能只临时改 `params+0` 再恢复**：否则工厂建出的是随机 Boss，而 `spawnById` 后续拿原版 key 参数初始化，实体站着不动。另外 `SetRecordEntity`（`0x6F6B10`）会把 `record+0x28/+0x30` 回写为实体的 key/packedKey。
- **`0x4ACEC8` 批重置（warp 状态机第 1 步调用，全模块唯一调用点 `0x7CABD7`）**：第一遍释放 `+0x11D != 0` 记录的实体句柄并调 `0xA8828C`（清 `+0x112/+0x113/+0x11A`）；第二遍 `0x4AD53E` 调 `SyncRecordKeyFromSource` 还原初始 key，随后若 `rsi`（`record->entity` 快照）非 0 且 `RecordIsDieOrDying` 为假，走 `0x4AD56B spawnById` 立即预刷；若 `rsi==0`（`0x4AD543`）则**跳过立即预刷，把记录留在 `state=0, entity=0` 休眠**，等脚本触发时由 `ShuraIkusaba::CreateBoss`（`0x262EBC4` → `activateRecord` → `activateStep2` → `0x1F5FBC` → `+0xB8` 分支 `0x1B330DA` 调 `spawnById`）现场刷出。
- **插件现行做法（已实测通过）**：
  1. `HookSyncRecordKeyFromSource` 先调原函数，再把目标记录的 `+0x28` 与 `+0x30`（`0x300000000 | key`）写成当前阶段 Boss key（`transitioning` 时取 `pendingPhase`），因此 `record->key`、`params+0`、实体 key、`SetRecordEntity` 回写 key 全程一致，`spawnById` 不做任何参数修改（`spawnFactory` 只在 key 仍不一致的其他路径兜底）。
  2. 非死亡重置（回家/玩家死亡，Boss 未死）使记录回到 `state==0, entity==0` 时，`RecordWorker` 先写回当前阶段 `key/packedKey` 并清 `+0x11A/+0x11B` 保持休眠；连续严格 `state==0 && entity==0` 满 **2 秒**后调 `ResetSequenceState()`（不清 `activeKeys`/`activeCount`）+ 置 `roomMode=1`、`keepSequenceForPreload=true` 重新预载同一组 `1→2→3` 并从 phase 0 开始（不重抽；期间若 `state!=0` 或 `entity!=0` 立即取消计时，绝不与玩家提前触发的原生生成抢跑）。绝不可在重置后未等结算落地就 `PreloadAllKeys`，也不可提前兜底 `activateRecord` 把 Boss 预刷进空房间。
  3. `+0x11D` 绝不可清，`+0x126` 不由 worker 周期写。



## 6. 游戏更新后标准修复流程

### 第 1 步：看启动日志与版本
1. 看 `<游戏>/logs/BossRush.log` 里的 `initializing BossRush (game=x.y.z)` 是否仍是 `3.0.2.0`。
2. 看是否有 `all code hooks ready`、`loot_clear: ready`，是否有 `AOB miss, using RVA fallback` 或 `entry mismatch`。
   - 出现 `using RVA fallback`：说明 AOB 已经失效只是兜底 RVA 还对，**建议顺手更新 AOB 字符串**，因为下个小补丁 RVA 可能也会变。
   - `loot_clear` 若一次失败现在会自动在后续 `ClearRemaining` 重试（已去掉一次性锁存），但仍需修好根因。

### 第 2 步：准备干净的未 hook 进程（关键！）
把 `<游戏>/plugins/BossRush.dll` 临时改名（如 `BossRush.dll.off`）或移出目录，用 Steam 启动游戏进入存档主菜单或相应关卡（不需要开打，只要 `.text` 加载在内存里即可——开局启动画面后代码段就已完整解密加载）。

### 第 3 步：跑只读定位脚本核对 AOB 与 RVA
下面脚本已在 Windows Python 3.12（带 `pefile`）实测可运行；**只读内存、不写文件、不设断点、不外部调函数**。用法：把 `PID` 设为 `-1`（默认自动按进程名 `Nioh3` 查找当前运行进程）或指定 PID 直接运行，输出每个函数 AOB 命中的 RVA 列表、`rvaExactMatch`（兜底 RVA 原地匹配结果）和当前 RVA 处的前 8 字节 hex。

```python
import ctypes, json, subprocess, pefile
from ctypes import wintypes

PID = -1  # 改为整数 PID 可指定进程；默认自动找 Nioh3.exe
GAME_EXE = r'E:\SteamLibrary\steamapps\common\Nioh3\Nioh3.exe'

# 与 src/hooks.cpp 中 kXxxRva 和 kXxxPattern 一一对应
TARGETS = [
    ("applyDamage", 0xA97408,
     "48 89 5C 24 08 57 48 83 EC 20 83 79 10 01 48 8B D9 48 63 FA 75 04 32 C0 EB 4D 8B 43 20 33 C9 2B C7 89 4B 48 85 C0 7E 05 48 63 D0 EB 10 45 84 C0"),
    ("activateRecord", 0x7388BC,
     "40 53 48 83 EC 20 48 8B D9 C6 81 12 01 00 00 01 33 C9 88 8B 13 01 00 00 38 4B 52 75 22 48 8B 05 ?? ?? ?? ?? 48 8B 10 38 8A 91 26 00 00 74 10"),
    ("spawnById", 0x1E26BB0,
     "48 89 5C 24 08 55 56 57 41 56 41 57 48 8D 6C 24 F0 48 81 EC 10 01 00 00 8B D9 8B D1 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 45 33 FF 48 8B F8 48 85 C0"),
    ("isLevelBossMode", 0x26630D4,
     "48 81 EC 58 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 40 01 00 00 48 8B D1 48 8D 4C 24 30 E8 ?? ?? ?? ?? 48 8B 05 ?? ?? ?? ?? 32 D2 48 8B 08 38 91 26 30 00 00 74 13 48 8B 05 ?? ?? ?? ?? 48 8B 48 08 80 79 4D 03 75 02 B2 01 88 54 24 20"),
    ("setMissionClear", 0x1E365D0,
     "48 8B C4 48 89 58 08 48 89 68 10 48 89 70 18 48 89 78 20 41 54 41 56 41 57 48 81 EC B0 00 00 00 8B F9 8B D1 48 8B 0D ?? ?? ?? ?? 48 8B 09 E8"),
    ("recordDieOrDying", 0x738608,
     "48 8B 01 48 85 C0 75 ?? 8A 81 1B 01 00 00 C3 48 8B C8 E9 ?? ?? ?? ??"),
    ("spawnFactory", 0x3C2924,
     "48 8B D1 48 8B 0D ?? ?? ?? ?? 48 85 C9 0F 85 ?? ?? ?? ?? 33 C0 C3 CC CC 83 7A 04 00"),
    ("syncRecordKey", 0x1E3C2D0,
     "48 83 EC 28 48 8B 81 98 00 00 00 48 85 C0 74 ?? 8B 50 04 EB ?? 48 8B 81 A8 00 00 00 48 85 C0 75 ?? 48 8B 81 B8 00 00 00 48 85 C0 74 ?? 8B 10 E8 ?? ?? ?? ?? 48 83 C4 28 C3"),
    ("deactivateRecord", 0x1E388F4,
     "40 53 48 83 EC 20 48 8B D9 E8 ?? ?? ?? ?? 80 B9 18 01 00 00 00"),
    ("applyTierParams", 0x2303FD4,
     "48 85 C9 0F 84 ?? ?? ?? ?? 48 8B C4 48 89 58 08 48 89 68 10 48 89 70 20 44 88 40 18 57 41 54 41 55"),
    # loot_clear.cpp 的 4 个函数（字节序列版见下方）
]

LOOT_TARGETS = [
    ("lootKill", 0x138F1D0,
     "48 85 D2 0F 84 ?? ?? ?? ?? 53 57 48 83 EC 28 44 8B 02 48 8B DA 41 83 E0 F0 48 89 6C 24 40 41 C1 E0 0C 48 8B F9 44 0B 42 04 48 81 C2 E0 00 00 00"),
    ("lootGet", 0x72C4F4,
     "48 83 EC 28 48 8B D1 48 8B 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8B C2 48 83 C4 28 C3"),
    ("lootBind", 0x898EE8,
     "48 83 21 00 48 83 61 08 00 48 89 51 10 4C 89 41 18 49 3B D0 74 06 48 8B 02 48 89 01 48 8B C1 C3"),
    ("lootNext", 0x551AC8,
     "48 8B 01 45 33 C0 48 8B 10 48 89 11 48 8B 41 08 48 3B D0 74 01 C3 48 8B 51 10 48 83 C2 10 48 89 51 10 48 3B 51 18 74 0F 48 8B 12 49 8B C0 48 89 11 4C 89 41 08 EB D9 4C 89 41 08 4C 89 01 C3"),
]

TARGETS.extend(LOOT_TARGETS)

if PID <= 0:
    info = json.loads(subprocess.check_output(
        ['powershell', '-NoProfile', '-Command',
         'Get-Process -Name Nioh3 -ErrorAction Stop | Select-Object -First 1 Id, '
         '@{N="Base";E={$_.MainModule.BaseAddress.ToInt64()}} | ConvertTo-Json -Compress'],
        text=True))
    PID, base = int(info['Id']), int(info['Base'])
else:
    base = int(subprocess.check_output(
        ['powershell', '-NoProfile', '-Command',
         f'(Get-Process -Id {PID}).MainModule.BaseAddress.ToInt64()'], text=True).strip())

k32 = ctypes.windll.kernel32
k32.OpenProcess.restype = wintypes.HANDLE
k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
k32.CloseHandle.argtypes = [wintypes.HANDLE]
proc = k32.OpenProcess(0x1010, False, PID)
assert proc, 'OpenProcess 失败（权限不足或进程未运行）'

def rpm(addr, size):
    buf = ctypes.create_string_buffer(size)
    n = ctypes.c_size_t(0)
    if not k32.ReadProcessMemory(proc, ctypes.c_void_p(addr), buf, size, ctypes.byref(n)):
        return None
    return buf.raw[:n.value]

pe = pefile.PE(GAME_EXE, fast_load=True)
sec = next(s for s in pe.sections if s.Name.rstrip(b'\x00') == b'.text')
text_rva, text_size = sec.VirtualAddress, sec.SizeOfRawData
text = rpm(base + text_rva, text_size)
print(f'PID={PID} base={base:#x} .text rva={text_rva:#x} size={text_size:#x}')

for name, rva, pat in TARGETS:
    b, m = [], []
    for t in pat.split():
        if t.startswith('?'):
            b.append(0); m.append(0)
        else:
            b.append(int(t, 16)); m.append(1)
    anchor = next(i for i, x in enumerate(m) if x)
    hits, pos = [], text.find(bytes([b[anchor]]))
    while pos != -1:
        s = pos - anchor
        if s >= 0 and all((not m[j] or text[s + j] == b[j]) for j in range(len(b))):
            hits.append(text_rva + s)
        pos = text.find(bytes([b[anchor]]), pos + 1)
    at_rva = (rva - text_rva >= 0 and rva - text_rva + len(b) <= len(text)
              and all((not m[j] or text[rva - text_rva + j] == b[j]) for j in range(len(b))))
    raw_head = rpm(base + rva, 8)
    head = ' '.join(f'{x:02X}' for x in raw_head) if raw_head else 'UNREADABLE'
    print(f'{name:18s} rva={rva:#010x} AOB_hits={[hex(h) for h in hits]} '
          f'rvaMatch={at_rva} head8=[{head}]')

k32.CloseHandle(proc)
```

### 第 4 步：AOB 没命中时怎么重新做特征码
在 IDA / 反汇编器（读运行内存反汇编结果，或磁盘解密后的内存块——本机有 `capstone` + RPM 可直接线性反汇编）打开新函数位置，挑**序言 + 稳定指令**做 32~60 字节特征：
- 把 `mov reg, [rip+disp32]` 的 4 字节位移写成 `?? ?? ?? ??`；`E8 <rel32>` 的 4 字节写成 `?? ?? ?? ??`；带 `rel32` 的条件/无条件跳转位移（如 `0F 84 xx xx xx xx`、`EB xx`）把位移写成 `??`；
- 保留长度常量（如 `sub rsp, 20`、`cmp ..., 0xDC0`）和寄存器编码字节（`mov rbx, rcx` 的 `48 8B D9`）；
- 把候选 pattern 放进上面脚本（或填进代码后）确认在 `.text` 里 **hits 恰好 1 个**，且 `wantRVA` 与命中值一致后再写回 `src/hooks.cpp` / `src/loot_clear.cpp` 的 pattern 与 `kXxxRva`。
- 如果某函数在多处有相似实现无法唯一化，宁可用更长/更靠后的函数体字节（带上函数独有的常量或调用序列）来唯一化，不要靠放宽匹配规则（BossRush 刻意拒绝多重命中的 AOB）。

### 第 5 步：字段偏移核对要点（代码地址全好后仍异常时做）
- **找记录新偏移**：进 Boss 房用 CE 只读附加，搜索记录指针数组（4.2 节链），在 `record` 起始 0x180 字节里对照已知值找：`record id`（如 `0xDC0`）、`missionId`（修罗 `0x7B58`）、当前 `key`（Boss key）、`state`（未激活 0 / 加载 1 / 战斗 2 切换观察的字节）、loaded 字节（预载加载完后变 1）。把新偏移集中改到 `include/bossrush.h` 和 `records.cpp` 的零散字节常量处（`+0x12B`、`+0x12E`）。
- **找 HP / dead 偏移**：对 Boss 实体读 `[entity+0x3A0]` 得到 `comp`，扫 HP 数值变化对应的 `u32` 字段，确认 `comp+0x38` 子对象与 `applyDamage` 的 `rcx` 参数一致（可在游戏里临时加一行 hook 入口日志打印 `status` 地址来对照，验证完删掉）。
- **找仁王一難压制偏移**：若第 2/3 只丢图标，用只读工具扫游戏代码里写状态启用字节的位置（v3.0.2.0 通过反汇编找所有写 `comp+0x37B2` 的指令只有十几处，一一排除后锁定 `record+0x122` 读取者），确认新的 `record+0x122` / `comp+0x37B2` / `comp+0x37B4` 偏移；若 `0x800` 位定义变了，用 `t_status` 中 `0x40` 图标逻辑对应位核对（参考 5.4 节）。
- **掉落 `p - 0xE0` 核对**：在 `ClearOnce` 同一线程/上下文临时打印前几个 `it.cur` 附近内存的 `u32` type，找 `(ty & 0xFFFFFFF0) == 0x10` 的真实距离（原值 `p - 0xE0`）。

### 第 6 步：编译部署与实机验收
1. 恢复正常文件：如果为了扫描临时移走了 `BossRush.dll`，现在放回或编译新版本覆盖。
2. **先完全退出游戏**，执行 `cmake --build build --target BossRush --config Release`，确认末尾没有 `Error copying`。
3. 若 Boss 池可能有新 Boss 或 key 调整，先跑 `python plugins/BossRush/tools/update_bosskeys.py` 更新 `BossKeys`（详见 `README.md`）。
4. 通过 Steam 拉起游戏，等 ~15 秒看 `<游戏>/logs/BossRush.log` 确认 `all code hooks ready` 和 `loot_clear: ready`。
5. 进楼层之主房实测一整轮三连战，逐项确认：
   - 日志有 `preload complete`、第 1 只正常原版刷出；
   - 杀第 1 只后日志有 `boss phase 0 defeated ... after X ms`，延迟期间**不弹任务完成**，掉落可正常捡；
   - 第 2 只延迟刷出后日志有 `delayed boss live`、`next boss spawn: cleared remaining ground loot (removed=...)`、`level boss trait ensure`（`bits` 从 `0x4180` 变为 `0x4980` 之类，包含 `0x800` 位），画面有仁王一難图标且能正常还手/可击杀；
   - 同样验证第 3 只；最后一只击杀日志为 `final boss defeated ... leaving vanilla completion`，正常弹原版任务完成结算。
6. 验收通过后做本地 git 提交（不 push）：
   ```bash
   git add plugins/BossRush
   git commit -m "BossRush: adapt offsets and patterns for game <新版本>"
   ```
