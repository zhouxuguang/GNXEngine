//
//  MeshLetTreelet.cpp
//  GNXEngine
//
//  Karras & Aila, Fast Parallel Construction of High-Quality Bounding Volume Hierarchies
//  (HPG 2013), §3.1、§4。在离线构建器中按 LOD 优化，再转换成 MPG3 的四叉布局。
//

#include "MeshLetTreelet.h"

#include <array>
#include <bit>
#include <tbb/parallel_invoke.h>
#include <tbb/parallel_sort.h>

NS_RENDERSYSTEM_BEGIN

namespace meshlet_detail
{
namespace
{
using Node = MeshletHierarchyNode;
constexpr uint32_t kTreeletSize = 7;

struct MortonKey
{
    uint64_t code;
    uint32_t leaf;
};

// 每轴量化 20 位，最高位依次为 X、Y、Z。平面或直线模型在退化轴上取 0。
uint64_t MortonCode(const Node& leaf, const MeshletBounds& centers)
{
    constexpr uint32_t bins = 1u << kMortonAxisBits;
    uint32_t coord[3]{};
    for (int axis = 0; axis < 3; ++axis)
    {
        const double lo = centers.lower[axis];
        const double span = double(centers.upper[axis]) - lo;
        if (span > 0)
        {
            const double unit = (leaf.boundsCenter[axis] - lo) / span;
            coord[axis] = std::min(static_cast<uint32_t>(unit * bins), bins - 1);
        }
    }

    uint64_t code = 0;
    for (uint32_t bit = bins >> 1; bit != 0; bit >>= 1)
    {
        for (uint32_t value : coord)
        {
            code = (code << 1) | ((value & bit) != 0);
        }
    }
    return code;
}

// 临时二叉树只参与空间代价计算。用 double 算端点和面积，避免大坐标相减、相乘溢出。
struct Box
{
    double lo[3], hi[3];

    double Area() const
    {
        const double x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
        return 2 * (x * y + y * z + z * x);
    }
};

Box UnionBox(const Box& a, const Box& b)
{
    Box result;
    for (int i = 0; i < 3; ++i)
    {
        result.lo[i] = std::min(a.lo[i], b.lo[i]);
        result.hi[i] = std::max(a.hi[i], b.hi[i]);
    }
    return result;
}

struct BinaryNode
{
    Box box;
    uint32_t left, right;
    uint32_t leafCount = 1;
    uint32_t height = 0;
};

using Tree = std::vector<BinaryNode>;

BinaryNode Join(const Tree& tree, uint32_t left, uint32_t right)
{
    const auto& a = tree[left];
    const auto& b = tree[right];
    return {UnionBox(a.box, b.box), left, right, a.leafCount + b.leafCount, 1 + std::max(a.height, b.height)};
}

// 按首尾最高不同位划分公共前缀。相同 Morton 码继续比较有序的原始叶编号。
uint32_t BuildRadixTree(Tree& tree, std::span<const MortonKey> keys)
{
    if (keys.size() == 1)
    {
        return keys.front().leaf;
    }

    const uint64_t bit = std::bit_floor(keys.front().code ^ keys.back().code);
    const uint32_t tieBit = std::bit_floor(keys.front().leaf ^ keys.back().leaf);
    const auto split = std::partition_point(keys.begin(), keys.end(), [=](const MortonKey& key)
    {
        return bit ? (key.code & bit) == 0 : (key.leaf & tieBit) == 0;
    });
    const size_t count = split - keys.begin();
    const uint32_t left = BuildRadixTree(tree, keys.first(count));
    const uint32_t right = BuildRadixTree(tree, keys.subspan(count));
    tree.push_back(Join(tree, left, right));
    return static_cast<uint32_t>(tree.size() - 1);
}

// 用左右子节点替换当前项，保持其余子树的相对顺序。
void ExpandChild(const Tree& tree, std::span<uint32_t> ids, uint32_t count, uint32_t index)
{
    const auto& node = tree[ids[index]];
    std::move_backward(ids.begin() + index + 1, ids.begin() + count, ids.begin() + count + 1);
    ids[index] = node.left;
    ids[index + 1] = node.right;
}

struct Treelet
{
    uint32_t leaves[kTreeletSize];
    uint32_t internal[kTreeletSize - 1];
};

// §4.1 调用方保证子树至少有七个叶节点。每次展开表面积最大的内部节点。
Treelet FormTreelet(const Tree& tree, uint32_t root)
{
    Treelet result{};
    result.leaves[0] = root;
    for (uint32_t count = 1; count < kTreeletSize; ++count)
    {
        uint32_t best = 0;
        double bestArea = -1;
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto& node = tree[result.leaves[i]];
            if (node.leafCount > 1 && node.box.Area() > bestArea)
            {
                best = i;
                bestArea = node.box.Area();
            }
        }
        result.internal[count - 1] = result.leaves[best];
        ExpandChild(tree, result.leaves, count, best);
    }
    return result;
}

// §4.3 算法 2。每个叶节点只记录一个切片及其所属整组的页请求，不能合并切片。
// 因此式 (2) 中七棵边界子树的代价之和恒定，去掉常量和公共系数后只需求内部节点面积和。
void Restructure(Tree& tree, uint32_t root)
{
    const Treelet part = FormTreelet(tree, root);
    constexpr uint32_t full = (1u << kTreeletSize) - 1;
    Box box[full + 1];
    double cost[full + 1];
    uint32_t split[full + 1];

    // 真子集的掩码总比原集合小，按掩码升序即可复用已经求出的最优解。
    for (uint32_t mask = 1; mask <= full; ++mask)
    {
        const uint32_t rest = mask & (mask - 1);
        if (rest == 0)
        {
            box[mask] = tree[part.leaves[std::countr_zero(mask)]].box;
            cost[mask] = 0;
            continue;
        }
        box[mask] = UnionBox(box[rest], box[mask ^ rest]);
        double best = std::numeric_limits<double>::infinity();
        // 最低位固定在左侧，每个非空二分只计算一次。
        for (uint32_t right = rest; right != 0; right = (right - 1) & rest)
        {
            const uint32_t left = mask ^ right;
            const double candidate = cost[left] + cost[right];
            if (candidate < best)
            {
                best = candidate;
                split[mask] = left;
            }
        }
        cost[mask] = best + box[mask].Area();
    }

    double previous = 0;
    for (uint32_t index : part.internal)
    {
        previous += tree[index].box.Area();
    }
    if (cost[full] >= previous)
    {
        return;
    }

    // 只复用本次展开的六个内部节点。根编号不变，边界子树及其切片完全不动。
    uint32_t next = 0;
    auto rebuild = [&](auto&& self, uint32_t mask) -> uint32_t
    {
        if (std::has_single_bit(mask))
        {
            return part.leaves[std::countr_zero(mask)];
        }
        const uint32_t index = part.internal[next++];
        const uint32_t left = self(self, split[mask]);
        const uint32_t right = self(self, mask ^ split[mask]);
        tree[index] = Join(tree, left, right);
        return index;
    };
    rebuild(rebuild, full);
}

// 两个子树占用互不相交的节点。等待两边完成后才能在父节点重构，避免并发读写同一个 treelet。
template <typename Visit>
void VisitChildren(const Tree& tree, const BinaryNode& node, Visit visit)
{
    constexpr uint32_t minTaskLeaves = 128;
    if (std::min(tree[node.left].leafCount, tree[node.right].leafCount) >= minTaskLeaves)
    {
        tbb::parallel_invoke(
            [&]()
            {
                visit(node.left);
            },
            [&]()
            {
                visit(node.right);
            });
    }
    else
    {
        visit(node.left);
        visit(node.right);
    }
}

void Optimize(Tree& tree, uint32_t root, uint32_t threshold, uint32_t depth)
{
    auto& node = tree[root];
    if (node.leafCount < threshold)
    {
        return;
    }
    VisitChildren(tree, node, [&](uint32_t child)
    {
        Optimize(tree, child, threshold, depth + 1);
    });
    node.height = 1 + std::max(tree[node.left].height, tree[node.right].height);
    // 一轮局部重排最多将边界子树从深度 1 移至 6，给极端偏斜的输入保留栈深上限。
    if (depth + node.height + (kTreeletSize - 2) <= kMaxLODDepth)
    {
        Restructure(tree, root);
    }
}

// MPG3 适配。每四层需要一次 GPU 调度。自底向上比较合法的四叉展开方式，
// 优先降低最大深度，深度相同时选择内部节点表面积之和较小的方案。
using Children = std::array<uint32_t, Node::kMaxChildren>;

struct WidePlan
{
    Children children{};
    uint32_t height = 0;
    double cost = 0;
};

void PlanWideTree(const Tree& tree, uint32_t root, std::span<WidePlan> plans)
{
    const auto& node = tree[root];
    if (node.leafCount == 1)
    {
        return;
    }
    VisitChildren(tree, node, [&](uint32_t child)
    {
        PlanWideTree(tree, child, plans);
    });

    auto& best = plans[root];
    const uint32_t limit = std::min(node.leafCount, Node::kMaxChildren);
    // 从两个子节点出发再展开至多两次，最多五种划分。按从左到右的顺序展开以免重复。
    auto consider = [&](auto&& self, Children ids, uint32_t count, uint32_t first) -> void
    {
        if (count < limit)
        {
            for (uint32_t i = first; i < count; ++i)
            {
                if (tree[ids[i]].leafCount > 1)
                {
                    Children next = ids;
                    ExpandChild(tree, next, count, i);
                    self(self, next, count + 1, i);
                }
            }
            return;
        }

        uint32_t height = 0;
        double cost = node.box.Area();
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto& child = plans[ids[i]];
            height = std::max(height, child.height + 1);
            cost += child.cost;
        }
        if (best.height == 0 || height < best.height || (height == best.height && cost < best.cost))
        {
            best = {ids, height, cost};
        }
    };
    consider(consider, {node.left, node.right}, 2, 0);
}

// 总树写先序，分层树写后序。初始二叉树的叶下标就是原切片在本层的序号。
uint32_t Emit(const Tree& tree, std::span<const WidePlan> plans, uint32_t root,
              std::span<const Node> leaves, std::vector<Node>& nodes, bool rootFirst)
{
    const uint32_t index = static_cast<uint32_t>(nodes.size());
    if (root < leaves.size())
    {
        nodes.push_back(leaves[root]);
        return index;
    }
    if (rootFirst)
    {
        nodes.emplace_back();
    }
    Node node;
    const uint32_t count = std::min(tree[root].leafCount, Node::kMaxChildren);
    for (uint32_t i = 0; i < count; ++i)
    {
        node.childNodeIndices[i] = Emit(tree, plans, plans[root].children[i], leaves, nodes, rootFirst);
    }
    if (rootFirst)
    {
        nodes[index] = node;
        return index;
    }
    nodes.push_back(node);
    return static_cast<uint32_t>(nodes.size() - 1);
}

// Morton 排序的临时存储在局部重构和四叉布局规划前即可释放。
uint32_t BuildLBVH(Tree& tree, std::span<const Node> leaves)
{
    MeshletBounds centers;
    for (const auto& leaf : leaves)
    {
        centers.Include(leaf.boundsCenter);
    }

    tree.reserve(2 * leaves.size() - 1);
    std::vector<MortonKey> keys;
    keys.reserve(leaves.size());
    for (const Node& leaf : leaves)
    {
        keys.push_back({MortonCode(leaf, centers), static_cast<uint32_t>(tree.size())});
        auto& box = tree.emplace_back().box;
        for (int axis = 0; axis < 3; ++axis)
        {
            const double center = leaf.boundsCenter[axis];
            box.lo[axis] = center - leaf.boundsExtent[axis];
            box.hi[axis] = center + leaf.boundsExtent[axis];
        }
    }
    tbb::parallel_sort(keys.begin(), keys.end(), [](const MortonKey& a, const MortonKey& b)
    {
        return a.code != b.code ? a.code < b.code : a.leaf < b.leaf;
    });
    return BuildRadixTree(tree, keys);
}
} // namespace

uint32_t AppendLODTree(std::span<const Node> leaves, std::vector<Node>& nodes, bool rootFirst)
{
    if (leaves.size() == 1)
    {
        nodes.push_back(leaves.front());
        return static_cast<uint32_t>(nodes.size() - 1);
    }
    Tree tree;
    const uint32_t root = BuildLBVH(tree, leaves);
    // §4.6 每轮自底向上重构，三轮的最少叶节点数分别为 7、14、28。
    for (uint32_t pass = 0; pass < 3 && (kTreeletSize << pass) <= leaves.size(); ++pass)
    {
        Optimize(tree, root, kTreeletSize << pass, 0);
    }
    std::vector<WidePlan> plans(tree.size());
    PlanWideTree(tree, root, plans);
    return Emit(tree, plans, root, leaves, nodes, rootFirst);
}
} // namespace meshlet_detail

NS_RENDERSYSTEM_END
