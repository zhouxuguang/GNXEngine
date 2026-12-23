#ifndef GNXENGINE_RENDERSYSYTEM_FRAMEGRAPH_FRAMEGRAPHTEXTURE_H
#define GNXENGINE_RENDERSYSYTEM_FRAMEGRAPH_FRAMEGRAPHTEXTURE_H

#include "Runtime/RenderCore/include/CommandBuffer.h"
#include "../RSDefine.h"

NS_RENDERSYSTEM_BEGIN

class RENDERSYSTEM_API FrameGraphTexture
{
public:
	struct Desc
	{
		char name[64] = {};
		RenderCore::Rect2D extent;
		uint32_t depth = 1;
		uint32_t numMipLevels = 1;
		uint32_t layers = 1;
		RenderCore::TextureFormat format = RenderCore::kTexFormatInvalid;
		// 片上瞬态渲染目标（对应 Metal Memoryless / Vulkan Transient）。
		// 仅适用于「单 pass 内写完即弃、不被任何 shader 采样」的中间 RT；
		// 绑定到 RenderPass 时 load/store 会被后端强制为 DONT_CARE。
		bool memoryless = false;

		// 便捷的名称设置方法
		void SetName(const char* str)
		{
			snprintf(name, sizeof(name), "%s", str ? str : "");
		}
		
		void SetName(const std::string& str)
		{
			snprintf(name, sizeof(name), "%s", str.c_str());
		}

		//bool shadowSampler{ false };
		//WrapMode wrapMode{ WrapMode::ClampToEdge };
		//RenderCore::SamplerWrapMode filter = TexelFilter::Linear;
	};

	void create(const Desc& desc, void* allocator);
	void destroy(const Desc& desc, void* allocator);

	void preRead(const Desc& desc, uint32_t flags, void* context);
	void preWrite(const Desc& desc, uint32_t flags, void* context);

	static std::string toString(const Desc& desc);

	RenderCore::RCTexturePtr texture = nullptr;

private:
	RenderCore::ResourceAccessType DetermineAccessFlags(const Desc& desc, uint32_t flags, bool isWrite) const;
};

NS_RENDERSYSTEM_END

#endif
