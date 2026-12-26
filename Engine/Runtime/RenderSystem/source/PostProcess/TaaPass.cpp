//
//  TaaPass.cpp
//  GNXEngine
//
//  时间性抗锯齿（TAA）实现：持久化历史纹理 Ping-Pong + FrameGraph 导入
//

#include "PostProcess/TaaPass.h"
#include "FrameGraph/FrameGraphTexture.h"
#include "FrameGraph/TransientResources.h"
#include "ShaderAssetLoader.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/RenderPass.h"
#include "Runtime/RenderCore/include/RenderEncoder.h"
#include "Runtime/RenderCore/include/TextureFormat.h"
#include "Runtime/BaseLib/include/LogService.h"

USING_NS_RENDERCORE

NS_RENDERSYSTEM_BEGIN

namespace
{
// 与 TAA.shader 中 cbuffer cbTaa 布局一致（std140）
struct CbTaa
{
    float params[4];   // x = width, y = height, z = 1/width, w = 1/height
    float params2[4];  // x = historyValid (1/0)
};
}

TaaPass::TaaPass()
{
}

TaaPass::~TaaPass()
{
}

bool TaaPass::Initialize()
{
    if (mInitialized)
    {
        return true;
    }

    RenderDevicePtr renderDevice = RenderCore::GetRenderDevice();
    if (!renderDevice)
    {
        return false;
    }

    GraphicsShaderInfo shaderInfo = CreateGraphicsShaderInfo("TAA");
    if (!shaderInfo.graphicsShader)
    {
        LOG_ERROR("TaaPass: failed to load TAA shader asset");
        return false;
    }

    // MRT0 = 解析后的 HDR 颜色历史，MRT1 = 当前深度（供下一帧遮挡判定）
    shaderInfo.graphicsPipelineDesc.renderTargetCount = 2;
    shaderInfo.graphicsPipelineDesc.depthStencilDescriptor.depthWriteEnabled = false;
    shaderInfo.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = CompareFunctionAlways;

    mPipeline = renderDevice->CreateGraphicsPipeline(shaderInfo.graphicsPipelineDesc);
    if (!mPipeline)
    {
        LOG_ERROR("TaaPass: failed to create pipeline");
        return false;
    }
    mPipeline->AttachGraphicsShader(shaderInfo.graphicsShader);

    SamplerDesc linearDesc;
    linearDesc.filterMin = MIN_LINEAR;
    linearDesc.filterMag = MAG_LINEAR;
    linearDesc.wrapS = CLAMP_TO_EDGE;
    linearDesc.wrapT = CLAMP_TO_EDGE;
    mLinearClampSampler = renderDevice->CreateSamplerWithDescriptor(linearDesc);

    SamplerDesc pointDesc;
    pointDesc.filterMin = MIN_NEAREST;
    pointDesc.filterMag = MAG_NEAREST;
    pointDesc.wrapS = CLAMP_TO_EDGE;
    pointDesc.wrapT = CLAMP_TO_EDGE;
    mPointClampSampler = renderDevice->CreateSamplerWithDescriptor(pointDesc);

    mTaaUBO = renderDevice->CreateUniformBufferWithSize(sizeof(CbTaa));
    if (mTaaUBO)
    {
        mTaaUBO->SetName("TaaUBO");
    }

    mInitialized = true;
    return true;
}

void TaaPass::ResetHistory()
{
    mHistoryValid = false;
    mHistoryReadIndex = 0;
}

bool TaaPass::EnsureHistory(uint32_t width, uint32_t height)
{
    if (width == 0 || height == 0)
    {
        return false;
    }
    if (mWidth == width && mHeight == height && mHistoryColor[0] && mHistoryColor[1] &&
        mHistoryDepth[0] && mHistoryDepth[1])
    {
        return true;
    }

    RenderDevicePtr renderDevice = RenderCore::GetRenderDevice();
    if (!renderDevice)
    {
        return false;
    }

    const auto usage = TextureUsage::TextureUsageShaderRead | TextureUsage::TextureUsageRenderTarget;
    for (int i = 0; i < 2; ++i)
    {
        mHistoryColor[i] = renderDevice->CreateTexture2D(kTexFormatRGBA16Float, usage, width, height, 1);
        mHistoryDepth[i] = renderDevice->CreateTexture2D(kTexFormatR32Float, usage, width, height, 1);
        if (!mHistoryColor[i] || !mHistoryDepth[i])
        {
            LOG_ERROR("TaaPass: failed to create history textures (%ux%u)", width, height);
            mHistoryColor[0] = mHistoryColor[1] = nullptr;
            mHistoryDepth[0] = mHistoryDepth[1] = nullptr;
            return false;
        }
        mHistoryColor[i]->SetName(i == 0 ? "TAA_HistoryColor0" : "TAA_HistoryColor1");
        mHistoryDepth[i]->SetName(i == 0 ? "TAA_HistoryDepth0" : "TAA_HistoryDepth1");
    }

    mWidth = width;
    mHeight = height;
    ResetHistory();
    return true;
}

TaaPassOutput TaaPass::AddToFrameGraph(
    const std::string& passName,
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const TaaPassParams& params)
{
    TaaPassOutput output;
    if (!mInitialized || !commandBuffer || !mPipeline || !mTaaUBO)
    {
        return output;
    }
    if (!EnsureHistory(params.width, params.height))
    {
        return output;
    }

    const uint32_t writeIndex = 1 - mHistoryReadIndex;
    const uint32_t readIndex = mHistoryReadIndex;

    RenderCore::RCTexture2DPtr readColorTexture = mHistoryColor[readIndex];
    RenderCore::RCTexture2DPtr readDepthTexture = mHistoryDepth[readIndex];
    RenderCore::RCTexture2DPtr writeColorTexture = mHistoryColor[writeIndex];
    RenderCore::RCTexture2DPtr writeDepthTexture = mHistoryDepth[writeIndex];

    auto importTexture = [&](const char* name, RenderCore::RCTexturePtr texture) -> FrameGraphResource
    {
        FrameGraphTexture::Desc desc;
        desc.SetName(name);
        desc.extent = RenderCore::Rect2D{0, 0, (int)params.width, (int)params.height};
        desc.depth = 1;
        desc.format = texture->GetTextureFormat();

        FrameGraphTexture fgTexture;
        fgTexture.texture = texture;
        return frameGraph.Import<FrameGraphTexture>(name, desc, std::move(fgTexture));
    };

    FrameGraphResource readColorResource = importTexture("TAA_ReadHistoryColor", readColorTexture);
    FrameGraphResource readDepthResource = importTexture("TAA_ReadHistoryDepth", readDepthTexture);
    FrameGraphResource writeColorResource = importTexture("TAA_WriteHistoryColor", writeColorTexture);
    FrameGraphResource writeDepthResource = importTexture("TAA_WriteHistoryDepth", writeDepthTexture);

    CbTaa cbTaa = {};
    cbTaa.params[0] = static_cast<float>(params.width);
    cbTaa.params[1] = static_cast<float>(params.height);
    cbTaa.params[2] = 1.0f / static_cast<float>(params.width);
    cbTaa.params[3] = 1.0f / static_cast<float>(params.height);
    cbTaa.params2[0] = mHistoryValid ? 1.0f : 0.0f;
    mTaaUBO->SetData(&cbTaa, 0, sizeof(cbTaa));

    UniformBufferPtr taaUBO = mTaaUBO;
    UniformBufferPtr cameraUBO = params.cameraUBO;
    TextureSamplerPtr linearSampler = mLinearClampSampler;
    TextureSamplerPtr pointSampler = mPointClampSampler;
    GraphicsPipelinePtr pipeline = mPipeline;

    struct TaaPassData
    {
        FrameGraphResource colorTexture = -1;
        FrameGraphResource depthTexture = -1;
        FrameGraphResource readHistoryColor = -1;
        FrameGraphResource readHistoryDepth = -1;
        FrameGraphResource outputColor = -1;
        FrameGraphResource outputDepth = -1;
    };

    auto& passData = frameGraph.AddPass<TaaPassData>(
        passName,
        [=](FrameGraph::Builder& builder, TaaPassData& data)
        {
            data.colorTexture = builder.Read(params.colorTexture,
                (uint32_t)ResourceAccessType::ShaderRead);
            data.depthTexture = builder.Read(params.depthTexture,
                (uint32_t)ResourceAccessType::ShaderRead);
            data.readHistoryColor = builder.Read(readColorResource,
                (uint32_t)ResourceAccessType::ShaderRead);
            data.readHistoryDepth = builder.Read(readDepthResource,
                (uint32_t)ResourceAccessType::ShaderRead);
            data.outputColor = builder.Write(writeColorResource,
                (uint32_t)ResourceAccessType::ColorAttachment);
            data.outputDepth = builder.Write(writeDepthResource,
                (uint32_t)ResourceAccessType::ColorAttachment);
        },
        [commandBuffer, pipeline, taaUBO, cameraUBO, linearSampler, pointSampler,
         width = params.width, height = params.height](
            const TaaPassData& data, FrameGraphPassResources& resources, void*)
        {
            FrameGraphTexture& currentColor = resources.Get<FrameGraphTexture>(data.colorTexture);
            FrameGraphTexture& depthTexture = resources.Get<FrameGraphTexture>(data.depthTexture);
            FrameGraphTexture& readColor = resources.Get<FrameGraphTexture>(data.readHistoryColor);
            FrameGraphTexture& readDepth = resources.Get<FrameGraphTexture>(data.readHistoryDepth);
            FrameGraphTexture& outputColor = resources.Get<FrameGraphTexture>(data.outputColor);
            FrameGraphTexture& outputDepth = resources.Get<FrameGraphTexture>(data.outputDepth);

            if (!currentColor.texture || !depthTexture.texture || !readColor.texture ||
                !readDepth.texture || !outputColor.texture || !outputDepth.texture)
            {
                return;
            }

            float debugColor[4] = {0.9f, 0.2f, 0.8f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);

            RenderPass renderPass;
            renderPass.renderRegion = Rect2D(0, 0, (int)width, (int)height);

            auto colorAttachment = std::make_shared<RenderPassColorAttachment>();
            colorAttachment->texture = outputColor.texture;
            colorAttachment->clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
            colorAttachment->loadOp = ATTACHMENT_LOAD_OP_DONT_CARE;
            colorAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            renderPass.colorAttachments.push_back(colorAttachment);

            auto depthHistoryAttachment = std::make_shared<RenderPassColorAttachment>();
            depthHistoryAttachment->texture = outputDepth.texture;
            depthHistoryAttachment->clearColor = {0.0f, 0.0f, 0.0f, 1.0f};
            depthHistoryAttachment->loadOp = ATTACHMENT_LOAD_OP_DONT_CARE;
            depthHistoryAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            renderPass.colorAttachments.push_back(depthHistoryAttachment);

            RenderEncoderPtr renderEncoder = commandBuffer->CreateRenderEncoder(renderPass);
            if (!renderEncoder)
            {
                return;
            }

            renderEncoder->SetGraphicsPipeline(pipeline);
            renderEncoder->SetFragmentUniformBuffer("cbTaa", taaUBO);
            if (cameraUBO)
            {
                renderEncoder->SetFragmentUniformBuffer("cbPerCamera", cameraUBO);
            }
            renderEncoder->SetFragmentTextureAndSampler("gCurrentColor", currentColor.texture, linearSampler);
            renderEncoder->SetFragmentTextureAndSampler("gHistoryColor", readColor.texture, linearSampler);
            renderEncoder->SetFragmentTextureAndSampler("gDepthTexture", depthTexture.texture, pointSampler);
            // 深度判定必须点采样：线性过滤会在深度不连续处插值出中间深度，造成错误的遮挡判定
            renderEncoder->SetFragmentTextureAndSampler("gPrevDepthTexture", readDepth.texture, pointSampler);

            renderEncoder->DrawPrimitives(PrimitiveMode_TRIANGLES, 0, 3);
            renderEncoder->EndEncode();
        });

    // 本帧输出写入 writeIndex，下一帧从它读取历史
    mHistoryReadIndex = writeIndex;
    mHistoryValid = true;
    mOutputTexture = writeColorTexture;

    output.result = passData.outputColor;
    output.outputTexture = writeColorTexture;
    return output;
}

NS_RENDERSYSTEM_END
