#include "MeshletGpuCull.h"
#include "Runtime/RenderCore/include/RenderDescriptor.h"
#include "Runtime/RenderSystem/include/ShaderAssetLoader.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>

using namespace RenderCore;

namespace
{
struct CandidatePart { uint32_t instanceIndex, groupPartIndex; };
static_assert(sizeof(CandidatePart) == 8);
static_assert(sizeof(DrawMeshTasksIndirectCommand) == 12);
static_assert(offsetof(MeshletLOD::Params, instanceCount) == 0);

// An unspecified device limit still has to fit RCBufferDesc::size.
constexpr uint32_t BufferBytes(uint64_t count, uint32_t stride, uint32_t limit)
{
    return count <= (limit ? limit : UINT32_MAX) / stride ? uint32_t(count * stride) : 0;
}
static_assert(BufferBytes(1, 80, 80) == 80 && BufferBytes(1, 80, 79) == 0);
static_assert(BufferBytes(uint64_t(UINT32_MAX) + 1, 8, 0) == 0);
}

float MeshletGpuCull::ConservativePadding(double radius)
{
    // Rounding down could discard a cluster whose sphere just touches a plane.
    const float value = float(radius);
    return value < radius ? std::nextafter(value, std::numeric_limits<float>::infinity()) : value;
}

bool MeshletGpuCull::Init(const RenderDevicePtr& device, const RenderSystem::MeshletFileData& data,
                          const MeshletLOD::BVHLayout& layout, uint32_t maxInstances)
{
    const auto& nodes = data.hierarchy.nodes;
    if (!device || !maxInstances || nodes.empty() || data.hierarchy.rootIndex != 0 ||
        nodes.size() != layout.nodes.size())
        return false;

    // A level is consumed completely before its queue is reused. Leaves from
    // different depths accumulate in a single list of original (unmerged) parts.
    size_t widest = 0;
    for (const auto& layer : layout.layers)
        widest = std::max(widest, layer.size());
    const uint64_t queueCapacity = uint64_t(widest) * maxInstances;
    const uint64_t partCapacity = uint64_t(data.groupParts.size()) * maxInstances;
    const uint32_t limit = device->GetFeatures().limits.maxStorageBufferRange;
    const uint32_t nodeBytes = BufferBytes(nodes.size(), sizeof(RenderSystem::MeshletHierarchyNode), limit);
    const uint32_t paddingBytes = BufferBytes(nodes.size(), sizeof(float), limit);
    const uint32_t queueBytes = BufferBytes(queueCapacity, sizeof(NodeTask), limit);
    const uint32_t partBytes = BufferBytes(partCapacity, sizeof(CandidatePart), limit);
    if (!nodeBytes || !paddingBytes || !queueBytes || !partBytes)
    {
        std::fprintf(stderr, "Meshlet BVH buffers exceed storage range: nodes=%zu width=%zu parts=%zu instances=%u limit=%u\n",
                     nodes.size(), widest, data.groupParts.size(), maxInstances, limit);
        return false;
    }

    std::vector<float> padding;
    padding.reserve(layout.nodes.size());
    for (const auto& entry : layout.nodes)
        padding.push_back(ConservativePadding(entry.spherePadding));

    auto create = [&](RCBufferPtr& buffer, const char* name, uint32_t bytes,
                      RCBufferUsage extra = RCBufferUsage::Unknown, const void* initial = nullptr)
    {
        const RCBufferDesc desc(bytes, RCBufferUsage::StorageBuffer | extra, StorageModePrivate);
        buffer = initial ? device->CreateBuffer(desc, initial) : device->CreateBuffer(desc);
        if (!buffer || !buffer->IsValid())
        {
            std::fprintf(stderr, "Meshlet could not allocate %s (%u bytes)\n", name, bytes);
            return false;
        }
        buffer->SetName(name);
        return true;
    };

    // Publish only a complete set. Shared handles release partial allocations on failure.
    MeshletGpuCull next;
    const auto shader = RenderSystem::LoadShaderAsset("MeshShader/MeshletCullInit");
    if (!shader.computeShader)
        return false;
    next.mInitPipeline = device->CreateComputePipeline(*shader.computeShader);
    if (!next.mInitPipeline)
        return false;
    uint32_t y = 0, z = 0;
    next.mInitPipeline->GetThreadGroupSizes(next.mInitThreads, y, z);
    if (!next.mInitThreads || y != 1 || z != 1)
        return false;
    next.mMaxInstances = maxInstances;

    constexpr auto src = RCBufferUsage::TransferSrc;
    constexpr auto validationTransfers = src | RCBufferUsage::TransferDst;
    if (!create(next.mHierarchyNodes, "Meshlet_HierarchyNodes", nodeBytes, src, nodes.data()) ||
        !create(next.mNodePadding, "Meshlet_NodePadding", paddingBytes, src, padding.data()) ||
        !create(next.mNodeQueues[0], "Meshlet_NodeQueueA", queueBytes, validationTransfers) ||
        !create(next.mNodeQueues[1], "Meshlet_NodeQueueB", queueBytes) ||
        !create(next.mCandidateParts, "Meshlet_CandidateParts", partBytes, src) ||
        !create(next.mQueueState, "Meshlet_QueueState", sizeof(QueueState), validationTransfers) ||
        !create(next.mIndirectArgs, "Meshlet_IndirectArgs", sizeof(DrawMeshTasksIndirectCommand),
                RCBufferUsage::IndirectBuffer | validationTransfers))
        return false;

    *this = std::move(next);
    std::printf("GPU BVH buffers layers=%zu instances=%u queueCapacity=%u partCapacity=%u nodeBytes=%u paddingBytes=%u\n",
                layout.layers.size(), maxInstances, uint32_t(queueCapacity), uint32_t(partCapacity), nodeBytes, paddingBytes);
    return true;
}

bool MeshletGpuCull::InitQueues(const CommandBufferPtr& command, const UniformBufferPtr& params,
                                uint32_t instanceCount) const
{
    if (!command || !params || !IsReady() || instanceCount > mMaxInstances)
        return false;

    const float color[] = {0.1f, 0.6f, 0.9f, 1.0f};
    SCOPED_DEBUGMARKER_EVENT(command, "MeshletCullInit", color);
    command->ResourceBarrier(mNodeQueues[0], ResourceAccessType::ComputeShaderWrite);
    command->ResourceBarrier(mQueueState, ResourceAccessType::ComputeShaderWrite);
    command->ResourceBarrier(mIndirectArgs, ResourceAccessType::ComputeShaderWrite);
    auto encoder = command->CreateComputeEncoder();
    if (!encoder)
        return false;
    encoder->SetComputePipeline(mInitPipeline);
    encoder->SetUniformBuffer("cbMeshletParams", params);
    encoder->SetStorageBuffer("NodeQueueA", mNodeQueues[0]);
    encoder->SetStorageBuffer("QueueState", mQueueState);
    encoder->SetStorageBuffer("IndirectArgs", mIndirectArgs);
    // Thread zero resets the counters and indirect command even for an empty view.
    const uint32_t groups = instanceCount ? 1 + (instanceCount - 1) / mInitThreads : 1;
    encoder->Dispatch(groups, 1, 1);
    encoder->EndEncode();
    return true;
}
