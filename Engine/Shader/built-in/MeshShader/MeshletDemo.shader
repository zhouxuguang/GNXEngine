#ifndef MESHLET_DEMO_SHADER_H
#define MESHLET_DEMO_SHADER_H

#include "../GNXEngineVariables.hlsl"
#include "../Culling.hlsl"

cbuffer cbMeshletParams
{
    uint4 gLODMeshletOffsets[5]; // [lodCount] 每个 LOD 的第一个 meshlet 索引
    uint4 gLODMeshletCounts[5]; // [lodCount] 每个 LOD 的 meshlet 数量
    uint gInstanceCount;
    uint gMeshletCount;
    uint gNumPartitions;
    uint pad;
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
    float  LodError;              // LOD 误差（简化引入）
    float  ParentLodError;        // 父级最大误差（单调不减）
    float2 _pad;                  // HLSL 对齐填充
    float4 ParentBoundingSphere;  // 父级包围球
};

StructuredBuffer<Vertex>  Vertices;
StructuredBuffer<Meshlet> Meshlets;
StructuredBuffer<uint>    VertexIndices;
StructuredBuffer<uint>    TriangleIndices;
StructuredBuffer<uint>    MeshletPartitions; // partitionId per meshlet (METIS cluster group)

struct Instance
{
    float4x4 M;
};
StructuredBuffer<Instance> Instances;

struct MeshOutput 
{
    float4 Position : SV_POSITION;
    float3 Color    : COLOR;
};

#define AS_GROUP_SIZE 32

struct Payload 
{
    uint InstanceIndices[AS_GROUP_SIZE];
    uint MeshletIndices[AS_GROUP_SIZE];
    uint LodIndices[AS_GROUP_SIZE];  // 每个 meshlet 的 LOD 级别（用于可视化着色）
};

groupshared Payload sPayload;
groupshared uint sVisibleCount;

[numthreads(AS_GROUP_SIZE, 1, 1)]
void TS(
    uint gtid : SV_GroupThreadID,
    uint dtid : SV_DispatchThreadID,
    uint gid  : SV_GroupID
)
{
    if (gtid == 0)
        sVisibleCount = 0;
    GroupMemoryBarrierWithGroupSync();

    uint visible = 0;
    uint lod = 0;  // 在 if 块外声明，Payload 赋值时需要访问

    uint instanceIndex = dtid / gMeshletCount;
    uint meshletIndex  = dtid % gMeshletCount;
    
    if (instanceIndex < gInstanceCount) 
    {
        // Alternate the two demo LODs across columns for side-by-side comparison.
        lod = instanceIndex % 2;

        uint lodMeshletCount = gLODMeshletCounts[lod].x;

        if (meshletIndex < lodMeshletCount)
        {
            meshletIndex += gLODMeshletOffsets[lod].x;

            float4x4 M = Instances[instanceIndex].M;
            float4 meshletBoundingSphere = mul(float4(Meshlets[meshletIndex].BoundingSphere.xyz, 1.0), M);
            meshletBoundingSphere.w = Meshlets[meshletIndex].BoundingSphere.w;

            visible = SphereInFrustum(meshletBoundingSphere.xyz, meshletBoundingSphere.w, frustumPlanes) ? 1 : 0;
        }
    }

    if (visible) 
    {
        uint index;
        InterlockedAdd(sVisibleCount, 1, index);
        sPayload.InstanceIndices[index] = instanceIndex;
        sPayload.MeshletIndices[index]  = meshletIndex;
        sPayload.LodIndices[index]      = lod;  // 传到 MS 用于着色
    }

    GroupMemoryBarrierWithGroupSync();
    DispatchMesh(sVisibleCount, 1, 1, sPayload);
}

[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void MS(uint gtid : SV_GroupThreadID, 
    uint gid : SV_GroupID, 
    in payload Payload payload,
    out indices uint3 triangles[128], 
    out vertices MeshOutput vertices[256])
{
    // 这里gid相当于只是一个索引，mesh shader中一个work group 对应一个meshlet
    uint meshletIndex = payload.MeshletIndices[gid];
    uint instanceIndex = payload.InstanceIndices[gid];
    uint lod           = payload.LodIndices[gid];

    Meshlet m = Meshlets[meshletIndex];

    SetMeshOutputCounts(m.VertexCount, m.TriangleCount);
       
    if (gtid < m.TriangleCount) 
    {
        //
        // meshopt stores the triangle offset in bytes since it stores the
        // triangle indices as 3 consecutive bytes. 
        //
        // Since we repacked those 3 bytes to a 32-bit uint, our offset is now
        // aligned to 4 and we can easily grab it as a uint without any 
        // additional offset math.
        //
        uint packed = TriangleIndices[m.TriangleOffset + gtid];
        uint vIdx0  = (packed >>  0) & 0xFF;
        uint vIdx1  = (packed >>  8) & 0xFF;
        uint vIdx2  = (packed >> 16) & 0xFF;
        triangles[gtid] = uint3(vIdx0, vIdx1, vIdx2);
    }

    // §4.2.1 允许 256 个顶点。每个线程最多写两个不同的输出槽。
    for (uint v = gtid; v < m.VertexCount; v += 128)
    {
        uint vertexIndex = m.VertexOffset + v;
        vertexIndex = VertexIndices[vertexIndex];

        // Transform to world space.
        float4 posW = mul(float4(Vertices[vertexIndex].Position[0], 
            Vertices[vertexIndex].Position[1], 
            Vertices[vertexIndex].Position[2], 1.0), Instances[instanceIndex].M);

        posW = mul(posW, MATRIX_V);
        posW = mul(posW, MATRIX_P);

        vertices[v].Position = posW;

        float3 color;
        if (gNumPartitions > 0)
        {
            // 每个 instance 的不同 group 用不同颜色
            // hue = instanceIndex + groupId, 每个 instance 偏移不同色相
            uint partitionId = MeshletPartitions[meshletIndex];
            float hue = frac(float(instanceIndex) * 0.333 + float(partitionId) * 0.618033988749895);
            float h = hue * 6.0;
            float c = 0.8 * 0.9;
            float x = c * (1.0 - abs(fmod(h, 2.0) - 1.0));
            float m = 0.9 - c;
            if (h < 1.0)      color = float3(c, x, 0.0) + m;
            else if (h < 2.0) color = float3(x, c, 0.0) + m;
            else if (h < 3.0) color = float3(0.0, c, x) + m;
            else if (h < 4.0) color = float3(0.0, x, c) + m;
            else if (h < 5.0) color = float3(x, 0.0, c) + m;
            else              color = float3(c, 0.0, x) + m;
        }
        else
        {
            // 无分区数据时的回退着色
            color = float3(
                float(meshletIndex & 1),
                float(meshletIndex & 3) / 4,
                float(meshletIndex & 7) / 8);
        }
        vertices[v].Color = color;
    }
}

float4 PS(MeshOutput input) : SV_TARGET
{
    //return float4(1.0, 0.0, 0.0, 1);
    return float4(input.Color, 1);
}

#endif
