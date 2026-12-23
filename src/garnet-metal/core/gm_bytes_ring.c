/*
 * gm_bytes_ring.c - Per-command-buffer linear staging ring sub-allocator.
 */
#include "gm_bytes_ring.h"

static void gm_bytes_chunk_destroy_now(gm_bytes_pool_t *pool, gm_bytes_chunk_t *c, uint64_t retire_serial) {
    if (!c) return;
    if (c->user_tag && c->tag_dtor) {
        c->tag_dtor(c->user_tag);
        c->user_tag = NULL;
    }
    if (pool && pool->vkd && pool->vkd->ok) {
        if (c->vk_buf != VK_NULL_HANDLE) {
            if (retire_serial != 0ull && pool->mem_pool) {
                gm_memory_pool_defer_buffer(pool->mem_pool, c->vk_buf, VK_NULL_HANDLE,
                                            0ull, 0u, false, retire_serial);
            } else if (pool->vkd->vk.destroy_buffer) {
                pool->vkd->vk.destroy_buffer(pool->vkd->dev, c->vk_buf, NULL);
            }
        }
        c->vk_buf = VK_NULL_HANDLE;
    }
    if (pool && pool->mem_pool && c->mem.mem != VK_NULL_HANDLE) {
        gm_memory_pool_free(pool->mem_pool, &c->mem, retire_serial);
    }
    if (pool) {
        atomic_fetch_add_explicit(&pool->chunks_destroyed, 1ull, memory_order_relaxed);
    }
    free(c);
}

static gm_bytes_chunk_t *gm_bytes_chunk_create(gm_bytes_pool_t *pool, uint64_t req_size) {
    if (!pool || !pool->initialized || !pool->vkd || !pool->vkd->ok || !pool->mem_pool)
        return NULL;
    gm_vk_device_t *vkd = pool->vkd;
    const gm_vk_dispatch_t *vk = &vkd->vk;
    if (!vk->create_buffer || !vk->bind_buffer_memory) return NULL;

    uint64_t chunk_size = gm_align_up_u64(req_size, GM_BYTES_RING_ALIGN);
    if (chunk_size == 0ull) return NULL;

    VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (vkd->feats.buffer_device_address) {
        usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }

    uint32_t qfis[3];
    uint32_t nqfi = 0u;
    qfis[nqfi++] = vkd->gfx_qfi;
    if (vkd->async_compute_on && vkd->compute_qfi != vkd->gfx_qfi)
        qfis[nqfi++] = vkd->compute_qfi;
    if (vkd->async_transfer_on && vkd->transfer_qfi != vkd->gfx_qfi &&
        (!vkd->async_compute_on || vkd->transfer_qfi != vkd->compute_qfi))
        qfis[nqfi++] = vkd->transfer_qfi;
    const bool concurrent_q = (nqfi > 1u);
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)chunk_size,
        .usage = usage,
        .sharingMode = concurrent_q ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrent_q ? nqfi : 0u,
        .pQueueFamilyIndices = concurrent_q ? qfis : NULL,
    };
    VkBuffer vkb = VK_NULL_HANDLE;
    if (vk->create_buffer(vkd->dev, &bci, NULL, &vkb) != VK_SUCCESS || vkb == VK_NULL_HANDLE)
        return NULL;

    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));
    if (vk->get_buffer_memory_requirements) {
        vk->get_buffer_memory_requirements(vkd->dev, vkb, &mr);
    }
    if (mr.size < chunk_size) mr.size = (VkDeviceSize)chunk_size;
    if (mr.alignment < GM_BYTES_RING_ALIGN) mr.alignment = GM_BYTES_RING_ALIGN;
    if (mr.memoryTypeBits == 0u) mr.memoryTypeBits = UINT32_MAX;

    int mt = gm_vk_find_mem_type(&vkd->mem_props, mr.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        mt = gm_vk_find_mem_type(&vkd->mem_props, mr.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 0u, 0u);
    }
    if (mt < 0) {
        if (vk->destroy_buffer) vk->destroy_buffer(vkd->dev, vkb, NULL);
        return NULL;
    }

    gm_mem_alloc_t ma;
    memset(&ma, 0, sizeof(ma));
    bool allow_suballoc = ((uint64_t)mr.size <= GM_POOL_SUBALLOC_MAX_BYTES);
    VkResult ar = gm_memory_pool_alloc(pool->mem_pool, (uint32_t)mt,
                                       (uint64_t)mr.size, (uint64_t)mr.alignment,
                                       true, false, allow_suballoc, &ma);
    if ((ar != VK_SUCCESS || !ma.mapped) &&
        vkd->bar.full_bar && vkd->bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF) {
        if (ar == VK_SUCCESS) {
            gm_memory_pool_free(pool->mem_pool, &ma, 0ull);
            memset(&ma, 0, sizeof(ma));
        }
        int vram_mt = gm_vk_find_mem_type(&vkd->mem_props, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                          0u, 0u);
        if (vram_mt >= 0 && vram_mt != mt) {
            ar = gm_memory_pool_alloc(pool->mem_pool, (uint32_t)vram_mt,
                                      (uint64_t)mr.size, (uint64_t)mr.alignment,
                                      true, false, allow_suballoc, &ma);
        }
    }
    if (ar != VK_SUCCESS || !ma.mapped) {
        if (ar == VK_SUCCESS) gm_memory_pool_free(pool->mem_pool, &ma, 0ull);
        if (vk->destroy_buffer) vk->destroy_buffer(vkd->dev, vkb, NULL);
        return NULL;
    }

    if (vk->bind_buffer_memory(vkd->dev, vkb, ma.mem, ma.offset) != VK_SUCCESS) {
        gm_memory_pool_free(pool->mem_pool, &ma, 0ull);
        if (vk->destroy_buffer) vk->destroy_buffer(vkd->dev, vkb, NULL);
        return NULL;
    }

    VkDeviceAddress va = 0ull;
    if (vkd->feats.buffer_device_address && vk->get_buffer_device_address) {
        VkBufferDeviceAddressInfo ai = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = vkb,
        };
        va = vk->get_buffer_device_address(vkd->dev, &ai);
    }

    gm_bytes_chunk_t *c = (gm_bytes_chunk_t *)calloc(1u, sizeof(*c));
    if (!c) {
        gm_memory_pool_free(pool->mem_pool, &ma, 0ull);
        if (vk->destroy_buffer) vk->destroy_buffer(vkd->dev, vkb, NULL);
        return NULL;
    }
    c->vk_buf = vkb;
    c->mem = ma;
    c->gpu_va = va;
    c->mapped = ma.mapped;
    c->size = chunk_size;
    atomic_fetch_add_explicit(&pool->chunks_created, 1ull, memory_order_relaxed);
    return c;
}

static void gm_bytes_destroy_list(gm_bytes_pool_t *pool, gm_bytes_chunk_t *list) {
    while (list) {
        gm_bytes_chunk_t *next = list->next;
        list->next = NULL;
        gm_bytes_chunk_destroy_now(pool, list, 0ull);
        list = next;
    }
}

static uint32_t gm_bytes_pool_reap_locked(gm_bytes_pool_t *pool, uint64_t completed_serial,
                                          gm_bytes_chunk_t **trim_list_out) {
    uint32_t reaped = 0u;
    gm_bytes_chunk_t **pp = &pool->retired_list;
    while (*pp) {
        gm_bytes_chunk_t *c = *pp;
        if (c->retire_serial <= completed_serial) {
            *pp = c->next;
            c->retire_serial = 0ull;
            if (c->mem.is_device_local) {
                /* Never retain BAR0 OOM-spill chunks in free_list: BAR0 WC chunks incur
                 * slower CPU writes and a submit-boundary PCIe WC drain, so destroy once
                 * GPU finishes and let subsequent CBs return to HOST_CACHED GTT. */
                if (pool->cached_bytes >= c->size) pool->cached_bytes -= c->size;
                else pool->cached_bytes = 0ull;
                c->next = *trim_list_out;
                *trim_list_out = c;
            } else {
                c->next = pool->free_list;
                pool->free_list = c;
            }
            reaped++;
        } else {
            pp = &c->next;
        }
    }
    /* Trim excess completed chunks strictly from free_list (never in-flight retired_list). */
    while (pool->cached_bytes > pool->max_cached_bytes && pool->free_list != NULL) {
        gm_bytes_chunk_t *victim = pool->free_list;
        pool->free_list = victim->next;
        if (pool->cached_bytes >= victim->size) pool->cached_bytes -= victim->size;
        else pool->cached_bytes = 0ull;
        victim->next = *trim_list_out;
        *trim_list_out = victim;
    }
    return reaped;
}

int gm_bytes_pool_init(gm_bytes_pool_t *pool, gm_vk_device_t *vkd, gm_memory_pool_t *mem_pool,
                       uint64_t default_chunk_bytes, uint64_t max_cached_bytes) {
    if (!pool || !vkd || !mem_pool) return -EINVAL;
    memset(pool, 0, sizeof(*pool));
    pool->vkd = vkd;
    pool->mem_pool = mem_pool;
    pool->default_chunk_bytes = default_chunk_bytes ? gm_align_up_u64(default_chunk_bytes, GM_BYTES_RING_ALIGN)
                                                    : GM_BYTES_RING_DEFAULT_CHUNK_BYTES;
    if (pool->default_chunk_bytes < GM_BYTES_RING_INLINE_MAX) {
        pool->default_chunk_bytes = GM_BYTES_RING_INLINE_MAX;
    }
    pool->max_cached_bytes = max_cached_bytes ? max_cached_bytes : GM_BYTES_RING_DEFAULT_POOL_CAP;
    pool->next_chunk_id = 1u;
    gm_mutex_init(&pool->mu, GM_LOCK_RANK_CACHE, "bytes_ring_pool_mu");
    pool->initialized = true;
    return 0;
}

void gm_bytes_pool_destroy(gm_bytes_pool_t *pool) {
    if (!pool || !pool->initialized) return;
    gm_mutex_lock(&pool->mu);
    gm_bytes_chunk_t *f = pool->free_list;
    gm_bytes_chunk_t *r = pool->retired_list;
    pool->free_list = NULL;
    pool->retired_list = NULL;
    pool->cached_bytes = 0ull;
    pool->initialized = false;
    gm_mutex_unlock(&pool->mu);

    while (f) {
        gm_bytes_chunk_t *next = f->next;
        gm_bytes_chunk_destroy_now(pool, f, 0ull);
        f = next;
    }
    while (r) {
        gm_bytes_chunk_t *next = r->next;
        gm_bytes_chunk_destroy_now(pool, r, r->retire_serial);
        r = next;
    }
    gm_mutex_destroy(&pool->mu);
}

uint32_t gm_bytes_pool_reap(gm_bytes_pool_t *pool, uint64_t completed_serial) {
    if (!pool || !pool->initialized) return 0u;
    gm_bytes_chunk_t *trim_list = NULL;
    gm_mutex_lock(&pool->mu);
    uint32_t reaped = gm_bytes_pool_reap_locked(pool, completed_serial, &trim_list);
    gm_mutex_unlock(&pool->mu);
    gm_bytes_destroy_list(pool, trim_list);
    return reaped;
}

uint32_t gm_bytes_pool_drain_idle(gm_bytes_pool_t *pool, uint64_t completed_serial) {
    if (!pool || !pool->initialized) return 0u;
    gm_bytes_chunk_t *trim_list = NULL;
    gm_bytes_chunk_t *idle_list = NULL;
    uint32_t drained = 0u;
    gm_mutex_lock(&pool->mu);
    (void)gm_bytes_pool_reap_locked(pool, completed_serial, &trim_list);
    idle_list = pool->free_list;
    pool->free_list = NULL;
    for (gm_bytes_chunk_t *c = idle_list; c != NULL; c = c->next) {
        if (pool->cached_bytes >= c->size) pool->cached_bytes -= c->size;
        else pool->cached_bytes = 0ull;
        drained++;
    }
    gm_mutex_unlock(&pool->mu);
    gm_bytes_destroy_list(pool, trim_list);
    gm_bytes_destroy_list(pool, idle_list);
    return drained;
}

static gm_bytes_chunk_t *gm_bytes_pool_acquire(gm_bytes_pool_t *pool, uint64_t min_bytes,
                                               uint64_t completed_serial) {
    if (!pool || !pool->initialized) return NULL;
    uint64_t eff_completed = completed_serial;
    if (pool->mem_pool && pool->mem_pool->poll_extra_fn && gm_lock_tls()->depth == 0u) {
        uint64_t before_comp = atomic_load_explicit(&pool->mem_pool->completed_serial, memory_order_acquire);
        pool->mem_pool->poll_extra_fn(pool->mem_pool->poll_extra_ctx);
        uint64_t after_comp = atomic_load_explicit(&pool->mem_pool->completed_serial, memory_order_acquire);
        if (after_comp > before_comp && after_comp > eff_completed) {
            eff_completed = after_comp;
        }
    }
    gm_bytes_chunk_t *trim_list = NULL;
    gm_mutex_lock(&pool->mu);
    (void)gm_bytes_pool_reap_locked(pool, eff_completed, &trim_list);

    gm_bytes_chunk_t **pp = &pool->free_list;
    gm_bytes_chunk_t *best = NULL;
    gm_bytes_chunk_t **best_pp = NULL;
    while (*pp) {
        gm_bytes_chunk_t *c = *pp;
        if (c->size >= min_bytes) {
            if (!best || c->size < best->size) {
                best = c;
                best_pp = pp;
                if (c->size == min_bytes) break;
            }
        }
        pp = &c->next;
    }
    if (best) {
        *best_pp = best->next;
        best->next = NULL;
        if (pool->cached_bytes >= best->size) pool->cached_bytes -= best->size;
        else pool->cached_bytes = 0ull;
        atomic_fetch_add_explicit(&pool->chunks_recycled, 1ull, memory_order_relaxed);
        gm_mutex_unlock(&pool->mu);
        gm_bytes_destroy_list(pool, trim_list);
        return best;
    }
    uint32_t cid = pool->next_chunk_id++;
    gm_mutex_unlock(&pool->mu);
    gm_bytes_destroy_list(pool, trim_list);

    gm_bytes_chunk_t *fresh = gm_bytes_chunk_create(pool, min_bytes);
    if (fresh) fresh->chunk_id = cid;
    return fresh;
}

static void gm_bytes_pool_return_chunk(gm_bytes_pool_t *pool, gm_bytes_chunk_t *c,
                                       uint64_t retire_serial) {
    if (!c) return;
    if (!pool || !pool->initialized) {
        gm_bytes_chunk_destroy_now(pool, c, retire_serial);
        return;
    }
    gm_mutex_lock(&pool->mu);
    if (!pool->initialized) {
        gm_mutex_unlock(&pool->mu);
        gm_bytes_chunk_destroy_now(pool, c, retire_serial);
        return;
    }
    /* Never call vkDestroyBuffer synchronously on an in-flight GPU chunk (retire_serial != 0).
     * Excess chunks and BAR0 OOM-spill chunks destroy immediately when idle (retire_serial == 0),
     * or queue on retired_list and trim once GPU completes so BAR0 WC chunks never stick in free_list. */
    if (retire_serial == 0ull &&
        (c->mem.is_device_local || pool->cached_bytes + c->size > pool->max_cached_bytes)) {
        gm_mutex_unlock(&pool->mu);
        gm_bytes_chunk_destroy_now(pool, c, 0ull);
        return;
    }
    c->retire_serial = retire_serial;
    pool->cached_bytes += c->size;
    if (retire_serial == 0ull) {
        c->next = pool->free_list;
        pool->free_list = c;
    } else {
        c->next = pool->retired_list;
        pool->retired_list = c;
    }
    gm_mutex_unlock(&pool->mu);
}

void gm_bytes_ring_init(gm_bytes_ring_t *ring, gm_bytes_pool_t *pool) {
    if (!ring) return;
    memset(ring, 0, sizeof(*ring));
    ring->pool = pool;
    ring->next_chunk_bytes = (pool && pool->default_chunk_bytes)
        ? pool->default_chunk_bytes : GM_BYTES_RING_DEFAULT_CHUNK_BYTES;
}

static bool gm_bytes_ring_track_chunk(gm_bytes_ring_t *ring, gm_bytes_chunk_t *c) {
    if (ring->chunk_count < GM_BYTES_RING_INLINE_CHUNKS && !ring->heap_chunks) {
        ring->inline_chunks[ring->chunk_count++] = c;
        return true;
    }
    if (!ring->heap_chunks) {
        uint32_t cap = GM_BYTES_RING_INLINE_CHUNKS * 2u;
        gm_bytes_chunk_t **arr = (gm_bytes_chunk_t **)malloc(cap * sizeof(*arr));
        if (!arr) return false;
        memcpy(arr, ring->inline_chunks, ring->chunk_count * sizeof(*arr));
        ring->heap_chunks = arr;
        ring->heap_cap = cap;
    } else if (ring->chunk_count == ring->heap_cap) {
        uint32_t cap = ring->heap_cap * 2u;
        gm_bytes_chunk_t **arr = (gm_bytes_chunk_t **)realloc(ring->heap_chunks, cap * sizeof(*arr));
        if (!arr) return false;
        ring->heap_chunks = arr;
        ring->heap_cap = cap;
    }
    ring->heap_chunks[ring->chunk_count++] = c;
    return true;
}

bool gm_bytes_ring_alloc(gm_bytes_ring_t *ring,
                         const void *bytes,
                         uint64_t len,
                         uint64_t completed_serial,
                         gm_bytes_slice_t *out_slice) {
    if (out_slice) memset(out_slice, 0, sizeof(*out_slice));
    if (!ring || !ring->pool || !ring->pool->initialized || !bytes || len == 0ull)
        return false;

    /* Fail-closed overflow threshold: payloads > 4096 B fall back to standalone buffer. */
    if (len > GM_BYTES_RING_INLINE_MAX) {
        ring->overflow_fallbacks++;
        return false;
    }

    uint64_t aligned = gm_align_up_u64(len, GM_BYTES_RING_ALIGN);
    if (aligned == 0ull) {
        ring->overflow_fallbacks++;
        return false;
    }

    if (!ring->cur_chunk || ring->cur_offset > ring->cur_chunk->size ||
        aligned > ring->cur_chunk->size - ring->cur_offset) {
        uint64_t want = ring->next_chunk_bytes;
        if (want < aligned) want = aligned;
        gm_bytes_chunk_t *next = gm_bytes_pool_acquire(ring->pool, want, completed_serial);
        if (!next) {
            ring->overflow_fallbacks++;
            return false;
        }
        if (!gm_bytes_ring_track_chunk(ring, next)) {
            gm_bytes_pool_return_chunk(ring->pool, next, 0ull);
            ring->overflow_fallbacks++;
            return false;
        }
        ring->cur_chunk = next;
        ring->cur_offset = 0ull;
        /* Exponentially grow subsequent overflow chunks up to GM_BYTES_RING_MAX_CHUNK_BYTES. */
        if (ring->next_chunk_bytes < GM_BYTES_RING_MAX_CHUNK_BYTES) {
            uint64_t doubled = ring->next_chunk_bytes * 2ull;
            ring->next_chunk_bytes = (doubled > GM_BYTES_RING_MAX_CHUNK_BYTES)
                ? GM_BYTES_RING_MAX_CHUNK_BYTES : doubled;
        }
    }

    uint64_t off = ring->cur_offset;
    uint8_t *dst = (uint8_t *)ring->cur_chunk->mapped + off;
    memcpy(dst, bytes, (size_t)len);
    if (ring->cur_chunk->mem.is_device_local) {
        if (!ring->bar0_dirty && ring->pool && ring->pool->vkd) {
            (void)gm_vk_note_hic_host_write(ring->pool->vkd);
        }
        ring->bar0_dirty = true;
        ring->bar0_last_ptr = dst;
    }
    ring->cur_offset = off + aligned;
    ring->bytes_allocated += aligned;
    ring->alloc_count++;

    if (out_slice) {
        out_slice->chunk = ring->cur_chunk;
        out_slice->vk_buf = ring->cur_chunk->vk_buf;
        out_slice->gpu_va = ring->cur_chunk->gpu_va ? (ring->cur_chunk->gpu_va + off) : 0ull;
        out_slice->offset = off;
        out_slice->size = len;
        out_slice->aligned_size = aligned;
        out_slice->mapped = dst;
    }
    return true;
}

bool gm_bytes_ring_flush_bar0_if_dirty(gm_bytes_ring_t *ring) {
    if (!ring || !ring->bar0_dirty) return false;
    void *ptr = ring->bar0_last_ptr;
    gm_vk_device_t *vkd = (ring->pool && ring->pool->vkd) ? ring->pool->vkd : NULL;
    ring->bar0_dirty = false;
    ring->bar0_last_ptr = NULL;
    /* Every slice starts at a 256-byte-aligned offset inside a >= 4 KiB mapped slab,
     * so a 4-byte PCIe BAR0 readback at ptr is always in-bounds even when len < 4. */
    gm_bar0_wc_flush_after_memset(vkd, ptr, sizeof(uint32_t));
    ring->bar0_flush_count++;
    if (ring->pool) {
        atomic_fetch_add_explicit(&ring->pool->bar0_flushes, 1ull, memory_order_relaxed);
    }
    return true;
}

void gm_bytes_ring_retire(gm_bytes_ring_t *ring, uint64_t retire_serial) {
    if (!ring) return;
    gm_bytes_chunk_t **list = ring->heap_chunks ? ring->heap_chunks : ring->inline_chunks;
    for (uint32_t i = 0u; i < ring->chunk_count; ++i) {
        gm_bytes_pool_return_chunk(ring->pool, list[i], retire_serial);
    }
    free(ring->heap_chunks);
    gm_bytes_pool_t *pool = ring->pool;
    memset(ring, 0, sizeof(*ring));
    ring->pool = pool;
    ring->next_chunk_bytes = (pool && pool->default_chunk_bytes)
        ? pool->default_chunk_bytes : GM_BYTES_RING_DEFAULT_CHUNK_BYTES;
}
