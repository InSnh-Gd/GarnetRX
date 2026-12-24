/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_large_buffer.h - video memory buffers above the size one kernel allocation can have. The
 * buffer is one address range backed by several allocations.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_LARGE_BUFFER_H
#define GARNET_METAL_NATIVE_GM_NATIVE_LARGE_BUFFER_H

#include <cstdint>
#include <string>
#include <vector>

struct ac_drm_device;

namespace gm::native {

/* One kernel allocation stays below 4 GiB. */
inline constexpr uint64_t kMaxSingleAllocBytes = 0xFFFFF000ull;

struct LargeBuffer {
    struct Piece {
        void    *bo = nullptr;
        uint32_t kms_handle = 0u;
        uint64_t offset = 0ull;
        uint64_t size = 0ull;
    };
    uint64_t           gpu_va = 0ull;
    void              *va_handle = nullptr;
    std::vector<Piece> pieces;
};

/* All or nothing: a failure gives every piece back. The CPU cannot map the result. */
bool alloc_large_buffer(ac_drm_device *dev, uint64_t size, uint64_t alignment, uint64_t vm_flags,
                        LargeBuffer &out, std::string &out_error);
void free_large_buffer(ac_drm_device *dev, LargeBuffer &buf);

} // namespace gm::native

#endif
