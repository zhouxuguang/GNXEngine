#include "OceanSubdivisionCompute.hlsl"
#include "../Surface/IndexedDrawCommand.hlsl"

RWStructuredBuffer<IndexedDrawCommand> gOceanDrawArguments;

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    gOceanLeafTableOut[id.x] = 0;
    gOceanSplitFlagsOut[id.x] = 0;
    if (id.x == 0)
    {
        gOceanNextCount[0] = 0;
        const uint indexCount = 3 * OCEAN_SUBDIVISION_PATCH_SEGMENTS * OCEAN_SUBDIVISION_PATCH_SEGMENTS;
        gOceanDrawArguments[0] = MakeIndexedDrawCommand(indexCount, 0, 0);
    }
}
