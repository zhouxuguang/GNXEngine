//
//  SceneCullingPass.h
//  GNXEngine
//
//  静态网格 GPU 两阶段 Hi-Z 遮挡剔除 Pass。
//
//  - CPU 为每个静态 submesh 准备两套间接绘制命令（indexCount/firstIndex/vertexOffset 固定）；
//  - Phase 1（PreDepth 之前）：Compute 用世界空间 AABB 做视锥剔除 + 上一帧 Hi-Z 遮挡测试，
//    结果写入间接命令的 instanceCount（Phase 1 深度只绘制这些早期可见物体）；
//  - 本帧 Phase 1 深度渲染后，由 DepthTexture 生成当前帧 Hi-Z；
//  - Phase 2（BasePass 之前）：Compute 对 Phase 1 被遮挡的物体用当前帧 Hi-Z 复测，
//    合并早期/新可见结果写回同一条间接命令（BasePass 据此绘制）；
//  - 新可见的不透明物体由 BasePass 的 GreaterEqual + depth write PSO 直接补画并写回深度，
//    无需独立二次 PreDepth；alphaMask 材质不参与遮挡剔除，仍用 Equal PSO 保证镂空正确。
//  - 渲染阶段用 DrawIndexedPrimitivesIndirect 逐条提交，instanceCount=0 时自动跳过。
//
//  上一帧 Hi-Z 只用于提前剔除，最终可见性由当前帧 Hi-Z 复测决定，
//  因此 AABB 遮挡测试保守时不会误剔除，最终画面与未剔除时一致。
//

#ifndef GNX_ENGINE_SCENE_CULLING_PASS_H
#define GNX_ENGINE_SCENE_CULLING_PASS_H

#include "Runtime/RenderSystem/include/RSDefine.h"
#include "Runtime/RenderSystem/include/mesh/Mesh.h"
#include "Runtime/RenderSystem/include/Material.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "Runtime/RenderCore/include/CommandBuffer.h"
#include "Runtime/RenderCore/include/RCBuffer.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/RenderCore/include/UniformBuffer.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/MathUtil/include/SimdMath.h"
#include <memory>
#include <vector>

NS_RENDERSYSTEM_BEGIN

// 前置声明（定义于 DepthRenderer.h 与 RenderCore）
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
 * @brief 静态网格 GPU 两阶段 Hi-Z 遮挡剔除 Pass
 *
 * 用法：
 *   1. Initialize() 创建 cull / HiZ 生成 compute pipeline；
 *   2. 每帧在 PreDepth 之前调用 UpdateAndCull(commandBuffer, meshItems, viewProj, width, height)，
 *      完成 Phase 1 剔除与参数/缓冲准备；
 *   3. PreDepth 之后（FrameGraph Pass 内）调用 BuildCurrentHZB(depthTexture) 生成本帧 Hi-Z，
 *      再调用 CullLate() 执行 Phase 2 复测并合并最终可见性；
 *   4. PreDepth 用早期可见结果绘制深度，BasePass 用合并后的结果绘制 G-Buffer（不透明物体写深度）。
 */
class RENDERSYSTEM_API SceneCullingPass
{
public:
    SceneCullingPass();
    ~SceneCullingPass();

    bool Initialize();
    bool IsInitialized() const { return mInitialized; }

    /** 遮挡剔除所需的 Hi-Z 管线与环境开关是否就绪 */
    bool IsOcclusionReady() const
    {
        return mInitialized && mOcclusionEnabled && mHzbPipeline != nullptr &&
               mHzbTextures[0] != nullptr && mHzbTextures[1] != nullptr;
    }

    /**
     * @brief 每帧重建绘制命令并执行 Phase 1 GPU 剔除
     * @param commandBuffer 当前帧命令缓冲（同一缓冲内后续记录绘制命令）
     * @param meshItems     当前帧收集到的静态网格
     * @param viewProj      渲染相机 ViewProj
     * @param width         视口宽度（像素）
     * @param height        视口高度（像素）
     */
    bool UpdateAndCull(CommandBufferPtr commandBuffer,
                       const std::vector<DepthMeshItem>& meshItems,
                       const mathutil::Matrix4x4f& viewProj,
                       uint32_t width, uint32_t height);

    /**
     * @brief 用本帧 Phase 1 深度生成当前帧 Hi-Z（记录 compute 到 commandBuffer）
     */
    void BuildCurrentHZB(CommandBufferPtr commandBuffer, RenderCore::RCTexturePtr depthTexture);

    /**
     * @brief Phase 2：用当前帧 Hi-Z 复测 Phase 1 被遮挡的物体，
     *        把最终可见性合并写回间接命令（记录 compute 到 commandBuffer）
     */
    void CullLate(CommandBufferPtr commandBuffer);

    /** Phase 1 可见 / BasePass 使用的合并间接命令缓冲（Phase 2 已合并新可见结果） */
    RenderCore::RCBufferPtr GetIndirectBuffer() const { return mIndirectBuffer; }
    const std::vector<StaticDrawCommand>& GetDrawCommands() const { return mDrawCommands; }

private:
    void CreateCullPipeline();
    void EnsureBuffers(uint32_t commandCount);
    void EnsureHzbTextures(uint32_t width, uint32_t height);
    void CreateHzbPipeline();
    void FreeGPUResources();

    // 与 shader cbSceneCull 布局一致
    struct cbSceneCull
    {
        mathutil::simd_float4 frustumPlanes[6];
        mathutil::Matrix4x4f prevViewProj;
        mathutil::Matrix4x4f currentViewProj;
        mathutil::simd_float4 prevHzbInfo;   // xy=mip0 尺寸, z=层数, w=有效
        mathutil::simd_float4 curHzbInfo;    // xy=mip0 尺寸, z=层数, w=有效
        uint32_t meshCount;
        uint32_t phase;
        uint32_t viewWidth;
        uint32_t viewHeight;
    };

    static constexpr uint32_t kFrameInFlightCount = 3;

    bool mInitialized = false;
    bool mOcclusionEnabled = true;      // GNX_OCCLUSION_CULL=0 可关闭遮挡（保留视锥剔除）
    uint32_t mFrameIndex = 0;
    uint32_t mActiveFrame = 0;

    ComputePipelinePtr mCullPipeline = nullptr;
    ComputePipelinePtr mHzbPipeline = nullptr;

    // 每帧参数 UBO（Phase 1 / Phase 2 分开，避免同帧覆盖）
    UniformBufferPtr mCullParamsUBOs[kFrameInFlightCount];
    UniformBufferPtr mLateParamsUBOs[kFrameInFlightCount];
    // 世界空间 AABB（前半为 min，后半为 max）
    RCBufferPtr mBoundsBuffers[kFrameInFlightCount];
    // 间接命令缓冲：Early/Phase2 合并为最终可见，供 PreDepth 与 BasePass 复用
    RCBufferPtr mIndirectBuffers[kFrameInFlightCount];
    // 每帧剔除统计计数器（debug / benchmark 回读）
    RCBufferPtr mStatsBuffers[kFrameInFlightCount];
    uint32_t mLastStats[kFrameInFlightCount][5] = {};
    bool mStatsSnapshotValid[kFrameInFlightCount] = {false, false, false};
    // 每帧的命令数（调试回读用）
    uint32_t mCommandCounts[kFrameInFlightCount] = {0, 0, 0};

    // 持久 Hi-Z 历史（ping-pong 两张多 mip R32Float 纹理）
    RenderCore::RCTexturePtr mHzbTextures[2];
    uint32_t mHzbWidth = 0;             // mip0 宽（ceil(viewport/2)）
    uint32_t mHzbHeight = 0;
    uint32_t mHzbLevels = 0;
    uint32_t mHzbViewWidth = 0;
    uint32_t mHzbViewHeight = 0;
    bool mHistoryValid = false;
    int mLastHzbIndex = -1;
    uint32_t mPrevViewWidth = 0;
    uint32_t mPrevViewHeight = 0;
    mathutil::Matrix4x4f mPrevViewProj;

    // 当前帧 Phase 1/2 共享状态
    uint32_t mFrameWidth = 0;
    uint32_t mFrameHeight = 0;
    int mFramePrevHzbIndex = -1;
    int mFrameCurHzbIndex = 0;

    // CPU 侧绘制命令列表（每帧重建，同帧内被渲染阶段消费）
    std::vector<StaticDrawCommand> mDrawCommands;
    // 当前帧间接命令缓冲
    RenderCore::RCBufferPtr mIndirectBuffer;
};

typedef std::shared_ptr<SceneCullingPass> SceneCullingPassPtr;

NS_RENDERSYSTEM_END

#endif /* GNX_ENGINE_SCENE_CULLING_PASS_H */
