// Screen-space reflection ray tracing pass.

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
Texture2D gGBufferA;
SamplerState gGBufferASam;
Texture2D gGBufferB;
SamplerState gGBufferBSam;
Texture2D gDepth;
SamplerState gDepthSam;
Texture2D<float2> gDepthRangeTiles;

cbuffer cbSSRParams
{
    float4 TraceParams; // max distance, step length, thickness, max steps
    float4 FadeParams;  // edge fade, max roughness, intensity, binary steps
    float4 HiZParams;   // depth width, height, use Hi-Z, unused
}

float2 ProjectViewPosition(float3 viewPosition)
{
    float4 clip = mul(float4(viewPosition, 1.0), MATRIX_P);
    float2 uv = clip.xy / clip.w * 0.5 + 0.5;
    // 屏幕 UV 与 NDC 的 Y 方向约定相反，统一由全屏三角形模块处理
    return fsScreenUVFlipY(uv);
}

bool IsOutside(float2 uv)
{
    return any(uv <= 0.0) || any(uv >= 1.0);
}

float4 PS(VertexOut input) : SV_Target0
{
    float2 uv = input.texCoord;
    float depth = gDepth.Sample(gDepthSam, uv).r;
#ifdef USE_REVERSE_Z
    if (depth <= 0.00001)
        return 0.0;
#else
    if (depth >= 0.99999)
        return 0.0;
#endif

    float4 packedNormal = gGBufferA.Sample(gGBufferASam, uv);
    // BasePass stores perceptual roughness in GBufferB.b, unlit flag in GBufferB.a.
    float4 packedMR = gGBufferB.Sample(gGBufferBSam, uv);
    if (packedMR.a > 0.99)
        return 0.0;
    float roughness = packedMR.b;
    if (roughness >= FadeParams.y)
        return 0.0;

    float3 viewPosition = ReconstructViewPosition(uv, depth);
    float3 worldNormal = DecodeNormalOctahedron(packedNormal.xyz);
    float3 viewNormal = normalize(mul(worldNormal, (float3x3)MATRIX_V));
    float3 incident = normalize(viewPosition);
    float3 rayDirection = normalize(reflect(incident, viewNormal));

    // In view space visible geometry has z < 0, so a front-facing mirror reflects
    // toward the camera (rayDirection.z > 0). Those rays can hit visible geometry
    // that is closer to the camera; near-plane clipping below guards the projection.

    float maxDistance = TraceParams.x;
    float stepLength = max(TraceParams.y, 0.01);
    float thickness = max(TraceParams.z, 0.001);
    int maxSteps = min((int)TraceParams.w, 256);
    int binarySteps = min((int)FadeParams.w, 8);

    float3 rayStart = viewPosition + viewNormal * 0.03;
    float3 rayStep = rayDirection * stepLength;
    float travelled = 0.0;
    float2 hitUV = 0.0;
    bool hit = false;

    float4 clipStart = mul(float4(rayStart, 1.0), MATRIX_P);
    float4 clipStep = mul(float4(rayStep, 0.0), MATRIX_P);
    float4 clipThickness = mul(float4(0.0, 0.0, thickness, 0.0), MATRIX_P);
    int stepCount = min(maxSteps, (int)floor(maxDistance / stepLength));
    const int blockSize = 8;

    [loop]
    for (int first = 1; first <= stepCount; first += blockSize)
    {
        int last = min(first + blockSize - 1, stepCount);
        float4 firstClip = clipStart + clipStep * first;
        if (firstClip.w <= 0.0)
            break;
        float2 firstUV = fsScreenUVFlipY(firstClip.xy / firstClip.w * 0.5 + 0.5);
        if (IsOutside(firstUV))
            break;

        if (HiZParams.z > 0.0 && last > first)
        {
            float4 lastClip = clipStart + clipStep * last;
            if (lastClip.w > 0.0)
            {
                float2 lastUV = fsScreenUVFlipY(lastClip.xy / lastClip.w * 0.5 + 0.5);
                int2 tile = int2(firstUV * HiZParams.xy) / 16;
                // The projected segment stays in the tile when both endpoints do.
                if (all(tile == int2(lastUV * HiZParams.xy) / 16) && !IsOutside(lastUV))
                {
                    float2 range = gDepthRangeTiles.Load(int3(tile, 0));
                    float4 shiftedFirst = firstClip + clipThickness;
#ifdef USE_REVERSE_Z
                    bool misses = range.x < range.y || lastClip.z > (range.x + 1e-6) * lastClip.w ||
                        (shiftedFirst.w > 0.0 && shiftedFirst.z < (range.y - 1e-6) * shiftedFirst.w);
#else
                    bool misses = range.x > range.y || lastClip.z < (range.x - 1e-6) * lastClip.w ||
                        (shiftedFirst.w > 0.0 && shiftedFirst.z > (range.y + 1e-6) * shiftedFirst.w);
#endif
                    if (misses)
                        continue;
                }
            }
        }

        [loop]
        for (int i = first; i <= last; ++i)
        {
            float4 rayClip = clipStart + clipStep * i;
            if (rayClip.w <= 0.0)
                return 0.0;
            float2 sampleUV = fsScreenUVFlipY(rayClip.xy / rayClip.w * 0.5 + 0.5);
            if (IsOutside(sampleUV))
                return 0.0;

            float sampleDepth = gDepth.SampleLevel(gDepthSam, sampleUV, 0).r;
#ifdef USE_REVERSE_Z
            if (sampleDepth <= 0.00001)
                continue;
#else
            if (sampleDepth >= 0.99999)
                continue;
#endif
            // Reject samples outside the thickness interval in device depth before
            // reconstructing view Z. Keep a margin and confirm hits in view space.
            float rayDelta = rayClip.z - sampleDepth * rayClip.w;
            float shiftedDelta = rayDelta + clipThickness.z - sampleDepth * clipThickness.w;
            float margin = 1e-6 * max(rayClip.w, 1.0);
            if (rayClip.w > 0.0)
            {
#ifdef USE_REVERSE_Z
                if (rayDelta > margin || (rayClip.w + clipThickness.w > 0.0 && shiftedDelta < -margin))
#else
                if (rayDelta < -margin || (rayClip.w + clipThickness.w > 0.0 && shiftedDelta > margin))
#endif
                    continue;
            }

            float3 rayPosition = rayStart + rayStep * i;
            float sceneZ = ReconstructViewPosition(sampleUV, sampleDepth).z;
            float depthDelta = sceneZ - rayPosition.z;
            if (depthDelta >= 0.0 && depthDelta <= thickness)
            {
                float3 front = rayStart + rayStep * (i - 1);
                float3 back = rayPosition;
                [loop]
                for (int j = 0; j < binarySteps; ++j)
                {
                    float3 middle = (front + back) * 0.5;
                    float2 middleUV = ProjectViewPosition(middle);
                    float middleDepth = gDepth.SampleLevel(gDepthSam, middleUV, 0).r;
                    float middleSceneZ = ReconstructViewPosition(middleUV, middleDepth).z;
                    if (middleSceneZ - middle.z >= 0.0)
                        back = middle;
                    else
                        front = middle;
                }
                hitUV = ProjectViewPosition((front + back) * 0.5);
                travelled = stepLength * i;
                if (IsOutside(hitUV))
                    return 0.0;
                hit = true;
                break;
            }
        }
        if (hit)
            break;
    }

    if (!hit)
        return 0.0;

    float2 edgeDistance = min(hitUV, 1.0 - hitUV);
    float edgeFade = saturate(min(edgeDistance.x, edgeDistance.y) / max(FadeParams.x, 0.001));
    float distanceFade = 1.0 - saturate(travelled / maxDistance);
    // 掠射射线深度差较小、命中判定更不稳定，按与视线轴向的夹角对称衰减。
    float angleFade = saturate(abs(rayDirection.z) * 4.0);
    float roughnessFade = 1.0 - saturate(roughness / FadeParams.y);
    float confidence = edgeFade * distanceFade * angleFade * roughnessFade;
    float3 reflection = gSceneColor.SampleLevel(gSceneColorSam, hitUV, 0).rgb;
    // Filter hit color and confidence together so misses do not darken nearby hits.
    return float4(reflection * confidence, confidence);
}
