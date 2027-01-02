// This calculation must agree on both sides of a cluster replacement.
struct Instance
{
    float4x4 M;
    float4 Scale; // x bounds the world-space stretch, including non-uniform scales
};

StructuredBuffer<Instance> Instances;

#define INFINITE_ERROR asfloat(0x7f800000u)

// Accumulate homogeneous transforms in a fixed order on both sides of a cut.
float4 TransformPoint(float3 v, float4x4 m)
{
    return mad(v.x, m[0], mad(v.y, m[1], mad(v.z, m[2], m[3])));
}

float ProjectLODError(float4 sphere, float error, Instance inst)
{
    if (error == 0.0)
        return 0.0;
    if (asuint(error) == 0x7f800000u)
        return INFINITE_ERROR; // virtual parent of the coarsest level

    float4 world = TransformPoint(sphere.xyz, inst.M);
    float3 center = TransformPoint(world.xyz, MATRIX_V).xyz;
    float z = -center.z;
    float radius = sphere.w * inst.Scale.x;
    float nearest = z - radius;
    if (nearest <= _ProjectionParams.y)
        return INFINITE_ERROR; // no finite perspective bound across the near plane

    // Rationalize cos(beta+gamma) to avoid subtracting two nearly equal terms
    // for off-axis spheres close to the camera.
    float xy2 = dot(center.xy, center.xy);
    float zzMinusRR = nearest * (z + radius);
    float cosAlpha = zzMinusRR / (z * sqrt(xy2 + zzMinusRR) + radius * sqrt(xy2));
    float focalPixels = 0.5 * _ScreenParams.x * abs(MATRIX_NoJitterP[0][0]);
    float pixels = focalPixels * (error * inst.Scale.x) / (nearest * cosAlpha);
    return pixels;
}
