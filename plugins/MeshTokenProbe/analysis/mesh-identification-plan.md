> **2026-11-21 已完成核心映射。** 三个当前加载的 ModelData（共 10 个部件）已交叉验证：
> `GameAsset+0x10 → ModelData+0x08` 得到模型上下文；`context+0x48` 是 IB 描述块，
> `context+0x50` 是 VB 描述块。两块首 qword 都是部件数。IB 项从 `block+8` 开始、
> 大小 `0x18`，保存 `StartIndex/IndexCount/IB`；VB 项大小 `0x28`，保存 stride、
> 三个 VB 流槽和顶点数。这些值与 draw 表中的真实 VB/IB 对逐项一致，不再依赖
> `count:stride` 猜资产。代码见 `src/mesh_asset.cpp`，自动替换接入 `src/mesh_mods.cpp`。
> 同日完成 `src/g1m_mesh.cpp`：无 ini 的 `g1m/0x<哈希>.g1m` 可直接解析并自动展开部件。
> 实测两个完整文件共 8 个部件同时上传、映射和绘制；修改文件后 F9 只重载变化的文件。
>
> **以下是原设计记录，保留用于说明探索过程；其中 GpuBufferCreate 关联方案后来被实测否定。**

# 网格识别：按资产找网格（路线 B）—— 设计与实验计划

> 目标：modder **只在文件层面按资产操作**，插件自己找到该资产对应的顶点缓冲与 draw，
> 不需要在游戏里逐个隐藏试，也不需要查 `count:stride:start`。
>
> 背景：路线 A（游戏内逐个隐藏）已实测不可行 —— 一帧 869 个 draw、356 个唯一 VB，
> 最大的一个 VB 被 161 个 draw 共用，`marker`（pass 名）全为空，没有任何现成维度
> 能把它砍到十几个。所以必须从**资产**这一侧切进去。

---

## 1. 为什么按资产是可行的

引擎的网格来自 `g1m` 资产，每个模型有一个资产哈希（例：`0xED9B4309`、`0x191382D3`）。
资产被加载时，引擎必然为它的几何创建 GPU 缓冲 —— 而 `GpuBufferCreate` 我们**已经 hook 了**。
也就是说：只要能把「资产加载」和「随后创建的缓冲」关联起来，`资产 → VB` 就成立；
再拿 VB 去 draw table 里查，就得到「资产 → draw」，不需要人眼看屏幕。

---

## 2. 现有基础（可直接复用，勿重写）

| 能力 | 位置 | 说明 |
|---|---|---|
| `GpuBufferCreate` 钩子 | `include/own_mesh.h` / `src/own_mesh.cpp` | `FnBufferCreate(device, p2, size, stride, usage, flags) -> Buffer*`；另有 `GpuBufferMapMode` / `GpuBufferUnmap` |
| `g_gfxDevice` | 同上 | 从真实调用者捕获，`GpuBufferCreate` 需要它 |
| draw 采样表 | `include/draw_table.h` | 每个 draw 的 `ib / vb0 / count / start / stride / topology / slotCount / hits` |
| 资产解析 | `src/asset_index.cpp` | `GetResIdByFileKtid(fileKtid)` → `GetResItemById(resId)` → `GameAsset+0x10` 运行对象；签名与 RVA 见该文件 |
| 资产注册钩子 | `src/asset_index.cpp` | `RegisterAssetHandler(archiveManager, assetHash, handler)` —— **已知只注册类型**，见 §5 |
| LooseFileLoader 日志 | `<游戏目录>\logs\LooseFileLoader.log` | 含 `Redirect streaming file path: … -> mods/…/0x<hash>.g1t(s)` 与 `Loaded mod asset successfully: 0x<hash> \| Type: …` |

---

## 3. 两条子路线

### B1（首选）资产对象 → GPU 缓冲：直接结构映射

**假设**：`GameAsset+0x10` 指向的运行对象里，存在指向 `Buffer*`（`GpuBufferCreate` 返回值）的字段。

**做法**
1. 在 `own_mesh.cpp` 里把所有 `GpuBufferCreate` 的返回值 + `size` + `stride` 记进一个环形表
   （现在只记了"我们的"那个；改为全记录，容量 ~8192）。
2. 对一个已知模型哈希走 `GetResIdByFileKtid` → `GetResItemById` → 取运行对象指针。
3. 在该对象 **±0x800** 范围内按 8 字节扫描环形表里的所有缓冲指针。
4. 命中即证明 B1 成立；再顺着命中的字段找到 VB/IB 对，交给 draw table 反查 draw。

**判据**：命中数 ≥ 1 且换装后该字段指向的缓冲发生变化。
**失败则转 B2。**

### B2（兜底）加载事件 → 随后创建的缓冲：时间相关

**事件源**（按可靠性排序）
1. hook 引擎的 streaming 资源加载函数（最可靠，需先定位；可参考 `asset_index.cpp` 里
   `RegisterAssetHandler` / `GetResItemById` 的定位方式，用特征码 + 调用点校验）。
2. 监听 `LooseFileLoader.log` 的新增行（最省事：定时读文件尾，或 `ReadDirectoryChangesW`）。
   匹配 `Loaded mod asset successfully: 0x<hash>` 取时间戳。

**关联**：事件后 **N 毫秒**（建议 50~500ms，可配置）内 `GpuBufferCreate` 创建的缓冲为候选；
再用 draw table 找"使用了这些 VB 的 draw"。

**风险**：多线程并发加载会把多个资产混进同一时间窗 → 需要"每次加载至少 1 个 VB、且 VB 的
size/stride 与资产类型一致"这类约束收窄。

---

## 4. 实验顺序（每一步都可独立判定成败）

| # | 实验 | 成功判据 | 失败含义 |
|---|---|---|---|
| 1 | 记录全部 `GpuBufferCreate`（指针/size/stride） | 换场景后表持续增长、无重复 | 钩子覆盖不全 → 先补 `GpuBufferMapMode` 路径 |
| 2 | 在已知模型的运行对象 ±0x800 扫缓冲指针 | 命中 ≥1 | B1 不成立 → 转 B2 |
| 3 | 换装后重复 2 | 命中字段随装备变化 | 命中的是共享池，不是模型私有几何 |
| 4 | B2：加载事件时间窗 pairing | 窗内 VB 数与模型面数大致相符 | 事件源粒度不够 → 转向 hook 加载函数 |
| 5 | 端到端：`Model=0x<hash>` → 自动替换 | 修改 `.vb` 后画面变化 | 关联链有断点，回到 2/4 |

---

## 5. 已知坑（都已实测，别重走）

- **`CreateFileW` 钩子抓不到**引擎读取 `g1ts/g1m` 的路径（钩子装上、零命中）。
- **`RegisterAssetHandler` 只注册类型**：2158 次注册里从未出现我们的资产哈希；
  LooseFileLoader 比较的 `0xAD57EBBA` 是 `StreamingTexContext` 的类型哈希。
- **资源指针不被引擎引用**：全进程扫某个纹理资源指针，只命中资源自身与插件自己的表。
- **纹理不可 Map**：DEFAULT/placed 资源一律 `E_INVALIDARG (0x80070057)`。
- **draw 无 marker**：869 行 `marker` 全空，无法按 pass 过滤。
- **无有效分组维度**：869 draw / 356 唯一 VB / 最大 VB 被 161 draw 共用；
  `slots` 只有 1 或 2 两种取值。
- `GameManager` 全局 RVA `0x4566990` 在当前版本**已失效**（落在 .data），
  资产链路要从 `archiveManager` 别的入口拿。

---

## 6. 目标交付形态（UX）

```ini
; Mesh_Mods\MyMod\MyMod.ini
[MeshMod]
Enabled=1
Model=0xED9B4309          ; ← modder 只写模型资产哈希
Textures=0xB1BAEE23,0xC671A7F1
```
```
Mesh_Mods\MyMod\
   MyMod.ini
   part0.vb / part0.ib / part0.fmt      ; 几何（沿用现有格式）
   textures\0xB1BAEE23.dds              ; 贴图（已实现，勿动）
```

插件启动/热键时：`Model` → （B1 或 B2）→ 该模型的 VB 集合 → draw table 反查 → 用 `part0` 替换。
**全程不需要 `count:stride:start`，也不需要人在游戏里指认。**

---

## 7. 参考：当前 mesh mod 的匹配机制（供对照）

`src/mesh_mods.cpp`
- `ParseMatch()`(L98) 解析 `Match=count:stride:start`
- `ConfigureMesh()`(L228) 读 `[PartN]` 的 `Match/VertexBuffer/IndexBuffer/Format`
- `ApplyMeshModReplacement()`(L~430) 按 `(count, stride, start)` 与 draw 比对
- 扫描根目录：`<游戏目录>\Mesh_Mods`（递归深度 ≤3）

路线 B 落地后，`Match=` 这一项应由插件**自动推导**，不再要求手写。
