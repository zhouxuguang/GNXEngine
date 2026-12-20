//
//  TerrainComponent.cpp
//  GNXEngine
//
//  带有 GPU 驱动渲染路径的地形渲染组件。
//  使用模板网格（17x17）+ PatchMeta SSBO + 高度图纹理。
//  VS 从 PatchMeta[instanceID] 读取每个 patch 的世界变换，
//  并采样高度图获取 Y 轴位移。
//

#include "terrain/TerrainComponent.h"
#include "VirtualTexture/VirtualTextureManager.h"
#include "terrain/TerrainCullPass.h"
#include "FrameGraph/FrameGraph.h"              // DispatchCullViaFrameGraph
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/RenderEncoder.h"
#include "Runtime/RenderCore/include/TextureSampler.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"

USING_NS_MATHUTIL

NS_RENDERSYSTEM_BEGIN

//=============================================================================
// 构造 / 析构
//=============================================================================

TerrainComponent::TerrainComponent() = default;
TerrainComponent::~TerrainComponent() = default;

//=============================================================================
// 初始化
//=============================================================================

void TerrainComponent::InitFromHeightMap(const char* heightmapPath,
                                          float worldSizeXZ,
                                          float heightScale,
                                          uint32_t maxLevel)
{
    mQuadTreeTerrain.reset(QuadTreeTerrain::CreateFromHeightMap(
        heightmapPath, worldSizeXZ, heightScale, maxLevel));

    if (mQuadTreeTerrain)
    {
        mTerrainParamsDirty = true;
        LOG_INFO("TerrainComponent: Initialized from heightmap '%s', maxLevel=%u",
                 heightmapPath, mQuadTreeTerrain->GetMaxLevel());
    }
    else
    {
        LOG_ERROR("TerrainComponent: Failed to load heightmap '%s'", heightmapPath);
    }
}

bool TerrainComponent::InitFromHeightTiles(const char* directory, float worldSizeXZ,
                                            float heightScale, uint32_t maxLevel)
{
    std::unique_ptr<QuadTreeTerrain> terrain(QuadTreeTerrain::CreateFromHeightTiles(
        directory, worldSizeXZ, heightScale, maxLevel));
    if (!terrain)
        return false;
    mQuadTreeTerrain = std::move(terrain);
    mTerrainParamsDirty = true;
    return true;
}

void TerrainComponent::InitProcedural(uint32_t gridSize,
                                       float worldSizeXZ,
                                       float heightScale,
                                       uint32_t maxLevel)
{
    mQuadTreeTerrain.reset(QuadTreeTerrain::Create(
        gridSize, worldSizeXZ, heightScale, maxLevel));

    if (mQuadTreeTerrain)
    {
        mTerrainParamsDirty = true;
        LOG_INFO("TerrainComponent: Initialized procedural terrain, maxLevel=%u",
                 mQuadTreeTerrain->GetMaxLevel());
    }
}

//=============================================================================
// 材质
//=============================================================================

void TerrainComponent::SetMaterial(const MaterialPtr& material)
{
    mMaterial = material;
}

//=============================================================================
// 每帧更新
//=============================================================================

void TerrainComponent::Update(float deltaTime)
{
    mGPUPathDataPrepared = false;
    mFrameDataFlushed = false;
    mCullParamsDirty = true;
}

//=============================================================================
// 地形参数 UBO
//=============================================================================

void TerrainComponent::EnsureTerrainUBO()
{
    if (!mQuadTreeTerrain) return;

    cbTerrainParams params;
    params.worldSize     = mQuadTreeTerrain->GetWorldSize();
    params.halfWorldSize = params.worldSize * 0.5f;
    params.uvTileScale   = 1.0f;
    params.gridSize      = mQuadTreeTerrain->GetGridSize();

    uint32_t frameIdx = mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount;

    if (!mTerrainParamsUBOs[frameIdx])
    {
        mTerrainParamsUBOs[frameIdx] = RenderCore::GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbTerrainParams));
        if (mTerrainParamsUBOs[frameIdx])
            mTerrainParamsDirty = true;
    }

    if (mTerrainParamsUBOs[frameIdx] && mTerrainParamsDirty)
    {
        mTerrainParamsUBOs[frameIdx]->SetData(&params, 0, sizeof(params));
    }
}

void TerrainComponent::EnsureCullParamsUBO()
{
    if (!mQuadTreeTerrain) return;

    cbTerrainCullParams params;
    memset(&params, 0, sizeof(params));
    params.patchCount = mQuadTreeTerrain->GetPatchMetaCount();
    params.maxHeight  = mQuadTreeTerrain->GetHeightRange();

    uint32_t frameIdx = mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount;

    if (!mCullParamsUBOs[frameIdx])
    {
        mCullParamsUBOs[frameIdx] = RenderCore::GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbTerrainCullParams));
        if (mCullParamsUBOs[frameIdx])
            mCullParamsDirty = true;
    }

    if (mCullParamsUBOs[frameIdx] && mCullParamsDirty)
    {
        mCullParamsUBOs[frameIdx]->SetData(&params, 0, sizeof(params));
    }
}

//=============================================================================
// GPU 路径数据准备
//=============================================================================

void TerrainComponent::PrepareGPUPathData(const Frustumf* frustum)
{
    if (!mQuadTreeTerrain || mGPUPathDataPrepared) return;

    // 构建可见 PatchMeta SSBO（含视锥体剔除）
    mQuadTreeTerrain->BuildGPUPathData(frustum);

    // 确保地形参数 UBO 数据最新
    EnsureTerrainUBO();

    mGPUPathDataPrepared = true;
}

//=============================================================================
// GPU 驱动渲染路径（G-Buffer）
//=============================================================================

void TerrainComponent::FlushFrameData()
{
    if (mFrameDataFlushed)
        return;

    mQuadTreeTerrain->FlushFrameData();
    mFrameDataFlushed = true;
}

void TerrainComponent::DrawGPUCulledPatches(RenderEncoder* encoder, const RCBufferPtr& indexBuffer)
{
    encoder->DrawIndexedPrimitivesIndirect(PrimitiveMode_TRIANGLES, indexBuffer, 0,
        mLastCullOutput.indirectArgsBuffer, 0, 1, sizeof(DrawIndexedIndirectCommand), IndexType_UInt);
}

void TerrainComponent::Render(RenderEncoder* renderEncoder,
                               UniformBufferPtr cameraUBO,
                               UniformBufferPtr objectUBO,
                               GraphicsPipelinePtr terrainGBufferPSO,
                               const Frustumf* frustum)
{
    if (!mQuadTreeTerrain || !mMaterial || !renderEncoder)
        return;

    // 推进帧索引并上传 SSBO 到 GPU（必须在 vkWaitForFences 之后，每帧仅执行一次）
    FlushFrameData();

    // ========================================================================
    // 路径选择：Mesh Shader > GPU 剔除（Indirect Draw） > CPU 实例化绘制
    // ========================================================================
    if (IsUsingMeshShader())
    {
        // ---- Mesh Shader 路径：TS 剔除 + MS 生成网格 + DrawMeshTasks ----
        RenderMS(renderEncoder, cameraUBO);
    }
    else if (mUseGPUCulling && mCullPass && mLastCullOutput.indirectArgsBuffer)
    {
        // ---- GPU 剔除路径：CS 已分发，使用 Indirect Draw ----
        RenderGPUCulled(renderEncoder, cameraUBO, terrainGBufferPSO);
    }
    else
    {
        // ---- CPU 实例化绘制路径：原始视锥体剔除 + 实例化绘制 ----
        RenderCPUInstanced(renderEncoder, cameraUBO, terrainGBufferPSO, frustum);
    }
}

//=============================================================================
// GPU 剔除渲染路径（Indirect Draw）
//=============================================================================

void TerrainComponent::RenderGPUCulled(RenderEncoder* renderEncoder,
                                        UniformBufferPtr cameraUBO,
                                        GraphicsPipelinePtr terrainGBufferPSO)
{
    auto templateIB = mQuadTreeTerrain->GetTemplateIB();
    auto heightmapTexture = mQuadTreeTerrain->GetHeightMapTexture();
    if (!templateIB || !heightmapTexture)
        return;

    EnsureTerrainUBO();

    // ---- 绑定 PSO 和共享状态 ----
    renderEncoder->SetGraphicsPipeline(terrainGBufferPSO);
    if (mWireframe)
        renderEncoder->SetFillMode(FillModeWireframe);

    // UBOs
    renderEncoder->SetVertexUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetVertexUniformBuffer("cbTerrain", mTerrainParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    renderEncoder->SetFragmentUniformBuffer("cbPerCamera", cameraUBO);

    renderEncoder->SetStorageBuffer("gPatchMeta", mLastCullOutput.visiblePatchMetaBuffer,
        RenderCore::ShaderStage_Vertex);

    // 高度图纹理（VS 采样获取 Y 位移）
    RenderCore::SamplerDesc heightmapSamplerDesc(
        RenderCore::MAG_LINEAR, RenderCore::MIN_LINEAR,
        RenderCore::CLAMP_TO_EDGE, RenderCore::CLAMP_TO_EDGE);
    auto heightmapSampler = RenderCore::GetRenderDevice()->CreateSamplerWithDescriptor(heightmapSamplerDesc);
    renderEncoder->SetVertexTextureAndSampler("gHeightmap", heightmapTexture, heightmapSampler);

    // 模板 VB
    renderEncoder->SetVertexBuffer(mQuadTreeTerrain->GetTemplateVB(), 0, 0);

    // 材质纹理
    if (!BindMaterialTextures(renderEncoder))
        return;

    DrawGPUCulledPatches(renderEncoder, templateIB);
}

//=============================================================================
// CPU 实例化渲染路径（原始路径）
//=============================================================================

void TerrainComponent::RenderCPUInstanced(RenderEncoder* renderEncoder,
                                           UniformBufferPtr cameraUBO,
                                           GraphicsPipelinePtr terrainGBufferPSO,
                                           const Frustumf* frustum)
{
    // 准备 GPU 路径数据（CPU 视锥体剔除 + 可见 PatchMeta SSBO）
    PrepareGPUPathData(frustum);

    uint32_t visibleCount = mQuadTreeTerrain->GetVisiblePatchMetaCount();
    if (visibleCount == 0)
        return;

    auto templateVB = mQuadTreeTerrain->GetTemplateVB();
    auto templateIB = mQuadTreeTerrain->GetTemplateIB();
    auto visiblePatchMeta = mQuadTreeTerrain->GetVisiblePatchMetaBuffer();
    auto heightmapTexture = mQuadTreeTerrain->GetHeightMapTexture();

    if (!templateVB || !templateIB || !visiblePatchMeta || !heightmapTexture)
        return;

    // ---- 绑定 PSO 和共享状态 ----
    renderEncoder->SetGraphicsPipeline(terrainGBufferPSO);

    if (mWireframe)
    {
        renderEncoder->SetFillMode(FillModeWireframe);
    }

    // 绑定 UBOs
    renderEncoder->SetVertexUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetVertexUniformBuffer("cbTerrain", mTerrainParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    renderEncoder->SetFragmentUniformBuffer("cbPerCamera", cameraUBO);

    // 绑定 PatchMeta SSBO 到顶点阶段（VS 读取 gPatchMeta[instanceID]）
    renderEncoder->SetStorageBuffer("gPatchMeta", visiblePatchMeta,
        RenderCore::ShaderStage_Vertex);

    // 绑定高度图纹理 + 采样器
    RenderCore::SamplerDesc heightmapSamplerDesc(
        RenderCore::MAG_LINEAR, RenderCore::MIN_LINEAR,
        RenderCore::CLAMP_TO_EDGE, RenderCore::CLAMP_TO_EDGE);
    auto heightmapSampler = RenderCore::GetRenderDevice()->CreateSamplerWithDescriptor(heightmapSamplerDesc);
    renderEncoder->SetVertexTextureAndSampler("gHeightmap", heightmapTexture, heightmapSampler);

    // 绑定模板网格顶点缓冲区
    renderEncoder->SetVertexBuffer(templateVB, 0, 0);

    // 材质纹理
    if (!BindMaterialTextures(renderEncoder))
        return;

    // ---- 实例化绘制：每个可见 patch 一个实例 ----
    renderEncoder->DrawIndexedInstancePrimitives(
        PrimitiveMode_TRIANGLES,
        384,          // 9x9 模板网格的索引数（8*8*6）
        templateIB,
        0,             // indexBufferOffset
        0,             // firstInstance
        visibleCount,  // instanceCount = 可见 patch 数量
        IndexType_UInt // 模板索引为 32 位
    );
}

//=============================================================================
// GPU 驱动渲染路径（仅深度）
//=============================================================================

void TerrainComponent::RenderDepthOnly(RenderEncoder* renderEncoder,
                                        UniformBufferPtr cameraUBO,
                                        UniformBufferPtr objectUBO,
                                        GraphicsPipelinePtr terrainDepthPSO,
                                        const Frustumf* frustum)
{
    if (!mQuadTreeTerrain || !renderEncoder || !terrainDepthPSO)
        return;

    // 推进帧索引并上传 SSBO 到 GPU（必须在 vkWaitForFences 之后，每帧仅执行一次）
    FlushFrameData();

    // 路径选择：Mesh Shader > GPU 剔除 > CPU 实例化
    if (IsUsingMeshShader())
    {
        // Mesh Shader 路径：TS 剔除 + MS 生成网格 + DrawMeshTasks
        RenderDepthMS(renderEncoder, cameraUBO);
    }
    else if (mUseGPUCulling && mCullPass && mLastCullOutput.indirectArgsBuffer)
    {
        // GPU 剔除路径：Indirect Draw
        RenderDepthGPUCulled(renderEncoder, cameraUBO, terrainDepthPSO);
    }
    else
    {
        // CPU 实例化绘制路径
        RenderDepthCPUInstanced(renderEncoder, cameraUBO, terrainDepthPSO, frustum);
    }
}

//=============================================================================
// 仅深度 GPU 剔除路径（Indirect Draw）
//=============================================================================

void TerrainComponent::RenderDepthGPUCulled(RenderEncoder* renderEncoder,
                                             UniformBufferPtr cameraUBO,
                                             GraphicsPipelinePtr terrainDepthPSO)
{
    auto templateIB = mQuadTreeTerrain->GetTemplateIB();
    auto heightmapTexture = mQuadTreeTerrain->GetHeightMapTexture();
    if (!templateIB || !heightmapTexture)
        return;

    EnsureTerrainUBO();

    renderEncoder->SetGraphicsPipeline(terrainDepthPSO);
    if (mWireframe)
        renderEncoder->SetFillMode(FillModeWireframe);

    renderEncoder->SetVertexUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetVertexUniformBuffer("cbTerrain", mTerrainParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    renderEncoder->SetFragmentUniformBuffer("cbPerCamera", cameraUBO);

    renderEncoder->SetStorageBuffer("gPatchMeta", mLastCullOutput.visiblePatchMetaBuffer,
        RenderCore::ShaderStage_Vertex);

    RenderCore::SamplerDesc heightmapSamplerDesc(
        RenderCore::MAG_LINEAR, RenderCore::MIN_LINEAR,
        RenderCore::CLAMP_TO_EDGE, RenderCore::CLAMP_TO_EDGE);
    auto heightmapSampler = RenderCore::GetRenderDevice()->CreateSamplerWithDescriptor(heightmapSamplerDesc);
    renderEncoder->SetVertexTextureAndSampler("gHeightmap", heightmapTexture, heightmapSampler);

    renderEncoder->SetVertexBuffer(mQuadTreeTerrain->GetTemplateVB(), 0, 0);

    DrawGPUCulledPatches(renderEncoder, templateIB);
}

//=============================================================================
// 高度位移后的地形反馈与深度绘制共用模板网格
//=============================================================================

void TerrainComponent::RenderFeedback(RenderEncoder* encoder, UniformBufferPtr cameraUBO, GraphicsPipelinePtr pipeline)
{
    if (!mColorVT || !mQuadTreeTerrain || !encoder || !pipeline)
        return;
    // Feedback uses the same displaced template even when the main pass uses mesh shaders.
    FlushFrameData();
    RenderDepthCPUInstanced(encoder, cameraUBO, pipeline, nullptr, mColorVT->GetFeedbackUBO());
}

void TerrainComponent::RenderDepthCPUInstanced(RenderEncoder* renderEncoder,
                                                UniformBufferPtr cameraUBO,
                                                GraphicsPipelinePtr terrainDepthPSO,
                                                const Frustumf* frustum,
                                                UniformBufferPtr feedbackUBO)
{
    // GPU culling and mesh shaders already uploaded the full patch list. Avoid
    // rebuilding a second CPU-visible list just for the low-resolution pass.
    const bool useAllPatches = feedbackUBO && !mGPUPathDataPrepared;
    if (useAllPatches)
        EnsureTerrainUBO();
    else
        PrepareGPUPathData(frustum);

    uint32_t visibleCount = useAllPatches ? mQuadTreeTerrain->GetPatchMetaCount()
                                         : mQuadTreeTerrain->GetVisiblePatchMetaCount();
    if (visibleCount == 0)
        return;

    auto templateVB = mQuadTreeTerrain->GetTemplateVB();
    auto templateIB = mQuadTreeTerrain->GetTemplateIB();
    auto visiblePatchMeta = useAllPatches ? mQuadTreeTerrain->GetPatchMetaBuffer()
                                         : mQuadTreeTerrain->GetVisiblePatchMetaBuffer();
    auto heightmapTexture = mQuadTreeTerrain->GetHeightMapTexture();

    if (!templateVB || !templateIB || !visiblePatchMeta || !heightmapTexture)
        return;

    renderEncoder->SetGraphicsPipeline(terrainDepthPSO);

    if (mWireframe)
    {
        renderEncoder->SetFillMode(FillModeWireframe);
    }

    renderEncoder->SetVertexUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetVertexUniformBuffer("cbTerrain", mTerrainParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    if (feedbackUBO)
        renderEncoder->SetFragmentUniformBuffer("cbVTFeedback", feedbackUBO);
    else
        renderEncoder->SetFragmentUniformBuffer("cbPerCamera", cameraUBO);

    renderEncoder->SetStorageBuffer("gPatchMeta", visiblePatchMeta,
        RenderCore::ShaderStage_Vertex);

    RenderCore::SamplerDesc heightmapSamplerDesc(
        RenderCore::MAG_LINEAR, RenderCore::MIN_LINEAR,
        RenderCore::CLAMP_TO_EDGE, RenderCore::CLAMP_TO_EDGE);
    auto heightmapSampler = RenderCore::GetRenderDevice()->CreateSamplerWithDescriptor(heightmapSamplerDesc);
    renderEncoder->SetVertexTextureAndSampler("gHeightmap", heightmapTexture, heightmapSampler);

    renderEncoder->SetVertexBuffer(templateVB, 0, 0);

    renderEncoder->DrawIndexedInstancePrimitives(
        PrimitiveMode_TRIANGLES,
        384,
        templateIB,
        0,
        0,
        visibleCount,
        IndexType_UInt // 模板索引为 32 位
    );
}

//=============================================================================
// Mesh Shader 渲染路径（G-Buffer）
//=============================================================================

void TerrainComponent::RenderMS(RenderEncoder* renderEncoder,
                                UniformBufferPtr cameraUBO)
{
    if (!mTerrainMSPipeline)
        return;

    auto allPatchMeta = mQuadTreeTerrain->GetPatchMetaBuffer();
    uint32_t totalPatchCount = mQuadTreeTerrain->GetPatchMetaCount();
    if (!allPatchMeta || totalPatchCount == 0)
        return;

    auto heightmapTexture = mQuadTreeTerrain->GetHeightMapTexture();
    if (!heightmapTexture)
        return;

    EnsureTerrainUBO();
    EnsureCullParamsUBO();

    // ---- 绑定 Mesh Pipeline ----
    renderEncoder->SetGraphicsPipeline(mTerrainMSPipeline);
    if (mWireframe)
        renderEncoder->SetFillMode(FillModeWireframe);

    // UBOs: Task stage 需要 cbPerCamera（视锥体提取）和 cbTerrainCull（剔除参数）
    renderEncoder->SetTaskUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetTaskUniformBuffer("cbTerrainCull", mCullParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    
    renderEncoder->SetMeshUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetMeshUniformBuffer("cbTerrain", mTerrainParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    renderEncoder->SetMeshUniformBuffer("cbTerrainCull", mCullParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    renderEncoder->SetFragmentUniformBuffer("cbPerCamera", cameraUBO);

    // PatchMeta SSBO → Task + Mesh 阶段（TS 读取做剔除，MS 读取生成顶点）
    renderEncoder->SetStorageBuffer("gPatchMeta", allPatchMeta,
        RenderCore::ShaderStage_Task);
    renderEncoder->SetStorageBuffer("gPatchMeta", allPatchMeta,
        RenderCore::ShaderStage_Mesh);

    // 高度图纹理 → Mesh 阶段采样
    RenderCore::SamplerDesc heightmapSamplerDesc(
        RenderCore::MAG_LINEAR, RenderCore::MIN_LINEAR,
        RenderCore::CLAMP_TO_EDGE, RenderCore::CLAMP_TO_EDGE);
    auto heightmapSampler = RenderCore::GetRenderDevice()->CreateSamplerWithDescriptor(heightmapSamplerDesc);
    renderEncoder->SetMeshTextureAndSampler("gHeightmap", heightmapTexture, heightmapSampler);

    // 材质漫反射纹理 → Fragment 阶段
    if (!BindMaterialTextures(renderEncoder))
        return;

    // ---- DrawMeshTasks：从 PSO 查询 TS threadgroup size 动态计算 dispatch 数 ----
    const uint32_t* taskGroupSizes = mTerrainMSPipeline->GetTaskThreadgroupSize();
    uint32_t tgX = taskGroupSizes[0];
    renderEncoder->DrawMeshTasks((totalPatchCount + tgX - 1) / tgX, 1, 1);
}

//=============================================================================
// Mesh Shader 渲染路径（仅深度）
//=============================================================================

void TerrainComponent::RenderDepthMS(RenderEncoder* renderEncoder,
                                     UniformBufferPtr cameraUBO)
{
    if (!mTerrainDepthMSPipeline)
        return;

    auto allPatchMeta = mQuadTreeTerrain->GetPatchMetaBuffer();
    uint32_t totalPatchCount = mQuadTreeTerrain->GetPatchMetaCount();
    if (!allPatchMeta || totalPatchCount == 0)
        return;

    auto heightmapTexture = mQuadTreeTerrain->GetHeightMapTexture();
    if (!heightmapTexture)
        return;

    EnsureTerrainUBO();
    EnsureCullParamsUBO();

    // ---- 绑定 Mesh Pipeline（深度专用）----
    renderEncoder->SetGraphicsPipeline(mTerrainDepthMSPipeline);
    if (mWireframe)
        renderEncoder->SetFillMode(FillModeWireframe);

    // UBOs
    renderEncoder->SetTaskUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetTaskUniformBuffer("cbTerrainCull", mCullParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    
    renderEncoder->SetMeshUniformBuffer("cbPerCamera", cameraUBO);
    renderEncoder->SetMeshUniformBuffer("cbTerrain", mTerrainParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);
    renderEncoder->SetMeshUniformBuffer("cbTerrainCull", mCullParamsUBOs[mQuadTreeTerrain->GetFrameIndex() % kFrameInFlightCount]);

    // PatchMeta SSBO → Task + Mesh
    renderEncoder->SetStorageBuffer("gPatchMeta", allPatchMeta,
        RenderCore::ShaderStage_Task);
    renderEncoder->SetStorageBuffer("gPatchMeta", allPatchMeta,
        RenderCore::ShaderStage_Mesh);

    // 高度图纹理 → Mesh 阶段
    RenderCore::SamplerDesc heightmapSamplerDesc(
        RenderCore::MAG_LINEAR, RenderCore::MIN_LINEAR,
        RenderCore::CLAMP_TO_EDGE, RenderCore::CLAMP_TO_EDGE);
    auto heightmapSampler = RenderCore::GetRenderDevice()->CreateSamplerWithDescriptor(heightmapSamplerDesc);
    renderEncoder->SetMeshTextureAndSampler("gHeightmap", heightmapTexture, heightmapSampler);

    // ---- DrawMeshTasks：从 PSO 查询 TS threadgroup size 动态计算 dispatch 数 ----
    const uint32_t* taskGroupSizes = mTerrainDepthMSPipeline->GetTaskThreadgroupSize();
    uint32_t tgX = taskGroupSizes[0];
    renderEncoder->DrawMeshTasks((totalPatchCount + tgX - 1) / tgX, 1, 1);
}

//=============================================================================
// 访问器
//=============================================================================

float TerrainComponent::GetHeight(float worldX, float worldZ) const
{
    if (!mQuadTreeTerrain)
        return 0.0f;
    return mQuadTreeTerrain->GetHeight(worldX, worldZ);
}

void TerrainComponent::SetLODDistanceFactor(float factor)
{
    if (mQuadTreeTerrain)
        mQuadTreeTerrain->SetLODDistanceFactor(factor);
}

void TerrainComponent::SetSSEThreshold(float threshold)
{
    if (mQuadTreeTerrain)
        mQuadTreeTerrain->SetSSEThreshold(threshold);
}

void TerrainComponent::SetWireframe(bool wireframe)
{
    mWireframe = wireframe;
}

bool TerrainComponent::IsUsingMeshShader() const 
{ 
    return (mUseMeshShader && mTerrainMSPipeline != nullptr) || (mUseMeshShader && mTerrainDepthMSPipeline != nullptr);
}

/**
* 设置 Mesh Shader 管线（由 GBufferRenderer / DepthRenderer 在渲染前注入）。
*/
void TerrainComponent::SetTerrainMSPipeline(GraphicsPipelinePtr pipeline) 
{ 
    mTerrainMSPipeline = pipeline; 
}

void TerrainComponent::SetTerrainDepthMSPipeline(GraphicsPipelinePtr pipeline) 
{ 
    mTerrainDepthMSPipeline = pipeline; 
}

//=============================================================================
// GPU 剔除开关
//=============================================================================

void TerrainComponent::SetUseGPUCulling(bool enable)
{
    mUseGPUCulling = enable;

    if (enable && !mCullPass)
    {
        mCullPass = std::make_shared<TerrainCullPass>();
        if (!mCullPass->Initialize())
        {
            LOG_ERROR("TerrainComponent: TerrainCullPass init failed, fallback to CPU cull");
            mCullPass.reset();
            mUseGPUCulling = false;
        }
    }

    LOG_INFO("TerrainComponent: GPU cull %s", enable ? "enabled" : "disabled (use CPU instanced draw)");
}

//=============================================================================
// DispatchGPUCull - 执行 GPU Compute Shader 剔除（在 Render 之前调用）
//=============================================================================

void TerrainComponent::DispatchGPUCull(CommandBufferPtr commandBuffer,
                                        const mathutil::Matrix4x4f& vpMatrix,
                                        RenderCore::UniformBufferPtr cameraUBO)
{
    if (!mUseGPUCulling || !mCullPass || !mCullPass->IsInitialized() || !mQuadTreeTerrain)
    {
        // 清除缓存输出，使 Render() 回退到 CPU 路径
        mLastCullOutput = {};
        return;
    }

    // The cull pass and both draw passes must read the same frame's PatchMeta.
    FlushFrameData();
    auto allPatchMeta = mQuadTreeTerrain->GetPatchMetaBuffer();
    uint32_t totalPatchCount = mQuadTreeTerrain->GetPatchMetaCount();

    const auto templateIB = mQuadTreeTerrain->GetTemplateIB();
    if (!allPatchMeta || totalPatchCount == 0 || !templateIB)
    {
        mLastCullOutput = {};
        return;
    }

    EnsureTerrainUBO();

    const TerrainCullParams params{
        totalPatchCount, mQuadTreeTerrain->GetHeightRange(), templateIB->GetSize() / uint32_t(sizeof(uint32_t))
    };

    // 分发 compute shader 剔除
    uint32_t frameIndex = mQuadTreeTerrain->GetFrameIndex();
    mLastCullOutput = mCullPass->DispatchCull(commandBuffer, params, allPatchMeta, cameraUBO, frameIndex);

    LOG_DEBUG("TerrainComponent::DispatchGPUCull: %u patches, indirect args buffer %s",
              totalPatchCount,
              mLastCullOutput.indirectArgsBuffer ? "ready" : "FAILED");
}

//=============================================================================
// DispatchCullViaFrameGraph - FrameGraph 集成的 GPU 剔除（推荐方式）
//=============================================================================

void TerrainComponent::DispatchCullViaFrameGraph(FrameGraph& frameGraph,
                                                   CommandBufferPtr commandBuffer,
                                                   const mathutil::Matrix4x4f& vpMatrix,
                                                   RenderCore::UniformBufferPtr cameraUBO)
{
    if (!mUseGPUCulling || !mCullPass || !mCullPass->IsInitialized() || !mQuadTreeTerrain)
    {
        mLastCullOutput = {};
        return;
    }

    FlushFrameData();
    auto allPatchMeta = mQuadTreeTerrain->GetPatchMetaBuffer();
    uint32_t totalPatchCount = mQuadTreeTerrain->GetPatchMetaCount();

    const auto templateIB = mQuadTreeTerrain->GetTemplateIB();
    if (!allPatchMeta || totalPatchCount == 0 || !templateIB)
    {
        mLastCullOutput = {};
        return;
    }

    EnsureTerrainUBO();

    const TerrainCullParams params{
        totalPatchCount, mQuadTreeTerrain->GetHeightRange(), templateIB->GetSize() / uint32_t(sizeof(uint32_t))
    };

    // 注册到 FrameGraph 作为 Compute Pass
    uint32_t frameIndex = mQuadTreeTerrain->GetFrameIndex();
    mLastCullOutput = mCullPass->AddToFrameGraph(
        "TerrainCull", frameGraph, commandBuffer, params, allPatchMeta, cameraUBO, frameIndex);

    LOG_DEBUG("TerrainComponent::DispatchCullViaFrameGraph: %u patches registered to FrameGraph",
              totalPatchCount);
}

//=============================================================================
// BindMaterialTextures - 共享材质纹理绑定（DRY 辅助函数）
//=============================================================================

bool TerrainComponent::BindMaterialTextures(RenderEncoder* renderEncoder)
{
    const auto device = RenderCore::GetRenderDevice();
    if (mColorVT)
    {
        const RenderCore::SamplerDesc linear(RenderCore::MAG_LINEAR, RenderCore::MIN_LINEAR,
            RenderCore::CLAMP_TO_EDGE, RenderCore::CLAMP_TO_EDGE);
        renderEncoder->SetFragmentUniformBuffer("cbVTInfo", mColorVT->GetVTInfoUBO());
        renderEncoder->SetFragmentTextureAndSampler("pageTable", mColorVT->GetPageTableTexture(),
            mColorVT->GetPageTableSampler());
        renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", mColorVT->GetAtlasTexture(),
            device->CreateSamplerWithDescriptor(linear));
        return true;
    }

    // A plain texture uses the same pipeline. Keep all reflected resources bound.
    if (!mDisabledVTInfo || !mEmptyPageTable)
    {
        const VTInfoBufferData disabled{};
        mDisabledVTInfo = device->CreateUniformBufferWithSize(sizeof(disabled));
        mEmptyPageTable = device->CreateTexture2D(RenderCore::kTexFormatR32Uint,
            RenderCore::TextureUsage::TextureUsageShaderRead, 1, 1, 1);
        if (!mDisabledVTInfo || !mEmptyPageTable || !mEmptyPageTable->IsValid())
        {
            mEmptyPageTable.reset();
            return false;
        }
        mDisabledVTInfo->SetData(&disabled, 0, sizeof(disabled));
        const uint32_t empty = 0;
        mEmptyPageTable->ReplaceRegionSync(RenderCore::Rect2D(0, 0, 1, 1), 0,
            reinterpret_cast<const uint8_t*>(&empty), sizeof(empty));
    }
    renderEncoder->SetFragmentUniformBuffer("cbVTInfo", mDisabledVTInfo);
    renderEncoder->SetFragmentTextureAndSampler("pageTable", mEmptyPageTable, nullptr);
    auto diffuseSlot = mMaterial->GetTextureSlot("diffuseTexture");
    if (!diffuseSlot || !diffuseSlot->texture)
        return false;
    RenderCore::SamplerDesc desc = diffuseSlot->samplerDesc;
    desc.filterMin = RenderCore::MIN_LINEAR;
    desc.filterMip = RenderCore::MIN_LINEAR_MIPMAP_LINEAR;
    desc.anisotropyLog2 = 2;
    desc.wrapS = desc.wrapT = RenderCore::REPEAT;
    renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", diffuseSlot->texture,
        device->CreateSamplerWithDescriptor(desc));
    return true;
}

NS_RENDERSYSTEM_END
