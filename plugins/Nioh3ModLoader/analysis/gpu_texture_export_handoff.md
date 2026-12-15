# Nioh3ModLoader 模型/贴图导出交接记录

> 本文件在 2026-12-02 23:40 被编码事故（PowerShell 用 ANSI 读写 UTF-8）破坏过一次，已重写为干净版本。
> 旧版逐节细节见 git 历史（HEAD 是 2026-12-02 早上的版本）。

## 0. 历史基线（2026-12-02 23:40）

| 项目 | 状态 |
|---|---|
| 模型 VB/IB 导出 | 已实机验证 |
| 模型几何回载 | 已验证：4/4 部件替换、own view 建立、画面正常 |
| PSO/SRV 材质捕获 | 已验证，0 reflection failures |
| 多 pass 贴图导出 | 已验证：选中一个 VB 会导出所有 pass 的绑定（刀鞘一次 8 张） |
| 贴图导出 mip 1-9 | 与原始逐字节一致 |
| 贴图导出 mip 0 | **可做到与原始逐字节一致**，前提见 §3 |
| 贴图回载 | 新会话可解析（`resolved 1/1`） |
| Blender 导入 | 已验证：`.fmt` 带 `element[N]`，直接导入 `selected.vb` 出模型 |

## 2026-12-15：直接导出归档原件（当前）

稳定 GPU 数据仅用于匹配及未命中时的回退，不再以全零块作为匹配前提。不同 FileKtid 或不同原件同时通过内容验证时拒绝选择。唯一命中后保留 `.fdata` 内 GT1G6600 原始字节；DDS 全部来自归档解码。数组前三层 mip 按 tile 解排，后续线性 mip 从 mip 优先重排为 DDS 的数组层优先。每层尾部为 20,480（5 mip）或 21,840（9 mip）字节。GPU 暴露的 mip 数不再限制 DDS。

使用下方回放命令及独立解码工具，231 份候选 DDS 的全部 mip 与归档解码逐字节一致，涉及 68 个原始资产，同时复核了 G1TS 原件。未覆盖不支持的格式或动态资源。以下补全阶段的历史结果不代表当前输出布局。

## 2026-12-15：F12 可选归档补全（历史）

当前 F12 由 GPU 绑定选择资源；在读回稳定后，若首层 mip0 有全零块，再查本地 `package`。单层索引以末尾 256 字节的 CRC32 筛选候选，不把校验和当作身份。校验 GT1G6600 布局、格式、尺寸和 mip 数，解压并按 1024 字节 × 64 行还原 BC 块。非分块 mip 必须全量相等且不能全部为零；分块 mip 只允许整个全零块有差异。可用候选的完整像素不一致则不补。数组支持范围见下文。不覆盖立方体、仅后续层或低级 mip 缺失、非标准布局。匹配是相对当前归档的内容验证，不是运行时资产 ID 证明；散装资源可能与归档不同。

离线回放 6 次 F12 的 410 个 DDS，58 个符合检查条件且 mip0 有全零块，共补 317 块。独立使用 `g1t_tool_v3.py` 解析归档并比较 DX10 头之后的完整数据：58/58 一致，25 个不同资产。`0x6D9178EF` 的 mip0、mip1 同时全零，分别补 8 和 2 块；`0xC671A7F1` 的两份导出各补 30 块。此结果不代表其他 352 个文件已验证。

构建 `Nioh3ModLoaderArchiveCheck` 后执行（输出目录必须不存在，置于输入目录外）：

```text
build/bin/Release/Nioh3ModLoaderArchiveCheck.exe <游戏>/package <历史导出目录> <新目录> | python -B plugins/Nioh3ModLoader/analysis/tools/verify_archive_replay.py <g1t_tool_v3.py所在目录> <游戏>/package <新目录> --log -
```

### 实机 Export_20261215_152539 与 BC5 三层数组

10 个 draw，93 个 DDS，首版补全 38 个（28 个不同资产，共 655 块），通过 `verify_archive_replay.py <工具目录> <package> <导出目录> --log <运行日志>` 逐字节复核。唯一报告全零块但未补全的是 9/t4。归档 `0x1B1DEA2C` 有 9 mip，GPU 仅暴露前 3 mip，不能用 DDS 文件尾查找归档。新增专用索引以归档第 60 块（从 0 开始，层 0 的 mip2）筛选候选，逐块转换为 DDS 的层优先排列，要求三层 mip1、mip2 的全部 15 块一致，mip0 非零块不可冲突。离线补回 48 块，保留 DDS 头并独立核对三层的前 3 mip，4,128,768 字节全部一致。未使用日志时，原验证脚本的尾部查找不适用于这种截短数组。

### 实机 Export_20261215_153416 与双层数组

25 个 draw、251 个 DDS，首批 51 个匹配文件与归档逐字节一致（40 个资产，1,048 块）。另有 3 次读回在四次快照间变化，未写出。两份未验证数组在离线回放中分别补回 40 块（BC7 `0xAE24BA87`）和 6 块（BC5 `0x4D224EA7`）。当前数组规则：1024×1024、2 或 3 层、归档 5 或 9 mip、GPU 3 mip。用首层 mip2 索引，要求所有层 mip2 非空且一致，mip0、mip1 只允许整块全零差异。

收尾移除了着色采样探针、layout=2 的额外 CopyTiles、驻留统计钩子和逐 mip 调试日志。保留原始 SRV 追踪、上传缓存、稳定性检查及标准布局的 CopyTiles 回退。批次按读写失败、未验证全零块的顺序提示。以下第 1 至 9 节保留早期实验结果，旧日志和操作步骤不代表当前接口。

## 1. mip0 缺块：根因与判据（2026-12-02 17:34–18:23）

**结论：读回路径没有 bug。** 缺块是引擎没有映射那些 64KB tile，而 D3D12 规定未映射 tile 读出为 0。

判据（同一张 `0xC671A7F1`，2048²、BC7、10 mip、mip0 共 64 个 64KB tile、整卡 tile 预算 86）：

```text
mip0 64 + mip1 16 + mip2 4 + mip3 1 + packed mip tail 1 = 86
mapped-tiles = 51 = 29 + 22，22 = 16 + 4 + 1 + 1
=> mip1-9 全部已映射，mip0 只有 29 个；64 - 29 = 35 = 导出中的全零 tile 数
```

- 29 个已映射 tile 与原始资产**逐字节一致**，0 个冲突 —— 若是驱动丢块，不可能这么整齐
- 同一机位连导三次结果完全相同；转 180° 再导，`mapped-mip0-tiles` 不变
- 缺块数随会话变（29/35、21/43、0/64），每次都满足 `缺块 = 64 - mapped-mip0-tiles`

**定性实验（GPU 采样探针，§4）**：用 Pixel Shader 把 mip0 渲染一遍再回读 —— 这是游戏自己着色用的通路。
结果与拷贝读回**完全一致**（`copy-zero-but-sampled=0`），对照组（拷贝 16/16 有数据的贴图）探针也看到 16/16。
所以"读回丢失"的说法被实验否证。

**因此不要再去改 `CopyTextureRegion` / `CopyTiles` / swizzle 判定**，它们本来就是对的。

## 2. 已排除的解释

- 不是快照/竞态：同机位连导三次逐 tile 相同
- 不是"多转角度就能补"：转 180° 后映射数不变
- 不是上传缓存没生效：`cached-bytes` 接近整张纹理，覆盖数与映射数一致
- 不是画质设置：`MODEL_TEX_QUAL` 为 STANDARD / HIGH 两种情况都能拿到 64/64（该设置已还原为原值）

## 3. 完整导出的操作办法（已实机验证两次）

判据只有一个：日志里 `texture upload stats ... mapped-mip0-tiles=64`（整卡预算 86）。

```bash
python plugins/Nioh3ModLoader/analysis/tools/compare_dds_tiles.py \
  .tmp_textures/original_c671_rdb/0xC671A7F1.TEX0.bc7.dds \
  "<导出目录>/textures/0xC671A7F1.dds"
```

输出 `RESULT: every mip is byte identical to the reference.`（退出码 0）即通过。

**已验证能得到 64/64 的做法**：停在大厅主菜单（`CONTINUE / LOAD GAME / SYSTEM` 那一屏，角色以近景 LOD0
站着），等 3–5 秒让流式加载跟上，再触发导出。角色在场景里只有约 150 px 时引擎只采样 mip2–9，mip0 基本不驻留。

HUD 现在会直接显示覆盖率：`tex 0x........  N/64 tiles  OK` 或 `INCOMPLETE: k unmapped`，
20 秒内的结果不标 `(old)`。

## 4. 当时的诊断工具（采样探针已移除）

- `GpuReadback::ProbeMip0Tiles`（`gpu_readback.cpp`）：采样探针。日志
  `texture sample probe ... both-zero= copy-zero-but-sampled= sampled-zero-but-copy= both-data= losses=[...]`；
  出现 `READBACK LOSS CONFIRMED` 才是真丢块；`SAMPLE PROBE SUSPECT` 表示探针自身失效。
  **注意**：探针 shader 里必须写 `uv = (floor(svpos.xy) + 0.5) / size`；写成 `(svpos.xy + 0.5)` 会整体偏移
  一个 texel，把相邻 tile 采进空 tile，虚报丢块（本轮踩过）。
- `analysis/tools/compare_dds_tiles.py`：逐 mip / 逐 64KB tile 对照，输出
  `=` 一致 / `X` 冲突 / `-` 原版有数据而导出空 / `+` 多余，`--json` 可机读，有缺失时退出码 1。
- `texture tiled read probe ... tiled=64` 那条用 `CopyTiles(FLAG_NONE)` 读 layout=2 资源，属未定义行为，
  **不能当证据**。

## 5. 多 pass 材质捕获

draw 表的 row 只按几何做 key（不含 PSO），同一段顶点每帧会被深度预pass / 阴影 / 主 pass 各画一次。
选中导出原来用 `RequestDrawTextureCapture`（`collectVariants=false`），只收第一个 PSO 的绑定 ——
这是"一个部件只导出一张贴图"的真正原因。改成 `collectVariants=true` 后，一次导出的刀鞘：

| register | 格式 | 尺寸 | 判断 |
|---|---|---|---|
| t0 | BC7 sRGB | 1024x1024 | 基础色 |
| t1 | BC7 linear | 1024x1024 | 法线 |
| t2 | BC4_UNORM | 1024x1024 | 单通道（金属度/粗糙度/AO） |
| t3 | BC1 linear | 1024x1024 | 遮罩 |
| t4 | RGBA32F | 1x1 | 常量 |
| t16 | RGBA32F | 2x1 | LUT |
| t17 | BC6H_UF16 | 512x512 x9 | 全局光照 |
| t18 | BC7 | 512x512 x12 | 全局光照 |
| t5 | buffer 3.6MB | - | 参数 buffer，不是贴图 |

`t17`/`t18` 在同一会话里对刀身和刀鞘是**同一个 resource 指针**，属于全局资源，不是装备材质。
paint.net 打不开它们是因为同时是 texture array 且 t17 是 BC6H；Blender 能看。

## 6. 导出文件去重

旧命名把 `descriptorIndex` 写进文件名，而同一个 `ID3D12Resource` 会被多个 descriptor / register 绑定，
于是同一张贴图按绑定次数重复导出：51 个绑定写成 **50 个文件**。

现在按 resource 决定唯一文件名：

- `textures/draw_ps_t<N>_space<S>_<resource>.dds`，不带 descriptor
- 只要该 resource 任一次绑定有 `assetHash` 就用 `0x<hash>.dds`（与发现顺序无关）
- `draw_textures.ini` 里所有绑定条目指向同一个文件
- 日志 `draw texture export N file(s) for M binding(s), K unique resource(s)`

实测：51 binding → 16 个文件 / 17 unique resource，16 个文件两两 MD5 不同。
体积相同但内容不同的（两张 2048² BC7、三张 174908 字节）是不同资源，属正常。

## 7. `.fmt` 与 Blender 导入

`.fmt` 现在除了 `stride` / 索引 `format`，还写出该 draw 所用 PSO 的 `element[N]` 输入布局。
`blender_3dmigoto.py` 的 **Import 3DMigoto Raw Buffers** 选 `selected.vb` 即可出模型。

三个必须记住的坑：

1. **字段顺序固定**（`InputLayoutElement.from_file`，`blender_3dmigoto.py:189-203`）：
   `Format -> InputSlot -> AlignedByteOffset -> InputSlotClass -> InstanceDataStepRate`，后两个**必填**
2. `InputSlotClass` 要写 `per-vertex` / `per-instance`（小写连字符，不是 `PER_VERTEX_DATA`）
3. 布局存储必须按元素内容去重 + `PSO -> 布局下标` 映射：一个会话创建上万条 PSO，
   用 4096 条定长数组会填满（日志 `layouts recorded=4096`）并丢掉目标 PSO 的布局

查不到布局时只写 `stride`/`format`，并打印
`no recorded input layout for pso=0x... (layouts recorded=N, elements for this pso=M, ps layout known)`。

刀鞘这条 PSO 的输入签名只有 `POSITION` + `TEXCOORD0`（stride 32，只用 0..12 和 20..24 字节），
所以 Blender 里**没有顶点法线** —— 法线在 `t1` 贴图里。

`Cannot determine vertex buffer index from filename ... selected.vb, assuming 0` 是良性警告：
脚本靠 `.vb0` 后缀推断流序号，单顶点流按 0 处理即可。

## 8. `runtime texture link`

新会话正常：`runtime texture links resolved 1/1`，`asset 0xC671A7F1 -> resource=0x...`，
`texture replace ... 10 subresources, mip 0 readback ok`。
之前 15:22 会话的 77 次 `0/1` 是长会话退化，不是常量错误（CE 也确认旧扫描假设的结构在 2.0.2.0 已不存在）。
**不要改 `kRuntimeTextureLinkVtableRva`。**

## 9. 后续实现原则

- 以真实 GPU/Shader 绑定、上传来源和顶点区间为数据来源，不以 RDB/G1M/G1T 为必要条件。
- 先证明来源覆盖和像素正确，再宣称修复；不要用快照稳定、导出文件存在或上传成功代替内容验收。
- 对不确定来源、旧资源复用、缺失 mip 和无法映射的 SRV，明确报告，不要静默生成貌似可用的 Mod。
- 不修改 `LooseFileLoader`、`AppearanceRefreshHotkey`，不恢复旧的整 VB 匹配。
- 当时的 `mapped-mip0-tiles` 仅反映 GPU 驻留，不能判断归档补全后的内容是否正确。
- **不要用 PowerShell 的 `Get-Content`/`Set-Content` 改本文件**（会用 ANSI 编解码把中文写坏）；
  用编辑器或 `[System.IO.File]::ReadAllText/WriteAllText` 显式指定 UTF-8。
