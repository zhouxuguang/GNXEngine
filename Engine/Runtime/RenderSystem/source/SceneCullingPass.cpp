//
//  SceneCullingPass.cpp
//  GNXEngine
//

#include "SceneCullingPass.h"
#include "DepthRenderer.h"          // DepthMeshItem
#include "ShaderAssetLoader.h"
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
} // namespace

SceneCullingPass::SceneCullingPass() = default;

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

    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        mCullParamsUBOs[i] = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbSceneCull));
        if (!mCullParamsUBOs[i])
        {
            LOG_ERROR("SceneCullingPass: failed to create params UBO for frame %u", i);
            return false;
        }
    }

    mInitialized = true;
    LOG_INFO("SceneCullingPass: initialized");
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

void SceneCullingPass::EnsureBuffers(uint32_t commandCount)
{
    const uint32_t boundsBytes = commandCount * (uint32_t)sizeof(mathutil::simd_float4);
    const uint32_t indirectBytes = commandCount * (uint32_t)sizeof(DrawIndexedIndirectCommand);

    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        if (!mBoundsMinBuffers[i] || mBoundsMinBuffers[i]->GetSize() < boundsBytes)
        {
            mBoundsMinBuffers[i] = GetRenderDevice()->CreateBuffer(
                RCBufferDesc(boundsBytes, RCBufferUsage::StorageBuffer, StorageModeShared));
            mBoundsMinBuffers[i]->SetName("SceneCull_BoundsMin");
        }
        if (!mBoundsMaxBuffers[i] || mBoundsMaxBuffers[i]->GetSize() < boundsBytes)
        {
            mBoundsMaxBuffers[i] = GetRenderDevice()->CreateBuffer(
                RCBufferDesc(boundsBytes, RCBufferUsage::StorageBuffer, StorageModeShared));
            mBoundsMaxBuffers[i]->SetName("SceneCull_BoundsMax");
        }
        if (!mIndirectBuffers[i] || mIndirectBuffers[i]->GetSize() < indirectBytes)
        {
            mIndirectBuffers[i] = GetRenderDevice()->CreateBuffer(
                RCBufferDesc(indirectBytes,
                             RCBufferUsage::StorageBuffer | RCBufferUsage::IndirectBuffer,
                             StorageModeShared));
            mIndirectBuffers[i]->SetName("SceneCull_IndirectArgs");
        }
    }
}

bool SceneCullingPass::UpdateAndCull(CommandBufferPtr commandBuffer,
                                     const std::vector<DepthMeshItem>& meshItems,
                                     const mathutil::Matrix4x4f& viewProj)
{
    if (!mInitialized || !commandBuffer)
    {
        mDrawCommands.clear();
        mIndirectBuffer.reset();
        return false;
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

            boundsMin.push_back(mathutil::make_simd_float4(worldMin.x, worldMin.y, worldMin.z, 0.0f));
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

    const uint32_t commandCount = (uint32_t)mDrawCommands.size();
    if (commandCount == 0)
    {
        mIndirectBuffer.reset();
        return true;
    }

    EnsureBuffers(commandCount);

    const uint32_t fi = mFrameIndex % kFrameInFlightCount;

    // ---- 2. 上传视锥体平面 + 命令数 ----
    cbSceneCull cullParams;
    std::memset(&cullParams, 0, sizeof(cullParams));
    mathutil::Frustumf frustum;
    frustum.InitFrustum(viewProj, true);
    {
        const mathutil::Vector4f* planes = frustum.GetPlanes();
        for (int i = 0; i < 6; ++i)
            cullParams.frustumPlanes[i] = mathutil::make_simd_float4(planes[i].x, planes[i].y, planes[i].z, planes[i].w);
        cullParams.meshCount = commandCount;
    }
    mCullParamsUBOs[fi]->SetData(&cullParams, 0, sizeof(cullParams));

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

    // ---- 3. 上传间接命令静态字段（instanceCount=0，由 compute 覆写）----
    {
        const RCBufferPtr& indirect = mIndirectBuffers[fi];
        void* mapped = indirect->Map();
        if (!mapped)
        {
            LOG_ERROR("SceneCullingPass: failed to map indirect buffer");
            mIndirectBuffer.reset();
            return false;
        }
        for (uint32_t i = 0; i < commandCount; ++i)
        {
            const StaticDrawCommand& cmd = mDrawCommands[i];
            const SubMeshInfo& sub = cmd.mesh->GetSubMeshInfo(cmd.subMeshIndex);
            DrawIndexedIndirectCommand* dst = reinterpret_cast<DrawIndexedIndirectCommand*>(
                reinterpret_cast<uint8_t*>(mapped) + i * sizeof(DrawIndexedIndirectCommand));
            dst->indexCount = sub.indexCount;
            dst->instanceCount = 0;
            dst->firstIndex = sub.firstIndex;
            dst->vertexOffset = sub.baseVertex;
            dst->firstInstance = 0;
        }
        indirect->Unmap();
    }

    // ---- 4. 上传世界 AABB ----
    {
        void* mappedMin = mBoundsMinBuffers[fi]->Map();
        void* mappedMax = mBoundsMaxBuffers[fi]->Map();
        if (!mappedMin || !mappedMax)
        {
            LOG_ERROR("SceneCullingPass: failed to map bounds buffer");
            mIndirectBuffer.reset();
            return false;
        }
        std::memcpy(mappedMin, boundsMin.data(), commandCount * sizeof(mathutil::simd_float4));
        std::memcpy(mappedMax, boundsMax.data(), commandCount * sizeof(mathutil::simd_float4));
        mBoundsMinBuffers[fi]->Unmap();
        mBoundsMaxBuffers[fi]->Unmap();
    }

    // ---- 5. 计算管线状态转换 ----
    commandBuffer->ResourceBarrier(mBoundsMinBuffers[fi], ResourceAccessType::ShaderRead);
    commandBuffer->ResourceBarrier(mBoundsMaxBuffers[fi], ResourceAccessType::ShaderRead);
    commandBuffer->ResourceBarrier(mIndirectBuffers[fi], ResourceAccessType::ComputeShaderWrite);

    // ---- 6. 分发 compute ----
    {
        ComputeEncoderPtr computeEncoder = commandBuffer->CreateComputeEncoder();
        if (!computeEncoder)
        {
            LOG_ERROR("SceneCullingPass: failed to create compute encoder");
            mIndirectBuffer.reset();
            return false;
        }

        computeEncoder->SetComputePipeline(mCullPipeline);
        computeEncoder->SetUniformBuffer("cbSceneCull", mCullParamsUBOs[fi]);
        computeEncoder->SetStorageBuffer("gBoundsMin", mBoundsMinBuffers[fi]);
        computeEncoder->SetStorageBuffer("gBoundsMax", mBoundsMaxBuffers[fi]);
        computeEncoder->SetStorageBuffer("gIndirectArgs", mIndirectBuffers[fi]);
        computeEncoder->Dispatch((commandCount + 63) / 64, 1, 1);
        computeEncoder->EndEncode();
    }

    // ---- 7. 屏障：compute 写入 → 间接绘制读取 ----
    commandBuffer->ResourceBarrier(mIndirectBuffers[fi], ResourceAccessType::IndirectCommandRead);

    mCommandCounts[fi] = commandCount;

    // 调试回读：读取两帧前的 GPU 结果（此时该帧 compute 早已完成），
    // 验证 GPU 确实写入了预期的 instanceCount（GNX_GPU_CULL_DEBUG=1 开启）。
    if (kDebugCull && mFrameIndex >= 2)
    {
        const uint32_t prevFi = (mFrameIndex + 1) % kFrameInFlightCount;
        const uint32_t prevCount = mCommandCounts[prevFi];
        if (prevCount > 0 && mIndirectBuffers[prevFi])
        {
            void* mapped = mIndirectBuffers[prevFi]->Map();
            if (mapped)
            {
                const DrawIndexedIndirectCommand* cmds =
                    reinterpret_cast<const DrawIndexedIndirectCommand*>(mapped);
                uint32_t gpuVisible = 0;
                for (uint32_t i = 0; i < prevCount; ++i)
                    if (cmds[i].instanceCount != 0)
                        ++gpuVisible;
                LOG_INFO("SceneCullingPass: GPU frame[-2] %u commands, %u visible (instanceCount)",
                         prevCount, gpuVisible);
                mIndirectBuffers[prevFi]->Unmap();
            }
        }
    }

    mIndirectBuffer = mIndirectBuffers[fi];
    ++mFrameIndex;
    return true;
}

void SceneCullingPass::FreeGPUResources()
{
    mCullPipeline.reset();
    for (uint32_t i = 0; i < kFrameInFlightCount; ++i)
    {
        mCullParamsUBOs[i].reset();
        mBoundsMinBuffers[i].reset();
        mBoundsMaxBuffers[i].reset();
        mIndirectBuffers[i].reset();
    }
    mIndirectBuffer.reset();
    mInitialized = false;
}

NS_RENDERSYSTEM_END
