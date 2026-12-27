#ifndef GNXENGINE_CLUSTERED_LIGHT_GRID_H
#define GNXENGINE_CLUSTERED_LIGHT_GRID_H

#include "RenderParameter.h"
#include <vector>

NS_RENDERSYSTEM_BEGIN

class Camera;
class Light;

// CPU 端构建，延迟光照和半透明共用。每个局部光源在 XY 和 Z 两张表中占相同的一位。
class RENDERSYSTEM_API ClusteredLightGrid
{
public:
    // 与 SceneLights.hlsl 的 gLightGrid 对齐，偏移的单位为 uint32_t。
    enum Header
    {
        GlobalCount, TileShift, Columns, Rows, WordsPerMask, BinCount, Log2Near, BinsPerOctave, HeaderSize
    };

    void Build(const std::vector<Light*>& lights, const Camera* camera, bool clustered = true);

    const std::vector<cbLightEntry>& GetLights() const { return mLights; }
    const std::vector<uint32_t>& GetGrid() const { return mGrid; }

private:
    struct LocalLight
    {
        size_t index;
        float depth;
        uint32_t left, right, top, bottom;
        uint32_t firstBin, lastBin;
    };

    std::vector<LocalLight> mLocalLights;
    std::vector<cbLightEntry> mLights;
    std::vector<uint32_t> mGrid;
};

NS_RENDERSYSTEM_END

#endif
