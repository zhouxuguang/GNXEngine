//
//  main.cpp
//  meshlet_gen
//
//  Meshlet Generation Tool
//
//  Loads a 3D mesh via the engine's MeshImporter (assimp-based),
//  deduplicates vertex positions and optional attributes,
//  builds meshlets, and writes the result to a binary file.
//
//  See MeshLetFile.h for the binary layout and logical LOD indexing.
//

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>
#include <iostream>

#include "Runtime/RenderSystem/include/meshlet/MeshLetCommon.h"
#include "Runtime/RenderSystem/include/meshlet/MeshLetBuilder.h"
#include "Runtime/RenderSystem/include/meshlet/MeshLetFile.h"
#include "Runtime/RenderSystem/include/mesh/MeshImporter.h"
#include "Runtime/RenderSystem/include/mesh/Mesh.h"
#include "Runtime/BaseLib/include/FileUtil.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "meshoptimizer.h"

using namespace RenderSystem;
using namespace mathutil;

// -----------------------------------------------------------------------
// Print usage information
// -----------------------------------------------------------------------
static void PrintUsage(const char* appName)
{
    std::cerr << "Usage: " << appName << " <input_mesh> <output_file> [--attributes]" << std::endl;
    std::cerr << std::endl;
    std::cerr << "  Reads a mesh from <input_mesh> (obj/fbx/gltf/glb) using the" << std::endl;
    std::cerr << "  engine's MeshImporter, deduplicates positions, builds" << std::endl;
    std::cerr << "  meshlets, and writes them to <output_file>." << std::endl;
    std::cerr << "  --attributes preserves normal.xyz and uv0.xy (zero for missing channels)." << std::endl;
    std::cerr << "  If simplification stalls above the root budget, coarse LODs may weld normal seams." << std::endl;
}

// 在 Morton 排序前判断最粗层是否一定能装入根页。每次换页浪费的空间
// 小于本层最大的簇，预留这部分空间后，组内排序不会影响容量保证。
static uint64_t RequiredRootBytes(const MeshletFileData& data)
{
    uint64_t total = 0;
    uint64_t largest = 0;
    for (size_t i = data.lodMeshletOffsets.back(); i < data.meshlets.size(); ++i)
    {
        const uint64_t bytes = MeshletStorageBytes(data.meshlets[i], data.vertexAttributeCount);
        total += bytes;
        largest = std::max(largest, bytes);
    }
    return total + (kMeshletMaxRootPages - 1) * largest;
}

// -----------------------------------------------------------------------
// 属性模式下将法线和 UV 一起作为去重键，保留硬边和纹理接缝。
// -----------------------------------------------------------------------
static void DeduplicateVertices(
    const std::vector<float>& expandedPositions,
    const std::vector<float>& expandedAttributes,
    const std::vector<uint32_t>& expandedIndices,
    std::vector<float>& outPositions,
    std::vector<float>& outAttributes,
    std::vector<uint32_t>& outIndices)
{
    const size_t vertexCount = expandedPositions.size() / 3;

    std::vector<uint32_t> remap(vertexCount);
    const meshopt_Stream streams[] = {
        {expandedPositions.data(), 3 * sizeof(float), 3 * sizeof(float)},
        {expandedAttributes.data(), 5 * sizeof(float), 5 * sizeof(float)}
    };
    const size_t uniqueCount = meshopt_generateVertexRemapMulti(
        remap.data(),
        expandedIndices.data(), expandedIndices.size(),
        vertexCount, streams, expandedAttributes.empty() ? 1 : 2);

    outIndices.resize(expandedIndices.size());
    meshopt_remapIndexBuffer(outIndices.data(), expandedIndices.data(),
                             expandedIndices.size(), remap.data());

    outPositions.resize(uniqueCount * 3);
    meshopt_remapVertexBuffer(outPositions.data(), expandedPositions.data(),
                              vertexCount, sizeof(float) * 3, remap.data());
    if (!expandedAttributes.empty())
    {
        outAttributes.resize(uniqueCount * 5);
        meshopt_remapVertexBuffer(outAttributes.data(), expandedAttributes.data(),
                                  vertexCount, sizeof(float) * 5, remap.data());
    }
}

// -----------------------------------------------------------------------
// Main function
// -----------------------------------------------------------------------
int main(int argc, char* argv[])
{
    const bool withAttributes = argc == 4 && std::string(argv[3]) == "--attributes";
    if (argc != 3 && !withAttributes)
    {
        PrintUsage(argv[0]);
        return 1;
    }

    const std::string inputFile  = argv[1];
    const std::string outputFile = argv[2];

    std::cout << "Input mesh:  " << inputFile << std::endl;
    std::cout << "Output file: " << outputFile << std::endl;

    // ===================================================================
    // 1. Load mesh via engine's MeshImporter (assimp-based)
    // ===================================================================
    MeshImporter* importer = CreateMeshImporter();
    if (!importer)
    {
        std::cerr << "Error: Failed to create mesh importer." << std::endl;
        return 1;
    }

    Mesh mesh;
    if (!importer->ImportFromFile(inputFile, &mesh, nullptr))
    {
        std::cerr << "Error: Failed to load mesh file: " << inputFile << std::endl;
        DestroyMeshImporter(importer);
        return 1;
    }
    //DestroyMeshImporter(importer);

    // ===================================================================
    // 2. Extract expanded vertex positions and indices
    // ===================================================================
    const uint32_t expandedVertexCount = mesh.GetVertexCount();
    const auto& expandedIndices = mesh.GetIndices();
    const size_t indexCount = expandedIndices.size();

    if (expandedVertexCount == 0 || indexCount == 0)
    {
        std::cerr << "Error: Mesh has no vertices or indices." << std::endl;
        return 1;
    }

    // Copy expanded positions from the interleaved VertexData
    std::vector<float> expandedPositions;
    expandedPositions.reserve(static_cast<size_t>(expandedVertexCount) * 3);
    {
        auto posIt = mesh.GetPositionBegin();
        for (uint32_t i = 0; i < expandedVertexCount; ++i, ++posIt)
        {
            expandedPositions.push_back(posIt->x);
            expandedPositions.push_back(posIt->y);
            expandedPositions.push_back(posIt->z);
        }
    }

    std::cout << "  Expanded vertices (from engine MeshImporter): " << expandedVertexCount << std::endl;

    // ===================================================================
    // 3. Deduplicate only vertices with identical exported data
    // ===================================================================
    std::vector<float> expandedAttributes;
    if (withAttributes)
    {
        expandedAttributes.resize(size_t(expandedVertexCount) * 5);
        if (mesh.HasChannel(kShaderChannelNormal))
        {
            auto normal = mesh.GetNormalBegin<Vector3f>();
            for (size_t i = 0; i < expandedVertexCount; ++i, ++normal)
            {
                expandedAttributes[5 * i] = normal->x;
                expandedAttributes[5 * i + 1] = normal->y;
                expandedAttributes[5 * i + 2] = normal->z;
            }
        }
        if (mesh.HasChannel(kShaderChannelTexCoord0))
        {
            auto uv = mesh.GetUvBegin();
            for (size_t i = 0; i < expandedVertexCount; ++i, ++uv)
            {
                expandedAttributes[5 * i + 3] = uv->x;
                expandedAttributes[5 * i + 4] = uv->y;
            }
        }
    }
    std::vector<float>    dedupPositions, dedupAttributes;
    std::vector<uint32_t> dedupIndices;
    DeduplicateVertices(expandedPositions, expandedAttributes, expandedIndices,
                        dedupPositions, dedupAttributes, dedupIndices);

    const uint32_t dedupVertexCount = static_cast<uint32_t>(dedupPositions.size() / 3);
    std::cout << "  Unique vertices (after dedup):  " << dedupVertexCount << std::endl;
    std::cout << "  Index count:                    " << dedupIndices.size() << std::endl;

    // ===================================================================
    // 4. 使用 MeshletBuilder 构建 meshlet（含 METIS 连通图分区）
    // ===================================================================
    std::cout << "\n--- Building Meshlets with MeshletBuilder ---" << std::endl;

    MeshletBuilder builder;
    MeshletFileData outData;
    if (!builder.Build(dedupPositions.data(), dedupVertexCount,
                       dedupIndices.data(), dedupIndices.size(),
                       outData, dedupAttributes))
    {
        std::cerr << "Error: MeshletBuilder::Build failed." << std::endl;
        return 1;
    }

    const uint32_t vertexCount = static_cast<uint32_t>(outData.vertexPositions.size() / 3);
    std::cout << "  Vertex count:   " << vertexCount << std::endl;
    std::cout << "  LOD 0 meshlets: " << outData.meshlets.size() << std::endl;
    std::cout << "  Groups:         " << outData.groups.size() << std::endl;

    // ===================================================================
    // 5. 递归构建 LOD 层级：MergeGroups → Simplify → BuildMeshlets
    // ===================================================================
    if (outData.GetMeshletCount() > 1)
    {
        std::cout << "\n--- Building LOD Hierarchy ---" << std::endl;

        constexpr uint64_t rootCapacity = kMeshletMaxRootPages * kMeshletRootPageBytes;
        uint64_t required = RequiredRootBytes(outData);
        uint32_t weldPrefix = 0;
        while (outData.lodCount < static_cast<uint32_t>(builder.GetMaxLodLevels()) &&
               (outData.lodMeshletCounts.back() > kMeshletMaxGroupSize || required > rootCapacity))
        {
            const uint64_t previous = required;
            const bool built = builder.BuildNextLOD(outData, weldPrefix);
            if (built)
            {
                required = RequiredRootBytes(outData);
                std::cout << "  LOD " << outData.lodCount - 1 << ": "
                          << outData.lodMeshletCounts.back() << " meshlets" << std::endl;
            }
            // 64 顶点预算下，三角形虽减少，重切引入的重复顶点却可能增加页占用。
            // 以根页所需字节判断停滞，仅在放不下时对后续粗层焊接法线变体。
            if (withAttributes && !weldPrefix && required > rootCapacity && required >= previous)
            {
                weldPrefix = 3;
                std::cout << "  Retrying coarse LODs with normal seams welded, preserving UVs." << std::endl;
            }
            else if (!built)
                break;
        }
    }

    // ===================================================================
    // 6. 所有层级构建完毕后，按论文 4.4.1 的分页顺序重排。
    // ===================================================================
    if (!MeshletBuilder::SortMeshletsForPaging(outData))
    {
        std::cerr << "Error: Invalid meshlet data while sorting for paging." << std::endl;
        return 1;
    }
    std::cout << "Paging order: " << outData.lodCount << " LODs (coarse to fine), "
              << outData.groups.size() << " groups, Morton sorted." << std::endl;

    // ===================================================================
    // 7. 论文 §4.4.2，分配根页和流送页，建立页内组切片。
    // ===================================================================
    if (!MeshletBuilder::AllocatePages(outData))
    {
        std::cerr << "Error: Invalid meshlet or group order during page allocation." << std::endl;
        return 1;
    }
    const uint32_t roots = outData.GetRootPageCount();
    std::cout << "Pages: " << roots << " root, " << outData.pages.size() - roots
              << " streaming, " << outData.groupParts.size() << " group parts." << std::endl;
    if (!outData.RootPagesCoverCoarsestLOD())
    {
        std::cerr << "Error: The coarsest LOD does not fit in " << kMeshletMaxRootPages
                  << " root pages of " << kMeshletRootPageBytes << " bytes." << std::endl;
        return 1;
    }

    // ===================================================================
    // 8. §4.5.3 分层构建并合并为一棵四叉 BVH，随 MPG3 写入文件。
    // ===================================================================
    auto& hierarchy = outData.hierarchy;
    if (!MeshletBuilder::BuildHierarchy(outData, hierarchy))
    {
        std::cerr << "Error: Cannot build the four-way BVH across all meshlet LODs." << std::endl;
        return 1;
    }
    std::vector<uint32_t> leafCounts(outData.lodCount);
    for (const auto& node : hierarchy.nodes)
        if (node.IsLeaf())
            ++leafCounts[outData.groupParts[node.groupPartIndex].lodLevel];
    std::cout << "BVH leaves by LOD (fine to coarse):";
    for (uint32_t count : leafCounts)
        std::cout << ' ' << count;
    std::cout << "\nBVH nodes: " << hierarchy.nodes.size() << ", root: " << hierarchy.rootIndex
              << ", roots by LOD (fine to coarse):";
    for (uint32_t root : hierarchy.lodRoots)
        std::cout << ' ' << root;
    std::cout << std::endl;

    // ===================================================================
    // 9. Write to file
    // ===================================================================
    std::vector<uint8_t> bytes;
    if (!SerializeMeshletFile(outData, bytes))
    {
        std::cerr << "Error: Invalid MPG3 geometry, cluster hierarchy, page layout or BVH." << std::endl;
        return 1;
    }
    if (!baselib::FileUtil::WriteBinaryFile(outputFile, bytes))
        return 1;

    std::cout << "Successfully wrote " << bytes.size() << " bytes to " << outputFile << std::endl;

    return 0;
}
