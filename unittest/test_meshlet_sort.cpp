#include <catch2/catch_test_macros.hpp>
#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"
#include "Runtime/RenderSystem/include/meshlet/MeshLetFile.h"

namespace
{
using namespace RenderSystem;

// AABB 中心为 (x, y, z)。球数据保持相同，确保排序依据是实际顶点。
void AddTriangle(MeshletFileData& data, float x, float y = 0, float z = 0)
{
    const uint32_t id = data.GetMeshletCount();
    Meshlet m{};
    m.vertexOffset = data.GetVertexCount();
    m.triangleOffset = id;
    m.vertexCount = 3;
    m.triangleCount = 1;
    m.boundingSphere = m.parentBoundingSphere = {0, 0, 0, 64};
    data.vertexPositions.insert(data.vertexPositions.end(), {
        x - 0.25f, y - 0.25f, z, x + 0.25f, y - 0.25f, z, x, y + 0.25f, z});
    data.meshletVertices.insert(data.meshletVertices.end(), {3 * id, 3 * id + 1, 3 * id + 2});
    data.meshletTriangles.push_back(id % 2 ? 0x010200u : 0x020100u);

    const auto level = data.lodCount == 2 && id >= data.lodMeshletOffsets[1] ? 1u : 0u;
    const auto groupId = data.meshletPartitions.empty() ? 0u : data.meshletPartitions.at(id);
    data.groups.resize(std::max(data.numPartitions, 1u));
    auto& group = data.groups.at(groupId);
    auto& cluster = data.clusters.emplace_back();
    cluster.memberOfGroup = groupId;
    cluster.lodBounds = m.boundingSphere;
    for (uint32_t v = 0; v < 3; ++v)
        cluster.bounds.Include(data.vertexPositions.data() + 3 * (m.vertexOffset + v));
    group.bounds.Include(cluster.bounds);
    group.children.push_back(id);
    group.lodLevel = level;
    group.parentLodBounds = m.boundingSphere;
    if (level + 1 < data.lodCount)
        group.parentLodError = 1.0f;
    m.parentLodError = group.parentLodError;
    if (level > 0)
    {
        // The two coarse triangles each replace a different fine group.
        cluster.generatedByGroup = id - data.lodMeshletOffsets[1];
        auto& source = data.groups.at(cluster.generatedByGroup);
        source.parents.push_back(id);
        m.lodError = source.parentLodError;
    }
    data.meshlets.push_back(m);
}

TEST_CASE("Paging sorts LODs, group bounds and child bounds without losing geometry", "[meshlet]")
{
    MeshletFileData data;
    data.lodCount = 2;
    data.lodMeshletOffsets = {0, 4};
    data.lodMeshletCounts = {4, 2};
    data.numPartitions = 4;
    data.meshletPartitions = {0, 1, 0, 0, 2, 3};
    // LOD0 组 0 的联合包围盒中心为 -3，成员中心均值为 -5。
    // 排序时组 1（中心 -4）应排在组 0 前，组 0 内按 -10、-9、4 排列。
    for (float x : {4.f, -4.f, -10.f, -9.f, 20.f, -20.f})
        AddTriangle(data, x);

    const auto original = data;
    const uint32_t expected[] = {5, 4, 1, 2, 3, 0};
    for (int pass = 0; pass < 2; ++pass)
    {
        REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
        CHECK(data.lodMeshletOffsets == std::vector<uint32_t>{2, 0});
        CHECK(data.lodMeshletCounts == original.lodMeshletCounts);
        CHECK(data.vertexPositions == original.vertexPositions);
        CHECK(data.numPartitions == 4);
        CHECK(data.meshletPartitions == std::vector<uint32_t>{0, 1, 2, 3, 3, 3});
        REQUIRE(data.meshlets.size() == 6);
        REQUIRE(data.meshletVertices.size() == 18);
        REQUIRE(data.meshletTriangles.size() == 6);
        for (uint32_t i = 0; i < 6; ++i)
        {
            CAPTURE(pass, i);
            const auto& m = data.meshlets[i];
            CHECK(m.parentLodError == original.meshlets[expected[i]].parentLodError);
            CHECK(m.vertexOffset == 3 * i);
            CHECK(m.triangleOffset == i);
            CHECK(data.meshletTriangles[i] == original.meshletTriangles[expected[i]]);
            for (uint32_t j = 0; j < 3; ++j)
                CHECK(data.meshletVertices[3 * i + j] == 3 * expected[i] + j);
        }
    }

    // 最粗层已经移到头部，不能再把整个数组当作待简化的尾部切片。
    MeshletBuilder builder;
    builder.SetMinMeshletsForPartition(2);
    CHECK_FALSE(builder.BuildNextLOD(data));
    CHECK(data.lodCount == 2);
}

TEST_CASE("Morton order interleaves XYZ and preserves equal centers", "[meshlet]")
{
    MeshletFileData data;
    data.lodCount = 1;
    data.lodMeshletOffsets = {0};
    data.lodMeshletCounts = {5};
    data.numPartitions = 1;
    data.meshletPartitions = {0, 0, 0, 0, 0};
    AddTriangle(data, 0, 0, 8);
    AddTriangle(data, 0, 8, 0);
    AddTriangle(data, 8, 0, 0);
    AddTriangle(data, 0);
    AddTriangle(data, 0);
    REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
    std::vector<uint32_t> tags;
    for (const auto& m : data.meshlets)
        tags.push_back(data.meshletVertices[m.vertexOffset] / 3);
    CHECK(tags == std::vector<uint32_t>{3, 4, 2, 1, 0});
}

TEST_CASE("A single root group preserves both fine groups with equal centers", "[meshlet]")
{
    MeshletFileData data;
    data.lodCount = 2;
    data.lodMeshletOffsets = {0, 3};
    data.lodMeshletCounts = {3, 2};
    data.numPartitions = 3;
    data.meshletPartitions = {1, 0, 1, 2, 2};
    // 两个细层组中心相同，按首次出现顺序排列，组内仍需排序。
    for (float x : {1.f, 0.f, -1.f, 8.f, 9.f})
        AddTriangle(data, x);

    REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
    CHECK(data.lodMeshletOffsets == std::vector<uint32_t>{2, 0});
    CHECK(data.numPartitions == 3);
    CHECK(data.meshletPartitions == std::vector<uint32_t>{0, 0, 1, 1, 2});
    std::vector<uint32_t> tags;
    for (const auto& m : data.meshlets)
        tags.push_back(data.meshletVertices[m.vertexOffset] / 3);
    CHECK(tags == std::vector<uint32_t>{3, 4, 2, 0, 1});
}

TEST_CASE("Paging supports an unpartitioned meshlet and rejects invalid vertex references", "[meshlet]")
{
    MeshletFileData data;
    data.lodCount = 1;
    data.lodMeshletOffsets = {0};
    data.lodMeshletCounts = {1};
    AddTriangle(data, 0);
    REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
    CHECK(data.meshletVertices == std::vector<uint32_t>{0, 1, 2});
    CHECK(data.numPartitions == 0);
    CHECK(data.meshletPartitions.empty());

    data.numPartitions = 1;
    data.meshletPartitions = {0, 0};
    AddTriangle(data, -1);
    data.lodMeshletCounts[0] = 2;
    REQUIRE(data.HasValidClusterHierarchy());
    data.meshletVertices.back() = data.GetVertexCount();
    const auto invalid = data;
    CHECK_FALSE(MeshletBuilder::SortMeshletsForPaging(data));
    CHECK(data.meshletVertices == invalid.meshletVertices);
    CHECK(data.meshletTriangles == invalid.meshletTriangles);
    CHECK(data.lodMeshletOffsets == invalid.lodMeshletOffsets);
}
}
