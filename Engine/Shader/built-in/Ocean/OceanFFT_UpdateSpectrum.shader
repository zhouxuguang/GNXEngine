#include "OceanFFT_Common.hlsl"

Texture2DArray<float4> _InitialSpectrumTexture : register(t1);
OCEAN_RGBA16F RWTexture2DArray<float4> _SpectrumTexture : register(u2);
OCEAN_RGBA16F RWTexture2D<float4> _VariationMask : register(u3);

[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    float2 waveVector = OceanWaveVector(id.xy);
    float waveNumber = length(waveVector);
    float inverseWaveNumber = waveNumber >= 0.0001f ? rcp(waveNumber) : 1.0f;
    float repeatFrequency = OceanTwoPi / _FFTWaveParameters.w;
    float phase = floor(sqrt(_FFTWaveParameters.y * waveNumber) / repeatFrequency)
        * repeatFrequency * _FFTWaveParameters.z;
    float sine;
    float cosine;
    sincos(phase, sine, cosine);
    float2 rotation = float2(cosine, sine);
    uint2 conjugatePosition = (OCEAN_FFT_SIZE - id.xy) % OCEAN_FFT_SIZE;

    // Read both h0 values from the finished initialization pass.
    for (uint layer = 0; layer < OCEAN_FFT_CASCADES; ++layer)
    {
        float2 initial = _InitialSpectrumTexture.Load(int4(id.xy, layer, 0)).xy;
        float2 mirrored = _InitialSpectrumTexture.Load(int4(conjugatePosition, layer, 0)).xy;
        float2 height = OceanComplexMultiply(initial, rotation)
            + OceanComplexMultiply(mirrored * float2(1.0f, -1.0f), rotation * float2(1.0f, -1.0f));
        float2 imaginaryHeight = float2(-height.y, height.x);

        float2 offsetX = imaginaryHeight * waveVector.x * inverseWaveNumber;
        float2 offsetZ = imaginaryHeight * waveVector.y * inverseWaveNumber;
        float2 slopeX = imaginaryHeight * waveVector.x;
        float2 slopeZ = imaginaryHeight * waveVector.y;
        float2 offsetXX = -height * waveVector.x * waveVector.x * inverseWaveNumber;
        float2 offsetZZ = -height * waveVector.y * waveVector.y * inverseWaveNumber;
        float2 offsetZX = -height * waveVector.x * waveVector.y * inverseWaveNumber;

        _SpectrumTexture[uint3(id.xy, 2u * layer)] =
            float4(OceanPackRealSignals(offsetX, offsetZ), OceanPackRealSignals(height, offsetZX));
        _SpectrumTexture[uint3(id.xy, 2u * layer + 1u)] =
            float4(OceanPackRealSignals(slopeX, slopeZ), OceanPackRealSignals(offsetXX, offsetZZ));
        if (layer == 0u)
        {
            _VariationMask[id.xy] = float4(initial.x, 0.0f, 0.0f, 0.0f);
        }
    }
}
