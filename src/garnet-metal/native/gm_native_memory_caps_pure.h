/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_memory_caps_pure.h - the memory limits a device reports, from the figures the kernel
 * driver publishes about its video memory pool.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_MEMORY_CAPS_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_MEMORY_CAPS_PURE_H

#include <cstdint>

namespace gm::native {

struct PublishedMemoryCaps {
    uint64_t version = 0ull;
    uint64_t physical = 0ull;
    uint64_t pool = 0ull;
    uint64_t visible = 0ull;
    uint64_t application_budget = 0ull;
    uint64_t max_buffer = 0ull;
    uint64_t composite_max_buffer = 0ull;
};

struct MemoryLimits {
    uint64_t dedicated = 0ull;
    uint64_t working_set = 0ull;
    uint64_t max_buffer = 0ull;
};

/* The pool is smaller than the installed memory, and an application may not have all of it. Without
 * usable figures the installed size is all there is to go by. */
inline MemoryLimits memory_limits(const PublishedMemoryCaps &c, uint64_t vram_bytes, bool window_server) {
    if (c.version != 1ull || c.pool == 0ull || c.physical < c.pool || c.visible > c.pool ||
        c.application_budget > c.pool || c.max_buffer == 0ull || c.max_buffer > c.pool)
        return {vram_bytes, vram_bytes, vram_bytes};
    const bool composite = c.composite_max_buffer >= c.max_buffer && c.composite_max_buffer <= c.pool;
    return {c.physical, window_server ? c.pool : c.application_budget,
            composite ? c.composite_max_buffer : c.max_buffer};
}

} // namespace gm::native

#endif
