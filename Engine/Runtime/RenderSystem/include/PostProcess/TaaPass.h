//
//  TaaPass.h
//  GNXEngine
//
//  时间性抗锯齿（TAA）后处理 Pass
//  原理参考 Mastering Graphics Programming with Vulkan chapter10：
//  历史 Ping-Pong 纹理 + 运动重投影 + 邻域/方差裁剪 + 置信度混合。
//

#ifndef GNX_ENGINE_TAA_PASS_INCLUDE_H
#define GNX_ENGINE_TAA_PASS_INCLUDE_H

#include "../RSDefine.h"
#include "../FrameGraph/FrameGraph.h"
#include "../FrameGraph/FrameGraphTexture.h"
#include "Runtime/RenderCore/include/GraphicsPipeline.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/RenderCore/include/TextureSampler.h"
#include "Runtime/RenderCore/include/UniformBuffer.h"

NS_RENDERSYSTEM_BEGIN

struct TaaPassParams
{
    uint32_t width = 1;
    uint32_t height = 1;

    /// 当前帧 HDR 场景颜色（FrameGraph 资源）
    FrameGraphResource colorTexture = -1;
    /// 当前帧深度（FrameGraph 资源）
    FrameGraphResource depthTexture = -1;

    UniformBufferPtr cameraUBO = nullptr;
};

struct TaaPassOutput
{
    /// 可被后续 Pass 读取的 TAA 输出资源（历史写入纹理）
    FrameGraphResource result = -1;
    /// 对应的输出纹理（供 Present 阶段直接采样）
    RenderCore::RCTexture2DPtr outputTexture = nullptr;
};

class RENDERSYSTEM_API TaaPass
{
public:
    TaaPass();
    ~TaaPass();

    /// 创建管线、采样器与 UBO，可重复调用
    bool Initialize();

    bool IsInitialized() const { return mInitialized; }

    /// 使历史失效（关闭 TAA / 分辨率变化 / 场景切换时调用）
    void ResetHistory();

    /// 把 TAA 解析 Pass 加入 FrameGraph
    TaaPassOutput AddToFrameGraph(
        const std::string& passName,
        FrameGraph& frameGraph,
        RenderCore::CommandBufferPtr commandBuffer,
        const TaaPassParams& params);

    /// 最近一帧 TAA 输出纹理
    RenderCore::RCTexture2DPtr GetOutputTexture() const { return mOutputTexture; }

private:
    bool EnsureHistory(uint32_t width, uint32_t height);

private:
    GraphicsPipelinePtr mPipeline = nullptr;
    TextureSamplerPtr mLinearClampSampler = nullptr;
    TextureSamplerPtr mPointClampSampler = nullptr;
    UniformBufferPtr mTaaUBO = nullptr;

    RenderCore::RCTexture2DPtr mHistoryColor[2];
    RenderCore::RCTexture2DPtr mHistoryDepth[2];
    RenderCore::RCTexture2DPtr mOutputTexture = nullptr;

    uint32_t mHistoryReadIndex = 0;
    uint32_t mWidth = 0;
    uint32_t mHeight = 0;
    bool mHistoryValid = false;
    bool mInitialized = false;
};

typedef std::shared_ptr<TaaPass> TaaPassPtr;

NS_RENDERSYSTEM_END

#endif // GNX_ENGINE_TAA_PASS_INCLUDE_H
