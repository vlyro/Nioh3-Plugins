# 贴图绑定逆向记录（Nioh3 2.0.2.0）

> 历史实验：本文讨论直接改写贴图 token。现行方案在 draw 作用域内选择描述符复制源，见[材质表路由](texture-table-routing.md)。高槽位的最终读取由 PS 反射确认，不等于证明某条 token 是其唯一来源。

本文记录本轮 CE 调查已确认的结构、采样方法和实验结论。所有 token 实验代码已撤回；
本文只作为以后重新设计时的参考，不代表当前插件启用了这些路径。

## 结论先行

- `0x44` 是这批武器 draw 可确认的材质绑定 token，payload `+0x18` 是源 SRV CPU descriptor。
- `0x54` 虽然是合法的贴图 view token，但不是这三个武器 draw 的主绑定入口；按它实现后接管为 0。
- `0x55/0x5D` 是拥有另一组 view 布局的高槽位候选。实验没有任何成功接管，不能据此认定它们就是
  mod 的 `t16/t17/t18` 绑定。
- `0x44` 的自然入口会处理全场景材质。没有按描述符做正/负缓存时，FPS 可从 50–70 降到 7–15。
- 最后实现的“源 SRV + 槽位”缓存只完成了构建和现有单元测试，**没有经过机内验证**，代码已删除。
- 接管计数、`built/applied`、hook 安装成功都不等于画面正确或性能合格。

## 通用地址与解析方式

以下地址均为 `Nioh3.exe` 的 RVA，不要复用某次启动的绝对地址。

| 项目 | RVA / 说明 |
|---|---|
| token 表 | `0x3C02220` |
| token 数 | 185，按 opcode 索引的函数指针数组 |
| `6A` indexed draw | `0x1167D4` |
| `3C` vertex bind | `0x116260` |
| `3D` index bind | `0x114A20` |
| `44` 材质绑定 | `0x115A70` |
| `54` 贴图 view | `0x115084` |
| `55` 高槽位候选 view | `0x815DB0` |
| `5D` 高槽位候选 view | `0x823534` |
| 通用材质绑定 helper | `0x115B9C` |
| 单项描述符复制 helper | `0x115DE8` |

`115DE8` 最终调用 device vtable `+0xC0`，即 `CopyDescriptorsSimple`，每次复制一个 SRV。
解析顺序应保持：特征码 → token 表 → RVA + 入口字节校验。游戏更新后，旧特征码失败时打印入口字节。

典型 token 函数参数为 `ctx, stream`，其中 `stream` 指向当前 payload 指针。不同 token 的 payload
长度不同，不能仅按某个字节在流中出现就认定它是 token；必须结合前后边界、指针形状和 handler 验证。

## 目标 draw 与采样坐标

本轮使用的三个武器部件：

| 部件 | `6A` index count |
|---|---:|
| 刀身 | 468 |
| 刀柄 | 9834 |
| 刀鞘 | 48648 |

`6A` payload 已确认：

```text
+0x00  u32 header（低字节 0x6A）
+0x0C  u32 startIndex
+0x10  u32 indexCount
```

有效冻结样本开头为：

```text
6A 00 03 00 00 00 00 00 0D 5A 00 00 00 00 00 00 08 BE 00 00 23 00 00 00
```

其中 `0xBE08 = 48648`，对应刀鞘。

## `0x44`：已确认的主材质绑定

### payload

在目标 draw 附近的命令流中，`3D/3C` 后可找到 `0x44`。已验证的字段：

| 偏移 | 含义 |
|---|---|
| `+0x00` | header，低字节 `0x44`，`header >> 16` 为槽位 |
| `+0x04` | 材质相关指针对象 |
| `+0x18` | 源 SRV CPU descriptor handle |

实验中 `t0` 到 `t4` 的候选可以按 `0x20` 的间距连续出现。槽位和源描述符指向的原资源必须
同时匹配，不能只凭 `0x44` 字节或槽位替换。

### helper 与缓存行为

`115A70` 最终调用 `115B9C`。后者实测使用：

- `EDX`：stage，目标材质路径为 4；
- `R8D`：槽位；
- `R9`：解析后的材质 view；
- view `+0x3E` 的第 15 位选择 `+0x18` 或 `+0x20` 的描述符；
- view `+0x48` 还参与另一条状态/描述符链；
- 最终仍通过 `115DE8` 复制一项描述符。

材质不变时，helper 会命中 context 快路径，`0x44` 和 `115B9C` 都可能长时间不再执行。
因此只 hook 入口不能保证当前材质立即改变。实验中采用的方式是：首次 draw 发现原资源后，
在同一 replay 线程调用原始 `0x44` handler 重放一次，让当前 context 采用新描述符。

日志曾确认 `t0–t4` 共 10 条规则执行过 `material token applied/replayed`，`wrongBind=0`。
这证明了替换路径可执行，但没有完成画面和 FPS 验收。

## `0x54`：合法 view，但不是这批 draw 的主入口

一个有效样本的 payload 为：

```text
u32 header       // 低字节 0x54，header >> 16 为槽位
u64 view         // payload +0x04
```

该 view 样本字段：

| 偏移 | 含义 |
|---|---|
| `+0x10` | 0 |
| `+0x18` | `ID3D12Resource*` |
| `+0x20` | `view + 0xB0` |
| `+0x28` | `view + 0xB4` |
| `+0x58` | 源 SRV CPU descriptor |
| `+0x88/+0x90` | 0 |

view 可按 0x100 字节研究；`+0x20/+0x28` 这类内部自指针在克隆时必须重定位。
`+0xC0` 指向 view 外，`+0xF8` 指向 `view+0x100`，不要当作内部指针调整。

关键反证：冻结目标刀鞘 draw 后，其前 64KB 命令流里只有一条无关的 `0x54`，且没有任何 mod
原资源。这解释了为什么 `0x54` hook 安装成功、调用频繁，却始终 `texToken=0/0/15`。

## `0x55/0x5D`：高槽位候选，关联尚未证明

这两类 token 在高槽位扫描中出现，并具有贴图 view 结构。它们只能作为以后调查的候选。

| 项目 | `0x55` | `0x5D` |
|---|---|---|
| handler RVA | `0x815DB0` | `0x823534` |
| 源 SRV | view `+0x58` | view `+0x60` |
| 资源 | view `+0x18` 直接是资源 | view `+0x18 = view+0x90`，`[view+0x90]` 是资源 |
| 典型自指针 | `+0x20 = view+0xB0`，`+0x28 = view+0xB4` | `+0x18 = view+0x90` |

`0x55` 的 `+0x18` 指向 D3D12 资源；`0x5D` 的 handler 先取 `rax=[view+0x18]`，再取
`r14=[rax]` 作为资源，并使用 `rax+0x20` 作为状态指针。

机内实验结果：**view 接管为 0，且出现 10–15 FPS**。这两个 hook 随后被禁用。不要根据 header
中的 `t16/t17/t18` 就直接替换，仍需证明 stage、原资源以及目标 draw 的对应关系。

## SRV 记录与替换资源

原资源身份不能只靠地址猜测。实验仍依赖首次 draw 的 PSO/Root Signature 反射来建立：

```text
原 ID3D12Resource + ps-tN -> [TextureN] 替换资源
```

插件原来的 `g_originalSrvMutex + g_originalSrv + g_frozenSrv + g_srvRecords` 用于
`FindShaderResourceViewResource`，应继续作为查询来源，不要重提定长替代表方案。

自己的替换 SRV 可以放在非 shader-visible `CBV_SRV_UAV` heap，作为 `CopyDescriptorsSimple`
的源。不能另外绑定第二个 shader-visible heap 来覆盖引擎的整张表。

供 CE 调试参考：本次构建的 `SrvRecord` 大小为 64 字节，记录数组以
`(descriptor >> 5) & 0xFFFF` 起步并线性探测。该布局属于插件实现细节，随时可能变化。

## 正确的 CE 采样方式

非暂停断点只保存寄存器时，随后再读 `RDX` 指向的 payload 经常得到其他 token、float 或全零数据，
因为渲染线程已经继续执行并复用了内存。这次有效流程是：

1. 在 `ApplyModDraw` 按渲染线程设置断点，利用 `RDX=indexCount` 筛选目标；`R9` 是 draw payload。
2. 短暂恢复进程约 50ms，再冻结整个进程。
3. 冻结后读取 `R9` 指向的 `6A`，确认 header 和 count，再扫描其附近的 token。
4. 完成读取后移除断点并恢复进程，最后确认 `list_breakpoints` 为空。

插件 MAP 中记录的是函数相对 preferred load base 的偏移。实际断点地址应为：

```text
实际插件模块基址 + MAP 中函数地址 - preferred load base
```

全内存 AOB 搜索很慢且容易超时；优先从已确认的 draw payload 扫描有限命令流。

## 性能失败记录

| 实验 | 结果 |
|---|---|
| 原每 draw 贴图路径 | 约 50–70 FPS |
| `0x54` | 无接管 |
| `0x44 + 0x55 + 0x5D` | 10–15 FPS，后两者 view 接管为 0 |
| 仅 `0x44`、payload 地址缓存 | 7–15 FPS |
| CE 临时关闭 `TextureTokenReplace` | `texToken` 停止增长，几何吞吐立即恢复 |

主要错误是把每帧变化的 payload 地址当作缓存身份。这样会导致全场景无关材质也反复执行
SRV 查询和全局锁。`built == applied` 且持续增加，正说明在反复建立映射，而不是命中稳定缓存。

最后改成“源 SRV + 槽位”的正缓存与负缓存，目标是：

- 命中目标描述符：直接写自有 SRV 指针；
- 命中无关描述符：直接放行；
- 仅新描述符或资源代际变化时查询全局表。

该版本仅编译、链接和现有测试通过，**没有机内 FPS 或画面验证**，所以不能把方案视为已解决。

## 以后重新实现时的最低要求

1. 先证明目标 token 的 stage、槽位和原资源，禁止只按 opcode 或共享资源猜测。
2. 首次 draw 只做身份发现，替换和重放必须有一次性结束条件。
3. 正缓存和负缓存都按稳定身份建立，并控制全场景 hook 成本。
4. 分开验收：mod 画面、资源重载恢复、`wrongBind=0`、旧路径停止增长、实际 FPS。
5. 分别比较空包、`Enabled=0`、几何单独开启、原贴图路径和候选 token 路径；默认关闭实验开关。
6. 高槽位必须重新定位，不要把 `0x55/0x5D` 的既有结构直接当成已证实答案。
