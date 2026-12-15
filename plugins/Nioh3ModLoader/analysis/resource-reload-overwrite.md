# 资源重载 / 幻化后 mod 被原资源覆盖

> 历史记录。下文的“当前”“定稿”和配置项仅对应各段实验时间。2026-12-15 起已移除原地写入、Tile Rewrite 和上传丢弃，现行实现见[材质表路由](texture-table-routing.md)。

> 交接文档。新会话从这里开始，不要重复已经失败的方向。
> 记录时间：2026-12-06
> 当前分支：`appearance-refresh-hotkey`
> 当前提交：`944210d Nioh3ModLoader: F10 match copy, signature-verified hide, incomplete-texture HUD`

## 1. 现象

玩家装备的武器打了 `Nioh3ModLoader` mod：

- 正常进游戏、F9 后 mod 几何和贴图都正确；
- 使用游戏“幻化”切到另一把武器外观，再切回这把；
- **mod 被游戏原始资源覆盖**：几何回到原模型、贴图回到原图；
- 按一次 **F9** 后立刻恢复正常。

用户要求：

- 不要每秒轮询检测；
- 不要依赖 F7/F8 先选中 draw；
- 最终目标是幻化/资源重载后自动恢复，不需要 F9。

## 2. 当前代码状态（重要）

> 2026-12-06 20:13 起：几何替换改成 **draw token 上换 VB/IB，画完立刻还原**；
> 不再改写引擎的 bind token payload（这是 19:51 版炸开的根因，见第 13 节）。
> `fromVb/fromIb + sourceVbs/sourceIbs` 已经删除。

实现（`plugins/Nioh3ModLoader/src/mod_loader.cpp` + `include/source_set.h`）：

- `ModSlot::sources`：`std::atomic<SourceSetPtr>`，不可变快照，里面是**内容校验通过**的
  `{vb, ib}` 视图对（最多 8 对，成对淘汰）；
- `ApplyModVertexBinding` / `ApplyModIndexBinding`：**只观察**。3C/3D 只把引擎自己绑定的
  `{object, tokenOffset, stride}` 记到 thread_local（`g_boundVb/g_boundIb`），供画完还原用；
- `ApplyModDraw`（draw token，`ctx` 可用时）：
  - ctx 的 `{vb0, ib}` 已经在 `sources` 里 → `BindOwnGeometry()`：直接
    `IASetVertexBuffers`/`IASetIndexBuffer` 绑我们的 view，把 ctx 的 `+0x260/+0x30` 指向
    我们的 view、`+0x3E0` 顶点偏移清 0，并改 `payload[3]/[4]`（start=0、count=mod 索引数）；
  - 不在 `sources` 里 → `RequestSourceProbe()`（1.5s 内同一对只发一次），不 bind；
- `RestoreModDrawBinding()`（`g_origDrawIndexed` 之后调用）：把引擎原来的 view 重新
  `IASet*` 回去，ctx 的 `+0x260/+0x30/+0x3E0` 也还原；
- `tokens.cpp`：draw payload 的 `[3]/[4]` 在原始 handler 返回后也恢复原值——token 流是引擎
  自己的录制数据，不能被我们留下改过的指针/计数；
- `ProcessSourceProbes()`（worker）：GPU readback 校验两个 hash，两个都对才
  `AdoptSourcePair()`；失败/不匹配进 `rejections[8]` 退避（1s→15s 封顶），单 slot 最多
  5 次 readback/秒；
- `AdoptSourcePair()` 发布新 `SourceSet`、置 `verified=true`、置 `forceVbRebuild/forceIbRebuild`，
  打印 `mod source re-adopted: ... vb=... ib=...`；第一次打印 `mod verified: ...`；
- `VerifyPending()`（F9 / 启动）保留，只在 `!verified` 时扫 `g_rows`，走 `AdoptSourcePair()`；
- 诊断：`mod diag` 追加 `adopt=/probe=/probeMiss=`；mismatch 每个 slot 前 6 次打印
  （每次 adopt 后清零），之后每 5s 一条 `mod draw still mismatched`。

旧的实验代码仍然没有回来；工作区从 `fb1a76c` 继续。

已重新编译并部署（游戏退出后复制）：

```text
build\bin\Release\Nioh3ModLoader.dll
1,425,408 字节  2026-12-06 20:13:54
E:\SteamLibrary\steamapps\common\Nioh3\plugins\Nioh3ModLoader.dll
回滚文件: build\bin\Release\Nioh3ModLoader_20261206_1928_rollback.dll   (19:28 原版)
          build\bin\Release\Nioh3ModLoader_20261206_1956_rollback.dll   (19:56 bind-redirect 版)
```

`Nioh3ModLoaderConfigTests` 增加 `source_set_tests.cpp`（成对增删/淘汰/半对不残留）。


## 3. 复现环境

```text
游戏：E:\SteamLibrary\steamapps\common\Nioh3\
mods：E:\SteamLibrary\steamapps\common\Nioh3\mods
日志：E:\SteamLibrary\steamapps\common\Nioh3\logs\Nioh3ModLoader.log
```

三个武器包：

```text
mods\weapons\九字兼定\刀柄\mod.ini
mods\weapons\九字兼定\刀身\mod.ini
mods\weapons\九字兼定\刀鞘\mod.ini
```

match：

```text
刀柄 count=9834  stride=32 start=0
刀身 count=468   stride=32 start=0
刀鞘 count=48648 stride=32 start=0
```

## 4. 关键代码路径

### 4.1 几何替换

`plugins/Nioh3ModLoader/src/mod_loader.cpp`

- `MatchesDraw()`：只比较 `count / stride / start`，不比较资源指针；
- `ApplyModVertexBinding()` / `ApplyModIndexBinding()`：bind token，命中
  `slot->sources`（内容校验过的 `{vb, ib}` 对）才换成我们自己的 view；
- `ApplyModDraw()`：draw token，`sample.vb0` / `sample.ib` 必须已经是 mod 自己的
  resource 或 view 才改 `payload[3]/[4]`；否则在两边都不是我们的 view 时发布一次
  校验请求（`RequestSourceProbe`），由 worker 回读 hash 决定是否 adopt；
- `AdoptSourcePair()`：把通过校验的 `{vb, ib}` 成对写进 `SourceSet` 并置 rebuild 标志；
- mod 自己的 VB/IB 资源在 `BuildPending()` 中用 `UploadMeshBuffer` 创建，跨重载不会自动重建
  （view 会按新 reference 重建一次）。

### 4.2 验证

- `ProcessSourceProbes()`（worker）：消费 draw 发布的候选对，GPU 回读 VB/IB 签名，
  两个 hash 都与 `mod.ini` 相同才 adopt；失败按 1s→15s 退避重试（地址可能被复用）；
- `VerifyPending()`（F9 / 启动）：只在 `!verified` 时按 row 表找第一个匹配行并 adopt，
  作为冷启动兜底；adopt 之后不再依赖 row 顺序；
- 关键点：**adopt 依据是内容 hash，不是 row 顺序**，所以 shadow/depth pass 的 row 只要内容
  正确也可以安全 adopt，不会再把 mod 应用到错误的资源上。

### 4.3 贴图替换

- `g_copiedTextures`（`mod_loader.cpp`）：记录“已经原地拷贝过”的原始资源指针；
- `ApplyTextureOverride()`：
  - 资源格式/尺寸/mips 与替换 DDS 完全一致时，`CopyReplacementIntoOriginal()` 原地拷贝；
  - 否则走 SRV 每帧覆盖；
- `g_copiedTextures` 以前从不清空，资源重载后不会重新拷贝；
- 目前只在 F9 的 `ScanMods()` 里 `g_copiedTextures.clear()`。

### 4.4 事件钩子

- `core\src\texture_upload_cache.cpp - CaptureTextureUpload()`：
  - 游戏 `CopyTextureRegion` / placed footprint 上传纹理时被调用；
  - 之前实验在这里加过“游戏覆盖了 mod 目标资源”的回调，已撤回。
- `main.cpp WorkerThread()`：每 50ms `Sleep`，调用 `PollMods(false)`、`InstallDrawBindingHooks()`；
  - 现有代码天然有 50ms 循环，但用户反对“每秒检测”式方案；
  - 事件标志 + 该循环消费是可以接受的，不要做全量资源扫描。

## 5. 日志证据

### 5.1 幻化后 mismatch

```text
2026-12-06 09:35:11  mod draw mismatch: sample vb=0x... ib=0x... own vb=0x... view=0x...
2026-12-06 09:35:28  mod applied: ... vb=0x1DC7C506670 view=0x1DF67A4F080
2026-12-06 09:35:42  mod draw mismatch: sample vb=0x1DC7BE637D0 ...
```

说明 draw 仍然存在，但绑定资源已经换成游戏新资源。

### 5.2 自动重载风暴

```text
09:50:49 mod scan found 3 package(s)
09:51:27 mod scan found 3 package(s)
09:51:32 mod scan found 3 package(s)
09:51:39 mod scan found 3 package(s)
```

每次 `scan` 都会重新 `VerifyPending`，但玩家看到仍是原模型。日志同时有 `mod applied`，说明 mod 被应用到了某条 draw，但不一定是主 pass。

### 5.3 几何其实在应用

```text
mod diag: vbSwap=... ibSwap=... drawApplied=61645 drawMissed=5
```

`drawApplied` 持续增长、`drawMissed` 不再增长，说明几何 token 替换逻辑本身能工作；问题在“换到哪条 draw / 哪个资源对”。

## 6. 已尝试且失败的方向

### 6.1 逐边 adopt `fromVb` / `fromIb`

做法：`ApplyModDraw` 发现 `!vbBound || !ibBound` 时，直接把 `sample.vb0/sample.ib` 写成新的 `fromVb/fromIb`，清 view ref。

结果：**模型炸开**。

原因：VB bind 和 IB bind 是两个 token，可能只 adopt 了一边，出现 mod IB 配原始 VB（或反过来），三角面索引错位。

### 6.2 mismatch 时自动 `ReloadMods()`

做法：draw mismatch 置 reload 标志，worker 执行完整 F9 流程。

结果：**没效果**。

原因：`VerifyPending()` 按 row 顺序取第一条匹配，常常是 shadow/depth pass；mod 应用到不可见 draw。F9 手动能恢复，是因为当时有 F7/F8 选中的主 pass row。

### 6.3 优先用选中 row 验证

做法：`VerifyPending()` 优先 `GetSelectedDraw().rowIndex`，其余再遍历。

结果：**需要先 F7/F8 选中**，用户明确拒绝：比直接 F9 更麻烦。

### 6.4 成对 hash 验证后 adopt

做法：mismatch 时对当前 draw 的 `sample.vb0 + sample.ib` 一起做几何签名，两个 hash 都匹配才成对写 `fromVb/fromIb`，下一帧替换。

状态：代码已编译部署过一次（09:57:52），但用户随后要求“撤回代码，都不行”，**没有拿到这版的单独验证结果**。这是最接近正确方向的一版，新会话可以优先重做并验证。

### 6.5 贴图覆盖回调

做过：

- `RegisterOwnedTextureResource()` / `IsOwnedTextureResource()` 区分 mod 自己创建的替换纹理；
- `CaptureTextureUpload()` 里发现游戏覆盖目标资源就清 `g_copiedTextures`；
- 先只处理 subresource 拷贝，后扩展到 placed footprint。

结果：仍被覆盖；同时自动重载导致 reload 风暴，最后整体撤回。贴图方向没有单独验证成功。

## 7. 已确认的事实

- 手动 F9 一定恢复；
- 几何 token 替换本身正常，`drawApplied` 会增长；
- 资源重载后 draw 的 `count/stride/start` 不变，VB/IB 指针变化；
- `sourceVbs/sourceIbs` 只有 8 个槽，不能依赖无限累积；
- 游戏纹理上传至少有两种路径：subresource 拷贝、placed footprint；
- `g_copiedTextures` 不清空会导致贴图不再重拷。

## 8. 建议的新方向

按优先级：

### 8.1 只验证“当前 draw 的实际资源对”，成对 adopt

状态：**2026-12-06 19:51 已实现并部署，等待幻化实测**（见第 12 节）。实现要点：

- 只在 `!vbBound && !ibBound`（两边都还不是我们的 view）时发起校验；
- 两个 hash 都匹配才成对写 `SourceSet`；
- adopt 后由 bind token 用新 reference 重建自己的 view（`forceVbRebuild/forceIbRebuild`），
  不在同一个 draw 里改一半；
- `SourceSet` 替代 `fromVb/fromIb + sourceVbs/sourceIbs`，只保存内容校验过的对，
  不会像旧 8 槽列表那样被“顺带看到的别的 mesh 的 view”填满；
- 不触发 `ReloadMods`；
- 失败用退避重试，不是每秒全量扫描。

### 8.2 识别主 pass，而不是 row 顺序

可选：

- Hook `OMSetRenderTargets`，记录当前 RTV；
- 根据 RTV 是否为 backbuffer / 主场景 RT 过滤；
- 或 hook PSO，区分 shadow/depth pass；
- 只有主 pass 的 row 才用于 `VerifyPending` / adopt。

这是“自动重载不依赖 F7/F8”的关键；否则永远可能选到 shadow pass。

### 8.3 资源创建/销毁事件

- Hook `ID3D12Device::CreateCommittedResource` / `CreatePlacedResource` / `CreateShaderResourceView`；
- 资源重建时，把引用它的 mod slot 标记为 `verified=false`，并清 `g_copiedTextures`；
- 由 draw 或 bind token 触发一次重新验证；
- 不做每秒扫描。

### 8.4 贴图

- 不要依赖“拷贝一次”，改为每个目标资源记录 generation；
- 游戏 `CaptureTextureUpload` 对该目标资源写入时 generation++；
- `ApplyTextureOverride` 比较 generation，不一致才重拷；
- 必须区分 mod 自己的替换资源（owned），否则死循环。

## 9. 调试工具

### 9.1 日志

```powershell
$log='E:\SteamLibrary\steamapps\common\Nioh3\logs\Nioh3ModLoader.log'
Select-String -Path $log -Pattern 'mod draw mismatch|mod applied|mod verified|mod scan found|texture copied' |
  Select-Object -Last 40 | ForEach-Object { "$($_.LineNumber): $($_.Line.Trim())" }
```

### 9.2 CE 查看 draw 表

`nioh3_debug_draw_rows()` 返回 `g_rows` 指针，`row_size()` 是 `0x68`，`row_count()` 是 8192。

Row 布局：

```text
+0x00 state (2=ready)
+0x08 hits
+0x10 lastSeen
+0x18 kind (1=indexed)
+0x20 count
+0x24 start
+0x2C stride
+0x38 ib pointer
+0x40 vb[0]
```

CE Lua 按 `state==2 && kind==1` 过滤，按 `seen` 排序即可。

### 9.3 构建/部署

```powershell
cd 'D:\project\c++\Nioh3-Plugins-V3'
cmake --build build --config Release --target Nioh3ModLoader Nioh3ModLoaderConfigTests
build\bin\Release\Nioh3ModLoaderConfigTests.exe
```

游戏退出后复制：

```powershell
Copy-Item build\bin\Release\Nioh3ModLoader.dll `
  'E:\SteamLibrary\steamapps\common\Nioh3\plugins\Nioh3ModLoader.dll' -Force
```

## 10. 约束

- 不修改 `LooseFileLoader`、`AppearanceRefreshHotkey`；
- 不依赖 F7/F8 选中；
- 尽量不依赖 F9；
- 不要每秒全量扫描；
- 资源重载是事件，应该由 token / upload hook / resource hook 触发；
- 修改后必须验证：正常进游戏 → 幻化切走 → 切回 → 几何和贴图都恢复，且不炸开、不闪。

## 11. 下一步建议

先重做 8.1（成对 hash adopt），只处理几何，不动贴图；用日志确认：

```text
mod source re-adopted: ... vb=... ib=...
```

并且幻化切回后不再需要 F9、不再炸开。

几何稳定后再做 8.4 贴图 generation，最后再考虑 8.2 主 pass 过滤。

## 12. 本轮改动与验证（2026-12-06 19:51）

### 12.1 改了什么

见第 2 节与 8.1。核心是 `SourceSet`（`include/source_set.h`）：

- 只有两个 hash 都对上的 `{vb, ib}` 才会进去；
- 成对添加/成对淘汰，bind 侧永远成对 redirect；
- 新 adopt 会置 `forceVbRebuild/forceIbRebuild`，`EnsureMeshView` 多一个
  `forceRebuild` 参数，用**新 reference** 重建一次自己的 view（旧代码 forever pin 第一个）。

`ApplyModDraw` 不再要求 `verified`，所以冷启动也可以由首个 mismatch 触发校验，不再依赖
先按 F7/F8 选中或 F9。

### 12.2 日志判定（新）

幻化切走再切回后，正常应看到（顺序）：

```text
mod draw mismatch: <包> | vb=0xNEW ib=0xNEW own vb=0x... ib=0x... known=0
mod source re-adopted: <包> | vb=0xNEW ib=0xNEW
mod diag: ... drawMissed=<不再增长> adopt=<+1> probe=... probeMiss=...
```

然后 `drawApplied` 继续增长、mismatch 日志停止。

异常时看：

- `mod source probe rejected: ... vbHash=... (want ...)` —— 候选对内容不对
  （常见于同一帧里 ctx 里残留的别的 mesh 的 bind，属于正常噪声）；
- `mod source probe failed: ...: <原因>` —— 回读本身失败；
- `mod source known but draw not redirected` —— hash 已经通过、pair 也在 `SourceSet` 里，
  但 draw 仍看到引擎原始 view，说明 **3C/3D bind token 没有对该对象跑过**。
  这种情况光靠 bind token 修不了，下一步需要 hook 资源重建（8.3）或在 draw token 直接
  改写 replay context（`ctx+0x260` / `ctx+0x30`，必须成对改）。

### 12.3 测试步骤

1. 进游戏读到“mod 正常显示”的场景（武器包：九字兼定 刀柄/刀身/刀鞘）；
2. 幻化切到另一把武器，再切回这把；
3. 不按 F9，观察 1-2 帧内几何是否自动恢复、是否炸开/闪烁；
4. 日志（`logs\Nioh3ModLoader.log`）里应有 12.2 的三行。

贴图这一轮**没有改**：`g_copiedTextures` 仍然只在 F9 清空，所以幻化后贴图可能还是原图，
等几何验证通过再做 8.4。

### 12.4 回滚

```text
build\bin\Release\Nioh3ModLoader_20261206_1928_rollback.dll
→ E:\SteamLibrary\steamapps\common\Nioh3\plugins\Nioh3ModLoader.dll
```

## 13. 19:56 版为什么炸开（2026-12-06 20:10 现场定位）

19:51 版第一次幻化（切走再切回）**成功**，日志：

```text
mod draw mismatch: 刀鞘 | vb=0x1D0F7F94A70 ib=0x1D0F7F94580
mod draw mismatch: 刀柄 | vb=0x1D1A57FF2B0 ib=0x1D1A57FFF70
mod draw mismatch: 刀身 | vb=0x1D1A58001B0 ib=0x1D1A57FECB0
mod source re-adopted: 刀柄 | vb=0x1D1A57FF2B0 ib=0x1D1A57FFF70
mod source re-adopted: 刀身 | vb=0x1D1A58001B0 ib=0x1D1A57FECB0
mod diag: ... adopt=8 probe=9 probeMiss=3
```

（刀鞘那条一直 `geometry range is outside its view`：它那一对是别的 mesh 残留的 bind，
hash 不对，拒绝是正常的。）

**第二次幻化（20:02:13）后整把武器炸开**：`drawApplied` 停在 18951 不再增长，
`drawMissed` 一直涨，`ibSwap` 开始比 `vbSwap` 涨得快。

CE 连上现场（`g_rows` = `nioh3_debug_draw_rows()`，row size 0x68 = 104）后，当前帧真正在画
的只有三行，而且 ctx 里的 view 全是**别的部件自己的 view**：

| draw | count | ctx vb | ctx ib |
|---|---|---|---|
| 刀鞘 | 48648 | `1D0F7F94260` = 刀柄自己的 view | `1D0F7F94580` |
| 刀柄 | 9834 | `1D0F7803210` = 刀鞘自己的 view | `1D0F7F94C90` |
| 刀身 | 468 | `1D1A57FEFB0`（引擎 view） | `1D0F7803430` = 刀鞘自己的 IB view |

（三行 offset 都是 0、slots=1，排除了 token offset 的可能。）

**根因**：旧实现直接改写 3C/3D token 的 payload，把里面的 view 指针换成我们自己的 view。
引擎的 bind handler 有一条“payload 等于 ctx 就跳过 IASet*”的快路径，而 payload 属于引擎
**录制**的 token 流；一旦里面留下我们的 view，下一次经过同一条 token 时引擎会认为“已经绑
过了”而跳过真正的 bind，后面的 draw 就用了上一个部件的缓冲。三个部件轮流串 → 炸开。

## 14. 现在的做法（20:13 版）

- 3C/3D 只观察，把引擎自己绑定的 `{object, tokenOffset, stride}` 记到 thread_local；
- draw token 上：ctx 的 `{vb0, ib}` 在 `SourceSet` 里（内容校验过）→ 直接
  `IASetVertexBuffers`/`IASetIndexBuffer` 绑我们的 view，同时把 ctx 的 `+0x260/+0x30`
  指到我们的 view、`+0x3E0` 顶点偏移清 0，并把 draw 的 `start/count` 改成 mod 的；
- 原始 draw handler 返回后：`IASet*` 把引擎原来的 view 绑回去，ctx 的 `+0x260/+0x30/+0x3E0`
  还原，draw payload 的 `[3]/[4]` 恢复原值；
- 结果是引擎从头到尾看到的状态都是它自己的，只有我们那一次 draw 用 mod 几何。

预期日志（这次）：幻化切回后

```text
mod draw mismatch: <包> | vb=0xNEW src=0 ib=0xNEW src=0
mod source re-adopted: <包> | vb=0xNEW ib=0xNEW
```

之后该包每个匹配 draw 都走 `BindOwnGeometry`，`drawApplied` 继续涨、`drawMissed` 不涨，
不需要 F9，也不应该再串部件。

贴图仍未处理（`g_copiedTextures` 只在 F9 清空），按第 11 节等几何稳定后再做 8.4。

## 15. 20:24 实测：不再炸开，但刀鞘没恢复

20:13 版实测（`log` 用 GBK 读才能看清包名，游戏写的是 ANSI）：

- 20:24:00 幻化切回：三个包全部 `mod source re-adopted`，`drawApplied` 稳定增长，
  不再出现“串部件”的炸开 → 第 14 节的改法成立；
- 但 20:24:17 之后刀鞘每帧都有一条 draw 持续 mismatch：

```text
mod draw still mismatched: ...\刀鞘\mod.ini | vb=0x1F13D6246E0 ib=0x1F13D4554E0
```

`vb` 是 `src=1`（已在刀鞘的 `SourceSet` 里），`ib` 是新的 `src=0`。旧条件只在
“两边都不是已知来源”时才发 probe，所以这一对永远不会被校验、刀鞘永远用回原模型
（用户确认“刀鞘不是 mod”）。

20:26 版：**半边已知也发 probe**——只要这一对不在 `SourceSet` 里、且两边都不是我们自己的
view，就把 `{vb, ib}` 交给 worker 做内容校验。已知的那一半是校验过的引擎 view，所以
hash 仍能说明问题：两个都对 → adopt，不对 → 拒绝（日志 `mod source probe rejected`）。

```text
build\bin\Release\Nioh3ModLoader.dll
1,425,408 字节  2026-12-06 20:26:06
回滚: build\bin\Release\Nioh3ModLoader_20261206_2013_rollback.dll
```

## 16. 贴图（8.4）：引擎自己会覆盖原地拷贝

20:26 版实测：几何三个部件全部自动恢复、不炸开；但刀鞘之外的**贴图仍然是原图**。
日志里幻化后确实还有 `texture copied into original resource`，说明原地拷贝执行了，所以问题
不是“没拷贝”，而是**拷贝之后引擎又把原图写回了同一个资源**：游戏是按 64KB tile 流式上传
的，幻化重载时我们的拷贝发生在流式上传完成之前，剩下的 tile 随后把 mod 像素覆盖掉。

20:43 版实现（`mod_loader.cpp` + `core/texture_upload_cache.*`）：

- `texture_upload_cache` 增加 `SetTextureUploadObserver(destination, source)`，在引擎的
  `CopyTextureRegion` / `CopyResource` 钩子里回调（`CaptureTextureUpload` /
  `CaptureTextureResourceCopy`）；
- `CopiedTexture { copied, uploads, copiedUploads, nextCopy, 形状 }`：
  - 观察者对**已经原地拷贝过**的资源 `uploads++`，并且忽略 source 是 mod 自己替换纹理的
    拷贝（否则每次拷贝都把自己标成过期）；
  - `ApplyTextureOverride` 的原地拷贝分支改成：`uploads == copiedUploads` 才算最新，否则重拷；
  - 重拷后 `copiedUploads` 记的是**拷贝前**的 uploads，拷贝期间来的上传会在下一帧触发重拷；
  - 每个资源 400ms 内最多重拷一次（流式上传期间避免每帧一次 GPU 拷贝 + fence 等待）；
  - 记录资源的宽/高/格式/mips/array，地址被复用时按新资源处理；
- 原来“原始贴图和导出属性不一致就放弃覆盖”改成：打一条
  `original differs from export ... - using SRV override`，然后走 SRV 覆盖分支（SRV 覆盖
  不依赖原始尺寸，重载后 mips 变化也能覆盖）。

预期日志（幻化后）：

```text
texture copied into original resource ps=t0 resource=0x... (uploads=0)
texture copied into original resource ps=t0 resource=0x... (uploads=7)     ← 被流式上传覆盖后重拷
```

如果出现 `original differs from export ... using SRV override`，说明重载后该槽位的原始贴图
属性变了，这时走的是每帧 SRV 改写（不需要重拷）。

### 20:59 版：tiled 原始资源 + 槽位统计

20:43 版实测（20:51~20:56）：刀鞘几何自动恢复 ✓，贴图仍然不是 mod。日志显示 t0/t1 的原地
拷贝反复发生（`uploads=0→1→5→…→21`），说明**引擎的写入计数在工作**，但最后几次拷贝
（`uploads=0`）之后贴图仍是原图，怀疑：

- 重载后这些贴图变成了 64KB swizzled（streamed）布局，`CopyTextureRegion` 拷进这种资源
  没有效果，引擎的 tile 上传（`CopyTiles`）也不在观察者覆盖范围内；
- 或者可见的槽位（t4/t16）根本没走到覆盖路径。

20:59 版：

- 原地拷贝增加布局条件：只有 `originalDesc.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN` 才拷，
  否则打一条 `tiled original (layout=%u) - using SRV override` 并走每帧 SRV 改写；
- 拷贝日志追加 `layout=%u`；
- `descriptor_probe` 每 10 秒输出
  `texture override stats (applied/skipped): t0=…/… t1=…/… draws=…`，用来区分
  “覆盖没跑到 / 被 skip / 覆盖了但被覆盖回来”。

### 21:11 版：闪烁

20:59 版实测：贴图终于恢复 ✓，但**整个 mod 闪烁**。现场日志（21:03~21:07）确认：

- 21:04:08 `tiled original (layout=2) - using SRV override` —— t0/t1 确实是 64KB swizzled
  资源，所以贴图恢复来自 SRV 覆盖（不是原地拷贝）；
- t4/t16 是 `layout=0`（线性），照旧原地拷贝，各 1 次，没有重拷；
- `drawMissed` 冻结在 89，`drawApplied` 稳定增长 → 几何每条匹配 draw 都换了，不是几何掉帧。

两个可疑点，21:11 版同时处理 + 加计数：

1. **hide 的 vb/ib 失效**：`SkipModDraws()` 原来在 `hide.verified` 时要求
   `sample.vb0/ib == verifiedVb/Ib`，否则直接 `continue`；幻化重载后 view 指针变了，于是
   **原版刀鞘那 816:116:0 的重复 draw 不再被隐藏**，和 mod 刀鞘 z-fighting → 闪烁。
   现在记录对不上时会重新回读校验，并打印
   `mod hide re-verified after a resource change: ...`；
2. **SRV 改写和引擎 descriptor 的竞争**：每帧改写同一个 descriptor 时，如果引擎在同一帧
   之后又重写它，GPU 执行时看到的就是原图，表现为闪烁。

`mod diag` 追加 `hide= hideVerify= texRewrite=`：

- `hide` 每条隐藏 draw +1，`hideVerify` 表示 hide 重新校验的次数（幻化后应该出现）；
- `texRewrite` 只在真正 `CreateShaderResourceView` 写到 descriptor 时 +1。如果它每帧持续
  增长，说明引擎每帧都在重置那个 descriptor（SRV 覆盖会被抢回去，需要改成绑定自己的
  descriptor heap）；如果它只在幻化后增长几次就停住，说明 descriptor 是持久的，
  闪烁来自 hide 而不是贴图。

### 21:21 版：在引擎创建 SRV 时替换资源

21:11 版实测（21:13~21:18）：

- `hide=11080` 持续增长、`hideVerify=4` → hide 的重新校验生效了（刀鞘那条 816:116:0 恢复隐藏）；
- `texRewrite` 每 5 秒涨约 1725（~345/s）**一直不停** → 每次 draw 都发现 descriptor 又
  指回原图，于是每帧重写；而渲染是并行录制的，这种“边录边改 descriptor”会和引擎自己的
  描述符写入竞争，GPU 执行时可能读到原图 → 三个部件都闪（用户确认“感觉是贴图闪”）。

21:21 版：**改在引擎 `CreateShaderResourceView` 钩子里直接替换资源**：

- 新增 `SetSrvSubstitutionCallback()`（`texture_content`），在调用原始
  `CreateShaderResourceView` 之前询问回调；回调把 `resource` 换成 mod 纹理、把
  `desc` 换成 `BuildReplacementViewDesc()` 生成的视图；
- mod 侧 `g_textureTargets`（原资源 → 替换 arm）在第一次识别到原资源时登记，之后引擎
  自己建的每个 SRV 都直接指向 mod 纹理，每帧的抢写随之停止（`texRewrite` 应该只在
  幻化后的头几帧增长）；
- `BuildReplacementViewDesc()` 从 `ApplyTextureOverride()` 里抽出来，两处共用。

如果这一版仍然闪，说明引擎是从更早创建好的模板 `CopyDescriptorsSimple` 拷贝描述符，
那就需要下一步：把 SRV 写进自己的 shader-visible heap，并在 draw 前后用
`SetGraphicsRootDescriptorTable` 临时改绑（3DMigoto 的做法）。

### 21:32 版：修模板描述符

21:21 版实测：仍然闪，`texRewrite` 依旧 ~330/s 增长 → SRV 替换回调**没有生效**，也就是
引擎不是在画的时候新建 SRV，而是**从一张早就建好的模板 heap 拷贝描述符**（每帧拷进当前
帧的 heap，把我们的覆盖冲掉）。

21:32 版：

- `texture_content` 的 `CopyDescriptorsSimple` 钩子后面加 `SetDescriptorCopyObserver()`
  回调（带 destination/source/count/increment）；
- mod 侧记录所有被覆盖过的描述符（`g_overriddenDescriptors`，≤512 条），在拷贝发生时找出
  落在目标范围内的条目，**同时重写拷贝目标和它的模板源**，这样下一帧的拷贝本来就带 mod
  纹理，`texRewrite` 应该随之停下来；
- `mod diag` 追加 `texUnknown= descCopy= descFix=`：
  - `descCopy` 表示引擎真的在用 CopyDescriptorsSimple（如果一直是 0，说明它用的是
    `CopyDescriptors` 或别的方式，需要换钩子）；
  - `descFix` 是实际改写的条目数；
  - `texUnknown` 表示我们在 draw 时查不到该描述符原本指向哪个资源（缓存缺失）。

### 21:44 版：拷贝观察者把渲染线程拖死 → TDR 闪退

21:32 版实测：游戏启动一会就闪退。日志最后一行：

```text
mod diag: ... texRewrite=656 texUnknown=0 descCopy=2335467 descFix=577
```

`descCopy` 在**还没有任何 draw 之前**就已经 1,534,580，到崩溃前 2,335,467 —— 引擎在加载/流式
阶段会逐条调用 `CopyDescriptorsSimple`（4096 张纹理的 set 重建就贡献了 74 万次）。当时的
观察者每次都要 `lock(g_textureMutex)` + 遍历 `g_overriddenDescriptors`，等于几千万次加锁，
渲染线程被拖住数秒 → GPU TDR → 闪退。

21:44 版把观察者做成“空闲时免费”：

- `g_overriddenCount/g_overriddenLow/g_overriddenHigh` 三个原子量：没有任何覆盖时
  （加载阶段）两次原子读就返回；
- 拷贝区间与 `[low, high]` 不相交也直接返回；
- 只有真正可能有命中时才加锁、遍历（最多 16 条命中/次）；
- `source == 0` 时不写模板地址；`descCopy` 计数改为在快路径前累加。

如果这一版仍然崩，就先把 `plugins/Nioh3ModLoader.ini` 的 `ApplyTextures=0` 设上，确认是
贴图路径引起的，再决定是换 `CopyDescriptors` 钩子还是自建 descriptor heap。

### 21:52 版：默认关掉拷贝观察者，回到稳定基线

21:44 版仍然闪退（日志：`descCopy=2298836 descFix=444`，崩溃前还在打印
`texture override ps=t18 ... using SRV override`）。21:21 版（没有拷贝观察者）是不崩的，
所以**写引擎自己描述符内存**这条路先关掉：

- 新增配置 `TextureDescriptorFix`（默认 **0**，即不注册 `SetDescriptorCopyObserver`）；
- 观察者代码保留，只在 ini 里 `TextureDescriptorFix=1` 时才启用，方便以后单独验证；
- 新增 `descriptor reuse: 0x… now 0x…, Nms after 0x…` 诊断：同一个描述符在 32ms 内被指向
  两个不同的替换纹理时打印。如果频繁出现，说明引擎把同一个描述符槽位复用于不同材质，
  “每帧改写描述符”这条路天生不可能正确（GPU 执行时只看到最后一次写入），必须改成
  自建 descriptor heap + draw 前后临时改绑 root descriptor table。

当前状态：几何端完整（幻化后三个部件自动恢复、无 F9、无爆炸、无 z-fighting），贴图端
能恢复但会闪；稳定的取舍是 `ApplyTextures=0`（只保留几何）。

### 22:05 版：只改“拷贝目标”，不碰模板

微软文档确认（`ID3D12GraphicsCommandList::SetDescriptorHeaps`）：

> Only one descriptor heap of each type can be set at one time, which means a maximum of
> 2 heaps (one sampler, one CBV/SRV/UAV) can be set at one time.

所以“自建 shader-visible heap + draw 前后临时改绑 root table”这条路**不合法**（会把引擎自己
绑的 table 全部作废），已回滚。真正可行的只有：**在引擎自己的堆里改**，且要改在引擎写入
之后、且不能再和引擎并发写同一块内存。

22:05 版：

- 拷贝观察者只写**拷贝目标**（引擎刚写完的那一格，同一线程紧接着写，不存在并发写竞争），
  不再写模板源（上次崩就崩在写模板源）；
- `TextureDescriptorFix` 默认改为 **1**（要停用就 ini 里设 0）；
- 观察者保留“空闲时免费”的原子快路径。

预期：`descFix` 与 `texRewrite` 同量级增长，闪烁明显减轻或消失；若仍崩，把
`TextureDescriptorFix=0` 设上即可回到 21:52 的稳定行为。

实测：**只写拷贝目标同样闪退**。所以“在本进程里往引擎自己的描述符堆写”这条整体不安全，
原因大概率是：我们记录的是某个 SRV 表槽位地址，而引擎会把同一地址在不同材质/不同帧里
当作 CBV/UAV/SRV 复用；我们把 SRV 写进去后，引擎按别的类型绑定时就是非法描述符 → 设备
移除 → 闪退。模板源版（21:32/21:44）和只写目标版（22:05）都崩，与这个解释一致。

### 结论：描述符覆盖路线关闭，默认实现

- `TextureDescriptorFix` 默认 **0**，观察者代码保留但默认不注册；
- 默认行为 = 21:52 稳定版：贴图在幻化后能恢复（SRV 覆盖），但会和引擎的描述符写入竞争，
  表现为闪烁；几何完全正常。

如果以后要把贴图也做成“不闪”，方向是**不碰描述符**：

1. 引擎把 64KB swizzled 贴图用 `CopyTiles` 上传进原资源；插件已有 tiled→linear 的读回
   代码，写回就是它的逆变换；
2. 在 `CopyTiles` 之前改上传源缓冲，或在自己的一份 tile 数据上直接 `CopyTiles` 进原资源；
3. 需要在 `CopyTiles`/`UpdateTileMappings` 上加钩子来跟踪引擎的重复上传（现在的
   `TextureUploadObserver` 只覆盖 `CopyTextureRegion`/`CopyResource`，看不到 tile 上传）。

这条路写的是**资源**不是描述符，不会有设备移除风险。

### 22:30 起的贴图方案（按 goal 继续）

关键修正：之前“`CopyTextureRegion` 写不进 64KB swizzled 贴图”只是**推断**——而引擎自己就是用
`CopyTextureRegion` 填 layout=2 贴图的（上传缓存日志里能看到 `texture upload cache dst=... layout=2`）。
所以先做实测：

- `TextureTileWrite=0`（默认）：tiled 贴图也走**原地拷贝**（`CopyTextureRegion`），完全安全；
- `TextureTileWrite=1`：改用 `CopyTiles(LINEAR_BUFFER_TO_SWIZZLED_TILED_RESOURCE)` 写入，
  上传缓冲按 **tile 顺序**打包（一个 tile = 64 行 × `1024/blockBytes` 个块，连续排列；
  线性图只有在一贴图宽时才和这个布局一致，所以必须重排）。

新增的两个“不再靠眼睛判断”的机制：

1. `VerifyTiledCopy()`：第一次往某个 tiled 资源写完，把**替换纹理**和**目标资源**都读回
   （走向量导出用的读回路径），逐字节比较，打印
   `texture copy verify ps=tN resource=0x... differing=…/… first=… landed=0/1`
   —— 直接回答“写进去了没有”；
2. `ObserveTiledUpload()`（挂在 `CopyTiles` 钩子上）：引擎的 tile 上传也算“引擎写了一次”，
   会推进 `CopiedTexture::uploads`，让原地拷贝的重拷逻辑对流式上传同样生效
   （之前只覆盖 `CopyTextureRegion`，`CopyTiles` 的覆盖会让 mod 像素悄悄消失）。

日志（22:31 会话，22:30 版实测）已经确认拷贝在发生：

```text
texture copied into original resource ps=t0 resource=0x... (uploads=16 layout=2)
texture copied into original resource ps=t1 resource=0x... (uploads=21 layout=2)
```

### 22:54 版：改用“缓冲→纹理”写入（引擎自己的写法）

两条实测结论拼在一起，答案就出来了：

1. `texture copy verify ... landed=0`：**纹理→纹理** 拷贝写进 64KB swizzled 资源是空操作；
2. 上传缓存里那些 `texture upload cache dst=... layout=2` 是引擎用 **placed footprint（缓冲→纹理）**
   写的，而且能写进去（导出用的就是这些数据）。

所以 64KB swizzled 贴图改成用**缓冲→纹理**的方式写入（`WriteMip0FromBuffer`）：把替换贴图的
mip0 读回 CPU、按目标的行距放进 upload 缓冲、用 `CopyTextureRegion(PLACED_FOOTPRINT)` 写进
原资源。线性资源仍然用纹理→纹理拷贝；两条路都有 `verify` 实测 + SRV 覆盖兜底。

写资源不碰描述符，所以没有设备移除风险。

> 事故记录：22:45 左右一次脚本操作失误把 `mod_loader.cpp` 覆盖成了 122 行。已按“编译产物里的
> 符号表 + 字符串表 + git 里的上一版”重建，编译通过、单元测试通过，并把当前插件状态提交到了
> git（`e7d9777`），以后不会再有未提交的改动被覆盖。

### 22:54 版（重建后首测，22:55 会话）

重建版的行为和之前一致：三个包都 `mod source re-adopted`、`mod hide re-verified`、
`drawApplied` 正常增长 → 几何路径确认可用。

贴图这边出现新数据：

```text
texture written into original resource ps=t0 resource=0x...
texture write verify ps=t0 resource=0x... differing=1014759/1048576 first=0 landed=0
texture write does not land for resource=0x... - leaving it to the SRV override
tileDirty=86→92（引擎往这些资源上 CopyTiles 上传）
```

两点值得注意：

1. **verify 的数字在不同贴上完全一样**（`1014759/1048576`），说明“读回目标 swizzled 资源”
   这一步本身不可信（`CopyTextureRegion` 读 `64KB_UNDEFINED_SWIZZLE` 资源是未定义操作），
   所以 `landed=0` 不能直接当成“写失败”；
2. `tileDirty` 在涨：引擎会往这些贴图上用 `CopyTiles` 持续上传 —— 即使我们写进去了，
   也会被流式上传覆盖，需要靠脏标记重写，这时"写"和"引擎上传"会来回拉锯（可能表现为闪烁）。

结论：下一步不能再用读回数值做判据，要按“引擎是否持续上传”来决定策略。

---

## 23:20 版：贴图路线定稿（写资源，不碰描述符）

### 最终机制

1. **判断哪些贴图需要写**：重载后这些资源都是 `64KB_UNDEFINED_SWIZZLE`（layout=2）。
   实测：**纹理→纹理拷贝对它们无效**（`copy verify ... landed=0` 且画面不变）；
   而引擎自己的流式上传用的正是 **placed-footprint（缓冲→纹理）** 拷贝，且能写进去。
2. **写入**：把替换贴图的整条 **mip 链**读回 CPU，按目标每级的行距放进一块 upload 缓冲，
   一个 command list 里对每一级做 `CopyTextureRegion(PLACED_FOOTPRINT)`，**一次提交一次等待**
   （这段跑在重放线程上，逐级等待会掉帧）。
3. **不判读回**：读 `64KB swizzled` 资源是未定义操作，`landed=0` 是假阴性。早期版本据此回退到
   每帧 SRV 改写，那才是闪烁的根因（`texRewrite` ≈ 280/s）。现在写入成功就信任它。
4. **流式覆盖**：引擎会继续往这些资源 `CopyTiles` 上传（`tileDirty`）。`CopyTiles` 钩子把资源
   标脏，下一次该材质的 draw 立刻补写（节流 16ms，最多露一帧）。
5. **描述符只在无法写入时用**：形状/格式族不同、或非 2D 的资源，才退回 SRV 覆盖，日志写明原因：
   `SRV override ps=tN (reason) ...`。`TextureDescriptorFix` 保持默认关闭（写引擎描述符堆会闪退）。
6. **pass hash 兜底**：贴图记录的是导出时那个 pass 的 ps_hash，和包本身可能不一致（刀鞘就是），
   而描述符钩子原先要求相等才应用，导致整槽被跳过。现在这条 draw 已经过 VB/IB 内容哈希校验，
   hash 对不上时**不再跳过**，直接在这条 draw 上应用。

### 实测（连续多次幻化）

```text
mod source re-adopted ×N            adopt 从 11 涨到 24，几何每次都恢复
mod hide re-verified                 hide 同步恢复
texRewrite=0  texPathView=0         没有任何每帧描述符改写（闪烁的结构性原因消失）
texPathWrite 持续增长                贴图覆盖全部走资源写入
tileWrite/tileDirty 增长            流式上传后补写在跑
无闪退                              连续 20+ 次幻化无崩溃
```

### 经验条目

- 描述符写入 = 闪退；资源写入 = 安全。
- **不要**用读回结果判断 swizzled 资源的写入是否生效。
- 只写 mip0 会造成"近处 mod、远处原版"（远处用引擎自己的降维层级），必须写整条链。
- 贴图级别的 `ps_hash` 只应作为"优先匹配"，不能作为"否则丢弃"。

---

## 定稿（00:45 会话实测通过）

### 主线：检测重载 → 自动执行 F9 的路径

实测发现：幻化/读档后按 F9 就能让贴图和几何一起恢复。于是把这个过程自动化：

1. 幻化后引擎换掉 draw 用的 view 对象 → 现有 `SourceSet` 校验把新的一对 VB/IB 采纳为"重新采纳"；
2. `AdoptSourcePair` 发现是重新采纳（不是首次验证）→ 置 `g_rescanRequested`；
3. 工作线程执行与 F9 完全相同的 `ScanMods()`（重解析 mods、清过期缓存、复用已上传贴图），
   节流 2 秒，避免流式加载期间反复重扫；
4. 重扫后新槽位在活行上重新验证、贴图在新资源上重新就位。

一次幻化（去 + 回）会在日志里留下两条完整的重载链：

```text
mod hide re-verified / mod source re-adopted
resource reload detected - rescanning the mods (same as pressing the reload hotkey)
mod scan found 3 package(s)
mod verified: 刀柄 / 刀身 / 刀鞘
```

### 贴图：写资源、不碰描述符

- 64KB swizzled 资源：纹理→纹理拷贝无效（实测 `landed=0`），改用**整条 mip 链的
  placed-footprint（缓冲→纹理）写入**，一次提交一次等待；
- 引擎流式上传会覆盖像素：`CopyTiles`/上传钩子标脏，下一次该材质的 draw 补写（16ms 节流）；
- 读回 swizzled 资源是未定义操作，**不用读回做判据**（早期据此误判 → 回退 SRV → 就是闪烁根因）；
- 数组长度/格式族与导出不一致的槽位（如刀鞘 t17：导出 BC6H array9，运行时 BC7 array12）
  **保留引擎贴图**，不越界采样也不抢描述符；
- 贴图的 `ps_hash` 只作优先匹配，与包不一致时在这条已校验的 draw 上照常应用（刀鞘 t0 就是这种）。

### 最终实测（00:45:25 启动，一次幻化，全程未按 F9）

```text
resource reload detected ×2        幻化的去/回各一次，全部自动接管
mod scan found 3 package(s) ×3     启动 + 两次重扫
adopt=11  hideVerify=2             几何与 hide 每次重载后恢复
texPathWrite=31326 持续增长         贴图全部走资源写入
texPathView=0  texRewrite=0        零描述符改写 → 无闪烁来源
tileWrite=91  tileDirty=912        流式覆盖有补写
无 texture upload failed / 无闪退    画面确认"挺正常"
```

### 经验条目（更新）

- 描述符写入 = 闪退；资源写入 = 安全。
- 不要用读回结果判断 swizzled 资源的写入是否生效。
- 只写 mip0 会"近处 mod、远处原版"，必须写整条链。
- 贴图级 `ps_hash` 只能作为"优先匹配"，不能作为"否则丢弃"。
- 数组/格式与导出不一致时不要覆盖，保留引擎贴图最稳。
- 资源重载后最省事的恢复方式就是**重跑一次 mods 扫描**（F9 的路径），比逐资源补救可靠。

---

## 材质级替换：内存定位（进行中）

目标：改成"改材质里的贴图资源指针"，让引擎每帧自己建 SRV，绕开描述符竞争与格式不匹配。

已确认的事实：

1. 用日志里的引擎贴图资源指针（如 `0x2D902D2A6C0`）在游戏内存里扫描，命中的是一组
   **60 字节记录** 的数组，记录布局（以资源指针为 +0）：
   ```text
   +0x00 ID3D12Resource* 贴图资源
   +0x08 0
   +0x0C u32 (0/1)
   +0x10 u32 (1/2/3… 疑似 mip 或子资源序号)
   +0x14 指针（每条唯一）
   +0x1C 指针（每条唯一）
   +0x24 0
   +0x2C u32 形如 0x00020055 / 0x00020056 / 0x00020054
   +0x30 u32 递增 id
   ```
2. 同一区域内可以找到该武器 **多张** 贴图的原资源指针（t0..t18 里的大部分），说明这里就是
   "材质 → 贴图资源"的表（一个池里混着多个材质）。
3. **写一次后 30 秒内没有被引擎改写**（硬件写断点 0 次命中，回读仍是写入值）→ 这是**持久数据**，
   不是每帧重建的临时缓冲。
4. 该数组不被其它结构用绝对指针引用（扫描数组基址无命中），所以插件侧不能用"找 owner"的办法，
   要按 **资源指针 + 记录形状校验** 去定位。

下一步（等实机确认）：把一条记录的资源指针换成另一张武器贴图，若画面随之变化，即证明引擎用这条
记录建 SRV，就可以在插件里实现"材质贴图指针替换"。

### 读访问测试：记录不是每帧读的

对记录的资源字段（`0x2D4E701BC10`）下**读**硬件断点，4 秒内 0 次命中；写断点此前也是 0 次。
结论：这些 60 字节记录是**持久的构建期数据**——材质/SRV 构建时才消费，改它不会影响已经建好的帧。

所以"直接改这些记录"只可能在下一次材质重建（幻化/重载）时生效；而那之后会产生**新的**记录，
需要每次重载后重新扫描、重新打补丁。

### 下一步：从 SRV 创建钩子反推材质构建函数

插件已 hook `ID3D12Device::CreateShaderResourceView`。新增诊断开关 `SrvStackLog`：每次创建 SRV 时
打印 `res / fmt / dim / dst / 调用栈（5 帧原始地址）`。拿到构建函数的地址后：

1. 反汇编该函数，看它从哪个结构读出贴图资源指针；
2. 确认那个结构就是材质（持久、每次重建）；
3. 在插件里对"材质里的贴图指针"做替换 → 引擎自己建 SRV，彻底绕开描述符竞争与格式不匹配。

## 材质级替换：引擎自己的 view 对象（第 2 轮进展）

关键发现：插件早就 inline hook 了引擎的 `GfxCreateShaderResourceView`（rva `0x2F03FA8`，日志
`engine SRV view hook installed`），**这个钩子是真的生效的**；而设备 vtable 上的
`CreateShaderResourceView` 引擎并不走，所以之前基于 vtable 的 SRV 诊断一条都没有输出。

引擎 view 对象布局（已验证）：

```text
view + 0x08  → ID3D12Resource*（材质贴图槽位的资源指针）
view + 0x50  → D3D12_SHADER_RESOURCE_VIEW_DESC
```

于是实现"材质级替换"：钩子里记录所有 `(view, resource)` 对；绘制时学到"引擎资源 → mod 替换资源"
后，把这些 view 的 `+0x08` 改写成替换资源（带可写页校验、逐条日志、最多 32 个/次）。之后引擎从
这些 view 建 SRV 用的就是 mod 的贴图，不写任何描述符。

待验证/待解决：

1. `MaterialViewPatch` 是否真的让引擎下一次重建 SRV 时用上 mod 资源（需要实机看日志与画面）；
2. **稳定标识缺失**：重载后同一张贴图的资源指针会变，现在只能靠"绘制时学到"，跨外观仍会漏。
   `assetHint`（`d3d12_texture.cpp`）本应是"贴图所属资源包的稳定哈希"，但当前实现只写了 0，
   没有真实来源；要让材质级替换覆盖"换成另一个外观"的情况，需要先找到引擎侧的稳定 id
   （候选位置：view 对象里除 +0x08/+0x50 之外的字段）。

## 贴图稳定性定位（11:20 实机数据）

修好 ini 的 BOM 后诊断生效，得到三条硬事实：

1. **引擎根本不用 `CopyTiles`**（整份日志 0 条），64KB swizzled 贴图全部由
   `CopyTextureRegion`（buffer→texture placed footprint）填充。`HookCopyTiles` 是死钩子。
2. **引擎持续重传 mip 2..8**（远景 LOD 用的低分辨率层），示例：
   ```text
   texture targets written: 0x1E4838B10B0:w10:m1FC   ← mip 2..8 在最近一次写入后又被引擎覆盖
                            0x1E4437443B0:w4 :m3FF   ← 整链 0..9
   ```
   这正是"近处 mod、远处原版"的机制。
3. **我们的写入次数严重不足**：每个资源 2 分钟内只写 4~10 次（`tileWrite=55`），
   而引擎同类上传约 10 倍于此（`tileDirty=639`）。已加计数器
   `tile write calls/skipClean/skipThrottle` 定位是"脏标记没打上"还是"节流"。

同时修掉一个确定性的 bug：`ReadMipsInto` / `WriteMipsFromBuffer` 只处理**第 0 个 array slice**
（`SubresourceIndex = level`，缺 `+ slice * mipLevels`）。武器 t17 是 9 slice、t18 是 12 slice，
其余 slice 一直是引擎原图——"武器上有一部分还是原版"的直接原因。现在把 mod 的整条链写进每个 slice
（上限 16）。

材质级结论（本轮验证后的判断）：

- 设备 vtable 的 `CreateShaderResourceView` 钩子**有效**（`srv create` 数百条），
  `SubstituteModTexture` 机制是活的 → `TextureSrvSubstitute=1` 让引擎自己按 mod 资源建描述符；
- 引擎 view 对象是**临时 scratch**（同一地址复用于不同资源）→ "记录 view 再改写"无效，已关闭；
- 因此真正的材质级替换 = **SRV 创建时替换资源** + **资源内写满全部 mip/slice**，
  不再依赖每帧写描述符。

## 全文写入收敛（11:31 实机，提交 5e2e5d4）

新写入路径在实机跑通，关键指标：

```text
texture chain written resource=0x... levels=9 layers=1 slices=1 (original mips=9)
tile write calls=5120  wrote=56  skipClean=5064  skipThrottle=0  dirtyMarks=618
texture slots left to the engine (format/shape mismatch): 0
texture targets written: 0x..:w4:m0 0x..:w10:m0 0x..:w5:m1FC ...   （多数 m0 = 写后干净）
```

含义：

- **mismatch = 0**：没有任何贴图槽位因格式/形状不匹配被放弃，全部写入成功；
- `skipClean` 占 99%：99% 的绘制发现"我们的像素还在"直接跳过，没有无效写入；
- `wrote=56 / dirtyMarks=618`：引擎每批 tile 上传（约 11 个一批）后补写一次，收敛正常；
- `layers=1 slices=1`：这几张是单 slice 贴图；数组贴图（t17/t18，9/12 slice）在两者都加载时
  才会出现 `layers=9 / slices=12`。

仍未验证：**幻化切走再切回的实机画面**（需要人眼确认近处/远处/闪烁）。

## 材质级替换的最终形态（12:00 收尾记录）

目标里说的"把替换贴图指针写进材质本身"，实测否掉了两条直接路径：

1. **内存里的 60 字节记录表**（`resource + 指针 + id`）：是构建期数据，读写断点都是 0 次命中，
   改它对已经建好的帧无效；
2. **引擎 view 对象**（`view+0x08` 资源、`+0x50` SRV desc、`+0x00` device）：是**临时 scratch**，
   同一地址会被下一张贴图复用，事后改写没有意义。

于是改成等价但更稳的形态——**让引擎自己的资源里装的是 mod 的像素，并让引擎自己建描述符**：

- 写入：整条 mip 链 + 每个 array slice（`TextureSubresourceIndex`，有单元测试）；
- 描述符：`TextureSrvSubstitute=1`，引擎创建 SRV 时把资源换成 mod 的替换贴图，插件不再每帧写描述符；
- 重载/幻化：`adopt` 触发重扫 → 新资源重新写入（实测 15 次重载，每次都有新资源被写）；
- 放弃项：格式/形状与导出不一致的槽位不写，按
  `texture slots left to the engine (format/shape mismatch)` 计数（当前实测为 0）。

### 闪烁的两个候选来源与对应手段

| 候选 | 现象 | 手段 |
|---|---|---|
| 写入节流跳过"上传后的那一帧" | 过渡帧短暂原图 | 已去掉节流（`fa3a3ed`）：`dirty` 即写，同帧栅栏等待 |
| 引擎在同一帧里上传 tile，覆盖我们的写入 | 每次流式都能看到一帧原图 | `TextureBlockEngineUploads=1`（默认关）：丢弃对已写贴图的上传，使其无法被覆盖 |

稳态实测（11:31–11:41 那局）：`wrote=104 / dirtyMarks=840 / skipClean=48309/48413`、
所有目标 `w1:m0`、`mismatch=0`、`tileFail=0`，几何路径无回归。


## 验收通过：幻化切走再切回，贴图保持 mod（16:02 实机）

用户确认："幻化切走再切回，保持红金"。日志侧对应证据（15:50:15–16:02:12 那一局）：

```text
draws=78580  drawMissed=121（0.15%）  adopt=21  重载事件=4
tileWrite=256   tileDirty=1791   chain writes=55   copies=23   failures=0
texRewrite=0  descFix=0            <- 完全没有写描述符
t0=52203/256  t1=13194/10182  t2=23376/0  t3=23315/61  t4=23376/0
```

### 最后一块拼图：保留资源（reserved/tiled）的重映射

这是"不按 F9 就退回原版"的真正原因：

- 游戏的贴图是 reserved 资源，像素放在可重映射的 tile 里；
- 引擎重映射区域（UpdateTileMappings）后，该区域立刻显示新映射 tile 里的原图，没有任何拷贝；
- 所以上传钩子看不到、dirty 不会被置位、补写不触发，画面停在原版 —— 只有 F9（整链重写）能救。

修法（d2daa0b）：在已存在的 UpdateTileMappings 钩子里通知贴图写入器，把该资源标记为脏，
现有的写入路径在下一次绘制时把 mod 像素写回新映射的 tile。

于是最终形态是两条互补的触发：

1. 引擎上传（CopyTextureRegion）-> 标记脏 -> 立即补写；
2. 引擎重映射 tile（UpdateTileMappings）-> 标记脏 -> 立即补写。

再加上写入本身是"整条 mip 链 + 每个 array slice"，以及描述符完全不碰（TextureSrvSubstitute），
贴图在重载/幻化后能自行恢复，不需要手动 F9、不需要定时重刷。
