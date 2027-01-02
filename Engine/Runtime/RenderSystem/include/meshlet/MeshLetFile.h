//
//  MeshLetFile.h
//  GNXEngine
//
//  meshlet_gen 与运行时共享的文件布局。
//
//  文件格式（小端序）：
//  [Header]
//  1. uint32_t       vertexCount             顶点个数（所有 LOD 共享）
//  2. float[vc][3]   vertexPositions         顶点位置数据
//  3. uint32_t       lodCount                LOD 数量
//  [LOD 数组]
//  4. uint32_t[lodCount] lodMeshletOffsets   每个 LOD 第一个 meshlet 的索引
//  5. uint32_t[lodCount] lodMeshletCounts    每个 LOD 的 meshlet 数量
//  [Meshlet 数据]
//  6. uint32_t       totalMeshletCount       所有 LOD 的 meshlet 总数
//  7. Meshlet[totalMeshletCount]             meshlet 平坦数组
//  8. uint32_t       totalVerticesCount      meshlet 顶点索引总数
//  9. uint32_t[tvc]  meshletVertices         顶点索引平坦数组
//  10. uint32_t      totalTrianglesCount     三角形索引总数
//  11. uint32_t[ttc] meshletTriangles        打包三角形索引平坦数组
//  12. uint32_t      numPartitions           分组数（0 表示无分区表）
//  13. uint32_t[totalMeshletCount] meshletPartitions（仅 numPartitions > 0）
//  [分页元数据，必须存在]
//  14. "MPG3" 文件版本标识。页容量和根页数上限见下方常量
//  15. uint32_t pageCount, MeshletPage[pageCount]
//  16. uint32_t partCount, MeshletGroupPart[partCount]
//  [簇与簇组，§4.2.1]
//  17. uint32_t vertexAttributeCount, float[vertexCount][vertexAttributeCount]
//  18. MeshletCluster[totalMeshletCount]
//  19. uint32_t groupCount，每组依次存 lodLevel、bounds、parentLodError、
//      parentLodBounds、带 uint32_t 数量前缀的 children 和 parents 全局簇 ID 数组。
//  [四叉 BVH，§4.5.2、§4.5.3]
//  20. uint32_t rootIndex，总根固定为 0
//  21. uint32_t[lodCount] lodRoots，按逻辑 LOD 从细到粗排列
//  22. uint32_t nodeCount, MeshletHierarchyNode[nodeCount]，每个节点 80 字节
//

#ifndef GNXENGINE_MESHLET_FILE_INCLUDE_H
#define GNXENGINE_MESHLET_FILE_INCLUDE_H

#include <algorithm>
#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>
#include <string>
#include <type_traits>

#include "MeshLetCommon.h"

NS_RENDERSYSTEM_BEGIN

inline constexpr uint32_t kMeshletRootPageBytes = 32 * 1024;
inline constexpr uint32_t kMeshletStreamingPageBytes = 128 * 1024;
inline constexpr uint32_t kMeshletMaxRootPages = 2;

constexpr uint32_t MeshletPageCapacity(uint32_t pageIndex)
{
    return pageIndex < kMeshletMaxRootPages ? kMeshletRootPageBytes : kMeshletStreamingPageBytes;
}

// 按图 4.10 的页内布局预算。局部顶点直接存 float3，无需再存全局顶点索引。
// 可选属性按每顶点 float 个数计费，每个三角形的三个局部索引占一个 uint32_t。
constexpr uint64_t MeshletStorageBytes(const Meshlet& meshlet, uint32_t vertexAttributeCount = 0)
{
    return sizeof(Meshlet) + uint64_t(meshlet.vertexCount) * (sizeof(MeshletVertex) + sizeof(float) * vertexAttributeCount)
         + uint64_t(meshlet.triangleCount) * sizeof(uint32_t);
}

struct MeshletBounds
{
    float lower[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
    float upper[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };

    void Include(const float* position)
    {
        for (int axis = 0; axis < 3; ++axis)
        {
            lower[axis] = std::min(lower[axis], position[axis]);
            upper[axis] = std::max(upper[axis], position[axis]);
        }
    }

    void Include(const MeshletBounds& bounds)
    {
        Include(bounds.lower);
        Include(bounds.upper);
    }

    bool operator==(const MeshletBounds&) const = default;
};

// 与 meshlets 一一对应。几何范围和 lodError 保留在 64 字节 GPU 描述符中。
// 同一批父簇共享 lodBounds，但重新分组后可以有不同的 memberOfGroup。
struct MeshletCluster
{
    MeshletBounds bounds;
    mathutil::Vector4f lodBounds;
    uint32_t memberOfGroup = kInvalidMeshletGroup;
    uint32_t generatedByGroup = kInvalidMeshletGroup; // LOD0 没有生成组
};

// 对应nanite的cluster group
struct MeshletGroup
{
    uint32_t lodLevel = 0;
    MeshletBounds bounds;                  // children 实际几何 AABB 的并集
    float parentLodError = std::numeric_limits<float>::infinity();
    mathutil::Vector4f parentLodBounds;
    std::vector<uint32_t> children;         // 本层成员，1～32 个
    std::vector<uint32_t> parents;          // 本组简化后生成的下一层簇，根组为空
};

// 两个范围都使用全局数组下标。页号为 pages 数组下标，前两页为根页。
// usedBytes 只计算将来要放入 GPU 页的几何数据，页表和组切片存放在页外。
struct MeshletPage
{
    uint32_t firstMeshlet;
    uint32_t meshletCount;
    uint32_t firstPart;
    uint32_t partCount;
    uint32_t usedBytes;

    bool operator==(const MeshletPage&) const = default;
};

// 同一组在一个页上的最大连续区间。页内起点 = firstMeshlet - page.firstMeshlet。
struct MeshletGroupPart
{
    uint32_t groupIndex;
    uint32_t pageIndex;
    uint32_t lodLevel;
    uint32_t firstMeshlet;
    uint32_t meshletCount;

    bool operator==(const MeshletGroupPart&) const = default;
};

// §4.5.2 四叉 BVH。内部节点和叶节点共用 5 个 16 字节块，文件中的物理页号必须无效。
struct alignas(16) MeshletHierarchyNode
{
    static constexpr uint32_t kMaxChildren = 4;
    static constexpr uint32_t kInvalidIndex = UINT32_MAX;

    // 叶节点取所属组的父级 LOD 球和误差，内部节点合并子球并取最大误差。
    float lodSphereBounds[4]{};  // 模型空间球心 xyz 和半径 w
    float boundsCenter[3]{};     // 实际几何的 AABB 中心
    float maxParentLodError = 0.0f;
    float boundsExtent[3]{};     // AABB 半尺寸
    uint32_t groupPartIndex = kInvalidIndex; // 叶节点在 MeshletFileData::groupParts 中的索引

    // 子节点使用层次结构数组下标，从第 0 槽连续填写，空槽保持无效。
    uint32_t childNodeIndices[kMaxChildren] = {kInvalidIndex, kInvalidIndex, kInvalidIndex, kInvalidIndex};

    // 仅叶节点使用。请求覆盖整组逻辑页，物理页号由流送时的节点修复填写。
    uint32_t pageClusterOffset = 0;            // part.firstMeshlet - page.firstMeshlet，单位为簇
    uint32_t requestPageBegin = kInvalidIndex; // 所属组的首个逻辑页号
    uint32_t clusterPageIndex = kInvalidIndex; // 本切片所在的 GPU 物理页号
    // 每页至少包含该组的一个簇，两个计数均不超过组容量。小端 GPU 可按一个 uint 读取。
    uint16_t numClusters = 0;       // 低 16 位，本切片的簇数
    uint16_t requestPageCount = 0;  // 高 16 位，整组跨越的页数

    constexpr bool IsLeaf() const { return childNodeIndices[0] == kInvalidIndex; }
    constexpr bool HasResidentPage() const { return IsLeaf() && clusterPageIndex != kInvalidIndex; }
    bool operator==(const MeshletHierarchyNode&) const = default;
};

static_assert(kMeshletMaxGroupSize <= UINT16_MAX);
static_assert(std::is_standard_layout_v<MeshletHierarchyNode> && std::is_trivially_copyable_v<MeshletHierarchyNode>);
static_assert(sizeof(MeshletHierarchyNode) == 80 && alignof(MeshletHierarchyNode) == 16);
static_assert(offsetof(MeshletHierarchyNode, childNodeIndices) == 48);
static_assert(offsetof(MeshletHierarchyNode, numClusters) == 76 && offsetof(MeshletHierarchyNode, requestPageCount) == 78);

// §4.6.2 修复条件是簇组覆盖的非根页区间。目标叶节点已持有页内簇偏移。
struct MeshletHierarchyFixup
{
    uint32_t pageDependencyBegin;
    uint32_t pageDependencyCount;
    uint32_t hierarchyNodeIndex; // 总 BVH 中的叶节点下标
    uint32_t pageIndex;          // 目标切片所在的逻辑页
};

// §4.5.3 所有根和子节点都使用同一数组的全局下标。合并后仍保留各层入口。
struct MeshletHierarchy
{
    std::vector<MeshletHierarchyNode> nodes;
    std::vector<uint32_t> lodRoots; // lodRoots[0] 对应最细层，单切片的根本身就是叶节点。
    uint32_t rootIndex = MeshletHierarchyNode::kInvalidIndex; // 非空总树为 0，空输入或仅分层时无效。

    // 仅构建总树时生成，每个逻辑页在 pageFixups 中占一个连续区间，不写入 MPG3。
    struct PageFixupRange
    {
        uint32_t start = 0;
        uint32_t count = 0;
    };
    std::vector<PageFixupRange> pageFixupRanges;
    std::vector<MeshletHierarchyFixup> pageFixups;
};

// -----------------------------------------------------------------------
// MeshletFileData
// -----------------------------------------------------------------------
// 从 meshlet 二进制文件中加载的完整数据
struct MeshletFileData
{
    // 顶点位置 (float[vertexCount][3]) — 所有 LOD 共享
    std::vector<float>    vertexPositions;
    // 可选顶点属性与位置使用同一全局索引。每个顶点连续存 vertexAttributeCount 个 float。
    uint32_t vertexAttributeCount = 0;
    std::vector<float> vertexAttributes;

    // 所有 LOD 的 meshlet 平坦数组
    std::vector<Meshlet> meshlets;

    // 所有 LOD 的 meshlet 顶点索引
    std::vector<uint32_t> meshletVertices;

    // 所有 LOD 的 meshlet 三角形索引 (packed)
    std::vector<uint32_t>  meshletTriangles;

    // 逻辑 LOD 0 始终最细。分页排序后粗层在前，按 offset 和 count 取范围。
    uint32_t              lodCount = 0;
    std::vector<uint32_t> lodMeshletOffsets;   // [lodCount]
    std::vector<uint32_t> lodMeshletCounts;    // [lodCount]

    // §4.2.1 的全局簇/组索引，每个簇都有所属组。
    std::vector<MeshletCluster> clusters;
    std::vector<MeshletGroup> groups;

    // 新构建使用全局组号。单簇模型仍可省略 GPU 分区表，CPU 端保留根组 0。
    uint32_t              numPartitions = 0;
    std::vector<uint32_t> meshletPartitions;   // [meshletCount]

    // §4.4.2 的页分配方案，不含 §4.6.4 的实际页缓冲。
    std::vector<MeshletPage>      pages;
    std::vector<MeshletGroupPart> groupParts;

    // §4.5.3 排序、分页后构建的总树。读取 MPG3 时直接恢复，无需重新建树。
    MeshletHierarchy hierarchy;

    // §4.6.1 分页时生成的直接父页。每页对应一个连续区间，不写入 MPG3。
    struct PageDependencyRange
    {
        uint32_t start = 0;
        uint32_t count = 0;
    };
    std::vector<PageDependencyRange> pageDependencyRanges;
    std::vector<uint32_t> pageDependencies;

    uint32_t GetVertexCount() const { return static_cast<uint32_t>(vertexPositions.size() / 3); }
    uint32_t GetMeshletCount() const { return static_cast<uint32_t>(meshlets.size()); }
    uint32_t GetLODCount() const { return lodCount; }
    RENDERSYSTEM_API bool HasValidClusterHierarchy() const;
    RENDERSYSTEM_API bool HasValidPageLayout() const;
    // 校验簇组、分页和磁盘中的总树，包括根、切片覆盖、包围体及最大父级误差。
    RENDERSYSTEM_API bool HasValidHierarchy() const;

    uint32_t GetRootPageCount() const
    {
        return pages.size() < kMeshletMaxRootPages ? static_cast<uint32_t>(pages.size()) : kMeshletMaxRootPages;
    }

    bool RootPagesCoverCoarsestLOD() const
    {
        if (pages.empty() || lodMeshletCounts.empty() || lodMeshletOffsets.empty() || lodMeshletOffsets.back() != 0)
            return false;
        const MeshletPage& lastRoot = pages[GetRootPageCount() - 1];
        return uint64_t(lastRoot.firstMeshlet) + lastRoot.meshletCount >= lodMeshletCounts.back();
    }
};

// 只读写包含完整总树的 MPG3 文件。写入前调用 BuildHierarchy(data, data.hierarchy)。
// 失败不覆盖输出，不自动重建缺失或损坏的节点。
RENDERSYSTEM_API bool SerializeMeshletFile(const MeshletFileData& data, std::vector<uint8_t>& bytes);
RENDERSYSTEM_API bool DeserializeMeshletFile(std::span<const uint8_t> bytes, MeshletFileData& outData);
RENDERSYSTEM_API bool LoadMeshletFile(const std::string& filePath, MeshletFileData& outData);

NS_RENDERSYSTEM_END

#endif // GNXENGINE_MESHLET_FILE_INCLUDE_H
