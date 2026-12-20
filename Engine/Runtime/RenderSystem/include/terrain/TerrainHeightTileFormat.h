#pragma once

#include <bit>
#include <cstdint>
#include <istream>
#include <string>

namespace terrainheight
{
inline constexpr const char* ManifestName = "height_tiles.txt";
inline constexpr const char* Magic = "GNX_HEIGHT_TILES_V1";

struct Layout
{
    uint32_t cells = 0;
    uint32_t tileCells = 0;
    uint32_t minHeight = 0;
    uint32_t maxHeight = 0;

    bool IsValid() const
    {
        return std::has_single_bit(cells) && cells <= 16384 &&
            std::has_single_bit(tileCells) && tileCells >= 8 && tileCells <= 512 &&
            tileCells <= cells && minHeight <= maxHeight && maxHeight <= 65535;
    }

    // The page includes both endpoint samples and a one-sample gutter on each side.
    uint32_t TileSide() const { return tileCells + 3; }
    uint32_t LastMip() const { return std::countr_zero(cells / tileCells); }
};

inline std::string TileName(uint32_t mip, uint32_t x, uint32_t y)
{
    return std::to_string(mip) + '_' + std::to_string(x) + '_' + std::to_string(y) + ".r16";
}

inline bool ReadLayout(std::istream& input, Layout& layout)
{
    std::string magic;
    return (input >> magic >> layout.cells >> layout.tileCells >> layout.minHeight >> layout.maxHeight) &&
        magic == Magic && layout.IsValid();
}
}
