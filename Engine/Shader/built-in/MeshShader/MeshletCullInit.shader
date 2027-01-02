#include "MeshletTraversal.hlsl"

// Only the first field of the existing MeshletLOD::Params buffer is needed.
cbuffer cbMeshletParams
{
    uint gInstanceCount;
};

RWStructuredBuffer<uint2> NodeQueueA;
RWStructuredBuffer<uint> QueueState;
RWStructuredBuffer<uint> IndirectArgs; // Three tightly packed uints per command.

[numthreads(64, 1, 1)]
void CS(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x == 0)
    {
        // Queue B and the candidate list are empty regardless of their old contents.
        QueueState[0] = gInstanceCount;
        QueueState[1] = 0;
        QueueState[CANDIDATE_COUNT] = 0;
        QueueState[OVERFLOW] = 0;
        QueueState[DRAW_COUNT] = 0;
        QueueState[COMPACT_COUNT] = 0;
        IndirectArgs[0] = 0;
        IndirectArgs[1] = 0;
        IndirectArgs[2] = 0;
        uint3 dispatch = NodeDispatch(gInstanceCount);
        IndirectArgs[DISPATCH_WORD] = dispatch.x;
        IndirectArgs[DISPATCH_WORD + 1] = dispatch.y;
        IndirectArgs[DISPATCH_WORD + 2] = dispatch.z;
    }
    // MPG3 stores the hierarchy root at node zero. Instance IDs are relative.
    if (tid.x < gInstanceCount)
        NodeQueueA[tid.x] = uint2(tid.x, 0);
}
