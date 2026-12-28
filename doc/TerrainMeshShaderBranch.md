# 地形 Mesh Shader 分支：渲染流程与裂缝消除

本文专门梳理地形模块中 **Task + Mesh Shader** 这条渲染分支：CPU 侧如何把四叉树叶节点交给 GPU，Task Shader（TS）与 Mesh Shader（MS）各自做什么，以及不同 LOD 的相邻 patch 之间如何通过顶点吸附消除裂缝。文中代码位置均相对仓库根目录，shader 实现以源码为准。

> 相关的整体四叉树架构见 [QuadtreeTerrainArchitecture.md](QuadtreeTerrainArchitecture.md)；流式高度页机制见 [VirtualTexture.md](VirtualTexture.md) 与 [figures/vt-height.svg](figures/vt-height.svg)。那篇架构文档中的 MS 线程数、wave 指令名与裂缝高度插值描述是早期版本，与当前源码不一致，本文以当前源码为准。

---

## 1. 分支定位

地形有三条渲染路径，优先级为 **Mesh Shader > GPU Compute 剔除 + Indirect Draw > CPU 实例化绘制**：

```208:222:Engine/Runtime/RenderSystem/source/terrain/TerrainComponent.cpp
if (IsUsingMeshShader())
{
    RenderMS(renderEncoder, cameraUBO);
}
else if (mUseGPUCulling && mCullPass && mLastCullOutput.indirectArgsBuffer)
{
    RenderGPUCulled(renderEncoder, cameraUBO, terrainGBufferPSO);
}
else
{
    RenderCPUInstanced(renderEncoder, cameraUBO, terrainGBufferPSO, frustum);
}
```

`IsUsingMeshShader()` 需要 `mUseMeshShader` 为真且 `mTerrainMSPipeline` 或 `mTerrainDepthMSPipeline` 已由 `GBufferRenderer.cpp` / `DepthRenderer.cpp` 注入。启用后：

- G-Buffer 通道使用 `TerrainMS.shader`（TS + MS + PS，5 个 RT）；
- 深度预通道使用 `TerrainMSDepth.shader`（TS + MS + 空 PS）；
- 不再需要单独的 `TerrainCullPass`（`DeferredSceneRenderer.cpp` 会跳过，TS 自带剔除），也不需要模板 VB/IB、SubMesh 或间接绘制命令；
- 虚拟纹理反馈通道仍走 `RenderFeedback()` 的模板网格路径，与主通道的选择无关。

![地形 Mesh Shader 分支完整链路](figures/terrain-ms-pipeline.svg)

---

## 2. CPU 侧准备：PatchMeta 与派发

### 2.1 四叉树更新与邻居约束

`QuadTreeTerrain::Update()` 每帧根据相机距离/屏幕空间误差细分与合并四叉树，然后执行 `EnforceNeighborConstraint()` 保证**相邻叶节点层级差不超过 1**（`QuadTreeTerrain.cpp:1403-1430`）。对流式高度图路径，若某侧因高度页未就绪而无法继续细分，则由 `CoarsenUnbalancedLeaves()` 反向粗化细侧（`QuadTreeTerrain.cpp:1432-1461`）。这一步是后续裂缝消除的**必要前提**。

随后 `Update()` 为每个叶节点沿四个方向调用 `GetMinNeighborLevel(leaf, dir)`，比较邻居层级与自身层级：邻居层级号更大（更粗）就置位对应 `Coarser` 标志，并保存到 `mLeafNeighborInfo`（`QuadTreeTerrain.cpp:1501-1519`）。

### 2.2 PatchMeta（48 字节 SSBO）

`MakePatchMeta()` 把每个叶节点打包为 `PatchMeta`，C++ 与 HLSL 定义严格一致（`QuadTreeTerrain.h:27-47`、`TerrainCommon.hlsl:9-23`）：

| 字段 | 含义 |
|---|---|
| `worldX, worldZ, worldSize` | patch 左上角世界坐标与边长，用于 TS 构造 AABB |
| `minHeight` | patch 的 AABB 最小 Y，配合 `gMaxHeight` 构成剔除包围盒 |
| `gridX, gridZ, gridSize` | 高度图全局网格坐标与覆盖单元数，用于流式路径的 XZ 映射 |
| `level` | 四叉树深度（`mMaxLevel` 最粗，`0` 最细） |
| `neighborFlags` | 四方向「邻居更粗」位标志，MS 裂缝吸附的依据 |
| `heightTexelX, heightTexelY, heightTexelStep` | 虚拟高度图集坐标与纹素步长；`heightTexelStep == 0` 表示使用整图高度纹理 |

`neighborFlags` 的位定义：

```455:476:Engine/Runtime/RenderSystem/source/terrain/QuadTreeTerrain.cpp
meta.neighborFlags = (neighbors.leftCoarser ? 1u : 0u) | (neighbors.rightCoarser ? 2u : 0u) |
                     (neighbors.bottomCoarser ? 4u : 0u) | (neighbors.topCoarser ? 8u : 0u);
```

即 `bit0` 左(-X)、`bit1` 右(+X)、`bit2` 下(+Z)、`bit3` 上(-Z)。

`PatchMeta` 数组用 3 个 buffer 按帧索引轮转（`kFrameInFlightCount = 3`）；`BuildPatchMetaBuffer()` 推迟到 `FlushFrameData()` 中、在渲染阶段 `vkWaitForFences` 之后调用，避免 CPU 写入与 GPU 读取竞态（`QuadTreeTerrain.cpp:1531-1544`）。

### 2.3 资源绑定与 Dispatch

`TerrainComponent::RenderMS()`（`TerrainComponent.cpp:489-542`）与 `RenderDepthMS()`（`548-596`）的配置：

- `cbPerCamera`（相机与 6 个视锥平面）、`cbTerrainCull`（`gPatchCount`、`gMaxHeight = GetHeightRange()`）绑定到 Task 阶段；同时把 `cbPerCamera`、`cbTerrain`、`cbTerrainCull` 绑定到 Mesh 阶段，`cbPerCamera` 绑定到 Fragment 阶段。
- `gPatchMeta` 全量 SSBO 同时绑定到 `ShaderStage_Task` 与 `ShaderStage_Mesh`：TS 读它剔除，MS 读它生成顶点。
- `gHeightmap`（R32Float 整图或虚拟高度图集）与线性 CLAMP sampler 绑定到 Mesh 阶段；材质漫反射纹理绑定到 Fragment 阶段。
- 从 PSO 查询 TS 的 threadgroup size（TS 为 32），发起无间接参数的 mesh task dispatch：

```538:541:Engine/Runtime/RenderSystem/source/terrain/TerrainComponent.cpp
const uint32_t* taskGroupSizes = mTerrainMSPipeline->GetTaskThreadgroupSize();
uint32_t tgX = taskGroupSizes[0];
renderEncoder->DrawMeshTasks((totalPatchCount + tgX - 1) / tgX, 1, 1);
```

---

## 3. Task Shader：逐 patch 剔除与动态派发

`TerrainMS.shader:29-56` 与 `TerrainMSDepth.shader:20-45` 的 TS 完全相同：

```hlsl
groupshared TerrainPayload terrainPayload;   // uint patchIndices[1024]

[numthreads(32, 1, 1)]
void TS(uint gid : SV_GroupID, uint gtid : SV_GroupIndex, uint dtid : SV_DispatchThreadID)
{
    uint visible = 0;
    if (dtid < gPatchCount)
    {
        PatchMeta m = gPatchMeta[dtid];
        float3 mn = float3(m.worldX, m.minHeight, m.worldZ);
        float3 mx = float3(m.worldX + m.worldSize, m.minHeight + gMaxHeight, m.worldZ + m.worldSize);
        visible = AABBInFrustum(mn, mx, frustumPlanes);
    }
    if (visible)
    {
        uint index = WavePrefixSum(visible);
        terrainPayload.patchIndices[index] = dtid;
    }
    uint visibleCount = WaveActiveSum(visible);
    DispatchMesh(visibleCount, 1, 1, terrainPayload);
}
```

职责分解：

1. **一线程一 patch**：32 线程一组，`dtid` 直接作为 `gPatchMeta` 下标，越界线程 `visible = 0`。
2. **AABB 视锥剔除**：以 `[minHeight, minHeight + gMaxHeight]` 作为该 patch 的高度区间，`AABBInFrustum`（`Culling.hlsl:13-28`）按 p-vertex 法对 `frustumPlanes[6]` 逐平面测试。
3. **Wave 紧凑打包，无原子操作**：`WavePrefixSum(visible)` 是 exclusive 前缀和，对 0/1 值等价于 `WavePrefixCountBits`，给出可见线程在 `terrainPayload.patchIndices[]` 中的紧凑槽位；`WaveActiveSum(visible)` 得到本组可见 patch 总数。
4. **按可见数派发 MS**：`DispatchMesh(visibleCount, 1, 1, terrainPayload)` 为每个可见 patch 派发一个 MS 线程组，MS 用 `SV_GroupID` 索引 payload。若全部被剔除则 `visibleCount = 0`，不产生任何 MS 组。

`TerrainPayload` 在 `TerrainCommon.hlsl:109-113` 声明为 `uint patchIndices[1024]`，而 TS 每组只有 32 线程，因此实际每组最多写入 32 个条目。`ShaderCompiler.cpp:129` 的 `patchDXCMeshShaderPayloadBug()` 把 MS 阶段 SPIR-V 中该 groupshared 变量的存储类从 `Workgroup` 修正为 `TaskPayloadWorkgroupEXT`，以适配 Vulkan/Metal 的 task→mesh payload 机制。

---

## 4. Mesh Shader：程序化展开 9×9 网格

`TerrainMS.shader:62-141` 与 `TerrainMSDepth.shader:51-108` 结构一致，都是 `[numthreads(128, 1, 1)]` + `[outputtopology("triangle")]`，不使用任何 VB/IB：

1. **取 patch**：`patchIndex = terrainPayload.patchIndices[gid]`，读 `gPatchMeta[patchIndex]`；随后所有线程统一调用 `SetMeshOutputCounts(81, 128)`——每边 9 个顶点、8 个单元、每单元 2 个三角形，共 81 顶点 / 128 三角形。
2. **顶点生成**（`for (vi = gtid; vi < 81; vi += 128)`，实际每线程 1 个顶点）：
   - `local = float2(col / 8, row / 8)`；
   - `TerrainPatchXZ(meta, local)`：先经 `TerrainPatchVertex()` 做裂缝顶点吸附（见第 5 节），再映射到世界 XZ；
   - `TerrainPatchHeight()`：取高度 Y（整图双线性采样或高度图集精确 `Load`）；
   - `TerrainPatchNormal()`：中心差分算法线，流式路径用 `heightmap.Load(texel ± 1)` 且 `worldStep = worldSize / (8 * heightTexelStep)`，整图路径用 `SampleLevel(uv ± 1/GridSize)`；
   - `MATRIX_VP` / `MATRIX_PrevVP` 得到当前与上一帧 clip 坐标，供 `TerrainMotionVector()` 计算运动向量；`texCoord = texUV * _UVTileScale`。
   - G-Buffer 版输出 `position / normal / texCoord / clipPos / prevClipPos`；深度版只输出 `SV_Position`。
3. **索引生成**（`for (ci = gtid; ci < 64; ci += 128)`，每线程 1 个 cell）：由 `v00, v10 = v00+1, v01 = v00+9, v11 = v01+1` 输出 `(v00, v01, v11)` 与 `(v00, v11, v10)`，共 128 个 `uint3`。
4. **PS**：`TerrainMS.shader:156-181` 输出 5 个 G-Buffer RT（RT1 八面体法线、RT2 材质标志、RT3 BaseColor、RT4 运动向量，RT0 留空）；`TerrainMSDepth.shader:114-116` 的 PS 为空，深度由光栅化器自动写入。

---

## 5. 不同 LOD 之间的裂缝消除

> 先看通俗版：[一句话理解裂缝怎么补上](figures/terrain-ms-crack-intuitive.svg) —— 粗块边上点少、细块边上点多，把细块多出来的点拉回去与前一个点合成同一个点。

### 5.1 裂缝来源

相邻两个 LOD 不同的 patch 共享一条边：细侧每边 9 个顶点（8 单元），粗侧每边 5 个顶点（4 单元）。粗侧边上的顶点只对应细侧的偶数序号顶点，细侧奇数序号顶点在粗侧没有对应点，形成 **T-junction**；同时若两侧按各自密度采样高度，还会出现高度差。![裂缝成因与顶点吸附修复](figures/terrain-ms-crack.svg)

在「相邻叶节点层级差 ≤ 1」的前提下，粗侧边长步长恰好是细侧的 2 倍，因此细侧偶数顶点与粗侧边顶点在全局网格上一一重合。这是所有裂缝修复方案的基础。

### 5.2 核心做法：边界奇数顶点吸附（vertex snapping）

Mesh Shader 路径不修改索引缓冲，而是**在生成顶点之前把共享边上的奇数顶点折叠到前一个偶数顶点**（`TerrainCommon.hlsl:52-61`）：

```hlsl
static const uint TerrainSegments = 8;

uint2 TerrainPatchVertex(PatchMeta patch, float2 local)
{
    uint2 vertex = uint2(round(local * TerrainSegments));
    uint flags = patch.neighborFlags;
    if ((vertex.x == 0 && (flags & 1u)) || (vertex.x == TerrainSegments && (flags & 2u)))
        vertex.y &= ~1u;
    if ((vertex.y == TerrainSegments && (flags & 4u)) || (vertex.y == 0 && (flags & 8u)))
        vertex.x &= ~1u;
    return vertex;
}
```

以左邻居更粗（`bit0`）为例：位于 `x == 0` 边上的奇数 `y` 顶点（1、3、5、7）被折叠到 `y-1`（0、2、4、6）；右/下/上边同理，分别约束垂直于该边的轴。四个方向可以组合（一个 patch 最多同时有四条边各自更粗）。

折叠后的效果：

- 被折叠的奇数顶点与前一个偶数顶点的整数 `vertex` 完全相同，其 XZ、高度、法线、UV 全部一致，对应三角形退化为零面积三角形；
- 细侧共享边只剩偶数顶点组成的折线，顶点数/位置与粗侧边顶点一一对应，T-junction 消失；
- 代码注释明确说明了为何不能只插值高度：`A midpoint with interpolated height still creates a T-junction after subpixel rounding`——亚像素取整仍会露出缝隙，必须在几何层面把顶点折叠掉。

### 5.3 为什么两侧高度也一致

`TerrainPatchVertex()` 返回的整数 `vertex` 是 `TerrainPatchXZ()`、`TerrainAtlasCoord()`、`TerrainPatchHeight()`、`TerrainPatchNormal()` 的共同输入，因此吸附点与被吸附点取到同一个高度图坐标。两条高度路径分别保证：

- **整图高度纹理**（`heightTexelStep == 0`）：`TerrainPatchXZ()` 用 `patch.worldX + vertex / 8 * worldSize` 得到全局一致的世界 XZ，`TerrainPatchHeight()` 对 `uv = (worldXZ + _HalfWorldSize) / _WorldSize` 做双线性采样，同点同值。
- **虚拟高度图集**（`heightTexelStep != 0`）：`TerrainPatchXZ()` 使用全局网格坐标 `patch.gridX + vertex * (gridSize / 8)`，`TerrainPatchHeight()` 用 `heightmap.Load(int3(heightTexelX + vertex * heightTexelStep, 0))` 精确取纹素；`VirtualHeightMap::PageForPatch()` 按 `mip = countr_zero(size / 8)` 选页、`GetPatchLocation()` 按 `step = (size / 8) >> mip` 定位（`VirtualHeightMap.cpp:70-76, 184-196`），使 patch 的渲染顶点落在对应 mip 页的格点上；烘焙工具保证「相同世界位置在不同层的原始高度完全一致」（`tool/terrain_height_tile/README.md:5`），因此跨 LOD 边界高度一致。

![吸附后高度采样一致性](figures/terrain-ms-height.svg)

由于没有额外裙边（skirt）几何，整条共享边由两侧完全重合的顶点与高度构成，光栅化时严密闭合。

### 5.4 与其他路径的关系

- **传统 GPU 驱动路径**（VS 实例化 / CS 剔除 + Indirect Draw）使用 9×9 模板网格（`QuadTreeTerrain.cpp:536-586`，384 索引），`Terrain.shader` 与 `TerrainDepth.shader` 同样调用 `TerrainPatchXZ()` → `TerrainPatchVertex()`，因此**同样采用奇数顶点吸附**，与 MS 路径共用 `TerrainCommon.hlsl`。
- **早期三角形扇形索引池**：`BuildStaticIndexPool()` 预计算 `步长层级 × 16 种邻居排列` 的索引，`CreateTriangleFanLocal()` 在更粗邻居方向把步长翻倍（`2 * stride`）并跳过多余三角形（`QuadTreeTerrain.cpp:965-1027, 1170-1247`），由 `GenerateLeafMesh()` 通过 `baseVertex` 查表装配全局 VB。这套方案属于旧的全局网格渲染路径，MS 分支不走它。
- **位序差异**：`PatchMeta.neighborFlags` 的位序是 `bit2=下(+Z)、bit3=上(-Z)`，而静态索引池 `GenerateLeafMesh()` 组装 `perm` 时为 `bit2=top、bit3=bottom`（`QuadTreeTerrain.cpp:929-932`）。二者服务不同路径，不可混用。

---

## 6. 实现要点与已知文档差异

- `SetMeshOutputCounts` 必须由 MS 所有线程一致调用，否则会导致驱动崩溃或花屏。
- `gPatchMeta` 同时绑定 Task 与 Mesh 阶段，TS 与 MS 看到的 `neighborFlags` 必须来自同一帧的 SSBO（三缓冲 slot 由 `mFrameIndex % 3` 决定）。
- `doc/QuadtreeTerrainArchitecture.md` 中的 MS 流程图仍写着 `[numthreads(32,1,1)]`、`WavePrefixCountBits` 与「取相邻粗顶点高度平均值」，与当前源码（MS 128 线程、`WavePrefixSum`、顶点折叠）不符；本文以当前源码为准。
