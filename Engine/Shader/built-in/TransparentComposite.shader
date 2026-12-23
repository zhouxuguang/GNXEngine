#ifndef GNX_ENGINE_TRANSPARENT_COMPOSITE_HLSL
#define GNX_ENGINE_TRANSPARENT_COMPOSITE_HLSL

// WBOIT resolve/composite pass (Listing 3 of McGuire & Bavoil 2013).
#include "GNXEngineCommon.hlsl"

Texture2D gOpaqueColor;
SamplerState gOpaqueColorSam;
Texture2D gAccum;
SamplerState gAccumSam;
Texture2D gRevealage;
SamplerState gRevealageSam;

struct VertexOut
{
    float4 PosH : SV_POSITION;
    float2 texCoord : TEXCOORD0;
};

VertexOut VS(uint vertexID : SV_VertexID)
{
    VertexOut vout;
    vout.PosH = fsTrianglePosition(vertexID);
    vout.texCoord = fsTriangleUV(vertexID);
    return vout;
}

float4 PS(VertexOut pin) : SV_Target0
{
    float4 opaque = gOpaqueColor.Sample(gOpaqueColorSam, pin.texCoord);
    float4 accum = gAccum.Sample(gAccumSam, pin.texCoord);
    float r = saturate(gRevealage.Sample(gRevealageSam, pin.texCoord).r);

    if (r >= 0.99999 || accum.a <= 1e-6)
        return opaque;

    float3 avg = accum.rgb / clamp(accum.a, 1e-4, 5e4);
    // Listing 3: src = (avg, r) with blend (ONE_MINUS_SRC_ALPHA, SRC_ALPHA)
    // => dst = avg * (1 - r) + bg * r
    float3 color = avg * (1.0 - r) + opaque.rgb * r;
    return float4(color, opaque.a);
}

#endif
