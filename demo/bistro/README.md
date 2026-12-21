# Bistro Demo

The desktop `bistro` target bakes the original Amazon Lumberyard Bistro FBX files into GNXEngine assets. The exterior opens on the café entrance and Vespa.

Run these commands from the repository root on Windows.

```powershell
cmake --build build --config Release --target bistro
$scene = 'D:\work\scene\Bistro_v5_2\Bistro_v5_2'
.\build\Release\bistro.exe --bake $scene

$env:GNX_RENDER_BACKEND = 'dx12'
.\build\Release\bistro.exe BistroExterior

$env:GNX_RENDER_BACKEND = 'vulkan'
.\build\Release\bistro.exe BistroInterior
```

The bake writes `.meshasset` geometry and scene manifests under `data_asset/bistro/Scenes`. The manifests preserve the original FBX node names, parent-child relationships, local matrices, and mesh and material references. The demo recreates the tree as GNXEngine scene nodes. Once baked, the source FBX files are only needed for rebaking.

The same command converts the source textures to `.texture` and bakes the bundled HDR into a skybox and IBL textures. It retains the DDS mip chain and compressed blocks, with single-texel BC5 normal maps stored as RGBA8 for DX12.

Run without arguments to open the exterior. A baked scene name such as `BistroInterior_Wine` or a `.scene.json` path selects another scene. Append `eyeX eyeY eyeZ targetX targetY targetZ` to override the default camera.

Foliage uses alpha masking. Glass and the wine variant use the engine's raster materials and do not reproduce Falcor's refraction or volume absorption.

Amazon Lumberyard Bistro © 2017 Amazon Lumberyard, distributed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). [NVIDIA ORCA asset and visual reference](https://developer.nvidia.com/orca/amazon-lumberyard-bistro).
