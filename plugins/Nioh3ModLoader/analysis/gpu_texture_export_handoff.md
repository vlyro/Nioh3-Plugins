# Nioh3ModLoader 模型/贴图导出交接记录

日期：2026-12-02

## 1. 当前状态：尚未完成最终验收

本项目目标是做成类似 3DMigoto 的模型/贴图 Mod 工具：

- 点选模型，显示/隐藏并导出几何、材质贴图和配置。
- 从实际 D3D12 draw、VB/IB、PSO 和 Pixel Shader SRV 绑定导出资源。
- 加载导出的模型和贴图，支持继续编辑和热加载。

**用户明确要求：新导出/替换流程不要依赖 RDB、G1M、G1T。它们只保留旧 Mod 兼容，不得成为新功能的必要前提。**

目前模型 VB/IB 导出及回载已实际验证，PSO/SRV 材质捕获已实际验证；流式贴图的最高 mip 仍有缺块问题。GPU 来源链和创建/复制 Hook 已补齐，但**最新的 reserved 筛选及源 GPU 资源补全代码尚未经过实机验收，不能认为整个工具已经完成。**

最近一次代码构建和 `Nioh3ModLoaderConfigTests` 均通过。后续测试只构建 `Nioh3ModLoader` 和配置测试，**不要生成或重新引入 `MeshTokenProbe.dll`**。

## 2. 已完成的旧功能验证

以下结论来自之前的实机测试，不是推测：

- `0xED9B4309` 的 4 个部件均导出真实 VB/IB，并成功回载；每个部件有 2212 次实际 VB/IB/draw 替换。
- 多 PSO 材质捕获得到 51 个绑定项，生成 23 个 DDS 文件，其中 12 个可识别资产文件，11 个未识别辅助资源文件。
- 12 张资产贴图均完成上传，包含 BC5/BC7 数组纹理和完整 mip；4 个部件的几何也全部回载成功。
- Pixel Shader reflection 实测 16968 pipelines、0 reflection failures。
- 动态 VB 已改为通过 IB 推导实际使用顶点区间，再计算 VB 区间签名；不要再退回整 VB 哈希或只按 count/stride 匹配。
- 点选、批量选择、隐藏/展示、F12 导出、F9 重载、DDS 配置生成和旧 Mod 兼容代码均保留。

材质名称不要凭槽位猜成“法线”“金属度”。shader 未提供可靠 `resource_name` 时，保留 `draw_textures.ini` 中的 root/descriptor/t 寄存器、PSO 和部件信息。

## 3. `0xC671A7F1` 的关键证据

### 3.1 原始文件和修改文件必须分开

`E:/SteamLibrary/steamapps/common/Nioh3/Mesh_Mods/YoRHa Uniform/g1t/0xC671A7F1.g1ts` **已经被用户修改过，不能作为原版对照。**

仅为离线验证，从原始容器提取了原始资源并解出 DDS：

```text
D:/project/c++/Nioh3-Plugins-V3/.tmp_textures/original_c671_rdb/0xC671A7F1.TEX0.bc7.dds
```

该离线对照文件不是插件输入，也不是插件运行依赖。**不要把它变成 RDB 导出路径，也不要删除用户的修改版。**

原始资源信息：

| 项目 | 已确认内容 |
|---|---|
| 尺寸/mip | 2048×2048、10 mips、1 层 |
| 原始 G1T 格式 | BC7_UNORM（DXGI 98） |
| GPU 资源格式 | BC7_TYPELESS（DXGI 97），实际 SRV 为 98 |
| GPU 布局 | `D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE`（2） |
| DDS 总大小 | 5592548 字节 = 148 字节 DX10 头 + 5592400 字节像素 |
| 原始 DDS alpha mode | 0（未指定） |
| 原始 alpha | 有真实的裁切数据，不应统一改成不透明 |

原始 alpha 为 0 的像素有 49489 个。它是一张衣服材质图集，不是“UV 坐标图”。黑色或透明不能一概视为错误，也不能通过填白、删 alpha 或改 UV 来掩盖。

### 3.2 GPU 导出的实际问题

多次 GPU 回读均证明：

- mip 1–9 可以与原始 DDS 逐字节一致。
- mip 0 的部分 64KB tile 完全为 0，且缺失位置随流式加载状态变化。
- 这不是文件总大小错误，也不是简单 BC7 行宽计算错误。

一个较好的中间样本：

```text
E:/SteamLibrary/steamapps/common/Nioh3/Nioh3ModLoader_exports/Export_20261202_110753_54582/textures/0xC671A7F1.dds
```

它只有 mip 0 不同，差异 183733 字节，恰好是以下 3 个 tile 全部变成零：

```text
(tx=3, ty=2)
(tx=5, ty=6)
(tx=5, ty=7)
```

tile 的线性布局按 BC7 每块 16 字节、tile 行宽 1024 字节、64 个块行计算。

另一个样本 `Export_20261202_115925_541` 的 mip 0 有 343626 字节差异。**以上导出均不能作为正确参考文件或 Mod 使用。**

### 3.3 文件头不要与像素问题混淆

当前 GPU DDS 写出格式为 98、alpha mode 为 `DDS_ALPHA_MODE_STRAIGHT`（1）；参考工具输出的 alpha mode 为 0。即使像素一致，文件头也可能有这一处差异。

不要通过把 BC7_UNORM 改成 BC7_UNORM_SRGB（99）来“修复”贴图。应保留实际 SRV/资源格式族和原始 alpha 内容。后续比较应分别检查格式、mip 尺寸、像素及 alpha mode 的含义，不要只比较整个文件哈希。

## 4. 已撤销的 RDB 导出方案

中间曾加入 `original_texture.cpp/.h`，按 RDB 范围读取原始 G1T 并导出。它虽然离线验证了完整原始 DDS，但不符合用户“逐步淘汰 RDB/G1M/G1T”的目标，已经移除：

- 插件目标中不再有该模块或 `RdbTool.cpp` 依赖。
- 导出函数没有 RDB 回退。
- 对应测试和 `NIOH3_MODLOADER_TEST_PACKAGE` 测试入口已移除。
- `plugins/Nioh3ModLoader/README.md` 不再包含该方案。

`plugins/MeshTokenProbe/src/g1t_texture.cpp` 的“从内存解码 G1T”重构仍保留，供旧兼容路径使用，并有一个小型内存样本测试。**它不是新 GPU 导出流程的输入，不要将其扩展为新的 RDB 回退。**

RDB 只允许作为这次离线验证的参照来源，不能进入 modder 使用流程。

## 5. 当前 GPU 实现和已实际观察到的 Hook 状态

### 5.1 GPU 回读

`plugins/Nioh3ModLoader/src/gpu_readback.cpp`：

- `ReadTextureOnce` 按 `GetCopyableFootprints` 复制各子资源，去掉 RowPitch 对齐填充。
- `ReadTexture` 最多读取 4 次，每次间隔 100ms，要求连续快照一致。
- 私有 `CreateCommandQueue` 加 fence 等待 GPU 完成。
- **连续快照一致不等于内容完整**：稳定的未驻留 tile 也会稳定为零，因此还必须验证来源覆盖及实际像素。

曾实验启动期队列同步 Hook，但出现启动访问冲突。该 Hook 已移除，相关 `gpu_submission_sync.*` 文件已删除；目前没有引擎队列复用或全局提交锁。启动冲突不能再简单归因于一个因素，后续优先使用 Steam 正常启动验证。

### 5.2 已确认安装成功的创建与复制 Hook

`plugins/MeshTokenProbe/src/texture_content.cpp` 中，曾发现多个“函数定义存在但没有安装”的遗漏，现已补齐：

- `InstallResourceConstructorHooks` 安装 reserved/placed 创建 Hook。
- `PatchCommandListCreation` 安装 `CreateCommandList` Hook，进而在命令列表使用前安装 `CopyTextureRegion` Hook。
- `EnsureTextureContentSet` 在复制遇到清单外资源时刷新纹理集合，并加 `g_setMutex`。
- `HookCopyResource` 也纳入整资源复制，不再只观察 `CopyTextureRegion`。

实机日志已确认：

```text
texture content - CreateReservedResource hooked ...
texture content - CreatePlacedResource hooked ...
texture content - CreateCommandList hooked ...
texture content - command list ... hooked at creation ...
texture content - set rebuilt with 3 of 3 textures
...
texture content - set rebuilt with 277 of 277 textures
```

reserved 日志也出现了 2048×2048、BC7 typeless、10 mip、单层的资源。以上证明 Hook 已经安装，但不证明最新补全算法有效。

### 5.3 GPU 来源缓存与 tile 合并

`plugins/MeshTokenProbe/src/texture_upload_cache.cpp` 当前实现：

- `RecordSource` 只接受宽高、mip 数、数组层数及压缩格式族都匹配的源 GPU 资源，并对源资源 `AddRef`。
- `CaptureTextureResourceCopy` 为整资源 `CopyResource` 登记所有子资源来源。
- `CaptureTextureUpload` 处理 `CopyTextureRegion` 的两种来源类型，并记录复制类型和布局诊断。
- CPU placed-footprint 路径可以保存压缩字节与覆盖位图，内存上限为 512MB，按时间淘汰旧项。
- `RestoreTextureUploads` 只针对标准 64KB swizzle，在有空 tile 且有完整覆盖证据时补齐。
- `MergeTextureTiles` 仅在目标 tile 为空且源 tile 非空时复制源数据，不覆盖其他有效像素。
- `FindTextureUploadSource` 提供源资源读取，`gpu_readback.cpp` 中最多尝试三层来源。

**重要：最新 `info.heapType == 4 || info.layout == 2` 筛选和 `texture source rejected` 日志是在最近一次构建中加入的，尚未重新实机验证。** 之前的诊断只捕获到初始化阶段的 `type=1 layout=0`，还不能据此判断流式资源的最终复制类型。

## 6. 尚未解决、不得忽略的问题

1. **最新 GPU 来源补全尚未验收。** 不知道 C671 的源资源是否满足完整布局条件，也不知道三层来源是否足够。
2. **没有完整上传记录时不能凭空恢复原数据。** 插件必须从启动/资源上传阶段开始记录。旧进程已经加载但未被 Hook 捕获的资源，不能靠本方案自动补齐。
3. **源规格拒绝逻辑尚未分析。** 若日志出现 `texture source rejected`，先读实际尺寸、格式、mip 和数组层数，不要强制把不匹配的资源当源。
4. **资源指针复用及场景切换失效策略还不完整。** `g_sources` 按资源地址保存来源，旧映射可能保留。必须在确认新资源/新上传代际前避免混用旧数据，必要时按目标资源清除并重建映射。
5. **CPU footprint 的 texel/block 单位兼容尚未用实际贴图验证。** 不要只凭日志中的尺寸推断覆盖正确。
6. **GPU 回读仍按 `COMMON -> COPY_SOURCE -> COMMON` 转换。** 普通资源及实际 shader 资源可以工作，但没有完整的逐资源状态跟踪，不能宣称覆盖所有 D3D12 状态。
7. **空 tile 仍可能表示真实透明内容，也可能表示未驻留。** 只有具备可靠源数据时才允许补齐；若仍缺失，应明确报告不完整，不能把“导出成功”当成“内容正确”。
8. **缓存和诊断日志的性能尚未评估。** 集合重建、缓存写入和大量 reserved/probe 日志都可能影响加载性能，验收后需要限流或改为诊断开关。
9. **不要复制当前不完整的导出包到 `mods`。** 先通过像素与回载验证，再建立临时 Mod 包。

## 7. 下次测试步骤

### 7.1 构建与启动

```bash
cd /d/project/c++/Nioh3-Plugins-V3
cmake --build build --config Release --target Nioh3ModLoaderConfigTests Nioh3ModLoader -- -m:4 -v:m
./build/bin/Release/Nioh3ModLoaderConfigTests.exe
```

- 如果游戏正在运行导致 post-build 复制失败，先正常关闭游戏再构建，不要强杀。
- 优先从 Steam 启动，避免把启动器差异误判为插件行为。
- 不要重新生成或放回 `MeshTokenProbe.dll`，也不要同时启用旧探针。
- 进入包含原来衣服的角色场景，确认目标已显示。

### 7.2 先看日志，再导出

日志：

```text
E:/SteamLibrary/steamapps/common/Nioh3/logs/Nioh3ModLoader.log
```

重点搜索：

```text
texture upload probe
texture source resource
texture source rejected
texture upload cache
source texture readback
texture upload restore
```

判断顺序：

1. 是否有 reserved 目标及正确的集合重建。
2. `heapType=4` 的流式资源是否进入上传记录。
3. 源资源是被接受，还是因尺寸/mip/格式不匹配而 `rejected`。
4. 若接受，源资源读出的内容是否完整；若拒绝，按真实参数实现子资源/局部来源覆盖，不能强制使用完整资源别名。
5. 只有存在完整覆盖证据后，才进行最终 DDS 比较。

### 7.3 通过 CE 触发导出

每次启动都必须重新解析符号地址，不要复用旧地址：

```text
get_symbol_info: nioh3_modloader_request_export
execute_code_ex: 上一步返回的地址，args=[]，call_method=0
```

它等价于请求当前 INI 中的 `ExportModels` / `ExportTextures` 导出。需要点选导出时使用 `nioh3_modloader_export_selected`；需要重载时使用 `nioh3_modloader_reload_mods`。

当前测试目标：

```text
模型：0xED9B4309
贴图：0xC671A7F1
```

### 7.4 逐 mip 对照

将 `EXPORT` 换成新生成的文件路径，离线比较原始终版参考和新 GPU 导出：

```bash
python -c "from pathlib import Path
r=Path(r'.tmp_textures/original_c671_rdb/0xC671A7F1.TEX0.bc7.dds').read_bytes()
e=Path(r'EXPORT/0xC671A7F1.dds').read_bytes()
print('DX10 original:',r[128:148].hex())
print('DX10 export:  ',e[128:148].hex())
print('sizes:',len(r),len(e))
print('payload equal:',r[148:]==e[148:])
o=0
for m in range(10):
    w=max(1,2048>>m); h=max(1,2048>>m)
    n=((w+3)//4)*((h+3)//4)*16
    a=r[148+o:148+o+n]; b=e[148+o:148+o+n]
    print('mip',m,'equal:',a==b,'different:',sum(x!=y for x,y in zip(a,b)))
    o+=n
"
```

验收至少包括：

- 尺寸、格式和 mip 数正确。
- 所有 mip 的压缩像素均与原始资源一致，或能逐项解释差异来自已加载的真实 Mod 替换。
- 之前全零的 3 个 tile 已补齐，且没有拿其它纹理或旧场景数据填充。
- alpha 没有被统一改成不透明；若 alpha mode 不同，有明确语义解释。
- 读取多个场景后没有旧资源映射串用。

### 7.5 回载验证

只有上一步通过后才建立临时 Mod 包：

```text
E:/SteamLibrary/steamapps/common/Nioh3/mods/Nioh3ModLoader_C671_Test/
```

先运行：

```bash
./build/bin/Release/Nioh3ModLoaderConfigTests.exe "E:/SteamLibrary/steamapps/common/Nioh3/mods/Nioh3ModLoader_C671_Test/mod.ini"
```

再通过 `nioh3_modloader_reload_mods` 或 F9 重载，检查：

- 贴图上传和 mip 0 回读校验成功。
- 4 个部件的几何均实际替换，不能只看扫描到配置。
- 模型和材质显示正确，场景切换或 F9 后没有旧纹理、缺块或未加载。
- 临时测试包验证后只删除自己创建的测试目录，不动用户的 `Mesh_Mods`、`mods_bak` 和其他 Mod。

## 8. 后续实现原则

- 以真实 GPU/Shader 绑定、上传来源和顶点区间为数据来源，不以 RDB/G1M/G1T 为必要条件。
- 先证明来源覆盖和像素正确，再宣称修复；不要用快照稳定、导出文件存在或上传成功代替内容验收。
- 对不确定来源、旧资源复用、缺失 mip 和无法映射的 SRV，明确报告，不要静默生成貌似可用的 Mod。
- 不修改 `LooseFileLoader`、`AppearanceRefreshHotkey`，不恢复旧的整 VB 匹配，不重新引入启动期队列 Hook 作为首选方案。
