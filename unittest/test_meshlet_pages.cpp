#include <catch2/catch_test_macros.hpp>

#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"
#include "Runtime/RenderSystem/include/meshlet/MeshLetFile.h"

#include <algorithm>
#include <random>

namespace
{
using namespace RenderSystem;

// 共用一份顶点池。默认每簇 64 + 48 * 12 + 96 * 4 = 1024 字节。
void AddMeshlet(MeshletFileData& data, uint32_t group, uint32_t vertices = 48, uint32_t triangles = 96)
{
    if (data.meshlets.empty())
    {
        data.lodCount = 1;
        data.lodMeshletOffsets = {0};
        data.lodMeshletCounts = {0};
        data.vertexPositions.resize(64 * 3);
    }

    Meshlet m{};
    m.vertexOffset = static_cast<uint32_t>(data.meshletVertices.size());
    m.triangleOffset = static_cast<uint32_t>(data.meshletTriangles.size());
    m.vertexCount = vertices;
    m.triangleCount = triangles;
    for (uint32_t v = 0; v < vertices; ++v)
        data.meshletVertices.push_back(v);
    data.meshletTriangles.insert(data.meshletTriangles.end(), triangles, 0x020100u);
    data.meshlets.push_back(m);
    data.meshletPartitions.push_back(group);
    data.numPartitions = group + 1;
    ++data.lodMeshletCounts[0];
}

TEST_CASE("Page allocation allows exact fits and splits one group at every page boundary", "[meshlet][pages]")
{
    MeshletFileData data;
    for (int i = 0; i < 192; ++i)
        AddMeshlet(data, 0);

    REQUIRE(MeshletBuilder::AllocatePages(data));
    CHECK(data.GetRootPageCount() == 2);
    CHECK_FALSE(data.RootPagesCoverCoarsestLOD());
    CHECK(data.pages == std::vector<MeshletPage>{
        {0, 32, 0, 1, 32768}, {32, 32, 1, 1, 32768}, {64, 128, 2, 1, 131072}});
    CHECK(data.groupParts == std::vector<MeshletGroupPart>{
        {0, 0, 0, 0, 32}, {0, 1, 0, 32, 32}, {0, 2, 0, 64, 128}});

    AddMeshlet(data, 0);
    CHECK_FALSE(data.HasValidPageLayout());
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(data.pages.size() == 4);
    REQUIRE(data.groupParts.size() == 4);
    CHECK(data.pages.back() == MeshletPage{192, 1, 3, 1, 1024});
    CHECK(data.groupParts.back() == MeshletGroupPart{0, 3, 0, 192, 1});
}

TEST_CASE("Four bytes over capacity opens a page and simultaneous group changes create one part", "[meshlet][pages]")
{
    MeshletFileData data;
    for (uint32_t i = 0; i < 66; ++i)
    {
        const uint32_t group = i < 2 ? 0 : i < 31 ? 1 : i < 64 ? 2 : 3;
        AddMeshlet(data, group, 48, i == 31 ? 97 : 96);
    }
    data.lodCount = 2;
    data.lodMeshletOffsets = {2, 0};
    data.lodMeshletCounts = {64, 2};

    const auto before = data;
    for (int pass = 0; pass < 2; ++pass)
    {
        REQUIRE(MeshletBuilder::AllocatePages(data));
        CHECK(data.RootPagesCoverCoarsestLOD());
        CHECK(data.pages == std::vector<MeshletPage>{
            {0, 31, 0, 2, 31744}, {31, 31, 2, 1, 31748}, {62, 4, 3, 2, 4096}});
        CHECK(data.groupParts == std::vector<MeshletGroupPart>{
            {0, 0, 1, 0, 2}, {1, 0, 0, 2, 29}, {2, 1, 0, 31, 31},
            {2, 2, 0, 62, 2}, {3, 2, 0, 64, 2}});
        CHECK(data.meshletVertices == before.meshletVertices);
        CHECK(data.meshletTriangles == before.meshletTriangles);
        CHECK(data.meshletPartitions == before.meshletPartitions);
        CHECK(data.lodMeshletOffsets == before.lodMeshletOffsets);
    }
}

TEST_CASE("Empty input and a single unpartitioned meshlet need no dummy pages or groups", "[meshlet][pages]")
{
    MeshletFileData data;
    REQUIRE(MeshletBuilder::AllocatePages(data));
    CHECK(data.pages.empty());
    CHECK(data.groupParts.empty());
    CHECK_FALSE(data.RootPagesCoverCoarsestLOD());

    const float positions[] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    const uint32_t indices[] = {0, 1, 2};
    MeshletBuilder builder;
    for (int pass = 0; pass < 2; ++pass)
    {
        REQUIRE(builder.Build(positions, 3, indices, 3, data));
        REQUIRE(data.pages.empty());
        REQUIRE(data.groupParts.empty());
        REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
        REQUIRE(MeshletBuilder::AllocatePages(data));
        CHECK(data.numPartitions == 0);
        CHECK(data.meshletPartitions.empty());
        CHECK(data.GetRootPageCount() == 1);
        CHECK(data.RootPagesCoverCoarsestLOD());
        CHECK(data.pages == std::vector<MeshletPage>{{0, 1, 0, 1, 104}});
        CHECK(data.groupParts == std::vector<MeshletGroupPart>{{0, 0, 0, 0, 1}});
    }
}

TEST_CASE("Sorting and paging a simplified grid keeps the complete coarsest LOD resident", "[meshlet][pages]")
{
    constexpr uint32_t side = 81;
    std::vector<float> positions;
    std::vector<uint32_t> indices;
    for (uint32_t y = 0; y < side; ++y)
    {
        for (uint32_t x = 0; x < side; ++x)
        {
            positions.insert(positions.end(), {float(x), float(y), 0.f});
            if (x + 1 == side || y + 1 == side)
                continue;
            const uint32_t i = y * side + x;
            indices.insert(indices.end(), {i, i + 1, i + side + 1, i, i + side + 1, i + side});
        }
    }

    MeshletBuilder builder;
    builder.SetGroupTargetSize(120);
    builder.SetMinMeshletsForPartition(2);
    MeshletFileData data;
    REQUIRE(builder.Build(positions.data(), positions.size() / 3, indices.data(), indices.size(), data));
    REQUIRE(builder.BuildNextLOD(data));
    REQUIRE(builder.BuildNextLOD(data));
    REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
    REQUIRE(MeshletBuilder::AllocatePages(data));
    CHECK(data.RootPagesCoverCoarsestLOD());
    REQUIRE(data.pages.size() > 2);
    CHECK(data.pages[1].firstMeshlet + data.pages[1].meshletCount >= data.lodMeshletCounts.back());
    CHECK_FALSE(builder.BuildNextLOD(data));

    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.pages == data.pages);
    CHECK(loaded.groupParts == data.groupParts);
    CHECK(loaded.meshletVertices == data.meshletVertices);
    CHECK(loaded.meshletTriangles == data.meshletTriangles);
}

TEST_CASE("Locked isolated triangles cannot produce duplicate LODs to satisfy the root budget", "[meshlet][pages]")
{
    std::vector<float> positions;
    std::vector<uint32_t> indices;
    for (uint32_t i = 0; i < 2000; ++i)
    {
        const float x = float(i % 40), y = float(i / 40);
        positions.insert(positions.end(), {x, y, 0.f, x + 0.5f, y, 0.f, x, y + 0.5f, 0.f});
        indices.insert(indices.end(), {3 * i, 3 * i + 1, 3 * i + 2});
    }

    MeshletBuilder builder;
    builder.SetGroupTargetSize(120);
    builder.SetMinMeshletsForPartition(2);
    MeshletFileData data;
    REQUIRE(builder.Build(positions.data(), positions.size() / 3, indices.data(), indices.size(), data));
    CHECK_FALSE(builder.BuildNextLOD(data));
    CHECK(data.lodCount == 1);
    REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
    REQUIRE(MeshletBuilder::AllocatePages(data));
    CHECK_FALSE(data.RootPagesCoverCoarsestLOD());
    CHECK(data.GetRootPageCount() == 2);
    CHECK(data.pages.size() > 2);
}

TEST_CASE("Invalid inputs cannot partially replace existing page tables", "[meshlet][pages]")
{
    MeshletFileData data;
    for (uint32_t i = 0; i < 66; ++i)
        AddMeshlet(data, i / 33);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    const auto pages = data.pages;
    const auto parts = data.groupParts;

    SECTION("group reappears") { data.meshletPartitions.back() = 0; }
    SECTION("missing partition") { data.meshletPartitions.pop_back(); }
    SECTION("wrong number of groups") { ++data.numPartitions; }
    SECTION("invalid size") { data.meshlets.back().vertexCount = UINT32_MAX; }
    SECTION("empty meshlet") { data.meshlets.back().triangleCount = 0; }
    SECTION("LOD order has not been sorted")
    {
        data.lodCount = 2;
        data.lodMeshletOffsets = {0, 33};
        data.lodMeshletCounts = {33, 33};
    }
    SECTION("one group spans different LODs")
    {
        data.lodCount = 2;
        data.lodMeshletOffsets = {32, 0};
        data.lodMeshletCounts = {34, 32};
    }
    SECTION("oversized LOD") { data.lodMeshletCounts[0] = UINT32_MAX; }
    CHECK_FALSE(MeshletBuilder::AllocatePages(data));
    CHECK(data.pages == pages);
    CHECK(data.groupParts == parts);
}

TEST_CASE("Randomized page and part ranges cover every sorted meshlet exactly once", "[meshlet][pages]")
{
    std::mt19937 rng(4402);
    for (int trial = 0; trial < 40; ++trial)
    {
        CAPTURE(trial);
        MeshletFileData data;
        const uint32_t count = 1 + rng() % 900;
        uint32_t group = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            if (i && rng() % 41 == 0)
                ++group;
            AddMeshlet(data, group, 3 + rng() % 62, 1 + rng() % 124);
        }
        REQUIRE(MeshletBuilder::AllocatePages(data));

        // 从页和切片反向遍历，独立检查连续性、簇归属、字节总数和页的最大装入量。
        auto bytes = [](const Meshlet& m) { return 64u + 12u * m.vertexCount + 4u * m.triangleCount; };
        uint32_t meshlet = 0;
        uint32_t part = 0;
        for (uint32_t p = 0; p < data.pages.size(); ++p)
        {
            const auto& page = data.pages[p];
            const uint32_t capacity = p < 2 ? 32768 : 131072;
            CHECK(page.firstMeshlet == meshlet);
            CHECK(page.firstPart == part);
            REQUIRE(page.partCount > 0);
            uint32_t used = 0;
            for (uint32_t j = 0; j < page.partCount; ++j)
            {
                REQUIRE(part < data.groupParts.size());
                const auto& slice = data.groupParts[part++];
                CHECK(slice.pageIndex == p);
                CHECK(slice.firstMeshlet == meshlet);
                REQUIRE(slice.meshletCount > 0);
                if (j > 0)
                    CHECK(slice.groupIndex != data.groupParts[part - 2].groupIndex);
                REQUIRE(slice.meshletCount <= count - meshlet);
                for (uint32_t k = 0; k < slice.meshletCount; ++k)
                {
                    CHECK(data.meshletPartitions[meshlet] == slice.groupIndex);
                    used += bytes(data.meshlets[meshlet++]);
                }
            }
            CHECK(page.meshletCount == meshlet - page.firstMeshlet);
            CHECK(page.usedBytes == used);
            CHECK(used <= capacity);
            if (meshlet < count)
                CHECK(used + bytes(data.meshlets[meshlet]) > capacity);
        }
        CHECK(meshlet == count);
        CHECK(part == data.groupParts.size());
    }
}

TEST_CASE("Meshlet files round-trip page tables and accept old files without the extension", "[meshlet][pages]")
{
    MeshletFileData data;
    for (uint32_t i = 0; i < 80; ++i)
        AddMeshlet(data, i / 20);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.pages == data.pages);
    CHECK(loaded.groupParts == data.groupParts);
    std::vector<uint8_t> roundTrip;
    REQUIRE(SerializeMeshletFile(loaded, roundTrip));
    CHECK(roundTrip == bytes);

    const size_t legacySize = bytes.size() - 12 - 20 * (data.pages.size() + data.groupParts.size());
    REQUIRE(DeserializeMeshletFile(std::span(bytes).first(legacySize), loaded));
    CHECK(loaded.pages.empty());
    CHECK(loaded.groupParts.empty());
    CHECK(loaded.meshletPartitions == data.meshletPartitions);
    REQUIRE(MeshletBuilder::AllocatePages(loaded));
    CHECK(loaded.pages == data.pages);
    CHECK(loaded.groupParts == data.groupParts);

    // 旧文件可恰好结束在分区表之后，任何不完整的分页段都应失败。
    for (size_t end = legacySize + 1; end < bytes.size(); ++end)
        REQUIRE_FALSE(DeserializeMeshletFile(std::span(bytes).first(end), loaded));
    CHECK(loaded.pages == data.pages);
    CHECK(loaded.groupParts == data.groupParts);

    SECTION("unknown page version") { bytes[legacySize + 3] = '2'; }
    SECTION("invalid page count") { std::fill_n(bytes.begin() + legacySize + 4, 4, 0xff); }
    SECTION("page byte count") { bytes[legacySize + 8 + 16] ^= 1; }
    SECTION("invalid part page index") { bytes[bytes.size() - 16] ^= 1; }
    SECTION("trailing bytes") { bytes.push_back(0); }
    CHECK_FALSE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.groupParts == data.groupParts);
}

TEST_CASE("Serialization refuses stale page counts and invalid geometry", "[meshlet][pages]")
{
    MeshletFileData data;
    AddMeshlet(data, 0);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    SECTION("stale table") { ++data.pages.front().usedBytes; }
    SECTION("missing slice") { data.groupParts.clear(); }
    SECTION("bad vertex") { data.meshletVertices[0] = data.GetVertexCount(); }
    SECTION("bad triangle") { data.meshletTriangles[0] = 0x00ff0100; }
    SECTION("bad span") { data.meshlets.front().triangleOffset = UINT32_MAX; }
    std::vector<uint8_t> bytes = {42};
    CHECK_FALSE(SerializeMeshletFile(data, bytes));
    CHECK(bytes == std::vector<uint8_t>{42});
}

TEST_CASE("A legacy unpartitioned file clears old tables only after a complete read", "[meshlet][pages]")
{
    MeshletFileData loaded;
    AddMeshlet(loaded, 0);
    REQUIRE(MeshletBuilder::AllocatePages(loaded));

    MeshletFileData single;
    AddMeshlet(single, 0, 3, 1);
    single.numPartitions = 0;
    single.meshletPartitions.clear();
    single.vertexPositions.resize(9);
    REQUIRE(MeshletBuilder::AllocatePages(single));
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(single, bytes));

    // 单三角形旧版前缀共 148 字节，之前的任何截断都不能被识别为完整文件。
    constexpr size_t oldSize = 148;
    REQUIRE(bytes.size() == oldSize + 52);
    for (size_t end = 0; end < oldSize; ++end)
        REQUIRE_FALSE(DeserializeMeshletFile(std::span(bytes).first(end), loaded));
    CHECK(loaded.meshletPartitions == std::vector<uint32_t>{0});
    REQUIRE(loaded.pages.size() == 1);
    CHECK(loaded.pages.front().usedBytes == 1024);
    REQUIRE(DeserializeMeshletFile(std::span(bytes).first(oldSize), loaded));
    CHECK(loaded.meshletPartitions.empty());
    CHECK(loaded.pages.empty());
    CHECK(loaded.groupParts.empty());
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.pages == single.pages);
    CHECK(loaded.groupParts == single.groupParts);
}
} // namespace
