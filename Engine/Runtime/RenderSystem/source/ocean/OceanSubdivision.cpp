#include "ocean/OceanSubdivision.h"

#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "ShaderAssetLoader.h"

#include <cstring>
#include <initializer_list>
#include <utility>
#include <vector>

NS_RENDERSYSTEM_BEGIN

USING_NS_RENDERCORE

namespace
{
constexpr uint32_t kLeafCapacity = 65536;
constexpr uint32_t kHashCapacity = kLeafCapacity * 2;
constexpr uint32_t kGroupSize = 128;
constexpr uint32_t kPatchSegments = 4;
constexpr auto kComputeWrite = ResourceAccessType::ComputeShaderWrite;
constexpr auto kComputeRead = ResourceAccessType::ComputeShaderRead;

struct OceanSubdivisionConstants
{
    float centerX;
    float centerZ;
    float halfExtent;
    float seaLevel;
    float cameraX;
    float cameraY;
    float cameraZ;
    float viewportHeight;
    float targetEdgePixels;
    float maxDisplacement;
    uint32_t maxTriangles;
    uint32_t hashMask;
    float frustumPlanes[6][4];
};
static_assert(sizeof(OceanSubdivisionConstants) == 144);

std::vector<uint16_t> BuildPatchIndices()
{
    std::vector<uint16_t> indices;
    indices.reserve(3 * kPatchSegments * kPatchSegments);
    uint16_t first = 0;
    for (uint16_t rowSize = kPatchSegments + 1; rowSize > 1; --rowSize)
    {
        for (uint16_t column = 0; column < rowSize - 1; ++column)
        {
            uint16_t top = first + column;
            uint16_t bottom = top + rowSize;
            indices.insert(indices.end(), {top, bottom, static_cast<uint16_t>(top + 1)});
            if (column + 2 < rowSize)
                indices.insert(indices.end(), {bottom, static_cast<uint16_t>(bottom + 1), static_cast<uint16_t>(top + 1)});
        }
        first += rowSize;
    }
    return indices;
}

bool ValidBuffer(const RCBufferPtr& buffer)
{
    return buffer && buffer->IsValid();
}
}

bool OceanSubdivision::Initialize()
{
    if (mInitialized)
        return true;

    auto device = GetRenderDevice();
    if (!device)
        return false;

    auto createPipeline = [&device](const char* name)
    {
        auto shader = LoadShaderAsset(name).computeShader;
        auto pipeline = shader ? device->CreateComputePipeline(*shader) : nullptr;
        if (!pipeline)
            LOG_ERROR("OceanSubdivision: failed to create %s", name);
        return pipeline;
    };
    mClearPipeline = createPipeline("Ocean/OceanSubdivisionClear");
    mIndexPipeline = createPipeline("Ocean/OceanSubdivisionIndex");
    mMarkPipeline = createPipeline("Ocean/OceanSubdivisionMark");
    mUpdatePipeline = createPipeline("Ocean/OceanSubdivisionUpdate");
    mCullPipeline = createPipeline("Ocean/OceanSubdivisionCull");

    const RCBufferDesc keyDesc(kLeafCapacity * sizeof(uint32_t), RCBufferUsage::StorageBuffer);
    const RCBufferDesc countDesc(sizeof(uint32_t), RCBufferUsage::StorageBuffer);
    const RCBufferDesc hashDesc(kHashCapacity * sizeof(uint32_t), RCBufferUsage::StorageBuffer);
    std::vector<uint32_t> initialKeys(kLeafCapacity);
    initialKeys[0] = 2;
    initialKeys[1] = 3;
    const uint32_t initialCount = 2;
    mKeys[0] = device->CreateBuffer(keyDesc, initialKeys.data());
    mKeys[1] = device->CreateBuffer(keyDesc);
    mCount[0] = device->CreateBuffer(countDesc, &initialCount);
    mCount[1] = device->CreateBuffer(countDesc);
    mLeafTable = device->CreateBuffer(hashDesc);
    mSplitFlags = device->CreateBuffer(hashDesc);
    mVisibleKeys = device->CreateBuffer(keyDesc);
    mDrawArguments = device->CreateBuffer(RCBufferDesc(sizeof(DrawIndexedIndirectCommand),
        RCBufferUsage::StorageBuffer | RCBufferUsage::IndirectBuffer));

    auto indices = BuildPatchIndices();
    mPatchIndices = device->CreateBuffer(RCBufferDesc(static_cast<uint32_t>(indices.size() * sizeof(uint16_t)),
        RCBufferUsage::IndexBuffer), indices.data());
    for (auto& buffer : mViewBuffers)
    {
        buffer = device->CreateUniformBufferWithSize(sizeof(OceanSubdivisionConstants));
        if (!buffer)
        {
            LOG_ERROR("OceanSubdivision: failed to allocate view constants");
            return false;
        }
    }

    mInitialized = mClearPipeline && mIndexPipeline && mMarkPipeline && mUpdatePipeline && mCullPipeline
        && ValidBuffer(mKeys[0]) && ValidBuffer(mKeys[1]) && ValidBuffer(mCount[0])
        && ValidBuffer(mCount[1]) && ValidBuffer(mLeafTable) && ValidBuffer(mSplitFlags)
        && ValidBuffer(mVisibleKeys) && ValidBuffer(mDrawArguments) && ValidBuffer(mPatchIndices);
    if (!mInitialized)
        LOG_ERROR("OceanSubdivision: failed to initialize compute resources");
    return mInitialized;
}

bool OceanSubdivision::Update(const CommandBufferPtr& commandBuffer, const OceanSubdivisionView& view)
{
    mDrawReady = false;
    if (!mInitialized || !commandBuffer || view.halfExtent <= 0.0f || view.viewportHeight <= 0.0f
        || view.targetEdgePixels <= 0.0f || view.maxDisplacement < 0.0f)
        return false;

    OceanSubdivisionConstants constants{
        view.centerX, view.centerZ, view.halfExtent, view.seaLevel,
        view.cameraX, view.cameraY, view.cameraZ, view.viewportHeight,
        view.targetEdgePixels, view.maxDisplacement, kLeafCapacity, kHashCapacity - 1, {}};
    std::memcpy(constants.frustumPlanes, view.frustumPlanes, sizeof(constants.frustumPlanes));
    // DX12 binds the upload address directly, so each in-flight frame needs
    // its own snapshot. Within one update every kernel reads the same view.
    const auto& viewBuffer = mViewBuffers[mFrame % mViewBuffers.size()];
    viewBuffer->SetData(&constants, 0, sizeof(constants));

    using Binding = std::pair<const char*, const RCBufferPtr&>;
    auto dispatch = [&](const ComputePipelinePtr& pipeline, uint32_t groups,
                        bool useView, std::initializer_list<Binding> bindings)
    {
        auto encoder = commandBuffer->CreateComputeEncoder();
        if (!encoder)
            return false;
        encoder->SetComputePipeline(pipeline);
        if (useView)
            encoder->SetUniformBuffer("cbOceanSubdivision", viewBuffer);
        for (const auto& binding : bindings)
            encoder->SetStorageBuffer(binding.first, binding.second);
        encoder->Dispatch(groups, 1, 1);
        encoder->EndEncode();
        return true;
    };

    const float markerColor[4] = {0.08f, 0.48f, 0.7f, 1.0f};
    SCOPED_DEBUGMARKER_EVENT(commandBuffer, "OceanSubdivision", markerColor);

    commandBuffer->ResourceBarrier(mVisibleKeys, kComputeWrite);
    // Resolve the near field quickly when the two root triangles are first shown.
    const uint32_t steps = mFrame < 4 ? 6 : 1;
    for (uint32_t i = 0; i < steps; ++i)
    {
        auto& currentKeys = mKeys[mCurrentSet];
        auto& currentCount = mCount[mCurrentSet];
        auto& nextKeys = mKeys[mCurrentSet ^ 1];
        auto& nextCount = mCount[mCurrentSet ^ 1];
        commandBuffer->ResourceBarrier(currentKeys, kComputeRead);
        commandBuffer->ResourceBarrier(currentCount, kComputeRead);
        commandBuffer->ResourceBarrier(mLeafTable, kComputeWrite);
        commandBuffer->ResourceBarrier(mSplitFlags, kComputeWrite);
        commandBuffer->ResourceBarrier(nextCount, kComputeWrite);
        commandBuffer->ResourceBarrier(mDrawArguments, kComputeWrite);
        if (!dispatch(mClearPipeline, kHashCapacity / kGroupSize, false, {
                {"gOceanLeafTableOut", mLeafTable}, {"gOceanSplitFlagsOut", mSplitFlags},
                {"gOceanNextCount", nextCount}, {"gOceanDrawArguments", mDrawArguments}}))
            return false;

        commandBuffer->ResourceBarrier(mLeafTable, kComputeWrite);
        if (!dispatch(mIndexPipeline, kLeafCapacity / kGroupSize, true, {
                {"gOceanLeafTableOut", mLeafTable}, {"gOceanCurrentKeys", currentKeys},
                {"gOceanCurrentCount", currentCount}}))
            return false;

        commandBuffer->ResourceBarrier(mLeafTable, kComputeRead);
        commandBuffer->ResourceBarrier(mSplitFlags, kComputeWrite);
        if (!dispatch(mMarkPipeline, kLeafCapacity / kGroupSize, true, {
                {"gOceanLeafTable", mLeafTable}, {"gOceanCurrentKeys", currentKeys},
                {"gOceanCurrentCount", currentCount}, {"gOceanSplitFlagsOut", mSplitFlags}}))
            return false;

        commandBuffer->ResourceBarrier(mSplitFlags, kComputeRead);
        commandBuffer->ResourceBarrier(nextKeys, kComputeWrite);
        commandBuffer->ResourceBarrier(nextCount, kComputeWrite);
        if (!dispatch(mUpdatePipeline, kLeafCapacity / kGroupSize, true, {
                {"gOceanLeafTable", mLeafTable}, {"gOceanCurrentKeys", currentKeys},
                {"gOceanCurrentCount", currentCount}, {"gOceanSplitFlags", mSplitFlags},
                {"gOceanNextKeys", nextKeys}, {"gOceanNextCount", nextCount}}))
            return false;
        mCurrentSet ^= 1;
    }

    commandBuffer->ResourceBarrier(mKeys[mCurrentSet], kComputeRead);
    commandBuffer->ResourceBarrier(mCount[mCurrentSet], kComputeRead);
    commandBuffer->ResourceBarrier(mDrawArguments, kComputeWrite);
    if (!dispatch(mCullPipeline, kLeafCapacity / kGroupSize, true, {
            {"gOceanCurrentKeys", mKeys[mCurrentSet]}, {"gOceanCurrentCount", mCount[mCurrentSet]},
            {"gOceanVisibleKeysOut", mVisibleKeys}, {"gOceanDrawArguments", mDrawArguments}}))
        return false;

    commandBuffer->ResourceBarrier(mVisibleKeys, ResourceAccessType::ShaderRead);
    commandBuffer->ResourceBarrier(mDrawArguments, ResourceAccessType::IndirectCommandRead);
    ++mFrame;
    mDrawReady = true;
    return true;
}

void OceanSubdivision::Draw(const RenderEncoderPtr& encoder) const
{
    if (!mDrawReady || !encoder)
        return;
    encoder->SetStorageBuffer("gOceanVisibleTriangles", mVisibleKeys, ShaderStage_Vertex);
    encoder->DrawIndexedPrimitivesIndirect(PrimitiveMode_TRIANGLES, mPatchIndices, 0, mDrawArguments, 0,
                                           1, sizeof(DrawIndexedIndirectCommand), IndexType_UShort);
}

NS_RENDERSYSTEM_END
