#ifndef MESHLET_DEMO_SHADER_H
#define MESHLET_DEMO_SHADER_H

#include "../GNXEngineVariables.hlsl"
#include "../Culling.hlsl"

// See MeshletLOD::Params.
cbuffer cbMeshletParams
{
    uint gInstanceCount;
    uint gFirstInstance;
    uint gTaskCount;
    uint gMaskWords;
    uint gViewMode;
    uint gFrustumCull;
    uint gCapture;
    uint gShaded;
    float gPixelThreshold;
    uint gGroupsX;
    uint gLevelCount;
    uint gInspectedInstance;
    uint gHighlightFirst;
    uint gHighlightCount;
    uint2 gPadding;
};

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

struct Instance
{
    float4x4 M;
    float4 Scale; // x bounds the world-space stretch, including non-uniform scales
};

struct LodGroup
{
    float4 ParentSphere;
    float ParentError;
    uint Padding[3];
};

// Matches MeshletGroupPart. A leaf is a contiguous part of one group in one page.
// All pages are resident, so FirstMeshlet is already a global buffer index.
struct LodLeaf
{
    uint GroupIndex;
    uint PageIndex;
    uint Level;
    uint FirstMeshlet;
    uint MeshletCount;
};

StructuredBuffer<Vertex> Vertices;
StructuredBuffer<Meshlet> Meshlets;
StructuredBuffer<uint> VertexIndices;
StructuredBuffer<uint> TriangleIndices;
StructuredBuffer<Instance> Instances;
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
#define INFINITE_ERROR asfloat(0x7f800000u)

struct Payload
{
    uint InstanceIndex;
    uint MeshletIndices[AS_GROUP_SIZE];
    uint LodIndex;
    float PixelErrors[AS_GROUP_SIZE];
};

groupshared Payload sPayload;
groupshared uint sVisibleCount;
groupshared uint2 sRange;

// §6.5.1, equations (6-7)..(6-9). The same group must produce exactly the same
// value on either side of a replacement, including when it lies on the cut.
float ProjectGroupError(uint groupIndex, Instance inst)
{
    if (groupIndex == INVALID_GROUP)
        return 0.0; // LOD0 has no generator

    LodGroup group = LodGroups[groupIndex];
    if (group.ParentError == 0.0)
        return 0.0;
    if (asuint(group.ParentError) == 0x7f800000u)
        return INFINITE_ERROR; // virtual parent of the coarsest level

    precise float4 world = mul(float4(group.ParentSphere.xyz, 1.0), inst.M);
    precise float3 center = mul(world, MATRIX_V).xyz;
    precise float z = -center.z;
    precise float radius = group.ParentSphere.w * inst.Scale.x;
    precise float nearest = z - radius;
    if (nearest <= _ProjectionParams.y)
        return INFINITE_ERROR; // no finite perspective bound across the near plane

    // Rationalize cos(beta+gamma) to avoid subtracting two nearly equal terms
    // for off-axis spheres close to the camera.
    precise float xy2 = dot(center.xy, center.xy);
    precise float zzMinusRR = nearest * (z + radius);
    precise float cosAlpha = zzMinusRR / (z * sqrt(xy2 + zzMinusRR) + radius * sqrt(xy2));
    precise float focalPixels = 0.5 * _ScreenParams.x * abs(MATRIX_NoJitterP[0][0]);
    precise float pixels = focalPixels * (group.ParentError * inst.Scale.x) / (nearest * cosAlpha);
    return pixels;
}

[numthreads(AS_GROUP_SIZE, 1, 1)]
void TS(uint gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
    uint taskIndex = gid.x + gid.z * gGroupsX;
    if (gtid == 0)
    {
        sVisibleCount = 0;
        sRange = uint2(0, 0);
        sPayload.InstanceIndex = gid.y;
        sPayload.LodIndex = 0;
        if (gid.y < gInstanceCount && taskIndex < gTaskCount)
        {
            // §6.5.3. Reject the entire leaf before reading any cluster data.
            LodLeaf leaf = LodLeaves[taskIndex];
            float parent = ProjectGroupError(leaf.GroupIndex, Instances[gFirstInstance + gid.y]);
            if (parent > gPixelThreshold)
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
        Instance inst = Instances[gFirstInstance + gid.y];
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
    {
        uint index;
        InterlockedAdd(sVisibleCount, 1, index);
        sPayload.MeshletIndices[index] = id;
        sPayload.PixelErrors[index] = error;
    }
    GroupMemoryBarrierWithGroupSync();
    DispatchMesh(sVisibleCount, 1, 1, sPayload);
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
    Meshlet m = Meshlets[id];
    SetMeshOutputCounts(m.VertexCount, m.TriangleCount);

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
