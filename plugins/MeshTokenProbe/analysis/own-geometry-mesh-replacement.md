# 自建几何替换网格 — 进度与续做指南

> 最后更新: 2026-11-18 22:05
> 目标: 在 Nioh 3 (2.0.2.0) 里实现 3DMigoto 式的网格替换 —— 用自己的顶点/索引数据
> 顶替引擎正在绘制的网格，支持**拓扑改变**，且不依赖资源重载（可用于 boss / NPC / 地形）。

---

## 1. 一句话现状

**整条链路已全部验证通过**（2026-11-18 22:05）：自建 buffer + KTGL view 替换任意网格，
顶点/索引/拓扑都由插件决定。

| 环节 | 状态 | 证据 |
|---|---|---|
| G1M ↔ draw 行 对应 | ✅ | `field[11] × stride = Buffer+0x58`;`field[13] = draw count` |
| 改写绘制计数 | ✅ | 画面崩坏(头发拉花)证明到达 GPU |
| 改写绑定 token 的 buffer 指针 | ✅ | `swapped vb/ib/draws` 三个计数器持续增长 |
| 建 Buffer + 上传数据 | ✅ | `uploaded 1472800 bytes (capacity=1472800)` |
| **Buffer 的类型正确** | ✅ | **自建 buffer + KTGL view → 原网格正常显示**（见 §8.1/§8.2）|

整条链路已打通（2026-11-18 21:49）。下一步只剩"换成别的网格数据"。

---

## 2. 架构：KTGL token 层

引擎主线程**不直接调 D3D12**，而是把「token」写进 `KtglContext+0x3C40` 的环形流，再由单一线程
`SynergisticDispatcherTask` 回放成真正的 D3D12 调用。所以网格替换的抓手是 **token**，不是 D3D12 命令。

- token 处理器表 `KtglTokenHandlerTable` = **185 项函数指针数组**，RVA `0x3C02220`，按 opcode 索引。
  **优先用它定位**（opcode 索引，处理器搬家也不影响），RVA 只作后手。

| opcode | 处理器 | RVA | 作用 |
|---|---|---|---|
| `0x3C` | `SynTokSetVertexBufferTracked` | `0x116260` | `IASetVertexBuffers` |
| `0x3D` | `SynTokSetIndexBuffer` | `0x114A20` | `IASetIndexBuffer` |
| `0x6A` | `SynTokDrawIndexed` | `0x1167D4` | `DrawIndexedInstanced` |
| `0x69` | `SynTokDraw` | `0x6BE12C` | `DrawInstanced` |
| `0xA0`–`0xA4` | marker 系列 | `0xA96D70` / `0x2F0E318` / `0x2F0E39C` / `0x2F0E4A4` / `0x2F0E528` | 调试标记（release 版不产生，实测全为 0）|

### token payload 布局（全部经 CE 反汇编确认，不是猜的）

**tok 3C（顶点缓冲）16 字节**
```
+0   u32 header    : bit0-15 = opcode(0x3C), bit16-20 = slot, 高位标志
+4   u32 offset    : 缓冲内字节偏移（引擎池化缓冲会带非零值）
+8   u64 buffer    : Buffer* 指针（低 dword@+8, 高 dword@+12 拼合）
```
处理器会把它和 `ctx+0x260 + slot*8` 比较，不同才真正绑定。

**tok 3D（索引缓冲）12 字节**
```
+0   u32 header
+4   u64 ib        : Buffer* 指针（注意是 +4，不是 +8，非对齐，必须 memcpy）
```
与 `ctx+0x30` 比较。

**tok 6A（索引绘制）20 字节**
```
+0   u32 header        (bit16-31 = topology)
+4   u32 未用
+8   u32 未用
+12  u32 StartIndex
+16  u32 IndexCount
```

### SynCtx 相关字段
| 偏移 | 含义 |
|---|---|
| `+0x30` | 当前绑定的 IB |
| `+0x260 + slot*8` | 各 slot 的 VB 对象 |
| `+0x360` | stride |
| `+0x3E0` | offset |
| `+0x484 + slot*4` | 各 slot 头部（b3 含 stride）|

---

## 3. Buffer / GpuBuffer API

| 函数 | RVA | 说明 |
|---|---|---|
| `GpuBufferCreate` | `0x82A690` | `Buffer* (GfxDevice* dev, u64 p2, u64 size, u32 stride, u32 usage, u32 flags)` |
| `GpuBufferMapMode` | `0x4DF64` | `u64 (Buffer*, void** out, int mode)` → 返回容量，`*out` 为可写指针 |
| `GpuBufferUnmapRange` | `0x4DE8C` | `void (Buffer*)` —— **和 MapMode 配套**，读 `+98/+A0/+A8` 反解 |
| `GpuBufferUnmap` | `0x4FBD4` | 是 `Map`/`Unmap` 那一对的配对，**用在 MapMode 之后会 AV 崩溃** |
| `GpuBufferMapRange` | `0x4E0C0` | 范围映射（未使用）|
| `GpuBufferEnsureWidth` | `0x4E2F8` | 扩容（未使用）|
| `GpuBufferMapWriteSized` | `0x86F5DC` | 一次性 map+写+unmap（**未尝试，可作为备选**）|

**可用的上传序列**（已实测成功）:
```cpp
void* buf = g_origBufferCreate(dev, 0, size, stride, /*usage*/0, /*flags*/0x88);
void* p = nullptr;
u64 cap = g_origBufferMapMode(buf, &p, 3);   // cap == size
memcpy(p, data, size);
g_origBufferUnmapRange(buf);                 // 引擎自己 staging + GPU 拷贝 + fence
```

**已抓到的特征码**（riprel 已通配，`ResolveFn()` 先试特征码再回退 RVA）:
```
GpuBufferCreate   4C 8B DC 48 83 EC 68 8B 84 24 90 00 00 00 4C 8B D1 49 89 53 B8 33 C9 49 89 4B C0
GpuBufferMapMode  48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 60 48 8B 05 ? ? ? ? 48 33 C4
GpuBufferUnmapRange 40 53 48 83 EC 50 48 8B 05 ? ? ? ? 48 33 C4 48 89 44 24 40 48 8B 91 A0 00 00 00 48 8B D9 48 03 91 80 00 00 00
```

`GfxDevice*` 从 `GpuBufferCreate` 的第一次真实调用里捕获（`rcx`），已改为**无条件保存**。

---

## 4. G1M 格式（本次逆向确认）

```
_M1G 9300 | FM1G 2400 | SM1G 2300 | MM1G 0200 | GM1G 5400(=G1MG) | LLOC(碰撞)
```

**段表**：起点在 `GM1G + 0x30`，每项 `{u32 id, u32 size, u32 count}`，
**size 包含 12 字节头，段与段连续**。不能靠扫 ID 字节（数据里全是假阳性）。

**必须走链验证**：
```
0x10001 @0x8674 size=0x90     → +0x90  = 0x8704  ✓ 0x10002
0x10002 @0x8704 size=0xC8     → +0xC8  = 0x87CC  ✓ 0x10003
0x10003 @0x87CC size=0xBB4    → +0xBB4 = 0x9380  ✓ 0x10004
0x10004 @0x9380 size=0x1A0144 → += 0x1A94C4      ✓ 0x10005
0x10005 → 0x10006 → 0x10007 → 0x10008 → 0x10009
```

| 段 | 内容 |
|---|---|
| `0x10002` | 材质 |
| `0x10003` | shader 参数 |
| `0x10004` | **顶点流**（原始顶点数据）|
| `0x10005` | 顶点布局（**每个 submesh 一条 92 字节记录**，不是 8 字节元素 —— 早期按 8 字节解是错的）|
| `0x10007` | **索引缓冲**（原始索引数据）|
| `0x10008` | **submesh 表，14 × u32** |
| `0x10009` | mesh group |

**`0x10008` 关键字段**（14 个 u32 里）：
- `field[11]` = **顶点数**
- `field[13]` = **索引数** ← 就是 draw 的 `IndexCount`

**四重交叉验证**（YoRHa Uniform `0xED9B4309.g1m`, sub[2]）：
```
G1M field[11] = 26300  ×  stride 56  = 1,472,800  = .vb 文件大小  ✓
G1M field[13] = 132081 ×  2 (u16)    =   264,162  = .ib 文件大小  ✓
Buffer +0x58  = 1,467,928 ≈ 网格本体
draw count    = 132081  = field[13]                              ✓
```

---

## 5. 导出工具

`D:\project\python\CaulyKan\nioh3_modder\g1m_export_meshes.py`

```powershell
cd D:\project\python\CaulyKan\nioh3_modder
py g1m_export_meshes.py -o <file.g1m>
```
- **必须在 modder 目录下跑**（要 import `lib_fmtibvb`，`-I` 隔离模式会失败）
- 输出到 `<g1m 同名子目录>\`，每个 submesh 一对 `<n>.vb` / `<n>.ib` / `<n>.fmt`
- 默认就写缓冲；`-n/--no_buffers` 是**关掉**它
- `.fmt` 内容是 D3D12 输入布局，可直接核对顶点字节顺序

例（目标网格）:
```
D:\project\c++\Nioh3-Plugins-V3\plugins\MeshTokenProbe\_g1m_export\0xED9B4309\2.vb = 1,472,800
                                                                       2.ib =   264,162
                                                                       2.fmt: stride 56, trianglelist,
                                                                              DXGI_FORMAT_R16_UINT,
                                                                              POSITION R32G32B32_FLOAT @0,
                                                                              BLENDWEIGHT R16G16B16A16_FLOAT @12
```

---

## 6. 插件现状

**位置**: `D:\project\c++\Nioh3-Plugins-V3\plugins\MeshTokenProbe\`
**产物**: `build\bin\Release\MeshTokenProbe.dll`（约 1,067,008 字节）
**部署**: `E:\SteamLibrary\steamapps\common\Nioh3\plugins\`

| 文件 | 作用 |
|---|---|
| `main.cpp` | 全部逻辑（约 1250 行）|
| `MeshTokenProbe.ini` | 配置（**纯 ASCII**，中文会 corruption）|
| `g1m_layout.py` | G1M 段链 + submesh 计数 + `0x10005` 布局 dump |
| `analysis\ktgl-token-mesh.md` | token 层早期逆向笔记 |
| `README.md` | 用法 |

### 已实现功能
1. 挂 7 个 token 处理器 + 2 个 buffer API 探针
2. 聚合式 draw 表（8192 行分片、原子状态机、按 count/stride/start/ib/vb 去重），dump 到 CSV + 日志
3. `Skip=<count>:<stride>[:<start>]` 把某行 count 置 0（**实测有效**，衣服消失）
4. `Replace*` 用另一个已有网格的缓冲替换（受共享池限制，基本无用）
5. **`Own*` 自建几何**：读 `_vb.bin`/`_ib.bin` → 建 Buffer → 上传 → 绑定替换 + 计数改写
6. `ProbeArgs=N` 抓 API 参数
7. 全程 `try/catch(...)` + **`/EHa`**（否则 catch 不到 SEH 访问违例）

### ini 关键项
```ini
Enabled=1
Hotkey=F9
MinCount=64              ; 过滤 UI 小网格
SkipEnabled=0
Skip=
ReplaceEnabled=0
ReplaceFrom=132081:56
ReplaceWith=
ProbeArgs=0              ; 探针关掉才能读到干净的函数序言
OwnEnabled=1
OwnVertexStride=56
OwnIndex32=0
OwnSwapVb=1              ; 二分用：单独关掉一边
OwnSwapIb=1
```
`Skip` / `Replace*` / `Own*` / `OwnSwap*` 都在每次 dump 时**热加载**，改 ini 等 10 秒或按 F9 生效，不用重启。

---

## 7. 已踩过的坑（务必保留）

| 坑 | 现象 | 处理 |
|---|---|---|
| 事后改 Buffer 字段 | **引擎崩溃** | `+0x50` / `+0x6C` 由引擎维护，**只能读不能写** |
| `GpuBufferUnmap` 配 `MapMode` | AV 崩溃，`catch(...)` 吞成 "unknown exception" | 用 `GpuBufferUnmapRange` 0x4DE8C |
| VB 偏移未清零 | 绑定成功但画面空白 | 替换时同时写 `payload[1] = 0` |
| `fromVb` 自我污染 | `from` 和 `with` 变成同一个指针后永久失配 | 采样值等于自己的缓冲时不写入 |
| 3C/3D 钩子的开关条件 | `OwnEnabled=1` 但 `ReplaceEnabled=0` 时整段跳过 | 改成 `replaceEnabled \|\| ownActive` |
| 探针开着时读函数序言 | 入口是 `E9 rel32`（被自己 hook 了）| 用 `ProbeArgs=0` 干净启动再抓特征码 |
| 特征码太短 | 匹配 2 处 → 回退 RVA | 加长到含独特指令（如 `mov rdx,[rcx+A0h]`）|
| 签名写进 ini | 用户明确否决 | **不要**再往 ini 写 `Sig*`，特征码写在源码里 |
| ini 中文 | 被 `WritePrivateProfileStringA` 写成 ANSI 乱码 | ini 保持纯 ASCII |
| 游戏运行时拷 DLL | `cmake -E copy` 失败 MSB3073 | 不是编译错误；产物已在 `build\bin\Release\`，关机后手动拷 |
| 日志被占用 | `Move-Item` 失败 | 不影响，按时间过滤读取 |

---

## 8. §8 执行结果：`create 参数`论已被证伪（2026-11-18 20:20）

### 做了什么
按原计划把 `HookBufferCreate` 改成「先调原函数，再**对每一次调用**打印
`p2 / size / stride / usage / flags / 返回值`」，并额外打印返回对象的两项类标识：

- `vt_rva` = `*(u64*)result - 模块基址`（基址每次启动都变，所以按 RVA 打）
- `kind` = `*(u32*)(result+8)`

> 更正：`kind` **不能当类标识**。后来在堆里扫同一 vtable（`0x38F6770`）的 1475 个对象，
> 其中 1195 个 `kind=2`、214 个 `kind=1`，还有几十种其它值 —— 它只是对象里的某个字段
> （计数/用途之类）。判类只看 `vt_rva`。

已编译并部署（游戏运行中 `cmake` 的 copy 步骤报 MSB3073 是正常现象，产物在
`build\bin\Release\`）。上限 `kCreateLogLimit = 200000` 仅用于防日志爆盘。

### 结果（一次启动，已进场景且换装替换生效）
```
create 行数：65，全部落在 20:08:22.7 – 20:08:59.8（引擎初始化阶段）
65/65 条：vt_rva = 0x38E5EF0  kind = 1        ← 全部是"我们建的"那个类
参数分布：usage=0 与 usage=2 都有；stride 4/8/12/16/20/24/28/32/52/108；flags 8/128/136
```

- 衣服 VB = `0x1A9AA504850`，**不在任何一条 create 的返回值里**；
- 20:08:59 之后直到换装生效，**再没有任何一次 `GpuBufferCreate`**，而同一时刻场景里
  209 行 draw 全都在正常绘制；
- 结论：**"返回值等于 from vb 的那条 create"根本不存在**。`GpuBufferCreate` 不是网格
  VB 的产地，所以 §8 假设的「三个参数里有一个错」不成立 —— 调哪个都到不了引擎那个类。

附带证伪：备选 1 的 `usage=2` 不可行 —— 活体实测 `usage=2, size=1024, stride=56`
返回 **NULL**。

### 3C 到底需要什么（反汇编 RVA 0x116260 得出）
原文"3C 会对 buffer 调虚函数取 D3D12 视图"**不对**。处理器**直接读对象字段自己拼**
`D3D12_VERTEX_BUFFER_VIEW`：

```
BufferLocation = [obj+0x50] + [obj+0x40] + tokenOffset
SizeInBytes    = [obj+0x58] - tokenOffset
Stride         = token 头部 >> 24
辅助调用参数：rdx=[obj+0x10]  r8=[obj+0x20]  r9d=([obj+0x20]&0x0AC3)|[obj+0x48 低 dword]  arg5=[obj+0x28]
```

同一帧、同一绘制的实测对比：

| 字段 | 引擎衣服 VB（class `0x38F6770`, kind 2） | 我们建的（class `0x38E5EF0`, kind 1） |
|---|---|---|
| `+0x08` | `2` | `1` |
| `+0x10` | `0x1A8F98D7E50`（D3D12 资源/池对象） | **`0`** |
| `+0x40` | `0x0C45C00000`（VA） | **`0`** |
| `+0x48` | 低 dword `0`，高 dword `0x38` (stride) | 同 ✓ |
| `+0x50` | `0x00EFD070`（池内偏移，与 +0x40 相加成 VA） | **`0`** |
| `+0x58` | `0x167920` = 1,472,800 (**size**) | **`0x1A8E20818E0`（一个堆指针！）** |
| `+0x60` | `1` | `0x1A8CF6B7D40` |
| `+0x78` | `0x167920`（size 再存一份） | `0` |

→ 我们这个对象交给 3C，算出的 `BufferLocation` 是垃圾指针、`SizeInBytes` 是垃圾长度，
绑定和绘制都"成功"，但 GPU 读到的地址无效 → **画面空白**。

**所以根因是"字段语义/布局不同"，不是"虚函数取不到视图"。** 换参数换不出这两个字段。

### 为什么换参数也没用
- `GpuBufferCreate`（RVA 0x82A690，薄壳）→ 实现在 `0x4E828`，全程只产出 **GPU 层裸 buffer
  `0x38E5EF0`**，`usage` 只是选一张 12 字节表（`0x7FF6407BA260`，实际位置随基址变），
  不改变类；
- 网格 VB/IB 是 **KTGL 层的池对象**（VB `0x38F6770`、IB `0x38F6790`），带 VA/池偏移/size，
  和裸 buffer 不是一个工厂：它们 8 个一组连着放（`+0xC0` 一个槽），是启动期一次性分配的池；
- 池对象的 `+0x10` 指向一个共享的大分配（VB 与 IB 的 `+0x10` 是同一个指针），
  `+0x18` 指向该 buffer 的描述（`+8` = size）。

### 下一步（按性价比）
1. **借用引擎池对象**（即原文备选 3，现在有字段依据）：拿一个 class `0x38F6770` 的 VB 包装，
   把我们的数据写进 `+0x40 + 0x50` 指向的池内存，再把 token 指过去 / 或直接不换绑定。
   容量受该池槽 size（`+0x58`）限制，但类、VA、stride 天然正确。
2. **找 KTGL 池的分配函数**：定位给 `+0x40/+0x50` 赋值的代码，即可按任意大小申请池槽，
   才是"任意拓扑"的正解。
3. `Skip` / `Replace*` / 现有识别与计数改写代码全部保持不变。

---

## 8.1 池对象的构造器已解出（2026-11-18 20:45）——方案 2 的答案

### 怎么抓到的
在**当前衣服 VB 槽**（`from vb`）的 `+0x10 / +0x40 / +0x50 / +0x58` 上各下一个硬件写断点，
按一次 F10（外形刷新）让引擎重建这套网格，命中记录直接给出写入者：

| 命中 RIP | 指令 | 实际写入 |
|---|---|---|
| `+0x62E2FA` | `mov [rcx+10],rdx` | `+0x10` = 资源 |
| `+0x62E337` | `mov [r14+40],rax` | `+0x40` = VA |
| `+0x62E386` | `mov [r14+50],rax` | `+0x50` = 同一次 |
| `+0x62E398` | `mov [r14+58],rax` | `+0x58` = size |

（CE 的硬件写断点记录的 RIP 是**写入指令的下一条**，所以上表按 -4 还原。）

### 构造器：RVA **`0x62E2E1`**（基址 `0x7FF63CBD0000` → `0x7FF63D1FE2E1`）
```asm
and  dword [rcx+08], 0
lea  rax, [7FF6404C6770]        ; VB view 的 vtable
mov  [rcx], rax                 ; this->vtable = 0x38F6770（IB 是 0x38F6790）
mov  r14, rcx
mov  [rcx+10], rdx              ; this->资源 = 第2参
mov  rdi, r9
mov  rax, [rdx]
mov  rcx, rdx
mov  rbx, r8
mov  rsi, rdx
call [rax+08]                   ; 资源->AddRef()
and  qword [r14+18], 0
and  qword [r14+30], 0
and  qword [r14+38], 0
mov  [r14+20], rbx              ; this->+0x20 = 第3参（调用方传的是 this+0x88）
mov  [r14+28], rdi              ; this->+0x28 = 第4参（调用方传的是 this+0x8C）
mov  rax, [rsi]
call [rax+58]                   ; 资源->GetGPUVirtualAddress()  ← vtable index 11
mov  rdx, [rsp+50]              ; 第5参 = 描述结构
mov  r9d, 1
mov  [r14+40], rax              ; this->+0x40 = GPU VA
mov  r8d, [rdx+18]
cmp  r8d, r9d
sete al
mov  [r14+64], al               ; +0x64 = (desc->+0x18 == 1)
mov  cl,  [rdx+1C]
mov  al,  [rsp+58]              ; 第6参低字节
mov  [r14+65], cl               ; +0x65 = desc->+0x1C
mov  [r14+66], al               ; +0x66 = flag
test cl, cl
jne  ...                        ; desc->+0x1C != 0 时跳过下面两行
cmp  r8d, r9d
mov  eax, r9d
mov  ecx, 0AC3h
cmove eax, ecx
mov  [r14+48], eax              ; +0x48 = (desc->+0x18 == 1 ? 0x0AC3 : 0)
and  dword [r14+4C], 0
mov  rax, [rdx+08]
mov  [r14+50], rax              ; +0x50 = desc->+0x08  (池内字节偏移)
mov  rax, [rdx+10]
and  qword [r14+70], 0
and  qword [r14+78], 0
mov  [r14+58], rax              ; +0x58 = desc->+0x10  (size)
mov  [r14+60], r9d              ; +0x60 = 1
```

### 签名的含义（和 3C 的读取完全对上）
```
void Init(View* this,            // rcx
          ID3D12Resource* res,   // rdx  → 用来取 GPU VA
          void* p88,             // r8   → 调用方传 this+0x88
          void* p8C,             // r9   → 调用方传 this+0x8C
          const Desc* desc,      // 第5参（栈）：{+0x08 offset, +0x10 size, +0x18 type, +0x1C flag}
          uint8_t flag)          // 第6参低字节
```
3C 读 `VA = [0x50]+[0x40]+offset`、`size = [0x58]` —— 正好是这里写的字段，
所以**只要用这个构造器建 view，3C 就能拿到正确的 VA 和 size**。

### 这也解释了之前所有现象
- `GpuBufferCreate` 产出的是 **GPU 层裸 buffer**（0x38E5EF0），没有 `+0x40/+0x50` 语义；
- 网格 VB 是 **KTGL view**（0x38F6770），字段由上面这个构造器填；
- 两者桥接的钥匙是 `ID3D12Resource*`（`res->GetGPUVirtualAddress()`）。

### 实现路线（任意大小可换）
1. `GpuBufferCreate(size, stride, 0, 0x88)` + `MapMode/UnmapRange` 上传（**现有代码已可用**）；
2. **取出 ID3D12Resource** —— 已定位：**我们 GpuBuffer 的 `+0x18` 就是它**
   （vtable 落在 `D3D12Core.dll`，和引擎 view 的 `+0x10` 是同一类对象；
   注意 `+0x10` 对两种实例都是 0，不是资源）；
3. 准备 0xC0 的 view 对象（自己分配或复用引擎池槽），调 `base+0x62E2E1`：
   `Init(view, res, view+0x88, view+0x8C, &desc{+0x08 offset=0, +0x10 size=字节数, +0x18 type, +0x1C flag}, 0)`；
4. 把 3C/3D token 的 buffer 指针换成这个 view（现有替换代码保持不变）。
5. **仍缺的三项**：
   - IB view 的构造器（IB vtable 是 `0x38F6790`，是另一个函数；用同样的写断点法在
     `from ib` 槽的 `+0x10/+0x40/+0x48/+0x58` 上再抓一次 F10 即可）；
   - `desc->+0x18` / `desc->+0x1C` 的取值（引擎 VB 的 `+0x48` 低 dword = 0，
     说明 `+0x18 != 1`，即不写 `0x0AC3`；`+0x1C` 影响该写入是否发生）；
   - 伪造 view 会不会被引擎析构（若会，改为复用引擎池里的槽对象）。

### 教训（务必记住）
**不要对未知虚表槽乱调用。** 我在自建 buffer 的 `vt[+0x58]` 上试调了一次（返回 0），
随后该对象字段被清零、游戏进程退出 —— 那槽很可能是释放/引用计数类函数，直接把它释放了。
读字段安全，调未知虚函数不安全。

**调用前先算对 RVA。** 第二次崩溃是我把构造器 RVA 记成 `0x162E2E1`（正确 `0x62E2E1`），
`base + rva` 落到无关函数上、还带 6 个参数调用 → 进程退出。
规则：地址 = 模块基址 + RVA，调用前先在 `基址+RVA` 处 disassemble 确认字节
（入口应是 `48 83 EC 20`），不要凭记忆写偏移。

---

## 8.2 已实现：VB 的 KTGL view（2026-11-18 21:10）

### 关键约束（必须遵守）
**引擎调用只能发生在引擎自己的线程里。** 我从 CE 的远程线程调过构造器 —— 直接崩。
KTGL 那条路径不是线程安全的。现在的实现把构造器调用放在 **3C token 处理器内部**
（`SynergisticDispatcherTask` 回放线程），这是引擎本来就在处理绘制的地方。

### 代码
- `kRvaKtglViewInit = 0x62E2D0`（**含 `push r14` 的真实入口**；`0x62E2E1` 是入口内 0x11 处，
  从那里进会跳过 `push r14`，第 5 个参数读成栈垃圾 → AV）
- `kGpuBufferResource = 0x18`：我们 GpuBuffer 里的 `ID3D12Resource*`
- `EnsureOwnView(buffer, reference)`：在 3C 里首次命中时建一次 view
  - `desc = {offset=0, size=顶点数*stride, type=0, flag=0}`
  - 调 `Init(view, res, view+0x88, view+0x8C, &desc, 0)`
  - 再把引擎 view 的标量字段（`+0x48/+0x4C/+0x64..`）抄过来，让两者在这些字段上一致
  - 用**插件静态缓冲区**（0x100 字节）放 view，不分配、不释放
- 开关：`OwnView=1`（ini），关掉即回到"直接绑裸 buffer"的旧行为
- 日志：`own view built - view=… res=… size=… | ours +40/+48/+50/+58 | ref +40/+48/+50/+58`

### 结果：✅ 画面正常（2026-11-18 21:49）
喂进原网格本身时，衣服**正常显示**，`swapped vb/ib` 持续增长。

```
own IB view built #1 - VA=0x1FAA3B0000 size=264162 fmt=57 (ref VA=0xF2CEE6570 size=264162 fmt=57)
own view built    #1 - ours +40=1FAA240000 +58=167920      (ref +40=F45C00000 +58=167920)
upload verify ok (4096 of 1472800 / 264162 bytes compared)
```

### IB 侧：3D 处理器要的是现成的 IBV，不是字段拼装
反汇编 RVA `0x114A20`：
```asm
lea  rdx,[rbx+40]                 ; &obj[0x40] 直接当 D3D12_INDEX_BUFFER_VIEW
mov  rcx,[rdi+580h]
call [rax+158h]                   ; IASetIndexBuffer
```
所以 IB 对象必须是：`+0x40` BufferLocation(8B)、`+0x48` SizeInBytes、`+0x4C` Format
（引擎那套是 `VA=0xF46AF9710 / size=264162 / fmt=57`，57 = `DXGI_FORMAT_R16_UINT`，
32 位索引是 42 = `R32_UINT`），另外 `+0x10` 放资源、`+0x20` 指向一个 flag dword、
`+0x28` 指向 shadow 指针。

实现：**克隆引擎的 IB view（0xC0 字节）+ 只替换 IBV 三字段和 `+0x10/+0x20/+0x28`**，
不必找 IB 的构造器。裸 buffer 那三个字段是 0 → 索引长度 0 → 三角形全退化，这才是
"衣服消失"的直接原因（和 VB 无关）。

### 两个必须记住的坑（都真实踩过）
1. **取虚函数地址要解引用两次**：`GetGPUVirtualAddress` 在 `*(*(res) + 0x58)`，
   写成 `*(res + 0x58)` 会取到对象内部数据当函数指针 → 调用 → 访问违例 → 被
   `catch(...)` 吞掉 → **静默失败、连日志都没有**。现在每个提前返回都会打印原因。
2. **view 必须跟着引擎的 view 走**：引擎运行中会重建/换掉 view 对象（同一行会换到
   另一个对象）。缓存必须比对参照指针，变了就重建，否则一直用已释放资源的旧 VA。
   参照要用 **token 里当帧携带的指针**（`bound`），不能用学习到的 `fromVb` ——
   一旦改写绑定，`fromVb` 就再也采不到引擎的新 view 了。

### 现在的可用配置
```ini
OwnEnabled=1
OwnVertexStride=56      ; 必须等于目标行的 stride（顶点格式由 shader 固定）
OwnIndex32=0
OwnSwapVb=1
OwnSwapIb=1
OwnView=1               ; 1 = 建 view（必须开，否则 3C/3D 读到空字段）
OwnViewMode=1           ; 2 = 诊断用：克隆引擎 view，验证"绑定是否生效"
ProbeArgs=0
```
**下一步（真正的目标）**：把 `MeshTokenProbe_vb.bin` / `_ib.bin` 换成改过的网格 ——
顶点数/索引数/拓扑任意（stride 仍须 56）。绘制次数与 IBV size 都会自动用我们的值。

### 拓扑自由度已实测验证（2026-11-18 22:05）
三组对照，画面结果都符合预期：

| 测试 | 顶点 | 索引 | 结果 |
|---|---|---|---|
| 基线 | 原网格 26300 点 | 原 132081 | 衣服正常 |
| 顶点缩放 1.5× | 位置绕质心放大 | 原 132081 | **衣服明显变大** ✅ 顶点数据生效 |
| 缩放 + 索引减半 | 1.5× | 66042（一半） | **1.5 倍大小但缺一半** ✅ 索引数/拓扑由插件决定 |

最后一行是决定性的：引擎那一行仍然是 132081，而实际绘制的三角形数变成了我们给的 66042 ——
说明 draw token 的 count 改写、IBV 的 SizeInBytes、以及绑定替换三者同时生效。

### 喂自己的网格
1. 用 `g1m_export_meshes.py` 导出目标 submesh，得到 `<n>.vb` / `<n>.ib` / `<n>.fmt`
2. 确认 `.fmt` 里 `stride: 56`（必须和目标行一致，顶点格式由 shader 固定）
3. 拷成 `plugins\MeshTokenProbe_vb.bin` / `_ib.bin`
4. **按 F9 热重载**（`Hotkey`），不用重启游戏。日志确认：
   ```
   own mesh reload requested
   own mesh ready - <N> verts (56 B stride), <M> indices -> vb=0x… ib=0x…
   own view built    #2 - … +58=<N*56>
   own IB view built #2 - … size=<M*2> fmt=57
   ```
   文件没变时按 F9 只打印 `own mesh reload - files unchanged`。
5. 画面上就只有你给的那份几何，不再受引擎网格限制。

**实现要点**：view 用了两个槽交替放置（`storage[2][0x100]`）。3C/3D 处理器在
`token 指针 == ctx 缓存` 时会**跳过绑定**，所以原地重建同一个地址不会让 GPU 重新绑定；
换槽让指针变化，才会真正重绑。

### 本次代码改动
- `HookBufferCreate`：先调原函数，之后每次调用都打印参数 + 返回值 + `vt_rva` + `kind`；
- `UploadBuffer()` 未改（类错了，改参数无意义）。

### 验收标准（不变）
```
own mesh ready - 26300 verts (56 B stride), 132081 indices -> vb=0x…
replace ON (own geometry), from 132081:56 vb=0x… -> with 0:56 vb=0x…
swapped vb=… ib=… draws=…        ← 持续增长
```
且**画面正常**（因为喂进去的就是原网格本身）。之后把 `_vb.bin`/`_ib.bin` 换成新网格即可，
**顶点数/索引数/拓扑任意**。

### 用资产哈希（g1m 文件名）定位要替换的行
`.g1m` 的文件名就是资产哈希（如 `0xED9B4309.g1m`）。2026-11-21 起插件直接读取
`ModelData` 的 VB/IB 描述块定位部件，配置 `Model=0x<哈希>` 即可，不再需要用几何尺寸反推；
实现与验证见 `mesh-identification-plan.md` 顶部。下面的方法仅保留为早期调试记录：

1. 拿到原版资产（`.g1m.original`，或从游戏包体提取）
2. 导出它的 submesh：
   ```powershell
   cd D:\project\python\CaulyKan\nioh3_modder
   py g1m_export_meshes.py -o <临时目录>\0xED9B4309.g1m
   ```
3. 读 `<n>.fmt` 的 `stride:`，索引数 = `ib 大小 / 2`，得到该 submesh 的 `count:stride`
4. 在 `MeshTokenProbe_draws.csv` 里按这个 `count:stride` 找行 —— 就是它

实测（2026-11-18）：

| | 原版 `0xED9B4309` | 改过的 mod |
|---|---|---|
| submesh 2 vb | 535,976 B = **9571 顶点** | 1,472,800 B = 26300 |
| submesh 2 ib | 91,422 B = **45,711 索引** | 264,162 B = **132,081** |
| stride | 56 | 56 |
| 对应绘制行 | **45711:56** | 132081:56 |

**这也解释了"关掉 LooseFileLoader 就替换不到"**：换一份 g1m 内容，索引数就变了，而
`ReplaceFrom` 匹配的是"当前真实绘制的那一行的 count:stride"，不是资产 ID。换 mod、
换服装之后必须按上面的方法重新取一次行号。另外 `count:stride` 无法区分同尺寸的多个
实例（例如 rank 98 / 474 都是 45711:56），这类情况要靠 `start` 字段或逐个试。

### 热键行为（F9，实测有效）
一次按键同时做三件事，全部不需要重启：
1. dump 绘制表（写 `MeshTokenProbe_draws.csv`）
2. 重读 ini 的 `ReplaceFrom` / `ReplaceEnabled` / `Own*` / `Skip`（变化时清空已学指针）
3. 检查 `MeshTokenProbe_vb.bin` / `_ib.bin` 是否变化，变了就重建 buffer 并换 view 槽位

文件没变时只打印 `own mesh reload - files unchanged`，所以"按了没反应"是正常的。
实测：把顶点缩到 0.6× → 按 F9 → 画面立刻变小，无需重启。

---

## 9. 复现环境

- 游戏: Nioh 3 v2.0.2.0, `Nioh3.exe`
- 模块大小: ~87,011,328 字节（base 每次启动变化，**不要硬编码绝对地址**）
- 构建: CMake + VS2026, C++23, `/MT`, vcpkg
  ```
  cmake --build build --target MeshTokenProbe --config Release
  ```
- 部署: 关闭游戏后拷 `build\bin\Release\MeshTokenProbe.dll` 到 `<游戏>\plugins\`
- 日志: `<游戏>\logs\MeshTokenProbe.log`、`MeshTokenProbe_draws.csv`
- CE 工作流: `cheatengine-mcp-server` 可直接读写进程内存 + 反汇编，本次所有布局结论均由此得出
