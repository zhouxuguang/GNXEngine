//
//  SceneCullingPass.h
//  GNXEngine
//
//  静态网格 GPU 视锥体剔除 Pass。
//
//  - CPU 为每个静态 submesh 准备一条间接绘制命令（indexCount/firstIndex/vertexOffset 固定）；
//  - Compute Shader 用世界空间 AABB 做保守视锥体剔除，把结果写回命令的 instanceCount（0/1）；
//  - 渲染阶段用 DrawIndexedPrimitivesIndirect 逐条提交，instanceCount=0 时自动跳过。
//
//  由于 AABB 视锥体测试是保守的（只有 AABB 完全在视锥体外才剔除），
//  因此剔除后画面与未剔除时完全一致，不会误剔除。
//

#ifndef GNX_ENGINE_SCENE_CULLING_PASS_H
#define GNX_ENGINE_SCENE_CULLING_PASS_H

#include "Runtime/RenderSystem/include/RSDefine.h"
#include "Runtime/RenderSystem/include/mesh/Mesh.h"
#include "Runtime/RenderSystem/include/Material.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"
#include "Runtime/RenderCore/include/RCBuffer.h"
#include "Runtime/RenderCore/include/UniformBuffer.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/MathUtil/include/SimdMath.h"
#include <memory>
#include <vector>

NS_RENDERSYSTEM_BEGIN

// 前置声明（定义于 DepthRenderer.h）
struct DepthMeshItem;

/**
 * @brief 单个静态 submesh 的间接绘制命令（CPU 侧描述）
 */
struct StaticDrawCommand
{
    MeshPtr mesh;                    // 网格
    int subMeshIndex = 0;            // 该 mesh 内的 submesh 索引
    UniformBufferPtr objectUBO;      // 该节点对应的 cbPerObject
    MaterialPtr material;            // 该 submesh 的材质（可能为 null）
    uint32_t indirectByteOffset = 0; // 间接命令缓冲中的字节偏移
    bool useVT = false;              // 该 mesh 是否含 VirtualTexturePBR 材质（决定 G-Buffer PSO）
};

/**
 * @brief 静态网格 GPU 视锥体剔除 Pass
 *
 * 用法：
 *   1. Initialize() 创建 compute pipeline；
 *   2. 每帧在 PreDepth 之前调用 UpdateAndCull(commandBuffer, meshItems, viewProj)，
 *      内部完成绘制命令重建、AABB 上传、compute 分发与 barrier；
 *   3. 渲染阶段通过 GetDrawCommands() / GetIndirectBuffer() 逐条间接绘制。
 */
class RENDERSYSTEM_API SceneCullingPass
{
public:
    SceneCullingPass();
    ~SceneCullingPass();

    bool Initialize();
    bool IsInitialized() const { return mInitialized; }

    /**
     * @brief 每帧重建绘制命令并执行 GPU 剔除
     * @param commandBuffer 当前帧命令缓冲（同一缓冲内后续记录绘制命令）
     * @param meshItems     当前帧收集到的静态网格
     * @param viewProj      渲染相机 ViewProj（用于提取视锥体平面）
     */
    bool UpdateAndCull(CommandBufferPtr commandBuffer,
                       const std::vector<DepthMeshItem>& meshItems,
                       const mathutil::Matrix4x4f& viewProj);

    const std::vector<StaticDrawCommand>& GetDrawCommands() const { return mDrawCommands; }
    RCBufferPtr GetIndirectBuffer() const { return mIndirectBuffer; }

private:
    void CreateCullPipeline();
    void EnsureBuffers(uint32_t commandCount);
    void FreeGPUResources();

    // 与 shader cbSceneCull 布局一致
    struct cbSceneCull
    {
        mathutil::simd_float4 frustumPlanes[6];
        uint32_t meshCount;
        uint32_t pad0;
        uint32_t pad1;
        uint32_t pad2;
    };

    static constexpr uint32_t kFrameInFlightCount = 3;

    bool mInitialized = false;
    uint32_t mFrameIndex = 0;

    ComputePipelinePtr mCullPipeline = nullptr;

    // 每帧参数 UBO（视锥体平面 + 命令数）
    UniformBufferPtr mCullParamsUBOs[kFrameInFlightCount];
    // 世界空间 AABB（min/max，各一条 float4 数组）
    RCBufferPtr mBoundsMinBuffers[kFrameInFlightCount];
    RCBufferPtr mBoundsMaxBuffers[kFrameInFlightCount];
    // 间接命令缓冲（GPU 写 instanceCount，渲染阶段读取）
    RCBufferPtr mIndirectBuffers[kFrameInFlightCount];
    // 每帧的命令数（调试回读用）
    uint32_t mCommandCounts[kFrameInFlightCount] = {0, 0, 0};

    // CPU 侧绘制命令列表（每帧重建，同帧内被渲染阶段消费）
    std::vector<StaticDrawCommand> mDrawCommands;
    // 当前帧间接命令缓冲
    RCBufferPtr mIndirectBuffer;
};

typedef std::shared_ptr<SceneCullingPass> SceneCullingPassPtr;

NS_RENDERSYSTEM_END

#endif /* GNX_ENGINE_SCENE_CULLING_PASS_H */
