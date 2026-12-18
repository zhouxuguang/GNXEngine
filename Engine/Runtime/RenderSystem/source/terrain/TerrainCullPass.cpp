//
//  TerrainCullPass.cpp
//  GNXEngine
//
//  GPU Compute Shader 地形剔除 Pass 实现
//  可见 PatchMeta 紧凑排列，间接命令的 instanceCount 记录可见数量。
//

#include "terrain/TerrainCullPass.h"
#include "terrain/QuadTreeTerrain.h"
#include "ShaderAssetLoader.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/ComputeEncoder.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"   // SCOPED_DEBUGMARKER_EVENT, CommandBufferPtr
#include "Runtime/RenderCore/include/RCBuffer.h"        // RCBufferDesc
#include "Runtime/BaseLib/include/LogService.h"         // LOG_ERROR, LOG_INFO, LOG_WARN, LOG_DEBUG

USING_NS_RENDERCORE

NS_RENDERSYSTEM_BEGIN

//=============================================================================
// cbTerrainCull: 匹配着色器中 cbuffer cbTerrainCull 的布局（TerrainCommon.hlsl）
//=============================================================================

struct cbTerrainCull
{
    uint32_t patchCount;    // gPatchMeta 数组长度
    float    maxHeight;     // 地形最大高度（AABB Y 轴上界）
    uint32_t pad0;
    uint32_t pad1;
};

//=============================================================================
// Initialize the draw arguments before the GPU increments instanceCount.
//=============================================================================

static bool InitializeIndirectArgs(const RCBufferPtr& buffer, uint32_t indexCount)
{
    void* mapped = buffer->Map();
    if (!mapped)
        return false;

    const DrawIndexedIndirectCommand draw{indexCount, 0, 0, 0, 0};
    memcpy(mapped, &draw, sizeof(draw));
    buffer->Unmap();
    return true;
}

//=============================================================================
// Construction / Destruction
//=============================================================================

TerrainCullPass::TerrainCullPass()
{
}

TerrainCullPass::~TerrainCullPass()
{
    FreeGPUResources();
}

//=============================================================================
// Initialize
//=============================================================================

bool TerrainCullPass::Initialize()
{
    if (mInitialized)
        return true;

    CreateCullPipeline();
    if (!mCullPipeline)
        return false;

    // 创建参数 UBO（每帧一个，避免跨帧 SetData 竞态）
    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        mCullParamsUBOs[i] = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbTerrainCull));
        if (!mCullParamsUBOs[i])
        {
            LOG_ERROR("TerrainCullPass: Failed to create params UBO for frame %u", i);
            return false;
        }
    }

    mInitialized = true;
    LOG_INFO("TerrainCullPass: Initialized successfully");
    return true;
}

//=============================================================================
// CreateCullPipeline
//=============================================================================

void TerrainCullPass::CreateCullPipeline()
{
    ShaderAssetString shaderAsset = LoadShaderAsset("TerrainCull");

    if (shaderAsset.computeShader)
        mCullPipeline = GetRenderDevice()->CreateComputePipeline(*shaderAsset.computeShader);

    if (!mCullPipeline)
    {
        LOG_ERROR("TerrainCullPass: Failed to create compute pipeline from TerrainCull.shader");
        return;
    }

    LOG_INFO("TerrainCullPass: Compute pipeline created from TerrainCull.shader");
}

void TerrainCullPass::EnsureIndirectArgsBuffer(uint32_t frameIndex)
{
    auto& buffer = mIndirectArgsBuffers[frameIndex];
    if (buffer)
        return;

    const RCBufferDesc desc(sizeof(DrawIndexedIndirectCommand),
        RCBufferUsage::StorageBuffer | RCBufferUsage::IndirectBuffer, StorageModeShared);
    auto created = GetRenderDevice()->CreateBuffer(desc);
    if (created && created->IsValid())
    {
        const auto name = "TerrainCull_IndirectArgs_F" + std::to_string(frameIndex);
        created->SetName(name.c_str());
        buffer = std::move(created);
    }
}

void TerrainCullPass::EnsureVisiblePatchMetaBuffer(uint32_t count, uint32_t frameIndex)
{
    auto& buffer = mVisiblePatchMetaBuffers[frameIndex];
    const uint32_t size = count * sizeof(PatchMeta);
    if (buffer && buffer->GetSize() >= size)
        return;

    const RCBufferDesc desc(size, RCBufferUsage::StorageBuffer, StorageModePrivate);
    auto created = GetRenderDevice()->CreateBuffer(desc);
    if (created && created->IsValid())
    {
        const auto name = "TerrainCull_VisiblePatchMeta_F" + std::to_string(frameIndex);
        created->SetName(name.c_str());
        mRetiredVisiblePatchMetaBuffer = std::move(buffer);
        buffer = std::move(created);
    }
}

//=============================================================================
// DispatchCull - 独立执行 GPU 剔除（不需要 FrameGraph)
//=============================================================================

TerrainCullOutput TerrainCullPass::DispatchCull(
    CommandBufferPtr commandBuffer,
    const TerrainCullParams& params,
    RenderCore::RCBufferPtr patchMetaSSBO,
    RenderCore::UniformBufferPtr cameraUBO,
    uint32_t frameIndex)
{
    uint32_t fi = frameIndex % kFrameInFlightCount;

    if (!mInitialized || !commandBuffer || !cameraUBO || !patchMetaSSBO ||
        params.indexCount == 0 || params.patchCount == 0 ||
        params.patchCount > patchMetaSSBO->GetSize() / sizeof(PatchMeta))
        return {};

    EnsureIndirectArgsBuffer(fi);
    EnsureVisiblePatchMetaBuffer(params.patchCount, fi);

    const auto& indirectArgs = mIndirectArgsBuffers[fi];
    const auto& visiblePatchMeta = mVisiblePatchMetaBuffers[fi];

    if (!indirectArgs || !visiblePatchMeta ||
        visiblePatchMeta->GetSize() < params.patchCount * sizeof(PatchMeta) ||
        !InitializeIndirectArgs(indirectArgs, params.indexCount))
    {
        LOG_WARN("TerrainCullPass::DispatchCull: Missing required resources, skipping");
        return {};
    }

    const auto& cullParamsUBO = mCullParamsUBOs[fi];

    commandBuffer->ResourceBarrier(patchMetaSSBO, ResourceAccessType::ShaderRead);
    commandBuffer->ResourceBarrier(indirectArgs, ResourceAccessType::ComputeShaderWrite);
    commandBuffer->ResourceBarrier(visiblePatchMeta, ResourceAccessType::ComputeShaderWrite);

    // ---- 创建 Compute Encoder ----
    ComputeEncoderPtr computeEncoder = commandBuffer->CreateComputeEncoder();
    if (!computeEncoder)
    {
        LOG_ERROR("TerrainCullPass::DispatchCull: Failed to create compute encoder");
        return {};
    }

    float debugColor[4] = {0.2f, 0.8f, 0.2f, 1.0f};
    SCOPED_DEBUGMARKER_EVENT(commandBuffer, "TerrainCull_Dispatch", debugColor);

    // ---- 绑定 Compute Pipeline ----
    computeEncoder->SetComputePipeline(mCullPipeline);

    // ---- 设置参数 UBO（patchCount + maxHeight）----
    cbTerrainCull cullParams;
    memset(&cullParams, 0, sizeof(cullParams));
    cullParams.patchCount = params.patchCount;
    cullParams.maxHeight  = params.maxHeight;
    cullParamsUBO->SetData(&cullParams, 0, sizeof(cullParams));
    computeEncoder->SetUniformBuffer("cbTerrainCull", cullParamsUBO);

    // ---- 绑定相机参数（cbPerCamera 提供 frustumPlanes 给 shader）----
    if (cameraUBO)
        computeEncoder->SetUniformBuffer("cbPerCamera", cameraUBO);

    // ---- 绑定 PatchMeta SSBO（输入）----
    computeEncoder->SetStorageBuffer("gPatchMeta", patchMetaSSBO);

    // ---- 输出间接绘制命令和可见 PatchMeta ----
    computeEncoder->SetStorageBuffer("gIndirectArgs", indirectArgs);
    computeEncoder->SetStorageBuffer("gVisiblePatchMeta", visiblePatchMeta);

    // ---- Dispatch：[numthreads(128,1,1)] ----
    uint32_t threadGroupsX = (params.patchCount + 127) / 128;
    computeEncoder->Dispatch(threadGroupsX, 1, 1);

    // ---- 结束编码 ----
    computeEncoder->EndEncode();

    // ---- 插入管线屏障：Compute Shader 写入 → Indirect Draw 读取 ----
    commandBuffer->ResourceBarrier(indirectArgs, RenderCore::ResourceAccessType::IndirectCommandRead);
    commandBuffer->ResourceBarrier(visiblePatchMeta, RenderCore::ResourceAccessType::ShaderRead);

    LOG_DEBUG("TerrainCullPass::DispatchCull: Dispatched %u thread groups for %u patches (frame %u)",
              threadGroupsX, params.patchCount, fi);

    return { indirectArgs, visiblePatchMeta };
}

//=============================================================================
// AddToFrameGraph - 添加 Compute Shader 剔除 Pass 到 FrameGraph
//=============================================================================

TerrainCullOutput TerrainCullPass::AddToFrameGraph(
    const std::string& passName,
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const TerrainCullParams& params,
    RenderCore::RCBufferPtr patchMetaSSBO,
    RenderCore::UniformBufferPtr cameraUBO,
    uint32_t frameIndex)
{
    uint32_t fi = frameIndex % kFrameInFlightCount;

    if (!mInitialized || !commandBuffer || !cameraUBO || !patchMetaSSBO ||
        params.indexCount == 0 || params.patchCount == 0 ||
        params.patchCount > patchMetaSSBO->GetSize() / sizeof(PatchMeta))
        return {};

    EnsureIndirectArgsBuffer(fi);
    EnsureVisiblePatchMetaBuffer(params.patchCount, fi);

    const auto& indirectArgs = mIndirectArgsBuffers[fi];
    const auto& visiblePatchMeta = mVisiblePatchMetaBuffers[fi];

    if (!indirectArgs || !visiblePatchMeta ||
        visiblePatchMeta->GetSize() < params.patchCount * sizeof(PatchMeta) ||
        !InitializeIndirectArgs(indirectArgs, params.indexCount))
    {
        LOG_WARN("TerrainCullPass: Missing required resources, skipping cull pass");
        return {};
    }

    // 定义 Pass 数据结构
    struct CullPassData
    {
    };

    // 添加 Compute Pass 到 FrameGraph
    frameGraph.AddPass<CullPassData>(
        passName,
        [&](FrameGraph::Builder& builder, CullPassData& passData)
        {
            builder.SetSideEffect();
            builder.EnableAsyncCompute(false);
        },
        [this, fi, params, patchMetaSSBO, cameraUBO, commandBuffer, indirectArgs, visiblePatchMeta](const CullPassData&, FrameGraphPassResources& resources, void*)
        {
            const auto& cullParamsUBO = mCullParamsUBOs[fi];

            float debugColor[4] = {0.2f, 0.8f, 0.2f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);

            commandBuffer->ResourceBarrier(patchMetaSSBO, ResourceAccessType::ShaderRead);
            commandBuffer->ResourceBarrier(indirectArgs, ResourceAccessType::ComputeShaderWrite);
            commandBuffer->ResourceBarrier(visiblePatchMeta, ResourceAccessType::ComputeShaderWrite);
            ComputeEncoderPtr computeEncoder = commandBuffer->CreateComputeEncoder();
            if (!computeEncoder)
            {
                LOG_ERROR("TerrainCullPass: Failed to create compute encoder");
                return;
            }

            // ---- 绑定 Compute Pipeline ----
            computeEncoder->SetComputePipeline(mCullPipeline);

            // ---- 设置参数 UBO ----
            cbTerrainCull cullParams;
            memset(&cullParams, 0, sizeof(cullParams));
            cullParams.patchCount = params.patchCount;
            cullParams.maxHeight  = params.maxHeight;
            cullParamsUBO->SetData(&cullParams, 0, sizeof(cullParams));
            computeEncoder->SetUniformBuffer("cbTerrainCull", cullParamsUBO);

            // ---- 绑定相机参数（cbPerCamera 提供 frustumPlanes）----
            if (cameraUBO)
                computeEncoder->SetUniformBuffer("cbPerCamera", cameraUBO);

            // ---- 绑定 SSBOs ----
            computeEncoder->SetStorageBuffer("gPatchMeta", patchMetaSSBO);
            computeEncoder->SetStorageBuffer("gIndirectArgs", indirectArgs);
            computeEncoder->SetStorageBuffer("gVisiblePatchMeta", visiblePatchMeta);

            // ---- Dispatch ----
            uint32_t threadGroupsX = (params.patchCount + 127) / 128;
            computeEncoder->Dispatch(threadGroupsX, 1, 1);

            computeEncoder->EndEncode();

            // 管线屏障：Compute Shader 写入 → Indirect Draw 读取
            commandBuffer->ResourceBarrier(indirectArgs, RenderCore::ResourceAccessType::IndirectCommandRead);
            commandBuffer->ResourceBarrier(visiblePatchMeta, RenderCore::ResourceAccessType::ShaderRead);
        }
    );

    return { indirectArgs, visiblePatchMeta };
}

//=============================================================================
// FreeGPUResources
//=============================================================================

void TerrainCullPass::FreeGPUResources()
{
    mCullPipeline.reset();
    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        mCullParamsUBOs[i].reset();
        mIndirectArgsBuffers[i].reset();
        mVisiblePatchMetaBuffers[i].reset();
    }
    mRetiredVisiblePatchMetaBuffer.reset();
    mInitialized = false;
}

NS_RENDERSYSTEM_END
