//
//  VKGraphicsPipeline.cpp
//  rendercore
//
//  Created by zhouxuguang on 2024/5/26.
//

#include "VKGraphicsPipeline.h"
#include "VKDepthStencilBuffer.h"
#include "VulkanDescriptorUtil.h"
#include "VulkanBufferUtil.h"
#include "Runtime/BaseLib/include/LogService.h"
#include <algorithm>
#include <map>

NAMESPACE_RENDERCORE_BEGIN

static VkBlendFactor ConvertToVulkanBlendFactor(BlendFactor blendFactor)
{
    VkBlendFactor vkBlendFactor = VK_BLEND_FACTOR_MAX_ENUM;
    switch (blendFactor)
    {
        case BlendFactorZero:
            vkBlendFactor = VK_BLEND_FACTOR_ZERO;
            break;
            
        case BlendFactorOne:
            vkBlendFactor = VK_BLEND_FACTOR_ONE;
            break;
            
        case BlendFactorSourceColor:
            vkBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
            break;
            
        case BlendFactorOneMinusSourceColor:
            vkBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
            break;
            
        case BlendFactorSourceAlpha:
            vkBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            break;
            
        case BlendFactorOneMinusSourceAlpha:
            vkBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            break;
            
        case BlendFactorDestinationColor:
            vkBlendFactor = VK_BLEND_FACTOR_DST_COLOR;
            break;
            
        case BlendFactorOneMinusDestinationColor:
            vkBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
            break;
            
        case BlendFactorDestinationAlpha:
            vkBlendFactor = VK_BLEND_FACTOR_DST_ALPHA;
            break;
            
        case BlendFactorOneMinusDestinationAlpha:
            vkBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
            break;
            
        case BlendFactorSourceAlphaSaturated:
            vkBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
            break;
            
        case BlendFactorBlendColor:
            vkBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
            break;
            
        case BlendFactorOneMinusBlendColor:
            vkBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
            break;
            
        case BlendFactorBlendAlpha:
            vkBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
            break;
            
        case BlendFactorOneMinusBlendAlpha:
            vkBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
            break;
            
        default:
            assert(false);
            break;
    }
    
    return vkBlendFactor;
}

static VkBlendOp ConvertToVulkanBlendOp(BlendEquation blendEq)
{
    VkBlendOp vkBlendOp = VK_BLEND_OP_MAX_ENUM;
    switch (blendEq)
    {
        case BlendEquationAdd:
            vkBlendOp = VK_BLEND_OP_ADD;
            break;
            
        case BlendEquationSubtract:
            vkBlendOp = VK_BLEND_OP_SUBTRACT;
            break;
            
        case BlendEquationReverseSubtract:
            vkBlendOp = VK_BLEND_OP_REVERSE_SUBTRACT;
            break;
            
        case BlendEquationMinimum:
            vkBlendOp = VK_BLEND_OP_MIN;
            break;
            
        case BlendEquationMaximum:
            vkBlendOp = VK_BLEND_OP_MAX;
            break;
            
        default:
            assert(false);
            break;
    }
    
    return vkBlendOp;
}

static VkColorComponentFlags ConvertToVulkanColorWriteMask(ColorWriteMask colorMask)
{
    VkColorComponentFlags writeMask = 0x0;
    if (ColorWriteMaskRed & colorMask)
    {
        writeMask |= VK_COLOR_COMPONENT_R_BIT;
    }
    if (ColorWriteMaskGreen & colorMask)
    {
        writeMask |= VK_COLOR_COMPONENT_G_BIT;
    }
    if (ColorWriteMaskBlue & colorMask)
    {
        writeMask |= VK_COLOR_COMPONENT_B_BIT;
    }
    if (ColorWriteMaskAlpha & colorMask)
    {
        writeMask |= VK_COLOR_COMPONENT_A_BIT;
    }
    return writeMask;
}

static VkPipelineColorBlendAttachmentState CreateColorBlendState(const ColorAttachmentDesc& colorDes)
{
    VkPipelineColorBlendAttachmentState colorBlendState = {};
    colorBlendState.colorWriteMask = ConvertToVulkanColorWriteMask(colorDes.writeMask);
    colorBlendState.blendEnable = colorDes.blendingEnabled;
    colorBlendState.srcColorBlendFactor = ConvertToVulkanBlendFactor(colorDes.sourceRGBBlendFactor);
    colorBlendState.dstColorBlendFactor = ConvertToVulkanBlendFactor(colorDes.destinationRGBBlendFactor);
    colorBlendState.srcAlphaBlendFactor = ConvertToVulkanBlendFactor(colorDes.sourceAlphaBlendFactor);
    colorBlendState.dstAlphaBlendFactor = ConvertToVulkanBlendFactor(colorDes.destinationAplhaBlendFactor);
    colorBlendState.colorBlendOp = ConvertToVulkanBlendOp(colorDes.rgbBlendOperation);
    colorBlendState.alphaBlendOp = ConvertToVulkanBlendOp(colorDes.aplhaBlendOperation);
    
    return colorBlendState;
}

VKGraphicsPipeline::VKGraphicsPipeline(VulkanContextPtr context, const GraphicsPipelineDesc& des) : GraphicsPipeline(des), mGraphicsPipelineDes(des)
{
    mContext = context;
    memset(mStageSetOffsets, 0, ShaderStage_Max * DESCRIPTOR_TYPE_MAX * sizeof(uint32_t));
    
    mColorBlendStates.reserve(des.renderTargetCount);
    for (uint32_t i = 0; i < des.renderTargetCount; i ++)
    {
        mColorBlendStates.push_back(CreateColorBlendState(des.colorAttachmentDescriptors[i]));
    }
}

void VKGraphicsPipeline::AttachVertexShader(ShaderFunctionPtr shaderFunction)
{
    mShaders.push_back(std::dynamic_pointer_cast<VKShaderFunction>(shaderFunction));
}

void VKGraphicsPipeline::AttachFragmentShader(ShaderFunctionPtr shaderFunction)
{
    mShaders.push_back(std::dynamic_pointer_cast<VKShaderFunction>(shaderFunction));
}

void VKGraphicsPipeline::AttachGraphicsShader(GraphicsShaderPtr graphicsShader)
{
    mShader = std::dynamic_pointer_cast<VKGraphicsShader>(graphicsShader);
}

void VKGraphicsPipeline::AttachTaskShader(ShaderFunctionPtr shaderFunction)
{
    if (shaderFunction)
    {
        mTaskShader = std::dynamic_pointer_cast<VKShaderFunction>(shaderFunction);
        mShaders.push_back(mTaskShader);
    }
}

void VKGraphicsPipeline::AttachMeshShader(ShaderFunctionPtr shaderFunction)
{
    if (shaderFunction)
    {
        mMeshShader = std::dynamic_pointer_cast<VKShaderFunction>(shaderFunction);
        mShaders.push_back(mMeshShader);
    }
}

VkPipeline VKGraphicsPipeline::GetPipeline(const RenderPassFormat& format, VkRenderPass renderPass, FillMode fillMode)
{
    // 通常只有一两种附件组合。命中时只比较格式，不复制数组，也不按每帧的图像句柄创建 PSO。
    std::lock_guard<std::mutex> lock(mVariantsMutex);
    auto it = std::find_if(mVariants.begin(), mVariants.end(), [&](const PipelineVariant& variant)
    {
        return variant.depthFormat == format.depthFormat && variant.stencilFormat == format.stencilFormat &&
               variant.colorFormats == format.colorFormats;
    });
    if (it == mVariants.end())
    {
        mVariants.push_back({format.colorFormats, format.depthFormat, format.stencilFormat});
        it = mVariants.end() - 1;
        CreateVariant(*it, renderPass);
        if (it->pipeline == VK_NULL_HANDLE)
        {
            mVariants.pop_back();
            return VK_NULL_HANDLE;
        }
    }
    return fillMode == FillModeWireframe && it->wireframe != VK_NULL_HANDLE ? it->wireframe : it->pipeline;
}

void VKGraphicsPipeline::CreateVariant(PipelineVariant& variant, VkRenderPass renderPass)
{
    // 指向本次创建所用的临时状态，不能在创建下一种附件格式时复用这些指针。
    VkGraphicsPipelineCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;

    // 1、shader信息配置
    std::vector<VkPipelineShaderStageCreateInfo> shaderStages;

    if (mGraphicsPipelineDes.pipelineType == PipelineType::Mesh)
    {
        // Mesh Pipeline：task + mesh + fragment shader stages
        // 优先从 mTaskShader/mMeshShader/mShaders 读取（手动 AttachTaskShader/AttachMeshShader 路径）
        // 其次从 mShader 读取（AttachGraphicsShader 路径）

        // Task Shader
        if (mTaskShader)
        {
            VkPipelineShaderStageCreateInfo taskShaderStage = {};
            taskShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            taskShaderStage.stage = VK_SHADER_STAGE_TASK_BIT_EXT;
            taskShaderStage.module = mTaskShader->GetShaderModule();
            taskShaderStage.pName = mTaskShader->GetEntryName().c_str();
            shaderStages.push_back(taskShaderStage);
        }
        else if (mShader && mShader->IsMeshShader() && mShader->GetTaskShaderModule() != VK_NULL_HANDLE)
        {
            VkPipelineShaderStageCreateInfo taskShaderStage = {};
            taskShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            taskShaderStage.stage = VK_SHADER_STAGE_TASK_BIT_EXT;
            taskShaderStage.module = mShader->GetTaskShaderModule();
            taskShaderStage.pName = mShader->GetTaskEntryName().c_str();
            shaderStages.push_back(taskShaderStage);
        }

        // Mesh Shader
        if (mMeshShader)
        {
            VkPipelineShaderStageCreateInfo meshShaderStage = {};
            meshShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            meshShaderStage.stage = VK_SHADER_STAGE_MESH_BIT_EXT;
            meshShaderStage.module = mMeshShader->GetShaderModule();
            meshShaderStage.pName = mMeshShader->GetEntryName().c_str();
            shaderStages.push_back(meshShaderStage);
        }
        else if (mShader && mShader->IsMeshShader() && mShader->GetMeshShaderModule() != VK_NULL_HANDLE)
        {
            VkPipelineShaderStageCreateInfo meshShaderStage = {};
            meshShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            meshShaderStage.stage = VK_SHADER_STAGE_MESH_BIT_EXT;
            meshShaderStage.module = mShader->GetMeshShaderModule();
            meshShaderStage.pName = mShader->GetMeshEntryName().c_str();
            shaderStages.push_back(meshShaderStage);
        }

        // Fragment shader
        bool fragFound = false;
        for (auto& shaderFunc : mShaders)
        {
            if (shaderFunc && shaderFunc->GetShaderStage() == ShaderStage_Fragment)
            {
                VkPipelineShaderStageCreateInfo fragShaderStage = {};
                fragShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                fragShaderStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                fragShaderStage.module = shaderFunc->GetShaderModule();
                fragShaderStage.pName = shaderFunc->GetEntryName().c_str();
                shaderStages.push_back(fragShaderStage);
                fragFound = true;
                break;
            }
        }
        if (!fragFound && mShader && mShader->IsMeshShader() && mShader->GetFragmentShaderModule() != VK_NULL_HANDLE)
        {
            VkPipelineShaderStageCreateInfo fragShaderStage = {};
            fragShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            fragShaderStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            fragShaderStage.module = mShader->GetFragmentShaderModule();
            fragShaderStage.pName = mShader->GetFragmentEntryName().c_str();
            shaderStages.push_back(fragShaderStage);
        }
    }
    else
    {
        // 传统 Graphics Pipeline：vertex + fragment shader stages
        VkPipelineShaderStageCreateInfo vertexShaderStage = {};
        vertexShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        vertexShaderStage.stage = VK_SHADER_STAGE_VERTEX_BIT;
        vertexShaderStage.module = mShader->GetVertexShaderModule();
        vertexShaderStage.pName = mShader->GetVertexEntryName().c_str();
        shaderStages.push_back(vertexShaderStage);

        VkPipelineShaderStageCreateInfo fragmentShaderStage = {};
        fragmentShaderStage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        fragmentShaderStage.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        fragmentShaderStage.module = mShader->GetFragmentShaderModule();
        fragmentShaderStage.pName = mShader->GetFragmentEntryName().c_str();
        shaderStages.push_back(fragmentShaderStage);
    }

    createInfo.stageCount = (uint32_t)shaderStages.size();
    createInfo.pStages = shaderStages.data();

    //2、顶点输入状态
    VkPipelineVertexInputStateCreateInfo vertexInputInfo = {};
    vertexInputInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    // 顶点布局在首次创建时确定，后续切换附件格式时保留同一份数据。
    if (mPipelineLayout == VK_NULL_HANDLE && mGraphicsPipelineDes.pipelineType != PipelineType::Mesh)
    {
        mVertexInputLayout = mShader->GetVertexInputLayout();

        // 如果 GraphicsPipelineDesc 中指定了顶点属性格式，则覆盖 shader 反射的格式
        // 这对于 byte4 -> float4 归一化等场景非常重要
        const auto& pipelineAttributes = mGraphicsPipelineDes.vertexDescriptor.attributes;
        if (!pipelineAttributes.empty())
        {
            for (const auto& attr : pipelineAttributes)
            {
                for (auto& vertexAttr : mVertexInputLayout.attributeDescriptions)
                {
                    if (vertexAttr.location == attr.index)
                    {
                        vertexAttr.format = VulkanBufferUtil::ConvertVertexFormat(attr.format);
                        // 更新对应的 binding stride
                        uint32_t stride = VulkanBufferUtil::GetVertexFormatSize(attr.format);
                        for (auto& binding : mVertexInputLayout.inputBindings)
                        {
                            if (binding.binding == vertexAttr.binding)
                            {
                                binding.stride = stride;
                                break;
                            }
                        }
                        break;
                    }
                }
            }
        }
    }

    //3、顶点输入组装
    VkPipelineInputAssemblyStateCreateInfo vertexAssemblyCreateInfo = {};
    vertexAssemblyCreateInfo.primitiveRestartEnable = VK_FALSE;
    vertexAssemblyCreateInfo.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;     //todo 这里还需要根据实际情况修改
    vertexAssemblyCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;

    if (mGraphicsPipelineDes.pipelineType != PipelineType::Mesh)
    {
        vertexInputInfo.vertexBindingDescriptionCount = (uint32_t)mVertexInputLayout.inputBindings.size();
        vertexInputInfo.pVertexBindingDescriptions = mVertexInputLayout.inputBindings.data();
        vertexInputInfo.vertexAttributeDescriptionCount = (uint32_t)mVertexInputLayout.attributeDescriptions.size();
        vertexInputInfo.pVertexAttributeDescriptions = mVertexInputLayout.attributeDescriptions.data();
        createInfo.pVertexInputState = &vertexInputInfo;
        createInfo.pInputAssemblyState = &vertexAssemblyCreateInfo;
    }

    //5、视口状态
    VkPipelineViewportStateCreateInfo pipelineViewportStateCreateInfo = {};
    pipelineViewportStateCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    pipelineViewportStateCreateInfo.scissorCount = 1;
    pipelineViewportStateCreateInfo.viewportCount = 1;

    VkViewport viewport;
    viewport.x = 0;
    viewport.y = 0;
    viewport.width = 1;
    viewport.height = 1;
    viewport.minDepth = 0.0f;
    viewport.maxDepth = 1.0f;

    VkRect2D rect2D;
    rect2D.offset.x = 0;
    rect2D.offset.y = 0;
    rect2D.extent.height = 1;
    rect2D.extent.width = 1;

    pipelineViewportStateCreateInfo.pViewports = &viewport;
    pipelineViewportStateCreateInfo.pScissors = &rect2D;

    createInfo.pViewportState = &pipelineViewportStateCreateInfo;

    //6、光栅化状态
    VkPipelineRasterizationStateCreateInfo rasterInfo = {};
    rasterInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterInfo.depthClampEnable = VK_FALSE;
    rasterInfo.rasterizerDiscardEnable = VK_FALSE;
    rasterInfo.polygonMode = (mGraphicsPipelineDes.fillMode == FillModeWireframe) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rasterInfo.cullMode = VK_CULL_MODE_NONE;
    // 从 GraphicsPipelineDesc 读取剔除模式
    if (mGraphicsPipelineDes.cullMode == CullModeFront)
        rasterInfo.cullMode = VK_CULL_MODE_FRONT_BIT;
    else if (mGraphicsPipelineDes.cullMode == CullModeBack)
        rasterInfo.cullMode = VK_CULL_MODE_BACK_BIT;
    rasterInfo.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;   //注意这里设置为逆时针
    rasterInfo.depthBiasEnable = VK_TRUE;
    rasterInfo.lineWidth = 1;
    createInfo.pRasterizationState = &rasterInfo;

    //7、多重采样信息
    VkSampleMask sampleMask = ~0u;
    VkPipelineMultisampleStateCreateInfo multiSampleInfo = {};
    multiSampleInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multiSampleInfo.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    multiSampleInfo.sampleShadingEnable = VK_FALSE;
    multiSampleInfo.minSampleShading = 0;
    multiSampleInfo.pSampleMask = &sampleMask;
    multiSampleInfo.alphaToCoverageEnable = VK_FALSE;
    multiSampleInfo.alphaToOneEnable = VK_FALSE;
    createInfo.pMultisampleState = &multiSampleInfo;

    //8、深度和模板状态
    VKDepthStencilState depthStencilDes = VKDepthStencilState(mGraphicsPipelineDes.depthStencilDescriptor);
    createInfo.pDepthStencilState = &depthStencilDes.GetDepthStencilStateCreateInfo();

    //9、颜色混合状态
    VkPipelineColorBlendStateCreateInfo colorBlendInfo = {};
    colorBlendInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlendInfo.logicOpEnable = VK_FALSE;
    colorBlendInfo.logicOp = VK_LOGIC_OP_COPY;
    colorBlendInfo.attachmentCount = (uint32_t)mColorBlendStates.size();
    colorBlendInfo.pAttachments = mColorBlendStates.data();
    createInfo.pColorBlendState = &colorBlendInfo;

    //10、动态状态
    std::vector<VkDynamicState> dynamicStates;
    dynamicStates.push_back(VK_DYNAMIC_STATE_VIEWPORT);
    dynamicStates.push_back(VK_DYNAMIC_STATE_SCISSOR);
    if (mContext->vulkanExtension.enableExtendedDynamicState)
    {
        dynamicStates.push_back(VK_DYNAMIC_STATE_CULL_MODE_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_FRONT_FACE_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_STENCIL_OP_EXT);
    }
    //dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_BIAS);
    dynamicStates.push_back(VK_DYNAMIC_STATE_STENCIL_REFERENCE);

    // Mesh Pipeline 不使用输入装配，因此不需要 PRIMITIVE_TOPOLOGY 动态状态
    if (mContext->vulkanExtension.enableExtendedDynamicState &&
        mGraphicsPipelineDes.pipelineType != PipelineType::Mesh)
    {
        dynamicStates.push_back(VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT);
        // The current SoA vertex-stream API exposes buffer offsets but no explicit stride.
        // Keep the pipeline stride authoritative until RenderEncoder exposes that value:
        // dynamicStates.push_back(VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT);
    }

    if (mContext->vulkanExtension.enableExtendedDynamicState3)
    {
        const auto& f = mContext->vulkanExtension.extendedDynamicState3;
        if (f.extendedDynamicState3DepthClampEnable) dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT);
        if (f.extendedDynamicState3PolygonMode) dynamicStates.push_back(VK_DYNAMIC_STATE_POLYGON_MODE_EXT);
        if (f.extendedDynamicState3RasterizationSamples) dynamicStates.push_back(VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT);
        if (f.extendedDynamicState3SampleMask) dynamicStates.push_back(VK_DYNAMIC_STATE_SAMPLE_MASK_EXT);
        if (f.extendedDynamicState3AlphaToCoverageEnable) dynamicStates.push_back(VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT);
        if (f.extendedDynamicState3AlphaToOneEnable) dynamicStates.push_back(VK_DYNAMIC_STATE_ALPHA_TO_ONE_ENABLE_EXT);
        if (f.extendedDynamicState3LogicOpEnable) dynamicStates.push_back(VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT);
        if (f.extendedDynamicState3ColorBlendEnable) dynamicStates.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT);
        if (f.extendedDynamicState3ColorBlendEquation) dynamicStates.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT);
        if (f.extendedDynamicState3ColorWriteMask) dynamicStates.push_back(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);

        // The remaining state3 commands require optional companion extensions and engine states
        // (tessellation, transform feedback, conservative/depth-clip/sample-location/advanced-blend,
        // provoking-vertex, line-rasterization, or vendor-specific rasterization modes). They are
        // intentionally not declared dynamic until RenderCore exposes those states.
    }
    if (mContext->vulkanExtension.enableVertexInputDynamicState &&
        mGraphicsPipelineDes.pipelineType != PipelineType::Mesh)
        dynamicStates.push_back(VK_DYNAMIC_STATE_VERTEX_INPUT_EXT);
    if (mContext->vulkanExtension.enableColorWrite)
        dynamicStates.push_back(VK_DYNAMIC_STATE_COLOR_WRITE_ENABLE_EXT);
    if (mContext->vulkanExtension.enableExtendedDynamicState2)
    {
        dynamicStates.push_back(VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE_EXT);
        dynamicStates.push_back(VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE_EXT);
        if (mGraphicsPipelineDes.pipelineType != PipelineType::Mesh)
        {
            dynamicStates.push_back(VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT);
        }

        // VK_DYNAMIC_STATE_PATCH_CONTROL_POINTS_EXT / vkCmdSetPatchControlPointsEXT are not
        // enabled because RenderCore currently has no tessellation pipeline state.
        // VK_DYNAMIC_STATE_LOGIC_OP_EXT / vkCmdSetLogicOpEXT are not enabled because
        // GraphicsPipelineDesc currently has no configurable logic-op state.
    }
    VkPipelineDynamicStateCreateInfo dynamicStateCreateInfo = {};
    dynamicStateCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicStateCreateInfo.dynamicStateCount = (uint32_t)dynamicStates.size();
    dynamicStateCreateInfo.pDynamicStates = dynamicStates.data();
    createInfo.pDynamicState = &dynamicStateCreateInfo;

    //11、pipelayout
    if (mPipelineLayout == VK_NULL_HANDLE)
    {
        CreatePipelineLayout();
        if (mPipelineLayout == VK_NULL_HANDLE)
        {
            LOG_ERROR("VKGraphicsPipeline: failed to create shared pipeline layout");
            return;
        }
    }
    createInfo.layout = mPipelineLayout;

    //12、例如dynamic rendering相关的
    VkPipelineRenderingCreateInfoKHR pipelineRenderingCreateInfo = {};
    if (mContext->vulkanExtension.enableDynamicRendering)
    {
        // New create info to define color, depth and stencil attachments at pipeline create time
        pipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR;
        pipelineRenderingCreateInfo.colorAttachmentCount = (uint32_t)variant.colorFormats.size();
        pipelineRenderingCreateInfo.pColorAttachmentFormats = variant.colorFormats.data();
        pipelineRenderingCreateInfo.depthAttachmentFormat = variant.depthFormat;
        pipelineRenderingCreateInfo.stencilAttachmentFormat = variant.stencilFormat;
        createInfo.pNext = &pipelineRenderingCreateInfo;
    }
    else
    {
        createInfo.renderPass = renderPass;
    }
    
    VkResult result = vkCreateGraphicsPipelines(mContext->device, mContext->pipelineCache, 1, &createInfo, nullptr, &variant.pipeline);
    if (result != VK_SUCCESS)
    {
        LOG_ERROR("VKGraphicsPipeline: create pipeline failed: %d", (int)result);
        return;
    }

    // 当 VK_EXT_extended_dynamic_state3 不可用（Adreno 等移动 GPU）时，运行时无法动态切换
    // polygonMode，必须创建静态 polygonMode=LINE 的线框变体 PSO。SetFillMode 时切换到这个变体。
    if ((!mContext->vulkanExtension.enableExtendedDynamicState3 ||
         !mContext->vulkanExtension.extendedDynamicState3.extendedDynamicState3PolygonMode) &&
        rasterInfo.polygonMode != VK_POLYGON_MODE_LINE)
    {
        // 复用当前 createInfo，仅把 polygonMode 改为 LINE 创建线框变体
        VkGraphicsPipelineCreateInfo wireCreateInfo = createInfo;
        VkPipelineRasterizationStateCreateInfo wireRasterInfo = rasterInfo;
        wireRasterInfo.polygonMode = VK_POLYGON_MODE_LINE;
        wireCreateInfo.pRasterizationState = &wireRasterInfo;

        VkResult wfResult = vkCreateGraphicsPipelines(mContext->device, mContext->pipelineCache, 1, &wireCreateInfo, nullptr, &variant.wireframe);
        if (wfResult != VK_SUCCESS)
        {
            LOG_WARN("VKGraphicsPipeline: create wireframe variant failed: %d", (int)wfResult);
            variant.wireframe = VK_NULL_HANDLE;
        }
    }
}

void VKGraphicsPipeline::CreatePipelineLayout()
{
    // 收集 push constants 的辅助 lambda
    auto collectPushConstants = [&](const VKShaderFunctionPtr& shaderFunc)
    {
        if (!shaderFunc) return;
        const auto& pcs = shaderFunc->GetPushConstants();
        for (const auto& pc : pcs)
        {
            bool found = false;
            for (auto& existing : mPushConstants)
            {
                if (existing.name == pc.name)
                {
                    existing.stageFlags |= pc.stageFlags;
                    found = true;
                    break;
                }
            }
            if (!found)
                mPushConstants.push_back(pc);
        }
    };

    // 对合并后的 push constant blocks 重排全局 offset
    // 每个 shader stage 内部各 block 已有正确偏移（由 ShaderCompiler 保证不重叠），
    // 但跨 stage 合并后不同 stage 的 block 可能 offset 冲突（都从 0 开始）。
    // 此处按 stage 分桶，每桶内连续分配，确保全局 offset 唯一。
    auto reassignPushConstantOffsets = [](std::vector<PushConstantMeta>& pcs)
    {
        if (pcs.size() <= 1) return;
        // 按 stageFlags 分组（同一个 stage 内的 block 保持相对偏移不变）
        std::map<VkShaderStageFlags, std::vector<PushConstantMeta*>> stageBuckets;
        for (auto& pc : pcs)
            stageBuckets[pc.stageFlags].push_back(&pc);

        // 同一 stage 内按 offset 排序
        for (auto& [stage, bucket] : stageBuckets)
        {
            std::sort(bucket.begin(), bucket.end(),
                [](const PushConstantMeta* a, const PushConstantMeta* b) {
                    return a->offset < b->offset;
                });
        }

        uint32_t globalBase = 0;
        for (auto& [stage, bucket] : stageBuckets)
        {
            // 计算这个 stage 内需要的总空间
            uint32_t stageEnd = 0;
            for (const auto* pc : bucket)
            {
                uint32_t end = pc->offset + pc->size;
                if (end > stageEnd) stageEnd = end;
            }
            // 16 字节对齐
            stageEnd = (stageEnd + 15) & ~15u;

            // 这个 stage 的第一个 block 的原始 stage 内偏移
            uint32_t stageBase = bucket[0]->offset;
            for (auto* pc : bucket)
            {
                pc->offset = globalBase + (pc->offset - stageBase);
            }

            globalBase += stageEnd;
        }
    };

    mPushConstants.clear();
    mPushConstantBindings.clear();
    if (mGraphicsPipelineDes.pipelineType == PipelineType::Mesh)
    {
        // Mesh pipeline：构建管线布局
        // 路径1: 手动 AttachTaskShader/AttachMeshShader 路径 -> 从 mTaskShader/mMeshShader/mShaders 收集
        // 路径2: AttachGraphicsShader 路径 -> 从 mShader 的 descriptor set layouts 获取
        
        bool useManualPath = (mTaskShader || mMeshShader);
        
        if (useManualPath)
        {
            // 路径1: 从各个 VKShaderFunction 的反射数据构建管线布局
            std::map<uint32_t, std::vector<VkDescriptorSetLayoutBinding>> setGroups;

            auto collectDescriptorSets = [&](const VKShaderFunctionPtr& shaderFunc)
            {
                if (!shaderFunc) return;
                const auto& desSets = shaderFunc->GetDescriptorSets();
                for (const auto& desSet : desSets)
                {
                    for (const auto& binding : desSet.bindings)
                    {
                        auto& groupBindings = setGroups[desSet.set_number];
                        bool found = false;
                        for (auto& existing : groupBindings)
                        {
                            if (existing.binding == binding.binding)
                            {
                                existing.stageFlags |= binding.stageFlags;
                                found = true;
                                break;
                            }
                        }
                        if (!found)
                        {
                            VkDescriptorSetLayoutBinding newBinding = binding;
                            newBinding.stageFlags = VK_SHADER_STAGE_ALL;
                            groupBindings.push_back(newBinding);
                        }
                    }
                }
            };

            collectDescriptorSets(mTaskShader);
            collectDescriptorSets(mMeshShader);
            for (auto& shaderFunc : mShaders)
            {
                if (shaderFunc && shaderFunc->GetShaderStage() == ShaderStage_Fragment)
                {
                    collectDescriptorSets(shaderFunc);
                    break;
                }
            }

            // 收集 push constants
            collectPushConstants(mTaskShader);
            collectPushConstants(mMeshShader);
            for (auto& shaderFunc : mShaders)
            {
                if (shaderFunc && shaderFunc->GetShaderStage() == ShaderStage_Fragment)
                {
                    collectPushConstants(shaderFunc);
                    break;
                }
            }

            // 跨 stage 合并后重排全局 offset，避免不同 stage 的 block 共享地址空间
            reassignPushConstantOffsets(mPushConstants);

            // 计算 push constant range
            VkPushConstantRange pcRange = {};
            for (const auto& pc : mPushConstants)
            {
                pcRange.stageFlags |= pc.stageFlags;
                uint32_t end = pc.offset + pc.size;
                if (end > pcRange.size)
                    pcRange.size = end;
            }

            if (setGroups.empty())
            {
                VkPipelineLayoutCreateInfo pipelineLayoutInfo = {};
                pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
                vkCreatePipelineLayout(mContext->device, &pipelineLayoutInfo, nullptr, &mPipelineLayout);
                return;
            }

            bool enablePushDesDescriptor = mContext->vulkanExtension.enablePushDesDescriptor;
            for (const auto& [setIndex, bindings] : setGroups)
            {
                VkDescriptorSetLayoutCreateInfo layoutCreateInfo = {};
                layoutCreateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                if (enablePushDesDescriptor)
                {
                    layoutCreateInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
                }
                layoutCreateInfo.bindingCount = (uint32_t)bindings.size();
                layoutCreateInfo.pBindings = bindings.data();
                VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
                vkCreateDescriptorSetLayout(mContext->device, &layoutCreateInfo, nullptr, &setLayout);
                mMeshDescriptorSetLayouts.push_back(setLayout);
            }

            VkPipelineLayoutCreateInfo pipelineLayoutInfo = {};
            pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            pipelineLayoutInfo.setLayoutCount = (uint32_t)mMeshDescriptorSetLayouts.size();
            pipelineLayoutInfo.pSetLayouts = mMeshDescriptorSetLayouts.data();
            if (pcRange.size > 0)
            {
                pipelineLayoutInfo.pushConstantRangeCount = 1;
                pipelineLayoutInfo.pPushConstantRanges = &pcRange;
            }

            if (vkCreatePipelineLayout(mContext->device, &pipelineLayoutInfo, nullptr, &mPipelineLayout) != VK_SUCCESS)
            {
                LOG_INFO("failed to create mesh pipeline layout!");
            }
        }
        else if (mShader && mShader->IsMeshShader())
        {
            // 路径2: 从 VKGraphicsShader 获取 push constants
            mPushConstants = mShader->GetPushConstants();
            mPushConstantBindings = mShader->GetPushConstantBindings();
            reassignPushConstantOffsets(mPushConstants);

            VkPushConstantRange pcRange = {};
            for (const auto& pc : mPushConstants)
            {
                pcRange.stageFlags |= pc.stageFlags;
                uint32_t end = pc.offset + pc.size;
                if (end > pcRange.size)
                {
                    pcRange.size = end;
                } 
            }

            const std::vector<VkDescriptorSetLayout>& desLayouts = mShader->GetDescriptorSetLayouts();
            VkPipelineLayoutCreateInfo pipelineLayoutInfo = {};
            pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            pipelineLayoutInfo.setLayoutCount = (uint32_t)desLayouts.size();
            pipelineLayoutInfo.pSetLayouts = desLayouts.data();
            if (pcRange.size > 0)
            {
                pipelineLayoutInfo.pushConstantRangeCount = 1;
                pipelineLayoutInfo.pPushConstantRanges = &pcRange;
            }

            if (vkCreatePipelineLayout(mContext->device, &pipelineLayoutInfo, nullptr, &mPipelineLayout) != VK_SUCCESS)
            {
                LOG_INFO("failed to create mesh pipeline layout!");
            }
        }
        else
        {
            // 无 shader，创建空 pipeline layout
            VkPipelineLayoutCreateInfo pipelineLayoutInfo = {};
            pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            vkCreatePipelineLayout(mContext->device, &pipelineLayoutInfo, nullptr, &mPipelineLayout);
        }
    }
    else
    {
        // 传统 Graphics Pipeline：使用 VKGraphicsShader 的 descriptor set layouts
        mPushConstants = mShader->GetPushConstants();
        mPushConstantBindings = mShader->GetPushConstantBindings();
        reassignPushConstantOffsets(mPushConstants);

        VkPushConstantRange pcRange = {};
        for (const auto& pc : mPushConstants)
        {
            pcRange.stageFlags |= pc.stageFlags;
            uint32_t end = pc.offset + pc.size;
            if (end > pcRange.size)
            {
                pcRange.size = end;
            }
        }

        const std::vector<VkDescriptorSetLayout>& desLayouts = mShader->GetDescriptorSetLayouts();
        VkPipelineLayoutCreateInfo pipelineLayoutInfo = {};
        pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pipelineLayoutInfo.setLayoutCount = (uint32_t)desLayouts.size();
        pipelineLayoutInfo.pSetLayouts = desLayouts.data();
        if (pcRange.size > 0)
        {
            pipelineLayoutInfo.pushConstantRangeCount = 1;
            pipelineLayoutInfo.pPushConstantRanges = &pcRange;
        }

        if (vkCreatePipelineLayout(mContext->device, &pipelineLayoutInfo, nullptr, &mPipelineLayout) != VK_SUCCESS)
        {
            LOG_INFO("failed to create compute pipeline layout!");
        }
    }
}

VKGraphicsShaderPtr VKGraphicsPipeline::GetCurrentShader() const
{
    return mShader;
}

uint32_t VKGraphicsPipeline::GetResourceBindIndex(const std::string& resourceName) const
{
    if (!mShader)
    {
        return (uint32_t)-1;
    }
    return mShader->GetResourceBindIndex(resourceName);
}

uint32_t VKGraphicsPipeline::GetSetOffset(DescriptorType descriptorType) const
{
    if (!mShader)
    {
        return 0;
    }
    return mShader->GetSetOffset(descriptorType);
}

const uint32_t* VKGraphicsPipeline::GetMeshThreadgroupSize() const
{
    if (!mShader)
    {
        static const uint32_t d[3] = {1, 1, 1};
        return d;
    }
    return mShader->GetMeshThreadgroupSize();
}

const uint32_t* VKGraphicsPipeline::GetTaskThreadgroupSize() const
{
    if (!mShader)
    {
        static const uint32_t d[3] = {1, 1, 1};
        return d;
    }
    return mShader->GetTaskThreadgroupSize();
}

const PushConstantMeta* VKGraphicsPipeline::GetPushConstantByName(const std::string& resourceName) const
{
    for (const auto& pc : mPushConstants)
    {
        if (pc.name == resourceName)
            return &pc;
    }
    return nullptr;
}

const PushConstantMeta* VKGraphicsPipeline::GetPushConstantByBinding(uint32_t set, uint32_t binding) const
{
	for (const auto& pc : mPushConstants)
	{
        if (pc.originalSet == set && pc.originalBinding == binding)
        {
            return &pc;
        }
	}
    return nullptr;
}

NAMESPACE_RENDERCORE_END
