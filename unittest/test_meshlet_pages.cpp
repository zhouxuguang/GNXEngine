#include <catch2/catch_test_macros.hpp>

#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"
#include "Runtime/RenderSystem/include/meshlet/MeshLetFile.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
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
    m.boundingSphere = m.parentBoundingSphere = {0, 0, 0, 0};
    m.parentLodError = std::numeric_limits<float>::infinity();
    auto& cluster = data.clusters.emplace_back();
    cluster.memberOfGroup = group;
    cluster.lodBounds = m.boundingSphere;
    cluster.bounds.Include(data.vertexPositions.data());
    data.groups.resize(group + 1);
    auto& g = data.groups[group];
    g.parentLodBounds = m.parentBoundingSphere;
    g.children.push_back(data.GetMeshletCount());
    g.bounds.Include(cluster.bounds);
    data.meshlets.push_back(m);
    data.meshletPartitions.push_back(group);
    data.numPartitions = group + 1;
    ++data.lodMeshletCounts[0];
}

TEST_CASE("Hierarchy nodes use the first child slot to distinguish leaves from four-way branches", "[meshlet][hierarchy]")
{
    MeshletHierarchyNode node;
    CHECK(node.IsLeaf());
    CHECK_FALSE(node.HasResidentPage());
    CHECK(node.groupPartIndex == UINT32_MAX);
    CHECK(node.clusterPageIndex == UINT32_MAX);
    CHECK(node.numClusters == 0);
    CHECK(node.requestPageCount == 0);
    REQUIRE(std::size(node.childNodeIndices) == 4);
    for (uint32_t child : node.childNodeIndices)
        CHECK(child == UINT32_MAX);

    node.childNodeIndices[0] = 0; // 0 是有效节点索引。
    CHECK_FALSE(node.IsLeaf());
    node.clusterPageIndex = 0; // 内部节点不使用物理页号。
    CHECK_FALSE(node.HasResidentPage());
}

TEST_CASE("Hierarchy leaves keep a page-local slice separate from the whole group's request", "[meshlet][hierarchy]")
{
    MeshletFileData data;
    AddMeshlet(data, 0);
    for (uint32_t i = 0; i < 32; ++i)
        AddMeshlet(data, 1);

    // 同组的两片在空间上分离。每个指定簇的第一个顶点移到新位置，其余顶点仍在原点。
    auto& group = data.groups[1];
    group.parentLodBounds = {3, 2, -1, 128};
    for (uint32_t id : group.children)
        data.meshlets[id].parentBoundingSphere = group.parentLodBounds;
    auto moveVertex = [&](uint32_t id, std::array<float, 3> pos) {
        auto& m = data.meshlets[id];
        data.meshletVertices[m.vertexOffset] = data.GetVertexCount();
        data.vertexPositions.insert(data.vertexPositions.end(), pos.begin(), pos.end());
        m.boundingSphere = {0, 0, 0, 64};
        data.clusters[id].lodBounds = m.boundingSphere;
        data.clusters[id].bounds.Include(pos.data());
        group.bounds.Include(pos.data());
    };
    moveVertex(1, {-8, 2, 0});
    moveVertex(16, {4, 6, -2});
    moveVertex(32, {30, -4, 8});
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(data.groupParts.size() == 3);

    MeshletBuilder::HierarchyLeavesByLOD leaves;
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
    REQUIRE(leaves.size() == 1);
    REQUIRE(leaves[0].size() == 3);
    CHECK(leaves[0][0].requestPageCount == 1);
    CHECK(std::to_array(leaves[0][1].boundsCenter) == std::array<float, 3>{-2, 3, -1});
    CHECK(std::to_array(leaves[0][1].boundsExtent) == std::array<float, 3>{6, 3, 1});
    CHECK(std::to_array(leaves[0][2].boundsCenter) == std::array<float, 3>{15, -2, 4});
    CHECK(std::to_array(leaves[0][2].boundsExtent) == std::array<float, 3>{15, 2, 4});
    for (uint32_t index : {1u, 2u})
    {
        auto& leaf = leaves[0][index];
        CHECK(std::to_array(leaf.lodSphereBounds) == std::array<float, 4>{3, 2, -1, 128});
        CHECK(leaf.maxParentLodError == std::numeric_limits<float>::infinity());
        for (uint32_t child : leaf.childNodeIndices)
            CHECK(child == UINT32_MAX);
        CHECK(leaf.IsLeaf());
        CHECK_FALSE(leaf.HasResidentPage());
        // 逻辑页 0、1 分别映射到 GPU 页 7、0，物理页 0 也有效。
        const uint32_t gpuPage = index == 1 ? 7u : 0u;
        leaf.clusterPageIndex = gpuPage;
        CHECK(leaf.HasResidentPage());

        // 按 GPU 的 32 位字布局读取，第二片的全局起点为 32，页内偏移为 0。
        const auto words = std::bit_cast<std::array<uint32_t, 20>>(leaf);
        CHECK(words[11] == index);
        CHECK(words[16] == (index == 1 ? 1u : 0u));
        CHECK(words[17] == 0);
        CHECK(words[18] == gpuPage);
        CHECK(words[19] == ((2u << 16) | (index == 1 ? 31u : 1u)));

        leaf.clusterPageIndex = MeshletHierarchyNode::kInvalidIndex;
        CHECK_FALSE(leaf.HasResidentPage());
        CHECK(leaf.groupPartIndex == index);
    }
}

TEST_CASE("All six slices of a group request the same full range of logical pages", "[meshlet][hierarchy]")
{
    MeshletFileData data;
    for (uint32_t i = 0; i < 32; ++i)
        AddMeshlet(data, 0);
    data.vertexAttributeCount = 80; // 每簇 16 KiB，跨两张根页和四张流送页。
    data.vertexAttributes.resize(data.GetVertexCount() * data.vertexAttributeCount);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    MeshletBuilder::HierarchyLeavesByLOD leaves;
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
    REQUIRE(leaves.size() == 1);
    REQUIRE(leaves[0].size() == 6);
    for (uint32_t i = 0; i < 6; ++i)
    {
        const auto& leaf = leaves[0][i];
        CHECK(leaf.groupPartIndex == i);
        CHECK(leaf.numClusters == (i < 2 ? 2 : i == 5 ? 4 : 8));
        CHECK(leaf.requestPageBegin == 0);
        CHECK(leaf.requestPageCount == 6);
        CHECK_FALSE(leaf.HasResidentPage());
    }
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.hierarchy.nodes == data.hierarchy.nodes);
    auto& last = loaded.hierarchy.nodes.back();
    REQUIRE(last.IsLeaf());
    last.requestPageCount = 1; // 即使当前切片在第一页，也必须请求整组的六页。
    CHECK_FALSE(loaded.HasValidHierarchy());
}

TEST_CASE("Invalid slices or group metadata leave the previous hierarchy leaves intact", "[meshlet][hierarchy]")
{
    MeshletFileData data;
    AddMeshlet(data, 0);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    MeshletBuilder::HierarchyLeavesByLOD leaves;
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
    REQUIRE(leaves.size() == 1);
    REQUIRE(leaves[0].size() == 1);
    leaves[0][0].clusterPageIndex = 7;

    SECTION("missing page table") { data.pages.clear(); }
    SECTION("missing slice") { data.groupParts.clear(); }
    SECTION("invalid page") { data.groupParts[0].pageIndex = UINT32_MAX; }
    SECTION("invalid group") { data.groupParts[0].groupIndex = UINT32_MAX; }
    SECTION("invalid LOD") { ++data.groupParts[0].lodLevel; }
    SECTION("invalid cluster range") { data.groupParts[0].meshletCount = UINT32_MAX; }
    SECTION("stale geometry") { data.clusters[0].bounds.upper[2] = 1; }
    SECTION("invalid error") { data.groups[0].parentLodError = std::numeric_limits<float>::quiet_NaN(); }

    CHECK_FALSE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
    REQUIRE(leaves.size() == 1);
    REQUIRE(leaves[0].size() == 1);
    CHECK(leaves[0][0].clusterPageIndex == 7);
}

TEST_CASE("Exact fits preserve the 32-cluster limit on 32 and 128 KiB pages", "[meshlet][pages]")
{
    MeshletFileData data;
    for (uint32_t i = 0; i < 192; ++i)
        AddMeshlet(data, i / 32);

    REQUIRE(MeshletBuilder::AllocatePages(data));
    CHECK(data.GetRootPageCount() == 2);
    CHECK_FALSE(data.RootPagesCoverCoarsestLOD());
    CHECK(data.pages == std::vector<MeshletPage>{
        {0, 32, 0, 1, 32768}, {32, 32, 1, 1, 32768}, {64, 128, 2, 4, 131072}});
    CHECK(data.groupParts == std::vector<MeshletGroupPart>{
        {0, 0, 0, 0, 32}, {1, 1, 0, 32, 32}, {2, 2, 0, 64, 32},
        {3, 2, 0, 96, 32}, {4, 2, 0, 128, 32}, {5, 2, 0, 160, 32}});

    AddMeshlet(data, 6);
    CHECK_FALSE(data.HasValidPageLayout());
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(data.pages.size() == 4);
    REQUIRE(data.groupParts.size() == 7);
    CHECK(data.pages.back() == MeshletPage{192, 1, 6, 1, 1024});
    CHECK(data.groupParts.back() == MeshletGroupPart{6, 3, 0, 192, 1});
}

TEST_CASE("A group split between two pages cannot contain a 33rd cluster", "[meshlet][pages]")
{
    MeshletFileData data;
    AddMeshlet(data, 0);
    for (uint32_t i = 0; i < 32; ++i)
        AddMeshlet(data, 1);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(data.groupParts.size() == 3);
    CHECK(data.groupParts[1].meshletCount == 31);
    CHECK(data.groupParts[2].meshletCount == 1);
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));

    AddMeshlet(data, 1);
    // The per-page sizes and both parts would otherwise be locally consistent.
    ++data.groupParts.back().meshletCount;
    ++data.pages.back().meshletCount;
    data.pages.back().usedBytes += 1024;
    CHECK_FALSE(data.HasValidPageLayout());
    CHECK_FALSE(data.HasValidClusterHierarchy());
    CHECK_FALSE(MeshletBuilder::AllocatePages(data));
    std::vector<uint8_t> bytes;
    CHECK_FALSE(SerializeMeshletFile(data, bytes));
}

TEST_CASE("Four bytes over capacity opens a page and simultaneous group changes create one part", "[meshlet][pages][hierarchy]")
{
    MeshletFileData data;
    for (uint32_t i = 0; i < 66; ++i)
    {
        const uint32_t group = i < 3 ? 0 : i < 31 ? 1 : i < 63 ? 2 : 3;
        AddMeshlet(data, group, 48, i == 31 ? 97 : 96);
    }
    data.lodCount = 2;
    data.lodMeshletOffsets = {3, 0};
    data.lodMeshletCounts = {63, 3};
    data.groups[0].lodLevel = 1;
    for (uint32_t i = 0; i < 3; ++i)
    {
        auto& group = data.groups[i + 1];
        group.parents = {i};
        group.parentLodError = data.meshlets[i].lodError = i * 0.75f;
        data.clusters[i].generatedByGroup = i + 1;
        for (auto id : group.children)
            data.meshlets[id].parentLodError = group.parentLodError;
    }

    const auto before = data;
    MeshletBuilder::HierarchyLeavesByLOD leaves;
    for (int pass = 0; pass < 2; ++pass)
    {
        REQUIRE(MeshletBuilder::AllocatePages(data));
        REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
        REQUIRE(leaves.size() == 2);
        REQUIRE(leaves[1].size() == 1);
        REQUIRE(leaves[0].size() == 4);
        CHECK(leaves[1][0].groupPartIndex == 0);
        CHECK(leaves[1][0].maxParentLodError == std::numeric_limits<float>::infinity());
        CHECK(leaves[0][0].maxParentLodError == 0);
        CHECK(leaves[0][0].pageClusterOffset == 3);
        for (uint32_t i : {1u, 2u})
        {
            const auto& leaf = leaves[0][i];
            CHECK(leaf.groupPartIndex == i + 1);
            CHECK(leaf.maxParentLodError == 0.75f);
            CHECK(leaf.requestPageBegin == 1);
            CHECK(leaf.requestPageCount == 2);
        }
        CHECK(leaves[0][3].requestPageBegin == 2);
        CHECK(leaves[0][3].requestPageCount == 1);
        CHECK(leaves[0][3].pageClusterOffset == 1);
        CHECK(data.RootPagesCoverCoarsestLOD());
        CHECK(data.pages == std::vector<MeshletPage>{
            {0, 31, 0, 2, 31744}, {31, 31, 2, 1, 31748}, {62, 4, 3, 2, 4096}});
        CHECK(data.groupParts == std::vector<MeshletGroupPart>{
            {0, 0, 1, 0, 3}, {1, 0, 0, 3, 28}, {2, 1, 0, 31, 31},
            {2, 2, 0, 62, 1}, {3, 2, 0, 63, 3}});
        CHECK(data.meshletVertices == before.meshletVertices);
        CHECK(data.meshletTriangles == before.meshletTriangles);
        CHECK(data.meshletPartitions == before.meshletPartitions);
        CHECK(data.lodMeshletOffsets == before.lodMeshletOffsets);
    }
}

TEST_CASE("Empty input and a single unpartitioned meshlet need no dummy pages or groups", "[meshlet][pages][hierarchy]")
{
    MeshletFileData data;
    REQUIRE(MeshletBuilder::AllocatePages(data));
    CHECK(data.pages.empty());
    CHECK(data.groupParts.empty());
    CHECK_FALSE(data.RootPagesCoverCoarsestLOD());
    MeshletBuilder::HierarchyLeavesByLOD leaves;
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
    CHECK(leaves.empty());

    // X 轴中点无法精确表示，Y 轴半尺寸会向下舍入，Z 轴退化。
    const float positions[] = {16777216, -1e-8f, 0, 16777218, 0, 0, 16777216, 1, 0};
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
        REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
        REQUIRE(leaves.size() == 1);
        REQUIRE(leaves[0].size() == 1);
        const auto& leaf = leaves[0][0];
        CHECK(leaf.groupPartIndex == 0);
        CHECK(leaf.numClusters == 1);
        CHECK(leaf.boundsExtent[2] == 0);
        for (int axis = 0; axis < 3; ++axis)
        {
            CHECK(double(leaf.boundsCenter[axis]) - leaf.boundsExtent[axis] <= data.clusters[0].bounds.lower[axis]);
            CHECK(double(leaf.boundsCenter[axis]) + leaf.boundsExtent[axis] >= data.clusters[0].bounds.upper[axis]);
        }
    }
}

TEST_CASE("Sorting and paging a simplified grid keeps the complete coarsest LOD resident", "[meshlet][pages][hierarchy]")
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

    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.pages == data.pages);
    CHECK(loaded.groupParts == data.groupParts);
    CHECK(loaded.meshletVertices == data.meshletVertices);
    CHECK(loaded.meshletTriangles == data.meshletTriangles);

    // 文件中的叶节点与读回的切片元数据必须一致，包括同一组跨页的请求范围。
    CHECK(loaded.hierarchy.nodes == data.hierarchy.nodes);
    CHECK(loaded.hierarchy.lodRoots == data.hierarchy.lodRoots);
    MeshletBuilder::HierarchyLeavesByLOD built, rebuilt;
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, built));
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(loaded, rebuilt));
    REQUIRE(built.size() == data.lodCount);
    REQUIRE(rebuilt.size() == data.lodCount);
    size_t part = 0;
    for (uint32_t lod = data.lodCount; lod-- > 0;)
    {
        REQUIRE(built[lod].size() == rebuilt[lod].size());
        for (size_t i = 0; i < built[lod].size(); ++i, ++part)
        {
            REQUIRE(part < data.groupParts.size());
            CHECK(data.groupParts[part].lodLevel == lod);
            CHECK(built[lod][i].groupPartIndex == part);
            using Words = std::array<uint32_t, 20>;
            CHECK(std::bit_cast<Words>(built[lod][i]) == std::bit_cast<Words>(rebuilt[lod][i]));
        }
    }
    CHECK(part == data.groupParts.size());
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
        AddMeshlet(data, i / 22);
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
            if (i && (data.groups.back().children.size() == 32 || rng() % 41 == 0))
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
                CHECK(slice.meshletCount <= 32);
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

TEST_CASE("Only complete MPG3 files round-trip and partial tables preserve the output", "[meshlet][pages]")
{
    MeshletFileData data;
    for (uint32_t i = 0; i < 80; ++i)
        AddMeshlet(data, i / 20);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.pages == data.pages);
    CHECK(loaded.groupParts == data.groupParts);
    std::vector<uint8_t> roundTrip;
    REQUIRE(SerializeMeshletFile(loaded, roundTrip));
    CHECK(roundTrip == bytes);

    const uint8_t tag[] = {'M', 'P', 'G', '3'};
    const auto pos = std::search(bytes.begin(), bytes.end(), std::begin(tag), std::end(tag));
    REQUIRE(pos != bytes.end());
    const size_t marker = pos - bytes.begin();
    const size_t pageEnd = marker + 12 + 20 * (data.pages.size() + data.groupParts.size());
    REQUIRE(pageEnd < bytes.size());
    SECTION("unversioned geometry only") { bytes.resize(marker); }
    SECTION("MPG1 including its complete pages")
    {
        bytes[marker + 3] = '1';
        bytes.resize(pageEnd);
    }
    SECTION("MPG2 even with a complete BVH") { bytes[marker + 3] = '2'; }
    SECTION("unknown page version") { bytes[marker + 3] = '4'; }
    SECTION("MPG3 without cluster records") { bytes.resize(pageEnd); }
    SECTION("invalid page count") { std::fill_n(bytes.begin() + marker + 4, 4, 0xff); }
    SECTION("page byte count") { bytes[marker + 8 + 16] ^= 1; }
    SECTION("invalid part page index") { bytes[pageEnd - 16] ^= 1; }
    SECTION("trailing bytes") { bytes.push_back(0); }
    CHECK_FALSE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.groupParts == data.groupParts);
    std::vector<uint8_t> after;
    REQUIRE(SerializeMeshletFile(loaded, after));
    CHECK(after == roundTrip);
}

TEST_CASE("Serialization refuses stale page counts and invalid geometry", "[meshlet][pages]")
{
    MeshletFileData data;
    AddMeshlet(data, 0);
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    SECTION("missing cluster records") { data.clusters.clear(); data.groups.clear(); }
    SECTION("65 vertices") { data.meshlets.front().vertexCount = 65; }
    SECTION("125 triangles") { data.meshlets.front().triangleCount = 125; }
    SECTION("stale table") { ++data.pages.front().usedBytes; }
    SECTION("missing slice") { data.groupParts.clear(); }
    SECTION("bad vertex") { data.meshletVertices[0] = data.GetVertexCount(); }
    SECTION("bad triangle") { data.meshletTriangles[0] = 0x00ff0100; }
    SECTION("bad span") { data.meshlets.front().triangleOffset = UINT32_MAX; }
    std::vector<uint8_t> bytes = {42};
    CHECK_FALSE(SerializeMeshletFile(data, bytes));
    CHECK(bytes == std::vector<uint8_t>{42});
}

TEST_CASE("Truncating a single-cluster MPG3 file at any byte is an error", "[meshlet][pages]")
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
    REQUIRE(MeshletBuilder::BuildHierarchy(single, single.hierarchy));
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(single, bytes));

    for (size_t end = 0; end < bytes.size(); ++end)
        REQUIRE_FALSE(DeserializeMeshletFile(std::span(bytes).first(end), loaded));
    CHECK(loaded.meshletPartitions == std::vector<uint32_t>{0});
    REQUIRE(loaded.pages.size() == 1);
    CHECK(loaded.pages.front().usedBytes == 1024);
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.pages == single.pages);
    CHECK(loaded.groups.size() == 1);
    CHECK(loaded.groupParts == single.groupParts);
    CHECK(loaded.hierarchy.rootIndex == 0);
    CHECK(loaded.hierarchy.lodRoots == std::vector<uint32_t>{0});
    CHECK(loaded.hierarchy.nodes == single.hierarchy.nodes);
}
} // namespace
