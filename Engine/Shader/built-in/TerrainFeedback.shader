#include "GNXEngineVariables.hlsl"
#include "TerrainCommon.hlsl"
#include "vt/VirtualTextureCommon.hlsl"

StructuredBuffer<PatchMeta> gPatchMeta;
Texture2D<float> gHeightmap;
SamplerState gHeightmapSam;

struct FeedbackVertex
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

FeedbackVertex VS(float3 position : POSITION, uint instanceID : SV_InstanceID)
{
    PatchMeta meta = gPatchMeta[instanceID];
    float2 xz = TerrainPatchXZ(meta, position.xz);
    float2 uv = (xz + _HalfWorldSize) / _WorldSize;
    float y = TerrainPatchHeight(gHeightmap, gHeightmapSam, meta, position.xz, uv);
    FeedbackVertex output;
    // VT feedback 决定请求哪张物理页，必须使用未抖动的 VP：
    // 若带入 TAA 子像素抖动，ddx/ddy 求导的 UV 每帧漂移，临界 mip 会在两级之间来回翻转，
    // 导致同一 atlas 槽被反复淘汰/重载而闪烁。
    output.position = mul(float4(xz.x, y, xz.y, 1.0), MATRIX_NoJitterVP);
    output.uv = uv * _UVTileScale;
    return output;
}

cbuffer cbVTFeedback
{
    float2 vtSize;
    float2 pageGrid;
    float2 minMaxMipLevel;
    float bufferScreenRatio;
    float pad;
};

uint PS(FeedbackVertex input) : SV_Target0
{
    float2 size = vtSize * bufferScreenRatio;
    float lod = ComputeMipLevel(input.uv.x, input.uv.y, size.x, size.y);
    uint mip = uint(clamp(lod, minMaxMipLevel.x, minMaxMipLevel.y));
    float2 grid = max(1.0, pageGrid * exp2(-float(mip)));
    uint2 page = uint2(min(floor(saturate(input.uv) * grid), grid - 1.0));
    return PackPageData(mip, page.x, page.y);
}
