#pragma once

#include "terrain/TerrainHeightTileFormat.h"
#include "VirtualTexture/VirtualTextureDefines.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include <array>
#include <future>
#include <string>
#include <unordered_map>
#include <vector>

NS_RENDERSYSTEM_BEGIN

class VirtualHeightMap
{
public:
    bool Open(std::string path, float heightScale);
    void Update();
    bool Request(uint32_t x, uint32_t z, uint32_t size);
    void GetPatchLocation(uint32_t x, uint32_t z, uint32_t size, uint32_t& atlasX,
                          uint32_t& atlasY, uint32_t& step) const;
    float Sample(uint32_t x, uint32_t z, uint32_t size, float gx, float gz) const;
    const terrainheight::Layout& GetLayout() const { return mLayout; }
    RenderCore::RCTexture2DPtr GetTexture() const { return mAtlas; }

private:
    static constexpr uint32_t kAtlasSide = 8;
    static constexpr uint32_t kMaxPending = 4;
    static constexpr uint32_t kRetryDelayFrames = 120;
    using Samples = std::vector<uint16_t>;

    struct Slot
    {
        PageRequest page{};
        Samples samples;
        uint64_t lastUse = 0;
    };

    struct Pending
    {
        PageRequest page;
        std::future<Samples> samples;
    };

    PageRequest PageForPatch(uint32_t x, uint32_t z, uint32_t size) const;
    const Slot* Find(const PageRequest& page) const;
    void Upload(Slot& slot, const PageRequest& page, Samples samples);
    static Samples ReadPage(const std::string& path, uint32_t side);

    terrainheight::Layout mLayout;
    std::string mPath;
    float mHeightScale = 1.0f;
    uint64_t mFrame = 0;
    RenderCore::RCTexture2DPtr mAtlas;
    std::array<Slot, kAtlasSide * kAtlasSide> mSlots;
    std::vector<Pending> mPending;
    std::unordered_map<PageRequest, uint64_t> mRetryAfter;
};

NS_RENDERSYSTEM_END
