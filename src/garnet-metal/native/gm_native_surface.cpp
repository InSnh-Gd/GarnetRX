/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_surface.cpp - Direct Mesa ac_compute_surface / libaddrlib and
 * ac_descriptors implementation for GFX12 surfaces, SQ_IMG_RSRC / SQ_IMG_SAMP
 * descriptors, and Tier-2 global descriptor heaps.
 */
#include "gm_native_surface.h"
#include "gm_native_mem.h"

#if __has_include("garnet_mesa_abi_flags.h")
#include "garnet_mesa_abi_flags.h"
#endif

#include "amd/addrlib/inc/addrinterface.h"
#include "amd/addrlib/inc/addrtypes.h"
#include "amd/common/ac_descriptors.h"
#include "amd/common/ac_gpu_info.h"
#include "amd/common/ac_surface.h"
#include "amd/common/amdgfxregs.h"
#include "drm-uapi/amdgpu_drm.h"
#include "drm-uapi/drm_fourcc.h"
#include "util/format/u_format.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace gm::native {

namespace {

constexpr uint8_t kSwX = static_cast<uint8_t>(PIPE_SWIZZLE_X);
constexpr uint8_t kSwY = static_cast<uint8_t>(PIPE_SWIZZLE_Y);
constexpr uint8_t kSwZ = static_cast<uint8_t>(PIPE_SWIZZLE_Z);
constexpr uint8_t kSwW = static_cast<uint8_t>(PIPE_SWIZZLE_W);
constexpr uint8_t kSw0 = static_cast<uint8_t>(PIPE_SWIZZLE_0);
constexpr uint8_t kSw1 = static_cast<uint8_t>(PIPE_SWIZZLE_1);

constexpr PixelFormatInfo kPixelFormatTable[] = {
    /* 8-bit single channel */
    {PixelFormat::A8Unorm, PIPE_FORMAT_A8_UNORM, PIPE_FORMAT_A8_UNORM, 1, 1, 1, 1, false, false, false, false, {kSw0, kSw0, kSw0, kSwX}},
    {PixelFormat::R8Unorm, PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_R8_UNORM, 1, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R8Unorm_sRGB, PIPE_FORMAT_R8_SRGB, PIPE_FORMAT_R8_SRGB, 1, 1, 1, 1, true, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R8Snorm, PIPE_FORMAT_R8_SNORM, PIPE_FORMAT_R8_SNORM, 1, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R8Uint, PIPE_FORMAT_R8_UINT, PIPE_FORMAT_R8_UINT, 1, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R8Sint, PIPE_FORMAT_R8_SINT, PIPE_FORMAT_R8_SINT, 1, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},

    /* 16-bit single / 8-bit dual channel */
    {PixelFormat::R16Unorm, PIPE_FORMAT_R16_UNORM, PIPE_FORMAT_R16_UNORM, 2, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R16Snorm, PIPE_FORMAT_R16_SNORM, PIPE_FORMAT_R16_SNORM, 2, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R16Uint, PIPE_FORMAT_R16_UINT, PIPE_FORMAT_R16_UINT, 2, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R16Sint, PIPE_FORMAT_R16_SINT, PIPE_FORMAT_R16_SINT, 2, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R16Float, PIPE_FORMAT_R16_FLOAT, PIPE_FORMAT_R16_FLOAT, 2, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},

    {PixelFormat::RG8Unorm, PIPE_FORMAT_R8G8_UNORM, PIPE_FORMAT_R8G8_UNORM, 2, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG8Unorm_sRGB, PIPE_FORMAT_R8G8_SRGB, PIPE_FORMAT_R8G8_SRGB, 2, 1, 1, 2, true, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG8Snorm, PIPE_FORMAT_R8G8_SNORM, PIPE_FORMAT_R8G8_SNORM, 2, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG8Uint, PIPE_FORMAT_R8G8_UINT, PIPE_FORMAT_R8G8_UINT, 2, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG8Sint, PIPE_FORMAT_R8G8_SINT, PIPE_FORMAT_R8G8_SINT, 2, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},

    /* 32-bit single / 16-bit dual / 8-bit quad / packed 32-bit */
    {PixelFormat::R32Uint, PIPE_FORMAT_R32_UINT, PIPE_FORMAT_R32_UINT, 4, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R32Sint, PIPE_FORMAT_R32_SINT, PIPE_FORMAT_R32_SINT, 4, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::R32Float, PIPE_FORMAT_R32_FLOAT, PIPE_FORMAT_R32_FLOAT, 4, 1, 1, 1, false, false, false, false, {kSwX, kSw0, kSw0, kSw1}},

    {PixelFormat::RG16Unorm, PIPE_FORMAT_R16G16_UNORM, PIPE_FORMAT_R16G16_UNORM, 4, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG16Snorm, PIPE_FORMAT_R16G16_SNORM, PIPE_FORMAT_R16G16_SNORM, 4, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG16Uint, PIPE_FORMAT_R16G16_UINT, PIPE_FORMAT_R16G16_UINT, 4, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG16Sint, PIPE_FORMAT_R16G16_SINT, PIPE_FORMAT_R16G16_SINT, 4, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG16Float, PIPE_FORMAT_R16G16_FLOAT, PIPE_FORMAT_R16G16_FLOAT, 4, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},

    {PixelFormat::RGBA8Unorm, PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_R8G8B8A8_UNORM, 4, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA8Unorm_sRGB, PIPE_FORMAT_R8G8B8A8_SRGB, PIPE_FORMAT_R8G8B8A8_SRGB, 4, 1, 1, 4, true, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA8Snorm, PIPE_FORMAT_R8G8B8A8_SNORM, PIPE_FORMAT_R8G8B8A8_SNORM, 4, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA8Uint, PIPE_FORMAT_R8G8B8A8_UINT, PIPE_FORMAT_R8G8B8A8_UINT, 4, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA8Sint, PIPE_FORMAT_R8G8B8A8_SINT, PIPE_FORMAT_R8G8B8A8_SINT, 4, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},

    {PixelFormat::BGRA8Unorm, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM, 4, 1, 1, 4, false, false, false, false, {kSwZ, kSwY, kSwX, kSwW}},
    {PixelFormat::BGRA8Unorm_sRGB, PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_FORMAT_B8G8R8A8_SRGB, 4, 1, 1, 4, true, false, false, false, {kSwZ, kSwY, kSwX, kSwW}},

    {PixelFormat::RGB10A2Unorm, PIPE_FORMAT_R10G10B10A2_UNORM, PIPE_FORMAT_R10G10B10A2_UNORM, 4, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGB10A2Uint, PIPE_FORMAT_R10G10B10A2_UINT, PIPE_FORMAT_R10G10B10A2_UINT, 4, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RG11B10Float, PIPE_FORMAT_R11G11B10_FLOAT, PIPE_FORMAT_R11G11B10_FLOAT, 4, 1, 1, 3, false, false, false, false, {kSwX, kSwY, kSwZ, kSw1}},
    {PixelFormat::RGB9E5Float, PIPE_FORMAT_R9G9B9E5_FLOAT, PIPE_FORMAT_R9G9B9E5_FLOAT, 4, 1, 1, 3, false, false, false, false, {kSwX, kSwY, kSwZ, kSw1}},
    {PixelFormat::BGR10A2Unorm, PIPE_FORMAT_B10G10R10A2_UNORM, PIPE_FORMAT_B10G10R10A2_UNORM, 4, 1, 1, 4, false, false, false, false, {kSwZ, kSwY, kSwX, kSwW}},

    /* 64-bit formats */
    {PixelFormat::RG32Uint, PIPE_FORMAT_R32G32_UINT, PIPE_FORMAT_R32G32_UINT, 8, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG32Sint, PIPE_FORMAT_R32G32_SINT, PIPE_FORMAT_R32G32_SINT, 8, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::RG32Float, PIPE_FORMAT_R32G32_FLOAT, PIPE_FORMAT_R32G32_FLOAT, 8, 1, 1, 2, false, false, false, false, {kSwX, kSwY, kSw0, kSw1}},

    {PixelFormat::RGBA16Unorm, PIPE_FORMAT_R16G16B16A16_UNORM, PIPE_FORMAT_R16G16B16A16_UNORM, 8, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA16Snorm, PIPE_FORMAT_R16G16B16A16_SNORM, PIPE_FORMAT_R16G16B16A16_SNORM, 8, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA16Uint, PIPE_FORMAT_R16G16B16A16_UINT, PIPE_FORMAT_R16G16B16A16_UINT, 8, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA16Sint, PIPE_FORMAT_R16G16B16A16_SINT, PIPE_FORMAT_R16G16B16A16_SINT, 8, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA16Float, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT, 8, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},

    /* 128-bit formats */
    {PixelFormat::RGBA32Uint, PIPE_FORMAT_R32G32B32A32_UINT, PIPE_FORMAT_R32G32B32A32_UINT, 16, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA32Sint, PIPE_FORMAT_R32G32B32A32_SINT, PIPE_FORMAT_R32G32B32A32_SINT, 16, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::RGBA32Float, PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_FORMAT_R32G32B32A32_FLOAT, 16, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},

    /* BC1 - BC7 4x4 block-compressed formats */
    {PixelFormat::BC1_RGBA, PIPE_FORMAT_DXT1_RGBA, PIPE_FORMAT_DXT1_RGBA, 8, 4, 4, 4, false, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BC1_RGBA_sRGB, PIPE_FORMAT_DXT1_SRGBA, PIPE_FORMAT_DXT1_SRGBA, 8, 4, 4, 4, true, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BC2_RGBA, PIPE_FORMAT_DXT3_RGBA, PIPE_FORMAT_DXT3_RGBA, 16, 4, 4, 4, false, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BC2_RGBA_sRGB, PIPE_FORMAT_DXT3_SRGBA, PIPE_FORMAT_DXT3_SRGBA, 16, 4, 4, 4, true, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BC3_RGBA, PIPE_FORMAT_DXT5_RGBA, PIPE_FORMAT_DXT5_RGBA, 16, 4, 4, 4, false, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BC3_RGBA_sRGB, PIPE_FORMAT_DXT5_SRGBA, PIPE_FORMAT_DXT5_SRGBA, 16, 4, 4, 4, true, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BC4_RUnorm, PIPE_FORMAT_RGTC1_UNORM, PIPE_FORMAT_RGTC1_UNORM, 8, 4, 4, 1, false, true, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::BC4_RSnorm, PIPE_FORMAT_RGTC1_SNORM, PIPE_FORMAT_RGTC1_SNORM, 8, 4, 4, 1, false, true, false, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::BC5_RGUnorm, PIPE_FORMAT_RGTC2_UNORM, PIPE_FORMAT_RGTC2_UNORM, 16, 4, 4, 2, false, true, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::BC5_RGSnorm, PIPE_FORMAT_RGTC2_SNORM, PIPE_FORMAT_RGTC2_SNORM, 16, 4, 4, 2, false, true, false, false, {kSwX, kSwY, kSw0, kSw1}},
    {PixelFormat::BC6H_RGBFloat, PIPE_FORMAT_BPTC_RGB_FLOAT, PIPE_FORMAT_BPTC_RGB_FLOAT, 16, 4, 4, 3, false, true, false, false, {kSwX, kSwY, kSwZ, kSw1}},
    {PixelFormat::BC6H_RGBUfloat, PIPE_FORMAT_BPTC_RGB_UFLOAT, PIPE_FORMAT_BPTC_RGB_UFLOAT, 16, 4, 4, 3, false, true, false, false, {kSwX, kSwY, kSwZ, kSw1}},
    {PixelFormat::BC7_RGBAUnorm, PIPE_FORMAT_BPTC_RGBA_UNORM, PIPE_FORMAT_BPTC_RGBA_UNORM, 16, 4, 4, 4, false, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BC7_RGBAUnorm_sRGB, PIPE_FORMAT_BPTC_SRGBA, PIPE_FORMAT_BPTC_SRGBA, 16, 4, 4, 4, true, true, false, false, {kSwX, kSwY, kSwZ, kSwW}},

    /* Depth / Stencil formats */
    {PixelFormat::Depth16Unorm, PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z16_UNORM, 2, 1, 1, 1, false, false, true, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::Depth32Float, PIPE_FORMAT_Z32_FLOAT, PIPE_FORMAT_Z32_FLOAT, 4, 1, 1, 1, false, false, true, false, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::Stencil8, PIPE_FORMAT_S8_UINT, PIPE_FORMAT_S8_UINT, 1, 1, 1, 1, false, false, false, true, {kSwX, kSw0, kSw0, kSw1}},
    /* Z32F+S8 allocates a 4B depth plane plus a separate 1B stencil plane in ac_compute_surface. */
    {PixelFormat::Depth24Unorm_Stencil8, PIPE_FORMAT_Z32_FLOAT_S8X24_UINT, PIPE_FORMAT_Z32_FLOAT, 4, 1, 1, 2, false, false, true, true, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::Depth32Float_Stencil8, PIPE_FORMAT_Z32_FLOAT_S8X24_UINT, PIPE_FORMAT_Z32_FLOAT, 4, 1, 1, 2, false, false, true, true, {kSwX, kSw0, kSw0, kSw1}},
    {PixelFormat::X32_Stencil8, PIPE_FORMAT_S8_UINT, PIPE_FORMAT_S8_UINT, 1, 1, 1, 1, false, false, false, true, {kSwX, kSw0, kSw0, kSw1}},

    /* Apple Extended Range (XR10): backed on GFX12 by linear RGBA16Float (8 BPE).
     * BGR10_XR variants swizzle alpha to 1.0 in SQ_IMG_RSRC. */
    {PixelFormat::BGRA10_XR, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT, 8, 1, 1, 4, false, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BGRA10_XR_sRGB, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT, 8, 1, 1, 4, true, false, false, false, {kSwX, kSwY, kSwZ, kSwW}},
    {PixelFormat::BGR10_XR, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT, 8, 1, 1, 3, false, false, false, false, {kSwX, kSwY, kSwZ, kSw1}},
    {PixelFormat::BGR10_XR_sRGB, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT, 8, 1, 1, 3, true, false, false, false, {kSwX, kSwY, kSwZ, kSw1}},
};

uint32_t texture_type_to_sq_rsrc_type(TextureType t) {
    switch (t) {
    case TextureType::Tex1D:                 return V_008F1C_SQ_RSRC_IMG_1D;
    case TextureType::Tex1DArray:            return V_008F1C_SQ_RSRC_IMG_1D_ARRAY;
    case TextureType::Tex2D:                 return V_008F1C_SQ_RSRC_IMG_2D;
    case TextureType::Tex2DArray:            return V_008F1C_SQ_RSRC_IMG_2D_ARRAY;
    case TextureType::Tex2DMultisample:      return V_008F1C_SQ_RSRC_IMG_2D_MSAA;
    case TextureType::Tex2DMultisampleArray: return V_008F1C_SQ_RSRC_IMG_2D_MSAA_ARRAY;
    case TextureType::TexCube:               return V_008F1C_SQ_RSRC_IMG_CUBE;
    case TextureType::TexCubeArray:          return V_008F1C_SQ_RSRC_IMG_CUBE;
    case TextureType::Tex3D:                 return V_008F1C_SQ_RSRC_IMG_3D;
    case TextureType::TexBuffer:             return V_008F1C_SQ_RSRC_IMG_1D;
    }
    return V_008F1C_SQ_RSRC_IMG_2D;
}

enum pipe_swizzle compose_swizzle_channel(SwizzleChannel ch, const uint8_t base_sw[4]) {
    switch (ch) {
    case SwizzleChannel::Zero:  return PIPE_SWIZZLE_0;
    case SwizzleChannel::One:   return PIPE_SWIZZLE_1;
    case SwizzleChannel::Red:   return static_cast<enum pipe_swizzle>(base_sw[0]);
    case SwizzleChannel::Green: return static_cast<enum pipe_swizzle>(base_sw[1]);
    case SwizzleChannel::Blue:  return static_cast<enum pipe_swizzle>(base_sw[2]);
    case SwizzleChannel::Alpha: return static_cast<enum pipe_swizzle>(base_sw[3]);
    }
    return PIPE_SWIZZLE_X;
}

unsigned map_address_mode(SamplerAddressMode m) {
    switch (m) {
    case SamplerAddressMode::ClampToEdge:        return V_008F30_SQ_TEX_CLAMP_LAST_TEXEL;
    case SamplerAddressMode::MirrorClampToEdge:  return V_008F30_SQ_TEX_MIRROR_ONCE_LAST_TEXEL;
    case SamplerAddressMode::Repeat:             return V_008F30_SQ_TEX_WRAP;
    case SamplerAddressMode::MirrorRepeat:       return V_008F30_SQ_TEX_MIRROR;
    case SamplerAddressMode::ClampToZero:        return V_008F30_SQ_TEX_CLAMP_BORDER;
    case SamplerAddressMode::ClampToBorderColor: return V_008F30_SQ_TEX_CLAMP_BORDER;
    }
    return V_008F30_SQ_TEX_CLAMP_LAST_TEXEL;
}

unsigned map_xy_filter(SamplerMinMagFilter f, bool aniso) {
    if (aniso) {
        return (f == SamplerMinMagFilter::Linear)
                   ? V_008F38_SQ_TEX_XY_FILTER_ANISO_BILINEAR
                   : V_008F38_SQ_TEX_XY_FILTER_ANISO_POINT;
    }
    return (f == SamplerMinMagFilter::Linear)
               ? V_008F38_SQ_TEX_XY_FILTER_BILINEAR
               : V_008F38_SQ_TEX_XY_FILTER_POINT;
}

unsigned map_mip_filter(SamplerMipFilter f) {
    switch (f) {
    case SamplerMipFilter::NotMipmapped: return V_008F38_SQ_TEX_MIP_FILTER_NONE;
    case SamplerMipFilter::Nearest:      return V_008F38_SQ_TEX_MIP_FILTER_POINT;
    case SamplerMipFilter::Linear:       return V_008F38_SQ_TEX_MIP_FILTER_LINEAR;
    }
    return V_008F38_SQ_TEX_MIP_FILTER_NONE;
}

unsigned map_aniso_ratio(uint32_t max_aniso) {
    if (max_aniso >= 16u) return 4u;
    if (max_aniso >= 8u)  return 3u;
    if (max_aniso >= 4u)  return 2u;
    if (max_aniso >= 2u)  return 1u;
    return 0u;
}

unsigned map_compare_func(CompareFunction fn) {
    switch (fn) {
    case CompareFunction::Never:        return V_008F30_SQ_TEX_DEPTH_COMPARE_NEVER;
    case CompareFunction::Less:         return V_008F30_SQ_TEX_DEPTH_COMPARE_LESS;
    case CompareFunction::Equal:        return V_008F30_SQ_TEX_DEPTH_COMPARE_EQUAL;
    case CompareFunction::LessEqual:    return V_008F30_SQ_TEX_DEPTH_COMPARE_LESSEQUAL;
    case CompareFunction::Greater:      return V_008F30_SQ_TEX_DEPTH_COMPARE_GREATER;
    case CompareFunction::NotEqual:     return V_008F30_SQ_TEX_DEPTH_COMPARE_NOTEQUAL;
    case CompareFunction::GreaterEqual: return V_008F30_SQ_TEX_DEPTH_COMPARE_GREATEREQUAL;
    case CompareFunction::Always:       return V_008F30_SQ_TEX_DEPTH_COMPARE_ALWAYS;
    }
    return V_008F30_SQ_TEX_DEPTH_COMPARE_NEVER;
}

unsigned map_border_color(SamplerBorderColor c) {
    switch (c) {
    case SamplerBorderColor::TransparentBlack: return V_008F3C_SQ_TEX_BORDER_COLOR_TRANS_BLACK;
    case SamplerBorderColor::OpaqueBlack:      return V_008F3C_SQ_TEX_BORDER_COLOR_OPAQUE_BLACK;
    case SamplerBorderColor::OpaqueWhite:      return V_008F3C_SQ_TEX_BORDER_COLOR_OPAQUE_WHITE;
    case SamplerBorderColor::Custom:           return V_008F3C_SQ_TEX_BORDER_COLOR_REGISTER;
    }
    return V_008F3C_SQ_TEX_BORDER_COLOR_TRANS_BLACK;
}

bool valid_sample_count(uint32_t s) {
    return s == 1u || s == 2u || s == 4u || s == 8u;
}

} // namespace

const PixelFormatInfo *lookup_pixel_format(PixelFormat fmt) {
    for (const auto &entry : kPixelFormatTable) {
        if (entry.mtl_format == fmt)
            return &entry;
    }
    return nullptr;
}

const PixelFormatInfo *pixel_format_table(size_t *out_count) {
    if (out_count)
        *out_count = sizeof(kPixelFormatTable) / sizeof(kPixelFormatTable[0]);
    return kPixelFormatTable;
}

/* ---- NativeSurfaceLayout ---- */

struct NativeSurfaceLayout::Storage {
    struct radeon_surf surf = {};
};

NativeSurfaceLayout::NativeSurfaceLayout() : storage_(std::make_unique<Storage>()) {}
NativeSurfaceLayout::~NativeSurfaceLayout() = default;

NativeSurfaceLayout::NativeSurfaceLayout(const NativeSurfaceLayout &other)
    : desc(other.desc),
      total_size(other.total_size),
      surf_size(other.surf_size),
      stencil_offset(other.stencil_offset),
      stencil_size(other.stencil_size),
      surf_slice_size(other.surf_slice_size),
      alignment(other.alignment),
      surf_pitch(other.surf_pitch),
      swizzle_mode(other.swizzle_mode),
      stencil_swizzle_mode(other.stencil_swizzle_mode),
      tile_swizzle(other.tile_swizzle),
      is_linear(other.is_linear),
      has_stencil(other.has_stencil),
      gfx12_dcc_enabled(other.gfx12_dcc_enabled),
      dcc_max_compressed_block_size(other.dcc_max_compressed_block_size),
      has_hiz(other.has_hiz),
      hiz_offset(other.hiz_offset),
      hiz_size(other.hiz_size),
      hiz_slice_size(other.hiz_slice_size),
      hiz_width_in_tiles(other.hiz_width_in_tiles),
      hiz_height_in_tiles(other.hiz_height_in_tiles),
      hiz_swizzle_mode(other.hiz_swizzle_mode),
      hiz_alignment_log2(other.hiz_alignment_log2),
      valid(other.valid),
      storage_(std::make_unique<Storage>(*other.storage_)) {}

NativeSurfaceLayout &NativeSurfaceLayout::operator=(const NativeSurfaceLayout &other) {
    if (this == &other)
        return *this;
    desc = other.desc;
    total_size = other.total_size;
    surf_size = other.surf_size;
    stencil_offset = other.stencil_offset;
    stencil_size = other.stencil_size;
    surf_slice_size = other.surf_slice_size;
    alignment = other.alignment;
    surf_pitch = other.surf_pitch;
    swizzle_mode = other.swizzle_mode;
    stencil_swizzle_mode = other.stencil_swizzle_mode;
    tile_swizzle = other.tile_swizzle;
    is_linear = other.is_linear;
    has_stencil = other.has_stencil;
    gfx12_dcc_enabled = other.gfx12_dcc_enabled;
    dcc_max_compressed_block_size = other.dcc_max_compressed_block_size;
    has_hiz = other.has_hiz;
    hiz_offset = other.hiz_offset;
    hiz_size = other.hiz_size;
    hiz_slice_size = other.hiz_slice_size;
    hiz_width_in_tiles = other.hiz_width_in_tiles;
    hiz_height_in_tiles = other.hiz_height_in_tiles;
    hiz_swizzle_mode = other.hiz_swizzle_mode;
    hiz_alignment_log2 = other.hiz_alignment_log2;
    valid = other.valid;
    storage_ = std::make_unique<Storage>(*other.storage_);
    return *this;
}

NativeSurfaceLayout::NativeSurfaceLayout(NativeSurfaceLayout &&other) noexcept = default;
NativeSurfaceLayout &NativeSurfaceLayout::operator=(NativeSurfaceLayout &&other) noexcept = default;

void NativeSurfaceLayout::linear_level(uint32_t level, uint64_t &offset, uint32_t &pitch) const {
    offset = radeon_surface()->u.gfx9.offset[level];
    pitch = radeon_surface()->u.gfx9.pitch[level];
}

bool NativeSurfaceLayout::set_linear_pitch(uint32_t pitch_px, uint64_t slice_bytes) {
    struct radeon_surf *surf = radeon_surface_mut();
    if (!valid || !is_linear || !surf || !surf->is_linear)
        return false;
    if (pitch_px == 0u || slice_bytes == 0ull ||
        desc.mipmap_levels != 1u || desc.array_length != 1u || desc.depth != 1u)
        return false;
    const uint64_t bpe = surf->bpe ? static_cast<uint64_t>(surf->bpe) : 0ull;
    if (bpe == 0ull || (static_cast<uint64_t>(pitch_px) * bpe) % 128ull != 0ull)
        return false;
    surf_pitch = pitch_px;
    surf_slice_size = slice_bytes;
    surf_size = slice_bytes;
    total_size = slice_bytes;
    surf->u.gfx9.uses_custom_pitch = true;
    surf->u.gfx9.surf_pitch = pitch_px;
    surf->u.gfx9.epitch = pitch_px - 1u;
    surf->u.gfx9.pitch[0] = pitch_px;
    surf->u.gfx9.surf_slice_size = slice_bytes;
    surf->surf_size = slice_bytes;
    surf->total_size = slice_bytes;
    return true;
}

const struct radeon_surf *NativeSurfaceLayout::radeon_surface() const {
    return storage_ ? &storage_->surf : nullptr;
}

struct radeon_surf *NativeSurfaceLayout::radeon_surface_mut() {
    return storage_ ? &storage_->surf : nullptr;
}

/* ---- NativeSurfaceContext ---- */

struct NativeSurfaceContext::Impl {
    bool initialized = false;
    struct radeon_info info = {};
    struct ac_addrlib *addrlib = nullptr;
    uint64_t max_alignment = 0;
};

NativeSurfaceContext::NativeSurfaceContext() : impl_(std::make_unique<Impl>()) {}

NativeSurfaceContext::~NativeSurfaceContext() {
    shutdown();
}

bool NativeSurfaceContext::init_from_radeon_info(const struct radeon_info *info,
                                                 std::string &out_error) {
    shutdown();
    if (!info) {
        out_error = "null radeon_info";
        return false;
    }
    if (info->gfx_level < GFX12) {
        out_error = "NativeSurfaceContext requires GFX12+ radeon_info";
        return false;
    }

    impl_->info = *info;
    impl_->addrlib = ac_addrlib_create(&impl_->info, &impl_->max_alignment);
    if (!impl_->addrlib) {
        out_error = "ac_addrlib_create failed";
        return false;
    }
    impl_->initialized = true;
    return true;
}

bool NativeSurfaceContext::init_for_gfx12_sku(bool is_navi48,
                                              uint32_t num_se,
                                              uint32_t num_cu,
                                              uint64_t vram_bytes,
                                              uint64_t visible_vram_bytes,
                                              std::string &out_error) {
    /* Retail Navi 44 (0x7590) and Navi 48 (0x7550) are chip_rev=1 (A1). */
    return init_for_gfx12_sku_rev(is_navi48, 1u, num_se, num_cu,
                                  vram_bytes, visible_vram_bytes, out_error);
}

bool NativeSurfaceContext::init_for_gfx12_sku_rev(bool is_navi48,
                                                  uint32_t chip_rev,
                                                  uint32_t num_se,
                                                  uint32_t num_cu,
                                                  uint64_t vram_bytes,
                                                  uint64_t visible_vram_bytes,
                                                  std::string &out_error) {
    if (num_se == 0u || num_cu == 0u || vram_bytes == 0ull) {
        out_error = "invalid GFX12 SKU geometry";
        return false;
    }
    struct radeon_info info = {};
    info.gfx_level = GFX12;
    info.family = is_navi48 ? CHIP_GFX1201 : CHIP_GFX1200;
    info.family_id = AMDGPU_FAMILY_GC_12_0_0;
    info.chip_rev = chip_rev;
    info.chip_external_rev = is_navi48 ? 0x51u : 0x41u;
    info.gb_addr_config = 0x08200545u;
    info.num_se = num_se;
    info.max_se = num_se;
    info.max_sa_per_se = 2u;
    info.num_cu = num_cu;
    info.max_good_cu_per_se = (num_cu + num_se - 1u) / num_se;
    info.max_good_cu_per_sa = ((num_cu + (num_se * 4u) - 1u) / (num_se * 4u)) * 2u;
    info.max_render_backends = is_navi48 ? 16u : 8u;
    info.has_graphics = true;
    info.has_image_opcodes = true;
    info.has_dedicated_vram = true;
    info.drm_major = 3u;
    info.drm_minor = 63u;
    info.vram_size_kb = static_cast<uint32_t>(vram_bytes / 1024ull);
    info.vram_vis_size_kb = visible_vram_bytes / 1024ull;
    info.compiler_info.gfx_level = GFX12;
    info.compiler_info.has_3d_cube_border_color_mipmap = 1u;
    info.compiler_info.local_invocation_ids_packed = 1u;
    return init_from_radeon_info(&info, out_error);
}

void NativeSurfaceContext::shutdown() {
    if (impl_ && impl_->addrlib) {
        ac_addrlib_destroy(impl_->addrlib);
        impl_->addrlib = nullptr;
    }
    if (impl_) {
        impl_->initialized = false;
        impl_->max_alignment = 0;
        std::memset(&impl_->info, 0, sizeof(impl_->info));
    }
}

bool NativeSurfaceContext::is_initialized() const {
    return impl_ && impl_->initialized && impl_->addrlib != nullptr;
}

uint64_t NativeSurfaceContext::max_alignment() const {
    return impl_ ? impl_->max_alignment : 0ull;
}

const struct radeon_info *NativeSurfaceContext::radeon_info() const {
    return is_initialized() ? &impl_->info : nullptr;
}

bool NativeSurfaceContext::compute_layout(const NativeTextureDesc &desc,
                                          NativeSurfaceLayout &out_layout,
                                          std::string &out_error) const {
    out_layout = NativeSurfaceLayout();
    if (!is_initialized()) {
        out_error = "NativeSurfaceContext is not initialized";
        return false;
    }

    const PixelFormatInfo *fmt = lookup_pixel_format(desc.pixel_format);
    if (!fmt) {
        out_error = "unsupported Metal pixel format";
        return false;
    }
    if (desc.width == 0u || desc.height == 0u || desc.depth == 0u ||
        desc.mipmap_levels == 0u || desc.mipmap_levels > RADEON_SURF_MAX_LEVELS ||
        desc.array_length == 0u || !valid_sample_count(desc.sample_count)) {
        out_error = "invalid texture dimensions, mipmap count, array length, or sample count";
        return false;
    }
    if (desc.linear && (desc.sample_count > 1u || fmt->is_depth || fmt->is_stencil)) {
        out_error = "linear layout is invalid for MSAA or depth/stencil surfaces";
        return false;
    }
    if (desc.texture_type == TextureType::TexCube || desc.texture_type == TextureType::TexCubeArray) {
        if (desc.width != desc.height || desc.depth != 1u) {
            out_error = "cubemap textures must have equal width/height and depth == 1";
            return false;
        }
    }

    struct ac_surf_config config = {};
    config.info.width = desc.width;
    config.info.height = desc.height;
    config.info.depth = (desc.texture_type == TextureType::Tex3D) ? desc.depth : 1u;
    config.info.levels = static_cast<uint8_t>(desc.mipmap_levels);
    config.info.samples = static_cast<uint8_t>(desc.sample_count);
    config.info.storage_samples = static_cast<uint8_t>(desc.sample_count);
    config.info.num_channels = fmt->channels;

    const bool is_cube_single = (desc.texture_type == TextureType::TexCube && desc.array_length == 1u);
    const bool is_cube_array = (desc.texture_type == TextureType::TexCubeArray) ||
                               (desc.texture_type == TextureType::TexCube && desc.array_length > 1u);

    config.is_1d = (desc.texture_type == TextureType::Tex1D ||
                    desc.texture_type == TextureType::Tex1DArray ||
                    desc.texture_type == TextureType::TexBuffer);
    config.is_3d = (desc.texture_type == TextureType::Tex3D);
    /* Mesa gfx12_compute_surface hardcodes numSlices=6 when is_cube=true; represent
     * cube arrays as 2D arrays with array_size = array_length * 6. */
    config.is_cube = is_cube_single;
    config.is_array = (desc.texture_type == TextureType::Tex1DArray ||
                       desc.texture_type == TextureType::Tex2DArray ||
                       desc.texture_type == TextureType::Tex2DMultisampleArray ||
                       is_cube_array);
    if (is_cube_single) {
        config.info.array_size = 6u;
    } else if (is_cube_array) {
        if (desc.array_length > 2048u) {
            out_error = "cubemap array layer count overflow";
            return false;
        }
        config.info.array_size = static_cast<uint16_t>(desc.array_length * 6u);
    } else {
        config.info.array_size = static_cast<uint16_t>(desc.array_length);
    }

    config.blk_w = fmt->blk_w;
    config.blk_h = fmt->blk_h;
    config.bpe = fmt->bpe;
    config.tiling_opt_mode = RADEON_TILING_OPT_MODE_DEFAULT;
    config.modifier = DRM_FORMAT_MOD_INVALID;

    uint64_t surf_flags = 0ull;
    if (desc.sparse) {
        const bool msaa = desc.texture_type == TextureType::Tex2DMultisample ||
                          desc.texture_type == TextureType::Tex2DMultisampleArray;
        const bool single = desc.texture_type == TextureType::Tex2D || desc.texture_type == TextureType::Tex2DArray ||
                            desc.texture_type == TextureType::TexCube ||
                            desc.texture_type == TextureType::TexCubeArray || desc.texture_type == TextureType::Tex3D;
        /* Depth with stencil is two planes, which one tile mapping cannot describe. */
        if (desc.linear || desc.scanout || !(msaa || single) || (msaa ? desc.mipmap_levels != 1
                                                                       : desc.sample_count != 1) ||
            (fmt->is_depth && fmt->is_stencil)) {
            out_error = "unsupported sparse surface: needs a 2D, array, cube or 3D texture, or a multisample "
                        "2D texture, without a combined depth and stencil format";
            return false;
        }
        surf_flags |= RADEON_SURF_PRT | RADEON_SURF_DISABLE_DCC | RADEON_SURF_FORCE_SWIZZLE_MODE;
        config.gfx9.swizzle_mode = config.is_3d ? ADDR3_64KB_3D : ADDR3_64KB_2D;
        if (fmt->is_depth) surf_flags |= RADEON_SURF_NO_HTILE;
    }
    if (fmt->is_depth)
        surf_flags |= RADEON_SURF_ZBUFFER;
    if (fmt->is_stencil)
        surf_flags |= RADEON_SURF_SBUFFER;
    /* GFX12/RADV does not enable DCC for mipmapped arrays: the per-layer
     * metadata layout is not compatible with the array+mip view rules. */
    const bool mipmapped_array = desc.mipmap_levels > 1u && desc.array_length > 1u;
    if (!native_texture_dcc_allowed(desc) || desc.linear || fmt->is_compressed || mipmapped_array)
        surf_flags |= RADEON_SURF_DISABLE_DCC;
    /* Scanout surfaces are IOSurfaces, which the kernel and other processes address too. Mesa leaves
     * out the tile rotation by itself only for displayable formats; SHAREABLE does it for the rest. */
    if (desc.scanout)
        surf_flags |= RADEON_SURF_SCANOUT | RADEON_SURF_SHAREABLE;
    if (desc.linear && fmt->is_compressed)
        surf_flags |= RADEON_SURF_NO_TEXTURE;

    enum radeon_surf_mode mode = desc.linear ? RADEON_SURF_MODE_LINEAR_ALIGNED : RADEON_SURF_MODE_2D;

    struct radeon_surf *surf = out_layout.radeon_surface_mut();
    std::memset(surf, 0, sizeof(*surf));
    surf->blk_w = fmt->blk_w;
    surf->blk_h = fmt->blk_h;
    surf->bpe = fmt->bpe;
    surf->modifier = DRM_FORMAT_MOD_INVALID;

    if (desc.force_sw_64kb_2d && !desc.linear && !config.is_1d && !config.is_3d) {
        surf_flags |= RADEON_SURF_FORCE_SWIZZLE_MODE;
        config.gfx9.swizzle_mode = ADDR3_64KB_2D;
    }
    surf->flags = surf_flags;
    config.surf_flags = surf_flags;

    const int rc = ac_compute_surface(impl_->addrlib, &impl_->info, &config, mode, surf);
    if (rc != 0 || surf->total_size == 0ull) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "ac_compute_surface failed: %d", rc);
        out_error = msg;
        return false;
    }

    /* A pipe/bank XOR would sit in the base address; sparse page mappings are computed
     * from unrotated offsets. */
    if (desc.sparse) surf->tile_swizzle = 0;

    out_layout.desc = desc;
    out_layout.total_size = surf->total_size;
    out_layout.surf_size = surf->surf_size;
    out_layout.stencil_offset = surf->has_stencil ? surf->u.gfx9.zs.stencil_offset : 0ull;
    out_layout.stencil_size = surf->has_stencil ? surf->stencil_surf_size : 0ull;
    out_layout.surf_slice_size = surf->u.gfx9.surf_slice_size;
    out_layout.alignment = 1ull << surf->alignment_log2;
    out_layout.surf_pitch = surf->u.gfx9.surf_pitch;
    out_layout.swizzle_mode = surf->u.gfx9.swizzle_mode;
    out_layout.stencil_swizzle_mode = surf->has_stencil ? surf->u.gfx9.zs.stencil_swizzle_mode : 0u;
    out_layout.tile_swizzle = surf->tile_swizzle;
    out_layout.is_linear = (surf->is_linear != 0);
    out_layout.has_stencil = (surf->has_stencil != 0);
    out_layout.gfx12_dcc_enabled = surf->u.gfx9.gfx12_enable_dcc;
    out_layout.dcc_max_compressed_block_size =
        surf->u.gfx9.gfx12_enable_dcc
            ? static_cast<uint8_t>(surf->u.gfx9.color.dcc.max_compressed_block_size & 0x3u)
            : 0u;
    const bool surf_has_hiz =
        (impl_->info.gfx_level == GFX12 && impl_->info.chip_rev != 0u) &&
        fmt->is_depth &&
        (surf->u.gfx9.zs.hiz.offset != 0ull) &&
        (surf->u.gfx9.zs.hiz.size != 0u) &&
        (surf->u.gfx9.zs.hiz.width_in_tiles != 0u) &&
        (surf->u.gfx9.zs.hiz.height_in_tiles != 0u);
    out_layout.has_hiz = surf_has_hiz;
    if (surf_has_hiz) {
        out_layout.hiz_offset = surf->u.gfx9.zs.hiz.offset;
        out_layout.hiz_size = surf->u.gfx9.zs.hiz.size;
        out_layout.hiz_slice_size = surf->u.gfx9.zs.hiz.slice_size;
        out_layout.hiz_width_in_tiles = surf->u.gfx9.zs.hiz.width_in_tiles;
        out_layout.hiz_height_in_tiles = surf->u.gfx9.zs.hiz.height_in_tiles;
        out_layout.hiz_swizzle_mode = surf->u.gfx9.zs.hiz.swizzle_mode;
        out_layout.hiz_alignment_log2 = surf->u.gfx9.zs.hiz.alignment_log2;
    }
    out_layout.valid = true;
    return true;
}

bool NativeSurfaceContext::sparse_texel_offset(const NativeSurfaceLayout &layout, uint32_t level,
                                                uint32_t x, uint32_t y, uint64_t &offset, uint32_t z,
                                                uint32_t sample) const {
    const auto &d = layout.desc;
    const PixelFormatInfo *fmt = lookup_pixel_format(d.pixel_format);
    if (!is_initialized() || !layout.valid || !d.sparse || !fmt || level >= d.mipmap_levels) return false;
    const bool volume = d.texture_type == TextureType::Tex3D;
    const bool cube = d.texture_type == TextureType::TexCube || d.texture_type == TextureType::TexCubeArray;
    const uint32_t layers = volume ? std::max(1u, d.depth >> level)
                                   : d.array_length * (cube ? 6u : 1u);
    if (x >= (std::max(1u, d.width >> level) + fmt->blk_w - 1) / fmt->blk_w ||
        y >= (std::max(1u, d.height >> level) + fmt->blk_h - 1) / fmt->blk_h || z >= layers ||
        sample >= std::max(1u, d.sample_count)) return false;
    const struct radeon_surf *surf = layout.radeon_surface();
    const bool stencil = fmt->is_stencil && !fmt->is_depth;
    /* ac_surface_addr_from_coord() has neither a sample index nor the stencil plane. */
    ADDR3_COMPUTE_SURFACE_ADDRFROMCOORD_INPUT in{};
    in.size = sizeof(in);
    in.x = x;
    in.y = y;
    in.slice = z;
    in.sample = sample;
    in.mipId = level;
    in.unAlignedDims.width = DIV_ROUND_UP(d.width, fmt->blk_w);
    in.unAlignedDims.height = DIV_ROUND_UP(d.height, fmt->blk_h);
    in.unAlignedDims.depth = volume ? d.depth : layers;
    in.numMipLevels = d.mipmap_levels;
    in.numSamples = std::max(1u, d.sample_count);
    in.swizzleMode = static_cast<Addr3SwizzleMode>(stencil ? surf->u.gfx9.zs.stencil_swizzle_mode
                                                           : surf->u.gfx9.swizzle_mode);
    in.resourceType = static_cast<AddrResourceType>(surf->u.gfx9.resource_type);
    in.bpp = surf->bpe * 8;
    ADDR3_COMPUTE_SURFACE_ADDRFROMCOORD_OUTPUT out{};
    out.size = sizeof(out);
    if (Addr3ComputeSurfaceAddrFromCoord(ac_addrlib_get_handle(impl_->addrlib), &in, &out) != ADDR_OK)
        return false;
    offset = (stencil ? surf->u.gfx9.zs.stencil_offset : 0ull) + out.addr;
    return offset < (stencil ? layout.total_size : layout.surf_size);
}

bool NativeSurfaceContext::build_image_descriptor(const NativeSurfaceLayout &layout,
                                                  uint64_t gpu_va,
                                                  const NativeTextureViewDesc &view,
                                                  uint32_t out_desc[8],
                                                  std::string &out_error) const {
    if (!is_initialized() || !layout.valid || !out_desc) {
        out_error = "invalid NativeSurfaceContext, layout, or descriptor output";
        return false;
    }
    if (gpu_va == 0ull || !is_canonical_gpu_va(gpu_va)) {
        out_error = "image GPU VA must be non-zero and canonical 48-bit";
        return false;
    }
    const uint64_t req_align = std::max<uint64_t>(layout.alignment, kLinearAlignBytes);
    if ((gpu_va & (req_align - 1ull)) != 0ull) {
        out_error = "image GPU VA does not satisfy surface alignment";
        return false;
    }

    const PixelFormat eff_mtl_fmt =
        (view.view_format != PixelFormat::Invalid) ? view.view_format : layout.desc.pixel_format;
    const PixelFormatInfo *view_fmt = lookup_pixel_format(eff_mtl_fmt);
    const PixelFormatInfo *base_fmt = lookup_pixel_format(layout.desc.pixel_format);
    if (!view_fmt || !base_fmt) {
        out_error = "unsupported pixel format for descriptor view";
        return false;
    }

    const bool is_stencil_view = view.is_stencil ||
                                 (eff_mtl_fmt == PixelFormat::Stencil8) ||
                                 (eff_mtl_fmt == PixelFormat::X32_Stencil8);
    if (is_stencil_view && !layout.has_stencil) {
        out_error = "stencil view requested for surface without stencil plane";
        return false;
    }

    const uint32_t total_levels = layout.desc.mipmap_levels;
    if (view.first_level >= total_levels) {
        out_error = "view first_level out of range";
        return false;
    }
    const uint32_t level_count =
        view.level_count ? view.level_count : (total_levels - view.first_level);
    if (level_count == 0u || view.first_level + level_count > total_levels) {
        out_error = "view mipmap range exceeds surface mipmap_levels";
        return false;
    }

    const bool base_is_cube = (layout.desc.texture_type == TextureType::TexCube ||
                               layout.desc.texture_type == TextureType::TexCubeArray);
    const uint32_t total_layers =
        (layout.desc.texture_type == TextureType::Tex3D)
            ? layout.desc.depth
            : (base_is_cube ? (layout.desc.array_length * 6u) : layout.desc.array_length);
    if (view.first_layer >= total_layers) {
        out_error = "view first_layer out of range";
        return false;
    }
    const uint32_t layer_count =
        view.layer_count ? view.layer_count : (total_layers - view.first_layer);
    if (layer_count == 0u || view.first_layer + layer_count > total_layers) {
        out_error = "view layer range exceeds surface layers";
        return false;
    }

    const struct radeon_surf *surf = layout.radeon_surface();
    struct ac_texture_state ts = {};
    ts.surf = surf;
    ts.format = is_stencil_view
                    ? PIPE_FORMAT_S8_UINT
                    : static_cast<enum pipe_format>(view_fmt->view_pipe_format);
    ts.img_format = static_cast<enum pipe_format>(base_fmt->pipe_format);
    ts.width = layout.desc.width;
    ts.height = layout.desc.height;
    TextureType effective_view_type = view.view_type;
    if (total_layers > 1u && view.view_type == TextureType::Tex2D &&
        (layout.desc.texture_type == TextureType::Tex2DArray ||
         layout.desc.texture_type == TextureType::TexCube ||
         layout.desc.texture_type == TextureType::TexCubeArray)) {
        effective_view_type = TextureType::Tex2DArray;
    } else if (total_layers > 1u && view.view_type == TextureType::Tex2DMultisample) {
        /* Same as above: only the array types apply the first layer. */
        effective_view_type = TextureType::Tex2DMultisampleArray;
    }
    ts.type = texture_type_to_sq_rsrc_type(effective_view_type);

    /*
     * On GFX12, SQ_IMG_RSRC.DEPTH encodes the last accessible layer/slice (0-based),
     * EXCEPT when surf->u.gfx9.uses_custom_pitch is true (linear 2D non-array), in
     * which case ac_set_mutable_tex_desc_fields ORs (pitch - 1) into DEPTH.
     */
    if (surf->u.gfx9.uses_custom_pitch) {
        ts.depth = 0u;
    } else if (view.view_type == TextureType::Tex3D) {
        ts.depth = layout.desc.depth - 1u;
    } else {
        ts.depth = (view.first_layer + layer_count) - 1u;
    }

    const uint8_t *base_sw = view_fmt->pipe_swizzle;
    ts.swizzle[0] = compose_swizzle_channel(view.swizzle.r, base_sw);
    ts.swizzle[1] = compose_swizzle_channel(view.swizzle.g, base_sw);
    ts.swizzle[2] = compose_swizzle_channel(view.swizzle.b, base_sw);
    ts.swizzle[3] = compose_swizzle_channel(view.swizzle.a, base_sw);

    ts.num_samples = layout.desc.sample_count;
    ts.num_storage_samples = layout.desc.sample_count;
    ts.first_level = view.first_level;
    ts.last_level = (view.first_level + level_count) - 1u;
    ts.num_levels = total_levels;
    ts.first_layer = view.first_layer;
    ts.last_layer = (view.first_layer + layer_count) - 1u;
    ts.min_lod = view.min_lod;
    ts.gfx10.uav3d = view.uav3d ? 1u : 0u;

    const bool enable_dcc = layout.gfx12_dcc_enabled && view.allow_dcc && !is_stencil_view;
    ts.dcc_enabled = enable_dcc ? 1u : 0u;

    /* A raw view of a block-compressed surface addresses blocks. The hardware minifies the
     * level 0 block count, which can come out one short of the real level; addrlib then gives
     * a view rebased on that level (the RADV approach). */
    struct ac_surf_nbc_view nbc = {};
    if (base_fmt->is_compressed && !view_fmt->is_compressed) {
        if (view_fmt->bpe != base_fmt->bpe || level_count != 1u) {
            out_error = "a raw view of a compressed surface needs one level and the block size";
            return false;
        }
        const auto blocks = [](uint32_t v, uint32_t b) { return (v + b - 1u) / b; };
        const uint32_t lw = blocks(std::max(1u, layout.desc.width >> view.first_level), base_fmt->blk_w);
        const uint32_t lh = blocks(std::max(1u, layout.desc.height >> view.first_level), base_fmt->blk_h);
        ts.width = std::clamp<uint32_t>(lw << view.first_level, blocks(layout.desc.width, base_fmt->blk_w),
                                        surf->u.gfx9.base_mip_width);
        ts.height = std::clamp<uint32_t>(lh << view.first_level, blocks(layout.desc.height, base_fmt->blk_h),
                                         surf->u.gfx9.base_mip_height);
        if ((std::max(1u, static_cast<uint32_t>(ts.width) >> view.first_level) < lw ||
             std::max(1u, static_cast<uint32_t>(ts.height) >> view.first_level) < lh) &&
            layer_count == 1u) {
            ac_surf_info info{};
            info.width = layout.desc.width;
            info.height = layout.desc.height;
            info.depth = effective_view_type == TextureType::Tex3D ? layout.desc.depth : 1u;
            info.levels = static_cast<uint8_t>(total_levels);
            info.array_size = static_cast<uint16_t>(effective_view_type == TextureType::Tex3D ? 1u : total_layers);
            info.samples = info.storage_samples = 1;
            ac_surface_compute_nbc_view(impl_->addrlib, &impl_->info, surf, &info, view.first_level,
                                        view.first_layer, &nbc);
            if (!nbc.valid) {
                out_error = "no block view for this compressed mip level";
                return false;
            }
            ts.width = nbc.width;
            ts.height = nbc.height;
            ts.first_level = ts.last_level = nbc.level;
            if (effective_view_type != TextureType::Tex3D) {
                ts.first_layer = ts.last_layer = 0;
                ts.depth = 0;
            }
            ts.gfx10.nbc_view = &nbc;
        }
    }

    std::memset(out_desc, 0, 8u * sizeof(uint32_t));
    ac_build_texture_descriptor(&impl_->info, &ts, out_desc);
    const uint32_t bc_swizzle = compute_gfx12_bc_swizzle(base_sw, is_stencil_view);
    out_desc[3] = (out_desc[3] & C_00A00C_BC_SWIZZLE) | S_00A00C_BC_SWIZZLE(bc_swizzle);

    struct ac_mutable_tex_state ms = {};
    ms.surf = surf;
    ms.va = gpu_va;
    ms.gfx10.nbc_view = nbc.valid ? &nbc : nullptr;
    ms.is_stencil = is_stencil_view ? 1u : 0u;
    ms.dcc_enabled = enable_dcc ? 1u : 0u;
    ms.gfx10.write_compress_enable = (enable_dcc && view.write_compress_enable) ? 1u : 0u;
    ac_set_mutable_tex_desc_fields(&impl_->info, &ms, out_desc);
    return true;
}

bool NativeSurfaceContext::build_sampler_descriptor(const NativeSamplerDesc &desc,
                                                    uint32_t out_desc[4],
                                                    std::string &out_error) const {
    if (!is_initialized() || !out_desc) {
        out_error = "invalid NativeSurfaceContext or sampler descriptor output";
        return false;
    }
    if (desc.border_color == SamplerBorderColor::Custom && desc.border_color_index >= 4096u) {
        out_error = "border color index out of range";
        return false;
    }

    const unsigned aniso_ratio = map_aniso_ratio(desc.max_anisotropy);
    const bool use_aniso = (aniso_ratio > 0u);

    struct ac_sampler_state ss = {};
    ss.address_mode_u = map_address_mode(desc.s_address_mode);
    ss.address_mode_v = map_address_mode(desc.t_address_mode);
    ss.address_mode_w = map_address_mode(desc.r_address_mode);
    ss.max_aniso_ratio = aniso_ratio;
    ss.depth_compare_func = desc.compare_enable
                                ? map_compare_func(desc.compare_function)
                                : V_008F30_SQ_TEX_DEPTH_COMPARE_NEVER;
    ss.unnormalized_coords = desc.normalized_coords ? 0u : 1u;
    ss.cube_wrap = desc.cube_seams ? 0u : 1u;
    ss.trunc_coord = (desc.min_filter == SamplerMinMagFilter::Nearest &&
                      desc.mag_filter == SamplerMinMagFilter::Nearest) ? 1u : 0u;
    ss.filter_mode = static_cast<uint32_t>(desc.reduction_mode); /* blend, min, max */
    ss.mag_filter = map_xy_filter(desc.mag_filter, use_aniso);
    ss.min_filter = map_xy_filter(desc.min_filter, use_aniso);
    ss.mip_filter = map_mip_filter(desc.mip_filter);
    ss.aniso_single_level = 1u;

    /* ClampToZero requires transparent black border regardless of border_color field. */
    const bool any_clamp_zero = (desc.s_address_mode == SamplerAddressMode::ClampToZero ||
                                 desc.t_address_mode == SamplerAddressMode::ClampToZero ||
                                 desc.r_address_mode == SamplerAddressMode::ClampToZero);
    ss.border_color_type = any_clamp_zero
                               ? V_008F3C_SQ_TEX_BORDER_COLOR_TRANS_BLACK
                               : map_border_color(desc.border_color);
    ss.border_color_ptr = ss.border_color_type == V_008F3C_SQ_TEX_BORDER_COLOR_REGISTER ? desc.border_color_index : 0u;
    const Gfx12SamplerLodClamps lod = sanitize_gfx12_sampler_lod(desc);
    ss.min_lod = lod.min_lod;
    ss.max_lod = lod.max_lod;
    ss.lod_bias = lod.lod_bias;

    std::memset(out_desc, 0, 4u * sizeof(uint32_t));
    ac_build_sampler_descriptor(impl_->info.gfx_level, &ss, out_desc);
    return true;
}

bool NativeSurfaceContext::build_buffer_texture_descriptor(PixelFormat format,
                                                           uint64_t gpu_va,
                                                           uint64_t elements,
                                                           uint32_t out_desc[8],
                                                           std::string &out_error) const {
    const PixelFormatInfo *fmt = lookup_pixel_format(format);
    if (!is_initialized() || !fmt || !out_desc || fmt->blk_w != 1u || fmt->blk_h != 1u ||
        fmt->is_depth || fmt->is_stencil) {
        out_error = "unsupported texture buffer format";
        return false;
    }
    if (gpu_va == 0ull || !is_canonical_gpu_va(gpu_va) || elements == 0ull || elements > UINT32_MAX) {
        out_error = "invalid texture buffer range";
        return false;
    }
    struct ac_buffer_state bs = {};
    bs.va = gpu_va;
    bs.size = elements; /* Structured bounds checking counts elements, not bytes. */
    bs.format = static_cast<enum pipe_format>(fmt->view_pipe_format);
    for (uint32_t i = 0u; i < 4u; ++i)
        bs.swizzle[i] = static_cast<enum pipe_swizzle>(fmt->pipe_swizzle[i]);
    bs.stride = fmt->bpe;
    bs.gfx10_oob_select = V_008F0C_OOB_SELECT_STRUCTURED_WITH_OFFSET;
    std::memset(out_desc, 0, 8u * sizeof(uint32_t));
    ac_build_buffer_descriptor(impl_->info.gfx_level, &bs, out_desc);
    return true;
}

bool NativeSurfaceContext::build_zero_page_image_sentinel(uint64_t zero_page_gpu_va,
                                                          uint32_t out_desc[8],
                                                          std::string &out_error) const {
    if (zero_page_gpu_va == 0ull || !is_canonical_gpu_va(zero_page_gpu_va)) {
        out_error = "zero_page_gpu_va must be non-zero canonical 48-bit VA";
        return false;
    }
    NativeTextureDesc td;
    td.texture_type = TextureType::Tex2D;
    td.pixel_format = PixelFormat::RGBA8Unorm;
    td.width = 1u;
    td.height = 1u;
    td.depth = 1u;
    td.mipmap_levels = 1u;
    td.array_length = 1u;
    td.sample_count = 1u;
    td.linear = true;
    td.allow_dcc = false;

    NativeSurfaceLayout layout;
    if (!compute_layout(td, layout, out_error))
        return false;

    NativeTextureViewDesc vd;
    vd.view_type = TextureType::Tex2D;
    vd.view_format = PixelFormat::RGBA8Unorm;
    vd.allow_dcc = false;
    vd.write_compress_enable = false;
    return build_image_descriptor(layout, zero_page_gpu_va, vd, out_desc, out_error);
}

/* ---- NativeDescriptorHeap (Tier-2 Global Descriptor Heap) ---- */

bool NativeDescriptorHeap::init(uint32_t *cpu_backing,
                                uint64_t gpu_va,
                                uint32_t heap_count,
                                uint32_t stride_dwords,
                                const uint32_t *sentinel_desc,
                                std::string &out_error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!cpu_backing || gpu_va == 0ull || !is_canonical_gpu_va(gpu_va) || !sentinel_desc) {
        out_error = "invalid NativeDescriptorHeap backing or sentinel";
        return false;
    }
    /* At least 1 allocatable slot plus 1 mandatory sentinel slot at heap_count - 1. */
    if (heap_count < 2u) {
        out_error = "Tier-2 descriptor heap requires heap_count >= 2 (usable + sentinel)";
        return false;
    }
    if (stride_dwords != kImageDescDwords && stride_dwords != kSamplerDescDwords) {
        out_error = "descriptor stride must be 8 DW (SQ_IMG_RSRC) or 4 DW (SQ_IMG_SAMP)";
        return false;
    }
    bool sentinel_nonzero = false;
    for (uint32_t i = 0u; i < stride_dwords; ++i) {
        if (sentinel_desc[i] != 0u) {
            sentinel_nonzero = true;
            break;
        }
    }
    if (!sentinel_nonzero) {
        out_error = "Tier-2 sentinel descriptor must be a valid non-zero hardware descriptor";
        return false;
    }

    cpu_backing_ = cpu_backing;
    gpu_va_ = gpu_va;
    heap_count_ = heap_count;
    sentinel_index_ = heap_count - 1u;
    stride_dwords_ = stride_dwords;
    sentinel_.fill(0u);
    std::memcpy(sentinel_.data(), sentinel_desc, stride_dwords * sizeof(uint32_t));

    /* Pre-fill EVERY slot (including reserved sentinel_index_) with the valid sentinel. */
    for (uint32_t idx = 0u; idx < heap_count_; ++idx) {
        std::memcpy(cpu_backing_ + static_cast<size_t>(idx) * stride_dwords_,
                    sentinel_.data(), stride_dwords_ * sizeof(uint32_t));
    }

    occupied_.assign(sentinel_index_, 0u);
    free_stack_.clear();
    free_stack_.reserve(sentinel_index_);
    for (uint32_t i = sentinel_index_; i > 0u; --i) {
        free_stack_.push_back(i - 1u);
    }
    allocated_ = 0u;
    initialized_ = true;
    return true;
}

bool NativeDescriptorHeap::grow(uint32_t *cpu_backing, uint64_t gpu_va, uint32_t heap_count) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_ || !cpu_backing || gpu_va == 0ull || !is_canonical_gpu_va(gpu_va) ||
        heap_count <= heap_count_)
        return false;
    /* The old sentinel slot already holds the sentinel, so it becomes an ordinary free slot. */
    std::memcpy(cpu_backing, cpu_backing_,
                static_cast<size_t>(heap_count_) * stride_dwords_ * sizeof(uint32_t));
    for (uint32_t idx = heap_count_; idx < heap_count; ++idx) {
        std::memcpy(cpu_backing + static_cast<size_t>(idx) * stride_dwords_, sentinel_.data(),
                    stride_dwords_ * sizeof(uint32_t));
    }
    std::vector<uint32_t> free_slots;
    free_slots.reserve(free_stack_.size() + heap_count - heap_count_);
    for (uint32_t i = heap_count - 1u; i > sentinel_index_; --i)
        free_slots.push_back(i - 1u);
    free_slots.insert(free_slots.end(), free_stack_.begin(), free_stack_.end());
    free_stack_.swap(free_slots);
    occupied_.resize(heap_count - 1u, 0u);
    cpu_backing_ = cpu_backing;
    gpu_va_ = gpu_va;
    heap_count_ = heap_count;
    sentinel_index_ = heap_count - 1u;
    return true;
}

bool NativeDescriptorHeap::alloc_slot(uint32_t &out_index) {
    out_index = sentinel_index_;
    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_ || free_stack_.empty())
        return false;

    const uint32_t idx = free_stack_.back();
    free_stack_.pop_back();
    occupied_[idx] = 1u;
    ++allocated_;
    out_index = idx;
    return true;
}

bool NativeDescriptorHeap::alloc_range(uint32_t count, uint32_t &out_first) {
    std::lock_guard<std::mutex> lock(mu_);
    out_first = sentinel_index_;
    if (!initialized_ || count == 0u || count > free_stack_.size())
        return false;
    uint32_t run = 0u;
    for (uint32_t idx = 0u; idx < sentinel_index_; ++idx) {
        run = occupied_[idx] ? 0u : run + 1u;
        if (run < count)
            continue;
        const uint32_t first = idx + 1u - count;
        for (uint32_t i = first; i <= idx; ++i)
            occupied_[i] = 1u;
        free_stack_.erase(std::remove_if(free_stack_.begin(), free_stack_.end(),
                                         [&](uint32_t slot) { return slot >= first && slot <= idx; }),
                          free_stack_.end());
        allocated_ += count;
        out_first = first;
        return true;
    }
    return false;
}

bool NativeDescriptorHeap::write_descriptor(uint32_t index, const uint32_t *desc_dwords) {
    if (!desc_dwords)
        return false;
    std::lock_guard<std::mutex> lock(mu_);
    /* Never allow overwriting the reserved sentinel slot or unallocated slots. */
    if (!initialized_ || index >= sentinel_index_ || !occupied_[index])
        return false;

    std::memcpy(cpu_backing_ + static_cast<size_t>(index) * stride_dwords_,
                desc_dwords, stride_dwords_ * sizeof(uint32_t));
    return true;
}

bool NativeDescriptorHeap::free_slot(uint32_t index) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_ || index >= sentinel_index_ || !occupied_[index])
        return false;

    /* Revert freed slot immediately to the valid zero-page sentinel descriptor. */
    std::memcpy(cpu_backing_ + static_cast<size_t>(index) * stride_dwords_,
                sentinel_.data(), stride_dwords_ * sizeof(uint32_t));
    occupied_[index] = 0u;
    free_stack_.push_back(index);
    --allocated_;
    return true;
}

bool NativeDescriptorHeap::read_descriptor(uint32_t index, uint32_t *out_dwords) const {
    if (!out_dwords)
        return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (!initialized_ || index >= heap_count_)
        return false;

    std::memcpy(out_dwords,
                cpu_backing_ + static_cast<size_t>(index) * stride_dwords_,
                stride_dwords_ * sizeof(uint32_t));
    return true;
}

uint32_t NativeDescriptorHeap::allocated_count() const {
    std::lock_guard<std::mutex> lock(mu_);
    return allocated_;
}

} // namespace gm::native
