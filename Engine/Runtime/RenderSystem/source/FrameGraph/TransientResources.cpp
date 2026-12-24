#include "FrameGraph/TransientResources.h"


// desc的hash值
// 注意：不能对 Desc 结构体整体做裸内存哈希。结构体尾部存在编译器填充的
// padding 字节，且 Rect2D 的 width/height 在部分构造路径下可能未初始化，
// 这些字节的值是不确定的，会让池 key 每帧变化，导致每帧都新建 GPU 资源（内存泄漏）。
// 这里改为只对决定物理资源的字段逐个哈希，避免把 padding 纳入 key。
namespace
{
inline void HashCombine(std::size_t& seed, std::size_t value)
{
    seed ^= value + 0x9e3779b9u + (seed << 6) + (seed >> 2);
}
}

namespace std
{

template<> struct hash<RenderSystem::FrameGraphTexture::Desc>
{
    std::size_t operator()(const RenderSystem::FrameGraphTexture::Desc &desc) const noexcept
    {
        std::size_t h = 0;
        HashCombine(h, std::hash<uint32_t>{}(static_cast<uint32_t>(desc.format)));
        HashCombine(h, std::hash<int>{}(desc.extent.width));
        HashCombine(h, std::hash<int>{}(desc.extent.height));
        HashCombine(h, std::hash<uint32_t>{}(desc.depth));
        HashCombine(h, std::hash<uint32_t>{}(desc.numMipLevels));
        HashCombine(h, std::hash<uint32_t>{}(desc.layers));
        HashCombine(h, std::hash<bool>{}(desc.memoryless));
        return h;
    }
};

template<> struct hash<RenderSystem::FrameGraphBuffer::Desc>
{
    std::size_t operator()(const RenderSystem::FrameGraphBuffer::Desc &desc) const noexcept
    {
        return std::hash<uint32_t>{}(desc.size);
    }
};

} // namespace std

NS_RENDERSYSTEM_BEGIN

namespace
{

template<typename T> using ResourcePool = std::vector<TransientResources::ResourceEntry<T>>;

template<typename T>
void HeartBeat(std::vector<T> &objects, std::unordered_map<std::size_t, ResourcePool<T> > &pools, float deltaTime)
{
	constexpr auto kMaxIdleTime = 1.0f; // in seconds

	auto poolIt = pools.begin();
	while (poolIt != pools.end())
	{
		auto &[_, pool] = *poolIt;
		if (pool.empty())
		{
			poolIt = pools.erase(poolIt);
		}
		else
		{
			auto objectIt = pool.begin();
			while (objectIt != pool.cend())
            {
                auto &[object, idleTime] = *objectIt;
                idleTime += deltaTime;
                if (idleTime >= kMaxIdleTime)
                {
                    std::erase(objects, object);
                    objectIt = pool.erase(objectIt);
                }
                else
                {
                    ++objectIt;
                }
			}
			++poolIt;
		}
	}
}

} // namespace

//
// TransientResources class:
//

TransientResources::TransientResources(RenderCore::RenderDevicePtr renderDevice) : mRenderDevice(renderDevice) {}

TransientResources::~TransientResources()
{
	// 清理纹理
	for (auto &texture : mTextures)
    {
        if (texture)
        {
            //m_resourceNameCache.erase(texture.get());
            texture.reset();
        }
    }

	// 清理 Buffer
	for (auto &buffer : mBuffers)
    {
        if (buffer)
        {
            //m_resourceNameCache.erase(buffer.get());
            buffer.reset();
        }
    }

	// 清理池
	mTexturePools.clear();
	mBufferPools.clear();

	mTextures.clear();
	mBuffers.clear();

	// 清理名称缓存
	//m_resourceNameCache.clear();
}

void TransientResources::Update(float deltaTime)
{
    HeartBeat(mTextures, mTexturePools, deltaTime);
    HeartBeat(mBuffers, mBufferPools, deltaTime);
}

RenderCore::RCTexturePtr TransientResources::acquireTexture(const FrameGraphTexture::Desc &desc)
{
    const auto h = std::hash<FrameGraphTexture::Desc>{}(desc);
    auto &pool = mTexturePools[h];
    RenderCore::RCTexturePtr texture;
    if (!pool.empty())
    {
        texture = std::move(pool.back().resource);
        pool.pop_back();
    }

    if (!texture)
    {
        // memoryless 纹理不能采样，只能作为 render pass attachment，因此不带 ShaderRead。
        const auto usage = desc.memoryless
            ? (RenderCore::TextureUsage::TextureUsageRenderTarget |
               RenderCore::TextureUsage::TextureUsageMemoryless)
            : (RenderCore::TextureUsage::TextureUsageShaderRead |
               RenderCore::TextureUsage::TextureUsageRenderTarget);
        if (desc.depth == 1)
        {
            texture = mRenderDevice->CreateTexture2D(desc.format, usage, desc.extent.width,
                                                     desc.extent.height, desc.numMipLevels);
        }
        else
        {
            texture = mRenderDevice->CreateTexture3D(desc.format, usage, desc.extent.width,
                                                     desc.extent.height, desc.depth, desc.numMipLevels);
        }
        if (!texture)
            return nullptr;
        mTextures.push_back(texture);
    }

    SetDebugName(texture, desc.name);
    return texture;
}

void TransientResources::releaseTexture(const FrameGraphTexture::Desc &desc, RenderCore::RCTexturePtr texture)
{
    const auto h = std::hash<FrameGraphTexture::Desc>{}(desc);
    mTexturePools[h].push_back({texture, 0.0f});
}

RenderCore::RCBufferPtr TransientResources::acquireBuffer(const FrameGraphBuffer::Desc &desc)
{
    const auto h = std::hash<FrameGraphBuffer::Desc>{}(desc);
    auto &pool = mBufferPools[h];
    if (pool.empty())
    {
        auto buffer = mRenderDevice->CreateBuffer(
            RenderCore::RCBufferDesc(desc.size, RenderCore::RCBufferUsage::StorageBuffer | 
                RenderCore::RCBufferUsage::VertexBuffer | RenderCore::RCBufferUsage::IndirectBuffer |
                RenderCore::RCBufferUsage::TransferSrc | RenderCore::RCBufferUsage::TransferDst));

        // 设置调试名称
        SetDebugName(buffer, desc.name);

        mBuffers.push_back(buffer);
        auto ptr = mBuffers.back();
        return ptr;
    }
    else
    {
        auto buffer = pool.back().resource;
        pool.pop_back();

        // 从资源池复用时也要更新名称
        SetDebugName(buffer, desc.name);

        return buffer;
    }
}

void TransientResources::releaseBuffer(const FrameGraphBuffer::Desc &desc, RenderCore::RCBufferPtr buffer)
{
    const auto h = std::hash<FrameGraphBuffer::Desc>{}(desc);
    mBufferPools[h].push_back({buffer, 0.0f});
}

void TransientResources::SetDebugName(RenderCore::RCTexturePtr texture, const std::string& name)
{
    texture->SetName(name.c_str());
}

void TransientResources::SetDebugName(RenderCore::RCBufferPtr buffer, const std::string& name)
{
    buffer->SetName(name.c_str());
}

NS_RENDERSYSTEM_END
