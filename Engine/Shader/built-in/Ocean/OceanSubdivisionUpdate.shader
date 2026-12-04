#include "OceanSubdivisionCompute.hlsl"

bool OceanSubdivisionCanMerge(uint parentKey)
{
    OceanSubdivisionTriangle parent = OceanSubdivisionDecode(parentKey);
    if (OceanSubdivisionEdgePixels(parent) >= 0.8 * gOceanTargetEdgePixels)
        return false;

    uint sibling0 = OceanSubdivisionFind(parentKey << 1);
    uint sibling1 = OceanSubdivisionFind((parentKey << 1) | 1);
    if (sibling0 > gOceanHashMask || sibling1 > gOceanHashMask)
        return false;
    if (gOceanSplitFlags[sibling0] != 0 || gOceanSplitFlags[sibling1] != 0)
        return false;

    uint neighbor = OceanSubdivisionDiamond(parent, firstbithigh(parentKey) - 1);
    if (neighbor == 0)
        return true;

    uint opposite0 = OceanSubdivisionFind(neighbor << 1);
    uint opposite1 = OceanSubdivisionFind((neighbor << 1) | 1);
    if (opposite0 > gOceanHashMask || opposite1 > gOceanHashMask)
        return false;
    return gOceanSplitFlags[opposite0] == 0 && gOceanSplitFlags[opposite1] == 0;
}

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gOceanCurrentCount[0])
        return;

    uint key = gOceanCurrentKeys[id.x];
    if (gOceanSplitFlags[OceanSubdivisionFind(key)] != 0)
    {
        OceanSubdivisionAppend(key << 1);
        OceanSubdivisionAppend((key << 1) | 1);
    }
    else if (key > 3 && OceanSubdivisionCanMerge(key >> 1))
    {
        if ((key & 1) == 0)
            OceanSubdivisionAppend(key >> 1);
    }
    else
    {
        OceanSubdivisionAppend(key);
    }
}
