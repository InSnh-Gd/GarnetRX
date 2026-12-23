/*
 * gm_timeline_sync.c - ABI 2.0 kernel tier client implementation:
 * timeline syncobj + IRQ async Mach notify, RO WB seqno page reader, VRAM
 * pressure watermarks, and MES UMQ exclusive doorbell validation.
 */
#include "gm_timeline_sync.h"

#define GM_UMQ_MIN_RING_BYTES (16u * 1024u)
#define GM_UMQ_MAX_RING_BYTES (256u * 1024u)
#define GM_UMQ_PAGE_BYTES     4096u
#define GM_UMQ_PAGE_DWORDS    1024u
#define GM_UMQ_USER_VA_MAX    UINT64_C(0x0000800000000000)

static inline uint64_t gm_tier_now_ns(const gm_grnt_tier_ops_t *ops) {
    if (ops && ops->now_ns) return ops->now_ns(ops->ctx);
    return gm_posix_now_ns(NULL);
}

static inline bool gm_umq_is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline bool gm_umq_va_valid(uint64_t va, uint64_t align, uint64_t bytes) {
    if (va == 0ull || bytes == 0ull) return false;
    if ((va & (align - 1ull)) != 0ull) return false;
    if (va >= GM_UMQ_USER_VA_MAX || bytes > GM_UMQ_USER_VA_MAX - va) return false;
    return true;
}

bool gm_grnt_map_handle_allowed(uint32_t mem_handle) {
    /* BAR2 Page 0 (0x80000002) holds all kernel doorbells and must never be mapped. */
    if (mem_handle == RDNA4N_MEM_BAR2_DOORBELL_DENY) return false;
    return mem_handle == RDNA4N_MEM_SEQNO_RO_PAGE ||
           mem_handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE ||
           mem_handle == RDNA4N_MEM_TIMELINE_RO_PAGE;
}

/* ---- Per-session 4 KiB RO WB seqno page (0x80000001) ---- */

bool gm_seqno_page_attach(gm_seqno_page_t *sp, const gm_grnt_tier_ops_t *ops, uint32_t info_flags) {
    if (!sp) return false;
    memset(sp, 0, sizeof(*sp));
    if (!ops || !ops->map_memory) return false;
    if ((info_flags & RDNA4N_CAP_SEQNO_RO_PAGE) == 0u) return false;
    if (!gm_grnt_map_handle_allowed(RDNA4N_MEM_SEQNO_RO_PAGE)) return false;

    void *addr = NULL;
    size_t sz = 0u;
    if (ops->map_memory(ops->ctx, RDNA4N_MEM_SEQNO_RO_PAGE, true, &addr, &sz) != 0 ||
        !addr || sz != RDNA4N_SEQNO_PAGE_BYTES) {
        if (addr && ops->unmap_memory) {
            (void)ops->unmap_memory(ops->ctx, RDNA4N_MEM_SEQNO_RO_PAGE, addr);
        }
        return false;
    }

    const struct rdna4n_session_seqno_page *page =
        (const struct rdna4n_session_seqno_page *)addr;
    const uint32_t magic = __atomic_load_n(&page->magic, __ATOMIC_ACQUIRE);
    const uint32_t version = __atomic_load_n(&page->version, __ATOMIC_ACQUIRE);
    if (magic != RDNA4N_SEQNO_PAGE_MAGIC || version != RDNA4N_SEQNO_PAGE_VERSION) {
        if (ops->unmap_memory) {
            (void)ops->unmap_memory(ops->ctx, RDNA4N_MEM_SEQNO_RO_PAGE, addr);
        }
        return false;
    }

    sp->page = page;
    sp->mapped_size = sz;
    sp->ops = *ops;
    sp->attached = true;
    return true;
}

void gm_seqno_page_detach(gm_seqno_page_t *sp) {
    if (!sp) return;
    if (sp->attached && sp->page && sp->ops.unmap_memory) {
        (void)sp->ops.unmap_memory(sp->ops.ctx, RDNA4N_MEM_SEQNO_RO_PAGE, (void *)sp->page);
    }
    memset(sp, 0, sizeof(*sp));
}

uint64_t gm_seqno_page_read_retired(const gm_seqno_page_t *sp, gm_seqno_ring_t ring) {
    if (!sp || !sp->attached || !sp->page) return 0ull;
    switch (ring) {
    case GM_SEQNO_RING_GFX:
        return __atomic_load_n(&sp->page->gfx_retired, __ATOMIC_ACQUIRE);
    case GM_SEQNO_RING_COMPUTE:
        return __atomic_load_n(&sp->page->compute_retired, __ATOMIC_ACQUIRE);
    case GM_SEQNO_RING_SDMA:
        return __atomic_load_n(&sp->page->sdma_retired, __ATOMIC_ACQUIRE);
    case GM_SEQNO_RING_VCN:
        return __atomic_load_n(&sp->page->vcn_retired, __ATOMIC_ACQUIRE);
    default:
        return 0ull;
    }
}

bool gm_seqno_page_is_retired(const gm_seqno_page_t *sp, uint64_t tagged_seqno) {
    if (!sp || !sp->attached || !sp->page || tagged_seqno == RDNA4N_SEQ_LAST) return false;
    gm_seqno_ring_t ring = GM_SEQNO_RING_GFX;
    if ((tagged_seqno & RDNA4N_SEQ_RING_SDMA) != 0ull) ring = GM_SEQNO_RING_SDMA;
    else if ((tagged_seqno & RDNA4N_SEQ_RING_VCN) != 0ull) ring = GM_SEQNO_RING_VCN;
    else if ((tagged_seqno & RDNA4N_SEQ_RING_COMPUTE) != 0ull) ring = GM_SEQNO_RING_COMPUTE;

    const uint64_t raw = tagged_seqno &
        ~(RDNA4N_SEQ_RING_COMPUTE | RDNA4N_SEQ_RING_VCN | RDNA4N_SEQ_RING_SDMA);
    if (raw == 0ull) return true;
    return gm_seqno_page_read_retired(sp, ring) >= raw;
}

bool gm_seqno_page_is_faulted(const gm_seqno_page_t *sp, bool *out_hung, bool *out_poisoned) {
    if (out_hung) *out_hung = false;
    if (out_poisoned) *out_poisoned = false;
    if (!sp || !sp->attached || !sp->page) return false;
    const uint32_t flags = __atomic_load_n(&sp->page->flags, __ATOMIC_ACQUIRE);
    const bool hung = (flags & RDNA4N_SEQNO_PAGE_F_HUNG) != 0u;
    const bool poisoned = (flags & RDNA4N_SEQNO_PAGE_F_POISONED) != 0u;
    if (out_hung) *out_hung = hung;
    if (out_poisoned) *out_poisoned = poisoned;
    return hung || poisoned;
}

bool gm_seqno_page_shadow_state(const gm_seqno_page_t *sp,
                                uint32_t *out_active_count,
                                uint64_t *out_bind_gen) {
    if (out_active_count) *out_active_count = 0u;
    if (out_bind_gen) *out_bind_gen = 0ull;
    if (!sp || !sp->attached || !sp->page) return false;
    const uint32_t flags = __atomic_load_n(&sp->page->flags, __ATOMIC_ACQUIRE);
    if ((flags & RDNA4N_SEQNO_PAGE_F_SHADOW_STATE) == 0u) return false;
    const uint64_t state = __atomic_load_n(&sp->page->shadow_state, __ATOMIC_ACQUIRE);
    if (state == 0ull) return false;
    if (out_active_count) *out_active_count = (uint32_t)(state & 0xFFFFu);
    if (out_bind_gen) *out_bind_gen = (state >> 16);
    return true;
}

/* ---- Kernel 64-bit timeline syncobj + IRQ async notify ---- */

void gm_timeline_sync_init(gm_timeline_sync_t *ts,
                           const gm_grnt_tier_ops_t *ops,
                           uint32_t info_flags) {
    if (!ts) return;
    memset(ts, 0, sizeof(*ts));
    if (ops) ts->ops = *ops;
    ts->info_flags = info_flags;
    ts->capable = (ops != NULL && ops->call_method != NULL &&
                   (info_flags & RDNA4N_CAP_TIMELINE_SYNCOBJ) != 0u);
    ts->async_capable = ts->capable && (ops->call_async_method != NULL);

    if (ts->capable && ops->map_memory != NULL &&
        gm_grnt_map_handle_allowed(RDNA4N_MEM_TIMELINE_RO_PAGE)) {
        void *addr = NULL;
        size_t sz = 0u;
        if (ops->map_memory(ops->ctx, RDNA4N_MEM_TIMELINE_RO_PAGE, true, &addr, &sz) == 0) {
            bool valid = false;
            uint32_t slots = 0u;
            if (addr && sz == sizeof(struct rdna4n_timeline_ro_page)) {
                const struct rdna4n_timeline_ro_page *pg =
                    (const struct rdna4n_timeline_ro_page *)addr;
                const uint32_t magic = __atomic_load_n(&pg->magic, __ATOMIC_ACQUIRE);
                const uint32_t version = __atomic_load_n(&pg->version, __ATOMIC_ACQUIRE);
                const uint32_t sc = __atomic_load_n(&pg->slot_count, __ATOMIC_ACQUIRE);
                if (magic == RDNA4N_TIMELINE_RO_MAGIC &&
                    version == RDNA4N_TIMELINE_RO_VERSION &&
                    sc > 0u && sc <= RDNA4N_TIMELINE_RO_MAX_SLOTS) {
                    valid = true;
                    slots = sc;
                }
            }
            if (valid) {
                ts->tl_ro_page = (const struct rdna4n_timeline_ro_page *)addr;
                ts->tl_ro_size = sz;
                ts->tl_ro_slots = slots;
            } else if (addr && ops->unmap_memory) {
                (void)ops->unmap_memory(ops->ctx, RDNA4N_MEM_TIMELINE_RO_PAGE, addr);
            }
        }
    }
}

void gm_timeline_sync_destroy(gm_timeline_sync_t *ts) {
    if (!ts) return;
    if (ts->tl_ro_page && ts->ops.unmap_memory) {
        (void)ts->ops.unmap_memory(ts->ops.ctx, RDNA4N_MEM_TIMELINE_RO_PAGE,
                                   (void *)ts->tl_ro_page);
    }
    memset(ts, 0, sizeof(*ts));
}

bool gm_timeline_sync_try_read_ro(const gm_timeline_sync_t *ts,
                                  uint32_t handle,
                                  uint64_t *out_value) {
    if (!ts || !ts->tl_ro_page || handle == 0u || handle > ts->tl_ro_slots) {
        return false;
    }
    const struct rdna4n_timeline_ro_slot *slot = &ts->tl_ro_page->slots[handle - 1u];
    const uint64_t g1 = __atomic_load_n(&slot->handle_gen, __ATOMIC_ACQUIRE);
    if (g1 == 0ull || (uint32_t)g1 != handle) {
        return false;
    }
    const uint64_t v = __atomic_load_n(&slot->value, __ATOMIC_ACQUIRE);
    const uint64_t g2 = __atomic_load_n(&slot->handle_gen, __ATOMIC_ACQUIRE);
    if (g1 != g2) {
        return false;
    }
    if (out_value) *out_value = v;
    return true;
}

bool gm_timeline_create(gm_timeline_sync_t *ts, uint64_t initial_value,
                        bool shared, uint32_t *out_handle) {
    if (out_handle) *out_handle = 0u;
    if (!ts || !ts->capable || !out_handle) return false;

    struct rdna4n_timeline_create_in in = {
        .initial_value = initial_value,
        .flags = shared ? RDNA4N_TIMELINE_CREATE_F_SHARED : 0u,
        .reserved = 0u,
    };
    struct rdna4n_timeline_create_out out;
    memset(&out, 0, sizeof(out));
    size_t out_sz = sizeof(out);
    if (ts->ops.call_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_CREATE,
                            NULL, 0u, &in, sizeof(in),
                            NULL, NULL, &out, &out_sz) != 0) {
        return false;
    }
    if (out_sz != sizeof(out) || out.status != 0u || out.handle == 0u) return false;
    *out_handle = out.handle;
    return true;
}

bool gm_timeline_destroy(gm_timeline_sync_t *ts, uint32_t handle) {
    if (!ts || !ts->capable || handle == 0u) return false;
    const uint64_t sin[1] = { handle };
    return ts->ops.call_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_DESTROY,
                               sin, 1u, NULL, 0u, NULL, NULL, NULL, NULL) == 0;
}

bool gm_timeline_query(gm_timeline_sync_t *ts, uint32_t handle,
                       uint64_t *out_value, uint32_t *out_state_flags) {
    if (out_value) *out_value = 0ull;
    if (out_state_flags) *out_state_flags = 0u;
    if (!ts || !ts->capable || handle == 0u) return false;

    if (!out_state_flags) {
        uint64_t ro_val = 0ull;
        if (gm_timeline_sync_try_read_ro(ts, handle, &ro_val)) {
            atomic_fetch_add_explicit(&ts->ro_query_hits, 1ull, memory_order_relaxed);
            if (out_value) *out_value = ro_val;
            return true;
        }
    }

    const uint64_t sin[1] = { handle };
    uint64_t sout[2] = { 0ull, 0ull };
    uint32_t nsout = 2u;
    if (ts->ops.call_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_QUERY,
                            sin, 1u, NULL, 0u, sout, &nsout, NULL, NULL) != 0 ||
        nsout < 2u) {
        return false;
    }
    if (out_value) *out_value = sout[0];
    if (out_state_flags) *out_state_flags = (uint32_t)sout[1];
    return true;
}

bool gm_timeline_signal(gm_timeline_sync_t *ts, uint32_t handle,
                        uint64_t value, uint64_t *out_new_value) {
    if (!ts || !ts->capable || handle == 0u) return false;
    const uint64_t sin[2] = { handle, value };
    uint64_t sout[1] = { 0ull };
    uint32_t nsout = 1u;
    if (ts->ops.call_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_SIGNAL,
                            sin, 2u, NULL, 0u, sout, &nsout, NULL, NULL) != 0 ||
        nsout < 1u) {
        return false;
    }
    if (out_new_value) *out_new_value = sout[0];
    return true;
}

bool gm_timeline_export(gm_timeline_sync_t *ts, uint32_t handle, uint64_t *out_token) {
    if (out_token) *out_token = 0ull;
    if (!ts || !ts->capable || handle == 0u || !out_token) return false;
    const uint64_t sin[1] = { handle };
    uint64_t sout[1] = { 0ull };
    uint32_t nsout = 1u;
    if (ts->ops.call_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_EXPORT,
                            sin, 1u, NULL, 0u, sout, &nsout, NULL, NULL) != 0 ||
        nsout < 1u || sout[0] == 0ull) {
        return false;
    }
    *out_token = sout[0];
    return true;
}

bool gm_timeline_import(gm_timeline_sync_t *ts, uint64_t token,
                        uint32_t *out_handle, uint64_t *out_value) {
    if (out_handle) *out_handle = 0u;
    if (out_value) *out_value = 0ull;
    if (!ts || !ts->capable || token == 0ull || !out_handle) return false;
    const uint64_t sin[1] = { token };
    uint64_t sout[2] = { 0ull, 0ull };
    uint32_t nsout = 2u;
    if (ts->ops.call_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_IMPORT,
                            sin, 1u, NULL, 0u, sout, &nsout, NULL, NULL) != 0 ||
        nsout < 2u || sout[0] == 0ull) {
        return false;
    }
    *out_handle = (uint32_t)sout[0];
    if (out_value) *out_value = sout[1];
    return true;
}

gm_timeline_wait_rc_t gm_timeline_wait_sync(gm_timeline_sync_t *ts,
                                            uint32_t handle,
                                            uint64_t target_value,
                                            uint64_t timeout_ns,
                                            uint64_t *out_current_value) {
    if (out_current_value) *out_current_value = 0ull;
    if (!ts || !ts->capable || handle == 0u) {
        if (ts) atomic_fetch_add_explicit(&ts->fallback_waits, 1ull, memory_order_relaxed);
        return GM_TL_WAIT_FALLBACK;
    }

    uint64_t ro_val = 0ull;
    if (gm_timeline_sync_try_read_ro(ts, handle, &ro_val) && ro_val >= target_value) {
        atomic_fetch_add_explicit(&ts->ro_query_hits, 1ull, memory_order_relaxed);
        if (out_current_value) *out_current_value = ro_val;
        return GM_TL_WAIT_SATISFIED;
    }

    const bool infinite = (timeout_ns == UINT64_MAX);
    const uint64_t start_ns = gm_tier_now_ns(&ts->ops);
    const uint64_t deadline_ns =
        infinite ? UINT64_MAX :
        (timeout_ns > UINT64_MAX - start_ns ? UINT64_MAX : start_ns + timeout_ns);

    for (;;) {
        uint64_t slice_ns = RDNA4N_WAIT_CAP_NS;
        if (!infinite) {
            const uint64_t now = gm_tier_now_ns(&ts->ops);
            if (timeout_ns == 0ull) {
                slice_ns = 0ull;
            } else if (now >= deadline_ns) {
                return GM_TL_WAIT_TIMEOUT;
            } else {
                const uint64_t rem = deadline_ns - now;
                slice_ns = (rem < RDNA4N_WAIT_CAP_NS) ? rem : RDNA4N_WAIT_CAP_NS;
            }
        }

        struct rdna4n_timeline_wait_in in = {
            .handle = handle,
            .flags = 0u,
            .target_value = target_value,
            .timeout_ns = slice_ns,
            .reserved = 0ull,
        };
        struct rdna4n_timeline_wait_out out;
        memset(&out, 0, sizeof(out));
        size_t out_sz = sizeof(out);

        atomic_fetch_add_explicit(&ts->sync_waits, 1ull, memory_order_relaxed);
        const int rc = ts->ops.call_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_WAIT,
                                           NULL, 0u, &in, sizeof(in),
                                           NULL, NULL, &out, &out_sz);
        if (rc != 0 || out_sz != sizeof(out)) {
            /* Timeout IOReturn (0xe00002d6) or ETIMEDOUT loops until total deadline expires. */
            if ((uint32_t)rc == 0xe00002d6u || rc == -ETIMEDOUT) {
                if (timeout_ns == 0ull || (!infinite && gm_tier_now_ns(&ts->ops) >= deadline_ns)) {
                    return GM_TL_WAIT_TIMEOUT;
                }
                continue;
            }
            if ((uint32_t)rc == 0xe00002ebu || rc == -ECANCELED) {
                return GM_TL_WAIT_POISONED;
            }
            atomic_fetch_add_explicit(&ts->fallback_waits, 1ull, memory_order_relaxed);
            return GM_TL_WAIT_FALLBACK;
        }

        if (out_current_value) *out_current_value = out.current_value;
        if (out.satisfied != 0u || out.current_value >= target_value) {
            return GM_TL_WAIT_SATISFIED;
        }
        if (out.status == 0xe00002ebu) {
            return GM_TL_WAIT_POISONED;
        }
        if (timeout_ns == 0ull || (!infinite && gm_tier_now_ns(&ts->ops) >= deadline_ns)) {
            return GM_TL_WAIT_TIMEOUT;
        }
    }
}

gm_timeline_wait_rc_t gm_timeline_wait_async(gm_timeline_sync_t *ts,
                                             uint32_t handle,
                                             uint64_t target_value,
                                             void (*cb)(void *refcon, int kr, uint64_t value),
                                             void *refcon) {
    if (!ts || !ts->async_capable || handle == 0u || !cb) {
        if (ts) atomic_fetch_add_explicit(&ts->fallback_waits, 1ull, memory_order_relaxed);
        return GM_TL_WAIT_FALLBACK;
    }

    uint64_t ro_val = 0ull;
    if (gm_timeline_sync_try_read_ro(ts, handle, &ro_val) && ro_val >= target_value) {
        atomic_fetch_add_explicit(&ts->ro_query_hits, 1ull, memory_order_relaxed);
        return GM_TL_WAIT_SATISFIED;
    }

    const uint64_t sin[3] = { handle, target_value, 0ull };
    uint64_t sout[1] = { 0ull };
    uint32_t nsout = 1u;
    const int rc = ts->ops.call_async_method(ts->ops.ctx, RDNA4N_SEL_TIMELINE_WAIT_ASYNC,
                                             sin, 3u, sout, &nsout, cb, refcon);
    if (rc != 0) {
        if ((uint32_t)rc == 0xe00002ebu || rc == -ECANCELED) {
            return GM_TL_WAIT_POISONED;
        }
        atomic_fetch_add_explicit(&ts->fallback_waits, 1ull, memory_order_relaxed);
        return GM_TL_WAIT_FALLBACK;
    }
    atomic_fetch_add_explicit(&ts->async_arms, 1ull, memory_order_relaxed);
    return (nsout >= 1u && sout[0] != 0ull) ? GM_TL_WAIT_SATISFIED : GM_TL_WAIT_ARMED;
}

/* ---- VRAM pressure watermarks ---- */

void gm_vram_pressure_init(gm_vram_pressure_state_t *vp) {
    if (!vp) return;
    memset(vp, 0, sizeof(*vp));
    vp->level = RDNA4N_VRAM_PRESSURE_NORMAL;
    vp->allow_shadow_bind = true;
}

void gm_vram_pressure_update(gm_vram_pressure_state_t *vp, const struct rdna4n_info *info) {
    if (!vp) return;
    gm_vram_pressure_init(vp);
    if (!info || (info->flags & RDNA4N_CAP_VRAM_PRESSURE) == 0u) return;

    uint32_t level = info->vram_pressure_level;
    if (level > RDNA4N_VRAM_PRESSURE_CRITICAL) {
        level = RDNA4N_VRAM_PRESSURE_CRITICAL;
    }
    vp->supported         = true;
    vp->level             = level;
    vp->util_permille     = info->vram_pressure_util_permille;
    vp->free_bytes        = info->vram_free_bytes;
    vp->budget_bytes      = info->vram_budget_bytes;
    vp->reap_recycled     = (level >= RDNA4N_VRAM_PRESSURE_WARN);
    vp->shed_caches       = (level >= RDNA4N_VRAM_PRESSURE_CRITICAL);
    vp->allow_shadow_bind = (level < RDNA4N_VRAM_PRESSURE_CRITICAL);
}

/* ---- MES 12.1 UMQ capability & exclusive BAR2 Page >= 1 validator ---- */

void gm_umq_session_init(gm_umq_session_t *u, const gm_grnt_tier_ops_t *ops, uint32_t info_flags) {
    if (!u) return;
    memset(u, 0, sizeof(*u));
    if (ops) u->ops = *ops;
    u->capable = (ops != NULL && ops->call_method != NULL &&
                  (info_flags & RDNA4N_CAP_MES_UMQ) != 0u);
}

bool gm_umq_validate_create_in(const struct rdna4n_umq_create_in *in) {
    if (!in) return false;
    if (in->abi != GARNET_NATIVE_ABI_VERSION) return false;
    if (in->flags != 0u || in->reserved != 0ull) return false;
    if (in->queue_type != RDNA4N_UMQ_TYPE_GFX && in->queue_type != RDNA4N_UMQ_TYPE_COMPUTE) {
        return false;
    }
    if (!gm_umq_is_pow2_u32(in->ring_size_bytes) ||
        in->ring_size_bytes < GM_UMQ_MIN_RING_BYTES ||
        in->ring_size_bytes > GM_UMQ_MAX_RING_BYTES) {
        return false;
    }
    if (!gm_umq_va_valid(in->ring_gpu_va, GM_UMQ_PAGE_BYTES, in->ring_size_bytes)) return false;
    if (!gm_umq_va_valid(in->rptr_gpu_va, 8ull, 8ull)) return false;
    if (!gm_umq_va_valid(in->wptr_gpu_va, 8ull, 8ull)) return false;
    if (in->queue_type == RDNA4N_UMQ_TYPE_COMPUTE && in->eop_gpu_va == 0ull) return false;
    if (in->eop_gpu_va != 0ull &&
        !gm_umq_va_valid(in->eop_gpu_va, GM_UMQ_PAGE_BYTES, GM_UMQ_PAGE_BYTES)) {
        return false;
    }
    return true;
}

bool gm_umq_validate_create_out(const struct rdna4n_umq_create_out *out) {
    if (!out) return false;
    if (out->status != 0u || out->queue_id == 0u) return false;
    /* Zero-trust invariant: BAR2 Page 0 is kernel-private and strictly forbidden. */
    if (out->doorbell_page_index == 0u) return false;
    if (out->map_handle != RDNA4N_MEM_UMQ_DOORBELL_PAGE) return false;
    if (!gm_grnt_map_handle_allowed(out->map_handle)) return false;
    if (out->doorbell_bar2_byte_offset != (uint64_t)out->doorbell_page_index * GM_UMQ_PAGE_BYTES) {
        return false;
    }
    if (out->doorbell_in_page_offset >= GM_UMQ_PAGE_BYTES ||
        (out->doorbell_in_page_offset & 7u) != 0u) {
        return false;
    }
    if (out->doorbell_dword_offset !=
        out->doorbell_page_index * GM_UMQ_PAGE_DWORDS + (out->doorbell_in_page_offset >> 2)) {
        return false;
    }
    return true;
}

bool gm_umq_create(gm_umq_session_t *u, const struct rdna4n_umq_create_in *in, bool map_doorbell) {
    if (!u || !u->capable || u->active || !gm_umq_validate_create_in(in)) return false;

    struct rdna4n_umq_create_out out;
    memset(&out, 0, sizeof(out));
    size_t out_sz = sizeof(out);
    if (u->ops.call_method(u->ops.ctx, RDNA4N_SEL_UMQ_CREATE,
                           NULL, 0u, in, sizeof(*in),
                           NULL, NULL, &out, &out_sz) != 0 ||
        out_sz != sizeof(out)) {
        return false;
    }
    if (!gm_umq_validate_create_out(&out)) {
        if (out.queue_id != 0u) {
            const uint64_t sin[1] = { out.queue_id };
            (void)u->ops.call_method(u->ops.ctx, RDNA4N_SEL_UMQ_DESTROY,
                                     sin, 1u, NULL, 0u, NULL, NULL, NULL, NULL);
        }
        return false;
    }

    void *db_page = NULL;
    size_t db_sz = 0u;
    if (map_doorbell) {
        if (!u->ops.map_memory ||
            u->ops.map_memory(u->ops.ctx, out.map_handle, false, &db_page, &db_sz) != 0 ||
            !db_page || db_sz != GM_UMQ_PAGE_BYTES) {
            if (db_page && u->ops.unmap_memory) {
                (void)u->ops.unmap_memory(u->ops.ctx, out.map_handle, db_page);
            }
            const uint64_t sin[1] = { out.queue_id };
            (void)u->ops.call_method(u->ops.ctx, RDNA4N_SEL_UMQ_DESTROY,
                                     sin, 1u, NULL, 0u, NULL, NULL, NULL, NULL);
            return false;
        }
    }

    u->active = true;
    u->queue_id = out.queue_id;
    u->queue_type = in->queue_type;
    u->doorbell_page_index = out.doorbell_page_index;
    u->doorbell_dword_offset = out.doorbell_dword_offset;
    u->doorbell_bar2_byte_offset = out.doorbell_bar2_byte_offset;
    u->doorbell_in_page_offset = out.doorbell_in_page_offset;
    u->doorbell_page = db_page;
    u->doorbell_size = db_sz;
    return true;
}

void gm_umq_destroy(gm_umq_session_t *u) {
    if (!u || !u->active) return;
    if (u->doorbell_page && u->ops.unmap_memory) {
        (void)u->ops.unmap_memory(u->ops.ctx, RDNA4N_MEM_UMQ_DOORBELL_PAGE, u->doorbell_page);
    }
    if (u->queue_id != 0u && u->ops.call_method) {
        const uint64_t sin[1] = { u->queue_id };
        (void)u->ops.call_method(u->ops.ctx, RDNA4N_SEL_UMQ_DESTROY,
                                 sin, 1u, NULL, 0u, NULL, NULL, NULL, NULL);
    }
    u->active = false;
    u->queue_id = 0u;
    u->doorbell_page_index = 0u;
    u->doorbell_dword_offset = 0u;
    u->doorbell_bar2_byte_offset = 0ull;
    u->doorbell_in_page_offset = 0u;
    u->doorbell_page = NULL;
    u->doorbell_size = 0u;
}
