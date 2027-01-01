#pragma once

#include "MeshletLOD.h"
#include "Runtime/RenderCore/include/RenderDevice.h"

// Resources for a fully resident MPG3 asset. Direct drawing owns its own buffers.
class MeshletGpuCull
{
public:
    bool Init(const RenderCore::RenderDevicePtr& device, const RenderSystem::MeshletFileData& data,
              const MeshletLOD::BVHLayout& layout, uint32_t maxInstances);

    // --validate-lod only. Record before drawing and check after the frame fence.
    bool RecordUploadReadback(const RenderCore::RenderDevicePtr& device, const RenderCore::CommandBufferPtr& command);
    bool ValidateUpload(const RenderSystem::MeshletFileData& data, const MeshletLOD::BVHLayout& layout);

private:
    static float ConservativePadding(double radius);

    RenderCore::RCBufferPtr mHierarchyNodes, mNodePadding;
    RenderCore::RCBufferPtr mNodeQueues[2], mCandidateParts, mQueueState, mIndirectArgs;
    RenderCore::RCBufferPtr mNodeReadback, mPaddingReadback;
};
