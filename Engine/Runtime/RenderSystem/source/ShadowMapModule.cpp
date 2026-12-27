//
//  ShadowMapModule.cpp
//  GNXEngine
//
//  阴影模块实现 - 从方向光（正交）与聚光灯（透视）生成 ShadowMap 深度纹理
//

#include "ShadowMapModule.h"
#include "FrameGraph/FrameGraph.h"
#include "FrameGraph/FrameGraphTexture.h"
#include "Runtime/MathUtil/include/Frustum.h"
#include <tracy/Tracy.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>

USING_NS_MATHUTIL

NS_RENDERSYSTEM_BEGIN

namespace
{
// 有限远 Reverse-Z 透视投影（NDC z ∈ [0,1]，近=1 远=0）
Matrix4x4f CreateReverseZPerspective01(float tanHalf, float zNear, float zFar)
{
    const float range = zFar - zNear;
    Matrix4x4f proj;
    float* p = &proj[0][0];
    std::memset(p, 0, sizeof(float) * 16);
    p[0] = 1.0f / tanHalf;
    p[5] = 1.0f / tanHalf;
    p[10] = zNear / range;
    p[11] = zNear * zFar / range;
    p[14] = -1.0f;
    return proj;
}

Vector3f SafeUp(const Vector3f& dir)
{
    Vector3f up(0.0f, 1.0f, 0.0f);
    if (std::fabs(up.DotProduct(dir)) > 0.99f)
        up = Vector3f(0.0f, 0.0f, 1.0f);
    return up;
}

// 主相机外的物体也可以投影。只按灯的视锥剔除，缺少包围盒时保留绘制。
bool IntersectsSpotFrustum(const DepthMeshItem& item, const Frustumf& frustum)
{
    const auto& m = item.worldMatrix;
    const int count = item.mesh->GetSubMeshCount();
    for (int i = 0; i < count; ++i)
    {
        Vector3f mn, mx;
        if (!item.mesh->GetSubMeshBounds(i, mn, mx))
            return true;
        const Vector3f center = m * ((mn + mx) * 0.5f);
        const Vector3f half = (mx - mn) * 0.5f;
        if (!std::isfinite(half.x + half.y + half.z))
            return true; // 无有效顶点时 Mesh 使用 ±FLT_MAX 作保守包围盒
        const auto extent = [&](int row) {
            return std::abs(m[row][0]) * half.x + std::abs(m[row][1]) * half.y + std::abs(m[row][2]) * half.z;
        };
        const Vector3f radius(extent(0), extent(1), extent(2));
        if (frustum.IsBoxInFrustum(AxisAlignedBoxf(center - radius, center + radius)))
            return true;
    }
    return count == 0;
}
}

ShadowMapModule::ShadowMapModule(RenderDevice* device)
    : mDevice(device)
{
    mDepthRenderer = std::make_unique<DepthRenderer>(device);
    if (mDepthRenderer)
    {
        DepthRenderConfig config;
        config.width = 2048;
        config.height = 2048;
        config.depthFormat = kTexFormatDepth32Float;
        mDepthRenderer->Initialize(config);
    }

    if (mDevice)
    {
        for (auto& ubo : mShadowCameraUBOs)
            ubo = mDevice->CreateUniformBufferWithSize(sizeof(cbPerCamera));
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
    if (!mDevice || !mDepthRenderer)
        return output;
    if (params.staticMeshes.empty() && params.skinnedMeshes.empty())
        return output;

    if (!params.useWorldBounds)
    {
        params.worldBoundsMin = Vector3f(-10.0f, -10.0f, -10.0f);
        params.worldBoundsMax = Vector3f(10.0f, 10.0f, 10.0f);
    }
    for (const auto& caster : params.casters)
    {
        if (!caster.light || caster.slot < 0 || caster.slot >= static_cast<int>(kMaxShadowLights))
            continue;
        if (!mShadowCameraUBOs[caster.slot])
            continue;
        if (caster.light->getLightType() != Light::LightType::DirectionLight &&
            caster.light->getLightType() != Light::LightType::SpotLight)
            continue;

        output.slots[caster.slot] = RenderOne(
            passName + "_" + std::to_string(caster.slot), frameGraph, commandBuffer, caster, params);
        output.valid |= output.slots[caster.slot].shadowMap != -1;
    }
    return output;
}

ShadowSlotParams ShadowMapModule::RenderOne(
    const std::string& passName,
    FrameGraph& frameGraph,
    CommandBufferPtr commandBuffer,
    const ShadowCasterSource& caster,
    const ShadowMapRenderParams& params)
{
    ShadowSlotParams output;
    const uint32_t shadowSize = std::max(256u, std::max(caster.width, caster.height));
    auto& uniforms = output.uniforms;
    uniforms.ShadowMapSize = make_simd_float4(
        (float)shadowSize, (float)shadowSize, 1.0f / shadowSize, 1.0f / shadowSize);
    const bool perspective = caster.light->getLightType() == Light::LightType::SpotLight;
    Vector3f lightEye;

    Matrix4x4f lightView;
    Matrix4x4f lightProj;
    float normalBias = 0.02f;
    float depthBias = 0.0005f;
    float lightSize = 0.015f;
    float filterRadius = 2.0f;
    float zNear = 0.1f;
    float zFar = 100.0f;

    if (!perspective)
    {
        auto* dirLight = static_cast<DirectionLight*>(caster.light);
        Vector3f lightDir = dirLight->getDirection();
        lightDir.Normalize();
        if (lightDir.LengthSq() < 1e-6f)
            return output;

        const auto& worldMin = params.worldBoundsMin;
        const auto& worldMax = params.worldBoundsMax;
        const float spanWorldX = std::max(0.001f, worldMax.x - worldMin.x);
        const float spanWorldY = std::max(0.001f, worldMax.y - worldMin.y);
        const float spanWorldZ = std::max(0.001f, worldMax.z - worldMin.z);
        const float worldExtent = std::max(spanWorldX, std::max(spanWorldY, spanWorldZ));

        const float referenceDistance = std::max(100.0f, worldExtent * 2.0f + 50.0f);
        lightEye = lightDir * referenceDistance;
        lightView = Matrix4x4f::CreateLookAt(lightEye, Vector3f(0.0f, 0.0f, 0.0f), SafeUp(lightDir));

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

        const float rawExtent = std::max(0.001f, std::max(lightMax.x - lightMin.x, lightMax.y - lightMin.y));
        const float texelRaw = rawExtent / (float)shadowSize;
        const float paddingWorld = std::max(0.25f, texelRaw * 2.0f);
        const float extent = rawExtent + paddingWorld * 2.0f;
        const float texelWorld = extent / (float)shadowSize;

        float centerX = std::round((0.5f * (lightMin.x + lightMax.x)) / texelWorld) * texelWorld;
        float centerY = std::round((0.5f * (lightMin.y + lightMax.y)) / texelWorld) * texelWorld;
        const float invExtent = 1.0f / extent;

        const float minDist = std::max(0.01f, -lightMax.z);
        const float maxDist = std::max(minDist + 0.01f, -lightMin.z);
        const float depthPadding = std::max(0.25f, texelWorld * 2.0f);
        zNear = std::max(0.01f, minDist - depthPadding);
        zFar = maxDist + depthPadding;
        const float invZRange = 1.0f / (zFar - zNear);

        float* p = &lightProj[0][0];
        std::memset(p, 0, sizeof(float) * 16);
        p[0] = 2.0f * invExtent;
        p[3] = -(2.0f * centerX) * invExtent;
        p[5] = 2.0f * invExtent;
        p[7] = -(2.0f * centerY) * invExtent;
        p[10] = invZRange;
        p[11] = zFar * invZRange;
        p[15] = 1.0f;

        const float zRange = std::max(0.01f, zFar - zNear);
        depthBias = std::clamp((texelWorld * 0.75f) / zRange, 1e-5f, 0.01f);
        normalBias = texelWorld * 1.5f;
        lightSize = 0.015f;
        filterRadius = 2.0f;
    }
    else
    {
        auto* spot = static_cast<SpotLight*>(caster.light);
        Vector3f dir = spot->getDirection();
        dir.Normalize();
        if (dir.LengthSq() < 1e-6f)
            return output;

        lightEye = spot->getPosition();
        lightView = Matrix4x4f::CreateLookAt(lightEye, lightEye + dir, SafeUp(dir));

        // 与 SceneLights 的圆锥截止角一致，额外留出过滤核和法线偏移的边界。
        const float cosHalf = spot->getShadowConeCos();
        const float tanHalf = std::sqrt(1.0f - cosHalf * cosHalf) / cosHalf;
        const float paddedTan = tanHalf / (1.0f - 16.0f / shadowSize);
        zFar = spot->getFalloffEnd();
        if (!(zFar > 0.0f) || !std::isfinite(zFar))
            return output;
        zNear = std::min(0.05f, zFar * 0.01f);
        lightProj = CreateReverseZPerspective01(paddedTan, zNear, zFar);

        // 聚光灯的偏移以纹素为单位，采样时按接收点的光空间深度换算为米。
        depthBias = 0.6f;
        normalBias = 1.25f;
        lightSize = 0.10f;  // 光源半径（米）
        filterRadius = 5.0f; // 最大采样半径（纹素）
    }

    uniforms.LightView = lightView;
    uniforms.LightProj = lightProj;
    uniforms.ShadowParams = make_simd_float4(depthBias, normalBias, lightSize, filterRadius);
    uniforms.ShadowDepth = make_simd_float4(zNear, zFar, 1.0f / (zFar - zNear), 2.0f / (shadowSize * lightProj[0][0]));

    // 填充该槽位的 cbPerCamera（供 DepthGenerate shader 使用）
    cbPerCamera shadowCam{};
    shadowCam.WorldSpaceCameraPos = make_simd_float3(lightEye);
    shadowCam.MATRIX_P = lightProj;
    shadowCam.MATRIX_INV_P = lightProj.Inverse();
    shadowCam.MATRIX_V = lightView;
    shadowCam.MATRIX_INV_V = lightView.Inverse();
    shadowCam.MATRIX_VP = lightProj * lightView;
    shadowCam.MATRIX_INV_VP = shadowCam.MATRIX_VP.Inverse();
    shadowCam.ScreenParams = make_simd_float4(
        (float)shadowSize, (float)shadowSize,
        1.0f + 1.0f / (float)shadowSize, 1.0f + 1.0f / (float)shadowSize);

    DepthRenderParams depthParams;
    depthParams.width = shadowSize;
    depthParams.height = shadowSize;
    Frustumf lightFrustum;
    if (perspective)
        lightFrustum.InitFrustum(shadowCam.MATRIX_VP, true);
    for (const auto& item : params.staticMeshes)
    {
        if (!item.castShadow || !item.mesh || (perspective && !IntersectsSpotFrustum(item, lightFrustum)))
            continue;
        depthParams.meshes.staticMeshes.push_back(item);
    }
    // 蒙皮后的包围盒可能超出绑定姿势，保守保留。
    for (const auto& item : params.skinnedMeshes)
        if (item.castShadow && item.mesh)
            depthParams.meshes.skinnedMeshes.push_back(item);
    if (depthParams.meshes.staticMeshes.empty() && depthParams.meshes.skinnedMeshes.empty())
        return output;

    depthParams.uniforms.cameraUBO = mShadowCameraUBOs[caster.slot];
    depthParams.uniforms.cameraUBO->SetData(&shadowCam, 0, sizeof(shadowCam));
    output.shadowMap = mDepthRenderer->Render(
        passName, frameGraph, commandBuffer, std::move(depthParams),
        "ShadowMapTexture_" + std::to_string(caster.slot));
    if (output.shadowMap != -1)
        uniforms.ShadowFlags = make_simd_float4(1.0f, perspective ? 1.0f : 0.0f, caster.softness, 0.0f);
    return output;
}

NS_RENDERSYSTEM_END
