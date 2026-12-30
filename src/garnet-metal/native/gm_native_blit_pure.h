/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_blit_pure.h - Pure-native GFX12 blit, fill, and copy PM4 compute
 * meta-dispatch encoder and SDMA v7.0 packet builder.
 *
 * Supports:
 * - copyFromBuffer:toBuffer: (16B vectorized fast path + unaligned head/tail +
 *   overlap and bounds validation + SDMA v7.0 COPY_LINEAR builder)
 * - fillBuffer:range:value: (4B/16B vectorized fast path + unaligned edges +
 *   SDMA v7.0 CONSTANT_FILL builder)
 * - copyFromBuffer:toTexture: & copyFromTexture:toBuffer: (tight last-row
 *   bounds validation + compute meta dispatch + SDMA v7.0 COPY_TILED_SUB_WINDOW)
 * - copyFromTexture:toTexture: (2D, 3D, and texture array slices)
 *
 * Integrates directly with gm_native_compute_encoder_t and gm_native_hazard.h
 * so independent blits emit zero barriers and chained blits/computes emit
 * GFX12 L0-only barriers (0x180) while keeping unified coherent GL2 resident.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_BLIT_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_BLIT_PURE_H

#include "gm_native_compute_pure.h"
#include "gm_native_hazard.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX12 SDMA v7.0 packet opcodes, policies, and layout invariants ---- */
#define GM_NATIVE_SDMA7_OP_NOP                     0u
#define GM_NATIVE_SDMA7_OP_COPY                    1u
#define GM_NATIVE_SDMA7_OP_FENCE                   5u
#define GM_NATIVE_SDMA7_OP_CONST_FILL              11u /* 0x0B */
#define GM_NATIVE_SDMA7_OP_GCR_REQ                 17u /* 0x11 */

#define GM_NATIVE_SDMA7_SUBOP_COPY_LINEAR          0u
#define GM_NATIVE_SDMA7_SUBOP_COPY_LINEAR_SUB_WIN  4u
#define GM_NATIVE_SDMA7_SUBOP_COPY_TILED_SUB_WIN   5u
#define GM_NATIVE_SDMA7_SUBOP_COPY_T2T_SUB_WIN     6u

#define GM_NATIVE_SDMA7_MALL_POLICY_RT             0u
#define GM_NATIVE_SDMA7_MALL_POLICY_NT             1u
#define GM_NATIVE_SDMA7_MALL_POLICY_HT             2u
#define GM_NATIVE_SDMA7_MALL_POLICY_LU             3u

#define GM_NATIVE_SDMA7_COPY_LINEAR_DWORDS         7u
#define GM_NATIVE_SDMA7_LINEAR_SW_DWORDS           13u
#define GM_NATIVE_SDMA7_CONST_FILL_DWORDS          5u
#define GM_NATIVE_SDMA7_GCR_REQ_DWORDS             5u
#define GM_NATIVE_SDMA7_T2T_DWORDS                 15u
#define GM_NATIVE_SDMA7_TILED_SW_DWORDS            14u
#define GM_NATIVE_SDMA7_TILED_SW_DCC_DWORDS        15u

#define GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES      0x3FFFFF00ull
#define GM_NATIVE_SDMA7_CONST_FILL_MAX_BYTES       0x3FFFFFFCull
#define GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX       65536u
#define GM_NATIVE_SDMA7_CHUNK_DEFAULT_BYTES        (16ull << 20) /* 16 MiB */
#define GM_NATIVE_SDMA7_TILED_64K_ALIGN            65536ull
#define GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX        16384u
#define GM_NATIVE_SDMA7_SW_64KB_2D                 3u /* ADDR3_SW_64KB_2D */

/* SDMA v7.0 GCR_REQ control mask: SEQ_FORWARD|GL2_WB|GL2_INV|GLV_INV|GLK_INV|GLI_INV. */
#define GM_NATIVE_SDMA7_GCR_CNTL                   0x0001C181u

/* SDMA v7.0 Inline DCC DW14 bitfields (matching Mesa ac_cmdbuf_sdma.c & sdma_tiled_pure.h). */
#define GM_NATIVE_SDMA7_DCC_DATA_FMT_MASK          0x3Fu
#define GM_NATIVE_SDMA7_DCC_NUM_TYPE_SHIFT         9u
#define GM_NATIVE_SDMA7_DCC_READ_CM_SHIFT          16u
#define GM_NATIVE_SDMA7_DCC_WRITE_CM_SHIFT         18u
#define GM_NATIVE_SDMA7_DCC_MAX_COM_SHIFT          24u
#define GM_NATIVE_SDMA7_DCC_MAX_UCOM_SHIFT         26u
#define GM_NATIVE_SDMA7_DCC_READ_CM_DECOMPRESS     2u
#define GM_NATIVE_SDMA7_DCC_WRITE_CM_COMPRESS      1u
#define GM_NATIVE_SDMA7_DCC_WRITE_CM_UNCOMPRESSED  2u
#define GM_NATIVE_SDMA7_DCC_MAX_BLOCK_128B         1u
#define GM_NATIVE_SDMA7_DCC_MAX_BLOCK_256B         2u

/* Compute meta-dispatch workgroup defaults. */
#define GM_NATIVE_BLIT_VEC16_BYTES                 16u
#define GM_NATIVE_BLIT_U32_BYTES                   4u
#define GM_NATIVE_BLIT_LINEAR_WG_SIZE              64u
#define GM_NATIVE_BLIT_TEX2D_WG_X                  8u
#define GM_NATIVE_BLIT_TEX2D_WG_Y                  8u

typedef enum gm_native_blit_status {
    GM_NATIVE_BLIT_OK                 = 0,
    GM_NATIVE_BLIT_ERR_INVALID_ARG    = -1,
    GM_NATIVE_BLIT_ERR_READ_ONLY      = -2,
    GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS  = -3,
    GM_NATIVE_BLIT_ERR_BAD_VA         = -4,
    GM_NATIVE_BLIT_ERR_OVERLAP        = -5,
    GM_NATIVE_BLIT_ERR_UNALIGNED      = -6,
    GM_NATIVE_BLIT_ERR_NO_PIPELINE    = -7,
    GM_NATIVE_BLIT_ERR_IB_OVERFLOW    = -8,
} gm_native_blit_status_t;

typedef enum gm_native_blit_tex_dir {
    GM_NATIVE_BLIT_BUF_TO_TEX = 0,
    GM_NATIVE_BLIT_TEX_TO_BUF = 1,
} gm_native_blit_tex_dir_t;

/* Compiled GFX12 compute meta-shader descriptor used by native blit paths. */
typedef struct gm_native_blit_kernel_desc {
    uint64_t code_va;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t compute_resource_limits;
    uint32_t wave_size;
    uint32_t threads[3];
    uint32_t num_user_sgprs;
} gm_native_blit_kernel_desc_t;

typedef struct gm_native_blit_pipelines {
    gm_native_blit_kernel_desc_t buf_copy_vec16; /* 16B-per-thread vectorized copy */
    gm_native_blit_kernel_desc_t buf_copy_byte;  /* 1B-per-thread unaligned/tail copy */
    gm_native_blit_kernel_desc_t buf_fill_u32;   /* 4B-per-thread replicated u32 fill */
    gm_native_blit_kernel_desc_t buf_fill_byte;  /* 1B-per-thread unaligned/tail fill */
    gm_native_blit_kernel_desc_t buf_to_tex;     /* 2D/3D/array buffer -> texture copy */
    gm_native_blit_kernel_desc_t tex_to_buf;     /* 2D/3D/array texture -> buffer copy */
    gm_native_blit_kernel_desc_t tex_to_tex;     /* 2D/3D/array texture -> texture copy */
} gm_native_blit_pipelines_t;

/* 64-byte push-parameter block consumed by native blit compute meta-kernels. */
typedef struct gm_native_blit_params {
    uint64_t src_va;
    uint64_t dst_va;
    uint64_t byte_count;
    uint32_t fill_word;
    uint32_t bpp_and_flags;     /* [7:0]=bpp, [15:8]=block_dim, [16]=reverse_copy */
    uint32_t src_origin[3];
    uint32_t dst_origin[3];
    uint32_t extent[3];
    uint32_t row_stride_bytes;
    uint32_t slice_stride_bytes;
    uint32_t slice_count;
} gm_native_blit_params_t;

/* ---- Buffer-to-buffer copy request & plan ---- */
typedef struct gm_native_blit_buf_copy_req {
    uint64_t src_bo_id;
    uint64_t src_gpu_va;
    uint64_t src_offset;
    uint64_t src_len;
    uint64_t dst_bo_id;
    uint64_t dst_gpu_va;
    uint64_t dst_offset;
    uint64_t dst_len;
    uint64_t size;
    bool     dst_read_only;
} gm_native_blit_buf_copy_req_t;

typedef struct gm_native_blit_buf_copy_plan {
    gm_native_blit_status_t status;
    uint64_t src_start_va;
    uint64_t dst_start_va;
    uint64_t head_bytes;       /* Unaligned prefix [0..15] bytes */
    uint64_t vec16_offset;     /* Byte offset from start where 16B bulk begins */
    uint64_t vec16_bytes;      /* Multiple of 16B covered by vec16 fast path */
    uint64_t tail_offset;      /* Byte offset from start where unaligned tail begins */
    uint64_t tail_bytes;       /* Remaining suffix bytes */
    uint32_t head_groups;
    uint32_t vec16_groups;
    uint32_t tail_groups;
    bool     overlaps;         /* True if src and dst VA ranges overlap */
    bool     sdma_eligible;    /* True if non-overlapping, 4B-aligned for SDMA 7.0 */
} gm_native_blit_buf_copy_plan_t;

/* ---- Buffer fill request & plan ---- */
typedef struct gm_native_blit_buf_fill_req {
    uint64_t dst_bo_id;
    uint64_t dst_gpu_va;
    uint64_t dst_offset;
    uint64_t dst_len;
    uint64_t size;
    uint8_t  value;
    bool     dst_read_only;
} gm_native_blit_buf_fill_req_t;

typedef struct gm_native_blit_buf_fill_plan {
    gm_native_blit_status_t status;
    uint64_t dst_start_va;
    uint32_t fill_word;        /* value * 0x01010101u */
    uint64_t head_bytes;       /* Unaligned prefix [0..3] bytes */
    uint64_t u32_offset;       /* Byte offset from start where 4B bulk begins */
    uint64_t u32_bytes;        /* Multiple of 4B covered by u32 fast path */
    uint64_t tail_offset;      /* Byte offset from start where unaligned tail begins */
    uint64_t tail_bytes;       /* Remaining suffix [0..3] bytes */
    uint32_t head_groups;
    uint32_t u32_groups;
    uint32_t tail_groups;
    bool     sdma_eligible;    /* True if 4B-aligned VA and size for SDMA 7.0 CONST_FILL */
} gm_native_blit_buf_fill_plan_t;

/* ---- Buffer <-> Texture copy request & plan ---- */
typedef struct gm_native_blit_buf_tex_req {
    gm_native_blit_tex_dir_t dir;
    uint64_t buf_bo_id;
    uint64_t buf_gpu_va;
    uint64_t buf_offset;
    uint64_t buf_len;
    uint64_t bytes_per_row;
    uint64_t bytes_per_image;

    uint64_t tex_bo_id;
    uint64_t tex_gpu_va;
    uint64_t tex_desc_va;      /* Optional 32B GFX12 T# descriptor VA for compute meta */
    uint32_t tex_width;
    uint32_t tex_height;
    uint32_t tex_depth;
    uint32_t tex_array_layers;
    uint32_t mip_level;
    uint32_t array_slice;

    uint32_t origin_x;
    uint32_t origin_y;
    uint32_t origin_z;
    uint32_t width;
    uint32_t height;
    uint32_t depth;

    uint32_t bpp;              /* Bytes per pixel (or per compressed block) */
    uint32_t block_dim;        /* 1 for uncompressed, 4 for BC/ASTC */
    bool     tex_is_linear;
    bool     tex_has_dcc;
    uint8_t  tile_swizzle;
    uint8_t  tex_swizzle_mode; /* 0 = linear, 3 = SW_64KB_2D */
    bool     dst_read_only;
} gm_native_blit_buf_tex_req_t;

typedef struct gm_native_blit_buf_tex_plan {
    gm_native_blit_status_t status;
    uint64_t buf_start_va;
    uint64_t min_row_bytes;
    uint64_t row_stride_bytes;
    uint64_t tight_slice_bytes;
    uint64_t slice_stride_bytes;
    uint64_t min_required_buf_bytes; /* Exact tight last-row required buffer byte extent */
    uint32_t dispatch_groups[3];
    bool     sdma_tiled_eligible;    /* Eligible for SDMA 7.0 COPY_TILED_SUB_WINDOW */
} gm_native_blit_buf_tex_plan_t;

/* ---- Texture-to-Texture copy request & plan (2D/3D/array) ---- */
typedef struct gm_native_blit_tex_copy_req {
    uint64_t src_bo_id;
    uint64_t src_gpu_va;
    uint64_t src_desc_va;
    uint32_t src_width;
    uint32_t src_height;
    uint32_t src_depth;
    uint32_t src_array_layers;
    uint32_t src_mip_level;
    uint32_t src_slice;
    uint32_t src_origin_x;
    uint32_t src_origin_y;
    uint32_t src_origin_z;

    uint64_t dst_bo_id;
    uint64_t dst_gpu_va;
    uint64_t dst_desc_va;
    uint32_t dst_width;
    uint32_t dst_height;
    uint32_t dst_depth;
    uint32_t dst_array_layers;
    uint32_t dst_mip_level;
    uint32_t dst_slice;
    uint32_t dst_origin_x;
    uint32_t dst_origin_y;
    uint32_t dst_origin_z;

    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t slice_count;
    uint32_t bpp;
    uint32_t block_dim;
    bool     dst_read_only;
} gm_native_blit_tex_copy_req_t;

typedef struct gm_native_blit_tex_copy_plan {
    gm_native_blit_status_t status;
    uint32_t dispatch_groups[3];
    uint32_t total_z_slices;
} gm_native_blit_tex_copy_plan_t;

/* ---- SDMA v7.0 COPY_TILED_SUB_WINDOW descriptor ---- */
typedef struct gm_native_sdma7_tiled_sw_op {
    uint64_t tiled_va;                 /* 64 KiB aligned */
    uint64_t linear_va;                /* 4B aligned */
    uint32_t tiled_x;
    uint32_t tiled_y;
    uint32_t tiled_width;
    uint32_t tiled_height;
    uint32_t linear_x;
    uint32_t linear_y;
    uint32_t linear_pitch_px;
    uint32_t linear_slice_pitch_px;
    uint32_t copy_width;
    uint32_t copy_height;
    uint8_t  bpe;                      /* 1, 2, 4, 8, or 16 */
    uint8_t  swizzle_mode;             /* GM_NATIVE_SDMA7_SW_64KB_2D (3) */
    bool     detile;                   /* true = tiled -> linear, false = linear -> tiled */
    bool     dcc;
    uint8_t  dcc_max_compressed_block; /* 1 = 128B, 2 = 256B */
    uint8_t  dcc_data_format;          /* 0 = uncompressed WRITE_CM(2) */
    uint8_t  dcc_number_type;
} gm_native_sdma7_tiled_sw_op_t;

/* ---- Internal VA & geometry helpers ---- */

static inline bool gm_native_blit_va_range_valid(uint64_t base,
                                                 uint64_t offset,
                                                 uint64_t len,
                                                 uint64_t *out_start) {
    if (base == 0ull || len == 0ull)
        return false;
    if (offset > UINT64_MAX - base)
        return false;
    const uint64_t start = base + offset;
    if (len - 1ull > UINT64_MAX - start)
        return false;
    const uint64_t last = start + (len - 1ull);
    if (!gm_native_va_is_canonical_48(start) || !gm_native_va_is_canonical_48(last))
        return false;
    if ((start >> 47) != (last >> 47))
        return false;
    if (out_start)
        *out_start = start;
    return true;
}

static inline bool gm_native_blit_va_ranges_overlap(uint64_t a_start, uint64_t a_len,
                                                    uint64_t b_start, uint64_t b_len) {
    if (a_len == 0ull || b_len == 0ull)
        return false;
    if ((a_len - 1ull) > UINT64_MAX - a_start || (b_len - 1ull) > UINT64_MAX - b_start)
        return true;
    const uint64_t a_last = a_start + (a_len - 1ull);
    const uint64_t b_last = b_start + (b_len - 1ull);
    return a_start <= b_last && b_start <= a_last;
}

static inline uint32_t gm_native_blit_mip_dim(uint32_t base_dim, uint32_t mip_level) {
    if (base_dim == 0u)
        return 0u;
    if (mip_level >= 32u)
        return 1u;
    const uint32_t d = base_dim >> mip_level;
    return d > 0u ? d : 1u;
}

static inline uint32_t gm_native_blit_ceil_div_u64(uint64_t num, uint64_t den) {
    if (num == 0ull || den == 0ull)
        return 0u;
    const uint64_t q = (num - 1ull) / den + 1ull;
    return (q > 0xFFFFFFFFull) ? 0u : (uint32_t)q;
}

static inline bool gm_native_blit_kernel_valid(const gm_native_blit_kernel_desc_t *k) {
    if (!k || k->code_va == 0ull ||
        (k->code_va & (GM_NATIVE_GFX12_CODE_ALIGN_BYTES - 1u)) != 0ull ||
        !gm_native_va_is_canonical_48(k->code_va)) {
        return false;
    }
    if (k->wave_size != 32u && k->wave_size != 64u)
        return false;
    if (k->threads[0] == 0u || k->threads[1] == 0u || k->threads[2] == 0u)
        return false;
    const uint64_t total =
        (uint64_t)k->threads[0] * (uint64_t)k->threads[1] * (uint64_t)k->threads[2];
    return total <= 1024ull && k->num_user_sgprs <= GM_NATIVE_COMPUTE_MAX_USER_SGPRS;
}

/* ---- 1. Buffer-to-Buffer Copy Planner & PM4 Compute Meta Emitter ---- */

static inline gm_native_blit_status_t gm_native_blit_plan_buf_copy(
    const gm_native_blit_buf_copy_req_t *req,
    gm_native_blit_buf_copy_plan_t *out) {
    if (!out)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!req || req->size == 0ull) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }
    if (req->dst_read_only) {
        out->status = GM_NATIVE_BLIT_ERR_READ_ONLY;
        return out->status;
    }
    if (req->src_offset > req->src_len || req->size > req->src_len - req->src_offset ||
        req->dst_offset > req->dst_len || req->size > req->dst_len - req->dst_offset) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }
    uint64_t src_va = 0ull, dst_va = 0ull;
    if (!gm_native_blit_va_range_valid(req->src_gpu_va, req->src_offset, req->size, &src_va) ||
        !gm_native_blit_va_range_valid(req->dst_gpu_va, req->dst_offset, req->size, &dst_va)) {
        out->status = GM_NATIVE_BLIT_ERR_BAD_VA;
        return out->status;
    }

    out->src_start_va = src_va;
    out->dst_start_va = dst_va;
    out->overlaps = gm_native_blit_va_ranges_overlap(src_va, req->size, dst_va, req->size);
    if (out->overlaps) {
        /* Reject in-place overlapping copies to prevent race corruption across parallel WGPs. */
        out->status = GM_NATIVE_BLIT_ERR_OVERLAP;
        return out->status;
    }

    out->sdma_eligible = (((src_va | dst_va | req->size) & 3ull) == 0ull) &&
                         (req->size <= GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES);

    /* Split into unaligned head + 16B vectorized fast path + unaligned tail when co-aligned. */
    const uint64_t src_mod = src_va & 15ull;
    const uint64_t dst_mod = dst_va & 15ull;
    if (src_mod == dst_mod && req->size >= GM_NATIVE_BLIT_VEC16_BYTES) {
        const uint64_t head = (16ull - src_mod) & 15ull;
        if (head < req->size && (req->size - head) >= GM_NATIVE_BLIT_VEC16_BYTES) {
            const uint64_t rem = req->size - head;
            const uint64_t vec16 = rem & ~15ull;
            const uint64_t tail = rem - vec16;
            out->head_bytes = head;
            out->vec16_offset = head;
            out->vec16_bytes = vec16;
            out->tail_offset = head + vec16;
            out->tail_bytes = tail;
            out->head_groups = gm_native_blit_ceil_div_u64(head, GM_NATIVE_BLIT_LINEAR_WG_SIZE);
            out->vec16_groups = gm_native_blit_ceil_div_u64(vec16 / GM_NATIVE_BLIT_VEC16_BYTES,
                                                            GM_NATIVE_BLIT_LINEAR_WG_SIZE);
            out->tail_groups = gm_native_blit_ceil_div_u64(tail, GM_NATIVE_BLIT_LINEAR_WG_SIZE);
            out->status = GM_NATIVE_BLIT_OK;
            return out->status;
        }
    }

    /* Fallback to byte-granular path for relative-unaligned or tiny (<16B) copies. */
    out->head_bytes = 0ull;
    out->vec16_offset = 0ull;
    out->vec16_bytes = 0ull;
    out->tail_offset = 0ull;
    out->tail_bytes = req->size;
    out->tail_groups = gm_native_blit_ceil_div_u64(req->size, GM_NATIVE_BLIT_LINEAR_WG_SIZE);
    out->status = GM_NATIVE_BLIT_OK;
    return out->status;
}

static inline gm_native_blit_status_t gm_native_blit_emit_compute_step(
    gm_native_compute_encoder_t *enc,
    const gm_native_blit_kernel_desc_t *k,
    const uint32_t groups[3],
    uint64_t stage_or_param_va,
    uint64_t aux_va,
    const gm_native_hazard_op_t *hazard_op) {
    if (!gm_native_blit_kernel_valid(k))
        return GM_NATIVE_BLIT_ERR_NO_PIPELINE;
    if (stage_or_param_va == 0ull || !gm_native_va_is_canonical_48(stage_or_param_va))
        return GM_NATIVE_BLIT_ERR_BAD_VA;
    if (groups[0] == 0u || groups[1] == 0u || groups[2] == 0u)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;

    gm_native_compute_dispatch_t d;
    memset(&d, 0, sizeof(d));
    d.code_va = k->code_va;
    d.rsrc1 = k->rsrc1;
    d.rsrc2 = k->rsrc2;
    d.rsrc3 = k->rsrc3;
    d.compute_resource_limits = k->compute_resource_limits;
    d.wave_size = k->wave_size;
    d.threads[0] = k->threads[0];
    d.threads[1] = k->threads[1];
    d.threads[2] = k->threads[2];
    d.groups[0] = groups[0];
    d.groups[1] = groups[1];
    d.groups[2] = groups[2];
    d.user_data[0] = (uint32_t)(stage_or_param_va & 0xFFFFFFFFull);
    d.user_data[1] = (uint32_t)(stage_or_param_va >> 32);
    d.user_data[2] = (uint32_t)(aux_va & 0xFFFFFFFFull);
    d.user_data[3] = (uint32_t)(aux_va >> 32);
    d.num_user_sgprs = k->num_user_sgprs ? k->num_user_sgprs : 4u;
    d.partial_tg_requested = false;

    if (!gm_native_encoder_emit_dispatch(enc, &d, hazard_op))
        return GM_NATIVE_BLIT_ERR_IB_OVERFLOW;
    return GM_NATIVE_BLIT_OK;
}

static inline gm_native_blit_status_t gm_native_blit_emit_buf_copy(
    gm_native_compute_encoder_t *enc,
    const gm_native_blit_pipelines_t *pipes,
    const gm_native_blit_buf_copy_req_t *req,
    uint64_t param_gpu_va,
    gm_native_blit_params_t out_params[3],
    uint32_t *out_param_count,
    gm_native_blit_buf_copy_plan_t *out_plan) {
    if (!enc || !pipes || !req)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;
    if (out_param_count)
        *out_param_count = 0u;

    gm_native_blit_buf_copy_plan_t plan;
    gm_native_blit_status_t st = gm_native_blit_plan_buf_copy(req, &plan);
    if (out_plan)
        *out_plan = plan;
    if (st != GM_NATIVE_BLIT_OK)
        return st;

    const gm_native_bo_access_t accesses[2] = {
        {req->src_bo_id ? req->src_bo_id : req->src_gpu_va,
         req->src_offset, req->size, GM_NATIVE_HAZARD_ACCESS_READ},
        {req->dst_bo_id ? req->dst_bo_id : req->dst_gpu_va,
         req->dst_offset, req->size, GM_NATIVE_HAZARD_ACCESS_WRITE},
    };
    const gm_native_hazard_op_t h_op = {accesses, 2u, false, false, false, false};

    uint32_t step = 0u;
    if (plan.head_bytes > 0ull) {
        const uint32_t groups[3] = {plan.head_groups, 1u, 1u};
        if (out_params) {
            memset(&out_params[step], 0, sizeof(out_params[step]));
            out_params[step].src_va = plan.src_start_va;
            out_params[step].dst_va = plan.dst_start_va;
            out_params[step].byte_count = plan.head_bytes;
        }
        st = gm_native_blit_emit_compute_step(
            enc, &pipes->buf_copy_byte, groups,
            param_gpu_va + (uint64_t)step * sizeof(gm_native_blit_params_t),
            0ull, (step == 0u) ? &h_op : NULL);
        if (st != GM_NATIVE_BLIT_OK)
            return st;
        ++step;
    }
    if (plan.vec16_bytes > 0ull) {
        const uint32_t groups[3] = {plan.vec16_groups, 1u, 1u};
        if (out_params) {
            memset(&out_params[step], 0, sizeof(out_params[step]));
            out_params[step].src_va = plan.src_start_va + plan.vec16_offset;
            out_params[step].dst_va = plan.dst_start_va + plan.vec16_offset;
            out_params[step].byte_count = plan.vec16_bytes;
        }
        st = gm_native_blit_emit_compute_step(
            enc, &pipes->buf_copy_vec16, groups,
            param_gpu_va + (uint64_t)step * sizeof(gm_native_blit_params_t),
            0ull, (step == 0u) ? &h_op : NULL);
        if (st != GM_NATIVE_BLIT_OK)
            return st;
        ++step;
    }
    if (plan.tail_bytes > 0ull) {
        const uint32_t groups[3] = {plan.tail_groups, 1u, 1u};
        if (out_params) {
            memset(&out_params[step], 0, sizeof(out_params[step]));
            out_params[step].src_va = plan.src_start_va + plan.tail_offset;
            out_params[step].dst_va = plan.dst_start_va + plan.tail_offset;
            out_params[step].byte_count = plan.tail_bytes;
        }
        st = gm_native_blit_emit_compute_step(
            enc, &pipes->buf_copy_byte, groups,
            param_gpu_va + (uint64_t)step * sizeof(gm_native_blit_params_t),
            0ull, (step == 0u) ? &h_op : NULL);
        if (st != GM_NATIVE_BLIT_OK)
            return st;
        ++step;
    }

    if (out_param_count)
        *out_param_count = step;
    return GM_NATIVE_BLIT_OK;
}

/* ---- 2. Buffer Fill Planner & PM4 Compute Meta Emitter ---- */

static inline gm_native_blit_status_t gm_native_blit_plan_buf_fill(
    const gm_native_blit_buf_fill_req_t *req,
    gm_native_blit_buf_fill_plan_t *out) {
    if (!out)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!req || req->size == 0ull) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }
    if (req->dst_read_only) {
        out->status = GM_NATIVE_BLIT_ERR_READ_ONLY;
        return out->status;
    }
    if (req->dst_offset > req->dst_len || req->size > req->dst_len - req->dst_offset) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }
    uint64_t dst_va = 0ull;
    if (!gm_native_blit_va_range_valid(req->dst_gpu_va, req->dst_offset, req->size, &dst_va)) {
        out->status = GM_NATIVE_BLIT_ERR_BAD_VA;
        return out->status;
    }

    out->dst_start_va = dst_va;
    out->fill_word = (uint32_t)req->value * 0x01010101u;
    out->sdma_eligible = (((dst_va | req->size) & 3ull) == 0ull) &&
                         (req->size <= GM_NATIVE_SDMA7_CONST_FILL_MAX_BYTES);

    const uint64_t head = (4ull - (dst_va & 3ull)) & 3ull;
    if (req->size >= GM_NATIVE_BLIT_U32_BYTES && head < req->size &&
        (req->size - head) >= GM_NATIVE_BLIT_U32_BYTES) {
        const uint64_t rem = req->size - head;
        const uint64_t u32_bytes = rem & ~3ull;
        const uint64_t tail = rem - u32_bytes;
        out->head_bytes = head;
        out->u32_offset = head;
        out->u32_bytes = u32_bytes;
        out->tail_offset = head + u32_bytes;
        out->tail_bytes = tail;
        out->head_groups = gm_native_blit_ceil_div_u64(head, GM_NATIVE_BLIT_LINEAR_WG_SIZE);
        out->u32_groups = gm_native_blit_ceil_div_u64(u32_bytes / GM_NATIVE_BLIT_U32_BYTES,
                                                      GM_NATIVE_BLIT_LINEAR_WG_SIZE);
        out->tail_groups = gm_native_blit_ceil_div_u64(tail, GM_NATIVE_BLIT_LINEAR_WG_SIZE);
    } else {
        out->tail_bytes = req->size;
        out->tail_groups = gm_native_blit_ceil_div_u64(req->size, GM_NATIVE_BLIT_LINEAR_WG_SIZE);
    }

    out->status = GM_NATIVE_BLIT_OK;
    return out->status;
}

static inline gm_native_blit_status_t gm_native_blit_emit_buf_fill(
    gm_native_compute_encoder_t *enc,
    const gm_native_blit_pipelines_t *pipes,
    const gm_native_blit_buf_fill_req_t *req,
    uint64_t param_gpu_va,
    gm_native_blit_params_t out_params[3],
    uint32_t *out_param_count,
    gm_native_blit_buf_fill_plan_t *out_plan) {
    if (!enc || !pipes || !req)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;
    if (out_param_count)
        *out_param_count = 0u;

    gm_native_blit_buf_fill_plan_t plan;
    gm_native_blit_status_t st = gm_native_blit_plan_buf_fill(req, &plan);
    if (out_plan)
        *out_plan = plan;
    if (st != GM_NATIVE_BLIT_OK)
        return st;

    const gm_native_bo_access_t access = {
        req->dst_bo_id ? req->dst_bo_id : req->dst_gpu_va,
        req->dst_offset, req->size, GM_NATIVE_HAZARD_ACCESS_WRITE,
    };
    const gm_native_hazard_op_t h_op = {&access, 1u, false, false, false, false};

    uint32_t step = 0u;
    if (plan.head_bytes > 0ull) {
        const uint32_t groups[3] = {plan.head_groups, 1u, 1u};
        if (out_params) {
            memset(&out_params[step], 0, sizeof(out_params[step]));
            out_params[step].dst_va = plan.dst_start_va;
            out_params[step].byte_count = plan.head_bytes;
            out_params[step].fill_word = plan.fill_word;
        }
        st = gm_native_blit_emit_compute_step(
            enc, &pipes->buf_fill_byte, groups,
            param_gpu_va + (uint64_t)step * sizeof(gm_native_blit_params_t),
            0ull, (step == 0u) ? &h_op : NULL);
        if (st != GM_NATIVE_BLIT_OK)
            return st;
        ++step;
    }
    if (plan.u32_bytes > 0ull) {
        const uint32_t groups[3] = {plan.u32_groups, 1u, 1u};
        if (out_params) {
            memset(&out_params[step], 0, sizeof(out_params[step]));
            out_params[step].dst_va = plan.dst_start_va + plan.u32_offset;
            out_params[step].byte_count = plan.u32_bytes;
            out_params[step].fill_word = plan.fill_word;
        }
        st = gm_native_blit_emit_compute_step(
            enc, &pipes->buf_fill_u32, groups,
            param_gpu_va + (uint64_t)step * sizeof(gm_native_blit_params_t),
            0ull, (step == 0u) ? &h_op : NULL);
        if (st != GM_NATIVE_BLIT_OK)
            return st;
        ++step;
    }
    if (plan.tail_bytes > 0ull) {
        const uint32_t groups[3] = {plan.tail_groups, 1u, 1u};
        if (out_params) {
            memset(&out_params[step], 0, sizeof(out_params[step]));
            out_params[step].dst_va = plan.dst_start_va + plan.tail_offset;
            out_params[step].byte_count = plan.tail_bytes;
            out_params[step].fill_word = plan.fill_word;
        }
        st = gm_native_blit_emit_compute_step(
            enc, &pipes->buf_fill_byte, groups,
            param_gpu_va + (uint64_t)step * sizeof(gm_native_blit_params_t),
            0ull, (step == 0u) ? &h_op : NULL);
        if (st != GM_NATIVE_BLIT_OK)
            return st;
        ++step;
    }

    if (out_param_count)
        *out_param_count = step;
    return GM_NATIVE_BLIT_OK;
}

/* ---- 3. Buffer <-> Texture Copy Planner (Tight Last-Row Bounds) & Emitter ---- */

static inline gm_native_blit_status_t gm_native_blit_plan_buf_tex(
    const gm_native_blit_buf_tex_req_t *req,
    gm_native_blit_buf_tex_plan_t *out) {
    if (!out)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!req) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }
    if (req->dir != GM_NATIVE_BLIT_BUF_TO_TEX && req->dir != GM_NATIVE_BLIT_TEX_TO_BUF) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }
    if (req->dst_read_only) {
        out->status = GM_NATIVE_BLIT_ERR_READ_ONLY;
        return out->status;
    }
    if (req->width == 0u || req->height == 0u || req->depth == 0u || req->bpp == 0u ||
        req->tex_width == 0u || req->tex_height == 0u || req->tex_depth == 0u) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }

    const uint32_t layers = req->tex_array_layers ? req->tex_array_layers : 1u;
    if (req->array_slice >= layers) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }
    const uint32_t mip_w = gm_native_blit_mip_dim(req->tex_width, req->mip_level);
    const uint32_t mip_h = gm_native_blit_mip_dim(req->tex_height, req->mip_level);
    const uint32_t mip_d = gm_native_blit_mip_dim(req->tex_depth, req->mip_level);
    if ((uint64_t)req->origin_x + (uint64_t)req->width > (uint64_t)mip_w ||
        (uint64_t)req->origin_y + (uint64_t)req->height > (uint64_t)mip_h ||
        (uint64_t)req->origin_z + (uint64_t)req->depth > (uint64_t)mip_d) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    /* Tight last-row bounds validation (no trailing padding required on the final row/slice). */
    const uint32_t bd = req->block_dim ? req->block_dim : 1u;
    const uint64_t row_blocks = ((uint64_t)req->width + (uint64_t)(bd - 1u)) / (uint64_t)bd;
    const uint64_t col_blocks = ((uint64_t)req->height + (uint64_t)(bd - 1u)) / (uint64_t)bd;
    if (row_blocks == 0ull || col_blocks == 0ull || row_blocks > UINT64_MAX / (uint64_t)req->bpp) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }
    const uint64_t min_row_bytes = row_blocks * (uint64_t)req->bpp;
    const uint64_t row_stride = req->bytes_per_row ? req->bytes_per_row : min_row_bytes;
    const uint64_t prior_rows = col_blocks - 1ull;
    if (row_stride < min_row_bytes ||
        (prior_rows > 0ull && prior_rows > (UINT64_MAX - min_row_bytes) / row_stride)) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }
    const uint64_t tight_slice = prior_rows * row_stride + min_row_bytes;

    uint64_t slice_stride = tight_slice;
    uint64_t min_required = tight_slice;
    if (req->depth > 1u) {
        if (req->bytes_per_image > 0ull) {
            slice_stride = req->bytes_per_image;
        } else {
            if (col_blocks > UINT64_MAX / row_stride) {
                out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
                return out->status;
            }
            slice_stride = col_blocks * row_stride;
        }
        if (slice_stride < tight_slice) {
            out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
            return out->status;
        }
        const uint64_t prior_slices = (uint64_t)(req->depth - 1u);
        if (prior_slices > (UINT64_MAX - tight_slice) / slice_stride) {
            out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
            return out->status;
        }
        min_required = prior_slices * slice_stride + tight_slice;
    }

    if (req->buf_offset > req->buf_len || min_required > req->buf_len - req->buf_offset) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    uint64_t buf_va = 0ull;
    if (!gm_native_blit_va_range_valid(req->buf_gpu_va, req->buf_offset, min_required, &buf_va)) {
        out->status = GM_NATIVE_BLIT_ERR_BAD_VA;
        return out->status;
    }
    if (req->tex_gpu_va == 0ull || !gm_native_va_is_canonical_48(req->tex_gpu_va)) {
        out->status = GM_NATIVE_BLIT_ERR_BAD_VA;
        return out->status;
    }

    out->buf_start_va = buf_va;
    out->min_row_bytes = min_row_bytes;
    out->row_stride_bytes = row_stride;
    out->tight_slice_bytes = tight_slice;
    out->slice_stride_bytes = slice_stride;
    out->min_required_buf_bytes = min_required;
    out->dispatch_groups[0] = gm_native_blit_ceil_div_u64(row_blocks, GM_NATIVE_BLIT_TEX2D_WG_X);
    out->dispatch_groups[1] = gm_native_blit_ceil_div_u64(col_blocks, GM_NATIVE_BLIT_TEX2D_WG_Y);
    out->dispatch_groups[2] = req->depth;

    /* Check SDMA v7.0 COPY_TILED_SUB_WINDOW eligibility (2D SW_64KB_2D, aligned pitches). */
    const bool valid_bpe = (req->bpp == 1u || req->bpp == 2u || req->bpp == 4u ||
                            req->bpp == 8u || req->bpp == 16u);
    const uint64_t pitch_px = valid_bpe ? (row_stride / (uint64_t)req->bpp) : 0ull;
    const uint32_t pitch_align = (valid_bpe && req->bpp < 4u) ? (4u / req->bpp) : 1u;
    out->sdma_tiled_eligible =
        !req->tex_is_linear &&
        req->tex_swizzle_mode == GM_NATIVE_SDMA7_SW_64KB_2D &&
        bd == 1u && valid_bpe && !req->tex_has_dcc &&
        req->tex_depth == 1u && layers == 1u &&
        req->mip_level == 0u && req->array_slice == 0u && req->depth == 1u &&
        (req->tex_gpu_va & (GM_NATIVE_SDMA7_TILED_64K_ALIGN - 1ull)) == 0ull &&
        (buf_va & 3ull) == 0ull &&
        (row_stride % (uint64_t)req->bpp) == 0ull &&
        pitch_px > 0ull && pitch_px <= 65536ull &&
        (pitch_px % (uint64_t)pitch_align) == 0ull &&
        req->tex_width <= GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX &&
        req->tex_height <= GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX;

    out->status = GM_NATIVE_BLIT_OK;
    return out->status;
}

/* Normalize Metal's zero bytesPerRow/bytesPerImage defaults for buffer-texture
 * copies. The image stride includes the caller's row padding when present. */
static inline bool gm_native_blit_normalize_texture_pitches(
    uint64_t width, uint64_t height, uint64_t depth, uint64_t bpp, uint64_t block_dim,
    uint64_t *bytes_per_row, uint64_t *bytes_per_image) {
    if (!width || !height || !depth || !bpp) return false;
    const uint64_t bd = block_dim ? block_dim : 1ull;
    if (width > UINT64_MAX - (bd - 1ull)) return false;
    const uint64_t row_blocks = (width + bd - 1ull) / bd;
    if (!row_blocks || row_blocks > UINT64_MAX / bpp) return false;
    const uint64_t min_row = row_blocks * bpp;
    const uint64_t row = (bytes_per_row && *bytes_per_row) ? *bytes_per_row : min_row;
    if (row < min_row || (height > 1ull && height - 1ull > (UINT64_MAX - min_row) / row)) return false;
    const uint64_t tight = (height - 1ull) * row + min_row;
    const uint64_t image = (bytes_per_image && *bytes_per_image) ? *bytes_per_image : tight;
    if (image < tight || (depth > 1ull && depth - 1ull > (UINT64_MAX - tight) / image)) return false;
    if (bytes_per_row) *bytes_per_row = row;
    if (bytes_per_image) *bytes_per_image = image;
    return true;
}

static inline bool gm_native_icb_ranges_overlap(uint64_t source_index,
                                                uint64_t destination_index,
                                                uint64_t count) {
    return count != 0ull && destination_index < source_index + count &&
           source_index < destination_index + count;
}

static inline gm_native_blit_status_t gm_native_blit_emit_buf_tex(
    gm_native_compute_encoder_t *enc,
    const gm_native_blit_pipelines_t *pipes,
    const gm_native_blit_buf_tex_req_t *req,
    uint64_t param_gpu_va,
    gm_native_blit_params_t *out_param,
    gm_native_blit_buf_tex_plan_t *out_plan) {
    if (!enc || !pipes || !req)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;

    gm_native_blit_buf_tex_plan_t plan;
    gm_native_blit_status_t st = gm_native_blit_plan_buf_tex(req, &plan);
    if (out_plan)
        *out_plan = plan;
    if (st != GM_NATIVE_BLIT_OK)
        return st;

    const bool b2t = (req->dir == GM_NATIVE_BLIT_BUF_TO_TEX);
    const gm_native_bo_access_t accesses[2] = {
        {req->buf_bo_id ? req->buf_bo_id : req->buf_gpu_va,
         req->buf_offset, plan.min_required_buf_bytes,
         b2t ? GM_NATIVE_HAZARD_ACCESS_READ : GM_NATIVE_HAZARD_ACCESS_WRITE},
        {req->tex_bo_id ? req->tex_bo_id : req->tex_gpu_va,
         0ull, 0ull,
         b2t ? GM_NATIVE_HAZARD_ACCESS_WRITE : GM_NATIVE_HAZARD_ACCESS_READ},
    };
    const gm_native_hazard_op_t h_op = {accesses, 2u, false, false, false, false};

    if (out_param) {
        memset(out_param, 0, sizeof(*out_param));
        out_param->src_va = b2t ? plan.buf_start_va : req->tex_gpu_va;
        out_param->dst_va = b2t ? req->tex_gpu_va : plan.buf_start_va;
        out_param->byte_count = plan.min_required_buf_bytes;
        out_param->bpp_and_flags = (req->bpp & 0xFFu) |
                                   (((req->block_dim ? req->block_dim : 1u) & 0xFFu) << 8u);
        out_param->dst_origin[0] = req->origin_x;
        out_param->dst_origin[1] = req->origin_y;
        out_param->dst_origin[2] = req->origin_z;
        out_param->extent[0] = req->width;
        out_param->extent[1] = req->height;
        out_param->extent[2] = req->depth;
        out_param->row_stride_bytes = (uint32_t)plan.row_stride_bytes;
        out_param->slice_stride_bytes = (uint32_t)plan.slice_stride_bytes;
        out_param->slice_count = 1u;
    }

    const gm_native_blit_kernel_desc_t *k = b2t ? &pipes->buf_to_tex : &pipes->tex_to_buf;
    return gm_native_blit_emit_compute_step(enc, k, plan.dispatch_groups,
                                            param_gpu_va, req->tex_desc_va, &h_op);
}

/* ---- 4. Texture-to-Texture Copy Planner (2D/3D/Array) & Emitter ---- */

static inline gm_native_blit_status_t gm_native_blit_plan_tex_copy(
    const gm_native_blit_tex_copy_req_t *req,
    gm_native_blit_tex_copy_plan_t *out) {
    if (!out)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!req) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }
    if (req->dst_read_only) {
        out->status = GM_NATIVE_BLIT_ERR_READ_ONLY;
        return out->status;
    }
    if (req->width == 0u || req->height == 0u || req->depth == 0u ||
        req->src_width == 0u || req->src_height == 0u || req->src_depth == 0u ||
        req->dst_width == 0u || req->dst_height == 0u || req->dst_depth == 0u) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }
    if (req->src_gpu_va == 0ull || !gm_native_va_is_canonical_48(req->src_gpu_va) ||
        req->dst_gpu_va == 0ull || !gm_native_va_is_canonical_48(req->dst_gpu_va)) {
        out->status = GM_NATIVE_BLIT_ERR_BAD_VA;
        return out->status;
    }

    const uint32_t slices = req->slice_count ? req->slice_count : 1u;
    const uint32_t src_layers = req->src_array_layers ? req->src_array_layers : 1u;
    const uint32_t dst_layers = req->dst_array_layers ? req->dst_array_layers : 1u;
    if ((uint64_t)req->src_slice + (uint64_t)slices > (uint64_t)src_layers ||
        (uint64_t)req->dst_slice + (uint64_t)slices > (uint64_t)dst_layers) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }
    /* Metal forbids multi-slice copies on 3D textures simultaneously (depth > 1 && slices > 1). */
    if (req->depth > 1u && slices > 1u) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }

    const uint32_t smip_w = gm_native_blit_mip_dim(req->src_width, req->src_mip_level);
    const uint32_t smip_h = gm_native_blit_mip_dim(req->src_height, req->src_mip_level);
    const uint32_t smip_d = gm_native_blit_mip_dim(req->src_depth, req->src_mip_level);
    const uint32_t dmip_w = gm_native_blit_mip_dim(req->dst_width, req->dst_mip_level);
    const uint32_t dmip_h = gm_native_blit_mip_dim(req->dst_height, req->dst_mip_level);
    const uint32_t dmip_d = gm_native_blit_mip_dim(req->dst_depth, req->dst_mip_level);

    if ((uint64_t)req->src_origin_x + (uint64_t)req->width > (uint64_t)smip_w ||
        (uint64_t)req->src_origin_y + (uint64_t)req->height > (uint64_t)smip_h ||
        (uint64_t)req->src_origin_z + (uint64_t)req->depth > (uint64_t)smip_d ||
        (uint64_t)req->dst_origin_x + (uint64_t)req->width > (uint64_t)dmip_w ||
        (uint64_t)req->dst_origin_y + (uint64_t)req->height > (uint64_t)dmip_h ||
        (uint64_t)req->dst_origin_z + (uint64_t)req->depth > (uint64_t)dmip_d) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    const uint32_t bd = req->block_dim ? req->block_dim : 1u;
    const uint64_t row_blocks = ((uint64_t)req->width + (uint64_t)(bd - 1u)) / (uint64_t)bd;
    const uint64_t col_blocks = ((uint64_t)req->height + (uint64_t)(bd - 1u)) / (uint64_t)bd;
    const uint64_t total_z = (uint64_t)req->depth * (uint64_t)slices;
    if (total_z == 0ull || total_z > 0xFFFFFFFFull) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    out->total_z_slices = (uint32_t)total_z;
    out->dispatch_groups[0] = gm_native_blit_ceil_div_u64(row_blocks, GM_NATIVE_BLIT_TEX2D_WG_X);
    out->dispatch_groups[1] = gm_native_blit_ceil_div_u64(col_blocks, GM_NATIVE_BLIT_TEX2D_WG_Y);
    out->dispatch_groups[2] = (uint32_t)total_z;
    out->status = GM_NATIVE_BLIT_OK;
    return out->status;
}

static inline gm_native_blit_status_t gm_native_blit_emit_tex_copy(
    gm_native_compute_encoder_t *enc,
    const gm_native_blit_pipelines_t *pipes,
    const gm_native_blit_tex_copy_req_t *req,
    uint64_t param_gpu_va,
    gm_native_blit_params_t *out_param,
    gm_native_blit_tex_copy_plan_t *out_plan) {
    if (!enc || !pipes || !req)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;

    gm_native_blit_tex_copy_plan_t plan;
    gm_native_blit_status_t st = gm_native_blit_plan_tex_copy(req, &plan);
    if (out_plan)
        *out_plan = plan;
    if (st != GM_NATIVE_BLIT_OK)
        return st;

    const gm_native_bo_access_t accesses[2] = {
        {req->src_bo_id ? req->src_bo_id : req->src_gpu_va, 0ull, 0ull, GM_NATIVE_HAZARD_ACCESS_READ},
        {req->dst_bo_id ? req->dst_bo_id : req->dst_gpu_va, 0ull, 0ull, GM_NATIVE_HAZARD_ACCESS_WRITE},
    };
    const gm_native_hazard_op_t h_op = {accesses, 2u, false, false, false, false};

    if (out_param) {
        memset(out_param, 0, sizeof(*out_param));
        out_param->src_va = req->src_gpu_va;
        out_param->dst_va = req->dst_gpu_va;
        out_param->bpp_and_flags = (req->bpp & 0xFFu) |
                                   (((req->block_dim ? req->block_dim : 1u) & 0xFFu) << 8u);
        out_param->src_origin[0] = req->src_origin_x;
        out_param->src_origin[1] = req->src_origin_y;
        out_param->src_origin[2] = (req->depth > 1u) ? req->src_origin_z : req->src_slice;
        out_param->dst_origin[0] = req->dst_origin_x;
        out_param->dst_origin[1] = req->dst_origin_y;
        out_param->dst_origin[2] = (req->depth > 1u) ? req->dst_origin_z : req->dst_slice;
        out_param->extent[0] = req->width;
        out_param->extent[1] = req->height;
        out_param->extent[2] = plan.total_z_slices;
        out_param->slice_count = req->slice_count ? req->slice_count : 1u;
    }

    return gm_native_blit_emit_compute_step(enc, &pipes->tex_to_tex, plan.dispatch_groups,
                                            param_gpu_va, req->dst_desc_va, &h_op);
}

/* ---- 5. GFX12 SDMA v7.0 Direct Hardware Packet Builders ---- */

/* 5-dword GFX12 SDMA_OP_GCR_REQ (0x0001C181 GL2 WB+INV + L0/GLI INV). */
static inline uint32_t gm_native_sdma7_build_gcr_req(uint32_t out_pkt[GM_NATIVE_SDMA7_GCR_REQ_DWORDS]) {
    if (!out_pkt)
        return 0u;
    out_pkt[0] = GM_NATIVE_SDMA7_OP_GCR_REQ;
    out_pkt[1] = 0u;
    out_pkt[2] = (GM_NATIVE_SDMA7_GCR_CNTL & 0xFFFFu) << 16u;
    out_pkt[3] = (GM_NATIVE_SDMA7_GCR_CNTL >> 16u) & 0x7u;
    out_pkt[4] = 0u;
    return GM_NATIVE_SDMA7_GCR_REQ_DWORDS;
}

/* 7-dword GFX12 SDMA v7.0 COPY_LINEAR (matches Mesa ac_emit_sdma_copy_linear for SDMA_7_0). */
static inline bool gm_native_sdma7_build_copy_linear(uint32_t out_pkt[GM_NATIVE_SDMA7_COPY_LINEAR_DWORDS],
                                                     uint64_t src_va,
                                                     uint64_t dst_va,
                                                     uint64_t byte_count,
                                                     bool tmz) {
    if (!out_pkt || byte_count == 0ull || byte_count > GM_NATIVE_SDMA7_COPY_LINEAR_MAX_BYTES)
        return false;
    if (!gm_native_blit_va_range_valid(src_va, 0ull, byte_count, NULL) ||
        !gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL)) {
        return false;
    }
    if (gm_native_blit_va_ranges_overlap(src_va, byte_count, dst_va, byte_count))
        return false;

    /* On SDMA 7.0: CPV=0, non-temporal MALL policy (NT=1) on both src and dst. */
    out_pkt[0] = (GM_NATIVE_SDMA7_OP_COPY & 0xFFu) |
                 ((GM_NATIVE_SDMA7_SUBOP_COPY_LINEAR & 0xFFu) << 8u) |
                 (tmz ? (4u << 16u) : 0u);
    out_pkt[1] = (uint32_t)(byte_count - 1ull);
    out_pkt[2] = ((GM_NATIVE_SDMA7_MALL_POLICY_NT & 0x3u) << 20u) |
                 ((GM_NATIVE_SDMA7_MALL_POLICY_NT & 0x3u) << 28u);
    out_pkt[3] = (uint32_t)(src_va & 0xFFFFFFFFull);
    out_pkt[4] = (uint32_t)(src_va >> 32);
    out_pkt[5] = (uint32_t)(dst_va & 0xFFFFFFFFull);
    out_pkt[6] = (uint32_t)(dst_va >> 32);
    return true;
}

/* 5-dword GFX12 SDMA v7.0 CONSTANT_FILL (matches Mesa ac_emit_sdma_constant_fill for SDMA_7_0). */
static inline bool gm_native_sdma7_build_const_fill(uint32_t out_pkt[GM_NATIVE_SDMA7_CONST_FILL_DWORDS],
                                                    uint64_t dst_va,
                                                    uint64_t byte_count,
                                                    uint32_t u32_value) {
    if (!out_pkt || byte_count == 0ull || byte_count > GM_NATIVE_SDMA7_CONST_FILL_MAX_BYTES)
        return false;
    if (((dst_va | byte_count) & 3ull) != 0ull)
        return false;
    if (!gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL))
        return false;

    /* fill_size = 2 (dword fill); count is still programmed in (bytes - 1) on SDMA 4.0+. */
    out_pkt[0] = (GM_NATIVE_SDMA7_OP_CONST_FILL & 0xFFu) |
                 (2u << 30u) |
                 ((GM_NATIVE_SDMA7_MALL_POLICY_RT & 0x3u) << 26u);
    out_pkt[1] = (uint32_t)(dst_va & 0xFFFFFFFFull);
    out_pkt[2] = (uint32_t)(dst_va >> 32);
    out_pkt[3] = u32_value;
    out_pkt[4] = (uint32_t)(byte_count - 1ull);
    return true;
}

/* Plan an arbitrary byte buffer fill into 0..3B head + 4B-aligned CONST_FILL span + 0..3B tail. */
typedef struct gm_native_sdma7_const_fill_plan {
    bool     has_head;
    uint64_t head_va;
    uint64_t head_bytes;
    bool     has_aligned_fill;
    uint64_t aligned_va;
    uint64_t aligned_bytes;
    uint32_t u32_pattern;
    bool     has_tail;
    uint64_t tail_va;
    uint64_t tail_bytes;
} gm_native_sdma7_const_fill_plan_t;

static inline bool gm_native_sdma7_plan_buffer_fill(uint64_t dst_va,
                                                    uint64_t byte_count,
                                                    uint8_t u8_value,
                                                    gm_native_sdma7_const_fill_plan_t *out) {
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (byte_count == 0ull || !gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL))
        return false;

    out->u32_pattern = 0x01010101u * (uint32_t)u8_value;
    const uint64_t misalign = dst_va & 3ull;
    uint64_t cur_va = dst_va;
    uint64_t rem = byte_count;
    if (misalign != 0ull) {
        const uint64_t head = (4ull - misalign < rem) ? (4ull - misalign) : rem;
        out->has_head = true;
        out->head_va = cur_va;
        out->head_bytes = head;
        cur_va += head;
        rem -= head;
    }
    const uint64_t aligned = rem & ~3ull;
    if (aligned > 0ull) {
        out->has_aligned_fill = true;
        out->aligned_va = cur_va;
        out->aligned_bytes = aligned;
        cur_va += aligned;
        rem -= aligned;
    }
    if (rem > 0ull) {
        out->has_tail = true;
        out->tail_va = cur_va;
        out->tail_bytes = rem;
    }
    return true;
}

static inline uint64_t gm_native_sdma7_next_const_fill_chunk(uint64_t rem_bytes) {
    if (rem_bytes <= 3ull)
        return 0ull;
    const uint64_t aligned = rem_bytes & ~3ull;
    return (aligned > GM_NATIVE_SDMA7_CONST_FILL_MAX_BYTES)
               ? GM_NATIVE_SDMA7_CONST_FILL_MAX_BYTES
               : aligned;
}

/* ---- Built-In Compute Meta-Shader Buffer Copy/Fill Policy & ABI Helpers ---- */

#define GM_NATIVE_COMPUTE_BLIT_DEFAULT_MIN_BYTES (1024ull * 1024ull)
#define GM_NATIVE_COMPUTE_BLIT_FAST_MIN_BYTES    65536ull /* 64 KiB */
#define GM_NATIVE_COMPUTE_BLIT_BYTES_PER_WG      1024ull /* 64 lanes * 16B/lane */

static inline bool gm_native_compute_blit_disabled_env_val(const char *env_enable) {
    if (!env_enable || env_enable[0] == '\0')
        return false;
    return strcmp(env_enable, "0") == 0 || strcmp(env_enable, "false") == 0 ||
           strcmp(env_enable, "FALSE") == 0 || strcmp(env_enable, "off") == 0 ||
           strcmp(env_enable, "OFF") == 0 || strcmp(env_enable, "no") == 0 ||
           strcmp(env_enable, "NO") == 0;
}

static inline bool gm_native_compute_blit_disabled_env(void) {
    return gm_native_compute_blit_disabled_env_val(getenv("GARNET_NATIVE_COMPUTE_BLIT"));
}

static inline bool gm_native_compute_blit_preferred(uint64_t byte_count, bool disable_env) {
    return !disable_env && byte_count >= GM_NATIVE_COMPUTE_BLIT_FAST_MIN_BYTES;
}

static inline bool gm_native_blit_copy_self_overlaps(uint64_t src_va,
                                                     uint64_t dst_va,
                                                     uint64_t byte_count) {
    return gm_native_blit_va_ranges_overlap(src_va, byte_count, dst_va, byte_count);
}

typedef struct gm_native_blit_op_span {
    uint64_t src_va;     /* 0 for fill */
    uint64_t dst_va;
    uint64_t byte_count;
    bool     is_copy;    /* true => reads [src_va, src_va+byte_count) */
} gm_native_blit_op_span_t;

static inline bool gm_native_blit_ops_conflict(const gm_native_blit_op_span_t *a,
                                               const gm_native_blit_op_span_t *b) {
    if (!a || !b || a->byte_count == 0ull || b->byte_count == 0ull)
        return false;
    if (gm_native_blit_va_ranges_overlap(a->dst_va, a->byte_count, b->dst_va, b->byte_count))
        return true;
    if (b->is_copy &&
        gm_native_blit_va_ranges_overlap(a->dst_va, a->byte_count, b->src_va, b->byte_count))
        return true;
    if (a->is_copy &&
        gm_native_blit_va_ranges_overlap(b->dst_va, b->byte_count, a->src_va, a->byte_count))
        return true;
    return false;
}

/* Partition an ordered sequence of blit ops into concurrent execution groups.
 * out_barrier_before[i] is true iff ops[i] conflicts with any op in the active
 * concurrent group [group_start..i-1], starting a new group at i.
 * Returns the number of concurrent groups (0 if count == 0 or invalid args). */
static inline size_t gm_native_blit_plan_parallel_barriers(
    const gm_native_blit_op_span_t *ops,
    size_t count,
    bool *out_barrier_before) {
    if (count == 0u || !ops || !out_barrier_before)
        return 0u;
    size_t group_start = 0u;
    size_t group_count = 1u;
    out_barrier_before[0] = false;
    for (size_t i = 1u; i < count; ++i) {
        bool conflict = false;
        for (size_t j = group_start; j < i; ++j) {
            if (gm_native_blit_ops_conflict(&ops[j], &ops[i])) {
                conflict = true;
                break;
            }
        }
        if (conflict) {
            out_barrier_before[i] = true;
            group_start = i;
            ++group_count;
        } else {
            out_barrier_before[i] = false;
        }
    }
    return group_count;
}

typedef struct gm_native_compute_blit_config {
    bool     enabled;
    uint64_t min_bytes;
    bool     sdma_supports_timeline_dag;
} gm_native_compute_blit_config_t;

static inline gm_native_compute_blit_config_t gm_native_compute_blit_config_from_env(
    const char *env_enable,
    const char *env_min_bytes) {
    gm_native_compute_blit_config_t cfg;
    cfg.enabled = true;
    cfg.min_bytes = GM_NATIVE_COMPUTE_BLIT_DEFAULT_MIN_BYTES;
    cfg.sdma_supports_timeline_dag = false;
    if (env_enable && env_enable[0] != '\0') {
        if (strcmp(env_enable, "0") == 0 || strcmp(env_enable, "false") == 0 ||
            strcmp(env_enable, "FALSE") == 0 || strcmp(env_enable, "off") == 0 ||
            strcmp(env_enable, "OFF") == 0 || strcmp(env_enable, "no") == 0 ||
            strcmp(env_enable, "NO") == 0) {
            cfg.enabled = false;
        }
    }
    if (env_min_bytes && env_min_bytes[0] != '\0') {
        char *endp = NULL;
        unsigned long long v = strtoull(env_min_bytes, &endp, 0);
        if (endp && endp != env_min_bytes && *endp == '\0') {
            cfg.min_bytes = (uint64_t)v;
        }
    }
    return cfg;
}

static inline uint32_t gm_native_compute_blit_groups_x(uint64_t byte_count) {
    if (byte_count == 0ull)
        return 0u;
    const uint64_t groups =
        (byte_count / GM_NATIVE_COMPUTE_BLIT_BYTES_PER_WG) +
        (((byte_count % GM_NATIVE_COMPUTE_BLIT_BYTES_PER_WG) != 0ull) ? 1ull : 0ull);
    if (groups == 0ull || groups > (uint64_t)UINT32_MAX)
        return 0u;
    return (uint32_t)groups;
}

static inline bool gm_native_blit_ranges_overlap(uint64_t a_va,
                                                 uint64_t b_va,
                                                 uint64_t byte_count) {
    if (byte_count == 0ull)
        return false;
    if (a_va > UINT64_MAX - byte_count || b_va > UINT64_MAX - byte_count)
        return true;
    return (a_va < b_va + byte_count) && (b_va < a_va + byte_count);
}

static inline bool gm_native_blit_use_compute_copy(
    const gm_native_compute_blit_config_t *cfg,
    uint64_t src_va,
    uint64_t dst_va,
    uint64_t byte_count) {
    if (!cfg || !cfg->enabled || byte_count == 0ull)
        return false;
    if (!gm_native_blit_va_range_valid(src_va, 0ull, byte_count, NULL) ||
        !gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL))
        return false;
    if (gm_native_blit_ranges_overlap(src_va, dst_va, byte_count))
        return false;
    if (gm_native_compute_blit_groups_x(byte_count) == 0u)
        return false;
    /* Stay inline on Compute UMQ below the threshold, and for every size when the
     * kext lacks SDMA timeline DAG support (avoids cross-engine CPU stalls). */
    return !cfg->sdma_supports_timeline_dag || byte_count < cfg->min_bytes;
}

/* Managed dual-copy uploads/readbacks up to 2 MiB (covering 1 MiB compute+readback
 * workloads) stay inline in the adjacent Compute IB when compute blits are enabled
 * at default threshold, avoiding a split IB and an unused queue timeline signal that
 * forces the preceding Compute batch off Same-VMID UMQ onto kernel SUBMIT_TIMELINE. */
#define GM_NATIVE_MANAGED_INLINE_COMPUTE_COPY_MAX_BYTES (2ull * 1024ull * 1024ull)

static inline bool gm_native_blit_use_compute_copy_managed(
    const gm_native_compute_blit_config_t *cfg,
    uint64_t src_va,
    uint64_t dst_va,
    uint64_t byte_count,
    bool is_managed_copy) {
    if (gm_native_blit_use_compute_copy(cfg, src_va, dst_va, byte_count))
        return true;
    if (!is_managed_copy || !cfg || !cfg->enabled ||
        cfg->min_bytes < GM_NATIVE_COMPUTE_BLIT_DEFAULT_MIN_BYTES ||
        byte_count == 0ull || byte_count > GM_NATIVE_MANAGED_INLINE_COMPUTE_COPY_MAX_BYTES)
        return false;
    if (!gm_native_blit_va_range_valid(src_va, 0ull, byte_count, NULL) ||
        !gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL))
        return false;
    if (gm_native_blit_ranges_overlap(src_va, dst_va, byte_count))
        return false;
    return gm_native_compute_blit_groups_x(byte_count) != 0u;
}

static inline bool gm_native_blit_use_compute_fill(
    const gm_native_compute_blit_config_t *cfg,
    uint64_t dst_va,
    uint64_t byte_count) {
    if (!cfg || !cfg->enabled || byte_count == 0ull)
        return false;
    if (!gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL))
        return false;
    if (gm_native_compute_blit_groups_x(byte_count) == 0u)
        return false;
    return !cfg->sdma_supports_timeline_dag || byte_count < cfg->min_bytes;
}

static inline bool gm_native_blit_copy_compute_eligible(uint64_t src_va,
                                                      uint64_t dst_va,
                                                      uint64_t byte_count,
                                                      bool disable_env) {
    if (!gm_native_compute_blit_preferred(byte_count, disable_env))
        return false;
    if (!gm_native_blit_va_range_valid(src_va, 0ull, byte_count, NULL) ||
        !gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL))
        return false;
    if (gm_native_blit_copy_self_overlaps(src_va, dst_va, byte_count))
        return false;
    return gm_native_compute_blit_groups_x(byte_count) != 0u;
}

static inline bool gm_native_blit_fill_compute_eligible(uint64_t dst_va,
                                                      uint64_t byte_count,
                                                      bool disable_env) {
    if (!gm_native_compute_blit_preferred(byte_count, disable_env))
        return false;
    if (!gm_native_blit_va_range_valid(dst_va, 0ull, byte_count, NULL))
        return false;
    return gm_native_compute_blit_groups_x(byte_count) != 0u;
}

/* Pack user SGPRs for gm_meta_compile_buffer_copy (6 SGPRs):
 *   s[0:1] = src_va, s[2:3] = dst_va, s[4:5] = byte_count. */
static inline void gm_native_compute_blit_pack_copy_sgprs(uint64_t src_va,
                                                          uint64_t dst_va,
                                                          uint64_t byte_count,
                                                          uint32_t out_sgprs[6]) {
    out_sgprs[0] = (uint32_t)(src_va & 0xFFFFFFFFull);
    out_sgprs[1] = (uint32_t)(src_va >> 32);
    out_sgprs[2] = (uint32_t)(dst_va & 0xFFFFFFFFull);
    out_sgprs[3] = (uint32_t)(dst_va >> 32);
    out_sgprs[4] = (uint32_t)(byte_count & 0xFFFFFFFFull);
    out_sgprs[5] = (uint32_t)(byte_count >> 32);
}

/* True when an SDMA submit errno indicates ring/slot exhaustion or unsupported
 * SDMA submission so callers should seamlessly fall back to Compute blit kernels.
 * Covers both macOS (ENOMEM=12, ENOSPC=28, ENOTSUP=45, EOPNOTSUPP=102) and Linux
 * (EOPNOTSUPP=95) regardless of sign. */
static inline bool gm_native_sdma_errno_should_fallback_compute(int err) {
    if (err == 0)
        return false;
    const int ae = (err < 0) ? -err : err;
    return ae == 12 || ae == 28 || ae == 45 || ae == 95 || ae == 102;
}

/* Pack user SGPRs for gm_meta_compile_buffer_fill (5 SGPRs) with an arbitrary
 * 32-bit pattern word: s[0:1] = dst_va, s[2:3] = byte_count, s[4] = u32_value. */
static inline void gm_native_compute_blit_pack_fill_u32_sgprs(uint64_t dst_va,
                                                              uint64_t byte_count,
                                                              uint32_t u32_value,
                                                              uint32_t out_sgprs[5]) {
    out_sgprs[0] = (uint32_t)(dst_va & 0xFFFFFFFFull);
    out_sgprs[1] = (uint32_t)(dst_va >> 32);
    out_sgprs[2] = (uint32_t)(byte_count & 0xFFFFFFFFull);
    out_sgprs[3] = (uint32_t)(byte_count >> 32);
    out_sgprs[4] = u32_value;
}

/* Pack user SGPRs for gm_meta_compile_buffer_fill (5 SGPRs):
 *   s[0:1] = dst_va, s[2:3] = byte_count, s[4] = u8_value * 0x01010101u. */
static inline void gm_native_compute_blit_pack_fill_sgprs(uint64_t dst_va,
                                                          uint64_t byte_count,
                                                          uint8_t u8_value,
                                                          uint32_t out_sgprs[5]) {
    gm_native_compute_blit_pack_fill_u32_sgprs(dst_va, byte_count,
                                               0x01010101u * (uint32_t)u8_value, out_sgprs);
}

/* ---- SDMA v7.0 Batched Fill Submission Planner (preserves exact program order) ---- */
typedef struct gm_native_sdma7_fill_req {
    uint64_t dst_va;
    uint64_t byte_count;
    uint8_t  u8_value;
} gm_native_sdma7_fill_req_t;

typedef enum gm_native_sdma7_fill_action_kind {
    GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED = 0,
    GM_NATIVE_SDMA7_FILL_ACTION_EDGE_COPY     = 1,
} gm_native_sdma7_fill_action_kind_t;

typedef struct gm_native_sdma7_fill_action {
    gm_native_sdma7_fill_action_kind_t kind;
    uint32_t aligned_op_count; /* For FLUSH_ALIGNED: number of CONST_FILL ops in this submit */
    uint32_t req_index;        /* For EDGE_COPY: originating request index */
    bool     has_head;
    bool     has_tail;
} gm_native_sdma7_fill_action_t;

static inline bool gm_native_sdma7_plan_batched_fills(
    const gm_native_sdma7_fill_req_t *reqs,
    size_t req_count,
    size_t max_ops_per_batch,
    gm_native_sdma7_fill_action_t *out_actions,
    size_t max_actions,
    size_t *out_action_count) {
    if (!out_action_count || max_ops_per_batch == 0u || (req_count > 0u && !reqs))
        return false;
    *out_action_count = 0u;
    size_t pending_aligned = 0u;

    for (size_t i = 0u; i < req_count; ++i) {
        gm_native_sdma7_const_fill_plan_t fp;
        if (!gm_native_sdma7_plan_buffer_fill(reqs[i].dst_va, reqs[i].byte_count,
                                             reqs[i].u8_value, &fp)) {
            return false;
        }
        if (fp.has_head && pending_aligned > 0u) {
            if (*out_action_count >= max_actions) return false;
            gm_native_sdma7_fill_action_t a;
            memset(&a, 0, sizeof(a));
            a.kind = GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED;
            a.aligned_op_count = (uint32_t)pending_aligned;
            out_actions[(*out_action_count)++] = a;
            pending_aligned = 0u;
        }
        if (fp.has_aligned_fill) {
            uint64_t rem = fp.aligned_bytes;
            while (rem > 0ull) {
                const uint64_t chunk = gm_native_sdma7_next_const_fill_chunk(rem);
                if (chunk == 0ull) break;
                rem -= chunk;
                ++pending_aligned;
                if (pending_aligned >= max_ops_per_batch) {
                    if (*out_action_count >= max_actions) return false;
                    gm_native_sdma7_fill_action_t a;
                    memset(&a, 0, sizeof(a));
                    a.kind = GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED;
                    a.aligned_op_count = (uint32_t)pending_aligned;
                    out_actions[(*out_action_count)++] = a;
                    pending_aligned = 0u;
                }
            }
        }
        if (fp.has_head || fp.has_tail) {
            if (pending_aligned > 0u) {
                if (*out_action_count >= max_actions) return false;
                gm_native_sdma7_fill_action_t a;
                memset(&a, 0, sizeof(a));
                a.kind = GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED;
                a.aligned_op_count = (uint32_t)pending_aligned;
                out_actions[(*out_action_count)++] = a;
                pending_aligned = 0u;
            }
            if (*out_action_count >= max_actions) return false;
            gm_native_sdma7_fill_action_t e;
            memset(&e, 0, sizeof(e));
            e.kind = GM_NATIVE_SDMA7_FILL_ACTION_EDGE_COPY;
            e.req_index = (uint32_t)i;
            e.has_head = fp.has_head;
            e.has_tail = fp.has_tail;
            out_actions[(*out_action_count)++] = e;
        }
    }
    if (pending_aligned > 0u) {
        if (*out_action_count >= max_actions) return false;
        gm_native_sdma7_fill_action_t a;
        memset(&a, 0, sizeof(a));
        a.kind = GM_NATIVE_SDMA7_FILL_ACTION_FLUSH_ALIGNED;
        a.aligned_op_count = (uint32_t)pending_aligned;
        out_actions[(*out_action_count)++] = a;
    }
    return true;
}

/* ---- SDMA v7.0 COPY_LINEAR_SUB_WINDOW descriptor (13 DW, pitch_shift=16 per Mesa) ---- */
typedef struct gm_native_sdma7_linear_sw_op {
    uint64_t src_va;
    uint64_t dst_va;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_z;
    uint32_t src_pitch_px;
    uint32_t src_slice_pitch_px;
    uint32_t dst_x;
    uint32_t dst_y;
    uint32_t dst_z;
    uint32_t dst_pitch_px;
    uint32_t dst_slice_pitch_px;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint8_t  bpe; /* 1, 2, 4, 8, or 16 */
} gm_native_sdma7_linear_sw_op_t;

static inline bool gm_native_sdma7_build_linear_sub_window(
    const gm_native_sdma7_linear_sw_op_t *op,
    uint32_t out_pkt[GM_NATIVE_SDMA7_LINEAR_SW_DWORDS]) {
    if (!op || !out_pkt)
        return false;
    uint32_t el_log2 = 0u;
    switch (op->bpe) {
        case 1u:  el_log2 = 0u; break;
        case 2u:  el_log2 = 1u; break;
        case 4u:  el_log2 = 2u; break;
        case 8u:  el_log2 = 3u; break;
        case 16u: el_log2 = 4u; break;
        default:  return false;
    }
    if (op->src_va == 0ull || op->dst_va == 0ull ||
        !gm_native_va_is_canonical_48(op->src_va) ||
        !gm_native_va_is_canonical_48(op->dst_va)) {
        return false;
    }
    if (((op->src_va | op->dst_va) & 3ull) != 0ull)
        return false;
    const uint64_t src_pitch_bytes = (uint64_t)op->src_pitch_px * (uint64_t)op->bpe;
    const uint64_t dst_pitch_bytes = (uint64_t)op->dst_pitch_px * (uint64_t)op->bpe;
    if (((src_pitch_bytes | dst_pitch_bytes) & 3ull) != 0ull)
        return false;
    if (op->width == 0u || op->height == 0u || op->depth == 0u ||
        op->width > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX ||
        op->height > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX ||
        op->depth > 8192u) {
        return false;
    }
    if (op->src_pitch_px == 0u || op->src_pitch_px > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX ||
        op->dst_pitch_px == 0u || op->dst_pitch_px > GM_NATIVE_SDMA7_LINEAR_MAX_EXTENT_PX) {
        return false;
    }
    if (op->src_x >= op->src_pitch_px || op->width > op->src_pitch_px - op->src_x ||
        op->dst_x >= op->dst_pitch_px || op->width > op->dst_pitch_px - op->dst_x) {
        return false;
    }
    if (op->src_y > 0xFFFFu || op->dst_y > 0xFFFFu ||
        op->src_z > 0xFFFFu || op->dst_z > 0xFFFFu) {
        return false;
    }
    const uint64_t min_src_slice = (uint64_t)op->src_pitch_px *
                                   ((uint64_t)op->src_y + (uint64_t)op->height);
    const uint64_t min_dst_slice = (uint64_t)op->dst_pitch_px *
                                   ((uint64_t)op->dst_y + (uint64_t)op->height);
    if (op->src_slice_pitch_px == 0u || op->src_slice_pitch_px > (1u << 28u) ||
        (uint64_t)op->src_slice_pitch_px < min_src_slice ||
        op->dst_slice_pitch_px == 0u || op->dst_slice_pitch_px > (1u << 28u) ||
        (uint64_t)op->dst_slice_pitch_px < min_dst_slice) {
        return false;
    }

    /* Fail closed on overlapping source/destination regions (undefined SDMA HW direction). */
    const uint64_t src_span_bytes =
        ((uint64_t)op->src_slice_pitch_px * (uint64_t)(op->src_z + op->depth)) * (uint64_t)op->bpe;
    const uint64_t dst_span_bytes =
        ((uint64_t)op->dst_slice_pitch_px * (uint64_t)(op->dst_z + op->depth)) * (uint64_t)op->bpe;
    if (!gm_native_blit_va_range_valid(op->src_va, 0ull, src_span_bytes, NULL) ||
        !gm_native_blit_va_range_valid(op->dst_va, 0ull, dst_span_bytes, NULL)) {
        return false;
    }
    if (op->src_va == op->dst_va && op->src_z == op->dst_z && op->depth == 1u &&
        op->src_pitch_px == op->dst_pitch_px) {
        const bool disjoint_x = (op->src_x + op->width <= op->dst_x) ||
                                (op->dst_x + op->width <= op->src_x);
        const bool disjoint_y = (op->src_y + op->height <= op->dst_y) ||
                                (op->dst_y + op->height <= op->src_y);
        if (!disjoint_x && !disjoint_y) {
            return false;
        }
    } else {
        const uint64_t src_off_bytes =
            ((uint64_t)op->src_z * (uint64_t)op->src_slice_pitch_px +
             (uint64_t)op->src_y * (uint64_t)op->src_pitch_px +
             (uint64_t)op->src_x) * (uint64_t)op->bpe;
        const uint64_t dst_off_bytes =
            ((uint64_t)op->dst_z * (uint64_t)op->dst_slice_pitch_px +
             (uint64_t)op->dst_y * (uint64_t)op->dst_pitch_px +
             (uint64_t)op->dst_x) * (uint64_t)op->bpe;
        const uint64_t s_lo = op->src_va + src_off_bytes;
        const uint64_t s_hi = op->src_va + src_span_bytes;
        const uint64_t d_lo = op->dst_va + dst_off_bytes;
        const uint64_t d_hi = op->dst_va + dst_span_bytes;
        if (s_lo < d_hi && d_lo < s_hi) {
            return false;
        }
    }

    /* Matches Mesa ac_emit_sdma_copy_linear_sub_window for SDMA_7_0 (pitch_shift=16, CPV=0, MALL=NT). */
    const uint32_t mp = GM_NATIVE_SDMA7_MALL_POLICY_NT;
    out_pkt[0]  = (GM_NATIVE_SDMA7_OP_COPY & 0xFFu) |
                  ((GM_NATIVE_SDMA7_SUBOP_COPY_LINEAR_SUB_WIN & 0xFFu) << 8) |
                  (el_log2 << 29u);
    out_pkt[1]  = (uint32_t)(op->src_va & 0xFFFFFFFFull);
    out_pkt[2]  = (uint32_t)(op->src_va >> 32);
    out_pkt[3]  = (op->src_x & 0xFFFFu) | ((op->src_y & 0xFFFFu) << 16);
    out_pkt[4]  = (op->src_z & 0xFFFFu) | (((op->src_pitch_px - 1u) & 0xFFFFu) << 16);
    out_pkt[5]  = op->src_slice_pitch_px - 1u;
    out_pkt[6]  = (uint32_t)(op->dst_va & 0xFFFFFFFFull);
    out_pkt[7]  = (uint32_t)(op->dst_va >> 32);
    out_pkt[8]  = (op->dst_x & 0xFFFFu) | ((op->dst_y & 0xFFFFu) << 16);
    out_pkt[9]  = (op->dst_z & 0xFFFFu) | (((op->dst_pitch_px - 1u) & 0xFFFFu) << 16);
    out_pkt[10] = op->dst_slice_pitch_px - 1u;
    out_pkt[11] = ((op->width - 1u) & 0xFFFFu) | (((op->height - 1u) & 0xFFFFu) << 16);
    out_pkt[12] = ((op->depth - 1u) & 0x1FFFu) | (mp << 20u) | (mp << 28u);
    return true;
}

/* 14-dword (uncompressed) or 15-dword (Inline DCC) GFX12 SDMA v7.0 COPY_TILED_SUB_WINDOW. */
static inline bool gm_native_sdma7_build_tiled_sub_window(
    const gm_native_sdma7_tiled_sw_op_t *op,
    uint32_t out_pkt[GM_NATIVE_SDMA7_TILED_SW_DCC_DWORDS],
    uint32_t *out_dwords) {
    if (!op || !out_pkt || !out_dwords)
        return false;
    *out_dwords = 0u;
    if (op->swizzle_mode != GM_NATIVE_SDMA7_SW_64KB_2D)
        return false;

    uint32_t el_log2 = 0u;
    switch (op->bpe) {
        case 1u:  el_log2 = 0u; break;
        case 2u:  el_log2 = 1u; break;
        case 4u:  el_log2 = 2u; break;
        case 8u:  el_log2 = 3u; break;
        case 16u: el_log2 = 4u; break;
        default:  return false;
    }

    if (op->tiled_va == 0ull || op->linear_va == 0ull ||
        !gm_native_va_is_canonical_48(op->tiled_va) ||
        !gm_native_va_is_canonical_48(op->linear_va)) {
        return false;
    }
    if ((op->tiled_va & (GM_NATIVE_SDMA7_TILED_64K_ALIGN - 1ull)) != 0ull)
        return false;
    if ((op->linear_va & 3ull) != 0ull)
        return false;

    if (op->tiled_width == 0u || op->tiled_height == 0u ||
        op->tiled_width > GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX ||
        op->tiled_height > GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX ||
        op->copy_width == 0u || op->copy_height == 0u ||
        op->copy_width > GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX ||
        op->copy_height > GM_NATIVE_SDMA7_TILED_MAX_EXTENT_PX) {
        return false;
    }
    if (op->tiled_x >= op->tiled_width || op->tiled_y >= op->tiled_height ||
        op->copy_width > op->tiled_width - op->tiled_x ||
        op->copy_height > op->tiled_height - op->tiled_y) {
        return false;
    }

    const uint32_t pitch_align = (op->bpe < 4u) ? (4u / op->bpe) : 1u;
    if (op->linear_pitch_px == 0u || op->linear_pitch_px > 65536u ||
        (op->linear_pitch_px % pitch_align) != 0u) {
        return false;
    }
    if (op->linear_x >= op->linear_pitch_px ||
        op->copy_width > op->linear_pitch_px - op->linear_x) {
        return false;
    }
    const uint64_t min_slice_px = (uint64_t)op->linear_pitch_px *
                                  (uint64_t)(op->linear_y + op->copy_height);
    if (op->linear_slice_pitch_px == 0u || op->linear_slice_pitch_px > (1u << 28u) ||
        (uint64_t)op->linear_slice_pitch_px < min_slice_px) {
        return false;
    }

    uint32_t dcc_meta = 0u;
    if (op->dcc) {
        if (op->detile) {
            dcc_meta = (GM_NATIVE_SDMA7_DCC_READ_CM_DECOMPRESS << GM_NATIVE_SDMA7_DCC_READ_CM_SHIFT);
        } else {
            if (op->dcc_max_compressed_block != GM_NATIVE_SDMA7_DCC_MAX_BLOCK_128B &&
                op->dcc_max_compressed_block != GM_NATIVE_SDMA7_DCC_MAX_BLOCK_256B) {
                return false;
            }
            if (op->dcc_data_format != 0u) {
                if (op->dcc_data_format > GM_NATIVE_SDMA7_DCC_DATA_FMT_MASK ||
                    op->dcc_number_type > 7u) {
                    return false;
                }
                dcc_meta = ((uint32_t)op->dcc_data_format & GM_NATIVE_SDMA7_DCC_DATA_FMT_MASK) |
                           (((uint32_t)op->dcc_number_type & 0x7u) << GM_NATIVE_SDMA7_DCC_NUM_TYPE_SHIFT) |
                           (GM_NATIVE_SDMA7_DCC_WRITE_CM_COMPRESS << GM_NATIVE_SDMA7_DCC_WRITE_CM_SHIFT) |
                           (((uint32_t)op->dcc_max_compressed_block & 0x3u) << GM_NATIVE_SDMA7_DCC_MAX_COM_SHIFT) |
                           (1u << GM_NATIVE_SDMA7_DCC_MAX_UCOM_SHIFT);
            } else {
                dcc_meta = (GM_NATIVE_SDMA7_DCC_WRITE_CM_UNCOMPRESSED << GM_NATIVE_SDMA7_DCC_WRITE_CM_SHIFT) |
                           (((uint32_t)op->dcc_max_compressed_block & 0x3u) << GM_NATIVE_SDMA7_DCC_MAX_COM_SHIFT) |
                           (1u << GM_NATIVE_SDMA7_DCC_MAX_UCOM_SHIFT);
            }
        }
    }

    out_pkt[0] = (GM_NATIVE_SDMA7_OP_COPY & 0xFFu) |
                 ((GM_NATIVE_SDMA7_SUBOP_COPY_TILED_SUB_WIN & 0xFFu) << 8u) |
                 (op->dcc ? (1u << 19u) : 0u) |
                 (op->detile ? (1u << 31u) : 0u);
    out_pkt[1] = (uint32_t)(op->tiled_va & 0xFFFFFFFFull);
    out_pkt[2] = (uint32_t)(op->tiled_va >> 32);
    out_pkt[3] = (op->tiled_x & 0x3FFFu) | ((op->tiled_y & 0x3FFFu) << 16u);
    out_pkt[4] = ((op->tiled_width - 1u) & 0x3FFFu) << 16u;
    out_pkt[5] = (op->tiled_height - 1u) & 0x3FFFu;
    out_pkt[6] = (el_log2 & 0x7u) | (((uint32_t)op->swizzle_mode & 0x1Fu) << 3u);
    out_pkt[7] = (uint32_t)(op->linear_va & 0xFFFFFFFFull);
    out_pkt[8] = (uint32_t)(op->linear_va >> 32);
    out_pkt[9] = (op->linear_x & 0x3FFFu) | ((op->linear_y & 0x3FFFu) << 16u);
    out_pkt[10] = ((op->linear_pitch_px - 1u) & 0xFFFFu) << 16u;
    out_pkt[11] = (op->linear_slice_pitch_px - 1u) & 0x0FFFFFFFu;
    out_pkt[12] = ((op->copy_width - 1u) & 0x3FFFu) | (((op->copy_height - 1u) & 0x3FFFu) << 16u);
    out_pkt[13] = ((GM_NATIVE_SDMA7_MALL_POLICY_NT & 0x3u) << 20u) |
                  ((GM_NATIVE_SDMA7_MALL_POLICY_NT & 0x3u) << 28u);
    if (op->dcc) {
        out_pkt[14] = dcc_meta;
        *out_dwords = GM_NATIVE_SDMA7_TILED_SW_DCC_DWORDS;
    } else {
        *out_dwords = GM_NATIVE_SDMA7_TILED_SW_DWORDS;
    }
    return true;
}

/* ---- 6. Multi-SKU SDMA Engine Count Helper ---- */

#define GM_NATIVE_SDMA_MAX_INSTANCES               2u
#define GM_NATIVE_SDMA_ENGINE_0                    0u
#define GM_NATIVE_SDMA_ENGINE_1                    1u

/* Fallback only when discovery supplies no engine count. GC 12.0.0 can
 * expose SDMA1, but the GC version alone cannot establish its presence. */
static inline uint32_t gm_native_sdma_instance_count_for_gc(uint32_t gc_version) {
    if (gc_version == GM_NATIVE_GC_12_0_1_NAVI48)
        return 2u;
    return 1u;
}

/* ---- 7. 4B Pitched Compute-Shader Copy (`buf_copy_plane4`) Shared ABI ---- */

#define GM_NATIVE_BUF_COPY_PLANE4_ABI_VERSION      1u
#define GM_NATIVE_BLIT_PLANE4_ELEM_BYTES           4u
#define GM_NATIVE_BLIT_PLANE4_WG_X                 64u
#define GM_NATIVE_BLIT_PLANE4_WG_Y                 1u
#define GM_NATIVE_BLIT_PLANE4_WG_Z                 1u

#define GM_NATIVE_PLANE4_FLAG_TEMPORAL_NT          (1u << 0)
#define GM_NATIVE_PLANE4_FLAG_NON_OVERLAP_VERIFIED (1u << 1)
#define GM_NATIVE_PLANE4_FLAG_HAS_3D_SLICES        (1u << 2)

/*
 * 64-byte push-constant ABI shared with NativeMetal-AMD `gm_nir_meta_blit`
 * `buf_copy_plane4` meta-compute kernel.
 *
 * Each invocation copies one 4-byte dword at (x_dw, y_row, z_slice):
 *   src_dw = z_slice * src_slice_pitch_dwords + y_row * src_row_pitch_dwords + x_dw
 *   dst_dw = z_slice * dst_slice_pitch_dwords + y_row * dst_row_pitch_dwords + x_dw
 */
typedef struct gm_native_buf_copy_plane4_push {
    uint64_t src_va;                 /* offset  0: 4B-aligned canonical 48-bit source VA */
    uint64_t dst_va;                 /* offset  8: 4B-aligned canonical 48-bit dest VA */
    uint32_t row_dwords;             /* offset 16: width per row in 4B words (>= 1) */
    uint32_t row_count;              /* offset 20: rows per slice (>= 1) */
    uint32_t src_row_pitch_dwords;   /* offset 24: source row stride in 4B words (>= row_dwords) */
    uint32_t dst_row_pitch_dwords;   /* offset 28: dest row stride in 4B words (>= row_dwords) */
    uint32_t src_slice_pitch_dwords; /* offset 32: source slice stride in 4B words */
    uint32_t dst_slice_pitch_dwords; /* offset 36: dest slice stride in 4B words */
    uint32_t slice_count;            /* offset 40: number of slices (>= 1) */
    uint32_t flags;                  /* offset 44: GM_NATIVE_PLANE4_FLAG_* */
    uint32_t reserved[4];            /* offset 48: ABI zero-padding for Track 4 extensions */
} gm_native_buf_copy_plane4_push_t;

#ifdef __cplusplus
static_assert(sizeof(gm_native_buf_copy_plane4_push_t) == 64u,
              "gm_native_buf_copy_plane4_push_t must remain exactly 64 bytes");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, src_va) == 0u, "src_va offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, dst_va) == 8u, "dst_va offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, row_dwords) == 16u, "row_dwords offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, row_count) == 20u, "row_count offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, src_row_pitch_dwords) == 24u, "src_row_pitch_dwords offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, dst_row_pitch_dwords) == 28u, "dst_row_pitch_dwords offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, src_slice_pitch_dwords) == 32u, "src_slice_pitch_dwords offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, dst_slice_pitch_dwords) == 36u, "dst_slice_pitch_dwords offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, slice_count) == 40u, "slice_count offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, flags) == 44u, "flags offset");
static_assert(offsetof(gm_native_buf_copy_plane4_push_t, reserved) == 48u, "reserved offset");
#else
_Static_assert(sizeof(gm_native_buf_copy_plane4_push_t) == 64u,
               "gm_native_buf_copy_plane4_push_t must remain exactly 64 bytes");
_Static_assert(offsetof(gm_native_buf_copy_plane4_push_t, flags) == 44u, "flags offset");
_Static_assert(offsetof(gm_native_buf_copy_plane4_push_t, reserved) == 48u, "reserved offset");
#endif

typedef struct gm_native_buf_copy_plane4_req {
    uint64_t src_bo_id;
    uint64_t src_gpu_va;
    uint64_t src_offset;
    uint64_t src_len;
    uint64_t src_row_pitch_bytes;   /* 0 => tightly packed row_bytes */
    uint64_t src_slice_pitch_bytes; /* 0 => tight slice (row_count * src_row_pitch_bytes) */

    uint64_t dst_bo_id;
    uint64_t dst_gpu_va;
    uint64_t dst_offset;
    uint64_t dst_len;
    uint64_t dst_row_pitch_bytes;   /* 0 => tightly packed row_bytes */
    uint64_t dst_slice_pitch_bytes; /* 0 => tight slice (row_count * dst_row_pitch_bytes) */

    uint64_t row_bytes;             /* Multiple of 4, >= 4 */
    uint32_t row_count;             /* >= 1 */
    uint32_t slice_count;           /* 0 => 1 */
    bool     temporal_nt;
    bool     dst_read_only;
} gm_native_buf_copy_plane4_req_t;

typedef struct gm_native_buf_copy_plane4_plan {
    gm_native_blit_status_t          status;
    gm_native_buf_copy_plane4_push_t push;
    uint32_t                         dispatch_groups[3];
    uint64_t                         src_required_bytes;
    uint64_t                         dst_required_bytes;
    uint64_t                         total_copy_bytes;
} gm_native_buf_copy_plane4_plan_t;

static inline bool gm_native_blit_plane4_span_bytes(uint64_t row_bytes,
                                                    uint32_t row_count,
                                                    uint32_t slice_count,
                                                    uint64_t row_pitch,
                                                    uint64_t slice_pitch,
                                                    uint64_t *out_required) {
    if (row_bytes == 0ull || row_count == 0u || slice_count == 0u || !out_required)
        return false;
    if (row_pitch < row_bytes)
        return false;
    const uint64_t prior_rows = (uint64_t)(row_count - 1u);
    if (prior_rows > 0ull && prior_rows > (UINT64_MAX - row_bytes) / row_pitch)
        return false;
    const uint64_t tight_slice = prior_rows * row_pitch + row_bytes;
    if (slice_count == 1u) {
        *out_required = tight_slice;
        return true;
    }
    if (slice_pitch < tight_slice)
        return false;
    const uint64_t prior_slices = (uint64_t)(slice_count - 1u);
    if (prior_slices > (UINT64_MAX - tight_slice) / slice_pitch)
        return false;
    *out_required = prior_slices * slice_pitch + tight_slice;
    return true;
}

static inline gm_native_blit_status_t gm_native_blit_plan_buf_copy_plane4(
    const gm_native_buf_copy_plane4_req_t *req,
    gm_native_buf_copy_plane4_plan_t *out) {
    if (!out)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (!req || req->row_bytes == 0ull || req->row_count == 0u) {
        out->status = GM_NATIVE_BLIT_ERR_INVALID_ARG;
        return out->status;
    }
    if (req->dst_read_only) {
        out->status = GM_NATIVE_BLIT_ERR_READ_ONLY;
        return out->status;
    }

    const uint32_t slices = req->slice_count ? req->slice_count : 1u;
    const uint64_t src_row_pitch = req->src_row_pitch_bytes ? req->src_row_pitch_bytes : req->row_bytes;
    const uint64_t dst_row_pitch = req->dst_row_pitch_bytes ? req->dst_row_pitch_bytes : req->row_bytes;

    /* Strict 4-byte alignment required for plane4 dword copy ABI. */
    if (((req->row_bytes | src_row_pitch | dst_row_pitch |
          req->src_slice_pitch_bytes | req->dst_slice_pitch_bytes) & 3ull) != 0ull) {
        out->status = GM_NATIVE_BLIT_ERR_UNALIGNED;
        return out->status;
    }
    if (src_row_pitch < req->row_bytes || dst_row_pitch < req->row_bytes) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    uint64_t src_slice_pitch = req->src_slice_pitch_bytes;
    if (src_slice_pitch == 0ull) {
        if ((uint64_t)req->row_count > UINT64_MAX / src_row_pitch) {
            out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
            return out->status;
        }
        src_slice_pitch = (uint64_t)req->row_count * src_row_pitch;
    }
    uint64_t dst_slice_pitch = req->dst_slice_pitch_bytes;
    if (dst_slice_pitch == 0ull) {
        if ((uint64_t)req->row_count > UINT64_MAX / dst_row_pitch) {
            out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
            return out->status;
        }
        dst_slice_pitch = (uint64_t)req->row_count * dst_row_pitch;
    }

    /* Check 32-bit dword field limits in push-constant ABI. */
    if ((req->row_bytes >> 2) == 0ull || (req->row_bytes >> 2) > 0xFFFFFFFFull ||
        (src_row_pitch >> 2) > 0xFFFFFFFFull || (dst_row_pitch >> 2) > 0xFFFFFFFFull ||
        (src_slice_pitch >> 2) > 0xFFFFFFFFull || (dst_slice_pitch >> 2) > 0xFFFFFFFFull) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    uint64_t src_req = 0ull, dst_req = 0ull;
    if (!gm_native_blit_plane4_span_bytes(req->row_bytes, req->row_count, slices,
                                          src_row_pitch, src_slice_pitch, &src_req) ||
        !gm_native_blit_plane4_span_bytes(req->row_bytes, req->row_count, slices,
                                          dst_row_pitch, dst_slice_pitch, &dst_req)) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }
    if (req->src_offset > req->src_len || src_req > req->src_len - req->src_offset ||
        req->dst_offset > req->dst_len || dst_req > req->dst_len - req->dst_offset) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    uint64_t src_va = 0ull, dst_va = 0ull;
    if (!gm_native_blit_va_range_valid(req->src_gpu_va, req->src_offset, src_req, &src_va) ||
        !gm_native_blit_va_range_valid(req->dst_gpu_va, req->dst_offset, dst_req, &dst_va)) {
        out->status = GM_NATIVE_BLIT_ERR_BAD_VA;
        return out->status;
    }
    if (((src_va | dst_va) & 3ull) != 0ull) {
        out->status = GM_NATIVE_BLIT_ERR_UNALIGNED;
        return out->status;
    }
    if (gm_native_blit_va_ranges_overlap(src_va, src_req, dst_va, dst_req)) {
        out->status = GM_NATIVE_BLIT_ERR_OVERLAP;
        return out->status;
    }

    const uint64_t row_dwords = req->row_bytes >> 2;
    const uint32_t groups_x = gm_native_blit_ceil_div_u64(row_dwords, GM_NATIVE_BLIT_PLANE4_WG_X);
    if (groups_x == 0u) {
        out->status = GM_NATIVE_BLIT_ERR_OUT_OF_BOUNDS;
        return out->status;
    }

    out->push.src_va = src_va;
    out->push.dst_va = dst_va;
    out->push.row_dwords = (uint32_t)row_dwords;
    out->push.row_count = req->row_count;
    out->push.src_row_pitch_dwords = (uint32_t)(src_row_pitch >> 2);
    out->push.dst_row_pitch_dwords = (uint32_t)(dst_row_pitch >> 2);
    out->push.src_slice_pitch_dwords = (uint32_t)(src_slice_pitch >> 2);
    out->push.dst_slice_pitch_dwords = (uint32_t)(dst_slice_pitch >> 2);
    out->push.slice_count = slices;
    out->push.flags = GM_NATIVE_PLANE4_FLAG_NON_OVERLAP_VERIFIED |
                      (req->temporal_nt ? GM_NATIVE_PLANE4_FLAG_TEMPORAL_NT : 0u) |
                      ((slices > 1u) ? GM_NATIVE_PLANE4_FLAG_HAS_3D_SLICES : 0u);

    out->dispatch_groups[0] = groups_x;
    out->dispatch_groups[1] = req->row_count;
    out->dispatch_groups[2] = slices;
    out->src_required_bytes = src_req;
    out->dst_required_bytes = dst_req;
    out->total_copy_bytes = req->row_bytes * (uint64_t)req->row_count * (uint64_t)slices;
    out->status = GM_NATIVE_BLIT_OK;
    return out->status;
}

static inline gm_native_blit_status_t gm_native_blit_emit_buf_copy_plane4(
    gm_native_compute_encoder_t *enc,
    const gm_native_blit_kernel_desc_t *plane4_kernel,
    const gm_native_buf_copy_plane4_req_t *req,
    uint64_t push_gpu_va,
    gm_native_buf_copy_plane4_push_t *out_push,
    gm_native_buf_copy_plane4_plan_t *out_plan) {
    if (!enc || !plane4_kernel || !req)
        return GM_NATIVE_BLIT_ERR_INVALID_ARG;

    gm_native_buf_copy_plane4_plan_t plan;
    const gm_native_blit_status_t st = gm_native_blit_plan_buf_copy_plane4(req, &plan);
    if (out_plan)
        *out_plan = plan;
    if (st != GM_NATIVE_BLIT_OK)
        return st;
    if (out_push)
        *out_push = plan.push;

    const gm_native_bo_access_t accesses[2] = {
        {req->src_bo_id ? req->src_bo_id : req->src_gpu_va,
         req->src_offset, plan.src_required_bytes, GM_NATIVE_HAZARD_ACCESS_READ},
        {req->dst_bo_id ? req->dst_bo_id : req->dst_gpu_va,
         req->dst_offset, plan.dst_required_bytes, GM_NATIVE_HAZARD_ACCESS_WRITE},
    };
    const gm_native_hazard_op_t h_op = {accesses, 2u, false, false, false, false};

    return gm_native_blit_emit_compute_step(enc, plane4_kernel, plan.dispatch_groups,
                                            push_gpu_va, 0ull, &h_op);
}

/* Overflow-safe overlap test for multi-subresource texture copies on the same root texture. */
static inline bool gm_native_blit_subresource_ranges_overlap(
    uint64_t src_slice, uint64_t dst_slice, uint64_t slice_count,
    uint64_t src_level, uint64_t dst_level, uint64_t level_count) {
    if (slice_count == 0ull || level_count == 0ull)
        return false;
    const bool slices_disjoint =
        (src_slice <= UINT64_MAX - slice_count && src_slice + slice_count <= dst_slice) ||
        (dst_slice <= UINT64_MAX - slice_count && dst_slice + slice_count <= src_slice);
    const bool levels_disjoint =
        (src_level <= UINT64_MAX - level_count && src_level + level_count <= dst_level) ||
        (dst_level <= UINT64_MAX - level_count && dst_level + level_count <= src_level);
    return !slices_disjoint && !levels_disjoint;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_BLIT_PURE_H */
