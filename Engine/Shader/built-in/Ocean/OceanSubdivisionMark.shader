#include "OceanSubdivisionCompute.hlsl"

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    uint leafCount = gOceanCurrentCount[0];
    // Leave room for both children even if every current leaf splits.
    if (id.x >= leafCount || leafCount > gOceanMaxTriangles / 2)
        return;

    uint key = gOceanCurrentKeys[id.x];
    uint depth = firstbithigh(key) - 1;
    if (depth >= OCEAN_SUBDIVISION_MAX_DEPTH)
        return;

    OceanSubdivisionTriangle patchTriangle = OceanSubdivisionDecode(key);
    if (OceanSubdivisionEdgePixels(patchTriangle) <= gOceanTargetEdgePixels || !OceanSubdivisionVisible(patchTriangle))
        return;

    uint slot = OceanSubdivisionFind(key);
    for (;;)
    {
        uint neighborKey = OceanSubdivisionDiamond(patchTriangle, depth);
        if (neighborKey == 0)
        {
            InterlockedOr(gOceanSplitFlagsOut[slot], 1);
            return;
        }

        uint neighborSlot = OceanSubdivisionFind(neighborKey);
        if (neighborSlot <= gOceanHashMask)
        {
            InterlockedOr(gOceanSplitFlagsOut[slot], 1);
            InterlockedOr(gOceanSplitFlagsOut[neighborSlot], 1);
            return;
        }

        if (depth == 0)
            return;

        // The adjacent leaf is one level coarser and the shared edge is one of
        // its legs. Refine its longest edge first, then retry on the next update.
        key = neighborKey >> 1;
        slot = OceanSubdivisionFind(key);
        if (slot > gOceanHashMask)
            return;
        patchTriangle = OceanSubdivisionDecode(key);
        --depth;
    }
}
