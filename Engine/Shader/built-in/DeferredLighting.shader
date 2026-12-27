//
//  DeferredLighting.hlsl
//  GNXEngine
//
//  延迟渲染的光照计算Shader
//

#include "StandardBRDF.hlsl"
#include "Lighting.hlsl"
#include "GBufferCommon.hlsl"

struct VertexOut
{
    float4 PosH : SV_POSITION;
    float2 texCoord : TEXCOORD0;
};

// 全屏四边形顶点着色器
VertexOut VS(uint vertexID : SV_VertexID)
{
    VertexOut vout;
    
    vout.PosH = fsTrianglePosition(vertexID);  
    vout.texCoord = fsTriangleUV(vertexID);  
    
    return vout;
}

// G-Buffer纹理
Texture2D gGBufferSceneColor;
SamplerState gGBufferSceneColorSam;

Texture2D gGBufferA;
SamplerState gGBufferASam;

Texture2D gGBufferB;
SamplerState gGBufferBSam;

Texture2D gGBufferC;
SamplerState gGBufferCSam;

Texture2D gGBufferD;  // Position
SamplerState gGBufferDSam;

// 从单个像素的深度重建位置和选择 Z 层，避免在几何边缘混合不同深度。
Texture2D gDepth;

// SSAO纹理
Texture2D gSSAO;
SamplerState gSSAOSam;

// ============================================================
// 阴影（PCSS，方向光正交 + 聚光灯透视，多光源槽位）
// ============================================================
#include "SceneLights.hlsl"
#include "ShadowSampling.hlsl"

// 计算单个光源的贡献
// 实现与 glTF-Sample-Viewer / Khronos glTF PBR 参考一致：
//   dielectric / metal 分开计算后按 metallic 混合（metal 用 baseColor 作 F0，
//   dielectric 用 F0=0.04），roughness 取 perceptual，进入 GGX 前平方为 alphaRoughness。
float3 ComputeLighting(GBufferData gBufferData, float3 lightDir, float3 lightColor, float lightIntensity)
{
    float3 N = normalize(gBufferData.normal);
    float3 V = normalize(_WorldSpaceCameraPos - gBufferData.position);
    float3 L = normalize(lightDir);
    float3 H = normalize(V + L);

    float nDotL = saturate(dot(N, L));
    float nDotV = saturate(dot(N, V));
    float nDotH = saturate(dot(N, H));
    float lDotH = saturate(dot(L, H));
    float vDotH = saturate(dot(V, H));

    // GBuffer 存 perceptual roughness；GGX 需要 alphaRoughness = perceptual^2
    float perceptualRoughness = saturate(gBufferData.roughness);
    float alphaRoughness = perceptualRoughness * perceptualRoughness;
    float metallic = saturate(gBufferData.metallic);

    // 基础反射率：非金属(电介质) F0=0.04，金属 F0=baseColor
    float3 dielectricF0 = float3(0.04, 0.04, 0.04);
    float3 metalF0 = gBufferData.albedo;

    // Cook-Torrance 镜面（参考: BRDF_specularGGX = V_GGX * D_GGX）
    float V_GGX = SmithJointGGXVisibilityTerm(nDotL, nDotV, alphaRoughness);
    float D_GGX = DistributionGGX(nDotH, alphaRoughness);

    // Schlick Fresnel（用 VdotH，参考用 abs(VdotH)）
    float3 dielectricF = FresnelTerm(dielectricF0, vDotH);   // f0=0.04, f90=1
    float3 metalF = FresnelTerm(metalF0, vDotH);             // f0=baseColor, f90=1

    // 漫反射：Lambertian baseColor/π，乘 NdotL 与光源强度（参考: BRDF_lambertian）
    float3 diffuseTerm = lightColor * lightIntensity * nDotL * (gBufferData.albedo / UNITY_PI);

    // 镜面高光 = intensity * NdotL * (V * D)，再乘各自 Fresnel
    float3 specFactor = lightColor * lightIntensity * nDotL * (V_GGX * D_GGX);

    // 电介质：diffuse 与 specular 按 fresnel 能量守恒混合
    float3 lDielectric = lerp(diffuseTerm, specFactor, dielectricF);
    // 金属：纯镜面（用 baseColor 作 F0）
    float3 lMetal = metalF * specFactor;

    // 按 metallic 混合
    float3 lColor = lerp(lDielectric, lMetal, metallic);

    return lColor;
}

// 像素着色器 - 延迟光照
// IBL 环境光照：漫反射辐照度图 + 预过滤镜面反射图 + BRDF LUT
// 纹理 texEnvMapIrradiance / texEnvMap / texBRDF_LUT 在 StandardBRDF.hlsl 中声明，
// 由 DeferredLightingPass 按名称绑定（enableIBL 时）。
//
// 实现与 glTF-Sample-Viewer 的 IBL 一致：
//   f_diffuse = irradiance(n) * baseColor                    (irradiance 已含 1/π)
//   f_specular = prefiltered(R, lod)                          (lod=perceptual*(mips-1))
//   dielectric_ibl = mix(diffuse, specular, F_dielectric_ibl)
//   metal_ibl      = F_metal(baseColor) * specular
//   color = mix(dielectric_ibl, metal_ibl, metallic)
float3 ComputeIBL(GBufferData gBufferData, float screenSpaceAO)
{
    float3 N = normalize(gBufferData.normal);
    float3 V = normalize(_WorldSpaceCameraPos - gBufferData.position);
    float3 R = reflect(-V, N);

    float NdotV = saturate(dot(N, V));
    float perceptualRoughness = saturate(gBufferData.roughness);
    perceptualRoughness = max(perceptualRoughness, 0.045);   // 避免全光滑时 prefilter mip0 闪烁

    float metallic = saturate(gBufferData.metallic);

    float3 dielectricF0 = float3(0.04, 0.04, 0.04);   // 电介质 F0（IOR=1.5 → 4%）
    float3 metalF0 = gBufferData.albedo;              // 金属 F0 = baseColor

    // 预过滤环境图 mip 数
    uint width, height, levels;
    texEnvMap.GetDimensions(0, width, height, levels);
    float mipCount = float(levels);

    float lod = perceptualRoughness * max(mipCount - 1.0, 0.0);

    // 采样漫反射辐照度 + 预过滤镜面
    float3 irradiance = texEnvMapIrradiance.Sample(texEnvMapIrradianceSam, N).rgb;
    float3 prefiltered = texEnvMap.SampleLevel(texEnvMapSam, R, lod).rgb;

    // BRDF LUT uses U=NdotV and V=roughness(perceptual), matching GenerateBRDFLUT.
    float2 brdfSample = clamp(float2(NdotV, perceptualRoughness), float2(0.0, 0.0), float2(1.0, 1.0));
    float2 brdf = texBRDF_LUT.SampleLevel(texBRDF_LUTSam, brdfSample, 0).rg;

    // 粗糙度相关 Fresnel（Fdez-Aguera），对电介质/金属分别求 FssEss
    float3 FrDielectric = max(float3(1.0 - perceptualRoughness, 1.0 - perceptualRoughness, 1.0 - perceptualRoughness), dielectricF0) - dielectricF0;
    float3 kSDielectric = dielectricF0 + FrDielectric * pow(1.0 - NdotV, 5.0);
    float3 Fdielectric = kSDielectric * brdf.x + brdf.y;   // FssEss(电介质)

    float3 FrMetal = max(float3(1.0 - perceptualRoughness, 1.0 - perceptualRoughness, 1.0 - perceptualRoughness), metalF0) - metalF0;
    float3 kSMetal = metalF0 + FrMetal * pow(1.0 - NdotV, 5.0);
    float3 Fmetal = kSMetal * brdf.x + brdf.y;             // FssEss(金属)

    // 漫反射 IBL（只对电介质贡献；金属无漫反射）
    float3 diffuseIBL = irradiance * gBufferData.albedo * screenSpaceAO;
    // 镜面 IBL
    float3 specularIBL = prefiltered;

    // 电介质：diffuse 与 specular 按 rough-fresnel 能量守恒混合
    float3 dielectricIBL = lerp(diffuseIBL, specularIBL, Fdielectric);
    // 金属：纯镜面（F0=baseColor 已体现 tint），用 Fmetal 缩放
    float3 metalIBL = specularIBL * Fmetal;

    float3 iblColor = lerp(dielectricIBL, metalIBL, metallic);

    // IBL 强度系数（glTF-Sample-Viewer 中对应 iblIntensity；默认 1.0 全强度）。
    // 当前环境 HDR 亮度较高，金属镜面反射过强导致帽顶接近纯白，先压到 0.6 观察。
    const float kEnvIntensity = 0.8;

    return iblColor * kEnvIntensity * gBufferData.ao;
}

// 像素着色器 - 延迟光照
float4 PS(VertexOut pin) : SV_Target0
{
    // 1. 从G-Buffer中读取材质数据
    float4 normal = gGBufferA.Sample(gGBufferASam, pin.texCoord);
    float4 metallicSpecularRoughness = gGBufferB.Sample(gGBufferBSam, pin.texCoord);
    float4 baseColorAO = gGBufferC.Sample(gGBufferCSam, pin.texCoord);
    
    // 从RT0读取自发光颜色（BasePass写入）
    float3 emissive = gGBufferSceneColor.Sample(gGBufferSceneColorSam, pin.texCoord).rgb;

    // The unlit geometry path stores linear image color in SceneColor and marks RT2.a.
    // Alpha 0 carries the unlit presentation mode to the final post-process pass.
    bool unlit = metallicSpecularRoughness.a > 0.99;
    float depth = gDepth.Load(int3(pin.PosH.xy, 0)).r;
#ifdef USE_REVERSE_Z
    // 清屏深度对应无限远，不能用于位置重建或对数分层。
    if (unlit || depth <= 0.0)
#else
    if (unlit)
#endif
        return float4(emissive, unlit ? 0.0 : 1.0);

    // 从深度重建顶点世界坐标
    float4 position;
    position.xyz = ReconstructWorldPosition(pin.texCoord, depth);
    position.w = 1.0;
    
    // 解包G-Buffer数据（法线、albedo、metallic、roughness、ao）
    GBufferData gBufferData = UnpackGBuffer(float4(baseColorAO.rgb, 0.0f), float4(normal.rgb, metallicSpecularRoughness.b), 
                            float4(metallicSpecularRoughness.r, baseColorAO.a, 0.0f, 0.0f), position);
    
    float3 Lo = float3(0.0, 0.0, 0.0);
    LightIterator lights = BeginLights(pin.PosH.xy, LinearEyeDepth(depth));
    uint lightIndex;
    while (NextLight(lights, lightIndex))
    {
        LightEntry L = gLights[lightIndex];
        float3 lightDir;
        float attenuation = LightAttenuation(L, gBufferData.position, lightDir);
        if (attenuation <= 0.0 || dot(gBufferData.normal, lightDir) <= 0.0)
            continue;
        if (L.params.w > 0.5)
            attenuation *= ComputePCSSShadow(gBufferData.position, gBufferData.normal, lightDir, int(L.params.w + 0.5) - 1);

        Lo += ComputeLighting(gBufferData, lightDir, L.color.rgb, L.params.x) * attenuation;
    }
    
    // IBL 环境光（漫反射辐照度 + 预过滤镜面反射）
    float screenSpaceAO = saturate(gSSAO.Sample(gSSAOSam, pin.texCoord).r);
    float3 ambient = ComputeIBL(gBufferData, screenSpaceAO);
    
    // 最终颜色 = 直接光 + IBL环境光 + 自发光（来自RT0）
    float3 finalColor = Lo + ambient + emissive;
    return float4(finalColor, 1.0);
}
