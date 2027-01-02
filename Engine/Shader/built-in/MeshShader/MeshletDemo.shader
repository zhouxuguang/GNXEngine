#ifndef MESHLET_DEMO_SHADER_H
#define MESHLET_DEMO_SHADER_H

#include "../GNXEngineVariables.hlsl"
#include "../Culling.hlsl"

#include "MeshletParams.hlsl"
#include "MeshletTraversal.hlsl"
#include "MeshletLOD.hlsl"

struct Vertex
{
    float Position[3];
};

struct Meshlet
{
    uint VertexOffset;
    uint TriangleOffset;
    uint VertexCount;
    uint TriangleCount;
    float4 BoundingSphere;
    float LodError;
    float ParentLodError;
    float2 _pad;
    float4 ParentBoundingSphere;
};

struct LodGroup
{
    float4 ParentSphere;
    float ParentError;
    uint Padding[3];
};

StructuredBuffer<Vertex> Vertices;
StructuredBuffer<Meshlet> Meshlets;
StructuredBuffer<uint> VertexIndices;
StructuredBuffer<uint> TriangleIndices;
StructuredBuffer<uint2> CandidateParts;
StructuredBuffer<uint> QueueState;
StructuredBuffer<uint2> ClusterLinks; // x = memberOfGroup, y = generatedByGroup
StructuredBuffer<LodGroup> LodGroups;
StructuredBuffer<LodLeaf> LodLeaves;
RWStructuredBuffer<uint> SelectionFeedback;

struct MeshOutput
{
    float4 Position : SV_POSITION;
    nointerpolation float4 Color : COLOR;
    float3 ViewPosition : TEXCOORD0;
};

#define AS_GROUP_SIZE 32
#define INVALID_GROUP 0xffffffffu

struct Payload
{
    uint InstanceIndex;
    uint MeshletIndices[AS_GROUP_SIZE];
    uint LodIndex;
    float PixelErrors[AS_GROUP_SIZE];
};

groupshared Payload sPayload;
groupshared uint sVisibleMask;
groupshared uint2 sRange;

// §6.5.1, equations (6-7)..(6-9). The same group must produce exactly the same
// value on either side of a replacement, including when it lies on the cut.
float ProjectGroupError(uint groupIndex, Instance inst)
{
    if (groupIndex == INVALID_GROUP)
        return 0.0; // LOD0 has no generator

    LodGroup group = LodGroups[groupIndex];
    return ProjectLODError(group.ParentSphere, group.ParentError, inst);
}

[numthreads(AS_GROUP_SIZE, 1, 1)]
void TS(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    bool useBVH = (gTaskFlags & USE_BVH) != 0;
    uint count = useBVH ? QueueState[DRAW_COUNT] : gInstanceCount * gTaskCount;
    uint taskIndex = gBatchBase + gid.x + gid.y * gGroupsX;
    bool guard = false;
    if ((gTaskFlags & GUARD_EMPTY) != 0)
    {
        // Empty commands precede the work. Fill complete rows from the start.
        uint last = count ? (count - 1) / gGroupsX * gGroupsX : 0;
        taskIndex = gBatchBase > last ? count : last - gBatchBase + gid.x;
        guard = gid.x + 1 >= gGroupsX || taskIndex + 1 >= count;
    }
    if (gtid == 0)
    {
        sVisibleMask = 0;
        sRange = uint2(0, 0);
        sPayload.InstanceIndex = 0;
        sPayload.LodIndex = 0;
        if (taskIndex < count)
        {
            uint2 task;
            if (useBVH)
                task = CandidateParts[taskIndex];
            else
                task = uint2(taskIndex / gTaskCount, taskIndex % gTaskCount);
            LodLeaf leaf = LodLeaves[task.y];
            sPayload.InstanceIndex = task.x;
            // The BVH already applied the parent error test at the leaf.
            if (useBVH || ProjectGroupError(leaf.GroupIndex, Instances[gFirstInstance + task.x]) > gPixelThreshold)
            {
                sRange = uint2(leaf.FirstMeshlet, leaf.MeshletCount);
                sPayload.LodIndex = leaf.Level;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    uint id = sRange.x + gtid;
    float error = 0.0;
    bool selected = gtid < sRange.y;
    if (selected)
    {
        Instance inst = Instances[gFirstInstance + sPayload.InstanceIndex];
        // §6.5.4. Each member can have a different generating group.
        error = ProjectGroupError(ClusterLinks[id].y, inst);
        selected = error <= gPixelThreshold;

        if (selected && gFrustumCull != 0)
        {
            // Cull the actual geometry, not the (usually much larger) LOD sphere.
            float4 bounds = Meshlets[id].BoundingSphere;
            float3 center = mul(float4(bounds.xyz, 1.0), inst.M).xyz;
            selected = SphereInFrustum(center, bounds.w * inst.Scale.x, frustumPlanes);
        }
    }

    if (selected)
        InterlockedOr(sVisibleMask, 1u << gtid);
    GroupMemoryBarrierWithGroupSync();
    uint bits = sVisibleMask;
    uint n = countbits(bits);
    if (selected)
    {
        uint index = countbits(bits & ((1u << gtid) - 1u));
        sPayload.MeshletIndices[index] = id;
        sPayload.PixelErrors[index] = error;
    }
    // A batch with no mesh invocations can reuse stale output on Intel Metal.
    // Its last task supplies an empty mesh with no geometry or feedback writes.
    if (guard && n == 0)
    {
        if (gtid == 0)
            sPayload.MeshletIndices[0] = INVALID_GROUP;
        n = 1;
    }
    GroupMemoryBarrierWithGroupSync();
    DispatchMesh(n, 1, 1, sPayload);
}

float3 IdColor(uint id)
{
    float hue = frac(float(id) * 0.61803399);
    float3 rgb = saturate(abs(frac(hue + float3(0, 2.0 / 3.0, 1.0 / 3.0)) * 6.0 - 3.0) - 1.0);
    return 0.12 + 0.78 * rgb;
}

float3 DebugColor(uint id, uint level, float error, uint instanceIndex)
{
    if (gViewMode == 1)
        return IdColor(id);
    if (gViewMode == 2)
        return IdColor(ClusterLinks[id].x);
    if (gViewMode == 3)
    {
        float t = saturate(error / max(gPixelThreshold, 1e-8));
        return lerp(lerp(float3(0.03, 0.13, 0.68), float3(0.07, 0.95, 0.8), saturate(2 * t)),
                    float3(1.0, 0.12, 0.015), saturate(2 * t - 1));
    }
    if (gViewMode == 4)
    {
        // Keep the surface quiet under the CPU BVH overlay. Highlight only
        // clusters actually drawn for the selected instance and group part.
        if (instanceIndex != gInspectedInstance)
            return float3(0.13, 0.17, 0.22);
        if (id >= gHighlightFirst && id - gHighlightFirst < gHighlightCount)
            return float3(1.0, 0.61, 0.14);
        return float3(0.37, 0.46, 0.56);
    }
    return IdColor(level + 2);
}

[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void MS(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
        in payload Payload payload,
        out indices uint3 triangles[124],
        out vertices MeshOutput vertices[64])
{
    uint id = payload.MeshletIndices[gid];
    uint instanceIndex = payload.InstanceIndex;
    bool valid = id != INVALID_GROUP;
    Meshlet m = Meshlets[valid ? id : 0];
    SetMeshOutputCounts(valid ? m.VertexCount : 0, valid ? m.TriangleCount : 0);
    if (!valid)
        return;

    // Record actual mesh invocations, after task compaction and DispatchMesh.
    // Counts detect duplicate invocations that an ID mask alone would conceal.
    if (gtid == 0 && gCapture != 0)
    {
        InterlockedAdd(SelectionFeedback[2 * instanceIndex], 1u);
        InterlockedAdd(SelectionFeedback[2 * instanceIndex + 1], m.TriangleCount);
        InterlockedAdd(SelectionFeedback[2 * gInstanceCount + payload.LodIndex], 1u);
        if (gCapture == 2)
        {
            uint word = 2 * gInstanceCount + gLevelCount + instanceIndex * gMaskWords + id / 32;
            InterlockedOr(SelectionFeedback[word], 1u << (id % 32));
        }
    }

    if (gtid < m.TriangleCount)
    {
        uint packed = TriangleIndices[m.TriangleOffset + gtid];
        triangles[gtid] = uint3(packed, packed >> 8, packed >> 16) & 255u;
    }

    float3 color = DebugColor(id, payload.LodIndex, payload.PixelErrors[gid], instanceIndex);
    if (gtid < m.VertexCount)
    {
        Vertex vertex = Vertices[VertexIndices[m.VertexOffset + gtid]];
        float4 pos = float4(vertex.Position[0], vertex.Position[1], vertex.Position[2], 1.0);
        float4 world = mul(pos, Instances[gFirstInstance + instanceIndex].M);
        float4 view = mul(world, MATRIX_V);
        vertices[gtid].Position = mul(view, MATRIX_P);
        vertices[gtid].ViewPosition = view.xyz;
        vertices[gtid].Color = float4(color, gShaded != 0 && gViewMode != 3 ? 1.0 : 0.0);
    }
}

float4 PS(MeshOutput input) : SV_TARGET
{
    // Flat geometric normals keep the diagnostic view useful without a normal
    // stream. Heatmap colors are deliberately independent of illumination.
    float3 n = cross(ddy(input.ViewPosition), ddx(input.ViewPosition));
    n *= rsqrt(max(dot(n, n), 1e-20));
    float diffuse = saturate(dot(n, normalize(float3(-0.4, 0.65, 0.8))));
    float light = lerp(1.0, 0.32 + 0.75 * diffuse, input.Color.w);
    return float4(input.Color.rgb * light, 1);
}

#endif
