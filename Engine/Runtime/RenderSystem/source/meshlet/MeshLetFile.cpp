//
//  MeshLetFile.cpp
//  GNXEngine
//

#include "meshlet/MeshLetFile.h"
#include "Runtime/BaseLib/include/FileUtil.h"

#include <cstring>
#include <utility>

NS_RENDERSYSTEM_BEGIN

namespace
{
constexpr uint32_t kPageTag = 0x3147504d; // "MPG1" (little-endian)
static_assert(sizeof(Meshlet) == 64 && sizeof(MeshletVertex) == 12);
static_assert(sizeof(MeshletPage) == 20 && sizeof(MeshletGroupPart) == 20);

// 检查实际引用范围。页中的位置按簇内索引展开，因此全局顶点号和
// 三角形中的三个局部顶点号都必须有效。
bool ValidGeometry(const MeshletFileData& data)
{
    if (data.meshlets.empty() || data.meshlets.size() > UINT32_MAX ||
        data.vertexPositions.size() % 3 != 0 || data.vertexPositions.size() / 3 > UINT32_MAX ||
        data.meshletVertices.size() > UINT32_MAX || data.meshletTriangles.size() > UINT32_MAX ||
        data.lodCount == 0 || data.lodMeshletOffsets.size() != data.lodCount ||
        data.lodMeshletCounts.size() != data.lodCount)
        return false;

    uint64_t total = 0;
    for (uint32_t lod = 0; lod < data.lodCount; ++lod)
    {
        const uint32_t count = data.lodMeshletCounts[lod];
        if (count == 0 || uint64_t(data.lodMeshletOffsets[lod]) + count > data.meshlets.size())
            return false;
        total += count;
    }
    if (total != data.meshlets.size())
        return false;

    for (uint32_t vertex : data.meshletVertices)
        if (vertex >= data.GetVertexCount())
            return false;

    size_t vertices = 0;
    size_t triangles = 0;
    for (const Meshlet& m : data.meshlets)
    {
        if (m.vertexOffset != vertices || m.triangleOffset != triangles ||
            m.vertexCount == 0 || m.vertexCount > kMeshletMaxVertices ||
            m.triangleCount == 0 || m.triangleCount > kMeshletMaxTriangles ||
            m.vertexCount > data.meshletVertices.size() - vertices ||
            m.triangleCount > data.meshletTriangles.size() - triangles)
            return false;

        vertices += m.vertexCount;
        for (uint32_t t = 0; t < m.triangleCount; ++t)
        {
            const uint32_t packed = data.meshletTriangles[triangles++];
            if ((packed & 255) >= m.vertexCount || ((packed >> 8) & 255) >= m.vertexCount ||
                ((packed >> 16) & 255) >= m.vertexCount)
                return false;
        }
    }
    return vertices == data.meshletVertices.size() && triangles == data.meshletTriangles.size();
}

struct Reader
{
    std::span<const uint8_t> remaining;

    bool Read(uint32_t& value)
    {
        if (remaining.size() < sizeof(value))
            return false;
        std::memcpy(&value, remaining.data(), sizeof(value));
        remaining = remaining.subspan(sizeof(value));
        return true;
    }

    template <typename T>
    bool ReadArray(std::vector<T>& values, uint64_t count)
    {
        if (count > remaining.size() / sizeof(T))
            return false;
        const size_t size = static_cast<size_t>(count) * sizeof(T);
        values.resize(static_cast<size_t>(count));
        if (size != 0)
            std::memcpy(values.data(), remaining.data(), size);
        remaining = remaining.subspan(size);
        return true;
    }

    template <typename T>
    bool ReadCounted(std::vector<T>& values)
    {
        uint32_t count;
        return Read(count) && ReadArray(values, count);
    }
};
} // namespace

bool SerializeMeshletFile(const MeshletFileData& data, std::vector<uint8_t>& bytes)
{
    if (!ValidGeometry(data) || !data.HasValidPageLayout())
        return false;

    bytes.clear();
    auto write = [&](std::span<const uint8_t> src) {
        bytes.insert(bytes.end(), src.begin(), src.end());
    };
    auto writeU32 = [&](uint32_t value) {
        write({reinterpret_cast<const uint8_t*>(&value), sizeof(value)});
    };
    auto writeArray = [&](const auto& values) {
        if (!values.empty())
            write({reinterpret_cast<const uint8_t*>(values.data()), values.size() * sizeof(values[0])});
    };
    auto writeCounted = [&](const auto& values) {
        writeU32(static_cast<uint32_t>(values.size()));
        writeArray(values);
    };

    writeU32(data.GetVertexCount());
    writeArray(data.vertexPositions);
    writeU32(data.lodCount);
    writeArray(data.lodMeshletOffsets);
    writeArray(data.lodMeshletCounts);
    writeCounted(data.meshlets);
    writeCounted(data.meshletVertices);
    writeCounted(data.meshletTriangles);
    writeU32(data.numPartitions);
    writeArray(data.meshletPartitions);

    writeU32(kPageTag);
    writeCounted(data.pages);
    writeCounted(data.groupParts);
    return true;
}

bool DeserializeMeshletFile(std::span<const uint8_t> bytes, MeshletFileData& outData)
{
    Reader reader{bytes};
    MeshletFileData data;
    uint32_t vertexCount;
    if (!reader.Read(vertexCount) || !reader.ReadArray(data.vertexPositions, uint64_t(vertexCount) * 3) ||
        !reader.Read(data.lodCount) || !reader.ReadArray(data.lodMeshletOffsets, data.lodCount) ||
        !reader.ReadArray(data.lodMeshletCounts, data.lodCount) ||
        !reader.ReadCounted(data.meshlets) || !reader.ReadCounted(data.meshletVertices) ||
        !reader.ReadCounted(data.meshletTriangles) || !reader.Read(data.numPartitions) ||
        (data.numPartitions && !reader.ReadArray(data.meshletPartitions, data.meshlets.size())) ||
        !ValidGeometry(data))
        return false;

    // 旧文件以分区数据结尾。只有明确匹配 MPG1 的完整附加段才可作为页表。
    if (!reader.remaining.empty())
    {
        uint32_t tag;
        if (!reader.Read(tag) || tag != kPageTag || !reader.ReadCounted(data.pages) ||
            !reader.ReadCounted(data.groupParts) || !reader.remaining.empty() ||
            !data.HasValidPageLayout())
            return false;
    }

    outData = std::move(data);
    return true;
}

bool LoadMeshletFile(const std::string& filePath, MeshletFileData& outData)
{
    return DeserializeMeshletFile(baselib::FileUtil::ReadBinaryFile(filePath), outData);
}

NS_RENDERSYSTEM_END
