/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_GPU_WAIT_H
#define GARNET_METAL_NATIVE_GM_NATIVE_GPU_WAIT_H

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <utility>

#ifdef HAVE_AMDGPU_DARWIN
#include "amd/common/ac_linux_drm.h"
#endif

namespace gm::native {

inline constexpr uint64_t kGpuWaitSliceNs = 2000000000ull;

/* How long the GPU may retire nothing before a wait fails. Longer than the kernel's own hang limit, so
 * the kernel decides first. `env` is GARNET_GPU_WAIT_TIMEOUT_MS. */
inline uint64_t gpu_wait_limit_ns(bool window_server, const char *env) {
    if (env && *env >= '0' && *env <= '9') {
        const uint64_t ms = std::strtoull(env, nullptr, 10);
        if (ms != 0ull) return std::min<uint64_t>(ms, 86400000ull) * 1000000ull;
    }
    return window_server ? 10000000000ull : 120000000000ull;
}

inline uint64_t steady_now_ns() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

/* Waits in slices. `limit_ns` counts from the last time `progress()` changed, so a long queue of work
 * never times out while the GPU gets through it. `wait(ns)` returns an errno and sets `busy`. */
template <typename Wait, typename Progress, typename Now>
int wait_while_progressing(uint64_t limit_ns, const bool &busy, Wait &&wait, Progress &&progress, Now &&now) {
    if (limit_ns <= kGpuWaitSliceNs || limit_ns == UINT64_MAX) return wait(limit_ns);
    auto seen = progress();
    uint64_t since = now();
    for (;;) {
        const uint64_t idle = now() - since;
        if (idle >= limit_ns) return 0; /* still busy */
        const int r = wait(std::min(kGpuWaitSliceNs, limit_ns - idle));
        if (r != 0 || !busy) return r;
        const auto next = progress();
        if (next != seen) {
            seen = next;
            since = now();
        }
    }
}

#ifdef HAVE_AMDGPU_DARWIN
inline int darwin_wait_seqno_progressing(ac_drm_device *dev, uint64_t seqno, uint64_t limit_ns, bool *busy) {
    return wait_while_progressing(
        limit_ns, *busy, [&](uint64_t ns) { return ac_drm_darwin_wait_seqno(dev, seqno, ns, busy); },
        [&] {
            return std::make_pair(ac_drm_darwin_peek_retired_seqno(dev, AMDGPU_HW_IP_GFX),
                                  ac_drm_darwin_peek_retired_seqno(dev, AMDGPU_HW_IP_COMPUTE));
        },
        steady_now_ns);
}
#endif

} // namespace gm::native

#endif
