#include "../FullscreenTriangle.hlsl"
#include "OceanView.hlsl"

struct SkyVertex
{
    float4 position : SV_Position;
    float3 ray : TEXCOORD0;
};

SkyVertex VS(uint vertexID : SV_VertexID)
{
    SkyVertex output;
    output.position = fsTrianglePosition(vertexID);
    output.ray = oceanForward.xyz
               + oceanRight.xyz * (output.position.x / oceanForward.w)
               + oceanUp.xyz * (output.position.y / oceanRight.w);
    return output;
}

float4 PS(SkyVertex input) : SV_Target
{
    return OceanOutput(SampleOceanEnvironment(normalize(input.ray), oceanUp.w > 0.5));
}
