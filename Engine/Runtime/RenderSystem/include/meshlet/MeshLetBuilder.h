//
//  MeshLetBuilder.h
//  GNXEngine
//
//  Created by zhouxuguang on 2024/6/14.
//

#ifndef GNXENGINE_MESHLET_BUILDER_INCLUDE_H
#define GNXENGINE_MESHLET_BUILDER_INCLUDE_H

#include "../RSDefine.h"
#include "MeshLetFile.h"
#include <algorithm>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

// metis idx_t = int64_t (METIS_BUILD_64BIT=1)
using metis_idx_t = int64_t;

NS_RENDERSYSTEM_BEGIN

// -----------------------------------------------------------------------
// MergedGroup 合并后的组网格数据
//
// 将同一 METIS 分区内的所有 meshlet 合并为一个连通网格。
// triangleIndices 直接存储全局 vertexPositions 的索引，不复制顶点数据。
//
// 组边界（与其他组的共享边）在内部 compact 后自然变成 mesh border，
// Simplify() 使用 meshopt_SimplifyLockBorder 锁边，并保护正反向数量不匹配的非流形边。
struct MergedGroup
{
    std::vector<uint32_t> triangleIndices;   // 三角形索引，直接指向全局 vertexPositions
    uint32_t groupId = 0;                    // 所属分区编号

    // 保留全局顶点索引。targetError 为相对值，outError 返回模型空间的长度。
    RENDERSYSTEM_API std::vector<uint32_t> Simplify(
        const float* globalPositions, size_t globalVertexCount, size_t targetIndexCount,
        float targetError = 0.01f, float* outError = nullptr) const;
};

// -----------------------------------------------------------------------
// MeshletBuilder
// -----------------------------------------------------------------------
// 负责从原始网格数据构建 meshlet 的构建器。
// 支持：
//   - 顶点位置去重
//   - 多级 LOD 简化（meshopt_simplify）
//   - meshlet 构建（meshopt_buildMeshlets）
//   - metis 图分区优化
//   - 包围球计算
class RENDERSYSTEM_API MeshletBuilder
{
public:
    MeshletBuilder();
    ~MeshletBuilder();

    // 允许使用较小的实验预算，不得突破 Mesh Shader 的输出上限。
    void SetMaxVertices(uint32_t maxVerts) { mMaxVertices = std::clamp(maxVerts, 3u, kMeshletMaxVertices); }
    uint32_t GetMaxVertices() const { return mMaxVertices; }

    void SetMaxTriangles(uint32_t maxTris) { mMaxTriangles = std::clamp(maxTris, 1u, kMeshletMaxTriangles); }
    uint32_t GetMaxTriangles() const { return mMaxTriangles; }

    // 设置简化目标误差（默认 0.01）
    void SetTargetError(float error) { mTargetError = error; }
    float GetTargetError() const { return mTargetError; }

    // 可选的层数上限。默认简化到单簇，只有三角形数严格下降时才允许追加一层。
    void SetMaxLodLevels(int levels) { mMaxLodLevels = levels; }
    int GetMaxLodLevels() const { return mMaxLodLevels; }

    // 设置最小三角形数（默认 kMeshletMaxTriangles）
    void SetMinTriangles(size_t minTris) { mMinTriangles = minTris; }
    size_t GetMinTriangles() const { return mMinTriangles; }

    // METIS 为近似均分，构建时还需强制拆分超过 32 个成员的组。
    void SetGroupTargetSize(uint32_t targetSize)
    {
        mGroupTargetSize = targetSize ? std::min(targetSize, kMeshletMaxGroupSize) : kMeshletMaxGroupSize;
    }
    uint32_t GetGroupTargetSize() const { return mGroupTargetSize; }

    // 设置停止简化的最小 meshlet 数，默认 2
    void SetMinMeshletsForPartition(uint32_t minCount) { mMinMeshletsForPartition = minCount; }
    uint32_t GetMinMeshletsForPartition() const { return mMinMeshletsForPartition; }

    // -------- 构建 --------

    // 构建 LOD0 和初始根组。每次 BuildNextLOD 成功后增加一层。
    // @param positions     顶点位置数组 (float[vertexCount * 3])
    // @param vertexCount   顶点个数
    // @param indices       三角形索引数组
    // @param indexCount    索引个数
    // @param outData       输出的 meshlet 文件数据
    // @param attributes    可选的逐顶点属性，按与 positions 相同的顶点顺序紧密排列
    // @return 是否构建成功
    bool Build(
        const float*    positions,
        size_t          vertexCount,
        const uint32_t* indices,
        size_t          indexCount,
        struct MeshletFileData& outData,
        std::span<const float> attributes = {});

    /**
     * 将同组 meshlet 合并为一个完整网格
     *
     * @param inData      已分组的 meshlet 数据
     * @param outGroups   指定范围内的非空组，groupId 为全局组号
     *
     * 合并过程：
     *   1. 遍历指定组的每个 meshlet 的所有三角形
     *   2. 使用 meshletVertices 将局部索引还原成全局顶点索引
     *   3. 按组拼接三角形，交给 Simplify 在组内压紧并简化
     *
     * 组边界识别：
     *   合并后，跨组的共享边变成只被 1 个三角形引用的 border edge。
     *   后续对 outGroups[g] 调用 meshopt_simplify(SimplifyLockBorder)
     *   即可自动锁定组边界，只化简内部区域。
     */
    void MergeGroups(
        const struct MeshletFileData&    inData,
        size_t                           meshletStart,   // 起始 meshlet 索引
        size_t                           meshletCount,   // 处理的 meshlet 数
        std::vector<MergedGroup>&        outGroups);

    /**
     * 从已有 meshlet 数据构建下一级 LOD 的 meshlet
     *
     * 流程（对每个 group）：
     *   MergeGroups → Simplify(LockBorder) → BuildMeshlets
     *   → 追加到 inOutData 的 meshlets/meshletVertices/meshletTriangles 末尾
     *   → 更新 lodMeshletOffsets/Counts、lodCount++
     *
     * 所有 LOD 共享同一份 vertexPositions。
     * 简化比例由 mLodSimplifyRatio 控制（默认 0.5）。
     *
     * @param inOutData  输入已有 LOD 数据，新 LOD meshlet 追加到数组末尾
     * @param weldAttributePrefix  默认不焊接。非零时仅在本次简化的临时网格中忽略
     *        每顶点前 N 个属性，位置和剩余属性完全相同的顶点共用组内一个原始索引。
     * @return 是否成功生成下一级 LOD
     */
    bool BuildNextLOD(
        struct MeshletFileData& inOutData, uint32_t weldAttributePrefix = 0);

    // 论文图 4.4：从已有 LOD 继续简化，直到最粗层只有一个簇。
    // 整层合为一组或简化停滞后允许简化外轮廓，跨组公共顶点仍锁定。
    // 簇数停滞时，后续简化可忽略指定的属性前缀来焊接接缝。
    // 达到层数上限或无法再简化时返回 false，保留已完成的层。
    bool BuildToSingleMeshlet(MeshletFileData& data, uint32_t weldAttributePrefix = 0);

    // 所有 LOD 构建完成后调用。按粗到细、组和簇的 AABB 中心 Morton 码重排，
    // 保留逻辑 LOD 编号，重建物理偏移及全局连续组号，清空旧分页和 BVH。失败时输入保持不变。
    static bool SortMeshletsForPaging(struct MeshletFileData& data);

    // 论文 §4.4.2，按排序后的物理顺序为整簇分配页。更新页表和组切片并清空旧 BVH，
    // 不修改几何及 LOD。失败时保留原来的分页结果和 BVH。
    static bool AllocatePages(struct MeshletFileData& data);

    // §4.5.2、算法 4.6 第 18～23 行。按逻辑 LOD 收集叶节点，层内保留切片顺序。
    // groupPartIndex 始终指向原始全局切片，后续空间排序不影响页表。失败时保留原输出。
    using HierarchyLeavesByLOD = std::vector<std::vector<MeshletHierarchyNode>>;
    static bool BuildHierarchyLeaves(const MeshletFileData& data, HierarchyLeavesByLOD& outLeaves);

    // 各 LOD 独立构建 60 位 Morton LBVH，经 SAH 局部重构后压成四叉 BVH，子节点在前。
    // 保留原始页表和切片，每片恰好对应一个叶节点。失败时保留原输出。
    static bool BuildHierarchyByLOD(const MeshletFileData& data, MeshletHierarchy& outHierarchy);

    // §4.5.3.2 从分页结果构建总 BVH。按逻辑 LOD 顺序合并各层根，不再做空间排序。
    // 非空时总根位于 nodes[0]，父节点排在子节点之前。失败时保留原输出。
    static bool BuildHierarchy(const MeshletFileData& data, MeshletHierarchy& outHierarchy);

    // §4.5.2 从当前叶节点重新向上传播几何 AABB、LOD 球和最大父级误差。
    // 适用于分层树和总树。保留树结构、叶节点和页映射，失败时不修改任何节点。
    static bool PropagateHierarchyBounds(MeshletHierarchy& hierarchy);

private:
    bool AppendLOD(MeshletFileData& data, uint32_t weldAttributePrefix, bool simplifyOuterBorder,
                   std::span<const uint32_t> positionIds = {});
    void GroupLastLOD(MeshletFileData& data, std::span<const uint32_t> positionIds = {});

    // 单 LOD meshlet 构建
    void BuildSingleLod(
        const uint32_t* indices,
        size_t          indexCount,
        const float*    positions,
        size_t          vertexCount,
        std::vector<Meshlet>&    outMeshlets,
        std::vector<uint32_t>&   outVertices,
        std::vector<uint32_t>&   outTriangles);

    /**
     * 构建 meshlet 之间的连通图（CSR 格式，适用于 METIS）
     *
     * 算法：
     *   1. 遍历每个 meshlet 的所有三角形，提取无序边 (min(vi,vj), max(vi,vj))
     *   2. 建立 edge -> set<meshletId> 映射（只记录包含该边的 meshlet）
     *   3. 出现在 ≥2 个 meshlet 中的边 = 共享边界
     *   4. 聚合：对 meshlet (a,b)，设 weight[a][b] = 两 meshlet 共享边的总数
     *   5. 输出 METIS CSR 格式的邻接表
     *
     * @param meshlets           meshlet 数组
     * @param meshletVertices    meshlet 顶点索引数组 (local -> global)
     * @param meshletTriangles   meshlet 打包三角形索引 (uint32_t, 每3byte一个local索引)
     * @param positionIds        可选的同位置顶点编号，只用于识别跨属性接缝的共享边
     * @param outXadj            输出 CSR xadj (size = meshletCount + 1)
     * @param outAdjncy          输出 CSR adjncy (size = 2*边数)
     * @param outAdjwgt          输出 CSR adjwgt (size = 2*边数, 即共享边数量)
     */
    void BuildConnectivityGraph(
        std::span<const Meshlet>       meshlets,
        const std::vector<uint32_t>&   meshletVertices,
        const std::vector<uint32_t>&   meshletTriangles,
        std::span<const uint32_t>      positionIds,
        std::vector<metis_idx_t>&      outXadj,
        std::vector<metis_idx_t>&      outAdjncy,
        std::vector<metis_idx_t>&      outAdjwgt);

    /**
     * 使用 METIS_PartGraphKway 对 meshlet 进行 k-way 分区
     *
     * 目标：最大化簇组内部的共享边界（连通性），最小化簇组之间的共享边界。
     *
     * @param meshletCount   meshlet 数量（图的顶点数）
     * @param xadj           CSR 邻接表偏移
     * @param adjncy         CSR 邻接表
     * @param adjwgt         CSR 边权重
     * @param numParts       目标分区数 k
     * @param outPart        输出分区结果 (size = meshletCount, part[i] ∈ [0, k-1])
     * @return 是否分区成功
     */
    bool PartitionWithMetis(
        metis_idx_t                meshletCount,
        const std::vector<metis_idx_t>& xadj,
        const std::vector<metis_idx_t>& adjncy,
        const std::vector<metis_idx_t>& adjwgt,
        metis_idx_t                numParts,
        std::vector<metis_idx_t>&  outPart);

    // 配置参数
    uint32_t mMaxVertices      = kMeshletMaxVertices;
    uint32_t mMaxTriangles     = kMeshletMaxTriangles;
    float    mTargetError      = 0.01f;
    int      mMaxLodLevels     = std::numeric_limits<int>::max();
    size_t   mMinTriangles     = kMeshletMaxTriangles;
    float    mLodSimplifyRatio = 0.5f;
    uint32_t mGroupTargetSize  = kMeshletMaxGroupSize;
    uint32_t mMinMeshletsForPartition = 2;
};

NS_RENDERSYSTEM_END

#endif // GNXENGINE_MESHLET_BUILDER_INCLUDE_H
