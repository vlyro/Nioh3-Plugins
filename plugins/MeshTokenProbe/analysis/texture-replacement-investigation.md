# Nioh 3 纹理热替换 —— 调查记录与交接（2026-11-19）

> 目标：不重启游戏，按热键把改好的贴图写进已加载的纹理（对应 Nioh 2 那种 3DMigoto `t0/t1/...` 设计）。
> 结果：**未完成**。网格替换已可用；纹理侧"哪张资源是这件衣服的"这一步没打通。
> 本文档记录已验证事实、已排除路径、我（上一轮 agent）代码里最可疑的 bug、以及建议的下一步。

---

## 1. 结论摘要

| 能力 | 状态 |
|---|---|
| 网格替换（自有 VB/IB + F9 热重载） | ✅ 可用 |
| 纹理清单（宽/高/格式/mips/堆类型，3200+ 条，含 committed/placed/reserved） | ✅ 可用 |
| 资产哈希 → 引擎对象（`GetResIdByFileKtid` → `GetResItemById` → `GameAsset+0x10`） | ✅ 15 个哈希全部解出 |
| 内容哈希（上传字节 → FNV-1a） | ⚠️ 算法正确（g1ts 与 DDS 哈希一致），但**只覆盖到 4~18 张无关纹理** |
| **哈希 → 具体 `ID3D12Resource`** | ❌ **未完成（本任务卡点）** |
| 描述符层换纹理槽（3DMigoto 路线） | ❌ 钩子已装但从未被调用（见 §4） |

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
- 关键 ini（`plugins\MeshTokenProbe.ini`）：`OwnEnabled=1`、`ReplaceFrom=45711:56`、`Hotkey=F9`、
  `TextureInventory=1`、`TextureContentHash=1`、`TextureHashes=0xC671A7F1,0xB1BAEE23,0x91613994`。
- 离线哈希工具：`tools/texture_hash.py`（与插件算法一致：先折入 `{w,h,fmt,rowBytes}`，
  再按块行混入，跳过行对齐填充）。**已验证：g1ts 原始 mip0 与导出 DDS 哈希相同**
  （`0xB1BAEE23 → 0x498E19DD52157EE2`，`0xB18E6DC7 → 0x6546071B0081434A`，
  `0x4DCA9955 → 0x7EBDE5A0C0E98C11`）。
- 模型/贴图关系库：`D:\RDBExplorer_v1.0.4\RDBExplorer\Databases\model_texture_map.json`。
- 抓帧：`D:\NVIDIA Nsight Graphics\GraphicsCaptures\Nioh3_2026_11_19_16_22_31.ngfx-capture`
  （用 nsight-graphics MCP：`ngfx_event_histogram` / `ngfx_capture_quick_triage`）。

---

## 7. 一句话交接

引擎确实每帧按 draw 绑定描述符表（Nsight 3275 次），但我们的钩子明明补在了正确的虚表槽上
（CE 逐槽核对）却一次都没进 —— **先把"虚表补丁是否真的生效 + 渲染器用哪张表"这两件事各用一条
无条件日志确认，再谈描述符解析**。不要在"内容哈希"上再花时间：引擎的纹理填充路径不经过任何
可观测的 `CopyTextureRegion`。
