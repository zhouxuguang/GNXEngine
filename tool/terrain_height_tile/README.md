# Terrain height tiles

`terrain_height_tile` 把 16 位灰度 PNG 烘焙为 GNXEngine 地形的高度页。输入每边是 `2ⁿ + 1` 个采样点。默认每页覆盖 512×512 个格子，含共享端点和四周各一格的相邻采样，文件实际尺寸为 515×515。每个 `{mip}_{x}_{y}.r16` 文件按行存储小端 `uint16_t`，左上角为原点。`height_tiles.txt` 记录源图格子数、页宽和原图高度上下界。

每粗一级沿两个方向从原图隔点取样，保留最外一行和一列。相同世界位置在不同层的原始高度完全一致。细块与粗块交界时，细块边缘的奇数顶点与前一个偶数顶点重合，让两侧共用同一条边。CPU 高度查询按拼接后的三角形插值。

```sh
cmake -S . -B build
cmake --build build --config Release --target terrain_height_tile vtile
build/Release/terrain_height_tile data_asset/terrain_assets/ps_height_16k.png \
  data_asset/terrain_assets/height_pages_16k
build/Release/vtile -i data_asset/terrain_assets/ps_texture_16k.png \
  --tile-w 512 --tile-h 512 --padding 2 \
  -o data_asset/terrain_assets/vt_pages_16k
cmake --build build --config Debug --target terrain shader_compile
bash tools/compile_shaders.sh macos
build/Debug/terrain
```

如果已经生成了两套页面，可以跳过切片步骤。Terrain Demo 默认同时使用 16K 高度页和颜色页。它们都以左上角为原点，各有 6 层和独立的 64 页缓存。

四叉树按地块的顶点间距请求高度页。高度根页常驻，子页缺失或尚在加载时继续绘制父块。颜色页由 GPU 反馈请求，每页包含 512×512 个颜色像素和四周各 2 像素边框。最粗两层共 5 页在首次绘制前加载，缺少细节页时逐层向上查找。某套数据的根页不可用时，只有对应通道退回 1K 整图。

可单独设置 `GNX_TERRAIN_HEIGHT_VT=0` 或 `GNX_TERRAIN_COLOR_VT=0` 切换到 1K 整图。设置 `GNX_TERRAIN_GPU_CULL=1` 使用 Compute 剔除。
