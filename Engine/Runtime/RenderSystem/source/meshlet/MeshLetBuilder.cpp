//
//  MeshLetBuilder.cpp
//  GNXEngine
//
//  Created by zhouxuguang on 2024/6/14.
//

#include "meshlet/MeshLetBuilder.h"
#include "meshlet/MeshLetFile.h"
#include "MeshLetBounds.h"
#include "meshoptimizer.h"
#include <metis.h>

#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/MathUtil/include/Sphere.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

NS_RENDERSYSTEM_BEGIN

// 无序边类型：first ≤ second 恒成立
using Edge = std::pair<uint32_t, uint32_t>;

// =======================================================================
// MeshletBuilder 实现
// =======================================================================

MeshletBuilder::MeshletBuilder() = default;
MeshletBuilder::~MeshletBuilder() = default;

bool MeshletBuilder::Build(
    const float*    positions,
    size_t          vertexCount,
    const uint32_t* indices,
    size_t          indexCount,
    MeshletFileData& outData,
    std::span<const float> attributes)
{
    if (!positions || vertexCount == 0 || vertexCount > UINT32_MAX || !indices ||
        indexCount == 0 || indexCount % 3 != 0 || indexCount > UINT32_MAX ||
        attributes.size() % vertexCount || attributes.size() / vertexCount > UINT32_MAX ||
        !std::all_of(positions, positions + 3 * vertexCount, [](float v) { return std::isfinite(v); }) ||
        !std::all_of(attributes.begin(), attributes.end(), [](float v) { return std::isfinite(v); }))
        return false;

    MeshletFileData data;
    data.vertexPositions.assign(positions, positions + vertexCount * 3);
    data.vertexAttributeCount = static_cast<uint32_t>(attributes.size() / vertexCount);
    data.vertexAttributes.assign(attributes.begin(), attributes.end());
    BuildSingleLod(indices, indexCount, positions, vertexCount,
                   data.meshlets, data.meshletVertices, data.meshletTriangles);
    if (data.meshlets.empty())
        return false;

    data.lodCount = 1;
    data.lodMeshletOffsets = {0};
    data.lodMeshletCounts = {data.GetMeshletCount()};
    data.clusters.resize(data.meshlets.size());
    for (size_t i = 0; i < data.meshlets.size(); ++i)
        data.clusters[i].lodBounds = data.meshlets[i].boundingSphere;

    GroupLastLOD(data);
    if (!data.HasValidClusterHierarchy())
        return false;
    outData = std::move(data);
    return true;
}

// =======================================================================
// BuildSingleLod
// =======================================================================

void MeshletBuilder::BuildSingleLod(
    const uint32_t* indices,
    size_t          indexCount,
    const float*    positions,
    size_t          vertexCount,
    std::vector<Meshlet>&    outMeshlets,
    std::vector<uint32_t>&   outVertices,
    std::vector<uint32_t>&   outTriangles)
{
    BuildMeshlets(indices, indexCount,
                  positions, vertexCount, sizeof(float) * 3,
                  outMeshlets, outVertices, outTriangles, mMaxVertices, mMaxTriangles);
}

// =======================================================================
// BuildConnectivityGraph
//
// 算法详解：
//
//   meshlet 是由一组三角形组成的子网格。两个 meshlet "共享边界"
//   指的是它们包含同一条边（由两个全局顶点索引定义的无序对）。
//
//   步骤：
//   1. 遍历每个 meshlet 的所有三角形，对每个三角形提取 3 条无序边。
//      unorderedEdge = (min(vi, vj), max(vi, vj))
//      边中的 vi/vj 是全局顶点索引（通过 meshletVertices 映射得到）。
//
//   2. 建立 edge -> set<meshletId> 映射。
//      对于 meshlet i 中每个三角形的 3 条边，
//      将 meshletId = i 插入 edgeMap[edge] 的集合中。
//
//   3. 在 edgeMap 中，对每个出现在 >= 2 个 meshlet 中的边，
//      将该边的每对 meshlet (a, b) 的共享计数 +1。
//      使用 map<(a,b), count> 聚合。
//
//   4. 将聚合结果转换为 METIS CSR 格式：
//      xadj[i]     = 顶点 i 的邻接表起始位置
//      adjncy[...] = 邻居顶点编号
//      adjwgt[...] = 边权重（共享边数量）
//
//   图示：
//
//   Meshlet A                 Meshlet B
//     v0---v1                  v1---v3
//     |  /|                    |  /|
//     | / |   edge (v1,v2)     | / |
//     |/  |   <============>   |/  |
//     v5--v2                   v2--v4
//
//   共享边 (v1,v2) 同时出现在 A 和 B 中
//     -> edgeMap[(1,2)] = {A, B}
//     -> pairWeight[(A,B)] += 1
//
// =======================================================================

void MeshletBuilder::BuildConnectivityGraph(
    std::span<const Meshlet>       meshlets,
    const std::vector<uint32_t>&   meshletVertices,
    const std::vector<uint32_t>&   meshletTriangles,
    std::span<const uint32_t>      positionIds,
    std::vector<metis_idx_t>&      outXadj,
    std::vector<metis_idx_t>&      outAdjncy,
    std::vector<metis_idx_t>&      outAdjwgt)
{
    const size_t meshletCount = meshlets.size();

    // ---- Step 1 & 2: 遍历所有 meshlet 的三角形，提取共享边 ----

    // edge -> set of meshlet IDs that contain this edge
    std::map<Edge, std::set<uint32_t>> edgeMap;

    for (size_t m = 0; m < meshletCount; ++m)
    {
        const Meshlet& meshlet = meshlets[m];

        for (uint32_t t = 0; t < meshlet.triangleCount; ++t)
        {
            // 从 packed uint32_t 解码 3 个 local vertex indices
            uint32_t packed = meshletTriangles[meshlet.triangleOffset + t];
            uint8_t  localIdx0 = (packed >> 0)  & 0xFF;
            uint8_t  localIdx1 = (packed >> 8)  & 0xFF;
            uint8_t  localIdx2 = (packed >> 16) & 0xFF;

            // local -> global vertex indices
            uint32_t globalIdx0 = meshletVertices[meshlet.vertexOffset + localIdx0];
            uint32_t globalIdx1 = meshletVertices[meshlet.vertexOffset + localIdx1];
            uint32_t globalIdx2 = meshletVertices[meshlet.vertexOffset + localIdx2];
            if (!positionIds.empty())
            {
                globalIdx0 = positionIds[globalIdx0];
                globalIdx1 = positionIds[globalIdx1];
                globalIdx2 = positionIds[globalIdx2];
            }

            // 3 条无序边
            Edge e0 = { std::min(globalIdx0, globalIdx1), std::max(globalIdx0, globalIdx1) };
            Edge e1 = { std::min(globalIdx1, globalIdx2), std::max(globalIdx1, globalIdx2) };
            Edge e2 = { std::min(globalIdx2, globalIdx0), std::max(globalIdx2, globalIdx0) };

            edgeMap[e0].insert(static_cast<uint32_t>(m));
            edgeMap[e1].insert(static_cast<uint32_t>(m));
            edgeMap[e2].insert(static_cast<uint32_t>(m));
        }
    }

    // ---- Step 3: 聚合共享边界权重 ----

    // (meshletA, meshletB) -> shared edge count (sorted, so A < B)
    std::map<Edge, metis_idx_t> pairWeight;

    for (const auto& kv : edgeMap)
    {
        const std::set<uint32_t>& meshletSet = kv.second;
        if (meshletSet.size() < 2)
            continue; // 只属于一个 meshlet 的边不构成共享

        // 对 set 中每对 meshlet 的共享计数 +1
        for (auto itA = meshletSet.begin(); itA != meshletSet.end(); ++itA)
        {
            auto itB = itA;
            ++itB;
            for (; itB != meshletSet.end(); ++itB)
            {
                uint32_t a = *itA;
                uint32_t b = *itB;
                Edge key = { std::min(a, b), std::max(a, b) };
                pairWeight[key] += 1;
            }
        }
    }

    // ---- Step 4: 转换为 METIS CSR 格式 ----

    // METIS 要求无向图，每条边存两次 (a->b 和 b->a)

    // 先计算每个顶点的度
    std::vector<metis_idx_t> degree(meshletCount, 0);
    for (const auto& kv : pairWeight)
    {
        uint32_t a = kv.first.first;
        uint32_t b = kv.first.second;
        degree[a]++;
        degree[b]++;
    }

    // 构建 xadj
    outXadj.resize(meshletCount + 1);
    outXadj[0] = 0;
    for (size_t i = 0; i < meshletCount; ++i)
    {
        outXadj[i + 1] = outXadj[i] + degree[i];
    }

    const metis_idx_t totalEdges = outXadj[meshletCount];
    outAdjncy.resize(static_cast<size_t>(totalEdges));
    outAdjwgt.resize(static_cast<size_t>(totalEdges));

    // 填充邻接表（用 xadj 副本追踪当前写入位置）
    std::vector<metis_idx_t> cursor = outXadj;
    for (const auto& kv : pairWeight)
    {
        uint32_t a = kv.first.first;
        uint32_t b = kv.first.second;
        metis_idx_t w = kv.second;

        // a -> b
        metis_idx_t posA = cursor[a]++;
        outAdjncy[posA] = static_cast<metis_idx_t>(b);
        outAdjwgt[posA] = w;

        // b -> a
        metis_idx_t posB = cursor[b]++;
        outAdjncy[posB] = static_cast<metis_idx_t>(a);
        outAdjwgt[posB] = w;
    }

    LOG_INFO("Connectivity graph: %zu nodes, %zu unique edges, %lld directed edges",
        meshletCount, pairWeight.size(), static_cast<long long>(totalEdges));
}

// =======================================================================
// PartitionWithMetis
// =======================================================================

bool MeshletBuilder::PartitionWithMetis(
    metis_idx_t                     meshletCount,
    const std::vector<metis_idx_t>& xadj,
    const std::vector<metis_idx_t>& adjncy,
    const std::vector<metis_idx_t>& adjwgt,
    metis_idx_t                     numParts,
    std::vector<metis_idx_t>&       outPart)
{
    if (meshletCount == 0 || numParts <= 0)
        return false;

    outPart.resize(static_cast<size_t>(meshletCount));

    // METIS 要求参数为非 const 指针 (metis_idx_t == int64_t == idx_t)
    auto nvtxs   = static_cast<idx_t>(meshletCount);
    auto ncon    = static_cast<idx_t>(1);
    auto nparts  = static_cast<idx_t>(numParts);
    idx_t edgecut = 0;

    // 选项数组
    std::vector<idx_t> options(METIS_NOPTIONS);
    METIS_SetDefaultOptions(options.data());
	options[METIS_OPTION_OBJTYPE] = METIS_OBJTYPE_CUT;
	options[METIS_OPTION_CCORDER] = 1; // identify connected components first
	options[METIS_OPTION_NUMBERING] = 0;
	options[METIS_OPTION_UFACTOR] = 5;

    int result = METIS_PartGraphKway(
        &nvtxs, &ncon,
        const_cast<idx_t*>(xadj.data()),
        const_cast<idx_t*>(adjncy.data()),
        nullptr, nullptr,
        const_cast<idx_t*>(adjwgt.data()),
        &nparts,
        nullptr, nullptr,
        options.data(),
        &edgecut,
        outPart.data());

    LOG_INFO("METIS_PartGraphKway result=%d, edgecut=%lld (meshletCount=%lld, numParts=%lld)",
        result, static_cast<long long>(edgecut),
        static_cast<long long>(meshletCount),
        static_cast<long long>(numParts));

    return (result == METIS_OK);
}

// 每个新层先作为根层。只有下一轮确实减少了三角形，才提交其父簇和有限替换误差。
void MeshletBuilder::GroupLastLOD(MeshletFileData& data, std::span<const uint32_t> positionIds)
{
    const uint32_t start = data.lodMeshletOffsets.back();
    const uint32_t count = data.lodMeshletCounts.back();
    const uint32_t partCount = 1 + (count - 1) / mGroupTargetSize;
    std::vector<metis_idx_t> partition(count, 0);
    if (partCount > 1 && partCount < count)
    {
        std::vector<metis_idx_t> xadj, adjncy, adjwgt;
        BuildConnectivityGraph(std::span<const Meshlet>(data.meshlets).subspan(start, count),
                               data.meshletVertices, data.meshletTriangles, positionIds, xadj, adjncy, adjwgt);
        // 无共享边或分区失败时按原始切簇顺序均分，不能让无邻居的簇丢失。
        if (adjncy.empty() || !PartitionWithMetis(count, xadj, adjncy, adjwgt, partCount, partition))
            for (uint32_t i = 0; i < count; ++i)
                partition[i] = uint64_t(i) * partCount / count;
    }

    std::vector<std::vector<uint32_t>> members(partCount);
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t id = start + i;
        members[partCount == count ? i : partition[i]].push_back(id);
        const Meshlet& m = data.meshlets[id];
        for (uint32_t v = 0; v < m.vertexCount; ++v)
        {
            const size_t vertex = data.meshletVertices[m.vertexOffset + v];
            data.clusters[id].bounds.Include(&data.vertexPositions[3 * vertex]);
        }
    }

    if (data.meshlets.size() > 1)
        data.meshletPartitions.resize(data.meshlets.size());

    for (const auto& part : members)
    {
        // METIS 只保证近似均衡。跳过空分区，超限时均分，避免将 33 个簇切成 32 + 1。
        const size_t pieces = (part.size() + kMeshletMaxGroupSize - 1) / kMeshletMaxGroupSize;
        for (size_t p = 0; p < pieces; ++p)
        {
            const uint32_t groupId = static_cast<uint32_t>(data.groups.size());
            MeshletGroup& group = data.groups.emplace_back();
            group.lodLevel = data.lodCount - 1;
            group.children.assign(part.begin() + p * part.size() / pieces,
                                  part.begin() + (p + 1) * part.size() / pieces);

            mathutil::Sphered merged;
            for (uint32_t id : group.children)
            {
                MeshletCluster& child = data.clusters[id];
                child.memberOfGroup = groupId;
                if (!data.meshletPartitions.empty())
                    data.meshletPartitions[id] = groupId;
                group.bounds.Include(child.bounds);
                const auto& s = child.lodBounds;
                const mathutil::Sphered sphere({s.x, s.y, s.z}, s.w);
                merged = id == group.children.front() ? sphere : mathutil::Sphered::Merge(merged, sphere);
            }

            auto& bounds = group.parentLodBounds;
            bounds = {float(merged.mCenter.x), float(merged.mCenter.y), float(merged.mCenter.z), 0.f};
            double radius = 0;
            for (uint32_t id : group.children)
            {
                const auto& s = data.clusters[id].lodBounds;
                radius = std::max(radius, std::sqrt(meshlet_detail::DistanceSquared(bounds.GetPtr(), s.GetPtr())) + s.w);
            }
            bounds.w = meshlet_detail::EnclosingRadius(radius);
            for (uint32_t id : group.children)
            {
                data.meshlets[id].parentLodError = group.parentLodError;
                data.meshlets[id].parentBoundingSphere = group.parentLodBounds;
            }
        }
    }
    data.numPartitions = data.meshletPartitions.empty() ? 0u : static_cast<uint32_t>(data.groups.size());
}

namespace
{
// 局部索引贯穿简化和重切，避免为每个簇组反复分配全模型大小的邻接表。
struct LocalGroup
{
    std::vector<float> positions;
    std::vector<uint32_t> globalIds;
    std::vector<uint32_t> indices;
    float error = 0;
};

// 只在多组锁边简化停滞时使用。法线或 UV 分裂会产生多个同位置的全局索引，
// 所以按位置标识公共顶点。跨组位置的所有副本都必须锁定。
using PositionOwners = std::map<std::array<float, 3>, uint32_t>;

PositionOwners FindPositionOwners(const std::vector<MergedGroup>& groups, const float* positions)
{
    PositionOwners owners;
    for (const auto& group : groups)
    {
        for (uint32_t id : group.triangleIndices)
        {
            const float* p = positions + size_t(id) * 3;
            auto [it, inserted] = owners.try_emplace(std::array{p[0], p[1], p[2]}, group.groupId);
            if (!inserted && it->second != group.groupId)
            {
                it->second = kInvalidMeshletGroup;
            }
        }
    }
    return owners;
}

// LockBorder 把存在反向边的半边视作已配对。非流形边可能有两条正向、
// 一条反向，剩下的一条仍是组边界，邻组单独切换 LOD 时必须保留它。
std::vector<unsigned char> LockUnpairedEdges(const LocalGroup& group)
{
    struct Counts { uint32_t forward = 0, reverse = 0; };
    std::unordered_map<uint64_t, Counts> uses;
    uses.reserve(group.indices.size() / 2);
    for (size_t t = 0; t < group.indices.size(); t += 3)
    {
        for (size_t k = 0; k < 3; ++k)
        {
            const uint32_t a = group.indices[t + k], b = group.indices[t + (k + 1) % 3];
            const uint64_t key = (uint64_t(std::min(a, b)) << 32) | std::max(a, b);
            auto& counts = uses[key];
            ++(a < b ? counts.forward : counts.reverse);
        }
    }

    std::vector<unsigned char> locks(group.globalIds.size(), 0);
    for (const auto& [key, counts] : uses)
    {
        // 普通开放边和属性接缝仍由 meshoptimizer 处理，避免锁死可简化的接缝。
        if (counts.forward && counts.reverse && counts.forward != counts.reverse)
            locks[key >> 32] = locks[uint32_t(key)] = 1;
    }
    return locks;
}

LocalGroup SimplifyGroup(const MergedGroup& source, const float* positions, size_t vertexCount,
                         size_t targetIndexCount, float targetError,
                         std::span<const float> attributes = {}, uint32_t weldPrefix = 0,
                         const PositionOwners* owners = nullptr)
{
    LocalGroup group;
    if (!positions || source.triangleIndices.empty() || source.triangleIndices.size() % 3 ||
        !std::isfinite(targetError) || targetError < 0)
        return group;

    std::unordered_map<uint32_t, uint32_t> local;
    group.indices.reserve(source.triangleIndices.size());
    for (uint32_t id : source.triangleIndices)
    {
        if (id >= vertexCount)
            return {};
        auto [it, inserted] = local.try_emplace(id, static_cast<uint32_t>(group.globalIds.size()));
        if (inserted)
        {
            group.globalIds.push_back(id);
            const float* p = positions + size_t(id) * 3;
            group.positions.insert(group.positions.end(), p, p + 3);
        }
        group.indices.push_back(it->second);
    }

    if (weldPrefix)
    {
        // 只在当前组内部选代表顶点，位置和所有保留属性必须相同。
        const size_t stride = attributes.size() / vertexCount;
        const size_t kept = stride - weldPrefix;
        std::vector<float> keptAttributes;
        keptAttributes.reserve(group.globalIds.size() * kept);
        for (uint32_t id : group.globalIds)
        {
            const auto first = attributes.begin() + id * stride + weldPrefix;
            keptAttributes.insert(keptAttributes.end(), first, first + kept);
        }
        const meshopt_Stream streams[] = {
            {group.positions.data(), 3 * sizeof(float), 3 * sizeof(float)},
            {keptAttributes.data(), kept * sizeof(float), kept * sizeof(float)}
        };
        meshopt_generateShadowIndexBufferMulti(group.indices.data(), group.indices.data(), group.indices.size(),
                                                group.globalIds.size(), streams, kept ? 2 : 1);
    }

    const size_t target = std::clamp(targetIndexCount / 3 * 3, size_t(3), group.indices.size());
    std::vector<uint32_t> simplified(group.indices.size());
    float relativeError = 0;
    // 焊接后，未引用的同位置顶点不能再被简化器计入接缝。焊接不改变位置范围。
    const unsigned options = (owners ? 0 : meshopt_SimplifyLockBorder) |
                             (weldPrefix ? meshopt_SimplifySparse : 0);
    auto locks = LockUnpairedEdges(group);
    if (owners && !owners->empty())
    {
        for (size_t i = 0; i < locks.size(); ++i)
        {
            const float* p = group.positions.data() + i * 3;
            if (owners->at({p[0], p[1], p[2]}) == kInvalidMeshletGroup)
            {
                locks[i] = 1;
            }
        }
    }
    const size_t count = meshopt_simplifyWithAttributes(simplified.data(), group.indices.data(), group.indices.size(),
        group.positions.data(), group.globalIds.size(), 3 * sizeof(float), nullptr, 0, nullptr, 0, locks.data(),
        target, targetError, options, &relativeError);
    // 简化为空时保留输入几何，避免其它组取得进展时丢掉这一组。
    if (count != 0)
    {
        simplified.resize(count);
        group.indices.swap(simplified);
        // 每一组单独归一化，先转回模型空间再跨组、跨层比较。
        group.error = relativeError * meshopt_simplifyScale(
            group.positions.data(), group.globalIds.size(), 3 * sizeof(float));
    }
    return group;
}
} // namespace

std::vector<uint32_t> MergedGroup::Simplify(const float* globalPositions, size_t globalVertexCount,
                                           size_t targetIndexCount, float targetError, float* outError) const
{
    auto group = SimplifyGroup(*this, globalPositions, globalVertexCount, targetIndexCount, targetError);
    if (outError)
        *outError = group.error;
    for (uint32_t& id : group.indices)
        id = group.globalIds[id];
    return std::move(group.indices);
}

void MeshletBuilder::MergeGroups(
    const MeshletFileData&   inData,
    size_t                   meshletStart,
    size_t                   meshletCount,
    std::vector<MergedGroup>& outGroups)
{
    outGroups.clear();
    if (inData.clusters.size() != inData.meshlets.size() || meshletStart > inData.meshlets.size() ||
        meshletCount > inData.meshlets.size() - meshletStart)
        return;

    // 每簇只解码一次，按照全局所属组号合并。
    std::unordered_map<uint32_t, size_t> groupIndices;
    for (size_t id = meshletStart; id < meshletStart + meshletCount; ++id)
    {
        const uint32_t groupId = inData.clusters[id].memberOfGroup;
        auto [it, inserted] = groupIndices.try_emplace(groupId, outGroups.size());
        if (inserted)
            outGroups.emplace_back().groupId = groupId;

        auto& indices = outGroups[it->second].triangleIndices;
        const Meshlet& m = inData.meshlets[id];
        for (uint32_t t = 0; t < m.triangleCount; ++t)
        {
            const uint32_t packed = inData.meshletTriangles[m.triangleOffset + t];
            for (uint32_t k = 0; k < 3; ++k)
                indices.push_back(inData.meshletVertices[m.vertexOffset + ((packed >> (8 * k)) & 255)]);
        }
    }
}

bool MeshletBuilder::BuildNextLOD(MeshletFileData& data, uint32_t weldAttributePrefix)
{
    return AppendLOD(data, weldAttributePrefix, false);
}

bool MeshletBuilder::BuildToSingleMeshlet(MeshletFileData& data, uint32_t weldAttributePrefix)
{
    if (data.lodMeshletCounts.empty() || data.groups.empty() || weldAttributePrefix > data.vertexAttributeCount)
    {
        return false;
    }
    uint32_t weldPrefix = 0;
    bool simplifyOuterBorder = false;
    std::vector<uint32_t> positionIds;
    while (data.lodMeshletCounts.back() > 1)
    {
        const uint32_t previous = data.lodMeshletCounts.back();
        // 整层已合成一组时没有组间接缝，可直接简化外轮廓。
        simplifyOuterBorder = simplifyOuterBorder || data.groups.back().children.size() == previous;
        const bool built = AppendLOD(data, weldPrefix, simplifyOuterBorder, positionIds);
        // 三角形数减少时，属性接缝仍可能让重切后的簇数不降。只允许切换一次焊接策略。
        if (weldAttributePrefix && !weldPrefix && data.lodMeshletCounts.back() >= previous)
        {
            weldPrefix = weldAttributePrefix;
            // 各组会独立选择同位置顶点的代表索引。后续分组按几何位置匹配边，
            // 避免把跨组的法线接缝误识别为断边，不改动渲染使用的属性索引。
            if (data.lodMeshletCounts.back() > mGroupTargetSize && data.GetVertexCount())
            {
                positionIds.resize(data.GetVertexCount());
                meshopt_generateVertexRemap(positionIds.data(), nullptr, positionIds.size(),
                                            data.vertexPositions.data(), positionIds.size(), 3 * sizeof(float));
            }
        }
        else if (!built && !simplifyOuterBorder)
        {
            // 长外轮廓本身就可能需要超过一组的顶点预算，改为只锁定跨组公共顶点。
            simplifyOuterBorder = true;
        }
        else if (!built)
        {
            return false;
        }
    }
    return data.lodMeshletCounts.back() == 1 && data.HasValidClusterHierarchy();
}

bool MeshletBuilder::AppendLOD(MeshletFileData& data, uint32_t weldAttributePrefix, bool simplifyOuterBorder,
                               std::span<const uint32_t> positionIds)
{
    // 分页后层级顺序已翻转，不能再向末尾追加。
    if (!data.pages.empty() || !data.groupParts.empty() || mMaxLodLevels <= 0 ||
        weldAttributePrefix > data.vertexAttributeCount ||
        (weldAttributePrefix && (data.vertexAttributeCount - weldAttributePrefix) * sizeof(float) > 256) ||
        data.lodCount >= static_cast<uint32_t>(mMaxLodLevels) ||
        !data.HasValidClusterHierarchy() || data.lodMeshletCounts.back() < mMinMeshletsForPartition ||
        uint64_t(data.lodMeshletOffsets.back()) + data.lodMeshletCounts.back() != data.meshlets.size())
    {
        return false;
    }

    const uint32_t start = data.lodMeshletOffsets.back();
    std::vector<MergedGroup> merged;
    MergeGroups(data, start, data.lodMeshletCounts.back(), merged);

    PositionOwners owners;
    if (simplifyOuterBorder && merged.size() > 1)
    {
        owners = FindPositionOwners(merged, data.vertexPositions.data());
    }
    // 放宽相对误差上限以继续收敛，LOD 选择仍使用实际产生的误差。
    const float targetError = simplifyOuterBorder ? 1.0f : mTargetError;
    std::vector<Meshlet> next;
    std::vector<MeshletCluster> clusters;
    std::vector<uint32_t> vertices, triangles;
    for (const MergedGroup& source : merged)
    {
        const MeshletGroup& group = data.groups[source.groupId];
        const size_t target = static_cast<size_t>(source.triangleIndices.size() * mLodSimplifyRatio);
        const auto local = SimplifyGroup(source, data.vertexPositions.data(), data.GetVertexCount(),
                                         target, targetError, data.vertexAttributes, weldAttributePrefix,
                                         simplifyOuterBorder ? &owners : nullptr);
        if (local.indices.empty() || !std::isfinite(local.error))
        {
            return false;
        }
        float error = local.error;

        // 算法 4.4。新簇的自身 LOD 球来自生成组，几何球由重新切簇独立计算。
        for (uint32_t child : group.children)
        {
            error = std::max(error, data.meshlets[child].lodError);
        }

        std::vector<Meshlet> groupMeshlets;
        std::vector<uint32_t> groupVertices, groupTriangles;
        BuildSingleLod(local.indices.data(), local.indices.size(), local.positions.data(), local.globalIds.size(),
                       groupMeshlets, groupVertices, groupTriangles);
        if (groupMeshlets.empty() || data.meshlets.size() + next.size() + groupMeshlets.size() > UINT32_MAX ||
            data.meshletVertices.size() + vertices.size() + groupVertices.size() > UINT32_MAX ||
            data.meshletTriangles.size() + triangles.size() + groupTriangles.size() > UINT32_MAX)
        {
            return false;
        }

        for (Meshlet& m : groupMeshlets)
        {
            m.vertexOffset += static_cast<uint32_t>(data.meshletVertices.size() + vertices.size());
            m.triangleOffset += static_cast<uint32_t>(data.meshletTriangles.size() + triangles.size());
            m.lodError = error;
            next.push_back(m);
            MeshletCluster& parent = clusters.emplace_back();
            parent.generatedByGroup = source.groupId;
            parent.lodBounds = group.parentLodBounds;
        }
        for (uint32_t id : groupVertices)
        {
            vertices.push_back(local.globalIds[id]);
        }
        triangles.insert(triangles.end(), groupTriangles.begin(), groupTriangles.end());
    }

    // 未取得进展时保留上一层根组的无穷大误差和空 parents。
    const size_t lastTriangles = data.meshletTriangles.size() - data.meshlets[start].triangleOffset;
    if (triangles.empty() || triangles.size() >= lastTriangles)
    {
        return false;
    }

    const uint32_t offset = data.GetMeshletCount();
    for (uint32_t i = 0; i < next.size(); ++i)
    {
        MeshletGroup& group = data.groups[clusters[i].generatedByGroup];
        if (group.parents.empty())
        {
            group.parentLodError = next[i].lodError;
            for (uint32_t child : group.children)
            {
                data.meshlets[child].parentLodError = group.parentLodError;
            }
        }
        group.parents.push_back(offset + i);
    }

    data.meshlets.insert(data.meshlets.end(), next.begin(), next.end());
    data.clusters.insert(data.clusters.end(), clusters.begin(), clusters.end());
    data.meshletVertices.insert(data.meshletVertices.end(), vertices.begin(), vertices.end());
    data.meshletTriangles.insert(data.meshletTriangles.end(), triangles.begin(), triangles.end());
    data.lodMeshletOffsets.push_back(offset);
    data.lodMeshletCounts.push_back(static_cast<uint32_t>(next.size()));
    ++data.lodCount;
    GroupLastLOD(data, positionIds);
    return true;
}

NS_RENDERSYSTEM_END
