/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Pure MES 12.1 User-Mode Queue (UMQ) exclusive BAR2 doorbell page allocator
 * and validator.
 *
 * Hardware security invariant (NBIF 6.3.1):
 *   - BAR2 Page 0 ([0x0000..0x0FFF]) holds ALL kernel doorbells (KIQ/MEC/MES/
 *     GFX/SDMA0/IH/VCN) and MUST NEVER be mapped into userspace.
 *   - Per-session exclusive 4 KiB BAR2 doorbell pages begin at pageIdx = 1 + slot
 *     (byte offset = pageIdx * 0x1000, dword offset = pageIdx * 0x400), routed
 *     by NBIF 6.3.1 GC/MES wildcard S2A Entry 0/3 (RANGE_SIZE = 0).
 */
#ifndef GARNET_MES_UMQ_PURE_H
#define GARNET_MES_UMQ_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../GarnetNativeABI.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_UMQ_MAX_SESSIONS           256u
#define GARNET_UMQ_MAX_QUEUES_PER_SESSION 2u
#define GARNET_UMQ_MAX_SLOTS              GARNET_UMQ_MAX_SESSIONS
#define GARNET_UMQ_MAX_QUEUES             (GARNET_UMQ_MAX_SESSIONS * GARNET_UMQ_MAX_QUEUES_PER_SESSION)
#define GARNET_UMQ_PAGE_BYTES             4096u
#define GARNET_UMQ_PAGE_DWORDS            1024u /* 0x400 dwords per 4 KiB BAR2 page */
#define GARNET_UMQ_DOORBELL_STRIDE_BYTES  64u   /* 64B cacheline-aligned per-queue offset inside session BAR2 page */
#define GARNET_UMQ_DOORBELL_STRIDE_DWORDS (GARNET_UMQ_DOORBELL_STRIDE_BYTES / 4u)
/* Per-4K-page CP engine partitions matching CP_MEC [0x000..0x450] and CP_RB [0x458..0x7F8]. */
#define GARNET_UMQ_COMPUTE_DB_PAGE_BASE   0x000u
#define GARNET_UMQ_GFX_DB_PAGE_BASE       0x480u
#define GARNET_UMQ_MIN_PAGE_IDX           1u    /* Page 0 is strictly kernel-private! */
#define GARNET_UMQ_CP_DOORBELL_REG_MASK   0x0FFFFFFCu
#define GARNET_UMQ_CP_DOORBELL_QWORD_MASK 0x0FFFFFF8u
#define GARNET_UMQ_MIN_RING_BYTES         (16u * 1024u)
#define GARNET_UMQ_MAX_RING_BYTES         (256u * 1024u)
/* 2-page kernel-reserved SQ trap VA window across VMs 1..15 (D4):
 *   Page 0 (0x3E000): RO+X GFX12 first-level SQ trap handler (TBA)
 *   Page 1 (0x3F000): Reserved kernel-private TMA fault-PC ring (0.4.1)
 * Both pages sit inside [0x0000..0x3FFFF] below GARNET_UMQ_USER_VA_MIN. */
#define GARNET_UMQ_SQ_TRAP_TBA_VA         0x000000000003E000ull
#define GARNET_UMQ_SQ_TRAP_TMA_VA         0x000000000003F000ull
#define GARNET_UMQ_SQ_TRAP_RESERVE_PAGES  2u
#define GARNET_UMQ_SQ_TRAP_RESERVE_BYTES  (2ull * GARNET_UMQ_PAGE_BYTES)
#define GARNET_UMQ_USER_VA_MIN            0x0000000000040000ull
#define GARNET_UMQ_USER_VA_MAX            0x0000800000000000ull
#define GARNET_UMQ_PROCESS_VA_END_PFN     ((1ull << 36) - 1ull) /* 48-bit GFX12 user PFN ceiling */
#define GARNET_UMQ_PROCESS_QUANTUM_US     100000ull             /* 100 ms default MES process quantum */
/* When more queues are in use than the hardware has slots, a queue that ran out of work keeps
 * its slot until this ends. With 10000 that held up running work for 5 ms each time. */
#define GARNET_UMQ_GANG_QUANTUM_US        1000ull
#define GARNET_UMQ_VM_CONTEXT_CNTL        0x00000007u           /* ENABLE=1 | DEPTH=3 (4-level) | BLK=0 | RETRY=0 */
#define GARNET_UMQ_MAX_PINNED_BOS         4u                    /* ring, rptr, wptr, optional eop */
#define GARNET_UMQ_SLOT_NONE              0xFFFFFFFFu

enum {
    GARNET_UMQ_OK            = 0u,
    GARNET_UMQ_ERR_NO_MEMORY = 0xe00002bdu,
    GARNET_UMQ_ERR_NO_RES    = 0xe00002beu,
    GARNET_UMQ_ERR_BAD_ARG   = 0xe00002c2u,
    GARNET_UMQ_ERR_UNSUPP    = 0xe00002c7u,
    GARNET_UMQ_ERR_BUSY      = 0xe00002d5u,
    GARNET_UMQ_ERR_NOT_READY = 0xe00002d8u,
    GARNET_UMQ_ERR_NOT_PERM  = 0xe00002e2u,
    GARNET_UMQ_ERR_ABORTED   = 0xe00002ebu,
    GARNET_UMQ_ERR_NOT_FOUND = 0xe00002f0u,
};

static inline bool garnet_umq_is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline uint32_t garnet_umq_max_pages_for_bar2(uint64_t bar2_size) {
    if (bar2_size < 2ull * GARNET_UMQ_PAGE_BYTES) return 0u;
    const uint64_t usable = (bar2_size / GARNET_UMQ_PAGE_BYTES) - 1ull;
    return (usable > GARNET_UMQ_MAX_SLOTS) ? GARNET_UMQ_MAX_SLOTS : (uint32_t)usable;
}

/*
 * Computes the exclusive 4 KiB BAR2 page for `session_slot` (0..255).
 * Page 0 is strictly forbidden; slot s always receives pageIdx = 1 + s.
 */
static inline bool garnet_umq_page_for_slot(uint32_t session_slot,
                                            uint64_t bar2_size,
                                            uint32_t *out_page_idx,
                                            uint64_t *out_byte_off,
                                            uint32_t *out_dword_off) {
    if (session_slot >= GARNET_UMQ_MAX_SLOTS) return false;
    const uint32_t page_idx = GARNET_UMQ_MIN_PAGE_IDX + session_slot;
    const uint64_t byte_off = (uint64_t)page_idx * GARNET_UMQ_PAGE_BYTES;
    if (byte_off < GARNET_UMQ_PAGE_BYTES) return false;
    if (byte_off > bar2_size || GARNET_UMQ_PAGE_BYTES > bar2_size - byte_off) return false;
    if (out_page_idx)  *out_page_idx  = page_idx;
    if (out_byte_off)  *out_byte_off  = byte_off;
    if (out_dword_off) *out_dword_off = page_idx * GARNET_UMQ_PAGE_DWORDS;
    return true;
}

/*
 * Strict BAR2 subrange guard for clientMemoryForType(RDNA4N_MEM_UMQ_DOORBELL_PAGE):
 * refuses Page 0, non-page-aligned offsets, lengths != 4096, and out-of-bounds offsets.
 */
static inline bool garnet_umq_bar2_subrange_safe(uint64_t byte_off,
                                                 uint64_t len,
                                                 uint64_t bar2_size) {
    if (len != GARNET_UMQ_PAGE_BYTES) return false;
    if (byte_off < GARNET_UMQ_PAGE_BYTES) return false; /* Page 0 strictly forbidden */
    if ((byte_off & (GARNET_UMQ_PAGE_BYTES - 1ull)) != 0ull) return false;
    if (byte_off > bar2_size || len > bar2_size - byte_off) return false;
    return true;
}

/*
 * Computes the BAR2 doorbell page and 64B-aligned in-page offset for a queue sub-slot
 * (0..GARNET_UMQ_MAX_QUEUES_PER_SESSION-1) inside `session_slot`'s exclusive BAR2 page >= 1.
 * GFX queues land inside CP_RB_DOORBELL_RANGE ([0x458..0x7F8]) and Compute queues inside
 * CP_MEC_DOORBELL_RANGE ([0x000..0x450]) so GFX12 CPF does not misroute GFX rings into MEC.
 */
static inline bool garnet_umq_doorbell_for_queue(uint32_t session_slot,
                                                 uint32_t queue_subslot,
                                                 uint32_t queue_type,
                                                 uint64_t bar2_size,
                                                 uint32_t *out_page_idx,
                                                 uint64_t *out_page_byte_off,
                                                 uint32_t *out_in_page_off,
                                                 uint32_t *out_dword_off) {
    if (queue_subslot >= GARNET_UMQ_MAX_QUEUES_PER_SESSION) return false;
    if (queue_type != RDNA4N_UMQ_TYPE_GFX && queue_type != RDNA4N_UMQ_TYPE_COMPUTE) return false;
    uint32_t page_idx = 0u, base_dw = 0u;
    uint64_t page_byte_off = 0ull;
    if (!garnet_umq_page_for_slot(session_slot, bar2_size, &page_idx, &page_byte_off, &base_dw)) {
        return false;
    }
    if (!garnet_umq_bar2_subrange_safe(page_byte_off, GARNET_UMQ_PAGE_BYTES, bar2_size)) {
        return false;
    }
    const uint32_t ip_base = (queue_type == RDNA4N_UMQ_TYPE_GFX)
                                 ? GARNET_UMQ_GFX_DB_PAGE_BASE
                                 : GARNET_UMQ_COMPUTE_DB_PAGE_BASE;
    const uint32_t in_page_off = ip_base + queue_subslot * GARNET_UMQ_DOORBELL_STRIDE_BYTES;
    if ((in_page_off & 7u) != 0u || in_page_off > GARNET_UMQ_PAGE_BYTES - 8u) return false;
    if (out_page_idx)      *out_page_idx      = page_idx;
    if (out_page_byte_off) *out_page_byte_off = page_byte_off;
    if (out_in_page_off)   *out_in_page_off   = in_page_off;
    if (out_dword_off)     *out_dword_off     = base_dw + (in_page_off >> 2);
    return true;
}

/*
 * GFX12 MQD rptr writeback block size (shift = 2 -> 2^(2+1) = 8 dwords = 32 bytes),
 * matching RADV's 8-dword submit alignment so single submits flush rptr to sysmem.
 */
enum {
    GARNET_UMQ_RPTR_BLOCK_SHIFT  = 2u,
    GARNET_UMQ_RPTR_BLOCK_DWORDS = (1u << (GARNET_UMQ_RPTR_BLOCK_SHIFT + 1u)),
};

/*
 * Wraparound-safe UMQ activity check from sysmem writeback pointers (zero GC MMIO):
 * busy when at least one full rptr-writeback block remains unconsumed or wptr moved.
 */
static inline bool garnet_umq_ring_busy(uint32_t rptr_raw,
                                        uint64_t wptr_raw,
                                        uint32_t ring_size_bytes,
                                        uint64_t last_wptr,
                                        bool *out_moved) {
    if (out_moved) *out_moved = false;
    if (ring_size_bytes < GARNET_UMQ_MIN_RING_BYTES || !garnet_umq_is_pow2_u32(ring_size_bytes)) {
        return false;
    }
    const uint32_t mask = (ring_size_bytes >> 2) - 1u;
    const bool moved = (wptr_raw != last_wptr);
    if (out_moved) *out_moved = moved;
    const uint32_t pending = (((uint32_t)wptr_raw) - rptr_raw) & mask;
    return moved || (pending >= GARNET_UMQ_RPTR_BLOCK_DWORDS);
}

/* Work is outstanding right now; a write pointer that moved since the last look does not count. */
static inline bool garnet_umq_ring_pending(uint32_t rptr_raw, uint64_t wptr_raw, uint32_t ring_size_bytes) {
    return garnet_umq_ring_busy(rptr_raw, wptr_raw, ring_size_bytes, wptr_raw, (bool *)0);
}

static inline bool garnet_umq_va_overlaps_trap_reserve(uint64_t va, uint64_t bytes) {
    if (bytes == 0ull) return false;
    if (va > UINT64_MAX - bytes) return true;
    const uint64_t end = va + bytes;
    const uint64_t res_end = GARNET_UMQ_SQ_TRAP_TBA_VA + GARNET_UMQ_SQ_TRAP_RESERVE_BYTES;
    return va < res_end && GARNET_UMQ_SQ_TRAP_TBA_VA < end;
}

static inline bool garnet_umq_va_ok(uint64_t va, uint64_t align, uint64_t bytes) {
    if (va == 0ull || bytes == 0ull) return false;
    if ((va & (align - 1ull)) != 0ull) return false;
    if (va < GARNET_UMQ_USER_VA_MIN) return false;
    if (garnet_umq_va_overlaps_trap_reserve(va, bytes)) return false;
    if (va >= GARNET_UMQ_USER_VA_MAX || bytes > GARNET_UMQ_USER_VA_MAX - va) return false;
    return true;
}

static inline uint32_t garnet_umq_validate_create(const struct rdna4n_umq_create_in *in) {
    if (!in) return GARNET_UMQ_ERR_BAD_ARG;
    if (in->abi != GARNET_NATIVE_ABI_VERSION) return GARNET_UMQ_ERR_UNSUPP;
    if (in->flags != 0u || in->reserved != 0ull) return GARNET_UMQ_ERR_BAD_ARG;
    if (in->queue_type != RDNA4N_UMQ_TYPE_GFX && in->queue_type != RDNA4N_UMQ_TYPE_COMPUTE) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (!garnet_umq_is_pow2_u32(in->ring_size_bytes) ||
        in->ring_size_bytes < GARNET_UMQ_MIN_RING_BYTES ||
        in->ring_size_bytes > GARNET_UMQ_MAX_RING_BYTES) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (!garnet_umq_va_ok(in->ring_gpu_va, GARNET_UMQ_PAGE_BYTES, in->ring_size_bytes)) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (!garnet_umq_va_ok(in->rptr_gpu_va, 8ull, 8ull) ||
        !garnet_umq_va_ok(in->wptr_gpu_va, 8ull, 8ull)) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (in->queue_type == RDNA4N_UMQ_TYPE_COMPUTE && in->eop_gpu_va == 0ull) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (in->eop_gpu_va != 0ull &&
        !garnet_umq_va_ok(in->eop_gpu_va, GARNET_UMQ_PAGE_BYTES, GARNET_UMQ_PAGE_BYTES)) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    return GARNET_UMQ_OK;
}

static inline uint32_t garnet_umq_log2_u32(uint32_t v) {
    uint32_t r = 0u;
    while ((1u << r) < v && r < 31u) ++r;
    return r;
}

/*
 * Builds a GFX12 user-mode GFX MQD page (matching GfxMqdOff in amdgpu_gfx.h and
 * cp_gfx_mqd_init in cp_v12_0.cpp) using the user-VMID ring/rptr/wptr/shadow VAs
 * and the session's exclusive BAR2 Page >= 1 doorbell dword offset.
 */
static inline void garnet_umq_build_gfx12_gfx_mqd(uint32_t mqd[1024],
                                                  uint64_t mqd_mc,
                                                  uint64_t ring_va,
                                                  uint32_t ring_bytes,
                                                  uint64_t rptr_va,
                                                  uint64_t wptr_va,
                                                  uint64_t csa_va,
                                                  uint32_t doorbell_dw_off) {
    for (uint32_t i = 0u; i < 1024u; ++i) mqd[i] = 0u;
    const uint32_t ring_dwords = ring_bytes >> 2;
    const uint32_t log2_dw     = garnet_umq_log2_u32(ring_dwords);
    const uint32_t bufsz       = (log2_dw > 0u) ? (log2_dw - 1u) : 0u;
    const uint32_t blksz       = (bufsz >= GARNET_UMQ_RPTR_BLOCK_SHIFT) ? GARNET_UMQ_RPTR_BLOCK_SHIFT : bufsz;

    /* Force shadow_base=0: GFX12 CSA shadowing hangs without a state-init preamble IB and INHERIT_VMID. */
    (void)csa_va;
    mqd[0] = 0u;                                           /* shadow_base_lo */
    mqd[1] = 0u;                                           /* shadow_base_hi */
    mqd[128] = (uint32_t)(mqd_mc & 0xFFFFFFFFull);         /* cp_mqd_base_addr */
    mqd[129] = (uint32_t)(mqd_mc >> 32);                   /* cp_mqd_base_addr_hi */
    mqd[130] = 1u;                                         /* cp_gfx_hqd_active */
    mqd[131] = 0u;                                         /* cp_gfx_hqd_vmid (assigned by MES) */
    mqd[134] = 0u;                                         /* cp_gfx_hqd_queue_priority */
    mqd[135] = 0x00000A01u;                                /* cp_gfx_hqd_quantum */
    mqd[136] = (uint32_t)(ring_va >> 8);                   /* cp_gfx_hqd_base */
    mqd[137] = (uint32_t)(ring_va >> 40);                  /* cp_gfx_hqd_base_hi */
    mqd[139] = (uint32_t)(rptr_va & 0xFFFFFFFCull);        /* cp_gfx_hqd_rptr_addr */
    mqd[140] = (uint32_t)((rptr_va >> 32) & 0xFFFFu);      /* cp_gfx_hqd_rptr_addr_hi */
    mqd[141] = (uint32_t)(wptr_va & 0xFFFFFFFCull);        /* cp_rb_wptr_poll_addr_lo */
    mqd[142] = (uint32_t)((wptr_va >> 32) & 0xFFFFu);      /* cp_rb_wptr_poll_addr_hi */
    mqd[143] = 0x40000000u | ((doorbell_dw_off & 0x03FFFFFFu) << 2); /* cp_rb_doorbell_control */
    /* CP_GFX_HQD_CNTL: RB_NON_PRIV (bit 15 = 0x8000) MUST be 1 for unprivileged user GFX UMQ! */
    mqd[145] = 0x00F08000u | (bufsz & 0x3Fu) | ((blksz & 0x3Fu) << 8); /* cp_gfx_hqd_cntl */
    mqd[162] = 0x00000100u;                                /* cp_gfx_mqd_control */
}

/*
 * Builds a GFX12 non-privileged user-mode Compute MQD page (matching ComputeMqdOff
 * in amdgpu_gfx.h and cp_compute_mqd_init in cp_v12_0.cpp, with PRIV_STATE=0 and
 * KMD_QUEUE=0 for unprivileged user queues).
 */
static inline void garnet_umq_build_gfx12_compute_mqd(uint32_t mqd[1024],
                                                      uint64_t mqd_mc,
                                                      uint64_t ring_va,
                                                      uint32_t ring_bytes,
                                                      uint64_t rptr_va,
                                                      uint64_t wptr_va,
                                                      uint64_t eop_va,
                                                      uint32_t doorbell_dw_off) {
    for (uint32_t i = 0u; i < 1024u; ++i) mqd[i] = 0u;
    const uint32_t ring_dwords = ring_bytes >> 2;
    const uint32_t qsz         = (garnet_umq_log2_u32(ring_dwords) > 0u)
                                     ? (garnet_umq_log2_u32(ring_dwords) - 1u)
                                     : 0u;
    const uint32_t rptr_blk    = (qsz >= GARNET_UMQ_RPTR_BLOCK_SHIFT) ? GARNET_UMQ_RPTR_BLOCK_SHIFT : qsz;
    /* Default PQ_CONTROL with UNORD_DISPATCH=1, PRIV_STATE=0, KMD_QUEUE=0, NO_UPDATE_RPTR=0. */
    uint32_t pq_ctrl = 0x00308509u;
    pq_ctrl = (pq_ctrl & ~0x0000003Fu) | (qsz & 0x3Fu);
    pq_ctrl = (pq_ctrl & ~0x00003F00u) | ((rptr_blk & 0x3Fu) << 8);
    pq_ctrl |= (1u << 28);             /* UNORD_DISPATCH=1 */
    pq_ctrl &= ~(1u << 27);            /* NO_UPDATE_RPTR=0 */
    pq_ctrl &= ~(1u << 29);            /* TUNNEL_DISPATCH=0 */
    pq_ctrl &= ~(1u << 30);            /* PRIV_STATE=0 (unprivileged user queue) */
    pq_ctrl &= ~(1u << 31);            /* KMD_QUEUE=0 */

    const uint32_t db_ctrl  = 0x40000000u | ((doorbell_dw_off & 0x03FFFFFFu) << 2);
    const uint32_t eop_sz   = garnet_umq_log2_u32(GARNET_UMQ_PAGE_BYTES / 4u) - 1u;
    const uint64_t hqd_base = ring_va >> 8;
    const uint64_t eop_base = eop_va >> 8;

    mqd[0]   = 0xC0310800u;                                /* header */
    mqd[11]  = 1u;                                         /* compute_pipelinestat_enable */
    mqd[23]  = 0xFFFFFFFFu;                                /* compute_static_thread_mgmt_se0 */
    mqd[24]  = 0xFFFFFFFFu;                                /* compute_static_thread_mgmt_se1 */
    mqd[26]  = 0xFFFFFFFFu;                                /* compute_static_thread_mgmt_se2 */
    mqd[27]  = 0xFFFFFFFFu;                                /* compute_static_thread_mgmt_se3 */
    mqd[32]  = 7u;                                         /* compute_misc_reserved */
    mqd[128] = (uint32_t)(mqd_mc & 0xFFFFFFFCull);         /* cp_mqd_base_addr_lo */
    mqd[129] = (uint32_t)(mqd_mc >> 32);                   /* cp_mqd_base_addr_hi */
    mqd[130] = 0u;                                         /* cp_hqd_active (MES activates via ADD_QUEUE) */
    mqd[131] = 0u;                                         /* cp_hqd_vmid (assigned by MES) */
    mqd[132] = 0x0BE05501u;                                /* cp_hqd_persistent_state */
    mqd[135] = 0x00000111u;                                /* cp_hqd_quantum (EN=1|SCALE=1|DURATION=1) */
    mqd[136] = (uint32_t)(hqd_base & 0xFFFFFFFFull);       /* cp_hqd_pq_base_lo */
    mqd[137] = (uint32_t)(hqd_base >> 32);                 /* cp_hqd_pq_base_hi */
    mqd[139] = (uint32_t)(rptr_va & 0xFFFFFFFCull);        /* cp_hqd_pq_rptr_report_addr_lo */
    mqd[140] = (uint32_t)((rptr_va >> 32) & 0xFFFFu);      /* cp_hqd_pq_rptr_report_addr_hi */
    mqd[141] = (uint32_t)(wptr_va & 0xFFFFFFF8ull);        /* cp_hqd_pq_wptr_poll_addr_lo */
    mqd[142] = (uint32_t)((wptr_va >> 32) & 0xFFFFu);      /* cp_hqd_pq_wptr_poll_addr_hi */
    mqd[143] = db_ctrl;                                    /* cp_hqd_pq_doorbell_control */
    mqd[145] = pq_ctrl;                                    /* cp_hqd_pq_control */
    mqd[149] = 0x00300000u;                                /* cp_hqd_ib_control */
    mqd[162] = 0x00000100u;                                /* cp_mqd_control */
    mqd[165] = (uint32_t)(eop_base & 0xFFFFFFFFull);       /* cp_hqd_eop_base_addr_lo */
    mqd[166] = (uint32_t)(eop_base >> 32);                 /* cp_hqd_eop_base_addr_hi */
    mqd[167] = (eop_sz & 0x3Fu);                           /* cp_hqd_eop_control */
    mqd[184] = (1u << 15);                                 /* reserved_184 */
}

/*
 * Syncs a freshly rebuilt GFX12 user-mode MQD's rptr/wptr fields to a quiescent
 * pre-S3 host wptr before MES_ADD_QUEUE so CP/MEC does not re-execute stale ring
 * commands [0..wptr) after D3cold / BACO resume.
 *
 * On GC 12.0 GFX HQDs, CP uses cp_gfx_hqd_offset (dw[144]) and cp_gfx_hqd_csmd_rptr
 * (dw[148]) as the active ring read cursor while cp_gfx_hqd_rptr (dw[138]) resets to 0.
 * Writing rptr only to dw[138] leaves offset/csmd_rptr at 0 and causes CP to replay
 * stale pre-S3 ring dwords [0..wptr) on MES_ADD_QUEUE.
 */
static inline void garnet_umq_sync_mqd_ptrs(uint32_t mqd[1024],
                                            uint32_t queue_type,
                                            uint32_t ring_size_bytes,
                                            uint64_t quiescent_wptr) {
    if (!mqd) return;
    const uint32_t ring_dwords = ring_size_bytes >> 2;
    const uint32_t rptr_masked = (ring_dwords > 0u && garnet_umq_is_pow2_u32(ring_dwords))
                                     ? (((uint32_t)quiescent_wptr) & (ring_dwords - 1u))
                                     : 0u;
    if (queue_type == RDNA4N_UMQ_TYPE_COMPUTE) {
        mqd[138] = rptr_masked;                                /* cp_hqd_pq_rptr */
        mqd[182] = (uint32_t)(quiescent_wptr & 0xFFFFFFFFull); /* cp_hqd_pq_wptr_lo */
        mqd[183] = (uint32_t)(quiescent_wptr >> 32);           /* cp_hqd_pq_wptr_hi */
    } else {
        mqd[138] = 0u;                                         /* cp_gfx_hqd_rptr (default 0) */
        mqd[144] = rptr_masked;                                /* cp_gfx_hqd_offset */
        mqd[148] = rptr_masked;                                /* cp_gfx_hqd_csmd_rptr */
        mqd[149] = (uint32_t)(quiescent_wptr & 0xFFFFFFFFull); /* cp_gfx_hqd_wptr */
        mqd[150] = (uint32_t)(quiescent_wptr >> 32);           /* cp_gfx_hqd_wptr_hi */
    }
}

/* Validates that a hardware-saved 4 KiB MQD snapshot matches the queue's MQD MC address. */
static inline bool garnet_umq_saved_mqd_valid(const uint32_t mqd[1024],
                                              uint64_t expected_mqd_mc) {
    if (!mqd || expected_mqd_mc == 0ull) return false;
    return mqd[128] == (uint32_t)(expected_mqd_mc & 0xFFFFFFFCull) &&
           mqd[129] == (uint32_t)(expected_mqd_mc >> 32);
}

/*
 * Sanitizes hardware-written HQD fields in a saved 4 KiB MQD snapshot before
 * MES_ADD_QUEUE on S3 resume: clears stale pre-S3 VMID (dw[131]) so MES assigns
 * a fresh VMID after D3cold, and sets cp_gfx_hqd_active / cp_hqd_active (dw[130])
 * to match a fresh MES_ADD_QUEUE (1 for GFX, 0 for Compute) while preserving all
 * saved ring/rptr/wptr/doorbell/offset/csmd_rptr state.
 */
static inline void garnet_umq_sanitize_saved_mqd(uint32_t mqd[1024],
                                                 uint32_t queue_type) {
    if (!mqd) return;
    mqd[130] = (queue_type == RDNA4N_UMQ_TYPE_COMPUTE) ? 0u : 1u; /* cp_hqd_active / cp_gfx_hqd_active */
    mqd[131] = 0u;                                                /* cp_hqd_vmid / cp_gfx_hqd_vmid */
}

/*
 * True if a resumed UMQ needs a post-MES_ADD_QUEUE doorbell re-ring because
 * host wptr advanced past s3QuiescedWptr or unconsumed ring dwords remain
 * (cur_wptr != cur_rptr mod ring_dwords).
 */
static inline bool garnet_umq_s3_needs_doorbell(uint64_t cur_wptr,
                                                uint64_t quiesced_wptr,
                                                uint32_t cur_rptr,
                                                uint32_t ring_size_bytes) {
    if (cur_wptr != quiesced_wptr) return true;
    if (ring_size_bytes >= GARNET_UMQ_MIN_RING_BYTES && garnet_umq_is_pow2_u32(ring_size_bytes)) {
        const uint32_t mask = (ring_size_bytes >> 2) - 1u;
        if (((((uint32_t)cur_wptr) - cur_rptr) & mask) != 0u) return true;
    }
    return false;
}

/* Per-queue UMQ BO/VA pin set protecting active UMQ mappings against BO_FREE / VA_UNMAP. */
struct GarnetUmqVaPinSet {
    bool     active;
    uint32_t queue_id;
    uint32_t count;
    uint32_t bo_handles[GARNET_UMQ_MAX_PINNED_BOS];
    uint64_t va_starts[GARNET_UMQ_MAX_PINNED_BOS];
    uint64_t va_sizes[GARNET_UMQ_MAX_PINNED_BOS];
};

static inline bool garnet_umq_pins_overlap_range(const struct GarnetUmqVaPinSet *pins,
                                                 uint64_t va_start,
                                                 uint64_t va_size) {
    if (!pins || !pins->active || va_size == 0ull || va_start > UINT64_MAX - va_size) return false;
    const uint64_t q_end = va_start + va_size;
    for (uint32_t i = 0u; i < pins->count && i < GARNET_UMQ_MAX_PINNED_BOS; ++i) {
        const uint64_t ps = pins->va_starts[i];
        const uint64_t pl = pins->va_sizes[i];
        if (pl == 0ull || ps > UINT64_MAX - pl) continue;
        const uint64_t pe = ps + pl;
        if (va_start < pe && ps < q_end) return true;
    }
    return false;
}

static inline bool garnet_umq_pin_array_overlaps_range(const struct GarnetUmqVaPinSet *pins,
                                                       uint32_t max_queues,
                                                       uint64_t va_start,
                                                       uint64_t va_size) {
    if (!pins) return false;
    for (uint32_t q = 0u; q < max_queues; ++q) {
        if (garnet_umq_pins_overlap_range(&pins[q], va_start, va_size)) return true;
    }
    return false;
}

static inline bool garnet_umq_pin_array_any_active(const struct GarnetUmqVaPinSet *pins,
                                                   uint32_t max_queues) {
    if (!pins) return false;
    for (uint32_t q = 0u; q < max_queues; ++q) {
        if (pins[q].active) return true;
    }
    return false;
}

static inline uint32_t garnet_umq_global_slot(uint32_t session_slot, uint32_t queue_subslot) {
    return session_slot * GARNET_UMQ_MAX_QUEUES_PER_SESSION + queue_subslot;
}

/*
 * Computes a non-zero 16-bit MES process_id / GFX12 IH PASID uniquely identifying
 * a session (low 8 bits = session_slot 0..255, high 8 bits = non-zero session_id
 * generation). Both queues in a session share the same PASID/VMID while UTCL2 IH
 * fault packets (16-bit PASID) resolve the exact session without PID > 65535 aliasing.
 */
static inline uint16_t garnet_umq_session_pasid(uint32_t session_slot, uint32_t session_id) {
    uint32_t gen = session_id & 0xFFu;
    if (gen == 0u) gen = 1u;
    return (uint16_t)((gen << 8) | (session_slot & 0xFFu));
}

static inline uint32_t garnet_umq_pasid_slot(uint16_t pasid) {
    return (uint32_t)(pasid & 0xFFu);
}

struct GarnetUmqEntry {
    bool     active;
    bool     hw_mapped;
    uint16_t process_id;
    uint32_t queue_id;
    uint32_t session_slot;
    uint32_t queue_subslot;
    uint32_t queue_type;
    uint32_t page_idx;
    uint32_t doorbell_in_page_offset;
    uint32_t doorbell_dword_offset;
    uint32_t ring_size_bytes;
    uint64_t session_token;
    uint64_t doorbell_byte_offset;
    uint64_t ring_gpu_va;
    uint64_t rptr_gpu_va;
    uint64_t wptr_gpu_va;
    uint64_t eop_gpu_va;
    uint64_t wptr_gart_mc;
    uint64_t rptr_gart_mc;
    uint64_t mqd_gpu_va;
    uint64_t proc_ctx_gpu_va;
    uint64_t gang_ctx_gpu_va;
};

struct GarnetUmqTable {
    uint64_t              bar2_size;
    uint32_t              max_pages;
    uint32_t              active_count;
    uint32_t              next_queue_id;
    bool                  quarantined;
    bool                  s3_quiesced;
    bool                  session_tombstoned[GARNET_UMQ_MAX_SESSIONS];
    bool                  slot_tombstoned[GARNET_UMQ_MAX_QUEUES];
    struct GarnetUmqEntry slots[GARNET_UMQ_MAX_QUEUES];
};

static inline void garnet_umq_table_init(struct GarnetUmqTable *t, uint64_t bar2_size) {
    if (!t) return;
    uint8_t *raw = (uint8_t *)t;
    for (size_t i = 0u; i < sizeof(*t); ++i) raw[i] = 0u;
    t->bar2_size     = bar2_size;
    t->max_pages     = garnet_umq_max_pages_for_bar2(bar2_size);
    t->next_queue_id = 1u;
}

/*
 * Permanently tombstones a leaked queue slot and its session's BAR2 doorbell page
 * after a failed MES_REMOVE_QUEUE so neither its VMID-0 GART PTEs nor its BAR2
 * doorbell page can ever be reused by a subsequent queue or session.
 */
static inline void garnet_umq_tombstone_slot(struct GarnetUmqTable *t, uint32_t gslot) {
    if (!t || gslot >= GARNET_UMQ_MAX_QUEUES) return;
    t->slot_tombstoned[gslot] = true;
    const uint32_t sess_slot = gslot / GARNET_UMQ_MAX_QUEUES_PER_SESSION;
    if (sess_slot < GARNET_UMQ_MAX_SESSIONS) {
        __atomic_store_n(&t->session_tombstoned[sess_slot], true, __ATOMIC_RELEASE);
    }
}

static inline uint32_t garnet_umq_session_active_count(const struct GarnetUmqTable *t,
                                                       uint64_t session_token) {
    if (!t || session_token == 0ull) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (t->slots[i].active && t->slots[i].session_token == session_token) ++n;
    }
    return n;
}

static inline uint32_t garnet_umq_find_by_session(const struct GarnetUmqTable *t,
                                                  uint64_t session_token) {
    if (!t || session_token == 0ull) return GARNET_UMQ_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (t->slots[i].active && t->slots[i].session_token == session_token) return i;
    }
    return GARNET_UMQ_SLOT_NONE;
}

static inline uint32_t garnet_umq_find_mapped_by_session(const struct GarnetUmqTable *t,
                                                         uint64_t session_token) {
    if (!t || session_token == 0ull) return GARNET_UMQ_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (t->slots[i].active && t->slots[i].hw_mapped &&
            t->slots[i].session_token == session_token) {
            return i;
        }
    }
    return GARNET_UMQ_SLOT_NONE;
}

static inline uint32_t garnet_umq_find_by_id(const struct GarnetUmqTable *t,
                                             uint64_t session_token,
                                             uint32_t queue_id) {
    if (!t || session_token == 0ull || queue_id == 0u) return GARNET_UMQ_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (t->slots[i].active &&
            t->slots[i].session_token == session_token &&
            t->slots[i].queue_id == queue_id) {
            return i;
        }
    }
    return GARNET_UMQ_SLOT_NONE;
}

static inline uint32_t garnet_umq_find_by_pasid(const struct GarnetUmqTable *t,
                                                uint16_t pasid) {
    if (!t || pasid == 0u) return GARNET_UMQ_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (t->slots[i].active && t->slots[i].process_id == pasid) {
            return i;
        }
    }
    return GARNET_UMQ_SLOT_NONE;
}

/*
 * Reserves a per-queue slot inside `session_slot`'s exclusive BAR2 page (`1 + session_slot`),
 * supporting up to GARNET_UMQ_MAX_QUEUES_PER_SESSION (2) active queues per session with
 * distinct 64B-aligned in-page doorbell offsets. Fails closed if BAR2 lacks pages, another
 * session owns the slot/page, or the session already reached its queue cap.
 */
static inline uint32_t garnet_umq_reserve(struct GarnetUmqTable *t,
                                          uint32_t session_slot,
                                          uint64_t session_token,
                                          const struct rdna4n_umq_create_in *in,
                                          uint32_t *out_slot) {
    if (!t || !in || session_token == 0ull) return GARNET_UMQ_ERR_BAD_ARG;
    if (t->quarantined) return GARNET_UMQ_ERR_ABORTED;
    if (t->s3_quiesced) return GARNET_UMQ_ERR_NOT_READY;
    const uint32_t vrc = garnet_umq_validate_create(in);
    if (vrc != GARNET_UMQ_OK) return vrc;
    if (session_slot >= GARNET_UMQ_MAX_SESSIONS) return GARNET_UMQ_ERR_BAD_ARG;
    if (t->session_tombstoned[session_slot]) return GARNET_UMQ_ERR_ABORTED;

    /* A session token must stay bound to a single session_slot (one BAR2 page). */
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (t->slots[i].active &&
            t->slots[i].session_token == session_token &&
            t->slots[i].session_slot != session_slot) {
            return GARNET_UMQ_ERR_BUSY;
        }
    }

    uint32_t chosen_sub = GARNET_UMQ_SLOT_NONE;
    for (uint32_t sub = 0u; sub < GARNET_UMQ_MAX_QUEUES_PER_SESSION; ++sub) {
        const uint32_t idx = garnet_umq_global_slot(session_slot, sub);
        if (t->slot_tombstoned[idx]) continue;
        if (t->slots[idx].active) {
            if (t->slots[idx].session_token != session_token) {
                return GARNET_UMQ_ERR_BUSY;
            }
        } else if (chosen_sub == GARNET_UMQ_SLOT_NONE) {
            chosen_sub = sub;
        }
    }
    if (chosen_sub == GARNET_UMQ_SLOT_NONE) return GARNET_UMQ_ERR_BUSY;

    uint32_t page_idx = 0u, in_page_off = 0u, dw_off = 0u;
    uint64_t byte_off = 0ull;
    if (!garnet_umq_doorbell_for_queue(session_slot, chosen_sub, in->queue_type, t->bar2_size,
                                       &page_idx, &byte_off, &in_page_off, &dw_off)) {
        return GARNET_UMQ_ERR_NO_RES;
    }
    if (!garnet_umq_bar2_subrange_safe(byte_off, GARNET_UMQ_PAGE_BYTES, t->bar2_size)) {
        return GARNET_UMQ_ERR_NOT_PERM;
    }

    /* Enforce BAR2 page exclusivity across sessions and doorbell uniqueness across all queues. */
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_QUEUES; ++i) {
        if (!t->slots[i].active) continue;
        if (t->slots[i].page_idx == page_idx && t->slots[i].session_token != session_token) {
            return GARNET_UMQ_ERR_BUSY;
        }
        if (t->slots[i].doorbell_dword_offset == dw_off) {
            return GARNET_UMQ_ERR_BUSY;
        }
    }

    uint32_t qid = t->next_queue_id++;
    if (qid == 0u) qid = t->next_queue_id++;

    const uint32_t gslot = garnet_umq_global_slot(session_slot, chosen_sub);
    struct GarnetUmqEntry *e = &t->slots[gslot];
    e->active                  = true;
    e->hw_mapped               = false;
    e->queue_id                = qid;
    e->session_slot            = session_slot;
    e->queue_subslot           = chosen_sub;
    e->queue_type              = in->queue_type;
    e->page_idx                = page_idx;
    e->doorbell_in_page_offset = in_page_off;
    e->doorbell_dword_offset   = dw_off;
    e->ring_size_bytes         = in->ring_size_bytes;
    e->session_token           = session_token;
    e->doorbell_byte_offset    = byte_off;
    e->ring_gpu_va             = in->ring_gpu_va;
    e->rptr_gpu_va             = in->rptr_gpu_va;
    e->wptr_gpu_va             = in->wptr_gpu_va;
    e->eop_gpu_va              = in->eop_gpu_va;
    e->wptr_gart_mc            = 0ull;
    e->rptr_gart_mc            = 0ull;
    e->mqd_gpu_va              = 0ull;
    e->proc_ctx_gpu_va         = 0ull;
    e->gang_ctx_gpu_va         = 0ull;
    t->active_count++;
    if (out_slot) *out_slot = gslot;
    return GARNET_UMQ_OK;
}

static inline void garnet_umq_release_slot(struct GarnetUmqTable *t, uint32_t slot) {
    if (!t || slot >= GARNET_UMQ_MAX_QUEUES || !t->slots[slot].active) return;
    struct GarnetUmqEntry *e = &t->slots[slot];
    uint8_t *raw = (uint8_t *)e;
    for (size_t i = 0u; i < sizeof(*e); ++i) raw[i] = 0u;
    if (t->active_count > 0u) t->active_count--;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GARNET_MES_UMQ_PURE_H */
