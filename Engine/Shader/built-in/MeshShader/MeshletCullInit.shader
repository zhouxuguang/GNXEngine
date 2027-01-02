// Only the first field of the existing MeshletLOD::Params buffer is needed.
cbuffer cbMeshletParams
{
    uint gInstanceCount;
};

RWStructuredBuffer<uint2> NodeQueueA;
RWStructuredBuffer<uint4> QueueState; // node counts A/B, candidate count, overflow
RWStructuredBuffer<uint> IndirectArgs; // Three tightly packed uints, 12 bytes.

[numthreads(64, 1, 1)]
void CS(uint3 tid : SV_DispatchThreadID)
{
    if (tid.x == 0)
    {
        // Queue B and the candidate list are empty regardless of their old contents.
        QueueState[0] = uint4(gInstanceCount, 0, 0, 0);
        IndirectArgs[0] = 0;
        IndirectArgs[1] = 0;
        IndirectArgs[2] = 0;
    }
    // MPG3 stores the hierarchy root at node zero. Instance IDs are relative.
    if (tid.x < gInstanceCount)
        NodeQueueA[tid.x] = uint2(tid.x, 0);
}
