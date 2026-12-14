# Nioh3ModLoader

单 draw 的 KTGL 模型/贴图替换插件。不再依赖 `MeshTokenProbe`，也不再使用 ModelData、RDB、G1M/G1T 或资产 hash。整个流程四步：

1. **点选**：F7/F8 在当前场景最近绘制的 draw 之间切换；F5 决定批量（1 / 10 / 25 个连续 draw），
   闪烁、隐藏（F6）和导出（F12）都按这个批量走。
2. **导出**：F12 把当前批量导出到 `<游戏>/Nioh3ModLoader_exports/Export_<时间戳>/`。每个 draw 一套
   `0.vb` / `0.ib` / `0.fmt` / `0.ini` / `0_textures/`（`1.*`、`2.*` … 依次编号），贴图是原始的
   DDS，`.ini` 里带 draw 签名和每个 `ps-tN` 的贴图属性。
3. **改模型**：把 `Export_<时间戳>` 目录用 Blender 的
   `tool/blender_3dmigoto_nioh3.py` 导入（`3DMigoto raw buffers (.vb + .ib)`，选中目录里的 `*.vb`
   可一次批量导入），编辑网格/UV 后，用同一插件的 `Nioh 3 Mod Geometry (.vb/.ib/.fmt)` 导出回
   同一个包（它会写 `meshes/<编号>.vb` 并就地更新对应 `<编号>.ini`）；需要替换贴图时用
   `Encode Object Textures (NVTT)` 或直接替换 `<编号>_textures/` 里的 DDS。
4. **加载**：把 `Export_<时间戳>` 目录（或改好的整个包）放进 `<游戏>/mods`，按 F9 重载；插件按
   draw 签名匹配后替换 VB/IB，并按 `ps-tN` 覆盖该 draw 的贴图。

## 安装

构建 `Nioh3ModLoader`，post-build 会复制 DLL 到：

```text
E:\SteamLibrary\steamapps\common\Nioh3\plugins\Nioh3ModLoader.dll
```

`plugins/Nioh3ModLoader.ini` 的全部配置项与默认值：

```ini
[Nioh3ModLoader]
Enabled=1
Hotkey=F9
ExportHotkey=F12
SelectPreviousHotkey=F7
SelectNextHotkey=F8
CycleBatchHotkey=F5
ToggleSelectedHotkey=F6
CopyMatchHotkey=F10
ProbeIndexed=1
ProbeNonIndexed=0
MinCount=64
ApplyGeometry=1
HideUnverifiedDraw=1
ApplyTextures=1
TextureSrvSubstitute=1
TextureFormatAdapt=1
TextureDropEngineUploads=1
TextureTileWrite=0
TexturePrefetch=0
```

这几行**不要加行内注释**：`GetPrivateProfileStringA` 会把 `;` 之后的内容一起当成热键名，
热键随即失效（数值键能容忍，字符串键不行）。改这个文件也别用会写 BOM 的编辑器 —— BOM 会让
第一节整体读不出来，所有键静默退回默认值；启动日志的 `config flags ...` 那一行就是用来发现
这种情况的。

热键：

- **F5**：切换批量 1 / 10 / 25 个候选 draw；闪烁、隐藏（F6）和导出（F12）都按这个批量走。
- **F6**：停止闪烁，并隐藏/恢复当前批量（隐藏时 draw 的索引数被置 0，只影响当前帧）。
- **F7 / F8**：每次向前 / 向后移动一个候选 draw；按住时先等 450ms，之后每 150ms 走一个。
- **F9**：重新扫描 `mods`，上传 VB/IB 和 DDS，并清除当前点选。
- **F10**：把当前点选 draw 的 `match` 串复制到剪贴板，直接粘进 `mod.ini`，不用手抄七个字段。
- **F12**：导出当前批量（`F5` 设的 1 / 10 / 25 个连续 draw）：
  - 所有 draw 平铺在 `Export_*` 下，按 0 起编号：`0.vb` `0.ib` `0.fmt` `0.ini` `0_textures/`，然后是 `1.*`、`2.*` … —— 这是 `tool/blender_3dmigoto_nioh3.py` 能一次批量导入的布局（它按 `*.fmt` 找同名的 `.vb`/`.ib`）；
  - 每个 `<n>.ini` 都是一个独立的包，`Export_*` 整体放进 `mods` 即按编号加载；
  - 整批只请求一次贴图捕获（探针逐个插队，几帧内完成），再各自读回、落盘；任一 draw 失败只跳过它，日志里带 `draw i/n (row …)` 前缀。

  没有点选时不会导出。mip0 出现全零 tile 时，HUD 显示 `ZERO TILES (unverified)`，只提示全零事实，不据此断定原始像素缺失；普通 2D 贴图读回失败或 DDS 写入失败才显示 `INCOMPLETE`。非 2D buffer 和持续变化的小辅助纹理会跳过，不计为导出失败。几何签名稳定时包内 `mod.ini` 保持 `Enabled = 1`，由 modder 判断是否使用；只有几何签名不稳定才设为 `0`。文件会保留用于检查，需要完整贴图时可换到近景、等待流式加载完成后重新导出。`stable texture readback` 只表示读回稳定，不代表内容完整。

日志：`logs/Nioh3ModLoader.log`。

## 资源重载 / 幻化

游戏重新加载模型资源（例如幻化切走再切回）会换掉 draw 用的 view 对象。插件的处理：

1. 每个 draw 先看 replay context 里这一帧实际绑的 VB/IB，用 `mod.ini` 的 `match` 里那两个
   内容签名回读校验这一对；
2. 两个 hash 都匹配 → 成对记成新的来源（`SourceSet`），下一次 bind token 就换成 mod 的
   view（按指针 + 身份字段匹配，不再回读）；
3. 这一对还没校验过（包括重载后只有 IB 换了、VB 还是已知来源的情况）→ 异步回读校验；
   hash 不对就拒绝，避免把别的 mesh 的 bind 换成 mod 的几何；
4. 同一个候选对不会连续重试，失败按 1s→15s 退避，不做每秒全量扫描。

**只比指针不够**：引擎在重载时会回收 view 对象，把同一个地址交给另一个 mesh。实测一次幻化里
刀鞘的顶点绑定对象地址被交给了刀柄，于是那条还带着"已采纳指针"的 bind 被换成了刀鞘的替换
view，而它后面的 draw 是刀柄的 —— 引擎拿刀柄的 count 读我们的顶点，画出来是乱几何
（`wrongBind` 从 0 涨到 152，日志 `draw is bound to our view but does not match the package`）。
所以每个来源对还记录了 view 对象里**对缓冲区有身份意义、且生命周期内不变**的字段：
顶点 view `+10` 资源、`+58` 大小；索引 view `+10` 资源、`+48` 大小、`+4C` 格式。每次匹配都
复核这几个字段，被回收的对象直接判为不是来源（宁可这一帧用原版几何，也不绑错）。
`+40` GPU 地址和 `+50` 偏移**不入指纹**：流式更新可能就地改它们，而缓冲区重建本身已经换了
资源指针。

另一个由此派生的死循环也一并修掉：当一条 draw 绑的是**另一个包的 view** 时，它会去请求回读
"这一对是不是我的来源"。那对指针指向别人的缓冲区，回读必然报
`geometry range is outside its view`，然后每秒重试、还顺带触发一次重扫（实测每 3.5 秒一条）。
现在这类指针在发请求前就被识别并跳过（诊断计数 `foreignView`）。

注意：`3C`/`3D` 的改写是**刻意保留**的，不还原。引擎靠“payload 等于 context 就跳过 bind”的
快路径工作，两者必须始终一致 —— 把 payload 改回去而 context 还指向我们的 view，反而会让
某次 bind 被跳过、几何留在上一次的状态。`6A` 的 count/start 则相反：那两个字段是引擎的录制
数据，改完必须还原。

日志：

```text
mod source re-adopted: <包> | vb=0x... ib=0x...
```

当前几何能在资源重载/幻化后自动恢复，不需要按 F9。

**重载会被自动接管，但不再重扫包**：幻化/读档/切场景都会换掉 draw 用的 view 对象，插件在重新采纳
来源时会检测到"这是一次重载"，然后只丢掉**按引擎资源索引**的贴图状态（原地拷贝/写入记录、SRV
替换表、tile 目标 generation），自己的 mesh buffer、view、已上传的替换贴图、mip 链缓存全部保留。
日志：

```text
mod source re-adopted: <包> | vb=0x... ib=0x...
resource reload - stale texture state dropped (mesh buffers and uploaded replacements are kept, no rescan)
```

以前这里跑的是与 F9 完全相同的 `ScanMods`，代价是每次重载重新解析 ini、重建全部 VB/IB buffer 和
view，而且不省掉任何一次贴图上传。实测一次幻化来回期间引擎会连续换 view，于是 80 秒里跑了 **13 次**
重扫（`mod buffers ready` ×39、`own IB view built` 205 次），每次还把 `g_textureTargets` 清空，
让正在用的 SRV 替换短暂失效。现在重扫只保留给 F9（改 ini 后手动生效）。

贴图也能恢复，而且**不闪**：重载后这些贴图是 64KB swizzled 资源，原地（纹理→纹理）拷贝对
它们无效（实测 `landed=0`），所以改成和引擎自己一样的写法——把替换贴图的 mip0 读回 CPU，
按目标行距放进 upload 缓冲，再用 `CopyTextureRegion(PLACED_FOOTPRINT)` 写进引擎的原资源。
**全程不碰任何描述符**，因此不会和引擎自己的描述符写入竞争。

要点：

- 写资源是安全的（描述符写入才会闪退）；
- 引擎按 tile 流式上传，会在我们之后覆盖像素：插件的 `CopyTiles` / 纹理上传钩子会把对应的
  资源标脏，下一次绘制时补写，窗口约一帧；
- 读回 64KB swizzled 资源是未定义操作，所以**不用读回结果做判据**（早期版本用读回比对，
  误判成"没写进去"，回退到每帧描述符改写，这正是之前闪烁的原因）；
- 写不进资源时统一退回 SRV 替换（`纹理→纹理`可写的走拷贝，写不进去的交给引擎重建 SRV），
  日志写明属于哪一种：`texture copied into original resource` /
  `texture ps=tN left to the engine's own SRV creation` / `SRV override ps=tN (reason)`。

实测（23:07 会话，连续多次幻化）：`texRewrite=0`、`texPathView=0`（没有任何每帧描述符改写），
`texPathWrite` 每次重载后继续增长，几何 `adopt`/`hide` 同步恢复，无闪退。

所以下面这套（默认）就是完全体，画面不闪：

```ini
ApplyGeometry=1
ApplyTextures=1
```

### 贴图：写进引擎自己的资源，让引擎自己建 SRV

贴图不走“每帧改写描述符”，也不需要改引擎的材质结构。运行时对每个 `ps-tN` 槽位做三件事：

1. **swizzled（64KB tile）资源**：把 mod 的**整条 mip 链**读回 CPU，再用
   `CopyTextureRegion` 逐级写进引擎自己的资源；数组贴图按
   `子资源 = mip + slice * mipLevels` 写满**每一个 slice**（`TextureSubresourceIndex`，有单元测试）。
   只写 mip0 会让远景用原图，只写 slice 0 会让部分部位是原图，两者都已修掉。
2. **线性资源**：原地纹理→纹理拷贝。
3. **层数 / 维度与导出不一致的槽位**：不写（写进去只会花屏），日志
   `leaving the engine's texture for ps=tN: layer count or dimension differs from the export ...`，
   跳过原因也会进 `texture override skipped ps=tN: <原因>`。
4. **只差格式族**（例如运行时 BC1、导出 BC7）**不再丢弃**：原地写不进去（块大小不同），但走下面
   的 SRV 替换——SRV 描述的是我们自己的纹理，格式不必和引擎那张一样。这一条是"幻化切走再切回
   之后部分部位变回原版"的直接原因：实测 716 次 `runtime fmt=71(BC1) / export fmt=97(BC7)` 被
   判成不匹配而丢弃，之后 `t1` 每 10 秒稳定丢 286 次（每次幻化后一直持续）。

### 「替换贴图跑到别的模型上」（墙体那次）

`g_textureTargets`（原资源 → 替换贴图）是**用裸资源地址做键**的，而它在引擎创建 SRV 时被全局查询。
以前它对**每一个**生效的槽位都登记，包括原地写入成功的那些——写入成功的槽位根本不需要它（引擎那张
资源里已经是 mod 的像素），但登记项会一直留着。引擎释放一把武器的贴图、把同一个地址交给一张关卡的
贴图之后，那张关卡贴图的所有 SRV 都会被悄悄指向武器的替换贴图：**武器贴图出现在墙上**。

修法：

- 只有**写不进资源**（格式族/形状/线性且没开 `TextureTileWrite`）的槽位才登记；
- 原地写入或拷贝成功的槽位会**清除**该资源的登记（自愈）；
- 登记时记下资源自己的描述（格式/宽高/mip/层数），替换前复核：地址被复用成另一张纹理时
  直接丢弃该登记并返回"不替换"（日志 `substitution dropped for a recycled resource address 0x..`）；
- `TiledTarget` 现在记录写入时的形状（宽高/格式/mip/层数），地址被复用成另一张纹理时条目作废重写，
  不再出现"以为已经写了、其实是另一张纹理"或"把 mod 的 mip 写进无关纹理"。

日志上如何确认：写不进的那条现在带资源描述
`texture ps=tN left to the engine's own SRV creation (resource=0x.. fmt=.. WxH mips=.. array=..)`；
正常会话里这一行应当**一条都没有**（所有槽位都走原地写入/拷贝）。

兜底不是"没用"：原地写入要求运行时资源与导出的**形状 + 格式族**都合得上，而 BC1 槽位放 BC7
替换图（4 vs 8 字节每块）、或宽高/层数不同的变体，物理上写不进去 —— 这类槽位以前是被直接丢弃
（实测幻化后 t0 丢 716 次、t1 每 10 秒丢 286 次），现在由兜底接住。一条都没有只说明当前外观下
每个槽位都写得进去，这是理想状态。

引擎有两条把原图放回去的路：流式上传（CopyTextureRegion）和**保留资源（reserved/tiled）的 UpdateTileMappings 重映射**——后者不产生任何拷贝，只是把区域映射回原图所在的 tile。两条路都被钩住并标记为脏，写回在下一次绘制发生，因此不需要手动 F9，也不需要定时重刷。
实测稳态：约 99.8% 的绘制发现“我们的像素还在”直接跳过，引擎每批 tile 上传后补写一次即收敛。

**第三条路是把上传本身吞掉。** 幻化后引擎会把同一张贴图**重新上传**好几秒（同一资源实测被重写
3→8 次），每次上传都把引擎的像素盖回我们写好的资源上，屏幕在“下一次重写”之前显示的就是引擎那份
—— 表现就是「先是没加载贴图的样子，几秒后才慢慢变成 mod 的颜色」。`TextureDropEngineUploads=1`
（默认开）在 `CopyTextureRegion` 和 `CopyResource` 两个入口判断目标：若正是**已经写满**的那张贴图，
直接丢弃这次拷贝；判断时读实时描述，宽高/格式对不上（地址被回收给别的纹理）就放行，写失败的槽位
（走 SRV 兜底）也放行。日志 `engine upload into a replaced texture dropped resource=0x..`，
诊断行 `upDrop=` 是吞掉的次数、`upPass=` 是放行的次数（后者应只剩新资源第一次填充的那几次）。

描述符本身留给引擎：`TextureSrvSubstitute=1`（默认开）时插件只在引擎创建 SRV 的那一刻把资源换成
mod 的替换贴图（`srv substituted 0x原 -> 0x替换`），因此没有“插件和引擎同时写同一个描述符”的竞争，
这也是闪烁的来源被去掉的原因。

这条 SRV 路径**只做兜底**：本地图上所有槽位都写得进去时它一次都不会触发。它曾经也被用在一个
"重载后 2 秒窗口内连已写槽位一起登记"的试验上（想借幻化时引擎重建材质的机会直接把 SRV 指到
我们的图），实测命中 0 次 —— 引擎在建材质时把描述符填一次就不再造访，等一次 draw 告诉我们某个
槽位绑的是哪个资源时，SRV 早已建好。那段代码已经删掉；真正解决幻化过渡的是上一条的"吞上传"。

## 掉帧：插件的渲染线程开销

功能正确但掉帧，原因是插件在**replay（渲染）线程**上做了几件本来可以不做的事。定位到的四处：

1. **每次贴图回写都创建一整套 GPU 对象。** `WriteMipsFromBuffer` / `CopyReplacementIntoOriginal` /
   `ReadMipsInto` / `UploadDds` 都各自 `CreateCommittedResource`（整个 mip 链的 UPLOAD 堆）+
   `CreateCommandAllocator` + `CreateCommandList` + `CreateFence` + `CreateEventW`，然后同步等待。
   引擎流式上传一次就打一次，正好落在帧中间。
   现在全部走同一个上传执行器：一次分配的分配合/命令列表/围栏/事件 + 一个只增不减的暂存缓冲，
   每次只 Reset。
2. **几何签名读回每次新建一个命令队列。** `GpuReadback::Initialize` 原来每次调用都
   `CreateCommandQueue`（内核对象，代价很高），而 `ReadGeometrySignatures` 每个候选 draw 调用一次。
   现在队列/分配器/列表/围栏/事件全进程共用一份，读回缓冲复用，串行执行。
3. **`VerifyPending` 没有退避。** 包启用了但当前场景里没有这个 mesh（武器收在背上、在菜单里、
   换了套装备）时，它每 50ms 扫一遍 draw 表，并对每个 `count:stride:start` 命中的行做一次 GPU 读回，
   **永久持续**。现在每轮最多 4 次读回，轮次按 500ms→2s 退避，已判定不匹配的 (vb,ib) 对按
   1s→15s 退避，不再重复读。
4. **hide 校验在 draw 钩子里做 GPU 读回。** `SkipModDraws` 在 hide 规则没校验过时，直接在渲染线程
   调 `ReadGeometrySignatures`——一次完整的 GPU 往返，而资源重载（幻化/读档/切场景）后每次都会重新
   触发。现在渲染线程只发布 (vb,ib)，由工作线程校验；已校验过的 view 对直接 hide，
   新 view 对在通过校验后 hide（最多约 100ms + 一个工作线程周期）。

顺带修掉的两个隐患：

- `ScanMods` 原来在工作线程里 `g_tiledTargets.clear()`，而渲染线程可能正持有其中 `TiledTarget*`
  （回写期间）——这是一个 use-after-free。现在改为 generation 计数，条目在渲染线程自己访问时失效。
- 替换贴图的 mip 链按（资源, mip 数, 层数, 目标格式）缓存，重载重扫不再每张贴图重新读回一次
  （幻化切换原来每次都付这个代价）。

还有一条更容易踩的：**工作线程原来整圈套一个 `try/catch`，抛一次异常线程就退出了**——钩子还在、
进程正常，但校验/构建/贴图/热键全部停摆，表现就是"mod 不生效"，日志里只有一行
`worker failed: unknown exception`。现在每轮独立 `try/catch`：失败记一行、连续失败退避、继续跑。

### 加载毛刺（`TexturePrefetch`，默认关闭）

替换贴图的 mip 链是**第一次被绘制时**才读回的，落在渲染线程上。实测两个窗口里分别吃掉
717 ms 和 337 ms 渲染线程时间（就是"武器刚出现 / 切场景"那几帧的卡顿）。

`TexturePrefetch=1` 把读回挪到工作线程（DDS 上传完成后立刻预读）。默认关闭：第一版预读在数组贴图
上让 `ReadMipsInto` 的行填充 `memcpy` 读越界（不写坏数据，只崩工作线程），`ReadMipsInto` 现在按
`RowPitch * rows` 给每个回读槽位分配（不再信 `GetCopyableFootprints` 的 `TotalBytes`），越界不可能
再发生，但没有机内验证过，所以默认仍走已验证的懒读回路径。

开启后日志会出现每张贴图一行：

```text
texture mip prefetched 0x... (9 mips, 1 slices) in 870 us
```

并且 `readback footprint is short: ...` 会指出 `GetCopyableFootprints` 到底少给了多少（若从未出现，
说明越界另有原因）。

## 诊断符号

`CMakeLists.txt` 给插件加了 `/MAP`，产物是 `build/bin/Release/Nioh3ModLoader.map`。诊断日志
（`logs/Nioh3ModLoader_diagnostics.log`）记录的是 `模块+RVA` 形式的崩溃地址，没有 map 就只能看着
`Nioh3ModLoader+0xAEE51` 猜；有 map 可以直接查出函数名和偏移：

```powershell
$map = Get-Content 'build\bin\Release\Nioh3ModLoader.map'
# RVA = .text 起始(0x1000) + map 里的 0001:偏移
```

### 怎么确认收益

五分钟一次的诊断行新增三个数：

```text
gpuSubmit=<次数>  gpuWaitUs=<累计微秒>  texWriteUs=<累计微秒>
```

- `gpuSubmit` / `gpuWaitUs`：插件自己提交的 GPU 工作次数，以及其中花在围栏等待上的总时间。
  两者之比就是“每次阻塞多久”。掉帧时这个值会明显上涨；修好后应当很小且不再增长。
- `texWriteUs`：`EnsureTiledWrite` 在渲染线程上花掉的总微秒（含读回、写回、等待）。

同一行末尾还有四个几何相关的计数：

- `bindGuard`：`3C` bind 因为 **token offset 非 0** 而被拒绝的次数（见「bind 阶段的守卫」）。
  大于 0 说明有 draw 仍在用引擎的几何。
- `nativeMiss`：命中了包、但那一刻还没有任何自己的 view 的次数。只可能出现在「包已 ready」到
  「第一次 bind 被替换」之间的几帧（实测 76 ms 内一次性出现，之后为 0）。持续增长说明 token
  替换没在跑，日志里会有 `own VB view cannot be built`。
- `wrongBind`：bind 已经是我们的 view、但这条 draw 的 count/stride/start 和包不符的次数 ——
  引擎会拿我们的顶点按错误的跨度读，而 draw token 无法恢复。正常恒为 0；非 0 就是 view 对象
  被引擎回收后错认（见「资源重载 / 幻化」）。幻化来回后它应当保持 0。
- `foreignView`：一条 draw 绑的是**别的包**的 view，因此跳过了对它的回读校验的次数。这些回读
  必然失败（`geometry range is outside its view`），以前每个包每秒重试一次并顺带触发重扫。
  偶尔出现是正常的（引擎复用 view 的那几帧），持续高速增长说明来源对没被采纳。

贴图相关的三个：

- `upDrop` / `upPass`：引擎往**已经写满的贴图**里重传时被吞掉 / 被放行的次数（见
  「把上传本身吞掉」）。`upPass` 应当只剩新资源第一次填充的那几次；它持续增长说明还有一条上传
  路径没被拦（先看 `CopyResource` 是否被引擎换成了别的入口）。
- `texUnknown`：解析到的 SRV 资源查不出来源（描述符不是本插件记录过的那张）的次数。

`texture override stats` 每 10 秒一行，`tN=应用/跳过` 后面的 `passRefused` 是**另一个 pass**
（像素着色器与导出时不同）的放行次数：武器每帧会被主 pass 之外的顺/阴影 pass 画，那些 pass 不在
导出的 pass 里，跳过它们是正常的，不计入 `跳过`。

日志：`logs/Nioh3ModLoader.log`，搜索 `mod diag:`。

## 导出包格式

F12 生成的目录（`Nioh3ModLoader_exports/Export_*`）可以直接放进 `mods`，也可以直接丢给
`tool/blender_3dmigoto_nioh3.py` 批量导入。每个 draw 一套文件，平铺、按 0 起编号：

```text
Export_.../
  0.vb
  0.ib
  0.fmt
  0.ini
  0_textures/
    draw_ps_t0_space0_....dds
    …
  1.vb
  1.ib
  1.fmt
  1.ini
  1_textures/
    …
```

Blender 导出回来后，改好的文件在 `meshes/` 下，对应的 `<n>.ini` 会被就地改成
`vb = meshes/<n>.vb`（原来的 `0.vb` 还在，但已经不参与了）；`<n>_textures/` 不受影响。所以
"F12 导出 → Blender 导入修改 → 导出回包 → 整个 `Export_*` 丢进 `mods`" 是一条连续的操作，
中间不需要手工改 ini。

每个 `<n>.ini` 是一个独立的包（加载器按 `*.ini` 递归扫描），内容：

```ini
[Mod]
Enabled = 1
match = 13584:32:0:0xVB...:0xIB...:0:6032
ps_hash = 0x3235A3E183BC0C3A
vb = 0.vb
ib = 0.ib
fmt = 0.fmt

[Texture0]
ps = t0
space = 0
ps_hash = 0x...
filename = 0_textures/draw_ps_t0_space0_....dds
format = 99
width = 1024
height = 1024
mips = 9
array = 1
cube = 0
```

- `match` 是 `count:stride:start:VB签名:IB签名:首顶点:顶点数`；加载时先回读当前 draw 的 VB/IB 校验签名，稳定匹配后才替换。
- `hide = count:stride:start` 可以隐藏同模型的重复/合并 draw（例如 28584:32:0），避免原版几何和替换后的几何重叠闪烁；可写 `hide2`、`hide3`。
- 每条 `[TextureN]` 可以带自己的 `ps_hash`；没有则用 `[Mod]` 的，用来区分同一几何的深度/阴影/主 pass。
- `format/width/height/mips/array/cube` 记录导出时原始贴图的属性；运行时只有当前绑定的原始贴图与这些属性一致才会写入替换 SRV。
- 没有 `asset`、没有 RDB、没有 G1M/G1T：贴图只按 draw + `ps-tN` 生效。

## 修改 DDS

- 直接覆盖 `textures/*.dds`，保持文件名；F9 会重新上传。
- 想走"原地写进引擎资源"就保持格式族一致（BC7 槽位仍用 BC7）；只差格式族时会自动改走 SRV 替换，
  画面一样能用，但少了一层"像素写进原资源"的稳定性。
- 尺寸、mip 可以不同，加载时按 DDS 自己的属性建资源和 SRV；**层数（array）必须和运行时一致**，
  否则该槽位会被跳过（着色器按原层数索引，视图层数少了会读到数组外）。
- typeless 的 DDS 会用 `mod.ini` 里的具体 `format` 建 SRV。
- 换了文件名就要同步改 `mod.ini` 的 `filename`。

## D3D12 命令列表内部接口（实测逆向）

背景：引擎所有 draw 都走 `ExecuteIndirect`，参数缓冲又不可 CPU 映射，所以 3Dmigoto 式几何替换
只能在 **VB/IB 绑定处**拦截。下面是把 `ID3D12GraphicsCommandList` 的公开 vtable 一路追到驱动的
完整链路（2026-12-13 用 CE 实测，Nioh3.exe + nvwgf2umx）。

### 公开 vtable 槽位（都在 D3D12Core.dll）

| 槽 | 方法 | 本次会话地址 | 模块偏移 |
|---|---|---|---|
| 43 | `IASetIndexBuffer` | `0x7FFDA1D68F60` | `D3D12Core+0x238F60` |
| 44 | `IASetVertexBuffers` | `0x7FFDA1D69040` | `D3D12Core+0x239040` |
| 59 | `ExecuteIndirect` | `0x7FFDA1D68CD0` | `D3D12Core+0x238CD0` |

vtable 本身在 `D3D12Core+0x30E830`。**不要硬编码地址**：从任意 command list 读 `*(void***)obj`
拿 vtable，再取 `[43]`/`[44]`，驱动/D3D12Core 升级后依然成立。

### 槽 43/44 是转发桩，但保留参数寄存器

```asm
; slot 44 = IASetVertexBuffers
push rbx
mov  r10,[rcx+10]              ; 新 this（实测等于自身）
mov  r11,rcx
mov  rbx,[D3D12Core+0x33E000]  ; 全局分发表指针：低 16 位 = log2(表项数)，其余 = 表基址
mov  eax,1
mov  cl,bl
and  rbx,0FFFFFFFFFFFF0000h    ; 表基址
shl  rax,cl                    ; 1 << 12
mov  rcx,[r11+70h]             ; 每对象的运行时分发基址
dec  rax                       ; 0FFFh 掩码
add  rcx,170h                  ; 方法偏移（slot 43 用 168h）
and  rax,rcx
mov  rcx,r10
mov  rax,[rax+rbx]
pop  rbx
jmp  rax
```

桩只破坏 `RAX/RBX/RCX/R10/R11/CL`，**`RDX`、`R8`、`R9` 原样传给真实实现**：

- 槽 44：`RDX = StartSlot`，`R8 = NumViews`，`R9 = pViews`
- 槽 43：`RDX = pView`；**`R8`/`R9` 是垃圾值**（实测 `R9 = 0`）

> 之前「启动即死 / 加载期闪退」的根因就在这里：钩的是槽 43（`IASetIndexBuffer`），却按 VB 的
> ABI 去解引用 `R8`/`R9`，而 `R9` 为 0 → 空指针崩溃。与 D3D12 内部 ABI 无关。

### 实测数据

槽 44 在 3 秒内命中 20000 次；Lua 断点采样到的活 view（`D3D12_VERTEX_BUFFER_VIEW`）：

| StartSlot | NumViews | BufferLocation | SizeInBytes | Stride | 顶点数 |
|---|---|---|---|---|---|
| 0 | 1 | `F083F21C0` | 96 | 24 | 4 |
| 0 | 1 | `F5490DF40` | 12656 | 56 | 226 |
| 0 | 1 | `F548FF470` | 60112 | 52 | 1156 |
| 0 | 1 | `F30763AF0` | 60112 | 52 | 1156 |
| 1 | 1 | `F11080000` | 229376 | 56 | 4096 |

槽 43 采样（`D3D12_INDEX_BUFFER_VIEW`，**全部 `fmt = 57` = `DXGI_FORMAT_R16_UINT`**）：

| BufferLocation | SizeInBytes | Format |
|---|---|---|
| `F08BCA870` | 12 | 57 |
| `F32187240` | 5616 | 57 |
| `F55D93520` | 36360 | 57 |
| `F320A7AA0` | 3696 | 57 |

size 全为偶数、能被 2 整除，格式恒为 R16_UINT —— 与 IB view 语义完全吻合。

### 链路继续往下（仅供参考，不必钩）

```text
D3D12Core+0x239040  桩
  → *(表基址 + ((*(this+0x70) + 0x170) & 0xFFF))
  → nvwgf2umx+0x820500   ; r10=r9(pViews); r9d=r8d(NumViews); r8=r10; jmp [*(*(*(rcx+8)))+0x1B0]
  → nvwgf2umx+0x821330   ; jmp [*(inner+0x10)+0x170]
  → ...
```

分发基址 `*(this+0x70)` 是**每个 command list 实例的运行时字段**（实测见过 `0x400` 和 `0x930`），
且 command list 对象会被引擎复用/重建，事后静态读到的值不可信（曾据此算出 `0x7FFDA1C498A0`，
结果那是个只做 device-removed 检查的空函数，断点 0 命中）。**所以不要绕分发表，钩桩即可。**

### 推荐挂钩方式

两种都用公开 ABI，任选其一。

**1) 换 vtable 项（最稳，推荐）**

```cpp
using IbFn = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
using VbFn = void (STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT StartSlot, UINT NumViews,
                                      const D3D12_VERTEX_BUFFER_VIEW*);

void** vt = *(void***)anyCommandList;          // CreateCommandList 钩子里拿到的对象
DWORD old;
VirtualProtect(&vt[43], 2 * sizeof(void*), PAGE_READWRITE, &old);
g_origIb = (IbFn)InterlockedExchangePointer((void**)&vt[43], (void*)&HookIb);
g_origVb = (VbFn)InterlockedExchangePointer((void**)&vt[44], (void*)&HookVb);
VirtualProtect(&vt[43], 2 * sizeof(void*), old, &old);
```

不碰指令流、不动寄存器、不需要 trampoline，vtable 由所有 command list 共享，装一次就够。

**2) inline hook 桩入口**

槽 44 需覆盖 `push rbx` + `mov r10,[rcx+10]` 共 6 字节；槽 43 需覆盖 7 字节。桩内的
`mov rbx,[rip+...]` 在 +9 之后，不受 5 字节 jmp 影响。必须保存/恢复全部易失寄存器和 flags。

### 用途

拿到 VB/IB 绑定后，在 `ExecuteIndirect` 之前就能确定「这一次 draw 用的是哪一对 VB/IB」：

- 命中 match 签名 → 改绑插件的 VB/IB（不再依赖 count/stride 猜测）
- 命中 hide 规则 → 跳过这次 draw

`drawMissed`（拿到 `ExecuteIndirect` 时 VB/IB 还没校验完）的根因也随之消失。

## KTGL 视图对象的内存布局（实测，闪烁根因）

引擎的网格缓冲不是 `ID3D12Resource` 本身，而是一层「视图对象」（KTGL view），3C/3D 绑定 token
直接读它的字段拼出 D3D12 视图。用 CE 抓 40 个活对象实测的布局：

| 偏移 | 类型 | 含义 |
|---|---|---|
| `+0x10` | ptr | 资源对象 |
| `+0x18` | ptr | `GpuBufferCreate` 出来的 buffer 把资源放这里（引擎网格对象放在 `+0x10`） |
| `+0x40` | **u64** | GPU 基址（实测 `0xF53E00000`、`0xF4A400000`、`0xF30200000`…） |
| `+0x50` | **u32** | 基址内偏移 |
| `+0x58` | **u32** | SizeInBytes |

```
BufferLocation = [obj+0x40] (64 位) + [obj+0x50] (32 位) + tokenOffset
SizeInBytes    = [obj+0x58] - tokenOffset
Stride         = token header >> 24
```

**踩过的坑**：`EngineVertexView` 原来把 `+0x40` 和 `+0x50` 读反了 —— 基址从 `+0x50` 取（那里只有
32 位），偏移从 `+0x40` 取还截断成 `uint32_t`，基址高位整个丢掉。结果每次 mod draw 之后的恢复都
绑一个 `BufferLocation` 差 64GB 的视图（CE 实测 `0x548E4310` vs 引擎的 `0xF548E4310`），而引擎的
「token payload 等于 context 就跳过绑定」快路径让这个坏状态一直留存 —— 这就是刀鞘闪烁的根因。
修正后 CE 复核，恢复值与引擎自己绑的逐字节一致。

> 想复核的话：在 `D3D12Core.dll+239040`（槽 44 `IASetVertexBuffers`，`R9 = pViews`）和
> `D3D12Core.dll+238F60`（槽 43 `IASetIndexBuffer`，`RDX = pView`）下断点，看每帧
> 引擎绑定 → 我们的绑定 → 恢复 这三段里的 `BufferLocation` 是否一致。

## 几何替换：token 级真替换（默认路径）

3C/3D 绑定 token 的 payload 里存的就是视图对象指针，而我们的 buffer 被建成了同布局的
KTGL view，所以可以**直接改写 token**：

```text
3C/3D  →  payload 的 view 换成我们的 KTGL view
       →  引擎自己 IASetVertexBuffers / IASetIndexBuffer
6A     →  只改 payload[3]=0、payload[4]=indexCount
```

没有逐帧的 bind/restore，也不用跟引擎的「payload 等于 context 就跳过绑定」快路径较劲。

### 视图是怎么造出来的

首选引擎自己的构造函数（`base+0x62E2D0`），它同时产生 3C handler 读的 `+40/+50/+58`
和两个标志字（`+88/+8C`）。**但这个 rva 是插件里唯一没有 signature 的地址** —— 一旦它移位，
以前的表现是替换静默失效（`EnsureMeshView` 一律返回 0，只有一行 `own IB view skipped`）。

现在它是可选的：解析失败时 `CopyEngineVertexView` 照索引视图那套做法，**字节拷引擎自己的
视图再改指针字段**（`+10` 资源、`+20/+28` 指向自己、`+40` GPU 地址、`+50` 偏移 0、`+58`
大小），并打一行 `view constructor not resolved`。日志里每条 `own view built #N (constructor)`
/`(copied)` 都会写清楚用的是哪条。

### bind 阶段的守卫

引擎的 `3C` handler 用 **token 里的 offset** 拼 D3D12 视图的地址，不用我们 view 对象的偏移：

```text
BufferLocation = [我们的 view +40] + [我们的 view +50] + token offset   （我们的 +50 是 0）
```

所以**非 0 的 token offset 会把整块替换几何平移**，我们的 view 表达不了 —— 保持绑引擎的几何
严格更好。实测每一条 bind 的 offset 都是 0。

```text
bind left on the engine view: <包> | token offset=116 is not zero
```

**stride 不在 bind 阶段检查。** 曾经把 token header 的 `>> 24` 当成 stride 来拒绝，实测代价是
工作正常的包每次资源重载丢掉 8–12 次 bind：那个字节读到 116，而包本身、同一包的其它所有 bind
都读到 32。后来在 draw 阶段加了实测（`sample.stride` 才是引擎真正用的值），
`strideMiss` 全程为 0 —— 证明**那个字节不是 stride**，这段解码和检查已经删掉。

stride 现在只在权威处校验：`MatchesDraw` 每条 draw 比对 `sample.stride` 和包的 stride。

### 只有一条替换路径

早期的"逐帧 bind/restore"（在 draw token 里直接 `IASetVertexBuffers`，画完再恢复引擎的 view）
已经**整段删除**。判据：两个会话、48 个诊断采样里 `vbSwap=0 ibSwap=0`，它一次都没执行过 ——
保留它只是在每帧路径上多一个分支、一份 thread-local 状态，以及一条会闪烁的代码路径。

现在 token 替换失效时的结果只有一个：这次 draw 保持绑引擎的几何（由 `HideUnverifiedDraw`
决定是空一帧还是画原模型），并计入 `nativeMiss` / `wrongBind`。

游戏内验证（CE 断点 + 日志）：

| 指标 | 值 | 含义 |
|---|---|---|
| CE 绑定序列 | 只剩 `sz=67194`（我们的 IB）和 `sz=283904`（我们的 VB） | 引擎的 `97296` / `737696` 完全不进命令流 |
| `own IB view built` | 全程 3 次 | 不是每帧重建，无掉帧风险 |
| `bindGuard` | 0 | 没有 bind 因为 offset 非 0 被拒绝 |
| `nativeMiss` | 只在首帧出现 | 包 ready 到第一次 bind 被替换之间 |
| `wrongBind` | 0 | 没有 draw 在拿我们的 view 配错的 count/stride 读 |

视图按 **slot 各自存**（`ModSlot::vbView` / `ibView`），`EnsureMeshView` / `EnsureMeshIbView`
必须接收 size/format 参数，所以多个几何包可以同时加载、互不覆盖。视图只在引擎换掉自己的
view 对象（资源重载）或我们的 buffer 重建时才会重建，缓存由 `MeshView::reference/buffer` 决定。

## 开关

| ini | 默认 | 作用 |
|---|---|---|
| `HideUnverifiedDraw` | 1 | 匹配到包但 VB/IB 对还没被 worker 接受时，把这次 draw 的 count 置 0（空一帧），而不是让引擎把原模型画出来。只在「上次成功替换后 3 秒内」生效，避免永久隐身。 |
| `TextureSrvSubstitute` | 1 | 写不进资源时，改在引擎创建 SRV 的那一刻把资源指针换掉。两条路都失败才放弃这次贴图。 |
| `TextureFormatAdapt` | 1 | 包的 DDS 与运行时资源格式不一致时允许在 BC1 与 BC4 之间重编码；关掉则只接受格式完全一致的替换图。 |
| `TextureDropEngineUploads` | 1 | 引擎往**已经写满**的贴图里重传时，直接把拷贝丢掉（`CopyTextureRegion` 与 `CopyResource` 两个入口）。关掉就回到“被覆盖→下一帧补写”的竞争，幻化后会看到几秒的未加载/原版状态。地址被回收、写失败的槽位都会放行。 |
| `TextureTileWrite` | 0 | 对**线性**（非 swizzled）资源也强制走 64KB tile 写入，而不是 texture-to-texture 拷贝。swizzled 资源无论如何都走 tile 写入（拷贝对它们无效），这个开关只影响线性资源。 |
| `TexturePrefetch` | 0 | 见上面「加载毛刺」一节。 |

## 构建

```text
cmake --build build --config Release --target Nioh3ModLoader
```

## 代码结构

```text
main.cpp                           DLL 入口、worker 线程、热键轮询
src\draw_selection.cpp             候选表排序、批量切换、隐藏
src\mod_loader.cpp                 包扫描 / 构建 / 重载检测 / 绘制期几何替换
src\resource_export.cpp            F12：读回 VB/IB/贴图并落盘
src\dds_export.cpp                 BC 块布局、DDS 头
src\gpu_readback.cpp               从 GPU 读回贴图
src\selection_overlay.cpp          左上角 HUD 与 F10 复制
src\geometry\geometry_signature.cpp 几何签名
src\texture\texture_write.cpp      贴图写入：读回替换图、整条 mip 链、BC1<->BC4 重编码
src\texture\texture_override.cpp   绘制期的贴图覆盖（SRV 替换回调）
core\src\config.cpp                ini 解析
core\src\module_utils.cpp          地址解析（特征码 / token 表 / rva + 字节校验）
core\src\tokens.cpp                3C/3D/69/6A 四个 token handler 的钩子
core\src\ktgl_views.cpp            用引擎构造函数或复制参照 view 造自己的 VB/IB view
core\src\descriptor_probe.cpp      根签名 / 描述符表定位
core\src\root_signature_capture.cpp PSO 的 PS 反射与输入布局
core\src\texture\                  D3D12 贴图钩子、上传缓存、内容散列、BC 转换
include\texture_write.h            贴图写入共享状态（目标表、mip 缓存、计数器）
```

`include\texture_write.h` 持有贴图写入这一段共享的状态（目标表、mip 缓存、计数器），
两个贴图模块和 `mod_loader.cpp` 都通过它访问。
