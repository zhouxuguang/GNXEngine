//
//  VKComputePipeline.cpp
//  rendercore
//
//  Created by zhouxuguang on 2024/5/25.
//

#include "VKComputePipeline.h"
#include "VKShaderFunction.h"
#include "Runtime/BaseLib/include/DebugBreaker.h"
#include "Runtime/BaseLib/include/LogService.h"

NAMESPACE_RENDERCORE_BEGIN

#if 0
VkDescriptorSetLayout CreateComputeDescriptorSetLayout(VkDevice device)
{
    std::array<VkDescriptorSetLayoutBinding, 3> layoutBindings{};
    layoutBindings[0].binding = 0;
    layoutBindings[0].descriptorCount = 1;
    layoutBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_com;
    layoutBindings[0].pImmutableSamplers = nullptr;
    layoutBindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    layoutBindings[1].binding = 1;
    layoutBindings[1].descriptorCount = 1;
    layoutBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    layoutBindings[1].pImmutableSamplers = nullptr;
    layoutBindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    layoutBindings[2].binding = 2;
    layoutBindings[2].descriptorCount = 1;
    layoutBindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    layoutBindings[2].pImmutableSamplers = nullptr;
    layoutBindings[2].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo layoutInfo = {};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 3;
    layoutInfo.pBindings = layoutBindings.data();
    
    VkDescriptorSetLayout computeDescriptorSetLayout = VK_NULL_HANDLE;

    if (vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &computeDescriptorSetLayout) != VK_SUCCESS) 
    {
        printf("failed to create compute descriptor set layout!\n");
    }
    
    return computeDescriptorSetLayout;
}
#endif

VKComputePipeline::VKComputePipeline(VulkanContextPtr context, const ShaderCode& shaderSource) : ComputePipeline(nullptr), mContext(context)
{
    memset(mStageSetOffsets, 0, sizeof(uint32_t) * DESCRIPTOR_TYPE_MAX);
    
    // 这里spir-v的二进制还需要进行载入
    std::shared_ptr<VKShaderFunction> shaderFunction = std::make_shared<VKShaderFunction>(context);
    shaderFunction = shaderFunction->initWithShaderSourceInner(shaderSource, ShaderStage_Compute);
    assert(shaderFunction);
    
    mWorkGroupSize = shaderFunction->GetWorkGroupSize();
    
    VkPipelineShaderStageCreateInfo computeShaderStageInfo = {};
    computeShaderStageInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    computeShaderStageInfo.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    computeShaderStageInfo.module = shaderFunction->GetShaderModule();
    computeShaderStageInfo.pName = shaderFunction->GetEntryName().c_str();
    
// 根据shader反射出来的DescriptorSet信息创建各个DescriptorSetLayout
    const DescriptorSetLayoutDataVec& desSetLayouts = shaderFunction->GetDescriptorSets();
    std::vector<VkDescriptorSetLayout> desLayouts;
    desLayouts.resize(desSetLayouts.size());
    for (int i = 0; i < desSetLayouts.size(); i ++)
    {
        mStageSetOffsets[desSetLayouts[i].descriptorType] = i;
        if (vkCreateDescriptorSetLayout(mContext->device, &desSetLayouts[i].create_info, nullptr, desLayouts.data() + i) != VK_SUCCESS)
        {
            LOG_INFO("failed to create compute descriptor set layout!\n");
            baselib::DebugBreak();
        }
    }
    mDescriptorSetLayouts = std::move(desLayouts);

    // 收集 push constant blocks
    const auto& shaderPushConstants = shaderFunction->GetPushConstants();
    VkPushConstantRange pcRange = {};
    for (const auto& pc : shaderPushConstants)
    {
        mPushConstants.push_back(pc);
        // 同一 shader 中所有 push constant block 共享 compute stage
        pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        uint32_t end = pc.offset + pc.size;
        if (end > pcRange.size)
            pcRange.size = (end + 15) & ~15u; // 16 字节对齐
    }

    // 创建管线布局
    VkPipelineLayoutCreateInfo pipelineLayoutInfo = {};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = (uint32_t)mDescriptorSetLayouts.size();
    pipelineLayoutInfo.pSetLayouts = mDescriptorSetLayouts.data();
    if (pcRange.size > 0)
    {
        pipelineLayoutInfo.pushConstantRangeCount = 1;
        pipelineLayoutInfo.pPushConstantRanges = &pcRange;
    }

    if (vkCreatePipelineLayout(mContext->device, &pipelineLayoutInfo, nullptr, &mPipelineLayout) != VK_SUCCESS)
    {
        LOG_INFO("failed to create compute pipeline layout!");
        baselib::DebugBreak();
    }
    
    // 创建管线
    VkComputePipelineCreateInfo pipelineInfo = {};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipelineInfo.layout = mPipelineLayout;
    pipelineInfo.stage = computeShaderStageInfo;

    if (vkCreateComputePipelines(mContext->device, mContext->pipelineCache, 1, &pipelineInfo, nullptr, &mPipeline) != VK_SUCCESS)
    {
        LOG_INFO("failed to create compute pipeline!\n");
        baselib::DebugBreak();
    }
    
    SpvReflectShaderModule computeShaderModule = {};
    SpvReflectResult result = spvReflectCreateShaderModule(shaderSource.size(), shaderSource.data(), &computeShaderModule);
    assert(result == SPV_REFLECT_RESULT_SUCCESS);
    CollectResource(computeShaderModule);
    spvReflectDestroyShaderModule(&computeShaderModule);
}

VKComputePipeline::~VKComputePipeline()
{
    if (mPipeline)
    {
        SafeDestroyPipeline(*mContext, mPipeline);
        mPipeline = VK_NULL_HANDLE;
    }
    if (mContext->device != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(mContext->device, mPipelineLayout, nullptr);
        for (auto layout : mDescriptorSetLayouts)
            vkDestroyDescriptorSetLayout(mContext->device, layout, nullptr);
    }
}

void VKComputePipeline::GetThreadGroupSizes(uint32_t &x, uint32_t &y, uint32_t &z)
{
    x = mWorkGroupSize.x;
    y = mWorkGroupSize.y;
    z = mWorkGroupSize.z;
}

void VKComputePipeline::CollectResource(SpvReflectShaderModule shaderModule)
{
    uint32_t count = 0;
    SpvReflectResult result = spvReflectEnumerateDescriptorSets(&shaderModule, &count, NULL);
    assert(result == SPV_REFLECT_RESULT_SUCCESS);

    std::vector<SpvReflectDescriptorSet*> sets(count);
    result = spvReflectEnumerateDescriptorSets(&shaderModule, &count, sets.data());
    assert(result == SPV_REFLECT_RESULT_SUCCESS);

    std::vector<DescriptorSetLayoutData> setLayouts(sets.size(), DescriptorSetLayoutData{});
    
    for (size_t iSet = 0; iSet < sets.size(); ++iSet)
    {
        // 当前的set
        const SpvReflectDescriptorSet& reflDesSet = *(sets[iSet]);
        
        for (uint32_t iBinding = 0; iBinding < reflDesSet.binding_count; ++iBinding)
        {
            const SpvReflectDescriptorBinding& reflBinding = *(reflDesSet.bindings[iBinding]);

            if (mReflectionDatas.find(reflBinding.name) == mReflectionDatas.end())
            {
                std::string resourceName = reflBinding.name;
                uint32_t set = reflBinding.set;
                uint32_t binding = reflBinding.binding;
                uint32_t descriptorCount = 1;
                for (uint32_t iDim = 0; iDim < reflBinding.array.dims_count; ++iDim)
                {
                    descriptorCount *= reflBinding.array.dims[iDim];
                }
                VkDescriptorType descriptorType = static_cast<VkDescriptorType>(reflBinding.descriptor_type);
                VkShaderStageFlags shaderStageFlag = VK_SHADER_STAGE_ALL;

                BindMetaData metaData{set, binding, descriptorCount, descriptorType, shaderStageFlag};
                mReflectionDatas[resourceName] = metaData;
            }
        }
    }
}

uint32_t VKComputePipeline::GetResourceBindIndex(const std::string& resourceName) const
{
	auto bindData = mReflectionDatas.find(resourceName);
	if (bindData == mReflectionDatas.end())
	{
		LogMissingResourceOnce(resourceName);
        return -1;
	}
    return bindData->second.binding;
}

void VKComputePipeline::LogMissingResourceOnce(const std::string& resourceName) const
{
    if (mLoggedMissingResources.find(resourceName) != mLoggedMissingResources.end())
    {
        return;
    }
    mLoggedMissingResources.insert(resourceName);

    LOG_WARN("VKComputePipeline: 着色器未声明资源 '%s'，本次绑定被忽略（同资源后续不再提示）",
             resourceName.c_str());
}

const PushConstantMeta* VKComputePipeline::GetPushConstantByName(const std::string& resourceName) const
{
    for (const auto& pc : mPushConstants)
    {
        if (pc.name == resourceName)
            return &pc;
    }
    return nullptr;
}

const PushConstantMeta* VKComputePipeline::GetPushConstantByBinding(uint32_t set, uint32_t binding) const
{
    auto it = mPushConstantBindings.find(std::make_pair(set, binding));
    if (it != mPushConstantBindings.end())
        return &it->second;
    return nullptr;
}

NAMESPACE_RENDERCORE_END
