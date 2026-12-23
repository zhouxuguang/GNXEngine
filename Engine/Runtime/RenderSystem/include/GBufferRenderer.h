//
//  GBufferRenderer.h
//  GNXEngine
//
//  G-Buffer渲染器 - 管理延迟渲染的G-Buffer生成和光照计算
//

#ifndef GNXENGINE_GBUFFER_RENDERER_H
#define GNXENGINE_GBUFFER_RENDERER_H

#include "RSDefine.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "FrameGraph/GraphNode.h"
#include "DepthRenderer.h"
#include "terrain/TerrainComponent.h"
#include <memory>
#include <vector>

NS_RENDERSYSTEM_BEGIN

// 前置声明
class Material;
class SceneRenderer;
class FrameGraph;
class SceneCullingPass;

struct GBufferData
{
	FrameGraphResource sceneColor;
    FrameGraphResource gBufferA;
    FrameGraphResource gBufferB;
    FrameGraphResource gBufferC;
    FrameGraphResource gBufferD;
    FrameGraphResource depthTexture;  // 深度纹理
};

// G-Buffer 渲染的网格数据
struct GBufferMeshData
{
    std::vector<DepthMeshItem> staticMeshes;
    std::vector<DepthSkinnedMeshItem> skinnedMeshes;
    std::vector<TerrainComponent*> terrainItems;
    std::vector<DeferredGeometryDraw> deferredGeometry;
};

// G-Buffer 渲染的 UBO 数据
struct GBufferUniformData
{
    UniformBufferPtr cameraUBO = nullptr;
    UniformBufferPtr skinnedMatrixUBO = nullptr;
};

// G-Buffer 渲染的完整参数
struct GBufferRenderParams
{
    GBufferMeshData meshes;
    GBufferUniformData uniforms;

    // PreDepth Pass 生成的深度图
    // BasePass 用它做深度测试；不透明 PSO 写回深度（两阶段遮挡剔除的 Phase 2 延迟补画物体）
    FrameGraphResource preDepthTexture;

    /** 视锥体 (用于地形逐patch剔除) */
    mathutil::Frustumf frustum;

    /** GPU 剔除 pass（非空时静态网格走 indirect 绘制，instanceCount 由 GPU 决定） */
    const SceneCullingPass* cullPass = nullptr;

    // 虚拟纹理资源（VirtualTexturePBR 材质时需要绑定）
    RCTexturePtr pageTableTexture = nullptr;
    RCTexturePtr atlasTexture = nullptr;
    UniformBufferPtr vtInfoUBO = nullptr;
    TextureSamplerPtr pageTableSampler = nullptr;

    static GBufferRenderParams Create(
        const std::vector<DepthMeshItem>& staticMeshItems,
        UniformBufferPtr cameraUBO,
        UniformBufferPtr skinnedMatrixUBO = nullptr)
    {
        GBufferRenderParams params;
        params.meshes.staticMeshes = std::move(staticMeshItems);
        params.uniforms.cameraUBO = cameraUBO;
        params.uniforms.skinnedMatrixUBO = skinnedMatrixUBO;
        return params;
    }
};

class GBufferRenderer
{
public:
    GBufferRenderer();
    ~GBufferRenderer();
    
    // 初始化G-Buffer渲染器
    bool Initialize(uint32_t width, uint32_t height);
    
    // 重置大小（窗口大小改变时调用）
    void Resize(uint32_t width, uint32_t height);
    
    // 设置当前材质
    void SetMaterial(std::shared_ptr<Material> material);
    
    // 是否已初始化
    bool IsInitialized() const { return mIsInitialized; }
    
    // 添加到FrameGraph
    GBufferData AddToFrameGraph(
        const std::string& passName,
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        GBufferRenderParams params);
    
    // 获取FrameGraph资源ID（用于调试或FrameGraph集成）
    struct FrameGraphResourceIds
    {
        FrameGraphResource depth;
        FrameGraphResource gBuffer0;
        FrameGraphResource gBuffer1;
        FrameGraphResource gBuffer2;
        FrameGraphResource gBuffer3;  // 可选
        FrameGraphResource finalColor;
    };
    
    // G-Buffer配置
    struct GBufferConfig
    {
        bool enablePositionTexture = false;  // 是否使用独立的位置纹理（false则从深度重建）
        bool useOctahedralNormal = true;   // 使用octahedral法线编码
        uint32_t msaaSampleCount = 1;      // MSAA采样数
    };
    
    void SetConfig(const GBufferConfig& config) { mConfig = config; }
    const GBufferConfig& GetConfig() const { return mConfig; }
    
private:
    
    // 创建G-Buffer渲染管线
    void CreateGBufferPipeline();

    /** 材质是否为 alphaMask（依赖 PreDepth Equal 测试，BasePass 需用 masked PSO） */
    static bool IsMaskedMaterial(const std::shared_ptr<Material>& material);

    uint32_t mWidth = 0;
    uint32_t mHeight = 0;
    GBufferConfig mConfig;
    
    // 当前材质
    std::shared_ptr<Material> mCurrentMaterial = nullptr;
    // 渲染管线
    GraphicsPipelinePtr mGBufferPipeline = nullptr;        // 不透明静态网格：GreaterEqual + 允许写深度（Phase2 延迟补画物体）
    GraphicsPipelinePtr mGBufferVTPipeline = nullptr;      // VirtualTexturePBR 专用（同上）
    GraphicsPipelinePtr mMaskedGBufferPipeline = nullptr;  // alphaMask 静态网格：Equal + 不写深度
    GraphicsPipelinePtr mMaskedGBufferVTPipeline = nullptr; // alphaMask 的 VirtualTexturePBR 变体
    GraphicsPipelinePtr mTerrainGBufferPipeline = nullptr;  // terrain-specific G-buffer PSO
    GraphicsPipelinePtr mDeferredGeometryPipeline = nullptr;
    GraphicsPipelinePtr mDeferredGeometryUnlitPipeline = nullptr;
    GraphicsPipelinePtr mTerrainMSPipeline = nullptr;       // terrain Mesh Shader G-buffer PSO
    bool mIsInitialized = false;
};

typedef std::shared_ptr<GBufferRenderer> GBufferRendererPtr;

NS_RENDERSYSTEM_END

#endif // GNXENGINE_GBUFFER_RENDERER_H
