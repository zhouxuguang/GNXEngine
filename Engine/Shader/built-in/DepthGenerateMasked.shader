#include "GNXEngineVariables.hlsl"

SamplerState gDiffuseMapSam;
Texture2D gDiffuseMap;

struct DepthVertexInput
{
    float3 position : POSITION;
    float2 uv : TEXCOORD0;
};

struct DepthVertexOutput
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

DepthVertexOutput VS(DepthVertexInput input)
{
    DepthVertexOutput output;
    float4 world = mul(float4(input.position, 1.0), MATRIX_M);
    output.position = mul(mul(world, MATRIX_V), MATRIX_P);
    output.uv = input.uv;
    return output;
}

float PS(DepthVertexOutput input) : SV_Depth
{
    clip(gDiffuseMap.Sample(gDiffuseMapSam, input.uv).a - 0.5);
    return input.position.z;
}
