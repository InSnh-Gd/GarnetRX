// SPDX-License-Identifier: MIT
#ifndef GARNET_SPARSE_REGIONS_H
#define GARNET_SPARSE_REGIONS_H

#include <stddef.h>
#include <stdint.h>

// MTLSparseTextureRegionAlignmentMode (asserted against Metal headers)
enum {
    RDNA4SP_ALIGN_OUTWARD = 0,
    RDNA4SP_ALIGN_INWARD  = 1,
};

typedef struct {
    uint64_t x, y, z;
} rdna4sp_origin;

typedef struct {
    uint64_t width, height, depth;
} rdna4sp_size;

typedef struct {
    rdna4sp_origin origin;
    rdna4sp_size   size;
} rdna4sp_region;

// ---- Pixel <-> Tile region conversions ----

static inline int rdna4sp_axis_px_to_tile(uint64_t orig, uint64_t size, uint64_t tile_dim,
                                          uint32_t align_mode, uint64_t *t_orig, uint64_t *t_size) {
    if (!tile_dim || !t_orig || !t_size) return 0;
    if (orig > UINT64_MAX - size) return 0;
    if (size == 0u) {
        *t_orig = orig / tile_dim;
        *t_size = 0u;
        return 1;
    }
    const uint64_t end_px = orig + size;
    if (align_mode == RDNA4SP_ALIGN_OUTWARD) {
        const uint64_t start_t = orig / tile_dim;
        const uint64_t end_t = ((end_px - 1u) / tile_dim) + 1u;
        *t_orig = start_t;
        *t_size = end_t - start_t;
        return 1;
    }
    if (align_mode == RDNA4SP_ALIGN_INWARD) {
        const uint64_t start_t = (orig == 0u) ? 0u : (((orig - 1u) / tile_dim) + 1u);
        const uint64_t end_t = end_px / tile_dim;
        *t_orig = start_t;
        *t_size = end_t > start_t ? (end_t - start_t) : 0u;
        return 1;
    }
    return 0;
}

static inline int rdna4sp_convert_pixel_regions_to_tiles(const rdna4sp_region *pixel_regions,
                                                         rdna4sp_region *tile_regions,
                                                         rdna4sp_size tile_size,
                                                         uint32_t alignment_mode,
                                                         size_t num_regions) {
    if (num_regions == 0u) return 1;
    if (!pixel_regions || !tile_regions) return 0;
    if (!tile_size.width || !tile_size.height || !tile_size.depth) return 0;
    if (alignment_mode != RDNA4SP_ALIGN_OUTWARD && alignment_mode != RDNA4SP_ALIGN_INWARD) return 0;
    for (size_t i = 0; i < num_regions; i++) {
        rdna4sp_region out;
        if (!rdna4sp_axis_px_to_tile(pixel_regions[i].origin.x, pixel_regions[i].size.width,
                                     tile_size.width, alignment_mode, &out.origin.x, &out.size.width) ||
            !rdna4sp_axis_px_to_tile(pixel_regions[i].origin.y, pixel_regions[i].size.height,
                                     tile_size.height, alignment_mode, &out.origin.y, &out.size.height) ||
            !rdna4sp_axis_px_to_tile(pixel_regions[i].origin.z, pixel_regions[i].size.depth,
                                     tile_size.depth, alignment_mode, &out.origin.z, &out.size.depth)) {
            return 0;
        }
        tile_regions[i] = out;
    }
    return 1;
}

static inline int rdna4sp_axis_tile_to_px(uint64_t orig, uint64_t size, uint64_t tile_dim,
                                          uint64_t *p_orig, uint64_t *p_size) {
    if (!tile_dim || !p_orig || !p_size) return 0;
    if (orig > UINT64_MAX / tile_dim || size > UINT64_MAX / tile_dim) return 0;
    const uint64_t po = orig * tile_dim;
    const uint64_t ps = size * tile_dim;
    if (po > UINT64_MAX - ps) return 0;
    *p_orig = po;
    *p_size = ps;
    return 1;
}

static inline int rdna4sp_convert_tile_regions_to_pixels(const rdna4sp_region *tile_regions,
                                                         rdna4sp_region *pixel_regions,
                                                         rdna4sp_size tile_size,
                                                         size_t num_regions) {
    if (num_regions == 0u) return 1;
    if (!tile_regions || !pixel_regions) return 0;
    if (!tile_size.width || !tile_size.height || !tile_size.depth) return 0;
    for (size_t i = 0; i < num_regions; i++) {
        rdna4sp_region out;
        if (!rdna4sp_axis_tile_to_px(tile_regions[i].origin.x, tile_regions[i].size.width,
                                     tile_size.width, &out.origin.x, &out.size.width) ||
            !rdna4sp_axis_tile_to_px(tile_regions[i].origin.y, tile_regions[i].size.height,
                                     tile_size.height, &out.origin.y, &out.size.height) ||
            !rdna4sp_axis_tile_to_px(tile_regions[i].origin.z, tile_regions[i].size.depth,
                                     tile_size.depth, &out.origin.z, &out.size.depth)) {
            return 0;
        }
        pixel_regions[i] = out;
    }
    return 1;
}

#endif
