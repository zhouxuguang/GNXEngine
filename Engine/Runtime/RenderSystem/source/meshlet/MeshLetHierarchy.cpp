//
//  MeshLetHierarchy.cpp
//  GNXEngine
//

#include "meshlet/MeshLetBuilder.h"
#include "MeshLetBounds.h"
#include "MeshLetTreelet.h"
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

// 包围盒的每个轴和球半径都需覆盖中心偏移与子节点半尺寸之和。
// 尺度悬殊时，连 double 加法也会丢失较小项，先减去较大项再检查余量。
bool IncludeSpan(float& extent, double offset, double childExtent)
{
    const double larger = std::max(offset, childExtent), smaller = std::min(offset, childExtent);
    if (double(extent) - larger >= smaller)
        return true;
    const double required = larger + smaller;
    if (required > std::numeric_limits<float>::max())
        return false;
    extent = static_cast<float>(required);
    if (double(extent) - larger < smaller)
        extent = std::nextafter(extent, std::numeric_limits<float>::infinity());
    return std::isfinite(extent);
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
    float maxError = 0;
    for (uint32_t index : children)
    {
        const Node& child = nodes[index];
        maxError = std::max(maxError, child.maxParentLodError);
        const auto& s = child.lodSphereBounds;
        const mathutil::Sphered sphere({s[0], s[1], s[2]}, s[3]);
        merged = index == children.front() ? sphere : mathutil::Sphered::Merge(merged, sphere);
    }

    // 以实际存储的 float 中心检查包含关系，不让端点计算或球心舍入缩小包围体。
    auto& bounds = parent.lodSphereBounds;
    bounds[0] = static_cast<float>(merged.mCenter.x);
    bounds[1] = static_cast<float>(merged.mCenter.y);
    bounds[2] = static_cast<float>(merged.mCenter.z);
    bounds[3] = 0;
    for (uint32_t index : children)
    {
        const Node& child = nodes[index];
        for (int axis = 0; axis < 3; ++axis)
        {
            const double offset = std::abs(double(parent.boundsCenter[axis]) - child.boundsCenter[axis]);
            if (!IncludeSpan(parent.boundsExtent[axis], offset, child.boundsExtent[axis]))
                return false;
        }
        const auto& s = child.lodSphereBounds;
        const double distance = std::sqrt(meshlet_detail::DistanceSquared(bounds, s));
        if (!IncludeSpan(bounds[3], distance, s[3]))
            return false;
    }
    parent.maxParentLodError = maxError;
    return true;
}

bool ValidLeafBounds(const Node& leaf)
{
    for (int axis = 0; axis < 3; ++axis)
        if (!std::isfinite(leaf.boundsCenter[axis]) || !std::isfinite(leaf.boundsExtent[axis]) ||
            leaf.boundsExtent[axis] < 0 || !std::isfinite(leaf.lodSphereBounds[axis]))
            return false;
    // 最粗层的父级误差为正无穷，零误差同样有效。
    return std::isfinite(leaf.lodSphereBounds[3]) && leaf.lodSphereBounds[3] >= 0 &&
           leaf.maxParentLodError >= 0;
}

bool PropagateBounds(std::span<Node> nodes, std::span<const uint32_t> lodRoots, uint32_t rootIndex)
{
    const bool combined = rootIndex != Node::kInvalidIndex;
    if (nodes.empty())
        return !combined && lodRoots.empty();
    if (nodes.size() > Node::kInvalidIndex || lodRoots.empty())
        return false;

    // 分层树以各层根为入口，总树只有一个入口。其余节点必须恰好被一个父节点引用。
    std::vector<bool> linked(nodes.size());
    for (uint32_t root : lodRoots)
    {
        if (root >= nodes.size() || linked[root])
            return false;
        linked[root] = true;
    }
    if (combined)
    {
        if (rootIndex != 0 || linked[0] != (lodRoots.size() == 1))
            return false;
        std::fill(linked.begin(), linked.end(), false);
        linked[0] = true;
    }

    // 分层树按后序正向扫描，总树按逆后序反向扫描。读取子节点时它的三个属性都已就绪。
    for (size_t step = 0; step < nodes.size(); ++step)
    {
        const size_t index = combined ? nodes.size() - 1 - step : step;
        Node& node = nodes[index];
        size_t count = 0;
        for (uint32_t child : node.childNodeIndices)
        {
            if (child == Node::kInvalidIndex)
                continue;
            if (child >= nodes.size() || linked[child] || node.childNodeIndices[count] != child ||
                (combined ? child <= index : child >= index))
                return false;
            linked[child] = true;
            ++count;
        }
        if (count == 0)
        {
            if (!ValidLeafBounds(node))
                return false;
        }
        else if (count < 2 || !MergeChildren(node, nodes, count))
            return false;
    }
    return std::find(linked.begin(), linked.end(), false) == linked.end();
}

// §4.5.3.2 只有跨 LOD 的上层树按逻辑层数均分。层内的形状由 Morton 码和 SAH 决定。
struct LODSplit
{
    uint32_t levels;
    uint32_t count = std::min(levels, Node::kMaxChildren);

    uint32_t ChildSize(uint32_t i) const
    {
        return count == 0 ? 0 : levels / count + (i < levels % count);
    }
};

// 按物理切片顺序计算叶节点。校验时逐个对照文件中的叶节点，无需重排或重建整棵树。
template <typename OnLeaf>
bool WalkLeaves(const MeshletFileData& data, OnLeaf onLeaf)
{
    const auto& parts = data.groupParts;
    for (size_t begin = 0; begin < parts.size();)
    {
        // §4.4.2 保证同组切片连续且每页一片。每片都要请求整组的逻辑页。
        const auto& first = parts[begin];
        size_t end = begin + 1;
        while (end < parts.size() && parts[end].groupIndex == first.groupIndex)
            ++end;

        const auto& group = data.groups[first.groupIndex];
        for (size_t i = begin; i < end; ++i)
        {
            const auto& part = parts[i];
            Node leaf;
            leaf.groupPartIndex = static_cast<uint32_t>(i);
            leaf.pageClusterOffset = part.firstMeshlet - data.pages[part.pageIndex].firstMeshlet;
            leaf.numClusters = static_cast<uint16_t>(part.meshletCount);
            leaf.requestPageBegin = first.pageIndex;
            leaf.requestPageCount = static_cast<uint16_t>(end - begin);
            std::copy_n(group.parentLodBounds.GetPtr(), 4, leaf.lodSphereBounds);
            leaf.maxParentLodError = group.parentLodError;
            if (!SetLeafBounds(leaf, data, part) || !onLeaf(first.lodLevel, leaf))
                return false;
        }
        begin = end;
    }
    return true;
}
} // namespace

bool MeshletBuilder::BuildHierarchyLeaves(const MeshletFileData& data, HierarchyLeavesByLOD& outLeaves)
{
    if (!data.HasValidPageLayout() || (!data.meshlets.empty() && !data.HasValidClusterHierarchy()))
        return false;

    HierarchyLeavesByLOD leaves(data.lodCount);
    if (!WalkLeaves(data, [&](uint32_t lod, const Node& leaf) {
        leaves[lod].push_back(leaf);
        return true;
    }))
        return false;
    outLeaves.swap(leaves);
    return true;
}

bool MeshletFileData::HasValidHierarchy() const
{
    const auto& nodes = hierarchy.nodes;
    if (hierarchy.rootIndex != 0 || hierarchy.lodRoots.size() != lodCount ||
        nodes.size() > Node::kInvalidIndex || nodes.size() < groupParts.size() ||
        nodes.size() >= 2ull * groupParts.size() || !HasValidClusterHierarchy() || !HasValidPageLayout())
    {
        return false;
    }

    // 上层按逻辑 LOD 顺序进入各层根。进入单层后沿实际子索引检查，兼容旧版均分树。
    // 由深度上限、前向边和唯一访问共同约束文件中的不可信拓扑。
    std::vector<bool> visited(nodes.size());
    std::vector<uint32_t> leafForPart(groupParts.size(), Node::kInvalidIndex);
    auto visit = [&](auto&& self, uint32_t index, uint32_t lod, uint32_t levels, uint32_t depth) -> bool
    {
        if (index >= nodes.size() || visited[index] || depth > meshlet_detail::kMaxLODDepth)
        {
            return false;
        }
        visited[index] = true;
        const Node& node = nodes[index];
        if (levels == 1)
        {
            if (hierarchy.lodRoots[lod] != index)
            {
                return false;
            }
            levels = 0;
        }
        if (node.IsLeaf())
        {
            const uint32_t part = node.groupPartIndex;
            if (levels != 0 || part >= groupParts.size() || groupParts[part].lodLevel != lod ||
                leafForPart[part] != Node::kInvalidIndex || !ValidLeafBounds(node))
            {
                return false;
            }
            leafForPart[part] = index;
            return true;
        }

        const LODSplit split{levels};
        uint32_t count = 0;
        while (count < Node::kMaxChildren && node.childNodeIndices[count] != Node::kInvalidIndex)
        {
            ++count;
        }
        if (count < 2 || (levels != 0 && count != split.count))
        {
            return false;
        }

        Node expected;
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t child = node.childNodeIndices[i];
            const uint32_t size = split.ChildSize(i);
            if (child <= index || !self(self, child, lod, size, levels != 0 ? 0 : depth + 1))
            {
                return false;
            }
            expected.childNodeIndices[i] = child;
            lod += size;
        }
        // 空槽、物理页号、页请求及复算后的三个派生属性都必须匹配。
        return MergeChildren(expected, nodes, count) && node == expected;
    };
    if (!visit(visit, hierarchy.rootIndex, 0, lodCount, 0) ||
        std::find(visited.begin(), visited.end(), false) != visited.end())
    {
        return false;
    }

    return WalkLeaves(*this, [&](uint32_t, const Node& expected)
    {
        const uint32_t index = leafForPart[expected.groupPartIndex];
        return index != Node::kInvalidIndex && nodes[index] == expected;
    });
}

namespace
{
uint32_t BuildLODRange(const MeshletBuilder::HierarchyLeavesByLOD& leaves, uint32_t lod, uint32_t levels,
                       MeshletHierarchy& hierarchy)
{
    if (levels == 1)
    {
        const uint32_t root = meshlet_detail::AppendLODTree(leaves[lod], hierarchy.nodes, true);
        hierarchy.lodRoots.push_back(root);
        return root;
    }

    // 总树先写父节点，递归期间只保留下标，避免扩容令引用失效。
    const uint32_t index = static_cast<uint32_t>(hierarchy.nodes.size());
    hierarchy.nodes.emplace_back();
    const LODSplit split{levels};
    for (uint32_t i = 0; i < split.count; ++i)
    {
        const uint32_t size = split.ChildSize(i);
        const uint32_t child = BuildLODRange(leaves, lod, size, hierarchy);
        hierarchy.nodes[index].childNodeIndices[i] = child;
        lod += size;
    }
    return index;
}

// §4.6.2 空间排序后按切片反查最终叶节点。每个切片所在页都要能修复整组。
bool BuildHierarchyFixups(const MeshletFileData& data, MeshletHierarchy& hierarchy)
{
    const auto& parts = data.groupParts;
    std::vector<uint32_t> leafForPart(parts.size());
    uint64_t fixupCount = 0;
    for (uint32_t i = 0; i < hierarchy.nodes.size(); ++i)
    {
        const Node& node = hierarchy.nodes[i];
        if (node.IsLeaf())
        {
            leafForPart[node.groupPartIndex] = i;
            fixupCount += node.requestPageCount;
        }
    }
    if (fixupCount > UINT32_MAX)
    {
        return false;
    }

    hierarchy.pageFixups.reserve(static_cast<size_t>(fixupCount));
    hierarchy.pageFixupRanges.resize(data.pages.size());
    for (size_t partBegin = 0; partBegin < parts.size();)
    {
        // 同组切片连续且每页一片。常驻根页仍是修复目标，只从生效条件中排除。
        const Node& leaf = hierarchy.nodes[leafForPart[partBegin]];
        const size_t partEnd = partBegin + leaf.requestPageCount;
        const uint32_t pageBegin = std::max(leaf.requestPageBegin, data.GetRootPageCount());
        const uint32_t pageEnd = leaf.requestPageBegin + leaf.requestPageCount;
        const uint32_t pageCount = pageBegin < pageEnd ? pageEnd - pageBegin : 0;
        for (size_t i = partBegin; i < partEnd; ++i)
        {
            auto& range = hierarchy.pageFixupRanges[parts[i].pageIndex];
            if (range.count == 0)
            {
                range.start = static_cast<uint32_t>(hierarchy.pageFixups.size());
            }
            range.count += leaf.requestPageCount;
            for (size_t j = partBegin; j < partEnd; ++j)
            {
                hierarchy.pageFixups.push_back({pageCount ? pageBegin : 0, pageCount, leafForPart[j], parts[j].pageIndex});
            }
        }
        partBegin = partEnd;
    }
    return true;
}

bool BuildTrees(const MeshletFileData& data, MeshletHierarchy& outHierarchy, bool mergeLODs)
{
    // 二叉临时树和最终树都至多有 2N - 1 个节点，UINT32_MAX 留作无效下标。
    MeshletBuilder::HierarchyLeavesByLOD leaves;
    if (data.groupParts.size() > (uint64_t(Node::kInvalidIndex) + 1) / 2 ||
        !MeshletBuilder::BuildHierarchyLeaves(data, leaves))
    {
        return false;
    }

    MeshletHierarchy hierarchy;
    hierarchy.nodes.reserve(data.groupParts.size() + data.groupParts.size() / 2);
    hierarchy.lodRoots.reserve(leaves.size());
    if (mergeLODs && !leaves.empty())
    {
        hierarchy.rootIndex = BuildLODRange(leaves, 0, data.lodCount, hierarchy);
    }
    else
    {
        for (const auto& level : leaves)
        {
            hierarchy.lodRoots.push_back(meshlet_detail::AppendLODTree(level, hierarchy.nodes, false));
        }
    }
    if (!PropagateBounds(hierarchy.nodes, hierarchy.lodRoots, hierarchy.rootIndex))
    {
        return false;
    }
    if (mergeLODs && !BuildHierarchyFixups(data, hierarchy))
    {
        return false;
    }
    outHierarchy = std::move(hierarchy);
    return true;
}
} // namespace

bool MeshletBuilder::BuildHierarchyByLOD(const MeshletFileData& data, MeshletHierarchy& outHierarchy)
{
    return BuildTrees(data, outHierarchy, false);
}

bool MeshletBuilder::BuildHierarchy(const MeshletFileData& data, MeshletHierarchy& outHierarchy)
{
    return BuildTrees(data, outHierarchy, true);
}

bool MeshletBuilder::PropagateHierarchyBounds(MeshletHierarchy& hierarchy)
{
    // 已有树可能在合并到上层时才发现无效输入或浮点溢出。成功后再写回，保留原数组地址。
    auto updated = hierarchy.nodes;
    if (!PropagateBounds(updated, hierarchy.lodRoots, hierarchy.rootIndex))
        return false;
    std::copy(updated.begin(), updated.end(), hierarchy.nodes.begin());
    return true;
}

NS_RENDERSYSTEM_END
