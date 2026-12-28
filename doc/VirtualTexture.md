# GNXEngine 虚拟纹理的寻址、反馈与地形细分

> 对应源码版本 `41eaa3ab`。本文追踪 [virtualtexture 示例](../demo/virtualtexture/VTFrameWork.cpp#L159)和 [terrain 示例](../demo/terrain/TerrainFrameWork.cpp#L192)在[延迟渲染管线](RenderingPipeline.md)中的实际路径。文中的页号按 `(mip, x, y)` 排列，坐标从 0 开始，mip 0 最细。

把相机移近山坡时，岩石纹理可能先模糊、再变清晰，山坡的轮廓也会逐渐细化。这两种变化由两套独立的机制控制。**颜色缺页时，像素着色器沿页表向更粗的 mip 查找。高度缺页时，CPU 先保留能画的父块，等子块的高度页就绪再细分。**

| 问题 | 颜色虚拟纹理 | 地形高度虚拟纹理 |
| --- | --- | --- |
| 谁决定需要哪一页 | GPU 根据屏幕 UV 导数算目标 mip，降分辨率重绘给出页号 | CPU 四叉树根据块起点、格数和顶点间距算页号 |
| 一页存什么 | `512 × 512` 个有效颜色纹素，四边各补 2 个纹素 | `512 × 512` 个地形格，包含端点与四边各 1 个额外采样点 |
| GPU 如何定位 | `R32Uint` 多级页表 → 物理槽 → `SRGB8_ALPHA8` 图集 | 每块的 `PatchMeta` → 起点与步长 → `R32Float` 高度图集 |
| 谁维护驻留 | [VirtualTextureManager](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L84) 与 [VirtualTextureCache](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureCache.cpp#L38) | [QuadTreeTerrain](../Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp#L823) 与 [VirtualHeightMap](../Engine/Runtime/RenderSystem/source/terrain/VirtualHeightMap.cpp#L87) |
| 缺页时画什么 | 同一片表面先采样粗页，反馈仍报告目标页 | 先用较粗的几何覆盖，后续更新重新检查孩子的页 |

## 1. 一张颜色页怎样从磁盘走到屏幕

以 8K 雪山的一张 `1_3_2.png` 为例。图片已经在磁盘上，物理图集（Atlas）里还没有它。第 N 帧主绘制用粗页给山坡着色。随后一个独立的反馈通道重新绘制网格，把目标页 `(1,3,2)` 写进整数纹理。下一帧 CPU 才拿到这个页号。

![颜色页从第 N 帧反馈、N+1 帧申请到 N+2 帧或更晚命中的时序](figures/vt-frame-flow.svg)

*图 1　假设该页首次出现在反馈里、没有预加载或在途任务，且后续仍在视野内。每帧执行一次 Tick 时，N+2 是可能首次命中的帧，实际还取决于请求排名、读盘速度、可用槽和上传预算。*

关键是 [SceneManager::Update](../Engine/Runtime/RenderSystem/source/SceneManager.cpp#L437) 在 [Render 之前](../demo/virtualtexture/VTFrameWork.cpp#L284)调用各个管理器的 [Tick](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L84)。一次 Tick 的顺序固定。

| 顺序 | 调用 | 对这张页的意义 |
| --- | --- | --- |
| 1 | `ReadbackAndDecode()` | 若上一帧录制过回读，等待对应 GPU 命令缓冲完成，统计目标页 |
| 2 | `ProcessCompletedLoads(B)` | 检查此前发起的读盘任务，最多提交 B 张成功页 |
| 3 | `DispatchLoadRequests(feedback)` | 按覆盖量筛选请求、更新缓存使用顺序，为缺页分槽并发起异步读取 |
| 4 | `mPageTable->SyncToGPU()` | 把本轮新增和失效的映射一起写回 GPU，供本帧主绘制读取 |

因此，第 N+1 帧就算文件瞬间读完，也已经错过了步骤 2。第 N+2 帧才会再次检查这个任务。预加载的根页和早已在途的页不受这个起点约束。

## 2. 离线切片与启动时的资源布局

### 2.1 颜色页如何生成

[vtile](../tool/vtile/main.cpp#L237) 以左上角为原点，对当前整张图按行、列切片。工具支持文件名前缀并保留输入扩展名，本例用无前缀的 PNG，文件名为 `{mip}_{x}_{y}.png`。切完一级后，把**整张图**宽高减半，再切下一级。默认缩小滤波为 `box`。工具要求原图宽高分别能被页宽、页高整除，下一层任一边小于一页时停止。

[CopyTile](../tool/vtile/main.cpp#L104) 从 `(x × 512 − 2, y × 512 − 2)` 开始拷贝一个 `516 × 516` 的区域。内部边界会取到同级相邻页的真实像素，只有越过整张图的边界才钳制。例如mip 0 第 0 列瓦片的右边框复制原图的第 512、513 列，第 1 列瓦片的左边框复制第 510、511 列。这样两页即便放在图集里相距很远，双线性采样也能读到正确的邻居。

运行时 [FileVirtualTextureDataSource](../Engine/Runtime/RenderSystem/source/VirtualTexture/FileVirtualTextureDataSource.cpp#L135) 用页号直接拼接路径。本例切图时需要显式传 `--padding 2`，工具默认值是 0。颜色工具的参数见 [vtile 使用说明](../tool/vtile/README.md)。

### 2.2 哪些资源随虚拟分辨率增长

[VirtualTextureConfig::ResolveDerived](../Engine/Runtime/RenderSystem/include/VirtualTexture/VirtualTextureDefines.h#L39) 计算槽尺寸、图集尺寸和级数。[VirtualTexturePageTable](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTexturePageTable.cpp#L11) 为每一级分配一份 CPU 数组，并创建一张多级 GPU 整数纹理。页表的一个纹素对应一张虚拟页，图集的一个槽才存放这张页的像素。

```text
grid(m)  = max(1, (virtualSize / pageSize) >> m)    按轴整数计算
slotSize = pageSize + 2 × pageBorder = 512 + 4 = 516
atlas    = (8, 8) × 516 = (4128, 4128)
```

| 颜色资源 | 8K 雪山 | 16K 地形颜色 |
| --- | ---: | ---: |
| 原图分辨率 | 8192² | 16384² |
| 各级每轴的页数 | 16 → 8 → 4 → 2 → 1 | 32 → 16 → 8 → 4 → 2 → 1 |
| 全部级别的 PNG 数量 | 341 | 1365 |
| 一份页表的原始数据量 | 341 × 4 = 1364 B | 1365 × 4 = 5460 B |
| 最粗两级常驻页 | mip 3、4 共 5 页 | mip 4、5 共 5 页 |
| 单级颜色图集 | 64 槽，约 65.00 MiB | 64 槽，约 65.00 MiB |

对于示例的方形纹理，级数是 `floor(log2(边长 / 512)) + 1`。最粗级仍是一张 512² 的有效页。两种分辨率使用相同大小的物理图集，常驻的 `2² + 1²` 张页加载成功后，余下 59 个槽供动态页周转。上表按纹素数据计算，不含资源对齐、反馈缓冲、解码内存和独立的高度图集。

### 2.3 为什么地形要等根页

[Initialize](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L18) 创建页表、缓存、反馈资源、单级图集和两份[常量缓冲](../Engine/Runtime/RenderSystem/include/VirtualTexture/VirtualTextureDefines.h#L170)。`cbVTInfo` 为 48 B，给主绘制提供页网格、尺寸、边框与 mip 范围。`cbVTFeedback` 为 32 B，额外描述反馈缩放。随后 [PreloadPinnedPages](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L264) 直接为最粗两级分槽并发起异步读取。

- **静态网格**通过 [SceneManager::AddVTManager](../Engine/Runtime/RenderSystem/source/SceneManager.cpp#L671) 初始化并注册，后续 Tick 处理预加载。只有从目标级一直查到根级都没有命中驻留页，着色器才会返回不透明黑色。
- **四叉树地形**先调用 [WaitForPinnedPages](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L72)，等待当前任务、上传并同步页表。返回值检查的是根页 `(lastMip,0,0)` 是否驻留。[地形示例](../demo/terrain/TerrainFrameWork.cpp#L208) 仅在成功后注册并绑定颜色 VT。失败时使用 `ps_texture_1k.png`，普通贴图也失败则生成程序纹理。这个顺序让地形着色器可以直接使用最粗一级作为兜底。

## 3. 从一个像素的 UV 找到物理颜色

### 3.1 先选虚拟 mip

[ComputeMipLevel](../Engine/Shader/built-in/vt/VirtualTextureCommon.hlsl#L16) 估计一个屏幕像素在原图上覆盖多大的范围。将 UV 乘以虚拟纹理的宽高后，导数的单位就是「每个屏幕像素跨过多少个原图纹素」。下面合并了着色器中的分量计算。

```hlsl
float2 p = uv * virtualSize;
float rho = max(length(ddx(p)), length(ddy(p)));
uint startMip = uint(clamp(log2(rho), minMipLevel, maxMipLevel));
```

假设横向导数为 `(3,0)`，纵向为 `(0,2)`，则 `rho = 3`，`log2(3) ≈ 1.585`。在 8K 示例中范围为 0～4，钳制后转为无符号整数得到 **mip 1**。这里选择一个起始级，随后只在缺页时逐级向粗处查找，不对两个虚拟 mip 做三线性混合。

### 3.2 查页表，缺页就重算下一级

静态网格的 [FetchPageEntry 与 SampleVirtualTexture](../Engine/Shader/built-in/vt/GBufferVTPBR.shader#L83) 对每一级执行以下计算。页表是整数索引，`Load` 的第三个分量直接指定**页表 mip**。

```hlsl
float2 grid = max(pageGrid * exp2(-float(mip)), float2(1, 1));
float2 page = floor(uv * grid);
page.y = grid.y - 1 - page.y;
page = clamp(page, float2(0, 0), grid - 1);
uint entry = pageTable.Load(int3(uint2(page), mip)).r;
```

固定 `uv = (0.40625, 0.703125)`。8K 原图在 mip 0 上每轴有 16 页。假设当前 mip 1 和 2 的目标页都缺失，mip 3 已常驻。

| 查询级 | 每轴页数 | `uv × grid` | 翻转行号后查询的页 | `entry & 1` | 操作 |
| --- | ---: | --- | --- | ---: | --- |
| 1 | 8 | (3.25, 5.625) | (3, 2) | 0 | 请求目标仍为 `1_3_2.png`，本次继续查 |
| 2 | 4 | (1.625, 2.8125) | (1, 1) | 0 | 继续查 |
| 3 | 2 | (0.8125, 1.40625) | (0, 0) | 1 | 用 `3_0_0.png` 覆盖当前像素 |

此时局部坐标是 `frac(uv × 2) = (0.8125, 0.40625)`。回退会改变一页覆盖的 UV 范围，所以**槽号和页内坐标必须来自同一级**。如果仍使用目标级的 `frac(uv × 8)`，即便找到了正确的粗页，也会采到这张页上另一个位置。

### 3.3 命中后解码物理槽

![页表 mip 1 中的虚拟页映射到物理槽，跳过边框后计算采样位置](figures/vt-address.svg)

*图 2　目标页到达后的一次查表。假设缓存给它分配了槽 (5,2)，实际槽号由当时的空闲槽和淘汰顺序决定。图中放大了边框，便于区分有效区域。*

[上传代码](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L229) 用 bit 0 表示驻留，bit 1～8、9～16 分别存放槽的 X、Y。图 2 中读取的页表项为 `1 | (5 << 1) | (2 << 9) = 0x0000040B`，着色器用右移和 `0xFF` 掩码还原两个坐标。

```text
activeGrid  = (8, 8)
localUV     = frac(uv × activeGrid) = (0.25, 0.625)
slotOrigin  = (5, 2) × 516                          = (2580, 1032)
sampleTexel = slotOrigin + (2, 2) + localUV × 512    = (2710, 1354)
atlasUV     = sampleTexel / (4128, 4128)
```

相邻虚拟页在物理图集上可能完全不相邻，跨页时 `atlasUV` 会跳变。[静态网格着色器](../Engine/Shader/built-in/vt/GBufferVTPBR.shader#L129) 从连续的原始 UV 计算 `ddx(uv) × activeGrid × (tileSize / atlasSize)`，对 `ddy` 同样处理，再用 `SampleGrad` 采样。**图集只有 mip 0**。上文的 mip 1 或回退的 mip 3 决定读哪一张瓦片，图集上的槽都按同一尺寸摆放。

### 3.4 地形颜色和静态网格的 UV 约定

| 环节 | [静态网格](../Engine/Shader/built-in/vt/GBufferVTPBR.shader#L83) | [四叉树地形](../Engine/Shader/built-in/TerrainColor.hlsl#L23) |
| --- | --- | --- |
| 虚拟页坐标 | `floor(uv × grid)`，翻转页行号后钳制 | `pos = saturate(uv) × grid`，`page = min(floor(pos), grid-1)`，不翻行 |
| 页内坐标 | `frac(uv × activeGrid)`，局部 Y 保持原方向 | `pos - page`，UV 等于 1 时落在最后一页的远端 |
| 颜色读取 | `atlas.SampleGrad` | [绑定为 gDiffuseMap](../Engine/Runtime/RenderSystem/source/terrain/TerrainComponent.cpp#L756) 后 `SampleLevel(..., 0)`，`pageGrid.x == 0` 时走普通贴图 |
| 对应的反馈着色器 | [vt/Feedback.shader](../Engine/Shader/built-in/vt/Feedback.shader#L53) | [TerrainFeedback.shader](../Engine/Shader/built-in/TerrainFeedback.shader#L15) |

例如同一个 UV 在 8 × 8 页网格上，静态网格请求 `(3,2)`，地形请求 `(3,5)`。排查上下颠倒、接缝或反复缺页时，先对比同一条路径的主绘制与反馈。如果只改其中一个着色器，CPU 会不断加载主绘制用不到的页。

## 4. GPU 如何告诉 CPU 下一帧需要什么

### 4.1 反馈通道画哪些物体

[DeferredSceneRenderer](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L391) 在构建帧图时，把反馈安排在 TAA 之后、FXAA 和 Present 之前。关闭可选后处理仍可运行反馈。[RenderVTFeedbackPasses](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L611) 按管理器组织绘制，某个管理器没有匹配物体时跳过。

- **静态网格**从[静态物体列表](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L203)中挑选至少一个材质为 `VirtualTexturePBR` 的网格。当前[主绘制绑定](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L755)和静态反馈都使用管理器 0。[DrawMeshFeedback](../Engine/Runtime/RenderSystem/include/mesh/MeshDrawUtil.cpp#L280) 读取 Position 和 UV0，直接绘制网格的全部子网格。
- **地形**按 `GetColorVirtualTexture()` 与当前管理器的指针匹配。[RenderFeedback](../Engine/Runtime/RenderSystem/source/terrain/TerrainComponent.cpp#L412) 用实例化块模板重绘。顶点着色器先按真实高度位移，再输出地形 UV 乘 `_UVTileScale`。即使主绘制使用 Mesh Shader，反馈仍走这条顶点路径。

[FeedbackRenderer](../Engine/Runtime/RenderSystem/source/VirtualTexture/FeedbackRenderer.cpp#L67) 将外部 `VtFeedback`（`R32Uint`）和 `VtFeedbackDepth`（`Depth32Float`）导入 FrameGraph，清零颜色、按反向 Z 约定清深度并进行深度测试。反馈有自己的深度缓冲，静态绘制也没有复用[主相机 Hi-Z 剔除](OcclusionCulling.md)后的间接命令。只被未参与反馈的普通墙体挡住的雪山仍可能产生请求。反馈覆盖量是需求估计值。

### 4.2 降分辨率为什么不会直接多选几级粗页

设 `s = feedbackScale`，反馈宽高分别为 `max(1, floor(viewSize / s))`。若视口是 1280 × 720、`s = 16`，只需绘制 80 × 45 个反馈像素。一个反馈像素横跨约 16 个主视口像素，局部 UV 导数也相应放大。若直接套用原图尺寸，上一节的 `rho = 3` 会变成约 48，钳制前的结果会偏粗约 `log2(16) = 4` 级。8K 示例的上限为 mip 4，最终会从 mip 1 错选到 mip 4。

[反馈常量](../Engine/Runtime/RenderSystem/include/VirtualTexture/VirtualTextureDefines.h#L201) 写入 `bufferScreenRatio = 1 / s`。两个反馈着色器都使用 `effectiveSize = vtSize × bufferScreenRatio` 计算导数，因而在平滑区域得到约 `48 / 16 = 3`，仍选择 mip 1。轮廓附近、极小三角形和不能整除的视口存在采样误差，缩放补偿无法恢复没有被覆盖的像素。

### 4.3 两个 R32Uint 的内容如何区分

| 纹理 | 有效标志 | X 位段 | Y 位段 | mip 从哪里取 |
| --- | --- | --- | --- | --- |
| 反馈目标 `VtFeedback` | bit 31 | bit 5～12，虚拟列 | bit 13～20，虚拟行 | bit 0～4 |
| 页表 `pageTable` | bit 0 | bit 1～8，物理槽列 | bit 9～16，物理槽行 | `Load` 的第三个坐标 |

[PackPageData](../Engine/Shader/built-in/vt/VirtualTextureCommon.hlsl#L8) 把目标页 `(1,3,2)` 编为 `0x80000000 | (2 << 13) | (3 << 5) | 1 = 0x80004061`。即使主绘制实际使用 mip 3，反馈也输出这个目标页号。目标页已经驻留时仍会上报，CPU 据此更新缓存使用顺序。清屏值 0 没有 bit 31，和有效的 `(0,0,0)` 页编码 `0x80000000` 可以区分。

### 4.4 拷贝、等待、去重、排序

1. `VtFeedbackReadback` 以 `TransferSrc` 读取反馈纹理。[RecordReadback](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureFeedback.cpp#L137) 通过 `CopyTextureToBuffer` 把 mip 0 拷贝到共享暂存缓冲，并保留本帧主命令缓冲。两个反馈 Pass 都声明了 `SetSideEffect()`，即使没有后续颜色通道消费它们也能保留。
2. [行间距](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureFeedback.cpp#L34)为 `AlignUp(width × 4, 256)`。上例每行有效数据为 320 B，实际步长 512 B，45 行占 23,040 B。CPU 用 `base + y × pitch` 找行首，每行只处理 80 个值。
3. 下一次 [ReadbackAndDecode](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureFeedback.cpp#L80) 等待上次命令缓冲完成后再 Map。首帧没有有效回读就返回空列表。尺寸变更并成功替换缓冲后也要等新一帧反馈。
4. 跳过 bit 31 未置位的像素，按完整编码统计出现次数。对唯一页按次数降序、同次数按编码升序排列，然后解码成 `PageRequest`。例如 120 个像素都指向 `1_3_2.png`，最终只产生一个候选请求，优先于只覆盖 3 个像素的页。

## 5. 物理槽满了以后，谁留下、谁被换出

### 5.1 先确定本轮保护哪些页

[DispatchLoadRequests](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L126) 两次遍历排好序的候选页。第一次过滤超出页网格的请求和仍在失败冷却期的请求，建立本轮保护集合。属于常驻级的页直接进入集合，其他页按排名占用 `容量 − 当前已驻留的常驻页数` 个名额。

例如 5 张常驻页已经就绪，反馈中另有 80 张有效动态页。前 59 张动态页受保护，后 21 张即使仍然可见也可能被换出。这样，相机靠近一面占满屏幕的岩壁时，即便所有旧页都在反馈中出现过，岩壁仍有机会替换只占几个像素的远景页。**59 是保护名额，和每帧上传数 B 是两个独立的限制。**

第二次按同一顺序访问保护集合中的页。

1. 已驻留的动态页通过 `Touch` 移到最近使用列表（LRU）的头部。常驻页不加入 LRU。
2. 已在 `mPendingRequests` 的页直接跳过，避免同一张页重复读盘。
3. 遇到新缺页时，若 `mPendingLoads.size() >= 2 × B` 就结束本轮派发。否则尝试分配槽。示例 B 为 8 时，常规派发的在途上限为 16。启动时的常驻预加载走独立循环。

![颜色页从分配物理槽、异步解码到成功映射或失败归还槽的流程](figures/vt-residency.svg)

*图 3　槽已预留时，页表的 resident 位仍为 0。虚线表示跨 Tick 的轮询。上传预算用完后，剩下的完成项留到后续 Tick。*

### 5.2 从分配到发布映射

[VirtualTextureCache::Allocate](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureCache.cpp#L38) 优先取空闲槽。没有空槽就从 LRU 尾部向前找未受保护的动态页，移除旧的所有权，并由管理器立刻清除旧页的 CPU 页表项。若没有候选槽，则跳过该请求。正在读取的新页占着预留槽，此时既不在空闲栈里，也不在已驻留列表里。

[RequestTile](../Engine/Runtime/RenderSystem/source/VirtualTexture/FileVirtualTextureDataSource.cpp#L149) 用 `std::async(std::launch::async, ...)` 读文件。PNG 路径检查数据块边界、CRC 和结束块，解码后统一转换为 RGBA8。后续 [ProcessCompletedLoads](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTextureManager.cpp#L184) 使用零超时的 `future.wait_for` 轮询。

| 结果 | 槽和页表的变化 |
| --- | --- |
| 未完成 | 保留预留槽和在途记录，继续检查其他任务 |
| 抛出异常、读盘或解码失败、字节数不符 | 移除在途记录，归还预留槽，累计失败数加一。到 `mFrame + 120` 后，若反馈再次需要此页，才允许重试 |
| 恰好得到 `516² × 4 = 1,065,024 B` | 先 `ReplaceRegionSync` 写图集 mip 0 的目标矩形，再 `WriteEntry` 更新 CPU 页表，`Commit` 记录槽归属，成功数加一 |

最后 [SyncToGPU](../Engine/Runtime/RenderSystem/source/VirtualTexture/VirtualTexturePageTable.cpp#L56) 遍历脏级。CPU 按 `y × gridWidth + x` 索引，启动时所有项为零，所有级都标脏。清除或写入只标记对应级，每轮同步上传这一**整级页表**。8K 图中即使改了 mip 1 的一项，也会上传 `8 × 8 × 4 = 256 B`。这个顺序让主绘制只看到已经写入像素的新映射。

### 5.3 哪些操作可能让帧时间变长

磁盘与解码任务在后台运行，反馈回读和纹理更新仍有同步点。`ReadbackAndDecode` 会等上一帧的主命令缓冲，图集和页表都走 [ReplaceRegionSync](../Engine/Runtime/RenderCore/include/RCTexture.h#L121)。例如 [Vulkan 实现](../Engine/Runtime/RenderCore/source/vulkan/VKTextureBase.cpp#L544) 会提交拷贝并等待 fence。一次成功上传 8 张颜色页，单算像素数据约为 8.13 MiB，另有脏页表、暂存和命令开销。调大 B 能减少积压，也可能增加单帧等待，适合和反馈分辨率分开测量。

## 6. 地形高度页如何控制几何细分

地形同时使用颜色和高度 VT 时，颜色仍按第 3～5 节处理。**高度需求来自四叉树**。`TerrainFeedback.shader` 虽然要读取高度来还原地形轮廓，最终写出的仍是颜色页号。

![四叉树请求孩子的高度页，在未就绪时保留父块，在就绪后更新叶块并计算采样坐标](figures/vt-height.svg)

*图 4　追踪一个需要细分或维持子树的节点。四个孩子可能共用一张高度页。节点是否成为最终叶块，还要经过相邻层级约束。*

### 6.1 高度瓦片为什么是 515 × 515

[terrain_height_tile](../tool/terrain_height_tile/main.cpp#L40) 读取边长形如 `2ⁿ + 1` 的 16 位灰度 PNG。16K 示例的原图为 16385² 个高度点，相邻点之间组成 16384² 个格。每页覆盖 512 个格就需要 513 个端点，再在两侧各加 1 个采样点供法线差分，故每页边长为 **515**。每个 `.r16` 文件按小端序存储 `515² × 2 = 530,450 B`。

各级都按 `2ᵐ` 的间隔直接抽取原图样本，外缘钳制。不同级别共享的顶点因此保留同一个原始高度。工具还写出 [height_tiles.txt 的布局信息](../Engine/Runtime/RenderSystem/include/terrain/TerrainHeightTileFormat.h#L10)，包含格式标识、总格数、页格数与高度范围。

[VirtualHeightMap::Open](../Engine/Runtime/RenderSystem/source/terrain/VirtualHeightMap.cpp#L38) 同步读取根页 `5_0_0.r16` 并固定在槽 0。高度图集有 `8 × 8` 个槽，单级 `R32Float`，分辨率为 `4120 × 4120`。上传时将原始 `uint16` 乘 `heightScale` 转为世界高度，CPU 保留原始样本，供四叉树估算地面高度。

### 6.2 哪一帧可以画更细的块

1. [QuadTreeTerrain::Update](../Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp#L1467) 先处理[已完成的高度读取](../Engine/Runtime/RenderSystem/source/terrain/VirtualHeightMap.cpp#L130)。高度页在结果就绪后才挑槽，优先空闲槽，否则在槽 1～63 中选最久未使用者，保护上一帧仍在用的页。无槽可用就推迟处理。
2. [ShouldSubdivide 和 ShouldMerge](../Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp#L734) 以节点世界宽度乘 LOD 距离因子为阈值。近于阈值时尝试细分，远于 1.49 倍阈值时允许合并，中间范围避免来回切换。水平距离取相机到节点中心的距离，垂直距离参考相机投影限制在节点内后采到的地面高度。邻居过细也会触发细分。
3. [RequestChildHeightPages](../Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp#L866) 为四个孩子分别调用 [Request](../Engine/Runtime/RenderSystem/source/terrain/VirtualHeightMap.cpp#L87)。命中则刷新 `lastUse`，未命中则去重并尝试异步读取，[最多 4 个在途任务，失败延迟 120 次更新](../Engine/Runtime/RenderSystem/source/terrain/VirtualHeightMap.h#L28)。只要有一个孩子还不能用，当前节点就收起子树，用父块覆盖这个区域。
4. 树更新后约束相邻叶块最多相差一级。如果粗侧缺页无法继续细分，就[让细侧回粗](../Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp#L1432)。渲染阶段的 [FlushFrameData](../Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp#L1540) 再将叶块信息和拼缝标记写入 [PatchMeta](../Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp#L455)。

### 6.3 从一个 8 × 8 格的 Patch 算到高度样本

每块模板固定有 8 × 8 个格。设块在原始高度网格上的左上角为 `(x,z)`，边长为 `S` 个格。[PageForPatch](../Engine/Runtime/RenderSystem/source/terrain/VirtualHeightMap.cpp#L70) 选择仍然包含所有待画顶点的最粗源级。[GetPatchLocation](../Engine/Runtime/RenderSystem/source/terrain/VirtualHeightMap.cpp#L184) 将虚拟地址提前换算成图集起点与步长，GPU 无需逐顶点遍历页表。

```text
stride = S / 8
m      = min(lastMip, countr_zero(stride))
page   = floor((x, z) / (512 << m))
base   = slot × 515 + (1, 1) + ((x, z) >> m) − page × 512
step   = stride >> m
texel  = base + vertex × step
```

`countr_zero` 是二进制末尾连续零的个数。取 `(x,z) = (1088,2112)`、`S = 32`，得到 `stride = 4`、`m = 2`。该级一页横跨原图 2048 个格，目标页为 `2_0_1.r16`。假设分到槽 `(2,1)`，则 `base = (1303,532)`、`step = 1`。块内顶点 `(3,4)` 的图集坐标是 `(1306,536)`，对应原始网格点 `(1100,2128)`。

| 同一原始网格点对应的实际文件 | 含边框的页内坐标 | 小端字节 | 原始值 |
| --- | --- | --- | ---: |
| `2_0_1.r16` | (276, 21) | `91 0B` | 2961 |
| `1_1_2.r16` | (39, 41) | `91 0B` | 2961 |
| `0_2_4.r16` | (77, 81) | `91 0B` | 2961 |

表中数据取自 `data_asset/terrain_assets/height_pages_16k`。按[示例的高度比例](../demo/terrain/TerrainFrameWork.cpp#L114) `0.5`，三层都得到世界高度 **1480.5**。这是跨级共享顶点能对齐的原因。

[TerrainCommon.hlsl](../Engine/Shader/built-in/TerrainCommon.hlsl#L50) 在与粗邻居接壤的边上，先将奇数顶点折回前一个偶数顶点，再使用 `heightmap.Load(int3(texel, 0))` 读取图集 mip 0。法线用左右、上下各偏移 1 个纹素的高度做中心差分。`heightTexelStep == 0` 表示走普通高度贴图路径。更多几何细节见[四叉树地形架构](QuadtreeTerrainArchitecture.md)。

## 7. 复现、观察与排查

### 7.1 选择示例

在已经配置好 `build`、具备示例资产和已编译着色器的 Windows 仓库根目录，可用以下 PowerShell 命令逐项运行。每个窗口关闭后再启动下一项。

```powershell
cmake --build build --config Release --target virtualtexture terrain vtile terrain_height_tile --parallel 5
$env:GNX_ENGINE_CONTENT_ROOT = (Resolve-Path data_asset).Path
$env:GNX_RENDER_BACKEND = "vulkan"

$env:GNX_VT_TERRAIN_16K = "0"
.\build\Release\virtualtexture.exe
$env:GNX_VT_TERRAIN_16K = "1"
.\build\Release\virtualtexture.exe

$env:GNX_TERRAIN_COLOR_VT = "1"
$env:GNX_TERRAIN_HEIGHT_VT = "1"
.\build\Release\terrain.exe
```

| 示例 | 资产与几何路径 | 反馈缩放 s | 颜色上传预算 B |
| --- | --- | ---: | ---: |
| `virtualtexture` 默认 8K | `vt/snowy_mountain.meshasset` 加 `vt/pages` | 16 | 8 |
| `virtualtexture` 16K 预览 | `ps_height_1k.png` 生成静态网格，使用 `terrain_assets/vt_pages_16k` | 16 | 8 |
| `terrain` 默认 | 四叉树地形，使用 `terrain_assets` 下的 `vt_pages_16k` 和 `height_pages_16k` | 8 | 4 |

前两项都用 [MeshRenderer + VirtualTexturePBR](../demo/virtualtexture/VTFrameWork.cpp#L199)，只有基础色走 VT，法线、金属粗糙度、AO 和自发光使用普通纹理。要单独观察高度页对几何的影响，运行第三项并将 `GNX_TERRAIN_COLOR_VT` 设为 `0`。要只看颜色流送，将 `GNX_TERRAIN_HEIGHT_VT` 设为 `0`，地形会优先使用普通 1K 高度图。

如需重新切片，下面将输出写入新的临时目录，保留示例正在使用的文件。16K 源图和生成的页集较大，直接运行已有示例无需执行本步。

```powershell
$out = Join-Path $env:TEMP ("gnx-tiles-" + [guid]::NewGuid())
.\build\Release\vtile.exe -i data_asset/terrain_assets/ps_texture_16k.png --tile-w 512 --tile-h 512 --padding 2 -o "$out/color"
.\build\Release\terrain_height_tile.exe data_asset/terrain_assets/ps_height_16k.png "$out/height" 512
```

### 7.2 从面板判断问题在哪一段

在 [virtualtexture 调试面板](../demo/virtualtexture/VTFrameWork.cpp#L289) 打开「显示物理 Atlas 预览」，将「每帧上传数」调到 1，再拉近相机并静止。观察变化后，恢复到 8 并重复同一路径。[面板在本帧 Update 之前构建](../demo/virtualtexture/VTFrameWork.cpp#L277)，显示上一次 Tick 的统计值。连续逐帧回读时，第 N 帧写入 GPU 的反馈通常在第 N+2 帧的面板中显示。

| 现象 | 怎么读 | 优先检查 |
| --- | --- | --- |
| 相机静止后「本帧反馈」仍不为零，累计上传稳定 | 该数值是最近一次 Tick 解码后去重的目标页数，包含命中页 | 已驻留页仍会反馈，结合累计上传量判断是否重复换页 |
| 需要细节但反馈始终为零 | 尚未得到有效页号 | 检查材质和管理器归属、UV0、反馈通道、bit 31 与回读尺寸 |
| 「加载中」「待加载」接近，常驻数暂时不到 64 | 两个计数分别来自任务列表和在途页集合，同一请求通常同时计入两者 | 已预留的槽尚未提交，不要把两个计数相加 |
| 加载失败增加，约 120 次 Tick 后再次发生 | 目标页持续被需要，但读取或数据校验失败 | 检查 `mip_x_y.png`、边框、解码后总字节数和目录。失败计数无法反映所有后端上传问题 |
| 拉近后颜色变锐但山体轮廓一直很粗 | 两套 VT 的状态相互独立 | 确认运行 `terrain`，检查高度根页、子页及相邻叶块约束 |

### 7.3 当前实现的配置边界

- **页号位宽。** 反馈 X、Y 各占 8 位，单轴最多区分 256 页。`VirtualTextureConfig` 的结构体默认值 `65536 / 128 = 512` 已超出此范围。若直接沿用，mip 0 的列 256 会被编码成列 0。示例显式配置为 16 或 32 页。物理槽坐标同样各占 8 位，反馈 mip 占 5 位。
- **页网格。** CPU 通过整数右移计算各级网格，着色器使用浮点乘 `2⁻ᵐ`。沿用示例时，建议每轴基础页数取 2 的幂，使用方形源图并保证最后一级只有一张根页。若换用其他尺寸，需要同时核对切片、页表尺寸、根页检查和着色器寻址。
- **多套颜色 VT。** 场景能保存多个管理器，地形按管理器分别反馈。静态网格的主绘制和反馈仍取索引 0，新增独立纹理集时需同时处理两处绑定。

### 7.4 本次核对范围

Windows Release / Vulkan 下完成了两种 `virtualtexture` 配置和 `terrain` 的启动与退出检查。日志确认了 8K、16K 的级数与图集尺寸，以及地形的高度根页和 5 张常驻颜色页已就绪。逐文件核对了 341 张 8K 颜色页、1365 张 16K 颜色页的尺寸与页号，以及 1365 张高度页的字节数与页号。另用 1K 颜色图重跑 `vtile`，比对了 mip 0 四张页的 16,448 个边框纹素。图 1 的帧序来自调用顺序推导，图 2 和第 6 节的物理槽是演算用的假设值。以上检查未测量实际加载延迟或帧耗时。
