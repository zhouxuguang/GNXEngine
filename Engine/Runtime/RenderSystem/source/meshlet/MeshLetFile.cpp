//
//  MeshLetFile.cpp
//  GNXEngine
//

#include "meshlet/MeshLetFile.h"
#include "MeshLetBounds.h"
#include "Runtime/BaseLib/include/FileUtil.h"

#include <cstring>
#include <cmath>
#include <type_traits>
#include <utility>

NS_RENDERSYSTEM_BEGIN

namespace
{
constexpr uint32_t kFileTag = 0x3347504d; // "MPG3"
static_assert(sizeof(Meshlet) == 64 && sizeof(MeshletVertex) == 12);
static_assert(sizeof(MeshletPage) == 20 && sizeof(MeshletGroupPart) == 20);

// 只写固定宽度的数值，容器和数学库对象的内部布局不进入新增文件段。
struct StoredCluster
{
    MeshletBounds bounds;
    float lodBounds[4];
    uint32_t memberOfGroup;
    uint32_t generatedByGroup;
};

struct StoredGroup
{
    uint32_t lodLevel;
    MeshletBounds bounds;
    float parentLodError;
    float parentLodBounds[4];
};
static_assert(sizeof(StoredCluster) == 48 && sizeof(StoredGroup) == 48);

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

bool InLod(const MeshletFileData& data, uint32_t id, uint32_t lod)
{
    return lod < data.lodCount && id >= data.lodMeshletOffsets[lod] &&
           id - data.lodMeshletOffsets[lod] < data.lodMeshletCounts[lod];
}

bool ValidSphere(const mathutil::Vector4f& s)
{
    return std::isfinite(s.x) && std::isfinite(s.y) && std::isfinite(s.z) && std::isfinite(s.w) && s.w >= 0;
}

bool SameSphere(const mathutil::Vector4f& a, const mathutil::Vector4f& b)
{
    return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
}

bool Contains(const mathutil::Vector4f& s, const float* p, float radius)
{
    const double r = double(s.w) - radius + 4 * FLT_EPSILON * s.w;
    return r >= 0 && meshlet_detail::DistanceSquared(s.GetPtr(), p) <= r * r;
}

struct Reader
{
    std::span<const uint8_t> remaining;

    template <typename T>
    bool Read(T& value)
    {
        static_assert(std::is_trivially_copyable_v<T>);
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
    bool ReadCounted(std::vector<T>& values, size_t limit = UINT32_MAX)
    {
        uint32_t count;
        return Read(count) && count <= limit && ReadArray(values, count);
    }
};

bool ReadClusters(Reader& reader, MeshletFileData& data)
{
    if (!reader.Read(data.vertexAttributeCount) ||
        !reader.ReadArray(data.vertexAttributes, uint64_t(data.GetVertexCount()) * data.vertexAttributeCount) ||
        data.meshlets.size() > reader.remaining.size() / sizeof(StoredCluster))
        return false;
    data.clusters.resize(data.meshlets.size());
    for (MeshletCluster& c : data.clusters)
    {
        StoredCluster record;
        if (!reader.Read(record))
            return false;
        c.bounds = record.bounds;
        c.lodBounds = mathutil::Vector4f(record.lodBounds);
        c.memberOfGroup = record.memberOfGroup;
        c.generatedByGroup = record.generatedByGroup;
    }

    uint32_t groupCount;
    if (!reader.Read(groupCount) || groupCount == 0 || groupCount > data.meshlets.size() ||
        groupCount > reader.remaining.size() / (sizeof(StoredGroup) + 3 * sizeof(uint32_t)))
        return false;
    data.groups.resize(groupCount);
    for (MeshletGroup& g : data.groups)
    {
        StoredGroup record;
        if (!reader.Read(record) || !reader.ReadCounted(g.children, kMeshletMaxGroupSize) ||
            !reader.ReadCounted(g.parents, data.meshlets.size()))
            return false;
        g.lodLevel = record.lodLevel;
        g.bounds = record.bounds;
        g.parentLodError = record.parentLodError;
        g.parentLodBounds = mathutil::Vector4f(record.parentLodBounds);
    }
    return true;
}

bool ReadHierarchy(Reader& reader, MeshletFileData& data)
{
    auto& tree = data.hierarchy;
    uint32_t count;
    // 每片恰有一个叶节点，每个内部节点至少有两个子节点。分配前核对整个尾段长度。
    const uint64_t parts = data.groupParts.size();
    if (data.lodCount == 0 || data.lodCount > parts ||
        !reader.Read(tree.rootIndex) || tree.rootIndex != 0 ||
        !reader.ReadArray(tree.lodRoots, data.lodCount) || !reader.Read(count) ||
        count < parts || count >= 2 * parts ||
        reader.remaining.size() != uint64_t(count) * sizeof(MeshletHierarchyNode))
        return false;
    return reader.ReadArray(tree.nodes, count);
}
} // namespace

bool MeshletFileData::HasValidClusterHierarchy() const
{
    const size_t count = meshlets.size();
    if (!ValidGeometry(*this) || clusters.size() != count || groups.empty() || groups.size() > count ||
        uint64_t(vertexAttributeCount) * GetVertexCount() != vertexAttributes.size() ||
        !std::all_of(vertexAttributes.begin(), vertexAttributes.end(), [](float f) { return std::isfinite(f); }))
        return false;
    if (numPartitions == 0 ? (count != 1 || !meshletPartitions.empty())
                           : (numPartitions != groups.size() || meshletPartitions.size() != count))
        return false;

    // 同一个簇作为成员和作为生成结果各有且只有一个来源，只有最细层没有生成组。
    std::vector<bool> member(count, false), generated(count, false);
    for (size_t g = 0; g < groups.size(); ++g)
    {
        const MeshletGroup& group = groups[g];
        if (group.lodLevel >= lodCount || group.children.empty() ||
            group.children.size() > kMeshletMaxGroupSize || !ValidSphere(group.parentLodBounds))
            return false;
        const bool root = group.lodLevel == lodCount - 1;
        if (root != group.parents.empty() ||
            (root ? group.parentLodError != std::numeric_limits<float>::infinity()
                  : !std::isfinite(group.parentLodError)))
            return false;

        MeshletBounds groupBox;
        for (uint32_t id : group.children)
        {
            if (!InLod(*this, id, group.lodLevel) || member[id])
                return false;
            member[id] = true;
            const Meshlet& m = meshlets[id];
            const MeshletCluster& c = clusters[id];
            if (c.memberOfGroup != g || (numPartitions && meshletPartitions[id] != g) ||
                !ValidSphere(m.boundingSphere) || !ValidSphere(c.lodBounds) ||
                !std::isfinite(m.lodError) || m.lodError < 0 || m.lodError > group.parentLodError ||
                m.parentLodError != group.parentLodError || !SameSphere(m.parentBoundingSphere, group.parentLodBounds) ||
                !Contains(group.parentLodBounds, c.lodBounds.GetPtr(), c.lodBounds.w))
                return false;
            if (group.lodLevel == 0)
            {
                if (c.generatedByGroup != kInvalidMeshletGroup || m.lodError != 0 ||
                    !SameSphere(c.lodBounds, m.boundingSphere))
                    return false;
            }
            else if (c.generatedByGroup >= groups.size())
                return false;

            MeshletBounds box;
            for (uint32_t v = 0; v < m.vertexCount; ++v)
            {
                const size_t index = meshletVertices[m.vertexOffset + v];
                const float* pos = vertexPositions.data() + 3 * index;
                if (!Contains(m.boundingSphere, pos, 0) || !Contains(c.lodBounds, pos, 0))
                    return false;
                box.Include(pos);
            }
            if (box != c.bounds)
                return false;
            groupBox.Include(box);
        }
        if (groupBox != group.bounds)
            return false;

        for (uint32_t id : group.parents)
        {
            if (!InLod(*this, id, group.lodLevel + 1) || generated[id] ||
                clusters[id].generatedByGroup != g || meshlets[id].lodError != group.parentLodError ||
                !SameSphere(clusters[id].lodBounds, group.parentLodBounds))
                return false;
            generated[id] = true;
        }
    }
    for (size_t id = 0; id < count; ++id)
        if (!member[id] || generated[id] != (clusters[id].generatedByGroup != kInvalidMeshletGroup))
            return false;
    return true;
}

bool SerializeMeshletFile(const MeshletFileData& data, std::vector<uint8_t>& bytes)
{
    if (!data.HasValidHierarchy())
        return false;

    bytes.clear();
    auto write = [&](std::span<const uint8_t> src) {
        bytes.insert(bytes.end(), src.begin(), src.end());
    };
    auto writeValue = [&](const auto& value) {
        static_assert(std::is_trivially_copyable_v<std::decay_t<decltype(value)>>);
        write({reinterpret_cast<const uint8_t*>(&value), sizeof(value)});
    };
    auto writeArray = [&](const auto& values) {
        if (!values.empty())
            write({reinterpret_cast<const uint8_t*>(values.data()), values.size() * sizeof(values[0])});
    };
    auto writeCounted = [&](const auto& values) {
        writeValue(static_cast<uint32_t>(values.size()));
        writeArray(values);
    };

    writeValue(data.GetVertexCount());
    writeArray(data.vertexPositions);
    writeValue(data.lodCount);
    writeArray(data.lodMeshletOffsets);
    writeArray(data.lodMeshletCounts);
    writeCounted(data.meshlets);
    writeCounted(data.meshletVertices);
    writeCounted(data.meshletTriangles);
    writeValue(data.numPartitions);
    writeArray(data.meshletPartitions);

    writeValue(kFileTag);
    writeCounted(data.pages);
    writeCounted(data.groupParts);
    writeValue(data.vertexAttributeCount);
    writeArray(data.vertexAttributes);
    for (const MeshletCluster& c : data.clusters)
    {
        const auto& s = c.lodBounds;
        writeValue(StoredCluster{c.bounds, {s.x, s.y, s.z, s.w}, c.memberOfGroup, c.generatedByGroup});
    }
    writeValue(static_cast<uint32_t>(data.groups.size()));
    for (const MeshletGroup& g : data.groups)
    {
        const auto& s = g.parentLodBounds;
        writeValue(StoredGroup{g.lodLevel, g.bounds, g.parentLodError, {s.x, s.y, s.z, s.w}});
        writeCounted(g.children);
        writeCounted(g.parents);
    }
    writeValue(data.hierarchy.rootIndex);
    writeArray(data.hierarchy.lodRoots);
    writeCounted(data.hierarchy.nodes);
    return true;
}

bool DeserializeMeshletFile(std::span<const uint8_t> bytes, MeshletFileData& outData)
{
    Reader reader{bytes};
    MeshletFileData data;
    uint32_t vertexCount, tag;
    if (!reader.Read(vertexCount) || !reader.ReadArray(data.vertexPositions, uint64_t(vertexCount) * 3) ||
        !reader.Read(data.lodCount) || !reader.ReadArray(data.lodMeshletOffsets, data.lodCount) ||
        !reader.ReadArray(data.lodMeshletCounts, data.lodCount) ||
        !reader.ReadCounted(data.meshlets) || !reader.ReadCounted(data.meshletVertices) ||
        !reader.ReadCounted(data.meshletTriangles) || !reader.Read(data.numPartitions) ||
        (data.numPartitions && !reader.ReadArray(data.meshletPartitions, data.meshlets.size())) ||
        !reader.Read(tag) || tag != kFileTag ||
        !reader.ReadCounted(data.pages, data.meshlets.size()) ||
        !reader.ReadCounted(data.groupParts, data.meshlets.size()) ||
        !ReadClusters(reader, data) || !ReadHierarchy(reader, data) ||
        !reader.remaining.empty() || !data.HasValidHierarchy())
        return false;

    outData = std::move(data);
    return true;
}

bool LoadMeshletFile(const std::string& filePath, MeshletFileData& outData)
{
    return DeserializeMeshletFile(baselib::FileUtil::ReadBinaryFile(filePath), outData);
}

NS_RENDERSYSTEM_END
