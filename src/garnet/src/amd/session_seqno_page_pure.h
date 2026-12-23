/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Pure per-session 4 KiB read-only writeback seqno page helpers and strict
 * clientMemoryForType routing (explicitly refusing any BAR2 doorbell mmap).
 */
#ifndef GARNET_SESSION_SEQNO_PAGE_PURE_H
#define GARNET_SESSION_SEQNO_PAGE_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../GarnetNativeABI.h"

#ifdef __cplusplus
extern "C" {
#endif

enum GarnetMemMapAction {
    GARNET_MEM_ACTION_BAD_ARG         = 0u,
    GARNET_MEM_ACTION_MAP_BO          = 1u,
    GARNET_MEM_ACTION_MAP_SEQNO       = 2u, /* Per-session 4 KiB RO WB seqno page (kIOMapReadOnly) */
    GARNET_MEM_ACTION_REFUSE_BAR2     = 3u, /* Fail-closed refusal of BAR2 Page 0 / unknown 0x8xxxxxxx */
    GARNET_MEM_ACTION_MAP_UMQ_DB      = 4u, /* Per-session exclusive 4 KiB BAR2 page >= 1 (MES UMQ) */
    GARNET_MEM_ACTION_MAP_TIMELINE_RO = 5u, /* Per-session 4 KiB RO timeline counter page (kIOMapReadOnly) */
};

/*
 * NBIF 6.3.1 S2A_DOORBELL_PORT2_RANGE_SIZE is max 1020 bytes (< 4 KiB), placing
 * every kernel doorbell (KIQ/MEC/MES/GFX/SDMA0/IH/VCN) inside BAR2 Page 0.
 * BAR2 Page 0 must NEVER be mapped into userspace. Only BOs, the per-session
 * 4 KiB RO seqno/timeline pages, and a session's exclusive MES UMQ BAR2 page
 * (pageIdx >= 1) may be mapped via clientMemoryForType.
 */
static inline uint32_t garnet_mem_map_classify(uint32_t handle, uint32_t max_bos) {
    if (handle == RDNA4N_MEM_SEQNO_RO_PAGE) {
        return GARNET_MEM_ACTION_MAP_SEQNO;
    }
    if (handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE) {
        return GARNET_MEM_ACTION_MAP_UMQ_DB;
    }
    if (handle == RDNA4N_MEM_TIMELINE_RO_PAGE) {
        return GARNET_MEM_ACTION_MAP_TIMELINE_RO;
    }
    if (handle == RDNA4N_MEM_BAR2_DOORBELL_DENY || (handle & 0xF0000000u) == 0x80000000u) {
        return GARNET_MEM_ACTION_REFUSE_BAR2;
    }
    if (handle >= 1u && handle < max_bos) {
        return GARNET_MEM_ACTION_MAP_BO;
    }
    return GARNET_MEM_ACTION_BAD_ARG;
}

static inline uint32_t garnet_seqno_page_map_options(uint32_t req_options,
                                                     uint32_t ro_flag,
                                                     uint32_t cache_mask) {
    return (req_options & ~cache_mask) | ro_flag;
}

static inline uint64_t garnet_seqno_clamp_session(uint64_t global_retired,
                                                  uint64_t session_emitted) {
    return (global_retired <= session_emitted) ? global_retired : session_emitted;
}

static inline void garnet_seqno_page_init(struct rdna4n_session_seqno_page *page,
                                          uint32_t session_id) {
    if (!page) return;
    uint8_t *raw = (uint8_t *)page;
    for (size_t i = 0u; i < sizeof(*page); ++i) raw[i] = 0u;
    page->magic      = RDNA4N_SEQNO_PAGE_MAGIC;
    page->version    = RDNA4N_SEQNO_PAGE_VERSION;
    page->session_id = session_id;
}

struct GarnetSessionSeqnoSnapshot {
    uint32_t session_id;
    bool     gpu_hung;
    bool     session_poisoned;
    uint64_t global_gfx_retired;
    uint64_t session_gfx_emitted;
    uint64_t global_compute_retired;
    uint64_t session_compute_emitted;
    uint64_t global_sdma_retired;
    uint64_t session_sdma_emitted;
    uint64_t global_vcn_retired;
    uint64_t session_vcn_emitted;
    uint32_t owned_sdma_slot_mask;
    uint64_t sdma_slot_rptr[RDNA4N_SEQNO_SDMA_SLOTS];
    uint64_t sdma_slot_fence[RDNA4N_SEQNO_SDMA_SLOTS];
    uint64_t now_ns;
    bool     publish_shadow_state;
    uint64_t shadow_state;
};

static inline uint64_t garnet_seqno_page_pack_shadow_state(uint64_t gen, uint32_t active_count) {
    return (gen << 16) | (uint64_t)(active_count & 0xFFFFu);
}

static inline void garnet_seqno_page_publish_shadow_state(struct rdna4n_session_seqno_page *page,
                                                          uint64_t shadow_state) {
    if (!page || shadow_state == 0ull) return;
    uint64_t cur = __atomic_load_n(&page->shadow_state, __ATOMIC_RELAXED);
    while ((shadow_state >> 16) > (cur >> 16)) {
        if (__atomic_compare_exchange_n(&page->shadow_state, &cur, shadow_state,
                                        false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
            break;
        }
    }
}

/*
 * Publishes an isolated per-session seqno snapshot into `page`.
 * Retired counters are clamped to this session's own emitted watermark and
 * SDMA slot pointers are zeroed for any slot not owned by this session so
 * sessions never observe another session's traffic or ring state.
 */
static inline void garnet_seqno_page_publish(struct rdna4n_session_seqno_page *page,
                                             const struct GarnetSessionSeqnoSnapshot *snap) {
    if (!page || !snap || page->session_id != snap->session_id) return;

    uint32_t flags = 0u;
    if (snap->gpu_hung)         flags |= RDNA4N_SEQNO_PAGE_F_HUNG;
    if (snap->session_poisoned) flags |= RDNA4N_SEQNO_PAGE_F_POISONED;
    if (snap->publish_shadow_state && snap->shadow_state != 0ull) {
        garnet_seqno_page_publish_shadow_state(page, snap->shadow_state);
        flags |= RDNA4N_SEQNO_PAGE_F_SHADOW_STATE;
    }

    const uint64_t gfx_ret = garnet_seqno_clamp_session(snap->global_gfx_retired, snap->session_gfx_emitted);
    const uint64_t cmp_ret = garnet_seqno_clamp_session(snap->global_compute_retired, snap->session_compute_emitted);
    const uint64_t sdma_ret = garnet_seqno_clamp_session(snap->global_sdma_retired, snap->session_sdma_emitted);
    const uint64_t vcn_ret = garnet_seqno_clamp_session(snap->global_vcn_retired, snap->session_vcn_emitted);

    __atomic_store_n(&page->flags, flags, __ATOMIC_RELEASE);
    __atomic_store_n(&page->gfx_emitted, snap->session_gfx_emitted, __ATOMIC_RELAXED);
    __atomic_store_n(&page->gfx_retired, gfx_ret, __ATOMIC_RELEASE);
    __atomic_store_n(&page->compute_emitted, snap->session_compute_emitted, __ATOMIC_RELAXED);
    __atomic_store_n(&page->compute_retired, cmp_ret, __ATOMIC_RELEASE);
    __atomic_store_n(&page->sdma_emitted, snap->session_sdma_emitted, __ATOMIC_RELAXED);
    __atomic_store_n(&page->sdma_retired, sdma_ret, __ATOMIC_RELEASE);
    __atomic_store_n(&page->vcn_emitted, snap->session_vcn_emitted, __ATOMIC_RELAXED);
    __atomic_store_n(&page->vcn_retired, vcn_ret, __ATOMIC_RELEASE);

    for (uint32_t i = 0u; i < RDNA4N_SEQNO_SDMA_SLOTS; ++i) {
        const bool owned = ((snap->owned_sdma_slot_mask & (1u << i)) != 0u);
        __atomic_store_n(&page->sdma_slot_rptr[i], owned ? snap->sdma_slot_rptr[i] : 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&page->sdma_slot_fence[i], owned ? snap->sdma_slot_fence[i] : 0ull, __ATOMIC_RELAXED);
    }

    __atomic_store_n(&page->last_irq_ns, snap->now_ns, __ATOMIC_RELAXED);
    __atomic_fetch_add(&page->update_epoch, 1ull, __ATOMIC_RELEASE);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GARNET_SESSION_SEQNO_PAGE_PURE_H */
