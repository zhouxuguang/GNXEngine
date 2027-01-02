#include <catch2/catch_test_macros.hpp>

#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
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
    {
        for (const auto& leaf : level)
        {
            expected.at(leaf.groupPartIndex) = &leaf;
        }
    }

    const auto& nodes = hierarchy.nodes;
    std::vector<bool> seen(nodes.size());
    const bool combined = hierarchy.rootIndex != Node::kInvalidIndex;
    uint32_t nextLOD = 0;
    auto visit = [&](auto&& self, uint32_t index, uint32_t lod) -> uint32_t
    {
        CAPTURE(lod, index);
        REQUIRE(index < nodes.size());
        REQUIRE_FALSE(seen[index]);
        // 上层仍按 LOD 根数均分，层内允许不均匀的空间划分。依次进入 LOD0、1、…
        if (lod == data.lodCount && nextLOD < data.lodCount && index == hierarchy.lodRoots[nextLOD])
        {
            const uint32_t level = nextLOD++;
            const uint32_t count = self(self, index, level);
            CHECK(count == leaves[level].size());
            return 1;
        }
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
            {
                continue;
            }
            REQUIRE(node.childNodeIndices[count] == child); // 有效槽连续
            ++count;
            REQUIRE((combined ? child > index : child < index));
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
        if (lod == data.lodCount)
        {
            CHECK(largest - smallest <= 1);
        }
        CHECK(node.maxParentLodError == maxError);
        return total;
    };
    if (combined)
    {
        REQUIRE(hierarchy.rootIndex == 0);
        const uint32_t count = visit(visit, hierarchy.rootIndex, data.lodCount);
        CHECK(count == data.lodCount);
        CHECK(nextLOD == data.lodCount);
    }
    else
    {
        for (uint32_t lod = 0; lod < data.lodCount; ++lod)
        {
            CHECK(visit(visit, hierarchy.lodRoots[lod], lod) == leaves[lod].size());
        }
    }
    CHECK(std::find(seen.begin(), seen.end(), false) == seen.end());
    CHECK(std::all_of(expected.begin(), expected.end(), [](const Node* n) { return n == nullptr; }));
}

TEST_CASE("An empty meshlet set has no LOD roots or dummy nodes", "[meshlet][hierarchy]")
{
    MeshletHierarchy hierarchy;
    hierarchy.nodes.emplace_back();
    hierarchy.lodRoots.push_back(0);
    hierarchy.rootIndex = 0;
    SECTION("independent LOD trees") { REQUIRE(MeshletBuilder::BuildHierarchyByLOD({}, hierarchy)); }
    SECTION("combined tree") { REQUIRE(MeshletBuilder::BuildHierarchy({}, hierarchy)); }
    CHECK(hierarchy.nodes.empty());
    CHECK(hierarchy.lodRoots.empty());
    CHECK(hierarchy.rootIndex == Node::kInvalidIndex);
    CHECK(MeshletBuilder::PropagateHierarchyBounds(hierarchy));
}

TEST_CASE("Bottom-up propagation replaces old bounds and errors without rebuilding the tree", "[meshlet][hierarchy]")
{
    const auto data = PointGroups(std::vector<Point>(17, {0, 0, 0}));
    MeshletHierarchy tree;
    SECTION("child-first LOD tree") { REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, tree)); }
    SECTION("root-first combined tree") { REQUIRE(MeshletBuilder::BuildHierarchy(data, tree)); }
    const auto root = tree.lodRoots.at(0);
    REQUIRE(std::isinf(tree.nodes[root].maxParentLodError));
    Node* changed = nullptr;
    for (auto& node : tree.nodes)
    {
        if (!node.IsLeaf())
            continue;
        node.maxParentLodError = node.groupPartIndex == 16 ? 3.f : 0.f;
        if (node.groupPartIndex == 0)
            changed = &node;
    }
    REQUIRE(changed != nullptr);
    changed->clusterPageIndex = 0;
    changed->boundsCenter[0] = 8;
    changed->boundsExtent[0] = 2;
    changed->lodSphereBounds[0] = 10;
    changed->lodSphereBounds[3] = 5;
    changed->maxParentLodError = 9;

    const auto before = tree;
    const auto* storage = tree.nodes.data();
    REQUIRE(MeshletBuilder::PropagateHierarchyBounds(tree));
    REQUIRE(tree.nodes.data() == storage);
    CHECK(tree.rootIndex == before.rootIndex);
    CHECK(tree.lodRoots == before.lodRoots);
    for (size_t i = 0; i < tree.nodes.size(); ++i)
    {
        const auto& node = tree.nodes[i];
        CHECK(std::to_array(node.childNodeIndices) == std::to_array(before.nodes[i].childNodeIndices));
        if (node.IsLeaf())
            CHECK(std::bit_cast<Words>(node) == std::bit_cast<Words>(before.nodes[i]));
    }
    const auto& parent = tree.nodes[root];
    CHECK(parent.boundsCenter[0] == 5);
    CHECK(parent.boundsExtent[0] == 5);
    CHECK(std::to_array(parent.lodSphereBounds) == std::array<float, 4>{7.5f, 0, 0, 7.5f});
    CHECK(parent.maxParentLodError == 9);

    // 范围缩小后，最大误差来自另一条分支，不能继续累积旧父节点的值。
    changed->boundsCenter[0] = changed->lodSphereBounds[0] = 2;
    changed->boundsExtent[0] = changed->lodSphereBounds[3] = 1;
    changed->maxParentLodError = 0;
    REQUIRE(MeshletBuilder::PropagateHierarchyBounds(tree));
    REQUIRE(tree.nodes.data() == storage);
    CHECK(parent.boundsCenter[0] == 1.5f);
    CHECK(parent.boundsExtent[0] == 1.5f);
    CHECK(std::to_array(parent.lodSphereBounds) == std::array<float, 4>{1.5f, 0, 0, 1.5f});
    CHECK(parent.maxParentLodError == 3);
    CHECK(changed->HasResidentPage());
}

TEST_CASE("Failed propagation never publishes partially updated internal nodes", "[meshlet][hierarchy]")
{
    const auto data = PointGroups(std::vector<Point>(16, {0, 0, 0}));
    MeshletHierarchy tree;
    REQUIRE(MeshletBuilder::BuildHierarchy(data, tree));
    auto& root = tree.nodes.at(0);
    auto& leaf = tree.nodes.back();
    REQUIRE(leaf.IsLeaf());
    for (auto& node : tree.nodes)
        if (!node.IsLeaf())
            node.maxParentLodError = 42;
    SECTION("out of range") { root.childNodeIndices[0] = uint32_t(tree.nodes.size()); }
    SECTION("cycle") { root.childNodeIndices[0] = 0; }
    SECTION("missing middle child") { root.childNodeIndices[1] = Node::kInvalidIndex; }
    SECTION("duplicate child") { root.childNodeIndices[1] = root.childNodeIndices[0]; }
    SECTION("unreachable subtree") { root.childNodeIndices[3] = Node::kInvalidIndex; }
    SECTION("invalid extent") { leaf.boundsExtent[1] = -1; }
    SECTION("invalid sphere") { leaf.lodSphereBounds[3] = std::numeric_limits<float>::infinity(); }
    SECTION("invalid error") { leaf.maxParentLodError = std::numeric_limits<float>::quiet_NaN(); }
    SECTION("only the final root sphere overflows")
    {
        for (auto& node : tree.nodes)
        {
            if (!node.IsLeaf())
                continue;
            const float m = std::numeric_limits<float>::max();
            std::fill_n(node.lodSphereBounds, 3, node.groupPartIndex < 8 ? m : -m);
        }
    }
    const auto before = tree.nodes;
    CHECK_FALSE(MeshletBuilder::PropagateHierarchyBounds(tree));
    REQUIRE(before.size() == tree.nodes.size());
    for (size_t i = 0; i < before.size(); ++i)
        CHECK(std::bit_cast<Words>(tree.nodes[i]) == std::bit_cast<Words>(before[i]));
}

TEST_CASE("Equal Morton codes preserve slice order at incomplete levels", "[meshlet][hierarchy]")
{
    MeshletHierarchy hierarchy;
    for (uint32_t n : {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 15u, 16u, 17u, 31u, 63u, 64u, 65u, 257u})
    {
        CAPTURE(n);
        const auto data = PointGroups(std::vector<Point>(n, {1, -3, 8}));
        REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
        CHECK(hierarchy.rootIndex == Node::kInvalidIndex);
        CheckHierarchy(data, hierarchy);
        REQUIRE(hierarchy.lodRoots[0] == hierarchy.nodes.size() - 1);
        CHECK(hierarchy.nodes.back().IsLeaf() == (n == 1));
        uint32_t expectedPart = 0;
        for (const Node& node : hierarchy.nodes)
        {
            if (node.IsLeaf())
            {
                CHECK(node.groupPartIndex == expectedPart);
                ++expectedPart;
            }
        }

        // 单层总树复用原根，不加只有一个子节点的包装层。
        const size_t nodeCount = hierarchy.nodes.size();
        REQUIRE(MeshletBuilder::BuildHierarchy(data, hierarchy));
        REQUIRE(hierarchy.rootIndex == 0);
        CHECK(hierarchy.lodRoots == std::vector<uint32_t>{0});
        CHECK(hierarchy.nodes.size() == nodeCount);
        CheckHierarchy(data, hierarchy);
    }
}

MeshletFileData OnePartPerLevel(uint32_t count)
{
    // 每层只有一个切片。物理顺序从粗到细，几何中心左右交错，均与逻辑 LOD 顺序不同。
    std::vector<Point> points;
    for (uint32_t lod = count; lod-- > 0;)
        points.push_back({lod % 2 ? -float(lod) : float(lod), 0, 0});
    auto data = PointGroups(points);
    data.lodCount = count;
    data.lodMeshletCounts.assign(count, 1);
    data.lodMeshletOffsets.resize(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t lod = count - 1 - i;
        data.lodMeshletOffsets[lod] = i;
        auto& group = data.groups[i];
        auto& meshlet = data.meshlets[i];
        group.lodLevel = lod;
        group.parentLodBounds = meshlet.parentBoundingSphere = {0, 0, 0, float(lod + 1)};
        meshlet.lodError = float(lod);
        if (i > 0)
        {
            group.parents = {i - 1};
            group.parentLodError = meshlet.parentLodError = float(lod + 1);
            data.clusters[i - 1].generatedByGroup = i;
            data.clusters[i - 1].lodBounds = group.parentLodBounds;
        }
    }
    REQUIRE(MeshletBuilder::AllocatePages(data));
    return data;
}

TEST_CASE("The root BVH preserves logical LOD order and links every level exactly once", "[meshlet][hierarchy]")
{
    for (uint32_t count : {2u, 3u, 4u, 5u, 6u, 7u, 8u, 15u, 16u, 17u, 20u, 65u})
    {
        CAPTURE(count);
        auto data = OnePartPerLevel(count);
        auto& tree = data.hierarchy;
        REQUIRE(MeshletBuilder::BuildHierarchy(data, tree));
        REQUIRE(tree.rootIndex == 0);
        CheckHierarchy(data, tree);
        std::vector<uint8_t> bytes;
        REQUIRE(SerializeMeshletFile(data, bytes));
        MeshletFileData loaded;
        REQUIRE(DeserializeMeshletFile(bytes, loaded));
        CHECK(loaded.hierarchy.lodRoots == tree.lodRoots);
        CHECK(loaded.hierarchy.nodes == tree.nodes);
        const auto& root = tree.nodes.at(0);
        CHECK(root.maxParentLodError == std::numeric_limits<float>::infinity());
        CHECK(root.lodSphereBounds[3] == float(count));
        if (count <= Node::kMaxChildren)
        {
            CHECK(tree.nodes.size() == count + 1);
            for (uint32_t lod = 0; lod < count; ++lod)
                CHECK(root.childNodeIndices[lod] == tree.lodRoots[lod]);
        }
        if (count == 20)
            CHECK(tree.nodes.size() == 29); // 20 个原根 + 4 个两叉 + 4 个四叉 + 总根
    }
}

TEST_CASE("MPG3 refuses a damaged BVH on both write and read without changing outputs", "[meshlet][hierarchy]")
{
    auto data = OnePartPerLevel(9);
    auto& tree = data.hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchy(data, tree));
    std::vector<uint8_t> original;
    REQUIRE(SerializeMeshletFile(data, original));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(original, loaded));
    const size_t tailBytes = (2 + tree.lodRoots.size()) * sizeof(uint32_t) + tree.nodes.size() * sizeof(Node);
    REQUIRE(original.size() > tailBytes);
    auto& root = tree.nodes.at(0);
    auto& branch = tree.nodes.at(root.childNodeIndices[0]);
    auto& leaf = tree.nodes.at(tree.lodRoots[0]);
    REQUIRE(leaf.IsLeaf());
    REQUIRE(std::isfinite(branch.maxParentLodError));
    SECTION("missing tree") { tree = {}; }
    SECTION("wrong total root") { tree.rootIndex = 1; }
    SECTION("missing LOD root") { tree.lodRoots.pop_back(); }
    SECTION("out-of-range LOD root") { tree.lodRoots[0] = Node::kInvalidIndex; }
    SECTION("repeated LOD root") { tree.lodRoots[1] = tree.lodRoots[0]; }
    SECTION("wrong LOD order") { std::swap(tree.lodRoots[0], tree.lodRoots[1]); }
    SECTION("wrong LOD subtree") { std::swap(leaf, tree.nodes.at(tree.lodRoots[1])); }
    SECTION("out-of-range child") { root.childNodeIndices[0] = uint32_t(tree.nodes.size()); }
    SECTION("cycle") { branch.childNodeIndices[0] = 0; }
    SECTION("shared subtree") { root.childNodeIndices[2] = root.childNodeIndices[1]; }
    SECTION("missing child") { branch.childNodeIndices[1] = Node::kInvalidIndex; }
    SECTION("extra child") { branch.childNodeIndices[3] = tree.lodRoots[3]; }
    SECTION("unreachable node") { tree.nodes.push_back(tree.nodes.back()); }
    SECTION("internal part") { branch.groupPartIndex = 0; }
    SECTION("internal request") { branch.requestPageCount = 1; }
    SECTION("invalid part") { leaf.groupPartIndex = uint32_t(data.groupParts.size()); }
    SECTION("hidden child on a leaf") { leaf.childNodeIndices[3] = 0; }
    SECTION("physical GPU page on disk") { leaf.clusterPageIndex = 0; }
    SECTION("page offset") { ++leaf.pageClusterOffset; }
    SECTION("page range start") { ++leaf.requestPageBegin; }
    SECTION("page range count") { ++leaf.requestPageCount; }
    SECTION("cluster count") { ++leaf.numClusters; }
    SECTION("leaf bounds") { leaf.boundsCenter[2] = 1; }
    SECTION("leaf LOD sphere") { leaf.lodSphereBounds[3] = 0; }
    SECTION("leaf error") { leaf.maxParentLodError = 0; }
    SECTION("undersized AABB") { root.boundsExtent[0] = 0; }
    SECTION("undersized LOD sphere") { root.lodSphereBounds[3] = 0; }
    SECTION("non-finite sphere") { branch.lodSphereBounds[1] = std::numeric_limits<float>::quiet_NaN(); }
    SECTION("wrong finite maximum") { ++branch.maxParentLodError; }
    SECTION("lost infinite root error") { root.maxParentLodError = 0; }

    CHECK_FALSE(data.HasValidHierarchy());
    std::vector<uint8_t> out{42};
    CHECK_FALSE(SerializeMeshletFile(data, out));
    CHECK(out == std::vector<uint8_t>{42});

    // 绕开写入端校验，保留原始几何、簇组和页表，直接拼入同一份损坏的 BVH。
    std::vector<uint8_t> corrupt(original.begin(), original.end() - tailBytes);
    auto append = [&](const auto& value) {
        const size_t offset = corrupt.size();
        corrupt.resize(offset + sizeof(value));
        std::memcpy(corrupt.data() + offset, &value, sizeof(value));
    };
    append(tree.rootIndex);
    for (uint32_t index : tree.lodRoots)
        append(index);
    append(static_cast<uint32_t>(tree.nodes.size()));
    for (const auto& node : tree.nodes)
        append(node);
    CHECK_FALSE(DeserializeMeshletFile(corrupt, loaded));
    REQUIRE(SerializeMeshletFile(loaded, out));
    CHECK(out == original);
}

TEST_CASE("MPG3 preserves the stored leaf order and requires each part exactly once", "[meshlet][hierarchy]")
{
    auto data = PointGroups(std::vector<Point>(4, {0, 0, 0}));
    auto& tree = data.hierarchy;
    std::vector<uint8_t> bytes{42};
    CHECK_FALSE(SerializeMeshletFile(data, bytes));
    CHECK(bytes == std::vector<uint8_t>{42});
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, tree));
    CHECK_FALSE(SerializeMeshletFile(data, bytes));
    REQUIRE(MeshletBuilder::BuildHierarchy(data, tree));
    // 几何和误差完全相同，交换叶节点仍然有效。加载时重建会丢失交换后的切片顺序。
    std::swap(tree.nodes.at(1), tree.nodes.at(2));
    REQUIRE(SerializeMeshletFile(data, bytes));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.hierarchy.nodes == tree.nodes);

    const auto original = bytes;
    tree.nodes[1] = tree.nodes[2];
    CHECK_FALSE(data.HasValidHierarchy());
    CHECK_FALSE(SerializeMeshletFile(data, bytes));
    REQUIRE(bytes == original);
    const auto countOffset = bytes.size() - tree.nodes.size() * sizeof(Node) - sizeof(uint32_t);
    SECTION("duplicate and omitted slice")
    {
        std::memcpy(bytes.data() + countOffset + sizeof(uint32_t), tree.nodes.data(), tree.nodes.size() * sizeof(Node));
    }
    SECTION("missing BVH payload") { bytes.resize(countOffset - 2 * sizeof(uint32_t)); }
    SECTION("zero node count") { std::fill_n(bytes.begin() + countOffset, sizeof(uint32_t), 0); }
    SECTION("oversized node count") { std::fill_n(bytes.begin() + countOffset, sizeof(uint32_t), 255); }
    CHECK_FALSE(DeserializeMeshletFile(bytes, loaded));
    REQUIRE(loaded.HasValidHierarchy());
}

TEST_CASE("Sorting and repaging invalidate the saved BVH only on success", "[meshlet][hierarchy]")
{
    auto data = OnePartPerLevel(5);
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    const auto before = data.hierarchy;
    data.clusters[0].memberOfGroup = kInvalidMeshletGroup;
    CHECK_FALSE(MeshletBuilder::SortMeshletsForPaging(data));
    CHECK_FALSE(MeshletBuilder::AllocatePages(data));
    CHECK(data.hierarchy.nodes == before.nodes);
    CHECK(data.hierarchy.lodRoots == before.lodRoots);
    CHECK(data.hierarchy.rootIndex == before.rootIndex);
    data.clusters[0].memberOfGroup = 0;
    SECTION("reorder") { REQUIRE(MeshletBuilder::SortMeshletsForPaging(data)); }
    SECTION("reallocate") { REQUIRE(MeshletBuilder::AllocatePages(data)); }
    CHECK(data.hierarchy.nodes.empty());
    CHECK(data.hierarchy.lodRoots.empty());
    CHECK(data.hierarchy.rootIndex == Node::kInvalidIndex);
}

TEST_CASE("Morton keys preserve low coordinate bits without reordering page records", "[meshlet][hierarchy]")
{
    // 靠近原点的三个点在 10 位量化下同码。20 位量化下，Y 的同位权重低于 X。
    constexpr float delta = 1.f / 32768.f;
    const auto data = PointGroups({{1, 1, 0}, {delta, 0, 0}, {0, delta, 0}, {0, 0, 0}});
    MeshletHierarchy hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
    CheckHierarchy(data, hierarchy);
    REQUIRE(hierarchy.nodes.size() == 5);
    for (uint32_t i = 0; i < 4; ++i)
    {
        CHECK(hierarchy.nodes[i].groupPartIndex == 3 - i);
        CHECK(data.groupParts[i].firstMeshlet == i);
    }
}

TEST_CASE("MPG3 accepts unequal Morton subtrees and checks their actual child links", "[meshlet][hierarchy]")
{
    // 六片不触发七叶重构。按最高不同位分裂再展开到四叉，前三片聚在同一分支。
    auto data = PointGroups({{1000, 0, 0}, {2, 0, 0}, {100, 0, 0}, {1, 0, 0}, {400, 0, 0}, {0, 0, 0}});
    auto& tree = data.hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchy(data, tree));
    CheckHierarchy(data, tree);
    REQUIRE(tree.nodes.size() == 8);
    const auto& root = tree.nodes.at(0);
    auto& branch = tree.nodes.at(root.childNodeIndices[0]);
    REQUIRE_FALSE(branch.IsLeaf());
    CHECK(branch.boundsCenter[0] == 1);
    CHECK(branch.boundsExtent[0] == 1);
    CHECK(tree.nodes.at(root.childNodeIndices[1]).groupPartIndex == 2);
    CHECK(tree.nodes.at(root.childNodeIndices[2]).groupPartIndex == 4);
    CHECK(tree.nodes.at(root.childNodeIndices[3]).groupPartIndex == 0);

    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.hierarchy.nodes == tree.nodes);

    SECTION("unary branch")
    {
        branch.childNodeIndices[1] = branch.childNodeIndices[2] = Node::kInvalidIndex;
    }
    SECTION("gap")
    {
        branch.childNodeIndices[1] = Node::kInvalidIndex;
    }
    SECTION("repeated child")
    {
        branch.childNodeIndices[1] = branch.childNodeIndices[0];
    }
    CHECK_FALSE(data.HasValidHierarchy());
}

TEST_CASE("SAH treelet optimization regroups neighbors across a Morton split", "[meshlet][hierarchy]")
{
    // X = 50 将 2、3 分到不同的初始子树。枚举七叶的 10395 种拓扑，唯一最优解的
    // 内部表面积之和为 26262，展开为四叉后是三对近邻和一个独立切片。
    const auto data = PointGroups({{0, 0, 0}, {1, 1, 0}, {49, 25, 0}, {51, 26, 0},
                                   {98, 99, 0}, {100, 100, 0}, {10, 80, 0}});
    MeshletHierarchy tree;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(data, tree));
    CheckHierarchy(data, tree);
    std::vector<uint32_t> masks;
    for (uint32_t child : tree.nodes.at(tree.lodRoots.at(0)).childNodeIndices)
    {
        const auto& node = tree.nodes.at(child);
        if (node.IsLeaf())
        {
            masks.push_back(1u << node.groupPartIndex);
            continue;
        }
        uint32_t mask = 0;
        for (uint32_t id : node.childNodeIndices)
        {
            if (id != Node::kInvalidIndex)
            {
                const auto& leaf = tree.nodes.at(id);
                REQUIRE(leaf.IsLeaf());
                mask |= 1u << leaf.groupPartIndex;
            }
        }
        masks.push_back(mask);
    }
    std::sort(masks.begin(), masks.end());
    CHECK(masks == std::vector<uint32_t>{0b0000011, 0b0001100, 0b0110000, 0b1000000});
}

TEST_CASE("Large LOD rebuilds are deterministic with repeated Morton keys", "[meshlet][hierarchy]")
{
    std::vector<Point> points;
    for (uint32_t i = 0; i < 2048; ++i)
    {
        const uint32_t cell = (i * 413) % 1024;
        points.push_back({float(cell % 32), float(cell / 32), float(cell % 7)});
    }
    auto data = PointGroups(points);
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    REQUIRE(data.HasValidHierarchy());
    const auto first = data.hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    CHECK(data.hierarchy.lodRoots == first.lodRoots);
    CHECK(data.hierarchy.nodes == first.nodes);
}

TEST_CASE("MPG3 bounds the depth of a skewed single-LOD tree", "[meshlet][hierarchy]")
{
    constexpr uint32_t count = 128;
    auto data = PointGroups(std::vector<Point>(count, {0, 0, 0}));
    MeshletBuilder::HierarchyLeavesByLOD leaves;
    REQUIRE(MeshletBuilder::BuildHierarchyLeaves(data, leaves));

    // 这条链的每条边都向前，所有切片恰好出现一次，且包围体正确。只有深度异常。
    auto& tree = data.hierarchy;
    tree.rootIndex = 0;
    tree.lodRoots = {0};
    tree.nodes.resize(count - 1);
    tree.nodes.insert(tree.nodes.end(), leaves[0].begin(), leaves[0].end());
    for (uint32_t i = 0; i + 1 < count; ++i)
    {
        tree.nodes[i].childNodeIndices[0] = i + 1;
        tree.nodes[i].childNodeIndices[1] = count + i;
    }
    REQUIRE(MeshletBuilder::PropagateHierarchyBounds(tree));
    CHECK_FALSE(data.HasValidHierarchy());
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

TEST_CASE("AABB propagation preserves tiny extents and center offsets", "[meshlet][hierarchy]")
{
    constexpr float tiny = 1e-20f;
    const auto data = PointGroups({{1, -1, -tiny}, {1, 1, tiny}});
    MeshletHierarchy tree;
    REQUIRE(MeshletBuilder::BuildHierarchy(data, tree));
    for (auto& node : tree.nodes)
    {
        if (!node.IsLeaf())
            continue;
        node.boundsExtent[0] = tiny; // 两个端点在 double 中都会舍入到 1
        node.boundsExtent[1] = tiny;
        node.boundsExtent[2] = 1;
    }
    REQUIRE(MeshletBuilder::PropagateHierarchyBounds(tree));
    const auto& root = tree.nodes.at(0);
    const float outward = std::nextafter(1.f, 2.f);
    CHECK(std::to_array(root.boundsCenter) == Point{1, 0, 0});
    CHECK(std::to_array(root.boundsExtent) == Point{tiny, outward, outward});
    const auto first = std::bit_cast<Words>(root);
    REQUIRE(MeshletBuilder::PropagateHierarchyBounds(tree));
    CHECK(std::bit_cast<Words>(root) == first);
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

    auto& combined = data.hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchy(data, combined));
    REQUIRE(combined.rootIndex == 0);
    REQUIRE(combined.nodes.size() == built.nodes.size() + 1);
    CheckHierarchy(data, combined);
    for (uint32_t lod = 0; lod < data.lodCount; ++lod)
        CHECK(combined.nodes[0].childNodeIndices[lod] == combined.lodRoots[lod]);

    REQUIRE(data.HasValidHierarchy());
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));

    // 清除各层内部节点和总树分支的派生值，仅凭叶节点恢复，和文件读回后重新建树逐字对照。
    for (auto* tree : {&built, &combined})
    {
        for (auto& node : tree->nodes)
        {
            if (node.IsLeaf())
                continue;
            std::fill_n(node.boundsCenter, 3, 0.f);
            std::fill_n(node.boundsExtent, 3, 0.f);
            std::fill_n(node.lodSphereBounds, 4, 0.f);
            node.maxParentLodError = std::numeric_limits<float>::quiet_NaN();
        }
        REQUIRE(MeshletBuilder::PropagateHierarchyBounds(*tree));
    }

    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(data.groupParts == loaded.groupParts);
    CHECK(data.pages == loaded.pages);
    CheckHierarchy(loaded, loaded.hierarchy);
    CHECK(loaded.hierarchy.rootIndex == combined.rootIndex);
    CHECK(loaded.hierarchy.lodRoots == combined.lodRoots);
    CHECK(loaded.hierarchy.nodes == combined.nodes);
    std::vector<uint8_t> roundTrip;
    REQUIRE(SerializeMeshletFile(loaded, roundTrip));
    CHECK(roundTrip == bytes);
    MeshletHierarchy rebuilt;
    REQUIRE(MeshletBuilder::BuildHierarchyByLOD(loaded, rebuilt));
    CHECK(built.lodRoots == rebuilt.lodRoots);
    REQUIRE(built.nodes.size() == rebuilt.nodes.size());
    for (size_t i = 0; i < built.nodes.size(); ++i)
        CHECK(std::bit_cast<Words>(built.nodes[i]) == std::bit_cast<Words>(rebuilt.nodes[i]));
    REQUIRE(MeshletBuilder::BuildHierarchy(loaded, rebuilt));
    CHECK(combined.rootIndex == rebuilt.rootIndex);
    CHECK(combined.lodRoots == rebuilt.lodRoots);
    REQUIRE(combined.nodes.size() == rebuilt.nodes.size());
    for (size_t i = 0; i < combined.nodes.size(); ++i)
        CHECK(std::bit_cast<Words>(combined.nodes[i]) == std::bit_cast<Words>(rebuilt.nodes[i]));
}

TEST_CASE("Invalid pages and unrepresentable parent spheres preserve the old trees", "[meshlet][hierarchy]")
{
    auto data = PointGroups({{0, 0, 0}});
    MeshletHierarchy hierarchy;
    REQUIRE(MeshletBuilder::BuildHierarchy(data, hierarchy));
    const auto oldLeaf = std::bit_cast<Words>(hierarchy.nodes.at(0));
    SECTION("stale group parts") { data.groupParts.clear(); }
    SECTION("required sphere radius exceeds the float range")
    {
        const float m = std::numeric_limits<float>::max();
        data = PointGroups({{-m, -m, -m}, {m, m, m}});
    }
    CHECK_FALSE(MeshletBuilder::BuildHierarchyByLOD(data, hierarchy));
    CHECK_FALSE(MeshletBuilder::BuildHierarchy(data, hierarchy));
    CHECK(hierarchy.rootIndex == 0);
    CHECK(hierarchy.lodRoots == std::vector<uint32_t>{0});
    REQUIRE(hierarchy.nodes.size() == 1);
    CHECK(std::bit_cast<Words>(hierarchy.nodes[0]) == oldLeaf);
}
} // namespace
