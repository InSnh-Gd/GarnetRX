/*
 * gm_managed_lifecycle.c - Implementation of BDA-safe adaptive dual-copy
 * Managed buffers and 85%/70% hysteresis idle VRAM shadow-demotion.
 */
#include "gm_managed_lifecycle.h"

static bool gm_mgr_env_zero(const gm_vk_device_t *vkd, const char *key) {
    const char *v = (vkd && vkd->plat.getenv_fn)
        ? vkd->plat.getenv_fn(vkd->plat.ctx, key) : getenv(key);
    return v && strcmp(v, "0") == 0;
}

static bool gm_mgr_env_one(const gm_vk_device_t *vkd, const char *key) {
    const char *v = (vkd && vkd->plat.getenv_fn)
        ? vkd->plat.getenv_fn(vkd->plat.ctx, key) : getenv(key);
    return v && strcmp(v, "1") == 0;
}

static VkBufferUsageFlags gm_full_managed_usage(const gm_vk_device_t *vkd) {
    VkBufferUsageFlags u =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
        VK_BUFFER_USAGE_TRANSFER_DST_BIT |
        VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    if (vkd && vkd->feats.buffer_device_address)
        u |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    return u;
}

uint64_t gm_managed_usable_vram(uint64_t working_set_bytes) {
    uint64_t quarter = working_set_bytes >> 2;
    uint64_t reserve = quarter > GARNET_MANAGED_VRAM_RESERVE_MIN
        ? quarter : GARNET_MANAGED_VRAM_RESERVE_MIN;
    return (working_set_bytes > reserve) ? (working_set_bytes - reserve) : 0ull;
}

uint64_t gm_managed_high_watermark(uint64_t working_set_bytes) {
    uint64_t usable = gm_managed_usable_vram(working_set_bytes);
    return (usable / 100ull) * GM_MANAGED_HIGH_WATER_PCT +
           ((usable % 100ull) * GM_MANAGED_HIGH_WATER_PCT) / 100ull;
}

uint64_t gm_managed_low_watermark(uint64_t working_set_bytes) {
    uint64_t usable = gm_managed_usable_vram(working_set_bytes);
    return (usable / 100ull) * GM_MANAGED_LOW_WATER_PCT +
           ((usable % 100ull) * GM_MANAGED_LOW_WATER_PCT) / 100ull;
}

uint64_t gm_managed_headroom_cap(const gm_managed_mgr_t *mgr) {
    if (!mgr || !mgr->pool) return 0ull;
    uint64_t vram = atomic_load_explicit(&mgr->pool->vram_alloc_total, memory_order_acquire);
    uint64_t cap = garnet_managed_dualcopy_headroom_cap(mgr->working_set_bytes, vram);
    return (cap >= GM_MANAGED_MIN_BYTES) ? cap : 0ull;
}

void gm_managed_mgr_init(gm_managed_mgr_t *mgr,
                         gm_vk_device_t *vkd,
                         gm_memory_pool_t *pool,
                         uint64_t working_set_bytes) {
    if (!mgr) return;
    memset(mgr, 0, sizeof(*mgr));
    mgr->vkd = vkd;
    mgr->pool = pool;
    mgr->working_set_bytes = working_set_bytes;
    mgr->next_buf_id = 1ull;
    gm_mutex_init(&mgr->mu, GM_LOCK_RANK_POOL, "managed_dirty_mu");
    pthread_mutex_init(&mgr->submit_mu, NULL);
    atomic_init(&mgr->any_dirty_count, 0u);
    atomic_init(&mgr->managed_upload, 0ull);
    atomic_init(&mgr->managed_completed_seq, 0ull);
    atomic_init(&mgr->prep_active, 0u);

    if (vkd && vkd->feats.timeline_semaphore && vkd->vk.create_semaphore) {
        VkSemaphoreTypeCreateInfo tci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue = 0ull,
        };
        VkSemaphoreCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &tci,
        };
        VkSemaphore sem = VK_NULL_HANDLE;
        if (vkd->vk.create_semaphore(vkd->dev, &sci, NULL, &sem) == VK_SUCCESS) {
            mgr->managed_timeline = sem;
            if (vkd->vk.radv_export_timeline_syncobj_v1) {
                uint32_t kh = 0u;
                if (vkd->vk.radv_export_timeline_syncobj_v1(vkd->dev, sem, &kh) == 0 && kh != 0u) {
                    mgr->managed_tl_khandle = kh;
                }
            }
        }
    }

    mgr->dualcopy_enabled = !gm_mgr_env_zero(vkd, "GARNET_MANAGED_DUALCOPY");
    const bool env_zero = gm_mgr_env_zero(vkd, "GARNET_MANAGED_ADAPTIVE");
    const bool env_one  = gm_mgr_env_one(vkd, "GARNET_MANAGED_ADAPTIVE");
    const bool full_bar_eager_ok = vkd && vkd->bar.full_bar &&
                                   gm_managed_usable_vram(working_set_bytes) >= GM_MANAGED_MIN_BYTES;
    /* Eager creation-time VRAM promotion is default on Full-BAR non-WindowServer GPUs
     * with usable VRAM headroom; Small-BAR / low-headroom defaults to lazy adaptive
     * unless GARNET_MANAGED_ADAPTIVE=0 is explicitly set, and GARNET_MANAGED_ADAPTIVE=1
     * opts into lazy adaptive mode. WindowServer stays off. */
    mgr->adaptive_enabled = vkd && !vkd->is_ws && !env_zero && (env_one || !full_bar_eager_ok);

    int vram_only = -1, vram_vis = -1, gtt = -1;
    if (vkd) {
        vram_only = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        vram_vis  = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0u, 0u);
        gtt       = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (gtt < 0) {
            gtt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, 0u);
        }
        garnet_managed_choose_vram_memtypes(vkd->bar.full_bar ? 1 : 0,
                                            vram_vis, vram_only,
                                            &mgr->vram_primary_mt,
                                            &mgr->vram_fallback_mt);
    }
    mgr->gtt_mt = gtt;
}

void gm_managed_mgr_destroy(gm_managed_mgr_t *mgr) {
    if (!mgr) return;
    if (mgr->managed_timeline != VK_NULL_HANDLE && mgr->vkd && mgr->vkd->vk.destroy_semaphore) {
        mgr->vkd->vk.destroy_semaphore(mgr->vkd->dev, mgr->managed_timeline, NULL);
        mgr->managed_timeline = VK_NULL_HANDLE;
    }
    pthread_mutex_destroy(&mgr->submit_mu);
    gm_mutex_destroy(&mgr->mu);
    memset(mgr, 0, sizeof(*mgr));
}

static void gm_mgr_list_push(gm_managed_mgr_t *mgr, gm_managed_buf_t *b) {
    b->prev = mgr->tail;
    b->next = NULL;
    if (mgr->tail) mgr->tail->next = b;
    else mgr->head = b;
    mgr->tail = b;
    mgr->buf_count++;
}

static void gm_mgr_list_remove(gm_managed_mgr_t *mgr, gm_managed_buf_t *b) {
    if (b->prev) b->prev->next = b->next;
    else if (mgr->head == b) mgr->head = b->next;
    if (b->next) b->next->prev = b->prev;
    else if (mgr->tail == b) mgr->tail = b->prev;
    b->prev = NULL;
    b->next = NULL;
    if (mgr->buf_count > 0u) mgr->buf_count--;
}

static VkResult gm_create_vk_buf_bound(gm_vk_device_t *vkd,
                                       gm_memory_pool_t *pool,
                                       uint64_t length,
                                       int mem_type,
                                       bool map_host,
                                       bool zero_fill,
                                       VkBuffer *out_buf,
                                       gm_mem_alloc_t *out_mem,
                                       VkDeviceAddress *out_va) {
    const uint32_t qfis[2] = { vkd->gfx_qfi, vkd->compute_qfi };
    const bool concurrent_q = (vkd->async_compute_on && vkd->gfx_qfi != vkd->compute_qfi);
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = length,
        .usage = gm_full_managed_usage(vkd),
        .sharingMode = concurrent_q ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrent_q ? 2u : 0u,
        .pQueueFamilyIndices = concurrent_q ? qfis : NULL,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    VkResult r = vkd->vk.create_buffer(vkd->dev, &bci, NULL, &buf);
    if (r != VK_SUCCESS) return r;

    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));
    mr.size = length;
    mr.alignment = 256ull;
    if (vkd->vk.get_buffer_memory_requirements)
        vkd->vk.get_buffer_memory_requirements(vkd->dev, buf, &mr);

    gm_mem_alloc_t mem;
    const bool allow_suballoc = (length <= GM_POOL_SUBALLOC_MAX_BYTES);
    r = gm_memory_pool_alloc(pool, (uint32_t)mem_type, mr.size, mr.alignment,
                             map_host, zero_fill, allow_suballoc, &mem);
    if (r != VK_SUCCESS) {
        if (vkd->vk.destroy_buffer) vkd->vk.destroy_buffer(vkd->dev, buf, NULL);
        return r;
    }

    r = vkd->vk.bind_buffer_memory(vkd->dev, buf, mem.mem, mem.offset);
    if (r != VK_SUCCESS) {
        gm_memory_pool_free(pool, &mem, 0ull);
        if (vkd->vk.destroy_buffer) vkd->vk.destroy_buffer(vkd->dev, buf, NULL);
        return r;
    }

    VkDeviceAddress va = 0ull;
    if (vkd->feats.buffer_device_address && vkd->vk.get_buffer_device_address) {
        VkBufferDeviceAddressInfo ai = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = buf,
        };
        va = vkd->vk.get_buffer_device_address(vkd->dev, &ai);
    }

    *out_buf = buf;
    *out_mem = mem;
    if (out_va) *out_va = va;
    return VK_SUCCESS;
}

VkResult gm_managed_buf_create(gm_managed_mgr_t *mgr,
                               uint64_t length,
                               bool has_init_bytes,
                               const void *init_data,
                               gm_managed_buf_t *out) {
    if (!mgr || !mgr->vkd || !mgr->pool || !out || length == 0ull || mgr->gtt_mt < 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    memset(out, 0, sizeof(*out));
    out->length = length;
    out->storage_mode = GM_STORAGE_MANAGED;
    out->init_bytes = has_init_bytes;
    atomic_init(&out->bda_pinned, false);
    atomic_init(&out->bda_pin_state, 0u);
    atomic_init(&out->encode_refs, 0u);
    atomic_init(&out->backing_gen, 1u);
    atomic_init(&out->gpu_touches, 0u);
    atomic_init(&out->touches_since_modify, 0u);
    atomic_init(&out->write_then_sync_count, 0u);
    out->write_then_sync_demoted = false;
    atomic_init(&out->last_use_serial, 0ull);
    atomic_init(&out->last_use_ns, 0ull);

    /* Prefer cached-GTT shadow so contents pointer is immutable; on Full-BAR GTT OOM,
     * fall back to a single-copy host-visible BAR0 VRAM buffer rather than returning nil. */
    bool bar0_single_copy = false;
    VkResult r = gm_create_vk_buf_bound(mgr->vkd, mgr->pool, length, mgr->gtt_mt,
                                        true, !has_init_bytes,
                                        &out->shadow_buf, &out->shadow_mem, &out->shadow_va);
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY &&
        mgr->vkd->bar.full_bar &&
        mgr->vkd->bar.shared_vram_mode != GM_SHARED_VRAM_FORCE_OFF &&
        mgr->vram_primary_mt >= 0 &&
        mgr->vram_primary_mt != mgr->gtt_mt &&
        (uint32_t)mgr->vram_primary_mt < mgr->vkd->mem_props.memoryTypeCount) {
        const VkMemoryPropertyFlags need =
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if ((mgr->vkd->mem_props.memoryTypes[mgr->vram_primary_mt].propertyFlags & need) == need) {
            r = gm_create_vk_buf_bound(mgr->vkd, mgr->pool, length, mgr->vram_primary_mt,
                                       true, !has_init_bytes,
                                       &out->shadow_buf, &out->shadow_mem, &out->shadow_va);
            if (r == VK_SUCCESS) bar0_single_copy = true;
        }
    }
    if (r != VK_SUCCESS) return r;

    out->vram_single_copy = bar0_single_copy;
    out->contents = out->shadow_mem.mapped;
    if (has_init_bytes && init_data && out->contents) {
        if (bar0_single_copy &&
            gm_vk_mem_type_is_wc_bar0(&mgr->vkd->mem_props, (uint32_t)mgr->vram_primary_mt)) {
            gm_wc_memcpy(out->contents, init_data, (size_t)length);
            gm_wc_sfence();
        } else {
            memcpy(out->contents, init_data, (size_t)length);
            if (bar0_single_copy) gm_wc_sfence();
        }
    }

    out->active_buf = out->shadow_buf;
    out->active_va  = out->shadow_va;

    gm_mutex_lock(&mgr->mu);
    if (out->id == 0ull) {
        if (mgr->next_buf_id == 0ull) mgr->next_buf_id = 1ull;
        out->id = mgr->next_buf_id++;
    }
    if (bar0_single_copy) mgr->vram_single_copy_fallbacks++;
    gm_mgr_list_push(mgr, out);
    gm_mutex_unlock(&mgr->mu);

    /* Default eager dual-copy VRAM allocation for >= GM_MANAGED_MIN_BYTES (64 KiB) within headroom. */
    if (!bar0_single_copy && mgr->dualcopy_enabled && !mgr->adaptive_enabled &&
        length >= GM_MANAGED_MIN_BYTES && mgr->vram_primary_mt >= 0 &&
        mgr->vram_primary_mt != mgr->gtt_mt) {
        uint64_t now_ns = mgr->vkd->plat.now_ns_fn
            ? mgr->vkd->plat.now_ns_fn(mgr->vkd->plat.ctx) : gm_posix_now_ns(NULL);
        (void)gm_managed_promote_vram(mgr, out, now_ns);
    }
    return VK_SUCCESS;
}

void gm_managed_buf_destroy(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf, uint64_t retire_serial) {
    if (!mgr || !buf) return;
    gm_mutex_lock(&mgr->mu);
    buf->destroying = true;
    /* Wait for any concurrent promotion or demotion on this buffer to finish before freeing. */
    while (buf->demoting || buf->promoting) {
        gm_mutex_unlock(&mgr->mu);
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000L };
        nanosleep(&ts, NULL);
        gm_mutex_lock(&mgr->mu);
    }
    if (buf->dirty.count > 0u) {
        atomic_fetch_sub_explicit(&mgr->any_dirty_count, 1u, memory_order_acq_rel);
    }
    garnet_managed_dirty_destroy(&buf->dirty);
    gm_mgr_list_remove(mgr, buf);
    gm_mutex_unlock(&mgr->mu);

    if (buf->managed_dual && buf->vram_buf != VK_NULL_HANDLE) {
        if (buf->vram_mem.pooled) {
            gm_memory_pool_defer_buffer(mgr->pool, buf->vram_buf, VK_NULL_HANDLE, 0ull, 0u, false, retire_serial);
            gm_memory_pool_free(mgr->pool, &buf->vram_mem, retire_serial);
        } else {
            gm_memory_pool_account_logical(mgr->pool, -(int64_t)buf->vram_mem.size);
            gm_memory_pool_defer_buffer(mgr->pool, buf->vram_buf, buf->vram_mem.mem,
                                        buf->vram_mem.size, buf->vram_mem.mem_type,
                                        buf->vram_mem.is_device_local, retire_serial);
        }
        buf->vram_buf = VK_NULL_HANDLE;
        memset(&buf->vram_mem, 0, sizeof(buf->vram_mem));
    }
    if (buf->shadow_buf != VK_NULL_HANDLE) {
        /* Route GTT shadow memory through gm_memory_pool_free so 256 KiB Managed buffers recycle
         * without kernel GTT BO churn and pooled slab memory is never prematurely unmapped/freed. */
        gm_memory_pool_defer_buffer(mgr->pool, buf->shadow_buf, VK_NULL_HANDLE, 0ull, 0u, false, retire_serial);
        gm_memory_pool_free(mgr->pool, &buf->shadow_mem, retire_serial);
        buf->shadow_buf = VK_NULL_HANDLE;
        memset(&buf->shadow_mem, 0, sizeof(buf->shadow_mem));
    }
    buf->active_buf = VK_NULL_HANDLE;
    buf->active_va = 0ull;
    buf->contents = NULL;
}

static VkResult gm_managed_promote_vram_ex(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                           uint64_t now_ns, bool allow_pinning_state);

VkDeviceAddress gm_managed_internal_va(const gm_managed_buf_t *buf) {
    /* Internal transient lookup: NEVER pins bda_pinned. */
    return buf ? buf->active_va : 0ull;
}

enum {
    GM_BDA_UNPINNED = 0u,
    GM_BDA_PINNING  = 1u,
    GM_BDA_PINNED   = 2u,
};

static inline bool gm_managed_is_pinned(const gm_managed_buf_t *buf) {
    return atomic_load_explicit(&buf->bda_pin_state, memory_order_acquire) != GM_BDA_UNPINNED ||
           atomic_load_explicit(&buf->bda_pinned, memory_order_acquire);
}

VkDeviceAddress gm_managed_pin_bda(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                   gm_bda_pin_site_t site) {
    (void)site;
    if (!buf) return 0ull;
    uint8_t cur = atomic_load_explicit(&buf->bda_pin_state, memory_order_acquire);
    if (cur == GM_BDA_PINNED) return buf->active_va;

    uint8_t expected = GM_BDA_UNPINNED;
    if (atomic_compare_exchange_strong_explicit(&buf->bda_pin_state, &expected, GM_BDA_PINNING,
                                                memory_order_acq_rel, memory_order_acquire)) {
        /* Wait for any in-flight demotion to settle before freezing GPU VA forever.
         * Fast-path: non-dualcopy or sub-threshold buffers never promote/demote. */
        if (mgr && mgr->dualcopy_enabled && buf->length >= GM_MANAGED_MIN_BYTES) {
            for (;;) {
                gm_mutex_lock(&mgr->mu);
                bool busy = buf->demoting || buf->promoting;
                gm_mutex_unlock(&mgr->mu);
                if (!busy) break;
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000L };
                nanosleep(&ts, NULL);
            }
        }
        /* Exclusive winner: perform one-time placement decision before freezing GPU VA forever.
         * Promote to VRAM even when init_bytes || host_modified (gm_managed_promote_vram_ex
         * queues the initial shadow -> vram upload) so initialized BDA buffers never trap in GTT. */
        if (mgr && mgr->dualcopy_enabled && !buf->managed_dual && !buf->vram_single_copy &&
            !buf->in_encode_segment && buf->length >= GM_MANAGED_MIN_BYTES) {
            uint64_t now_ns = (mgr->vkd && mgr->vkd->plat.now_ns_fn)
                ? mgr->vkd->plat.now_ns_fn(mgr->vkd->plat.ctx) : gm_posix_now_ns(NULL);
            (void)gm_managed_promote_vram_ex(mgr, buf, now_ns, true);
        }
        atomic_store_explicit(&buf->bda_pinned, true, memory_order_release);
        atomic_store_explicit(&buf->bda_pin_state, GM_BDA_PINNED, memory_order_release);
        return buf->active_va;
    }

    while (atomic_load_explicit(&buf->bda_pin_state, memory_order_acquire) == GM_BDA_PINNING) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000L };
        nanosleep(&ts, NULL);
    }
    return buf->active_va;
}

bool gm_managed_did_modify_range(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                 uint64_t offset, uint64_t length) {
    if (!mgr || !buf || length == 0ull || offset >= buf->length) return false;
    if (length > buf->length - offset) length = buf->length - offset;

    atomic_store_explicit(&buf->touches_since_modify, 0u, memory_order_release);
    gm_mutex_lock(&mgr->mu);
    buf->host_modified = true;
    if (!buf->managed_dual) {
        bool wc_flush = buf->vram_single_copy || buf->shadow_mem.is_device_local;
        gm_mutex_unlock(&mgr->mu);
        if (wc_flush) gm_wc_sfence();
        return true;
    }
    const bool was_empty = (buf->dirty.count == 0u);
    int transitioned = garnet_managed_dirty_add(&buf->dirty, buf->length, offset, length);
    if (transitioned && was_empty && buf->dirty.count > 0u) {
        atomic_fetch_add_explicit(&mgr->any_dirty_count, 1u, memory_order_acq_rel);
    }
    bool ok = (buf->dirty.count > 0u);
    gm_mutex_unlock(&mgr->mu);
    return ok;
}

static VkResult gm_managed_promote_vram_ex(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                           uint64_t now_ns, bool allow_pinning_state) {
    if (!mgr || !buf || !mgr->vkd || !mgr->pool) return VK_ERROR_INITIALIZATION_FAILED;
    if (buf->is_heap || buf->is_imported || buf->vram_single_copy || buf->length < GM_MANAGED_MIN_BYTES)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    if (mgr->vram_primary_mt < 0 || mgr->vram_primary_mt == mgr->gtt_mt)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    gm_mutex_lock(&mgr->mu);
    if (!mgr->dualcopy_enabled || buf->managed_dual) {
        gm_mutex_unlock(&mgr->mu);
        return VK_SUCCESS;
    }
    /* Pre-encode boundary, concurrent transition, and BDA-pinning invariants. */
    if (buf->promoting || buf->demoting || buf->destroying ||
        buf->in_encode_segment || atomic_load_explicit(&buf->encode_refs, memory_order_acquire) > 0u) {
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }
    if (!allow_pinning_state) {
        if (gm_managed_is_pinned(buf)) {
            gm_mutex_unlock(&mgr->mu);
            return VK_ERROR_NOT_PERMITTED_KHR;
        }
    } else if (atomic_load_explicit(&buf->bda_pinned, memory_order_acquire)) {
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }

    /* Anti-thrash cooldown after demotion. */
    if (buf->last_demote_ns != 0ull && now_ns >= buf->last_demote_ns &&
        (now_ns - buf->last_demote_ns) < GM_MANAGED_REPROMOTE_COOL_NS) {
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    const uint64_t cap = gm_managed_headroom_cap(mgr);
    if (cap == 0ull || buf->length > cap) {
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    buf->promoting = true;
    gm_mutex_unlock(&mgr->mu);

    /* Allocate only the DEVICE_LOCAL VRAM half outside mgr->mu (both mgr->mu and pool_mu are Rank 5). */
    VkBuffer vbuf = VK_NULL_HANDLE;
    gm_mem_alloc_t vmem;
    memset(&vmem, 0, sizeof(vmem));
    VkDeviceAddress vva = 0ull;
    VkResult r = gm_create_vk_buf_bound(mgr->vkd, mgr->pool, buf->length, mgr->vram_primary_mt,
                                        false, false, &vbuf, &vmem, &vva);
    if (r != VK_SUCCESS && mgr->vram_fallback_mt >= 0) {
        r = gm_create_vk_buf_bound(mgr->vkd, mgr->pool, buf->length, mgr->vram_fallback_mt,
                                   false, false, &vbuf, &vmem, &vva);
    }
    if (r != VK_SUCCESS) {
        gm_mutex_lock(&mgr->mu);
        buf->promoting = false;
        gm_mutex_unlock(&mgr->mu);
        return r;
    }

    gm_mutex_lock(&mgr->mu);
    bool aborted = (buf->destroying || buf->demoting || buf->managed_dual ||
                    buf->in_encode_segment ||
                    atomic_load_explicit(&buf->encode_refs, memory_order_acquire) > 0u ||
                    (!allow_pinning_state && gm_managed_is_pinned(buf)) ||
                    (allow_pinning_state && atomic_load_explicit(&buf->bda_pinned, memory_order_acquire)));
    if (aborted) {
        buf->promoting = false;
        gm_mutex_unlock(&mgr->mu);
        if (mgr->vkd->vk.destroy_buffer)
            mgr->vkd->vk.destroy_buffer(mgr->vkd->dev, vbuf, NULL);
        gm_memory_pool_free(mgr->pool, &vmem, 0ull);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }

    buf->vram_buf = vbuf;
    buf->vram_mem = vmem;
    buf->vram_va  = vva;
    buf->active_buf = vbuf;
    buf->active_va  = vva;
    buf->managed_dual = true;
    buf->promoting = false;
    atomic_fetch_add_explicit(&buf->backing_gen, 1u, memory_order_acq_rel);
    atomic_store_explicit(&buf->last_use_ns, now_ns, memory_order_release);
    mgr->promotions_total++;

    /* Queue full shadow -> vram upload when host/GPU wrote shadow_buf or when vram_mem was
     * recycled from the VRAM pool (so untouched sub-ranges inherit zeroed shadow contents). */
    if (buf->init_bytes || buf->host_modified || buf->shadow_gpu_written || vmem.reused) {
        const bool was_empty = (buf->dirty.count == 0u);
        int transitioned = garnet_managed_dirty_add(&buf->dirty, buf->length, 0ull, buf->length);
        if (transitioned && was_empty && buf->dirty.count > 0u) {
            atomic_fetch_add_explicit(&mgr->any_dirty_count, 1u, memory_order_acq_rel);
        }
        buf->shadow_gpu_written = false;
    }
    gm_mutex_unlock(&mgr->mu);
    return VK_SUCCESS;
}

VkResult gm_managed_promote_vram(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf, uint64_t now_ns) {
    return gm_managed_promote_vram_ex(mgr, buf, now_ns, false);
}

gm_promote_reason_t gm_managed_on_pre_encode_touch_ex(gm_managed_mgr_t *mgr,
                                                      gm_managed_buf_t *buf,
                                                      bool is_gpu_write,
                                                      bool is_optimal_tex_wrap,
                                                      bool is_compute_use,
                                                      uint64_t now_ns) {
    if (!mgr || !buf) return GM_PROMOTE_NONE;
    uint32_t touches = atomic_fetch_add_explicit(&buf->gpu_touches, 1u, memory_order_acq_rel) + 1u;
    uint32_t since_mod = atomic_fetch_add_explicit(&buf->touches_since_modify, 1u, memory_order_acq_rel) + 1u;
    atomic_store_explicit(&buf->last_use_ns, now_ns, memory_order_release);
    if (is_gpu_write && buf->managed_dual)
        buf->vram_dirty_for_host = true;

    if (!mgr->dualcopy_enabled || buf->managed_dual || buf->vram_single_copy ||
        buf->in_encode_segment ||
        atomic_load_explicit(&buf->encode_refs, memory_order_acquire) > 0u ||
        buf->write_then_sync_demoted) {
        if (is_gpu_write && !buf->managed_dual) buf->shadow_gpu_written = true;
        return GM_PROMOTE_NONE;
    }
    if (gm_managed_is_pinned(buf) || buf->length < GM_MANAGED_MIN_BYTES) {
        if (is_gpu_write) buf->shadow_gpu_written = true;
        return GM_PROMOTE_NONE;
    }

    /* Above 70% low watermark after a demotion, require >= 4 touches before re-promoting. */
    if (buf->last_demote_ns != 0ull) {
        uint64_t vram = atomic_load_explicit(&mgr->pool->vram_alloc_total, memory_order_acquire);
        if (vram > gm_managed_low_watermark(mgr->working_set_bytes) &&
            touches < GM_MANAGED_HIGH_PRESS_TOUCHES) {
            if (is_gpu_write) buf->shadow_gpu_written = true;
            return GM_PROMOTE_NONE;
        }
    }

    gm_promote_reason_t reason = GM_PROMOTE_NONE;
    if (!mgr->adaptive_enabled) {
        reason = GM_PROMOTE_EAGER;
    } else if (is_optimal_tex_wrap) {
        reason = GM_PROMOTE_OPTIMAL_TEX_WRAP;
    } else if (!buf->init_bytes && !buf->host_modified && !buf->shadow_gpu_written) {
        reason = GM_PROMOTE_CLEAN_ZERO_DMA;
    } else if (since_mod >= 2u || is_gpu_write) {
        reason = GM_PROMOTE_MULTI_OR_WRITE;
    } else if (is_compute_use && mgr->vkd && mgr->vkd->bar.full_bar && mgr->pool) {
        uint64_t low_wm = gm_managed_low_watermark(mgr->working_set_bytes);
        uint64_t vram = atomic_load_explicit(&mgr->pool->vram_alloc_total, memory_order_acquire);
        if (vram < low_wm && buf->length <= (low_wm - vram)) {
            reason = GM_PROMOTE_COMPUTE_READ;
        }
    }

    if (reason == GM_PROMOTE_NONE) {
        if (is_gpu_write) buf->shadow_gpu_written = true;
        return GM_PROMOTE_NONE;
    }
    if (gm_managed_promote_vram(mgr, buf, now_ns) == VK_SUCCESS) {
        if (is_gpu_write) buf->vram_dirty_for_host = true;
        return reason;
    }
    if (is_gpu_write) buf->shadow_gpu_written = true;
    return GM_PROMOTE_NONE;
}

gm_promote_reason_t gm_managed_on_pre_encode_touch(gm_managed_mgr_t *mgr,
                                                   gm_managed_buf_t *buf,
                                                   bool is_gpu_write,
                                                   bool is_optimal_tex_wrap,
                                                   uint64_t now_ns) {
    return gm_managed_on_pre_encode_touch_ex(mgr, buf, is_gpu_write, is_optimal_tex_wrap, false, now_ns);
}

bool gm_managed_note_write_then_sync(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                     uint64_t retire_serial, uint64_t now_ns) {
    if (!mgr || !buf) return false;
    (void)retire_serial;
    (void)now_ns;
    (void)atomic_fetch_add_explicit(&buf->write_then_sync_count, 1u, memory_order_acq_rel);
    /* Do NOT clear vram_dirty_for_host here: a newer CB may have already encoded a GPU write
     * and set vram_dirty_for_host = true before this earlier CB retired. */
    return false;
}

static VkResult gm_managed_demote_to_gtt_ex(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                            uint64_t retire_serial, uint64_t now_ns,
                                            gm_managed_sync_copy_fn sync_fn, void *sync_ctx,
                                            bool caller_holds_demoting) {
    if (!mgr || !buf) return VK_SUCCESS;
    gm_mutex_lock(&mgr->mu);
    if (!buf->managed_dual) {
        gm_mutex_unlock(&mgr->mu);
        return VK_SUCCESS;
    }
    if ((!caller_holds_demoting && buf->demoting) || buf->promoting || buf->destroying ||
        buf->in_encode_segment || atomic_load_explicit(&buf->encode_refs, memory_order_acquire) > 0u ||
        buf->dirty.count > 0u) {
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }
    if (gm_managed_is_pinned(buf)) {
        mgr->demotions_skipped_pinned++;
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }
    bool was_dirty = buf->vram_dirty_for_host;
    if (was_dirty && !sync_fn) {
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }
    if (!caller_holds_demoting) buf->demoting = true;
    gm_mutex_unlock(&mgr->mu);

    /* If GPU wrote to VRAM and host hasn't synced, run Pass-2 sync copy first (outside mgr->mu). */
    if (was_dirty) {
        VkResult sr = sync_fn(sync_ctx, buf);
        if (sr != VK_SUCCESS) {
            if (!caller_holds_demoting) {
                gm_mutex_lock(&mgr->mu);
                buf->demoting = false;
                gm_mutex_unlock(&mgr->mu);
            }
            return sr;
        }
    }

    gm_mutex_lock(&mgr->mu);
    if (!buf->managed_dual || buf->destroying || buf->promoting ||
        buf->in_encode_segment || atomic_load_explicit(&buf->encode_refs, memory_order_acquire) > 0u ||
        buf->dirty.count > 0u || gm_managed_is_pinned(buf)) {
        if (!caller_holds_demoting) buf->demoting = false;
        gm_mutex_unlock(&mgr->mu);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }

    /* Zero-allocation swap back to existing full-usage GTT shadow. */
    VkBuffer old_vram_buf = buf->vram_buf;
    gm_mem_alloc_t old_vram_mem = buf->vram_mem;

    if (was_dirty) buf->vram_dirty_for_host = false;
    buf->active_buf = buf->shadow_buf;
    buf->active_va  = buf->shadow_va;
    buf->vram_buf   = VK_NULL_HANDLE;
    buf->vram_va    = 0ull;
    memset(&buf->vram_mem, 0, sizeof(buf->vram_mem));
    buf->managed_dual = false;
    buf->last_demote_ns = now_ns;
    atomic_store_explicit(&buf->gpu_touches, 0u, memory_order_release);
    atomic_fetch_add_explicit(&buf->backing_gen, 1u, memory_order_acq_rel);
    if (was_dirty) mgr->demotions_dirty_sync++;
    else mgr->demotions_clean++;
    if (!caller_holds_demoting) buf->demoting = false;
    gm_mutex_unlock(&mgr->mu);

    if (old_vram_mem.pooled) {
        gm_memory_pool_defer_buffer(mgr->pool, old_vram_buf, VK_NULL_HANDLE, 0ull, 0u, false, retire_serial);
        gm_memory_pool_free(mgr->pool, &old_vram_mem, retire_serial);
    } else {
        gm_memory_pool_account_logical(mgr->pool, -(int64_t)old_vram_mem.size);
        gm_memory_pool_defer_buffer(mgr->pool, old_vram_buf, old_vram_mem.mem,
                                    old_vram_mem.size, old_vram_mem.mem_type,
                                    old_vram_mem.is_device_local, retire_serial);
    }
    return VK_SUCCESS;
}

VkResult gm_managed_demote_to_gtt(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                  uint64_t retire_serial, uint64_t now_ns,
                                  gm_managed_sync_copy_fn sync_fn, void *sync_ctx) {
    return gm_managed_demote_to_gtt_ex(mgr, buf, retire_serial, now_ns, sync_fn, sync_ctx, false);
}

uint32_t gm_managed_sweep_demote(gm_managed_mgr_t *mgr,
                                 uint64_t completed_serial,
                                 uint64_t now_ns,
                                 bool emergency_oom,
                                 gm_managed_sync_copy_fn sync_fn,
                                 void *sync_ctx) {
    if (!mgr || !mgr->pool) return 0u;
    const uint64_t high_wm = gm_managed_high_watermark(mgr->working_set_bytes);
    const uint64_t low_wm  = gm_managed_low_watermark(mgr->working_set_bytes);
    const uint64_t cur_vram = atomic_load_explicit(&mgr->pool->vram_alloc_total, memory_order_acquire);
    if (!emergency_oom && cur_vram < high_wm) return 0u;

    const uint64_t min_idle = emergency_oom ? GM_MANAGED_OOM_IDLE_AGE_NS : GM_MANAGED_IDLE_AGE_NS;
    uint32_t demoted = 0u;

    /* Two-pass LRU-oldest-first sweep: Pass 0 = clean-only; Pass 1 = GPU-dirty sync-copy. */
    for (int pass = 0; pass < 2; ++pass) {
        for (;;) {
            uint64_t vram = atomic_load_explicit(&mgr->pool->vram_alloc_total, memory_order_acquire);
            if (!emergency_oom && vram <= low_wm) return demoted;

            gm_managed_buf_t *victim = NULL;
            uint64_t oldest_ns = UINT64_MAX;

            gm_mutex_lock(&mgr->mu);
            for (gm_managed_buf_t *b = mgr->head; b != NULL; b = b->next) {
                if (!b->managed_dual || b->in_encode_segment ||
                    atomic_load_explicit(&b->encode_refs, memory_order_acquire) > 0u ||
                    b->promoting || b->demoting || b->destroying || b->dirty.count > 0u) continue;
                if (gm_managed_is_pinned(b)) {
                    if (pass == 0) mgr->demotions_skipped_pinned++;
                    continue;
                }
                uint64_t use_ser = atomic_load_explicit(&b->last_use_serial, memory_order_acquire);
                if (use_ser > completed_serial) {
                    if (pass == 0) mgr->demotions_skipped_inflight++;
                    continue;
                }
                if (pass == 0 && b->vram_dirty_for_host) continue;
                if (pass == 1 && !b->vram_dirty_for_host) continue;

                uint64_t last_ns = atomic_load_explicit(&b->last_use_ns, memory_order_acquire);
                if (now_ns < last_ns || (now_ns - last_ns) < min_idle) continue;

                if (last_ns < oldest_ns) {
                    oldest_ns = last_ns;
                    victim = b;
                }
            }
            if (victim) victim->demoting = true;
            gm_mutex_unlock(&mgr->mu);

            if (!victim) break;
            VkResult dr = gm_managed_demote_to_gtt_ex(mgr, victim, completed_serial, now_ns,
                                                      sync_fn, sync_ctx, true);
            gm_mutex_lock(&mgr->mu);
            victim->demoting = false;
            gm_mutex_unlock(&mgr->mu);

            if (dr == VK_SUCCESS) {
                demoted++;
                if (emergency_oom && vram <= low_wm) return demoted;
            } else {
                break;
            }
        }
    }
    return demoted;
}

uint32_t gm_managed_drain_buf_dirty_locked(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                           garnet_managed_range_t *out_ranges, uint32_t max_ranges) {
    if (!mgr || !buf || !out_ranges || max_ranges == 0u) return 0u;
    uint32_t n = buf->dirty.count;
    if (n == 0u) return 0u;

    garnet_managed_range_t *arr = buf->dirty.heap_ranges ? buf->dirty.heap_ranges : buf->dirty.ranges;
    if (n <= max_ranges) {
        memcpy(out_ranges, arr, n * sizeof(*out_ranges));
        buf->dirty.count = 0u;
        atomic_fetch_sub_explicit(&mgr->any_dirty_count, 1u, memory_order_acq_rel);
        return n;
    }
    /* Never silently drop tail dirty ranges when n > max_ranges: copy max_ranges and
     * shift remaining ranges down so subsequent drains flush them cleanly. */
    memcpy(out_ranges, arr, max_ranges * sizeof(*out_ranges));
    uint32_t rem = n - max_ranges;
    memmove(arr, arr + max_ranges, rem * sizeof(*arr));
    buf->dirty.count = rem;
    return max_ranges;
}

uint32_t gm_managed_drain_buf_dirty(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                    garnet_managed_range_t *out_ranges, uint32_t max_ranges) {
    if (!mgr || !buf || !out_ranges || max_ranges == 0u) return 0u;
    gm_mutex_lock(&mgr->mu);
    uint32_t copy_n = gm_managed_drain_buf_dirty_locked(mgr, buf, out_ranges, max_ranges);
    gm_mutex_unlock(&mgr->mu);
    return copy_n;
}
