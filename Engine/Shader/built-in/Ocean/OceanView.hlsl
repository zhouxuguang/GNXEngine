#ifndef GNX_OCEAN_VIEW_HLSL
#define GNX_OCEAN_VIEW_HLSL

cbuffer OceanView
{
    float4 oceanCamera;     // xyz: eye position, w: inverse far plane
    float4 oceanForward;    // xyz: view axis, w: horizontal projection scale
    float4 oceanRight;      // xyz: view axis, w: vertical projection scale
    float4 oceanUp;         // xyz: view axis, w: sky cube available
    float4 oceanProjection; // xy: clip Z scale and bias, z: ocean half extent, w: sea level
};

TextureCube<float4> oceanEnvironment;
SamplerState oceanEnvironmentSam;

float3 SampleOceanEnvironment(float3 direction, bool hasCubemap)
{
    if (hasCubemap)
        return oceanEnvironment.Sample(oceanEnvironmentSam, direction).rgb;

    float elevation = saturate(direction.y);
    float3 horizon = float3(0.54, 0.71, 0.86);
    float3 zenith = float3(0.07, 0.28, 0.63);
    return lerp(horizon, zenith, pow(elevation, 0.55));
}

float4 OceanOutput(float3 linearColor)
{
    // The desktop swapchain is UNORM. Match Unity's linear rendering to sRGB output.
    float3 color = saturate(linearColor);
    float3 srgb = lerp(12.92 * color, 1.055 * pow(color, 1.0 / 2.4) - 0.055,
                       step(0.0031308, color));
    return float4(srgb, 1.0);
}

#endif
