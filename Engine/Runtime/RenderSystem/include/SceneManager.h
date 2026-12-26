//
//  SceneManager.h
//  GNXEngine
//
//  Created by zhouxuguang on 2022/8/13.
//

#ifndef GNXENGINE_INCLUDE_SCENEMANGER_INCVSDJVKJND
#define GNXENGINE_INCLUDE_SCENEMANGER_INCVSDJVKJND

#include "RSDefine.h"
#include "Runtime/MathUtil/include/Vector3.h"
#include "SceneNode.h"
#include "Camera.h"
#include "CameraController.h"
#include "Light.h"
#include "mesh/MeshDrawUtil.h"
#include "PostProcess/PostProcessing.h"
#include "SceneRenderer.h"
#include "UI/ImGuiRenderer.h"
#include "VirtualTexture/VirtualTextureManager.h"
#include <memory>
#include <vector>

NAMESPACE_GNXENGINE_BEGIN
class Event;
NAMESPACE_GNXENGINE_END

NS_RENDERSYSTEM_BEGIN

class SkyBoxNode;

// 渲染路径枚举
enum class RenderPath
{
    Forward,        // 前向渲染
    Deferred,       // 延迟渲染（默认）
    Hybrid          // 混合渲染（部分前向，部分延迟）
};

// 场景管理器，先用这种简单的管理
class RENDERSYSTEM_API SceneManager
{
public:
    static SceneManager* GetInstance();
    static void DestroyInstance();

    SceneNode* GetRootNode() const;

    PostProcessing *GetPostProcessing() const
    {
        return mPostProcessing;
    }

    Light *CreateLight(const std::string &name, Light::LightType type);

    virtual Light *GetLight(const std::string &name) const;

    virtual bool HasLight(const std::string &name) const;

    // 移除灯光（不删除）
    void RemoveLight(Light* light);

    // 销毁灯光（删除）
    void DestroyLight(Light* light);

    // 清空所有灯光
    void ClearLights();

    // 获取所有灯光
    const std::vector<Light*>& GetAllLights() const { return mLights; }

    CameraPtr CreateCamera(const std::string &name);

    CameraPtr GetCamera(const std::string &name) const;

    bool HasCamera(const std::string &name) const;

    void AddCamera(CameraPtr camera)
    {
        mCameras.push_back(camera);
    }
    
    SkyBoxNode* GetSkyBox() const
    {
        return mSkyBoxNode;
    }
    
    RenderInfo GetRenderInfo() const
    {
        RenderInfo renderInfo;
        renderInfo.cameraUBO = mCameraUBO;
        renderInfo.lightUBO = mLightUBO;
        
        return renderInfo;
    }
    
    /**
     * 设置渲染路径
     * @param path 渲染路径类型
     */
    void SetRenderPath(RenderPath path);
    void SetDeferredOptionalPassesEnabled(bool enabled);
    void SetFrameCaptureTarget(RCTexturePtr target);
    
    /**
     * 获取当前渲染路径
     */
    RenderPath GetRenderPath() const { return mRenderPath; }
    
    //渲染（使用选择的渲染路径）
    void Render(RenderEncoderPtr renderEncoder);

    //更新函数, deltaTime 秒
    void Update(float deltaTime);

    /**
     * 设置相机控制器类型，默认是 Editor (轨道相机)
     * 如果当前没有相机则什么都不做，等下次有相机时使用
     */
    void SetCameraControllerType(CameraControllerType type);

    /**
     * 获取当前相机控制器类型
     */
    CameraControllerType GetCameraControllerType() const { return mControllerType; }

    /**
     * 获取当前相机控制器（可能为 nullptr）
     */
    CameraController* GetCameraController() const { return mActiveController; }

    /**
     * 解绑并销毁当前相机控制器，之后引擎不再自动接管相机 / 转发输入事件。
     *
     * 适用于需要自行管理相机的场景。CreateCamera() 默认挂接使用引擎 Y-up
     * 坐标约定的轨道相机；自定义控制器若要独占输入，可调用本接口解绑。
     */
    void DestroyCameraController();

    // Forward an event to the active camera controller
    void OnEvent(GNXEngine::Event& e);

    /**
     * 启用 / 关闭 ImGui UI 层（默认关闭）。
     * 关闭时 GetImGuiRenderer() 不会创建 ImGui 上下文与相关 GPU 资源，
     * 渲染管线也不会绘制 UI；只有显式启用后才按需创建。
     */
    void SetImGuiEnabled(bool enabled) { mImGuiEnabled = enabled; }
    bool IsImGuiEnabled() const { return mImGuiEnabled; }

    /**
     * 获取 ImGui UI 层（首次调用时按需创建并初始化）。
     * 仅在 SetImGuiEnabled(true) 后有效；未启用时返回 nullptr 且不创建任何资源。
     * 返回的指针由 SceneManager 持有，调用方直接使用即可。
     */
    ImGuiRendererPtr GetImGuiRenderer();

    /**
     * 查询已创建的 ImGui UI 层，不会触发创建。
     * 供渲染管线（Present Pass）使用：UI 未启用或尚未创建时不绘制。
     */
    const ImGuiRendererPtr& PeekImGuiRenderer() const { return mImGuiRenderer; }

    // 清空场景（删除所有节点和灯光）
    void ClearScene();

    // 重置场景到初始状态
    void ResetScene();

    /**
     * 设置 IBL 环境光照贴图资源
     * @param irradianceMap 漫反射辐照度贴图（CubeMap）
     * @param prefilteredMap 预过滤高光贴图（CubeMap + Mipmap）
     * @param brdfLUT BRDF 分割求和预积分表（2D Texture）
     */
    void SetIBLTextures(RenderCore::RCTexturePtr irradianceMap,
                        RenderCore::RCTexturePtr prefilteredMap,
                        RenderCore::RCTexturePtr brdfLUT);

    void SetSSREnabled(bool enabled);

    /// 设置 FXAA 抗锯齿开关（透传到延迟渲染器的 Present 后处理）
    void SetFXAAEnabled(bool enabled);
    bool IsFXAAEnabled() const;

    /// 设置 TAA 抗锯齿开关（默认开启；同时驱动每帧相机投影抖动）
    void SetTAAEnabled(bool enabled);
    bool IsTAAEnabled() const;

    // ==================== 虚拟纹理系统 ====================

    /**
     * @brief 添加一个虚拟纹理管理器
     * @param config VT 配置
     * @param dataSource 数据源
     * @param viewSize 视口尺寸
     * @param feedbackScale feedback 降采样倍率（默认 16）
     * @return 管理器在数组中的索引，后续通过 GetVTManager(index) 访问
     */
    uint32_t AddVTManager(const VirtualTextureConfig& config,
                          std::shared_ptr<IVirtualTextureDataSource> dataSource,
                          const mathutil::Vector2i& viewSize,
                          uint32_t feedbackScale = 16);

    /// 注册已初始化并完成资源检查的 VT 管理器。
    uint32_t AddVTManager(VirtualTextureManagerPtr vt);

    /// 获取第 index 个 VT 管理器
    VirtualTextureManagerPtr GetVTManager(uint32_t index) const;

    /// VT 管理器数量
    uint32_t GetVTManagerCount() const { return (uint32_t)mVTManagers.size(); }

private:
    // 递归更新节点
    void UpdateNodeRecursive(SceneNode* node, float deltaTime);
    
    // 更新相机信息
    void UpdateCameraInfo(CameraPtr camera);
    
    // 更新灯光信息
    void UpdateLightInfo();

    // 创建指定类型的控制器
    void CreateController(CameraPtr camera, CameraControllerType type);

private:
    SceneNode *mRootSceneNode = nullptr;       //根节点
    std::vector<Light*> mLights;              //灯光的列表
    std::vector<CameraPtr> mCameras;            //相机的列表
    
    SkyBoxNode* mSkyBoxNode = nullptr;   //天空盒的特殊节点
    PostProcessing *mPostProcessing = nullptr;

    // ImGui UI 层（按需创建，仅在启用后创建）
    bool mImGuiEnabled = false;
    ImGuiRendererPtr mImGuiRenderer = nullptr;
    
    CameraController* mActiveController = nullptr;  // active camera controller (polymorphic)
    CameraControllerType mControllerType = CameraControllerType::Editor;  // desired type
    
    UniformBufferPtr mCameraUBO = nullptr;
    UniformBufferPtr mLightUBO = nullptr;

    // 缓存上一帧的 VP 矩阵，用于 Motion Vector 生成
    mathutil::Matrix4x4f mPreviousFrameVP;
    mathutil::Matrix4x4f mPreviousFrameInvVP;
    // 上一帧未抖动的 VP（TAA 重投影用，见 UpdateCameraInfo）
    mathutil::Matrix4x4f mPreviousFrameNoJitterVP;
    bool mHasPreviousFrameVP = false;

    // TAA 抗锯齿状态与 Halton 抖动序列下标
    bool mEnableTAA = true;
    uint32_t mTaaJitterIndex = 0;
    
    // 上一帧的 delta 时间（秒），供 Render 阶段回收瞬态资源使用
    float mLastDeltaTime = 0.0f;

    RenderPath mRenderPath = RenderPath::Deferred;  // 默认使用延迟渲染
    SceneRendererUniPtr mSceneRenderer = nullptr;
    
    std::vector<VirtualTextureManagerPtr> mVTManagers;  // 虚拟纹理管理器数组
    
    SceneManager();
    
    ~SceneManager();
};

NS_RENDERSYSTEM_END

#endif /* GNXENGINE_INCLUDE_SCENEMANGER_INCVSDJVKJND */
