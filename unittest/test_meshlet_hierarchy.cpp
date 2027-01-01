#include <catch2/catch_test_macros.hpp>

#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>

namespace
{
using namespace RenderSystem;
using Node = MeshletHierarchyNode;
using Point = std::array<float, 3>;
using Words = std::array<uint32_t, 20>;

// 每个点对应一组一簇，便于精确控制切片数、物理顺序及退化包围盒。
MeshletFileData PointGroups(const std::vector<Point>& points)
{
    MeshletFileData data;
    data.lodCount = 1;
    data.lodMeshletOffsets = {0};
    data.lodMeshletCounts = {static_cast<uint32_t>(points.size())};
    data.numPartitions = data.lodMeshletCounts[0];
    for (const auto& p : points)
    {
        const uint32_t id = data.GetMeshletCount();
        data.vertexPositions.insert(data.vertexPositions.end(), p.begin(), p.end());
        data.meshletVertices.insert(data.meshletVertices.end(), 3, id);
        data.meshletTriangles.push_back(0x020100u);
        data.meshletPartitions.push_back(id);
        auto& meshlet = data.meshlets.emplace_back();
        meshlet.vertexOffset = 3 * id;
        meshlet.triangleOffset = id;
        meshlet.vertexCount = 3;
        meshlet.triangleCount = 1;
        meshlet.boundingSphere = meshlet.parentBoundingSphere = {p[0], p[1], p[2], 0};
        meshlet.parentLodError = std::numeric_limits<float>::infinity();
        auto& cluster = data.clusters.emplace_back();
        cluster.memberOfGroup = id;
        cluster.lodBounds = meshlet.boundingSphere;
        cluster.bounds.Include(p.data());
        auto& group = data.groups.emplace_back();
        group.bounds = cluster.bounds;
        group.parentLodBounds = cluster.lodBounds;
        group.children.push_back(id);
    }
    REQUIRE(MeshletBuilder::AllocatePages(data));
    return data;
}

void CheckHierarchy(const MeshletFileData& data, const MeshletHierarchy& hierarchy)
{
    REQUIRE(hierarchy.lodRoots.size() == data.lodCount);
    MeshletBuilder::HierarchyLeavesByLOD leaves;
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));
    std::vector<const Node*> expected(data.groupParts.size());
    for (const auto& level : leaves)
        for (const auto& leaf : level)
            expected.at(leaf.groupPartIndex) = &leaf;

    const auto& nodes = hierarchy.nodes;
    std::vector<bool> seen(nodes.size());
    auto visit = [&](auto&& self, uint32_t index, uint32_t lod) -> uint32_t {
        CAPTURE(lod, index);
        REQUIRE(index < nodes.size());
        REQUIRE_FALSE(seen[index]);
        seen[index] = true;
        const auto& node = nodes[index];
        if (node.IsLeaf())
        {
            const uint32_t part = node.groupPartIndex;
            REQUIRE(part < expected.size());
            REQUIRE(expected[part] != nullptr);
            CHECK(data.groupParts[part].lodLevel == lod);
            CHECK(std::bit_cast<Words>(node) == std::bit_cast<Words>(*expected[part]));
            expected[part] = nullptr;
            return 1;
        }

        CHECK(node.groupPartIndex == Node::kInvalidIndex);
        CHECK(node.clusterPageIndex == Node::kInvalidIndex);
        CHECK(node.requestPageBegin == Node::kInvalidIndex);
        CHECK(node.pageClusterOffset == 0);
        CHECK(node.numClusters == 0);
        CHECK(node.requestPageCount == 0);
        uint32_t count = 0, total = 0, smallest = UINT32_MAX, largest = 0;
        float maxError = 0;
        for (uint32_t child : node.childNodeIndices)
        {
            if (child == Node::kInvalidIndex)
                continue;
            REQUIRE(node.childNodeIndices[count] == child); // 有效槽连续
            ++count;
            REQUIRE(child < index); // 全局后序下标
            const uint32_t size = self(self, child, lod);
            total += size;
            smallest = std::min(smallest, size);
            largest = std::max(largest, size);
            const auto& c = nodes[child];
            maxError = std::max(maxError, c.maxParentLodError);
            double distanceSquared = 0;
            for (int axis = 0; axis < 3; ++axis)
            {
                const double a = node.boundsCenter[axis], b = c.boundsCenter[axis];
                CHECK(a - node.boundsExtent[axis] <= b - c.boundsExtent[axis]);
                CHECK(a + node.boundsExtent[axis] >= b + c.boundsExtent[axis]);
                const double d = double(node.lodSphereBounds[axis]) - c.lodSphereBounds[axis];
                distanceSquared += d * d;
            }
            const double distance = std::sqrt(distanceSquared);
            const double radius = c.lodSphereBounds[3];
            CHECK(double(node.lodSphereBounds[3]) - std::max(distance, radius) >= std::min(distance, radius));
        }
        CHECK(count >= 2);
        CHECK(count == std::min(total, Node::kMaxChildren));
        CHECK(largest - smallest <= 1);
        CHECK(node.maxParentLodError == maxError);
        return total;
    };
    for (uint32_t lod = 0; lod < data.lodCount; ++lod)
        CHECK(visit(visit, hierarchy.lodRoots[lod], lod) == leaves[lod].size());
    CHECK(std::find(seen.begin(), seen.end(), false) == seen.end());
    CHECK(std::all_of(expected.begin(), expected.end(), [](const Node* n) { return n == nullptr; }));
}

TEST_CASE("An empty meshlet set has no LOD roots or dummy nodes", "[meshlet][hierarchy]")
{
    MeshletHierarchy hierarchy;
    hierarchy.nodes.emplace_back();
    hierarchy.lodRoots.push_back(0);
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD({}, hierarchy));
    CHECK(hierarchy.nodes.empty());
    CHECK(hierarchy.lodRoots.empty());
}

TEST_CASE("Balanced four-way splits handle incomplete levels and coincident centers", "[meshlet][hierarchy]")
{
    MeshletHierarchy hierarchy;
    for (uint32_t n : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 15u, 16u, 17u, 31u, 63u, 64u, 65u, 257u})
    {
        CAPTURE(n);
        const auto data = PointGroups(std::vector<Point>(n, {1, -3, 8}));
        REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
        CheckHierarchy(data, hierarchy);
        REQUIRE(hierarchy.lodRoots[0] == hierarchy.nodes.size() - 1);
        CHECK(hierarchy.nodes.back().IsLeaf() == (n == 1));
        uint32_t expectedPart = 0;
        for (const Node& node : hierarchy.nodes)
            if (node.IsLeaf())
            {
                CHECK(node.groupPartIndex == expectedPart);
                ++expectedPart;
            }
    }
}

TEST_CASE("Each subtree selects its own spatial axis without moving page records", "[meshlet][hierarchy]")
{
    // 原顺序交错。整层在 Z 上跨度最大，每个 Z 分支又在 Y 上跨度最大。
    std::vector<Point> points;
    for (int y = 3; y >= 0; --y)
        for (int z = 3; z >= 0; --z)
            points.push_back({-2, float(y), 10.f * z});
    const auto data = PointGroups(points);
    MeshletHierarchy hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
    CheckHierarchy(data, hierarchy);
    REQUIRE(hierarchy.nodes.size() == 21);
    const Node& root = hierarchy.nodes.back();
    CHECK(std::to_array(root.boundsCenter) == Point{-2, 1.5f, 15});
    CHECK(std::to_array(root.boundsExtent) == Point{0, 1.5f, 15});
    std::vector<uint32_t> parts;
    for (const auto& node : hierarchy.nodes)
        if (node.IsLeaf())
            parts.push_back(node.groupPartIndex);
    CHECK(parts == std::vector<uint32_t>{15, 11, 7, 3, 14, 10, 6, 2, 13, 9, 5, 1, 12, 8, 4, 0});
}

TEST_CASE("Parent volumes include children after rounding to a float center", "[meshlet][hierarchy]")
{
    const auto data = PointGroups({{16777216, -1e-8f, 0}, {16777218, 1, 0}});
    MeshletHierarchy hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
    CheckHierarchy(data, hierarchy);
    const auto& root = hierarchy.nodes.back();
    CHECK(root.boundsExtent[0] == 2);
    CHECK(root.boundsExtent[1] > 0.5f);
    CHECK(root.lodSphereBounds[3] > 2);
}

TEST_CASE("A tiny child radius or center separation still expands the parent sphere", "[meshlet][hierarchy]")
{
    for (bool smallRadius : {false, true})
    {
        const float x = smallRadius ? 1.f : 1e-20f;
        const float r = smallRadius ? 1e-20f : 1.f;
        auto data = PointGroups({{-x, 0, 0}, {x, 0, 0}});
        for (uint32_t id = 0; id < 2; ++id)
        {
            data.groups[id].parentLodBounds.w = r;
            data.meshlets[id].parentBoundingSphere.w = r;
        }
        MeshletHierarchy hierarchy;
        REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
        CHECK(hierarchy.nodes.back().lodSphereBounds[3] == std::nextafter(1.f, 2.f));
        CheckHierarchy(data, hierarchy);
    }
}

TEST_CASE("Each simplified LOD has an independent root and survives a file round trip", "[meshlet][hierarchy]")
{
    constexpr uint32_t side = 65;
    std::vector<float> positions;
    std::vector<uint32_t> triangles;
    for (uint32_t y = 0; y < side; ++y)
    {
        for (uint32_t x = 0; x < side; ++x)
        {
            positions.insert(positions.end(), {float(x), float(y), float(x * x + y * y) / 128.f});
            if (x + 1 < side && y + 1 < side)
            {
                const uint32_t i = y * side + x;
                triangles.insert(triangles.end(), {i, i + 1, i + side + 1, i, i + side + 1, i + side});
            }
        }
    }

    MeshletBuilder builder;
    builder.SetGroupTargetSize(8);
    builder.SetTargetError(1.f);
    MeshletFileData data;
    REQUIRE(builder.Build(positions.data(), positions.size() / 3, triangles.data(), triangles.size(), data));
    REQUIRE(builder.BuildNextLOD(data));
    REQUIRE(builder.BuildNextLOD(data));
    REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(data.groupParts.size() > data.groups.size());
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));

    MeshletHierarchy built;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, built));
    CheckHierarchy(data, built);
    REQUIRE(built.lodRoots.size() == 3);
    for (uint32_t lod : {0u, 1u})
    {
        const auto& root = built.nodes.at(built.lodRoots[lod]);
        CHECK(std::isfinite(root.maxParentLodError));
        CHECK(root.maxParentLodError > 0);
    }
    CHECK(built.nodes.at(built.lodRoots.back()).maxParentLodError == std::numeric_limits<float>::infinity());

    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(data.groupParts == loaded.groupParts);
    CHECK(data.pages == loaded.pages);
    MeshletHierarchy rebuilt;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(loaded, rebuilt));
    CHECK(built.lodRoots == rebuilt.lodRoots);
    REQUIRE(built.nodes.size() == rebuilt.nodes.size());
    for (size_t i = 0; i < built.nodes.size(); ++i)
        CHECK(std::bit_cast<Words>(built.nodes[i]) == std::bit_cast<Words>(rebuilt.nodes[i]));
}

TEST_CASE("Invalid pages and unrepresentable parent spheres preserve the old trees", "[meshlet][hierarchy]")
{
    auto data = PointGroups({{0, 0, 0}});
    MeshletHierarchy hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
    const auto oldLeaf = std::bit_cast<Words>(hierarchy.nodes.at(0));
    SECTION("stale group parts") { data.groupParts.clear(); }
    SECTION("required sphere radius exceeds the float range")
    {
        const float m = std::numeric_limits<float>::max();
        data = PointGroups({{-m, -m, -m}, {m, m, m}});
    }
    CHECK_FALSE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
    CHECK(hierarchy.lodRoots == std::vector<uint32_t>{0});
    REQUIRE(hierarchy.nodes.size() == 1);
    CHECK(std::bit_cast<Words>(hierarchy.nodes[0]) == oldLeaf);
}
} // namespace
