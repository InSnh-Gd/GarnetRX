/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Pure 64-bit monotonic timeline syncobj slab, bounded-DAG GPU wait vs
 * per-session software dependency queue classifier (HoL DoS prevention),
 * GFX12 PM4 WAIT_REG_MEM64 / RELEASE_MEM builders, and Mach async waiter
 * coalescing / tombstone state machine.
 */
#ifndef GARNET_TIMELINE_SYNCOBJ_PURE_H
#define GARNET_TIMELINE_SYNCOBJ_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../GarnetNativeABI.h"

#ifdef __cplusplus
extern "C" {
#define GARNET_TL_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GARNET_TL_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

/* ---- Slab & queue limits ---- */
#define GARNET_TIMELINE_MAX_GLOBAL          256u
#define GARNET_TIMELINE_MAX_PER_SESSION     64u
#define GARNET_TIMELINE_MAX_WAITERS         256u
#define GARNET_TIMELINE_MAX_WAITERS_SESSION 32u
#define GARNET_TIMELINE_SWQ_MAX_GLOBAL      128u
#define GARNET_TIMELINE_SWQ_MAX_SESSION     32u
#define GARNET_TIMELINE_MAX_GPU_DAG_DEPTH   8u
#define GARNET_TIMELINE_DEFAULT_TIMEOUT_NS  5000000000ull  /* 5 s */
#define GARNET_TIMELINE_MAX_TIMEOUT_NS      10000000000ull /* 10 s */
#define GARNET_TIMELINE_WB_PAGE_BYTES       4096u
#define GARNET_TIMELINE_WB_SLOT_STRIDE      8u             /* 256 * 8 B = 2048 B < 4096 B */
#define GARNET_TIMELINE_SLOT_NONE           0xFFFFFFFFu

/* Canonical IOReturn codes matching IOKit/IOReturn.h. */
enum {
    GARNET_TIMELINE_OK            = 0u,
    GARNET_TIMELINE_ERR_NO_MEMORY = 0xe00002bdu,
    GARNET_TIMELINE_ERR_NO_RES    = 0xe00002beu,
    GARNET_TIMELINE_ERR_BAD_ARG   = 0xe00002c2u,
    GARNET_TIMELINE_ERR_UNSUPP    = 0xe00002c7u,
    GARNET_TIMELINE_ERR_BUSY      = 0xe00002d5u,
    GARNET_TIMELINE_ERR_TIMEOUT   = 0xe00002d6u,
    GARNET_TIMELINE_ERR_NOT_READY = 0xe00002d8u,
    GARNET_TIMELINE_ERR_NOT_PERM  = 0xe00002e2u,
    GARNET_TIMELINE_ERR_ABORTED   = 0xe00002ebu,
    GARNET_TIMELINE_ERR_NOT_FOUND = 0xe00002f0u,
};

/* Wait dependency routing decision (HoL DoS prevention). */
enum GarnetTimelineWaitRoute {
    GARNET_TL_WAIT_SATISFIED   = 0u, /* Already reached: emit nothing */
    GARNET_TL_WAIT_GPU_BOUNDED = 1u, /* In-flight GPU signal within DAG bound: emit WAIT_REG_MEM64 */
    GARNET_TL_WAIT_DEFER_SW    = 2u, /* CPU-signaled or future value: hold in SW dependency queue */
    GARNET_TL_WAIT_ABORTED     = 3u, /* Poisoned timeline: fail closed */
};

/* Async waiter lifecycle state. */
enum GarnetTimelineWaiterState {
    GARNET_TL_WAITER_FREE       = 0u,
    GARNET_TL_WAITER_ARMED      = 1u,
    GARNET_TL_WAITER_DELIVERING = 2u,
    GARNET_TL_WAITER_TOMBSTONE  = 3u,
};

/* ---- Pure PM4 packet builders (GFX12 KGQ / KCQ) ---- */
#define GARNET_PM4_WAIT_REG_MEM64_DW 9u
#define GARNET_PM4_RELEASE_MEM64_DW  8u

/*
 * Builds a 9-dword PACKET3_WAIT_REG_MEM64 (opcode 0x93, ME engine, memory space,
 * GE_EQUAL = 5) for an already-submitted bounded-DAG GPU timeline WB slot.
 */
static inline uint32_t garnet_pm4_wait_reg_mem64(uint32_t out[GARNET_PM4_WAIT_REG_MEM64_DW],
                                                 uint64_t wb_gpu_addr,
                                                 uint64_t target_value) {
    if (!out || wb_gpu_addr == 0ull || (wb_gpu_addr & 7ull) != 0ull) return 0u;
    /* Type 3 (3<<30), count-1 = 7 (7<<16), opcode = 0x93 (0x93<<8). */
    out[0] = (3u << 30) | (7u << 16) | (0x93u << 8);
    /* MEM_SPACE=1 (bit 4) | FUNCTION=5 GE_EQUAL (bits 2:0) | ENGINE=0 ME (bit 8). */
    out[1] = (1u << 4) | 5u;
    out[2] = (uint32_t)(wb_gpu_addr & 0xFFFFFFF8ull);
    out[3] = (uint32_t)(wb_gpu_addr >> 32);
    out[4] = (uint32_t)(target_value & 0xFFFFFFFFull);
    out[5] = (uint32_t)(target_value >> 32);
    out[6] = 0xFFFFFFFFu;
    out[7] = 0xFFFFFFFFu;
    out[8] = 0x0000000Au; /* poll interval */
    return GARNET_PM4_WAIT_REG_MEM64_DW;
}

/*
 * Builds an 8-dword PACKET3_RELEASE_MEM (opcode 0x49, 64-bit write, GL2 WB+seq,
 * cache flush+inv TS) updating a timeline WB slot and optionally raising EOP IRQ.
 * Matches Linux gfx_v12_0_ring_emit_fence (writeback only; cache invalidations
 * belong exclusively in ACQUIRE_MEM before IB execution so asynchronous EOP
 * retirement never invalidates live sibling-ring caches).
 */
static inline uint32_t garnet_pm4_release_mem64(uint32_t out[GARNET_PM4_RELEASE_MEM64_DW],
                                                uint64_t wb_gpu_addr,
                                                uint64_t signal_value,
                                                bool interrupt) {
    if (!out || wb_gpu_addr == 0ull || (wb_gpu_addr & 7ull) != 0ull) return 0u;
    out[0] = (3u << 30) | (6u << 16) | (0x49u << 8);
    /* CACHE_FLUSH_AND_INV_TS(0x14) | EVENT_INDEX(5) | GCR_GL2_WB(1<<21) |
     * GCR_SEQ(1<<22) | CACHE_POLICY_BYPASS(3<<25). */
    out[1] = 0x14u | (5u << 8) | (1u << 21) | (1u << 22) | (3u << 25);
    /* DATA_SEL=2 (64-bit) | INT_SEL=(2 if interrupt else 0). */
    out[2] = (2u << 29) | ((interrupt ? 2u : 0u) << 24);
    out[3] = (uint32_t)(wb_gpu_addr & 0xFFFFFFF8ull);
    out[4] = (uint32_t)(wb_gpu_addr >> 32);
    out[5] = (uint32_t)(signal_value & 0xFFFFFFFFull);
    out[6] = (uint32_t)(signal_value >> 32);
    out[7] = 0u;
    return GARNET_PM4_RELEASE_MEM64_DW;
}

/*
 * Builds a GFX12-clean ACQUIRE_MEM full-range cache sync (matching Mesa ac_barrier.c /
 * ac_shadowed_regs.c for GFX12: GLI_INV | GLK_INV | GLV_INV | GL2_INV | GL2_WB | SEQ_FORWARD
 * = 0x0001C181, omitting deprecated GFX10/11 GL1_INV and GLM_WB/GLM_INV bits).
 * On KGQ (is_compute=false), appends PACKET3_PFP_SYNC_ME (2 dwords) so PFP waits for ME's
 * WAIT_REG_MEM64 and ACQUIRE_MEM to finish before fetching/executing subsequent IBs.
 */
#define GARNET_PM4_ACQUIRE_SYNC_COMPUTE_DW 8u
#define GARNET_PM4_ACQUIRE_SYNC_GFX_DW     10u
#define GARNET_PM4_GFX12_GCR_CNTL          0x0001C181u

static inline uint32_t garnet_pm4_acquire_mem_sync(uint32_t *out, uint32_t cap, bool is_compute) {
    const uint32_t need = is_compute ? GARNET_PM4_ACQUIRE_SYNC_COMPUTE_DW : GARNET_PM4_ACQUIRE_SYNC_GFX_DW;
    if (!out || cap < need) return 0u;
    out[0] = 0xC0065800u; /* PACKET3(PACKET3_ACQUIRE_MEM, 6) */
    out[1] = 0u;          /* ENGINE_SEL = ME (0) */
    out[2] = 0xFFFFFFFFu; /* COHER_SIZE */
    out[3] = is_compute ? 0x000000FFu : 0x00FFFFFFu; /* COHER_SIZE_HI (MEC [7:0], ME [23:0]) */
    out[4] = 0u;          /* COHER_BASE_LO */
    out[5] = 0u;          /* COHER_BASE_HI */
    out[6] = 10u;         /* POLL_INTERVAL */
    out[7] = GARNET_PM4_GFX12_GCR_CNTL; /* SEQ_FORWARD|GL2_WB|GL2_INV|GLV_INV|GLK_INV|GLI_INV */
    if (!is_compute) {
        out[8] = 0xC0004200u; /* PACKET3(PACKET3_PFP_SYNC_ME, 0) */
        out[9] = 0u;
    }
    return need;
}

#define GARNET_PM4_CS_PARTIAL_FLUSH_DW 2u

static inline uint32_t garnet_pm4_cs_partial_flush(uint32_t out[GARNET_PM4_CS_PARTIAL_FLUSH_DW]) {
    if (!out) return 0u;
    out[0] = (3u << 30) | (0u << 16) | (0x46u << 8); /* 0xC0004600: PACKET3(EVENT_WRITE, 0) */
    out[1] = 7u | (4u << 8);                         /* 0x00000407: CS_PARTIAL_FLUSH | EVENT_INDEX=4 */
    return GARNET_PM4_CS_PARTIAL_FLUSH_DW;
}

/*
 * Back-to-back KCQ submits from the same session and non-zero VMID with no external
 * timeline waits and no prior timeline signals drain compute waves on-chip via
 * EVENT_WRITE(CS_PARTIAL_FLUSH) before GFX12 ACQUIRE_MEM, avoiding PCIe fence-poll stalls.
 * Cross-session, cross-VMID, wait/signal-bearing, and post-recovery submits keep full
 * WAIT_REG_MEM64(seqAddr, prevEmitted) EOP isolation.
 */
static inline bool garnet_kcq_can_use_onchip_pipe_sync(uint64_t prev_emitted,
                                                       uint64_t retired,
                                                       uint32_t prev_session_id,
                                                       uint32_t cur_session_id,
                                                       uint32_t prev_vmid,
                                                       uint32_t cur_vmid,
                                                       uint32_t n_waits,
                                                       uint32_t prev_n_sigs) {
    return prev_emitted > retired &&
           n_waits == 0u &&
           prev_n_sigs == 0u &&
           prev_session_id != 0u &&
           prev_vmid != 0u &&
           prev_session_id == cur_session_id &&
           prev_vmid == cur_vmid;
}

static inline uint32_t garnet_kcq_emit_pipeline_sync(uint32_t *out,
                                                     uint32_t cap,
                                                     uint64_t seq_addr,
                                                     uint64_t prev_emitted,
                                                     uint64_t retired,
                                                     uint32_t prev_session_id,
                                                     uint32_t cur_session_id,
                                                     uint32_t prev_vmid,
                                                     uint32_t cur_vmid,
                                                     uint32_t n_waits,
                                                     uint32_t prev_n_sigs) {
    if (prev_emitted <= retired) return 0u;
    if (garnet_kcq_can_use_onchip_pipe_sync(prev_emitted, retired,
                                            prev_session_id, cur_session_id,
                                            prev_vmid, cur_vmid,
                                            n_waits, prev_n_sigs)) {
        if (!out || cap < GARNET_PM4_CS_PARTIAL_FLUSH_DW) return 0u;
        return garnet_pm4_cs_partial_flush(out);
    }
    if (!out || cap < GARNET_PM4_WAIT_REG_MEM64_DW) return 0u;
    return garnet_pm4_wait_reg_mem64(out, seq_addr, prev_emitted);
}

/*
 * KGQ pipeline sync before ACQUIRE_MEM(GL2_WB|GL2_INV|GLV_INV|GLK_INV|GLI_INV):
 * prior KGQ submissions end with an asynchronous EOP RELEASE_MEM64, so ME must
 * wait for prev_emitted to retire whenever prev_emitted > retired before running
 * ACQUIRE_MEM or launching the next submission's IB (preventing cross-VMID or
 * back-to-back cache invalidations over in-flight CB/DB/PS/CS waves).
 */
static inline uint32_t garnet_kgq_emit_pipeline_sync(uint32_t *out,
                                                     uint32_t cap,
                                                     uint64_t seq_addr,
                                                     uint64_t prev_emitted,
                                                     uint64_t retired) {
    if (prev_emitted <= retired) return 0u;
    if (!out || cap < GARNET_PM4_WAIT_REG_MEM64_DW) return 0u;
    return garnet_pm4_wait_reg_mem64(out, seq_addr, prev_emitted);
}

/*
 * Kernel KGQ 1-IB submission packet (e.g. GFX clear PT zero-fill):
 * CONTEXT_CONTROL(3) + optional WAIT_REG_MEM64(9) + ACQUIRE_MEM_GFX(10) +
 * INDIRECT_BUFFER(4) + RELEASE_MEM64(8) = 25..34 dwords.
 */
#define GARNET_KGQ_KERNEL_SUBMIT_MAX_DW 34u

static inline uint32_t garnet_kgq_build_kernel_submit(uint32_t *out,
                                                      uint32_t cap,
                                                      uint64_t ib_va,
                                                      uint32_t ib_bytes,
                                                      uint32_t vmid,
                                                      uint64_t seq_addr,
                                                      uint64_t prev_emitted,
                                                      uint64_t retired,
                                                      uint64_t next_seq) {
    if (!out || ib_bytes == 0u || (ib_bytes & 3u) != 0u || (ib_bytes >> 2) > 0xFFFFFu) return 0u;
    if (vmid == 0u || vmid > 15u || seq_addr == 0ull || (seq_addr & 7ull) != 0ull) return 0u;
    const uint32_t need = 3u +
                          ((prev_emitted > retired) ? GARNET_PM4_WAIT_REG_MEM64_DW : 0u) +
                          GARNET_PM4_ACQUIRE_SYNC_GFX_DW + 4u + GARNET_PM4_RELEASE_MEM64_DW;
    if (cap < need) return 0u;
    uint32_t k = 0u;
    out[k++] = (3u << 30) | (1u << 16) | (0x28u << 8); /* PACKET3(CONTEXT_CONTROL, 1) */
    out[k++] = 0x80000000u;
    out[k++] = 0u;
    if (prev_emitted > retired) {
        const uint32_t pn = garnet_kgq_emit_pipeline_sync(out + k, cap - k, seq_addr, prev_emitted, retired);
        if (pn == 0u) return 0u;
        k += pn;
    }
    const uint32_t an = garnet_pm4_acquire_mem_sync(out + k, cap - k, false);
    if (an == 0u) return 0u;
    k += an;
    out[k++] = (3u << 30) | (2u << 16) | (0x3Fu << 8); /* PACKET3(INDIRECT_BUFFER, 2) */
    out[k++] = (uint32_t)(ib_va & 0xFFFFFFFFull);
    out[k++] = (uint32_t)(ib_va >> 32);
    out[k++] = (ib_bytes >> 2) | (vmid << 24);
    const uint32_t rn = garnet_pm4_release_mem64(out + k, seq_addr, next_seq, false);
    if (rn == 0u) return 0u;
    k += rn;
    return k;
}

/* ---- Pure timeline syncobj slab ---- */

struct GarnetTimelineObj {
    bool     occupied;
    bool     shared;
    bool     poisoned;
    bool     retiring;       /* Destroyed while GPU RELEASE_MEM or dispatch is still in flight */
    bool     owner_closed;   /* Owner session released its handle while foreign consumers remain */
    bool     producer_bound; /* Exported via resolveFenceToken (PUBLISH_WRITE): only owner signals */
    uint32_t obj_id;
    uint32_t refcnt;
    uint32_t dispatch_pins;
    uint32_t owner_uid;
    uint32_t dag_depth;
    uint64_t owner_session;
    uint64_t signaled_value;
    uint64_t pending_gpu_value;
    uint64_t pending_gpu_seqno;
    uint32_t pending_ring_kind; /* 0 = GFX (KGQ), 1 = Compute (KCQ) */
    uint32_t inflight_rings;    /* Bit per ring kind that signalled since the object was last idle */
    uint64_t export_token;
};

struct GarnetTimelineHandleEnt {
    bool     occupied;
    uint32_t local_handle;
    uint32_t obj_idx;
    uint32_t obj_id;
    uint32_t handle_refcnt; /* Same-session re-import refcount (prevents premature destroy) */
    uint64_t session_token;
};

struct GarnetTimelineSlab {
    uint32_t next_obj_id;
    uint32_t next_handle;
    uint64_t token_nonce;
    uint32_t active_objs;
    struct GarnetTimelineObj       objs[GARNET_TIMELINE_MAX_GLOBAL];
    struct GarnetTimelineHandleEnt handles[GARNET_TIMELINE_MAX_GLOBAL * 2u];
};

static inline uint64_t garnet_timeline_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x ? x : 1ull;
}

static inline uint64_t garnet_timeline_seq_raw(uint64_t seq) {
    return seq & ~(RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA);
}

static inline void garnet_timeline_slab_init(struct GarnetTimelineSlab *s, uint64_t seed) {
    if (!s) return;
    s->next_obj_id = 1u;
    s->next_handle = 1u;
    s->token_nonce = seed ? seed : 0x54494D454C494E45ull;
    s->active_objs = 0u;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
        s->objs[i].occupied          = false;
        s->objs[i].shared            = false;
        s->objs[i].poisoned          = false;
        s->objs[i].retiring          = false;
        s->objs[i].owner_closed      = false;
        s->objs[i].producer_bound    = false;
        s->objs[i].obj_id            = 0u;
        s->objs[i].refcnt            = 0u;
        s->objs[i].dispatch_pins     = 0u;
        s->objs[i].owner_uid         = 0u;
        s->objs[i].dag_depth         = 0u;
        s->objs[i].inflight_rings    = 0u;
        s->objs[i].owner_session     = 0ull;
        s->objs[i].signaled_value    = 0ull;
        s->objs[i].pending_gpu_value = 0ull;
        s->objs[i].pending_gpu_seqno = 0ull;
        s->objs[i].pending_ring_kind = 0u;
        s->objs[i].export_token      = 0ull;
    }
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        s->handles[i].occupied      = false;
        s->handles[i].local_handle  = 0u;
        s->handles[i].obj_idx       = GARNET_TIMELINE_SLOT_NONE;
        s->handles[i].obj_id        = 0u;
        s->handles[i].handle_refcnt = 0u;
        s->handles[i].session_token = 0ull;
    }
}

static inline uint32_t garnet_timeline_session_handle_count(const struct GarnetTimelineSlab *s,
                                                            uint64_t session_token) {
    if (!s || session_token == 0ull) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        if (s->handles[i].occupied && s->handles[i].session_token == session_token) ++n;
    }
    return n;
}

static inline uint32_t garnet_timeline_find_handle(const struct GarnetTimelineSlab *s,
                                                   uint64_t session_token,
                                                   uint32_t local_handle) {
    if (!s || session_token == 0ull || local_handle == 0u) return GARNET_TIMELINE_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        const struct GarnetTimelineHandleEnt *h = &s->handles[i];
        if (h->occupied && h->session_token == session_token && h->local_handle == local_handle) {
            if (h->obj_idx < GARNET_TIMELINE_MAX_GLOBAL &&
                s->objs[h->obj_idx].occupied &&
                s->objs[h->obj_idx].obj_id == h->obj_id) {
                return i;
            }
            return GARNET_TIMELINE_SLOT_NONE;
        }
    }
    return GARNET_TIMELINE_SLOT_NONE;
}

static inline uint32_t garnet_timeline_alloc_handle_slot(struct GarnetTimelineSlab *s,
                                                         uint64_t session_token,
                                                         uint32_t obj_idx,
                                                         uint32_t *out_handle) {
    if (!s || !out_handle || session_token == 0ull || obj_idx >= GARNET_TIMELINE_MAX_GLOBAL) {
        return GARNET_TIMELINE_ERR_BAD_ARG;
    }
    if (garnet_timeline_session_handle_count(s, session_token) >= GARNET_TIMELINE_MAX_PER_SESSION) {
        return GARNET_TIMELINE_ERR_NO_RES;
    }
    uint32_t free_h = GARNET_TIMELINE_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        if (!s->handles[i].occupied) {
            free_h = i;
            break;
        }
    }
    if (free_h == GARNET_TIMELINE_SLOT_NONE) return GARNET_TIMELINE_ERR_NO_RES;

    uint32_t lh = s->next_handle++;
    if (lh == 0u) lh = s->next_handle++;
    s->handles[free_h].occupied      = true;
    s->handles[free_h].local_handle  = lh;
    s->handles[free_h].obj_idx       = obj_idx;
    s->handles[free_h].obj_id        = s->objs[obj_idx].obj_id;
    s->handles[free_h].handle_refcnt = 1u;
    s->handles[free_h].session_token = session_token;
    s->objs[obj_idx].refcnt++;
    *out_handle = lh;
    return GARNET_TIMELINE_OK;
}

static inline uint32_t garnet_timeline_create(struct GarnetTimelineSlab *s,
                                              uint64_t session_token,
                                              uint32_t owner_uid,
                                              uint64_t initial_value,
                                              uint32_t flags,
                                              uint32_t *out_handle,
                                              uint32_t *out_obj_idx) {
    if (!s || !out_handle || session_token == 0ull) return GARNET_TIMELINE_ERR_BAD_ARG;
    if ((flags & ~RDNA4N_TIMELINE_CREATE_F_SHARED) != 0u) return GARNET_TIMELINE_ERR_BAD_ARG;

    uint32_t obj_idx = GARNET_TIMELINE_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
        if (!s->objs[i].occupied) {
            obj_idx = i;
            break;
        }
    }
    if (obj_idx == GARNET_TIMELINE_SLOT_NONE) return GARNET_TIMELINE_ERR_NO_RES;

    uint32_t oid = s->next_obj_id++;
    if (oid == 0u) oid = s->next_obj_id++;

    struct GarnetTimelineObj *o = &s->objs[obj_idx];
    o->occupied          = true;
    o->shared            = (flags & RDNA4N_TIMELINE_CREATE_F_SHARED) != 0u;
    o->poisoned          = false;
    o->retiring          = false;
    o->owner_closed      = false;
    o->producer_bound    = false;
    o->obj_id            = oid;
    o->refcnt            = 0u;
    o->dispatch_pins     = 0u;
    o->owner_uid         = owner_uid;
    o->dag_depth         = 0u;
    o->inflight_rings    = 0u;
    o->owner_session     = session_token;
    o->signaled_value    = initial_value;
    o->pending_gpu_value = initial_value;
    o->pending_gpu_seqno = 0ull;
    o->export_token      = 0ull;

    const uint32_t hrc = garnet_timeline_alloc_handle_slot(s, session_token, obj_idx, out_handle);
    if (hrc != GARNET_TIMELINE_OK) {
        o->occupied = false;
        o->obj_id   = 0u;
        return hrc;
    }
    s->active_objs++;
    if (out_obj_idx) *out_obj_idx = obj_idx;
    return GARNET_TIMELINE_OK;
}

static inline void garnet_timeline_clear_obj(struct GarnetTimelineSlab *s, uint32_t obj_idx) {
    struct GarnetTimelineObj *o = &s->objs[obj_idx];
    if (!o->occupied) return;
    o->occupied          = false;
    o->shared            = false;
    o->poisoned          = false;
    o->retiring          = false;
    o->owner_closed      = false;
    o->producer_bound    = false;
    o->obj_id            = 0u;
    o->refcnt            = 0u;
    o->dispatch_pins     = 0u;
    o->owner_uid         = 0u;
    o->dag_depth         = 0u;
    o->inflight_rings    = 0u;
    o->owner_session     = 0ull;
    o->signaled_value    = 0ull;
    o->pending_gpu_value = 0ull;
    o->pending_gpu_seqno = 0ull;
    o->pending_ring_kind = 0u;
    o->export_token      = 0ull;
    if (s->active_objs > 0u) s->active_objs--;
}

/*
 * Reclaims a retiring slot once all dispatch pins are released and its in-flight
 * GPU RELEASE_MEM has landed (or the GPU is quarantined/poisoned).
 */
static inline bool garnet_timeline_reap_retiring(struct GarnetTimelineSlab *s,
                                                 uint32_t obj_idx,
                                                 uint64_t hw_wb_val,
                                                 bool force_reap) {
    if (!s || obj_idx >= GARNET_TIMELINE_MAX_GLOBAL) return false;
    struct GarnetTimelineObj *o = &s->objs[obj_idx];
    if (!o->occupied || !o->retiring) return false;
    if (o->dispatch_pins > 0u) return false;
    if (!force_reap && !o->poisoned &&
        o->pending_gpu_value > o->signaled_value &&
        hw_wb_val < o->pending_gpu_value) {
        return false;
    }
    garnet_timeline_clear_obj(s, obj_idx);
    return true;
}

static inline uint32_t garnet_timeline_destroy_handle_ex(struct GarnetTimelineSlab *s,
                                                         uint64_t session_token,
                                                         uint32_t local_handle,
                                                         bool force_release,
                                                         bool *out_obj_freed,
                                                         uint32_t *out_obj_idx,
                                                         bool *out_owner_closed) {
    if (out_obj_freed) *out_obj_freed = false;
    if (out_obj_idx) *out_obj_idx = GARNET_TIMELINE_SLOT_NONE;
    if (out_owner_closed) *out_owner_closed = false;
    const uint32_t hi = garnet_timeline_find_handle(s, session_token, local_handle);
    if (hi == GARNET_TIMELINE_SLOT_NONE) return GARNET_TIMELINE_ERR_NOT_FOUND;

    const uint32_t obj_idx = s->handles[hi].obj_idx;
    if (out_obj_idx) *out_obj_idx = obj_idx;
    if (!force_release && s->handles[hi].handle_refcnt > 1u) {
        s->handles[hi].handle_refcnt--;
        return GARNET_TIMELINE_OK;
    }

    s->handles[hi].occupied      = false;
    s->handles[hi].local_handle  = 0u;
    s->handles[hi].obj_idx       = GARNET_TIMELINE_SLOT_NONE;
    s->handles[hi].obj_id        = 0u;
    s->handles[hi].handle_refcnt = 0u;
    s->handles[hi].session_token = 0ull;

    struct GarnetTimelineObj *o = &s->objs[obj_idx];
    if (o->refcnt > 0u) o->refcnt--;
    if (o->refcnt == 0u) {
        if (o->dispatch_pins > 0u ||
            (!o->poisoned && o->pending_gpu_value > o->signaled_value)) {
            /* Hold WB slot against cross-session reuse until GPU RELEASE_MEM completes. */
            o->retiring      = true;
            o->shared        = false;
            o->owner_closed  = true;
            o->owner_session = 0ull;
            o->export_token  = 0ull;
        } else {
            garnet_timeline_clear_obj(s, obj_idx);
            if (out_obj_freed) *out_obj_freed = true;
        }
    } else if (o->owner_session == session_token) {
        o->owner_closed = true;
        if (out_owner_closed) *out_owner_closed = true;
    }
    return GARNET_TIMELINE_OK;
}

static inline uint32_t garnet_timeline_destroy_handle(struct GarnetTimelineSlab *s,
                                                      uint64_t session_token,
                                                      uint32_t local_handle,
                                                      bool *out_obj_freed,
                                                      uint32_t *out_obj_idx) {
    return garnet_timeline_destroy_handle_ex(
        s, session_token, local_handle, false, out_obj_freed, out_obj_idx, NULL);
}

static inline uint32_t garnet_timeline_signal_cpu(struct GarnetTimelineSlab *s,
                                                  uint64_t session_token,
                                                  uint32_t local_handle,
                                                  uint64_t value,
                                                  uint32_t *out_obj_idx,
                                                  uint64_t *out_new_value) {
    const uint32_t hi = garnet_timeline_find_handle(s, session_token, local_handle);
    if (hi == GARNET_TIMELINE_SLOT_NONE) return GARNET_TIMELINE_ERR_NOT_FOUND;
    const uint32_t obj_idx = s->handles[hi].obj_idx;
    struct GarnetTimelineObj *o = &s->objs[obj_idx];
    if (o->poisoned) return GARNET_TIMELINE_ERR_ABORTED;
    /* Strict monotonicity: reject regressions below current signaled value. */
    if (value < o->signaled_value) return GARNET_TIMELINE_ERR_BAD_ARG;
    if (value > o->signaled_value) {
        o->signaled_value = value;
        if (value > o->pending_gpu_value) {
            o->pending_gpu_value = value;
            o->dag_depth = 0u;
            o->inflight_rings = 0u;
        }
    }
    if (out_obj_idx) *out_obj_idx = obj_idx;
    if (out_new_value) *out_new_value = o->signaled_value;
    return GARNET_TIMELINE_OK;
}

static inline bool garnet_timeline_sync_hw_value(struct GarnetTimelineObj *o, uint64_t hw_val) {
    if (!o || !o->occupied) return false;
    if (hw_val > o->signaled_value) {
        o->signaled_value = hw_val;
        if (o->signaled_value >= o->pending_gpu_value) {
            o->pending_gpu_value = o->signaled_value;
            o->dag_depth = 0u;
            o->inflight_rings = 0u;
        }
        return true;
    }
    return false;
}

static inline uint32_t garnet_timeline_export(struct GarnetTimelineSlab *s,
                                              uint64_t session_token,
                                              uint32_t local_handle,
                                              uint64_t *out_token) {
    if (!s || !out_token) return GARNET_TIMELINE_ERR_BAD_ARG;
    const uint32_t hi = garnet_timeline_find_handle(s, session_token, local_handle);
    if (hi == GARNET_TIMELINE_SLOT_NONE) return GARNET_TIMELINE_ERR_NOT_FOUND;
    const uint32_t obj_idx = s->handles[hi].obj_idx;
    struct GarnetTimelineObj *o = &s->objs[obj_idx];
    if (o->poisoned) return GARNET_TIMELINE_ERR_ABORTED;
    o->shared = true;
    if (o->export_token == 0ull) {
        s->token_nonce = garnet_timeline_mix64(s->token_nonce ^ ((uint64_t)o->obj_id << 32) ^ session_token);
        o->export_token = s->token_nonce;
    }
    *out_token = o->export_token;
    return GARNET_TIMELINE_OK;
}

/* Same-UID or admin token-authorized import. */
static inline uint32_t garnet_timeline_import(struct GarnetTimelineSlab *s,
                                              uint64_t session_token,
                                              uint32_t caller_uid,
                                              bool is_admin,
                                              uint64_t export_token,
                                              uint32_t *out_handle,
                                              uint64_t *out_value) {
    if (!s || !out_handle || session_token == 0ull || export_token == 0ull) {
        return GARNET_TIMELINE_ERR_BAD_ARG;
    }
    uint32_t found = GARNET_TIMELINE_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL; ++i) {
        if (s->objs[i].occupied && s->objs[i].shared && s->objs[i].export_token == export_token) {
            found = i;
            break;
        }
    }
    if (found == GARNET_TIMELINE_SLOT_NONE) return GARNET_TIMELINE_ERR_NOT_FOUND;

    struct GarnetTimelineObj *o = &s->objs[found];
    if (!is_admin && caller_uid != o->owner_uid) {
        return GARNET_TIMELINE_ERR_NOT_PERM;
    }
    if (o->poisoned) return GARNET_TIMELINE_ERR_ABORTED;

    /* Return existing session handle if already imported by this session, incrementing
     * handle_refcnt so destroying a re-imported alias never drops the live owner handle. */
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_GLOBAL * 2u; ++i) {
        struct GarnetTimelineHandleEnt *h = &s->handles[i];
        if (h->occupied && h->session_token == session_token &&
            h->obj_idx == found && h->obj_id == o->obj_id) {
            if (h->handle_refcnt == UINT32_MAX) return GARNET_TIMELINE_ERR_NO_RES;
            h->handle_refcnt++;
            *out_handle = h->local_handle;
            if (out_value) *out_value = o->signaled_value;
            return GARNET_TIMELINE_OK;
        }
    }

    const uint32_t rc = garnet_timeline_alloc_handle_slot(s, session_token, found, out_handle);
    if (rc == GARNET_TIMELINE_OK && out_value) {
        *out_value = o->signaled_value;
    }
    return rc;
}

/*
 * Returns true when an object's owning producer session has closed and no in-flight
 * GPU RELEASE_MEM can ever advance the timeline to target_value.
 * In-flight GPU signals (target_value <= pending_gpu_value) stay resolvable so clean
 * producer exits right after GPU submission never spuriously abort WindowServer.
 */
static inline bool garnet_timeline_is_unresolvable_orphan(const struct GarnetTimelineObj *o,
                                                          uint64_t target_value) {
    if (!o || !o->occupied || !o->owner_closed || !o->producer_bound) return false;
    return target_value > o->signaled_value && target_value > o->pending_gpu_value;
}

/* Producer-fence admission state for cross-process IOAccel SYNC_SEED (HoL-DoS gate). */
enum GarnetTimelineProducerFenceState {
    GARNET_TL_PROD_DROP        = 0u, /* Missing, poisoned, or unresolvable dead/stalled producer */
    GARNET_TL_PROD_SIGNALED    = 1u, /* Already retired (signaled_value >= target) */
    GARNET_TL_PROD_GPU_PENDING = 2u, /* Already dispatched on GPU ring (pending_gpu_value >= target) */
    GARNET_TL_PROD_UNSUBMITTED = 3u, /* Owner alive, not yet dispatched to kernel ring */
};

static inline uint32_t garnet_timeline_classify_producer_fence(const struct GarnetTimelineObj *o,
                                                               uint64_t target_value) {
    if (!o || !o->occupied || o->poisoned || target_value == 0ull) return GARNET_TL_PROD_DROP;
    if (o->signaled_value >= target_value) return GARNET_TL_PROD_SIGNALED;
    if (o->pending_gpu_value >= target_value) return GARNET_TL_PROD_GPU_PENDING;
    if (garnet_timeline_is_unresolvable_orphan(o, target_value)) return GARNET_TL_PROD_DROP;
    return GARNET_TL_PROD_UNSUBMITTED;
}

/*
 * Classifies one timeline wait dependency to guarantee HoL-DoS isolation on
 * shared KGQ/KCQ kernel rings:
 *   - Already signaled (`signaled >= target`): no wait needed.
 *   - Already-submitted GPU producer within bounded DAG (`pending_gpu >= target`
 *     and `dag_depth < MAX_GPU_DAG_DEPTH`): safe for GPU WAIT_REG_MEM64.
 *   - CPU-signaled or future unsubmitted value (`target > pending_gpu`), or DAG
 *     depth exceeded: MUST defer to per-session software dependency queue.
 * A KGQ submission drains every earlier KGQ submission first, so waiting there for a signal
 * that only the KGQ produced blocks nothing new and has no depth limit.
 */
#define GARNET_TL_RING_GFX   0u
#define GARNET_TL_RING_NONE  0xFFFFFFFFu

static inline bool garnet_timeline_wait_is_kgq_ordered(const struct GarnetTimelineObj *o,
                                                       uint32_t submit_ring) {
    return submit_ring == GARNET_TL_RING_GFX &&
           o->inflight_rings == (1u << GARNET_TL_RING_GFX);
}

/* Depth a GPU wait hands to the submission that performs it. */
static inline uint32_t garnet_timeline_wait_depth(const struct GarnetTimelineObj *o,
                                                  uint32_t submit_ring) {
    if (o->dag_depth > 0u && garnet_timeline_wait_is_kgq_ordered(o, submit_ring))
        return o->dag_depth - 1u;
    return o->dag_depth;
}

static inline uint32_t garnet_timeline_classify_wait(const struct GarnetTimelineObj *o,
                                                     uint64_t target_value,
                                                     bool has_gpu_wb_addr,
                                                     uint32_t submit_ring) {
    if (!o || !o->occupied) return GARNET_TL_WAIT_ABORTED;
    if (o->poisoned) return GARNET_TL_WAIT_ABORTED;
    if (o->signaled_value >= target_value) return GARNET_TL_WAIT_SATISFIED;
    if (garnet_timeline_is_unresolvable_orphan(o, target_value)) return GARNET_TL_WAIT_ABORTED;
    if (has_gpu_wb_addr &&
        o->pending_gpu_value >= target_value &&
        (o->dag_depth < GARNET_TIMELINE_MAX_GPU_DAG_DEPTH ||
         garnet_timeline_wait_is_kgq_ordered(o, submit_ring))) {
        return GARNET_TL_WAIT_GPU_BOUNDED;
    }
    return GARNET_TL_WAIT_DEFER_SW;
}

static inline uint32_t garnet_timeline_classify_sdma_wait(const struct GarnetTimelineObj *o,
                                                          uint64_t target_value,
                                                          bool has_gpu_wb_addr) {
    if (!o || !o->occupied) return GARNET_TL_WAIT_ABORTED;
    if (o->poisoned) return GARNET_TL_WAIT_ABORTED;
    if (o->signaled_value >= target_value) return GARNET_TL_WAIT_SATISFIED;
    if (garnet_timeline_is_unresolvable_orphan(o, target_value)) return GARNET_TL_WAIT_ABORTED;
    if (!has_gpu_wb_addr) return GARNET_TL_WAIT_DEFER_SW;
    /* SDMA v7.0 POLL_REGMEM compares only 32 bits; defer at rollover. */
    if (target_value > 0xFFFFFFFFull || o->pending_gpu_value > 0xFFFFFFFFull) {
        return GARNET_TL_WAIT_DEFER_SW;
    }
    if (o->pending_gpu_value >= target_value &&
        o->dag_depth < GARNET_TIMELINE_MAX_GPU_DAG_DEPTH) {
        return GARNET_TL_WAIT_GPU_BOUNDED;
    }
    return GARNET_TL_WAIT_DEFER_SW;
}

static inline uint64_t garnet_timeline_clamp_timeout(uint64_t req_ns) {
    if (req_ns == 0ull) return GARNET_TIMELINE_DEFAULT_TIMEOUT_NS;
    return (req_ns > GARNET_TIMELINE_MAX_TIMEOUT_NS) ? GARNET_TIMELINE_MAX_TIMEOUT_NS : req_ns;
}

/* ---- Async waiter coalescing & tombstone state machine ---- */

struct GarnetTimelineWaiterSlot {
    uint32_t state;         /* GarnetTimelineWaiterState */
    uint32_t refcnt;
    uint32_t obj_idx;
    uint32_t obj_id;
    uint32_t coalesced_hits;
    uint32_t reserved;
    uint64_t session_token;
    uint64_t target_value;
    uint64_t port_key;      /* Mach wake port identity for per-waiter coalescing */
    uint64_t callback_addr;
    uint64_t refcon;
    uint64_t async_ref[8];  /* Matches OSAsyncReference64 (kOSAsyncRef64Count = 8) */
};

struct GarnetTimelineWaiterTable {
    uint32_t active_armed;
    uint32_t in_flight_deliveries;
    uint64_t total_coalesced;
    uint64_t total_delivered;
    uint64_t total_drained_on_close;
    struct GarnetTimelineWaiterSlot slots[GARNET_TIMELINE_MAX_WAITERS];
};

static inline void garnet_timeline_waiters_init(struct GarnetTimelineWaiterTable *wt) {
    if (!wt) return;
    wt->active_armed           = 0u;
    wt->in_flight_deliveries   = 0u;
    wt->total_coalesced        = 0ull;
    wt->total_delivered        = 0ull;
    wt->total_drained_on_close = 0ull;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_WAITERS; ++i) {
        wt->slots[i].state          = GARNET_TL_WAITER_FREE;
        wt->slots[i].refcnt         = 0u;
        wt->slots[i].obj_idx        = GARNET_TIMELINE_SLOT_NONE;
        wt->slots[i].obj_id         = 0u;
        wt->slots[i].coalesced_hits = 0u;
        wt->slots[i].reserved       = 0u;
        wt->slots[i].session_token  = 0ull;
        wt->slots[i].target_value   = 0ull;
        wt->slots[i].port_key       = 0ull;
        wt->slots[i].callback_addr  = 0ull;
        wt->slots[i].refcon         = 0ull;
        for (uint32_t k = 0u; k < 8u; ++k) wt->slots[i].async_ref[k] = 0ull;
    }
}

/*
 * Registers an async waiter with per-(session, timeline, port, callback, refcon)
 * coalescing to avoid Mach port qlimit overflow under rapid event bursts.
 * Sets `*out_coalesced = true` when merged into an already-armed slot (caller
 * must release the duplicate Mach async reference!).
 */
static inline uint32_t garnet_timeline_waiter_arm(struct GarnetTimelineWaiterTable *wt,
                                                  uint64_t session_token,
                                                  uint32_t obj_idx,
                                                  uint32_t obj_id,
                                                  uint64_t target_value,
                                                  uint64_t port_key,
                                                  uint64_t callback_addr,
                                                  uint64_t refcon,
                                                  const uint64_t async_ref[8],
                                                  bool *out_coalesced,
                                                  uint32_t *out_slot) {
    if (out_coalesced) *out_coalesced = false;
    if (out_slot) *out_slot = GARNET_TIMELINE_SLOT_NONE;
    if (!wt || !async_ref || session_token == 0ull || port_key == 0ull) {
        return GARNET_TIMELINE_ERR_BAD_ARG;
    }

    uint32_t sess_cnt = 0u;
    uint32_t free_idx = GARNET_TIMELINE_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_TIMELINE_MAX_WAITERS; ++i) {
        struct GarnetTimelineWaiterSlot *w = &wt->slots[i];
        if (w->state == GARNET_TL_WAITER_FREE) {
            if (free_idx == GARNET_TIMELINE_SLOT_NONE) free_idx = i;
            continue;
        }
        if (w->session_token == session_token && w->state == GARNET_TL_WAITER_ARMED) {
            ++sess_cnt;
            if (w->obj_idx == obj_idx && w->obj_id == obj_id &&
                w->port_key == port_key && w->callback_addr == callback_addr &&
                w->refcon == refcon) {
                /* Coalesce onto the earliest target value so the client wakes on time with 1 msg. */
                if (target_value < w->target_value) {
                    w->target_value = target_value;
                }
                w->coalesced_hits++;
                wt->total_coalesced++;
                if (out_coalesced) *out_coalesced = true;
                if (out_slot) *out_slot = i;
                return GARNET_TIMELINE_OK;
            }
        }
    }

    if (sess_cnt >= GARNET_TIMELINE_MAX_WAITERS_SESSION || free_idx == GARNET_TIMELINE_SLOT_NONE) {
        return GARNET_TIMELINE_ERR_NO_RES;
    }

    struct GarnetTimelineWaiterSlot *dst = &wt->slots[free_idx];
    dst->state          = GARNET_TL_WAITER_ARMED;
    dst->refcnt         = 1u;
    dst->obj_idx        = obj_idx;
    dst->obj_id         = obj_id;
    dst->coalesced_hits = 0u;
    dst->session_token  = session_token;
    dst->target_value   = target_value;
    dst->port_key       = port_key;
    dst->callback_addr  = callback_addr;
    dst->refcon         = refcon;
    for (uint32_t k = 0u; k < 8u; ++k) dst->async_ref[k] = async_ref[k];
    wt->active_armed++;
    if (out_slot) *out_slot = free_idx;
    return GARNET_TIMELINE_OK;
}

/* ---- Pure submit-timeline wire payload parser ---- */

struct GarnetTimelineSubmitView {
    uint32_t ctx_id;
    uint32_t num_ibs;
    uint32_t flags;
    uint32_t fence_handle;
    uint32_t fence_offset;
    uint32_t num_waits;
    uint32_t num_signals;
    uint64_t timeout_ns;
    uint32_t waits_offset;
    uint32_t signals_offset;
    uint32_t ibs_offset;
};

static inline uint32_t garnet_timeline_ring_kind_for_ip(uint32_t ip_type) {
    if (ip_type == RDNA4N_HW_IP_COMPUTE) return 1u;
    if (ip_type == RDNA4N_HW_IP_SDMA)    return 2u;
    return 0u;
}

static inline uint32_t garnet_timeline_parse_submit(const void *buf,
                                                    uint32_t bytes,
                                                    struct GarnetTimelineSubmitView *out) {
    if (!buf || !out || bytes < sizeof(struct rdna4n_cs_timeline_in)) {
        return GARNET_TIMELINE_ERR_BAD_ARG;
    }
    struct rdna4n_cs_timeline_in hdr;
    const uint8_t *src = (const uint8_t *)buf;
    uint8_t *dst = (uint8_t *)&hdr;
    for (size_t i = 0u; i < sizeof(hdr); ++i) dst[i] = src[i];

    if (hdr.abi != GARNET_NATIVE_ABI_VERSION) return GARNET_TIMELINE_ERR_UNSUPP;
    if (hdr.reserved != 0ull) return GARNET_TIMELINE_ERR_BAD_ARG;
    if (hdr.num_ibs == 0u || hdr.num_ibs > RDNA4N_MAX_IBS) return GARNET_TIMELINE_ERR_BAD_ARG;
    if (hdr.num_waits > RDNA4N_TIMELINE_MAX_DEPS || hdr.num_signals > RDNA4N_TIMELINE_MAX_DEPS) {
        return GARNET_TIMELINE_ERR_BAD_ARG;
    }
    if ((hdr.flags & ~RDNA4N_CS_HAS_FENCE) != 0u) return GARNET_TIMELINE_ERR_BAD_ARG;
    if ((hdr.flags & RDNA4N_CS_HAS_FENCE) != 0u && (hdr.fence_offset & 7u) != 0u) {
        return GARNET_TIMELINE_ERR_BAD_ARG;
    }

    const uint64_t waits_bytes   = (uint64_t)hdr.num_waits * sizeof(struct rdna4n_timeline_dep);
    const uint64_t signals_bytes = (uint64_t)hdr.num_signals * sizeof(struct rdna4n_timeline_dep);
    const uint64_t ibs_bytes     = (uint64_t)hdr.num_ibs * sizeof(struct rdna4n_cs_ib);
    const uint64_t expect        = (uint64_t)sizeof(struct rdna4n_cs_timeline_in) +
                                   waits_bytes + signals_bytes + ibs_bytes;
    if ((uint64_t)bytes != expect) return GARNET_TIMELINE_ERR_BAD_ARG;

    out->ctx_id         = hdr.ctx_id;
    out->num_ibs        = hdr.num_ibs;
    out->flags          = hdr.flags;
    out->fence_handle   = hdr.fence_handle;
    out->fence_offset   = hdr.fence_offset;
    out->num_waits      = hdr.num_waits;
    out->num_signals    = hdr.num_signals;
    out->timeout_ns     = garnet_timeline_clamp_timeout(hdr.timeout_ns);
    out->waits_offset   = (uint32_t)sizeof(struct rdna4n_cs_timeline_in);
    out->signals_offset = out->waits_offset + (uint32_t)waits_bytes;
    out->ibs_offset     = out->signals_offset + (uint32_t)signals_bytes;
    return GARNET_TIMELINE_OK;
}

/* Engine of the first IB in a submit buffer, or UINT32_MAX when the buffer does not parse. */
static inline uint32_t garnet_timeline_submit_ip(const void *buf, uint32_t bytes) {
    struct GarnetTimelineSubmitView view;
    if (garnet_timeline_parse_submit(buf, bytes, &view) != GARNET_TIMELINE_OK) return UINT32_MAX;
    struct rdna4n_cs_ib ib;
    const uint8_t *src = (const uint8_t *)buf + view.ibs_offset;
    uint8_t *dst = (uint8_t *)&ib;
    for (size_t i = 0u; i < sizeof(ib); ++i) dst[i] = src[i];
    return ib.ip_type;
}

/* ---- Pure per-session 4 KiB read-only timeline counter page helpers ---- */

static inline uint64_t garnet_timeline_ro_pack_handle_gen(uint32_t handle, uint32_t gen) {
    return (uint64_t)handle | ((uint64_t)gen << 32);
}

static inline void garnet_timeline_ro_page_init(rdna4n_timeline_ro_page_t *page) {
    if (!page) return;
    uint8_t *raw = (uint8_t *)page;
    for (size_t i = 0u; i < sizeof(*page); ++i) raw[i] = 0u;
    page->magic      = RDNA4N_TIMELINE_RO_MAGIC;
    page->version    = RDNA4N_TIMELINE_RO_VERSION;
    page->slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS;
    page->reserved0  = 0u;
}

static inline bool garnet_timeline_ro_slot_bind(rdna4n_timeline_ro_page_t *page,
                                                uint32_t slot_idx,
                                                uint32_t handle,
                                                uint32_t gen,
                                                uint64_t initial_val) {
    if (!page || slot_idx >= RDNA4N_TIMELINE_RO_MAX_SLOTS || handle == 0u || gen == 0u) {
        return false;
    }
    __atomic_store_n(&page->slots[slot_idx].value, initial_val, __ATOMIC_RELEASE);
    __atomic_store_n(&page->slots[slot_idx].handle_gen,
                     garnet_timeline_ro_pack_handle_gen(handle, gen),
                     __ATOMIC_RELEASE);
    return true;
}

static inline void garnet_timeline_ro_slot_update_monotonic(rdna4n_timeline_ro_page_t *page,
                                                            uint32_t slot_idx,
                                                            uint64_t new_val) {
    if (!page || slot_idx >= RDNA4N_TIMELINE_RO_MAX_SLOTS) return;
    uint64_t cur = __atomic_load_n(&page->slots[slot_idx].value, __ATOMIC_RELAXED);
    while (new_val > cur) {
        if (__atomic_compare_exchange_n(&page->slots[slot_idx].value, &cur, new_val,
                                        true, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

static inline void garnet_timeline_ro_slot_unbind(rdna4n_timeline_ro_page_t *page,
                                                  uint32_t slot_idx) {
    if (!page || slot_idx >= RDNA4N_TIMELINE_RO_MAX_SLOTS) return;
    __atomic_store_n(&page->slots[slot_idx].handle_gen, 0ull, __ATOMIC_RELEASE);
}

static inline bool garnet_timeline_ro_slot_read(const rdna4n_timeline_ro_page_t *page,
                                                uint32_t slot_idx,
                                                uint32_t expected_handle,
                                                uint64_t *out_value,
                                                uint32_t *out_gen) {
    if (!page || !out_value || expected_handle == 0u) return false;
    if (page->magic != RDNA4N_TIMELINE_RO_MAGIC ||
        page->version != RDNA4N_TIMELINE_RO_VERSION ||
        page->slot_count != RDNA4N_TIMELINE_RO_MAX_SLOTS ||
        slot_idx >= RDNA4N_TIMELINE_RO_MAX_SLOTS) {
        return false;
    }
    const uint64_t hg1 = __atomic_load_n(&page->slots[slot_idx].handle_gen, __ATOMIC_ACQUIRE);
    const uint32_t gen = (uint32_t)(hg1 >> 32);
    if (hg1 == 0ull || (uint32_t)(hg1 & 0xFFFFFFFFull) != expected_handle || gen == 0u) {
        return false;
    }
    const uint64_t val = __atomic_load_n(&page->slots[slot_idx].value, __ATOMIC_ACQUIRE);
    const uint64_t hg2 = __atomic_load_n(&page->slots[slot_idx].handle_gen, __ATOMIC_ACQUIRE);
    if (hg1 != hg2) return false;
    *out_value = val;
    if (out_gen) *out_gen = gen;
    return true;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GARNET_TIMELINE_SYNCOBJ_PURE_H */
