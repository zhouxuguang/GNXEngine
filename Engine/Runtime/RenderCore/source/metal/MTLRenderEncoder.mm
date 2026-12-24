//
//  MTLRenderEncoder.mm
//  GNXEngine
//
//  Created by zhouxuguang on 2022/8/27.
//

#include "MTLRenderEncoder.h"
#include "MTLUniformBuffer.h"
#include "MTLTextureSampler.h"
#include "MTLGraphicsPipeline.h"
#include "MTLTextureBase.h"
#include "MTLRCBuffer.h"

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <chrono>

NAMESPACE_RENDERCORE_BEGIN

namespace
{
// 绑定统计（诊断用，GNX_BIND_STATS=1 开启）
struct BindingStats
{
    uint64_t gfxPipelineCalls = 0, gfxPipelineSkipped = 0;
    uint64_t vertexBufferCalls = 0, vertexBufferSkipped = 0;
    uint64_t vertexUniformCalls = 0, vertexUniformSkipped = 0;
    uint64_t fragmentUniformCalls = 0, fragmentUniformSkipped = 0;
    uint64_t storageBufferCalls = 0, storageBufferSkipped = 0;
    uint64_t fragmentTextureCalls = 0, fragmentTextureSkipped = 0;
    uint64_t fragmentSamplerCalls = 0, fragmentSamplerSkipped = 0;
    uint64_t vertexTextureCalls = 0, vertexTextureSkipped = 0;
    uint64_t vertexSamplerCalls = 0, vertexSamplerSkipped = 0;
};

BindingStats gBindStats;

bool BindingStatsEnabled()
{
    static const bool enabled = [] {
        const char* v = std::getenv("GNX_BIND_STATS");
        return v && v[0] != '0';
    }();
    return enabled;
}
} // namespace

#define BIND_STAT_CALLS(name) do { if (BindingStatsEnabled()) ++gBindStats.name##Calls; } while (0)
#define BIND_STAT_SKIP(name)  do { if (BindingStatsEnabled()) ++gBindStats.name##Skipped; } while (0)

void ReportBindingStats()
{
    if (!BindingStatsEnabled())
        return;

    // 帧率统计（每 60 帧调用一次）
    static auto lastReportTime = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const double elapsedMs = std::chrono::duration<double, std::milli>(now - lastReportTime).count();
    lastReportTime = now;
    std::printf("[FrameStats] 60 frames in %.2f ms => avg %.2f ms/frame (%.1f FPS)\n",
                elapsedMs, elapsedMs / 60.0, 60000.0 / elapsedMs);

    const BindingStats& s = gBindStats;
    std::printf(
        "[BindStats] gfxPipeline=%llu/%llu skip=%llu | vtxBuffer=%llu/%llu skip=%llu | "
        "vtxUBO=%llu/%llu skip=%llu | fragUBO=%llu/%llu skip=%llu | "
        "storageBuf=%llu/%llu skip=%llu | fragTex=%llu/%llu skip=%llu | "
        "fragSam=%llu/%llu skip=%llu | vtxTex=%llu/%llu skip=%llu | vtxSam=%llu/%llu skip=%llu\n",
        (unsigned long long)s.gfxPipelineCalls, (unsigned long long)(s.gfxPipelineCalls - s.gfxPipelineSkipped), (unsigned long long)s.gfxPipelineSkipped,
        (unsigned long long)s.vertexBufferCalls, (unsigned long long)(s.vertexBufferCalls - s.vertexBufferSkipped), (unsigned long long)s.vertexBufferSkipped,
        (unsigned long long)s.vertexUniformCalls, (unsigned long long)(s.vertexUniformCalls - s.vertexUniformSkipped), (unsigned long long)s.vertexUniformSkipped,
        (unsigned long long)s.fragmentUniformCalls, (unsigned long long)(s.fragmentUniformCalls - s.fragmentUniformSkipped), (unsigned long long)s.fragmentUniformSkipped,
        (unsigned long long)s.storageBufferCalls, (unsigned long long)(s.storageBufferCalls - s.storageBufferSkipped), (unsigned long long)s.storageBufferSkipped,
        (unsigned long long)s.fragmentTextureCalls, (unsigned long long)(s.fragmentTextureCalls - s.fragmentTextureSkipped), (unsigned long long)s.fragmentTextureSkipped,
        (unsigned long long)s.fragmentSamplerCalls, (unsigned long long)(s.fragmentSamplerCalls - s.fragmentSamplerSkipped), (unsigned long long)s.fragmentSamplerSkipped,
        (unsigned long long)s.vertexTextureCalls, (unsigned long long)(s.vertexTextureCalls - s.vertexTextureSkipped), (unsigned long long)s.vertexTextureSkipped,
        (unsigned long long)s.vertexSamplerCalls, (unsigned long long)(s.vertexSamplerCalls - s.vertexSamplerSkipped), (unsigned long long)s.vertexSamplerSkipped);
    std::fflush(stdout);
    gBindStats = BindingStats();
}

MTLRenderEncoder::MTLRenderEncoder(id<MTLRenderCommandEncoder> renderEncoder, const FrameBufferFormat& frameBufferFormat)
{
    mRenderEncoder = renderEncoder;
    mFrameBufferFormat = frameBufferFormat;

    // 绑定去重缓存：初始为未绑定状态（nil）
    ClearBindingCache();
}

void MTLRenderEncoder::ClearBindingCache()
{
    for (int i = 0; i < kMaxBufferBindings; ++i)
    {
        mVertexBuffers[i] = nil;
        mVertexBufferOffsets[i] = 0;
        mFragmentBuffers[i] = nil;
    }
    for (int i = 0; i < kMaxTextureBindings; ++i)
    {
        mVertexTextures[i] = nil;
        mFragmentTextures[i] = nil;
    }
    for (int i = 0; i < kMaxSamplerBindings; ++i)
    {
        mVertexSamplers[i] = nil;
        mFragmentSamplers[i] = nil;
    }
}

MTLRenderEncoder::~MTLRenderEncoder()
{
    if (mRenderEncoder && mFenceCallback)
    {
        mFenceCallback(mRenderEncoder);
        mFenceCallback = nullptr;
    }
}

void MTLRenderEncoder::EndEncode()
{
    if (mRenderEncoder && mFenceCallback)
    {
        mFenceCallback(mRenderEncoder);
        mFenceCallback = nullptr;
    }
    [mRenderEncoder endEncoding];
}

/**
 设置图形管线
 */
void MTLRenderEncoder::SetGraphicsPipeline(GraphicsPipelinePtr graphicsPipeline)
{
    BIND_STAT_CALLS(gfxPipeline);
    if (graphicsPipeline && graphicsPipeline.get() == mMtlGraphicsPipeline.get())
    {
        BIND_STAT_SKIP(gfxPipeline);
        if (mFillModeOverridden)
        {
            SetFillMode(mMtlGraphicsPipeline->GetDesc().fillMode);
            mFillModeOverridden = false;
        }
        return;
    }

    MTLGraphicsPipelinePtr mtlGraphicsPipeline = std::dynamic_pointer_cast<MTLGraphicsPipeline>(graphicsPipeline);
    if (nullptr == mtlGraphicsPipeline)
    {
        return;
    }
    mtlGraphicsPipeline->Generate(mFrameBufferFormat);
    mMtlGraphicsPipeline = mtlGraphicsPipeline;
    
    // 注意：此处不清理资源绑定缓存。Metal 的 buffer/texture/sampler 绑定状态在
    // setRenderPipelineState 切换后仍然保留，且缓存按「真实槽位 + 对象指针」去重，
    // 只要每个逻辑参数在使用前都通过 SetXxx 显式绑定，跨管线复用缓存就是安全的。
    // 清理缓存反而会让频繁切换材质（管线）的 BasePass 反复重绑 cbPerCamera / 顶点缓冲等。
    
    if (mtlGraphicsPipeline->IsMeshPipeline())
    {
        // Mesh Pipeline 模式
        id<MTLRenderPipelineState> meshState = mtlGraphicsPipeline->getMeshPipelineState();
        if (meshState)
        {
            [mRenderEncoder setRenderPipelineState:meshState];
        }
    }
    else
    {
        // 传统 Graphics Pipeline 模式
        id<MTLRenderPipelineState> mtlPipeline = mtlGraphicsPipeline->getRenderPipelineState();
        [mRenderEncoder setRenderPipelineState:mtlPipeline];
    }
    
    // depth stencil state 两种模式共用
    id<MTLDepthStencilState> mtlDepthStencil = mtlGraphicsPipeline->GetDepthStencilState();
    [mRenderEncoder setDepthStencilState:mtlDepthStencil];
    
    // 设置填充模式（从 pipeline descriptor 中读取）
    FillMode fillMode = mtlGraphicsPipeline->GetDesc().fillMode;
    SetFillMode(fillMode);
    mFillModeOverridden = false;
    
    // 设置剔除模式（从 pipeline descriptor 中读取）
    CullMode cullMode = mtlGraphicsPipeline->GetDesc().cullMode;
    MTLCullMode mtlCullMode = MTLCullModeNone;
    switch (cullMode)
    {
        case CullModeFront:
            mtlCullMode = MTLCullModeFront;
            break;
        case CullModeBack:
            mtlCullMode = MTLCullModeBack;
            break;
        case CullModeNone:
        default:
            mtlCullMode = MTLCullModeNone;
            break;
    }
    [mRenderEncoder setCullMode:mtlCullMode];
    [mRenderEncoder setFrontFacingWinding:MTLWindingCounterClockwise];
}

void MTLRenderEncoder::SetFillMode(FillMode fillMode)
{
    MTLTriangleFillMode mtlFillMode = (fillMode == FillModeWireframe) ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
    [mRenderEncoder setTriangleFillMode:mtlFillMode];
    mFillModeOverridden = true;
}

/**
 设置顶点缓冲区

 @param buffer buffer对象
 @param offset 偏移量
 @param index 绑定的索引
 */
void MTLRenderEncoder::SetVertexBuffer(RCBufferPtr buffer, uint32_t offset, int index)
{
    BIND_STAT_CALLS(vertexBuffer);
    if (buffer == nullptr)
    {
        return;
    }
    MTLRCBufferPtr mtlBuffer = std::dynamic_pointer_cast<MTLRCBuffer>(buffer);
    if (!mtlBuffer)
    {
        return;
    }

    id<MTLBuffer> mtl = mtlBuffer->GetMTLBuffer();
    if (!mtl)
    {
        return;
    }

    if (index >= 0 && index < kMaxBufferBindings)
    {
        if (mVertexBuffers[index] == mtl && mVertexBufferOffsets[index] == offset)
        {
            BIND_STAT_SKIP(vertexBuffer);
            return;
        }
        mVertexBuffers[index] = mtl;
        mVertexBufferOffsets[index] = offset;
    }
    [mRenderEncoder setVertexBuffer:mtl offset:offset atIndex:index];
}

void MTLRenderEncoder::SetStorageBuffer(const std::string& resourceName, RCBufferPtr buffer, ShaderStage stage)
{
    BIND_STAT_CALLS(storageBuffer);
    if (!buffer || !mMtlGraphicsPipeline)
    {
        return;
    }
    
    MTLGraphicsShaderPtr shader = mMtlGraphicsPipeline->GetShader();
    if (!shader)
    {
        return;
    }
    
    MTLRCBufferPtr mtlBuffer = std::dynamic_pointer_cast<MTLRCBuffer>(buffer);
    if (!mtlBuffer)
    {
        return;
    }
    
    NSUInteger realIndex = InvalidBindingIndex;
    if (stage == ShaderStage_Vertex)
    {
        realIndex = shader->GetVertexResourceBindIndex(resourceName);
        if (realIndex != InvalidBindingIndex)
        {
            id<MTLBuffer> mtl = mtlBuffer->GetMTLBuffer();
            if (realIndex < kMaxBufferBindings)
            {
                if (mVertexBuffers[realIndex] == mtl)
                {
                    BIND_STAT_SKIP(storageBuffer);
                    return;
                }
                mVertexBuffers[realIndex] = mtl;
                mVertexBufferOffsets[realIndex] = 0;
            }
            [mRenderEncoder setVertexBuffer:mtl offset:0 atIndex:realIndex];
        }
    }
    else if (stage == ShaderStage_Fragment)
    {
        realIndex = shader->GetFragmentResourceBindIndex(resourceName);
        if (realIndex != InvalidBindingIndex)
        {
            id<MTLBuffer> mtl = mtlBuffer->GetMTLBuffer();
            if (realIndex < kMaxBufferBindings)
            {
                if (mFragmentBuffers[realIndex] == mtl)
                {
                    BIND_STAT_SKIP(storageBuffer);
                    return;
                }
                mFragmentBuffers[realIndex] = mtl;
            }
            [mRenderEncoder setFragmentBuffer:mtl offset:0 atIndex:realIndex];
        }
    }
    else if (stage == ShaderStage_Mesh)
    {
        realIndex = mMtlGraphicsPipeline->GetMeshResourceBindIndex(resourceName);
        if (realIndex != InvalidBindingIndex)
        {
            if (@available(macOS 13.0, iOS 16.0, *))
            {
                [mRenderEncoder setMeshBuffer:mtlBuffer->GetMTLBuffer() offset:0 atIndex:realIndex];
            }
        }
    }
    else if (stage == ShaderStage_Task)
    {
        realIndex = mMtlGraphicsPipeline->GetTaskResourceBindIndex(resourceName);
        if (realIndex != InvalidBindingIndex)
        {
            if (@available(macOS 13.0, iOS 16.0, *))
            {
                [mRenderEncoder setObjectBuffer:mtlBuffer->GetMTLBuffer() offset:0 atIndex:realIndex];
            }
        }
    }
}

/**
 设置uniformbuffer的索引
 
 @param buffer buffer description
 @param index index description
 */
void MTLRenderEncoder::SetVertexUniformBuffer(UniformBufferPtr buffer, int index)
{
    BIND_STAT_CALLS(vertexUniform);
    if (!buffer)
    {
        return;
    }
    
    if (!mMtlGraphicsPipeline)
    {
        return;
    }
    
    int realIndex = mMtlGraphicsPipeline->GetVertexUniformOffset() + index;
    
    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        id<MTLBuffer> mtl = mtlBuffer->getMTLBuffer();
        if (realIndex >= 0 && realIndex < kMaxBufferBindings)
        {
            if (mVertexBuffers[realIndex] == mtl)
            {
                BIND_STAT_SKIP(vertexUniform);
                return;
            }
            mVertexBuffers[realIndex] = mtl;
            mVertexBufferOffsets[realIndex] = 0;
        }
        [mRenderEncoder setVertexBuffer:mtl offset:0 atIndex:realIndex];
    }
    else
    {
        if (realIndex >= 0 && realIndex < kMaxBufferBindings)
            mVertexBuffers[realIndex] = nil;
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setVertexBytes:bufferData.data() length:bufferData.size() atIndex:realIndex];
    }
}

/**
 设置uniformbuffer的索引
 
 @param buffer buffer description
 @param index index description
 */
void MTLRenderEncoder::SetFragmentUniformBuffer(UniformBufferPtr buffer, int index)
{
    BIND_STAT_CALLS(fragmentUniform);
    if (!buffer)
    {
        return;
    }
    
    if (!mMtlGraphicsPipeline)
    {
        return;
    }
    
    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        id<MTLBuffer> mtl = mtlBuffer->getMTLBuffer();
        if (index >= 0 && index < kMaxBufferBindings)
        {
            if (mFragmentBuffers[index] == mtl)
            {
                BIND_STAT_SKIP(fragmentUniform);
                return;
            }
            mFragmentBuffers[index] = mtl;
        }
        [mRenderEncoder setFragmentBuffer: mtl offset:0 atIndex:index];
    }
    else
    {
        if (index >= 0 && index < kMaxBufferBindings)
            mFragmentBuffers[index] = nil;
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setFragmentBytes:bufferData.data() length:bufferData.size() atIndex:index];
    }
}

void MTLRenderEncoder::SetMeshUniformBuffer(UniformBufferPtr buffer, int index)
{
    if (!buffer)
    {
        return;
    }

    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        [mRenderEncoder setMeshBuffer:mtlBuffer->getMTLBuffer() offset:0 atIndex:index];
    }
    else
    {
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setMeshBytes:bufferData.data() length:bufferData.size() atIndex:index];
    }
}

void MTLRenderEncoder::SetTaskUniformBuffer(UniformBufferPtr buffer, int index)
{
    if (!buffer)
    {
        return;
    }

    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        [mRenderEncoder setObjectBuffer:mtlBuffer->getMTLBuffer() offset:0 atIndex:index];
    }
    else
    {
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setObjectBytes:bufferData.data() length:bufferData.size() atIndex:index];
    }
}

void MTLRenderEncoder::SetMeshUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer)
{
    if (!buffer || !mMtlGraphicsPipeline)
    {
        return;
    }

    NSUInteger realIndex = mMtlGraphicsPipeline->GetMeshResourceBindIndex(resourceName);
    if (realIndex == InvalidBindingIndex)
    {
        return;
    }

    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        [mRenderEncoder setMeshBuffer:mtlBuffer->getMTLBuffer() offset:0 atIndex:realIndex];
    }
    else
    {
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setMeshBytes:bufferData.data() length:bufferData.size() atIndex:realIndex];
    }
}

void MTLRenderEncoder::SetTaskUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer)
{
    if (!buffer || !mMtlGraphicsPipeline)
    {
        return;
    }

    NSUInteger realIndex = mMtlGraphicsPipeline->GetTaskResourceBindIndex(resourceName);
    if (realIndex == InvalidBindingIndex)
    {
        return;
    }

    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        [mRenderEncoder setObjectBuffer:mtlBuffer->getMTLBuffer() offset:0 atIndex:realIndex];
    }
    else
    {
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setObjectBytes:bufferData.data() length:bufferData.size() atIndex:realIndex];
    }
}

void MTLRenderEncoder::SetFragmentStorageTexture(const std::string& resourceName, RCTexturePtr texture)
{
    BIND_STAT_CALLS(fragmentTexture);
    MTLGraphicsShaderPtr shader = mMtlGraphicsPipeline->GetShader();
    if (!shader)
    {
        return;
    }
    
    NSUInteger texIndex = shader->GetFragmentResourceBindIndex(resourceName);
    if (texIndex == InvalidBindingIndex)
    {
        return;
    }
    
    if (!texture)
    {
        if (texIndex < kMaxTextureBindings)
            mFragmentTextures[texIndex] = nil;
        [mRenderEncoder setFragmentTexture:nil atIndex:texIndex];
    }
    else
    {
        id<MTLTexture> mtlTexture = std::dynamic_pointer_cast<MTLTextureBase>(texture)->getMTLTexture();
        if (texIndex < kMaxTextureBindings)
        {
            if (mFragmentTextures[texIndex] == mtlTexture)
            {
                BIND_STAT_SKIP(fragmentTexture);
                return;
            }
            mFragmentTextures[texIndex] = mtlTexture;
        }
        [mRenderEncoder setFragmentTexture:mtlTexture atIndex:texIndex];
    }
}

void MTLRenderEncoder::SetVertexUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer)
{
    BIND_STAT_CALLS(vertexUniform);
    if (!buffer)
    {
        return;
    }
    
    if (!mMtlGraphicsPipeline)
    {
        return;
    }
    
    MTLGraphicsShaderPtr shader = mMtlGraphicsPipeline->GetShader();
    if (!shader)
    {
        return;
    }
    
    NSUInteger realIndex = shader->GetVertexResourceBindIndex(resourceName);
    if (realIndex == InvalidBindingIndex)
    {
        return;
    }
    
    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        id<MTLBuffer> mtl = mtlBuffer->getMTLBuffer();
        if (realIndex < kMaxBufferBindings)
        {
            if (mVertexBuffers[realIndex] == mtl)
            {
                BIND_STAT_SKIP(vertexUniform);
                return;
            }
            mVertexBuffers[realIndex] = mtl;
            mVertexBufferOffsets[realIndex] = 0;
        }
        [mRenderEncoder setVertexBuffer:mtl offset:0 atIndex:realIndex];
    }
    else
    {
        if (realIndex < kMaxBufferBindings)
            mVertexBuffers[realIndex] = nil;
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setVertexBytes:bufferData.data() length:bufferData.size() atIndex:realIndex];
    }
}

void MTLRenderEncoder::SetFragmentUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer)
{
    BIND_STAT_CALLS(fragmentUniform);
    if (!buffer)
    {
        return;
    }
    
    if (!mMtlGraphicsPipeline)
    {
        return;
    }
    
    MTLGraphicsShaderPtr shader = mMtlGraphicsPipeline->GetShader();
    if (!shader)
    {
        return;
    }
    
    NSUInteger realIndex = shader->GetFragmentResourceBindIndex(resourceName);
    if (realIndex == InvalidBindingIndex)
    {
        return;
    }
    
    MTLUniformBuffer *mtlBuffer = (MTLUniformBuffer *)buffer.get();
    if (mtlBuffer->isBuffer())
    {
        id<MTLBuffer> mtl = mtlBuffer->getMTLBuffer();
        if (realIndex < kMaxBufferBindings)
        {
            if (mFragmentBuffers[realIndex] == mtl)
            {
                BIND_STAT_SKIP(fragmentUniform);
                return;
            }
            mFragmentBuffers[realIndex] = mtl;
        }
        [mRenderEncoder setFragmentBuffer: mtl offset:0 atIndex:realIndex];
    }
    else
    {
        if (realIndex < kMaxBufferBindings)
            mFragmentBuffers[realIndex] = nil;
        const std::vector<uint8_t>& bufferData = mtlBuffer->getBufferData();
        [mRenderEncoder setFragmentBytes:bufferData.data() length:bufferData.size() atIndex:realIndex];
    }
}

static MTLPrimitiveType ConvertPrimitiveType(const PrimitiveMode mode)
{
    switch (mode)
    {
        case PrimitiveMode_POINTS:
            return MTLPrimitiveTypePoint;
            break;
            
        case PrimitiveMode_LINES:
            return MTLPrimitiveTypeLine;
            break;
            
        case PrimitiveMode_LINE_STRIP:
            return MTLPrimitiveTypeLineStrip;
            break;
            
        case PrimitiveMode_TRIANGLES:
            return MTLPrimitiveTypeTriangle;
            break;
            
        case PrimitiveMode_TRIANGLE_STRIP:
            return MTLPrimitiveTypeTriangleStrip;
            break;
            
        default:
            break;
    }
    
    return MTLPrimitiveTypePoint;
}

/**
 draw function
 
 @param mode mode description
 @param offset offset description
 @param size size description
 */
void MTLRenderEncoder::DrawPrimitives(PrimitiveMode mode, int offset, int size)
{
    [mRenderEncoder drawPrimitives: ConvertPrimitiveType(mode)
                                                 vertexStart:offset vertexCount:size];
}

void MTLRenderEncoder::DrawInstancePrimitives(PrimitiveMode mode, int offset, int size, uint32_t firstInstance, uint32_t instanceCount)
{
    [mRenderEncoder drawPrimitives: ConvertPrimitiveType(mode) vertexStart : offset vertexCount : size
                    instanceCount : instanceCount baseInstance : firstInstance];
}

/**
 draw funton with index
 
 @param mode mode description
 @param size size description
 @param buffer buffer description
 @param offset offset description
 */
void MTLRenderEncoder::DrawIndexedPrimitives(PrimitiveMode mode, int size, RCBufferPtr buffer, int offset,
                                             int baseVertex, IndexType indexType)
{
    if (!buffer)
    {
        return;
    }
    
    MTLRCBufferPtr mtlBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(buffer);
    if (!mtlBufferPtr)
    {
        return;
    }
    
    id<MTLBuffer> mtlBuffer = mtlBufferPtr->GetMTLBuffer();
    if (!mtlBuffer)
    {
        return;
    }
    
    MTLIndexType mtlIndexType = (MTLIndexType)indexType;
    
    int byteOffset = offset * sizeof(uint16_t);
    if (indexType == IndexType_UInt)
    {
        byteOffset = offset * sizeof(uint32_t);
    }
    
    //注意：indexBufferOffset是字节的偏移量
    [mRenderEncoder drawIndexedPrimitives:(MTLPrimitiveType)ConvertPrimitiveType(mode) indexCount : size
                                                         indexType : mtlIndexType indexBuffer : mtlBuffer indexBufferOffset : byteOffset
                                                      instanceCount : 1 baseVertex : baseVertex baseInstance : 0];
}

void MTLRenderEncoder::DrawIndexedInstancePrimitives(PrimitiveMode mode, int size, RCBufferPtr buffer, int offset,
                                           uint32_t firstInstance, uint32_t instanceCount,
                                           IndexType indexType)
{
    if (!buffer)
    {
        return;
    }
    
    MTLRCBufferPtr mtlBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(buffer);
    if (!mtlBufferPtr)
    {
        return;
    }
    
    id<MTLBuffer> mtlBuffer = mtlBufferPtr->GetMTLBuffer();
    if (!mtlBuffer)
    {
        return;
    }
    
    MTLIndexType mtlIndexType = (MTLIndexType)indexType;
    
    int byteOffset = offset * sizeof(uint16_t);
    if (indexType == IndexType_UInt)
    {
        byteOffset = offset * sizeof(uint32_t);
    }
    
    //注意：indexBufferOffset是字节的偏移量
    [mRenderEncoder drawIndexedPrimitives:(MTLPrimitiveType)ConvertPrimitiveType(mode) indexCount : size
                               indexType : mtlIndexType indexBuffer : mtlBuffer indexBufferOffset : byteOffset
                            instanceCount: instanceCount baseVertex : 0 baseInstance : firstInstance];
}

// RCBuffer版本的间接绘制
void MTLRenderEncoder::DrawPrimitivesIndirect(PrimitiveMode mode, RCBufferPtr buffer, uint32_t offset,
        uint32_t drawCount, uint32_t stride)
{
    if (!buffer)
    {
        return;
    }

    MTLRCBufferPtr mtlBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(buffer);
    if (!mtlBufferPtr)
    {
        return;
    }

    id<MTLBuffer> mtlBuffer = mtlBufferPtr->GetMTLBuffer();
    if (!mtlBuffer)
    {
        return;
    }

    uint32_t currentOffset = offset;
    for (uint32_t i = 0; i < drawCount; i++)
    {
        [mRenderEncoder drawPrimitives:ConvertPrimitiveType(mode) indirectBuffer:mtlBuffer indirectBufferOffset:currentOffset];
        currentOffset += stride;
    }
}

void MTLRenderEncoder::DrawIndexedPrimitivesIndirect(PrimitiveMode mode, RCBufferPtr indexBuffer,
    int indexBufferOffset, RCBufferPtr indirectBuffer, uint32_t indirectBufferOffset,
    uint32_t drawCount, uint32_t stride, IndexType indexType)
{
    if (!indexBuffer || !indirectBuffer)
    {
        return;
    }

    MTLRCBufferPtr mtlIndexBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(indexBuffer);
    if (!mtlIndexBufferPtr)
    {
        return;
    }

    id<MTLBuffer> mtlIdxBuffer = mtlIndexBufferPtr->GetMTLBuffer();
    if (!mtlIdxBuffer)
    {
        return;
    }

    MTLRCBufferPtr mtlIndirectBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(indirectBuffer);
    if (!mtlIndirectBufferPtr)
    {
        return;
    }

    id<MTLBuffer> mtlIndirectBuf = mtlIndirectBufferPtr->GetMTLBuffer();
    if (!mtlIndirectBuf)
    {
        return;
    }

    MTLIndexType mtlIndexType = (MTLIndexType)indexType;

    int byteOffset = indexBufferOffset * sizeof(uint16_t);
    if (indexType == IndexType_UInt)
    {
        byteOffset = indexBufferOffset * sizeof(uint32_t);
    }

    uint32_t currentOffset = indirectBufferOffset;
    for (uint32_t i = 0; i < drawCount; i++)
    {
        [mRenderEncoder drawIndexedPrimitives:ConvertPrimitiveType(mode)
                                   indexType:mtlIndexType
                                 indexBuffer:mtlIdxBuffer
                           indexBufferOffset:byteOffset
                              indirectBuffer:mtlIndirectBuf
                        indirectBufferOffset:currentOffset];
        currentOffset += stride;
    }
}

void MTLRenderEncoder::DrawIndexedPrimitivesIndirectCount(PrimitiveMode mode, RCBufferPtr indexBuffer,
    int indexBufferOffset, RCBufferPtr indirectBuffer, uint32_t indirectBufferOffset,
    RCBufferPtr countBuffer, uint32_t countBufferOffset,
    uint32_t maxDrawCount, uint32_t stride, IndexType indexType)
{
    if (!indexBuffer || !indirectBuffer || !countBuffer)
    {
        return;
    }

    MTLRCBufferPtr mtlIndexBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(indexBuffer);
    if (!mtlIndexBufferPtr)
    {
        return;
    }

    id<MTLBuffer> mtlIdxBuffer = mtlIndexBufferPtr->GetMTLBuffer();
    if (!mtlIdxBuffer)
    {
        return;
    }

    MTLRCBufferPtr mtlIndirectBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(indirectBuffer);
    if (!mtlIndirectBufferPtr)
    {
        return;
    }

    id<MTLBuffer> mtlIndirectBuf = mtlIndirectBufferPtr->GetMTLBuffer();
    if (!mtlIndirectBuf)
    {
        return;
    }

    MTLRCBufferPtr mtlCountBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(countBuffer);
    if (!mtlCountBufferPtr)
    {
        return;
    }

    id<MTLBuffer> mtlCountBuf = mtlCountBufferPtr->GetMTLBuffer();
    if (!mtlCountBuf)
    {
        return;
    }

    MTLIndexType mtlIndexType = (MTLIndexType)indexType;

    int byteOffset = indexBufferOffset * sizeof(uint16_t);
    if (indexType == IndexType_UInt)
    {
        byteOffset = indexBufferOffset * sizeof(uint32_t);
    }

    // Metal 没有 GPU-driven drawCount 的 API，回退到 CPU 回读 countBuffer
    // 注意：调用方需确保 countBuffer 的 GPU 写入对 CPU 可见
    // （例如 compute command buffer 已 commit 并 waitUntilCompleted）
    uint32_t actualDrawCount = 0;
    void* mapped = mtlCountBuf.contents;
    if (mapped)
    {
        actualDrawCount = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped) + countBufferOffset);
    }

    // 钳制到 maxDrawCount 上限
    if (actualDrawCount > maxDrawCount)
    {
        actualDrawCount = maxDrawCount;
    }

    uint32_t currentOffset = indirectBufferOffset;
    for (uint32_t i = 0; i < actualDrawCount; i++)
    {
        [mRenderEncoder drawIndexedPrimitives:ConvertPrimitiveType(mode)
                                   indexType:mtlIndexType
                                 indexBuffer:mtlIdxBuffer
                           indexBufferOffset:byteOffset
                              indirectBuffer:mtlIndirectBuf
                        indirectBufferOffset:currentOffset];
        currentOffset += stride;
    }
}

// ===== Mesh Shader 绘制实现 =====

void MTLRenderEncoder::DrawMeshTasks(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ)
{
    if (!mMtlGraphicsPipeline || !mMtlGraphicsPipeline->IsMeshPipeline())
    {
        return;
    }

    MTLSize threadgroupsPerGrid = MTLSizeMake(groupCountX, groupCountY, groupCountZ);

    // 从 PSO 反射属性获取 threadgroup 大小（Metal 编译后自动从 [numthreads] 计算）
    MTLGraphicsPipeline* pipeline = mMtlGraphicsPipeline.get();
    const uint32_t* meshThreads = pipeline->GetMeshThreadgroupSize();
    MTLSize threadsPerMeshThreadgroup = MTLSizeMake(meshThreads[0], meshThreads[1], meshThreads[2]);

    const uint32_t* taskThreads = pipeline->GetTaskThreadgroupSize();
    MTLSize threadsPerObjectThreadgroup = MTLSizeMake(taskThreads[0], taskThreads[1], taskThreads[2]);

    if (@available(macOS 13.0, iOS 16.0, *))
    {
        [mRenderEncoder drawMeshThreadgroups:threadgroupsPerGrid
                 threadsPerObjectThreadgroup:threadsPerObjectThreadgroup
                   threadsPerMeshThreadgroup:threadsPerMeshThreadgroup];
    }
}

void MTLRenderEncoder::DrawMeshTasksIndirect(RCBufferPtr buffer, uint32_t offset,
                                              uint32_t drawCount, uint32_t stride)
{
    if (!buffer || !mMtlGraphicsPipeline || !mMtlGraphicsPipeline->IsMeshPipeline())
    {
        return;
    }

    MTLRCBufferPtr mtlBufferPtr = std::dynamic_pointer_cast<MTLRCBuffer>(buffer);
    if (!mtlBufferPtr)
    {
        return;
    }

    id<MTLBuffer> mtlBuffer = mtlBufferPtr->GetMTLBuffer();
    if (!mtlBuffer)
    {
        return;
    }

    // 从 PSO 反射属性获取 threadgroup 大小（Metal 编译后自动从 [numthreads] 计算）
    MTLGraphicsPipeline* pipeline = mMtlGraphicsPipeline.get();
    const uint32_t* meshThreads = pipeline->GetMeshThreadgroupSize();
    MTLSize threadsPerMeshThreadgroup = MTLSizeMake(meshThreads[0], meshThreads[1], meshThreads[2]);

    const uint32_t* taskThreads = pipeline->GetTaskThreadgroupSize();
    MTLSize threadsPerObjectThreadgroup = MTLSizeMake(taskThreads[0], taskThreads[1], taskThreads[2]);
    
    // 注意：Metal 的 MTLDrawMeshThreadgroupsIndirectArguments 结构体与 Vulkan 的 DrawMeshTasksIndirectCommand 不同
    // Metal 结构体: { uint32_t threadgroupsPerGrid[3]; }
    // Vulkan 结构体: { uint32_t groupCountX; uint32_t groupCountY; uint32_t groupCountZ; }
    // 实际上两者的内存布局完全一致，都是 3 个连续的 uint32_t
    
    uint32_t currentOffset = offset;
    for (uint32_t i = 0; i < drawCount; i++)
    {
        if (@available(macOS 13.0, iOS 16.0, *))
        {
            [mRenderEncoder drawMeshThreadgroupsWithIndirectBuffer:mtlBuffer
                                               indirectBufferOffset:currentOffset
                                        threadsPerObjectThreadgroup:threadsPerObjectThreadgroup
                                          threadsPerMeshThreadgroup:threadsPerMeshThreadgroup];
        }
        currentOffset += stride;
    }
}

void MTLRenderEncoder::SetFragmentTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler)
{
    BIND_STAT_CALLS(fragmentTexture);
    BIND_STAT_CALLS(fragmentSampler);
    MTLGraphicsShaderPtr shader = mMtlGraphicsPipeline->GetShader();
    if (!shader)
    {
        return;
    }
    
    NSUInteger texIndex = shader->GetFragmentResourceBindIndex(resourceName);
    if (texIndex == InvalidBindingIndex)
    {
        return;
    }
    NSUInteger samIndex = shader->GetFragmentResourceBindIndex(resourceName + "Sam");
    
    if (!texture)
    {
        if (texIndex < kMaxTextureBindings)
            mFragmentTextures[texIndex] = nil;
        [mRenderEncoder setFragmentTexture:nil atIndex:texIndex];
    }
    else
    {
        id<MTLTexture> mtlTexture = std::dynamic_pointer_cast<MTLTextureBase>(texture)->getMTLTexture();
        if (texIndex < kMaxTextureBindings)
        {
            if (mFragmentTextures[texIndex] == mtlTexture)
            {
                BIND_STAT_SKIP(fragmentTexture);
            }
            else
            {
                mFragmentTextures[texIndex] = mtlTexture;
                [mRenderEncoder setFragmentTexture:mtlTexture atIndex:texIndex];
            }
        }
        else
        {
            [mRenderEncoder setFragmentTexture:mtlTexture atIndex:texIndex];
        }
    }
    
    // Texture.Load()/texelFetch() 不使用 sampler，编译器会优化掉对应反射项。
    // 这种情况仍需绑定 texture，只跳过 sampler 即可。
    if (samIndex != InvalidBindingIndex)
    {
        if (!sampler)
        {
            if (samIndex < kMaxSamplerBindings)
                mFragmentSamplers[samIndex] = nil;
            [mRenderEncoder setFragmentSamplerState:nil atIndex:samIndex];
        }
        else
        {
            id<MTLSamplerState> mtlSampler = std::dynamic_pointer_cast<MTLTextureSampler>(sampler)->getMTLSampler();
            if (samIndex < kMaxSamplerBindings)
            {
                if (mFragmentSamplers[samIndex] == mtlSampler)
                {
                    BIND_STAT_SKIP(fragmentSampler);
                }
                else
                {
                    mFragmentSamplers[samIndex] = mtlSampler;
                    [mRenderEncoder setFragmentSamplerState:mtlSampler atIndex:samIndex];
                }
            }
            else
            {
                [mRenderEncoder setFragmentSamplerState:mtlSampler atIndex:samIndex];
            }
        }
    }
}

void MTLRenderEncoder::SetVertexTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler)
{
    BIND_STAT_CALLS(vertexTexture);
    BIND_STAT_CALLS(vertexSampler);
    MTLGraphicsShaderPtr shader = mMtlGraphicsPipeline->GetShader();
    if (!shader)
    {
        return;
    }

    NSUInteger texIndex = shader->GetVertexResourceBindIndex(resourceName);
    if (texIndex == InvalidBindingIndex)
    {
        return;
    }
    NSUInteger samIndex = shader->GetVertexResourceBindIndex(resourceName + "Sam");
    if (samIndex == InvalidBindingIndex)
    {
        return;
    }

    if (!texture)
    {
        if (texIndex < kMaxTextureBindings)
            mVertexTextures[texIndex] = nil;
        [mRenderEncoder setVertexTexture:nil atIndex:texIndex];
    }
    else
    {
        id<MTLTexture> mtlTexture = std::dynamic_pointer_cast<MTLTextureBase>(texture)->getMTLTexture();
        if (texIndex < kMaxTextureBindings)
        {
            if (mVertexTextures[texIndex] == mtlTexture)
            {
                BIND_STAT_SKIP(vertexTexture);
            }
            else
            {
                mVertexTextures[texIndex] = mtlTexture;
                [mRenderEncoder setVertexTexture:mtlTexture atIndex:texIndex];
            }
        }
        else
        {
            [mRenderEncoder setVertexTexture:mtlTexture atIndex:texIndex];
        }
    }

    if (!sampler)
    {
        if (samIndex < kMaxSamplerBindings)
            mVertexSamplers[samIndex] = nil;
        [mRenderEncoder setVertexSamplerState:nil atIndex:samIndex];
    }
    else
    {
        id<MTLSamplerState> mtlSampler = std::dynamic_pointer_cast<MTLTextureSampler>(sampler)->getMTLSampler();
        if (samIndex < kMaxSamplerBindings)
        {
            if (mVertexSamplers[samIndex] == mtlSampler)
            {
                BIND_STAT_SKIP(vertexSampler);
            }
            else
            {
                mVertexSamplers[samIndex] = mtlSampler;
                [mRenderEncoder setVertexSamplerState:mtlSampler atIndex:samIndex];
            }
        }
        else
        {
            [mRenderEncoder setVertexSamplerState:mtlSampler atIndex:samIndex];
        }
    }
}

void MTLRenderEncoder::SetMeshTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler)
{
    if (!mMtlGraphicsPipeline)
    {
        return;
    }

    NSUInteger texIndex = mMtlGraphicsPipeline->GetMeshResourceBindIndex(resourceName);
    if (texIndex == InvalidBindingIndex)
    {
        return;
    }
    NSUInteger samIndex = mMtlGraphicsPipeline->GetMeshResourceBindIndex(resourceName + "Sam");
    if (samIndex == InvalidBindingIndex)
    {
        return;
    }

    if (@available(macOS 13.0, iOS 16.0, *))
    {
        if (!texture)
        {
            [mRenderEncoder setMeshTexture:nil atIndex:texIndex];
        }
        else
        {
            id<MTLTexture> mtlTexture = std::dynamic_pointer_cast<MTLTextureBase>(texture)->getMTLTexture();
            [mRenderEncoder setMeshTexture:mtlTexture atIndex:texIndex];
        }

        if (!sampler)
        {
            [mRenderEncoder setMeshSamplerState:nil atIndex:samIndex];
        }
        else
        {
            id<MTLSamplerState> mtlSampler = std::dynamic_pointer_cast<MTLTextureSampler>(sampler)->getMTLSampler();
            [mRenderEncoder setMeshSamplerState:mtlSampler atIndex:samIndex];
        }
    }
}

void MTLRenderEncoder::SetTaskTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler)
{
    if (!mMtlGraphicsPipeline)
    {
        return;
    }

    NSUInteger texIndex = mMtlGraphicsPipeline->GetTaskResourceBindIndex(resourceName);
    if (texIndex == InvalidBindingIndex)
    {
        return;
    }
    NSUInteger samIndex = mMtlGraphicsPipeline->GetTaskResourceBindIndex(resourceName + "Sam");
    if (samIndex == InvalidBindingIndex)
    {
        return;
    }

    if (@available(macOS 13.0, iOS 16.0, *))
    {
        if (!texture)
        {
            [mRenderEncoder setObjectTexture:nil atIndex:texIndex];
        }
        else
        {
            id<MTLTexture> mtlTexture = std::dynamic_pointer_cast<MTLTextureBase>(texture)->getMTLTexture();
            [mRenderEncoder setObjectTexture:mtlTexture atIndex:texIndex];
        }

        if (!sampler)
        {
            [mRenderEncoder setObjectSamplerState:nil atIndex:samIndex];
        }
        else
        {
            id<MTLSamplerState> mtlSampler = std::dynamic_pointer_cast<MTLTextureSampler>(sampler)->getMTLSampler();
            [mRenderEncoder setObjectSamplerState:mtlSampler atIndex:samIndex];
        }
    }
}

// ===== 动态渲染状态实现 =====

void MTLRenderEncoder::SetScissorRect(int x, int y, uint32_t width, uint32_t height)
{
    MTLScissorRect scissorRect;
    scissorRect.x = x;
    scissorRect.y = y;
    scissorRect.width = width;
    scissorRect.height = height;
    [mRenderEncoder setScissorRect:scissorRect];
}

void MTLRenderEncoder::SetDepthBias(float bias, float slopeScale, float clamp)
{
    [mRenderEncoder setDepthBias:bias slopeScale:slopeScale clamp:clamp];
}

void MTLRenderEncoder::SetStencilReference(uint32_t frontRef, uint32_t backRef)
{
    [mRenderEncoder setStencilFrontReferenceValue:frontRef backReferenceValue:backRef];
}

NAMESPACE_RENDERCORE_END
