/*
 * gm_memory_pool.c - Implementation of slab sub-allocator, dedicated
 * DEVICE_LOCAL VRAM counter, fence-ordered deferred retirement, logical heap
 * allocator, MTLHeapTypeAutomatic VRAM vs cached-GTT routing, and NoCopy validation.
 */
#include "gm_memory_pool.h"

/* ---- Logical first-fit heap allocator ---- */

void gm_heap_alloc_init(gm_heap_alloc_t *ha, uint64_t size) {
    if (!ha) return;
    memset(ha, 0, sizeof(*ha));
    ha->size = size;
    ha->next_id = 1ull;
}

void gm_heap_alloc_destroy(gm_heap_alloc_t *ha) {
    if (!ha) return;
    free(ha->spans);
    memset(ha, 0, sizeof(*ha));
}

static bool gm_heap_insert_span(gm_heap_alloc_t *ha, size_t idx, gm_heap_span_t sp) {
    if (ha->count == ha->cap) {
        size_t ncap = ha->cap ? ha->cap * 2u : 16u;
        gm_heap_span_t *ns = (gm_heap_span_t *)realloc(ha->spans, ncap * sizeof(*ns));
        if (!ns) return false;
        ha->spans = ns;
        ha->cap = ncap;
    }
    if (idx < ha->count) {
        memmove(&ha->spans[idx + 1u], &ha->spans[idx], (ha->count - idx) * sizeof(*ha->spans));
    }
    ha->spans[idx] = sp;
    ha->count++;
    ha->used += sp.req_size;
    return true;
}

bool gm_heap_alloc_ext_ex(gm_heap_alloc_t *ha, uint64_t req_size, uint64_t extent,
                          uint64_t align, uint64_t *offset_out, uint64_t *id_out,
                          bool *reused_out) {
    if (reused_out) *reused_out = false;
    if (!ha || req_size == 0ull || extent == 0ull || !gm_is_pow2_u64(align))
        return false;
    if (extent > ha->size) return false;

    uint64_t cursor = 0ull;
    for (size_t i = 0u; i <= ha->count; ++i) {
        uint64_t limit = (i < ha->count) ? ha->spans[i].offset : ha->size;
        uint64_t cand = gm_align_up_u64(cursor, align);
        if (cand == 0ull && cursor != 0ull) return false;
        if (cand <= limit && extent <= limit - cand) {
            gm_heap_span_t sp = {
                .offset = cand,
                .size = extent,
                .req_size = req_size,
                .id = ha->next_id++,
            };
            if (!gm_heap_insert_span(ha, i, sp)) return false;
            const bool reused = (cand < ha->high_water);
            const uint64_t end = cand + extent;
            if (end > ha->high_water) ha->high_water = end;
            if (offset_out) *offset_out = cand;
            if (id_out) *id_out = sp.id;
            if (reused_out) *reused_out = reused;
            return true;
        }
        if (i < ha->count) {
            uint64_t end = ha->spans[i].offset + ha->spans[i].size;
            if (end > cursor) cursor = end;
        }
    }
    return false;
}

bool gm_heap_alloc_ext(gm_heap_alloc_t *ha, uint64_t req_size, uint64_t extent,
                       uint64_t align, uint64_t *offset_out, uint64_t *id_out) {
    return gm_heap_alloc_ext_ex(ha, req_size, extent, align, offset_out, id_out, NULL);
}

bool gm_heap_alloc_at(gm_heap_alloc_t *ha, uint64_t offset, uint64_t req_size,
                      uint64_t extent, uint64_t align, uint64_t *id_out) {
    if (!ha || req_size == 0ull || extent == 0ull || !gm_is_pow2_u64(align))
        return false;
    if ((offset & (align - 1ull)) != 0ull) return false;
    if (offset > ha->size || extent > ha->size - offset) return false;
    uint64_t end = offset + extent;

    size_t insert_at = 0u;
    for (size_t i = 0u; i < ha->count; ++i) {
        uint64_t s0 = ha->spans[i].offset;
        uint64_t s1 = s0 + ha->spans[i].size;
        if (s1 <= offset) {
            insert_at = i + 1u;
            continue;
        }
        if (s0 < end) return false; /* Overlap with existing live span. */
        break;
    }

    gm_heap_span_t sp = {
        .offset = offset,
        .size = extent,
        .req_size = req_size,
        .id = ha->next_id++,
    };
    if (!gm_heap_insert_span(ha, insert_at, sp)) return false;
    if (end > ha->high_water) ha->high_water = end;
    if (id_out) *id_out = sp.id;
    return true;
}

bool gm_heap_alloc_free(gm_heap_alloc_t *ha, uint64_t id) {
    if (!ha || id == 0ull) return false;
    for (size_t i = 0u; i < ha->count; ++i) {
        if (ha->spans[i].id == id) {
            ha->used -= ha->spans[i].req_size;
            if (i + 1u < ha->count) {
                memmove(&ha->spans[i], &ha->spans[i + 1u],
                        (ha->count - i - 1u) * sizeof(*ha->spans));
            }
            ha->count--;
            return true;
        }
    }
    return false;
}

void gm_heap_alloc_reset_high_water(gm_heap_alloc_t *ha) {
    if (!ha) return;
    ha->high_water = 0ull;
}

void gm_heap_alias_gate_init(gm_heap_alias_gate_t *g) {
    if (!g) return;
    atomic_init(&g->use_refs, 0u);
    g->deferred_ids = NULL;
    g->deferred_count = 0u;
    g->deferred_cap = 0u;
}

void gm_heap_alias_gate_destroy(gm_heap_alias_gate_t *g) {
    if (!g) return;
    free(g->deferred_ids);
    g->deferred_ids = NULL;
    g->deferred_count = 0u;
    g->deferred_cap = 0u;
    atomic_store_explicit(&g->use_refs, 0u, memory_order_relaxed);
}

void gm_heap_alias_gate_acquire(gm_heap_alias_gate_t *g) {
    if (!g) return;
    atomic_fetch_add_explicit(&g->use_refs, 1u, memory_order_seq_cst);
}

bool gm_heap_alias_gate_release_begin(gm_heap_alias_gate_t *g) {
    if (!g) return false;
    uint32_t prev = atomic_fetch_sub_explicit(&g->use_refs, 1u, memory_order_seq_cst);
    return prev == 1u;
}

bool gm_heap_alias_gate_try_defer_locked(gm_heap_alias_gate_t *g, uint64_t alloc_id) {
    if (!g || alloc_id == 0ull) return false;
    if (atomic_load_explicit(&g->use_refs, memory_order_seq_cst) == 0u) return false;
    if (g->deferred_count == g->deferred_cap) {
        size_t ncap = g->deferred_cap ? (g->deferred_cap * 2u) : 16u;
        uint64_t *nids = (uint64_t *)realloc(g->deferred_ids, ncap * sizeof(*nids));
        if (!nids) return true; /* Fail closed: never free span prematurely under OOM. */
        g->deferred_ids = nids;
        g->deferred_cap = ncap;
    }
    g->deferred_ids[g->deferred_count++] = alloc_id;
    return true;
}

bool gm_heap_alias_gate_take_deferred_locked(gm_heap_alias_gate_t *g,
                                             uint64_t **ids_out, size_t *count_out) {
    if (ids_out) *ids_out = NULL;
    if (count_out) *count_out = 0u;
    if (!g || g->deferred_count == 0u) return false;
    if (atomic_load_explicit(&g->use_refs, memory_order_seq_cst) != 0u) return false;
    if (ids_out) *ids_out = g->deferred_ids;
    if (count_out) *count_out = g->deferred_count;
    g->deferred_ids = NULL;
    g->deferred_count = 0u;
    g->deferred_cap = 0u;
    return true;
}

uint64_t gm_heap_alloc_max_avail(const gm_heap_alloc_t *ha, uint64_t align) {
    if (!ha || !gm_is_pow2_u64(align)) return 0ull;
    uint64_t best = 0ull;
    uint64_t cursor = 0ull;
    for (size_t i = 0u; i <= ha->count; ++i) {
        uint64_t limit = (i < ha->count) ? ha->spans[i].offset : ha->size;
        uint64_t cand = gm_align_up_u64(cursor, align);
        if ((cand != 0ull || cursor == 0ull) && cand < limit) {
            uint64_t gap = limit - cand;
            if (gap > best) best = gap;
        }
        if (i < ha->count) {
            uint64_t end = ha->spans[i].offset + ha->spans[i].size;
            if (end > cursor) cursor = end;
        }
    }
    return best;
}

bool gm_heap_query_extent(uint64_t mr_size, uint64_t mr_align, uint64_t gran,
                          int host_import, uint64_t host_align,
                          uint64_t *size_out, uint64_t *align_out) {
    if (mr_size == 0ull || !gm_is_pow2_u64(mr_align) || !gm_is_pow2_u64(gran))
        return false;
    uint64_t al = mr_align > gran ? mr_align : gran;
    if (host_import) {
        if (!gm_is_pow2_u64(host_align)) return false;
        if (host_align > al) al = host_align;
    }
    uint64_t sz = gm_align_up_u64(mr_size, al);
    if (sz == 0ull) return false;
    if (size_out) *size_out = sz;
    if (align_out) *align_out = al;
    return true;
}

bool gm_heap_buffer_query_fast(uint64_t length, uint64_t min_align, uint64_t gran,
                               uint64_t *size_out, uint64_t *align_out) {
    if (length == 0ull || !gm_is_pow2_u64(min_align) || !gm_is_pow2_u64(gran))
        return false;
    uint64_t mr_sz = gm_align_up_u64(length, min_align);
    if (mr_sz == 0ull) return false;
    return gm_heap_query_extent(mr_sz, min_align, gran, 0, 1ull, size_out, align_out);
}

/* ---- Memory Pool ---- */

void gm_memory_pool_init(gm_memory_pool_t *p, gm_vk_device_t *vkd, uint64_t recycle_cap) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
    p->vkd = vkd;
    p->recycle_cap_bytes = recycle_cap ? recycle_cap : GM_POOL_RECYCLE_CAP_DEFAULT;
    p->gtt_recycle_cap_bytes = p->recycle_cap_bytes < GM_POOL_GTT_RECYCLE_CAP_DEFAULT
        ? p->recycle_cap_bytes : GM_POOL_GTT_RECYCLE_CAP_DEFAULT;
    gm_mutex_init(&p->pool_mu, GM_LOCK_RANK_POOL, "pool_mu");
    pthread_mutex_init(&p->serial_mu, NULL);
    atomic_init(&p->alloc_total, 0ull);
    atomic_init(&p->vram_alloc_total, 0ull);
    atomic_init(&p->heap_reserved, 0ull);
    atomic_init(&p->submitted_serial, 0ull);
    atomic_init(&p->completed_serial, 0ull);
    atomic_init(&p->active_encode_cbs, 0u);
    atomic_init(&p->abandoned_encode_watermark, 0ull);
}

void gm_memory_pool_set_poll_extra(gm_memory_pool_t *p, gm_pool_poll_fn fn, void *ctx) {
    if (!p) return;
    p->poll_extra_fn = fn;
    p->poll_extra_ctx = ctx;
}

void gm_memory_pool_set_oom_flush(gm_memory_pool_t *p, gm_pool_oom_flush_fn fn, void *ctx) {
    if (!p) return;
    p->oom_flush_fn = fn;
    p->oom_flush_ctx = ctx;
}

/* Invoke optional external serial poller (e.g. async-zero fences) only when caller holds no
 * ranked gm_mutex_t so callbacks ordered outside GM_LOCK_RANK_QUEUE never invert lock order. */
static inline void gm_pool_poll_extra_unlocked(gm_memory_pool_t *p) {
    if (p && p->poll_extra_fn && gm_lock_tls()->depth == 0u) {
        p->poll_extra_fn(p->poll_extra_ctx);
    }
}

typedef struct {
    VkImageView    view;
    VkImage        img;
    VkBuffer       buf;
    VkDeviceMemory mem;
    void          *mapped;
} gm_vk_destroy_entry_t;

typedef struct {
    gm_vk_destroy_entry_t  inline_buf[32];
    gm_vk_destroy_entry_t *heap_buf;
    size_t                 count;
    size_t                 cap;
} gm_vk_destroy_list_t;

static void gm_vk_destroy_list_push(gm_vk_destroy_list_t *dl, gm_vk_destroy_entry_t e) {
    if (!dl) return;
    if (e.view == VK_NULL_HANDLE && e.img == VK_NULL_HANDLE &&
        e.buf == VK_NULL_HANDLE && e.mem == VK_NULL_HANDLE) {
        return;
    }
    if (dl->count < 32u && !dl->heap_buf) {
        dl->inline_buf[dl->count++] = e;
        return;
    }
    if (dl->count >= dl->cap) {
        size_t nc = dl->cap ? dl->cap * 2u : 64u;
        gm_vk_destroy_entry_t *nb = (gm_vk_destroy_entry_t *)malloc(nc * sizeof(*nb));
        if (!nb) return;
        if (dl->heap_buf) {
            memcpy(nb, dl->heap_buf, dl->count * sizeof(*nb));
            free(dl->heap_buf);
        } else {
            memcpy(nb, dl->inline_buf, dl->count * sizeof(*nb));
        }
        dl->heap_buf = nb;
        dl->cap = nc;
    }
    dl->heap_buf[dl->count++] = e;
}

static void gm_vk_destroy_entry_exec(gm_vk_device_t *vkd, const gm_vk_destroy_entry_t *e) {
    if (!vkd || !e) return;
    if (e->view != VK_NULL_HANDLE && vkd->vk.destroy_image_view)
        vkd->vk.destroy_image_view(vkd->dev, e->view, NULL);
    if (e->img != VK_NULL_HANDLE && vkd->vk.destroy_image)
        vkd->vk.destroy_image(vkd->dev, e->img, NULL);
    if (e->buf != VK_NULL_HANDLE && vkd->vk.destroy_buffer)
        vkd->vk.destroy_buffer(vkd->dev, e->buf, NULL);
    if (e->mem != VK_NULL_HANDLE) {
        if (e->mapped && vkd->vk.unmap_memory)
            vkd->vk.unmap_memory(vkd->dev, e->mem);
        if (vkd->vk.free_memory)
            vkd->vk.free_memory(vkd->dev, e->mem, NULL);
    }
}

static void gm_vk_destroy_list_run(gm_vk_device_t *vkd, gm_vk_destroy_list_t *dl) {
    if (!dl || dl->count == 0u) return;
    gm_vk_destroy_entry_t *arr = dl->heap_buf ? dl->heap_buf : dl->inline_buf;
    for (size_t i = 0u; i < dl->count; ++i) {
        gm_vk_destroy_entry_exec(vkd, &arr[i]);
    }
    free(dl->heap_buf);
    dl->heap_buf = NULL;
    dl->count = 0u;
    dl->cap = 0u;
}

static void gm_pool_collect_vk_mem(gm_memory_pool_t *p, VkDeviceMemory mem,
                                   uint64_t size, bool is_device_local, void *mapped,
                                   gm_vk_destroy_list_t *dl) {
    if (!p || mem == VK_NULL_HANDLE) return;
    if (is_device_local)
        atomic_fetch_sub_explicit(&p->vram_alloc_total, size, memory_order_acq_rel);
    gm_vk_destroy_entry_t e = { .mem = mem, .mapped = mapped };
    if (dl) gm_vk_destroy_list_push(dl, e);
    else gm_vk_destroy_entry_exec(p->vkd, &e);
}

typedef struct {
    gm_retire_cb_fn cb;
    void           *ctx;
} gm_retire_cb_entry_t;

typedef struct {
    gm_retire_cb_entry_t  inline_buf[16];
    gm_retire_cb_entry_t *heap_buf;
    size_t                count;
    size_t                cap;
} gm_retire_cb_list_t;

static void gm_retire_cb_list_push(gm_retire_cb_list_t *l, gm_retire_cb_fn cb, void *ctx) {
    if (!l || !cb) return;
    if (l->count < 16u && !l->heap_buf) {
        l->inline_buf[l->count++] = (gm_retire_cb_entry_t){ .cb = cb, .ctx = ctx };
        return;
    }
    if (l->count >= l->cap) {
        size_t nc = l->cap ? l->cap * 2u : 32u;
        gm_retire_cb_entry_t *nb = (gm_retire_cb_entry_t *)malloc(nc * sizeof(*nb));
        if (!nb) return;
        if (l->heap_buf) {
            memcpy(nb, l->heap_buf, l->count * sizeof(*nb));
            free(l->heap_buf);
        } else {
            memcpy(nb, l->inline_buf, l->count * sizeof(*nb));
        }
        l->heap_buf = nb;
        l->cap = nc;
    }
    l->heap_buf[l->count++] = (gm_retire_cb_entry_t){ .cb = cb, .ctx = ctx };
}

static void gm_retire_cb_list_run(gm_retire_cb_list_t *l) {
    if (!l || l->count == 0u) return;
    gm_retire_cb_entry_t *arr = l->heap_buf ? l->heap_buf : l->inline_buf;
    for (size_t i = 0u; i < l->count; ++i) {
        if (arr[i].cb) arr[i].cb(arr[i].ctx);
    }
    free(l->heap_buf);
    l->heap_buf = NULL;
    l->count = 0u;
    l->cap = 0u;
}

static void gm_pool_collect_retire_item(gm_memory_pool_t *p, const gm_retire_item_t *it,
                                        gm_vk_destroy_list_t *dl, gm_retire_cb_list_t *cbs) {
    if (!p || !it) return;
    if (it->mem != VK_NULL_HANDLE && it->is_device_local)
        atomic_fetch_sub_explicit(&p->vram_alloc_total, it->size, memory_order_acq_rel);
    gm_vk_destroy_entry_t e = {
        .view = it->view,
        .img = it->img,
        .buf = it->buf,
        .mem = it->mem,
        .mapped = NULL,
    };
    if (dl) gm_vk_destroy_list_push(dl, e);
    else gm_vk_destroy_entry_exec(p->vkd, &e);
    if (it->cb) {
        if (cbs) gm_retire_cb_list_push(cbs, it->cb, it->cb_ctx);
        else it->cb(it->cb_ctx);
    }
}

static void gm_slab_release_span_locked(gm_slab_t *s, uint64_t offset, uint64_t size) {
    if (!s || !s->active) return;
    for (size_t i = 0u; i < s->suballoc.count; ++i) {
        if (s->suballoc.spans[i].offset == offset && s->suballoc.spans[i].size == size) {
            gm_heap_alloc_free(&s->suballoc, s->suballoc.spans[i].id);
            break;
        }
    }
    if (s->live_subs > 0u) s->live_subs--;
}

void gm_memory_pool_destroy(gm_memory_pool_t *p) {
    if (!p) return;
    gm_vk_destroy_list_t dlist = { 0 };
    gm_retire_cb_list_t cbs = { 0 };
    gm_mutex_lock(&p->pool_mu);
    for (size_t i = 0u; i < p->nretired; ++i) {
        gm_pool_collect_retire_item(p, &p->retired[i], &dlist, &cbs);
    }
    free(p->retired);
    p->retired = NULL;
    p->nretired = 0u;
    p->retire_cap = 0u;
    p->retire_backlog_bytes = 0ull;

    free(p->slab_deferred);
    p->slab_deferred = NULL;
    p->nslab_deferred = 0u;
    p->slab_deferred_cap = 0u;

    for (size_t i = 0u; i < p->nrecycled; ++i) {
        gm_pool_collect_vk_mem(p, p->recycled[i].mem, p->recycled[i].size,
                               p->recycled[i].is_device_local, p->recycled[i].mapped, &dlist);
    }
    free(p->recycled);
    p->recycled = NULL;
    p->nrecycled = 0u;
    p->recycle_bytes = 0ull;
    p->gtt_recycle_bytes = 0ull;

    for (size_t i = 0u; i < p->nslabs; ++i) {
        if (p->slabs[i].active) {
            gm_pool_collect_vk_mem(p, p->slabs[i].mem, p->slabs[i].size,
                                   p->slabs[i].is_device_local, p->slabs[i].mapped, &dlist);
            gm_heap_alloc_destroy(&p->slabs[i].suballoc);
        }
    }
    free(p->slabs);
    p->slabs = NULL;
    p->nslabs = 0u;
    gm_mutex_unlock(&p->pool_mu);

    pthread_mutex_lock(&p->serial_mu);
    free(p->active_heap);
    p->active_heap = NULL;
    p->nactive = 0u;
    p->active_cap = 0u;
    p->min_active_serial = 0ull;
    pthread_mutex_unlock(&p->serial_mu);

    gm_vk_destroy_list_run(p->vkd, &dlist);
    gm_retire_cb_list_run(&cbs);
    pthread_mutex_destroy(&p->serial_mu);
    gm_mutex_destroy(&p->pool_mu);
}

static void gm_pool_advance_completed_locked(gm_memory_pool_t *p) {
    uint64_t watermark = p->max_completed_serial;
    if (p->nactive > 0u) {
        watermark = (p->min_active_serial > 0ull) ? (p->min_active_serial - 1ull) : 0ull;
    }
    uint64_t cur = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    while (watermark > cur) {
        if (atomic_compare_exchange_weak_explicit(&p->completed_serial, &cur, watermark,
                                                  memory_order_acq_rel, memory_order_acquire))
            break;
    }
}

uint64_t gm_memory_pool_next_serial(gm_memory_pool_t *p) {
    if (!p) return 0ull;
    pthread_mutex_lock(&p->serial_mu);
    uint64_t ser = atomic_fetch_add_explicit(&p->submitted_serial, 1ull, memory_order_seq_cst) + 1ull;
    if (p->active_heap) {
        if (p->nactive == p->active_cap) {
            size_t nc = p->active_cap * 2u;
            uint64_t *na = (uint64_t *)realloc(p->active_heap, nc * sizeof(*na));
            if (na) {
                p->active_heap = na;
                p->active_cap = nc;
            }
        }
        if (p->nactive < p->active_cap) p->active_heap[p->nactive++] = ser;
    } else if (p->nactive < 64u) {
        p->active_inline[p->nactive++] = ser;
    } else {
        size_t nc = 128u;
        uint64_t *na = (uint64_t *)malloc(nc * sizeof(*na));
        if (na) {
            memcpy(na, p->active_inline, p->nactive * sizeof(*na));
            p->active_heap = na;
            p->active_cap = nc;
            p->active_heap[p->nactive++] = ser;
        }
    }
    if (p->nactive == 1u || ser < p->min_active_serial) {
        p->min_active_serial = ser;
    }
    pthread_mutex_unlock(&p->serial_mu);
    return ser;
}

void gm_memory_pool_complete_serial(gm_memory_pool_t *p, uint64_t completed) {
    if (!p || completed == 0ull) return;
    pthread_mutex_lock(&p->serial_mu);
    if (completed > p->max_completed_serial)
        p->max_completed_serial = completed;
    uint64_t *arr = p->active_heap ? p->active_heap : p->active_inline;
    bool removed = false;
    for (size_t i = 0u; i < p->nactive; ++i) {
        if (arr[i] == completed) {
            arr[i] = arr[p->nactive - 1u];
            p->nactive--;
            removed = true;
            break;
        }
    }
    if (p->nactive == 0u) {
        p->min_active_serial = 0ull;
    } else if (removed && completed == p->min_active_serial) {
        uint64_t min_s = arr[0];
        for (size_t i = 1u; i < p->nactive; ++i) {
            if (arr[i] < min_s) min_s = arr[i];
        }
        p->min_active_serial = min_s;
    }
    gm_pool_advance_completed_locked(p);
    pthread_mutex_unlock(&p->serial_mu);
}

static void gm_memory_pool_complete_all_up_to(gm_memory_pool_t *p, uint64_t up_to) {
    if (!p || up_to == 0ull) return;
    pthread_mutex_lock(&p->serial_mu);
    if (up_to > p->max_completed_serial)
        p->max_completed_serial = up_to;
    uint64_t *arr = p->active_heap ? p->active_heap : p->active_inline;
    size_t keep = 0u;
    uint64_t min_s = 0ull;
    for (size_t i = 0u; i < p->nactive; ++i) {
        if (arr[i] > up_to) {
            if (keep == 0u || arr[i] < min_s) min_s = arr[i];
            arr[keep++] = arr[i];
        }
    }
    p->nactive = keep;
    p->min_active_serial = min_s;
    gm_pool_advance_completed_locked(p);
    pthread_mutex_unlock(&p->serial_mu);
}

void gm_memory_pool_encode_cb_begin(gm_memory_pool_t *p) {
    if (!p) return;
    atomic_fetch_add_explicit(&p->active_encode_cbs, 1u, memory_order_seq_cst);
}

void gm_memory_pool_encode_cb_end(gm_memory_pool_t *p, bool abandoned) {
    if (!p) return;
    if (abandoned) {
        const uint32_t enc = atomic_load_explicit(&p->active_encode_cbs, memory_order_seq_cst);
        const uint64_t sub = atomic_load_explicit(&p->submitted_serial, memory_order_seq_cst);
        const uint64_t cand = sub + (uint64_t)enc;
        uint64_t cur_wm = atomic_load_explicit(&p->abandoned_encode_watermark, memory_order_seq_cst);
        while (cand > cur_wm) {
            if (atomic_compare_exchange_weak_explicit(&p->abandoned_encode_watermark, &cur_wm, cand,
                                                      memory_order_seq_cst, memory_order_seq_cst)) {
                break;
            }
        }
    }
    uint32_t cur = atomic_load_explicit(&p->active_encode_cbs, memory_order_seq_cst);
    while (cur > 0u) {
        if (atomic_compare_exchange_weak_explicit(&p->active_encode_cbs, &cur, cur - 1u,
                                                  memory_order_seq_cst, memory_order_seq_cst)) {
            break;
        }
    }
}

uint64_t gm_memory_pool_retire_serial(const gm_memory_pool_t *p) {
    if (!p) return 0ull;
    /* Load active_encode_cbs BEFORE submitted_serial with seq_cst so a committing CB
     * (which increments submitted_serial BEFORE decrementing active_encode_cbs) is
     * always covered by sub + enc. */
    const uint32_t enc = atomic_load_explicit(&p->active_encode_cbs, memory_order_seq_cst);
    const uint64_t sub = atomic_load_explicit(&p->submitted_serial, memory_order_seq_cst);
    return sub + (uint64_t)enc;
}

uint64_t gm_memory_pool_idle_reap_limit(const gm_memory_pool_t *p, uint64_t completed) {
    if (!p) return completed;
    const uint64_t sub1 = atomic_load_explicit(&p->submitted_serial, memory_order_seq_cst);
    const uint32_t enc  = atomic_load_explicit(&p->active_encode_cbs, memory_order_seq_cst);
    const uint64_t sub2 = atomic_load_explicit(&p->submitted_serial, memory_order_seq_cst);
    if (enc == 0u && sub1 == sub2 && completed >= sub2) {
        const uint64_t wm = atomic_load_explicit(&p->abandoned_encode_watermark, memory_order_seq_cst);
        if (wm > completed) return wm;
    }
    return completed;
}

void gm_bar0_wc_flush_after_memset(gm_vk_device_t *vkd, void *bar0_ptr, size_t size) {
    gm_wc_sfence();
    if (bar0_ptr && size >= sizeof(uint32_t)) {
        volatile uint32_t *p32 = (volatile uint32_t *)bar0_ptr;
        uint32_t drain = *p32;
        (void)drain;
    }
    atomic_thread_fence(memory_order_seq_cst);
    if (vkd) (void)gm_vk_note_hic_host_write(vkd);
}

void gm_memory_pool_account_logical(gm_memory_pool_t *p, int64_t delta_bytes) {
    if (!p || delta_bytes == 0) return;
    if (delta_bytes > 0) {
        atomic_fetch_add_explicit(&p->alloc_total, (uint64_t)delta_bytes, memory_order_acq_rel);
    } else {
        uint64_t sub = (uint64_t)(-delta_bytes);
        uint64_t cur = atomic_load_explicit(&p->alloc_total, memory_order_acquire);
        for (;;) {
            uint64_t next = (cur >= sub) ? (cur - sub) : 0ull;
            if (atomic_compare_exchange_weak_explicit(&p->alloc_total, &cur, next,
                                                      memory_order_acq_rel, memory_order_acquire))
                break;
        }
    }
}

void gm_memory_pool_account_vram(gm_memory_pool_t *p, int64_t delta_bytes) {
    if (!p || delta_bytes == 0) return;
    if (delta_bytes > 0)
        atomic_fetch_add_explicit(&p->vram_alloc_total, (uint64_t)delta_bytes, memory_order_acq_rel);
    else
        atomic_fetch_sub_explicit(&p->vram_alloc_total, (uint64_t)(-delta_bytes), memory_order_acq_rel);
}

static bool gm_mem_type_is_device_local(const gm_vk_device_t *vkd, uint32_t mem_type) {
    if (!vkd || mem_type >= vkd->mem_props.memoryTypeCount) return false;
    return (vkd->mem_props.memoryTypes[mem_type].propertyFlags &
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u;
}

static void gm_pool_reap_locked(gm_memory_pool_t *p, uint64_t completed, uint64_t now_ns,
                                gm_vk_destroy_list_t *dl, gm_retire_cb_list_t *cbs) {
    completed = gm_memory_pool_idle_reap_limit(p, completed);
    /* 0. Reclaim completed per-span deferred slab frees (without stalling whole slabs). */
    size_t keep_sd = 0u;
    for (size_t i = 0u; i < p->nslab_deferred; ++i) {
        gm_slab_deferred_free_t *sd = &p->slab_deferred[i];
        if (sd->retire_serial <= completed) {
            if (sd->slab_idx < p->nslabs && p->slabs[sd->slab_idx].active) {
                gm_slab_release_span_locked(&p->slabs[sd->slab_idx], sd->offset, sd->size);
            }
        } else {
            p->slab_deferred[keep_sd++] = *sd;
        }
    }
    p->nslab_deferred = keep_sd;

    /* 1. Drain completed deferred buffer/image/view/memory/callback retirements.
     * When cbs == NULL (caller holds an outer ranked lock), defer callback-bearing
     * items to the next top-level reap so arbitrary callbacks never invert lock order. */
    size_t keep = 0u;
    for (size_t i = 0u; i < p->nretired; ++i) {
        if (p->retired[i].retire_serial <= completed &&
            (cbs != NULL || p->retired[i].cb == NULL)) {
            gm_pool_collect_retire_item(p, &p->retired[i], dl, cbs);
            if (p->retire_backlog_bytes >= p->retired[i].size)
                p->retire_backlog_bytes -= p->retired[i].size;
            else
                p->retire_backlog_bytes = 0ull;
        } else {
            p->retired[keep++] = p->retired[i];
        }
    }
    p->nretired = keep;

    /* 2. Release idle recycled standalone blocks past GM_POOL_IDLE_RELEASE_NS. */
    keep = 0u;
    for (size_t i = 0u; i < p->nrecycled; ++i) {
        bool expired = (p->recycled[i].ready_serial <= completed &&
                        now_ns > p->recycled[i].freed_ns &&
                        (now_ns - p->recycled[i].freed_ns) >= GM_POOL_IDLE_RELEASE_NS);
        if (expired) {
            if (p->recycle_bytes >= p->recycled[i].size)
                p->recycle_bytes -= p->recycled[i].size;
            else
                p->recycle_bytes = 0ull;
            if (!p->recycled[i].is_device_local) {
                if (p->gtt_recycle_bytes >= p->recycled[i].size)
                    p->gtt_recycle_bytes -= p->recycled[i].size;
                else
                    p->gtt_recycle_bytes = 0ull;
            }
            gm_pool_collect_vk_mem(p, p->recycled[i].mem, p->recycled[i].size,
                                   p->recycled[i].is_device_local, p->recycled[i].mapped, dl);
        } else {
            p->recycled[keep++] = p->recycled[i];
        }
    }
    p->nrecycled = keep;

    /* 3. Release completely empty slabs past GM_POOL_IDLE_RELEASE_NS. */
    for (size_t i = 0u; i < p->nslabs; ++i) {
        gm_slab_t *s = &p->slabs[i];
        if (!s->active || s->live_subs != 0u) continue;
        if (s->ready_serial <= completed &&
            now_ns > s->last_used_ns &&
            (now_ns - s->last_used_ns) >= GM_POOL_IDLE_RELEASE_NS) {
            gm_pool_collect_vk_mem(p, s->mem, s->size, s->is_device_local, s->mapped, dl);
            gm_heap_alloc_destroy(&s->suballoc);
            memset(s, 0, sizeof(*s));
        }
    }
}

static bool gm_pool_flush_ready_locked(gm_memory_pool_t *p, uint64_t completed,
                                       gm_vk_destroy_list_t *dl, gm_retire_cb_list_t *cbs) {
    completed = gm_memory_pool_idle_reap_limit(p, completed);
    bool freed_any = false;
    size_t keep_sd = 0u;
    for (size_t i = 0u; i < p->nslab_deferred; ++i) {
        gm_slab_deferred_free_t *sd = &p->slab_deferred[i];
        if (sd->retire_serial <= completed) {
            if (sd->slab_idx < p->nslabs && p->slabs[sd->slab_idx].active) {
                gm_slab_release_span_locked(&p->slabs[sd->slab_idx], sd->offset, sd->size);
                freed_any = true;
            }
        } else {
            p->slab_deferred[keep_sd++] = *sd;
        }
    }
    p->nslab_deferred = keep_sd;

    size_t keep = 0u;
    for (size_t i = 0u; i < p->nretired; ++i) {
        if (p->retired[i].retire_serial <= completed &&
            (cbs != NULL || p->retired[i].cb == NULL)) {
            gm_pool_collect_retire_item(p, &p->retired[i], dl, cbs);
            if (p->retire_backlog_bytes >= p->retired[i].size)
                p->retire_backlog_bytes -= p->retired[i].size;
            else
                p->retire_backlog_bytes = 0ull;
            freed_any = true;
        } else {
            p->retired[keep++] = p->retired[i];
        }
    }
    p->nretired = keep;

    keep = 0u;
    for (size_t i = 0u; i < p->nrecycled; ++i) {
        if (p->recycled[i].ready_serial <= completed) {
            if (p->recycle_bytes >= p->recycled[i].size)
                p->recycle_bytes -= p->recycled[i].size;
            else
                p->recycle_bytes = 0ull;
            if (!p->recycled[i].is_device_local) {
                if (p->gtt_recycle_bytes >= p->recycled[i].size)
                    p->gtt_recycle_bytes -= p->recycled[i].size;
                else
                    p->gtt_recycle_bytes = 0ull;
            }
            gm_pool_collect_vk_mem(p, p->recycled[i].mem, p->recycled[i].size,
                                   p->recycled[i].is_device_local, p->recycled[i].mapped, dl);
            freed_any = true;
        } else {
            p->recycled[keep++] = p->recycled[i];
        }
    }
    p->nrecycled = keep;

    for (size_t i = 0u; i < p->nslabs; ++i) {
        gm_slab_t *s = &p->slabs[i];
        if (!s->active || s->live_subs != 0u || s->ready_serial > completed) continue;
        gm_pool_collect_vk_mem(p, s->mem, s->size, s->is_device_local, s->mapped, dl);
        gm_heap_alloc_destroy(&s->suballoc);
        memset(s, 0, sizeof(*s));
        freed_any = true;
    }
    return freed_any;
}

void gm_memory_pool_reap(gm_memory_pool_t *p, uint64_t completed_serial, uint64_t now_ns) {
    if (!p) return;
    gm_pool_poll_extra_unlocked(p);
    gm_memory_pool_complete_serial(p, completed_serial);
    const bool can_run_cbs = (gm_lock_tls()->depth == 0u);
    gm_vk_destroy_list_t dlist = { 0 };
    gm_retire_cb_list_t cbs = { 0 };
    gm_mutex_lock(&p->pool_mu);
    gm_pool_reap_locked(p, atomic_load_explicit(&p->completed_serial, memory_order_acquire),
                        now_ns, &dlist, can_run_cbs ? &cbs : NULL);
    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &dlist);
    gm_retire_cb_list_run(&cbs);
}

bool gm_memory_pool_oom_reclaim_ready(gm_memory_pool_t *p, uint32_t mem_type, bool is_dev_local) {
    if (!p || !p->vkd) return false;
    const bool can_run_cbs = (gm_lock_tls()->depth == 0u);
    gm_vk_destroy_list_t oom_dl = { 0 };
    gm_retire_cb_list_t oom_cbs = { 0 };

    gm_pool_poll_extra_unlocked(p);
    uint64_t cur_comp = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    gm_mutex_lock(&p->pool_mu);
    bool freed_ready = gm_pool_flush_ready_locked(p, cur_comp, &oom_dl,
                                                  can_run_cbs ? &oom_cbs : NULL);
    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &oom_dl);
    gm_retire_cb_list_run(&oom_cbs);
    if (can_run_cbs && p->oom_flush_fn) {
        if (p->oom_flush_fn(p->oom_flush_ctx, mem_type, is_dev_local))
            freed_ready = true;
    }
    return freed_ready;
}

bool gm_memory_pool_oom_wait_idle(gm_memory_pool_t *p, uint32_t mem_type, bool is_dev_local) {
    if (!p || !p->vkd || gm_vk_is_quarantined(p->vkd))
        return false;
    if (gm_lock_tls()->depth != 0u) return false;

    const gm_vk_dispatch_t *vk = &p->vkd->vk;
    const bool can_fence_drain =
        vk->create_fence && vk->destroy_fence && vk->queue_submit && vk->wait_for_fences &&
        p->vkd->gfx_q != VK_NULL_HANDLE;
    if (!can_fence_drain && (p->vkd->is_ws || !vk->device_wait_idle))
        return false;

    gm_mutex_lock(&p->pool_mu);
    bool has_pending = (p->nretired > 0u || p->nrecycled > 0u || p->nslab_deferred > 0u);
    gm_mutex_unlock(&p->pool_mu);
    if (!has_pending && p->oom_flush_fn) {
        uint64_t sub_cur = atomic_load_explicit(&p->submitted_serial, memory_order_acquire);
        uint64_t comp_cur = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
        if (sub_cur > comp_cur) has_pending = true;
    }
    if (!has_pending) return false;

    uint64_t sub = 0ull;
    VkResult wr = VK_SUCCESS;
    if (can_fence_drain) {
        VkQueue queues[3];
        VkFence fences[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
        uint32_t nq = 0u;
        queues[nq++] = p->vkd->gfx_q;
        if (p->vkd->async_compute_on && p->vkd->compute_q != VK_NULL_HANDLE &&
            p->vkd->compute_q != p->vkd->gfx_q) {
            queues[nq++] = p->vkd->compute_q;
        }
        if (p->vkd->async_transfer_on && p->vkd->transfer_q != VK_NULL_HANDLE &&
            p->vkd->transfer_q != p->vkd->gfx_q &&
            p->vkd->transfer_q != p->vkd->compute_q) {
            queues[nq++] = p->vkd->transfer_q;
        }

        VkFenceCreateInfo fi = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        for (uint32_t i = 0u; i < nq; ++i) {
            if (vk->create_fence(p->vkd->dev, &fi, NULL, &fences[i]) != VK_SUCCESS) {
                for (uint32_t j = 0u; j < i; ++j)
                    vk->destroy_fence(p->vkd->dev, fences[j], NULL);
                return false;
            }
        }

        /* Submit empty drain fences in canonical queue lock order, then unlock before waiting
         * so concurrent threads are not blocked on queue locks and waits stay strictly bounded. */
        uint32_t submitted_cnt = 0u;
        VkResult sr = VK_SUCCESS;
        gm_mutex_lock(&p->vkd->queue_mu);
        pthread_mutex_lock(&p->vkd->compute_q_mu.mu);
        pthread_mutex_lock(&p->vkd->transfer_q_mu.mu);
        sub = atomic_load_explicit(&p->submitted_serial, memory_order_acquire);
        for (uint32_t i = 0u; i < nq; ++i) {
            sr = vk->queue_submit(queues[i], 0u, NULL, fences[i]);
            if (sr != VK_SUCCESS) break;
            submitted_cnt++;
        }
        pthread_mutex_unlock(&p->vkd->transfer_q_mu.mu);
        pthread_mutex_unlock(&p->vkd->compute_q_mu.mu);
        gm_mutex_unlock(&p->vkd->queue_mu);

        if (sr != VK_SUCCESS) {
            for (uint32_t i = submitted_cnt; i < nq; ++i)
                vk->destroy_fence(p->vkd->dev, fences[i], NULL);
            if (sr == VK_ERROR_DEVICE_LOST) {
                gm_vk_quarantine(p->vkd, sr);
            } else if (submitted_cnt > 0u) {
                const uint64_t wait_ns = gm_azero_drain_budget_ns(p->vkd->is_ws);
                if (vk->wait_for_fences(p->vkd->dev, submitted_cnt, fences, VK_TRUE, wait_ns) == VK_SUCCESS) {
                    for (uint32_t i = 0u; i < submitted_cnt; ++i)
                        vk->destroy_fence(p->vkd->dev, fences[i], NULL);
                }
            }
            return false;
        }

        const uint64_t wait_ns = gm_azero_drain_budget_ns(p->vkd->is_ws);
        wr = vk->wait_for_fences(p->vkd->dev, nq, fences, VK_TRUE, wait_ns);
        if (wr == VK_SUCCESS) {
            for (uint32_t i = 0u; i < nq; ++i)
                vk->destroy_fence(p->vkd->dev, fences[i], NULL);
        } else {
            if (wr == VK_ERROR_DEVICE_LOST) gm_vk_quarantine(p->vkd, wr);
            /* Keep unresolved submitted fences leaked and fail closed without freeing retired BOs. */
            return false;
        }
    } else {
        /* Non-WindowServer fallback when fence/submit procs are unavailable in minimal dispatch. */
        gm_mutex_lock(&p->vkd->queue_mu);
        pthread_mutex_lock(&p->vkd->compute_q_mu.mu);
        pthread_mutex_lock(&p->vkd->transfer_q_mu.mu);
        sub = atomic_load_explicit(&p->submitted_serial, memory_order_acquire);
        wr = vk->device_wait_idle(p->vkd->dev);
        pthread_mutex_unlock(&p->vkd->transfer_q_mu.mu);
        pthread_mutex_unlock(&p->vkd->compute_q_mu.mu);
        gm_mutex_unlock(&p->vkd->queue_mu);
        if (wr != VK_SUCCESS) {
            if (wr == VK_ERROR_DEVICE_LOST) gm_vk_quarantine(p->vkd, wr);
            return false;
        }
    }

    gm_memory_pool_complete_all_up_to(p, sub);
    gm_pool_poll_extra_unlocked(p);
    uint64_t after_comp = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    gm_vk_destroy_list_t oom_dl = { 0 };
    gm_retire_cb_list_t oom_cbs = { 0 };
    gm_mutex_lock(&p->pool_mu);
    bool freed_idle = gm_pool_flush_ready_locked(p, after_comp, &oom_dl, &oom_cbs);
    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &oom_dl);
    gm_retire_cb_list_run(&oom_cbs);
    if (p->oom_flush_fn) {
        if (p->oom_flush_fn(p->oom_flush_ctx, mem_type, is_dev_local))
            freed_idle = true;
    }
    return freed_idle;
}

VkResult gm_memory_pool_alloc(gm_memory_pool_t *p,
                              uint32_t mem_type,
                              uint64_t size,
                              uint64_t align,
                              bool map_host,
                              bool zero_fill,
                              bool allow_suballoc,
                              gm_mem_alloc_t *out) {
    if (!p || !p->vkd || !p->vkd->vk.allocate_memory || !out || size == 0ull)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    memset(out, 0, sizeof(*out));
    if (!gm_is_pow2_u64(align)) align = 256ull;

    gm_pool_poll_extra_unlocked(p);
    const bool is_dev_local = gm_mem_type_is_device_local(p->vkd, mem_type);
    const bool can_run_cbs = (gm_lock_tls()->depth == 0u);
    const uint64_t completed = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    const uint64_t now_ns = p->vkd->plat.now_ns_fn
        ? p->vkd->plat.now_ns_fn(p->vkd->plat.ctx) : gm_posix_now_ns(NULL);

    gm_vk_destroy_list_t dlist = { 0 };
    gm_retire_cb_list_t cbs = { 0 };
    gm_mutex_lock(&p->pool_mu);
    const uint64_t ready_limit = gm_memory_pool_idle_reap_limit(p, completed);
    gm_pool_reap_locked(p, completed, now_ns, &dlist, can_run_cbs ? &cbs : NULL);

    /* 1. Try slab sub-allocation for small allocations. */
    if (allow_suballoc && size <= (is_dev_local && !map_host ? GM_POOL_PRIVATE_SUBALLOC_MAX_BYTES
                                                             : GM_POOL_SUBALLOC_MAX_BYTES)) {
        for (size_t i = 0u; i < p->nslabs; ++i) {
            gm_slab_t *s = &p->slabs[i];
            if (!s->active || s->mem_type != mem_type) continue;
            if (map_host && !s->mapped) continue;
            if (s->ready_serial > ready_limit) continue;
            uint64_t off = 0ull, span_id = 0ull;
            if (gm_heap_alloc_ext(&s->suballoc, size, size, align, &off, &span_id)) {
                s->live_subs++;
                s->last_used_ns = now_ns;
                out->mem = s->mem;
                out->offset = off;
                out->size = size;
                out->mem_type = mem_type;
                out->is_device_local = s->is_device_local;
                out->pooled = true;
                out->reused = off < s->used_end;
                if (off + size > s->used_end) s->used_end = off + size;
                out->slab_idx = (uint32_t)i;
                out->mapped = s->mapped ? ((uint8_t *)s->mapped + off) : NULL;
                if (zero_fill && out->mapped) {
                    memset(out->mapped, 0, (size_t)size);
                    if (s->is_device_local) gm_bar0_wc_flush_after_memset(p->vkd, out->mapped, (size_t)size);
                }
                gm_memory_pool_account_logical(p, (int64_t)size);
                gm_mutex_unlock(&p->pool_mu);
                gm_vk_destroy_list_run(p->vkd, &dlist);
                gm_retire_cb_list_run(&cbs);
                return VK_SUCCESS;
            }
        }

        /* Grow a new slab unless this memory type is in growth failure backoff. */
        uint32_t key_idx = mem_type % GM_POOL_MAX_KEYS;
        bool in_backoff = (p->last_grow_fail_ns[key_idx] != 0ull &&
                           now_ns >= p->last_grow_fail_ns[key_idx] &&
                           (now_ns - p->last_grow_fail_ns[key_idx]) < GM_POOL_GROW_BACKOFF_NS);
        if (!in_backoff) {
            uint64_t slab_sz = is_dev_local ? GM_POOL_VRAM_SLAB_BYTES : GM_POOL_GTT_SLAB_BYTES;
            if (slab_sz < GM_POOL_MIN_SLAB_BYTES) slab_sz = GM_POOL_MIN_SLAB_BYTES;
            VkMemoryAllocateFlagsInfo slab_flags = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                .flags = p->vkd->feats.buffer_device_address ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0u,
            };
            VkMemoryAllocateInfo mai = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .pNext = slab_flags.flags ? &slab_flags : NULL,
                .allocationSize = slab_sz,
                .memoryTypeIndex = mem_type,
            };
            VkDeviceMemory slab_mem = VK_NULL_HANDLE;
            VkResult r = p->vkd->vk.allocate_memory(p->vkd->dev, &mai, NULL, &slab_mem);
            if (r == VK_SUCCESS) {
                void *mapped = NULL;
                bool map_ok = true;
                if (map_host) {
                    if (!p->vkd->vk.map_memory ||
                        p->vkd->vk.map_memory(p->vkd->dev, slab_mem, 0u, slab_sz, 0u, &mapped) != VK_SUCCESS ||
                        !mapped) {
                        mapped = NULL;
                        map_ok = false;
                        gm_pool_collect_vk_mem(p, slab_mem, 0ull, false, NULL, &dlist);
                        p->last_grow_fail_ns[key_idx] = now_ns;
                    }
                }
                if (map_ok) {
                if (is_dev_local)
                    atomic_fetch_add_explicit(&p->vram_alloc_total, slab_sz, memory_order_acq_rel);

                size_t slot = p->nslabs;
                for (size_t i = 0u; i < p->nslabs; ++i) {
                    if (!p->slabs[i].active) { slot = i; break; }
                }
                if (slot == p->nslabs) {
                    if (p->nslabs == p->slab_cap) {
                        size_t nc = p->slab_cap ? p->slab_cap * 2u : 16u;
                        gm_slab_t *ns = (gm_slab_t *)realloc(p->slabs, nc * sizeof(*ns));
                        if (!ns) {
                            gm_pool_collect_vk_mem(p, slab_mem, slab_sz, is_dev_local, mapped, &dlist);
                            gm_mutex_unlock(&p->pool_mu);
                            gm_vk_destroy_list_run(p->vkd, &dlist);
                            gm_retire_cb_list_run(&cbs);
                            return VK_ERROR_OUT_OF_HOST_MEMORY;
                        }
                        p->slabs = ns;
                        p->slab_cap = nc;
                    }
                    p->nslabs++;
                }
                gm_slab_t *s = &p->slabs[slot];
                memset(s, 0, sizeof(*s));
                s->mem = slab_mem;
                s->mapped = mapped;
                s->size = slab_sz;
                s->mem_type = mem_type;
                s->is_device_local = is_dev_local;
                s->last_used_ns = now_ns;
                s->active = true;
                gm_heap_alloc_init(&s->suballoc, slab_sz);

                uint64_t off = 0ull, span_id = 0ull;
                if (gm_heap_alloc_ext(&s->suballoc, size, size, align, &off, &span_id)) {
                    s->live_subs = 1u;
                    s->used_end = off + size;
                    out->mem = s->mem;
                    out->offset = off;
                    out->size = size;
                    out->mem_type = mem_type;
                    out->is_device_local = is_dev_local;
                    out->pooled = true;
                    out->slab_idx = (uint32_t)slot;
                    out->mapped = s->mapped ? ((uint8_t *)s->mapped + off) : NULL;
                    if (zero_fill && out->mapped) {
                        memset(out->mapped, 0, (size_t)size);
                        if (is_dev_local) gm_bar0_wc_flush_after_memset(p->vkd, out->mapped, (size_t)size);
                    }
                    gm_memory_pool_account_logical(p, (int64_t)size);
                    gm_mutex_unlock(&p->pool_mu);
                    gm_vk_destroy_list_run(p->vkd, &dlist);
                    gm_retire_cb_list_run(&cbs);
                    return VK_SUCCESS;
                }
                }
            } else {
                p->last_grow_fail_ns[key_idx] = now_ns;
            }
        }
    }

    /* 2. Try recycling a matching standalone block (ready_serial <= ready_limit). */
    for (size_t i = 0u; i < p->nrecycled; ++i) {
        gm_recycle_block_t *rb = &p->recycled[i];
        if (rb->mem_type != mem_type || rb->ready_serial > ready_limit) continue;
        if (rb->size < size || rb->size > size * 2ull) continue;
        if (map_host && !rb->mapped) continue;

        out->mem = rb->mem;
        out->offset = 0ull;
        out->size = rb->size;
        out->mem_type = mem_type;
        out->is_device_local = rb->is_device_local;
        out->pooled = false;
        out->reused = true;
        out->mapped = rb->mapped;
        if (p->recycle_bytes >= rb->size) p->recycle_bytes -= rb->size;
        else p->recycle_bytes = 0ull;
        if (!rb->is_device_local) {
            if (p->gtt_recycle_bytes >= rb->size) p->gtt_recycle_bytes -= rb->size;
            else p->gtt_recycle_bytes = 0ull;
        }
        p->recycled[i] = p->recycled[p->nrecycled - 1u];
        p->nrecycled--;
        if (zero_fill && out->mapped) {
            memset(out->mapped, 0, (size_t)size);
            if (out->is_device_local) gm_bar0_wc_flush_after_memset(p->vkd, out->mapped, (size_t)size);
        }
        gm_memory_pool_account_logical(p, (int64_t)out->size);
        gm_mutex_unlock(&p->pool_mu);
        gm_vk_destroy_list_run(p->vkd, &dlist);
        gm_retire_cb_list_run(&cbs);
        return VK_SUCCESS;
    }

    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &dlist);
    gm_retire_cb_list_run(&cbs);

    /* 3. Direct standalone Vulkan allocation. */
    VkMemoryAllocateFlagsInfo flags_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = p->vkd->feats.buffer_device_address ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0u,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = flags_info.flags ? &flags_info : NULL,
        .allocationSize = size,
        .memoryTypeIndex = mem_type,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = p->vkd->vk.allocate_memory(p->vkd->dev, &mai, NULL, &mem);
    if (r != VK_SUCCESS) {
        /* Reclaim ready recycled standalone blocks, empty slabs, and external OOM
         * caches before failing, then drain in-flight retirements via vkDeviceWaitIdle. */
        if (gm_memory_pool_oom_reclaim_ready(p, mem_type, is_dev_local)) {
            r = p->vkd->vk.allocate_memory(p->vkd->dev, &mai, NULL, &mem);
        }
        if (r != VK_SUCCESS && gm_memory_pool_oom_wait_idle(p, mem_type, is_dev_local)) {
            r = p->vkd->vk.allocate_memory(p->vkd->dev, &mai, NULL, &mem);
        }
    }
    if (r != VK_SUCCESS) return r;

    void *mapped = NULL;
    if (map_host) {
        if (!p->vkd->vk.map_memory ||
            p->vkd->vk.map_memory(p->vkd->dev, mem, 0u, size, 0u, &mapped) != VK_SUCCESS ||
            !mapped) {
            if (p->vkd->vk.free_memory)
                p->vkd->vk.free_memory(p->vkd->dev, mem, NULL);
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        if (zero_fill) {
            memset(mapped, 0, (size_t)size);
            if (is_dev_local) gm_bar0_wc_flush_after_memset(p->vkd, mapped, (size_t)size);
        }
    }
    if (is_dev_local)
        atomic_fetch_add_explicit(&p->vram_alloc_total, size, memory_order_acq_rel);
    gm_memory_pool_account_logical(p, (int64_t)size);

    out->mem = mem;
    out->offset = 0ull;
    out->size = size;
    out->mem_type = mem_type;
    out->is_device_local = is_dev_local;
    out->pooled = false;
    out->mapped = mapped;
    return VK_SUCCESS;
}

static void gm_pool_push_retire_locked(gm_memory_pool_t *p, const gm_retire_item_t *item,
                                       gm_vk_destroy_list_t *dl) {
    const uint64_t completed = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    if (item->retire_serial <= completed && !item->cb) {
        gm_pool_collect_retire_item(p, item, dl, NULL);
        return;
    }
    if (p->nretired == p->retire_cap) {
        size_t nc = p->retire_cap ? p->retire_cap * 2u : 32u;
        gm_retire_item_t *nr = (gm_retire_item_t *)realloc(p->retired, nc * sizeof(*nr));
        if (!nr) {
            /* Emergency fallback: cannot grow ring; leave un-pushed only if OOM. */
            return;
        }
        p->retired = nr;
        p->retire_cap = nc;
    }
    p->retired[p->nretired++] = *item;
    p->retire_backlog_bytes += item->size;
}

void gm_memory_pool_free(gm_memory_pool_t *p, gm_mem_alloc_t *alloc, uint64_t retire_serial) {
    if (!p || !alloc || alloc->mem == VK_NULL_HANDLE) return;
    gm_pool_poll_extra_unlocked(p);
    const uint64_t completed = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    const uint64_t now_ns = (p->vkd && p->vkd->plat.now_ns_fn)
        ? p->vkd->plat.now_ns_fn(p->vkd->plat.ctx) : gm_posix_now_ns(NULL);

    const bool can_run_cbs = (gm_lock_tls()->depth == 0u);
    gm_memory_pool_account_logical(p, -(int64_t)alloc->size);
    gm_mutex_lock(&p->pool_mu);
    if (alloc->pooled && alloc->slab_idx < p->nslabs && p->slabs[alloc->slab_idx].active) {
        gm_slab_t *s = &p->slabs[alloc->slab_idx];
        s->last_used_ns = now_ns;
        if (retire_serial <= completed) {
            gm_slab_release_span_locked(s, alloc->offset, alloc->size);
        } else {
            /* Defer ONLY this span until retire_serial completes; do NOT poison s->ready_serial
             * so unrelated free space in the 4 MiB VRAM / 1 MiB GTT slab remains allocatable. */
            bool queued = false;
            if (p->nslab_deferred == p->slab_deferred_cap) {
                size_t nc = p->slab_deferred_cap ? p->slab_deferred_cap * 2u : 32u;
                gm_slab_deferred_free_t *nd = (gm_slab_deferred_free_t *)realloc(
                    p->slab_deferred, nc * sizeof(*nd));
                if (nd) {
                    p->slab_deferred = nd;
                    p->slab_deferred_cap = nc;
                }
            }
            if (p->nslab_deferred < p->slab_deferred_cap) {
                p->slab_deferred[p->nslab_deferred++] = (gm_slab_deferred_free_t){
                    .slab_idx = alloc->slab_idx,
                    .offset = alloc->offset,
                    .size = alloc->size,
                    .retire_serial = retire_serial,
                };
                queued = true;
            }
            if (!queued) {
                /* OOM fallback: release span and conservatively hold slab ready_serial. */
                gm_slab_release_span_locked(s, alloc->offset, alloc->size);
                if (retire_serial > s->ready_serial) s->ready_serial = retire_serial;
            }
        }
        gm_mutex_unlock(&p->pool_mu);
        memset(alloc, 0, sizeof(*alloc));
        return;
    }

    /* Standalone block: recycle if within limits, otherwise defer or destroy immediately.
     * Cap non-device-local GTT recycling separately so idle processes cannot hoard the global
     * kernel sysmem/GTT pool across multi-app sessions. */
    const bool gtt_recycle_ok = alloc->is_device_local ||
        (p->gtt_recycle_bytes <= p->gtt_recycle_cap_bytes &&
         alloc->size <= p->gtt_recycle_cap_bytes - p->gtt_recycle_bytes);
    if (!alloc->is_host_imported &&
        alloc->size <= GM_POOL_RECYCLE_BLOCK_MAX &&
        p->recycle_bytes + alloc->size <= p->recycle_cap_bytes &&
        gtt_recycle_ok) {
        if (p->nrecycled == p->recycle_arr_cap) {
            size_t nc = p->recycle_arr_cap ? p->recycle_arr_cap * 2u : 16u;
            gm_recycle_block_t *nr = (gm_recycle_block_t *)realloc(p->recycled, nc * sizeof(*nr));
            if (nr) {
                p->recycled = nr;
                p->recycle_arr_cap = nc;
            }
        }
        if (p->nrecycled < p->recycle_arr_cap) {
            p->recycled[p->nrecycled++] = (gm_recycle_block_t){
                .mem = alloc->mem,
                .mapped = alloc->mapped,
                .size = alloc->size,
                .mem_type = alloc->mem_type,
                .is_device_local = alloc->is_device_local,
                .freed_ns = now_ns,
                .ready_serial = retire_serial,
            };
            p->recycle_bytes += alloc->size;
            if (!alloc->is_device_local) p->gtt_recycle_bytes += alloc->size;
            gm_mutex_unlock(&p->pool_mu);
            memset(alloc, 0, sizeof(*alloc));
            return;
        }
    }

    gm_vk_destroy_list_t dlist = { 0 };
    if (retire_serial > completed) {
        gm_retire_item_t it = {
            .mem = alloc->mem,
            .size = alloc->size,
            .mem_type = alloc->mem_type,
            .is_device_local = alloc->is_device_local,
            .retire_serial = retire_serial,
        };
        void *unmap_ptr = alloc->mapped;
        VkDeviceMemory unmap_mem = alloc->mem;
        if (unmap_ptr && unmap_mem != VK_NULL_HANDLE && p->vkd && p->vkd->vk.unmap_memory) {
            /* Unmap BEFORE publishing to p->retired so another reaper cannot vkFreeMemory first. */
            gm_mutex_unlock(&p->pool_mu);
            p->vkd->vk.unmap_memory(p->vkd->dev, unmap_mem);
            gm_mutex_lock(&p->pool_mu);
        }
        gm_pool_push_retire_locked(p, &it, &dlist);
        gm_retire_cb_list_t cbs = { 0 };
        uint64_t cur_comp = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
        if (p->nretired >= 64u || p->retire_backlog_bytes >= GM_POOL_RETIRE_BACKLOG_CAP) {
            gm_pool_reap_locked(p, cur_comp, now_ns, &dlist, can_run_cbs ? &cbs : NULL);
        }
        gm_mutex_unlock(&p->pool_mu);
        gm_vk_destroy_list_run(p->vkd, &dlist);
        gm_retire_cb_list_run(&cbs);
        memset(alloc, 0, sizeof(*alloc));
        return;
    }

    gm_pool_collect_vk_mem(p, alloc->mem, alloc->size, alloc->is_device_local, alloc->mapped, &dlist);
    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &dlist);
    memset(alloc, 0, sizeof(*alloc));
}

void gm_memory_pool_defer_buffer(gm_memory_pool_t *p, VkBuffer buf, VkDeviceMemory mem,
                                 uint64_t size, uint32_t mem_type, bool is_device_local,
                                 uint64_t retire_serial) {
    if (!p || (buf == VK_NULL_HANDLE && mem == VK_NULL_HANDLE)) return;
    gm_retire_item_t it = {
        .buf = buf,
        .mem = mem,
        .size = size,
        .mem_type = mem_type,
        .is_device_local = is_device_local,
        .retire_serial = retire_serial,
    };
    gm_vk_destroy_list_t dlist = { 0 };
    gm_mutex_lock(&p->pool_mu);
    gm_pool_push_retire_locked(p, &it, &dlist);
    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &dlist);
}

void gm_memory_pool_defer_image(gm_memory_pool_t *p, VkImage img, VkImageView view,
                                VkDeviceMemory mem, uint64_t size, uint32_t mem_type,
                                bool is_device_local, uint64_t retire_serial) {
    if (!p || (img == VK_NULL_HANDLE && view == VK_NULL_HANDLE && mem == VK_NULL_HANDLE)) return;
    gm_retire_item_t it = {
        .img = img,
        .view = view,
        .mem = mem,
        .size = size,
        .mem_type = mem_type,
        .is_device_local = is_device_local,
        .retire_serial = retire_serial,
    };
    gm_vk_destroy_list_t dlist = { 0 };
    gm_mutex_lock(&p->pool_mu);
    gm_pool_push_retire_locked(p, &it, &dlist);
    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &dlist);
}

void gm_memory_pool_defer_callback(gm_memory_pool_t *p, gm_retire_cb_fn cb, void *ctx,
                                   uint64_t retire_serial) {
    if (!p || !cb) return;
    gm_pool_poll_extra_unlocked(p);
    gm_retire_item_t it = {
        .retire_serial = retire_serial,
        .cb = cb,
        .cb_ctx = ctx,
    };
    const bool can_run_cbs = (gm_lock_tls()->depth == 0u);
    gm_vk_destroy_list_t dlist = { 0 };
    gm_retire_cb_list_t cbs = { 0 };
    gm_mutex_lock(&p->pool_mu);
    /* Always enqueue FIFO behind earlier defer_buffer/defer_image items so cb NEVER
     * overtakes queued Vulkan handle destruction at the same or earlier serial. */
    gm_pool_push_retire_locked(p, &it, &dlist);
    const uint64_t completed = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    const uint64_t ready_limit = gm_memory_pool_idle_reap_limit(p, completed);
    if (retire_serial <= ready_limit || p->nretired >= 64u ||
        p->retire_backlog_bytes >= GM_POOL_RETIRE_BACKLOG_CAP) {
        const uint64_t now_ns = (p->vkd && p->vkd->plat.now_ns_fn)
            ? p->vkd->plat.now_ns_fn(p->vkd->plat.ctx) : gm_posix_now_ns(NULL);
        gm_pool_reap_locked(p, completed, now_ns, &dlist, can_run_cbs ? &cbs : NULL);
    }
    gm_mutex_unlock(&p->pool_mu);
    gm_vk_destroy_list_run(p->vkd, &dlist);
    gm_retire_cb_list_run(&cbs);
}

/* ---- MLX Full-BAR VRAM Weight Residency Policy & MTLHeap Placement ---- */

bool gm_mlx_vram_residency_env_enabled(const char *env_val) {
    if (!env_val || !env_val[0]) return true;
    return strcmp(env_val, "0") != 0;
}

bool gm_mlx_vram_residency_active(const gm_vk_device_t *vkd, bool env_enabled) {
    if (!vkd || vkd->is_ws || !env_enabled) return false;
    if (vkd->bar.shared_vram_mode == GM_SHARED_VRAM_FORCE_OFF) return false;
    if (!vkd->bar.full_bar) return false;
    if (gm_vk_host_visible_vram_bytes(vkd) < GM_MLX_FULL_BAR_MIN_BYTES) return false;
    int vram_host_mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                           0u, 0u);
    return vram_host_mt >= 0;
}

gm_heap_placement_t gm_heap_plan_placement_mlx(const gm_vk_device_t *vkd,
                                               uint64_t vram_used_bytes,
                                               uint32_t storage_mode,
                                               uint32_t heap_type,
                                               uint64_t requested_size,
                                               bool mlx_vram_residency) {
    gm_heap_placement_t out;
    memset(&out, 0, sizeof(out));
    out.mem_type = -1;
    out.fallback_mem_type = -1;

    if (!vkd || requested_size == 0ull) return out;
    if (storage_mode == GM_STORAGE_MEMORYLESS || storage_mode > GM_STORAGE_PRIVATE)
        return out;
    if (heap_type > GM_HEAP_PLACEMENT) return out;

    uint64_t rounded = gm_align_up_u64(requested_size, GM_HEAP_SIZE_QUANTUM);
    if (rounded == 0ull) return out;

    if (storage_mode == GM_STORAGE_PRIVATE) {
        /* GPU-only Private heaps strictly route to DEVICE_LOCAL VRAM (never GTT). */
        int mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                     0u,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (mt < 0) {
            mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, 0u);
        }
        if (mt < 0) return out;
        out.valid = true;
        out.use_device_local_vram = true;
        out.use_single_slab = true;
        out.host_visible = false;
        out.mem_type = mt;
        out.fallback_mem_type = -1;
        out.rounded_size = rounded;
        return out;
    }

    int gtt_mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (gtt_mt < 0) {
        gtt_mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     0u, 0u);
    }

    const bool mlx_active = gm_mlx_vram_residency_active(vkd, mlx_vram_residency);
    const bool allow_vram_heap =
        (storage_mode == GM_STORAGE_SHARED && vkd->bar.full_bar &&
         vkd->bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF &&
         (!vkd->is_ws || vkd->bar.shared_vram_mode == GM_SHARED_VRAM_GTT_PREFER_FALLBACK)) ||
        (storage_mode == GM_STORAGE_MANAGED && mlx_active);

    int vram_host_mt = -1;
    if (allow_vram_heap) {
        vram_host_mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                           0u, 0u);
    }
    const uint64_t single_cap = gm_shared_vram_single_buf_cap(vkd->bar.vram_bytes);
    const uint64_t vram_budget = vkd->bar.vram_bytes ? (vkd->bar.vram_bytes * 9ull) / 10ull : 0ull;
    const bool fits_vram = (vram_host_mt >= 0) &&
                           (rounded <= single_cap) &&
                           (vram_budget == 0ull ||
                            (vram_used_bytes < vram_budget && rounded <= vram_budget - vram_used_bytes));
    if (!fits_vram) vram_host_mt = -1;

    const uint64_t auto_threshold = mlx_active
        ? GM_MLX_VRAM_RESIDENCY_MIN_BYTES
        : GM_SHARED_VRAM_AUTO_THRESHOLD;
    const bool prefer_vram = fits_vram && !vkd->is_ws &&
        ((storage_mode == GM_STORAGE_MANAGED && mlx_active && rounded >= GM_MLX_VRAM_RESIDENCY_MIN_BYTES) ||
         (storage_mode == GM_STORAGE_SHARED &&
          (vkd->bar.shared_vram_mode == GM_SHARED_VRAM_FORCE_ON ||
           (vkd->bar.shared_vram_mode == GM_SHARED_VRAM_AUTO && rounded >= auto_threshold))));

    int primary_mt = prefer_vram ? vram_host_mt : gtt_mt;
    int fallback_mt = prefer_vram ? gtt_mt : vram_host_mt;
    if (fallback_mt == primary_mt) fallback_mt = -1;
    if (primary_mt < 0) return out;

    out.valid = true;
    out.use_device_local_vram = gm_mem_type_is_device_local(vkd, (uint32_t)primary_mt);
    out.use_single_slab = (heap_type == GM_HEAP_PLACEMENT);
    out.host_visible = true;
    out.mem_type = primary_mt;
    out.fallback_mem_type = fallback_mt;
    out.rounded_size = rounded;
    return out;
}

gm_heap_placement_t gm_heap_plan_placement_budgeted(const gm_vk_device_t *vkd,
                                                    uint64_t vram_used_bytes,
                                                    uint32_t storage_mode,
                                                    uint32_t heap_type,
                                                    uint64_t requested_size) {
    return gm_heap_plan_placement_mlx(vkd, vram_used_bytes, storage_mode, heap_type, requested_size, false);
}

gm_heap_placement_t gm_heap_plan_placement(const gm_vk_device_t *vkd,
                                           uint32_t storage_mode,
                                           uint32_t heap_type,
                                           uint64_t requested_size) {
    return gm_heap_plan_placement_budgeted(vkd, 0ull, storage_mode, heap_type, requested_size);
}

bool gm_heap_validate_subresource(uint32_t heap_type, uint32_t heap_storage,
                                  uint32_t res_storage, bool has_explicit_offset,
                                  bool is_optimal_texture) {
    (void)is_optimal_texture;
    if (heap_type > GM_HEAP_PLACEMENT) return false;
    if (res_storage == GM_STORAGE_MEMORYLESS || heap_storage == GM_STORAGE_MEMORYLESS)
        return false;
    if (res_storage > GM_STORAGE_PRIVATE || heap_storage > GM_STORAGE_PRIVATE)
        return false;
    if (res_storage != heap_storage) return false;
    if (heap_type == GM_HEAP_PLACEMENT && !has_explicit_offset) return false;
    if (heap_type == GM_HEAP_AUTOMATIC && has_explicit_offset) return false;
    return true;
}

bool gm_heap_validate_resource_options(uint32_t heap_type,
                                       uint32_t heap_storage,
                                       uint32_t heap_cpu_cache,
                                       uint32_t heap_hazard,
                                       uint32_t res_storage,
                                       uint32_t res_cpu_cache,
                                       uint32_t res_hazard,
                                       bool has_explicit_offset,
                                       bool is_optimal_texture) {
    if (!gm_heap_validate_subresource(heap_type, heap_storage, res_storage,
                                      has_explicit_offset, is_optimal_texture)) {
        return false;
    }
    if (res_cpu_cache != heap_cpu_cache) return false;
    /* MTLHeap resolves Default(0) hazard tracking to Untracked(1); resource Default(0) inherits heap mode. */
    const uint32_t eff_heap_hz = heap_hazard ? heap_hazard : GM_HAZARD_UNTRACKED;
    if (eff_heap_hz > GM_HAZARD_TRACKED) return false;
    if (res_hazard != GM_HAZARD_DEFAULT && res_hazard != eff_heap_hz) return false;
    return true;
}

bool gm_heap_validate_placement_range(uint64_t heap_size,
                                      uint64_t offset,
                                      uint64_t size,
                                      uint64_t alignment,
                                      uint64_t granularity) {
    if (heap_size == 0ull || size == 0ull) return false;
    uint64_t al = alignment ? alignment : 1ull;
    uint64_t gran = granularity ? granularity : 1ull;
    if (!gm_is_pow2_u64(al) || !gm_is_pow2_u64(gran)) return false;
    if (gran > al) al = gran;
    if ((offset & (al - 1ull)) != 0ull) return false;
    if (offset >= heap_size || size > heap_size - offset) return false;
    return true;
}

uint32_t gm_heap_set_purgeable(uint32_t *cur_state, uint32_t req_state) {
    if (!cur_state) return GM_PURGEABLE_NON_VOLATILE;
    uint32_t prev = *cur_state ? *cur_state : GM_PURGEABLE_NON_VOLATILE;
    if (req_state == GM_PURGEABLE_NON_VOLATILE ||
        req_state == GM_PURGEABLE_VOLATILE ||
        req_state == GM_PURGEABLE_EMPTY) {
        *cur_state = req_state;
    } else {
        *cur_state = prev;
    }
    return prev;
}

bool gm_nocopy_validate_import(const void *host_ptr, uint64_t length,
                               uint64_t min_host_align, bool read_only,
                               uint64_t *aligned_bytes_out) {
    (void)read_only;
    if (!host_ptr || length == 0ull) return false;
    uint64_t al = gm_is_pow2_u64(min_host_align) ? min_host_align : 4096ull;
    if ((((uintptr_t)host_ptr) & (uintptr_t)(al - 1ull)) != 0u) return false;
    uint64_t aligned = gm_align_up_u64(length, al);
    if (aligned == 0ull) return false;
    if (aligned_bytes_out) *aligned_bytes_out = aligned;
    return true;
}

gm_shared_vram_mode_t gm_buffer_select_shared_vram_mode(gm_shared_vram_mode_t device_mode,
                                                        uint32_t storage_mode,
                                                        bool opt_host_cached,
                                                        bool opt_gtt_only,
                                                        bool is_nocopy_ro_fallback) {
    if (opt_gtt_only) {
        return GM_SHARED_VRAM_GTT_ONLY;
    }
    if (device_mode == GM_SHARED_VRAM_FORCE_OFF) {
        return GM_SHARED_VRAM_FORCE_OFF;
    }
    if (opt_host_cached) {
        return GM_SHARED_VRAM_GTT_PREFER_FALLBACK;
    }
    if (is_nocopy_ro_fallback && storage_mode == GM_STORAGE_MANAGED) {
        return GM_SHARED_VRAM_GTT_PREFER_FALLBACK;
    }
    return device_mode;
}

gm_shared_buf_plan_t gm_buffer_plan_shared_placement_mlx(const gm_vk_device_t *vkd,
                                                         uint64_t vram_used_bytes,
                                                         uint32_t mem_type_bits,
                                                         bool in_heap,
                                                         uint32_t storage_mode,
                                                         uint64_t length,
                                                         gm_shared_vram_mode_t mode,
                                                         bool mlx_vram_residency) {
    (void)in_heap;
    gm_shared_buf_plan_t out = {
        .strategy = (length > GM_SHARED_HOST_IMPORT_THRESHOLD)
            ? GM_BUF_PLACE_HOST_IMPORT_GTT : GM_BUF_PLACE_POOL_GTT,
        .vram_host_mem_type = -1,
        .fallback_gtt_mem_type = -1,
        .allow_oom_fallback = false,
    };
    if (!vkd || length == 0ull) return out;
    if (mem_type_bits == 0u) mem_type_bits = UINT32_MAX;

    int gtt_mt = gm_vk_find_mem_type(&vkd->mem_props, mem_type_bits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (gtt_mt < 0 && mode != GM_SHARED_VRAM_GTT_ONLY) {
        gtt_mt = gm_vk_find_mem_type(&vkd->mem_props, mem_type_bits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, 0u);
    }
    /* gm_vk_find_mem_type treats `avoid` as a soft penalty; strictly reject DEVICE_LOCAL
     * BAR0 types when GM_SHARED_VRAM_GTT_ONLY is requested so readbacks never silently spill. */
    if (mode == GM_SHARED_VRAM_GTT_ONLY && gtt_mt >= 0 &&
        (uint32_t)gtt_mt < vkd->mem_props.memoryTypeCount &&
        (vkd->mem_props.memoryTypes[(uint32_t)gtt_mt].propertyFlags &
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u) {
        gtt_mt = -1;
    }
    out.fallback_gtt_mem_type = gtt_mt;

    /* Allow Full-BAR VRAM OOM-only spill for read-only Managed NoCopy fallbacks
     * (storage_mode == GM_STORAGE_MANAGED && mode == GM_SHARED_VRAM_GTT_PREFER_FALLBACK)
     * while keeping GM_SHARED_VRAM_GTT_ONLY strictly in host-cached GTT (never WC BAR0). */
    const bool storage_allows_vram =
        (storage_mode == GM_STORAGE_SHARED) ||
        (storage_mode == GM_STORAGE_MANAGED && mode == GM_SHARED_VRAM_GTT_PREFER_FALLBACK);
    if (!storage_allows_vram || !vkd->bar.full_bar ||
        mode == GM_SHARED_VRAM_FORCE_OFF ||
        mode == GM_SHARED_VRAM_GTT_ONLY ||
        (mode == GM_SHARED_VRAM_GTT_PREFER_FALLBACK &&
         vkd->bar.shared_vram_mode == GM_SHARED_VRAM_FORCE_OFF) ||
        (vkd->is_ws && mode != GM_SHARED_VRAM_GTT_PREFER_FALLBACK)) {
        return out;
    }

    int vram_host_mt = gm_vk_find_mem_type(&vkd->mem_props, mem_type_bits,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                           0u,
                                           0u);
    if (vram_host_mt < 0) return out;

    /* Record BAR0 VRAM type for bidirectional GTT <-> BAR0 VRAM OOM spill in AUTO / FORCE_ON /
     * GTT_PREFER_FALLBACK (staging/readback buffers, read-only Managed NoCopy fallbacks, and
     * WindowServer stay cached GTT first, spilling to BAR0 VRAM only on GTT OOM). */
    uint64_t single_cap = gm_shared_vram_single_buf_cap(vkd->bar.vram_bytes);
    uint64_t vram_budget = vkd->bar.vram_bytes ? (vkd->bar.vram_bytes * 9ull) / 10ull : 0ull;
    bool fits_vram = (length <= single_cap) &&
                     (vram_budget == 0ull ||
                      (vram_used_bytes < vram_budget && length <= vram_budget - vram_used_bytes));
    if (fits_vram) {
        out.vram_host_mem_type = vram_host_mt;
        out.allow_oom_fallback = true;
    }

    const bool mlx_active = gm_mlx_vram_residency_active(vkd, mlx_vram_residency) &&
                            mode != GM_SHARED_VRAM_GTT_PREFER_FALLBACK &&
                            mode != GM_SHARED_VRAM_GTT_ONLY;
    const uint64_t auto_threshold = mlx_active
        ? GM_MLX_VRAM_RESIDENCY_MIN_BYTES
        : GM_SHARED_VRAM_AUTO_THRESHOLD;
    bool want_vram_first = !vkd->is_ws && (storage_mode == GM_STORAGE_SHARED) &&
                           ((mode == GM_SHARED_VRAM_FORCE_ON) ||
                            (mode == GM_SHARED_VRAM_AUTO && length >= auto_threshold));
    if (fits_vram && want_vram_first) {
        out.strategy = GM_BUF_PLACE_VRAM_HOST_FIRST;
    }
    return out;
}

gm_shared_buf_plan_t gm_buffer_plan_shared_placement_mode(const gm_vk_device_t *vkd,
                                                          uint64_t vram_used_bytes,
                                                          uint32_t mem_type_bits,
                                                          bool in_heap,
                                                          uint32_t storage_mode,
                                                          uint64_t length,
                                                          gm_shared_vram_mode_t mode) {
    return gm_buffer_plan_shared_placement_mlx(vkd, vram_used_bytes, mem_type_bits,
                                               in_heap, storage_mode, length, mode, false);
}

gm_shared_buf_plan_t gm_buffer_plan_shared_placement_bits(const gm_vk_device_t *vkd,
                                                          uint64_t vram_used_bytes,
                                                          uint32_t mem_type_bits,
                                                          bool in_heap,
                                                          uint32_t storage_mode,
                                                          uint64_t length,
                                                          bool force_shared_vram) {
    gm_shared_vram_mode_t mode = force_shared_vram ? GM_SHARED_VRAM_FORCE_ON : GM_SHARED_VRAM_FORCE_OFF;
    return gm_buffer_plan_shared_placement_mode(vkd, vram_used_bytes, mem_type_bits,
                                                in_heap, storage_mode, length, mode);
}

gm_shared_buf_plan_t gm_buffer_plan_shared_placement(const gm_vk_device_t *vkd,
                                                     uint64_t vram_used_bytes,
                                                     bool in_heap,
                                                     uint32_t storage_mode,
                                                     uint64_t length,
                                                     bool force_shared_vram) {
    return gm_buffer_plan_shared_placement_bits(vkd, vram_used_bytes, UINT32_MAX,
                                                in_heap, storage_mode, length, force_shared_vram);
}

VkResult gm_memory_pool_alloc_shared_buffer_mlx(gm_memory_pool_t *p,
                                                uint32_t mem_type_bits,
                                                bool in_heap,
                                                uint32_t storage_mode,
                                                uint64_t length,
                                                uint64_t align,
                                                gm_shared_vram_mode_t mode,
                                                bool mlx_vram_residency,
                                                bool zero_fill,
                                                gm_mem_alloc_t *out,
                                                bool *fell_back_out) {
    if (fell_back_out) *fell_back_out = false;
    if (!p || !p->vkd || !out || length == 0ull) return VK_ERROR_OUT_OF_HOST_MEMORY;

    gm_pool_poll_extra_unlocked(p);
    uint64_t vram_used = atomic_load_explicit(&p->vram_alloc_total, memory_order_acquire);
    gm_shared_buf_plan_t plan = gm_buffer_plan_shared_placement_mlx(
        p->vkd, vram_used, mem_type_bits, in_heap, storage_mode, length, mode, mlx_vram_residency);
    const bool suballoc = (length <= GM_POOL_SUBALLOC_MAX_BYTES);

    if (plan.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST && plan.vram_host_mem_type >= 0) {
        VkResult r = gm_memory_pool_alloc(p, (uint32_t)plan.vram_host_mem_type, length, align,
                                          true, zero_fill, suballoc, out);
        if (r == VK_SUCCESS) return VK_SUCCESS;
        if (r != VK_ERROR_OUT_OF_DEVICE_MEMORY || !plan.allow_oom_fallback ||
            plan.fallback_gtt_mem_type < 0) {
            return r;
        }
        if (fell_back_out) *fell_back_out = true;
        return gm_memory_pool_alloc(p, (uint32_t)plan.fallback_gtt_mem_type, length, align,
                                    true, zero_fill, suballoc, out);
    }

    if (plan.fallback_gtt_mem_type >= 0) {
        VkResult r = gm_memory_pool_alloc(p, (uint32_t)plan.fallback_gtt_mem_type, length, align,
                                          true, zero_fill, suballoc, out);
        if (r == VK_SUCCESS) return VK_SUCCESS;
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && plan.allow_oom_fallback &&
            plan.vram_host_mem_type >= 0 && plan.vram_host_mem_type != plan.fallback_gtt_mem_type) {
            if (fell_back_out) *fell_back_out = true;
            return gm_memory_pool_alloc(p, (uint32_t)plan.vram_host_mem_type, length, align,
                                        true, zero_fill, suballoc, out);
        }
        return r;
    }

    if (plan.vram_host_mem_type >= 0) {
        return gm_memory_pool_alloc(p, (uint32_t)plan.vram_host_mem_type, length, align,
                                    true, zero_fill, suballoc, out);
    }
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

VkResult gm_memory_pool_alloc_shared_buffer_mode(gm_memory_pool_t *p,
                                                 uint32_t mem_type_bits,
                                                 bool in_heap,
                                                 uint32_t storage_mode,
                                                 uint64_t length,
                                                 uint64_t align,
                                                 gm_shared_vram_mode_t mode,
                                                 bool zero_fill,
                                                 gm_mem_alloc_t *out,
                                                 bool *fell_back_out) {
    return gm_memory_pool_alloc_shared_buffer_mlx(p, mem_type_bits, in_heap, storage_mode,
                                                  length, align, mode, false,
                                                  zero_fill, out, fell_back_out);
}

VkResult gm_memory_pool_alloc_shared_buffer_ex(gm_memory_pool_t *p,
                                               uint32_t mem_type_bits,
                                               bool in_heap,
                                               uint32_t storage_mode,
                                               uint64_t length,
                                               uint64_t align,
                                               bool force_shared_vram,
                                               bool zero_fill,
                                               gm_mem_alloc_t *out,
                                               bool *fell_back_to_gtt_out) {
    gm_shared_vram_mode_t mode = force_shared_vram ? GM_SHARED_VRAM_FORCE_ON : GM_SHARED_VRAM_FORCE_OFF;
    return gm_memory_pool_alloc_shared_buffer_mode(p, mem_type_bits, in_heap, storage_mode,
                                                   length, align, mode, zero_fill,
                                                   out, fell_back_to_gtt_out);
}

VkResult gm_memory_pool_alloc_shared_buffer(gm_memory_pool_t *p,
                                            bool in_heap,
                                            uint32_t storage_mode,
                                            uint64_t length,
                                            uint64_t align,
                                            bool force_shared_vram,
                                            gm_mem_alloc_t *out,
                                            bool *fell_back_to_gtt_out) {
    return gm_memory_pool_alloc_shared_buffer_ex(p, UINT32_MAX, in_heap, storage_mode,
                                                 length, align, force_shared_vram, true,
                                                 out, fell_back_to_gtt_out);
}
