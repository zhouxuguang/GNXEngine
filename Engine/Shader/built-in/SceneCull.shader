// GPU 两阶段 Hi-Z 遮挡剔除（静态网格）。
//
// 两阶段流程（参考 GPU-Driven Rendering Pipelines, SIGGRAPH 2015）：
//   Phase 1（phase=0）：视锥测试 + 对上一帧 HZB 做遮挡测试，结果写入 gIndirectEarly；
//                      被上一帧遮挡的物体留给 Phase 2。
//   Phase 2（phase=1）：用本帧 Phase 1 深度构建的 HZB 复测 Phase 1 被遮挡的物体，
//                      结果合并进 gIndirectEarly（BasePass 复用），仅新可见的写入
//                      gIndirectLate（供延迟 DepthPass 绘制）。
// 上一帧 HZB 只负责提前剔除，最终可见性始终由本帧 HZB 复测决定，因此不会误剔除。
//
// HZB 布局：mip0 尺寸为 ceil(viewport/2)，mip m 每个 texel 覆盖完整分辨率
// 2^(m+1) x 2^(m+1) 像素；Reverse-Z 下 HZB 存 tile 内最小深度（最远遮挡深度）。

#include "Culling.hlsl"
#include "Surface/IndexedDrawCommand.hlsl"

// 与 C++ SceneCullingPass::cbSceneCull 布局保持一致。
cbuffer cbSceneCull
{
    float4 frustumPlanes[6];   // 已归一化的当前帧视锥体 6 平面
    float4x4 prevViewProj;     // 上一帧 ViewProj（Phase 1 投影到上一帧屏幕空间）
    float4x4 currentViewProj;  // 当前帧 ViewProj（Phase 2 投影到当前屏幕空间）
    float4 prevHzbInfo;        // xy = mip0 尺寸, z = mip 层数, w = 有效标志
    float4 curHzbInfo;         // xy = mip0 尺寸, z = mip 层数, w = 有效标志
    uint meshCount;            // 需要剔除的绘制命令数量
    uint phase;                // 0 = Phase 1（上一帧 HZB），1 = Phase 2（本帧 HZB）
    uint viewWidth;            // 该阶段对应的视口宽度
    uint viewHeight;           // 该阶段对应的视口高度
};

// 世界空间 AABB：[0, meshCount) 为 min.xyz（w=1 表示不参与遮挡剔除，如 alphaMask 材质），
// [meshCount, 2*meshCount) 为 max.xyz。
StructuredBuffer<float4> gBounds;

// 间接绘制命令数组（长度 meshCount）：CPU 预填 indexCount/firstIndex/vertexOffset，
// GPU 覆写 instanceCount（0 = 剔除，1 = 可见）。
// Phase 1 写入早期可见；Phase 2 合并为最终可见（BasePass 使用）。
RWStructuredBuffer<IndexedDrawCommand> gIndirectArgs;
// 统计计数器：[0]=视锥内, [1]=Phase1 可见, [2]=Phase2 复测数, [3]=Phase2 可见, [4]=总处理数
RWStructuredBuffer<uint> gStats;

// 深度金字塔（R32Float 全 mip 视图，按 mip 采样）。
Texture2D<float> gHiZ;

static const float kOcclusionDepthBias = 1e-5;

// 投影 AABB 到指定相机的屏幕空间，并用 HZB 做保守遮挡测试。
// 返回 true 表示可保守判定为完全遮挡；任何不确定情况（跨越近平面/完全离屏）都返回 false。
bool IsAABBOccludedFromHZB(float3 aabbMin, float3 aabbMax, float4x4 viewProj, float4 hzbInfo)
{
    if (hzbInfo.w < 0.5)
        return false;

    const float3 corners[8] = {
        float3(aabbMin.x, aabbMin.y, aabbMin.z), float3(aabbMax.x, aabbMin.y, aabbMin.z),
        float3(aabbMin.x, aabbMax.y, aabbMin.z), float3(aabbMax.x, aabbMax.y, aabbMin.z),
        float3(aabbMin.x, aabbMin.y, aabbMax.z), float3(aabbMax.x, aabbMin.y, aabbMax.z),
        float3(aabbMin.x, aabbMax.y, aabbMax.z), float3(aabbMax.x, aabbMax.y, aabbMax.z),
    };

    float2 ndcMin = float2(1e30, 1e30);
    float2 ndcMax = float2(-1e30, -1e30);
#ifdef USE_REVERSE_Z
    float nearestDepth = 0.0;   // Reverse-Z：值越大越近
#else
    float nearestDepth = 1.0;   // 传统 Z：值越小越近
#endif
    [unroll]
    for (int i = 0; i < 8; ++i)
    {
        const float4 clip = mul(float4(corners[i], 1.0), viewProj);
        // 顶点在相机后方/近平面附近：无法可靠投影，保守视为不可剔除。
        if (clip.w <= 1e-4)
            return false;
        const float3 ndc = clip.xyz / clip.w;
        // 跨越近/远平面同样保守跳过。
        if (ndc.z < 0.0 || ndc.z > 1.0)
            return false;
        ndcMin = min(ndcMin, ndc.xy);
        ndcMax = max(ndcMax, ndc.xy);
#ifdef USE_REVERSE_Z
        nearestDepth = max(nearestDepth, ndc.z);
#else
        nearestDepth = min(nearestDepth, ndc.z);
#endif
    }

    // NDC -> 像素（纹理 v=0 在屏幕顶部，对应 NDC y=+1）。
    const float fw = (float)viewWidth;
    const float fh = (float)viewHeight;
    const float2 pixelMin = float2((ndcMin.x * 0.5 + 0.5) * fw, (0.5 - ndcMax.y * 0.5) * fh);
    const float2 pixelMax = float2((ndcMax.x * 0.5 + 0.5) * fw, (0.5 - ndcMin.y * 0.5) * fh);

    // 向外扩 1 像素抵消投影精度误差，再裁剪到视口范围。
    int2 lo = int2(floor(pixelMin)) - 1;
    int2 hi = int2(ceil(pixelMax)) + 1;
    lo = max(lo, int2(0, 0));
    hi = min(hi, int2((int)viewWidth - 1, (int)viewHeight - 1));
    if (lo.x > hi.x || lo.y > hi.y)
        return false;

    const uint widthPx = (uint)(hi.x - lo.x + 1);
    const uint heightPx = (uint)(hi.y - lo.y + 1);
    const uint dim = max(widthPx, heightPx);

    // 选择最小的 mip 层级，使矩形在每个轴上至多覆盖 2 个 texel。
    const uint mipCount = max((uint)hzbInfo.z, 1u);
    uint level = 0;
    while (level + 1 < mipCount && (1u << (level + 1)) < dim)
        ++level;

    const uint block = 1u << (level + 1);
    const uint mipW = max((uint)hzbInfo.x >> level, 1u);
    const uint mipH = max((uint)hzbInfo.y >> level, 1u);
    const uint tx0 = min((uint)lo.x / block, mipW - 1);
    const uint tx1 = min((uint)hi.x / block, mipW - 1);
    const uint ty0 = min((uint)lo.y / block, mipH - 1);
    const uint ty1 = min((uint)hi.y / block, mipH - 1);

#ifdef USE_REVERSE_Z
    float tileDepth = 1.0;
    for (uint ty = ty0; ty <= ty1; ++ty)
        for (uint tx = tx0; tx <= tx1; ++tx)
            tileDepth = min(tileDepth, gHiZ.Load(int3(tx, ty, level)));
    // HZB 存 tile 内最远遮挡深度（min）；它仍近于 AABB 最近点 => 完全遮挡。
    return tileDepth > nearestDepth + kOcclusionDepthBias;
#else
    float tileDepth = 0.0;
    for (uint ty = ty0; ty <= ty1; ++ty)
        for (uint tx = tx0; tx <= tx1; ++tx)
            tileDepth = max(tileDepth, gHiZ.Load(int3(tx, ty, level)));
    // 传统 Z：HZB 存 tile 内最远深度（max）；它仍远于 AABB 最近点 => 完全遮挡。
    return tileDepth < nearestDepth - kOcclusionDepthBias;
#endif
}

[numthreads(64, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    const uint idx = id.x;
    if (idx >= meshCount)
        return;

    const float4 minData = gBounds[idx];
    const float3 aabbMin = minData.xyz;
    const float3 aabbMax = gBounds[meshCount + idx].xyz;
    const bool inFrustum = AABBInFrustum(aabbMin, aabbMax, frustumPlanes);
    // minData.w > 0.5：alphaMask 材质依赖 PreDepth Equal 测试实现镂空，不参与遮挡剔除。
    const bool occlusionCullable = minData.w < 0.5;

    if (phase == 0)
    {
        bool earlyVisible = inFrustum;
        if (earlyVisible && occlusionCullable && prevHzbInfo.w > 0.5)
        {
            const bool occluded = IsAABBOccludedFromHZB(aabbMin, aabbMax, prevViewProj, prevHzbInfo);
            if (occluded)
                earlyVisible = false;
        }
        gIndirectArgs[idx].instanceCount = earlyVisible ? 1u : 0u;

        InterlockedAdd(gStats[4], 1u);
        if (inFrustum)
            InterlockedAdd(gStats[0], 1u);
        if (earlyVisible)
            InterlockedAdd(gStats[1], 1u);
    }
    else
    {
        const uint earlyVisible = gIndirectArgs[idx].instanceCount;
        bool lateVisible = false;
        if (inFrustum && earlyVisible == 0)
        {
            InterlockedAdd(gStats[2], 1u);
            if (curHzbInfo.w > 0.5)
            {
                const bool occluded = IsAABBOccludedFromHZB(aabbMin, aabbMax, currentViewProj, curHzbInfo);
                lateVisible = !occluded;
            }
            else
            {
                // 本帧 HZB 不可用时保守补画，保证不漏画。
                lateVisible = true;
            }
        }
        // 合并本帧最终可见性：BasePass 直接按该列表绘制，并负责写入延迟补画物体的深度。
        gIndirectArgs[idx].instanceCount = (earlyVisible != 0 || lateVisible) ? 1u : 0u;
        if (lateVisible)
            InterlockedAdd(gStats[3], 1u);
    }
}
