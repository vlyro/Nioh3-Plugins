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
