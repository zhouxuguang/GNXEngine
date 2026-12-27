#ifndef GNX_SHADOW_SAMPLING_HLSL
#define GNX_SHADOW_SAMPLING_HLSL

// 与 RenderParameter.h 的 cbShadow / kMaxShadowLights 严格对齐。
// 方向光使用 Reverse-Z 正交投影，聚光灯使用 Reverse-Z 透视投影，
// 两者共用同一套矩阵与参数，按光源的阴影槽位索引。
#define GNX_MAX_SHADOWS 4

Texture2D gShadowMap0;
SamplerState gShadowMap0Sam;
Texture2D gShadowMap1;
SamplerState gShadowMap1Sam;
Texture2D gShadowMap2;
SamplerState gShadowMap2Sam;
Texture2D gShadowMap3;
SamplerState gShadowMap3Sam;

struct GNXShadowSlot
{
    float4x4 LightV;
    float4x4 LightP;
    float4 ShadowMapSize;   // (width, height, 1/width, 1/height)
    float4 ShadowParams;    // (depthBias, normalBias, lightSize, filterRadius)
    float4 ShadowFlags;     // (enable, perspective, shadow weight, unused)
    float4 ShadowDepth;     // (zNear, zFar, 1/(zFar-zNear), texel width at unit depth)
};

cbuffer cbShadow
{
    GNXShadowSlot _ShadowSlots[GNX_MAX_SHADOWS];
};

// 固定在光空间的 Vogel 圆盘，中心样本保证窄小投射体也参与遮挡搜索。
// 两个阶段共用有界的核，避免随机半径越界和相机运动时的闪烁。
static const int kShadowSamples = 16;
static const float2 kShadowDisk[kShadowSamples] = {
    float2(0.00000, 0.00000), float2(-0.18729, 0.17157),
    float2(0.03140, -0.35784), float2(0.26768, 0.34914),
    float2(-0.50023, -0.08848), float2(0.47922, -0.30484),
    float2(-0.16152, 0.60084), float2(-0.30974, -0.59638),
    float2(0.67483, 0.24645), float2(-0.70435, 0.29075),
    float2(0.34044, -0.72750), float2(0.25212, 0.80381),
    float2(-0.76128, -0.44118), float2(0.89445, -0.19664),
    float2(-0.54659, 0.77747), float2(-0.12642, -0.97558)
};

float GNXSampleShadowReverseZ(int slot, float2 uv)
{
    // Reverse-Z 的清屏深度为 0。核落在图外的部分视为无遮挡，不能重复边缘深度。
    if (any(uv < 0.0) || any(uv > 1.0))
        return 0.0;
    if (slot == 0) return gShadowMap0.SampleLevel(gShadowMap0Sam, uv, 0).r;
    if (slot == 1) return gShadowMap1.SampleLevel(gShadowMap1Sam, uv, 0).r;
    if (slot == 2) return gShadowMap2.SampleLevel(gShadowMap2Sam, uv, 0).r;
    return gShadowMap3.SampleLevel(gShadowMap3Sam, uv, 0).r;
}

// 正交沿用归一化的前向深度。透视投影的 clip.w 是距灯光视平面的轴向距离。
float ComputePCSSShadow(float3 worldPos, float3 normal, float3 lightDir, int slot)
{
    if (slot < 0 || slot >= GNX_MAX_SHADOWS)
        return 1.0;

    const float4 flags = _ShadowSlots[slot].ShadowFlags;
    if (flags.x < 0.5 || flags.z <= 0.0)
        return 1.0;

    const bool perspective = flags.y > 0.5;
    const float4 sp = _ShadowSlots[slot].ShadowParams;
    const float4 sd = _ShadowSlots[slot].ShadowDepth;
    const float4 size = _ShadowSlots[slot].ShadowMapSize;

    float4 lightView = mul(float4(worldPos, 1.0), _ShadowSlots[slot].LightV);
    if (-lightView.z < sd.x || -lightView.z > sd.y)
        return 1.0;

    // 固定米数的偏移会让接触阴影离开物体。透视时按当前深度的纹素大小偏移。
    const float texelWidth = perspective ? -lightView.z * sd.w : 1.0;
    const float nDotL = saturate(dot(normal, lightDir));
    const float slope = perspective ? sqrt(saturate(1.0 - nDotL * nDotL)) : (2.0 - nDotL);
    lightView.xyz += mul(float4(normal, 0.0), _ShadowSlots[slot].LightV).xyz * (sp.y * texelWidth * slope);
    const float4 clip = mul(lightView, _ShadowSlots[slot].LightP);
    if (clip.w <= 0.0 || clip.z < 0.0 || clip.z > clip.w || any(abs(clip.xy) > clip.w))
        return 1.0;

    const float2 uv = fsScreenUVFlipY(clip.xy / clip.w * 0.5 + 0.5);
    const float receiverDepth = perspective ? clip.w : 1.0 - clip.z;
    const float compareDepth = receiverDepth - sp.x * texelWidth;
    if (compareDepth <= 0.0)
        return 1.0;
    // 将比较阈值转回 Reverse-Z，只有命中的遮挡物需要做透视深度线性化。
    const float threshold = perspective ? sd.x * (sd.y / compareDepth - 1.0) * sd.z : 1.0 - compareDepth;
    const float searchRadius = perspective ? clamp(sp.z / texelWidth, 1.0, sp.w) : sp.w * (0.5 + sp.z * 50.0);
    float blockerSum = 0.0;
    int blockerCount = 0;
    for (int i = 0; i < kShadowSamples; ++i)
    {
        float z = GNXSampleShadowReverseZ(slot, uv + kShadowDisk[i] * searchRadius * size.zw);
        if (z > threshold)
        {
            blockerSum += perspective ? sd.x * sd.y / ((sd.y - sd.x) * z + sd.x) : 1.0 - z;
            ++blockerCount;
        }
    }
    if (blockerCount == 0)
        return 1.0;

    const float blocker = blockerSum / float(blockerCount);
    // 相似三角形给出接收面上的半影半径（米），再换算为纹素。接触处保留约一纹素抗锯齿。
    const float separation = max(0.0, receiverDepth - blocker);
    const float radius = perspective
        ? min(1.0 + sp.z * separation / (max(blocker, sd.x) * texelWidth), sp.w)
        : clamp(sp.w * 0.3 + sp.z * separation * size.x, 0.5, sp.w * 2.0);
    float occlusion = 0.0;
    for (int j = 0; j < kShadowSamples; ++j)
    {
        float z = GNXSampleShadowReverseZ(slot, uv + kShadowDisk[j] * radius * size.zw);
        occlusion += z > threshold ? 1.0 : 0.0;
    }
    return 1.0 - saturate(flags.z) * (occlusion / float(kShadowSamples));
}

#endif // GNX_SHADOW_SAMPLING_HLSL
