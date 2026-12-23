// SPDX-License-Identifier: MIT
#pragma once

#include "gm_air_to_nir.h"
#include "gm_native_compute_descriptors.h"
#include "gm_native_kernel_bindings.h"
#include "gm_native_surface.h"

#include <cmath>
#include <cstring>
#include <string>

namespace gm::native {

// AIR stores clamp-to-border (including transparent zero) at 0 and
// clamp-to-edge at 1. These are not MTLSamplerAddressMode values.
inline bool decode_inline_sampler(const gm::air::GmAirInlineSamplerInfo &s, NativeSamplerDesc &out) {
    constexpr SamplerAddressMode addresses[] = {
        SamplerAddressMode::ClampToBorderColor, SamplerAddressMode::ClampToEdge,
        SamplerAddressMode::Repeat, SamplerAddressMode::MirrorRepeat,
    };
    if (s.address_s >= 4 || s.address_t >= 4 || s.address_r >= 4 ||
        s.min_filter > 1 || s.mag_filter > 1 || s.mip_filter > 2 ||
        s.border_color > 2 || s.unnormalized_coords > 1 || s.compare_func > 8 || s.reduction_mode > 2 ||
        !s.max_anisotropy || s.max_anisotropy > 16 ||
        !std::isfinite(s.lod_min) || !std::isfinite(s.lod_max) || s.lod_min > s.lod_max)
        return false;
    out = {};
    out.s_address_mode = addresses[s.address_s];
    out.t_address_mode = addresses[s.address_t];
    out.r_address_mode = addresses[s.address_r];
    out.min_filter = static_cast<SamplerMinMagFilter>(s.min_filter);
    out.mag_filter = static_cast<SamplerMinMagFilter>(s.mag_filter);
    out.mip_filter = static_cast<SamplerMipFilter>(s.mip_filter);
    out.max_anisotropy = s.max_anisotropy;
    out.normalized_coords = !s.unnormalized_coords;
    /* metal::compare_func values, which are not in MTLCompareFunction order. */
    constexpr CompareFunction compares[] = {
        CompareFunction::Never,        CompareFunction::Less,     CompareFunction::LessEqual,
        CompareFunction::Greater,      CompareFunction::GreaterEqual, CompareFunction::Equal,
        CompareFunction::NotEqual,     CompareFunction::Always,   CompareFunction::Never,
    };
    out.compare_function = compares[s.compare_func];
    out.compare_enable = out.compare_function != CompareFunction::Never;
    out.reduction_mode = static_cast<SamplerReductionMode>(s.reduction_mode);
    out.lod_bias = std::isfinite(s.lod_bias) ? s.lod_bias : 0.0f;
    out.lod_min_clamp = s.lod_min;
    out.lod_max_clamp = s.lod_max;
    out.border_color = static_cast<SamplerBorderColor>(s.border_color);
    return true;
}

/* Fills the constexpr sampler area of a stage table. */
inline bool write_inline_samplers(const NativeSurfaceContext &ctx, const NativeKernelBindings &bindings,
                                  uint8_t *table, size_t table_bytes, std::string &error) {
    constexpr size_t base = kNativeComputeSampDescBase +
        (gm::air::kGmInlineSamplerSlotBase - gm::air::kGmSamplerSlotBase) * kNativeComputeSampDescStride;
    for (const auto &s : bindings.inline_samplers) {
        gm::air::GmAirInlineSamplerInfo info;
        gm::air::decode_air_sampler_state(s.state[0], s.state[1], info);
        NativeSamplerDesc desc;
        uint32_t words[4] = {};
        const size_t offset = base + size_t{s.slot} * kNativeComputeSampDescStride;
        if (offset + sizeof(words) > table_bytes || !decode_inline_sampler(info, desc)) {
            error = "invalid constexpr sampler state";
            return false;
        }
        if (!ctx.build_sampler_descriptor(desc, words, error)) return false;
        std::memcpy(table + offset, words, sizeof(words));
    }
    return true;
}

} // namespace gm::native
