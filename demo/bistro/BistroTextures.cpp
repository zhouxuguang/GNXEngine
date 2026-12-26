#include "BistroTextures.h"

#include "Runtime/AssetManager/include/AssetContainerWriter.h"
#include "Runtime/AssetManager/include/TextureMessageUtil.h"
#include "Runtime/AssetProcess/include/EnvironmentAssetBaker.h"
#include "Runtime/AssetProcess/include/ModelAssetPackager.h"
#include "Runtime/BaseLib/include/FileUtil.h"
#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>

namespace fs = std::filesystem;

namespace
{
uint32_t ReadU32(const uint8_t* bytes)
{
    return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
           (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}

void AppendU32(std::vector<uint8_t>& bytes, uint32_t value)
{
    for (int shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<uint8_t>(value >> shift));
}

bool IsColor(const std::string& name)
{
    return name.ends_with("_BaseColor") || name.ends_with("_Emissive");
}

// The Bistro archive uses legacy 2D DDS files with BC1, BC3 or BC5 blocks.
// Store the existing mip chain in the engine's TextureMessage/KTX1 container.
bool BakeDDS(const fs::path& input, const fs::path& output)
{
    const auto dds = baselib::FileUtil::ReadBinaryFile(input.string());
    constexpr size_t headerSize = 128;
    if (dds.size() < headerSize || std::memcmp(dds.data(), "DDS ", 4) != 0 ||
        ReadU32(dds.data() + 4) != 124 || ReadU32(dds.data() + 76) != 32 ||
        ReadU32(dds.data() + 112) != 0)
        return false;

    const uint32_t width = ReadU32(dds.data() + 16);
    const uint32_t height = ReadU32(dds.data() + 12);
    const uint32_t levels = std::max(1u, ReadU32(dds.data() + 28));
    if (width == 0 || height == 0 || levels > std::bit_width(std::max(width, height)))
        return false;

    const bool srgb = IsColor(input.stem().string());
    const std::string fourCC(reinterpret_cast<const char*>(dds.data() + 84), 4);
    uint32_t format;
    uint32_t baseFormat;
    uint32_t blockBytes;
    if (fourCC == "DXT1")
    {
        format = srgb ? 0x8C4C : 0x83F0; // BC1 RGB
        baseFormat = 0x1907; // GL_RGB
        blockBytes = 8;
    }
    else if (fourCC == "DXT5")
    {
        format = srgb ? 0x8C4F : 0x83F3; // BC3 RGBA
        baseFormat = 0x1908; // GL_RGBA
        blockBytes = 16;
    }
    else if (fourCC == "ATI2")
    {
        format = 0x8DBD; // BC5 UNORM
        baseFormat = 0x8227; // GL_RG
        blockBytes = 16;
    }
    else
    {
        return false;
    }

    // D3D12 requires a block-aligned base extent for BC textures. These
    // single-texel BC5 maps are constants, so decode only their first texel.
    const bool singleNormal = fourCC == "ATI2" && width == 1 && height == 1;
    if (singleNormal && dds.size() < headerSize + 16)
        return false;
    if (singleNormal)
    {
        format = 0x8058; // GL_RGBA8
        baseFormat = 0x1908; // GL_RGBA
    }
    std::vector<uint8_t> ktx = {0xAB, 'K', 'T', 'X', ' ', '1', '1', 0xBB, 13, 10, 26, 10};
    ktx.reserve(dds.size() + 4 * levels);
    for (const uint32_t value : {0x04030201u, singleNormal ? 0x1401u : 0u,
                                 1u, singleNormal ? baseFormat : 0u, format, baseFormat,
                                 width, height, 0u, 0u, 1u, levels, 0u})
        AppendU32(ktx, value);

    size_t offset = headerSize;
    if (singleNormal)
    {
        const auto decode = [](const uint8_t* block) -> uint8_t
        {
            const unsigned int code = block[2] & 7;
            if (code < 2)
                return block[code];
            if (block[0] > block[1])
                return static_cast<uint8_t>(((8 - code) * block[0] + (code - 1) * block[1]) / 7);
            if (code < 6)
                return static_cast<uint8_t>(((6 - code) * block[0] + (code - 1) * block[1]) / 5);
            return code == 6 ? 0 : 255;
        };
        AppendU32(ktx, 4);
        ktx.insert(ktx.end(), {decode(dds.data() + offset), decode(dds.data() + offset + 8), 0, 255});
    }
    for (uint32_t level = 0; !singleNormal && level < levels; ++level)
    {
        const size_t blocksX = (size_t(std::max(1u, width >> level)) + 3) / 4;
        const size_t blocksY = (size_t(std::max(1u, height >> level)) + 3) / 4;
        const size_t size = blocksX * blocksY * blockBytes;
        if (size > UINT32_MAX || size > dds.size() - offset)
            return false;
        AppendU32(ktx, static_cast<uint32_t>(size));
        ktx.insert(ktx.end(), dds.begin() + offset, dds.begin() + offset + size);
        offset += size;
    }

    const auto message = AssetManager::TextureMessageUtil::EncodeTextureMessage(
        ktx.data(), static_cast<uint32_t>(ktx.size()));
    return message && AssetManager::AssetContainerWriter::WriteAssetFile(
        output.string(), AssetManager::AssetType::Texture, input.stem().string(),
        message->data(), message->size(), AssetManager::AssetFileFlags::COMPRESSED);
}
}

bool BakeBistroAssets(const fs::path& source, const fs::path& output)
{
    if (!fs::is_directory(source / "Textures"))
    {
        std::cerr << "Bistro texture directory not found: " << source << '\n';
        return false;
    }

    unsigned int count = 0;
    for (const auto& entry : fs::recursive_directory_iterator(source / "Textures"))
    {
        if (!entry.is_regular_file())
            continue;
        const fs::path input = entry.path();
        auto extension = input.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (extension != ".dds" && extension != ".tga")
            continue;
        fs::path destination = output / fs::relative(input, source);
        destination.replace_extension(extension == ".dds" ? ".texture" : ".tga.texture");
        if (fs::exists(destination) && fs::last_write_time(destination) >= fs::last_write_time(input))
        {
            ++count;
            continue;
        }

        using AssetProcess::ModelAssetPackager;
        using AssetProcess::TextureMapType;
        const auto type = IsColor(input.stem().string()) ? TextureMapType::Albedo : TextureMapType::Orm;
        fs::path temporary = destination;
        temporary += ".tmp";
        const bool success = extension == ".dds" ? BakeDDS(input, temporary)
            : ModelAssetPackager::Pack2DTextureFromFile(input.string(), temporary.string(), type);
        if (!success)
        {
            std::cerr << "Bistro texture conversion failed: " << input << '\n';
            return false;
        }
        fs::rename(temporary, destination);
        ++count;
    }
    if (!count)
    {
        std::cerr << "No Bistro source textures found in " << source << '\n';
        return false;
    }
    std::cout << "Bistro textures ready: " << count << " in " << output << '\n';

    const auto hdr = (source / "san_giuseppe_bridge_4k.hdr").string();
    using AssetProcess::EnvironmentAssetBaker;
    if (!fs::exists(output / "sky.texture") &&
        !EnvironmentAssetBaker::PackEnvironmentCubemapFromHDR(hdr, (output / "sky.texture").string()))
    {
        std::cerr << "Bistro skybox bake failed: " << hdr << '\n';
        return false;
    }

    // 直射阳光已由 FBX 方向光和阴影贴图表示。此 HDR 中只有太阳附近的
    // RGB 峰值超过 32（最高约 97000），仅在 IBL 卷积的输入中限制这部分能量。
    constexpr float maxRadiance = 32.0f;
    const auto settings = output / "env_ibl.settings";
    float cachedLimit = 0.0f;
    if (std::ifstream(settings) >> cachedLimit && cachedLimit == maxRadiance &&
        fs::last_write_time(settings) >= fs::last_write_time(hdr) &&
        fs::exists(output / "env_irradiance.texture") && fs::exists(output / "env_prefilter.texture") &&
        fs::exists(output / "env_brdfLUT.texture"))
        return true;

    // 旧烘焙没有记录上限，首次 --bake 必须更新已有的两张环境光贴图。
    fs::remove(settings);
    if (!EnvironmentAssetBaker::BakeIBLFromHDR(hdr, (output / "env").string(), 128, 256, maxRadiance))
    {
        std::cerr << "Bistro environment lighting bake failed: " << hdr << '\n';
        return false;
    }
    std::ofstream(settings) << maxRadiance << '\n';
    return true;
}
