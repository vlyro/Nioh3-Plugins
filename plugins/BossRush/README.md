# BossRush (Nioh 3 v3.0.2.0)

在修罗战场 Boss 房（出生记录 id `0xDBA`）里连续挑战 Boss 的插件。
默认每次进入一个 Boss 房，从 114 个真实 Boss 的 key 池中随机抽 3 只，逐只击破；最后一只死亡后恢复原版“任务完成”结算。

## 配置

游戏目录下的 `plugins\BossRush.ini`：

```ini
[BossRush]
Enabled=1
; 每个房间随机抽几只，0 = 关闭随机、按 BossKeys 顺序依次出场
RandomPerRoom=3
; Boss 池（3.0.2.0 游戏数据 Boss 名录中的 114 个真实 Boss key）
BossKeys=0x3921,0x3EE6,0x4BAC,...（完整列表见 BossRush.template.ini / BossRush.bosskeys.tsv）
; 可选：留空/0 = 自动查找本层 Boss 记录；只有需要强制固定 record id 时才写
; SpawnRecordId=0xDB9
```

- 每个 Boss 房重新载入时重新抽 3 只，同一房间内不会重复；跨房间可以重复。
- 旧的固定顺序模式仍保留：`RandomPerRoom=0` 时按 `BossKeys` 顺序依次出场。
- 加载存档进入 Boss 房后，请等约 1 秒，让插件完成资源预载后再开门。
- 日志：`plugins\BossRush.log`。

## 全部 BossKey

`BossRush.bosskeys.tsv` 是 3.0.2.0 游戏数据 Boss 名录里的 114 个真实 Boss key，每行：

```
key<TAB>英文名/游戏内部记录名<TAB>中文名<TAB>日文名<TAB>来源
```

- key 和名称来自当前游戏数据里未压缩的 Boss 名录表（LFM file id `0x4902`，记录 +0x04 是 Boss key，+0x08 不是 `0xFFFFFFFF`、+0x0C 为 `4.0` 的行才是 Boss；其余 `0xFFFFFFFF` 行是普通敌人）。英文名从 chara 参数表解析；`0x358F8 = Yamahime = 山姬`。
- 之前那版 184 个 key 的池子是“任务敌人表里带 boss flag（+0x9C bit 0x04）或名字含 BOSS 的所有 character”，会把小海坊主 `0x1B70C`、朱盆 `0x53347` 这类作为波次/精英 Boss 记录出现的小怪也算进来，现已全部剔除；新池子里的 114 个 key 都是 Boss 名录里的真实 Boss。
- `0x358F8` 就是修罗战场 Boss 房记录 `0xDBA` 的原始 key；插件接管后把它替换为抽到的第一只 Boss。
- 修罗战场共有 100 层，山姬只是其中一个楼层 Boss；本插件不限制楼层，凡加载 `0xDBA` 的 Boss 房都会生效。

## 实际机制

1. 插件通过 AOB 特征码定位三个函数（不使用硬编码 RVA）：
   - `spawnById`（RVA `0x1E26BB0`，用于从 RIP 相对位移推导出生记录管理器全局地址）；
   - 出生记录激活函数（RVA `0x7388BC`）；
   - 伤害/扣血函数（RVA `0xA97408`）。
2. 出生记录管理器 → 排序表 → 自动找到本层 Boss 记录：
   - 每层的出生记录 id 不同（已确认山姬层是 `0xDBA`，土蜘蛛层是 `0xDB9`），所以不再写死 `SpawnRecordId`；
   - 自动模式下找记录 `+0x20 == 表 id`、`+0x24`（任务 id）非 0、且 `+0x28` key 在 `BossKeys` 池里的那条；必要时退回到唯一的非 0 key 任务记录；
   - 只有 `SpawnRecordId` 明确配成非 0 时才走旧的固定 id 查找。
   - 如果玩家死亡/退出 Boss 门后游戏把记录 key 恢复成原始 key（如 `0x358F8`），插件检测到 `state=0` 且 key 不等于当前房间序列的预期 key，会重新洗牌并预载新的 3 只 Boss。
3. 房间载入时：
   - `RandomPerRoom>0`：从 `BossKeys` 池里洗牌抽 N 只（默认 3），只预载这 N 只；
   - `RandomPerRoom=0`：按配置顺序取前 N 只，预载整组。
   预载阶段把记录 key 依次设为抽到的 Boss，清零 `记录+0x118`，由游戏自身逐记录加载器载入组-3 + 组-4 资源；最后把记录设回第一只。
4. 在扣血函数入口下 inline hook。只有当前记录所指向实体的 HP 子对象（`entity+0x3A0` 组件 `+0x38`）受到致命伤害，且死亡标志 `+0x10` / 当前 HP `+0x20` 变化时，才：
   - 将记录 key/打包 key 改为本房间序列里的下一只 Boss；
   - 清掉旧实体指针、状态 `+0x52`、激活标志 `+0x112` 等；
   - 调用游戏自己的记录激活函数，立即生成下一只 Boss。
5. 本房间最后一只不重新激活记录，交还原版死亡流程，所以正常弹出任务完成。

## 游戏更新后重新生成 Boss 表

游戏更新后（可能出现新 Boss）直接运行：

```powershell
python plugins\BossRush\tools\update_bosskeys.py
```

脚本只读 `<游戏>\archive` 的 LFM 数据，按结构自动查找 Boss 名录表、chara 参数表和文本表，不依赖文件 id / hash，因此游戏更新换了文件也能找到。它会：

- 重写 `plugins\BossRush\BossRush.bosskeys.tsv`（key + 英文名；已有的中文/日文名会保留）；
- 更新 `plugins\BossRush\BossRush.template.ini` 的 `BossKeys=`；
- 更新 `<游戏>\plugins\BossRush.ini` 的 `BossKeys=`。

可选参数：`--game <Nioh3目录>`、`--ini <BossRush.ini>`、`--out <tsv>`、`--no-game-ini`。

## 实测记录（2026-12-21）

固定顺序模式（牛头鬼 `0xA263C` → 马头鬼 `0x782F6` → 镰鼬 `0xC76B4`）：

- 牛头鬼击杀 → 记录切到 `0x782F6`，马头鬼生成
- 马头鬼击杀 → 记录切到 `0xC76B4`，镰鼬生成
- 镰鼬击杀 → 不再切记录，正常弹出“任务完成”

三只 Boss 均使用游戏自己的资源加载、生成与显示流程；中间 Boss 的击杀不会触发任务完成。

CE 现场确认（2026-12-21，当前 3.0.2.0 游戏）：

- 修罗战场 Boss 房（画面任务“打倒阵将”）的出生记录 `0xDBA` 原始 key 为 `0x358F8`（`CH09_MAIN04_UNZEN_BOSS`），记录 `+0x24` 为修罗战场任务 `0x7B58`；
- 同房间还有 `0x10000DBA` ~ `0x60000DBA` 等同 `+0x24` 的空记录，实际使用的 Boss 记录是 `0xDBA`；
- 其他普通楼层（非 Boss 房，画面“打倒楼层之主”）没有 `0xDBA`，本插件不会干预。

## 说明

- 出生记录布局/实体布局是本版本的固定结构偏移；代码地址则全部由特征码解析，且要求特征码在 `.text` 中唯一。
- 如果关键特征码解析失败或匹配到多个位置，插件拒绝安装钩子并在 `BossRush.log` 中说明原因。
- 自动模式按 Boss 记录字段定位，不依赖固定 id；不同楼层的 Boss 记录 id 可以不同。需要固定某一层时仍可用 `SpawnRecordId` 覆盖。
- 随机池只包含 Boss 名录里的 114 个真实 Boss key；若某个 key 在 0xDBA 记录路径下预载超时，插件会在日志中输出该 key 并重试。
- 曾尝试做成击杀后延迟 N 秒再生成下一只，但等待期间游戏会判定任务完成，导致后续 Boss 不可攻击；该方案已撤除，恢复为测试通过的立即生成版本。
