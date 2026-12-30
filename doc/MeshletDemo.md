# GNXEngine Meshlet Demo 的离线构建与 GPU 绘制

[`demo/meshlet`](../demo/meshlet/main.cpp) 用一份马雕像模型绘制 **20 列 × 10 行，共 200 个实例**。CPU 每帧提交一次 `DrawMeshTasks`。GPU 为每匹马选一个细节层级（LOD），逐块剔除视锥外的几何，每个通过测试的块交给一个 Mesh Shader 工作组展开。

**Meshlet 是一小组三角形，分区是一组 Meshlet，LOD 是整个模型的一种精细程度。** 分块让 GPU 可以只处理模型的一部分。例如画面边缘只露出马头时，GPU 仍会绘制马头，却可以跳过包围球完全落在视锥外的底座块，省去这些块的顶点变换。

![同一匹马的 LOD 0 从 22,388 个三角形划分为 241 个 Meshlet，两个 METIS 分区各有 120 和 121 块](figures/meshlet-surface.png)

*图 1　沿马颈看，中图的许多小块在右图中属于同一分区。线框、白色边线与明暗仅用于图解。*

> 本文对应提交 `74f16652`。图 1、图 5 和文中的马模型统计来自本地 `horse_statue_01_1k.meshlet`（427,412 字节）。[`data_asset/` 不随 Git 提交](../.gitignore#L117)。没有马模型时，可用第 6 节的圆环示例生成测试资源。

[画面解读](#1-怎样读懂画面) · [工具输入与输出](#2-两个工具分别生成什么) · [切块与减面](#3-离线工具怎样切块分组和减面) · [文件与缓冲区](#4-从二进制文件到-gpu-缓冲区) · [GPU 绘制](#5-gpu-如何筛选和展开-meshlet) · [构建与运行](#6-构建与运行) · [常见问题](#7-常见现象与排查)

## 1 怎样读懂画面

| 默认视角 | 将相机移近阵列 |
| --- | --- |
| ![Metal 渲染的 20 列 10 行马雕像全景](figures/meshlet-grid.png) | ![从阵列前方靠近后同一批马雕像的分区色块](figures/meshlet-closer.png) |
| 完整阵列中，相邻两列使用不同 LOD | 色块边界更清楚，完全位于视锥外的包围球会被剔除 |

*图 2　使用当前 Demo 的模型、实例和着色器，在 macOS Metal 上将颜色附件离屏读回为 1920 × 1080 的图像。右图只改变相机。*

- **看列判断 LOD。** [CPU 按行编号](../demo/meshlet/MeshletFrameWork.cpp#L59)，`instanceIndex = row × 20 + col`。从第 0 列开始，偶数列用 LOD 0，奇数列用 LOD 1。相机移近后，同一匹马仍然用原来的 LOD。
- **看同一匹马上的颜色判断分区。** [Mesh Shader](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader#L163) 用 `frac(instanceIndex × 0.333 + partitionId × 0.61803399)` 算色相。相邻实例的色相会偏移，同一实例里属于同一分区的块同色。没有分区数据时才改用 Meshlet 编号的低位着色。像素着色器（PS）直接输出颜色，未采样材质或计算光照。
- **移动相机观察剔除。** 默认[编辑器相机](../Engine/Runtime/RenderSystem/source/EditorCameraController.cpp#L132)支持左键或右键拖动旋转、中键拖动平移、滚轮缩放，`WASD` 水平移动，`Q` 下降、`E` 上升。框架将输入转交给场景管理器，Demo 没有单独的 LOD 切换键。

## 2 两个工具分别生成什么

![模型经 meshlet_gen 写成几何文件，HLSL 经 shader_compile 编译为平台包，运行时分别上传缓冲区和创建管线](figures/meshlet-pipeline.svg)

*图 3　换模型时重做几何文件，改着色器时更新对应平台的着色器包。两条路径在 [MeshletFrameWork::Initlize](../demo/meshlet/MeshletFrameWork.cpp#L50) 汇合。*

| 构建目标 | 输入与工作 | 结果 |
| --- | --- | --- |
| [`meshlet_gen`](../tool/meshlet_gen/main.cpp#L94) | 用 Assimp 导入 OBJ、FBX、glTF 或 GLB 静态网格，按位置去重，调用 meshoptimizer 切块和简化，用 METIS 分区 | 一个 `.meshlet` 文件，包含各级几何、索引、包围球和分区信息 |
| [`shader_compile`](../tool/shader_compile/main.cpp#L196) | 用 `-a` 检测 [MeshletDemo.shader](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader) 中的 Task（TS）、Mesh（MS）和像素（PS）阶段，按 `-f` 指定的格式编译 | 每个目标格式一个 `.gnxasset`，含三个阶段的代码、线程组尺寸和资源反射信息 |
| [`meshlet`](../demo/meshlet/MeshletFrameWork.cpp#L271) | 读取几何和着色器，上传共享数据与 200 个实例矩阵，逐帧更新相机并发起绘制 | 图 2 的分区着色画面 |

运行时请求的着色器名是 `MeshShader/MeshletDemo`。[桌面端加载器](../Engine/Runtime/RenderSystem/source/ShaderAssetLoader.cpp#L113)优先读匹配图形后端的包，缺包或格式不符时尝试从源码编译。[另一个示例 `meshshader`](../demo/meshshader/main.cpp) 有独立的入口和着色器。

## 3 离线工具怎样切块、分组和减面

### 3.1 从完整顶点中提取位置

[`MeshImporter`](../Engine/Runtime/RenderSystem/include/mesh/MeshAssimpImpoter.cpp#L398) 导入并三角化模型。一个空间位置可能因法线或 UV 接缝对应多个顶点。[`DeduplicatePositions`](../tool/meshlet_gen/main.cpp#L67) 只把连续的 `float x, y, z` 交给 `meshopt_generateVertexRemap`，按 [12 字节的内容](../ThirdParty/meshoptimizer/src/meshoptimizer.h#L54)匹配，再同时重排顶点和索引。由此得到一份各级共用的位置表。原模型的法线、UV、切线和材质没有写进这个文件。

例如，仓库中的 [`box.obj`](../ThirdParty/assimp/assimp-5.2.4/test/models/OBJ/box.obj) 经工具实测从 24 个导入顶点合并到 8 个位置。36 个索引仍组成 12 个三角形，最终只需要一个 Meshlet。这个文件适合测试导入，当前 Demo 还要求有第二级 LOD。

### 3.2 用共享边把小块分成组

[`BuildMeshlets`](../Engine/Runtime/RenderSystem/source/meshlet/MeshLetCommon.cpp#L21) 调用 `meshopt_buildMeshlets`，每块最多 [64 个顶点、124 个三角形](../Engine/Runtime/RenderSystem/include/meshlet/MeshLetCommon.h#L23)。它为每块计算包围球，建立局部顶点到全局位置的映射，再把每个三角形的三个局部编号打包成一个 `uint32_t`。

[`BuildConnectivityGraph`](../Engine/Runtime/RenderSystem/source/meshlet/MeshLetBuilder.cpp#L185) 把每个 Meshlet 视为图上的一个节点。它先将三角形还原为全局顶点编号，再用 `(min(a,b), max(a,b))` 标识无向边。两个块共享几条边，连接它们的权重就是几。只接触一个顶点不会产生连接。[METIS 的 K 路分区](../Engine/Runtime/RenderSystem/source/meshlet/MeshLetBuilder.cpp#L309)据此尽量减少跨组的共享边。

![四个小块先合为左右两组，组内顶点可折叠，两组交界的四个顶点保留](figures/meshlet-lock-border.svg)

*图 4　如果对 A、B 各自锁边，它们之间的边也会被保护。先合并 A、B，原来接缝上的内部顶点就可以参与简化。图中的蓝点可折叠，橙点保持对齐。*

### 3.3 从最后一级构造下一级

[`BuildNextLOD`](../Engine/Runtime/RenderSystem/source/meshlet/MeshLetBuilder.cpp#L416) 每次只处理最后一级，按下面的顺序生成更粗的网格。

1. [`MergeGroups`](../Engine/Runtime/RenderSystem/source/meshlet/MeshLetBuilder.cpp#L360) 按分区收集三角形，解包局部索引并还原为全局索引。
2. [`MergedGroup::Simplify`](../Engine/Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h#L47) 将组内顶点临时编号，调用 `meshopt_simplify` 并打开 `meshopt_SimplifyLockBorder`。目标保留约一半三角形，[相对误差上限](../ThirdParty/meshoptimizer/src/meshoptimizer.h#L371)为组内网格尺度的 1%（`0.01`）。拓扑、锁边和误差限制都可能让结果偏离目标。
3. 工具将简化后的索引映射回共享位置表，重新切块、计算包围球，修正顶点和三角形偏移，追加到三个平坦数组。随后对新一级重新分区，为下一轮做准备。

[工具显式设置了两个 120](../tool/meshlet_gen/main.cpp#L171)。`SetGroupTargetSize(120)` 控制分区大小，块数 `N > 1` 时按 `max(2, floor(N / 120))` 申请分区。`SetMinMeshletsForPartition(120)` 控制是否继续简化，末级少于 120 块时停止。马模型的 241 块经第一次简化后得到 120 块。**恰好 120 块还会再做一轮**，得到 60 块后停止。

![马头的三级线框同角度对比，眼周和鬃毛处的三角形逐级变疏](figures/meshlet-lods.png)

*图 5　从各级的真实索引重建相同视角。观察眼窝、鼻梁和鬃毛，轮廓相近，但内部三角形逐级变大。图下数字是整匹马的面数。*

| 层级 | 描述符范围（左闭右开） | Meshlet 数 | 顶点映射项 | 三角形数 | 当前画面 |
| --- | --- | ---: | ---: | ---: | --- |
| LOD 0 | `[0, 241)` | 241 | 15,397 | 22,388 | 100 个偶数列实例 |
| LOD 1 | `[241, 361)` | 120 | 7,622 | 11,194 | 100 个奇数列实例 |
| LOD 2 | `[361, 421)` | 60 | 3,770 | 5,596 | 已上传，未选用 |
| **合计** | `[0, 421)` | **421** | **26,789** | **39,178** | **200 个实例** |

各级可以重复引用同一个全局位置，相邻块也会分别记录边界顶点。因此 26,789 个映射项只指向 11,239 个唯一位置。

## 4 从二进制文件到 GPU 缓冲区

### 4.1 按写入顺序读文件

[`meshlet_gen` 的序列化代码](../tool/meshlet_gen/main.cpp#L224)与 [`LoadMeshletFile`](../Engine/Runtime/RenderSystem/include/meshlet/MeshLetFile.h#L81) 使用相同的字段顺序。以下偏移从文件头开始，以字节为单位，均指向该段的计数字段。表中的 `u32` 为小端 32 位无符号整数。

| 字节偏移 | 依次写入的内容 | 这份文件的值 | 着色器中的用途 |
| ---: | --- | --- | --- |
| 0 | `u32 V`，接 `V` 个紧排的 `float[3]` | 11,239 个位置 | MS 读 `Vertices` |
| 134,872 | `u32 L`，接 `L` 个起点，再接 `L` 个数量 | `L = 3`，起点 `[0,241,361]`，数量 `[241,120,60]` | TS 从常量缓冲区取前两级 |
| 134,900 | `u32 M`，接 `M` 个 `Meshlet` | 421 个描述符 | TS 读包围球，MS 读偏移和数量 |
| 161,848 | `u32 I`，接 `I` 个 `u32` | 26,789 个全局位置编号 | MS 读 `VertexIndices` |
| 269,008 | `u32 T`，接 `T` 个 `u32` | 39,178 个打包三角形 | MS 读 `TriangleIndices` |
| 425,724 | `u32 P`，仅当 `P > 0` 时接 `M` 个 `u32` | `P = 2`，421 个分区 ID | MS 读 `MeshletPartitions` |

**分区表的长度取决于总块数 `M`。** [每次重新分区](../Engine/Runtime/RenderSystem/source/meshlet/MeshLetBuilder.cpp#L604)都会更新 `numPartitions`，所以文件尾的 `P` 反映最后一次分区结果。不同层级的分区编号可以重复，不能用它跨层级追踪同一片区域。

### 4.2 一个描述符占 64 字节

[C++ 的 `Meshlet`](../Engine/Runtime/RenderSystem/include/meshlet/MeshLetCommon.h#L41) 与 [HLSL 布局](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader#L22)一一对应。文件直接写入结构体，没有独立的魔数或格式版本。改变布局后，应同步修改读写端和 Shader，并重新生成资源。

| 偏移 (B) | 字段 | 含义 |
| --- | --- | --- |
| 0、4 | `vertexOffset`、`triangleOffset` | 顶点映射表与三角形表的起点，均按 `uint32_t` 元素计 |
| 8、12 | `vertexCount`、`triangleCount` | 本块实际使用的顶点数和三角形数 |
| 16 | `boundingSphere` | 模型空间的球心 `xyz` 和半径 `w` |
| 32、36 | `lodError`、`parentLodError` | 本次简化的误差、合并时记录的最大误差 |
| 40 | `pad[2]` | 8 字节填充，使后面的球按 16 字节对齐 |
| 48 | `parentBoundingSphere` | 包围同一分区内所有子块的球 |

LOD 0 的误差初始为 0，父球初始为自身。构建更粗一级时，工具把组内子块的最大 `lodError` 与本轮简化误差取大，写入[新块的 `parentLodError`](../Engine/Runtime/RenderSystem/source/meshlet/MeshLetBuilder.cpp#L525)。有多级时，生成器还会把[最粗一级的 `lodError` 改成正无穷](../tool/meshlet_gen/main.cpp#L204)。这些字段随描述符上传，当前 TS 只用本块包围球做剔除，选层由实例编号决定。

### 4.3 CPU 还要补哪些数据

[`InitCullingData`](../demo/meshlet/MeshletFrameWork.cpp#L134) 把文件中的几何数组上传到存储缓冲区（SSBO），有分区表时再上传分区 ID。CPU 从所有位置计算模型的轴对齐包围盒（AABB），取 `1.6 × max(宽度, 深度)` 作为间距，在 XZ 平面居中排布 200 个平移矩阵，单独存入 `Instances`。

[`cbMeshletParams`](../demo/meshlet/MeshletFrameWork.cpp#L33) 是 176 字节的常量缓冲区（UBO）。偏移和数量各用 5 个 `uint4`，每项只读 `.x`，最后 16 字节放实例数、总块数、分区数和填充。CPU 只填第 0、1 级，`gMeshletCount` 仍取全部 421 块。

在 Metal 上，Task 和 Mesh 阶段各有一张缓冲区绑定表。CPU [每帧都要在两个阶段分别绑定](../demo/meshlet/MeshletFrameWork.cpp#L298) `cbPerCamera`、`cbMeshletParams`、`Meshlets` 和 `Instances`。其余几何表只在 Mesh 阶段使用。`cbPerObject` 中的矩阵为单位矩阵，实际位置来自各自的实例矩阵。

## 5 GPU 如何筛选和展开 Meshlet

### 5.1 先按实例选层，再确定块号

[`RenderFrame`](../demo/meshlet/MeshletFrameWork.cpp#L271) 更新场景和相机，创建默认渲染编码器，绑定管线与资源后调用一次 [`DrawMeshTasks`](../demo/meshlet/MeshletFrameWork.cpp#L359)。每个 Task Shader 工作组有 32 个线程。

```text
每个实例分到的候选槽 = 全部 LOD 的块数 = 421
总候选槽             = 200 × 421 = 84,200
Task 工作组数        = ceil(84,200 / 32) = 2,632
实际线程数           = 2,632 × 32 = 84,224
```

[TS](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader#L66) 将全局线程号 `dtid` 除以 421，商是实例编号，余数是实例内的候选槽。先排除尾部越界的 24 个线程，再用 [`instanceIndex % 2`](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader#L85) 选层。仅当槽号小于该层的块数时，才加上该层起点，得到全局描述符编号。

![文件中的三级连续存放，每个实例从槽零开始取所选层的块，Task 组 13 跨越两个实例](figures/meshlet-dispatch.svg)

*图 6　Task 组 13 覆盖全局线程 416–447。前 5 个线程仍属于实例 0，已经超出它的 241 个有效槽。线程 421 是实例 1 的槽 0，它加上 LOD 1 的起点 241，得到 `Meshlets[241]`。*

因此，真正进入包围球测试的只有 **`100 × 241 + 100 × 120 = 36,100`** 个候选。其余 48,100 个槽在选层时跳过。如果所有候选都通过测试，MS 共输出 `100 × (22,388 + 11,194) = 3,358,200` 个三角形。与 200 匹马全部使用 LOD 0 的 4,477,600 个三角形相比，交替选层减少了 25% 的三角形。

### 5.2 包围球通过测试后才派发 Mesh 组

[`SceneManager`](../Engine/Runtime/RenderSystem/source/SceneManager.cpp#L525) 从未抖动的视图投影矩阵提取视锥平面，写入 `cbPerCamera`。TS 用实例矩阵将球心变换到世界空间。实例只有平移，因此半径保持不变。

[`SphereInFrustum`](../Engine/Shader/built-in/Culling.hlsl#L50) 遍历六组平面系数。对法线已归一化的平面 `(n, w)`，球心 `C` 到平面的有符号距离为 `d = dot(n, C) + w`。**只要有一个平面满足 `d + r < 0`，半径为 `r` 的球就完全在外侧，整块可以剔除。** 仅凭球心在外侧就剔除，会误删穿过画面边缘的几何。

![近景中线程 421、444、446 的包围球相对视锥上平面的位置，以及整个 Task 组的 25 个保留项](figures/meshlet-culling.svg)

*图 7　取图 2 近景中的 Task 组 13。为便于比较，三个球横向排开，半径和到上平面的距离按相同比例绘制。线程 444 的球心在外侧约 0.01538，半径约 0.02470，所以仍有一部分球伸入视锥。*

通过测试的线程用 [`InterlockedAdd`](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader#L104) 在组内取得连续槽位，把实例号、全局块号和 LOD 写入共享的 `Payload`。组内同步后，[`DispatchMesh(sVisibleCount, 1, 1, sPayload)`](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader#L111) 只为保留的块派发 Mesh 组。图 7 的 32 个线程有 5 个在选层时跳过，线程 446、447 在包围球测试时被剔除，最终派发 **25 个 Mesh 组**。

默认相机使用[无限远 Reverse-Z 投影](../Engine/Runtime/RenderSystem/source/Camera.cpp#L72)。[远平面法线为零时](../Engine/Runtime/MathUtil/source/Frustum.cpp#L255)，对应项在本例中为 `(0, 0, 0, 0.1)`，不会剔除任何块。通过视锥测试的块仍可能被前方的马遮住，这里没有 Hi-Z 遮挡测试或法线锥剔除。

| 图 2 的视角 | 通过的 LOD 0 块 | 通过的 LOD 1 块 | 合计 Mesh 组 | 对应三角形数 |
| --- | ---: | ---: | ---: | ---: |
| 默认 | 24,100 | 12,000 | 36,100 | 3,358,200 |
| 移近后 | 12,630 | 6,481 | 19,111 | 1,777,469 |

*表中用 CPU 复算图 2 的实例矩阵和六平面测试，统计发生在背面剔除和深度测试之前。两帧的 CPU 派发量均为 2,632 个 Task 组。相机位置与目标分别为默认的 `(0.8, 2.9, 3.8) → (0, 0.1, 0)` 和近景的 `(0.16, 1.12, 1.78) → (0.05, 0.1, 0.6)`，视场角均为 45°。*

### 5.3 跟着线程 421 找到一个三角形

线程 421 在两个视角下都保留了块 241。[Mesh Shader（MS）](../Engine/Shader/built-in/MeshShader/MeshletDemo.shader#L116) 用 `SV_GroupID` 查当前 Payload 中的条目，取回实例 1 和全局块 241。每组有 128 个线程，`SetMeshOutputCounts` 指定本块实际输出 **64 个顶点、109 个三角形**。

![块 241 的三角形 1 解包为局部编号 3、0、2，经顶点映射表查得全局位置 10899、10897、10900](figures/meshlet-indices.svg)

*图 8　左侧用文件里的实际值，按低字节到高字节排列。右侧只示意三角形连接关系，圆内是局部编号，圆外是全局位置编号。*

- **输出三角形。** `triangleOffset = 22388`。组内线程 1 读 `TriangleIndices[22389] = 0x00020003`，分别右移 0、8、16 位并与 `0xff` 相与，得到 `(3, 0, 2)`。它直接写出这三个局部编号。
- **输出顶点。** `vertexOffset = 15397`。组内线程 3、0、2 分别读 `VertexIndices[15400]`、`[15397]`、`[15399]`，查到全局位置 10899、10897、10900。它们各自将位置依次乘以实例、视图和投影矩阵，写回本组的顶点数组。

两个分支在同一组中执行。理论输出容量为 64 个顶点、128 个三角形，离线构建的三角形上限为 124。之后[图形管线](../demo/meshlet/MeshletFrameWork.cpp#L217)执行背面剔除，使用 `GreaterThanOrEqual` 深度比较并写深度，PS 输出图 2 的分区色。

## 6 构建与运行

以下命令从仓库根目录执行，使用 macOS、Xcode 和 Debug 配置。依赖准备见 [README 的编译说明](../README.md#编译)。设备和后端需要支持 Task 与 Mesh Shader，这个示例没有传统顶点管线回退。

### 6.1 编译三个目标和当前着色器

```bash
# 首次使用 Xcode 生成构建目录时执行
cmake -S . -B build -G Xcode
cmake --build build --config Debug \
    --target meshlet_gen shader_compile meshlet

bin="$PWD/build/Debug"
assets="$(mktemp -d "$PWD/build/meshlet-assets.XXXXXX")"
shaders="$assets/Shader/MeshShader"
mkdir -p "$assets/meshlet" "$shaders"
model="$assets/meshlet/horse_statue_01_1k.meshlet"

src="Engine/Shader/built-in/MeshShader"
"$bin/shader_compile" "$src/MeshletDemo.shader" \
    -a -f msl_macos \
    -o "$shaders/MeshletDemo.msl_macos.gnxasset"
```

看到 `Stages: 3` 和 `Compilation succeeded` 即表示三个阶段已打入同一个包。`-o` 指定的路径要与运行时匹配。Vulkan 使用 `spirv`，Windows D3D12 使用 `dxil`，需要一起改变 `-f` 和输出文件名中的格式。[DXIL 编译仅在 Windows 启用](../Engine/Runtime/ShaderCompiler/source/ShaderCompiler.cpp#L1107)。批量处理内置 Shader 可用 [`compile_shaders.sh`](../tools/compile_shaders.sh) 或 [`compile_shaders.ps1`](../tools/compile_shaders.ps1)，它们默认写入仓库的 `data_asset/Shader/`。

### 6.2 准备一份至少含两级 LOD 的几何文件

在同一终端选择以下一种方式。Demo [固定读取](../demo/meshlet/MeshletFrameWork.cpp#L104)资源根目录下的 `meshlet/horse_statue_01_1k.meshlet`。即使测试别的模型，输出也沿用这个文件名。上一步创建的独立目录可以避免覆盖现有资源。

**已有马雕像文件**时，将它复制到测试目录。

```bash
cp data_asset/meshlet/horse_statue_01_1k.meshlet \
   "$model"
```

**有自己的静态模型**时，使用 `meshlet_gen <输入模型> <输出文件>`。把下面的输入换成实际路径，优先使用不带动画或嵌入贴图的静态三角网格。

```bash
"$bin/meshlet_gen" /path/to/model.obj "$model"
```

<details>
<summary><strong>没有模型资源时，展开生成一个可直接运行的圆环</strong></summary>

只需要 Python 3 标准库。圆环有 96 × 64 个位置，两个方向都按模运算闭合。用本次构建的工具实测，LOD 0 有 131 块，LOD 1 有 75 块，Demo 加载日志显示 `6144 vertices, 206 meshlets`。

```bash
python3 - > "$assets/torus.obj" <<'PY'
from math import cos, sin, tau

n, m = 96, 64
def idx(i, j):
    return 1 + (i % n) * m + j % m

for i in range(n):
    for j in range(m):
        u, v = tau*i/n, tau*j/m
        r = 0.070 + 0.026*cos(v)
        y = 0.10 + r*sin(u)
        print("v", r*cos(u), y, 0.026*sin(v))
for i in range(n):
    for j in range(m):
        a, b = idx(i, j), idx(i+1, j)
        c, d = idx(i+1, j+1), idx(i, j+1)
        print("f", a, b, c)
        print("f", a, c, d)
PY
"$bin/meshlet_gen" "$assets/torus.obj" "$model"
```

</details>

> **启动前确认 `lodCount ≥ 2`。** 新生成的文件应在日志中同时看到 `LOD 1:` 和 `Successfully wrote`。只生成 LOD 0 的文件也能写入成功，但 [Demo 初始化](../demo/meshlet/MeshletFrameWork.cpp#L82)会直接读取第 1 级的起点和数量。文件缺失或只有一级都可能导致越界。

<details>
<summary>展开检查已有文件的各级块数、面数和文件长度</summary>

下面按第 4 节的布局读取计数，适合核对当前版本生成的文件。`model` 沿用上面的变量，也可替换成任意待检查文件路径。

```bash
python3 - "$model" <<'PY'
import struct, sys
from pathlib import Path

data = Path(sys.argv[1]).read_bytes()
def u32(offset):
    return struct.unpack_from("<I", data, offset)[0]

v = u32(0)
p = 4 + 12*v
levels = u32(p)
p += 4
starts = struct.unpack_from(f"<{levels}I", data, p)
p += 4*levels
counts = struct.unpack_from(f"<{levels}I", data, p)
p += 4*levels
blocks = u32(p)
p += 4
print("vertices", v, "meshlets", blocks, "LODs", levels)
end = total = 0
for level in range(levels):
    start, count = starts[level], counts[level]
    assert start == end and count > 0
    assert start + count <= blocks
    end = start + count
    faces = sum(u32(p + 64*i + 12)
                for i in range(start, end))
    total += faces
    print(f"LOD {level}: offset={start},",
          f"meshlets={count}, triangles={faces}")
assert end == blocks
p += 64*blocks
refs = u32(p)
p += 4 + 4*refs
triangles = u32(p)
assert total == triangles
p += 4 + 4*triangles
parts = u32(p)
p += 4 + (4*blocks if parts else 0)
assert p == len(data), "unexpected file length"
print("vertex indices", refs,
      "packed triangles", triangles, "bytes", p)
if levels < 2:
    sys.exit("当前 Demo 至少需要两级 LOD。")
PY
```

</details>

### 6.3 指定资源根目录并启动

```bash
GNX_ENGINE_CONTENT_ROOT="$assets" "$bin/meshlet"
```

[`GetProjectAssetDir`](../Engine/Runtime/RenderSystem/source/RenderEngine.cpp#L94) 优先使用环境变量指定的有效目录，其次查找可执行文件旁的 `data_asset/`，最后回到源码树的 `data_asset/`。指定的是同时包含 `meshlet/` 和 `Shader/` 的目录。已有完整默认资源时也可直接运行 `build/Debug/meshlet`。

使用图 1 的文件时，可在日志中核对以下三行。独立目录中只预编译了本示例的 Shader，框架初始化其他内置 Shader 时可能打印回退到源码编译的提示。

```text
Loaded meshlet: 11239 vertices, 421 meshlets
Uploaded 421 meshlet partitions (2 groups)
Meshlet mesh shader pipeline created successfully
```

## 7 常见现象与排查

| 现象 | 原因与处理 |
| --- | --- |
| 新生成的 LOD 一直增加，面数却几乎不变 | 锁边或误差限制可能让简化停滞。[当前循环](../tool/meshlet_gen/main.cpp#L196)没有检查最大级数或面数是否下降。若末级持续有至少 120 块，停止本次转换，换用边界更少的静态网格验证。 |
| 带贴图的 GLB 在导入时退出 | 工具复用了引擎的导入器。[嵌入纹理路径](../Engine/Runtime/RenderSystem/include/mesh/MeshAssimpImpoter.cpp#L795)可能在离线环境中[尝试创建设备纹理](../Engine/Runtime/RenderSystem/include/mesh/MeshAssimpImpoter.cpp#L232)。可先导出只含几何的 OBJ。 |
| 改了 `MeshletDemo.shader`，画面仍和原来一样 | 检查日志中实际加载的 `.gnxasset` 路径与后端格式，在同一资源根目录重新编译。 |
| 日志显示 26,752 个顶点索引，文件却有 26,789 个 | [上传日志](../demo/meshlet/MeshletFrameWork.cpp#L211)对长度做了整数运算 `size / 64 * 64`。[创建缓冲区和拷贝](../demo/meshlet/MeshletFrameWork.cpp#L166)使用完整长度，末尾 37 项仍在。 |
| 文件有三级，拉远也看不到 LOD 2 | 当前 CPU 仅填写两级参数，TS 按实例奇偶选层。要接入更多级别，需要一起调整常量缓冲区的填充和 TS 选层逻辑。 |
