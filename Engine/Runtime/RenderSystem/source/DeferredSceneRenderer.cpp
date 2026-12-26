//
//  DeferredSceneRenderer.cpp
//  GNXEngine
//
//  延迟渲染场景渲染器实现
//

#include "DeferredSceneRenderer.h"
#include "SceneManager.h"
#include "SceneNode.h"
#include "mesh/MeshRenderer.h"
#include "skinnedMesh/SkinnedMeshRenderer.h"
#include "terrain/TerrainComponent.h"
#include "SkyBoxNode.h"
#include "RenderParameter.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "FrameGraph/FrameGraphExecuteContext.h"
#include "BuildSetting.h"
#include <algorithm>
#include <cstring>
#include <functional>
#include <cstdlib>
#include <limits>
#include <tracy/Tracy.hpp>

NS_RENDERSYSTEM_BEGIN

namespace
{
bool UseSSRHiZ()
{
    static const bool enabled = [] {
        const char* value = std::getenv("GNX_SSR_HIZ");
        return !value || value[0] != '0';
    }();
    return enabled;
}
}

DeferredSceneRenderer::DeferredSceneRenderer()
    : SceneRenderer()
{
    mGBufferRenderer = std::make_shared<GBufferRenderer>();
    mDepthRender = std::make_unique<DepthRenderer>(GetRenderDevice().get());
    mDeferredLightingPass = std::make_shared<DeferredLightingPass>();
    mTransparentRenderer = std::make_shared<TransparentRenderer>();
    mHiZPass = std::make_shared<HiZPass>();
    mSSAOPass = std::make_shared<SSAOPass>();
    mSSRPass = std::make_shared<SSRPass>();
    mMotionBlurPass = std::make_shared<MotionBlurPass>();
    mFXAAPass = std::make_shared<FXAAPass>();
    mTaaPass = std::make_shared<TaaPass>();
    mShadowMapModule = std::make_unique<ShadowMapModule>(GetRenderDevice().get());
    
    mPostProcessing = new PostProcessing(GetRenderDevice());
    
    mFeedbackRender = std::make_unique<FeedbackRenderer>(GetRenderDevice());
    mFeedbackRender->Initialize();

    mSceneCullingPass = std::make_shared<SceneCullingPass>();
    mSceneCullingPass->Initialize();

    // 环境变量开关：GNX_GPU_CULL=0 关闭 GPU 剔除（回退原路径，便于 A/B 对比）
    const char* gpuCull = std::getenv("GNX_GPU_CULL");
    mEnableGPUCulling = !gpuCull || gpuCull[0] != '0';
    // 环境变量开关：GNX_OCCLUSION_CULL=0 关闭两阶段 Hi-Z 遮挡剔除（保留视锥剔除）
    const char* occlusionCull = std::getenv("GNX_OCCLUSION_CULL");
    mEnableOcclusionCulling = !occlusionCull || occlusionCull[0] != '0';
    // 环境变量开关：GNX_FXAA=1 开启 FXAA（可与 TAA 并存，用于对比/自动化验证）
    const char* fxaa = std::getenv("GNX_FXAA");
    mEnableFXAA = fxaa && fxaa[0] != '0';
}

DeferredSceneRenderer::~DeferredSceneRenderer()
{
    delete mPostProcessing;
    mPostProcessing = nullptr;
}

void DeferredSceneRenderer::SetGBufferConfig(const GBufferRenderer::GBufferConfig& config)
{
    mGBufferRenderer->SetConfig(config);
}

void DeferredSceneRenderer::SetIBLTextures(RCTexturePtr irradianceMap,
                                           RCTexturePtr prefilteredMap,
                                           RCTexturePtr brdfLUT)
{
    mIBLIrradianceMap = irradianceMap;
    mIBLPrefilteredMap = prefilteredMap;
    mIBLBRDFLUT = brdfLUT;
}

void DeferredSceneRenderer::SetMotionBlurEnabled(bool enabled)
{
    mEnableMotionBlur = enabled;
}

bool DeferredSceneRenderer::IsMotionBlurEnabled() const
{
    return mEnableMotionBlur;
}

void DeferredSceneRenderer::SetSSREnabled(bool enabled)
{
    mEnableSSR = enabled;
}

bool DeferredSceneRenderer::IsSSREnabled() const
{
    return mEnableSSR;
}

void DeferredSceneRenderer::SetFXAAEnabled(bool enabled)
{
    mEnableFXAA = enabled;
}

bool DeferredSceneRenderer::IsFXAAEnabled() const
{
    return mEnableFXAA;
}

void DeferredSceneRenderer::SetTAAEnabled(bool enabled)
{
    if (mEnableTAA != enabled && mTaaPass)
    {
        // 重新开启时丢弃旧历史，避免镜头切换/帧间隔导致拖影
        mTaaPass->ResetHistory();
    }
    mEnableTAA = enabled;
}

bool DeferredSceneRenderer::IsTAAEnabled() const
{
    return mEnableTAA;
}

const GBufferRenderer::GBufferConfig& DeferredSceneRenderer::GetGBufferConfig() const
{
    return mGBufferRenderer->GetConfig();
}

void DeferredSceneRenderer::Render(SceneManager *sceneManager, float deltaTime)
{
    ZoneScopedN("DeferredSceneRenderer::Render");

    if (!sceneManager)
    {
        return;
    }
    
    // Metal 在 Present 才取 drawable。复用这一帧的光源表和剔除缓冲前先确认 GPU 已读完。
    auto& frame = mLightFrames[mLightFrame];
    if (frame.inFlight)
    {
        frame.inFlight->WaitUntilCompleted();
        frame.inFlight.reset();
    }
    UpdateCameraView(sceneManager);

    CommandQueuePtr graphicsQueue = RenderCore::GetRenderDevice()->GetCommandQueue(QueueType::Graphics, 0);
    CommandBufferPtr commandBuffer = graphicsQueue->CreateCommandBuffer();
    if (!commandBuffer)
    {
        return;
    }
    CameraPtr camera = sceneManager->GetCamera("MainCamera");
    if (!UpdateLightGrid(*sceneManager, camera))
    {
        LOG_ERROR("Failed to upload scene lights");
        if (auto encoder = commandBuffer->CreateDefaultRenderEncoder())
            encoder->EndEncode();
        commandBuffer->PresentFrameBuffer();
        return;
    }

    // 创建FrameGraph执行上下文，包含命令缓冲区
    FrameGraphExecuteContext executeContext;
    executeContext.commandBuffer = commandBuffer;
    // Vulkan后端会利用commandBuffer自动处理layout转换

    // 创建FrameGraph
    FrameGraph frameGraph;

    // ========== 统一收集场景数据（只收集一次）==========
    std::vector<DepthMeshItem> meshItems;
    std::vector<DepthMeshItem> transparentItems;
    std::vector<DepthSkinnedMeshItem> skinnedMeshItems;
    std::vector<TerrainComponent*> terrainItems;
    std::vector<DeferredGeometryDraw> deferredGeometry;

    SceneNode* rootNode = sceneManager->GetRootNode();
    if (rootNode)
    {
        CollectMeshesRecursive(rootNode, meshItems, transparentItems, skinnedMeshItems, terrainItems, deferredGeometry);
    }

    // 收集使用 VT 材质的物体（用于 feedback pass）
    std::vector<FeedbackMeshItem> feedbackMeshItems;
    {
        for (const auto& item : meshItems)
        {
            bool hasVT = false;
            for (auto& mat : item.materials)
            {
                if (mat && mat->GetMaterialType() == Material::MaterialType::VirtualTexturePBR)
                {
                    hasVT = true;
                    break;
                }
            }
            if (hasVT)
            {
                FeedbackMeshItem fbItem;
                fbItem.mesh = item.mesh;
                fbItem.objectUBO = item.objectUBO;
                fbItem.materials = item.materials;
                feedbackMeshItems.push_back(fbItem);
            }
        }
    }

    // 获取相机UBO
    RenderInfo renderInfo = sceneManager->GetRenderInfo();
    UniformBufferPtr cameraUBO = renderInfo.cameraUBO;

    // 计算视锥体（用于地形逐patch剔除）
    // 引擎使用Vulkan/Metal后端，VP矩阵的NDC z范围始终为[0,1]
    // （Reverse-Z投影本身输出[0,1]；标准投影经mAdjust重映射后也是[0,1]）
    mathutil::Frustumf frustum;
    if (camera)
    {
        mathutil::Matrix4x4f vp = camera->GetUnjitteredProjectionMatrix() * camera->GetViewMatrix();
        frustum.InitFrustum(vp, true);  // ndcZeroToOne = true

        // 静态网格 GPU 视锥体/遮挡剔除（Phase 1）：在 PreDepth 之前执行
        if (mEnableGPUCulling && mSceneCullingPass && mSceneCullingPass->IsInitialized())
        {
            mSceneCullingPass->UpdateAndCull(commandBuffer, meshItems, vp, mWidth, mHeight);
        }
    }

    // 收集蒙皮网格的骨骼矩阵UBO
    UniformBufferPtr skinnedMatrixUBO = nullptr;
    if (!skinnedMeshItems.empty())
    {
        skinnedMatrixUBO = skinnedMeshItems[0].mesh->GetSkinnedMatrixBuffer();
    }

    // ========== 大气散射 ==========
    PrepareAtmosphere(sceneManager, camera, commandBuffer, rootNode);

    // ========== 执行渲染 Pass ==========

    // Terrain GPU Culling（FrameGraph Compute Pass，必须在 PreDepth + BasePass 之前）
    // 注册到 FrameGraph 后，CS 在 Execute 阶段执行，输出 IndirectArgs 供后续 Pass 消费
    // 注意：Mesh Shader 地形不需要此步骤（TS 内部自己做视锥体剔除）
    if (!terrainItems.empty() && camera)
    {
        mathutil::Matrix4x4f vp = camera->GetUnjitteredProjectionMatrix() * camera->GetViewMatrix();
        for (TerrainComponent* terrain : terrainItems)
        {
            if (terrain && terrain->IsInitialized()
                && !terrain->IsUsingMeshShader()       // MS 跳过：TS 自带剔除
                && terrain->IsUsingGPUCulling())
            {
                terrain->DispatchCullViaFrameGraph(frameGraph, commandBuffer, vp, cameraUBO);
            }
        }
    }

    // PreZPass
    FrameGraphResource depthResource = RenderPreDepthPass(
        frameGraph, commandBuffer, meshItems, skinnedMeshItems, cameraUBO, deferredGeometry, terrainItems, frustum);

    // ShadowMap Pass（在 PreDepth 之后、BasePass 之前生成光源视角深度）
    // 所有投射阴影的几何体在光源相机参数下绘制
    ShadowMapModuleOutput shadowOutput;
    if (mEnableOptionalPasses && mShadowMapModule)
    {
        shadowOutput = RenderShadowMapPass(
            frameGraph, commandBuffer, meshItems, skinnedMeshItems);
    }

    // Hi-Z Pass（在PreDepth之后、BasePass之前）
    HiZOutput hiZOutput;
    if (mEnableOptionalPasses && depthResource != -1)
    {
        hiZOutput = BuildHiZPass(frameGraph, commandBuffer, depthResource);
        mLastHiZOutput = hiZOutput;
    }

    // 两阶段 Hi-Z 遮挡剔除（Phase 2）：用 Phase 1 深度生成当前帧 Hi-Z 并复测被遮挡物体，
    // 合并后的可见列表供 PreDepth/BasePass 使用；Phase 2 新可见的不透明物体由 BasePass
    // 的 GreaterEqual + depth write PSO 直接补画并写回深度（省去独立的二次 PreDepth Pass）。
    if (mEnableGPUCulling && mEnableOcclusionCulling && mSceneCullingPass &&
        mSceneCullingPass->IsOcclusionReady() && mSceneCullingPass->GetIndirectBuffer() &&
        depthResource != -1)
    {
        depthResource = RenderOcclusionHZBCullPass(frameGraph, commandBuffer, depthResource);
    }

    // BasePass (G-Buffer)
    GBufferData gbufferData = RenderBasePass(
        frameGraph, commandBuffer, meshItems, skinnedMeshItems, cameraUBO, depthResource, deferredGeometry, terrainItems, frustum);
    if (gbufferData.depthTexture != -1)
        depthResource = gbufferData.depthTexture;

    // SSAO Pass（在G-Buffer之后、DeferredLighting之前）
    SSAOOutput ssaoOutput = RenderSSAOPass(frameGraph, commandBuffer, gbufferData, depthResource, cameraUBO);

    // Deferred Lighting Pass
    FrameGraphResource lightingResult = RenderDeferredLightingPass(
        frameGraph, commandBuffer, gbufferData, depthResource, cameraUBO, hiZOutput, ssaoOutput, shadowOutput);

    // Skybox Pass（在 Deferred Lighting 之后、MotionBlur 之前）
    // 天空盒通过深度测试 LEQUAL 只填充远平面区域（无几何体覆盖的部分）
    FrameGraphResource skyboxResult = lightingResult;
    {
        SkyBoxNode* skyBoxNode = sceneManager->GetSkyBox();
        if (skyBoxNode)
        {
            skyboxResult = RenderSkyboxPass(frameGraph, commandBuffer, lightingResult, depthResource, cameraUBO, skyBoxNode);
        }
    }

    // Atmosphere Pass（大气散射天空）：在天空盒之后，只填充远平面（天空）区域
    FrameGraphResource atmosphereResult = skyboxResult;
    if (mAtmosphere && mAtmosphere->IsEnabled() && mAtmosphere->IsInitialized()
        && mAtmosphere->IsReadyForRendering()
        && depthResource != -1)
    {
        atmosphereResult = (mAtmosphere->HasPlanetEllipsoid() ||
                            mAtmosphere->GetAlgorithm() == AtmosphereAlgorithm::SkyAtmosphere)
            ? RenderPlanetAtmospherePass(frameGraph, commandBuffer, skyboxResult, depthResource, mAtmosphere)
            : RenderAtmospherePass(frameGraph, commandBuffer, skyboxResult, depthResource, cameraUBO, mAtmosphere);
    }

    // SSR Pass（在光照和天空盒之后、后处理之前）
    FrameGraphResource reflectedResult = RenderSSRPass(
        frameGraph, commandBuffer, gbufferData, skyboxResult, atmosphereResult,
        depthResource, cameraUBO, hiZOutput);

    // Motion Blur Pass（在 SSR 之后、Present之前）
    FrameGraphResource finalResult = RenderMotionBlurPass(
        frameGraph, commandBuffer, reflectedResult, depthResource, cameraUBO);

    // WBOIT 半透明 Pass（在不透明光照/天空盒/后处理之后，叠加半透明物体）
    finalResult = RenderTransparentPass(
        frameGraph, commandBuffer, std::move(transparentItems), depthResource, finalResult, cameraUBO, shadowOutput);

    // TAA Pass（在 WBOIT 之后、Present 之前）：解析历史缓冲输出 HDR 抗锯齿结果
    if (mEnableTAA && mTaaPass && depthResource != -1)
    {
        if (!mTaaPass->IsInitialized())
        {
            mTaaPass->Initialize();
        }
        if (mTaaPass->IsInitialized())
        {
            TaaPassParams taaParams;
            taaParams.width = mWidth;
            taaParams.height = mHeight;
            taaParams.colorTexture = finalResult;
            taaParams.depthTexture = depthResource;
            taaParams.cameraUBO = cameraUBO;

            TaaPassOutput taaOutput = mTaaPass->AddToFrameGraph(
                "TAAPass", frameGraph, commandBuffer, taaParams);
            if (taaOutput.result != -1)
            {
                finalResult = taaOutput.result;
            }
        }
    }
    else if (mTaaPass)
    {
        mTaaPass->ResetHistory();
    }

    // VT Feedback Pass（在 MotionBlur/Skybox 之后、Present 之前）
    RenderVTFeedbackPasses(frameGraph, commandBuffer, sceneManager, feedbackMeshItems, terrainItems, cameraUBO);

    if (mEnableFXAA && mFXAAPass && !mFXAAPass->IsInitialized())
    {
        mFXAAPass->Initialize();
    }

    RenderPresentPass(frameGraph, commandBuffer, finalResult);

    frameGraph.Compile();
    // 执行FrameGraph，RHI层会自动处理资源状态转换
    frameGraph.Execute(&executeContext, mTransientResources);
    if (GetRenderDevice()->GetRenderDeviceType() == RenderCore::METAL)
        frame.inFlight = commandBuffer;
    mLightFrame = (mLightFrame + 1) % mLightFrames.size();

    // 回收空闲超过阈值的瞬态资源，避免延迟渲染路径的资源池只进不出导致内存持续增长。
    mTransientResources->Update(deltaTime);
}

void DeferredSceneRenderer::PrepareAtmosphere(SceneManager* sceneManager, CameraPtr camera,
                                              CommandBufferPtr commandBuffer, SceneNode* rootNode)
{
    // 查找场景中的大气散射组件；首次使用时执行一次预计算，并在每帧更新视角参数
    mAtmosphere = FindAtmosphereRecursive(rootNode);
    if (!camera || !mAtmosphere || !mAtmosphere->IsEnabled() || !mAtmosphere->IsInitialized())
        return;

    // 首次使用：执行 GPU 预计算（一次性）。
    // 直接录制进当前帧的命令缓冲区：Vulkan / DX12 的 CreateCommandBuffer()
    // 与交换链帧同步绑定，为每个 Pass 单独新建会耗尽交换链图像导致死锁。
    if (!mAtmosphere->IsPrecomputed())
    {
        mAtmosphere->Precompute(commandBuffer);
    }

    // 从场景方向光推导太阳方向（地表指向太阳）
    Vector3f sunDir = mAtmosphere->GetSunDirection();
    const std::vector<Light*>& allLights = sceneManager->GetAllLights();
    for (Light* light : allLights)
    {
        if (light && light->getLightType() == Light::LightType::DirectionLight)
        {
            DirectionLight* dirLight = static_cast<DirectionLight*>(light);
            Vector3f d = dirLight->getDirection();
            float len = d.Length();
            if (len > 0.00001f)
            {
                sunDir = d * (1.0f / len);
            }
            break;
        }
    }
    mAtmosphere->SetSunDirection(sunDir);

    const Vector3f cameraPosition = camera->GetPosition();
    const Vector3d cameraWorldPosition = mAtmosphere->HasCameraWorldPosition()
        ? mAtmosphere->GetCameraWorldPosition()
        : Vector3d(cameraPosition.x, cameraPosition.y, cameraPosition.z);
    mAtmosphere->UpdateViewParams(camera.get(), cameraWorldPosition,
                                  mAtmosphere->GetPlanetCenter(), sunDir,
                                  mAtmosphere->GetExposure(), mAtmosphere->GetWhitePoint());
    if (mAtmosphere->HasPlanetEllipsoid())
        mAtmosphere->UpdatePlanetParams(mAtmosphere->GetCameraGeodeticUp(),
                                        mAtmosphere->GetCameraAltitude());
    // The new view and aerial LUTs depend on camera and sun, unlike the
    // static transmittance and multi-scattering LUTs above.
    mAtmosphere->UpdateDynamicLuts(commandBuffer);
}

SSAOOutput DeferredSceneRenderer::RenderSSAOPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                                 const GBufferData& gbufferData, FrameGraphResource depthResource,
                                                 UniformBufferPtr cameraUBO)
{
    SSAOOutput ssaoOutput;
    ssaoOutput.ssaoResult = -1;
    if (!(mEnableOptionalPasses && mSSAOPass && depthResource != -1 && gbufferData.gBufferA != -1))
        return ssaoOutput;

    static const bool fullResolutionSSAO = [] {
        const char* value = std::getenv("GNX_SSAO_REFERENCE");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    const int ssaoKernelSize = fullResolutionSSAO ? 64 : 24;
    if (!mSSAOPass->IsInitialized())
    {
        SSAOConfig ssaoConfig;
        ssaoConfig.kernelSize = ssaoKernelSize;
        ssaoConfig.noiseSize = 4;
        ssaoConfig.radius = 0.5f;
        ssaoConfig.bias = 0.025f;
        ssaoConfig.enableBlur = true;
        ssaoConfig.blurRadius = 2;
        mSSAOPass->Initialize(ssaoConfig);
    }

    SSAOParams ssaoParams;
    ssaoParams.width = fullResolutionSSAO ? mWidth : (mWidth + 1) / 2;
    ssaoParams.height = fullResolutionSSAO ? mHeight : (mHeight + 1) / 2;
    ssaoParams.gBufferA = gbufferData.gBufferA;
    ssaoParams.depthTexture = depthResource;
    ssaoParams.cameraUBO = cameraUBO;
    ssaoParams.radius = 0.5f;
    ssaoParams.bias = 0.025f;
    ssaoParams.kernelSize = ssaoKernelSize;
    ssaoParams.enableBlur = true;
    ssaoParams.blurRadius = 2;

    ssaoOutput = mSSAOPass->AddToFrameGraph("SSAOPass", frameGraph, commandBuffer, ssaoParams);
    return ssaoOutput;
}

FrameGraphResource DeferredSceneRenderer::RenderSSRPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                                        const GBufferData& gbufferData, FrameGraphResource sceneColor,
                                                        FrameGraphResource fallbackResult,
                                                        FrameGraphResource depthResource, UniformBufferPtr cameraUBO,
                                                        const HiZOutput& hiZOutput)
{
    FrameGraphResource result = fallbackResult;
    if (!(mEnableOptionalPasses && mEnableSSR && mSSRPass && depthResource != -1 && gbufferData.gBufferA != -1))
        return result;

    if (!mSSRPass->IsInitialized())
    {
        SSRConfig config;
        config.maxRayDistance = 80.0f;
        config.stepLength = 0.35f;
        config.thickness = 0.4f;
        config.maxSteps = 128;
        config.binarySearchSteps = 5;
        config.edgeFade = 0.12f;
        config.maxRoughness = 0.8f;
        config.intensity = 1.0f;
        mSSRPass->Initialize(config);
    }

    SSRParams params;
    params.width = mWidth;
    params.height = mHeight;
    params.sceneColor = sceneColor;
    params.gBufferA = gbufferData.gBufferA;
    params.gBufferB = gbufferData.gBufferB;
    params.gBufferC = gbufferData.gBufferC;
    if (UseSSRHiZ())
        params.depthRangeTiles = hiZOutput.hiZTexture;
    params.depthTexture = depthResource;
    params.cameraUBO = cameraUBO;
    result = mSSRPass->AddToFrameGraph("SSRPass", frameGraph, commandBuffer, params).result;
    return result;
}

FrameGraphResource DeferredSceneRenderer::RenderMotionBlurPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                                               FrameGraphResource colorTexture,
                                                               FrameGraphResource depthResource, UniformBufferPtr cameraUBO)
{
    FrameGraphResource result = colorTexture;
    if (!(mEnableOptionalPasses && mEnableMotionBlur && mMotionBlurPass && depthResource != -1))
        return result;

    if (!mMotionBlurPass->IsInitialized())
    {
        MotionBlurConfig motionBlurConfig;
        mMotionBlurPass->Initialize(motionBlurConfig);
    }

    MotionBlurParams motionBlurParams;
    motionBlurParams.width = mWidth;
    motionBlurParams.height = mHeight;
    motionBlurParams.colorTexture = colorTexture;
    motionBlurParams.depthTexture = depthResource;
    motionBlurParams.cameraUBO = cameraUBO;

    MotionBlurOutput motionBlurOutput = mMotionBlurPass->AddToFrameGraph(
        "MotionBlurPass", frameGraph, commandBuffer, motionBlurParams);
    result = motionBlurOutput.result;
    return result;
}

FrameGraphResource DeferredSceneRenderer::RenderTransparentPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                                                std::vector<DepthMeshItem> transparentItems,
                                                                FrameGraphResource depthResource,
                                                                FrameGraphResource opaqueColor,
                                                                UniformBufferPtr cameraUBO,
                                                                const ShadowMapModuleOutput& shadowOutput)
{
    FrameGraphResource result = opaqueColor;
    if (transparentItems.empty())
        return result;

    TransparentRenderParams transparentParams;
    transparentParams.width = mWidth;
    transparentParams.height = mHeight;
    transparentParams.meshes = std::move(transparentItems);
    transparentParams.cameraUBO = cameraUBO;
    transparentParams.lightGrid = mLightFrames[mLightFrame].grid;
    transparentParams.depthTexture = depthResource;
    transparentParams.opaqueColor = opaqueColor;

    if (mIBLIrradianceMap && mIBLPrefilteredMap && mIBLBRDFLUT)
    {
        transparentParams.enableIBL = true;
        transparentParams.irradianceMap = mIBLIrradianceMap;
        transparentParams.prefilteredMap = mIBLPrefilteredMap;
        transparentParams.brdfLUT = mIBLBRDFLUT;
    }
    if (shadowOutput.valid && shadowOutput.shadowMap != -1)
    {
        transparentParams.enableShadow = true;
        transparentParams.shadowMap = shadowOutput.shadowMap;
        transparentParams.shadowLightView = shadowOutput.lightView;
        transparentParams.shadowLightProj = shadowOutput.lightProj;
        transparentParams.shadowMapSize = shadowOutput.shadowMapSize;
        transparentParams.shadowParams = mathutil::make_simd_float4(
            shadowOutput.depthBias, shadowOutput.normalBias,
            shadowOutput.lightSize, shadowOutput.filterRadius);
    }

    result = mTransparentRenderer->AddToFrameGraph(
        "TransparentPass", frameGraph, commandBuffer, transparentParams);
    return result;
}

void DeferredSceneRenderer::RenderVTFeedbackPasses(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                                   SceneManager* sceneManager,
                                                   const std::vector<FeedbackMeshItem>& feedbackMeshItems,
                                                   const std::vector<TerrainComponent*>& terrainItems,
                                                   UniformBufferPtr cameraUBO)
{
    // 降分辨率重绘 VT 物体，PS 输出 encoded page 到 R32Uint target。
    // Visible VT materials need page requests even when optional effects are disabled.
    if (!mFeedbackRender || !mFeedbackRender->IsInitialized())
        return;

    for (uint32_t index = 0; index < sceneManager->GetVTManagerCount(); ++index)
    {
        auto vtManager = sceneManager->GetVTManager(index);
        if (!vtManager)
            continue;
        FeedbackRenderParams fbParams;
        if (index == 0)
            fbParams.staticMeshes = feedbackMeshItems;
        for (auto* terrain : terrainItems)
            if (terrain && terrain->GetColorVirtualTexture() == vtManager)
                fbParams.terrainItems.push_back(terrain);
        if (fbParams.staticMeshes.empty() && fbParams.terrainItems.empty())
            continue;

        uint32_t fbWidth = vtManager->GetFeedbackTarget()->GetWidth();
        uint32_t fbHeight = vtManager->GetFeedbackTarget()->GetHeight();

        fbParams.width = fbWidth;
        fbParams.height = fbHeight;
        fbParams.cameraUBO = cameraUBO;
        fbParams.feedbackUBO = vtManager->GetFeedbackUBO();

        const FrameGraphResource feedbackResource = RenderFeedbackPass(
            frameGraph, commandBuffer, fbParams,
            vtManager->GetFeedbackTarget(), vtManager->GetFeedbackDepthTarget());

        // 在主图形命令缓冲区中回读 feedback。
        frameGraph.AddPass("VtFeedbackReadback",
            [=](FrameGraph::Builder& builder, FrameGraph::NoData&)
            {
                builder.Read(feedbackResource,
                             (uint32_t)RenderCore::ResourceAccessType::TransferSrc);
                builder.SetSideEffect();
            },
            [=](const FrameGraph::NoData&, FrameGraphPassResources&, void*)
            {
                vtManager->RecordFeedbackReadback(commandBuffer);
            });
    }
}

void DeferredSceneRenderer::UpdateCameraView(SceneManager *sceneManager)
{
    uint32_t width = 1;
    uint32_t height = 1;
    RenderSystem::CameraPtr cameraPtr = sceneManager->GetCamera("MainCamera");
    if (cameraPtr)
    {
        Vector2i viewSize = cameraPtr->GetViewSize();
        width = viewSize.x;
        height = viewSize.y;
    }
    mWidth = width;
    mHeight = height;

    // GBuffer 尺寸只在 Resize() 更新，不跟随视口会导致缩放后 renderArea
    // 与深度附件尺寸不一致（VUID-VkRenderingInfo-pNext-06079/06080）
    if (mGBufferRenderer)
    {
        mGBufferRenderer->Resize(width, height);
    }
}

FrameGraphResource DeferredSceneRenderer::RenderPreDepthPass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const std::vector<DepthMeshItem>& meshItems,
    const std::vector<DepthSkinnedMeshItem>& skinnedMeshItems,
    UniformBufferPtr cameraUBO,
    const std::vector<DeferredGeometryDraw>& deferredGeometry,
    const std::vector<TerrainComponent*>& terrainItems,
    const mathutil::Frustumf& frustum)
{
    FrameGraphResource depthResource = -1;

    // 收集蒙皮网格的骨骼矩阵UBO
    UniformBufferPtr skinnedMatrixUBO = nullptr;
    if (!skinnedMeshItems.empty())
    {
        skinnedMatrixUBO = skinnedMeshItems[0].mesh->GetSkinnedMatrixBuffer();
    }

    // 构建 DepthRenderParams
    DepthRenderParams params;
    params.width = mWidth;
    params.height = mHeight;
    params.meshes.staticMeshes = meshItems;
    params.meshes.skinnedMeshes = skinnedMeshItems;
    params.meshes.terrainItems = terrainItems;
    params.meshes.deferredGeometry = deferredGeometry;
    params.uniforms.cameraUBO = cameraUBO;
    params.uniforms.skinnedMatrixUBO = skinnedMatrixUBO;
    params.frustum = frustum;
    params.cullPass = mEnableGPUCulling ? mSceneCullingPass.get() : nullptr;

    // 使用FrameGraph渲染深度图
    depthResource = mDepthRender->Render("DepthPass", frameGraph, commandBuffer, std::move(params));

    return depthResource;
}

GBufferData DeferredSceneRenderer::RenderBasePass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const std::vector<DepthMeshItem>& meshItems,
    const std::vector<DepthSkinnedMeshItem>& skinnedMeshItems,
    UniformBufferPtr cameraUBO,
    FrameGraphResource preDepthTexture,
    const std::vector<DeferredGeometryDraw>& deferredGeometry,
    const std::vector<TerrainComponent*>& terrainItems,
    const mathutil::Frustumf& frustum)
{
    // 收集蒙皮网格的骨骼矩阵UBO
    UniformBufferPtr skinnedMatrixUBO = nullptr;
    if (!skinnedMeshItems.empty())
    {
        skinnedMatrixUBO = skinnedMeshItems[0].mesh->GetSkinnedMatrixBuffer();
    }

    // 构建 GBuffer 渲染参数
    GBufferRenderParams params;
    params.meshes.staticMeshes = meshItems;
    params.meshes.skinnedMeshes = skinnedMeshItems;
    params.meshes.terrainItems = terrainItems;
    params.meshes.deferredGeometry = deferredGeometry;
    params.uniforms.cameraUBO = cameraUBO;
    params.uniforms.skinnedMatrixUBO = skinnedMatrixUBO;
    params.preDepthTexture = preDepthTexture;  // 传递 PreDepth 深度图
    params.frustum = frustum;
    params.cullPass = mEnableGPUCulling ? mSceneCullingPass.get() : nullptr;

    // 传入虚拟纹理资源（供 VirtualTexturePBR 材质使用）
    SceneManager* sm = SceneManager::GetInstance();
    if (sm && sm->GetVTManagerCount() > 0)
    {
        auto vt = sm->GetVTManager(0);
        if (vt)
        {
            params.pageTableTexture = vt->GetPageTableTexture();
            params.atlasTexture = vt->GetAtlasTexture();
            params.vtInfoUBO = vt->GetVTInfoUBO();
            params.pageTableSampler = vt->GetPageTableSampler();
        }
    }

    // 初始化 GBufferRenderer（如果需要）
    if (!mGBufferRenderer->IsInitialized())
    {
        mGBufferRenderer->Initialize(mWidth, mHeight);
    }

    // 调用 GBufferRenderer::AddToFrameGraph
    return mGBufferRenderer->AddToFrameGraph("BasePass", frameGraph, commandBuffer, std::move(params));
}

HiZOutput DeferredSceneRenderer::BuildHiZPass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    FrameGraphResource depthTexture)
{
    // 初始化Hi-Z Pass（如果需要）
    if (!mHiZPass->IsInitialized())
    {
        mHiZPass->Initialize();
    }

    // 构建Hi-Z参数
    HiZParams params;
    params.width = mWidth;
    params.height = mHeight;
    params.depthTexture = depthTexture;
    params.useReverseZ = BuildSetting::mUseReverseZ;
    params.depthRangesForSSR = mEnableSSR && UseSSRHiZ();

    // 添加Hi-Z Pass到FrameGraph
    return mHiZPass->AddToFrameGraph("HiZPass", frameGraph, commandBuffer, params);
}

FrameGraphResource DeferredSceneRenderer::RenderOcclusionHZBCullPass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    FrameGraphResource depthResource)
{
    struct OcclusionHZBCullPassData
    {
        FrameGraphResource depthInput;
    };

    auto& passData = frameGraph.AddPass<OcclusionHZBCullPassData>(
        "OcclusionHZBCull",
        [=](FrameGraph::Builder& builder, OcclusionHZBCullPassData& data)
        {
            data.depthInput = builder.Read(depthResource,
                (uint32_t)RenderCore::ResourceAccessType::ShaderRead);
            builder.SetSideEffect();
        },
        [this, commandBuffer](const OcclusionHZBCullPassData& data,
                              FrameGraphPassResources& resources, void*)
        {
            ZoneScopedN("OcclusionHZBCull");
            RenderCore::RCTexturePtr depthTexture =
                resources.Get<FrameGraphTexture>(data.depthInput).texture;
            if (!depthTexture || !mSceneCullingPass)
                return;

            float debugColor[4] = {0.9f, 0.5f, 0.1f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);

            // Phase 2: 用当前帧 Phase 1 深度生成 Hi-Z，再用它复测 Phase 1 被遮挡的物体
            mSceneCullingPass->BuildCurrentHZB(commandBuffer, depthTexture);
            mSceneCullingPass->CullLate(commandBuffer);
        }
    );

    return depthResource;
}

void DeferredSceneRenderer::ApplyPostProcess(const RenderEncoderPtr& renderEncoder, RCTexturePtr sceneColor)
{
    if (!renderEncoder || !sceneColor)
    {
        return;
    }

    if (mEnableFXAA && mFXAAPass && mFXAAPass->IsInitialized())
    {
        mFXAAPass->Process(renderEncoder, sceneColor);
        return;
    }

    mPostProcessing->SetRenderTexture(sceneColor);
    mPostProcessing->Process(renderEncoder);
}

void DeferredSceneRenderer::RenderPresentPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer, FrameGraphResource depthResource)
{
    frameGraph.AddPass("PresentPass",
    [=](RenderSystem::FrameGraph::Builder &builder, RenderSystem::FrameGraph::NoData &data)
    {
        builder.Read(depthResource, (uint32_t)RenderCore::ResourceAccessType::ShaderRead);

        // present的pass必须设置这个标记，要不然不会执行
        builder.SetSideEffect();
    },
    [=](const RenderSystem::FrameGraph::NoData &data, RenderSystem::FrameGraphPassResources &resources, void *)
    {
        RenderSystem::FrameGraphTexture &colorTexture = resources.Get<RenderSystem::FrameGraphTexture>(depthResource);
        
        RenderEncoderPtr renderEncoder;
        {
            // 用花括号把 SCOPED_DEBUGMARKER_EVENT 限制在 PresentFrameBuffer() 之前释放，
            // 否则其析构里的 vkCmdEndDebugUtilsLabelEXT 会在 vkEndCommandBuffer 之后调用
            // （PresentFrameBuffer 内部结束录制）→ VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-recording
            float color[4] = {1.0, 0.0, 0.0, 1.0};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), color);

            renderEncoder = commandBuffer->CreateDefaultRenderEncoder();

            ApplyPostProcess(renderEncoder, colorTexture.texture);

            // ImGui UI：绘制在最终画面之上（后处理之后），复用同一个 encoder，只切换管线。
            // 这里只查询已创建的 UI 层，不触发创建——UI 的创建由 AppFrameWork::SetImGuiEnabled(true)
            // 显式开启后、经 GetImGui() 按需完成，未启用的 demo 不会被拉起 ImGui。
            if (const ImGuiRendererPtr& imGuiRenderer = SceneManager::GetInstance()->PeekImGuiRenderer())
            {
                imGuiRenderer->Render(renderEncoder);
            }

            renderEncoder->EndEncode();
        }
        if (mCaptureTarget)
        {
            // Render the same HDR source through the same tone mapper into a
            // readback target. A deferred SceneManager::Render ignores an
            // externally supplied encoder, so screenshots must branch here.
            commandBuffer->ResourceBarrier(mCaptureTarget, ResourceAccessType::ColorAttachment);
            RenderPass capturePass;
            capturePass.renderRegion = Rect2D(0, 0, (int)mWidth, (int)mHeight);
            auto captureAttachment = std::make_shared<RenderPassColorAttachment>();
            captureAttachment->texture = mCaptureTarget;
            captureAttachment->loadOp = ATTACHMENT_LOAD_OP_CLEAR;
            captureAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            captureAttachment->clearColor = MakeClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            capturePass.colorAttachments.push_back(captureAttachment);
            RenderEncoderPtr captureEncoder = commandBuffer->CreateRenderEncoder(capturePass);
            ApplyPostProcess(captureEncoder, colorTexture.texture);
            if (const ImGuiRendererPtr& imGuiRenderer = SceneManager::GetInstance()->PeekImGuiRenderer())
                imGuiRenderer->Render(captureEncoder);
            captureEncoder->EndEncode();
            commandBuffer->ResourceBarrier(mCaptureTarget, ResourceAccessType::TransferSrc);
        }
        commandBuffer->PresentFrameBuffer();
    });
}

FrameGraphResource DeferredSceneRenderer::RenderDeferredLightingPass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const GBufferData& gbufferData,
    FrameGraphResource depthTexture,
    UniformBufferPtr cameraUBO,
    const HiZOutput& hiZOutput,
    const SSAOOutput& ssaoOutput,
    const ShadowMapModuleOutput& shadowOutput)
{
    // 初始化延迟光照Pass（如果需要）
    if (!mDeferredLightingPass->IsInitialized())
    {
        DeferredLightingConfig config;
        config.enableSSAO = (ssaoOutput.ssaoResult != -1);
        config.enableSSR = false;
        mDeferredLightingPass->Initialize(config);
    }

    // 构建延迟光照参数
    DeferredLightingParams params;
    params.gSceneColor = gbufferData.sceneColor;
    params.gBufferA = gbufferData.gBufferA;
    params.gBufferB = gbufferData.gBufferB;
    params.gBufferC = gbufferData.gBufferC;
    params.gBufferD = gbufferData.gBufferD;
    params.depthTexture = depthTexture;
    params.lightGrid = mLightFrames[mLightFrame].grid;
    params.cameraUBO = cameraUBO;
    params.width = mWidth;
    params.height = mHeight;
    params.ssaoTexture = ssaoOutput.ssaoResult;

    // 传递 IBL 资源到延迟光照 Pass
    if (mIBLBRDFLUT || mIBLIrradianceMap || mIBLPrefilteredMap)
    {
        params.enableIBL = true;
        params.brdfLUT = mIBLBRDFLUT;
        params.irradianceMap = mIBLIrradianceMap;
        params.prefilteredMap = mIBLPrefilteredMap;
    }

    // 传递阴影资源到延迟光照 Pass（PCSS）
    if (shadowOutput.valid && shadowOutput.shadowMap != -1)
    {
        params.enableShadow = true;
        params.shadowMap = shadowOutput.shadowMap;
        params.shadowLightView = shadowOutput.lightView;
        params.shadowLightProj = shadowOutput.lightProj;
        params.shadowMapSize = shadowOutput.shadowMapSize;
        params.shadowParams = mathutil::make_simd_float4(
            shadowOutput.depthBias,
            shadowOutput.normalBias,
            shadowOutput.lightSize,
            shadowOutput.filterRadius);
    }
    else
    {
        params.enableShadow = false;
        params.shadowMap = -1;
    }

    // 传递Hi-Z资源（如果可用）
    // 注意：这里需要在DeferredLightingParams中添加hiZTexture字段
    // 现在先预留接口，等实现SSR时使用
    // params.hiZTexture = hiZOutput.hiZTexture;

    // 执行延迟光照Pass
    DeferredLightingOutput output = mDeferredLightingPass->AddToFrameGraph(
        "DeferredLightingPass", frameGraph, commandBuffer, params);

    return output.lightingResult;
}

FrameGraphResource DeferredSceneRenderer::RenderSkyboxPass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    FrameGraphResource colorTexture,
    FrameGraphResource depthTexture,
    UniformBufferPtr cameraUBO,
    SkyBoxNode* skyBoxNode)
{
    // 定义 Skybox Pass 数据结构
    struct SkyboxPassData
    {
        FrameGraphResource outputResult;
        // 注意：不要在此处增加未赋值的资源成员。颜色附件以 Write + LOAD/STORE 方式
        // 复用延迟光照结果（天空盒按深度测试叠加），无需再 Read 同一资源。
        // 历史上这里有一个从未赋值的 inputColor，exec 里却用 Get(data.inputColor) 取资源：
        // 默认值 0 能否通过 Get() 的 assert 完全取决于「资源 0 恰被本 pass 声明」这一巧合，
        // 一旦资源注册顺序变化就会断言失败（Debug）或取到无关纹理（Release）。
        FrameGraphResource inputDepth;
        UniformBufferPtr cameraUBO;
    };

    auto& passData = frameGraph.AddPass<SkyboxPassData>(
        "Skybox_Pass",
        [=](FrameGraph::Builder& builder, SkyboxPassData& data)
        {
            // 创建输出纹理（与输入颜色相同规格）
            FrameGraphTexture::Desc outputDesc;
            outputDesc.SetName("Skybox_Output");
            outputDesc.extent = Rect2D{0, 0, (int)mWidth, (int)mHeight};
            outputDesc.depth = 1;
            outputDesc.format = kTexFormatBGRA32;
            //data.inputColor = builder.Read(colorTexture, (uint32_t)ResourceAccessType::ShaderRead);
            data.outputResult = builder.Write(colorTexture, (uint32_t)ResourceAccessType::ColorAttachment);

            // 读取延迟光照结果（颜色）和深度（用于深度测试）
            
            data.inputDepth = builder.Read(depthTexture, (uint32_t)ResourceAccessType::ShaderRead);

            data.cameraUBO = cameraUBO;
        },
        [this, commandBuffer, skyBoxNode](const SkyboxPassData& data, FrameGraphPassResources& resources, void* ctx)
        {
            FrameGraphTexture& outputTexture = resources.Get<FrameGraphTexture>(data.outputResult);
            FrameGraphTexture& depthTex = resources.Get<FrameGraphTexture>(data.inputDepth);

            float debugColor[4] = {0.2f, 0.6f, 1.0f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, "Skybox Pass", debugColor);

            // 创建 RenderPass：颜色附件 LOAD（保留光照结果），深度只读
            RenderPass renderPass;
            renderPass.renderRegion = Rect2D(0, 0, (int)mWidth, (int)mHeight);

            // 颜色附件：加载已有内容（延迟光照结果），不清除
            // 天空盒会通过深度测试只绘制远平面区域
            auto colorAttachment = std::make_shared<RenderPassColorAttachment>();
            colorAttachment->texture = outputTexture.texture;
            colorAttachment->clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
            colorAttachment->loadOp = ATTACHMENT_LOAD_OP_LOAD;  // 加载已有内容
            colorAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            renderPass.colorAttachments.push_back(colorAttachment);

            // 深度附件：从 G-Buffer 继承，只读（用于深度测试）
            auto depthAttachment = std::make_shared<RenderPassDepthAttachment>();
            depthAttachment->texture = depthTex.texture;
            depthAttachment->loadOp = ATTACHMENT_LOAD_OP_LOAD;
            depthAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            depthAttachment->readOnly = true;  // 只读深度，天空盒用 LEQUAL 测试
            renderPass.depthAttachment = depthAttachment;

            // 创建 RenderEncoder 并绘制天空盒
            RenderEncoderPtr renderEncoder = commandBuffer->CreateRenderEncoder(renderPass);

            // 绘制天空盒（SkyBox 内部管理自己的 Pipeline/VB/Shader/CubeMap）
            skyBoxNode->Render(renderEncoder);

            renderEncoder->EndEncode();
        }
    );

    return passData.outputResult;
}

FrameGraphResource DeferredSceneRenderer::RenderFeedbackPass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const FeedbackRenderParams& params,
    RCTexturePtr externalFeedbackTexture,
    RCTexturePtr externalFeedbackDepth)
{
    if (!mFeedbackRender)
        return -1;

    return mFeedbackRender->Render("VtFeedbackPass", frameGraph, commandBuffer, params,
                                    externalFeedbackTexture, externalFeedbackDepth);
}

ShadowMapModuleOutput DeferredSceneRenderer::RenderShadowMapPass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const std::vector<DepthMeshItem>& meshItems,
    const std::vector<DepthSkinnedMeshItem>& skinnedMeshItems)
{
    ShadowMapModuleOutput output;
    if (!mShadowMapModule)
    {
        return output;
    }

    // 运行时调试/对比开关：GNX_DISABLE_SHADOW=1 时关闭阴影（默认开启）
    // 用于性能对比 / 问题排查（每帧关闭阴影渲染，但光照阶段 cbShadow 仍以
    // flags=0 绑定，shader 不会走 PCSS 分支）。
    static const bool kShadowEnabled = []() {
        const char* env = getenv("GNX_DISABLE_SHADOW");
        bool enabled = !(env && env[0] == '1');
        if (!enabled)
        {
            LOG_WARN("Shadow disabled by GNX_DISABLE_SHADOW=1 (only once)");
        }
        return enabled;
    }();
    if (!kShadowEnabled)
    {
        return output;
    }

    // 取主方向光（平行光是当前阴影系统支持的光源类型）
    SceneManager* sceneManager = SceneManager::GetInstance();
    if (!sceneManager)
    {
        return output;
    }

    DirectionLight* dirLight = nullptr;
    const std::vector<Light*>& allLights = sceneManager->GetAllLights();
    for (Light* light : allLights)
    {
        if (light && light->getLightType() == Light::LightType::DirectionLight)
        {
            dirLight = static_cast<DirectionLight*>(light);
            break;
        }
    }
    if (!dirLight)
    {
        return output;
    }

    // 固定世界空间阴影范围：用所有不透明网格的世界 AABB，保证整个场景
    // （投射体 + 接收面）都在阴影贴图覆盖内，且阴影矩阵不随主相机变化。
    mathutil::Vector3f boundsMin(std::numeric_limits<float>::max(),
                                 std::numeric_limits<float>::max(),
                                 std::numeric_limits<float>::max());
    mathutil::Vector3f boundsMax(-std::numeric_limits<float>::max(),
                                 -std::numeric_limits<float>::max(),
                                 -std::numeric_limits<float>::max());
    bool hasWorldBounds = false;
    auto includePoint = [&](const mathutil::Vector3f& p)
    {
        boundsMin.x = std::min(boundsMin.x, p.x);
        boundsMin.y = std::min(boundsMin.y, p.y);
        boundsMin.z = std::min(boundsMin.z, p.z);
        boundsMax.x = std::max(boundsMax.x, p.x);
        boundsMax.y = std::max(boundsMax.y, p.y);
        boundsMax.z = std::max(boundsMax.z, p.z);
        hasWorldBounds = true;
    };
    for (const auto& item : meshItems)
    {
        if (!item.mesh)
            continue;
        const int subMeshCount = item.mesh->GetSubMeshCount();
        for (int sub = 0; sub < subMeshCount; ++sub)
        {
            mathutil::Vector3f localMin;
            mathutil::Vector3f localMax;
            if (!item.mesh->GetSubMeshBounds(sub, localMin, localMax))
                continue;
            for (int ix = 0; ix < 2; ++ix)
            {
                for (int iy = 0; iy < 2; ++iy)
                {
                    for (int iz = 0; iz < 2; ++iz)
                    {
                        const mathutil::Vector3f corner(
                            ix ? localMax.x : localMin.x,
                            iy ? localMax.y : localMin.y,
                            iz ? localMax.z : localMin.z);
                        includePoint(item.worldMatrix * corner);
                    }
                }
            }
        }
    }

    // 蒙皮网格骨骼矩阵 UBO
    UniformBufferPtr skinnedMatrixUBO = nullptr;
    if (!skinnedMeshItems.empty())
    {
        skinnedMatrixUBO = skinnedMeshItems[0].mesh->GetSkinnedMatrixBuffer();
    }

    // 组装阴影渲染参数
    // 只把 castShadow=true 的网格作为投射体（caster）画进 ShadowMap。
    // 地面/墙体等纯接收者（castShadow=false）不应进入 ShadowMap，
    // 否则会作为大平面 caster 造成大面积自阴影痤疮/伪影。
    ShadowMapRenderParams params;
    params.width = 2048;
    params.height = 2048;
    params.light = dirLight;
    params.skinnedMatrixUBO = skinnedMatrixUBO;
    params.useWorldBounds = hasWorldBounds;
    params.worldBoundsMin = boundsMin;
    params.worldBoundsMax = boundsMax;
    for (const auto& item : meshItems)
    {
        if (item.castShadow)
        {
            params.staticMeshes.push_back(item);
        }
    }
    for (const auto& item : skinnedMeshItems)
    {
        if (item.castShadow)
        {
            params.skinnedMeshes.push_back(item);
        }
    }

    // 渲染阴影深度
    output = mShadowMapModule->Render("ShadowMapPass", frameGraph, commandBuffer, std::move(params));

    return output;
}

bool DeferredSceneRenderer::UpdateLightGrid(SceneManager& scene, const CameraPtr& camera)
{
    const auto& lights = scene.GetAllLights();
    const uint32_t tileSize = lights.size() <= 4 ? std::max({mWidth, mHeight, 1u}) : 128u;
    const uint32_t columns = std::max(1u, (mWidth + tileSize - 1) / tileSize);
    const uint32_t rows = std::max(1u, (mHeight + tileSize - 1) / tileSize);
    std::vector<std::vector<uint32_t>> tiles(columns * rows);
    std::vector<cbLightEntry> entries;
    entries.reserve(lights.size());
    bool hasSun = false;
    const auto vp = camera ? camera->GetProjectionMatrix() * camera->GetViewMatrix() : Matrix4x4f();
    Frustumf frustum;
    frustum.InitFrustum(vp, true);
    for (const Light* light : lights)
    {
        if (!light)
            continue;

        const bool sun = light->getLightType() == Light::DirectionLight;
        const bool spot = light->getLightType() == Light::SpotLight;
        const auto position = sun ? static_cast<const DirectionLight*>(light)->getDirection() : light->getPosition();
        const float radius = sun ? 0.0f : light->getFalloffEnd();
        uint32_t left = 0, top = 0, right = columns - 1, bottom = rows - 1;
        if (!sun && camera)
        {
            if (radius <= 0 || !frustum.IsSphereInFrustum(Spheref(position, radius)))
                continue;

            // 保守投影光源影响球的包围盒。跨过相机平面时覆盖全屏，片元再按距离判断。
            left = columns - 1;
            top = rows - 1;
            right = bottom = 0;
            for (int i = 0; i < 8; ++i)
            {
                const Vector4f corner(position.x + (i & 1 ? radius : -radius),
                                      position.y + (i & 2 ? radius : -radius),
                                      position.z + (i & 4 ? radius : -radius), 1.0f);
                const auto clip = vp * corner;
                if (clip.w <= 0.0f)
                {
                    left = top = 0;
                    right = columns - 1;
                    bottom = rows - 1;
                    break;
                }
                const auto x = uint32_t(std::clamp(0.5f + 0.5f * clip.x / clip.w, 0.0f, 1.0f) * mWidth) / tileSize;
                const auto y = uint32_t(std::clamp(0.5f - 0.5f * clip.y / clip.w, 0.0f, 1.0f) * mHeight) / tileSize;
                left = std::min(left, x);
                top = std::min(top, y);
                right = std::max(right, std::min(x, columns - 1));
                bottom = std::max(bottom, std::min(y, rows - 1));
            }
        }

        const auto index = static_cast<uint32_t>(entries.size());
        auto& entry = entries.emplace_back();
        const auto& color = light->getColor();
        entry.positionType = make_simd_float4(position.x, position.y, position.z, sun ? 0.0f : (spot ? 2.0f : 1.0f));
        entry.color = make_simd_float4(color.x, color.y, color.z, 0.0f);
        entry.params = make_simd_float4(light->getStrength().x, sun ? 0.0f : light->getFalloffStart(),
                                        radius, sun && !hasSun ? 1.0f : 0.0f);
        hasSun |= sun;
        if (spot)
        {
            const auto& cone = *static_cast<const SpotLight*>(light);
            const auto& dir = cone.getDirection();
            entry.direction = make_simd_float4(dir.x, dir.y, dir.z, 0.0f);
            entry.color.w = cone.getSpotPower();
        }
        for (uint32_t y = top; y <= bottom; ++y)
            for (uint32_t x = left; x <= right; ++x)
                tiles[y * columns + x].push_back(index);
    }

    // 表头、各分块起始偏移、末尾偏移、连续光源索引。空场景也绑定有效的 SSBO。
    std::vector<uint32_t> indices(2 + tiles.size() + 1);
    indices[0] = tileSize;
    indices[1] = columns;
    for (size_t i = 0; i < tiles.size(); ++i)
    {
        indices[2 + i] = static_cast<uint32_t>(indices.size());
        indices.insert(indices.end(), tiles[i].begin(), tiles[i].end());
    }
    indices[2 + tiles.size()] = static_cast<uint32_t>(indices.size());
    if (entries.empty())
        entries.emplace_back();

    const auto upload = [](RCBufferPtr& buffer, const auto& values) {
        const size_t bytes = values.size() * sizeof(values.front());
        if (bytes > UINT32_MAX)
            return false;
        if (!buffer || buffer->GetSize() < bytes)
            buffer = GetRenderDevice()->CreateBuffer(RCBufferDesc(static_cast<uint32_t>(bytes),
                                                     RCBufferUsage::StorageBuffer, StorageModeShared));
        void* dst = buffer ? buffer->Map() : nullptr;
        if (!dst)
            return false;
        std::memcpy(dst, values.data(), bytes);
        buffer->Unmap();
        return true;
    };
    auto& grid = mLightFrames[mLightFrame].grid;
    return upload(grid.lights, entries) && upload(grid.tiles, indices);
}

void DeferredSceneRenderer::CollectMeshesRecursive(
    SceneNode* node,
    std::vector<DepthMeshItem>& meshItems,
    std::vector<DepthMeshItem>& transparentItems,
    std::vector<DepthSkinnedMeshItem>& skinnedMeshItems,
    std::vector<TerrainComponent*>& terrainItems,
    std::vector<DeferredGeometryDraw>& deferredGeometry)
{
    if (!node || !node->IsVisible())
    {
        return;
    }
    
    RenderCore::RenderDevicePtr renderDevice = RenderCore::GetRenderDevice();

    // 查询MeshRenderer组件（静态网格）
    MeshRenderer* meshRenderer = node->QueryComponentT<MeshRenderer>();
    if (meshRenderer)
    {
        if (auto* provider = dynamic_cast<DeferredGeometryProvider*>(meshRenderer))
            provider->CollectDeferredGeometry(deferredGeometry);
        MeshPtr mesh = meshRenderer->GetSharedMesh();
        if (mesh)
        {
            DepthMeshItem item;
            item.mesh = mesh;
            item.objectUBO = node->GetOrCreateModelUBO(renderDevice);
            item.materials = meshRenderer->GetMaterials();
            item.castShadow = meshRenderer->GetCastShadow();
            item.worldMatrix = node->GetWorldTransform();

            bool transparent = false;
            for (const auto& material : item.materials)
            {
                if (material && material->IsTransparent())
                {
                    transparent = true;
                    break;
                }
            }
            if (transparent)
                transparentItems.push_back(std::move(item));
            else
                meshItems.push_back(std::move(item));
        }
    }

    // 查询SkinnedMeshRenderer组件（蒙皮网格）
    SkinnedMeshRenderer* skinnedMeshRenderer = node->QueryComponentT<SkinnedMeshRenderer>();
    if (skinnedMeshRenderer)
    {
        SkinnedMeshPtr mesh = skinnedMeshRenderer->GetSharedMesh();
        if (mesh)
        {
            DepthSkinnedMeshItem item;
            item.mesh = mesh;
            item.objectUBO = node->GetOrCreateModelUBO(renderDevice);
            item.materials = skinnedMeshRenderer->GetMaterials();
            item.castShadow = skinnedMeshRenderer->GetCastShadow();
            skinnedMeshItems.push_back(std::move(item));
        }
    }

    // 查询TerrainComponent组件（地形 - 专属渲染路径）
    TerrainComponent* terrain = node->QueryComponentT<TerrainComponent>();
    if (terrain && terrain->IsInitialized())
    {
        terrainItems.push_back(terrain);
    }

    // 递归处理子节点
    const auto& children = node->GetAllNodes();
    for (SceneNode* child : children)
    {
        CollectMeshesRecursive(child, meshItems, transparentItems, skinnedMeshItems, terrainItems, deferredGeometry);
    }
}

AtmosphereComponent* DeferredSceneRenderer::FindAtmosphereRecursive(SceneNode* node)
{
    if (!node)
    {
        return nullptr;
    }

    AtmosphereComponent* atmo = node->QueryComponentT<AtmosphereComponent>();
    if (atmo)
    {
        return atmo;
    }

    const auto& children = node->GetAllNodes();
    for (SceneNode* child : children)
    {
        AtmosphereComponent* result = FindAtmosphereRecursive(child);
        if (result)
        {
            return result;
        }
    }

    return nullptr;
}

FrameGraphResource DeferredSceneRenderer::RenderAtmospherePass(
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    FrameGraphResource colorTexture,
    FrameGraphResource depthTexture,
    UniformBufferPtr cameraUBO,
    AtmosphereComponent* atmosphere)
{
    struct AtmospherePassData
    {
        FrameGraphResource outputResult;
        FrameGraphResource inputDepth;
    };

    auto& passData = frameGraph.AddPass<AtmospherePassData>(
        "Atmosphere_Pass",
        [=](FrameGraph::Builder& builder, AtmospherePassData& data)
        {
            // 写入场景颜色（延迟光照/天空盒结果），只覆盖天空区域
            data.outputResult = builder.Write(colorTexture, (uint32_t)ResourceAccessType::ColorAttachment);
            // 读取深度用于深度测试（只读）
            data.inputDepth = builder.Read(depthTexture, (uint32_t)ResourceAccessType::ShaderRead);
        },
        [this, commandBuffer, atmosphere](const AtmospherePassData& data,
                                          FrameGraphPassResources& resources, void*)
        {
            ZoneScopedN("AtmospherePass");

            FrameGraphTexture& outputTexture = resources.Get<FrameGraphTexture>(data.outputResult);
            FrameGraphTexture& depthTex = resources.Get<FrameGraphTexture>(data.inputDepth);

            float debugColor[4] = {0.4f, 0.7f, 1.0f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);

            RenderPass renderPass;
            renderPass.renderRegion = Rect2D(0, 0, (int)mWidth, (int)mHeight);

            // 颜色附件：加载已有内容（延迟光照结果），不清除
            auto colorAttachment = std::make_shared<RenderPassColorAttachment>();
            colorAttachment->texture = outputTexture.texture;
            colorAttachment->clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
            colorAttachment->loadOp = ATTACHMENT_LOAD_OP_LOAD;
            colorAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            renderPass.colorAttachments.push_back(colorAttachment);

            // 深度附件：只读，用于把大气天空限制在远平面（天空）区域
            auto depthAttachment = std::make_shared<RenderPassDepthAttachment>();
            depthAttachment->texture = depthTex.texture;
            depthAttachment->loadOp = ATTACHMENT_LOAD_OP_LOAD;
            depthAttachment->storeOp = ATTACHMENT_STORE_OP_DONT_CARE;
            depthAttachment->readOnly = true;
            renderPass.depthAttachment = depthAttachment;

            RenderEncoderPtr renderEncoder = commandBuffer->CreateRenderEncoder(renderPass);
            atmosphere->RenderSky(renderEncoder);
            renderEncoder->EndEncode();
        }
    );

    return passData.outputResult;
}

FrameGraphResource DeferredSceneRenderer::RenderPlanetAtmospherePass(
    FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
    FrameGraphResource colorTexture, FrameGraphResource depthTexture,
    AtmosphereComponent* atmosphere)
{
    struct PassData
    {
        FrameGraphResource inputColor;
        FrameGraphResource inputDepth;
        FrameGraphResource outputColor;
    };

    auto& passData = frameGraph.AddPass<PassData>(
        "PlanetAtmosphere_Pass",
        [=, this](FrameGraph::Builder& builder, PassData& data)
        {
            data.inputColor = builder.Read(colorTexture, (uint32_t)ResourceAccessType::ShaderRead);
            data.inputDepth = builder.Read(depthTexture, (uint32_t)ResourceAccessType::ShaderRead);
            FrameGraphTexture::Desc outputDesc;
            outputDesc.SetName("PlanetAtmosphere_Output");
            outputDesc.extent = Rect2D{0, 0, (int)mWidth, (int)mHeight};
            outputDesc.depth = 1;
            outputDesc.format = kTexFormatRGBA16Float;
            data.outputColor = builder.Create<FrameGraphTexture>(outputDesc.name, outputDesc);
            data.outputColor = builder.Write(data.outputColor, (uint32_t)ResourceAccessType::ColorAttachment);
        },
        [this, commandBuffer, atmosphere](const PassData& data,
                                          FrameGraphPassResources& resources, void*)
        {
            float debugColor[4] = {0.4f, 0.7f, 1.0f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);

            FrameGraphTexture& input = resources.Get<FrameGraphTexture>(data.inputColor);
            FrameGraphTexture& depth = resources.Get<FrameGraphTexture>(data.inputDepth);
            FrameGraphTexture& output = resources.Get<FrameGraphTexture>(data.outputColor);
            RenderPass renderPass;
            renderPass.renderRegion = Rect2D(0, 0, (int)mWidth, (int)mHeight);
            auto colorAttachment = std::make_shared<RenderPassColorAttachment>();
            colorAttachment->texture = output.texture;
            colorAttachment->loadOp = ATTACHMENT_LOAD_OP_CLEAR;
            colorAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            colorAttachment->clearColor = MakeClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            renderPass.colorAttachments.push_back(colorAttachment);
            RenderEncoderPtr encoder = commandBuffer->CreateRenderEncoder(renderPass);
            atmosphere->RenderPlanetAtmosphere(encoder, input.texture, depth.texture);
            encoder->EndEncode();
        });
    return passData.outputColor;
}

NS_RENDERSYSTEM_END
