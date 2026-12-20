#ifndef GNXENGINE_TERRAIN_COLOR_HLSL
#define GNXENGINE_TERRAIN_COLOR_HLSL

#include "vt/VirtualTextureCommon.hlsl"

Texture2D gDiffuseMap;
SamplerState gDiffuseMapSam;
Texture2D<uint> pageTable;

// VTInfoBufferData. A zero page grid selects a regular diffuse texture.
cbuffer cbVTInfo
{
    float2 pageGrid;
    float2 tileSize;
    float2 atlasSize;
    float2 virtualSize;
    float pagePadding;
    float slotSize;
    float minMipLevel;
    float maxMipLevel;
};

float4 TerrainColor(float2 uv)
{
    if (pageGrid.x == 0)
        return gDiffuseMap.Sample(gDiffuseMapSam, uv);

    float lod = ComputeMipLevel(uv.x, uv.y, virtualSize.x, virtualSize.y);
    uint mip = uint(clamp(lod, minMipLevel, maxMipLevel));
    for (;;)
    {
        float2 grid = max(1.0, pageGrid * exp2(-float(mip)));
        // Both tile sets start at the top left. At UV=1 keep the last page's far edge.
        float2 pos = saturate(uv) * grid;
        uint2 page = uint2(min(floor(pos), grid - 1.0));
        uint entry = pageTable.Load(int3(page, mip));
        if ((entry & 1u) != 0u || mip == uint(maxMipLevel))
        {
            // The root is uploaded before the atlas is bound and is never evicted.
            float2 slot = float2((entry >> 1) & 255u, (entry >> 9) & 255u);
            float2 texel = slot * slotSize + pagePadding + (pos - float2(page)) * tileSize;
            return gDiffuseMap.SampleLevel(gDiffuseMapSam, texel / atlasSize, 0);
        }
        ++mip;
    }
}
#endif
