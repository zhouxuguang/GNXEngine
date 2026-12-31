# GNXEngine Nanite Demo 从 BVH 遍历到屏幕像素

> 入口在 [main.cpp](../demo/nanite/main.cpp#L10)，一帧的调度在 [NaniteFrameWork::RenderFrame](../demo/nanite/NaniteFrameWork.cpp#L101)，六份着色器在 [Nanite/](../Engine/Shader/built-in/Nanite/)。文中页号、簇号、槽号、实例号和像素坐标均从 0 开始，缓冲偏移以字节为单位。

这个 Demo 把同一件模型的多种精度预先放在 GPU 上。每帧先问**哪些分支值得继续细分**，再问**哪些簇的误差已经足够小**。筛选结果直接决定一次间接绘制的实例数。最后用颜色显示各个簇覆盖的像素。相机移动时，簇的组合可以在模型的不同区域分别变化。

![仓库中的 Nanite 示例效果，Mitsuba 模型表面按簇分色](demo/nanite.jpg)

*仓库原有效果图。颜色来自页内簇号的哈希，读图时不能据此判断 LOD 大小。下文的数值来自另行解析和回读的样本。*

| 从哪个问题开始 | 对应章节 |
| --- | --- |
| 一帧有哪些命令，CPU 和 GPU 各做什么 | [1. 全流程](#frame) · [2. 启动与输入](#lifecycle) · [3. 帧图与资源](#graph) |
| 两个文件如何对应，哪些数据在显存里传递 | [4. 静态文件](#files) · [5. 帧内队列](#buffers) |
| 如何选择 LOD，为什么要筛两次 | [6. 投影误差与遍历](#selection) · [交互查看 28 组机位与尺寸](figures/nanite-lod.html) |
| 顶点和像素从哪来，怎样验证一个具体结果 | [7. 绘制与着色](#raster) · [8. 追踪中心像素](#example) · [点选像素反查簇](figures/nanite-visibility.html) |
| 怎样运行、复算、排查黑屏和扩展限制 | [9. 复现和 GPU 对照](#verify) · [Metal 黑帧与 macOS 双驱动验证](#metal) · [10. 边界与排查](#limits) |

<a id="frame"></a>
## 1. 一帧的全流程

**先认识三个单位。** 簇（Cluster）是一小组共用局部顶点表的三角形，是这里选择细节层级（LOD）和提交绘制的基本单位。页（Page）把多个簇存放在一起，定位一个簇需要页号和页内簇号。包围体层次结构（BVH）把空间范围和误差组织成树。遍历树时可以一次跳过整条分支，也可以把某个叶槽引用的一段簇交给下一关。

**先区分六个数量。** 基准样本用相机 `(330, 330, -330)` 看原点，垂直视场角 60°，传给 `SetLens` 和 LOD 计算的尺寸为 `1280 × 720`。第 0 轮遍历把根节点编号 0 写入队列首项。涉及像素的基准数值取 Windows DX12、`GNX_TAA=0` 的回读。修复同步后，Vulkan 的簇 ID 和可视化颜色与这份基准逐像素一致，见[实测对照](#verify)。

| 阶段 | 数量 | 统计对象 |
| --- | ---: | --- |
| 资产全集 | 932 | 10 页内跨所有精度的簇，共 117,358 个三角形 |
| 四轮遍历 | 10 / 21 | 读过的 BVH 节点数 / 文件中的节点总数 |
| 叶槽展开 | 289 | 进入候选列表的 `(pageIndex, clusterIndex)` |
| 簇级筛选 | 142 | 提交的实例数，含 17,884 个有效三角形 |
| 光栅化和深度测试后 | 64 | 在 `VisBuffer64.x` 中至少留下一个像素的非零 ID，共覆盖 69,446 个像素 |
| 可视化 | 53 | `VisBuffer` 里不同的前景 RGB。跨页的相同局部编号共用颜色 |

![九个 Pass 的先后次序，四轮遍历累计写出 0、63、167、289 个候选，再压紧为 142 个实例](figures/nanite-frame.svg)

一帧共 **9 个 FrameGraph Pass，7 次直接 Dispatch，1 次非索引间接绘制，1 次直接绘制**。六种管线在初始化时建立，节点遍历管线重复使用四次。全部命令由同一个 Graphics 命令缓冲承载。CPU 没有读取筛选结果来决定下一条命令的数量。

| 顺序与调试标记 | CPU 录制位置 | 着色器入口 | 工作量及结果 |
| --- | --- | --- | --- |
| 01 `RasterClear` | [RasterClear.cpp](../demo/nanite/RasterClear.cpp#L15) | [CS](../Engine/Shader/built-in/Nanite/RasterClear.shader#L12) | `160 × 90 × 1` 组，初始化像素、计数和两套参数 |
| 02–05 `NodeAndClusterCull_0…3` | [NodeAndClusterCull.cpp](../demo/nanite/NodeAndClusterCull.cpp#L35) | [CS](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L227) | 每次 1 组 1 线程，顺序遍历一层，追加候选及下一层节点 |
| 06 `ClusterCull` | [ClusterCull.cpp](../demo/nanite/ClusterCull.cpp#L23) | [CS](../Engine/Shader/built-in/Nanite/ClusterCull.shader#L85) | 1 组 1 线程，顺序压紧候选并改写实例数 |
| 07 `HWRasterize` | [HardwareRasterization.cpp](../demo/nanite/HardwareRasterization.cpp#L30) | [VS 与 PS](../Engine/Shader/built-in/Nanite/HWRasterize.shader#L55) | 从偏移 0 读一条绘制命令，每簇一个实例，输出簇 ID 和深度 |
| 08 `Visualization` | [Visualization.cpp](../demo/nanite/Visualization.cpp#L14) | [CS](../Engine/Shader/built-in/Nanite/Visualization.shader#L26) | `160 × 90 × 1` 组，把 ID 转为颜色 |
| 09 `SwapChain` | [SwapChain.cpp](../demo/nanite/SwapChain.cpp#L26) | [VS 与 PS](../Engine/Shader/built-in/Nanite/SwapChainPresent.shader#L9) | 3 个顶点组成全屏三角形，采样颜色，写默认渲染目标 |

这里的“可见簇”沿用 `VisibleClustersSWHW` 的命名，表示**通过 LOD 条件的待绘制簇**。这条路径没有逐簇六平面视锥测试、Hi-Z 遮挡测试、软件光栅化、缺页请求、材质重建或光照。几何页一次性装入内存。CPU 也没有在运行时生成 BVH、执行网格简化或估计误差。仓库中可以追到读取端，不能从这些文件确定离线简化器的算法和参数。

<a id="lifecycle"></a>
## 2. 启动、相机和事件

### 2.1 从入口到第一帧

1. [CMake](../demo/nanite/CMakeLists.txt#L1) 构建 `nanite` 并链接 `GNXEngine`。`main` 只创建标题为 `GNXEngine_Nanite`、请求尺寸为 `1280 × 720` 的窗口参数，构造 `NaniteFrameWork`，调用 `RunLoop()`。命令行参数没有参与加载模型或设置视角。
2. [基类构造函数](../Engine/Runtime/GNXEngine/source/AppFrameWork.cpp#L28) 先初始化 `AssetManager`，再创建窗口并注册事件回调。[GLFW 路径](../Engine/Runtime/GNXEngine/source/GLFWRenderWindow.cpp#L42) 创建渲染设备并读取实际帧缓冲尺寸。Windows 和 Linux 默认 Vulkan，Windows 可选 DX12。[macOS 默认 Metal](../Engine/Runtime/GNXEngine/source/GLFWRenderWindow.cpp#L74)，设置 `GNX_RENDER_BACKEND=vulkan` 可切换到 Vulkan。子类构造函数把请求尺寸保存至 `mWidth/mHeight`。
3. [RunLoop](../Engine/Runtime/GNXEngine/source/AppFrameWork.cpp#L43) 先调用虚函数 `Initlize()`（源码拼写），再用窗口返回的尺寸调用 `Resize()`。之后每轮 `OnUpdate()` 处理事件，应用处于活动状态时更新可选的 ImGui 帧并调用子类 `RenderFrame()`。
4. [Initlize](../demo/nanite/NaniteFrameWork.cpp#L38) 取得设备，读入层次缓冲，创建 `GlobaleData` 常量缓冲，建立清零和两种筛选管线。随后加载几何页，建立硬件光栅化管线和独立深度纹理、可视化管线、上屏管线与采样器，最后创建 `TransientResources`。每个 Pass 的 `sPSO` 是各自翻译单元内的静态对象。
5. [Resize](../demo/nanite/NaniteFrameWork.cpp#L60) 调用基类调整窗口。若不存在 `MainCamera`，创建它并执行 `LookAt((330,330,-330), (0,0,0), (0,1,0))`。后续调整窗口只更新镜头和全局数据，保留已有视角。
6. 退出循环后基类调用 `Shutdown()`、`DestroyRenderDevice()`，再释放窗口引用。子类没有覆盖 [默认空的 Shutdown](../Engine/Runtime/GNXEngine/include/AppFrameWork.h#L46)。[成员](../demo/nanite/NaniteFrameWork.h#L46)中的 `mTransientResources` 由 `new` 创建，未见配对释放。静态 PSO、采样器和深度纹理的生命周期也长于单帧。

### 2.2 每帧更新的两个常量缓冲

[RenderFrame 前半段](../demo/nanite/NaniteFrameWork.cpp#L101) 用两次纳秒时钟值之差乘 `1e-9` 得到秒数，每帧打印 `deltaTime`。随后按下列顺序更新数据。

- [SceneManager::Update](../Engine/Runtime/RenderSystem/source/SceneManager.cpp#L437) 先同步并更新相机控制器，再从 `MainCamera` 写入相机 UBO，更新灯光、场景节点及已有的虚拟纹理管理器。Demo 自己录制帧图，未调用 `SceneManager::Render` 的延迟渲染流程。
- Demo 再轮询 `W/S`，如有按键则调用 `SetPosition`，重新读取位置与方向，整块上传 `mGlobalData`。最后从 `Graphics, 0` 创建命令缓冲。创建失败时跳过本帧的帧图、池更新和呈现。
- [cbPerCamera](../Engine/Shader/built-in/GNXEngineVariables.hlsl#L18) 由 [UpdateCameraInfo](../Engine/Runtime/RenderSystem/source/SceneManager.cpp#L499) 填充。两个筛选 CS 读取 `MATRIX_P[3][3]`，光栅化 VS 使用 `MATRIX_V` 与 `MATRIX_P`。相机 UBO 虽含视锥平面，Nanite 的筛选着色器没有用它们。
- 下表对应 [C++ 的 GlobaleData](../demo/nanite/NaniteFrameWork.h#L16) 与 [HLSL 的 GlobalData](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L15)。有效数据 112 B，后端实际分配可能有额外对齐。

| 偏移 | C++ → HLSL | 更新时机与含义 |
| ---: | --- | --- |
| 0–63 | `modelMatrix → MATRIX_Model` | Resize 时写 `Ry(-90°) × Rx(180°)`，对样本位置近似得到 `(z,-y,x)`，只有旋转，球半径不变 |
| 64–79 | `misc0[4] → Misc0` | 仅 `x` 由 Resize 和按键释放赋值，保存手动层级。其余三个分量未显式初始化，着色器不使用 |
| 80–95 | `Nanite_ViewOrigin` | `xyz` 为相机世界坐标，每帧刷新。`w` 为 `lodScale`，在 Resize 计算 |
| 96–111 | `Nanite_ViewForward` | `xyz` 为归一化的目标减眼点，初始为 `(-1,-1,1)/√3`。`w` 为 `lodScaleHW`，在 Resize 计算 |

[镜头调用](../demo/nanite/NaniteFrameWork.cpp#L75) 传入 `SetLens(60, width, height, 0.1, 1000)`。[BuildSetting](../Engine/Runtime/RenderSystem/include/BuildSetting.h#L19) 开启 Reverse-Z，因此 [Camera::SetLens](../Engine/Runtime/RenderSystem/source/Camera.cpp#L66) 走[无限远投影](../Engine/Runtime/MathUtil/source/Matrix4x4.cpp#L384)，近面 0.1，`mFarZ = FLT_MAX`。调用中的 1000 在这条分支不作为有限远裁剪面。

```text
P[1][1]    = 1 / tan(60° / 2) ≈ 1.732051
lodScale   = 0.5 × P[1][1] × width  / 1     ≈ 1108.5125  （1280 × 720）
lodScaleHW = 0.5 × P[1][1] × height / 32    ≈   19.4856
```

第一个比例使用**宽度**，第二个使用**高度**。传入的宽高翻倍时两者也翻倍。`SceneManager` [默认打开 TAA 抖动](../Engine/Runtime/RenderSystem/source/SceneManager.cpp#L92)，会令投影的屏幕位置有亚像素偏移。Demo 没有对应的 TAA 历史累积 Pass。复查像素时可设置 `GNX_TAA=0`。

### 2.3 输入有两条路径

[OnEvent](../demo/nanite/NaniteFrameWork.cpp#L483) 先调用[基类事件处理](../Engine/Runtime/GNXEngine/source/AppFrameWork.cpp#L159)，基类转给 `SceneManager`，子类再分派 `KeyReleasedEvent`。窗口大小为零时基类跳过 Resize。相机控制器[默认为 Editor](../Engine/Runtime/RenderSystem/include/SceneManager.h#L241)。

| 操作 | 实际效果 |
| --- | --- |
| 左键或右键拖动、中键拖动、滚轮 | [EditorCameraController](../Engine/Runtime/RenderSystem/source/EditorCameraController.cpp#L132) 分别绕焦点旋转、平移焦点、改变轨道距离 |
| `W/S`、`A/D`、`Q/E`、Shift | [控制器](../Engine/Runtime/RenderSystem/source/EditorCameraController.cpp#L51) 沿水平前后、水平左右、世界上下移动焦点，基础速度 10，Shift 倍率 3 |
| `W/S` 的额外处理 | Demo 自己再沿完整视线方向移动眼点 `±100 × deltaTime`，同时按下时此处分支优先 W。控制器的焦点和轨道距离没有随这次 `SetPosition` 重算 |
| 松开 ↑ / ↓ | [OnKeyUp](../demo/nanite/NaniteFrameWork.cpp#L505) 把索引在 0…9 循环，对应 `{0,1,2,3,4,5,6,7,8,10}`，跳过 9。其他键释放也会重新上传当前值并返回 true |

注意两处时序。第一，`W/S` 额外移动发生在相机 UBO 上传之后，当帧筛选用的眼点可能与绘制用的视图矩阵不一致。第二，着色器的 [USE_MANUAL_LOD_LEVEL](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L33) 为 0，默认按方向键不会锁定画面层级。即使编译为 1，后续 `ClusterCull` 仍执行簇级误差比较。

<a id="graph"></a>
## 3. FrameGraph 怎么接起这些资源

### 3.1 建图、执行与回收

[RenderFrame 第 160 行起](../demo/nanite/NaniteFrameWork.cpp#L160) 每帧构造局部 `FrameGraph`。只有两个只读几何缓冲通过 `ImportBuffer` 导入。`GlobalData`、`cbPerCamera`、静态深度纹理和默认交换链附件由各 Pass 直接绑定，没有在这张图中建资源节点。

| 步骤 | 关键行为 |
| --- | --- |
| [AddPass](../Engine/Runtime/RenderSystem/include/FrameGraph/FrameGraph.h#L86) | 立即调用 setup 填充 PassData，保存 execute 供稍后调用。因此循环的 `i` 在建图时复制到 `data.level`，执行回调按保存值生成标记 |
| [Builder::Write](../Engine/Runtime/RenderSystem/source/FrameGraph/FrameGraph.cpp#L185) | 当场创建的资源直接记写。后续写已有资源时隐式记录对旧版本的读取，再克隆新句柄。句柄版本递增，仍对应同一资源条目 |
| [Compile](../Engine/Runtime/RenderSystem/source/FrameGraph/FrameGraph.cpp#L26) | 统计引用，剔除没有消费者且没有副作用的生产者，计算存活资源的首末 Pass。[SwapChain](../demo/nanite/NaniteFrameWork.cpp#L446) 只有图内读取，通过 `SetSideEffect()` 保证写屏幕这一步保留 |
| [Execute](../Engine/Runtime/RenderSystem/source/FrameGraph/FrameGraph.cpp#L83) | 按加入顺序执行存活 Pass。需要时从池中取资源，根据声明走 `preRead/preWrite → ResourceBarrier`，调用录制回调，最后一次使用后归还瞬态资源 |
| [帧尾](../demo/nanite/NaniteFrameWork.cpp#L467) | `mTransientResources->Update(deltaTime)` 处理闲置对象，`commandBuffer->PresentFrameBuffer()` 提交并呈现。普通路径无 CPU 回读或等待每一轮的逻辑 |

[资源池](../Engine/Runtime/RenderSystem/source/FrameGraph/TransientResources.cpp#L20)按物理字段分组。纹理键含格式、宽高、深度、mip 数、层数和 memoryless，缓冲键只看字节数。[取缓冲](../Engine/Runtime/RenderSystem/source/FrameGraph/TransientResources.cpp#L179)时从池尾取，归还时压回池尾，闲置累计至少 1 秒的条目会被 `HeartBeat` 清理。**同大小、不同用途的逻辑缓冲可在不同时间复用一份物理内存**，复用时没有清零保证。

### 3.2 生命周期与容量

文中简写 `A = WorkArgs0`，`B = WorkArgs1`，`Batches = MainAndPostNodeAndClusterBatches`，`Visible = VisibleClustersSWHW`。以下字节数取框架构造时的 `1280 × 720`，不含驱动对齐、对象、后台缓存和交换链。

| 资源 | 大小或格式 | 写入者 → 使用者 |
| --- | --- | --- |
| `Nanite.HierarchyBuffer` | 4,368 B，外部只读 | `mitsuba.bvh` → 四轮节点遍历 |
| `Nanite.ClusterPageData` | 2,452,672 B，外部只读 | `mitsuba.nanitemesh` → `ClusterCull` 和光栅化 VS |
| `QueueState` | 8 B，两个 `uint` | 清零 → 四轮遍历读改写 |
| A、B | 各 4 MiB | 清零 → 四轮交替读写。第四轮后 A 供 `ClusterCull` 改写和 `HWRasterize` 读命令，B 不再使用 |
| Batches | 4 MiB | 第 0 轮创建，四轮共用 → `ClusterCull`，压紧完成后即可归还 |
| Visible | 4 MiB | `ClusterCull` → 光栅化 VS |
| `VisBuffer64` | `RG32Uint`，7,372,800 B | 清零 CS → 光栅化颜色附件 → 可视化 CS |
| `VisBuffer` | `RGBA32Float`，14,745,600 B | 可视化 CS → 上屏 PS |
| `depthTexture` | `Depth32FloatStencil8`，独立于帧图 | `InitHWRasterizePass` 创建，硬件深度测试和写入，未给后续 CS 采样 |

图内 4 个大缓冲和计数器合计 `16 MiB + 8 B`，两张颜色纹理合计 `21.09375 MiB`。把这些逻辑容量相加约为 `37.09 MiB`。各自的存活期不同，这是容量总和，不能据此推算实际峰值显存。

例如，B 在第 05 个 Pass 最后一次被读取，回调结束后就会[归还缓冲](../Engine/Runtime/RenderSystem/source/FrameGraph/FrameGraphBuffer.cpp#L14)。第 06 个 Pass 随即为 Visible 申请同样大小的缓冲，按当前池的后进先出顺序，正好取回刚归还的 B。于是四个 4 MiB 逻辑缓冲同时存活的最多只有三个。抓帧时如果在 `ClusterCull` 之后再查看 B 的物理内容，开头的字可能已经变成页号和簇号。

### 3.3 对照绑定，区分句柄、访问标志和参数名

| Pass | 实际读取 | 实际写入 |
| --- | --- | --- |
| [RasterClear](../demo/nanite/NaniteFrameWork.cpp#L178) | 无 | `u0 VisBuffer64`、`u1 QueueState`、`u2 WorkArg0=A`、`u3 WorkArg1=B` |
| [NodeAndClusterCull](../demo/nanite/NaniteFrameWork.cpp#L252) | `t0 HierarchyBuffer`、`t1 CurrentIndirectArgs`、`u3 QueueState`、`u4 Batches`、两个 UBO | `u2 OutResult` 是另一个 WorkArgs，`u3` 更新累计值，`u4` 追加节点和簇 |
| [ClusterCull](../demo/nanite/NaniteFrameWork.cpp#L325) | `t0 Batches`、`t1 ClusterPageData`、`u2 WorkArg=A`、两个 UBO | `u2` 的字节 4，`u3 OutVisibleClustersSWHW=Visible` |
| [HWRasterize](../demo/nanite/NaniteFrameWork.cpp#L370) | 间接命令 A，VS 的 `ClusterPageData`、`MainAndPostNodeAndClusterBatches=Visible` 以及两个 UBO | `VisBuffer64` 和独立深度附件 |
| [Visualization](../demo/nanite/NaniteFrameWork.cpp#L406) | `t0 VisBuffer64` | `u1 VisualizationBuffer=VisBuffer` |
| [SwapChain](../demo/nanite/NaniteFrameWork.cpp#L446) | `texImage=VisBuffer`、`texImageSam` | 默认渲染目标 |

表中 `t/u` 是 HLSL 源码的寄存器编号，后端可以通过反射重映射。跟踪图形阶段时，有三处尤其容易误读。

1. [HWRasterize 回调](../demo/nanite/NaniteFrameWork.cpp#L394) 将 `visibleClustersSWHW` 作为第五个参数传给 [ExecuteHWRasterizePass](../demo/nanite/HardwareRasterization.cpp#L30)。该形参仍叫 `mainAndPostNodeAndClusterBatches`，又按这个名字[绑定到 VS](../demo/nanite/HardwareRasterization.cpp#L62)。**VS 按实例号读的是紧凑表 Visible**。原候选表 Batches 在 `ClusterCull` 后结束使用。
2. [QueueState](../demo/nanite/NaniteFrameWork.cpp#L271) 用 `builder.Write(..., ComputeShaderWrite)` 登记读改写，每轮[传递新句柄](../demo/nanite/NaniteFrameWork.cpp#L307)给下一轮。[ClusterCull](../demo/nanite/NaniteFrameWork.cpp#L337) 对 Batches 和几何页均使用 `ComputeShaderRead`。
3. [ClusterCull 对 A 的写入](../demo/nanite/NaniteFrameWork.cpp#L341) 使用 `builder.Write(..., ComputeShaderWrite)`。它保留对上一版的依赖，并生成新句柄。`HWRasterize` 用 `IndirectCommandRead` 读取 `clusterCullData.workArgs`，使[缓冲访问类型](../Engine/Runtime/RenderSystem/source/FrameGraph/FrameGraphBuffer.cpp#L76)与实际消费命令的阶段一致。具体屏障见[第 9 节](#verify)。

<a id="files"></a>
## 4. 两份静态文件的字节布局

[InitHierarchyBuffer](../demo/nanite/NodeAndClusterCull.cpp#L14) 读取 `Nanite/mitsuba.bvh`，[InitNaniteMeshBuffer](../demo/nanite/NaniteFrameWork.cpp#L493) 读取 `Nanite/mitsuba.nanitemesh`。两处都把 `ReadBinaryFile` 返回的全部字节放入 `StorageBuffer + StorageModePrivate`。运行时没有 CPU 结构体反序列化步骤，布局由两个着色器的 `Load` 地址共同定义。以下按本地小端数据说明，`U32(p)` 表示从字节偏移 `p` 读一个无符号 32 位整数。

### 4.1 mitsuba.bvh 中的 21 个四叉节点

[GetHierarchyNodeSlice](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L102) 直接从节点 0 开始寻址，无独立文件头。每个节点有 4 个子槽，一个槽的数据分布在四个数组。节点步长为 `(4+4+4+1) × 4 B × 4 = 208 B`。设 `N = 208 × nodeIndex`，`j = 0…3`。

| 地址 | 读取 | [UnpackHierarchyNodeSlice](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L74) 解释 |
| --- | --- | --- |
| `N + 16j` | `Load4` | `LODBounds`，四个 float，模型空间球心 xyz 和半径 r |
| `N + 64 + 16j` | `Load4` | xyz 是包围盒中心。w 的低 16 位是 `MinLODError`，高 16 位是 `MaxParentLODError`，均按半精度浮点数转换 |
| `N + 128 + 16j` | `Load4` | xyz 是包围盒半尺寸，w 是 `ChildStartReference`，下文记作 `ref` |
| `N + 192 + 4j` | `Load` | `Misc2`，下文记作 `bits`，兼作类型哨兵和叶槽元数据 |

```text
bEnabled         = bits != 0
bLeaf            = bits != 0xffffffff
bLoaded          = ref  != 0xffffffff
NumChildren      =  bits        & 0x1ff    // 位 0…8
NumPages         = (bits >>  9) & 0x1f     // 位 9…13
StartPageIndex   = (bits >> 14) & 0xffff   // 位 14…29，最高两位未使用
```

- 内部槽的 `bits = 0xffffffff`。通过误差测试且 `ref != 0` 时，`ref` 是下一轮的节点编号。节点编号和它在遍历队列中的位置是两个不同的量。
- 叶槽的 `ref >> 8` 给出实际页号，`ref & 0xff` 给出页内起始簇号。[StoreCluster](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L61) 依次写入同一页的 `NumChildren` 个簇，不做跨页进位。`ref = 0` 对叶槽合法，节点 20 的最后一个槽就指向 `(0,0)`。
- 空槽的 `bits = 0`，按表达式 `bLeaf` 仍为真，但 `NumChildren = 0`。当前 `VisitBVHNode` 没有用 `bEnabled` 和 `bLoaded` 做显式拦截。包围盒中心、半尺寸、`MinLODError` 和 `StartPageIndex` 也没有参与自动筛选。

本样本 `4368 / 208 = 21` 个节点，84 个槽分为 **20 个内部引用、58 个非空叶槽和 6 个空槽**。全部非空叶槽展开后恰好覆盖 932 个不同的页内簇，无重叠或缺失。完整的内部节点关系如下，同一个节点里允许叶槽和内部槽并存。

```text
0
├─ 1
│  ├─ 2, 3, 4
│  └─ 5 → 6, 7, 8, 9
├─ 10
│  ├─ 11 → 12, 13, 14, 15
│  └─ 16 → 17      （16 的另外三个槽直接引用簇）
├─ 18 → 19         （18 的另外三个槽直接引用簇）
└─ 20
```

### 4.2 mitsuba.nanitemesh 中的页表与簇

[ClusterCull::GetClusterinfo](../Engine/Shader/built-in/Nanite/ClusterCull.shader#L26) 与 [HWRasterize::GetClusterinfo](../Engine/Shader/built-in/Nanite/HWRasterize.shader#L35) 各有一份解码逻辑。以 `p` 表示页号，`c` 表示页内簇号。**页偏移相对文件起点，簇偏移相对本页偏移表结束处，索引偏移相对簇头。**

```text
pageCount = U32(0)                     // 样本为 10，运行中的 GetClusterinfo 不读取此项
P         = U32(4 + 4*p)              // 页首绝对地址
n         = U32(P)                    // 页内簇数
relative  = U32(P + 4 + 4*c)
payload   = P + 4 + 4*n
C         = payload + relative        // 簇起点
```

| 簇内偏移 | 类型 | 含义 |
| ---: | --- | --- |
| `+0` | `uint` | `IndexDataOffset`，从 C 到本簇索引流的字节数 |
| `+4` | `uint` | `IndexCount`，索引元素数，除以 3 得三角形数 |
| `+8…23` | `float4` | 本簇 `LODBounds`，可以与所属叶槽的球不同 |
| `+24…27` | 两个 `float16` | 低半字为 `LODError`，高半字为有符号的 `EdgeLength` |
| `+28` 起 | 连续 `float3` | 模型空间顶点位置，每个 12 B |
| `+IndexDataOffset` 起 | 连续 `uint` | 本簇局部索引，每个 4 B。索引只能用于本簇的顶点数组 |

样本中每个簇紧密相接。顶点数可由 `(IndexDataOffset - 28) / 12` 推出。逐项检查 352,074 个索引，全部小于各自簇的顶点数。按文件大小反算也能闭合。

```text
全局头和两级偏移表    4 + 10×4 + 10×4 + 932×4 =     3,812 B
932 个簇头                      932 × 28 =    26,096 B
簇内顶点位置                  84,539 × 12 = 1,014,468 B
局部索引                    352,074 ×  4 = 1,408,296 B
合计                                      2,452,672 B
```

顶点按簇内记录计数，没有跨簇去重。[顶点着色器](../Engine/Shader/built-in/Nanite/HWRasterize.shader#L72)从 `C+28` 开始，每个位置占 12 B。

### 4.3 按物理页与按层级统计

两张表从不同维度统计同一份几何。**页号不能直接当 LOD 使用。** 例如第 2 页的簇 0 属于标签 3，簇 1…102 属于标签 2。

| 页号 | 页首 P | 簇数 | 三角形数 |
| ---: | ---: | ---: | ---: |
| 0 | 44 | 24 | 3,023 |
| 1 | 64,812 | 100 | 12,595 |
| 2 | 335,160 | 103 | 12,974 |
| 3 | 612,876 | 109 | 13,726 |
| 4 | 900,072 | 108 | 13,605 |
| 5 | 1,187,440 | 114 | 14,350 |
| 6 | 1,482,404 | 116 | 14,605 |
| 7 | 1,782,880 | 115 | 14,476 |
| 8 | 2,082,484 | 118 | 14,856 |
| 9 | 2,387,416 | 25 | 3,148 |
| **合计** | | **932** | **117,358** |

下表按叶槽 `NumPages` 字段分组。手动模式把它与 `Misc0.x` 比较，本样本呈现从细到粗的层级分布。这里把它称为“标签”，仅限当前文件及此 Demo 的用法。**BVH 深度、这个标签和物理页号是三个独立概念**。

| 标签 | 叶槽 | 物理页 | 簇数 | 三角形 | 基准候选 | 最终入选 |
| ---: | ---: | --- | ---: | ---: | ---: | ---: |
| 0 | 26 | 5–9 | 454 | 57,152 | 0 | 0 |
| 1 | 14 | 3–5 | 232 | 29,222 | 43 | 43 |
| 2 | 7 | 2–3 | 121 | 15,240 | 121 | 99 |
| 3 | 4 | 1–2 | 62 | 7,808 | 62 | 0 |
| 4 | 1 | 1 | 32 | 4,031 | 32 | 0 |
| 5 | 2 | 0–1 | 16 | 2,015 | 16 | 0 |
| 6 | 1 | 0 | 8 | 1,008 | 8 | 0 |
| 7 | 1 | 0 | 4 | 504 | 4 | 0 |
| 8 | 1 | 0 | 2 | 252 | 2 | 0 |
| 10 | 1 | 0 | 1 | 126 | 1 | 0 |
| **合计** | **58** | | **932** | **117,358** | **289** | **142** |

<a id="buffers"></a>
## 5. 帧内队列怎样把四次 Dispatch 串起来

![WorkArgs 的命令与遍历参数布局，Batches 的两个分区，以及候选 86 压紧为实例 16 的过程](figures/nanite-buffers.svg)

### 5.1 RasterClear 建立初始状态

[C++](../demo/nanite/RasterClear.cpp#L31) 从管线反射中取线程组大小，按纹理宽高向上取整。[CS](../Engine/Shader/built-in/Nanite/RasterClear.shader#L12) 每组 `8 × 8`，有效线程写 `VisBuffer64[xy] = uint2(0, 0xffffffff)`。仅 `(0,0)` 线程把 `QueueState` 两项清零，并对 A、B 各写两次 `Store4`。

```text
字节偏移     0    4    8   12  | 16   20   24   28   32
清零后       0    0    0    0  |  0    0    1    0    —     A 和 B 相同
第 3 轮后  384  289    0    0  |  0   10    0    0    0     A
筛选后     384  142    0    0  |  0   10    0    0    0     A
```

- `[0,16)` 对齐 [DrawIndirectCommand](../Engine/Runtime/RenderCore/include/RenderDefine.h#L515) 的四个 `uint32_t`，依次为 `vertexCount`、`instanceCount`、`firstVertex`、`firstInstance`。节点轮次先写候选数，簇筛选只覆盖偏移 4。
- `+16` 是间隔字。清零从 `+16` 写 `[0,0,1,0]`，遍历从 **`+20`** 读起点、从 **`+24`** 读数量，得到 `start=0, count=1`。节点轮次在 `+20` 写出四个字，末两字为零。`+32` 在清零时未写，本帧第一次使用前会被节点轮次写入。
- 这两个缓冲用于携带参数。四轮节点遍历一直调用 `Dispatch(1,1,1)`，不会根据 `count` 做间接 Dispatch。

### 5.2 同一缓冲中的两个数组

```text
Batches +    0 + 8*i  → uint2(page, localCluster)    候选簇的第 i 项
Batches + 8192 + 4*k  → uint(nodeIndex)              遍历队列的第 k 项
Visible +    0 + 8*v  → uint2(page, localCluster)    筛选后的第 v 项
```

节点的下轮写游标从 `start + count` 开始，沿节点区顺序追加。簇的写游标从 `QueueState[0].mClusterWriteOffset` 恢复，沿候选区顺序追加。每轮末尾 `mTotalClusterCount` 和 `mClusterWriteOffset` 都被赋为新的簇游标。簇筛选在另一块缓冲中压紧结果，**不修改 QueueState**。所以回读 `QueueState=[289,289]` 和 `A.instanceCount=142` 可以同时成立。

**首个节点编号从哪里来。** [RasterClear](../demo/nanite/RasterClear.cpp#L15) 设置起点和数量 `(0,1)`。Batches 在[第 0 轮才创建](../demo/nanite/NaniteFrameWork.cpp#L281)。当 `start == 0` 时，单线程 CS [先写入根节点编号 0](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L250)，再[从 `Batches+8192` 读取](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L255)。测试时在遍历前把该槽预填为 18，旧着色器在 Metal 和 Vulkan 上都得到 110 个候选、0 个实例。加上初始化后，两端均恢复为 289 个候选、142 个实例。

**容量限制。** 两区的分界固定在 8192，所以最多放 `8192 / 8 = 1024` 个候选。第 1025 个候选会覆盖首个节点槽。Shader 没有容量判断。即使 Batches 分配了 4 MiB，扩大总字节数也不会移动分界。

### 5.3 按真实队列复盘四轮

[建图循环](../demo/nanite/NaniteFrameWork.cpp#L248)令 `current=A, next=B`。每轮 `Read(current)`，保存 `Write(next)` 返回的新版本，再交换两个句柄。Batches 也逐轮保存新版本，内容在同一物理缓冲上累积。

按 [FrameGraph 的初始版本 1](../Engine/Runtime/RenderSystem/include/FrameGraph/ResourceEntry.h#L25) 和[克隆规则](../Engine/Runtime/RenderSystem/source/FrameGraph/FrameGraph.cpp#L141)，四次读写分别是 `A₁ → B₂`、`B₂ → A₂`、`A₂ → B₃`、`B₃ → A₃`。随后 `ClusterCull` 将 A₃ 中的候选数改为实例数，产生 A₄ 供间接绘制读取。Batches 从首轮创建的版本 1 增至 4。下表中的 `start` 和 `count` 则是 GPU 写进缓冲里的节点范围，与这些 CPU 句柄的版本号无关。

| 轮次 | 读 → 写 | 输入 (start,count) | 读取的节点编号 | 追加的节点编号 | 新增候选 | 累计 | 输出 (start,count) |
| ---: | --- | --- | --- | --- | ---: | ---: | --- |
| 0 | A → B | (0,1) | 0 | 10,18,20 | 0 | 0 | (1,3) |
| 1 | B → A | (1,3) | 10,18,20 | 11,16,19 | 63 | 63 | (4,3) |
| 2 | A → B | (4,3) | 11,16,19 | 14,15,17 | 104 | 167 | (7,3) |
| 3 | B → A | (7,3) | 14,15,17 | 无 | 122 | 289 | (10,0) |

第 1 轮由节点 18 输出 48 项、节点 20 输出 15 项。第 2 轮由节点 16 输出 42 项、节点 19 输出 62 项。第 3 轮由节点 15 输出 43 项、节点 17 输出 79 项。节点 14 被访问，但四个槽都没有通过门限。最终只有节点 16、15、17 直接输出的簇中各有 30、43、69 项入选。

在 `Batches+8192` 检查前 10 个 `uint`，应依次读到 `[0,10,18,20,11,16,19,14,15,17]`。候选占 `[0,2312)`，节点占 `[8192,8232)`，Visible 的有效区间为 `[0,1136)`。剩余内容不能作为本帧记录解读。

<a id="selection"></a>
## 6. 为什么需要两级误差测试

### 6.1 先计算球的投影尺度

[节点 CS](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L114) 和[簇 CS](../Engine/Shader/built-in/Nanite/ClusterCull.shader#L46) 都有 `GetProjectionScales`。先用模型矩阵旋转球心，减相机位置得到以相机为原点、仍沿世界坐标轴的向量 `C`。若 `MATRIX_P[3][3] >= 1`，函数直接返回 `(1,1)`。当前透视投影的这一项为 0，进入下列计算。

```text
D² = dot(C,C)                               D = sqrt(D²)
z  = dot(viewForward,C)                     x = sqrt(max(0, D² - z²))
t  = sqrt(max(0, D² - r²))
sinθ = r/D                                  cosθ = t/D
a = (cosθ × z - sinθ × x) / D
b = (cosθ × z + sinθ × x) / D

若 z+r > 0.1    返回 (max(0.1,z-r) × a, max(0.1,z+r) × b)
否则             返回 (0,0)
```

`z` 是沿视线的距离，`x` 是到视线轴的垂直距离，`t` 在相机位于球外时对应切线长度。以下把返回值的第一项记作 `S`。两个实际筛选条件都只比较 `S`。球足够小且接近视线轴时，`S` 近似与距离一起增大。离轴和近距离时半径、夹角都参与，直接拿相机到球心的距离替换会改变结果。

| 测试 | 取哪个球 | 条件 | 成立时做什么 |
| --- | --- | --- | --- |
| [ShouldVisitChild](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L155) | 当前子槽的球 | `S ≤ MaxParentLODError × lodScale` | 继续访问内部节点或展开该槽的簇段 |
| [ClusterCull](../Engine/Shader/built-in/Nanite/ClusterCull.shader#L105) | 每个候选簇自己的球 | `S > LODError × lodScale` | 接受当前精度，作为一个实例写入 Visible |
| 预留的硬件分支 | 同一簇的球 | `S < abs(EdgeLength) × lodScaleHW` | 源码中 HW、SW 两段均为空，随后走同一写出路径 |

第一关允许父级误差过大的分支继续展开。第二关只保留自身误差已经足够小的簇。若把两个球近似为同一个，直观上是 `LODError × lodScale < S ≤ MaxParentLODError × lodScale`。实际代码分别计算两个球，且只有祖先各关都通过才能进入第二关。等号在节点侧通过，在簇侧不通过。

这也解释了为何相机靠近时会接受更多细节。`S` 下降使更多分支满足第一关，同时粗簇容易在第二关失去资格。远处则更容易保留粗簇。`MinLODError` 与 `projectionScales.y` 的组合只出现在注释里。源码中 `QEM` 注释指向已有误差量的用途，运行时没有重新求二次误差。

### 6.2 遍历和压紧的等价伪代码

[VisitBVHNode](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L180) 与 [CS 主循环](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L227) 的默认路径可以合并成以下逻辑。节点按队列次序读取，槽按 0、1、2、3 次序访问，簇按页内起点升序写出。

```text
每轮：
    start, count = current[+20], current[+24]
    tail = start + count
    end  = tail
    k    = QueueState.mClusterWriteOffset
    若 start == 0，写入 nodeQueue[0] = 0
    对队列区间 [start, end) 内的每个节点：
        对该节点的四个槽：
            若不满足 ShouldVisitChild，跳过该槽
            若为内部槽且 ref 非零：
                nodeQueue[tail++] = ref
            否则：
                对 j 从 0 到 NumChildren-1：
                    candidates[k++] = (ref >> 8, (ref & 255) + j)
    QueueState = (k, k)
    next[+0]  = (384, k, 0, 0)
    next[+20] = (end, tail-end, 0, 0)
    交换 current 与 next

四轮结束后的 ClusterCull：
    v = 0
    遍历 candidates[0 .. current.instanceCount)：
        从页表取簇头，计算该簇的 S
        若 S > LODError × lodScale：
            Visible[v++] = 当前候选
    current.instanceCount = v
```

- [CPU 的 level](../demo/nanite/NodeAndClusterCull.cpp#L47) 只用来命名标记。真正控制本轮工作范围的是 `start/count`。没有候选节点时仍会发出后续 Dispatch，循环次数为零，累计簇数继续传递。
- `mNextArgOffset` 虽然按首个入队节点赋值，最终写回的是 `start + count`。局部变量 `totalClusterCount` 的累加值也没有用于生成命令，写回使用 `clusterOffset`。
- [手动分支](../Engine/Shader/built-in/Nanite/NodeAndClusterCull.shader#L184)若开启，会强制允许访问，内部槽继续入队，叶槽只在 `Misc0.x == NumPages` 时展开。它不改变后面的 `ClusterCull`。
- `z+r ≤ 0.1` 返回 0 并不等价于直接剔除该节点。零可能通过节点的 `≤` 比较，直到簇级 `>` 条件才失败。代码对 `D=0` 没有显式保护，`0.1` 也是写死的近面。

### 6.3 改变视距与投影尺寸

设相机位置为 `(d,d,-d)`，目标一直是原点，相机到原点的直线距离为 `√3 × d`。下列结果使用相同的 Mitsuba 文件和自动 LOD。打开[四轮遍历交互图](figures/nanite-lod.html)，切换投影尺寸并点选节点，可看到该节点直接贡献了多少候选，其中多少最终留下。图中 14 个离散机位各有两种尺寸，数据已内嵌，可离线打开。

| d | 投影尺寸 | 访问节点 | 候选簇 | 入选簇 | 有效三角形 | 入选的层级标签与数量 |
| ---: | --- | ---: | ---: | ---: | ---: | --- |
| 200 | 1280 × 720 | 18 | 516 | 251 | 31,615 | 0 级 38，1 级 213 |
| 250 | 1280 × 720 | 14 | 478 | 232 | 29,222 | 1 级 232 |
| 330 | 1280 × 720 | 10 | 289 | 142 | 17,884 | 1 级 43，2 级 99 |
| 660 | 1280 × 720 | 7 | 125 | 62 | 7,808 | 3 级 62 |
| 1500 | 1280 × 720 | 3 | 63 | 32 | 4,031 | 4 级 32 |
| 330 | 2560 × 1440 | 12 | 478 | 232 | 29,222 | 1 级 232 |

以基准机位为例，根槽 0 指向节点 1，`S ≈ 256.007`，父误差门限约 `125.641`，所以整条分支被跳过。根槽 1 指向节点 10，`S ≈ 207.355`，门限约 `820.559`，因此入队。把投影宽度加倍，根槽 0 的门限约为 `251.283`，仍差一点才会入队。这时增加的工作主要来自下层节点 12 和 13。

<a id="raster"></a>
## 7. 从实例到颜色

### 7.1 硬件光栅化为什么每个实例都给 384 个顶点

[图形 PSO 和深度附件](../demo/nanite/HardwareRasterization.cpp#L8)使用 [DepthConfig](../Engine/Runtime/RenderCore/include/RenderDefine.h#L427) 的默认比较和清除值。当前为 Reverse-Z，深度清 0，比较 `Greater`，允许深度写入，关闭模板测试。[光栅化默认剔除模式](../Engine/Runtime/RenderCore/include/RenderDescriptor.h#L323)为 `CullModeNone`。

[录制绘制命令](../demo/nanite/HardwareRasterization.cpp#L41)时，把 `VisBuffer64` 作为颜色附件，`depthTexture` 作为独立深度附件。颜色清除值设为 `(0,0,0,1)`。[附件默认行为](../Engine/Runtime/RenderCore/include/RenderPass.h#L60)是颜色 Clear/Store、深度 Clear/DontCare。因此光栅化开始时 RG 又清为 `(0,0)`，不能指望 `RasterClear` 写的第二通道 `0xffffffff` 一直保留。可视化只检查第一通道。

```cpp
DrawPrimitivesIndirect(PrimitiveMode_TRIANGLES, drawArgs,
                       0, 1, sizeof(DrawIndirectCommand));
```

这里的 `1` 是命令数。每条命令的步长是 16 B。基准命令 `[384,142,0,0]` 表示 142 个实例，每个实例有 384 个顶点槽，容纳 128 个三角形。没有常规索引缓冲绑定。[VS](../Engine/Shader/built-in/Nanite/HWRasterize.shader#L55)通过两个系统语义自行查找几何。

1. `SV_InstanceID = v`，从 `Visible + 8v` 读页号和簇号，按两级偏移表得到簇头 C。
2. `SV_VertexID = t` 是索引流里的序号。VS [先判断 `t >= IndexCount`](../Engine/Shader/built-in/Nanite/HWRasterize.shader#L66)。填充槽直接返回位置 `(0,0,0,1)`，不读取索引和顶点。本样本计数均为 3 的倍数，尾部三顶点重合形成退化三角形。
3. 有效槽从 `C + IndexDataOffset + 4t` 读局部顶点索引 `u`，再从 `C + 28 + 12u` 读 `float3 positionMS`。
4. 按 `mul(pos, MATRIX_Model) → mul(pos, MATRIX_V) → mul(pos, MATRIX_P)` 写裁剪空间位置，并把簇 ID 作为 `nointerpolation` 属性传给 PS。CPU 矩阵存储和 HLSL 乘法需一起看，编译器使用[列优先打包](../Engine/Runtime/ShaderCompiler/source/DXCompilerUtil.cpp#L243)。

| 每簇 IndexCount | 372 | 375 | 378 | 381 | 384 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 文件内簇数 | 7 | 188 | 614 | 118 | 5 |
| 基准入选数 | 1 | 25 | 98 | 17 | 1 |

基准帧共提供 `384 × 142 = 54,528` 个顶点槽，包含 `17,884 × 3 = 53,652` 个有效索引和 876 个填充槽。两者相差 292 个三角形的容量。有效三角形数仍是裁剪、遮挡和深度测试前的数量。

### 7.2 VisBuffer64 存什么

[像素着色器](../Engine/Shader/built-in/Nanite/HWRasterize.shader#L80)写出一个 `uint2`。名称里的 64 对应两个 32 位通道。遮挡关系由独立深度附件处理，源码中 64 位原子操作已注释。

```text
R = ((pageIndex + 1) << 8) | (clusterIndex + 1)
G = asuint(SV_Position.z)
```

R 为 0 表示背景，非零时可用 `(R >> 8) - 1` 和 `(R & 255) - 1` 还原页、簇。G 是设备深度 float 的位模式，需要 `asfloat` 才能恢复深度值。渲染结果没有写入局部三角形号、重心坐标、法线或材质属性。仅凭这两个通道无法直接读出到底是哪一个三角形。

### 7.3 可视化和交换链

[Visualization CS](../Engine/Shader/built-in/Nanite/Visualization.shader#L26) 以 `8 × 8` 线程组逐像素读取 `VisBuffer64`，背景输出 `(0,0,0,1)`。非零时虽然解出两个编号，[IntToColor](../Engine/Shader/built-in/Nanite/Visualization.shader#L14) 只收到 `clusterIndex`。

```text
h = clusterIndex                         // 以下为 uint32 环绕运算
h = (h XOR (h >> 16)) × 0x85ebca6b
h = (h XOR (h >> 13)) × 0xc2b2ae35
h =  h XOR (h >> 16)
rgb = (取 h 的低、中、第三个字节 / 255) × 0.8 + 0.2
```

因此相同页内编号跨页一定同色。`clusterIndex=0` 的哈希为 0，但偏置使它呈暗灰，与黑色背景仍能分开。`VisBuffer64.y` 不参与配色。若要核对簇身份，查看整数 ID 比观察最终颜色可靠。

[SwapChain](../demo/nanite/SwapChain.cpp#L7) 取得默认渲染编码器，绑定 `VisBuffer` 和[默认线性、边缘钳制采样器](../Engine/Runtime/RenderCore/include/RenderDescriptor.h#L172)，深度比较设为 `GreaterThanOrEqual` 并启用写入。[全屏三角形](../Engine/Shader/built-in/FullscreenTriangle.hlsl#L20)用三个顶点 ID 生成 `(-1,-1)`、`(3,-1)`、`(-1,3)`，UV 延展到 2，并按 `TEXCOORD_FLIP` 处理 Y 方向。[上屏 PS](../Engine/Shader/built-in/Nanite/SwapChainPresent.shader#L21)直接返回采样值。最终窗口放大、线性采样或输出格式转换都可能改变肉眼看到的颜色数。

<a id="example"></a>
## 8. 从文件追踪到像素 (640,360)

取基准样本的 `VisBuffer64`，关闭抖动，像素中心在 `(640.5,360.5)`。下文先按文件和队列推导，再用 GPU 回读的两个通道及可视化颜色交叉检查。

### 8.1 从根节点定位候选 86

1. 节点路径是 `0 → 10 → 16`。节点 16 的槽 2 对应 `N = 16 × 208 = 3328`。四个读取地址分别是 3360、3424、3488、3528。
2. `ref = 0x0215`，拆出页 2 和起始簇 21。`bits = 0x0415`，拆出 `NumChildren=21`、`NumPages=2`、`StartPageIndex=0`。本槽实际覆盖第 2 页的簇 21…41。
3. 槽球的 `S ≈ 240.069`，`MaxParentLODError = 0.67529296875`，门限约 `748.571`。允许展开。
4. 前一轮累计有 63 项。节点 16 的前两个槽先写入 1 项和 20 项。本槽中编号 23 比起点 21 大 2，因此候选序号为 `63 + 1 + 20 + 2 = 86`。在 Batches 偏移 `86 × 8 = 688` 读出 `(2,23)`。

### 8.2 从页表找到簇头，压紧成实例 16

```text
P        = U32(4 + 4×2)       = U32(12)      = 335160
n        = U32(335160)                       = 103
relative = U32(P + 4 + 4×23)  = U32(335256)  = 63956
payload  = 335160 + 4 + 4×103                = 335576
C        = 335576 + 63956                    = 399532
```

簇头给出 `IndexDataOffset=1084`、`IndexCount=378`。从 `C+28=399560` 开始有 88 个位置，从 `C+1084=400616` 开始有 378 个索引，组成 126 个三角形。`C+24` 的打包值 `0x51833293` 解出 `LODError=0.2054443359375` 和 `EdgeLength=44.09375`。

本簇球为 `(-50.1708,-102.9087,31.6504,164.0632)`，重新计算得到 `S≈268.198`，大于自身误差门限 `227.738`。在它之前已有 16 个候选通过，于是 `Visible[16]=(2,23)`，字节偏移 128。对照第一个候选 `(1,7)`，其 `S≈216.612`，不足以超过门限 `1675.759`，因此不会出现在紧凑表。

### 8.3 哪个三角形通过深度测试

用[相机视图基向量](../Engine/Runtime/MathUtil/source/Matrix4x4.cpp#L657)、无限远 Reverse-Z 投影和 `1280 × 720` 视口，把所有入选三角形投到像素坐标。对采样点求屏幕空间重心权重并插值设备深度。CPU 在该点找到两片覆盖三角形。

| 实例 | (页,簇) | 簇内三角形号 | 三个局部顶点索引 | 索引起始地址 | 估算设备深度 |
| ---: | --- | ---: | --- | ---: | ---: |
| 16 | (2,23) | 27 | (21,23,22) | 400,940 | 0.00022196114 |
| 24 | (2,36) | 80 | (53,58,59) | 436,656 | 0.00019361134 |

![同一像素中心被两个三角形覆盖，实例 16 的设备深度更大。实线三角形的三个数字是局部顶点索引](figures/nanite-pixel.svg)

实例 16 的三角形 27 从 `400616 + 27 × 3 × 4 = 400940` 取索引。首个顶点的地址是 `399532 + 28 + 21 × 12 = 399812`，模型坐标为 `(-73.625,-73.5,68.8125)`。Reverse-Z 保留较大深度，预测实例 16 胜出。三角形号来自 CPU 几何复算，GPU 目标能直接验证的是簇号与深度。

### 8.4 从 ID 验证颜色

| 核对项 | 基准帧结果 |
| --- | --- |
| 打包 ID | 页号加一为 3，簇号加一为 24，即 `0x0300 OR 0x18 = 0x0318`，十进制 792 |
| DX12 回读 `VisBuffer64[640,360]` | `(792, 963165774)`，第二通道按 float 重解释约为 `0.00022196138` |
| 调色输入 | `MurmurMix(23) = 0xd1b83c8c`，取三个字节得到 `(140,60,184)` |
| 颜色计算及回读 | `(140,60,184) / 255 × 0.8 + 0.2`，`VisBuffer` 约为 `(0.639216, 0.388235, 0.777255, 1)` |
| 全图该簇覆盖 | 2,269 个像素的整数 ID 等于 `0x0318` |

对比[第 1 节](#frame)的数据，142 个实例里有 78 个没有在最终 ID 图上留下像素。它们依然计入间接绘制。只看颜色统计又会把不同页的 64 个 ID 合并为 53 种前景色。

### 8.5 在同一帧中反查其他簇

打开[基准帧像素反查图](figures/nanite-visibility.html)，可输入完整的 1280 × 720 像素坐标，或按候选序号查找。图中保留了该帧的 `VisBuffer64.x`，按行用相同 ID 的连续像素数压缩。图上的原始颜色按第 7 节公式计算并量化为 8 位。深度和三角形号没有编码在这份 ID 数据里。

| 候选 | (页,簇) | 实例 | 留下的像素数 | 可核对的现象 |
| ---: | --- | ---: | ---: | --- |
| 0 | (1,7) | 无 | 0 | 自身误差过大，在簇级筛选时被舍弃 |
| 63 | (2,102) | 0 | 0 | 进入绘制列表，但最终 ID 图里找不到该簇 |
| 86 | (2,23) | 16 | 2,269 | 覆盖中心像素，与上文的推导一致 |
| 87 | (2,24) | 17 | 2,262 | 像素 (564,321) 读到 `0x0319`，量化 RGB 为 (242,237,208) |
| 180 | (4,24) | 43 | 1,253 | 像素 (687,404) 读到 `0x0519`，与上一行的颜色相同 |

切换到按层级标签分色，标签 1 有 43 个实例，其中 14 个留下 9,755 个像素。标签 2 有 99 个实例，其中 50 个留下 59,691 个像素。两组相加正好得到 64 个 ID 和 69,446 个前景像素。单凭最终 ID 图，无法判定某个零覆盖实例是被裁剪、被遮挡，还是没有覆盖任何像素采样点。

<a id="verify"></a>
## 9. 运行、复算和 GPU 对照

### 9.1 准备文件并启动

[GetProjectAssetDir](../Engine/Runtime/RenderSystem/source/RenderEngine.cpp#L94) 依次检查有效的 `GNX_ENGINE_CONTENT_ROOT` 目录、可执行文件旁的 `data_asset`，最后根据编译时 `__FILE__` 回到源码树的 `data_asset`。一旦选中某个根目录，读取几何时直接拼接文件名，不会逐文件切换根目录。两份几何资源都要放在该根目录的 `Nanite/` 内。

[.gitignore](../.gitignore#L117) 忽略 `data_asset/`，仅克隆代码不保证包含本样本。`fetch-deps.ps1` 的默认包是 ISPC。当前 Demo 未提供把任意模型转换为这两份文件的命令。可用下列指纹确认手中的数据是否与本文一致。

| 文件 | 字节数 | SHA-256 |
| --- | ---: | --- |
| `mitsuba.bvh` | 4,368 | `9cbdbcf60678f61dcd4a7e7795f6ffc74e663a57b7f4f7e3c4ca94dbc367b327` |
| `mitsuba.nanitemesh` | 2,452,672 | `f812b639f07dbad35a3543061ba8faae77d6f9398787a89c219c87275f6f8856` |

在 Windows 上按 [README](../README.md#L179) 准备构建环境，然后在仓库根目录打开 PowerShell 编译并核对资产。macOS 的编译和启动命令见[第 9.6 节](#mac-run)。

```powershell
cmake -S . -B build
cmake --build build --config Release --target nanite shader_compile
$env:GNX_ENGINE_CONTENT_ROOT = (Resolve-Path .\data_asset).Path
Get-FileHash .\data_asset\Nanite\mitsuba.bvh, .\data_asset\Nanite\mitsuba.nanitemesh
```

[LoadShaderAsset](../Engine/Runtime/RenderSystem/source/ShaderAssetLoader.cpp#L113) 优先加载 `Shader/Nanite/<名称>.<格式>.gnxasset`。Vulkan 使用 `spirv`，DX12 使用 `dxil`，macOS Metal 使用 `msl_macos`。桌面端在容器缺失、读取失败、格式不匹配或必要阶段缺失时尝试编译源码。**有效的旧容器不会因为修改了 `.shader` 而自动失效。** 若已有缓存，先按[离线编译脚本](../tools/compile_shaders.ps1#L146)的方式更新涉及根节点初始化和顶点边界的两份着色器。

```powershell
New-Item -ItemType Directory -Force .\data_asset\Shader\Nanite | Out-Null
foreach ($name in 'NodeAndClusterCull', 'HWRasterize') {
    foreach ($fmt in 'dxil', 'spirv') {
        $src = (Resolve-Path ".\Engine\Shader\built-in\Nanite\$name.shader").Path
        $out = Join-Path $env:GNX_ENGINE_CONTENT_ROOT "Shader\Nanite\$name.$fmt.gnxasset"
        .\build\Release\shader_compile.exe $src -a -f $fmt -o $out
        if ($LASTEXITCODE -ne 0) { throw "编译失败 $name ($fmt)" }
    }
}
```

启动时关闭抖动，便于核对颜色。下面的环境变量只在当前 PowerShell 会话及子进程生效。要切回默认 Vulkan，将 `GNX_RENDER_BACKEND` 设为 `'vulkan'`。高 DPI 环境下，核对 `Nanite_ViewOrigin.w` 或窗口日志再选用第 6 节的对照行。

```powershell
$env:GNX_RENDER_BACKEND = 'dx12'
$env:GNX_TAA = '0'
.\build\Release\nanite.exe
```

### 9.2 用 Python 直接检查二进制

[配套复算脚本](../tools/inspect_nanite.py) 仅用 Python 3.7 及以上版本的标准库，无需编译引擎或启动窗口。脚本默认从仓库的 `data_asset/Nanite` 读文件，可用 `--dir` 指定其他存放这两个文件的目录。

```powershell
python tools/inspect_nanite.py --cluster 2 23 --pixel 640 360
python tools/inspect_nanite.py --d 200
python tools/inspect_nanite.py --d 330 --width 2560
python tools/inspect_nanite.py --samples
```

第一条命令的关键输出如下。

```text
pass 0: start=0 nodes=[0] added=0 candidates=0
pass 1: start=1 nodes=[10, 18, 20] added=63 candidates=63
pass 2: start=4 nodes=[11, 16, 19] added=104 candidates=167
pass 3: start=7 nodes=[14, 15, 17] added=122 candidates=289
draw=(384, 142, 0, 0) triangles=17884
selected by NumPages: {1: 43, 2: 99}
candidate: 86 instance: 16 packed ID: 0x318
pixel (640, 360): 2 triangle(s), nearest first
  z=0.00022196114 instance=16 cluster=(2, 23) triangle=27 indices=(21, 23, 22) address=400940
  z=0.00019361134 instance=24 cluster=(2, 36) triangle=80 indices=(53, 58, 59) address=436656
```

- 脚本检查页表、簇紧密排列、索引范围、叶槽对几何的完整覆盖，以及四轮能否遍历整棵树。这些是当前样本的校验条件，Demo 运行时未执行同等校验。
- `--samples` 生成交互图内嵌的 28 组 JSON 记录。每轮的每条记录为 `[节点号, 直接输出候选数, 其中最终入选数]`。替换资产后需重算，已保存的交互图不会自动读取本地文件。
- `--pixel` 假设 16:9、无抖动、固定 1280 × 720 的中间目标，所有入选顶点位于眼点前方。它用双精度和像素中心进行几何测试，未模拟硬件边缘取整、共享边归属、同步错误或缓存内容。误差刚好接近门限、像素正好在边上时应以 GPU 为准。

### 9.3 Windows 上 Vulkan 黑屏的定位与修复

以下对照实验基于修复前的源码 `74f16652`。测试环境为 Windows x64、Visual Studio 2022、Release 构建、NVIDIA GeForce RTX 5060，驱动版本 610.88。独立构建目录中重新编译了六份 Shader 的 SPIR-V 和 DXIL 容器。用临时测试副本在帧图执行后，通过 [BlitEncoder](../Engine/Runtime/RenderCore/include/BlitEncoder.h#L49) 拷贝缓冲与纹理，呈现后等待命令完成再映射。另一次运行在每轮结束后拷贝 36 B 的 WorkArgs 来核实中间值。普通运行不会做这些拷贝。

本机 GLFW 以 1280 × 720 创建窗口，实际返回 2560 × 1440。为了把 LOD 与显示器缩放分开，基准实验仅在测试副本中把相机和 LOD 的尺寸参数固定为 1280 × 720，保持原来的离屏纹理尺寸。下表统计关闭抖动后的 `VisBuffer64.x`，前景像素定义为 `ID != 0`。

| 后端与实验 | ClusterCull 对 A 的访问标志 | 光栅化对 A 的访问标志 | 实例数 | 非零 ID 种数 | 前景像素 |
| --- | --- | --- | ---: | ---: | ---: |
| Vulkan，原声明 | `ShaderRead` | `ShaderRead` | 142 | 0 | 0 |
| Vulkan，仅改计算写标志 | `ComputeShaderWrite` | `ShaderRead` | 142 | 0 | 0 |
| Vulkan，仅改间接读标志 | `ShaderRead` | `IndirectCommandRead` | 142 | 64 | 69,446 |
| Vulkan，两处标志都改 | `ComputeShaderWrite` | `IndirectCommandRead` | 142 | 64 | 69,446 |
| DX12，原声明 | `ShaderRead` | `ShaderRead` | 142 | 64 | 69,446 |

**为什么能读回正确的实例数，画面却是黑的？** 帧末能读到 142，不能证明 `vkCmdDrawIndirect` 执行时已经看到了计算着色器的写入。仅将 [HWRasterize 的 drawArgs](../demo/nanite/NaniteFrameWork.cpp#L381) 标记为 `IndirectCommandRead` 就恢复了本机的像素覆盖。表中的实验只切换访问标志，当前实现还修正了帧图版本依赖和可视化的纹理读取。

- Vulkan 的 [ResourceBarrier](../Engine/Runtime/RenderCore/source/vulkan/VulkanCommandBuffer.cpp#L908) 把普通 `ShaderRead` 映射为着色器读取。`IndirectCommandRead` 对应 `DRAW_INDIRECT` 阶段及 `INDIRECT_COMMAND_READ` 访问，源端为计算写。[VKRenderEncoder](../Engine/Runtime/RenderCore/source/vulkan/VKRenderEncoder.cpp#L1270)随后直接调用 `vkCmdDrawIndirect`。
- [DX12RenderEncoder](../Engine/Runtime/RenderCore/source/dx12/DX12RenderEncoder.cpp#L1087) 在 `ExecuteIndirect` 前额外发出 `IndirectCommandRead` 屏障。这可以解释为何同一份旧帧图在 DX12 上仍能得到正确结果。Metal 的[对应调用](../Engine/Runtime/RenderCore/source/metal/MTLRenderEncoder.mm#L777)也会读取间接命令，但在本次 [Mac 实测](#metal)中，最早能确认错误的是 ID 纹理。

### 9.4 Windows 上的回归检查

在上述机器上，Vulkan 同步验证层报告的三处冲突均已消失。

| 生产者 → 消费者 | 原来的冲突 | 当前声明 |
| --- | --- | --- |
| 第 3 轮节点遍历 → `ClusterCull` | 两次 Dispatch 对 A 的写后写冲突 | `ComputeShaderWrite` 覆盖存储缓冲的读改写，`builder.Write` 返回 A₄ |
| `ClusterCull` → `HWRasterize` | 间接读取 A 开头 16 B 时存在写后读冲突 | 读取 A₄，使用 `IndirectCommandRead` |
| `HWRasterize` → `Visualization` | 颜色附件布局转换后，计算着色器读取 ID 纹理时缺少同步 | [VisBuffer64](../demo/nanite/NaniteFrameWork.cpp#L410) 使用 [ComputeShaderRead](../Engine/Runtime/RenderCore/source/vulkan/VulkanCommandBuffer.cpp#L669)，转入 `GENERAL` 并同步到计算阶段 |

可在独立 PowerShell 会话中使用已安装的 Vulkan SDK 验证层复查。以下开关在 SDK 1.4.357.0 上验证过。保持窗口运行数十帧，确认从第一帧起能看到模型，检查输出中是否有 `SYNC-HAZARD`。

```powershell
$env:GNX_RENDER_BACKEND = 'vulkan'
$env:GNX_TAA = '0'
$env:VK_INSTANCE_LAYERS = 'VK_LAYER_KHRONOS_validation'
$env:VK_LAYER_VALIDATE_SYNC = '1'
$env:VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC = '1'
.\build\Release\nanite.exe
```

**交换链抓帧。** 本机实际窗口为 2560 × 1440，使用 `VK_LAYER_LUNARG_screenshot` 抓取上屏结果。原版第 1 帧全黑，第 60 帧只有 296 个非黑像素。修复后 Release 的第 1、7、30、60 帧均有 280,752 个非黑像素，Debug 的第 1、12、60 帧与之逐像素一致。打开默认抖动后，各帧边缘覆盖会有少量变化。

**离屏回读。** 关闭抖动后，复测 `d=200、330、660` 的 1280 投影和 `d=330` 的 2560 投影。两种后端的节点、候选、实例列表和计数均与 CPU 复算逐项相符。Vulkan 与 DX12 的第 1、4 帧簇 ID 和可视化 RGBA 逐像素相同，浮点深度存在微小差异。2560 投影下两者均选出 232 簇，1280 × 720 的离屏 ID 图有 101 种前景 ID、69,428 个前景像素。交换链经过放大和线性采样，不能把上屏的非黑像素数直接与离屏统计比较。

<a id="metal"></a>
### 9.5 Metal 的黑帧和缺块从哪里来

**根因在跨编码器的纹理同步。** 在 Apple M5 Pro 上，已包含 Windows Vulkan 修复的 `037108e8` 仍能复现 Metal 黑帧。固定 `1280 × 720` 投影、关闭抖动后，第 1 帧和第 2 帧都有 289 个候选，间接参数都是 `[384,142,0,0]`，但 ID 图的前景像素从 69,446 降到 0。先沿两张纹理查写入顺序。

| 纹理 | 写入和读取顺序 | 缺少同步时能观察到什么 |
| --- | --- | --- |
| `VisBuffer64` | `RasterClear` 计算写 → `HWRasterize` 颜色附件清除、写入 → `Visualization` 计算读 | 清屏值可能覆盖模型，或可视化读不到光栅化结果 |
| `VisBuffer` | `Visualization` 计算写 → `SwapChain` 片元采样 | 离屏颜色正确，上屏仍可能全黑 |

**用不同的清除值确定写入来源。** [清屏 CS](../Engine/Shader/built-in/Nanite/RasterClear.shader#L12) 写 `(0,0xffffffff)`，而[光栅化附件](../demo/nanite/HardwareRasterization.cpp#L43) 先清为 `(0,0)`。黑帧结束时中心像素仍是前者。临时把清屏 CS 的第二项换成 `0x13579bdf`，同一像素也变为 `(0,0x13579bdf)`。即使一次间接绘制没有产生任何片元，正常执行的附件清除也应留下 `(0,0)`。这就把故障定位到了两次写入的顺序。恢复同步后中心 ID 回到 `0x0318`，对应第 8 节的簇 `(2,23)`。

**为什么帧图里写对了顺序还会错？** 旧版将私有渲染目标创建为 `Untracked`。[ResourceBarrier](../Engine/Runtime/RenderCore/source/metal/MTLCommandBuffer.mm#L341) 只把 fence 操作放入待处理列表。[计算和拷贝编码器](../Engine/Runtime/RenderCore/source/metal/MTLCommandBuffer.mm#L268) 没有执行这些操作，只有[渲染编码器结束](../Engine/Runtime/RenderCore/source/metal/MTLRenderEncoder.mm#L123)时才调用 [OnEncoderEnding](../Engine/Runtime/RenderCore/source/metal/MTLCommandBuffer.mm#L416)。同一资源的操作会被合并成最后一项。这样既无法在清屏完成后及时发出信号，也无法让可视化 CS 在读之前等待光栅化完成。

**修复。** [ConfigureTextureUsage](../Engine/Runtime/RenderCore/source/metal/MTLRenderDevice.mm#L168) 保留 `Private` 存储模式，给非 memoryless 的渲染目标显式设置 [MTLHazardTrackingModeTracked](https://developer.apple.com/documentation/metal/mtlhazardtrackingmode/tracked)。这些纹理由设备直接创建并绑定在[同一条 Metal 命令队列](../Engine/Runtime/RenderCore/source/metal/MTLRenderDevice.mm#L25)上，Metal 可跟踪编码器间的读写依赖。正常渲染路径没有增加 CPU 等待、逐帧回读或额外的清屏操作。

| 关闭跟踪，第 120 帧有 90,616 个非黑像素 | 开启跟踪，第 120 帧有 280,752 个非黑像素 |
| --- | --- |
| ![关闭跟踪后只留下部分色块](figures/nanite-metal-untracked.png) | ![开启跟踪后模型完整显示](figures/nanite-metal-tracked.png) |

两张图来自同一份测试程序、同一机位，均为 `2560 × 1440` 的 Metal drawable，关闭投影抖动。只切换 ID、颜色和深度纹理的跟踪模式。每种组合抓取第 1、2、4、8、15、30、60、120、180 帧，与修复后的参考图逐像素比较 RGB。下表分母为抽查帧数，**间歇性错误的出现次数会随时序变化**。

| ID 纹理跟踪 | 颜色纹理跟踪 | 深度纹理不跟踪时完全一致 | 深度纹理跟踪时完全一致 |
| --- | --- | ---: | ---: |
| 关 | 关 | 0 / 9 | 0 / 9 |
| 关 | 开 | 0 / 9 | 0 / 9 |
| 开 | 关 | 8 / 9 | 8 / 9 |
| 开 | 开 | 9 / 9 | 9 / 9 |

只跟踪 ID 纹理时，独立的离屏回读实验连续 15 帧得到正确的 ID 和颜色覆盖，但窗口实验中第 2 帧仍全黑。因此复测需要同时覆盖计算着色器的输出和最后一次纹理采样。

<a id="mac-run"></a>
### 9.6 在 Mac 上切换后端并验证

在仓库根目录执行。以下命令按 Xcode 多配置目录编写，需要第 9.1 节的两份几何文件。已有构建目录可跳过第一行。两个启动命令分开执行，关闭前一个窗口后再运行下一个。

```bash
cmake -S . -B build -G Xcode
cmake --build build --config Release --target nanite shader_compile
export GNX_ENGINE_CONTENT_ROOT="$PWD/data_asset"
out="$GNX_ENGINE_CONTENT_ROOT/Shader/Nanite"
mkdir -p "$out"
for name in NodeAndClusterCull HWRasterize; do
  for fmt in msl_macos spirv; do
    ./build/Release/shader_compile "$PWD/Engine/Shader/built-in/Nanite/$name.shader" \
      -a -f "$fmt" -o "$out/$name.$fmt.gnxasset"
  done
done

GNX_TAA=0 GNX_RENDER_BACKEND=metal  ./build/Release/nanite
GNX_TAA=0 GNX_RENDER_BACKEND=vulkan ./build/Release/nanite
```

安装了 Vulkan SDK 和验证层后，可以指定驱动清单。下面使用本机的 MoltenVK 路径，换成同目录的 `libkosmickrisp_icd.json` 即可复测另一套驱动。实际安装位置可能不同。用 Loader 日志里的 `Using "Apple M5 Pro" with driver` 和 `Insert instance layer` 确认设备、动态库和验证层。旧版 macOS GLFW 窗口固定创建 Metal 设备，单设环境变量无法验证 Vulkan。

```bash
GNX_TAA=0 GNX_RENDER_BACKEND=vulkan \
VK_DRIVER_FILES=/usr/local/share/vulkan/icd.d/MoltenVK_icd.json \
VK_LOADER_DEBUG=driver,layer \
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation \
VK_LAYER_VALIDATE_SYNC=1 VK_LAYER_SYNCVAL_SHADER_ACCESSES_HEURISTIC=1 \
./build/Release/nanite
```

**本机回归结果。** Apple M5 Pro，原生 Metal、Vulkan 经 MoltenVK 1.4.2、Vulkan 经 KosmicKrisp 三条路径。Windows 数值来自第 9.3、9.4 节记录。这次在 Mac 上对全部 8 个着色器阶段做了 SPIR-V 校验及 DXIL 离线交叉编译，未在 Windows 设备执行 DX12。

| 检查 | 方法 | 结果 |
| --- | --- | --- |
| Vulkan 同步 | 将旧帧图与当前帧图分别接入同一套后端，开启同步验证 | 两个驱动都检出了第 9.4 节的三类旧冲突，旧帧图在 Mac 上仍能出图。修复后没有 `SYNC-HAZARD` 或 VUID 错误 |
| 遍历与图像 | [14 个机位](figures/nanite-lod.html) × 2 个投影尺寸 × 2 轮 × 3 条路径，逐帧回读 | 168 帧的节点顺序、候选、实例和参数均与 [CPU 复算](../tools/inspect_nanite.py)相符。相同场景的 ID 和量化 RGB 校验值一致 |
| 帧间复用 | 开启默认投影抖动，每条路径连续检查 64 帧。另一次关闭抖动，跑到第 240 帧才首次回读 | 连续检查未见黑帧或非法 ID。三条路径第 240 帧均有 69,428 个前景像素 |
| 最终显示 | 关闭抖动，按第 9.5 节的帧号抓取 Metal drawable 和两套 Vulkan 交换链 | 共 27 张 `2560 × 1440` 图像，RGB 逐像素一致，每张有 280,752 个非黑像素 |

离屏回读和 Metal drawable 抓取使用临时测试副本。Vulkan 上屏检查使用 Release 程序与 `VK_LAYER_LUNARG_screenshot`。另修正了 [SSBO 回读前的写入同步](../Engine/Runtime/RenderCore/source/vulkan/VulkanCommandBuffer.cpp#L958)，并在[创建管线](../Engine/Runtime/RenderCore/source/vulkan/VKGraphicsPipeline.cpp#L417)和[设置填充模式](../Engine/Runtime/RenderCore/source/vulkan/VKRenderEncoder.cpp#L854)时检查 `fillModeNonSolid`，避免在不支持线框的设备上创建或切换到线框模式。这两项分别解决回读和设备能力问题，未改变 Nanite 的 LOD 条件。

MoltenVK 1.4.2 在调试日志里仍可能提示整数附件混合和图元重启。抓到的管线参数为 `blendEnable=false`、三角形列表、动态拓扑。该版本的[附件格式检查](https://github.com/KhronosGroup/MoltenVK/blob/v1.4.2/MoltenVK/MoltenVK/GPUObjects/MVKPipeline.mm#L1814-L1837)和[动态拓扑检查](https://github.com/KhronosGroup/MoltenVK/blob/v1.4.2/MoltenVK/MoltenVK/GPUObjects/MVKPipeline.mm#L812-L826)能触发这两类驱动警告。排查时将它们与 Khronos 验证层的同步错误分开看。

<a id="limits"></a>
## 10. 如何按现象排查

### 10.1 抓帧时先检查哪一项

在图形调试器中按第 1 节的标记定位。检查内容时选择**对应事件结束处**，不要直接查看复用后的同名物理缓冲。A 和 B 的描述符分别命名为 [WorkArgs0](../demo/nanite/NaniteFrameWork.cpp#L189) 和 [WorkArgs1](../demo/nanite/NaniteFrameWork.cpp#L207)。物理缓冲可在生命周期结束后被复用，仍需核对当前绑定和偏移。

| 现象 | 首查位置 | 如何进一步判断 |
| --- | --- | --- |
| 启动失败或没有几何 | `GetProjectAssetDir()`、两个静态缓冲的长度、Shader 加载日志 | [ReadBinaryFile](../Engine/Runtime/BaseLib/source/FileUtil.cpp#L293) 读取失败会返回空数组，Demo 未在创建和命名前检查空数据、空资源或缺失阶段 |
| 第 0 轮就没有有效节点 | A 的 `+20/+24`、Batches 的 `+8192` | 清零后 A 的起点和数量应为 `(0,1)`，第 0 轮才写入节点编号 0。随后查看根槽的 `ref` 和 `MaxParentLODError` |
| 某一层之后数量异常 | 每轮输入与输出 WorkArgs、QueueState | 下一轮起点应等于本轮起点加数量。累计候选数应单调不减，末轮节点计数应为 0。若仍非零，四轮遍历截断了工作 |
| 有候选却没有实例 | `ClusterCull` 的 `WorkArg+4`、候选前几项和簇头 | 比较 `S` 和两个误差门限，核对半精度高低位、模型旋转与传给 Resize 的宽度。筛选前后的计数共用这一个地址 |
| 有实例却黑屏 | 光栅化前的间接命令、Visible 的绑定、`VisBuffer64.xy` | Vulkan 先查间接读屏障。Metal 若在光栅化后仍读到 `(0,0xffffffff)`，先查跨编码器的纹理同步。若 ID 正常，再分别查可视化输出和交换链 |
| 几何存在但分色异常 | `VisBuffer64.x` 和 `VisBuffer` | 按页、簇解码后比较。跨页同色正常。用哈希计算检验整数 ID 到 RGB 的转换 |
| 转动或移动后抖动、缩放后模糊 | `cbPerCamera` 与 `GlobalData` 的更新顺序，窗口尺寸和中间目标 | 先关闭投影抖动，固定眼点。对比实际帧缓冲尺寸、`lodScale`、中间目标宽高与最终视口 |
| 按方向键没有变化 | `USE_MANUAL_LOD_LEVEL`、实际加载的容器 | 默认值为 0。只改了源码而目录中仍有可加载的旧容器时，执行的仍可能是旧版本 |

### 10.2 换模型或放大场景前的约束

| 约束 | 源码依据与影响 |
| --- | --- |
| 固定四轮 | [建图的循环上限](../demo/nanite/NaniteFrameWork.cpp#L252)为 4，最深消费从根开始编号为 3 的节点。更深的子节点会被追加却无人读取 |
| 串行筛选 | 两个筛选 CS 都是 `numthreads(1,1,1)` 且只派发一组。当前顺序写游标不依赖原子操作，直接提高线程数会重复处理并争写 |
| 首槽与容量 | 应明确验证根编号 0、候选上限 1024、缓冲尾部容量、子引用有效性和叶段不跨页。注释中的页大小上限没有参与几何页寻址 |
| 像素 ID 的位宽 | 低 8 位保存 `clusterIndex+1`，可无歧义编码的局部编号为 0…254。255 加一后会干扰页号。当前单页最大 118 簇，未触及边界 |
| 固定绘制上限 | 每簇索引数应为 3 的倍数且不超过 384，局部索引要落在对应顶点数组内。短簇的填充槽处理见[第 7 节](#raster) |
| 固定离屏尺寸 | [构造时](../demo/nanite/NaniteFrameWork.cpp#L32)保存的宽高没有在 `Resize` 中回写。深度纹理只创建一次，两个全屏 CS 的边界也写死为 `1280 × 720`。后续窗口变化影响相机和交换链，离屏绘制仍用旧尺寸。若要动态调整，需同步更新这些量与两处边界判断 |
| 帧间状态 | [本地计时器](../demo/nanite/NaniteFrameWork.cpp#L103)首次从 0 相减且未限幅。[Windows 时钟](../Engine/Runtime/BaseLib/source/DateTime.cpp#L104)给的是绝对时间，首帧 `deltaTime` 可能很大，影响移动与资源池清理。不能把这行日志当作 GPU 耗时 |

读源码时可以沿两条路径来回验证。**看调度**，从 `RenderFrame` 的 `AddPass` 跟到具体 `Execute…Pass`，再定位同名着色器的入口。**看数据**，从 `VisBuffer64.x` 解出页号和簇号，在 Visible 中查实例号，到 Batches 中查候选序号，最后回到 BVH 叶槽与磁盘的簇头。每一步都有明确的偏移和计数，可以把问题定位到首次出现偏差的阶段。
