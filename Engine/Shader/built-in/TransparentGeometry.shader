#ifndef GNX_ENGINE_TRANSPARENT_GEOMETRY_HLSL
#define GNX_ENGINE_TRANSPARENT_GEOMETRY_HLSL

// Weighted Blended Order-Independent Transparency (WBOIT)
// Morgan McGuire, Louis Bavoil, "Weighted Blended Order-Independent Transparency",
// Journal of Computer Graphics Techniques, Vol. 2, No. 2, 2013, pp. 122-141.
// https://jcgt.org/published/0002/02/09/

#include "StandardBRDF.hlsl"

SamplerState gDiffuseMapSam;
SamplerState gNormalMapSam;
SamplerState gMetalRoughMapSam;
SamplerState gAmbientMapSam;
SamplerState gEmissiveMapSam;
Texture2D gDiffuseMap;
Texture2D gNormalMap;
Texture2D gMetalRoughMap;
Texture2D gAmbientMap;
Texture2D gEmissiveMap;

Texture2D gShadowMap;
SamplerState gShadowMapSam;

cbuffer cbShadow
{
    float4x4 _LightV;
    float4x4 _LightP;
    float4 _ShadowMapSize;
    float4 _ShadowParams;
    float4 _ShadowFlags;
};

#define GNX_MAX_LIGHTS 16

struct LightEntry
{
    float4 positionType;  // xyz: 方向光为“表面→光源”方向，点/聚光为世界坐标；w: 类型 0=方向光 1=点光 2=聚光
    float4 direction;     // xyz: 聚光前向方向（其余类型为 0）
    float4 color;         // rgb: 归一化颜色；w: 聚光指数 spotPower
    float4 params;        // x: 强度, y: falloffStart, z: falloffEnd, w: 未使用
};

cbuffer cbLightingMulti
{
    float4 _LightCount;
    LightEntry _Lights[GNX_MAX_LIGHTS];
};

// 半透明材质参数（每个材质一份 UBO）
cbuffer cbMaterial
{
    float4 _MaterialBaseColor; // rgb: baseColor 乘数；a: 不透明度
    float4 _MaterialParams;    // xy: metallic/roughness 覆盖(<0 用贴图), z: IOR, w: 薄片厚度
    float4 _Absorption;        // rgb: 吸收系数, w: 估计折射行程
    float4 _VolumeCenter;      // xyz: 世界空间包围盒中心, w: 变换后的绕序符号
};

struct VertexInput
{
    float3 position : POSITION;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;
    float2 texCoord : TEXCOORD0;
};

struct VertexOutput
{
    float4 position : SV_POSITION;
    float3 worldPos : TEXCOORD0;
    float3 normal : NORMAL;
    float4 tangent : TANGENT;
    float2 texCoord : TEXCOORD1;
};

VertexOutput VS(VertexInput input)
{
    VertexOutput output;
    float4 worldPos = mul(float4(input.position.xyz, 1.0), MATRIX_M);
    output.position = mul(mul(worldPos, MATRIX_V), MATRIX_P);
    output.worldPos = worldPos.xyz;
    output.normal = mul(float4(input.normal.xyz, 0.0), MATRIX_Normal).xyz;
    float3 tangent = mul(float4(input.tangent.xyz, 0.0), MATRIX_Normal).xyz;
    output.tangent = float4(tangent, input.tangent.w);
    output.texCoord = input.texCoord;
    return output;
}

float ShadowRand(float2 co)
{
    return frac(sin(dot(co, float2(12.9898, 78.233))) * 43758.5453);
}

float3 WorldToShadowUV(float3 worldPos)
{
    float4 lightClip = mul(float4(worldPos, 1.0), _LightV);
    lightClip = mul(lightClip, _LightP);
    float2 shadowUV = lightClip.xy * 0.5 + 0.5;
    float reverseZ = lightClip.z;
    if (any(shadowUV < 0.0) || any(shadowUV > 1.0))
        return float3(shadowUV, -1.0);
    return float3(shadowUV, 1.0 - reverseZ);
}

float SampleShadowForwardDepth(float2 uv)
{
    return 1.0 - gShadowMap.Sample(gShadowMapSam, uv).r;
}

float FindBlockerDepth(float2 uv, float receiverDepth, float searchRadius, float bias)
{
    const int kBlockerSamples = 16;
    const float PI2 = 6.28318530718;
    float blockerSum = 0.0;
    int blockerCount = 0;
    float angleOffset = ShadowRand(uv * 7.13 + 1.7);
    float radiusOffset = ShadowRand(uv * 3.71 + 0.5);
    for (int i = 0; i < kBlockerSamples; i++)
    {
        float angle = angleOffset + (float)i * (PI2 / (float)kBlockerSamples);
        float r = (radiusOffset + (float)i / (float)kBlockerSamples) * searchRadius;
        float2 offset = float2(cos(angle), sin(angle)) * r;
        float2 sampleUV = uv + offset * _ShadowMapSize.zw;
        float sampleDepth = SampleShadowForwardDepth(sampleUV);
        if (sampleDepth < receiverDepth - bias)
        {
            blockerSum += sampleDepth;
            blockerCount++;
        }
    }
    return blockerCount > 0 ? blockerSum / (float)blockerCount : -1.0;
}

float ComputePCSSShadow(float3 worldPos, float3 normal, float3 lightDir)
{
    float3 shadowData = WorldToShadowUV(worldPos);
    float2 uv = shadowData.xy;
    float receiverDepth = shadowData.z;
    if (receiverDepth < 0.0)
        return 1.0;

    float bias = _ShadowParams.x;
    float normalBias = _ShadowParams.y;
    float lightSize = _ShadowParams.z;
    float baseRadius = _ShadowParams.w;

    float nDotL = saturate(dot(normal, lightDir));
    float biasScale = lerp(2.0f, 1.0f, nDotL);
    float3 worldPosBias = worldPos + normal * (normalBias * biasScale);
    float3 shadowDataBias = WorldToShadowUV(worldPosBias);
    uv = shadowDataBias.xy;
    receiverDepth = shadowDataBias.z;
    if (receiverDepth < 0.0)
        return 1.0;

    float blockerSearchRadius = baseRadius * (0.5 + lightSize * 50.0);
    float avgBlockerDepth = FindBlockerDepth(uv, receiverDepth, blockerSearchRadius, bias);
    if (avgBlockerDepth < 0.0)
        return 1.0;

    float penumbra = lightSize * (receiverDepth - avgBlockerDepth) / max(avgBlockerDepth, 1e-4);
    float pcfRadius = clamp(baseRadius * (0.3 + penumbra * 40.0), 0.5, baseRadius * 2.0);

    const int kPCFSamples = 24;
    const float PI2 = 6.28318530718;
    float shadow = 0.0;
    float angleOffset = ShadowRand(uv * 11.31 + 2.9);
    float radiusOffset = ShadowRand(uv * 5.17 + 0.3);
    for (int i = 0; i < kPCFSamples; i++)
    {
        float angle = angleOffset + (float)i * (PI2 / (float)kPCFSamples);
        float r = (radiusOffset + (float)i / (float)kPCFSamples) * pcfRadius;
        float2 offset = float2(cos(angle), sin(angle)) * r;
        float2 sampleUV = uv + offset * _ShadowMapSize.zw;
        if (sampleUV.x < 0.0 || sampleUV.x > 1.0 || sampleUV.y < 0.0 || sampleUV.y > 1.0)
        {
            shadow += 1.0;
            continue;
        }
        float sampleDepth = SampleShadowForwardDepth(sampleUV);
        shadow += (sampleDepth < receiverDepth - bias) ? 0.0 : 1.0;
    }
    return shadow / (float)kPCFSamples;
}

float3 ComputeDirectLighting(float3 worldPos, float3 N, float3 albedo, float metallic,
                             float perceptualRoughness, float3 lightDir, float3 lightColor,
                             float lightIntensity, float3 dielectricF0)
{
    float3 V = normalize(_WorldSpaceCameraPos - worldPos);
    float3 L = normalize(lightDir);
    float3 H = normalize(V + L);

    float nDotL = saturate(dot(N, L));
    float nDotV = saturate(dot(N, V));
    float nDotH = saturate(dot(N, H));
    float vDotH = saturate(dot(V, H));

    float alphaRoughness = perceptualRoughness * perceptualRoughness;

    float3 metalF0 = albedo;

    float V_GGX = SmithJointGGXVisibilityTerm(nDotL, nDotV, alphaRoughness);
    float D_GGX = DistributionGGX(nDotH, alphaRoughness);

    float3 dielectricF = FresnelTerm(dielectricF0, vDotH);
    float3 metalF = FresnelTerm(metalF0, vDotH);

    float3 diffuseTerm = lightColor * lightIntensity * nDotL * (albedo / UNITY_PI);
    float3 specFactor = lightColor * lightIntensity * nDotL * (V_GGX * D_GGX);

    float3 lDielectric = lerp(diffuseTerm, specFactor, dielectricF);
    float3 lMetal = metalF * specFactor;
    return lerp(lDielectric, lMetal, metallic);
}

float3 ComputeIBLLighting(float3 worldPos, float3 N, float3 albedo, float metallic,
                          float perceptualRoughness, float ao, float3 dielectricF0)
{
    float3 V = normalize(_WorldSpaceCameraPos - worldPos);
    float3 R = reflect(-V, N);

    float NdotV = saturate(dot(N, V));
    perceptualRoughness = max(perceptualRoughness, 0.045);

    float3 metalF0 = albedo;

    uint width, height, levels;
    texEnvMap.GetDimensions(0, width, height, levels);
    float mipCount = float(levels);
    float lod = perceptualRoughness * max(mipCount - 1.0, 0.0);

    float3 irradiance = texEnvMapIrradiance.Sample(texEnvMapIrradianceSam, N).rgb;
    float3 prefiltered = texEnvMap.SampleLevel(texEnvMapSam, R, lod).rgb;

    float2 brdfSample = clamp(float2(NdotV, perceptualRoughness), float2(0.0, 0.0), float2(1.0, 1.0));
    float2 brdf = texBRDF_LUT.SampleLevel(texBRDF_LUTSam, brdfSample, 0).rg;

    float3 FrDielectric = max(float3(1.0 - perceptualRoughness, 1.0 - perceptualRoughness, 1.0 - perceptualRoughness), dielectricF0) - dielectricF0;
    float3 kSDielectric = dielectricF0 + FrDielectric * pow(1.0 - NdotV, 5.0);
    float3 Fdielectric = kSDielectric * brdf.x + brdf.y;

    float3 FrMetal = max(float3(1.0 - perceptualRoughness, 1.0 - perceptualRoughness, 1.0 - perceptualRoughness), metalF0) - metalF0;
    float3 kSMetal = metalF0 + FrMetal * pow(1.0 - NdotV, 5.0);
    float3 Fmetal = kSMetal * brdf.x + brdf.y;

    float3 diffuseIBL = irradiance * albedo * ao;
    float3 specularIBL = prefiltered;
    float3 dielectricIBL = lerp(diffuseIBL, specularIBL, Fdielectric);
    float3 metalIBL = specularIBL * Fmetal;
    float3 iblColor = lerp(dielectricIBL, metalIBL, metallic);

    const float kEnvIntensity = 0.8;
    return iblColor * kEnvIntensity * ao;
}

// Equation (8) of the paper:
// w(z, alpha) = alpha * max(1e-2, min(3e3, 10 / (1e-5 + (|z|/10)^3 + (|z|/200)^6)))
float ComputeWBOITWeight(float absViewZ, float alpha)
{
    float z10 = absViewZ / 10.0;
    float z200 = absViewZ / 200.0;
    float z10_3 = z10 * z10 * z10;
    float z200_2 = z200 * z200;
    float z200_6 = z200_2 * z200_2 * z200_2;
    float denom = 1e-5 + z10_3 + z200_6;
    float depthWeight = max(1e-2, min(3e3, 10.0 / denom));
    // A common factor cancels during resolve. Leave headroom in the FP16
    // accumulator for bright specular highlights and overlapping interfaces.
    return alpha * depthWeight * (1.0 / 32.0);
}

struct FragmentOutput
{
    float4 accum : SV_Target0;      // sum((C, alpha) * w)
    float4 revealage : SV_Target1;  // RGB: sum(sigma_a * distance), A: product(1 - alpha)
    float2 refraction : SV_Target2; // optional additive screen-space UV offset
};

FragmentOutput PS(VertexOutput input, bool frontFace : SV_IsFrontFace)
{
    float3 N = normalize(input.normal);
    float4 tangent = float4(normalize(input.tangent.xyz), input.tangent.w);

    float3 encodedNormal = gNormalMap.Sample(gNormalMapSam, input.texCoord).xyz;
    float3 normalTS = encodedNormal * 2.0 - 1.0;
    if (encodedNormal.z == 0.0)
        normalTS.z = sqrt(saturate(1.0 - dot(normalTS.xy, normalTS.xy)));
    N = NormalSampleToWorldSpace(normalTS, N, tangent);

    float4 baseColor = gDiffuseMap.Sample(gDiffuseMapSam, input.texCoord);
    float4 metalRough = gMetalRoughMap.Sample(gMetalRoughMapSam, input.texCoord);
    float ao = gAmbientMap.Sample(gAmbientMapSam, input.texCoord).r;
    float3 emissive = gEmissiveMap.Sample(gEmissiveMapSam, input.texCoord).rgb;

    float3 albedo = baseColor.rgb * _MaterialBaseColor.rgb;
    float coverage = saturate(baseColor.a * _MaterialBaseColor.a);
    if (coverage <= 1.0 / 255.0)
        discard;

    float metallic = _MaterialParams.x >= 0.0 ? _MaterialParams.x : metalRough.b;
    float perceptualRoughness = _MaterialParams.y >= 0.0 ? _MaterialParams.y : metalRough.g;
    metallic = saturate(metallic);
    perceptualRoughness = saturate(perceptualRoughness);

    float3 dielectricF0 = 0.04;
    float3 opticalDepth = 0.0;
    float2 refraction = 0.0;
    float alpha = coverage;
    float ior = _MaterialParams.z;
    if (ior > 1.0)
    {
        // A smooth dielectric reflects light at its interfaces and filters the light
        // behind it. Back faces must not become perfect mirrors at every view angle.
        float3 V = normalize(_WorldSpaceCameraPos - input.worldPos);
        N = normalize(N);
        N = dot(N, V) < 0.0 ? -N : N;
        float f = (ior - 1.0) / (ior + 1.0);
        dielectricF0 = f * f;
        alpha *= FresnelTerm(dielectricF0, saturate(dot(N, V))).r;
        // Exit distance minus entry distance gives the length inside a closed volume.
        // Measure relative to the mesh centre. An FBX pivot can be metres away,
        // which would lose millimetre-scale differences during FP16 blending.
        bool entering = frontFace == (_VolumeCenter.w > 0.0);
        float path = _MaterialParams.w > 0.0 ? _MaterialParams.w
            : dot(input.worldPos - _VolumeCenter.xyz, V) * (entering ? 1.0 : -1.0);
        opticalDepth = _Absorption.rgb * path * coverage;
        // Project a short refracted ray at each entry interface. The exit
        // participates in absorption and reflection without bending the ray twice.
        if (entering && _Absorption.w > 0.0)
        {
            float3 direction = refract(-V, N, 1.0 / ior);
            float3 endpoint = input.worldPos + direction * _Absorption.w;
            float4 clip = mul(float4(endpoint, 1.0), MATRIX_VP);
            if (clip.w > 0.0)
            {
                float2 uv = fsScreenUVFlipY(clip.xy / clip.w * 0.5 + 0.5);
                refraction = (uv - input.position.xy / _ScreenParams.xy) * coverage;
            }
        }
        albedo = 0.0;
        metallic = 0.0;
    }

    // Keep the analytic point-light lobe finite for perfectly smooth surfaces.
    float directRoughness = ior > 1.0 ? max(perceptualRoughness, 0.12) : perceptualRoughness;
    float3 Lo = float3(0.0, 0.0, 0.0);
    const int lightCount = int(_LightCount.x);
    for (int i = 0; i < lightCount; ++i)
    {
        LightEntry L = _Lights[i];
        const float lightType = L.positionType.w;
        float3 lightDir;
        float attenuation = 1.0;
        float shadowFactor = 1.0;

        if (lightType < 0.5)
        {
            lightDir = normalize(L.positionType.xyz);
            if (_ShadowFlags.x > 0.5)
                shadowFactor = ComputePCSSShadow(input.worldPos, N, lightDir);
        }
        else
        {
            float3 lightVec = L.positionType.xyz - input.worldPos;
            float distance = length(lightVec);
            lightDir = lightVec / distance;
            if (distance > L.params.z)
                attenuation = 0.0;
            else if (distance > L.params.y)
                attenuation = saturate((L.params.z - distance) / (L.params.z - L.params.y));
            if (lightType > 1.5)
            {
                float spotDot = saturate(dot(-lightDir, normalize(L.direction.xyz)));
                attenuation *= pow(spotDot, max(L.color.w, 1.0));
            }
        }

        Lo += ComputeDirectLighting(input.worldPos, N, albedo, metallic, directRoughness,
                                    lightDir, L.color.rgb, L.params.x, dielectricF0) * attenuation * shadowFactor;
    }

    float3 ambient = ComputeIBLLighting(input.worldPos, N, albedo, metallic, perceptualRoughness, ao, dielectricF0);
    float3 surfaceColor = Lo + ambient + emissive;

    float3 viewPos = mul(float4(input.worldPos, 1.0), MATRIX_V).xyz;
    float absViewZ = abs(viewPos.z);
    float weight = ComputeWBOITWeight(absViewZ, alpha);

    // The BRDF already includes Fresnel. Premultiply light by coverage only,
    // while the dielectric blocks just the reflected fraction of the background.
    FragmentOutput output;
    output.accum = float4(surfaceColor * coverage, alpha) * weight;
    output.revealage = float4(opticalDepth, alpha);
    output.refraction = refraction;
    return output;
}

#endif
