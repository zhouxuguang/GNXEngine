#ifndef GNX_OCEAN_SUBDIVISION_COMPUTE_HLSL
#define GNX_OCEAN_SUBDIVISION_COMPUTE_HLSL

#include "OceanSubdivisionCommon.hlsl"
#include "../Culling.hlsl"

cbuffer cbOceanSubdivision
{
    float2 gOceanCenter;
    float gOceanHalfExtent;
    float gOceanSeaLevel;
    float3 gOceanCamera;
    float gOceanViewportHeight;
    float gOceanTargetEdgePixels;
    float gOceanMaxDisplacement;
    uint gOceanMaxTriangles;
    uint gOceanHashMask;
    float4 gOceanFrustumPlanes[6];
};

StructuredBuffer<uint> gOceanCurrentKeys;
StructuredBuffer<uint> gOceanCurrentCount;
StructuredBuffer<uint> gOceanLeafTable;
StructuredBuffer<uint> gOceanSplitFlags;

RWStructuredBuffer<uint> gOceanNextKeys;
RWStructuredBuffer<uint> gOceanNextCount;
RWStructuredBuffer<uint> gOceanLeafTableOut;
RWStructuredBuffer<uint> gOceanSplitFlagsOut;

void OceanSubdivisionBounds(AdaptiveTriangle patchTriangle, out float3 boundsMin, out float3 boundsMax)
{
    float2 minimum = OceanSubdivisionWorld(
        min(min(patchTriangle.apex, patchTriangle.edgeStart), patchTriangle.edgeEnd), gOceanCenter, gOceanHalfExtent);
    float2 maximum = OceanSubdivisionWorld(
        max(max(patchTriangle.apex, patchTriangle.edgeStart), patchTriangle.edgeEnd), gOceanCenter, gOceanHalfExtent);
    boundsMin = float3(minimum.x, gOceanSeaLevel, minimum.y) - gOceanMaxDisplacement;
    boundsMax = float3(maximum.x, gOceanSeaLevel, maximum.y) + gOceanMaxDisplacement;
}

bool OceanSubdivisionVisible(AdaptiveTriangle patchTriangle)
{
    float3 boundsMin, boundsMax;
    OceanSubdivisionBounds(patchTriangle, boundsMin, boundsMax);
    return AABBInFrustum(boundsMin, boundsMax, gOceanFrustumPlanes);
}

float OceanSubdivisionEdgePixels(AdaptiveTriangle patchTriangle)
{
    float2 edgeCenter = OceanSubdivisionWorld(
        float2(patchTriangle.edgeStart + patchTriangle.edgeEnd) * 0.5, gOceanCenter, gOceanHalfExtent);
    float worldEdgeLength = length(float2(patchTriangle.edgeEnd - patchTriangle.edgeStart))
                          * ((2.0 / ADAPTIVE_TRIANGLE_GRID) * gOceanHalfExtent);
    float cameraDistance = distance(float3(edgeCenter.x, gOceanSeaLevel, edgeCenter.y), gOceanCamera);

    // Match the Unity ocean's distance falloff for the hypotenuse midpoint.
    float targetSpacing = gOceanTargetEdgePixels * pow(max(0.125, cameraDistance * 0.5), 1.2)
                        / gOceanViewportHeight;
    // The reference's 10 m grid uses integer tessellation factors in [1, 64].
    const float referenceEdgeLength = 10.0 * 1.41421356;
    float factor = clamp(ceil(referenceEdgeLength / targetSpacing), 1.0, 64.0);
    float referenceSpacing = referenceEdgeLength / factor;
    return gOceanTargetEdgePixels * worldEdgeLength
         / (OCEAN_SUBDIVISION_PATCH_SEGMENTS * referenceSpacing);
}

uint OceanSubdivisionHash(uint key)
{
    key = (key ^ (key >> 16)) * 0x7feb352d;
    key = (key ^ (key >> 15)) * 0x846ca68b;
    return (key ^ (key >> 16)) & gOceanHashMask;
}

uint OceanSubdivisionFind(uint key)
{
    uint slot = OceanSubdivisionHash(key);
    for (;;)
    {
        uint entry = gOceanLeafTable[slot];
        if (entry == key)
            return slot;
        if (entry == 0)
            return gOceanHashMask + 1;
        slot = (slot + 1) & gOceanHashMask;
    }
}

void OceanSubdivisionAppend(uint key)
{
    uint slot;
    InterlockedAdd(gOceanNextCount[0], 1, slot);
    gOceanNextKeys[slot] = key;
}

#endif // GNX_OCEAN_SUBDIVISION_COMPUTE_HLSL
