# GNXEngine 的 GPU 两阶段 Hi-Z 遮挡剔除

> 本文以 `c5c66db5` 的[延迟渲染管线](RenderingPipeline.md)为准，讨论主相机的静态子网格。第 1～6 节讲解现有实现，第 7 节给出 Bistro 实测，第 8 节列出尚未实施的改进和验收方法。

## 两阶段流程速览

**用上帧深度预测谁可以先不画，再用本帧深度确认谁真的被挡住。** 相邻两帧的遮挡关系通常变化不大，所以预测能减少深度预绘的工作量。相机移动时，复测能让刚露出来的物体当帧就出现。

![两阶段流程与三条子网格命令的实例数变化](figures/occlusion-pipeline.svg)

*图 1　GPU 直接修改每个静态子网格的间接绘制命令。`instanceCount` 为 1 时绘制，为 0 时跳过。虚线表示跨帧复用。*

1. **第一阶段，预测遮挡。** GPU 先排除本帧视锥外的子网格，再把视锥内不透明子网格的世界包围盒（AABB）投影到上帧画面，查询上帧深度金字塔（HZB）。疑似完全被挡住的暂缓绘制，其余进入预绘。首帧没有历史，只做视锥剔除。
2. **预绘深度，构建本帧 HZB。** `DepthPass` 从当前视角绘制早期保留的物体，只写深度。`BuildCurrentHZB` 将深度图逐级缩小，生成的金字塔供本帧复测和下一帧预测使用。
3. **第二阶段，复测遮挡。** `CullLate` 用本帧相机矩阵和本帧 HZB，只复测视锥内暂缓绘制的子网格。仍能确认完全遮挡的，实例数保持为 0，其余恢复为 1。
4. **合并绘制。** `BasePass` 读取同一批命令，绘制早期保留和复测补回的物体，写入 G-Buffer 并补齐深度。例如，相机横移后，门后的椅背露了出来。复测把椅子的实例数从 0 改回 1，`BasePass` 就能直接画出椅背，无需第二次深度预绘。

**怎样判断完全遮挡？** 两阶段都把包围盒的 8 个角投影到屏幕，得到一个矩形和包围盒最近点的深度。GPU 按矩形大小选择 HZB 层级，通常读 1～4 个纹素就能覆盖整个矩形。

引擎采用 Reverse-Z，深度值越大越近。建塔时每块取最小值，记录块内最远的深度。只有当**整个投影区域里最远的遮挡表面仍比包围盒最近点更靠近相机**时，才能判定完全遮挡。哪怕有一个像素露出背景，最小值就会变成 0，测试会保留这个子网格。

## 1. 一帧中谁读写可见性

入口是 [`DeferredSceneRenderer::Render`](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L148)。它创建图形队列的命令缓冲，收集场景，先直接录制一次计算，再声明 FrameGraph 各通道。下面的顺序对定位抓帧事件很重要。

| 顺序 | 入口或事件 | 输入 | 产生的结果 |
| --- | --- | --- | --- |
| 1 | [`UpdateAndCull`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L218) · `SceneCull_Phase1` | 当前世界包围盒、当前视锥、上帧矩阵与深度金字塔 | 在 FrameGraph 外写入早期实例数 |
| 2 | [`DepthPass`](../Engine/Runtime/RenderSystem/source/DepthRenderer.cpp#L142) | 早期实例数，以及各自走独立绘制路径的几何体 | 以 0 清除全分辨率相机深度，绘制后保存 |
| 3 | [`ShadowMap`](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L281)（可选） | 光源视角、投影物列表 | 单独的阴影深度，不替换相机深度 |
| 4 | [`OcclusionHZBCull`](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L800) | 上述相机深度、早期命令 | `BuildCurrentHZB` 建塔，`CullLate` 原地合并实例数 |
| 5 | [`BasePass`](../Engine/Runtime/RenderSystem/source/GBufferRenderer.cpp#L230) | 合并后的命令、预深度 | 生成 G-Buffer，并补齐新可见物体的深度 |
| 6 | [`HiZPass`](../Engine/Runtime/RenderSystem/source/HiZPass.cpp#L45)（可选） | **补画后的最终深度** | 为 SSR 等后续用途生成独立的深度数据 |

### 1.1 什么时候启用两阶段剔除

[`SceneCullingPass::Initialize`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L81) 创建 `SceneCull`、`HiZGeneration` 两条计算管线和参数缓冲。前者或参数缓冲创建失败时，剔除通道无法初始化，绘制通道没有间接参数便走直接绘制。若只有建塔管线不可用，仍可对有纹理绑定的命令执行视锥测试。

在主相机存在、GPU 剔除开启且初始化成功时，渲染器调用 `UpdateAndCull`。此时才按视口分配 HZB。[`IsOcclusionReady`](../Engine/Runtime/RenderSystem/include/SceneCullingPass.h#L76) 还要求遮挡开关、建塔管线和两张纹理均可用。只有再拿到有效间接缓冲和相机深度句柄，渲染器才会注册复测通道。因此启动日志中的 `enabled` 不能单独证明本帧已执行复测。

### 1.2 两处 Hi-Z 为什么要分开

Hi-Z 或 HZB（Hierarchical Z-Buffer）把一片像素的深度归约成一个值，逐级缩小，让大面积遮挡测试只需读取少量纹素。这里有两个名称相近的生产者。

- **遮挡剔除**由 `SceneCullingPass` 持有两张跨帧的 `R32Float` 多级纹理。它在 `BasePass` **之前**建塔，当前帧读它做复测，下一帧读它做预测。补画物体没有写进这座塔。少一部分遮挡物可能让下一帧多画一些物体。
- **屏幕空间反射**走 `BasePass` **之后**的 `HiZPass`。启用 SSR 且允许 Hi-Z 加速时，每个 16×16 像素块生成一对最小和最大深度，输出单层 `RG32Float`。该通道的另一种模式是独立的 `R32Float` 金字塔，首层宽高按一半向下取整且不小于 1。SSR 的深度范围必须与追踪时采样的最终 `gDepth` 一致。

因此，关闭 `GNX_SSR_HIZ` 不会关掉遮挡剔除。`Render` 里注册 `OcclusionHZBCull` 的条件也独立于 `mEnableOptionalPasses`。不能把 SSR 的深度范围提前到预深度之后生成，否则椅背虽已补画，反射追踪却可能跳过它所在的深度区间。

## 2. 从场景节点生成 GPU 输入

### 2.1 谁接受测试，谁能挡住别人

[`CollectMeshesRecursive`](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L1205) 遇到不可见节点会跳过整棵子树。静态 `MeshRenderer` 产生 `DepthMeshItem`，带上网格、材质列表、节点的 `objectUBO` 和世界矩阵。任一材质的 `IsTransparent()` 为真，整个网格会进入 `transparentItems`。其余静态网格才交给 `SceneCullingPass`，按子网格展开。

| 对象 | 当前相机的静态剔除路径 | 对本帧 HZB 的贡献 |
| --- | --- | --- |
| 普通不透明、虚拟纹理（VT）不透明 | 视锥测试和两阶段遮挡测试 | 早期保留且通过深度测试的片元 |
| `alphaMask > 0` 的镂空子网格 | 只做视锥测试，跳过两次遮挡判定 | 预深度中通过 Alpha 裁剪的部分可遮挡别的对象 |
| 透明网格，如玻璃 | 另走 WBOIT 透明通道 | 不进入这次预深度 |
| 蒙皮、`DeferredGeometry`、地形 | 独立绘制，地形还有自己的剔除逻辑 | 只要写入同一张预深度，便能贡献遮挡 |

阴影绘制需要保留相机看不见但能向可见区域投影的物体。VT 反馈也有自己的收集列表。这两条路径都不直接使用主相机的 `instanceCount`。

### 2.2 包围盒如何跟绘制命令对齐

1. [`Mesh::ComputeSubMeshBounds`](../Engine/Runtime/RenderSystem/include/mesh/Mesh.cpp#L154) 在子网格的 `[firstIndex, firstIndex + indexCount)` 内遍历索引，取 `indices[i] + baseVertex` 对应的顶点位置，缓存局部轴对齐包围盒（AABB）。
2. [`TransformBounds`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L31) 把局部盒的 8 个角逐一乘以当前世界矩阵，再逐轴取最小、最大值。旋转或负缩放后，原来的两个对角点未必仍是各轴的极值。
3. [`UpdateAndCull` 的展开循环](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L242) 跳过缺少网格或 `objectUBO` 的项。只有一个材质时共用第 0 项，否则按子网格索引取材质。只要有一个材质为 `VirtualTexturePBR`，整个网格的 `useVT` 就为真。镂空标记按子网格计算。
4. 按相同顺序追加 `StaticDrawCommand`、世界包围盒和间接参数。当前命令总数记为 `N`，即着色器中的 `meshCount`。同一网格出现在不同节点时，各自有世界包围盒和命令。

| 资源 | 第 `i` 条命令的内容 | 每帧用途 |
| --- | --- | --- |
| `mDrawCommands[i]` | mesh、subMeshIndex、对象 UBO、材质、useVT、字节偏移 | CPU 绑定资源，两个绘制通道共享 |
| `gBounds[i]` | `float4(worldMin.xyz, skipOcclusion)` | `w = 1` 表示镂空，仍须通过视锥测试 |
| `gBounds[N+i]` | `float4(worldMax.xyz, 0)` | 上界与下界分成连续两段，分界用本帧 `N` |
| `gIndirectArgs[i]` | 5 个 32 位字段，共 20 字节 | CPU 填静态字段，GPU 两次更新实例数 |
| `cbSceneCull` | 6 个平面、前后两帧 VP、两组 HZB 信息、`N`、阶段和视口尺寸 | 两阶段各用一份 UBO，避免延迟执行时覆盖早期参数 |

[CPU 结构](../Engine/Runtime/RenderCore/include/RenderDefine.h#L524)与 [HLSL 结构](../Engine/Shader/built-in/Surface/IndexedDrawCommand.hlsl#L5)按下表对应。命令 `i` 的起点为 `i × sizeof(DrawIndexedIndirectCommand) = 20i` 字节。

| 字段 | 相对字节偏移 | CPU 初值 | 绘制时的含义 |
| --- | ---: | --- | --- |
| `indexCount` | 0 | `sub.indexCount` | 索引个数 |
| **`instanceCount`** | **4** | **0** | **GPU 唯一改写的字段，0 跳过，1 绘制** |
| `firstIndex` | 8 | `sub.firstIndex` | 起始索引，以索引个数计 |
| `vertexOffset` | 12 | `sub.baseVertex` | 有符号的顶点偏移 |
| `firstInstance` | 16 | 0 | 首个实例编号 |

例如，抓帧检查从 0 开始编号的第 37 条命令，绘制偏移是 740 字节，实例数字段在 744 字节。若 `N = 1,495`，它的最小角和最大角分别在 `gBounds[37]` 和 `gBounds[1532]`。跨帧可以改变命令顺序，因为历史查询投影的是本帧包围盒，未用旧索引查可见性。**同一帧内**这三份数组的顺序必须一致。

## 3. Phase 1 如何决定谁先画

[`SceneCull.shader::CS`](../Engine/Shader/built-in/SceneCull.shader#L137) 每组 64 个线程，两个阶段都派发 `ceil(N / 64)` 组。每个线程负责一条命令，越界直接退出。第二阶段仍覆盖完整数组，只有待复测的线程执行昂贵的 HZB 查询。

### 3.1 当前视锥先排除画面之外的物体

CPU 使用 `camera->GetUnjitteredProjectionMatrix() * camera->GetViewMatrix()`，以 `InitFrustum(vp, true)` 从当前帧 VP 提取 6 个平面。`true` 指定 NDC 深度范围为 `[0,1]`。[`Frustum::createPlane`](../Engine/Runtime/MathUtil/source/Frustum.cpp#L272) 对法线长度为零的退化平面跳过归一化，适配无限远投影。

[`AABBInFrustum`](../Engine/Shader/built-in/Culling.hlsl#L13) 对每个平面 `(n,d)` 按 `n` 的符号选取盒上沿法线方向最远的角点 `p`。若连该点都满足 `dot(n,p) + d < 0`，整个盒就在平面外。相交的包围盒会保留。两阶段都使用**本帧**的这组平面，即使第一阶段的深度采样使用历史矩阵。

### 3.2 历史深度只让候选暂缓绘制

[历史条件及参数上传](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L307)要求遮挡可用、`mHistoryValid` 为真、上一张纹理索引有效，而且前后帧视口宽高相同。`prevHzbInfo` 与 `curHzbInfo` 都用 `xy` 存首层尺寸、`z` 存层数、`w` 表示本次查询可用。

```text
F = 当前视锥内的命令
E = F 中满足下面任一条件的命令
    · 跳过遮挡测试（镂空）
    · 没有有效历史
    · 用上帧 VP 和上帧 HZB 无法证明被遮挡
T = F 减去 E，等待本帧复测

Phase 1 写入    instanceCount[i] = (i 属于 E) ? 1 : 0
```

首帧、视口变化后以及空命令帧之后，正常情况下 `E = F`。即使没有有效历史，代码也会绑定一张可用的 HZB 纹理满足着色器资源布局，`prevHzbInfo.w = 0` 阻止实际读取。若连纹理都缺失，代码尝试把全部实例数设为 1，此时连 GPU 视锥测试也没有运行。

上一帧 VP 投影的是**当前世界 AABB**。相机移动、物体移动甚至遮挡物消失，都可能让历史预测失准。误判为可见会增加预深度开销，误判为遮挡会让命令进入 `T`。后一种情况必须在本帧复测，不能直接丢弃。

## 4. 深度金字塔如何证明完全遮挡

### 4.1 Reverse-Z 的两个极值

[`BuildSetting`](../Engine/Runtime/RenderSystem/include/BuildSetting.h#L19) 默认启用 Reverse-Z，[`Camera::SetLens`](../Engine/Runtime/RenderSystem/source/Camera.cpp#L66) 创建无限远透视投影。在相机前方，设备深度为 `near / (-z_view)`，近处趋近 1，远处趋近 0。[`DepthConfig`](../Engine/Runtime/RenderCore/include/RenderDefine.h#L426) 将深度清为 0，预深度使用 `Greater`，每个像素留下最近的已绘表面。

要跳过整个子网格，必须连它**最近的可能位置**也在整块区域的**最远遮挡深度**后面。因此对包围盒角点取最大值，对已绘深度取最小值。两者都用设备深度，比较前无需线性化。

```text
nearestDepth = max(包围盒 8 个角点的 z / w)
tileDepth    = min(覆盖整个屏幕矩形的所有 HZB 纹素)
occluded     = tileDepth > nearestDepth + 0.00001
```

严格大于才剔除。相等、差距落入偏置或区域内存在深度为 0 的空洞，都不能证明完全遮挡。固定偏置 `1e-5` 作用在设备深度上，不能把它理解为固定的世界空间距离。着色器虽含传统 Z 分支，[`SceneCullingPass` 构造函数](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L69)只在启用 Reverse-Z 时开放遮挡。

### 4.2 预深度与逐层归约

[`DepthRenderer::Render`](../Engine/Runtime/RenderSystem/source/DepthRenderer.cpp#L172) 使用默认 `Depth32Float` 深度附件。静态子网格由 `DrawMeshDepthOnlyIndirect` 消费早期结果。没有实例的命令不产生片元。其他几何路径可以继续向该附件写深度。

[`EnsureHzbTextures`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L130) 分配两张支持着色器读写的纹理。[`BuildCurrentHZB`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L501) 逐 mip 绑定源视图和目标视图。首层读预深度，其余层读取前一层。每层单独派发，默认线程组为 8×8，组数分别对目标宽高向上取整。

| 层级 | 尺寸规则 | 每个纹素名义上覆盖的原图区域 |
| --- | --- | --- |
| mip 0 | `W0 = ceil(W/2)`，`H0 = ceil(H/2)` | 2×2 |
| mip 1 | `max(1, W0 >> 1)`，`max(1, H0 >> 1)` | 4×4 |
| mip m | `max(1, W0 >> m)`，`max(1, H0 >> m)` | 边长 `2^(m+1)` 的块 |

达到 1×1 或 [`kMaxHiZLevels = 16`](../Engine/Runtime/RenderSystem/include/HiZPass.h#L24) 时停止。奇数尺寸需要额外留意。[`HiZGeneration.shader`](../Engine/Shader/built-in/HiZGeneration.shader#L26) 对每个轴都使用下面的半开采样区间。

```text
begin = 2 × dstPos
end   = min(begin + 2 + (srcSize & 1), srcSize)
读取 [begin, end) 内的源纹素，对二维区域取 min
```

例如中间一层宽度从 5 缩到 2，两个目标纹素分别读取 `[0,3)` 和 `[2,5)`。若固定每次只取两个值，最右侧的第 4 号像素就会丢失。它若恰好是背景，漏采会错误地把有空洞的墙判成实墙。奇数轴引入的重叠只会使最小值不变或变小，代价是可能少剔除。

### 4.3 将世界包围盒投影到屏幕

[`IsAABBOccludedFromHZB`](../Engine/Shader/built-in/SceneCull.shader#L49) 对每条候选命令求两个量。**投影矩形的大小和位置决定去哪里读，包围盒最近点的深度决定拿什么比较。** 两次查询用同一段代码，但矩阵必须与被读取的深度图配对。

| 查询 | 投影矩阵 | 绑定给 `gHiZ` 的纹理 | 遮挡判定为真时 |
| --- | --- | --- | --- |
| Phase 1 | `prevViewProj` | 上一帧预深度生成的 HZB | 暂缓绘制，交给 Phase 2 |
| Phase 2 | `currentViewProj` | 本帧预深度生成的 HZB | 保持零实例，跳过 BasePass 绘制 |

下面用一组**演算数据**从世界坐标算到四次 `Load`。假设本帧正复测一个不透明子网格，相机位于原点，朝 −Z 方向，Y 轴向上。视口 `2048×1152`，垂直视场角 90°，近裁面 `near = 0.1`。世界 AABB 的最小角为 `(-0.25, 0.30, -12)`，最大角为 `(1.75, 1.30, -10)`。

可在本地浏览器打开[交互演算示例](figures/occlusion-lab.html)。先把近面距离从 10 调到 20，观察读取层级从 mip 6 变为 mip 5。再重置算例，勾选背景像素，观察同一组纹素如何改变判定。示例使用合成的遮挡深度，与第 7 节的 Bistro 实测分开。

#### 第一步　投影 8 个角，同时保留最近深度

线程从 `gBounds[i].xyz` 和 `gBounds[N+i].xyz` 取世界包围盒两端。每个轴各取最小或最大值，组合成 8 个角。对象的世界矩阵已经在 CPU 端应用过，这里直接乘 VP。CPU 构造 `P × V`，HLSL 沿用引擎的 [`mul(float4(corner, 1), viewProj)`](../Engine/Shader/built-in/SceneCull.shader#L71) 写法。

```hlsl
// 展示 Reverse-Z 分支，corners 按 SceneCull.shader 构造。
if (hzbInfo.w < 0.5) return false;
float2 ndcMin = float2(1e30, 1e30);
float2 ndcMax = float2(-1e30, -1e30);
float nearestDepth = 0.0;

[unroll]
for (int i = 0; i < 8; ++i)
{
    float4 clip = mul(float4(corners[i], 1.0), viewProj);
    if (clip.w <= 1e-4) return false;
    float3 ndc = clip.xyz / clip.w;
    if (ndc.z < 0.0 || ndc.z > 1.0) return false;
    ndcMin = min(ndcMin, ndc.xy);
    ndcMax = max(ndcMax, ndc.xy);
    nearestDepth = max(nearestDepth, ndc.z);
}
```

这里 `false` 的含义是**无法证明被遮挡**。某个角在相机后面、过于接近投影奇点或越过深度裁剪范围时，直接保留候选。某个角的 `x/w` 或 `y/w` 超出 `[-1,1]` 则不必立即退出，下一步会裁掉屏幕外的部分。

**为什么 8 个角就够？** 当所有角的 `w` 都为正时，盒内任一点都能写成 8 个角的凸组合。透视除法后，它仍是投影后各角的加权平均，只是权重变成了 `λᵢwᵢ / Σ(λⱼwⱼ)`。因此 `x/w`、`y/w`、`z/w` 各自的极值都能在角点取得。三个极值可以来自不同的角。只投影 `aabbMin`、`aabbMax` 两点会漏掉其他角，使用盒心深度也可能把露在遮挡物前面的部分误剔除。

本例视图矩阵为单位矩阵。按 [`CreateInfiniteReverseZPerspective`](../Engine/Runtime/MathUtil/source/Matrix4x4.cpp#L384) 展开，把相机前方的轴向距离记作 `d = -z_view`。

```text
f = 1 / tan(FOVy / 2) = 1
aspect = W / H = 16 / 9
clip = (x × f / aspect, y × f, near, d)
ndc  = (0.5625 × x / d, y / d, 0.1 / d)
```

例如右上方的近侧角 `(1.75, 1.30, -10)` 得到 `clip = (0.984375, 1.30, 0.1, 10)`。除以 `w = 10` 后，`ndc = (0.0984375, 0.13, 0.010000)`。远侧四个角深度约为 `0.008333`，近侧四个角都是 `0.010000`，所以 `nearestDepth = 0.010000`。直接拿裁剪空间的 `clip.z` 比较会出错，在这个投影下两面的 `clip.z` 都是 `0.1`。

#### 第二步　从 NDC 得到闭区间像素矩形

[屏幕映射](../Engine/Shader/built-in/SceneCull.shader#L88) 使用**完整视口**的宽高。屏幕左上角为原点，向右为正 X，向下为正 Y。因此，上边界取最大的 NDC Y，下边界取最小的 NDC Y。

```text
pixelMin = ((0.5 + 0.5 × ndcMin.x) × W, (0.5 - 0.5 × ndcMax.y) × H)
pixelMax = ((0.5 + 0.5 × ndcMax.x) × W, (0.5 - 0.5 × ndcMin.y) × H)

本例每个角的屏幕坐标
u = 1024 + 576 × x / d
v =  576 - 576 × y / d
```

本例的盒面与视平面平行，可把同一深度的四个角写在一行。每行的两组 X、Y 端点两两组合即为四个投影点。任意相机姿态仍按上述循环逐角计算。

| 盒面 | 屏幕 X 范围 | 屏幕 Y 范围 | 设备深度 |
| --- | --- | --- | ---: |
| 近侧面，`z = -10` | 1009.6 ～ 1124.8 | 501.12 ～ 558.72 | 0.010000 |
| 远侧面，`z = -12` | 1012 ～ 1108 | 513.6 ～ 561.6 | 0.008333… |

![世界包围盒的八个角投到屏幕，近侧面决定最近深度，远侧面决定矩形下边界](figures/occlusion-projection.svg)

*图 2　屏幕空间局部放大。整个盒子都在视线中心上方，远侧面的投影更靠近屏幕中心。若只看近侧面，屏幕下边界会少算 `561.6 - 558.72 = 2.88` 像素。*

对全部投影点取并集，得到 `pixelMin = (1009.6, 501.12)`、`pixelMax = (1124.8, 561.6)`。按照着色器的顺序向外取整、额外扩 1 像素、裁到有效像素范围。

```text
lo = max(floor(pixelMin) - 1, (0, 0))     = (1008, 500)
hi = min(ceil(pixelMax)  + 1, (W-1, H-1)) = (1126, 563)
若任一轴 lo > hi，放弃本次遮挡判定

widthPx  = 1126 - 1008 + 1 = 119
heightPx =  563 -  500 + 1 =  64
dim      = max(widthPx, heightPx) = 119
```

这里的 `hi` 是**最后一个包含在内的像素**，算长度时要加 1。少算一个像素可能使 129 变成 128，进而选错一级。外扩也能容纳 [TAA 的半像素抖动](../Engine/Runtime/RenderSystem/source/SceneManager.cpp#L499)。它只作用于 HZB 查询，救不回之前已被视锥拒绝的对象。

### 4.4 用矩形长边选择 HZB 的哪一级

[层级选择循环](../Engine/Shader/built-in/SceneCull.shader#L102)只看外扩并裁剪后的矩形长边 `dim`，不直接按物体到相机的距离选层。一个近处的小物体和一个远处的大物体，只要投影尺寸相同，就会选同一层。

全分辨率深度是建塔的输入。**HZB 的 mip 0 已经缩小过一次**，名义上每个纹素覆盖原图 2×2 个像素。因此 mip `m` 的名义块边长为 `B = 2^(m+1)`。代码从细到粗，选第一个满足 `B >= dim` 的层，若没有则停在最后一层。

```hlsl
uint dim = max(uint(hi.x - lo.x + 1), uint(hi.y - lo.y + 1));
uint mipCount = max((uint)hzbInfo.z, 1u);
uint level = 0;
while (level + 1 < mipCount && (1u << (level + 1)) < dim)
    ++level;
uint block = 1u << (level + 1);
```

对正整数 `dim`，等价的数学表达式是 `level = clamp(ceil(log2(dim)) - 1, 0, mipCount - 1)`。减 1 正是因为 mip 0 对应 2 像素。源码用整数移位，长边恰好等于块边长时停止，不会再向上多选一层。

| 外扩后的长边 `dim` | 选择的 mip | 块边长 `B` | 本例中该层的纹理尺寸 |
| --- | ---: | ---: | ---: |
| 1～2 | 0 | 2 | 1024×576 |
| 3～4 | 1 | 4 | 512×288 |
| 5～8 | 2 | 8 | 256×144 |
| 9～16 | 3 | 16 | 128×72 |
| 17～32 | 4 | 32 | 64×36 |
| 33～64 | 5 | 64 | 32×18 |
| **65～128** | **6** | **128** | **16×9** |
| 129～256 | 7 | 256 | 8×4 |

对上一步的 `119×64` 像素矩形，mip 5 的块宽为 64，仍小于 119。到 mip 6，`128 >= 119`，停止。**只读 mip 6**。循环中的 0～5 只是试算候选块大小，期间没有访问纹理。

![同一个矩形在 mip 5 横跨三列，在 mip 6 只横跨两列](figures/occlusion-mip.svg)

*图 3　两个网格显示同一片屏幕区域。mip 5 需要覆盖列 15、16、17 和行 7、8。mip 6 只需覆盖列 7、8 和行 3、4。*

**为什么块边长至少要等于矩形长边？** 长度不超过 `B` 的连续像素区间即使起点没有对齐，也至多跨越一条块边界。于是每个轴最多碰到两个纹素，两轴合计只需读 1、2 或 4 次。代码以长边给出这个上限，未按每个矩形的具体对齐方式逐层尝试。若层数受到上限截断，实际读取次数仍由下一节的坐标循环决定。

- 选细一级也能做保守测试，前提是遍历**所有**相交纹素。图 3 左侧若只读四角，就会漏掉第 16 列。假设屏幕像素 `(1040, 520)` 是唯一的背景空洞，它在 mip 5 的坐标是 `(16, 8)`，恰好会被漏掉。
- 选粗一级会把更多矩形外区域纳入最小值。背景深度 0 也更容易进入结果，导致本可剔除的物体被保留。

### 4.5 从屏幕坐标算出每一次 Load

**谁决定读取哪一层？** 建塔时，[`BuildCurrentHZB`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L533) 为源和目标指定单独的 mip 视图。查询时，[Phase 1](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L436) 和 [Phase 2](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L579) 只调用 `SetTexture("gHiZ", texture)`，绑定整条 mip 链。每个 GPU 线程根据自己的投影矩形选 `level`，同一批线程可以读取不同层。以 Vulkan 为例，可对照 [`GetImageView` 与 `GetMipLevelImageView`](../Engine/Runtime/RenderCore/source/vulkan/VKComputeEncoder.cpp#L140) 及[视图包含的层数](../Engine/Runtime/RenderCore/source/vulkan/VKTextureBase.cpp#L134)。

`hzbInfo.xy` 给的是 **mip 0 的纹素尺寸**。前面求出的 `lo`、`hi` 仍是**原始视口的整数像素坐标**。先按 `block` 整除，再夹到真实 mip 边界。若在此之前又把坐标折半，读到的区域就会偏向左上角。

```hlsl
uint mipW = max((uint)hzbInfo.x >> level, 1u);
uint mipH = max((uint)hzbInfo.y >> level, 1u);
uint tx0 = min((uint)lo.x / block, mipW - 1);
uint tx1 = min((uint)hi.x / block, mipW - 1);
uint ty0 = min((uint)lo.y / block, mipH - 1);
uint ty1 = min((uint)hi.y / block, mipH - 1);

float tileDepth = 1.0;
for (uint ty = ty0; ty <= ty1; ++ty)
    for (uint tx = tx0; tx <= tx1; ++tx)
        tileDepth = min(tileDepth, gHiZ.Load(int3(tx, ty, level)));
return tileDepth > nearestDepth + kOcclusionDepthBias;
```

[`gHiZ.Load(int3(tx, ty, level))`](../Engine/Shader/built-in/SceneCull.shader#L112) 的前两个分量是该层内从 0 开始的整数列号和行号，第三个分量是 mip 编号。这里没有归一化 UV、半纹素偏移、双线性过滤或自动 LOD。过滤会把小深度和大深度混合，可能抹掉本应阻止剔除的空洞。

```text
mipW = 1024 >> 6 = 16        mipH = 576 >> 6 = 9
tx0 = floor(1008 / 128) = 7   tx1 = floor(1126 / 128) = 8
ty0 = floor( 500 / 128) = 3   ty1 = floor( 563 / 128) = 4
读取次数 = (8 - 7 + 1) × (4 - 3 + 1) = 4
```

为演示深度比较，假设这四个纹素的值如下。此视口在 mip 6 之前都能整除，表内给出的覆盖区间为闭区间。

| 按循环顺序执行的读取 | 覆盖的原图 X | 覆盖的原图 Y | 读到的深度 | 累计最小值 |
| --- | --- | --- | ---: | ---: |
| `gHiZ.Load(int3(7, 3, 6))` | 896～1023 | 384～511 | 0.015 | 0.015 |
| `gHiZ.Load(int3(8, 3, 6))` | 1024～1151 | 384～511 | 0.014 | 0.014 |
| `gHiZ.Load(int3(7, 4, 6))` | 896～1023 | 512～639 | 0.013 | 0.013 |
| `gHiZ.Load(int3(8, 4, 6))` | 1024～1151 | 512～639 | 0.012 | 0.012 |

**边缘为什么还要做 `min`？** 换成 1920×1080 的视口，mip 0 是 960×540，mip 6 只有 `15×8`。最底一行 `y = 1079` 除以 128 得到 8，合法的最后一行却是 7。着色器将其夹到 7。按第 4.2 节的奇数轴归约规则往回推，第 7 行实际覆盖原图 `[896,1079]`，所以底边仍被统计。`block` 是寻址用的名义步长，奇数尺寸下的实际覆盖可能更宽。

### 4.6 把读取结果与物体最近点比较

沿用上面的四次读取。预深度每像素保留已画表面中最近的一个，HZB 再从这些表面里取最远值。用全区域的最小值做比较，相当于要求**每个覆盖像素**都存在一个比包围盒最近点还近的表面。

取物体可能覆盖的任一像素 `p`。因为测试矩形包含了它，像素已有的深度 `Dscene(p)` 至少为 `tileDepth`。因为几何体被包围盒包含，该像素上待绘片元的深度 `Dobject(p)` 至多为 `nearestDepth`。因此，下面的不等式一旦成立，物体的每个片元都会被当前深度挡住。

```text
Dscene(p) ≥ tileDepth > nearestDepth + bias ≥ Dobject(p) + bias
```

代入算例中的数值。

```text
物体最近深度     nearestDepth = 0.1 / 10 = 0.010000
遮挡区域最小深度 tileDepth    = min(0.015, 0.014, 0.013, 0.012) = 0.012
判定阈值         threshold    = 0.010000 + 0.00001 = 0.010010
本帧复测         0.012 > 0.010010 成立，instanceCount 保持 0
```

把设备深度换回轴向距离，最远的遮挡表面距相机约 `0.1 / 0.012 = 8.33` 个单位，包围盒最近面距相机 10 个单位，因此整个盒都在后面。着色器直接用设备深度比较，不用做这次除法。

**用盒心会发生什么？** 假设一道墙距相机 10.5 个单位，覆盖整个查询区域。墙的深度约为 `0.009524`，盒心深度约为 `0.1 / 11 = 0.009091`。用盒心比较会判定整盒被挡住，尽管物体可能伸到墙前的 10 个单位处。使用最近点 `0.010000` 就会保留它。

保持前三个值不变，只改最后一次 `Load`，结果会怎样？

| 右下纹素的值 | 判定 | Phase 2 的写回 |
| ---: | --- | --- |
| 0.012 | 所有块都满足严格大于 | 保持 0，跳过绘制 |
| 0.010005 | 比最近点略近，但差距小于偏置 | 恢复为 1 |
| 0.009 | 该块有深度落在盒子最近面之后，无法证明完全遮挡 | 恢复为 1 |
| 0 | 有未写深度的背景像素 | 恢复为 1 |

这里“恢复为 1”只意味着允许绘制。哪怕背景空洞位于包围矩形外，只要与矩形共用一个被读取的块，也会让整个子网格被保留。最终可见像素由 BasePass 的深度测试决定。

![Reverse-Z 数值例子，四个块全遮挡与一个背景像素造成的差别](figures/occlusion-depth.svg)

*图 4　示例数据。黄色矩形是已外扩的闭区间 `[2,5] × [2,5]`，边长为 4 像素。mip 0 的块边长为 2，故选 mip 1。矩形在两轴都跨过块边界，必须读满四块。*

图 4 把同一规则缩小到 8×8 像素。初始最小值 `0.69 > 0.58 + 1e-5`，可以跳过绘制。只将白点所在的一个像素改为背景，左下块的深度就降到 0，命令必须恢复。

## 5. Phase 2 如何恢复新露出的物体

### 5.1 只复测早期实例数为零的视锥内命令

[`CullLate`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L548) 绑定当前 HZB、当前帧槽的包围盒和同一张间接参数表。它换用 `phase = 1` 的常量缓冲。在[着色器的第二阶段](../Engine/Shader/built-in/SceneCull.shader#L168)，每个线程读取自己上一次写入的值。

```text
early = gIndirectArgs[i].instanceCount != 0
late  = false
if inFrustum and not early:
    late = (当前 HZB 标志无效) or (当前 VP 与 HZB 无法证明遮挡)
gIndirectArgs[i].instanceCount = (early or late) ? 1 : 0
```

这条合并规则有两个重要性质。第一，已经写过预深度的早期对象始终保留，不会拿它自己的深度反过来淘汰它。第二，视锥外的命令即便实例数为 0，也不会被复测恢复。以第 3 节的集合表示，若 `L` 是 `T` 中需要补画的部分，则最终绘制集为 `E ∪ L`，真正因遮挡省去的部分为 `T − L`。

**为什么只用不完整的预深度也可以做复测？** 在包围盒可靠、投影覆盖完整、预深度确实来自不透明表面的前提下，少画了一个近处遮挡物，只会让对应像素的 Reverse-Z 值变小或不变。对区域再取最小值，遮挡条件只会更难成立。两个同时恢复的物体可能彼此遮挡，交给后续逐像素深度测试解决。

### 5.2 BasePass 为什么能补画

[`GBufferRenderer::CreateGBufferPipeline`](../Engine/Runtime/RenderSystem/source/GBufferRenderer.cpp#L387) 为普通和 VT 材质分别创建不透明与镂空管线。`BasePass` 以 `LOAD` 保留预深度，以 `STORE` 保存结果。

| 静态子网格 | 预深度行为 | BasePass 深度状态 | 原因 |
| --- | --- | --- | --- |
| 早期保留的不透明物体 | 正常写深度 | `GreaterEqual`，写深度 | 相同深度的表面可以通过 |
| 复测恢复的不透明物体 | 实例数为 0，未写深度 | **同一个** `GreaterEqual` 管线，写深度 | 更近的片元可以替换旧深度，后续物体也能受它遮挡 |
| 镂空物体 | 采样 Alpha 并裁剪 | `Equal`，不写深度 | 只有预深度留下的表面才能通过，孔洞保持开放 |

沿用图 1 的椅子。假设预深度里门后墙面的设备深度为 `0.21`，椅背为 `0.58`。若只用 `Equal`，椅背即使恢复为 1 个实例也会被拒绝。采用 `GreaterEqual` 后，`0.58 >= 0.21`，椅背能同时更新 G-Buffer 和深度。另一处已有 `0.80` 的门框，椅背则仍会被挡住。

镂空路径还依赖[`DrawMeshDepthOnlyIndirect`](../Engine/Runtime/RenderSystem/include/mesh/MeshDrawUtil.cpp#L490) 取得遮罩管线、UV0 和 `diffuseTexture`。满足条件时，[`DepthGenerateMasked.shader`](../Engine/Shader/built-in/DepthGenerateMasked.shader#L27) 执行 `clip(alpha - 0.5)`。如果树叶孔洞挡住了后方物体，应先检查这些绑定和预深度。仅仅跳过树叶自身的遮挡测试，无法纠正它错误写入的实心深度。

> **阅读源码时注意**　`SceneCull.shader` 文件头还提到 `gIndirectEarly`、`gIndirectLate` 和延迟深度通道。实际资源声明只有 [`gIndirectArgs`](../Engine/Shader/built-in/SceneCull.shader#L35)，第二阶段原地合并。当前 [`Render` 调度](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L290)没有第二次 PreDepth，也没有专门区分 early 和 late 的不透明 PSO。

## 6. 资源生命周期与同步

### 6.1 三个帧槽，两张历史纹理

[`SceneCullingPass.h`](../Engine/Runtime/RenderSystem/include/SceneCullingPass.h#L131) 中有两套独立的轮转逻辑。它们解决的问题不同。

| 资源 | 索引 | 约束 |
| --- | --- | --- |
| 两份参数 UBO、包围盒、间接参数、统计 | `fi = mFrameIndex % 3` | `UpdateAndCull` 保存 `mActiveFrame` 后递增帧号，`CullLate` 必须继续使用原槽 |
| 持久 HZB | `mLastHzbIndex` 与另一张纹理 | 正常帧读上一张、写另一张。尺寸变化时重建并废弃历史 |
| FrameGraph 相机深度 | `DepthPass` 创建，`BasePass` 返回新版本句柄 | `OcclusionHZBCull` 只读原深度，后续效果读补画后的版本 |

[`EnsureBuffers`](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L181) 按容量不足时扩容。每槽按当前需求计算为 `32N` 字节包围盒、`20N` 字节间接参数、32 字节统计，另有两份 UBO。室内样本 `N = 1,495`，每帧仅两组数组的有效上传量就有 `52 × 1,495 = 77,740` 字节。切换到更小场景时分配容量可能仍大于当前需求。

以实测的 2560×1440 为例，遮挡金字塔有 11 层。

```text
1280×720 → 640×360 → 320×180 → 160×90 → 80×45 → 40×22
         → 20×11 → 10×5 → 5×2 → 2×1 → 1×1
```

每张共 1,228,763 个纹素。两张 `R32Float` 合计 `2 × 4 × 1,228,763 = 9,830,104` 字节，约 9.37 MiB，不含分配对齐、纹理视图、相机深度和独立的 `HiZPass`。在这个分辨率下，开启遮挡比仅做视锥测试多 11 次建塔派发和一次复测派发，外加第一阶段的历史查询。

### 6.2 把读写顺序落实到命令缓冲

[`RenderOcclusionHZBCullPass`](../Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp#L810) 对图声明 `Read(depth, ShaderRead)` 并调用 `SetSideEffect()`。它修改的是类成员持有的 HZB 和间接参数，图中没有对应的输出句柄。移除副作用标记会使这个通道有被编译器裁掉的风险。[`FrameGraph::Execute`](../Engine/Runtime/RenderSystem/source/FrameGraph/FrameGraph.cpp#L83) 当前按声明顺序执行，图外资源的依赖由调用者维护。

| 资源 | 必须保证的先后顺序 | 在代码中检查什么 |
| --- | --- | --- |
| 包围盒 | CPU 上传完成 → 两阶段计算读取 | `Map/Unmap`、`ShaderRead`、槽位是否一致 |
| 间接参数 | Phase 1 写 → DepthPass 读 → Phase 2 读改写 → BasePass 读 | 两次 `ComputeShaderWrite → IndirectCommandRead`，以及中间从间接读取切回计算写入 |
| 相机深度 | 深度附件写 → 建塔采样 → 恢复深度附件读写 | [`builder.Write(preDepthTexture, DepthStencilAttachment)`](../Engine/Runtime/RenderSystem/source/GBufferRenderer.cpp#L156) 产生新版本，后续用 `gbufferData.depthTexture` |
| 遮挡 HZB | 上一级写完 → 下一级读取 → 全链可读 → 本帧复测和下一帧预测 | 建塔使用单 mip 视图，剔除使用覆盖全 mip 的 `gHiZ` 视图 |

纹理双缓冲本身不保证 GPU 同步。当前在同一图形队列的命令缓冲上录制。若以后把建塔移到异步计算队列，要将私有资源的跨队列读写纳入依赖，并保证复用纹理前旧读者已结束。

### 6.3 三个后端的检查入口

[`MeshDrawUtil`](../Engine/Runtime/RenderSystem/include/mesh/MeshDrawUtil.cpp#L470) 对每个子网格绑定管线、对象和材质，再调用 `DrawIndexedPrimitivesIndirect`，`drawCount = 1`、`stride = 20`。GPU 通过零实例跳过几何工作，CPU 仍逐条录制命令。调试器里看到的 Draw 事件数可以保持不变。

- **Vulkan** 的 [`VKRenderEncoder`](../Engine/Runtime/RenderCore/source/vulkan/VKRenderEncoder.cpp#L1283) 调用 `vkCmdDrawIndexedIndirect`。[缓冲屏障](../Engine/Runtime/RenderCore/source/vulkan/VulkanCommandBuffer.cpp#L933)将间接读映射到 `DRAW_INDIRECT` 阶段，计算纹理读写都可处于 `GENERAL`，相同布局下仍要处理写后读。
- **DX12** 的 [`DX12RenderEncoder`](../Engine/Runtime/RenderCore/source/dx12/DX12RenderEncoder.cpp#L1095) 走 `ExecuteIndirect`。需特别核对建塔的子资源状态，见第 8 节。
- **Metal** 的 [`MTLRenderEncoder`](../Engine/Runtime/RenderCore/source/metal/MTLRenderEncoder.mm#L805) 按偏移和步长执行间接绘制。[`MTLCommandBuffer`](../Engine/Runtime/RenderCore/source/metal/MTLCommandBuffer.mm#L341) 对 tracked 资源依赖自动的跨编码器同步，对 untracked 资源记录栅栏操作。还应单独确认同一计算编码器内逐层写读的可见性。

## 7. Bistro 实测与复现

### 7.1 同一开关在两个机位下的效果

2026-12-28 在 Windows 上以 Release 构建运行 Vulkan 后端，交换链为 2560×1440，TAA 使用默认设置。两组均开启 GPU 视锥剔除、统计和 CPU 视锥复核，唯一切换项是 `GNX_OCCLUSION_CULL`。每个组合在独立进程中固定相机，取前 5 条有效 `OcclusionCull stats` 输出的 `drawn` 中位数。

![室内有效命令数从 1055 降至 707，室外从 674 降至 662](figures/occlusion-bistro.svg)

*图 5　同一横轴表示保留的静态子网格命令数。额外剔除率以仅开启视锥剔除时的 `drawn` 为分母。*

| 默认固定机位 | 全部命令 | 视锥外 | 仅视锥的 drawn | 打开遮挡后的 5 次 drawn | 中位数 | 额外剔除 |
| --- | ---: | ---: | ---: | --- | ---: | ---: |
| `BistroInterior` | 1,495 | 440 | 1,055 | 707、707、706、707、708 | 707 | 348 条，32.99% |
| `BistroExterior` | 1,591 | 917 | 674 | 662、662、662、662、662 | 662 | 12 条，1.78% |

室内机位使用 `BistroInterior` 的相机和 `BistroInterior_Wine` 的几何体，眼点约为 `(0.052, 1.444, -1.430)`，垂直视场角 38°。室外为日景，眼点 `(-10.9, 2.9, 5.2)`，垂直视场角 55°。不同烘焙版本、视口和相机会改变结果。两个机位的 CPU 视锥复核分别为 1,055 与 674，和 GPU 的 `frustumVisible` 一致。

遮挡剔除在室内机位省去了约三分之一的视锥内命令，在室外机位省去的比例不足 2%。两个机位都要承担相同分辨率的建塔成本。**计数不能推导帧率增益**，因为每条命令的三角形数、材质成本和覆盖面积都不同。本次验证只比较可见性计数，未测 GPU 耗时，也未做逐像素一致性测试。

### 7.2 读懂统计

[`gStats` 的写入](../Engine/Shader/built-in/SceneCull.shader#L162)按 `[视锥内, 早期保留, 复测, 补画, 总命令]` 排列。一次正常完成两阶段的帧应满足以下关系。

```text
frustumCulled = total - frustumVisible
lateTested    = frustumVisible - early
drawn         = early + late
occluded      = frustumVisible - drawn = lateTested - late
```

室内样本的一条实际输出如下。

```text
OcclusionCull stats: total=1495 frustumCulled=440 frustumVisible=1055 drawn=707 occluded=348 early=705 late=2 lateTested=349 history=valid
```

`705 + 2 = 707`，`1,055 - 707 = 348`，但 `349 - 2 = 347`。这一条差异来自[统计回读](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L444)的计算口径。代码约每 60 次取一次两帧前的槽，首个快照只存基准。后续用该槽累计计数的差值 `d`，按 `uses = d[4] / prevCount` 估算使用次数。`early`、`late` 和 `lateTested` 分别做整数除法，`drawn` 再由截断后的两项相加。日志中 `history` 显示的是当前调用的 `prevValid`，也不能据此还原被统计的某个单帧。

命令数变化时，该估算可能失效或被整除校验跳过。检查单帧不变量时，应在 GPU 完成后读取该帧独立的原始计数。`GNX_GPU_CULL_DEBUG` 只重算 CPU 视锥结果，无法验证 HZB 有没有错误剔除。

### 7.3 在仓库根目录复现

先按 [Bistro 说明](../demo/bistro/README.md)准备场景。下面用 PowerShell 运行四组对照。每组看到至少 5 条统计后关闭该次示例窗口，进入下一组。开关在初始化时读取，改变配置需要重新启动进程。

```powershell
cmake --build build --config Release --target bistro
$env:GNX_RENDER_BACKEND = 'vulkan'
$env:GNX_GPU_CULL = '1'
$env:GNX_GPU_CULL_DEBUG = '1'
$env:GNX_OCCLUSION_STATS = '1'
$env:GNX_TAA = '1'

foreach ($scene in @('BistroInterior', 'BistroExterior')) {
    foreach ($mode in @('0', '1')) {
        $env:GNX_OCCLUSION_CULL = $mode
        Write-Host "$scene  GNX_OCCLUSION_CULL=$mode"
        & .\build\Release\bistro.exe --static $scene
    }
}
```

| 配置 | 预期行为 |
| --- | --- |
| `GNX_GPU_CULL=1`，`GNX_OCCLUSION_CULL=1`（默认） | 资源就绪后执行两阶段剔除，首帧先建立历史 |
| `GNX_GPU_CULL=1`，`GNX_OCCLUSION_CULL=0` | 仅做 GPU 视锥测试，保留相同的间接绘制路径，适合测遮挡的增量 |
| `GNX_GPU_CULL=0` | 静态网格走直接绘制，可排查间接参数问题。该路径对同一 mesh 的镂空材质选择粒度也有变化，见 [GBuffer 直接路径](../Engine/Runtime/RenderSystem/source/GBufferRenderer.cpp#L277) |
| `GNX_OCCLUSION_STATS=1` | 开启累计计数回读和日志。关闭回读后，当前着色器依然执行 `InterlockedAdd` |
| `GNX_GPU_CULL_DEBUG=1` | 逐帧打印 CPU 视锥复核，正式计时应连同统计回读一起关闭 |

**修改着色器后先核对加载的资产。** [`ShaderAssetLoader`](../Engine/Runtime/RenderSystem/source/ShaderAssetLoader.cpp#L126) 优先加载预编译文件。[`bistro_shaders` 的清单](../demo/bistro/CMakeLists.txt#L15)没有列入 `SceneCull` 和 `HiZGeneration`。若改动上述着色器或其头文件，可在构建后按目标后端单独更新这两份生成物。下例为 Windows Vulkan，DX12 改用 `dxil`。启动时核对加载日志和 Reverse-Z 设置。

```powershell
$format = 'spirv'
foreach ($name in @('SceneCull', 'HiZGeneration')) {
    $source = (Resolve-Path "Engine/Shader/built-in/$name.shader").Path
    $output = Join-Path (Get-Location) "data_asset/Shader/$name.$format.gnxasset"
    & .\build\Release\shader_compile.exe $source -a -f $format -o $output
    if ($LASTEXITCODE -ne 0) { throw "$name 编译失败" }
}
```

## 8. 后续实现与验收建议

以下改动基于当前代码的静态检查，尚未在引擎中实施。建议先保证任何异常都不会漏画，再根据计时决定是否继续优化。

### 8.1 先处理历史发布和复测中断

当前 [`UpdateAndCull` 的末尾](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L486) 已经更新历史 VP、纹理索引和有效标记。此时图内的建塔命令还没录制。`BuildCurrentHZB` 和 `CullLate` 的返回类型都是 `void`，遇到空深度、缺少纹理或无法创建计算编码器等情况可提前退出。着色器中“当前 HZB 标志无效则补画”的分支只有在复测真正执行时才能生效。

建议把本帧待写状态与上一次有效历史分开，并让两个函数显式返回录制结果。

1. **准备阶段**先清空本帧的可见性状态。仅在相机存在、视口非零、深度路径可用且第一阶段成功时，才把本帧间接缓冲交给绘制通道。无相机或准备失败时不能复用上帧命令。若无法保证有复测机会，第一阶段将历史标志置 0。
2. **建塔阶段**在所有 mip 成功录制后，一起发布纹理索引、视口尺寸和对应的 VP。若建塔或帧提交失败，废弃本次历史。帧槽仍按 GPU 完成信号复用。
3. **补救阶段**若早期命令已被置零而建塔失败，优先执行 `curHzbInfo.w = 0` 的复测，绑定合法的占位纹理。若连复测都无法派发，`BasePass` 要在**执行回调内**检查本帧状态，按子网格直接绘制全部候选，沿用原本的材质和深度管线。不能只清除历史标记，因为那只能影响下一帧。
4. **无效包围盒**单独标记为强制保留。当前 [`Mesh::GetSubMeshBounds`](../Engine/Runtime/RenderSystem/include/mesh/Mesh.cpp#L214) 在越界时返回 `false` 并填充极大值，[调用方](../Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp#L268)未检查返回值。缺位置或空索引也可能产生极大盒。应在变换前识别哨兵、变换后检查有限性，异常时同时绕过视锥和遮挡测试。现有 `min.w = 1` 只绕过遮挡，无法覆盖这个需求。

### 8.2 核实 DX12 每一级 mip 的实际状态

当前建塔循环会在每次 `Dispatch` 之前对整张 HZB 请求 `ComputeShaderRead`，之后请求 `ComputeShaderWrite`。[DX12 的纹理屏障](../Engine/Runtime/RenderCore/source/dx12/DX12CommandBuffer.cpp#L587)跟踪整图状态，[转换辅助函数](../Engine/Runtime/RenderCore/source/dx12/DX12Helpers.h#L67)默认覆盖全部子资源，而[状态映射](../Engine/Runtime/RenderCore/source/dx12/DX12Util.cpp#L725)将两者分别映射到着色器资源读取和 UAV 写入。

对于同一张纹理的相邻两级，源 mip 要作为 SRV 读取，目标 mip 要作为 UAV 写入。仅有 [UAV 屏障](../Engine/Runtime/RenderCore/source/dx12/DX12ComputeEncoder.cpp#L284)不能表达这两个子资源各自的状态。建议用 DX12 调试层和抓帧逐级检查，必要时为 RHI 增加指定 mip 的转换，写完一级就把它转为可读，最后确保整条链可供复测读取。这是待验证的风险，本文的 Vulkan 统计不能证明 DX12 状态正确或错误。

### 8.3 回归测试与性能决策

| 场景 | 对照与验收条件 |
| --- | --- |
| 首帧、清空场景再恢复、窗口从偶数尺寸改为 1279×719 | 检查当帧原始计数。无历史时 `early = frustumVisible`，没有陈旧遮挡。最后一行或一列有背景时，覆盖它的块必须保留 0 |
| 横移经过门框，快速切换相机，移走遮挡物 | 跟踪同一帧同一偏移。早期为 0 的新露出物体应在 BasePass 前恢复为 1，颜色和深度当帧出现 |
| 相机进入包围盒、近裁面穿过盒子、负缩放 | 与只做视锥测试的结果对照。投影不可靠时保留，调试视图中包围盒应覆盖实际几何 |
| 树叶、栅栏、玻璃与混合材质 | 检查 `DepthPass` 孔洞以及 `BasePass` 的 Equal 状态。穿过孔洞可见的背景不应丢失，玻璃不应写入这张遮挡深度 |
| 视口边缘与 TAA | 先设 `GNX_TAA=0` 排除抖动，再以相同抖动序列逐帧比较。若只有关闭 `GNX_GPU_CULL` 才消除闪烁，优先查视锥平面和包围盒 |
| 模拟建塔、复测编码器创建失败 | 实施 8.1 后检查本帧仍能绘制所有必要对象，下一帧不采样失败的历史 |

画面对照应先检查 **BasePass 之后**的深度和 G-Buffer，避开 TAA 历史、曝光和界面文字的差异。预深度本来就可能因暂缓绘制而不同。若最终图像有差异，可按“命令偏移 → 两次实例数 → 实际读取的 mip 和矩形 → 深度附件与 PSO”逐项定位。

计时建议固定场景、相机轨迹、分辨率和后端，关闭调试日志，在预热后分别记录 CPU 提交时间以及 `SceneCull_Phase1`、`DepthPass`、`OcclusionHZBCull`、`BasePass` 和整帧 GPU 时间的中位数与 P95。若剔除数量高但 CPU 提交仍是瓶颈，下一步可按兼容的 PSO、顶点与索引缓冲、材质绑定分组，先让着色器能按实例索引获取对象数据，再评估间接命令压缩。若主要耗时在建塔，应先测减少建塔开销对室外这类低遮挡机位的收益。
