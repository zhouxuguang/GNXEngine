//
//  Mesh.cpp
//  GNXEngine
//
//  Created by zhouxuguang on 2022/5/27.
//

#include "Mesh.h"
#include "Runtime/BaseLib/include/LogService.h"
#include <algorithm>
#include <limits>
#include <mutex>

NS_RENDERSYSTEM_BEGIN

namespace
{
// Bistro 室内的网格数已超过部分 Vulkan 设备的采样器上限。
// 默认采样器不可变，可在同一设备上共享。弱引用不延长设备和采样器的生命周期。
TextureSamplerPtr GetDefaultMeshSampler(const RenderDevicePtr& device)
{
    static std::mutex mutex;
    static std::weak_ptr<RenderDevice> owner;
    static std::weak_ptr<TextureSampler> cached;
    std::lock_guard lock(mutex);
    if (owner.lock() == device)
    {
        if (auto sampler = cached.lock())
            return sampler;
    }
    auto sampler = device->CreateSamplerWithDescriptor(SamplerDesc{});
    owner = device;
    cached = sampler;
    return sampler;
}
}

Mesh::Mesh()
{
    //
}

Mesh::~Mesh()
{
    LOG_INFO("Mesh::~Mesh()");
}

void Mesh::SetPositions(Vector3f const* data, size_t count)
{
    if (count > std::numeric_limits<uint32_t>::max())
    {
        LOG_INFO("Mesh.vertices is too large. A mesh may not have more than 65000 vertices.");
        return;
    }

    size_t prevCount = GetVertexCount();

    // Make sure we'll not be overrunning the buffer
    if (GetVertexCount() < count)
        count = GetVertexCount();

    strided_copy(data, data + count, GetPositionBegin());
}

void Mesh::SetUv(int uvIndex, Vector2f const* data, size_t count)
{
    if (count > std::numeric_limits<uint32_t>::max())
    {
        LOG_INFO("Mesh.vertices is too large. A mesh may not have more than 65000 vertices.");
        return;
    }

    size_t prevCount = GetVertexCount();

    // Make sure we'll not be overrunning the buffer
    if (GetVertexCount() < count)
        count = GetVertexCount();

    strided_copy(data, data + count, GetUvBegin(uvIndex));
}

void Mesh::SetColors(uint32_t const* data, size_t count)
{
    if (count > std::numeric_limits<uint32_t>::max())
    {
        LOG_INFO("Mesh.vertices is too large. A mesh may not have more than 65000 vertices.");
        return;
    }

    size_t prevCount = GetVertexCount();

    // Make sure we'll not be overrunning the buffer
    if (GetVertexCount() < count)
        count = GetVertexCount();

    strided_copy(data, data + count, GetColorBegin());
}

void Mesh::SetIndices(uint32_t const* data, size_t count)
{
    mIndices.resize(count);
    std::copy(data, data + count, mIndices.begin());
}

void Mesh::AddSubMeshInfo(const SubMeshInfo& subMeshInfo)
{
    mSubMeshInfos.push_back(subMeshInfo);
}

void Mesh::ClearSubMeshInfos()
{
    mSubMeshInfos.clear();
}

void Mesh::SetUpBuffer()
{
    const auto device = GetRenderDevice();
    if (!device)
    {
        return;
    }
    mVertexBuffer = device->CreateVertexBuffer(mVertexData.GetDataPtr(),
            (uint32_t)mVertexData.GetDataSize(), StorageModePrivate);

    if (!mIndices.empty())
    {
        mIndexBuffer = device->CreateIndexBuffer(mIndices.data(),
                (uint32_t)mIndices.size() * sizeof(uint32_t));
    }
    mTextureSampler = GetDefaultMeshSampler(device);

    ComputeSubMeshBounds();
}

void Mesh::UpdateIndices(const uint32_t* data, size_t count)
{
    mIndices.assign(data, data + count);

    // Update first SubMeshInfo
    if (!mSubMeshInfos.empty())
    {
        mSubMeshInfos[0].indexCount = (uint32_t)count;
    }

    // Recreate GPU index buffer (old buffer is released via shared_ptr,
    // VulkanGarbageCollector handles deferred destruction)
    mIndexBuffer = GetRenderDevice()->CreateIndexBuffer(
        mIndices.data(),
        (uint32_t)mIndices.size() * sizeof(uint32_t));

    ComputeSubMeshBounds();
}

void Mesh::ComputeSubMeshBounds()
{
    mSubMeshBoundsMin.clear();
    mSubMeshBoundsMax.clear();
    mSubMeshBoundsMin.reserve(mSubMeshInfos.size());
    mSubMeshBoundsMax.reserve(mSubMeshInfos.size());

    const float kInf = std::numeric_limits<float>::max();

    if (!HasChannel(kShaderChannelPosition))
    {
        // 无位置数据：无法计算包围盒，使用极大包围盒保证永不被剔除。
        for (size_t i = 0; i < mSubMeshInfos.size(); ++i)
        {
            mSubMeshBoundsMin.emplace_back(-kInf, -kInf, -kInf);
            mSubMeshBoundsMax.emplace_back(kInf, kInf, kInf);
        }
        return;
    }

    const StrideIterator<Vector3f> positions = GetPositionBegin();
    const uint32_t vertexCount = GetVertexCount();
    const uint32_t indexCount = (uint32_t)mIndices.size();

    for (const SubMeshInfo& sub : mSubMeshInfos)
    {
        Vector3f mn(kInf, kInf, kInf);
        Vector3f mx(-kInf, -kInf, -kInf);

        if (indexCount > 0 && sub.indexCount > 0)
        {
            const uint32_t start = std::min<uint32_t>(sub.firstIndex, indexCount);
            const uint32_t end = std::min<uint32_t>(sub.firstIndex + sub.indexCount, indexCount);
            for (uint32_t i = start; i < end; ++i)
            {
                const int32_t vid = (int32_t)mIndices[i] + sub.baseVertex;
                if (vid < 0 || vid >= (int32_t)vertexCount)
                    continue;
                const Vector3f& p = positions[(size_t)vid];
                mn.x = std::min(mn.x, p.x);
                mn.y = std::min(mn.y, p.y);
                mn.z = std::min(mn.z, p.z);
                mx.x = std::max(mx.x, p.x);
                mx.y = std::max(mx.y, p.y);
                mx.z = std::max(mx.z, p.z);
            }
        }

        // 无效/空 submesh：使用极大包围盒，保证不会被剔除（避免误剔除）。
        if (mn.x > mx.x)
        {
            mn = Vector3f(-kInf, -kInf, -kInf);
            mx = Vector3f(kInf, kInf, kInf);
        }

        mSubMeshBoundsMin.push_back(mn);
        mSubMeshBoundsMax.push_back(mx);
    }
}

bool Mesh::GetSubMeshBounds(int index, mathutil::Vector3f& outMin, mathutil::Vector3f& outMax) const
{
    if (index < 0 || index >= (int)mSubMeshBoundsMin.size() || index >= (int)mSubMeshBoundsMax.size())
    {
        const float kInf = std::numeric_limits<float>::max();
        outMin = Vector3f(-kInf, -kInf, -kInf);
        outMax = Vector3f(kInf, kInf, kInf);
        return false;
    }
    outMin = mSubMeshBoundsMin[index];
    outMax = mSubMeshBoundsMax[index];
    return true;
}

NS_RENDERSYSTEM_END
