#ifndef GNX_OCEAN_SUBDIVISION_H
#define GNX_OCEAN_SUBDIVISION_H

#include "Runtime/RenderSystem/include/RSDefine.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"

#include <array>

NS_RENDERSYSTEM_BEGIN

struct OceanSubdivisionView
{
    float centerX = 0.0f;
    float centerZ = 0.0f;
    float halfExtent = 600.0f;
    float seaLevel = 0.0f;
    float cameraX = 0.0f;
    float cameraY = 0.0f;
    float cameraZ = 0.0f;
    float viewportHeight = 720.0f;
    float targetEdgePixels = 20.0f;
    float maxDisplacement = 16.0f;
    // Normalized world-space planes. The positive half-space is inside.
    float frustumPlanes[6][4] = {};
};

// Records compute subdivision and draw to the same graphics queue.
class RENDERSYSTEM_API OceanSubdivision
{
public:
    bool Initialize();
    bool Update(const RenderCore::CommandBufferPtr& commandBuffer, const OceanSubdivisionView& view);
    void Draw(const RenderCore::RenderEncoderPtr& encoder) const;

private:
    RenderCore::ComputePipelinePtr mClearPipeline;
    RenderCore::ComputePipelinePtr mIndexPipeline;
    RenderCore::ComputePipelinePtr mMarkPipeline;
    RenderCore::ComputePipelinePtr mUpdatePipeline;
    RenderCore::ComputePipelinePtr mCullPipeline;
    std::array<RenderCore::UniformBufferPtr, 3> mViewBuffers;
    RenderCore::RCBufferPtr mKeys[2];
    RenderCore::RCBufferPtr mCount[2];
    RenderCore::RCBufferPtr mLeafTable;
    RenderCore::RCBufferPtr mSplitFlags;
    RenderCore::RCBufferPtr mVisibleKeys;
    RenderCore::RCBufferPtr mDrawArguments;
    RenderCore::RCBufferPtr mPatchIndices;
    uint32_t mCurrentSet = 0;
    uint32_t mFrame = 0;
    bool mInitialized = false;
    bool mDrawReady = false;
};

NS_RENDERSYSTEM_END

#endif // GNX_OCEAN_SUBDIVISION_H
