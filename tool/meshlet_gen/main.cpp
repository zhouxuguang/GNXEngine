//
//  main.cpp
//  meshlet_gen
//
//  Meshlet Generation Tool
//
//  Loads a 3D mesh via the engine's MeshImporter (assimp-based),
//  deduplicates vertex positions to match unique position count (like MeshLab),
//  builds meshlets, and writes the result to a binary file.
//
//  See MeshLetFile.h for the binary layout and logical LOD indexing.
//

#include <algorithm>
#include <cstdint>
#include <limits>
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
    std::cerr << "Usage: " << appName << " <input_mesh> <output_file>" << std::endl;
    std::cerr << std::endl;
    std::cerr << "  Reads a mesh from <input_mesh> (obj/fbx/gltf/glb) using the" << std::endl;
    std::cerr << "  engine's MeshImporter, deduplicates positions, builds" << std::endl;
    std::cerr << "  meshlets, and writes them to <output_file>." << std::endl;
}

// 在 Morton 排序前判断最粗层是否一定能装入根页。每次换页浪费的空间
// 小于本层最大的簇，预留这部分空间后，组内排序不会影响容量保证。
static bool FitsRootBudget(const MeshletFileData& data)
{
    uint64_t total = 0;
    uint64_t largest = 0;
    for (size_t i = data.lodMeshletOffsets.back(); i < data.meshlets.size(); ++i)
    {
        const uint64_t bytes = MeshletStorageBytes(data.meshlets[i]);
        total += bytes;
        largest = std::max(largest, bytes);
    }
    return total + (kMeshletMaxRootPages - 1) * largest <= kMeshletMaxRootPages * kMeshletRootPageBytes;
}

// -----------------------------------------------------------------------
// Deduplicate vertex positions using meshoptimizer, rebuild indices.
// The engine's MeshImporter expands vertices per (pos+normal+uv+tangent),
// but we only need unique vertex positions for meshlet building.
// -----------------------------------------------------------------------
static void DeduplicatePositions(
    const std::vector<float>& expandedPositions,
    const std::vector<uint32_t>& expandedIndices,
    std::vector<float>& outPositions,
    std::vector<uint32_t>& outIndices)
{
    const size_t vertexCount = expandedPositions.size() / 3;

    std::vector<uint32_t> remap(vertexCount);
    const size_t uniqueCount = meshopt_generateVertexRemap(
        remap.data(),
        expandedIndices.data(), expandedIndices.size(),
        expandedPositions.data(), vertexCount,
        sizeof(float) * 3);

    outIndices.resize(expandedIndices.size());
    meshopt_remapIndexBuffer(outIndices.data(), expandedIndices.data(),
                             expandedIndices.size(), remap.data());

    outPositions.resize(uniqueCount * 3);
    meshopt_remapVertexBuffer(outPositions.data(), expandedPositions.data(),
                              vertexCount, sizeof(float) * 3, remap.data());
}

// -----------------------------------------------------------------------
// Main function
// -----------------------------------------------------------------------
int main(int argc, char* argv[])
{
    if (argc < 3)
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
    // 3. Deduplicate to unique positions only
    // ===================================================================
    std::vector<float>    dedupPositions;
    std::vector<uint32_t> dedupIndices;
    DeduplicatePositions(expandedPositions, expandedIndices, dedupPositions, dedupIndices);

    const uint32_t dedupVertexCount = static_cast<uint32_t>(dedupPositions.size() / 3);
    std::cout << "  Unique positions (after dedup): " << dedupVertexCount << std::endl;
    std::cout << "  Index count:                    " << dedupIndices.size() << std::endl;

    // ===================================================================
    // 4. 使用 MeshletBuilder 构建 meshlet（含 METIS 连通图分区）
    // ===================================================================
    std::cout << "\n--- Building Meshlets with MeshletBuilder ---" << std::endl;

    MeshletBuilder builder;
    constexpr uint32_t groupSize = 120;
    builder.SetGroupTargetSize(groupSize);
    builder.SetMinMeshletsForPartition(2); // 必要时继续简化到根页容得下最粗层。
    MeshletFileData outData;
    if (!builder.Build(dedupPositions.data(), dedupVertexCount,
                       dedupIndices.data(), dedupIndices.size(),
                       outData))
    {
        std::cerr << "Error: MeshletBuilder::Build failed." << std::endl;
        return 1;
    }

    const uint32_t vertexCount = static_cast<uint32_t>(outData.vertexPositions.size() / 3);
    std::cout << "  Vertex count:   " << vertexCount << std::endl;
    std::cout << "  LOD 0 meshlets: " << outData.meshlets.size() << std::endl;
    std::cout << "  Groups:         " << outData.numPartitions << std::endl;

    // ===================================================================
    // 5. 递归构建 LOD 层级：MergeGroups → Simplify → BuildMeshlets
    // ===================================================================
    if (outData.numPartitions > 0)
    {
        std::cout << "\n--- Building LOD Hierarchy ---" << std::endl;

        while (outData.lodCount < static_cast<uint32_t>(builder.GetMaxLodLevels()) &&
               (outData.lodMeshletCounts.back() >= groupSize || !FitsRootBudget(outData)) &&
               builder.BuildNextLOD(outData))
        {
            std::cout << "  LOD " << outData.lodCount - 1 << ": "
                      << outData.lodMeshletCounts.back() << " meshlets"
                      << std::endl;
        }

        // ---- 根节点特殊处理：最后一级 LOD 的 meshlet 设置 lodError = INF ----
        if (outData.lodCount > 1)
        {
            uint32_t lastLodStart = outData.lodMeshletOffsets.back();
            uint32_t lastLodCount = outData.lodMeshletCounts.back();
            for (uint32_t i = lastLodStart; i < lastLodStart + lastLodCount; ++i)
            {
                outData.meshlets[i].lodError = std::numeric_limits<float>::infinity();
            }
            std::cout << "  Root LOD (" << outData.lodCount - 1 << "): "
                      << lastLodCount << " meshlets, lodError=inf" << std::endl;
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
              << outData.numPartitions << " groups, Morton sorted." << std::endl;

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
    // 8. Write to file
    // ===================================================================
    std::vector<uint8_t> bytes;
    if (!SerializeMeshletFile(outData, bytes))
    {
        std::cerr << "Error: Invalid meshlet geometry or page layout." << std::endl;
        return 1;
    }
    if (!baselib::FileUtil::WriteBinaryFile(outputFile, bytes))
        return 1;

    std::cout << "Successfully wrote " << bytes.size() << " bytes to " << outputFile << std::endl;

    return 0;
}
