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
#include <numeric>
#include <utility>

NS_RENDERSYSTEM_BEGIN

namespace
{
// §4.4.1 使用簇和簇组实际几何的 AABB 中心。
struct SortMeshlet
{
    uint32_t index;
    MeshletBounds bounds;
};

struct SortGroup
{
    uint32_t index;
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
    if (!data.HasValidClusterHierarchy())
        return false;

    const size_t count = data.meshlets.size();
    const bool partitioned = data.numPartitions != 0;
    MeshletFileData sorted;
    sorted.lodCount = data.lodCount;
    sorted.lodMeshletCounts = data.lodMeshletCounts;
    sorted.lodMeshletOffsets.resize(data.lodCount);
    sorted.meshlets.reserve(count);
    sorted.meshletVertices.reserve(data.meshletVertices.size());
    sorted.meshletTriangles.reserve(data.meshletTriangles.size());
    if (partitioned)
        sorted.meshletPartitions.reserve(count);
    std::vector<uint32_t> groupRemap(data.groups.size(), kInvalidMeshletGroup);
    sorted.clusters.reserve(data.clusters.size());
    sorted.groups.reserve(data.groups.size());

    for (uint32_t lod = data.lodCount; lod-- > 0;)
    {
        const size_t start = data.lodMeshletOffsets[lod];
        const size_t size = data.lodMeshletCounts[lod];
        sorted.lodMeshletOffsets[lod] = sorted.GetMeshletCount();

        // 先按物理顺序收集同层组及成员，稳定排序时同码两项保持输入顺序。
        // 每个组仅属于一个 LOD，组内排序结束后将临时下标改为全局新组号。
        std::vector<SortGroup> groups;
        for (size_t i = start; i < start + size; ++i)
        {
            const auto& cluster = data.clusters[i];
            const uint32_t oldId = cluster.memberOfGroup;
            auto& index = groupRemap[oldId];
            if (index == kInvalidMeshletGroup)
            {
                index = static_cast<uint32_t>(groups.size());
                groups.push_back({oldId, data.groups[oldId].bounds, {}});
                groups.back().children.reserve(data.groups[oldId].children.size());
            }
            groups[index].children.push_back({static_cast<uint32_t>(i), cluster.bounds});
        }

        SortByMorton(groups);
        for (SortGroup& group : groups)
        {
            SortByMorton(group.children);
            const MeshletGroup& old = data.groups[group.index];
            const auto newId = static_cast<uint32_t>(sorted.groups.size());
            groupRemap[group.index] = newId;
            MeshletGroup& newGroup = sorted.groups.emplace_back();
            newGroup.lodLevel = lod;
            newGroup.bounds = old.bounds;
            newGroup.parentLodError = old.parentLodError;
            newGroup.parentLodBounds = old.parentLodBounds;
            newGroup.children.reserve(old.children.size());
            newGroup.parents.reserve(old.parents.size());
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
                sorted.clusters.push_back(data.clusters[child.index]);
                sorted.clusters.back().memberOfGroup = newId;
                newGroup.children.push_back(sorted.GetMeshletCount() - 1);
                if (partitioned)
                    sorted.meshletPartitions.push_back(newId);
            }
        }
    }
    sorted.numPartitions = data.numPartitions;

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
