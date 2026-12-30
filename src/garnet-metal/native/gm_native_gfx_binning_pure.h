/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_gfx_binning_pure.h - Primitive binning state of a GFX12 draw:
 * PA_SC_BINNER_CNTL_0 from the attachments, the pixel shader and the depth state.
 * Selection rules and register layout follow Mesa radv_cmd_buffer.c
 * (radv_should_enable_binning, radv_gfx10_compute_bin_size) and gfx12.json.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_GFX_BINNING_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_GFX_BINNING_PURE_H

#include "gm_native_gfx_pure.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PA_SC_BINNER_CNTL_0 (0x028C44). BIN_SIZE_X/Y [3:2] are unsupported on GFX12 and stay 0. */
#define GM_NATIVE_BINNER0_MODE_ALLOWED                 0u
#define GM_NATIVE_BINNER0_BIN_SIZE_X_EXTEND(log2_px)   ((((log2_px) - 5u) & 0x7u) << 4)
#define GM_NATIVE_BINNER0_BIN_SIZE_Y_EXTEND(log2_px)   ((((log2_px) - 5u) & 0x7u) << 7)
#define GM_NATIVE_BINNER0_CONTEXT_STATES_PER_BIN(n)    ((((n) - 1u) & 0x7u) << 10)
#define GM_NATIVE_BINNER0_PERSISTENT_STATES_PER_BIN(n) ((((n) - 1u) & 0x1Fu) << 13)
#define GM_NATIVE_BINNER0_DISABLE_START_OF_PRIM        (1u << 18)
#define GM_NATIVE_BINNER0_FPOVS_PER_BATCH(n)           (((n) & 0xFFu) << 19)
#define GM_NATIVE_BINNER0_OPTIMAL_BIN_SELECTION        (1u << 27)
#define GM_NATIVE_BINNER0_FLUSH_ON_BINNING_TRANSITION  (1u << 28)

/* GARNET_NATIVE_HW_BINNING=0 leaves the register at the preamble's disabled value. */
static inline bool gm_native_hw_binning_enabled(void) {
    const char *env = getenv("GARNET_NATIVE_HW_BINNING");
    return !(env && env[0] == '0' && env[1] == '\0');
}

typedef struct gm_native_gfx_binning_state {
    bool     enabled;        /* Policy and chip geometry known; otherwise nothing is emitted */
    bool     dirty;          /* cntl_0 is older than the inputs below */
    uint32_t cntl_0;

    uint32_t render_backends;
    uint32_t tcc_blocks;

    uint8_t  color_bytes[GM_NATIVE_MAX_COLOR_TARGETS]; /* Per sample; 0 = no attachment */
    uint8_t  color_samples[GM_NATIVE_MAX_COLOR_TARGETS];
    uint32_t color_write_mask;                         /* CB_TARGET_MASK */

    bool     has_ps;
    uint32_t ps_iter_samples;
    uint32_t db_shader_control;

    bool     has_ds_target;
    bool     has_depth_plane;
    bool     has_stencil_plane;
    bool     depth_test;
    bool     stencil_test;
    uint32_t ds_samples;
} gm_native_gfx_binning_state_t;

static inline uint8_t gm_native_cb_format_bytes(uint32_t hw_fmt) {
    switch (hw_fmt) {
    case GM_NATIVE_CB_FMT_8:
        return 1u;
    case GM_NATIVE_CB_FMT_16:
    case GM_NATIVE_CB_FMT_8_8:
        return 2u;
    case GM_NATIVE_CB_FMT_32_32:
    case GM_NATIVE_CB_FMT_16_16_16_16:
        return 8u;
    case GM_NATIVE_CB_FMT_32_32_32_32:
        return 16u;
    default:
        return 4u;
    }
}

static inline uint32_t gm_native_floor_log2(uint32_t v) {
    uint32_t l = 0u;
    while (v > 1u) {
        v >>= 1u;
        ++l;
    }
    return l;
}

/* A shader that can drop samples which the depth test could already have rejected loses more to the
 * batching than it gains. */
static inline bool gm_native_gfx_binning_wanted(const gm_native_gfx_binning_state_t *s) {
    if (!s->has_ps)
        return true;
    const uint32_t sc = s->db_shader_control;
    const bool can_kill = (sc & (GM_NATIVE_DB_SC_KILL_EN | GM_NATIVE_DB_SC_MASK_EXPORT_EN)) != 0u ||
                          (sc & GM_NATIVE_DB_SC_ALPHA_TO_MASK_DIS) == 0u;
    const bool can_reject = (sc & GM_NATIVE_DB_SC_Z_EXPORT_EN) == 0u ||
                            (sc & GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER) != 0u ||
                            (sc & GM_NATIVE_DB_SC_CONSERVATIVE_Z_EXPORT(3u)) != 0u;
    return !(can_kill && can_reject);
}

/* The largest bin whose pixels fit the tag memory of the color and depth caches. */
static inline void gm_native_gfx_binning_size_log2(const gm_native_gfx_binning_state_t *s,
                                                   uint32_t *out_w, uint32_t *out_h) {
    const uint32_t rb = s->render_backends;
    const uint32_t pipes = rb > s->tcc_blocks ? rb : s->tcc_blocks;
    const uint32_t db_part = (312u * rb / pipes) * 64u * pipes;
    const uint32_t color_part = (31u * rb / pipes) * 1024u * pipes;

    uint32_t color_bpp = 0u;
    for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
        if (((s->color_write_mask >> (4u * i)) & 0xFu) == 0u)
            continue;
        const uint32_t samples = s->color_samples[i];
        const uint32_t stored = samples <= 1u ? 1u : s->ps_iter_samples > 1u ? samples : 2u;
        color_bpp += s->color_bytes[i] * stored;
    }
    uint32_t px_log2 = gm_native_floor_log2(color_part / (color_bpp ? color_bpp : 1u));
    if (s->has_ds_target) {
        const uint32_t ds_bpp = ((s->depth_test && s->has_depth_plane ? 5u : 0u) +
                                 (s->stencil_test && s->has_stencil_plane ? 1u : 0u)) * s->ds_samples;
        const uint32_t ds_log2 = gm_native_floor_log2(db_part / (ds_bpp ? ds_bpp : 1u));
        if (ds_log2 < px_log2)
            px_log2 = ds_log2;
    }
    /* GFX12 bins are 128 to 512 pixels wide and high. */
    const uint32_t w = (px_log2 + 1u) / 2u, h = px_log2 / 2u;
    *out_w = w < 7u ? 7u : w > 9u ? 9u : w;
    *out_h = h < 7u ? 7u : h > 9u ? 9u : h;
}

/* One context and one persistent state per bin: more hangs GFX10 and later at random. The hardware then
 * ends the batch at every state change by itself, and FLUSH_ON_BINNING_TRANSITION (set in the disabled
 * value too) ends it when binning is switched, so no BREAK_BATCH event is needed. */
static inline uint32_t gm_native_gfx_binning_cntl_0(const gm_native_gfx_binning_state_t *s) {
    if (!gm_native_gfx_binning_wanted(s))
        return GM_NATIVE_PA_SC_BINNER_CNTL_0_DISABLED;
    uint32_t w = 0u, h = 0u;
    gm_native_gfx_binning_size_log2(s, &w, &h);
    return GM_NATIVE_BINNER0_MODE_ALLOWED |
           GM_NATIVE_BINNER0_BIN_SIZE_X_EXTEND(w) | GM_NATIVE_BINNER0_BIN_SIZE_Y_EXTEND(h) |
           GM_NATIVE_BINNER0_CONTEXT_STATES_PER_BIN(1u) |
           GM_NATIVE_BINNER0_PERSISTENT_STATES_PER_BIN(1u) |
           GM_NATIVE_BINNER0_DISABLE_START_OF_PRIM | GM_NATIVE_BINNER0_FPOVS_PER_BATCH(63u) |
           GM_NATIVE_BINNER0_OPTIMAL_BIN_SELECTION | GM_NATIVE_BINNER0_FLUSH_ON_BINNING_TRANSITION;
}

#ifdef __cplusplus
}
#endif

#endif
