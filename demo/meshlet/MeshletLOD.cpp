#include "MeshletLOD.h"
#include "Runtime/MathUtil/include/Frustum.h"
#include <cmath>
#include <limits>

namespace MeshletLOD
{
namespace
{
constexpr uint32_t GroupSize = 32;
static_assert(RenderSystem::kMeshletMaxGroupSize <= GroupSize);
constexpr double Infinity = std::numeric_limits<double>::infinity();

uint32_t DivideUp(uint32_t n, uint32_t d)
{
    return n / d + (n % d != 0);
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
} // namespace

Params MakeParams(const MeshletFileData& data)
{
    Params p;
    p.maskWords = DivideUp(data.GetMeshletCount(), GroupSize);
    p.levelCount = data.lodCount;
    p.taskCount = static_cast<uint32_t>(data.groupParts.size());
    // Tile exceptionally large assets in Z. X and Y remain independent of the LOD count.
    if (p.taskCount)
        p.groupsX = DivideUp(p.taskCount, DivideUp(p.taskCount, 65535u));
    return p;
}

uint32_t Params::DispatchZ() const
{
    return groupsX ? DivideUp(taskCount, groupsX) : 0;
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
            const auto world = TransformSphere(sphere, inst.world, inst.scale);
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
                if (p.frustumCull && !InFrustum(TransformSphere(m.boundingSphere, inst.world, inst.scale), frustum))
                    continue;
                ++result[2 * i];
                result[2 * i + 1] += m.triangleCount;
                ++result[2 * p.instanceCount + level];
                result[p.FeedbackWords(Capture::Counts) + i * p.maskWords + id / 32] |= 1u << (id % 32);
            }
        }
    }
    return result;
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
