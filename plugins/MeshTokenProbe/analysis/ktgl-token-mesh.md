# KTGL token 层的网格绘制模型

本文是本插件的技术依据，也是下一步"替换 VB/IB"的施工图。

游戏版本：Nioh 3 `2.0.2.0`（`Nioh3.exe`）。所有地址以 RVA 表示，绝对地址 = 模块基址 + RVA。

> 这些结构来自对 `Nioh3.exe` 的反编译笔记，尚未在本仓库内用运行时数据全量验证。
> 探针的作用正是产出那份验证：如果日志里的 `stride` / `count` / `slotCount` 都是合理值，说明字段读对了。

---

## 1. 为什么绘制不在游戏线程上

主线程走场景绘制列表，做状态比较，把 tok 写进 `KtglContext + 0x3C40` 的环形命令流；写满一段就交给 ring（`KtglCmdStreamFlush`）并由**单线程** `SynergisticDispatcherTask` 重放成 D3D12 调用。

所以：

- 主线程侧：`DrawEmit` → `DrawSubmit` 写 token
- 重放线程侧：`KtglTokenHandlerTable[opcode]` 指向的 handler 执行 token

`KtglTokenHandlerTable` 是一个 **185 项的函数指针数组**，索引就是 opcode。这是定位 handler 最稳的方式——比记 RVA 稳，因为 handler 挪了位置表还指得对。

| 项 | RVA |
|---|---|
| `KtglTokenHandlerTable` | `0x3C02220` |

---

## 2. 四条相关 token

### tok `3C` — `SynTokSetVertexBufferTracked`（`IASetVertexBuffers`）

```
payload 16 B:
  +0  u32 hdr   b0 = 0x3C, b2 = slot (5 bit), b3 = stride
  +4  u32 offset
  +8  u64 buffer        ← 引擎的 Buffer 对象指针
```

handler 落下：`ctx+0x260[slot]` = buffer 对象，`ctx+0x360` = stride，`ctx+0x3E0` = offset，`ctx+0x484[slot]` = 原样保留的 hdr。
内容不变时跳过（所以不是每条 draw 都会带一条 3C）。

### tok `3D` — `SynTokSetIndexBuffer`（`IASetIndexBuffer`）

```
payload 12 B:
  +0  u32 hdr   b0 = 0x3D
  +4  u64 buffer        ← 引擎的 Buffer 对象指针
```

handler 落下 `ctx+0x30` = 当前 IB；同样内容不变时跳过。

### tok `6A` — `SynTokDrawIndexed`（`DrawIndexedInstanced`）

```
payload 20 B:
  +0   u32 hdr      b0 = 0x6A, hi16 = topology
  +4   u32          （重放不用）
  +8   u32          （重放不用）
  +12  u32 StartIndex
  +16  u32 IndexCount
```

重放端等价于 `DrawIndexedInstanced(IndexCount, 1, StartIndex, 0, 0)`。

**这就是 3DMigoto 的 `DrawIndexed` 钩子在这里的落点。** 改 `+16` 就改了这条 draw 画多少。

### tok `69` — `SynTokDraw`（`DrawInstanced`）

```
payload 12 B:
  +0  u32 hdr      b0 = 0x69, hi16 = topology
  +4  u32 StartVertex
  +8  u32 VertexCount
```

重放端等价于 `DrawInstanced(VertexCount, 1, StartVertex, 0)`。改 `+8` 改数量。

---

## 3. SynCtx 字段（探针读的就是这些）

| 偏移 | 含义 | 由谁写 |
|---|---|---|
| `+0x30` | 当前绑定的 IB 对象 | tok 3D |
| `+0x260 + slot*8` | 当前绑定的 VB 对象（每槽） | tok 3C |
| `+0x360` | 当前顶点 stride | tok 3C |
| `+0x3E0` | 当前顶点偏移 | tok 3C |
| `+0x484 + slot*4` | 每槽 hdr（stride 在 b3） | tok 3C |

在 tok 6A 的 handler 里，`rcx` 就是 `SynCtx*`，上面这些字段已经是这条 draw 生效的值——**不需要另外 hook 3C/3D**。这是本插件只挂两个 draw token 的原因：开销更小，也不会被绑定 token 的"内容不变就跳过"干扰。

---

## 4. 探针输出怎么读

一次 dump 长这样：

```
MeshTokenProbe: # | kind | hits | count start | stride off | slots | marker | ib | vb0 | vb1 | vb2
MeshTokenProbe: 0 | 6A | 5120 | 24576 0 | 40 0 | 2 | GBuffer | 0x1A2B... | 0x1A2C... | 0x1A2D... | 0x0
```

判读要点：

- **`count` × 行数** 大致反映这个部件的三角形量
- **`stride`** 是顶点格式的指纹：改了顶点布局 stride 必变
- **`slots`** > 1 说明有多条顶点流（位置 / 蒙皮权重 / UV 分开）
- **`marker`** 把 draw 归到渲染阶段；同一个部件的 GBuffer / 阴影 / 深度是**不同行**，`count` 往往相同、`vb0` 相同
- 换一件衣服再看表：`count` 或 `vb0` 变化的那组行就是那件衣服

---

## 5. 下一步：替换 VB/IB（尚未实现）

探针只改计数。真正的网格替换要自己持有缓冲，这样"尺寸"问题自然消失——引擎那份缓冲完全不用碰。

### 5.1 建自己的缓冲

```
GpuBufferCreate(GfxDevice* dev, u64 p2, u64 size, u32 stride, u32 usage, u32 flags)   RVA 0x82A690
```

- 80 个调用点，是引擎自己的工厂
- `usage`: 0 = DEFAULT（VRAM），2 = UPLOAD（CPU 可见）
- 返回引擎的 `Buffer*` 对象

上传走引擎现成的路径：

```
GpuBufferMap(buf, obj, mode, ...)     RVA 0x4FD84
GpuBufferUnmap(buf)                   RVA 0x4FBD4    → CopyBufferRegion + 提交 + fence 等
```

这条路径 UI 每帧都在用，是热的、稳定的。

### 5.2 在 token 上替换

在 `3C` / `3D` 的 handler 里，把 payload 的 `+8` / `+4` 那个 `u64 buffer` 换成我们自己的对象；在 `6A` 里把 `IndexCount` / `StartIndex` 换成我们的。

**刷新 = 改一组 payload 值**，下一帧生效。没有重载、没有卸载、没有重启。

### 5.3 三个必须先满足的约束

1. **顶点声明不能变。** stride 和属性顺序决定 input layout，它在 PSO 的 0x80 字节 key 里。变了会触发运行时 PSO 重建（不会崩），但如果 VS 输入签名对不上就**不画**。
2. **顶点数不要超过原模型。** 蒙皮是独立的 compute pass，把变形结果写进另一块缓冲（`WritePositionBuffer`），那块的尺寸按原顶点数定。放大就可能越界写。
3. **新网格要落在原包围盒内。** 剔除用的是模型的 AABB；超出去会表现为"模型缺一块"，而不是报错。

第 2、3 条要求"同骨架、同顶点预算内改形状"。这正是大多数换装 mod 的形态——改形状、改权重、改 UV，不换骨架。

### 5.4 如果要突破顶点数上限

需要连带处理：

- 蒙皮输出缓冲（换成我们自己的，尺寸按新顶点数）
- 蒙皮 compute 的派发组数（`ComputeSkinningNodeExecute` 按顶点数算）
- 模型 AABB

这是"换拓扑"的完整代价。建议先用探针把第 1~3 条走通，再决定要不要付这个代价。

---

## 6. 游戏更新后怎么重新定位

1. **先看日志**。插件会打印每个 handler 是从 token 表解析的、还是从 RVA 兜底的：

   ```
   MeshTokenProbe: SynTokDrawIndexed (tok 6A) resolved from the token table: 0x... (rva 0x...)
   ```

   如果是"table"，说明表没动，handler 全部正常。

2. **表也没了**。在 `.text` 里找一张 185 个指针、每个都指向 `.text` 内、且第 0x6A 项所指数组的第 4 个 dword 是 `IndexCount` 形状的数组。实操上更快的是：找一个被 `DrawIndexedInstanced(IndexCount,1,StartIndex,0,0)` 紧随其后的函数，反查它的调用者表。

3. **兜底校验**。每个 hook 都会先读 payload 第 0 个 dword，低字节必须等于期望的 opcode。不匹配就当这条 draw 不存在——所以 RVA 错了也不会读到垃圾当成 draw，日志会显示 0 行。

---

## 7. 未解的问题

- tok `6C`（`DrawIndexedInstanced` 带实例数）和 `6B`（画整个绑定 IB）角色用不用？当前只采样 6A/69。若日志显示的 draw 数明显少于实际，要把 6B/6C 也挂上。
- 多 SynCtx：每个命令上下文一份 `+0x30/+0x260`。当前假设重放线程只操作一个，若出现错乱按 `ctx` 分表即可（在行里加 ctx 字段做 key）。
- `+0x360` 与 `+0x484[slot]` 的 stride 是否总是一致。日志同时输出两者，跑一次就知道了。
