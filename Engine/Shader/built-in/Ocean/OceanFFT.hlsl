#ifndef GNX_OCEAN_FFT_INCLUDED
#define GNX_OCEAN_FFT_INCLUDED

#include "OceanFFT_Common.hlsl"

struct JonswapParameters
{
    float scale;
    float angle;
    float spreadBlend;
    float swell;
    float alpha;
    float peakOmega;
    float gamma;
    float shortWavesFade;
};

float OceanHash(uint seed)
{
    seed = (seed << 13u) ^ seed;
    seed = seed * (seed * seed * 15731u + 0x789221u) + 0x76312589u;
    return float(seed & 0x7fffffffu) / float(0x7fffffffu);
}

float2 OceanGaussian(float u1, float u2)
{
    float radius = sqrt(-2.0f * log(max(u1, 1.0f / 2147483647.0f)));
    float sine;
    float cosine;
    sincos(OceanTwoPi * u2, sine, cosine);
    return radius * float2(cosine, sine);
}

float OceanDispersion(float waveNumber, float gravity, float depth)
{
    return sqrt(gravity * waveNumber * tanh(min(waveNumber * depth, 20.0f)));
}

float OceanDispersionDerivative(float waveNumber, float gravity, float depth, float omega)
{
    float depthWaveNumber = waveNumber * depth;
    float tanhDepth = tanh(min(depthWaveNumber, 20.0f));
    float coshDepth = cosh(min(depthWaveNumber, 20.0f));
    return gravity * (depthWaveNumber / coshDepth / coshDepth + tanhDepth) / (2.0f * omega);
}

float OceanSpreadNormalization(float exponent)
{
    float squared = exponent * exponent;
    float cubed = squared * exponent;
    float fourth = cubed * exponent;
    if (exponent < 5.0f)
    {
        return -0.000564f * fourth + 0.00776f * cubed - 0.044f * squared
            + 0.192f * exponent + 0.163f;
    }
    return -4.80e-08f * fourth + 1.07e-05f * cubed - 9.53e-04f * squared
        + 5.90e-02f * exponent + 3.93e-01f;
}

float OceanDirectionalSpread(float angle, float omega, JonswapParameters parameters)
{
    float ratio = abs(omega / parameters.peakOmega);
    float exponent = omega <= parameters.peakOmega ? 6.97f * pow(ratio, 5.0f) : 9.77f * pow(ratio, -2.5f);
    exponent += 16.0f * tanh(min(ratio, 20.0f)) * parameters.swell * parameters.swell;

    float cosine = cos(angle);
    float directionalCosine = abs(cos(0.5f * (angle - parameters.angle)));
    float directional = OceanSpreadNormalization(exponent) * pow(directionalCosine, 2.0f * exponent);
    return lerp(OceanTwoPi * cosine * cosine, directional, parameters.spreadBlend);
}

float OceanShallowWaterCorrection(float omega, float gravity, float depth)
{
    float scaledOmega = omega * sqrt(depth / gravity);
    if (scaledOmega <= 1.0f)
    {
        return 0.5f * scaledOmega * scaledOmega;
    }
    if (scaledOmega < 2.0f)
    {
        return 1.0f - 0.5f * (2.0f - scaledOmega) * (2.0f - scaledOmega);
    }
    return 1.0f;
}

float OceanJonswap(float waveNumber, float angle, float omega, float gravity, float depth, JonswapParameters parameters)
{
    float sigma = omega <= parameters.peakOmega ? 0.07f : 0.09f;
    float deviation = (omega - parameters.peakOmega) / (sigma * parameters.peakOmega);
    float peakEnhancement = pow(abs(parameters.gamma), exp(-0.5f * deviation * deviation));
    float inverseOmega = rcp(omega);
    float peakRatio = parameters.peakOmega * inverseOmega;
    float peakRatioSquared = peakRatio * peakRatio;
    float spectrum = parameters.scale * OceanShallowWaterCorrection(omega, gravity, depth)
        * parameters.alpha * gravity * gravity
        * inverseOmega * inverseOmega * inverseOmega * inverseOmega * inverseOmega
        * exp(-1.25f * peakRatioSquared * peakRatioSquared) * peakEnhancement;

    float fade = parameters.shortWavesFade * waveNumber;
    return spectrum * OceanDirectionalSpread(angle, omega, parameters) * exp(-fade * fade / 10000.0f);
}

#endif
