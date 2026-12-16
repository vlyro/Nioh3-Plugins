# Nioh3ModLoader

单 draw 的 KTGL 模型/贴图替换插件。日常替换不依赖 `MeshTokenProbe`、ModelData 或 RDB。仅 F12 导出原始贴图时由插件直接读取游戏归档，无需安装 RDBExplorer 或 Python。整个流程四步：

1. **点选**：F7/F8 在当前场景最近绘制的 draw 之间切换；F5 决定批量（1 / 10 / 25 个连续 draw），
   闪烁、隐藏（F6）和导出（F12）都按这个批量走。
2. **导出**：F12 把当前批量导出到 `<游戏>/Nioh3ModLoader_exports/Export_<时间戳>/`。每个 draw 一套
   `0.vb` / `0.ib` / `0.fmt` / `0.ini` / `0_textures/`（`1.*`、`2.*` … 依次编号），贴图是原始的
   DDS，`.ini` 里记录 `GeometryKey` 和每个 `ps-tN` 的贴图属性。
3. **改模型**：把 `Export_<时间戳>` 目录用 Blender 的
   `tool/blender_3dmigoto_nioh3.py` 导入（`3DMigoto raw buffers (.vb + .ib)`，选中目录里的 `*.vb`
   可一次批量导入），编辑网格/UV 后，用同一插件的 `Nioh 3 Mod Geometry (.vb/.ib/.fmt)` 导出回
   同一个包（它会写 `meshes/<编号>.vb` 并就地更新对应 `<编号>.ini`）；需要替换贴图时用
   `Encode Object Textures (NVTT)` 或直接替换 `<编号>_textures/` 里的 DDS。
4. **加载**：把改好的包放进 `<游戏>/mods`，按 F9 重载。默认按 `GeometryKey` 匹配并替换 VB/IB，按 `ps-tN` 覆盖贴图。不要同时启用相同键的两份包。

## 安装与配置

将 DLL 和 [Nioh3ModLoader.ini](Nioh3ModLoader.ini) 放入游戏的 `plugins` 目录。不要与 `MeshTokenProbe` 同时启用，两者使用同一批 token handler。配置使用无 BOM 文本，不加行内注释。修改插件配置后重启，检查 `logs/Nioh3ModLoader.log` 中的 `config flags`；F9 只重新扫描 mod 包。

默认 `Enabled=1`、`ApplyGeometry=1`、`ApplyTextures=1`、`TextureTableRouting=1`。将 `ApplyTextures` 或 `TextureTableRouting` 设为 `0` 会停用替换 DDS 的上传与绑定，仍保留 F12 的原图追踪。

几何替换只支持 GeometryKey v4。模型装配和注销时更新绑定，不等待 GPU 内容回读。键缺失、冲突或范围不符时保留原绘制。旧 `match` 和 `hide` 不再解析；无键包需重新导出或用 F10 补齐对应的键。

日志 `geometry v4` 中，`active/configured` 是当前关联数和配置键数，`directApplied` 是实际替换次数。`hideActive` 表示隐藏目标的关联情况，`directHide` 才是实际隐藏次数。`ambiguous` 是当前无法唯一解析的配置键数，`guarded` 是累计保护拒绝次数。

## 热键

- **F2**：游戏前台切换本插件的模型替换、贴图替换和 MOD 隐藏规则。HUD 显示 `[F2 MODS ON/OFF]`，没有选中 draw 时提示 2 秒。保留选取、F6 手动隐藏和 F12 导出；切换会取消 F11 测试。F9 重载保留开关，重启默认开启，不改 INI。
- **F5**：切换批量 1 / 10 / 25 个候选 draw；闪烁、隐藏（F6）和导出（F12）都按这个批量走。
- **F6**：停止闪烁，并隐藏/恢复当前批量（隐藏时 draw 的索引数被置 0，只影响当前帧）。
- **F7 / F8**：上一个 / 下一个候选 draw，按住连发。
- **F9**：重新扫描 `mods` 并清除当前点选，未改动的 DDS 复用已有上传。
- **F10**（`CopyKeyHotkey`）：复制 HUD 显示的 `GeometryKey` 值（含 `0x`），无唯一键时不改动剪贴板。
- **F11**：仅 `FrameStats=1` 时运行或取消性能对照。
- **F12**：导出所选内容。按 PS 反射和根签名定位 SRV，沿引擎原始描述符追踪，不读替换用的临时表。

没有点选时不会导出。mip0 出现全零 tile 时，HUD 显示 `ZERO TILES (unverified)`，只提示全零事实，不据此断定原始像素缺失；普通 2D 贴图读回失败或 DDS 写入失败才显示 `INCOMPLETE`。非 2D buffer 和持续变化的小辅助纹理会跳过，不计为导出失败。只有导出前后键唯一且相同、装配代号一致、几何读回稳定时才写入键并设 `Enabled = 1`，否则留空键并设为 `0`。文件会保留用于检查，需要完整贴图时可换到近景、等待流式加载完成后重新导出。`stable texture readback` 只表示读回稳定，不代表内容完整。

### 直接导出 G1TS 与 DDS

同一次 F12 内，每个 2D 资源只做一组稳定性检查和至多一次归档匹配。多张贴图共享轮次间的 100 ms 等待，仍需连续两次快照逐字节一致，最多四次。重复绑定的 DDS 在各 draw 目录中是独立副本，可分别编辑。下一次 F12 重新读回。

日志 `batch export timing` 中 `elapsedMs` 从绑定捕获结束开始计时，包含几何校验和写盘；`unique` 是尝试读回的不同 2D 资源数（含失败），`reused` 是跨 draw 成功复制的 DDS 数，`readbackMs` 和 `archiveMs` 分别统计贴图读回与归档处理耗时。

F12 对支持的 BC 贴图执行内容匹配，不要求 GPU 出现全零块。首次建立 `package/root.rdb`、`root.rdx` 和 `.fdata` 索引时可能增加导出耗时。唯一匹配后，`originals/0x<KTID>.g1ts` 保存归档原件，每个 draw 的 `<编号>_textures/0x<KTID>.dds` 直接由原件解码，INI 指向 DDS。编辑 DDS 即可，`originals` 仅供留档，发布 MOD 时可省略。

支持已验证布局的单层 BC 流式贴图，以及 1024×1024、2 或 3 层、GPU 暴露 3 mip 的 BC5/BC7 数组。数组 DDS 保留归档全部 5 或 9 mip。日志 `DDS archive ... status=matched` 记录 KTID 和 mip 数。不同 KTID 即便像素相同也不任选；歧义、无法匹配或不支持时只保留 GPU 读回的 `draw_ps_*.dds`，不生成猜测的 G1TS。G1TS 写入失败也计入 `INCOMPLETE`。详见[归档验证记录](analysis/gpu_texture_export_handoff.md)。

批量导出结束时，HUD 优先提示 `INCOMPLETE`，其次是 `ZERO TILES (unverified)`。日志 `batch export finished` 的 `failed` 只统计 draw 写出失败，`texture-issues` 统计贴图读写失败，`unverified` 统计仍有未核实全零块的贴图数。即使全部 draw 写出成功，也应检查后两项。

## 导出包格式

F12 生成的目录（`Nioh3ModLoader_exports/Export_*`）可以直接放进 `mods`，也可以直接丢给
`tool/blender_3dmigoto_nioh3.py` 批量导入。每个 draw 一套文件，平铺、按 0 起编号：

```text
Export_.../
  originals/
    0xC671A7F1.g1ts
  0.vb
  0.ib
  0.fmt
  0.ini
  0_textures/
    0xC671A7F1.dds
    draw_ps_t5_space0_....dds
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
GeometryKey = 0x107662DF7B80332B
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

- 必须提供非零 `GeometryKey`、`vb`、`ib` 和含 `stride` 或 `vb0 stride` 的 `fmt`。
- v4 用视图对和索引区间区分共享 VB/IB 的子网格。同键多记录或同视图同区间对应多条记录时拒绝替换。详见[几何身份记录](analysis/geometry-identity.md)。
- 可添加 `HideGeometryKey`、`HideGeometryKey2` 至 `HideGeometryKey8`。只有主包本代已替换、隐藏目标唯一且仍有效才隐藏。例：

```ini
[Mod]
Enabled = 1
GeometryKey = 0x107662DF7B80332B
HideGeometryKey = 0x55103588237F4F35
vb = meshes/1.vb
ib = meshes/1.ib
fmt = meshes/1.fmt
```

- 每条 `[TextureN]` 可以带自己的 `ps_hash`；没有则用 `[Mod]` 的，用来区分同一几何的深度/阴影/主 pass。
- `format/width/height/mips/array/cube` 是导出记录。替换时按 DDS 头和实时 SRV 判断兼容性。保留格式族、颜色空间和数组层数；一层数组仍按数组绑定。不兼容的槽位保留原图。
- 覆盖 `<n>_textures/` 里的 DDS 后按 F9；改名时同步更新 `filename`。

## 材质表路由

目前限定已确认的 root 11、space 0、2/19 项布局。只在已匹配几何的 indexed draw token 内观察整表复制，首次由实际目标表和 PS 反射确认，后续匹配临时源、资源代际和视图才换源。t5 透传；t0 同时允许包主 PS。未识别的表、未覆盖的格式保留原图，不回退原地写入。复用同一张表的后续 draw 会继承材质，不支持为它们分别指定贴图。

日志 `table route` 的 `candidates` 是候选复制，`learned` 是确认的计划，`routed` 是实际换源次数，`unmatched` 包含无新表的绘制，`mismatch` 是换源后发现不一致的次数。`routed=0` 不代表性能优化成功。

## F11 性能对照

默认 `FrameStats=0`，不安装计时钩子，也不监听 F11。`FrameStats=1` 启用 DXGI Present 计时，重启生效。日志每约 5 秒输出 `Present FPS`、平均帧间隔 `meanMs`、第 99 百分位 `P99ms` 和样本数。只统计选中交换链成功的非测试 Present，不代表显示器刷新率或插帧后的帧率。未捕获交换链时不输出估算值。比较时保持场景、镜头、画质和限帧设置一致。

启用 `FrameStats=1`、`ApplyGeometry=1`、`ApplyTextures=1` 和 `TextureTableRouting=1` 后，在目标贴图已显示的固定场景按 F11。依次测 A（正常替换）、B（只保留几何和描述符追踪）、C（在 B 基础上绕过 CopyDescriptorsSimple 的来源追踪，仍记录 SRV 创建）。每组预热 2 秒再采样 10 秒，约 36 秒后恢复。失焦、再次按 F11、F9 重载或 F12 导出会取消。保持镜头和画质不变；日志 `benchmark delta` 的 A-B、B-C 和 A-C 是平均帧间隔差，单位 ms，不是独立 CPU 耗时。若未采到有效绘制或 Present 样本会中止，不输出差值。

## 构建与验证

```powershell
cmake --build build --config Release --target Nioh3ModLoaderConfigTests Nioh3ModLoader -- /p:PostBuildEventUseInBuild=false
.\build\bin\Release\Nioh3ModLoaderConfigTests.exe
```

以上命令跳过自动部署。发布时保留与 DLL 同一次构建的 MAP，便于对照诊断日志。

## 逆向记录

- [F12 贴图归档补全与逐字节复核](analysis/gpu_texture_export_handoff.md)
- [材质表路由与实测数据](analysis/texture-table-routing.md)
- [GeometryKey v4：模型装配、共享缓冲与实测](analysis/geometry-identity.md)
- [历史：KTGL 与旧包几何绑定](analysis/ktgl-geometry.md)
- [历史：贴图 token 实验](analysis/texture-token-binding-notes.md)
- [历史：资源重载和原地写入](analysis/resource-reload-overwrite.md)
