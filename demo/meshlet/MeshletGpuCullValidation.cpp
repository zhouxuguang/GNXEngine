#include "MeshletGpuCull.h"
#include "MeshletLOD.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

using namespace RenderCore;

// Use the first validation frame's command buffer and existing completion wait.
// A separate graphics command buffer would acquire another swapchain image.
bool MeshletGpuCull::RecordUploadReadback(const RenderDevicePtr& device, const CommandBufferPtr& command)
{
    if (!mHierarchyNodes || !mNodePadding || mNodeReadback || mPaddingReadback)
        return false;
    auto readback = [&](const RCBufferPtr& source) {
        return device->CreateBuffer(RCBufferDesc(source->GetSize(), RCBufferUsage::TransferDst, StorageModeShared));
    };
    mNodeReadback = readback(mHierarchyNodes);
    mPaddingReadback = readback(mNodePadding);
    const size_t rootBytes = size_t(mMaxInstances) * sizeof(NodeTask);
    const size_t bytes = sizeof(QueueReadbackHeader) + rootBytes;
    if (bytes > UINT32_MAX)
        return false;
    mQueueReadback = device->CreateBuffer(RCBufferDesc(uint32_t(bytes), RCBufferUsage::TransferDst, StorageModeShared));
    const uint64_t resultBytes = sizeof(QueueState) + uint64_t(mIndirectArgs->GetSize()) + mCandidateParts->GetSize();
    if (resultBytes > UINT32_MAX)
        return false;
    mResultReadback = device->CreateBuffer(RCBufferDesc(uint32_t(resultBytes), RCBufferUsage::TransferDst, StorageModeShared));
    if (!mResultReadback || !mResultReadback->IsValid() || !mNodeReadback || !mNodeReadback->IsValid() ||
        !mPaddingReadback || !mPaddingReadback->IsValid() || !mQueueReadback || !mQueueReadback->IsValid())
        return false;

    command->ResourceBarrier(mHierarchyNodes, ResourceAccessType::TransferSrc);
    command->ResourceBarrier(mNodePadding, ResourceAccessType::TransferSrc);
    command->ResourceBarrier(mNodeQueues[0], ResourceAccessType::TransferDst);
    command->ResourceBarrier(mQueueState, ResourceAccessType::TransferDst);
    command->ResourceBarrier(mIndirectArgs, ResourceAccessType::TransferDst);
    auto copy = command->CreateBlitEncoder();
    if (!copy)
        return false;
    copy->CopyBuffer(mHierarchyNodes, 0, mNodeReadback, 0, mHierarchyNodes->GetSize());
    copy->CopyBuffer(mNodePadding, 0, mPaddingReadback, 0, mNodePadding->GetSize());
    // The MPG3 root is always zero. A missing GPU store must fail even on zeroed memory.
    const std::vector<uint8_t> stale(std::max(rootBytes, sizeof(QueueReadbackHeader)), 0xff);
    copy->FillBuffer(mNodeQueues[0], 0, stale.data(), rootBytes);
    copy->FillBuffer(mQueueState, 0, stale.data(), sizeof(QueueState));
    copy->FillBuffer(mIndirectArgs, 0, stale.data(), sizeof(DrawMeshTasksIndirectCommand) + sizeof(DispatchIndirectCommand));
    copy->EndEncode();
    command->ResourceBarrier(mHierarchyNodes, ResourceAccessType::ComputeShaderRead);
    command->ResourceBarrier(mNodePadding, ResourceAccessType::ComputeShaderRead);
    return true;
}

bool MeshletGpuCull::ValidateUpload(const RenderSystem::MeshletFileData& data, const MeshletLOD::BVHLayout& layout)
{
    using Node = RenderSystem::MeshletHierarchyNode;
    const auto& nodes = data.hierarchy.nodes;
    auto nodeBuffer = std::move(mNodeReadback);
    auto paddingBuffer = std::move(mPaddingReadback);
    if (!nodeBuffer || !paddingBuffer || nodes.size() != layout.nodes.size() ||
        nodeBuffer->GetSize() != nodes.size() * sizeof(Node) || paddingBuffer->GetSize() != nodes.size() * sizeof(float))
        return false;

    const auto* bytes = static_cast<const uint8_t*>(nodeBuffer->Map());
    const auto* padding = static_cast<const float*>(paddingBuffer->Map());
    bool match = bytes && padding;
    size_t leaves = 0, crossPageLeaves = 0;
    for (size_t i = 0; match && i < nodes.size(); ++i)
    {
        // Check the complete MPG3 record, including invalid slots and both 16-bit counts.
        const bool nodeMatch = std::memcmp(bytes + i * sizeof(Node), &nodes[i], sizeof(Node)) == 0;
        const double radius = layout.nodes[i].spherePadding;
        match = nodeMatch && padding[i] >= radius && padding[i] == ConservativePadding(radius);
        if (!match)
            std::fprintf(stderr, "GPU BVH upload mismatch at node %zu: record=%s padding=%.9g expected=%.17g\n",
                         i, nodeMatch ? "ok" : "different", padding[i], radius);
        if (nodes[i].IsLeaf())
        {
            ++leaves;
            crossPageLeaves += nodes[i].requestPageCount > 1;
        }
    }
    if (bytes)
        nodeBuffer->Unmap();
    if (padding)
        paddingBuffer->Unmap();
    if (match)
        std::printf("GPU BVH upload nodes=%zu stride=%zu leaves=%zu crossPageLeaves=%zu padding=match records=match\n",
                    nodes.size(), sizeof(Node), leaves, crossPageLeaves);
    return match;
}

bool MeshletGpuCull::RecordQueueReadback(const CommandBufferPtr& command, uint32_t instanceCount) const
{
    if (!command || !mQueueReadback || instanceCount > mMaxInstances)
        return false;
    command->ResourceBarrier(mQueueState, ResourceAccessType::TransferSrc);
    command->ResourceBarrier(mIndirectArgs, ResourceAccessType::TransferSrc);
    command->ResourceBarrier(mNodeQueues[0], ResourceAccessType::TransferSrc);
    auto copy = command->CreateBlitEncoder();
    if (!copy)
        return false;
    copy->CopyBuffer(mQueueState, 0, mQueueReadback, 0, sizeof(QueueState));
    copy->CopyBuffer(mIndirectArgs, 0, mQueueReadback, sizeof(QueueState),
                     sizeof(DrawMeshTasksIndirectCommand) + sizeof(DispatchIndirectCommand));
    if (instanceCount)
        copy->CopyBuffer(mNodeQueues[0], 0, mQueueReadback, sizeof(QueueReadbackHeader), instanceCount * sizeof(NodeTask));
    copy->EndEncode();
    return true;
}

bool MeshletGpuCull::ValidateQueues(uint32_t instanceCount) const
{
    if (!mQueueReadback || instanceCount > mMaxInstances)
        return false;
    const auto* bytes = static_cast<const uint8_t*>(mQueueReadback->Map());
    if (!bytes)
        return false;
    QueueReadbackHeader header;
    std::memcpy(&header, bytes, sizeof(header));
    const auto& [state, args, dispatch] = header;
    const uint32_t groups = instanceCount;

    bool match = state.nodeCounts[0] == instanceCount && state.nodeCounts[1] == 0 &&
                 state.candidateCount == 0 && state.overflow == 0 &&
                 state.drawCount == 0 && state.compactCount == 0 &&
                 args.groupCountX == 0 && args.groupCountY == 0 && args.groupCountZ == 0 &&
                 dispatch.groupCountX == std::min(groups, 65535u) &&
                 dispatch.groupCountY == std::max(1u, (groups + 65534) / 65535) && dispatch.groupCountZ == 1;
    if (!match)
        std::fprintf(stderr, "GPU BVH init mismatch: instances=%u queues=(%u,%u) candidates=%u overflow=%u args=(%u,%u,%u) dispatch=(%u,%u,%u)\n",
                     instanceCount, state.nodeCounts[0], state.nodeCounts[1], state.candidateCount, state.overflow,
                     args.groupCountX, args.groupCountY, args.groupCountZ,
                     dispatch.groupCountX, dispatch.groupCountY, dispatch.groupCountZ);
    for (uint32_t i = 0; match && i < instanceCount; ++i)
    {
        NodeTask task;
        std::memcpy(&task, bytes + sizeof(header) + i * sizeof(NodeTask), sizeof(task));
        match = task.instanceIndex == i && task.nodeIndex == 0;
        if (!match)
            std::fprintf(stderr, "GPU BVH init task %u: got=(%u,%u) expected=(%u,0)\n",
                         i, task.instanceIndex, task.nodeIndex, i);
    }
    mQueueReadback->Unmap();
    return match;
}

bool MeshletGpuCull::RecordResultReadback(const CommandBufferPtr& command, uint32_t instanceCount) const
{
    if (!command || !mResultReadback || instanceCount > mMaxInstances)
        return false;
    const uint32_t capacity = instanceCount * mParts;
    const uint32_t batches = mGrid.Batches(capacity);
    command->ResourceBarrier(mQueueState, ResourceAccessType::TransferSrc);
    command->ResourceBarrier(mIndirectArgs, ResourceAccessType::TransferSrc);
    command->ResourceBarrier(mCandidateParts, ResourceAccessType::TransferSrc);
    auto copy = command->CreateBlitEncoder();
    if (!copy)
        return false;
    copy->CopyBuffer(mQueueState, 0, mResultReadback, 0, sizeof(QueueState));
    copy->CopyBuffer(mIndirectArgs, 0, mResultReadback, sizeof(QueueState), batches * sizeof(DrawMeshTasksIndirectCommand));
    if (capacity)
        copy->CopyBuffer(mCandidateParts, 0, mResultReadback, sizeof(QueueState) + mIndirectArgs->GetSize(),
                         capacity * sizeof(MeshletLOD::CandidatePart));
    copy->EndEncode();
    return true;
}

bool MeshletGpuCull::ValidateResult(const RenderSystem::MeshletFileData& data, uint32_t instanceCount,
                                    std::vector<MeshletLOD::CandidatePart>& expected, uint32_t& taskCount) const
{
    if (!mResultReadback || instanceCount > mMaxInstances)
        return false;
    const auto* bytes = static_cast<const uint8_t*>(mResultReadback->Map());
    if (!bytes)
        return false;
    QueueState state;
    std::memcpy(&state, bytes, sizeof(state));
    const uint32_t count = state.candidateCount;
    const uint32_t capacity = instanceCount * mParts;
    taskCount = state.drawCount;
    bool ok = !state.overflow && !state.nodeCounts[mPasses & 1] && count <= capacity && count == expected.size() &&
              taskCount <= count && state.compactCount <= taskCount;
    if (!ok)
        std::fprintf(stderr, "GPU BVH candidates=%u expected=%zu overflow=%u pending=%u\n",
                     count, expected.size(), state.overflow, state.nodeCounts[mPasses & 1]);
    for (uint32_t i = 0; ok && i < mGrid.Batches(capacity); ++i)
    {
        DrawMeshTasksIndirectCommand args;
        std::memcpy(&args, bytes + sizeof(state) + i * sizeof(args), sizeof(args));
        const uint32_t tasks = mGrid.Tasks(taskCount, i);
        const uint32_t groupsX = mGrid.guardEmpty && !tasks ? 1 : std::min(tasks, mGrid.width);
        ok = args.groupCountX == groupsX &&
             args.groupCountY == mGrid.Rows(tasks) && args.groupCountZ == 1;
        if (!ok)
            std::fprintf(stderr, "GPU BVH batch %u: got=(%u,%u,%u) expected=(%u,%u,1)\n",
                         i, args.groupCountX, args.groupCountY, args.groupCountZ,
                         groupsX, mGrid.Rows(tasks));
    }
    std::vector<MeshletLOD::CandidatePart> actual;
    if (ok && count)
    {
        actual.resize(count);
        std::memcpy(actual.data(), bytes + sizeof(state) + mIndirectArgs->GetSize(), count * sizeof(actual.front()));
    }
    mResultReadback->Unmap();
    if (!ok)
        return false;

    std::sort(expected.begin(), expected.end());
    // The GPU keeps rejected parts after the draw range for this independent check.
    if (instanceCount == 1 && mParts <= 2048 && mGrid.Batches(capacity) <= 64)
    {
        std::vector<bool> refined(data.groups.size(), false);
        for (const auto& p : expected)
            refined[data.groupParts[p.groupPartIndex].groupIndex] = true;
        // Mirror the mesh-output guard in MeshletBuildIndirectArgs.shader.
        constexpr uint32_t meshBlock = 1024, maxMeshesPerTask = 32;
        uint32_t upper = 0, draws = 0, compact = 0;
        for (const auto& p : expected)
        {
            const auto& part = data.groupParts[p.groupPartIndex];
            const uint32_t before = upper;
            for (uint32_t j = 0; j < part.meshletCount; ++j)
            {
                const auto g = data.clusters[part.firstMeshlet + j].generatedByGroup;
                upper += g == RenderSystem::kInvalidMeshletGroup || !refined[g];
            }
            if (upper == before)
                continue;
            if (draws >= taskCount || actual[draws++] != p)
            {
                std::fprintf(stderr, "GPU BVH draw order mismatch at part %u\n", p.groupPartIndex);
                return false;
            }
            if (!mGrid.guardEmpty || upper <= meshBlock - maxMeshesPerTask)
                compact = draws;
        }
        if (mGrid.guardEmpty && upper > meshBlock * 3 / 2)
            compact = 0;
        if (draws != taskCount || compact != state.compactCount)
        {
            std::fprintf(stderr, "GPU BVH draw / compact counts %u/%u, expected %u/%u\n",
                         taskCount, state.compactCount, draws, compact);
            return false;
        }
    }
    else if (count != taskCount)
        return false;

    // Compare the complete multiset, including leaves that will issue no tasks.
    std::sort(actual.begin(), actual.end());
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto& part = actual[i];
        if (part.instanceIndex >= instanceCount || part.groupPartIndex >= mParts ||
            part != expected[i] || (i && part == actual[i - 1]))
        {
            std::fprintf(stderr, "GPU BVH candidate %u: got=(%u,%u) expected=(%u,%u)\n", i,
                         part.instanceIndex, part.groupPartIndex, expected[i].instanceIndex, expected[i].groupPartIndex);
            return false;
        }
    }
    return true;
}
