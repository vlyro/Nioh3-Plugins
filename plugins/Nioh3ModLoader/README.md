# Nioh3ModLoader

单 draw 的 KTGL 模型/贴图替换插件。不再依赖 `MeshTokenProbe`，也不再使用 ModelData、RDB、G1M/G1T 或资产 hash。整个流程只有三步：

1. **点选**：F7/F8 在当前场景最近绘制的 draw 之间切换。
2. **导出**：F12 把选中的 draw 导出成自包含的 mod 包（VB/IB/FMT + DDS + `mod.ini`）。
3. **加载**：把导出目录放进 `<游戏>/mods`，按 F9 重载；插件按 draw 签名匹配后替换 VB/IB，并按 `ps-tN` 覆盖该 draw 的贴图。

## 安装

构建 `Nioh3ModLoader`，post-build 会复制 DLL 到：

```text
E:\SteamLibrary\steamapps\common\Nioh3\plugins\Nioh3ModLoader.dll
```

`plugins/Nioh3ModLoader.ini` 只保留入口配置：

```ini
[Nioh3ModLoader]
Enabled=1
Hotkey=F9
ExportHotkey=F12
SelectPreviousHotkey=F7
SelectNextHotkey=F8
CycleBatchHotkey=F5
ToggleSelectedHotkey=F6
ProbeIndexed=1
ProbeNonIndexed=0
MinCount=64
ApplyGeometry=1
ApplyTextures=1
```

热键：

- **F5**：切换批量 1 / 10 / 25 个候选 draw；批量表示这次选中连续几个一起闪烁/隐藏/导出参考。
- **F6**：停止闪烁，并隐藏/恢复当前批量（隐藏时 draw 的索引数被置 0，只影响当前帧）。
- **F7 / F8**：每次向前 / 向后移动一个候选 draw；按住每秒切换一次。
- **F9**：重新扫描 `mods`，上传 VB/IB 和 DDS，并清除当前点选。
- **F12**：导出当前点选的 draw。没有点选时不会导出。mip0 出现全零 tile 时，HUD 显示 `ZERO TILES (unverified)`，只提示全零事实，不据此断定原始像素缺失；普通 2D 贴图读回失败或 DDS 写入失败才显示 `INCOMPLETE`。非 2D buffer 和持续变化的小辅助纹理会跳过，不计为导出失败。几何签名稳定时包内 `mod.ini` 保持 `Enabled = 1`，由 modder 判断是否使用；只有几何签名不稳定才设为 `0`。文件会保留用于检查，需要完整贴图时可换到近景、等待流式加载完成后重新导出。`stable texture readback` 只表示读回稳定，不代表内容完整。

日志：`logs/Nioh3ModLoader.log`。

## 资源重载 / 幻化

游戏重新加载模型资源（例如幻化切走再切回）会换掉 draw 用的 view 对象。插件的处理：

1. 每个 draw 先看 replay context 里这一帧实际绑的 VB/IB，用 `mod.ini` 的 `vbHash` / `ibHash`
   回读校验这一对；
2. 两个 hash 都匹配 → 成对记成新的来源（`SourceSet`），**只在这一条 draw 上**换成 mod 的
   VB/IB，画完立刻把引擎原来的 view 绑回去；
3. 这一对还没校验过（包括重载后只有 IB 换了、VB 还是已知来源的情况）→ 异步回读校验；
   hash 不对就拒绝，避免把别的 mesh 的 bind 换成 mod 的几何；
4. 同一个候选对不会连续重试，失败按 1s→15s 退避，不做每秒全量扫描。

注意：插件的 3C/3D 钩子只观察、不改写引擎的 bind token，也不改 token 里的 draw 计数——引擎
靠“payload 等于 context 就跳过 bind”的快路径工作，改写录制数据会让别的 draw 用错缓冲
（武器各部件互相串、模型炸开）。

日志：

```text
mod source re-adopted: <包> | vb=0x... ib=0x...
```

当前几何能在资源重载/幻化后自动恢复，不需要按 F9。

**重载会被自动接管**：幻化/读档/切场景都会换掉 draw 用的 view 对象，插件在重新采纳来源时会检测到
"这是一次重载"，然后在工作线程执行与 F9 完全相同的重扫（`ScanMods`：重新解析 mods、清掉过期的
贴图/写入/校验缓存、复用已上传的替换贴图），节流 2 秒一次。日志：

```text
mod source re-adopted: <包> | vb=0x... ib=0x...
resource reload detected - rescanning the mods (same as pressing the reload hotkey)
mod scan found 3 package(s)
mod verified: ...
```

所以幻化来回不需要按任何键；F9 仍然可用于手动强制重扫。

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
- 只有无法按 mip0 写入的形状（尺寸/格式族不同、非 2D）才退回 SRV 覆盖，日志里会写明原因：
  `SRV override ps=tN (reason) ...`。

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
3. **格式/形状与导出不一致的槽位**：不写（写进去只会花屏），也不改写描述符，按槽位计数
   `texture slots left to the engine (format/shape mismatch)` 报告——这个数大于 0 就说明该槽位
   的导出格式和运行时要求不同，属于导出内容问题，不是插件没做事。

引擎有两条把原图放回去的路：流式上传（CopyTextureRegion）和**保留资源（reserved/tiled）的 UpdateTileMappings 重映射**——后者不产生任何拷贝，只是把区域映射回原图所在的 tile。两条路都被钩住并标记为脏，写回在下一次绘制发生，因此不需要手动 F9，也不需要定时重刷。
实测稳态：约 99.8% 的绘制发现“我们的像素还在”直接跳过，引擎每批 tile 上传后补写一次即收敛。

描述符本身留给引擎：`TextureSrvSubstitute=1`（默认开）时插件只在引擎创建 SRV 的那一刻把资源换成
mod 的替换贴图（`srv substituted 0x原 -> 0x替换`），因此没有“插件和引擎同时写同一个描述符”的竞争，
这也是闪烁的来源被去掉的原因。

诊断开关（平时保持默认 0）：

```ini
SrvStackLog=1        ; 记录每次 SRV 创建的资源/格式/调用栈、engine view 结构、替换次数
MaterialProbe=1      ; 只读扫描：内存里哪些位置持有某张引擎贴图指针（结构分析用）
MaterialViewPatch=1  ; 实验：改写引擎 view 对象里的资源指针（实测 view 是临时对象，无效）
MaterialPatch=1      ; 实验：按资源指针扫描并改写内存（危险，默认 0）
TextureVerifyLog=1   ; 读回校验（swizzled 资源的读回未定义，仅参考）
```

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

日志：`logs/Nioh3ModLoader.log`，搜索 `mod diag:`。

## 导出包格式

F12 生成的目录（`Nioh3ModLoader_exports/Export_*`）可以直接放进 `mods`：

```text
Export_.../
  mod.ini
  selected.vb
  selected.ib
  selected.fmt
  textures/
    draw_ps_t0_space0_....dds
    ...
```

`mod.ini`：

```ini
[Mod]
Enabled = 1
match = 13584:32:0:0xVB...:0xIB...:0:6032
ps_hash = 0x3235A3E183BC0C3A
vb = selected.vb
ib = selected.ib
fmt = selected.fmt

[Texture0]
ps = t0
space = 0
ps_hash = 0x...
filename = textures/draw_ps_t0_space0_....dds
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
- 格式族要兼容（BC7 槽位仍用 BC7）；尺寸、mip、array 可以不同，加载时按 DDS 自己的属性建资源和 SRV。
- typeless 的 DDS 会用 `mod.ini` 里的具体 `format` 建 SRV。
- 换了文件名就要同步改 `mod.ini` 的 `filename`。

## 构建

```text
cmake --build build --config Release --target Nioh3ModLoader
```

## 代码结构

```text
main.cpp                       导出 DLL 入口
src\mod_loader.cpp             包扫描 / 构建 / 重载检测 / 绘制期几何替换
src	exture	exture_write.cpp  贴图写入：读回替换图、整条 mip 链写入、BC1<->BC4 重编码
src	exture	exture_override.cpp 绘制期的贴图覆盖应用（SRV 替换回调）
src\geometry\                  几何签名
src\gpu_readback.cpp           从 GPU 读回贴图
core\src\config.cpp            ini 解析
core\src\descriptor_probe.cpp  根签名 / 描述符表定位
core\src	exture\              D3D12 贴图钩子、上传缓存、内容散列、BC 转换
```

`include	exture_write.h` 持有贴图写入这一段共享的状态（目标表、mip 缓存、计数器），
两个贴图模块和 `mod_loader.cpp` 都通过它访问。
