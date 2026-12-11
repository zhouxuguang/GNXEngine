#ifndef GNX_OCEAN_SUBDIVISION_COMMON_HLSL
#define GNX_OCEAN_SUBDIVISION_COMMON_HLSL

#include "../Surface/AdaptiveTriangle.hlsl"

static const uint OCEAN_SUBDIVISION_PATCH_SEGMENTS = 4;

float2 OceanSubdivisionWorld(float2 gridPosition, float2 oceanCenter, float halfExtent)
{
    return oceanCenter + (gridPosition * (2.0 / ADAPTIVE_TRIANGLE_GRID) - 1.0) * halfExtent;
}

StructuredBuffer<uint> gOceanVisibleTriangles;

float2 OceanSubdivisionVertex(uint vertexID, uint instanceID, float2 oceanCenter, float halfExtent)
{
    AdaptiveTriangle patchTriangle = AdaptiveTriangleDecode(gOceanVisibleTriangles[instanceID]);
    float2 position = AdaptiveTrianglePatchVertex(patchTriangle, vertexID, OCEAN_SUBDIVISION_PATCH_SEGMENTS);
    return OceanSubdivisionWorld(position, oceanCenter, halfExtent);
}

#endif
