// GPU 视锥体剔除（静态网格）Compute Shader。
// 对每个绘制命令（一个 submesh）做 AABB vs 视锥体 6 平面测试，
// 结果写回间接绘制命令的 instanceCount（0 = 剔除，1 = 可见）。
// 保守剔除：只有当 AABB 完全在视锥体外时才剔除，因此不会误剔除。

#include "Culling.hlsl"
#include "Surface/IndexedDrawCommand.hlsl"

// 与 C++ SceneCullingPass::cbSceneCull 布局保持一致。
cbuffer cbSceneCull
{
    float4 frustumPlanes[6];   // 已归一化的视锥体 6 平面
    uint   meshCount;          // 需要剔除的绘制命令数量
    uint   pad0;
    uint   pad1;
    uint   pad2;
};

// 每个绘制命令对应的世界空间 AABB（min.xyz / max.xyz，w 未使用）。
StructuredBuffer<float4> gBoundsMin;
StructuredBuffer<float4> gBoundsMax;

// 间接绘制命令数组：CPU 预填 indexCount/firstIndex/vertexOffset，
// GPU 只覆写 instanceCount。
RWStructuredBuffer<IndexedDrawCommand> gIndirectArgs;

[numthreads(64, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    uint idx = id.x;
    if (idx >= meshCount)
        return;

    float3 aabbMin = gBoundsMin[idx].xyz;
    float3 aabbMax = gBoundsMax[idx].xyz;

    gIndirectArgs[idx].instanceCount = AABBInFrustum(aabbMin, aabbMax, frustumPlanes) ? 1u : 0u;
}
