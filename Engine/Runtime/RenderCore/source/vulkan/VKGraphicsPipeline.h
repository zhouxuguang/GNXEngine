//
//  VKGraphicsPipeline.h
//  rendercore
//
//  Created by zhouxuguang on 2024/5/26.
//

#ifndef GNX_ENGINE_VKGRAPHICS_PIPELINE_INVSDGVJKGJS
#define GNX_ENGINE_VKGRAPHICS_PIPELINE_INVSDGVJKGJS

#include "VulkanContext.h"
#include "GraphicsPipeline.h"
#include "VKShaderFunction.h"
#include "VKTextureBase.h"
#include <mutex>

NAMESPACE_RENDERCORE_BEGIN

struct RenderPassFormat
{
    std::vector<VkFormat> colorFormats;
    VkFormat depthFormat = VK_FORMAT_UNDEFINED;
    VkFormat stencilFormat = VK_FORMAT_UNDEFINED;
    // 动态渲染的结束屏障、传统渲染通道和纹理布局追踪共用同一份最终布局。
    std::vector<VkImageLayout> colorFinalLayouts;

    // 颜色附件 loadOp/storeOp（默认 CLEAR/STORE）。
    // 中间 RT 复用（如 Skybox 保留 DeferredLighting 结果）时 loadOp 应为 LOAD。
    std::vector<VkAttachmentLoadOp> colorLoadOps;
    std::vector<VkAttachmentStoreOp> colorStoreOps;

    // 深度/模板附件在 renderpass 中使用的布局（读写 vs 只读）。
    // 默认读写布局；只读深度（如 GBuffer 复用 PreDepth）时由 CreateRenderEncoder 置为 READ_ONLY。
    VkImageLayout depthLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkImageLayout stencilLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    // 深度/模板附件 loadOp（默认 CLEAR；只读深度复用时应为 LOAD）
    VkAttachmentLoadOp depthLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    VkAttachmentStoreOp depthStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkAttachmentLoadOp stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    VkAttachmentStoreOp stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
};

struct RenderPassImage
{
    bool isPresentStage = false;
    std::vector<VkImage> colorImages;
    VkImage depthImage = VK_NULL_HANDLE;
    VkImage stencilImage = VK_NULL_HANDLE;
};

struct RenderPassTexture
{
    std::vector<VKTextureBasePtr> colorTextures;
    VKTextureBasePtr depthTexture = nullptr;
    VKTextureBasePtr stencilTexture = nullptr;
};

struct RenderPassImageView
{
    std::vector<VkImageView> colorImages;
    VkImageView depthImage = VK_NULL_HANDLE;
    VkImageView stencilImage = VK_NULL_HANDLE;
};

class VKGraphicsPipeline : public GraphicsPipeline
{
public:
    VKGraphicsPipeline(VulkanContextPtr context, const GraphicsPipelineDesc& des);
    
    ~VKGraphicsPipeline()
    {
        for (const auto& variant : mVariants)
        {
            if (variant.pipeline != VK_NULL_HANDLE)
                SafeDestroyPipeline(*mContext, variant.pipeline);
            if (variant.wireframe != VK_NULL_HANDLE)
                SafeDestroyPipeline(*mContext, variant.wireframe);
        }
        if (mPipelineLayout != VK_NULL_HANDLE)
        {
            vkDestroyPipelineLayout(mContext->device, mPipelineLayout, nullptr);
            mPipelineLayout = VK_NULL_HANDLE;
        }
        for (auto& layout : mMeshDescriptorSetLayouts)
        {
            if (layout != VK_NULL_HANDLE)
            {
                vkDestroyDescriptorSetLayout(mContext->device, layout, nullptr);
            }
        }
        mMeshDescriptorSetLayouts.clear();
    }
    
    void AttachVertexShader(ShaderFunctionPtr shaderFunction) override;
    
    void AttachFragmentShader(ShaderFunctionPtr shaderFunction) override;

    void AttachGraphicsShader(GraphicsShaderPtr graphicsShader) override;
    
    virtual void AttachTaskShader(ShaderFunctionPtr shaderFunction) override;
    virtual void AttachMeshShader(ShaderFunctionPtr shaderFunction) override;
    
    VkPipeline GetPipeline(const RenderPassFormat& format, VkRenderPass renderPass, FillMode fillMode);
    
    VkPipelineLayout GetPipelineLayout() const
    {
        return mPipelineLayout;
    }
    
    uint32_t GetDescriptorOffset(ShaderStage stage, DescriptorType type) const
    {
        return mStageSetOffsets[stage][type];
    }

    VkDescriptorSet GetDescriptorSet(uint32_t index) const
    {
        return mDescriptorSets[index];
    }

    /*uint32_t GetSetCount() const
    {
        return mDescriptorSets.size();
    }

    const std::vector<VkDescriptorSet>& GetDescriptorSets() const
    {
        return mDescriptorSets;
    }*/
    
    void SetCurrentFrameIndex(uint32_t currentFrameIndex)
    {
        mCurrentFrameIndex = currentFrameIndex;
        if (mShader)
        {
            mShader->SetCurrentFrameIndex(mCurrentFrameIndex);
        }
    }

    VKGraphicsShaderPtr GetCurrentShader() const;

    const VertexInputLayout& GetVertexInputLayout() const { return mVertexInputLayout; }
    const std::vector<VkPipelineColorBlendAttachmentState>& GetColorBlendStates() const { return mColorBlendStates; }
    
    // 获取资源绑定索引
    uint32_t GetResourceBindIndex(const std::string& resourceName) const;
    
    // 获取指定描述符类型的 set 偏移
    uint32_t GetSetOffset(DescriptorType descriptorType) const;

    // Mesh Shader 的 threadgroup 大小（委托给 VKGraphicsShader，来自 SPIR-V 反射）
    const uint32_t* GetMeshThreadgroupSize() const override;
    const uint32_t* GetTaskThreadgroupSize() const override;
    
    // Push constant 查询
    const PushConstantMeta* GetPushConstantByName(const std::string& resourceName) const;
    const PushConstantMeta* GetPushConstantByBinding(uint32_t set, uint32_t binding) const;
    const std::vector<PushConstantMeta>& GetPushConstants() const { return mPushConstants; }
    const PushConstantBindingMap& GetPushConstantBindings() const { return mPushConstantBindings; }
    
private:
    // 同一组着色器可用于交换链和离屏目标。附件格式属于 PSO，布局和着色器由所有变体共享。
    struct PipelineVariant
    {
        std::vector<VkFormat> colorFormats;
        VkFormat depthFormat;
        VkFormat stencilFormat;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipeline wireframe = VK_NULL_HANDLE;
    };

    void CreateVariant(PipelineVariant& variant, VkRenderPass renderPass);
    void CreatePipelineLayout();

    std::mutex mVariantsMutex;
    std::vector<PipelineVariant> mVariants;
    VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
    VulkanContextPtr mContext = nullptr;
    uint32_t mCurrentFrameIndex = 0;
    VKGraphicsShaderPtr mShader = nullptr;
    VertexInputLayout mVertexInputLayout;
    std::vector<VkPipelineColorBlendAttachmentState> mColorBlendStates;
    
    GraphicsPipelineDesc mGraphicsPipelineDes;
    
    std::vector<VKShaderFunctionPtr> mShaders;
    
    // Mesh shader 相关
    VKShaderFunctionPtr mTaskShader = nullptr;
    VKShaderFunctionPtr mMeshShader = nullptr;
    std::vector<VkDescriptorSetLayout> mMeshDescriptorSetLayouts;
    
    // Push constant 数据
    std::vector<PushConstantMeta> mPushConstants;
    PushConstantBindingMap mPushConstantBindings;
    
    uint32_t mStageSetOffsets[ShaderStage_Max][DESCRIPTOR_TYPE_MAX];
    std::vector<VkDescriptorSet> mDescriptorSets;
};

NAMESPACE_RENDERCORE_END

#endif /* GNX_ENGINE_VKGRAPHICS_PIPELINE_INVSDGVJKGJS */
