// Screen-space reflection composition pass.

#include "GNXEngineCommon.hlsl"
#include "GBufferCommon.hlsl"

struct VertexOut
{
    float4 PosH : SV_POSITION;
    float2 texCoord : TEXCOORD0;
};

VertexOut VS(uint vertexID : SV_VertexID)
{
    VertexOut output;
    output.PosH = fsTrianglePosition(vertexID);
    output.texCoord = fsTriangleUV(vertexID);
    return output;
}

Texture2D gSceneColor;
SamplerState gSceneColorSam;
Texture2D gReflection;
SamplerState gReflectionSam;
Texture2D gGBufferA;
SamplerState gGBufferASam;
Texture2D gGBufferB;
SamplerState gGBufferBSam;
Texture2D gGBufferC;
SamplerState gGBufferCSam;
Texture2D gDepth;
SamplerState gDepthSam;
TextureCube texEnvMap;
SamplerState texEnvMapSam;
Texture2D texBRDF_LUT;
SamplerState texBRDF_LUTSam;

cbuffer cbSSRParams
{
    float4 TraceParams;
    float4 FadeParams;
    float4 HiZParams;  // depth width, height, use Hi-Z, enable IBL replacement
}

float4 PS(VertexOut input) : SV_Target0
{
    float2 uv = input.texCoord;
    float4 scene = gSceneColor.Sample(gSceneColorSam, uv);
    float depth = gDepth.Sample(gDepthSam, uv).r;
#ifdef USE_REVERSE_Z
    if (depth <= 0.00001)
        return scene;
#else
    if (depth >= 0.99999)
        return scene;
#endif

    float4 reflection = gReflection.Sample(gReflectionSam, uv);
    if (reflection.a <= 0.0001)
        return scene;

    float4 metallicSpecularRoughness = gGBufferB.Sample(gGBufferBSam, uv);
    // unlit 几何体以及已标记为 unlit 的像素不做反射合成，并保留 alpha 标记
    // （alpha < 0.5 供 TonemapSceneColor 只做伽马编码，避免重复 ACES 色调映射）。
    if (metallicSpecularRoughness.a > 0.99 || scene.a < 0.5)
        return scene;

    float4 normalRoughness = gGBufferA.Sample(gGBufferASam, uv);
    float4 baseColorAO = gGBufferC.Sample(gGBufferCSam, uv);
    float metallic = saturate(metallicSpecularRoughness.r);
    float roughness = saturate(metallicSpecularRoughness.b);
    float3 albedo = baseColorAO.rgb;
    float ao = saturate(baseColorAO.a);
    float3 normal = DecodeNormalOctahedron(normalRoughness.xyz);
    float3 worldPosition = ReconstructWorldPosition(uv, depth);
    float3 viewDirection = normalize(_WorldSpaceCameraPos - worldPosition);
    float nDotV = saturate(dot(normal, viewDirection));

    float smoothness = 1.0 - roughness;

    if (HiZParams.w > 0.5)
    {
        // reflection.a（confidence）已包含 edge/distance/angle/roughness fade，
        // 直接作为 IBL 镜面替换强度，避免再乘 smoothness² 过度削弱 SSR。
        float mixWeight = saturate(reflection.a * FadeParams.z);
        // 场景已启用 IBL。DeferredLighting 已把镜面 IBL 计入 scene，
        // 这里按相同 BRDF 权重复算镜面 IBL，并用 SSR 命中结果做替换而非叠加，
        // 避免同一环境反射被计算两次导致过亮 / 命中边界跳变。
        float perceptualRoughness = max(roughness, 0.045);
        float3 R = reflect(-viewDirection, normal);

        uint width, height, levels;
        texEnvMap.GetDimensions(0, width, height, levels);
        float lod = perceptualRoughness * max(float(levels) - 1.0, 0.0);
        float3 prefiltered = texEnvMap.SampleLevel(texEnvMapSam, R, lod).rgb;

        float2 brdfSample = clamp(float2(nDotV, perceptualRoughness), float2(0.0, 0.0), float2(1.0, 1.0));
        float2 brdf = texBRDF_LUT.SampleLevel(texBRDF_LUTSam, brdfSample, 0).rg;

        const float3 dielectricF0 = float3(0.04, 0.04, 0.04);
        float3 FrDielectric = max(float3(1.0 - perceptualRoughness, 1.0 - perceptualRoughness, 1.0 - perceptualRoughness), dielectricF0) - dielectricF0;
        float3 kSDielectric = dielectricF0 + FrDielectric * pow(1.0 - nDotV, 5.0);
        float3 Fdielectric = kSDielectric * brdf.x + brdf.y;

        float3 metalF0 = albedo;
        float3 FrMetal = max(float3(1.0 - perceptualRoughness, 1.0 - perceptualRoughness, 1.0 - perceptualRoughness), metalF0) - metalF0;
        float3 kSMetal = metalF0 + FrMetal * pow(1.0 - nDotV, 5.0);
        float3 Fmetal = kSMetal * brdf.x + brdf.y;

        const float kEnvIntensity = 0.8;
        float3 specularWeight = lerp(Fdielectric, Fmetal, metallic) * kEnvIntensity * ao;
        float3 iblSpecular = prefiltered * specularWeight;
        float3 ssrSpecular = reflection.rgb * specularWeight;
        return float4(scene.rgb + (ssrSpecular - iblSpecular) * mixWeight, scene.a);
    }

    // 场景未启用 IBL：没有双计风险，沿用原有的加性近似以保证既有 SSR demo 效果。
    float3 f0 = lerp(float3(0.04, 0.04, 0.04), albedo, metallic);
    float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - nDotV, 5.0);
    float dielectricBoost = lerp(0.45, 1.0, metallic);
    float weight = reflection.a * smoothness * smoothness * dielectricBoost * FadeParams.z;
    float3 reflected = reflection.rgb * max(fresnel, 0.12);
    return float4(scene.rgb + reflected * weight, scene.a);
}
