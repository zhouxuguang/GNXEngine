//
//  TAA.shader
//  GNXEngine
//
//  时间性抗锯齿（Temporal Anti-Aliasing, TAA）
//  算法原理参考 Mastering Graphics Programming with Vulkan 第 10 章（chapter10）：
//    1. 相机投影矩阵做 Halton(2,3) 子像素抖动（每帧变化，由 SceneManager 写入 cbPerCamera）
//    2. 用当前帧深度 + 当前帧（抖动后）逆 VP 重建世界坐标，再用未抖动的当前/上一帧 VP
//       做相机运动重投影，以当前像素栅格为锚点得到上一帧采样位置（抖动不进历史 UV）
//    3. 深度差异判定遮挡/新露出（disocclusion），降低历史置信度
//    4. 3x3 邻域统计（AABB、一阶/二阶矩），在 YCoCg 空间做方差裁剪 + 邻域钳制（VarianceClipClamp）
//    5. 基于运动量、邻域变化、亮度差异的时域滤波权重，历史颜色按置信度参与混合
//  输出 HDR 颜色到历史 Ping-Pong 纹理，同时把当前深度写入历史深度纹理供下一帧判定遮挡。
//

#include "GNXEngineCommon.hlsl"

struct VertexOut
{
    float4 PosH : SV_POSITION;
    float2 texCoord : TEXCOORD0;
};

VertexOut VS(uint vertexID : SV_VertexID)
{
    VertexOut vout;
    vout.PosH = fsTrianglePosition(vertexID);
    vout.texCoord = fsTriangleUV(vertexID);
    return vout;
}

Texture2D gCurrentColor;
SamplerState gCurrentColorSam;

Texture2D gHistoryColor;
SamplerState gHistoryColorSam;

Texture2D gDepthTexture;
SamplerState gDepthTextureSam;

Texture2D gPrevDepthTexture;
SamplerState gPrevDepthTextureSam;

cbuffer cbTaa
{
    float4 _TaaParams;   // x = width, y = height, z = 1/width, w = 1/height
    float4 _TaaParams2;  // x = historyValid (1 有效 / 0 重建), y/z/w 保留
};

struct TAAOutput
{
    float4 color : SV_Target0;
    float4 depth : SV_Target1;
};

float3 RgbToYCoCg(float3 c)
{
    return float3(
        c.r * 0.25 + c.g * 0.5 + c.b * 0.25,
        c.r * 0.5 - c.b * 0.5,
        -c.r * 0.25 + c.g * 0.5 - c.b * 0.25);
}

float3 YCoCgToRgb(float3 c)
{
    return float3(
        c.x + c.y - c.z,
        c.x + c.z,
        c.x - c.y - c.z);
}

float Luma(float3 color)
{
    return dot(color, float3(0.2126, 0.7152, 0.0722));
}

// 将历史颜色裁到 AABB 内（仅沿指向中心的方向收缩，TheRealMJP 的快速实现）
float4 ClipAABB(float3 aabbMin, float3 aabbMax, float4 prevSample)
{
    float3 pClip = 0.5 * (aabbMax + aabbMin);
    float3 eClip = 0.5 * (aabbMax - aabbMin) + 0.000000001;

    float4 vClip = prevSample - float4(pClip, 0.0);
    float3 vUnit = vClip.xyz / eClip;
    float3 aUnit = abs(vUnit);
    float maUnit = max(aUnit.x, max(aUnit.y, aUnit.z));

    if (maUnit > 1.0)
    {
        return float4(pClip, prevSample.a) + vClip / maUnit;
    }
    return prevSample;
}

// 9-tap Catmull-Rom 历史采样（配合线性采样器，参考 chapter10 实现）
float3 SampleHistoryCatmullRom(float2 uv, float2 resolution)
{
    float2 samplePosition = uv * resolution;
    float2 texPos1 = floor(samplePosition - 0.5) + 0.5;
    float2 f = samplePosition - texPos1;

    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);

    float2 w12 = w1 + w2;
    float2 offset12 = w2 / max(w1 + w2, float2(1e-5, 1e-5));

    float2 texPos0 = texPos1 - 1.0;
    float2 texPos3 = texPos1 + 2.0;
    float2 texPos12 = texPos1 + offset12;

    texPos0 /= resolution;
    texPos3 /= resolution;
    texPos12 /= resolution;

    float3 result = 0.0;
    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos0.x, texPos0.y), 0).rgb * w0.x * w0.y;
    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos12.x, texPos0.y), 0).rgb * w12.x * w0.y;
    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos3.x, texPos0.y), 0).rgb * w3.x * w0.y;

    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos0.x, texPos12.y), 0).rgb * w0.x * w12.y;
    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos12.x, texPos12.y), 0).rgb * w12.x * w12.y;
    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos3.x, texPos12.y), 0).rgb * w3.x * w12.y;

    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos0.x, texPos3.y), 0).rgb * w0.x * w3.y;
    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos12.x, texPos3.y), 0).rgb * w12.x * w3.y;
    result += gHistoryColor.SampleLevel(gHistoryColorSam, float2(texPos3.x, texPos3.y), 0).rgb * w3.x * w3.y;

    return max(result, 0.0);
}

// 计算当前像素在上一帧的采样 UV 以及运动速度（NDC 空间，不含子像素抖动）
// 约定：
//   1. 用当前帧“抖动后”的逆 VP 从深度重建世界坐标（保证重建的是当前采样点对应的真实表面点）；
//   2. 用当前/上一帧“未抖动”的 VP 投影该世界坐标，得到相机运动产生的速度；
//   3. 重投影以当前像素栅格位置为锚点：prevUV = uv - velocityUV。
// 不能用抖动后的上一帧 VP 直接求 prevUV：那会把两帧抖动差投进历史采样位置，
// 使静态画面跟着抖动序列缓慢“漂移/游动”，无法在像素栅格上累积超采样。
bool ReprojectPixel(float2 uv, float rawDepth, out float2 prevUV, out float2 velocityNdc)
{
    prevUV = uv;
    velocityNdc = float2(0.0, 0.0);

    // Reverse-Z 下深度 0（或非 Reverse-Z 下深度 1）表示无穷远（天空），
    // 无法直接反投影为有限世界坐标，因此退化到方向重投影（忽略平移）。
    bool isSky = (rawDepth <= 1e-6) || (rawDepth >= 0.999999);

    float4 curClip;
    float4 prevClip;
    if (isSky)
    {
        // 沿当前视线方向取近/远平面上的点求方向，再用未抖动的当前/上一帧 VP 以 w=0 投影
        float3 pointOnRay = ReconstructWorldPosition(uv, 1.0);
        float3 worldDir = pointOnRay - _WorldSpaceCameraPos.xyz;
        curClip = mul(float4(worldDir, 0.0), MATRIX_NoJitterVP);
        prevClip = mul(float4(worldDir, 0.0), MATRIX_PrevNoJitterVP);
    }
    else
    {
        // 当前深度来自抖动后的渲染，必须用抖动后的 MATRIX_INV_VP 重建才能得到准确的表面点
        float3 worldPos = ReconstructWorldPosition(uv, rawDepth);
        curClip = mul(float4(worldPos, 1.0), MATRIX_NoJitterVP);
        prevClip = mul(float4(worldPos, 1.0), MATRIX_PrevNoJitterVP);
    }

    if (curClip.w <= 1e-5 || prevClip.w <= 1e-5)
    {
        return false;
    }

    float2 curBaseNdc = curClip.xy / curClip.w;
    float2 prevBaseNdc = prevClip.xy / prevClip.w;

    float2 curBaseUV = fsScreenUVFlipY(curBaseNdc * 0.5 + 0.5);
    float2 prevBaseUV = fsScreenUVFlipY(prevBaseNdc * 0.5 + 0.5);

    // 相机运动速度（不含抖动）；静态相机下两次投影完全相同，prevUV 精确等于 uv
    velocityNdc = curBaseNdc - prevBaseNdc;
    prevUV = uv + (prevBaseUV - curBaseUV);

    if (any(prevUV < 0.0) || any(prevUV > 1.0))
    {
        return false;
    }
    return true;
}

TAAOutput PS(VertexOut pin)
{
    TAAOutput output;
    float2 res = _TaaParams.xy;
    float2 invRes = _TaaParams.zw;
    float2 uv = pin.texCoord;

    float4 currentColor = gCurrentColor.SampleLevel(gCurrentColorSam, uv, 0);
    float rawDepth = gDepthTexture.SampleLevel(gDepthTextureSam, uv, 0).r;

    // 默认输出当前帧（无有效历史时直接透传当前帧）
    output.color = currentColor;
    output.depth = float4(rawDepth, 0.0, 0.0, 1.0);

    bool historyValid = _TaaParams2.x > 0.5;
    if (!historyValid)
    {
        return output;
    }

    float2 prevUV;
    float2 velocityNdc;
    if (!ReprojectPixel(uv, rawDepth, prevUV, velocityNdc))
    {
        return output;
    }

    // ---- 遮挡判定（disocclusion）----
    // Reverse-Z 下 深度 ≈ near / z_eye，用相对深度差避免远近尺度不一致
    float prevDepth = gPrevDepthTexture.SampleLevel(gPrevDepthTextureSam, prevUV, 0).r;
    float relDepthDiff = abs(rawDepth - prevDepth) / max(max(rawDepth, prevDepth), 1e-5);
    float disocclusionFactor = 1.0 - smoothstep(0.01, 0.05, relDepthDiff);

    // 速度换算为像素：相机静止时同一像素的历史就是同一像素足迹的时域累积，
    // 此时深度差只可能来自子像素抖动跨过轮廓；若仍按遮挡硬拒绝，轮廓像素会永远只输出
    // 当前帧抖动样本，表现为静态画面边缘持续闪烁/漂移。仅在相机实际运动时才启用深度遮挡剔除。
    float motionPx = length(velocityNdc * res * 0.5);
    float depthRejectBlend = smoothstep(0.02, 0.5, motionPx);
    disocclusionFactor = lerp(1.0, disocclusionFactor, depthRejectBlend);
    if (disocclusionFactor <= 0.0)
    {
        return output;
    }

    // ---- 历史颜色采样（Catmull-Rom，转 YCoCg 处理）----
    float3 historyRgb = SampleHistoryCatmullRom(prevUV, res);
    float3 historyColor = RgbToYCoCg(historyRgb);

    // ---- 当前像素 3x3 邻域统计 ----
    int2 resolution = int2(res);
    int2 centerPixel = clamp(int2(floor(uv * res)), int2(0, 0), resolution - int2(1, 1));

    float3 neighborhoodMin = float3(1e4, 1e4, 1e4);
    float3 neighborhoodMax = float3(-1e4, -1e4, -1e4);
    float3 m1 = 0.0;
    float3 m2 = 0.0;

    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            int2 p = clamp(centerPixel + int2(x, y), int2(0, 0), resolution - int2(1, 1));
            float2 sampleUV = (float2(p) + 0.5) * invRes;
            float3 sampleColor = RgbToYCoCg(gCurrentColor.SampleLevel(gCurrentColorSam, sampleUV, 0).rgb);

            neighborhoodMin = min(neighborhoodMin, sampleColor);
            neighborhoodMax = max(neighborhoodMax, sampleColor);
            m1 += sampleColor;
            m2 += sampleColor * sampleColor;
        }
    }

    float3 currentSample = RgbToYCoCg(currentColor.rgb);

    // 色度范围收缩（YCoCg）：只允许 Chroma 在中心附近小范围变化
    float chromaExtent = 0.125 * (neighborhoodMax.x - neighborhoodMin.x);
    float2 chromaCenter = currentSample.yz;
    neighborhoodMin.yz = chromaCenter - chromaExtent;
    neighborhoodMax.yz = chromaCenter + chromaExtent;

    // ---- 历史置信度 ----
    float3 neighborhoodExtent = neighborhoodMax - neighborhoodMin;
    float neighborhoodMaxExtent = max(neighborhoodExtent.x, max(neighborhoodExtent.y, neighborhoodExtent.z));

    float currentLuma = currentSample.x;
    float historyLuma = historyColor.x;
    float lumaDiff = abs(currentLuma - historyLuma) / max(max(currentLuma, historyLuma), 0.05);
    float lumaSimilarity = 1.0 - smoothstep(0.0, 0.5, lumaDiff);

    float motionLen = length(velocityNdc);
    float motionValidity = 1.0 - smoothstep(0.0, 0.05, motionLen);
    float neighborhoodValidity = 1.0 - smoothstep(0.0, 0.6, neighborhoodMaxExtent);

    float shadingConfidence = saturate(lumaSimilarity * motionValidity * neighborhoodValidity);
    float historyValidity = disocclusionFactor * lerp(0.9, 1.0, shadingConfidence);
    historyValidity = saturate(historyValidity);

    // ---- 历史约束：VarianceClipClamp ----
    float rcpSampleCount = 1.0 / 9.0;
    float gamma = lerp(0.75, 2.0, historyValidity);
    float3 mu = m1 * rcpSampleCount;
    float3 sigma = sqrt(abs(m2 * rcpSampleCount - mu * mu));
    float3 minC = mu - gamma * sigma;
    float3 maxC = mu + gamma * sigma;

    float3 clampedHistory = clamp(historyColor, neighborhoodMin, neighborhoodMax);
    historyColor = ClipAABB(minC, maxC, float4(clampedHistory, 1.0)).xyz;

    // ---- 时域滤波权重 ----
    float3 temporalExtent = abs(neighborhoodMax - neighborhoodMin);
    float3 temporalWeight = clamp(temporalExtent / max(currentSample, float3(0.001, 0.001, 0.001)), 0.0, 1.0);
    float3 historyWeight = clamp(lerp(float3(0.85, 0.85, 0.85), float3(0.95, 0.95, 0.95), temporalWeight), 0.0, 1.0);
    float3 currentWeight = 1.0 - historyWeight;

    // ---- 亮度差异自适应反馈（抑制拖影/闪烁）----
    float currentMaxComp = max(currentSample.x, max(currentSample.y, currentSample.z));
    float historyMaxComp = max(historyColor.x, max(historyColor.y, historyColor.z));
    float3 compressedSource = currentSample / (currentMaxComp + 1.0);
    float3 compressedHistory = historyColor / (historyMaxComp + 1.0);

    float compressedLumaSource = compressedSource.x;
    float compressedLumaHistory = compressedHistory.x;
    float unbiasedDiff = abs(compressedLumaSource - compressedLumaHistory) /
                         max(max(compressedLumaSource, compressedLumaHistory), 0.2);
    float unbiasedWeight = saturate(1.0 - unbiasedDiff);
    float unbiasedWeightSqr = unbiasedWeight * unbiasedWeight;
    float kFeedback = lerp(0.90, 0.95, unbiasedWeightSqr);

    historyWeight = min(historyWeight, float3(kFeedback, kFeedback, kFeedback));
    currentWeight = 1.0 - historyWeight;

    // 应用重投影/遮挡置信度
    historyWeight *= historyValidity;

    float3 weightSum = max(currentWeight + historyWeight, float3(1e-5, 1e-5, 1e-5));
    float3 resultYCoCg = (currentSample * currentWeight + historyColor * historyWeight) / weightSum;
    float3 resultRgb = max(YCoCgToRgb(resultYCoCg), 0.0);

    // Alpha 保留当前帧语义（例如 alpha < 0.5 标记 unlit 图像）
    output.color = float4(resultRgb, currentColor.a);
    output.depth = float4(rawDepth, 0.0, 0.0, 1.0);
    return output;
}
