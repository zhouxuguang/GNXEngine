//
//  MTLRenderDefine.h
//  GNXEngine
//
//  Created by zhouxuguang on 2022/8/27.
//

#ifndef GNX_ENGINE_RENDERDEFINE_INCLUDE_H
#define GNX_ENGINE_RENDERDEFINE_INCLUDE_H

#include "RenderDefine.h"
#include "TextureFormat.h"
#include "Runtime/BaseLib/include/BaseLib.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <CoreFoundation/CoreFoundation.h>
#include <TargetConditionals.h>

NAMESPACE_RENDERCORE_BEGIN

inline MTLPixelFormat ConvertTextureFormatToMetal(uint32_t textureFormat)
{
    switch (textureFormat)
    {
        case kTexFormatAlpha8:
            return MTLPixelFormatA8Unorm;
            
        case kTexFormatLuma:
            return MTLPixelFormatA8Unorm;
            
        case kTexFormatRGBA4444:
            return MTLPixelFormatABGR4Unorm;
            
        case kTexFormatRGBA5551:
            return MTLPixelFormatBGR5A1Unorm;
            
        case kTexFormatRGB565:
            return MTLPixelFormatB5G6R5Unorm;

        case kTexFormatAlphaLum16:
            return MTLPixelFormatRG8Unorm;

        case kTexFormatRGBA8:
            return MTLPixelFormatRGBA8Unorm;
            
        case kTexFormatRGB24:
            return MTLPixelFormatRGBA8Unorm;
         
//srgb
        case kTexFormatSRGB8:
            return MTLPixelFormatRGBA8Unorm_sRGB;
            
        case kTexFormatSRGB8_ALPHA8:
            return MTLPixelFormatRGBA8Unorm_sRGB;
            
        case kTexR10G10B10A2:
            return MTLPixelFormatRGB10A2Unorm;
            
        case kTexFormatDepth16:
            return MTLPixelFormatDepth16Unorm;
            
        case kTexFormatDepth24:
            return MTLPixelFormatInvalid;
            
        case kTexFormatDepth32Float:
            return MTLPixelFormatDepth32Float;
            
        case kTexFormatDepth16Stencil8:
        {
#if GNX_OS_MACOS
            // MTLPixelFormatDepth16Unorm_Stencil8 需要 macOS 10.15+
            if (@available(macos 10.15, *))
            {
                return MTLPixelFormatDepth24Unorm_Stencil8;
            }
            else
            {
                return MTLPixelFormatInvalid;
            }
#else
            // iOS 不支持 Depth16Unorm_Stencil8，使用 Depth32Float_Stencil8 代替
            return MTLPixelFormatDepth32Float_Stencil8;
#endif
        }

        case kTexFormatDepth24Stencil8:
        {
#if GNX_OS_MACOS
            if (@available(macos 10.11, *)) 
            {
                return MTLPixelFormatDepth24Unorm_Stencil8;
            }
            else
            {
                return MTLPixelFormatInvalid;
            }
#else
            // iOS 不支持 Depth24Unorm_Stencil8，使用 Depth32Float_Stencil8 代替
            return MTLPixelFormatDepth32Float_Stencil8;
#endif
        }
            
        case kTexFormatDepth32FloatStencil8:
            return MTLPixelFormatDepth32Float_Stencil8;
            
        case kTexFormatRGBA16Float:
            return MTLPixelFormatRGBA16Float;
            
        case kTexFormatRG16Float:
            return MTLPixelFormatRG16Float;
            
        case kTexFormatRGBA32Float:
            return MTLPixelFormatRGBA32Float;
            
        //ETC2
        case kTexFormatEAC_R:
            return MTLPixelFormatEAC_R11Unorm;
            
        case kTexFormatEAC_R_SIGNED:
            return MTLPixelFormatEAC_R11Snorm;
            
        case kTexFormatEAC_RG:
            return MTLPixelFormatEAC_RG11Unorm;
            
        case kTexFormatEAC_RG_SIGNED:
            return MTLPixelFormatEAC_RG11Snorm;
            
        case kTexFormatETC2_RGB:
            return MTLPixelFormatETC2_RGB8;
            
        case kTexFormatETC2_SRGB:
            return MTLPixelFormatETC2_RGB8_sRGB;
            
        case kTexFormatETC2_RGBA1:
            return MTLPixelFormatETC2_RGB8A1;
            
        case kTexFormatETC2_SRGBA1:
            return MTLPixelFormatETC2_RGB8A1_sRGB;
            
        case kTexFormatETC2_RGBA8:
            return MTLPixelFormatEAC_RGBA8;
            
        case kTexFormatETC2_SRGBA8:
            return MTLPixelFormatEAC_RGBA8_sRGB;
            
        case kTexFormatETC1_RGB:
            return MTLPixelFormatInvalid;
            
        // dxt
        case kTexFormatDXT1_RGB:
            return MTLPixelFormatBC1_RGBA;
            
        case kTexFormatDXT1_SRGB:
            return MTLPixelFormatBC1_RGBA_sRGB;

        // BC6H / BC7 —— 仅 macOS 支持（Apple Silicon/AMD/Intel GPU 均支持 BC 压缩）。
        // iOS 用 ASTC/ETC2，不支持 BC6H/BC7，返回 Invalid 由上层回退。
        //
        // ⚠️ BC6H 分 SFLOAT / UFLOAT 两种解码模式，编码不兼容：
        //    kTexFormatBC6H_UFLOAT ← GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT(0x8E8F,
        //    HDR RGB32Float 打包默认) → MTLPixelFormatBC6H_RGBUfloat
        //    kTexFormatBC6H_SFLOAT ← GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT(0x8E8E)
        //    → MTLPixelFormatBC6H_RGBFloat
        //    映射错会花屏/噪声。
#if GNX_OS_MACOS
        case kTexFormatDXT5_RGB:
            return MTLPixelFormatBC3_RGBA;
        case kTexFormatDXT5_SRGB:
            return MTLPixelFormatBC3_RGBA_sRGB;
        case kTexFormatBC5_UNorm:
            return MTLPixelFormatBC5_RGUnorm;
        // kTexFormatBC6H(兼容别名) == kTexFormatBC6H_UFLOAT，无需单独 case
        case kTexFormatBC6H_UFLOAT:
            return MTLPixelFormatBC6H_RGBUfloat;

        case kTexFormatBC6H_SFLOAT:
            return MTLPixelFormatBC6H_RGBFloat;

        case kTexFormatBC7_RGB:
            return MTLPixelFormatBC7_RGBAUnorm;

        case kTexFormatBC7_SRGB:
            return MTLPixelFormatBC7_RGBAUnorm_sRGB;
#else
        case kTexFormatBC6H_UFLOAT:
        case kTexFormatBC6H_SFLOAT:
        case kTexFormatBC7_RGB:
        case kTexFormatBC7_SRGB:
            return MTLPixelFormatInvalid;
#endif

        case kTexFormatR32Float:
            return MTLPixelFormatR32Float;
            
        case kTexFormatR32Uint:
            return MTLPixelFormatR32Uint;
            
        case kTexFormatR32Sint:
            return MTLPixelFormatR32Sint;
            
        case kTexFormatRG32Uint:
            return MTLPixelFormatRG32Uint;
            
        case kTexFormatRG32Sint:
            return MTLPixelFormatRG32Sint;
            
        case kTexFormatRG32Float:
            return MTLPixelFormatRG32Float;

        // 8-bit integer formats
        case kTexFormatR8Uint:
            return MTLPixelFormatR8Uint;

        case kTexFormatRG8Uint:
            return MTLPixelFormatRG8Uint;

        case kTexFormatRGBA8Uint:
            return MTLPixelFormatRGBA8Uint;

        case kTexFormatR8Sint:
            return MTLPixelFormatR8Sint;

        case kTexFormatRG8Sint:
            return MTLPixelFormatRG8Sint;

        case kTexFormatRGBA8Sint:
            return MTLPixelFormatRGBA8Sint;

        // 16-bit integer formats
        case kTexFormatR16Uint:
            return MTLPixelFormatR16Uint;

        case kTexFormatRG16Uint:
            return MTLPixelFormatRG16Uint;

        case kTexFormatRGBA16Uint:
            return MTLPixelFormatRGBA16Uint;

        case kTexFormatR16Sint:
            return MTLPixelFormatR16Sint;

        case kTexFormatRG16Sint:
            return MTLPixelFormatRG16Sint;

        case kTexFormatRGBA16Sint:
            return MTLPixelFormatRGBA16Sint;

        // ---- ASTC LDR（sRGB / UNORM）----
        // Metal 像素格式：LDR = 线性(UNORM)，sRGB = sRGB 解码。
        // ASTC 仅 Apple GPU 原生支持（Apple Silicon / iOS）；Intel/AMD macOS 返回
        // 的 MTLPixelFormat 存在但无硬件解码，实际可用性由设备特性查询决定。
        case kTexFormatASTC_4x4_SRGB:    return MTLPixelFormatASTC_4x4_sRGB;
        case kTexFormatASTC_4x4_UNORM:   return MTLPixelFormatASTC_4x4_LDR;
        case kTexFormatASTC_5x4_SRGB:    return MTLPixelFormatASTC_5x4_sRGB;
        case kTexFormatASTC_5x4_UNORM:   return MTLPixelFormatASTC_5x4_LDR;
        case kTexFormatASTC_5x5_SRGB:    return MTLPixelFormatASTC_5x5_sRGB;
        case kTexFormatASTC_5x5_UNORM:   return MTLPixelFormatASTC_5x5_LDR;
        case kTexFormatASTC_6x5_SRGB:    return MTLPixelFormatASTC_6x5_sRGB;
        case kTexFormatASTC_6x5_UNORM:   return MTLPixelFormatASTC_6x5_LDR;
        case kTexFormatASTC_6x6_SRGB:    return MTLPixelFormatASTC_6x6_sRGB;
        case kTexFormatASTC_6x6_UNORM:   return MTLPixelFormatASTC_6x6_LDR;
        case kTexFormatASTC_8x5_SRGB:    return MTLPixelFormatASTC_8x5_sRGB;
        case kTexFormatASTC_8x5_UNORM:   return MTLPixelFormatASTC_8x5_LDR;
        case kTexFormatASTC_8x6_SRGB:    return MTLPixelFormatASTC_8x6_sRGB;
        case kTexFormatASTC_8x6_UNORM:   return MTLPixelFormatASTC_8x6_LDR;
        case kTexFormatASTC_8x8_SRGB:    return MTLPixelFormatASTC_8x8_sRGB;
        case kTexFormatASTC_8x8_UNORM:   return MTLPixelFormatASTC_8x8_LDR;
        case kTexFormatASTC_10x5_SRGB:   return MTLPixelFormatASTC_10x5_sRGB;
        case kTexFormatASTC_10x5_UNORM:  return MTLPixelFormatASTC_10x5_LDR;
        case kTexFormatASTC_10x6_SRGB:   return MTLPixelFormatASTC_10x6_sRGB;
        case kTexFormatASTC_10x6_UNORM:  return MTLPixelFormatASTC_10x6_LDR;
        case kTexFormatASTC_10x8_SRGB:   return MTLPixelFormatASTC_10x8_sRGB;
        case kTexFormatASTC_10x8_UNORM:  return MTLPixelFormatASTC_10x8_LDR;
        case kTexFormatASTC_10x10_SRGB:  return MTLPixelFormatASTC_10x10_sRGB;
        case kTexFormatASTC_10x10_UNORM: return MTLPixelFormatASTC_10x10_LDR;
        case kTexFormatASTC_12x10_SRGB:  return MTLPixelFormatASTC_12x10_sRGB;
        case kTexFormatASTC_12x10_UNORM: return MTLPixelFormatASTC_12x10_LDR;
        case kTexFormatASTC_12x12_SRGB:  return MTLPixelFormatASTC_12x12_sRGB;
        case kTexFormatASTC_12x12_UNORM: return MTLPixelFormatASTC_12x12_LDR;

        default:
            return MTLPixelFormatInvalid;
    }
}

inline MTLTextureUsage ConvertTextureUsageToMetal(TextureUsage textureUsage)
{
    // Memoryless 不是 MTLTextureUsage 的有效位（它对应 MTLStorageModeMemoryless），
    // 转成 MTL 前剔除，避免把非法位传给 Metal。
    const uint32_t metalBits = static_cast<uint32_t>(textureUsage) &
                               ~static_cast<uint32_t>(TextureUsage::TextureUsageMemoryless);
    return (MTLTextureUsage)metalBits;
}

inline bool HasRenderTargetFlag(MTLTextureUsage textureUsage)
{
    return (textureUsage & MTLTextureUsageRenderTarget) == MTLTextureUsageRenderTarget;
}

inline bool HasMemorylessFlag(TextureUsage textureUsage)
{
    return (textureUsage & TextureUsage::TextureUsageMemoryless) != TextureUsage::TextureUsageUnknown;
}

struct FrameBufferFormat
{
    std::vector<MTLPixelFormat> colorFormats;
    MTLPixelFormat depthFormat;
    MTLPixelFormat stencilFormat;
};

#if GNX_OS_MACOS
    #if __MAC_OS_X_VERSION_MAX_ALLOWED >= 130000
        #define SUPPORTED_NEW_REFLECT 1
    #endif
#elif GNX_OS_IOS
    #if __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_16_0
        #define SUPPORTED_NEW_REFLECT 1
    #endif
#endif

// ============================================================================
// Metal Binary Archive (.metalar) support
//   Requires: macOS 11+ (Big Sur) or iOS 14+
//   SDK header: API_AVAILABLE(macos(11.0), ios(14.0))
//   Note: Even when SDK supports it, the actual runtime availability is checked
//   via @available() at call sites.
// ============================================================================
#if GNX_OS_MACOS
    #if __MAC_OS_X_VERSION_MAX_ALLOWED >= 110000
        #define SUPPORTED_BINARY_ARCHIVE 1
    #endif
#elif GNX_OS_IOS
    #if __IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_14_0
        #define SUPPORTED_BINARY_ARCHIVE 1
    #endif
#endif

NAMESPACE_RENDERCORE_END

#endif /* GNX_ENGINE_RENDERDEFINE_INCLUDE_H */
