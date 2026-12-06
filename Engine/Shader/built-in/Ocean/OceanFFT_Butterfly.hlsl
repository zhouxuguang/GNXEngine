#ifndef GNX_OCEAN_FFT_BUTTERFLY_INCLUDED
#define GNX_OCEAN_FFT_BUTTERFLY_INCLUDED

#include "OceanFFT_Common.hlsl"

Texture2DArray<float4> _SpectrumInput;
Texture2D<float4> _VariationInput;
OCEAN_RGBA16F RWTexture2DArray<float4> _SpectrumOutput;
OCEAN_RGBA16F RWTexture2D<float4> _VariationOutput;

groupshared float4 OceanFFTScratch[2][OCEAN_FFT_SIZE];

void OceanTransformLine(uint2 coordinate, uint sampleIndex, uint layer)
{
    if (layer == OCEAN_FFT_SPECTRUM_LAYERS)
    {
        OceanFFTScratch[0][sampleIndex] = _VariationInput.Load(int3(coordinate, 0));
    }
    else
    {
        OceanFFTScratch[0][sampleIndex] = _SpectrumInput.Load(int4(coordinate, layer, 0));
    }
    GroupMemoryBarrierWithGroupSync();

    // Stockham's autosort FFT keeps one complete line within the thread group.
    // Positive twiddle angles produce the unnormalized inverse transform.
    [unroll]
    for (uint stage = 0u; stage < OCEAN_FFT_STAGES; ++stage)
    {
        uint halfSpan = uint(OCEAN_FFT_SIZE) >> (stage + 1u);
        uint twiddleIndex = sampleIndex & ~(halfSpan - 1u);
        uint first = (twiddleIndex + sampleIndex) % OCEAN_FFT_SIZE;
        uint inputBank = stage & 1u;
        float2 twiddle;
        sincos(OceanTwoPi / OCEAN_FFT_SIZE * float(twiddleIndex), twiddle.y, twiddle.x);
        float4 even = OceanFFTScratch[inputBank][first];
        float4 odd = OceanFFTScratch[inputBank][first + halfSpan];
        OceanFFTScratch[inputBank ^ 1u][sampleIndex] = even
            + float4(OceanComplexMultiply(twiddle, odd.xy), OceanComplexMultiply(twiddle, odd.zw));
        GroupMemoryBarrierWithGroupSync();
    }

    float4 result = OceanFFTScratch[OCEAN_FFT_STAGES & 1u][sampleIndex];
    if (layer == OCEAN_FFT_SPECTRUM_LAYERS)
    {
        _VariationOutput[coordinate] = result;
    }
    else
    {
        _SpectrumOutput[uint3(coordinate, layer)] = result;
    }
}

#endif
