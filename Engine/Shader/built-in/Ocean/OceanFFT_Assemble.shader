#include "OceanFFT_Common.hlsl"

Texture2DArray<float4> _SpectrumTexture;
Texture2D<float4> _VariationInput;
Texture2DArray<float4> _PreviousDisplacement;
OCEAN_RGBA16F RWTexture2D<float4> _VariationMask;
OCEAN_RGBA16F RWTexture2DArray<float4> _DisplacementTexture;
OCEAN_RG16F RWTexture2DArray<float2> _SlopeTexture;

[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    float centeredSign = ((id.x + id.y) & 1u) == 0u ? 1.0f : -1.0f;
    float2 choppiness = _FFTBandParameters.zw;
    float foamDecay = exp(-_FoamParameters.y);

    for (uint layer = 0; layer < OCEAN_FFT_CASCADES; ++layer)
    {
        float4 displacement = _SpectrumTexture.Load(int4(id.xy, 2u * layer, 0)) * centeredSign;
        float4 slope = _SpectrumTexture.Load(int4(id.xy, 2u * layer + 1u, 0)) * centeredSign;
        float2 compression = 1.0f + choppiness * slope.zw;
        float jacobian = compression.x * compression.y - choppiness.x * choppiness.y * displacement.w * displacement.w;
        jacobian = pow(saturate(jacobian), _FoamParameters.w);

        float3 offset = float3(displacement.x * choppiness.x, displacement.z, displacement.y * choppiness.y);
        float2 surfaceSlope = slope.xy / (1.0f + abs(choppiness * slope.zw));

        uint3 coordinate = uint3(id.xy, layer);
        float foamSource = _FoamParameters.z * max(0.0f, _FoamParameters.x - jacobian);
        float foam = foamSource;
        if (_FFTControl.z != 0u)
        {
            // Solve the recurrence at a fixed wave phase, including its clamp.
            foam = min(foamSource / (1.0f - foamDecay), 1.0f + foamSource);
        }
        else if (_FFTControl.y == 0u)
        {
            foam += saturate(_PreviousDisplacement.Load(int4(coordinate, 0)).w * foamDecay);
        }

        _DisplacementTexture[coordinate] = float4(offset, foam);
        _SlopeTexture[coordinate] = surfaceSlope;
    }
    _VariationMask[id.xy] = _VariationInput.Load(int3(id.xy, 0)) * centeredSign;
}
