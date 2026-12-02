# Nioh3ModLoader

基于 `MeshTokenProbe` 的 KTGL token Hook，实现模型/贴图导出和 Mod 包热加载。新导出以真实 GPU VB/IB、FMT、DDS 和 draw 绑定信息为主，不要求 G1M/G1T 文件；完整 G1M/G1T 加载仅用于兼容旧 Mod 包。
不要同时启用 `MeshTokenProbe`，两个插件会 Hook 同一批图形函数。

## 安装与热键

构建目标为 `Nioh3ModLoader`。DLL 会由现有的 CMake  post-build 规则复制到：

```text
E:\SteamLibrary\steamapps\common\Nioh3\plugins\Nioh3ModLoader.dll
```

把 `Nioh3ModLoader.ini` 也放到该 `plugins` 目录。游戏正在运行或 DLL 被手工注入时，Windows 会锁定已加载的 DLL；若 post-build 复制失败，关闭游戏后重新构建即可。

- **F4**：切换单 VB / G1M 点选模式，默认单 VB。
- **F5**：切换批量模式：1 / 10 / 25 个候选 VB/draw（G1M 模式下为候选模型）。
- **F7 / F8**：上一个 / 下一个候选 VB/draw；按住每秒自动切换一次，切换时自动隐藏/展示用于定位。
- **F6**：停止闪烁并手动隐藏 / 恢复当前批量。
- **F9**：重新扫描 `mods`，上传新增或修改的模型/贴图，并清空点选状态。
- **F12**：有点选时导出当前 VB/draw；没有点选时导出 `ExportModels` / `ExportTextures` 中指定、且已在当前场景加载的资产。

```ini
[Nioh3ModLoader]
Enabled=1
Hotkey=F9
ExportHotkey=F12
ExportModels=0xED9B4309
ExportTextures=0xC671A7F1
DumpIntervalSec=0
LogMarkers=0
```

日志位于 `logs/Nioh3ModLoader.log`。正常随游戏启动加载插件；启动后手工注入会错过部分资产注册信息。

## 点选模型、隐藏与导出

先让目标模型出现在画面中，再按 F8 逐个切换最近 2 秒内实际绘制的 VB/draw；F7 反向切换，历史 draw 不会进入候选。切换时会自动隐藏 600ms、展示 350ms，循环两轮后恢复可见，便于直接看到目标在画面上闪烁。信息层会显示 FLASH、当前序号/候选总数、实际批量、row、count/start/stride、关联 G1M 和实际跳过 draw 的 `skip` 计数，窗口本身不拦截鼠标输入。

按 F4 可在单 VB 与 G1M 模式间切换。默认单 VB 只处理当前 draw；G1M 模式会整组隐藏能关联 ModelData 的模型，无法关联时仍退回单 draw。按 F5 可在 1 / 10 / 25 个候选为一组之间切换，批量表示候选列表中的相邻项，不表示世界坐标中的相邻模型。按 F6 会停止闪烁并手动隐藏或恢复当前批量。

选中后按 F12 导出当前 draw；能关联 ModelData 且使用 G1M 点选模式时，导出整个模型及其实际绑定贴图。目录示例：

```text
Nioh3ModLoader_exports/Export_时间/
├── mod.ini
├── selected.fmt
├── selected.vb
├── selected.ib
├── draw_textures.ini
└── textures/
    ├── 0xC671A7F1.dds
    └── draw_ps_t...dds
```

新单 draw 导出不再用计数猜测身份，而是写入：

```ini
match = 索引数:stride:起始索引:0x<VB区间签名>:0x<IB签名>:首顶点:顶点数
```

加载时先回读 IB，计算实际最小/最大顶点索引，再只验证这段 VB 和原始 IB 范围。`count/stride/start` 只用于候选预筛，签名、首顶点和顶点数都一致才允许修改 VB、IB 或 draw。动态池中其它顶点或其它模型的数据变化不再影响匹配；导出会跨帧复读，区间稳定才默认 `Enabled=1`，真正变化的顶点区间会保留文件但默认禁用并记录原因。

旧五段 `match` 继续按完整 VB 视图验证，旧三段 `match` 仍保留宽松匹配行为，均只用于兼容。F9 会清除验证结果并重新匹配。若多个 draw 的实际顶点区间和 IB 都完全相同，仅凭几何内容仍无法区分它们；需要资产级身份时可使用兼容的 `model + part`。

每次 F12 都会从该 draw 的 Pixel Shader 实际 SRV 绑定确定贴图及资产 hash，而不是遍历整张描述符表猜测材质。插件在设备创建时跟踪 Root Signature 和 PSO，使用 DXC/DXIL reflection（游戏自带 `dxcompiler.dll`）或 D3D12/D3D11 reflection，将 `tN/spaceN` 映射到准确的 root parameter 和 descriptor offset。整模型会收集所有部件，并按不同 PSO 去重采集各个渲染 pass（最多 8 个，250ms 稳定窗口），不是只取代表 draw。无法取得 PSO 或 reflection 时明确记录原因，不退回全表导出。

能反查到资产 hash 的贴图写为 `textures/0x<hash>.dds`，并自动加入 `mod.ini`。未知 hash 的贴图保留 `draw_ps_t...dds` 文件名及 root/descriptor/t寄存器元数据，需补充 `asset = 0x<hash>` 才能成为定向贴图替换。`draw_textures.ini` 也包含实际导出的资源声明，扫描 Mod 时会读取它。`complete=0` 表示未映射范围或超出 64 项的动态数组等不完整情况，不会把剩余描述符当作材质补齐。

单张失效资源会单独跳过，不再中断整个导出包；当前场景无法解析的 hash 会在完成日志中逐项列出。GPU 回读时，带 alpha 的格式写为 `DDS_ALPHA_MODE_STRAIGHT`，保留原始 RGB、透明通道和全部 mip，不把图集空白区或 alpha 为 0 的区域误改成白色。`draw_textures.ini` 记录 `model_part`、PSO、root/descriptor/t寄存器以及 shader 提供的 `resource_name`（如果存在）。

点选导出目前只支持单顶点流的索引绘制。已关联模型的导出最多等待 10 秒收集异步就绪资产；实际 SRV 捕获优先，关联纹理清单用于补充未覆盖资源，不是新单 draw 身份匹配的依赖。导出期间暂停应用其它贴图替换，避免 GPU 读写互相阻塞，完成后恢复正常 Mod 工作。需要逐 work item 的诊断时，可在 `[Nioh3ModLoader]` 中设置 `ExportDiagnostics=1`。

## 1. 导出模型、贴图和配置

在 INI 中填写资产 hash，进入已经加载这些资产的场景后按 F12。每次导出创建一个独立目录：

```text
Nioh3ModLoader_exports/Export_时间/
├── mod.ini
├── meshes/
│   └── 0xED9B4309/
│       ├── 0.fmt
│       ├── 0.vb
│       ├── 0.ib
│       └── ...
└── textures/
    └── 0xC671A7F1.dds
```

- VB/IB 通过 D3D12 回读真实 GPU 数据，并保留原顶点 stride、索引格式和 submesh 范围。
- DDS 使用 DX10 头，保留所有 mip、数组层/立方体面以及 SRGB 格式；移除 GPU RowPitch 填充。
- `mod.ini` 已包含全部资源声明。把整个 `Export_时间` 目录复制到游戏的 `mods` 下，再按 F9 即可重新加载。
- `.fmt` 含重载所需的 `stride` 和索引 `format`，**另外写出该 draw 所用 PSO 的 `element[N]` 输入布局**（语义名、格式、slot、偏移），因此 Blender 的 3DMigoto 插件可以直接导入 `.vb`。布局取自 `CreateGraphicsPipelineState` 的 `D3D12_INPUT_ELEMENT_DESC`，按元素内容去重后以 PSO→布局 映射保存（同一会话可能创建上万条 PSO，定长数组会被填满并丢掉后面的条目）。查不到布局时只写 `stride`/`format`，并在日志里给出 `layouts recorded=` / `elements for this pso=` 便于定位。

目前自动替换只支持**单顶点流**部件，多流部件会记录原因并跳过。共享 VB/IB 的保护只考虑最近仍活动的 draw；真实活动共享仍会跳过，避免影响同缓冲区的其它模型。导出的是几何缓冲，不包含完整 G1M 的材质、骨骼、布料和物理配置。

## 2. 加载 Mod 包

扫描游戏 `mods` 目录，递归深度最多三层。支持三类来源：

### 完整容器

```text
mods/MyMod/0xED9B4309.g1m
mods/MyMod/g1m/0x191382D3.g1m
mods/MyMod/0xC671A7F1.g1t
mods/MyMod/g1t/0xB1BAEE23.g1ts
```

完整 G1M/G1T/G1TS 不需要 INI，可直接放在 mod 包根目录，也可继续使用 `g1m/`、`g1t/` 子目录。G1T/G1TS 的限制与 `MeshTokenProbe` 相同：目前只接受单纹理、单层 2D BC 图像。

### 原生缓冲配置

```text
mods/MyMod/MyMod.ini
mods/MyMod/mesh/0.fmt
mods/MyMod/mesh/0.vb
mods/MyMod/mesh/0.ib
mods/MyMod/textures/0xC671A7F1.dds
```

```ini
[MeshMod]
Enabled=1
Model=0xED9B4309
Parts=0
Textures=0xC671A7F1

[Part0]
Submesh=0
```

新导出使用七段 `Match=索引数:stride:起始索引:0x<VB区间签名>:0x<IB签名>:首顶点:顶点数`，加载端根据实际 IB 验证该区间。旧五段完整 VB 签名与旧三段 `Match` 仅保留兼容；资产定位可继续使用 `Model` 和 `Submesh`。

### 3DMigoto 风格配置

解析器保留同一节内重复的 `vb0` / `ib`，资源名不区分大小写，支持 `handling=skip`、`match_first_index`、`drawindexed=auto`、`part` / `submesh`，以及五段完整 VB 签名和七段顶点区间签名 `match`。

```ini
[MeshMod]
Enabled=1

[TextureOverrideExample]
model = 0xED9B4309
part = 0
vb0 = ResourcePart0_VB
ib = ResourcePart0_IB
drawindexed = auto
part = 1
vb0 = ResourcePart1_VB
ib = ResourcePart1_IB
drawindexed = auto

[ResourcePart0_VB]
type = Buffer
stride = 56
filename = meshes\0.vb

[ResourcePart0_IB]
type = Buffer
format = DXGI_FORMAT_R16_UINT
filename = meshes\0.ib

[ResourcePart1_VB]
type = Buffer
stride = 56
filename = meshes\1.vb

[ResourcePart1_IB]
type = Buffer
format = DXGI_FORMAT_R16_UINT
filename = meshes\1.ib

[ResourceDiffuse]
asset = 0xC671A7F1
filename = textures\0xC671A7F1.dds
```

每个 `part` 放在对应的 VB/IB 组之前；未写时按 0、1、2……递增。未提供 `.fmt` 路径时，从 VB 文件名推导同目录同名 `.fmt`。

**旧 3DMigoto Mod 不能直接当成《仁王3》Mod 使用：**

- `hash = efab2225` 在旧 Mod 中通常是 draw hash，不是《仁王3》资产 hash。请增加或改为 `model = 0x<仁王3模型资产>`。
- `ps-t0`、`ps-t1` 等槽位不会自动转换成《仁王3》的纹理资产。每个要替换的纹理 Resource 必须写 `asset = 0x<仁王3纹理资产>`。
- 因此参考忍者弓 INI 可以解析出 6 条网格规则，但其中 8 张旧纹理在未补 `asset` 前会被明确跳过。
- 顶点 stride 必须与原 submesh 一致。完整材质和 shader 槽位映射不属于当前的兼容范围。

`handling=skip` 与 VB/IB 同用时表示用自定义几何替换原绘制；没有 VB/IB 时生成隐藏规则。隐藏规则要求 `model`/`part`，或者 `match`。带内容签名的隐藏规则同样必须先通过 VB/IB 回读验证，不能只凭计数隐藏。

## 构建与测试

当前测试只构建 `Nioh3ModLoader` 和它的配置测试，不生成 `MeshTokenProbe.dll`，避免与旧探针同时加载。

```bash
cmake -S . -B build
cmake --build build --config Release --target Nioh3ModLoaderConfigTests Nioh3ModLoader -- -m:4 -v:m
./build/bin/Release/Nioh3ModLoaderConfigTests.exe
```

测试程序也可以检查实际 INI：

```bash
./build/bin/Release/Nioh3ModLoaderConfigTests.exe "path/to/mod.ini"
```

新插件通过 CMake 复用 `MeshTokenProbe` 的 token、缓冲区和资产管理模块；`Nioh3ModLoader` 增加点选/导出、PSO/Root Signature 与 DXC/DXIL 精确 SRV 映射、顶点区间签名验证、GPU 回读、DDS 写出和配置生成。
