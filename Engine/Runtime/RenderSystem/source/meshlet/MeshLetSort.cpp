//
//  MeshLetSort.cpp
//  GNXEngine
//
//  虚拟几何构建 4.4.1：在分配页之前排列簇组和组内三角形簇。
//

#include "meshlet/MeshLetBuilder.h"
#include "meshlet/MeshLetFile.h"
#include "meshoptimizer.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <unordered_map>
#include <utility>

NS_RENDERSYSTEM_BEGIN

namespace
{
// §4.4.1 使用实际几何 AABB 的中心。旧数据没有保存包围盒，按需重建。
struct SortMeshlet
{
    uint32_t index;
    MeshletBounds bounds;
};

struct SortGroup
{
    MeshletBounds bounds;
    std::vector<SortMeshlet> children;
};

// meshoptimizer 在当前中心点集的包围立方体内按每轴 10 位生成 Morton 码。
// 稳定基数排序返回旧下标到新下标的映射，同码时保留输入顺序。
template <typename T>
void SortByMorton(std::vector<T>& items)
{
    if (items.size() < 2)
        return;

    std::vector<float> centers;
    centers.reserve(items.size() * 3);
    for (const auto& item : items)
    {
        for (int axis = 0; axis < 3; ++axis)
            centers.push_back(std::midpoint(item.bounds.lower[axis], item.bounds.upper[axis]));
    }

    std::vector<unsigned int> remap(items.size());
    meshopt_spatialSortRemap(remap.data(), centers.data(), items.size(), 3 * sizeof(float));

    std::vector<T> sorted(items.size());
    for (size_t i = 0; i < items.size(); ++i)
        sorted[remap[i]] = std::move(items[i]);
    items.swap(sorted);
}
} // namespace

bool MeshletBuilder::SortMeshletsForPaging(MeshletFileData& data)
{
    const size_t count = data.meshlets.size();
    const bool partitioned = !data.meshletPartitions.empty();
    const bool hasClusters = data.HasClusterData();
    if (hasClusters && !data.HasValidClusterHierarchy())
        return false;
    if (data.lodMeshletOffsets.size() != data.lodCount ||
        data.lodMeshletCounts.size() != data.lodCount ||
        data.vertexPositions.size() % 3 != 0 ||
        (partitioned && data.meshletPartitions.size() != count) ||
        (!partitioned && data.numPartitions != 0) ||
        count > UINT32_MAX || data.meshletVertices.size() > UINT32_MAX ||
        data.meshletTriangles.size() > UINT32_MAX)
        return false;

    MeshletFileData sorted;
    sorted.lodCount = data.lodCount;
    sorted.lodMeshletCounts = data.lodMeshletCounts;
    sorted.lodMeshletOffsets.resize(data.lodCount);
    sorted.meshlets.reserve(count);
    sorted.meshletVertices.reserve(data.meshletVertices.size());
    sorted.meshletTriangles.reserve(data.meshletTriangles.size());
    if (partitioned)
        sorted.meshletPartitions.reserve(count);
    std::vector<uint32_t> groupRemap(data.groups.size());
    sorted.clusters.reserve(data.clusters.size());
    sorted.groups.reserve(data.groups.size());

    std::vector<bool> visited(count);
    for (uint32_t lod = data.lodCount; lod-- > 0;)
    {
        const size_t start = data.lodMeshletOffsets[lod];
        const size_t size = data.lodMeshletCounts[lod];
        if (start > count || size > count - start)
            return false;
        sorted.lodMeshletOffsets[lod] = sorted.GetMeshletCount();

        // 兼容旧数据中各层独立编号的 METIS 分区。
        // 按首次出现的顺序组建数组，避免哈希表迭代顺序影响同码组。
        std::unordered_map<uint32_t, size_t> groupIndices;
        std::vector<SortGroup> groups;
        for (size_t i = start; i < start + size; ++i)
        {
            if (visited[i])
                return false;
            visited[i] = true;

            const Meshlet& m = data.meshlets[i];
            if (m.vertexCount == 0 ||
                uint64_t(m.vertexOffset) + m.vertexCount > data.meshletVertices.size() ||
                uint64_t(m.triangleOffset) + m.triangleCount > data.meshletTriangles.size())
                return false;

            SortMeshlet child{static_cast<uint32_t>(i), {}};
            if (hasClusters)
                child.bounds = data.clusters[i].bounds;
            else
            {
                for (uint32_t v = 0; v < m.vertexCount; ++v)
                {
                    const size_t vertex = data.meshletVertices[m.vertexOffset + v];
                    if (vertex >= data.vertexPositions.size() / 3)
                        return false;
                    const float* p = data.vertexPositions.data() + vertex * 3;
                    if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]))
                        return false;
                    child.bounds.Include(p);
                }
            }

            const uint32_t partition = partitioned ? data.meshletPartitions[i] : 0;
            auto [it, inserted] = groupIndices.try_emplace(partition, groups.size());
            if (inserted)
                groups.emplace_back();
            SortGroup& group = groups[it->second];
            group.bounds.Include(child.bounds);
            group.children.push_back(child);
        }

        SortByMorton(groups);
        for (SortGroup& group : groups)
        {
            SortByMorton(group.children);
            if (hasClusters)
            {
                const uint32_t oldId = data.clusters[group.children.front().index].memberOfGroup;
                const MeshletGroup& old = data.groups[oldId];
                groupRemap[oldId] = static_cast<uint32_t>(sorted.groups.size());
                MeshletGroup& dst = sorted.groups.emplace_back();
                dst.lodLevel = lod;
                dst.bounds = old.bounds;
                dst.parentLodError = old.parentLodError;
                dst.parentLodBounds = old.parentLodBounds;
                dst.children.reserve(old.children.size());
                dst.parents.reserve(old.parents.size());
            }
            for (const SortMeshlet& child : group.children)
            {
                // 将描述符和两段几何索引一起搬移，保留簇内索引与共享顶点池。
                const Meshlet& src = data.meshlets[child.index];
                Meshlet dst = src;
                dst.vertexOffset = static_cast<uint32_t>(sorted.meshletVertices.size());
                dst.triangleOffset = static_cast<uint32_t>(sorted.meshletTriangles.size());
                const auto vertices = data.meshletVertices.begin() + src.vertexOffset;
                const auto triangles = data.meshletTriangles.begin() + src.triangleOffset;
                sorted.meshletVertices.insert(sorted.meshletVertices.end(), vertices, vertices + src.vertexCount);
                sorted.meshletTriangles.insert(sorted.meshletTriangles.end(), triangles, triangles + src.triangleCount);
                sorted.meshlets.push_back(dst);
                if (hasClusters)
                {
                    sorted.clusters.push_back(data.clusters[child.index]);
                    sorted.clusters.back().memberOfGroup = groupRemap[data.clusters[child.index].memberOfGroup];
                    sorted.groups.back().children.push_back(sorted.GetMeshletCount() - 1);
                }
                if (partitioned)
                    sorted.meshletPartitions.push_back(sorted.numPartitions);
            }
            if (partitioned)
                ++sorted.numPartitions;
        }
    }

    if (sorted.meshlets.size() != count ||
        sorted.meshletVertices.size() != data.meshletVertices.size() ||
        sorted.meshletTriangles.size() != data.meshletTriangles.size())
        return false;

    // 粗簇先于生成它的细组写入，必须等所有组号确定后再重建反向边。
    for (uint32_t id = 0; id < sorted.clusters.size(); ++id)
    {
        uint32_t& source = sorted.clusters[id].generatedByGroup;
        if (source == kInvalidMeshletGroup)
            continue;
        source = groupRemap[source];
        sorted.groups[source].parents.push_back(id);
    }
    sorted.vertexPositions.swap(data.vertexPositions);
    sorted.vertexAttributes.swap(data.vertexAttributes);
    sorted.vertexAttributeCount = data.vertexAttributeCount;
    data = std::move(sorted);
    return true;
}

NS_RENDERSYSTEM_END
