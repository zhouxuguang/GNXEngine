#include "ClusteredLightGrid.h"
#include "Camera.h"
#include "Light.h"
#include <algorithm>
#include <bit>
#include <cmath>

NS_RENDERSYSTEM_BEGIN

namespace
{
constexpr uint32_t kTileShift = 4; // 16×16 像素
constexpr uint32_t kBinsPerOctave = 16;

cbLightEntry PackLight(const Light& light)
{
    const bool sun = light.getLightType() == Light::DirectionLight;
    const bool spot = light.getLightType() == Light::SpotLight;
    const auto& position = sun ? static_cast<const DirectionLight&>(light).getDirection() : light.getPosition();
    const auto& color = light.getColor();
    cbLightEntry entry{};
    entry.positionType = make_simd_float4(position.x, position.y, position.z, sun ? 0.0f : (spot ? 2.0f : 1.0f));
    entry.color = make_simd_float4(color.x, color.y, color.z, 0.0f);
    const int shadowSlot = (light.getCastShadow() && light.getShadowSlot() >= 0) ? light.getShadowSlot() : -1;
    entry.params = make_simd_float4(light.getStrength().x, sun ? 0.0f : light.getFalloffStart(),
                                    sun ? 0.0f : light.getFalloffEnd(), float(shadowSlot + 1));
    if (spot)
    {
        const auto& cone = static_cast<const SpotLight&>(light);
        const auto& dir = cone.getDirection();
        entry.direction = make_simd_float4(dir.x, dir.y, dir.z, cone.getCastShadow() ? cone.getShadowConeCos() : 0.0f);
        entry.color.w = cone.getSpotPower();
    }
    return entry;
}

// 在 (横轴或纵轴, 正视深度) 平面内求相机到圆的两条切线。
// 切点在近平面后方（含相机在球内）时，改用球与近平面的交点。
bool ProjectSphereAxis(double axis, double depth, double radius, double nearZ,
                       double scale, double offset, uint32_t extent, uint32_t& first, uint32_t& last)
{
    const double lengthSq = axis * axis + depth * depth;
    const double tangent = std::sqrt(std::max(0.0, lengthSq - radius * radius));
    const auto bound = [&](double sign) {
        const double z = depth * tangent - sign * axis * radius;
        double slope;
        if (z * tangent > nearZ * lengthSq)
            slope = (axis * tangent + sign * depth * radius) / z;
        else
        {
            const double dz = depth - nearZ;
            slope = (axis + sign * std::sqrt(std::max(0.0, radius * radius - dz * dz))) / nearZ;
        }
        return (0.5 + 0.5 * (scale * slope + offset)) * extent;
    };
    const double lo = bound(-1.0);
    const double hi = bound(1.0);
    if (hi < 0 || lo >= extent)
        return false;
    first = static_cast<uint32_t>(std::max(0.0, lo));
    last = static_cast<uint32_t>(std::min(double(extent - 1), hi));
    return true;
}
}

void ClusteredLightGrid::Build(const std::vector<Light*>& lights, const Camera* camera, bool clustered)
{
    // 在局部灯按视深排序之前分配槽位，避免转动相机时切换阴影图。
    for (Light* light : lights)
        if (light)
            light->setShadowSlot(-1);
    int slot = 0;
    for (const auto type : {Light::DirectionLight, Light::SpotLight})
    {
        for (Light* light : lights)
        {
            if (slot >= static_cast<int>(kMaxShadowLights))
                break;
            if (!light || light->getLightType() != type || !light->getCastShadow() || light->getShadowSoftness() <= 0.0f)
                continue;
            const auto& dir = type == Light::DirectionLight ? static_cast<DirectionLight*>(light)->getDirection()
                                                           : static_cast<SpotLight*>(light)->getDirection();
            const float lengthSq = dir.LengthSq();
            if (lengthSq <= 1e-8f || !std::isfinite(lengthSq))
                continue;
            if (type == Light::SpotLight && (light->getFalloffEnd() <= 0.0f || !std::isfinite(light->getFalloffEnd())))
                continue;
            light->setShadowSlot(slot++);
        }
    }

    mLights.clear();
    mLights.reserve(lights.size());
    mLocalLights.clear();
    mLocalLights.reserve(lights.size());

    const auto size = camera ? camera->GetViewSize() : Vector2i(0, 0);
    const uint32_t width = static_cast<uint32_t>(std::max(size.x, 0));
    const uint32_t height = static_cast<uint32_t>(std::max(size.y, 0));
    const auto view = camera ? camera->GetViewMatrix() : Matrix4x4f();
    const auto projection = camera ? camera->GetProjectionMatrix() : Matrix4x4f();
    const float nearZ = camera ? camera->GetNearZ() : 0.0f;
    const float farZ = camera ? camera->GetFarZ() : 0.0f;
    clustered = clustered && width > 0 && height > 0 && nearZ > 0.0f && std::isfinite(nearZ);
    const float logNear = clustered ? std::log2(nearZ) : 0.0f;
    // 无限远 Reverse-Z 的 far 为 FLT_MAX。每翻倍固定分 16 层，表只建到最远的灯。
    const auto bin = [=](float z, float padding) {
        const float slice = (std::log2(std::max(nearZ, z)) - logNear) * kBinsPerOctave;
        return static_cast<uint32_t>(std::max(0.0f, slice + padding));
    };
    uint32_t binCount = 0;
    for (size_t i = 0; i < lights.size(); ++i)
    {
        const Light* light = lights[i];
        if (!light)
            continue;
        if (light->getLightType() == Light::DirectionLight)
        {
            // 方向光放在前缀，不拉宽每个 Z-bin 的扫描范围。
            mLights.push_back(PackLight(*light));
            continue;
        }

        const float radius = light->getFalloffEnd();
        const auto& p = light->getPosition();
        const auto center = view * Vector4f(p.x, p.y, p.z, 1.0f);
        const float depth = -center.z;
        if (!(radius > 0.0f) || !std::isfinite(depth + radius) ||
            !std::isfinite(center.x) || !std::isfinite(center.y))
            continue;

        LocalLight local{};
        local.index = i;
        local.depth = depth;
        if (clustered)
        {
            if (depth + radius < nearZ || depth - radius > farZ)
                continue;
            // clip.w = -view.z。保留帧内 TAA 偏移，屏幕 Y 轴向下。
            if (!ProjectSphereAxis(center.x, depth, radius, nearZ, projection[0][0], -projection[0][2],
                                   width, local.left, local.right) ||
                !ProjectSphereAxis(-center.y, depth, radius, nearZ, projection[1][1], projection[1][2],
                                   height, local.top, local.bottom))
                continue;
            // CPU/GPU log2 在层边界可能有舍入差异，向两侧保守扩展千分之一层。
            local.firstBin = bin(depth - radius, -0.001f);
            local.lastBin = bin(depth + radius, 0.001f);
            binCount = std::max(binCount, local.lastBin + 2); // 额外的空层接收更远的片元
        }
        mLocalLights.push_back(local);
    }

    // 按视深排序后直接打包，省去片元端从排序 ID 到光源 ID 的一次间接寻址。
    if (camera)
    {
        std::sort(mLocalLights.begin(), mLocalLights.end(), [](const LocalLight& a, const LocalLight& b) {
            return a.depth == b.depth ? a.index < b.index : a.depth < b.depth;
        });
    }
    const uint32_t globalCount = static_cast<uint32_t>(mLights.size());
    for (const auto& local : mLocalLights)
        mLights.push_back(PackLight(*lights[local.index]));

    if (!clustered || mLocalLights.empty())
    {
        mGrid.assign(HeaderSize, 0);
        mGrid[GlobalCount] = static_cast<uint32_t>(mLights.size());
        if (mLights.empty())
            mLights.emplace_back(); // 空场景仍需绑定非空 SSBO
        return;
    }

    const uint32_t words = static_cast<uint32_t>((mLocalLights.size() + 31) / 32);
    const uint32_t stride = 2 + words; // Z-bin: [firstWord, endWord) 和精确的深度位掩码
    const size_t tileOffset = HeaderSize + size_t(binCount) * stride;
    uint32_t tileShift = kTileShift;
    uint32_t columns = ((width - 1) >> tileShift) + 1;
    uint32_t rows = ((height - 1) >> tileShift) + 1;
    // 超大分辨率或海量灯时增大 XY 分块，避免构建过大的逐帧缓冲，不截断光源。
    constexpr size_t kMaxTileWords = (32u * 1024 * 1024) / sizeof(uint32_t);
    const size_t maxTiles = kMaxTileWords / words;
    while (size_t(columns) * rows > maxTiles && (columns > 1 || rows > 1))
    {
        ++tileShift;
        columns = (columns + 1) / 2;
        rows = (rows + 1) / 2;
    }
    mGrid.assign(tileOffset + size_t(columns) * rows * words, 0);
    mGrid[GlobalCount] = globalCount;
    mGrid[TileShift] = tileShift;
    mGrid[Columns] = columns;
    mGrid[Rows] = rows;
    mGrid[WordsPerMask] = words;
    mGrid[BinCount] = binCount;
    mGrid[Log2Near] = std::bit_cast<uint32_t>(logNear);
    mGrid[BinsPerOctave] = kBinsPerOctave;

    for (uint32_t i = 0; i < mLocalLights.size(); ++i)
    {
        const auto& local = mLocalLights[i];
        const uint32_t word = i / 32;
        const uint32_t bit = 1u << (i % 32);
        for (uint32_t z = local.firstBin; z <= local.lastBin; ++z)
        {
            auto* slice = mGrid.data() + HeaderSize + size_t(z) * stride;
            if (slice[1] == 0)
                slice[0] = word;
            slice[1] = word + 1;
            slice[2 + word] |= bit;
        }
        for (uint32_t y = local.top >> tileShift; y <= (local.bottom >> tileShift); ++y)
        {
            auto* row = mGrid.data() + tileOffset + size_t(y) * columns * words;
            for (uint32_t x = local.left >> tileShift; x <= (local.right >> tileShift); ++x)
                row[x * words + word] |= bit;
        }
    }
}

NS_RENDERSYSTEM_END
