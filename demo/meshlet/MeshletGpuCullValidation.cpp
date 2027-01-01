#include "MeshletGpuCull.h"
#include "MeshletLOD.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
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
    if (!mNodeReadback || !mNodeReadback->IsValid() || !mPaddingReadback || !mPaddingReadback->IsValid())
        return false;

    command->ResourceBarrier(mHierarchyNodes, ResourceAccessType::TransferSrc);
    command->ResourceBarrier(mNodePadding, ResourceAccessType::TransferSrc);
    auto copy = command->CreateBlitEncoder();
    if (!copy)
        return false;
    copy->CopyBuffer(mHierarchyNodes, 0, mNodeReadback, 0, mHierarchyNodes->GetSize());
    copy->CopyBuffer(mNodePadding, 0, mPaddingReadback, 0, mNodePadding->GetSize());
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
