#ifndef GNXENGINE_TERRAINCOMMON_HLSL
#define GNXENGINE_TERRAINCOMMON_HLSL

#include "Culling.hlsl"

//=============================================================================
// PatchMeta (must match C++ QuadTreeTerrain::PatchMeta exactly)
//=============================================================================
struct PatchMeta
{
    float worldX;
    float worldZ;
    float worldSize;
    float minHeight;
    uint  gridX;
    uint  gridZ;
    uint  gridSize;
    uint  level;
    uint  neighborFlags;
    uint heightTexelX;
    uint heightTexelY;
    uint heightTexelStep;
};
cbuffer cbTerrain
{
    float _WorldSize;
    float _HalfWorldSize;
    float _UVTileScale;
    uint  _GridSize;
};
cbuffer cbTerrainCull
{
    uint  gPatchCount;
    float gMaxHeight;
    uint  _pad0;
    uint  _pad1;
};

static const uint TerrainSegments = 8;

// SV_Position in the pixel shader is window space. Interpolate both clip
// positions explicitly so a stationary camera produces zero motion.
float2 TerrainMotionVector(float4 currentClip, float4 previousClip)
{
    if (currentClip.w <= 0.0 || previousClip.w <= 0.0)
        return float2(0.0, 0.0);
    return currentClip.xy / currentClip.w - previousClip.xy / previousClip.w;
}

float2 TerrainPatchXZ(PatchMeta patch, float2 local)
{
    if (patch.heightTexelStep != 0)
    {
        uint2 grid = uint2(patch.gridX, patch.gridZ) + uint2(round(local * TerrainSegments)) * (patch.gridSize / TerrainSegments);
        return float2(grid) * (_WorldSize / float(_GridSize - 1)) - _HalfWorldSize;
    }
    return float2(patch.worldX, patch.worldZ) + local * patch.worldSize;
}

int2 TerrainAtlasCoord(PatchMeta patch, uint2 vertex)
{
    return int2(uint2(patch.heightTexelX, patch.heightTexelY) + vertex * patch.heightTexelStep);
}

// Snap a fine patch's odd edge vertices to the coarse edge's height.
// The quadtree keeps adjacent patches within one LOD level.
float TerrainPatchHeight(Texture2D<float> heightmap, SamplerState samplerState,
                         PatchMeta patch, float2 local, float2 uv)
{
    const uint segments = TerrainSegments;
    uint2 vertex = uint2(round(local * segments));
    float stepUV = patch.worldSize / (_WorldSize * segments);
    uint flags = patch.neighborFlags;
    bool stitchZ = (vertex.y & 1u) != 0 &&
        ((vertex.x == 0 && (flags & 1u)) || (vertex.x == segments && (flags & 2u)));
    bool stitchX = (vertex.x & 1u) != 0 &&
        ((vertex.y == segments && (flags & 4u)) || (vertex.y == 0 && (flags & 8u)));
    if (patch.heightTexelStep != 0)
    {
        int2 coord = TerrainAtlasCoord(patch, vertex);
        if (stitchZ || stitchX)
        {
            int2 offset = (stitchZ ? int2(0, 1) : int2(1, 0)) * int(patch.heightTexelStep);
            return 0.5 * (heightmap.Load(int3(coord - offset, 0)) + heightmap.Load(int3(coord + offset, 0)));
        }
        return heightmap.Load(int3(coord, 0));
    }
    if (stitchZ || stitchX)
    {
        float2 step = stitchZ ? float2(0, stepUV) : float2(stepUV, 0);
        return 0.5 * (heightmap.SampleLevel(samplerState, uv - step, 0)
                    + heightmap.SampleLevel(samplerState, uv + step, 0));
    }
    return heightmap.SampleLevel(samplerState, uv, 0);
}

float3 TerrainPatchNormal(Texture2D<float> heightmap, SamplerState samplerState,
                          PatchMeta patch, float2 local, float2 uv)
{
    float dx, dz, worldStep;
    if (patch.heightTexelStep != 0)
    {
        int2 texel = TerrainAtlasCoord(patch, uint2(round(local * TerrainSegments)));
        dx = heightmap.Load(int3(texel + int2(1, 0), 0)) - heightmap.Load(int3(texel - int2(1, 0), 0));
        dz = heightmap.Load(int3(texel + int2(0, 1), 0)) - heightmap.Load(int3(texel - int2(0, 1), 0));
        worldStep = patch.worldSize / (TerrainSegments * patch.heightTexelStep);
    }
    else
    {
        float2 step = float2(1.0 / float(_GridSize), 0);
        dx = heightmap.SampleLevel(samplerState, uv + step, 0) - heightmap.SampleLevel(samplerState, uv - step, 0);
        dz = heightmap.SampleLevel(samplerState, uv + step.yx, 0) - heightmap.SampleLevel(samplerState, uv - step.yx, 0);
        worldStep = _WorldSize / float(_GridSize);
    }
    return normalize(float3(-dx, 2.0 * worldStep, -dz));
}

#define AS_GROUP_SIZE 1024
struct TerrainPayload
{
    uint patchIndices[AS_GROUP_SIZE];
};

#endif //GNXENGINE_TERRAINCOMMON_HLSL
