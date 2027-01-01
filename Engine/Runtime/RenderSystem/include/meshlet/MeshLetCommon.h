//
//  MeshLetCommon.h
//  GNXEngine
//
//  Created by zhouxuguang on 2024/6/14.
//

#ifndef GNXENGINE_MESHLET_COMMON_INCLUDE_H
#define GNXENGINE_MESHLET_COMMON_INCLUDE_H

#include "../RSDefine.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "Runtime/MathUtil/include/Vector4.h"

NS_RENDERSYSTEM_BEGIN

// -----------------------------------------------------------------------
// Meshlet 常量
// -----------------------------------------------------------------------

// 与 MeshletDemo.shader 的输出数组一致。meshoptimizer 要求三角形预算是 4 的倍数。
inline constexpr uint32_t kMeshletMaxVertices = 64;
inline constexpr uint32_t kMeshletMaxTriangles = 124;
inline constexpr uint32_t kMeshletMaxGroupSize = 32;
inline constexpr uint32_t kInvalidMeshletGroup = UINT32_MAX;

// Mesh Shader 每个线程组的线程数（足够覆盖最大三角形数）
static constexpr uint32_t kMeshletThreadGroupSize = 128;
static_assert(kMeshletMaxTriangles % 4 == 0 && kMeshletMaxTriangles <= kMeshletThreadGroupSize);
static_assert(kMeshletMaxVertices <= kMeshletThreadGroupSize);

// -----------------------------------------------------------------------
// Meshlet（CPU 端，用于构建和上传到 GPU）
// -----------------------------------------------------------------------

/**
 * Meshlet 基本结构
 *
 * 与 meshopt_Meshlet 对齐，用于存储 meshlet 的顶点/三角形偏移和计数。
 * 每个 meshlet 是原始网格的一个子集：
 *   - 顶点索引指向 meshletVerticesBuffer（local → global 映射）
 *   - 三角形索引指向 meshletTrianglesBuffer（打包为 uint32_t）
 */
struct Meshlet
{
    uint32_t vertexOffset;      // meshletVerticesBuffer 中的偏移量
    uint32_t triangleOffset;    // meshletTrianglesBuffer 中的偏移量（以 uint32_t 为单位，每个 uint32_t 打包了 3 个 uint8_t 索引）
    uint32_t vertexCount;       // 本 meshlet 使用的顶点数（≤ kMeshletMaxVertices）
    uint32_t triangleCount;     // 本 meshlet 使用的三角形数（≤ kMeshletMaxTriangles）
    mathutil::Vector4f boundingSphere;    // 本簇实际几何的剔除球
    float              lodError = 0.0f;   // 自身 LOD 误差，模型空间长度
    float              parentLodError = 0.0f; // 所属组的替换误差，根组为正无穷
    float              pad[2];            // 对齐到 float4（16 字节边界）
    mathutil::Vector4f parentBoundingSphere; // 所属组所有成员的 LOD 球合并
};

// -----------------------------------------------------------------------
// 顶点结构（Mesh Shader 输入）
// -----------------------------------------------------------------------

/**
 * meshlet 中使用的顶点数据（位置）
 * 使用 packed_float3 风格以紧密打包，与 Metal 的 packed_float3 对齐
 */
struct MeshletVertex
{
    float position[3];          // 位置（12 字节，紧密对齐）
};

/**
 * 使用 meshopt 从给定的索引和位置数据构建 meshlet
 *
 * @param indices        网格三角形索引
 * @param indexCount     索引数量
 * @param positions      顶点位置
 * @param vertexCount    顶点数量
 * @param positionStride 位置步长（字节）
 * @param outMeshlets    输出的 meshlet 数组
 * @param outVertices    输出的 meshlet 顶点索引映射
 * @param outTriangles   输出的重新打包后的三角形索引（uint32_t）
 */
RENDERSYSTEM_API void BuildMeshlets(
    const uint32_t* indices,
    size_t          indexCount,
    const float*    positions,
    size_t          vertexCount,
    size_t          positionStride,
    std::vector<Meshlet>&           outMeshlets,
    std::vector<uint32_t>&          outVertices,
    std::vector<uint32_t>&          outTriangles,
    uint32_t maxVertices = kMeshletMaxVertices,
    uint32_t maxTriangles = kMeshletMaxTriangles);

/**
 * 使用 meshopt_simplify 简化网格
 *
 * 注意：destination 必须 >= indexCount（原始索引数），而非 targetIndexCount！
 *   这是 meshopt_simplify 的要求——它需要足够的空间作为工作缓冲区。
 *
 * @param indices           原始索引数组
 * @param indexCount        原始索引数量（= 三角形数 × 3）
 * @param positions         顶点位置数组
 * @param vertexCount       顶点数量
 * @param positionStride    位置步长（字节）
 * @param targetIndexCount  目标索引数量（如 indexCount * 0.5 = 减半）
 * @param targetError       目标几何误差，0.0 = 不限制误差
 * @param options           简化选项（meshopt_SimplifyX 的组合）
 * @param outResultError    输出的实际误差（可传 nullptr）
 * @return                  简化后的索引数组
 */
RENDERSYSTEM_API std::vector<uint32_t> SimplifyMesh(
    const uint32_t* indices,
    size_t          indexCount,
    const float*    positions,
    size_t          vertexCount,
    size_t          positionStride,
    size_t          targetIndexCount,
    float           targetError       = 0.0f,
    uint32_t       options           = 0,
    float*          outResultError    = nullptr);

NS_RENDERSYSTEM_END

#endif // GNXENGINE_MESHLET_COMMON_INCLUDE_H
