//
//  MeshLetHierarchy.cpp
//  GNXEngine
//

#include "meshlet/MeshLetBuilder.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

NS_RENDERSYSTEM_BEGIN

namespace
{
void SetLeafBounds(MeshletHierarchyNode& leaf, const MeshletFileData& data, const MeshletGroupPart& part)
{
    // 空间剔除只覆盖本切片的实际几何，跨页时不能直接使用整组的包围盒。
    MeshletBounds box;
    for (uint32_t i = 0; i < part.meshletCount; ++i)
        box.Include(data.clusters[part.firstMeshlet + i].bounds);

    for (int axis = 0; axis < 3; ++axis)
    {
        const float lo = box.lower[axis], hi = box.upper[axis];
        const float center = std::midpoint(lo, hi);
        // 以实际存储的中心求半尺寸，向外修正舍入，避免边界几何被误剔除。
        float extent = std::max(center - lo, hi - center);
        if (double(center) - extent > lo || double(center) + extent < hi)
            extent = std::nextafter(extent, std::numeric_limits<float>::infinity());
        leaf.boundsCenter[axis] = center;
        leaf.boundsExtent[axis] = extent;
    }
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
            SetLeafBounds(leaf, data, part);
        }
        begin = end;
    }
    outLeaves.swap(leaves);
    return true;
}

NS_RENDERSYSTEM_END
