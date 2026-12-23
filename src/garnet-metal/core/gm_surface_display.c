/*
 * gm_surface_display.c - Implementation of CRC32, IOSurface import cache,
 * WindowServer OPTIMAL hi-pool VRAM surface cache, alias detection, resource ledger,
 * and rectangle helpers.
 */
#include "gm_surface_display.h"

/* ---- CRC32 ---- */

uint32_t gm_crc32_update(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = ~crc;
    for (size_t i = 0u; i < len; ++i) {
        c ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? ((c >> 1u) ^ 0xEDB88320u) : (c >> 1u);
        }
    }
    return ~c;
}

uint32_t gm_crc32(const void *data, size_t len) {
    return gm_crc32_update(0u, data, len);
}

uint32_t gm_surface_row_crc(const uint8_t *base, uint32_t width, uint32_t height,
                            uint32_t bpp, size_t bytes_per_row, uint32_t sample_rows) {
    if (!base || width == 0u || height == 0u || bpp == 0u || bytes_per_row < (size_t)width * bpp)
        return 0u;
    uint32_t rows = (sample_rows == 0u || sample_rows > height) ? height : sample_rows;
    uint32_t crc = 0u;
    size_t row_bytes = (size_t)width * bpp;
    for (uint32_t i = 0u; i < rows; ++i) {
        uint32_t y = (rows == height) ? i : (uint32_t)(((uint64_t)i * (uint64_t)height) / rows);
        crc = gm_crc32_update(crc, base + (size_t)y * bytes_per_row, row_bytes);
    }
    return crc;
}

/* ---- IOSurface Import & Linear VkImage Reuse Cache ---- */

static bool gm_imp_key_eq(const gm_imp_key_t *a, const gm_imp_key_t *b) {
    return a->iosurface_id == b->iosurface_id &&
           a->width == b->width &&
           a->height == b->height &&
           a->mtl_fmt == b->mtl_fmt &&
           a->bytes_per_row == b->bytes_per_row &&
           a->plane == b->plane &&
           a->host_base == b->host_base;
}

void gm_impcache_init(gm_impcache_t *c, gm_vk_device_t *vkd, bool is_ws, uint32_t fault_every) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->vkd = vkd;
    c->cap = is_ws ? GM_IMPCACHE_WS_CAP : GM_IMPCACHE_APP_CAP;
    const uint64_t vram_pool = vkd ? vkd->bar.vram_bytes : 0ull;
    c->byte_cap = gm_impcache_byte_cap_for_vram(vram_pool, is_ws);
    c->fault_inject_every = fault_every;
    c->entries = (gm_imp_entry_t *)calloc(c->cap, sizeof(*c->entries));
    /* Rank 4 (CACHE) strictly follows surface_mu (Rank 3) and precedes pool_mu (Rank 5). */
    gm_mutex_init(&c->mu, GM_LOCK_RANK_CACHE, "impcache_mu");
}

static uint64_t gm_imp_calc_bytes(const gm_imp_key_t *key, uint64_t alloc_bytes) {
    if (alloc_bytes > 0ull) return alloc_bytes;
    if (!key) return 0ull;
    if (key->bytes_per_row > 0u && key->height > 0u) {
        return (uint64_t)key->bytes_per_row * (uint64_t)key->height;
    }
    if (key->width > 0u && key->height > 0u) {
        return (uint64_t)key->width * (uint64_t)key->height * 4ull;
    }
    return 0ull;
}

static void gm_imp_release_entry(gm_impcache_t *c, gm_imp_entry_t *e) {
    if (!e->occupied) return;
    gm_imp_entry_t dead = *e;
    memset(e, 0, sizeof(*e));
    if (c->count > 0u) c->count--;
    if (c->cached_bytes >= dead.bytes) c->cached_bytes -= dead.bytes;
    else c->cached_bytes = 0ull;
    if (c->vkd) {
        if (dead.linear_img != VK_NULL_HANDLE && c->vkd->vk.destroy_image)
            c->vkd->vk.destroy_image(c->vkd->dev, dead.linear_img, NULL);
        if (dead.mem != VK_NULL_HANDLE && c->vkd->vk.free_memory)
            c->vkd->vk.free_memory(c->vkd->dev, dead.mem, NULL);
    }
    if (dead.owner && dead.release_owner)
        dead.release_owner(dead.owner);
}

static uint32_t gm_imp_evict_lru_to_budget_locked(gm_impcache_t *c, uint64_t target_bytes) {
    uint32_t evicted = 0u;
    while (c->cached_bytes > target_bytes) {
        int lru_slot = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0u; i < c->cap; ++i) {
            gm_imp_entry_t *e = &c->entries[i];
            if (e->occupied && e->refcnt == 0u && e->last_used_ns < oldest) {
                oldest = e->last_used_ns;
                lru_slot = (int)i;
            }
        }
        if (lru_slot < 0) break; /* Never evict active (refcnt > 0) entries. */
        gm_imp_release_entry(c, &c->entries[lru_slot]);
        c->evictions++;
        evicted++;
    }
    return evicted;
}

void gm_impcache_resize_budget(gm_impcache_t *c, uint64_t vram_pool_bytes, bool is_ws) {
    if (!c) return;
    gm_mutex_lock(&c->mu);
    c->byte_cap = gm_impcache_byte_cap_for_vram(vram_pool_bytes, is_ws);
    if (c->entries && c->byte_cap > 0ull && c->cached_bytes > c->byte_cap) {
        (void)gm_imp_evict_lru_to_budget_locked(c, c->byte_cap);
    }
    gm_mutex_unlock(&c->mu);
}

void gm_impcache_destroy(gm_impcache_t *c) {
    if (!c) return;
    gm_mutex_lock(&c->mu);
    if (c->entries) {
        for (uint32_t i = 0u; i < c->cap; ++i)
            gm_imp_release_entry(c, &c->entries[i]);
        free(c->entries);
        c->entries = NULL;
    }
    gm_mutex_unlock(&c->mu);
    gm_mutex_destroy(&c->mu);
}

bool gm_impcache_lookup(gm_impcache_t *c, const gm_imp_key_t *key, uint64_t now_ns,
                        VkDeviceMemory *out_mem, VkImage *out_img, bool *out_inited) {
    if (!c || !key || !c->entries) return false;
    gm_mutex_lock(&c->mu);
    c->import_calls++;
    if (c->fault_inject_every > 0u && (c->import_calls % c->fault_inject_every) == 0u) {
        gm_mutex_unlock(&c->mu);
        return false;
    }
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_imp_entry_t *e = &c->entries[i];
        if (!e->occupied) continue;
        if (gm_imp_key_eq(&e->key, key)) {
            e->refcnt++;
            e->last_used_ns = now_ns;
            c->hits++;
            if (out_mem) *out_mem = e->mem;
            if (out_img) *out_img = e->linear_img;
            if (out_inited) *out_inited = e->inited;
            gm_mutex_unlock(&c->mu);
            return true;
        }
    }
    c->misses++;
    gm_mutex_unlock(&c->mu);
    return false;
}

bool gm_impcache_insert_sized(gm_impcache_t *c, const gm_imp_key_t *key,
                              VkDeviceMemory mem, VkImage linear_img,
                              void *owner, void (*release_owner)(void *),
                              uint64_t alloc_bytes, uint64_t now_ns) {
    if (!c || !key || !c->entries || mem == VK_NULL_HANDLE) return false;
    if ((owner != NULL) != (release_owner != NULL)) return false;
    if (key->host_base != 0u && (!owner || !release_owner)) return false;
    const uint64_t entry_bytes = gm_imp_calc_bytes(key, alloc_bytes);
    gm_mutex_lock(&c->mu);
    if (c->byte_cap > 0ull) {
        uint64_t target = (entry_bytes < c->byte_cap) ? (c->byte_cap - entry_bytes) : 0ull;
        (void)gm_imp_evict_lru_to_budget_locked(c, target);
    }
    int free_slot = -1;
    int lru_slot = -1;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_imp_entry_t *e = &c->entries[i];
        if (!e->occupied) {
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        if (e->refcnt == 0u && e->last_used_ns < oldest) {
            oldest = e->last_used_ns;
            lru_slot = (int)i;
        }
    }
    int slot = free_slot;
    if (slot < 0) {
        if (lru_slot < 0) {
            gm_mutex_unlock(&c->mu);
            return false;
        }
        gm_imp_release_entry(c, &c->entries[lru_slot]);
        c->evictions++;
        slot = lru_slot;
    }
    c->entries[slot] = (gm_imp_entry_t){
        .key = *key,
        .mem = mem,
        .linear_img = linear_img,
        .owner = owner,
        .release_owner = release_owner,
        .bytes = entry_bytes,
        .inited = false,
        .refcnt = 1u,
        .last_used_ns = now_ns,
        .occupied = true,
    };
    c->count++;
    c->cached_bytes += entry_bytes;
    gm_mutex_unlock(&c->mu);
    return true;
}

bool gm_impcache_insert(gm_impcache_t *c, const gm_imp_key_t *key,
                        VkDeviceMemory mem, VkImage linear_img,
                        void *owner, void (*release_owner)(void *), uint64_t now_ns) {
    return gm_impcache_insert_sized(c, key, mem, linear_img, owner, release_owner, 0ull, now_ns);
}

void gm_impcache_mark_inited(gm_impcache_t *c, VkDeviceMemory mem) {
    if (!c || !c->entries || mem == VK_NULL_HANDLE) return;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        if (c->entries[i].occupied && c->entries[i].mem == mem) {
            c->entries[i].inited = true;
            break;
        }
    }
    gm_mutex_unlock(&c->mu);
}

void gm_impcache_unref(gm_impcache_t *c, VkDeviceMemory mem, uint64_t now_ns) {
    if (!c || !c->entries || mem == VK_NULL_HANDLE) return;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        if (c->entries[i].occupied && c->entries[i].mem == mem) {
            if (c->entries[i].refcnt > 0u) c->entries[i].refcnt--;
            c->entries[i].last_used_ns = now_ns;
            break;
        }
    }
    if (c->byte_cap > 0ull && c->cached_bytes > c->byte_cap) {
        (void)gm_imp_evict_lru_to_budget_locked(c, c->byte_cap);
    }
    gm_mutex_unlock(&c->mu);
}

uint32_t gm_impcache_evict_idle(gm_impcache_t *c, uint64_t now_ns) {
    if (!c || !c->entries) return 0u;
    uint32_t evicted = 0u;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_imp_entry_t *e = &c->entries[i];
        if (!e->occupied || e->refcnt != 0u) continue;
        if (now_ns >= e->last_used_ns && (now_ns - e->last_used_ns) >= GM_IMPCACHE_IDLE_NS) {
            gm_imp_release_entry(c, e);
            c->evictions++;
            evicted++;
        }
    }
    if (c->byte_cap > 0ull && c->cached_bytes > c->byte_cap) {
        evicted += gm_imp_evict_lru_to_budget_locked(c, c->byte_cap);
    }
    gm_mutex_unlock(&c->mu);
    return evicted;
}

/* ---- WindowServer OPTIMAL Hi-Pool VRAM Surface Cache ---- */

void gm_vs_cache_init(gm_vram_surf_cache_t *vc, gm_vk_device_t *vkd,
                      gm_memory_pool_t *pool, bool is_ws, bool kill_flag) {
    if (!vc) return;
    memset(vc, 0, sizeof(*vc));
    vc->vkd = vkd;
    vc->pool = pool;
    vc->enabled = is_ws && !kill_flag;
    vc->is_ws = is_ws;
    vc->next_id = 1ull;
    vc->class2_cap_normal = GM_VS_CLASS2_CAP_NORMAL_BYTES;
    vc->class2_cap_warn = GM_VS_CLASS2_CAP_WARN_BYTES;
    vc->class2_cap_critical = GM_VS_CLASS2_CAP_CRITICAL_BYTES;
    gm_mutex_init(&vc->surface_mu, GM_LOCK_RANK_SURFACE, "surface_mu");
}

void gm_vs_cache_destroy(gm_vram_surf_cache_t *vc) {
    if (!vc) return;
    struct {
        void *owner;
        void (*release)(void *);
    } owner_drops[GM_VS_CACHE_CAP];
    uint32_t owner_drop_count = 0u;

    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (!e->occupied) continue;
        if (e->ios_owner && e->ios_release && owner_drop_count < GM_VS_CACHE_CAP) {
            owner_drops[owner_drop_count].owner = e->ios_owner;
            owner_drops[owner_drop_count].release = e->ios_release;
            owner_drop_count++;
        }
        if (e->opt_img != VK_NULL_HANDLE && vc->vkd && vc->vkd->vk.destroy_image)
            vc->vkd->vk.destroy_image(vc->vkd->dev, e->opt_img, NULL);
        if (e->vram_mem.mem != VK_NULL_HANDLE && vc->pool)
            gm_memory_pool_free(vc->pool, &e->vram_mem, 0ull);
        memset(e, 0, sizeof(*e));
    }
    vc->class2_vram_bytes = 0ull;
    gm_mutex_unlock(&vc->surface_mu);

    for (uint32_t i = 0u; i < owner_drop_count; ++i) {
        owner_drops[i].release(owner_drops[i].owner);
    }
    gm_mutex_destroy(&vc->surface_mu);
}

bool gm_vs_caller_is_capture(const char *caller_sym) {
    if (!caller_sym || !caller_sym[0]) return false;
    return strstr(caller_sym, "ScreenCapture") != NULL ||
           strstr(caller_sym, "SCStream") != NULL ||
           strstr(caller_sym, "CGWindowListCreateImage") != NULL ||
           strstr(caller_sym, "CGDisplayCreateImage") != NULL ||
           strstr(caller_sym, "SLDisplayStream") != NULL ||
           strstr(caller_sym, "CaptureReadback") != NULL ||
           strstr(caller_sym, "CaptureSurface") != NULL ||
           strstr(caller_sym, "WS::Capture") != NULL ||
           strstr(caller_sym, "CGXCapture") != NULL;
}

static inline bool gm_vs_quiescence_elapsed(uint64_t last_submit_ns, uint64_t now_ns, uint64_t window_ns) {
    return last_submit_ns == 0ull || (now_ns >= last_submit_ns && (now_ns - last_submit_ns) >= window_ns);
}

static uint64_t gm_vs_class2_active_cap_locked(const gm_vram_surf_cache_t *vc) {
    if (!vc) return 0ull;
    if (vc->vram_pressure_level >= 2u) return vc->class2_cap_critical;
    if (vc->vram_pressure_level >= 1u) return vc->class2_cap_warn;
    return vc->class2_cap_normal;
}

uint64_t gm_vs_cache_class2_active_cap(const gm_vram_surf_cache_t *vc) {
    return gm_vs_class2_active_cap_locked(vc);
}

bool gm_vs_cache_class2_over_cap(gm_vram_surf_cache_t *vc) {
    if (!vc) return false;
    gm_mutex_lock(&vc->surface_mu);
    const bool over = (vc->class2_vram_bytes > gm_vs_class2_active_cap_locked(vc));
    gm_mutex_unlock(&vc->surface_mu);
    return over;
}

void gm_vs_cache_set_vram_pressure(gm_vram_surf_cache_t *vc, uint32_t pressure_level) {
    if (!vc) return;
    gm_mutex_lock(&vc->surface_mu);
    vc->vram_pressure_level = pressure_level;
    gm_mutex_unlock(&vc->surface_mu);
}

void gm_vs_cache_note_submit(gm_vram_surf_cache_t *vc, uint64_t submit_ns) {
    if (!vc || submit_ns == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    if (submit_ns > vc->last_submit_ns) {
        vc->last_submit_ns = submit_ns;
    }
    gm_mutex_unlock(&vc->surface_mu);
}

static void gm_vs_release_evicted_outside_lock(gm_vram_surf_cache_t *vc,
                                               VkImage evict_img,
                                               const gm_mem_alloc_t *evict_mem,
                                               void *evict_owner,
                                               void (*evict_release)(void *)) {
    if (evict_owner && evict_release) {
        evict_release(evict_owner);
    }
    if (evict_img != VK_NULL_HANDLE || (evict_mem && evict_mem->mem != VK_NULL_HANDLE)) {
        uint64_t sub = gm_memory_pool_retire_serial(vc->pool);
        if (evict_mem && evict_mem->mem != VK_NULL_HANDLE)
            gm_memory_pool_account_logical(vc->pool, -(int64_t)evict_mem->size);
        gm_memory_pool_defer_image(vc->pool, evict_img, VK_NULL_HANDLE,
                                   evict_mem ? evict_mem->mem : VK_NULL_HANDLE,
                                   evict_mem ? evict_mem->size : 0ull,
                                   evict_mem ? evict_mem->mem_type : 0u,
                                   evict_mem ? evict_mem->is_device_local : false, sub);
    }
}

typedef struct {
    VkImage         img;
    gm_mem_alloc_t  mem;
    void           *owner;
    void          (*release)(void *);
} gm_vs_evicted_rec_t;

static void gm_vs_unaccount_entry_locked(gm_vram_surf_cache_t *vc, const gm_vram_surf_entry_t *e) {
    if (vc && e && e->occupied && e->admitted && e->is_class2) {
        if (vc->class2_vram_bytes >= e->vram_bytes)
            vc->class2_vram_bytes -= e->vram_bytes;
        else
            vc->class2_vram_bytes = 0ull;
    }
}

static void gm_vs_detach_entry_locked(gm_vram_surf_cache_t *vc,
                                      gm_vram_surf_entry_t *e,
                                      gm_vs_evicted_rec_t *out) {
    gm_vs_unaccount_entry_locked(vc, e);
    if (out) {
        out->img = e->opt_img;
        out->mem = e->vram_mem;
        out->owner = e->ios_owner;
        out->release = e->ios_release;
    }
    memset(e, 0, sizeof(*e));
}

static void gm_vs_release_evicted_list_outside_lock(gm_vram_surf_cache_t *vc,
                                                    const gm_vs_evicted_rec_t *recs,
                                                    uint32_t count) {
    for (uint32_t i = 0u; i < count; ++i) {
        gm_vs_release_evicted_outside_lock(vc, recs[i].img, &recs[i].mem, recs[i].owner, recs[i].release);
    }
}

static bool gm_vs_probe_storage_support(gm_vk_device_t *vkd,
                                        const gm_fmt_info_t *fmt,
                                        uint32_t width, uint32_t height,
                                        VkImageUsageFlags base_usage,
                                        VkImageCreateFlags base_flags,
                                        VkImageCreateFlags st_flags) {
    if (!vkd || !fmt) return false;
    const VkFormat st_fmt = (fmt->storage_vk_fmt != VK_FORMAT_UNDEFINED) ? fmt->storage_vk_fmt : fmt->vk_fmt;
    if (vkd->vk.get_pd_image_format_properties && vkd->pd != VK_NULL_HANDLE) {
        VkImageFormatProperties ifp;
        memset(&ifp, 0, sizeof(ifp));
        if (st_flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) {
            VkImageFormatProperties st_ifp;
            memset(&st_ifp, 0, sizeof(st_ifp));
            VkResult r_base = vkd->vk.get_pd_image_format_properties(
                vkd->pd, fmt->vk_fmt, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                base_usage, st_flags, &ifp);
            VkResult r_st = vkd->vk.get_pd_image_format_properties(
                vkd->pd, st_fmt, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                base_usage | VK_IMAGE_USAGE_STORAGE_BIT, base_flags, &st_ifp);
            return (r_base == VK_SUCCESS && width <= ifp.maxExtent.width && height <= ifp.maxExtent.height &&
                    r_st == VK_SUCCESS && width <= st_ifp.maxExtent.width && height <= st_ifp.maxExtent.height);
        }
        VkResult r_st = vkd->vk.get_pd_image_format_properties(
            vkd->pd, fmt->vk_fmt, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
            base_usage | VK_IMAGE_USAGE_STORAGE_BIT, base_flags, &ifp);
        return (r_st == VK_SUCCESS && width <= ifp.maxExtent.width && height <= ifp.maxExtent.height);
    }
    if (vkd->vk.get_pd_format_properties && vkd->pd != VK_NULL_HANDLE) {
        VkFormatProperties fp;
        memset(&fp, 0, sizeof(fp));
        vkd->vk.get_pd_format_properties(vkd->pd, st_fmt, &fp);
        return ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0u);
    }
    return false;
}

static VkResult gm_vs_cache_bind_impl(gm_vram_surf_cache_t *vc,
                                      uint32_t iosurface_id,
                                      uint32_t width, uint32_t height,
                                      uint32_t mtl_fmt,
                                      const char *caller_sym,
                                      uint64_t now_ns,
                                      bool immediate_admit,
                                      bool require_storage,
                                      void *ios_owner,
                                      void (*ios_release)(void *),
                                      VkImage *out_img,
                                      uint64_t *out_vs_id,
                                      bool *out_is_new,
                                      VkImageLayout *out_layout,
                                      VkImageUsageFlags *out_vk_usage,
                                      VkImageCreateFlags *out_image_flags,
                                      bool *out_has_storage) {
    if (out_img) *out_img = VK_NULL_HANDLE;
    if (out_vs_id) *out_vs_id = 0ull;
    if (out_is_new) *out_is_new = false;
    if (out_layout) *out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (out_vk_usage) *out_vk_usage = 0u;
    if (out_image_flags) *out_image_flags = 0u;
    if (out_has_storage) *out_has_storage = false;
    if ((ios_owner != NULL) != (ios_release != NULL)) {
        if (ios_owner && ios_release) ios_release(ios_owner);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (!vc || !vc->enabled || !vc->vkd || !vc->pool || iosurface_id == 0u) {
        if (ios_owner && ios_release) ios_release(ios_owner);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    if (gm_vs_caller_is_capture(caller_sym)) {
        vc->capture_exclusions++;
        if (ios_owner && ios_release) ios_release(ios_owner);
        return VK_ERROR_NOT_PERMITTED_KHR;
    }
    if (width < GM_VS_CLASS2_MIN_DIM || height < GM_VS_CLASS2_MIN_DIM) {
        if (ios_owner && ios_release) ios_release(ios_owner);
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }

    const gm_fmt_info_t *fmt = gm_fmt_lookup(mtl_fmt);
    if (!fmt || fmt->block_dim != 1u || gm_fmt_is_depth_stencil(mtl_fmt)) {
        if (ios_owner && ios_release) ios_release(ios_owner);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    /* Lock order: surface_mu (Rank 3) BEFORE pool_mu (Rank 5 inside gm_memory_pool_alloc). */
    gm_mutex_lock(&vc->surface_mu);
    gm_vram_surf_entry_t *slot = NULL;
    gm_vram_surf_entry_t *empty = NULL;
    gm_vram_surf_entry_t *lru_non_c1 = NULL;
    uint64_t oldest_non_c1 = UINT64_MAX;
    gm_vram_surf_entry_t *lru_c1 = NULL;
    uint64_t oldest_c1 = UINT64_MAX;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (!e->occupied) {
            if (!empty) empty = e;
            continue;
        }
        if (e->iosurface_id == iosurface_id && e->width == width &&
            e->height == height && e->mtl_fmt == mtl_fmt) {
            slot = e;
            break;
        }
        if (e->refcnt == 0u && !e->dirty_for_ios) {
            const bool is_admitted_c1 = (e->admitted && !e->is_class2);
            if (!is_admitted_c1) {
                if (e->last_write_ns < oldest_non_c1) {
                    oldest_non_c1 = e->last_write_ns;
                    lru_non_c1 = e;
                }
            } else if (e->last_write_ns < oldest_c1) {
                oldest_c1 = e->last_write_ns;
                lru_c1 = e;
            }
        }
    }

    void *unused_owner = ios_owner;
    gm_vs_evicted_rec_t evicted[GM_VS_CACHE_CAP];
    uint32_t evict_count = 0u;

    /* Fail closed immediately if a resident slot lacks requested storage usage. */
    if (slot && slot->admitted && slot->opt_img != VK_NULL_HANDLE &&
        require_storage && !slot->has_storage) {
        gm_mutex_unlock(&vc->surface_mu);
        if (unused_owner && ios_release) ios_release(unused_owner);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    /* Fail closed immediately on new Class 2 probes/admissions under CRITICAL (0 MiB) cap. */
    if (!immediate_admit && (!slot || !slot->admitted) &&
        gm_vs_class2_active_cap_locked(vc) == 0ull) {
        gm_mutex_unlock(&vc->surface_mu);
        if (unused_owner && ios_release) ios_release(unused_owner);
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    if (!slot) {
        gm_vram_surf_entry_t *lru_evict = lru_non_c1 ? lru_non_c1 : (immediate_admit ? lru_c1 : NULL);
        if (empty) {
            slot = empty;
        } else if (lru_evict) {
            gm_vs_detach_entry_locked(vc, lru_evict, &evicted[evict_count++]);
            slot = lru_evict;
        } else {
            gm_mutex_unlock(&vc->surface_mu);
            if (unused_owner && ios_release) ios_release(unused_owner);
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        memset(slot, 0, sizeof(*slot));
        slot->occupied = true;
        slot->iosurface_id = iosurface_id;
        slot->width = width;
        slot->height = height;
        slot->mtl_fmt = mtl_fmt;
        slot->last_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        slot->is_class2 = !immediate_admit;
        slot->vs_id = vc->next_id++;
    }

    slot->observed_writes++;
    slot->last_write_ns = now_ns;
    if (!immediate_admit && !slot->admitted && slot->observed_writes < GM_VS_CLASS2_WRITES_ADMIT) {
        /* Never retain ios_owner on unadmitted observation slots (prevents un-pooled surface leaks). */
        gm_mutex_unlock(&vc->surface_mu);
        if (unused_owner && ios_release) ios_release(unused_owner);
        gm_vs_release_evicted_list_outside_lock(vc, evicted, evict_count);
        return VK_INCOMPLETE;
    }

    bool created = false;
    VkResult fail_rc = VK_SUCCESS;
    if (slot->opt_img == VK_NULL_HANDLE) {
        /* Pair VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT with VkImageFormatListCreateInfo
         * so RADV preserves GFX12 DCC compression on mutable WindowServer targets. */
        VkFormat fmt_list[2] = { fmt->vk_fmt, fmt->srgb_partner };
        const uint32_t fmt_cnt = (fmt->srgb_partner != VK_FORMAT_UNDEFINED) ? 2u : 1u;
        const VkImageUsageFlags base_usage =
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
            VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
            ((vc->vkd && vc->vkd->feats.attachment_feedback_loop_layout)
                ? VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT : 0u);
        const VkImageCreateFlags base_flags = (fmt_cnt > 1u) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u;
        const VkImageCreateFlags st_flags =
            base_flags | ((fmt->srgb_partner != VK_FORMAT_UNDEFINED) ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0u);
        const bool can_storage = gm_vs_probe_storage_support(
            vc->vkd, fmt, width, height, base_usage, base_flags, st_flags);
        if (require_storage && !can_storage) {
            fail_rc = VK_ERROR_FORMAT_NOT_SUPPORTED;
            goto fail_alloc;
        }
        const VkImageCreateFlags eff_flags = can_storage ? st_flags : base_flags;
        const VkImageUsageFlags eff_usage = can_storage ? (base_usage | VK_IMAGE_USAGE_STORAGE_BIT) : base_usage;

        VkImageFormatListCreateInfo flci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
            .viewFormatCount = fmt_cnt,
            .pViewFormats = fmt_list,
        };
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = (fmt_cnt > 1u) ? &flci : NULL,
            .flags = eff_flags,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = fmt->vk_fmt,
            .extent = { width, height, 1u },
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = eff_usage,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VkImage img = VK_NULL_HANDLE;
        VkResult r = vc->vkd->vk.create_image(vc->vkd->dev, &ici, NULL, &img);
        if (r != VK_SUCCESS) {
            fail_rc = r;
            goto fail_alloc;
        }
        VkMemoryRequirements mr;
        memset(&mr, 0, sizeof(mr));
        mr.size = (uint64_t)width * (uint64_t)height * (uint64_t)fmt->bytes_per_block;
        mr.alignment = 65536ull;
        mr.memoryTypeBits = UINT32_MAX;
        if (vc->vkd->vk.get_image_memory_requirements)
            vc->vkd->vk.get_image_memory_requirements(vc->vkd->dev, img, &mr);

        /* Enforce bounded Class 2 byte ceilings (evict clean unreferenced Class 2 entries only;
         * never flush dirty entries synchronously on ws_main_thread). */
        if (!immediate_admit) {
            const uint64_t cap = gm_vs_class2_active_cap_locked(vc);
            if (mr.size > cap) {
                vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
                fail_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                goto fail_alloc;
            }
            if (vc->class2_vram_bytes + mr.size > cap) {
                uint64_t clean_avail = 0ull;
                for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
                    const gm_vram_surf_entry_t *e = &vc->entries[i];
                    if (e != slot && e->occupied && e->admitted &&
                        e->is_class2 && e->refcnt == 0u && !e->dirty_for_ios) {
                        clean_avail += e->vram_bytes;
                    }
                }
                if (vc->class2_vram_bytes - clean_avail + mr.size > cap) {
                    vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
                    fail_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                    goto fail_alloc;
                }
                while (vc->class2_vram_bytes + mr.size > cap && evict_count < GM_VS_CACHE_CAP) {
                    gm_vram_surf_entry_t *victim = NULL;
                    uint64_t oldest = UINT64_MAX;
                    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
                        gm_vram_surf_entry_t *e = &vc->entries[i];
                        if (e != slot && e->occupied && e->admitted &&
                            e->is_class2 && e->refcnt == 0u && !e->dirty_for_ios &&
                            e->last_write_ns < oldest) {
                            oldest = e->last_write_ns;
                            victim = e;
                        }
                    }
                    if (!victim) break;
                    gm_vs_detach_entry_locked(vc, victim, &evicted[evict_count++]);
                }
                if (vc->class2_vram_bytes + mr.size > cap) {
                    vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
                    fail_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                    goto fail_alloc;
                }
            }
        }

        int vram_mt = gm_vk_find_mem_type(&vc->vkd->mem_props, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, 0u);
        if (vram_mt < 0) {
            vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
            fail_rc = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            goto fail_alloc;
        }
        gm_mem_alloc_t vmem;
        r = gm_memory_pool_alloc(vc->pool, (uint32_t)vram_mt, mr.size, mr.alignment,
                                 false, false, false, &vmem);
        if (r != VK_SUCCESS) {
            vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
            fail_rc = r;
            goto fail_alloc;
        }
        r = vc->vkd->vk.bind_image_memory(vc->vkd->dev, img, vmem.mem, vmem.offset);
        if (r != VK_SUCCESS) {
            gm_memory_pool_free(vc->pool, &vmem, 0ull);
            vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
            fail_rc = r;
            goto fail_alloc;
        }
        slot->opt_img = img;
        slot->vram_mem = vmem;
        slot->last_layout = VK_IMAGE_LAYOUT_UNDEFINED;
        slot->has_storage = can_storage;
        slot->vk_usage = eff_usage;
        slot->image_flags = eff_flags;
        slot->is_class2 = !immediate_admit;
        slot->vram_bytes = vmem.size;
        slot->needs_read_barrier = false;
        slot->last_writer_was_gfx_att = false;
        slot->write_gen = 0ull;
        slot->admitted = true;
        if (slot->is_class2) vc->class2_vram_bytes += slot->vram_bytes;
        created = true;
    }

    /* Retain ios_owner only after opt_img is allocated and slot is admitted. */
    if (!slot->ios_owner && unused_owner && ios_release) {
        slot->ios_owner = unused_owner;
        slot->ios_release = ios_release;
        unused_owner = NULL;
    }

    slot->refcnt++;
    if (out_img) *out_img = slot->opt_img;
    if (out_vs_id) *out_vs_id = slot->vs_id;
    if (out_is_new) *out_is_new = created;
    if (out_layout) *out_layout = slot->last_layout;
    if (out_vk_usage) *out_vk_usage = slot->vk_usage;
    if (out_image_flags) *out_image_flags = slot->image_flags;
    if (out_has_storage) *out_has_storage = slot->has_storage;
    gm_mutex_unlock(&vc->surface_mu);

    if (unused_owner && ios_release) ios_release(unused_owner);
    gm_vs_release_evicted_list_outside_lock(vc, evicted, evict_count);
    return VK_SUCCESS;

fail_alloc: {
        void *failed_owner = NULL;
        void (*failed_release)(void *) = NULL;
        if (!slot->admitted && slot->opt_img == VK_NULL_HANDLE) {
            failed_owner = slot->ios_owner;
            failed_release = slot->ios_release;
            memset(slot, 0, sizeof(*slot));
        }
        gm_mutex_unlock(&vc->surface_mu);
        if (failed_owner && failed_release) failed_release(failed_owner);
        if (unused_owner && ios_release) ios_release(unused_owner);
        gm_vs_release_evicted_list_outside_lock(vc, evicted, evict_count);
        return fail_rc;
    }
}

VkResult gm_vs_cache_observe_and_bind(gm_vram_surf_cache_t *vc,
                                      uint32_t iosurface_id,
                                      uint32_t width, uint32_t height,
                                      uint32_t mtl_fmt,
                                      const char *caller_sym,
                                      uint64_t now_ns,
                                      VkImage *out_img,
                                      uint64_t *out_vs_id) {
    return gm_vs_cache_bind_impl(vc, iosurface_id, width, height, mtl_fmt, caller_sym,
                                 now_ns, false, false, NULL, NULL,
                                 out_img, out_vs_id, NULL, NULL, NULL, NULL, NULL);
}

VkResult gm_vs_cache_observe_and_bind_owned(gm_vram_surf_cache_t *vc,
                                            uint32_t iosurface_id,
                                            uint32_t width, uint32_t height,
                                            uint32_t mtl_fmt,
                                            const char *caller_sym,
                                            uint64_t now_ns,
                                            void *ios_owner,
                                            void (*ios_release)(void *),
                                            VkImage *out_img,
                                            uint64_t *out_vs_id) {
    return gm_vs_cache_bind_impl(vc, iosurface_id, width, height, mtl_fmt, caller_sym,
                                 now_ns, false, false, ios_owner, ios_release,
                                 out_img, out_vs_id, NULL, NULL, NULL, NULL, NULL);
}

VkResult gm_vs_cache_observe_and_bind_owned_ex(gm_vram_surf_cache_t *vc,
                                               uint32_t iosurface_id,
                                               uint32_t width, uint32_t height,
                                               uint32_t mtl_fmt,
                                               const char *caller_sym,
                                               uint64_t now_ns,
                                               bool require_storage,
                                               void *ios_owner,
                                               void (*ios_release)(void *),
                                               VkImage *out_img,
                                               uint64_t *out_vs_id,
                                               bool *out_is_new,
                                               VkImageLayout *out_layout,
                                               VkImageUsageFlags *out_vk_usage,
                                               VkImageCreateFlags *out_image_flags,
                                               bool *out_has_storage) {
    return gm_vs_cache_bind_impl(vc, iosurface_id, width, height, mtl_fmt, caller_sym,
                                 now_ns, false, require_storage, ios_owner, ios_release,
                                 out_img, out_vs_id, out_is_new, out_layout,
                                 out_vk_usage, out_image_flags, out_has_storage);
}

VkResult gm_vs_cache_bind_display(gm_vram_surf_cache_t *vc,
                                  uint32_t iosurface_id,
                                  uint32_t width, uint32_t height,
                                  uint32_t mtl_fmt,
                                  uint64_t now_ns,
                                  VkImage *out_img,
                                  uint64_t *out_vs_id,
                                  bool *out_is_new,
                                  VkImageLayout *out_layout) {
    return gm_vs_cache_bind_impl(vc, iosurface_id, width, height, mtl_fmt, NULL,
                                 now_ns, true, false, NULL, NULL,
                                 out_img, out_vs_id, out_is_new, out_layout, NULL, NULL, NULL);
}

VkResult gm_vs_cache_bind_display_owned(gm_vram_surf_cache_t *vc,
                                        uint32_t iosurface_id,
                                        uint32_t width, uint32_t height,
                                        uint32_t mtl_fmt,
                                        uint64_t now_ns,
                                        void *ios_owner,
                                        void (*ios_release)(void *),
                                        VkImage *out_img,
                                        uint64_t *out_vs_id,
                                        bool *out_is_new,
                                        VkImageLayout *out_layout) {
    return gm_vs_cache_bind_impl(vc, iosurface_id, width, height, mtl_fmt, NULL,
                                 now_ns, true, false, ios_owner, ios_release,
                                 out_img, out_vs_id, out_is_new, out_layout, NULL, NULL, NULL);
}

VkResult gm_vs_cache_bind_display_owned_ex(gm_vram_surf_cache_t *vc,
                                           uint32_t iosurface_id,
                                           uint32_t width, uint32_t height,
                                           uint32_t mtl_fmt,
                                           uint64_t now_ns,
                                           bool require_storage,
                                           void *ios_owner,
                                           void (*ios_release)(void *),
                                           VkImage *out_img,
                                           uint64_t *out_vs_id,
                                           bool *out_is_new,
                                           VkImageLayout *out_layout,
                                           VkImageUsageFlags *out_vk_usage,
                                           VkImageCreateFlags *out_image_flags,
                                           bool *out_has_storage) {
    return gm_vs_cache_bind_impl(vc, iosurface_id, width, height, mtl_fmt, NULL,
                                 now_ns, true, require_storage, ios_owner, ios_release,
                                 out_img, out_vs_id, out_is_new, out_layout,
                                 out_vk_usage, out_image_flags, out_has_storage);
}

bool gm_vs_cache_lookup_existing_ex(gm_vram_surf_cache_t *vc,
                                    uint32_t iosurface_id,
                                    uint32_t width, uint32_t height,
                                    uint32_t mtl_fmt,
                                    VkImage *out_img,
                                    uint64_t *out_vs_id,
                                    VkImageLayout *out_layout,
                                    uint32_t *out_ios_seed,
                                    bool *out_seed_valid,
                                    VkImageUsageFlags *out_vk_usage,
                                    VkImageCreateFlags *out_image_flags,
                                    bool *out_has_storage,
                                    bool *out_needs_read_barrier,
                                    uint64_t *out_write_gen) {
    if (out_img) *out_img = VK_NULL_HANDLE;
    if (out_vs_id) *out_vs_id = 0ull;
    if (out_layout) *out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (out_ios_seed) *out_ios_seed = 0u;
    if (out_seed_valid) *out_seed_valid = false;
    if (out_vk_usage) *out_vk_usage = 0u;
    if (out_image_flags) *out_image_flags = 0u;
    if (out_has_storage) *out_has_storage = false;
    if (out_needs_read_barrier) *out_needs_read_barrier = false;
    if (out_write_gen) *out_write_gen = 0ull;
    if (!vc || !vc->enabled || iosurface_id == 0u) return false;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (!e->occupied || !e->admitted || e->opt_img == VK_NULL_HANDLE) continue;
        if (e->iosurface_id == iosurface_id && e->width == width &&
            e->height == height && e->mtl_fmt == mtl_fmt) {
            e->refcnt++;
            if (out_img) *out_img = e->opt_img;
            if (out_vs_id) *out_vs_id = e->vs_id;
            if (out_layout) *out_layout = e->last_layout;
            if (out_ios_seed) *out_ios_seed = e->last_ios_seed;
            if (out_seed_valid) *out_seed_valid = e->ios_seed_valid;
            if (out_vk_usage) *out_vk_usage = e->vk_usage;
            if (out_image_flags) *out_image_flags = e->image_flags;
            if (out_has_storage) *out_has_storage = e->has_storage;
            if (out_needs_read_barrier) *out_needs_read_barrier = e->needs_read_barrier;
            if (out_write_gen) *out_write_gen = e->write_gen;
            gm_mutex_unlock(&vc->surface_mu);
            return true;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return false;
}

void gm_vs_cache_clear_read_barrier(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint64_t seen_write_gen) {
    if (!vc || vs_id == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->vs_id == vs_id) {
            if (e->write_gen == seen_write_gen) {
                e->needs_read_barrier = false;
            }
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
}

bool gm_vs_cache_lookup_existing(gm_vram_surf_cache_t *vc,
                                 uint32_t iosurface_id,
                                 uint32_t width, uint32_t height,
                                 uint32_t mtl_fmt,
                                 VkImage *out_img,
                                 uint64_t *out_vs_id,
                                 VkImageLayout *out_layout,
                                 uint32_t *out_ios_seed,
                                 bool *out_seed_valid) {
    return gm_vs_cache_lookup_existing_ex(vc, iosurface_id, width, height, mtl_fmt,
                                          out_img, out_vs_id, out_layout,
                                          out_ios_seed, out_seed_valid,
                                          NULL, NULL, NULL, NULL, NULL);
}

void gm_vs_cache_set_layout(gm_vram_surf_cache_t *vc, uint64_t vs_id, VkImageLayout layout) {
    if (!vc || vs_id == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc->entries[i].occupied && vc->entries[i].vs_id == vs_id) {
            vc->entries[i].last_layout = layout;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
}

VkImageLayout gm_vs_cache_get_layout(gm_vram_surf_cache_t *vc, uint64_t vs_id) {
    if (!vc || vs_id == 0ull) return VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout lay = VK_IMAGE_LAYOUT_UNDEFINED;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc->entries[i].occupied && vc->entries[i].vs_id == vs_id) {
            lay = vc->entries[i].last_layout;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return lay;
}

uint64_t gm_vs_cache_note_write(gm_vram_surf_cache_t *vc, uint64_t vs_id, bool is_gfx_att) {
    if (!vc || vs_id == 0ull) return 0ull;
    uint64_t gen = 0ull;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->vs_id == vs_id) {
            e->needs_read_barrier = true;
            if (is_gfx_att) e->last_writer_was_gfx_att = true;
            gen = ++e->write_gen;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return gen;
}

void gm_vs_cache_set_last_writer_gfx_att(gm_vram_surf_cache_t *vc, uint64_t vs_id, bool is_gfx_att) {
    if (!vc || vs_id == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->vs_id == vs_id) {
            e->last_writer_was_gfx_att = is_gfx_att;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
}

bool gm_vs_cache_sync_state(gm_vram_surf_cache_t *vc, uint64_t vs_id,
                            VkImageLayout *out_layout,
                            uint64_t *out_write_gen,
                            bool *out_last_writer_gfx_att) {
    if (out_layout) *out_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (out_write_gen) *out_write_gen = 0ull;
    if (out_last_writer_gfx_att) *out_last_writer_gfx_att = false;
    if (!vc || vs_id == 0ull) return false;
    bool found = false;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        const gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->vs_id == vs_id) {
            if (out_layout) *out_layout = e->last_layout;
            if (out_write_gen) *out_write_gen = e->write_gen;
            if (out_last_writer_gfx_att) *out_last_writer_gfx_att = e->last_writer_was_gfx_att;
            found = true;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return found;
}

uint64_t gm_vs_cache_note_barrier(gm_vram_surf_cache_t *vc, uint64_t vs_id,
                                  VkImageLayout layout, bool clear_gfx_att) {
    if (!vc || vs_id == 0ull) return 0ull;
    uint64_t gen = 0ull;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->vs_id == vs_id) {
            e->last_layout = layout;
            e->needs_read_barrier = false;
            if (clear_gfx_att) e->last_writer_was_gfx_att = false;
            gen = e->write_gen;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return gen;
}

bool gm_vs_cache_seed_matches(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint32_t ios_seed) {
    if (!vc || vs_id == 0ull) return false;
    bool match = false;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc->entries[i].occupied && vc->entries[i].vs_id == vs_id) {
            match = vc->entries[i].ios_seed_valid && vc->entries[i].last_ios_seed == ios_seed;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return match;
}

void gm_vs_cache_set_seed(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint32_t ios_seed,
                          bool mark_dirty, uint64_t now_ns) {
    if (!vc || vs_id == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc->entries[i].occupied && vc->entries[i].vs_id == vs_id) {
            vc->entries[i].last_ios_seed = ios_seed;
            vc->entries[i].ios_seed_valid = true;
            if (mark_dirty) {
                vc->entries[i].dirty_for_ios = true;
                vc->entries[i].needs_read_barrier = true;
                vc->entries[i].write_gen++;
                vc->entries[i].last_write_ns = now_ns;
            }
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
}

bool gm_vs_cache_flush_one(gm_vram_surf_cache_t *vc, uint64_t vs_id,
                           bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                           void *ctx) {
    if (!vc || vs_id == 0ull || !flush_cb) return false;
    gm_vram_surf_entry_t snap;
    bool found = false;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->admitted && e->vs_id == vs_id) {
            e->refcnt++;
            snap = *e;
            found = true;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    if (!found) return false;
    const bool flushed = flush_cb(ctx, &snap);
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->vs_id == vs_id) {
            if (e->refcnt > 0u) e->refcnt--;
            if (flushed && e->write_gen == snap.write_gen) {
                e->dirty_for_ios = false;
                vc->flushes_completed++;
            }
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return true;
}

uint32_t gm_vs_cache_flush_iosurface(gm_vram_surf_cache_t *vc, uint32_t iosurface_id,
                                     bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                     void *ctx) {
    if (!vc || iosurface_id == 0u || !flush_cb) return 0u;
    gm_vram_surf_entry_t snaps[GM_VS_CACHE_CAP];
    bool flushed[GM_VS_CACHE_CAP];
    uint32_t nsnaps = 0u;

    gm_mutex_lock(&vc->surface_mu);
    vc->capture_exclusions++;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->admitted &&
            e->iosurface_id == iosurface_id && e->dirty_for_ios) {
            e->refcnt++;
            snaps[nsnaps] = *e;
            nsnaps++;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);

    for (uint32_t k = 0u; k < nsnaps; ++k) {
        flushed[k] = flush_cb(ctx, &snaps[k]);
    }

    if (nsnaps > 0u) {
        gm_mutex_lock(&vc->surface_mu);
        for (uint32_t k = 0u; k < nsnaps; ++k) {
            for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
                gm_vram_surf_entry_t *e = &vc->entries[i];
                if (e->occupied && e->vs_id == snaps[k].vs_id) {
                    if (e->refcnt > 0u) e->refcnt--;
                    if (flushed[k] && e->write_gen == snaps[k].write_gen) {
                        e->dirty_for_ios = false;
                        vc->flushes_completed++;
                    }
                    break;
                }
            }
        }
        gm_mutex_unlock(&vc->surface_mu);
    }
    return nsnaps;
}

void gm_vs_cache_put(gm_vram_surf_cache_t *vc, uint64_t vs_id) {
    if (!vc || vs_id == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (e->occupied && e->vs_id == vs_id) {
            if (e->refcnt > 0u) e->refcnt--;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
}

void gm_vs_cache_mark_dirty(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint64_t now_ns) {
    if (!vc || vs_id == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc->entries[i].occupied && vc->entries[i].vs_id == vs_id) {
            vc->entries[i].dirty_for_ios = true;
            vc->entries[i].needs_read_barrier = true;
            vc->entries[i].write_gen++;
            vc->entries[i].last_write_ns = now_ns;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
}

uint32_t gm_vs_cache_evict_class2_for_pressure(gm_vram_surf_cache_t *vc,
                                               bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                               void *flush_ctx) {
    if (!vc) return 0u;
    uint32_t evicted_total = 0u;
    uint64_t tried_ids[GM_VS_CACHE_CAP];
    uint32_t tried_count = 0u;

    for (uint32_t iter = 0u; iter < GM_VS_CACHE_CAP; ++iter) {
        gm_vs_evicted_rec_t evict_rec;
        memset(&evict_rec, 0, sizeof(evict_rec));
        bool did_evict = false;
        gm_vram_surf_entry_t flush_snap;
        memset(&flush_snap, 0, sizeof(flush_snap));
        bool need_flush = false;

        gm_mutex_lock(&vc->surface_mu);
        const uint64_t cap = gm_vs_class2_active_cap_locked(vc);
        if (vc->class2_vram_bytes <= cap) {
            gm_mutex_unlock(&vc->surface_mu);
            break;
        }

        /* Prefer evicting oldest clean unreferenced Class 2 entry first. */
        gm_vram_surf_entry_t *clean_victim = NULL;
        uint64_t oldest_clean = UINT64_MAX;
        gm_vram_surf_entry_t *dirty_victim = NULL;
        uint64_t oldest_dirty = UINT64_MAX;
        for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
            gm_vram_surf_entry_t *e = &vc->entries[i];
            if (!e->occupied || !e->admitted || !e->is_class2 || e->refcnt != 0u)
                continue;
            if (!e->dirty_for_ios) {
                if (e->last_write_ns < oldest_clean) {
                    oldest_clean = e->last_write_ns;
                    clean_victim = e;
                }
            } else if (flush_cb) {
                bool already_tried = false;
                for (uint32_t k = 0u; k < tried_count; ++k) {
                    if (tried_ids[k] == e->vs_id) { already_tried = true; break; }
                }
                if (!already_tried && e->last_write_ns < oldest_dirty) {
                    oldest_dirty = e->last_write_ns;
                    dirty_victim = e;
                }
            }
        }
        if (clean_victim) {
            gm_vs_detach_entry_locked(vc, clean_victim, &evict_rec);
            did_evict = true;
        } else if (dirty_victim) {
            dirty_victim->refcnt++;
            flush_snap = *dirty_victim;
            need_flush = true;
            if (tried_count < GM_VS_CACHE_CAP) tried_ids[tried_count++] = dirty_victim->vs_id;
        }
        gm_mutex_unlock(&vc->surface_mu);

        if (did_evict) {
            gm_vs_release_evicted_list_outside_lock(vc, &evict_rec, 1u);
            evicted_total++;
            continue;
        }
        if (!need_flush) break;

        /* Flush dirty Class 2 entry strictly outside surface_mu to preserve Rank 2 -> Rank 3 order.
         * Fail closed on readback failure: never clear dirty_for_ios or evict unsynced VRAM pixels. */
        const bool flushed = flush_cb(flush_ctx, &flush_snap);

        gm_mutex_lock(&vc->surface_mu);
        for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
            gm_vram_surf_entry_t *e = &vc->entries[i];
            if (e->occupied && e->vs_id == flush_snap.vs_id) {
                if (e->refcnt > 0u) e->refcnt--;
                if (flushed && e->last_write_ns == flush_snap.last_write_ns) {
                    e->dirty_for_ios = false;
                    vc->flushes_completed++;
                    if (e->refcnt == 0u && e->is_class2 &&
                        vc->class2_vram_bytes > gm_vs_class2_active_cap_locked(vc)) {
                        gm_vs_detach_entry_locked(vc, e, &evict_rec);
                        did_evict = true;
                    }
                }
                break;
            }
        }
        gm_mutex_unlock(&vc->surface_mu);

        if (did_evict) {
            gm_vs_release_evicted_list_outside_lock(vc, &evict_rec, 1u);
            evicted_total++;
        }
    }
    return evicted_total;
}

uint32_t gm_vs_cache_flush_idle(gm_vram_surf_cache_t *vc, uint64_t now_ns,
                                bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                void *ctx) {
    if (!vc) return 0u;
    gm_vram_surf_entry_t snaps[GM_VS_CACHE_CAP];
    uint32_t snap_count = 0u;

    /* Snapshot idle flush targets under surface_mu, then unlock BEFORE invoking flush_cb
     * (which may call rdna4_oneshot -> Rank 2 queue_mu; holding Rank 3 surface_mu would invert!). */
    gm_mutex_lock(&vc->surface_mu);
    if (vc->last_submit_ns != 0ull &&
        !gm_vs_quiescence_elapsed(vc->last_submit_ns, now_ns, GM_VS_IDLE_FLUSH_NS)) {
        vc->quiesce_deferrals++;
        gm_mutex_unlock(&vc->surface_mu);
        return 0u;
    }
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (!e->occupied || !e->admitted || !e->dirty_for_ios) continue;
        if (now_ns >= e->last_write_ns && (now_ns - e->last_write_ns) >= GM_VS_IDLE_FLUSH_NS) {
            /* Pin refcnt while flushing outside surface_mu so entry cannot be evicted mid-readback. */
            e->refcnt++;
            snaps[snap_count++] = *e;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);

    if (snap_count == 0u) return 0u;

    bool done[GM_VS_CACHE_CAP];
    for (uint32_t i = 0u; i < snap_count; ++i) {
        done[i] = flush_cb && flush_cb(ctx, &snaps[i]);
    }

    uint32_t flushed = 0u;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < snap_count; ++i) {
        for (uint32_t j = 0u; j < GM_VS_CACHE_CAP; ++j) {
            gm_vram_surf_entry_t *e = &vc->entries[j];
            if (e->occupied && e->vs_id == snaps[i].vs_id) {
                if (e->refcnt > 0u) e->refcnt--;
                if (done[i] && e->write_gen == snaps[i].write_gen) {
                    e->dirty_for_ios = false;
                    vc->flushes_completed++;
                    flushed++;
                }
                break;
            }
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return flushed;
}

/* ---- IOSurface Byte-Range Alias Detector ---- */

void gm_ioalias_init(gm_ioalias_t *a, bool enabled) {
    if (!a) return;
    memset(a, 0, sizeof(*a));
    a->enabled = enabled;
}

bool gm_ioalias_register(gm_ioalias_t *a, uintptr_t tex, uint32_t sid,
                         uint64_t offset, uint64_t length) {
    if (!a || !tex || !sid || length == 0ull) return false;
    if (offset > UINT64_MAX - length) return false;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (a->items[i].active && a->items[i].tex_handle == tex) {
            a->items[i].iosurface_id = sid;
            a->items[i].offset = offset;
            a->items[i].length = length;
            return true;
        }
    }
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (!a->items[i].active) {
            a->items[i] = (gm_alias_binding_t){
                .tex_handle = tex, .iosurface_id = sid,
                .offset = offset, .length = length,
                .dirty = false, .active = true,
            };
            a->count++;
            return true;
        }
    }
    return false;
}

void gm_ioalias_unregister(gm_ioalias_t *a, uintptr_t tex) {
    if (!a || !tex) return;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (a->items[i].active && a->items[i].tex_handle == tex) {
            memset(&a->items[i], 0, sizeof(a->items[i]));
            if (a->count > 0u) a->count--;
            return;
        }
    }
}

static bool gm_ranges_overlap(uint64_t o1, uint64_t l1, uint64_t o2, uint64_t l2) {
    return (o1 < o2 + l2) && (o2 < o1 + l1);
}

bool gm_ioalias_overlaps(const gm_ioalias_t *a, uintptr_t tex_a, uintptr_t tex_b) {
    if (!a || !a->enabled || !tex_a || !tex_b) return false;
    const gm_alias_binding_t *ba = NULL, *bb = NULL;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (!a->items[i].active) continue;
        if (a->items[i].tex_handle == tex_a) ba = &a->items[i];
        if (a->items[i].tex_handle == tex_b) bb = &a->items[i];
    }
    if (!ba || !bb || ba->iosurface_id != bb->iosurface_id) return false;
    return gm_ranges_overlap(ba->offset, ba->length, bb->offset, bb->length);
}

uint32_t gm_ioalias_mark_overlapping_dirty(gm_ioalias_t *a, uintptr_t writer_tex) {
    if (!a || !a->enabled || !writer_tex) return 0u;
    const gm_alias_binding_t *w = NULL;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (a->items[i].active && a->items[i].tex_handle == writer_tex) {
            w = &a->items[i];
            break;
        }
    }
    if (!w) return 0u;
    uint32_t marked = 0u;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        gm_alias_binding_t *e = &a->items[i];
        if (!e->active || e->tex_handle == writer_tex) continue;
        if (e->iosurface_id == w->iosurface_id &&
            gm_ranges_overlap(e->offset, e->length, w->offset, w->length)) {
            e->dirty = true;
            marked++;
        }
    }
    return marked;
}

/* ---- Resource Ledger ---- */

void gm_ledger_init(gm_ledger_t *l) {
    if (!l) return;
    memset(l, 0, sizeof(*l));
}

bool gm_ledger_insert(gm_ledger_t *l, uint64_t id, uint32_t kind, uint64_t bytes) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            l->entries[i].kind = kind;
            l->entries[i].bytes = bytes;
            return true;
        }
    }
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (!l->entries[i].occupied) {
            l->entries[i] = (gm_ledger_entry_t){
                .resource_id = id, .kind = kind, .bytes = bytes,
                .active_uses = 0u, .touch_count = 0ull, .occupied = true,
            };
            l->count++;
            return true;
        }
    }
    return false;
}

bool gm_ledger_touch(gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            l->entries[i].active_uses++;
            l->entries[i].touch_count++;
            return true;
        }
    }
    return false;
}

bool gm_ledger_untouch(gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            if (l->entries[i].active_uses > 0u) {
                l->entries[i].active_uses--;
                l->total_releases++;
                return true;
            }
            return false;
        }
    }
    return false;
}

bool gm_ledger_remove(gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            memset(&l->entries[i], 0, sizeof(l->entries[i]));
            if (l->count > 0u) l->count--;
            return true;
        }
    }
    return false;
}

const gm_ledger_entry_t *gm_ledger_find(const gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return NULL;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id)
            return &l->entries[i];
    }
    return NULL;
}

/* ---- Rectangle Helpers ---- */

gm_rect_t gm_rect_union(gm_rect_t a, gm_rect_t b) {
    if (a.w <= 0 || a.h <= 0) return b;
    if (b.w <= 0 || b.h <= 0) return a;
    int32_t x0 = a.x < b.x ? a.x : b.x;
    int32_t y0 = a.y < b.y ? a.y : b.y;
    int32_t x1a = a.x + a.w, x1b = b.x + b.w;
    int32_t y1a = a.y + a.h, y1b = b.y + b.h;
    int32_t x1 = x1a > x1b ? x1a : x1b;
    int32_t y1 = y1a > y1b ? y1a : y1b;
    return (gm_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

gm_rect_t gm_rect_clamp(gm_rect_t r, int32_t max_w, int32_t max_h) {
    if (max_w <= 0 || max_h <= 0 || r.w <= 0 || r.h <= 0)
        return (gm_rect_t){ 0, 0, 0, 0 };
    int32_t x0 = r.x < 0 ? 0 : r.x;
    int32_t y0 = r.y < 0 ? 0 : r.y;
    int32_t x1 = r.x + r.w;
    int32_t y1 = r.y + r.h;
    if (x1 > max_w) x1 = max_w;
    if (y1 > max_h) y1 = max_h;
    if (x1 <= x0 || y1 <= y0) return (gm_rect_t){ 0, 0, 0, 0 };
    return (gm_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

/* ---- Refcounted LRU Cache for Imported Producer GPU Timeline Fences ---- */

static void gm_shadow_fence_reap_cb(void *arg) {
    gm_shadow_fence_reap_t *node = (gm_shadow_fence_reap_t *)arg;
    if (!node) return;
    gm_shadow_fence_cache_t *c = node->cache;
    VkSemaphore to_destroy = VK_NULL_HANDLE;
    gm_shadow_fence_destroy_fn destroy_fn = NULL;
    void *cb_ctx = NULL;
    if (c) {
        pthread_mutex_lock(&c->cache_mu);
        if (!node->canceled) {
            gm_shadow_fence_reap_t **pp = &c->pending_reap;
            while (*pp) {
                if (*pp == node) {
                    *pp = node->next;
                    break;
                }
                pp = &(*pp)->next;
            }
            to_destroy = node->sem;
            destroy_fn = c->destroy_fn;
            cb_ctx = c->cb_ctx;
        }
        pthread_mutex_unlock(&c->cache_mu);
    }
    if (to_destroy != VK_NULL_HANDLE && destroy_fn) {
        destroy_fn(cb_ctx, to_destroy);
    }
    free(node);
}

static bool gm_shadow_fence_has_slot_locked(const gm_shadow_fence_cache_t *c) {
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        if (!c->slots[i].occupied || c->slots[i].refcnt == 0u) return true;
    }
    return false;
}

static bool gm_shadow_fence_insert_locked(gm_shadow_fence_cache_t *c,
                                          uint64_t token,
                                          VkSemaphore sem,
                                          gm_shadow_fence_reap_t **evict_out) {
    if (evict_out) *evict_out = NULL;
    int free_idx = -1;
    int lru_idx = -1;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        if (!c->slots[i].occupied) {
            if (free_idx < 0) free_idx = (int)i;
            continue;
        }
        /* Never evict an entry held by a live texture or in-flight readback (refcnt > 0). */
        if (c->slots[i].refcnt == 0u && c->slots[i].last_use < oldest) {
            oldest = c->slots[i].last_use;
            lru_idx = (int)i;
        }
    }
    int slot = free_idx;
    if (slot < 0) {
        if (lru_idx < 0) return false; /* All slots pinned by live holders -> fail closed. */
        gm_shadow_fence_reap_t *node = (gm_shadow_fence_reap_t *)malloc(sizeof(*node));
        if (!node) return false;
        node->export_token = c->slots[lru_idx].export_token;
        node->sem = c->slots[lru_idx].sem;
        node->canceled = false;
        node->cache = c;
        node->next = c->pending_reap;
        c->pending_reap = node;
        if (evict_out) *evict_out = node;
        slot = lru_idx;
    }
    c->slots[slot] = (gm_shadow_fence_slot_t){
        .occupied = true,
        .export_token = token,
        .sem = sem,
        .last_use = ++c->clock,
        .refcnt = 1u,
    };
    return true;
}

static void gm_shadow_fence_defer_reap(gm_shadow_fence_cache_t *c,
                                       gm_shadow_fence_reap_t *evict_node) {
    if (!c || !evict_node) return;
    if (c->pool) {
        /* Retire after at least submitted_serial + 1 (and past all active encoding CBs). */
        uint64_t ret_ser = gm_memory_pool_retire_serial(c->pool);
        uint64_t min_ser = atomic_load_explicit(&c->pool->submitted_serial, memory_order_seq_cst) + 1ull;
        uint64_t ser = (ret_ser > min_ser) ? ret_ser : min_ser;
        gm_memory_pool_defer_callback(c->pool, gm_shadow_fence_reap_cb, evict_node, ser);
    } else {
        gm_shadow_fence_reap_cb(evict_node);
    }
}

void gm_shadow_fence_cache_init(gm_shadow_fence_cache_t *c,
                                gm_memory_pool_t *pool,
                                void *cb_ctx,
                                gm_shadow_fence_import_fn import_fn,
                                gm_shadow_fence_destroy_fn destroy_fn) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->pool = pool;
    c->cb_ctx = cb_ctx;
    c->import_fn = import_fn;
    c->destroy_fn = destroy_fn;
    pthread_mutex_init(&c->import_mu, NULL);
    pthread_mutex_init(&c->cache_mu, NULL);
}

void gm_shadow_fence_cache_destroy(gm_shadow_fence_cache_t *c) {
    if (!c) return;
    VkSemaphore to_destroy[GM_SHADOW_FENCE_CACHE_CAP];
    uint32_t nd = 0u;
    gm_shadow_fence_destroy_fn destroy_fn = NULL;
    void *cb_ctx = NULL;

    pthread_mutex_lock(&c->cache_mu);
    destroy_fn = c->destroy_fn;
    cb_ctx = c->cb_ctx;
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        if (c->slots[i].occupied && c->slots[i].sem != VK_NULL_HANDLE) {
            to_destroy[nd++] = c->slots[i].sem;
        }
        memset(&c->slots[i], 0, sizeof(c->slots[i]));
    }
    /* Cancel any remaining pending-reap nodes (callbacks must already be drained before destroy). */
    while (c->pending_reap) {
        gm_shadow_fence_reap_t *node = c->pending_reap;
        c->pending_reap = node->next;
        node->next = NULL;
        if (!node->canceled && node->sem != VK_NULL_HANDLE && destroy_fn) {
            destroy_fn(cb_ctx, node->sem);
        }
        node->canceled = true;
        if (!c->pool) free(node);
    }
    pthread_mutex_unlock(&c->cache_mu);

    for (uint32_t i = 0u; i < nd; ++i) {
        if (destroy_fn) destroy_fn(cb_ctx, to_destroy[i]);
    }
    pthread_mutex_destroy(&c->cache_mu);
    pthread_mutex_destroy(&c->import_mu);
}

VkSemaphore gm_shadow_fence_cache_acquire(gm_shadow_fence_cache_t *c, uint64_t export_token) {
    if (!c || export_token == 0ull) return VK_NULL_HANDLE;

    /* Fast path: O(1) active cache hit (steady state is 1 persistent timeline per swapchain). */
    pthread_mutex_lock(&c->cache_mu);
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        if (c->slots[i].occupied && c->slots[i].export_token == export_token) {
            c->slots[i].last_use = ++c->clock;
            c->slots[i].refcnt++;
            VkSemaphore hit = c->slots[i].sem;
            pthread_mutex_unlock(&c->cache_mu);
            return hit;
        }
    }
    pthread_mutex_unlock(&c->cache_mu);

    /* Slow path: serialize miss/revival/import so two threads never race with -EEXIST. */
    gm_shadow_fence_reap_t *evict_node = NULL;
    pthread_mutex_lock(&c->import_mu);
    pthread_mutex_lock(&c->cache_mu);
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        if (c->slots[i].occupied && c->slots[i].export_token == export_token) {
            c->slots[i].last_use = ++c->clock;
            c->slots[i].refcnt++;
            VkSemaphore hit = c->slots[i].sem;
            pthread_mutex_unlock(&c->cache_mu);
            pthread_mutex_unlock(&c->import_mu);
            return hit;
        }
    }
    /* Check pending-reap list before calling import_fn: revive existing VkSemaphore to avoid
     * -EEXIST against a still-registered deduplicated kernel timeline handle. */
    for (gm_shadow_fence_reap_t **pp = &c->pending_reap; *pp; pp = &(*pp)->next) {
        gm_shadow_fence_reap_t *node = *pp;
        if (!node->canceled && node->export_token == export_token && node->sem != VK_NULL_HANDLE) {
            if (!gm_shadow_fence_has_slot_locked(c)) {
                pthread_mutex_unlock(&c->cache_mu);
                pthread_mutex_unlock(&c->import_mu);
                return VK_NULL_HANDLE;
            }
            VkSemaphore revived = node->sem;
            /* Unlink node BEFORE insert_locked, which may prepend an eviction node to head. */
            *pp = node->next;
            node->next = NULL;
            if (!gm_shadow_fence_insert_locked(c, export_token, revived, &evict_node)) {
                node->next = c->pending_reap;
                c->pending_reap = node;
                pthread_mutex_unlock(&c->cache_mu);
                pthread_mutex_unlock(&c->import_mu);
                return VK_NULL_HANDLE;
            }
            node->canceled = true;
            pthread_mutex_unlock(&c->cache_mu);
            pthread_mutex_unlock(&c->import_mu);
            gm_shadow_fence_defer_reap(c, evict_node);
            return revived;
        }
    }
    if (!gm_shadow_fence_has_slot_locked(c) || !c->import_fn) {
        pthread_mutex_unlock(&c->cache_mu);
        pthread_mutex_unlock(&c->import_mu);
        return VK_NULL_HANDLE;
    }
    gm_shadow_fence_import_fn import_fn = c->import_fn;
    gm_shadow_fence_destroy_fn destroy_fn = c->destroy_fn;
    void *cb_ctx = c->cb_ctx;
    pthread_mutex_unlock(&c->cache_mu);

    VkSemaphore imported = VK_NULL_HANDLE;
    int rc = import_fn(cb_ctx, export_token, &imported);
    if (rc != 0 || imported == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&c->import_mu);
        return VK_NULL_HANDLE;
    }

    pthread_mutex_lock(&c->cache_mu);
    bool stored = gm_shadow_fence_insert_locked(c, export_token, imported, &evict_node);
    pthread_mutex_unlock(&c->cache_mu);
    pthread_mutex_unlock(&c->import_mu);

    if (!stored) {
        if (destroy_fn) destroy_fn(cb_ctx, imported);
        return VK_NULL_HANDLE;
    }
    gm_shadow_fence_defer_reap(c, evict_node);
    return imported;
}

void gm_shadow_fence_cache_release(gm_shadow_fence_cache_t *c, uint64_t export_token) {
    if (!c || export_token == 0ull) return;
    pthread_mutex_lock(&c->cache_mu);
    for (uint32_t i = 0u; i < GM_SHADOW_FENCE_CACHE_CAP; ++i) {
        if (c->slots[i].occupied && c->slots[i].export_token == export_token) {
            if (c->slots[i].refcnt > 0u) c->slots[i].refcnt--;
            break;
        }
    }
    pthread_mutex_unlock(&c->cache_mu);
}
