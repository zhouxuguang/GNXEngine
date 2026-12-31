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
//  [分页元数据，旧文件到第 13 项结束]
//  14. "MPG1"        页分配格式标识，含版本。页容量和根页数上限见下方常量
//  15. uint32_t pageCount, MeshletPage[pageCount]
//  16. uint32_t partCount, MeshletGroupPart[partCount]
//

#ifndef GNXENGINE_MESHLET_FILE_INCLUDE_H
#define GNXENGINE_MESHLET_FILE_INCLUDE_H

#include <cstdint>
#include <span>
#include <vector>
#include <string>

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
// 当前没有其他顶点属性，每个三角形的三个局部索引占一个 uint32_t。
constexpr uint64_t MeshletStorageBytes(const Meshlet& meshlet)
{
    return sizeof(Meshlet) + uint64_t(meshlet.vertexCount) * sizeof(MeshletVertex)
         + uint64_t(meshlet.triangleCount) * sizeof(uint32_t);
}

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

// -----------------------------------------------------------------------
// MeshletFileData
// -----------------------------------------------------------------------
// 从 meshlet 二进制文件中加载的完整数据
struct MeshletFileData
{
    // 顶点位置 (float[vertexCount][3]) — 所有 LOD 共享
    std::vector<float>    vertexPositions;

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

    // 构建时为各级局部 METIS 编号，numPartitions 仅指当前级。
    // SortMeshletsForPaging 后为按物理顺序编号的全局组，同组簇连续。
    uint32_t              numPartitions = 0;
    std::vector<uint32_t> meshletPartitions;   // [meshletCount]

    // §4.4.2 的页分配方案，不含 §4.6.4 的实际页缓冲。旧文件中两表为空。
    std::vector<MeshletPage>      pages;
    std::vector<MeshletGroupPart> groupParts;

    uint32_t GetVertexCount() const { return static_cast<uint32_t>(vertexPositions.size() / 3); }
    uint32_t GetMeshletCount() const { return static_cast<uint32_t>(meshlets.size()); }
    uint32_t GetLODCount() const { return lodCount; }
    RENDERSYSTEM_API bool HasValidPageLayout() const;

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

// 写出带分页表的文件。读取时也兼容没有分页表的旧文件，失败不覆盖输出。
RENDERSYSTEM_API bool SerializeMeshletFile(const MeshletFileData& data, std::vector<uint8_t>& bytes);
RENDERSYSTEM_API bool DeserializeMeshletFile(std::span<const uint8_t> bytes, MeshletFileData& outData);
RENDERSYSTEM_API bool LoadMeshletFile(const std::string& filePath, MeshletFileData& outData);

NS_RENDERSYSTEM_END

#endif // GNXENGINE_MESHLET_FILE_INCLUDE_H
