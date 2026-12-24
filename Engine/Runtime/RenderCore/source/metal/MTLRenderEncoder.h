//
//  MTLRenderEncoder.h
//  GNXEngine
//
//  Created by zhouxuguang on 2022/8/27.
//

#ifndef GNX_ENGINE_MTL_RENDER_ENCODER_INCLUDE_H
#define GNX_ENGINE_MTL_RENDER_ENCODER_INCLUDE_H

#include "MTLRenderDefine.h"
#include "RenderEncoder.h"
#include "MTLGraphicsPipeline.h"
#include "MTLRCBuffer.h"

NAMESPACE_RENDERCORE_BEGIN

// 绑定统计诊断：GNX_BIND_STATS=1 时，由 MTLCommandBuffer::PresentFrameBuffer 周期性打印。
// 输出各绑定接口的「总调用次数 / 去重跳过次数 / 实际 Metal 绑定次数」。
void ReportBindingStats();

class MTLRenderEncoder : public RenderEncoder
{
public:
    MTLRenderEncoder(id<MTLRenderCommandEncoder> renderEncoder, const FrameBufferFormat& frameBufferFormat);
    
    ~MTLRenderEncoder();
    
    void EndEncode() override;
    
    /**
     设置图形管线
     */
    void SetGraphicsPipeline(GraphicsPipelinePtr graphicsPipeline) override;

    /**
     设置多边形填充模式（实心/线框）
     */
    void SetFillMode(FillMode fillMode) override;
    
    /**
     设置顶点缓冲区
     
     @param buffer buffer对象
     @param offset 偏移量
     @param index 绑定的索引
     */
    void SetVertexBuffer(RCBufferPtr buffer, uint32_t offset, int index) override;
    
    void SetStorageBuffer(const std::string& resourceName, RCBufferPtr buffer, ShaderStage stage) override;
    
    void DrawPrimitivesIndirect(PrimitiveMode mode, RCBufferPtr buffer, uint32_t offset,
        uint32_t drawCount, uint32_t stride) override;

    void DrawIndexedPrimitivesIndirect(PrimitiveMode mode, RCBufferPtr indexBuffer,
        int indexBufferOffset, RCBufferPtr indirectBuffer, uint32_t indirectBufferOffset,
        uint32_t drawCount, uint32_t stride, IndexType indexType) override;

    void DrawIndexedPrimitivesIndirectCount(PrimitiveMode mode, RCBufferPtr indexBuffer,
        int indexBufferOffset, RCBufferPtr indirectBuffer, uint32_t indirectBufferOffset,
        RCBufferPtr countBuffer, uint32_t countBufferOffset,
        uint32_t maxDrawCount, uint32_t stride, IndexType indexType) override;
    
    /**
     设置uniformbuffer的索引
     
     @param buffer buffer description
     @param index index description
     */
    void SetVertexUniformBuffer(UniformBufferPtr buffer, int index) override;
    
    /**
     设置uniformbuffer的索引
     
     @param buffer buffer description
     @param index index description
     */
    void SetFragmentUniformBuffer(UniformBufferPtr buffer, int index) override;
    
    void SetFragmentStorageTexture(const std::string& resourceName, RCTexturePtr texture) override;
    
    /**
     设置顶点uniformbuffer

     @param buffer buffer description
     @param index index description
     */
    void SetVertexUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer) override;

    /**
     设置片元uniformbuffer

     @param buffer buffer description
     @param index index description
     */
    void SetFragmentUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer) override;

    /**
     设置mesh shader的uniformbuffer

     @param buffer buffer description
     @param index index description
     */
    void SetMeshUniformBuffer(UniformBufferPtr buffer, int index) override;

    /**
     设置task shader的uniformbuffer

     @param buffer buffer description
     @param index index description
     */
    void SetTaskUniformBuffer(UniformBufferPtr buffer, int index) override;

    /**
     设置mesh shader的uniformbuffer（按资源名绑定）

     @param resourceName shader中的资源名
     @param buffer buffer description
     */
    void SetMeshUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer) override;

    /**
     设置task shader的uniformbuffer（按资源名绑定）

     @param resourceName shader中的资源名
     @param buffer buffer description
     */
    void SetTaskUniformBuffer(const std::string& resourceName, UniformBufferPtr buffer) override;

    /**
     draw function
     
     @param mode mode description
     @param offset offset description
     @param size size description
     */
    void DrawPrimitives(PrimitiveMode mode, int offset, int size) override;
    
    void DrawInstancePrimitives(PrimitiveMode mode, int offset, int size, uint32_t firstInstance, uint32_t instanceCount) override;
    
    /**
     draw funton with index
     
     @param mode mode description
     @param size size description
     @param buffer buffer description
     @param offset offset description
     */
    void DrawIndexedPrimitives(PrimitiveMode mode, int size, RCBufferPtr buffer, int offset,
                               int baseVertex, IndexType indexType) override;
    
    /**
     draw function with index instance
     
     @param mode mode description
     @param size size description
     @param buffer buffer description
     @param offset offset 索引的偏移
     @param offset firstInstance 第一个实例的索引
     @param offset instanceCount 实例的个数
     */
    void DrawIndexedInstancePrimitives(PrimitiveMode mode, int size, RCBufferPtr buffer, int offset,
                                              uint32_t firstInstance, uint32_t instanceCount,
                                              IndexType indexType) override;
    
    void SetFragmentTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler) override;
    void SetVertexTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler) override;
    void SetMeshTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler) override;
    void SetTaskTextureAndSampler(const std::string& resourceName, RCTexturePtr texture, TextureSamplerPtr sampler) override;

    // ===== Mesh Shader 绘制接口 =====
    void DrawMeshTasks(uint32_t groupCountX, uint32_t groupCountY, uint32_t groupCountZ) override;
    void DrawMeshTasksIndirect(RCBufferPtr buffer, uint32_t offset,
                                       uint32_t drawCount, uint32_t stride) override;

    // ===== 动态渲染状态接口 =====
    void SetScissorRect(int x, int y, uint32_t width, uint32_t height) override;
    void SetDepthBias(float bias, float slopeScale, float clamp) override;
    void SetStencilReference(uint32_t frontRef, uint32_t backRef) override;

private:
    // 绑定槽位缓存上限（Metal 各 stage 参数表数量级；越界时绕过缓存直接绑定）
    static constexpr int kMaxBufferBindings = 64;
    static constexpr int kMaxTextureBindings = 128;
    static constexpr int kMaxSamplerBindings = 16;

    // 绑定去重缓存：按真实 Metal 槽位记录上一次绑定的对象。
    // 注意：槽位映射依赖当前 PSO，因此 SetGraphicsPipeline 切换管线时必须清空。
    id<MTLBuffer> mVertexBuffers[kMaxBufferBindings];
    uint32_t mVertexBufferOffsets[kMaxBufferBindings];
    id<MTLBuffer> mFragmentBuffers[kMaxBufferBindings];

    id<MTLTexture> mVertexTextures[kMaxTextureBindings];
    id<MTLTexture> mFragmentTextures[kMaxTextureBindings];

    id<MTLSamplerState> mVertexSamplers[kMaxSamplerBindings];
    id<MTLSamplerState> mFragmentSamplers[kMaxSamplerBindings];

    void ClearBindingCache();

private:
    id <MTLRenderCommandEncoder> mRenderEncoder = nil;
    
    FrameBufferFormat mFrameBufferFormat;
    MTLGraphicsPipelinePtr mMtlGraphicsPipeline = nil;
    bool mFillModeOverridden = false;

    // Metal Fence 回调：EndEncode 时由 CommandBuffer 设置，用于冲刷 fence 更新
    mutable std::function<void(id<MTLRenderCommandEncoder>)> mFenceCallback = nullptr;

public:
    void SetFenceCallback(std::function<void(id<MTLRenderCommandEncoder>)> cb) const
    {
        mFenceCallback = std::move(cb);
    }
};

NAMESPACE_RENDERCORE_END

#endif /* GNX_ENGINE_MTL_RENDER_ENCODER_INCLUDE_H */
