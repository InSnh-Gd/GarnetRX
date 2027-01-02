/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_gpu_profile.h - the GPU geometry both runners take from the device query.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_GPU_PROFILE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_GPU_PROFILE_H

#include "gm_native_compute_pure.h"

#include "amd/common/ac_gpu_info.h"

#include <algorithm>

namespace gm::native {

inline gm_native_gpu_profile_t gpu_profile_from_radeon_info(const struct radeon_info &info) {
    gm_native_gpu_profile_t p = {};
    p.is_gfx12 = (info.gfx_level == GFX12);
    p.gc_version = (info.family == CHIP_GFX1200) ? GM_NATIVE_GC_12_0_0_NAVI44
                                                 : GM_NATIVE_GC_12_0_1_NAVI48;
    p.num_se = info.num_se ? info.num_se : (info.family == CHIP_GFX1201 ? 4u : 2u);
    p.max_se = info.max_se ? info.max_se : p.num_se;
    p.max_sa_per_se = info.max_sa_per_se ? info.max_sa_per_se : 2u;
    p.max_good_cu_per_sa = info.max_good_cu_per_sa ? info.max_good_cu_per_sa : 8u;
    p.max_good_cu_per_se = info.max_good_cu_per_se
                               ? info.max_good_cu_per_se
                               : (info.num_cu ? ((info.num_cu + p.num_se - 1u) / p.num_se)
                                              : (p.max_good_cu_per_sa * p.max_sa_per_se));
    p.num_cu = info.num_cu ? info.num_cu : (p.num_se * p.max_good_cu_per_se);
    p.scratch_wavesize_granularity_shift = info.scratch_wavesize_granularity_shift
                                               ? info.scratch_wavesize_granularity_shift
                                               : 8u;
    p.max_scratch_waves = info.max_scratch_waves
                              ? info.max_scratch_waves
                              : std::max(32u * p.max_good_cu_per_sa * p.max_sa_per_se * p.num_se, 32u);
    p.instr_prefetch_distance = info.instr_prefetch_distance ? info.instr_prefetch_distance : 3u;
    return p;
}

} // namespace gm::native

#endif
