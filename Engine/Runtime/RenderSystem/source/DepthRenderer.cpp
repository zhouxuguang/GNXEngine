//
//  DepthRenderer.cpp
//  GNXEngine
//
//  Created by zhouxuguang on 2025/1/11.
//

#include "DepthRenderer.h"
#include "SceneCullingPass.h"
#include "SceneNode.h"
#include <cmath>
#include <algorithm>
#include <limits>

#include "Runtime/RenderSystem/include/ShaderAssetLoader.h"
#include <tracy/Tracy.hpp>

USING_NS_MATHUTIL

NS_RENDERSYSTEM_BEGIN

DepthRenderer::DepthRenderer(RenderDevice* device) : mDevice(device)
{
    GraphicsShaderInfo shaderInfoDepth = CreateGraphicsShaderInfo("DepthGenerate");
    shaderInfoDepth.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = DepthConfig::GetDefaultDepthCompareFunc();
    mDepthOnlyPipeline = mDevice->CreateGraphicsPipeline(shaderInfoDepth.graphicsPipelineDesc);
    mDepthOnlyPipeline->AttachGraphicsShader(shaderInfoDepth.graphicsShader);

    GraphicsShaderInfo shaderInfoSkinnedDepth = CreateGraphicsShaderInfo("SkinnedDepthGenerate");
    shaderInfoSkinnedDepth.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = DepthConfig::GetDefaultDepthCompareFunc();
    mSkinnedDepthOnlyPipeline = mDevice->CreateGraphicsPipeline(shaderInfoSkinnedDepth.graphicsPipelineDesc);
    mSkinnedDepthOnlyPipeline->AttachGraphicsShader(shaderInfoSkinnedDepth.graphicsShader);

    // Terrain-specific depth PSO (VS reads SSBO + heightmap)
    GraphicsShaderInfo shaderInfoTerrainDepth = CreateGraphicsShaderInfo("TerrainDepth");
    shaderInfoTerrainDepth.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = DepthConfig::GetDefaultDepthCompareFunc();
    mTerrainDepthPipeline = mDevice->CreateGraphicsPipeline(shaderInfoTerrainDepth.graphicsPipelineDesc);
    mTerrainDepthPipeline->AttachGraphicsShader(shaderInfoTerrainDepth.graphicsShader);

    // Terrain Mesh Shader depth PSO (TS culling + MS vertex expansion)
    if (mDevice->GetFeatures().SupportsMeshPipeline())
    {
        GraphicsShaderInfo shaderInfoTerrainMSDepth = CreateGraphicsShaderInfo("TerrainMSDepth");
        shaderInfoTerrainMSDepth.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = DepthConfig::GetDefaultDepthCompareFunc();
        mTerrainDepthMSPipeline = mDevice->CreateGraphicsPipeline(shaderInfoTerrainMSDepth.graphicsPipelineDesc);
        if (mTerrainDepthMSPipeline)
            mTerrainDepthMSPipeline->AttachGraphicsShader(shaderInfoTerrainMSDepth.graphicsShader);
    }
}

DepthRenderer::~DepthRenderer()
{
    // 智能指针会自动释放资源
}

bool DepthRenderer::Initialize(const DepthRenderConfig& config)
{
    if (!mDevice)
    {
        return false;
    }

    mConfig = config;
    mInitialized = true;
    return true;
}

void DepthRenderer::Shutdown()
{
    mDepthOnlyPipeline = nullptr;
    mDeferredGeometryDepthPipeline = nullptr;
    mSkinnedDepthOnlyPipeline = nullptr;
    mTerrainDepthPipeline = nullptr;
    mInitialized = false;
}

void DepthRenderer::UpdateConfig(const DepthRenderConfig& config)
{
    if (config.width != mConfig.width || config.height != mConfig.height ||
        config.depthFormat != mConfig.depthFormat)
    {
        // 需要重新创建纹理
        Shutdown();
        Initialize(config);
    }
}

const DepthRenderConfig& DepthRenderer::GetConfig() const
{
    return mConfig;
}

//=============================================================================
// FrameGraph 渲染函数（推荐接口 - 使用结构化参数）
//=============================================================================

FrameGraphResource DepthRenderer::Render(
    const std::string& passName,
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    DepthRenderParams params,
    const std::string& textureName)
{
    if (!mMaskedDepthPipeline)
    {
        const bool hasMask = std::any_of(params.meshes.staticMeshes.begin(), params.meshes.staticMeshes.end(),
            [](const auto& mesh)
            {
                return std::any_of(mesh.materials.begin(), mesh.materials.end(), [](const auto& material)
                {
                    float enabled = 0.0f;
                    return material && material->GetValue("alphaMask", enabled) && enabled > 0.0f;
                });
            });
        if (hasMask)
        {
            auto shader = CreateGraphicsShaderInfo("DepthGenerateMasked");
            shader.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = DepthConfig::GetDefaultDepthCompareFunc();
            mMaskedDepthPipeline = mDevice->CreateGraphicsPipeline(shader.graphicsPipelineDesc);
            mMaskedDepthPipeline->AttachGraphicsShader(shader.graphicsShader);
        }
    }
    if (!params.meshes.deferredGeometry.empty() && !mDeferredGeometryDepthPipeline)
    {
        GraphicsShaderInfo shader = CreateGraphicsShaderInfo("DeferredGeometryDepth");
        shader.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = DepthConfig::GetDefaultDepthCompareFunc();
        mDeferredGeometryDepthPipeline = mDevice->CreateGraphicsPipeline(shader.graphicsPipelineDesc);
        mDeferredGeometryDepthPipeline->AttachGraphicsShader(shader.graphicsShader);
    }

    // 定义 Pass 数据结构
    struct DepthPassData
    {
        FrameGraphResource depthTexture;
        DepthMeshData meshes;
        DepthUniformData uniforms;
        mathutil::Frustumf frustum;
        const SceneCullingPass* cullPass = nullptr;
    };

    // 添加深度渲染 Pass
    auto& passData = frameGraph.AddPass<DepthPassData>(
        passName,
        [&](FrameGraph::Builder& builder, DepthPassData& data)
        {
            // 创建深度纹理
            FrameGraphTexture::Desc depthDesc;
            depthDesc.SetName(textureName);
            depthDesc.extent = RenderCore::Rect2D{0, 0, (int)params.width, (int)params.height};
            depthDesc.depth = 1;
            depthDesc.format = mConfig.depthFormat;

            data.depthTexture = builder.Create<FrameGraphTexture>(depthDesc.name, depthDesc);
            builder.Write(data.depthTexture, (uint32_t)RenderCore::ResourceAccessType::DepthStencilAttachment);

            // 将本帧的绘制数据转移到 pass，执行时只读取 pass 自有数据。
            data.meshes = std::move(params.meshes);
            data.uniforms = std::move(params.uniforms);
            data.frustum = params.frustum;
            data.cullPass = params.cullPass;
        },
        [this, commandBuffer, width = params.width, height = params.height](
            const DepthPassData& data, FrameGraphPassResources& resources, void* context)
        {
            ZoneScopedN("DepthPrePass");
            RenderSystem::FrameGraphTexture &depthTexture = resources.Get<RenderSystem::FrameGraphTexture>(data.depthTexture);
            
            RenderPass renderPass;
            
            renderPass.renderRegion = Rect2D(0, 0, (int)width, (int)height);
            
            renderPass.depthAttachment = std::make_shared<RenderPassDepthAttachment>();
            renderPass.depthAttachment->texture = depthTexture.texture;
            renderPass.depthAttachment->clearDepth = DepthConfig::GetDefaultClearDepth();
            renderPass.depthAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            
            float color[4] = {1.0, 0.0, 0.0, 1.0};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), color);

            RenderEncoderPtr renderEncoder = commandBuffer->CreateRenderEncoder(renderPass);

            // 渲染静态网格，每个mesh使用自己的objectUBO
            RCBufferPtr indirectBuffer = data.cullPass ? data.cullPass->GetIndirectBuffer() : nullptr;
            if (indirectBuffer)
            {
                // GPU 剔除路径：逐 submesh 间接绘制（instanceCount 由 GPU 决定）
                for (const auto& cmd : data.cullPass->GetDrawCommands())
                {
                    if (!cmd.mesh || !cmd.objectUBO)
                        continue;

                    RenderInfo renderInfo;
                    renderInfo.renderEncoder = renderEncoder;
                    renderInfo.cameraUBO = data.uniforms.cameraUBO;
                    renderInfo.objectUBO = cmd.objectUBO;

                    MeshDrawUtil::DrawMeshDepthOnlyIndirect(*cmd.mesh, cmd.subMeshIndex, renderInfo,
                        cmd.material, mDepthOnlyPipeline, mMaskedDepthPipeline,
                        indirectBuffer, cmd.indirectByteOffset);
                }
            }
            else if (!data.meshes.staticMeshes.empty())
            {
                for (const auto& meshItem : data.meshes.staticMeshes)
                {
                    if (!meshItem.mesh || !meshItem.objectUBO)
                        continue;

                    RenderInfo renderInfo;
                    renderInfo.renderEncoder = renderEncoder;
                    renderInfo.cameraUBO = data.uniforms.cameraUBO;
                    renderInfo.objectUBO = meshItem.objectUBO;
                    renderInfo.materials = meshItem.materials;

                    MeshDrawUtil::DrawMeshDepthOnly(*meshItem.mesh, renderInfo, mDepthOnlyPipeline, mMaskedDepthPipeline);
                }
            }

            if (mDeferredGeometryDepthPipeline)
            {
                for (const auto& draw : data.meshes.deferredGeometry)
                {
                    if (!draw.vertexBuffer || !draw.indexBuffer || !draw.objectUBO || draw.indexCount == 0)
                        continue;
                    renderEncoder->SetGraphicsPipeline(mDeferredGeometryDepthPipeline);
                    renderEncoder->SetVertexUniformBuffer("cbPerCamera", data.uniforms.cameraUBO);
                    renderEncoder->SetVertexUniformBuffer("cbPerObject", draw.objectUBO);
                    renderEncoder->SetVertexBuffer(draw.vertexBuffer, 0, 0);
                    renderEncoder->DrawIndexedPrimitives(PrimitiveMode_TRIANGLES, (int)draw.indexCount,
                        draw.indexBuffer, 0, 0, IndexType_UShort);
                }
            }

            // 不同角色的阴影必须使用各自的骨骼姿势。
            if (!data.meshes.skinnedMeshes.empty())
            {
                for (const auto& meshItem : data.meshes.skinnedMeshes)
                {
                    if (!meshItem.mesh || !meshItem.objectUBO)
                        continue;

                    RenderInfo renderInfo;
                    renderInfo.renderEncoder = renderEncoder;
                    renderInfo.cameraUBO = data.uniforms.cameraUBO;
                    renderInfo.objectUBO = meshItem.objectUBO;
                    renderInfo.skinnedMatrixUBO = meshItem.mesh->GetSkinnedMatrixBuffer();
                    if (!renderInfo.skinnedMatrixUBO)
                        renderInfo.skinnedMatrixUBO = data.uniforms.skinnedMatrixUBO;
                    if (!renderInfo.skinnedMatrixUBO)
                        continue;

                    MeshDrawUtil::DrawSkinnedMeshDepthOnly(*meshItem.mesh, renderInfo, mSkinnedDepthOnlyPipeline);
                }
            }

            // 渲染地形深度（专属渲染路径 - GPU-driven / Mesh Shader）
            if (!data.meshes.terrainItems.empty())
            {
                for (TerrainComponent* terrain : data.meshes.terrainItems)
                {
                    if (!terrain || !terrain->IsInitialized())
                        continue;

                    UniformBufferPtr objectUBO = nullptr;
                    SceneNode* terrainNode = terrain->GetSceneNode();
                    if (terrainNode)
                        objectUBO = terrainNode->GetOrCreateModelUBO(RenderCore::GetRenderDevice());

                    // 注入 Mesh Shader Depth PSO（如果可用）
                    if (mTerrainDepthMSPipeline)
                        terrain->SetTerrainDepthMSPipeline(mTerrainDepthMSPipeline);

                    terrain->RenderDepthOnly(renderEncoder.get(), data.uniforms.cameraUBO, objectUBO, mTerrainDepthPipeline, &data.frustum);
                }
            }
            renderEncoder->EndEncode();
        }
    );

    // 保存资源 ID
    mDepthResource = passData.depthTexture;

    return mDepthResource;
}

NS_RENDERSYSTEM_END
