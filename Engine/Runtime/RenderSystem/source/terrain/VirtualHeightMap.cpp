#include "VirtualHeightMap.h"
#include "Runtime/AssetManager/include/AssetManager.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

NS_RENDERSYSTEM_BEGIN

VirtualHeightMap::Samples VirtualHeightMap::ReadPage(const std::string& path, uint32_t side)
{
    const size_t size = size_t(side) * side * 2;
    std::vector<uint8_t> bytes;
#if GNX_OS_IOS || GNX_OS_ANDROID
    if (!AssetManager::AssetManager::LoadResource(path, bytes) || bytes.size() != size)
        return {};
#else
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file || file.tellg() != std::streamoff(size))
        return {};
    bytes.resize(size);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(size)))
        return {};
#endif
    Samples samples(size_t(side) * side);
    for (size_t i = 0; i < samples.size(); ++i)
        samples[i] = uint16_t(bytes[2 * i]) | (uint16_t(bytes[2 * i + 1]) << 8);
    return samples;
}

bool VirtualHeightMap::Open(std::string path, float heightScale)
{
    mPath = std::move(path);
    mHeightScale = heightScale;
    std::vector<uint8_t> bytes;
    const auto manifestPath = (std::filesystem::path(mPath) / terrainheight::ManifestName).string();
    if (!AssetManager::AssetManager::LoadResource(manifestPath, bytes))
        return false;
#if !GNX_OS_IOS && !GNX_OS_ANDROID
    mPath = std::filesystem::path(AssetManager::AssetManager::ResolveResourcePath(manifestPath)).parent_path().string();
#endif
    std::istringstream manifest(std::string(bytes.begin(), bytes.end()));
    if (!terrainheight::ReadLayout(manifest, mLayout))
        return false;

    const PageRequest root{mLayout.LastMip(), 0, 0};
    const auto pathToRoot = std::filesystem::path(mPath) / terrainheight::TileName(root.mipLevel, 0, 0);
    auto rootSamples = ReadPage(pathToRoot.string(), mLayout.TileSide());
    if (rootSamples.empty())
        return false;

    const uint32_t side = kAtlasSide * mLayout.TileSide();
    mAtlas = RenderCore::GetRenderDevice()->CreateTexture2D(RenderCore::kTexFormatR32Float,
        RenderCore::TextureUsage::TextureUsageShaderRead, side, side, 1);
    if (!mAtlas || !mAtlas->IsValid())
        return false;
    Upload(mSlots.front(), root, std::move(rootSamples));
    LOG_INFO("Terrain height VT: %u cells, %u mips, %ux%u atlas, root page resident",
        mLayout.cells, mLayout.LastMip() + 1, side, side);
    return true;
}

PageRequest VirtualHeightMap::PageForPatch(uint32_t x, uint32_t z, uint32_t size) const
{
    // Use the coarsest source grid that still contains every rendered vertex.
    const uint32_t mip = std::min(mLayout.LastMip(), uint32_t(std::countr_zero(size / 8)));
    const uint32_t span = mLayout.tileCells << mip;
    return {mip, x / span, z / span};
}

const VirtualHeightMap::Slot* VirtualHeightMap::Find(const PageRequest& page) const
{
    const auto found = std::find_if(mSlots.begin(), mSlots.end(), [&](const Slot& slot)
    {
        return !slot.samples.empty() && slot.page == page;
    });
    return found == mSlots.end() ? nullptr : &*found;
}

bool VirtualHeightMap::Request(uint32_t x, uint32_t z, uint32_t size)
{
    const auto page = PageForPatch(x, z, size);
    const auto found = std::find_if(mSlots.begin(), mSlots.end(), [&](const Slot& slot)
    {
        return !slot.samples.empty() && slot.page == page;
    });
    if (found != mSlots.end())
    {
        found->lastUse = mFrame;
        return true;
    }

    if (auto retry = mRetryAfter.find(page); retry != mRetryAfter.end() && retry->second > mFrame)
        return false;
    if (mPending.size() >= kMaxPending ||
        std::any_of(mPending.begin(), mPending.end(), [&](const Pending& p) { return p.page == page; }))
        return false;

    const auto path = std::filesystem::path(mPath) / terrainheight::TileName(page.mipLevel, page.pageX, page.pageY);
    try
    {
        mPending.push_back({page, std::async(std::launch::async, ReadPage, path.string(), mLayout.TileSide())});
    }
    catch (const std::system_error& error)
    {
        mRetryAfter[page] = mFrame + kRetryDelayFrames;
        LOG_WARN("Terrain height VT: could not start page read: %s", error.what());
    }
    return false;
}

void VirtualHeightMap::Upload(Slot& slot, const PageRequest& page, Samples samples)
{
    const auto index = uint32_t(&slot - mSlots.data());
    const uint32_t side = mLayout.TileSide();
    std::vector<float> heights(samples.size());
    std::transform(samples.begin(), samples.end(), heights.begin(), [&](uint16_t h) { return h * mHeightScale; });
    const RenderCore::Rect2D rect((index % kAtlasSide) * side, (index / kAtlasSide) * side, side, side);
    mAtlas->ReplaceRegionSync(rect, 0, reinterpret_cast<const uint8_t*>(heights.data()), side * sizeof(float));
    slot = {page, std::move(samples), mFrame};
}

void VirtualHeightMap::Update()
{
    ++mFrame;
    bool canUpload = false;
    for (auto p = mPending.begin(); p != mPending.end();)
    {
        if (p->samples.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        {
            ++p;
            continue;
        }
        // Root stays in slot zero. Keep pages used by the previous tree while choosing its replacement.
        auto slot = std::min_element(mSlots.begin() + 1, mSlots.end(), [](const Slot& a, const Slot& b)
        {
            if (a.samples.empty() != b.samples.empty()) return a.samples.empty();
            return a.lastUse < b.lastUse;
        });
        if (!slot->samples.empty() && slot->lastUse + 1 >= mFrame)
            break;

        // Metal updates a managed texture from the CPU. Finish previous graphics reads once per batch.
        if (!canUpload && RenderCore::GetRenderDevice()->GetRenderDeviceType() == RenderCore::METAL)
        {
            auto marker = RenderCore::GetRenderDevice()->GetCommandQueue(RenderCore::QueueType::Graphics)->CreateCommandBuffer();
            if (!marker)
                return;
            marker->Submit();
            marker->WaitUntilCompleted();
        }
        canUpload = true;
        Samples samples;
        try
        {
            samples = p->samples.get();
        }
        catch (const std::exception& error)
        {
            LOG_WARN("Terrain height VT: page read failed: %s", error.what());
        }
        if (samples.empty())
        {
            mRetryAfter[p->page] = mFrame + kRetryDelayFrames;
            LOG_WARN("Terrain height VT: unavailable page %u_%u_%u", p->page.mipLevel, p->page.pageX, p->page.pageY);
        }
        else
        {
            mRetryAfter.erase(p->page);
            Upload(*slot, p->page, std::move(samples));
            LOG_DEBUG("Terrain height VT: uploaded page %u_%u_%u", p->page.mipLevel, p->page.pageX, p->page.pageY);
        }
        p = mPending.erase(p);
    }
}

void VirtualHeightMap::GetPatchLocation(uint32_t x, uint32_t z, uint32_t size,
                                       uint32_t& atlasX, uint32_t& atlasY, uint32_t& step) const
{
    const auto page = PageForPatch(x, z, size);
    const auto* slot = Find(page);
    assert(slot && "rendered terrain patches must have a resident height page");
    if (!slot)
        return;
    const auto index = uint32_t(slot - mSlots.data());
    atlasX = (index % kAtlasSide) * mLayout.TileSide() + 1 + (x >> page.mipLevel) - page.pageX * mLayout.tileCells;
    atlasY = (index / kAtlasSide) * mLayout.TileSide() + 1 + (z >> page.mipLevel) - page.pageY * mLayout.tileCells;
    step = (size / 8) >> page.mipLevel;
}

float VirtualHeightMap::Sample(uint32_t x, uint32_t z, uint32_t size, float gx, float gz) const
{
    const auto page = PageForPatch(x, z, size);
    const auto* slot = Find(page);
    if (!slot)
        return 0.0f;
    const float cell = float(1u << page.mipLevel);
    const float u = std::clamp(gx / cell - float(page.pageX * mLayout.tileCells), 0.0f, float(mLayout.tileCells));
    const float v = std::clamp(gz / cell - float(page.pageY * mLayout.tileCells), 0.0f, float(mLayout.tileCells));
    const uint32_t ix = uint32_t(u);
    const uint32_t iy = uint32_t(v);
    const auto* row = slot->samples.data() + (iy + 1) * mLayout.TileSide() + ix + 1;
    const auto* next = row + mLayout.TileSide();
    return std::lerp(std::lerp(float(row[0]), float(row[1]), u - ix),
                     std::lerp(float(next[0]), float(next[1]), u - ix), v - iy) * mHeightScale;
}

NS_RENDERSYSTEM_END
