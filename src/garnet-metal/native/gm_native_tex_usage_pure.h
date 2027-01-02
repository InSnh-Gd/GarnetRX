/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_tex_usage_pure.h - Pure C++17 getter-only expansion of
 * MTLTextureUsageUnknown (0) to the texture's supported Metal usage bitmask.
 *
 * Internal ValidatedTexDesc::usage MUST remain 0 (MTLTextureUsageUnknown) so
 * existing internal sentinels (swizzle validation, IOSurface writable checks,
 * MetalFX access checks) keep their exact semantics.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_TEX_USAGE_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_TEX_USAGE_PURE_H

#include "gm_native_mtl_gfx_state.h"

#include <cstdint>

namespace gm::native::mtl {

inline uint64_t effective_public_texture_usage(const ValidatedTexDesc &desc,
                                               const MtlFormatTraits *traits,
                                               bool is_swizzled = false) {
    if (desc.usage != static_cast<uint64_t>(MtlTextureUsage::Unknown)) {
        return desc.usage;
    }

    uint64_t usage = static_cast<uint64_t>(MtlTextureUsage::ShaderRead);

    const bool is_compressed = traits ? traits->is_compressed : desc.is_compressed;
    const bool is_depth      = traits ? traits->is_depth      : desc.is_depth;
    const bool is_stencil    = traits ? traits->is_stencil    : desc.is_stencil;
    const bool is_srgb       = traits ? traits->is_srgb       : false;
    const bool is_msaa =
        desc.sample_count > 1u ||
        desc.texture_type == MtlTextureType::Tex2DMultisample ||
        desc.texture_type == MtlTextureType::Tex2DMultisampleArray;
    const bool is_1d =
        desc.texture_type == MtlTextureType::Tex1D ||
        desc.texture_type == MtlTextureType::Tex1DArray;
    const bool is_tex_buffer =
        desc.texture_type == MtlTextureType::TexBuffer;

    /* RGB9E5Float (93) and A8Unorm (1) are sample-only on macOS Metal;
     * X32_Stencil8 (261) is a stencil-sampling view format (not a render target). */
    const bool is_rgb9e5 = (desc.pixel_format == 93u);
    const bool is_a8     = (desc.pixel_format == 1u);
    const bool is_x32_s8 = (desc.pixel_format == 261u);

    if (!is_swizzled) {
        if (!is_compressed && !is_depth && !is_stencil && !is_msaa &&
            !is_srgb && !is_rgb9e5 && !is_a8) {
            usage |= static_cast<uint64_t>(MtlTextureUsage::ShaderWrite);
        }

        if (!is_1d && !is_tex_buffer && !is_compressed &&
            !is_rgb9e5 && !is_a8 && !is_x32_s8) {
            if (is_depth || is_stencil ||
                mtl_format_to_color_attachment_fmt(desc.pixel_format) != 0u) {
                usage |= static_cast<uint64_t>(MtlTextureUsage::RenderTarget);
            }
        }
    }

    if (!is_tex_buffer && traits && traits->base_class_id != 0u) {
        usage |= static_cast<uint64_t>(MtlTextureUsage::PixelFormatView);
    }

    return usage;
}

} // namespace gm::native::mtl

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_TEX_USAGE_PURE_H */
