//
//  FileVirtualTextureDataSource.cpp
//  GNXEngine
//

#include "VirtualTexture/FileVirtualTextureDataSource.h"
#include "Runtime/AssetManager/include/AssetManager.h"
#include "Runtime/BaseLib/include/Crc32Code.h"
#include "Runtime/BaseLib/include/FileUtil.h"
#include "Runtime/BaseLib/include/LogService.h"
#include "Runtime/ImageCodec/include/ImageDecoder.h"
#include <algorithm>
#include <cstring>
#include <vector>

NS_RENDERSYSTEM_BEGIN

namespace
{

// Some platform decoders return a full-size bitmap even for a truncated PNG.
// Validate the tile before decoding so a damaged page never becomes resident.
bool IsCompletePngTile(const std::vector<uint8_t>& bytes)
{
    auto read32 = [](const uint8_t* p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    };
    const auto* data = bytes.data();
    if (bytes.size() < 33 ||
        read32(data + 8) != 13 || std::memcmp(data + 12, "IHDR", 4) != 0 ||
        read32(data + 16) != read32(data + 20) || data[24] > 8)
        return false;

    bool hasPixels = false;
    for (size_t offset = 8; bytes.size() - offset >= 12;)
    {
        const uint32_t length = read32(data + offset);
        const auto* type = data + offset + 4;
        if (length > 0x7fffffffu || length > bytes.size() - offset - 12 ||
            baselib::Calculate_CRC32(type, length + 4) != read32(type + 4 + length))
            return false;
        if (std::memcmp(type, "IDAT", 4) == 0 && length)
            hasPixels = true;
        if (std::memcmp(type, "IEND", 4) == 0)
            return hasPixels && length == 0;
        offset += length + 12;
    }
    return false;
}

/// 把解码后的 8 位通道统一转换为 RGBA8（虚拟纹理 atlas 的固定格式）。
/// 返回空 vector 表示格式不支持或数据非法。
std::vector<uint8_t> ConvertToRGBA8(const imagecodec::VImage& image)
{
    const uint32_t width  = image.GetWidth();
    const uint32_t height = image.GetHeight();
    const uint32_t bpp    = image.GetBytesPerPixels();
    const uint8_t* src    = image.GetImageData();
    const uint32_t srcRow = image.GetBytesPerRow();

    if (!src || !width || width != height || !bpp || bpp > 4 || image.GetFormat() == imagecodec::FORMAT_GRAY16)
    {
        return {};
    }

    std::vector<uint8_t> out(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y)
    {
        const uint8_t* s = src + static_cast<size_t>(y) * srcRow;
        uint8_t* d = out.data() + static_cast<size_t>(y) * width * 4u;

        for (uint32_t x = 0; x < width; ++x)
        {
            switch (bpp)
            {
                case 4:
                    d[x * 4 + 0] = s[x * 4 + 0];
                    d[x * 4 + 1] = s[x * 4 + 1];
                    d[x * 4 + 2] = s[x * 4 + 2];
                    d[x * 4 + 3] = s[x * 4 + 3];
                    break;
                case 3:
                    d[x * 4 + 0] = s[x * 3 + 0];
                    d[x * 4 + 1] = s[x * 3 + 1];
                    d[x * 4 + 2] = s[x * 3 + 2];
                    d[x * 4 + 3] = 255;
                    break;
                case 2:
                    d[x * 4 + 0] = s[x * 2 + 0];
                    d[x * 4 + 1] = s[x * 2 + 0];
                    d[x * 4 + 2] = s[x * 2 + 0];
                    d[x * 4 + 3] = s[x * 2 + 1];
                    break;
                case 1:
                    d[x * 4 + 0] = s[x];
                    d[x * 4 + 1] = s[x];
                    d[x * 4 + 2] = s[x];
                    d[x * 4 + 3] = 255;
                    break;
                default:
                    return {};
            }
        }
    }

    return out;
}

} // namespace

FileVirtualTextureDataSource::FileVirtualTextureDataSource(std::string basePath, 
                                                           std::string extension)
    : mBasePath(std::move(basePath))
    , mExtension(std::move(extension))
{
#if GNX_OS_IOS || GNX_OS_ANDROID
    // SDL loads paths relative to the packaged asset directory.
    std::replace(mBasePath.begin(), mBasePath.end(), '\\', '/');
    if (const auto pos = mBasePath.find("data_asset/"); pos != std::string::npos)
        mBasePath.erase(0, pos + sizeof("data_asset/") - 1);
#endif
    // 确保 basePath 末尾有路径分隔符
    if (!mBasePath.empty() && mBasePath.back() != '/' && mBasePath.back() != '\\')
    {
        mBasePath += '/';
    }

    // 统一扩展名格式：允许调用方传 "png" 或 ".png"，内部统一带上点号
    if (!mExtension.empty() && mExtension.front() != '.')
    {
        mExtension.insert(mExtension.begin(), '.');
    }
}

std::string FileVirtualTextureDataSource::BuildTilePath(const PageRequest& page) const
{
    // 约定：{basePath}/{mipLevel}_{pageX}_{pageY}{ext}
    // 与 vtile 离线切图产出的文件名一致（例如 "0_3_5.png" 表示 mip0 的 (3,5)）。
    std::string path = mBasePath;
    path += std::to_string(page.mipLevel);
    path += '_';
    path += std::to_string(page.pageX);
    path += '_';
    path += std::to_string(page.pageY);
    path += mExtension;
    return path;
}

std::future<std::vector<uint8_t>> FileVirtualTextureDataSource::RequestTile(const PageRequest& page)
{
    return std::async(std::launch::async, [path = BuildTilePath(page)]() -> std::vector<uint8_t>
    {
#if GNX_OS_IOS || GNX_OS_ANDROID
        std::vector<uint8_t> bytes;
        AssetManager::AssetManager::LoadResource(path, bytes);
#else
        const auto bytes = baselib::FileUtil::ReadBinaryFile(path);
#endif
        imagecodec::VImage image;
        const bool isPng = bytes.size() >= 8 && std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8) == 0;
        if (bytes.empty() || (isPng ? !IsCompletePngTile(bytes) : path.ends_with(".png")) ||
            !imagecodec::ImageDecoder::DecodeMemory(bytes.data(), bytes.size(), &image))
        {
            LOG_WARN("VT: could not load tile: %s", path.c_str());
            return {};
        }

        return ConvertToRGBA8(image);
    });
}

NS_RENDERSYSTEM_END
