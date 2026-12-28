# GNXEngine 当前渲染管线说明

> 适用范围：当前仓库默认渲染路径 `RenderPath::Deferred`（`DeferredSceneRenderer`）。
> 文档基于当前源码整理，图中灰色虚线节点表示**可选 Pass**（条件不满足时直接跳过）。

## 0. 速览

- **渲染方式**：延迟渲染（Deferred Shading）+ GPU 两阶段 Hi-Z 遮挡剔除 + 屏幕空间链路 + WBOIT 半透明前向通道。
- **每帧一次 FrameGraph**：`DeferredSceneRenderer::Render` 依次声明全部 Pass，`Compile()` 自动剔除无用 Pass，`Execute()` 按声明顺序录制 GPU 命令。
- **核心顺序**：

```mermaid
flowchart LR
    A["GPU Cull Phase 1<br/>(视锥 + 上一帧 Hi-Z)"] --> B["PreDepth"] --> C["GPU Cull Phase 2<br/>(当前帧 Hi-Z 复测)"] --> D["G-Buffer BasePass"] --> E["Hi-Z / SSR tiles (可选)"] --> F["Deferred Lighting"] --> G["Skybox / Atmosphere"] --> H["SSR / MotionBlur (可选)"] --> I["Transparent WBOIT"] --> J["Present"]
    S["ShadowMap (PCSS)"] -.-> F
    O["SSAO (可选)"] -.-> F
    V["VT Feedback"] -.-> J
```

- **平台后端**：macOS/iOS → Metal；Windows/Linux/Android → Vulkan；Windows 可用 `GNX_RENDER_BACKEND=dx12` 切换 DX12。
- **Shader**：离线编译 HLSL → SPIR-V → MSL / DXIL，打包为 `.gnxasset`，运行时按后端加载。

---

## 1. 分层架构

```mermaid
flowchart TB
    subgraph APP["应用层 (Demo / GNXEditor)"]
        direction LR
        DEMO["Demo 业务<br/>PBRFrameWork · SSRFrameWork · Bistro 等"]
        IMGUI["ImGui 调试 UI<br/>(可选，默认关闭)"]
    end

    subgraph FRAME["应用框架"]
        AFW["AppFrameWork::RunLoop<br/>OnUpdate → UpdateImGuiFrame → RenderFrame"]
    end

    subgraph RS["RenderSystem"]
        direction TB
        SM["SceneManager<br/>场景图 · 相机 · 光源 · VT 管理器"]
        DSR["DeferredSceneRenderer<br/>每帧 Pass 编排"]
        FG["FrameGraph<br/>声明 / 编译剔除 / 执行"]
        SUB["子渲染器与 Pass<br/>DepthRenderer · GBufferRenderer · ShadowMapModule<br/>DeferredLightingPass · SSAOPass · HiZPass · SSRPass<br/>MotionBlurPass · PostProcessing · FXAAPass · Atmosphere<br/>FeedbackRenderer · TerrainComponent"]
    end

    subgraph RC["RenderCore — RHI 抽象层"]
        DEV["RenderDevice<br/>资源 / Pipeline / 特性查询"]
        CMD["CommandQueue → CommandBuffer<br/>RenderEncoder · ComputeEncoder · BlitEncoder"]
        BK["后端实现<br/>Metal · Vulkan · DX12"]
    end

    subgraph SUPPORT["资源与编译支撑"]
        SC["ShaderCompiler<br/>HLSL → SPIR-V → MSL / DXIL"]
        LOADER["ShaderAssetLoader<br/>按后端加载 .gnxasset 容器"]
        ASSET["AssetManager / 资源导入<br/>Mesh · Texture · IBL · VT"]
    end

    DEMO --> AFW
    AFW --> SM
    SM --> DSR
    DSR --> FG
    DSR --> SUB
    FG --> CMD
    SUB --> CMD
    CMD --> BK
    BK --> DEV
    SUB --> LOADER --> SC
    SM --> ASSET
    IMGUI --> SM
```

**依赖方向**：应用层 → RenderSystem → RenderCore(RHI) → BaseLib；Shader 编译与资产加载位于 RenderSystem 下方支撑层。

---

## 2. 单帧执行时序

```mermaid
sequenceDiagram
    autonumber
    participant App as AppFrameWork
    participant Demo as Demo RenderFrame
    participant SM as SceneManager
    participant DSR as DeferredSceneRenderer
    participant FG as FrameGraph
    participant CB as CommandBuffer
    participant GPU as GPU 与交换链

    App->>App: mRenderWindow.OnUpdate() 处理事件
    App->>App: UpdateImGuiFrame()
    App->>Demo: RenderFrame()
    Demo->>SM: Update(deltaTime)
    SM->>SM: 相机与光源更新 · 节点动画 · VT Manager Tick
    Demo->>SM: Render(nullptr)
    SM->>DSR: Render(sceneManager, mLastDeltaTime)
    DSR->>CB: graphicsQueue->CreateCommandBuffer()
    DSR->>DSR: UpdateLightGrid 生成光源表、XY 位掩码和对数深度分层
    DSR->>DSR: 收集场景物体 · 构造视锥 · 准备 UBO
    opt 场景含可用 AtmosphereComponent
        DSR->>CB: 首帧 Precompute LUT · 每帧 UpdateDynamicLuts
    end
    DSR->>FG: AddPass 依次声明所有 Pass
    FG->>FG: Compile() 引用计数剔除未使用 Pass
    DSR->>FG: Execute(executeContext, TransientResources)
    loop 每个可执行的 Pass (声明顺序)
        FG->>FG: create 瞬态资源 (池中取或新建)
        FG->>CB: preRead / preWrite 资源状态转换
        FG->>CB: 执行 Pass 回调录制 Render / Compute 命令
        FG->>FG: 资源到达最后使用者 → destroy 回池
    end
    CB->>GPU: PresentPass 回调中 PresentFrameBuffer() 上屏
```

> `SceneManager::Update` 中执行 `VirtualTextureManager::Tick()`（读取上一帧反馈 → 上传已完成的页 → 派发新请求 → 同步页表）。`SceneManager::Render` 默认走 `RenderPath::Deferred`。

---

## 3. 主渲染管线总图

```mermaid
flowchart TB
    START(["DeferredSceneRenderer::Render 开始"])

    PREP["帧预备<br/>UpdateCameraView · 创建 CommandBuffer<br/>收集静态/蒙皮/地形/DeferredGeometry/VT 物体<br/>计算 MainCamera 视锥 · 取相机 UBO"]

    CULL1["静态网格 GPU 剔除 Phase 1 · Compute<br/>(可选，GNX_GPU_CULL=0 关闭)<br/>世界 AABB 视锥剔除 + 上一帧 Hi-Z 遮挡<br/>写入 IndirectArgs.instanceCount"]

    ATMOPRE["大气预计算 / 动态 LUT 更新<br/>(可选，有 AtmosphereComponent 时)<br/>Precompute 仅首帧 · UpdateDynamicLuts 每帧"]

    TCULL["TerrainCull · Compute<br/>(可选，GPU Cull 地形且非 Mesh Shader)<br/>输出 IndirectArgs 供后续绘制"]

    subgraph G1["几何 / 深度前置"]
        DEPTH["DepthPass<br/>PreDepth · Depth32Float 全分辨率<br/>只写深度 · Reverse-Z<br/>只画 Phase 1 可见（间接绘制）"]
        SHADOW["ShadowMapPass<br/>最多 4 槽 · 方向光正交 2048 / 聚光灯透视 1024<br/>只画 castShadow 网格 (可选，默认开)"]
        CULL2["遮挡剔除 Phase 2 · Compute<br/>(可选，GNX_OCCLUSION_CULL=0 关闭)<br/>用当前帧 Hi-Z 复测 · 合并可见性"]
    end

    subgraph G2["G-Buffer 与光照"]
        BASE["BasePass · G-Buffer<br/>5 个颜色附件 + 可写深度<br/>静态不透明 GreaterEqual + 写深度<br/>镂空 Equal · 不写深度"]
        HIZ["HiZPass · Compute<br/>消费 BasePass 后的最终深度<br/>深度金字塔 或 SSR 深度范围 tiles<br/>(可选，默认开)"]
        SSAO["SSAOPass<br/>SSAO 计算 → 可选双边模糊<br/>(可选，默认开 · 默认半分辨率)"]
        LIGHT["DeferredLightingPass<br/>PBR 直接光 + IBL + PCSS + SSAO<br/>输出 HDR SceneColor (RGBA16Float)"]
    end

    subgraph G3["天空与屏幕空间效果"]
        SKY["Skybox_Pass<br/>只读深度 · 只填充远平面"]
        ATMPASS["Atmosphere_Pass / PlanetAtmosphere_Pass<br/>(可选，有大气组件时)"]
        SSR["SSRPass · Trace → Composite<br/>(可选，SetSSREnabled)"]
        MB["MotionBlurPass<br/>(可选，SetMotionBlurEnabled)"]
        TRANSP["TransparentPass · WBOIT<br/>(有半透明物体时)<br/>加权混合有序无关透明前向着色"]
        VTFB["VtFeedbackPass + VtFeedbackReadback<br/>(有 VT 物体时)<br/>降分辨率重绘 → R32Uint → staging"]
    end

    subgraph G4["呈现"]
        PRES["PresentPass<br/>PostProcess 色调映射 或 FXAA<br/>→ ImGui → 可选 CaptureTarget<br/>SetSideEffect · PresentFrameBuffer"]
    end

    START --> PREP --> CULL1 --> ATMOPRE --> TCULL --> DEPTH
    DEPTH --> SHADOW --> CULL2 --> BASE
    BASE --> HIZ --> SSAO --> LIGHT
    LIGHT --> SKY --> ATMPASS
    ATMPASS --> SSR --> MB --> TRANSP --> VTFB --> PRES

    classDef optional fill:#f5f5f5,stroke:#999,stroke-dasharray: 5 5,color:#333
    class CULL1,CULL2,ATMOPRE,TCULL,SHADOW,HIZ,SSAO,ATMPASS,SSR,MB,TRANSP,VTFB optional
```

**一句话理解每条链路**：

- `GPU Cull(Phase 1) → PreDepth → GPU Cull(Phase 2) → BasePass` 共用一份静态子网格间接命令。PreDepth 写入早期深度，Phase 2 恢复新可见命令，BasePass 补画并写回最终深度。
- `ShadowMap + Hi-Z + SSAO`：Hi-Z 在 BasePass 之后基于最终深度生成，为 SSR 提供与 `gDepth` 一致的深度范围 tiles；SSAO 为光照准备辅助数据。
- `DeferredLighting`：读 G-Buffer + 深度重建位置，算 PBR + IBL + 阴影，输出 HDR。
- `Skybox / Atmosphere`：在光照后覆盖“没有几何体”的远平面像素。
- `SSR → MotionBlur → Transparent(WBOIT) → VT Feedback`：SSR 消费大气之后的最终 SceneColor，逐级在 HDR 结果上做屏幕空间效果，再叠加半透明物体。
- `PresentPass`：色调映射（或 FXAA）→ UI → 呈现。

---

## 4. Pass 明细表

| # | Pass 名称 / 实现 | 类型 | 关键输入 | 输出 | 尺寸 / 格式 | 执行条件与开关 |
|---|------------------|------|----------|------|-------------|----------------|
| 0 | `SceneCull` Phase 1（`SceneCullingPass`） | Compute（FrameGraph 外直接录制） | 世界 AABB、视锥平面、上一帧 Hi-Z | 间接命令 `instanceCount` | 按 submesh | `GNX_GPU_CULL != 0`；在 PreDepth 前执行 |
| 1 | `TerrainCull`（`TerrainCullPass`） | Compute | patch meta、相机、视锥 | IndirectArgs（FrameGraph 瞬态缓冲） | 按地形 patch | GPU-driven 地形且非 Mesh Shader 地形 |
| 2 | `DepthPass`（`DepthRenderer`） | Graphics（仅深度） | 静态/蒙皮/地形/DeferredGeometry（Phase 1 可见） | `DepthTexture` | 全分辨率 `Depth32Float` | 始终执行（核心） |
| 3 | `ShadowMapPass`（`ShadowMapModule`） | Graphics（仅深度） | `castShadow` 网格、标记投影的方向光/聚光灯（最多 4 盏） | 槽位 0..3 的 `ShadowMap` | 方向光 2048×2048 / 聚光灯 1024×1024 `Depth32Float` | `mEnableOptionalPasses` && 有投影灯 && `GNX_DISABLE_SHADOW != 1` |
| 4 | `OcclusionHZBCull` Phase 2（`SceneCullingPass`） | Compute | Phase 1 深度、当前帧 Hi-Z（`SceneCullingPass` 自生成） | 更新间接命令（合并最终可见性） | 按 submesh | GPU 剔除 + 遮挡剔除开启且 Hi-Z 就绪 |
| 5 | `BasePass`（`GBufferRenderer`） | Graphics（MRT） | 网格 + 材质 + PreDepth 深度 | `SceneColor(RT0)`、`GBufferA/B/C/D` 与最终深度 | RT0 RGBA16Float · A R10G10B10A2 · B RGBA8 · C SRGB8_ALPHA8 · D RGBA16Float | 始终执行（核心） |
| 6 | `HiZPass` | Compute | BasePass 后的最终深度 | `Hi-Z` 纹理 | SSR 模式：`ceil(w/16)×ceil(h/16)` `RG32Float`（1 层 min/max 深度范围）；否则以 `w/2 × h/2` 为首层、逐级 2×2 降采样的 `R32Float` 深度金字塔（多 mip） | `mEnableOptionalPasses` |
| 7 | `SSAOPass_SSAO` | Graphics 全屏 | `GBufferA`、深度 | `SSAO_Result` | 默认 `(w+1)/2 × (h+1)/2` `R32Float`；`GNX_SSAO_REFERENCE=1` 时全分辨率（64 采样） | `mEnableOptionalPasses` && 深度有效 && GBufferA 有效 |
| 8 | `SSAOPass_Blur` | Graphics 全屏 | `SSAO_Result`、深度（双边模糊） | `SSAO_BlurResult` | 同 SSAO 尺寸 `R32Float` | `SSAOConfig.enableBlur`（默认开） |
| 9 | `DeferredLightingPass` | Graphics 全屏 | G-Buffer A/B/C/D、RT0(emissive)、深度、光源及分簇 SSBO、SSAO、ShadowMap、IBL×3、UBO | 新的 `SceneColor`（HDR） | 全分辨率 `RGBA16Float` | 始终执行（核心） |
| 10 | `Skybox_Pass` | Graphics | 光照结果、深度 | 原地写入当前颜色（版本重命名） | 全分辨率 HDR | 场景存在 `SkyBoxNode`（`SceneManager` 默认持有） |
| 11 | `Atmosphere_Pass` / `PlanetAtmosphere_Pass` | Graphics | 当前颜色、深度 | 原地覆盖颜色 / 新输出 | 同当前颜色 | 场景存在已初始化且 `IsReadyForRendering()` 的 `AtmosphereComponent` |
| 12 | `SSRPass_Trace` | Graphics 全屏 | SceneColor、GBufferA/B、深度、Hi-Z tiles（可选） | `SSR_Reflection` | 全分辨率 `RGBA16Float` | `mEnableOptionalPasses` && `SetSSREnabled(true)` && 深度/GBufferA 有效 |
| 13 | `SSRPass_Composite` | Graphics 全屏 | SceneColor、`SSR_Reflection`、GBufferA/B/C、深度、IBL prefiltered + BRDF LUT（可选） | SSR 合成结果 | 全分辨率 `RGBA16Float` | 同上 |
| 14 | `MotionBlurPass` | Graphics 全屏 | 当前颜色、深度、相机 UBO（含 PrevVP） | `MotionBlur_Result` | 全分辨率 `RGBA16Float` | `mEnableOptionalPasses` && `SetMotionBlurEnabled(true)` |
| 15 | `TransparentPass`（`TransparentRenderer`） | Graphics（WBOIT） | 半透明网格、不透明颜色、深度、光源、IBL/阴影（可选） | 合成后的场景色 | 全分辨率 HDR | 存在半透明（`alphaMode=BLEND`）网格 |
| 16 | `VtFeedbackPass`（`FeedbackRenderer`） | Graphics | VT 静态网格 / VT 地形、cameraUBO、feedbackUBO | 导入的 `VtFeedback`（R32Uint）与 `VtFeedbackDepth`（Depth32Float） | 降分辨率 `w/scale × h/scale`（`SceneManager::AddVTManager` 默认 `feedbackScale=16`） | 存在 VTManager 且有匹配物体 |
| 17 | `VtFeedbackReadback` | 记录回读（Blit） | `VtFeedback` | staging buffer | 同上 | 随 `VtFeedbackPass`；`SetSideEffect()` 保证不被剔除 |
| 18 | `PresentPass` | Graphics（交换链） | 最终 HDR 颜色 | 交换链图像；可选 CaptureTarget | 全分辨率 SDR | 始终执行；`SetSideEffect()` |

> 执行顺序：`FrameGraph::Execute` 按 Pass **声明顺序**遍历并跳过被剔除的 Pass；上表顺序即源码声明顺序。

---

## 5. 核心数据契约

### 5.1 G-Buffer 布局

`BasePass` 同时写入 5 个颜色附件，并以 `LOAD` 保留 `PreDepth` 深度。静态不透明管线可以更新这张深度附件。

| 附件 | FrameGraph 名称 | 格式 | 写入内容（`BasePass.shader`） | 读取方 / 语义 |
|------|-----------------|------|------------------------------|---------------|
| RT0 | `SceneColor` | `RGBA16Float` | `emissive.rgb`（无光照路径存线性图像色） | Lighting 的 `gGBufferSceneColor`；RT2.a=1 表示 unlit 直通 |
| RT1 | `GBufferA` | `R10G10B10A2` | `EncodeNormalOctahedron(normal).xyz`，a=0.3333 | Lighting/SSAO/SSR 解包八面体法线 |
| RT2 | `GBufferB` | `RGBA8` | R=metallic，G=specular(0.5)，B=perceptual roughness，A=`((10<<4)+1)/255` 材质标记；unlit 写 1.0 | Lighting/SSR 读取；B 通道为感知粗糙度，进入 GGX 前平方 |
| RT3 | `GBufferC` | `SRGB8_ALPHA8` | `baseColor.rgb`（sRGB） + A=AO | Lighting/SSR 读取反照率与 AO |
| RT4 | `GBufferD` | `RGBA16Float` | `motionVector.xy`（当前 NDC − 上一帧 NDC） | 当前已写入但尚未被后续 Pass 消费（MotionBlur 走深度重投影） |
| Depth | `DepthTexture` | `Depth32Float` | Reverse-Z 深度（近=1，远=0） | 所有后续阶段共享；只读深度测试或采样 |

数据流：

```mermaid
flowchart LR
    subgraph BP["BasePass 输出"]
        P0["RT0 SceneColor<br/>RGBA16Float<br/>emissive.rgb"]
        P1["RT1 GBufferA<br/>R10G10B10A2<br/>octahedral normal.xyz"]
        P2["RT2 GBufferB<br/>RGBA8<br/>metallic · specular · roughness · flags"]
        P3["RT3 GBufferC<br/>SRGB8_ALPHA8<br/>baseColor.rgb · AO"]
        P4["RT4 GBufferD<br/>RGBA16Float<br/>motionVector.xy"]
        PD["最终深度<br/>PreDepth + BasePass 补画"]
    end

    subgraph LP["DeferredLighting 输入"]
        L0["gGBufferSceneColor → emissive"]
        L1["gGBufferA → 法线解码"]
        L2["gGBufferB → metallic / roughness"]
        L3["gGBufferC → albedo / AO"]
        L4["gDepth → ReconstructWorldPosition"]
        L5["gSSAO · gShadowMap0..3 · IBL 三张纹理"]
    end

    P0 --> L0
    P1 --> L1
    P2 --> L2
    P3 --> L3
    PD --> L4
```

> 注意：`GBufferCommon.hlsl` 中还保留一套 4 附件的 `PackGBuffer/UnpackGBuffer` 定义，但当前 `BasePass.shader` 与 `DeferredLighting.shader` 实际使用的是上表的 5 附件布局。

### 5.2 常量缓冲（UBO）

| UBO | 结构定义 | 主要字段 | 绑定名 |
|-----|----------|----------|--------|
| `cbPerCamera` | `RenderParameter.h` | P/InvP/V/InvV/VP/InvVP、`MATRIX_PrevVP`、`MATRIX_PrevInvVP`、相机世界坐标、投影/屏幕/ZBuffer 参数、6 个视锥平面 | `cbPerCamera` |
| `cbPerObject` | `RenderParameter.h` | `MATRIX_M`、`MATRIX_M_INV`、`MATRIX_Normal`（每节点缓存 UBO） | `cbPerObject` |
| `cbLighting` | `RenderParameter.h` | `WorldSpaceLightPos`（w=0 方向光方向，w=1 点/聚光位置）、`Strength`、`LightColor`、`FalloffStart/End`、`SpotPower` | `cbLighting` |
| `cbShadow` | `RenderParameter.h` | `Slots[4]`：每槽 `LightView`、`LightProj`（Reverse-Z 正交/透视）、`ShadowMapSize`、`ShadowParams`、`ShadowFlags`（启用、投影类型、阴影权重）、`ShadowDepth`（近/远平面、深度范围倒数、单位深度纹素宽度） | `cbShadow` |
| `cbSkinned` | `GNXEngineVariables.hlsl` | `pose[120]`（GPU 蒙皮） | `cbSkinned` |
| `cbSSAOParams` | `SSAOPass.cpp` | `samples[64]`、噪声缩放、radius、bias、kernelSize | `cbSSAOParams` |
| `cbSSRParams` | `SSRPass.cpp` | `traceParams`、`fadeParams`、`hiZParams` | `cbSSRParams` |

### 5.3 深度约定：Reverse-Z

- `BuildSetting::mUseReverseZ = true`，同步到 `DepthConfig::UseReverseZ` 与 shader 宏。
- 深度范围 `[0,1]`：**近平面 = 1，远平面 = 0**；深度清除值为 `0.0`。
- 深度比较：普通几何 `CompareFunctionGreater`；天空盒/大气在远平面使用 `GreaterThanOrEqual`（等价于常规 Z 的 `LessThanOrEqual`）。
- PreDepth 以 `Greater` 写入深度。BasePass 对静态不透明子网格使用 `GreaterEqual` 并写深度，对镂空子网格使用 `Equal` 且不写深度。后续通道使用最终深度。
- 世界坐标重建：`ReconstructWorldPosition(uv, depth)` 直接用 `depth` 作为 NDC z，乘 `MATRIX_INV_VP`。

---

## 6. 各阶段详解

### 6.1 场景收集与可见性

- `DeferredSceneRenderer::CollectMeshesRecursive` 递归遍历 `SceneNode`，收集：
  - `MeshRenderer` 静态网格（含 `objectUBO`、材质、`castShadow`）
  - `SkinnedMeshRenderer` 蒙皮网格
  - `TerrainComponent` 地形
  - `DeferredGeometryProvider` 的即时绘制项（`DeferredGeometryBase` / `Unlit`）
  - 使用 `MaterialType::VirtualTexturePBR` 的物体（供 VT Feedback）
- 非透明静态网格经过 [GPU 两阶段 Hi-Z 遮挡剔除](OcclusionCulling.md)（`SceneCullingPass`）。专题文档包含流程图、深度判定示例与 Bistro 计数对照。
  - **Phase 1**（PreDepth 之前）：CPU 为每个 submesh 准备世界 AABB，Compute 用视锥 + 上一帧 Hi-Z 做剔除，结果写入间接命令的 `instanceCount`。
  - **Phase 2**（BasePass 之前）：用 Phase 1 深度生成当前帧 Hi-Z 并复测 Phase 1 被遮挡的物体，合并最终可见性。
  - 早期保留项和复测恢复项合并成最终绘制集。上一帧 Hi-Z 只用于预测。
  - `GNX_GPU_CULL=0` 关闭整体 GPU 剔除（回退全量提交）；`GNX_OCCLUSION_CULL=0` 只保留视锥剔除。
- 阴影只取出 `castShadow=true` 的静态/蒙皮网格作为投射体。

### 6.2 PreDepth（深度预通道）

- 创建全分辨率 `Depth32Float`，清除深度为 Reverse-Z 的远值 `0.0`，写入深度并 `STORE`。
- GPU 剔除开启时，只绘制 Phase 1 早期可见的静态网格（间接绘制，`instanceCount=0` 自动跳过）；蒙皮网格、DeferredGeometry、地形仍全量绘制。
- 管线变体：普通深度、Alpha Mask 深度（检测到材质 `alphaMask > 0` 时惰性创建）、蒙皮深度、地形深度、地形 Mesh Shader 深度、DeferredGeometry 深度。
- alphaMask（镂空）材质跳过遮挡判定。PreDepth 裁剪透明像素，BasePass 用 `Equal` 测试保留镂空形状。
- PreDepth 的结果用于当前帧遮挡复测，BasePass 完成补画后才得到最终深度。

### 6.3 ShadowMap 与 PCSS

```mermaid
flowchart LR
    A["ClusteredLightGrid::Build<br/>方向光优先，最多 4 盏"] --> B["正交太阳光 / 透视聚光灯"]
    B --> C["每槽独立相机 UBO 和 Depth32Float<br/>聚光灯按自身视锥剔除静态投射体"]
    C --> D["DeferredLighting 和 TransparentGeometry<br/>通过 params.w 选择阴影图"]
    D --> E["ShadowSampling.hlsl<br/>裁剪范围检查和接收面偏移"]
    E --> F["16 点搜索遮挡物<br/>无遮挡时直接返回"]
    F --> G["按平均遮挡深度估算半影<br/>16 点 PCF，按权重混合可见度"]
```

- 通过 `SceneManager::CreateLight` 创建的**第一盏方向光**默认投影，可用 `setCastShadow(false)` 关闭。聚光灯需要调用 `setCastShadow(true)`。无效方向、无效照射半径或零阴影权重的灯不占槽位。`ClusteredLightGrid::Build` 在按视深排序前分配槽位，方向光优先，同类型按声明顺序排列。`cbLightEntry.params.w` 保存槽位加一，0 表示无阴影。超出 4 个槽位的灯继续贡献直接光。
- **方向光**按不透明网格的世界包围盒构造 2048×2048 的 Reverse-Z 正交投影，中心对齐纹素。接收面按归一化深度比较。
- **聚光灯**使用 1024×1024 的 Reverse-Z 透视投影。投影与光照共用 `SpotLight::getShadowConeCos()`。外锥取轴心光强 1% 处，半角最大 70°。`SceneLights.hlsl` 在圆锥边缘平滑衰减至零，阴影图每边再留 8 个纹素。远平面取实际照射半径，近、远距离和单位深度的纹素宽度写入 `ShadowDepth`。
- 仅把开启 `castShadow` 的网格作为**投射体**。聚光灯按灯光视锥测试静态网格，保留主相机外可能投影的物体。缺少有效包围盒或存在骨骼变形时保守保留。透明混合网格只接收阴影，镂空网格按 Alpha Mask 写入深度。
- 延迟光照和半透明的**阴影采样**共享 `cbShadowSlot` 和 `ShadowSampling.hlsl`。透视偏移按接收面的世界纹素宽度换算，遮挡物深度线性化后按相似三角形求半影。搜索和过滤使用固定的单位圆盘，包含中心点，图外采样视为无遮挡。`setShadowSoftness` 只控制阴影混合权重，0 为全亮，1 为完整阴影。
- 要**对比同一灯位的阴影效果**，启动时设置 `GNX_DISABLE_SHADOW=1` 可跳过阴影图生成并保持光锥和光照参数一致。两条路径均为关闭的槽位写入 `ShadowFlags.x = 0`，绑定占位纹理以满足 Metal 校验。

### 6.4 Hi-Z

`HiZPass::AddToFrameGraph` 有两种输出模式：

```mermaid
flowchart TB
    D["BasePass 后的最终 DepthTexture"] --> Q{"SSR 开启且 GNX_SSR_HIZ != 0 ?"}
    Q -->|"是 (depthRangesForSSR)"| T["SSRHiZGeneration · Compute<br/>16×16 像素块 min/max 深度范围<br/>ceil(w/16)×ceil(h/16) RG32Float 1 层"]
    Q -->|"否"| P["HiZGeneration · Compute<br/>首层 w/2 × h/2 · 逐级 2×2 降采样金字塔<br/>R32Float 多 mip，含侧效应标记"]
    T --> S["SSR Trace 消费 gDepthRangeTiles"]
```

- 必须在 BasePass 之后构建：Phase 2 新可见物体会在 BasePass 补画并写回深度，若取 PreDepth 深度则 tile 范围与 SSR 追踪用的 `gDepth` 不一致。
- 金字塔模式每层单独 `Dispatch`，层间通过 `ResourceBarrier(ComputeShaderWrite)` 保证可见性。
- SSR 模式下 tile 模式输出被 SSR 消费，非 SSR 模式设置 `SetSideEffect()` 因此始终执行（即使没有消费者）。

### 6.5 BasePass / G-Buffer

- `mGBufferPipeline` 和 `mGBufferVTPipeline` 使用 5 个颜色附件及 `GreaterEqual + depth write`，早期和复测恢复的不透明物体使用同一套深度状态，无需第二次 PreDepth。对应的镂空管线使用 `Equal` 且不写深度。
- 材质变体：
  - `BasePass`：标准 PBR 材质（diffuse / normal / metalRough / ambient(AO) / emissive 贴图；BC5 双通道法线自动重建 Z）。
  - `vt/GBufferVTPBR`：虚拟纹理 PBR（额外绑定 pageTable / atlas / VTInfo UBO）。
  - `Terrain` / `TerrainMS`：地形专属路径（Mesh Shader 在支持时启用）。
  - `DeferredGeometryBase` / `DeferredGeometryUnlitBase`：CPU 侧即时顶点/索引的简化几何；Unlit 变体直接把贴图颜色写 RT0 并标记 RT2.a=1。
- 纹理约定：glTF metallic-roughness（metalRough.g = roughness，metalRough.b = metallic，ambient.r = AO）。
- Motion Vector：由 `MATRIX_PrevVP` 投影上一帧位置得到 NDC 差，写入 RT4。

### 6.6 SSAO

- 默认半分辨率：`(w+1)/2 × (h+1)/2`，24 采样核；`GNX_SSAO_REFERENCE=1` 时全分辨率、64 采样（对照/性能测试用）。
- 每帧生成 4×4 随机旋转噪声纹理（`RGBA32Float`），全屏 PS 以最近点采样，输出单通道 `R32Float`。
- 可选 `SSAOBlur` 双边模糊：读 SSAO 与深度，同时输出 `R32Float`。
- 输出作为 `gSSAO` 传入延迟光照（缺失时绑定 1×1 白色占位纹理）。

### 6.7 分簇延迟光照（Clustered Deferred Lighting）

每帧由 CPU 构建两张表。第一张记录每个屏幕块覆盖哪些光源，第二张记录每个深度层覆盖哪些光源。片元取两张表的交集，再计算实际距离、聚光衰减和 BRDF。相同屏幕位置上的前景与背景可以选中不同的灯。

1. `ClusteredLightGrid::Build` 把所有方向光放在 `gLights` 开头，保留场景顺序。点光和聚光以 `falloffEnd` 为影响球半径，按球心的正视深度 `d = -viewPos.z` 从近到远排列。
2. XY 默认每块 16×16 像素。用球的切线求投影边界，切点被近平面裁掉时改用球与近平面的交点。投影包含当前帧的 TAA 抖动，最右和最下方不足一块的区域也参与计算。
3. Z 从相机近平面 `n` 开始，视距每翻倍分 16 层。层号为 `floor(16 × log₂(d / n))`，第 `i` 层的起点为 `n × 2^(i/16)`。例如 `n = 0.1 m` 时，首层约厚 4.43 mm，距相机 102.4 m 处的一层约厚 4.53 m。将影响球从 `max(n, d - r)` 到 `d + r` 覆盖的所有层置位。考虑到无限远 Reverse-Z，表只分配到最远可见光源的影响边界，之后用一个空层接收更远的片元。
4. `gLightGrid` 依次存放表头、Z 层和 XY 块。每个掩码需要 `W = ceil(局部灯数 / 32)` 个 32 位字。每层额外保存起止字索引，片元只扫描这一段，对两张表逐字按位与，再用 `firstbitlow` 遍历置位的灯。各灯半径不同时，深度掩码还能排除索引区间内未覆盖该层的灯。

延迟光照从当前像素读取深度，通过 `LinearEyeDepth` 还原线性视深。半透明物体使用自身片元的视深。两条路径共用 `SceneLights.hlsl` 和同一帧的两个 SSBO。屏幕有 `T` 个块、深度有 `B` 层时，网格占用 `4 × (8 + (T + B) × W + 2 × B)` 字节。没有可见局部光源时只上传 8 个字的表头。

启动 [Bistro](../demo/bistro/README.md) 时设置 `GNX_CLUSTERED_LIGHTING=0` 可关闭剔除，逐像素遍历全部灯。对照画面时应保持相机、TAA 抖动和 SSAO 随机采样一致。在启用 `-DENABLE_TESTING=ON` 的构建目录中，可以单独验证光源排序、掩码跨字、分层边界、近平面裁剪及大规模灯光索引。

```sh
cmake --build build --config Release --target test_clustered_lighting
ctest --test-dir build -C Release -R '^test_clustered_lighting$' --output-on-failure
```

实现参考第 7 章的 [CPU 分组](https://github.com/PacktPublishing/Mastering-Graphics-Programming-With-Vulkan-2nd-Edition/blob/main/source/raptor/graphics/frame_renderer.cpp#L2316-L2664)、[片元光源遍历](https://github.com/PacktPublishing/Mastering-Graphics-Programming-With-Vulkan-2nd-Edition/blob/main/source/shaders/glsl/lighting.h#L506-L603) 和 Michal Drobot 的 [SIGGRAPH 2017 演讲第 29–33 页](https://advances.realtimerendering.com/s2017/2017_Sig_Improved_Culling_final.pptx)。这里将等距 Z 分组改为对数分层，直接按排序后的顺序上传光源，并按可见灯数动态确定掩码宽度。

#### 光照合成

- 全屏三角形绘制；输出新的 HDR `SceneColor`（`RGBA16Float`，清除后覆盖写）。
- 深度以**只读深度附件**方式传入（同时绑定为 `gDepth` 纹理用于世界坐标重建）。
- 光照模型：
  - 直接光：Cook-Torrance GGX（电介质 F0=0.04，金属 F0=baseColor，按 metallic 混合漫反射/镜面）。
  - 阴影：带阴影槽位的光源按 `L.params.w` 取对应槽位调用 PCSS（`_ShadowSlots[slot].ShadowFlags.x > 0.5`）。
  - IBL：`irradianceMap`（漫反射）、`prefilteredMap`（按 perceptual roughness 映射 mip lod）、`brdfLUT`（N·V 与 roughness 查表），统一强度 0.8，并乘 AO。
  - 环境遮蔽：SSAO 影响 IBL 漫反射项；RT3.a 的 AO 乘入 IBL。
- `unlit` 直通：检测到 `GBufferB.a > 0.99` 时直接返回 `float4(emissive, 0.0)`，alpha=0 作为 `TonemapSceneColor` 的标记（只做 gamma，不走 ACES）。
- IBL 资源由外部通过 `DeferredSceneRenderer::SetIBLTextures`（`SceneManager::SetIBLTextures` 透传）设置；未设置或缺失时绑定黑色占位纹理。

### 6.8 Skybox 与大气散射

- **Skybox**：在光照结果上以 `LOAD` 方式复用颜色附件，深度为只读附件；顶点着色器把天空盒放到远平面（Reverse-Z 时 `PosH.z = 0`），只填充深度仍为远值的像素。
- **Atmosphere**（可选，按场景内容自动启用）：
  - 首帧在同一个 CommandBuffer 上执行一次 `Precompute` 生成静态 LUT；之后每帧更新视角参数与动态 LUT（`UpdateDynamicLuts`）。
  - `PlanetAtmosphere_Pass`：场景有行星椭球或算法为 SkyAtmosphere 时使用，读当前颜色与深度，输出新的 `RGBA16Float` 纹理（`RenderPlanetAtmosphere`）。
  - `Atmosphere_Pass`：经典大气路径，原地覆盖当前颜色（`RenderSky`）。
  - 两者都依赖深度测试只填充天空区域，顺序在 Skybox 之后、SSR 之前。

### 6.9 SSR（屏幕空间反射）

```mermaid
flowchart LR
    A["Trace Pass<br/>全屏 · 输出 SSR_Reflection RGBA16Float"] --> B["Composite Pass<br/>全屏 · 输出 SSR 合成结果 RGBA16Float"]
    G["GBufferA 法线 · GBufferB 粗糙度 · Depth"] --> A
    H["Hi-Z 深度范围 tiles (可选)"] --> A
    SC["最终 SceneColor（大气之后）"] --> A
    SC --> B
    A --> B
    G --> B
    C["GBufferC albedo + AO"] --> B
    IBL["IBL prefiltered + BRDF LUT (可选)"] --> B
```

- 触发条件：`mEnableOptionalPasses` && `SetSSREnabled(true)` && 深度与 GBufferA 有效。
- Trace：视空间固定步长追踪 + 二分细化；`maxRayDistance=80`、`stepLength=0.35`、`thickness=0.4`、`maxSteps=128`、`binarySearchSteps=5`、`maxRoughness=0.8`（高于此粗糙度跳过）。
- Hi-Z 加速：使用 `SSRHiZGeneration` 生成的 16×16 tile min/max 深度范围跳过无命中步进；`GNX_SSR_HIZ=0` 关闭加速（退化为直接采样深度）。
- Composite：跳过 unlit 表面并透传 SceneColor.alpha 标记。场景启用 IBL 时，按与 `ComputeIBL` 相同的 BRDF 权重复算镜面 IBL，用 SSR 命中结果按置信度**替换**镜面 IBL（`scene + (ssrSpecular - iblSpecular) * mixWeight`），避免反射能量双计；未启用 IBL 时沿用加性近似。`mixWeight` 直接使用 Trace 输出的 confidence（已含 edge/distance/angle/roughness fade）与强度系数。

### 6.10 Motion Blur

- 默认关闭，需 `DeferredSceneRenderer::SetMotionBlurEnabled(true)`。
- 全屏 PS：读取深度，用 `MATRIX_INV_VP` 重建世界坐标，再用 `MATRIX_PrevVP` 投影得到上一帧屏幕位置，速度 = 当前 NDC − 上一帧 NDC。
- 沿速度方向 16 次采样，最大屏幕速度限制 `0.05`；输出 `RGBA16Float`。
- 当前不使用 `GBufferD` 中的运动矢量纹理。

### 6.11 半透明（WBOIT 前向）

- 半透明物体（材质 `alphaMode=BLEND`）不进入 G-Buffer/PreDepth，延迟管线结束后由 `TransparentRenderer` 单独前向渲染，叠加到不透明结果上。
- 算法：加权混合有序无关透明（McGuire & Bavoil 2013）：`TransparentGeometry`（累积 accum + 揭示 revealage）与 `TransparentComposite`（合成）两个 Pass。
- 透射材质通过 `Material::SetTransmission` 设置折射率与 RGB 吸收系数。折射率大于 1 时，菲涅耳反射决定表面遮挡比例。第二个渲染目标的 A 通道保留透过率连乘，RGB 累加光学厚度 `τ`，合成时用 `exp(-τ)` 衰减背景。闭合网格按正反面距离差计算光程，开放薄片可指定 `sheetThickness`。
- 仅当材质启用 `refractionDistance` 时，额外的 RG16F 目标累加折射方向在屏幕上的 UV 偏移。合成阶段用偏移采样不透明背景，无法还原多层介质之间的连续折射。
- 前向 PBR：Cook-Torrance GGX 直接光 + 可选 IBL + 可选多槽位阴影，与延迟光照同一套 BRDF。
- 深度：只读不透明深度（不写深度），保证半透明物体只绘制在不透明表面之前。
- 触发条件：场景收集到半透明网格（`CollectMeshesRecursive` 按 `material->IsTransparent()` 分流到 `transparentItems`）。

### 6.12 虚拟纹理（VT）反馈闭环

参见[虚拟纹理的寻址、反馈与地形细分](VirtualTexture.md)。下图描述颜色页的跨帧调度。地形高度页由 CPU 四叉树请求，独立于颜色反馈。

```mermaid
sequenceDiagram
    participant SM as SceneManager
    participant VTM as VirtualTextureManager
    participant RS as DeferredSceneRenderer / FrameGraph
    participant GPU as GPU

    Note over SM,VTM: 帧 N · SceneManager::Update
    SM->>VTM: Tick()
    VTM->>VTM: ReadbackAndDecode 读取帧 N-1 feedback
    VTM->>VTM: ProcessCompletedLoads 上传已完成的页
    VTM->>VTM: DispatchLoadRequests 按覆盖量派发新请求
    VTM->>VTM: PageTable.SyncToGPU()

    Note over RS,GPU: 帧 N · SceneManager::Render
    RS->>GPU: BasePass 查页表，目标页缺失时回退到粗页
    RS->>GPU: VtFeedbackPass 降分辨率重绘 VT 物体
    GPU->>GPU: PS 输出 R32Uint 编码页请求
    RS->>GPU: VtFeedbackReadback (Blit CopyTextureToBuffer → staging)

    Note over SM,VTM: 帧 N+1 · 解码帧 N 首次反馈的缺页，若入选则发起加载
    Note over SM,VTM: 帧 N+2 或更晚 · 任务就绪且有预算时上传并同步页表
```

- 反馈目标为外部创建的 `R32Uint` 纹理 + 深度纹理，通过 `FrameGraph::Import` 引入；分辨率 = 视口尺寸 / `feedbackScale`（`SceneManager::AddVTManager` 默认 16）。
- Feedback 像素编码：bit31 有效标记、bit0-4 mipLevel、bit5-12 pageX、bit13-20 pageY。
- 只有 `VirtualTexturePBR` 材质的网格以及设置了颜色 VT 的地形参与反馈重绘。
- VT 页表纹理 `R32Uint` 作为 `pageTable` 绑定到 BasePass/地形材质，atlas 为 `SRGB8_ALPHA8`。

### 6.13 Present 与后处理

```mermaid
flowchart LR
    IN["最终 HDR SceneColor"] --> Q{"mEnableFXAA && FXAAPass 已初始化 ?"}
    Q -->|"是"| FXAA["FXAAPass<br/>采样 HDR · 内做 ACES 色调映射 + Gamma<br/>再做 FXAA · 输出 SDR"]
    Q -->|"否"| TM["PostProcessing / PostProcessShader<br/>TonemapSceneColor<br/>ACESFilm + Gamma；unlit(alpha<0.5) 只 Gamma"]
    FXAA --> UI["ImGuiRenderer::Render (若启用)<br/>同一 RenderEncoder"]
    TM --> UI
    UI --> CAP{"存在 CaptureTarget ?"}
    CAP -->|"是"| CAPPASS["另开 RenderPass 渲染到 CaptureTarget<br/>同样后处理 + UI · 之后转 TransferSrc"]
    CAP -->|"否"| P["PresentFrameBuffer()"]
    CAPPASS --> P
```

- `PresentPass` 使用交换链默认 `RenderEncoder`（`CreateDefaultRenderEncoder`），并在回调中调用 `commandBuffer->PresentFrameBuffer()`。
- FXAA 与默认色调映射互斥：FXAA 内部先调用 `TonemapSceneColor` 再执行 FXAA。
- `CaptureTarget` 用于确定性截图：同一帧 HDR 源再走一遍相同后处理渲染到指定 SDR 目标（供 `SceneManager::SetFrameCaptureTarget` 使用）。
- ImGui 默认关闭；`AppFrameWork::SetImGuiEnabled(true)` → `SceneManager::SetImGuiEnabled(true)` 后按需创建，`PeekImGuiRenderer()` 非空时在 PresentPass 绘制。

---

## 7. FrameGraph 工作机制

```mermaid
flowchart LR
    subgraph BUILD["Build 阶段 (每帧 · CPU)"]
        B1["AddPass(name, setup, exec)"] --> B2["setup: builder.Create / Read / Write<br/>Write 已有资源时克隆新版本句柄"]
        B2 --> B3["exec 回调被保存，不执行"]
    end
    subgraph COMPILE["Compile 阶段"]
        C1["refCount: Pass=writes 数<br/>资源被 Read 时 +1"] --> C2["从未被引用资源入栈<br/>递归剔除无副作用的生产者 Pass"]
        C2 --> C3["计算每个资源的 producer / 最后使用者"]
    end
    subgraph EXEC["Execute 阶段 (按声明顺序)"]
        E1["create: 从 TransientResources 池取或新建"] --> E2["preRead / preWrite<br/>→ CommandBuffer::ResourceBarrier"]
        E2 --> E3["调用 exec 录制 Render / Compute 命令"]
        E3 --> E4["资源到达最后使用者 → destroy 回池"]
    end
    B3 --> C1
    C3 --> E1
```

要点：

- **类型安全**：`AddPass<Data>` 的 `setup` / `exec` 参数签名经 `static_assert` 检查；`Create/Read/Write` 受 C++20 `Virtualizable` 概念约束（`Desc`、`create`、`destroy`）；`FrameGraphPassResources::Get<T>` 恢复类型。
- **版本化句柄**：对已有资源 `builder.Write` 会克隆版本（新句柄），读取过期版本会在 Debug 断言失败，从而强制 Pass 顺序。
- **剔除**：无副作用且没有任何资源被引用的 Pass 会被跳过（`canExecute() = refCount > 0 || hasSideEffect`）。
- **资源生命周期**：瞬态资源在首次创建的 Pass 开始前 `create`（池中获取/新建），在最后一个读取或写入它的 Pass 结束后 `destroy`（释放回池）。
- **资源池**：`TransientResources` 按 `Desc`（含名称、尺寸、格式等）字节哈希分池；同池资源跨帧复用。池提供了 `Update(deltaTime)` 心跳清理接口（空闲超过 1 秒由 `HeartBeat` 释放），但当前 `DeferredSceneRenderer` 路径未调用它（仅 `demo/nanite/NaniteFrameWork.cpp` 调用）。
- **状态转换**：Pass 声明的 `ResourceAccessType`（`ShaderRead`、`ColorAttachment`、`DepthStencilReadOnly`、`ComputeShaderWrite` 等）在 `preRead/preWrite` 中转为 `commandBuffer->ResourceBarrier(...)`，由 RHI 后端自动处理 Vulkan layout / Metal / DX12 barrier。
- **Debug**：`frameGraph << std::cout` 可导出 Graphviz 文本；每个 Pass 内使用 `SCOPED_DEBUGMARKER_EVENT` 打 GPU 调试标记。
- 当前执行器为单线程顺序录制，`EnableAsyncCompute` 字段存在但尚未参与调度。

---

## 8. RHI 抽象层与后端

```mermaid
flowchart TB
    API["RenderSystem / Pass 代码"]
    API --> RD["RenderDevice 抽象接口<br/>CreateBuffer / Texture / Sampler<br/>CreateGraphicsPipeline / ComputePipeline<br/>CreateGraphicsShader / CreateMeshGraphicsShader"]
    RD --> MTL["MTLRenderDevice<br/>macOS · iOS"]
    RD --> VK["VKRenderDevice<br/>Windows · Linux · Android"]
    RD --> DX["DX12RenderDevice<br/>Windows · GNX_RENDER_BACKEND=dx12"]

    RD --> Q["CommandQueue<br/>Graphics / Compute / Transfer"]
    Q --> CB["CommandBuffer"]
    CB --> RE["RenderEncoder<br/>RenderPass 附件 + PSO + VB/IB/UBO/Texture + Draw"]
    CB --> CE["ComputeEncoder<br/>ComputePipeline + SSBO/StorageTexture + Dispatch"]
    CB --> BE["BlitEncoder<br/>Texture ↔ Buffer 拷贝 / Readback"]
    CB --> P["PresentFrameBuffer()"]
    RD --> FT["RenderDeviceFeatures<br/>Limits / Shader / Resource / Sync / Advanced"]
```

关键接口与语义：

| 概念 | 头文件 | 说明 |
|------|--------|------|
| `RenderDevice` | `RenderCore/include/RenderDevice.h` | 创建 Buffer / Texture2D/3D/Cube/2DArray / Sampler / UniformBuffer / GraphicsPipeline / ComputePipeline / Shader；查询特性与队列 |
| `CommandBuffer` | `RenderCore/include/CommandBuffer.h` | 创建 Render/Compute/Blit Encoder；`PresentFrameBuffer`；`ResourceBarrier` |
| `RenderPass` | `RenderCore/include/RenderPass.h` | 颜色/深度/模板附件、`loadOp/storeOp`、`readOnly` 深度附件、`renderRegion` |
| `GraphicsPipeline` | `RenderCore/include/GraphicsPipeline.h` | `AttachGraphicsShader` / `AttachTaskShader` / `AttachMeshShader`（Mesh Pipeline） |
| `RenderDeviceType` | `RenderCore/include/RenderDefine.h` | `METAL` / `VULKAN` / `DX12` |
| 访问类型 | `RenderCore/include/RenderDefine.h` | `ResourceAccessType`：`ShaderRead`、`ColorAttachment`、`DepthStencilReadOnly`、`ComputeShaderWrite`、`TransferSrc` 等 |

- 平台选择：`GLFWRenderWindow` 在 macOS 选 Metal，在 Windows/Linux 选 Vulkan（Windows 可用 `GNX_RENDER_BACKEND=dx12` 覆盖）；SDL 路径在 iOS/macOS 用 Metal、Android 用 Vulkan。
- 后端目录：
  - `RenderCore/source/metal/`：`MTLRenderDevice`、`MTLCommandBuffer`、`MTLRenderEncoder`、`MTLComputeEncoder`、`MTLGraphicsPipeline` 等（`.mm`）
  - `RenderCore/source/vulkan/`：`VKRenderDevice`、`VulkanCommandBuffer`、`VKRenderEncoder`、`VKComputePipeline`、`VulkanRenderPass`、`VulkanSwapChain` 等
  - `RenderCore/source/dx12/`：`DX12RenderDevice`、`DX12CommandBuffer`、`DX12RenderEncoder`、`DX12Pipeline`、`DX12SwapChain` 等
- 帧提交模型：每帧从 `GetCommandQueue(QueueType::Graphics, 0)` 创建 `CommandBuffer`，所有 Pass 在同一命令缓冲内通过不同 Encoder 录制，`PresentPass` 内调用 `PresentFrameBuffer()` 提交并呈现。
- 特性查询：`GetFeatures().SupportsMeshPipeline()` 决定是否创建地形 Mesh Shader 管线（`TerrainMS` / `TerrainMSDepth`）。

---

## 9. Shader 编译与加载管线

```mermaid
flowchart LR
    SRC[".shader 源文件<br/>Engine/Shader/built-in 下的 HLSL"] --> DXC["DXC<br/>HLSL → SPIR-V"]
    DXC --> PATCH["SPIR-V 修补<br/>Mesh Shader payload / HLSL 布局兼容"]
    PATCH --> SPV["SPIR-V 二进制"]
    SPV --> REFL["SPIRV-Reflect / SPIRV-Cross 反射<br/>UBO · PushConstant · 资源绑定 · 顶点布局"]
    PATCH --> CROSS["SPIRV-Cross 转换"]
    CROSS --> MSL["MSL 文本<br/>msl_macos / msl_ios"]
    CROSS --> HLSL["中间 HLSL"]
    HLSL --> DXC2["DXC<br/>HLSL → DXIL"]
    MSL --> PACK[".gnxasset 容器<br/>{name}.{format}.gnxasset<br/>含各 stage 数据 + 反射元数据"]
    SPV --> PACK
    DXC2 --> PACK
    REFL --> PACK
    PACK --> LOAD["运行时 ShaderAssetLoader<br/>按 RenderDeviceType 选格式"]
    LOAD --> CREATE["RenderDevice::CreateGraphicsShader<br/>CreateComputePipeline / CreateMeshGraphicsShader"]
```

- 离线工具：`tool/shader_compile/main.cpp`，批处理脚本 `tools/compile_shaders.ps1` / `tools/compile_shaders.sh`；输出到 `data_asset/Shader/{name}.{format}.gnxasset`。
- 格式后缀：`spirv`、`msl_macos`、`msl_ios`、`dxil`、`glsl`。
- 运行时格式选择（`ShaderAssetLoader.cpp`）：Metal → `msl_macos` / `msl_ios`；DX12 → `dxil`；Vulkan → `spirv`。
- 兜底：桌面端找不到预编译容器时回退为运行时编译（DXC）；移动端（iOS/Android）不做运行时编译，缺失即返回空。
- 入口函数命名统一为 `VS` / `PS` / `CS` / `TS` / `MS`；`ShaderStageData` 携带 `pushConstants`、`resources`、`inputs`、顶点描述与 threadgroup 大小，供各后端构建 Pipeline Layout / 绑定映射。
- 资源按**名字**绑定：例如 `SetFragmentUniformBuffer("cbPerCamera", ...)`、`SetFragmentTextureAndSampler("gGBufferA", ...)`、`SetVertexBuffer(...)`；编译期反射负责生成对应描述符布局。

---

## 10. 开关与环境变量

| 能力 | 默认 | 开启 / 关闭方式 | 备注 |
|------|------|-----------------|------|
| 延迟渲染核心链路 | 开 | 固定（`SceneManager` 默认 `RenderPath::Deferred`） | PreDepth / BasePass / Lighting / Present |
| 分簇光照 | 开 | `GNX_CLUSTERED_LIGHTING=0` 关闭 | 延迟光照和半透明都改为遍历全部光源，便于对照 |
| 可选 Pass 总开关 | 开 | `SceneManager::SetDeferredOptionalPassesEnabled(bool)` | 关闭后跳过 ShadowMap / Hi-Z / SSAO / SSR / MotionBlur 等可选 Pass |
| 阴影 ShadowMap + PCSS | 开 | 环境变量 `GNX_DISABLE_SHADOW=1` 关闭 | 受可选 Pass 总开关控制；方向光 + 聚光灯，最多 4 槽 |
| SSAO | 开（随可选 Pass） | 无单独开关；关闭可选 Pass 即关闭 | 默认半分辨率 24 采样；`GNX_SSAO_REFERENCE=1` 全分辨率 64 采样 |
| Hi-Z | 开（随可选 Pass） | SSR 加速可用 `GNX_SSR_HIZ=0` 关闭 | 关闭后 SSR 直接采样深度，不做 tile 深度范围加速 |
| SSR | 关 | `SceneManager::SetSSREnabled(true)` / `DeferredSceneRenderer::SetSSREnabled(true)` | 需可选 Pass 与深度/GBufferA 有效 |
| Motion Blur | 关 | `DeferredSceneRenderer::SetMotionBlurEnabled(true)` | 未在 `SceneManager` 暴露透传接口 |
| FXAA | 关 | `SceneManager::SetFXAAEnabled(true)` | 开启后取代默认色调映射后处理 |
| IBL | 关（无纹理时） | `SceneManager::SetIBLTextures(irradiance, prefiltered, brdfLUT)` | 三张纹理均需提供；缺失时绑定黑色占位 |
| ImGui UI | 关 | `AppFrameWork::SetImGuiEnabled(true)` | 在 Present 后处理之后画到同一 RenderEncoder |
| 虚拟纹理 Feedback | 随场景自动 | `SceneManager::AddVTManager(...)` 并存在 VT 材质/地形 | 默认 `feedbackScale=16` |
| 大气散射 | 随场景自动 | 场景含已初始化并 ready 的 `AtmosphereComponent` | 首帧 LUT 预计算 |
| 静态网格 GPU 剔除 | 开 | `GNX_GPU_CULL=0` 整体关闭 | 两阶段 Hi-Z 遮挡剔除（视锥 + 上一帧/当前帧 Hi-Z）；`GNX_OCCLUSION_CULL=0` 只保留视锥剔除 |
| 地形 GPU Culling | 随地形配置自动 | `TerrainComponent::DispatchCullViaFrameGraph`（非 Mesh Shader 且启用 GPU Culling） | Mesh Shader 地形由 TS 内部剔除 |
| 截图 CaptureTarget | 关 | `SceneManager::SetFrameCaptureTarget(target)` | PresentPass 额外渲染一份后处理结果到目标纹理 |
| 网格脱帧/Backend 切换 | Vulkan（Windows/Linux），Metal（macOS/iOS） | Windows：`GNX_RENDER_BACKEND=dx12` | 见 `GLFWRenderWindow.cpp` |

---

## 11. 当前实现边界与注意事项

1. **仅延迟路径完整可用**：`SceneManager::Render` 的 `RenderPath::Deferred` 是默认且实际使用的路径；另一分支保留旧的递归前向渲染逻辑，但未接入 G-Buffer/后处理链。
2. **半透明通道已接入**：半透明（`alphaMode=BLEND`）物体在延迟管线之后通过 `TransparentRenderer` 的 WBOIT（加权混合有序无关透明）前向渲染，支持 IBL 与阴影；玻璃/水/酒等材质已能正确显示。
3. **分簇光照的开销** 随可见灯数、屏幕块数和深度层数增长。XY 掩码超过 32 MiB 时，分块边长逐次翻倍，保留所有光源。大量影响球同时覆盖同一片元时，仍需逐灯计算。更新引擎时需同步重新编译 `DeferredLighting` 和 `TransparentGeometry`，桌面端构建 `bistro` 目标即可生成对应资源。
4. **阴影限制**：最多 4 个投影槽位（方向光优先、聚光灯其次，仅 `castShadow=true` 的灯）；方向光用固定世界 AABB 正交 2048×2048，聚光灯用透视 1024×1024；点光源与立方体阴影暂不支持。
5. **SSAO 无独立开关**：目前只受 `mEnableOptionalPasses` 总开关控制；默认半分辨率，需要全分辨率时设置 `GNX_SSAO_REFERENCE=1`（64 采样，开销明显更高）。
6. **Hi-Z 全金字塔始终有侧效应**：在 BasePass 之后基于最终深度构建；关闭 SSR 时仍会构建 R32Float 全金字塔，开启 SSR（默认 Hi-Z 加速）时改为输出 16×16 tile 深度范围供 SSR 使用。
7. **Motion Blur 数据来源**：使用深度重建 + `MATRIX_PrevVP` 计算速度，不读取 `GBufferD` 的运动矢量；配置项未通过 `SceneManager` 暴露。
8. **未消费的 G-Buffer 通道**：`GBufferB.g` 固定写入 0.5；`GBufferD`（运动矢量）当前写入但无人读取。
9. **FrameGraph 顺序执行**：Pass 按声明顺序执行，无自动拓扑重排与异步计算队列调度；`PassNode` 的 `mEnableAsyncCompute` 尚未接入执行器。
10. **VT Feedback 读回会等待**：`VirtualTextureFeedback::ReadbackAndDecode` 在下一帧 `Tick()` 中等待 `mPendingCommandBuffer` 完成再 Map staging buffer，存在跨帧同步；页请求在帧 N 记录，帧 N+1 才解码加载。
11. **FXAA 路径与默认色调映射互斥**：开启 FXAA 时 `ApplyPostProcess` 直接走 `FXAAPass`，不执行 `PostProcessing`；FXAA 内部先做 `TonemapSceneColor`。
12. **空降级占位资源**：延迟光照的 SSAO / ShadowMap / IBL 纹理槽位必须始终绑定；功能关闭时绑定 1×1 或 1×1×1 黑色/白色占位资源以满足 Metal 绑定校验。
13. **静态网格 GPU 两阶段 Hi-Z 遮挡剔除**：静态网格由 `SceneCullingPass` 做视锥 + 上一帧/当前帧 Hi-Z 遮挡剔除（Phase 1/2），蒙皮网格与 DeferredGeometry 仍全量提交；可用 `GNX_GPU_CULL=0`（整体关闭）、`GNX_OCCLUSION_CULL=0`（仅保留视锥剔除）切换。

---

## 12. 关键代码索引

| 模块 | 路径 |
|------|------|
| 应用主循环 | `Engine/Runtime/GNXEngine/source/AppFrameWork.cpp` |
| 场景管理与渲染入口 | `Engine/Runtime/RenderSystem/source/SceneManager.cpp` |
| 延迟渲染器（Pass 编排） | `Engine/Runtime/RenderSystem/source/DeferredSceneRenderer.cpp` |
| FrameGraph | `Engine/Runtime/RenderSystem/include/FrameGraph/FrameGraph.h`、`source/FrameGraph/FrameGraph.cpp` |
| 瞬态资源池 | `Engine/Runtime/RenderSystem/source/FrameGraph/TransientResources.cpp` |
| 深度预通道 | `Engine/Runtime/RenderSystem/source/DepthRenderer.cpp` |
| G-Buffer 渲染器 | `Engine/Runtime/RenderSystem/source/GBufferRenderer.cpp` |
| 阴影模块 | `Engine/Runtime/RenderSystem/source/ShadowMapModule.cpp` |
| 延迟光照 | `Engine/Runtime/RenderSystem/source/DeferredLightingPass.cpp` |
| 多光源分簇 | `Engine/Runtime/RenderSystem/source/ClusteredLightGrid.cpp`、`Engine/Shader/built-in/SceneLights.hlsl` |
| SSAO | `Engine/Runtime/RenderSystem/source/SSAOPass.cpp` |
| Hi-Z | `Engine/Runtime/RenderSystem/source/HiZPass.cpp` |
| SSR | `Engine/Runtime/RenderSystem/source/SSRPass.cpp` |
| Motion Blur | `Engine/Runtime/RenderSystem/source/MotionBlurPass.cpp` |
| FXAA / 后处理 | `Engine/Runtime/RenderSystem/source/PostProcess/FXAAPass.cpp`、`include/PostProcess/PostProcessing.cpp` |
| 大气散射 | `Engine/Runtime/RenderSystem/include/Atmosphere/AtmosphereComponent.cpp`、`AtmosphereRenderer.cpp` |
| VT 反馈 | `Engine/Runtime/RenderSystem/source/VirtualTexture/FeedbackRenderer.cpp`、`VirtualTextureManager.cpp`、`VirtualTextureFeedback.cpp` |
| 静态网格 GPU 剔除 | `Engine/Runtime/RenderSystem/source/SceneCullingPass.cpp`、`include/SceneCullingPass.h` |
| 半透明（WBOIT） | `Engine/Runtime/RenderSystem/source/TransparentRenderer.cpp` |
| 地形 GPU Culling | `Engine/Runtime/RenderSystem/source/terrain/TerrainCullPass.cpp`、`TerrainComponent.cpp` |
| RHI 接口 | `Engine/Runtime/RenderCore/include/RenderDevice.h`、`CommandBuffer.h`、`RenderPass.h`、`GraphicsPipeline.h` |
| RHI 后端 | `Engine/Runtime/RenderCore/source/metal/`、`source/vulkan/`、`source/dx12/` |
| Shader 编译器 | `Engine/Runtime/ShaderCompiler/source/ShaderCompiler.cpp` |
| Shader 资产加载 | `Engine/Runtime/RenderSystem/source/ShaderAssetLoader.cpp` |
| Shader 源码 | `Engine/Shader/built-in/BasePass.shader`、`DeferredLighting.shader`、`GBufferCommon.hlsl`、`ToneMapping.hlsl`、`FXAA.shader`、`Skybox.shader`、`SSRTrace.shader`、`SSRComposite.shader`、`SSRHiZGeneration.shader`、`MotionBlur.shader`、`SSAO.shader`、`SSAOBlur.shader`、`HiZGeneration.shader`、`Atmosphere/*`、`terrain/*` |

---

## 附：相关文档

- [FrameGraph_Deep_Dive.md](FrameGraph_Deep_Dive.md) — FrameGraph 设计思想与实现细节
- [CrossPlatformShaderPackagingDesign.md](CrossPlatformShaderPackagingDesign.md) — Shader 打包与跨平台设计
- [MeshShaderCompatiblePackagingDesign.md](MeshShaderCompatiblePackagingDesign.md) — Mesh Shader 打包兼容
- [ImGuiIntegrationDesign.md](ImGuiIntegrationDesign.md) — ImGui 渲染集成
- [QuadtreeTerrainArchitecture.md](QuadtreeTerrainArchitecture.md) — 四叉树地形架构
- [HDR_EnvMap_Conversion.md](HDR_EnvMap_Conversion.md) — HDR 环境贴图转换
