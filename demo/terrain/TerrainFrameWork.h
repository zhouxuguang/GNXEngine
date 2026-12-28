//
//  TerrainFrameWork.h
//  terrain
//
//  Terrain Phase 1 Demo - Heightmap driven terrain rendering
//  through the deferred lighting pipeline.
//

#ifndef TERRAIN_FRAMEWORK_H
#define TERRAIN_FRAMEWORK_H

#include "Runtime/GNXEngine/include/AppFrameWork.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include "Runtime/GNXEngine/include/Events/KeyEvent.h"
#include "Runtime/MathUtil/include/Matrix4x4.h"
#include "Runtime/RenderCore/include/RCTexture.h"
#include "Runtime/RenderSystem/include/terrain/TerrainComponent.h"

NS_RENDERSYSTEM_BEGIN
class SkyBox;
NS_RENDERSYSTEM_END

class TerrainFrameWork : public GNXEngine::AppFrameWork
{
public:
    TerrainFrameWork(const GNXEngine::WindowProps& props);

    void Initlize() override;
    void Resize(uint32_t width, uint32_t height) override;
    void RenderFrame() override;
    void OnEvent(GNXEngine::Event& e) override;

private:
    void BuildImGuiPanel();

    RenderSystem::SkyBox* mSkyBox = nullptr;
    RenderSystem::TerrainComponent* mTerrainComponent = nullptr;

    // 颜色 VT 的物理 atlas（与 VT manager 共享所有权，供 ImGui 预览使用）
    RCTexturePtr mAtlasTexture = nullptr;
    uint32_t mUploadsPerFrame = 4;

    bool mShowPanel = true;
    bool mShowAtlasPreview = true;
    float mAtlasPreviewSize = 256.0f;
    bool mWireframe = false;

    // 场景只创建一次：Resize 会被窗口尺寸变化反复调用
    bool mSceneCreated = false;
};

#endif /* TERRAIN_FRAMEWORK_H */
