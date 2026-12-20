//
// TerrainMS.shader
// GNXEngine - Terrain via Task + Mesh Shader pipeline.
// TS: Per-patch frustum culling -> DispatchMesh
// MS: 9x9 grid vertex expansion + heightmap sampling
// PS: G-Buffer output (5 RTs)
//

#ifndef GNX_ENGINE_TERRAIN_MS_HLSL
#define GNX_ENGINE_TERRAIN_MS_HLSL

#include "GNXEngineVariables.hlsl"
#include "GBufferCommon.hlsl"
#include "TerrainCommon.hlsl"

//=============================================================================
// Resources
//=============================================================================

StructuredBuffer<PatchMeta> gPatchMeta;    // Task stage: all leaf patches
Texture2D<float> gHeightmap;               // Mesh stage: heightmap
SamplerState gHeightmapSam;

#include "TerrainColor.hlsl"

//=============================================================================
// Task Shader - per-patch culling
//=============================================================================
groupshared TerrainPayload terrainPayload;

[numthreads(32, 1, 1)]
void TS(uint gid : SV_GroupID, uint gtid : SV_GroupIndex, uint dtid : SV_DispatchThreadID)
{
    uint visible = 0;

    if (dtid < gPatchCount)
    {
        // Frustum culling
        PatchMeta m = gPatchMeta[dtid];
        float3 mn = float3(m.worldX, m.minHeight, m.worldZ);
        float3 mx = float3(m.worldX + m.worldSize, m.minHeight + gMaxHeight, m.worldZ + m.worldSize);
        visible = AABBInFrustum(mn, mx, frustumPlanes);
    }

    // Compact visible patch indices into payload using WavePrefixCountBits
    if (visible)
    {
        uint index = WavePrefixSum(visible);
        terrainPayload.patchIndices[index] = dtid;
    }

    // Dispatch the required number of MS threadgroups to render the visible patches
    uint visibleCount = WaveActiveSum(visible);

    DispatchMesh(visibleCount, 1, 1, terrainPayload);
}

//=============================================================================
// Mesh Shader - 9x9 grid expansion (32 threads: each thread handles multiple vertices/indices via loop)
//=============================================================================

static const uint K_V  = 9;             // vertices per side
static const uint K_C  = K_V - 1;       // cells per side
static const uint K_VC = K_V * K_V;     // total vertices = 81
static const uint K_TC = K_C * K_C * 2; // total triangles = 128

struct VertexOutput
{
    float4 position    : SV_Position;
    float3 normal      : NORMAL;
    float2 texCoord    : TEXCOORD0;
    float4 prevClipPos : TEXCOORD1;
    float4 clipPos     : TEXCOORD2;
};

[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void MS(out indices uint3 triangles[K_TC],
        out vertices VertexOutput verts[K_VC],
        uint gtid : SV_GroupThreadID,
        uint gid : SV_GroupID)
{
    uint patchIndex = terrainPayload.patchIndices[gid];

    if (patchIndex >= gPatchCount)
    {
        return;
    }

    PatchMeta meta = gPatchMeta[patchIndex];

    // All threads must call SetMeshOutputCounts with the same values
    SetMeshOutputCounts(K_VC, K_TC);

    // ---- Vertex generation: each thread handles ceil(81/128)=1 vertices ----
    // Thread i processes vertices at indices: i, i+128, i+256 (if < 81)
    for (uint vi = gtid; vi < K_VC; vi += 128)
    {
        uint row = vi / K_V;
        uint col = vi % K_V;
        float u = (float)col / (float)(K_V - 1);
        float v = (float)row / (float)(K_V - 1);

        float2 local = float2(u, v);
        float2 worldXZ = TerrainPatchXZ(meta, local);
        float worldX = worldXZ.x;
        float worldZ = worldXZ.y;
        float2 texUV = (worldXZ + _HalfWorldSize) / _WorldSize;
        float texU = texUV.x;
        float texV = texUV.y;
        float height = TerrainPatchHeight(gHeightmap, gHeightmapSam, meta, local, texUV);
        float3 n = TerrainPatchNormal(gHeightmap, gHeightmapSam, meta, local, texUV);

        float4 wp = float4(worldX, height, worldZ, 1.0);
        float4 cp = mul(wp, MATRIX_VP);
        float4 pp = mul(wp, MATRIX_PrevVP);
        float2 muv = float2(texU, texV) * _UVTileScale;

        verts[vi].position    = cp;
        verts[vi].normal      = n;
        verts[vi].clipPos     = cp;
        verts[vi].texCoord    = muv;
        verts[vi].prevClipPos = pp;
    }

    // ---- Index generation: each thread handles ceil(64/128)=1 cells ----
    // Thread i processes cells at indices: i, i+128 (if < 64)
    for (uint ci = gtid; ci < K_C * K_C; ci += 128)
    {
        //uint ci = gtid;
        uint r = ci / K_C;
        uint c = ci % K_C;
        uint v00 = r * K_V + c;
        uint v10 = v00 + 1;
        uint v01 = v00 + K_V;
        uint v11 = v01 + 1;

        triangles[ci * 2 + 0] = uint3(v00, v01, v11);
        triangles[ci * 2 + 1] = uint3(v00, v11, v10);
    }
}

//=============================================================================
// Pixel Shader - G-Buffer output
//=============================================================================

struct FragmentOutput
{
    float4 outRT0 : SV_TARGET0;
    float4 outRT1 : SV_TARGET1;
    float4 outRT2 : SV_TARGET2;
    float4 outRT3 : SV_TARGET3;
    float4 outRT4 : SV_TARGET4;
};

FragmentOutput PS(VertexOutput input)
{
    float3 normal = normalize(input.normal);
    float4 baseColor = TerrainColor(input.texCoord);

    FragmentOutput o;

    // RT0: (unused)
    o.outRT0 = float4(0.0, 0.0, 0.0, 1.0);

    // RT1: encoded normal
    normal = EncodeNormalOctahedron(normalize(normal));
    o.outRT1 = float4(normal, 0.5);

    // RT2: material flags
    uint lc = (10 << 4) | 1;
    o.outRT2 = float4(0.0, 0.5, 0.5, float(lc) / 255.0);

    // RT3: base color
    o.outRT3 = float4(baseColor.rgb, 1.0);

    // RT4: motion vectors
    o.outRT4 = float4(TerrainMotionVector(input.clipPos, input.prevClipPos), 0.0, 0.0);

    return o;
}

#endif
