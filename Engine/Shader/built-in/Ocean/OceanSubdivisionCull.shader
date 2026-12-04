#include "OceanSubdivisionCompute.hlsl"

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gOceanCurrentCount[0])
        return;

    uint key = gOceanCurrentKeys[id.x];
    if (OceanSubdivisionVisible(OceanSubdivisionDecode(key)))
    {
        uint visibleIndex;
        InterlockedAdd(gOceanDrawArguments[1], 1, visibleIndex);
        gOceanVisibleKeysOut[visibleIndex] = key;
    }
}
