#include <catch2/catch_test_macros.hpp>

#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"
#include "Runtime/RenderSystem/include/meshlet/MeshLetFile.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>

namespace
{
using namespace RenderSystem;

struct Geometry
{
    std::vector<float> positions;
    std::vector<uint32_t> indices;
    std::vector<float> attributes;

    void Build(MeshletBuilder& builder, MeshletFileData& data) const
    {
        REQUIRE(builder.Build(positions.data(), positions.size() / 3, indices.data(), indices.size(), data, attributes));
    }
};

Geometry Grid(uint32_t side, float scale = 1.f)
{
    Geometry mesh;
    for (uint32_t y = 0; y < side; ++y)
    {
        for (uint32_t x = 0; x < side; ++x)
        {
            const float z = float(x * x + y * y) / 128.f + float(x * y % 5) / 32.f;
            mesh.positions.insert(mesh.positions.end(), {x * scale, y * scale, z * scale});
            mesh.attributes.insert(mesh.attributes.end(), {float(x), float(y)});
            if (x + 1 < side && y + 1 < side)
            {
                const uint32_t v = y * side + x;
                mesh.indices.insert(mesh.indices.end(), {v, v + 1, v + side + 1, v, v + side + 1, v + side});
            }
        }
    }
    return mesh;
}

std::vector<uint32_t> Decode(const MeshletFileData& data, uint32_t id)
{
    const Meshlet& m = data.meshlets.at(id);
    std::vector<uint32_t> indices;
    for (uint32_t i = 0; i < m.triangleCount; ++i)
    {
        const uint32_t packed = data.meshletTriangles.at(m.triangleOffset + i);
        for (uint32_t shift : {0u, 8u, 16u})
        {
            const uint32_t local = (packed >> shift) & 255;
            REQUIRE(local < m.vertexCount);
            indices.push_back(data.meshletVertices.at(m.vertexOffset + local));
        }
    }
    return indices;
}

// 用每个簇真实的有向三角形序列标识它。即使两个组大小相等，也能发现重排时连错的边。
using GroupSignature = std::array<std::vector<std::vector<uint32_t>>, 2>;
auto Signatures(const MeshletFileData& data)
{
    std::vector<std::pair<uint32_t, GroupSignature>> result;
    for (const MeshletGroup& group : data.groups)
    {
        GroupSignature signature;
        for (uint32_t id : group.children)
            signature[0].push_back(Decode(data, id));
        for (uint32_t id : group.parents)
            signature[1].push_back(Decode(data, id));
        for (auto& list : signature)
            std::sort(list.begin(), list.end());
        result.emplace_back(group.lodLevel, std::move(signature));
    }
    std::sort(result.begin(), result.end());
    return result;
}

bool Equal(const mathutil::Vector4f& a, const mathutil::Vector4f& b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

std::vector<uint8_t> Save(MeshletFileData& data)
{
    REQUIRE(MeshletBuilder::SortMeshletsForPaging(data));
    REQUIRE(MeshletBuilder::AllocatePages(data));
    REQUIRE(MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    std::vector<uint8_t> bytes;
    REQUIRE(SerializeMeshletFile(data, bytes));
    return bytes;
}

TEST_CASE("A single leaf has its own geometry bounds, attributes and terminal group", "[meshlet][clusters]")
{
    Geometry mesh{{-3, 1, 5, 1, 7, 0, 4, -2, -1}, {0, 1, 2}, {1, 0, 0, 1, 1, 1}};
    MeshletBuilder builder;
    MeshletFileData data;
    mesh.Build(builder, data);
    REQUIRE(data.HasValidClusterHierarchy());
    REQUIRE(data.clusters.size() == 1);
    REQUIRE(data.groups.size() == 1);
    const auto& c = data.clusters.front();
    CHECK(c.memberOfGroup == 0);
    CHECK(c.generatedByGroup == kInvalidMeshletGroup);
    CHECK(c.bounds == MeshletBounds{{-3, -2, -1}, {4, 7, 5}});
    CHECK(Equal(c.lodBounds, data.meshlets.front().boundingSphere));
    const MeshletGroup& group = data.groups.front();
    CHECK(group.lodLevel == 0);
    CHECK(group.children == std::vector<uint32_t>{0});
    CHECK(group.parents.empty());
    CHECK(group.bounds == c.bounds);
    CHECK(Equal(group.parentLodBounds, c.lodBounds));
    CHECK(data.meshlets.front().lodError == 0);
    CHECK(group.parentLodError == std::numeric_limits<float>::infinity());
    CHECK(data.meshlets.front().parentLodError == group.parentLodError);
    REQUIRE(builder.BuildToSingleMeshlet(data));
    CHECK(data.lodCount == 1);
    CHECK_FALSE(builder.BuildNextLOD(data));
    const auto bytes = Save(data);
    CHECK(data.pages.at(0).usedBytes == 64 + 3 * (12 + 8) + 4);
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.vertexAttributeCount == 2);
    CHECK(loaded.vertexAttributes == mesh.attributes);
    CHECK(loaded.HasValidClusterHierarchy());
    CHECK(Save(loaded) == bytes);
}

TEST_CASE("Meshlet capacity is 64 vertices and 124 triangles, including local index 63", "[meshlet][clusters]")
{
    // A closed bipyramid uses exactly 62 ring vertices, two tips and 124 faces.
    Geometry mesh{{0, 0, 1, 0, 0, -1}};
    for (uint32_t i = 0; i < 62; ++i)
    {
        const float angle = float(i) * 6.2831853f / 62;
        mesh.positions.insert(mesh.positions.end(), {std::cos(angle), std::sin(angle), 0});
        const uint32_t a = 2 + i, b = 2 + (i + 1) % 62;
        mesh.indices.insert(mesh.indices.end(), {0, a, b, 1, b, a});
    }
    MeshletBuilder builder;
    CHECK(builder.GetMaxVertices() == 64);
    CHECK(builder.GetMaxTriangles() == 124);
    CHECK(builder.GetGroupTargetSize() == 32);
    builder.SetMaxVertices(300);
    builder.SetMaxTriangles(150);
    builder.SetGroupTargetSize(120);
    CHECK(builder.GetMaxVertices() == 64);
    CHECK(builder.GetMaxTriangles() == 124);
    CHECK(builder.GetGroupTargetSize() == 32);

    SECTION("both limits are inclusive") {}
    SECTION("one vertex too many")
    {
        mesh.positions.insert(mesh.positions.end(), {0, 0, -2});
        mesh.indices.back() = 64;
    }
    SECTION("one triangle too many")
    {
        mesh.indices.insert(mesh.indices.end(), {0, 2, 3});
    }
    SECTION("smaller experimental budgets")
    {
        builder.SetMaxVertices(15);
        builder.SetMaxTriangles(7);
    }

    MeshletFileData data;
    mesh.Build(builder, data);
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(Save(data), loaded));
    if (mesh.positions.size() == 64 * 3 && mesh.indices.size() == 124 * 3 && builder.GetMaxVertices() == 64)
    {
        REQUIRE(loaded.meshlets.size() == 1);
        CHECK(loaded.meshlets[0].vertexCount == 64);
        CHECK(loaded.meshlets[0].triangleCount == 124);
        CHECK(loaded.pages.at(0).usedBytes == 1328);
    }
    else
        REQUIRE(loaded.meshlets.size() > 1);

    auto triangles = [](const std::vector<uint32_t>& input) {
        std::vector<std::array<uint32_t, 3>> faces;
        for (size_t i = 0; i < input.size(); i += 3)
            faces.push_back({input[i], input[i + 1], input[i + 2]});
        std::sort(faces.begin(), faces.end());
        return faces;
    };
    std::vector<uint32_t> decoded;
    for (uint32_t i = 0; i < loaded.meshlets.size(); ++i)
    {
        CHECK(loaded.meshlets[i].vertexCount <= builder.GetMaxVertices());
        CHECK(loaded.meshlets[i].triangleCount <= builder.GetMaxTriangles());
        const auto local = Decode(loaded, i);
        decoded.insert(decoded.end(), local.begin(), local.end());
    }
    CHECK(triangles(decoded) == triangles(mesh.indices));
}

TEST_CASE("LOD generation continues past a single page-sized group to one meshlet", "[meshlet][clusters]")
{
    // 88 个开放边界顶点超过单簇上限，但整层已在一个组内，无需锁住组间边界。
    MeshletBuilder builder;
    MeshletFileData data;
    Grid(23).Build(builder, data);
    REQUIRE(data.groups.size() == 1);
    REQUIRE(data.lodMeshletCounts.back() > 1);
    const auto fineCount = data.lodMeshletCounts.front();

    REQUIRE(builder.BuildToSingleMeshlet(data));
    REQUIRE(data.lodMeshletCounts.back() == 1);
    CHECK(data.lodMeshletCounts.front() == fineCount);
    CHECK(data.lodMeshletCounts[data.lodCount - 2] > 1);
    CHECK(data.HasValidClusterHierarchy());
    const uint32_t levels = data.lodCount;
    REQUIRE(builder.BuildToSingleMeshlet(data));
    CHECK(data.lodCount == levels);

    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(Save(data), loaded));
    REQUIRE(loaded.RootPagesCoverCoarsestLOD());
    REQUIRE(loaded.lodMeshletCounts.back() == 1);
    CHECK(loaded.lodMeshletOffsets.back() == 0);
    CHECK(loaded.groups.front().children == std::vector<uint32_t>{0});
    CHECK(loaded.groups.front().parents.empty());
    CHECK(std::isinf(loaded.meshlets.front().parentLodError));
    const auto& root = loaded.hierarchy.nodes.at(loaded.hierarchy.lodRoots.back());
    CHECK(root.IsLeaf());
    CHECK(root.numClusters == 1);
}

TEST_CASE("The LOD limit does not turn a partial chain into a successful single root", "[meshlet][clusters]")
{
    MeshletBuilder builder;
    MeshletFileData data;
    Grid(23).Build(builder, data);
    const int defaultLimit = builder.GetMaxLodLevels();
    builder.SetMaxLodLevels(2);
    CHECK_FALSE(builder.BuildToSingleMeshlet(data));
    CHECK(data.lodCount == 2);
    CHECK(data.lodMeshletCounts.back() > 1);
    CHECK(data.HasValidClusterHierarchy());
    builder.SetMaxLodLevels(defaultLimit);
    REQUIRE(builder.BuildToSingleMeshlet(data));
    CHECK(data.lodMeshletCounts.back() == 1);
}

TEST_CASE("A stalled open surface keeps both copies of its shared seam", "[meshlet][clusters]")
{
    // 两条窄带各占一簇，所有顶点都是边界。接缝 y=1 的位置相同，索引和 UV 不同。
    Geometry strips;
    constexpr uint32_t width = 32;
    for (uint32_t strip = 0; strip < 2; ++strip)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            const auto v = static_cast<uint32_t>(strips.positions.size() / 3);
            strips.positions.insert(strips.positions.end(), {float(x), float(strip), 0, float(x), float(strip + 1), 0});
            strips.attributes.insert(strips.attributes.end(), {float(x), 0, float(x), 1});
            if (x + 1 < width)
            {
                strips.indices.insert(strips.indices.end(), {v, v + 2, v + 1, v + 1, v + 2, v + 3});
            }
        }
    }
    MeshletBuilder builder;
    builder.SetGroupTargetSize(1);
    MeshletFileData data;
    strips.Build(builder, data);
    REQUIRE(data.groups.size() == 2);
    CHECK_FALSE(builder.BuildNextLOD(data));
    builder.SetGroupTargetSize(kMeshletMaxGroupSize);
    REQUIRE(builder.BuildToSingleMeshlet(data));
    REQUIRE(data.lodMeshletCounts.back() == 1);
    REQUIRE(data.lodCount >= 3);
    const auto begin = data.meshletVertices.begin() + data.meshlets[data.lodMeshletOffsets[1]].vertexOffset;
    const auto end = data.meshletVertices.begin() + data.meshlets[data.lodMeshletOffsets[2]].vertexOffset;
    for (uint32_t x = 0; x < width; ++x)
    {
        CHECK(std::find(begin, end, 2 * x + 1) != end);
        CHECK(std::find(begin, end, 2 * (width + x)) != end);
    }
}

TEST_CASE("An irreducible group cannot produce an empty or duplicate LOD", "[meshlet][clusters]")
{
    MeshletBuilder builder;
    builder.SetMaxTriangles(1);
    builder.SetGroupTargetSize(1);
    MeshletFileData data;
    Grid(2).Build(builder, data);
    REQUIRE(data.groups.size() == 2);
    const auto before = Signatures(data);
    CHECK_FALSE(builder.BuildToSingleMeshlet(data));
    CHECK(data.lodCount == 1);
    CHECK(Signatures(data) == before);
    CHECK(data.HasValidClusterHierarchy());
}

TEST_CASE("Disconnected clusters are grouped without exceeding the hard cap", "[meshlet][clusters]")
{
    for (uint32_t n : {32u, 33u, 65u})
    {
        Geometry mesh;
        for (uint32_t i = 0; i < n; ++i)
        {
            const float x = 2.f * i;
            mesh.positions.insert(mesh.positions.end(), {x, 0, 0, x + 1, 0, 0, x, 1, 0});
            mesh.indices.insert(mesh.indices.end(), {3 * i, 3 * i + 1, 3 * i + 2});
        }
        MeshletBuilder builder;
        builder.SetMaxTriangles(1);
        MeshletFileData data;
        mesh.Build(builder, data);
        REQUIRE(data.meshlets.size() == n);
        REQUIRE(data.groups.size() == (n + 31) / 32);
        for (const auto& group : data.groups)
        {
            CHECK(group.children.size() <= 32);
            CHECK_FALSE(group.children.empty());
            CHECK(group.parents.empty());
        }
        const auto before = Signatures(data);
        CHECK_FALSE(builder.BuildNextLOD(data));
        CHECK(data.HasValidClusterHierarchy());
        CHECK(Signatures(data) == before);
        CHECK(data.lodCount == 1);
        REQUIRE(builder.BuildToSingleMeshlet(data));
        CHECK(data.lodMeshletCounts.back() == 1);
    }
}

TEST_CASE("Generation links survive repartitioning, Morton sorting and MPG3", "[meshlet][clusters]")
{
    MeshletBuilder builder;
    builder.SetMaxTriangles(32);
    builder.SetGroupTargetSize(12);
    builder.SetTargetError(1.f);
    MeshletFileData data;
    const auto mesh = Grid(33);
    mesh.Build(builder, data);
    const size_t initialGroups = data.groups.size();
    REQUIRE(initialGroups > 1);
    // 强制同一批父簇进入不同的新组，防止将生成组号误当作成员组号。
    builder.SetGroupTargetSize(1);
    REQUIRE(builder.BuildNextLOD(data));
    builder.SetGroupTargetSize(8);
    REQUIRE(builder.BuildNextLOD(data));
    REQUIRE(data.HasValidClusterHierarchy());
    bool split = false, differentSphere = false;
    for (uint32_t g = 0; g < data.groups.size(); ++g)
    {
        const auto& group = data.groups[g];
        REQUIRE(group.children.size() <= 32);
        CHECK(group.parents.empty() == (group.lodLevel == 2));
        CHECK(std::isinf(group.parentLodError) == group.parents.empty());
        MeshletBounds box;
        for (uint32_t child : group.children)
        {
            const auto& m = data.meshlets.at(child);
            const auto& cluster = data.clusters.at(child);
            CHECK(m.triangleCount <= 32);
            CHECK(cluster.memberOfGroup == g);
            CHECK(m.lodError <= group.parentLodError);
            CHECK(std::isfinite(m.lodError));
            CHECK(m.parentLodError == group.parentLodError);
            CHECK(Equal(m.parentBoundingSphere, group.parentLodBounds));
            box.Include(cluster.bounds);
        }
        CHECK(box == group.bounds);
        for (uint32_t parent : group.parents)
        {
            const auto& c = data.clusters.at(parent);
            const auto& m = data.meshlets.at(parent);
            CHECK(c.generatedByGroup == g);
            CHECK(c.memberOfGroup != g);
            CHECK(m.lodError == group.parentLodError);
            CHECK(Equal(c.lodBounds, group.parentLodBounds));
            if (c.memberOfGroup != data.clusters.at(group.parents.front()).memberOfGroup)
                split = true;
            if (!Equal(c.lodBounds, m.boundingSphere))
                differentSphere = true;
        }
    }
    CHECK(split);
    CHECK(differentSphere);

    const auto before = Signatures(data);
    const auto bytes = Save(data);
    CHECK(data.HasValidClusterHierarchy());
    CHECK(data.groups.front().lodLevel == 2);
    CHECK(Signatures(data) == before);
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(bytes, loaded));
    CHECK(loaded.vertexAttributes == mesh.attributes);
    CHECK(Signatures(loaded) == before);
    for (const auto& part : loaded.groupParts)
    {
        const auto& group = loaded.groups.at(part.groupIndex);
        REQUIRE(group.lodLevel == part.lodLevel);
        for (uint32_t i = 0; i < part.meshletCount; ++i)
            CHECK(loaded.clusters.at(part.firstMeshlet + i).memberOfGroup == part.groupIndex);
    }
    CHECK(Save(loaded) == bytes);
}

TEST_CASE("Each path through a serialized DAG crosses exactly one LOD cut, including equal errors", "[meshlet][clusters]")
{
    MeshletBuilder builder;
    builder.SetMaxTriangles(24);
    builder.SetGroupTargetSize(7);
    builder.SetTargetError(1.f);
    MeshletFileData data;
    Grid(33).Build(builder, data);
    for (int i = 0; i < 3; ++i)
        REQUIRE(builder.BuildNextLOD(data));
    MeshletFileData loaded;
    REQUIRE(DeserializeMeshletFile(Save(data), loaded));

    std::vector<float> thresholds{0.f, std::numeric_limits<float>::max()};
    for (const auto& g : loaded.groups)
        if (!g.parents.empty())
            thresholds.push_back(g.parentLodError);
    for (float threshold : thresholds)
    {
        // 粗层在前。对各父簇路径向下传递最少、最多命中次数，无需枚举整张 DAG。
        std::vector<uint32_t> low(loaded.meshlets.size()), high(loaded.meshlets.size());
        for (const auto& group : loaded.groups)
        {
            uint32_t minHits = group.parents.empty() ? 0 : UINT32_MAX;
            uint32_t maxHits = 0;
            for (uint32_t parent : group.parents)
            {
                minHits = std::min(minHits, low.at(parent));
                maxHits = std::max(maxHits, high.at(parent));
            }
            for (uint32_t child : group.children)
            {
                const auto& m = loaded.meshlets.at(child);
                const bool selected = m.lodError <= threshold && threshold < m.parentLodError;
                low[child] = minHits + selected;
                high[child] = maxHits + selected;
            }
        }
        const uint32_t firstLeaf = loaded.lodMeshletOffsets[0];
        CHECK(*std::min_element(low.begin() + firstLeaf, low.end()) == 1);
        CHECK(*std::max_element(high.begin() + firstLeaf, high.end()) == 1);
    }
}

TEST_CASE("LOD errors use object space and are inherited monotonically", "[meshlet][clusters]")
{
    auto build = [](float scale) {
        MeshletFileData data;
        MeshletBuilder builder;
        builder.SetTargetError(1.f);
        Grid(33, scale).Build(builder, data);
        REQUIRE(data.groups.size() == 1);
        REQUIRE(builder.BuildNextLOD(data));
        REQUIRE(data.groups[0].parentLodError > 0);
        REQUIRE(builder.BuildNextLOD(data));
        REQUIRE(data.HasValidClusterHierarchy());
        return data;
    };
    const auto original = build(1.f);
    const auto scaled = build(8.f);
    REQUIRE(original.groups.size() == scaled.groups.size());
    for (size_t i = 0; i < original.groups.size(); ++i)
    {
        if (!original.groups[i].parents.empty())
        {
            const float expected = original.groups[i].parentLodError * 8;
            CHECK(std::abs(scaled.groups[i].parentLodError - expected) < expected * 1.e-5f);
        }
    }
}

TEST_CASE("Coarse normal welding preserves the input, UV splits and group borders", "[meshlet][clusters]")
{
    // 每个三角形有独立顶点，几何仍为同一张网格。所有属性保留在共享池中。
    Geometry normals;
    const auto grid = Grid(13);
    for (uint32_t v : grid.indices)
    {
        const auto p = grid.positions.begin() + 3 * v;
        normals.positions.insert(normals.positions.end(), p, p + 3);
        const auto i = static_cast<uint32_t>(normals.indices.size());
        normals.indices.push_back(i);
        normals.attributes.insert(normals.attributes.end(), {float(i), 0.f, 1.f, p[0], p[1]});
    }

    MeshletBuilder builder;
    MeshletFileData data;
    builder.SetTargetError(1.f);
    normals.Build(builder, data);
    const auto fineIds = data.meshletVertices;
    const auto fineFaces = data.meshletTriangles;
    // 把硬边拆分后的网格分到多个组中，靠位置识别相邻的簇，保留原始属性索引。
    MeshletBuilder chainBuilder;
    chainBuilder.SetGroupTargetSize(4);
    MeshletFileData chain;
    normals.Build(chainBuilder, chain);
    REQUIRE(chain.groups.size() > 1);
    CHECK_FALSE(chainBuilder.BuildToSingleMeshlet(chain, 6));
    REQUIRE(chainBuilder.BuildToSingleMeshlet(chain, 3));
    CHECK(chain.lodMeshletCounts.back() == 1);
    CHECK(chain.vertexAttributes == normals.attributes);
    CHECK(std::equal(fineIds.begin(), fineIds.end(), chain.meshletVertices.begin()));
    CHECK(std::equal(fineFaces.begin(), fineFaces.end(), chain.meshletTriangles.begin()));

    CHECK_FALSE(builder.BuildNextLOD(data, 6));
    REQUIRE(builder.BuildNextLOD(data, 3));
    CHECK(data.meshletTriangles.size() - fineFaces.size() <= fineFaces.size() * 3 / 4);
    CHECK(std::equal(fineIds.begin(), fineIds.end(), data.meshletVertices.begin()));
    CHECK(std::equal(fineFaces.begin(), fineFaces.end(), data.meshletTriangles.begin()));
    CHECK(data.vertexAttributes == normals.attributes);
    CHECK(data.HasValidClusterHierarchy());

    // UV 全部改为唯一值。此时允许焊接法线与禁用焊接应产生同样的结果。
    for (size_t i = 0; i < normals.indices.size(); ++i)
        normals.attributes[i * 5 + 3] = float(i);
    normals.Build(builder, data);
    auto baseline = data;
    const bool noWeld = builder.BuildNextLOD(baseline);
    CHECK(builder.BuildNextLOD(data, 3) == noWeld);
    CHECK(data.meshletVertices == baseline.meshletVertices);
    CHECK(data.meshletTriangles == baseline.meshletTriangles);
}

TEST_CASE("Large coordinate offsets do not invalidate group sphere containment", "[meshlet][clusters]")
{
    auto geometry = Grid(29);
    for (float& f : geometry.positions)
        f += 100000.f;
    MeshletFileData data;
    MeshletBuilder builder;
    builder.SetMaxTriangles(24);
    builder.SetTargetError(1.f);
    geometry.Build(builder, data);
    REQUIRE(builder.BuildNextLOD(data));
    REQUIRE(data.HasValidClusterHierarchy());
    for (const auto& group : data.groups)
        for (uint32_t id : group.children)
        {
            const auto& a = group.parentLodBounds;
            const auto& b = data.clusters[id].lodBounds;
            const double distance = std::hypot(double(a.x) - b.x, double(a.y) - b.y, double(a.z) - b.z);
            CHECK(distance + b.w <= double(a.w) + 1.e-5);
        }
}

TEST_CASE("Invalid inputs and malformed cluster links cannot replace valid data", "[meshlet][clusters]")
{
    const Geometry mesh = Grid(13);
    MeshletBuilder builder;
    MeshletFileData data;
    builder.SetMaxTriangles(16);
    mesh.Build(builder, data);
    REQUIRE(builder.BuildNextLOD(data));
    const auto bytes = Save(data);
    SECTION("invalid vertex id")
    {
        const uint32_t bad[] = {0, 1, data.GetVertexCount()};
        CHECK_FALSE(builder.Build(mesh.positions.data(), data.GetVertexCount(), bad, 3, data));
    }
    SECTION("incomplete attributes")
    {
        CHECK_FALSE(builder.Build(mesh.positions.data(), data.GetVertexCount(), mesh.indices.data(),
                                  mesh.indices.size(), data, std::span(mesh.attributes).first(1)));
    }
    SECTION("invalid hierarchy")
    {
        MeshletFileData bad = data;
        auto& source = bad.groups.back();
        REQUIRE_FALSE(source.parents.empty());
        const auto parent = source.parents.front(), child = source.children.front();
        SECTION("missing generating group") { bad.clusters[parent].generatedByGroup = kInvalidMeshletGroup; }
        SECTION("duplicate parent") { source.parents.push_back(parent); }
        SECTION("wrong member") { bad.clusters[child].memberOfGroup = 0; }
        SECTION("missing child") { source.children.pop_back(); }
        SECTION("wrong level") { ++source.lodLevel; }
        SECTION("wrong cluster AABB") { bad.clusters[child].bounds.lower[0] -= 1; }
        SECTION("wrong group AABB") { source.bounds.upper[2] += 1; }
        SECTION("wrong LOD sphere") { bad.clusters[parent].lodBounds.w += 1; }
        SECTION("wrong error") { bad.meshlets[child].parentLodError += 1; }
        SECTION("infinite self error") { bad.meshlets[parent].lodError = std::numeric_limits<float>::infinity(); }
        SECTION("invalid attributes") { bad.vertexAttributes.pop_back(); }
        CHECK_FALSE(bad.HasValidClusterHierarchy());
        CHECK_FALSE(MeshletBuilder::SortMeshletsForPaging(bad));
        CHECK_FALSE(MeshletBuilder::AllocatePages(bad));
        std::vector<uint8_t> out{42};
        CHECK_FALSE(SerializeMeshletFile(bad, out));
        CHECK(out == std::vector<uint8_t>{42});
    }
    SECTION("damaged MPG3")
    {
        auto corrupt = bytes;
        SECTION("bad parent id")
        {
            const size_t treeBytes = (2 + data.hierarchy.lodRoots.size()) * sizeof(uint32_t) +
                                     data.hierarchy.nodes.size() * sizeof(MeshletHierarchyNode);
            REQUIRE_FALSE(data.groups.back().parents.empty());
            std::fill_n(corrupt.end() - treeBytes - sizeof(uint32_t), sizeof(uint32_t), 255);
        }
        SECTION("truncated") { corrupt.pop_back(); }
        SECTION("unexpected trailing bytes") { corrupt.push_back(0); }
        SECTION("truncated after page metadata")
        {
            const std::array<uint8_t, 4> tag = {'M', 'P', 'G', '3'};
            auto pos = std::search(corrupt.begin(), corrupt.end(), tag.begin(), tag.end());
            REQUIRE(pos != corrupt.end());
            corrupt.resize((pos - corrupt.begin()) + 12 + 20 * (data.pages.size() + data.groupParts.size()));
        }
        CHECK_FALSE(DeserializeMeshletFile(corrupt, data));
    }
    CHECK(Save(data) == bytes);
}
} // namespace
