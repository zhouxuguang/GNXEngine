#include "OceanView.hlsl"
#include "OceanSubdivisionCommon.hlsl"

Texture2DArray<float4> oceanDisplacement;
SamplerState oceanDisplacementSam;
Texture2DArray<float2> oceanSlope;
SamplerState oceanSlopeSam;
Texture2D<float4> oceanVariation;
SamplerState oceanVariationSam;

// Showcase_01 values after applying the prefab overrides.
static const float4 oceanTiles = float4(0.04, 0.08, 0.12, 0.18);
static const float4 oceanCascadeWeights = float4(0.4, 0.8, 0.4, 0.2);
static const float3 oceanLightDirection = float3(0.0, 0.8660254, 0.5);
// Forward lighting value measured in the reference project's linear color space.
static const float3 oceanLightColor = float3(1.493478, 1.493478, 1.493478);
static const float3 oceanScatterColor = float3(0.0, 0.2909204, 0.6679245);
static const float3 oceanPeakColor = float3(0.0, 0.60640144, 1.0);
static const float3 oceanFogColor = float3(0.39811313, 0.69733685, 1.0);

cbuffer OceanLighting
{
    float4 oceanAmbient; // xyz: ambient probe evaluated at the flat ocean normal, w: reflection cube available
};

struct OceanVertex
{
    float4 position : SV_Position;
    float2 baseXZ : TEXCOORD0;
    float clipDepth : TEXCOORD1;
    float viewDepth : TEXCOORD2;
};

float4 OceanDisplacement(float2 xz, uint cascade)
{
    float3 uv = float3(xz * oceanTiles[cascade], cascade);
    return oceanDisplacement.SampleLevel(oceanDisplacementSam, uv, 0) * oceanCascadeWeights[cascade];
}

OceanVertex VS(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
    OceanVertex output;
    output.baseXZ = OceanSubdivisionVertex(vertexID, instanceID, float2(0.0, 0.0), oceanProjection.z);
    float3 basePosition = float3(output.baseXZ.x, oceanProjection.w, output.baseXZ.y);
    float3 cameraOffset = basePosition - oceanCamera.xyz;
    output.clipDepth = saturate(1.0 - dot(cameraOffset, oceanForward.xyz) * oceanCamera.w);

    float3 displacement = 0.0;
    [unroll]
    for (uint cascade = 0; cascade < 4; ++cascade)
        displacement += OceanDisplacement(output.baseXZ, cascade).xyz;

    cameraOffset += displacement * pow(output.clipDepth, 8.0);
    float viewZ = dot(cameraOffset, oceanForward.xyz);
    output.viewDepth = viewZ * oceanCamera.w;
    output.position = float4(dot(cameraOffset, oceanRight.xyz) * oceanForward.w,
                             dot(cameraOffset, oceanUp.xyz) * oceanRight.w,
                             oceanProjection.x * viewZ + oceanProjection.y, viewZ);
    return output;
}

float Beckmann(float nDotH, float roughness)
{
    float cosine2 = nDotH * nDotH;
    float roughness2 = roughness * roughness;
    return exp((cosine2 - 1.0) / (roughness2 * cosine2))
         / (3.14159265 * roughness2 * cosine2 * cosine2);
}

float SmithMaskBeckmann(float3 halfDirection, float3 direction, float roughness)
{
    float cosine = max(0.001, saturate(dot(halfDirection, direction)));
    float a = cosine / (roughness * sqrt(max(1e-6, 1.0 - cosine * cosine)));
    float a2 = a * a;
    return a < 1.6 ? (1.0 - 1.259 * a + 0.396 * a2) / (3.535 * a + 2.181 * a2) : 0.0;
}

float4 PS(OceanVertex input) : SV_Target
{
    float4 firstCascade = OceanDisplacement(input.baseXZ, 0);
    float foam = firstCascade.a;
    float2 lowSlope = 0.0;
    float2 highSlope = 0.0;
    [unroll]
    for (uint cascade = 0; cascade < 4; ++cascade)
    {
        if (cascade > 0)
            foam += OceanDisplacement(input.baseXZ, cascade).a;
        float3 uv = float3(input.baseXZ * oceanTiles[cascade], cascade);
        float2 slope = oceanSlope.SampleLevel(oceanSlopeSam, uv, 0) * oceanCascadeWeights[cascade];
        if (cascade < 2)
            lowSlope += slope;
        else
            highSlope += slope;
    }
    foam = saturate(foam) * pow(saturate(input.clipDepth), 40.0);

    float variationDistance = saturate(pow(length(input.baseXZ * (10.0 / 500.0)), 0.4));
    float variation = oceanVariation.Sample(oceanVariationSam, input.baseXZ * (6.0 / 1000.0)).r;
    float2 slope = (highSlope + lowSlope * (1.0 - saturate(variation * variationDistance * 4.0))) * 0.4;

    const float3 up = float3(0.0, 1.0, 0.0);
    float attenuation = pow(saturate(input.clipDepth), 8.0);
    float3 normal = normalize(lerp(up, normalize(float3(-slope.x, 1.0, -slope.y)), attenuation));
    float3 worldPosition = float3(input.baseXZ.x, oceanProjection.w, input.baseXZ.y);
    float3 viewDirection = normalize(oceanCamera.xyz - worldPosition);
    float3 halfDirection = normalize(oceanLightDirection + viewDirection);
    float3 reflectDirection = reflect(-viewDirection, normal);

    float roughness = 0.1 + foam * 0.2;
    float viewMask = SmithMaskBeckmann(halfDirection, viewDirection, roughness);
    float lightMask = SmithMaskBeckmann(halfDirection, oceanLightDirection, roughness);
    float nDotL = saturate(dot(normal, oceanLightDirection));
    float nDotH = max(0.001, saturate(dot(normal, halfDirection)));
    const float reflectance = (0.33 * 0.33) / (2.33 * 2.33);
    float fresnel = saturate(reflectance + (1.0 - reflectance)
        * pow(max(0.0, 1.0 - dot(normal, viewDirection)), 5.0 * exp(-2.69 * roughness))
        / (1.0 + 22.7 * pow(roughness, 1.5)));

    float3 specular = oceanLightColor * fresnel * Beckmann(nDotH, roughness) * nDotL
                    / ((1.0 + viewMask + lightMask) * (4.0 * oceanLightDirection.y));
    float peakScatter = 8.0 * max(0.0, firstCascade.y) * attenuation
                      * pow(saturate(dot(oceanLightDirection, -viewDirection)), 4.0)
                      * pow(0.5 - 0.5 * dot(oceanLightDirection, normal), 3.0);
    float waterScatter = 0.15 * pow(saturate(dot(viewDirection, normal)), 2.0);
    float3 scatter = (peakScatter * oceanPeakColor + waterScatter * oceanScatterColor)
                   * oceanLightColor / (1.0 + lightMask);
    scatter += (0.1 * max(0.001, nDotL)) * oceanScatterColor * oceanLightColor;
    scatter += 0.2 * oceanAmbient.xyz;

    float3 color = (1.0 - fresnel) * scatter + specular
                 + fresnel * SampleOceanEnvironment(reflectDirection, oceanAmbient.w > 0.5);
    color = lerp(color, oceanLightColor, saturate(foam));
    float fog = pow(1.0 - exp(-max(0.0, input.viewDepth) * 6.0), 4.0);
    return OceanOutput(lerp(color, oceanFogColor, fog));
}
