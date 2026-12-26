#include "BistroScene.h"
#include "Runtime/AssetManager/include/AssetContainerWriter.h"
#include "Runtime/AssetManager/include/MeshMessageUtil.h"
#include "Runtime/RenderSystem/include/mesh/Mesh.h"
#include <assimp/Importer.hpp>
#include <assimp/config.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unordered_set>
#include <unordered_map>

namespace fs = std::filesystem;
using namespace mathutil;
using namespace RenderSystem;
using namespace RenderCore;
using nlohmann::json;

namespace
{
Vector3f ToVector(const aiVector3D& v)
{
    return Vector3f(v.x, v.y, v.z);
}

struct TextureBinding
{
    std::array<aiTextureType, 3> types;
};

constexpr TextureBinding kBindings[] = {
    {{aiTextureType_BASE_COLOR, aiTextureType_DIFFUSE, aiTextureType_NONE}},
    {{aiTextureType_NORMALS, aiTextureType_NORMAL_CAMERA, aiTextureType_HEIGHT}},
    {{aiTextureType_SPECULAR, aiTextureType_DIFFUSE_ROUGHNESS, aiTextureType_METALNESS}},
    {{aiTextureType_EMISSIVE, aiTextureType_EMISSION_COLOR, aiTextureType_NONE}},
};

MeshPtr BuildMesh(const aiMesh& part)
{
    const uint32_t vertexCount = part.mNumVertices;
    auto mesh = std::make_shared<Mesh>();
    auto& data = mesh->GetVertexData();
    auto* channels = data.GetChannels();
    uint32_t offset = 0;
    const auto addChannel = [&](ShaderChannel channel, VertexFormat format, uint32_t stride)
    {
        channels[channel].offset = offset;
        channels[channel].format = format;
        channels[channel].stride = stride;
        offset += vertexCount * stride;
    };
    addChannel(kShaderChannelPosition, VertexFormatFloat3, sizeof(Vector3f));
    addChannel(kShaderChannelNormal, VertexFormatFloat3, sizeof(Vector3f));
    addChannel(kShaderChannelTangent, VertexFormatFloat4, sizeof(Vector4f));
    addChannel(kShaderChannelTexCoord0, VertexFormatFloat2, sizeof(Vector2f));
    data.Resize(vertexCount, offset / vertexCount);

    auto position = mesh->GetPositionBegin();
    auto normal = mesh->GetNormalBegin<Vector3f>();
    auto tangent = mesh->GetTangentBegin<Vector4f>();
    auto uv = mesh->GetUvBegin();
    std::vector<uint32_t> indices;
    indices.reserve(size_t(part.mNumFaces) * 3);
    for (unsigned int vertex = 0; vertex < part.mNumVertices; ++vertex)
    {
        const auto n = part.HasNormals() ? part.mNormals[vertex] : aiVector3D(0, 1, 0);
        const auto t = part.HasTangentsAndBitangents() ? part.mTangents[vertex]
            : (std::abs(n.y) < 0.99f ? aiVector3D(0, 1, 0) : aiVector3D(1, 0, 0)) ^ n;
        const float handedness = part.HasTangentsAndBitangents() &&
            ((n ^ t) * part.mBitangents[vertex] < 0.0f) ? -1.0f : 1.0f;
        const auto texcoord = part.HasTextureCoords(0) ? part.mTextureCoords[0][vertex] : aiVector3D();
        *position = ToVector(part.mVertices[vertex]);
        *normal = ToVector(n);
        *tangent = Vector4f(t.x, t.y, t.z, handedness);
        *uv = Vector2f(texcoord.x, texcoord.y);
        ++position;
        ++normal;
        ++tangent;
        ++uv;
    }

    SubMeshInfo sub{};
    sub.vertexCount = part.mNumVertices;
    sub.topology = PrimitiveMode_TRIANGLES;
    for (unsigned int f = 0; f < part.mNumFaces; ++f)
    {
        const auto& face = part.mFaces[f];
        if (face.mNumIndices == 3)
            for (unsigned int v = 0; v < 3; ++v)
                indices.push_back(face.mIndices[v]);
    }
    sub.indexCount = static_cast<uint32_t>(indices.size());
    if (!sub.indexCount)
        return nullptr;
    mesh->AddSubMeshInfo(sub);
    mesh->SetIndices(indices.data(), indices.size());
    return mesh;
}

json Vector(const aiVector3D& v)
{
    return {v.x, v.y, v.z};
}

template <class Key, class Value, class Interpolate>
Value SampleKeys(const Key* keys, unsigned count, double tick, const Value& fallback,
                 Interpolate interpolate)
{
    if (count == 0)
        return fallback;
    const auto* right = std::upper_bound(keys, keys + count, tick,
        [](double time, const Key& key) { return time < key.mTime; });
    if (right == keys)
        return keys[0].mValue;
    if (right == keys + count)
        return (right - 1)->mValue;
    const auto& left = *(right - 1);
    const auto alpha = static_cast<ai_real>((tick - left.mTime) / (right->mTime - left.mTime));
    return interpolate(left.mValue, right->mValue, alpha);
}

aiMatrix4x4 SampleCameraNode(const aiNode& node, const aiNodeAnim& motion, double tick)
{
    aiVector3D scale, position;
    aiQuaternion rotation;
    node.mTransformation.Decompose(scale, rotation, position);
    const auto lerp = [](const aiVector3D& a, const aiVector3D& b, ai_real t) { return a + (b - a) * t; };
    position = SampleKeys(motion.mPositionKeys, motion.mNumPositionKeys, tick, position, lerp);
    scale = SampleKeys(motion.mScalingKeys, motion.mNumScalingKeys, tick, scale, lerp);
    rotation = SampleKeys(motion.mRotationKeys, motion.mNumRotationKeys, tick, rotation,
        [](const aiQuaternion& a, const aiQuaternion& b, ai_real t)
        {
            aiQuaternion result;
            aiQuaternion::Interpolate(result, a, b, t);
            return result.Normalize();
        });
    const auto basis = rotation.GetMatrix();
    return aiMatrix4x4(basis.a1 * scale.x, basis.a2 * scale.y, basis.a3 * scale.z, position.x,
                       basis.b1 * scale.x, basis.b2 * scale.y, basis.b3 * scale.z, position.y,
                       basis.c1 * scale.x, basis.c2 * scale.y, basis.c3 * scale.z, position.z,
                       0, 0, 0, 1);
}

json BakeCameraMotion(const aiScene& scene, const aiCamera& camera)
{
    std::vector<const aiNode*> chain;
    std::unordered_set<std::string> nodeNames;
    for (auto* node = scene.mRootNode->FindNode(camera.mName); node; node = node->mParent)
    {
        chain.push_back(node);
        nodeNames.emplace(node->mName.C_Str());
    }
    std::reverse(chain.begin(), chain.end());

    for (unsigned i = 0; i < scene.mNumAnimations; ++i)
    {
        const auto& animation = *scene.mAnimations[i];
        std::unordered_map<std::string, const aiNodeAnim*> channels;
        double lastTick = 0;
        for (unsigned j = 0; j < animation.mNumChannels; ++j)
        {
            const auto& channel = *animation.mChannels[j];
            if (!nodeNames.contains(channel.mNodeName.C_Str()))
                continue;
            channels.emplace(channel.mNodeName.C_Str(), &channel);
            if (channel.mNumPositionKeys)
                lastTick = std::max(lastTick, channel.mPositionKeys[channel.mNumPositionKeys - 1].mTime);
            if (channel.mNumRotationKeys)
                lastTick = std::max(lastTick, channel.mRotationKeys[channel.mNumRotationKeys - 1].mTime);
            if (channel.mNumScalingKeys)
                lastTick = std::max(lastTick, channel.mScalingKeys[channel.mNumScalingKeys - 1].mTime);
        }
        if (lastTick <= 0 || animation.mTicksPerSecond <= 0)
            continue;

        const double duration = lastTick / animation.mTicksPerSecond;
        const size_t intervals = static_cast<size_t>(std::ceil(duration * 60.0));
        json frames = json::array();
        for (size_t frame = 0; frame <= intervals; ++frame)
        {
            const double tick = lastTick * frame / intervals;
            aiMatrix4x4 world;
            for (const auto* node : chain)
            {
                const auto motion = channels.find(node->mName.C_Str());
                world *= motion == channels.end() ? node->mTransformation
                    : SampleCameraNode(*node, *motion->second, tick);
            }
            const aiMatrix3x3 basis(world);
            frames.push_back({{"eye", Vector(world * camera.mPosition)},
                              {"direction", Vector((basis * camera.mLookAt).Normalize())},
                              {"up", Vector((basis * camera.mUp).Normalize())}});
        }
        std::cout << camera.mName.C_Str() << " / " << animation.mName.C_Str()
                  << " camera track: " << duration << " seconds, " << frames.size() << " baked samples\n";
        return {{"name", animation.mName.C_Str()}, {"duration", duration}, {"frames", std::move(frames)}};
    }
    return nullptr;
}

json BakeNode(const aiNode& node, const aiMatrix4x4& parent,
              std::unordered_map<std::string, aiMatrix4x4>& transforms)
{
    const auto& local = node.mTransformation;
    const auto world = parent * local;
    transforms.emplace(node.mName.C_Str(), world);
    json matrix = json::array();
    for (unsigned row = 0; row < 4; ++row)
        for (unsigned col = 0; col < 4; ++col)
            matrix.push_back(local[row][col]);

    json result = {{"name", node.mName.C_Str()}, {"localMatrix", std::move(matrix)}};
    auto& meshes = result["meshes"] = json::array();
    for (unsigned i = 0; i < node.mNumMeshes; ++i)
        meshes.push_back(node.mMeshes[i]);
    auto& children = result["children"] = json::array();
    for (unsigned i = 0; i < node.mNumChildren; ++i)
        children.push_back(BakeNode(*node.mChildren[i], world, transforms));
    return result;
}

// BistroInterior_Wine.pyscene supplies the IOR and absorption coefficients (1/m).
// Refraction distances approximate the dimensions of the glass walls, drinks and ice
// in metres. Only the open bottle meshes also need a nominal thickness for absorption.
void ApplyWineMaterials(json& scene)
{
    if (scene.at("name") != "BistroInterior_Wine")
        return;

    struct Transmission
    {
        float ior;
        std::array<float, 3> absorption;
        float sheetThickness;
        float refractionDistance;
        float roughness;
    };
    static const std::unordered_map<std::string, Transmission> media = {
        {"TransparentGlass", {1.55f, {}, 0.0f, 0.006f, 0.0f}},
        {"TransparentGlassWine", {1.55f, {102.68063f, 168.015f, 246.80438f}, 0.008f, 0.008f, 0.0f}},
        {"Beer", {1.33f, {11.78552f, 25.45862f, 58.37241f}, 0.0f, 0.045f, 0.0f}},
        {"Water", {1.33f, {}, 0.0f, 0.045f, 0.0f}},
        {"Ice", {1.31f, {}, 0.0f, 0.014f, 0.1f}},
        {"Red_Wine", {1.33f, {117.13133f, 251.91133f, 294.33867f}, 0.0f, 0.045f, 0.0f}},
        {"White_Wine", {1.33f, {12.28758f, 16.51818f, 20.30273f}, 0.0f, 0.045f, 0.0f}},
    };
    for (auto& material : scene.at("materials"))
    {
        // v1 manifests predating emissive color kept only the texture paths.
        // The Wine FBX uses a neutral 0.5 tint on maps and a solid warm menu bulb.
        if (!material.contains("emissiveColor"))
        {
            if (material.at("name") == "Lightbulb")
                material["emissiveColor"] = {1.0f, 0.7754594f, 0.583f};
            else if (material.at("textures").at(3) != "")
                material["emissiveColor"] = {0.5f, 0.5f, 0.5f};
        }
        if (material.contains("emissiveColor") && !material.contains("emissiveFactor"))
            material["emissiveFactor"] = 1000.0f; // BistroInterior_Wine.pyscene, applied once

        if (material.contains("transmission"))
            continue;
        const auto found = media.find(material.at("name").get<std::string>());
        if (found == media.end())
            continue;

        // The FBX opacity and legacy baked baseColor approximated transmission.
        // These interfaces have full coverage and use Fresnel and absorption instead.
        const auto& medium = found->second;
        material["alphaMode"] = "BLEND";
        material["opacity"] = 1.0f;
        material.erase("baseColor");
        material["roughness"] = medium.roughness;
        material["transmission"] = {{"ior", medium.ior}, {"absorption", medium.absorption},
                                    {"sheetThickness", medium.sheetThickness},
                                    {"refractionDistance", medium.refractionDistance}};
    }
}

json BakeMaterial(const aiMaterial& material, const fs::path& assets)
{
    json textures = json::array();
    for (const auto& binding : kBindings)
    {
        std::string bakedPath;
        for (const auto type : binding.types)
        {
            aiString file;
            if (type == aiTextureType_NONE || material.GetTexture(type, 0, &file) != AI_SUCCESS)
                continue;
            std::string path = file.C_Str();
            std::replace(path.begin(), path.end(), '\\', '/');
            const auto texturesRoot = path.rfind("Textures/");
            fs::path relative = texturesRoot == std::string::npos
                ? fs::path("Textures") / fs::path(path).filename() : fs::path(path.substr(texturesRoot));
            auto extension = relative.extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            relative.replace_extension(extension == ".tga" ? ".tga.texture" : ".texture");
            if (fs::is_regular_file(assets / relative))
            {
                bakedPath = relative.generic_string();
                break;
            }
        }
        textures.push_back(bakedPath);
    }
    json result = {{"name", material.GetName().C_Str()}, {"textures", std::move(textures)}};
    aiColor3D emission;
    if (material.Get(AI_MATKEY_COLOR_EMISSIVE, emission) == AI_SUCCESS &&
        (emission.r > 0 || emission.g > 0 || emission.b > 0))
        result["emissiveColor"] = {emission.r, emission.g, emission.b};

    // FBX 的 Opacity 是材料的覆盖率（1 为不透明），半透明材质进入 WBOIT 前向路径。
    float opacity = 1.0f;
    if (material.Get(AI_MATKEY_OPACITY, opacity) == AI_SUCCESS && opacity < 0.999f)
    {
        result["alphaMode"] = "BLEND";
        result["opacity"] = std::clamp(opacity, 0.0f, 1.0f);
    }
    float metallic = 0.0f;
    if (material.Get(AI_MATKEY_METALLIC_FACTOR, metallic) == AI_SUCCESS)
        result["metallic"] = metallic;
    float roughness = 0.0f;
    if (material.Get(AI_MATKEY_ROUGHNESS_FACTOR, roughness) == AI_SUCCESS)
        result["roughness"] = std::clamp(roughness, 0.0f, 1.0f);

    return result;
}

json ReadManifest(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot open Bistro scene: " + path.string());
    auto scene = json::parse(input);
    if (scene.at("version") != 1)
        throw std::runtime_error("Unsupported Bistro scene version: " + path.string());
    ApplyWineMaterials(scene); // Keep existing bakes usable without an FBX reimport.
    return scene;
}
}

json LoadBistroScene(const fs::path& path)
{
    auto scene = ReadManifest(path);
    if (path.filename() != "BistroInterior.scene.json" || scene.at("name") != "BistroInterior")
        return scene;

    // ORCA's two interiors use different glass placements. Take the complete geometry
    // from the wine variant, but keep the original camera track and four point lights.
    const auto winePath = path.parent_path() / "BistroInterior_Wine.scene.json";
    if (!fs::is_regular_file(winePath))
    {
        std::cout << "Bistro loading interior without drinks, missing " << winePath << '\n';
        return scene;
    }

    auto wine = ReadManifest(winePath);
    auto& children = wine.at("root").at("children");
    const auto interior = std::find_if(children.begin(), children.end(), [](const json& node) {
        return node.at("name") == "BistroInterior";
    });
    if (wine.at("name") != "BistroInterior_Wine" || interior == children.end())
        throw std::runtime_error("Unsupported wine scene: " + winePath.string());

    // The wine FBX adds a scaled/translated parent around the same centimetre meshes.
    // Restore the original centimetre-to-metre conversion in the camera's world space.
    (*interior)["localMatrix"] = {0.01f, 0, 0, 0, 0, 0.01f, 0, 0, 0, 0, 0.01f, 0, 0, 0, 0, 1};
    for (const auto* key : {"root", "meshes", "materials"})
        scene.at(key) = std::move(wine.at(key));
    std::cout << "Bistro using interior geometry from " << winePath << '\n';
    return scene;
}

bool BakeBistroScene(const fs::path& fbx, const fs::path& destination)
{
    Assimp::Importer importer;
    importer.SetPropertyInteger(AI_CONFIG_PP_SBP_REMOVE, aiPrimitiveType_POINT | aiPrimitiveType_LINE);
    const aiScene* source = importer.ReadFile(fbx.string(),
        aiProcess_Triangulate | aiProcess_SortByPType | aiProcess_JoinIdenticalVertices |
        aiProcess_GenSmoothNormals | aiProcess_CalcTangentSpace | aiProcess_FlipUVs);
    if (!source || !source->mRootNode || !source->HasMeshes())
    {
        std::cerr << "Cannot import Bistro FBX " << fbx << ": " << importer.GetErrorString() << '\n';
        return false;
    }

    const auto assets = destination.parent_path();
    const auto sceneName = fbx.stem().string();
    json scene = {{"version", 1}, {"name", sceneName}};
    auto& materials = scene["materials"] = json::array();
    for (unsigned i = 0; i < source->mNumMaterials; ++i)
        materials.push_back(BakeMaterial(*source->mMaterials[i], assets));
    ApplyWineMaterials(scene);

    std::unordered_map<std::string, aiMatrix4x4> transforms;
    scene["root"] = BakeNode(*source->mRootNode, aiMatrix4x4(), transforms);

    auto& cameras = scene["cameras"] = json::array();
    for (unsigned i = 0; i < source->mNumCameras; ++i)
    {
        const auto& camera = *source->mCameras[i];
        const auto& world = transforms.at(camera.mName.C_Str());
        const aiMatrix3x3 basis(world);
        cameras.push_back({{"name", camera.mName.C_Str()}, {"eye", Vector(world * camera.mPosition)},
                           {"direction", Vector(basis * camera.mLookAt)}, {"up", Vector(basis * camera.mUp)},
                           {"aspect", camera.mAspect}, {"horizontalFov", camera.mHorizontalFOV}});
        auto motion = BakeCameraMotion(*source, camera);
        if (!motion.is_null())
            cameras.back()["motion"] = std::move(motion);
    }

    auto& lights = scene["lights"] = json::array();
    for (unsigned i = 0; i < source->mNumLights; ++i)
    {
        const auto& light = *source->mLights[i];
        const char* type = nullptr;
        switch (light.mType)
        {
            case aiLightSource_DIRECTIONAL: type = "directional"; break;
            case aiLightSource_POINT:       type = "point";       break;
            case aiLightSource_SPOT:        type = "spot";        break;
            default: break;
        }
        if (!type)
        {
            std::cout << "Bistro skip unsupported light " << light.mName.C_Str() << '\n';
            continue;
        }

        // 灯光通常有同名节点承载其世界变换；缺失时回退到单位变换，避免 .at() 抛异常中断烘焙。
        aiMatrix4x4 world;
        if (const auto found = transforms.find(light.mName.C_Str()); found != transforms.end())
            world = found->second;
        const aiMatrix3x3 basis(world);

        json baked = {{"type", type},
                      {"position", Vector(world * light.mPosition)},
                      {"direction", Vector(basis * light.mDirection)},
                      {"color", {light.mColorDiffuse.r, light.mColorDiffuse.g, light.mColorDiffuse.b}},
                      {"attenuation", {light.mAttenuationConstant, light.mAttenuationLinear,
                                       light.mAttenuationQuadratic}},
                      {"cone", {light.mAngleInnerCone, light.mAngleOuterCone}}};
        lights.push_back(std::move(baked));
    }

    // The manifest only refers to complete assets. Changed meshes get new paths,
    // so a failed bake cannot replace geometry used by the previous manifest.
    auto& meshes = scene["meshes"] = json::array();
    uint64_t triangles = 0;
    for (unsigned i = 0; i < source->mNumMeshes; ++i)
    {
        const auto& imported = *source->mMeshes[i];
        auto mesh = BuildMesh(imported);
        if (!mesh)
            return false;
        const auto encoded = AssetManager::MeshMessageUtil::EncodeMeshMessage(mesh.get());
        if (!encoded || encoded->empty())
            return false;
        const auto hash = AssetManager::AssetFileHeaderUtil::ComputeHash(encoded->data(), encoded->size());
        const auto file = fs::path(sceneName) / (std::to_string(i) + "-" + std::to_string(hash) + ".meshasset");
        const auto path = destination / file;
        if (!fs::exists(path))
        {
            auto temporary = path;
            temporary += ".tmp";
            if (!AssetManager::AssetContainerWriter::WriteAssetFile(
                temporary.string(), AssetManager::AssetType::Mesh, imported.mName.C_Str(),
                encoded->data(), encoded->size()))
            {
                std::cerr << "Cannot write Bistro mesh " << file << '\n';
                return false;
            }
            fs::rename(temporary, path);
        }
        triangles += mesh->GetIndices().size() / 3;
        meshes.push_back({{"asset", file.generic_string()}, {"material", imported.mMaterialIndex}});
    }

    const auto finalPath = destination / (sceneName + ".scene.json");
    auto temporary = finalPath;
    temporary += ".tmp";
    std::ofstream file(temporary, std::ios::binary);
    file << scene.dump(2);
    file.close();
    if (!file)
        return false;
    fs::rename(temporary, finalPath);
    std::cout << sceneName << " baked " << meshes.size()
              << " mesh assets and " << triangles << " unique triangles\n";
    return true;
}
