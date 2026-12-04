#ifndef GNX_OCEAN_SUBDIVISION_COMPUTE_HLSL
#define GNX_OCEAN_SUBDIVISION_COMPUTE_HLSL

#include "OceanSubdivisionCommon.hlsl"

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
RWStructuredBuffer<uint> gOceanVisibleKeysOut;
RWStructuredBuffer<uint> gOceanDrawArguments;

bool OceanSubdivisionVisible(OceanSubdivisionTriangle patchTriangle)
{
    float2 minimum = OceanSubdivisionWorld(
        min(min(patchTriangle.apex, patchTriangle.edgeStart), patchTriangle.edgeEnd), gOceanCenter, gOceanHalfExtent);
    float2 maximum = OceanSubdivisionWorld(
        max(max(patchTriangle.apex, patchTriangle.edgeStart), patchTriangle.edgeEnd), gOceanCenter, gOceanHalfExtent);
    float3 boundsMin = float3(minimum.x, gOceanSeaLevel, minimum.y) - gOceanMaxDisplacement;
    float3 boundsMax = float3(maximum.x, gOceanSeaLevel, maximum.y) + gOceanMaxDisplacement;
    for (uint i = 0; i < 6; ++i)
    {
        float4 plane = gOceanFrustumPlanes[i];
        float3 positiveVertex = float3(plane.x >= 0 ? boundsMax.x : boundsMin.x,
                                      plane.y >= 0 ? boundsMax.y : boundsMin.y,
                                      plane.z >= 0 ? boundsMax.z : boundsMin.z);
        if (dot(plane.xyz, positiveVertex) + plane.w < 0)
            return false;
    }
    return true;
}

float OceanSubdivisionEdgePixels(OceanSubdivisionTriangle patchTriangle)
{
    float2 edgeCenter = OceanSubdivisionWorld(
        float2(patchTriangle.edgeStart + patchTriangle.edgeEnd) * 0.5, gOceanCenter, gOceanHalfExtent);
    float worldEdgeLength = length(float2(patchTriangle.edgeEnd - patchTriangle.edgeStart))
                          * ((2.0 / OCEAN_SUBDIVISION_GRID) * gOceanHalfExtent);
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

// Reflect the right-angle vertex across the current hypotenuse to locate the
// other half of the diamond. Encode an interior point in the reflected triangle
// in quarter-grid units to avoid ties and preserve precision at the deepest LOD.
uint OceanSubdivisionDiamond(OceanSubdivisionTriangle patchTriangle, uint depth)
{
    int2 reflectedApex = patchTriangle.edgeStart + patchTriangle.edgeEnd - patchTriangle.apex;
    if (any(reflectedApex < 0) || any(reflectedApex > OCEAN_SUBDIVISION_GRID))
        return 0;

    int2 samplePosition = 2 * reflectedApex + patchTriangle.edgeStart + patchTriangle.edgeEnd;
    uint root = samplePosition.x + samplePosition.y > 4 * OCEAN_SUBDIVISION_GRID;
    uint key = 2 + root;
    OceanSubdivisionTriangle neighbor = OceanSubdivisionRoot(root);
    for (uint level = 0; level < depth; ++level)
    {
        int2 midpoint = (neighbor.edgeStart + neighbor.edgeEnd) / 2;
        int2 splitDirection = sign(midpoint - neighbor.apex);
        int2 offset = samplePosition - 4 * neighbor.apex;
        uint child = splitDirection.x * offset.y > splitDirection.y * offset.x ? 0 : 1;
        key = (key << 1) | child;
        neighbor = OceanSubdivisionChild(neighbor, child);
    }
    return key;
}

void OceanSubdivisionAppend(uint key)
{
    uint slot;
    InterlockedAdd(gOceanNextCount[0], 1, slot);
    gOceanNextKeys[slot] = key;
}

#endif // GNX_OCEAN_SUBDIVISION_COMPUTE_HLSL
