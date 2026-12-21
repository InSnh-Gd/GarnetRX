// SPDX-License-Identifier: MIT
#pragma once

#include "gm_air_to_nir.h"
#include "gm_native_surface.h"

#include <cmath>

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
        s.border_color > 2 || s.unnormalized_coords > 1 || s.compare_func > 8 ||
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
    out.compare_enable = s.compare_func != 8;
    if (out.compare_enable) out.compare_function = static_cast<CompareFunction>(s.compare_func);
    out.lod_min_clamp = s.lod_min;
    out.lod_max_clamp = s.lod_max;
    out.border_color = static_cast<SamplerBorderColor>(s.border_color);
    return true;
}

} // namespace gm::native
