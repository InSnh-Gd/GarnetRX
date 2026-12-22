/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_io_queue_pure.h - Pure C++17 validation, file-I/O read, and
 * texture staging unpack helpers for pure-native Metal 3 Fast I/O
 * (MTLIOCommandQueue / MTLIOFileHandle / MTLIOCommandBuffer).
 *
 * Reuses the Vulkan-free state machine and queue scheduler from
 * src/garnet-metal/garnet_io_queue.h so there is a single source of truth
 * for command limits, compression refusal, barrier ordering, and tex planning.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_IO_QUEUE_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_IO_QUEUE_PURE_H

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wmissing-designated-field-initializers"
#endif
#include "../garnet_io_queue.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unistd.h>

namespace gm::native::io {

/* Default-ON kill-switch: GARNET_NATIVE_IO_QUEUE=0 disables pure-native Fast I/O. */
inline bool native_io_queue_enabled(const char *env_val) {
    if (!env_val || env_val[0] == '\0') {
        return true;
    }
    return !(env_val[0] == '0' && env_val[1] == '\0');
}

inline bool native_io_check_compression(int method, int &out_mtl_err, const char *&out_reason) {
    out_mtl_err = RDNA4IO_ERR_NONE;
    out_reason = nullptr;
    const rdna4io_reason_t r = rdna4io_check_compression(method, &out_mtl_err, &out_reason);
    if (r != RDNA4IO_OK) {
        if (!out_reason) {
            out_reason = rdna4io_reason_text(r);
        }
        return false;
    }
    return true;
}

inline bool native_io_check_queue_desc(int queue_type,
                                       int priority,
                                       uint64_t max_cmd_bufs,
                                       uint64_t max_conc,
                                       uint32_t &out_effective_conc,
                                       const char *&out_reason) {
    out_effective_conc = 0u;
    out_reason = nullptr;
    if (max_cmd_bufs == 0u) {
        out_reason = "MTLIOCommandQueueDescriptor maxCommandBufferCount must be > 0";
        return false;
    }
    const rdna4io_reason_t r = rdna4io_check_queue_desc(
        static_cast<long>(queue_type),
        static_cast<long>(priority),
        max_conc,
        &out_effective_conc,
        &out_reason);
    if (r != RDNA4IO_OK) {
        if (!out_reason) {
            out_reason = rdna4io_reason_text(r);
        }
        return false;
    }
    return true;
}

inline bool native_io_check_load_bytes(uint64_t file_size,
                                       uint64_t src_off,
                                       uint64_t size,
                                       bool has_dst_ptr,
                                       const char *&out_reason) {
    out_reason = nullptr;
    const rdna4io_reason_t r =
        rdna4io_check_load_bytes(file_size, src_off, size, has_dst_ptr ? 1 : 0);
    if (r != RDNA4IO_OK) {
        out_reason = rdna4io_reason_text(r);
        return false;
    }
    return true;
}

inline bool native_io_check_load_buffer(uint64_t file_size,
                                        uint64_t src_off,
                                        uint64_t dst_len,
                                        uint64_t dst_off,
                                        uint64_t size,
                                        const char *&out_reason) {
    out_reason = nullptr;
    const rdna4io_reason_t r =
        rdna4io_check_load_buffer(file_size, src_off, dst_len, dst_off, size);
    if (r != RDNA4IO_OK) {
        out_reason = rdna4io_reason_text(r);
        return false;
    }
    return true;
}

/* Reject multisample textures and combined depth+stencil formats (fail closed). */
inline bool native_io_format_allowed(bool is_depth, bool is_stencil, uint64_t sample_count) {
    if (sample_count != 1u) {
        return false;
    }
    if (is_depth && is_stencil) {
        return false;
    }
    return true;
}

inline bool native_io_plan_texture_load(uint64_t file_size,
                                        uint64_t src_off,
                                        uint64_t src_bpr,
                                        uint64_t src_bpi,
                                        uint64_t tex_w,
                                        uint64_t tex_h,
                                        uint64_t tex_d,
                                        uint64_t tex_levels,
                                        uint64_t tex_layers,
                                        bool is_1d,
                                        bool is_3d,
                                        bool is_bc,
                                        uint32_t bpp,
                                        uint64_t slice,
                                        uint64_t level,
                                        uint64_t ox,
                                        uint64_t oy,
                                        uint64_t oz,
                                        uint64_t sw,
                                        uint64_t sh,
                                        uint64_t sd,
                                        rdna4io_tex_plan_t &out_plan,
                                        const char *&out_reason) {
    std::memset(&out_plan, 0, sizeof(out_plan));
    out_reason = nullptr;
    const rdna4io_reason_t r = rdna4io_plan_texture_load(
        file_size, src_off, src_bpr, src_bpi,
        tex_w, tex_h, tex_d, tex_levels, tex_layers,
        is_1d ? 1 : 0, is_3d ? 1 : 0, is_bc ? 1 : 0, bpp,
        slice, level, ox, oy, oz, sw, sh, sd,
        &out_plan);
    if (r != RDNA4IO_OK) {
        out_reason = rdna4io_reason_text(r);
        return false;
    }
    return true;
}

/* Range-checked pread() loop handling EINTR, partial reads, and premature EOF. */
inline bool native_io_pread_exact(int fd,
                                  uint64_t file_size,
                                  void *dst,
                                  size_t size,
                                  uint64_t offset,
                                  std::string &out_error) {
    if (size == 0u) {
        return true;
    }
    if (!dst || fd < 0) {
        out_error = "invalid file handle or destination pointer";
        return false;
    }
    if (!rdna4io_range_ok(file_size, offset, static_cast<uint64_t>(size)) ||
        offset > static_cast<uint64_t>(INT64_MAX) ||
        static_cast<uint64_t>(size) > static_cast<uint64_t>(INT64_MAX) - offset) {
        out_error = "I/O read range exceeds file size";
        return false;
    }
    uint8_t *out = static_cast<uint8_t *>(dst);
    size_t done = 0u;
    while (done < size) {
        const ssize_t n =
            pread(fd, out + done, size - done, static_cast<off_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            out_error = "pread failed at offset " +
                        std::to_string(static_cast<unsigned long long>(offset + done)) +
                        ": " + std::strerror(errno);
            return false;
        }
        if (n == 0) {
            out_error = "unexpected EOF at offset " +
                        std::to_string(static_cast<unsigned long long>(offset + done));
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return true;
}

/* Unpack a planned texture region (tightly packed fast path or row-by-row stride strip). */
inline bool native_io_unpack_texture_rows(int fd,
                                          uint64_t file_size,
                                          const rdna4io_tex_plan_t &plan,
                                          uint64_t src_offset,
                                          uint8_t *dst_packed,
                                          size_t dst_capacity,
                                          std::string &out_error) {
    if (plan.packed_bytes == 0u) {
        return true;
    }
    if (!dst_packed || plan.packed_bytes > static_cast<uint64_t>(dst_capacity)) {
        out_error = "texture staging buffer is smaller than packed_bytes";
        return false;
    }
    if (plan.row_stride == plan.row_bytes &&
        (plan.depth == 1u || plan.img_stride == plan.row_bytes * plan.bh)) {
        return native_io_pread_exact(fd, file_size, dst_packed,
                                     static_cast<size_t>(plan.packed_bytes),
                                     src_offset, out_error);
    }
    for (uint64_t z = 0u; z < plan.depth; ++z) {
        for (uint64_t y = 0u; y < plan.bh; ++y) {
            const uint64_t file_off =
                src_offset + z * plan.img_stride + y * plan.row_stride;
            const uint64_t dst_off = (z * plan.bh + y) * plan.row_bytes;
            if (!native_io_pread_exact(fd, file_size, dst_packed + dst_off,
                                       static_cast<size_t>(plan.row_bytes),
                                       file_off, out_error)) {
                return false;
            }
        }
    }
    return true;
}

inline bool native_io_cb_enforce_command_limit(rdna4io_cb_state_t &st,
                                               uint32_t count,
                                               rdna4io_reason_t &out_last_reason) {
    out_last_reason = RDNA4IO_OK;
    for (uint32_t i = 0u; i < count; ++i) {
        const rdna4io_reason_t r = rdna4io_cb_add_command(&st);
        if (r != RDNA4IO_OK) {
            out_last_reason = r;
            return false;
        }
    }
    return true;
}

} // namespace gm::native::io

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_IO_QUEUE_PURE_H */
