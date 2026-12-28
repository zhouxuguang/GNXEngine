# Bistro Demo

The desktop `bistro` target bakes the original Amazon Lumberyard Bistro FBX files into GNXEngine assets. By default the demo plays a night camera tour of the exterior first, then runs the original exterior → interior camera flow at the original camera speed, holding on the final frame.

### Exterior night view

`BistroExteriorNight` opens with a 15-second camera tour. The camera descends from the string lights over the left terrace, passes the Vespa and entrance at street level, then follows the flower boxes toward the archway. It rises past the balcony and settles on a wide view of the corner. Pass `BistroExteriorNight` to play only the night exterior, or `--static BistroExteriorNight ...` to inspect a custom view at night.

The night scene reuses the baked exterior geometry with lighting tuned against the ORCA Bistro Night reference. The scene uses warm local lights and dim ambient fill. Near-white lamp cores, tighter sign lighting, subtle window emission and fill above the awnings preserve the storefront's contrast. The sun casts an orthographic shadow map by day. At night three spotlights cast perspective shadows over the Vespa, entrance planters and left terrace. The Vespa light sits in front of the awning so the upper fill still lights the sign. The terrace light starts below the opaque globe to keep the fixture from blocking its own light.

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

The daytime `BistroExterior` uses a `SkyAtmosphere` component driven by the scene's directional sun. Rayleigh and Mie scattering produce the sky gradient, a halo around the sun and subtle distance haze. The baked cubemaps supply material IBL. Press `F3` to compare the procedural atmosphere with the baked sky. Set `BISTRO_ATMOS_ALTITUDE` (metres), `BISTRO_ATMOS_AEROSOL` or `BISTRO_ATMOS_EXPOSURE` before launch to tune the preset.

The bake writes `.meshasset` geometry and scene manifests under `data_asset/bistro/Scenes`. The manifests preserve the original FBX node names, parent-child relationships, local matrices, and mesh and material references. The demo recreates the tree as GNXEngine scene nodes. Once baked, the source FBX files are only needed for rebaking.

The same command converts the source textures to `.texture` and bakes the bundled HDR into a skybox and IBL textures. It retains the DDS mip chain and compressed blocks, with single-texel BC5 normal maps stored as RGBA8 for DX12.

If the scene was baked before the lighting fix, rerun `bistro --bake <Bistro directory>` once. The FBX directional light supplies direct sunlight. For the bundled HDR, the IBL bake scales RGB together when the largest linear component exceeds 32, so samples hitting the solar disk no longer create bright spots in the diffuse and specular maps. The skybox keeps the original HDR. The bake records the limit in `env_ibl.settings` to detect older cached maps.

Pass a baked scene name or a `.scene.json` path to play just that scene. Use `--static` before the scene name for manual camera controls. Append `eyeX eyeY eyeZ targetX targetY targetZ` to select a custom view. Rebake scenes created before camera playback was added.

### Fixture lighting

The demo locates bulbs and panels on the transformed meshes. The exterior has 64 colored string bulbs, 37 amber lanterns, globes and downlights, 27 white spotlights and the FBX sun (plus awning and wall-lantern fill lights at night, when the sun is omitted). Both interiors have 17 local lights. The four dining pendants use the original FBX light positions when available, with wide downward cones to approximate their shades. The other lights follow the bar pendants, ceiling fans, wall lamps and menu bulb. Local ranges and brightness are tuned to the ORCA images. Set `GNX_DISABLE_SHADOW=1` to compare the same light positions, cone angles and intensities with shadows disabled.

Opaque surfaces and transparent glass share the [clustered light grid](../../doc/RenderingPipeline.md#67-分簇延迟光照clustered-deferred-lighting). Each fragment selects lights using its screen tile and its own view depth. Starting at the near plane, each doubling of view depth spans 16 slices. Set `GNX_CLUSTERED_LIGHTING=0` before launch to check the same scene with all lights evaluated per fragment. Rebuilding the `bistro` target updates both shaders without rebaking the scene.

Wine bakes preserve the FBX emission color, including the untextured `Lightbulb`. The demo applies the `BistroInterior_Wine.pyscene` multiplier of 1000 once, before scene exposure. Older Wine manifests use the original material colors as defaults.

### Interior drinks

ORCA supplies two interiors with different glass placements. When both manifests are present, `BistroInterior` uses the complete geometry and materials from `BistroInterior_Wine` in the original interior's coordinate system, keeping its camera track and four pendant light positions. Selecting `BistroInterior_Wine` directly preserves the variant's own scale and camera. Existing bakes with both scenes work without reimporting the FBX files. If the wine manifest is missing, the demo loads the original interior with empty glasses. Run `--bake` on the full Bistro directory to include the drinks.

Use this view to inspect the red and white wine and the water glasses at the table.

```powershell
.\build\Release\bistro.exe --static BistroInterior 4.13 1.465 -0.88 4.65 1.362 -0.855
```

Foliage uses alpha masking. Glass and drinks use forward PBR shading with Weighted Blended Order-Independent Transparency (McGuire & Bavoil 2013). The indices of refraction and RGB absorption coefficients come from `BistroInterior_Wine.pyscene`. Absorption uses the distance between entry and exit faces for closed liquids and an estimated 8 mm per surface for open bottle meshes. Screen-space refraction offsets the opaque background using estimated travel distances. It approximates overlapping glass, liquid and ice without tracing nested interfaces.

FXAA is enabled by default. Press `F2` to toggle it during camera playback or in a manual view.
Screen-space reflections (SSR) use half-resolution tracing and bilinear upsampling for full-resolution composition. Set `GNX_SSR_REFERENCE=1` to compare with full-resolution tracing and a longer ray budget.
The ImGui overlay shows the active RHI backend, FPS, and average frame time.

Amazon Lumberyard Bistro © 2017 Amazon Lumberyard, distributed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). [NVIDIA ORCA asset and visual reference](https://developer.nvidia.com/orca/amazon-lumberyard-bistro).
