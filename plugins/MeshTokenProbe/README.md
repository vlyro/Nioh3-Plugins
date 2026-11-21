# MeshTokenProbe

KTGL **token 层**的网格探针。用来回答一个问题：

> 屏幕上这件衣服（或这个 Boss）到底是哪一条 draw？它用哪个顶点缓冲、多少个索引？

拿到答案之后，才谈得上替换网格。这也正是 3DMigoto 的 hunting 流程——只是这里挂在 token 上，不是 `DrawIndexed` 上。

## 为什么要挂在 token 层

这个引擎的主线程**不调 D3D12**。它把每一次绘制写成 token，再由单线程 `SynergisticDispatcherTask` 重放成 D3D12 调用。token 和 D3D11 的调用一一对应：

| token | 处理器 | 等价 D3D11 |
|---|---|---|
| `3C` | `SynTokSetVertexBufferTracked` | `IASetVertexBuffers` |
| `3D` | `SynTokSetIndexBuffer` | `IASetIndexBuffer` |
| `6A` | `SynTokDrawIndexed` | `DrawIndexedInstanced` |
| `69` | `SynTokDraw` | `DrawInstanced` |

所以"这条 draw 用哪个 VB/IB、多少索引"在**绘制 token 本身**就能读出来：绑定信息已经在上下文里，计数就在 payload 里。不需要去 D3D12 vtable 上反推。

## 它做两件事

### 1. 探针（默认开着）

把每一条 draw 聚合成一行：

```
kind(6A/69) | 命中次数 | 索引数 | 起始索引 | stride | 偏移 | 顶点流数 | 标记名 | IB | VB0 | VB1 | VB2
```

每 `DumpIntervalSec` 秒（或按 `Hotkey`）导出：

- 日志：`logs/MeshTokenProbe.log`
- 表格：`logs/MeshTokenProbe_draws.csv`

**怎么看这张表**

- `count` 相同、`stride` 相同的一批行，通常属于同一个部件的不同 pass（GBuffer / 阴影 / 深度）
- 角色的主顶点流 stride 一般是 32~48；毛发/布料可能有额外的流
- `marker` 告诉你这条 draw 属于哪个渲染阶段，先按 marker 收窄范围
- 换一件衣服再看表，`count`/`stride` 跟着变的那几行就是那件衣服

### 2. Skip 排查

配一条规则，命中的 draw 在**当帧**被跳过：

```ini
SkipEnabled=1
Skip=1234:32
```

然后进游戏看少了什么。

- 少了 → 就是它
- 没变 → 不是；换下一个

token 流每帧重新录制，所以 Skip 只是当帧生效，不会永久改坏任何状态。这比改文件重启游戏快两个数量级。

## 为什么只写计数，不改缓冲

改 `count` 是安全的：它只是让 `DrawIndexedInstanced` 少画几个索引。

而**换 VB/IB 需要先有自己的缓冲**——那是下一步（见 `analysis/ktgl-token-mesh.md` 第 5 节）。在没有自己缓冲的情况下写 buffer 指针，只会让 GPU 读到未初始化内存。

## 配置

见 `MeshTokenProbe.ini`。关键项：

| 键 | 默认 | 说明 |
|---|---|---|
| `Enabled` | 1 | 0 = 完全不安装 |
| `Hotkey` | F9 | 立即导出一次 |
| `DumpIntervalSec` | 10 | 自动导出间隔，0 = 只手动 |
| `ProbeIndexed` | 1 | 采样 token 6A（角色/衣服走这条）|
| `ProbeNonIndexed` | 0 | 采样 token 69 |
| `SkipEnabled` / `Skip` | 0 / 空 | 当帧跳过规则 |

## 错误处理

所有入口和所有读游戏内存的地方都用 `try/catch(...)` 包住：

```cpp
try {
    // 读 game 内存 / payload / 写表
} catch (...) {
    // 不能让重放线程因为一条畸形 token 挂掉
}
```

**但这只有在 `/EHa` 下才成立。** MSVC 默认 `/EHsc` 时，`catch (...)` 只捕获 C++ 异常，访问违例是 SEH 异常，会直接穿透把游戏干掉。所以本插件的 `CMakeLists.txt` 单独加了：

```cmake
target_compile_options(${PROJECT_NAME} PRIVATE /EHa)
```

作用域只在这个 target，不影响其它插件。**删掉这一行，所有 `catch (...)` 就只剩下捕获 `std::bad_alloc` 的作用了。**

热路径的开销控制：`try` 放在"每条 draw 一次"的粒度上（`RecordDraw` 里一个、hook 里一个），不是每个字段一个。字段读取用 `Field<T>()` 裸解引用，靠外层的 `catch` 兜底——这样每条 draw 只有一个 EH 帧，而不是十几个。

## 函数定位：特征码优先

每个 token 处理函数按三级顺序定位：

| 优先级 | 来源 | 可靠性 |
|---|---|---|
| 1 | **ini 里的特征码** (`Sig6A` / `Sig69` / `SigA0..A4`) | 最高，跨版本 |
| 2 | `KtglTokenHandlerTable[opcode]` | 高，跨 handler 移位 |
| 3 | 代码里的 RVA | 只对抓取时那个版本 |

**特征码是自动生成的**：首次运行成功后，插件把每个处理函数前 24 字节抓成 IDA 风格特征串（`call`/`jmp`/`jcc` 后面 4 字节的 rel32 自动通配成 `?`），校验唯一后写回 ini。下次启动就从第 1 级开始。

游戏更新后如果旧特征码失效（匹配数不是 1），插件会打一行日志并自动回退到第 2 级，不会崩。想重新生成，删掉 ini 里对应的 `Sig*` 键即可。

## 纹理热替换

1. 在 `MeshTokenProbe.ini` 的 `TextureHashes` 中填入资产哈希，例如 `0xC671A7F1`。
2. 把同哈希的 DDS 放到 `plugins/MeshTokenProbe_textures/0xC671A7F1.dds`。
3. 按 F9。插件会重新解析当前资源，并写入所有 mip 和数组层。

同布局时直接写入原资源。宽、高、mip 数、数组层数或格式族发生变化时，插件会创建匹配的
新 `ID3D12Resource`，上传并验证后替换资产对象中的资源槽；旧资源不会立即释放。
资源的 TYPELESS 格式可与 DDS 的对应 UNORM/SRGB 格式匹配。支持 DX10 DDS，以及
DXT1/DXT3/DXT5/ATI1/ATI2（BC4U/BC5U）等 legacy 压缩格式。

写入使用独立 DIRECT 队列、上传缓冲和 fence；完成后回读 mip 0 并与 DDS 逐字节比较。
日志出现 `mip 0 readback ok` 才表示 GPU 写入已验证。流式加载可能更换资源，因此每次 F9
都会重新取当前资源，而不是缓存旧地址。可用 `g1t_tool_v3.py export <g1t/g1ts> <目录>`
导出 DDS，再将目标文件重命名为 `0x<哈希>.dds`。

## Mesh_Mods 多包加载（F9）

不依赖 LooseFileLoader，也没有后台自动重载。把多个 mod 包放在游戏的 `Mesh_Mods` 下，
扫描目录深度最多三层：

```text
Mesh_Mods/MyMod/MyMod.ini
Mesh_Mods/MyMod/mesh/0.fmt
Mesh_Mods/MyMod/mesh/0.vb
Mesh_Mods/MyMod/mesh/0.ib
Mesh_Mods/MyMod/textures/0x1F3C526E.dds
```

配置示例：

```ini
[MeshMod]
Enabled=1
Parts=0,1
Textures=0x1F3C526E,0x27A9BBB6

[Part0]
Match=45711:56

[Part1]
Match=3312:52
Format=mesh/1.fmt
VertexBuffer=mesh/1.vb
IndexBuffer=mesh/1.ib
```

`Match=原索引数:原stride[:原起始]` 是旧的调试匹配方式；同索引数和 stride 的无关部件也会命中，
不能作为可靠的资产身份。推荐使用 `Model` 自动定位：

```ini
[MeshMod]
Enabled=1
Model=0xED9B4309
Parts=2

[Part2]
; Submesh=2 可省略；默认使用 Part 后面的编号。
; 默认读取 mesh/2.fmt、mesh/2.vb、mesh/2.ib，不写 Match。
```

`Model` 模式通过引擎资产索引取得 `ModelData`，再读取它的 VB/IB 描述块。插件按资产和
submesh 序号取得原始 VB、IB、StartIndex、IndexCount 和 stride，不要求手工查 draw。
`Format/VertexBuffer/IndexBuffer` 仍可覆盖默认文件路径。`.fmt` 至少提供 `stride` 和
`format: DXGI_FORMAT_R16_UINT/R32_UINT`，新 stride 必须与原部件一致。
未填写 `Textures` 时会自动扫描包内 `textures/*.dds`，文件名必须是 `0x<哈希>.dds`。

按 F9 会重新扫描所有包、上传新增或变化的 mesh，并处理包内纹理。每个部件都有独立的
VB/IB 和 KTGL 视图；日志中的 `candidates/matched/draws/vb/ib` 可用于确认实际命中。
移除包后按 F9 会停用其 mesh 替换。

## 限制

- `Model` 自动绑定目前只接管单顶点流部件；多流部件会跳过。若原 VB/IB 还被其他绘制范围使用，插件会拒绝自动绑定，避免误替换。该保护依赖当前 draw 表，不能证明所有未出现过的共享情况。
- 目前仍读取导出的 `.fmt/.vb/.ib`；`Model` 解决的是资产定位，不代表已经实现直接解析整个 `.g1m`。
- 只采样**索引/非索引绘制**，不采样 `ExecuteIndirect` / `DispatchMesh`。角色不走那两条。
- 标记只记录"最近一次设置的 marker"，没有做嵌套栈。同一个 marker 下多个 pass 会混在一起——对 hunting 够用。
- **这个版本 marker 全为 0**（A0..A4 计数都是 0），说明 release 版没有启用 token 标记通道。要做 pass 归属，得改成 hook D3D12 的 `BeginEvent`。
- 采样本表只有一个写者（重放线程），后台线程只读已发布的条目；并发时命中计数可能是近似值，不影响定位。

## 文件

```
MeshTokenProbe/
├── CMakeLists.txt
├── MeshTokenProbe.ini
├── main.cpp
├── README.md
└── analysis/
    └── ktgl-token-mesh.md     token 布局、上下文字段、替换方案
```
