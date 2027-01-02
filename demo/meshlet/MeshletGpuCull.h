#pragma once

#include "MeshletLOD.h"
#include "Runtime/RenderCore/include/RenderDevice.h"

// Resources for a fully resident MPG3 asset. Direct drawing owns its own buffers.
class MeshletGpuCull
{
public:
    bool Init(const RenderCore::RenderDevicePtr& device, const RenderSystem::MeshletFileData& data,
              const MeshletLOD::BVHLayout& layout, uint32_t maxInstances, MeshletLOD::TaskGrid grid,
              const RenderCore::RCBufferPtr& leaves, const RenderCore::RCBufferPtr& links);
    bool IsReady() const { return mInitPipeline != nullptr; }
    bool InitQueues(const RenderCore::CommandBufferPtr& command, const RenderCore::UniformBufferPtr& params,
                    uint32_t instanceCount) const;

    bool Traverse(const RenderCore::CommandBufferPtr& command, const RenderCore::UniformBufferPtr& params,
                  const RenderCore::UniformBufferPtr& camera, const RenderCore::RCBufferPtr& instances,
                  uint32_t instanceCount) const;
    void BindCandidates(const RenderCore::RenderEncoderPtr& encoder) const;
    void DrawIndirect(const RenderCore::RenderEncoderPtr& encoder, uint32_t batch) const;

    // --validate-lod only. Record before drawing and check after the frame fence.
    bool RecordUploadReadback(const RenderCore::RenderDevicePtr& device, const RenderCore::CommandBufferPtr& command);
    bool ValidateUpload(const RenderSystem::MeshletFileData& data, const MeshletLOD::BVHLayout& layout);
    bool RecordQueueReadback(const RenderCore::CommandBufferPtr& command, uint32_t instanceCount) const;
    bool ValidateQueues(uint32_t instanceCount) const;
    bool RecordResultReadback(const RenderCore::CommandBufferPtr& command, uint32_t instanceCount) const;
    bool ValidateResult(const RenderSystem::MeshletFileData& data, uint32_t instanceCount,
                        std::vector<MeshletLOD::CandidatePart>& expected, uint32_t& taskCount) const;

private:
    struct NodeTask { uint32_t instanceIndex, nodeIndex; };
    struct QueueState
    {
        uint32_t nodeCounts[2];
        uint32_t candidateCount;
        uint32_t overflow;
        uint32_t drawCount;
        uint32_t compactCount;
    };
    // The readback header is followed by the active NodeTask entries from queue A.
    struct QueueReadbackHeader
    {
        QueueState state;
        RenderCore::DrawMeshTasksIndirectCommand args;
        RenderCore::DispatchIndirectCommand dispatch;
    };
    static_assert(sizeof(NodeTask) == 8 && sizeof(QueueState) == 24 && sizeof(QueueReadbackHeader) == 48);

    static float ConservativePadding(double radius);

    bool BuildArgs(const RenderCore::CommandBufferPtr& command, const RenderCore::UniformBufferPtr& params,
                   uint32_t mode, uint32_t groups) const;

    RenderCore::ComputePipelinePtr mInitPipeline, mNodePipeline, mArgsPipeline;
    RenderCore::UniformBufferPtr mTraversal[3]; // Read A, read B, build draw commands.
    MeshletLOD::TaskGrid mGrid{};
    uint32_t mPasses = 0;
    uint32_t mParts = 0;
    uint32_t mInitThreads = 0;
    uint32_t mMaxInstances = 0;
    RenderCore::RCBufferPtr mHierarchyNodes, mNodePadding;
    RenderCore::RCBufferPtr mLeaves, mLinks;
    RenderCore::RCBufferPtr mNodeQueues[2], mCandidateParts, mQueueState, mIndirectArgs;
    RenderCore::RCBufferPtr mNodeReadback, mPaddingReadback, mQueueReadback, mResultReadback;
};
