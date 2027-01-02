/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Wire ABI shared between Garnet.kext (IOAccelGarnetNativeClient, user-client
 * type 'GRNT'), Mesa RADV Darwin winsys, and Garnet native user-space tools.
 *
 * Transport: IOServiceOpen(..., GARNETN_UC_TYPE, &conn) followed by
 * IOConnectCallMethod(conn, selector, ...). All structs are little-endian with
 * natural alignment (no packing), and every reserved field must be zero.
 * Compiles identically as C11 and C++11 with only <stddef.h> and <stdint.h>.
 */
#ifndef GARNET_NATIVE_ABI_H
#define GARNET_NATIVE_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define RDNA4N_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define RDNA4N_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

/* ---- User-client type, ABI version, limits, and ring sequence tags ---- */
#define GARNETN_UC_TYPE           0x47524E54u /* 'GRNT' */
#define RDNA4N_UC_TYPE            GARNETN_UC_TYPE
#define GARNET_NATIVE_ABI_VERSION 2u
#define GARNET_NATIVE_ABI_MINOR   2u
#define RDNA4N_ABI_VERSION        GARNET_NATIVE_ABI_VERSION
#define RDNA4N_ABI_MINOR          GARNET_NATIVE_ABI_MINOR
#define RDNA4N_HELLO_F_MINOR      (1u << 8)
#define RDNA4N_MAX_IBS            64u
#define RDNA4N_MAX_BOS         16384u
#define RDNA4N_MAX_CTX            64u
#define RDNA4N_FENCE_SLOTS        16u
#define RDNA4N_WAIT_CAP_NS        2000000000ull
#define RDNA4N_SEQ_LAST           0xFFFFFFFFFFFFFFFFull
#define RDNA4N_SEQ_RING_COMPUTE   (1ull << 62)
#define RDNA4N_SEQ_RING_VCN       (1ull << 61)
#define RDNA4N_SEQ_RING_SDMA      (1ull << 60)
#define RDNA4N_SEQ_RING_JPEG      (1ull << 59)

/* Special clientMemoryForType handles (outside 1..RDNA4N_MAX_BOS-1 BO range). */
#define RDNA4N_MEM_SEQNO_RO_PAGE      0x80000001u /* Per-session 4 KiB read-only WB seqno page */
#define RDNA4N_MEM_BAR2_DOORBELL_DENY 0x80000002u /* BAR2 Page 0 doorbell space — always refused */
#define RDNA4N_MEM_UMQ_DOORBELL_PAGE  0x80000003u /* Per-session exclusive 4 KiB BAR2 page >= 1 (MES UMQ) */
#define RDNA4N_MEM_TIMELINE_RO_PAGE   0x80000004u /* Per-session 4 KiB read-only timeline counter page */
#define GARNET_MEM_SEQNO_RO_PAGE      RDNA4N_MEM_SEQNO_RO_PAGE
#define GARNET_MEM_BAR2_DOORBELL_DENY RDNA4N_MEM_BAR2_DOORBELL_DENY
#define GARNET_MEM_UMQ_DOORBELL_PAGE  RDNA4N_MEM_UMQ_DOORBELL_PAGE
#define GARNET_MEM_TIMELINE_RO_PAGE   RDNA4N_MEM_TIMELINE_RO_PAGE

/* ---- IOConnectCallMethod selector numbering ---- */
#ifdef RDNA4N_SEL_IOSURF_SHADOW_BIND
#undef RDNA4N_SEL_IOSURF_SHADOW_BIND
#endif
#ifdef RDNA4N_SEL_IOSURF_SHADOW_SEED
#undef RDNA4N_SEL_IOSURF_SHADOW_SEED
#endif
enum {
    RDNA4N_SEL_HELLO              = 0,
    RDNA4N_SEL_QUERYINFO          = 1,
    RDNA4N_SEL_READREGS           = 2,
    RDNA4N_SEL_BOCREATE           = 3,
    RDNA4N_SEL_BOFREE             = 4,
    RDNA4N_SEL_GEMVA              = 5,
    RDNA4N_SEL_CTX                = 6,
    RDNA4N_SEL_SUBMIT             = 7,
    RDNA4N_SEL_WAITSEQ            = 8,
    RDNA4N_SEL_COUNT              = 9,
    /* Reserved retired scanout selector slots (9..14, return kIOReturnUnsupported) */
    RDNA4N_SEL_COUNT_1_1          = 15,
    /* Display clock and mode-trial selectors (ABI 1.2..1.7) */
    RDNA4N_SEL_DAL_STEP           = 15,
    RDNA4N_SEL_COUNT_1_2          = 16,
    RDNA4N_SEL_MODE_TRIAL         = 16,
    RDNA4N_SEL_COUNT_1_3          = 17,
    RDNA4N_SEL_MODE_HOLD          = 17,
    RDNA4N_SEL_MODE_RELEASE       = 18,
    RDNA4N_SEL_COUNT_1_7          = 19,
    /* Reserved accelerator-nub slots (ABI 1.8) */
    RDNA4N_SEL_METAL_NUB_PUBLISH  = 19,
    RDNA4N_SEL_METAL_NUB_WITHDRAW = 20,
    RDNA4N_SEL_COUNT_1_8          = 21,
    /* Host memory import selector (ABI 1.9) */
    RDNA4N_SEL_BO_IMPORT_HOST = 21,
    RDNA4N_SEL_COUNT_1_9     = 22,
    /* Reserved retired secondary scanout selector slots (22..26, return kIOReturnUnsupported) */
    RDNA4N_SEL_COUNT_1_11         = 27,
    RDNA4N_SEL_COUNT_1_12         = 27,
    /* Bounded buffer ops and video capability query (ABI 1.12+) */
    RDNA4N_SEL_BUFFER_COPY        = 27,
    RDNA4N_SEL_BUFFER_FILL        = 28,
    RDNA4N_SEL_QUERY_VIDEO        = 29,
    /* WebKit sandbox APP selector aliases and GPU timestamp query (ABI 1.14..1.16) */
    RDNA4N_SEL_BOCREATE_APP       = 30,
    RDNA4N_SEL_BO_IMPORT_HOST_APP = 31,
    RDNA4N_SEL_QUERY_TIMESTAMP    = 32,
    RDNA4N_SEL_BUFFER_COPY_APP    = 39,
    RDNA4N_SEL_COUNT_1_14         = 40,
    /* Async SDMA transfer rings (40..43) and retired IOSurface shadow slots (44..45, return kIOReturnUnsupported) */
    RDNA4N_SEL_SDMA_RING_ALLOC    = 40,
    RDNA4N_SEL_SDMA_RING_FREE     = 41,
    RDNA4N_SEL_SDMA_SUBMIT        = 42,
    RDNA4N_SEL_SDMA_QUERY         = 43,
    RDNA4N_SEL_IOSURF_SHADOW_BIND = 44, /* Retired/reserved slot — returns kIOReturnUnsupported */
    RDNA4N_SEL_IOSURF_SHADOW_SEED = 45, /* Retired/reserved slot — returns kIOReturnUnsupported */
    RDNA4N_SEL_COUNT_1_17         = 46,
    /* 64-bit timeline syncobj and software dependency queue (ABI 2.0, selectors 46..54) */
    RDNA4N_SEL_TIMELINE_CREATE     = 46,
    RDNA4N_SEL_TIMELINE_DESTROY    = 47,
    RDNA4N_SEL_TIMELINE_QUERY      = 48,
    RDNA4N_SEL_TIMELINE_SIGNAL     = 49,
    RDNA4N_SEL_TIMELINE_WAIT       = 50,
    RDNA4N_SEL_TIMELINE_WAIT_ASYNC = 51,
    RDNA4N_SEL_TIMELINE_EXPORT     = 52,
    RDNA4N_SEL_TIMELINE_IMPORT     = 53,
    RDNA4N_SEL_SUBMIT_TIMELINE     = 54,
    RDNA4N_SEL_UMQ_CREATE          = 55,
    RDNA4N_SEL_UMQ_DESTROY         = 56,
    RDNA4N_SEL_COUNT_2_0           = 57,
    /* Admin-gated dual-clock GPU timeline trace ring (ABI 2.1, selectors 57..58) */
    RDNA4N_SEL_TRACE_CTRL          = 57,
    RDNA4N_SEL_TRACE_READ          = 58,
    RDNA4N_SEL_COUNT_2_1           = 59,
    /* IOAccelResource2 shared VRAM import and sync state (ABI 2.2, selectors 59..60) */
    RDNA4N_SEL_IOACCEL_RES_IMPORT     = 59,
    RDNA4N_SEL_IOACCEL_RES_SYNC_STATE = 60,
    RDNA4N_SEL_COUNT_2_2              = 61,
    /* Slot 61 reserved for ABI 2.3 RDNA4N_SEL_GEMVA_BATCH (feat/041-nocopy-pager). */
    /* WindowServer-only protected video IOSurface GPU-VM import (selector 62) */
    RDNA4N_SEL_PROTECTED_IOSURF_IMPORT = 62,
    RDNA4N_SEL_COUNT_MAX               = 63
};

/* ---- Bounded buffer copy/fill payload ---- */
#define RDNA4N_BUFFER_MAX_BYTES (1024u * 1024u)
struct rdna4n_buffer_op {
    uint32_t src_handle, dst_handle, pattern, flags;
    uint64_t src_offset, dst_offset, length;
    uint64_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_buffer_op) == 48, "rdna4n_buffer_op must be 48 B");

/* ---- Memory domains, placement flags, VM ops, and HW IP constants ---- */
#define RDNA4N_GEM_DOMAIN_CPU      0x1u
#define RDNA4N_GEM_DOMAIN_GTT      0x2u
#define RDNA4N_GEM_DOMAIN_VRAM     0x4u
#define RDNA4N_GEM_DOMAIN_GDS      0x8u
#define RDNA4N_GEM_DOMAIN_GWS      0x10u
#define RDNA4N_GEM_DOMAIN_OA       0x20u
#define RDNA4N_GEM_DOMAIN_DOORBELL 0x40u

#define RDNA4N_GEM_CPU_ACCESS_REQUIRED (1ull << 0)
#define RDNA4N_GEM_NO_CPU_ACCESS       (1ull << 1)
#define RDNA4N_GEM_CPU_GTT_USWC        (1ull << 2)
#define RDNA4N_GEM_VRAM_CLEARED        (1ull << 3)
#define RDNA4N_GEM_VRAM_CONTIGUOUS     (1ull << 5)
#define RDNA4N_GEM_VM_ALWAYS_VALID     (1ull << 6)
#define RDNA4N_GEM_EXPLICIT_SYNC       (1ull << 7)
#define RDNA4N_GEM_CP_MQD_GFX9         (1ull << 8)
#define RDNA4N_GEM_ENCRYPTED           (1ull << 10)
#define RDNA4N_GEM_PREEMPTIBLE         (1ull << 11)
#define RDNA4N_GEM_DISCARDABLE         (1ull << 12)
#define RDNA4N_GEM_UNCACHED            (1ull << 14)
#define RDNA4N_GEM_GFX12_DCC           (1ull << 16)
#define RDNA4N_GEM_VIRTIO_SHARED       (1ull << 31)

#define RDNA4N_VA_OP_MAP     1u
#define RDNA4N_VA_OP_UNMAP   2u
#define RDNA4N_VA_OP_CLEAR   3u
#define RDNA4N_VA_OP_REPLACE 4u

#define RDNA4N_VM_DELAY_UPDATE    (1u << 0)
#define RDNA4N_VM_PAGE_READABLE   (1u << 1)
#define RDNA4N_VM_PAGE_WRITEABLE  (1u << 2)
#define RDNA4N_VM_PAGE_EXECUTABLE (1u << 3)
#define RDNA4N_VM_PAGE_PRT        (1u << 4)
#define RDNA4N_VM_MTYPE_MASK      (0xfu << 5)
#define RDNA4N_VM_MTYPE_DEFAULT   (0u << 5)
#define RDNA4N_VM_MTYPE_NC        (1u << 5)
#define RDNA4N_VM_MTYPE_WC        (2u << 5)
#define RDNA4N_VM_MTYPE_CC        (3u << 5)
#define RDNA4N_VM_MTYPE_UC        (4u << 5)
#define RDNA4N_VM_MTYPE_RW        (5u << 5)
#define RDNA4N_VM_PAGE_NOALLOC    (1u << 9)

#define RDNA4N_CTX_OP_ALLOC        1u
#define RDNA4N_CTX_OP_FREE         2u
#define RDNA4N_CTX_OP_QUERY_STATE2 4u
#define RDNA4N_CTX_QUERY2_RESET    (1ull << 0)
#define RDNA4N_CTX_QUERY2_GUILTY   (1ull << 2)

#define RDNA4N_HW_IP_GFX         0u
#define RDNA4N_HW_IP_COMPUTE     1u
#define RDNA4N_HW_IP_VCN_UNIFIED 2u
#define RDNA4N_HW_IP_SDMA        3u
#define RDNA4N_HW_IP_VCN_JPEG    4u

#define RDNA4N_IB_FLAG_CE                    (1u << 0)
#define RDNA4N_IB_FLAG_PREAMBLE              (1u << 1)
#define RDNA4N_IB_FLAG_PREEMPT               (1u << 2)
#define RDNA4N_IB_FLAG_TC_WB_NOT_INVALIDATE  (1u << 3)
#define RDNA4N_IB_FLAG_RESET_GDS_MAX_WAVE_ID (1u << 4)
#define RDNA4N_IB_FLAG_SECURE                (1u << 5)
#define RDNA4N_IB_FLAG_EMIT_MEM_SYNC         (1u << 6)

#define RDNA4N_CS_HAS_FENCE (1u << 0)

/* ---- Core GEM / VA / Context / Command-Submission payloads ---- */
struct rdna4n_gem_create_in {
    uint64_t bo_size, alignment, domains, domain_flags;
};

struct rdna4n_gem_va {
    uint32_t handle, _pad, operation, flags;
    uint64_t va_address, offset_in_bo, map_size;
    uint64_t vm_timeline_point;
    uint32_t vm_timeline_syncobj_out, num_syncobj_handles;
    uint64_t input_fence_syncobj_handles;
};

struct rdna4n_ctx {
    uint32_t op, flags, ctx_id;
    int32_t  priority;
};

struct rdna4n_cs_ib {
    uint32_t _pad, flags;
    uint64_t va_start;
    uint32_t ib_bytes, ip_type, ip_instance, ring;
};

struct rdna4n_cs_in {
    uint32_t abi;
    uint32_t ctx_id;
    uint32_t num_ibs;
    uint32_t flags;
    uint32_t fence_handle;
    uint32_t fence_offset;
    uint64_t reserved;
};

/* ---- VRAM pressure levels published in rdna4n_info (ABI 2.0) ---- */
#define RDNA4N_VRAM_PRESSURE_NORMAL   0u
#define RDNA4N_VRAM_PRESSURE_WARN     1u
#define RDNA4N_VRAM_PRESSURE_CRITICAL 2u
#define GARNET_VRAM_PRESSURE_NORMAL   RDNA4N_VRAM_PRESSURE_NORMAL
#define GARNET_VRAM_PRESSURE_WARN     RDNA4N_VRAM_PRESSURE_WARN
#define GARNET_VRAM_PRESSURE_CRITICAL RDNA4N_VRAM_PRESSURE_CRITICAL

struct rdna4n_info {
    uint32_t abi_version, kext_build, flags, vmid;
    uint32_t gb_addr_config, gc_version, ring_size_dw, max_ibs;
    uint64_t vram_vis_total, vram_vis_free;
    uint64_t vram_hi_total, vram_hi_free;
    uint64_t gtt_cap, gtt_used, gtt_max_bo;
    uint64_t pt_cap, pt_used;
    uint64_t seq_emitted, seq_retired;
    uint64_t va_low_first, va_low_last;
    uint64_t va_high_first, va_high_last;
    uint32_t max_bos, fence_slots;
    uint32_t reserved[8];
    uint32_t vram_pressure_level;
    uint32_t vram_pressure_util_permille;
    uint64_t vram_free_bytes;
    uint64_t vram_budget_bytes;
    uint64_t reserved_v2;
};

/* ---- Device info and capability bits ---- */
#define RDNA4N_INFO_HUNG          (1u << 0)
#define RDNA4N_INFO_S1B_POSITIVE  (1u << 1)
#define RDNA4N_INFO_NATIVE_BOOT   (1u << 2)
#define RDNA4N_INFO_BUFFER_OPS    (1u << 3)
#define RDNA4N_CAP_VM_PRT         (1u << 4)
#define RDNA4N_CAP_GFX12_DCC      (1u << 5)
#define RDNA4N_CAP_ASYNC_COMPUTE  (1u << 6)
#define RDNA4N_CAP_VCN_UNIFIED    (1u << 7)
#define RDNA4N_INFO_READY         (1u << 8)
#define RDNA4N_INFO_DISPLAY_ACTIVE (1u << 9)
#define RDNA4N_INFO_KILL_SWITCH   (1u << 10)
#define RDNA4N_CAP_CHIP_INFO      (1u << 11)
#define RDNA4N_INFO_VT_ENABLED    (1u << 12)
#define RDNA4N_INFO_VT_DENIED     (1u << 13)
#define RDNA4N_CAP_TIMESTAMP      (1u << 14)
#define RDNA4N_CAP_ASYNC_SDMA     (1u << 15)
#ifdef RDNA4N_CAP_IOSURF_SHADOW
#undef RDNA4N_CAP_IOSURF_SHADOW
#endif
#define RDNA4N_CAP_IOSURF_SHADOW     (1u << 16)
#define RDNA4N_CAP_SEQNO_RO_PAGE     (1u << 17)
#define RDNA4N_CAP_TIMELINE_SYNCOBJ  (1u << 18)
#define RDNA4N_CAP_IOSURF_MULTI_CONS (1u << 19)
#define RDNA4N_CAP_VRAM_PRESSURE     (1u << 20)
#define RDNA4N_CAP_MES_UMQ           (1u << 21)
#define RDNA4N_CAP_VCN5_MULTI_SUBMIT (1u << 22)
#define RDNA4N_CAP_IOACCEL_RES       (1u << 23)
#define RDNA4N_CAP_SDMA_TIMELINE     (1u << 24)
#define RDNA4N_CAP_VCN_JPEG          (1u << 25)
#define RDNA4N_INFO_F_SDMA_TIMELINE  RDNA4N_CAP_SDMA_TIMELINE
#define GARNET_CAP_SEQNO_RO_PAGE     RDNA4N_CAP_SEQNO_RO_PAGE
#define GARNET_CAP_TIMELINE_SYNCOBJ  RDNA4N_CAP_TIMELINE_SYNCOBJ
#define GARNET_CAP_IOSURF_MULTI_CONS RDNA4N_CAP_IOSURF_MULTI_CONS
#define GARNET_CAP_VRAM_PRESSURE     RDNA4N_CAP_VRAM_PRESSURE
#define GARNET_CAP_MES_UMQ           RDNA4N_CAP_MES_UMQ
#define GARNET_CAP_VCN5_MULTI_SUBMIT RDNA4N_CAP_VCN5_MULTI_SUBMIT
#define GARNET_CAP_SDMA_TIMELINE     RDNA4N_CAP_SDMA_TIMELINE
#define GARNET_CAP_VCN_JPEG          RDNA4N_CAP_VCN_JPEG
#define GARNET_NATIVE_CAP_IOACCEL_RES RDNA4N_CAP_IOACCEL_RES

/* ---- Async SDMA transfer ring ABI (selectors 40..43) ---- */
#define RDNA4N_SDMA_MAX_WAIT_DEPS       8u
#define RDNA4N_SDMA_SLOT_ANY            0xFFFFFFFFu
#define RDNA4N_SDMA_RING_F_DIRECT_USER  (1u << 0)
#define RDNA4N_SDMA_RING_F_KERNEL_ASYNC (1u << 1)
#define RDNA4N_SDMA_SUBMIT_F_HAS_FENCE  (1u << 0)
#define RDNA4N_SDMA_SUBMIT_F_GCR_SYNC   (1u << 1)
#define RDNA4N_SDMA_SUBMIT_OUT_GPU_WAIT (1u << 0)

struct rdna4n_sdma_query_out {
    uint32_t abi_version;
    uint32_t flags;
    uint32_t sdma_instances;
    uint32_t num_queues;
    uint32_t ring_min_bytes;
    uint32_t ring_max_bytes;
    uint32_t max_wait_deps;
    uint32_t sdma_ip_version;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_sdma_query_out) == 32, "rdna4n_sdma_query_out must be 32 B");

struct rdna4n_sdma_ring_alloc_in {
    uint32_t abi;
    uint32_t ring_size_bytes;
    uint32_t preferred_slot;
    uint32_t flags;
    uint64_t ring_gpu_va;
    uint64_t wb_gpu_va;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_sdma_ring_alloc_in) == 32, "rdna4n_sdma_ring_alloc_in must be 32 B");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_sdma_ring_alloc_in, wb_gpu_va) == 24, "wb_gpu_va at offset 24");

struct rdna4n_sdma_ring_alloc_out {
    uint32_t slot_index;
    uint32_t sdma_instance;
    uint32_t sdma_queue;
    uint32_t vmid;
    uint32_t ring_size_bytes;
    uint32_t doorbell_dword_index;
    uint32_t doorbell_page_in_offset;
    uint32_t flags;
    uint64_t ring_gpu_va;
    uint64_t doorbell_bar2_page_offset;
    uint32_t wb_rptr_offset;
    uint32_t wb_wptr_offset;
    uint32_t wb_fence_offset;
    uint32_t wb_timestamp_offset;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_sdma_ring_alloc_out) == 64, "rdna4n_sdma_ring_alloc_out must be 64 B");

struct rdna4n_sdma_submit_in {
    uint32_t abi;
    uint32_t ctx_id;
    uint32_t slot_index;
    uint32_t num_ibs;
    uint32_t num_waits;
    uint32_t flags;
    uint32_t fence_handle;
    uint32_t fence_offset;
    uint64_t wait_seqnos[RDNA4N_SDMA_MAX_WAIT_DEPS];
    uint64_t reserved[4];
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_sdma_submit_in) == 128, "rdna4n_sdma_submit_in must be 128 B");

struct rdna4n_sdma_submit_out {
    uint64_t seqno;
    uint64_t wptr_bytes;
    uint32_t slot_index;
    uint32_t flags;
    uint32_t reserved[2];
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_sdma_submit_out) == 32, "rdna4n_sdma_submit_out must be 32 B");

/* ---- Per-session 4 KiB read-only writeback seqno page (ABI 2.0) ---- */
#define RDNA4N_SEQNO_PAGE_MAGIC    0x51455347u /* 'GSEQ' */
#define RDNA4N_SEQNO_PAGE_VERSION  1u
#define RDNA4N_SEQNO_PAGE_BYTES    4096u
#define RDNA4N_SEQNO_SDMA_SLOTS    4u
#define RDNA4N_SEQNO_PAGE_F_HUNG         (1u << 0)
#define RDNA4N_SEQNO_PAGE_F_POISONED     (1u << 1)
#define RDNA4N_SEQNO_PAGE_F_SHADOW_STATE (1u << 2) /* shadow_state valid (WindowServer page only) */

struct rdna4n_session_seqno_page {
    uint32_t magic;
    uint32_t version;
    uint32_t session_id;
    uint32_t flags;
    uint64_t gfx_retired;
    uint64_t gfx_emitted;
    uint64_t compute_retired;
    uint64_t compute_emitted;
    uint64_t sdma_retired;
    uint64_t sdma_emitted;
    uint64_t vcn_retired;
    uint64_t vcn_emitted;
    uint64_t sdma_slot_rptr[RDNA4N_SEQNO_SDMA_SLOTS];
    uint64_t sdma_slot_fence[RDNA4N_SEQNO_SDMA_SLOTS];
    uint64_t update_epoch;
    uint64_t last_irq_ns;
    uint64_t shadow_state; /* bits[63:16]=monotonic bind gen, bits[15:0]=active shadow count */
    uint8_t  reserved[RDNA4N_SEQNO_PAGE_BYTES - 168u];
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_session_seqno_page) == 4096u, "rdna4n_session_seqno_page must be 4 KiB");

/* ---- IOSurface shared VRAM shadow ABI (selectors 44..45, ABI 2.0) ---- */
#define RDNA4N_SHADOW_F_PRODUCER      1u
#define RDNA4N_SHADOW_F_CONSUMER_WS   2u
#define RDNA4N_SHADOW_F_UNBIND        4u
#define RDNA4N_SHADOW_F_CONSUMER      8u  /* Zero-trust non-WS consumer (requires page-ownership proof) */
#define RDNA4N_SHADOW_F_REFAULT_OK    16u /* Producer modifier: allow purge/re-fault fingerprint refresh */
#define RDNA4N_SHADOW_SEED_F_BUMP        1u
#define RDNA4N_SHADOW_SEED_F_QUERY       2u
#define RDNA4N_SHADOW_SEED_F_DRAM_SYNCED 4u
#define RDNA4N_SHADOW_SEED_F_WITH_FENCE  8u /* Producer BUMP modifier: attach timeline fence metadata */

struct rdna4n_iosurf_shadow_bind_in {
    uint32_t iosurface_id;
    uint32_t width;
    uint32_t height;
    uint32_t pitch_bytes;
    uint32_t mtl_format;
    uint32_t flags;
    uint64_t host_va;
    uint64_t alloc_size;
    uint64_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_iosurf_shadow_bind_in) == 48, "rdna4n_iosurf_shadow_bind_in must be 48 B");

struct rdna4n_iosurf_shadow_bind_out {
    uint32_t bo_handle;            /* offset  0: per-caller-session shadow BO handle */
    uint32_t status;               /* offset  4: 0 on success; canonical GARNET_SHADOW_ERR_* on error */
    uint64_t shadow_seed;          /* offset  8: strictly monotonic global seed */
    uint64_t bo_size;              /* offset 16: allocated shadow VRAM BO size in bytes */
    uint64_t generation;           /* offset 24: monotonic global generation */
    uint64_t fence_export_token;   /* offset 32: kernel timeline syncobj export token (0 if none) */
    uint64_t fence_timeline_value; /* offset 40: timeline value signaled by producer copy (0 if none) */
    uint64_t last_submit_ns;       /* offset 48: host monotonic timestamp of last producer seed */
    uint32_t pitch_bytes;          /* offset 56: canonical 256B-aligned linear row pitch in bytes */
    uint32_t dram_coherent;        /* offset 60: 1 if host IOSurface DRAM already mirrors VRAM */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_iosurf_shadow_bind_out) == 64, "rdna4n_iosurf_shadow_bind_out must be 64 B");

struct rdna4n_iosurf_shadow_seed_in {
    uint32_t iosurface_id;
    uint32_t flags;
    uint64_t seqno;
    uint32_t syncobj_handle;
    uint32_t reserved0;
    uint64_t timeline_value;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_iosurf_shadow_seed_in) == 32, "rdna4n_iosurf_shadow_seed_in must be 32 B");

struct rdna4n_iosurf_shadow_seed_out {
    uint64_t shadow_seed;
    uint64_t last_submit_ns;
    uint32_t dram_coherent;
    uint32_t status;
    uint64_t fence_export_token;
    uint64_t fence_timeline_value;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_iosurf_shadow_seed_out) == 40, "rdna4n_iosurf_shadow_seed_out must be 40 B");

/* ---- 64-bit timeline syncobj & deferred dependency submit ABI (selectors 46..54, ABI 2.0) ---- */
#define RDNA4N_TIMELINE_MAX_DEPS        8u
#define RDNA4N_TIMELINE_CREATE_F_SHARED (1u << 0)
#define RDNA4N_TIMELINE_STATE_POISONED  (1u << 0)
#define RDNA4N_TIMELINE_STATE_SHARED    (1u << 1)
#define RDNA4N_TIMELINE_STATE_GPU_PEND  (1u << 2)
#define RDNA4N_CS_TL_OUT_DEFERRED       (1u << 0)
#define RDNA4N_CS_TL_OUT_GPU_WAIT       (1u << 1)
#define RDNA4N_CS_TL_OUT_GPU_SIGNAL     (1u << 2)

struct rdna4n_timeline_create_in {
    uint64_t initial_value;
    uint32_t flags;
    uint32_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_timeline_create_in) == 16, "rdna4n_timeline_create_in must be 16 B");

struct rdna4n_timeline_create_out {
    uint32_t handle;
    uint32_t status;
    uint64_t value;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_timeline_create_out) == 16, "rdna4n_timeline_create_out must be 16 B");

struct rdna4n_timeline_dep {
    uint32_t handle;
    uint32_t flags;
    uint64_t value;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_timeline_dep) == 16, "rdna4n_timeline_dep must be 16 B");

struct rdna4n_timeline_wait_in {
    uint32_t handle;
    uint32_t flags;
    uint64_t target_value;
    uint64_t timeout_ns;
    uint64_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_timeline_wait_in) == 32, "rdna4n_timeline_wait_in must be 32 B");

struct rdna4n_timeline_wait_out {
    uint64_t current_value;
    uint32_t satisfied;
    uint32_t status;
    uint64_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_timeline_wait_out) == 24, "rdna4n_timeline_wait_out must be 24 B");

struct rdna4n_cs_timeline_in {
    uint32_t abi;
    uint32_t ctx_id;
    uint32_t num_ibs;
    uint32_t flags;
    uint32_t fence_handle;
    uint32_t fence_offset;
    uint32_t num_waits;
    uint32_t num_signals;
    uint64_t timeout_ns;
    uint64_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_cs_timeline_in) == 48, "rdna4n_cs_timeline_in must be 48 B");

struct rdna4n_cs_timeline_out {
    uint64_t seqno;
    uint32_t flags;
    uint32_t deferred_id;
    uint64_t reserved[2];
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_cs_timeline_out) == 32, "rdna4n_cs_timeline_out must be 32 B");

/* ---- Per-session 4 KiB read-only shared timeline counter page ---- */
#define RDNA4N_TIMELINE_RO_MAGIC     0x4752544Cu /* 'GRTL' */
#define RDNA4N_TIMELINE_RO_VERSION   1u
#define RDNA4N_TIMELINE_RO_MAX_SLOTS 252u

typedef struct rdna4n_timeline_ro_slot {
    uint64_t value;      /* release-stored latest signaled timeline value */
    uint64_t handle_gen; /* (uint64_t)handle | ((uint64_t)gen << 32); 0 = unbound */
} rdna4n_timeline_ro_slot_t;
RDNA4N_STATIC_ASSERT(sizeof(rdna4n_timeline_ro_slot_t) == 16u, "rdna4n_timeline_ro_slot_t must be 16 B");

typedef struct rdna4n_timeline_ro_page {
    uint32_t magic;      /* RDNA4N_TIMELINE_RO_MAGIC */
    uint32_t version;    /* RDNA4N_TIMELINE_RO_VERSION */
    uint32_t slot_count; /* RDNA4N_TIMELINE_RO_MAX_SLOTS (252) */
    uint32_t reserved0;
    uint64_t reserved[6];
    rdna4n_timeline_ro_slot_t slots[RDNA4N_TIMELINE_RO_MAX_SLOTS];
} rdna4n_timeline_ro_page_t;
RDNA4N_STATIC_ASSERT(sizeof(rdna4n_timeline_ro_page_t) == 4096u, "rdna4n_timeline_ro_page_t must be 4 KiB");

/* ---- MES 12.1 UMQ per-session exclusive BAR2 doorbell page ABI (selectors 55..56, ABI 2.0) ---- */
#define RDNA4N_UMQ_TYPE_GFX     0u
#define RDNA4N_UMQ_TYPE_COMPUTE 1u

struct rdna4n_umq_create_in {
    uint32_t abi;             /* 0: must equal GARNET_NATIVE_ABI_VERSION (2) */
    uint32_t queue_type;      /* 4: RDNA4N_UMQ_TYPE_GFX=0 or COMPUTE=1 */
    uint32_t ring_size_bytes; /* 8: power-of-2 16 KiB .. 256 KiB */
    uint32_t flags;           /* 12: reserved, must be 0 */
    uint64_t ring_gpu_va;     /* 16: 4 KiB-aligned user-VMID ring buffer VA */
    uint64_t rptr_gpu_va;     /* 24: 8-byte aligned user-VMID RPTR WB VA */
    uint64_t wptr_gpu_va;     /* 32: 8-byte aligned user-VMID WPTR poll VA */
    uint64_t eop_gpu_va;      /* 40: 4 KiB-aligned user-VMID EOP/CSA VA (0 if unused) */
    uint64_t reserved;        /* 48: must be 0 */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_umq_create_in) == 56, "rdna4n_umq_create_in must be 56 B");

struct rdna4n_umq_create_out {
    uint32_t queue_id;                  /* 0: session-local UMQ id (>= 1) */
    uint32_t status;                    /* 4: 0 on success */
    uint32_t doorbell_page_index;       /* 8: exclusive BAR2 page index (>= 1, NEVER 0) */
    uint32_t doorbell_dword_offset;     /* 12: doorbell_page_index * 0x400 */
    uint64_t doorbell_bar2_byte_offset; /* 16: doorbell_page_index * 0x1000 */
    uint32_t doorbell_in_page_offset;   /* 24: byte offset inside the exclusive 4 KiB page */
    uint32_t map_handle;                /* 28: RDNA4N_MEM_UMQ_DOORBELL_PAGE */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_umq_create_out) == 32, "rdna4n_umq_create_out must be 32 B");

/* ---- Chip-info scalar output count and VCN video query payload ---- */
#define RDNA4N_CHIP_INFO_WORDS  8u
#define RDNA4N_VCN_MAX_INFLIGHT 32u

struct rdna4n_video_info {
    uint32_t vcn_ip_version, vcn_num_instances, vcn_fw_version, vcn_codec_disable_mask;
    uint32_t vcn_flags, reserved[11];
};
#define RDNA4N_VIDEO_DPG          (1u << 0)
#define RDNA4N_VIDEO_DECODE       (1u << 1)
#define RDNA4N_VIDEO_ENCODE       (1u << 2)
#define RDNA4N_VIDEO_MULTI_SUBMIT (1u << 3)
#define RDNA4N_VIDEO_DISABLE_AV1  (1u << 0)
#define RDNA4N_VIDEO_DISABLE_VP9  (1u << 1)
#define RDNA4N_VIDEO_DISABLE_HEVC (1u << 2)
#define RDNA4N_VIDEO_DISABLE_AVC  (1u << 3)
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_video_info) == 64, "rdna4n_video_info must be 64 B");

/* ---- Shared session VRAM budget fields in rdna4n_info.reserved[] ---- */
#define RDNA4N_INFO_R_BUDGET_FLAGS    3u
#define RDNA4N_INFO_R_BUDGET_CAP_LO   4u
#define RDNA4N_INFO_R_BUDGET_CAP_HI   5u
#define RDNA4N_INFO_R_BUDGET_AVAIL_LO 6u
#define RDNA4N_INFO_R_BUDGET_AVAIL_HI 7u
#define RDNA4N_BUDGET_VALID (1u << 0)
#define RDNA4N_BUDGET_APP   (1u << 1)

/* ---- BoCreate placement bits and host-import size limits ---- */
#define RDNA4N_PLACED_CPU_MAPPABLE (1u << 0)
#define RDNA4N_PLACED_ZEROED       (1u << 1)
#define RDNA4N_PLACED_HI_POOL      (1u << 2)
#define RDNA4N_PLACED_HOST_IMPORT  (1u << 3)
#define RDNA4N_IMPORT_MAX_BO       (4096ull << 20)
#define RDNA4N_IMPORT_CAP          (4096ull << 20)

/* ---- Display clock step ABI ---- */
#define RDNA4N_DAL_STEP_E1B            1u
#define RDNA4N_DAL_STEP_E2             2u
#define RDNA4N_DAL_STEP_E3             3u
#define RDNA4N_DAL_STEP_E4             4u
#define RDNA4N_DAL_V_PASS              1u
#define RDNA4N_DAL_V_REFUSED           2u
#define RDNA4N_DAL_V_TIMEOUT           3u
#define RDNA4N_DAL_V_REGRESSED         4u
#define RDNA4N_DAL_V_GLITCH            5u
#define RDNA4N_DAL_V_DENIED            6u
#define RDNA4N_DAL_V_SHORT             7u
#define RDNA4N_DAL_F_E1B_DONE          (1u << 0)
#define RDNA4N_DAL_F_RESTORED          (1u << 1)
#define RDNA4N_DAL_F_RESTORE_FAILED    (1u << 2)
#define RDNA4N_DAL_F_UNIT_KHZ_SEEN     (1u << 3)
#define RDNA4N_DAL_F_UNDERFLOW_UNREAD  (1u << 4)
#define RDNA4N_DAL_F_VUPDATE_UNCOUNTED (1u << 5)
#define RDNA4N_DAL_F_LATCHED           (1u << 6)
#define RDNA4N_DAL_F_LOW_MAX           (1u << 7)
#define RDNA4N_DAL_F_ODM               (1u << 8)
#define RDNA4N_DAL_F_POLL_TIMEOUT      (1u << 9)
#define RDNA4N_DAL_F_AT_START          (1u << 10)
#define RDNA4N_DAL_F_ABOVE_START       (1u << 11)
#define RDNA4N_DAL_F_FINE_GRAINED      (1u << 12)
#define RDNA4N_DAL_UNDERFLOW_NA        0xFFFFFFFFu

struct rdna4n_dal_result {
    uint32_t step, verdict, latched, level;
    uint32_t rc, flags, nmsg, fail_msg;
    uint32_t vco_khz, pll_req, dentist_before, dentist_after;
    uint32_t dfs_before[2], dfs_after[2];
    uint32_t khz_before[2], khz_after[2], khz_restored[2], target_mhz[2];
    uint32_t frame_before, frame_after, dwell_ms, vupdates_delta;
    uint32_t underflow, last_resp, last_arg, last_us;
    uint32_t smu_version, if_version, header_version, hardmin_poll_us;
    uint32_t dpm_count[2], dpm_max_mhz[2];
    uint32_t dc_max_mhz[2], grant_reply[2];
    uint16_t dpm_mhz[2][16];
    uint32_t deny, refuse, dc_max_resp, reserved;
};

/* ---- Display mode trial / hold ABI ---- */
#define RDNA4N_MODE_ROW_RESYNC          1u
#define RDNA4N_MODE_ROW_VTOTAL          2u
#define RDNA4N_MODE_ROW_50              50u
#define RDNA4N_MODE_ROW_120             120u
#define RDNA4N_MODE_SEQ_OK              0u
#define RDNA4N_MODE_SEQ_NOT_ENABLED     1u
#define RDNA4N_MODE_SEQ_STATUS_STUCK    2u
#define RDNA4N_MODE_SEQ_WRITE           3u
#define RDNA4N_MODE_SEQ_DIG_RESET       4u
#define RDNA4N_MODE_SEQ_NOT_ACTIVE      5u
#define RDNA4N_MODE_SEQ_UNREADABLE      6u
#define RDNA4N_MODE_SEQ_LOCK_TIMEOUT    7u
#define RDNA4N_MODE_SEQ_LOCK_STUCK      8u
#define RDNA4N_MODE_SEQ_PENDING_TIMEOUT 9u
#define RDNA4N_MODE_SEQ_LATCH           10u
#define RDNA4N_MODE_SEQ_DRR             11u
#define RDNA4N_MODE_SEQ_HOLD            12u
#define RDNA4N_MODE_TF_RESYNC           (1u << 0)
#define RDNA4N_MODE_TF_MASK             (RDNA4N_MODE_TF_RESYNC)
#define RDNA4N_MODE_MAX_DWELL_MS        30000u
#define RDNA4N_MODE_MAX_HOLD_MS         300000u
#define RDNA4N_MODE_DEFAULT_HOLD_MS     120000u
#define RDNA4N_HOLD_F_HANDOFF           (1u << 0)
#define RDNA4N_HOLD_F_MASK              (RDNA4N_HOLD_F_HANDOFF)
#define RDNA4N_REL_F_QUERY              (1u << 0)
#define RDNA4N_REL_F_MASK               (RDNA4N_REL_F_QUERY)
#define RDNA4N_HOLD_END_RELEASED        1u
#define RDNA4N_HOLD_END_OWNER_CLOSED    2u
#define RDNA4N_HOLD_END_MAX_TIME        3u
#define RDNA4N_HOLD_END_NO_TAKER        4u
#define RDNA4N_HOLD_END_ABORT           5u
#define RDNA4N_HOLD_END_FAILURE         6u
#define RDNA4N_HOLD_END_WATCHDOG        7u
#define RDNA4N_HOLD_FL_HANDOFF          (1u << 0)
#define RDNA4N_HOLD_FL_TOOK_OVER        (1u << 1)
#define RDNA4N_HOLD_FL_SCAN_ACTED       (1u << 2)
#define RDNA4N_HOLD_FL_SCAN_BAD         (1u << 3)
#define RDNA4N_HOLD_FL_ENTERED          (1u << 4)
#define RDNA4N_MODE_V_PASS              1u
#define RDNA4N_MODE_V_DENIED            2u
#define RDNA4N_MODE_V_RATE              3u
#define RDNA4N_MODE_V_FIFO              4u
#define RDNA4N_MODE_V_STREAM            5u
#define RDNA4N_MODE_V_STALL             6u
#define RDNA4N_MODE_V_WRITE             7u
#define RDNA4N_MODE_V_RESTORE           8u
#define RDNA4N_MODE_V_WATCHDOG          9u
#define RDNA4N_MODE_V_ABORT             10u
#define RDNA4N_MODE_V_UNDERFLOW         11u
#define RDNA4N_MODE_V_CLOCK_LOST        12u
#define RDNA4N_MODE_V_RESYNC            13u
#define RDNA4N_MODE_V_LOCK              14u
#define RDNA4N_MODE_V_HOLD              15u
#define RDNA4N_MODE_V_HELD              16u
#define RDNA4N_MODE_D_BAD_ROW           1u
#define RDNA4N_MODE_D_BAD_DWELL         2u
#define RDNA4N_MODE_D_LATCHED           3u
#define RDNA4N_MODE_D_GATE              4u
#define RDNA4N_MODE_D_BUSY              5u
#define RDNA4N_MODE_D_NOT_ARMED         6u
#define RDNA4N_MODE_D_ACQUIRED          7u
#define RDNA4N_MODE_D_IN_USE            8u
#define RDNA4N_MODE_D_GOLDEN            9u
#define RDNA4N_MODE_D_OTG               10u
#define RDNA4N_MODE_D_BASELINE          11u
#define RDNA4N_MODE_D_STREAM            12u
#define RDNA4N_MODE_D_DRIFT             13u
#define RDNA4N_MODE_D_CLOCKS            14u
#define RDNA4N_MODE_D_STEP_DOWN         15u
#define RDNA4N_MODE_D_NOTHING           16u
#define RDNA4N_MODE_D_WATCHDOG          17u
#define RDNA4N_MODE_D_FRAMES            18u
#define RDNA4N_MODE_D_ROW120_OFF        19u
#define RDNA4N_MODE_D_UNDERFLOW         20u
#define RDNA4N_MODE_D_LOCK              21u
#define RDNA4N_MODE_D_HOLD              22u
#define RDNA4N_MODE_D_ROW2              23u
#define RDNA4N_MODE_D_ABORTED           24u
#define RDNA4N_MODE_D_NOT_HELD          25u
#define RDNA4N_MODE_F_WROTE             (1u << 0)
#define RDNA4N_MODE_F_RESTORED          (1u << 1)
#define RDNA4N_MODE_F_RESTORE_FAILED    (1u << 2)
#define RDNA4N_MODE_F_LATCHED           (1u << 3)
#define RDNA4N_MODE_F_WATCHDOG          (1u << 4)
#define RDNA4N_MODE_F_DLG_LIVE          (1u << 5)
#define RDNA4N_MODE_F_STEP_DOWN_DONE    (1u << 6)
#define RDNA4N_MODE_F_UNDERFLOW_UNREAD  (1u << 7)
#define RDNA4N_MODE_F_GOLDEN_AT_BIND    (1u << 8)
#define RDNA4N_MODE_F_RATE_TRIAL_OK     (1u << 9)
#define RDNA4N_MODE_F_RATE_AFTER_OK     (1u << 10)
#define RDNA4N_MODE_F_REGS_OK           (1u << 11)
#define RDNA4N_MODE_F_HEALTH_BAD        (1u << 12)
#define RDNA4N_MODE_F_UNDERFLOW_SEEN    (1u << 13)
#define RDNA4N_MODE_F_RESYNC_RUN        (1u << 14)
#define RDNA4N_MODE_F_LOCK_USED         (1u << 15)
#define RDNA4N_MODE_F_STILL_BLANKED     (1u << 16)
#define RDNA4N_MODE_F_UF_CLEAR_REFUSED  (1u << 17)
#define RDNA4N_MODE_F_LATCH_CONFIRMED   (1u << 18)
#define RDNA4N_MODE_F_LOCK_STILL_HELD   (1u << 19)
#define RDNA4N_MODE_F_LOCK_HELD_PROVEN  (1u << 20)
#define RDNA4N_MODE_F_UF_CLEARED        (1u << 21)
#define RDNA4N_MODE_F_HOLD_HELD         (1u << 22)
#define RDNA4N_MODE_F_HOLD_RELEASED     (1u << 23)
#define RDNA4N_MODE_F_HOLD_STUCK        (1u << 24)

struct rdna4n_mode_ext {
    uint32_t uf_hubp_before, uf_optc_before, uf_hubp_settle, uf_optc_settle;
    uint32_t uf_hubp_after, uf_optc_after, uf_hubp_or, uf_optc_or;
    uint32_t uf_hubp_max, uf_timeout_max, uf_samples, uf_clears;
    uint32_t uf_clear_refused, uf_clear_stuck, uf_first_ms, reserved0;
    uint32_t rs_runs, rs_attempts, rs_rc_first, rs_rc_last;
    uint32_t rs_blank_us, rs_unblank_us, rs_dio_errs, rs_stream_after;
    uint32_t rs_steer_after, rs_dig_after, rs_restore_rc, rs_restore_dio_errs;
    uint32_t lk_rc, lk_wait_us, lk_pending_seen, lk_vert_max;
    uint32_t lk_vert_samples, lk_db_before, lk_db_during, lk_db_after;
    uint32_t lk_lock_after, lk_sel_before, lk_pipe_before, lk_cleared;
    uint32_t lk_restore_rc, lk_confirmed, lk_drr_before, lk_drr_during;
    uint32_t lk_drr_after, lk_expect_lines, tflags, lk_hold_max;
    uint32_t hold_state, hold_rc, hold_raise_ms, hold_rel_rc;
    uint32_t hold_khz_raised[2], hold_khz_released[2];
    uint32_t hold_dfs_min[2], hold_samples, hold_lost;
    uint32_t hold_pre, hold_flags, hold_msgs, hold_release_ms;
};

struct rdna4n_mode_result {
    uint32_t row, verdict, latched, deny;
    uint32_t rc, flags, nwrite, nskip;
    uint32_t dwell_req_ms, dwell_done_ms, settle_ms, measure_ms;
    uint32_t rate_before_mhz, rate_trial_mhz, rate_expect_mhz, rate_after_mhz;
    uint32_t frames_trial, ms_trial, frames_after, ms_after;
    uint32_t fifo_before, fifo_after, errcnt_before, errcnt_after;
    uint32_t stream_before, stream_trial, stream_after, steer_after;
    uint32_t disp_khz, dpp_khz, need_disp_khz, need_dpp_khz;
    uint32_t mismatch, bad_abs, bad_have, bad_want;
    uint32_t fail_phase, restore_tries, wd_fired, golden_n;
    uint32_t dto_phase[3], dto_modulo;
    uint32_t vtotal_reg[3], htotal_reg;
    uint32_t pix_khz_expect, first_write_abs, last_write_abs, hold_end;
    uint32_t dio_write_errs, dio_trial_errs, dio_restore_errs, dig_fifo_after;
    uint32_t uf_optc_rs_dto, uf_optc_rs_latch, uf_optc_ap_trans, lk_hold_rc;
    uint32_t dio_hold_errs, dio_post_unblank_errs, lk_hold_ran, hold_flags;
    struct rdna4n_mode_ext ext;
};

/* ---- Compile-time layout invariants ---- */
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_gem_create_in) == 32, "gem_create_in size");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_gem_va) == 64, "gem_va size");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ctx) == 16, "ctx size");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_cs_ib) == 32, "cs_ib size");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_cs_in) == 32, "cs_in size");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_info) == 224, "info size");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_info, vram_pressure_level) == 192, "info.vram_pressure_level");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_info, vram_free_bytes) == 200, "info.vram_free_bytes");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_info, vram_budget_bytes) == 208, "info.vram_budget_bytes");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_dal_result) == 256, "dal_result size");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_mode_ext) == 256, "mode_ext size");
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_mode_result) == 512, "mode_result size");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_gem_va, va_address) == 16, "gem_va.va_address");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_gem_va, vm_timeline_point) == 40, "gem_va.vm_timeline_point");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_gem_va, input_fence_syncobj_handles) == 56, "gem_va.input_fence");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_cs_ib, va_start) == 8, "cs_ib.va_start");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_info, vram_vis_total) == 32, "info.vram_vis_total");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_info, gtt_cap) == 64, "info.gtt_cap");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_info, seq_emitted) == 104, "info.seq_emitted");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_info, reserved) == 160, "info.reserved");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_mode_result, ext) == 256, "mode_result.ext");
/* ---- Admin-gated dual-clock GPU timeline trace ring (ABI 2.1) ---- */
enum {
    RDNA4N_TRACE_OP_STATUS  = 0u,
    RDNA4N_TRACE_OP_ENABLE  = 1u,
    RDNA4N_TRACE_OP_DISABLE = 2u,
    RDNA4N_TRACE_OP_RESET   = 3u,
};

enum {
    RDNA4N_TRACE_EV_CLOCK_SYNC  = 0u,
    RDNA4N_TRACE_EV_GFX_SUBMIT  = 1u,
    RDNA4N_TRACE_EV_GFX_RETIRE  = 2u,
    RDNA4N_TRACE_EV_KCQ_SUBMIT  = 3u,
    RDNA4N_TRACE_EV_KCQ_RETIRE  = 4u,
    RDNA4N_TRACE_EV_SDMA_SUBMIT = 5u,
    RDNA4N_TRACE_EV_SDMA_RETIRE = 6u,
    RDNA4N_TRACE_EV_VCN_SUBMIT  = 7u,
    RDNA4N_TRACE_EV_VCN_RETIRE  = 8u,
    RDNA4N_TRACE_EV_OTG_VBLANK  = 9u,
    RDNA4N_TRACE_EV_OTG_FLIP    = 10u,
    RDNA4N_TRACE_EV_GFXOFF      = 11u,
    RDNA4N_TRACE_EV_DPM         = 12u,
};

#define RDNA4N_TRACE_RECORD_BYTES   64u
#define RDNA4N_TRACE_READ_MAX_RECS  63u
#define RDNA4N_TRACE_TSC_HZ         100000000ull

struct rdna4n_trace_record {
    uint64_t gpu_tsc_ticks;
    uint64_t host_abs_ns;
    uint64_t seqno;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t event_type;
    uint32_t engine_id;
    uint32_t session_id;
    uint32_t pid;
    uint32_t flags;
    uint32_t reserved;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_trace_record) == RDNA4N_TRACE_RECORD_BYTES,
                     "rdna4n_trace_record must be 64 B");

struct rdna4n_trace_ctrl_in {
    uint32_t op;
    uint32_t flags;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_trace_ctrl_in) == 8, "rdna4n_trace_ctrl_in must be 8 B");

struct rdna4n_trace_ctrl_out {
    uint32_t enabled;
    uint32_t ring_entries;
    uint64_t dropped_count;
    uint64_t tsc_hz;
    uint64_t anchor_gpu_tsc;
    uint64_t anchor_host_ns;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_trace_ctrl_out) == 40, "rdna4n_trace_ctrl_out must be 40 B");

struct rdna4n_trace_read_out {
    uint32_t count;
    uint32_t flags;
    uint64_t dropped_count;
    uint64_t anchor_gpu_tsc;
    uint64_t anchor_host_ns;
    uint64_t reserved[4];
    struct rdna4n_trace_record records[RDNA4N_TRACE_READ_MAX_RECS];
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_trace_read_out) == 4096, "rdna4n_trace_read_out must be 4096 B");

/* ---- IOAccelResource2 shared VRAM import & sync state (ABI 2.2, selectors 59..60) ---- */
#define RDNA4N_IOACCEL_RES_OK            0u
#define RDNA4N_IOACCEL_RES_ERR_DISABLED  1u
#define RDNA4N_IOACCEL_RES_ERR_NOT_FOUND 2u
#define RDNA4N_IOACCEL_RES_ERR_NOT_PERM  3u
#define RDNA4N_IOACCEL_RES_ERR_BAD_ARG   4u
#define RDNA4N_IOACCEL_RES_ERR_NO_MEM       5u
#define RDNA4N_IOACCEL_RES_ERR_SDMA         6u
#define RDNA4N_IOACCEL_RES_ERR_UNSUPPORTED  7u

#define RDNA4N_IOACCEL_IMPORT_F_EXPECT_CPU_CONTENTS (1u << 0)
#define RDNA4N_IOACCEL_IMPORT_F_WRITABLE            (1u << 1)
#define RDNA4N_IOACCEL_IMPORT_F_ALLOW_TILED_64K_2D  (1u << 2)
#define RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_64K_2D    (1u << 3)
#define RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_128B      (1u << 4)

/* rdna4n_ioaccel_res_import_out.status layout:
 *   bits [15:0]  = RDNA4N_IOACCEL_RES_* status code (0 = OK)
 *   bits [18:16] = swizzle mode (0 = SW_LINEAR, 3 = SW_64KB_2D)
 *   bit  [19]    = GFX12 Inline DCC enabled (only valid when swizzle == 3)
 *   bits [21:20] = DCC max compressed block size (1 = 128B, 2 = 256B; 0 when DCC=0)
 *   bit  [22]    = SDMA pageon performed during import (consumer must invalidate GFX GL2)
 * Backward-compatible: linear OK without pageon remains 0; non-DCC tiled OK has bit 19 == 0. */
#define RDNA4N_IOACCEL_STATUS_CODE_MASK             0x0000FFFFu
#define RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT         16u
#define RDNA4N_IOACCEL_STATUS_SWIZZLE_MASK          0x7u
#define RDNA4N_IOACCEL_STATUS_DCC_BIT               (1u << 19)
#define RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_SHIFT     20u
#define RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_MASK      0x3u
#define RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT       (1u << 22)
#define RDNA4N_IOACCEL_SW_LINEAR                    0u
#define RDNA4N_IOACCEL_SW_64KB_2D                   3u
#define RDNA4N_IOACCEL_DCC_BLK_64B                  0u
#define RDNA4N_IOACCEL_DCC_BLK_128B                 1u
#define RDNA4N_IOACCEL_DCC_BLK_256B                 2u

#define RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE 1u
#define RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED     2u

#define RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ    (1u << 0)
#define RDNA4N_IOACCEL_SYNC_F_HAS_TOKEN      (1u << 1)
#define RDNA4N_IOACCEL_SYNC_F_SKIP_PAGEON    (1u << 2) /* SYNC_SEED only: query fence without SDMA pageon on full overwrite */
#define RDNA4N_IOACCEL_SYNC_F_FOR_WRITE      (1u << 3) /* SYNC_SEED only: caller will GPU-write BO; wait for HUBP scanout retirement if retiring */

#define RDNA4N_IOACCEL_SYNC_F_PAGEON_DONE    (1u << 0)
#define RDNA4N_IOACCEL_SYNC_F_GPU_DIRTY      (1u << 1)
#define RDNA4N_IOACCEL_SYNC_F_VRAM_VALID     (1u << 2)
#define RDNA4N_IOACCEL_SYNC_F_PRIMARY_PLANE  (1u << 3)
#define RDNA4N_IOACCEL_SYNC_F_SECONDARY_PLANE (1u << 4)

struct rdna4n_ioaccel_res_import_in {
    uint32_t iosurface_id;        /*  0 */
    uint32_t ioaccel_resource_id; /*  4 */
    uint32_t cur_seed;            /*  8 */
    uint32_t flags;               /* 12 */
    uint32_t width;               /* 16 */
    uint32_t height;              /* 20 */
    uint32_t bpr;                 /* 24 */
    uint32_t reserved;            /* 28: must be 0 */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_import_in) == 32,
                     "rdna4n_ioaccel_res_import_in must be 32 B");

struct rdna4n_ioaccel_res_import_out {
    uint32_t bo_handle;           /*  0: standard session handle 1..RDNA4N_MAX_BOS-1 */
    uint32_t vram_pitch;          /*  4: 256B-aligned linear row pitch */
    uint64_t bo_size;             /*  8: page-aligned VRAM BO size */
    uint64_t fence_export_token;  /* 16: latest producer timeline token (0 if none) */
    uint64_t fence_value;         /* 24: latest producer timeline value */
    uint32_t synced_seed;         /* 32: last IOSurface seed synced into VRAM */
    uint32_t status;              /* 36: RDNA4N_IOACCEL_RES_* */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_import_out) == 40,
                     "rdna4n_ioaccel_res_import_out must be 40 B");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_ioaccel_res_import_out, bo_size) == 8,
                     "ioaccel_res_import_out.bo_size at 8");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_ioaccel_res_import_out, fence_export_token) == 16,
                     "ioaccel_res_import_out.fence_export_token at 16");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_ioaccel_res_import_out, synced_seed) == 32,
                     "ioaccel_res_import_out.synced_seed at 32");

struct rdna4n_ioaccel_res_sync_in {
    uint32_t op;                  /*  0: RDNA4N_IOACCEL_SYNC_OP_* */
    uint32_t flags;               /*  4: HAS_SYNCOBJ or HAS_TOKEN (not both) */
    uint32_t iosurface_id;        /*  8 */
    uint32_t ioaccel_resource_id; /* 12 */
    uint32_t cur_seed;            /* 16 */
    uint32_t syncobj_handle;      /* 20: session timeline handle if HAS_SYNCOBJ */
    uint64_t fence_export_token;  /* 24: exported token if HAS_TOKEN */
    uint64_t fence_value;         /* 32 */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_sync_in) == 40,
                     "rdna4n_ioaccel_res_sync_in must be 40 B");
RDNA4N_STATIC_ASSERT(offsetof(struct rdna4n_ioaccel_res_sync_in, fence_export_token) == 24,
                     "ioaccel_res_sync_in.fence_export_token at 24");

struct rdna4n_ioaccel_res_sync_out {
    uint64_t fence_export_token;  /*  0 */
    uint64_t fence_value;         /*  8 */
    uint32_t synced_seed;         /* 16 */
    uint32_t flags;               /* 20: PAGEON_DONE | GPU_DIRTY | VRAM_VALID | PRIMARY_PLANE */
    uint32_t status;              /* 24: RDNA4N_IOACCEL_RES_* */
    uint32_t reserved;            /* 28: 0 */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_ioaccel_res_sync_out) == 32,
                     "rdna4n_ioaccel_res_sync_out must be 32 B");

/* ---- WindowServer-only protected video IOSurface GPU-VM import (selector 62) ---- */
#define RDNA4N_PROT_IOSURF_OK              0u
#define RDNA4N_PROT_IOSURF_ERR_NOT_PRIV    1u
#define RDNA4N_PROT_IOSURF_ERR_UNAVAILABLE 2u
#define RDNA4N_PROT_IOSURF_ERR_NOT_FOUND   3u
#define RDNA4N_PROT_IOSURF_ERR_BAD_ARG     4u
#define RDNA4N_PROT_IOSURF_ERR_NO_MEM      5u
#define RDNA4N_PROT_IOSURF_ERR_DMA         6u

#define RDNA4N_PROT_IOSURF_F_SUBRANGE      (1u << 0)

struct rdna4n_protected_iosurf_import_in {
    uint32_t iosurface_id;  /*  0: IOSurfaceID accessible to WindowServer fTask */
    uint32_t plane_index;   /*  4: plane index (0 for single-plane / Y, 1+ for chroma) */
    uint32_t width;         /*  8: plane width in pixels */
    uint32_t height;        /* 12: plane height in pixels */
    uint32_t bytes_per_row; /* 16: plane row stride in bytes */
    uint32_t flags;         /* 20: RDNA4N_PROT_IOSURF_F_* */
    uint64_t plane_offset;  /* 24: byte offset when F_SUBRANGE is set (else 0) */
    uint64_t plane_size;    /* 32: byte span when F_SUBRANGE is set (else 0) */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_protected_iosurf_import_in) == 40,
                     "rdna4n_protected_iosurf_import_in must be 40 B");

struct rdna4n_protected_iosurf_import_out {
    uint32_t bo_handle;          /*  0: session BO handle 1..RDNA4N_MAX_BOS-1 (GPU-only, zero CPU VA) */
    uint32_t status;             /*  4: RDNA4N_PROT_IOSURF_* */
    uint64_t bo_size;            /*  8: page-aligned mapped GPU BO size in bytes */
    uint64_t plane_offset_in_bo; /* 16: sub-page byte offset to plane start inside BO (0..4095) */
    uint64_t alloc_size;         /* 24: total kernel IOSurface IOMemoryDescriptor length in bytes */
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_protected_iosurf_import_out) == 32,
                     "rdna4n_protected_iosurf_import_out must be 32 B");

RDNA4N_STATIC_ASSERT(RDNA4N_SEL_COUNT_1_17 == 46, "ABI 1.17 selector count");
RDNA4N_STATIC_ASSERT(RDNA4N_SEL_COUNT_2_0 == 57, "ABI 2.0 selector count");
RDNA4N_STATIC_ASSERT(RDNA4N_SEL_COUNT_2_1 == 59, "ABI 2.1 selector count");
RDNA4N_STATIC_ASSERT(RDNA4N_SEL_COUNT_2_2 == 61, "ABI 2.2 selector count");
RDNA4N_STATIC_ASSERT(RDNA4N_SEL_PROTECTED_IOSURF_IMPORT == 62, "protected IOSurface import slot");
RDNA4N_STATIC_ASSERT(RDNA4N_SEL_COUNT_MAX == 63, "selector table upper bound");

#endif /* GARNET_NATIVE_ABI_H */
