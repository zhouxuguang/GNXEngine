//
//  TransparentRenderer.cpp
//  GNXEngine
//
//  Weighted Blended Order-Independent Transparency (WBOIT)
//  McGuire & Bavoil, JCGT 2013, https://jcgt.org/published/0002/02/09/
//

#include "TransparentRenderer.h"
#include "ShaderAssetLoader.h"
#include "RenderParameter.h"
#include "ImageTextureUtil.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/RenderPass.h"
#include "Runtime/RenderCore/include/RenderEncoder.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/RenderCore/include/TextureFormat.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphTexture.h"
#include <tracy/Tracy.hpp>

USING_NS_MATHUTIL
USING_NS_RENDERCORE

NS_RENDERSYSTEM_BEGIN

namespace
{
TextureSamplerPtr GetOrCreateTransparentSampler(const SamplerDesc& desc)
{
    static std::vector<std::pair<SamplerDesc, TextureSamplerPtr>> cache;
    for (auto& [d, sampler] : cache)
    {
        if (d == desc)
            return sampler;
    }
    auto sampler = GetRenderDevice()->CreateSamplerWithDescriptor(desc);
    cache.emplace_back(desc, sampler);
    return sampler;
}

RCTexture2DPtr CreateSolidTexture2D(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    RCTexture2DPtr texture = GetRenderDevice()->CreateTexture2D(
        kTexFormatRGBA8, TextureUsage::TextureUsageShaderRead, 1, 1, 1);
    if (texture)
    {
        const uint8_t pixel[4] = {r, g, b, a};
        texture->ReplaceRegion(Rect2D(0, 0, 1, 1), 0, pixel, sizeof(pixel));
    }
    return texture;
}
}

TransparentRenderer::TransparentRenderer()
{
}

TransparentRenderer::~TransparentRenderer()
{
}

bool TransparentRenderer::Initialize()
{
    if (mInitialized)
        return true;
    if (!GetRenderDevice())
        return false;

    CreatePipelines();
    CreateFallbackTextures();

    mLightDataUBO = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbLightingMulti));
    mShadowUBO = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbShadow));
    if (mLightDataUBO) mLightDataUBO->SetName("WBOIT_LightUBO");
    if (mShadowUBO) mShadowUBO->SetName("WBOIT_ShadowUBO");

    mInitialized = mGeometryPipeline && mCompositePipeline;
    return mInitialized;
}

void TransparentRenderer::CreatePipelines()
{
    // 累积 Pass：MRT0 加法累积，MRT1 以 (1 - srcAlpha) 乘 revealage。
    // 深度测试对不透明深度做只读比较（Reverse-Z 下 >=），不写深度。
    GraphicsShaderInfo geometryInfo = CreateGraphicsShaderInfo("TransparentGeometry");
    GraphicsPipelineDesc& geometryDesc = geometryInfo.graphicsPipelineDesc;
    geometryDesc.renderTargetCount = 2;
    geometryDesc.colorAttachmentDescriptors[0].blendingEnabled = true;
    geometryDesc.colorAttachmentDescriptors[0].sourceRGBBlendFactor = BlendFactorOne;
    geometryDesc.colorAttachmentDescriptors[0].destinationRGBBlendFactor = BlendFactorOne;
    geometryDesc.colorAttachmentDescriptors[0].sourceAlphaBlendFactor = BlendFactorOne;
    geometryDesc.colorAttachmentDescriptors[0].destinationAplhaBlendFactor = BlendFactorOne;
    geometryDesc.colorAttachmentDescriptors[0].rgbBlendOperation = BlendEquationAdd;
    geometryDesc.colorAttachmentDescriptors[0].aplhaBlendOperation = BlendEquationAdd;

    geometryDesc.colorAttachmentDescriptors[1].blendingEnabled = true;
    geometryDesc.colorAttachmentDescriptors[1].sourceRGBBlendFactor = BlendFactorZero;
    geometryDesc.colorAttachmentDescriptors[1].destinationRGBBlendFactor = BlendFactorOneMinusSourceAlpha;
    geometryDesc.colorAttachmentDescriptors[1].sourceAlphaBlendFactor = BlendFactorZero;
    geometryDesc.colorAttachmentDescriptors[1].destinationAplhaBlendFactor = BlendFactorOneMinusSourceAlpha;
    geometryDesc.colorAttachmentDescriptors[1].rgbBlendOperation = BlendEquationAdd;
    geometryDesc.colorAttachmentDescriptors[1].aplhaBlendOperation = BlendEquationAdd;

    geometryDesc.depthStencilDescriptor.depthWriteEnabled = false;
    geometryDesc.depthStencilDescriptor.depthCompareFunction = DepthConfig::UseReverseZ
        ? CompareFunctionGreaterThanOrEqual : CompareFunctionLessThanOrEqual;

    mGeometryPipeline = GetRenderDevice()->CreateGraphicsPipeline(geometryDesc);
    if (mGeometryPipeline)
        mGeometryPipeline->AttachGraphicsShader(geometryInfo.graphicsShader);

    // 合成 Pass：全屏三角形，不需要混合。
    GraphicsShaderInfo compositeInfo = CreateGraphicsShaderInfo("TransparentComposite");
    compositeInfo.graphicsPipelineDesc.renderTargetCount = 1;
    compositeInfo.graphicsPipelineDesc.depthStencilDescriptor.depthWriteEnabled = false;
    compositeInfo.graphicsPipelineDesc.depthStencilDescriptor.depthCompareFunction = CompareFunctionAlways;
    mCompositePipeline = GetRenderDevice()->CreateGraphicsPipeline(compositeInfo.graphicsPipelineDesc);
    if (mCompositePipeline)
        mCompositePipeline->AttachGraphicsShader(compositeInfo.graphicsShader);

    SamplerDesc linearDesc;
    linearDesc.filterMin = MIN_LINEAR;
    linearDesc.filterMag = MAG_LINEAR;
    linearDesc.wrapS = CLAMP_TO_EDGE;
    linearDesc.wrapT = CLAMP_TO_EDGE;
    mLinearClampSampler = GetRenderDevice()->CreateSamplerWithDescriptor(linearDesc);

    SamplerDesc iblDesc = linearDesc;
    iblDesc.filterMip = MIN_LINEAR_MIPMAP_LINEAR;
    iblDesc.maxLod = 12;
    iblDesc.wrapR = CLAMP_TO_EDGE;
    mIBLCubeSampler = GetRenderDevice()->CreateSamplerWithDescriptor(iblDesc);

    SamplerDesc shadowDesc = linearDesc;
    shadowDesc.filterMin = MIN_NEAREST;
    shadowDesc.filterMag = MAG_NEAREST;
    shadowDesc.filterMip = MIN_NEAREST_MIPMAP_NEAREST;
    mShadowSampler = GetRenderDevice()->CreateSamplerWithDescriptor(shadowDesc);
}

void TransparentRenderer::CreateFallbackTextures()
{
    mFallbackBlack2D = CreateSolidTexture2D(0, 0, 0, 255);
    mFallbackWhite = CreateSolidTexture2D(255, 255, 255, 255);
    mFallbackNormal = CreateSolidTexture2D(128, 128, 255, 255);
    mFallbackMetalRough = CreateSolidTexture2D(0, 128, 0, 255); // metallic=0, roughness=0.5

    RenderDevicePtr device = GetRenderDevice();
    mFallbackBlackCube = device->CreateTextureCube(
        kTexFormatRGBA8, TextureUsage::TextureUsageShaderRead, 1, 1, 1);
    if (mFallbackBlackCube)
    {
        const uint8_t blackPixel[4] = {0, 0, 0, 255};
        const Rect2D region(0, 0, 1, 1);
        for (uint32_t face = 0; face < 6; ++face)
            mFallbackBlackCube->ReplaceRegion(region, 0, face, blackPixel, sizeof(blackPixel), sizeof(blackPixel));
    }
}

namespace
{
cbLightingMulti BuildLightData(const TransparentRenderParams& params)
{
    cbLightingMulti lightData{};
    size_t count = 0;
    const auto pushEntry = [&](cbLightEntry& entry, const Light& light,
                               simd_float4 positionType, float spotPower)
    {
        const Vector3f color = light.getColor();
        const Vector3f strength = light.getStrength();
        entry.positionType = positionType;
        entry.color = make_simd_float4(color.x, color.y, color.z, spotPower);
        entry.params = make_simd_float4(
            strength.x, light.getFalloffStart(), light.getFalloffEnd(), 0.0f);
    };

    for (DirectionLight* light : params.directionalLights)
    {
        if (!light || count >= GNX_MAX_LIGHTS) break;
        const Vector3f dir = light->getDirection();
        cbLightEntry& entry = lightData.lights[count++];
        pushEntry(entry, *light, make_simd_float4(dir.x, dir.y, dir.z, 0.0f), 0.0f);
    }
    for (PointLight* light : params.pointLights)
    {
        if (!light || count >= GNX_MAX_LIGHTS) break;
        const Vector3f pos = light->getPosition();
        cbLightEntry& entry = lightData.lights[count++];
        pushEntry(entry, *light, make_simd_float4(pos.x, pos.y, pos.z, 1.0f), 0.0f);
    }
    for (SpotLight* light : params.spotLights)
    {
        if (!light || count >= GNX_MAX_LIGHTS) break;
        const Vector3f pos = light->getPosition();
        const Vector3f dir = light->getDirection();
        cbLightEntry& entry = lightData.lights[count++];
        pushEntry(entry, *light, make_simd_float4(pos.x, pos.y, pos.z, 2.0f), light->getSpotPower());
        entry.direction = make_simd_float4(dir.x, dir.y, dir.z, 0.0f);
    }

    lightData.lightCount = make_simd_float4(static_cast<float>(count), 0.0f, 0.0f, 0.0f);
    return lightData;
}

cbShadow BuildShadowData(const TransparentRenderParams& params)
{
    cbShadow shadowData{};
    if (params.enableShadow && params.shadowMap != -1)
    {
        shadowData.LightView = params.shadowLightView;
        shadowData.LightProj = params.shadowLightProj;
        shadowData.ShadowMapSize = params.shadowMapSize;
        shadowData.ShadowParams = params.shadowParams;
        shadowData.ShadowFlags = make_simd_float4(1.0f, 0.0f, 0.0f, 0.0f);
    }
    else
    {
        shadowData.LightView = Matrix4x4f::ZERO;
        shadowData.LightProj = Matrix4x4f::ZERO;
        shadowData.ShadowMapSize = make_simd_float4(0, 0, 0, 0);
        shadowData.ShadowParams = make_simd_float4(0, 0, 0, 0);
        shadowData.ShadowFlags = make_simd_float4(0, 0, 0, 0);
    }
    return shadowData;
}
}

UniformBufferPtr TransparentRenderer::GetOrCreateMaterialUBO(const Material& material, const cbMaterial& data)
{
    UniformBufferPtr ubo;
    auto it = mMaterialUBOs.find(&material);
    if (it == mMaterialUBOs.end())
    {
        ubo = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbMaterial));
        if (!ubo)
            return nullptr;
        mMaterialUBOs.emplace(&material, ubo);
    }
    else
    {
        ubo = it->second;
    }
    ubo->SetData(&data, 0, sizeof(data));
    return ubo;
}

FrameGraphResource TransparentRenderer::AddToFrameGraph(
    const std::string& passName,
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const TransparentRenderParams& params)
{
    ZoneScopedN("WBOIT_AddToFrameGraph");
    if (!Initialize())
        return params.opaqueColor;

    struct AccumPassData
    {
        FrameGraphResource accum = -1;
        FrameGraphResource revealage = -1;
        FrameGraphResource depthTexture = -1;
        FrameGraphResource shadowMap = -1;

        uint32_t width = 1;
        uint32_t height = 1;
        std::vector<DepthMeshItem> meshes;
        UniformBufferPtr cameraUBO;
        cbLightingMulti lightData;
        cbShadow shadowData;
        bool enableIBL = false;
        RCTexturePtr irradianceMap;
        RCTexturePtr prefilteredMap;
        RCTexturePtr brdfLUT;
        bool enableShadow = false;
    };

    const std::string accumPassName = passName + "Accum";
    auto& accumData = frameGraph.AddPass<AccumPassData>(
        accumPassName,
        [&](FrameGraph::Builder& builder, AccumPassData& data)
        {
            FrameGraphTexture::Desc accumDesc;
            accumDesc.SetName("WBOIT_Accum");
            accumDesc.extent = Rect2D{0, 0, (int)params.width, (int)params.height};
            accumDesc.depth = 1;
            accumDesc.format = kTexFormatRGBA16Float;
            data.accum = builder.Create<FrameGraphTexture>(accumDesc.name, accumDesc);
            builder.Write(data.accum, (uint32_t)ResourceAccessType::ColorAttachment);

            FrameGraphTexture::Desc revealDesc;
            revealDesc.SetName("WBOIT_Revealage");
            revealDesc.extent = Rect2D{0, 0, (int)params.width, (int)params.height};
            revealDesc.depth = 1;
            revealDesc.format = kTexFormatRGBA16Float;
            data.revealage = builder.Create<FrameGraphTexture>(revealDesc.name, revealDesc);
            builder.Write(data.revealage, (uint32_t)ResourceAccessType::ColorAttachment);

            data.depthTexture = builder.Read(params.depthTexture,
                (uint32_t)ResourceAccessType::DepthStencilReadOnly);

            data.enableShadow = params.enableShadow && params.shadowMap != -1;
            if (data.enableShadow)
            {
                data.shadowMap = builder.Read(params.shadowMap,
                    (uint32_t)ResourceAccessType::ShaderRead);
            }

            data.width = params.width;
            data.height = params.height;
            data.meshes = params.meshes;
            data.cameraUBO = params.cameraUBO;
            // RenderTransparentPass 返回后 params 已销毁，执行阶段只读取 Pass 自有的常量。
            data.lightData = BuildLightData(params);
            data.shadowData = BuildShadowData(params);
            data.enableIBL = params.enableIBL;
            data.irradianceMap = params.irradianceMap;
            data.prefilteredMap = params.prefilteredMap;
            data.brdfLUT = params.brdfLUT;
        },
        [this, commandBuffer](
            const AccumPassData& data, FrameGraphPassResources& resources, void*)
        {
            ZoneScopedN("WBOIT_AccumPass");
            if (mLightDataUBO)
                mLightDataUBO->SetData(&data.lightData, 0, sizeof(data.lightData));
            if (mShadowUBO)
                mShadowUBO->SetData(&data.shadowData, 0, sizeof(data.shadowData));

            FrameGraphTexture& accumTex = resources.Get<FrameGraphTexture>(data.accum);
            FrameGraphTexture& revealTex = resources.Get<FrameGraphTexture>(data.revealage);
            FrameGraphTexture& depthTex = resources.Get<FrameGraphTexture>(data.depthTexture);

            float debugColor[4] = {0.6f, 0.3f, 1.0f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);

            RenderPass renderPass;
            renderPass.renderRegion = Rect2D(0, 0, (int)data.width, (int)data.height);

            auto accumAttachment = std::make_shared<RenderPassColorAttachment>();
            accumAttachment->texture = accumTex.texture;
            accumAttachment->clearColor = MakeClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            accumAttachment->loadOp = ATTACHMENT_LOAD_OP_CLEAR;
            accumAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            renderPass.colorAttachments.push_back(accumAttachment);

            auto revealAttachment = std::make_shared<RenderPassColorAttachment>();
            revealAttachment->texture = revealTex.texture;
            revealAttachment->clearColor = MakeClearColor(1.0f, 1.0f, 1.0f, 1.0f);
            revealAttachment->loadOp = ATTACHMENT_LOAD_OP_CLEAR;
            revealAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            renderPass.colorAttachments.push_back(revealAttachment);

            auto depthAttachment = std::make_shared<RenderPassDepthAttachment>();
            depthAttachment->texture = depthTex.texture;
            depthAttachment->loadOp = ATTACHMENT_LOAD_OP_LOAD;
            depthAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            depthAttachment->readOnly = true;
            renderPass.depthAttachment = depthAttachment;

            RenderEncoderPtr renderEncoder = commandBuffer->CreateRenderEncoder(renderPass);
            if (!renderEncoder)
                return;

            RCTexturePtr shadowTexture = mFallbackBlack2D;
            if (data.enableShadow)
            {
                FrameGraphTexture& shadowFG = resources.Get<FrameGraphTexture>(data.shadowMap);
                if (shadowFG.texture)
                    shadowTexture = shadowFG.texture;
            }

            RCTexturePtr irradiance = mFallbackBlackCube;
            RCTexturePtr prefiltered = mFallbackBlackCube;
            RCTexturePtr brdfLUT = mFallbackBlack2D;
            if (data.enableIBL)
            {
                if (data.irradianceMap) irradiance = data.irradianceMap;
                if (data.prefilteredMap) prefiltered = data.prefilteredMap;
                if (data.brdfLUT) brdfLUT = data.brdfLUT;
            }

            for (const auto& item : data.meshes)
            {
                if (!item.mesh || !item.objectUBO)
                    continue;
                const Mesh& mesh = *item.mesh;
                if (!mesh.HasChannel(kShaderChannelPosition))
                    continue;

                const ChannelInfo* channels = mesh.GetVertexData().GetChannels();
                RCBufferPtr vertexBuffer = mesh.GetVertexBuffer();
                RCBufferPtr indexBuffer = mesh.GetIndexBuffer();
                if (!vertexBuffer || !indexBuffer)
                    continue;

                const int subMeshCount = mesh.GetSubMeshCount();
                for (int n = 0; n < subMeshCount; ++n)
                {
                    const int materialIndex = (item.materials.size() == 1) ? 0 : n;
                    if (materialIndex < 0 || materialIndex >= (int)item.materials.size())
                        continue;
                    const MaterialPtr& material = item.materials[materialIndex];
                    if (!material)
                        continue;

                    renderEncoder->SetGraphicsPipeline(mGeometryPipeline);
                    renderEncoder->SetVertexUniformBuffer("cbPerCamera", data.cameraUBO);
                    renderEncoder->SetVertexUniformBuffer("cbPerObject", item.objectUBO);
                    renderEncoder->SetFragmentUniformBuffer("cbPerCamera", data.cameraUBO);
                    renderEncoder->SetFragmentUniformBuffer("cbLightingMulti", mLightDataUBO);
                    renderEncoder->SetFragmentUniformBuffer("cbShadow", mShadowUBO);

                    const Vector4f baseColor = material->GetBaseColorFactor();
                    cbMaterial materialData;
                    materialData.baseColor = make_simd_float4(
                        baseColor.x, baseColor.y, baseColor.z, material->GetOpacity());
                    materialData.params = make_simd_float4(
                        material->GetMetallicFactor(), material->GetRoughnessFactor(), 0.0f, 0.0f);
                    if (UniformBufferPtr materialUBO = GetOrCreateMaterialUBO(*material, materialData))
                        renderEncoder->SetFragmentUniformBuffer("cbMaterial", materialUBO);

                    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelPosition].offset, 0);
                    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelNormal].offset, 1);
                    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTangent].offset, 2);
                    renderEncoder->SetVertexBuffer(vertexBuffer, channels[kShaderChannelTexCoord0].offset, 3);

                    const auto bindMaterialTexture = [&](const char* shaderName, const char* slotName,
                                                         RCTexturePtr fallback)
                    {
                        const TextureSlot* slot = material->GetTextureSlot(slotName);
                        RCTexturePtr texture = (slot && slot->texture) ? slot->texture : fallback;
                        TextureSamplerPtr sampler = slot
                            ? GetOrCreateTransparentSampler(slot->samplerDesc) : mLinearClampSampler;
                        renderEncoder->SetFragmentTextureAndSampler(shaderName, texture, sampler);
                    };
                    bindMaterialTexture("gDiffuseMap", "diffuseTexture", mFallbackWhite);
                    bindMaterialTexture("gNormalMap", "normalTexture", mFallbackNormal);
                    bindMaterialTexture("gMetalRoughMap", "roughnessTexture", mFallbackMetalRough);
                    bindMaterialTexture("gAmbientMap", "ambientTexture", mFallbackWhite);
                    bindMaterialTexture("gEmissiveMap", "emissiveTexture", mFallbackBlack2D);

                    renderEncoder->SetFragmentTextureAndSampler("gShadowMap", shadowTexture, mShadowSampler);
                    renderEncoder->SetFragmentTextureAndSampler("texEnvMapIrradiance", irradiance, mLinearClampSampler);
                    renderEncoder->SetFragmentTextureAndSampler("texEnvMap", prefiltered, mIBLCubeSampler);
                    renderEncoder->SetFragmentTextureAndSampler("texBRDF_LUT", brdfLUT, mLinearClampSampler);

                    const SubMeshInfo& subInfo = mesh.GetSubMeshInfo(n);
                    renderEncoder->DrawIndexedPrimitives(subInfo.topology, (int)subInfo.indexCount,
                        indexBuffer, subInfo.firstIndex, subInfo.baseVertex, IndexType_UInt);
                }
            }

            renderEncoder->EndEncode();
        });

    FrameGraphResource accumResource = accumData.accum;
    FrameGraphResource revealageResource = accumData.revealage;

    struct CompositePassData
    {
        FrameGraphResource accum = -1;
        FrameGraphResource revealage = -1;
        FrameGraphResource opaqueColor = -1;
        FrameGraphResource output = -1;
        uint32_t width = 1;
        uint32_t height = 1;
    };

    const std::string compositePassName = passName + "Composite";
    auto& compositeData = frameGraph.AddPass<CompositePassData>(
        compositePassName,
        [&](FrameGraph::Builder& builder, CompositePassData& data)
        {
            data.accum = builder.Read(accumResource, (uint32_t)ResourceAccessType::ShaderRead);
            data.revealage = builder.Read(revealageResource, (uint32_t)ResourceAccessType::ShaderRead);
            data.opaqueColor = builder.Read(params.opaqueColor, (uint32_t)ResourceAccessType::ShaderRead);

            FrameGraphTexture::Desc outputDesc;
            outputDesc.SetName("WBOIT_SceneColor");
            outputDesc.extent = Rect2D{0, 0, (int)params.width, (int)params.height};
            outputDesc.depth = 1;
            outputDesc.format = kTexFormatRGBA16Float;
            data.output = builder.Create<FrameGraphTexture>(outputDesc.name, outputDesc);
            builder.Write(data.output, (uint32_t)ResourceAccessType::ColorAttachment);
            data.width = params.width;
            data.height = params.height;
        },
        [this, commandBuffer](const CompositePassData& data, FrameGraphPassResources& resources, void*)
        {
            ZoneScopedN("WBOIT_CompositePass");
            FrameGraphTexture& accumTex = resources.Get<FrameGraphTexture>(data.accum);
            FrameGraphTexture& revealTex = resources.Get<FrameGraphTexture>(data.revealage);
            FrameGraphTexture& opaqueTex = resources.Get<FrameGraphTexture>(data.opaqueColor);
            FrameGraphTexture& outputTex = resources.Get<FrameGraphTexture>(data.output);

            float debugColor[4] = {0.8f, 0.4f, 1.0f, 1.0f};
            SCOPED_DEBUGMARKER_EVENT(commandBuffer, resources.GetPassName().c_str(), debugColor);

            RenderPass renderPass;
            renderPass.renderRegion = Rect2D(0, 0, (int)data.width, (int)data.height);
            auto colorAttachment = std::make_shared<RenderPassColorAttachment>();
            colorAttachment->texture = outputTex.texture;
            colorAttachment->clearColor = MakeClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            colorAttachment->loadOp = ATTACHMENT_LOAD_OP_CLEAR;
            colorAttachment->storeOp = ATTACHMENT_STORE_OP_STORE;
            renderPass.colorAttachments.push_back(colorAttachment);

            RenderEncoderPtr renderEncoder = commandBuffer->CreateRenderEncoder(renderPass);
            if (!renderEncoder)
                return;
            renderEncoder->SetGraphicsPipeline(mCompositePipeline);
            renderEncoder->SetFragmentTextureAndSampler("gOpaqueColor", opaqueTex.texture, mLinearClampSampler);
            renderEncoder->SetFragmentTextureAndSampler("gAccum", accumTex.texture, mLinearClampSampler);
            renderEncoder->SetFragmentTextureAndSampler("gRevealage", revealTex.texture, mLinearClampSampler);
            renderEncoder->DrawPrimitives(PrimitiveMode_TRIANGLES, 0, 3);
            renderEncoder->EndEncode();
        });

    return compositeData.output;
}

NS_RENDERSYSTEM_END
