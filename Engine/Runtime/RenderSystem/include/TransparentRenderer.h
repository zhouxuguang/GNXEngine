//
//  TransparentRenderer.h
//  GNXEngine
//
//  Weighted Blended Order-Independent Transparency (WBOIT)
//  McGuire & Bavoil, JCGT 2013, https://jcgt.org/published/0002/02/09/
//

#ifndef GNXENGINE_TRANSPARENT_RENDERER_H
#define GNXENGINE_TRANSPARENT_RENDERER_H

#include "RSDefine.h"
#include "Light.h"
#include "Material.h"
#include "DepthRenderer.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphTexture.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/RenderCore/include/UniformBuffer.h"
#include "Runtime/RenderCore/include/TextureSampler.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/MathUtil/include/SimdMath.h"
#include <unordered_map>
#include <vector>

NS_RENDERSYSTEM_BEGIN

struct TransparentRenderParams
{
    uint32_t width = 1;
    uint32_t height = 1;

    std::vector<DepthMeshItem> meshes;
    UniformBufferPtr cameraUBO = nullptr;

    std::vector<DirectionLight*> directionalLights;
    std::vector<PointLight*> pointLights;
    std::vector<SpotLight*> spotLights;

    bool enableIBL = false;
    RCTexturePtr irradianceMap = nullptr;
    RCTexturePtr prefilteredMap = nullptr;
    RCTexturePtr brdfLUT = nullptr;

    bool enableShadow = false;
    FrameGraphResource shadowMap = -1;
    mathutil::Matrix4x4f shadowLightView;
    mathutil::Matrix4x4f shadowLightProj;
    mathutil::simd_float4 shadowMapSize = mathutil::make_simd_float4(0, 0, 0, 0);
    mathutil::simd_float4 shadowParams = mathutil::make_simd_float4(0.0005f, 0.02f, 0.02f, 3.0f);

    // 不透明深度（只读深度测试）与不透明场景颜色（合成背景）
    FrameGraphResource depthTexture = -1;
    FrameGraphResource opaqueColor = -1;
};

class RENDERSYSTEM_API TransparentRenderer
{
public:
    TransparentRenderer();
    ~TransparentRenderer();

    bool Initialize();

    // 添加 WBOIT 累积 Pass + 合成 Pass，返回最终颜色资源。
    FrameGraphResource AddToFrameGraph(const std::string& passName,
                                       FrameGraph& frameGraph,
                                       CommandBufferPtr commandBuffer,
                                       const TransparentRenderParams& params);

private:
    struct cbMaterial
    {
        mathutil::simd_float4 baseColor;
        mathutil::simd_float4 params;
    };

    void CreatePipelines();
    void CreateFallbackTextures();
    void UpdateLightData(const TransparentRenderParams& params);
    void UpdateShadowData(const TransparentRenderParams& params);
    UniformBufferPtr GetOrCreateMaterialUBO(const Material& material, const cbMaterial& data);

private:
    bool mInitialized = false;

    GraphicsPipelinePtr mGeometryPipeline = nullptr;
    GraphicsPipelinePtr mCompositePipeline = nullptr;

    TextureSamplerPtr mLinearClampSampler = nullptr;
    TextureSamplerPtr mIBLCubeSampler = nullptr;
    TextureSamplerPtr mShadowSampler = nullptr;

    RCTexture2DPtr mFallbackBlack2D = nullptr;
    RCTextureCubePtr mFallbackBlackCube = nullptr;
    RCTexture2DPtr mFallbackWhite = nullptr;
    RCTexture2DPtr mFallbackNormal = nullptr;
    RCTexture2DPtr mFallbackMetalRough = nullptr;

    UniformBufferPtr mLightDataUBO = nullptr;
    UniformBufferPtr mShadowUBO = nullptr;
    std::unordered_map<const Material*, UniformBufferPtr> mMaterialUBOs;
};

typedef std::shared_ptr<TransparentRenderer> TransparentRendererPtr;

NS_RENDERSYSTEM_END

#endif // GNXENGINE_TRANSPARENT_RENDERER_H
