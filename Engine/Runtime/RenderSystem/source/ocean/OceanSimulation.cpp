#include "ocean/OceanSimulation.h"
#include "ShaderAssetLoader.h"
#include "Runtime/RenderCore/include/RenderDevice.h"

#include <array>
#include <cmath>
#include <numbers>

USING_NS_RENDERCORE
NS_RENDERSYSTEM_BEGIN

namespace
{
constexpr uint32_t Resolution = 1024;
constexpr uint32_t Cascades = 4;
constexpr uint32_t TextureGroups = Resolution / 8;
constexpr float Gravity = 9.81f;

struct SpectrumPreset
{
    float scale, speed, direction, fetch, spread, swell, gamma, fade;
};

// Final serialized values in Showcase_01, in layer order.
constexpr std::array<SpectrumPreset, 8> ShowcaseBands{{
    {0.4f, 1200.0f, 50.0f, 600.0f, 1.0f, 0.9f, 5.0f, 0.8f},
    {0.4f, 1000.0f, 0.0f,  500.0f, 1.0f, 0.9f, 5.0f, 0.8f},
    {0.2f,  800.0f, 60.0f, 400.0f, 0.98f, 0.9f, 5.0f, 0.4f},
    {0.2f,  800.0f,120.0f, 350.0f, 0.98f, 0.9f, 5.0f, 0.4f},
    {0.04f, 100.0f,260.0f, 100.0f, 0.95f, 0.8f, 3.0f, 0.4f},
    {0.04f,  50.0f,280.0f, 100.0f, 0.95f, 0.8f, 3.0f, 0.4f},
    {0.1f,   10.0f,  0.0f,  40.0f, 0.8f, 0.6f, 1.0f, 0.2f},
    {0.1f,   10.0f,  0.0f,  20.0f, 0.6f, 0.4f, 1.0f, 0.2f}
}};

struct SpectrumBand
{
    float scale, angle, spread, swell, alpha, peakOmega, gamma, fade;
};

struct alignas(16) OceanFFTParams
{
    float wave[4];
    float band[4];
    float foam[4];
    uint32_t control[4];
};

static_assert(sizeof(SpectrumBand) == 32);
static_assert(sizeof(OceanFFTParams) == 64);
}

bool OceanSimulation::Initialize()
{
    const auto device = GetRenderDevice();
    if (!device)
        return false;

    const auto loadPipeline = [&](const char* shaderName) -> ComputePipelinePtr
    {
        const auto shader = LoadShaderAsset(shaderName);
        return shader.computeShader ? device->CreateComputePipeline(*shader.computeShader) : nullptr;
    };
    mInitialize = loadPipeline("Ocean/OceanFFT_InitSpectrum");
    mUpdate = loadPipeline("Ocean/OceanFFT_UpdateSpectrum");
    mHorizontal = loadPipeline("Ocean/OceanFFT_Horizontal");
    mVertical = loadPipeline("Ocean/OceanFFT_Vertical");
    mAssemble = loadPipeline("Ocean/OceanFFT_Assemble");

    std::array<SpectrumBand, ShowcaseBands.size()> bands{};
    for (size_t i = 0; i < bands.size(); ++i)
    {
        const auto& preset = ShowcaseBands[i];
        bands[i] = {preset.scale, preset.direction / 180.0f * std::numbers::pi_v<float>,
                    preset.spread, preset.swell,
                    0.076f * std::pow(Gravity * preset.fetch / preset.speed / preset.speed, -0.22f),
                    22.0f * std::pow(preset.speed * preset.fetch / Gravity / Gravity, -0.33f),
                    preset.gamma, preset.fade};
    }
    mSpectralBands = device->CreateBuffer(
        RCBufferDesc(sizeof(bands), RCBufferUsage::StorageBuffer, StorageModeShared), bands.data());
    for (auto& parameters : mParameters)
    {
        parameters = device->CreateUniformBufferWithSize(sizeof(OceanFFTParams));
        if (!parameters)
            return false;
    }

    const auto usage = TextureUsage::TextureUsageShaderRead | TextureUsage::TextureUsageShaderWrite;
    mInitialSpectrum = device->CreateTexture2DArray(kTexFormatRGBA16Float, usage, Resolution, Resolution, 1, Cascades);
    mSpectrum = device->CreateTexture2DArray(kTexFormatRGBA16Float, usage, Resolution, Resolution, 1, Cascades * 2);
    mSpectrumScratch = device->CreateTexture2DArray(kTexFormatRGBA16Float, usage, Resolution, Resolution, 1, Cascades * 2);
    mDisplacement = device->CreateTexture2DArray(kTexFormatRGBA16Float, usage, Resolution, Resolution, 1, Cascades);
    mDisplacementScratch = device->CreateTexture2DArray(kTexFormatRGBA16Float, usage, Resolution, Resolution, 1, Cascades);
    mSlope = device->CreateTexture2DArray(kTexFormatRG16Float, usage, Resolution, Resolution, 1, Cascades);
    mVariation = device->CreateTexture2D(kTexFormatRGBA16Float, usage, Resolution, Resolution, 1);
    mVariationScratch = device->CreateTexture2D(kTexFormatRGBA16Float, usage, Resolution, Resolution, 1);
    mFrame = 0;
    mHasSpectrum = false;
    return mInitialize && mUpdate && mHorizontal && mVertical && mAssemble && mSpectralBands
        && mSpectralBands->IsValid()
        && mInitialSpectrum && mInitialSpectrum->IsValid() && mSpectrum && mSpectrum->IsValid()
        && mSpectrumScratch && mSpectrumScratch->IsValid()
        && mDisplacement && mDisplacement->IsValid() && mSlope && mSlope->IsValid()
        && mDisplacementScratch && mDisplacementScratch->IsValid()
        && mVariation && mVariation->IsValid() && mVariationScratch && mVariationScratch->IsValid();
}

bool OceanSimulation::Update(const CommandBufferPtr& commands, float timeSeconds, bool steadyFoam)
{
    if (!commands)
        return false;
    const auto encoder = commands->CreateComputeEncoder();
    if (!encoder)
        return false;

    OceanFFTParams params{
        {10.0f, Gravity, timeSeconds * 0.5f, 200.0f},
        {0.0001f, 9000.0f, 0.4f, 0.4f},
        {0.2f, 0.05f, 0.15f, 2.0f},
        {28u, mHasSpectrum ? 0u : 1u, steadyFoam ? 1u : 0u, 0u}
    };
    const auto& parameters = mParameters[mFrame++ % mParameters.size()];
    parameters->SetData(&params, 0, sizeof(params));

    if (!mHasSpectrum)
    {
        commands->ResourceBarrier(mInitialSpectrum, ResourceAccessType::ComputeShaderWrite);
        encoder->SetComputePipeline(mInitialize);
        encoder->SetUniformBuffer("OceanFFTParams", parameters);
        encoder->SetStorageBuffer("_JonswapParameters", mSpectralBands);
        encoder->SetOutTexture("_InitialSpectrumTexture", mInitialSpectrum);
        encoder->Dispatch(TextureGroups, TextureGroups, 1);
        commands->ResourceBarrier(mInitialSpectrum, ResourceAccessType::ShaderRead);
    }

    commands->ResourceBarrier(mSpectrum, ResourceAccessType::ComputeShaderWrite);
    commands->ResourceBarrier(mVariationScratch, ResourceAccessType::ComputeShaderWrite);
    encoder->SetComputePipeline(mUpdate);
    encoder->SetUniformBuffer("OceanFFTParams", parameters);
    encoder->SetTexture("_InitialSpectrumTexture", mInitialSpectrum);
    encoder->SetOutTexture("_SpectrumTexture", mSpectrum);
    encoder->SetOutTexture("_VariationMask", mVariationScratch);
    encoder->Dispatch(TextureGroups, TextureGroups, 1);

    // Keep input and output textures separate for Metal GPUs without RGBA16F read-write support.
    const auto transform = [&](const ComputePipelinePtr& pipeline,
                               const RCTexture2DArrayPtr& spectrumInput, const RCTexture2DPtr& variationInput,
                               const RCTexture2DArrayPtr& spectrumOutput, const RCTexture2DPtr& variationOutput)
    {
        commands->ResourceBarrier(spectrumInput, ResourceAccessType::ShaderRead);
        commands->ResourceBarrier(variationInput, ResourceAccessType::ShaderRead);
        commands->ResourceBarrier(spectrumOutput, ResourceAccessType::ComputeShaderWrite);
        commands->ResourceBarrier(variationOutput, ResourceAccessType::ComputeShaderWrite);
        encoder->SetComputePipeline(pipeline);
        encoder->SetTexture("_SpectrumInput", spectrumInput);
        encoder->SetTexture("_VariationInput", variationInput);
        encoder->SetOutTexture("_SpectrumOutput", spectrumOutput);
        encoder->SetOutTexture("_VariationOutput", variationOutput);
        encoder->Dispatch(1, Resolution, Cascades * 2 + 1);
    };
    transform(mHorizontal, mSpectrum, mVariationScratch, mSpectrumScratch, mVariation);
    transform(mVertical, mSpectrumScratch, mVariation, mSpectrum, mVariationScratch);

    commands->ResourceBarrier(mSpectrum, ResourceAccessType::ShaderRead);
    commands->ResourceBarrier(mVariationScratch, ResourceAccessType::ShaderRead);
    commands->ResourceBarrier(mDisplacement, ResourceAccessType::ShaderRead);
    commands->ResourceBarrier(mVariation, ResourceAccessType::ComputeShaderWrite);
    commands->ResourceBarrier(mDisplacementScratch, ResourceAccessType::ComputeShaderWrite);
    commands->ResourceBarrier(mSlope, ResourceAccessType::ComputeShaderWrite);
    encoder->SetComputePipeline(mAssemble);
    encoder->SetUniformBuffer("OceanFFTParams", parameters);
    encoder->SetTexture("_SpectrumTexture", mSpectrum);
    encoder->SetTexture("_VariationInput", mVariationScratch);
    encoder->SetTexture("_PreviousDisplacement", mDisplacement);
    encoder->SetOutTexture("_VariationMask", mVariation);
    encoder->SetOutTexture("_DisplacementTexture", mDisplacementScratch);
    encoder->SetOutTexture("_SlopeTexture", mSlope);
    encoder->Dispatch(TextureGroups, TextureGroups, 1);
    encoder->EndEncode();

    mDisplacement.swap(mDisplacementScratch);
    commands->ResourceBarrier(mDisplacement, ResourceAccessType::ShaderRead);
    commands->ResourceBarrier(mSlope, ResourceAccessType::ShaderRead);
    commands->ResourceBarrier(mVariation, ResourceAccessType::ShaderRead);
    mHasSpectrum = true;
    return true;
}

NS_RENDERSYSTEM_END
