#ifndef GNX_OCEAN_FFT_COMMON_INCLUDED
#define GNX_OCEAN_FFT_COMMON_INCLUDED

#define OCEAN_FFT_SIZE 1024
#define OCEAN_FFT_STAGES 10
#define OCEAN_FFT_CASCADES 4
#define OCEAN_FFT_SPECTRUM_LAYERS (2 * OCEAN_FFT_CASCADES)

static const float OceanTwoPi = 6.283185307179586f;
static const float OceanLengthScale = 4.0f;

cbuffer OceanFFTParams : register(b0)
{
    float4 _FFTWaveParameters; // Depth, gravity, simulation time, repeat time.
    float4 _FFTBandParameters; // Low and high cutoffs, X and Z choppiness.
    float4 _FoamParameters;   // Bias, decay, addition, power.
    uint4 _FFTControl;        // Seed, clear foam, steady foam, reserved.
};

#ifdef __spirv__
    #define OCEAN_RGBA16F [[vk::image_format("rgba16f")]]
    #define OCEAN_RG16F [[vk::image_format("rg16f")]]
#else
    #define OCEAN_RGBA16F
    #define OCEAN_RG16F
#endif

float2 OceanComplexMultiply(float2 a, float2 b)
{
    return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

float2 OceanPackRealSignals(float2 first, float2 second)
{
    return first + float2(-second.y, second.x);
}

float2 OceanWaveVector(uint2 position)
{
    return (float2(position) - OCEAN_FFT_SIZE * 0.5f) * OceanTwoPi / OceanLengthScale;
}

#endif
