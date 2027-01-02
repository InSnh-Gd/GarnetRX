/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_gfx_state.h - Pure-native GFX12 3D graphics state machine with
 * dirty-state shadow elision across Context, SH, and Uconfig registers,
 * Metal graphics semantics encoders, depth/stencil + GFX12 workarounds,
 * CB_COLOR0..7 target/blend encoders, and direct/indexed/indirect draw packets.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_GFX_STATE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_GFX_STATE_H

#include "gm_native_gfx_binning_pure.h"
#include "gm_native_gfx_pure.h"

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Metal Graphics Enums (matching Metal API numeric values) ---- */

typedef enum gm_native_winding {
    GM_NATIVE_WINDING_CW  = 0u, /* MTLWindingClockwise */
    GM_NATIVE_WINDING_CCW = 1u, /* MTLWindingCounterClockwise */
} gm_native_winding_t;

typedef enum gm_native_cull_mode {
    GM_NATIVE_CULL_NONE  = 0u, /* MTLCullModeNone */
    GM_NATIVE_CULL_FRONT = 1u, /* MTLCullModeFront */
    GM_NATIVE_CULL_BACK  = 2u, /* MTLCullModeBack */
} gm_native_cull_mode_t;

typedef enum gm_native_fill_mode {
    GM_NATIVE_FILL_SOLID = 0u, /* MTLTriangleFillModeFill */
    GM_NATIVE_FILL_LINES = 1u, /* MTLTriangleFillModeLines */
} gm_native_fill_mode_t;

typedef enum gm_native_depth_clip_mode {
    GM_NATIVE_DEPTH_CLIP  = 0u, /* MTLDepthClipModeClip */
    GM_NATIVE_DEPTH_CLAMP = 1u, /* MTLDepthClipModeClamp */
} gm_native_depth_clip_mode_t;

typedef enum gm_native_provoking_vertex_mode {
    GM_NATIVE_PROVOKING_FIRST = 0u, /* Metal default: first vertex */
    GM_NATIVE_PROVOKING_LAST  = 1u, /* Last vertex */
} gm_native_provoking_vertex_mode_t;

typedef enum gm_native_compare_func {
    GM_NATIVE_CMP_NEVER         = 0u,
    GM_NATIVE_CMP_LESS          = 1u,
    GM_NATIVE_CMP_EQUAL         = 2u,
    GM_NATIVE_CMP_LESS_EQUAL    = 3u,
    GM_NATIVE_CMP_GREATER       = 4u,
    GM_NATIVE_CMP_NOT_EQUAL     = 5u,
    GM_NATIVE_CMP_GREATER_EQUAL = 6u,
    GM_NATIVE_CMP_ALWAYS        = 7u,
} gm_native_compare_func_t;

typedef enum gm_native_stencil_op {
    GM_NATIVE_STENCIL_KEEP      = 0u,
    GM_NATIVE_STENCIL_ZERO      = 1u,
    GM_NATIVE_STENCIL_REPLACE   = 3u, /* STENCIL_REPLACE_TEST */
    GM_NATIVE_STENCIL_INCR_SAT  = 5u, /* STENCIL_ADD_CLAMP */
    GM_NATIVE_STENCIL_DECR_SAT  = 6u, /* STENCIL_SUB_CLAMP */
    GM_NATIVE_STENCIL_INVERT    = 7u,
    GM_NATIVE_STENCIL_INCR_WRAP = 8u, /* STENCIL_ADD_WRAP */
    GM_NATIVE_STENCIL_DECR_WRAP = 9u, /* STENCIL_SUB_WRAP */
} gm_native_stencil_op_t;

/* Subset of Metal MTLPixelFormat values for CB/DB register encoding. */
typedef enum gm_native_gfx_format {
    GM_NATIVE_FMT_INVALID        = 0u,
    GM_NATIVE_FMT_A8_UNORM       = 1u,
    GM_NATIVE_FMT_R32_FLOAT      = 55u,
    GM_NATIVE_FMT_RGBA8_UNORM    = 70u,
    GM_NATIVE_FMT_RGBA8_SRGB     = 71u,
    GM_NATIVE_FMT_BGRA8_UNORM    = 80u,
    GM_NATIVE_FMT_BGRA8_SRGB     = 81u,
    GM_NATIVE_FMT_RGB10A2_UNORM  = 90u,
    GM_NATIVE_FMT_BGR10A2_UNORM  = 94u,
    GM_NATIVE_FMT_RGBA16_FLOAT   = 115u,
    GM_NATIVE_FMT_RGBA32_FLOAT   = 125u,
    GM_NATIVE_FMT_DEPTH16_UNORM  = 250u,
    GM_NATIVE_FMT_DEPTH32_FLOAT  = 252u,
    GM_NATIVE_FMT_STENCIL8       = 253u,
    GM_NATIVE_FMT_DEPTH32F_S8    = 260u,
    GM_NATIVE_FMT_BGRA10_XR      = 552u,
    GM_NATIVE_FMT_BGRA10_XR_SRGB = 553u,
    GM_NATIVE_FMT_BGR10_XR       = 554u,
    GM_NATIVE_FMT_BGR10_XR_SRGB  = 555u,
} gm_native_gfx_format_t;

/* ---- High-Level State Descriptors ---- */

typedef struct gm_native_gfx_viewport {
    float origin_x;
    float origin_y;
    float width;
    float height;
    float znear;
    float zfar;
    bool  y_flip; /* True for standard Metal NDC (+Y up) -> framebuffer (+Y down) */
} gm_native_gfx_viewport_t;

typedef struct gm_native_gfx_scissor {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} gm_native_gfx_scissor_t;

typedef struct gm_native_gfx_raster_state {
    gm_native_winding_t               front_face;
    gm_native_cull_mode_t             cull_mode;
    gm_native_fill_mode_t             fill_mode;
    gm_native_depth_clip_mode_t       depth_clip_mode;
    gm_native_provoking_vertex_mode_t provoking_vertex;
    bool                              y_flip;
    bool                              rasterizer_discard;
    bool                              point_sprite_enable; /* Metal [[point_coord]] top-left */
    bool                              vs_writes_point_size;
    bool                              vs_writes_vrs_rate;
    bool                              vs_writes_rt_index;
    bool                              vs_writes_viewport_index;
    uint32_t                          linked_vs_out_cntl;
    uint8_t                           clip_distance_mask;  /* Bits 0..7 for [[clip_distance]] */
    uint8_t                           cull_distance_mask;  /* Bits 0..7 */
    float                             point_size_px;       /* Default 1.0f */
    float                             point_size_min_px;   /* Default 1.0f */
    float                             point_size_max_px;   /* Default 511.0f */
    float                             line_width_px;       /* Default 1.0f */
    bool                              line_diamond_exit;   /* DX10/Metal diamond exit rule */
    bool                              depth_bias_enable;
    float                             depth_bias_constant;
    float                             depth_bias_slope;
    float                             depth_bias_clamp;
    bool                              depth_bias_unorm16;  /* Depth16 attachment */
    bool                              split_fill_mode;     /* back faces use fill_mode_back */
    gm_native_fill_mode_t             fill_mode_back;
    bool                              viewport_transform_disabled; /* positions are window coords */
} gm_native_gfx_raster_state_t;

/* The size registers hold half sizes in 12.4 fixed point, so 8191 pixels fit; 2048 is the limit the
 * Metal device reports. */
#define GM_NATIVE_MAX_POINT_SIZE_PX 2048.0f

static inline gm_native_gfx_raster_state_t gm_native_gfx_default_metal_raster_state(void) {
    gm_native_gfx_raster_state_t r = {};
    r.front_face = GM_NATIVE_WINDING_CW;
    r.cull_mode = GM_NATIVE_CULL_NONE;
    r.fill_mode = GM_NATIVE_FILL_SOLID;
    r.depth_clip_mode = GM_NATIVE_DEPTH_CLIP;
    r.provoking_vertex = GM_NATIVE_PROVOKING_FIRST;
    /* The negative viewport Y scale already accounts for the Metal framebuffer origin. */
    r.y_flip = false;
    r.point_size_px = 1.0f;
    r.point_size_min_px = 1.0f;
    r.point_size_max_px = GM_NATIVE_MAX_POINT_SIZE_PX;
    r.line_width_px = 1.0f;
    r.line_diamond_exit = true;
    return r;
}

typedef struct gm_native_gfx_stencil_face {
    gm_native_compare_func_t compare_func;
    gm_native_stencil_op_t   fail_op;
    gm_native_stencil_op_t   depth_fail_op;
    gm_native_stencil_op_t   pass_op;
    uint8_t                  read_mask;
    uint8_t                  write_mask;
    uint8_t                  ref_value;
} gm_native_gfx_stencil_face_t;

typedef struct gm_native_gfx_depth_stencil_state {
    bool                         depth_test_enable;
    bool                         depth_write_enable;
    gm_native_compare_func_t     depth_compare_func;
    bool                         stencil_enable;
    gm_native_gfx_stencil_face_t front_stencil;
    gm_native_gfx_stencil_face_t back_stencil;
    bool                         early_z_enable;     /* DEPTH_BEFORE_SHADER / EARLY_Z_THEN_LATE_Z */
    bool                         ps_exports_depth;   /* Shader writes [[depth(...)]] */
    bool                         ps_exports_stencil; /* Shader writes [[stencil]] */
    bool                         ps_uses_discard;    /* Shader calls discard_fragment() */
    bool                         ps_exports_sample_mask;  /* Shader writes [[sample_mask]] */
    bool                         ps_writes_memory;        /* Side effects: run after the depth test */
    bool                         ps_early_fragment_tests; /* [[early_fragment_tests]] */
    bool                         ps_ordered;              /* Raster order groups */
    bool                         ps_ordered_per_sample;
    uint8_t                      ps_log2_samples;
    bool                         alpha_to_coverage;  /* MTLRenderPipelineDescriptor.alphaToCoverageEnabled */
    bool                         alpha_to_one;
    bool                         depth_bounds_enable; /* Test the stored depth against [min, max] */
    float                        depth_bounds_min;
    float                        depth_bounds_max;
    uint8_t                      raster_op;           /* As in the pipeline */
    uint32_t                     samples_off;
    uint32_t                     db_shader_control;   /* Compiler DB_SHADER_CONTROL handoff bits */
} gm_native_gfx_depth_stencil_state_t;

typedef struct gm_native_gfx_depth_target {
    uint64_t               z_gpu_va;           /* 256B/64KiB aligned depth surface VA */
    uint64_t               stencil_gpu_va;     /* Separate stencil plane VA (0 if none) */
    uint64_t               hiz_gpu_va;         /* GFX12 HiZ metadata surface VA (0 disables HiZ) */
    uint64_t               hiz_metadata_va;    /* Optional 4B GPU valid flag VA for FULL_REZ COND_EXEC */
    gm_native_gfx_format_t format;
    uint32_t               width;
    uint32_t               height;
    uint32_t               sample_count;       /* 1, 2, 4, 8 */
    uint16_t               hiz_width_in_tiles; /* align(ceil(width / 8), 2) */
    uint16_t               hiz_height_in_tiles;/* align(ceil(height / 8), 2) */
    uint8_t                z_swizzle_mode;     /* 3 = SW_64KB_2D */
    uint8_t                s_swizzle_mode;     /* 3 = SW_64KB_2D */
    uint8_t                hiz_swizzle_mode;   /* From ac_surface gfx12.zs.hiz.swizzle_mode */
    uint32_t               slice_start;
    uint32_t               slice_max;
    uint32_t               max_mip;
    uint32_t               mip_level;          /* width/height stay those of level 0 */
    bool                   hiz_enabled;        /* True if HiZ metadata surface is active */
    bool                   hiz_is_meta_op;     /* Internal meta clear/blit keeps HiZ enabled */
    bool                   z_compress_disable;
    bool                   s_compress_disable;
} gm_native_gfx_depth_target_t;

typedef struct gm_native_gfx_blend_state {
    bool     blend_enable;
    uint8_t  src_rgb;    /* GM_NATIVE_BLEND_* (including SRC1_* for dual-source) */
    uint8_t  dst_rgb;
    uint8_t  op_rgb;     /* GM_NATIVE_BLEND_OP_* */
    uint8_t  src_alpha;
    uint8_t  dst_alpha;
    uint8_t  op_alpha;
    uint8_t  write_mask; /* Bits [3:0] = RGBA */
} gm_native_gfx_blend_state_t;

typedef struct gm_native_gfx_color_target {
    bool                        enabled;
    uint64_t                    gpu_va;         /* 256B (linear) or 64 KiB (SW_64KB_2D) aligned */
    gm_native_gfx_format_t      format;
    uint32_t                    width;          /* of level 0, whatever mip_level is */
    uint32_t                    height;
    uint32_t                    linear_pitch_pixels; /* For linear (swizzle_mode=0): row pitch in pixels; 0 => width */
    uint32_t                    depth;          /* 1 for 2D, total slices for 2DArray/Cube, depth for 3D */
    uint8_t                     resource_type;  /* 0=auto (depth>1 ? 2 : 1), 1=2D/2DArray/Cube, 2=3D */
    uint32_t                    mip_level;
    uint32_t                    max_mip;
    uint32_t                    slice_start;
    uint32_t                    slice_max;
    uint32_t                    sample_count;   /* 1, 2, 4, 8 */
    uint8_t                     swizzle_mode;   /* 0 = linear, 3 = SW_64KB_2D */
    uint8_t                     tile_swizzle;
    bool                        dcc_enable;     /* GFX12 Inline DCC */
    bool                        has_dcc_max_compressed_block_size;
    uint8_t                     dcc_max_compressed_block_size; /* Mesa 27: 0=64B, 1=128B, 2=256B */
    bool                        force_dst_alpha_1;
    gm_native_gfx_blend_state_t blend;
} gm_native_gfx_color_target_t;

typedef struct gm_native_gfx_pipeline_state {
    /* NGG Vertex/Geometry shader (GFX12 merges VS into HW GS stage) */
    uint64_t gs_code_va;
    uint32_t gs_rsrc1;
    uint32_t gs_rsrc2;
    uint32_t gs_rsrc3;
    uint32_t gs_rsrc4;
    bool     gs_wave32;

    /* Fragment/Pixel shader */
    uint64_t ps_code_va;
    uint32_t ps_rsrc1;
    uint32_t ps_rsrc2;
    uint32_t ps_rsrc3;
    uint32_t ps_rsrc4;
    bool     ps_wave32;

    /* Export & interpolation formats */
    uint32_t spi_gs_out_config_ps;
    uint32_t spi_shader_idx_format;
    uint32_t spi_shader_pos_format;
    uint32_t spi_shader_z_format;
    uint32_t spi_shader_col_format;
    uint32_t spi_ps_input_ena;
    uint32_t spi_ps_input_addr;
    uint32_t spi_ps_in_control;
    uint32_t pa_cl_vs_out_cntl;
    uint32_t spi_ps_input_cntl[32];
    uint32_t num_ps_inputs;
    uint32_t vgt_gs_instance_cnt;
    uint32_t vgt_primitiveid_en;
    uint32_t ge_cntl;
    uint32_t ge_ngg_subgrp_cntl;
    uint32_t ge_max_output_per_subgroup;
    bool     has_vrs_export;
    bool     sample_shading;
    uint32_t raster_samples;
    bool     fs_uses_point_coord;
    bool     vs_writes_point_size;
    bool     geom_writes_memory;    /* The vertex, tessellation or mesh stage stores to memory */
    bool     uses_dual_source_blend;
    bool     ps_uses_discard;
    bool     ps_exports_depth;
    bool     ps_exports_stencil;
    bool     ps_exports_sample_mask;
    bool     ps_writes_memory;
    bool     ps_early_fragment_tests;
    bool     ps_ordered;            /* Raster order groups */
    bool     ps_ordered_per_sample;
    bool     ds_write_disabled;     /* Leaves depth and stencil alone whatever the depth state says */
    uint8_t  raster_op;             /* 0 = none, else 1 + the logic operation of the descriptor */
    uint32_t samples_off;           /* Samples that no draw covers */
    uint8_t  ps_color_fetch_mask;   /* Color targets read through [[color(n)]] */
    bool     ngg_culling;           /* The vertex shader culls: not a passthrough subgroup */
    uint32_t db_shader_control;     /* Compiler DB_SHADER_CONTROL (for CONSERVATIVE_Z_EXPORT bits 13:14) */
} gm_native_gfx_pipeline_state_t;

/* Attachments do not show these writes, so no hazard key covers them. */
static inline bool gm_native_gfx_pipeline_writes_memory(const gm_native_gfx_pipeline_state_t *pso) {
    return pso->ps_writes_memory || pso->geom_writes_memory;
}

/* Sample positions chosen by a render pass, on the hardware's 1/16 pixel grid around the center. */
typedef struct gm_native_gfx_sample_positions {
    uint8_t count; /* 0 keeps the standard pattern */
    int8_t  xy[8][2];
} gm_native_gfx_sample_positions_t;

/* What a pipeline cache stores about the pixel shader besides its registers. */
static inline uint16_t gm_native_gfx_pack_ps_flags(const gm_native_gfx_pipeline_state_t *pso) {
    return (uint16_t)((pso->ps_uses_discard ? 1u : 0u) | (pso->ps_exports_depth ? 2u : 0u) |
                     (pso->ps_exports_stencil ? 4u : 0u) | (pso->ps_exports_sample_mask ? 8u : 0u) |
                     (pso->ps_writes_memory ? 16u : 0u) | (pso->ps_early_fragment_tests ? 32u : 0u) |
                     (pso->ps_ordered ? 64u : 0u) | (pso->ps_ordered_per_sample ? 128u : 0u) |
                     ((uint32_t)pso->ps_color_fetch_mask << 8));
}

static inline void gm_native_gfx_unpack_ps_flags(gm_native_gfx_pipeline_state_t *pso, uint16_t flags) {
    pso->ps_uses_discard = (flags & 1u) != 0u;
    pso->ps_exports_depth = (flags & 2u) != 0u;
    pso->ps_exports_stencil = (flags & 4u) != 0u;
    pso->ps_exports_sample_mask = (flags & 8u) != 0u;
    pso->ps_writes_memory = (flags & 16u) != 0u;
    pso->ps_early_fragment_tests = (flags & 32u) != 0u;
    pso->ps_ordered = (flags & 64u) != 0u;
    pso->ps_ordered_per_sample = (flags & 128u) != 0u;
    pso->ps_color_fetch_mask = (uint8_t)(flags >> 8);
}

/* Copies what the depth block must know about the pixel shader of a draw. */
static inline void gm_native_gfx_ds_from_pipeline(gm_native_gfx_depth_stencil_state_t *ds,
                                                  const gm_native_gfx_pipeline_state_t *pso) {
    ds->ps_uses_discard = pso->ps_uses_discard;
    ds->ps_exports_depth = pso->ps_exports_depth;
    ds->ps_exports_stencil = pso->ps_exports_stencil;
    ds->ps_exports_sample_mask = pso->ps_exports_sample_mask;
    ds->ps_writes_memory = pso->ps_writes_memory;
    ds->ps_early_fragment_tests = pso->ps_early_fragment_tests;
    ds->ps_ordered = pso->ps_ordered;
    ds->ps_ordered_per_sample = pso->ps_ordered_per_sample;
    ds->ps_log2_samples = pso->raster_samples >= 8u ? 3u : (uint8_t)(pso->raster_samples / 2u);
    ds->raster_op = pso->raster_op;
    ds->samples_off = pso->samples_off;
    ds->db_shader_control = pso->db_shader_control;
    if (pso->ds_write_disabled) {
        ds->depth_write_enable = false;
        ds->front_stencil.write_mask = 0u;
        ds->back_stencil.write_mask = 0u;
    }
}

/* ---- Shadow Register Cache for Dirty-State Elision ---- */
/*
 * Context registers: 0x028000..0x029000 -> 1024 dwords covers all GFX12
 * graphics context registers up through CB_MEM7_INFO (0x028F1C).
 * SH registers:      0x00B000..0x00B600 -> 384 dwords covers PS/GS/HS SH regs.
 * Uconfig registers: 0x030900..0x031200 -> 576 dwords covers VGT/GE/SPI ucfg.
 */
#define GM_NATIVE_SHADOW_CTX_DWORDS   1024u
#define GM_NATIVE_SHADOW_SH_DWORDS    384u
#define GM_NATIVE_SHADOW_UCFG_BASE    0x00030900u
#define GM_NATIVE_SHADOW_UCFG_DWORDS  576u

#define GM_NATIVE_GFX_MAX_PENDING_CTX   96u
#define GM_NATIVE_GFX_MAX_PENDING_SH    64u
#define GM_NATIVE_GFX_MAX_PENDING_UCFG  32u

typedef struct gm_native_gfx_shadow_state {
    uint32_t ctx_val[GM_NATIVE_SHADOW_CTX_DWORDS];
    uint64_t ctx_valid[GM_NATIVE_SHADOW_CTX_DWORDS / 64u];

    uint32_t sh_val[GM_NATIVE_SHADOW_SH_DWORDS];
    uint64_t sh_valid[GM_NATIVE_SHADOW_SH_DWORDS / 64u];

    uint32_t ucfg_val[GM_NATIVE_SHADOW_UCFG_DWORDS];
    uint64_t ucfg_valid[GM_NATIVE_SHADOW_UCFG_DWORDS / 64u];

    bool     num_instances_valid;
    uint32_t num_instances;
    bool     index_type_valid;
    uint32_t index_type;
    bool     prim_type_valid;
    uint32_t prim_type;
} gm_native_gfx_shadow_state_t;

typedef struct gm_native_gfx_encoder {
    gm_native_gfx_ib_chain_t     *chain;
    gm_native_hazard_tracker_t   *hazard; /* Optional per-CB hazard tracker */
    gm_native_gfx12_wa_config_t   wa;
    gm_native_gfx_shadow_state_t  shadow;

    /* Runtime policy flags (initialized from env once in init; overridable in tests) */
    bool     enable_pairs;       /* Default true; GARNET_NATIVE_PM4_PAIRS=0 disables */
    bool     enable_shadow;      /* Default true; GARNET_NATIVE_PM4_SHADOW=0 disables */
    bool     enable_hiz;         /* Default true; GARNET_NATIVE_HIZ=0 disables */
    int      fdcc_mode_override; /* Default -1 (Mesa 27); GARNET_FDCC_MODE overrides */

    /* Nested batch collector for GFX12 SET_*_REG_PAIRS (0xB8/0xBA/0xBE) compression */
    uint32_t             batch_depth;
    gm_native_reg_pair_t ctx_pending[GM_NATIVE_GFX_MAX_PENDING_CTX];
    uint32_t             ctx_pending_count;
    gm_native_reg_pair_t sh_pending[GM_NATIVE_GFX_MAX_PENDING_SH];
    uint32_t             sh_pending_count;
    gm_native_reg_pair_t ucfg_pending[GM_NATIVE_GFX_MAX_PENDING_UCFG];
    uint32_t             ucfg_pending_count;

    /* Last viewport and scissor per index: the hardware scissor is their intersection,
     * and the guard band depends on all viewports. */
    gm_native_gfx_viewport_t viewports[GM_NATIVE_MAX_VIEWPORTS];
    gm_native_gfx_scissor_t  scissors[GM_NATIVE_MAX_VIEWPORTS];
    uint32_t                 viewport_set_mask;
    uint32_t                 scissor_set_mask;
    float                    prim_extent_px;

    /* Active pass tracking for GFX12 HiZ, MSAA, and VRS export workarounds */
    bool     pass_has_hiz;
    bool     pass_hiz_info_active;
    bool     pass_hiz_is_meta_op;
    bool     pass_ds_state_set;
    uint32_t pass_hiz_info_base;
    uint32_t pass_hiz_size_xy;
    uint64_t pass_hiz_gpu_va;
    uint64_t pass_hiz_meta_va;
    uint32_t pass_db_shader_control;
    bool     pass_depth_enabled;
    bool     pass_depth_write_enable;
    bool     pass_stencil_enabled;
    bool     pass_has_stencil_plane;
    bool     pass_late_z;
    uint32_t pass_db_render_cntl_base;
    bool     pass_pipeline_exports_vrs;
    bool     pass_dual_source_blend;
    bool     pso_shader_mask_valid; /* CB_SHADER_MASK belongs to the bound pipeline once there is one */
    uint32_t pso_shader_mask;
    uint32_t pass_color_enable_mask;
    bool     pass_msaa_enable;
    gm_native_gfx_binning_state_t binning; /* Inputs collected by the state setters below */

    /* Telemetry counters */
    uint32_t ctx_reg_writes;
    uint32_t ctx_reg_elisions;
    uint32_t sh_reg_writes;
    uint32_t sh_reg_elisions;
    uint32_t ucfg_reg_writes;
    uint32_t ucfg_reg_elisions;
    uint32_t prim_type_elisions;
    uint32_t index_type_elisions;
    uint32_t num_instances_elisions;
    uint32_t hiz_wa_overrides;
    uint32_t cond_exec_emitted;
    uint32_t hiz_invalidations_emitted;
    uint32_t wa_bop_emitted;
    uint32_t pairs_pkts_emitted;
    uint32_t ctx_pairs_pkts;
    uint32_t sh_pairs_pkts;
    uint32_t ucfg_pairs_pkts;
    uint32_t pairs_dwords_saved;
    uint32_t shadow_reset_count;
    uint32_t pso_chunks_emitted;
    uint32_t pso_chunk_dwords;
} gm_native_gfx_encoder_t;

/* ---- Shadow Bitset Helpers ---- */

static inline bool gm_native_shadow_test(const uint64_t *bits, uint32_t idx) {
    return (bits[idx >> 6] & (1ull << (idx & 63u))) != 0ull;
}

static inline void gm_native_shadow_set(uint64_t *bits, uint32_t idx) {
    bits[idx >> 6] |= (1ull << (idx & 63u));
}

static inline void gm_native_shadow_clear(uint64_t *bits, uint32_t idx) {
    bits[idx >> 6] &= ~(1ull << (idx & 63u));
}

static inline void gm_native_gfx_invalidate_shadow_ctx(gm_native_gfx_encoder_t *enc,
                                                       uint32_t reg_addr) {
    if (!enc || !gm_native_gfx12_is_ctx_reg(reg_addr))
        return;
    const uint32_t idx = gm_native_gfx12_ctx_reg_off(reg_addr);
    if (idx < GM_NATIVE_SHADOW_CTX_DWORDS)
        gm_native_shadow_clear(enc->shadow.ctx_valid, idx);
}

static inline void gm_native_gfx_invalidate_shadow_sh(gm_native_gfx_encoder_t *enc,
                                                      uint32_t reg_addr) {
    if (!enc || !gm_native_gfx12_is_sh_reg(reg_addr))
        return;
    const uint32_t idx = gm_native_gfx12_sh_reg_off(reg_addr);
    if (idx < GM_NATIVE_SHADOW_SH_DWORDS)
        gm_native_shadow_clear(enc->shadow.sh_valid, idx);
}

static inline bool gm_native_gfx_encoder_flush_space(gm_native_gfx_encoder_t *enc,
                                                     uint32_t set_opcode,
                                                     uint32_t pairs_opcode,
                                                     uint32_t base_addr,
                                                     bool (*is_valid_reg)(uint32_t),
                                                     const gm_native_reg_pair_t *pending,
                                                     uint32_t *pending_count) {
    if (!enc || !enc->chain || !pending || !pending_count || *pending_count == 0u)
        return true;
    const uint32_t count = *pending_count;
    *pending_count = 0u;

    /* Max encoded size is 3*count dwords (all isolated unpaired). */
    uint32_t tmp[GM_NATIVE_GFX_MAX_PENDING_CTX * 3u];
    gm_native_pm4_batch_stats_t stats;
    if (!gm_native_pm4_encode_reg_batch(tmp, (uint32_t)(sizeof(tmp) / sizeof(tmp[0])),
                                        set_opcode, pairs_opcode, base_addr, is_valid_reg,
                                        pending, count, enc->enable_pairs, &stats)) {
        return false;
    }
    if (stats.dwords_written == 0u)
        return true;
    if (!gm_native_gfx_ib_reserve(enc->chain, stats.dwords_written))
        return false;
    for (uint32_t i = 0u; i < stats.dwords_written; ++i)
        gm_native_gfx_ib_emit_dw(enc->chain, tmp[i]);

    enc->pairs_pkts_emitted += stats.pairs_pkts;
    enc->pairs_dwords_saved += stats.dwords_saved_vs_unpaired;
    if (pairs_opcode == GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS)
        enc->ctx_pairs_pkts += stats.pairs_pkts;
    else if (pairs_opcode == GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS)
        enc->sh_pairs_pkts += stats.pairs_pkts;
    else if (pairs_opcode == GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS)
        enc->ucfg_pairs_pkts += stats.pairs_pkts;
    return !enc->chain->overflowed;
}

static inline bool gm_native_gfx_encoder_flush_pending(gm_native_gfx_encoder_t *enc) {
    if (!enc)
        return false;
    bool ok = true;
    if (enc->sh_pending_count > 0u) {
        ok = gm_native_gfx_encoder_flush_space(
                 enc, GM_NATIVE_PM4_OP_SET_SH_REG, GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS,
                 GM_NATIVE_GFX12_SH_REG_BASE, gm_native_gfx12_is_sh_reg,
                 enc->sh_pending, &enc->sh_pending_count) && ok;
    }
    if (enc->ctx_pending_count > 0u) {
        ok = gm_native_gfx_encoder_flush_space(
                 enc, GM_NATIVE_PM4_OP_SET_CONTEXT_REG, GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS,
                 GM_NATIVE_GFX12_CONTEXT_REG_BASE, gm_native_gfx12_is_ctx_reg,
                 enc->ctx_pending, &enc->ctx_pending_count) && ok;
    }
    if (enc->ucfg_pending_count > 0u) {
        ok = gm_native_gfx_encoder_flush_space(
                 enc, GM_NATIVE_PM4_OP_SET_UCONFIG_REG, GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS,
                 GM_NATIVE_GFX12_UCONFIG_REG_BASE, gm_native_gfx12_is_ucfg_reg,
                 enc->ucfg_pending, &enc->ucfg_pending_count) && ok;
    }
    return ok;
}

static inline void gm_native_gfx_encoder_begin_batch(gm_native_gfx_encoder_t *enc) {
    if (enc)
        enc->batch_depth++;
}

static inline bool gm_native_gfx_encoder_end_batch(gm_native_gfx_encoder_t *enc) {
    if (!enc)
        return false;
    if (enc->batch_depth > 0u)
        enc->batch_depth--;
    if (enc->batch_depth == 0u)
        return gm_native_gfx_encoder_flush_pending(enc);
    return true;
}

static inline void gm_native_gfx_encoder_reset_shadow(gm_native_gfx_encoder_t *enc) {
    if (!enc)
        return;
    memset(&enc->shadow, 0, sizeof(enc->shadow));
    enc->ctx_pending_count = 0u;
    enc->sh_pending_count = 0u;
    enc->ucfg_pending_count = 0u;
    enc->shadow_reset_count++;
}

/* Flush pending reg writes, inject raw/external PM4, and invalidate shadow cache cleanly. */
static inline bool gm_native_gfx_encoder_emit_raw_pm4(gm_native_gfx_encoder_t *enc,
                                                      const uint32_t *dwords,
                                                      uint32_t count) {
    if (!enc || !enc->chain || (count > 0u && !dwords))
        return false;
    if (!gm_native_gfx_encoder_flush_pending(enc))
        return false;
    if (count > 0u) {
        if (!gm_native_gfx_ib_reserve(enc->chain, count))
            return false;
        for (uint32_t i = 0u; i < count; ++i)
            gm_native_gfx_ib_emit_dw(enc->chain, dwords[i]);
    }
    gm_native_gfx_encoder_reset_shadow(enc);
    return !enc->chain->overflowed;
}

static inline void gm_native_gfx_encoder_init(gm_native_gfx_encoder_t *enc,
                                              gm_native_gfx_ib_chain_t *chain,
                                              gm_native_hazard_tracker_t *hazard,
                                              const gm_native_gfx12_wa_config_t *wa) {
    if (!enc)
        return;
    memset(enc, 0, sizeof(*enc));
    enc->chain = chain;
    enc->hazard = hazard;
    enc->wa = wa ? *wa : gm_native_gfx12_default_wa_config(2680u);
    enc->enable_pairs = gm_native_pm4_pairs_enabled();
    enc->enable_shadow = gm_native_pm4_shadow_enabled();
    enc->enable_hiz = gm_native_hiz_enabled();
    enc->fdcc_mode_override = gm_native_fdcc_mode_override();
}

/* ---- Shadowed Register Emitters (Dirty-State Elision + Pairs Batching) ---- */

static inline bool gm_native_gfx_queue_ctx_reg(gm_native_gfx_encoder_t *enc,
                                               uint32_t reg_addr,
                                               uint32_t value) {
    if (enc->ctx_pending_count >= GM_NATIVE_GFX_MAX_PENDING_CTX) {
        if (!gm_native_gfx_encoder_flush_space(
                enc, GM_NATIVE_PM4_OP_SET_CONTEXT_REG, GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS,
                GM_NATIVE_GFX12_CONTEXT_REG_BASE, gm_native_gfx12_is_ctx_reg,
                enc->ctx_pending, &enc->ctx_pending_count)) {
            return false;
        }
    }
    enc->ctx_pending[enc->ctx_pending_count].reg_byte_addr = reg_addr;
    enc->ctx_pending[enc->ctx_pending_count].value = value;
    enc->ctx_pending_count++;
    return true;
}

static inline bool gm_native_gfx_queue_sh_reg(gm_native_gfx_encoder_t *enc,
                                              uint32_t reg_addr,
                                              uint32_t value) {
    if (enc->sh_pending_count >= GM_NATIVE_GFX_MAX_PENDING_SH) {
        if (!gm_native_gfx_encoder_flush_space(
                enc, GM_NATIVE_PM4_OP_SET_SH_REG, GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS,
                GM_NATIVE_GFX12_SH_REG_BASE, gm_native_gfx12_is_sh_reg,
                enc->sh_pending, &enc->sh_pending_count)) {
            return false;
        }
    }
    enc->sh_pending[enc->sh_pending_count].reg_byte_addr = reg_addr;
    enc->sh_pending[enc->sh_pending_count].value = value;
    enc->sh_pending_count++;
    return true;
}

static inline bool gm_native_gfx_queue_ucfg_reg(gm_native_gfx_encoder_t *enc,
                                                uint32_t reg_addr,
                                                uint32_t value) {
    if (enc->ucfg_pending_count >= GM_NATIVE_GFX_MAX_PENDING_UCFG) {
        if (!gm_native_gfx_encoder_flush_space(
                enc, GM_NATIVE_PM4_OP_SET_UCONFIG_REG, GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS,
                GM_NATIVE_GFX12_UCONFIG_REG_BASE, gm_native_gfx12_is_ucfg_reg,
                enc->ucfg_pending, &enc->ucfg_pending_count)) {
            return false;
        }
    }
    enc->ucfg_pending[enc->ucfg_pending_count].reg_byte_addr = reg_addr;
    enc->ucfg_pending[enc->ucfg_pending_count].value = value;
    enc->ucfg_pending_count++;
    return true;
}

static inline bool gm_native_gfx_set_ctx_reg(gm_native_gfx_encoder_t *enc,
                                             uint32_t reg_addr,
                                             uint32_t value) {
    if (!enc || !enc->chain || !gm_native_gfx12_is_ctx_reg(reg_addr))
        return false;
    const uint32_t idx = gm_native_gfx12_ctx_reg_off(reg_addr);
    if (idx < GM_NATIVE_SHADOW_CTX_DWORDS) {
        if (enc->enable_shadow &&
            gm_native_shadow_test(enc->shadow.ctx_valid, idx) &&
            enc->shadow.ctx_val[idx] == value) {
            enc->ctx_reg_elisions++;
            return true;
        }
        if (enc->batch_depth > 0u && enc->enable_pairs) {
            if (!gm_native_gfx_queue_ctx_reg(enc, reg_addr, value))
                return false;
        } else {
            if (!gm_native_gfx_emit_set_ctx_reg(enc->chain, reg_addr, value))
                return false;
        }
        enc->shadow.ctx_val[idx] = value;
        gm_native_shadow_set(enc->shadow.ctx_valid, idx);
        enc->ctx_reg_writes++;
        return true;
    }
    if (enc->batch_depth > 0u && enc->enable_pairs) {
        if (!gm_native_gfx_queue_ctx_reg(enc, reg_addr, value))
            return false;
    } else {
        if (!gm_native_gfx_emit_set_ctx_reg(enc->chain, reg_addr, value))
            return false;
    }
    enc->ctx_reg_writes++;
    return true;
}

/* Binning needs the cache geometry of the chip; without it the preamble's disabled value stays. */
static inline void gm_native_gfx_encoder_configure_binning(gm_native_gfx_encoder_t *enc,
                                                           uint32_t render_backends,
                                                           uint32_t tcc_blocks) {
    enc->binning.render_backends = render_backends;
    enc->binning.tcc_blocks = tcc_blocks;
    enc->binning.enabled = render_backends != 0u && tcc_blocks != 0u && gm_native_hw_binning_enabled();
    enc->binning.dirty = true;
}

/* Call before each draw, after its targets, depth state and pipeline are set. */
static inline bool gm_native_gfx_encoder_emit_binning(gm_native_gfx_encoder_t *enc) {
    if (!enc->binning.enabled)
        return true;
    if (enc->binning.dirty) {
        enc->binning.cntl_0 = gm_native_gfx_binning_cntl_0(&enc->binning);
        enc->binning.dirty = false;
    }
    return gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028C44_PA_SC_BINNER_CNTL_0, enc->binning.cntl_0);
}

static inline bool gm_native_gfx_set_ctx_reg_seq(gm_native_gfx_encoder_t *enc,
                                                 uint32_t base_addr,
                                                 const uint32_t *values,
                                                 uint32_t count) {
    if (!enc || !enc->chain || !values || count == 0u)
        return false;
    if (enc->batch_depth > 0u && enc->enable_pairs) {
        for (uint32_t i = 0u; i < count; ++i) {
            if (!gm_native_gfx_set_ctx_reg(enc, base_addr + i * 4u, values[i]))
                return false;
        }
        return true;
    }
    /* Emit minimal contiguous dirty runs to maximize both elision and sequential packing. */
    uint32_t i = 0u;
    while (i < count) {
        const uint32_t addr = base_addr + i * 4u;
        const uint32_t idx = gm_native_gfx12_ctx_reg_off(addr);
        if (enc->enable_shadow &&
            idx < GM_NATIVE_SHADOW_CTX_DWORDS &&
            gm_native_shadow_test(enc->shadow.ctx_valid, idx) &&
            enc->shadow.ctx_val[idx] == values[i]) {
            enc->ctx_reg_elisions++;
            ++i;
            continue;
        }
        /* Find end of dirty run */
        uint32_t j = i + 1u;
        while (j < count) {
            const uint32_t jaddr = base_addr + j * 4u;
            const uint32_t jidx = gm_native_gfx12_ctx_reg_off(jaddr);
            if (enc->enable_shadow &&
                jidx < GM_NATIVE_SHADOW_CTX_DWORDS &&
                gm_native_shadow_test(enc->shadow.ctx_valid, jidx) &&
                enc->shadow.ctx_val[jidx] == values[j]) {
                break;
            }
            ++j;
        }
        const uint32_t run = j - i;
        if (!gm_native_gfx_emit_set_ctx_reg_seq(enc->chain, addr, &values[i], run))
            return false;
        for (uint32_t k = i; k < j; ++k) {
            const uint32_t kidx = gm_native_gfx12_ctx_reg_off(base_addr + k * 4u);
            if (kidx < GM_NATIVE_SHADOW_CTX_DWORDS) {
                enc->shadow.ctx_val[kidx] = values[k];
                gm_native_shadow_set(enc->shadow.ctx_valid, kidx);
            }
            enc->ctx_reg_writes++;
        }
        i = j;
    }
    return true;
}

static inline bool gm_native_gfx_set_sh_reg(gm_native_gfx_encoder_t *enc,
                                            uint32_t reg_addr,
                                            uint32_t value) {
    if (!enc || !enc->chain || !gm_native_gfx12_is_sh_reg(reg_addr))
        return false;
    const uint32_t idx = gm_native_gfx12_sh_reg_off(reg_addr);
    if (idx < GM_NATIVE_SHADOW_SH_DWORDS) {
        if (enc->enable_shadow &&
            gm_native_shadow_test(enc->shadow.sh_valid, idx) &&
            enc->shadow.sh_val[idx] == value) {
            enc->sh_reg_elisions++;
            return true;
        }
        if (enc->batch_depth > 0u && enc->enable_pairs) {
            if (!gm_native_gfx_queue_sh_reg(enc, reg_addr, value))
                return false;
        } else {
            if (!gm_native_gfx_emit_set_sh_reg(enc->chain, reg_addr, value))
                return false;
        }
        enc->shadow.sh_val[idx] = value;
        gm_native_shadow_set(enc->shadow.sh_valid, idx);
        enc->sh_reg_writes++;
        return true;
    }
    if (enc->batch_depth > 0u && enc->enable_pairs) {
        if (!gm_native_gfx_queue_sh_reg(enc, reg_addr, value))
            return false;
    } else {
        if (!gm_native_gfx_emit_set_sh_reg(enc->chain, reg_addr, value))
            return false;
    }
    enc->sh_reg_writes++;
    return true;
}

static inline bool gm_native_gfx_set_sh_reg_seq(gm_native_gfx_encoder_t *enc,
                                                uint32_t base_addr,
                                                const uint32_t *values,
                                                uint32_t count) {
    if (!enc || !enc->chain || !values || count == 0u)
        return false;
    if (enc->batch_depth > 0u && enc->enable_pairs) {
        for (uint32_t i = 0u; i < count; ++i) {
            if (!gm_native_gfx_set_sh_reg(enc, base_addr + i * 4u, values[i]))
                return false;
        }
        return true;
    }
    uint32_t i = 0u;
    while (i < count) {
        const uint32_t addr = base_addr + i * 4u;
        const uint32_t idx = gm_native_gfx12_sh_reg_off(addr);
        if (enc->enable_shadow &&
            idx < GM_NATIVE_SHADOW_SH_DWORDS &&
            gm_native_shadow_test(enc->shadow.sh_valid, idx) &&
            enc->shadow.sh_val[idx] == values[i]) {
            enc->sh_reg_elisions++;
            ++i;
            continue;
        }
        uint32_t j = i + 1u;
        while (j < count) {
            const uint32_t jidx = gm_native_gfx12_sh_reg_off(base_addr + j * 4u);
            if (enc->enable_shadow &&
                jidx < GM_NATIVE_SHADOW_SH_DWORDS &&
                gm_native_shadow_test(enc->shadow.sh_valid, jidx) &&
                enc->shadow.sh_val[jidx] == values[j]) {
                break;
            }
            ++j;
        }
        const uint32_t run = j - i;
        if (!gm_native_gfx_emit_set_sh_reg_seq(enc->chain, addr, &values[i], run))
            return false;
        for (uint32_t k = i; k < j; ++k) {
            const uint32_t kidx = gm_native_gfx12_sh_reg_off(base_addr + k * 4u);
            if (kidx < GM_NATIVE_SHADOW_SH_DWORDS) {
                enc->shadow.sh_val[kidx] = values[k];
                gm_native_shadow_set(enc->shadow.sh_valid, kidx);
            }
            enc->sh_reg_writes++;
        }
        i = j;
    }
    return true;
}

static inline bool gm_native_gfx_set_ucfg_reg(gm_native_gfx_encoder_t *enc,
                                              uint32_t reg_addr,
                                              uint32_t value) {
    if (!enc || !enc->chain || !gm_native_gfx12_is_ucfg_reg(reg_addr))
        return false;
    if (reg_addr >= GM_NATIVE_SHADOW_UCFG_BASE) {
        const uint32_t idx = (reg_addr - GM_NATIVE_SHADOW_UCFG_BASE) >> 2;
        if (idx < GM_NATIVE_SHADOW_UCFG_DWORDS) {
            if (enc->enable_shadow &&
                gm_native_shadow_test(enc->shadow.ucfg_valid, idx) &&
                enc->shadow.ucfg_val[idx] == value) {
                enc->ucfg_reg_elisions++;
                return true;
            }
            if (enc->batch_depth > 0u && enc->enable_pairs) {
                if (!gm_native_gfx_queue_ucfg_reg(enc, reg_addr, value))
                    return false;
            } else {
                if (!gm_native_gfx_emit_set_ucfg_reg(enc->chain, reg_addr, value))
                    return false;
            }
            enc->shadow.ucfg_val[idx] = value;
            gm_native_shadow_set(enc->shadow.ucfg_valid, idx);
            enc->ucfg_reg_writes++;
            return true;
        }
    }
    if (enc->batch_depth > 0u && enc->enable_pairs) {
        if (!gm_native_gfx_queue_ucfg_reg(enc, reg_addr, value))
            return false;
    } else {
        if (!gm_native_gfx_emit_set_ucfg_reg(enc->chain, reg_addr, value))
            return false;
    }
    enc->ucfg_reg_writes++;
    return true;
}

/* ---- Color Format & Blend Helpers ---- */

static inline bool gm_native_gfx_blend_factor_is_dual_source(uint8_t factor) {
    return factor == GM_NATIVE_BLEND_SRC1_COLOR ||
           factor == GM_NATIVE_BLEND_INV_SRC1_COLOR ||
           factor == GM_NATIVE_BLEND_SRC1_ALPHA ||
           factor == GM_NATIVE_BLEND_INV_SRC1_ALPHA;
}

static inline bool gm_native_gfx_blend_is_dual_source(const gm_native_gfx_blend_state_t *b) {
    if (!b || !b->blend_enable)
        return false;
    return gm_native_gfx_blend_factor_is_dual_source(b->src_rgb) ||
           gm_native_gfx_blend_factor_is_dual_source(b->dst_rgb) ||
           gm_native_gfx_blend_factor_is_dual_source(b->src_alpha) ||
           gm_native_gfx_blend_factor_is_dual_source(b->dst_alpha);
}

static inline bool gm_native_gfx_blend_has_src1_factor(const gm_native_gfx_blend_state_t *b) {
    if (!b)
        return false;
    return gm_native_gfx_blend_factor_is_dual_source(b->src_rgb) ||
           gm_native_gfx_blend_factor_is_dual_source(b->dst_rgb) ||
           gm_native_gfx_blend_factor_is_dual_source(b->src_alpha) ||
           gm_native_gfx_blend_factor_is_dual_source(b->dst_alpha);
}

static inline bool gm_native_gfx_encode_cb_color_info(gm_native_gfx_format_t fmt,
                                                      bool linear_general,
                                                      uint32_t *out_info) {
    if (!out_info)
        return false;
    uint32_t hw_fmt = GM_NATIVE_CB_FMT_INVALID;
    uint32_t num_type = GM_NATIVE_CB_NUM_UNORM;
    uint32_t swap = GM_NATIVE_CB_SWAP_STD;
    bool blend_clamp = true;
    bool simple_float = false;

    switch (fmt) {
    case GM_NATIVE_FMT_A8_UNORM:
        hw_fmt = GM_NATIVE_CB_FMT_8;
        num_type = GM_NATIVE_CB_NUM_UNORM;
        swap = GM_NATIVE_CB_SWAP_ALT_REV; /* ___X per Mesa ac_formats.c */
        break;
    case GM_NATIVE_FMT_RGBA8_UNORM:
        hw_fmt = GM_NATIVE_CB_FMT_8_8_8_8;
        num_type = GM_NATIVE_CB_NUM_UNORM;
        swap = GM_NATIVE_CB_SWAP_STD;
        break;
    case GM_NATIVE_FMT_RGBA8_SRGB:
        hw_fmt = GM_NATIVE_CB_FMT_8_8_8_8;
        num_type = GM_NATIVE_CB_NUM_SRGB;
        swap = GM_NATIVE_CB_SWAP_STD;
        break;
    case GM_NATIVE_FMT_BGRA8_UNORM:
        hw_fmt = GM_NATIVE_CB_FMT_8_8_8_8;
        num_type = GM_NATIVE_CB_NUM_UNORM;
        swap = GM_NATIVE_CB_SWAP_ALT;
        break;
    case GM_NATIVE_FMT_BGRA8_SRGB:
        hw_fmt = GM_NATIVE_CB_FMT_8_8_8_8;
        num_type = GM_NATIVE_CB_NUM_SRGB;
        swap = GM_NATIVE_CB_SWAP_ALT;
        break;
    case GM_NATIVE_FMT_RGB10A2_UNORM:
        hw_fmt = GM_NATIVE_CB_FMT_2_10_10_10;
        num_type = GM_NATIVE_CB_NUM_UNORM;
        swap = GM_NATIVE_CB_SWAP_STD;
        break;
    case GM_NATIVE_FMT_BGR10A2_UNORM:
        hw_fmt = GM_NATIVE_CB_FMT_2_10_10_10;
        num_type = GM_NATIVE_CB_NUM_UNORM;
        swap = GM_NATIVE_CB_SWAP_ALT;
        break;
    case GM_NATIVE_FMT_RGBA16_FLOAT:
    case GM_NATIVE_FMT_BGRA10_XR:
    case GM_NATIVE_FMT_BGRA10_XR_SRGB:
    case GM_NATIVE_FMT_BGR10_XR:
    case GM_NATIVE_FMT_BGR10_XR_SRGB:
        /* XR10 formats use linear RGBA16Float GPU backing so CB blending preserves
         * negative extended-gamut and >1.0 EDR values without [0, 1] clamping. */
        hw_fmt = GM_NATIVE_CB_FMT_16_16_16_16;
        num_type = GM_NATIVE_CB_NUM_FLOAT;
        swap = GM_NATIVE_CB_SWAP_STD;
        blend_clamp = false;
        simple_float = true;
        break;
    case GM_NATIVE_FMT_R32_FLOAT:
        hw_fmt = GM_NATIVE_CB_FMT_32;
        num_type = GM_NATIVE_CB_NUM_FLOAT;
        swap = GM_NATIVE_CB_SWAP_STD;
        blend_clamp = false;
        simple_float = true;
        break;
    case GM_NATIVE_FMT_RGBA32_FLOAT:
        hw_fmt = GM_NATIVE_CB_FMT_32_32_32_32;
        num_type = GM_NATIVE_CB_NUM_FLOAT;
        swap = GM_NATIVE_CB_SWAP_STD;
        blend_clamp = false;
        simple_float = true;
        break;
    default: {
        /* Remaining colour-renderable formats in component order (enum value = MTLPixelFormat). */
        static const struct { uint16_t mtl; uint8_t hw, num; } kPlain[] = {
            {10u, GM_NATIVE_CB_FMT_8, GM_NATIVE_CB_NUM_UNORM},
            {11u, GM_NATIVE_CB_FMT_8, GM_NATIVE_CB_NUM_SRGB},
            {12u, GM_NATIVE_CB_FMT_8, GM_NATIVE_CB_NUM_SNORM},
            {13u, GM_NATIVE_CB_FMT_8, GM_NATIVE_CB_NUM_UINT},
            {14u, GM_NATIVE_CB_FMT_8, GM_NATIVE_CB_NUM_SINT},
            {20u, GM_NATIVE_CB_FMT_16, GM_NATIVE_CB_NUM_UNORM},
            {22u, GM_NATIVE_CB_FMT_16, GM_NATIVE_CB_NUM_SNORM},
            {23u, GM_NATIVE_CB_FMT_16, GM_NATIVE_CB_NUM_UINT},
            {24u, GM_NATIVE_CB_FMT_16, GM_NATIVE_CB_NUM_SINT},
            {25u, GM_NATIVE_CB_FMT_16, GM_NATIVE_CB_NUM_FLOAT},
            {30u, GM_NATIVE_CB_FMT_8_8, GM_NATIVE_CB_NUM_UNORM},
            {31u, GM_NATIVE_CB_FMT_8_8, GM_NATIVE_CB_NUM_SRGB},
            {32u, GM_NATIVE_CB_FMT_8_8, GM_NATIVE_CB_NUM_SNORM},
            {33u, GM_NATIVE_CB_FMT_8_8, GM_NATIVE_CB_NUM_UINT},
            {34u, GM_NATIVE_CB_FMT_8_8, GM_NATIVE_CB_NUM_SINT},
            {53u, GM_NATIVE_CB_FMT_32, GM_NATIVE_CB_NUM_UINT},
            {54u, GM_NATIVE_CB_FMT_32, GM_NATIVE_CB_NUM_SINT},
            {60u, GM_NATIVE_CB_FMT_16_16, GM_NATIVE_CB_NUM_UNORM},
            {62u, GM_NATIVE_CB_FMT_16_16, GM_NATIVE_CB_NUM_SNORM},
            {63u, GM_NATIVE_CB_FMT_16_16, GM_NATIVE_CB_NUM_UINT},
            {64u, GM_NATIVE_CB_FMT_16_16, GM_NATIVE_CB_NUM_SINT},
            {65u, GM_NATIVE_CB_FMT_16_16, GM_NATIVE_CB_NUM_FLOAT},
            {72u, GM_NATIVE_CB_FMT_8_8_8_8, GM_NATIVE_CB_NUM_SNORM},
            {73u, GM_NATIVE_CB_FMT_8_8_8_8, GM_NATIVE_CB_NUM_UINT},
            {74u, GM_NATIVE_CB_FMT_8_8_8_8, GM_NATIVE_CB_NUM_SINT},
            {91u, GM_NATIVE_CB_FMT_2_10_10_10, GM_NATIVE_CB_NUM_UINT},
            {92u, GM_NATIVE_CB_FMT_10_11_11, GM_NATIVE_CB_NUM_FLOAT},
            {93u, GM_NATIVE_CB_FMT_5_9_9_9, GM_NATIVE_CB_NUM_FLOAT},
            {103u, GM_NATIVE_CB_FMT_32_32, GM_NATIVE_CB_NUM_UINT},
            {104u, GM_NATIVE_CB_FMT_32_32, GM_NATIVE_CB_NUM_SINT},
            {105u, GM_NATIVE_CB_FMT_32_32, GM_NATIVE_CB_NUM_FLOAT},
            {110u, GM_NATIVE_CB_FMT_16_16_16_16, GM_NATIVE_CB_NUM_UNORM},
            {112u, GM_NATIVE_CB_FMT_16_16_16_16, GM_NATIVE_CB_NUM_SNORM},
            {113u, GM_NATIVE_CB_FMT_16_16_16_16, GM_NATIVE_CB_NUM_UINT},
            {114u, GM_NATIVE_CB_FMT_16_16_16_16, GM_NATIVE_CB_NUM_SINT},
            {123u, GM_NATIVE_CB_FMT_32_32_32_32, GM_NATIVE_CB_NUM_UINT},
            {124u, GM_NATIVE_CB_FMT_32_32_32_32, GM_NATIVE_CB_NUM_SINT},
        };
        for (uint32_t i = 0u; i < sizeof(kPlain) / sizeof(kPlain[0]); ++i) {
            if (kPlain[i].mtl == (uint32_t)fmt) {
                hw_fmt = kPlain[i].hw;
                num_type = kPlain[i].num;
            }
        }
        if (hw_fmt == GM_NATIVE_CB_FMT_INVALID)
            return false;
        blend_clamp = num_type == GM_NATIVE_CB_NUM_UNORM || num_type == GM_NATIVE_CB_NUM_SNORM ||
                      num_type == GM_NATIVE_CB_NUM_SRGB;
        break;
    }
    }

    /* On GFX12, linear vs swizzled CB layout is selected via CB_COLOR0_ATTRIB3.COLOR_SW_MODE;
     * Mesa ac_init_cb_surface leaves LINEAR_GENERAL=0 and sets SIMPLE_FLOAT=1. */
    (void)linear_general;
    (void)simple_float;
    uint32_t info = GM_NATIVE_CB_INFO_FORMAT(hw_fmt) |
                    GM_NATIVE_CB_INFO_NUMBER_TYPE(num_type) |
                    GM_NATIVE_CB_INFO_COMP_SWAP(swap) |
                    GM_NATIVE_CB_INFO_SIMPLE_FLOAT;
    const bool round_truncate = num_type != GM_NATIVE_CB_NUM_UNORM &&
                                num_type != GM_NATIVE_CB_NUM_SNORM &&
                                num_type != GM_NATIVE_CB_NUM_SRGB;
    if (round_truncate)
        info |= GM_NATIVE_CB_INFO_ROUND_TRUNCATE;
    if (blend_clamp)
        info |= GM_NATIVE_CB_INFO_BLEND_CLAMP;
    if (num_type == GM_NATIVE_CB_NUM_UINT || num_type == GM_NATIVE_CB_NUM_SINT)
        info |= GM_NATIVE_CB_INFO_BLEND_BYPASS;
    *out_info = info;
    return true;
}

/*
 * Returns true for 8-bit normalized/sRGB color targets exported via SPI_SHADER_FP16_ABGR
 * that require round-to-nearest-even FP32->FP16 packing (matching Apple M5 / dc56b60e74)
 * rather than RTZ truncation. 10-bit UNORM targets (RGB10A2Unorm / BGR10A2Unorm) export
 * full FP32 via SPI_SHADER_32_ABGR and rely directly on CB ROUND_BY_HALF (ROUND_MODE=0);
 * FP16 targets (RGBA16Float / XR10) keep RTZ matching Apple M5.
 */
static inline bool gm_native_gfx_format_needs_fp16_rne_export(gm_native_gfx_format_t fmt) {
    switch ((uint32_t)fmt) {
    case GM_NATIVE_FMT_A8_UNORM:
    case 10u: /* R8Unorm */
    case 11u: /* R8Unorm_sRGB */
    case 12u: /* R8Snorm */
    case 30u: /* RG8Unorm */
    case 31u: /* RG8Unorm_sRGB */
    case 32u: /* RG8Snorm */
    case GM_NATIVE_FMT_RGBA8_UNORM:
    case GM_NATIVE_FMT_RGBA8_SRGB:
    case 72u: /* RGBA8Snorm */
    case GM_NATIVE_FMT_BGRA8_UNORM:
    case GM_NATIVE_FMT_BGRA8_SRGB:
        return true;
    default:
        return false;
    }
}

static inline bool gm_native_gfx_format_forces_dst_alpha_1(gm_native_gfx_format_t fmt) {
    /* BGR10_XR[_sRGB] stores bits [31:30] in the RGBA16Float backing alpha lane as
     * finite FP16 {0.0, 0.25, 0.5, 1.0}. Setting CB_COLOR0_ATTRIB.FORCE_DST_ALPHA_1
     * keeps destination alpha at 1.0 for CB blending and lets separate-alpha blend
     * (ZERO, ONE, ADD) overwrite the backing alpha with 1.0 (0x3C00 -> [31:30]=11)
     * on every render draw, matching Apple M5. */
    return fmt == GM_NATIVE_FMT_BGR10_XR || fmt == GM_NATIVE_FMT_BGR10_XR_SRGB;
}

static inline uint32_t gm_native_gfx_encode_blend_control(const gm_native_gfx_blend_state_t *b) {
    /* On GFX12, DISABLE_ROP3 must stay 0 for normal CB_NORMAL + ROP3_COPY writes. */
    if (!b || !b->blend_enable)
        return 0u;

    uint32_t reg = GM_NATIVE_CB_BLEND_ENABLE |
                   GM_NATIVE_CB_BLEND_COLOR_SRC(b->src_rgb) |
                   GM_NATIVE_CB_BLEND_COLOR_OP(b->op_rgb) |
                   GM_NATIVE_CB_BLEND_COLOR_DST(b->dst_rgb) |
                   GM_NATIVE_CB_BLEND_ALPHA_SRC(b->src_alpha) |
                   GM_NATIVE_CB_BLEND_ALPHA_OP(b->op_alpha) |
                   GM_NATIVE_CB_BLEND_ALPHA_DST(b->dst_alpha);
    if (b->src_rgb != b->src_alpha || b->dst_rgb != b->dst_alpha || b->op_rgb != b->op_alpha)
        reg |= GM_NATIVE_CB_BLEND_SEPARATE_ALPHA;
    return reg;
}

static inline uint32_t gm_native_gfx_px_to_12_4_half(float px) {
    if (px < 0.0f)
        px = 0.0f;
    /* GFX12 PA_SU_POINT_SIZE/MINMAX encode radius in 1/8-pixel fixed point (diameter * 8). */
    const float scaled = px * 8.0f + 0.5f;
    if (scaled >= 65535.0f)
        return 0xFFFFu;
    return (uint32_t)scaled;
}

static inline uint32_t gm_native_gfx_encode_samples_log2(uint32_t sample_count) {
    if (sample_count >= 8u)
        return 3u;
    if (sample_count >= 4u)
        return 2u;
    if (sample_count >= 2u)
        return 1u;
    return 0u;
}

/*
 * Mesa 27 GFX12 CB_COLOR0_FDCC_CONTROL (0x028C70) encoder
 * (verified against ac_descriptors.c:1551-1555 and gfx12.json:10411-10420):
 *   - Default (mode_override == -1):
 *       COMPRESSION_MODE(0) |
 *       MAX_UNCOMPRESSED_BLOCK_SIZE(1 [256B]) |
 *       MAX_COMPRESSED_BLOCK_SIZE(max_com_block & 3) |
 *       ENABLE_MAX_COMP_FRAG_OVERRIDE(1) |
 *       MAX_COMP_FRAGS(8x->3, 4x->2, 1x/2x->0)
 *   - mode_override == 0 (GARNET_FDCC_MODE=0/off): FRAGMENT_COMPRESS_DISABLE
 *   - mode_override == 1 (GARNET_FDCC_MODE=1/legacy): legacy mode 1 triage fallback
 *   - mode_override == 2 (GARNET_FDCC_MODE=2/mode2): mode 2 with Mesa 27 block/frag fields
 */
static inline uint32_t gm_native_gfx_encode_fdcc_control(bool dcc_enable,
                                                         bool is_linear,
                                                         uint32_t sample_count,
                                                         uint8_t max_com_block,
                                                         int mode_override) {
    if (!dcc_enable || is_linear || mode_override == 0)
        return GM_NATIVE_CB_FDCC_FRAG_COMPRESS_DIS;

    const uint32_t blk = (uint32_t)(max_com_block & 0x3u);
    if (mode_override == 1) {
        return GM_NATIVE_CB_FDCC_COMPRESSION_MODE(1u) |
               GM_NATIVE_CB_FDCC_MAX_UCOM_256B |
               GM_NATIVE_CB_FDCC_MAX_COM_BLOCK(blk);
    }

    const uint32_t comp_mode = (mode_override == 2) ? 2u : 0u;
    const uint32_t max_comp_frags =
        (sample_count >= 8u) ? 3u : ((sample_count >= 4u) ? 2u : 0u);
    return GM_NATIVE_CB_FDCC_COMPRESSION_MODE(comp_mode) |
           GM_NATIVE_CB_FDCC_MAX_UCOM_256B |
           GM_NATIVE_CB_FDCC_MAX_COM_BLOCK(blk) |
           GM_NATIVE_CB_FDCC_EN_MAX_COMP_FRAG_OVRD |
           GM_NATIVE_CB_FDCC_MAX_COMP_FRAGS(max_comp_frags);
}

/* ---- State Machine Encoders ---- */

/* Registers the hardware takes as one unit. Rewriting only the changed ones (for example the scales of
 * a viewport whose center did not move) makes following draws disappear at random. */
static inline bool gm_native_gfx_set_ctx_reg_block(gm_native_gfx_encoder_t *enc,
                                                   uint32_t base_addr,
                                                   const uint32_t *values,
                                                   uint32_t count) {
    bool same = enc->enable_shadow;
    for (uint32_t i = 0u; i < count && same; ++i) {
        const uint32_t idx = gm_native_gfx12_ctx_reg_off(base_addr + i * 4u);
        same = idx < GM_NATIVE_SHADOW_CTX_DWORDS && gm_native_shadow_test(enc->shadow.ctx_valid, idx) &&
               enc->shadow.ctx_val[idx] == values[i];
    }
    if (same) {
        enc->ctx_reg_elisions += count;
        return true;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t idx = gm_native_gfx12_ctx_reg_off(base_addr + i * 4u);
        if (idx < GM_NATIVE_SHADOW_CTX_DWORDS)
            gm_native_shadow_clear(enc->shadow.ctx_valid, idx);
    }
    return gm_native_gfx_set_ctx_reg_seq(enc, base_addr, values, count);
}

static inline void gm_native_gfx_encode_scissor_pair(const gm_native_gfx_scissor_t *sc,
                                                     uint32_t *out_tl,
                                                     uint32_t *out_br) {
    /*
     * GFX12 scissor BR bounds are inclusive: active pixels are [TL_X..BR_X] x [TL_Y..BR_Y].
     * An empty scissor (width == 0 or height == 0) is encoded as TL=(1,1), BR=(0,0).
     */
    if (!sc || sc->width == 0u || sc->height == 0u) {
        *out_tl = (1u & 0xFFFFu) | ((1u & 0xFFFFu) << 16);
        *out_br = 0u;
        return;
    }
    const uint32_t minx = (sc->x > 65535u) ? 65535u : sc->x;
    const uint32_t miny = (sc->y > 65535u) ? 65535u : sc->y;
    const uint64_t endx = (uint64_t)sc->x + (uint64_t)sc->width - 1ull;
    const uint64_t endy = (uint64_t)sc->y + (uint64_t)sc->height - 1ull;
    const uint32_t brx = (endx > 65535ull) ? 65535u : (uint32_t)endx;
    const uint32_t bry = (endy > 65535ull) ? 65535u : (uint32_t)endy;

    *out_tl = (minx & 0xFFFFu) | ((miny & 0xFFFFu) << 16);
    *out_br = (brx & 0xFFFFu) | ((bry & 0xFFFFu) << 16);
}

/* Metal clips to the viewport as well; the guard band alone would let primitives spill out of it. */
static inline bool gm_native_gfx_emit_effective_scissor(gm_native_gfx_encoder_t *enc, uint32_t index) {
    gm_native_gfx_scissor_t sc = enc->scissors[index];
    if (enc->viewport_set_mask & (1u << index)) {
        const gm_native_gfx_viewport_t *vp = &enc->viewports[index];
        /* A negative size mirrors the image over the same area. */
        const double left = (double)vp->origin_x + (vp->width < 0.0f ? vp->width : 0.0f);
        const double top = (double)vp->origin_y + (vp->height < 0.0f ? vp->height : 0.0f);
        const double x0 = left > 0.0 ? (double)(uint32_t)(left < 65536.0 ? left : 65536.0) : 0.0;
        const double y0 = top > 0.0 ? (double)(uint32_t)(top < 65536.0 ? top : 65536.0) : 0.0;
        double x1 = left + fabs((double)vp->width), y1 = top + fabs((double)vp->height);
        x1 = x1 < 0.0 ? 0.0 : (x1 > 65536.0 ? 65536.0 : x1);
        y1 = y1 < 0.0 ? 0.0 : (y1 > 65536.0 ? 65536.0 : y1);
        const uint32_t ex = (uint32_t)x1 + ((double)(uint32_t)x1 < x1 ? 1u : 0u);
        const uint32_t ey = (uint32_t)y1 + ((double)(uint32_t)y1 < y1 ? 1u : 0u);
        const uint32_t bx = (x0 > sc.x) ? (uint32_t)x0 : sc.x, by = (y0 > sc.y) ? (uint32_t)y0 : sc.y;
        const uint64_t sx = (uint64_t)sc.x + sc.width, sy = (uint64_t)sc.y + sc.height;
        const uint32_t rx = sx < ex ? (uint32_t)sx : ex, ry = sy < ey ? (uint32_t)sy : ey;
        sc.x = bx;
        sc.y = by;
        sc.width = rx > bx ? rx - bx : 0u;
        sc.height = ry > by ? ry - by : 0u;
    }
    uint32_t regs[2];
    gm_native_gfx_encode_scissor_pair(&sc, &regs[0], &regs[1]);
    return gm_native_gfx_set_ctx_reg_block(
        enc, GM_NATIVE_R_028250_PA_SC_VPORT_SCISSOR_0_TL + index * GM_NATIVE_PA_SC_VPORT_SCISSOR_STRIDE, regs, 2u);
}

static inline bool gm_native_gfx_emit_guard_band(gm_native_gfx_encoder_t *enc) {
    /* The guard band must keep coordinates inside the 16.8 fixed point range of every viewport. */
    float gb_x = 255.99f, gb_y = 255.99f, discard_x = 1.0f, discard_y = 1.0f;
    for (uint32_t i = 0u; i < GM_NATIVE_MAX_VIEWPORTS; ++i) {
        if (!(enc->viewport_set_mask & (1u << i)))
            continue;
        const gm_native_gfx_viewport_t *v = &enc->viewports[i];
        /* A negative size only mirrors the image. */
        const float hw = fmaxf(fabsf(v->width) * 0.5f, 0.5f), hh = fmaxf(fabsf(v->height) * 0.5f, 0.5f);
        const float gx = (32767.0f - fabsf(v->origin_x + v->width * 0.5f)) / hw;
        const float gy = (32767.0f - fabsf(v->origin_y + v->height * 0.5f)) / hh;
        gb_x = gx < gb_x ? gx : gb_x;
        gb_y = gy < gb_y ? gy : gb_y;
        /* Points and lines reach outside their vertices, so they are dropped later than triangles. */
        const float dx = 1.0f + enc->prim_extent_px / (2.0f * hw);
        const float dy = 1.0f + enc->prim_extent_px / (2.0f * hh);
        discard_x = dx > discard_x ? dx : discard_x;
        discard_y = dy > discard_y ? dy : discard_y;
    }
    gb_x = gb_x > 1.0f ? gb_x : 1.0f;
    gb_y = gb_y > 1.0f ? gb_y : 1.0f;
    const uint32_t gb[4] = {gm_native_f32_to_u32(gb_y),
                            gm_native_f32_to_u32(discard_y < gb_y ? discard_y : gb_y),
                            gm_native_f32_to_u32(gb_x),
                            gm_native_f32_to_u32(discard_x < gb_x ? discard_x : gb_x)};
    return gm_native_gfx_set_ctx_reg_block(enc, GM_NATIVE_R_02842C_PA_CL_GB_VERT_CLIP_ADJ, gb, 4u);
}

/* How far a primitive of the next draw can reach beyond its vertices, in pixels. */
static inline bool gm_native_gfx_encoder_set_prim_extent(gm_native_gfx_encoder_t *enc, float extent_px) {
    if (!enc)
        return false;
    if (enc->prim_extent_px == extent_px)
        return true;
    enc->prim_extent_px = extent_px;
    return enc->viewport_set_mask == 0u || gm_native_gfx_emit_guard_band(enc);
}

/* 1. Viewport & Scissor (Metal [0,1] Z, Y-flip, GFX12 inclusive BR scissor bounds) */
static inline bool gm_native_gfx_encoder_set_viewport(gm_native_gfx_encoder_t *enc,
                                                      uint32_t index,
                                                      const gm_native_gfx_viewport_t *vp) {
    if (!enc || !vp || index >= GM_NATIVE_MAX_VIEWPORTS)
        return false;

    const float xscale = vp->width * 0.5f;
    const float xoffset = vp->origin_x + vp->width * 0.5f;
    const float yscale = vp->y_flip ? (-vp->height * 0.5f) : (vp->height * 0.5f);
    const float yoffset = vp->origin_y + vp->height * 0.5f;
    const float zscale = vp->zfar - vp->znear;
    const float zoffset = vp->znear;
    const float zmin = (vp->znear < vp->zfar) ? vp->znear : vp->zfar;
    const float zmax = (vp->znear > vp->zfar) ? vp->znear : vp->zfar;

    const uint32_t regs[8] = {
        gm_native_f32_to_u32(xscale),
        gm_native_f32_to_u32(xoffset),
        gm_native_f32_to_u32(yscale),
        gm_native_f32_to_u32(yoffset),
        gm_native_f32_to_u32(zscale),
        gm_native_f32_to_u32(zoffset),
        gm_native_f32_to_u32(zmin),
        gm_native_f32_to_u32(zmax),
    };
    const uint32_t base = GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE + index * GM_NATIVE_PA_CL_VPORT_STRIDE;
    enc->viewports[index] = *vp;
    enc->viewport_set_mask |= 1u << index;

    return gm_native_gfx_set_ctx_reg_block(enc, base, regs, 8u) &&
           gm_native_gfx_emit_guard_band(enc) &&
           (!(enc->scissor_set_mask & (1u << index)) || gm_native_gfx_emit_effective_scissor(enc, index));
}

#define GM_NATIVE_GFX_VPORT_PRIME_REG_DWORDS  (GM_NATIVE_MAX_VIEWPORTS * 8u)
#define GM_NATIVE_GFX_VPORT_PRIME_PKT_DWORDS  (GM_NATIVE_GFX_VPORT_PRIME_REG_DWORDS + 2u)

static inline bool gm_native_gfx_vport_prime_enabled_env(const char *env) {
    return !(env && env[0] == '1' && env[1] == '\0');
}

static inline bool gm_native_gfx_vport_prime_enabled(void) {
    return gm_native_gfx_vport_prime_enabled_env(getenv("GARNET_NATIVE_NO_VPORT_PRIME"));
}

/* Prime all 16 GFX12 viewport context registers (PA_CL_VPORT_XSCALE 0x2843C,
 * 16 * 8 = 128 dwords -> 130 dwords with SET_CONTEXT_REG header) with neutral
 * defaults after GFXOFF wake so uninitialized viewport slots never hold stale
 * or NaN silicon state. */
static inline bool gm_native_gfx_emit_vport_prime(gm_native_gfx_encoder_t *enc) {
    if (!enc || !enc->chain)
        return false;
    if (enc->batch_depth > 0u) {
        if (!gm_native_gfx_encoder_flush_pending(enc))
            return false;
    }
    uint32_t vals[GM_NATIVE_GFX_VPORT_PRIME_REG_DWORDS];
    const uint32_t f_one = gm_native_f32_to_u32(1.0f);
    const uint32_t f_zero = gm_native_f32_to_u32(0.0f);
    for (uint32_t i = 0u; i < GM_NATIVE_MAX_VIEWPORTS; ++i) {
        const uint32_t base = i * 8u;
        vals[base + 0u] = f_one;  /* XSCALE  = 1.0f */
        vals[base + 1u] = f_zero; /* XOFFSET = 0.0f */
        vals[base + 2u] = f_one;  /* YSCALE  = 1.0f */
        vals[base + 3u] = f_zero; /* YOFFSET = 0.0f */
        vals[base + 4u] = f_one;  /* ZSCALE  = 1.0f */
        vals[base + 5u] = f_zero; /* ZOFFSET = 0.0f */
        vals[base + 6u] = f_zero; /* ZMIN    = 0.0f */
        vals[base + 7u] = f_one;  /* ZMAX    = 1.0f */
    }
    const uint32_t saved_batch_depth = enc->batch_depth;
    enc->batch_depth = 0u;
    const bool ok = gm_native_gfx_set_ctx_reg_block(
        enc, GM_NATIVE_R_02843C_PA_CL_VPORT_XSCALE, vals,
        GM_NATIVE_GFX_VPORT_PRIME_REG_DWORDS);
    enc->batch_depth = saved_batch_depth;
    return ok;
}

static inline bool gm_native_gfx_encoder_set_scissor(gm_native_gfx_encoder_t *enc,
                                                     uint32_t index,
                                                     const gm_native_gfx_scissor_t *sc) {
    if (!enc || !sc || index >= GM_NATIVE_MAX_VIEWPORTS)
        return false;
    enc->scissors[index] = *sc;
    enc->scissor_set_mask |= 1u << index;
    return gm_native_gfx_emit_effective_scissor(enc, index);
}

static inline bool gm_native_gfx_encoder_set_screen_scissor(gm_native_gfx_encoder_t *enc,
                                                            const gm_native_gfx_scissor_t *sc) {
    if (!enc || !sc)
        return false;
    uint32_t win_pair[2];
    gm_native_gfx_encode_scissor_pair(sc, &win_pair[0], &win_pair[1]);

    /* PA_SC_SCREEN_SCISSOR_BR is exclusive (x+w, y+h) while WINDOW/VPORT_SCISSOR_BR are inclusive. */
    uint32_t scr_pair[2];
    if (sc->width == 0u || sc->height == 0u) {
        scr_pair[0] = 0u;
        scr_pair[1] = 0u;
    } else {
        const uint32_t minx = (sc->x > 65535u) ? 65535u : sc->x;
        const uint32_t miny = (sc->y > 65535u) ? 65535u : sc->y;
        const uint64_t endx = (uint64_t)sc->x + (uint64_t)sc->width;
        const uint64_t endy = (uint64_t)sc->y + (uint64_t)sc->height;
        const uint32_t brx = (endx > 65535ull) ? 65535u : (uint32_t)endx;
        const uint32_t bry = (endy > 65535ull) ? 65535u : (uint32_t)endy;
        scr_pair[0] = (minx & 0xFFFFu) | ((miny & 0xFFFFu) << 16);
        scr_pair[1] = (brx & 0xFFFFu) | ((bry & 0xFFFFu) << 16);
    }
    gm_native_gfx_encoder_begin_batch(enc);
    bool ok = gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028180_PA_SC_SCREEN_SCISSOR_TL, scr_pair, 2u) &&
              gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028204_PA_SC_WINDOW_SCISSOR_TL, win_pair, 2u);
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

/* 2. Metal Graphics Semantics (PA_SU_SC_MODE_CNTL, PA_CL_CLIP_CNTL, PA_CL_VS_OUT_CNTL, Point/Line) */
static inline bool gm_native_gfx_encoder_set_raster_state(gm_native_gfx_encoder_t *enc,
                                                          const gm_native_gfx_raster_state_t *rs) {
    if (!enc || !rs)
        return false;
    gm_native_gfx_encoder_begin_batch(enc);

    /* PA_SU_SC_MODE_CNTL: keep VTX_WINDOW_OFFSET_ENABLE=0 (matches RADV GFX12).
     * Y-flip inverts screen-space winding (CCW in NDC -> CW in screen). */
    uint32_t sc_mode = 0u;
    if (rs->cull_mode == GM_NATIVE_CULL_FRONT)
        sc_mode |= GM_NATIVE_PA_SU_SC_CULL_FRONT;
    else if (rs->cull_mode == GM_NATIVE_CULL_BACK)
        sc_mode |= GM_NATIVE_PA_SU_SC_CULL_BACK;

    const bool screen_cw_is_front = rs->y_flip
                                        ? (rs->front_face == GM_NATIVE_WINDING_CCW)
                                        : (rs->front_face == GM_NATIVE_WINDING_CW);
    if (screen_cw_is_front)
        sc_mode |= GM_NATIVE_PA_SU_SC_FACE_CW;

    const gm_native_fill_mode_t front = rs->fill_mode;
    const gm_native_fill_mode_t back = rs->split_fill_mode ? rs->fill_mode_back : front;
    if (front == GM_NATIVE_FILL_LINES || back == GM_NATIVE_FILL_LINES)
        sc_mode |= GM_NATIVE_PA_SU_SC_POLY_MODE_DUAL;
    sc_mode |= GM_NATIVE_PA_SU_SC_POLYMODE_FRONT(front == GM_NATIVE_FILL_LINES
                                                     ? GM_NATIVE_POLYMODE_PTYPE_LINES
                                                     : GM_NATIVE_POLYMODE_PTYPE_TRIANGLES) |
               GM_NATIVE_PA_SU_SC_POLYMODE_BACK(back == GM_NATIVE_FILL_LINES
                                                    ? GM_NATIVE_POLYMODE_PTYPE_LINES
                                                    : GM_NATIVE_POLYMODE_PTYPE_TRIANGLES);

    if (rs->provoking_vertex == GM_NATIVE_PROVOKING_LAST)
        sc_mode |= GM_NATIVE_PA_SU_SC_PROVOKING_VTX_LAST;

    if (rs->depth_bias_enable) {
        sc_mode |= GM_NATIVE_PA_SU_SC_POLY_OFFSET_FRONT_EN |
                   GM_NATIVE_PA_SU_SC_POLY_OFFSET_BACK_EN |
                   GM_NATIVE_PA_SU_SC_POLY_OFFSET_PARA_EN;
    }

    /* PA_CL_CLIP_CNTL: Metal [0,1] Z (DX_CLIP_SPACE_DEF=1) + depth clip/clamp.
     * Keep VTE_VPORT_PROVOKE_DISABLE=0 so single-draw multi-viewport / layered primitives
     * select their viewport and RT array index from the provoking vertex in draw order. */
    uint32_t clip_cntl = GM_NATIVE_PA_CL_CLIP_DX_CLIP_SPACE_DEF |
                         GM_NATIVE_PA_CL_CLIP_DX_LINEAR_ATTR_CLIP_ENA;
    if (rs->y_flip)
        clip_cntl |= GM_NATIVE_PA_CL_CLIP_PS_UCP_Y_SCALE_NEG;
    if (rs->depth_clip_mode == GM_NATIVE_DEPTH_CLAMP) {
        clip_cntl |= GM_NATIVE_PA_CL_CLIP_ZCLIP_NEAR_DISABLE |
                     GM_NATIVE_PA_CL_CLIP_ZCLIP_FAR_DISABLE;
    }
    if (rs->rasterizer_discard)
        clip_cntl |= GM_NATIVE_PA_CL_CLIP_DX_RAST_KILL;

    /* PA_CL_VTE_CNTL */
    const uint32_t vte_cntl = rs->viewport_transform_disabled
                                  ? GM_NATIVE_PA_CL_VTE_VTX_W0_FMT | (1u << 8) | (1u << 9) /* XY_FMT, Z_FMT */
                                  : GM_NATIVE_PA_CL_VTE_DEFAULT_3D;

    /* PA_CL_VS_OUT_CNTL: clip/cull distances, point size, RT/viewport array index, VRS export */
    uint32_t vs_out = rs->linked_vs_out_cntl
                          ? rs->linked_vs_out_cntl
                          : (GM_NATIVE_PA_CL_VS_OUT_CLIP_DIST_MASK(rs->clip_distance_mask) |
                             GM_NATIVE_PA_CL_VS_OUT_CULL_DIST_MASK(rs->cull_distance_mask));
    if (rs->vs_writes_point_size)
        vs_out |= GM_NATIVE_PA_CL_VS_OUT_USE_VTX_POINT_SIZE |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_VEC_ENA |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_SIDE_BUS_ENA;
    if (rs->vs_writes_rt_index)
        vs_out |= GM_NATIVE_PA_CL_VS_OUT_USE_VTX_RT_INDX |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_VEC_ENA |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_SIDE_BUS_ENA;
    if (rs->vs_writes_viewport_index)
        vs_out |= GM_NATIVE_PA_CL_VS_OUT_USE_VTX_VP_INDX |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_VEC_ENA |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_SIDE_BUS_ENA;
    if (rs->vs_writes_vrs_rate)
        vs_out |= GM_NATIVE_PA_CL_VS_OUT_USE_VTX_VRS_RATE |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_VEC_ENA |
                  GM_NATIVE_PA_CL_VS_OUT_MISC_SIDE_BUS_ENA;
    if ((rs->clip_distance_mask & 0x0Fu) != 0u || (rs->cull_distance_mask & 0x0Fu) != 0u)
        vs_out |= GM_NATIVE_PA_CL_VS_OUT_CCDIST0_VEC_ENA;
    if ((rs->clip_distance_mask & 0xF0u) != 0u || (rs->cull_distance_mask & 0xF0u) != 0u)
        vs_out |= GM_NATIVE_PA_CL_VS_OUT_CCDIST1_VEC_ENA;

    const uint32_t clip_seq[4] = { clip_cntl, vte_cntl, vs_out, sc_mode };
    if (!gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028810_PA_CL_CLIP_CNTL, clip_seq, 4u)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028064_DB_VIEWPORT_CONTROL,
                                   rs->depth_clip_mode == GM_NATIVE_DEPTH_CLAMP ? 0u : 1u)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    if (rs->depth_bias_enable) {
        /* Same packing as the hardware D3D rule: slope in 1/16 units, constant in depth LSBs. */
        const float values[5] = {rs->depth_bias_clamp, rs->depth_bias_slope * 16.0f,
                                 rs->depth_bias_constant, rs->depth_bias_slope * 16.0f,
                                 rs->depth_bias_constant};
        uint32_t bias_seq[6];
        bias_seq[0] = rs->depth_bias_unorm16 ? (uint32_t)(uint8_t)-16
                                             : (uint32_t)(uint8_t)-23 | (1u << 8); /* float Z */
        memcpy(&bias_seq[1], values, sizeof(values));
        if (!gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028B78_PA_SU_POLY_OFFSET_DB_FMT_CNTL,
                                           bias_seq, 6u)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    }

    /* Point size / min-max & line width / diamond exit rule */
    const uint32_t pt_sz = gm_native_gfx_px_to_12_4_half(rs->point_size_px > 0.0f ? rs->point_size_px : 1.0f);
    const uint32_t pt_min = gm_native_gfx_px_to_12_4_half(rs->point_size_min_px > 0.0f ? rs->point_size_min_px : 1.0f);
    const uint32_t pt_max = gm_native_gfx_px_to_12_4_half(rs->point_size_max_px > 0.0f ? rs->point_size_max_px : GM_NATIVE_MAX_POINT_SIZE_PX);
    const uint32_t line_w = gm_native_gfx_px_to_12_4_half(rs->line_width_px > 0.0f ? rs->line_width_px : 1.0f);

    const uint32_t pt_line_seq[3] = {
        (pt_sz & 0xFFFFu) | ((pt_sz & 0xFFFFu) << 16),
        (pt_min & 0xFFFFu) | ((pt_max & 0xFFFFu) << 16),
        line_w & 0xFFFFu
    };
    if (!gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028A00_PA_SU_POINT_SIZE, pt_line_seq, 3u)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    uint32_t sc_line = 0u;
    if (rs->line_diamond_exit)
        sc_line |= GM_NATIVE_PA_SC_LINE_DX10_DIAMOND_TEST_ENA;
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BDC_PA_SC_LINE_CNTL, sc_line)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    /* SPI_INTERP_CONTROL_0: Metal [[point_coord]] uses top-left (0,0) -> PNT_SPRITE_TOP_1=0. */
    uint32_t interp0 = GM_NATIVE_SPI_INTERP_FLAT_SHADE_ENA;
    if (rs->point_sprite_enable) {
        interp0 |= GM_NATIVE_SPI_INTERP_PNT_SPRITE_ENA |
                   GM_NATIVE_SPI_INTERP_PNT_OVRD_X(GM_NATIVE_SPI_PNT_SEL_S) |
                   GM_NATIVE_SPI_INTERP_PNT_OVRD_Y(GM_NATIVE_SPI_PNT_SEL_T) |
                   GM_NATIVE_SPI_INTERP_PNT_OVRD_Z(GM_NATIVE_SPI_PNT_SEL_0) |
                   GM_NATIVE_SPI_INTERP_PNT_OVRD_W(GM_NATIVE_SPI_PNT_SEL_1);
    }
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028644_SPI_INTERP_CONTROL_0, interp0)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    /* Enable user viewport scissor intersection + ALTERNATE_RBS_PER_TILE (0x22),
     * plus MSAA_ENABLE (bit 0) whenever active sample_count > 1. */
    const uint32_t sc_mode0 = GM_NATIVE_PA_SC_MODE0_VPORT_SCISSOR_EN |
                              GM_NATIVE_PA_SC_MODE0_ALT_RBS_PER_TILE |
                              (enc->pass_msaa_enable ? GM_NATIVE_PA_SC_MODE0_MSAA_EN : 0u);
    const bool ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0, sc_mode0);
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

/* 3. Depth / Stencil Attachment & State + GFX12 HiZ FULL_REZ Workaround */
static inline bool gm_native_gfx_emit_mode_cntl_1(gm_native_gfx_encoder_t *enc) {
    if (!enc)
        return false;
    /* Mesa 27 radv_cmd_buffer.c:4954: WALK_ALIGN8_PRIM_FITS_ST = !gfx12_has_hiz. */
    const uint32_t sc_mode1 =
        enc->pass_has_hiz
            ? (GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT & ~GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST)
            : GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT;
    return gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1, sc_mode1);
}

static inline bool gm_native_gfx_apply_hiz_wa_if_needed(gm_native_gfx_encoder_t *enc) {
    if (!enc || !enc->pass_has_hiz)
        return true;

    /* Internal meta clear/blit ops keep HiZ enabled so HiZ stays in sync. */
    if (enc->pass_hiz_is_meta_op) {
        gm_native_gfx_encoder_begin_batch(enc);
        const bool ok =
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, enc->pass_hiz_info_base) &&
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BC0_PA_SC_HISZ_RENDER_OVERRIDE,
                                      GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_OFF);
        if (ok)
            enc->pass_hiz_info_active = true;
        return gm_native_gfx_encoder_end_batch(enc) && ok;
    }

    const bool depth_and_stencil =
        enc->pass_has_stencil_plane && enc->pass_depth_enabled && enc->pass_stencil_enabled;
    const uint32_t disabled_hiz = enc->pass_hiz_info_base & ~GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE;

    /*
     * Mesa 27 GFX12 FULL_REZ path with GPU 4-byte hiz_metadata_va:
     *   1. Flush pending batched writes so COND_EXEC dword count is exact.
     *   2. Transiently disable HiZ (and switch EARLY_Z_THEN_LATE_Z -> EARLY_Z_THEN_RE_Z).
     *   3. If depth+stencil are both active: invalidate hiz_metadata_va (0) on depth write.
     *      Else: emit CP_COND_EXEC(hiz_metadata_va, block_dw) to conditionally restore HiZ
     *      (and EARLY_Z_THEN_LATE_Z) on GPU when metadata is valid.
     *   4. Invalidate shadow cache entries for transient/predicated registers.
     */
    if (enc->wa.hiz_wa == GM_NATIVE_GFX12_HIZ_WA_FULL_REZ && enc->pass_hiz_meta_va != 0ull) {
        if (!gm_native_gfx_encoder_flush_pending(enc))
            return false;

        const bool force_rez =
            !enc->pass_late_z &&
            ((enc->pass_db_shader_control & GM_NATIVE_DB_SC_Z_ORDER(3u)) ==
             GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_LATE_Z));
        const uint32_t rez_db_sc =
            (enc->pass_db_shader_control & ~GM_NATIVE_DB_SC_Z_ORDER(3u)) |
            GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_RE_Z);
        const uint32_t block_dw = force_rez ? 6u : 3u;

        if (!gm_native_gfx_ib_reserve(enc->chain, block_dw))
            return false;
        if (!gm_native_gfx_emit_set_ctx_reg(enc->chain, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, disabled_hiz))
            return false;
        if (force_rez &&
            !gm_native_gfx_emit_set_ctx_reg(enc->chain, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, rez_db_sc)) {
            return false;
        }
        enc->ctx_reg_writes += force_rez ? 2u : 1u;

        if (depth_and_stencil) {
            enc->hiz_wa_overrides++;
            enc->pass_hiz_info_active = false;
            if (enc->pass_depth_write_enable) {
                if (!gm_native_gfx_emit_write_data_u32(enc->chain,
                                                       GM_NATIVE_WRITE_DATA_ENGINE_PFP,
                                                       enc->pass_hiz_meta_va, 0u)) {
                    return false;
                }
                enc->hiz_invalidations_emitted++;
            }
        } else {
            if (!gm_native_gfx_emit_cond_exec(enc->chain, enc->pass_hiz_meta_va, block_dw))
                return false;
            if (!gm_native_gfx_emit_set_ctx_reg(enc->chain, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO,
                                                enc->pass_hiz_info_base)) {
                return false;
            }
            if (force_rez &&
                !gm_native_gfx_emit_set_ctx_reg(enc->chain, GM_NATIVE_R_02806C_DB_SHADER_CONTROL,
                                                enc->pass_db_shader_control)) {
                return false;
            }
            enc->cond_exec_emitted++;
            enc->pass_hiz_info_active = true;
        }

        gm_native_gfx_invalidate_shadow_ctx(enc, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO);
        if (force_rez)
            gm_native_gfx_invalidate_shadow_ctx(enc, GM_NATIVE_R_02806C_DB_SHADER_CONTROL);
        return !enc->chain->overflowed;
    }

    gm_native_gfx_encoder_begin_batch(enc);
    bool ok = true;
    if ((enc->wa.hiz_wa == GM_NATIVE_GFX12_HIZ_WA_FULL ||
         enc->wa.hiz_wa == GM_NATIVE_GFX12_HIZ_WA_FULL_REZ) &&
        depth_and_stencil) {
        /*
         * GFX12 full HiZ workaround: conservatively disable HiZ surface when
         * both depth and stencil are simultaneously enabled on a HiZ target.
         */
        ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, disabled_hiz) &&
             gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BC0_PA_SC_HISZ_RENDER_OVERRIDE,
                                       GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_DISABLE);
        if (ok) {
            enc->hiz_wa_overrides++;
            enc->pass_hiz_info_active = false;
        }
    } else {
        ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, enc->pass_hiz_info_base) &&
             gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BC0_PA_SC_HISZ_RENDER_OVERRIDE,
                                       GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_OFF);
        if (ok)
            enc->pass_hiz_info_active = true;
    }
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

static inline uint64_t gm_native_gfx12_swizzle_align_mask(uint32_t swizzle_mode) {
    if (swizzle_mode >= 4u) return 0x3FFFFull; /* SW_256KB_2D: 256 KiB */
    if (swizzle_mode == 3u) return 0xFFFFull;  /* SW_64KB_2D:  64 KiB */
    if (swizzle_mode == 2u) return 0xFFFull;   /* SW_4KB_2D:    4 KiB */
    if (swizzle_mode == 1u) return 0xFFull;    /* SW_256B_2D:  256 B */
    return 0ull;                               /* Linear */
}

static inline bool gm_native_gfx_encoder_set_depth_target(gm_native_gfx_encoder_t *enc,
                                                          const gm_native_gfx_depth_target_t *dt) {
    if (!enc)
        return false;

    if (!dt || dt->format == GM_NATIVE_FMT_INVALID ||
        (dt->z_gpu_va == 0ull && dt->stencil_gpu_va == 0ull)) {
        enc->pass_has_hiz = false;
        enc->pass_has_stencil_plane = false;
        enc->pass_hiz_info_active = false;
        enc->pass_hiz_is_meta_op = false;
        enc->pass_hiz_info_base = 0u;
        enc->pass_hiz_size_xy = 0u;
        enc->pass_hiz_gpu_va = 0ull;
        enc->pass_hiz_meta_va = 0ull;
        enc->binning.has_ds_target = false;
        enc->binning.dirty = true;
        gm_native_gfx_encoder_begin_batch(enc);
        const uint32_t inv[2] = { 0u, GM_NATIVE_DB_STENCIL_INFO_TILE_DISABLE };
        const bool ok =
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028010_DB_RENDER_OVERRIDE2,
                                      GM_NATIVE_DB_RENDER_OVERRIDE2_CENTROID_MODE_1) &&
            gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028018_DB_Z_INFO, inv, 2u) &&
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, 0u) &&
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B98_PA_SC_HIS_INFO, 0u) &&
            gm_native_gfx_emit_mode_cntl_1(enc);
        return gm_native_gfx_encoder_end_batch(enc) && ok;
    }

    if ((dt->z_gpu_va != 0ull && !gm_native_va_is_canonical_48(dt->z_gpu_va)) ||
        (dt->stencil_gpu_va != 0ull && !gm_native_va_is_canonical_48(dt->stencil_gpu_va)) ||
        dt->width == 0u || dt->height == 0u) {
        return false;
    }
    if (dt->z_swizzle_mode != 0u && dt->z_gpu_va != 0ull &&
        (dt->z_gpu_va & gm_native_gfx12_swizzle_align_mask(dt->z_swizzle_mode)) != 0ull)
        return false;
    /* A stencil plane starts on a swizzle block: 256 B, 4 KiB, 64 KiB, or 256 KiB by its mode. */
    if (dt->s_swizzle_mode != 0u && dt->stencil_gpu_va != 0ull &&
        (dt->stencil_gpu_va & gm_native_gfx12_swizzle_align_mask(dt->s_swizzle_mode)) != 0ull)
        return false;

    uint32_t z_fmt = GM_NATIVE_DB_Z_FMT_INVALID;
    uint32_t s_fmt = GM_NATIVE_DB_STENCIL_FMT_INVALID;
    switch (dt->format) {
    case GM_NATIVE_FMT_DEPTH16_UNORM:
        z_fmt = GM_NATIVE_DB_Z_FMT_16;
        break;
    case GM_NATIVE_FMT_DEPTH32_FLOAT:
        z_fmt = GM_NATIVE_DB_Z_FMT_32_FLOAT;
        break;
    case GM_NATIVE_FMT_STENCIL8:
        s_fmt = GM_NATIVE_DB_STENCIL_FMT_8;
        break;
    case GM_NATIVE_FMT_DEPTH32F_S8:
        z_fmt = GM_NATIVE_DB_Z_FMT_32_FLOAT;
        s_fmt = GM_NATIVE_DB_STENCIL_FMT_8;
        break;
    default:
        return false;
    }
    /* A stencil plane of its own texture comes with a depth format without stencil. */
    if (dt->stencil_gpu_va != 0ull) s_fmt = GM_NATIVE_DB_STENCIL_FMT_8;
    enc->binning.has_ds_target = true;
    enc->binning.has_depth_plane = z_fmt != GM_NATIVE_DB_Z_FMT_INVALID;
    enc->binning.has_stencil_plane = s_fmt != GM_NATIVE_DB_STENCIL_FMT_INVALID;
    enc->binning.ds_samples = dt->sample_count > 1u ? dt->sample_count : 1u;
    enc->binning.dirty = true;

    /* Validate HiZ surface & apply hardware guards (GARNET_NATIVE_HIZ=0, chip_rev==0). */
    const bool want_hiz = dt->hiz_enabled && enc->enable_hiz && !enc->wa.is_chip_rev_0 &&
                          (z_fmt != GM_NATIVE_DB_Z_FMT_INVALID);
    bool use_hiz = false;
    if (want_hiz && dt->hiz_gpu_va != 0ull) {
        if (!gm_native_va_is_canonical_48(dt->hiz_gpu_va) || (dt->hiz_gpu_va & 0xFFull) != 0ull)
            return false; /* PA_SC_HIZ_BASE encodes 256-byte units */
        if (dt->hiz_swizzle_mode != 0u &&
            (dt->hiz_gpu_va & gm_native_gfx12_swizzle_align_mask(dt->hiz_swizzle_mode)) != 0ull)
            return false;
        if (dt->hiz_metadata_va != 0ull &&
            (!gm_native_va_is_canonical_48(dt->hiz_metadata_va) || (dt->hiz_metadata_va & 3ull) != 0ull)) {
            return false; /* COND_EXEC / WRITE_DATA require 4B-aligned canonical VA */
        }
        if (dt->hiz_width_in_tiles == 0u || dt->hiz_height_in_tiles == 0u ||
            dt->hiz_width_in_tiles > 8192u || dt->hiz_height_in_tiles > 8192u) {
            return false;
        }
        use_hiz = true;
    }

    const uint32_t samples_log2 = gm_native_gfx_encode_samples_log2(dt->sample_count);
    /* Mesa 27 ac_descriptors.c:1239-1262: GFX12 does NOT set DB_Z_INFO.TILE_SURFACE_ENABLE
     * (that is HTILE on GFX9-11/13); GFX12 uses separate PA_SC_HIZ_INFO.SURFACE_ENABLE. */
    const uint32_t z_info = GM_NATIVE_DB_Z_INFO_FORMAT(z_fmt) |
                            GM_NATIVE_DB_Z_INFO_NUM_SAMPLES(samples_log2) |
                            GM_NATIVE_DB_Z_INFO_SW_MODE(dt->z_swizzle_mode) |
                            GM_NATIVE_DB_Z_INFO_MAXMIP(dt->max_mip);

    /* Mesa 27 ac_descriptors.c:1252: GFX12 disables HiS unconditionally. */
    const uint32_t s_info = GM_NATIVE_DB_STENCIL_INFO_FORMAT(s_fmt) |
                            GM_NATIVE_DB_STENCIL_INFO_SW_MODE(dt->s_swizzle_mode) |
                            GM_NATIVE_DB_STENCIL_INFO_TILE_DISABLE;

    uint32_t render_cntl = 0u;
    if (dt->z_compress_disable)
        render_cntl |= GM_NATIVE_DB_RC_DEPTH_COMPRESS_DIS;
    if (dt->s_compress_disable)
        render_cntl |= GM_NATIVE_DB_RC_STENCIL_COMPRESS_DIS;

    enc->pass_db_render_cntl_base = render_cntl;
    gm_native_gfx_encoder_begin_batch(enc);
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028000_DB_RENDER_CONTROL, render_cntl)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    const uint32_t depth_view = (dt->slice_start & 0x3FFFu) | ((dt->slice_max & 0x3FFFu) << 16);
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028004_DB_DEPTH_VIEW, depth_view)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028008_DB_DEPTH_VIEW1, (dt->mip_level & 0x1Fu) << 26)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }
    const uint32_t render_override = GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ;
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_02800C_DB_RENDER_OVERRIDE, render_override)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    const uint32_t size_xy = ((dt->width - 1u) & 0xFFFFu) | (((dt->height - 1u) & 0xFFFFu) << 16);
    const uint32_t z_seq[11] = {
        size_xy,                                                /* 0x028014 DB_DEPTH_SIZE_XY */
        z_info,                                                 /* 0x028018 DB_Z_INFO */
        s_info,                                                 /* 0x02801C DB_STENCIL_INFO */
        (uint32_t)((dt->z_gpu_va >> 8) & 0xFFFFFFFFu),          /* 0x028020 DB_Z_READ_BASE */
        (uint32_t)((dt->z_gpu_va >> 40) & 0xFFu),               /* 0x028024 DB_Z_READ_BASE_HI */
        (uint32_t)((dt->z_gpu_va >> 8) & 0xFFFFFFFFu),          /* 0x028028 DB_Z_WRITE_BASE */
        (uint32_t)((dt->z_gpu_va >> 40) & 0xFFu),               /* 0x02802C DB_Z_WRITE_BASE_HI */
        (uint32_t)((dt->stencil_gpu_va >> 8) & 0xFFFFFFFFu),    /* 0x028030 DB_STENCIL_READ_BASE */
        (uint32_t)((dt->stencil_gpu_va >> 40) & 0xFFu),         /* 0x028034 DB_STENCIL_READ_BASE_HI */
        (uint32_t)((dt->stencil_gpu_va >> 8) & 0xFFFFFFFFu),    /* 0x028038 DB_STENCIL_WRITE_BASE */
        (uint32_t)((dt->stencil_gpu_va >> 40) & 0xFFu),         /* 0x02803C DB_STENCIL_WRITE_BASE_HI */
    };
    if (!gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028014_DB_DEPTH_SIZE_XY, z_seq, 11u)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    enc->pass_has_hiz = use_hiz;
    enc->pass_has_stencil_plane = (s_fmt != GM_NATIVE_DB_STENCIL_FMT_INVALID);
    enc->pass_hiz_is_meta_op = use_hiz && dt->hiz_is_meta_op;
    enc->pass_hiz_gpu_va = use_hiz ? dt->hiz_gpu_va : 0ull;
    enc->pass_hiz_meta_va = use_hiz ? dt->hiz_metadata_va : 0ull;
    enc->pass_hiz_size_xy = use_hiz
                                ? GM_NATIVE_PA_SC_HIZ_SIZE_XY(dt->hiz_width_in_tiles,
                                                              dt->hiz_height_in_tiles)
                                : 0u;
    /* Mesa 27 ac_descriptors.c:1259: PA_SC_HIZ_INFO.FORMAT MUST be 0 (UNORM16) even for Z32F! */
    enc->pass_hiz_info_base = use_hiz
                                  ? (GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE |
                                     GM_NATIVE_PA_SC_HIZ_FORMAT(GM_NATIVE_PA_SC_HIZ_FORMAT_UNORM16) |
                                     GM_NATIVE_PA_SC_HIZ_SW_MODE(dt->hiz_swizzle_mode))
                                  : 0u;
    enc->pass_hiz_info_active = use_hiz;

    bool ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B98_PA_SC_HIS_INFO, 0u) &&
              gm_native_gfx_emit_mode_cntl_1(enc);
    if (ok && use_hiz) {
        const uint32_t hiz_regs[3] = {
            (uint32_t)((dt->hiz_gpu_va >> 8) & 0xFFFFFFFFu),
            (uint32_t)((dt->hiz_gpu_va >> 40) & GM_NATIVE_PA_SC_HIZ_BASE_EXT_MASK),
            enc->pass_hiz_size_xy,
        };
        ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, enc->pass_hiz_info_base) &&
             gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028B9C_PA_SC_HIZ_BASE, hiz_regs, 3u);
    } else if (ok) {
        ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, 0u) &&
             gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BC0_PA_SC_HISZ_RENDER_OVERRIDE,
                                       GM_NATIVE_PA_SC_HISZ_FORCE_HIZ_OFF);
    }

    if (ok && use_hiz && (enc->pass_ds_state_set || enc->wa.hiz_wa != GM_NATIVE_GFX12_HIZ_WA_FULL_REZ ||
                          enc->pass_hiz_meta_va == 0ull)) {
        ok = gm_native_gfx_apply_hiz_wa_if_needed(enc);
    }
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

/* The ROP3 byte of a logic operation: bit n of it is the result for source 0xCC and target 0xAA. */
static inline uint32_t gm_native_gfx_rop3(uint8_t raster_op) {
    static const uint8_t kRop3[17] = {
        0xCC,                   /* none: copy */
        0x00, 0xFF, 0xCC, 0x33, /* clear, set, copy, copy inverted */
        0xAA, 0x55, 0x88, 0x77, /* no-op, invert, and, nand */
        0xEE, 0x11, 0x66, 0x99, /* or, nor, xor, equivalence */
        0x44, 0x22, 0xDD, 0xBB, /* and reverse, and inverted, or reverse, or inverted */
    };
    return (uint32_t)kRop3[raster_op <= 16u ? raster_op : 0u] << 16;
}

/* GFX12 DB_RENDER_OVERRIDE: FORCE_STENCIL_VALID is only required for the GFX12 MSAA stencil bug
 * when stencil test is enabled and pass != depth_fail (matching RADV GFX12). */
static inline uint32_t gm_native_gfx_db_render_override(bool msaa_ds,
                                                        const gm_native_gfx_depth_stencil_state_t *ds) {
    const bool force_s_valid =
        msaa_ds && ds != NULL && ds->stencil_enable &&
        ((ds->front_stencil.pass_op != ds->front_stencil.depth_fail_op) ||
         (ds->back_stencil.pass_op != ds->back_stencil.depth_fail_op));
    return GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_READ |
           (force_s_valid ? GM_NATIVE_DB_RENDER_OVERRIDE_FORCE_STENCIL_VALID : 0u);
}

/* GFX12 PA_SC_HISZ_CONTROL mirrors DB_SHADER_CONTROL.CONSERVATIVE_Z_EXPORT (bits 13:14 -> bits 3:4). */
static inline uint32_t gm_native_gfx_pa_sc_hisz_control(uint32_t db_shader_control) {
    return GM_NATIVE_PA_SC_HISZ_CONTROL_MIN_ROUND | (((db_shader_control >> 13u) & 0x3u) << 3u);
}

static inline bool gm_native_gfx_encoder_set_depth_stencil_state(
    gm_native_gfx_encoder_t *enc,
    const gm_native_gfx_depth_stencil_state_t *ds) {
    if (!enc || !ds)
        return false;

    uint32_t depth_cntl = 0u;
    if (ds->depth_test_enable) {
        depth_cntl |= GM_NATIVE_DB_DEPTH_Z_EN | GM_NATIVE_DB_DEPTH_ZFUNC(ds->depth_compare_func);
    } else {
        depth_cntl |= GM_NATIVE_DB_DEPTH_ZFUNC(GM_NATIVE_CMP_ALWAYS);
    }
    if (ds->depth_write_enable)
        depth_cntl |= GM_NATIVE_DB_DEPTH_Z_WRITE_EN;
    if (ds->depth_bounds_enable)
        depth_cntl |= GM_NATIVE_DB_DEPTH_BOUNDS_EN;
    if (ds->stencil_enable) {
        depth_cntl |= GM_NATIVE_DB_DEPTH_STENCIL_EN |
                      GM_NATIVE_DB_DEPTH_BACKFACE_EN |
                      GM_NATIVE_DB_DEPTH_STENCILFUNC(ds->front_stencil.compare_func) |
                      GM_NATIVE_DB_DEPTH_STENCILFUNC_BF(ds->back_stencil.compare_func);
    } else {
        depth_cntl |= GM_NATIVE_DB_DEPTH_STENCILFUNC(GM_NATIVE_CMP_ALWAYS) |
                      GM_NATIVE_DB_DEPTH_STENCILFUNC_BF(GM_NATIVE_CMP_ALWAYS);
    }

    const uint32_t stencil_cntl =
        GM_NATIVE_DB_STENCIL_FAIL(ds->front_stencil.fail_op) |
        GM_NATIVE_DB_STENCIL_ZPASS(ds->front_stencil.pass_op) |
        GM_NATIVE_DB_STENCIL_ZFAIL(ds->front_stencil.depth_fail_op) |
        GM_NATIVE_DB_STENCIL_FAIL_BF(ds->back_stencil.fail_op) |
        GM_NATIVE_DB_STENCIL_ZPASS_BF(ds->back_stencil.pass_op) |
        GM_NATIVE_DB_STENCIL_ZFAIL_BF(ds->back_stencil.depth_fail_op);

    const uint32_t compiler_db_shader_cntl = ds->db_shader_control;
    const bool has_compiler_db_shader_cntl = compiler_db_shader_cntl != 0u;
    uint32_t db_shader_cntl = compiler_db_shader_cntl &
                              GM_NATIVE_DB_SC_CONSERVATIVE_Z_EXPORT(3u);
    if (ds->ps_exports_depth)
        db_shader_cntl |= GM_NATIVE_DB_SC_Z_EXPORT_EN;
    if (ds->ps_exports_stencil)
        db_shader_cntl |= GM_NATIVE_DB_SC_STENCIL_TEST_VAL_EXPORT_EN;
    if (ds->ps_uses_discard)
        db_shader_cntl |= GM_NATIVE_DB_SC_KILL_EN;

    if (ds->ps_exports_sample_mask)
        db_shader_cntl |= GM_NATIVE_DB_SC_MASK_EXPORT_EN;

    /* A shader with side effects may only have them for fragments that pass the depth test's place in
     * the pipeline: after the shader, unless it asks for early tests. Two hardware shortcuts that skip
     * the shader when no attachment can change must be off for it. */
    const bool late_z = ds->ps_exports_depth || ds->ps_exports_stencil ||
                        (ds->ps_writes_memory && !ds->ps_early_fragment_tests);
    const bool shader_after_tests = ds->ps_early_fragment_tests ||
                                    (ds->early_z_enable && !ds->ps_uses_discard);
    if (has_compiler_db_shader_cntl) {
        db_shader_cntl = (db_shader_cntl & ~GM_NATIVE_DB_SC_Z_ORDER(3u)) |
                         (compiler_db_shader_cntl & GM_NATIVE_DB_SC_Z_ORDER(3u));
    } else if (late_z) {
        db_shader_cntl |= GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_LATE_Z);
    } else {
        db_shader_cntl |= GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_LATE_Z);
        if (shader_after_tests)
            db_shader_cntl |= GM_NATIVE_DB_SC_DEPTH_BEFORE_SHADER;
    }
    if (ds->ps_writes_memory)
        db_shader_cntl |= GM_NATIVE_DB_SC_EXEC_ON_HIER_FAIL | GM_NATIVE_DB_SC_EXEC_ON_NOOP;
    if (ds->ps_ordered)
        db_shader_cntl |= GM_NATIVE_DB_SC_PRIMITIVE_ORDERED | GM_NATIVE_DB_SC_OVERRIDE_RATE_EN |
                          GM_NATIVE_DB_SC_OVERRIDE_RATE(ds->ps_ordered_per_sample ? ds->ps_log2_samples : 0u);

    if (!ds->alpha_to_coverage)
        db_shader_cntl |= GM_NATIVE_DB_SC_ALPHA_TO_MASK_DIS;

    /* Alpha-to-Coverage: standard 2x2 dither threshold offsets (0, 2, 2, 0) + OFFSET_ROUND. */
    uint32_t alpha_to_mask = 0u;
    if (ds->alpha_to_coverage) {
        alpha_to_mask = GM_NATIVE_DB_A2M_ENABLE |
                        GM_NATIVE_DB_A2M_OFFSET0(0u) |
                        GM_NATIVE_DB_A2M_OFFSET1(2u) |
                        GM_NATIVE_DB_A2M_OFFSET2(2u) |
                        GM_NATIVE_DB_A2M_OFFSET3(0u) |
                        GM_NATIVE_DB_A2M_OFFSET_ROUND;
    }

    gm_native_gfx_encoder_begin_batch(enc);
    bool ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_02800C_DB_RENDER_OVERRIDE,
                                        gm_native_gfx_db_render_override(enc->pass_msaa_enable, ds));
    ok = ok && gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_02806C_DB_SHADER_CONTROL, db_shader_cntl);
    const uint32_t ds_pair[2] = { depth_cntl, stencil_cntl };
    ok = ok && gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028070_DB_DEPTH_CONTROL, ds_pair, 2u);
    if (ds->depth_bounds_enable) {
        uint32_t bounds[2];
        memcpy(&bounds[0], &ds->depth_bounds_min, sizeof(bounds[0]));
        memcpy(&bounds[1], &ds->depth_bounds_max, sizeof(bounds[1]));
        ok = ok && gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028050_DB_DEPTH_BOUNDS_MIN, bounds, 2u);
    }
    ok = ok && gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_02807C_DB_ALPHA_TO_MASK, alpha_to_mask);

    const uint32_t s_ref = (uint32_t)ds->front_stencil.ref_value |
                           ((uint32_t)ds->back_stencil.ref_value << 8);
    const uint32_t s_read = (uint32_t)ds->front_stencil.read_mask |
                            ((uint32_t)ds->back_stencil.read_mask << 8);
    const uint32_t s_write = (uint32_t)ds->front_stencil.write_mask |
                             ((uint32_t)ds->back_stencil.write_mask << 8);
    ok = ok && gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028088_DB_STENCIL_REF, s_ref);
    const uint32_t mask_pair[2] = { s_read, s_write };
    ok = ok && gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028090_DB_STENCIL_READ_MASK, mask_pair, 2u);
    const uint32_t covered = ~ds->samples_off & 0xFFFFu;
    const uint32_t aa_mask[2] = { covered | (covered << 16), covered | (covered << 16) };
    ok = ok && gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028C38_PA_SC_AA_MASK_X0Y0_X1Y0, aa_mask, 2u);
    if (enc->pass_color_enable_mask != 0u)
        ok = ok && gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028858_CB_COLOR_CONTROL,
                                             GM_NATIVE_CB_CC_MODE_NORMAL | gm_native_gfx_rop3(ds->raster_op));
    if (!ok) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    enc->pass_ds_state_set = true;
    enc->pass_db_shader_control = db_shader_cntl;
    enc->pass_depth_enabled = ds->depth_test_enable || ds->depth_write_enable || ds->depth_bounds_enable;
    enc->pass_depth_write_enable = ds->depth_write_enable;
    enc->pass_stencil_enabled = ds->stencil_enable;
    enc->pass_late_z = late_z;
    enc->binning.db_shader_control = db_shader_cntl;
    enc->binning.depth_test = ds->depth_test_enable;
    enc->binning.stencil_test = ds->stencil_enable;
    enc->binning.dirty = true;
    ok = gm_native_gfx_apply_hiz_wa_if_needed(enc);
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

/* spi_shader_col_format in a pipeline has one nibble per attachment, zero when the shader leaves that
 * attachment unwritten. The pixel shader exports only the written ones, packed to the front, and the
 * hardware waits forever if SPI_SHADER_COL_FORMAT announces an export that never arrives.
 * CB_SHADER_MASK tells it which attachment each packed export belongs to. */
static inline uint32_t gm_native_gfx_pack_col_format(uint32_t col_format) {
    uint32_t packed = 0u, n = 0u;
    for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
        const uint32_t f = (col_format >> (i * 4u)) & 0xFu;
        if (f != 0u)
            packed |= f << (4u * n++);
    }
    return packed;
}

/* The hardware ignores discard, and an ordered shader hangs, without export memory. A pixel shader that
 * exports nothing else therefore announces the empty export the compiler ends it with. CB_SHADER_MASK
 * stays zero, so no attachment is written. */
static inline uint32_t gm_native_gfx_ps_col_format(const gm_native_gfx_pipeline_state_t *pso) {
    if (pso->ps_code_va == 0ull)
        return 0u;
    const uint32_t packed = gm_native_gfx_pack_col_format(pso->spi_shader_col_format);
    if (packed == 0u && pso->spi_shader_z_format == 0u && (pso->ps_uses_discard || pso->ps_ordered))
        return 1u; /* SPI_SHADER_32_R */
    return packed;
}

static inline uint32_t gm_native_gfx_cb_shader_mask(uint32_t col_format) {
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
        const uint32_t f = (col_format >> (i * 4u)) & 0xFu;
        const uint32_t comps = f == 0u ? 0u : f == 1u ? 0x1u : f == 2u ? 0x3u : f == 3u ? 0x9u : 0xFu;
        mask |= comps << (i * 4u);
    }
    return mask;
}

/* 4. Color Targets CB_COLOR0..7 + Dual-Source Blend + Write Masks + Inline DCC */
/* Shared CB blend / SX blend-opt / target+shader mask emitter for pass setup and PSO swaps. */
static inline bool gm_native_gfx_emit_blend_regs(
    gm_native_gfx_encoder_t *enc,
    const gm_native_gfx_blend_state_t *blends,
    uint32_t target_enable_mask,
    bool write_cb_color_cntl,
    uint32_t cb_color_cntl) {
    if (!enc || !blends)
        return false;

    uint32_t target_mask = 0u;
    uint32_t shader_mask = 0u;
    uint32_t blend_regs[GM_NATIVE_MAX_COLOR_TARGETS];
    uint32_t sx_opt_regs[GM_NATIVE_MAX_COLOR_TARGETS];
    bool dual_source = false;

    for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
        if ((target_enable_mask & (1u << i)) != 0u) {
            if (i > 0u && gm_native_gfx_blend_has_src1_factor(&blends[i]))
                return false;
            if (gm_native_gfx_blend_is_dual_source(&blends[i]) &&
                (i != 0u || (target_enable_mask & ~1u) != 0u)) {
                return false;
            }
            const uint32_t wmask = (uint32_t)(blends[i].write_mask & 0xFu);
            target_mask |= (wmask << (i * 4u));
            shader_mask |= (0xFu << (i * 4u));
            blend_regs[i] = gm_native_gfx_encode_blend_control(&blends[i]);
            sx_opt_regs[i] = blends[i].blend_enable ? GM_NATIVE_SX_MRT_BLEND_OPT_NO_OPT
                                                    : GM_NATIVE_SX_MRT_BLEND_OPT_DISABLED;
            if (i == 0u && gm_native_gfx_blend_is_dual_source(&blends[i])) {
                dual_source = true;
                shader_mask |= (0xFu << 4u); /* HW requires OUTPUT1_ENABLE for SRC1 */
            }
        } else {
            blend_regs[i] = 0u;
            sx_opt_regs[i] = GM_NATIVE_SX_MRT_BLEND_OPT_DISABLED;
        }
    }

    if (enc->pso_shader_mask_valid)
        shader_mask = enc->pso_shader_mask;
    const uint32_t cb_global[3] = { target_mask, shader_mask, cb_color_cntl };
    const uint32_t global_cnt = write_cb_color_cntl ? 3u : 2u;
    const bool ok =
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028760_SX_MRT0_BLEND_OPT,
                                      sx_opt_regs, GM_NATIVE_MAX_COLOR_TARGETS) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028780_CB_BLEND0_CONTROL,
                                      blend_regs, GM_NATIVE_MAX_COLOR_TARGETS) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028850_CB_TARGET_MASK,
                                      cb_global, global_cnt);
    if (ok) {
        enc->pass_dual_source_blend = dual_source;
        enc->binning.color_write_mask = target_mask;
        enc->binning.dirty = true;
    }
    return ok;
}

static inline bool gm_native_gfx_encoder_set_blend_states(
    gm_native_gfx_encoder_t *enc,
    const gm_native_gfx_blend_state_t *blends,
    uint32_t target_enable_mask) {
    if (!enc || !blends)
        return false;
    gm_native_gfx_encoder_begin_batch(enc);
    const bool ok = gm_native_gfx_emit_blend_regs(enc, blends, target_enable_mask, false, 0u);
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

/* Per-MRT SX_PS_DOWNCONVERT / SX_BLEND_OPT_EPSILON / SX_BLEND_OPT_CONTROL (verified against
 * Mesa gfx12.json & ac_formats.c):
 * SX_DOWNCONVERT_FORMAT: NO_CONVERSION=0, 32_R=1, 32_A=2, 10_11_11=3, 2_10_10_10=4, 8_8_8_8=5,
 *   5_6_5=6, 1_5_5_5=7, 4_4_4_4=8, 16_16_GR=9, 16_16_AR=10, 9_9_9_E5=11.
 * SX_BLEND_OPT_EPSILON: EXACT=0, 10BIT_FORMAT_0_5=2, 8BIT_FORMAT_0_5=6 (sRGB must keep 0). */
static inline void gm_native_gfx_sx_mrt_params(gm_native_gfx_format_t fmt,
                                               uint32_t *out_dc,
                                               uint32_t *out_eps,
                                               uint32_t *out_opt_ctl) {
    uint32_t dc = 0u, eps = 0u, opt = 0u;
    switch ((uint32_t)fmt) {
    case GM_NATIVE_FMT_RGBA8_UNORM:
    case GM_NATIVE_FMT_BGRA8_UNORM:
    case 72u: /* RGBA8Snorm */
        dc = 5u; eps = 6u; /* SX_RT_EXPORT_8_8_8_8, 8BIT_FORMAT_0_5 */
        break;
    case GM_NATIVE_FMT_RGBA8_SRGB:
    case GM_NATIVE_FMT_BGRA8_SRGB:
        dc = 5u; eps = 0u; /* NUMBER_SRGB must never set blend-opt epsilon */
        break;
    case GM_NATIVE_FMT_A8_UNORM:
        dc = 5u; eps = 6u; opt = 1u; /* MRT_COLOR_OPT_DISABLE (!has_rgb) */
        break;
    case 10u: /* R8Unorm */
    case 12u: /* R8Snorm */
    case 30u: /* RG8Unorm */
    case 32u: /* RG8Snorm */
        dc = 5u; eps = 6u; opt = 2u; /* MRT_ALPHA_OPT_DISABLE (!has_alpha) */
        break;
    case 11u: /* R8Unorm_sRGB */
    case 31u: /* RG8Unorm_sRGB */
        dc = 5u; eps = 0u; opt = 2u; /* SX_RT_EXPORT_8_8_8_8, sRGB keeps eps=0, !has_alpha */
        break;
    case 20u: case 22u: case 23u: case 24u: case 25u: /* R16* */
    case 60u: case 62u: case 63u: case 64u: case 65u: /* RG16* */
        dc = 9u; opt = 2u; /* SX_RT_EXPORT_16_16_GR */
        break;
    case 53u: case 54u: case GM_NATIVE_FMT_R32_FLOAT: /* R32* */
        dc = 1u; opt = 2u; /* SX_RT_EXPORT_32_R */
        break;
    case 92u: /* RG11B10Float */
        dc = 3u; opt = 2u; /* SX_RT_EXPORT_10_11_11 */
        break;
    case 93u: /* RGB9E5Float (GFX12) */
        dc = 11u; opt = 2u; /* SX_RT_EXPORT_9_9_9_E5 */
        break;
    case GM_NATIVE_FMT_RGB10A2_UNORM:
    case GM_NATIVE_FMT_BGR10A2_UNORM:
        /* Compiler exports SPI_SHADER_32_ABGR for RGB10A2_UNORM (not FP16/INT16),
         * so SX downconvert must stay NO_CONVERSION (0) and blend-opt epsilon 0. */
        dc = 0u; eps = 0u;
        break;
    default:
        break;
    }
    if (out_dc) *out_dc = dc;
    if (out_eps) *out_eps = eps;
    if (out_opt_ctl) *out_opt_ctl = opt;
}

static inline bool gm_native_gfx_encoder_set_color_targets(
    gm_native_gfx_encoder_t *enc,
    const gm_native_gfx_color_target_t *targets,
    uint32_t count) {
    if (!enc || count > GM_NATIVE_MAX_COLOR_TARGETS || (count > 0u && !targets))
        return false;

    bool mrt0_dual_source = false;
    for (uint32_t i = 0u; i < count; ++i) {
        if (!targets[i].enabled)
            continue;
        if (i > 0u && gm_native_gfx_blend_has_src1_factor(&targets[i].blend))
            return false;
        if (gm_native_gfx_blend_is_dual_source(&targets[i].blend)) {
            if (i != 0u)
                return false;
            mrt0_dual_source = true;
        }
    }
    if (mrt0_dual_source) {
        for (uint32_t i = 1u; i < count; ++i) {
            if (targets[i].enabled && targets[i].format != GM_NATIVE_FMT_INVALID)
                return false;
        }
    }

    gm_native_gfx_encoder_begin_batch(enc);

    uint32_t target_enable_mask = 0u;
    uint32_t sx_downconvert = 0u;
    uint32_t sx_blend_opt_eps = 0u;
    uint32_t sx_blend_opt_ctl = 0u;
    gm_native_gfx_blend_state_t blends[GM_NATIVE_MAX_COLOR_TARGETS];
    uint32_t info_regs[GM_NATIVE_MAX_COLOR_TARGETS];
    uint32_t base_ext_regs[GM_NATIVE_MAX_COLOR_TARGETS];
    bool any_enabled = false;

    for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
        memset(&blends[i], 0, sizeof(blends[i]));
        info_regs[i] = 0u;
        base_ext_regs[i] = 0u;
    }

    for (uint32_t i = 0u; i < count; ++i) {
        const gm_native_gfx_color_target_t *rt = &targets[i];
        if (!rt->enabled || rt->format == GM_NATIVE_FMT_INVALID)
            continue;
        if (rt->gpu_va == 0ull || !gm_native_va_is_canonical_48(rt->gpu_va) ||
            rt->width == 0u || rt->height == 0u) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
        const bool is_linear = (rt->swizzle_mode == 0u);
        if (!is_linear && (rt->gpu_va & gm_native_gfx12_swizzle_align_mask(rt->swizzle_mode)) != 0ull) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }

        uint32_t cb_info = 0u;
        if (!gm_native_gfx_encode_cb_color_info(rt->format, is_linear, &cb_info)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }

        any_enabled = true;
        target_enable_mask |= (1u << i);
        blends[i] = rt->blend;

        const uint32_t blk_base = GM_NATIVE_R_028C60_CB_COLOR0_BASE + i * GM_NATIVE_CB_COLOR_BLOCK_STRIDE;
        const uint32_t base_lo = (uint32_t)((rt->gpu_va >> 8) & 0xFFFFFFFFu) |
                                 (is_linear ? 0u : (uint32_t)rt->tile_swizzle);
        const uint32_t view = (rt->slice_start & 0x3FFFu) | ((rt->slice_max & 0x3FFFu) << 14);
        const uint32_t view2 = rt->mip_level & 0x1Fu;
        const bool force_dst_alpha_1 = rt->force_dst_alpha_1 ||
                                       gm_native_gfx_format_forces_dst_alpha_1(rt->format);
        const uint32_t attrib = gm_native_gfx_encode_samples_log2(rt->sample_count) |
                                (force_dst_alpha_1 ? (1u << 2) : 0u);
        const uint8_t max_com_blk = rt->has_dcc_max_compressed_block_size
                                        ? (uint8_t)(rt->dcc_max_compressed_block_size & 0x3u)
                                        : GM_NATIVE_CB_FDCC_MAX_COM_128B;
        const uint32_t fdcc = gm_native_gfx_encode_fdcc_control(
            rt->dcc_enable, is_linear, rt->sample_count, max_com_blk, enc->fdcc_mode_override);
        /* GFX12 CB_COLOR0_ATTRIB2.MIP0_WIDTH encodes linear row pitch in pixels (matching Mesa ac_descriptors.c). */
        const uint32_t attrib2_w = (is_linear && rt->linear_pitch_pixels > 0u)
                                       ? rt->linear_pitch_pixels
                                       : rt->width;
        const uint32_t attrib2 = ((rt->height - 1u) & 0xFFFFu) | (((attrib2_w - 1u) & 0xFFFFu) << 16);
        const uint32_t depth_m1 = (rt->depth > 0u) ? (rt->depth - 1u) : 0u;
        const uint32_t res_type = rt->resource_type ? (uint32_t)rt->resource_type
                                                    : (rt->depth > 1u ? 2u : 1u);
        const uint32_t attrib3 = GM_NATIVE_CB_ATTRIB3_MIP0_DEPTH(depth_m1) |
                                 GM_NATIVE_CB_ATTRIB3_SW_MODE(rt->swizzle_mode) |
                                 GM_NATIVE_CB_ATTRIB3_MAX_MIP(rt->max_mip) |
                                 GM_NATIVE_CB_ATTRIB3_RSRC_TYPE(res_type);

        const uint32_t blk_head[5] = { base_lo, view, view2, attrib, fdcc };
        if (!gm_native_gfx_set_ctx_reg_seq(enc, blk_base, blk_head, 5u)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
        const uint32_t blk_tail[2] = { attrib2, attrib3 };
        if (!gm_native_gfx_set_ctx_reg_seq(enc, blk_base + 0x18u, blk_tail, 2u)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }

        base_ext_regs[i] = (uint32_t)((rt->gpu_va >> 40) & 0xFFu);
        info_regs[i] = cb_info;
        uint32_t sx_dc = 0u, sx_eps = 0u, sx_opt = 0u;
        gm_native_gfx_sx_mrt_params(rt->format, &sx_dc, &sx_eps, &sx_opt);
        sx_downconvert |= (sx_dc << (i * 4u));
        sx_blend_opt_eps |= (sx_eps << (i * 4u));
        sx_blend_opt_ctl |= (sx_opt << (i * 4u));
    }

    if (!any_enabled && sx_downconvert == 0u)
        sx_downconvert = 1u; /* Depth-only RB+ fallback: SX_RT_EXPORT_32_R (never clobber 64/128bpp MRT0) */
    const uint32_t sx_regs[3] = { sx_downconvert, sx_blend_opt_eps, sx_blend_opt_ctl };
    const uint32_t cb_color_cntl = (any_enabled ? GM_NATIVE_CB_CC_MODE_NORMAL : GM_NATIVE_CB_CC_MODE_DISABLE) |
                                   GM_NATIVE_CB_CC_ROP3_COPY;
    const bool ok =
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028E40_CB_COLOR0_BASE_EXT,
                                      base_ext_regs, GM_NATIVE_MAX_COLOR_TARGETS) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028EC0_CB_COLOR0_INFO,
                                      info_regs, GM_NATIVE_MAX_COLOR_TARGETS) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028754_SX_PS_DOWNCONVERT, sx_regs, 3u) &&
        gm_native_gfx_emit_blend_regs(enc, blends, target_enable_mask, true, cb_color_cntl);
    if (!gm_native_gfx_encoder_end_batch(enc) || !ok)
        return false;

    enc->pass_color_enable_mask = target_enable_mask;
    for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
        const bool bound = (target_enable_mask & (1u << i)) != 0u;
        enc->binning.color_bytes[i] = bound ? gm_native_cb_format_bytes(info_regs[i] & 0x1Fu) : 0u;
        enc->binning.color_samples[i] = bound ? (uint8_t)targets[i].sample_count : 0u;
    }
    enc->binning.dirty = true;
    return true;
}

static inline bool gm_native_gfx_encoder_set_blend_constants(gm_native_gfx_encoder_t *enc,
                                                             float r, float g, float b, float a) {
    if (!enc)
        return false;
    const uint32_t rgba[4] = {
        gm_native_f32_to_u32(r),
        gm_native_f32_to_u32(g),
        gm_native_f32_to_u32(b),
        gm_native_f32_to_u32(a),
    };
    return gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028414_CB_BLEND_RED, rgba, 4u);
}

/* 4b. MSAA rasterizer / EQAA / standard sample locations (GFX12 silicon ABI). */
static inline uint32_t gm_native_gfx_pack_sample_loc_word(
    int s0x, int s0y, int s1x, int s1y, int s2x, int s2y, int s3x, int s3y) {
    return (uint32_t)(s0x & 0xF) | ((uint32_t)(s0y & 0xF) << 4) |
           ((uint32_t)(s1x & 0xF) << 8) | ((uint32_t)(s1y & 0xF) << 12) |
           ((uint32_t)(s2x & 0xF) << 16) | ((uint32_t)(s2y & 0xF) << 20) |
           ((uint32_t)(s3x & 0xF) << 24) | ((uint32_t)(s3y & 0xF) << 28);
}

/* The standard pattern the registers get without programmed positions, counted like Metal does. */
static inline const float (*gm_native_gfx_default_sample_positions(uint32_t count))[2] {
    static const float k1[1][2] = {{0.5f, 0.5f}};
    static const float k2[2][2] = {{0.75f, 0.75f}, {0.25f, 0.25f}};
    static const float k4[4][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
    static const float k8[8][2] = {{0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f},
                                   {0.3125f, 0.1875f}, {0.1875f, 0.8125f}, {0.0625f, 0.4375f},
                                   {0.6875f, 0.9375f}, {0.9375f, 0.0625f}};
    return count == 1u ? k1 : count == 2u ? k2 : count == 4u ? k4 : count == 8u ? k8 : NULL;
}

/* Metal positions count from the top left corner of the pixel in [0, 1). */
static inline bool gm_native_gfx_sample_positions_init(gm_native_gfx_sample_positions_t *out,
                                                       const float *xy, uint32_t count,
                                                       uint32_t sample_count) {
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (count == 0u)
        return true;
    if (!xy || count != sample_count || count > 8u || (count & (count - 1u)) != 0u)
        return false;
    for (uint32_t i = 0u; i < count * 2u; ++i) {
        if (!(xy[i] >= 0.0f && xy[i] < 1.0f)) /* also rejects NaN */
            return false;
        out->xy[i / 2u][i & 1u] = (int8_t)((int)(xy[i] * 16.0f) - 8);
    }
    out->count = (uint8_t)count;
    return true;
}

/* Samples nearest to the center first; the hardware takes the first covered one as the centroid. */
static inline uint32_t gm_native_gfx_centroid_priority(const gm_native_gfx_sample_positions_t *p) {
    uint32_t order[8] = {0u}, dist[8] = {0u};
    for (uint32_t i = 0u; i < p->count; ++i) {
        const uint32_t d = (uint32_t)(p->xy[i][0] * p->xy[i][0] + p->xy[i][1] * p->xy[i][1]);
        uint32_t at = i;
        for (; at > 0u && dist[at - 1u] > d; --at) {
            dist[at] = dist[at - 1u];
            order[at] = order[at - 1u];
        }
        dist[at] = d;
        order[at] = i;
    }
    uint32_t prio = 0u;
    for (uint32_t i = 0u; i < 8u; ++i)
        prio |= order[i & (p->count - 1u)] << (i * 4u);
    return prio;
}

static inline bool gm_native_gfx_encoder_set_msaa_state_ex(
    gm_native_gfx_encoder_t *enc, uint32_t sample_count, const gm_native_gfx_sample_positions_t *positions) {
    if (!enc)
        return false;
    const bool custom = positions && positions->count != 0u;
    if (custom && positions->count != sample_count)
        return false;
    if (sample_count != 1u && sample_count != 2u && sample_count != 4u && sample_count != 8u)
        return false;

    const uint32_t log_samples = gm_native_gfx_encode_samples_log2(sample_count);
    static const uint32_t max_sample_dist[] = {0u, 4u, 6u, 7u};
    /* Matches Mesa radv_cmd_buffer.c GFX12 PA_SC_AA_CONFIG / DB_EQAA encoding. */
    const uint32_t pa_sc_aa_config =
        (sample_count > 1u) ? (log_samples | (log_samples << 20)) : 0u;
    const uint32_t db_eqaa =
        (1u << 16) | (1u << 20) |
        ((sample_count > 1u) ? ((log_samples << 8) | (log_samples << 12)) : 0u);

    uint32_t locs[2] = { 0u, 0u };
    uint64_t centroid_priority = 0ull;
    if (sample_count == 2u) {
        locs[0] = gm_native_gfx_pack_sample_loc_word(4, 4, -4, -4, 0, 0, 0, 0);
        centroid_priority = 0x1010101010101010ull;
    } else if (sample_count == 4u) {
        locs[0] = gm_native_gfx_pack_sample_loc_word(-2, -6, 6, -2, -6, 2, 2, 6);
        centroid_priority = 0x3210321032103210ull;
    } else if (sample_count == 8u) {
        locs[0] = gm_native_gfx_pack_sample_loc_word(1, -3, -1, 3, 5, 1, -3, -5);
        locs[1] = gm_native_gfx_pack_sample_loc_word(-5, 5, -7, -1, 3, 7, 7, -7);
        centroid_priority = 0x7654321076543210ull;
    }
    uint32_t sample_dist = max_sample_dist[log_samples];
    if (custom) {
        locs[0] = locs[1] = sample_dist = 0u;
        for (uint32_t i = 0u; i < sample_count; ++i) {
            for (uint32_t c = 0u; c < 2u; ++c) {
                const int v = positions->xy[i][c];
                locs[i / 4u] |= ((uint32_t)v & 0xFu) << ((i % 4u) * 8u + c * 4u);
                const uint32_t abs_v = (uint32_t)(v < 0 ? -v : v);
                sample_dist = abs_v > sample_dist ? abs_v : sample_dist;
            }
        }
        centroid_priority = gm_native_gfx_centroid_priority(positions) * 0x100000001ull;
    }
    const uint32_t centroid_regs[2] = {
        (uint32_t)(centroid_priority & 0xFFFFFFFFull),
        (uint32_t)(centroid_priority >> 32),
    };

    enc->pass_msaa_enable = sample_count > 1u || custom;
    const uint32_t sc_mode0 = GM_NATIVE_PA_SC_MODE0_VPORT_SCISSOR_EN |
                              GM_NATIVE_PA_SC_MODE0_ALT_RBS_PER_TILE |
                              (enc->pass_msaa_enable ? GM_NATIVE_PA_SC_MODE0_MSAA_EN : 0u);

    gm_native_gfx_encoder_begin_batch(enc);
    const bool ok =
        gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028A48_PA_SC_MODE_CNTL_0, sc_mode0) &&
        gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG, pa_sc_aa_config) &&
        gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028C5C_PA_SC_SAMPLE_PROPERTIES, sample_dist) &&
        gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028078_DB_EQAA, db_eqaa) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028BF0_PA_SC_CENTROID_PRIORITY_0, centroid_regs, 2u) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028BF8_PA_SC_AA_SAMPLE_LOCS_X0Y0_0, locs, sample_count == 8u ? 2u : 1u) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028C08_PA_SC_AA_SAMPLE_LOCS_X1Y0_0, locs, sample_count == 8u ? 2u : 1u) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028C18_PA_SC_AA_SAMPLE_LOCS_X0Y1_0, locs, sample_count == 8u ? 2u : 1u) &&
        gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028C28_PA_SC_AA_SAMPLE_LOCS_X1Y1_0, locs, sample_count == 8u ? 2u : 1u);
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

static inline bool gm_native_gfx_encoder_set_msaa_state(gm_native_gfx_encoder_t *enc,
                                                        uint32_t sample_count) {
    return gm_native_gfx_encoder_set_msaa_state_ex(enc, sample_count, NULL);
}

/* 5. Graphics Pipeline, Pre-Baked Static PSO PM4 Chunk & User Data SH Registers */
#define GM_NATIVE_PSO_PM4_MAX_DWORDS 192u
#define GM_NATIVE_PSO_MAX_CTX_REGS    64u
#define GM_NATIVE_PSO_MAX_SH_REGS     16u
#define GM_NATIVE_PSO_MAX_UCFG_REGS    4u

typedef struct gm_native_gfx_pso_bake_extra {
    bool     has_cb_shader_mask;
    uint32_t cb_shader_mask;
    bool     has_cb_blend;
    uint32_t cb_blend_control[GM_NATIVE_MAX_COLOR_TARGETS];
    bool     has_db_shader_control;
    uint32_t db_shader_control;
    bool     has_pa_cl_vs_out_cntl;
    uint32_t pa_cl_vs_out_cntl;
} gm_native_gfx_pso_bake_extra_t;

typedef struct gm_native_gfx_pso_pm4_chunk {
    uint32_t dwords[GM_NATIVE_PSO_PM4_MAX_DWORDS];
    uint32_t len_dw;
    uint32_t pairs_pkts;
    uint32_t dwords_saved_vs_unpaired;
    bool     uses_pairs;
    bool     has_ps;
    bool     valid;

    gm_native_reg_pair_t sh_regs[GM_NATIVE_PSO_MAX_SH_REGS];
    uint32_t             sh_reg_count;
    gm_native_reg_pair_t ctx_regs[GM_NATIVE_PSO_MAX_CTX_REGS];
    uint32_t             ctx_reg_count;
    gm_native_reg_pair_t ucfg_regs[GM_NATIVE_PSO_MAX_UCFG_REGS];
    uint32_t             ucfg_reg_count;
    uint32_t             cb_shader_mask;
} gm_native_gfx_pso_pm4_chunk_t;

static inline bool gm_native_gfx_push_reg_pair(gm_native_reg_pair_t *arr,
                                               uint32_t *count,
                                               uint32_t cap,
                                               uint32_t addr,
                                               uint32_t val) {
    if (*count >= cap)
        return false;
    arr[*count].reg_byte_addr = addr;
    arr[*count].value = val;
    (*count)++;
    return true;
}

static inline bool gm_native_gfx_collect_pipeline_regs(const gm_native_gfx_pipeline_state_t *pso,
                                                       const gm_native_gfx_pso_bake_extra_t *extra,
                                                       gm_native_gfx_pso_pm4_chunk_t *out) {
    if (!pso || !out || pso->gs_code_va == 0ull)
        return false;
    if (!gm_native_va_is_canonical_48(pso->gs_code_va) || (pso->gs_code_va & 0xFFull) != 0ull)
        return false;
    const bool has_ps = (pso->ps_code_va != 0ull);
    if (has_ps && (!gm_native_va_is_canonical_48(pso->ps_code_va) || (pso->ps_code_va & 0xFFull) != 0ull))
        return false;

    out->sh_reg_count = 0u;
    out->ctx_reg_count = 0u;
    out->ucfg_reg_count = 0u;
    out->has_ps = has_ps;

#define GM_PUSH_SH(a, v) \
    if (!gm_native_gfx_push_reg_pair(out->sh_regs, &out->sh_reg_count, GM_NATIVE_PSO_MAX_SH_REGS, (a), (v))) return false
#define GM_PUSH_CTX(a, v) \
    if (!gm_native_gfx_push_reg_pair(out->ctx_regs, &out->ctx_reg_count, GM_NATIVE_PSO_MAX_CTX_REGS, (a), (v))) return false
#define GM_PUSH_UCFG(a, v) \
    if (!gm_native_gfx_push_reg_pair(out->ucfg_regs, &out->ucfg_reg_count, GM_NATIVE_PSO_MAX_UCFG_REGS, (a), (v))) return false

    const uint32_t gs_pgm_hi = (uint32_t)((pso->gs_code_va >> 40) & 0xFFu);
    const uint32_t gs_pgm_lo = (uint32_t)((pso->gs_code_va >> 8) & 0xFFFFFFFFu);
    const uint32_t gs_rsrc4 = pso->gs_rsrc4 ? pso->gs_rsrc4 : ((127u << 16) | (1u << 11) | 0x3FFu);
    GM_PUSH_SH(GM_NATIVE_R_00B218_SPI_SHADER_PGM_HI_ES, gs_pgm_hi);
    if (pso->gs_rsrc3 != 0u) {
        GM_PUSH_SH(GM_NATIVE_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, pso->gs_rsrc3);
    }
    GM_PUSH_SH(GM_NATIVE_R_00B220_SPI_SHADER_PGM_RSRC4_GS, gs_rsrc4);
    GM_PUSH_SH(GM_NATIVE_R_00B224_SPI_SHADER_PGM_LO_ES, gs_pgm_lo);
    GM_PUSH_SH(GM_NATIVE_R_00B228_SPI_SHADER_PGM_RSRC1_GS, pso->gs_rsrc1);
    GM_PUSH_SH(GM_NATIVE_R_00B22C_SPI_SHADER_PGM_RSRC2_GS, pso->gs_rsrc2);

    if (has_ps) {
        const uint32_t ps_pgm_lo = (uint32_t)((pso->ps_code_va >> 8) & 0xFFFFFFFFu);
        const uint32_t ps_pgm_hi = (uint32_t)((pso->ps_code_va >> 40) & 0xFFu);
        const uint32_t ps_rsrc4 = pso->ps_rsrc4 ? pso->ps_rsrc4 : ((1u << 10) | 0x3FFu);
        if (pso->ps_rsrc3 != 0u) {
            GM_PUSH_SH(GM_NATIVE_R_00B018_SPI_SHADER_PGM_RSRC3_PS, pso->ps_rsrc3);
        }
        GM_PUSH_SH(GM_NATIVE_R_00B01C_SPI_SHADER_PGM_RSRC4_PS, ps_rsrc4);
        GM_PUSH_SH(GM_NATIVE_R_00B020_SPI_SHADER_PGM_LO_PS, ps_pgm_lo);
        GM_PUSH_SH(GM_NATIVE_R_00B024_SPI_SHADER_PGM_HI_PS, ps_pgm_hi);
        GM_PUSH_SH(GM_NATIVE_R_00B028_SPI_SHADER_PGM_RSRC1_PS, pso->ps_rsrc1);
        GM_PUSH_SH(GM_NATIVE_R_00B02C_SPI_SHADER_PGM_RSRC2_PS, pso->ps_rsrc2);
    }
    GM_PUSH_SH(GM_NATIVE_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS, pso->spi_gs_out_config_ps);

    uint32_t ps_in_cntl = pso->spi_ps_in_control;
    if (has_ps && pso->ps_wave32)
        ps_in_cntl |= (1u << 15);
    GM_PUSH_CTX(GM_NATIVE_R_028640_SPI_PS_IN_CONTROL, ps_in_cntl);
    GM_PUSH_CTX(GM_NATIVE_R_028648_SPI_SHADER_IDX_FORMAT, pso->spi_shader_idx_format ? pso->spi_shader_idx_format : 1u);
    GM_PUSH_CTX(GM_NATIVE_R_02864C_SPI_SHADER_POS_FORMAT, pso->spi_shader_pos_format ? pso->spi_shader_pos_format : 4u);
    GM_PUSH_CTX(GM_NATIVE_R_028650_SPI_SHADER_Z_FORMAT, pso->spi_shader_z_format);
    GM_PUSH_CTX(GM_NATIVE_R_028654_SPI_SHADER_COL_FORMAT,
                gm_native_gfx_ps_col_format(pso));
    out->cb_shader_mask = (extra && extra->has_cb_shader_mask) ? extra->cb_shader_mask
                          : has_ps ? gm_native_gfx_cb_shader_mask(pso->spi_shader_col_format) : 0u;
    GM_PUSH_CTX(GM_NATIVE_R_028854_CB_SHADER_MASK, out->cb_shader_mask);
    GM_PUSH_CTX(GM_NATIVE_R_028658_SPI_BARYC_CNTL, pso->sample_shading ? (2u << 16) : 0u);
    GM_PUSH_CTX(GM_NATIVE_R_02865C_SPI_PS_INPUT_ENA, has_ps ? pso->spi_ps_input_ena : 0u);
    GM_PUSH_CTX(GM_NATIVE_R_028660_SPI_PS_INPUT_ADDR, has_ps ? pso->spi_ps_input_addr : 0u);
    if (pso->num_ps_inputs > 0u && pso->num_ps_inputs <= 32u) {
        for (uint32_t i = 0u; i < pso->num_ps_inputs; ++i) {
            GM_PUSH_CTX(GM_NATIVE_R_028664_SPI_PS_INPUT_CNTL_0 + i * 4u, pso->spi_ps_input_cntl[i]);
        }
    }
    GM_PUSH_CTX(GM_NATIVE_R_028BBC_PA_SC_HISZ_CONTROL,
                gm_native_gfx_pa_sc_hisz_control(pso->db_shader_control));

    uint32_t stages_en = pso->ngg_culling ? 0u : (1u << 26); /* PRIMGEN_PASSTHRU_NO_MSG */
    if (pso->gs_wave32)
        stages_en |= (1u << 22); /* GS_W32_EN */
    GM_PUSH_CTX(GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN, stages_en);
    GM_PUSH_CTX(GM_NATIVE_R_028B3C_VGT_GS_INSTANCE_CNT, pso->vgt_gs_instance_cnt ? pso->vgt_gs_instance_cnt : (1u << 2));
    if (pso->ge_max_output_per_subgroup != 0u) {
        GM_PUSH_CTX(GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP, pso->ge_max_output_per_subgroup);
    }
    GM_PUSH_CTX(GM_NATIVE_R_028B4C_GE_NGG_SUBGRP_CNTL, pso->ge_ngg_subgrp_cntl ? pso->ge_ngg_subgrp_cntl : 1u);

    if (extra) {
        if (extra->has_cb_blend) {
            for (uint32_t i = 0u; i < GM_NATIVE_MAX_COLOR_TARGETS; ++i) {
                GM_PUSH_CTX(GM_NATIVE_R_028780_CB_BLEND0_CONTROL + i * 4u, extra->cb_blend_control[i]);
            }
        }
        if (extra->has_db_shader_control) {
            GM_PUSH_CTX(GM_NATIVE_R_02806C_DB_SHADER_CONTROL, extra->db_shader_control);
        }
        if (extra->has_pa_cl_vs_out_cntl) {
            GM_PUSH_CTX(GM_NATIVE_R_028818_PA_CL_VS_OUT_CNTL, extra->pa_cl_vs_out_cntl);
        }
    }

    if (pso->ge_cntl != 0u) {
        GM_PUSH_UCFG(GM_NATIVE_R_03096C_GE_CNTL, pso->ge_cntl);
    }
    GM_PUSH_UCFG(GM_NATIVE_R_030988_VGT_PRIMITIVEID_EN, pso->vgt_primitiveid_en);

#undef GM_PUSH_SH
#undef GM_PUSH_CTX
#undef GM_PUSH_UCFG
    return true;
}

static inline bool gm_native_gfx_bake_pipeline_pm4(const gm_native_gfx_pipeline_state_t *pso,
                                                   const gm_native_gfx_pso_bake_extra_t *extra,
                                                   bool use_pairs,
                                                   gm_native_gfx_pso_pm4_chunk_t *out) {
    if (!pso || !out)
        return false;
    memset(out, 0, sizeof(*out));
    if (!gm_native_gfx_collect_pipeline_regs(pso, extra, out))
        return false;

    uint32_t pos = 0u;
    uint32_t pairs_pkts = 0u;
    uint32_t saved_dw = 0u;
    gm_native_pm4_batch_stats_t st;

    if (!gm_native_pm4_encode_reg_batch(
            &out->dwords[pos], GM_NATIVE_PSO_PM4_MAX_DWORDS - pos,
            GM_NATIVE_PM4_OP_SET_SH_REG, GM_NATIVE_PM4_OP_SET_SH_REG_PAIRS,
            GM_NATIVE_GFX12_SH_REG_BASE, gm_native_gfx12_is_sh_reg,
            out->sh_regs, out->sh_reg_count, use_pairs, &st)) {
        return false;
    }
    pos += st.dwords_written;
    pairs_pkts += st.pairs_pkts;
    saved_dw += st.dwords_saved_vs_unpaired;

    if (!gm_native_pm4_encode_reg_batch(
            &out->dwords[pos], GM_NATIVE_PSO_PM4_MAX_DWORDS - pos,
            GM_NATIVE_PM4_OP_SET_CONTEXT_REG, GM_NATIVE_PM4_OP_SET_CONTEXT_REG_PAIRS,
            GM_NATIVE_GFX12_CONTEXT_REG_BASE, gm_native_gfx12_is_ctx_reg,
            out->ctx_regs, out->ctx_reg_count, use_pairs, &st)) {
        return false;
    }
    pos += st.dwords_written;
    pairs_pkts += st.pairs_pkts;
    saved_dw += st.dwords_saved_vs_unpaired;

    if (!gm_native_pm4_encode_reg_batch(
            &out->dwords[pos], GM_NATIVE_PSO_PM4_MAX_DWORDS - pos,
            GM_NATIVE_PM4_OP_SET_UCONFIG_REG, GM_NATIVE_PM4_OP_SET_UCONFIG_REG_PAIRS,
            GM_NATIVE_GFX12_UCONFIG_REG_BASE, gm_native_gfx12_is_ucfg_reg,
            out->ucfg_regs, out->ucfg_reg_count, use_pairs, &st)) {
        return false;
    }
    pos += st.dwords_written;
    pairs_pkts += st.pairs_pkts;
    saved_dw += st.dwords_saved_vs_unpaired;

    out->len_dw = pos;
    out->pairs_pkts = pairs_pkts;
    out->dwords_saved_vs_unpaired = saved_dw;
    out->uses_pairs = use_pairs;
    out->valid = true;
    return true;
}

static inline bool gm_native_gfx_encoder_bind_baked_pipeline(
    gm_native_gfx_encoder_t *enc,
    const gm_native_gfx_pipeline_state_t *pso,
    const gm_native_gfx_pso_pm4_chunk_t *baked) {
    if (!enc || !enc->chain || !baked || !baked->valid)
        return false;

    /* Dynamic DB_RENDER_CONTROL depends on pass base + PS presence. */
    const uint32_t db_rc = enc->pass_db_render_cntl_base |
                           (baked->has_ps ? 0u : GM_NATIVE_DB_RC_PS_INVOKE_DIS);
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028000_DB_RENDER_CONTROL, db_rc))
        return false;

    /* Determine whether cold bind (no baked register valid in shadow yet) allows direct memcpy. */
    bool any_valid = false;
    if (enc->enable_shadow) {
        for (uint32_t i = 0u; i < baked->sh_reg_count && !any_valid; ++i) {
            const uint32_t idx = gm_native_gfx12_sh_reg_off(baked->sh_regs[i].reg_byte_addr);
            if (idx < GM_NATIVE_SHADOW_SH_DWORDS && gm_native_shadow_test(enc->shadow.sh_valid, idx))
                any_valid = true;
        }
        for (uint32_t i = 0u; i < baked->ctx_reg_count && !any_valid; ++i) {
            const uint32_t idx = gm_native_gfx12_ctx_reg_off(baked->ctx_regs[i].reg_byte_addr);
            if (idx < GM_NATIVE_SHADOW_CTX_DWORDS && gm_native_shadow_test(enc->shadow.ctx_valid, idx))
                any_valid = true;
        }
        for (uint32_t i = 0u; i < baked->ucfg_reg_count && !any_valid; ++i) {
            const uint32_t addr = baked->ucfg_regs[i].reg_byte_addr;
            if (addr >= GM_NATIVE_SHADOW_UCFG_BASE) {
                const uint32_t idx = (addr - GM_NATIVE_SHADOW_UCFG_BASE) >> 2;
                if (idx < GM_NATIVE_SHADOW_UCFG_DWORDS && gm_native_shadow_test(enc->shadow.ucfg_valid, idx))
                    any_valid = true;
            }
        }
    }

    if ((!any_valid || !enc->enable_shadow) && baked->uses_pairs == enc->enable_pairs) {
        if (!gm_native_gfx_encoder_flush_pending(enc))
            return false;
        if (!gm_native_gfx_ib_reserve(enc->chain, baked->len_dw))
            return false;
        gm_native_gfx_ib_chunk_t *cur = gm_native_gfx_ib_active(enc->chain);
        if (!cur)
            return false;
        memcpy(&cur->buf[cur->len_dw], baked->dwords, (size_t)baked->len_dw * sizeof(uint32_t));
        cur->len_dw += baked->len_dw;

        for (uint32_t i = 0u; i < baked->sh_reg_count; ++i) {
            const uint32_t idx = gm_native_gfx12_sh_reg_off(baked->sh_regs[i].reg_byte_addr);
            if (idx < GM_NATIVE_SHADOW_SH_DWORDS) {
                enc->shadow.sh_val[idx] = baked->sh_regs[i].value;
                gm_native_shadow_set(enc->shadow.sh_valid, idx);
            }
            enc->sh_reg_writes++;
        }
        for (uint32_t i = 0u; i < baked->ctx_reg_count; ++i) {
            const uint32_t idx = gm_native_gfx12_ctx_reg_off(baked->ctx_regs[i].reg_byte_addr);
            if (idx < GM_NATIVE_SHADOW_CTX_DWORDS) {
                enc->shadow.ctx_val[idx] = baked->ctx_regs[i].value;
                gm_native_shadow_set(enc->shadow.ctx_valid, idx);
            }
            enc->ctx_reg_writes++;
        }
        for (uint32_t i = 0u; i < baked->ucfg_reg_count; ++i) {
            const uint32_t addr = baked->ucfg_regs[i].reg_byte_addr;
            if (addr >= GM_NATIVE_SHADOW_UCFG_BASE) {
                const uint32_t idx = (addr - GM_NATIVE_SHADOW_UCFG_BASE) >> 2;
                if (idx < GM_NATIVE_SHADOW_UCFG_DWORDS) {
                    enc->shadow.ucfg_val[idx] = baked->ucfg_regs[i].value;
                    gm_native_shadow_set(enc->shadow.ucfg_valid, idx);
                }
            }
            enc->ucfg_reg_writes++;
        }
        enc->pairs_pkts_emitted += baked->pairs_pkts;
        enc->pairs_dwords_saved += baked->dwords_saved_vs_unpaired;
        enc->pso_chunks_emitted++;
        enc->pso_chunk_dwords += baked->len_dw;
    } else {
        /* Warm bind or pairs kill-switch mismatch: emit only dirty deltas via batch collector. */
        gm_native_gfx_encoder_begin_batch(enc);
        bool ok = true;
        for (uint32_t i = 0u; i < baked->sh_reg_count && ok; ++i)
            ok = gm_native_gfx_set_sh_reg(enc, baked->sh_regs[i].reg_byte_addr, baked->sh_regs[i].value);
        for (uint32_t i = 0u; i < baked->ctx_reg_count && ok; ++i)
            ok = gm_native_gfx_set_ctx_reg(enc, baked->ctx_regs[i].reg_byte_addr, baked->ctx_regs[i].value);
        for (uint32_t i = 0u; i < baked->ucfg_reg_count && ok; ++i)
            ok = gm_native_gfx_set_ucfg_reg(enc, baked->ucfg_regs[i].reg_byte_addr, baked->ucfg_regs[i].value);
        if (!gm_native_gfx_encoder_end_batch(enc) || !ok)
            return false;
    }

    enc->pso_shader_mask = baked->cb_shader_mask;
    enc->pso_shader_mask_valid = true;
    enc->binning.has_ps = baked->has_ps;
    enc->binning.ps_iter_samples = pso && pso->sample_shading ? pso->raster_samples : 1u;
    enc->binning.dirty = true;
    if (pso)
        enc->pass_pipeline_exports_vrs = pso->has_vrs_export;
    if (pso) {
        const uint32_t log_samples = gm_native_gfx_encode_samples_log2(pso->raster_samples);
        uint32_t sc1 = GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT;
        if (enc->pass_has_hiz)
            sc1 &= ~GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST;
        if (pso->sample_shading)
            sc1 |= 1u << 16;
        gm_native_gfx_encoder_begin_batch(enc);
        const bool sample_ok =
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028658_SPI_BARYC_CNTL,
                                      pso->sample_shading ? (2u << 16) : 0u) &&
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028848_PA_CL_VRS_CNTL,
                                      pso->sample_shading ? 0x8200u : 0x8000u) &&
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1, sc1) &&
            gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG,
                                      log_samples | (log_samples << 20) |
                                      (pso->sample_shading ? log_samples << 30 : 0u));
        if (!gm_native_gfx_encoder_end_batch(enc) || !sample_ok)
            return false;
    }
    return !enc->chain->overflowed;
}

static inline bool gm_native_gfx_encoder_set_pipeline(gm_native_gfx_encoder_t *enc,
                                                      const gm_native_gfx_pipeline_state_t *pso) {
    if (!enc || !pso || pso->gs_code_va == 0ull)
        return false;
    if (!gm_native_va_is_canonical_48(pso->gs_code_va) || (pso->gs_code_va & 0xFFull) != 0ull)
        return false;
    const bool has_ps = (pso->ps_code_va != 0ull);
    if (has_ps && (!gm_native_va_is_canonical_48(pso->ps_code_va) || (pso->ps_code_va & 0xFFull) != 0ull))
        return false;

    gm_native_gfx_encoder_begin_batch(enc);

    /* NGG VS/GS stage SH registers (GFX12 silicon ABI:
     *   0x00B218 SPI_SHADER_PGM_HI_ES = (gs_code_va >> 40) & 0xFF;
     *   0x00B224 SPI_SHADER_PGM_LO_ES = (gs_code_va >> 8);
     *   0x00B210 SPI_SHADER_PGM_LO_GS is reserved for 64-bit ring_offsets in preamble;
     *   0x00B21C SPI_SHADER_PGM_RSRC3_GS holds CU_EN from preamble — only override if nonzero.) */
    const uint32_t gs_pgm_hi = (uint32_t)((pso->gs_code_va >> 40) & 0xFFu);
    const uint32_t gs_pgm_lo = (uint32_t)((pso->gs_code_va >> 8) & 0xFFFFFFFFu);
    const uint32_t gs_rsrc4 = pso->gs_rsrc4
                                  ? pso->gs_rsrc4
                                  : ((127u << 16) | (1u << 11) | 0x3FFu);
    if (!gm_native_gfx_set_sh_reg(enc, GM_NATIVE_R_00B218_SPI_SHADER_PGM_HI_ES, gs_pgm_hi)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }
    if (pso->gs_rsrc3 != 0u) {
        if (!gm_native_gfx_set_sh_reg(enc, GM_NATIVE_R_00B21C_SPI_SHADER_PGM_RSRC3_GS, pso->gs_rsrc3)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    }
    const uint32_t gs_blk[4] = { gs_rsrc4, gs_pgm_lo, pso->gs_rsrc1, pso->gs_rsrc2 };
    if (!gm_native_gfx_set_sh_reg_seq(enc, GM_NATIVE_R_00B220_SPI_SHADER_PGM_RSRC4_GS, gs_blk, 4u)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    /* PS stage SH registers (0x00B018 RSRC3_PS holds CU_EN from preamble — only override if nonzero).
     * When ps_code_va == 0 (depth-only draw), disable PS invocation via DB_RENDER_CONTROL.PS_INVOKE_DIS. */
    const uint32_t db_rc = enc->pass_db_render_cntl_base | (has_ps ? 0u : GM_NATIVE_DB_RC_PS_INVOKE_DIS);
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028000_DB_RENDER_CONTROL, db_rc)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    if (has_ps) {
        const uint32_t ps_pgm_lo = (uint32_t)((pso->ps_code_va >> 8) & 0xFFFFFFFFu);
        const uint32_t ps_pgm_hi = (uint32_t)((pso->ps_code_va >> 40) & 0xFFu);
        const uint32_t ps_rsrc4 = pso->ps_rsrc4
                                      ? pso->ps_rsrc4
                                      : ((1u << 10) | 0x3FFu);
        if (pso->ps_rsrc3 != 0u) {
            if (!gm_native_gfx_set_sh_reg(enc, GM_NATIVE_R_00B018_SPI_SHADER_PGM_RSRC3_PS, pso->ps_rsrc3)) {
                (void)gm_native_gfx_encoder_end_batch(enc);
                return false;
            }
        }
        const uint32_t ps_blk[5] = { ps_rsrc4, ps_pgm_lo, ps_pgm_hi, pso->ps_rsrc1, pso->ps_rsrc2 };
        if (!gm_native_gfx_set_sh_reg_seq(enc, GM_NATIVE_R_00B01C_SPI_SHADER_PGM_RSRC4_PS, ps_blk, 5u)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    }
    if (!gm_native_gfx_set_sh_reg(enc, GM_NATIVE_R_00B0C4_SPI_SHADER_GS_OUT_CONFIG_PS,
                                  pso->spi_gs_out_config_ps)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    /* SPI export formats & PS inputs (GFX12 NGG always exports IDX0 >= 1COMP) */
    uint32_t ps_in_cntl = pso->spi_ps_in_control;
    if (has_ps && pso->ps_wave32)
        ps_in_cntl |= (1u << 15); /* PS_W32_EN */
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028640_SPI_PS_IN_CONTROL, ps_in_cntl)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    const uint32_t spi_blk[7] = {
        pso->spi_shader_idx_format ? pso->spi_shader_idx_format : 1u, /* IDX0 = 1COMP */
        pso->spi_shader_pos_format ? pso->spi_shader_pos_format : 4u, /* POS0 = 4COMP */
        pso->spi_shader_z_format,
        gm_native_gfx_ps_col_format(pso),
        pso->sample_shading ? (2u << 16) : 0u, /* SPI_BARYC_CNTL */
        has_ps ? pso->spi_ps_input_ena : 0u,
        has_ps ? pso->spi_ps_input_addr : 0u
    };
    enc->pso_shader_mask = has_ps ? gm_native_gfx_cb_shader_mask(pso->spi_shader_col_format) : 0u;
    enc->pso_shader_mask_valid = true;
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028854_CB_SHADER_MASK, enc->pso_shader_mask) ||
        !gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028648_SPI_SHADER_IDX_FORMAT, spi_blk, 7u)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }
    if (pso->sample_shading) {
        const uint32_t log_samples = gm_native_gfx_encode_samples_log2(pso->raster_samples);
        uint32_t sc1 = GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT;
        if (enc->pass_has_hiz)
            sc1 &= ~GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST;
        sc1 |= 1u << 16;
        if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028848_PA_CL_VRS_CNTL, 0x8200u) ||
            !gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1, sc1) ||
            !gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG,
                                       log_samples | (log_samples << 20) |
                                       (log_samples << 30))) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    } else {
        const uint32_t log_samples = gm_native_gfx_encode_samples_log2(pso->raster_samples);
        if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028848_PA_CL_VRS_CNTL, 0x8000u) ||
            !gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028658_SPI_BARYC_CNTL, 0u) ||
            !gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1,
                                       enc->pass_has_hiz
                                           ? (GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT &
                                              ~GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST)
                                           : GM_NATIVE_PA_SC_MODE1_GFX12_DEFAULT) ||
            !gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BE0_PA_SC_AA_CONFIG,
                                       log_samples | (log_samples << 20))) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    }
    if (!enc->chain || enc->chain->overflowed) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    if (pso->num_ps_inputs > 0u && pso->num_ps_inputs <= 32u) {
        if (!gm_native_gfx_set_ctx_reg_seq(enc, GM_NATIVE_R_028664_SPI_PS_INPUT_CNTL_0,
                                           pso->spi_ps_input_cntl, pso->num_ps_inputs)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    }

    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028BBC_PA_SC_HISZ_CONTROL,
                                   gm_native_gfx_pa_sc_hisz_control(pso->db_shader_control))) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    /* VGT_SHADER_STAGES_EN: on GFX12 NGG-VS (no GS), GS_EN must be 0 (GS_STAGE_OFF);
     * setting GS_EN=1 on a pure VS hangs GE waiting for GS amplification. */
    uint32_t stages_en = pso->ngg_culling ? 0u : (1u << 26); /* PRIMGEN_PASSTHRU_NO_MSG */
    if (pso->gs_wave32)
        stages_en |= (1u << 22); /* GS_W32_EN */
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN, stages_en)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    /* VGT_GS_INSTANCE_CNT: CNT(1) = (1<<2) minimum on GFX12 NGG. */
    const uint32_t gs_inst_cnt = pso->vgt_gs_instance_cnt ? pso->vgt_gs_instance_cnt : (1u << 2);
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B3C_VGT_GS_INSTANCE_CNT, gs_inst_cnt)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }

    if (pso->ge_max_output_per_subgroup != 0u) {
        if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                                       pso->ge_max_output_per_subgroup)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    }
    /* GE_NGG_SUBGRP_CNTL: PRIM_AMP_FACTOR(1) minimum on GFX12 NGG. */
    const uint32_t subgrp_cntl = pso->ge_ngg_subgrp_cntl ? pso->ge_ngg_subgrp_cntl : 1u;
    if (!gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_028B4C_GE_NGG_SUBGRP_CNTL, subgrp_cntl)) {
        (void)gm_native_gfx_encoder_end_batch(enc);
        return false;
    }
    if (pso->ge_cntl != 0u) {
        if (!gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_03096C_GE_CNTL, pso->ge_cntl)) {
            (void)gm_native_gfx_encoder_end_batch(enc);
            return false;
        }
    }
    const bool ok = gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_030988_VGT_PRIMITIVEID_EN,
                                               pso->vgt_primitiveid_en);
    if (!gm_native_gfx_encoder_end_batch(enc) || !ok)
        return false;

    enc->binning.has_ps = has_ps;
    enc->binning.ps_iter_samples = pso->sample_shading ? pso->raster_samples : 1u;
    enc->binning.dirty = true;
    enc->pass_pipeline_exports_vrs = pso->has_vrs_export;
    return true;
}

static inline bool gm_native_gfx_encoder_set_user_data_gs(gm_native_gfx_encoder_t *enc,
                                                          uint32_t start_sgpr,
                                                          const uint32_t *values,
                                                          uint32_t count) {
    if (!enc || !values || count == 0u || start_sgpr + count > 32u)
        return false;
    return gm_native_gfx_set_sh_reg_seq(enc,
                                        GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + start_sgpr * 4u,
                                        values, count);
}

static inline bool gm_native_gfx_encoder_set_user_data_ps(gm_native_gfx_encoder_t *enc,
                                                          uint32_t start_sgpr,
                                                          const uint32_t *values,
                                                          uint32_t count) {
    if (!enc || !values || count == 0u || start_sgpr + count > 32u)
        return false;
    return gm_native_gfx_set_sh_reg_seq(enc,
                                        GM_NATIVE_R_00B030_SPI_SHADER_USER_DATA_PS_0 + start_sgpr * 4u,
                                        values, count);
}

/* 6. Primitive Type, Index Type, Instance Count & Post-Draw GFX12 WA */
static inline uint32_t gm_native_gfx_outprim_for_prim(uint32_t prim_type) {
    const uint32_t base_prim = prim_type & 0x3Fu;
    if (base_prim == GM_NATIVE_PRIM_POINTLIST)
        return GM_NATIVE_OUTPRIM_POINTLIST;
    if (base_prim == GM_NATIVE_PRIM_LINELIST || base_prim == GM_NATIVE_PRIM_LINESTRIP)
        return GM_NATIVE_OUTPRIM_LINESTRIP;
    return GM_NATIVE_OUTPRIM_TRISTRIP;
}

static inline bool gm_native_gfx_encoder_set_primitive_type(gm_native_gfx_encoder_t *enc,
                                                            uint32_t prim_type) {
    if (!enc || !enc->chain)
        return false;
    if (enc->enable_shadow && enc->shadow.prim_type_valid && enc->shadow.prim_type == prim_type) {
        enc->prim_type_elisions++;
        return true;
    }
    if (!gm_native_gfx_encoder_flush_pending(enc))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg_idx(enc->chain, GM_NATIVE_R_030908_VGT_PRIMITIVE_TYPE,
                                             GM_NATIVE_UCFG_IDX_PRIM_TYPE, prim_type))
        return false;
    if (!gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_030998_VGT_GS_OUT_PRIM_TYPE,
                                    gm_native_gfx_outprim_for_prim(prim_type)))
        return false;
    enc->shadow.prim_type_valid = true;
    enc->shadow.prim_type = prim_type;
    enc->ucfg_reg_writes++;
    return true;
}

static inline bool gm_native_gfx_encoder_set_index_type(gm_native_gfx_encoder_t *enc,
                                                        uint32_t index_type) {
    if (!enc || !enc->chain || index_type > GM_NATIVE_INDEX_TYPE_U8)
        return false;
    if (enc->enable_shadow && enc->shadow.index_type_valid && enc->shadow.index_type == index_type) {
        enc->index_type_elisions++;
        return true;
    }
    if (!gm_native_gfx_encoder_flush_pending(enc))
        return false;
    if (!gm_native_gfx_emit_set_ucfg_reg_idx(enc->chain, GM_NATIVE_R_03090C_VGT_INDEX_TYPE,
                                             GM_NATIVE_UCFG_IDX_INDEX_TYPE, index_type))
        return false;
    enc->shadow.index_type_valid = true;
    enc->shadow.index_type = index_type;
    enc->ucfg_reg_writes++;
    return true;
}

static inline bool gm_native_gfx_encoder_set_num_instances(gm_native_gfx_encoder_t *enc,
                                                           uint32_t instance_count) {
    if (!enc || !enc->chain || instance_count == 0u)
        return false;
    if (enc->enable_shadow && enc->shadow.num_instances_valid && enc->shadow.num_instances == instance_count) {
        enc->num_instances_elisions++;
        return true;
    }
    if (!gm_native_gfx_encoder_flush_pending(enc))
        return false;
    if (!gm_native_gfx_ib_reserve(enc->chain, 2u))
        return false;
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_NUM_INSTANCES, 0u));
    gm_native_gfx_ib_emit_dw(enc->chain, instance_count);
    enc->shadow.num_instances_valid = true;
    enc->shadow.num_instances = instance_count;
    return !enc->chain->overflowed;
}

static inline bool gm_native_gfx_encoder_post_draw_wa(gm_native_gfx_encoder_t *enc) {
    if (!enc || !enc->chain)
        return false;
    const bool hiz_partial = (enc->wa.hiz_wa == GM_NATIVE_GFX12_HIZ_WA_PARTIAL) && enc->pass_has_hiz;
    const bool vrs_wa = enc->wa.has_vrs_export_bug && enc->pass_pipeline_exports_vrs;
    if (hiz_partial || vrs_wa) {
        if (!gm_native_gfx_emit_wa_bop_ts(enc->chain))
            return false;
        enc->wa_bop_emitted++;
    }
    return true;
}

static inline bool gm_native_gfx_encoder_handle_hazard(gm_native_gfx_encoder_t *enc,
                                                       const gm_native_hazard_op_t *hazard_op) {
    if (!enc || !enc->chain || !enc->hazard || !hazard_op)
        return true;
    const gm_native_hazard_action_t act = gm_native_hazard_check(enc->hazard, hazard_op);
    if (act != GM_NATIVE_HAZARD_NONE) {
        const gm_native_barrier_kind_t bkind =
            (act == GM_NATIVE_HAZARD_INDIRECT) ? GM_NATIVE_BARRIER_INDIRECT
            : (act == GM_NATIVE_HAZARD_DEVICE) ? GM_NATIVE_BARRIER_HOST_VISIBLE
                                               : GM_NATIVE_BARRIER_L0_COHERENT;
        if (!gm_native_gfx_emit_barrier(enc->chain, bkind, true, true,
                                        act == GM_NATIVE_HAZARD_INDIRECT)) {
            return false;
        }
        gm_native_hazard_on_barrier(enc->hazard, act);
    } else {
        enc->hazard->barriers_elided++;
    }
    gm_native_hazard_record(enc->hazard, hazard_op);
    return true;
}

static inline bool gm_native_gfx_encoder_set_prim_restart(gm_native_gfx_encoder_t *enc,
                                                          bool enable, uint32_t index) {
    gm_native_gfx_encoder_begin_batch(enc);
    /* DISABLE_FOR_AUTO_INDEX keeps non-indexed draws unaffected. */
    bool ok = gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_03092C_GE_MULTI_PRIM_IB_RESET_EN,
                                         (enable ? 1u : 0u) | (1u << 2));
    if (ok && enable)
        ok = gm_native_gfx_set_ctx_reg(enc, GM_NATIVE_R_02840C_VGT_MULTI_PRIM_IB_RESET_IDX, index);
    return gm_native_gfx_encoder_end_batch(enc) && ok;
}

/* 7. Draw Packet Emitters (Direct Auto, Indexed DRAW_INDEX_2, Direct/Indexed Indirect) */

static inline bool gm_native_gfx_encoder_draw_auto(gm_native_gfx_encoder_t *enc,
                                                   uint32_t prim_type,
                                                   uint32_t vertex_count,
                                                   uint32_t instance_count,
                                                   uint32_t base_vertex,
                                                   uint32_t base_instance,
                                                   const gm_native_hazard_op_t *hazard_op) {
    if (!enc || !enc->chain || vertex_count == 0u || instance_count == 0u)
        return false;
    if (!gm_native_gfx_ib_maybe_split_for_draw(enc->chain))
        return false;
    if (!gm_native_gfx_encoder_handle_hazard(enc, hazard_op))
        return false;
    if (!gm_native_gfx_encoder_set_primitive_type(enc, prim_type))
        return false;
    if (!gm_native_gfx_encoder_set_num_instances(enc, instance_count))
        return false;
    gm_native_gfx_encoder_begin_batch(enc);
    /* The vertex shader adds both bases from its user data; the hardware must not add them again. */
    (void)base_vertex;
    (void)base_instance;
    const bool ok_u =
        gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_030928_GE_INDX_OFFSET, 0u) &&
        gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID, 0u);
    if (!gm_native_gfx_encoder_end_batch(enc) || !ok_u)
        return false;

    if (!gm_native_gfx_ib_reserve(enc->chain, 3u))
        return false;
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_AUTO, 1u));
    gm_native_gfx_ib_emit_dw(enc->chain, vertex_count);
    gm_native_gfx_ib_emit_dw(enc->chain, GM_NATIVE_DI_SRC_SEL_AUTO_INDEX);

    gm_native_gfx_ib_active(enc->chain)->draws_emitted++;
    enc->chain->total_draws_emitted++;
    enc->shadow.index_type_valid = false;
    return gm_native_gfx_encoder_post_draw_wa(enc);
}

static inline bool gm_native_gfx_encoder_draw_indexed(gm_native_gfx_encoder_t *enc,
                                                      uint32_t prim_type,
                                                      uint32_t index_type,
                                                      uint64_t index_va,
                                                      uint32_t max_index_count,
                                                      uint32_t index_count,
                                                      uint32_t instance_count,
                                                      int32_t  vertex_offset,
                                                      uint32_t base_instance,
                                                      const gm_native_hazard_op_t *hazard_op) {
    if (!enc || !enc->chain || index_va == 0ull || !gm_native_va_is_canonical_48(index_va) ||
        index_count == 0u || instance_count == 0u) {
        return false;
    }
    if (!gm_native_gfx_ib_maybe_split_for_draw(enc->chain))
        return false;
    if (!gm_native_gfx_encoder_handle_hazard(enc, hazard_op))
        return false;
    if (!gm_native_gfx_encoder_set_primitive_type(enc, prim_type))
        return false;
    if (!gm_native_gfx_encoder_set_index_type(enc, index_type))
        return false;
    if (!gm_native_gfx_encoder_set_num_instances(enc, instance_count))
        return false;
    gm_native_gfx_encoder_begin_batch(enc);
    /* The vertex shader adds both bases from its user data; the hardware must not add them again. */
    (void)vertex_offset;
    (void)base_instance;
    const bool ok_u =
        gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_030928_GE_INDX_OFFSET, 0u) &&
        gm_native_gfx_set_ucfg_reg(enc, GM_NATIVE_R_030968_VGT_INSTANCE_BASE_ID, 0u);
    if (!gm_native_gfx_encoder_end_batch(enc) || !ok_u)
        return false;

    if (!gm_native_gfx_ib_reserve(enc->chain, 6u))
        return false;
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_2, 4u));
    gm_native_gfx_ib_emit_dw(enc->chain, max_index_count ? max_index_count : index_count);
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(index_va & 0xFFFFFFFFu));
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(index_va >> 32));
    gm_native_gfx_ib_emit_dw(enc->chain, index_count);
    gm_native_gfx_ib_emit_dw(enc->chain, GM_NATIVE_DI_SRC_SEL_DMA);

    gm_native_gfx_ib_active(enc->chain)->draws_emitted++;
    enc->chain->total_draws_emitted++;
    return gm_native_gfx_encoder_post_draw_wa(enc);
}

static inline bool gm_native_gfx_encoder_draw_indirect(gm_native_gfx_encoder_t *enc,
                                                       uint32_t prim_type,
                                                       uint64_t indirect_va,
                                                       uint32_t base_vtx_sh_reg_addr,
                                                       uint32_t base_inst_sh_reg_addr,
                                                       const gm_native_hazard_op_t *hazard_op) {
    if (!enc || !enc->chain || indirect_va == 0ull || !gm_native_va_is_canonical_48(indirect_va) ||
        (indirect_va & 3ull) != 0ull || !gm_native_gfx12_is_sh_reg(base_vtx_sh_reg_addr)) {
        return false;
    }
    if (!gm_native_gfx_ib_maybe_split_for_draw(enc->chain))
        return false;
    if (!gm_native_gfx_encoder_handle_hazard(enc, hazard_op))
        return false;
    if (!gm_native_gfx_encoder_set_primitive_type(enc, prim_type))
        return false;

    /* Indirect draw overwrites CP instance count & base SGPRs. */
    enc->shadow.num_instances_valid = false;

    if (!gm_native_gfx_ib_reserve(enc->chain, 4u + 5u))
        return false;
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_BASE, 2u));
    gm_native_gfx_ib_emit_dw(enc->chain, GM_NATIVE_SET_BASE_DRAW_INDIRECT);
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(indirect_va & 0xFFFFFFFFu));
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(indirect_va >> 32));

    const uint32_t vtx_off = gm_native_gfx12_sh_reg_off(base_vtx_sh_reg_addr);
    const uint32_t inst_off = gm_native_gfx12_is_sh_reg(base_inst_sh_reg_addr)
                                  ? gm_native_gfx12_sh_reg_off(base_inst_sh_reg_addr)
                                  : 0u;
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDIRECT, 3u));
    gm_native_gfx_ib_emit_dw(enc->chain, 0u);
    gm_native_gfx_ib_emit_dw(enc->chain, vtx_off);
    gm_native_gfx_ib_emit_dw(enc->chain, inst_off);
    gm_native_gfx_ib_emit_dw(enc->chain, GM_NATIVE_DI_SRC_SEL_AUTO_INDEX);

    gm_native_gfx_ib_active(enc->chain)->draws_emitted++;
    enc->chain->total_draws_emitted++;
    gm_native_gfx_invalidate_shadow_sh(enc, base_vtx_sh_reg_addr);
    gm_native_gfx_invalidate_shadow_sh(enc, base_inst_sh_reg_addr);
    return gm_native_gfx_encoder_post_draw_wa(enc);
}

static inline bool gm_native_gfx_encoder_draw_indexed_indirect(
    gm_native_gfx_encoder_t *enc,
    uint32_t prim_type,
    uint32_t index_type,
    uint64_t index_va,
    uint32_t index_buf_count,
    uint64_t indirect_va,
    uint32_t base_vtx_sh_reg_addr,
    uint32_t base_inst_sh_reg_addr,
    const gm_native_hazard_op_t *hazard_op) {
    if (!enc || !enc->chain ||
        index_va == 0ull || !gm_native_va_is_canonical_48(index_va) ||
        indirect_va == 0ull || !gm_native_va_is_canonical_48(indirect_va) ||
        (indirect_va & 3ull) != 0ull || !gm_native_gfx12_is_sh_reg(base_vtx_sh_reg_addr)) {
        return false;
    }
    if (!gm_native_gfx_ib_maybe_split_for_draw(enc->chain))
        return false;
    if (!gm_native_gfx_encoder_handle_hazard(enc, hazard_op))
        return false;
    if (!gm_native_gfx_encoder_set_primitive_type(enc, prim_type))
        return false;
    if (!gm_native_gfx_encoder_set_index_type(enc, index_type))
        return false;

    enc->shadow.num_instances_valid = false;

    if (!gm_native_gfx_ib_reserve(enc->chain, 3u + 2u + 4u + 5u))
        return false;

    /* INDEX_BASE + INDEX_BUFFER_SIZE */
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_INDEX_BASE, 1u));
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(index_va & 0xFFFFFFFFu));
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(index_va >> 32));

    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_INDEX_BUFFER_SIZE, 0u));
    gm_native_gfx_ib_emit_dw(enc->chain, index_buf_count);

    /* SET_BASE + DRAW_INDEX_INDIRECT */
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_BASE, 2u));
    gm_native_gfx_ib_emit_dw(enc->chain, GM_NATIVE_SET_BASE_DRAW_INDIRECT);
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(indirect_va & 0xFFFFFFFFu));
    gm_native_gfx_ib_emit_dw(enc->chain, (uint32_t)(indirect_va >> 32));

    const uint32_t vtx_off = gm_native_gfx12_sh_reg_off(base_vtx_sh_reg_addr);
    const uint32_t inst_off = gm_native_gfx12_is_sh_reg(base_inst_sh_reg_addr)
                                  ? gm_native_gfx12_sh_reg_off(base_inst_sh_reg_addr)
                                  : 0u;
    gm_native_gfx_ib_emit_dw(enc->chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_DRAW_INDEX_INDIRECT, 3u));
    gm_native_gfx_ib_emit_dw(enc->chain, 0u);
    gm_native_gfx_ib_emit_dw(enc->chain, vtx_off);
    gm_native_gfx_ib_emit_dw(enc->chain, inst_off);
    gm_native_gfx_ib_emit_dw(enc->chain, GM_NATIVE_DI_SRC_SEL_DMA);

    gm_native_gfx_ib_active(enc->chain)->draws_emitted++;
    enc->chain->total_draws_emitted++;
    gm_native_gfx_invalidate_shadow_sh(enc, base_vtx_sh_reg_addr);
    gm_native_gfx_invalidate_shadow_sh(enc, base_inst_sh_reg_addr);
    return gm_native_gfx_encoder_post_draw_wa(enc);
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_GFX_STATE_H */
