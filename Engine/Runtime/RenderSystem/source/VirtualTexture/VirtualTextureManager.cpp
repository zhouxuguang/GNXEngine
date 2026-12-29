//
//  VirtualTextureManager.cpp
//  GNXEngine
//

#include "VirtualTexture/VirtualTextureManager.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/BaseLib/include/LogService.h"
#include <algorithm>
#include <chrono>

NS_RENDERSYSTEM_BEGIN

namespace
{
// 淘汰迟滞窗口（帧）：刚 uploaded 的 page 至少驻留这些帧，
// 防止 feedback 在临界 mip 间抖动时同一个物理槽被反复换页。
constexpr uint32_t kMinPageResidencyFrames = 16;
}

VirtualTextureManager::VirtualTextureManager()
{
}

void VirtualTextureManager::Initialize(const VirtualTextureConfig& config, 
                                        std::shared_ptr<IVirtualTextureDataSource> dataSource,
                                       const mathutil::Vector2i& viewSize,
                                        uint32_t feedbackScale)
{
    VirtualTextureConfig resolved = config;
    resolved.ResolveDerived();

    mConfig = resolved;
    mDataSource = std::move(dataSource);

    mPageTable = std::make_shared<VirtualTexturePageTable>(resolved);
    mCache     = std::make_shared<VirtualTextureCache>(resolved);
    mFeedback  = std::make_shared<VirtualTextureFeedback>(viewSize, feedbackScale, resolved);

    mAtlasTexture = RenderCore::GetRenderDevice()->CreateTexture2D(RenderCore::kTexFormatSRGB8_ALPHA8,
                RenderCore::TextureUsage::TextureUsageShaderRead, resolved.atlasWidth, resolved.atlasHeight, 1);

    if (!mAtlasTexture || !mAtlasTexture->IsValid() || !mPageTable->GetGPUTexture() ||
        !mPageTable->GetGPUTexture()->IsValid() || !mFeedback->GetFeedbackTarget())
    {
        mAtlasTexture.reset();
        return;
    }

    mVTInfoUBO = RenderCore::GetRenderDevice()->CreateUniformBufferWithSize(sizeof(VTInfoBufferData));
    mFeedbackUBO = RenderCore::GetRenderDevice()->CreateUniformBufferWithSize(sizeof(FeedbackBufferData));
    if (!mVTInfoUBO || !mFeedbackUBO)
    {
        mAtlasTexture.reset();
        return;
    }

    // VT info uniform buffer
    VTInfoBufferData vtInfoData;
    vtInfoData.FillFromConfig(resolved);
    mVTInfoUBO->SetData(&vtInfoData, 0, sizeof(VTInfoBufferData));

    // Page table point sampler（R32Uint 纹理必须用 nearest filter）
    RenderCore::SamplerDesc pointSamplerDesc;
    pointSamplerDesc.filterMag = RenderCore::MAG_NEAREST;
    pointSamplerDesc.filterMin = RenderCore::MIN_NEAREST;
    pointSamplerDesc.filterMip = RenderCore::MIN_NEAREST_MIPMAP_NEAREST;
    mPageTableSampler = RenderCore::GetRenderDevice()->CreateSamplerWithDescriptor(pointSamplerDesc);

    // VT feedback uniform buffer
    FeedbackBufferData fbData;
    fbData.FillFromConfig(resolved, feedbackScale);
    mFeedbackUBO->SetData(&fbData, 0, sizeof(FeedbackBufferData));

    // 预加载常驻（最粗糙）mip，保证任意 uv 都有兜底数据可回退
    PreloadPinnedPages();
}

bool VirtualTextureManager::WaitForPinnedPages()
{
    if (!mAtlasTexture || !mConfig.pinnedMipLevels)
        return false;
    for (auto& load : mPendingLoads)
        if (load.future.valid())
            load.future.wait();
    ProcessCompletedLoads(static_cast<uint32_t>(mPendingLoads.size()));
    mPageTable->SyncToGPU();
    return mPageTable->IsResident({mConfig.mipLevels - 1, 0, 0});
}

void VirtualTextureManager::Tick()
{
    if (!mAtlasTexture)
        return;
    ++mFrame;
    // Finish the previous frame's atlas reads before reusing any physical slot.
    FeedbackResult feedback = mFeedback->ReadbackAndDecode();
    ProcessCompletedLoads(mConfig.uploadsPerFrame);
    mLastFeedbackPageCount = static_cast<uint32_t>(feedback.requestedPages.size());

    DispatchLoadRequests(feedback);

    mPageTable->SyncToGPU();
}

void VirtualTextureManager::Resize(const mathutil::Vector2i& viewSize)
{
    if (mFeedback)
    {
        mFeedback->Resize(viewSize);
        mLastFeedbackPageCount = 0;
    }
}

void VirtualTextureManager::RecordFeedbackReadback(const CommandBufferPtr& commandBuffer)
{
    if (mFeedback)
    {
        mFeedback->RecordReadback(commandBuffer);
    }
}

void VirtualTextureManager::SetUploadsPerFrame(uint32_t count)
{
    count = std::max(count, 1u);
    mConfig.uploadsPerFrame = count;
    if (mCache)
    {
        mCache->SetUploadsPerFrame(count);
    }
}

void VirtualTextureManager::DispatchLoadRequests(const FeedbackResult& feedback)
{
    // Protect only the most visible pages that fit alongside the pinned mips.
    // Protecting every visible page can permanently starve a large foreground tile.
    uint32_t budget = mCache->GetCapacity() - mCache->GetPinnedCount();
    std::unordered_set<PageRequest> protectedPages;
    for (const auto& req : feedback.requestedPages)
    {
        if (!IsValidPageRequest(mConfig, req))
            continue;
        if (auto retry = mRetryAfter.find(req); retry != mRetryAfter.end() && retry->second > mFrame)
            continue;
        if (!mCache->IsPinnedLod(req.mipLevel))
        {
            if (!budget)
                continue;
            --budget;
        }
        protectedPages.insert(req);
    }

    for (const auto& req : feedback.requestedPages)
    {
        if (!protectedPages.contains(req))
            continue;

        if (mPageTable->IsResident(req))
        {
            mCache->Touch(req);
            continue;
        }

        // 已在加载队列中的 page 不重复请求
        if (mPendingRequests.find(req) != mPendingRequests.end())
        {
            continue;
        }
        if (mPendingLoads.size() >= mConfig.uploadsPerFrame * 2)
        {
            break; // 队列积压保护
        }

        CacheAllocation alloc = mCache->Allocate(req, &protectedPages, mFrame, kMinPageResidencyFrames);
        if (!alloc.success)
        {
            continue;
        }

        // 被淘汰的 page：清除其 resident 标记，避免采样到已失效的 slot
        if (alloc.hasEvicted)
        {
            mPageTable->ClearEntry(alloc.evictedRequest);
        }

        RequestPageAsync(req, alloc.slot);
    }
}

void VirtualTextureManager::ProcessCompletedLoads(uint32_t maxUploads)
{
    const uint32_t slotSizeX = mConfig.slotSize;
    const uint32_t slotSizeY = mConfig.slotSize;
    const uint32_t requiredBytes = slotSizeX * slotSizeY * 4;   // RGBA8
    uint32_t uploadedCount = 0;

    // 将处理完的 tile 从队列中移除；此处也是上传 tile 到 atlas、更新 page table 的时机。
    // 每帧上传数量受 uploadsPerFrame 限制，超出的留到下一帧（让 streaming 分帧可见）。
    std::erase_if(mPendingLoads, [&](PageLoadRequest& req)
    {
        if (uploadedCount >= maxUploads)
        {
            return false;
        }

        if (req.future.valid() && req.future.wait_for(std::chrono::microseconds(0)) != std::future_status::ready)
        {
            return false;
        }

        ByteVector result;
        try
        {
            if (req.future.valid())
                result = req.future.get();
        }
        catch (const std::exception& error)
        {
            LOG_WARN("VT: page load failed: %s", error.what());
        }
        mPendingRequests.erase(req.page);

        if (result.size() != requiredBytes)
        {
            // 加载失败 / 尺寸不符：归还 Allocate() 预留的 slot，允许后续重试。
            // 若这里不归还，反复失败会永久耗尽 atlas。
            mCache->FreeSlot(req.targetSlot);
            mRetryAfter[req.page] = mFrame + 120;
            ++mFailedPageLoadCount;
            return true;
        }
        mRetryAfter.erase(req.page);

        RenderCore::Rect2D region;
        region.offsetX = slotSizeX * req.targetSlot.atlasX;
        region.offsetY = slotSizeY * req.targetSlot.atlasY;
        region.width = slotSizeX;
        region.height = slotSizeY;
        mAtlasTexture->ReplaceRegionSync(region, 0, result.data(), slotSizeX * 4);

        const uint32_t entry = 0x1 | ((req.targetSlot.atlasX & 0xFFu) << 1)
                                   | ((req.targetSlot.atlasY & 0xFFu) << 9);

        mPageTable->WriteEntry(req.page, entry);
        mCache->Commit(req.page, req.targetSlot, mFrame);
        ++uploadedCount;
        ++mTotalUploadedPageCount;

        return true;
    });
}

void VirtualTextureManager::RequestPageAsync(const PageRequest& page, const PageSlot& slot)
{
    mPendingRequests.insert(page);

    std::future<ByteVector> future;
    try
    {
        if (mDataSource)
            future = mDataSource->RequestTile(page);
    }
    catch (const std::exception& error)
    {
        LOG_WARN("VT: could not start page load: %s", error.what());
    }
    mPendingLoads.push_back({page, std::move(future), false, slot});
}

void VirtualTextureManager::PreloadPinnedPages()
{
    if (mConfig.pinnedMipLevels == 0 || !mDataSource)
    {
        return;
    }

    uint32_t pinned = mConfig.pinnedMipLevels;
    if (pinned > mConfig.mipLevels)
    {
        pinned = mConfig.mipLevels;
    }
    const uint32_t startMip = mConfig.mipLevels - pinned;

    uint32_t requested = 0;
    for (uint32_t mip = startMip; mip < mConfig.mipLevels; ++mip)
    {
        const uint32_t gridW = GetPageGridCount(mConfig.virtualWidth,  mConfig.pageSize, mip);
        const uint32_t gridH = GetPageGridCount(mConfig.virtualHeight, mConfig.pageSize, mip);

        for (uint32_t y = 0; y < gridH; ++y)
        {
            for (uint32_t x = 0; x < gridW; ++x)
            {
                PageRequest page{mip, x, y};
                if (mPageTable->IsResident(page) || mPendingRequests.find(page) != mPendingRequests.end())
                {
                    continue;
                }

                CacheAllocation alloc = mCache->Allocate(page);
                if (!alloc.success)
                {
                    return; // 没有空闲 slot（正常情况不会发生）
                }
                if (alloc.hasEvicted)
                {
                    mPageTable->ClearEntry(alloc.evictedRequest);
                }

                RequestPageAsync(page, alloc.slot);
                ++requested;
            }
        }
    }

    LOG_INFO("VT: preloaded %u pinned page(s) (mip %u..%u)", requested, startMip,
             mConfig.mipLevels > 0 ? mConfig.mipLevels - 1 : 0);
}

uint32_t VirtualTextureManager::GetResidentPageCount() const
{
    return mCache ? mCache->GetResidentCount() : 0;
}

uint32_t VirtualTextureManager::GetAtlasSlotCapacity() const
{
    return mCache ? mCache->GetCapacity() : 0;
}

NS_RENDERSYSTEM_END
