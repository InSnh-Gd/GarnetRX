/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_counter_pure.h - Platform-independent pure-native GPU timestamp
 * counter caps, validation, sampling-point gating, CPU/GPU midpoint pairing,
 * and slot resolution helpers. Reuses garnet_counters.h (rdna4cnt_*) with
 * zero Metal/Vulkan dependencies (host-testable under ASan+UBSan on Linux/macOS).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COUNTER_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COUNTER_PURE_H

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#if __has_warning("-Wmissing-designated-field-initializers")
#pragma clang diagnostic ignored "-Wmissing-designated-field-initializers"
#endif
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include "garnet_counters.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace gm::native {

/* Default-ON kill-switch for native counter sampling (GARNET_NATIVE_COUNTERS=0 disables). */
inline bool native_counters_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0')
        return true;
    return std::strcmp(env_val, "0") != 0;
}

enum class NativeCounterErrorCode : uint8_t {
    Ok = 0,
    OutOfMemory = 1,
    Invalid = 2,
    Internal = 3,
};

struct NativeCounterCaps {
    bool     supported = false;
    uint32_t valid_bits = 0u;
    double   period_ns = 0.0;
    bool     supports_stage = false;
    bool     supports_dispatch = false;
    bool     supports_draw = false;
    bool     supports_blit = false;
    bool     supports_tile_dispatch = false;
};

/* Map pure-C rdna4cnt_validate_desc result to native counter error enum. */
inline NativeCounterErrorCode native_counter_validate_desc(uint64_t sample_count,
                                                           uint64_t storage_mode,
                                                           const char **why) {
    const int rc = rdna4cnt_validate_desc(sample_count, storage_mode, why);
    if (rc == RDNA4CNT_DESC_OK)
        return NativeCounterErrorCode::Ok;
    if (rc == RDNA4CNT_DESC_OOM)
        return NativeCounterErrorCode::OutOfMemory;
    return NativeCounterErrorCode::Invalid;
}

/* Populate honest sampling-point matrix matching wired GPU RELEASE_MEM(TIMESTAMP) seams:
 *   - Stage: Compute/Blit/Render pass start/end sampleBufferAttachments wired (GFX in-IB)
 *   - Draw: Render sampleCountersInBuffer: wired inline inside GFX IB
 *   - Dispatch: Compute sampleCountersInBuffer: wired inside compute IB
 *   - Blit: Blit sampleCountersInBuffer: wired via SampleTimestamp batch
 *   - TileDispatch: Not supported (stays false) */
inline void native_counter_apply_supported_points(NativeCounterCaps &caps) {
    caps.supports_stage = caps.supported;
    caps.supports_dispatch = caps.supported;
    caps.supports_blit = caps.supported;
    caps.supports_draw = caps.supported;
    caps.supports_tile_dispatch = false;
}

/* Build honest counter caps from kext timestamp support + clock_crystal_freq (kHz).
 * Rejects clock_crystal_freq <= 1 because Mesa ac_gpu_info.c falls back to 1 when
 * the kernel leaves gpu_counter_freq unset (which would inflate ns by ~10^5x). */
inline NativeCounterCaps native_counter_caps_from_clock(bool kext_has_timestamp,
                                                        uint32_t clock_crystal_freq_khz,
                                                        uint32_t valid_bits) {
    NativeCounterCaps caps;
    if (!kext_has_timestamp || clock_crystal_freq_khz <= 1u ||
        valid_bits == 0u || valid_bits > 64u) {
        return caps;
    }
    const double period_ns = 1e6 / static_cast<double>(clock_crystal_freq_khz);
    if (!rdna4cnt_period_valid(valid_bits, period_ns)) {
        return caps;
    }
    caps.supported = true;
    caps.valid_bits = valid_bits;
    caps.period_ns = period_ns;
    native_counter_apply_supported_points(caps);
    return caps;
}

inline bool native_counter_supports_sampling_point(const NativeCounterCaps &caps,
                                                   uint64_t point,
                                                   const char *kill_switch_env = nullptr) {
    if (!caps.supported || !native_counters_enabled(kill_switch_env))
        return false;
    switch (point) {
    case RDNA4CNT_SP_STAGE:
        return caps.supports_stage;
    case RDNA4CNT_SP_DRAW:
        return caps.supports_draw;
    case RDNA4CNT_SP_DISPATCH:
        return caps.supports_dispatch;
    case RDNA4CNT_SP_BLIT:
        return caps.supports_blit;
    case RDNA4CNT_SP_TILE_DISPATCH:
    default:
        return false;
    }
}

/* Resolve [location, location + length) timestamp slots into nanoseconds.
 * Refuses non-Shared storage modes and out-of-bounds/zero-length/overflowing ranges.
 * Unsampled slots and slots still holding 0 or RDNA4CNT_ERROR_VALUE (~0ULL) resolve
 * to RDNA4CNT_ERROR_VALUE (never fake 0 success). */
inline bool native_counter_resolve_slots(const rdna4cnt_pool_state &state,
                                         const uint64_t *raw_slots,
                                         uint64_t location,
                                         uint64_t length,
                                         uint64_t *out_ns) {
    if (!raw_slots || !out_ns)
        return false;
    if (!rdna4cnt_resolve_cpu_allowed(state.storage_mode))
        return false;
    if (!rdna4cnt_range_ok(static_cast<uint64_t>(state.sample_count), location, length))
        return false;
    if (!rdna4cnt_period_valid(state.valid_bits, state.period_ns))
        return false;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint64_t i = 0u; i < length; ++i) {
        const uint32_t slot_idx = static_cast<uint32_t>(location + i);
        if (!rdna4cnt_slot_is_sampled(&state, slot_idx)) {
            out_ns[i] = RDNA4CNT_ERROR_VALUE;
            continue;
        }
        const uint64_t raw = __atomic_load_n(&raw_slots[slot_idx], __ATOMIC_ACQUIRE);
        if (raw == RDNA4CNT_ERROR_VALUE) {
            out_ns[i] = RDNA4CNT_ERROR_VALUE;
            continue;
        }
        const uint64_t masked = rdna4cnt_mask_ticks(raw, state.valid_bits);
        if (masked == 0ull) {
            out_ns[i] = RDNA4CNT_ERROR_VALUE;
            continue;
        }
        out_ns[i] = rdna4cnt_ticks_to_ns(masked, state.valid_bits, state.period_ns);
    }
    return true;
}

/* Device-level calibrated CPU/GPU timestamp pair: CPU midpoint brackets the GPU
 * query, and GPU read failures/unsupported caps fail closed to 0 (never faked). */
template <typename CpuNowFn, typename GpuSampleTicksFn>
inline void native_counter_sample_timestamps_pair(CpuNowFn cpu_now_ns,
                                                  GpuSampleTicksFn gpu_sample_ticks,
                                                  const NativeCounterCaps &caps,
                                                  uint64_t *out_cpu_ns,
                                                  uint64_t *out_gpu_ns,
                                                  const char *kill_switch_env = nullptr) {
    if (out_gpu_ns)
        *out_gpu_ns = 0ull;
    if (!out_gpu_ns || !caps.supported || !native_counters_enabled(kill_switch_env)) {
        if (out_cpu_ns)
            *out_cpu_ns = cpu_now_ns();
        return;
    }
    const uint64_t t0 = cpu_now_ns();
    uint64_t raw_ticks = 0ull;
    const bool ok = gpu_sample_ticks(raw_ticks);
    const uint64_t t1 = cpu_now_ns();
    if (out_cpu_ns) {
        *out_cpu_ns = t0 + (t1 >= t0 ? (t1 - t0) / 2ull : 0ull);
    }
    if (!ok || raw_ticks == 0ull) {
        *out_gpu_ns = 0ull;
        return;
    }
    const uint64_t ns = rdna4cnt_ticks_to_ns(raw_ticks, caps.valid_bits, caps.period_ns);
    *out_gpu_ns = (ns != RDNA4CNT_ERROR_VALUE) ? ns : 0ull;
}

/* ---- Vertex Amplification baseline validation (reuses rdna4amp_*) ---- */
inline bool native_vertex_amp_supported_count(uint64_t count) {
    return rdna4amp_device_supports(count, RDNA4AMP_MAX_SUPPORTED_COUNT) != 0;
}

inline bool native_vertex_amp_validate_pipeline(uint64_t max_count, const char **why) {
    return rdna4amp_pipeline_count_ok(max_count, RDNA4AMP_MAX_SUPPORTED_COUNT, 0, why) != 0;
}

inline bool native_vertex_amp_validate_draw(uint64_t count,
                                            const rdna4amp_mapping *mappings,
                                            const char **why) {
    return rdna4amp_validate_encoder_set(count, mappings, RDNA4AMP_MAX_SUPPORTED_COUNT,
                                         1u, 1u, why) != 0;
}

} // namespace gm::native

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COUNTER_PURE_H */
