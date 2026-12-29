/*
 * gm_texture_format.c - Implementation of format tables, integer clear
 * saturation, depth/stencil/MSAA validation, plane bounds, layout transitions, and HIC.
 */
#include "gm_texture_format.h"

#include <math.h>

#define GM_ASP_C  VK_IMAGE_ASPECT_COLOR_BIT
#define GM_ASP_D  VK_IMAGE_ASPECT_DEPTH_BIT
#define GM_ASP_S  VK_IMAGE_ASPECT_STENCIL_BIT
#define GM_ASP_DS (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)

static const gm_fmt_info_t k_fmt_a8_native = {
    GM_PF_A8Unorm, VK_FORMAT_A8_UNORM_KHR, VK_FORMAT_UNDEFINED, VK_FORMAT_A8_UNORM_KHR,
    1, 1, 1, 8, GM_FMT_KIND_UNORM, false, GM_ASP_C, GM_ASP_C, GM_ASP_C,
};

static const gm_fmt_info_t k_fmt_table[] = {
    { GM_PF_A8Unorm,               VK_FORMAT_R8_UNORM,                 VK_FORMAT_UNDEFINED,         VK_FORMAT_R8_UNORM,            1, 1, 1,  8, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R8Unorm,               VK_FORMAT_R8_UNORM,                 VK_FORMAT_R8_SRGB,           VK_FORMAT_R8_UNORM,            1, 1, 1,  8, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R8Unorm_sRGB,          VK_FORMAT_R8_SRGB,                  VK_FORMAT_R8_UNORM,          VK_FORMAT_R8_UNORM,            1, 1, 1,  8, GM_FMT_KIND_UNORM,   true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R8Snorm,               VK_FORMAT_R8_SNORM,                 VK_FORMAT_UNDEFINED,         VK_FORMAT_R8_SNORM,            1, 1, 1,  8, GM_FMT_KIND_SNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R8Uint,                VK_FORMAT_R8_UINT,                  VK_FORMAT_UNDEFINED,         VK_FORMAT_R8_UINT,             1, 1, 1,  8, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R8Sint,                VK_FORMAT_R8_SINT,                  VK_FORMAT_UNDEFINED,         VK_FORMAT_R8_SINT,             1, 1, 1,  8, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R16Unorm,              VK_FORMAT_R16_UNORM,                VK_FORMAT_UNDEFINED,         VK_FORMAT_R16_UNORM,           2, 1, 1, 16, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R16Snorm,              VK_FORMAT_R16_SNORM,                VK_FORMAT_UNDEFINED,         VK_FORMAT_R16_SNORM,           2, 1, 1, 16, GM_FMT_KIND_SNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R16Uint,               VK_FORMAT_R16_UINT,                 VK_FORMAT_UNDEFINED,         VK_FORMAT_R16_UINT,            2, 1, 1, 16, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R16Sint,               VK_FORMAT_R16_SINT,                 VK_FORMAT_UNDEFINED,         VK_FORMAT_R16_SINT,            2, 1, 1, 16, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R16Float,              VK_FORMAT_R16_SFLOAT,               VK_FORMAT_UNDEFINED,         VK_FORMAT_R16_SFLOAT,          2, 1, 1, 16, GM_FMT_KIND_FLOAT,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG8Unorm,              VK_FORMAT_R8G8_UNORM,               VK_FORMAT_R8G8_SRGB,         VK_FORMAT_R8G8_UNORM,          2, 1, 2,  8, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG8Unorm_sRGB,         VK_FORMAT_R8G8_SRGB,                VK_FORMAT_R8G8_UNORM,        VK_FORMAT_R8G8_UNORM,          2, 1, 2,  8, GM_FMT_KIND_UNORM,   true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG8Snorm,              VK_FORMAT_R8G8_SNORM,               VK_FORMAT_UNDEFINED,         VK_FORMAT_R8G8_SNORM,          2, 1, 2,  8, GM_FMT_KIND_SNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG8Uint,               VK_FORMAT_R8G8_UINT,                VK_FORMAT_UNDEFINED,         VK_FORMAT_R8G8_UINT,           2, 1, 2,  8, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG8Sint,               VK_FORMAT_R8G8_SINT,                VK_FORMAT_UNDEFINED,         VK_FORMAT_R8G8_SINT,           2, 1, 2,  8, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R32Uint,               VK_FORMAT_R32_UINT,                 VK_FORMAT_UNDEFINED,         VK_FORMAT_R32_UINT,            4, 1, 1, 32, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R32Sint,               VK_FORMAT_R32_SINT,                 VK_FORMAT_UNDEFINED,         VK_FORMAT_R32_SINT,            4, 1, 1, 32, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_R32Float,              VK_FORMAT_R32_SFLOAT,               VK_FORMAT_UNDEFINED,         VK_FORMAT_R32_SFLOAT,          4, 1, 1, 32, GM_FMT_KIND_FLOAT,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG16Unorm,             VK_FORMAT_R16G16_UNORM,             VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16_UNORM,        4, 1, 2, 16, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG16Snorm,             VK_FORMAT_R16G16_SNORM,             VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16_SNORM,        4, 1, 2, 16, GM_FMT_KIND_SNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG16Uint,              VK_FORMAT_R16G16_UINT,              VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16_UINT,         4, 1, 2, 16, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG16Sint,              VK_FORMAT_R16G16_SINT,              VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16_SINT,         4, 1, 2, 16, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG16Float,             VK_FORMAT_R16G16_SFLOAT,            VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16_SFLOAT,       4, 1, 2, 16, GM_FMT_KIND_FLOAT,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA8Unorm,            VK_FORMAT_R8G8B8A8_UNORM,           VK_FORMAT_R8G8B8A8_SRGB,     VK_FORMAT_R8G8B8A8_UNORM,      4, 1, 4,  8, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA8Unorm_sRGB,       VK_FORMAT_R8G8B8A8_SRGB,            VK_FORMAT_R8G8B8A8_UNORM,    VK_FORMAT_R8G8B8A8_UNORM,      4, 1, 4,  8, GM_FMT_KIND_UNORM,   true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA8Snorm,            VK_FORMAT_R8G8B8A8_SNORM,           VK_FORMAT_UNDEFINED,         VK_FORMAT_R8G8B8A8_SNORM,      4, 1, 4,  8, GM_FMT_KIND_SNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA8Uint,             VK_FORMAT_R8G8B8A8_UINT,            VK_FORMAT_UNDEFINED,         VK_FORMAT_R8G8B8A8_UINT,       4, 1, 4,  8, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA8Sint,             VK_FORMAT_R8G8B8A8_SINT,            VK_FORMAT_UNDEFINED,         VK_FORMAT_R8G8B8A8_SINT,       4, 1, 4,  8, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BGRA8Unorm,            VK_FORMAT_B8G8R8A8_UNORM,           VK_FORMAT_B8G8R8A8_SRGB,     VK_FORMAT_B8G8R8A8_UNORM,      4, 1, 4,  8, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BGRA8Unorm_sRGB,       VK_FORMAT_B8G8R8A8_SRGB,            VK_FORMAT_B8G8R8A8_UNORM,    VK_FORMAT_B8G8R8A8_UNORM,      4, 1, 4,  8, GM_FMT_KIND_UNORM,   true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGB10A2Unorm,          VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_UNDEFINED,         VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4, 1, 4, 10, GM_FMT_KIND_UNORM, false, GM_ASP_C, GM_ASP_C, GM_ASP_C  },
    { GM_PF_RGB10A2Uint,           VK_FORMAT_A2B10G10R10_UINT_PACK32,  VK_FORMAT_UNDEFINED,         VK_FORMAT_A2B10G10R10_UINT_PACK32,  4, 1, 4, 10, GM_FMT_KIND_UINT,  false, GM_ASP_C, GM_ASP_C, GM_ASP_C  },
    { GM_PF_RG11B10Float,          VK_FORMAT_B10G11R11_UFLOAT_PACK32,  VK_FORMAT_UNDEFINED,         VK_FORMAT_B10G11R11_UFLOAT_PACK32,  4, 1, 3, 11, GM_FMT_KIND_FLOAT, false, GM_ASP_C, GM_ASP_C, GM_ASP_C  },
    { GM_PF_RGB9E5Float,           VK_FORMAT_E5B9G9R9_UFLOAT_PACK32,   VK_FORMAT_UNDEFINED,         VK_FORMAT_R32_UINT,            4, 1, 3,  9, GM_FMT_KIND_FLOAT,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BGR10A2Unorm,          VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_FORMAT_UNDEFINED,         VK_FORMAT_A2R10G10B10_UNORM_PACK32, 4, 1, 4, 10, GM_FMT_KIND_UNORM, false, GM_ASP_C, GM_ASP_C, GM_ASP_C  },
    { GM_PF_RG32Uint,              VK_FORMAT_R32G32_UINT,              VK_FORMAT_UNDEFINED,         VK_FORMAT_R32G32_UINT,         8, 1, 2, 32, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG32Sint,              VK_FORMAT_R32G32_SINT,              VK_FORMAT_UNDEFINED,         VK_FORMAT_R32G32_SINT,         8, 1, 2, 32, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RG32Float,             VK_FORMAT_R32G32_SFLOAT,            VK_FORMAT_UNDEFINED,         VK_FORMAT_R32G32_SFLOAT,       8, 1, 2, 32, GM_FMT_KIND_FLOAT,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA16Unorm,           VK_FORMAT_R16G16B16A16_UNORM,       VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16B16A16_UNORM,  8, 1, 4, 16, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA16Snorm,           VK_FORMAT_R16G16B16A16_SNORM,       VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16B16A16_SNORM,  8, 1, 4, 16, GM_FMT_KIND_SNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA16Uint,            VK_FORMAT_R16G16B16A16_UINT,        VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16B16A16_UINT,   8, 1, 4, 16, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA16Sint,            VK_FORMAT_R16G16B16A16_SINT,        VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16B16A16_SINT,   8, 1, 4, 16, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA16Float,           VK_FORMAT_R16G16B16A16_SFLOAT,      VK_FORMAT_UNDEFINED,         VK_FORMAT_R16G16B16A16_SFLOAT, 8, 1, 4, 16, GM_FMT_KIND_FLOAT,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA32Uint,            VK_FORMAT_R32G32B32A32_UINT,        VK_FORMAT_UNDEFINED,         VK_FORMAT_R32G32B32A32_UINT,  16, 1, 4, 32, GM_FMT_KIND_UINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA32Sint,            VK_FORMAT_R32G32B32A32_SINT,        VK_FORMAT_UNDEFINED,         VK_FORMAT_R32G32B32A32_SINT,  16, 1, 4, 32, GM_FMT_KIND_SINT,    false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_RGBA32Float,           VK_FORMAT_R32G32B32A32_SFLOAT,      VK_FORMAT_UNDEFINED,         VK_FORMAT_R32G32B32A32_SFLOAT,16, 1, 4, 32, GM_FMT_KIND_FLOAT,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC1_RGBA,              VK_FORMAT_BC1_RGBA_UNORM_BLOCK,     VK_FORMAT_BC1_RGBA_SRGB_BLOCK, VK_FORMAT_UNDEFINED,         8, 4, 4,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC1_RGBA_sRGB,         VK_FORMAT_BC1_RGBA_SRGB_BLOCK,      VK_FORMAT_BC1_RGBA_UNORM_BLOCK,VK_FORMAT_UNDEFINED,         8, 4, 4,  0, GM_FMT_KIND_BC,      true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC2_RGBA,              VK_FORMAT_BC2_UNORM_BLOCK,          VK_FORMAT_BC2_SRGB_BLOCK,    VK_FORMAT_UNDEFINED,          16, 4, 4,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC2_RGBA_sRGB,         VK_FORMAT_BC2_SRGB_BLOCK,           VK_FORMAT_BC2_UNORM_BLOCK,   VK_FORMAT_UNDEFINED,          16, 4, 4,  0, GM_FMT_KIND_BC,      true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC3_RGBA,              VK_FORMAT_BC3_UNORM_BLOCK,          VK_FORMAT_BC3_SRGB_BLOCK,    VK_FORMAT_UNDEFINED,          16, 4, 4,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC3_RGBA_sRGB,         VK_FORMAT_BC3_SRGB_BLOCK,           VK_FORMAT_BC3_UNORM_BLOCK,   VK_FORMAT_UNDEFINED,          16, 4, 4,  0, GM_FMT_KIND_BC,      true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC4_RUnorm,            VK_FORMAT_BC4_UNORM_BLOCK,          VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           8, 4, 1,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC4_RSnorm,            VK_FORMAT_BC4_SNORM_BLOCK,          VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           8, 4, 1,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC5_RGUnorm,           VK_FORMAT_BC5_UNORM_BLOCK,          VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,          16, 4, 2,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC5_RGSnorm,           VK_FORMAT_BC5_SNORM_BLOCK,          VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,          16, 4, 2,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC6H_RGBFloat,         VK_FORMAT_BC6H_SFLOAT_BLOCK,        VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,          16, 4, 3,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC6H_RGBUfloat,        VK_FORMAT_BC6H_UFLOAT_BLOCK,        VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,          16, 4, 3,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC7_RGBAUnorm,         VK_FORMAT_BC7_UNORM_BLOCK,          VK_FORMAT_BC7_SRGB_BLOCK,    VK_FORMAT_UNDEFINED,          16, 4, 4,  0, GM_FMT_KIND_BC,      false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BC7_RGBAUnorm_sRGB,    VK_FORMAT_BC7_SRGB_BLOCK,           VK_FORMAT_BC7_UNORM_BLOCK,   VK_FORMAT_UNDEFINED,          16, 4, 4,  0, GM_FMT_KIND_BC,      true,  GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_GBGR422,               VK_FORMAT_G8B8G8R8_422_UNORM,       VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           2, 1, 3,  8, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_BGRG422,               VK_FORMAT_B8G8R8G8_422_UNORM,       VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           2, 1, 3,  8, GM_FMT_KIND_UNORM,   false, GM_ASP_C,  GM_ASP_C,  GM_ASP_C  },
    { GM_PF_Depth16Unorm,          VK_FORMAT_D16_UNORM,                VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           2, 1, 1, 16, GM_FMT_KIND_DEPTH,   false, GM_ASP_D,  GM_ASP_D,  GM_ASP_D  },
    { GM_PF_Depth32Float,          VK_FORMAT_D32_SFLOAT,               VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           4, 1, 1, 32, GM_FMT_KIND_DEPTH,   false, GM_ASP_D,  GM_ASP_D,  GM_ASP_D  },
    { GM_PF_Stencil8,              VK_FORMAT_S8_UINT,                  VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           1, 1, 1,  8, GM_FMT_KIND_STENCIL, false, GM_ASP_S,  GM_ASP_S,  GM_ASP_S  },
    { GM_PF_Depth32Float_Stencil8, VK_FORMAT_D32_SFLOAT_S8_UINT,       VK_FORMAT_UNDEFINED,         VK_FORMAT_UNDEFINED,           8, 1, 2, 32, GM_FMT_KIND_DS,      false, GM_ASP_D,  GM_ASP_DS, GM_ASP_D  },
};

const gm_fmt_info_t *gm_fmt_lookup(uint32_t mtl_pixel_format) {
    for (size_t i = 0u; i < sizeof(k_fmt_table) / sizeof(k_fmt_table[0]); ++i) {
        if (k_fmt_table[i].mtl_fmt == mtl_pixel_format) return &k_fmt_table[i];
    }
    return NULL;
}

const gm_fmt_info_t *gm_fmt_image_lookup(uint32_t mtl_pixel_format, bool native_a8, bool pixel_format_view) {
    /* Native A8 is in Vulkan's separate 8-bit alpha view class. */
    if (mtl_pixel_format == GM_PF_A8Unorm && native_a8 && !pixel_format_view)
        return &k_fmt_a8_native;
    return gm_fmt_lookup(mtl_pixel_format);
}

const gm_fmt_info_t *gm_fmt_color_view_lookup(uint32_t base_fmt, VkFormat base_vk_fmt,
                                            uint32_t view_fmt) {
    if (!gm_fmt_view_compatible(base_fmt, view_fmt)) return NULL;
    if (base_vk_fmt == VK_FORMAT_A8_UNORM_KHR)
        return view_fmt == GM_PF_A8Unorm ? &k_fmt_a8_native : NULL;
    return gm_fmt_lookup(view_fmt);
}

bool gm_fmt_is_depth(uint32_t mtl_pixel_format) {
    const gm_fmt_info_t *f = gm_fmt_lookup(mtl_pixel_format);
    return f && (f->kind == GM_FMT_KIND_DEPTH || f->kind == GM_FMT_KIND_DS);
}

bool gm_fmt_is_stencil(uint32_t mtl_pixel_format) {
    const gm_fmt_info_t *f = gm_fmt_lookup(mtl_pixel_format);
    return f && (f->kind == GM_FMT_KIND_STENCIL || f->kind == GM_FMT_KIND_DS);
}

bool gm_fmt_is_depth_stencil(uint32_t mtl_pixel_format) {
    return gm_fmt_is_depth(mtl_pixel_format) || gm_fmt_is_stencil(mtl_pixel_format);
}

bool gm_fmt_is_422(uint32_t mtl_pixel_format) {
    return mtl_pixel_format == GM_PF_GBGR422 || mtl_pixel_format == GM_PF_BGRG422;
}

bool gm_fmt_view_compatible(uint32_t base_fmt, uint32_t view_fmt) {
    if (base_fmt == GM_PF_Depth32Float_Stencil8 && view_fmt == GM_PF_X32_Stencil8) return true;
    if (gm_fmt_is_422(base_fmt) || gm_fmt_is_422(view_fmt)) {
        return gm_fmt_is_422(base_fmt) && gm_fmt_is_422(view_fmt);
    }
    if (base_fmt == view_fmt) return gm_fmt_lookup(base_fmt) != NULL;
    const gm_fmt_info_t *a = gm_fmt_lookup(base_fmt);
    const gm_fmt_info_t *b = gm_fmt_lookup(view_fmt);
    if (!a || !b) return false;
    if (a->kind == GM_FMT_KIND_DEPTH || a->kind == GM_FMT_KIND_STENCIL || a->kind == GM_FMT_KIND_DS ||
        b->kind == GM_FMT_KIND_DEPTH || b->kind == GM_FMT_KIND_STENCIL || b->kind == GM_FMT_KIND_DS) {
        return false;
    }
    if (a->block_dim != b->block_dim) return false;
    if (a->block_dim > 1u) {
        /* Compressed formats: only UNORM <-> sRGB partner views. */
        return a->srgb_partner == b->vk_fmt;
    }
    return a->bytes_per_block == b->bytes_per_block;
}

uint32_t gm_tex_copy_bpp(VkFormat vk_fmt, uint32_t raw_bpp, VkImageAspectFlags copy_aspect) {
    if (copy_aspect == VK_IMAGE_ASPECT_STENCIL_BIT) return 1u;
    if (copy_aspect == VK_IMAGE_ASPECT_DEPTH_BIT && vk_fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) return 4u;
    return raw_bpp ? raw_bpp : 4u;
}

VkImageAspectFlags gm_tex_blit_copy_aspect(uint32_t mtl_pixel_format,
                                           VkImageAspectFlags fmt_copy_aspect,
                                           bool opt_depth,
                                           bool opt_stencil) {
    if (opt_depth) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (opt_stencil) return VK_IMAGE_ASPECT_STENCIL_BIT;
    if (mtl_pixel_format == GM_PF_X32_Stencil8 || mtl_pixel_format == GM_PF_Stencil8) {
        return VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    return fmt_copy_aspect ? fmt_copy_aspect : VK_IMAGE_ASPECT_COLOR_BIT;
}

static uint32_t gm_clamp_u32_from_double(double v, uint32_t hi) {
    if (isnan(v) || v <= 0.0) return 0u;
    if (v >= (double)hi) return hi;
    return (uint32_t)v;
}

static int32_t gm_clamp_i32_from_double(double v, int32_t lo, int32_t hi) {
    if (isnan(v)) return 0;
    if (v <= (double)lo) return lo;
    if (v >= (double)hi) return hi;
    return (int32_t)v;
}

bool gm_intfmt_clear_value(uint32_t mtl_pixel_format, const double rgba[4], VkClearColorValue *out) {
    if (!rgba || !out) return false;
    const gm_fmt_info_t *f = gm_fmt_lookup(mtl_pixel_format);
    if (!f || (f->kind != GM_FMT_KIND_UINT && f->kind != GM_FMT_KIND_SINT)) return false;
    memset(out, 0, sizeof(*out));

    if (f->kind == GM_FMT_KIND_UINT) {
        uint32_t hi = UINT32_MAX;
        if (f->bits_per_channel == 8u) hi = 255u;
        else if (f->bits_per_channel == 10u) hi = 1023u;
        else if (f->bits_per_channel == 16u) hi = 65535u;
        for (int i = 0; i < 4; ++i) {
            uint32_t ch_hi = (f->bits_per_channel == 10u && i == 3) ? 3u : hi;
            out->uint32[i] = gm_clamp_u32_from_double(rgba[i], ch_hi);
        }
    } else {
        int32_t lo = INT32_MIN, hi = INT32_MAX;
        if (f->bits_per_channel == 8u) { lo = -128; hi = 127; }
        else if (f->bits_per_channel == 16u) { lo = -32768; hi = 32767; }
        for (int i = 0; i < 4; ++i) {
            out->int32[i] = gm_clamp_i32_from_double(rgba[i], lo, hi);
        }
    }
    return true;
}

uint32_t gm_intfmt_write_mask(uint32_t mtl_write_mask, uint8_t channels) {
    /* Metal MTLColorWriteMask: Red=8, Green=4, Blue=2, Alpha=1, Unspecialized=0x10 -> Vulkan RGBA bits 0..3. */
    if (mtl_write_mask == 0x10u) mtl_write_mask = 0x0Fu;
    uint32_t vk = 0u;
    if ((mtl_write_mask & 8u) && channels >= 1u) vk |= VK_COLOR_COMPONENT_R_BIT;
    if ((mtl_write_mask & 4u) && channels >= 2u) vk |= VK_COLOR_COMPONENT_G_BIT;
    if ((mtl_write_mask & 2u) && channels >= 3u) vk |= VK_COLOR_COMPONENT_B_BIT;
    if ((mtl_write_mask & 1u) && channels >= 4u) vk |= VK_COLOR_COMPONENT_A_BIT;
    return vk;
}

VkCompareOp gm_depth_compare_op(uint32_t mtl_compare_fn) {
    switch (mtl_compare_fn) {
    case 0u: return VK_COMPARE_OP_NEVER;
    case 1u: return VK_COMPARE_OP_LESS;
    case 2u: return VK_COMPARE_OP_EQUAL;
    case 3u: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 4u: return VK_COMPARE_OP_GREATER;
    case 5u: return VK_COMPARE_OP_NOT_EQUAL;
    case 6u: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case 7u: return VK_COMPARE_OP_ALWAYS;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

VkStencilOp gm_stencil_op(uint32_t mtl_stencil_op) {
    switch (mtl_stencil_op) {
    case 0u: return VK_STENCIL_OP_KEEP;
    case 1u: return VK_STENCIL_OP_ZERO;
    case 2u: return VK_STENCIL_OP_REPLACE;
    case 3u: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 4u: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 5u: return VK_STENCIL_OP_INVERT;
    case 6u: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 7u: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

bool gm_msaa_sample_count_valid(uint32_t samples, uint32_t device_sample_mask, uint32_t tex_type) {
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) return false;
    if ((device_sample_mask & samples) == 0u) return false;
    if (tex_type == GM_TEX_2D_MS || tex_type == GM_TEX_2D_MS_ARR)
        return samples > 1u;
    return samples == 1u;
}

VkAttachmentStoreOp gm_store_action_vk(uint32_t mtl_store_action, bool has_resolve) {
    /* Metal: 0=DontCare, 1=Store, 2=MultisampleResolve, 3=StoreAndMultisampleResolve */
    switch (mtl_store_action) {
    case 0u: return VK_ATTACHMENT_STORE_OP_DONT_CARE;
    case 1u: return VK_ATTACHMENT_STORE_OP_STORE;
    case 2u: return has_resolve ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
    case 3u: return VK_ATTACHMENT_STORE_OP_STORE;
    default: return VK_ATTACHMENT_STORE_OP_STORE;
    }
}

uint32_t gm_tex_max_mip_levels(uint32_t w, uint32_t h, uint32_t d) {
    uint32_t m = w > h ? w : h;
    if (d > m) m = d;
    if (m == 0u) return 0u;
    uint32_t lv = 1u;
    while (m > 1u) { m >>= 1u; lv++; }
    return lv;
}

bool gm_tex_validate_desc(const gm_tex_desc_t *desc, uint32_t max_dim_2d,
                          uint32_t max_dim_3d, uint32_t max_layers,
                          uint32_t device_sample_mask) {
    if (!desc) return false;
    if (!gm_fmt_lookup(desc->pixel_format)) return false;
    if (desc->width == 0u || desc->height == 0u || desc->depth == 0u) return false;
    if (desc->mipmap_level_count == 0u || desc->array_length == 0u) return false;
    if (gm_fmt_is_422(desc->pixel_format)) {
        /* Packed 4:2:2 requires 2D/2DArray, non-MSAA, and even horizontal texel count. */
        if ((desc->texture_type != GM_TEX_2D && desc->texture_type != GM_TEX_2D_ARRAY) ||
            desc->sample_count > 1u || (desc->width & 1u) != 0u) {
            return false;
        }
    }

    if (!gm_msaa_sample_count_valid(desc->sample_count, device_sample_mask, desc->texture_type))
        return false;

    switch (desc->texture_type) {
    case GM_TEX_1D:
    case GM_TEX_1D_ARRAY:
        if (desc->width > max_dim_2d || desc->height != 1u || desc->depth != 1u) return false;
        if (desc->texture_type == GM_TEX_1D && desc->array_length != 1u) return false;
        if (desc->array_length > max_layers) return false;
        break;
    case GM_TEX_2D:
    case GM_TEX_2D_ARRAY:
    case GM_TEX_2D_MS:
    case GM_TEX_2D_MS_ARR:
        if (desc->width > max_dim_2d || desc->height > max_dim_2d || desc->depth != 1u) return false;
        if ((desc->texture_type == GM_TEX_2D || desc->texture_type == GM_TEX_2D_MS) &&
            desc->array_length != 1u) return false;
        if ((desc->texture_type == GM_TEX_2D_MS || desc->texture_type == GM_TEX_2D_MS_ARR) &&
            desc->mipmap_level_count != 1u) return false;
        if (desc->array_length > max_layers) return false;
        break;
    case GM_TEX_CUBE:
    case GM_TEX_CUBE_ARRAY:
        if (desc->width != desc->height || desc->width > max_dim_2d || desc->depth != 1u) return false;
        if (desc->texture_type == GM_TEX_CUBE && desc->array_length != 1u) return false;
        if ((uint64_t)desc->array_length * 6ull > (uint64_t)max_layers) return false;
        break;
    case GM_TEX_3D:
        if (desc->width > max_dim_3d || desc->height > max_dim_3d || desc->depth > max_dim_3d) return false;
        if (desc->array_length != 1u) return false;
        break;
    case GM_TEX_BUFFER:
        if (desc->height != 1u || desc->depth != 1u || desc->mipmap_level_count != 1u ||
            desc->array_length != 1u) return false;
        break;
    default:
        return false;
    }

    uint32_t max_mips = gm_tex_max_mip_levels(desc->width, desc->height, desc->depth);
    if (desc->mipmap_level_count > max_mips) return false;
    return true;
}

bool gm_tex_validate_view(const gm_tex_desc_t *parent,
                          uint32_t view_fmt, uint32_t view_type,
                          uint32_t base_mip, uint32_t mip_count,
                          uint32_t base_slice, uint32_t slice_count,
                          uint32_t restricted_usage) {
    if (!parent || mip_count == 0u || slice_count == 0u) return false;
    if (!gm_fmt_view_compatible(parent->pixel_format, view_fmt)) return false;
    if (base_mip >= parent->mipmap_level_count ||
        mip_count > parent->mipmap_level_count - base_mip) return false;

    uint32_t total_slices = parent->array_length;
    if (parent->texture_type == GM_TEX_CUBE || parent->texture_type == GM_TEX_CUBE_ARRAY)
        total_slices *= 6u;
    if (base_slice >= total_slices || slice_count > total_slices - base_slice) return false;

    if (view_type == GM_TEX_CUBE && slice_count != 6u) return false;
    if (view_type == GM_TEX_CUBE_ARRAY && (slice_count % 6u) != 0u) return false;
    if ((view_type == GM_TEX_1D || view_type == GM_TEX_2D || view_type == GM_TEX_2D_MS) &&
        slice_count != 1u) return false;

    if (restricted_usage != 0u && parent->usage != 0u &&
        (restricted_usage & ~parent->usage) != 0u) return false;
    return true;
}

bool gm_tex_swizzle_valid(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    /* Metal MTLTextureSwizzle values 0..5 (Zero, One, Red, Green, Blue, Alpha). */
    return r <= 5u && g <= 5u && b <= 5u && a <= 5u;
}

bool gm_tex_linear_over_buffer_ok(uint32_t tex_type, uint32_t mtl_fmt,
                                  uint32_t mip_levels, uint32_t array_len,
                                  uint64_t bytes_per_row, uint64_t pitch_align,
                                  bool disable_env, bool imported_env, bool is_imported) {
    if (disable_env) return false;
    if (is_imported && !imported_env) return false;
    if (tex_type != GM_TEX_2D || mip_levels != 1u || array_len != 1u) return false;
    const gm_fmt_info_t *f = gm_fmt_lookup(mtl_fmt);
    if (!f || f->block_dim != 1u || gm_fmt_is_depth_stencil(mtl_fmt) || gm_fmt_is_422(mtl_fmt)) return false;
    if (bytes_per_row == 0u) return false;
    if (pitch_align > 1ull && (bytes_per_row % pitch_align) != 0ull) return false;
    return true;
}

uint64_t gm_tex_min_row_bytes(uint32_t width, uint32_t bytes_per_block, uint32_t block_dim) {
    if (width == 0u || bytes_per_block == 0u || block_dim == 0u) return 0ull;
    const uint64_t blocks_x = ((uint64_t)width + (uint64_t)block_dim - 1ull) / (uint64_t)block_dim;
    if (blocks_x == 0ull || blocks_x > UINT64_MAX / (uint64_t)bytes_per_block) return 0ull;
    return blocks_x * (uint64_t)bytes_per_block;
}

bool gm_ioaccel_tex_preflight_ok(const gm_ioaccel_tex_preflight_t *p) {
    if (!p) return false;
    /* MTLIOAccelTexture IOSurface ioaccel_vram supports only single-level, non-MSAA, 2D textures. */
    if (p->texture_type != GM_TEX_2D) return false;
    if (p->mipmap_level_count != 1u || p->array_length != 1u ||
        p->sample_count != 1u || p->depth != 1u) {
        return false;
    }
    if (p->max_dim_2d == 0u) return false;
    if (p->width == 0u || p->height == 0u ||
        p->width > p->max_dim_2d || p->height > p->max_dim_2d) {
        return false;
    }
    /* Metal allows Shared (0), Managed (1), and Private (2 — required by
     * newSharedTextureWithDescriptor: / newSharedTextureWithHandle:) on IOSurface
     * textures; only Memoryless (3) and unknown storage modes are invalid. */
    if (p->storage_mode > 2u) return false;

    /* Validate plane index against planeCount and restrict ioaccel_vram to single-plane surfaces
     * (multi-plane YUV falls back cleanly to host_import standin). */
    if (p->plane_count == 0u) {
        if (p->plane != 0u) return false;
    } else {
        if (p->plane >= p->plane_count) return false;
    }
    if (p->plane != 0u || p->plane_count > 1u) return false;
    /* ioaccel_vram imports the full IOSurface plane into shared VRAM:
     *   1. Kernel IOACCEL_RES_IMPORT enforces exact live plane geometry equality
     *      (width == liveW && height == liveH && bpr == liveBpr) and performs pageon/pageoff
     *      across the full plane.
     *   2. GFX12 SW_64KB_2D tiled BOs (and Inline DCC metadata blocks) derive their hardware
     *      tile pitch/height directly from the full plane dimensions; wrapping a sub-rect
     *      (width < plane_width or height < plane_height) would mismatch the tiled pitch/origin
     *      and corrupt scanlines. Keep sub-rect wraps strictly fail-closed to host_import standin. */
    if (p->plane_width == 0u || p->plane_height == 0u ||
        p->width != p->plane_width || p->height != p->plane_height) {
        return false;
    }

    /* ioaccel_vram linear shared VRAM requires uncompressed, non-depth/stencil color formats. */
    if (p->is_compressed || p->is_depth_stencil) return false;
    if (p->block_dim != 1u || p->bytes_per_block == 0u) return false;
    const uint64_t min_row_bytes = gm_tex_min_row_bytes(p->width, p->bytes_per_block, p->block_dim);
    if (min_row_bytes == 0ull) return false;

    /* Match Apple's _mtlValidateStrideTextureParameters (power-of-two IOSurface alignment):
     * fail closed to standin if bytes_per_row or plane_offset would trigger MTLReportFailure. */
    if (p->linear_align == 0ull || (p->linear_align & (p->linear_align - 1ull)) != 0ull) return false;
    if (p->bytes_per_row == 0ull || p->bytes_per_row < min_row_bytes) return false;
    if ((p->bytes_per_row % p->linear_align) != 0ull) return false;
    if ((p->bytes_per_row % (uint64_t)p->bytes_per_block) != 0ull) return false;
    if (p->bytes_per_row > (uint64_t)UINT32_MAX) return false;
    const uint64_t max_stride = (uint64_t)p->max_dim_2d * (uint64_t)p->bytes_per_block;
    if (p->bytes_per_row > max_stride) return false;

    /* Enforce overflow-safe plane offset alignment and IOSurface allocation bounds. */
    if ((p->plane_offset % p->linear_align) != 0ull) return false;
    if (p->bytes_per_row > UINT64_MAX / (uint64_t)p->height) return false;
    const uint64_t plane_bytes = p->bytes_per_row * (uint64_t)p->height;
    if (p->plane_offset > p->alloc_size || plane_bytes > p->alloc_size - p->plane_offset) {
        return false;
    }
    return true;
}

bool gm_ioaccel_tex_import_preflight_ok(uint32_t iosurface_id,
                                        const gm_ioaccel_tex_preflight_t *p) {
    if (iosurface_id == 0u || !gm_ioaccel_tex_preflight_ok(p)) return false;
    if (p->bytes_per_row > GM_IOACCEL_MAX_ROW_BYTES) return false;
    if (p->alloc_size == 0ull || p->alloc_size > GM_IOACCEL_MAX_BO_BYTES) return false;
    const uint64_t vram_pitch = (p->bytes_per_row + 255ull) & ~255ull;
    if (vram_pitch == 0ull || vram_pitch > GM_IOACCEL_MAX_ROW_BYTES) return false;
    if (vram_pitch > UINT64_MAX / (uint64_t)p->height) return false;
    const uint64_t plane_bytes = vram_pitch * (uint64_t)p->height;
    const uint64_t raw_bytes = (p->alloc_size > plane_bytes) ? p->alloc_size : plane_bytes;
    if (raw_bytes > UINT64_MAX - 4095ull) return false;
    const uint64_t aligned_bytes = (raw_bytes + 4095ull) & ~4095ull;
    if (aligned_bytes == 0ull || aligned_bytes > GM_IOACCEL_MAX_BO_BYTES) return false;
    return true;
}

static uint32_t gm_iosurface_fourcc_for_mtl_fmt(uint32_t mtl_pixel_format) {
    switch (mtl_pixel_format) {
    case GM_PF_BGRA8Unorm:
    case GM_PF_BGRA8Unorm_sRGB: return 0x42475241u; /* 'BGRA' */
    case GM_PF_RGBA8Unorm:
    case GM_PF_RGBA8Unorm_sRGB: return 0x52474241u; /* 'RGBA' */
    case GM_PF_RGBA16Float:     return 0x52476841u; /* 'RGhA' */
    case GM_PF_BGR10A2Unorm:    return 0x6C313072u; /* 'l10r' */
    case GM_PF_RGB10A2Unorm:    return 0x5231306Bu; /* 'R10k' */
    case GM_PF_BGRA10_XR:
    case GM_PF_BGRA10_XR_sRGB:  return 0x77343061u; /* 'w40a' */
    case GM_PF_BGR10_XR:
    case GM_PF_BGR10_XR_sRGB:   return 0x77333072u; /* 'w30r' */
    case GM_PF_R8Unorm:         return 0x4C303038u; /* 'L008' */
    case GM_PF_RG8Unorm:        return 0x32433038u; /* '2C08' */
    case GM_PF_GBGR422:         return 0x79757673u; /* 'yuvs' */
    case GM_PF_BGRG422:         return 0x32767579u; /* '2vuy' */
    default:                    return 0u;
    }
}

bool gm_shared_tex_iosurface_layout(uint32_t texture_type, uint32_t mtl_pixel_format,
                                    uint32_t width, uint32_t height, uint32_t depth,
                                    uint32_t mip_levels, uint32_t array_len, uint32_t sample_count,
                                    uint32_t bytes_per_pixel, bool is_compressed, bool is_depth_stencil,
                                    uint64_t linear_align, uint32_t max_dim_2d,
                                    gm_shared_tex_iosurface_props_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (texture_type != GM_TEX_2D) return false;
    if (mip_levels != 1u || array_len != 1u || sample_count != 1u || depth != 1u) return false;
    if (max_dim_2d == 0u || width == 0u || height == 0u ||
        width > max_dim_2d || height > max_dim_2d) {
        return false;
    }
    if (is_compressed || is_depth_stencil || bytes_per_pixel == 0u) return false;
    const uint64_t min_row = gm_tex_min_row_bytes(width, bytes_per_pixel, 1u);
    if (min_row == 0ull) return false;
    const uint64_t align = (linear_align > 0ull) ? linear_align : 256ull;
    const uint64_t rem = min_row % align;
    const uint64_t pad = (rem == 0ull) ? 0ull : (align - rem);
    if (min_row > UINT64_MAX - pad) return false;
    const uint64_t bpr = min_row + pad;
    if (bpr == 0ull || bpr > (uint64_t)UINT32_MAX) return false;
    if ((bpr % (uint64_t)bytes_per_pixel) != 0ull) return false;
    const uint64_t max_stride = (uint64_t)max_dim_2d * (uint64_t)bytes_per_pixel;
    if (bpr > max_stride) return false;
    if (bpr > UINT64_MAX / (uint64_t)height) return false;
    const uint64_t raw_bytes = bpr * (uint64_t)height;
    if (raw_bytes == 0ull || raw_bytes > UINT64_MAX - 4095ull) return false;
    const uint64_t alloc_size = (raw_bytes + 4095ull) & ~4095ull;

    out->width = width;
    out->height = height;
    out->bytes_per_element = bytes_per_pixel;
    out->bytes_per_row = (uint32_t)bpr;
    out->alloc_size = alloc_size;
    out->iosurface_pixel_format = gm_iosurface_fourcc_for_mtl_fmt(mtl_pixel_format);
    return true;
}

uint32_t gm_min_linear_texture_pitch_alignment(uint32_t mtl_pixel_format,
                                               uint64_t linear_align,
                                               bool must_match_exactly) {
    (void)must_match_exactly;
    const uint64_t base = (linear_align >= 256ull) ? linear_align : 256ull;
    const gm_fmt_info_t *f = gm_fmt_lookup(mtl_pixel_format);
    if (!f || f->bytes_per_block == 0u) return (uint32_t)base;
    const uint64_t blk = (uint64_t)f->bytes_per_block;
    const uint64_t rem = base % blk;
    const uint64_t aligned = (rem == 0ull) ? base : (base + (blk - rem));
    return (aligned > (uint64_t)UINT32_MAX) ? 256u : (uint32_t)aligned;
}

uint32_t gm_mtl_fmt_for_iosurface_fourcc(uint32_t fourcc, uint32_t bytes_per_element) {
    switch (fourcc) {
    case 0x42475241u: /* 'BGRA' */ return GM_PF_BGRA8Unorm;
    case 0x52474241u: /* 'RGBA' */ return GM_PF_RGBA8Unorm;
    case 0x52476841u: /* 'RGhA' */ return GM_PF_RGBA16Float;
    case 0x6C313072u: /* 'l10r' */ return GM_PF_BGR10A2Unorm;
    case 0x77333072u: /* 'w30r' */ return GM_PF_BGR10_XR;
    case 0x77343061u: /* 'w40a' */
    case 0x7734306Du: /* 'w40m' */ return GM_PF_BGRA10_XR;
    case 0x41423330u: /* 'AB30' */ return GM_PF_RGB10A2Unorm;
    case 0x5231306Bu: /* 'R10k' */ return GM_PF_RGB10A2Unorm;
    case 0x4C303038u: /* 'L008' */ return GM_PF_R8Unorm;
    case 0x32433038u: /* '2C08' */ return GM_PF_RG8Unorm;
    case 0x79757673u: /* 'yuvs' */
    case 0x59555932u: /* 'YUY2' */ return GM_PF_GBGR422;
    case 0x32767579u: /* '2vuy' */
    case 0x55595659u: /* 'UYVY' */ return GM_PF_BGRG422;
    case 0u:
        if (bytes_per_element == 8u) return GM_PF_RGBA16Float;
        if (bytes_per_element == 4u) return GM_PF_BGRA8Unorm;
        if (bytes_per_element == 2u) return GM_PF_RG8Unorm;
        if (bytes_per_element == 1u) return GM_PF_R8Unorm;
        return GM_PF_INVALID;
    default:
        return GM_PF_INVALID;
    }
}

bool gm_nocopy_tile_pool_eligible(bool has_deallocator, uint32_t usage,
                                  uint64_t length, uint64_t max_bytes,
                                  bool disable_env) {
    if (disable_env || !has_deallocator || length == 0ull || max_bytes == 0ull) return false;
    if (length > max_bytes) return false;
    /* MTLTextureUsageUnknown (0) is conservatively writable; MTLTextureUsageShaderWrite (2)
     * and MTLTextureUsageRenderTarget (4) require GPU writeback to caller's backing. */
    if (usage == 0u || (usage & (2u | 4u)) != 0u) return false;
    return true;
}

bool gm_buf_tex_linear_needs_host_barrier(bool is_buf_linear, bool host_read_only,
                                          bool linear_submitted, VkImageLayout layout) {
    if (!is_buf_linear) return false;
    if (!linear_submitted && layout == VK_IMAGE_LAYOUT_PREINITIALIZED) return true;
    return !host_read_only;
}

bool gm_buf_tex_fallback_skip_zero_ok(uint32_t tex_type, uint32_t mip_levels,
                                      uint32_t array_len, uint32_t depth,
                                      uint32_t sample_count) {
    return tex_type == GM_TEX_2D && mip_levels == 1u && array_len == 1u &&
           depth == 1u && sample_count == 1u;
}

void gm_plane_copy_rows(uint8_t *dst, const uint8_t *src, size_t width_bytes, size_t pitch, size_t rows) {
    if (width_bytes == pitch) {
        memcpy(dst, src, pitch * rows);
        return;
    }
    for (size_t y = 0; y < rows; ++y) memcpy(dst + pitch * y, src + pitch * y, width_bytes);
}

#if (defined(__x86_64__) || defined(__amd64__)) && defined(__SSE4_1__)
#include <smmintrin.h>
static void gm_wc_copy_span(uint8_t *dst, const uint8_t *src, size_t len) {
    size_t i = 0u;
    uintptr_t saddr = (uintptr_t)src;
    size_t misalign = (size_t)(saddr & 15u);
    if (misalign != 0u) {
        size_t head = 16u - misalign;
        if (head > len) head = len;
        memcpy(dst, src, head);
        dst += head;
        src += head;
        len -= head;
    }
    while (i + 64u <= len) {
        __m128i v0 = _mm_stream_load_si128((const __m128i *)(const void *)(src + i));
        __m128i v1 = _mm_stream_load_si128((const __m128i *)(const void *)(src + i + 16u));
        __m128i v2 = _mm_stream_load_si128((const __m128i *)(const void *)(src + i + 32u));
        __m128i v3 = _mm_stream_load_si128((const __m128i *)(const void *)(src + i + 48u));
        _mm_storeu_si128((__m128i *)(void *)(dst + i), v0);
        _mm_storeu_si128((__m128i *)(void *)(dst + i + 16u), v1);
        _mm_storeu_si128((__m128i *)(void *)(dst + i + 32u), v2);
        _mm_storeu_si128((__m128i *)(void *)(dst + i + 48u), v3);
        i += 64u;
    }
    while (i + 16u <= len) {
        __m128i v = _mm_stream_load_si128((const __m128i *)(const void *)(src + i));
        _mm_storeu_si128((__m128i *)(void *)(dst + i), v);
        i += 16u;
    }
    if (i < len) {
        memcpy(dst + i, src + i, len - i);
    }
}
#endif

void gm_plane_copy_rows_wc(uint8_t *dst, const uint8_t *src, size_t width_bytes, size_t pitch, size_t rows) {
    if (!dst || !src || width_bytes == 0u || rows == 0u) return;
#if (defined(__x86_64__) || defined(__amd64__)) && defined(__SSE4_1__)
    if (width_bytes == pitch) {
        gm_wc_copy_span(dst, src, pitch * rows);
        return;
    }
    for (size_t y = 0u; y < rows; ++y) {
        gm_wc_copy_span(dst + pitch * y, src + pitch * y, width_bytes);
    }
#else
    gm_plane_copy_rows(dst, src, width_bytes, pitch, rows);
#endif
}

gm_ioaccel_format_list_plan_t gm_ioaccel_format_list_plan(VkFormat base_vk_fmt,
                                                          VkFormat srgb_partner,
                                                          VkImageCreateFlags image_flags,
                                                          VkImageUsageFlags image_usage) {
    gm_ioaccel_format_list_plan_t plan;
    memset(&plan, 0, sizeof(plan));
    const bool is_mutable = (image_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0u;
    const bool has_storage = (image_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0u;
    const bool has_pair = (base_vk_fmt != VK_FORMAT_UNDEFINED &&
                           srgb_partner != VK_FORMAT_UNDEFINED &&
                           srgb_partner != base_vk_fmt);
    if (is_mutable && has_pair) {
        plan.formats[0] = base_vk_fmt;
        plan.formats[1] = srgb_partner;
        plan.format_count = 2u;
        plan.attach_format_list = true;
    }
    plan.dcc_pair_compatible = !has_storage && (!is_mutable || plan.attach_format_list);
    return plan;
}

bool gm_plane_validate(const gm_plane_geom_t *g, uint32_t bpp, uint64_t *req_bytes_out) {
    if (!g || bpp == 0u || g->bytes_per_element != bpp ||
        g->texture_width == 0u || g->texture_width > g->width ||
        g->texture_height == 0u || g->texture_height > g->height)
        return false;
    uint64_t min_row = (uint64_t)g->width * (uint64_t)bpp;
    if (g->bytes_per_row < min_row || g->bytes_per_row % bpp != 0u ||
        g->bytes_per_row / bpp > UINT32_MAX || g->offset % bpp != 0u) return false;
    if ((uint64_t)g->height > UINT64_MAX / g->bytes_per_row) return false;
    uint64_t span = (uint64_t)g->height * g->bytes_per_row;
    if (g->offset > g->total_bytes || span > g->total_bytes - g->offset) return false;
    if (req_bytes_out) *req_bytes_out = (uint64_t)g->texture_height * g->bytes_per_row;
    return true;
}

static void gm_layout_stage_access(VkImageLayout layout, bool is_src,
                                   VkPipelineStageFlags *stage, VkAccessFlags *access) {
    switch (layout) {
    case VK_IMAGE_LAYOUT_UNDEFINED:
        *stage = is_src ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        *access = 0u;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        *access = VK_ACCESS_TRANSFER_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        *access = VK_ACCESS_TRANSFER_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        *access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        *access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        *access = VK_ACCESS_SHADER_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT:
    case VK_IMAGE_LAYOUT_GENERAL:
    default:
        *stage = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                 VK_PIPELINE_STAGE_TRANSFER_BIT;
        *access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        break;
    }
}

gm_layout_barrier_t gm_tex_layout_barrier(VkImageLayout old_layout, VkImageLayout new_layout,
                                          bool unified_layouts) {
    gm_layout_barrier_t b;
    memset(&b, 0, sizeof(b));
    if (unified_layouts && old_layout == VK_IMAGE_LAYOUT_GENERAL && new_layout == VK_IMAGE_LAYOUT_GENERAL) {
        b.src_stage  = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        b.src_access = VK_ACCESS_MEMORY_WRITE_BIT;
        b.dst_stage  = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                       VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        b.dst_access = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        return b;
    }
    gm_layout_stage_access(old_layout, true, &b.src_stage, &b.src_access);
    gm_layout_stage_access(new_layout, false, &b.dst_stage, &b.dst_access);
    return b;
}

bool gm_hic_can_transfer(bool hic_supported, bool no_hic_env, bool is_optimal,
                         bool is_read, uint64_t transfer_bytes, uint64_t read_max_kb,
                         uint32_t ox, uint32_t oy, uint32_t oz,
                         uint32_t rw, uint32_t rh, uint32_t rd,
                         uint32_t mip_w, uint32_t mip_h, uint32_t mip_d) {
    if (!hic_supported || no_hic_env || !is_optimal) return false;
    if (rw == 0u || rh == 0u || rd == 0u || transfer_bytes == 0ull) return false;
    if (ox > mip_w || rw > mip_w - ox) return false;
    if (oy > mip_h || rh > mip_h - oy) return false;
    if (oz > mip_d || rd > mip_d - oz) return false;
    if (is_read && read_max_kb > 0ull && transfer_bytes > read_max_kb * 1024ull)
        return false;
    return true;
}

gm_buf_tex_write_action_t gm_tex_parent_buf_write_action(bool has_parent_buf,
                                                         bool is_buf_linear,
                                                         bool is_texel,
                                                         bool host_read_only) {
    if (!has_parent_buf || host_read_only) return GM_BUF_TEX_WRITE_NONE;
    if (is_buf_linear || is_texel) return GM_BUF_TEX_WRITE_DIRECT_BUF;
    return GM_BUF_TEX_WRITE_STAGE_IMG;
}

bool gm_tex_parent_buf_should_touch_managed(bool has_parent_buf) {
    return has_parent_buf;
}

static inline uint32_t gm_blit_mip_dim(uint32_t base, uint32_t level) {
    if (base == 0u) return 0u;
    if (level >= 32u) return 1u;
    const uint32_t d = base >> level;
    return d ? d : 1u;
}

static inline bool gm_blit_dims_copy_match(uint32_t sw, uint32_t sh, uint32_t sd, uint8_t sbd,
                                           uint32_t dw, uint32_t dh, uint32_t dd, uint8_t dbd) {
    if (sw == 0u || sh == 0u || sd == 0u || dw == 0u || dh == 0u || dd == 0u ||
        sbd == 0u || dbd == 0u) {
        return false;
    }
    if (sbd == dbd) {
        return sw == dw && sh == dh && sd == dd;
    }
    if (sbd > 1u && dbd == 1u) {
        const uint64_t bx = ((uint64_t)sw + (uint64_t)sbd - 1ull) / (uint64_t)sbd;
        const uint64_t by = ((uint64_t)sh + (uint64_t)sbd - 1ull) / (uint64_t)sbd;
        return bx == (uint64_t)dw && by == (uint64_t)dh && sd == dd;
    }
    if (sbd == 1u && dbd > 1u) {
        const uint64_t bx = ((uint64_t)dw + (uint64_t)dbd - 1ull) / (uint64_t)dbd;
        const uint64_t by = ((uint64_t)dh + (uint64_t)dbd - 1ull) / (uint64_t)dbd;
        return (uint64_t)sw == bx && (uint64_t)sh == by && sd == dd;
    }
    return false;
}

bool gm_blit_copy_image_compatible(const gm_blit_copy_image_params_t *p) {
    if (!p || !p->src_has_image || !p->dst_has_image || p->src_is_texel || p->dst_is_texel) {
        return false;
    }
    if (p->src_vk_fmt == VK_FORMAT_UNDEFINED || p->dst_vk_fmt == VK_FORMAT_UNDEFINED) {
        return false;
    }
    if (p->src_bytes_per_block == 0u || p->dst_bytes_per_block == 0u ||
        p->src_block_dim == 0u || p->dst_block_dim == 0u) {
        return false;
    }
    const uint32_t src_samples = p->src_samples ? p->src_samples : 1u;
    const uint32_t dst_samples = p->dst_samples ? p->dst_samples : 1u;
    if (src_samples != dst_samples) return false;

    /* Vulkan requires identical copy aspect masks valid for both images. */
    if (p->src_copy_aspect == 0u || p->dst_copy_aspect == 0u ||
        p->src_copy_aspect != p->dst_copy_aspect) {
        return false;
    }
    if ((p->src_copy_aspect & p->src_valid_aspects) != p->src_copy_aspect ||
        (p->dst_copy_aspect & p->dst_valid_aspects) != p->dst_copy_aspect) {
        return false;
    }

    const VkImageAspectFlags ds_mask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    const bool src_is_ds = (p->src_valid_aspects & ds_mask) != 0u;
    const bool dst_is_ds = (p->dst_valid_aspects & ds_mask) != 0u;
    if (src_is_ds != dst_is_ds) return false;
    if (src_is_ds) {
        /* Vulkan requires matching VkFormat for depth/stencil vkCmdCopyImage. */
        if (p->src_vk_fmt != p->dst_vk_fmt) return false;
    } else if (p->src_bytes_per_block != p->dst_bytes_per_block) {
        return false;
    }

    if (p->src_width == 0u || p->src_height == 0u || p->src_depth == 0u ||
        p->dst_width == 0u || p->dst_height == 0u || p->dst_depth == 0u ||
        p->src_mips == 0u || p->src_layers == 0u ||
        p->dst_mips == 0u || p->dst_layers == 0u) {
        return false;
    }

    const uint32_t s_root_mips   = p->src_root_mips   ? p->src_root_mips   : p->src_mips;
    const uint32_t s_root_layers = p->src_root_layers ? p->src_root_layers : p->src_layers;
    const uint32_t d_root_mips   = p->dst_root_mips   ? p->dst_root_mips   : p->dst_mips;
    const uint32_t d_root_layers = p->dst_root_layers ? p->dst_root_layers : p->dst_layers;

    if (p->src_level >= (uint64_t)p->src_mips || p->dst_level >= (uint64_t)p->dst_mips) return false;
    if (p->src_slice >= (uint64_t)p->src_layers || p->dst_slice >= (uint64_t)p->dst_layers) return false;

    if (p->src_level > (uint64_t)UINT32_MAX - (uint64_t)p->src_parent_level ||
        p->dst_level > (uint64_t)UINT32_MAX - (uint64_t)p->dst_parent_level ||
        p->src_slice > (uint64_t)UINT32_MAX - (uint64_t)p->src_parent_slice ||
        p->dst_slice > (uint64_t)UINT32_MAX - (uint64_t)p->dst_parent_slice) {
        return false;
    }
    if (p->src_level + (uint64_t)p->src_parent_level >= (uint64_t)s_root_mips ||
        p->dst_level + (uint64_t)p->dst_parent_level >= (uint64_t)d_root_mips ||
        p->src_slice + (uint64_t)p->src_parent_slice >= (uint64_t)s_root_layers ||
        p->dst_slice + (uint64_t)p->dst_parent_slice >= (uint64_t)d_root_layers) {
        return false;
    }

    if (p->ext_w == 0ull || p->ext_h == 0ull || p->ext_d == 0ull ||
        p->ext_w > (uint64_t)UINT32_MAX || p->ext_h > (uint64_t)UINT32_MAX ||
        p->ext_d > (uint64_t)UINT32_MAX) {
        return false;
    }
    if (p->src_ox > (uint64_t)INT32_MAX || p->src_oy > (uint64_t)INT32_MAX ||
        p->src_oz > (uint64_t)INT32_MAX || p->dst_ox > (uint64_t)INT32_MAX ||
        p->dst_oy > (uint64_t)INT32_MAX || p->dst_oz > (uint64_t)INT32_MAX) {
        return false;
    }

    const uint32_t s_mip_w = gm_blit_mip_dim(p->src_width,  (uint32_t)p->src_level);
    const uint32_t s_mip_h = gm_blit_mip_dim(p->src_height, (uint32_t)p->src_level);
    const uint32_t s_mip_d = gm_blit_mip_dim(p->src_depth,  (uint32_t)p->src_level);
    const uint32_t d_mip_w = gm_blit_mip_dim(p->dst_width,  (uint32_t)p->dst_level);
    const uint32_t d_mip_h = gm_blit_mip_dim(p->dst_height, (uint32_t)p->dst_level);
    const uint32_t d_mip_d = gm_blit_mip_dim(p->dst_depth,  (uint32_t)p->dst_level);

    if (p->src_ox > (uint64_t)s_mip_w || p->ext_w > (uint64_t)s_mip_w - p->src_ox ||
        p->src_oy > (uint64_t)s_mip_h || p->ext_h > (uint64_t)s_mip_h - p->src_oy ||
        p->src_oz > (uint64_t)s_mip_d || p->ext_d > (uint64_t)s_mip_d - p->src_oz) {
        return false;
    }

    if (p->src_block_dim > 1u &&
        ((p->src_ox % (uint64_t)p->src_block_dim) != 0ull ||
         (p->src_oy % (uint64_t)p->src_block_dim) != 0ull)) {
        return false;
    }
    if (p->dst_block_dim > 1u &&
        ((p->dst_ox % (uint64_t)p->dst_block_dim) != 0ull ||
         (p->dst_oy % (uint64_t)p->dst_block_dim) != 0ull)) {
        return false;
    }

    uint64_t dst_ext_w = p->ext_w;
    uint64_t dst_ext_h = p->ext_h;
    if (p->src_block_dim != p->dst_block_dim) {
        if (p->src_block_dim > 1u && p->dst_block_dim == 1u) {
            dst_ext_w = (p->ext_w + (uint64_t)p->src_block_dim - 1ull) / (uint64_t)p->src_block_dim;
            dst_ext_h = (p->ext_h + (uint64_t)p->src_block_dim - 1ull) / (uint64_t)p->src_block_dim;
        } else if (p->src_block_dim == 1u && p->dst_block_dim > 1u) {
            if (p->ext_w > UINT64_MAX / (uint64_t)p->dst_block_dim ||
                p->ext_h > UINT64_MAX / (uint64_t)p->dst_block_dim) {
                return false;
            }
            dst_ext_w = p->ext_w * (uint64_t)p->dst_block_dim;
            dst_ext_h = p->ext_h * (uint64_t)p->dst_block_dim;
            const uint64_t d_round_w =
                ((uint64_t)d_mip_w + (uint64_t)p->dst_block_dim - 1ull) /
                (uint64_t)p->dst_block_dim * (uint64_t)p->dst_block_dim;
            const uint64_t d_round_h =
                ((uint64_t)d_mip_h + (uint64_t)p->dst_block_dim - 1ull) /
                (uint64_t)p->dst_block_dim * (uint64_t)p->dst_block_dim;
            if (p->dst_ox > d_round_w || dst_ext_w > d_round_w - p->dst_ox ||
                p->dst_oy > d_round_h || dst_ext_h > d_round_h - p->dst_oy ||
                p->dst_oz > (uint64_t)d_mip_d || p->ext_d > (uint64_t)d_mip_d - p->dst_oz) {
                return false;
            }
            return true;
        } else {
            return false;
        }
    }

    if (p->dst_ox > (uint64_t)d_mip_w || dst_ext_w > (uint64_t)d_mip_w - p->dst_ox ||
        p->dst_oy > (uint64_t)d_mip_h || dst_ext_h > (uint64_t)d_mip_h - p->dst_oy ||
        p->dst_oz > (uint64_t)d_mip_d || p->ext_d > (uint64_t)d_mip_d - p->dst_oz) {
        return false;
    }
    return true;
}

bool gm_blit_subresource_range_ok(uint64_t src_slice, uint64_t src_level,
                                  uint64_t dst_slice, uint64_t dst_level,
                                  uint64_t slice_count, uint64_t level_count,
                                  uint32_t src_layers, uint32_t src_mips,
                                  uint32_t dst_layers, uint32_t dst_mips) {
    if (slice_count == 0ull || level_count == 0ull) return false;
    if (src_layers == 0u || src_mips == 0u || dst_layers == 0u || dst_mips == 0u) return false;
    if (src_slice >= (uint64_t)src_layers || slice_count > (uint64_t)src_layers - src_slice) return false;
    if (dst_slice >= (uint64_t)dst_layers || slice_count > (uint64_t)dst_layers - dst_slice) return false;
    if (src_level >= (uint64_t)src_mips || level_count > (uint64_t)src_mips - src_level) return false;
    if (dst_level >= (uint64_t)dst_mips || level_count > (uint64_t)dst_mips - dst_level) return false;
    return true;
}

bool gm_blit_whole_copy_plan(uint32_t src_w, uint32_t src_h, uint32_t src_d,
                             uint32_t src_mips, uint32_t src_layers, uint8_t src_block_dim,
                             uint32_t dst_w, uint32_t dst_h, uint32_t dst_d,
                             uint32_t dst_mips, uint32_t dst_layers, uint8_t dst_block_dim,
                             gm_blit_whole_copy_plan_t *out) {
    if (!out || src_w == 0u || src_h == 0u || src_d == 0u ||
        dst_w == 0u || dst_h == 0u || dst_d == 0u ||
        src_mips == 0u || src_layers == 0u || dst_mips == 0u || dst_layers == 0u ||
        src_block_dim == 0u || dst_block_dim == 0u) {
        return false;
    }

    uint32_t s_base = 0u;
    uint32_t d_base = 0u;
    bool aligned = gm_blit_dims_copy_match(src_w, src_h, src_d, src_block_dim,
                                           dst_w, dst_h, dst_d, dst_block_dim);
    if (!aligned) {
        for (uint32_t d = 1u; d < dst_mips; ++d) {
            if (gm_blit_dims_copy_match(src_w, src_h, src_d, src_block_dim,
                                        gm_blit_mip_dim(dst_w, d),
                                        gm_blit_mip_dim(dst_h, d),
                                        gm_blit_mip_dim(dst_d, d), dst_block_dim)) {
                d_base = d;
                aligned = true;
                break;
            }
        }
    }
    if (!aligned) {
        for (uint32_t s = 1u; s < src_mips; ++s) {
            if (gm_blit_dims_copy_match(gm_blit_mip_dim(src_w, s),
                                        gm_blit_mip_dim(src_h, s),
                                        gm_blit_mip_dim(src_d, s), src_block_dim,
                                        dst_w, dst_h, dst_d, dst_block_dim)) {
                s_base = s;
                aligned = true;
                break;
            }
        }
    }
    if (!aligned) return false;

    const uint32_t s_rem = src_mips - s_base;
    const uint32_t d_rem = dst_mips - d_base;
    const uint32_t max_levels = s_rem < d_rem ? s_rem : d_rem;
    uint32_t matched_levels = 0u;
    for (uint32_t lv = 0u; lv < max_levels; ++lv) {
        if (!gm_blit_dims_copy_match(gm_blit_mip_dim(src_w, s_base + lv),
                                     gm_blit_mip_dim(src_h, s_base + lv),
                                     gm_blit_mip_dim(src_d, s_base + lv), src_block_dim,
                                     gm_blit_mip_dim(dst_w, d_base + lv),
                                     gm_blit_mip_dim(dst_h, d_base + lv),
                                     gm_blit_mip_dim(dst_d, d_base + lv), dst_block_dim)) {
            break;
        }
        matched_levels++;
    }
    if (matched_levels == 0u) return false;

    out->src_base_level = s_base;
    out->dst_base_level = d_base;
    out->level_count    = matched_levels;
    out->slice_count    = src_layers < dst_layers ? src_layers : dst_layers;
    return out->slice_count > 0u;
}
