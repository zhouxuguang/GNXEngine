//
//  ShadowMapModule.cpp
//  GNXEngine
//
//  阴影模块实现 - 生成主方向光的 ShadowMap 深度纹理
//

#include "ShadowMapModule.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphTexture.h"
#include "Camera.h"
#include <tracy/Tracy.hpp>
#include <algorithm>
#include <cmath>

USING_NS_MATHUTIL

NS_RENDERSYSTEM_BEGIN

ShadowMapModule::ShadowMapModule(RenderDevice* device)
    : mDevice(device)
{
    // 复用 DepthRenderer：其 PSO 由 DepthGenerate 系列 shader 构建，
    // 只要传入"光源相机"的 cbPerCamera，就会把所有几何体在光源视角下绘制为深度图
    mDepthRenderer = std::make_unique<DepthRenderer>(device);
    if (mDepthRenderer)
    {
        DepthRenderConfig config;
        config.width = 2048;
        config.height = 2048;
        config.depthFormat = kTexFormatDepth32Float;
        mDepthRenderer->Initialize(config);
    }

    // 光源相机 UBO（cbPerCamera 结构）
    if (mDevice)
    {
        mShadowCameraUBO = mDevice->CreateUniformBufferWithSize(sizeof(cbPerCamera));
    }
}

ShadowMapModule::~ShadowMapModule()
{
}

ShadowMapModuleOutput ShadowMapModule::Render(
    const std::string& passName,
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    ShadowMapRenderParams params)
{
    ShadowMapModuleOutput output;
    output.valid = false;

    if (!mDevice || !mDepthRenderer || !mShadowCameraUBO)
    {
        return output;
    }

    // 没有投射体或没有方向光时，不生成阴影
    if (params.staticMeshes.empty() && params.skinnedMeshes.empty())
    {
        return output;
    }
    if (!params.light)
    {
        return output;
    }

    // ========== 1. 根据光源方向 + 主相机，构造光源相机参数 ==========
    // 方向光：光来自无穷远，用正交投影
    // 语义：getDirection() 返回"表面指向光源"的方向（与 DeferredLighting.shader
    // 中 _WorldSpaceLightPos.xyz 被当作 L = 表面→光源 的用法一致，
    // 也与 StandardBRDF.hlsl 中 lightDirection 的注释 "Vector from surface point to light" 一致）。
    // 因此真正放置光源的位置在 sceneCenter + dir * distance（沿 direction 指向光源的一侧），
    // 光从该处沿 -dir 方向照射场景。
    Vector3f lightDir = params.light->getDirection();
    lightDir.Normalize();
    if (lightDir.LengthSq() < 1e-6f)
    {
        return output;
    }

    // 阴影覆盖范围固定在场景世界空间，不随主相机移动/旋转。
    // 优先使用上层传入的不透明场景世界 AABB；未提供时使用固定的原点包围盒，绝不使用相机 target。
    Vector3f worldMin = params.worldBoundsMin;
    Vector3f worldMax = params.worldBoundsMax;
    if (!params.useWorldBounds)
    {
        worldMin = Vector3f(-10.0f, -10.0f, -10.0f);
        worldMax = Vector3f( 10.0f,  10.0f,  10.0f);
    }

    const float spanWorldX = std::max(0.001f, worldMax.x - worldMin.x);
    const float spanWorldY = std::max(0.001f, worldMax.y - worldMin.y);
    const float spanWorldZ = std::max(0.001f, worldMax.z - worldMin.z);
    const float worldExtent = std::max(spanWorldX, std::max(spanWorldY, spanWorldZ));

    // 阴影分辨率使用调用方请求的方形尺寸（当前固定 2048×2048）
    const uint32_t shadowSize = std::max(256u, std::max(params.width, params.height));
    params.width = shadowSize;
    params.height = shadowSize;

    // 阴影相机（光源相机）固定在世界空间：
    // 使用确定的 up 向量和固定光源位置/朝向，矩阵不再依赖主相机。
    Vector3f up(0.0f, 1.0f, 0.0f);
    if (fabsf(up.DotProduct(lightDir)) > 0.99f)
    {
        up = Vector3f(0.0f, 0.0f, 1.0f);
    }

    // 把光源相机放得足够远，保证整个场景 AABB 都位于视空间前方。
    const float referenceDistance = std::max(100.0f, worldExtent * 2.0f + 50.0f);
    const Vector3f lightEye = lightDir * referenceDistance;
    const Matrix4x4f lightView = Matrix4x4f::CreateLookAt(lightEye, Vector3f(0.0f, 0.0f, 0.0f), up);

    // 把世界 AABB 的 8 个角点变换到光源视空间，紧致拟合正交投影。
    Vector3f lightMin(1e30f, 1e30f, 1e30f);
    Vector3f lightMax(-1e30f, -1e30f, -1e30f);
    for (int ix = 0; ix < 2; ++ix)
    {
        for (int iy = 0; iy < 2; ++iy)
        {
            for (int iz = 0; iz < 2; ++iz)
            {
                const Vector3f corner(
                    ix ? worldMax.x : worldMin.x,
                    iy ? worldMax.y : worldMin.y,
                    iz ? worldMax.z : worldMin.z);
                const Vector3f viewPos = lightView * corner;
                lightMin.x = std::min(lightMin.x, viewPos.x);
                lightMin.y = std::min(lightMin.y, viewPos.y);
                lightMin.z = std::min(lightMin.z, viewPos.z);
                lightMax.x = std::max(lightMax.x, viewPos.x);
                lightMax.y = std::max(lightMax.y, viewPos.y);
                lightMax.z = std::max(lightMax.z, viewPos.z);
            }
        }
    }

    // 对 X/Y 使用相同的世界空间纹素尺寸（方形正交范围，便于 PCSS 各向同性采样）。
    const float rawSpanX = std::max(0.001f, lightMax.x - lightMin.x);
    const float rawSpanY = std::max(0.001f, lightMax.y - lightMin.y);
    const float rawExtent = std::max(rawSpanX, rawSpanY);
    const float texelRaw = rawExtent / (float)shadowSize;
    const float paddingWorld = std::max(0.25f, texelRaw * 2.0f);
    const float extent = rawExtent + paddingWorld * 2.0f;
    const float texelWorld = extent / (float)shadowSize;

    // 阴影中心对齐到纹素网格，避免动态变化时阴影像素在表面爬行。
    float centerX = 0.5f * (lightMin.x + lightMax.x);
    float centerY = 0.5f * (lightMin.y + lightMax.y);
    centerX = std::round(centerX / texelWorld) * texelWorld;
    centerY = std::round(centerY / texelWorld) * texelWorld;
    const float halfExtent = 0.5f * extent;

    // 沿光方向紧致拟合深度范围（Reverse-Z 正交投影，视空间前方为 -z）。
    const float minDist = std::max(0.01f, -lightMax.z);
    const float maxDist = std::max(minDist + 0.01f, -lightMin.z);
    const float depthPadding = std::max(0.25f, texelWorld * 2.0f);
    const float zNear = std::max(0.01f, minDist - depthPadding);
    const float zFar = maxDist + depthPadding;

    // 正交投影（Reverse-Z）：近平面 clip.z=1，远平面 clip.z=0
    Matrix4x4f lightProj;
    float* p = &lightProj[0][0];
    memset(p, 0, sizeof(float) * 16);
    const float invExtent = 1.0f / extent;
    const float invZRange = 1.0f / (zFar - zNear);
    // 布局遵循引擎 CreateReverseZPerspective/CreateOrthographic 的矩阵元素约定
    p[0]  = 2.0f * invExtent;
    p[3]  = -(2.0f * centerX) * invExtent;
    p[5]  = 2.0f * invExtent;
    p[7]  = -(2.0f * centerY) * invExtent;
    p[10] = invZRange;
    p[11] = zFar * invZRange;
    p[15] = 1.0f;

    // 填充 cbPerCamera（供 DepthGenerate shader 使用）
    cbPerCamera shadowCam;
    memset(&shadowCam, 0, sizeof(shadowCam));
    shadowCam.MATRIX_P  = lightProj;
    shadowCam.MATRIX_INV_P = lightProj.Inverse();
    shadowCam.MATRIX_V  = lightView;
    shadowCam.MATRIX_INV_V = lightView.Inverse();
    shadowCam.MATRIX_VP = lightProj * lightView;
    shadowCam.MATRIX_INV_VP = shadowCam.MATRIX_VP.Inverse();
    shadowCam.WorldSpaceCameraPos = mathutil::make_simd_float3(lightEye);
    shadowCam.ProjectionParams = mathutil::make_simd_float4(1.0f, zNear, zFar, 1.0f / zFar);
    shadowCam.ScreenParams = mathutil::make_simd_float4(
        (float)shadowSize, (float)shadowSize,
        1.0f + 1.0f / (float)shadowSize, 1.0f + 1.0f / (float)shadowSize);

    mShadowCameraUBO->SetData(&shadowCam, 0, sizeof(shadowCam));

    // 保存输出：光源视图/投影矩阵 + 尺寸
    output.lightView = lightView;
    output.lightProj = lightProj;
    output.shadowMapSize = mathutil::make_simd_float4(
        (float)shadowSize, (float)shadowSize,
        1.0f / (float)shadowSize, 1.0f / (float)shadowSize);

    // 阴影参数按世界空间纹素尺寸推导（不再写死 12m/2048 的旧假设）：
    // - depthBias：约 1 个阴影纹素深度，换算到归一化深度；
    // - normalBias：约 2 个阴影纹素沿法线偏移，防止自阴影痤疮；
    // - lightSize：PCSS 软阴影半影系数（配合当前 Z 范围，接触阴影较锐、远处遮挡变软）；
    // - filterRadius：基础 PCF 半径（纹素）。
    const float zRange = std::max(0.01f, zFar - zNear);
    output.depthBias = std::clamp((texelWorld * 0.75f) / zRange, 1e-5f, 0.01f);
    output.normalBias = texelWorld * 1.5f;
    output.lightSize = 0.015f;
    output.filterRadius = 2.0f;
    output.valid = true;

    // ========== 2. 生成阴影深度纹理 ==========
    // 所有几何体在光源相机参数下绘制到 ShadowMap
    DepthRenderParams depthParams;
    depthParams.width = params.width;
    depthParams.height = params.height;
    depthParams.meshes.staticMeshes = std::move(params.staticMeshes);
    depthParams.meshes.skinnedMeshes = std::move(params.skinnedMeshes);
    depthParams.uniforms.cameraUBO = mShadowCameraUBO;
    depthParams.uniforms.skinnedMatrixUBO = params.skinnedMatrixUBO;

    output.shadowMap = mDepthRenderer->Render(
        passName, frameGraph, commandBuffer, std::move(depthParams), "ShadowMapTexture");

    return output;
}

NS_RENDERSYSTEM_END
