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
Texture2D gRefraction;
SamplerState gRefractionSam;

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
    float2 offset = gRefraction.Sample(gRefractionSam, pin.texCoord).xy;
    float4 opaque = gOpaqueColor.SampleLevel(gOpaqueColorSam, saturate(pin.texCoord + offset), 0);
    float4 accum = gAccum.Sample(gAccumSam, pin.texCoord);
    float4 revealage = gRevealage.Sample(gRevealageSam, pin.texCoord);

    if (revealage.a >= 0.99999 && all(revealage.rgb <= 0.0))
        return opaque;

    float r = saturate(revealage.a);
    float3 surface = accum.rgb / max(accum.a, 1e-6) * (1.0 - r);
    float3 background = opaque.rgb * r;
    if (any(revealage.rgb > 0.0))
    {
        float3 tau = max(revealage.rgb, 0.0);
        float3 transmission = exp(-tau);
        background *= transmission;
        // WBOIT does not order interfaces. Average Beer-Lambert visibility
        // over the path, integral(exp(-tau * t), t=0..1), with limit 1 at zero.
        surface *= (1.0 - transmission + 1e-5) / (tau + 1e-5);
    }
    return float4(surface + background, opaque.a);
}

#endif
