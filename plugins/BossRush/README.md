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
; 随机池：114 个真实 Boss key
BossKeys=...
; 0/不写 = 自动查找本层 Boss 出生记录；一般不要写死
; SpawnRecordId=0xDB9
```

- 是否楼层之主房由游戏 `ShuraIkusaba` 状态里的 mode 决定：`3 = 楼层之主`，`2 = 阵将`，`1 = 开放场地`。
- `FloorMasterOnly=1` 时只有 mode==3 的房间随机；mode==2 的阵将房不碰记录，原版 Boss 正常出场。
- 每进一个楼层之主房重新抽 3 只，同房间内不重复；房间被重置（死亡/退出 Boss 门）后会重新抽。
- 旧的固定顺序模式仍保留：`RandomPerRoom=0` 时按 `BossKeys` 顺序依次出场。
- 进入 Boss 房后请等约 1 秒，让插件完成预载再开门。日志：`plugins\BossRush.log`。

## BossKey 来源

`BossRush.bosskeys.tsv` 共 114 行，每行：

```
key<TAB>英文名<TAB>中文名<TAB>日文名<TAB>来源
```

- 数据来自当前游戏 LFM 数据里的 Boss 名录表（file id `0x4902`，551 条 × 28 字节）：记录 `+0x04` 是 key，`+0x08 != 0xFFFFFFFF` 且 `+0x0C == 4.0` 的行才是 Boss；其余行是普通敌人。英文名从 chara 参数表（stride `0x39C`，key `+0x64`，name id `+0xA0`）解析。
- 名录里的 `+0x14` / `+0x18` 分类字段只表示 Boss 自身类型，实测**不能**用来区分阵将房和楼层之主房；同一个 Boss 会出现在两种房间。之前按 category 筛选的方案是错的，已移除。
- 之前 184 个 key 的池子来自“任务敌人表带 boss flag（+0x9C bit 0x04）”，会把小海坊主 `0x1B70C`、朱盆 `0x53347` 等小怪算进来，现已剔除。
- `0x358F8 = Yamahime = 山姬`。

## 实际机制

1. 插件通过 AOB 特征码定位：
   - `spawnById`：从 RIP 相对位移推导出生记录管理器全局地址；
   - `Mission::ShuraIkusaba::IsLevelBossMode`（RVA `0x26630D4`）：从函数内的 RIP 相对位移取 Shura 状态全局地址，用于判断当前房间是阵将还是楼层之主；
   - 记录激活函数（RVA `0x7388BC`）；
   - 扣血函数（RVA `0xA97408`）。
2. Shura 房间状态（游戏原版 `IsLevelBossMode` 的读法）：
   - `record manager = *(spawnById_global)` → `table = *record_manager`；`table+0x3026 != 0` 表示当前处于修罗战场任务；
   - `Shura 全局 -> +0x8 -> Shura 实例`；实例 `+0x4C` 是楼层（1..100），`+0x4D` 是 mode：`1=开放场地，2=阵将，3=楼层之主`。
3. 出生记录管理器 → 排序表 → 自动找 Boss 记录：
   - 每层 Boss 记录 id 都不同（观察值：山姬 `0xDBA`、土蜘蛛 `0xDB9`、烟烟罗 `0xDB6`、由井正雪 `0xDC0`），所以不写死 `SpawnRecordId`；
   - 自动模式按 `+0x20 == 表 id`、`+0x24`（任务 id，修罗战场为 `0x7B58`）非 0、`+0x28` key 在 `BossKeys` 池里来定位；
   - 进入房间、记录 `state==0` 时先读 Shura 实例 mode：`FloorMasterOnly=1` 且 mode!=3 → 标记阵将房，不预载、不替换，原版 Boss 正常生成。
4. 楼层之主房载入时从 `BossKeys` 池洗牌抽 N 只（默认 3），只预载这 N 只：写 key/打包 key、清零 `记录+0x118`，由游戏自身的逐记录加载器载入组-3 + 组-4 资源，最后把记录设回第一只。
5. 扣血函数 inline hook：当前记录实体（`entity+0x3A0` 组件 `+0x38`）受到致命伤害时，把记录切到本房间序列下一只并调用游戏自己的记录激活函数立即生成。
6. 最后一只不重新激活，交还原版死亡流程，正常弹出任务完成。
7. 玩家死亡/退出 Boss 门后游戏把记录 key 恢复成原始 key 时，插件检测到 `state=0` 且 key 不等于当前序列预期 key，会重新洗牌并预载新的 3 只。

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

- 出生记录布局/实体布局是本版本的固定结构偏移；代码地址由特征码解析，且要求 `.text` 中唯一。
- `IsLevelBossMode` 特征码匹配失败时插件会拒绝安装钩子并在日志里说明；游戏更新后可能需要更新特征码。
- 自动模式按记录字段定位，不依赖固定 id；需要固定某一层时仍可用 `SpawnRecordId` 覆盖。
- 曾尝试击杀后延迟 N 秒生成下一只，但等待期间游戏会判定任务完成导致后续 Boss 不可攻击；已恢复为立即生成。
