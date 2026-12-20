// C++ port of vtile by Shlomi Nissan. See LICENSE for the upstream MIT notice.
#include "Image.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using vtile::Image;

namespace
{
enum class Filter { Nearest, Box, Bilinear };

constexpr auto Usage =
    "Usage: vtile -i <image> --tile-w <pixels> --tile-h <pixels> [options]\n"
    "  -i, --input <path>       Input PNG, JPEG, BMP or TGA (8-bit channels)\n"
    "  -o, --output-dir <path>  Output directory [tiles]\n"
    "  -p, --padding <pixels>   Border on all sides [0]\n"
    "      --filter <filter>    nearest, box or bilinear [box]\n"
    "      --prefix <text>      Prefix for lod_x_y filenames\n"
    "  -h, --help               Show this help\n";

struct Options
{
    fs::path input;
    fs::path output = "tiles";
    int tileWidth = 0;
    int tileHeight = 0;
    int padding = 0;
    std::string prefix;
    std::string filter = "box";
    bool help = false;
};

int ParseInt(std::string_view text, std::string_view option)
{
    int result = 0;
    const auto end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, result);
    if (error != std::errc{} || ptr != end)
        throw std::runtime_error("invalid integer for " + std::string(option));
    return result;
}

Options ParseOptions(int argc, char** argv)
{
    Options options;
    for (int i = 1; i < argc; ++i)
    {
        std::string_view arg(argv[i]);
        const auto equals = arg.find('=');
        const auto name = arg.substr(0, equals);
        if (arg == "-h" || arg == "--help")
        {
            options.help = true;
            return options;
        }

        const auto value = [&]() -> std::string_view
        {
            if (equals != std::string_view::npos)
                return arg.substr(equals + 1);
            if (++i == argc || std::string_view(argv[i]).starts_with("--"))
                throw std::runtime_error("missing value for " + std::string(name));
            return argv[i];
        };

        if (name == "-i" || name == "--input") options.input = value();
        else if (name == "-o" || name == "--output-dir") options.output = value();
        else if (name == "--tile-w") options.tileWidth = ParseInt(value(), name);
        else if (name == "--tile-h") options.tileHeight = ParseInt(value(), name);
        else if (name == "-p" || name == "--padding") options.padding = ParseInt(value(), name);
        else if (name == "--prefix") options.prefix = value();
        else if (name == "--filter") options.filter = value();
        else throw std::runtime_error("unknown option " + std::string(arg));
    }

    if (options.input.empty() || options.output.empty() || options.tileWidth <= 0 || options.tileHeight <= 0)
        throw std::runtime_error("specify an input, a nonempty output directory and positive tile dimensions");
    if (options.padding < 0)
        throw std::runtime_error("padding must be non-negative");
    if (options.prefix.find_first_of("/\\:") != std::string::npos)
        throw std::runtime_error("prefix must be part of a filename");
    return options;
}

Filter ParseFilter(std::string_view name)
{
    if (name == "nearest") return Filter::Nearest;
    if (name == "box") return Filter::Box;
    if (name == "bilinear") return Filter::Bilinear;
    throw std::runtime_error("filter must be nearest, box or bilinear");
}

// Each horizontal span is contiguous except where it extends beyond the mip edges.
void CopyTile(const Image& source, Image& tile, int baseX, int baseY)
{
    const int x = std::max(baseX, 0);
    const int left = x - baseX;
    const int middle = std::min(tile.width - left, source.width - x);
    const int channels = source.channels;
    for (int y = 0; y < tile.height; ++y)
    {
        const auto* row = source.Row(std::clamp(baseY + y, 0, source.height - 1));
        auto* out = tile.Row(y);
        for (int i = 0; i < left; ++i, out += channels)
            std::memcpy(out, row, channels);
        std::memcpy(out, row + x * channels, middle * channels);
        out += middle * channels;
        for (int i = left + middle; i < tile.width; ++i, out += channels)
            std::memcpy(out, row + (source.width - 1) * channels, channels);
    }
}

// Halving an axis needs at most six taps, including odd input dimensions.
constexpr int WeightBits = 22;
constexpr int WeightOne = 1 << WeightBits;
struct Kernel
{
    int first = 0;
    int count = 0;
    std::array<int, 6> weights{};
};

std::vector<Kernel> BuildKernels(int size, int halfSize, Filter filter)
{
    const double scale = double(size) / halfSize;
    const double support = (filter == Filter::Box ? 0.5 : 1.0) * scale;
    std::vector<Kernel> kernels(halfSize);
    double nearestCenter = scale / 2;
    for (int i = 0; i < halfSize; ++i, nearestCenter += scale)
    {
        auto& kernel = kernels[i];
        if (filter == Filter::Nearest)
        {
            kernel.first = static_cast<int>(nearestCenter);
            kernel.count = 1;
            kernel.weights[0] = WeightOne;
            continue;
        }

        const double center = (i + 0.5) * scale;
        kernel.first = std::max(0, static_cast<int>(center - support + 0.5));
        kernel.count = std::min(size, static_cast<int>(center + support + 0.5)) - kernel.first;
        std::array<double, 6> weights{};
        double sum = 0;
        for (int j = 0; j < kernel.count; ++j)
        {
            const double distance = (kernel.first + j + 0.5 - center) / scale;
            weights[j] = filter == Filter::Box ? (distance > -0.5 && distance <= 0.5)
                                                : std::max(0.0, 1.0 - std::abs(distance));
            sum += weights[j];
        }
        for (int j = 0; j < kernel.count; ++j)
            kernel.weights[j] = static_cast<int>(weights[j] / sum * WeightOne + 0.5);
    }
    return kernels;
}

void ConvertAlpha(Image& image, bool premultiply)
{
    const int colorChannels = image.channels - 1;
    for (int y = 0; y < image.height; ++y)
    {
        auto* pixel = image.Row(y);
        for (int x = 0; x < image.width; ++x, pixel += image.channels)
        {
            const int alpha = pixel[colorChannels];
            for (int c = 0; c < colorChannels; ++c)
            {
                if (premultiply)
                    pixel[c] = (pixel[c] * alpha + 127) / 255;
                else if (alpha != 0)
                    pixel[c] = std::min(255, pixel[c] * 255 / alpha);
            }
        }
    }
}

Image Downsample(Image& image, Filter filter)
{
    const int width = image.width / 2;
    const int height = image.height / 2;
    const int channels = image.channels;
    const bool filterAlpha = filter != Filter::Nearest && channels % 2 == 0;
    if (filterAlpha)
        ConvertAlpha(image, true);

    auto horizontal = vtile::AllocateImage(width, image.height, channels);
    const auto columns = BuildKernels(image.width, width, filter);
    for (int y = 0; y < image.height; ++y)
    {
        auto* out = horizontal.Row(y);
        for (const auto& kernel : columns)
        {
            const auto* in = image.Row(y) + kernel.first * channels;
            for (int c = 0; c < channels; ++c)
            {
                int sum = WeightOne / 2;
                for (int j = 0; j < kernel.count; ++j)
                    sum += kernel.weights[j] * in[j * channels + c];
                *out++ = sum >> WeightBits;
            }
        }
    }
    image.pixels.reset();

    auto result = vtile::AllocateImage(width, height, channels);
    const auto rows = BuildKernels(image.height, height, filter);
    for (int y = 0; y < height; ++y)
    {
        const auto& kernel = rows[y];
        const auto* in = horizontal.Row(kernel.first);
        auto* out = result.Row(y);
        for (int x = 0; x < result.Stride(); ++x)
        {
            int sum = WeightOne / 2;
            for (int j = 0; j < kernel.count; ++j)
                sum += kernel.weights[j] * in[static_cast<size_t>(j) * horizontal.Stride() + x];
            out[x] = sum >> WeightBits;
        }
    }
    if (filterAlpha)
        ConvertAlpha(result, false);
    return result;
}

void GenerateTiles(const Options& options)
{
    const auto filter = ParseFilter(options.filter);
    const auto extension = options.input.extension();
    const auto format = vtile::OutputFormat(extension);
    auto image = vtile::ReadImage(options.input);
    if (image.width % options.tileWidth || image.height % options.tileHeight)
        throw std::runtime_error("each input dimension must be divisible by its tile dimension");

    const int64_t width = options.tileWidth + 2LL * options.padding;
    const int64_t height = options.tileHeight + 2LL * options.padding;
    const auto sizeLimit = (format == vtile::Format::Tga || format == vtile::Format::Jpeg)
        ? 65535 : std::numeric_limits<int>::max();
    if (width > sizeLimit || height > sizeLimit)
        throw std::runtime_error("padded tile dimensions exceed the output format limit");
    auto tile = vtile::AllocateImage(static_cast<int>(width), static_cast<int>(height), image.channels);
    fs::create_directories(options.output);

    std::cout << options.input << ' ' << image.width << 'x' << image.height << '\n'
              << "Tile " << options.tileWidth << 'x' << options.tileHeight
              << ", padding " << options.padding << ", filter " << options.filter << '\n';

    size_t total = 0;
    for (int lod = 0; ; ++lod)
    {
        const int tilesX = image.width / options.tileWidth;
        const int tilesY = image.height / options.tileHeight;
        std::cout << "LOD " << lod << " (" << image.width << 'x' << image.height << "): "
                  << tilesX << 'x' << tilesY << " tiles" << std::endl;
        for (int y = 0; y < tilesY; ++y)
        {
            for (int x = 0; x < tilesX; ++x)
            {
                const auto name = options.prefix + std::to_string(lod) + '_' + std::to_string(x) + '_' + std::to_string(y);
                auto filename = fs::path(name);
                filename += extension;
                const auto path = options.output / filename;
                std::error_code ignored;
                if (fs::equivalent(options.input, path, ignored))
                    throw std::runtime_error("output tile would overwrite the input image");
                CopyTile(image, tile, x * options.tileWidth - options.padding, y * options.tileHeight - options.padding);
                vtile::WriteImage(path, tile, format);
                ++total;
            }
        }
        if (image.width / 2 < options.tileWidth || image.height / 2 < options.tileHeight)
            break;
        image = Downsample(image, filter);
    }
    std::cout << "Wrote " << total << " tiles to " << fs::absolute(options.output) << '\n';
}
}

int main(int argc, char** argv)
{
    try
    {
        const auto options = ParseOptions(argc, argv);
        if (options.help)
            std::cout << Usage;
        else
            GenerateTiles(options);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "vtile: " << error.what() << '\n';
        return 1;
    }
}
