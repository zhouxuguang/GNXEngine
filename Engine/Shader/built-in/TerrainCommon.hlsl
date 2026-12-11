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
    uint _pad0;
    uint _pad1;
    uint _pad2;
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

// Snap a fine patch's odd edge vertices to the coarse edge's height.
// The quadtree keeps adjacent patches within one LOD level.
float TerrainPatchHeight(Texture2D<float> heightmap, SamplerState samplerState,
                         PatchMeta patch, float2 local, float2 uv)
{
    const uint segments = 8;
    uint2 vertex = uint2(round(local * segments));
    float stepUV = patch.worldSize / (_WorldSize * segments);
    uint flags = patch.neighborFlags;
    bool stitchZ = (vertex.y & 1u) != 0 &&
        ((vertex.x == 0 && (flags & 1u)) || (vertex.x == segments && (flags & 2u)));
    bool stitchX = (vertex.x & 1u) != 0 &&
        ((vertex.y == segments && (flags & 4u)) || (vertex.y == 0 && (flags & 8u)));
    if (stitchZ || stitchX)
    {
        float2 step = stitchZ ? float2(0, stepUV) : float2(stepUV, 0);
        return 0.5 * (heightmap.SampleLevel(samplerState, uv - step, 0)
                    + heightmap.SampleLevel(samplerState, uv + step, 0));
    }
    return heightmap.SampleLevel(samplerState, uv, 0);
}

#define AS_GROUP_SIZE 1024
struct TerrainPayload
{
    uint patchIndices[AS_GROUP_SIZE];
};

#endif //GNXENGINE_TERRAINCOMMON_HLSL
