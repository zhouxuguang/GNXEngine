#ifndef GNX_OCEAN_SUBDIVISION_COMMON_HLSL
#define GNX_OCEAN_SUBDIVISION_COMMON_HLSL

// Each key starts with a sentinel and a root bit, followed by its longest-edge
// bisection path. Integer coordinates keep vertex positions identical on seams.
static const int OCEAN_SUBDIVISION_GRID = 32768;
static const uint OCEAN_SUBDIVISION_MAX_DEPTH = 30;
static const uint OCEAN_SUBDIVISION_PATCH_SEGMENTS = 4;

struct OceanSubdivisionTriangle
{
    int2 apex;
    int2 edgeStart;
    int2 edgeEnd;
};

OceanSubdivisionTriangle OceanSubdivisionRoot(uint root)
{
    OceanSubdivisionTriangle patchTriangle;
    int origin = int(root) * OCEAN_SUBDIVISION_GRID;
    int opposite = OCEAN_SUBDIVISION_GRID - origin;
    patchTriangle.apex = int2(origin, origin);
    patchTriangle.edgeStart = int2(origin, opposite);
    patchTriangle.edgeEnd = int2(opposite, origin);
    return patchTriangle;
}

OceanSubdivisionTriangle OceanSubdivisionChild(OceanSubdivisionTriangle patchTriangle, uint child)
{
    OceanSubdivisionTriangle result;
    result.apex = (patchTriangle.edgeStart + patchTriangle.edgeEnd) / 2;
    result.edgeStart = child == 0 ? patchTriangle.apex : patchTriangle.edgeEnd;
    result.edgeEnd = child == 0 ? patchTriangle.edgeStart : patchTriangle.apex;
    return result;
}

OceanSubdivisionTriangle OceanSubdivisionDecode(uint key)
{
    int depth = firstbithigh(key) - 1;
    OceanSubdivisionTriangle patchTriangle = OceanSubdivisionRoot((key >> depth) & 1);
    for (int bit = depth - 1; bit >= 0; --bit)
        patchTriangle = OceanSubdivisionChild(patchTriangle, (key >> bit) & 1);
    return patchTriangle;
}

float2 OceanSubdivisionWorld(float2 gridPosition, float2 oceanCenter, float halfExtent)
{
    return oceanCenter + (gridPosition * (2.0 / OCEAN_SUBDIVISION_GRID) - 1.0) * halfExtent;
}

StructuredBuffer<uint> gOceanVisibleTriangles;

float2 OceanSubdivisionVertex(uint vertexID, uint instanceID, float2 oceanCenter, float halfExtent)
{
    OceanSubdivisionTriangle patchTriangle = OceanSubdivisionDecode(gOceanVisibleTriangles[instanceID]);
    uint row = 0;
    for (uint rowSize = OCEAN_SUBDIVISION_PATCH_SEGMENTS + 1; vertexID >= rowSize; --rowSize)
    {
        vertexID -= rowSize;
        ++row;
    }

    int2 position = patchTriangle.apex * (OCEAN_SUBDIVISION_PATCH_SEGMENTS - row - vertexID)
                  + patchTriangle.edgeStart * row + patchTriangle.edgeEnd * vertexID;
    return OceanSubdivisionWorld(float2(position) / OCEAN_SUBDIVISION_PATCH_SEGMENTS,
                                 oceanCenter, halfExtent);
}

#endif // GNX_OCEAN_SUBDIVISION_COMMON_HLSL
