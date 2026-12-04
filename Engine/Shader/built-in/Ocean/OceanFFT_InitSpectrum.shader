#include "OceanFFT.hlsl"

StructuredBuffer<JonswapParameters> _JonswapParameters : register(t1);
OCEAN_RGBA16F RWTexture2DArray<float4> _InitialSpectrumTexture : register(u2);

[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    const float deltaK = OceanTwoPi / OceanLengthScale;
    float2 waveVector = (float2(id.xy) - OCEAN_FFT_SIZE * 0.5f) * deltaK;
    float waveNumber = length(waveVector);
    if (waveNumber < _FFTBandParameters.x || waveNumber > _FFTBandParameters.y)
    {
        for (uint layer = 0; layer < OCEAN_FFT_CASCADES; ++layer)
        {
            _InitialSpectrumTexture[uint3(id.xy, layer)] = 0.0f;
        }
        return;
    }

    float depth = _FFTWaveParameters.x;
    float gravity = _FFTWaveParameters.y;
    float omega = OceanDispersion(waveNumber, gravity, depth);
    float angle = atan2(waveVector.y, waveVector.x);
    float derivative = OceanDispersionDerivative(waveNumber, gravity, depth, omega);
    float seed = float(id.x + id.y * OCEAN_FFT_SIZE + OCEAN_FFT_SIZE + _FFTControl.x);

    for (uint layer = 0; layer < OCEAN_FFT_CASCADES; ++layer)
    {
        seed += float(layer) + OceanHash(uint(seed)) * 10.0f;
        float2 gaussianA = OceanGaussian(OceanHash(uint(seed)), OceanHash(uint(seed * 2.0f)));
        float2 gaussianB = OceanGaussian(OceanHash(uint(seed * 3.0f)), OceanHash(uint(seed * 4.0f)));

        JonswapParameters primary = _JonswapParameters[2u * layer];
        JonswapParameters secondary = _JonswapParameters[2u * layer + 1u];
        float spectrum = OceanJonswap(waveNumber, angle, omega, gravity, depth, primary);
        if (secondary.scale > 0.0f)
        {
            spectrum += OceanJonswap(waveNumber, angle, omega, gravity, depth, secondary);
        }

        float amplitude = sqrt(max(0.0f, spectrum * 2.0f * abs(derivative) / waveNumber * deltaK * deltaK));
        _InitialSpectrumTexture[uint3(id.xy, layer)] = float4(float2(gaussianA.x, gaussianB.y) * amplitude, 0.0f, 0.0f);
    }
}
