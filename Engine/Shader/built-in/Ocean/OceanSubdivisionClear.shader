#include "OceanSubdivisionCompute.hlsl"

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    gOceanLeafTableOut[id.x] = 0;
    gOceanSplitFlagsOut[id.x] = 0;
    if (id.x == 0)
    {
        gOceanNextCount[0] = 0;
        // DrawIndexedIndirectCommand is five consecutive 32-bit words.
        gOceanDrawArguments[0] = 3 * OCEAN_SUBDIVISION_PATCH_SEGMENTS * OCEAN_SUBDIVISION_PATCH_SEGMENTS;
        gOceanDrawArguments[1] = 0;
        gOceanDrawArguments[2] = 0;
        gOceanDrawArguments[3] = 0;
        gOceanDrawArguments[4] = 0;
    }
}
