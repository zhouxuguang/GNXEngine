#include "OceanSubdivisionCompute.hlsl"
#include "../Surface/IndexedDrawCommand.hlsl"

RWStructuredBuffer<uint> gOceanVisibleKeysOut;
RWStructuredBuffer<IndexedDrawCommand> gOceanDrawArguments;

uint SurfacePatchCount()
{
    return gOceanCurrentCount[0];
}

uint GetSurfacePatchBounds(uint candidate, out float3 boundsMin, out float3 boundsMax)
{
    uint key = gOceanCurrentKeys[candidate];
    OceanSubdivisionBounds(AdaptiveTriangleDecode(key), boundsMin, boundsMax);
    return key;
}

void WriteVisibleSurfacePatch(uint slot, uint key)
{
    gOceanVisibleKeysOut[slot] = key;
}

#define SURFACE_VISIBLE_COUNT gOceanDrawArguments[0].instanceCount
#define SURFACE_FRUSTUM_PLANES gOceanFrustumPlanes
#include "../Surface/PatchCull.hlsl"

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    CullSurfacePatch(id.x);
}
