#ifndef GNX_ADAPTIVE_TRIANGLE_HLSL
#define GNX_ADAPTIVE_TRIANGLE_HLSL

// Each key starts with a sentinel and a root bit, followed by its longest-edge
// bisection path. Integer coordinates keep vertex positions identical on seams.
static const int ADAPTIVE_TRIANGLE_GRID = 32768;
static const uint ADAPTIVE_TRIANGLE_MAX_DEPTH = 30;

struct AdaptiveTriangle
{
    int2 apex;
    int2 edgeStart;
    int2 edgeEnd;
};

AdaptiveTriangle AdaptiveTriangleRoot(uint root)
{
    AdaptiveTriangle patchTriangle;
    int origin = int(root) * ADAPTIVE_TRIANGLE_GRID;
    int opposite = ADAPTIVE_TRIANGLE_GRID - origin;
    patchTriangle.apex = int2(origin, origin);
    patchTriangle.edgeStart = int2(origin, opposite);
    patchTriangle.edgeEnd = int2(opposite, origin);
    return patchTriangle;
}

AdaptiveTriangle AdaptiveTriangleChild(AdaptiveTriangle patchTriangle, uint child)
{
    AdaptiveTriangle result;
    result.apex = (patchTriangle.edgeStart + patchTriangle.edgeEnd) / 2;
    result.edgeStart = child == 0 ? patchTriangle.apex : patchTriangle.edgeEnd;
    result.edgeEnd = child == 0 ? patchTriangle.edgeStart : patchTriangle.apex;
    return result;
}

AdaptiveTriangle AdaptiveTriangleDecode(uint key)
{
    int depth = firstbithigh(key) - 1;
    AdaptiveTriangle patchTriangle = AdaptiveTriangleRoot((key >> depth) & 1);
    for (int bit = depth - 1; bit >= 0; --bit)
        patchTriangle = AdaptiveTriangleChild(patchTriangle, (key >> bit) & 1);
    return patchTriangle;
}

// Reflect the right-angle vertex across the current hypotenuse to locate the
// other half of the diamond. Encode an interior point in the reflected triangle
// in quarter-grid units to avoid ties and preserve precision at the deepest LOD.
uint AdaptiveTriangleDiamond(AdaptiveTriangle patchTriangle, uint depth)
{
    int2 reflectedApex = patchTriangle.edgeStart + patchTriangle.edgeEnd - patchTriangle.apex;
    if (any(reflectedApex < 0) || any(reflectedApex > ADAPTIVE_TRIANGLE_GRID))
        return 0;

    int2 samplePosition = 2 * reflectedApex + patchTriangle.edgeStart + patchTriangle.edgeEnd;
    uint root = samplePosition.x + samplePosition.y > 4 * ADAPTIVE_TRIANGLE_GRID;
    uint key = 2 + root;
    AdaptiveTriangle neighbor = AdaptiveTriangleRoot(root);
    for (uint level = 0; level < depth; ++level)
    {
        int2 midpoint = (neighbor.edgeStart + neighbor.edgeEnd) / 2;
        int2 splitDirection = sign(midpoint - neighbor.apex);
        int2 offset = samplePosition - 4 * neighbor.apex;
        uint child = splitDirection.x * offset.y > splitDirection.y * offset.x ? 0 : 1;
        key = (key << 1) | child;
        neighbor = AdaptiveTriangleChild(neighbor, child);
    }
    return key;
}

// Reconstruct a vertex of a regular indexed patch on the decoded triangle.
float2 AdaptiveTrianglePatchVertex(AdaptiveTriangle patchTriangle, uint vertexID, uint segments)
{
    uint row = 0;
    for (uint rowSize = segments + 1; vertexID >= rowSize; --rowSize)
    {
        vertexID -= rowSize;
        ++row;
    }

    int2 position = patchTriangle.apex * (segments - row - vertexID)
                  + patchTriangle.edgeStart * row + patchTriangle.edgeEnd * vertexID;
    return float2(position) / segments;
}

#endif
