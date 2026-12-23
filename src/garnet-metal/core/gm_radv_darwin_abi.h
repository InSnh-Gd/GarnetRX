/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_radv_darwin_abi.h - Standalone C11/C++11 mirror of Mesa RADV Darwin
 * compute PM4 ACO shader export and GPU timeline syncobj submission ABI (v1).
 * Matches Mesa's Darwin RADV winsys ABI layout byte-for-byte so host tests
 * build without requiring Mesa headers.
 */
#ifndef GARNET_METAL_CORE_GM_RADV_DARWIN_ABI_H
#define GARNET_METAL_CORE_GM_RADV_DARWIN_ABI_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define GM_RADV_ABI_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GM_RADV_ABI_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

#ifndef RADV_DARWIN_COMPUTE_PM4_ABI_V1

/* ---- Compute PM4 ACO Shader Export ABI (v1) ---- */
#define RADV_DARWIN_COMPUTE_PM4_ABI_V1      1u
#define RADV_DARWIN_COMPUTE_MAX_SETS        32u
#define RADV_DARWIN_COMPUTE_MAX_USER_SGPRS  16u

/* Feature and layout flags for radv_darwin_compute_pm4_v1.flags */
#define RADV_DARWIN_CS_PM4_F_USES_SCRATCH               (1u << 0)
#define RADV_DARWIN_CS_PM4_F_USES_INDIRECT_DESC         (1u << 1)
#define RADV_DARWIN_CS_PM4_F_LOADS_PUSH_CONSTANTS       (1u << 2)
#define RADV_DARWIN_CS_PM4_F_CAN_INLINE_ALL_PUSH_CONST  (1u << 3)
#define RADV_DARWIN_CS_PM4_F_LOADS_DYNAMIC_OFFSETS      (1u << 4)
#define RADV_DARWIN_CS_PM4_F_LOADS_DYNAMIC_OFFSET_ADDR  (1u << 5)
#define RADV_DARWIN_CS_PM4_F_USES_GRID_SIZE             (1u << 6)
#define RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR     (1u << 7)
#define RADV_DARWIN_CS_PM4_F_USES_CS_STATE              (1u << 8)
#define RADV_DARWIN_CS_PM4_F_USES_SAMPLER               (1u << 9)
#define RADV_DARWIN_CS_PM4_F_DESCRIPTOR_HEAP            (1u << 10)
#define RADV_DARWIN_CS_PM4_F_WAVE32                     (1u << 11)
#define RADV_DARWIN_CS_PM4_F_WGP_MODE                   (1u << 12)

typedef struct radv_darwin_user_sgpr_loc_v1 {
    int8_t  sgpr_idx;  /* -1 if unused, else 0..15 */
    uint8_t num_sgprs; /* 0 if unused, else SGPR count */
} radv_darwin_user_sgpr_loc_v1;
GM_RADV_ABI_STATIC_ASSERT(sizeof(radv_darwin_user_sgpr_loc_v1) == 2u,
                          "radv_darwin_user_sgpr_loc_v1 must be 2 B");

typedef struct radv_darwin_compute_user_sgpr_locs_v1 {
    uint32_t descriptor_sets_enabled; /* bitmask of enabled descriptor_sets[0..31] */
    uint32_t reserved0;
    radv_darwin_user_sgpr_loc_v1 descriptor_sets[RADV_DARWIN_COMPUTE_MAX_SETS];
    radv_darwin_user_sgpr_loc_v1 indirect_descriptors;            /* AC_UD_INDIRECT_DESCRIPTORS */
    radv_darwin_user_sgpr_loc_v1 push_constants;                  /* AC_UD_PUSH_CONSTANTS */
    radv_darwin_user_sgpr_loc_v1 inline_push_constants;           /* AC_UD_INLINE_PUSH_CONSTANTS */
    radv_darwin_user_sgpr_loc_v1 dynamic_descriptors;             /* AC_UD_DYNAMIC_DESCRIPTORS */
    radv_darwin_user_sgpr_loc_v1 dynamic_descriptors_offset_addr; /* AC_UD_DYNAMIC_DESCRIPTORS_OFFSET_ADDR */
    radv_darwin_user_sgpr_loc_v1 cs_grid_size;                    /* AC_UD_CS_GRID_SIZE */
    radv_darwin_user_sgpr_loc_v1 cs_state;                        /* AC_UD_CS_STATE */
    radv_darwin_user_sgpr_loc_v1 cs_sbt_descriptors;              /* AC_UD_CS_SBT_DESCRIPTORS */
} radv_darwin_compute_user_sgpr_locs_v1;
GM_RADV_ABI_STATIC_ASSERT(sizeof(radv_darwin_compute_user_sgpr_locs_v1) == 88u,
                          "radv_darwin_compute_user_sgpr_locs_v1 must be 88 B");

typedef struct radv_darwin_compute_pm4_v1 {
    uint32_t abi_version;               /* output: RADV_DARWIN_COMPUTE_PM4_ABI_V1 (1) */
    uint32_t struct_size;               /* output: sizeof(radv_darwin_compute_pm4_v1) */
    uint64_t code_va;                   /* resident 256B-aligned GPU VA (valid while VkPipeline lives) */
    uint32_t code_size;                 /* compiled code allocation byte length */
    uint32_t exec_size;                 /* executable instruction byte length */
    uint32_t rsrc1;                     /* COMPUTE_PGM_RSRC1 */
    uint32_t rsrc2;                     /* COMPUTE_PGM_RSRC2 */
    uint32_t rsrc3;                     /* COMPUTE_PGM_RSRC3 */
    uint32_t compute_resource_limits;   /* precomputed COMPUTE_RESOURCE_LIMITS */
    uint32_t compute_num_thread[3];     /* precomputed COMPUTE_NUM_THREAD_{X,Y,Z} */
    uint32_t cs_local_size[3];          /* workgroup block_size[0..2] */
    uint32_t wave_size;                 /* 32 or 64 */
    uint32_t lds_size_bytes;            /* static LDS bytes required by shader */
    uint32_t scratch_bytes_per_wave;    /* 0 on eligible shaders */
    uint32_t address32_hi;              /* high 32 bits for RADV 32-bit pointer user SGPRs */
    uint32_t num_user_sgprs;            /* total user SGPR count (0..16) */
    uint32_t push_constant_size;        /* push constant byte size */
    uint32_t num_sgprs;                 /* allocated SGPR count */
    uint32_t num_vgprs;                 /* allocated VGPR count */
    uint32_t flags;                     /* RADV_DARWIN_CS_PM4_F_* */
    uint32_t gc_version;                /* live GC IP version (major<<16 | minor<<8 | rev) */
    uint64_t inline_push_constant_mask; /* 64-bit mask of inlined push-constant dwords */
    uint64_t pipeline_hash;             /* RADV pipeline hash */
    radv_darwin_compute_user_sgpr_locs_v1 user_sgpr_locs;
    uint64_t reserved[4];
} radv_darwin_compute_pm4_v1;
GM_RADV_ABI_STATIC_ASSERT(sizeof(radv_darwin_compute_pm4_v1) == 240u,
                          "radv_darwin_compute_pm4_v1 must be 240 B");
GM_RADV_ABI_STATIC_ASSERT(offsetof(radv_darwin_compute_pm4_v1, user_sgpr_locs) == 120u,
                          "user_sgpr_locs must start at offset 120");

/* ---- GPU Timeline Syncobj + Typed Compute PM4 Submit ABI (v1) ---- */
#define RADV_DARWIN_PM4_SUBMIT_ABI_V1   1u
#define RADV_DARWIN_PM4_MAX_DEPS        8u

#define RADV_DARWIN_PM4_QUEUE_DEFAULT   0u /* derive from VkQueue (COMPUTE->KCQ, GENERAL->KGQ) */
#define RADV_DARWIN_PM4_QUEUE_GFX       1u /* GFX KGQ (RDNA4N_HW_IP_GFX) */
#define RADV_DARWIN_PM4_QUEUE_COMPUTE   2u /* Async Compute KCQ (RDNA4N_HW_IP_COMPUTE) */

#define RADV_DARWIN_PM4_OUT_DEFERRED    (1u << 0)
#define RADV_DARWIN_PM4_OUT_GPU_WAIT    (1u << 1)
#define RADV_DARWIN_PM4_OUT_GPU_SIGNAL  (1u << 2)

typedef struct radv_darwin_timeline_dep_v1 {
    uint32_t syncobj_handle; /* Garnet kernel timeline syncobj handle */
    uint32_t flags;          /* reserved, must be 0 */
    uint64_t value;          /* 64-bit timeline counter value */
} radv_darwin_timeline_dep_v1;
GM_RADV_ABI_STATIC_ASSERT(sizeof(radv_darwin_timeline_dep_v1) == 16u,
                          "radv_darwin_timeline_dep_v1 must be 16 B");

typedef struct radv_darwin_pm4_submit_v1 {
    uint32_t abi_version;    /* must be RADV_DARWIN_PM4_SUBMIT_ABI_V1 (1) */
    uint32_t struct_size;    /* must be sizeof(radv_darwin_pm4_submit_v1) */
    uint64_t ib_va;          /* canonical 48-bit 4B-aligned IB GPU VA in session VM */
    uint32_t ib_dwords;      /* IB length in dwords (1..0xFFFFFu) */
    uint32_t queue_class;    /* RADV_DARWIN_PM4_QUEUE_{DEFAULT,GFX,COMPUTE} */
    uint32_t ib_flags;       /* subset of RDNA4N_IB_FLAG_{PREAMBLE,PREEMPT,TC_WB_NOT_INVALIDATE} */
    uint32_t flags;          /* reserved, must be 0 */
    const radv_darwin_timeline_dep_v1 *waits;
    uint32_t num_waits;      /* 0..RADV_DARWIN_PM4_MAX_DEPS (8) */
    uint32_t num_signals;    /* 0..RADV_DARWIN_PM4_MAX_DEPS (8) */
    const radv_darwin_timeline_dep_v1 *signals;
    uint64_t timeout_ns;     /* 0 => kernel default (5 s) for SW-deferred waits */
    uint64_t *out_seqno;     /* optional: ring-tagged seqno (0 if DEFERRED) */
    uint32_t *out_flags;     /* optional: RADV_DARWIN_PM4_OUT_* status bits */
    uint64_t reserved[2];    /* must be 0 */
} radv_darwin_pm4_submit_v1;
#if UINTPTR_MAX == 0xFFFFFFFFFFFFFFFFull
GM_RADV_ABI_STATIC_ASSERT(sizeof(radv_darwin_pm4_submit_v1) == 96u,
                          "radv_darwin_pm4_submit_v1 must be 96 B on 64-bit");
#endif

#endif /* RADV_DARWIN_COMPUTE_PM4_ABI_V1 */

#if defined(VK_VERSION_1_0)
typedef int (*gm_radv_export_compute_pm4_v1_fn)(VkDevice device, VkPipeline pipeline,
                                                radv_darwin_compute_pm4_v1 *out);
typedef int (*gm_radv_export_timeline_syncobj_v1_fn)(VkDevice device, VkSemaphore semaphore,
                                                     uint32_t *out_syncobj_handle);
typedef int (*gm_radv_import_timeline_syncobj_v1_fn)(VkDevice device, uint64_t export_token,
                                                     VkSemaphore *out_semaphore);
typedef int (*gm_radv_submit_compute_pm4_v1_fn)(VkDevice device, VkQueue queue,
                                                const radv_darwin_pm4_submit_v1 *req);
typedef int (*gm_radv_cmd_begin_dispatch_overflow_v1_fn)(VkCommandBuffer cmd, uint64_t indirect_va,
                                                           uint32_t in_host_memory);
typedef int (*gm_radv_cmd_end_dispatch_overflow_v1_fn)(VkCommandBuffer cmd);
typedef int (*gm_radv_wait_seqno_v1_fn)(VkDevice device, uint32_t queue_class,
                                        uint64_t seqno, uint64_t timeout_ns);
#endif

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_RADV_DARWIN_ABI_H */
