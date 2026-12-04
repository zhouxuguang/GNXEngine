#include "OceanFFT_Butterfly.hlsl"

[numthreads(OCEAN_FFT_SIZE, 1, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    OceanTransformLine(id.yx, id.x, id.z);
}
