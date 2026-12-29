/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Shared C/C++ shared contract, ABI payloads, multi-SKU slot state machine,
 * packet encoders, and cross-queue dependency validators for User-Space SDMA
 * Transfer Rings & Async DMA.
 */
#ifndef GARNET_SDMA_USER_RING_PURE_H
#define GARNET_SDMA_USER_RING_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#define GARNET_SDMA_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GARNET_SDMA_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

/* ---- Append-only Native ABI contract (mirrors GarnetNativeABI.h conventions) ---- */
/*
 * Bit 62 = RDNA4N_SEQ_RING_COMPUTE, bit 61 = RDNA4N_SEQ_RING_VCN;
 * bit 60 tags async SDMA transfer ring seqnos (raw monotonic seqno in bits 59:0).
 */
#ifndef GARNET_SEQ_RING_SDMA
#define GARNET_SEQ_RING_SDMA     (1ull << 60)
#endif
#ifndef RDNA4N_SEQ_RING_SDMA
#define RDNA4N_SEQ_RING_SDMA     GARNET_SEQ_RING_SDMA
#endif

#ifndef GARNET_SEQ_RING_COMPUTE_BIT
#define GARNET_SEQ_RING_COMPUTE_BIT (1ull << 62)
#endif
#ifndef GARNET_SEQ_RING_VCN_BIT
#define GARNET_SEQ_RING_VCN_BIT     (1ull << 61)
#endif
#ifndef GARNET_SEQ_RING_TAG_MASK
#define GARNET_SEQ_RING_TAG_MASK    (GARNET_SEQ_RING_COMPUTE_BIT | GARNET_SEQ_RING_VCN_BIT | GARNET_SEQ_RING_SDMA)
#endif
#ifndef GARNET_SEQ_LAST_SENTINEL
#define GARNET_SEQ_LAST_SENTINEL    0xFFFFFFFFFFFFFFFFull
#endif

/* Hardware IP type and capability bit for append-only GarnetNativeABI.h integration. */
#ifndef GARNET_HW_IP_SDMA
#define GARNET_HW_IP_SDMA        3u
#endif
#ifndef RDNA4N_HW_IP_SDMA
#define RDNA4N_HW_IP_SDMA        GARNET_HW_IP_SDMA
#endif
#ifndef GARNET_CAP_ASYNC_SDMA
#define GARNET_CAP_ASYNC_SDMA    (1u << 15)
#endif
#ifndef RDNA4N_CAP_ASYNC_SDMA
#define RDNA4N_CAP_ASYNC_SDMA    GARNET_CAP_ASYNC_SDMA
#endif

/* Append-only IOUserClient selectors (immediately follow RDNA4N_SEL_COUNT_1_14 = 40). */
enum {
    GARNET_SEL_SDMA_RING_ALLOC = 40u, /* struct in: garnet_sdma_ring_alloc_in (32 B) -> struct out: garnet_sdma_ring_alloc_out (64 B) */
    GARNET_SEL_SDMA_RING_FREE  = 41u, /* scalar in: [0] slot_index */
    GARNET_SEL_SDMA_SUBMIT     = 42u, /* struct in: garnet_sdma_submit_in (128 B) + num_ibs * 32 B -> struct out: garnet_sdma_submit_out (32 B) */
    GARNET_SEL_SDMA_QUERY      = 43u, /* struct out: garnet_sdma_query_out (32 B) */
};

/* ---- Architectural limits & writeback page layout ---- */
#define GARNET_SDMA_MAX_SLOTS            4u
#define GARNET_SDMA_SLOTS_PER_ENGINE     2u
#define GARNET_SDMA_RING_MIN_BYTES       (16u * 1024u)
#define GARNET_SDMA_RING_MAX_BYTES       (256u * 1024u)
#define GARNET_SDMA_RING_VA_ALIGN        256ull
#define GARNET_SDMA_PAGE_BYTES           4096u
#define GARNET_SDMA_MAX_WAIT_DEPS        8u
#define GARNET_SDMA_MAX_IBS_PER_SUBMIT   64u
#define GARNET_SDMA_SLOT_ANY             0xFFFFFFFFu
#define GARNET_SDMA_RING_RESERVE_DW      32u

/* 64-byte cacheline-separated offsets inside each leased queue's 4 KiB writeback page. */
#define GARNET_SDMA_WB_RPTR_OFFSET       0x000u
#define GARNET_SDMA_WB_WPTR_OFFSET       0x040u
#define GARNET_SDMA_WB_FENCE_OFFSET      0x080u
#define GARNET_SDMA_WB_TIMESTAMP_OFFSET  0x0C0u

/* Ring allocation and submission flags. */
#define GARNET_SDMA_RING_F_DIRECT_USER   (1u << 0) /* Export ring + WB + single-page BAR2 doorbell to session */
#define GARNET_SDMA_RING_F_KERNEL_ASYNC  (1u << 1) /* Kernel-mediated async IB submission queue */
#define GARNET_SDMA_RING_F_MASK          (GARNET_SDMA_RING_F_DIRECT_USER | GARNET_SDMA_RING_F_KERNEL_ASYNC)

#define GARNET_SDMA_SUBMIT_F_HAS_FENCE   (1u << 0) /* Emit optional user fence before kernel seqno */
#define GARNET_SDMA_SUBMIT_F_GCR_SYNC    (1u << 1) /* Emit GL2 WB/INV GCR_REQ before user IBs */
#define GARNET_SDMA_SUBMIT_F_MASK        (GARNET_SDMA_SUBMIT_F_HAS_FENCE | GARNET_SDMA_SUBMIT_F_GCR_SYNC)

/* Canonical IOReturn codes (matching garnet_submit_pure.h / IOKit/IOReturn.h). */
enum {
    GARNET_SDMA_OK             = 0u,
    GARNET_SDMA_ERR_NO_MEMORY  = 0xe00002bdu,
    GARNET_SDMA_ERR_NO_RES     = 0xe00002beu,
    GARNET_SDMA_ERR_NO_SPACE   = 0xe00002bfu,
    GARNET_SDMA_ERR_NOT_PRIV   = 0xe00002c1u,
    GARNET_SDMA_ERR_BAD_ARG    = 0xe00002c2u,
    GARNET_SDMA_ERR_UNSUPP     = 0xe00002c7u,
    GARNET_SDMA_ERR_BUSY       = 0xe00002d5u,
    GARNET_SDMA_ERR_TIMEOUT    = 0xe00002d6u,
    GARNET_SDMA_ERR_NOT_READY  = 0xe00002d8u,
    GARNET_SDMA_ERR_NOT_PERM   = 0xe00002e2u,
    GARNET_SDMA_ERR_ABORTED    = 0xe00002ebu,
    GARNET_SDMA_ERR_NOT_FOUND  = 0xe00002f0u,
    GARNET_SDMA_ERR_IO         = 0xe00002cau,
};

/* Logical ring domain index used for cross-queue dependency routing. */
enum {
    GARNET_RING_KIND_GFX     = 0u,
    GARNET_RING_KIND_COMPUTE = 1u,
    GARNET_RING_KIND_VCN     = 2u,
    GARNET_RING_KIND_SDMA    = 3u,
    GARNET_RING_KIND_COUNT   = 4u,
    GARNET_RING_KIND_INVALID = 0xFFFFFFFFu,
};

/* ---- Native ABI wire structs (8-byte natural alignment, zero implicit padding) ---- */

struct garnet_sdma_query_out {
    uint32_t abi_version;     /* 0: = 1 */
    uint32_t flags;           /* 4: GARNET_SDMA_RING_F_* supported modes */
    uint32_t sdma_instances;  /* 8: 1 on Navi 44 (GC 12.0.0), 2 on Navi 48 (GC 12.0.1) */
    uint32_t num_queues;      /* 12: 2 on Navi 44, 4 on Navi 48, 0 if disabled */
    uint32_t ring_min_bytes;  /* 16: 16384 */
    uint32_t ring_max_bytes;  /* 20: 262144 */
    uint32_t max_wait_deps;   /* 24: 8 */
    uint32_t sdma_ip_version; /* 28: 0x070000 (Navi 44) or 0x070001 (Navi 48) */
};
GARNET_SDMA_STATIC_ASSERT(sizeof(struct garnet_sdma_query_out) == 32u, "garnet_sdma_query_out is 32 B");

struct garnet_sdma_ring_alloc_in {
    uint32_t abi;             /* 0: = 1 */
    uint32_t ring_size_bytes; /* 4: power-of-2 in [16 KiB, 256 KiB] */
    uint32_t preferred_slot;  /* 8: 0..3 or GARNET_SDMA_SLOT_ANY */
    uint32_t flags;           /* 12: exactly one of DIRECT_USER or KERNEL_ASYNC */
    uint64_t ring_gpu_va;     /* 16: required user-VMID ring VA for DIRECT_USER; must be 0 for KERNEL_ASYNC */
    uint64_t wb_gpu_va;       /* 24: required 4 KiB-aligned user-VMID WB page VA for DIRECT_USER; 0 for KERNEL_ASYNC */
};
GARNET_SDMA_STATIC_ASSERT(sizeof(struct garnet_sdma_ring_alloc_in) == 32u, "garnet_sdma_ring_alloc_in is 32 B");
GARNET_SDMA_STATIC_ASSERT(offsetof(struct garnet_sdma_ring_alloc_in, ring_gpu_va) == 16u, "ring_alloc_in.ring_gpu_va at 16");
GARNET_SDMA_STATIC_ASSERT(offsetof(struct garnet_sdma_ring_alloc_in, wb_gpu_va) == 24u, "ring_alloc_in.wb_gpu_va at 24");

struct garnet_sdma_ring_alloc_out {
    uint32_t slot_index;                /* 0: 0..3 */
    uint32_t sdma_instance;             /* 4: 0..1 */
    uint32_t sdma_queue;                /* 8: 1..2 */
    uint32_t vmid;                      /* 12: 1..15 */
    uint32_t ring_size_bytes;           /* 16 */
    uint32_t doorbell_dword_index;      /* 20: 0x202/0x204/0x216/0x218 */
    uint32_t doorbell_page_in_offset;   /* 24: byte offset inside the single 4 KiB BAR2 doorbell page */
    uint32_t flags;                     /* 28: granted GARNET_SDMA_RING_F_* */
    uint64_t ring_gpu_va;               /* 32 */
    uint64_t doorbell_bar2_page_offset; /* 40: 4 KiB-aligned BAR2 page offset for single-page mmap */
    uint32_t wb_rptr_offset;            /* 48: 0x000 */
    uint32_t wb_wptr_offset;            /* 52: 0x040 */
    uint32_t wb_fence_offset;           /* 56: 0x080 */
    uint32_t wb_timestamp_offset;       /* 60: 0x0C0 */
};
GARNET_SDMA_STATIC_ASSERT(sizeof(struct garnet_sdma_ring_alloc_out) == 64u, "garnet_sdma_ring_alloc_out is 64 B");
GARNET_SDMA_STATIC_ASSERT(offsetof(struct garnet_sdma_ring_alloc_out, ring_gpu_va) == 32u, "ring_alloc_out.ring_gpu_va at 32");
GARNET_SDMA_STATIC_ASSERT(offsetof(struct garnet_sdma_ring_alloc_out, wb_rptr_offset) == 48u, "ring_alloc_out.wb_rptr_offset at 48");

/* Followed inline by num_ibs * rdna4n_cs_ib (32 B each). */
struct garnet_sdma_submit_in {
    uint32_t abi;                                 /* 0: = 1 */
    uint32_t ctx_id;                              /* 4: context id from Ctx ALLOC */
    uint32_t slot_index;                          /* 8: leased slot or GARNET_SDMA_SLOT_ANY */
    uint32_t num_ibs;                             /* 12: 1..64 */
    uint32_t num_waits;                           /* 16: 0..8 cross-queue wait seqnos */
    uint32_t flags;                               /* 20: GARNET_SDMA_SUBMIT_F_* */
    uint32_t fence_handle;                        /* 24: user fence BO handle (when HAS_FENCE) */
    uint32_t fence_offset;                        /* 28: byte offset in fence BO (8-aligned) */
    uint64_t wait_seqnos[GARNET_SDMA_MAX_WAIT_DEPS]; /* 32..95: tagged GFX/COMPUTE/VCN/SDMA wait seqnos */
    uint64_t reserved[4];                         /* 96..127: must be 0 */
};
GARNET_SDMA_STATIC_ASSERT(sizeof(struct garnet_sdma_submit_in) == 128u, "garnet_sdma_submit_in is 128 B");
GARNET_SDMA_STATIC_ASSERT(offsetof(struct garnet_sdma_submit_in, wait_seqnos) == 32u, "submit_in.wait_seqnos at 32");
GARNET_SDMA_STATIC_ASSERT(offsetof(struct garnet_sdma_submit_in, reserved) == 96u, "submit_in.reserved at 96");

struct garnet_sdma_submit_out {
    uint64_t seqno;       /* 0: GARNET_SEQ_RING_SDMA | monotonic_seq */
    uint64_t wptr_bytes;  /* 8: queue WPTR byte position after submission */
    uint32_t slot_index;  /* 16: slot that executed this batch */
    uint32_t flags;       /* 20: bit 0 = GPU-side POLL_REGMEM wait emitted */
    uint32_t reserved[2]; /* 24..31 */
};
GARNET_SDMA_STATIC_ASSERT(sizeof(struct garnet_sdma_submit_out) == 32u, "garnet_sdma_submit_out is 32 B");

#define GARNET_SDMA_SUBMIT_OUT_GPU_WAIT (1u << 0)

/* ---- Pure descriptors & cross-queue dependency records ---- */

struct GarnetSdmaUserRingDesc {
    uint64_t ring_gpu_va;
    uint64_t wb_gpu_va;
    uint32_t ring_size_bytes;
    uint32_t wb_rptr_offset;
    uint32_t wb_wptr_offset;
    uint32_t wb_fence_offset;
    uint32_t wb_timestamp_offset;
    uint32_t doorbell_dword_index;
    uint64_t doorbell_byte_offset;
    uint64_t doorbell_bar2_page_offset;
    uint32_t doorbell_page_in_offset;
    uint32_t sdma_instance;
    uint32_t sdma_queue;
    uint32_t slot_index;
    uint32_t vmid;
    uint32_t flags;
    uint64_t session_token;
};

struct GarnetSdmaCrossQueueDeps {
    uint32_t num_waits;
    uint32_t reserved;
    uint64_t wait_seqnos[GARNET_SDMA_MAX_WAIT_DEPS];
    uint64_t emitted_seqno;
};

/* Static hardware slot topology matching kSDMAExtSlots[] in amdgpu_sdma.h. */
struct GarnetSdmaSlotHw {
    uint32_t instance;
    uint32_t queue;
    uint32_t doorbell_dword;
};

static inline struct GarnetSdmaSlotHw garnet_sdma_slot_hw(uint32_t slot_index) {
    struct GarnetSdmaSlotHw hw;
    switch (slot_index) {
    case 0u: hw.instance = 0u; hw.queue = 1u; hw.doorbell_dword = 0x202u; break;
    case 1u: hw.instance = 0u; hw.queue = 2u; hw.doorbell_dword = 0x204u; break;
    case 2u: hw.instance = 1u; hw.queue = 1u; hw.doorbell_dword = 0x216u; break;
    case 3u: hw.instance = 1u; hw.queue = 2u; hw.doorbell_dword = 0x218u; break;
    default: hw.instance = 0xFFFFFFFFu; hw.queue = 0u; hw.doorbell_dword = 0u; break;
    }
    return hw;
}

/* ---- Multi-SKU slot gating (Navi 44 GC 12.0.0 = 2 slots, Navi 48 GC 12.0.1 = 4 slots) ---- */

static inline uint32_t garnet_sdma_engine_count_for_sku(uint32_t gc_version, bool sdma1_present) {
    if (sdma1_present) return 2u;
    if (gc_version == 0x0c0000u) return 1u; /* Navi 44 (GC 12.0.0): 1 SDMA engine */
    if (gc_version == 0x0c0001u) return 2u; /* Navi 48 (GC 12.0.1): 2 SDMA engines */
    return 0u; /* Fail closed on unknown GC version without explicit SDMA1 discovery */
}

static inline uint32_t garnet_sdma_max_user_slots(uint32_t gc_version, uint32_t sdma_instances_present) {
    if (sdma_instances_present == 0u) return 0u;
    if (gc_version == 0x0c0000u) {
        return GARNET_SDMA_SLOTS_PER_ENGINE; /* 2 extra queues: SDMA0 Q1/Q2 */
    }
    if (gc_version == 0x0c0001u) {
        return (sdma_instances_present >= 2u) ? GARNET_SDMA_MAX_SLOTS : GARNET_SDMA_SLOTS_PER_ENGINE;
    }
    if (sdma_instances_present == 1u) return GARNET_SDMA_SLOTS_PER_ENGINE;
    if (sdma_instances_present >= 2u) return GARNET_SDMA_MAX_SLOTS;
    return 0u;
}

static inline uint32_t garnet_sdma_ip_version_for_sku(uint32_t gc_version, uint32_t sdma_instances) {
    if (gc_version == 0x0c0000u) return 0x070000u; /* SDMA 7.0.0 (Navi 44) */
    if (gc_version == 0x0c0001u) return 0x070001u; /* SDMA 7.0.1 (Navi 48) */
    return (sdma_instances >= 2u) ? 0x070001u : 0x070000u;
}

/* ---- Seqno tagging and ring classification ---- */

static inline bool garnet_seq_is_valid_tagged(uint64_t seq) {
    if (seq == GARNET_SEQ_LAST_SENTINEL) return true;
    if ((seq >> 63) != 0ull) return false;
    const uint64_t tags = seq & GARNET_SEQ_RING_TAG_MASK;
    /* At most one ring tag bit may be set. */
    if ((tags & (tags - 1ull)) != 0ull) return false;
    return true;
}

static inline uint32_t garnet_seq_ring_kind(uint64_t seq) {
    if (!garnet_seq_is_valid_tagged(seq)) return GARNET_RING_KIND_INVALID;
    if (seq == GARNET_SEQ_LAST_SENTINEL) return GARNET_RING_KIND_GFX;
    if ((seq & GARNET_SEQ_RING_SDMA) != 0ull) return GARNET_RING_KIND_SDMA;
    if ((seq & GARNET_SEQ_RING_VCN_BIT) != 0ull) return GARNET_RING_KIND_VCN;
    if ((seq & GARNET_SEQ_RING_COMPUTE_BIT) != 0ull) return GARNET_RING_KIND_COMPUTE;
    return GARNET_RING_KIND_GFX;
}

static inline uint64_t garnet_seq_raw(uint64_t seq) {
    return seq & ~GARNET_SEQ_RING_TAG_MASK;
}

static inline uint64_t garnet_seq_make_sdma(uint64_t raw_seq) {
    return (raw_seq & ~GARNET_SEQ_RING_TAG_MASK) | GARNET_SEQ_RING_SDMA;
}

/* ---- Bounds, alignment, VA, and doorbell validation ---- */

static inline bool garnet_sdma_is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline bool garnet_sdma_ring_size_valid(uint32_t ring_bytes) {
    return garnet_sdma_is_pow2_u32(ring_bytes) &&
           ring_bytes >= GARNET_SDMA_RING_MIN_BYTES &&
           ring_bytes <= GARNET_SDMA_RING_MAX_BYTES;
}

static inline bool garnet_sdma_va_canonical(uint64_t va) {
    const uint64_t top = va >> 47;
    return top == 0ull || top == 0x1FFFFull;
}

static inline bool garnet_sdma_ring_va_valid(uint64_t gpu_va, uint32_t ring_bytes) {
    if (gpu_va == 0ull || !garnet_sdma_ring_size_valid(ring_bytes)) return false;
    if ((gpu_va & (GARNET_SDMA_RING_VA_ALIGN - 1ull)) != 0ull) return false;
    if (gpu_va > UINT64_MAX - (uint64_t)ring_bytes) return false;
    if (!garnet_sdma_va_canonical(gpu_va)) return false;
    if (!garnet_sdma_va_canonical(gpu_va + (uint64_t)ring_bytes - 1ull)) return false;
    /* Must not straddle the 48-bit sign-extension boundary. */
    if (((gpu_va >> 47) & 1ull) != (((gpu_va + (uint64_t)ring_bytes - 1ull) >> 47) & 1ull)) {
        return false;
    }
    return true;
}

static inline bool garnet_sdma_vmid_valid_user(uint32_t vmid) {
    return vmid >= 1u && vmid <= 15u;
}

static inline bool garnet_sdma_doorbell_valid(uint32_t db_dword,
                                              uint32_t nbif_win_start_dw,
                                              uint32_t nbif_win_size_dw,
                                              uint64_t bar2_size_bytes) {
    /* 64-bit doorbells require an even dword index. */
    if ((db_dword & 1u) != 0u) return false;
    if (nbif_win_size_dw < 2u) return false;
    if (db_dword < nbif_win_start_dw) return false;
    if ((db_dword - nbif_win_start_dw) + 2u > nbif_win_size_dw) return false;
    const uint64_t byte_off = (uint64_t)db_dword * 4ull;
    if (byte_off > bar2_size_bytes || (bar2_size_bytes - byte_off) < 8ull) return false;
    return true;
}

static inline bool garnet_sdma_wb_layout_valid(uint32_t rptr_off, uint32_t wptr_off,
                                               uint32_t fence_off, uint32_t ts_off) {
    const uint32_t offs[4] = { rptr_off, wptr_off, fence_off, ts_off };
    for (uint32_t i = 0u; i < 4u; ++i) {
        if ((offs[i] & 7u) != 0u) return false;
        if (offs[i] + 8u > GARNET_SDMA_PAGE_BYTES) return false;
        for (uint32_t j = i + 1u; j < 4u; ++j) {
            if (offs[i] == offs[j]) return false;
        }
    }
    return true;
}

static inline bool garnet_sdma_wb_va_valid(uint64_t wb_gpu_va) {
    if (wb_gpu_va == 0ull) return false;
    if ((wb_gpu_va & ((uint64_t)GARNET_SDMA_PAGE_BYTES - 1ull)) != 0ull) return false;
    if (wb_gpu_va > UINT64_MAX - (uint64_t)GARNET_SDMA_PAGE_BYTES) return false;
    if (!garnet_sdma_va_canonical(wb_gpu_va)) return false;
    if (!garnet_sdma_va_canonical(wb_gpu_va + (uint64_t)GARNET_SDMA_PAGE_BYTES - 1ull)) return false;
    if (((wb_gpu_va >> 47) & 1ull) != (((wb_gpu_va + (uint64_t)GARNET_SDMA_PAGE_BYTES - 1ull) >> 47) & 1ull)) {
        return false;
    }
    return true;
}

static inline bool garnet_sdma_mode_flags_valid(uint32_t mode_flags) {
    /*
     * NBIF 6.3.1 S2A_DOORBELL_PORT2_RANGE_SIZE is max 1020 bytes (< 4 KiB),
     * placing all kernel doorbells in BAR2 Page 0. DIRECT_USER BAR2 mmap is
     * permanently disabled; only KERNEL_ASYNC is permitted.
     */
    return mode_flags == GARNET_SDMA_RING_F_KERNEL_ASYNC;
}

static inline uint32_t garnet_sdma_validate_desc(const struct GarnetSdmaUserRingDesc *d,
                                                 uint32_t active_slots,
                                                 uint32_t nbif_win_start_dw,
                                                 uint32_t nbif_win_size_dw,
                                                 uint64_t bar2_size_bytes) {
    if (!d) return GARNET_SDMA_ERR_BAD_ARG;
    if (d->slot_index >= active_slots || d->slot_index >= GARNET_SDMA_MAX_SLOTS) {
        return GARNET_SDMA_ERR_UNSUPP;
    }
    if (d->session_token == 0ull) return GARNET_SDMA_ERR_NOT_PERM;
    if (!garnet_sdma_vmid_valid_user(d->vmid)) return GARNET_SDMA_ERR_NOT_PRIV;
    if ((d->flags & GARNET_SDMA_RING_F_DIRECT_USER) != 0u) return GARNET_SDMA_ERR_NOT_PERM;
    if (!garnet_sdma_mode_flags_valid(d->flags)) return GARNET_SDMA_ERR_BAD_ARG;
    if (!garnet_sdma_ring_va_valid(d->ring_gpu_va, d->ring_size_bytes)) {
        return GARNET_SDMA_ERR_BAD_ARG;
    }
    if (!garnet_sdma_wb_layout_valid(d->wb_rptr_offset, d->wb_wptr_offset,
                                     d->wb_fence_offset, d->wb_timestamp_offset)) {
        return GARNET_SDMA_ERR_BAD_ARG;
    }
    const struct GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(d->slot_index);
    if (d->sdma_instance != hw.instance || d->sdma_queue != hw.queue ||
        d->doorbell_dword_index != hw.doorbell_dword) {
        return GARNET_SDMA_ERR_BAD_ARG;
    }
    if (!garnet_sdma_doorbell_valid(d->doorbell_dword_index, nbif_win_start_dw,
                                    nbif_win_size_dw, bar2_size_bytes)) {
        return GARNET_SDMA_ERR_NOT_READY;
    }
    const uint64_t expected_off = (uint64_t)d->doorbell_dword_index * 4ull;
    if (d->doorbell_byte_offset != expected_off) return GARNET_SDMA_ERR_BAD_ARG;
    /* Userspace BAR2 mapping offsets must remain zeroed (fail-closed). */
    if (d->doorbell_bar2_page_offset != 0ull || d->doorbell_page_in_offset != 0u) {
        return GARNET_SDMA_ERR_NOT_PERM;
    }
    return GARNET_SDMA_OK;
}

/* ---- WPTR wraparound & ring free-space arithmetic ---- */

/*
 * Computes free dwords in a power-of-2 ring using 64-bit monotonic WPTR/RPTR (in dwords).
 * Fail-closed: returns 0 if ring_dwords is invalid or rptr_dw > wptr_dw (corrupt readback).
 */
static inline uint32_t garnet_sdma_ring_free_dwords(uint64_t wptr_dw, uint64_t rptr_dw,
                                                    uint32_t ring_dwords, uint32_t reserve_dw) {
    if (!garnet_sdma_is_pow2_u32(ring_dwords) || ring_dwords <= reserve_dw) return 0u;
    if (rptr_dw > wptr_dw) return 0u;
    const uint64_t used = wptr_dw - rptr_dw;
    const uint64_t usable = (uint64_t)(ring_dwords - reserve_dw);
    if (used >= usable) return 0u;
    return (uint32_t)(usable - used);
}

static inline bool garnet_sdma_ring_can_fit(uint64_t wptr_dw, uint64_t rptr_dw,
                                            uint32_t ring_dwords, uint32_t need_dw) {
    if (need_dw == 0u) return false;
    return garnet_sdma_ring_free_dwords(wptr_dw, rptr_dw, ring_dwords,
                                        GARNET_SDMA_RING_RESERVE_DW) >= need_dw;
}

/* ---- Pure slot pool state machine ---- */

#define GARNET_SDMA_SLOT_INFLIGHT_CAP    512u

struct GarnetSdmaSlotState {
    bool     leased;
    bool     hw_armed;
    bool     auto_leased;       /* leased by a submit, not by a ring allocation: may move to another session */
    bool     unresolved_fence;
    uint32_t mode_flags;
    uint32_t vmid;
    uint64_t session_token;
    uint64_t ring_gpu_va;
    uint64_t wb_gpu_va;
    uint32_t ring_size_bytes;
    uint64_t wptr_dw;
    uint64_t emitted_seq;
    uint64_t retired_seq;
    uint64_t last_submit_ns;
    uint32_t inflight_head;
    uint32_t inflight_count;
    uint64_t inflight_seqs[GARNET_SDMA_SLOT_INFLIGHT_CAP];
};

struct GarnetSdmaSlotPool {
    uint32_t active_slots;      /* 2 on Navi 44, 4 on Navi 48, 0 if disabled */
    uint32_t nbif_win_start_dw;
    uint32_t nbif_win_size_dw;
    uint64_t bar2_size_bytes;
    bool     quarantined;       /* Sticky GPU-hang or power-quarantine latch */
    bool     s3_quiesced;       /* True during S3 suspend drain window */
    uint64_t next_sdma_seq;     /* Global monotonic SDMA seqno allocator (starts at 1) */
    struct GarnetSdmaSlotState slots[GARNET_SDMA_MAX_SLOTS];
};

static inline void garnet_sdma_pool_init(struct GarnetSdmaSlotPool *pool,
                                         uint32_t gc_version,
                                         uint32_t sdma_instances,
                                         uint32_t nbif_win_start_dw,
                                         uint32_t nbif_win_size_dw,
                                         uint64_t bar2_size_bytes) {
    if (!pool) return;
    pool->active_slots = garnet_sdma_max_user_slots(gc_version, sdma_instances);
    pool->nbif_win_start_dw = nbif_win_start_dw;
    pool->nbif_win_size_dw = nbif_win_size_dw;
    pool->bar2_size_bytes = bar2_size_bytes;
    pool->quarantined = false;
    pool->s3_quiesced = false;
    pool->next_sdma_seq = 1ull;
    for (uint32_t i = 0u; i < GARNET_SDMA_MAX_SLOTS; ++i) {
        pool->slots[i].leased = false;
        pool->slots[i].hw_armed = false;
        pool->slots[i].auto_leased = false;
        pool->slots[i].last_submit_ns = 0ull;
        pool->slots[i].unresolved_fence = false;
        pool->slots[i].mode_flags = 0u;
        pool->slots[i].vmid = 0u;
        pool->slots[i].session_token = 0ull;
        pool->slots[i].ring_gpu_va = 0ull;
        pool->slots[i].wb_gpu_va = 0ull;
        pool->slots[i].ring_size_bytes = 0u;
        pool->slots[i].wptr_dw = 0ull;
        pool->slots[i].emitted_seq = 0ull;
        pool->slots[i].retired_seq = 0ull;
        pool->slots[i].inflight_head = 0u;
        pool->slots[i].inflight_count = 0u;
    }
}

static inline bool garnet_sdma_slot_record_emit(struct GarnetSdmaSlotState *slot, uint64_t seq) {
    if (!slot || seq == 0ull || slot->inflight_count >= GARNET_SDMA_SLOT_INFLIGHT_CAP) return false;
    const uint32_t tail = (slot->inflight_head + slot->inflight_count) % GARNET_SDMA_SLOT_INFLIGHT_CAP;
    slot->inflight_seqs[tail] = seq;
    slot->inflight_count++;
    slot->emitted_seq = seq;
    return true;
}

static inline void garnet_sdma_slot_retire_up_to(struct GarnetSdmaSlotState *slot, uint64_t retired_seq) {
    if (!slot) return;
    if (retired_seq > slot->retired_seq) slot->retired_seq = retired_seq;
    while (slot->inflight_count > 0u && slot->inflight_seqs[slot->inflight_head] <= slot->retired_seq) {
        slot->inflight_head = (slot->inflight_head + 1u) % GARNET_SDMA_SLOT_INFLIGHT_CAP;
        slot->inflight_count--;
    }
}

/*
 * Computes the contiguous global retired seqno across all active slots.
 * Never advances past (min_unretired_seq - 1) of any busy slot so out-of-order
 * completion on Slot 1 never falsely marks an older in-flight DMA on Slot 0 retired.
 */
static inline uint64_t garnet_sdma_pool_contiguous_retired(const struct GarnetSdmaSlotPool *pool,
                                                           uint64_t global_emitted) {
    if (!pool || global_emitted == 0ull) return 0ull;
    bool any_pending = false;
    uint64_t min_pending = UINT64_MAX;
    for (uint32_t i = 0u; i < pool->active_slots && i < GARNET_SDMA_MAX_SLOTS; ++i) {
        const struct GarnetSdmaSlotState *s = &pool->slots[i];
        if (s->inflight_count > 0u) {
            const uint64_t oldest = s->inflight_seqs[s->inflight_head];
            if (!any_pending || oldest < min_pending) {
                min_pending = oldest;
                any_pending = true;
            }
        }
    }
    if (!any_pending) return global_emitted;
    return (min_pending > 0ull) ? (min_pending - 1ull) : 0ull;
}

/* Returns the slot index currently tracking raw_seq in-flight, or GARNET_SDMA_SLOT_ANY if retired/unknown. */
static inline uint32_t garnet_sdma_pool_find_inflight_slot(const struct GarnetSdmaSlotPool *pool,
                                                           uint64_t raw_seq) {
    if (!pool || raw_seq == 0ull) return GARNET_SDMA_SLOT_ANY;
    for (uint32_t i = 0u; i < pool->active_slots && i < GARNET_SDMA_MAX_SLOTS; ++i) {
        const struct GarnetSdmaSlotState *s = &pool->slots[i];
        for (uint32_t k = 0u; k < s->inflight_count; ++k) {
            const uint32_t idx = (s->inflight_head + k) % GARNET_SDMA_SLOT_INFLIGHT_CAP;
            if (s->inflight_seqs[idx] == raw_seq) return i;
        }
    }
    return GARNET_SDMA_SLOT_ANY;
}

/* Returns true if raw_seq is still unretired in any slot's in-flight queue. */
static inline bool garnet_sdma_pool_seq_is_inflight(const struct GarnetSdmaSlotPool *pool,
                                                    uint64_t raw_seq) {
    return garnet_sdma_pool_find_inflight_slot(pool, raw_seq) != GARNET_SDMA_SLOT_ANY;
}

/* A kernel-async slot the session holds, one it could lease, or one that moves to it once idle. */
static inline bool garnet_sdma_pool_has_slot_for(const struct GarnetSdmaSlotPool *pool, uint64_t session_token) {
    for (uint32_t i = 0u; i < pool->active_slots; ++i) {
        const struct GarnetSdmaSlotState *s = &pool->slots[i];
        if (s->leased ? ((s->session_token == session_token &&
                          (s->mode_flags & GARNET_SDMA_RING_F_KERNEL_ASYNC) != 0u) ||
                         (s->auto_leased && s->hw_armed && !s->unresolved_fence))
                      : !s->unresolved_fence) return true;
    }
    return false;
}

/* A submission split into several calls names the slot of its first part: do not move it in between. */
#define GARNET_SDMA_SLOT_IDLE_BEFORE_MOVE_NS 1000000ull

/*
 * Moves the slot that was idle for longest to `session_token`. The kernel owns the ring and every
 * job names its own VMID, so the hardware queue stays as it is. Call after retiring finished jobs.
 */
static inline uint32_t garnet_sdma_pool_take_idle(struct GarnetSdmaSlotPool *pool, uint64_t session_token,
                                                  uint32_t vmid, uint64_t now_ns) {
    uint32_t best = GARNET_SDMA_SLOT_ANY;
    if (!pool || pool->quarantined || pool->s3_quiesced || session_token == 0ull ||
        !garnet_sdma_vmid_valid_user(vmid)) return best;
    for (uint32_t i = 0u; i < pool->active_slots; ++i) {
        const struct GarnetSdmaSlotState *s = &pool->slots[i];
        if (!s->leased || !s->auto_leased || !s->hw_armed || s->unresolved_fence || s->inflight_count != 0u ||
            now_ns < s->last_submit_ns ||
            now_ns - s->last_submit_ns < GARNET_SDMA_SLOT_IDLE_BEFORE_MOVE_NS) continue;
        if (best == GARNET_SDMA_SLOT_ANY || s->last_submit_ns < pool->slots[best].last_submit_ns) best = i;
    }
    if (best != GARNET_SDMA_SLOT_ANY) {
        pool->slots[best].session_token = session_token;
        pool->slots[best].vmid = vmid;
    }
    return best;
}

static inline uint32_t garnet_sdma_pool_lease(struct GarnetSdmaSlotPool *pool,
                                              uint64_t session_token,
                                              uint32_t vmid,
                                              uint32_t ring_size_bytes,
                                              uint64_t ring_gpu_va,
                                              uint64_t wb_gpu_va,
                                              uint32_t mode_flags,
                                              uint32_t preferred_slot,
                                              struct GarnetSdmaUserRingDesc *out_desc) {
    if (!pool || !out_desc) return GARNET_SDMA_ERR_BAD_ARG;
    if (pool->quarantined) return GARNET_SDMA_ERR_ABORTED;
    if (pool->s3_quiesced) return GARNET_SDMA_ERR_NOT_READY;
    if (pool->active_slots == 0u) return GARNET_SDMA_ERR_UNSUPP;
    if (session_token == 0ull) return GARNET_SDMA_ERR_NOT_PERM;
    if (!garnet_sdma_vmid_valid_user(vmid)) return GARNET_SDMA_ERR_NOT_PRIV;
    if ((mode_flags & GARNET_SDMA_RING_F_DIRECT_USER) != 0u) return GARNET_SDMA_ERR_NOT_PERM;
    if (!garnet_sdma_mode_flags_valid(mode_flags)) return GARNET_SDMA_ERR_BAD_ARG;
    if (!garnet_sdma_ring_va_valid(ring_gpu_va, ring_size_bytes)) return GARNET_SDMA_ERR_BAD_ARG;

    uint32_t chosen = GARNET_SDMA_SLOT_ANY;
    if (preferred_slot != GARNET_SDMA_SLOT_ANY) {
        if (preferred_slot >= pool->active_slots) return GARNET_SDMA_ERR_UNSUPP;
        if (pool->slots[preferred_slot].leased || pool->slots[preferred_slot].unresolved_fence) {
            return GARNET_SDMA_ERR_BUSY;
        }
        chosen = preferred_slot;
    } else {
        for (uint32_t i = 0u; i < pool->active_slots; ++i) {
            if (!pool->slots[i].leased && !pool->slots[i].unresolved_fence) {
                chosen = i;
                break;
            }
        }
        if (chosen == GARNET_SDMA_SLOT_ANY) return GARNET_SDMA_ERR_NO_RES;
    }

    const struct GarnetSdmaSlotHw hw = garnet_sdma_slot_hw(chosen);
    if (!garnet_sdma_doorbell_valid(hw.doorbell_dword, pool->nbif_win_start_dw,
                                    pool->nbif_win_size_dw, pool->bar2_size_bytes)) {
        return GARNET_SDMA_ERR_NOT_READY;
    }

    const uint64_t db_byte = (uint64_t)hw.doorbell_dword * 4ull;
    struct GarnetSdmaUserRingDesc desc;
    desc.ring_gpu_va = ring_gpu_va;
    desc.wb_gpu_va = wb_gpu_va;
    desc.ring_size_bytes = ring_size_bytes;
    desc.wb_rptr_offset = GARNET_SDMA_WB_RPTR_OFFSET;
    desc.wb_wptr_offset = GARNET_SDMA_WB_WPTR_OFFSET;
    desc.wb_fence_offset = GARNET_SDMA_WB_FENCE_OFFSET;
    desc.wb_timestamp_offset = GARNET_SDMA_WB_TIMESTAMP_OFFSET;
    desc.doorbell_dword_index = hw.doorbell_dword;
    desc.doorbell_byte_offset = db_byte;
    /* Never export BAR2 doorbell page offsets to userspace (BAR2 Page 0 contains kernel doorbells). */
    desc.doorbell_bar2_page_offset = 0ull;
    desc.doorbell_page_in_offset = 0u;
    desc.sdma_instance = hw.instance;
    desc.sdma_queue = hw.queue;
    desc.slot_index = chosen;
    desc.vmid = vmid;
    desc.flags = mode_flags;
    desc.session_token = session_token;

    const uint32_t vrc = garnet_sdma_validate_desc(&desc, pool->active_slots,
                                                   pool->nbif_win_start_dw,
                                                   pool->nbif_win_size_dw,
                                                   pool->bar2_size_bytes);
    if (vrc != GARNET_SDMA_OK) return vrc;

    pool->slots[chosen].leased = true;
    pool->slots[chosen].hw_armed = false;
    pool->slots[chosen].auto_leased = false;
    pool->slots[chosen].last_submit_ns = 0ull;
    pool->slots[chosen].mode_flags = mode_flags;
    pool->slots[chosen].vmid = vmid;
    pool->slots[chosen].session_token = session_token;
    pool->slots[chosen].ring_gpu_va = ring_gpu_va;
    pool->slots[chosen].wb_gpu_va = wb_gpu_va;
    pool->slots[chosen].ring_size_bytes = ring_size_bytes;
    pool->slots[chosen].wptr_dw = 0ull;
    pool->slots[chosen].inflight_head = 0u;
    pool->slots[chosen].inflight_count = 0u;
    *out_desc = desc;
    return GARNET_SDMA_OK;
}

static inline uint32_t garnet_sdma_pool_check_owner(const struct GarnetSdmaSlotPool *pool,
                                                    uint32_t slot_index,
                                                    uint64_t session_token) {
    if (!pool) return GARNET_SDMA_ERR_BAD_ARG;
    if (pool->quarantined) return GARNET_SDMA_ERR_ABORTED;
    if (pool->s3_quiesced) return GARNET_SDMA_ERR_NOT_READY;
    if (slot_index >= pool->active_slots || slot_index >= GARNET_SDMA_MAX_SLOTS) {
        return GARNET_SDMA_ERR_BAD_ARG;
    }
    if (!pool->slots[slot_index].leased) return GARNET_SDMA_ERR_NOT_FOUND;
    if (session_token == 0ull || pool->slots[slot_index].session_token != session_token) {
        return GARNET_SDMA_ERR_NOT_PERM;
    }
    return GARNET_SDMA_OK;
}

static inline uint32_t garnet_sdma_pool_release(struct GarnetSdmaSlotPool *pool,
                                                uint32_t slot_index,
                                                uint64_t session_token,
                                                bool force_teardown) {
    if (!pool || slot_index >= GARNET_SDMA_MAX_SLOTS) return GARNET_SDMA_ERR_BAD_ARG;
    if (!pool->slots[slot_index].leased) return GARNET_SDMA_ERR_NOT_FOUND;
    if (!force_teardown &&
        (session_token == 0ull || pool->slots[slot_index].session_token != session_token)) {
        return GARNET_SDMA_ERR_NOT_PERM;
    }
    pool->slots[slot_index].leased = false;
    pool->slots[slot_index].hw_armed = false;
    pool->slots[slot_index].auto_leased = false;
    pool->slots[slot_index].mode_flags = 0u;
    pool->slots[slot_index].vmid = 0u;
    pool->slots[slot_index].session_token = 0ull;
    pool->slots[slot_index].ring_gpu_va = 0ull;
    pool->slots[slot_index].wb_gpu_va = 0ull;
    pool->slots[slot_index].ring_size_bytes = 0u;
    pool->slots[slot_index].wptr_dw = 0ull;
    /* A queue that did not drain may still be copying: keep its seqnos in flight. The slot is
     * never leased again, so they end only when the fence arrives. */
    if (!pool->slots[slot_index].unresolved_fence) {
        pool->slots[slot_index].inflight_head = 0u;
        pool->slots[slot_index].inflight_count = 0u;
    }
    return GARNET_SDMA_OK;
}

/* ---- Cross-queue dependency validator, deadlock/cycle detector, and readiness evaluator ---- */

/*
 * Validates cross-queue wait dependencies before admitting an SDMA submission.
 * Rejects:
 *  - num_waits > GARNET_SDMA_MAX_WAIT_DEPS
 *  - invalid tag combinations (multi-bit tags or bit 63 set)
 *  - RDNA4N_SEQ_LAST sentinel inside dependency list
 *  - self-wait / cycle on an unemitted SDMA seqno (wait_raw >= next_sdma_seqno)
 *  - wait on a future unemitted seqno on any ring (deadlock prevention)
 */
static inline uint32_t garnet_sdma_validate_deps(const struct GarnetSdmaCrossQueueDeps *deps,
                                                 uint64_t next_sdma_seqno,
                                                 const uint64_t emitted_by_ring[GARNET_RING_KIND_COUNT]) {
    if (!deps) return GARNET_SDMA_ERR_BAD_ARG;
    if (deps->reserved != 0u || deps->num_waits > GARNET_SDMA_MAX_WAIT_DEPS) {
        return GARNET_SDMA_ERR_BAD_ARG;
    }
    for (uint32_t i = 0u; i < deps->num_waits; ++i) {
        const uint64_t seq = deps->wait_seqnos[i];
        if (seq == 0ull) continue;
        if (seq == GARNET_SEQ_LAST_SENTINEL) return GARNET_SDMA_ERR_BAD_ARG;
        const uint32_t kind = garnet_seq_ring_kind(seq);
        if (kind == GARNET_RING_KIND_INVALID) return GARNET_SDMA_ERR_BAD_ARG;
        const uint64_t raw = garnet_seq_raw(seq);
        if (raw == 0ull) continue;
        /* Cycle / self-wait check on SDMA ring. */
        if (kind == GARNET_RING_KIND_SDMA && raw >= next_sdma_seqno) {
            return GARNET_SDMA_ERR_BAD_ARG;
        }
        /* Reject waiting on an unemitted future seqno on any ring. */
        if (emitted_by_ring && raw > emitted_by_ring[kind]) {
            return GARNET_SDMA_ERR_BAD_ARG;
        }
    }
    return GARNET_SDMA_OK;
}

/*
 * Evaluates which cross-queue dependencies are already retired vs still pending.
 * Returns true if ALL dependencies are already retired (no GPU wait needed).
 * Sets bit i in *out_pending_mask for each wait_seqnos[i] still in flight.
 */
static inline bool garnet_sdma_eval_deps_ready(const struct GarnetSdmaCrossQueueDeps *deps,
                                               const uint64_t retired_by_ring[GARNET_RING_KIND_COUNT],
                                               uint32_t *out_pending_mask) {
    uint32_t pending = 0u;
    if (deps && retired_by_ring) {
        const uint32_t n = (deps->num_waits <= GARNET_SDMA_MAX_WAIT_DEPS)
                               ? deps->num_waits
                               : GARNET_SDMA_MAX_WAIT_DEPS;
        for (uint32_t i = 0u; i < n; ++i) {
            const uint64_t seq = deps->wait_seqnos[i];
            if (seq == 0ull) continue;
            const uint32_t kind = garnet_seq_ring_kind(seq);
            if (kind >= GARNET_RING_KIND_COUNT) {
                pending |= (1u << i);
                continue;
            }
            const uint64_t raw = garnet_seq_raw(seq);
            if (raw > retired_by_ring[kind]) {
                pending |= (1u << i);
            }
        }
    }
    if (out_pending_mask) *out_pending_mask = pending;
    return pending == 0u;
}

/* ---- Pure SDMA v7.0 packet encoders (AMD MIT sdma_v6_0_0_pkt_open.h / sdma_v7_0.c) ---- */

#define GARNET_SDMA_PKT_NOP_DW          1u
#define GARNET_SDMA_PKT_WRITE_DW        6u
#define GARNET_SDMA_PKT_TRAP_DW         2u
#define GARNET_SDMA_PKT_FENCE_DW        4u
#define GARNET_SDMA_PKT_GCR_REQ_DW      5u
#define GARNET_SDMA_PKT_INDIRECT_DW     6u
#define GARNET_SDMA_PKT_POLL_REGMEM_DW  6u

#define GARNET_SDMA_OP_NOP              0u
#define GARNET_SDMA_OP_WRITE            2u
#define GARNET_SDMA_OP_INDIRECT         4u
#define GARNET_SDMA_OP_FENCE            5u
#define GARNET_SDMA_OP_TRAP             6u
#define GARNET_SDMA_OP_POLL_REGMEM      8u
#define GARNET_SDMA_OP_TIMESTAMP        13u
#define GARNET_SDMA_OP_GCR_REQ          17u

#define GARNET_SDMA_POLL_FUNC_GE        5u
#define GARNET_SDMA_POLL_MEM_BIT        (1u << 31)
#define GARNET_SDMA_WRITE_SUBOP_LINEAR  0u
#define GARNET_SDMA_WRITE_CACHE_POLICY_UC 0x7u

static inline uint32_t garnet_sdma_pkt_poll_regmem(uint32_t out[GARNET_SDMA_PKT_POLL_REGMEM_DW],
                                                   uint64_t fence_gpu_addr,
                                                   uint32_t ref_val,
                                                   uint32_t mask,
                                                   uint32_t poll_interval,
                                                   uint32_t retry_count) {
    out[0] = GARNET_SDMA_OP_POLL_REGMEM |
             ((GARNET_SDMA_POLL_FUNC_GE & 0x7u) << 28) |
             GARNET_SDMA_POLL_MEM_BIT;
    out[1] = (uint32_t)(fence_gpu_addr & 0xFFFFFFFFull);
    out[2] = (uint32_t)(fence_gpu_addr >> 32);
    out[3] = ref_val;
    out[4] = mask;
    out[5] = (poll_interval & 0xFFFFu) | ((retry_count & 0xFFFu) << 16);
    return GARNET_SDMA_PKT_POLL_REGMEM_DW;
}

static inline uint32_t garnet_sdma_pkt_gcr_req_vmid(uint32_t out[GARNET_SDMA_PKT_GCR_REQ_DW],
                                                    uint32_t vmid) {
    /* GFX12 SEQ_FORWARD | GL2_WB | GL2_INV | GLV_INV | GLK_INV | GLI_INV(1) = 0x0001C181 */
    out[0] = GARNET_SDMA_OP_GCR_REQ;
    out[1] = 0u;
    out[2] = 0xC1810000u;
    out[3] = 0x00000001u;
    out[4] = (vmid & 0xFu) << 24;
    return GARNET_SDMA_PKT_GCR_REQ_DW;
}

/* Number of NOP dwords before a 6-DW SDMA_OP_INDIRECT so its tail lands on an 8-DW boundary. */
static inline uint32_t garnet_sdma_ib_align_nops(uint64_t cur_wptr_dw) {
    return (uint32_t)((2u - (uint32_t)cur_wptr_dw) & 7u);
}

static inline uint32_t garnet_sdma_pkt_indirect(uint32_t out[GARNET_SDMA_PKT_INDIRECT_DW],
                                                uint64_t ib_gpu_va,
                                                uint32_t ib_dwords,
                                                uint32_t vmid) {
    out[0] = GARNET_SDMA_OP_INDIRECT | ((vmid & 0xFu) << 16);
    out[1] = (uint32_t)(ib_gpu_va & 0xFFFFFFE0ull);
    out[2] = (uint32_t)(ib_gpu_va >> 32);
    out[3] = ib_dwords; /* SDMA v6/v7 exact IB dword count (matches sdma_v7_0_ring_emit_ib). */
    out[4] = 0u;        /* CSA address lo */
    out[5] = 0u;        /* CSA address hi */
    return GARNET_SDMA_PKT_INDIRECT_DW;
}

/* SDMA 7.0 linear WRITE: DW3 encodes (count_dw - 1) plus the 3-bit cache policy. */
static inline uint32_t garnet_sdma_pkt_write_linear_u64(uint32_t out[GARNET_SDMA_PKT_WRITE_DW],
                                                        uint64_t dst_gpu_addr,
                                                        uint64_t value) {
    if (!out || (dst_gpu_addr & 3ull) != 0ull) return 0u;
    out[0] = GARNET_SDMA_OP_WRITE | (GARNET_SDMA_WRITE_SUBOP_LINEAR << 8);
    out[1] = (uint32_t)(dst_gpu_addr & 0xFFFFFFFFull);
    out[2] = (uint32_t)(dst_gpu_addr >> 32);
    out[3] = 1u | (GARNET_SDMA_WRITE_CACHE_POLICY_UC << 26);
    out[4] = (uint32_t)(value & 0xFFFFFFFFull);
    out[5] = (uint32_t)(value >> 32);
    return GARNET_SDMA_PKT_WRITE_DW;
}

/* Kmalloc-free container shared with the SDMA manager's selector-54 handoff. */
enum {
    GARNET_SDMA_TIMELINE_MAX_OPS = 8u,
};

struct GarnetSdmaTimelineOp {
    uint64_t wb_gpu_addr;
    uint64_t value;
};

struct GarnetSdmaTimelineBatch {
    bool active;
    uint32_t num_waits;
    uint32_t num_signals;
    struct GarnetSdmaTimelineOp waits[GARNET_SDMA_TIMELINE_MAX_OPS];
    struct GarnetSdmaTimelineOp signals[GARNET_SDMA_TIMELINE_MAX_OPS];
};

static inline bool garnet_sdma_timeline_batch_addrs_valid(const struct GarnetSdmaTimelineBatch *b) {
    if (!b || !b->active || b->num_waits > GARNET_SDMA_TIMELINE_MAX_OPS ||
        b->num_signals > GARNET_SDMA_TIMELINE_MAX_OPS) {
        return false;
    }
    for (uint32_t i = 0u; i < b->num_waits; ++i) {
        if (b->waits[i].wb_gpu_addr == 0ull || (b->waits[i].wb_gpu_addr & 7ull) != 0ull) return false;
    }
    for (uint32_t i = 0u; i < b->num_signals; ++i) {
        if (b->signals[i].wb_gpu_addr == 0ull || (b->signals[i].wb_gpu_addr & 7ull) != 0ull) return false;
    }
    return true;
}

static inline uint32_t garnet_sdma_pkt_fence(uint32_t out[GARNET_SDMA_PKT_FENCE_DW],
                                             uint64_t fence_gpu_addr,
                                             uint32_t value) {
    out[0] = GARNET_SDMA_OP_FENCE | (3u << 16); /* MTYPE=3 (UC) */
    out[1] = (uint32_t)(fence_gpu_addr & 0xFFFFFFFFull);
    out[2] = (uint32_t)(fence_gpu_addr >> 32);
    out[3] = value;
    return GARNET_SDMA_PKT_FENCE_DW;
}

static inline uint32_t garnet_sdma_pkt_trap(uint32_t out[GARNET_SDMA_PKT_TRAP_DW],
                                            uint32_t ctx_id) {
    out[0] = GARNET_SDMA_OP_TRAP;
    out[1] = ctx_id & 0x0FFFFFFFu;
    return GARNET_SDMA_PKT_TRAP_DW;
}

static inline uint32_t garnet_sdma_log2_u32(uint32_t x) {
    uint32_t r = 0u;
    while (r < 31u && (1u << r) < x) ++r;
    return r;
}

/* Pure encoder for SDMAx_QUEUEy_RB_CNTL (enforces RB_PRIV=0 and RB_VMID=vmid for user queues). */
static inline uint32_t garnet_sdma_encode_rb_cntl(uint32_t ring_dwords,
                                                  uint32_t vmid,
                                                  bool user_unpriv,
                                                  bool rptr_wb_enable,
                                                  bool mcu_wptr_poll_enable,
                                                  bool rb_enable) {
    uint32_t v = 0u;
    const uint32_t rb_size = garnet_sdma_log2_u32(ring_dwords) & 0x1Fu;
    v |= (rb_enable ? 1u : 0u);
    v |= (rb_size << 1);
    v |= (mcu_wptr_poll_enable ? (1u << 11) : 0u);
    v |= (rptr_wb_enable ? (1u << 12) : 0u);
    v |= (user_unpriv ? 0u : (1u << 23));
    v |= ((vmid & 0xFu) << 24);
    return v;
}

#ifdef __cplusplus
}

namespace amdgpu {
namespace sdma_user {

// Installs the calling thread's selector-54 SDMA timeline batch for the next
// SdmaUserRingManager::submitAsyncIb() call on the same thread.
void sdma_timeline_set_thread_batch(const GarnetSdmaTimelineBatch &batch);
void sdma_timeline_clear_thread_batch();

} // namespace sdma_user
} // namespace amdgpu
#endif

#endif /* GARNET_SDMA_USER_RING_PURE_H */
