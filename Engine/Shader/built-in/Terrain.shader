//
//  Terrain.shader
//  GNXEngine
//
//  Terrain G-buffer pass shader.
//  VS reads PatchMeta SSBO (via SV_InstanceID) and samples heightmap texture
//  to compute world-space vertex positions and normals.
//  PS outputs the 5 G-buffer render targets for deferred lighting.
//

#ifndef GNX_ENGINE_TERRAIN_BASEPASS_HLSL
#define GNX_ENGINE_TERRAIN_BASEPASS_HLSL

#include "GNXEngineVariables.hlsl"
#include "GBufferCommon.hlsl"
#include "TerrainCommon.hlsl"

//=============================================================================
// Resources
//=============================================================================
StructuredBuffer<PatchMeta> gPatchMeta;
Texture2D<float> gHeightmap;
SamplerState gHeightmapSam;

#include "TerrainColor.hlsl"

//=============================================================================
// Vertex shader
//=============================================================================
struct VertexInput
{
    float3 position : POSITION;
    uint   instanceID : SV_InstanceID;
};

struct VertexOutput
{
    float4 position    : SV_POSITION;
    float3 normal      : NORMAL;
    float2 texCoord    : TEXCOORD0;
    float4 prevClipPos : TEXCOORD1;
    float4 clipPos     : TEXCOORD2;
};

VertexOutput VS(VertexInput input)
{
    PatchMeta meta = gPatchMeta[input.instanceID];

    // Compute world XZ from template local position + PatchMeta
    float2 worldXZ = TerrainPatchXZ(meta, input.position.xz);
    float worldX = worldXZ.x;
    float worldZ = worldXZ.y;

    // Sample heightmap: convert world XZ to UV [0,1]
    float u = (worldX + _HalfWorldSize) / _WorldSize;
    float v = (worldZ + _HalfWorldSize) / _WorldSize;
    float height = TerrainPatchHeight(gHeightmap, gHeightmapSam, meta, input.position.xz, float2(u, v));
    float worldY = height;  // heightmap already stores world-space Y

    float3 computedNormal = TerrainPatchNormal(gHeightmap, gHeightmapSam, meta, input.position.xz, float2(u, v));

    // Transform to clip space
    float4 worldPos = float4(worldX, worldY, worldZ, 1.0);
    float4 clipPos = mul(worldPos, MATRIX_VP);

    // Previous frame clip position (for motion vectors, terrain is static)
    float4 prevClipPos = mul(worldPos, MATRIX_PrevVP);

    // Material UV: Use the same mapping logic as heightmap for consistent texture mapping
    float2 materialUV = float2((worldX + _HalfWorldSize) / _WorldSize, 
                              (worldZ + _HalfWorldSize) / _WorldSize) * _UVTileScale;

    VertexOutput output;
    output.position    = clipPos;
    output.normal      = computedNormal;
    output.clipPos     = clipPos;
    output.texCoord    = materialUV;
    output.prevClipPos = prevClipPos;
    return output;
}

//=============================================================================
// Pixel shader
//=============================================================================
struct FragmentOutput
{
    float4 outRT0 : SV_TARGET0;   // Scene color (emissive)
    float4 outRT1 : SV_TARGET1;   // Normal + roughness
    float4 outRT2 : SV_TARGET2;   // Metallic + Specular + Roughness + ShadingModel
    float4 outRT3 : SV_TARGET3;   // BaseColor + AO
    float4 outRT4 : SV_TARGET4;   // Motion Vector
};

FragmentOutput PS(VertexOutput input)
{
    float3 normal = normalize(input.normal);

    // Sample diffuse texture only
    float4 baseColor = TerrainColor(input.texCoord);

    // Use default material properties since we only have diffuse map
    float metallic = 0.0f;
    float roughness = 0.5f;
    float ao = 1.0f;
    float3 emissive = float3(0.0, 0.0, 0.0);

    FragmentOutput output;

    // RT0: Scene Color (emissive)
    output.outRT0 = float4(emissive.rgb, 1.0f);

    // RT1: Normal (octahedral encoded) + roughness
    normal = EncodeNormalOctahedron(normalize(normal));
    output.outRT1 = float4(normal, roughness);

    // RT2: Metallic + Specular + Roughness + ShadingModel
    uint lastComponent = (10 << 4) | (1);
    output.outRT2 = float4(metallic, 0.5f, roughness, float(lastComponent) / 255.0f);

    // RT3: BaseColor + AO
    output.outRT3 = float4(baseColor.rgb, ao);

    // RT4: Motion Vector (NDC-space offset)
    output.outRT4 = float4(TerrainMotionVector(input.clipPos, input.prevClipPos), 0.0, 0.0);

    return output;
}

#endif // GNX_ENGINE_TERRAIN_BASEPASS_HLSL
