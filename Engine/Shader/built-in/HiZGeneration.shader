//
//  HiZGeneration.shader
//  GNXEngine
//
//  Hi-Z (Hierarchical Z-Buffer) 生成Compute Shader
//
//  Created by zhouxuguang
//

#include "GNXEngineCommon.hlsl"

// 输入：上一层的深度纹理（Level 0为原始深度缓冲）
Texture2D srcDepth;

// 输出：当前层的Hi-Z纹理（作为UAV）
RWTexture2D<float> dstDepth;

// 线程组大小：8x8，每个线程生成一个目标 texel
[numthreads(8, 8, 1)]
void CS(
    uint3 groupId : SV_GroupID,
    uint3 groupThreadId : SV_GroupThreadID,
    uint3 dispatchThreadId : SV_DispatchThreadID,
    uint groupIndex : SV_GroupIndex)
{
    uint2 dstSize;
    dstDepth.GetDimensions(dstSize.x, dstSize.y);
    uint2 dstPos = dispatchThreadId.xy;
    if (any(dstPos >= dstSize))
        return;

    uint2 srcSize;
    srcDepth.GetDimensions(srcSize.x, srcSize.y);
    uint2 begin = dstPos * 2;
    // 奇数尺寸下，相邻目标 texel 的归一化覆盖范围会共享一个源 texel。
    uint2 end = min(begin + 2 + (srcSize & 1), srcSize);

#ifdef USE_REVERSE_Z
    float result = 1.0f;
#else
    float result = 0.0f;
#endif
    for (uint y = begin.y; y < end.y; ++y)
    {
        for (uint x = begin.x; x < end.x; ++x)
        {
            float depth = srcDepth[uint2(x, y)].r;
#ifdef USE_REVERSE_Z
            result = min(result, depth);
#else
            result = max(result, depth);
#endif
        }
    }
    dstDepth[dstPos] = result;
}

//=============================================================================
// 调试可视化（可选）
//=============================================================================

#ifdef DEBUG_HIZ_VISUALIZATION

// 用于调试：可视化Hi-Z纹理
Texture2D hizTexture : register(t0);
SamplerState hizSampler : register(s1);

struct VSOutput
{
    float4 position : SV_POSITION;
    float2 texcoord : TEXCOORD0;
};

float4 PSMain(VSOutput input) : SV_Target
{
    // 采样Hi-Z纹理
    float depth = hizTexture.Sample(hizSampler, input.texcoord).r;
    
    // 线性化深度用于可视化
    float linearDepth = depth; // 实际应该根据投影矩阵转换
    
    // 转换为灰度颜色
    return float4(linearDepth.xxx, 1.0);
}

#endif // DEBUG_HIZ_VISUALIZATION
