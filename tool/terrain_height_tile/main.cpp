#include "terrain/TerrainHeightTileFormat.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#include <stb_image.h>

namespace fs = std::filesystem;

int main(int argc, char** argv)
{
    try
    {
        if (argc == 2 && std::string_view(argv[1]) == "--help")
        {
            std::cout << "Usage: terrain_height_tile <16-bit-grayscale.png> <output-dir> [tile-cells=512]\n";
            return 0;
        }
        if (argc < 3 || argc > 4)
            throw std::runtime_error("expected input, output directory and optional tile size (see --help)");

        const fs::path source(argv[1]);
        const fs::path output(argv[2]);
#ifdef _WIN32
        auto* input = _wfopen(source.c_str(), L"rb");
#else
        auto* input = std::fopen(source.c_str(), "rb");
#endif
        std::unique_ptr<FILE, decltype(&std::fclose)> file(input, &std::fclose);
        int width = 0, height = 0, channels = 0;
        if (!file || !stbi_info_from_file(file.get(), &width, &height, &channels) ||
            channels != 1 || !stbi_is_16_bit_from_file(file.get()) || width < 2 || width != height)
            throw std::runtime_error("expected a square 16-bit grayscale PNG");

        terrainheight::Layout layout;
        layout.cells = static_cast<uint32_t>(width - 1);
        layout.tileCells = 512;
        if (argc == 4)
        {
            size_t parsed = 0;
            const auto cells = std::stoul(argv[3], &parsed);
            if (parsed != std::string_view(argv[3]).size() || cells > 512)
                throw std::runtime_error("invalid tile size");
            layout.tileCells = static_cast<uint32_t>(cells);
        }
        if (!layout.IsValid())
            throw std::runtime_error("expected a power-of-two cell count and 8 to 512 cells per tile");

        std::unique_ptr<uint16_t, decltype(&stbi_image_free)> pixels(
            stbi_load_from_file_16(file.get(), &width, &height, &channels, 1), &stbi_image_free);
        if (!pixels)
            throw std::runtime_error("failed to decode heightmap");
        const auto* samples = pixels.get();
        const auto [minValue, maxValue] = std::minmax_element(samples, samples + size_t(width) * height);
        layout.minHeight = *minValue;
        layout.maxHeight = *maxValue;

        fs::create_directories(output);
        const auto manifest = output / terrainheight::ManifestName;
        if (fs::exists(manifest))
            throw std::runtime_error("output already contains a height pyramid; choose a new directory");

        const int side = int(layout.TileSide());
        const int cells = int(layout.tileCells);
        std::vector<uint8_t> bytes(size_t(side) * side * 2);
        size_t count = 0;
        for (uint32_t mip = 0; mip <= layout.LastMip(); ++mip)
        {
            const int mipCells = int(layout.cells >> mip);
            const int pageCount = mipCells / cells;
            const int stride = 1 << mip;
            std::cout << "LOD " << mip << ": " << pageCount << 'x' << pageCount << " pages" << std::endl;
            for (int y = 0; y < pageCount; ++y)
            {
                for (int x = 0; x < pageCount; ++x)
                {
                    auto* dest = bytes.data();
                    for (int j = 0; j < side; ++j)
                    {
                        const int sy = std::clamp(y * cells + j - 1, 0, mipCells) * stride;
                        const auto* row = samples + size_t(sy) * width;
                        for (int i = 0; i < side; ++i)
                        {
                            const int sx = std::clamp(x * cells + i - 1, 0, mipCells) * stride;
                            const uint16_t sample = row[sx];
                            *dest++ = uint8_t(sample);
                            *dest++ = uint8_t(sample >> 8);
                        }
                    }
                    const fs::path path = output / terrainheight::TileName(mip, x, y);
                    std::ofstream tile(path, std::ios::binary);
                    tile.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                    tile.close();
                    if (!tile)
                        throw std::runtime_error("could not write " + path.string());
                    ++count;
                }
            }
        }

        const auto temporaryManifest = output / "height_tiles.tmp";
        std::ofstream metadata(temporaryManifest);
        metadata << terrainheight::Magic << '\n' << layout.cells << ' ' << layout.tileCells << ' '
                 << layout.minHeight << ' ' << layout.maxHeight << '\n';
        metadata.close();
        if (!metadata)
            throw std::runtime_error("could not write the height pyramid manifest");
        fs::rename(temporaryManifest, manifest);
        std::cout << "Wrote " << count << " pages (" << side << 'x' << side << ", R16) to " << output << '\n';
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "terrain_height_tile: " << error.what() << '\n';
        return 1;
    }
}
