//
//  SceneCullingPass.cpp
//  GNXEngine
//
//  静态网格 GPU 两阶段 Hi-Z 遮挡剔除 Pass 实现。
//

#include "SceneCullingPass.h"
#include "DepthRenderer.h"          // DepthMeshItem
#include "HiZPass.h"                // kMaxHiZLevels
#include "ShaderAssetLoader.h"
#include "BuildSetting.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/ComputeEncoder.h"
#include "Runtime/MathUtil/include/Frustum.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "Runtime/MathUtil/include/SimdMath.h"
#include "Runtime/MathUtil/include/AABB.h"
#include "Runtime/BaseLib/include/LogService.h"
#include <algorithm>
#include <limits>
#include <cstring>
#include <cstdlib>

USING_NS_RENDERCORE

NS_RENDERSYSTEM_BEGIN

namespace
{
// 将局部 AABB 的 8 个角点变换到世界空间并重新拟合为世界 AABB。
void TransformBounds(const mathutil::Vector3f& mn, const mathutil::Vector3f& mx,
                     const mathutil::Matrix4x4f& m,
                     mathutil::Vector3f& outMin, mathutil::Vector3f& outMax)
{
    const mathutil::Vector3f corners[8] = {
        {mn.x, mn.y, mn.z}, {mx.x, mn.y, mn.z},
        {mn.x, mx.y, mn.z}, {mx.x, mx.y, mn.z},
        {mn.x, mn.y, mx.z}, {mx.x, mn.y, mx.z},
        {mn.x, mx.y, mx.z}, {mx.x, mx.y, mx.z},
    };

    const float kInf = std::numeric_limits<float>::max();
    outMin = mathutil::Vector3f(kInf, kInf, kInf);
    outMax = mathutil::Vector3f(-kInf, -kInf, -kInf);

    for (int i = 0; i < 8; ++i)
    {
        const mathutil::Vector3f p = m * corners[i];
        outMin.x = std::min(outMin.x, p.x);
        outMin.y = std::min(outMin.y, p.y);
        outMin.z = std::min(outMin.z, p.z);
        outMax.x = std::max(outMax.x, p.x);
        outMax.y = std::max(outMax.y, p.y);
        outMax.z = std::max(outMax.z, p.z);
    }
}

bool OcclusionStatsEnabled()
{
    static const bool enabled = []() {
        const char* value = std::getenv("GNX_OCCLUSION_STATS");
        return value && value[0] != '0';
    }();
    return enabled;
}
} // namespace

SceneCullingPass::SceneCullingPass()
{
    // 环境变量开关：GNX_OCCLUSION_CULL=0 关闭两阶段遮挡剔除（仅保留视锥剔除，便于 A/B 对比）
    const char* occlusion = std::getenv("GNX_OCCLUSION_CULL");
    mOcclusionEnabled = (!occlusion || occlusion[0] != '0') && BuildSetting::mUseReverseZ;
}

SceneCullingPass::~SceneCullingPass()
{
    FreeGPUResources();
}

bool SceneCullingPass::Initialize()
{
    if (mInitialized)
        return true;

    CreateCullPipeline();
    if (!mCullPipeline)
        return false;

    CreateHzbPipeline();

    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        mCullParamsUBOs[i] = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbSceneCull));
        mLateParamsUBOs[i] = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbSceneCull));
        if (!mCullParamsUBOs[i] || !mLateParamsUBOs[i])
        {
            LOG_ERROR("SceneCullingPass: failed to create params UBO for frame %u", i);
            return false;
        }
    }

    mInitialized = true;
    LOG_INFO("SceneCullingPass: initialized (occlusion culling %s, stats %s)",
             (mOcclusionEnabled && mHzbPipeline) ? "enabled" : "disabled",
             OcclusionStatsEnabled() ? "on" : "off");
    return true;
}

void SceneCullingPass::CreateCullPipeline()
{
    ShaderAssetString shaderAsset = LoadShaderAsset("SceneCull");
    if (shaderAsset.computeShader)
        mCullPipeline = GetRenderDevice()->CreateComputePipeline(*shaderAsset.computeShader);

    if (!mCullPipeline)
        LOG_ERROR("SceneCullingPass: failed to create compute pipeline from SceneCull.shader");
}

void SceneCullingPass::CreateHzbPipeline()
{
    ShaderAssetString shaderAsset = LoadShaderAsset("HiZGeneration");
    if (shaderAsset.computeShader)
        mHzbPipeline = GetRenderDevice()->CreateComputePipeline(*shaderAsset.computeShader);

    if (!mHzbPipeline)
        LOG_WARN("SceneCullingPass: failed to create HiZ pipeline, occlusion culling disabled");
}

void SceneCullingPass::EnsureHzbTextures(uint32_t width, uint32_t height)
{
    if (width == 0 || height == 0)
        return;

    if (mHzbTextures[0] && mHzbTextures[1] &&
        mHzbViewWidth == width && mHzbViewHeight == height)
    {
        return;
    }

    // Hi-Z 首层为半分辨率（每 texel 覆盖 2x2 全分辨率像素）。
    const uint32_t baseW = std::max(1u, (width + 1) / 2);
    const uint32_t baseH = std::max(1u, (height + 1) / 2);
    uint32_t levels = 1;
    uint32_t w = baseW;
    uint32_t h = baseH;
    while ((w > 1 || h > 1) && levels < kMaxHiZLevels)
    {
        w = std::max(1u, w >> 1);
        h = std::max(1u, h >> 1);
        ++levels;
    }

    // ShaderRead | ShaderWrite：Vulkan 需要全 mip 的 shader view（不能带 RenderTarget 位），
    // DX12 会自动补充 UAV 能力。
    constexpr TextureUsage usage = TextureUsage::TextureUsageShaderRead | TextureUsage::TextureUsageShaderWrite;
    for (int i = 0; i < 2; ++i)
    {
        mHzbTextures[i] = GetRenderDevice()->CreateTexture2D(kTexFormatR32Float, usage, baseW, baseH, levels);
        if (!mHzbTextures[i])
        {
            LOG_ERROR("SceneCullingPass: failed to create Hi-Z texture (%ux%u, %u mips)", baseW, baseH, levels);
            mHzbTextures[0].reset();
            mHzbTextures[1].reset();
            return;
        }
    }

    mHzbWidth = baseW;
    mHzbHeight = baseH;
    mHzbLevels = levels;
    mHzbViewWidth = width;
    mHzbViewHeight = height;

    // 尺寸变化后历史 Hi-Z 失效。
    mHistoryValid = false;
    mLastHzbIndex = -1;
    mFramePrevHzbIndex = -1;
}

void SceneCullingPass::EnsureBuffers(uint32_t commandCount)
{
    // 紧凑布局减少 CPU->GPU 同步次数（DX12 共享缓冲每次 Unmap 都会同步 staging）
    const uint32_t boundsBytes = 2 * commandCount * (uint32_t)sizeof(mathutil::simd_float4);
    const uint32_t indirectBytes = commandCount * (uint32_t)sizeof(DrawIndexedIndirectCommand);
    const uint32_t statsBytes = 8 * (uint32_t)sizeof(uint32_t);

    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        if (!mBoundsBuffers[i] || mBoundsBuffers[i]->GetSize() < boundsBytes)
        {
            mBoundsBuffers[i] = GetRenderDevice()->CreateBuffer(
                RCBufferDesc(boundsBytes, RCBufferUsage::StorageBuffer, StorageModeShared));
            mBoundsBuffers[i]->SetName("SceneCull_Bounds");
        }
        if (!mIndirectBuffers[i] || mIndirectBuffers[i]->GetSize() < indirectBytes)
        {
            mIndirectBuffers[i] = GetRenderDevice()->CreateBuffer(
                RCBufferDesc(indirectBytes,
                             RCBufferUsage::StorageBuffer | RCBufferUsage::IndirectBuffer,
                             StorageModeShared));
            mIndirectBuffers[i]->SetName("SceneCull_IndirectArgs");
        }
        if (!mStatsBuffers[i] || mStatsBuffers[i]->GetSize() < statsBytes)
        {
            // TransferDst 让 DX12 走可回读暂存路径（Map 时同步 GPU 结果）
            mStatsBuffers[i] = GetRenderDevice()->CreateBuffer(
                RCBufferDesc(statsBytes,
                             RCBufferUsage::StorageBuffer | RCBufferUsage::TransferDst,
                             StorageModeShared));
            mStatsBuffers[i]->SetName("SceneCull_Stats");
            mStatsSnapshotValid[i] = false;
            std::memset(mLastStats[i], 0, sizeof(mLastStats[i]));
        }
    }
}

bool SceneCullingPass::UpdateAndCull(CommandBufferPtr commandBuffer,
                                     const std::vector<DepthMeshItem>& meshItems,
                                     const mathutil::Matrix4x4f& viewProj,
                                     uint32_t width, uint32_t height)
{
    mIndirectBuffer.reset();
    if (!mInitialized || !commandBuffer)
    {
        mDrawCommands.clear();
        return false;
    }

    if (width != 0 && height != 0)
    {
        EnsureHzbTextures(width, height);
        mFrameWidth = width;
        mFrameHeight = height;
    }

    // ---- 1. 重建 CPU 侧绘制命令与世界 AABB ----
    mDrawCommands.clear();
    std::vector<mathutil::simd_float4> boundsMin;
    std::vector<mathutil::simd_float4> boundsMax;

    for (const auto& item : meshItems)
    {
        if (!item.mesh || !item.objectUBO)
            continue;

        // 与 GBufferRenderer 的 PSO 选择保持一致：mesh 任一材质为 VT 时整个 mesh 用 VT PSO。
        bool useVT = false;
        for (const auto& mat : item.materials)
        {
            if (mat && mat->GetMaterialType() == Material::MaterialType::VirtualTexturePBR)
            {
                useVT = true;
                break;
            }
        }

        const uint32_t subMeshCount = item.mesh->GetSubMeshCount();
        for (uint32_t n = 0; n < subMeshCount; ++n)
        {
            const SubMeshInfo& sub = item.mesh->GetSubMeshInfo((int)n);

            MaterialPtr material;
            const int matIdx = (item.materials.size() == 1) ? 0 : (int)n;
            if (matIdx >= 0 && matIdx < (int)item.materials.size())
                material = item.materials[matIdx];

            mathutil::Vector3f localMin, localMax;
            item.mesh->GetSubMeshBounds((int)n, localMin, localMax);

            mathutil::Vector3f worldMin, worldMax;
            TransformBounds(localMin, localMax, item.worldMatrix, worldMin, worldMax);

            // alphaMask 材质依赖 PreDepth 的 Equal 测试实现镂空，不参与遮挡剔除（min.w=1 跳过）。
            float alphaMask = 0.0f;
            const bool maskedMaterial = material && material->GetValue("alphaMask", alphaMask) && alphaMask > 0.0f;
            boundsMin.push_back(mathutil::make_simd_float4(worldMin.x, worldMin.y, worldMin.z,
                                                           maskedMaterial ? 1.0f : 0.0f));
            boundsMax.push_back(mathutil::make_simd_float4(worldMax.x, worldMax.y, worldMax.z, 0.0f));

            StaticDrawCommand cmd;
            cmd.mesh = item.mesh;
            cmd.subMeshIndex = (int)n;
            cmd.objectUBO = item.objectUBO;
            cmd.material = material;
            cmd.useVT = useVT;
            cmd.indirectByteOffset = (uint32_t)mDrawCommands.size() * (uint32_t)sizeof(DrawIndexedIndirectCommand);
            mDrawCommands.push_back(std::move(cmd));
        }
    }

    const uint32_t fi = mFrameIndex % kFrameInFlightCount;
    mActiveFrame = fi;
    const uint32_t commandCount = (uint32_t)mDrawCommands.size();
    if (commandCount == 0)
    {
        mCommandCounts[fi] = 0;
        mHistoryValid = false;
        mLastHzbIndex = -1;
        ++mFrameIndex;
        return true;
    }

    EnsureBuffers(commandCount);
    mCommandCounts[fi] = commandCount;

    // ---- 2. 准备当前帧 Hi-Z 历史状态 ----
    const bool occlusionActive = IsOcclusionReady();
    const bool prevValid = occlusionActive && mHistoryValid && mLastHzbIndex >= 0 &&
                           mPrevViewWidth == mFrameWidth && mPrevViewHeight == mFrameHeight;
    mFramePrevHzbIndex = prevValid ? mLastHzbIndex : -1;
    mFrameCurHzbIndex = (mLastHzbIndex == 0) ? 1 : 0;
    const RCTexturePtr boundHzb = prevValid ? mHzbTextures[mFramePrevHzbIndex]
                                            : mHzbTextures[mFrameCurHzbIndex];

    // ---- 3. 上传 Phase 1 / Phase 2 参数 ----
    cbSceneCull cullParams;
    std::memset(&cullParams, 0, sizeof(cullParams));
    mathutil::Frustumf frustum;
    frustum.InitFrustum(viewProj, true);
    {
        const mathutil::Vector4f* planes = frustum.GetPlanes();
        for (int i = 0; i < 6; ++i)
            cullParams.frustumPlanes[i] = mathutil::make_simd_float4(planes[i].x, planes[i].y, planes[i].z, planes[i].w);
        cullParams.prevViewProj = mPrevViewProj;
        cullParams.currentViewProj = viewProj;
        cullParams.prevHzbInfo = mathutil::make_simd_float4(
            (float)mHzbWidth, (float)mHzbHeight, (float)mHzbLevels,
            prevValid ? 1.0f : 0.0f);
        cullParams.curHzbInfo = mathutil::make_simd_float4(
            (float)mHzbWidth, (float)mHzbHeight, (float)mHzbLevels,
            occlusionActive ? 1.0f : 0.0f);
        cullParams.meshCount = commandCount;
        cullParams.phase = 0;
        cullParams.viewWidth = mFrameWidth;
        cullParams.viewHeight = mFrameHeight;
    }
    mCullParamsUBOs[fi]->SetData(&cullParams, 0, sizeof(cullParams));

    cbSceneCull lateParams = cullParams;
    lateParams.phase = 1;
    mLateParamsUBOs[fi]->SetData(&lateParams, 0, sizeof(lateParams));

    // 调试复核：用与 GPU 相同的平面与 AABB 在 CPU 端重算可见数，
    // 验证不会误剔除（GNX_GPU_CULL_DEBUG=1 开启）。
    static const bool kDebugCull = [] {
        const char* v = std::getenv("GNX_GPU_CULL_DEBUG");
        return v && v[0] != '0';
    }();
    if (kDebugCull)
    {
        uint32_t visibleCount = 0;
        for (uint32_t i = 0; i < commandCount; ++i)
        {
            const mathutil::Vector3f mn(boundsMin[i].x, boundsMin[i].y, boundsMin[i].z);
            const mathutil::Vector3f mx(boundsMax[i].x, boundsMax[i].y, boundsMax[i].z);
            if (frustum.IsBoxInFrustum(mathutil::AxisAlignedBoxf(mn, mx)))
                ++visibleCount;
        }
        LOG_INFO("SceneCullingPass: %u commands, %u visible (CPU re-check)", commandCount, visibleCount);
    }

    // ---- 4. 上传间接命令静态字段（instanceCount=0，由 compute 覆写）----
    {
        const RCBufferPtr& indirect = mIndirectBuffers[fi];
        uint8_t* base = static_cast<uint8_t*>(indirect->Map());
        if (!base)
        {
            LOG_ERROR("SceneCullingPass: failed to map indirect buffer");
            return false;
        }
        for (uint32_t i = 0; i < commandCount; ++i)
        {
            const StaticDrawCommand& cmd = mDrawCommands[i];
            const SubMeshInfo& sub = cmd.mesh->GetSubMeshInfo(cmd.subMeshIndex);
            DrawIndexedIndirectCommand* dst = reinterpret_cast<DrawIndexedIndirectCommand*>(
                base + cmd.indirectByteOffset);
            dst->indexCount = sub.indexCount;
            dst->instanceCount = 0;
            dst->firstIndex = sub.firstIndex;
            dst->vertexOffset = sub.baseVertex;
            dst->firstInstance = 0;
        }
        indirect->Unmap();
    }

    // ---- 5. 上传世界 AABB（min 在前、max 在后）----
    {
        void* mapped = mBoundsBuffers[fi]->Map();
        if (!mapped)
        {
            LOG_ERROR("SceneCullingPass: failed to map bounds buffer");
            return false;
        }
        const uint32_t halfBytes = commandCount * (uint32_t)sizeof(mathutil::simd_float4);
        std::memcpy(mapped, boundsMin.data(), halfBytes);
        std::memcpy(static_cast<uint8_t*>(mapped) + halfBytes, boundsMax.data(), halfBytes);
        mBoundsBuffers[fi]->Unmap();
    }

    // ---- 6. Phase 1 compute：视锥剔除 + 上一帧 Hi-Z 遮挡测试 ----
    if (!boundHzb)
    {
        // 无可用 Hi-Z 纹理时无法记录 compute：保守设置为全部绘制。
        LOG_ERROR("SceneCullingPass: Hi-Z texture unavailable, skipping GPU culling");
        if (void* mappedEarly = mIndirectBuffers[fi]->Map())
        {
            for (uint32_t i = 0; i < commandCount; ++i)
                reinterpret_cast<DrawIndexedIndirectCommand*>(mappedEarly)[i].instanceCount = 1;
            mIndirectBuffers[fi]->Unmap();
        }
        commandBuffer->ResourceBarrier(mIndirectBuffers[fi], ResourceAccessType::IndirectCommandRead);
    }
    else
    {
        commandBuffer->ResourceBarrier(mBoundsBuffers[fi], ResourceAccessType::ShaderRead);
        commandBuffer->ResourceBarrier(mIndirectBuffers[fi], ResourceAccessType::ComputeShaderWrite);
        commandBuffer->ResourceBarrier(mStatsBuffers[fi], ResourceAccessType::ComputeShaderWrite);
        commandBuffer->ResourceBarrier(boundHzb, ResourceAccessType::ComputeShaderRead);

        float debugColor[4] = {0.9f, 0.5f, 0.2f, 1.0f};
        SCOPED_DEBUGMARKER_EVENT(commandBuffer, "SceneCull_Phase1", debugColor);
        
        ComputeEncoderPtr computeEncoder = commandBuffer->CreateComputeEncoder();
        if (!computeEncoder)
        {
            LOG_ERROR("SceneCullingPass: failed to create compute encoder");
            return false;
        }

        computeEncoder->SetComputePipeline(mCullPipeline);
        computeEncoder->SetUniformBuffer("cbSceneCull", mCullParamsUBOs[fi]);
        computeEncoder->SetStorageBuffer("gBounds", mBoundsBuffers[fi]);
        computeEncoder->SetStorageBuffer("gIndirectArgs", mIndirectBuffers[fi]);
        computeEncoder->SetStorageBuffer("gStats", mStatsBuffers[fi]);
        computeEncoder->SetTexture("gHiZ", boundHzb);
        computeEncoder->Dispatch((commandCount + 63) / 64, 1, 1);
        computeEncoder->EndEncode();

        // compute 写入 → PreDepth / BasePass 间接绘制读取
        commandBuffer->ResourceBarrier(mIndirectBuffers[fi], ResourceAccessType::IndirectCommandRead);
    }

    // ---- 7. 调试回读：GPU 剔除计数器是累计值，按间隔差分还原每帧统计 ----
    if (OcclusionStatsEnabled() && mFrameIndex >= 2)
    {
        static uint32_t logCounter = 0;
        const bool loggingFrame = ((logCounter++ % 60u) == 0u);
        const uint32_t prevFi = (mFrameIndex + 1) % kFrameInFlightCount; // fi + 1 == 两帧前
        const uint32_t prevCount = mCommandCounts[prevFi];
        if (loggingFrame && prevCount > 0 && mStatsBuffers[prevFi])
        {
            if (const void* mapped = mStatsBuffers[prevFi]->Map())
            {
                uint32_t s[5] = {};
                std::memcpy(s, mapped, sizeof(s));
                mStatsBuffers[prevFi]->Unmap();

                if (mStatsSnapshotValid[prevFi])
                {
                    uint32_t d[5] = {};
                    for (int k = 0; k < 5; ++k)
                        d[k] = s[k] - mLastStats[prevFi][k];
                    const uint32_t uses = (d[4] / prevCount);
                    if (uses > 0 && (d[4] % prevCount) == 0 &&
                        d[0] <= d[4] && d[1] <= d[0] && d[2] <= d[0] && d[3] <= d[2])
                    {
                        const uint32_t frustumVisible = d[0] / uses;
                        const uint32_t earlyVisible = d[1] / uses;
                        const uint32_t lateTested = d[2] / uses;
                        const uint32_t lateVisible = d[3] / uses;
                        const uint32_t drawn = earlyVisible + lateVisible;
                        LOG_INFO("OcclusionCull stats: total=%u frustumCulled=%u frustumVisible=%u drawn=%u occluded=%u early=%u late=%u lateTested=%u history=%s",
                                 prevCount, prevCount - frustumVisible, frustumVisible, drawn,
                                 frustumVisible - drawn, earlyVisible, lateVisible, lateTested,
                                 prevValid ? "valid" : "invalid");
                    }
                }
                for (int k = 0; k < 5; ++k)
                    mLastStats[prevFi][k] = s[k];
                mStatsSnapshotValid[prevFi] = true;
            }
        }
    }

    // ---- 8. 保存历史状态，供下一帧 Phase 1 使用 ----
    mPrevViewProj = viewProj;
    mPrevViewWidth = mFrameWidth;
    mPrevViewHeight = mFrameHeight;
    if (occlusionActive)
    {
        mLastHzbIndex = mFrameCurHzbIndex;
        mHistoryValid = true;
    }

    mIndirectBuffer = mIndirectBuffers[fi];
    ++mFrameIndex;
    return true;
}

void SceneCullingPass::BuildCurrentHZB(CommandBufferPtr commandBuffer, RCTexturePtr depthTexture)
{
    if (!commandBuffer || !depthTexture || !mHzbPipeline)
        return;

    const int curIndex = mFrameCurHzbIndex;
    if (curIndex < 0 || curIndex > 1)
        return;
    RCTexturePtr hzb = mHzbTextures[curIndex];
    if (!hzb)
        return;

    uint32_t groupX = 8, groupY = 8, groupZ = 1;
    mHzbPipeline->GetThreadGroupSizes(groupX, groupY, groupZ);
    if (groupX == 0) groupX = 8;
    if (groupY == 0) groupY = 8;

    ComputeEncoderPtr computeEncoder = commandBuffer->CreateComputeEncoder();
    if (!computeEncoder)
        return;

    const uint32_t levels = mHzbLevels;
    const uint32_t baseW = mHzbWidth;
    const uint32_t baseH = mHzbHeight;

    commandBuffer->ResourceBarrier(hzb, ResourceAccessType::ComputeShaderWrite);
    computeEncoder->SetComputePipeline(mHzbPipeline);
    for (uint32_t level = 0; level < levels; ++level)
    {
        const uint32_t levelWidth = std::max(1u, baseW >> level);
        const uint32_t levelHeight = std::max(1u, baseH >> level);

        if (level == 0)
            computeEncoder->SetTexture("srcDepth", depthTexture, 0);
        else
            computeEncoder->SetTexture("srcDepth", hzb, level - 1);
        computeEncoder->SetOutTexture("dstDepth", hzb, level);

        // 保证下一层/本层 dispatch 能正确读到上一层的写入。
        commandBuffer->ResourceBarrier(hzb, ResourceAccessType::ComputeShaderRead);
        computeEncoder->Dispatch((levelWidth + groupX - 1) / groupX,
                                 (levelHeight + groupY - 1) / groupY, 1);
        commandBuffer->ResourceBarrier(hzb, ResourceAccessType::ComputeShaderWrite);
    }
    computeEncoder->EndEncode();
}

void SceneCullingPass::CullLate(CommandBufferPtr commandBuffer)
{
    if (!commandBuffer || !mCullPipeline)
        return;

    const uint32_t fi = mActiveFrame;
    const uint32_t commandCount = mCommandCounts[fi];
    if (commandCount == 0)
        return;

    const int curIndex = mFrameCurHzbIndex;
    if (curIndex < 0 || curIndex > 1)
        return;
    RCTexturePtr curHzb = mHzbTextures[curIndex];
    if (!curHzb)
        return;

    commandBuffer->ResourceBarrier(curHzb, ResourceAccessType::ComputeShaderRead);
    commandBuffer->ResourceBarrier(mBoundsBuffers[fi], ResourceAccessType::ShaderRead);
    commandBuffer->ResourceBarrier(mIndirectBuffers[fi], ResourceAccessType::ComputeShaderWrite);
    commandBuffer->ResourceBarrier(mStatsBuffers[fi], ResourceAccessType::ComputeShaderWrite);

    ComputeEncoderPtr computeEncoder = commandBuffer->CreateComputeEncoder();
    if (!computeEncoder)
        return;

    computeEncoder->SetComputePipeline(mCullPipeline);
    computeEncoder->SetUniformBuffer("cbSceneCull", mLateParamsUBOs[fi]);
    computeEncoder->SetStorageBuffer("gBounds", mBoundsBuffers[fi]);
    computeEncoder->SetStorageBuffer("gIndirectArgs", mIndirectBuffers[fi]);
    computeEncoder->SetStorageBuffer("gStats", mStatsBuffers[fi]);
    computeEncoder->SetTexture("gHiZ", curHzb);
    computeEncoder->Dispatch((commandCount + 63) / 64, 1, 1);
    computeEncoder->EndEncode();

    // compute 写入 → 延迟 DepthPass 与 BasePass 间接绘制读取
    commandBuffer->ResourceBarrier(mIndirectBuffers[fi], ResourceAccessType::IndirectCommandRead);
}

void SceneCullingPass::FreeGPUResources()
{
    mCullPipeline.reset();
    mHzbPipeline.reset();
    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        mCullParamsUBOs[i].reset();
        mLateParamsUBOs[i].reset();
        mBoundsBuffers[i].reset();
        mIndirectBuffers[i].reset();
        mStatsBuffers[i].reset();
        mCommandCounts[i] = 0;
    }
    mHzbTextures[0].reset();
    mHzbTextures[1].reset();
    mHzbWidth = mHzbHeight = mHzbLevels = 0;
    mHzbViewWidth = mHzbViewHeight = 0;
    mHistoryValid = false;
    mLastHzbIndex = -1;
    mIndirectBuffer.reset();
    mInitialized = false;
}

NS_RENDERSYSTEM_END
