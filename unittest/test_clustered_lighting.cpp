#include <catch2/catch_test_macros.hpp>
#include "Runtime/RenderSystem/include/Camera.h"
#include "Runtime/RenderSystem/include/ClusteredLightGrid.h"
#include "Runtime/RenderSystem/include/Light.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <random>

namespace
{
using namespace RenderSystem;
using Grid = ClusteredLightGrid;

void InitLight(Light& light, float id, Vector3f position, float radius)
{
    light.setPosition(position);
    light.setColor({1, 1, 1});
    light.setStrength({id, id, id});
    light.setFalloffStart(0);
    light.setFalloffEnd(radius);
}

// 独立解码上传给 SceneLights.hlsl 的缓冲。用强度标识输入光源，验证排序后的映射。
std::vector<int> Query(const Grid& grid, uint32_t x, uint32_t y, float depth)
{
    const auto& data = grid.GetGrid();
    const auto& lights = grid.GetLights();
    std::vector<int> ids;
    const uint32_t globals = data.at(Grid::GlobalCount);
    for (uint32_t i = 0; i < globals; ++i)
        ids.push_back(int(lights.at(i).params.x));
    const uint32_t words = data.at(Grid::WordsPerMask);
    if (words == 0)
        return ids;

    const uint32_t bins = data.at(Grid::BinCount);
    const float logNear = std::bit_cast<float>(data.at(Grid::Log2Near));
    const float z = (std::log2(depth) - logNear) * data.at(Grid::BinsPerOctave);
    const auto bin = static_cast<uint32_t>(std::clamp(z, 0.0f, float(bins - 1)));
    const uint32_t tileSize = 1u << data.at(Grid::TileShift);
    const uint32_t tile = y / tileSize * data.at(Grid::Columns) + x / tileSize;
    const size_t zOffset = Grid::HeaderSize + bin * (words + 2);
    const size_t xyOffset = Grid::HeaderSize + bins * (words + 2) + tile * words;
    for (uint32_t w = data.at(zOffset); w < data.at(zOffset + 1); ++w)
    {
        uint32_t mask = data.at(zOffset + 2 + w) & data.at(xyOffset + w);
        while (mask)
        {
            const uint32_t i = globals + w * 32 + std::countr_zero(mask);
            ids.push_back(int(lights.at(i).params.x));
            mask &= mask - 1;
        }
    }
    return ids;
}

TEST_CASE("Logarithmic Z bins separate overlapping screen lights", "[cluster]")
{
    Camera camera(METAL, "test");
    camera.SetLens(90, 320, 180, 0.125f, 500);
    PointLight front, back, side, distant;
    InitLight(front, 1, {0, 0, -1}, 0.01f);
    InitLight(back, 2, {0, 0, -1024}, 0.01f);
    InitLight(side, 3, {1, 0, -1}, 0.01f);
    InitLight(distant, 4, {0, 0, -65536}, 2);
    Grid grid;
    grid.Build({&back, &side, &front}, &camera);
    const auto& data = grid.GetGrid();
    CHECK(data[Grid::BinsPerOctave] == 16);
    CHECK(data[Grid::BinCount] == 13 * 16 + 2);
    CHECK(Query(grid, 160, 90, 1) == std::vector<int>{1});
    CHECK(Query(grid, 250, 90, 1) == std::vector<int>{3});
    CHECK(Query(grid, 160, 90, 8).empty());
    CHECK(Query(grid, 160, 90, 1024) == std::vector<int>{2});
    CHECK(Query(grid, 160, 90, std::numeric_limits<float>::infinity()).empty());
    // 相同的绝对视深增量，近处已经跨层，远处仍在当前层。
    CHECK(Query(grid, 160, 90, 1.1f).empty());
    CHECK(Query(grid, 160, 90, 1024.1f) == std::vector<int>{2});
    grid.Build({&back, &side, &front, &distant}, &camera);
    CHECK(Query(grid, 160, 90, 1) == std::vector<int>{1});
    CHECK(Query(grid, 160, 90, 65536) == std::vector<int>{4});
}

TEST_CASE("Directional lights, spot data and gaps in a Z-bin mask", "[cluster]")
{
    Camera camera(METAL, "test");
    camera.SetLens(75, 333, 189, 0.1f, 100);
    DirectionLight sun, fill;
    InitLight(sun, 1, {}, 0);
    InitLight(fill, 2, {}, 0);
    sun.setDirection({0, 1, 0});
    sun.setCastShadow(true);
    fill.setDirection({1, 0, 0});
    PointLight inside, gap, behind;
    InitLight(inside, 3, {0, 0, 0.1f}, 1.5f);
    InitLight(gap, 4, {0, 0, -0.5f}, 0.02f);
    InitLight(behind, 5, {0, 0, 2}, 0.2f);
    SpotLight spot;
    InitLight(spot, 6, {0, 0, -2}, 1.2f);
    spot.setDirection({0, -1, 0});
    spot.setSpotPower(17);
    Grid grid;
    std::vector<Light*> scene{&spot, &sun, nullptr, &inside, &behind, &fill, &gap};
    grid.Build(scene, &camera);
    REQUIRE(grid.GetLights().size() == 5);
    CHECK(grid.GetLights()[0].params.w == 1);
    CHECK(grid.GetLights()[1].params.w == 0);
    CHECK(grid.GetLights()[4].positionType.w == 2);
    CHECK(grid.GetLights()[4].direction.y == -1);
    CHECK(grid.GetLights()[4].color.w == 17);
    CHECK(Query(grid, 166, 94, 1) == std::vector<int>{1, 2, 3, 6});
    CHECK(Query(grid, 332, 188, 0.1f) == std::vector<int>{1, 2, 3});
    CHECK(Query(grid, 0, 0, 100) == std::vector<int>{1, 2});
    grid.Build(scene, &camera, false);
    CHECK(Query(grid, 0, 0, 100) == std::vector<int>{1, 2, 5, 3, 4, 6});
    grid.Build({&sun}, &camera);
    CHECK(Query(grid, 0, 0, 1) == std::vector<int>{1});
    grid.Build({}, &camera);
    CHECK_FALSE(grid.GetLights().empty());
    CHECK(Query(grid, 0, 0, 1).empty());
}

TEST_CASE("Shadow slots survive depth sorting, overflow and disabling lights", "[cluster][shadow]")
{
    Camera camera(METAL, "shadow slots");
    camera.SetLens(75, 320, 180, 0.1f, 100);
    DirectionLight sun;
    InitLight(sun, 1, {}, 0);
    sun.setDirection({0, 1, 0});
    sun.setCastShadow(true);
    PointLight point;
    InitLight(point, 2, {0, 0, -7}, 1);
    point.setCastShadow(true);
    SpotLight spots[4];
    for (int i = 0; i < 4; ++i)
    {
        InitLight(spots[i], float(i + 3), {0, 0, float(i - 6)}, 1);
        spots[i].setDirection({0, -1, 0});
        spots[i].setSpotPower(i == 0 ? 1.5f : 32.0f);
        spots[i].setCastShadow(true);
    }
    const std::vector<Light*> lights{&spots[0], nullptr, &point, &spots[1], &sun, &spots[2], &spots[3]};
    Grid grid;
    for (bool clustered : {true, false})
    {
        grid.Build(lights, &camera, clustered);
        const auto& entries = grid.GetLights();
        REQUIRE(entries.size() == 6);
        // Directionals first, then local lights in reverse declaration order by depth.
        CHECK(entries[0].params.w == 1);
        CHECK(entries[1].params.w == 0);
        CHECK(entries[2].params.w == 4);
        CHECK(entries[3].params.w == 3);
        CHECK(entries[4].params.w == 2);
        CHECK(entries[5].params.w == 0);
        CHECK(entries[4].direction.w == spots[0].getShadowConeCos());
        CHECK(entries[4].direction.w > 0.0f);
        CHECK(entries[4].direction.w < entries[3].direction.w);
        CHECK(std::abs(std::pow(entries[3].direction.w, 32.0f) - 0.01f) < 1e-5f);
    }

    sun.setCastShadow(false);
    spots[0].setCastShadow(false);
    spots[1].setDirection({0, 0, 0});
    grid.Build(lights, &camera);
    CHECK(sun.getShadowSlot() == -1);
    CHECK(spots[0].getShadowSlot() == -1);
    CHECK(spots[1].getShadowSlot() == -1);
    CHECK(spots[2].getShadowSlot() == 0);
    CHECK(spots[3].getShadowSlot() == 1);
    CHECK(point.getShadowSlot() == -1);
    CHECK(grid.GetLights()[4].direction.w == 0.0f);
    CHECK(ShadowSlotParams{}.uniforms.ShadowFlags.x == 0.0f);

    spots[1].setDirection({0, -1, 0});
    spots[1].setFalloffEnd(0);
    spots[2].setShadowSoftness(-1.0f);
    grid.Build(lights, &camera);
    CHECK(spots[1].getShadowSlot() == -1);
    CHECK(spots[2].getShadowSoftness() == 0.0f);
    CHECK(spots[2].getShadowSlot() == -1);
    CHECK(spots[3].getShadowSlot() == 0);
}

TEST_CASE("Cluster bitsets span whole words and shrink without stale lights", "[cluster]")
{
    Camera camera(METAL, "test");
    camera.SetLens(60, 33, 17, 0.1f, 500);
    std::vector<PointLight> points(1025);
    Grid grid;
    for (int count : {1, 31, 32, 33, 64, 65, 257, 1025, 0, 32})
    {
        std::vector<Light*> scene;
        std::vector<int> expected;
        for (int i = 0; i < count; ++i)
        {
            InitLight(points[i], i + 1, {0, 0, -2}, 0.5f);
            scene.push_back(&points[i]);
            expected.push_back(i + 1);
        }
        grid.Build(scene, &camera);
        CHECK(grid.GetGrid()[Grid::WordsPerMask] == (count + 31) / 32);
        CHECK(Query(grid, 16, 8, 2) == expected);
    }
}

TEST_CASE("Large grids coarsen XY without truncating light indices to 16 bits", "[cluster]")
{
    Camera camera(VULKAN, "test");
    camera.SetLens(90, 1025, 1025, 0.1f, 100);
    // 65×65 个块、每块 2049 个字会超过 32 MiB。最后一盏灯独占一个深度层和最后一个字。
    std::vector<PointLight> points(65537);
    std::vector<Light*> scene;
    scene.reserve(points.size());
    for (auto& point : points)
    {
        InitLight(point, 1, {0, 0, -1}, 0.001f);
        scene.push_back(&point);
    }
    InitLight(points.back(), 65537, {9.99f, -9.99f, -10}, 0.03f);
    Grid grid;
    grid.Build(scene, &camera);
    REQUIRE(grid.GetLights().size() == points.size());
    CHECK(grid.GetGrid()[Grid::WordsPerMask] == 2049);
    CHECK(grid.GetGrid()[Grid::Columns] == 33);
    CHECK(grid.GetGrid()[Grid::Rows] == 33);
    CHECK(Query(grid, 1024, 1024, 10) == std::vector<int>{65537});
    CHECK(Query(grid, 512, 512, 10).empty());
    CHECK(Query(grid, 1024, 1024, 1).empty());
}

TEST_CASE("Camera movement and lens changes rebuild the visible light set", "[cluster]")
{
    Camera camera(VULKAN, "test");
    camera.SetLens(75, 257, 129, 0.1f, 100);
    PointLight front, back, invalid;
    InitLight(front, 1, {0, 0, -2}, 0.3f);
    InitLight(back, 2, {0, 0, 2}, 0.3f);
    InitLight(invalid, 3, {0, 0, -2}, 0);
    Grid grid;
    std::vector<Light*> scene{&front, &back, &invalid};
    grid.Build(scene, nullptr);
    CHECK(Query(grid, 0, 0, 1) == std::vector<int>{1, 2});
    grid.Build(scene, &camera);
    CHECK(Query(grid, 128, 64, 2) == std::vector<int>{1});
    camera.LookAt({0, 0, 1}, {0, 0, 2}, {0, 1, 0});
    camera.SetLens(90, 99, 129, 0.25f, 100);
    grid.Build(scene, &camera);
    CHECK(Query(grid, 49, 64, 1) == std::vector<int>{2});
    CHECK(Query(grid, 49, 64, 2).empty());
    camera.SetNearClipDistance(1.5f);
    grid.Build(scene, &camera);
    CHECK(Query(grid, 49, 64, 1.5f).empty());
}

TEST_CASE("Projected spheres contain every sampled lit pixel including near-plane crossings", "[cluster]")
{
    Camera camera(METAL, "test");
    camera.LookAt({1, 2, 3}, {-2, 1, 4}, {0, 1, 0});
    std::mt19937 random(17);
    std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
    Grid grid;
    PointLight light;
    for (auto size : {Vector2i(321, 181), Vector2i(127, 255)})
    {
        camera.SetLens(70, size.x, size.y, 0.05f, 1000);
        camera.SetProjectionJitter(0.93f / size.x, -0.97f / size.y);
        const auto invView = camera.GetViewMatrix().Inverse();
        const auto proj = camera.GetProjectionMatrix();
        for (int i = 0; i < 1000; ++i)
        {
            const auto x = i % 5 == 0 ? size.x - 1 : random() % size.x;
            const auto y = i % 7 == 0 ? size.y - 1 : random() % size.y;
            const float z = 0.05f * std::exp2(float(i % 257) / 16);
            const float vx = (2 * (x + 0.5f) / size.x - 1 + proj[0][2]) * z / proj[0][0];
            const float vy = (1 - 2 * (y + 0.5f) / size.y + proj[1][2]) * z / proj[1][1];
            const float r = z * std::exp2(6 * unit(random) - 3);
            const Vector3f offset = Vector3f(unit(random), unit(random), unit(random)).Normalize() * (r * 0.999f);
            const auto center = invView * (Vector3f(vx, vy, -z) + offset);
            InitLight(light, 1, center, r);
            grid.Build({&light}, &camera);
            CAPTURE(x, y, z, r);
            REQUIRE(Query(grid, x, y, z) == std::vector<int>{1});
        }
    }
}
}
