// Pack visible patches for one indexed indirect instanced draw.
#include "GNXEngineVariables.hlsl"
#include "TerrainCommon.hlsl"
#include "Surface/IndexedDrawCommand.hlsl"

StructuredBuffer<PatchMeta> gPatchMeta;
RWStructuredBuffer<IndexedDrawCommand> gIndirectArgs;
RWStructuredBuffer<PatchMeta> gVisiblePatchMeta;

uint SurfacePatchCount()
{
    return gPatchCount;
}

uint GetSurfacePatchBounds(uint candidate, out float3 boundsMin, out float3 boundsMax)
{
    PatchMeta patch = gPatchMeta[candidate];
    boundsMin = float3(patch.worldX, patch.minHeight, patch.worldZ);
    boundsMax = boundsMin + float3(patch.worldSize, gMaxHeight, patch.worldSize);
    return candidate;
}

void WriteVisibleSurfacePatch(uint slot, uint candidate)
{
    // DX12 SV_InstanceID starts at zero for each draw.
    gVisiblePatchMeta[slot] = gPatchMeta[candidate];
}

#define SURFACE_VISIBLE_COUNT gIndirectArgs[0].instanceCount
#define SURFACE_FRUSTUM_PLANES frustumPlanes
#include "Surface/PatchCull.hlsl"

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    CullSurfacePatch(id.x);
}
