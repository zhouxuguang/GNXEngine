//
//  SceneManager.cpp
//  GNXEngine
//
//  Created by zhouxuguang on 2022/8/13.
//

#include "SceneManager.h"
#include "BuildSetting.h"
#include "RenderParameter.h"
#include "DeferredSceneRenderer.h"
#include "mesh/MeshRenderer.h"
#include "skinnedMesh/SkinnedMeshRenderer.h"
#include "animation/SkeletonAnimation.h"
#include "SkyBoxNode.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/MathUtil/include/Frustum.h"
#include "Runtime/GNXEngine/include/Events/Event.h"
#include "Runtime/GNXEngine/include/Events/KeyEvent.h"
#include "Runtime/GNXEngine/include/Events/MouseEvent.h"
#include "FPSCameraController.h"
#include "EditorCameraController.h"
#include <algorithm>
#include <cstdlib>
#include <mutex>
#include <utility>

NS_RENDERSYSTEM_BEGIN

namespace
{
std::mutex gSceneManagerMutex;
SceneManager* gSceneManager = nullptr;

// Halton 低差异序列：用于 TAA 子像素抖动（base 2 / base 3）
float HaltonSequence(uint32_t index, uint32_t base)
{
    float f = 1.0f;
    float result = 0.0f;
    while (index > 0)
    {
        f /= static_cast<float>(base);
        result += f * static_cast<float>(index % base);
        index /= base;
    }
    return result;
}

constexpr uint32_t kTaaJitterPeriod = 16;
}

SceneManager* SceneManager::GetInstance()
{
    std::lock_guard<std::mutex> lock(gSceneManagerMutex);
    if (!gSceneManager)
        gSceneManager = new SceneManager();
    return gSceneManager;
}

void SceneManager::DestroyInstance()
{
    std::lock_guard<std::mutex> lock(gSceneManagerMutex);
    delete gSceneManager;
    gSceneManager = nullptr;
}

bool SceneManager::HasCamera(const std::string &name) const
{
    for (const auto& iter : mCameras)
    {
        if (iter->GetName() == name)
        {
            return true;
        }
    }
    return false;
}

SceneManager::SceneManager()
{
    mRootSceneNode = new SceneNode();
    mSkyBoxNode = new SkyBoxNode();
    mPostProcessing = new PostProcessing(GetRenderDevice());
    
    mCameraUBO = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbPerCamera));
    mLightUBO = GetRenderDevice()->CreateUniformBufferWithSize(sizeof(cbLighting));
    
    // 默认创建延迟渲染器
    SetRenderPath(RenderPath::Deferred);
    mSceneRenderer = std::make_unique<DeferredSceneRenderer>();

    // 环境变量兜底开关：GNX_TAA=0 关闭 TAA（默认开启）
    if (const char* taaEnv = std::getenv("GNX_TAA"))
    {
        if (taaEnv[0] == '0')
        {
            mEnableTAA = false;
        }
    }
    SetTAAEnabled(mEnableTAA);
}

SceneManager::~SceneManager()
{
    // 释放相机控制器
    if (mActiveController)
    {
        delete mActiveController;
        mActiveController = nullptr;
    }

    // 释放后处理
    if (mPostProcessing)
    {
        delete mPostProcessing;
        mPostProcessing = nullptr;
    }

    // 释放天空盒
    if (mSkyBoxNode)
    {
        delete mSkyBoxNode;
        mSkyBoxNode = nullptr;
    }

    // 释放根节点（递归删除所有子节点）
    if (mRootSceneNode)
    {
        delete mRootSceneNode;
        mRootSceneNode = nullptr;
    }

    // 释放所有灯光
    for (auto light : mLights)
    {
        delete light;
    }
    mLights.clear();
}

SceneNode * SceneManager::GetRootNode() const
{
    return mRootSceneNode;
}

Light * SceneManager::CreateLight(const std::string &name, Light::LightType type)
{
    Light *light = nullptr;
    switch (type)
    {
        case Light::PointLight:
            light = new PointLight(name);
            break;
            
        case Light::SpotLight:
            light = new SpotLight(name);
            break;
            
        case Light::DirectionLight:
            light = new DirectionLight(name);
            // 保留原有场景首盏太阳光的默认阴影，调用方仍可显式关闭。
            light->setCastShadow(std::none_of(mLights.begin(), mLights.end(), [](const Light* other) {
                return other && other->getLightType() == Light::DirectionLight;
            }));
            break;
            
        default:
            break;
    }
    if (light)
    {
        mLights.push_back(light);
    }
    
    return light;
}

Light * SceneManager::GetLight(const std::string &name) const
{
    for (auto iter : mLights)
    {
        if (iter->getName() == name)
        {
            return iter;
        }
    }
    return nullptr;
}

bool SceneManager::HasLight(const std::string &name) const
{
    for (auto iter : mLights)
    {
        if (iter->getName() == name)
        {
            return true;
        }
    }
    return false;
}

void SceneManager::RemoveLight(Light* light)
{
    if (!light)
    {
        return;
    }

    auto it = std::find(mLights.begin(), mLights.end(), light);
    if (it != mLights.end())
    {
        mLights.erase(it);
    }
}

void SceneManager::DestroyLight(Light* light)
{
    if (!light)
    {
        return;
    }

    RemoveLight(light);
    delete light;
}

void SceneManager::ClearLights()
{
    for (auto light : mLights)
    {
        delete light;
    }
    mLights.clear();
}

void SceneManager::ClearScene()
{
    // 清空所有灯光
    ClearLights();

    // 释放根节点及其所有子节点
    if (mRootSceneNode)
    {
        delete mRootSceneNode;
        mRootSceneNode = new SceneNode();
    }
}

void SceneManager::ResetScene()
{
    // 重置到初始状态
    ClearScene();

    // 重新创建天空盒和后处理
    if (mSkyBoxNode)
    {
        delete mSkyBoxNode;
        mSkyBoxNode = new SkyBoxNode();
    }

    if (mPostProcessing)
    {
        delete mPostProcessing;
        mPostProcessing = new PostProcessing(GetRenderDevice());
    }

    // 清空相机列表
    mCameras.clear();
}

void SceneManager::SetIBLTextures(RCTexturePtr irradianceMap,
                                   RCTexturePtr prefilteredMap,
                                   RCTexturePtr brdfLUT)
{
    if (mSceneRenderer)
    {
        // 透传到 DeferredSceneRenderer
        auto* deferredRenderer = dynamic_cast<DeferredSceneRenderer*>(mSceneRenderer.get());
        if (deferredRenderer)
        {
            deferredRenderer->SetIBLTextures(irradianceMap, prefilteredMap, brdfLUT);
        }
    }
}

void SceneManager::SetSSREnabled(bool enabled)
{
    if (mSceneRenderer)
    {
        auto* deferredRenderer = dynamic_cast<DeferredSceneRenderer*>(mSceneRenderer.get());
        if (deferredRenderer)
        {
            deferredRenderer->SetSSREnabled(enabled);
        }
    }
}

void SceneManager::SetFXAAEnabled(bool enabled)
{
    if (mSceneRenderer)
    {
        auto* deferredRenderer = dynamic_cast<DeferredSceneRenderer*>(mSceneRenderer.get());
        if (deferredRenderer)
        {
            deferredRenderer->SetFXAAEnabled(enabled);
        }
    }
}

bool SceneManager::IsFXAAEnabled() const
{
    if (mSceneRenderer)
    {
        auto* deferredRenderer = dynamic_cast<DeferredSceneRenderer*>(mSceneRenderer.get());
        if (deferredRenderer)
        {
            return deferredRenderer->IsFXAAEnabled();
        }
    }
    return false;
}

void SceneManager::SetTAAEnabled(bool enabled)
{
    if (mEnableTAA != enabled)
    {
        mTaaJitterIndex = 0;
    }
    mEnableTAA = enabled;

    if (mSceneRenderer)
    {
        auto* deferredRenderer = dynamic_cast<DeferredSceneRenderer*>(mSceneRenderer.get());
        if (deferredRenderer)
        {
            deferredRenderer->SetTAAEnabled(enabled);
        }
    }

    if (!enabled)
    {
        // 关闭时确保当前相机不带残留抖动
        CameraPtr cameraPtr = GetCamera("MainCamera");
        if (cameraPtr)
        {
            cameraPtr->ClearProjectionJitter();
        }
    }
}

bool SceneManager::IsTAAEnabled() const
{
    return mEnableTAA;
}

void SceneManager::DestroyCameraController()
{
    if (mActiveController)
    {
        delete mActiveController;
        mActiveController = nullptr;
    }
}

void SceneManager::CreateController(CameraPtr camera, CameraControllerType type)
{
    if (mActiveController)
    {
        delete mActiveController;
        mActiveController = nullptr;
    }

    switch (type)
    {
    case CameraControllerType::FPS:
        mActiveController = new FPSCameraController(camera);
        break;
    case CameraControllerType::Editor:
    default:
        mActiveController = new EditorCameraController(camera);
        break;
    }

    mControllerType = type;
}

CameraPtr SceneManager::CreateCamera(const std::string &name)
{
    CameraPtr camera = std::make_shared<Camera>(GetRenderDevice()->GetRenderDeviceType(), name);

    CreateController(camera, mControllerType);

    mCameras.push_back(camera);
    return camera;
}

CameraPtr SceneManager::GetCamera(const std::string &name) const
{
    for (auto iter : mCameras)
    {
        if (iter->GetName() == name)
        {
            return iter;
        }
    }
    
    return nullptr;
}

void SceneManager::SetRenderPath(RenderPath path)
{
    mRenderPath = path;
}

void SceneManager::SetDeferredOptionalPassesEnabled(bool enabled)
{
    if (auto* deferred = dynamic_cast<DeferredSceneRenderer*>(mSceneRenderer.get()))
        deferred->SetOptionalPassesEnabled(enabled);
}

void SceneManager::SetFrameCaptureTarget(RCTexturePtr target)
{
    if (auto* deferred = dynamic_cast<DeferredSceneRenderer*>(mSceneRenderer.get()))
        deferred->SetCaptureTarget(std::move(target));
}

void SceneManager::Render(RenderEncoderPtr renderEncoder)
{
    // 如果是延迟渲染，获取最终纹理并呈现
    if (mRenderPath == RenderPath::Deferred)
    {
        mSceneRenderer->Render(this, mLastDeltaTime);
        return;
    }
}

void SceneManager::Update(float deltaTime)
{
    // 记录上一帧 delta，供 Render 阶段回收瞬态资源使用
    mLastDeltaTime = deltaTime;

    // Sync & update camera controller
    if (mActiveController)
    {
        if (!mActiveController->IsSynced())
        {
            mActiveController->SyncFromCamera();
        }
        mActiveController->Update(deltaTime);
    }
    
    //更新相机 - 支持当前激活的相机
    CameraPtr cameraPtr = GetCamera("MainCamera");
    if (!cameraPtr && !mCameras.empty())
    {
        // 如果找不到 MainCamera，使用第一个相机
        cameraPtr = mCameras[0];
    }

    if (!cameraPtr)
    {
        // 递归更新所有节点
        UpdateNodeRecursive(mRootSceneNode, deltaTime);
        return;
    }
    
    UpdateCameraInfo(cameraPtr);

    UpdateLightInfo();

    // 递归更新所有节点
    UpdateNodeRecursive(mRootSceneNode, deltaTime);

    // Tick 所有虚拟纹理管理器（Readback → Dispatch → SyncToGPU）
    for (auto& vt : mVTManagers)
    {
        vt->Tick();
    }
}

void SceneManager::UpdateNodeRecursive(SceneNode* node, float deltaTime)
{
    if (!node || !node->IsActive())
    {
        // 跳过不活跃的节点
        return;
    }

    // 更新当前节点
    node->Update(deltaTime);

    // 递归更新所有子节点
    for (SceneNode* child : node->GetAllNodes())
    {
        UpdateNodeRecursive(child, deltaTime);
    }
}

void SceneManager::UpdateCameraInfo(CameraPtr cameraPtr)
{
    // TAA 子像素抖动：Halton(2,3) 序列，范围为像素内的 [-0.5, 0.5] 像素
    Vector2i viewSize = cameraPtr->GetViewSize();
    float jitterNdcX = 0.0f;
    float jitterNdcY = 0.0f;
    if (mEnableTAA && viewSize.x > 0 && viewSize.y > 0)
    {
        const uint32_t sequenceIndex = mTaaJitterIndex + 1; // 跳过 index 0（值为 0）
        mTaaJitterIndex = (mTaaJitterIndex + 1) % kTaaJitterPeriod;

        const float jitterPxX = HaltonSequence(sequenceIndex, 2) - 0.5f;
        const float jitterPxY = HaltonSequence(sequenceIndex, 3) - 0.5f;
        jitterNdcX = 2.0f * jitterPxX / static_cast<float>(viewSize.x);
        jitterNdcY = 2.0f * jitterPxY / static_cast<float>(viewSize.y);
    }
    cameraPtr->SetProjectionJitter(jitterNdcX, jitterNdcY);

    cbPerCamera perCamera;
    perCamera.MATRIX_P = cameraPtr->GetProjectionMatrix();
    perCamera.MATRIX_INV_P = perCamera.MATRIX_P.Inverse();
    perCamera.MATRIX_V = cameraPtr->GetViewMatrix();
    perCamera.MATRIX_INV_V = perCamera.MATRIX_V.Inverse();
    perCamera.MATRIX_VP = perCamera.MATRIX_P * perCamera.MATRIX_V;
    perCamera.MATRIX_INV_VP = perCamera.MATRIX_VP.Inverse();
    
    // 从（未抖动的）VP 矩阵提取视锥体裁剪平面，传递给 GPU 用于 视锥 剔除
    const mathutil::Matrix4x4f unjitteredVP =
        cameraPtr->GetUnjitteredProjectionMatrix() * perCamera.MATRIX_V;
    {
        mathutil::Frustumf frustum;
        frustum.InitFrustum(unjitteredVP, true);
        const mathutil::Vector4f* planes = frustum.GetPlanes();
        for (int i = 0; i < 6; i++)
        {
            perCamera.frustumPlanes[i] = mathutil::make_simd_float4(planes[i].x, planes[i].y, planes[i].z, planes[i].w);
        }
    }
    
    // 未抖动 VP（当前帧 + 上一帧）：供 TAA 重投影使用，禁止把子像素抖动带入历史 UV
    perCamera.MATRIX_NoJitterVP = unjitteredVP;
    perCamera.MATRIX_NoJitterP  = cameraPtr->GetUnjitteredProjectionMatrix();

    // 写入上一帧的 VP 矩阵（第一帧为零矩阵，Motion Vector 输出为零）
    if (mHasPreviousFrameVP)
    {
        perCamera.MATRIX_PrevVP = mPreviousFrameVP;
        perCamera.MATRIX_PrevInvVP = mPreviousFrameInvVP;
        perCamera.MATRIX_PrevNoJitterVP = mPreviousFrameNoJitterVP;
    }
    else
    {
        perCamera.MATRIX_PrevVP = mathutil::Matrix4x4f::ZERO;
        perCamera.MATRIX_PrevInvVP = mathutil::Matrix4x4f::ZERO;
        perCamera.MATRIX_PrevNoJitterVP = mathutil::Matrix4x4f::ZERO;
    }
    
    perCamera.WorldSpaceCameraPos = mathutil::make_simd_float3(cameraPtr->GetPosition());
    
    double nearPlane = cameraPtr->GetNearZ();
    double farPlane = cameraPtr->GetFarZ();
    
    perCamera.ScreenParams = mathutil::make_simd_float4(viewSize.x, viewSize.y,
                                                1.0 + 1.0 / viewSize.x, 1.0 + 1.0 / viewSize.y);
    
    perCamera.ProjectionParams = mathutil::make_simd_float4(1.0, nearPlane, farPlane, 1.0 / farPlane);
    
    // Values used to linearize the Z buffer (http://www.humus.name/temp/Linearize%20depth.txt)
    // 传统 Z: x = 1-far/near, y = far/near, z = x/far, w = y/far
    // 无限远 Reverse-Z: 线性深度 = near / depth, 即 1 / (depth/near)
    // 所以 _ZBufferParams.z = 1/near, _ZBufferParams.w = 0
    // LinearEyeDepth = 1.0 / (_ZBufferParams.z * depth + _ZBufferParams.w) = near / depth
    if (BuildSetting::mUseReverseZ)
    {
        perCamera.ZBufferParams = mathutil::make_simd_float4(
            -1.0 + (farPlane / nearPlane), 1.0,
            1.0 / nearPlane, 0.0);
    }
    else
    {
        perCamera.ZBufferParams = mathutil::make_simd_float4(1.0 - (farPlane / nearPlane), farPlane / nearPlane,
                                                             (1.0 - (farPlane / nearPlane)) / farPlane, (farPlane / nearPlane) / farPlane);
    }
    
    mCameraUBO->SetData(&perCamera, 0, sizeof(perCamera));
    
    // 缓存当前帧的 VP 矩阵供下一帧使用（Motion Vector）
    mPreviousFrameVP = perCamera.MATRIX_VP;
    mPreviousFrameInvVP = perCamera.MATRIX_INV_VP;
    mPreviousFrameNoJitterVP = unjitteredVP;
    mHasPreviousFrameVP = true;
}

void SceneManager::UpdateLightInfo()
{
    //更新灯光 - 支持第一个有效灯光
    Light * pointLight = GetLight("mainLight");
    if (!pointLight && !mLights.empty())
    {
        // 如果找不到 mainLight，使用第一个灯光
        pointLight = mLights[0];
    }

    if (pointLight)
    {
        cbLighting lightInfo;
        Vector3f lightColor = pointLight->getColor();
        lightInfo.LightColor = mathutil::make_simd_float4(lightColor.x, lightColor.y, lightColor.z, 1.0);
        lightInfo.Strength = mathutil::make_simd_float4(pointLight->getStrength().x, pointLight->getStrength().y, pointLight->getStrength().z, 0.0f);
        Vector3f lightPos = pointLight->getPosition();
        lightInfo.WorldSpaceLightPos = mathutil::make_simd_float4(lightPos.x, lightPos.y, lightPos.z, 1.0);
        lightInfo.FalloffStart = pointLight->getFalloffStart();
        lightInfo.FalloffEnd = pointLight->getFalloffEnd();

        mLightUBO->SetData(&lightInfo, 0, sizeof(cbLighting));
    }
}

void SceneManager::SetCameraControllerType(CameraControllerType type)
{
    mControllerType = type;

    // Find the active camera
    CameraPtr cameraPtr = GetCamera("MainCamera");
    if (!cameraPtr && !mCameras.empty())
    {
        cameraPtr = mCameras[0];
    }

    if (!cameraPtr)
    {
        return;
    }

    CreateController(cameraPtr, type);
}

void SceneManager::OnEvent(GNXEngine::Event& e)
{
    if (mActiveController)
    {
        mActiveController->OnEvent(e);
    }
}

ImGuiRendererPtr SceneManager::GetImGuiRenderer()
{
    // 未启用时不创建：避免 demo 从未使用 UI 也被迫初始化 ImGui 上下文、
    // 探测/加载系统 CJK 字体、编译 ImGui 管线并分配顶点缓冲。
    if (!mImGuiEnabled)
    {
        return nullptr;
    }

    if (!mImGuiRenderer)
    {
        RenderDevicePtr device = GetRenderDevice();
        if (!device)
        {
            return nullptr;
        }

        ImGuiRendererPtr renderer = std::make_shared<ImGuiRenderer>();
        if (!renderer->Initialize(device.get()))
        {
            LOG_ERROR("SceneManager: initialize ImGui renderer failed");
            return nullptr;
        }
        mImGuiRenderer = renderer;
    }
    return mImGuiRenderer;
}

uint32_t SceneManager::AddVTManager(const VirtualTextureConfig& config,
                                    std::shared_ptr<IVirtualTextureDataSource> dataSource,
                                    const mathutil::Vector2i& viewSize,
                                    uint32_t feedbackScale)
{
    auto vt = std::make_shared<VirtualTextureManager>();
    vt->Initialize(config, dataSource, viewSize, feedbackScale);
    return AddVTManager(std::move(vt));
}

uint32_t SceneManager::AddVTManager(VirtualTextureManagerPtr vt)
{
    if (!vt || !vt->GetAtlasTexture())
        return UINT32_MAX;
    const uint32_t index = GetVTManagerCount();
    mVTManagers.push_back(std::move(vt));
    return index;
}

VirtualTextureManagerPtr SceneManager::GetVTManager(uint32_t index) const
{
    if (index < mVTManagers.size())
    {
        return mVTManagers[index];
    }
    return nullptr;
}

NS_RENDERSYSTEM_END
