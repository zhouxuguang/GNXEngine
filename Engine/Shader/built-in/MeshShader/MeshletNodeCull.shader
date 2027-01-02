#include "../GNXEngineVariables.hlsl"
#include "MeshletParams.hlsl"
#include "MeshletLOD.hlsl"
#include "MeshletTraversal.hlsl"

// MeshletHierarchyNode, 80 bytes. Keep the packed page fields opaque.
struct Node
{
    float4 LodSphere;
    float4 CenterError;
    float3 Extent;
    uint Part;
    uint4 Children;
    uint4 Page;
};
StructuredBuffer<Node> HierarchyNodes;
StructuredBuffer<float> NodePadding;
StructuredBuffer<uint2> InputQueue;
RWStructuredBuffer<uint2> CandidateParts;
RWStructuredBuffer<uint> QueueState;

bool BoxInFrustum(Node node, float padding, Instance inst)
{
    float3 c = node.CenterError.xyz;
    float3 center = mul(float4(c, 1.0), inst.M).xyz;
    float scaledPadding = padding * inst.Scale.x;
    float3 magnitude = (abs(c) + node.Extent) * inst.Scale.x + abs(inst.M[3].xyz);
    float bound = scaledPadding + dot(magnitude, float3(1, 1, 1));
    [unroll]
    for (uint i = 0; i < 6; ++i)
    {
        float4 p = frustumPlanes[i];
        float3 axes = mul((float3x3)inst.M, p.xyz);
        float radius = scaledPadding + dot(abs(axes), node.Extent);
        // Keep tangencies and floating-point uncertainty for the final sphere test.
        float margin = (8.0 * 1.1920928955078125e-7) * (bound + abs(p.w));
        if (dot(p.xyz, center) + p.w + radius < -margin)
            return false;
    }
    return true;
}

// Return the children to enqueue, appending passing leaves across all depths.
uint VisitNode(uint2 task, out uint4 children)
{
    children = 0xffffffffu;
    Node node = HierarchyNodes[task.y];
    Instance inst = Instances[gFirstInstance + task.x];
    if (ProjectLODError(node.LodSphere, node.CenterError.w, inst) <= gPixelThreshold)
        return 0;
    if (gFrustumCull != 0 && !BoxInFrustum(node, NodePadding[task.y], inst))
        return 0;

    uint start;
    if (node.Children.x == 0xffffffffu)
    {
        InterlockedAdd(QueueState[CANDIDATE_COUNT], 1, start);
        if (start < gPartCapacity)
            CandidateParts[start] = uint2(task.x, node.Part);
        else
            InterlockedOr(QueueState[OVERFLOW], 1);
        return 0;
    }

    // MPG3 packs valid children at the front.
    children = node.Children;
    return 1u + uint(node.Children.y != 0xffffffffu) +
             uint(node.Children.z != 0xffffffffu) + uint(node.Children.w != 0xffffffffu);
}

RWStructuredBuffer<uint2> OutputQueue;

// One workgroup expands a single root through up to four quadtree levels.
// Use 1, 4, 16 and 64 lanes, leaving only the next frontier in global memory.
groupshared uint instanceIndex;
groupshared uint4 level1;
groupshared uint4 level2[4];
groupshared uint4 level3[16];

uint4 Expand(uint instance, uint node)
{
    uint4 children = 0xffffffffu;
    if (node != 0xffffffffu)
        VisitNode(uint2(instance, node), children);
    return children;
}

[numthreads(NODE_THREADS, 1, 1)]
void CS(uint lane : SV_GroupIndex, uint3 group : SV_GroupID)
{
    const uint invalid = 0xffffffffu;
    uint index = group.x + group.y * DISPATCH_WIDTH;
    if (index >= QueueState[gReadQueue])
        return;
    if (lane == 0)
    {
        uint2 root = InputQueue[index];
        instanceIndex = root.x;
        level1 = Expand(root.x, root.y);
    }
    GroupMemoryBarrierWithGroupSync();
    if (level1.x == invalid)
        return;
    uint instance = instanceIndex;
    if (lane < 4)
        level2[lane] = Expand(instance, level1[lane]);
    GroupMemoryBarrierWithGroupSync();
    if (lane < 16)
        level3[lane] = Expand(instance, level2[lane / 4][lane % 4]);
    GroupMemoryBarrierWithGroupSync();

    uint node = level3[lane / 4][lane % 4];
    if (node == invalid)
        return;
    uint4 children;
    uint n = VisitNode(uint2(instance, node), children);
    if (n == 0)
        return;

    uint start;
    InterlockedAdd(QueueState[1 - gReadQueue], n, start);
    if (start + n > gQueueCapacity)
    {
        InterlockedOr(QueueState[OVERFLOW], 1);
        return;
    }
    for (uint i = 0; i < n; ++i)
        OutputQueue[start + i] = uint2(instance, children[i]);
}
