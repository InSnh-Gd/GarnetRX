/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Address arithmetic for texture copies, in elements (blocks for compressed
 * formats). No Objective-C or Mesa headers, so it is unit tested on Linux.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COPY_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COPY_PURE_H

#include "gm_native_hybrid_blit.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace gm::native::copy {

/* One side of a copy that is addressable as plain memory: a buffer or a linear surface. */
struct MemRegion {
    uint64_t va = 0;          /* first element of the region */
    uint64_t row_pitch = 0;   /* bytes */
    uint64_t slice_pitch = 0; /* bytes between depth slices */
};

/* Extent of a region in elements. */
struct Extent {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 0;
};

inline uint32_t blocks(uint32_t pixels, uint32_t block) {
    return block > 1u ? (pixels + block - 1u) / block : pixels;
}

/* Metal permits raw copies between a compressed format and an uncompressed
 * format when one compressed block has exactly the destination texel's byte
 * size. Coordinates on the compressed side are expressed in block units. */
inline bool block_compatible_formats(bool src_compressed, uint32_t src_bpe,
                                     uint32_t src_blk_w, uint32_t src_blk_h,
                                     bool dst_compressed, uint32_t dst_bpe,
                                     uint32_t dst_blk_w, uint32_t dst_blk_h) {
    const bool one_compressed = src_compressed != dst_compressed;
    const uint32_t cw = src_compressed ? src_blk_w : dst_blk_w;
    const uint32_t ch = src_compressed ? src_blk_h : dst_blk_h;
    return one_compressed && src_bpe != 0u && src_bpe == dst_bpe && cw > 1u && ch > 1u &&
           ((!src_compressed && src_blk_w == 1u && src_blk_h == 1u) ||
            (!dst_compressed && dst_blk_w == 1u && dst_blk_h == 1u));
}

inline bool block_copy_origin_aligned(uint32_t x, uint32_t y, bool compressed,
                                      uint32_t blk_w, uint32_t blk_h) {
    return !compressed || ((x % std::max(1u, blk_w)) == 0u &&
                           (y % std::max(1u, blk_h)) == 0u);
}

/* A level of a linear surface: `base` is the level's first byte, offsets are in elements. */
inline MemRegion linear_region(uint64_t base, uint64_t row_pitch, uint64_t slice_pitch,
                               uint32_t x, uint32_t y, uint32_t z, uint32_t bpe) {
    return {base + z * slice_pitch + y * row_pitch + static_cast<uint64_t>(x) * bpe,
            row_pitch, slice_pitch};
}

/* Whether shader accesses of this region need byte loads and stores. */
inline bool needs_byte_access(const MemRegion &m, uint32_t bpe, const Extent &e) {
    const uint64_t align = bpe < 4u ? bpe : 4u;
    uint64_t bits = m.va;
    if (e.height > 1u) bits |= m.row_pitch;
    if (e.depth > 1u) bits |= m.slice_pitch;
    return (bits % align) != 0u;
}

/* Fill one SDMA linear sub-window packet when the whole region fits its field limits. */
inline bool sdma_window(const MemRegion &src, const MemRegion &dst, const Extent &e, uint32_t bpe,
                        gm_native_sdma7_linear_sw_op_t &op) {
    op = {};
    if (e.depth != 1u || !e.width || !e.height || !bpe || bpe > 16u || (bpe & (bpe - 1u)) ||
        src.va % bpe || dst.va % bpe || src.row_pitch % bpe || dst.row_pitch % bpe ||
        e.width > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX ||
        e.height > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX) {
        return false;
    }
    const uint64_t sp = src.row_pitch / bpe, dp = dst.row_pitch / bpe;
    if (sp < e.width || dp < e.width || sp > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX ||
        dp > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX || sp * e.height > (1ull << 28u) ||
        dp * e.height > (1ull << 28u)) {
        return false;
    }
    op.src_va = src.va;
    op.dst_va = dst.va;
    op.src_pitch_px = static_cast<uint32_t>(sp);
    op.src_slice_pitch_px = static_cast<uint32_t>(sp * e.height);
    op.dst_pitch_px = static_cast<uint32_t>(dp);
    op.dst_slice_pitch_px = static_cast<uint32_t>(dp * e.height);
    op.width = e.width;
    op.height = e.height;
    op.depth = 1u;
    op.bpe = static_cast<uint8_t>(bpe);
    return true;
}

/* The fallback when no single packet can express the region: one linear copy per row. */
template <typename Spec>
inline std::vector<Spec> row_copies(const MemRegion &src, const MemRegion &dst, const Extent &e,
                                    uint32_t bpe) {
    std::vector<Spec> ops;
    const uint64_t row = static_cast<uint64_t>(e.width) * bpe;
    ops.reserve(static_cast<size_t>(e.height) * e.depth);
    for (uint32_t z = 0; z < e.depth; ++z) {
        for (uint32_t y = 0; y < e.height; ++y) {
            ops.push_back({src.va + z * src.slice_pitch + y * src.row_pitch,
                           dst.va + z * dst.slice_pitch + y * dst.row_pitch, row});
        }
    }
    return ops;
}

/* Linear temporary staging layout for overlapping same-subresource texture->texture copies. */
struct OverlapSelfBlitPlan {
    uint64_t row_pitch   = 0ull;
    uint64_t slice_pitch = 0ull;
    uint64_t total_bytes = 0ull;
};

inline bool plan_overlap_self_blit_staging(const Extent &e, uint32_t bpe, OverlapSelfBlitPlan &out) {
    out = {};
    if (e.width == 0u || e.height == 0u || e.depth == 0u || bpe == 0u || bpe > 64u) {
        return false;
    }
    const uint64_t raw_row = static_cast<uint64_t>(e.width) * static_cast<uint64_t>(bpe);
    if (raw_row == 0ull || raw_row > (1ull << 30u)) {
        return false;
    }
    const uint64_t row_pitch = (raw_row + 255ull) & ~255ull;
    if (row_pitch < raw_row || e.height > (1ull << 30u) / row_pitch) {
        return false;
    }
    const uint64_t slice_pitch = row_pitch * static_cast<uint64_t>(e.height);
    if (slice_pitch == 0ull || e.depth > (1ull << 30u) / slice_pitch) {
        return false;
    }
    out.row_pitch = row_pitch;
    out.slice_pitch = slice_pitch;
    out.total_bytes = slice_pitch * static_cast<uint64_t>(e.depth);
    return out.total_bytes > 0ull;
}

} // namespace gm::native::copy

#endif
