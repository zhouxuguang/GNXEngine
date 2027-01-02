#include <catch2/catch_test_macros.hpp>
#include "MeshletLOD.h"
#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>

namespace
{
using namespace MeshletLOD;
using namespace mathutil;
constexpr double Inf = std::numeric_limits<double>::infinity();

Matrix4x4f Identity()
{
    Matrix4x4f m;
    m.MakeIdentity();
    return m;
}

MeshletFileData TestAsset()
{
    // A curved open surface creates non-zero group errors and split replacement sets.
    std::vector<float> xyz;
    std::vector<uint32_t> ids;
    constexpr unsigned side = 37;
    for (unsigned y = 0; y < side; ++y)
        for (unsigned x = 0; x < side; ++x)
        {
            xyz.insert(xyz.end(), {float(x) / 18 - 1, float(y) / 18 - 1,
                                   0.02f * float((x * y + 3 * y) % 7)});
            const auto v = y * side + x;
            if (x + 1 < side && y + 1 < side)
                ids.insert(ids.end(), {v, v + 1, v + side + 1, v, v + side + 1, v + side});
        }
    RenderSystem::MeshletBuilder builder;
    builder.SetMaxTriangles(12);
    builder.SetGroupTargetSize(6);
    builder.SetTargetError(1.0f);
    MeshletFileData data;
    REQUIRE(builder.Build(xyz.data(), xyz.size() / 3, ids.data(), ids.size(), data));
    for (unsigned l = 0; l < 3; ++l)
        REQUIRE(builder.BuildNextLOD(data));
    REQUIRE(builder.SortMeshletsForPaging(data));
    REQUIRE(builder.AllocatePages(data));
    REQUIRE(data.HasValidClusterHierarchy());
    REQUIRE(builder.BuildHierarchy(data, data.hierarchy));
    return data;
}
}

TEST_CASE("Only identical culling inputs reuse a resident GPU cut", "[meshlet][lod][bvh]")
{
    Camera camera{Identity(), Matrix4x4f::CreateInfiniteReverseZPerspective(45, 1.f, 0.1f), 720, 0.1f};
    Params params;
    const CullView view(camera, params);
    CHECK(view != CullView{});
    params.mode = ViewMode::Error;
    params.capture = Capture::Selection;
    params.shaded = 0;
    CHECK(view == CullView(camera, params));
    auto changed = view;
    changed.camera.view[1][3] += 1e-7f;
    CHECK(view != changed);
    changed = view;
    changed.camera.projection[0][0] += 1e-5f;
    CHECK(view != changed);
    changed = view;
    ++changed.camera.width;
    CHECK(view != changed);
    changed = view;
    changed.camera.nearZ *= 2;
    CHECK(view != changed);
    changed = view;
    changed.threshold = std::nextafter(view.threshold, 2.f);
    CHECK(view != changed);
    changed = view;
    changed.frustumCull = 0;
    CHECK(view != changed);
    changed = view;
    ++changed.first;
    CHECK(view != changed);
    changed = view;
    ++changed.count;
    CHECK(view != changed);
}

TEST_CASE("Projection handles zero error, virtual roots, near plane and oblique tangents", "[meshlet][lod]")
{
    CHECK(ProjectError({0, 0, 0, 3}, 0, 400, 0.1) == 0);
    CHECK(ProjectError({0, 0, -5, 1}, std::numeric_limits<float>::infinity(), 400, 0.1) == Inf);
    CHECK(ProjectError({0, 0, -1, 0.75f}, 1, 400, 0.25) == Inf);
    CHECK(ProjectError({0, 0, 2, 1}, 1, 400, 0.1) == Inf);
    CHECK(ProjectError({0, 0, -5, 0}, 0.125f, 400, 0.1) == 10);
    CHECK(ProjectError({3, 0, -4, 0}, 1, 400, 0.1) == 125);

    // Independent angular construction of the tangent. Both radius and off-axis
    // position contribute; substituting just z or distance would not satisfy it.
    const double angle = std::atan2(5.0, 12.0) + std::asin(2.0 / 13.0);
    const double projected = ProjectError({3, 4, -12, 2}, 0.5f, 720, 0.1);
    CHECK(std::abs(projected - 36.0 / std::cos(angle)) < 1.e-10);
    CHECK(ProjectError({3, 4, -12, 2}, 0.5f, 1440, 0.1) == projected * 2);
    CHECK(ProjectError({6, 8, -24, 4}, 1, 720, 0.1) == projected);
    CHECK(ProjectError({3, 4, -12, 3}, 0.5f, 720, 0.1) > projected);
}

TEST_CASE("At equality only the coarser replacement is accepted", "[meshlet][lod]")
{
    CHECK(PassesCut(0, 1, 0));
    CHECK_FALSE(PassesCut(0, 1, 1));
    CHECK_FALSE(PassesCut(1, 1, 1));
    CHECK(PassesCut(1, 2, 1));
    CHECK(PassesCut(2, Inf, 2));
    CHECK_FALSE(PassesCut(Inf, Inf, 4));
    CHECK(PassesCut(0, Inf, 0));
}

TEST_CASE("At a zero-error tie the BVH selects only the coarsest replacement", "[meshlet][lod][bvh]")
{
    // Make all finite errors exactly equal across several LODs. The root's
    // virtual parent retains infinite error, even with the eye inside a sphere.
    auto data = TestAsset();
    for (auto& group : data.groups)
    {
        if (!group.parents.empty())
            group.parentLodError = 0;
        for (uint32_t id : group.children)
        {
            data.meshlets[id].lodError = 0;
            data.meshlets[id].parentLodError = group.parentLodError;
        }
    }
    REQUIRE(RenderSystem::MeshletBuilder::BuildHierarchy(data, data.hierarchy));
    REQUIRE(data.HasValidHierarchy());
    auto p = MakeParams(data);
    p.frustumCull = 0;
    p.threshold = 0;
    const std::array instances{MakeInstance(Identity())};
    const Camera camera{Identity(), Matrix4x4f::CreateInfiniteReverseZPerspective(45, 1.f, 0.1f), 720, 0.1f};
    TraversalStats stats;
    const auto cut = TraverseBVH(data, MakeBVHLayout(data), p, instances, camera, nullptr, &stats);
    REQUIRE(cut == Reference(data, p, instances, camera));
    CHECK(cut.front() == data.lodMeshletCounts.back());
    CHECK(stats.testedClusters == data.lodMeshletCounts.back());
    CHECK(HasExactCoverage(data, std::span(cut).subspan(p.FeedbackWords(Capture::Counts))));
}

TEST_CASE("Instance bounds use maximum geometric stretch, independent of translation", "[meshlet][lod]")
{
    CHECK(MakeInstance(Matrix4x4f::CreateTranslate(10000, 0, -17)).scale == 1);
    CHECK(MakeInstance(Matrix4x4f::CreateScale(-2, 1, 3)).scale == 3);
    const auto inst = MakeInstance(Matrix4x4f::CreateTranslate(10, 0, -4) * Matrix4x4f::CreateScale(-2, 1, 3));
    const auto sphere = inst.WorldSphere({1, 2, 3, 2});
    CHECK(sphere.x == 8);
    CHECK(sphere.y == 2);
    CHECK(sphere.z == 5);
    CHECK(sphere.w == 6);
    const auto m = Matrix4x4f::CreateRotationY(0.7f) * Matrix4x4f::CreateScale(2, 1, 4);
    CHECK(std::abs(MakeInstance(m).scale - 4) < 1.e-5f);
    auto shear = Identity();
    shear[0][1] = 1;
    CHECK(MakeInstance(shear).scale >= 1.618f);
}

TEST_CASE("A mixed LOD replacement preserves unpaired half-edges even when reverse edges exist", "[meshlet][lod]")
{
    // A tetrahedron with one repeated face has three edges with 2:1 incidence.
    // Its neighbour still needs one copy of each edge when this group simplifies.
    const float positions[] = {0,0,0, 0.001f,0,0, 0,1,0, 0,0,1, 2,0,0, 3,0,0, 3,1,0};
    RenderSystem::MergedGroup group;
    group.triangleIndices = {0,2,1, 0,1,3, 1,2,3, 2,0,3, 0,2,1, 4,5,6};
    const auto simplified = group.Simplify(positions, 7, 3, 1.0f);
    auto boundary = [](const std::vector<uint32_t>& indices)
    {
        std::map<std::pair<uint32_t, uint32_t>, int> edges;
        for (size_t t = 0; t < indices.size(); t += 3)
            for (size_t k = 0; k < 3; ++k)
            {
                const auto a = indices[t + k], b = indices[t + (k + 1) % 3];
                edges[std::minmax(a, b)] += int(a < b) - int(a > b);
            }
        std::erase_if(edges, [](const auto& edge) { return edge.second == 0; });
        return edges;
    };
    CHECK(boundary(group.triangleIndices) == boundary(simplified));
}

TEST_CASE("A sorted meshlet cut covers every path, including both limits and multiple instances", "[meshlet][lod]")
{
    const auto data = TestAsset();
    const auto layout = MakeBVHLayout(data);
    auto p = MakeParams(data);
    CHECK(p.mode == ViewMode::Cluster);
    CHECK(p.taskCount == data.groupParts.size());
    p.instanceCount = 2;
    p.firstInstance = 1;
    p.frustumCull = 0;
    CHECK(p.FeedbackWords(Capture::Counts) == 4 + data.lodCount);
    const std::array instances{MakeInstance(Identity()), MakeInstance(Identity()),
                               MakeInstance(Matrix4x4f::CreateTranslate(4, 1, -10))};
    Camera view{Identity(), Matrix4x4f::CreateInfiniteReverseZPerspective(45, 16.f / 9, 0.1f), 1280, 0.1f};
    for (float z : {0.1f, 1.5f, 3.f, 6.f, 12.f, 50.f, 1000.f})
    {
        view.view = Matrix4x4f::CreateTranslate(0, 0, -z);
        for (float threshold : {0.f, 0.25f, 1.f, 2.f, 4.f, 100000.f})
        {
            p.threshold = threshold;
            auto result = Reference(data, p, instances, view);
            CHECK(TraverseBVH(data, layout, p, instances, view) == result);
            REQUIRE(result.size() == p.FeedbackWords(Capture::Selection));
            for (unsigned i = 0; i < 2; ++i)
            {
                auto mask = std::span(result).subspan(4 + data.lodCount + i * p.maskWords, p.maskWords);
                CHECK(HasExactCoverage(data, mask));
                uint32_t n = 0, triangles = 0;
                for (uint32_t id = 0; id < data.GetMeshletCount(); ++id)
                    if (mask[id / 32] & (1u << (id % 32)))
                    {
                        ++n;
                        triangles += data.meshlets[id].triangleCount;
                    }
                CHECK(n == result[2 * i]);
                CHECK(triangles == result[2 * i + 1]);
                if (threshold == 100000 && z > 6)
                    CHECK(n == data.lodMeshletCounts.back());
                // Flipping a hit on a leaf must introduce a gap or double coverage.
                const uint32_t leaf = data.lodMeshletOffsets.front();
                mask[leaf / 32] ^= 1u << (leaf % 32);
                CHECK_FALSE(HasExactCoverage(data, mask));
            }
        }
    }
    CHECK_FALSE(HasExactCoverage(data, {}));
}

TEST_CASE("BVH depth lists and traces describe only the inspected instance", "[meshlet][lod][bvh]")
{
    using Node = RenderSystem::MeshletHierarchyNode;
    const auto data = TestAsset();
    const auto& tree = data.hierarchy;
    const auto layout = MakeBVHLayout(data);
    REQUIRE(layout.nodes.size() == tree.nodes.size());
    REQUIRE_FALSE(layout.layers.empty());
    REQUIRE(layout.layers.front() == std::vector<uint32_t>{tree.rootIndex});
    CHECK(layout.nodes[tree.rootIndex].parent == Node::kInvalidIndex);
    CHECK(layout.nodes[tree.rootIndex].lod == Node::kInvalidIndex);
    for (uint32_t lod = 0; lod < data.lodCount; ++lod)
        CHECK(layout.nodes[tree.lodRoots[lod]].lod == lod);
    std::vector<unsigned> seen(tree.nodes.size());
    for (size_t depth = 0; depth < layout.layers.size(); ++depth)
        for (uint32_t id : layout.layers[depth])
        {
            REQUIRE(id < tree.nodes.size());
            CHECK(++seen[id] == 1);
            const auto& entry = layout.nodes[id];
            const auto& node = tree.nodes[id];
            CHECK(entry.depth == depth);
            if (node.IsLeaf())
                CHECK(entry.lod == data.groupParts[node.groupPartIndex].lodLevel);
            for (uint32_t child : node.childNodeIndices)
                if (child != Node::kInvalidIndex)
                {
                    CHECK(layout.nodes[child].parent == id);
                    CHECK(layout.nodes[child].depth == depth + 1);
                }
        }
    CHECK(std::count(seen.begin(), seen.end(), 1u) == tree.nodes.size());

    const auto world = Matrix4x4f::CreateRotationY(0.32f) * Matrix4x4f::CreateScale(0.6f, 1.3f, 0.85f);
    const std::array instances{MakeInstance(Identity()), MakeInstance(world),
                               MakeInstance(Matrix4x4f::CreateTranslate(1000, 0, 0))};
    const Camera camera{Matrix4x4f::CreateTranslate(0, 0, -4),
                        Matrix4x4f::CreateInfiniteReverseZPerspective(45, 16.f / 9, 0.1f), 1280, 0.1f};
    auto p = MakeParams(data);
    p.mode = ViewMode::BVH;
    p.instanceCount = 2;
    p.firstInstance = 1;
    std::vector<Visit> trace;
    bool errorCulled = false;
    for (float threshold : {0.f, 1.f, 4.f, 10000.f})
    {
        p.threshold = threshold;
        const auto reference = Reference(data, p, instances, camera);
        REQUIRE(reference[0] > 0);
        REQUIRE(reference[2] == 0);
        for (p.inspectedInstance = 0; p.inspectedInstance < p.instanceCount; ++p.inspectedInstance)
        {
            CAPTURE(threshold, p.inspectedInstance);
            const auto result = TraverseBVH(data, layout, p, instances, camera, &trace);
            REQUIRE(result == reference);
            REQUIRE(trace.size() == tree.nodes.size());
            const auto& root = trace[tree.rootIndex];
            CHECK(root.selected == result[2 * p.inspectedInstance]);
            CHECK(root.state == (p.inspectedInstance ? VisitState::FrustumCulled : VisitState::Expanded));
            uint32_t leafHits = 0;
            for (uint32_t i = 0; i < trace.size(); ++i)
            {
                const auto& visit = trace[i];
                const auto parent = layout.nodes[i].parent;
                const bool skipped = parent != Node::kInvalidIndex && trace[parent].state != VisitState::Expanded;
                CHECK((visit.state == VisitState::Skipped) == skipped);
                if (visit.state == VisitState::Leaf)
                {
                    REQUIRE(tree.nodes[i].IsLeaf());
                    leafHits += visit.selected;
                }
                else if (visit.state != VisitState::Expanded)
                    CHECK(visit.selected == 0);
                if (visit.state == VisitState::ErrorCulled)
                {
                    errorCulled = true;
                    CHECK(visit.pixels <= threshold);
                }
            }
            CHECK(leafHits == root.selected);
        }
    }
    CHECK(errorCulled);
}

TEST_CASE("BVH keeps a visible cluster sphere even when its triangle box misses the frustum", "[meshlet][lod][bvh]")
{
    // At z=-3 the right plane is at x=1.24. The thin triangle is entirely
    // outside, but its geometric sphere overlaps the plane by a wide margin.
    const float xyz[] = {1.4f,-1,-3, 1.5f,1,-3, 1.4f,1,-3};
    const uint32_t indices[] = {0, 1, 2};
    RenderSystem::MeshletBuilder builder;
    MeshletFileData data;
    REQUIRE(builder.Build(xyz, 3, indices, 3, data));
    REQUIRE(builder.SortMeshletsForPaging(data));
    REQUIRE(builder.AllocatePages(data));
    REQUIRE(builder.BuildHierarchy(data, data.hierarchy));
    const auto layout = MakeBVHLayout(data);
    REQUIRE(layout.layers.size() == 1);
    REQUIRE(layout.nodes.size() == 1);
    CHECK(layout.nodes.front().lod == 0);
    const std::array instances{MakeInstance(Identity())};
    const Camera camera{Identity(), Matrix4x4f::CreateInfiniteReverseZPerspective(45, 1.f, 0.1f), 720, 0.1f};
    const auto p = MakeParams(data);
    std::vector<Visit> trace;
    std::vector<CandidatePart> candidates;
    const auto result = TraverseBVH(data, layout, p, instances, camera, &trace, nullptr, &candidates);
    REQUIRE(candidates == std::vector<CandidatePart>{{0, 0}});
    REQUIRE(result == Reference(data, p, instances, camera));
    REQUIRE(trace.size() == 1);
    CHECK(trace.front().state == VisitState::Leaf);
    CHECK(trace.front().selected == 1);
}

TEST_CASE("The BVH broad phase preserves float sphere tangency at the near plane", "[meshlet][lod][bvh]")
{
    const float xyz[] = {-0.1f,0,0, 0.1f,0,0, 0,0.1f,0};
    const uint32_t indices[] = {0, 1, 2};
    RenderSystem::MeshletBuilder builder;
    MeshletFileData data;
    REQUIRE(builder.Build(xyz, 3, indices, 3, data));
    REQUIRE(builder.SortMeshletsForPaging(data));
    REQUIRE(builder.AllocatePages(data));
    REQUIRE(builder.BuildHierarchy(data, data.hierarchy));
    const auto layout = MakeBVHLayout(data);
    const auto p = MakeParams(data);
    const Camera camera{Identity(), Matrix4x4f::CreateInfiniteReverseZPerspective(45, 1.f, 0.1f), 720, 0.1f};
    // The scaled radius rounds up in float. Its exact double product is
    // slightly smaller, which used to reject the node before testing the leaf.
    constexpr float scale = 0.34f;
    const auto world = Matrix4x4f::CreateScale(scale, scale, scale);
    const float z = MakeInstance(world).WorldSphere(data.meshlets[0].boundingSphere).w - camera.nearZ;
    for (float depth : {std::nextafter(z, -1.f), z, std::nextafter(z, 1.f)})
    {
        const std::array instances{MakeInstance(Matrix4x4f::CreateTranslate(0, 0, depth) * world)};
        const auto reference = Reference(data, p, instances, camera);
        REQUIRE(reference.front() == (depth <= z ? 1 : 0));
        CHECK(TraverseBVH(data, layout, p, instances, camera) == reference);
    }
}

TEST_CASE("BVH resolves split groups through page offsets and prunes entire subtrees", "[meshlet][lod][bvh]")
{
    auto source = TestAsset();
    // Increase the vertex stride so this small grid spans many logical pages.
    source.vertexAttributeCount = 64;
    source.vertexAttributes.resize(size_t(source.GetVertexCount()) * source.vertexAttributeCount);
    REQUIRE(RenderSystem::MeshletBuilder::AllocatePages(source));
    REQUIRE(RenderSystem::MeshletBuilder::BuildHierarchy(source, source.hierarchy));
    // Scan the original clusters but traverse only the deserialized tree.
    std::vector<uint8_t> bytes;
    MeshletFileData data;
    REQUIRE(SerializeMeshletFile(source, bytes));
    REQUIRE(DeserializeMeshletFile(bytes, data));
    REQUIRE(data.groupParts == source.groupParts);
    REQUIRE(data.hierarchy.nodes == source.hierarchy.nodes);
    REQUIRE(data.groupParts.size() > data.groups.size());
    REQUIRE(std::any_of(data.hierarchy.nodes.begin(), data.hierarchy.nodes.end(),
                        [](const auto& node) { return node.pageClusterOffset > 0; }));
    const auto layout = MakeBVHLayout(data);
    const std::array instances{MakeInstance(Identity()), MakeInstance(Matrix4x4f::CreateTranslate(500, 0, 0))};
    const Camera camera{Matrix4x4f::CreateTranslate(0, 0, -6),
                        Matrix4x4f::CreateInfiniteReverseZPerspective(45, 16.f / 9, 0.1f), 1280, 0.1f};
    auto p = MakeParams(data);
    p.frustumCull = 0;
    TraversalStats stats;
    std::vector<Visit> trace;
    std::vector<CandidatePart> candidates;
    for (float threshold : {0.f, 1.f, 10000.f})
    {
        CAPTURE(threshold);
        p.threshold = threshold;
        const auto cut = TraverseBVH(data, layout, p, instances, camera, &trace, &stats, &candidates);
        std::sort(candidates.begin(), candidates.end());
        CHECK(std::adjacent_find(candidates.begin(), candidates.end()) == candidates.end());
        CHECK(candidates.size() == stats.visitedLeaves);
        REQUIRE(cut == Reference(source, p, instances, camera));
        CHECK(HasExactCoverage(data, std::span(cut).subspan(p.FeedbackWords(Capture::Counts))));
        uint64_t nodes = 0, leaves = 0, tested = 0;
        for (size_t i = 0; i < trace.size(); ++i)
        {
            nodes += trace[i].state != VisitState::Skipped;
            if (trace[i].state == VisitState::Leaf)
            {
                const uint32_t id = data.hierarchy.nodes[i].groupPartIndex;
                CHECK(std::binary_search(candidates.begin(), candidates.end(), CandidatePart{0, id}));
                const auto& part = data.groupParts[id];
                ++leaves;
                tested += part.meshletCount;
            }
        }
        CHECK(stats.visitedNodes == nodes);
        CHECK(stats.visitedLeaves == leaves);
        CHECK(stats.testedClusters == tested);
        CHECK(stats.testedClusters <= data.GetMeshletCount());
        CHECK(stats.frustumCulled == 0);
    }
    CHECK(stats.errorCulled > 0);
    CHECK(stats.visitedNodes < data.hierarchy.nodes.size());
    CHECK(stats.testedClusters == data.lodMeshletCounts.back());

    p.firstInstance = 1;
    p.frustumCull = 1;
    const auto hidden = TraverseBVH(data, layout, p, instances, camera, nullptr, &stats, &candidates);
    CHECK(candidates.empty());
    REQUIRE(hidden == Reference(source, p, instances, camera));
    CHECK(stats.visitedNodes == 1);
    CHECK(stats.frustumCulled == 1);
    CHECK(stats.visitedLeaves == 0);
    CHECK(stats.testedClusters == 0);
    CHECK(stats.errorCulled == 0);

    p.instanceCount = 2; // The requested instance range no longer fits.
    CHECK(TraverseBVH(data, layout, p, instances, camera, nullptr, &stats).empty());
    CHECK(Reference(data, p, instances, camera).empty());
    CHECK(stats.visitedNodes == 0);
    CHECK_FALSE(SelectionDifference(p, {}, {}).empty());
}

TEST_CASE("Selection comparison detects equal-count ID swaps and counter-only mismatches", "[meshlet][lod][bvh]")
{
    Params p;
    p.instanceCount = 2;
    p.levelCount = 3;
    p.maskWords = 3;
    std::vector<uint32_t> reference(p.FeedbackWords(Capture::Selection));
    const size_t word = p.FeedbackWords(Capture::Counts) + p.maskWords + 1;
    reference[2] = reference[3] = reference[6] = 1;
    reference[word] = 1u << 31;
    auto actual = reference;
    CHECK(SelectionDifference(p, reference, actual).empty());
    actual[word] = 1u << 30;
    CHECK(SelectionDifference(p, reference, actual).find("instance=1 cluster=62") != std::string::npos);
    for (auto [index, label] : {std::pair{2, "instance=1 clusters"}, {3, "instance=1 triangles"}, {6, "LOD=2"}})
    {
        actual = reference;
        ++actual[index];
        CHECK(SelectionDifference(p, reference, actual).find(label) != std::string::npos);
    }
    actual.pop_back();
    CHECK_FALSE(SelectionDifference(p, reference, actual).empty());
}

TEST_CASE("Task grids cover all candidates without exceeding a device or batch limit", "[meshlet][lod][bvh]")
{
    CHECK(MakeTaskGrid(0, 1, 1).batchSize == 0);
    CHECK(MakeTaskGrid(1, 0, 1).batchSize == 0);
    CHECK(MakeTaskGrid(1, 1, 0).batchSize == 0);
    const auto small = MakeTaskGrid(7, 4, 25);
    CHECK(small.width == 7);
    CHECK(small.batchSize == 21);
    const auto limited = MakeTaskGrid(65535, 65535, 1024);
    CHECK(limited.Batches(1073) == 2);
    CHECK(limited.Tasks(1073, 1) == 49);
    CHECK(limited.Batches(214600) == 210);
    // Guarded commands run highest slot first, including any leading empty draws.
    const TaskGrid guarded{64, 64, true};
    CHECK(guarded.Tasks(0, 0) == 0);
    CHECK(guarded.Tasks(71, 2) == 0);
    CHECK(guarded.Tasks(71, 1) == 64);
    CHECK(guarded.Tasks(71, 0) == 7);
    CHECK(guarded.Tasks(128, 0) == 64);
    CHECK(guarded.Tasks(128, 1) == 64);
    for (auto grid : {small, limited, MakeTaskGrid(65535, 65535, 1u << 22)})
    {
        for (uint32_t count : {0u, 1u, grid.width, grid.width + 1, grid.batchSize, grid.batchSize + 1, 214600u})
        {
            CAPTURE(grid.width, grid.batchSize, count);
            uint32_t covered = 0;
            const uint32_t commands = grid.Batches(count);
            for (uint32_t i = 0; i < commands; ++i)
            {
                const uint32_t n = grid.Tasks(count, i);
                const uint32_t launched = std::min(n, grid.width) * grid.Rows(n);
                REQUIRE(covered == i * grid.batchSize);
                REQUIRE(launched <= grid.batchSize);
                REQUIRE(launched >= n);
                REQUIRE(launched - n < grid.width);
                if (i + 1 < commands)
                    REQUIRE(n == grid.batchSize);
                covered += n;
            }
            CHECK(covered == count);
            CHECK(grid.Tasks(count, commands) == 0);
        }
    }
}

TEST_CASE("The default cluster ID view culls by geometric bounds and keeps global IDs", "[meshlet][lod]")
{
    const float xyz[] = {0, 0, -3, 0.2f, 0, -3, 0, 0.2f, -3,
                         100, 0, -3, 101, 0, -3, 100, 1, -3};
    const uint32_t indices[] = {0, 1, 2, 3, 4, 5};
    RenderSystem::MeshletBuilder builder;
    builder.SetMaxTriangles(1);
    MeshletFileData data;
    REQUIRE(builder.Build(xyz, 6, indices, 6, data));
    REQUIRE(builder.SortMeshletsForPaging(data));
    REQUIRE(builder.AllocatePages(data));
    REQUIRE(data.groups.size() == 1);
    REQUIRE(data.GetMeshletCount() == 2);
    auto p = MakeParams(data);
    CHECK(p.mode == ViewMode::Cluster);
    CHECK(p.taskCount == 1);
    CHECK(p.levelCount == 1);
    const std::array instances{MakeInstance(Identity()), MakeInstance(Matrix4x4f::CreateTranslate(1000, 0, 0))};
    const Camera view{Identity(), Matrix4x4f::CreateInfiniteReverseZPerspective(45, 1.f, 0.1f), 720, 0.1f};
    p.instanceCount = 2;
    p.frustumCull = 0;
    CHECK(Reference(data, p, instances, view) == std::vector<uint32_t>{2, 2, 2, 2, 4, 3, 3});
    p.frustumCull = 1;
    CHECK(Reference(data, p, instances, view) == std::vector<uint32_t>{1, 1, 0, 0, 1, 1, 0});
}
