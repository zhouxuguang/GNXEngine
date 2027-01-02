#pragma once

#include "meshlet/MeshLetFile.h"

NS_RENDERSYSTEM_BEGIN

namespace meshlet_detail
{
// Morton 码相同时以切片序号补足前缀。局部重构也遵守该深度上限，读盘时可限制递归深度。
inline constexpr uint32_t kMortonAxisBits = 20;
inline constexpr uint32_t kMaxLODDepth = 3 * kMortonAxisBits + std::numeric_limits<uint32_t>::digits;

// 追加一个非空 LOD。叶节点保留原始切片和页请求，内部节点的包围体由调用方统一回填。
uint32_t AppendLODTree(std::span<const MeshletHierarchyNode> leaves,
                       std::vector<MeshletHierarchyNode>& nodes, bool rootFirst);
}

NS_RENDERSYSTEM_END
