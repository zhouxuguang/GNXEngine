#include "MeshletLOD.h"
#include "Runtime/MathUtil/include/Frustum.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <sstream>

namespace MeshletLOD
{
namespace
{
using Node = RenderSystem::MeshletHierarchyNode;
constexpr uint32_t GroupSize = 32;
static_assert(RenderSystem::kMeshletMaxGroupSize <= GroupSize);
constexpr double Infinity = std::numeric_limits<double>::infinity();

uint32_t DivideUp(uint32_t n, uint32_t d)
{
    return n / d + (n % d != 0);
}

bool ValidSelectionRange(const MeshletFileData& data, const Params& p, std::span<const Instance> instances)
{
    return p.firstInstance <= instances.size() && p.instanceCount <= instances.size() - p.firstInstance &&
           p.levelCount == data.lodCount && p.maskWords == DivideUp(data.GetMeshletCount(), GroupSize);
}

Vector4f TransformSphere(const Vector4f& s, const Matrix4x4f& m, float scale)
{
    Vector4f c = m * Vector4f(s.x, s.y, s.z, 1.0f);
    c.w = s.w * scale;
    return c;
}

bool InFrustum(const Vector4f& sphere, const mathutil::Frustumf& frustum)
{
    for (int plane = 0; plane < 6; ++plane)
    {
        const auto& p = frustum.GetPlanes()[plane];
        if (p.x * sphere.x + p.y * sphere.y + p.z * sphere.z + p.w + sphere.w < 0.0f)
            return false;
    }
    return true;
}

bool BoxInFrustum(const Node& node, double padding, const Instance& inst, const mathutil::Frustumf& frustum)
{
    const auto& m = inst.world;
    const auto& c = node.boundsCenter;
    const auto center = m * Vector4f(c[0], c[1], c[2], 1);
    // The final sphere test rounds the transform, radius and plane dot to
    // float. A double support radius can be slightly smaller at tangency.
    // Bound rounding by the input magnitudes (also under cancellation) and
    // leave borderline decisions to the unchanged per-cluster test.
    double magnitude = padding * inst.scale;
    for (int k = 0; k < 3; ++k)
        magnitude += (std::abs(double(c[k])) + node.boundsExtent[k]) * inst.scale + std::abs(m[k][3]);
    constexpr double roundoff = 8 * std::numeric_limits<float>::epsilon();
    for (int i = 0; i < 6; ++i)
    {
        const auto& p = frustum.GetPlanes()[i];
        // Project the three transformed half-axes onto the world-space plane.
        double radius = padding * inst.scale;
        for (int k = 0; k < 3; ++k)
            radius += std::abs(double(p.x) * m[0][k] + double(p.y) * m[1][k] + double(p.z) * m[2][k])
                    * node.boundsExtent[k];
        const double margin = roundoff * (magnitude + std::abs(p.w));
        if (p.x * center.x + p.y * center.y + p.z * center.z + p.w + radius < -margin)
            return false;
    }
    return true;
}
} // namespace

TaskGrid MakeTaskGrid(uint32_t maxX, uint32_t maxY, uint32_t maxTotal)
{
    const uint32_t width = std::min({maxX, maxTotal, 65535u});
    if (!width || !maxY)
        return {};
    // Bound the product, including padding, to the device's total grid limit.
    return {width, width * std::min({maxY, maxTotal / width, 65535u})};
}

uint32_t TaskGrid::Batches(uint32_t capacity) const
{
    return std::max(1u, DivideUp(capacity, batchSize));
}

uint32_t TaskGrid::Tasks(uint32_t count, uint32_t batch) const
{
    const uint64_t base = uint64_t(batch) * batchSize;
    // Guarded commands execute in reverse slot order. The final partial row
    // belongs in slot zero, after any full rows, so real task IDs stay aligned.
    if (guardEmpty && base < count)
        return batch ? batchSize : 1 + (count - 1) % batchSize;
    return base < count ? std::min(count - uint32_t(base), batchSize) : 0;
}

uint32_t TaskGrid::Rows(uint32_t tasks) const
{
    return std::max(1u, DivideUp(tasks, width));
}

Params MakeParams(const MeshletFileData& data)
{
    Params p;
    p.maskWords = DivideUp(data.GetMeshletCount(), GroupSize);
    p.levelCount = data.lodCount;
    p.taskCount = static_cast<uint32_t>(data.groupParts.size());
    return p;
}

bool CullView::operator==(const CullView& other) const
{
    if (first != other.first || count != other.count || frustumCull != other.frustumCull ||
        threshold != other.threshold || camera.width != other.camera.width || camera.nearZ != other.camera.nearZ)
        return false;
    // Even a sub-pixel movement can cross a replacement threshold or a frustum plane.
    for (unsigned row = 0; row < 4; ++row)
        for (unsigned col = 0; col < 4; ++col)
            if (camera.view[row][col] != other.camera.view[row][col] ||
                camera.projection[row][col] != other.camera.projection[row][col])
                return false;
    return true;
}

size_t Params::FeedbackWords(Capture type) const
{
    const size_t counts = 2 * size_t(instanceCount) + levelCount;
    return counts + (type == Capture::Selection ? size_t(instanceCount) * maskWords : 0);
}

Instance MakeInstance(const Matrix4x4f& world)
{
    // The largest absolute row sum of A^T A bounds its largest eigenvalue.
    // Exact for rotation + axis scale, still conservative for a sheared transform.
    float norm = 0;
    for (unsigned i = 0; i < 3; ++i)
    {
        float row = 0;
        for (unsigned j = 0; j < 3; ++j)
            row += std::abs(world[0][i] * world[0][j] + world[1][i] * world[1][j] + world[2][i] * world[2][j]);
        norm = std::max(norm, row);
    }
    return {world, std::sqrt(norm)};
}

Vector4f Instance::WorldSphere(const Vector4f& sphere) const
{
    return TransformSphere(sphere, world, scale);
}

double ProjectError(const Vector4f& s, float error, double focalPixels, double nearZ)
{
    // §6.5.1, (6-7)..(6-9). Engine view space looks down -Z.
    // A zero-error leaf must survive even when the camera is inside its sphere.
    if (error == 0.0f)
        return 0.0;
    const double z = -double(s.z);
    const double r = s.w;
    if (!std::isfinite(error) || z - r <= nearZ)
        return Infinity;

    const double xy2 = double(s.x) * s.x + double(s.y) * s.y;
    const double d2 = xy2 + z * z;
    const double cosAlpha = (z * std::sqrt(d2 - r * r) - r * std::sqrt(xy2)) / d2;
    return cosAlpha > 0.0 ? focalPixels * error / ((z - r) * cosAlpha) : Infinity;
}

bool PassesCut(double own, double parent, double threshold)
{
    return own <= threshold && threshold < parent;
}

std::vector<uint32_t> Reference(const MeshletFileData& data, const Params& p,
                                std::span<const Instance> instances, const Camera& camera)
{
    // Deliberately use the per-cluster copies of the spheres/errors and the original
    // LOD ranges. The GPU follows group links and dispatches in physical file order.
    if (!ValidSelectionRange(data, p, instances))
        return {};
    std::vector<uint32_t> result(p.FeedbackWords(Capture::Selection));
    const double focal = 0.5 * camera.width * std::abs(camera.projection[0][0]);
    mathutil::Frustumf frustum;
    if (p.frustumCull)
        frustum.InitFrustum(camera.projection * camera.view, true);
    for (uint32_t i = 0; i < p.instanceCount; ++i)
    {
        const Instance& inst = instances[p.firstInstance + i];
        auto project = [&](const Vector4f& sphere, float error)
        {
            const auto world = inst.WorldSphere(sphere);
            return ProjectError(TransformSphere(world, camera.view, 1), error * inst.scale, focal, camera.nearZ);
        };

        for (uint32_t level = 0; level < data.lodCount; ++level)
        {
            for (uint32_t j = 0; j < data.lodMeshletCounts[level]; ++j)
            {
                const uint32_t id = data.lodMeshletOffsets[level] + j;
                const auto& m = data.meshlets[id];
                if (!PassesCut(project(data.clusters[id].lodBounds, m.lodError),
                               project(m.parentBoundingSphere, m.parentLodError), p.threshold))
                    continue;
                if (p.frustumCull && !InFrustum(inst.WorldSphere(m.boundingSphere), frustum))
                    continue;
                ++result[2 * i];
                result[2 * i + 1] += m.triangleCount;
                ++result[2 * p.instanceCount + level];
                result[p.FeedbackWords(Capture::Counts) + size_t(i) * p.maskWords + id / 32] |= 1u << (id % 32);
            }
        }
    }
    return result;
}

BVHLayout MakeBVHLayout(const MeshletFileData& data)
{
    const auto& tree = data.hierarchy;
    BVHLayout layout;
    layout.nodes.resize(tree.nodes.size());
    for (uint32_t lod = 0; lod < tree.lodRoots.size(); ++lod)
        layout.nodes[tree.lodRoots[lod]].lod = lod;
    // MPG3 validates that parents precede their children.
    for (uint32_t i = 0; i < tree.nodes.size(); ++i)
    {
        const auto& entry = layout.nodes[i];
        if (entry.depth == layout.layers.size())
            layout.layers.emplace_back();
        layout.layers[entry.depth].push_back(i);
        for (uint32_t child : tree.nodes[i].childNodeIndices)
        {
            if (child == Node::kInvalidIndex)
                break;
            auto& next = layout.nodes[child];
            next.parent = i;
            next.depth = entry.depth + 1;
            if (entry.lod != Node::kInvalidIndex)
                next.lod = entry.lod;
        }
    }

    // The GPU tests geometric cluster spheres. Their silhouettes can extend
    // beyond the geometry AABB. Enlarge only the broad-phase test, not the box
    // displayed to the user. The same padding remains conservative up the tree.
    for (size_t i = tree.nodes.size(); i-- > 0;)
    {
        const Node& node = tree.nodes[i];
        auto& entry = layout.nodes[i];
        if (node.IsLeaf())
        {
            const auto& part = data.groupParts[node.groupPartIndex];
            for (uint32_t j = 0; j < part.meshletCount; ++j)
            {
                const auto& s = data.meshlets[part.firstMeshlet + j].boundingSphere;
                double d2 = 0;
                for (int k = 0; k < 3; ++k)
                {
                    const double delta = std::abs(double(s.GetPtr()[k]) - node.boundsCenter[k]);
                    const double outside = std::max(0.0, delta - node.boundsExtent[k]);
                    d2 += outside * outside;
                }
                entry.spherePadding = std::max(entry.spherePadding, std::sqrt(d2) + s.w);
            }
        }
        if (entry.parent != Node::kInvalidIndex)
        {
            auto& parent = layout.nodes[entry.parent];
            parent.spherePadding = std::max(parent.spherePadding, entry.spherePadding);
        }
    }
    return layout;
}

std::vector<uint32_t> TraverseBVH(const MeshletFileData& data, const BVHLayout& layout, const Params& p,
                                  std::span<const Instance> instances, const Camera& camera,
                                  std::vector<Visit>* trace, TraversalStats* stats, std::vector<CandidatePart>* candidates)
{
    if (candidates)
        candidates->clear();
    const auto& tree = data.hierarchy;
    if (stats)
        *stats = {};
    if (trace)
        trace->assign(tree.nodes.size(), {});
    if (tree.rootIndex >= tree.nodes.size() || layout.nodes.size() != tree.nodes.size() ||
        !ValidSelectionRange(data, p, instances))
        return {};
    std::vector<uint32_t> result(p.FeedbackWords(Capture::Selection));
    const double focal = 0.5 * camera.width * std::abs(camera.projection[0][0]);
    mathutil::Frustumf frustum;
    if (p.frustumCull)
        frustum.InitFrustum(camera.projection * camera.view, true);
    for (uint32_t i = 0; i < p.instanceCount; ++i)
    {
        const Instance& inst = instances[p.firstInstance + i];
        const size_t base = p.FeedbackWords(Capture::Counts) + size_t(i) * p.maskWords;
        auto project = [&](const Vector4f& sphere, float error) {
            const auto world = inst.WorldSphere(sphere);
            return ProjectError(TransformSphere(world, camera.view, 1), error * inst.scale, focal, camera.nearZ);
        };
        auto visit = [&](auto&& self, uint32_t index) -> void {
            const Node& node = tree.nodes[index];
            const double pixels = project(Vector4f(node.lodSphereBounds), node.maxParentLodError);
            const uint32_t before = result[2 * i];
            VisitState state;
            if (pixels <= p.threshold)
                state = VisitState::ErrorCulled;
            else if (p.frustumCull && !BoxInFrustum(node, layout.nodes[index].spherePadding, inst, frustum))
                state = VisitState::FrustumCulled;
            else if (!node.IsLeaf())
            {
                state = VisitState::Expanded;
                for (uint32_t child : node.childNodeIndices)
                    if (child != Node::kInvalidIndex)
                        self(self, child);
            }
            else
            {
                state = VisitState::Leaf;
                if (candidates)
                    candidates->push_back({i, node.groupPartIndex});
                const auto& part = data.groupParts[node.groupPartIndex];
                // Resolve this leaf through its logical page. A group can span
                // several pages, and each leaf owns only its own cluster range.
                const uint32_t first = data.pages[part.pageIndex].firstMeshlet + node.pageClusterOffset;
                for (uint32_t j = 0; j < node.numClusters; ++j)
                {
                    const uint32_t id = first + j;
                    // The leaf already passed the strict parent test. Follow
                    // the generating group as the task shader does. Reference
                    // independently reads both errors from the cluster itself.
                    const uint32_t generator = data.clusters[id].generatedByGroup;
                    if (generator != RenderSystem::kInvalidMeshletGroup)
                    {
                        const auto& group = data.groups[generator];
                        if (project(group.parentLodBounds, group.parentLodError) > p.threshold)
                            continue;
                    }
                    const auto& m = data.meshlets[id];
                    if (p.frustumCull && !InFrustum(inst.WorldSphere(m.boundingSphere), frustum))
                        continue;
                    ++result[2 * i];
                    result[2 * i + 1] += m.triangleCount;
                    ++result[2 * p.instanceCount + part.lodLevel];
                    result[base + id / 32] |= 1u << (id % 32);
                }
            }
            if (stats)
            {
                ++stats->visitedNodes;
                stats->errorCulled += state == VisitState::ErrorCulled;
                stats->frustumCulled += state == VisitState::FrustumCulled;
                if (state == VisitState::Leaf)
                {
                    ++stats->visitedLeaves;
                    stats->testedClusters += node.numClusters;
                }
            }
            if (trace && i == p.inspectedInstance)
                (*trace)[index] = {state, result[2 * i] - before, pixels};
        };
        visit(visit, tree.rootIndex);
    }
    return result;
}

std::string SelectionDifference(const Params& p, std::span<const uint32_t> reference,
                                std::span<const uint32_t> actual)
{
    const size_t words = p.FeedbackWords(Capture::Selection);
    if (reference.size() != words || actual.size() != words)
        return "feedback words=" + std::to_string(words) + " reference=" + std::to_string(reference.size()) +
               " actual=" + std::to_string(actual.size());
    if (std::equal(reference.begin(), reference.end(), actual.begin()))
        return {};

    std::ostringstream detail;
    const size_t masks = p.FeedbackWords(Capture::Counts);
    for (size_t i = masks; i < words; ++i)
    {
        const uint32_t diff = reference[i] ^ actual[i];
        if (diff)
        {
            const auto bit = std::countr_zero(diff);
            detail << "instance=" << (i - masks) / p.maskWords
                   << " cluster=" << 32 * ((i - masks) % p.maskWords) + bit
                   << " reference=" << ((reference[i] >> bit) & 1u) << " actual=" << ((actual[i] >> bit) & 1u);
            return detail.str();
        }
    }
    const size_t i = std::mismatch(reference.begin(), reference.end(), actual.begin()).first - reference.begin();
    if (i < 2 * size_t(p.instanceCount))
        detail << "instance=" << i / 2 << (i % 2 ? " triangles" : " clusters");
    else
        detail << "LOD=" << i - 2 * size_t(p.instanceCount);
    detail << " reference=" << reference[i] << " actual=" << actual[i];
    return detail.str();
}

bool HasExactCoverage(const MeshletFileData& data, std::span<const uint32_t> mask)
{
    if (data.groups.empty() || mask.size() != DivideUp(data.GetMeshletCount(), GroupSize))
        return false;

    // Dynamic programming from the coarsest LOD. Every parent of a group must
    // already have the same path count. Otherwise no descendant can fix every path.
    std::vector<uint8_t> hits(data.meshlets.size(), 0);
    for (uint32_t level = data.lodCount; level-- > 0;)
    {
        for (uint32_t j = 0; j < data.lodMeshletCounts[level]; ++j)
        {
            const uint32_t id = data.lodMeshletOffsets[level] + j;
            const auto& parents = data.groups[data.clusters[id].memberOfGroup].parents;
            const uint8_t upstream = parents.empty() ? 0 : hits[parents.front()];
            for (uint32_t parent : parents)
                if (hits[parent] != upstream)
                    return false;
            hits[id] = upstream + ((mask[id / 32] >> (id % 32)) & 1);
            if (hits[id] > 1 || (level == 0 && hits[id] != 1))
                return false;
        }
    }
    return true;
}
} // namespace MeshletLOD
