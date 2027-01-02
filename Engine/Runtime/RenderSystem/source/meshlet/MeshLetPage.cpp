//
//  MeshLetPage.cpp
//  GNXEngine
//
//  论文 §4.4.2，算法 4.5。依次装入整簇，不回填之前的页。
//

#include "meshlet/MeshLetBuilder.h"
#include "meshlet/MeshLetFile.h"

NS_RENDERSYSTEM_BEGIN

namespace
{
// 生成和校验共用一次顺序扫描。校验时直接对照磁盘中的记录，无需复制两张表。
template <typename OnPage, typename OnPart>
bool WalkPageLayout(const MeshletFileData& data, OnPage onPage, OnPart onPart)
{
    const size_t count = data.meshlets.size();
    if (count > UINT32_MAX || data.lodMeshletOffsets.size() != data.lodCount ||
        data.lodMeshletCounts.size() != data.lodCount ||
        data.clusters.size() != count || data.groups.size() > count)
        return false;

    uint32_t pageIndex = 0;
    uint32_t groupCount = 0;
    uint32_t nextMeshlet = 0;
    uint32_t groupSize = 0;
    MeshletPage page{};
    MeshletGroupPart part{};
    for (uint32_t lod = data.lodCount; lod-- > 0;)
    {
        // §4.4.1 物理顺序为粗到细，分区号按首次出现顺序全局递增。
        const uint32_t start = data.lodMeshletOffsets[lod];
        const uint32_t size = data.lodMeshletCounts[lod];
        if (start != nextMeshlet || size == 0 || size > count - start)
            return false;
        nextMeshlet += size;

        for (uint32_t i = start; i < nextMeshlet; ++i)
        {
            const Meshlet& m = data.meshlets[i];
            if (m.vertexCount == 0 || m.vertexCount > kMeshletMaxVertices ||
                m.triangleCount == 0 || m.triangleCount > kMeshletMaxTriangles)
                return false;

            const uint32_t group = data.clusters[i].memberOfGroup;
            if (group >= data.groups.size() || data.groups[group].lodLevel != lod)
                return false;
            const bool newGroup = i == start || group != part.groupIndex;
            if (newGroup)
            {
                if (group != groupCount)
                    return false;
                ++groupCount;
                groupSize = 0;
            }
            // 页切换不重置组大小，跨页的切片共享同一个 32 簇上限。
            if (++groupSize > kMeshletMaxGroupSize)
                return false;

            const uint64_t bytes = MeshletStorageBytes(m, data.vertexAttributeCount);
            const bool newPage = page.usedBytes + bytes > MeshletPageCapacity(pageIndex);
            // 换页时即便没有换组也要结束切片，换组时则继续利用当前页剩余空间。
            if (newPage || newGroup)
            {
                if (part.meshletCount != 0 && !onPart(part))
                    return false;
                if (newPage)
                {
                    if (page.meshletCount == 0 || !onPage(page))
                        return false;
                    ++pageIndex;
                    page = {i, 0, page.firstPart + page.partCount, 0, 0};
                    if (bytes > MeshletPageCapacity(pageIndex))
                        return false;
                }
                part = {group, pageIndex, lod, i, 0};
                ++page.partCount;
            }

            page.usedBytes += static_cast<uint32_t>(bytes);
            ++page.meshletCount;
            ++part.meshletCount;
        }
    }

    if (nextMeshlet != count || groupCount != data.groups.size())
        return false;
    if (count == 0)
        return true;
    return onPart(part) && onPage(page);
}
} // namespace

bool MeshletBuilder::AllocatePages(MeshletFileData& data)
{
    if (!data.meshlets.empty() && !data.HasValidClusterHierarchy())
        return false;

    std::vector<MeshletPage> pages;
    std::vector<MeshletGroupPart> parts;
    if (!WalkPageLayout(data,
        [&](const MeshletPage& page) { pages.push_back(page); return true; },
        [&](const MeshletGroupPart& part) { parts.push_back(part); return true; }))
        return false;

    // §4.6.1 算法 4.7。按粗到细的页序遍历，父簇只会位于本页或之前的页。
    std::vector<uint32_t> meshletPages(data.meshlets.size());
    std::vector<uint32_t> lastSeen(pages.size(), UINT32_MAX);
    std::vector<MeshletFileData::PageDependencyRange> ranges(pages.size());
    std::vector<uint32_t> dependencies;
    for (uint32_t i = 0; i < pages.size(); ++i)
    {
        const auto& page = pages[i];
        std::fill_n(meshletPages.begin() + page.firstMeshlet, page.meshletCount, i);
        auto& range = ranges[i];
        range.start = static_cast<uint32_t>(dependencies.size());
        for (uint32_t j = 0; j < page.partCount; ++j)
        {
            const auto& part = parts[page.firstPart + j];
            for (uint32_t parent : data.groups[part.groupIndex].parents)
            {
                const uint32_t parentPage = meshletPages[parent];
                if (parentPage == i || lastSeen[parentPage] == i)
                {
                    continue;
                }
                if (dependencies.size() == UINT32_MAX)
                {
                    return false;
                }
                lastSeen[parentPage] = i;
                dependencies.push_back(parentPage);
                ++range.count;
            }
        }
    }

    data.pageDependencyRanges.swap(ranges);
    data.pageDependencies.swap(dependencies);
    data.pages.swap(pages);
    data.groupParts.swap(parts);
    data.hierarchy = {}; // 原有叶节点的切片号、页内偏移和请求区间可能已失效。
    return true;
}

bool MeshletFileData::HasValidPageLayout() const
{
    size_t pageIndex = 0;
    size_t partIndex = 0;
    const bool valid = WalkPageLayout(*this,
        [&](const MeshletPage& page) {
            return pageIndex < pages.size() && pages[pageIndex++] == page;
        },
        [&](const MeshletGroupPart& part) {
            return partIndex < groupParts.size() && groupParts[partIndex++] == part;
        });
    return valid && pageIndex == pages.size() && partIndex == groupParts.size();
}

NS_RENDERSYSTEM_END
