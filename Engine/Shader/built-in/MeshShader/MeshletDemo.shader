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
    uint CullBackfaces;
    uint InstanceIndex;
    uint MeshletCount;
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
        sPayload.CullBackfaces = 0;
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
            sPayload.CullBackfaces = useBVH && taskIndex < QueueState[COMPACT_COUNT] ? 1 : 0;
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
    if (gtid == 0)
        sPayload.MeshletCount = n;
    GroupMemoryBarrierWithGroupSync();

    // Intel UHD 630 can drop raster output at 1024-mesh-group boundaries even
    // when every invocation runs. Keep the last slot of each eight empty.
    // A completely empty batch also needs one invocation to retire stale output.
    uint groups = (gTaskFlags & GUARD_EMPTY) != 0 ? ((n + 6u) / 7u) * 8u : n;
    DispatchMesh(guard && n == 0 ? 1u : groups, 1, 1, sPayload);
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

groupshared float3 sProjected[64];
groupshared uint sAlive[4];

// Only reject definite backfaces. Keep triangles intersecting the near plane
// and allow for the rasterizer snapping both endpoints to subpixel positions.
bool KeepTriangle(uint3 index)
{
    float3 a = sProjected[index.x], b = sProjected[index.y], c = sProjected[index.z];
    float2 d = b.xy - a.xy, e = c.xy - a.xy;
    float det = d.x * e.y - d.y * e.x;
    float margin = 0.02 * dot(abs(d) + abs(e), 1.0.xx) + 0.001;
    return min(a.z, min(b.z, c.z)) <= _ProjectionParams.y || det >= -margin;
}

[outputtopology("triangle")]
[numthreads(64, 1, 1)]
void MS(uint gtid : SV_GroupThreadID, uint gid : SV_GroupID,
        in payload Payload payload,
        out indices uint3 triangles[124],
        out vertices MeshOutput vertices[64])
{
    bool guarded = (gTaskFlags & GUARD_EMPTY) != 0;
    uint index = guarded ? gid - gid / 8u : gid;
    bool valid = index < payload.MeshletCount && (!guarded || gid % 8u != 7u);
    if (!valid)
        index = 0;
    uint id = valid ? payload.MeshletIndices[index] : 0;
    uint instanceIndex = payload.InstanceIndex;
    Meshlet m = Meshlets[id];
    float4 view = 0, clip = 0;
    bool cullBackfaces = valid && payload.CullBackfaces != 0;
    if (valid && gtid < m.VertexCount)
    {
        Vertex vertex = Vertices[VertexIndices[m.VertexOffset + gtid]];
        float4 pos = float4(vertex.Position[0], vertex.Position[1], vertex.Position[2], 1.0);
        float4 world = mul(pos, Instances[gFirstInstance + instanceIndex].M);
        view = mul(world, MATRIX_V);
        clip = mul(view, MATRIX_P);
        if (cullBackfaces)
            sProjected[gtid] = float3(clip.xy * (0.5 * _ScreenParams.xy / max(clip.w, 1e-6)), clip.w);
    }

    uint total = valid ? m.TriangleCount : 0;
    uint4 flags = 0, n = 0;
    if (cullBackfaces)
    {
        if (gtid < 4)
            sAlive[gtid] = 0;
        GroupMemoryBarrierWithGroupSync();
        for (uint tri = gtid; tri < m.TriangleCount; tri += 64)
        {
            uint packed = TriangleIndices[m.TriangleOffset + tri];
            uint3 idx = uint3(packed, packed >> 8, packed >> 16) & 255u;
            if (KeepTriangle(idx))
                InterlockedOr(sAlive[tri / 32], 1u << (tri % 32));
        }
        GroupMemoryBarrierWithGroupSync();
        flags = uint4(sAlive[0], sAlive[1], sAlive[2], sAlive[3]);
        n = countbits(flags);
        total = n.x + n.y + n.z + n.w;
    }
    SetMeshOutputCounts(total == 0 ? 0 : m.VertexCount, total);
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

    for (uint t = gtid; t < m.TriangleCount; t += 64)
    {
        uint slot = t;
        if (cullBackfaces)
        {
            // Prefix counts retain the original order of surviving primitives.
            uint word = t / 32, bit = 1u << (t % 32);
            if ((flags[word] & bit) == 0)
                continue;
            slot = countbits(flags[word] & (bit - 1)) + (word > 0 ? n.x : 0)
                   + (word > 1 ? n.y : 0) + (word > 2 ? n.z : 0);
        }
        uint packed = TriangleIndices[m.TriangleOffset + t];
        triangles[slot] = uint3(packed, packed >> 8, packed >> 16) & 255u;
    }

    float3 color = DebugColor(id, payload.LodIndex, payload.PixelErrors[index], instanceIndex);
    if (gtid < m.VertexCount && total != 0)
    {
        vertices[gtid].Position = clip;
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
