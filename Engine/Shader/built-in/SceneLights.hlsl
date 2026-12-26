#ifndef GNX_SCENE_LIGHTS_HLSL
#define GNX_SCENE_LIGHTS_HLSL

// Shared by deferred lighting and forward transparency. See cbLightEntry.
struct LightEntry
{
    float4 positionType; // xyz: surface-to-sun or position, w: directional / point / spot
    float4 direction;    // spotlight emission direction
    float4 color;        // rgb: color, w: spot power
    float4 params;       // strength, falloff start, range, primary sun
};

StructuredBuffer<LightEntry> gLights;
StructuredBuffer<uint> gLightTiles;

uint2 LightRange(float2 pixel)
{
    uint2 tile = uint2(pixel) / gLightTiles[0];
    uint offset = 2 + tile.y * gLightTiles[1] + tile.x;
    return uint2(gLightTiles[offset], gLightTiles[offset + 1]);
}

float LightAttenuation(LightEntry light, float3 worldPos, out float3 lightDir)
{
    if (light.positionType.w == 0.0)
    {
        lightDir = normalize(light.positionType.xyz);
        return 1.0;
    }

    float3 delta = light.positionType.xyz - worldPos;
    float distanceSq = dot(delta, delta);
    float radius = light.params.z;
    lightDir = 0.0;
    if (distanceSq >= radius * radius || distanceSq < 1e-10)
        return 0.0;

    float distance = sqrt(distanceSq);
    lightDir = delta / distance;
    float attenuation = saturate((radius - distance) / max(radius - light.params.y, 1e-6));
    if (light.positionType.w == 2.0)
    {
        float spot = saturate(dot(-lightDir, normalize(light.direction.xyz)));
        attenuation *= pow(spot, max(light.color.w, 1.0));
    }
    return attenuation;
}

#endif
