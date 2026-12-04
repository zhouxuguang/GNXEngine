#include "Runtime/GNXEngine/include/AppFrameWork.h"
#include "Runtime/GNXEngine/include/Events/KeyEvent.h"
#include "Runtime/GNXEngine/include/GNXMain.h"
#include "Runtime/ImageCodec/include/ImageDecoder.h"
#include "Runtime/MathUtil/include/HalfFloat.h"
#include "Runtime/RenderSystem/include/FPSCameraController.h"
#include "Runtime/RenderSystem/include/ImageTextureUtil.h"
#include "Runtime/RenderSystem/include/SceneManager.h"
#include "Runtime/RenderSystem/include/ShaderAssetLoader.h"
#include "Runtime/RenderSystem/include/ocean/OceanSimulation.h"
#include "Runtime/RenderSystem/include/ocean/OceanSubdivision.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <numbers>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace RenderCore;
using namespace RenderSystem;
using mathutil::Vector3f;
namespace fs = std::filesystem;

constexpr float Near = 0.3f;
constexpr float Far = 1000.0f;
constexpr float HalfExtent = 600.0f;
constexpr float Pi = std::numbers::pi_v<float>;
constexpr float VerticalFov = 50.0f;
constexpr std::array SkyFaces{
    "2_Left+X", "3_Right-X", "4_Up+Y", "5_Down-Y", "0_Front+Z", "1_Back-Z"
};

struct alignas(16) OceanViewData
{
    float camera[4];
    float forward[4];
    float right[4];
    float up[4];
    float projection[4];
};

struct Options
{
    fs::path skyDirectory;
    fs::path reflectionProbe;
    std::optional<float> fixedTime;
};

GraphicsPipelinePtr CreatePipeline(const RenderDevicePtr& device, const char* name, bool ocean)
{
    const auto asset = LoadShaderAsset(name);
    if (!asset.vertexShader || !asset.fragmentShader)
        return nullptr;

    const auto shader = device->CreateGraphicsShader(*asset.vertexShader, *asset.fragmentShader);
    if (!shader)
        return nullptr;

    GraphicsPipelineDesc desc;
    desc.vertexDescriptor = asset.vertexDescriptor;
    desc.depthStencilDescriptor.depthCompareFunction = ocean ? DepthConfig::GetDefaultDepthCompareFunc()
                                                           : CompareFunctionAlways;
    desc.depthStencilDescriptor.depthWriteEnabled = ocean;
    const auto pipeline = device->CreateGraphicsPipeline(desc);
    if (pipeline)
        pipeline->AttachGraphicsShader(shader);
    return pipeline;
}

bool DecodeImage(const fs::path& path, imagecodec::VImage& image)
{
    std::ifstream stream(path, std::ios::binary);
    const std::vector<char> encoded{std::istreambuf_iterator<char>(stream), {}};
    return !encoded.empty() && imagecodec::ImageDecoder::DecodeMemory(encoded.data(), encoded.size(), &image);
}

RCTextureCubePtr LoadSky(const RenderDevicePtr& device, const fs::path& directory)
{
    if (directory.empty())
        return nullptr;

    RCTextureCubePtr cube;
    uint32_t side = 0;
    for (uint32_t face = 0; face < SkyFaces.size(); ++face)
    {
        const auto path = directory / (std::string("Sky_Day_BlueSky_Nothing_Cam_") + SkyFaces[face] + ".png");
        imagecodec::VImage image;
        if (!DecodeImage(path, image))
            return nullptr;

        if (face == 0)
        {
            side = image.GetWidth();
            cube = device->CreateTextureCube(kTexFormatSRGB8_ALPHA8, TextureUsage::TextureUsageShaderRead, side, side, 1);
            if (!cube || !cube->IsValid())
                return nullptr;
        }

        const auto channels = image.GetBytesPerPixels();
        if (image.GetWidth() != side || image.GetHeight() != side || (channels != 3 && channels != 4))
            return nullptr;

        std::vector<uint8_t> rgba(size_t(side) * side * 4);
        for (uint32_t y = 0; y < side; ++y)
        {
            const uint8_t* row = image.GetImageData() + y * image.GetBytesPerRow();
            for (uint32_t x = 0; x < side; ++x)
            {
                uint8_t* pixel = rgba.data() + (size_t(y) * side + x) * 4;
                std::copy_n(row + x * channels, 3, pixel);
                pixel[3] = 255;
            }
        }
        cube->ReplaceRegion(Rect2D(0, 0, side, side), 0, face, rgba.data(), side * 4, side * side * 4);
    }
    return cube;
}

RCTextureCubePtr LoadReflection(const RenderDevicePtr& device, const fs::path& skyDirectory)
{
    const auto assets = skyDirectory.parent_path().parent_path();
    imagecodec::VImage image;
    if (!DecodeImage(assets / "Scenes" / "SampleScene" / "ReflectionProbe-0.exr", image))
        return nullptr;

    const uint32_t side = image.GetHeight();
    if (!std::has_single_bit(side) || image.GetWidth() / 6 != side || image.GetWidth() % 6 != 0
        || (image.GetFormat() != imagecodec::FORMAT_RGB32Float && image.GetFormat() != imagecodec::FORMAT_RGBA32Float))
        return nullptr;

    const uint32_t mipCount = std::bit_width(side);
    const auto cube = device->CreateTextureCube(kTexFormatRGBA16Float, TextureUsage::TextureUsageShaderRead,
                                                 side, side, mipCount);
    if (!cube || !cube->IsValid())
        return nullptr;

    // The baked probe uses a linear +X, -X, +Y, -Y, +Z, -Z strip.
    const auto* source = reinterpret_cast<const float*>(image.GetImageData());
    const uint32_t channels = image.GetBytesPerPixels() / sizeof(float);
    std::vector<Vector3f> pixels(size_t(side) * side);
    std::vector<uint16_t> halfPixels(pixels.size() * 4);
    for (uint32_t face = 0; face < SkyFaces.size(); ++face)
    {
        for (uint32_t y = 0; y < side; ++y)
        {
            for (uint32_t x = 0; x < side; ++x)
            {
                const auto* rgb = source + (size_t(y) * image.GetWidth() + face * side + x) * channels;
                pixels[size_t(y) * side + x] = Vector3f(rgb[0], rgb[1], rgb[2]);
            }
        }
        for (uint32_t mip = 0, size = side; mip < mipCount; ++mip, size /= 2)
        {
            for (size_t i = 0; i < size_t(size) * size; ++i)
            {
                halfPixels[i * 4] = mathutil::float_to_half(pixels[i].x);
                halfPixels[i * 4 + 1] = mathutil::float_to_half(pixels[i].y);
                halfPixels[i * 4 + 2] = mathutil::float_to_half(pixels[i].z);
                halfPixels[i * 4 + 3] = mathutil::float_to_half(1.0f);
            }
            const uint32_t rowBytes = size * 4 * sizeof(uint16_t);
            cube->ReplaceRegion(Rect2D(0, 0, size, size), mip, face,
                reinterpret_cast<const uint8_t*>(halfPixels.data()), rowBytes, rowBytes * size);

            const uint32_t next = size / 2;
            for (uint32_t y = 0; y < next; ++y)
            {
                for (uint32_t x = 0; x < next; ++x)
                {
                    const size_t i = size_t(y * 2) * size + x * 2;
                    pixels[size_t(y) * next + x] = (pixels[i] + pixels[i + 1] + pixels[i + size] + pixels[i + size + 1]) * 0.25f;
                }
            }
        }
    }
    return cube;
}

class OceanDemo final : public GNXEngine::AppFrameWork
{
public:
    explicit OceanDemo(Options options)
        : AppFrameWork(GNXEngine::WindowProps("GNXEngine Ocean", 1280, 720)), mOptions(std::move(options))
    {
    }

    void Initlize() override
    {
        const auto device = GetRenderDevice();
        if (!device || !InitializeResources(device))
        {
            std::fputs("Failed to initialize the ocean demo.\n", stderr);
            GNXEngine::GetRenderWindow()->RequestClose();
            return;
        }

        auto* scene = SceneManager::GetInstance();
        scene->SetCameraControllerType(CameraControllerType::FPS);
        mCamera = scene->CreateCamera("MainCamera");
        if (auto* controller = dynamic_cast<FPSCameraController*>(scene->GetCameraController()))
            controller->SetMoveSpeed(10.0f);
        ResetCamera();
        mStart = Clock::now();
        mPreviousFrame = mStart;
        mReady = true;
    }

    void Resize(uint32_t width, uint32_t height) override
    {
        AppFrameWork::Resize(width, height);
        mWidth = width;
        mHeight = height;
        if (mCamera && width && height)
            mCamera->SetLens(VerticalFov, width, height, Near, Far);
    }

    void OnEvent(GNXEngine::Event& event) override
    {
        AppFrameWork::OnEvent(event);
        GNXEngine::EventDispatcher dispatcher(event);
        dispatcher.Dispatch<GNXEngine::KeyPressedEvent>([this](GNXEngine::KeyPressedEvent& key)
        {
            if (key.GetKeyCode() != GNXEngine::R || !mCamera)
                return false;
            ResetCamera();
            SceneManager::GetInstance()->GetCameraController()->SyncFromCamera();
            return true;
        });
    }

    void RenderFrame() override
    {
        if (!mCamera || !mWidth || !mHeight)
            return;

        const auto commands = mQueue->CreateCommandBuffer();
        if (!commands)
            return;

        const auto now = Clock::now();
        const float delta = std::chrono::duration<float>(now - mPreviousFrame).count();
        mPreviousFrame = now;
        SceneManager::GetInstance()->Update(std::min(delta, 0.1f));
        const float elapsed = std::chrono::duration<float>(now - mStart).count();
        const float time = std::fmod(mOptions.fixedTime.value_or(elapsed), 400.0f);

        const auto cameraPosition = mCamera->GetPosition();
        const auto forward = mCamera->GetViewDirection();
        const auto right = Vector3f::CrossProduct(Vector3f(0, 1, 0), forward).Normalize();
        const auto up = Vector3f::CrossProduct(forward, right);
        const float tanHalfFov = std::tan(mCamera->GetFOV() * Pi / 360.0f);
        const float tanHalfFovX = tanHalfFov * float(mWidth) / float(mHeight);

        const float zScale = DepthConfig::UseReverseZ ? -Near / (Far - Near) : Far / (Far - Near);
        const float zBias = DepthConfig::UseReverseZ ? Near * Far / (Far - Near) : -Near * Far / (Far - Near);
        const OceanViewData view{
            {cameraPosition.x, cameraPosition.y, cameraPosition.z, 1.0f / Far},
            {forward.x, forward.y, forward.z, 1.0f / tanHalfFovX},
            {right.x, right.y, right.z, 1.0f / tanHalfFov},
            {up.x, up.y, up.z, mHasReferenceSky ? 1.0f : 0.0f},
            {zScale, zBias, HalfExtent, 0.0f}
        };
        const auto& viewBuffer = mViewBuffers[mFrame++ % mViewBuffers.size()];
        viewBuffer->SetData(&view, 0, sizeof(view));

        OceanSubdivisionView subdivisionView{};
        subdivisionView.halfExtent = HalfExtent;
        subdivisionView.cameraX = cameraPosition.x;
        subdivisionView.cameraY = cameraPosition.y;
        subdivisionView.cameraZ = cameraPosition.z;
        subdivisionView.viewportHeight = float(mHeight);
        const auto plane = [&](size_t index, Vector3f normal, const Vector3f& point)
        {
            normal = normal.Normalize();
            const float equation[4] = {normal.x, normal.y, normal.z, -normal.DotProduct(point)};
            std::copy_n(equation, 4, subdivisionView.frustumPlanes[index]);
        };
        plane(0, forward * tanHalfFovX + right, cameraPosition);
        plane(1, forward * tanHalfFovX - right, cameraPosition);
        plane(2, forward * tanHalfFov + up, cameraPosition);
        plane(3, forward * tanHalfFov - up, cameraPosition);
        plane(4, forward, cameraPosition + forward * Near);
        plane(5, forward * -1.0f, cameraPosition + forward * Far);

        const bool fixedTime = mOptions.fixedTime.has_value();
        const bool wavesReady = mHasFixedWaves || mSimulation.Update(commands, time, fixedTime);
        mHasFixedWaves = fixedTime && wavesReady;
        const bool drawOcean = wavesReady && mSubdivision.Update(commands, subdivisionView);
        const auto encoder = commands->CreateDefaultRenderEncoder();
        if (encoder)
        {
            encoder->SetGraphicsPipeline(mSkyPipeline);
            encoder->SetVertexUniformBuffer("OceanView", viewBuffer);
            encoder->SetFragmentUniformBuffer("OceanView", viewBuffer);
            encoder->SetFragmentTextureAndSampler("oceanEnvironment", mSky, mSkySampler);
            encoder->DrawPrimitives(PrimitiveMode_TRIANGLES, 0, 3);

            if (drawOcean)
            {
                encoder->SetGraphicsPipeline(mOceanPipeline);
                encoder->SetVertexUniformBuffer("OceanView", viewBuffer);
                encoder->SetFragmentUniformBuffer("OceanView", viewBuffer);
                encoder->SetFragmentUniformBuffer("OceanLighting", mLighting);
                encoder->SetVertexTextureAndSampler("oceanDisplacement", mSimulation.GetDisplacement(), mRepeatSampler);
                encoder->SetFragmentTextureAndSampler("oceanDisplacement", mSimulation.GetDisplacement(), mRepeatSampler);
                encoder->SetFragmentTextureAndSampler("oceanSlope", mSimulation.GetSlope(), mRepeatSampler);
                encoder->SetFragmentTextureAndSampler("oceanVariation", mSimulation.GetVariation(), mRepeatSampler);
                encoder->SetFragmentTextureAndSampler("oceanEnvironment", mReflection, mReflectionSampler);
                mSubdivision.Draw(encoder);
            }
            encoder->EndEncode();
        }
        commands->PresentFrameBuffer();
        mLastCommands = commands;
    }

    bool Ready() const { return mReady; }

private:
    using Clock = std::chrono::steady_clock;

    void Shutdown() override
    {
        if (mLastCommands)
        {
            mLastCommands->WaitUntilCompleted();
            mLastCommands.reset();
        }
        mSubdivision = {};
        mSimulation = {};
        mSky.reset();
        mReflection.reset();
        mSkySampler.reset();
        mReflectionSampler.reset();
        mRepeatSampler.reset();
        mViewBuffers = {};
        mLighting.reset();
        mSkyPipeline.reset();
        mOceanPipeline.reset();
        mQueue.reset();
        mCamera.reset();
        SceneManager::DestroyInstance();
    }

    bool InitializeResources(const RenderDevicePtr& device)
    {
        mQueue = device->GetCommandQueue(QueueType::Graphics, 0);
        mSkyPipeline = CreatePipeline(device, "Ocean/OceanSky", false);
        mOceanPipeline = CreatePipeline(device, "Ocean/OceanSurface", true);
        mLighting = device->CreateUniformBufferWithSize(4 * sizeof(float));
        for (auto& buffer : mViewBuffers)
        {
            buffer = device->CreateUniformBufferWithSize(sizeof(OceanViewData));
            if (!buffer)
                return false;
        }

        SamplerDesc sampler;
        mSkySampler = device->CreateSamplerWithDescriptor(sampler);
        sampler.wrapS = REPEAT;
        sampler.wrapT = REPEAT;
        mRepeatSampler = device->CreateSamplerWithDescriptor(sampler);
        mSky = LoadSky(device, mOptions.skyDirectory);
        mHasReferenceSky = bool(mSky);
        if (!mOptions.reflectionProbe.empty())
        {
            mReflection = ImageTextureUtil::LoadKTXCubemapTexture(mOptions.reflectionProbe.string().c_str());
            if (!mReflection || !mReflection->IsValid())
                return false;
        }
        else if (mHasReferenceSky)
            mReflection = LoadReflection(device, mOptions.skyDirectory);
        const bool hasReflection = mReflection || mHasReferenceSky;
        if (!mSky)
        {
            if (!mOptions.skyDirectory.empty())
                std::fputs("Reference sky faces could not be loaded. Using the demo sky.\n", stderr);
            mSky = device->CreateTextureCube(kTexFormatSRGB8_ALPHA8, TextureUsage::TextureUsageShaderRead, 1, 1, 1);
            if (!mSky)
                return false;
            constexpr uint8_t Pixel[4] = {0, 0, 0, 255};
            for (uint32_t face = 0; face < SkyFaces.size(); ++face)
                mSky->ReplaceRegion(Rect2D(0, 0, 1, 1), 0, face, Pixel, 4, 4);
        }
        if (!mReflection)
            mReflection = mSky;
        SamplerDesc reflectionSampler;
        reflectionSampler.maxLod = static_cast<uint8_t>(mReflection->GetMipLevels() - 1);
        mReflectionSampler = device->CreateSamplerWithDescriptor(reflectionSampler);
        if (!mLighting)
            return false;
        // Evaluate the reference sky's ambient irradiance at the upward-facing sea surface.
        const float Ambient[4] = {0.00414340f, 0.04110876f, 0.15462830f, hasReflection ? 1.0f : 0.0f};
        mLighting->SetData(Ambient, 0, sizeof(Ambient));

        return mQueue && mSkyPipeline && mOceanPipeline && mSkySampler && mReflectionSampler && mRepeatSampler
            && mSimulation.Initialize() && mSubdivision.Initialize();
    }

    void ResetCamera()
    {
        constexpr float pitch = 20.421f * Pi / 180.0f;
        const Vector3f eye(0.0f, 2.55f, -7.39f);
        const Vector3f direction(0.0f, -std::sin(pitch), std::cos(pitch));
        mCamera->LookAt(eye, eye + direction, Vector3f(0.0f, 1.0f, 0.0f));
        if (mWidth && mHeight)
            mCamera->SetLens(VerticalFov, mWidth, mHeight, Near, Far);
    }

    Options mOptions;
    uint32_t mWidth = 0;
    uint32_t mHeight = 0;
    size_t mFrame = 0;
    bool mReady = false;
    bool mHasReferenceSky = false;
    bool mHasFixedWaves = false;
    Clock::time_point mStart;
    Clock::time_point mPreviousFrame;
    CameraPtr mCamera;
    CommandQueuePtr mQueue;
    CommandBufferPtr mLastCommands;
    GraphicsPipelinePtr mOceanPipeline;
    GraphicsPipelinePtr mSkyPipeline;
    std::array<UniformBufferPtr, 3> mViewBuffers;
    UniformBufferPtr mLighting;
    TextureSamplerPtr mRepeatSampler;
    TextureSamplerPtr mSkySampler;
    TextureSamplerPtr mReflectionSampler;
    RCTextureCubePtr mSky;
    RCTextureCubePtr mReflection;
    OceanSimulation mSimulation;
    OceanSubdivision mSubdivision;
};
}

int main(int argc, char* argv[])
{
    Options options;
    if (const char* profile = std::getenv("USERPROFILE"))
    {
        const auto directory = fs::path(profile) / "My project (2)" / "Assets" / "AllSkyFree" / "Cartoon Base BlueSky";
        std::error_code error;
        if (fs::is_directory(directory, error))
            options.skyDirectory = directory;
    }

    for (int i = 1; i < argc; ++i)
    {
        const std::string_view argument = argv[i];
        if (argument == "--sky-directory" && i + 1 < argc)
        {
            options.skyDirectory = argv[++i];
        }
        else if (argument == "--reflection-probe" && i + 1 < argc)
        {
            options.reflectionProbe = argv[++i];
        }
        else if (argument == "--time" && i + 1 < argc)
        {
            const char* value = argv[++i];
            char* end = nullptr;
            const float seconds = std::strtof(value, &end);
            if (value == end || *end || !std::isfinite(seconds) || seconds < 0.0f)
            {
                std::fputs("--time expects a non-negative number of seconds.\n", stderr);
                return 2;
            }
            options.fixedTime = seconds;
        }
        else
        {
            std::fputs("Usage: ocean [--sky-directory <folder>] [--reflection-probe <cube.ktx>] [--time <seconds>]\n", stderr);
            return argument == "--help" ? 0 : 2;
        }
    }

    OceanDemo demo(std::move(options));
    demo.RunLoop();
    return demo.Ready() ? 0 : 1;
}
