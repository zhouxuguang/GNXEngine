//
//  MeshLetCommon.cpp
//  GNXEngine
//
//  Created by zhouxuguang on 2024/6/14.
//

#include "meshlet/MeshLetCommon.h"
#include "MeshLetBounds.h"

// meshopt 头文件
#include "meshoptimizer.h"
#include <algorithm>
#include <array>
#include <cmath>

NS_RENDERSYSTEM_BEGIN

USING_NS_MATHUTIL

// =======================================================================
// BuildMeshlets
// =======================================================================

void BuildMeshlets(
    const uint32_t* indices,
    size_t          indexCount,
    const float*    positions,
    size_t          vertexCount,
    size_t          positionStride,
    std::vector<Meshlet>&           outMeshlets,
    std::vector<uint32_t>&          outVertices,
    std::vector<uint32_t>&          outTriangles,
    uint32_t maxVertices,
    uint32_t maxTriangles)
{
    outMeshlets.clear();
    outVertices.clear();
    outTriangles.clear();
    if (!indices || !positions || indexCount == 0 || indexCount % 3 != 0 ||
        indexCount > UINT32_MAX || vertexCount == 0 || vertexCount > UINT32_MAX ||
        positionStride < 12 || positionStride > 256 || positionStride % sizeof(float) ||
        maxVertices < 3 || maxVertices > kMeshletMaxVertices ||
        maxTriangles == 0 || maxTriangles > kMeshletMaxTriangles ||
        std::any_of(indices, indices + indexCount, [=](uint32_t id) { return id >= vertexCount; }))
        return;

    // 默认 64 / 124 直接采用 meshoptimizer 的切簇结果。非 4 倍数的实验预算
    // 先对齐再在簇内拆分，不把不同空间簇重新拼接。
    const uint32_t optTriangles = (maxTriangles + 3u) & ~3u;
    const size_t bound = meshopt_buildMeshletsBound(indexCount, maxVertices, optTriangles);
    std::vector<meshopt_Meshlet> batches(bound);
    std::vector<uint32_t> vertices(bound * maxVertices);
    std::vector<uint8_t> triangles(bound * optTriangles * 3);
    const size_t batchCount = meshopt_buildMeshlets(
        batches.data(), vertices.data(), triangles.data(), indices, indexCount,
        positions, vertexCount, positionStride, maxVertices, optTriangles, 0.0f);

    outMeshlets.reserve(batchCount);
    outTriangles.reserve(indexCount / 3);
    for (size_t b = 0; b < batchCount; ++b)
    {
        const auto& batch = batches[b];
        const uint32_t* ids = vertices.data() + batch.vertex_offset;
        for (uint32_t start = 0; start < batch.triangle_count; start += maxTriangles)
        {
            const uint8_t* faces = triangles.data() + batch.triangle_offset + start * 3;
            Meshlet m{};
            m.vertexOffset = static_cast<uint32_t>(outVertices.size());
            m.triangleOffset = static_cast<uint32_t>(outTriangles.size());
            m.triangleCount = std::min(maxTriangles, batch.triangle_count - start);

            std::array<uint8_t, kMeshletMaxVertices> local;
            local.fill(UINT8_MAX);
            for (uint32_t t = 0; t < m.triangleCount; ++t)
            {
                uint32_t packed = 0;
                for (uint32_t k = 0; k < 3; ++k)
                {
                    const uint8_t v = faces[3 * t + k];
                    if (local[v] == UINT8_MAX)
                    {
                        local[v] = static_cast<uint8_t>(m.vertexCount++);
                        outVertices.push_back(ids[v]);
                    }
                    packed |= uint32_t(local[v]) << (8 * k);
                }
                outTriangles.push_back(packed);
            }

            const auto bounds = meshopt_computeMeshletBounds(
                ids, faces, m.triangleCount, positions, vertexCount, positionStride);
            // meshopt 忽略退化三角形。剔除球仍需覆盖它们引用的顶点。
            double radiusSquared = 0;
            for (size_t i = m.vertexOffset; i < outVertices.size(); ++i)
            {
                const float* p = positions + outVertices[i] * (positionStride / sizeof(float));
                radiusSquared = std::max(radiusSquared, meshlet_detail::DistanceSquared(p, bounds.center));
            }
            m.boundingSphere = {bounds.center[0], bounds.center[1], bounds.center[2],
                                meshlet_detail::EnclosingRadius(std::sqrt(radiusSquared))};
            outMeshlets.push_back(m);
        }
    }
}

// =======================================================================
// SimplifyMesh
// =======================================================================

std::vector<uint32_t> SimplifyMesh(
    const uint32_t* indices,
    size_t          indexCount,
    const float*    positions,
    size_t          vertexCount,
    size_t          positionStride,
    size_t          targetIndexCount,
    float           targetError,
    uint32_t        options,
    float*          outResultError)
{
    // 结果数组必须 >= indexCount（原始索引数），因为 meshopt_simplify 需要工作缓冲区
    std::vector<uint32_t> result(indexCount);

    float error = 0.0f;
    size_t newCount = meshopt_simplify(
        result.data(),
        indices,
        indexCount,
        positions,
        vertexCount,
        positionStride,
        targetIndexCount,
        targetError,
        options,
        &error);

    if (outResultError)
        *outResultError = error;

    // 裁剪到实际简化后的索引数
    result.resize(newCount);
    return result;
}

NS_RENDERSYSTEM_END
