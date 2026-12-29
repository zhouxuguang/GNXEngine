#ifndef GNXENGINE_RENDER_PARAMETER_H
#define GNXENGINE_RENDER_PARAMETER_H

#include "RSDefine.h"
#include "Runtime/RenderCore/include/RenderDevice.h"
#include "Runtime/MathUtil/include/SimdMath.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"

NS_RENDERSYSTEM_BEGIN

// 相机的参数信息
struct cbPerCamera
{
    mathutil::Matrix4x4f MATRIX_P;           //投影矩阵
    mathutil::Matrix4x4f MATRIX_INV_P;       //投影矩阵的逆矩阵
    mathutil::Matrix4x4f MATRIX_V;           //视图矩阵
    mathutil::Matrix4x4f MATRIX_INV_V;       //视图矩阵的逆矩阵
    mathutil::Matrix4x4f MATRIX_VP;          //视图投影矩阵
    mathutil::Matrix4x4f MATRIX_INV_VP;
    mathutil::Matrix4x4f MATRIX_PrevVP;      //上一帧的视图投影矩阵（用于Motion Vector）
    mathutil::Matrix4x4f MATRIX_PrevInvVP;   //上一帧的逆视图投影矩阵（用于重投影）

    // 相机世界坐标位置
    mathutil::simd_float3 WorldSpaceCameraPos;

    //投影的参数
    // x = 1 or -1 (-1 if projection is flipped)
    // y = near plane
    // z = far plane
    // w = 1/far plane
    mathutil::simd_float4 ProjectionParams;

    // 视口信息
    // x = width
    // y = height
    // z = 1 + 1.0/width
    // w = 1 + 1.0/height
    mathutil::simd_float4 ScreenParams;

    // Values used to linearize the Z buffer (http://www.humus.name/temp/Linearize%20depth.txt)
    // x = 1-far/near
    // y = far/near
    // z = x/far
    // w = y/far
    // or in case of a reversed depth buffer (UNITY_REVERSED_Z is 1)
    // x = -1+far/near
    // y = 1
    // z = x/far
    // w = 1/far
    mathutil::simd_float4 ZBufferParams;

    // 视锥体
    mathutil::simd_float4 frustumPlanes[6];

    // 不包含 TAA 子像素抖动的视图投影矩阵（重投影/运动矢量必须剔除抖动，
    // 否则静态画面会跟随抖动序列漂移/抖动；追加在末尾以保持既有 cbuffer 偏移不变）
    mathutil::Matrix4x4f MATRIX_NoJitterVP;      // 当前帧未抖动 VP
    mathutil::Matrix4x4f MATRIX_PrevNoJitterVP;  // 上一帧未抖动 VP
    mathutil::Matrix4x4f MATRIX_NoJitterP;       // 当前帧未抖动投影矩阵（VT feedback 等页面选择不能受 TAA 抖动影响）
};

struct cbLighting
{
    mathutil::simd_float4 WorldSpaceLightPos;     //方向光: (world space direction, _WorldSpaceLightPos0.w = 0). Other lights: (world space position, _WorldSpaceLightPos0.w = 1).
    mathutil::simd_float4 Strength;                // 光的强度 (xyz=strength, w=unused padding for HLSL alignment)
    mathutil::simd_float4 LightColor;             // 光的颜色
    float FalloffStart; // point/spot light only
    float FalloffEnd;   // point/spot light only
    float SpotPower;    // spot light only
};

// 阴影槽位上限，须与 DeferredLighting.shader / TransparentGeometry.shader 的 GNX_MAX_SHADOWS 一致。
constexpr uint32_t kMaxShadowLights = 4;

// 与 SceneLights.hlsl 的 LightEntry 对齐。方向光、点光、聚光共用一张表。
struct cbLightEntry
{
    // xyz: 方向光为“表面→光源”方向，点/聚光为世界坐标；w: 类型 0=方向光 1=点光 2=聚光
    mathutil::simd_float4 positionType;
    mathutil::simd_float4 direction;  // xyz: 聚光前向方向，w: 投影聚光灯外锥余弦（其余为 0）
    mathutil::simd_float4 color;      // rgb: 归一化颜色；w: 聚光指数 spotPower
    // x: 强度, y: falloffStart, z: falloffEnd, w: 阴影槽位+1（0=不投影，1..kMaxShadowLights）
    mathutil::simd_float4 params;
};
static_assert(sizeof(cbLightEntry) == 4 * sizeof(float) * 4);

// 延迟光照和半透明共用同一帧的光源、屏幕分块和对数深度分层。
struct SceneLightGrid
{
    RenderCore::RCBufferPtr lights;
    RenderCore::RCBufferPtr clusters;

    void Bind(const RenderCore::RenderEncoderPtr& encoder) const
    {
        encoder->SetStorageBuffer("gLights", lights, RenderCore::ShaderStage_Fragment);
        encoder->SetStorageBuffer("gLightGrid", clusters, RenderCore::ShaderStage_Fragment);
    }
};

// 单个阴影槽位：方向光（正交）或聚光灯（透视）共用同一套矩阵/参数
struct cbShadowSlot
{
    mathutil::Matrix4x4f LightView;   // 光源视图矩阵（世界 → 光源视图空间）
    mathutil::Matrix4x4f LightProj;   // 光源投影矩阵（Reverse-Z 正交或透视）
    mathutil::simd_float4 ShadowMapSize;  // (width, height, 1/width, 1/height)
    mathutil::simd_float4 ShadowParams;   // (depthBias, normalBias, lightSize, filterRadius)
    mathutil::simd_float4 ShadowFlags{};  // (enable, perspective, shadow weight, unused)
    mathutil::simd_float4 ShadowDepth;    // (zNear, zFar, 1/(zFar-zNear), 单位深度处纹素宽度)
};

// 阴影相关 UBO（与 DeferredLighting.shader / TransparentGeometry.shader 的 cbuffer cbShadow 对齐）
// 多个投影光源按槽位数组打包，延迟光照阶段按 cbLightEntry.params.w 索引对应槽位做 PCSS 采样。
struct cbShadow
{
    cbShadowSlot Slots[kMaxShadowLights];
};

static_assert(sizeof(cbShadowSlot) == 12 * sizeof(mathutil::simd_float4));
static_assert(sizeof(cbShadow) == kMaxShadowLights * sizeof(cbShadowSlot));

// 两条光照路径直接使用阴影 Pass 生成的同一组参数，空槽位的 ShadowFlags.x 必须为 0。
struct ShadowSlotParams
{
    int32_t shadowMap = -1;
    cbShadowSlot uniforms{};
};

//每一个物体的结构
struct cbPerObject
{
    mathutil::Matrix4x4f MATRIX_M;
    mathutil::Matrix4x4f MATRIX_M_INV;
    mathutil::Matrix4x4f MATRIX_Normal;
};

NS_RENDERSYSTEM_END

#endif // GNXENGINE_RENDER_PARAMETER_H
