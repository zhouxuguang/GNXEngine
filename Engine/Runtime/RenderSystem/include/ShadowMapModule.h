//
//  ShadowMapModule.h
//  GNXEngine
//
//  阴影模块 - 从方向光（正交）与聚光灯（透视）视角生成 ShadowMap 深度纹理
//
//  设计要点：
//  - 支持最多 kMaxShadowLights 盏投影灯，每个光源占一个阴影槽位
//  - 方向光使用按纹素对齐的固定世界空间正交相机；聚光灯使用透视相机
//  - 每个槽位独立相机 UBO 与深度纹理，供延迟光照阶段按光源槽位做 PCSS 采样
//

#ifndef GNXENGINE_SHADOW_MAP_MODULE_H
#define GNXENGINE_SHADOW_MAP_MODULE_H

#include "RSDefine.h"
#include "DepthRenderer.h"
#include "Light.h"
#include "RenderParameter.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include <array>
#include <memory>
#include <span>
#include <vector>

NS_RENDERSYSTEM_BEGIN

// 前置声明
class FrameGraph;

// 单个需要投射阴影的光源
struct ShadowCasterSource
{
    Light* light = nullptr;         // DirectionLight 或 SpotLight
    int slot = 0;                   // 阴影槽位 [0, kMaxShadowLights)
    uint32_t width = 1024;          // 阴影图分辨率
    uint32_t height = 1024;
    float softness = 1.0f;          // 阴影混合权重
};

struct ShadowMapRenderParams
{
    std::vector<ShadowCasterSource> casters;

    // 仅 Render 调用期间借用主列表。按灯筛选后由各自的深度 Pass 持有绘制项。
    std::span<const DepthMeshItem> staticMeshes;
    std::span<const DepthSkinnedMeshItem> skinnedMeshes;

    // 方向光固定世界空间覆盖范围（由场景不透明网格世界 AABB 计算）
    bool useWorldBounds = false;
    mathutil::Vector3f worldBoundsMin;
    mathutil::Vector3f worldBoundsMax;
};

struct ShadowMapModuleOutput
{
    std::array<ShadowSlotParams, kMaxShadowLights> slots;
    bool valid = false;
};

class RENDERSYSTEM_API ShadowMapModule
{
public:
    ShadowMapModule(RenderDevice* device);
    ~ShadowMapModule();

    ShadowMapModuleOutput Render(
        const std::string& passName,
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        ShadowMapRenderParams params);

private:
    // 渲染单个方向光（正交 Reverse-Z）或聚光灯（透视 Reverse-Z）的深度图
    ShadowSlotParams RenderOne(
        const std::string& passName,
        FrameGraph& frameGraph,
        CommandBufferPtr commandBuffer,
        const ShadowCasterSource& caster,
        const ShadowMapRenderParams& params);

    RenderDevice* mDevice;

    // 复用 DepthRenderer 的深度 PSO 与绘制逻辑，仅用于阴影深度
    std::unique_ptr<DepthRenderer> mDepthRenderer;

    // 每个阴影槽位独立的 cbPerCamera UBO（FrameGraph 的 setup 阶段集中写入，
    // 若共用同一个 UBO 会导致所有槽位都使用最后一次写入的矩阵）
    std::array<UniformBufferPtr, kMaxShadowLights> mShadowCameraUBOs;
};

typedef std::shared_ptr<ShadowMapModule> ShadowMapModulePtr;
typedef std::unique_ptr<ShadowMapModule> ShadowMapModuleUniPtr;

NS_RENDERSYSTEM_END

#endif // GNXENGINE_SHADOW_MAP_MODULE_H
