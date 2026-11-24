# Nioh 3 纹理热替换 —— 调查记录与交接（2026-11-19，2026-11-23 更新）

> 目标：不重启游戏，按热键把改好的贴图写进已加载的纹理（对应 Nioh 2 那种 3DMigoto `t0/t1/...` 设计）。
> 最终状态：`0xC671A7F1` 的衣服画面已由用户确认与 LooseFileLoader 一致。最终映射使用 §15 的
> `GameAsset → 运行时链接 → Tex`，不是 §12–14 的旧资源池链。上传队列 Release 导致的卡死已定位并修复；
> 冷启动首次上传、重复 F9、四张批量热写均通过。中间章节保留为排错历史，不能单独当作最终实现说明。
> 本文档记录已验证事实、已排除路径、上一轮代码的问题，以及后续突破（见 §7）。

---

## 1. 结论摘要

| 能力 | 状态 |
|---|---|
| 网格替换（自有 VB/IB + F9 热重载） | ✅ 可用 |
| 纹理清单（宽/高/格式/mips/堆类型，3200+ 条，含 committed/placed/reserved） | ✅ 可用，但旧记录可能在地址复用后过时 |
| 资产哈希 → 引擎对象（`GetResIdByFileKtid` → `GetResItemById` → `GameAsset+0x10`） | ✅ 可用 |
| 内容哈希（上传字节 → FNV-1a） | ⚠️ 算法正确（g1ts 与 DDS 哈希一致），但**只覆盖到 4~18 张无关纹理** |
| **哈希 → 实际渲染纹理** | ✅ 有有效链接和 `Tex*` 时可用；画面与 LFL 一致（§15）。没有运行时纹理时安全跳过 |
| 描述符/抓帧资源核对 | ✅ 已用 API Inspector 和实际 draw 绑定交叉核对；UID 不等于进程地址 |
| GPU 热写与连续 F9 | ✅ 复用专用 DIRECT 上传队列；已通过冷启动、重复 F9 和四张批量热写（§15.4） |
| 原生异常与阶段诊断 | ✅ 独立日志保存异常码、模块偏移、线程、寄存器、栈和最后检查点 |

---

## 2. 已验证的引擎事实（可直接复用）

### 2.1 KTGL token 层
- 模块 `Nioh3.exe`，`.text` 在磁盘上**加密/混淆**，静态反汇编得到垃圾；只能运行时反汇编。
- token 表 RVA `0x3C02220`（185 项）。
- `0x3C` = VB bind handler RVA `0x116260`；`0x3D` = IB bind RVA `0x114A20`；`0x6A` = DrawIndexed RVA `0x1167D4`；`0x69` = Draw RVA `0x6BE12C`。
- 3C handler 实际代码（运行时反汇编确认）：
  ```
  mov rbx,rcx                     ; ctx
  cmp [rbx+rdi*8+0x260], rsi      ; ctx->vb[slot] 比较
  cmp [rbx+rdi*4+0x3E0], r14d     ; offset
  cmp [rbx+rdi*4+0x360], ebp      ; stride
  ...
  mov rcx,[rbx+0x580]             ; ← 命令列表就在这里
  mov rax,[rcx]
  call qword ptr [rax+0x160]      ; IASetVertexBuffers
  ```
- ctx 偏移常量见 `include/draw_table.h`：`kCtxVertexBuffer=0x260`、`kCtxVbStride=0x360`、`kCtxVbOffset=0x3E0`、`kCtxVbHeader=0x484`、`kCtxCommandList=0x580`、`kCtxBoundIb=0x30`。

### 2.2 D3D12 接口槽位（三重锚定，可靠）
`0x40=GetType`、`0x68=DrawIndexedInstanced`、`0x78=CopyBufferRegion`、`0x80=CopyTextureRegion`、`0x88=CopyResource`、`0xC8=SetPipelineState`、`0xD0=ResourceBarrier`、`0xE0=SetDescriptorHeaps`、`0xE8=SetComputeRootSignature`、`0xF0=SetGraphicsRootSignature`、`0xF8=SetComputeRootDescriptorTable`、`0x100=SetGraphicsRootDescriptorTable`、`0x158=IASetIndexBuffer`、`0x160=IASetVertexBuffers`。
设备：`0x60=CreateCommandList`、`0xD8=CreateCommittedResource`、`0xE0=CreateHeap`、`0xE8=CreatePlacedResource`、`0xF0=CreateReservedResource`、`0x120=CreateFence`、`0x130=GetCopyableFootprints`。
资源：`0x40=Map`、`0x48=Unmap`、`0x58=GetGPUVirtualAddress`。

### 2.3 纹理创建与填充
- 引擎**先** `D3D12CreateDevice`，命令列表在设备创建后 ~1.3 s 内创建。
- 纹理绝大多数由 **`CreatePlacedResource`** 创建（堆名如 `KTGLGraph.Cache…`），少量 committed，极少量 reserved。
- **没有任何 UPLOAD 堆纹理**；对 DEFAULT/placed 资源 `Map` 一律返回 `E_INVALIDARG (0x80070057)` → **CPU 读不到内容**。
- 一帧内 `CopyTextureRegion` 仅 **8 次**，而 `dst 属于我们清单` 的拷贝有 **7.7 万次**，其中 `src` 为**资源**（非上传缓冲）的占 **5 万次**。
- 结论：**引擎不是"上传缓冲 → 纹理"这条路填数据的**，所以内容哈希只拿到 4~18 张无关纹理。

### 2.4 资产系统（来自 LooseFileLoader 的 `Common.h`）
- `GameManager`（全局 RVA `0x4566990` 在当前版本**已失效**，落在 .data）→ `+0x530` ArchiveManager → `+0x210` AssetManager → `+0x08` AssetIdManager。
- `GetResIdByFileKtid(fileKtid)` 签名 `E8 ? ? ? ? 8B D0 48 8B CB E8 ? ? ? ? BB`，RVA 兜底 `0x0773EAC`。
- `GetResItemById(resId)` 签名 `E8 ? ? ? ? 49 8B 95 ? ? ? ? 4C 8C C0 E8`（原文 `… 4C 8B C0 E8`），RVA 兜底 `0x09CF148`。
- `RegisterAssetHandler(archiveManager, assetHash, handler)` 签名 `E8 ? ? ? ? 84 C0 0F 84 ? ? ? ? 83 65 ? 00 48 8D 15`。
  - **注意**：它注册的是**类型处理器**（LooseFileLoader 比较的 `0xAD57EBBA` 是 `StreamingTexContext` 类型哈希），**不按具体纹理**。我们的纹理哈希从未出现在这里。

### 2.5 Nsight 抓帧（`Nioh3_2026_11_19_16_22_31.ngfx-capture`）
每帧计数（API 层权威）：

| 调用 | 次数 |
|---|---|
| `SetGraphicsRootDescriptorTable` | **3275** |
| `CopyDescriptorsSimple` | 11429 |
| `CreateConstantBufferView` | 2422 |
| `DrawIndexedInstanced` | 880 |
| `SetPipelineState` | 804 |
| `IASetVertexBuffers` | 733 |
| `SetComputeRootDescriptorTable` | 503 |
| `ExecuteIndirect` | 325 |
| `CopyTextureRegion` | 8 |
| `SetDescriptorHeaps` | 36 |

→ **引擎确实按 draw 绑描述符表**（不是没有），只是不在 token handler 里。

---

## 3. 已排除的路径（都有证据，别重复走）

| 路径 | 排除理由 |
|---|---|
| 资产注册表拿"哈希→资源" | 只注册类型处理器，2158 次注册里没有我们的哈希 |
| 扫描"谁引用了某个资源指针" | 引擎不保存裸资源指针；命中只有资源自身和插件自己的表 |
| 搜哈希附近有没有资源指针 | 搜到 7 处哈希，附近无任何候选资源指针 |
| 内容哈希（拷贝观察） | 引擎不按可观测路径填充纹理（见 §2.3） |
| `Map` 读回纹理内容 | `E_INVALIDARG`，DEFAULT 堆不可读 |
| 按加载时间配对（tick） | 依赖 `RegisterAssetHandler`，而它不按纹理 |
| `CreateFileW` 监听文件名取哈希 | 钩子装上了，但引擎不经过 `CreateFileW` 打开 g1ts |
| 只补基类命令列表虚表 | 只补 1 张表 → 0 次调用；补到 8 张仍 0 次（见 §4） |

---

## 4. 当前未解的核心矛盾（下一会话从这里开始）

### 现象
```
descriptor probe - our hooks: heaps=0x7FFC0C8B7AD0 table=0x7FFC0C8B7BF0
descriptor probe - table 0x7FFC0C110060 0x100 -> 0x7FFC0C8B7BF0 (was 0x7FFC0C03BB10)
descriptor probe - 8 sibling slots patched (anchor DrawIndexedInstanced=0x7FFC0C037B50)
descriptor probe - engine scan: 653 call sites to slot 0x100, 57 in command-list recording functions
descriptor probe - 0 SetDescriptorHeaps, 0 SetGraphicsRootDescriptorTable   ← 16 分钟后仍为 0
```

### 三方事实互相矛盾
1. Nsight：每帧 3275 次 `SetGraphicsRootDescriptorTable`；
2. CE：8 个虚表槽位里 `0x100` 都指向插件函数（`was 0x7FFC0C03BB10` 是真原版），内存里**不存在第二份**原函数地址（可写段与只读段都扫过，唯一命中是插件自己保存的指针）；
3. 插件计数器：**0 次**，连"第一次调用"的日志都没有。

### 我代码里最可疑的地方（重点核查）

1. **`PatchDescriptorProbe` 的 `g_patched` 守卫**（`src/descriptor_probe.cpp`）
   ```cpp
   if (vtable == nullptr || d3d12Start == 0 || g_patched.exchange(true, ...)) return;
   ```
   它由 `PatchCommandListCopy` 调用，而 `PatchCommandListCopy` 在**第二个及以后的命令列表**上会因为
   `existing == &HookCapture` 提前 return —— 如果第一次调用的那张表不是渲染器用的类，后续就有可能
   走进"守卫已置位、但表没补全"的分支。**应改为按"表地址"记录是否已补，而不是一个全局 bool。**

2. **`PatchSiblingTables` 的锚点取值**
   ```cpp
   std::memcpy(&drawIndexed, &vtable[0x68 / sizeof(void*)], sizeof(drawIndexed));
   ```
   如果传进来的 `vtable` 已经被前一轮（旧构建）补过，`0x68` 仍然安全（我们不动 0x68），但要确认
   `vtable` 确实是 `void**` 指向表首，而不是对象指针。

3. **`HookSetGraphicsRootDescriptorTable` 的签名/调用约定**
   ```cpp
   using FnSetGraphicsRootDescriptorTable = void (*)(void*, uint32_t, uint64_t);
   ```
   `D3D12_GPU_DESCRIPTOR_HANDLE` 是 `{ UINT64 ptr; }`，按值传 8 字节 ✓。但如果实际被调用的函数是
   **别的接口的 0x100**（例如返回 bool 的那种），我们的 hook 会被以错误签名调用 —— 这也是为什么
   必须只看 `was == 真原版` 的那些槽。

4. **`InspectTable` 里 `g_heapInfo[0].increment` 的使用**：在任何堆信息建立之前读它，值为 0，
   会直接 return —— 如果 `SetDescriptorHeaps` 钩子没进（确实 0 次），描述符永远解析不了。
   **这意味着即使 0x100 钩子进了，也拿不到资源**；应改为在 0x100 hook 里按需 `EnsureHeapInfo()`。

5. **更根本的怀疑：渲染器根本不用这批列表**
   `ctx+0x580` 那条列表是 token 回放线程用的；渲染器有 43 个 GraphicsCommandList。
   建议直接 **hook `ID3D12Device::CreateCommandList`（设备 0x60）并打印每个列表的 vtable**，
   看引擎到底创建了几种 vtable、渲染器用的是哪一个（一次运行即可定论）。

---

## 5. 建议的下一步（按性价比排序）

1. **先验证"钩子到底进没进"**：给 `HookSetGraphicsRootDescriptorTable` 加一条**无条件**日志
   （不要依赖计数器），并在 `PatchSiblingTables` 里记录每张表的地址 + 补前/补后的值。
   —— 现在的实现里"补上但没调用"和"根本没补对表"无法区分。
2. **打印 CreateCommandList 创建的所有 vtable**（设备 0x60 已 hook，加一行即可）。
   这一步能一次性回答"渲染器用哪张表"。
3. 若确认表正确但仍不调用 → 用**特征码**定位引擎绑定函数并直接 hook 它（插件里已有
   `ScanEngineBindSites()`，共 653 个候选、57 个疑似录制函数），过滤条件需要收紧：
   - 排除 `call [reg+0x100]` 后紧跟 `84 C0`（`test al,al`，说明返回 bool，不是 void 的绑定函数）；
   - 要求调用前 ~24 字节内有 `4C 8B`/`4D 8B`（装载 `r8` = GPU 描述符句柄）。
   > CE 备注：`AOBScan` 默认只扫可写内存，扫 `.text` 必须用 `aob_scan_module`(+X)，
   > 否则会拿到错误地址集（我踩过这个坑）。
4. 定位到函数后：hook 它 → 记录 `rcx`(列表) / `edx`(root 参数) / `r8`(GPU 句柄) →
   与 Nsight 的 3275 对账 → 解析描述符（需要 `SetDescriptorHeaps` 的堆信息，见 §4.4）。

---

## 6. 工程与工具备忘

- 构建：`cd D:\project\c++\Nioh3-Plugins-V3; cmake --build build --target MeshTokenProbe --config Release`
  （游戏运行时构建的自动复制会失败，属正常；关闭游戏后重跑即可）
- 部署：`build\bin\Release\MeshTokenProbe.dll` → `E:\SteamLibrary\steamapps\common\Nioh3\plugins\MeshTokenProbe.dll`
- 插件结构：`main.cpp` + `include/*.h` + `src/*.cpp`（一文件一功能），CMake 用 `file(GLOB_RECURSE)`。
- 关键 ini（`plugins\MeshTokenProbe.ini`）：`Hotkey=F9`、`TextureInventory=1`，以及可选的
  `TextureHashes=0x<资产哈希>,...`。`TextureContentHash` 已删除。Mod 包使用 `Mesh_Mods/<mod>/g1m`
  和 `Mesh_Mods/<mod>/g1t`，F9 手动重载，不自动监视文件。
- 原生异常和 F9 阶段诊断写入 `logs/MeshTokenProbe_diagnostics.log`。
- 离线哈希工具：`tools/texture_hash.py`（与插件算法一致：先折入 `{w,h,fmt,rowBytes}`，
  再按块行混入，跳过行对齐填充）。**已验证：g1ts 原始 mip0 与导出 DDS 哈希相同**
  （`0xB1BAEE23 → 0x498E19DD52157EE2`，`0xB18E6DC7 → 0x6546071B0081434A`，
  `0x4DCA9955 → 0x7EBDE5A0C0E98C11`）。
- 模型/贴图关系库：`D:\RDBExplorer_v1.0.4\RDBExplorer\Databases\model_texture_map.json`。
- 抓帧：`D:\NVIDIA Nsight Graphics\GraphicsCaptures\Nioh3_2026_11_19_16_22_31.ngfx-capture`
  （用 nsight-graphics MCP：`ngfx_event_histogram` / `ngfx_capture_quick_triage`）。

---

## 7. 后续突破：资产哈希直接定位资源（已运行验证）

不再需要从描述符反推资产归属。对 `typeInfoKtid == 0xAD57EBBA` 的 `StreamingTexContext`，
本轮用 CE 逐层读取并确认了下面的链：

```cpp
object      = *(uintptr_t*)(asset + 0x10);
streamEntry = *(uintptr_t*)(object + 0x08);
poolEntry   = *(uintptr_t*)(streamEntry + 0x10);
textureData = *(uintptr_t*)(poolEntry + 0x28);
resource    = *(uintptr_t*)(textureData + 0x00);  // ID3D12Resource*
```

实现位于 `src/asset_index.cpp` 的 `ResolveStreamingTexture()`。它检查资源虚表是否位于
`D3D12Core.dll`，再调用 `ID3D12Resource::GetDesc`（虚表 `+0x50`）验证维度和尺寸。
F9 查询现在输出 `asset map <hash> -> resource=<address> | <GetDesc 信息>`。

本轮重启后的两次查询（19:41:11 与 19:41:43）结果完全一致：

| 资产哈希 | 本进程资源地址（重启会变化） | GetDesc |
|---|---|---|
| `0xC671A7F1` | `0x1943A260910` | 1024x1024，fmt 70，9 mips，1 层 |
| `0xB1BAEE23` | `0x19427661140` | 512x512，fmt 97，5 mips，1 层 |
| `0x91613994` | `0x19460CA0130` | 1024x1024，fmt 82，3 mips，3 层 |

CE 直接读取三个资源的内部描述字段，与 `GetDesc` 输出一致。资源地址复用后，旧纹理清单的
尺寸记录可能不再代表当前对象，因此映射结果以当次 `GetDesc` 为准。

另一个实际 bug 是 `InstallAssetIndex()` 在 `D3D12Core.dll` 尚未加载时把模块范围缓存为
`0..0`，导致旧的对象扫描永远不报告 D3D12 指针；现在会在查询时重新取得模块范围。

GPU 写入已经在此基础上完成，见 §8；描述符钩子和上传阶段内容哈希不再是前置条件。

---

## 8. DDS → GPU 热写（已运行验证）

新增 `src/texture_replace.cpp`。F9 解析出资源后，如果存在
`plugins/MeshTokenProbe_textures/0x<资产哈希>.dds`，就执行热写：

1. 解析 legacy 或 DX10 DDS，校验宽高、mip 数、数组层数及压缩格式族；允许目标 TYPELESS
   与 DDS 的对应 UNORM/SRGB 变体。
2. 用 `GetCopyableFootprints` 计算每个子资源的上传布局，将 DDS 行数据写入 UPLOAD 缓冲。
3. 在自有 DIRECT 队列上执行 `COMMON → COPY_DEST`、逐子资源 `CopyTextureRegion`、
   `COPY_DEST → COPY_SOURCE`，回读 mip 0，最后恢复 `COMMON`。
4. fence 完成后逐字节比较 mip 0 回读内容与 DDS；只有一致才记录成功。

运行实例 PID `25788` 中，`0xC671A7F1` 当前目标为 2048x2048、fmt 79（BC4）、10 mips。
20:06:28 与 20:07:05 两次热写均成功：每次 10 个子资源、2801160 字节上传缓冲，
并都出现 `mip 0 readback ok`。第二次成功同时确认状态恢复后能够重复热写。

同布局时直接写原资源；布局变化时按 §9 创建并换入新资源。流式加载可能更换资源，因此每次
F9 都重新解析地址。

---

## 9. 可变布局与 A/B 验证（2026-11-19 后续）

`texture_replace.cpp` 现在允许 DDS 的宽高、格式族、mip 数和数组层数与原资源不同：
创建 DEFAULT 堆上的新纹理，完成上传和 mip 0 回读后，再替换 `textureData+0x00` 的资源槽。
替换前会检查槽仍指向预期旧资源；新资源由插件持续持有，旧资源不立即释放。

使用 `mods/0x9BB06ED8` 的修改版 G1T 进行测试。RDB 原件与修改件的示例差异：
`0x65BA3D68` 从 1024x1024 BC1/9 mips 改为 2048x2048 BC7/1 mip。
资源创建、上传、回读、槽替换以及第二次同布局热写均成功。

为排除 LooseFileLoader 的影响，先用 F2 关闭全部散文件 mod 并按 F10 恢复原版，再只启用
MeshTokenProbe 的 DDS。对 `0x1F3C526E`，插件把 1024x1024/9 mips 的旧资源换成
2048x2048 BC7/1 mip，回读成功；用户确认画面已生效。这证明资源槽替换会影响实际渲染，
不是 LooseFileLoader 自身的加载效果。

部分尚未完成流式初始化的资产会出现空资源链；此时映射失败且不会写入，需等资产就绪后重试。

---

## 10. Mesh_Mods 多包、多部件与 F9 重载

为取代 LooseFileLoader 的手工外观刷新路径，新增 `mesh_mods.cpp`，扫描游戏目录下
`Mesh_Mods`（最多三层）中的 ini、`mesh/*.fmt/*.vb/*.ib` 和 `textures/*.dds`。
不做后台自动重载；只有 F9 才重新扫描并上传变化内容。

每个 `[PartN]` 用 `Match=count:stride[:start]` 指定原始 draw。每个部件拥有独立的缓冲、
KTGL VB/IB 视图和命中计数。`Textures=` 可显式列哈希，否则自动扫描包的 textures 目录。
DDS 使用 §8/§9 的可变布局 GPU 路径，不调用 LooseFileLoader。

实测两个独立包同时生效：
- 包 1 的 `45711:56` 和包 2 的 `3312:52` 分别上传并完成 draw/VB/IB 替换；
  第二轮分别出现 `candidates=matched=draws=3472` 以及 126372 次改写，计数独立。
- 包 1 的 `textures/0x1F3C526E.dds` 和包 2 的 `textures/0x27A9BBB6.dds`
  均从各自目录完成新资源创建/热写，并出现 `mip 0 readback ok`。
- 旧 `TextureHashes` 为空时也能工作；F9 会合并旧列表与所有包纹理并去重。

未就绪的流式资产会显示空资源链并跳过，不应误判为写成功。完整 ini 示例见 README。

---

## 11. G1T/G1TS 原文件兼容与重复写入风险（2026-11-21）

新增 `g1t_texture.cpp` 和 `g1t/` 包扫描。首版只解码单纹理、单层 2D BC 格式，支持流式
zlib/raw-deflate chunk、DX12 64KB tiled BC 还原，以及 legacy/DX10 DDS 生成。显式
`textures/0x<hash>.dds` 在同包内覆盖容器文件。

对旧 mod 的六个原文件（两个 `.g1t`、四个 `.g1ts`）进行验证，C++ 生成的 DDS 长度和 CRC32
全部与 `g1t_tool_v3.py` 的 `build_dds()` 完全一致。第一次 GPU 测试中五个资源完成上传和
mip 0 回读；`0xB1BAEE23` 是同布局原资源写入，回读不一致。第二次 F9 时，第一次创建的
新资源也进入同布局原地写入路径，随后游戏卡死并由用户强制结束。测试文件已删除。

因此不能把解码 CRC 正确等同于 GPU 路径安全。修正版改为：所有 G1T/G1TS 即使同布局也创建
新资源并交换资源槽；记录成功时的文件指纹和资源地址，两者不变则跳过重复 GPU 上传。
旧 DDS 路径保持原行为。

修正版随后在 PID `23916` 中重新验证：`0xB1BAEE23` 首次上传及回读成功，第二次 F9 明确
记录 `unchanged skipped`；触碰文件后，旧、新资源均为 2048x2048 BC1/10 mips，日志仍确认
创建新资源并成功回读，没有原地写。`0x1F3C526E`、`0x4DCA9955`、`0xB18E6DC7` 和
`0xC671A7F1` 也分别完成新资源上传。全量重复 F9 时这五个已就绪资产全部跳过，游戏保持响应，
draw 计数持续增长。`0x27A9BBB6` 本轮资源链未就绪而跳过，其解码 CRC 与上一轮 GPU 上传已验证。
测试包最终移除并回到 `0 textures`。上述结论仅覆盖已测试的单层 2D BC 文件，不外推到其他容器类型。

---

## 12. StreamingTexContext 的多资源槽问题（2026-11-21）

用户实测 `0xED9B4309` 的 mesh 已变化，但其 `0xC671A7F1.g1ts` 衣服贴图没有变化；此前的
`mip 0 readback ok` 因而不能作为画面生效的充分条件。该次查询中 `textureData+0x00` 的原资源仅为
256x256、单 mip，明显不是完整衣服纹理。CE 只读扫描同一 `textureData` 发现至少三份 D3D12 资源：
`+0x00`、`+0xC0`、`+0x180`，而旧代码始终只替换第一项。

不再使用 CE 远程调用 GetDesc（未取得有效结果且进程随后退出）。修正版在插件原有 replay 线程上传前，
以 `0xC0` 为步长枚举连续资源项，通过 COM `GetDesc` 记录尺寸，优先选择与源 DDS 的宽高、格式、
mip 和数组布局完全匹配的项，其次选择格式匹配且 mip/面积更完整的项。缓存判断移到目标选择之后，
资源槽交换也使用选中的槽。部署后的候选日志和衣服画面 A/B 仍待验证，不能提前宣称映射已修正。

补充：把 CE 指针图与插件纹理清单按资源地址关联后，在当前 `streamEntry` 子树中找到一份
2048x2048、BC7、10 mips、单层的完整资源，路径为
`streamEntry+0xF0 → +0x10 → +0x198 → +0x10`。另一份同规格候选位于对象其它全局分支，不能选用。
固定 `0xC0` 数组假设因此已放弃，改为当前 `streamEntry` 可写堆子树的有界 BFS（最多 256 节点），
只接受与已知资源虚表一致的对象并优先完整布局匹配。该版本已编译，画面验证待重启。

BFS 版本在 F9 后再次卡住，日志停在解码之后、候选输出之前，故已完全删除堆扫描。当前版本只做
`streamEntry+0xF0 → +0x10 → +0x198 → +0x10` 四次固定指针读取，在插件原线程调用 GetDesc，
匹配完整布局或更高完整度后才替换对应槽；不再枚举对象图。该版本已构建部署，尚待新的画面验证。

直接路径验证结果：`streamEntry+0xF0 → +0x10 → +0x198 → +0x10` 的候选资源实际为
1024x1024、fmt 79（BC5）、9 mips，并非 C671 的 BC7 完整纹理。选择器因格式不匹配而未替换该槽；
低清槽仍被写入，所以此路径也不能解决衣服无变化。Nsight 对当前 PID 的附加抓帧返回
`Cannot find process`，尚未取得真实 draw 的纹理绑定。后续结论必须等待真实画面/绑定证据。


---

## 13. 抓帧确认实际资源与 reserved 路径（2026-11-21 后续）

对下面两份真实抓帧做了离线分析：

```text
原版：D:/NVIDIA Nsight Graphics/GraphicsCaptures/Nioh3_2026_11_21_19_31_06.ngfx-capture
修改：D:/NVIDIA Nsight Graphics/GraphicsCaptures/Nioh3_2026_11_21_19_32_47.ngfx-capture
事件：D:/NVIDIA Nsight Graphics/Nioh3_2026_11_21_19_32_47.ngfx-capture_EventList.csv
```

修改抓帧的事件 `12187` 是 `IndexCountPerInstance=132081` 的衣服 draw。其 root 11 为
`DescriptorHeap_1943 @ 534983 B`；事件 936 从 `Heap1941@304` 复制两项，事件 930 又将
`Heap57@10582` 复制到该槽。Nsight Graphics Debugger 的 API Inspector 在 PS/Textures 中显示
实际资源为 `Resource_33811`，格式 `BC7_UNORM_SRGB`，mips `[0-9]`。对象索引还明确记录它由
`ID3D12Device_CreateReservedResource` 创建。这与 C671 的 BC7/10-mip 源文件吻合，证明此前
写入的低清资源不是这个 draw 使用的资源；但 UID 本身不是游戏进程中的资源地址。

检查代码还发现：`texture_content.cpp` 曾把设备槽 `0xF0` 当成命令列表槽打补丁。命令列表的
`0xF0` 实际是 `SetGraphicsRootSignature`，不能用来观察 `CreateReservedResource`。当前版本已
删除该错误补丁，改在真实设备的 `0xF0` 安装钩子，并记录 reserved 资源地址、创建时输出槽及
布局。命令列表的 `0x80/0x88/0x78` 拷贝钩子保持不变。

`SelectPackedTextureTarget` 不再走 §12 已证伪的固定指针路径，也不恢复卡死过的 BFS。它只读
当前 `textureData` 的 `[0, 0x400)` 固定窗口，将指针与创建时已登记的 reserved 资源精确比较；
不调用未知对象的 `GetDesc`。只有一个候选，或只有一个与源 DDS 完整匹配的候选时才选择它，
否则保留原目标并记录歧义。创建清单可能存在地址复用，后续需以当前进程实测为准。

该版本已构建并部署，但部署时游戏和 CE 均已退出，尚无新日志或画面 A/B。下一次验证必须在
同一衣服场景按一次 F9，先检查 reserved 创建日志、`textureData` 候选和所选槽，再检查衣服画面；
只有实际画面变化且重复 F9 不卡死，才能认定 C671 映射修复。


---

## 14. 从资源槽转向 SRV 描述符（阶段性结果，映射后被 §15 证伪）

PID `24600` 的新版实测：F9 后游戏保持响应，C671 的旧资源为 512x512、fmt70、8 mips，
`textureData` 的 1KB 窗口中没有已登记 reserved 资源，因此§13的候选选择器未改变目标，仍创建并
写入了2048x2048 BC7/10-mip新资源，mip0回读正确。这再次证明回读不等于画面生效。

CE 单级只读读取得到本进程链：
`object=0x22B6CBB48A0 → streamEntry=0x22B4B9523E0 → poolEntry=0x22AD7DF4B50 →
textureData/resourceSlot=0x22B377D6310`。`resourceSlot+0x18` 保存 `0x22D24D86F40`，其内容按
32字节描述符项排列，符合SRV来源堆描述符句柄的形态。相邻 streamEntry 项已核对属于其他资产，
不能枚举后按尺寸选择；reserved创建时的输出参数地址也反复重用，不能当作持久映射。

最终实现是在新纹理完成上传与回读后，读取 `resourceSlot+0x18`，以源DDS的格式、mip和
数组布局创建完整SRV描述，再调用 `ID3D12Device::CreateShaderResourceView` 更新该描述符。这样
不需要先取得旧reserved资源指针；引擎下一帧复制描述符时会引用新资源。

PID `4924` 的端到端验证通过：C671 原资源已是2048x2048、fmt97、10 mips，F9 创建并回读
2048x2048 BC7/10-mip新资源，日志确认 `descriptor=0x2C39A64A760 → resource=0x2C7C8EB5520`
的SRV更新。用户确认衣服已变成预期的 mod 样式。第二次 F9 在资源选择后明确记录
`packed file and resource are unchanged`，没有重复GPU上传，游戏持续响应。


---

## 15. 最终映射：GameAsset 反向链接到实际 Tex（2026-11-23）

§14 的“上传成功、SRV 更新成功”仍不是画面正确的充分条件。后续实测中，旧
`object+8 → +0x10 → +0x28` 链会在不同运行中返回 1x1、256x256、512x512 或其它资产；
它指向全局资源池中的相邻条目，不是稳定的资产映射。按尺寸、格式或 mip 数从附近挑选资源也已删除。

### 15.1 CE 与实际 draw 共同确认的布局

先用 `SynBindTextureSlot` 观察目标模型真实绑定，再用 CE 对实际 `Tex*` 做指针反查，命中一个同时保存
`GameAsset*` 和 `Tex*` 的运行时链接条目。以 `GameAsset*` 出现的地址为 `link`：

```text
link+0x00  GameAsset*
link+0x10  Nioh3.exe+0x3904BA8（链接条目虚表）
link+0x18  实际 Tex*

Tex+0x00   ID3D12Resource*
Tex+0x18   SRV[0]
Tex+0x20   SRV[1]
Tex+0x68   流式纹理对象（仅调查使用）
```

最初三轮独立进程的 CE 样本中，反序列化对象与 `link` 恰好位于同一个 64KB 地址块。
后续实测证明这不是固定布局：`0x4DCA9955` 和 `0xB18E6DC7` 的对象与有效链接相差约
`0x36xxx`，单块搜索会漏掉它们。最终 `src/runtime_texture.cpp` 先扫描对象所在的 64KB 块，
找不到时向两侧逐块扩展，最多各 512KB；每个候选仍必须匹配 `GameAsset*`、链接虚表、`Tex`
和原始 SRV 描述。它不扫描全进程，也不按宽高、格式或 mip 数猜资源。

另一轮进程中，C671 唯一的资产反向引用仍为 `link+0x10=1`、`link+0x18=0`，并没有创建运行时
`Tex*`。后面的有效 `Tex*` 已用 CE 核实属于另一个 `GameAsset`，不能挪用。此时插件会记录
`has no verified runtime link` 并安全跳过，不强行替换；不能把“资产对象存在”等同于“运行时纹理存在”。

### 15.2 端到端证据

有效版本首次 F9 在 125ms 内解析当前已加载的 7/17 个纹理资产，其余资产明确记录为未找到验证过的
运行时链接。C671 的解析结果为：

```text
runtime texture 0xC671A7F1 tex=0x24C467FB1A0
YoRHa 主部件 PS slot 0 source=0x24C467FB1A0
```

两个地址完全一致。插件随后创建完整 BC7 资源，保留原 SRV 的格式语义，并更新该 `Tex` 的两个 SRV。
用户最终确认：“衣服确实跟 LFL 一样了”。这才将映射和 GPU 热写同时判定为有效。

首次重复 F9 还发现：原始 SRV 历史保存的是首个资源，不能拿它与后续插件资源做相等判断。
最终链接校验只依赖稳定的 SRV 描述；视图重写则允许目标为首个原资源或插件自己持有的替换资源。
文件和当前资源不变时仍跳过上传。

### 15.3 清理与磁盘安全

临时 draw/deserialize 探针、一次性内容回读、旧资源池链和按尺寸选资源代码均已从交付版本删除。
最终保留运行时链接解析、DDS/G1T/G1TS 上传、mip 0 回读、重复写入保护，以及
`logs/MeshTokenProbe_diagnostics.log` 的原生异常和 F9 阶段诊断。

针对“F9 后 Steam 重新下载”的报告，检查了 F9 的磁盘写路径：MeshTokenProbe 只写上述日志和
`logs/MeshTokenProbe_draws.csv`。实测 F9 前后 `Nioh3.exe`、`package/root.rdb`、
`package/system.rdb` 的 SHA-256 完全一致；2026-11-22/23 的 Steam `content_log.txt` 只有验证流程，
没有下载或更新提交记录。因此这些测试没有复现游戏文件被改写。若后续出现具体文件，应记录文件名、
时间和校验前后哈希，不能用 GPU 内存修改推断磁盘损坏。

### 15.4 最终卡死定位：上传队列 Release（2026-11-23 后续）

仅靠 `/EHa` 和 `catch (...)` 只能得到 `unknown exception`，无法定位停止渲染的位置。新增的独立诊断日志
记录原生异常码、线程 ID、模块偏移、RIP/RSP/RBP、栈地址，以及资产查询、上传、GPU 等待、回读、SRV
更新和 D3D12 对象释放阶段。`native` 表示可能被后续处理的原生异常，`unhandled` 才表示未处理异常；
没有把异常码与时间上的吻合当作确定因果。

PID `24400` 的失败记录中，C671 的上传、回读、两个 SRV 更新及 `texture.success` 都已完成，
但没有调用者的 `texture.replace.end`。逐对象记录进一步得到：

```text
texture.release.fence.begin/end          已返回
texture.release.command-list.begin/end   已返回
texture.release.allocator.begin/end      已返回
texture.release.queue.begin              没有对应 end
```

这证明停止点是函数返回前的 `ID3D12CommandQueue::Release()`，不是 GPU fence 等待，也不是猜测的
纹理尺寸或映射问题。最终改为进程内复用一个专用 DIRECT 上传队列，不再为每张纹理创建并销毁队列。
各次上传仍用 fence 完成后再复用队列，因此提交顺序保持串行。

PID `25308` 的冷启动验证覆盖了四个测试文件（它们分别属于上衣、裤子、鞋子等不同 g1m，不能当成
同一材质的四个视图）：

1. 19:10:42–43，首次 F9 四张全部上传、mip 0 回读成功，所有函数到达 `texture.locals-destroyed`、
   `texture.replace.end` 和 `asset-lookup.end`，不再出现 `texture.release.queue.begin`。
2. 19:11:21，第二次 F9 四张均记录 `packed file and runtime texture are unchanged`，没有重复上传。
3. 同时触碰四个文件后，19:11:54–55 第三次 F9 四张再次上传并完整返回。
4. draw token 从首次前的 2,059,640 持续增长到第三次后的 4,969,339；这些测试中没有 `native` 或
   `unhandled` 异常记录。用户确认当前复用队列版本的画面与 LooseFileLoader 一致。

移除临时绑定探针及其全部接线后，最终 DLL 又在 PID `28712` 的冷启动中完成一次 F9：
19:21:27 四张上传成功并到达 `asset-lookup.end`，draw token 从 1,510,241 增长到 2,058,392，
没有原生异常。这验证的是实际提交的、不含探针的版本。

当前结论仅覆盖游戏 2.0.2、已加载且能取得验证链接和实际 `Tex*` 的资产，以及插件已支持的单层
2D BC DDS/G1T/G1TS。没有有效运行时链接的资产会跳过，不外推到其它容器或未来版本的链接布局。

---

## 16. 大场景 F9 卡顿优化（2026-11-24）

### 16.1 优化前的实测分解

在 44 个网格部件、28 张贴图的场景中，F9 从 12:18:00.923 到 12:18:28.852 共阻塞约 27.94 秒：

| 阶段 | 耗时 |
|---|---:|
| 引擎资产查询和模型结构读取 | 18.11 秒 |
| 运行时链接扫描 | 3.52 秒 |
| 纹理上传、回读和 SRV 更新 | 6.31 秒 |

这些工作原先全部在渲染回放线程执行，因此 draw token 在整个过程中停止增长。最大单项是读取
`0x4BA258DF`，耗时 10.06 秒。`ReadMeshAsset` 共执行 48 次，总计 16.70 秒；其中大量时间来自
`mesh_asset.cpp` 对每个整数和指针都重复调用 `VirtualQuery`，即使字段位于同一内存区域也不例外。
这次记录没有额外的分钟级上传后 GPU 停顿，主要是回放线程内的同步工作。

### 16.2 实现调整

- `mesh_asset.cpp` 在单次模型读取内缓存最近查询的内存区域，同一区域的后续字段读取不再重复
  `VirtualQuery`；每次新的模型读取都会重置缓存。
- 只有明确配置为 g1m 的哈希才调用 `ReadMeshAsset`，不再用该函数探测所有纹理资产。
- 已成功读取的模型按 `{hash, GameAsset*, object*}` 缓存；对象未变化时直接复用部件映射，对象变化或
  尚未就绪时重新读取。
- 回放线程只执行引擎资产查询和模型映射，然后把纹理资产列表交给后台 Worker。
- Worker 执行链接扫描、文件解码、GPU 上传和回读。上传完成后，两个 SRV 更新合并为一个小任务交回
  回放线程；任务重新检查资源槽，Worker 等待任务完成后再持有替换资源并记录文件指纹。
- 后台处理原始 DDS 时也创建独立资源，不在 Worker 中直接改写引擎正在使用的原纹理。
- `texture-work.begin/end` 表示后台扫描与上传阶段；`asset-lookup.end` 现在只表示回放线程已经释放。

### 16.3 同场景验证

PID `22332`，仍是 44 个网格部件、28 张贴图：

| 测试 | 回放线程资产查询 | 后台纹理工作 | 结果 |
|---|---:|---:|---|
| 首次 F9 | 829 ms | 8,781 ms | `0x4BA258DF` 从 10.06 秒降至 31 ms |
| 第二次 F9 | 719 ms | 6,172 ms | 6 个模型命中缓存，21 张未变化，无实际上传 |
| 触碰 C671 后 F9 | 672 ms | 6,468 ms | C671 成功热写，其他 20 张未变化 |

首次后台工作期间，draw token 从 2,192,580 增长到 2,403,834，随后继续到 2,718,261；第二次从
5,092,337 增长到 5,405,768；触碰热写时从 7,643,751 增长到 7,902,843。它们不再等待整个扫描和上传
阶段结束。上述 11 月 24 日测试没有 `native` 或 `unhandled` 异常记录。

`0x25E7763C`、`0x64C487A4`、`0x74116C6D`、`0xE2309B8F`、`0xF5DB6949` 仍按原有限制报告
“only single-layer 2D BC textures are supported”；这五个文件在优化前也失败，不属于本次性能改动回归。
用户实际体验确认为“明显改善，画面正常”。

---

## 17. 动态模型与 Mod 部件数量（2026-11-24 后续）

原先 `kMaxMeshAssetParts=64` 限制单个模型的 submesh 数量，`kMaxMeshParts=64` 限制所有 Mod 合计
部件数量。Kasha 的 `0x96E93EB1.g1m` 有 84 个 submesh，旧实现因此出现 `mesh slot limit reached`，
并且无法建立运行时映射。这不是纹理链接扫描距离的问题。

### 17.1 动态实现

- `ReadMeshAsset` 改为输出 `std::vector<MeshAssetPart>`，按 `ModelData` 的实际数量分配。分配前检查
  数量乘法溢出、完整 VB/IB 区域可读性和 `vector::max_size`，不设置人为的 64 部件上限。
- 模型缓存同步改为动态 vector，缓存键仍是 `{hash, GameAsset*, object*}`。
- Mod 配置使用 `std::deque<MeshMod>` 按需增加槽位；槽位不删除，地址在扩容时保持稳定。只有新增
  Mod 或新文件路径才增加存储，普通 F9 重扫复用旧槽位。
- 扫描完成后发布 `std::atomic<std::shared_ptr<const MeshSnapshot>>`。draw 热路径通过快照读取槽位，
  不直接遍历后台 deque，也不承担配置扩容或释放造成的指针失效风险。
- `kMaxMeshParts` 和 `kMaxMeshAssetParts` 均已删除。多顶点流、stride 不一致和共享 VB/IB 的拒绝规则
  仍然保留。

### 17.2 Kasha 实测

进入已生成 Kasha 的场景后，扫描结果为 116 个 Mod 网格部件、54 张贴图，没有槽位上限错误。
Kasha 的 84 个 submesh 全部得到处理：

- 66 个有效部件全部取得实际 VB/IB 映射。
- 当时 18 个空部件被直接跳过，索引为 0–15、67、69；这导致原 draw 没有隐藏，问题在 §18 修复。
- 第二次 F9 命中包含 84 个部件的模型缓存。
- 64 个部件发生实际 draw 替换，累计 1,007,094 次；part 82、83 当时没有绘制，并非映射失败。
- 没有出现多顶点流、stride 不匹配或共享缓冲拒绝记录，也没有 `native` 或 `unhandled` 异常。
- 后台纹理工作完成时 draw token 仍从 7,399,771 增长到 7,780,971，并继续增长。

---

## 18. 启动加载、按需映射与空部件删除（2026-11-24 后续）

### 18.1 启动和新生成资产

启动时不再要求先按 F9：图形设备就绪后自动创建 Mod 的 VB/IB；至少一个配置模型的几何数据可读后，
再执行一次完整资产映射和纹理上传。仅发现某个纹理对象存在不会提前结束等待。

启动完成后，未映射的模型每秒检查一次，单个资产失败后有 5 秒退避。已映射资产不再重复处理。
新生成的 Boss 因而可以自动建立映射，F9 只负责文件修改后的热写，不需要作为加载的前置条件。
空任务不会进入纹理上传队列。

### 18.2 空 submesh 不再等于“忽略原模型”

旧实现把 `empty submesh` 当成无需配置的部件，导致原 draw 仍然存在。Kasha 的 Mod 删除了外层衣服，
所以仅完成 VB/IB 替换并不能达到 LFL 的效果。现在空部件会生成 `hide=1` 配置：

- 按原模型的 VB、IB、索引数、起始位置和 stride 建立映射。
- 命中后将该 draw 的 `indexCount` 写为 0，不创建替换 VB/IB。
- 隐藏规则不受普通替换的 stride、多顶点流和共享缓冲限制；其他部件继续使用原有安全检查。
- 原模型自身的零索引部件也能通过解析，不会让整个模型返回 `kNotReady`。

Kasha 最终验证结果：

- 84 个索引全部映射成功，没有遗漏；其中 66 个正常替换部件和 18 个隐藏部件。
- 18 个隐藏部件均为 `hide=1` 且 `mapped=1`，累计 **215,766 次原 draw 被置 0**。
- 其余 66 个有效部件保持正常映射和替换。
- 启动加载和 Boss 出现后的按需映射均不需要手动 F9，测试中没有原生异常。
- 用户确认 Kasha 外层衣服的删除效果和其余部件画面均与 LooseFileLoader 一致。

---

## 19. 消除自动加载时的回放线程掉帧（2026-11-24 后续）

按需加载初期仍会在回放线程执行模型读取、映射和逐项磁盘日志。实测一次 Kasha 按需查询阻塞
223 ms，启动完整查询另有约 625 ms，因此即使上传在后台，仍会感到掉帧。

最终调整为：

- 回放线程只调用引擎必须在本线程执行的 `GetResIdByFileKtid` / `GetResItemById`，取得资产指针后
  立即把工作交给 Worker。
- `ReadMeshAsset`、模型缓存、`ApplyMeshModAssetMapping` 全部移到 Worker；扫描、解码、上传和回读
  继续在 Worker 中执行。SRV 更新仍由回放线程小任务完成。
- 启动和按需自动加载使用 `DiagnosticStage`，只保存当前阶段、资产哈希和详情供异常诊断，不逐项写盘。
  手动 F9 仍保留完整 `DiagnosticCheckpoint` 日志。
- 空的模型任务不会进入纹理上传队列。

最终 PID `28068` 验证：启动完整查询和 Kasha 按需查询在回放线程均记录为 **0 ms**（低于计时精度），
84 个部件全部映射，隐藏候选部件也正常，没有原生异常。用户已确认没有明显掉帧。

---

## 20. 外观重载后的几何缓存失效（2026-11-24 后续）

原来的模型缓存只比较 `{hash, GameAsset*, object*}`。游戏变更外观、重新读取模型后，即使这些指针不变，
内部 VB/IB 也可能全部更新；同时 `assetMapped=true` 会阻止按需重查，导致原模型恢复且 F9 也命中旧缓存。

修复方式：

- `ReadMeshAsset` 同时计算几何签名，包含 ModelData context、VB/IB 块、部件数量，以及各部件的
  VB/IB 指针、stride、索引起始、索引数和索引格式。
- Worker 每两秒检查一次已配置模型的签名，不再把 `assetMapped=true` 当作永久有效。
- 签名一致且部件已映射时跳过，不重复应用映射或刷日志；签名变化或确实未映射时重新读取并应用。
- 几何读取、比较和重新映射仍在 Worker，避免外观重载造成回放线程掉帧。

PID `25272` 的外观切换实测中，衣服和武器在切回后都出现了新的 VB/IB 映射地址，而非继续使用启动时
旧地址。这证明外观重载后可以自动更新映射，不再依赖手动 F9 清缓存。

---

## 21. 外观重载后的纹理恢复（2026-11-24 后续）

网格缓存失效后，贴图仍可能保持原样：`appliedTexture` 原来只在启动或 F9 时更新，外观重载不会自动
触发纹理重绑。为此纹理也增加独立签名，包含 `GameAsset*`、运行时对象、链接、`Tex*`、原资源和两个
SRV。只要其中一项变化，就重新上传并绑定；签名不变则跳过，不重复解码和上传。

运行时链接缓存额外校验 `GameAsset+0x10`、链接虚表和 SRV 描述。对象或链接失效时重新搜索，命中有效
链接时不再每两秒全量扫描内存。纹理检查与几何检查共用 Worker 和两秒监视周期，文件热写仍由 F9 控制。

PID `28848` 的外观切换实测中，衣服和武器获得新的 VB/IB 映射后，C671 等贴图在 23:01:04–23:01:08
再次上传并回读成功，证明外观重载后纹理也会自动恢复，而不是只替换几何。用户随后确认切回后的贴图
也已恢复为 Mod 效果。
