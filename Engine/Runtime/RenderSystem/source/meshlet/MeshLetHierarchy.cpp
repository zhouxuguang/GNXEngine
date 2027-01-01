//
//  MeshLetHierarchy.cpp
//  GNXEngine
//

#include "meshlet/MeshLetBuilder.h"
#include "MeshLetBounds.h"
#include "Runtime/MathUtil/include/Sphere.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <utility>

NS_RENDERSYSTEM_BEGIN

namespace
{
using Node = MeshletHierarchyNode;

bool SetBoundsAxis(Node& node, int axis, double lo, double hi)
{
    const float center = static_cast<float>(std::midpoint(lo, hi));
    // 以实际存储的中心求半尺寸，向外修正舍入，避免边界几何被误剔除。
    const double half = std::max(center - lo, hi - center);
    if (half > std::numeric_limits<float>::max())
        return false;
    float extent = static_cast<float>(half);
    if (double(center) - extent > lo || double(center) + extent < hi)
        extent = std::nextafter(extent, std::numeric_limits<float>::infinity());
    node.boundsCenter[axis] = center;
    node.boundsExtent[axis] = extent;
    return std::isfinite(extent);
}

bool SetLeafBounds(Node& leaf, const MeshletFileData& data, const MeshletGroupPart& part)
{
    // 空间剔除只覆盖本切片的实际几何，跨页时不能直接使用整组的包围盒。
    MeshletBounds box;
    for (uint32_t i = 0; i < part.meshletCount; ++i)
        box.Include(data.clusters[part.firstMeshlet + i].bounds);

    for (int axis = 0; axis < 3; ++axis)
        if (!SetBoundsAxis(leaf, axis, box.lower[axis], box.upper[axis]))
            return false;
    return true;
}

// §4.5.2 只合并有效子节点。内部节点不引用切片，也不持有页请求。
bool MergeChildren(Node& parent, std::span<const Node> nodes, size_t childCount)
{
    const std::span children(parent.childNodeIndices, childCount);
    for (int axis = 0; axis < 3; ++axis)
    {
        double lo = std::numeric_limits<double>::infinity(), hi = -lo;
        for (uint32_t index : children)
        {
            const Node& child = nodes[index];
            const double center = child.boundsCenter[axis], extent = child.boundsExtent[axis];
            lo = std::min(lo, center - extent);
            hi = std::max(hi, center + extent);
        }
        if (!SetBoundsAxis(parent, axis, lo, hi))
            return false;
    }

    mathutil::Sphered merged;
    for (uint32_t index : children)
    {
        const Node& child = nodes[index];
        parent.maxParentLodError = std::max(parent.maxParentLodError, child.maxParentLodError);
        const auto& s = child.lodSphereBounds;
        const mathutil::Sphered sphere({s[0], s[1], s[2]}, s[3]);
        merged = index == children.front() ? sphere : mathutil::Sphered::Merge(merged, sphere);
    }

    // 球心转成 float 后重新求包含所有子球的半径，不能只把合并结果截断为 float。
    auto& bounds = parent.lodSphereBounds;
    bounds[0] = static_cast<float>(merged.mCenter.x);
    bounds[1] = static_cast<float>(merged.mCenter.y);
    bounds[2] = static_cast<float>(merged.mCenter.z);
    float radius = 0;
    for (uint32_t index : children)
    {
        const auto& s = nodes[index].lodSphereBounds;
        const double distance = std::sqrt(meshlet_detail::DistanceSquared(bounds, s));
        const double childRadius = s[3];
        const double required = distance + childRadius;
        if (required > std::numeric_limits<float>::max())
            return false;
        // 尺度相差很大时，连 double 加法也可能舍去较小项。先减较大项再检查余量。
        float enclosing = static_cast<float>(required);
        if (double(enclosing) - std::max(distance, childRadius) < std::min(distance, childRadius))
            enclosing = std::nextafter(enclosing, std::numeric_limits<float>::infinity());
        radius = std::max(radius, enclosing);
    }
    bounds[3] = radius;
    return std::isfinite(radius);
}

void SortLeafIndices(std::span<const Node> leaves, std::span<uint32_t> indices)
{
    MeshletBounds centers;
    for (uint32_t i : indices)
        centers.Include(leaves[i].boundsCenter);

    // 选择 AABB 中心跨度最大的轴。跨度相同按 X、Y、Z 优先，中心重合按原切片号排序。
    auto spread = [&](int axis) { return double(centers.upper[axis]) - centers.lower[axis]; };
    int axis = 0;
    for (int i = 1; i < 3; ++i)
        if (spread(i) > spread(axis))
            axis = i;
    std::sort(indices.begin(), indices.end(), [&](uint32_t a, uint32_t b) {
        const float x = leaves[a].boundsCenter[axis], y = leaves[b].boundsCenter[axis];
        return x != y ? x < y : leaves[a].groupPartIndex < leaves[b].groupPartIndex;
    });
}

uint32_t BuildSubtree(std::span<const Node> leaves, std::span<uint32_t> indices, std::vector<Node>& nodes)
{
    Node node;
    if (indices.size() == 1)
    {
        node = leaves[indices.front()];
    }
    else
    {
        SortLeafIndices(leaves, indices);
        const size_t count = std::min<size_t>(Node::kMaxChildren, indices.size());
        const size_t base = indices.size() / count, extra = indices.size() % count;
        for (size_t i = 0; i < count; ++i)
        {
            const size_t size = base + (i < extra);
            const uint32_t child = BuildSubtree(leaves, indices.first(size), nodes);
            if (child == Node::kInvalidIndex)
                return Node::kInvalidIndex;
            node.childNodeIndices[i] = child;
            indices = indices.subspan(size);
        }
        if (!MergeChildren(node, nodes, count))
            return Node::kInvalidIndex;
    }

    // 递归区间属于当前 LOD，返回值必须是整个层次缓冲中的真实下标。
    const auto index = static_cast<uint32_t>(nodes.size());
    nodes.push_back(node);
    return index;
}
} // namespace

bool MeshletBuilder::BuildHierarchyLeaves(const MeshletFileData& data, HierarchyLeavesByLOD& outLeaves)
{
    if (!data.HasValidPageLayout() || (!data.meshlets.empty() && !data.HasValidClusterHierarchy()))
        return false;

    HierarchyLeavesByLOD leaves(data.lodCount);
    const auto& parts = data.groupParts;
    for (size_t begin = 0; begin < parts.size();)
    {
        // §4.4.2 保证同组切片连续且每页一片。每片都要请求整组的逻辑页。
        const auto& first = parts[begin];
        size_t end = begin + 1;
        while (end < parts.size() && parts[end].groupIndex == first.groupIndex)
            ++end;

        const auto& group = data.groups[first.groupIndex];
        auto& level = leaves[first.lodLevel];
        for (size_t i = begin; i < end; ++i)
        {
            const auto& part = parts[i];
            auto& leaf = level.emplace_back();
            leaf.groupPartIndex = static_cast<uint32_t>(i);
            leaf.pageClusterOffset = part.firstMeshlet - data.pages[part.pageIndex].firstMeshlet;
            leaf.numClusters = static_cast<uint16_t>(part.meshletCount);
            leaf.requestPageBegin = first.pageIndex;
            leaf.requestPageCount = static_cast<uint16_t>(end - begin);
            std::copy_n(group.parentLodBounds.GetPtr(), 4, leaf.lodSphereBounds);
            leaf.maxParentLodError = group.parentLodError;
            if (!SetLeafBounds(leaf, data, part))
                return false;
        }
        begin = end;
    }
    outLeaves.swap(leaves);
    return true;
}

bool MeshletBuilder::BuildHierarchyByLOD(const MeshletFileData& data, MeshletHierarchy& outHierarchy)
{
    HierarchyLeavesByLOD leaves;
    if (!BuildHierarchyLeaves(data, leaves))
        return false;

    // 均分时，第 d 层有至多 4^d 个内部节点。先给每个分支一个叶节点，
    // 每多分到一个叶节点，才需要把对应分支展开。提前检查全局索引并一次分配。
    uint64_t nodeCount = data.groupParts.size();
    for (const auto& level : leaves)
        for (uint64_t width = 1; width < level.size(); width *= Node::kMaxChildren)
            nodeCount += std::min(width, level.size() - width);
    if (nodeCount > Node::kInvalidIndex)
        return false;

    MeshletHierarchy hierarchy;
    hierarchy.nodes.reserve(static_cast<size_t>(nodeCount));
    hierarchy.lodRoots.reserve(leaves.size());
    std::vector<uint32_t> indices;
    for (const auto& level : leaves)
    {
        indices.resize(level.size());
        std::iota(indices.begin(), indices.end(), 0u);
        const uint32_t root = BuildSubtree(level, indices, hierarchy.nodes);
        if (root == Node::kInvalidIndex)
            return false;
        hierarchy.lodRoots.push_back(root);
    }
    outHierarchy = std::move(hierarchy);
    return true;
}

NS_RENDERSYSTEM_END
