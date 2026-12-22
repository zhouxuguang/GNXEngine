//
//  MeshDrawUtil.cpp
//  rendersystem
//
//  Created by zhouxuguang on 2024/5/3.
//

#include "MeshDrawUtil.h"

//foe test
#include "ImageTextureUtil.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "RenderEngine.h"
#include <vector>

RCTextureCubePtr envMap = nullptr;
RCTextureCubePtr envMapIrradiance = nullptr;
TextureSamplerPtr cubeSampler = nullptr;
RCTexture2DPtr brdfMap = nullptr;

// 采样器缓存 - 用于复用相同配置的采样器
static std::vector<std::pair<SamplerDesc, TextureSamplerPtr>> gSamplerCache;

NS_RENDERSYSTEM_BEGIN

// 获取或创建采样器（根据SamplerDesc复用）
static TextureSamplerPtr GetOrCreateSampler(const SamplerDesc& desc)
{
    for (auto& [d, sampler] : gSamplerCache)
    {
        if (d == desc)
            return sampler;
    }
    
    auto sampler = GetRenderDevice()->CreateSamplerWithDescriptor(desc);
    gSamplerCache.emplace_back(desc, sampler);
    return sampler;
}


void MeshDrawUtil::DrawMesh(const Mesh& mesh, const RenderInfo& renderInfo)
{    
    if (!cubeSampler)
    {
        SamplerDesc sampleDes;
        sampleDes.filterMip = MIN_LINEAR_MIPMAP_LINEAR;
        sampleDes.maxLod = 8;
        cubeSampler = GetRenderDevice()->CreateSamplerWithDescriptor(sampleDes);
    }
    
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    
    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();
    
    for (int n = 0; n < mesh.GetSubMeshCount(); n ++)
    {
        // 当只有一个材质但有多个submesh时（如地形LOD），所有submesh共用该材质
        int matIdx = (renderInfo.materials.size() == 1) ? 0 : n;
        renderEncoder->SetGraphicsPipeline(renderInfo.materials[matIdx]->GetPSO());
        
        renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);
        renderEncoder->SetVertexUniformBuffer("LightInfo", renderInfo.lightUBO);
        
        renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        renderEncoder->SetFragmentUniformBuffer("LightInfo", renderInfo.lightUBO);
        
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelNormal].offset, 1);
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTangent].offset, 2);
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 3);
        
        MaterialPtr material = renderInfo.materials[matIdx];
        assert(material);
        
        TextureSamplerPtr textureSampler = mesh.GetSampler();
        
        //这里感觉采样器和纹理封装在一个对象里面会比较方便
        renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", material->GetTexture("diffuseTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gNormalMap", material->GetTexture("normalTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gMetalRoughMap", material->GetTexture("roughnessTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gEmissiveMap", material->GetTexture("emissiveTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gAmbientMap", material->GetTexture("ambientTexture"), textureSampler);
        
        renderEncoder->SetFragmentTextureAndSampler("texEnvMap", envMap, cubeSampler);
        renderEncoder->SetFragmentTextureAndSampler("texEnvMapIrradiance", envMapIrradiance, cubeSampler);
        renderEncoder->SetFragmentTextureAndSampler("texBRDF_LUT", brdfMap, textureSampler);
        
        const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);
        
        renderEncoder->DrawIndexedPrimitives(PrimitiveMode_TRIANGLES, (int)subInfo.indexCount, indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
        
    }
}

void MeshDrawUtil::DrawSkinnedMesh(const SkinnedMesh& mesh, const RenderInfo& renderInfo, bool isCPUSkin)
{
    if (!cubeSampler)
    {
        SamplerDesc sampleDes;
        sampleDes.filterMip = MIN_LINEAR_MIPMAP_LINEAR;
        sampleDes.maxLod = 8;
        cubeSampler = GetRenderDevice()->CreateSamplerWithDescriptor(sampleDes);
    }
    
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    
    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();
    
    for (int n = 0; n < mesh.GetSubMeshCount(); n ++)
    {
        renderEncoder->SetGraphicsPipeline(renderInfo.materials[n]->GetPSO());
        
		renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
		renderEncoder->SetFragmentUniformBuffer("cbLighting", renderInfo.lightUBO);
        
        if (isCPUSkin)
        {
			renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
			renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);
			renderEncoder->SetVertexUniformBuffer("cbLighting", renderInfo.lightUBO);
			
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelNormal].offset, 1);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTangent].offset, 2);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 3);
        }
        else
        {
			renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
			renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);
			renderEncoder->SetVertexUniformBuffer("cbLighting", renderInfo.lightUBO);
            renderEncoder->SetVertexUniformBuffer("cbSkinned", renderInfo.skinnedMatrixUBO);
            
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelNormal].offset, 1);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTangent].offset, 2);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 3);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelBoneIndex].offset, 4);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelWeight].offset, 5);
        }
        
        MaterialPtr material = renderInfo.materials[n];
        assert(material);
        
        TextureSamplerPtr textureSampler = mesh.GetSampler();
        
        //这里感觉采样器和纹理封装在一个对象里面会比较方便
        renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", material->GetTexture("diffuseTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gNormalMap", material->GetTexture("normalTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gMetalRoughMap", material->GetTexture("roughnessTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gEmissiveMap", material->GetTexture("emissiveTexture"), textureSampler);
        renderEncoder->SetFragmentTextureAndSampler("gAmbientMap", material->GetTexture("ambientTexture"), textureSampler);
        
        renderEncoder->SetFragmentTextureAndSampler("texEnvMap", envMap, cubeSampler);
        renderEncoder->SetFragmentTextureAndSampler("texEnvMapIrradiance", envMapIrradiance, cubeSampler);
        renderEncoder->SetFragmentTextureAndSampler("texBRDF_LUT", brdfMap, textureSampler);
        
        const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);
        
        renderEncoder->DrawIndexedPrimitives(PrimitiveMode_TRIANGLES, (int)subInfo.indexCount, indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
        
    }
}

//=============================================================================
// 深度渲染优化 - 只绑定位置属性，不拷贝数据
//=============================================================================

void MeshDrawUtil::DrawMeshDepthOnly(const Mesh& mesh, const RenderInfo& renderInfo, GraphicsPipelinePtr depthPSO,
                                    GraphicsPipelinePtr maskedDepthPSO)
{
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    assert(depthPSO);
    
    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();
    
    // 检查是否有位置数据
    if (!mesh.HasChannel(kShaderChannelPosition))
    {
        return;
    }
    
    for (int n = 0; n < mesh.GetSubMeshCount(); n++)
    {
        const TextureSlot* mask = nullptr;
        const size_t materialIndex = renderInfo.materials.size() == 1 ? 0 : n;
        if (maskedDepthPSO && mesh.HasChannel(kShaderChannelTexCoord0) &&
            materialIndex < renderInfo.materials.size())
        {
            const auto& material = renderInfo.materials[materialIndex];
            float alphaMask = 0.0f;
            if (material && material->GetValue("alphaMask", alphaMask) && alphaMask > 0.0f)
                mask = material->GetTextureSlot("diffuseTexture");
        }
        renderEncoder->SetGraphicsPipeline(mask ? maskedDepthPSO : depthPSO);
        if (mask)
        {
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 1);
            renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", mask->texture,
                                                        GetOrCreateSampler(mask->samplerDesc));
        }
        
        // 只设置必要的uniform
        renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);
        
        renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        
        // 【关键优化】只绑定位置属性，跳过法线、纹理坐标等
        // GPU只读取位置数据，减少内存带宽和顶点着色器的工作量
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
        
        const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);
        
        // 绘制
        renderEncoder->DrawIndexedPrimitives(subInfo.topology, (int)subInfo.indexCount, indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
    }
}

void MeshDrawUtil::DrawSkinnedMeshDepthOnly(const SkinnedMesh& mesh, const RenderInfo& renderInfo, GraphicsPipelinePtr depthPSO)
{
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    assert(depthPSO);
    
    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();
    
    // 检查是否有必要的数据
    if (!mesh.HasChannel(kShaderChannelPosition))
    {
        return;
    }
    
    // 检查是否是GPU蒙皮
    bool hasBoneData = mesh.HasChannel(kShaderChannelBoneIndex) && 
                       mesh.HasChannel(kShaderChannelWeight);
    
    for (int n = 0; n < mesh.GetSubMeshCount(); n++)
    {
        renderEncoder->SetGraphicsPipeline(depthPSO);
        
        renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);
        
        renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        
        // 蒙皮网格需要绑定骨骼动画数据
        if (hasBoneData && renderInfo.skinnedMatrixUBO)
        {
            renderEncoder->SetVertexUniformBuffer("cbSkinned", renderInfo.skinnedMatrixUBO);
        }
        
        // 【关键优化】只绑定必要的属性
        // 对于GPU蒙皮网格：位置 + 骨骼索引 + 权重
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
        
        if (hasBoneData)
        {
            // GPU蒙皮需要骨骼索引和权重
            // 骨骼索引和权重需要根据实际 shader 绑定槽位调整
            // 这里假设骨骼索引在槽位1，权重在槽位2
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelBoneIndex].offset, 1);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelWeight].offset, 2);
        }
        
        const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);
        
        renderEncoder->DrawIndexedPrimitives(subInfo.topology, (int)subInfo.indexCount, indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
    }
}

void MeshDrawUtil::DrawMeshFeedback(const Mesh& mesh, const RenderInfo& renderInfo, GraphicsPipelinePtr feedbackPSO)
{
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    assert(feedbackPSO);

    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();

    if (!mesh.HasChannel(kShaderChannelPosition) || !mesh.HasChannel(kShaderChannelTexCoord0))
    {
        return;
    }

    for (int n = 0; n < mesh.GetSubMeshCount(); n++)
    {
        renderEncoder->SetGraphicsPipeline(feedbackPSO);

        renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);

        renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);

        // VT feedback uniform
        if (renderInfo.feedbackUBO)
        {
            renderEncoder->SetFragmentUniformBuffer("cbVTFeedback", renderInfo.feedbackUBO);
        }

        // 绑定 Position + TexCoord0（feedback shader 需要 UV 算 page）
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 1);

        const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);
        renderEncoder->DrawIndexedPrimitives(subInfo.topology, (int)subInfo.indexCount, indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
    }
}

void MeshDrawUtil::DrawSkinnedMeshFeedback(const SkinnedMesh& mesh, const RenderInfo& renderInfo, GraphicsPipelinePtr feedbackPSO)
{
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    assert(feedbackPSO);

    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();

    if (!mesh.HasChannel(kShaderChannelPosition) || !mesh.HasChannel(kShaderChannelTexCoord0))
    {
        return;
    }

    bool hasBoneData = mesh.HasChannel(kShaderChannelBoneIndex) &&
                       mesh.HasChannel(kShaderChannelWeight);

    for (int n = 0; n < mesh.GetSubMeshCount(); n++)
    {
        renderEncoder->SetGraphicsPipeline(feedbackPSO);

        renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
        renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);

        renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);

        // VT feedback uniform
        if (renderInfo.feedbackUBO)
        {
            renderEncoder->SetFragmentUniformBuffer("cbVTFeedback", renderInfo.feedbackUBO);
        }

        if (hasBoneData && renderInfo.skinnedMatrixUBO)
        {
            renderEncoder->SetVertexUniformBuffer("cbSkinned", renderInfo.skinnedMatrixUBO);
        }

        // 绑定 Position + TexCoord0
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 1);

        if (hasBoneData)
        {
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelBoneIndex].offset, 2);
            renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelWeight].offset, 3);
        }

        const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);
        renderEncoder->DrawIndexedPrimitives(subInfo.topology, (int)subInfo.indexCount, indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
    }
}

void MeshDrawUtil::DrawMeshBasePass(const Mesh& mesh, const RenderInfo& renderInfo, GraphicsPipelinePtr basePassPSO)
{
	RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
	assert(renderEncoder);
	assert(basePassPSO);

	const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
	RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
	RCBufferPtr indexBuffer = mesh.GetIndexBuffer();

	// 检查是否有位置数据
	if (!mesh.HasChannel(kShaderChannelPosition))
	{
		return;
	}

	// 获取默认采样器（mesh级别的采样器作为fallback）
	TextureSamplerPtr defaultSampler = mesh.GetSampler();
	SamplerDesc defaultSamplerDesc;
	if (!defaultSampler)
	{
		defaultSampler = GetOrCreateSampler(defaultSamplerDesc);
	}

	for (int n = 0; n < mesh.GetSubMeshCount(); n++)
	{
		renderEncoder->SetGraphicsPipeline(basePassPSO);

		// 设置必要的uniform
		renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
		renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);

		renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);

		// 绑定顶点属性
		renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
		renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelNormal].offset, 1);
		renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTangent].offset, 2);
		renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 3);

		// 绑定材质贴图（使用TextureSlot中的采样器配置）
		// 当只有一个材质但有多个submesh时（如地形LOD），所有submesh共用该材质
		int matIdx = (renderInfo.materials.size() == 1) ? 0 : n;
		if (matIdx < (int)renderInfo.materials.size())
		{
			MaterialPtr material = renderInfo.materials[matIdx];
			if (material)
			{
				TextureSamplerPtr textureSampler = mesh.GetSampler();

				if (material->GetMaterialType() == Material::MaterialType::VirtualTexturePBR &&
					renderInfo.pageTableTexture && renderInfo.atlasTexture)
				{
					// VT 材质：绑定 page table + atlas 替代 gDiffuseMap
					TextureSamplerPtr ptSampler = renderInfo.pageTableSampler ? renderInfo.pageTableSampler : textureSampler;
					renderEncoder->SetFragmentTextureAndSampler("pageTable", renderInfo.pageTableTexture, ptSampler);
					renderEncoder->SetFragmentTextureAndSampler("atlas", renderInfo.atlasTexture, textureSampler);

					// VT 常量：pageGrid / tileSize / atlasSize
					if (renderInfo.vtInfoUBO)
					{
						renderEncoder->SetFragmentUniformBuffer("cbVTInfo", renderInfo.vtInfoUBO);
					}

					// 其余纹理保持常规绑定
					renderEncoder->SetFragmentTextureAndSampler("gNormalMap", material->GetTexture("normalTexture"), textureSampler);
					renderEncoder->SetFragmentTextureAndSampler("gMetalRoughMap", material->GetTexture("roughnessTexture"), textureSampler);
					renderEncoder->SetFragmentTextureAndSampler("gEmissiveMap", material->GetTexture("emissiveTexture"), textureSampler);
					renderEncoder->SetFragmentTextureAndSampler("gAmbientMap", material->GetTexture("ambientTexture"), textureSampler);
				}
				else
				{
					// 常规材质：照常绑定所有纹理
					auto textureSlot = material->GetTextureSlot("diffuseTexture");

					renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", textureSlot->texture, GetOrCreateSampler(textureSlot->samplerDesc));
					renderEncoder->SetFragmentTextureAndSampler("gNormalMap", material->GetTexture("normalTexture"), textureSampler);
					renderEncoder->SetFragmentTextureAndSampler("gMetalRoughMap", material->GetTexture("roughnessTexture"), textureSampler);
					renderEncoder->SetFragmentTextureAndSampler("gEmissiveMap", material->GetTexture("emissiveTexture"), textureSampler);
					renderEncoder->SetFragmentTextureAndSampler("gAmbientMap", material->GetTexture("ambientTexture"), textureSampler);
				}
			}
		}

		const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);

		// 绘制
		renderEncoder->DrawIndexedPrimitives(subInfo.topology, (int)subInfo.indexCount, indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
	}
}

//=============================================================================
// GPU 剔除后的间接绘制（单 submesh）
//=============================================================================

void MeshDrawUtil::DrawMeshDepthOnlyIndirect(const Mesh& mesh, int subMeshIndex, const RenderInfo& renderInfo,
                                             MaterialPtr material, GraphicsPipelinePtr depthPSO,
                                             GraphicsPipelinePtr maskedDepthPSO,
                                             RCBufferPtr indirectBuffer, uint32_t indirectByteOffset)
{
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    assert(depthPSO);
    if (!indirectBuffer)
        return;

    if (subMeshIndex < 0 || subMeshIndex >= mesh.GetSubMeshCount())
        return;
    if (!mesh.HasChannel(kShaderChannelPosition))
        return;

    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();

    // alphaMask 判定（与 DrawMeshDepthOnly 保持一致）
    const TextureSlot* mask = nullptr;
    if (maskedDepthPSO && mesh.HasChannel(kShaderChannelTexCoord0) && material)
    {
        float alphaMask = 0.0f;
        if (material->GetValue("alphaMask", alphaMask) && alphaMask > 0.0f)
            mask = material->GetTextureSlot("diffuseTexture");
    }

    renderEncoder->SetGraphicsPipeline(mask ? maskedDepthPSO : depthPSO);
    if (mask)
    {
        renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 1);
        renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", mask->texture,
                                                    GetOrCreateSampler(mask->samplerDesc));
    }

    renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
    renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);
    renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);

    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);

    const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(subMeshIndex);
    renderEncoder->DrawIndexedPrimitivesIndirect(subInfo.topology, indexBuffer, 0,
        indirectBuffer, indirectByteOffset, 1, sizeof(DrawIndexedIndirectCommand), IndexType_UInt);
}

void MeshDrawUtil::DrawMeshBasePassIndirect(const Mesh& mesh, int subMeshIndex, const RenderInfo& renderInfo,
                                            MaterialPtr material, GraphicsPipelinePtr basePassPSO,
                                            RCBufferPtr indirectBuffer, uint32_t indirectByteOffset)
{
    RenderEncoderPtr renderEncoder = renderInfo.renderEncoder;
    assert(renderEncoder);
    assert(basePassPSO);
    if (!indirectBuffer)
        return;

    if (subMeshIndex < 0 || subMeshIndex >= mesh.GetSubMeshCount())
        return;
    if (!mesh.HasChannel(kShaderChannelPosition))
        return;

    const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
    RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
    RCBufferPtr indexBuffer = mesh.GetIndexBuffer();

    renderEncoder->SetGraphicsPipeline(basePassPSO);

    renderEncoder->SetVertexUniformBuffer("cbPerCamera", renderInfo.cameraUBO);
    renderEncoder->SetVertexUniformBuffer("cbPerObject", renderInfo.objectUBO);
    renderEncoder->SetFragmentUniformBuffer("cbPerCamera", renderInfo.cameraUBO);

    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelNormal].offset, 1);
    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTangent].offset, 2);
    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 3);

    if (material)
    {
        TextureSamplerPtr textureSampler = mesh.GetSampler();

        if (material->GetMaterialType() == Material::MaterialType::VirtualTexturePBR &&
            renderInfo.pageTableTexture && renderInfo.atlasTexture)
        {
            TextureSamplerPtr ptSampler = renderInfo.pageTableSampler ? renderInfo.pageTableSampler : textureSampler;
            renderEncoder->SetFragmentTextureAndSampler("pageTable", renderInfo.pageTableTexture, ptSampler);
            renderEncoder->SetFragmentTextureAndSampler("atlas", renderInfo.atlasTexture, textureSampler);

            if (renderInfo.vtInfoUBO)
            {
                renderEncoder->SetFragmentUniformBuffer("cbVTInfo", renderInfo.vtInfoUBO);
            }

            renderEncoder->SetFragmentTextureAndSampler("gNormalMap", material->GetTexture("normalTexture"), textureSampler);
            renderEncoder->SetFragmentTextureAndSampler("gMetalRoughMap", material->GetTexture("roughnessTexture"), textureSampler);
            renderEncoder->SetFragmentTextureAndSampler("gEmissiveMap", material->GetTexture("emissiveTexture"), textureSampler);
            renderEncoder->SetFragmentTextureAndSampler("gAmbientMap", material->GetTexture("ambientTexture"), textureSampler);
        }
        else
        {
            auto textureSlot = material->GetTextureSlot("diffuseTexture");
            renderEncoder->SetFragmentTextureAndSampler("gDiffuseMap", textureSlot->texture, GetOrCreateSampler(textureSlot->samplerDesc));
            renderEncoder->SetFragmentTextureAndSampler("gNormalMap", material->GetTexture("normalTexture"), textureSampler);
            renderEncoder->SetFragmentTextureAndSampler("gMetalRoughMap", material->GetTexture("roughnessTexture"), textureSampler);
            renderEncoder->SetFragmentTextureAndSampler("gEmissiveMap", material->GetTexture("emissiveTexture"), textureSampler);
            renderEncoder->SetFragmentTextureAndSampler("gAmbientMap", material->GetTexture("ambientTexture"), textureSampler);
        }
    }

    const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(subMeshIndex);
    renderEncoder->DrawIndexedPrimitivesIndirect(subInfo.topology, indexBuffer, 0,
        indirectBuffer, indirectByteOffset, 1, sizeof(DrawIndexedIndirectCommand), IndexType_UInt);
}

NS_RENDERSYSTEM_END
