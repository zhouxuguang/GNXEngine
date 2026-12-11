// Cull the patches selected by QuadTreeTerrain and emit indirect draws.
#include "GNXEngineVariables.hlsl"
#include "TerrainCommon.hlsl"
#include "Surface/IndexedDrawCommand.hlsl"

StructuredBuffer<PatchMeta> gPatchMeta;
RWStructuredBuffer<IndexedDrawCommand> gIndirectArgs;
RWStructuredBuffer<uint> visibleCount;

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
    // 8x8 quads, six indices per quad. firstInstance indexes gPatchMeta in VS.
    gIndirectArgs[slot] = MakeIndexedDrawCommand(384, 1, candidate);
}

#define SURFACE_VISIBLE_COUNT visibleCount[0]
#define SURFACE_FRUSTUM_PLANES frustumPlanes
#include "Surface/PatchCull.hlsl"

[numthreads(128, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    CullSurfacePatch(id.x);
}
