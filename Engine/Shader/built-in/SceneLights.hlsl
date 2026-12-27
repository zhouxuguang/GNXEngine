#ifndef GNX_SCENE_LIGHTS_HLSL
#define GNX_SCENE_LIGHTS_HLSL

// Shared by deferred lighting and forward transparency. See cbLightEntry.
struct LightEntry
{
    float4 positionType; // xyz: surface-to-sun or position, w: directional / point / spot
    float4 direction;    // xyz: emission direction, w: shadow cone outer cosine (0 = unbounded)
    float4 color;        // rgb: color, w: spot power
    float4 params;       // strength, falloff start, range, shadow slot + 1 (0 = none)
};

StructuredBuffer<LightEntry> gLights;
StructuredBuffer<uint> gLightGrid;

// ClusteredLightGrid::Header, followed by Z bins and XY tile masks.
// A bit denotes the same depth-sorted local light in both masks.
struct LightIterator
{
    uint globalIndex;
    uint globalCount;
    uint tileOffset;
    uint binOffset;
    uint word;
    uint endWord;
    uint mask;
};

LightIterator BeginLights(float2 pixel, float viewDepth)
{
    LightIterator it = (LightIterator)0;
    it.globalCount = gLightGrid[0];
    uint words = gLightGrid[4];
    if (words == 0)
        return it;

    uint tileShift = gLightGrid[1];
    uint2 tileCount = uint2(gLightGrid[2], gLightGrid[3]);
    uint2 tile = min(uint2(pixel) >> tileShift, tileCount - 1u);
    uint binCount = gLightGrid[5];
    float logNear = asfloat(gLightGrid[6]);
    float binsPerOctave = float(gLightGrid[7]);
    float slice = (log2(max(viewDepth, 1e-30)) - logNear) * binsPerOctave;
    uint bin = uint(clamp(slice, 0.0, float(binCount - 1u)));

    // Each Z bin starts with a half-open range of nonempty mask words.
    const uint headerSize = 8u;
    uint stride = 2u + words;
    uint offset = headerSize + bin * stride;
    it.word = gLightGrid[offset];
    it.endWord = gLightGrid[offset + 1u];
    it.binOffset = offset + 2u;
    it.tileOffset = headerSize + binCount * stride + (tile.y * tileCount.x + tile.x) * words;
    return it;
}

bool NextLight(inout LightIterator it, out uint lightIndex)
{
    // Directional lights (or all lights in the reference path) are a contiguous prefix.
    if (it.globalIndex < it.globalCount)
    {
        lightIndex = it.globalIndex++;
        return true;
    }
    while (it.mask == 0u && it.word < it.endWord)
    {
        it.mask = gLightGrid[it.tileOffset + it.word] & gLightGrid[it.binOffset + it.word];
        ++it.word;
    }
    if (it.mask == 0u)
    {
        lightIndex = 0u;
        return false;
    }
    lightIndex = it.globalCount + (it.word - 1u) * 32u + firstbitlow(it.mask);
    it.mask &= it.mask - 1u;
    return true;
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
        // Fade to zero inside the circular cone, before reaching the square shadow map edge.
        float outer = light.direction.w;
        if (outer > 0.0)
            attenuation *= smoothstep(outer, lerp(outer, 1.0, 0.16), spot);
    }
    return attenuation;
}

#endif
