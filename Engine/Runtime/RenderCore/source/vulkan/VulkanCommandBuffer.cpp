//
//  VulkanCommandBuffer.cpp
//  rendercore
//
//  Created by zhouxuguang on 2024/5/24.
//

#include "VulkanCommandBuffer.h"
#include "VKRenderDevice.h"
#include "VKRenderEncoder.h"
#include "VKComputeEncoder.h"
#include "VKBlitEncoder.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/BaseLib/include/DebugBreaker.h"
#include "VKUtil.h"
#include "VKTextureBase.h"
#include "VulkanBufferUtil.h"

NAMESPACE_RENDERCORE_BEGIN

USING_NS_BASELIB

VulkanCommandBuffer::VulkanCommandBuffer(VkCommandBuffer commandBuffer, CommandBufferInfoPtr commandInfo)
{
    mCommandBuffer = commandBuffer;
    mCommandInfo = commandInfo;
    VkCommandBufferBeginInfo cmdBufferBeginInfo = {};
    cmdBufferBeginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cmdBufferBeginInfo.pNext = nullptr;
    cmdBufferBeginInfo.pInheritanceInfo = nullptr;

    // 注意：不能在这里显式调用 vkResetCommandBuffer。
    // 1) vkBeginCommandBuffer 本身会把 command buffer 从 Initial/Executable 状态
    //    隐式重置到 Recording（丢弃旧录制内容），显式 reset 是多余的。
    // 2) 在 Adreno 驱动（OPPO/红米 等）上，vkResetCommandBuffer 配合
    //    VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT 会在驱动内部崩溃
    //    （qglinternal::vkResetCommandBuffer 空指针，SIGSEGV）。
    // 3) 每帧都在 CreateCommandBuffer 中 vkWaitForFences 等待当前帧槽位的
    //    上一帧完成后再 begin，同一 command buffer 不会同时被 GPU 使用，
    //    因此不需要 SIMULTANEOUS_USE_BIT，flags 用 0 最安全。
    cmdBufferBeginInfo.flags = 0;

    VkResult res = vkBeginCommandBuffer(mCommandBuffer, &cmdBufferBeginInfo);
    if (res != VK_SUCCESS)
    {
        LOG_ERROR("VulkanCommandBuffer: vkBeginCommandBuffer failed with error: %d", (int)res);
    }
}

VulkanCommandBuffer::~VulkanCommandBuffer()
{
}

void VulkanCommandBuffer::EndCommandBufferOnce()
{
    if (mEnded || mCommandBuffer == VK_NULL_HANDLE)
    {
        return;
    }

    VkResult res = vkEndCommandBuffer(mCommandBuffer);
    if (res != VK_SUCCESS)
    {
        LOG_ERROR("VulkanCommandBuffer: vkEndCommandBuffer failed with error: %d", (int)res);
    }
    mEnded = true;
}

//创建默认的encoder，也就是屏幕渲染的encoder
RenderEncoderPtr VulkanCommandBuffer::CreateDefaultRenderEncoder(const ClearColor& clearColor) const
{
    if (!mCommandInfo->swapChain || !mCommandInfo->depthStencilBuffer)
    {
        LOG_ERROR("VulkanCommandBuffer: CreateDefaultRenderEncoder requires a swapchain-bound command buffer");
        return nullptr;
    }

    VkClearValue vkClearColor;
    vkClearColor.color.float32[0] = clearColor.red;
    vkClearColor.color.float32[1] = clearColor.green;
    vkClearColor.color.float32[2] = clearColor.blue;
    vkClearColor.color.float32[3] = clearColor.alpha;
    
    RenderPassFormat passFormat;
    RenderPassImage passImage;
    RenderPassImageView passImageView;
    std::vector<VkClearValue> clearValues;
    clearValues.reserve(6);
    
    VkImageView imageView = mCommandInfo->swapChain->GetImageView(mCommandInfo->nextFrameIndex);
    
    VkRenderingAttachmentInfoKHR color_attachment_info = {};
	color_attachment_info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
	color_attachment_info.imageView = imageView;
	color_attachment_info.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	color_attachment_info.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
	color_attachment_info.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	color_attachment_info.clearValue = vkClearColor;
    clearValues.push_back(vkClearColor);
    
    VkRenderingAttachmentInfoKHR depth_attachment_info = {};
    depth_attachment_info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
    depth_attachment_info.imageView = mCommandInfo->depthStencilBuffer->GetImageView();
    depth_attachment_info.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    depth_attachment_info.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth_attachment_info.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    depth_attachment_info.clearValue.depthStencil.depth = DepthConfig::GetDefaultClearDepth();
    depth_attachment_info.clearValue.depthStencil.stencil = 0;
    clearValues.push_back(depth_attachment_info.clearValue);
    clearValues.push_back(depth_attachment_info.clearValue);

    VkRenderingInfoKHR render_info = {};
    render_info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR;
    render_info.layerCount = 1;
    render_info.colorAttachmentCount = 1;
    render_info.pColorAttachments = &color_attachment_info;
    render_info.pDepthAttachment = &depth_attachment_info;
    render_info.pStencilAttachment = &depth_attachment_info;
    
    render_info.renderArea.offset.x = 0;
    render_info.renderArea.offset.y = 0;
    render_info.renderArea.extent.width = mCommandInfo->swapChain->GetWidth();
    render_info.renderArea.extent.height = mCommandInfo->swapChain->GetHeight();
    
    passFormat.colorFormats.push_back(mCommandInfo->swapChain->GetDisplayFormat());
    passFormat.colorFinalLayouts.push_back(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    passFormat.depthFormat = mCommandInfo->depthStencilBuffer->GetFormat();
    passFormat.stencilFormat = mCommandInfo->depthStencilBuffer->GetFormat();
    
    passImage.colorImages.push_back(mCommandInfo->swapChain->GetImage(mCommandInfo->nextFrameIndex));
    passImage.depthImage = mCommandInfo->depthStencilBuffer->GetImage();
    passImage.stencilImage = mCommandInfo->depthStencilBuffer->GetImage();
    
    passImageView.colorImages.push_back(imageView);
    passImageView.depthImage = mCommandInfo->depthStencilBuffer->GetImageView();
    passImageView.stencilImage = mCommandInfo->depthStencilBuffer->GetImageView();
    
    passImage.isPresentStage = true;

    return std::make_shared<VKRenderEncoder>(mCommandInfo->vulkanContext, mCommandBuffer, render_info,
        passFormat, passImage, RenderPassTexture{}, clearValues, passImageView, mCommandInfo->currentFrameIndex);
}

RenderEncoderPtr VulkanCommandBuffer::CreateRenderEncoder(const RenderPass& renderPass) const
{
    std::vector<VkRenderingAttachmentInfo> colorAttachments;

    RenderPassFormat passFormat;
    RenderPassImage passImage;
    RenderPassTexture passTexture;
    RenderPassImageView passImageView;

    std::vector<VkClearValue> clearValues;
    clearValues.reserve(6);
    
    for (size_t i = 0; i < renderPass.colorAttachments.size(); i ++)
    {
        RenderPassColorAttachmentPtr iter = renderPass.colorAttachments[i];
        if (!iter)
        {
            continue;
        }
        
        VKTextureBasePtr vkRenderTexture = std::dynamic_pointer_cast<VKTextureBase>(iter->texture);
        
        if (vkRenderTexture == nullptr)
        {
            continue;
        }

        VkImageView imageView = vkRenderTexture->GetImageView()->GetHandle();
        if (vkRenderTexture->GetTextureType() == TextureType_2D_ARRAY || vkRenderTexture->GetTextureType() == TextureType_3D || 
            vkRenderTexture->GetTextureType() == TextureType_CUBE)
        {
            imageView = vkRenderTexture->GetRenderTargetImageView(iter->slice)->GetHandle();
        }
        
        VkClearValue clearColor;
        clearColor.color.float32[0] = iter->clearColor.red;
        clearColor.color.float32[1] = iter->clearColor.green;
        clearColor.color.float32[2] = iter->clearColor.blue;
        clearColor.color.float32[3] = iter->clearColor.alpha;
        clearValues.push_back(clearColor);
        
        VkRenderingAttachmentInfoKHR colorAttachment = {};
        colorAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
        colorAttachment.imageView = imageView;
        colorAttachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colorAttachment.loadOp = GetLoadOP(iter->loadOp);
        colorAttachment.storeOp = GetStoreOP(iter->storeOp);
        colorAttachment.clearValue = clearColor;
        
        colorAttachments.push_back(colorAttachment);
        passFormat.colorFormats.push_back(vkRenderTexture->GetVKFormat());
        // 纯渲染目标没有采样或输入附件用途，不能转入 SHADER_READ_ONLY_OPTIMAL。
        const auto readUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        passFormat.colorFinalLayouts.push_back((vkRenderTexture->GetVKUsage() & readUsage) != 0
            ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL);
        passFormat.colorLoadOps.push_back(GetLoadOP(iter->loadOp));
        passFormat.colorStoreOps.push_back(GetStoreOP(iter->storeOp));
        passImage.colorImages.push_back(vkRenderTexture->GetVKImage());
        passTexture.colorTextures.push_back(vkRenderTexture);
        passImageView.colorImages.push_back(imageView);
    }
    
    std::vector<VkRenderingAttachmentInfo> depthAttachments;
    
    if (renderPass.depthAttachment)
    {
        VKTextureBasePtr vkRenderTexture = std::dynamic_pointer_cast<VKTextureBase>(renderPass.depthAttachment->texture);

		VkImageView imageView = vkRenderTexture->GetImageView()->GetHandle();
		if (vkRenderTexture->GetTextureType() == TextureType_2D_ARRAY || vkRenderTexture->GetTextureType() == TextureType_3D ||
			vkRenderTexture->GetTextureType() == TextureType_CUBE)
		{
			imageView = vkRenderTexture->GetRenderTargetImageView(renderPass.depthAttachment->slice)->GetHandle();
		}
        
        // 根据readOnly标志判断是否为只读深度
        bool isDepthReadOnly = renderPass.depthAttachment->readOnly;
        
        VkRenderingAttachmentInfoKHR depthAttachmentInfo = {};
        depthAttachmentInfo.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
        depthAttachmentInfo.imageView = imageView;
        // 只读深度使用READ_ONLY布局，读写深度使用ATTACHMENT布局
        depthAttachmentInfo.imageLayout = isDepthReadOnly ? 
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : 
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAttachmentInfo.loadOp = GetLoadOP(renderPass.depthAttachment->loadOp);
        depthAttachmentInfo.storeOp = GetStoreOP(renderPass.depthAttachment->storeOp);
        depthAttachmentInfo.clearValue.depthStencil.depth = renderPass.depthAttachment->clearDepth;
        depthAttachments.push_back(depthAttachmentInfo);
        passFormat.depthFormat = vkRenderTexture->GetVKFormat();
        passFormat.depthLayout = depthAttachmentInfo.imageLayout;
        passFormat.depthLoadOp = depthAttachmentInfo.loadOp;
        passFormat.depthStoreOp = depthAttachmentInfo.storeOp;
        passImage.depthImage = vkRenderTexture->GetVKImage();
        passTexture.depthTexture = vkRenderTexture;
        passImageView.depthImage = imageView;
        
        clearValues.push_back(depthAttachmentInfo.clearValue);
    }
   
    // 深度和模板缓冲绑定在一起的格式需要特殊处理
    std::vector<VkRenderingAttachmentInfo> stencilAttachments;
    if (renderPass.stencilAttachment)
    {
        VKTextureBasePtr vkRenderTexture = std::dynamic_pointer_cast<VKTextureBase>(renderPass.stencilAttachment->texture);

		VkImageView imageView = vkRenderTexture->GetImageView()->GetHandle();
		if (vkRenderTexture->GetTextureType() == TextureType_2D_ARRAY || vkRenderTexture->GetTextureType() == TextureType_3D ||
			vkRenderTexture->GetTextureType() == TextureType_CUBE)
		{
			imageView = vkRenderTexture->GetRenderTargetImageView(renderPass.depthAttachment->slice)->GetHandle();
		}
        
        // 根据readOnly标志判断是否为只读模板
        bool isStencilReadOnly = renderPass.stencilAttachment->readOnly;
        
        VkRenderingAttachmentInfoKHR stencilAttachmentInfo = {};
        stencilAttachmentInfo.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR;
        stencilAttachmentInfo.imageView = imageView;
        // 只读模板使用READ_ONLY布局，读写模板使用ATTACHMENT布局
        stencilAttachmentInfo.imageLayout = isStencilReadOnly ? 
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : 
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        stencilAttachmentInfo.loadOp = GetLoadOP(renderPass.stencilAttachment->loadOp);
        stencilAttachmentInfo.storeOp = GetStoreOP(renderPass.stencilAttachment->storeOp);
        stencilAttachmentInfo.clearValue.depthStencil.stencil = renderPass.stencilAttachment->clearStencil;
        stencilAttachments.push_back(stencilAttachmentInfo);
        passFormat.stencilFormat = vkRenderTexture->GetVKFormat();
        passFormat.stencilLayout = stencilAttachmentInfo.imageLayout;
        passFormat.stencilLoadOp = stencilAttachmentInfo.loadOp;
        passFormat.stencilStoreOp = stencilAttachmentInfo.storeOp;
        passImage.stencilImage = vkRenderTexture->GetVKImage();
        passTexture.stencilTexture = vkRenderTexture;
        passImageView.stencilImage = imageView;
        
        clearValues.push_back(stencilAttachmentInfo.clearValue);
    }
    
    VkRenderingInfoKHR renderingInfo = {};
    renderingInfo.sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR;
    renderingInfo.layerCount = 1;
    renderingInfo.colorAttachmentCount = (uint32_t)colorAttachments.size();
    renderingInfo.pColorAttachments = colorAttachments.data();
    renderingInfo.pDepthAttachment = depthAttachments.data();
    renderingInfo.pStencilAttachment = stencilAttachments.data();

    renderingInfo.renderArea.offset.x = renderPass.renderRegion.offsetX;
    renderingInfo.renderArea.offset.y = renderPass.renderRegion.offsetY;
    renderingInfo.renderArea.extent.width = renderPass.renderRegion.width;
    renderingInfo.renderArea.extent.height = renderPass.renderRegion.height;
    
    return std::make_shared<VKRenderEncoder>(mCommandInfo->vulkanContext, mCommandBuffer, renderingInfo, passFormat, passImage, passTexture,
        clearValues, passImageView, mCommandInfo->currentFrameIndex);
}

ComputeEncoderPtr VulkanCommandBuffer::CreateComputeEncoder() const
{
    return std::make_shared<VKComputeEncoder>(mCommandInfo->vulkanContext, mCommandBuffer, mCommandInfo->currentFrameIndex);
}

BlitEncoderPtr VulkanCommandBuffer::CreateBlitEncoder() const
{
    return std::make_shared<VKBlitEncoder>(mCommandInfo->vulkanContext, mCommandBuffer);
}

//呈现到屏幕上，上屏
void VulkanCommandBuffer::PresentFrameBuffer()
{
    if (!mCommandInfo->swapChain)
    {
        LOG_ERROR("VulkanCommandBuffer: PresentFrameBuffer requires a swapchain-bound command buffer");
        return;
    }

    //结束commandbuffer
    EndCommandBufferOnce();
    VkResult res = VK_SUCCESS;

    // 准备等待的信号量
    std::vector<VkSemaphore> waitSemaphores;
    std::vector<VkPipelineStageFlags> waitStages;
    
    // 始终等待图像可用的信号量
    waitSemaphores.push_back(mCommandInfo->imageAvailableSemaphore);
    waitStages.push_back(VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    
	// 如果有异步计算工作，等待计算完成
	/*if (mCommandInfo->vulkanContext->asyncComputeSemaphore != VK_NULL_HANDLE)
	{
		waitSemaphores.push_back(mCommandInfo->vulkanContext->asyncComputeSemaphore);
		waitStages.push_back(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
	}*/
    
    // 信号图形完成
    VkSemaphore signalSemaphores[] = {mCommandInfo->renderFinishSemaphore};

    // 时间线信号量（GPU 进度追踪，用于垃圾收集）
    VkSemaphore timelineSem = mCommandInfo->vulkanContext->timelineSemaphore;
    uint64_t timelineValue = 0;
    uint64_t signalValues[2] = {};  // [0]=binary(0), [1]=timeline
    VkTimelineSemaphoreSubmitInfo timelineSubmitInfo = {};
    std::vector<VkSemaphore> allSignalSemaphores;

    if (timelineSem != VK_NULL_HANDLE)
    {
        timelineValue = mCommandInfo->vulkanContext->garbageCollector->GetCurrentFrame() + 1;
        signalValues[0] = 0;                    // binary semaphore: 必须填 0
        signalValues[1] = timelineValue;        // timeline semaphore: 递增值
        timelineSubmitInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        timelineSubmitInfo.signalSemaphoreValueCount = 2;
        timelineSubmitInfo.pSignalSemaphoreValues = signalValues;

        allSignalSemaphores.push_back(mCommandInfo->renderFinishSemaphore);
        allSignalSemaphores.push_back(timelineSem);
    }

    VkSubmitInfo submitInfo = {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.pNext = (timelineSem != VK_NULL_HANDLE) ? &timelineSubmitInfo : nullptr;
    submitInfo.waitSemaphoreCount = static_cast<uint32_t>(waitSemaphores.size());
    submitInfo.pWaitSemaphores = waitSemaphores.data();
    submitInfo.pWaitDstStageMask = waitStages.data();
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &mCommandBuffer;
    submitInfo.signalSemaphoreCount = (timelineSem != VK_NULL_HANDLE) ? (uint32_t)allSignalSemaphores.size() : 1;
    submitInfo.pSignalSemaphores = (timelineSem != VK_NULL_HANDLE) ? allSignalSemaphores.data() : signalSemaphores;

    {
        // 队列宿主访问必须外部同步：上传线程可能同时在向同一队列提交
        VulkanQueueAccess queueAccess(*mCommandInfo->vulkanContext);
        res = vkQueueSubmit(mCommandInfo->vulkanContext->graphicsQueue, 1, &submitInfo, mCommandInfo->flightFence);
    }
    
    if (res != VK_SUCCESS)
    {
        LOG_INFO("VulkanCommandBuffer::presentFrameBuffer vkQueueSubmit = %d", res);

        if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR)
        {
            mCommandInfo->renderDevice->Resize(mCommandInfo->swapChain->GetWidth(), mCommandInfo->swapChain->GetHeight());
        }
        else
        {
            return;
        }
    }

    if (res != VK_SUCCESS)
    {
        LOG_INFO("[VKTRACE] present submit failed cb=%llu res=%d waitSem=%llu signalSem=%llu fence=%llu frame=%u image=%u",
                 (unsigned long long)(uintptr_t)mCommandBuffer, (int)res,
                 (unsigned long long)mCommandInfo->imageAvailableSemaphore,
                 (unsigned long long)mCommandInfo->renderFinishSemaphore,
                 (unsigned long long)mCommandInfo->flightFence,
                 mCommandInfo->currentFrameIndex, mCommandInfo->nextFrameIndex);
    }

    assert(res == VK_SUCCESS);

    mSubmitted = true;

    //呈现到窗口系统
    VkPresentInfoKHR presentInfo = {};
    presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    presentInfo.pNext = nullptr;
    presentInfo.swapchainCount = 1;
    VkSwapchainKHR swapChain = mCommandInfo->swapChain->GetSwapChain();
    presentInfo.pSwapchains = &swapChain;
    presentInfo.pImageIndices = &mCommandInfo->nextFrameIndex;
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = signalSemaphores;
    presentInfo.pResults = nullptr;

    {
        // 队列宿主访问必须外部同步：上传线程可能同时在向同一队列提交
        VulkanQueueAccess queueAccess(*mCommandInfo->vulkanContext);
        res = vkQueuePresentKHR(mCommandInfo->vulkanContext->graphicsQueue, &presentInfo);
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
    {
        char szBuf[32] = {0};
        snprintf(szBuf, 32, "%d", (int)res);
        LOG_INFO("VulkanCommandBuffer::presentFrameBuffer vkQueuePresentKHR = %s", szBuf);

        if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR)
        {
            mCommandInfo->renderDevice->Resize(mCommandInfo->swapChain->GetWidth(), mCommandInfo->swapChain->GetHeight());
            return;
        }
        else if (res == VK_ERROR_SURFACE_LOST_KHR)
        {
            // 底层 Surface 已失效（Android 切后台），不能在这里重建（native window 已失效），
            // 等 RESTORED 事件触发 OnWindowRestored() 用新 ANativeWindow 重建。
            LOG_WARN("VulkanCommandBuffer: VK_ERROR_SURFACE_LOST_KHR, skip present (wait OnWindowRestored)");
        }
        else
        {
            return;
        }
    }
    
    if (res != VK_SUCCESS)
    {
        //baselib::DebugBreak();
    }
    
    // 更新当前帧的索引
    mCommandInfo->renderDevice->UpdateCurrentIndex();
}

//等待命令缓冲区执行完成
void VulkanCommandBuffer::WaitUntilCompleted()
{
    if (mCommandBuffer == VK_NULL_HANDLE)
    {
        return;
    }

    // Resize 已重建同步对象，本命令缓冲区的 VkFence 失效；而 Resize 内执行过
    // vkDeviceWaitIdle，本帧工作必然完成，直接返回即可。
    if (mCommandInfo && mCommandInfo->renderDevice &&
        mCommandInfo->renderDevice->GetSyncGeneration() != mCommandInfo->syncGeneration)
    {
        LOG_INFO("[VKTRACE] WaitUntilCompleted skipped: sync objects recreated "
                 "(cb=%llu fence=%llu gen=%llu cur=%llu)",
                 (unsigned long long)(uintptr_t)mCommandBuffer,
                 (unsigned long long)mCommandInfo->flightFence,
                 (unsigned long long)mCommandInfo->syncGeneration,
                 (unsigned long long)mCommandInfo->renderDevice->GetSyncGeneration());
        return;
    }

    if (!mSubmitted)
    {
        // 正常路径只会等待已提交的命令缓冲区，走到这里说明有帧被中途放弃
        LOG_INFO("[VKTRACE] WaitUntilCompleted on UNSETTLED cb=%llu fence=%llu frame=%u image=%u",
                 (unsigned long long)(uintptr_t)mCommandBuffer,
                 (unsigned long long)mCommandInfo->flightFence,
                 mCommandInfo->currentFrameIndex, mCommandInfo->nextFrameIndex);
    }

    // 已提交的命令只等待，不重复提交。
    if (mSubmitted)
    {
        if (mCommandInfo->flightFence != VK_NULL_HANDLE)
        {
            vkWaitForFences(mCommandInfo->vulkanContext->device, 1,
                            &mCommandInfo->flightFence, VK_TRUE, UINT64_MAX);
        }
        else
        {
            const VkQueue submittedQueue = mCommandInfo->isComputeCommandBuffer
                ? mCommandInfo->vulkanContext->availableComputeQueues[0]
                : mCommandInfo->vulkanContext->graphicsQueue;
            VulkanQueueAccess queueAccess(*mCommandInfo->vulkanContext);
            vkQueueWaitIdle(submittedQueue);
        }
        return;
    }

    EndCommandBufferOnce();

    // 从 FencePool 获取 Fence
    VulkanFencePtr fence = mCommandInfo->vulkanContext->fencePool.createFence(mCommandInfo->vulkanContext->device);

    VkSubmitInfo submitInfo = {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &mCommandBuffer;

    // 队列宿主访问必须外部同步：上传线程可能同时在向同一队列提交
    {
        VulkanQueueAccess queueAccess(*mCommandInfo->vulkanContext);
        vkQueueSubmit(mCommandInfo->vulkanContext->graphicsQueue, 1, &submitInfo, fence->getHandle());
    }

    // 等待 Fence 信号
    fence->wait(mCommandInfo->vulkanContext->device, UINT64_MAX);

    // 释放 Fence
    mCommandInfo->vulkanContext->fencePool.releaseFence(mCommandInfo->vulkanContext->device, fence);
}

//提交命令缓冲区（用于计算命令缓冲区）
void VulkanCommandBuffer::Submit()
{
    if (mCommandBuffer == VK_NULL_HANDLE)
    {
        return;
    }

    //结束commandbuffer
    EndCommandBufferOnce();

    // 根据命令缓冲区类型选择队列
    VkQueue submitQueue = mCommandInfo->isComputeCommandBuffer ? 
                        mCommandInfo->vulkanContext->availableComputeQueues[0] : 
                        mCommandInfo->vulkanContext->graphicsQueue;
    
    // 准备同步信息
    std::vector<VkSemaphore> waitSemaphores;
    std::vector<VkPipelineStageFlags> waitStages;
    std::vector<VkSemaphore> signalSemaphores;
    
    if (mCommandInfo->isComputeCommandBuffer)
    {
        // 计算命令缓冲区：不等待任何东西，直接发出计算完成信号
        // 图形命令缓冲区会在PresentFrameBuffer中等待这个信号
        if (mCommandInfo->vulkanContext->asyncComputeSemaphore != VK_NULL_HANDLE)
        {
            signalSemaphores.push_back(mCommandInfo->vulkanContext->asyncComputeSemaphore);
        }
    }
    else
    {
        // 图形命令缓冲区（在PresentFrameBuffer中使用）
        // 等待计算队列完成（如果有计算工作且信号量存在）
        if (mCommandInfo->vulkanContext->asyncComputeSemaphore != VK_NULL_HANDLE)
        {
            waitSemaphores.push_back(mCommandInfo->vulkanContext->asyncComputeSemaphore);
            waitStages.push_back(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        }
        
        // 信号图形完成
        signalSemaphores.push_back(mCommandInfo->renderFinishSemaphore);
    }
    
    // 创建提交信息
    VkSubmitInfo submitInfo = {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.pNext = nullptr;
    submitInfo.waitSemaphoreCount = static_cast<uint32_t>(waitSemaphores.size());
    submitInfo.pWaitSemaphores = waitSemaphores.data();
    submitInfo.pWaitDstStageMask = waitStages.data();
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &mCommandBuffer;
    submitInfo.signalSemaphoreCount = static_cast<uint32_t>(signalSemaphores.size());
    submitInfo.pSignalSemaphores = signalSemaphores.data();
    
	// 提交到队列
	VkFence submitFence = mCommandInfo->isComputeCommandBuffer ? VK_NULL_HANDLE : mCommandInfo->flightFence;
	VkResult res = VK_SUCCESS;
	{
		// 队列宿主访问必须外部同步：上传线程可能同时在向同一队列提交
		VulkanQueueAccess queueAccess(*mCommandInfo->vulkanContext);
		res = vkQueueSubmit(submitQueue, 1, &submitInfo, submitFence);
	}
	if (res != VK_SUCCESS)
	{
		LOG_INFO("VulkanCommandBuffer::Submit vkQueueSubmit failed with error: %d", res);
	}
}

void VulkanCommandBuffer::BeginDebugGroup(const char* name, const float color[4])
{
    if (mCommandInfo->vulkanContext->vulkanExtension.enableDebugUtils)
    {
        VkDebugUtilsLabelEXT markerInfo = {};
        markerInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
        markerInfo.pLabelName = name;
        memcpy(markerInfo.color, color, sizeof(float) * 4);
        vkCmdBeginDebugUtilsLabelEXT(mCommandBuffer, &markerInfo);
    }
}

void VulkanCommandBuffer::EndDebugGroup()
{
    if (mCommandInfo->vulkanContext->vulkanExtension.enableDebugUtils)
    {
        vkCmdEndDebugUtilsLabelEXT(mCommandBuffer);
    }
}

void VulkanCommandBuffer::ResourceBarrier(RCTexturePtr texture, ResourceAccessType accessType)
{
    if (!texture)
    {
        return;
    }

    // 转换到Vulkan纹理
    VKTextureBasePtr vkTexture = std::dynamic_pointer_cast<VKTextureBase>(texture);
    if (!vkTexture)
    {
        return;
    }

    // 确定目标layout
    VkImageLayout targetLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkAccessFlags dstAccessMask = 0;
    VkPipelineStageFlags dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    constexpr VkPipelineStageFlags shaderStages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    constexpr VkPipelineStageFlags depthTestStages = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    constexpr VkAccessFlags depthReadAccess = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
    constexpr VkPipelineStageFlags depthReadStages = depthTestStages | shaderStages;

    if (accessType == ResourceAccessType::ColorAttachment)
    {
        targetLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    else if (accessType == ResourceAccessType::DepthStencilAttachment)
    {
        targetLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        dstStageMask = depthTestStages;
    }
    else if (accessType == ResourceAccessType::DepthStencilReadOnly ||
             (accessType == ResourceAccessType::ShaderRead && VulkanBufferUtil::IsDepthStencilFormat(vkTexture->GetVKFormat())))
    {
        // Shader sampling and read-only depth tests can follow each other without another layout transition.
        targetLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        dstAccessMask = depthReadAccess;
        dstStageMask = depthReadStages;
    }
    else if (accessType == ResourceAccessType::ShaderRead)
    {
        targetLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        dstStageMask = shaderStages;
    }
    else if (accessType == ResourceAccessType::ComputeShaderRead)
    {
        targetLayout = VK_IMAGE_LAYOUT_GENERAL;
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    else if ((accessType & ResourceAccessType::ComputeShaderWrite) == ResourceAccessType::ComputeShaderWrite)
    {
        targetLayout = VK_IMAGE_LAYOUT_GENERAL;
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    else if (accessType == ResourceAccessType::TransferSrc)
    {
        targetLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    else if (accessType == ResourceAccessType::TransferDst)
    {
        targetLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    else
    {
        // 未知访问类型，使用general layout
        targetLayout = VK_IMAGE_LAYOUT_GENERAL;
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    }

    // 获取纹理当前layout
    VkImageLayout currentLayout = vkTexture->GetCurrentLayout();

    // 如果当前layout和目标layout相同，不需要layout转换
    // 但仍需要memory barrier保证写入对后续读取可见（如Hi-Z mip间的compute write→read）
    if (currentLayout == targetLayout)
    {
        // 仅在无写入操作时才跳过（纯读取路径不需要memory barrier）
        VkAccessFlags writeAccessFlags = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        
        // 根据当前layout推断src访问类型 + 对应的 src 管线阶段。
        // 注意：srcAccessMask 必须与 srcStageMask 匹配，
        // 否则 vkCmdPipelineBarrier2KHR 报 VUID-VkMemoryBarrier2-srcAccessMask-*。
        VkAccessFlags srcAccessMask = 0;
        VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

        if (currentLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        {
            srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        else if (currentLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
        {
            srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        else if (currentLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        {
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            srcStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        }
        else if (currentLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
        {
            srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        }
        else if (currentLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
        {
            srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            srcStageMask = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        }
        else if (currentLayout == VK_IMAGE_LAYOUT_GENERAL)
        {
            srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
            srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        }
        
        // 没有写操作，不需要memory barrier
        if ((srcAccessMask & writeAccessFlags) == 0)
        {
            return;
        }
        
        // layout相同但之前有写操作：发VkMemoryBarrier保证写入可见
        VkMemoryBarrier memBarrier = {};
        memBarrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        memBarrier.srcAccessMask = srcAccessMask;
        memBarrier.dstAccessMask = dstAccessMask;
        
        bool useSync2 = mCommandInfo->vulkanContext->vulkanExtension.enableSynchronization2;
        if (useSync2)
        {
            VkMemoryBarrier2KHR memBarrier2 = {};
            memBarrier2.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2_KHR;
            memBarrier2.srcStageMask = srcStageMask;
            memBarrier2.srcAccessMask = srcAccessMask;
            memBarrier2.dstStageMask = dstStageMask;
            memBarrier2.dstAccessMask = dstAccessMask;
            
            VkDependencyInfoKHR depInfo = {};
            depInfo.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR;
            depInfo.memoryBarrierCount = 1;
            depInfo.pMemoryBarriers = &memBarrier2;
            
            vkCmdPipelineBarrier2KHR(mCommandBuffer, &depInfo);
        }
        else
        {
            vkCmdPipelineBarrier(mCommandBuffer, srcStageMask, dstStageMask, 0, 1, &memBarrier, 0, nullptr, 0, nullptr);
        }
        
        // layout不变，不需要更新layout状态
        return;
    }
    
    // 创建barrier
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = currentLayout;
    barrier.newLayout = targetLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = vkTexture->GetVKImage();
    barrier.subresourceRange.aspectMask = VulkanBufferUtil::GetImageAspectFlags(vkTexture->GetVKFormat());

    // 根据纹理格式确定aspect mask
   /* if (VulkanBufferUtil::IsDepthStencilFormat(vkTexture->GetVKFormat()))
    {
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        if (vkTexture->GetVKFormat() == VK_FORMAT_D24_UNORM_S8_UINT ||
            vkTexture->GetVKFormat() == VK_FORMAT_D32_SFLOAT_S8_UINT)
        {
            barrier.subresourceRange.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        }
    }*/

    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = vkTexture->GetMipLevels();
    barrier.subresourceRange.baseArrayLayer = 0;
    barrier.subresourceRange.layerCount = vkTexture->GetLayerCount();

    // 源access mask（简化处理）
    VkAccessFlags srcAccessMask = 0;
    VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

    if (currentLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
    {
        srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    else if (currentLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
    {
        srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        srcStageMask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    else if (currentLayout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
    {
        srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    }
    else if (currentLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
    {
        srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        srcStageMask = depthTestStages;
    }
    else if (currentLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL)
    {
        srcAccessMask = depthReadAccess;
        srcStageMask = depthReadStages;
    }
    else if (currentLayout == VK_IMAGE_LAYOUT_GENERAL)
    {
        srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    }

    bool useSync2 = mCommandInfo->vulkanContext->vulkanExtension.enableSynchronization2;
    if (useSync2)
    {
        VkImageMemoryBarrier2KHR barrier2 = {};
        barrier2.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR;
        barrier2.pNext = nullptr;
        barrier2.srcStageMask = srcStageMask;
        barrier2.srcAccessMask = srcAccessMask;
        barrier2.dstStageMask = dstStageMask;
        barrier2.dstAccessMask = dstAccessMask;
        barrier2.oldLayout = currentLayout;
        barrier2.newLayout = targetLayout;
        barrier2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.image = vkTexture->GetVKImage();
        barrier2.subresourceRange = barrier.subresourceRange;

        VkDependencyInfoKHR depInfo = {};
        depInfo.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR;
        depInfo.pNext = nullptr;
        depInfo.dependencyFlags = 0;
        depInfo.memoryBarrierCount = 0;
        depInfo.pMemoryBarriers = nullptr;
        depInfo.bufferMemoryBarrierCount = 0;
        depInfo.pBufferMemoryBarriers = nullptr;
        depInfo.imageMemoryBarrierCount = 1;
        depInfo.pImageMemoryBarriers = &barrier2;

        vkCmdPipelineBarrier2KHR(mCommandBuffer, &depInfo);
    }
    else
    {
        barrier.srcAccessMask = srcAccessMask;
        barrier.dstAccessMask = dstAccessMask;
        vkCmdPipelineBarrier(mCommandBuffer, srcStageMask, dstStageMask, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    // 更新纹理的当前layout
    vkTexture->SetCurrentLayout(targetLayout);
}

void VulkanCommandBuffer::ResourceBarrier(RCBufferPtr buffer, ResourceAccessType accessType)
{
    if (!buffer)
    {
        return;
    }

    // 转换到Vulkan统一缓冲区
    VKRCBufferPtr vkBuffer = std::dynamic_pointer_cast<VKRCBuffer>(buffer);
    if (!vkBuffer)
    {
        return;
    }

    // A storage buffer may be read by a task or mesh shader between compute passes.
    const VkPipelineStageFlags meshStages = mCommandInfo->vulkanContext->vulkanExtension.enableMeshShaderEXT
        ? VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT : 0;
    VkAccessFlags dstAccessMask = 0;
    VkPipelineStageFlags dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

    if (accessType == ResourceAccessType::ShaderRead)
    {
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        dstStageMask = meshStages | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    else if (accessType == ResourceAccessType::ComputeShaderRead)
    {
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    else if (accessType == ResourceAccessType::ComputeShaderWrite)
    {
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    else if (accessType == ResourceAccessType::GraphicsShaderWrite)
    {
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        dstStageMask = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    }
    else if (accessType == ResourceAccessType::TransferSrc)
    {
        dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    else if (accessType == ResourceAccessType::TransferDst)
    {
        dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    }
    else if (accessType == ResourceAccessType::IndirectCommandRead)
    {
        dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        dstStageMask = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    }
    else
    {
        // 未知访问类型，默认为shader读写
        dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        dstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }

    // 创建buffer barrier
    VkBufferMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = vkBuffer->GetVkBuffer();
    barrier.offset = 0;
    barrier.size = VK_WHOLE_SIZE;

    // 源access mask（简化处理）
    VkAccessFlags srcAccessMask = 0;
    VkPipelineStageFlags srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;

    if (accessType == ResourceAccessType::ShaderRead || accessType == ResourceAccessType::ComputeShaderRead)
    {
        srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    }
    else if ((accessType & ResourceAccessType::ComputeShaderWrite) == ResourceAccessType::ComputeShaderWrite)
    {
        srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        srcStageMask = meshStages | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    }
    else if (accessType == ResourceAccessType::GraphicsShaderWrite ||
             accessType == ResourceAccessType::TransferSrc || accessType == ResourceAccessType::TransferDst)
    {
        // Mesh Shader 统计回读：清零拷贝 → 图形着色器原子读写 → 拷贝到 CPU 可读缓冲区。
        srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    else if ((accessType & ResourceAccessType::IndirectCommandRead) == ResourceAccessType::IndirectCommandRead)
    {
        // Dispatch/Draw indirect arguments may also be uploaded or reset by a blit.
        srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        srcStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
    }

    bool useSync2 = mCommandInfo->vulkanContext->vulkanExtension.enableSynchronization2;
    if (useSync2)
    {
        VkBufferMemoryBarrier2KHR barrier2 = {};
        barrier2.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR;
        barrier2.pNext = nullptr;
        barrier2.srcStageMask = srcStageMask;
        barrier2.srcAccessMask = srcAccessMask;
        barrier2.dstStageMask = dstStageMask;
        barrier2.dstAccessMask = dstAccessMask;
        barrier2.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier2.buffer = vkBuffer->GetVkBuffer();
        barrier2.offset = 0;
        barrier2.size = VK_WHOLE_SIZE;

        VkDependencyInfoKHR depInfo = {};
        depInfo.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR;
        depInfo.pNext = nullptr;
        depInfo.dependencyFlags = 0;
        depInfo.memoryBarrierCount = 0;
        depInfo.pMemoryBarriers = nullptr;
        depInfo.imageMemoryBarrierCount = 0;
        depInfo.pImageMemoryBarriers = nullptr;
        depInfo.bufferMemoryBarrierCount = 1;
        depInfo.pBufferMemoryBarriers = &barrier2;

        vkCmdPipelineBarrier2KHR(mCommandBuffer, &depInfo);
    }
    else
    {
        barrier.srcAccessMask = srcAccessMask;
        barrier.dstAccessMask = dstAccessMask;
        vkCmdPipelineBarrier(mCommandBuffer, srcStageMask, dstStageMask, 0, 0, nullptr, 1, &barrier, 0, nullptr);
    }
}

NAMESPACE_RENDERCORE_END
