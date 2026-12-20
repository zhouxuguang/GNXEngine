#pragma once

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>

namespace vtile
{
enum class Format { Png, Jpeg, Bmp, Tga };

struct Image
{
    int width;
    int height;
    int channels;
    std::unique_ptr<uint8_t, decltype(&std::free)> pixels;

    int Stride() const { return width * channels; }
    uint8_t* Row(int y) { return pixels.get() + static_cast<size_t>(y) * Stride(); }
    const uint8_t* Row(int y) const { return pixels.get() + static_cast<size_t>(y) * Stride(); }
};

Format OutputFormat(const std::filesystem::path& extension);
Image ReadImage(const std::filesystem::path& path);
Image AllocateImage(int width, int height, int channels);
void WriteImage(const std::filesystem::path& path, const Image& image, Format format);
}
