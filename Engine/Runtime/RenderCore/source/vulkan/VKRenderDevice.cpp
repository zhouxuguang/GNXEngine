//
//  VKRenderDevice.cpp
//  rendercore
//
//  Created by zhouxuguang on 2024/5/23.
//

#include "VKRenderDevice.h"
#include "VulkanGarbageCollector.h"
#include "Runtime/BaseLib/include/LogService.h"

#ifdef ENABLE_NSIGHT_AFTERMATH
#include "AftermathCrashTracker.h"
#endif
#include "VKTextureSampler.h"
#include "VulkanCommandBuffer.h"
#include "VKComputePipeline.h"
#include "VKUniformBuffer.h"
#include "VKGraphicsPipeline.h"
#include "VKShaderFunction.h"
#include "VKTextureBase.h"
#include "VulkanBufferUtil.h"
#include "VKCommandQueue.h"
#include "VKRCBuffer.h"

NAMESPACE_RENDERCORE_BEGIN

USING_NS_BASELIB

VKRenderDevice::VKRenderDevice(const NativeWindow& nativeWindow)
{
//    const char* env_p = std::getenv("PATH");
//    putenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS");
//    const char* name = getenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS");
//    setenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", "0", 1);
//    name = getenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS");
    VkResult result = volkInitialize();
    if (result != VK_SUCCESS)
    {
        LOG_INFO("vulkan loader加载失败！\n");
        return;
    }
    mVulkanContext = std::make_shared<VulkanContext>();
    
    uint32_t apiVersions[] = {VK_API_VERSION_1_4, VK_API_VERSION_1_3, VK_API_VERSION_1_2, VK_API_VERSION_1_1, VK_API_VERSION_1_0};
    
    for (int i = 0; i < sizeof(apiVersions) / sizeof(apiVersions[0]); i ++)
    {
        if (!CreateInstance(*mVulkanContext, apiVersions[i]))
        {
            continue;
        }
        
        uint32_t major = VK_API_VERSION_MAJOR(apiVersions[i]);
        uint32_t minor = VK_API_VERSION_MINOR(apiVersions[i]);
        LOG_INFO("create instance success : api version : major = %u, minor = %u", major, minor);
        mVulkanContext->apiVersion = apiVersions[i];
        break;
    }
    
    if (mVulkanContext->instance == VK_NULL_HANDLE)
    {
        LOG_INFO("instance ERROR");
        return;
    }
    
    // 选择物理设备
    if (!SelectPhysicalDevice(*mVulkanContext))
    {
        LOG_INFO("SelectPhysicalDevice ERROR");
        return;
    }
    
    // 初始化扩展信息
    mVulkanContext->deviceExtFeatures.Init(mVulkanContext->physicalDevice);
    mVulkanContext->deviceExtProperties.Init(mVulkanContext->physicalDevice);
    mVulkanContext->vulkanExtension.Init(mVulkanContext->physicalDevice, mVulkanContext->physicalDeviceProperties, 
        mVulkanContext->deviceExtFeatures, mVulkanContext->deviceExtProperties);

#ifdef ENABLE_NSIGHT_AFTERMATH
    // 初始化 Aftermath（必须在创建 Vulkan 设备之前调用）
    if (mVulkanContext->vulkanExtension.enableDiagnosticCheckpoints ||
        mVulkanContext->vulkanExtension.enableDiagnosticsConfig)
    {
        if (Aftermath_Initialize())
        {
            mVulkanContext->vulkanExtension.enableAftermath = true;
        }
    }
#endif

    // 创建虚拟设备
    if (!CreateVirtualDevice(*mVulkanContext))
    {
        LOG_INFO("CreateVirtualDevice ERROR");
        return;
    }
    
    // 填充结构化设备特性
    InitializeFeatures();
    
    CreateVMA(*mVulkanContext);
    
    // Initialize Pipeline Cache (must be after VkDevice creation)
    InitializePipelineCache(*mVulkanContext);
    
    // Create garbage collector
    CreateGarbageCollector(*mVulkanContext);
    
    mVulkanContext->GetCommandPool();
    mVulkanContext->upLoadPool.Start();
    
    // 创建交换链
    if (!CreateSurfaceKHR(*mVulkanContext, nativeWindow))
    {
        LOG_INFO("CreateSurfaceKHR ERROR");
        return;
    }
    
    CreateGraphicsDescriptorPool(*mVulkanContext);
    CreateComputeDescriptorPool(*mVulkanContext);

    // 初始化队列管理
    InitializeCommandQueues();
}

void VKRenderDevice::InitializeFeatures()
{
    if (!mVulkanContext || !mVulkanContext->physicalDevice)
        return;

    const auto& ctx = *mVulkanContext;
    const auto& props = ctx.physicalDeviceProperties;
    const auto& features = ctx.physicalDeviceFeatures;
    const auto& f12 = ctx.deviceExtFeatures.features12;
    const auto& ext = ctx.vulkanExtension;

    // ---- DeviceInfo ----
    mFeatures.deviceInfo.deviceName   = props.deviceName;
    mFeatures.deviceInfo.apiVersion   = ctx.apiVersion;

    switch (props.deviceType)
    {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
            mFeatures.deviceInfo.deviceType = RenderDeviceFeatures::DeviceInfo::DeviceType::Integrated;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
            mFeatures.deviceInfo.deviceType = RenderDeviceFeatures::DeviceInfo::DeviceType::Discrete;
            break;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
            mFeatures.deviceInfo.deviceType = RenderDeviceFeatures::DeviceInfo::DeviceType::VirtualGPU;
            break;
        default:
            mFeatures.deviceInfo.deviceType = RenderDeviceFeatures::DeviceInfo::DeviceType::Unknown;
            break;
    }

    // 从 PCI Vendor ID 推断供应商名称（仅用于展示，不影响逻辑）
    switch (props.vendorID)
    {
        case 0x10DE: mFeatures.deviceInfo.vendorName = "NVIDIA";  break;
        case 0x1002: mFeatures.deviceInfo.vendorName = "AMD";      break;
        case 0x8086: mFeatures.deviceInfo.vendorName = "Intel";    break;
        case 0x13B5: mFeatures.deviceInfo.vendorName = "ARM";      break;
        default:     mFeatures.deviceInfo.vendorName = "Unknown";  break;
    }

    // ---- Limits ----
    auto& L = mFeatures.limits;
    L.maxTextureSize2D                 = props.limits.maxImageDimension2D;
    L.maxTextureSize3D                 = props.limits.maxImageDimension3D;
    L.maxTextureArrayLayers            = props.limits.maxImageArrayLayers;
    L.maxCubeMapSize                   = props.limits.maxImageDimensionCube;
    L.maxColorAttachments              = props.limits.maxColorAttachments;
    L.maxVertexBufferBindings          = props.limits.maxVertexInputBindings;
    L.maxVertexInputAttributes         = props.limits.maxVertexInputAttributes;
    L.maxSamplerAnisotropy             = props.limits.maxSamplerAnisotropy;
    L.minUniformBufferOffsetAlignment  = props.limits.minUniformBufferOffsetAlignment;
    L.minStorageBufferOffsetAlignment  = props.limits.minStorageBufferOffsetAlignment;
    L.maxUniformBufferRange            = props.limits.maxUniformBufferRange;
    L.maxStorageBufferRange            = props.limits.maxStorageBufferRange;
    L.maxComputeSharedMemorySize       = props.limits.maxComputeSharedMemorySize;
    L.maxComputeWorkGroupInvocations   = props.limits.maxComputeWorkGroupInvocations;
    L.maxComputeWorkGroupSize[0]       = props.limits.maxComputeWorkGroupSize[0];
    L.maxComputeWorkGroupSize[1]       = props.limits.maxComputeWorkGroupSize[1];
    L.maxComputeWorkGroupSize[2]       = props.limits.maxComputeWorkGroupSize[2];
    L.maxComputeWorkGroupCount[0]      = props.limits.maxComputeWorkGroupCount[0];
    L.maxComputeWorkGroupCount[1]      = props.limits.maxComputeWorkGroupCount[1];
    L.maxComputeWorkGroupCount[2]      = props.limits.maxComputeWorkGroupCount[2];
    if (ext.enableMeshShaderEXT)
    {
        const auto& mesh = ctx.deviceExtProperties.meshShaderProperties;
        for (unsigned i = 0; i < 3; ++i)
            L.maxTaskWorkGroupCount[i] = mesh.maxTaskWorkGroupCount[i];
        L.maxTaskWorkGroupTotalCount = mesh.maxTaskWorkGroupTotalCount;
    }
    L.maxFramebufferWidth              = props.limits.maxFramebufferWidth;
    L.maxFramebufferHeight             = props.limits.maxFramebufferHeight;
    L.maxFramebufferLayers             = props.limits.maxFramebufferLayers;
    L.timestampPeriod                  = props.limits.timestampPeriod;

    L.maxSampleCountMaskBits = 0;
    if (props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_64_BIT)  L.maxSampleCountMaskBits |= (1u << 5);
    if (props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_32_BIT)  L.maxSampleCountMaskBits |= (1u << 4);
    if (props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_16_BIT)  L.maxSampleCountMaskBits |= (1u << 3);
    if (props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_8_BIT)   L.maxSampleCountMaskBits |= (1u << 2);
    if (props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_4_BIT)   L.maxSampleCountMaskBits |= (1u << 1);
    if (props.limits.framebufferColorSampleCounts & VK_SAMPLE_COUNT_2_BIT)   L.maxSampleCountMaskBits |= (1u << 0);

    // ---- Shader capabilities ----
    mFeatures.shader.meshShader         = ext.enableMeshShaderEXT;
    mFeatures.shader.taskShader         = ext.enableMeshShaderEXT;
    mFeatures.shader.waveIntrinsics     = ext.shaderSubgroupFullSupported;  // 所有 core subgroup 操作都支持才启用
    mFeatures.shader.int64Atomics       = f12.shaderBufferInt64Atomics || f12.shaderSharedInt64Atomics;
    mFeatures.shader.float16            = f12.shaderFloat16;
    mFeatures.shader.int8               = f12.shaderInt8;
    mFeatures.shader.float64            = features.shaderFloat64;

    // ---- Resource capabilities ----
    mFeatures.resource.textureCompressionBC    = true;
    mFeatures.resource.textureCompressionASTC  = ext.IsExtensionSupported(VK_EXT_TEXTURE_COMPRESSION_ASTC_HDR_EXTENSION_NAME);
    mFeatures.resource.textureCompressionETC2  = true;
    mFeatures.resource.textureCompressionPVRTC = false;
    mFeatures.resource.bindlessResources       = f12.descriptorIndexing || ext.IsExtensionSupported(VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
    mFeatures.resource.sparseTextures          = features.sparseBinding;
    mFeatures.resource.formatBGRA8             = true;

    // ---- Advanced capabilities ----
    mFeatures.advanced.variableRateShading = ext.IsExtensionSupported(VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME);
    mFeatures.advanced.asyncCompute        = (ctx.computeQueueFamilyIndex != ctx.graphicsQueueFamilyIndex);
    mFeatures.advanced.multiview           = ext.IsExtensionSupported(VK_KHR_MULTIVIEW_EXTENSION_NAME);
}

VKRenderDevice::~VKRenderDevice()
{
    if (!mVulkanContext)
    {
        return;
    }
    
    // Stop CPU uploads before waiting for the last GPU submission.
    mVulkanContext->upLoadPool.Stop();
    if (mVulkanContext->device != VK_NULL_HANDLE)
    {
        VulkanQueueAccess queueAccess(*mVulkanContext);
        vkDeviceWaitIdle(mVulkanContext->device);
    }

    mVulkanContext->upLoadPool.ClearPending();
    ReleaseCommandBuffers();
    DestroySyncObject();
    mSwapChain.reset();
    mVulkanContext->DestroyCommandPools();
    mVulkanContext->fencePool.Destroy(mVulkanContext->device);

    // Save pipeline cache to disk before destroying the device
    SaveAndDestroyPipelineCache(*mVulkanContext);

    // No further frames will advance the deferred-destruction queue.
    if (mVulkanContext->garbageCollector)
        mVulkanContext->garbageCollector->ForceCleanupAll();
    
    // 销毁异步计算信号量
    if (mVulkanContext->asyncComputeSemaphore != VK_NULL_HANDLE)
    {
        vkDestroySemaphore(mVulkanContext->device, mVulkanContext->asyncComputeSemaphore, nullptr);
        mVulkanContext->asyncComputeSemaphore = VK_NULL_HANDLE;
    }
    
    // 销毁描述符池
    if (mVulkanContext->graphicsDescriptorPool != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorPool(mVulkanContext->device, mVulkanContext->graphicsDescriptorPool, nullptr);
        mVulkanContext->graphicsDescriptorPool = VK_NULL_HANDLE;
    }
    
    if (mVulkanContext->computeDescriptorPool != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorPool(mVulkanContext->device, mVulkanContext->computeDescriptorPool, nullptr);
        mVulkanContext->computeDescriptorPool = VK_NULL_HANDLE;
    }
    
    // 销毁 VMA 分配器
    if (mVulkanContext->vmaAllocator)
    {
        vmaDestroyAllocator(mVulkanContext->vmaAllocator);
        mVulkanContext->vmaAllocator = nullptr;
    }
    
    // 销毁设备
    if (mVulkanContext->device != VK_NULL_HANDLE)
    {
        vkDestroyDevice(mVulkanContext->device, nullptr);
        mVulkanContext->device = VK_NULL_HANDLE;
    }

#ifdef ENABLE_NSIGHT_AFTERMATH
    // Aftermath 必须在 Vulkan 设备销毁之后关闭
    if (mVulkanContext->vulkanExtension.enableAftermath)
    {
        Aftermath_Shutdown();
    }
#endif

    // 销毁实例
    if (mVulkanContext->instance != VK_NULL_HANDLE)
    {
        DestroySurfaceKHR(*mVulkanContext);
        if (mVulkanContext->debugUtilsMessenger != VK_NULL_HANDLE)
            vkDestroyDebugUtilsMessengerEXT(mVulkanContext->instance, mVulkanContext->debugUtilsMessenger, nullptr);
        vkDestroyInstance(mVulkanContext->instance, nullptr);
        mVulkanContext->instance = VK_NULL_HANDLE;
    }
}

void VKRenderDevice::Resize(uint32_t width, uint32_t height)
{
    // 整段重建过程都持有队列锁：期间不能有上传线程向队列提交，
    // 否则会把命令提交到正在被释放/重建的同步对象上。
    VulkanQueueAccess queueAccess(*mVulkanContext);

    // A minimized surface can have zero extent even when the requested size is nonzero.
    VkSurfaceCapabilitiesKHR capabilities = {};
    if (!mVulkanContext->surfaceKhr ||
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mVulkanContext->physicalDevice, mVulkanContext->surfaceKhr, &capabilities) != VK_SUCCESS ||
        capabilities.currentExtent.width == 0 || capabilities.currentExtent.height == 0)
        return;

    // 设备级空闲：下面会重建 fence/semaphore 与命令缓冲区，
    // 只等图形队列覆盖不到提交到计算/传输队列的工作
    vkDeviceWaitIdle(mVulkanContext->device);

    // 让在飞的命令缓冲区知道其 fence 已失效（见 WaitUntilCompleted）
    ++mSyncGeneration;

    bool vSync = mSwapChain ? mSwapChain->IsVSync() : false;

    if (!mSwapChain)
    {
        mSwapChain = std::make_shared<VulkanSwapChain>(mVulkanContext, width, height);
    }
    else
    {
        mSwapChain->Release();
        mSwapChain->CreateSwapChain(mVulkanContext, width, height, vSync);
    }

    // 重建命令缓冲区：swapchain 重建后 image count 可能变化，必须释放旧 command
    // buffer 并按新 image count 重新分配，否则 mCommandBuffers 数量与
    // GetSwapChainImageCount() 不一致 → mCurrentFrame 取模越界 → 每帧跳过（卡住）。
    ReleaseCommandBuffers();
    // 重建同步对象（fence/semaphore）并按新 image count 分配
    DestroySyncObject();
    
    // 创建命令缓冲区
    size_t swapImageCount = mSwapChain->GetSwapChainImageCount();
    LOG_INFO("VKRenderDevice::Resize: swapchain images=%zu, cmdBuffers=%zu, size=%ux%u",
             swapImageCount, mCommandBuffers.size(), width, height);
    if (mCommandBuffers.empty() && swapImageCount > 0)
    {
        CreateCommandBufers(mVulkanContext->device, swapImageCount, mVulkanContext->GetCommandPool());
    }
    if (mComputeCommandBuffers.empty() && swapImageCount > 0)
    {
        CreateComputeCommandBuffers(mVulkanContext->device, swapImageCount, mVulkanContext->GetComputeCommandPool());
    }
    mCurrentFrame = 0;
    
    // 创建相关同步对象
    CreateSyncObject();

    mCurrentFrame = 0;
    mNextFrameIndex = 0;
}

// Android 等平台：后台→前台时底层 Surface 可能被销毁重建，
// 必须销毁旧的 VkSurfaceKHR，用新的 native window 重建 surface + swapchain
void VKRenderDevice::OnWindowRestored(const NativeWindow& nativeWindow)
{
    if (!mVulkanContext)
    {
        return;
    }

    VulkanQueueAccess queueAccess(*mVulkanContext);

    // 等待所有 GPU 工作完成，避免销毁正在使用的资源
    if (mVulkanContext->graphicsQueue != VK_NULL_HANDLE)
    {
        vkQueueWaitIdle(mVulkanContext->graphicsQueue);
    }
    vkDeviceWaitIdle(mVulkanContext->device);

    // 销毁旧 swapchain（它的图像/视图都绑定在旧 surface 上）
    if (mSwapChain)
    {
        mSwapChain->Release();
        mSwapChain = nullptr;
    }

    // 销毁旧 surface，用新 native window 重建
    if (mVulkanContext->surfaceKhr != VK_NULL_HANDLE)
    {
        DestroySurfaceKHR(*mVulkanContext);
    }

    if (nativeWindow.viewHandle == nullptr)
    {
        LOG_INFO("VKRenderDevice::OnWindowRestored: null native window, skip surface recreate");
        return;
    }

    // 用新的 native window 重建 surface
    if (!CreateSurfaceKHR(*mVulkanContext, nativeWindow))
    {
        LOG_INFO("VKRenderDevice::OnWindowRestored: CreateSurfaceKHR ERROR");
        return;
    }

    // 重建 swapchain（复用 vSync 设置）
    uint32_t width = mSwapChain ? mSwapChain->GetWidth() : 0;
    uint32_t height = mSwapChain ? mSwapChain->GetHeight() : 0;
    bool vSync = mSwapChain ? mSwapChain->IsVSync() : false;

    if (width == 0 || height == 0)
    {
        // surface 尺寸未知，从 capabilities 查询
        VkSurfaceCapabilitiesKHR caps;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mVulkanContext->physicalDevice, mVulkanContext->surfaceKhr, &caps) == VK_SUCCESS)
        {
            width = caps.currentExtent.width != 0xFFFFFFFFu ? caps.currentExtent.width : caps.minImageExtent.width;
            height = caps.currentExtent.height != 0xFFFFFFFFu ? caps.currentExtent.height : caps.minImageExtent.height;
        }
    }

    if (!mSwapChain)
    {
        mSwapChain = std::make_shared<VulkanSwapChain>(mVulkanContext, width, height);
    }
    else
    {
        mSwapChain->CreateSwapChain(mVulkanContext, width, height, vSync);
    }

    if (mSwapChain->GetSwapChain() == VK_NULL_HANDLE)
        return;

    // 重建命令缓冲区与同步对象（旧的可能引用了失效的 swapchain 图像）
    ReleaseCommandBuffers();
    DestroySyncObject();

    // 按新 image count 重建（不能依赖 empty 判断，image count 可能变化）
    CreateCommandBufers(mVulkanContext->device, mSwapChain->GetSwapChainImageCount(), mVulkanContext->GetCommandPool());
    CreateComputeCommandBuffers(mVulkanContext->device, mSwapChain->GetSwapChainImageCount(), mVulkanContext->GetComputeCommandPool());
    mCurrentFrame = 0;
    mNextFrameIndex = 0;
    CreateSyncObject();

    LOG_INFO("VKRenderDevice::OnWindowRestored: surface+swapchain rebuilt (%ux%u)", width, height);
}

// 进入后台：等待 GPU 空闲即可（surface 的销毁由系统/下一次恢复处理）
void VKRenderDevice::OnWindowMinimized()
{
//    if (mVulkanContext && mVulkanContext->graphicsQueue != VK_NULL_HANDLE)
//    {
//        vkQueueWaitIdle(mVulkanContext->graphicsQueue);
//    }

    if (mVulkanContext && mVulkanContext->device != VK_NULL_HANDLE)
    {
        VulkanQueueAccess queueAccess(*mVulkanContext);
        vkDeviceWaitIdle(mVulkanContext->device);
    }
}

RCBufferPtr VKRenderDevice::CreateBuffer(const RCBufferDesc& desc) const
{
    return std::make_shared<VKRCBuffer>(mVulkanContext, desc);
}

RCBufferPtr VKRenderDevice::CreateBuffer(const RCBufferDesc& desc, const void* data) const
{
    return std::make_shared<VKRCBuffer>(mVulkanContext, desc, data);
}

TextureSamplerPtr VKRenderDevice::CreateSamplerWithDescriptor(const SamplerDesc& des) const
{
    return std::make_shared<VKTextureSampler>(mVulkanContext, des);
}

UniformBufferPtr VKRenderDevice::CreateUniformBufferWithSize(uint32_t bufSize) const
{
    // Uniform buffer 按帧槽位分环使用：槽位数必须 >= 交换链 image count，
    // 否则 CPU 写入的槽位可能仍被在飞行的帧读取（表现为移动相机时闪烁）。
    // 传入 0 时由 VKUniformBuffer 取兜底槽位数。
    uint32_t slotCount = 0;
    if (mSwapChain)
    {
        slotCount = (uint32_t)mSwapChain->GetSwapChainImageCount();
    }
    
    return std::make_shared<VKUniformBuffer>(mVulkanContext, bufSize, slotCount);
}

GraphicsShaderPtr VKRenderDevice::CreateGraphicsShader(const ShaderCode& vertexShader, const ShaderCode& fragmentShader) const
{
    VKGraphicsShaderPtr shader = std::make_shared<VKGraphicsShader>(mVulkanContext, vertexShader, fragmentShader);
    return shader;
}

GraphicsShaderPtr VKRenderDevice::CreateMeshGraphicsShader(const ShaderCode& taskShader, const ShaderCode& meshShader, const ShaderCode& fragmentShader) const
{
    VKGraphicsShaderPtr shader = std::make_shared<VKGraphicsShader>(mVulkanContext, taskShader, meshShader, fragmentShader);
    return shader;
}

GraphicsPipelinePtr VKRenderDevice::CreateGraphicsPipeline(const GraphicsPipelineDesc& des) const
{
    return std::make_shared<VKGraphicsPipeline>(mVulkanContext, des);
}

ComputePipelinePtr VKRenderDevice::CreateComputePipeline(const ShaderCode& shaderSource) const
{
    return std::make_shared<VKComputePipeline>(mVulkanContext, shaderSource);
}

RCTexture2DPtr VKRenderDevice::CreateTexture2D(TextureFormat format,
                                    TextureUsage usage,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t levels) const
{
    if (0 == width || 0 == height || 0 == levels)
    {
        assert(false);
        return nullptr;
    }
    
    VkFormat vkformat = VulkanBufferUtil::ConvertTextureFormat(format);
    
    VkImageCreateInfo imageCreateInfo = {};
    imageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
    imageCreateInfo.extent.width = width;
    imageCreateInfo.extent.height = height;
    imageCreateInfo.extent.depth = 1;
    imageCreateInfo.mipLevels = levels;
    imageCreateInfo.arrayLayers = 1;
    imageCreateInfo.format = vkformat;
    imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageCreateInfo.usage = VulkanBufferUtil::ConvertTextureUsage(usage, vkformat);
    imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    // Streamed images are filled on the transfer family and sampled on the
    // graphics family. Concurrent sharing avoids an ownership transfer.
    const uint32_t uploadFamilies[] = {mVulkanContext->graphicsQueueFamilyIndex,
                                       mVulkanContext->transferQueueFamilyIndex};
    if ((usage & TextureUsage::TextureUsageShaderRead) != TextureUsage{} &&
        uploadFamilies[0] != uploadFamilies[1])
    {
        imageCreateInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
        imageCreateInfo.queueFamilyIndexCount = 2;
        imageCreateInfo.pQueueFamilyIndices = uploadFamilies;
    }
    imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageCreateInfo.flags = 0;
    
    auto texture = std::make_shared<VKRCTexture2D>(mVulkanContext, imageCreateInfo);
    texture->SetFormat(format);
    texture->CreateImageViews(imageCreateInfo);
    return texture;
}

RCTexture3DPtr VKRenderDevice::CreateTexture3D(TextureFormat format,
                                    TextureUsage usage,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t depth,
                                    uint32_t levels) const
{
    if (0 == width || 0 == height || 0 == depth || 0 == levels)
    {
        assert(false);
        return nullptr;
    }
    
    VkFormat vkformat = VulkanBufferUtil::ConvertTextureFormat(format);
    
    VkImageCreateInfo imageCreateInfo = {};
    imageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageCreateInfo.imageType = VK_IMAGE_TYPE_3D;
    imageCreateInfo.extent.width = width;
    imageCreateInfo.extent.height = height;
    imageCreateInfo.extent.depth = depth;
    imageCreateInfo.mipLevels = levels;
    imageCreateInfo.arrayLayers = 1;
    imageCreateInfo.format = vkformat;
    imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageCreateInfo.usage = VulkanBufferUtil::ConvertTextureUsage(usage, vkformat);
    imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageCreateInfo.flags = VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;    // 3d纹理的每一层需要创建imageview时需要这个标志
    
    auto texture = std::make_shared<VKRCTexture3D>(mVulkanContext, imageCreateInfo);
    texture->SetFormat(format);
	texture->CreateImageViews(imageCreateInfo);
	return texture;
}

RCTextureCubePtr VKRenderDevice::CreateTextureCube(TextureFormat format,
                                    TextureUsage usage,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t levels) const
{
    if (0 == width || 0 == height || 0 == levels)
    {
        assert(false);
        return nullptr;
    }
    
    // 立方体纹理宽高需要一致
    if (width != height)
    {
        assert(false);
        return nullptr;
    }
    
    VkFormat vkformat = VulkanBufferUtil::ConvertTextureFormat(format);
    
    VkImageCreateInfo imageCreateInfo = {};
    imageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
    imageCreateInfo.extent.width = width;
    imageCreateInfo.extent.height = height;
    imageCreateInfo.extent.depth = 1;
    imageCreateInfo.mipLevels = levels;
    // Cube faces count as array layers in Vulkan
    imageCreateInfo.arrayLayers = 6;
    imageCreateInfo.format = vkformat;
    imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageCreateInfo.usage = VulkanBufferUtil::ConvertTextureUsage(usage, vkformat);
    imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    // This flag is required for cube map images
    imageCreateInfo.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    
    auto texture = std::make_shared<VKRCTextureCube>(mVulkanContext, imageCreateInfo);
    texture->SetFormat(format);
	texture->CreateImageViews(imageCreateInfo);
	return texture;
}

RCTexture2DArrayPtr VKRenderDevice::CreateTexture2DArray(TextureFormat format,
                                    TextureUsage usage,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t levels,
                                    uint32_t arraySize) const
{
    if (0 == width || 0 == height || 0 == levels)
    {
        assert(false);
        return nullptr;
    }
    
    VkFormat vkformat = VulkanBufferUtil::ConvertTextureFormat(format);
    
    VkImageCreateInfo imageCreateInfo = {};
    imageCreateInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageCreateInfo.imageType = VK_IMAGE_TYPE_2D;
    imageCreateInfo.extent.width = width;
    imageCreateInfo.extent.height = height;
    imageCreateInfo.extent.depth = 1;
    imageCreateInfo.mipLevels = levels;
    imageCreateInfo.arrayLayers = arraySize;
    imageCreateInfo.format = vkformat;
    imageCreateInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageCreateInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageCreateInfo.usage = VulkanBufferUtil::ConvertTextureUsage(usage, vkformat);
    imageCreateInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageCreateInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageCreateInfo.flags = 0;
    
    auto texture = std::make_shared<VKRCTexture2DArray>(mVulkanContext, imageCreateInfo);
	texture->CreateImageViews(imageCreateInfo);
    texture->SetFormat(format);
	return texture;
}

CommandBufferPtr VKRenderDevice::CreateCommandBuffer()
{
    mVulkanContext->upLoadPool.Update(mVulkanContext->device);
    if (mSwapChain == nullptr)
        return nullptr;

    if (mSwapChain->GetSwapChain() == VK_NULL_HANDLE)
    {
        Resize(mSwapChain->GetWidth(), mSwapChain->GetHeight());
        if (mSwapChain->GetSwapChain() == VK_NULL_HANDLE)
            return nullptr;
    }

    // 防御（放在最前面）：mCurrentFrame 必须落在所有按帧槽位索引的数组范围内，
    // 否则 mFlightFences/mImageAvailableSemaphores/mCommandBuffers 越界访问会崩溃或
    // 读到垃圾句柄。swapchain 重建后 image count 变化时，Resize/OnWindowRestored
    // 会重建这些数组并重置 mCurrentFrame=0；这里兜底防止不一致。
    if (mCurrentFrame >= mFlightFences.size() ||
        mCurrentFrame >= mImageAvailableSemaphores.size() ||
        mCurrentFrame >= mRenderFinishedSemaphores.size() ||
        mCurrentFrame >= mCommandBuffers.size() ||
        mFlightFences[mCurrentFrame] == VK_NULL_HANDLE)
    {
        LOG_ERROR("VKRenderDevice: frame index %u out of range (fences=%zu, sems=%zu, cmdbufs=%zu)",
                  mCurrentFrame, mFlightFences.size(), mImageAvailableSemaphores.size(), mCommandBuffers.size());
        return nullptr;
    }
    
    // 防御性检查：命令缓冲区必须已分配（swapchain 重建后可能为空）
    size_t imageCount = mSwapChain->GetSwapChainImageCount();
    if (mCommandBuffers.size() < imageCount)
    {
        LOG_WARN("VKRenderDevice: command buffers (%zu) < swapchain images (%zu), reallocating",
                 mCommandBuffers.size(), imageCount);
        ReleaseCommandBuffers();
        CreateCommandBufers(mVulkanContext->device, imageCount, mVulkanContext->GetCommandPool());
    }
    if (mCurrentFrame >= mCommandBuffers.size() || mCommandBuffers.empty())
    {
        LOG_ERROR("VKRenderDevice: invalid current frame %u (buffers=%zu), reset to 0",
                  mCurrentFrame, mCommandBuffers.size());
        mCurrentFrame = 0;
        if (mCommandBuffers.empty())
        {
            return nullptr;
        }
    }

    //VkResult res = vkResetFences(mVulkanContext->device, 1, &mFlightFences[mCurrentFrame]);

    // 等待当前帧槽位的上一帧完成（有限超时，防止 fence 泄漏导致永久死锁/卡住）。
    // 注意：不能在这里 reset fence —— 必须等 vkAcquireNextImageKHR 成功之后再 reset，
    // 否则 acquire 返回 OUT_OF_DATE/SURFACE_LOST/TIMEOUT 提前 return 时，
    // fence 已被 reset 却没有任何 submit 会 signal 它，下一帧 vkWaitForFences 将永久阻塞
    // （表现为"卡住"）。改用有限超时：超时则跳过本帧，下一帧重试。
    const uint64_t kFenceTimeoutNanos = 5000000000ULL; // 5s
    VkResult res = vkWaitForFences(mVulkanContext->device, 1, &mFlightFences[mCurrentFrame], VK_TRUE, kFenceTimeoutNanos);

    if (res == VK_TIMEOUT)
    {
        // 上一帧还没完成（GPU 繁忙或 fence 异常）。跳过本帧，避免阻塞渲染循环。
        LOG_WARN("VKRenderDevice: wait fence timeout on frame %u, skip frame", mCurrentFrame);
        return nullptr;
    }

#ifdef ENABLE_NSIGHT_AFTERMATH
    if (res == VK_ERROR_DEVICE_LOST && mVulkanContext->vulkanExtension.enableAftermath)
    {
        LOG_ERROR("VKRenderDevice: Device lost! Waiting for Aftermath crash dump (timeout 3s)...");
        // Device lost notification is asynchronous to the NVIDIA display
        // driver's GPU crash handling. Give the Nsight Aftermath GPU crash dump
        // thread some time to do its work before terminating the process.
        bool dumpOk = Aftermath_WaitForCrashDump(3000);

        if (dumpOk)
            LOG_INFO("VKRenderDevice: Aftermath crash dump completed");
        else
            LOG_ERROR("VKRenderDevice: Aftermath crash dump failed or timed out");

        // Per Vulkan spec, child objects must be explicitly destroyed even when device is lost.
        // vkDestroy* functions remain safe to call and are required for proper resource cleanup.
        // The application must handle these expected error codes gracefully.

        // Terminate process after crash dump collected
        exit(1);
    }
#endif

    if (res != VK_SUCCESS)
    {
        LOG_ERROR("VKRenderDevice: vkWaitForFences failed with error: %d", (int)res);
        return nullptr;
    }

    res = vkAcquireNextImageKHR(mVulkanContext->device, mSwapChain->GetSwapChain(), UINT64_MAX,
            mImageAvailableSemaphores[mCurrentFrame], VK_NULL_HANDLE, &mNextFrameIndex);
    if (res != VK_SUCCESS)
    {
        LOG_INFO("[VKTRACE] acquire frame=%u sem=%llu image=%u res=%d",
                 mCurrentFrame, (unsigned long long)mImageAvailableSemaphores[mCurrentFrame],
                 mNextFrameIndex, (int)res);
    }

	if (res == VK_ERROR_OUT_OF_DATE_KHR)
	{
        // swapchain 尺寸过时：重建 swapchain（会重建 fence/semaphore 为 signaled 状态）。
        // 这里不能 reset 旧 fence（它仍是 signaled，等待已通过），直接重建后跳过本帧。
		Resize(mSwapChain->GetWidth(), mSwapChain->GetHeight());
        return nullptr;
	}

	if (res == VK_ERROR_SURFACE_LOST_KHR)
	{
        // 底层 Surface 已被销毁（Android 切后台等），旧 swapchain 已失效。
        // 不能在这里直接 Resize 重建（native window 已失效），等 RESTORED 事件
        // 用新 ANativeWindow 调用 OnWindowRestored() 重建。此处跳过本帧即可。
        LOG_WARN("VKRenderDevice: VK_ERROR_SURFACE_LOST_KHR, skip frame (wait OnWindowRestored)");
        return nullptr;
	}

	if (res == VK_TIMEOUT)
    {
        return nullptr;
	}
    // SUBOPTIMAL still acquires the image and signals the semaphore.
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
    {
        LOG_ERROR("VKRenderDevice: vkAcquireNextImageKHR failed with error: %d", (int)res);
        return nullptr;
    }

    // acquire 成功，此时才 reset fence（本帧 submit 会重新 signal 它）
    VK_CHECK(vkResetFences(mVulkanContext->device, 1, &mFlightFences[mCurrentFrame]));

    // 防御：command buffer 未分配/越界时不能继续，否则会把无效句柄传给
    // vkBeginCommandBuffer，在移动 GPU 驱动（Adreno）上直接崩溃。
    if (mCommandBuffers.empty() ||
        mCurrentFrame >= mCommandBuffers.size() ||
        mCommandBuffers[mCurrentFrame] == VK_NULL_HANDLE)
    {
        LOG_ERROR("VKRenderDevice: command buffer %u not allocated (size=%zu)",
                  mCurrentFrame, mCommandBuffers.size());
        return nullptr;
    }

    VkCommandBuffer commandBuffer = mCommandBuffers[mCurrentFrame];
    CommandBufferInfoPtr commandBufferInfo = std::make_shared<CommandBufferInfo>();
    commandBufferInfo->flightFence = mFlightFences[mCurrentFrame];
    commandBufferInfo->imageAvailableSemaphore = mImageAvailableSemaphores[mCurrentFrame];
    commandBufferInfo->currentFrameIndex = mCurrentFrame;
    commandBufferInfo->nextFrameIndex = mNextFrameIndex;
    commandBufferInfo->renderDevice = this;
    // Present 信号量跟随交换链图像复用。
    commandBufferInfo->renderFinishSemaphore = mRenderFinishedSemaphores[mNextFrameIndex];
    commandBufferInfo->swapChain = mSwapChain;
    commandBufferInfo->vulkanContext = mVulkanContext;
    commandBufferInfo->depthStencilBuffer = mSwapChain->GetDSBuffer();
    commandBufferInfo->syncGeneration = mSyncGeneration;
    
    return std::make_shared<VulkanCommandBuffer>(commandBuffer, commandBufferInfo);
}

void VKRenderDevice::CreateSyncObject()
{
    if (mSwapChain->GetSwapChainImageCount() == 0)
        return;
    
    //在渲染线程，等待渲染命令提交完毕后交换缓冲区图像
    VkFenceCreateInfo fenceCreateInfo = {};
	fenceCreateInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
	fenceCreateInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    
    // 在渲染线程使用，需要等待可用的帧缓冲准备好
    VkSemaphoreCreateInfo semaphoreCreateInfo = {};
    semaphoreCreateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    
    size_t imageCount = mSwapChain->GetSwapChainImageCount();

    mImageAvailableSemaphores.resize(imageCount);
    mRenderFinishedSemaphores.resize(imageCount);
    mFlightFences.resize(imageCount);

    for (size_t i = 0; i < imageCount; i++)
    {
        vkCreateSemaphore(mVulkanContext->device, &semaphoreCreateInfo, nullptr, &mImageAvailableSemaphores[i]);
        vkCreateSemaphore(mVulkanContext->device, &semaphoreCreateInfo, nullptr, &mRenderFinishedSemaphores[i]);
        vkCreateFence(mVulkanContext->device, &fenceCreateInfo, nullptr, &mFlightFences[i]);
    }

    // 创建时间线信号量（GPU进度追踪，timeline特性可用时创建）
    if (mVulkanContext->vulkanExtension.enableTimelineSemaphore)
    {
        VkSemaphoreTypeCreateInfo timelineInfo = {};
        timelineInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        timelineInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        timelineInfo.initialValue = 0;

        VkSemaphoreCreateInfo semaphoreInfo = {};
        semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        semaphoreInfo.pNext = &timelineInfo;

        vkCreateSemaphore(mVulkanContext->device, &semaphoreInfo, nullptr, &mVulkanContext->timelineSemaphore);
    }
}

void VKRenderDevice::DestroySyncObject()
{
    // 用数组实际大小循环，避免与 swapchain image count 不一致时越界
    size_t semCount = mImageAvailableSemaphores.size();
    for (size_t i = 0; i < semCount; i++)
    {
        if (mImageAvailableSemaphores[i] != VK_NULL_HANDLE)
            vkDestroySemaphore(mVulkanContext->device, mImageAvailableSemaphores[i], nullptr);
        if (i < mRenderFinishedSemaphores.size() && mRenderFinishedSemaphores[i] != VK_NULL_HANDLE)
            vkDestroySemaphore(mVulkanContext->device, mRenderFinishedSemaphores[i], nullptr);
        if (i < mFlightFences.size() && mFlightFences[i] != VK_NULL_HANDLE)
            vkDestroyFence(mVulkanContext->device, mFlightFences[i], nullptr);
    }
    mImageAvailableSemaphores.clear();
    mRenderFinishedSemaphores.clear();
    mFlightFences.clear();

    // 销毁时间线信号量
    if (mVulkanContext->timelineSemaphore != VK_NULL_HANDLE)
    {
        vkDestroySemaphore(mVulkanContext->device, mVulkanContext->timelineSemaphore, nullptr);
        mVulkanContext->timelineSemaphore = VK_NULL_HANDLE;
    }
}

void VKRenderDevice::CreateCommandBufers(VkDevice device, size_t nImageCount, VkCommandPool commandPool)
{
    mCommandBuffers.resize(nImageCount);
    VkCommandBufferAllocateInfo cmdBufferCreateInfo;
    cmdBufferCreateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdBufferCreateInfo.pNext = nullptr;
    cmdBufferCreateInfo.commandPool = commandPool;
    cmdBufferCreateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdBufferCreateInfo.commandBufferCount = (uint32_t)nImageCount;
    VkResult res = vkAllocateCommandBuffers(device, &cmdBufferCreateInfo, mCommandBuffers.data());
    if (res != VK_SUCCESS)
    {
        LOG_ERROR("VKRenderDevice: vkAllocateCommandBuffers failed with error: %d", (int)res);
        mCommandBuffers.clear();
    }
}


void VKRenderDevice::CreateComputeCommandBuffers(VkDevice device, size_t nImageCount, VkCommandPool commandPool)
{
    mComputeCommandBuffers.resize(nImageCount);
    VkCommandBufferAllocateInfo cmdBufferCreateInfo;
    cmdBufferCreateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdBufferCreateInfo.pNext = nullptr;
    cmdBufferCreateInfo.commandPool = commandPool;
    cmdBufferCreateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdBufferCreateInfo.commandBufferCount = (uint32_t)nImageCount;
    VkResult res = vkAllocateCommandBuffers(device, &cmdBufferCreateInfo, mComputeCommandBuffers.data());
    if (res != VK_SUCCESS)
    {
        LOG_ERROR("VKRenderDevice: vkAllocateComputeCommandBuffers failed with error: %d", (int)res);
        mComputeCommandBuffers.clear();
    }
}

void VKRenderDevice::InitializeCommandQueues()
{
    // 创建图形队列（Vulkan通常只有一个主图形队列）
    if (mVulkanContext->graphicsQueue != VK_NULL_HANDLE)
    {
        VKCommandQueuePtr queue = std::make_shared<VKCommandQueue>(
            this,
            mVulkanContext->graphicsQueue,
            QueueType::Graphics,
            QueuePriority::Normal,
            0,
            mVulkanContext->graphicsQueueFamilyIndex
        );
        mGraphicsQueues.push_back(queue);
        LOG_INFO("Created Graphics Queue: %s", queue->GetDescription().c_str());
    }

    // 创建计算队列
    for (uint32_t i = 0; i < mVulkanContext->availableComputeQueues.size(); ++i)
    {
        VKCommandQueuePtr queue = std::make_shared<VKCommandQueue>(
            this,
            mVulkanContext->availableComputeQueues[i],
            QueueType::Compute,
            QueuePriority::Normal,
            i,
            mVulkanContext->computeQueueFamilyIndex
        );
        mComputeQueues.push_back(queue);
        LOG_INFO("Created Compute Queue: %s", queue->GetDescription().c_str());
    }

    // 创建传输队列
    for (uint32_t i = 0; i < mVulkanContext->availableTransferQueues.size(); ++i)
    {
        VKCommandQueuePtr queue = std::make_shared<VKCommandQueue>(
            this,
            mVulkanContext->availableTransferQueues[i],
            QueueType::Transfer,
            QueuePriority::Normal,
            i,
            mVulkanContext->transferQueueFamilyIndex
        );
        mTransferQueues.push_back(queue);
        LOG_INFO("Created Transfer Queue: %s", queue->GetDescription().c_str());
    }
}

CommandQueuePtr VKRenderDevice::GetCommandQueue(QueueType type, uint32_t index) const
{
    switch (type)
    {
        case QueueType::Graphics:
            if (index < mGraphicsQueues.size())
            {
                return mGraphicsQueues[index];
            }
            break;
            
        case QueueType::Compute:
            if (index < mComputeQueues.size())
            {
                return mComputeQueues[index];
            }
            break;
            
        case QueueType::Transfer:
            if (index < mTransferQueues.size())
            {
                return mTransferQueues[index];
            }
            break;
            
        default:
            LOG_INFO("GetQueue: Invalid queue type");
            return nullptr;
    }

    LOG_INFO("GetCommandQueue: Queue index %u out of range for type %s",
             index, GetQueueTypeName(type));
    return nullptr;
}

uint32_t VKRenderDevice::GetCommandQueueCount(QueueType type) const
{
    switch (type)
    {
        case QueueType::Graphics:
            return (uint32_t)mGraphicsQueues.size();
        case QueueType::Compute:
            return (uint32_t)mComputeQueues.size();
        case QueueType::Transfer:
            return (uint32_t)mTransferQueues.size();
        default:
            return 0;
    }
}

void VKRenderDevice::ReleaseCommandBuffers()
{
    if (!mCommandBuffers.empty())
    {
        vkFreeCommandBuffers(mVulkanContext->device, mVulkanContext->GetCommandPool(), (uint32_t)mCommandBuffers.size(), mCommandBuffers.data());
    }
    mCommandBuffers.clear();
    mCommandBuffers.shrink_to_fit();
    
    if (!mComputeCommandBuffers.empty())
    {
        vkFreeCommandBuffers(mVulkanContext->device, mVulkanContext->GetComputeCommandPool(), (uint32_t)mComputeCommandBuffers.size(), mComputeCommandBuffers.data());
    }
    mComputeCommandBuffers.clear();
    mComputeCommandBuffers.shrink_to_fit();
}

void VKRenderDevice::UpdateCurrentIndex()
{
	// 更新当前帧的索引
	mCurrentFrame = (mCurrentFrame + 1) % mSwapChain->GetSwapChainImageCount();

	// 清理垃圾收集器中的资源
	if (mVulkanContext->garbageCollector)
	{
		mVulkanContext->garbageCollector->AdvanceFrame();
		mVulkanContext->garbageCollector->Cleanup();
	}
}

void VKRenderDevice::FlushPipelineCache()
{
    if (!mVulkanContext || mVulkanContext->pipelineCache == VK_NULL_HANDLE)
        return;

    {
        VulkanQueueAccess queueAccess(*mVulkanContext);
        vkDeviceWaitIdle(mVulkanContext->device);
    }
    SavePipelineCache(*mVulkanContext);
}

void VKRenderDevice::SetVSync(bool enable)
{
    if (!mSwapChain || mSwapChain->IsVSync() == enable)
        return;

    // 重建交换链，使用新的 present mode
    uint32_t width = mSwapChain->GetWidth();
    uint32_t height = mSwapChain->GetHeight();

    // 重建交换链期间禁止其他线程向队列提交（否则会用到失效的 swapchain image）
    VulkanQueueAccess queueAccess(*mVulkanContext);
    vkQueueWaitIdle(mVulkanContext->graphicsQueue);

    mSwapChain->Release();
    mSwapChain->CreateSwapChain(mVulkanContext, width, height, enable);
}

bool VKRenderDevice::IsVSync() const
{
    return mSwapChain ? mSwapChain->IsVSync() : false;
}

NAMESPACE_RENDERCORE_END
