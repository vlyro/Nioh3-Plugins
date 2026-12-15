# KTGL 与 D3D12 几何绑定实测

历史记录：旧 3C/3D 绑定替换已移除。当前仅使用 [GeometryKey v4](geometry-identity.md)。

历史样本，地址、调用形式与计数仅适用于当时捕获。当前材质路由由直接 indexed draw 验证，不能将早期 ExecuteIndirect 观察外推到全部 draw。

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

## 几何替换：token 级替换（旧 match 包）

当前默认方案见 [GeometryKey v4](geometry-identity.md)。带键包在 DrawIndexedInstanced 调用前后成对绑定和恢复，不走下述 3C/3D 改写路径。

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
