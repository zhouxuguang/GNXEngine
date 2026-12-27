//
//  DeferredSceneRenderer.h
//  GNXEngine
//
//  延迟渲染场景渲染器
//

#ifndef GNXENGINE_DEFERRED_SCENE_RENDERER_H
#define GNXENGINE_DEFERRED_SCENE_RENDERER_H

#include "SceneRenderer.h"
#include "GBufferRenderer.h"
#include "DepthRenderer.h"
#include "ShadowMapModule.h"
#include "DeferredLightingPass.h"
#include "ClusteredLightGrid.h"
#include "HiZPass.h"
#include "SSAOPass.h"
#include "SSRPass.h"
#include "MotionBlurPass.h"
#include "PostProcess/PostProcessing.h"
#include "PostProcess/FXAAPass.h"
#include "PostProcess/TaaPass.h"
#include "SkyBoxNode.h"
#include "terrain/TerrainComponent.h"
#include "VirtualTexture/FeedbackRenderer.h"
#include "Atmosphere/AtmosphereComponent.h"
#include "SceneCullingPass.h"
#include "TransparentRenderer.h"
#include <array>
#include <vector>

NS_RENDERSYSTEM_BEGIN

// 前置声明
class SceneNode;

/**
 * 延迟渲染场景渲染器
 * 
 * 继承自SceneRenderer，实现延迟渲染路径
 * 负责管理G-Buffer的生成、延迟光照计算以及最终的图像合成
 */
class RENDERSYSTEM_API DeferredSceneRenderer : public SceneRenderer
{
public:
    DeferredSceneRenderer();
    ~DeferredSceneRenderer() override;
    
    /**
     * 设置G-Buffer配置
     */
    void SetGBufferConfig(const GBufferRenderer::GBufferConfig& config);
    const GBufferRenderer::GBufferConfig& GetGBufferConfig() const;

    /**
     * 设置 IBL 环境贴图资源（由 Demo/场景层在初始化时调用）
     * @param irradianceMap  漫反射辐照度贴图 (CubeMap, 可为 nullptr 暂时禁用)
     * @param prefilteredMap 预过滤高光贴图 (CubeMap + Mipmap, 可为 nullptr)
     * @param brdfLUT        BRDF 分割求和预积分表 (2D Texture, 可为 nullptr)
     */
    void SetIBLTextures(RCTexturePtr irradianceMap,
                        RCTexturePtr prefilteredMap,
                        RCTexturePtr brdfLUT);

    /**
     * 设置运动模糊开关（默认关闭）
     */
    void SetMotionBlurEnabled(bool enabled);
    bool IsMotionBlurEnabled() const;

    void SetSSREnabled(bool enabled);
    bool IsSSREnabled() const;

    /// 设置 FXAA 抗锯齿开关（默认关闭）。开启后 Present 阶段用 FXAAPass 取代默认的色调映射后处理
    void SetFXAAEnabled(bool enabled);
    bool IsFXAAEnabled() const;

    /// 设置 TAA 抗锯齿开关（默认开启）。开启后在 WBOIT 之后、Present 之前解析历史并在 Present 中采样结果
    void SetTAAEnabled(bool enabled);
    bool IsTAAEnabled() const;

    void SetOptionalPassesEnabled(bool enabled) { mEnableOptionalPasses = enabled; }
    // Optional SDR target for the next PresentPass (used by deterministic screenshots).
    void SetCaptureTarget(RCTexturePtr target) { mCaptureTarget = std::move(target); }

private:
    FrameGraphResource RenderPreDepthPass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        const std::vector<DepthMeshItem>& meshItems,
        const std::vector<DepthSkinnedMeshItem>& skinnedMeshItems,
        UniformBufferPtr cameraUBO,
        const std::vector<DeferredGeometryDraw>& deferredGeometry,
        const std::vector<TerrainComponent*>& terrainItems = {},
        const mathutil::Frustumf& frustum = mathutil::Frustumf());

    GBufferData RenderBasePass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        const std::vector<DepthMeshItem>& meshItems,
        const std::vector<DepthSkinnedMeshItem>& skinnedMeshItems,
        UniformBufferPtr cameraUBO,
        FrameGraphResource preDepthTexture = -1,
        const std::vector<DeferredGeometryDraw>& deferredGeometry = {},
        const std::vector<TerrainComponent*>& terrainItems = {},
        const mathutil::Frustumf& frustum = mathutil::Frustumf());

    void RenderPresentPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer, FrameGraphResource depthResource);

    /**
     * 渲染 VT feedback pass（降分辨率，重绘 VT 物体）
     */
    FrameGraphResource RenderFeedbackPass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        const FeedbackRenderParams& params,
        RCTexturePtr externalFeedbackTexture,
        RCTexturePtr externalFeedbackDepth);

    /**
     * 执行Hi-Z生成Pass
     */
    HiZOutput BuildHiZPass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        FrameGraphResource depthTexture);

    /**
     * 两阶段 Hi-Z 遮挡剔除 Pass：用 Phase 1 深度生成当前帧 Hi-Z，
     * 并执行 Phase 2 遮挡复测（更新间接命令缓冲）
     */
    FrameGraphResource RenderOcclusionHZBCullPass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        FrameGraphResource depthResource);

    /**
     * 执行延迟光照Pass
     */
    FrameGraphResource RenderDeferredLightingPass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        const GBufferData& gbufferData,
        FrameGraphResource depthTexture,
        UniformBufferPtr cameraUBO,
        const HiZOutput& hiZOutput = HiZOutput(),
        const SSAOOutput& ssaoOutput = SSAOOutput(),
        const ShadowMapModuleOutput& shadowOutput = ShadowMapModuleOutput());

    bool UpdateLightGrid(SceneManager& scene, const CameraPtr& camera);

    /**
     * 渲染阴影 Pass（ShadowMap）
     * 在所有几何体在光源相机参数下绘制深度，供延迟光照阶段 PCSS 采样
     * @return 阴影输出（ShadowMap 资源 + 光源矩阵/参数）
     */
    ShadowMapModuleOutput RenderShadowMapPass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        const std::vector<DepthMeshItem>& meshItems,
        const std::vector<DepthSkinnedMeshItem>& skinnedMeshItems);

    // 最终后处理：按 FXAA 开关选择 FXAAPass 或默认色调映射，输出到 encoder 当前目标
    void ApplyPostProcess(const RenderEncoderPtr& renderEncoder, RCTexturePtr sceneColor);

    /**
     * 执行天空盒Pass（在延迟光照之后、后处理之前）
     * 通过深度测试 LEQUAL 只填充远平面区域
     */
    FrameGraphResource RenderSkyboxPass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        FrameGraphResource colorTexture,
        FrameGraphResource depthTexture,
        UniformBufferPtr cameraUBO,
        SkyBoxNode* skyBoxNode);

    /**
     * 递归收集场景中的所有网格
     * @param node 场景节点
     * @param meshItems 静态网格列表
     * @param skinnedMeshItems 蒙皮网格列表
     * @param terrainItems 地形组件列表
     */
    void CollectMeshesRecursive(
        SceneNode* node,
        std::vector<DepthMeshItem>& meshItems,
        std::vector<DepthMeshItem>& transparentItems,
        std::vector<DepthSkinnedMeshItem>& skinnedMeshItems,
        std::vector<TerrainComponent*>& terrainItems,
        std::vector<DeferredGeometryDraw>& deferredGeometry);

    /**
     * 递归查找场景中的大气散射组件
     */
    AtmosphereComponent* FindAtmosphereRecursive(SceneNode* node);

    /**
     * 执行大气散射天空 Pass（在延迟光照/天空盒之后、后处理之前）
     * 通过深度测试只填充远平面（天空）区域
     */
    FrameGraphResource RenderAtmospherePass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        FrameGraphResource colorTexture,
        FrameGraphResource depthTexture,
        UniformBufferPtr cameraUBO,
        AtmosphereComponent* atmosphere);

    FrameGraphResource RenderPlanetAtmospherePass(
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        FrameGraphResource colorTexture,
        FrameGraphResource depthTexture,
        AtmosphereComponent* atmosphere);

    /**
     * 准备大气散射：查找组件、首次预计算、每帧更新太阳方向/视角参数/动态 LUT。
     */
    void PrepareAtmosphere(SceneManager* sceneManager, CameraPtr camera,
                           CommandBufferPtr commandBuffer, SceneNode* rootNode);

    /// 渲染 SSAO Pass（可选）：惰性初始化配置并添加到 FrameGraph。
    SSAOOutput RenderSSAOPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                              const GBufferData& gbufferData, FrameGraphResource depthResource,
                              UniformBufferPtr cameraUBO);

    /// 渲染 SSR Pass（可选）：惰性初始化配置并添加到 FrameGraph。
    /// sceneColor 为 SSR 追踪输入；fallbackResult 为未启用时直接返回的颜色。
    FrameGraphResource RenderSSRPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                     const GBufferData& gbufferData, FrameGraphResource sceneColor,
                                     FrameGraphResource fallbackResult,
                                     FrameGraphResource depthResource, UniformBufferPtr cameraUBO,
                                     const HiZOutput& hiZOutput);

    /// 渲染 Motion Blur Pass（可选）：惰性初始化配置并添加到 FrameGraph。
    FrameGraphResource RenderMotionBlurPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                            FrameGraphResource colorTexture,
                                            FrameGraphResource depthResource, UniformBufferPtr cameraUBO);

    /// 渲染 WBOIT 半透明 Pass（可选）：把半透明物体叠加到不透明结果上。
    FrameGraphResource RenderTransparentPass(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                             std::vector<DepthMeshItem> transparentItems,
                                             FrameGraphResource depthResource,
                                             FrameGraphResource opaqueColor,
                                             UniformBufferPtr cameraUBO,
                                             const ShadowMapModuleOutput& shadowOutput);

    /// 渲染 VT Feedback Pass：降分辨率重绘 VT 物体并记录反馈回读。
    void RenderVTFeedbackPasses(FrameGraph& frameGraph, CommandBufferPtr commandBuffer,
                                SceneManager* sceneManager,
                                const std::vector<FeedbackMeshItem>& feedbackMeshItems,
                                const std::vector<TerrainComponent*>& terrainItems,
                                UniformBufferPtr cameraUBO);

    /**
     * 渲染场景（延迟渲染路径）
     * @param deltaTime 帧时间（秒）
     */
    virtual void Render(SceneManager *sceneManager, float deltaTime) override;
    
    void UpdateCameraView(SceneManager *sceneManager);

private:
    GBufferRendererPtr mGBufferRenderer;
    DepthRendererUniPtr mDepthRender = nullptr;
    SceneCullingPassPtr mSceneCullingPass = nullptr;   // 静态网格 GPU 视锥体/遮挡剔除
    bool mEnableGPUCulling = true;                     // 环境变量 GNX_GPU_CULL=0 可关闭（回退原路径）
    bool mEnableOcclusionCulling = true;               // 环境变量 GNX_OCCLUSION_CULL=0 关闭两阶段遮挡剔除
    DeferredLightingPassPtr mDeferredLightingPass = nullptr;
    ClusteredLightGrid mLightGrid;
    bool mEnableClusteredLighting = true;
    struct LightFrame
    {
        SceneLightGrid grid;
        CommandBufferPtr inFlight;
    };
    std::array<LightFrame, 3> mLightFrames;
    size_t mLightFrame = 0;
    TransparentRendererPtr mTransparentRenderer = nullptr;
    HiZPassPtr mHiZPass = nullptr;
    SSAOPassPtr mSSAOPass = nullptr;
    SSRPassPtr mSSRPass = nullptr;
    MotionBlurPassPtr mMotionBlurPass = nullptr;
    FXAAPassPtr mFXAAPass = nullptr;
    TaaPassPtr mTaaPass = nullptr;
    PostProcessing* mPostProcessing = nullptr;
    FeedbackRendererUniPtr mFeedbackRender = nullptr;
    ShadowMapModuleUniPtr mShadowMapModule = nullptr;   // 阴影模块（PCSS）
    AtmosphereComponent* mAtmosphere = nullptr;         // 大气散射组件（可空）
    RCTexturePtr mCaptureTarget;
    bool mEnableMotionBlur = false;
    bool mEnableSSR = false;
    bool mEnableFXAA = false;
    bool mEnableTAA = true;
    bool mEnableOptionalPasses = true;
    
    uint32_t mWidth = 1;
    uint32_t mHeight = 1;
    
    // Hi-Z输出资源（供后续Pass使用）
    HiZOutput mLastHiZOutput;

    // IBL 资源（由外部设置，每帧传递给延迟光照Pass）
    RCTexturePtr mIBLIrradianceMap = nullptr;     // 漫反射辐照度
    RCTexturePtr mIBLPrefilteredMap = nullptr;    // 预过滤高光
    RCTexturePtr mIBLBRDFLUT = nullptr;           // BRDF 预积分表
};

typedef std::shared_ptr<DeferredSceneRenderer> DeferredSceneRendererPtr;

NS_RENDERSYSTEM_END

#endif // GNXENGINE_DEFERRED_SCENE_RENDERER_H
