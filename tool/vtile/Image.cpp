#include "Image.h"

#include <cstdio>
#include <fstream>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <system_error>

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include <miniz.h>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#include <stb_image.h>

namespace
{
unsigned char* CompressPng(unsigned char* data, int size, int* compressedSize, int level)
{
    mz_ulong capacity = mz_compressBound(size);
    auto* compressed = static_cast<unsigned char*>(std::malloc(capacity));
    if (compressed && mz_compress2(compressed, &capacity, data, size, level) == MZ_OK)
    {
        *compressedSize = static_cast<int>(capacity);
        return compressed;
    }
    std::free(compressed);
    return nullptr;
}

void WriteBytes(void* context, void* bytes, int size)
{
    static_cast<std::ofstream*>(context)->write(static_cast<const char*>(bytes), size);
}
}

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO
#define STBIW_ZLIB_COMPRESS CompressPng
#include <stb_image_write.h>

namespace vtile
{
Format OutputFormat(const std::filesystem::path& extension)
{
    auto ext = extension.string();
    for (char& c : ext)
    {
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    }
    if (ext == ".png") return Format::Png;
    if (ext == ".jpg" || ext == ".jpeg") return Format::Jpeg;
    if (ext == ".bmp") return Format::Bmp;
    if (ext == ".tga") return Format::Tga;
    throw std::runtime_error("expected a .png, .jpg, .jpeg, .bmp or .tga input");
}

Image ReadImage(const std::filesystem::path& path)
{
#ifdef _WIN32
    std::unique_ptr<FILE, decltype(&std::fclose)> file(_wfopen(path.c_str(), L"rb"), std::fclose);
#else
    std::unique_ptr<FILE, decltype(&std::fclose)> file(std::fopen(path.c_str(), "rb"), std::fclose);
#endif
    if (!file)
        throw std::runtime_error("could not open " + path.string());
    if (stbi_is_16_bit_from_file(file.get()))
        throw std::runtime_error("expected an 8-bit image: " + path.string());

    Image image{0, 0, 0, {nullptr, std::free}};
    image.pixels.reset(stbi_load_from_file(file.get(), &image.width, &image.height, &image.channels, 0));
    if (!image.pixels)
        throw std::runtime_error("could not decode " + path.string() + ": " + stbi_failure_reason());
    return image;
}

Image AllocateImage(int width, int height, int channels)
{
    // stb uses signed int dimensions and byte counts, including padding in its PNG rows.
    if (width <= 0 || height <= 0 || (int64_t{width} * channels + 1) >
        std::numeric_limits<int>::max() / height)
        throw std::runtime_error("image dimensions exceed the codec limit");

    auto* pixels = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(width) * height * channels));
    if (!pixels)
        throw std::bad_alloc();
    return {width, height, channels, {pixels, std::free}};
}

void WriteImage(const std::filesystem::path& path, const Image& image, Format format)
{
    const int width = image.width;
    const int height = image.height;
    const int channels = image.channels;
    const auto* pixels = image.pixels.get();
    std::ofstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("could not open output file " + path.string());

    int ok = 0;
    switch (format)
    {
        case Format::Png:
            stbi_write_png_compression_level = 4;
            ok = stbi_write_png_to_func(WriteBytes, &file, width, height, channels, pixels, image.Stride());
            break;
        case Format::Jpeg:
            ok = stbi_write_jpg_to_func(WriteBytes, &file, width, height, channels, pixels, 75);
            break;
        case Format::Bmp:
            ok = stbi_write_bmp_to_func(WriteBytes, &file, width, height, channels, pixels);
            break;
        case Format::Tga:
            ok = stbi_write_tga_to_func(WriteBytes, &file, width, height, channels, pixels);
            break;
    }
    file.close();
    if (!ok || !file)
    {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        throw std::runtime_error("could not write " + path.string());
    }
}
}
