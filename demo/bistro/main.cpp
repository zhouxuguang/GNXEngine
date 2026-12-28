#include "BistroTextures.h"
#include "BistroScene.h"
#include "Runtime/AssetManager/include/AssetFileHeader.h"
#include "Runtime/AssetManager/include/MeshMessageUtil.h"
#include "Runtime/BaseLib/include/FileUtil.h"

#include "Runtime/GNXEngine/include/AppFrameWork.h"
#include "Runtime/GNXEngine/include/Events/KeyEvent.h"
#include "Runtime/RenderSystem/include/Atmosphere/AtmosphereComponent.h"
#include "Runtime/RenderSystem/include/Atmosphere/AtmosphereModel.h"
#include "Runtime/RenderSystem/include/ImageTextureUtil.h"
#include "Runtime/RenderSystem/include/RenderEngine.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include "Runtime/RenderSystem/include/SkyBox.h"
#include "Runtime/RenderSystem/include/SkyBoxNode.h"
#include "Runtime/RenderSystem/include/mesh/MeshRenderer.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/BaseLib/include/DateTime.h"
#include "Runtime/MathUtil/include/AABB.h"
#include <cstring>
#include <cstdlib>

#include <array>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <iostream>
#include <optional>
#include <unordered_map>
#include <imgui.h>

namespace fs = std::filesystem;
using namespace RenderSystem;
using namespace RenderCore;
using namespace mathutil;
using nlohmann::json;

namespace
{
struct View
{
    Vector3f eye;
    Vector3f target;
};

struct CameraFrame
{
    Vector3f eye;
    Vector3f direction;
    Vector3f up;
};

constexpr double kCameraPlaybackSpeed = 1.0;

// FBX 灯光强度为 Falcor 物理单位（太阳 ≈110，室内点光 ≈280）。
// 引擎延迟光照输出经 ACES 直接色调映射、无独立曝光项，这里用统一曝光系数
// 把物理强度映射到 ACES 舒适的亮度区间，并以当前太阳观感为锚点（2.6 / 110.1）。
// Wine 的 HDR 自发光使用同一曝光，灯具补光则采用曝光后的强度。
constexpr float kLightExposure = 2.6f / 110.1f;

// 夜景移除太阳和 HDR 环境贴图。各组灯在下方独立调节，
// 强度与范围参数仍沿用这一场景倍率。
constexpr float kNightEmissiveGain = 3.2f;
constexpr float kNightBulbGain = 3.2f;
constexpr float kNightRangeGain = 1.4f;
constexpr float kNightFovY = 55.0f;
constexpr double kNightCameraDuration = 15.0;

struct SceneEntry
{
    fs::path path;
    bool night = false;
    bool nightCameraTour = false;
};

const char* GetBackendName(RenderDeviceType type)
{
    switch (type)
    {
        case METAL:  return "Metal";
        case VULKAN: return "Vulkan";
        case DX12:   return "DirectX 12";
    }
    return "Unknown";
}

Vector3f ReadVector(const json& value)
{
    const auto xyz = value.get<std::array<float, 3>>();
    return Vector3f(xyz[0], xyz[1], xyz[2]);
}

struct SceneMesh
{
    MeshPtr mesh;
    MaterialPtr material;
};

// Bistro batches several same-color bulbs and some spotlight panels into one mesh.
// They are less than 0.6 m across and separated by more than a metre.
std::vector<std::vector<Vector3f>> FixtureParts(const Mesh& mesh, const Matrix4x4f& world)
{
    std::vector<std::vector<Vector3f>> parts;
    const auto positions = mesh.GetPositionBegin();
    // Use triangle order so the first three points give the panel's emitting normal.
    for (auto index : mesh.GetIndices())
    {
        const auto point = world * positions[index];
        const auto part = std::find_if(parts.begin(), parts.end(), [&](const auto& vertices) {
            return vertices.front().DistanceSquared(point) < 0.6f * 0.6f;
        });
        if (part != parts.end())
            part->push_back(point);
        else
            parts.push_back({point});
    }
    return parts;
}

void AddFixtureLights(const SceneMesh& entry, const Matrix4x4f& world, float scale, bool night = false)
{
    const auto name = entry.material->GetName();
    const auto& mesh = *entry.mesh;
    auto& scene = *SceneManager::GetInstance();
    const float gain = night ? kNightBulbGain : 1.0f;
    const float rangeGain = night ? kNightRangeGain : 1.0f;
    std::string sourceName;
    const auto add = [&](const Vector3f& position, const Vector3f& color, float strength, float range,
                         float spotPower = 0.0f, Vector3f direction = {0, -1, 0}) {
        const auto id = sourceName.empty() ? name + " " + std::to_string(scene.GetAllLights().size()) : sourceName;
        auto* light = scene.CreateLight(id, spotPower > 0 ? Light::SpotLight : Light::PointLight);
        light->setPosition(position);
        light->setColor(color);
        const float power = strength * (sourceName.empty() ? gain : 1.0f);
        light->setStrength(Vector3f(power, power, power));
        light->setFalloffStart(0);
        light->setFalloffEnd(range * rangeGain * scale);
        if (spotPower > 0)
        {
            auto* spot = static_cast<SpotLight*>(light);
            spot->setDirection(direction.Normalize());
            spot->setSpotPower(spotPower);
        }
        return light;
    };
    const auto addShadowSpot = [&](const Vector3f& position, const Vector3f& target, const Vector3f& color,
                                   float strength, float range, float spotPower) {
        auto* light = add(position, color, strength, range, spotPower, target - position);
        light->setCastShadow(true);
        light->setShadowSoftness(0.9f);
    };

    // Linear RGB sampled from the six uniform ORCA string-light DDS maps.
    static const std::unordered_map<std::string, Vector3f> stringColors = {
        {"Paris_StringLights_01_Orange_Color_Emissive", {1, 0.178f, 0.0065f}},
        {"Paris_StringLights_01_Blue_Color_Emissive", {0, 0.017f, 1}},
        {"Paris_StringLights_01_White_Color_Emissive", {1, 1, 1}},
        {"Paris_StringLights_01_Pink_Color_Emissive", {1, 0.0006f, 0.565f}},
        {"Paris_StringLights_01_Red_Color_Emissive", {1, 0.0003f, 0}},
        {"Paris_StringLights_01_Green_Color_Emissive", {0, 1, 0.0015f}},
    };
    if (const auto color = stringColors.find(name); color != stringColors.end())
    {
        const float strength = night ? (color->second.y > 0.95f ? 0.32f : 0.48f) : 0.55f;
        for (const auto& part : FixtureParts(mesh, world))
            add(AxisAlignedBoxf::FromPositions(part).center, color->second, strength, night ? 2.45f : 2.5f);
        return;
    }
    if (name == "Spotlight_Glass_Emissive")
    {
        for (const auto& panel : FixtureParts(mesh, world))
        {
            if (panel.size() < 3)
                continue;
            const auto normal = Vector3f::CrossProduct(panel[1] - panel[0], panel[2] - panel[0]);
            if (normal.LengthSq() <= 1e-10f)
                continue;
            const auto center = AxisAlignedBoxf::FromPositions(panel).center;
            // 店招上方的射灯退离立面，照向各自的招牌。
            if (night && std::abs(center.y - 6.59f) < 0.05f)
            {
                auto direction = normal;
                direction.Normalize();
                const Vector3f horizontal(direction.x, 0, direction.z);
                add(center + horizontal * 0.48f, {0.78f, 0.91f, 1}, 5.5f, 1.9f, 5.2f,
                    {-direction.x * 0.6f, -1, -direction.z * 0.6f});
            }
            // 左灯照亮菜单牌上沿。右灯在红棚下，只保留较弱的局部照明。
            else if (night && center.x < 0 && center.y < 4.4f)
            {
                const bool leftOfEntrance = center.z < 0;
                const Vector3f position = center + Vector3f(-0.24f, 0.03f, 0.11f);
                if (leftOfEntrance)
                    add(position, {0.94f, 1, 1}, 32.0f, 0.77f, 8.0f, {1.18f, -1, -0.54f});
                else
                    add(position, {0.94f, 1, 1}, 5.0f, 0.77f, 8.0f, {1.18f, -1, -0.22f});
            }
            else
            {
                add(center, night ? Vector3f(1, 0.68f, 0.40f) : Vector3f(1, 1, 1),
                    night ? 2.4f : 1.5f, night ? 5.2f : 3.2f, night ? 2.5f : 5.0f, normal);
            }
        }
        return;
    }
    if (name == "LanternEmissive")
    {
        if (night)
        {
            std::vector<Vector3f> lanternVertices;
            lanternVertices.reserve(mesh.GetVertexCount());
            for (auto it = mesh.GetPositionBegin(); it != mesh.GetPositionEnd(); ++it)
                lanternVertices.push_back(world * *it);
            const auto center = AxisAlignedBoxf::FromPositions(lanternVertices).center;
            // 按外景中灯笼的位置分配补光，减少和下方球灯叠加。
            // 目标光位依次覆盖左侧街巷、正门、右侧外墙、拱门和 Vespa。
            if (center.z < -9.0f)
                add({0, 5.3f, -20}, {1, 0.60f, 0.51f}, 1.42f, 7.95f);
            else if (center.z < 0)
                addShadowSpot({-4.35f, 3.7f, -0.55f}, {-3.0f, 1.1f, -1.0f},
                              {1, 0.58f, 0.46f}, 1.48f, 4.5f, 1.25f);
            else if (center.x < 5.0f)
                add({11.5f, 8, 13}, {1, 0.39f, 0.25f}, 0.73f, 7.65f);
            else if (center.x < 10.0f)
                add({16, 7.7f, 19.5f}, {1, 0.36f, 0.14f}, 1.0f, 8.15f);
            else
                // 从雨棚前方向街面投射车影，保留红棚上方照亮招牌和阳台的点光。
                addShadowSpot({-6.45f, 5.4f, -0.2f}, {-7.9f, 0.4f, 0.6f},
                              {1, 0.75f, 0.59f}, 1.45f, 5.0f, 3.4f);
        }
        return;
    }
    if (name == "Awnings_Fabric")
    {
        if (night)
        {
            std::vector<Vector3f> awningVertices;
            awningVertices.reserve(mesh.GetVertexCount());
            for (auto it = mesh.GetPositionBegin(); it != mesh.GetPositionEnd(); ++it)
                awningVertices.push_back(world * *it);
            const auto center = AxisAlignedBoxf::FromPositions(awningVertices).center;
            // 保留向街道伸出的水平偏移，把两侧补光提到布面上方。
            // 中央红棚使用单独的光位。
            Vector3f outward(center.x, 0, center.z);
            if (outward.LengthSq() > 1e-4f)
                outward.Normalize();
            else
                outward = Vector3f(0, 0, 1);
            const auto streetEdge = center + outward * 1.4f;
            if (streetEdge.x < -4.0f)
                add({-6.5f, 7.6f, 0.1f}, {1, 0.6f, 0.36f}, 2.09f, 4.72f);
            else if (streetEdge.z < 0)
                add(streetEdge + Vector3f(-2.1f, 3.1f, 0.2f), {1, 0.32f, 0.25f}, 1.04f, 4.83f);
            else
                add(streetEdge + Vector3f(0, 3.6f, 0.25f), {1, 0.38f, 0.19f}, 0.87f, 4.93f);
        }
        return;
    }

    const bool bar = name.starts_with("MASTER_Interior_01_Paris_Lantern");
    if (!bar && name != "Emissive_StreetLight" && name != "Paris_Ceiling_Lamp" &&
        name != "Paris_CeilingFan" && name != "Paris_Wall_Bulb_Light" && name != "Lightbulb")
        return;

    // A rotated local box overestimates the height of the recessed light panels.
    std::vector<Vector3f> vertices;
    vertices.reserve(mesh.GetVertexCount());
    for (auto it = mesh.GetPositionBegin(); it != mesh.GetPositionEnd(); ++it)
        vertices.push_back(world * *it);
    const auto bounds = AxisAlignedBoxf::FromPositions(vertices);
    auto center = bounds.center;
    const float height = bounds.Height();
    if (name == "Emissive_StreetLight")
    {
        // The emissive map is shared by street lanterns, globes under the awnings and downlights.
        // Tune the night street lanterns and globes separately from their visible emission.
        const Vector3f amber = night ? Vector3f(1, 0.38f, 0.14f) : Vector3f(1, 0.283f, 0.063f);
        if (night && height > 0.5f)
            add(center, {1, 0.47f, 0.286f}, center.z > 4 ? 1.42f : 1.5f, 11.0f, 2.32f);
        else if (night && height > 0.1f && center.z < 0 && center.z > -9.0f)
        {
            // 球形灯罩是不透明的发光网格，光源必须在罩底外，避免灯罩遮住整张阴影图。
            center.y = bounds.minimum.y - 0.03f * scale;
            addShadowSpot(center, {-0.45f, 1.0f, -7.55f}, {1, 0.443f, 0.130f}, 9.75f, 3.0f, 1.35f);
        }
        else if (night && height > 0.1f)
            add(center, {1, 0.443f, 0.130f}, center.z < 0 ? 8.6f : 4.5f, center.z < 0 ? 2.55f : 3.53f);
        else if (height > 0.5f)
            add(center, amber, 1.4f, 9.5f, 2.0f);
        else if (height > 0.1f)
            add(center, amber, 1.6f, 4.2f);
        else
            add(center, amber, night ? 2.2f : 1.6f, night ? 6.0f : 5.0f, 3.0f);
    }
    else if (name == "Paris_Ceiling_Lamp")
    {
        // Use the authored bulb positions when available. Standalone Wine only has the shades.
        center.y = bounds.minimum.y;
        Vector3f tint(1, 0.807f, 0.442f);
        float strength = 280.8f * kLightExposure;
        float range = 7.07f;
        for (auto* light : scene.GetAllLights())
        {
            if (light->getLightType() == Light::PointLight && light->getPosition().Distance(center) < 0.15f * scale)
            {
                sourceName = light->getName();
                center = light->getPosition();
                tint = light->getColor();
                strength = light->getStrength().x;
                range = light->getFalloffEnd() / scale;
                scene.DestroyLight(light);
                break;
            }
        }
        // Approximate the white diffuser and the broad downward lobe of the metal shade.
        add(center, tint * 0.4f + Vector3f(0.6f, 0.6f, 0.6f), strength * 0.75f, range, 1.2f);
    }
    else if (name == "Paris_CeilingFan" && height > 0.2f * scale) // exclude the blades
    {
        center.y -= height * 0.47f;
        add(center, {1, 0.71f, 0.3f}, 0.6f, 4.0f);
    }
    else if (bar)
    {
        center.y -= height * 0.36f;
        add(center, {1, 0.96f, 0.9f}, 5.2f, 3.2f);
    }
    else if (name == "Lightbulb")
    {
        const auto& c = entry.material->GetEmissiveFactor();
        add(center, Vector3f(c.x, c.y, c.z) / std::max({c.x, c.y, c.z, 1e-6f}), 3.5f, 1.25f, 2.0f);
    }
    else if (name == "Paris_Wall_Bulb_Light")
        add(center, {1, 0.94f, 0.83f}, 1.2f, 2.35f);
}

void AddNodes(SceneNode& parent, const json& data, const std::vector<SceneMesh>& meshes,
              size_t& nodeCount, size_t& triangleCount, bool night, float lightScale = 1.0f)
{
    // 夜景中央双开门玻璃保持暗色，复用场景中已有的暗绿色门材质，与两侧明亮橱窗区分。
    MaterialPtr doorGlass;
    if (night)
        for (const auto& candidate : meshes)
            if (candidate.material->GetName() == "MASTER_Doors")
            {
                doorGlass = candidate.material;
                break;
            }
    auto* node = parent.CreateChildSceneNode(data.at("name").get<std::string>());
    auto matrix = data.at("localMatrix").get<std::array<float, 16>>();
    node->SetLocalTransformMatrix(Matrix4x4f(matrix.data()));
    if (data.at("name") == "BistroInterior")
        lightScale = matrix[0] / 0.01f; // standalone Wine has an extra scale on the interior
    ++nodeCount;
    const auto& references = data.at("meshes");
    for (const auto& id : references)
    {
        const auto index = id.get<size_t>();
        const auto& entry = meshes.at(index);
        // SceneNode accepts one MeshRenderer. Add an attachment only for multi-mesh nodes.
        auto* attachment = references.size() == 1 ? node
            : node->CreateChildSceneNode("Mesh " + std::to_string(index));
        auto* renderer = attachment->AddComponent<MeshRenderer>();
        renderer->SetSharedMesh(entry.mesh);
        MaterialPtr material = entry.material;
        if (doorGlass && entry.material->GetName() == "MASTER_Glass_Exterior")
        {
            std::vector<Vector3f> points;
            points.reserve(entry.mesh->GetVertexCount());
            for (auto it = entry.mesh->GetPositionBegin(); it != entry.mesh->GetPositionEnd(); ++it)
                points.push_back(node->GetWorldTransform() * *it);
            const auto center = AxisAlignedBoxf::FromPositions(points).center;
            if (std::abs(center.x + 1.26f) < 0.8f && std::abs(center.y - 3.13f) < 0.8f &&
                std::abs(center.z + 1.53f) < 0.8f)
                material = doorGlass;
        }
        renderer->AddMaterial(material);
        AddFixtureLights(entry, node->GetWorldTransform(), lightScale, night);
        // 街道/路面是纯接收面，不参与投射阴影，避免大面积地面自阴影和阴影贴图浪费。
        const bool groundReceiver = data.at("name").get<std::string>().find("Paris_Street_") != std::string::npos;
        renderer->SetCastShadow(!groundReceiver);
        triangleCount += entry.mesh->GetIndices().size() / 3;
    }
    for (const auto& child : data.at("children"))
        AddNodes(*node, child, meshes, nodeCount, triangleCount, night, lightScale);
}

MeshPtr LoadMesh(const fs::path& path)
{
    const auto bytes = baselib::FileUtil::ReadBinaryFile(path.string());
    AssetManager::AssetFileHeader header;
    if (bytes.size() < sizeof(header))
        throw std::runtime_error("Missing or incomplete mesh asset " + path.string());
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (!header.IsValid() || header.GetAssetType() != AssetManager::AssetType::Mesh ||
        header.dataOffset < sizeof(header) || header.dataOffset > bytes.size() ||
        header.dataSize > bytes.size() - header.dataOffset || header.dataSize > UINT32_MAX)
        throw std::runtime_error("Invalid mesh asset " + path.string());
    auto mesh = std::make_shared<Mesh>();
    if (!AssetManager::MeshMessageUtil::DecodeMeshMessage(bytes.data() + header.dataOffset,
                                                        static_cast<uint32_t>(header.dataSize), mesh.get()))
        throw std::runtime_error("Cannot decode mesh asset " + path.string());
    mesh->SetUpBuffer();
    return mesh;
}

RCTexture2DPtr CreateSolidTexture(uint32_t rgba)
{
    auto texture = GetRenderDevice()->CreateTexture2D(kTexFormatRGBA8, TextureUsage::TextureUsageShaderRead, 1, 1, 1);
    const uint8_t color[] = {uint8_t(rgba >> 24), uint8_t(rgba >> 16), uint8_t(rgba >> 8), uint8_t(rgba)};
    texture->ReplaceRegion(Rect2D(0, 0, 1, 1), 0, color, sizeof(color));
    return texture;
}

RCTextureCubePtr CreateSolidCube(uint8_t r, uint8_t g, uint8_t b)
{
    auto cube = GetRenderDevice()->CreateTextureCube(kTexFormatRGBA8, TextureUsage::TextureUsageShaderRead, 1, 1, 1);
    if (!cube)
        return nullptr;
    const uint8_t pixel[] = {r, g, b, 255};
    const Rect2D region(0, 0, 1, 1);
    for (uint32_t face = 0; face < 6; ++face)
        cube->ReplaceRegion(region, 0, face, pixel, sizeof(pixel), sizeof(pixel));
    return cube;
}

class BistroDemo : public GNXEngine::AppFrameWork
{
public:
    BistroDemo(std::vector<SceneEntry> scenes, fs::path assets, std::optional<View> view, bool playCamera)
        : AppFrameWork(GNXEngine::WindowProps("GNXEngine_Bistro", 1280, 720)),
          mScenes(std::move(scenes)), mAssets(std::move(assets)), mView(view), mPlayCamera(playCamera)
    {
    }

    void Initlize() override
    {
        auto* scene = SceneManager::GetInstance();
        scene->CreateCamera("MainCamera");
        auto loadEnv = [&](const char* name)
        {
            return ImageTextureUtil::LoadTextureAssetCube((mAssets / name).string());
        };
        mDaySky = loadEnv("sky.texture");
        mDayIrradiance = loadEnv("env_irradiance.texture");
        mDayPrefilter = loadEnv("env_prefilter.texture");
        mNightSky = CreateSolidCube(23, 15, 12);
        mBRDF = LoadTexture("env_brdfLUT.texture");
        if (!mDaySky || !mDayIrradiance || !mDayPrefilter || !mNightSky || !mBRDF)
        {
            LOG_ERROR("Bistro environment assets are missing. Run bistro --bake <Bistro directory>.");
            GNXEngine::GetRenderWindow()->RequestClose();
            return;
        }
        scene->SetSSREnabled(true);
        scene->SetFXAAEnabled(true);

        if (!LoadScene(mScenes[0]))
        {
            GNXEngine::GetRenderWindow()->RequestClose();
            return;
        }

        SetImGuiEnabled(true);
        mReady = true;
    }

    // 加载并切换到指定场景：清空当前场景，重新解析相机动画 / 灯光 / 网格 / 节点。
    bool LoadScene(const SceneEntry& entry)
    {
        const fs::path& model = entry.path;
        const bool night = entry.night;
        auto* scene = SceneManager::GetInstance();
        mAtmosphere = nullptr;
        scene->ClearScene();

        // 夜景使用低亮度暖色环境光，补充街巷和立面的暗部。
        if (night)
        {
            scene->GetSkyBox()->AttachSkyBoxObject(SkyBox::createFromTexture(GetRenderDevice(), mNightSky));
            scene->SetIBLTextures(mNightSky, mNightSky, mBRDF);
        }
        else
        {
            scene->GetSkyBox()->AttachSkyBoxObject(SkyBox::createFromTexture(GetRenderDevice(), mDaySky));
            scene->SetIBLTextures(mDayIrradiance, mDayPrefilter, mBRDF);
        }
        scene->SetSSREnabled(true);

        const json source = LoadBistroScene(model);

        mCameraFrames.clear();
        mCameraDuration = 0.0;
        mCameraTime = 0.0;
        mFovY = 55.0f;
        mLastFrame = 0; // 场景加载耗时不计入下一段相机动画，保留开场的餐桌镜头。

        View view{Vector3f(0, 2, 8), Vector3f(0, 1.5f, 0)};
        Vector3f up(0, 1, 0);
        const auto& cameras = source.at("cameras");
        if (mPlayCamera && !mView && entry.nightCameraTour)
        {
            BuildNightCameraTour(mCameraFrames);
            mCameraDuration = kNightCameraDuration;
            mFovY = kNightFovY;
            scene->DestroyCameraController();
            LOG_INFO("Bistro night camera tour: %.1f seconds", mCameraDuration);
        }
        else if (mPlayCamera && !mView && !cameras.empty())
        {
            const auto& cameraAsset = cameras.front();
            if (cameraAsset.contains("motion"))
            {
                const auto& motion = cameraAsset.at("motion");
                mCameraDuration = motion.at("duration");
                for (const auto& frame : motion.at("frames"))
                    mCameraFrames.push_back({ReadVector(frame.at("eye")), ReadVector(frame.at("direction")),
                                             ReadVector(frame.at("up"))});
                if (mCameraDuration <= 0 || mCameraFrames.size() < 2)
                {
                    LOG_ERROR("Invalid baked camera motion: %s", model.string().c_str());
                    return false;
                }
                scene->DestroyCameraController();
                LOG_INFO("Bistro camera animation %s: %.3f source seconds, %.3f playback seconds",
                         motion.at("name").get<std::string>().c_str(), mCameraDuration,
                         mCameraDuration / kCameraPlaybackSpeed);
            }
        }
        if (mView)
        {
            view = *mView;
        }
        else if (mCameraFrames.empty() && source.at("name") == "BistroExterior")
        {
            view = View{Vector3f(-10.9f, 2.9f, 5.2f), Vector3f(-7.0f, 3.2f, 0.1f)};
        }
        else if (!entry.nightCameraTour && !cameras.empty())
        {
            const auto& imported = cameras.front();
            view.eye = ReadVector(imported.at("eye"));
            view.target = view.eye + ReadVector(imported.at("direction")).Normalize() * 10.0f;
            up = ReadVector(imported.at("up")).Normalize();
            const float importedAspect = imported.at("aspect");
            const float aspect = importedAspect > 0 ? importedAspect : 16.0f / 9.0f;
            const float horizontalFov = imported.at("horizontalFov");
            if (horizontalFov > 0.2f && horizontalFov < 3.0f)
            {
                const float verticalFov = 2.0f * std::atan(std::tan(horizontalFov * 0.5f) / aspect);
                mFovY = std::clamp(verticalFov * (180.0f / 3.14159265f), 38.0f, 75.0f);
            }
        }

        auto camera = scene->GetCamera("MainCamera");
        if (!camera)
            return false;

        if (mCameraFrames.empty())
        {
            camera->LookAt(view.eye, view.target, up);
            LOG_INFO("Bistro view: eye %f %f %f target %f %f %f, FOV %f",
                     view.eye.x, view.eye.y, view.eye.z, view.target.x, view.target.y, view.target.z, mFovY);
        }
        else
        {
            ApplyCameraMotion(*camera, 0);
        }

        // 切换场景后按当前视口重新应用 FOV（不同场景的 horizontalFov 可能不同）。
        const Vector2i viewSize = camera->GetViewSize();
        if (viewSize.x > 0 && viewSize.y > 0)
            camera->SetLens(mFovY, viewSize.x, viewSize.y, 0.1f, 500.0f);

        CreateLights(*scene, source.at("lights"), night);
        if (!night && source.at("name") == "BistroExterior")
            CreateDayAtmosphere(*scene);

        const auto materials = LoadMaterials(source.at("materials"), night);
        std::vector<SceneMesh> meshes;
        for (const auto& entryMesh : source.at("meshes"))
        {
            meshes.push_back({LoadMesh(model.parent_path() / entryMesh.at("asset").get<std::string>()),
                              materials.at(entryMesh.at("material").get<size_t>())});
        }
        size_t nodeCount = 0;
        size_t triangleCount = 0;
        AddNodes(*scene->GetRootNode(), source.at("root"), meshes, nodeCount, triangleCount, night);
        if (night)
        {
            const auto& lights = scene->GetAllLights();
            const auto count = std::count_if(lights.begin(), lights.end(), [](const Light* light) {
                return light->getLightType() == Light::SpotLight && light->getCastShadow();
            });
            LOG_INFO("Bistro night shadow spotlights: %zu", static_cast<size_t>(count));
        }
        LOG_INFO("Bistro lights: %zu total including fixtures", scene->GetAllLights().size());
        LOG_INFO("Bistro loaded %zu FBX nodes, %zu engine mesh assets and %zu placed triangles",
                 nodeCount, meshes.size(), triangleCount);
        LOG_INFO("Bistro scene ready: %s (%s)", model.string().c_str(), night ? "night" : "day");
        return true;
    }

    void Resize(uint32_t width, uint32_t height) override
    {
        AppFrameWork::Resize(width, height);
        SetVSync(true);
        if (width && height)
            SceneManager::GetInstance()->GetCamera("MainCamera")->SetLens(mFovY, width, height, 0.1f, 500.0f);
    }

    void RenderFrame() override
    {
        if (!mReady)
            return;
        const uint64_t now = baselib::GetTickNanoSeconds();
        const double delta = mLastFrame ? static_cast<double>(now - mLastFrame) * 1e-9 : 0.0;
        mLastFrame = now;
        auto* scene = SceneManager::GetInstance();
        if (!mCameraFrames.empty() && mCameraTime < mCameraDuration)
        {
            mCameraTime = std::min(mCameraTime + delta * kCameraPlaybackSpeed, mCameraDuration);
            ApplyCameraMotion(*scene->GetCamera("MainCamera"), mCameraTime);
            if (mCameraTime == mCameraDuration)
            {
                LOG_INFO("Bistro camera animation finished");
                // 当前场景浏览完，自动切换到队列中的下一个场景继续浏览。
                if (mSceneIndex + 1 < mScenes.size())
                {
                    ++mSceneIndex;
                    LOG_INFO("Bistro switching to scene %zu/%zu: %s", mSceneIndex + 1,
                             mScenes.size(), mScenes[mSceneIndex].path.string().c_str());
                    LoadScene(mScenes[mSceneIndex]);
                }
            }
        }
        scene->Update(static_cast<float>(delta));
        if (GetImGui())
        {
            ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
            ImGui::SetNextWindowBgAlpha(0.80f);
            constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                ImGuiWindowFlags_NoInputs;
            if (ImGui::Begin("Bistro performance", nullptr, flags))
            {
                const float fps = ImGui::GetIO().Framerate;
                ImGui::Text("RHI  %s", GetBackendName(GetRenderDevice()->GetRenderDeviceType()));
                if (fps > 0.0f)
                    ImGui::Text("%.1f FPS  |  %.2f ms", fps, 1000.0f / fps);
                else
                    ImGui::TextUnformatted("FPS --  |  -- ms");
                if (mAtmosphere)
                    ImGui::Text("Sky atmosphere: %s (F3)",
                                mAtmosphere->IsEnabled() ? "on" : "off");
            }
            ImGui::End();
            ImGui::Render();
        }
        scene->Render(nullptr);
    }

    bool Ready() const { return mReady; }

    void OnEvent(GNXEngine::Event& event) override
    {
        GNXEngine::EventDispatcher dispatcher(event);
        dispatcher.Dispatch<GNXEngine::KeyPressedEvent>([this](GNXEngine::KeyPressedEvent& key)
        {
            if (key.GetKeyCode() == GNXEngine::F2)
            {
                if (!key.IsRepeat())
                {
                    auto* scene = SceneManager::GetInstance();
                    const bool enabled = !scene->IsFXAAEnabled();
                    scene->SetFXAAEnabled(enabled);
                    LOG_INFO("Bistro FXAA: %s", enabled ? "on" : "off");
                }
                return true;
            }
            if (key.GetKeyCode() == GNXEngine::F3 && mAtmosphere)
            {
                if (!key.IsRepeat())
                {
                    const bool enabled = !mAtmosphere->IsEnabled();
                    mAtmosphere->SetEnabled(enabled);
                    LOG_INFO("Bistro sky atmosphere: %s", enabled ? "on" : "off");
                }
                return true;
            }
            return false;
        });
        if (!event.handled)
            AppFrameWork::OnEvent(event);
    }

private:
    static float ReadAtmosphereOverride(const char* name, float fallback)
    {
        const char* value = std::getenv(name);
        if (!value)
            return fallback;

        char* end = nullptr;
        const float parsed = std::strtof(value, &end);
        if (end != value && *end == '\0' && std::isfinite(parsed) && parsed >= 0.0f)
            return parsed;

        LOG_WARN("Bistro atmosphere: invalid %s, using %.2f", name, fallback);
        return fallback;
    }

    void CreateDayAtmosphere(SceneManager& scene)
    {
        auto params = AtmosphereModel::CreateEarthParameters();
        params.rayleigh_scattering *= 0.9f;
        // Concentrate aerosols near street level to bring out the distant facades.
        params.mie_density.layers[1].exp_scale = -1.0f / 600.0f;
        const float aerosolScale = ReadAtmosphereOverride("BISTRO_ATMOS_AEROSOL", 8.0f);
        params.mie_scattering *= aerosolScale;
        params.mie_extinction = params.mie_scattering / 0.94f;
        params.ground_albedo = Vector3f(0.25f, 0.24f, 0.22f);

        const double altitudeM = ReadAtmosphereOverride("BISTRO_ATMOS_ALTITUDE", 35.0f);
        const float exposure = ReadAtmosphereOverride("BISTRO_ATMOS_EXPOSURE", 8.5f);

        auto* node = scene.GetRootNode()->CreateChildSceneNode("Bistro Day Atmosphere");
        auto* atmosphere = node->AddComponent<AtmosphereComponent>();
        atmosphere->SetAlgorithm(AtmosphereAlgorithm::SkyAtmosphere);
        atmosphere->SetReplacesSkyBox(true);
        atmosphere->SetPlanetCenter(Vector3d(0.0, -(params.bottom_radius + altitudeM), 0.0));
        atmosphere->SetAerialRangeKm(6.0f);
        atmosphere->SetExposure(exposure);
        atmosphere->SetWhitePoint(Vector3f(0.79f, 1.10f, 0.94f));
        LOG_INFO("Bistro atmosphere: altitude %.0f m, aerosol %.1f, exposure %.1f",
                 altitudeM, aerosolScale, exposure);
        if (atmosphere->Initialize(params))
        {
            mAtmosphere = atmosphere;
        }
        else
        {
            LOG_WARN("Bistro sky atmosphere initialization failed, using the baked sky");
        }
    }

    void ApplyCameraMotion(Camera& camera, double time) const
    {
        const double frame = std::clamp(time / mCameraDuration, 0.0, 1.0) * (mCameraFrames.size() - 1);
        const auto left = static_cast<size_t>(frame);
        const auto right = std::min(left + 1, mCameraFrames.size() - 1);
        const float weight = static_cast<float>(frame - left);
        const auto interpolate = [weight](const Vector3f& a, const Vector3f& b)
        {
            return a + (b - a) * weight;
        };
        const auto& a = mCameraFrames[left];
        const auto& b = mCameraFrames[right];
        const auto eye = interpolate(a.eye, b.eye);
        const auto direction = interpolate(a.direction, b.direction).Normalize();
        const auto up = interpolate(a.up, b.up).Normalize();
        camera.LookAt(eye, eye + direction, up);
    }

    // 夜景每秒一个机位，位置和注视点分别用 Catmull-Rom 插值。
    void BuildNightCameraTour(std::vector<CameraFrame>& frames) const
    {
        const std::array<View, 16> keys = {{
            // 0–4 秒：从彩灯街巷俯看左侧店招、橱窗和桌椅。
            {{-4.6f, 5.4f, -19.4f}, {-4.1f, 3.1f, -6.2f}},
            {{-6.2f, 4.9f, -17.0f}, {-2.3f, 2.9f, -6.4f}},
            {{-8.6f, 3.9f, -13.3f}, {-2.5f, 2.8f, -6.5f}},
            {{-10.6f, 3.0f, -9.4f}, {-2.3f, 2.7f, -5.2f}},
            {{-11.7f, 2.2f, -5.7f}, {-3.4f, 2.2f, -3.6f}},
            // 5–8 秒：压低机位掠过正门和 Vespa。
            {{-12.0f, 1.6f, -2.6f}, {-5.4f, 1.9f, -1.6f}},
            {{-11.7f, 1.4f, 0.0f}, {-5.8f, 1.75f, -0.3f}},
            {{-11.4f, 1.7f, 2.4f}, {-5.5f, 1.8f, 0.3f}},
            {{-10.5f, 2.2f, 5.1f}, {-2.6f, 2.45f, 1.1f}},
            // 9–11 秒：沿右侧花栏看向拱廊。
            {{-9.1f, 2.6f, 8.2f}, {2.3f, 2.8f, 3.95f}},
            {{-7.9f, 2.9f, 11.2f}, {5.8f, 2.9f, 6.9f}},
            {{-8.3f, 4.1f, 12.9f}, {4.5f, 3.3f, 7.0f}},
            // 12–15 秒：升高绕回街角全景。
            {{-10.6f, 5.9f, 11.8f}, {0.4f, 3.9f, 4.2f}},
            {{-13.2f, 5.8f, 8.5f}, {-2.8f, 3.5f, 1.4f}},
            {{-14.7f, 4.0f, 4.7f}, {-3.9f, 2.7f, -0.3f}},
            {{-15.0f, 3.0f, 2.8f}, {-4.0f, 2.2f, -0.8f}},
        }};
        const auto spline = [](const Vector3f& p0, const Vector3f& p1, const Vector3f& p2,
                               const Vector3f& p3, float t)
        {
            const float t2 = t * t;
            const float t3 = t2 * t;
            return 0.5f * (2.0f * p1 + (-p0 + p2) * t +
                           (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
                           (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
        };
        constexpr size_t kSampleCount = 601;
        frames.reserve(kSampleCount);
        for (size_t i = 0; i < kSampleCount; ++i)
        {
            const float u = static_cast<float>(i) / (kSampleCount - 1);
            const float scaled = u * (keys.size() - 1);
            const size_t segment = std::min(static_cast<size_t>(scaled), keys.size() - 2);
            const float t = scaled - segment;
            const View& p1 = keys[segment];
            const View& p2 = keys[segment + 1];
            // 镜像首尾控制点，使位置和注视点的起止速度都为零。
            const View& p0 = segment > 0 ? keys[segment - 1] : p2;
            const View& p3 = segment + 2 < keys.size() ? keys[segment + 2] : p1;
            const Vector3f eye = spline(p0.eye, p1.eye, p2.eye, p3.eye, t);
            const Vector3f target = spline(p0.target, p1.target, p2.target, p3.target, t);
            frames.push_back({eye, (target - eye).Normalize(), Vector3f(0, 1, 0)});
        }
    }

    void CreateLights(SceneManager& scene, const json& lights, bool night)
    {
        // 从 FBX 二次衰减系数推导线性衰减终点：距离 falloffEnd 处物理衰减
        // 1/(q*d^2) 降到约 1%（q 为二次衰减系数，Bistro 点光 q=2 → falloffEnd≈7）。
        const auto deriveFalloffEnd = [](const json& light)
        {
            float quadratic = 2.0f;
            if (light.contains("attenuation") && light.at("attenuation").is_array() &&
                light.at("attenuation").size() > 2)
                quadratic = light.at("attenuation")[2].get<float>();
            constexpr float kMinAttenuation = 0.01f;
            return quadratic > 0.0f ? std::sqrt(1.0f / (quadratic * kMinAttenuation)) : 20.0f;
        };

        // 从外锥角推导聚光指数：锥角边缘 spotDot=cos(outer) 处衰减到约 1%。
        const auto deriveSpotPower = [](const json& light)
        {
            float outer = 1.0f;
            if (light.contains("cone") && light.at("cone").is_array() && light.at("cone").size() > 1)
                outer = light.at("cone")[1].get<float>();
            const float cosOuter = std::max(std::cos(outer), 1e-3f);
            return std::log(0.01f) / std::log(std::max(cosOuter, 1e-3f));
        };

        LOG_INFO("Bistro creating %zu lights", lights.size());
        for (size_t i = 0; i < lights.size(); ++i)
        {
            const auto& light = lights.at(i);
            const std::string type = light.at("type").get<std::string>();
            if (night && type == "directional")
                continue; // 夜景按 ORCA Night 方案移除太阳直射光
            const Vector3f radiance = ReadVector(light.at("color"));
            const float maxComponent = std::max({radiance.x, radiance.y, radiance.z, 1e-6f});
            const Vector3f color = radiance / maxComponent;
            const float strengthValue = maxComponent * kLightExposure;
            const Vector3f strength(strengthValue, strengthValue, strengthValue);

            if (type == "directional")
            {
                auto* sun = static_cast<DirectionLight*>(
                    scene.CreateLight("Sun " + std::to_string(i), Light::DirectionLight));
                sun->setDirection(-ReadVector(light.at("direction")).Normalize());
                sun->setColor(color);
                sun->setStrength(strength);
                sun->setCastShadow(true);
            }
            else if (type == "point")
            {
                auto* point = static_cast<PointLight*>(
                    scene.CreateLight("Bistro light " + std::to_string(i), Light::PointLight));
                point->setPosition(ReadVector(light.at("position")));
                point->setColor(color);
                point->setStrength(strength);
                point->setFalloffStart(0.0f);
                point->setFalloffEnd(deriveFalloffEnd(light));
            }
            else if (type == "spot")
            {
                auto* spot = static_cast<SpotLight*>(
                    scene.CreateLight("Bistro light " + std::to_string(i), Light::SpotLight));
                spot->setPosition(ReadVector(light.at("position")));
                // SpotLight.mDirection 存前向（出射）方向；direction 字段即 FBX 的 travel 方向。
                spot->setDirection(ReadVector(light.at("direction")).Normalize());
                spot->setColor(color);
                spot->setStrength(strength);
                spot->setFalloffStart(0.0f);
                spot->setFalloffEnd(deriveFalloffEnd(light));
                spot->setSpotPower(deriveSpotPower(light));
            }
        }
    }

    RCTexture2DPtr LoadTexture(const fs::path& relative)
    {
        const auto key = relative.generic_string();
        auto [it, inserted] = mTextures.try_emplace(key);
        if (inserted)
            it->second = ImageTextureUtil::LoadTextureAsset2D((mAssets / relative).string());
        return it->second;
    }

    std::vector<MaterialPtr> LoadMaterials(const json& source, bool night)
    {
        const auto white = ImageTextureUtil::CreateAOTexture();
        // 无贴图材质作为不透明或半透明介质的 fallback：alpha 必须为 1，
        // 否则 WBOIT 会按 baseColor.a 把材质整体 discard。
        const auto opaqueWhite = CreateSolidTexture(0xffffffffu);
        const std::array<RCTexture2DPtr, 4> fallback = {
            opaqueWhite, ImageTextureUtil::CreateNormalTexture(),
            ImageTextureUtil::CreateMetalRoughTexture(), CreateSolidTexture(0x000000ff)};
        const std::array<const char*, 4> slots = {
            "diffuseTexture", "normalTexture", "roughnessTexture", "emissiveTexture"};
        SamplerDesc sampler(MAG_LINEAR, MIN_LINEAR, REPEAT, REPEAT);
        // SamplerDesc 默认 maxLod=0 会把采样钳制在 mip 0，这里放开到完整 mip 链。
        sampler.maxLod = 16;
        std::vector<MaterialPtr> materials;
        const auto buildMaterial = [&](const json& imported) {
            auto material = std::make_shared<Material>();
            material->SetName(imported.at("name").get<std::string>());
            const bool transparent = imported.value("alphaMode", std::string()) == "BLEND";
            if (transparent)
            {
                material->SetAlphaMode(Material::AlphaMode::Blend);
                material->SetOpacity(imported.value("opacity", 1.0f));
                if (imported.contains("transmission"))
                {
                    const auto& medium = imported.at("transmission");
                    material->SetTransmission({medium.at("ior").get<float>(), ReadVector(medium.at("absorption")),
                                               medium.value("sheetThickness", 0.0f),
                                               medium.value("refractionDistance", 0.0f)});
                }
                // FBX 使用 specular 工作流，半透明介质按电介质处理。
                material->SetMetallicFactor(imported.value("metallic", 0.0f));
                if (imported.contains("roughness"))
                    material->SetRoughnessFactor(imported.at("roughness").get<float>());
                if (imported.contains("baseColor"))
                {
                    const auto color = imported.at("baseColor").get<std::array<float, 3>>();
                    material->SetBaseColorFactor(Vector4f(color[0], color[1], color[2], 1.0f));
                }
            }
            const auto textures = imported.at("textures").get<std::array<std::string, 4>>();
            const auto& materialName = imported.at("name").get_ref<const std::string&>();
            // 让橱窗保留少量暖色透光，并保留直接光照下的窗格细节。
            const bool windowGlow = night && materialName == "MASTER_Glass_Exterior";
            if (windowGlow)
            {
                material->SetEmissiveFactor({0.025f, 0.006f, 0.002f});
            }
            else if (night && materialName == "Emissive_StreetLight")
            {
                // 用发光贴图的通道倍率将灯芯调至近白，灯具仍投出暖光。
                material->SetEmissiveFactor({4.7f, 16.0f, 61.0f});
            }
            else if (imported.contains("emissiveColor"))
            {
                // Wine's script scales scene-linear emission before the same exposure as lights.
                // Other ORCA maps already carry their display tint (neutral FBX multiplier 0.5).
                const float gain = imported.contains("emissiveFactor")
                    ? imported.at("emissiveFactor").get<float>() * kLightExposure
                    : (textures[3].empty() ? 1.0f : 2.0f);
                material->SetEmissiveFactor(ReadVector(imported.at("emissiveColor")) *
                                            gain * (night ? kNightEmissiveGain : 1.0f));
            }
            for (size_t slot = 0; slot < slots.size(); ++slot)
            {
                auto texture = textures[slot].empty() ? nullptr : LoadTexture(textures[slot]);
                if (slot == 3 && textures[slot].empty() && (imported.contains("emissiveColor") || windowGlow))
                    texture = opaqueWhite;
                if (!transparent && slot == 0 && texture && texture->GetTextureFormat() == kTexFormatDXT5_SRGB)
                    material->SetValue("alphaMask", 1.0f);
                material->SetTexture(slots[slot], texture ? texture : fallback[slot], sampler);
            }
            // Bistro's packed specular maps store zero in R (no occlusion).
            // The deferred AO slot expects one where environment light is unobstructed.
            material->SetTexture("ambientTexture", white, sampler);
            return material;
        };
        for (const auto& imported : source)
            materials.push_back(buildMaterial(imported));
        LOG_INFO("Bistro materials: %zu, texture assets requested: %zu", materials.size(), mTextures.size());
        return materials;
    }

    std::vector<SceneEntry> mScenes; // 场景队列（按顺序依次浏览）
    size_t mSceneIndex = 0;          // 当前场景索引
    RCTextureCubePtr mDaySky;
    RCTextureCubePtr mDayIrradiance;
    RCTextureCubePtr mDayPrefilter;
    RCTextureCubePtr mNightSky;
    RCTexture2DPtr mBRDF;
    fs::path mAssets;
    std::optional<View> mView;
    bool mPlayCamera;
    std::vector<CameraFrame> mCameraFrames;
    double mCameraDuration = 0.0;
    double mCameraTime = 0.0;
    std::unordered_map<std::string, RCTexture2DPtr> mTextures;
    AtmosphereComponent* mAtmosphere = nullptr;
    uint64_t mLastFrame = 0;
    float mFovY = 55.0f;
    bool mReady = false;
};
}

int main(int argc, char** argv)
{
    const fs::path assets = fs::path(GetProjectAssetDir()) / "bistro";
    try
    {
        if (argc >= 2 && std::string_view(argv[1]) == "--bake")
        {
            if (argc != 3 || !BakeBistroAssets(argv[2], assets))
                return 1;
            for (const auto* name : {"BistroExterior.fbx", "BistroInterior.fbx", "BistroInterior_Wine.fbx"})
                if (!BakeBistroScene(fs::path(argv[2]) / name, assets / "Scenes"))
                    return 1;
            return 0;
        }
        const bool playCamera = argc < 2 || std::string_view(argv[1]) != "--static";
        const int sceneArg = playCamera ? 1 : 2;
        const int arguments = argc - sceneArg;
        if (arguments != 0 && arguments != 1 && arguments != 7)
        {
            std::cerr << "Usage: bistro --bake <Bistro directory> | "
                         "bistro [--static] [scene name or scene.json [eyeX eyeY eyeZ targetX targetY targetZ]]\n";
            return 1;
        }
        std::optional<View> view;
        if (arguments == 7)
        {
            const auto* args = argv + sceneArg + 1;
            view = View{Vector3f(std::stof(args[0]), std::stof(args[1]), std::stof(args[2])),
                        Vector3f(std::stof(args[3]), std::stof(args[4]), std::stof(args[5]))};
        }
        // 将场景名/路径解析为烘焙后的 .scene.json 路径；BistroExteriorNight
        // 复用同一份室外几何，仅切换夜景打光和夜景相机动画。
        const auto makeEntry = [&](const fs::path& name) -> SceneEntry
        {
            const bool night = name.stem() == "BistroExteriorNight";
            fs::path scene = night ? fs::path("BistroExterior") : name;
            if (fs::is_directory(scene))
                scene = "BistroExterior";
            if (scene.extension() != ".json")
                scene = assets / "Scenes" / (scene.stem().string() + ".scene.json");
            return {scene, night, night && playCamera && !view};
        };

        std::vector<SceneEntry> scenes;
        if (arguments > 0)
        {
            // 命令行指定场景：只浏览该场景
            scenes.push_back(makeEntry(fs::path(argv[sceneArg])));
        }
        else
        {
            // 默认：先按夜景相机动画浏览室外夜景，再运行原有的室外→室内相机流程。
            scenes.push_back(makeEntry("BistroExteriorNight"));
            scenes.push_back(makeEntry("BistroExterior"));
            scenes.push_back(makeEntry("BistroInterior"));
        }
        for (const auto& scene : scenes)
        {
            if (!fs::is_regular_file(scene.path))
            {
                std::cerr << "Baked Bistro scene not found: " << scene.path
                          << ". Run bistro --bake <Bistro directory>.\n";
                return 1;
            }
        }
        BistroDemo demo(std::move(scenes), assets, view, playCamera);
        demo.RunLoop();
        return demo.Ready() ? 0 : 1;
    }
    catch (const std::exception& error)
    {
        std::cerr << "Bistro: " << error.what() << '\n';
        return 1;
    }
}
