#pragma once

#include "MeshletLOD.h"
#include "Runtime/RenderCore/include/RenderDevice.h"

// Resources for a fully resident MPG3 asset. Direct drawing owns its own buffers.
class MeshletGpuCull
{
public:
    bool Init(const RenderCore::RenderDevicePtr& device, const RenderSystem::MeshletFileData& data,
              const MeshletLOD::BVHLayout& layout, uint32_t maxInstances);
    bool IsReady() const { return mInitPipeline != nullptr; }
    bool InitQueues(const RenderCore::CommandBufferPtr& command, const RenderCore::UniformBufferPtr& params,
                    uint32_t instanceCount) const;

    // --validate-lod only. Record before drawing and check after the frame fence.
    bool RecordUploadReadback(const RenderCore::RenderDevicePtr& device, const RenderCore::CommandBufferPtr& command);
    bool ValidateUpload(const RenderSystem::MeshletFileData& data, const MeshletLOD::BVHLayout& layout);
    bool RecordQueueReadback(const RenderCore::CommandBufferPtr& command, uint32_t instanceCount) const;
    bool ValidateQueues(uint32_t instanceCount) const;

private:
    struct NodeTask { uint32_t instanceIndex, nodeIndex; };
    struct QueueState
    {
        uint32_t nodeCounts[2];
        uint32_t candidateCount;
        uint32_t overflow;
    };
    // The readback header is followed by the active NodeTask entries from queue A.
    struct QueueReadbackHeader
    {
        QueueState state;
        RenderCore::DrawMeshTasksIndirectCommand args;
    };
    static_assert(sizeof(NodeTask) == 8 && sizeof(QueueState) == 16 && sizeof(QueueReadbackHeader) == 28);

    static float ConservativePadding(double radius);

    RenderCore::ComputePipelinePtr mInitPipeline;
    uint32_t mInitThreads = 0;
    uint32_t mMaxInstances = 0;
    RenderCore::RCBufferPtr mHierarchyNodes, mNodePadding;
    RenderCore::RCBufferPtr mNodeQueues[2], mCandidateParts, mQueueState, mIndirectArgs;
    RenderCore::RCBufferPtr mNodeReadback, mPaddingReadback, mQueueReadback;
};
