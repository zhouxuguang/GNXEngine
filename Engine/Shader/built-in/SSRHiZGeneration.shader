// Depth ranges above the full-resolution depth buffer used by SSR.
Texture2D<float> srcDepth;
RWTexture2D<float2> dstDepth;

groupshared float2 tileDepth[64];

// Background pixels cannot produce a hit and must not widen the range.
float2 DepthRange(float depth)
{
#ifdef USE_REVERSE_Z
    return depth <= 0.00001 ? float2(0.0, 1.0) : depth.xx;
#else
    return depth >= 0.99999 ? float2(1.0, 0.0) : depth.xx;
#endif
}

float2 MergeDepthRanges(float2 a, float2 b)
{
#ifdef USE_REVERSE_Z
    return float2(max(a.x, b.x), min(a.y, b.y));
#else
    return float2(min(a.x, b.x), max(a.y, b.y));
#endif
}

[numthreads(8, 8, 1)]
void CS(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    uint2 size;
    srcDepth.GetDimensions(size.x, size.y);
    uint2 pixel = group.xy * 16 + thread.xy * 2;
    uint2 limit = size - 1;
    float2 a = DepthRange(srcDepth[min(pixel, limit)]);
    float2 b = DepthRange(srcDepth[min(pixel + uint2(1, 0), limit)]);
    float2 c = DepthRange(srcDepth[min(pixel + uint2(0, 1), limit)]);
    float2 d = DepthRange(srcDepth[min(pixel + uint2(1, 1), limit)]);
    tileDepth[index] = MergeDepthRanges(MergeDepthRanges(a, b), MergeDepthRanges(c, d));
    GroupMemoryBarrierWithGroupSync();
    for (uint stride = 32; stride > 0; stride >>= 1)
    {
        if (index < stride)
            tileDepth[index] = MergeDepthRanges(tileDepth[index], tileDepth[index + stride]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0)
        dstDepth[group.xy] = tileDepth[0];
}
