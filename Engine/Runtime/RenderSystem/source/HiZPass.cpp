//
//  HiZPass.cpp
//  GNXEngine
//
//  Hi-Z (Hierarchical Z-Buffer) 生成Pass实现
//
//  Created by zhouxuguang
//

#include "HiZPass.h"
#include "ShaderAssetLoader.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/ComputeEncoder.h"
#include <cmath>
#include <algorithm>
#include <tracy/Tracy.hpp>

USING_NS_RENDERCORE

NS_RENDERSYSTEM_BEGIN

HiZPass::HiZPass()
{
}

HiZPass::~HiZPass()
{
    FreeGPUResources();
}

bool HiZPass::Initialize()
{
    if (mInitialized)
    {
        return true;
    }
    
    // 创建Hi-Z生成Pipeline
    CreateHiZPipeline();
    
    mInitialized = true;
    return true;
}

HiZOutput HiZPass::AddToFrameGraph(
    const std::string& passName,
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const HiZParams& params)
{
    mCommandBuffer = commandBuffer;
    
    // 如果尺寸改变，重新创建Hi-Z纹理
    if (mCurrentWidth != params.width || mCurrentHeight != params.height)
    {
        mCurrentWidth = params.width;
        mCurrentHeight = params.height;
    }
    
    // 计算层级数量
    const uint32_t baseWidth = params.depthRangesForSSR ? (params.width + 15) / 16 : std::max(params.width / 2, 1u);
    const uint32_t baseHeight = params.depthRangesForSSR ? (params.height + 15) / 16 : std::max(params.height / 2, 1u);
    mHiZLevels = params.depthRangesForSSR ? 1 : CalculateNumLevels(baseWidth, baseHeight);
    if (params.depthRangesForSSR && !mSSRHiZPipeline)
    {
        auto shader = LoadShaderAsset("SSRHiZGeneration");
        if (!shader.computeShader)
            return {};
        mSSRHiZPipeline = GetRenderDevice()->CreateComputePipeline(*shader.computeShader);
        if (!mSSRHiZPipeline)
            return {};
    }
    
    // 定义Pass数据
    struct HiZPassData
    {
        FrameGraphResource depthInput;
        FrameGraphResource hiZOutput;
        uint32_t numLevels;
    };
    
    // 添加Compute Pass到FrameGraph
    const auto& data = frameGraph.AddPass<HiZPassData>(
        passName,
        // Setup阶段：声明资源读写
        [&](FrameGraph::Builder& builder, HiZPassData& passData) 
        {
            // 读取深度缓冲
            passData.depthInput = builder.Read(
                params.depthTexture,
                (uint32_t)ResourceAccessType::ShaderRead
            );
            
            // 创建Hi-Z纹理输出
            FrameGraphTexture::Desc hiZDesc;
            hiZDesc.SetName(passName + "_HiZ");
            hiZDesc.extent.offsetX = 0;
            hiZDesc.extent.offsetY = 0;
            hiZDesc.extent.width = baseWidth;
            hiZDesc.extent.height = baseHeight;
            hiZDesc.format = params.depthRangesForSSR ? RenderCore::kTexFormatRG32Float : RenderCore::kTexFormatR32Float;
            hiZDesc.numMipLevels = mHiZLevels;
            hiZDesc.layers = 1;
            
            passData.hiZOutput = builder.Create<FrameGraphTexture>(passName + "_HiZ", hiZDesc);
            
            // 写入Hi-Z纹理
            passData.hiZOutput = builder.Write(
                passData.hiZOutput,
                (uint32_t)ResourceAccessType::ComputeShaderWrite
            );
            
            passData.numLevels = mHiZLevels;
            
            if (!params.depthRangesForSSR)
                builder.SetSideEffect();
        },
        // Execute阶段：执行Compute Shader
        [=](const HiZPassData& passData, FrameGraphPassResources& resources, void* context)
        {
            ZoneScopedN("HiZPass");
            float debugColor[4] = {1.0f, 1.0f, 0.0f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);
            
            // 获取资源
            auto depthTexture = resources.Get<FrameGraphTexture>(passData.depthInput).texture;
            auto hiZTexture = resources.Get<FrameGraphTexture>(passData.hiZOutput).texture;
            
            if (!depthTexture || !hiZTexture)
            {
                return;
            }
            
            // 创建Compute Encoder
            ComputeEncoderPtr computeEncoder = mCommandBuffer->CreateComputeEncoder();
            if (!computeEncoder)
            {
                return;
            }
            
            if (params.depthRangesForSSR)
            {
                computeEncoder->SetComputePipeline(mSSRHiZPipeline);
                computeEncoder->SetTexture("srcDepth", depthTexture, 0);
                computeEncoder->SetOutTexture("dstDepth", hiZTexture, 0);
                computeEncoder->Dispatch(baseWidth, baseHeight, 1);
                computeEncoder->EndEncode();
                return;
            }

            computeEncoder->SetComputePipeline(mHiZPipeline);
            
            uint32_t groupSizeX;
            uint32_t groupSizeY;
            uint32_t groupSizeZ;
            mHiZPipeline->GetThreadGroupSizes(groupSizeX, groupSizeY, groupSizeZ);
            
            // 生成每一层Hi-Z
            uint32_t levelWidth = baseWidth;
            uint32_t levelHeight = baseHeight;
            
            for (uint32_t level = 0; level < passData.numLevels; ++level)
            {
                // 设置输入纹理
                if (level == 0)
                {
                    // 第一层：从原始深度缓冲采样
                    computeEncoder->SetTexture("srcDepth", depthTexture, 0);
                }
                else
                {
                    // 后续层：从上一层的Hi-Z采样
                    computeEncoder->SetTexture("srcDepth", hiZTexture, level - 1);
                }
                
                // 设置输出纹理（当前层）
                computeEncoder->SetOutTexture("dstDepth", hiZTexture, level);
                
                // 计算Dispatch大小
                uint32_t groupX = (levelWidth + groupSizeX - 1) / groupSizeX;
                uint32_t groupY = (levelHeight + groupSizeY - 1) / groupSizeY;

				// Read barrier：保证下一层dispatch能正确读到写入的数据
				mCommandBuffer->ResourceBarrier(hiZTexture, ResourceAccessType::ComputeShaderRead);
                
                // 执行Compute Shader
                computeEncoder->Dispatch(groupX, groupY, 1);
                
                // 内存屏障：确保当前层（level）的写入完成，才能被下一层（level+1）读取
                // Write barrier：保证storage image写入完成
                mCommandBuffer->ResourceBarrier(hiZTexture, ResourceAccessType::ComputeShaderWrite);
                
                // 准备下一层
                levelWidth = std::max(levelWidth / 2, 1u);
                levelHeight = std::max(levelHeight / 2, 1u);
            }
            
            computeEncoder->EndEncode();
        }
    );
    
    HiZOutput output;
    output.hiZTexture = data.hiZOutput;
    output.numLevels = data.numLevels;
    
    return output;
}

void HiZPass::CreateHiZPipeline()
{
    // 加载Hi-Z生成Shader
    ShaderAssetString shaderAsset = LoadShaderAsset("HiZGeneration");
    
    // 使用加载的Shader
    mHiZPipeline = GetRenderDevice()->CreateComputePipeline(
        *shaderAsset.computeShader
    );
}

uint32_t HiZPass::CalculateNumLevels(uint32_t width, uint32_t height) const
{
    uint32_t levels = 0;
    uint32_t w = width / 2;
    uint32_t h = height / 2;
    
    // 持续降采样直到达到最小尺寸（2x2或更小）
    while (w >= 2 && h >= 2 && levels < kMaxHiZLevels)
    {
        levels++;
        w /= 2;
        h /= 2;
    }
    
    // 确保至少有一层
    return std::max(levels, 1u);
}

void HiZPass::FreeGPUResources()
{
    mHiZPipeline.reset();
    mSSRHiZPipeline.reset();
    
    mHiZLevels = 0;
    mInitialized = false;
}

NS_RENDERSYSTEM_END
