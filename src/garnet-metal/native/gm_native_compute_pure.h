/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_pure.h - Platform-independent AMD GFX12 (RDNA 4) compute
 * PM4 command builder, ELF mach validator, runtime SKU derivation, Stage
 * Binding Table and inline User-SGPR packing, encoder dirty-state elision,
 * ragged dispatchThreads planning/decomposition, and indirect dispatch helpers.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_PURE_H

#include "gm_native_hazard.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX12 architecture & ELF e_flags constants ---- */
#define GM_NATIVE_GC_12_0_0_NAVI44              0x000C0000u
#define GM_NATIVE_GC_12_0_1_NAVI48              0x000C0001u

#define GM_NATIVE_EF_AMDGPU_MACH_MASK           0x000000FFu
#define GM_NATIVE_EF_AMDGPU_MACH_GFX1200        0x00000048u
#define GM_NATIVE_EF_AMDGPU_MACH_GFX1201        0x0000004Eu

/* ---- Minimal ELF64 constants for AMDGPU code-object validation ---- */
#define GM_NATIVE_ELF_MAGIC0                    0x7Fu
#define GM_NATIVE_ELF_MAGIC1                    0x45u
#define GM_NATIVE_ELF_MAGIC2                    0x4Cu
#define GM_NATIVE_ELF_MAGIC3                    0x46u
#define GM_NATIVE_ELFCLASS64                    2u
#define GM_NATIVE_ELFDATA2LSB                   1u
#define GM_NATIVE_EV_CURRENT                    1u
#define GM_NATIVE_ET_REL                        1u
#define GM_NATIVE_EM_AMDGPU                     224u
#define GM_NATIVE_SHT_STRTAB                    3u
#define GM_NATIVE_SHT_NOTE                      7u
#define GM_NATIVE_NT_AMDGPU_METADATA            32u
#define GM_NATIVE_ELF64_EHDR_SIZE               64u
#define GM_NATIVE_ELF64_SHDR_SIZE               64u
#define GM_NATIVE_ELF_NOTE_HDR_SIZE             12u

/* ---- PM4 Type-3 packet opcodes & header helpers ---- */
#define GM_NATIVE_PM4_TYPE3                     3u
#define GM_NATIVE_PM4_SHADER_TYPE_COMPUTE       (1u << 1)

#define GM_NATIVE_PM4_OP_NOP                    0x10u
#define GM_NATIVE_PM4_OP_DISPATCH_DIRECT        0x15u
#define GM_NATIVE_PM4_OP_DISPATCH_INDIRECT      0x16u
#define GM_NATIVE_PM4_OP_COPY_DATA              0x40u
/* COPY_DATA: source and destination both through GL2, with write confirm. */
#define GM_NATIVE_PM4_COPY_DATA_L2_TO_L2        (2u | (2u << 8) | (1u << 20))
#define GM_NATIVE_PM4_OP_EVENT_WRITE            0x46u
#define GM_NATIVE_PM4_OP_RELEASE_MEM            0x49u
#define GM_NATIVE_PM4_OP_ACQUIRE_MEM            0x58u
#define GM_NATIVE_PM4_OP_SET_SH_REG             0x76u
#define GM_NATIVE_PM4_OP_SET_UCONFIG_REG        0x79u
#define GM_NATIVE_R_030E00_TA_CS_BC_BASE_ADDR   0x00030E00u

#define GM_NATIVE_PM4_PKT3_NOP1                 0xFFFF1000u
#define GM_NATIVE_GFX12_SH_REG_BASE             0x0000B000u

static inline uint32_t gm_native_pm4_pkt3_compute(uint32_t opcode, uint32_t count_minus1) {
    return (GM_NATIVE_PM4_TYPE3 << 30) |
           ((count_minus1 & 0x3FFFu) << 16) |
           ((opcode & 0xFFu) << 8) |
           GM_NATIVE_PM4_SHADER_TYPE_COMPUTE;
}

static inline uint32_t gm_native_gfx12_sh_reg_off(uint32_t byte_addr) {
    return (byte_addr - GM_NATIVE_GFX12_SH_REG_BASE) >> 2;
}

/* ---- Exact GFX12 Compute SH register byte addresses ---- */
#define GM_NATIVE_R_00B800_COMPUTE_DISPATCH_INITIATOR      0x0000B800u
#define GM_NATIVE_R_00B810_COMPUTE_START_X                 0x0000B810u
#define GM_NATIVE_R_00B814_COMPUTE_START_Y                 0x0000B814u
#define GM_NATIVE_R_00B818_COMPUTE_START_Z                 0x0000B818u
#define GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X            0x0000B81Cu
#define GM_NATIVE_R_00B820_COMPUTE_NUM_THREAD_Y            0x0000B820u
#define GM_NATIVE_R_00B824_COMPUTE_NUM_THREAD_Z            0x0000B824u
#define GM_NATIVE_R_00B830_COMPUTE_PGM_LO                  0x0000B830u
#define GM_NATIVE_R_00B834_COMPUTE_PGM_HI                  0x0000B834u
#define GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO 0x0000B840u
#define GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI 0x0000B844u
#define GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1               0x0000B848u
#define GM_NATIVE_R_00B84C_COMPUTE_PGM_RSRC2               0x0000B84Cu
#define GM_NATIVE_R_00B854_COMPUTE_RESOURCE_LIMITS         0x0000B854u
#define GM_NATIVE_R_00B858_COMPUTE_STATIC_THREAD_MGMT_SE0  0x0000B858u
#define GM_NATIVE_R_00B85C_COMPUTE_STATIC_THREAD_MGMT_SE1  0x0000B85Cu
#define GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE            0x0000B860u
#define GM_NATIVE_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2  0x0000B864u
#define GM_NATIVE_R_00B868_COMPUTE_STATIC_THREAD_MGMT_SE3  0x0000B868u
#define GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3               0x0000B8A0u
#define GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE     0x0000B8BCu
#define GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0             0x0000B900u

#define GM_NATIVE_COMPUTE_MAX_USER_SGPRS                   16u
#define GM_NATIVE_COMPUTE_MAX_INLINE_BUFFERS               6u
#define GM_NATIVE_COMPUTE_DISPATCH_INTERLEAVE_1D_64        64u
#define GM_NATIVE_GFX12_CODE_ALIGN_BYTES                   256u
#define GM_NATIVE_GFX12_SCRATCH_ALIGN_BYTES                256u
#define GM_NATIVE_GFX12_MAX_LDS_BYTES                      (64u * 1024u)
#define GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ               65535u
#define GM_NATIVE_GFX12_ISA_S_CODE_END                     0xBF9F0000u
#define GM_NATIVE_GRID_TILE_WORKGROUP_X                    256u
#define GM_NATIVE_MAX_DECOMPOSED_REGIONS                   8u

/* ---- COMPUTE_DISPATCH_INITIATOR bitfields ---- */
#define GM_NATIVE_DISP_COMPUTE_SHADER_EN                   (1u << 0)
#define GM_NATIVE_DISP_PARTIAL_TG_EN                       (1u << 1)
#define GM_NATIVE_DISP_FORCE_START_AT_000                  (1u << 2)
#define GM_NATIVE_DISP_ORDER_MODE                          (1u << 6)
#define GM_NATIVE_DISP_CS_W32_EN                           (1u << 15)

/* Hardware PARTIAL_TG_EN is strictly kept disabled on GFX12. */
#define GM_NATIVE_DISP_INITIATOR_W32 \
    (GM_NATIVE_DISP_COMPUTE_SHADER_EN | GM_NATIVE_DISP_FORCE_START_AT_000 | \
     GM_NATIVE_DISP_ORDER_MODE | GM_NATIVE_DISP_CS_W32_EN)
#define GM_NATIVE_DISP_INITIATOR_W64 \
    (GM_NATIVE_DISP_COMPUTE_SHADER_EN | GM_NATIVE_DISP_FORCE_START_AT_000 | \
     GM_NATIVE_DISP_ORDER_MODE)

/* ---- GFX12 EVENT_WRITE & ACQUIRE_MEM cache barrier encodings ---- */
#define GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH              0x00000407u
#define GM_NATIVE_MEC_COHER_SIZE_HI                        0x000000FFu
#define GM_NATIVE_ACQUIRE_POLL_INTERVAL                    0x0000000Au

#define GM_NATIVE_GCR_GLI_INV_ALL                          (1u << 0)
#define GM_NATIVE_GCR_GLM_WB                               (1u << 4)
#define GM_NATIVE_GCR_GLM_INV                              (1u << 5)
#define GM_NATIVE_GCR_GLK_WB                               (1u << 6)
#define GM_NATIVE_GCR_GLK_INV                              (1u << 7)
#define GM_NATIVE_GCR_GLV_INV                              (1u << 8)
#define GM_NATIVE_GCR_GL1_INV                              (1u << 9)
#define GM_NATIVE_GCR_GL2_INV                              (1u << 14)
#define GM_NATIVE_GCR_GL2_WB                               (1u << 15)
#define GM_NATIVE_GCR_SEQ_FORWARD                          (1u << 16)

/* Intra-CB compute barrier: L0 vector + scalar cache invalidate only (keeps GL2 hot). */
#define GM_NATIVE_GCR_CNTL_L0_COHERENT \
    (GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV)

/* Indirect dispatch args barrier: GL2 writeback + L0 invalidate (no GL2_INV). */
#define GM_NATIVE_GCR_CNTL_INDIRECT \
    (GM_NATIVE_GCR_SEQ_FORWARD | GM_NATIVE_GCR_GL2_WB | \
     GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV)

/* Host/scanout GL2 writeback + L0 invalidate (no GL2_INV, no GLI_INV_ALL). */
#define GM_NATIVE_GCR_CNTL_GL2_WB_L0_INV \
    (GM_NATIVE_GCR_SEQ_FORWARD | GM_NATIVE_GCR_GL2_WB | \
     GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV)

/* Clean pre-pass GL2 + L0 invalidate (e.g. after SDMA pageon; no GL2_WB, GLK_WB, or GLI_INV_ALL). */
#define GM_NATIVE_GCR_CNTL_GL2_INV_L0_INV \
    (GM_NATIVE_GCR_SEQ_FORWARD | GM_NATIVE_GCR_GL2_INV | \
     GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV)

/* IB-end host/external visibility barrier: GFX12 GL2 writeback + invalidate + L0/GLI rinse
 * (pre-GFX12 GL1_INV/GLM_* bits do not exist on GFX12; matches Mesa ac_shadowed_regs.c). */
#define GM_NATIVE_GCR_CNTL_HOST_VISIBLE \
    (GM_NATIVE_GCR_SEQ_FORWARD | GM_NATIVE_GCR_GL2_WB | GM_NATIVE_GCR_GL2_INV | \
     GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV | GM_NATIVE_GCR_GLK_WB | \
     GM_NATIVE_GCR_GLI_INV_ALL)

/* ---- Stage Binding Table layout (matches NativeMetal-AMD nm_air_to_nir.h) ---- */
#define GM_NATIVE_STAGE_TABLE_MAX_BUFFERS                  31u
#define GM_NATIVE_STAGE_TABLE_DYN_TG_OFF_BASE              256u
#define GM_NATIVE_STAGE_TABLE_IMAGEBLOCK_BASE              384u
#define GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE               400u
#define GM_NATIVE_STAGE_TABLE_NUM_WORKGROUPS_BASE          416u
#define GM_NATIVE_STAGE_TABLE_LOCAL_SIZE_BASE              432u
#define GM_NATIVE_STAGE_TABLE_BUFFER_LENGTH_BASE           512u
#define GM_NATIVE_STAGE_TABLE_ALLOC_BYTES                  8192u
#define GM_NATIVE_STAGE_TABLE_TOTAL_BYTES                  448u

/* ---- Compile-time register offset & encoding invariants ---- */
#ifdef __cplusplus
#define GM_NATIVE_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GM_NATIVE_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

GM_NATIVE_STATIC_ASSERT(GM_NATIVE_DISP_INITIATOR_W32 == 0x00008045u, "GFX12 W32 initiator");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_DISP_INITIATOR_W64 == 0x00000045u, "GFX12 W64 initiator");
GM_NATIVE_STATIC_ASSERT((GM_NATIVE_DISP_INITIATOR_W32 & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u,
                        "PARTIAL_TG_EN must be 0 in W32 initiator");
GM_NATIVE_STATIC_ASSERT((GM_NATIVE_DISP_INITIATOR_W64 & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u,
                        "PARTIAL_TG_EN must be 0 in W64 initiator");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_GCR_CNTL_L0_COHERENT == 0x00000180u, "GFX12 L0 GLV|GLK inv");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_GCR_CNTL_INDIRECT == 0x00018180u, "GFX12 indirect GL2_WB|L0 inv");
GM_NATIVE_STATIC_ASSERT((GM_NATIVE_GCR_CNTL_INDIRECT & GM_NATIVE_GCR_GL2_INV) == 0u,
                        "GFX12 indirect barrier must not invalidate clean GL2 lines");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_GCR_CNTL_GL2_WB_L0_INV == 0x00018180u, "GFX12 GL2_WB|L0 inv");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_GCR_CNTL_GL2_INV_L0_INV == 0x00014180u, "GFX12 GL2_INV|L0 inv");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_GCR_CNTL_HOST_VISIBLE == 0x0001C1C1u, "GFX12 host-visible rinse");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x210u,
                        "COMPUTE_DISPATCH_SCRATCH_BASE_LO offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x211u,
                        "COMPUTE_DISPATCH_SCRATCH_BASE_HI offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x218u,
                        "COMPUTE_TMPRING_SIZE offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x22Fu,
                        "COMPUTE_DISPATCH_INTERLEAVE offset");

/* ---- Runtime GPU geometry profile (derived from ac_gpu_info or SKU table) ---- */
typedef struct gm_native_gpu_profile {
    bool     is_gfx12;
    uint32_t gc_version;
    uint32_t num_se;
    uint32_t max_se;
    uint32_t max_sa_per_se;
    uint32_t max_good_cu_per_sa;
    uint32_t max_good_cu_per_se;
    uint32_t num_cu;
    uint32_t scratch_wavesize_granularity_shift;
    uint32_t max_scratch_waves;
    uint32_t instr_prefetch_distance;
} gm_native_gpu_profile_t;

typedef struct gm_native_shader_rsrc_input {
    uint32_t num_vgprs;
    uint32_t num_shared_vgprs;
    uint32_t float_mode;
    uint32_t wave_size;
    uint32_t num_user_sgprs;
    uint32_t lds_bytes;
    uint32_t scratch_bytes_per_wave;
    uint32_t exec_size_bytes;
    uint32_t tidig_comp_cnt;
    bool     wgp_mode;
    bool     tgid_x_en;
    bool     tgid_y_en;
    bool     tgid_z_en;
    bool     tg_size_en;
} gm_native_shader_rsrc_input_t;

typedef struct gm_native_shader_rsrc_regs {
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
} gm_native_shader_rsrc_regs_t;

typedef struct gm_native_compute_dispatch {
    uint64_t code_va;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t compute_resource_limits;
    uint32_t wave_size;
    uint32_t threads[3];
    uint32_t groups[3];
    uint32_t user_data[GM_NATIVE_COMPUTE_MAX_USER_SGPRS];
    uint32_t num_user_sgprs;
    bool     partial_tg_requested; /* Must be false; hardware PARTIAL_TG_EN is rejected. */
    bool     ordered;              /* Clear ORDER_MODE for cross-WG spin passes (e.g. BVH8 Encode*). */
    /* Indirect only: the CP copies the three group counts here for num_workgroups. */
    uint64_t indirect_num_wg_va;
} gm_native_compute_dispatch_t;

static inline uint32_t gm_native_compute_initiator(uint32_t wave_size, bool ordered) {
    const uint32_t init =
        (wave_size == 32u) ? GM_NATIVE_DISP_INITIATOR_W32 : GM_NATIVE_DISP_INITIATOR_W64;
    return ordered ? (init & ~GM_NATIVE_DISP_ORDER_MODE) : init;
}

typedef enum gm_native_barrier_kind {
    GM_NATIVE_BARRIER_L0_COHERENT  = 0, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM (0x00180 GLV_INV|GLK_INV) */
    GM_NATIVE_BARRIER_HOST_VISIBLE = 1, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM (0x1C1C1 GL2_WB|GL2_INV|L0) */
    GM_NATIVE_BARRIER_INDIRECT     = 2, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM (0x18180 GL2_WB|GLV|GLK, PFP) */
    GM_NATIVE_BARRIER_GL2_WB       = 3, /* ACQUIRE_MEM (0x18180 GL2_WB|GLV|GLK, ME; no GL2_INV/GLI) */
    GM_NATIVE_BARRIER_GL2_INV      = 4, /* ACQUIRE_MEM (0x14180 GL2_INV|GLV|GLK, ME; no GL2_WB/GLI) */
} gm_native_barrier_kind_t;

#define GM_NATIVE_BARRIER_DEVICE GM_NATIVE_BARRIER_HOST_VISIBLE

typedef struct gm_native_compute_ib {
    uint32_t *buf;
    uint32_t  len_dw;
    uint32_t  cap_dw;
    bool      overflowed;
    uint32_t  dispatches_emitted;
    uint32_t  l0_barriers_emitted;
    uint32_t  indirect_barriers_emitted;
    uint32_t  host_barriers_emitted;
} gm_native_compute_ib_t;

/* Encoder-level dirty-state shadow tracker for 15-dw steady-state compute dispatches. */
typedef struct gm_native_compute_encoder {
    gm_native_compute_ib_t     *ib;
    gm_native_hazard_tracker_t *hazard; /* Optional per-CB hazard tracker */

    bool     hw_state_valid;
    uint64_t hw_code_va;
    uint32_t hw_rsrc1;
    uint32_t hw_rsrc2;
    uint32_t hw_rsrc3;
    uint32_t hw_limits;
    uint32_t hw_threads[3];
    uint32_t hw_user_data[GM_NATIVE_COMPUTE_MAX_USER_SGPRS];
    uint32_t hw_user_valid_mask;

    /* Dirty-state elision counters */
    uint32_t set_sh_elisions;
    uint32_t user_sgpr_elisions;
    uint32_t direct_dispatches;
    uint32_t indirect_dispatches;
    bool     suppress_auto_hazards; /* MTLDispatchTypeConcurrent; explicit barriers still emit. */
} gm_native_compute_encoder_t;

static inline uint32_t gm_native_gfx12_lds_blocks(uint64_t lds_bytes) {
    return (uint32_t)(((lds_bytes + 1023ull) & ~1023ull) / 512ull);
}

typedef struct gm_native_compute_direct_slice {
    uint32_t start[3];
    uint32_t groups[3];
} gm_native_compute_direct_slice_t;

/* GFX12 limits direct Y/Z dispatch dimensions to 65,535. X remains unsplit. */
static inline uint64_t gm_native_compute_direct_slice_count(const uint32_t groups[3]) {
    if (!groups || groups[0] == 0u || groups[1] == 0u || groups[2] == 0u)
        return 0ull;
    const uint64_t y = ((uint64_t)groups[1] + GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ - 1ull) /
                       GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ;
    const uint64_t z = ((uint64_t)groups[2] + GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ - 1ull) /
                       GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ;
    return y * z;
}

static inline bool gm_native_compute_direct_slice_at(const uint32_t groups[3],
                                                     uint64_t index,
                                                     gm_native_compute_direct_slice_t *out) {
    if (!out) return false;
    const uint64_t count = gm_native_compute_direct_slice_count(groups);
    if (!count || index >= count) return false;
    const uint64_t y_count = ((uint64_t)groups[1] + GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ - 1ull) /
                             GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ;
    const uint64_t y_index = index % y_count;
    const uint64_t z_index = index / y_count;
    const uint64_t y_start = y_index * GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ;
    const uint64_t z_start = z_index * GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ;
    out->start[0] = 0u;
    out->start[1] = (uint32_t)y_start;
    out->start[2] = (uint32_t)z_start;
    out->groups[0] = groups[0];
    const uint64_t y_left = (uint64_t)groups[1] - y_start;
    const uint64_t z_left = (uint64_t)groups[2] - z_start;
    out->groups[1] = (uint32_t)(y_left < GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ
                                    ? y_left : GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ);
    out->groups[2] = (uint32_t)(z_left < GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ
                                    ? z_left : GM_NATIVE_GFX12_MAX_DIRECT_GROUPS_YZ);
    return true;
}

static inline bool gm_native_fold_indirect_grid_total(const uint32_t groups[3],
                                                      uint64_t *out_total) {
    if (!groups || !out_total || groups[0] == 0u || groups[1] == 0u || groups[2] == 0u)
        return false;
    const uint64_t total = (uint64_t)groups[0] * (uint64_t)groups[1] * (uint64_t)groups[2];
    if (total > UINT32_MAX) return false;
    *out_total = total;
    return true;
}

static inline bool gm_native_fold_indirect_grid_id(uint64_t linear_id,
                                                   const uint32_t groups[3],
                                                   uint32_t out_id[3]) {
    uint64_t total = 0ull;
    if (!out_id || !gm_native_fold_indirect_grid_total(groups, &total) || linear_id >= total)
        return false;
    const uint64_t gx = groups[0], gy = groups[1];
    out_id[0] = (uint32_t)(linear_id % gx);
    out_id[1] = (uint32_t)((linear_id / gx) % gy);
    out_id[2] = (uint32_t)(linear_id / (gx * gy));
    return true;
}

/* ---- Ragged dispatchThreads planning & fallback grid decomposition ---- */
typedef enum gm_native_dispatch_threads_mode {
    GM_NATIVE_DT_UNIFORM         = 0, /* Exact multiple of nominal threadgroup size */
    GM_NATIVE_DT_PARTIAL_VARIANT = 1, /* Single dispatch via partial_threadgroups variant */
    GM_NATIVE_DT_DECOMPOSED      = 2, /* GARNET_PARTIAL_TG=0 fallback: 1..8 exact regions */
} gm_native_dispatch_threads_mode_t;

typedef struct gm_native_grid_region {
    uint32_t origin[3]; /* Thread origin in global grid coordinates */
    uint32_t groups[3]; /* Uniform workgroup counts for this region */
    uint32_t local[3];  /* Uniform threads-per-threadgroup for this region */
} gm_native_grid_region_t;

typedef struct gm_native_grid_decomp {
    gm_native_grid_region_t regions[GM_NATIVE_MAX_DECOMPOSED_REGIONS];
    uint32_t                count;
} gm_native_grid_decomp_t;

typedef struct gm_native_dispatch_threads_plan {
    gm_native_dispatch_threads_mode_t mode;
    uint32_t                          grid_dims[3]; /* Exact caller thread dimensions */
    gm_native_grid_decomp_t           decomp;
    bool                              uses_partial_variant;
    bool                              uses_grid_tiles;
    bool                              partial_tg_en; /* Always false on GFX12 */
} gm_native_dispatch_threads_plan_t;

/* ---- Validation & runtime derivation helpers ---- */

static inline bool gm_native_va_is_canonical_48(uint64_t va) {
    const uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

/*
 * Accept both GFX1200 (0x48, Navi 44) and GFX1201 (0x4E, Navi 48) ELF mach values
 * on GFX12 devices because Mesa ACO emits EF_AMDGPU_MACH_AMDGCN_GFX1201 (0x4E)
 * for all GFX12 shaders while LLVM/hardware tooling for Navi 44 may emit 0x48.
 */
static inline bool gm_native_gfx12_elf_mach_valid(bool is_gfx12, uint32_t elf_e_flags) {
    if (!is_gfx12)
        return false;
    const uint32_t mach = elf_e_flags & GM_NATIVE_EF_AMDGPU_MACH_MASK;
    return mach == GM_NATIVE_EF_AMDGPU_MACH_GFX1200 ||
           mach == GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
}

static inline uint16_t gm_native_elf_rd16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static inline uint32_t gm_native_elf_rd32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static inline uint64_t gm_native_elf_rd64_le(const uint8_t *p) {
    return (uint64_t)gm_native_elf_rd32_le(p) |
           ((uint64_t)gm_native_elf_rd32_le(p + 4u) << 32u);
}

static inline bool gm_native_elf_range_ok(size_t total_size, uint64_t offset, uint64_t length) {
    if (offset > (uint64_t)total_size)
        return false;
    return length <= (uint64_t)total_size - offset;
}

/* Validate an SHT_NOTE section containing AMDGPU metadata notes (ELF64 little-endian). */
static inline bool gm_native_gfx12_elf_note_section_valid(const uint8_t *elf,
                                                          size_t elf_size,
                                                          uint64_t section_offset,
                                                          uint64_t section_size) {
    if (!elf || !gm_native_elf_range_ok(elf_size, section_offset, section_size))
        return false;

    uint64_t pos = 0ull;
    bool found = false;
    while (pos < section_size) {
        if (section_size - pos < GM_NATIVE_ELF_NOTE_HDR_SIZE)
            return false;
        const uint8_t *nh = elf + (size_t)(section_offset + pos);
        const uint32_t namesz = gm_native_elf_rd32_le(nh);
        const uint32_t descsz = gm_native_elf_rd32_le(nh + 4u);
        const uint32_t ntype = gm_native_elf_rd32_le(nh + 8u);
        pos += GM_NATIVE_ELF_NOTE_HDR_SIZE;

        const uint64_t name_pad = ((uint64_t)namesz + 3ull) & ~3ull;
        if (name_pad > section_size - pos)
            return false;
        const uint8_t *name = elf + (size_t)(section_offset + pos);
        pos += name_pad;

        if ((uint64_t)descsz > section_size - pos)
            return false;
        pos += (uint64_t)descsz;
        const uint64_t desc_pad = ((uint64_t)descsz + 3ull) & ~3ull;
        const uint64_t pad = desc_pad - (uint64_t)descsz;
        if (pad <= section_size - pos) {
            pos += pad;
        } else if (pos != section_size) {
            return false;
        }

        const bool name_ok = (namesz == 6u && memcmp(name, "AMDGPU", 6u) == 0) ||
                             (namesz == 7u && memcmp(name, "AMDGPU", 6u) == 0 && name[6] == 0u);
        if (!name_ok || ntype != GM_NATIVE_NT_AMDGPU_METADATA || descsz == 0u)
            return false;
        found = true;
    }
    return found;
}

/*
 * Validate a GFX12 AMDGPU ELF64 code object: ELF header, e_machine, GFX12 mach,
 * section bounds, and any SHT_NOTE/.note sections. ACO emits no .note section,
 * so absence of .note is valid; a present .note must carry well-formed AMDGPU
 * metadata (NT_AMDGPU_METADATA) and fail closed on truncation or bad names.
 */
static inline bool gm_native_gfx12_elf_valid(const uint8_t *elf, size_t elf_size, bool is_gfx12) {
    if (!elf || elf_size < GM_NATIVE_ELF64_EHDR_SIZE)
        return false;
    if (elf[0] != GM_NATIVE_ELF_MAGIC0 || elf[1] != GM_NATIVE_ELF_MAGIC1 ||
        elf[2] != GM_NATIVE_ELF_MAGIC2 || elf[3] != GM_NATIVE_ELF_MAGIC3 ||
        elf[4] != GM_NATIVE_ELFCLASS64 || elf[5] != GM_NATIVE_ELFDATA2LSB ||
        elf[6] != GM_NATIVE_EV_CURRENT) {
        return false;
    }

    const uint16_t e_type = gm_native_elf_rd16_le(elf + 16u);
    const uint16_t e_machine = gm_native_elf_rd16_le(elf + 18u);
    const uint32_t e_version = gm_native_elf_rd32_le(elf + 20u);
    const uint64_t e_shoff = gm_native_elf_rd64_le(elf + 40u);
    const uint32_t e_flags = gm_native_elf_rd32_le(elf + 48u);
    const uint16_t e_shentsize = gm_native_elf_rd16_le(elf + 58u);
    const uint16_t e_shnum = gm_native_elf_rd16_le(elf + 60u);
    const uint16_t e_shstrndx = gm_native_elf_rd16_le(elf + 62u);
    if (e_type != GM_NATIVE_ET_REL || e_machine != GM_NATIVE_EM_AMDGPU ||
        e_version != GM_NATIVE_EV_CURRENT) {
        return false;
    }
    if (!gm_native_gfx12_elf_mach_valid(is_gfx12, e_flags))
        return false;

    if (e_shnum == 0u) {
        if (e_shoff != 0ull || e_shstrndx != 0u)
            return false;
        return true;
    }
    if (e_shentsize != GM_NATIVE_ELF64_SHDR_SIZE)
        return false;
    const uint64_t sh_table_bytes = (uint64_t)e_shnum * (uint64_t)GM_NATIVE_ELF64_SHDR_SIZE;
    if (!gm_native_elf_range_ok(elf_size, e_shoff, sh_table_bytes))
        return false;
    if (e_shstrndx != 0u && e_shstrndx >= e_shnum)
        return false;

    uint64_t str_offset = 0ull;
    uint64_t str_size = 0ull;
    const bool have_strtab = (e_shstrndx != 0u);
    if (have_strtab) {
        const uint8_t *sh = elf + (size_t)(e_shoff +
                                           (uint64_t)e_shstrndx * GM_NATIVE_ELF64_SHDR_SIZE);
        const uint32_t sh_type = gm_native_elf_rd32_le(sh + 4u);
        str_offset = gm_native_elf_rd64_le(sh + 24u);
        str_size = gm_native_elf_rd64_le(sh + 32u);
        if (sh_type != GM_NATIVE_SHT_STRTAB ||
            !gm_native_elf_range_ok(elf_size, str_offset, str_size)) {
            return false;
        }
    }

    for (uint16_t i = 0u; i < e_shnum; ++i) {
        const uint8_t *sh = elf + (size_t)(e_shoff +
                                           (uint64_t)i * GM_NATIVE_ELF64_SHDR_SIZE);
        const uint32_t sh_name = gm_native_elf_rd32_le(sh);
        const uint32_t sh_type = gm_native_elf_rd32_le(sh + 4u);
        const uint64_t sh_offset = gm_native_elf_rd64_le(sh + 24u);
        const uint64_t sh_size = gm_native_elf_rd64_le(sh + 32u);

        bool is_dot_note = false;
        if (have_strtab) {
            if ((uint64_t)sh_name >= str_size)
                return false;
            const uint8_t *name = elf + (size_t)(str_offset + sh_name);
            const uint64_t rem = str_size - (uint64_t)sh_name;
            bool terminated = false;
            for (uint64_t j = 0ull; j < rem; ++j) {
                if (name[j] == 0u) {
                    terminated = true;
                    break;
                }
            }
            if (!terminated)
                return false;
            is_dot_note = (rem >= 6ull && memcmp(name, ".note", 6u) == 0);
        }
        if (is_dot_note && sh_type != GM_NATIVE_SHT_NOTE)
            return false;
        if (sh_type == GM_NATIVE_SHT_NOTE) {
            if (!gm_native_gfx12_elf_note_section_valid(elf, elf_size, sh_offset, sh_size))
                return false;
        }
    }
    return true;
}

static inline bool gm_native_gpu_profile_from_geometry(gm_native_gpu_profile_t *out,
                                                       uint32_t gc_version,
                                                       uint32_t num_se,
                                                       uint32_t num_cu_total) {
    if (!out || num_se == 0u || num_cu_total == 0u)
        return false;
    if (gc_version != GM_NATIVE_GC_12_0_0_NAVI44 && gc_version != GM_NATIVE_GC_12_0_1_NAVI48)
        return false;

    const uint64_t max_sa_per_se = 2ull;
    const uint64_t num_se64 = (uint64_t)num_se;
    const uint64_t cu_per_se64 = ((uint64_t)num_cu_total + num_se64 - 1ull) / num_se64;
    /* GFX12 harvests whole WGPs (2 CUs/WGP); round per-SA CU count up to WGP granularity. */
    const uint64_t wgps_per_sa64 =
        ((uint64_t)num_cu_total + (num_se64 * max_sa_per_se * 2ull) - 1ull) /
        (num_se64 * max_sa_per_se * 2ull);
    const uint64_t cu_per_sa64 = wgps_per_sa64 * 2ull;
    if (cu_per_se64 > (uint64_t)UINT32_MAX || cu_per_sa64 > (uint64_t)UINT32_MAX)
        return false;
    uint64_t max_scratch_waves64 = 32ull;
    if (cu_per_sa64 > UINT64_MAX / max_scratch_waves64)
        return false;
    max_scratch_waves64 *= cu_per_sa64;
    if (max_scratch_waves64 > UINT64_MAX / max_sa_per_se)
        return false;
    max_scratch_waves64 *= max_sa_per_se;
    if (max_scratch_waves64 > UINT64_MAX / num_se64)
        return false;
    max_scratch_waves64 *= num_se64;
    if (max_scratch_waves64 < 32ull)
        max_scratch_waves64 = 32ull;
    if (max_scratch_waves64 > (uint64_t)UINT32_MAX)
        return false;

    memset(out, 0, sizeof(*out));
    out->is_gfx12 = true;
    out->gc_version = gc_version;
    out->num_se = num_se;
    out->max_se = num_se;
    out->max_sa_per_se = (uint32_t)max_sa_per_se;
    out->max_good_cu_per_sa = (uint32_t)cu_per_sa64;
    out->max_good_cu_per_se = (uint32_t)cu_per_se64;
    out->num_cu = num_cu_total;
    out->scratch_wavesize_granularity_shift = 8u; /* 256B on GFX11+ */
    out->max_scratch_waves = (uint32_t)max_scratch_waves64;
    out->instr_prefetch_distance = 3u;
    return true;
}

/* Matches Mesa ac_get_compute_resource_limits() for GFX12. */
static inline uint32_t gm_native_derive_compute_resource_limits(const gm_native_gpu_profile_t *prof,
                                                                uint32_t waves_per_workgroup,
                                                                uint32_t max_waves_per_sh) {
    if (!prof || !prof->is_gfx12)
        return 0u;

    uint32_t limits = 0u;
    if (waves_per_workgroup > 0u && (waves_per_workgroup % 4u) == 0u)
        limits |= (1u << 22); /* SIMD_DEST_CNTL */

    if ((prof->max_good_cu_per_se % 4u) != 0u && waves_per_workgroup == 1u)
        limits |= (1u << 23); /* FORCE_SIMD_DIST */

    /* On GFX12, WAVES_PER_SH holds waves per SE. */
    const uint64_t waves_per_se = (uint64_t)max_waves_per_sh * (uint64_t)prof->max_sa_per_se;
    limits |= (uint32_t)(waves_per_se & 0x3FFu);
    return limits;
}

/* Matches Mesa ac_compute_scratch_wavesize() for GFX12 (256B granularity + odd-channel interleave). */
static inline uint32_t gm_native_align_scratch_bytes_per_wave(const gm_native_gpu_profile_t *prof,
                                                              uint32_t raw_bytes_per_wave) {
    if (!prof || !prof->is_gfx12 || raw_bytes_per_wave == 0u)
        return 0u;
    if (prof->scratch_wavesize_granularity_shift >= 32u)
        return 0u;
    const uint32_t gran = 1u << prof->scratch_wavesize_granularity_shift;
    if (raw_bytes_per_wave > UINT32_MAX - (gran - 1u))
        return 0u;
    uint32_t aligned = (raw_bytes_per_wave + gran - 1u) & ~(gran - 1u);
    /* Odd multiple of 256B spreads scratch allocations across GDDR6 memory channels. */
    aligned |= gran;
    return aligned;
}

/* Matches Mesa ac_get_scratch_tmpring_size() for GFX12 (WAVES is per-SE, WAVESIZE in 256B units). */
static inline bool gm_native_derive_scratch_tmpring_size(const gm_native_gpu_profile_t *prof,
                                                         uint32_t num_scratch_waves,
                                                         uint32_t bytes_per_wave,
                                                         uint32_t *out_tmpring_size,
                                                         uint64_t *out_total_bytes) {
    if (!prof || !prof->is_gfx12 || prof->max_se == 0u || !out_tmpring_size || !out_total_bytes)
        return false;
    if (prof->scratch_wavesize_granularity_shift >= 32u)
        return false;
    const uint32_t gran_mask = (1u << prof->scratch_wavesize_granularity_shift) - 1u;
    if ((bytes_per_wave & gran_mask) != 0u)
        return false;

    if (bytes_per_wave == 0u || num_scratch_waves == 0u) {
        *out_tmpring_size = 0u;
        *out_total_bytes = 0ull;
        return true;
    }

    const uint32_t waves_per_se = num_scratch_waves / prof->max_se;
    const uint32_t wavesize_units = bytes_per_wave >> prof->scratch_wavesize_granularity_shift;
    if (waves_per_se == 0u || waves_per_se > 0xFFFu || wavesize_units > 0x3FFFFu)
        return false;

    const uint64_t total_bytes = (uint64_t)num_scratch_waves * (uint64_t)bytes_per_wave;
    if (bytes_per_wave != 0u && total_bytes / (uint64_t)bytes_per_wave != (uint64_t)num_scratch_waves)
        return false;

    *out_tmpring_size = (waves_per_se & 0xFFFu) | ((wavesize_units & 0x3FFFFu) << 12u);
    *out_total_bytes = total_bytes;
    return true;
}

/* Encode GFX12 COMPUTE_PGM_RSRC1/2/3 from ACO ac_shader_config + argument layout. */
static inline bool gm_native_derive_shader_rsrc(const gm_native_gpu_profile_t *prof,
                                                const gm_native_shader_rsrc_input_t *in,
                                                gm_native_shader_rsrc_regs_t *out) {
    if (!prof || !prof->is_gfx12 || !in || !out)
        return false;
    if (in->wave_size != 32u && in->wave_size != 64u)
        return false;
    if (in->num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS)
        return false;
    if (in->lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES)
        return false;
    if ((in->num_shared_vgprs % 8u) != 0u)
        return false;

    const uint32_t vgpr_gran = (in->wave_size == 32u) ? 8u : 4u;
    const uint32_t num_vgprs = in->num_vgprs > 0u ? in->num_vgprs : 1u;
    const uint32_t vgpr_blocks = (num_vgprs - 1u) / vgpr_gran;
    if (vgpr_blocks > 0x3Fu)
        return false;

    const uint32_t rsrc1 =
        (vgpr_blocks & 0x3Fu) |
        ((in->float_mode & 0xFFu) << 12u) |
        (in->wgp_mode ? (1u << 29) : 0u);

    const uint32_t lds_blocks = gm_native_gfx12_lds_blocks(in->lds_bytes);
    const uint32_t rsrc2 =
        (in->scratch_bytes_per_wave > 0u ? 1u : 0u) |
        ((in->num_user_sgprs & 0x1Fu) << 1u) |
        (in->tgid_x_en ? (1u << 7) : 0u) |
        (in->tgid_y_en ? (1u << 8) : 0u) |
        (in->tgid_z_en ? (1u << 9) : 0u) |
        (in->tg_size_en ? (1u << 10) : 0u) |
        ((in->tidig_comp_cnt & 0x3u) << 11u) |
        ((lds_blocks & 0x1FFu) << 15u);

    const uint32_t aligned_exec =
        (in->exec_size_bytes + prof->instr_prefetch_distance * 128u + 127u) & ~127u;
    uint32_t inst_pref_size = (aligned_exec + 127u) / 128u;
    if (inst_pref_size > 128u)
        inst_pref_size = 128u;
    const uint32_t shared_vgpr_blocks = (in->num_shared_vgprs / 8u) & 0xFu;
    const uint32_t rsrc3 = shared_vgpr_blocks | ((inst_pref_size & 0xFFu) << 4u);

    out->rsrc1 = rsrc1;
    out->rsrc2 = rsrc2;
    out->rsrc3 = rsrc3;
    return true;
}

/*
 * Populate a 448-byte Stage Binding Table for nm_air_to_nir compute shaders.
 * Unbound slots are ALWAYS filled with zero_page_gpu_va (never 0x0 BDA).
 */
#define GM_NATIVE_GFX12_MAX_LDS_BLOCKS (GM_NATIVE_GFX12_MAX_LDS_BYTES / 512u)

static inline bool gm_native_lds_budget_fits(uint64_t static_bytes, uint64_t dynamic_bytes) {
    if (static_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES ||
        dynamic_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES)
        return false;
    const uint64_t sb = gm_native_gfx12_lds_blocks(static_bytes);
    const uint64_t db = gm_native_gfx12_lds_blocks(dynamic_bytes);
    return sb <= GM_NATIVE_GFX12_MAX_LDS_BLOCKS &&
           db <= GM_NATIVE_GFX12_MAX_LDS_BLOCKS &&
           sb + db <= GM_NATIVE_GFX12_MAX_LDS_BLOCKS;
}

static inline uint64_t gm_native_align_tgmem_len(uint64_t length) {
    return (length + 15ull) & ~15ull;
}

/**
 * Validate one per-index Metal compute threadgroup-memory length update against
 * the 64 KiB / 128-block GFX12 LDS ceiling including static kernel LDS blocks.
 * Each slot length is rounded up to 16 bytes so subsequent dynamic slot bases
 * remain 16-byte aligned; aggregates are checked without clamping. Returns the
 * resulting dynamic aggregate byte count in out_total.
 */
static inline bool gm_native_validate_tgmem_set_counted(const uint32_t *lens,
                                                       uint32_t count,
                                                       uint64_t index,
                                                       uint64_t length,
                                                       uint64_t static_lds_bytes,
                                                       uint32_t *out_total) {
    if (!lens || !out_total || index >= count ||
        length > GM_NATIVE_GFX12_MAX_LDS_BYTES)
        return false;
    const uint64_t aligned_len = gm_native_align_tgmem_len(length);
    uint64_t sum = 0ull;
    for (uint32_t i = 0u; i < count; ++i) {
        sum += (static_cast<uint64_t>(i) == index)
                   ? aligned_len
                   : gm_native_align_tgmem_len(static_cast<uint64_t>(lens[i]));
    }
    if (sum > GM_NATIVE_GFX12_MAX_LDS_BYTES ||
        !gm_native_lds_budget_fits(static_lds_bytes, sum))
        return false;
    *out_total = static_cast<uint32_t>(sum);
    return true;
}

static inline bool gm_native_validate_tgmem_set_static(const uint32_t lens[12],
                                                       uint64_t index,
                                                       uint64_t length,
                                                       uint64_t static_lds_bytes,
                                                       uint32_t *out_total) {
    return gm_native_validate_tgmem_set_counted(lens, 12u, index, length, static_lds_bytes, out_total);
}

static inline bool gm_native_validate_tgmem_set(const uint32_t lens[12],
                                                uint64_t index,
                                                uint64_t length,
                                                uint32_t *out_total) {
    return gm_native_validate_tgmem_set_static(lens, index, length, 0ull, out_total);
}

static inline bool gm_native_build_stage_table(uint8_t out_table[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES],
                                               const uint64_t *buffer_vas,
                                               uint32_t num_buffers,
                                               uint64_t zero_page_gpu_va,
                                               const uint32_t grid_size[3]) {
    if (!out_table || zero_page_gpu_va == 0ull || !gm_native_va_is_canonical_48(zero_page_gpu_va))
        return false;
    if (num_buffers > GM_NATIVE_STAGE_TABLE_MAX_BUFFERS)
        return false;
    if (num_buffers > 0u && !buffer_vas)
        return false;

    memset(out_table, 0, GM_NATIVE_STAGE_TABLE_TOTAL_BYTES);
    for (uint32_t slot = 0u; slot < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; ++slot) {
        uint64_t va = zero_page_gpu_va;
        if (slot < num_buffers && buffer_vas[slot] != 0ull) {
            if (!gm_native_va_is_canonical_48(buffer_vas[slot]))
                return false;
            va = buffer_vas[slot];
        }
        memcpy(out_table + slot * 8u, &va, sizeof(va));
    }
    if (grid_size) {
        memcpy(out_table + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, grid_size, 3u * sizeof(uint32_t));
    }
    return true;
}

/*
 * Pack GFX12 inline User-SGPR bindings:
 *   s[0:1]  : Stage Binding Table 64-bit GPU VA
 *   s[2:3]  : Tier-2 descriptor heap VA/count (or num_work_groups VA when legacy)
 *   s[4:15] : Up to 6 inline 64-bit buffer VAs selected by inline_buffer_mask
 *             in ascending bit order; unbound slots fall back to zero_page_gpu_va.
 */
static inline bool gm_native_pack_inline_user_sgprs(uint64_t stage_table_va,
                                                    uint64_t s2_s3_value,
                                                    uint32_t inline_buffer_mask,
                                                    const uint64_t *buffer_vas,
                                                    uint32_t num_buffers,
                                                    uint64_t zero_page_gpu_va,
                                                    uint32_t out_user_data[GM_NATIVE_COMPUTE_MAX_USER_SGPRS],
                                                    uint32_t *out_num_sgprs) {
    if (!out_user_data || !out_num_sgprs)
        return false;
    if (stage_table_va == 0ull || !gm_native_va_is_canonical_48(stage_table_va))
        return false;
    if (zero_page_gpu_va == 0ull || !gm_native_va_is_canonical_48(zero_page_gpu_va))
        return false;
    if (num_buffers > GM_NATIVE_STAGE_TABLE_MAX_BUFFERS)
        return false;
    if (num_buffers > 0u && !buffer_vas)
        return false;
    /* Slot 31 is reserved for the Stage Binding Table itself. */
    if ((inline_buffer_mask & (1u << 31u)) != 0u)
        return false;

    uint32_t inline_count = 0u;
    for (uint32_t m = inline_buffer_mask; m != 0u; m &= (m - 1u))
        ++inline_count;
    if (inline_count > GM_NATIVE_COMPUTE_MAX_INLINE_BUFFERS)
        return false;

    memset(out_user_data, 0, GM_NATIVE_COMPUTE_MAX_USER_SGPRS * sizeof(uint32_t));
    out_user_data[0] = (uint32_t)(stage_table_va & 0xFFFFFFFFull);
    out_user_data[1] = (uint32_t)(stage_table_va >> 32);
    out_user_data[2] = (uint32_t)(s2_s3_value & 0xFFFFFFFFull);
    out_user_data[3] = (uint32_t)(s2_s3_value >> 32);

    uint32_t sgpr = 4u;
    for (uint32_t slot = 0u; slot < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; ++slot) {
        if ((inline_buffer_mask & (1u << slot)) == 0u)
            continue;
        uint64_t va = zero_page_gpu_va;
        if (slot < num_buffers && buffer_vas[slot] != 0ull) {
            if (!gm_native_va_is_canonical_48(buffer_vas[slot]))
                return false;
            va = buffer_vas[slot];
        }
        out_user_data[sgpr++] = (uint32_t)(va & 0xFFFFFFFFull);
        out_user_data[sgpr++] = (uint32_t)(va >> 32);
    }

    *out_num_sgprs = sgpr;
    return true;
}

/* ---- Ragged dispatchThreads planning & fallback decomposition ---- */

/* Parse GARNET_PARTIAL_TG: default true; "0"/"false"/"off"/"no" select grid decomposition. */
static inline bool gm_native_partial_tg_env_enabled(const char *env_override) {
    const char *val = env_override ? env_override : getenv("GARNET_PARTIAL_TG");
    if (!val || val[0] == '\0')
        return true;
    if (strcmp(val, "0") == 0 ||
        gm_native_hazard_str_eq_nocase(val, "false") ||
        gm_native_hazard_str_eq_nocase(val, "off") ||
        gm_native_hazard_str_eq_nocase(val, "no")) {
        return false;
    }
    return true;
}

/*
 * Decompose an arbitrary 3D thread grid into up to 8 exact, non-overlapping
 * uniform workgroup regions so hardware PARTIAL_TG_EN remains strictly 0 when
 * GARNET_PARTIAL_TG=0 is selected.
 */
static inline bool gm_native_decompose_compute_grid(const uint32_t threads[3],
                                                    const uint32_t nom_local[3],
                                                    gm_native_grid_decomp_t *out) {
    if (!threads || !nom_local || !out)
        return false;
    if (threads[0] == 0u || threads[1] == 0u || threads[2] == 0u)
        return false;
    if (nom_local[0] == 0u || nom_local[1] == 0u || nom_local[2] == 0u)
        return false;
    const uint64_t nom_total =
        (uint64_t)nom_local[0] * (uint64_t)nom_local[1] * (uint64_t)nom_local[2];
    if (nom_total > 1024ull)
        return false;

    typedef struct {
        uint32_t origin;
        uint32_t groups;
        uint32_t local;
    } axis_span_t;

    axis_span_t spans[3][2];
    uint32_t span_cnt[3] = {0u, 0u, 0u};

    for (uint32_t a = 0u; a < 3u; ++a) {
        const uint32_t full = threads[a] / nom_local[a];
        const uint32_t rem = threads[a] % nom_local[a];
        if (full > 0u) {
            spans[a][span_cnt[a]].origin = 0u;
            spans[a][span_cnt[a]].groups = full;
            spans[a][span_cnt[a]].local = nom_local[a];
            span_cnt[a]++;
        }
        if (rem > 0u) {
            spans[a][span_cnt[a]].origin = full * nom_local[a];
            spans[a][span_cnt[a]].groups = 1u;
            spans[a][span_cnt[a]].local = rem;
            span_cnt[a]++;
        }
    }

    memset(out, 0, sizeof(*out));
    for (uint32_t iz = 0u; iz < span_cnt[2]; ++iz) {
        for (uint32_t iy = 0u; iy < span_cnt[1]; ++iy) {
            for (uint32_t ix = 0u; ix < span_cnt[0]; ++ix) {
                gm_native_grid_region_t *r = &out->regions[out->count++];
                r->origin[0] = spans[0][ix].origin;
                r->origin[1] = spans[1][iy].origin;
                r->origin[2] = spans[2][iz].origin;
                r->groups[0] = spans[0][ix].groups;
                r->groups[1] = spans[1][iy].groups;
                r->groups[2] = spans[2][iz].groups;
                r->local[0] = spans[0][ix].local;
                r->local[1] = spans[1][iy].local;
                r->local[2] = spans[2][iz].local;
            }
        }
    }
    return out->count >= 1u && out->count <= GM_NATIVE_MAX_DECOMPOSED_REGIONS;
}

static inline bool gm_native_plan_dispatch_threads(const uint32_t threads[3],
                                                   const uint32_t nom_local[3],
                                                   bool uses_grid_tiles,
                                                   bool partial_tg_enabled,
                                                   gm_native_dispatch_threads_plan_t *out) {
    if (!threads || !nom_local || !out)
        return false;
    if (threads[0] == 0u || threads[1] == 0u || threads[2] == 0u)
        return false;
    if (nom_local[0] == 0u || nom_local[1] == 0u || nom_local[2] == 0u)
        return false;
    const uint64_t nom_total =
        (uint64_t)nom_local[0] * (uint64_t)nom_local[1] * (uint64_t)nom_local[2];
    if (nom_total > 1024ull)
        return false;

    memset(out, 0, sizeof(*out));
    out->grid_dims[0] = threads[0];
    out->grid_dims[1] = threads[1];
    out->grid_dims[2] = threads[2];
    out->uses_grid_tiles = uses_grid_tiles;
    out->partial_tg_en = false; /* Strictly 0 on GFX12. */

    const bool uniform = ((threads[0] % nom_local[0]) == 0u) &&
                         ((threads[1] % nom_local[1]) == 0u) &&
                         ((threads[2] % nom_local[2]) == 0u);
    if (uniform) {
        out->mode = GM_NATIVE_DT_UNIFORM;
        out->uses_partial_variant = false;
        out->decomp.count = 1u;
        for (uint32_t a = 0u; a < 3u; ++a) {
            out->decomp.regions[0].origin[a] = 0u;
            out->decomp.regions[0].groups[a] = threads[a] / nom_local[a];
            out->decomp.regions[0].local[a] = nom_local[a];
        }
        return true;
    }

    if (partial_tg_enabled) {
        out->mode = GM_NATIVE_DT_PARTIAL_VARIANT;
        out->uses_partial_variant = true;
        out->decomp.count = 1u;
        gm_native_grid_region_t *r = &out->decomp.regions[0];
        r->origin[0] = r->origin[1] = r->origin[2] = 0u;
        if (uses_grid_tiles) {
            /* Partition-oblivious kernels run at fixed [256, 1, 1] ceil grid. */
            r->local[0] = GM_NATIVE_GRID_TILE_WORKGROUP_X;
            r->local[1] = 1u;
            r->local[2] = 1u;
            r->groups[0] = (threads[0] + GM_NATIVE_GRID_TILE_WORKGROUP_X - 1u) /
                           GM_NATIVE_GRID_TILE_WORKGROUP_X;
            r->groups[1] = threads[1];
            r->groups[2] = threads[2];
        } else {
            /* Partition-observing kernels run at nominal workgroup ceil grid. */
            for (uint32_t a = 0u; a < 3u; ++a) {
                r->local[a] = nom_local[a];
                r->groups[a] = (uint32_t)(((uint64_t)threads[a] + (uint64_t)nom_local[a] - 1ull) /
                                          (uint64_t)nom_local[a]);
            }
        }
        return true;
    }

    out->mode = GM_NATIVE_DT_DECOMPOSED;
    out->uses_partial_variant = false;
    return gm_native_decompose_compute_grid(threads, nom_local, &out->decomp);
}

/* ---- Pure GFX12 compute PM4 IB builder ---- */

static inline bool gm_native_ib_init(gm_native_compute_ib_t *ib, uint32_t *buf, uint32_t cap_dw) {
    if (!ib || !buf || cap_dw < 32u)
        return false;
    memset(ib, 0, sizeof(*ib));
    ib->buf = buf;
    ib->cap_dw = cap_dw;
    return true;
}

static inline bool gm_native_ib_reserve(gm_native_compute_ib_t *ib, uint32_t need_dw) {
    if (!ib || !ib->buf || ib->overflowed)
        return false;
    if (need_dw > ib->cap_dw || ib->len_dw > ib->cap_dw - need_dw) {
        ib->overflowed = true;
        return false;
    }
    return true;
}

static inline void gm_native_ib_put(gm_native_compute_ib_t *ib, uint32_t dw) {
    ib->buf[ib->len_dw++] = dw;
}

static inline void gm_native_ib_emit_sh_seq(gm_native_compute_ib_t *ib,
                                            uint32_t byte_reg,
                                            const uint32_t *vals,
                                            uint32_t count) {
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_SET_SH_REG, count));
    gm_native_ib_put(ib, gm_native_gfx12_sh_reg_off(byte_reg));
    for (uint32_t i = 0u; i < count; ++i)
        gm_native_ib_put(ib, vals[i]);
}

/*
 * Emit GFX12 compute queue IB preamble:
 * - COMPUTE_STATIC_THREAD_MGMT_SE0..3 = 0xFFFFFFFF
 * - COMPUTE_DISPATCH_INTERLEAVE = 64
 * - COMPUTE_START_X/Y/Z = 0
 * - When scratch_tmpring_size != 0: R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI +
 *   R_00B860_COMPUTE_TMPRING_SIZE (never legacy shader-symbol scratch patching).
 */
static inline uint32_t gm_native_compute_interleave_from_env(const char *env_val) {
    if (!env_val || env_val[0] == '\0')
        return GM_NATIVE_COMPUTE_DISPATCH_INTERLEAVE_1D_64;
    if (strcmp(env_val, "64") == 0)  return 64u;
    if (strcmp(env_val, "128") == 0) return 128u;
    if (strcmp(env_val, "256") == 0) return 256u;
    if (strcmp(env_val, "512") == 0) return 512u;
    return GM_NATIVE_COMPUTE_DISPATCH_INTERLEAVE_1D_64;
}

static inline bool gm_native_umq_skip_ib_end_barrier(bool umq_active,
                                                     bool has_waits_or_signals,
                                                     const char *force_ib_end_env) {
    if (!umq_active || has_waits_or_signals)
        return false;
    if (force_ib_end_env && force_ib_end_env[0] == '1' && force_ib_end_env[1] == '\0')
        return false;
    return true;
}

static inline gm_native_barrier_kind_t gm_native_ib_start_barrier_kind(bool code_icache_dirty,
                                                                       bool skip_start_barrier) {
    if (code_icache_dirty)
        return GM_NATIVE_BARRIER_HOST_VISIBLE;
    return skip_start_barrier ? GM_NATIVE_BARRIER_L0_COHERENT : GM_NATIVE_BARRIER_GL2_INV;
}

static inline bool gm_native_ib_emit_preamble(gm_native_compute_ib_t *ib,
                                              uint64_t scratch_gpu_va,
                                              uint32_t scratch_tmpring_size) {
    const bool has_scratch = (scratch_tmpring_size != 0u);
    if (has_scratch) {
        if (scratch_gpu_va == 0ull ||
            (scratch_gpu_va & (GM_NATIVE_GFX12_SCRATCH_ALIGN_BYTES - 1u)) != 0ull ||
            !gm_native_va_is_canonical_48(scratch_gpu_va)) {
            return false;
        }
    }

    const uint32_t need_dw = 4u + 4u + 3u + 5u + (has_scratch ? (4u + 3u) : 0u);
    if (!gm_native_ib_reserve(ib, need_dw))
        return false;

    const uint32_t se_all[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    const uint32_t interleave = gm_native_compute_interleave_from_env(getenv("GARNET_COMPUTE_INTERLEAVE"));
    const uint32_t start_zero[3] = {0u, 0u, 0u};

    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B858_COMPUTE_STATIC_THREAD_MGMT_SE0, se_all, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2, se_all, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE, &interleave, 1u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B810_COMPUTE_START_X, start_zero, 3u);

    if (has_scratch) {
        const uint32_t scratch_base[2] = {
            (uint32_t)(scratch_gpu_va >> 8),
            (uint32_t)((scratch_gpu_va >> 40) & 0xFFu),
        };
        gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO,
                                 scratch_base, 2u);
        gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE,
                                 &scratch_tmpring_size, 1u);
    }
    return true;
}

/* Points the texture units of a compute queue at the border color table, which has to be 256-byte
 * aligned. The graphics state has its own copy of this address. */
static inline bool gm_native_ib_emit_border_colors(gm_native_compute_ib_t *ib, uint64_t table_va) {
    if (table_va == 0ull || (table_va & 0xFFull) != 0ull || !gm_native_va_is_canonical_48(table_va) ||
        !gm_native_ib_reserve(ib, 4u))
        return false;
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_SET_UCONFIG_REG, 2u));
    gm_native_ib_put(ib, (GM_NATIVE_R_030E00_TA_CS_BC_BASE_ADDR - 0x00030000u) >> 2);
    gm_native_ib_put(ib, (uint32_t)(table_va >> 8));
    gm_native_ib_put(ib, (uint32_t)((table_va >> 40) & 0xFFu));
    return true;
}

static inline bool gm_native_validate_dispatch_common(const gm_native_compute_dispatch_t *d,
                                                      bool check_groups) {
    if (!d)
        return false;
    /* Hardware PARTIAL_TG_EN is strictly disallowed on GFX12. */
    if (d->partial_tg_requested)
        return false;
    if (d->code_va == 0ull || (d->code_va & (GM_NATIVE_GFX12_CODE_ALIGN_BYTES - 1u)) != 0ull ||
        !gm_native_va_is_canonical_48(d->code_va)) {
        return false;
    }
    if (d->wave_size != 32u && d->wave_size != 64u)
        return false;
    if (d->num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS)
        return false;
    if (d->threads[0] == 0u || d->threads[1] == 0u || d->threads[2] == 0u)
        return false;
    const uint64_t tg_total =
        (uint64_t)d->threads[0] * (uint64_t)d->threads[1] * (uint64_t)d->threads[2];
    if (tg_total > 1024ull)
        return false;
    if (check_groups && (d->groups[0] == 0u || d->groups[1] == 0u || d->groups[2] == 0u))
        return false;
    return true;
}

static inline bool gm_native_ib_emit_dispatch(gm_native_compute_ib_t *ib,
                                              const gm_native_compute_dispatch_t *d) {
    if (!ib || !gm_native_validate_dispatch_common(d, true))
        return false;

    const uint32_t user_dw = d->num_user_sgprs > 0u ? (2u + d->num_user_sgprs) : 0u;
    /* PGM_LO/HI (4) + RSRC1/2 (4) + RSRC3 (3) + LIMITS (3) + NUM_THREAD (5) + USER_DATA + DISPATCH_DIRECT (5) */
    const uint32_t need_dw = 4u + 4u + 3u + 3u + 5u + user_dw + 5u;
    if (!gm_native_ib_reserve(ib, need_dw))
        return false;

    const uint32_t pgm[2] = {
        (uint32_t)(d->code_va >> 8),
        (uint32_t)(d->code_va >> 40),
    };
    const uint32_t r12[2] = {d->rsrc1, d->rsrc2};

    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B830_COMPUTE_PGM_LO, pgm, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1, r12, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3, &d->rsrc3, 1u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B854_COMPUTE_RESOURCE_LIMITS,
                             &d->compute_resource_limits, 1u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X, d->threads, 3u);
    if (d->num_user_sgprs > 0u) {
        gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0,
                                 d->user_data, d->num_user_sgprs);
    }

    const uint32_t initiator = gm_native_compute_initiator(d->wave_size, d->ordered);
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u));
    gm_native_ib_put(ib, d->groups[0]);
    gm_native_ib_put(ib, d->groups[1]);
    gm_native_ib_put(ib, d->groups[2]);
    gm_native_ib_put(ib, initiator);

    ib->dispatches_emitted++;
    return true;
}

static inline bool gm_native_ib_emit_barrier(gm_native_compute_ib_t *ib,
                                             gm_native_barrier_kind_t kind) {
    if (!gm_native_ib_reserve(ib, 10u))
        return false;

    uint32_t gcr_cntl = GM_NATIVE_GCR_CNTL_L0_COHERENT;
    if (kind == GM_NATIVE_BARRIER_HOST_VISIBLE)
        gcr_cntl = GM_NATIVE_GCR_CNTL_HOST_VISIBLE;
    else if (kind == GM_NATIVE_BARRIER_INDIRECT)
        gcr_cntl = GM_NATIVE_GCR_CNTL_INDIRECT;
    else if (kind == GM_NATIVE_BARRIER_GL2_WB)
        gcr_cntl = GM_NATIVE_GCR_CNTL_GL2_WB_L0_INV;
    else if (kind == GM_NATIVE_BARRIER_GL2_INV)
        gcr_cntl = GM_NATIVE_GCR_CNTL_GL2_INV_L0_INV;

    /* EVENT_WRITE(CS_PARTIAL_FLUSH) */
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_EVENT_WRITE, 0u));
    gm_native_ib_put(ib, GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH);

    /* ACQUIRE_MEM (MEC COHER_SIZE_HI = 0xFF) */
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_ACQUIRE_MEM, 6u));
    gm_native_ib_put(ib, 0x00000000u);                  /* CP_COHER_CNTL (unused on GFX10+) */
    gm_native_ib_put(ib, 0xFFFFFFFFu);                  /* COHER_SIZE */
    gm_native_ib_put(ib, GM_NATIVE_MEC_COHER_SIZE_HI);  /* COHER_SIZE_HI */
    gm_native_ib_put(ib, 0x00000000u);                  /* COHER_BASE */
    gm_native_ib_put(ib, 0x00000000u);                  /* COHER_BASE_HI */
    gm_native_ib_put(ib, GM_NATIVE_ACQUIRE_POLL_INTERVAL);
    gm_native_ib_put(ib, gcr_cntl);

    if (kind == GM_NATIVE_BARRIER_HOST_VISIBLE ||
        kind == GM_NATIVE_BARRIER_GL2_WB ||
        kind == GM_NATIVE_BARRIER_GL2_INV)
        ib->host_barriers_emitted++;
    else if (kind == GM_NATIVE_BARRIER_INDIRECT)
        ib->indirect_barriers_emitted++;
    else
        ib->l0_barriers_emitted++;
    return true;
}

/* First IB in front of a GPU-written compute IB, padded to 8 dwords. Its barrier is the
 * dependency on whatever the compute queue ran before (docs/INVARIANTS.md): queue order
 * alone does not wait for earlier dispatches. */
static inline bool gm_native_ib_emit_external_prologue(gm_native_compute_ib_t *ib,
                                                       uint64_t scratch_gpu_va,
                                                       uint32_t scratch_tmpring_size,
                                                       uint64_t border_color_va) {
    if (!gm_native_ib_emit_barrier(ib, GM_NATIVE_BARRIER_HOST_VISIBLE) ||
        !gm_native_ib_emit_preamble(ib, scratch_gpu_va, scratch_tmpring_size) ||
        !gm_native_ib_emit_border_colors(ib, border_color_va))
        return false;
    while ((ib->len_dw & 7u) != 0u) {
        if (ib->len_dw >= ib->cap_dw)
            return false;
        ib->buf[ib->len_dw++] = GM_NATIVE_PM4_PKT3_NOP1;
    }
    return true;
}

/* ---- GFX12 RELEASE_MEM(TIMESTAMP) encodings (compute ring / MEC) ---- */
#define GM_NATIVE_PM4_EVENT_BOTTOM_OF_PIPE_TS              0x28u
#define GM_NATIVE_PM4_EVENT_INDEX_TS_FENCE                 5u
#define GM_NATIVE_RM_GL2_INV                               (1u << 20)
#define GM_NATIVE_RM_GL2_WB                                (1u << 21)
#define GM_NATIVE_RM_SEQ_FORWARD                           (1u << 22)
#define GM_NATIVE_RM_CACHE_POLICY_BYPASS                   (3u << 25)
#define GM_NATIVE_RM_DATA_SEL_TIMESTAMP                    3u
#define GM_NATIVE_RM_INT_SEL_NONE                          0u
#define GM_NATIVE_RM_INT_SEL_SEND_INT                      2u
#define GM_NATIVE_RM_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM    3u

/* Emit 8-dword GFX12 compute-ring RELEASE_MEM writing the 64-bit hardware GPU
 * timestamp (100 MHz SMUIO Golden TSC domain) with WR_CONFIRM after prior waves
 * reach bottom of pipe. Rejects null, misaligned, non-canonical 48-bit VAs, and
 * insufficient IB space without writing partial dwords. */
static inline bool gm_native_ib_emit_release_mem_timestamp(gm_native_compute_ib_t *ib,
                                                           uint64_t dst_gpu_va,
                                                           bool inv_l2, bool wb_l2) {
    if (!ib || dst_gpu_va == 0ull || (dst_gpu_va & 7ull) != 0ull ||
        !gm_native_va_is_canonical_48(dst_gpu_va)) {
        return false;
    }
    if (!gm_native_ib_reserve(ib, 8u))
        return false;

    const uint32_t dw1 =
        (GM_NATIVE_PM4_EVENT_BOTTOM_OF_PIPE_TS & 0x3Fu) |
        (GM_NATIVE_PM4_EVENT_INDEX_TS_FENCE << 8) |
        (inv_l2 ? GM_NATIVE_RM_GL2_INV : 0u) |
        (wb_l2 ? GM_NATIVE_RM_GL2_WB : 0u) |
        GM_NATIVE_RM_SEQ_FORWARD |
        GM_NATIVE_RM_CACHE_POLICY_BYPASS;
    const uint32_t dw2 =
        (GM_NATIVE_RM_DATA_SEL_TIMESTAMP << 29) |
        (GM_NATIVE_RM_INT_SEL_SEND_DATA_AFTER_WR_CONFIRM << 24);

    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_RELEASE_MEM, 6u));
    gm_native_ib_put(ib, dw1);
    gm_native_ib_put(ib, dw2);
    gm_native_ib_put(ib, (uint32_t)(dst_gpu_va & 0xFFFFFFF8ull));
    gm_native_ib_put(ib, (uint32_t)(dst_gpu_va >> 32));
    gm_native_ib_put(ib, 0u);
    gm_native_ib_put(ib, 0u);
    gm_native_ib_put(ib, 0u);
    return true;
}

/* Pad IB to 8-dword MEC alignment without an IB-end barrier (for UMQ submits
 * where ac_darwin_umq.c emits RELEASE_MEM(CS_DONE|GL2_WB) immediately after IB). */
static inline bool gm_native_ib_pad_only(gm_native_compute_ib_t *ib) {
    const uint32_t pad = (8u - (ib->len_dw & 7u)) & 7u;
    if (!gm_native_ib_reserve(ib, pad))
        return false;
    for (uint32_t i = 0u; i < pad; ++i)
        gm_native_ib_put(ib, GM_NATIVE_PM4_PKT3_NOP1);
    return true;
}

/* Emit IB-end visibility barrier and pad to 8-dword MEC alignment. */
static inline bool gm_native_ib_finalize_ex(gm_native_compute_ib_t *ib,
                                            gm_native_barrier_kind_t end_kind) {
    if (!gm_native_ib_emit_barrier(ib, end_kind))
        return false;
    return gm_native_ib_pad_only(ib);
}

/* Emit IB-end host-visibility flush (0x1C1C1) and pad to 8-dword MEC alignment. */
static inline bool gm_native_ib_finalize(gm_native_compute_ib_t *ib) {
    return gm_native_ib_finalize_ex(ib, GM_NATIVE_BARRIER_HOST_VISIBLE);
}

/* ---- Stateful compute encoder with dirty-state elision & hazard tracking ---- */

static inline bool gm_native_encoder_init(gm_native_compute_encoder_t *enc,
                                          gm_native_compute_ib_t *ib,
                                          gm_native_hazard_tracker_t *hazard) {
    if (!enc || !ib || !ib->buf)
        return false;
    memset(enc, 0, sizeof(*enc));
    enc->ib = ib;
    enc->hazard = hazard;
    return true;
}

static inline void gm_native_encoder_invalidate_state(gm_native_compute_encoder_t *enc) {
    if (!enc)
        return;
    enc->hw_state_valid = false;
    enc->hw_user_valid_mask = 0u;
}

static inline uint32_t gm_native_encoder_user_dirty_dw(uint32_t dirty_mask) {
    uint32_t dwords = 0u;
    uint32_t i = 0u;
    while (i < GM_NATIVE_COMPUTE_MAX_USER_SGPRS) {
        if ((dirty_mask & (1u << i)) == 0u) {
            ++i;
            continue;
        }
        uint32_t run = 0u;
        while (i + run < GM_NATIVE_COMPUTE_MAX_USER_SGPRS &&
               (dirty_mask & (1u << (i + run))) != 0u) {
            ++run;
        }
        dwords += 2u + run;
        i += run;
    }
    return dwords;
}

static inline bool gm_native_encoder_emit_hazard_barrier(gm_native_compute_encoder_t *enc,
                                                         gm_native_hazard_action_t action) {
    if (action == GM_NATIVE_HAZARD_NONE)
        return true;
    gm_native_barrier_kind_t kind = GM_NATIVE_BARRIER_L0_COHERENT;
    if (action == GM_NATIVE_HAZARD_INDIRECT)
        kind = GM_NATIVE_BARRIER_INDIRECT;
    else if (action == GM_NATIVE_HAZARD_DEVICE)
        kind = GM_NATIVE_BARRIER_HOST_VISIBLE;
    return gm_native_ib_emit_barrier(enc->ib, kind);
}

static inline bool gm_native_encoder_flush_state_and_reserve(gm_native_compute_encoder_t *enc,
                                                             const gm_native_compute_dispatch_t *d,
                                                             uint32_t dispatch_dw) {
    const bool need_pgm = !enc->hw_state_valid || (enc->hw_code_va != d->code_va);
    const bool need_rsrc12 = !enc->hw_state_valid ||
                             (enc->hw_rsrc1 != d->rsrc1) ||
                             (enc->hw_rsrc2 != d->rsrc2);
    const bool need_rsrc3 = !enc->hw_state_valid || (enc->hw_rsrc3 != d->rsrc3);
    const bool need_limits = !enc->hw_state_valid ||
                             (enc->hw_limits != d->compute_resource_limits);
    const bool need_threads = !enc->hw_state_valid ||
                              (enc->hw_threads[0] != d->threads[0]) ||
                              (enc->hw_threads[1] != d->threads[1]) ||
                              (enc->hw_threads[2] != d->threads[2]);

    uint32_t dirty_user_mask = 0u;
    uint32_t elided_user = 0u;
    for (uint32_t i = 0u; i < d->num_user_sgprs; ++i) {
        const uint32_t bit = 1u << i;
        if ((enc->hw_user_valid_mask & bit) != 0u &&
            enc->hw_user_data[i] == d->user_data[i]) {
            ++elided_user;
            continue;
        }
        dirty_user_mask |= bit;
    }

    uint32_t need_dw = dispatch_dw;
    if (need_pgm)     need_dw += 4u;
    if (need_rsrc12)  need_dw += 4u;
    if (need_rsrc3)   need_dw += 3u;
    if (need_limits)  need_dw += 3u;
    if (need_threads) need_dw += 5u;
    need_dw += gm_native_encoder_user_dirty_dw(dirty_user_mask);

    if (!gm_native_ib_reserve(enc->ib, need_dw))
        return false;

    if (need_pgm) {
        const uint32_t pgm[2] = {
            (uint32_t)(d->code_va >> 8),
            (uint32_t)(d->code_va >> 40),
        };
        gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B830_COMPUTE_PGM_LO, pgm, 2u);
        enc->hw_code_va = d->code_va;
    } else {
        enc->set_sh_elisions++;
    }

    if (need_rsrc12) {
        const uint32_t r12[2] = {d->rsrc1, d->rsrc2};
        gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1, r12, 2u);
        enc->hw_rsrc1 = d->rsrc1;
        enc->hw_rsrc2 = d->rsrc2;
    } else {
        enc->set_sh_elisions++;
    }

    if (need_rsrc3) {
        gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3, &d->rsrc3, 1u);
        enc->hw_rsrc3 = d->rsrc3;
    } else {
        enc->set_sh_elisions++;
    }

    if (need_limits) {
        gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B854_COMPUTE_RESOURCE_LIMITS,
                                 &d->compute_resource_limits, 1u);
        enc->hw_limits = d->compute_resource_limits;
    } else {
        enc->set_sh_elisions++;
    }

    if (need_threads) {
        gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X, d->threads, 3u);
        enc->hw_threads[0] = d->threads[0];
        enc->hw_threads[1] = d->threads[1];
        enc->hw_threads[2] = d->threads[2];
    } else {
        enc->set_sh_elisions++;
    }

    /* Emit coalesced contiguous runs of dirty COMPUTE_USER_DATA registers. */
    uint32_t i = 0u;
    while (i < GM_NATIVE_COMPUTE_MAX_USER_SGPRS) {
        if ((dirty_user_mask & (1u << i)) == 0u) {
            ++i;
            continue;
        }
        uint32_t run = 0u;
        while (i + run < GM_NATIVE_COMPUTE_MAX_USER_SGPRS &&
               (dirty_user_mask & (1u << (i + run))) != 0u) {
            ++run;
        }
        gm_native_ib_emit_sh_seq(enc->ib, GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0 + i * 4u,
                                 &d->user_data[i], run);
        for (uint32_t j = 0u; j < run; ++j) {
            enc->hw_user_data[i + j] = d->user_data[i + j];
            enc->hw_user_valid_mask |= (1u << (i + j));
        }
        i += run;
    }
    enc->user_sgpr_elisions += elided_user;
    enc->hw_state_valid = true;
    return true;
}

/*
 * Emit a direct compute dispatch with dirty-state elision and optional
 * automatic hazard evaluation. Steady-state unchanged dispatches emit only
 * 5-dw DISPATCH_DIRECT (+ 10-dw L0 barrier if hazard) = 15 dw/dispatch.
 */
static inline bool gm_native_encoder_emit_dispatch(gm_native_compute_encoder_t *enc,
                                                   const gm_native_compute_dispatch_t *d,
                                                   const gm_native_hazard_op_t *hazard_op) {
    if (!enc || !enc->ib || !gm_native_validate_dispatch_common(d, true))
        return false;

    if (enc->hazard && hazard_op && !enc->suppress_auto_hazards) {
        const gm_native_hazard_action_t act =
            gm_native_hazard_evaluate_and_record(enc->hazard, hazard_op);
        if (!gm_native_encoder_emit_hazard_barrier(enc, act))
            return false;
    }

    if (!gm_native_encoder_flush_state_and_reserve(enc, d, 5u))
        return false;

    const uint32_t initiator = gm_native_compute_initiator(d->wave_size, d->ordered);
    gm_native_ib_put(enc->ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u));
    gm_native_ib_put(enc->ib, d->groups[0]);
    gm_native_ib_put(enc->ib, d->groups[1]);
    gm_native_ib_put(enc->ib, d->groups[2]);
    gm_native_ib_put(enc->ib, initiator);

    enc->ib->dispatches_emitted++;
    enc->direct_dispatches++;
    return true;
}

/*
 * Emit an indirect compute dispatch (DISPATCH_INDIRECT, 4 dwords) with
 * automatic GM_NATIVE_BARRIER_INDIRECT (0x18180) hazard insertion when the
 * indirect argument buffer was written earlier in the command buffer.
 */
static inline bool gm_native_encoder_emit_dispatch_indirect(gm_native_compute_encoder_t *enc,
                                                            const gm_native_compute_dispatch_t *d,
                                                            uint64_t indirect_args_va,
                                                            uint64_t indirect_bo_id,
                                                            uint64_t indirect_offset,
                                                            const gm_native_hazard_op_t *hazard_op,
                                                            uint64_t dispatch_args_va = 0ull) {
    if (!enc || !enc->ib || !gm_native_validate_dispatch_common(d, false))
        return false;
    if (indirect_args_va == 0ull || (indirect_args_va & 3ull) != 0ull ||
        !gm_native_va_is_canonical_48(indirect_args_va)) {
        return false;
    }

    if (enc->hazard && !enc->suppress_auto_hazards) {
        gm_native_bo_access_t combined[65];
        uint32_t n = 0u;
        gm_native_hazard_op_t eff = {};
        if (hazard_op) {
            eff = *hazard_op;
            if (hazard_op->count > 64u)
                return false;
            for (uint32_t i = 0u; i < hazard_op->count; ++i)
                combined[n++] = hazard_op->accesses[i];
        }
        combined[n].bo_id = indirect_bo_id ? indirect_bo_id : indirect_args_va;
        combined[n].offset = indirect_bo_id ? indirect_offset : 0ull;
        combined[n].size = indirect_bo_id ? 12ull : 0ull; /* 3 x uint32_t indirect args */
        combined[n].flags = GM_NATIVE_HAZARD_ACCESS_INDIRECT;
        ++n;

        eff.accesses = combined;
        eff.count = n;
        eff.is_indirect_dispatch = true;

        const gm_native_hazard_action_t act =
            gm_native_hazard_evaluate_and_record(enc->hazard, &eff);
        if (!gm_native_encoder_emit_hazard_barrier(enc, act))
            return false;
    }

    const uint64_t nwg = d->indirect_num_wg_va;
    const uint64_t dispatch_va = dispatch_args_va ? dispatch_args_va : indirect_args_va;
    if ((dispatch_va & 3ull) != 0ull || !gm_native_va_is_canonical_48(dispatch_va))
        return false;
    if (nwg != 0ull && ((nwg & 3ull) != 0ull || !gm_native_va_is_canonical_48(nwg)))
        return false;
    if (!gm_native_encoder_flush_state_and_reserve(enc, d, nwg ? 22u : 4u))
        return false;

    /* After the hazard barrier, so the counts are the ones the dispatch reads. */
    for (uint32_t i = 0u; nwg != 0ull && i < 3u; ++i) {
        const uint64_t src = indirect_args_va + 4u * i, dst = nwg + 4u * i;
        gm_native_ib_put(enc->ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_COPY_DATA, 4u));
        gm_native_ib_put(enc->ib, GM_NATIVE_PM4_COPY_DATA_L2_TO_L2);
        gm_native_ib_put(enc->ib, (uint32_t)src);
        gm_native_ib_put(enc->ib, (uint32_t)(src >> 32));
        gm_native_ib_put(enc->ib, (uint32_t)dst);
        gm_native_ib_put(enc->ib, (uint32_t)(dst >> 32));
    }

    const uint32_t initiator = gm_native_compute_initiator(d->wave_size, d->ordered);
    gm_native_ib_put(enc->ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_INDIRECT, 2u));
    gm_native_ib_put(enc->ib, (uint32_t)(dispatch_va & 0xFFFFFFFFull));
    gm_native_ib_put(enc->ib, (uint32_t)(dispatch_va >> 32));
    gm_native_ib_put(enc->ib, initiator);

    enc->ib->dispatches_emitted++;
    enc->indirect_dispatches++;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_PURE_H */
