// See MeshletLOD::Params.
cbuffer cbMeshletParams
{
    uint gInstanceCount;
    uint gFirstInstance;
    uint gTaskCount;
    uint gMaskWords;
    uint gViewMode;
    uint gFrustumCull;
    uint gCapture;
    uint gShaded;
    float gPixelThreshold;
    uint gGroupsX;
    uint gLevelCount;
    uint gInspectedInstance;
    uint gHighlightFirst;
    uint gHighlightCount;
    uint gTaskFlags;
    uint gBatchBase;
};

#define USE_BVH 1u
#define GUARD_EMPTY 2u

// Matches MeshletGroupPart. A leaf is a contiguous part of one group in one page.
// All pages are resident, so FirstMeshlet is already a global buffer index.
struct LodLeaf
{
    uint GroupIndex;
    uint PageIndex;
    uint Level;
    uint FirstMeshlet;
    uint MeshletCount;
};
