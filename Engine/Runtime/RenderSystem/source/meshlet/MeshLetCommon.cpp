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

    // 当前 meshoptimizer 用 0xff 标记未分配的顶点，且要求三角形预算按 4 对齐。
    // 先利用它选择空间相邻的三角形，再按实际预算编码，允许使用第 256 个顶点。
    const uint32_t optVertices = std::min(maxVertices, 255u);
    const uint32_t optTriangles = (maxTriangles + 3u) & ~3u;
    const size_t bound = meshopt_buildMeshletsBound(indexCount, optVertices, optTriangles);
    std::vector<meshopt_Meshlet> batches(bound);
    std::vector<uint32_t> vertices(bound * optVertices);
    std::vector<uint8_t> triangles(bound * optTriangles * 3);
    const size_t batchCount = meshopt_buildMeshlets(
        batches.data(), vertices.data(), triangles.data(), indices, indexCount,
        positions, vertexCount, positionStride, optVertices, optTriangles, 0.0f);

    outMeshlets.reserve(batchCount);
    outTriangles.reserve(indexCount / 3);
    constexpr uint16_t unused = kMeshletMaxVertices;
    std::vector<uint16_t> local(vertexCount, unused);
    uint32_t corners[3 * kMeshletMaxTriangles];
    Meshlet current{};
    auto finish = [&]() {
        const auto sphere = meshopt_computeClusterBounds(
            corners, current.triangleCount * 3, positions, vertexCount, positionStride);
        // meshopt 忽略退化三角形。剔除球仍需覆盖它们引用的顶点。
        double radiusSquared = 0;
        for (size_t i = current.vertexOffset; i < outVertices.size(); ++i)
        {
            const uint32_t id = outVertices[i];
            local[id] = unused;
            const float* p = positions + id * (positionStride / sizeof(float));
            radiusSquared = std::max(radiusSquared, meshlet_detail::DistanceSquared(p, sphere.center));
        }
        current.boundingSphere = {sphere.center[0], sphere.center[1], sphere.center[2],
                                  meshlet_detail::EnclosingRadius(std::sqrt(radiusSquared))};
        outMeshlets.push_back(current);
        current.vertexOffset = static_cast<uint32_t>(outVertices.size());
        current.triangleOffset = static_cast<uint32_t>(outTriangles.size());
        current.vertexCount = current.triangleCount = 0;
    };

    for (size_t b = 0; b < batchCount; ++b)
    {
        const meshopt_Meshlet& batch = batches[b];
        for (uint32_t t = 0; t < batch.triangle_count; ++t)
        {
            const uint8_t* tri = &triangles[batch.triangle_offset + 3 * t];
            const uint32_t* ids = &vertices[batch.vertex_offset];
            const uint32_t v[] = {ids[tri[0]], ids[tri[1]], ids[tri[2]]};
            const uint32_t extra = (local[v[0]] == unused) +
                (local[v[1]] == unused && v[1] != v[0]) +
                (local[v[2]] == unused && v[2] != v[0] && v[2] != v[1]);
            if (current.triangleCount == maxTriangles || current.vertexCount + extra > maxVertices)
                finish();

            uint32_t packed = 0;
            for (uint32_t k = 0; k < 3; ++k)
            {
                if (local[v[k]] == unused)
                {
                    local[v[k]] = static_cast<uint16_t>(current.vertexCount++);
                    outVertices.push_back(v[k]);
                }
                corners[3 * current.triangleCount + k] = v[k];
                packed |= uint32_t(local[v[k]]) << (8 * k);
            }
            outTriangles.push_back(packed);
            ++current.triangleCount;
        }
    }
    if (current.triangleCount)
        finish();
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
