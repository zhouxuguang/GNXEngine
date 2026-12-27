//
//  DeferredLightingPass.h
//  GNXEngine
//
//  延迟光照渲染Pass - 读取G-Buffer计算场景光照
//

#ifndef GNXENGINE_DEFERRED_LIGHTING_PASS_H
#define GNXENGINE_DEFERRED_LIGHTING_PASS_H

#include "RSDefine.h"
#include "RenderParameter.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphTexture.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/MathUtil/include/SimdMath.h"
#include <array>
#include <memory>
#include <vector>

NS_RENDERSYSTEM_BEGIN

// 前置声明
class GBufferData;

/**
 * @brief 延迟光照渲染参数
 * 
 * 包含G-Buffer资源、光源列表、相机信息等
 */
struct DeferredLightingParams
{
    uint32_t width;
    uint32_t height;
    // G-Buffer 纹理资源
    FrameGraphResource gSceneColor;
    FrameGraphResource gBufferA;
    FrameGraphResource gBufferB;
    FrameGraphResource gBufferC;
    FrameGraphResource gBufferD;
    FrameGraphResource depthTexture;   
    
    FrameGraphResource ssaoTexture = -1;
    
    SceneLightGrid lightGrid;
    
    // 相机 Uniform Buffer
    UniformBufferPtr cameraUBO = nullptr;
    
    // 环境光参数
    mathutil::Vector3f ambientColor = mathutil::Vector3f(0.03f, 0.03f, 0.03f);
    float ambientIntensity = 1.0f;
    
    // 是否启用IBL
    bool enableIBL = false;
    RCTexturePtr irradianceMap = nullptr;
    RCTexturePtr prefilteredMap = nullptr;
    RCTexturePtr brdfLUT = nullptr;

    // ========== 阴影（PCSS） ==========
    // 最多 kMaxShadowLights 个投影光源槽位，按光源的 shadowSlot 索引
    std::array<ShadowSlotParams, kMaxShadowLights> shadowSlots;
    bool enableShadow = false;
};

/**
 * @brief 延迟光照输出结果
 */
struct DeferredLightingOutput
{
    FrameGraphResource lightingResult;  // 光照计算结果（HDR）
};

/**
 * @brief 延迟光照Pass配置
 */
struct DeferredLightingConfig
{
    bool enableSSAO = false;            // 是否启用SSAO
    bool enableSSR = false;             // 是否启用SSR
};

/**
 * @brief 延迟光照渲染Pass
 * 
 * 负责从G-Buffer读取几何信息并计算场景光照：
 * - 支持方向光、点光源、聚光灯
 * - 支持PBR材质光照模型
 * - 屏幕分块和对数深度分层的多光源筛选
 */
class RENDERSYSTEM_API DeferredLightingPass
{
public:
    DeferredLightingPass();
    ~DeferredLightingPass();
    
    /**
     * @brief 初始化延迟光照Pass
     * @param config 配置参数
     * @return 是否初始化成功
     */
    bool Initialize(const DeferredLightingConfig& config);
    
    /**
     * @brief 添加延迟光照Pass到FrameGraph
     * @param passName Pass名称
     * @param frameGraph 帧图
     * @param commandBuffer 命令缓冲
     * @param params 渲染参数
     * @return 光照输出结果
     */
    DeferredLightingOutput AddToFrameGraph(
        const std::string& passName,
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        const DeferredLightingParams& params);
    
    /**
     * @brief 获取当前配置
     */
    const DeferredLightingConfig& GetConfig() const { return mConfig; }
    
    /**
     * @brief 是否已初始化
     */
    bool IsInitialized() const { return mInitialized; }

private:
    /**
     * @brief 创建延迟光照渲染管线
     */
    void CreateLightingPipeline();
    
    /**
     * @brief 创建阴影Uniform Buffer
     */
    void CreateShadowUniformBuffer();

    /**
     * @brief 创建未启用 IBL/Shadow 时使用的占位纹理
     */
    void CreateFallbackTextures();

private:
    DeferredLightingConfig mConfig;
    
    // 延迟光照管线
    GraphicsPipelinePtr mLightingPipeline = nullptr;
    
    // G-Buffer采样器
    TextureSamplerPtr mGBufferSampler = nullptr;

    // IBL cubemap 采样器（带 mip trilinear，用于预过滤环境贴图的 roughness LOD 采样）
    TextureSamplerPtr mIBLCubeSampler = nullptr;

    // ShadowMap 采样器（PCSS 需要非比较采样，手动做深度比较）
    TextureSamplerPtr mShadowSampler = nullptr;

    // Shader 中声明的纹理/采样器在 Metal 上必须始终绑定。
    // 功能关闭或资源缺失时，绑定对应的占位纹理。
    RCTexture2DPtr mFallbackSSAOTexture = nullptr;
    RCTexture2DPtr mFallbackTexture2D = nullptr;
    RCTextureCubePtr mFallbackTextureCube = nullptr;
    
    // 阴影数据UBO
    UniformBufferPtr mShadowUBO = nullptr;
    
    bool mInitialized = false;
    
    uint32_t mWidth = 1;
    uint32_t mHeight = 1;
};

typedef std::shared_ptr<DeferredLightingPass> DeferredLightingPassPtr;

NS_RENDERSYSTEM_END

#endif // GNXENGINE_DEFERRED_LIGHTING_PASS_H
