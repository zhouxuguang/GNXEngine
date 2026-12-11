#ifndef GNX_SURFACE_PATCH_CULL_HLSL
#define GNX_SURFACE_PATCH_CULL_HLSL

#include "../Culling.hlsl"

// The caller supplies the candidate count and bounds, and writes each visible
// patch ID into its own output format. The ID may be an index or a tree key.
// Bind SURFACE_VISIBLE_COUNT to a uint lvalue in a read/write GPU buffer.
// Each visible candidate obtains a unique slot up to the candidate count.
void CullSurfacePatch(uint candidate)
{
    if (candidate >= SurfacePatchCount())
        return;

    float3 boundsMin, boundsMax;
    uint patchID = GetSurfacePatchBounds(candidate, boundsMin, boundsMax);
    if (!AABBInFrustum(boundsMin, boundsMax, SURFACE_FRUSTUM_PLANES))
        return;

    uint slot;
    InterlockedAdd(SURFACE_VISIBLE_COUNT, 1, slot);
    WriteVisibleSurfacePatch(slot, patchID);
}

#endif
