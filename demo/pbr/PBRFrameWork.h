//
//  PBRFrameWork.h
//  pbr
//
//  PBR (Physically Based Rendering) Demo
//  Demonstrates PBR material rendering with the DamagedHelmet model,
//  multiple material spheres (metal/roughness variations),
//  and a textured ground plane.
//

#ifndef PBRFrameWork_h
#define PBRFrameWork_h

#include "Runtime/GNXEngine/include/AppFrameWork.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include "Runtime/GNXEngine/include/Events/KeyEvent.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/RenderCore/include/RCTexture.h"

// 前置声明（避免引入完整头文件）
NS_RENDERSYSTEM_BEGIN
class SkyBox;
class SkyBoxNode;
NS_RENDERSYSTEM_END

class PBRFrameWork : public GNXEngine::AppFrameWork
{
public:
    PBRFrameWork(const GNXEngine::WindowProps& props);
    
    virtual void Initlize() override;
    virtual void Resize(uint32_t width, uint32_t height) override;
    virtual void RenderFrame() override;
    virtual void OnEvent(GNXEngine::Event& e) override;
    
private:
    bool OnKeyUp(GNXEngine::KeyReleasedEvent& e);
    void SetupImGui();
    void BuildImGuiPanel();
    void CreateScene(uint32_t width, uint32_t height);
    void CreateIBL();
    void CreateSkybox();
    void CreateHelmet();

private:
    // 场景只创建一次（避免 Resize 事件重复创建）
    bool mSceneCreated = false;

    // ImGui 调试面板（用于对比 TAA / FXAA 开关前后的抗锯齿效果）
    bool mEnableTAA = true;
    bool mEnableFXAA = false;
    bool mShowPanel = true;

    // IBL 资源（来自 .texture 资产）
    RenderCore::RCTextureCubePtr mIrradianceMap = nullptr;
    RenderCore::RCTextureCubePtr mPrefilteredMap = nullptr;
    RenderCore::RCTexture2DPtr   mBRDFLUT = nullptr;

    // 天空盒
    RenderSystem::SkyBox* mSkyBox = nullptr;
};

#endif /* PBRFrameWork_h */
