#include "MeshletParams.hlsl"
#include "MeshletTraversal.hlsl"

RWStructuredBuffer<uint> QueueState;
RWStructuredBuffer<uint> IndirectArgs;
RWStructuredBuffer<uint2> CandidateParts;
StructuredBuffer<LodLeaf> LodLeaves;
StructuredBuffer<uint2> ClusterLinks;

// One workgroup can order small single-instance cuts in the original MPG3
// order. This keeps depth ties (especially in wireframe) deterministic.
#define ORDERED_PARTS 2048
groupshared uint expanded[ORDERED_PARTS / 32];
groupshared uint potential[ORDERED_PARTS];
groupshared uint3 offsets[64];

uint OrderParts(uint lane, uint count)
{
    expanded[lane] = 0;
    for (uint i = lane; i < gTaskCount; i += 64)
        potential[i] = 0;
    GroupMemoryBarrierWithGroupSync();

    // A group with even one passing leaf is above the error threshold.
    // None of the coarser clusters it generated can pass the final LOD cut.
    for (uint i = lane; i < count; i += 64)
    {
        uint group = LodLeaves[CandidateParts[i].y].GroupIndex;
        InterlockedOr(expanded[group / 32], 1u << (group % 32));
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint i = lane; i < count; i += 64)
    {
        uint part = CandidateParts[i].y;
        LodLeaf leaf = LodLeaves[part];
        uint n = 0;
        for (uint j = 0; j < leaf.MeshletCount; ++j)
        {
            uint generator = ClusterLinks[leaf.FirstMeshlet + j].y;
            if (generator == 0xffffffffu)
                ++n;
            else if ((expanded[generator / 32] & (1u << (generator % 32))) == 0)
                ++n;
        }
        potential[part] = n + 1; // 0 = not reached, 1 = reached but cannot contribute
    }
    AllMemoryBarrierWithGroupSync();

    // Prefix sums of contributing parts, rejected parts and an upper bound
    // on the number of mesh workgroups (before the final sphere test).
    uint span = (gTaskCount + 63) / 64;
    uint first = lane * span;
    uint end = min(first + span, gTaskCount);
    uint3 local = 0;
    for (uint i = first; i < end; ++i)
    {
        uint n = potential[i];
        local += uint3(n > 1, n == 1, n > 0 ? n - 1 : 0);
    }
    offsets[lane] = local;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 1; step < 64; step *= 2)
    {
        if (lane >= step)
            local += offsets[lane - step];
        GroupMemoryBarrierWithGroupSync();
        offsets[lane] = local;
        GroupMemoryBarrierWithGroupSync();
    }
    uint3 total = offsets[63];
    uint3 base = lane ? offsets[lane - 1] : uint3(0, 0, 0);
    // The UHD 630 can change coverage if primitive counts change near the
    // 1024-mesh-workgroup boundary. Leave a full 32-meshlet task of slack.
    // Use the original primitive stream throughout larger cuts.
    const uint meshBlock = 1024;
    const uint maxMeshesPerTask = 32;
    bool guarded = (gTaskFlags & GUARD_EMPTY) != 0;
    uint compact = 0;
    for (uint i = first; i < end; ++i)
    {
        uint n = potential[i];
        if (n > 1)
        {
            CandidateParts[base.x++] = uint2(0, i);
            base.z += n - 1;
            if (!guarded || (total.z <= meshBlock * 3 / 2 && base.z <= meshBlock - maxMeshesPerTask))
                compact = base.x;
        }
        else if (n == 1)
            CandidateParts[count - 1 - base.y++] = uint2(0, i);
    }
    if (compact)
        InterlockedMax(QueueState[COMPACT_COUNT], compact);
    return total.x;
}

[numthreads(64, 1, 1)]
void CS(uint3 tid : SV_DispatchThreadID)
{
    if (gReadQueue < 2)
    {
        if (tid.x == 0)
        {
            // A separate dispatch resets the output count before any node appends.
            QueueState[1 - gReadQueue] = 0;
            uint nodes = QueueState[OVERFLOW] ? 0 : QueueState[gReadQueue];
            uint3 dispatch = NodeDispatch(nodes);
            IndirectArgs[DISPATCH_WORD] = dispatch.x;
            IndirectArgs[DISPATCH_WORD + 1] = dispatch.y;
            IndirectArgs[DISPATCH_WORD + 2] = dispatch.z;
        }
        return;
    }

    uint capacity = gInstanceCount * gTaskCount;
    uint count = QueueState[OVERFLOW] ? 0 : QueueState[CANDIDATE_COUNT];
    uint lastBatch = (max(1u, capacity) - 1) / gBatchSize;
    if (gInstanceCount == 1 && gTaskCount <= ORDERED_PARTS && lastBatch < 64)
    {
        // A lone leaf is already in order. Its generators are all finer groups.
        if (count > 1)
            count = OrderParts(tid.x, count);
        else if (tid.x == 0)
            QueueState[COMPACT_COUNT] = count;
    }
    if (tid.x == 0)
        QueueState[DRAW_COUNT] = count;
    if (tid.x > lastBatch)
        return;
    uint base = tid.x * gBatchSize;
    uint remaining = count > base ? min(count - base, gBatchSize) : 0;
    // A zero-width indirect draw can replay the preceding mesh grid on Intel Metal.
    bool guard = (gTaskFlags & GUARD_EMPTY) != 0;
    // Guarded commands execute in reverse slot order. Only slot zero can be partial.
    if (guard && remaining)
        remaining = tid.x ? gBatchSize : 1 + (count - 1) % gBatchSize;
    IndirectArgs[3 * tid.x] = guard && remaining == 0 ? 1 : min(remaining, gGroupsX);
    IndirectArgs[3 * tid.x + 1] = max(1u, (remaining + gGroupsX - 1) / gGroupsX);
    IndirectArgs[3 * tid.x + 2] = 1;
}
