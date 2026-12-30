/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_threadgroup_shape.h - threadgroup size for kernels that cannot
 * tell how their threads are split (NativeKernelBindings::partition_oblivious).
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_THREADGROUP_SHAPE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_THREADGROUP_SHAPE_H

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace gm::native {

/* GARNET_THREADGROUP_SHAPE: "0" keeps the caller's size, "WxH" is for measurements. */
inline bool native_threadgroup_shape_from_env(const char *env, uint32_t out[2]) {
    out[0] = 64u;
    out[1] = 1u;
    if (!env || !*env) return true;
    if (std::strcmp(env, "0") == 0) return false;
    unsigned w = 0u, h = 0u;
    if (std::sscanf(env, "%ux%u", &w, &h) == 2 && w && h && w <= 1024u && h <= 1024u &&
        w * h <= 1024u && (w * h) % 64u == 0u) {
        out[0] = w;
        out[1] = h;
    }
    return true;
}

/*
 * Picks the threadgroup size for a 2D or 3D grid of `threads`. Returns false to keep `local`.
 */
inline bool native_pick_threadgroup_shape(const uint64_t threads[3], const uint32_t local[3],
                                          const uint32_t shape[2], uint32_t out[3]) {
    for (uint32_t a = 0u; a < 3u; ++a)
        if (!threads[a] || threads[a] > UINT32_MAX || !local[a]) return false;
    if (threads[1] == 1u && threads[2] == 1u) return false;
    out[0] = shape[0];
    out[1] = shape[1];
    out[2] = 1u;
    if (out[0] == local[0] && out[1] == local[1] && out[2] == local[2]) return false;
    /* The hardware counts at most 65535 groups along Y and Z. */
    return (threads[1] + out[1] - 1u) / out[1] <= 0xFFFFu && threads[2] <= 0xFFFFu;
}

} // namespace gm::native

#endif
