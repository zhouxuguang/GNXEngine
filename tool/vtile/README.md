# vtile

GNXEngine 的 C++ 虚拟纹理切片工具，移植自 [shlomnissan/vtile](https://github.com/shlomnissan/vtile/tree/56928be8ebe7703e486ed23e0538e6c1eb113b70)。工具使用仓库自带的图像编解码库，支持每通道 8 位的 PNG、JPEG、BMP 和 TGA。

```sh
cmake -S . -B build
cmake --build build --config Release --target vtile
build/Release/vtile --help
```

以上命令按 Xcode 等多配置生成器的输出路径编写。单配置生成器的可执行文件位于 `build/vtile`，Windows 的可执行文件带 `.exe` 后缀。

输出文件沿用输入扩展名和 `{prefix}{lod}_{x}_{y}` 命名，原点在左上。默认滤镜为 `box`，还支持 `nearest` 和 `bilinear`。生成下一层 mip 时先对整幅图像降采样，再切出完整的页面，直到下一层任一轴不足一页。输入尺寸应能被对应的页宽和页高整除。用于 GNXEngine VT 时，建议让两轴页数都是 2 的幂，以便每一级完整覆盖纹理。

页边框从同级 mip 的相邻像素取样，在整幅图的外边缘做 clamp。输出目录默认是 `tiles`，重复生成会替换同名文件。

## 16K 地形实验

```sh
build/Release/vtile -i data_asset/terrain_assets/ps_texture_16k.png \
  --tile-w 512 --tile-h 512 --padding 2 \
  -o data_asset/terrain_assets/vt_pages_16k

cmake --build build --config Debug --target virtualtexture
GNX_VT_TERRAIN_16K=1 build/Debug/virtualtexture
```

16384×16384 的颜色贴图生成 6 级 mip，共 1365 张 516×516 PNG。VT 示例用同一地形的 `ps_height_1k.png` 生成预览网格，并从这些 PNG 按需加载颜色页。滚轮拉近地形可以在面板中观察反馈和上传计数。

[Terrain Demo](../terrain_height_tile/README.md) 默认同时流式加载这套颜色页和 16K 高度页，无需设置 `GNX_VT_TERRAIN_16K`。
