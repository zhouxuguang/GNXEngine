#include "OceanSubdivisionCompute.hlsl"

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= gOceanCurrentCount[0])
        return;

    uint key = gOceanCurrentKeys[id.x];
    uint slot = OceanSubdivisionHash(key);
    for (;;)
    {
        uint previousKey;
        InterlockedCompareExchange(gOceanLeafTableOut[slot], 0, key, previousKey);
        if (previousKey == 0)
            return;
        slot = (slot + 1) & gOceanHashMask;
    }
}
