/*
 * gm_vk_device.c - Vulkan 1.3/1.4 device setup, FSR 4.1 feature negotiation,
 * Dual-BAR VRAM policy, Seatbelt-safe VkPipelineCache persistence, and quarantine.
 */
#include "gm_vk_device.h"
#include "../garnet_async_compute.h"
#include "../garnet_video_plan.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

gm_lock_tls_t *gm_lock_tls(void) {
    static _Thread_local gm_lock_tls_t tls;
    return &tls;
}

static bool gm_vk_env_eq(const gm_platform_ops_t *p, const char *key, const char *val) {
    const char *v = (p && p->getenv_fn) ? p->getenv_fn(p->ctx, key) : getenv(key);
    return v && strcmp(v, val) == 0;
}

static const char *gm_vk_env_str(const gm_platform_ops_t *p, const char *key) {
    return (p && p->getenv_fn) ? p->getenv_fn(p->ctx, key) : getenv(key);
}

static const char *gm_vk_proc_name(const gm_platform_ops_t *p) {
    if (p && p->proc_name_fn) return p->proc_name_fn(p->ctx);
#ifdef __APPLE__
    return getprogname();
#else
    return NULL;
#endif
}

static const char *const k_mesa_cache_env_keys[3] = {
    "MESA_SHADER_CACHE_DISABLE",
    "MESA_SHADER_CACHE_DIR",
    "MESA_SHADER_CACHE_MAX_SIZE",
};

static int gm_mesa_cache_env_slot(const char *key) {
    if (!key) return -1;
    for (int i = 0; i < 3; ++i) {
        if (strcmp(key, k_mesa_cache_env_keys[i]) == 0) return i;
    }
    return -1;
}

void gm_mesa_cache_env_init(gm_mesa_cache_env_guard_t *g) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
}

int gm_mesa_cache_env_set(gm_mesa_cache_env_guard_t *g,
                          const gm_platform_ops_t *plat,
                          const char *key,
                          const char *val,
                          int overwrite) {
    if (!g || !key || !val) return -1;
    const int idx = gm_mesa_cache_env_slot(key);
    if (idx < 0) return -1;
    if (plat && !plat->setenv_fn) return 0;

    const char *cur = gm_vk_env_str(plat, key);
    if (!overwrite && cur != NULL) return 0;

    bool first_mod = false;
    if (!g->modified[idx]) {
        if (cur != NULL) {
            size_t len = strlen(cur) + 1u;
            char *copy = (char *)malloc(len);
            if (!copy) return -1;
            memcpy(copy, cur, len);
            g->prior_val[idx] = copy;
            g->had_prior[idx] = true;
        } else {
            g->prior_val[idx] = NULL;
            g->had_prior[idx] = false;
        }
        g->modified[idx] = true;
        first_mod = true;
    }

    int rc = plat ? plat->setenv_fn(plat->ctx, key, val, overwrite)
                  : gm_posix_setenv(NULL, key, val, overwrite);
    if (rc != 0 && first_mod) {
        free(g->prior_val[idx]);
        g->prior_val[idx] = NULL;
        g->had_prior[idx] = false;
        g->modified[idx] = false;
    }
    return rc;
}

void gm_mesa_cache_env_restore(gm_mesa_cache_env_guard_t *g,
                               const gm_platform_ops_t *plat) {
    if (!g) return;
    for (int i = 0; i < 3; ++i) {
        if (!g->modified[i]) continue;
        const char *key = k_mesa_cache_env_keys[i];
        if (g->had_prior[i] && g->prior_val[i]) {
            if (plat) {
                if (plat->setenv_fn) (void)plat->setenv_fn(plat->ctx, key, g->prior_val[i], 1);
            } else {
                (void)gm_posix_setenv(NULL, key, g->prior_val[i], 1);
            }
        } else {
            if (plat) {
                if (plat->unsetenv_fn) (void)plat->unsetenv_fn(plat->ctx, key);
            } else {
                (void)gm_posix_unsetenv(NULL, key);
            }
        }
        free(g->prior_val[i]);
        g->prior_val[i] = NULL;
        g->had_prior[i] = false;
        g->modified[i] = false;
    }
}

static bool gm_vk_has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0u; i < count; ++i) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

static bool gm_vk_add_ext_unique(const char **en_exts, uint32_t *n_exts, uint32_t cap, const char *name) {
    if (!en_exts || !n_exts || !name) return false;
    for (uint32_t i = 0u; i < *n_exts; ++i) {
        if (strcmp(en_exts[i], name) == 0) return true;
    }
    if (*n_exts >= cap) return false;
    en_exts[(*n_exts)++] = name;
    return true;
}

bool gm_vk_resolve_bar0_samples(const gm_bar0_probe_sample_t *samples,
                                size_t count,
                                uint64_t *out_bar0,
                                uint64_t *out_vram) {
    if (out_bar0) *out_bar0 = 0ull;
    if (out_vram) *out_vram = 0ull;
    if (!samples || count == 0u) return false;

    uint64_t bar0 = 0ull;
    uint64_t vram = 0ull;
    for (size_t i = 0u; i < count; ++i) {
        if (bar0 == 0ull && samples[i].rebar_bar0_bytes > 0ull)
            bar0 = samples[i].rebar_bar0_bytes;
        if (vram == 0ull && samples[i].vram_total_bytes > 0ull)
            vram = samples[i].vram_total_bytes;
    }
    for (size_t i = 0u; i < count; ++i) {
        if (bar0 == 0ull && samples[i].caps_visible > 0ull)
            bar0 = samples[i].caps_visible;
        if (vram == 0ull && samples[i].caps_physical > 0ull)
            vram = samples[i].caps_physical;
    }

    if (out_bar0) *out_bar0 = bar0;
    if (out_vram) *out_vram = vram;
    return (bar0 > 0ull || vram > 0ull);
}

gm_bar_policy_t gm_vk_derive_bar_policy(uint64_t bar0_bytes,
                                        uint64_t vram_bytes,
                                        bool shared_vram_env) {
    gm_bar_policy_t pol;
    memset(&pol, 0, sizeof(pol));
    pol.bar0_bytes = bar0_bytes;
    pol.vram_bytes = vram_bytes;

    /* Fail closed to Small-BAR unless BAR0 >= 1 GiB and covers >= 90% of discovered VRAM
     * (matches RADV's visible_vram_size*10 >= vram_size*9 threshold so firmware/pool reserves
     * in Garnet,MemoryCaps.visible or Vulkan heaps never misclassify Full-BAR as Small-BAR). */
    const bool bar0_covers_vram =
        (bar0_bytes >= vram_bytes) ||
        (bar0_bytes <= (UINT64_MAX / 10ull) && vram_bytes <= (UINT64_MAX / 9ull) &&
         bar0_bytes * 10ull >= vram_bytes * 9ull);
    if (bar0_bytes == 0ull || vram_bytes == 0ull ||
        bar0_bytes < (1ull << 30) || !bar0_covers_vram) {
        pol.full_bar = false;
        pol.vram_surf_cap = GM_BAR_SMALL_CAP_BYTES;
        pol.shared_vram_opt_in = false;
        pol.shared_vram_mode = GM_SHARED_VRAM_FORCE_OFF;
        return pol;
    }

    pol.full_bar = true;
    uint64_t scaled = vram_bytes / 8ull;
    if (scaled < GM_BAR_FULL_MIN_BYTES) scaled = GM_BAR_FULL_MIN_BYTES;
    if (scaled > GM_BAR_FULL_MAX_BYTES) scaled = GM_BAR_FULL_MAX_BYTES;
    pol.vram_surf_cap = scaled;
    pol.shared_vram_opt_in = shared_vram_env;
    pol.shared_vram_mode = shared_vram_env ? GM_SHARED_VRAM_FORCE_ON : GM_SHARED_VRAM_AUTO;
    return pol;
}

uint64_t gm_vk_host_visible_vram_bytes(const gm_vk_device_t *d) {
    if (!d) return 0ull;
    uint64_t vk_bytes = 0ull;
    uint32_t seen_heaps = 0u;
    const uint32_t type_count = d->mem_props.memoryTypeCount < VK_MAX_MEMORY_TYPES
        ? d->mem_props.memoryTypeCount : VK_MAX_MEMORY_TYPES;
    const uint32_t heap_count = d->mem_props.memoryHeapCount < VK_MAX_MEMORY_HEAPS
        ? d->mem_props.memoryHeapCount : VK_MAX_MEMORY_HEAPS;
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    for (uint32_t i = 0u; i < type_count; ++i) {
        if ((d->mem_props.memoryTypes[i].propertyFlags & want) != want) continue;
        const uint32_t hi = d->mem_props.memoryTypes[i].heapIndex;
        if (hi >= heap_count) continue;
        if (seen_heaps & (1u << hi)) continue;
        seen_heaps |= (1u << hi);
        vk_bytes += d->mem_props.memoryHeaps[hi].size;
    }
    if (vk_bytes > 0ull) return vk_bytes;
    return d->bar.bar0_bytes;
}

uint32_t gm_t1_bucket_for_ns(uint64_t duration_ns) {
    /* Logarithmic buckets: <100us, <500us, <2ms, <10ms, <50ms, <200ms, <1s, >=1s. */
    static const uint64_t edges[GM_T1_BUCKETS - 1u] = {
        UINT64_C(100000),
        UINT64_C(500000),
        UINT64_C(2000000),
        UINT64_C(10000000),
        UINT64_C(50000000),
        UINT64_C(200000000),
        UINT64_C(1000000000),
    };
    for (uint32_t i = 0u; i < GM_T1_BUCKETS - 1u; ++i) {
        if (duration_ns < edges[i]) return i;
    }
    return GM_T1_BUCKETS - 1u;
}

void gm_t1_record(gm_t1_telemetry_t *t1, uint64_t duration_ns,
                  const VkPipelineCreationFeedback *fb) {
    if (!t1) return;
    uint32_t b = gm_t1_bucket_for_ns(duration_ns);
    atomic_fetch_add_explicit(&t1->bucket_count[b], 1ull, memory_order_relaxed);
    atomic_fetch_add_explicit(&t1->total_count, 1ull, memory_order_relaxed);
    atomic_fetch_add_explicit(&t1->total_ns, duration_ns, memory_order_relaxed);
    if (fb && (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) {
        atomic_fetch_add_explicit(&t1->fb_valid, 1ull, memory_order_relaxed);
        if (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT)
            atomic_fetch_add_explicit(&t1->fb_cache_hit, 1ull, memory_order_relaxed);
        if (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_BASE_PIPELINE_ACCELERATION_BIT)
            atomic_fetch_add_explicit(&t1->fb_base_accel, 1ull, memory_order_relaxed);
        atomic_fetch_add_explicit(&t1->fb_stage_ns, fb->duration, memory_order_relaxed);
    }
}

void gm_vk_quarantine(gm_vk_device_t *d, VkResult fault) {
    if (!d || fault == VK_SUCCESS) return;
    int expected = (int)VK_SUCCESS;
    /* Before the latch: gm_vk_try_recover() must see every fault that its probe does not cover. */
    atomic_fetch_add(&d->quarantine_gen, 1u);
    atomic_compare_exchange_strong(&d->submit_fault, &expected, (int)fault);
}

bool gm_vk_is_quarantined(const gm_vk_device_t *d) {
    if (!d) return true;
    return atomic_load_explicit(&d->submit_fault, memory_order_acquire) != (int)VK_SUCCESS;
}

VkResult gm_vk_fault_code(const gm_vk_device_t *d) {
    if (!d) return VK_ERROR_DEVICE_LOST;
    return (VkResult)atomic_load_explicit(&d->submit_fault, memory_order_acquire);
}

static void gm_vk_recovery_lock(gm_vk_device_t *d) {
    while (atomic_exchange_explicit(&d->recovery_lock, 1u, memory_order_acquire) != 0u) {
        /* spin */
    }
}

static void gm_vk_recovery_unlock(gm_vk_device_t *d) {
    atomic_store_explicit(&d->recovery_lock, 0u, memory_order_release);
}

static uint32_t gm_vk_recovery_count_active(const gm_vk_recovery_budget_t *b,
                                            uint64_t now_ns,
                                            bool *out_clock_regressed) {
    const uint32_t n = b->count <= GM_VK_RECOVERY_MAX_ATTEMPTS
                           ? b->count
                           : GM_VK_RECOVERY_MAX_ATTEMPTS;
    uint32_t used = 0u;
    bool regressed = false;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint64_t s = b->stamps[i];
        if (now_ns < s) {
            regressed = true;
            ++used;
        } else if ((now_ns - s) < GM_VK_RECOVERY_WINDOW_NS) {
            ++used;
        }
    }
    if (out_clock_regressed) *out_clock_regressed = regressed;
    return used;
}

uint32_t gm_vk_recovery_budget_used(gm_vk_device_t *d, uint64_t now_ns) {
    if (!d) return GM_VK_RECOVERY_MAX_ATTEMPTS;
    gm_vk_recovery_lock(d);
    const uint32_t used = gm_vk_recovery_count_active(&d->recovery_budget, now_ns, NULL);
    gm_vk_recovery_unlock(d);
    return used;
}

bool gm_vk_recovery_allowed(gm_vk_device_t *d,
                            bool kernel_healthy,
                            bool clean_probe_ok,
                            uint64_t now_ns) {
    if (!d || !kernel_healthy || !clean_probe_ok) return false;
    if (atomic_load_explicit(&d->submit_fault, memory_order_acquire) != (int)VK_ERROR_DEVICE_LOST) {
        return false;
    }
    gm_vk_recovery_lock(d);
    bool regressed = false;
    const uint32_t used = gm_vk_recovery_count_active(&d->recovery_budget, now_ns, &regressed);
    gm_vk_recovery_unlock(d);
    return !regressed && used < GM_VK_RECOVERY_MAX_ATTEMPTS;
}

bool gm_vk_try_clear_quarantine(gm_vk_device_t *d,
                                bool kernel_healthy,
                                bool clean_probe_ok,
                                uint64_t now_ns) {
    if (!d || !kernel_healthy || !clean_probe_ok) return false;
    gm_vk_recovery_lock(d);
    if (atomic_load_explicit(&d->submit_fault, memory_order_acquire) != (int)VK_ERROR_DEVICE_LOST) {
        gm_vk_recovery_unlock(d);
        return false;
    }
    gm_vk_recovery_budget_t *b = &d->recovery_budget;
    const uint32_t n = b->count <= GM_VK_RECOVERY_MAX_ATTEMPTS
                           ? b->count
                           : GM_VK_RECOVERY_MAX_ATTEMPTS;
    gm_vk_recovery_budget_t next;
    memset(&next, 0, sizeof(next));
    for (uint32_t i = 0u; i < n; ++i) {
        const uint64_t s = b->stamps[i];
        if (now_ns < s) {
            gm_vk_recovery_unlock(d);
            return false;
        }
        if ((now_ns - s) < GM_VK_RECOVERY_WINDOW_NS) {
            next.stamps[next.count++] = s;
        }
    }
    if (next.count >= GM_VK_RECOVERY_MAX_ATTEMPTS) {
        *b = next;
        gm_vk_recovery_unlock(d);
        return false;
    }
    next.stamps[next.count++] = now_ns;
    *b = next;
    atomic_store(&d->submit_fault, (int)VK_SUCCESS);
    gm_vk_recovery_unlock(d);
    return true;
}

static bool gm_vk_probe_wait(gm_vk_device_t *d, uint64_t wait_ns) {
    gm_vk_recovery_probe_t *p = &d->recovery_probe;
    for (uint32_t i = 0u; i < 3u; ++i) {
        if ((p->pending & (1u << i)) == 0u) continue;
        if (d->vk.wait_for_fences(d->dev, 1u, &p->fence[i], VK_TRUE, wait_ns) != VK_SUCCESS) return false;
        p->pending &= ~(1u << i);
    }
    return true;
}

static bool gm_vk_probe_submit(gm_vk_device_t *d, uint32_t generation) {
    gm_vk_recovery_probe_t *p = &d->recovery_probe;
    const VkQueue queues[3] = { d->gfx_q, d->compute_q, d->transfer_q };
    gm_mutex_t *const locks[3] = { &d->queue_mu, &d->compute_q_mu, &d->transfer_q_mu };
    p->generation = generation;
    p->complete = false;
    for (uint32_t i = 0u; i < 3u; ++i) {
        bool repeated = queues[i] == VK_NULL_HANDLE;
        for (uint32_t j = 0u; j < i; ++j) repeated = repeated || queues[j] == queues[i];
        if (repeated) continue;
        if (p->fence[i] == VK_NULL_HANDLE) {
            const VkFenceCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            if (d->vk.create_fence(d->dev, &ci, NULL, &p->fence[i]) != VK_SUCCESS) {
                p->fence[i] = VK_NULL_HANDLE;
                return false;
            }
        } else if (d->vk.reset_fences(d->dev, 1u, &p->fence[i]) != VK_SUCCESS) {
            return false;
        }
        gm_mutex_lock(locks[i]);
        const VkResult r = d->vk.queue_submit(queues[i], 0u, NULL, p->fence[i]);
        gm_mutex_unlock(locks[i]);
        if (r != VK_SUCCESS) return false;
        p->pending |= 1u << i;
    }
    p->complete = true;
    return true;
}

bool gm_vk_try_recover(gm_vk_device_t *d, bool kernel_healthy, uint64_t now_ns, uint64_t wait_ns) {
    if (!d || d->dev == VK_NULL_HANDLE || d->gfx_q == VK_NULL_HANDLE || !d->vk.create_fence ||
        !d->vk.reset_fences || !d->vk.wait_for_fences || !d->vk.queue_submit ||
        !gm_vk_recovery_allowed(d, kernel_healthy, true, now_ns)) {
        return false;
    }
    if (atomic_exchange(&d->recovery_probe_busy, 1u) != 0u) return false;
    gm_vk_recovery_probe_t *p = &d->recovery_probe;
    bool recovered = false;
    if (p->last_ns == 0ull ||
        (now_ns >= p->last_ns && now_ns - p->last_ns >= GM_VK_RECOVERY_PROBE_INTERVAL_NS)) {
        p->last_ns = now_ns;
        const uint32_t generation = atomic_load(&d->quarantine_gen);
        const bool resumed = p->pending != 0u;
        bool clean = !resumed || gm_vk_probe_wait(d, wait_ns);
        /* Fences from before the latest fault do not cover the work of that fault, and a submission
         * that failed halfway does not cover the queues after it. */
        if (clean && (!resumed || !p->complete || p->generation != generation))
            clean = gm_vk_probe_submit(d, generation) && gm_vk_probe_wait(d, wait_ns);
        recovered = clean && atomic_load(&d->quarantine_gen) == generation &&
                    gm_vk_try_clear_quarantine(d, kernel_healthy, true, now_ns);
        /* A fault can still land between that check and the clear. */
        if (recovered && atomic_load(&d->quarantine_gen) != generation) {
            gm_vk_quarantine(d, VK_ERROR_DEVICE_LOST);
            recovered = false;
        }
    }
    atomic_store(&d->recovery_probe_busy, 0u);
    return recovered;
}

int gm_vk_find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                        uint32_t type_bits,
                        VkMemoryPropertyFlags required,
                        VkMemoryPropertyFlags preferred,
                        VkMemoryPropertyFlags avoid) {
    if (!mp) return -1;
    int best = -1;
    int best_score = -1000;
    for (uint32_t i = 0u; i < mp->memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        if ((type_bits & (1u << i)) == 0u) continue;
        VkMemoryPropertyFlags f = mp->memoryTypes[i].propertyFlags;
        if ((f & required) != required) continue;
        int score = 0;
        if (preferred && (f & preferred) == preferred) score += 10;
        if (avoid && (f & avoid) != 0u) score -= 20;
        if (score > best_score) {
            best_score = score;
            best = (int)i;
        }
    }
    return best;
}

int gm_pipecache_load_blob(const gm_vk_device_t *d,
                           const char *path,
                           uint8_t **out_data,
                           size_t *out_len) {
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0u;
    if (!d || !path || !path[0] || !out_data || !out_len) return -EINVAL;

    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -EINVAL;
    }
    if ((uint64_t)st.st_size < sizeof(gm_pipecache_hdr_t)) {
        close(fd);
        return -EINVAL;
    }
    gm_pipecache_hdr_t hdr;
    if (read(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) {
        close(fd);
        return -EIO;
    }
    if (hdr.magic != GM_PIPECACHE_MAGIC || hdr.version != GM_PIPECACHE_VERSION ||
        hdr.payload_len == 0u || hdr.payload_len > d->cache_max_bytes ||
        hdr.vendor_id != d->props.vendorID || hdr.device_id != d->props.deviceID ||
        memcmp(hdr.cache_uuid, d->props.pipelineCacheUUID, VK_UUID_SIZE) != 0 ||
        (uint64_t)st.st_size != sizeof(gm_pipecache_hdr_t) + (uint64_t)hdr.payload_len) {
        close(fd);
        return -EINVAL;
    }

    uint8_t *buf = (uint8_t *)malloc(hdr.payload_len);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }
    size_t got = 0u;
    while (got < hdr.payload_len) {
        ssize_t n = read(fd, buf + got, hdr.payload_len - got);
        if (n <= 0) {
            free(buf);
            close(fd);
            return -EIO;
        }
        got += (size_t)n;
    }
    close(fd);

    if (gm_fnv1a64(buf, hdr.payload_len) != hdr.fnv1a64) {
        free(buf);
        return -EINVAL;
    }
    *out_data = buf;
    *out_len = hdr.payload_len;
    return 0;
}

int gm_pipecache_save_blob(const gm_vk_device_t *d,
                           const char *path,
                           const uint8_t *data,
                           size_t len) {
    if (!d || !path || !path[0] || !data || len == 0u) return -EINVAL;
    if (len > d->cache_max_bytes) return -EFBIG;

    char tmp_path[640];
    int wn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%u", path, (unsigned)getpid());
    if (wn <= 0 || (size_t)wn >= sizeof(tmp_path)) return -ENAMETOOLONG;

    (void)unlink(tmp_path);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -errno;

    gm_pipecache_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic       = GM_PIPECACHE_MAGIC;
    hdr.version     = GM_PIPECACHE_VERSION;
    hdr.vendor_id   = d->props.vendorID;
    hdr.device_id   = d->props.deviceID;
    memcpy(hdr.cache_uuid, d->props.pipelineCacheUUID, VK_UUID_SIZE);
    hdr.payload_len = (uint32_t)len;
    hdr.fnv1a64     = gm_fnv1a64(data, len);

    ssize_t hw = write(fd, &hdr, sizeof(hdr));
    if (hw != (ssize_t)sizeof(hdr)) {
        int e = errno ? errno : EIO;
        close(fd);
        (void)unlink(tmp_path);
        return -e;
    }
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = write(fd, data + sent, len - sent);
        if (n <= 0) {
            int e = errno ? errno : EIO;
            close(fd);
            (void)unlink(tmp_path);
            return -e;
        }
        sent += (size_t)n;
    }

    /* Best-effort fsync: Seatbelt EPERM/EACCES/ENOTSUP is non-fatal (Safari WebKit.GPU). */
    int fs_rc = d->plat.fsync_fn ? d->plat.fsync_fn(d->plat.ctx, fd) : fsync(fd);
    if (fs_rc != 0) {
        int e = errno;
        if (e != EPERM && e != EACCES && e != ENOTSUP && e != EOPNOTSUPP && e != EINVAL) {
            close(fd);
            (void)unlink(tmp_path);
            return -e;
        }
    }
    close(fd);

    if (rename(tmp_path, path) != 0) {
        int e = errno ? errno : EIO;
        (void)unlink(tmp_path);
        return -e;
    }
    return 0;
}

int gm_pipecache_flush_sync(gm_vk_device_t *d) {
    if (!d || !d->ok || !d->disk_cache_enabled || d->pc == VK_NULL_HANDLE || !d->cache_path[0])
        return 0;
    if (!d->vk.get_pipeline_cache_data) return 0;

    size_t sz = 0u;
    if (d->vk.get_pipeline_cache_data(d->dev, d->pc, &sz, NULL) != VK_SUCCESS || sz == 0u)
        return 0;
    if (sz > d->cache_max_bytes) return -EFBIG;

    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return -ENOMEM;
    if (d->vk.get_pipeline_cache_data(d->dev, d->pc, &sz, buf) != VK_SUCCESS || sz == 0u) {
        free(buf);
        return -EIO;
    }
    int rc = gm_pipecache_save_blob(d, d->cache_path, buf, sz);
    free(buf);
    if (rc == 0) {
        uint64_t now = d->plat.now_ns_fn ? d->plat.now_ns_fn(d->plat.ctx) : gm_posix_now_ns(NULL);
        atomic_store_explicit(&d->last_save_ns, now, memory_order_release);
        atomic_store_explicit(&d->compiles_since_save, 0u, memory_order_release);
    }
    return rc;
}

static void gm_pipecache_bg_save(void *arg) {
    gm_vk_device_t *d = (gm_vk_device_t *)arg;
    (void)gm_pipecache_flush_sync(d);
    atomic_store_explicit(&d->save_pending, 0, memory_order_release);
}

void gm_pipecache_note_compile(gm_vk_device_t *d, uint64_t elapsed_ns) {
    if (!d || !d->disk_cache_enabled || !d->cache_path[0]) return;
    uint32_t n = atomic_fetch_add_explicit(&d->compiles_since_save, 1u, memory_order_acq_rel) + 1u;
    if (n < GM_PIPECACHE_BATCH_TRIG && elapsed_ns < GM_PIPECACHE_SLOW_NS) return;

    uint64_t now = d->plat.now_ns_fn ? d->plat.now_ns_fn(d->plat.ctx) : gm_posix_now_ns(NULL);
    uint64_t last = atomic_load_explicit(&d->last_save_ns, memory_order_acquire);
    if (last != 0ull && now > last && (now - last) < GM_PIPECACHE_DEBOUNCE_NS) return;

    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&d->save_pending, &expected, 1,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    if (d->plat.dispatch_bg_fn) {
        d->plat.dispatch_bg_fn(d->plat.ctx, gm_pipecache_bg_save, d);
    } else {
        gm_pipecache_bg_save(d);
    }
}

static void gm_vk_resolve_instance_procs(gm_vk_dispatch_t *vk, VkInstance inst) {
    if (!vk || !vk->get_instance_proc_addr || inst == VK_NULL_HANDLE) return;
    PFN_vkGetInstanceProcAddr gipa = vk->get_instance_proc_addr;

#define GM_RES_INST(field, type, sym) do { \
    if (!vk->field) { \
        PFN_vkVoidFunction fn_ = gipa(inst, (sym)); \
        if (fn_) vk->field = (type)fn_; \
    } \
} while (0)
#define GM_RES_INST_ALT(field, type, sym1, sym2) do { \
    if (!vk->field) { \
        PFN_vkVoidFunction fn_ = gipa(inst, (sym1)); \
        if (!fn_) fn_ = gipa(inst, (sym2)); \
        if (fn_) vk->field = (type)fn_; \
    } \
} while (0)

    GM_RES_INST(destroy_instance, PFN_vkDestroyInstance, "vkDestroyInstance");
    GM_RES_INST(enumerate_physical_devices, PFN_vkEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
    GM_RES_INST(get_pd_properties, PFN_vkGetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
    GM_RES_INST_ALT(get_pd_properties2, PFN_vkGetPhysicalDeviceProperties2,
                    "vkGetPhysicalDeviceProperties2", "vkGetPhysicalDeviceProperties2KHR");
    GM_RES_INST(get_pd_features, PFN_vkGetPhysicalDeviceFeatures, "vkGetPhysicalDeviceFeatures");
    GM_RES_INST_ALT(get_pd_features2, PFN_vkGetPhysicalDeviceFeatures2,
                    "vkGetPhysicalDeviceFeatures2", "vkGetPhysicalDeviceFeatures2KHR");
    GM_RES_INST(get_pd_memory_properties, PFN_vkGetPhysicalDeviceMemoryProperties,
                "vkGetPhysicalDeviceMemoryProperties");
    GM_RES_INST_ALT(get_pd_memory_properties2, PFN_vkGetPhysicalDeviceMemoryProperties2,
                    "vkGetPhysicalDeviceMemoryProperties2", "vkGetPhysicalDeviceMemoryProperties2KHR");
    GM_RES_INST(get_pd_queue_family_properties, PFN_vkGetPhysicalDeviceQueueFamilyProperties,
                "vkGetPhysicalDeviceQueueFamilyProperties");
    GM_RES_INST(enumerate_device_ext_properties, PFN_vkEnumerateDeviceExtensionProperties,
                "vkEnumerateDeviceExtensionProperties");
    GM_RES_INST(get_pd_format_properties, PFN_vkGetPhysicalDeviceFormatProperties,
                "vkGetPhysicalDeviceFormatProperties");
    GM_RES_INST_ALT(get_pd_format_properties2, PFN_vkGetPhysicalDeviceFormatProperties2,
                    "vkGetPhysicalDeviceFormatProperties2", "vkGetPhysicalDeviceFormatProperties2KHR");
    GM_RES_INST(get_pd_image_format_properties, PFN_vkGetPhysicalDeviceImageFormatProperties,
                "vkGetPhysicalDeviceImageFormatProperties");
    GM_RES_INST_ALT(get_pd_image_format_properties2, PFN_vkGetPhysicalDeviceImageFormatProperties2,
                    "vkGetPhysicalDeviceImageFormatProperties2", "vkGetPhysicalDeviceImageFormatProperties2KHR");
    GM_RES_INST(create_device, PFN_vkCreateDevice, "vkCreateDevice");
    GM_RES_INST(get_device_proc_addr, PFN_vkGetDeviceProcAddr, "vkGetDeviceProcAddr");
    GM_RES_INST(get_pd_coop_matrix_props, PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR,
                "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");

#undef GM_RES_INST
#undef GM_RES_INST_ALT
}

static PFN_vkVoidFunction gm_vk_lookup_dev(const gm_vk_dispatch_t *vk,
                                           VkInstance inst, VkDevice dev,
                                           const char *sym) {
    PFN_vkVoidFunction fn = NULL;
    if (vk->get_device_proc_addr && dev != VK_NULL_HANDLE)
        fn = vk->get_device_proc_addr(dev, sym);
    if (!fn && vk->get_instance_proc_addr && inst != VK_NULL_HANDLE)
        fn = vk->get_instance_proc_addr(inst, sym);
    return fn;
}

static void gm_vk_resolve_device_procs(gm_vk_dispatch_t *vk, VkInstance inst, VkDevice dev) {
    if (!vk || dev == VK_NULL_HANDLE) return;
    if (!vk->get_device_proc_addr && !vk->get_instance_proc_addr) return;

#define GM_RES_DEV(field, type, sym) do { \
    if (!vk->field) { \
        PFN_vkVoidFunction fn_ = gm_vk_lookup_dev(vk, inst, dev, (sym)); \
        if (fn_) vk->field = (type)fn_; \
    } \
} while (0)
#define GM_RES_DEV_ALT(field, type, sym1, sym2) do { \
    if (!vk->field) { \
        PFN_vkVoidFunction fn_ = gm_vk_lookup_dev(vk, inst, dev, (sym1)); \
        if (!fn_) fn_ = gm_vk_lookup_dev(vk, inst, dev, (sym2)); \
        if (fn_) vk->field = (type)fn_; \
    } \
} while (0)

    GM_RES_DEV(destroy_device, PFN_vkDestroyDevice, "vkDestroyDevice");
    GM_RES_DEV(get_device_queue, PFN_vkGetDeviceQueue, "vkGetDeviceQueue");
    GM_RES_DEV(device_wait_idle, PFN_vkDeviceWaitIdle, "vkDeviceWaitIdle");
    GM_RES_DEV(queue_submit, PFN_vkQueueSubmit, "vkQueueSubmit");
    GM_RES_DEV(queue_wait_idle, PFN_vkQueueWaitIdle, "vkQueueWaitIdle");
    GM_RES_DEV(queue_bind_sparse, PFN_vkQueueBindSparse, "vkQueueBindSparse");
    GM_RES_DEV(allocate_memory, PFN_vkAllocateMemory, "vkAllocateMemory");
    GM_RES_DEV(free_memory, PFN_vkFreeMemory, "vkFreeMemory");
    GM_RES_DEV(map_memory, PFN_vkMapMemory, "vkMapMemory");
    GM_RES_DEV(unmap_memory, PFN_vkUnmapMemory, "vkUnmapMemory");
    GM_RES_DEV(flush_mapped_memory_ranges, PFN_vkFlushMappedMemoryRanges, "vkFlushMappedMemoryRanges");
    GM_RES_DEV(invalidate_mapped_memory_ranges, PFN_vkInvalidateMappedMemoryRanges,
               "vkInvalidateMappedMemoryRanges");
    GM_RES_DEV(create_buffer, PFN_vkCreateBuffer, "vkCreateBuffer");
    GM_RES_DEV(destroy_buffer, PFN_vkDestroyBuffer, "vkDestroyBuffer");
    GM_RES_DEV(bind_buffer_memory, PFN_vkBindBufferMemory, "vkBindBufferMemory");
    GM_RES_DEV(get_buffer_memory_requirements, PFN_vkGetBufferMemoryRequirements,
               "vkGetBufferMemoryRequirements");
    GM_RES_DEV_ALT(get_buffer_memory_requirements2, PFN_vkGetBufferMemoryRequirements2,
                   "vkGetBufferMemoryRequirements2", "vkGetBufferMemoryRequirements2KHR");
    GM_RES_DEV_ALT(get_buffer_device_address, PFN_vkGetBufferDeviceAddress,
                   "vkGetBufferDeviceAddress", "vkGetBufferDeviceAddressKHR");
    GM_RES_DEV(create_buffer_view, PFN_vkCreateBufferView, "vkCreateBufferView");
    GM_RES_DEV(destroy_buffer_view, PFN_vkDestroyBufferView, "vkDestroyBufferView");
    GM_RES_DEV(create_image, PFN_vkCreateImage, "vkCreateImage");
    GM_RES_DEV(destroy_image, PFN_vkDestroyImage, "vkDestroyImage");
    GM_RES_DEV(bind_image_memory, PFN_vkBindImageMemory, "vkBindImageMemory");
    GM_RES_DEV(get_image_memory_requirements, PFN_vkGetImageMemoryRequirements,
               "vkGetImageMemoryRequirements");
    GM_RES_DEV_ALT(get_image_memory_requirements2, PFN_vkGetImageMemoryRequirements2,
                   "vkGetImageMemoryRequirements2", "vkGetImageMemoryRequirements2KHR");
    GM_RES_DEV(get_image_subresource_layout, PFN_vkGetImageSubresourceLayout,
               "vkGetImageSubresourceLayout");
    GM_RES_DEV(create_image_view, PFN_vkCreateImageView, "vkCreateImageView");
    GM_RES_DEV(destroy_image_view, PFN_vkDestroyImageView, "vkDestroyImageView");
    GM_RES_DEV(create_sampler, PFN_vkCreateSampler, "vkCreateSampler");
    GM_RES_DEV(destroy_sampler, PFN_vkDestroySampler, "vkDestroySampler");
    GM_RES_DEV(create_shader_module, PFN_vkCreateShaderModule, "vkCreateShaderModule");
    GM_RES_DEV(destroy_shader_module, PFN_vkDestroyShaderModule, "vkDestroyShaderModule");
    GM_RES_DEV(create_pipeline_cache, PFN_vkCreatePipelineCache, "vkCreatePipelineCache");
    GM_RES_DEV(destroy_pipeline_cache, PFN_vkDestroyPipelineCache, "vkDestroyPipelineCache");
    GM_RES_DEV(get_pipeline_cache_data, PFN_vkGetPipelineCacheData, "vkGetPipelineCacheData");
    GM_RES_DEV(merge_pipeline_caches, PFN_vkMergePipelineCaches, "vkMergePipelineCaches");
    GM_RES_DEV(create_descriptor_set_layout, PFN_vkCreateDescriptorSetLayout,
               "vkCreateDescriptorSetLayout");
    GM_RES_DEV(destroy_descriptor_set_layout, PFN_vkDestroyDescriptorSetLayout,
               "vkDestroyDescriptorSetLayout");
    GM_RES_DEV(create_pipeline_layout, PFN_vkCreatePipelineLayout, "vkCreatePipelineLayout");
    GM_RES_DEV(destroy_pipeline_layout, PFN_vkDestroyPipelineLayout, "vkDestroyPipelineLayout");
    GM_RES_DEV(create_render_pass, PFN_vkCreateRenderPass, "vkCreateRenderPass");
    GM_RES_DEV(destroy_render_pass, PFN_vkDestroyRenderPass, "vkDestroyRenderPass");
    GM_RES_DEV(create_framebuffer, PFN_vkCreateFramebuffer, "vkCreateFramebuffer");
    GM_RES_DEV(destroy_framebuffer, PFN_vkDestroyFramebuffer, "vkDestroyFramebuffer");
    GM_RES_DEV(create_graphics_pipelines, PFN_vkCreateGraphicsPipelines,
               "vkCreateGraphicsPipelines");
    GM_RES_DEV(create_compute_pipelines, PFN_vkCreateComputePipelines, "vkCreateComputePipelines");
    GM_RES_DEV(destroy_pipeline, PFN_vkDestroyPipeline, "vkDestroyPipeline");
    GM_RES_DEV(create_descriptor_pool, PFN_vkCreateDescriptorPool, "vkCreateDescriptorPool");
    GM_RES_DEV(reset_descriptor_pool, PFN_vkResetDescriptorPool, "vkResetDescriptorPool");
    GM_RES_DEV(destroy_descriptor_pool, PFN_vkDestroyDescriptorPool, "vkDestroyDescriptorPool");
    GM_RES_DEV(allocate_descriptor_sets, PFN_vkAllocateDescriptorSets, "vkAllocateDescriptorSets");
    GM_RES_DEV(update_descriptor_sets, PFN_vkUpdateDescriptorSets, "vkUpdateDescriptorSets");
    GM_RES_DEV(create_command_pool, PFN_vkCreateCommandPool, "vkCreateCommandPool");
    GM_RES_DEV(destroy_command_pool, PFN_vkDestroyCommandPool, "vkDestroyCommandPool");
    GM_RES_DEV(allocate_command_buffers, PFN_vkAllocateCommandBuffers, "vkAllocateCommandBuffers");
    GM_RES_DEV(free_command_buffers, PFN_vkFreeCommandBuffers, "vkFreeCommandBuffers");
    GM_RES_DEV(reset_command_buffer, PFN_vkResetCommandBuffer, "vkResetCommandBuffer");
    GM_RES_DEV(begin_command_buffer, PFN_vkBeginCommandBuffer, "vkBeginCommandBuffer");
    GM_RES_DEV(end_command_buffer, PFN_vkEndCommandBuffer, "vkEndCommandBuffer");
    GM_RES_DEV(create_fence, PFN_vkCreateFence, "vkCreateFence");
    GM_RES_DEV(destroy_fence, PFN_vkDestroyFence, "vkDestroyFence");
    GM_RES_DEV(wait_for_fences, PFN_vkWaitForFences, "vkWaitForFences");
    GM_RES_DEV(reset_fences, PFN_vkResetFences, "vkResetFences");
    GM_RES_DEV(get_fence_status, PFN_vkGetFenceStatus, "vkGetFenceStatus");
    GM_RES_DEV(create_semaphore, PFN_vkCreateSemaphore, "vkCreateSemaphore");
    GM_RES_DEV(destroy_semaphore, PFN_vkDestroySemaphore, "vkDestroySemaphore");
    GM_RES_DEV_ALT(wait_semaphores, PFN_vkWaitSemaphores, "vkWaitSemaphores", "vkWaitSemaphoresKHR");
    GM_RES_DEV_ALT(signal_semaphore, PFN_vkSignalSemaphore,
                   "vkSignalSemaphore", "vkSignalSemaphoreKHR");
    GM_RES_DEV_ALT(get_semaphore_counter_value, PFN_vkGetSemaphoreCounterValue,
                   "vkGetSemaphoreCounterValue", "vkGetSemaphoreCounterValueKHR");
    GM_RES_DEV(create_query_pool, PFN_vkCreateQueryPool, "vkCreateQueryPool");
    GM_RES_DEV(destroy_query_pool, PFN_vkDestroyQueryPool, "vkDestroyQueryPool");
    GM_RES_DEV(get_query_pool_results, PFN_vkGetQueryPoolResults, "vkGetQueryPoolResults");
    GM_RES_DEV(cmd_bind_pipeline, PFN_vkCmdBindPipeline, "vkCmdBindPipeline");
    GM_RES_DEV(cmd_bind_descriptor_sets, PFN_vkCmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    GM_RES_DEV(cmd_push_constants, PFN_vkCmdPushConstants, "vkCmdPushConstants");
    GM_RES_DEV_ALT(cmd_push_descriptor_set, PFN_vkCmdPushDescriptorSetKHR,
                   "vkCmdPushDescriptorSetKHR", "vkCmdPushDescriptorSet");
    GM_RES_DEV(cmd_pipeline_barrier, PFN_vkCmdPipelineBarrier, "vkCmdPipelineBarrier");
    GM_RES_DEV_ALT(cmd_pipeline_barrier2, PFN_vkCmdPipelineBarrier2,
                   "vkCmdPipelineBarrier2", "vkCmdPipelineBarrier2KHR");
    GM_RES_DEV(cmd_copy_buffer, PFN_vkCmdCopyBuffer, "vkCmdCopyBuffer");
    GM_RES_DEV(cmd_copy_image, PFN_vkCmdCopyImage, "vkCmdCopyImage");
    GM_RES_DEV(cmd_copy_buffer_to_image, PFN_vkCmdCopyBufferToImage, "vkCmdCopyBufferToImage");
    GM_RES_DEV(cmd_copy_image_to_buffer, PFN_vkCmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");
    GM_RES_DEV(cmd_fill_buffer, PFN_vkCmdFillBuffer, "vkCmdFillBuffer");
    GM_RES_DEV(cmd_blit_image, PFN_vkCmdBlitImage, "vkCmdBlitImage");
    GM_RES_DEV(cmd_begin_render_pass, PFN_vkCmdBeginRenderPass, "vkCmdBeginRenderPass");
    GM_RES_DEV(cmd_end_render_pass, PFN_vkCmdEndRenderPass, "vkCmdEndRenderPass");
    GM_RES_DEV_ALT(cmd_begin_rendering, PFN_vkCmdBeginRendering,
                   "vkCmdBeginRendering", "vkCmdBeginRenderingKHR");
    GM_RES_DEV_ALT(cmd_end_rendering, PFN_vkCmdEndRendering,
                   "vkCmdEndRendering", "vkCmdEndRenderingKHR");
    GM_RES_DEV(cmd_set_viewport, PFN_vkCmdSetViewport, "vkCmdSetViewport");
    GM_RES_DEV(cmd_set_scissor, PFN_vkCmdSetScissor, "vkCmdSetScissor");
    GM_RES_DEV_ALT(cmd_set_viewport_with_count, PFN_vkCmdSetViewportWithCount,
                   "vkCmdSetViewportWithCount", "vkCmdSetViewportWithCountEXT");
    GM_RES_DEV_ALT(cmd_set_scissor_with_count, PFN_vkCmdSetScissorWithCount,
                   "vkCmdSetScissorWithCount", "vkCmdSetScissorWithCountEXT");
    GM_RES_DEV_ALT(cmd_set_cull_mode, PFN_vkCmdSetCullMode,
                   "vkCmdSetCullMode", "vkCmdSetCullModeEXT");
    GM_RES_DEV_ALT(cmd_set_front_face, PFN_vkCmdSetFrontFace,
                   "vkCmdSetFrontFace", "vkCmdSetFrontFaceEXT");
    GM_RES_DEV_ALT(cmd_set_rasterizer_discard_enable, PFN_vkCmdSetRasterizerDiscardEnable,
                   "vkCmdSetRasterizerDiscardEnable", "vkCmdSetRasterizerDiscardEnableEXT");
    GM_RES_DEV_ALT(cmd_set_depth_bias_enable, PFN_vkCmdSetDepthBiasEnable,
                   "vkCmdSetDepthBiasEnable", "vkCmdSetDepthBiasEnableEXT");
    GM_RES_DEV(cmd_set_depth_bias, PFN_vkCmdSetDepthBias, "vkCmdSetDepthBias");
    GM_RES_DEV(cmd_set_stencil_compare_mask, PFN_vkCmdSetStencilCompareMask,
               "vkCmdSetStencilCompareMask");
    GM_RES_DEV(cmd_set_stencil_write_mask, PFN_vkCmdSetStencilWriteMask,
               "vkCmdSetStencilWriteMask");
    GM_RES_DEV(cmd_set_stencil_reference, PFN_vkCmdSetStencilReference,
               "vkCmdSetStencilReference");
    GM_RES_DEV(cmd_set_blend_constants, PFN_vkCmdSetBlendConstants, "vkCmdSetBlendConstants");
    GM_RES_DEV(cmd_bind_vertex_buffers, PFN_vkCmdBindVertexBuffers, "vkCmdBindVertexBuffers");
    GM_RES_DEV(cmd_bind_index_buffer, PFN_vkCmdBindIndexBuffer, "vkCmdBindIndexBuffer");
    GM_RES_DEV(cmd_draw, PFN_vkCmdDraw, "vkCmdDraw");
    GM_RES_DEV(cmd_draw_indexed, PFN_vkCmdDrawIndexed, "vkCmdDrawIndexed");
    GM_RES_DEV(cmd_draw_indirect, PFN_vkCmdDrawIndirect, "vkCmdDrawIndirect");
    GM_RES_DEV(cmd_draw_indexed_indirect, PFN_vkCmdDrawIndexedIndirect,
               "vkCmdDrawIndexedIndirect");
    GM_RES_DEV(cmd_dispatch, PFN_vkCmdDispatch, "vkCmdDispatch");
    GM_RES_DEV(cmd_dispatch_indirect, PFN_vkCmdDispatchIndirect, "vkCmdDispatchIndirect");
    GM_RES_DEV(cmd_reset_query_pool, PFN_vkCmdResetQueryPool, "vkCmdResetQueryPool");
    GM_RES_DEV(cmd_begin_query, PFN_vkCmdBeginQuery, "vkCmdBeginQuery");
    GM_RES_DEV(cmd_end_query, PFN_vkCmdEndQuery, "vkCmdEndQuery");
    GM_RES_DEV(cmd_copy_query_pool_results, PFN_vkCmdCopyQueryPoolResults,
               "vkCmdCopyQueryPoolResults");
    GM_RES_DEV(cmd_write_timestamp, PFN_vkCmdWriteTimestamp, "vkCmdWriteTimestamp");
    GM_RES_DEV_ALT(cmd_write_timestamp2, PFN_vkCmdWriteTimestamp2,
                   "vkCmdWriteTimestamp2", "vkCmdWriteTimestamp2KHR");
    GM_RES_DEV(get_mem_host_ptr_props, PFN_vkGetMemoryHostPointerPropertiesEXT,
               "vkGetMemoryHostPointerPropertiesEXT");
    GM_RES_DEV_ALT(copy_memory_to_image, PFN_vkCopyMemoryToImageEXT,
                   "vkCopyMemoryToImageEXT", "vkCopyMemoryToImage");
    GM_RES_DEV_ALT(copy_image_to_memory, PFN_vkCopyImageToMemoryEXT,
                   "vkCopyImageToMemoryEXT", "vkCopyImageToMemory");
    GM_RES_DEV_ALT(transition_image_layout, PFN_vkTransitionImageLayoutEXT,
                   "vkTransitionImageLayoutEXT", "vkTransitionImageLayout");
    /* VK_KHR_dynamic_rendering_local_read */
    GM_RES_DEV_ALT(cmd_set_rendering_attachment_locations,
                   PFN_vkCmdSetRenderingAttachmentLocationsKHR,
                   "vkCmdSetRenderingAttachmentLocationsKHR",
                   "vkCmdSetRenderingAttachmentLocations");
    GM_RES_DEV_ALT(cmd_set_rendering_input_attachment_indices,
                   PFN_vkCmdSetRenderingInputAttachmentIndicesKHR,
                   "vkCmdSetRenderingInputAttachmentIndicesKHR",
                   "vkCmdSetRenderingInputAttachmentIndices");
    /* VK_EXT_shader_object */
    GM_RES_DEV(create_shaders, PFN_vkCreateShadersEXT, "vkCreateShadersEXT");
    GM_RES_DEV(destroy_shader, PFN_vkDestroyShaderEXT, "vkDestroyShaderEXT");
    GM_RES_DEV(get_shader_binary_data, PFN_vkGetShaderBinaryDataEXT, "vkGetShaderBinaryDataEXT");
    GM_RES_DEV(cmd_bind_shaders, PFN_vkCmdBindShadersEXT, "vkCmdBindShadersEXT");
    GM_RES_DEV(cmd_set_vertex_input, PFN_vkCmdSetVertexInputEXT, "vkCmdSetVertexInputEXT");
    /* VK_EXT_extended_dynamic_state3 */
    GM_RES_DEV(cmd_set_polygon_mode, PFN_vkCmdSetPolygonModeEXT, "vkCmdSetPolygonModeEXT");
    GM_RES_DEV(cmd_set_depth_clamp_enable, PFN_vkCmdSetDepthClampEnableEXT,
               "vkCmdSetDepthClampEnableEXT");
    GM_RES_DEV(cmd_set_depth_clip_enable, PFN_vkCmdSetDepthClipEnableEXT,
               "vkCmdSetDepthClipEnableEXT");
    GM_RES_DEV(cmd_set_color_blend_enable, PFN_vkCmdSetColorBlendEnableEXT,
               "vkCmdSetColorBlendEnableEXT");
    GM_RES_DEV(cmd_set_color_blend_equation, PFN_vkCmdSetColorBlendEquationEXT,
               "vkCmdSetColorBlendEquationEXT");
    GM_RES_DEV(cmd_set_color_write_mask, PFN_vkCmdSetColorWriteMaskEXT,
               "vkCmdSetColorWriteMaskEXT");
    GM_RES_DEV(cmd_set_rasterization_samples, PFN_vkCmdSetRasterizationSamplesEXT,
               "vkCmdSetRasterizationSamplesEXT");
    GM_RES_DEV(cmd_set_sample_mask, PFN_vkCmdSetSampleMaskEXT, "vkCmdSetSampleMaskEXT");
    GM_RES_DEV(cmd_set_alpha_to_coverage_enable, PFN_vkCmdSetAlphaToCoverageEnableEXT,
               "vkCmdSetAlphaToCoverageEnableEXT");
    GM_RES_DEV(cmd_set_alpha_to_one_enable, PFN_vkCmdSetAlphaToOneEnableEXT,
               "vkCmdSetAlphaToOneEnableEXT");
    GM_RES_DEV(cmd_set_logic_op_enable, PFN_vkCmdSetLogicOpEnableEXT,
               "vkCmdSetLogicOpEnableEXT");
    GM_RES_DEV(cmd_set_provoking_vertex_mode, PFN_vkCmdSetProvokingVertexModeEXT,
               "vkCmdSetProvokingVertexModeEXT");
    /* VK_EXT_extended_dynamic_state2 */
    GM_RES_DEV_ALT(cmd_set_logic_op, PFN_vkCmdSetLogicOpEXT,
                   "vkCmdSetLogicOpEXT", "vkCmdSetLogicOp");
    /* VK_EXT_descriptor_buffer */
    GM_RES_DEV(get_descriptor_set_layout_size, PFN_vkGetDescriptorSetLayoutSizeEXT,
               "vkGetDescriptorSetLayoutSizeEXT");
    GM_RES_DEV(get_descriptor_set_layout_binding_offset,
               PFN_vkGetDescriptorSetLayoutBindingOffsetEXT,
               "vkGetDescriptorSetLayoutBindingOffsetEXT");
    GM_RES_DEV(get_descriptor, PFN_vkGetDescriptorEXT, "vkGetDescriptorEXT");
    GM_RES_DEV(cmd_bind_descriptor_buffers, PFN_vkCmdBindDescriptorBuffersEXT,
               "vkCmdBindDescriptorBuffersEXT");
    GM_RES_DEV(cmd_set_descriptor_buffer_offsets, PFN_vkCmdSetDescriptorBufferOffsetsEXT,
               "vkCmdSetDescriptorBufferOffsetsEXT");
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    /* VK_KHR_pipeline_binary */
    GM_RES_DEV(create_pipeline_binaries, PFN_vkCreatePipelineBinariesKHR,
               "vkCreatePipelineBinariesKHR");
    GM_RES_DEV(destroy_pipeline_binary, PFN_vkDestroyPipelineBinaryKHR,
               "vkDestroyPipelineBinaryKHR");
    GM_RES_DEV(get_pipeline_binary_data, PFN_vkGetPipelineBinaryDataKHR,
               "vkGetPipelineBinaryDataKHR");
    GM_RES_DEV(release_captured_pipeline_data, PFN_vkReleaseCapturedPipelineDataKHR,
               "vkReleaseCapturedPipelineDataKHR");
#endif

#undef GM_RES_DEV
#undef GM_RES_DEV_ALT
}

VkResult gm_vk_device_open(gm_vk_device_t *d,
                           const gm_vk_dispatch_t *vk_in,
                           const gm_platform_ops_t *plat_in,
                           bool is_ws) {
    if (!d || !vk_in) return VK_ERROR_INITIALIZATION_FAILED;
    memset(d, 0, sizeof(*d));
    d->vk = *vk_in;
    d->plat = plat_in ? *plat_in : gm_platform_posix_default();
    d->is_ws = is_ws;
    d->cache_max_bytes = is_ws ? GM_PIPECACHE_CAP_WS : GM_PIPECACHE_CAP_APP;
    atomic_init(&d->submit_fault, (int)VK_SUCCESS);
    atomic_init(&d->recovery_lock, 0u);
    memset(&d->recovery_budget, 0, sizeof(d->recovery_budget));
    atomic_init(&d->quarantine_gen, 0u);
    atomic_init(&d->recovery_probe_busy, 0u);
    atomic_init(&d->save_pending, 0);
    atomic_init(&d->compiles_since_save, 0u);
    atomic_init(&d->last_save_ns, 0ull);
    atomic_init(&d->hic_host_write_gen, 0ull);
    atomic_init(&d->hic_host_synced_gen[0], 0ull);
    atomic_init(&d->hic_host_synced_gen[1], 0ull);
    gm_mutex_init(&d->init_mu, GM_LOCK_RANK_DEV_INIT, "dev_init_mu");
    gm_mutex_init(&d->queue_mu, GM_LOCK_RANK_QUEUE, "queue_mu");
    gm_mutex_init(&d->compute_q_mu, GM_LOCK_RANK_QUEUE, "compute_q_mu");
    gm_mutex_init(&d->transfer_q_mu, GM_LOCK_RANK_QUEUE, "transfer_q_mu");

    /* Configure Darwin RADV disk cache before opening instance, restoring any
     * Garnet-written MESA_SHADER_CACHE_* vars on every exit path. */
    gm_mesa_cache_env_guard_t env_guard;
    gm_mesa_cache_env_init(&env_guard);
    const bool no_disk = gm_vk_env_eq(&d->plat, "GARNET_NO_DISK_CACHE", "1") ||
                         gm_vk_env_eq(&d->plat, "GARNET_NOPCACHE", "1");
    d->disk_cache_enabled = !no_disk;
    if (no_disk) {
        (void)gm_mesa_cache_env_set(&env_guard, &d->plat, "MESA_SHADER_CACHE_DISABLE", "true", 1);
    } else if (d->plat.user_cache_dir_fn) {
        char udir[384];
        if (d->plat.user_cache_dir_fn(d->plat.ctx, udir, sizeof(udir)) == 0 && udir[0]) {
            char radv_dir[512];
            snprintf(radv_dir, sizeof(radv_dir), "%s/org.garnet.radv-cache", udir);
            (void)gm_mesa_cache_env_set(&env_guard, &d->plat, "MESA_SHADER_CACHE_DIR", radv_dir, 0);
            snprintf(d->cache_path, sizeof(d->cache_path), "%s/garnet-pipecache.%s.bin",
                     udir, is_ws ? "WindowServer" : "app");
        }
    }
    const bool seed_denied = (d->plat.sandbox_check_fn != NULL) &&
        (d->plat.sandbox_check_fn(d->plat.ctx, "file-read-data",
                                  "/private/var/tmp/garnet-pipecache.bin") != 0);
    if (!seed_denied) {
        snprintf(d->seed_path, sizeof(d->seed_path), "/private/var/tmp/garnet-pipecache.bin");
    } else {
        d->seed_path[0] = '\0';
    }

    if (!is_ws && d->vk.radv_set_service_class)
        d->vk.radv_set_service_class("GarnetAccelerator");

    /* Compute Vulkan 1.4 request mask (WindowServer strictly 0 per M4EX06). */
    d->vulkan14_paths = gm_gate_vulkan14_requests(
        is_ws,
        gm_vk_env_str(&d->plat, "GARNET_METALFX_BACKEND"),
        gm_vk_env_str(&d->plat, "GARNET_METALFX_FRAMEGEN"),
        gm_vk_env_str(&d->plat, "GARNET_METAL4"));

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "GarnetMetal",
        .apiVersion = d->vulkan14_paths ? VK_API_VERSION_1_4 : VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    /* Stage 1 (pre-instance): only vkCreateInstance is required before creating VkInstance. */
    if (!d->vk.create_instance && d->vk.get_instance_proc_addr) {
        d->vk.create_instance = (PFN_vkCreateInstance)d->vk.get_instance_proc_addr(
            VK_NULL_HANDLE, "vkCreateInstance");
    }
    if (!d->vk.create_instance) {
        gm_mesa_cache_env_restore(&env_guard, &d->plat);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkResult r = d->vk.create_instance(&ici, NULL, &d->inst);
    if (r != VK_SUCCESS) {
        gm_mesa_cache_env_restore(&env_guard, &d->plat);
        return r;
    }

    /* Stage 2 (post-vkCreateInstance): resolve instance/physical-device procs via GIPA(inst). */
    gm_vk_resolve_instance_procs(&d->vk, d->inst);
    if (!d->vk.enumerate_physical_devices || !d->vk.create_device) {
        if (d->vk.destroy_instance) d->vk.destroy_instance(d->inst, NULL);
        d->inst = VK_NULL_HANDLE;
        gm_mesa_cache_env_restore(&env_guard, &d->plat);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    uint32_t pd_cnt = 1u;
    r = d->vk.enumerate_physical_devices(d->inst, &pd_cnt, &d->pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || pd_cnt == 0u || d->pd == VK_NULL_HANDLE) {
        if (d->vk.destroy_instance) d->vk.destroy_instance(d->inst, NULL);
        d->inst = VK_NULL_HANDLE;
        gm_mesa_cache_env_restore(&env_guard, &d->plat);
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    if (d->vk.get_pd_properties) d->vk.get_pd_properties(d->pd, &d->props);
    if (d->vk.get_pd_memory_properties) d->vk.get_pd_memory_properties(d->pd, &d->mem_props);
    d->vk_api_version = d->props.apiVersion ? d->props.apiVersion : app.apiVersion;

    /* Derive Dual-BAR policy before extension selection so Full-BAR-only paths
     * (such as VK_EXT_host_image_copy) fail closed cleanly on Small-BAR hosts. */
    {
        uint64_t bar0_bytes = 0ull, vram_bytes = 0ull;
        if (d->plat.query_bar0_bytes_fn) {
            (void)d->plat.query_bar0_bytes_fn(d->plat.ctx, &bar0_bytes, &vram_bytes);
        }
        if (vram_bytes == 0ull) {
            for (uint32_t i = 0u; i < d->mem_props.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
                if (d->mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                    vram_bytes += d->mem_props.memoryHeaps[i].size;
                }
            }
        }
        /* Sandboxed processes (e.g. com.apple.WebKit.GPU on macOS 26) deny IORegistry
         * iokit-get-properties reads. Fall back to RADV's DEVICE_LOCAL|HOST_VISIBLE heap
         * size (derived Seatbelt-free from RDNA4N_SEL_QUERYINFO vram_vis_total). */
        if (bar0_bytes == 0ull) {
            bar0_bytes = gm_vk_host_visible_vram_bytes(d);
        }
        const char *sv_env = gm_vk_env_str(&d->plat, "GARNET_SHARED_VRAM");
        bool sv_on = false;
        bool sv_off = false;
        if (sv_env && sv_env[0] != '\0') {
            if (strcmp(sv_env, "1") == 0) {
                sv_on = true;
            } else if (strcmp(sv_env, "0") == 0) {
                sv_off = true;
            } else if (strcmp(sv_env, "auto") != 0) {
                /* Fail closed on unrecognized non-empty GARNET_SHARED_VRAM values. */
                sv_off = true;
            }
        }
        d->bar = gm_vk_derive_bar_policy(bar0_bytes, vram_bytes, sv_on);
        if (sv_off) {
            d->bar.shared_vram_mode = GM_SHARED_VRAM_FORCE_OFF;
            d->bar.shared_vram_opt_in = false;
        } else if (is_ws) {
            /* WindowServer stays GTT-first (never opts into proactive BAR0 placement),
             * but on Full-BAR allows emergency BAR0 VRAM spill if kernel GTT is OOM. */
            d->bar.shared_vram_opt_in = false;
            if (d->bar.full_bar) {
                d->bar.shared_vram_mode = GM_SHARED_VRAM_GTT_PREFER_FALLBACK;
            }
        }
    }

    /* Query Vulkan 1.1/1.3 subgroup and Maintenance3 descriptor-set properties. */
    d->subgroup_size = 32u;
    d->min_subgroup_size = 32u;
    d->max_subgroup_size = 64u;
    if (d->vk.get_pd_properties2) {
        VkPhysicalDeviceMaintenance3Properties maint3_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES,
        };
        VkPhysicalDeviceVulkan13Properties vk13_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES,
            .pNext = &maint3_props,
        };
        VkPhysicalDeviceVulkan11Properties vk11_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES,
            .pNext = &vk13_props,
        };
        VkPhysicalDeviceProperties2 p2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &vk11_props,
        };
        d->vk.get_pd_properties2(d->pd, &p2);
        if (vk11_props.subgroupSize > 0u) d->subgroup_size = vk11_props.subgroupSize;
        if (vk13_props.minSubgroupSize > 0u) d->min_subgroup_size = vk13_props.minSubgroupSize;
        if (vk13_props.maxSubgroupSize > 0u) d->max_subgroup_size = vk13_props.maxSubgroupSize;
        if (d->min_subgroup_size > d->subgroup_size) d->min_subgroup_size = d->subgroup_size;
        if (d->max_subgroup_size < d->subgroup_size) d->max_subgroup_size = d->subgroup_size;
        d->subgroup_supported_ops = vk11_props.subgroupSupportedOperations;
        d->max_compute_workgroup_subgroups = vk13_props.maxComputeWorkgroupSubgroups;
        d->required_subgroup_size_stages = vk13_props.requiredSubgroupSizeStages;
        d->max_per_set_descriptors = maint3_props.maxPerSetDescriptors;
    }

    /* Discover graphics and optional dedicated async compute queues. */
    uint32_t qf_cnt = 0u;
    if (d->vk.get_pd_queue_family_properties)
        d->vk.get_pd_queue_family_properties(d->pd, &qf_cnt, NULL);
    VkQueueFamilyProperties qfs[16];
    if (qf_cnt > 16u) qf_cnt = 16u;
    if (qf_cnt > 0u && d->vk.get_pd_queue_family_properties)
        d->vk.get_pd_queue_family_properties(d->pd, &qf_cnt, qfs);

    uint32_t gfx_qfi = UINT32_MAX, comp_qfi = UINT32_MAX, xfer_qfi = UINT32_MAX;
    for (uint32_t i = 0u; i < qf_cnt; ++i) {
        VkQueueFlags fl = qfs[i].queueFlags;
        if (gfx_qfi == UINT32_MAX && (fl & VK_QUEUE_GRAPHICS_BIT))
            gfx_qfi = i;
        else if (comp_qfi == UINT32_MAX &&
                 (fl & VK_QUEUE_COMPUTE_BIT) &&
                 !(fl & VK_QUEUE_GRAPHICS_BIT))
            comp_qfi = i;
        else if (xfer_qfi == UINT32_MAX &&
                 (fl & VK_QUEUE_TRANSFER_BIT) &&
                 !(fl & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
            xfer_qfi = i;
    }
    if (gfx_qfi == UINT32_MAX) gfx_qfi = 0u;
    d->gfx_qfi = gfx_qfi;
    d->gfx_timestamp_valid_bits = (gfx_qfi < qf_cnt) ? qfs[gfx_qfi].timestampValidBits : 0u;
    d->gfx_sparse_queue = (gfx_qfi < qf_cnt) && ((qfs[gfx_qfi].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0);
    d->async_compute_on = (!is_ws && comp_qfi != UINT32_MAX &&
                           !gm_vk_env_eq(&d->plat, "GARNET_NO_ASYNC_COMPUTE", "1") &&
                           access(GARNET_NO_ASYNC_COMPUTE_FILE, F_OK) != 0);
    d->compute_qfi = d->async_compute_on ? comp_qfi : gfx_qfi;
    /* Dedicated SDMA transfer queue is default-ON for non-WindowServer clients when RADV
     * exposes a transfer-only family (kernel RDNA4N_CAP_ASYNC_SDMA); kill-switches:
     * GARNET_ASYNC_SDMA=0 or GARNET_NO_ASYNC_SDMA=1. */
    d->async_transfer_on = (!is_ws && xfer_qfi != UINT32_MAX &&
                            !gm_vk_env_eq(&d->plat, "GARNET_ASYNC_SDMA", "0") &&
                            !gm_vk_env_eq(&d->plat, "GARNET_NO_ASYNC_SDMA", "1"));
    d->transfer_qfi = d->async_transfer_on ? xfer_qfi : gfx_qfi;

    /* Enumerate supported device extensions. */
    uint32_t ext_cnt = 0u;
    if (d->vk.enumerate_device_ext_properties)
        d->vk.enumerate_device_ext_properties(d->pd, NULL, &ext_cnt, NULL);
    VkExtensionProperties *avail = ext_cnt ? (VkExtensionProperties *)calloc(ext_cnt, sizeof(*avail)) : NULL;
    if (avail && d->vk.enumerate_device_ext_properties)
        d->vk.enumerate_device_ext_properties(d->pd, NULL, &ext_cnt, avail);

    const bool has_deferred_host_ops = avail && gm_vk_has_ext(avail, ext_cnt, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
    const bool has_pipeline_library  = avail && gm_vk_has_ext(avail, ext_cnt, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
    const bool has_atomic_int64_ext  = avail && gm_vk_has_ext(avail, ext_cnt, VK_KHR_SHADER_ATOMIC_INT64_EXTENSION_NAME);
    const char *roaa_ext_name = NULL;
    if (avail && gm_vk_has_ext(avail, ext_cnt, VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME))
        roaa_ext_name = VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME;
    else if (avail && gm_vk_has_ext(avail, ext_cnt, VK_ARM_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME))
        roaa_ext_name = VK_ARM_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME;

    /* Query extension physical-device properties for mesh, RT, DGC, sample locations, vertex divisor, coop matrix. */
    if (d->vk.get_pd_properties2 && avail) {
        VkPhysicalDeviceSampleLocationsPropertiesEXT sl_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT,
        };
        VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT vdiv_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT,
        };
        VkPhysicalDeviceCooperativeMatrixPropertiesKHR cm_props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_PROPERTIES_KHR,
        };
        d->mesh_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT;
        d->mesh_props.pNext = NULL;
        d->accel_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
        d->accel_props.pNext = NULL;
        d->rt_pipeline_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR;
        d->rt_pipeline_props.pNext = NULL;
        d->dgc_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_PROPERTIES_EXT;
        d->dgc_props.pNext = NULL;

        VkPhysicalDeviceProperties2 p2_ext = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        };
        void **p2_tail = &p2_ext.pNext;
        #define GM_CHAIN_PROP(EXT_NAME, VAR) do { \
            if (gm_vk_has_ext(avail, ext_cnt, (EXT_NAME))) { \
                *p2_tail = &(VAR); \
                p2_tail = &(VAR).pNext; \
            } \
        } while (0)
        GM_CHAIN_PROP(VK_EXT_MESH_SHADER_EXTENSION_NAME, d->mesh_props);
        GM_CHAIN_PROP(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, d->accel_props);
        GM_CHAIN_PROP(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, d->rt_pipeline_props);
        GM_CHAIN_PROP(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, d->dgc_props);
        GM_CHAIN_PROP(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME, sl_props);
        GM_CHAIN_PROP(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, vdiv_props);
        GM_CHAIN_PROP(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, cm_props);
        #undef GM_CHAIN_PROP

        if (p2_ext.pNext) {
            d->vk.get_pd_properties2(d->pd, &p2_ext);
            d->mesh_props.pNext = NULL;
            d->accel_props.pNext = NULL;
            d->rt_pipeline_props.pNext = NULL;
            d->dgc_props.pNext = NULL;
            d->sample_location_counts = sl_props.sampleLocationSampleCounts;
            d->max_vertex_divisor = vdiv_props.maxVertexAttribDivisor;
            d->coop_matrix_stages = cm_props.cooperativeMatrixSupportedStages;
        }
    }

    /* Query core + Vulkan 1.1/1.2/1.3 + supported extension & GFX12 modern graphics feature structs. */
    VkPhysicalDeviceVulkan13Features vk13_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
    };
    VkPhysicalDeviceVulkan12Features vk12_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &vk13_avail,
    };
    VkPhysicalDeviceVulkan11Features vk11_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &vk12_avail,
    };
    VkPhysicalDeviceFeatures2 f2_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &vk11_avail,
    };

    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR deriv_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR,
    };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
    };
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bary_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR,
    };
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
    };
    VkPhysicalDeviceHostImageCopyFeaturesEXT hic_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT,
    };
    VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR uil_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR,
    };
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR dr_lr_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderObjectFeaturesEXT so_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT,
    };
    VkPhysicalDeviceDescriptorBufferFeaturesEXT desc_buf_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
    };
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    VkPhysicalDevicePipelineBinaryFeaturesKHR pbin_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR,
    };
#endif
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
    };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
    };
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtp_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR,
    };
    VkPhysicalDeviceRayQueryFeaturesKHR rq_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
    };
    VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR rtp_fetch_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR,
    };
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR rt_maint1_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR,
    };
    VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT dgc_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT,
    };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
    };
    VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT cm_maint1_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderBfloat16FeaturesKHR bf16_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderFloat8FeaturesEXT fp8_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT rep_comp_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT,
    };
    VkPhysicalDeviceRobustness2FeaturesEXT rob2_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT af_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT af2_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT,
    };
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT,
    };
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT roaa_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT,
    };
    VkPhysicalDevicePipelineRobustnessFeaturesEXT pipe_rob_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT,
    };
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT vdiv_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderSplitBarrierFeaturesEXT split_bar_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SPLIT_BARRIER_FEATURES_EXT,
    };
    VkPhysicalDeviceMaintenance5FeaturesKHR maint5_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR,
    };
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT,
    };
    VkPhysicalDeviceProvokingVertexFeaturesEXT pv_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT,
    };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT,
    };
    struct {
        VkStructureType sType;
        void *pNext;
        VkBool32 multiLevelAccelerationStructure;
    } mlas_avail = {
        .sType = (VkStructureType)1000648000u,
    };
    VkPhysicalDeviceMaintenance8FeaturesKHR maint8_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_8_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR max_reconv_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR sg_ucf_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderFmaFeaturesKHR fma_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FMA_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR sg_rot_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR,
    };
    VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wg_layout_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderQuadControlFeaturesKHR quad_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR,
    };
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT att_fb_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT,
    };
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT bc_swizzle_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT,
    };
    VkPhysicalDeviceDepthClampControlFeaturesEXT depth_clamp_ctrl_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLAMP_CONTROL_FEATURES_EXT,
    };
    VkPhysicalDeviceDepthClipEnableFeaturesEXT depth_clip_en_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT img_i64_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT,
    };

    void **avail_tail = &vk13_avail.pNext;
    #define GM_CHAIN_AVAIL(EXT_NAME, VAR) do { \
        if (avail && gm_vk_has_ext(avail, ext_cnt, (EXT_NAME))) { \
            *avail_tail = &(VAR); \
            avail_tail = &(VAR).pNext; \
        } \
    } while (0)
    GM_CHAIN_AVAIL(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME, deriv_avail);
    GM_CHAIN_AVAIL(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME, eds3_avail);
    GM_CHAIN_AVAIL(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME, bary_avail);
    GM_CHAIN_AVAIL(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, gpl_avail);
    GM_CHAIN_AVAIL(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME, hic_avail);
    GM_CHAIN_AVAIL(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME, uil_avail);
    GM_CHAIN_AVAIL(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME, dr_lr_avail);
    GM_CHAIN_AVAIL(VK_EXT_SHADER_OBJECT_EXTENSION_NAME, so_avail);
    GM_CHAIN_AVAIL(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, desc_buf_avail);
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    GM_CHAIN_AVAIL(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME, pbin_avail);
#endif
    GM_CHAIN_AVAIL(VK_EXT_MESH_SHADER_EXTENSION_NAME, mesh_avail);
    GM_CHAIN_AVAIL(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, as_avail);
    GM_CHAIN_AVAIL(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, rtp_avail);
    GM_CHAIN_AVAIL(VK_KHR_RAY_QUERY_EXTENSION_NAME, rq_avail);
    GM_CHAIN_AVAIL(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME, rtp_fetch_avail);
    GM_CHAIN_AVAIL(VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME, rt_maint1_avail);
    GM_CHAIN_AVAIL(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, dgc_avail);
    GM_CHAIN_AVAIL(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, cm_avail);
    if (avail && gm_vk_has_ext(avail, ext_cnt, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) &&
        gm_vk_has_ext(avail, ext_cnt, VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME)) {
        *avail_tail = &cm_maint1_avail;
        avail_tail = &cm_maint1_avail.pNext;
    }
    GM_CHAIN_AVAIL(VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME, bf16_avail);
    GM_CHAIN_AVAIL(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME, fp8_avail);
    GM_CHAIN_AVAIL(VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME, rep_comp_avail);
    GM_CHAIN_AVAIL(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, rob2_avail);
    GM_CHAIN_AVAIL(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME, af_avail);
    GM_CHAIN_AVAIL(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME, af2_avail);
    GM_CHAIN_AVAIL(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME, interlock_avail);
    if (roaa_ext_name) {
        *avail_tail = &roaa_avail;
        avail_tail = &roaa_avail.pNext;
    }
    GM_CHAIN_AVAIL(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME, pipe_rob_avail);
    GM_CHAIN_AVAIL(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, vdiv_avail);
    GM_CHAIN_AVAIL(VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME, split_bar_avail);
    GM_CHAIN_AVAIL(VK_KHR_MAINTENANCE_5_EXTENSION_NAME, maint5_avail);
    GM_CHAIN_AVAIL(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME, eds2_avail);
    GM_CHAIN_AVAIL(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, pv_avail);
    GM_CHAIN_AVAIL(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, cbc_avail);
    GM_CHAIN_AVAIL("VK_AMDX_multi_level_acceleration_structure", mlas_avail);
    GM_CHAIN_AVAIL(VK_KHR_MAINTENANCE_8_EXTENSION_NAME, maint8_avail);
    GM_CHAIN_AVAIL(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME, max_reconv_avail);
    GM_CHAIN_AVAIL(VK_KHR_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_EXTENSION_NAME, sg_ucf_avail);
    GM_CHAIN_AVAIL(VK_KHR_SHADER_FMA_EXTENSION_NAME, fma_avail);
    GM_CHAIN_AVAIL(VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME, sg_rot_avail);
    GM_CHAIN_AVAIL(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME, wg_layout_avail);
    GM_CHAIN_AVAIL(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME, quad_avail);
    GM_CHAIN_AVAIL(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME, att_fb_avail);
    GM_CHAIN_AVAIL(VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME, bc_swizzle_avail);
    GM_CHAIN_AVAIL(VK_EXT_DEPTH_CLAMP_CONTROL_EXTENSION_NAME, depth_clamp_ctrl_avail);
    GM_CHAIN_AVAIL(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, depth_clip_en_avail);
    GM_CHAIN_AVAIL(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME, img_i64_avail);
    #undef GM_CHAIN_AVAIL

    if (d->vk.get_pd_features2) d->vk.get_pd_features2(d->pd, &f2_avail);
    else if (d->vk.get_pd_features) d->vk.get_pd_features(d->pd, &f2_avail.features);

    const bool gpl_killed = gm_vk_env_eq(&d->plat, "GARNET_GPL", "0") ||
                            (access("/private/tmp/garnet-nogpl", F_OK) == 0);
    const bool dr_killed  = gm_vk_env_eq(&d->plat, "GARNET_DYNAMIC_RENDERING", "0");
    const bool dr_want    = !is_ws && !dr_killed;
    const bool uil_killed = gm_vk_env_eq(&d->plat, "GARNET_UNIFIED_LAYOUT", "0") ||
                            gm_vk_env_eq(&d->plat, "GARNET_NO_UNIFIED_LAYOUT", "1");
    const bool uil_want   = !is_ws && !uil_killed;
    /* Non-WindowServer clients enable dynamic rendering, unified image layouts, HIC (on Full-BAR),
     * descriptor buffers, shader objects, and full EDS3 by default; WindowServer
     * stays isolated on legacy paths, and explicit =0 / GARNET_NO_* kill-switches
     * remain available. */
    const bool hic_killed = gm_vk_env_eq(&d->plat, "GARNET_HIC", "0") ||
                            gm_vk_env_eq(&d->plat, "GARNET_NO_HIC", "1");
    const bool so_killed  = gm_vk_env_eq(&d->plat, "GARNET_SHADER_OBJECT", "0");
    const bool db_killed  = gm_vk_env_eq(&d->plat, "GARNET_DESC_BUFFER", "0");
    const bool hic_want   = !is_ws && d->bar.full_bar && !hic_killed;
    const bool so_want    = !is_ws && !so_killed;
    const bool db_want    = !is_ws && !db_killed;
    const bool eds3_full_hw_ok = (eds3_avail.extendedDynamicState3PolygonMode != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3DepthClampEnable != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3ColorBlendEnable != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3ColorBlendEquation != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3ColorWriteMask != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3RasterizationSamples != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3SampleMask != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3AlphaToCoverageEnable != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3AlphaToOneEnable != VK_FALSE) &&
                                 (eds3_avail.extendedDynamicState3LogicOpEnable != VK_FALSE);
    const char *en_exts[128];
    uint32_t n_exts = 0u;
    bool ext_gpl = false, ext_hic = false, ext_uil = false, ext_dr_lr = false;
    bool ext_so = false, ext_desc_buf = false, ext_pbin = false, ext_mesh = false;
    bool ext_as = false, ext_rtp = false, ext_rq = false, ext_rtp_fetch = false, ext_rt_maint1 = false;
    bool ext_dgc = false, ext_cm = false, ext_cm_maint1 = false, ext_bf16 = false, ext_fp8 = false;
    bool ext_rep_comp = false;
    bool ext_deriv = false, ext_eds3 = false, ext_bary = false, ext_rob2 = false;
    bool ext_af = false, ext_af2 = false, ext_interlock = false, ext_roaa = false;
    bool ext_sample_loc = false, ext_pipe_rob = false, ext_vdiv = false, ext_drm_mod = false;
    bool ext_split_bar = false, ext_mem_budget = false, ext_maint5 = false, ext_mlas = false;
    bool ext_def_host = false, ext_pipe_lib = false;
    bool ext_eds2 = false, ext_pv = false, ext_cbc = false;
    bool ext_maint8 = false, ext_max_reconv = false, ext_sg_ucf = false, ext_fma = false;
    bool ext_sg_rot = false, ext_wg_layout = false, ext_quad = false, ext_att_fb = false;
    bool ext_stencil_exp = false, ext_bc_swizzle = false, ext_depth_clamp_ctrl = false;
    bool ext_depth_clip_en = false, ext_img_i64 = false;

    #define GM_TRY_EXT(NAME, FLAG, COND) do { \
        if ((COND) && avail && gm_vk_has_ext(avail, ext_cnt, (NAME)) && \
            gm_vk_add_ext_unique(en_exts, &n_exts, 128u, (NAME))) { \
            (FLAG) = true; \
        } \
    } while (0)

    GM_TRY_EXT(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, d->feats.push_descriptor, true);
    GM_TRY_EXT(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, d->feats.external_memory_host, true);
    GM_TRY_EXT(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, d->feats.calibrated_timestamps, true);
    GM_TRY_EXT(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME, ext_sample_loc, true);
    GM_TRY_EXT(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, ext_drm_mod, true);
    GM_TRY_EXT(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME, ext_mem_budget, true);
    if (!gpl_killed && has_pipeline_library && gpl_avail.graphicsPipelineLibrary != VK_FALSE &&
        avail && gm_vk_has_ext(avail, ext_cnt, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        if (gm_vk_add_ext_unique(en_exts, &n_exts, 128u, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
            gm_vk_add_ext_unique(en_exts, &n_exts, 128u, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
            ext_pipe_lib = true;
            ext_gpl = true;
        }
    }
    GM_TRY_EXT(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME, ext_hic,
               hic_want && hic_avail.hostImageCopy != VK_FALSE);
    GM_TRY_EXT(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME, ext_uil,
               uil_want &&
               uil_avail.unifiedImageLayouts != VK_FALSE);
    GM_TRY_EXT(VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME, ext_dr_lr,
               dr_want && vk13_avail.dynamicRendering != VK_FALSE &&
               dr_lr_avail.dynamicRenderingLocalRead != VK_FALSE);
    GM_TRY_EXT(VK_EXT_SHADER_OBJECT_EXTENSION_NAME, ext_so,
               so_want && so_avail.shaderObject != VK_FALSE);
    GM_TRY_EXT(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME, ext_desc_buf,
               db_want && desc_buf_avail.descriptorBuffer != VK_FALSE &&
               vk12_avail.bufferDeviceAddress != VK_FALSE);
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    GM_TRY_EXT(VK_KHR_PIPELINE_BINARY_EXTENSION_NAME, ext_pbin,
               pbin_avail.pipelineBinaries != VK_FALSE);
#else
    (void)ext_pbin;
#endif
    GM_TRY_EXT(VK_EXT_MESH_SHADER_EXTENSION_NAME, ext_mesh,
               !is_ws && (mesh_avail.meshShader != VK_FALSE || mesh_avail.taskShader != VK_FALSE));
    if (!is_ws && has_deferred_host_ops && vk12_avail.bufferDeviceAddress != VK_FALSE &&
        as_avail.accelerationStructure != VK_FALSE &&
        avail && gm_vk_has_ext(avail, ext_cnt, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
        if (gm_vk_add_ext_unique(en_exts, &n_exts, 128u, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) &&
            gm_vk_add_ext_unique(en_exts, &n_exts, 128u, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME)) {
            ext_def_host = true;
            ext_as = true;
        }
    }
    if (!is_ws && ext_as && has_pipeline_library && rtp_avail.rayTracingPipeline != VK_FALSE &&
        avail && gm_vk_has_ext(avail, ext_cnt, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
        if (gm_vk_add_ext_unique(en_exts, &n_exts, 128u, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
            gm_vk_add_ext_unique(en_exts, &n_exts, 128u, VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
            ext_pipe_lib = true;
            ext_rtp = true;
        }
    }
    GM_TRY_EXT(VK_KHR_RAY_QUERY_EXTENSION_NAME, ext_rq,
               !is_ws && ext_as && rq_avail.rayQuery != VK_FALSE);
    GM_TRY_EXT(VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME, ext_rtp_fetch,
               !is_ws && ext_rq && rtp_fetch_avail.rayTracingPositionFetch != VK_FALSE);
    GM_TRY_EXT(VK_KHR_RAY_TRACING_MAINTENANCE_1_EXTENSION_NAME, ext_rt_maint1,
               !is_ws && ext_as && (ext_rq || ext_rtp) &&
               rt_maint1_avail.rayTracingMaintenance1 != VK_FALSE);
    GM_TRY_EXT("VK_AMDX_multi_level_acceleration_structure", ext_mlas,
               !is_ws && ext_rq && mlas_avail.multiLevelAccelerationStructure != VK_FALSE);
    GM_TRY_EXT(VK_KHR_MAINTENANCE_5_EXTENSION_NAME, ext_maint5,
               maint5_avail.maintenance5 != VK_FALSE);
    GM_TRY_EXT(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, ext_dgc,
               !is_ws && !gm_vk_env_eq(&d->plat, "GARNET_NO_DGC", "1") &&
               vk12_avail.bufferDeviceAddress != VK_FALSE &&
               (ext_maint5 || d->vk_api_version >= VK_API_VERSION_1_4) &&
               dgc_avail.deviceGeneratedCommands != VK_FALSE);
    GM_TRY_EXT(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, ext_cm,
               !is_ws && cm_avail.cooperativeMatrix != VK_FALSE);
    const bool has_cm_maint1_feat =
        cm_maint1_avail.cooperativeMatrixProperties2 != VK_FALSE ||
        cm_maint1_avail.cooperativeMatrixReductions != VK_FALSE ||
        cm_maint1_avail.cooperativeMatrixConversions != VK_FALSE ||
        cm_maint1_avail.cooperativeMatrixPerElementOperations != VK_FALSE ||
        cm_maint1_avail.cooperativeMatrixGetCoordinate != VK_FALSE;
    GM_TRY_EXT(VK_EXT_COOPERATIVE_MATRIX_MAINTENANCE_1_EXTENSION_NAME, ext_cm_maint1,
               !is_ws && ext_cm && has_cm_maint1_feat);
    GM_TRY_EXT(VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME, ext_bf16,
               !is_ws && (bf16_avail.shaderBFloat16Type != VK_FALSE ||
                          bf16_avail.shaderBFloat16DotProduct != VK_FALSE ||
                          bf16_avail.shaderBFloat16CooperativeMatrix != VK_FALSE));
    GM_TRY_EXT(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME, ext_fp8,
               !is_ws && (fp8_avail.shaderFloat8 != VK_FALSE ||
                          fp8_avail.shaderFloat8CooperativeMatrix != VK_FALSE));
    GM_TRY_EXT(VK_EXT_SHADER_REPLICATED_COMPOSITES_EXTENSION_NAME, ext_rep_comp,
               !is_ws && rep_comp_avail.shaderReplicatedComposites != VK_FALSE);
    GM_TRY_EXT(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME, ext_deriv,
               deriv_avail.computeDerivativeGroupLinear != VK_FALSE ||
               deriv_avail.computeDerivativeGroupQuads != VK_FALSE);
    GM_TRY_EXT(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME, ext_eds3,
               eds3_avail.extendedDynamicState3PolygonMode != VK_FALSE ||
               eds3_avail.extendedDynamicState3DepthClampEnable != VK_FALSE ||
               (depth_clip_en_avail.depthClipEnable != VK_FALSE &&
                eds3_avail.extendedDynamicState3DepthClipEnable != VK_FALSE) ||
               eds3_avail.extendedDynamicState3LogicOpEnable != VK_FALSE ||
               eds3_avail.extendedDynamicState3SampleMask != VK_FALSE ||
               eds3_avail.extendedDynamicState3ProvokingVertexMode != VK_FALSE ||
               (so_want && eds3_full_hw_ok));
    GM_TRY_EXT(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME, ext_bary,
               bary_avail.fragmentShaderBarycentric != VK_FALSE);
    GM_TRY_EXT(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, ext_rob2,
               rob2_avail.nullDescriptor != VK_FALSE ||
               (f2_avail.features.robustBufferAccess != VK_FALSE && rob2_avail.robustBufferAccess2 != VK_FALSE) ||
               rob2_avail.robustImageAccess2 != VK_FALSE);
    GM_TRY_EXT(VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME, ext_af,
               af_avail.shaderBufferFloat32Atomics != VK_FALSE ||
               af_avail.shaderBufferFloat32AtomicAdd != VK_FALSE ||
               af_avail.shaderSharedFloat32Atomics != VK_FALSE ||
               af_avail.shaderSharedFloat32AtomicAdd != VK_FALSE ||
               af_avail.shaderImageFloat32Atomics != VK_FALSE ||
               af_avail.shaderImageFloat32AtomicAdd != VK_FALSE);
    GM_TRY_EXT(VK_EXT_SHADER_ATOMIC_FLOAT_2_EXTENSION_NAME, ext_af2,
               ext_af && (af2_avail.shaderBufferFloat32AtomicMinMax != VK_FALSE ||
                          af2_avail.shaderSharedFloat32AtomicMinMax != VK_FALSE ||
                          af2_avail.shaderImageFloat32AtomicMinMax != VK_FALSE ||
                          af2_avail.shaderBufferFloat16Atomics != VK_FALSE ||
                          af2_avail.shaderBufferFloat16AtomicAdd != VK_FALSE ||
                          af2_avail.shaderBufferFloat16AtomicMinMax != VK_FALSE ||
                          af2_avail.shaderSharedFloat16Atomics != VK_FALSE ||
                          af2_avail.shaderSharedFloat16AtomicAdd != VK_FALSE ||
                          af2_avail.shaderSharedFloat16AtomicMinMax != VK_FALSE));
    GM_TRY_EXT(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME, ext_interlock,
               interlock_avail.fragmentShaderPixelInterlock != VK_FALSE);
    if (roaa_ext_name && roaa_avail.rasterizationOrderColorAttachmentAccess != VK_FALSE &&
        gm_vk_add_ext_unique(en_exts, &n_exts, 128u, roaa_ext_name)) {
        ext_roaa = true;
    }
    GM_TRY_EXT(VK_EXT_PIPELINE_ROBUSTNESS_EXTENSION_NAME, ext_pipe_rob,
               pipe_rob_avail.pipelineRobustness != VK_FALSE);
    GM_TRY_EXT(VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME, ext_vdiv,
               vdiv_avail.vertexAttributeInstanceRateDivisor != VK_FALSE);
    GM_TRY_EXT(VK_EXT_SHADER_SPLIT_BARRIER_EXTENSION_NAME, ext_split_bar,
               split_bar_avail.shaderSplitBarrier != VK_FALSE);
    GM_TRY_EXT(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME, ext_eds2,
               eds2_avail.extendedDynamicState2 != VK_FALSE ||
               eds2_avail.extendedDynamicState2LogicOp != VK_FALSE);
    GM_TRY_EXT(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, ext_pv,
               pv_avail.provokingVertexLast != VK_FALSE);
    GM_TRY_EXT(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, ext_cbc,
               cbc_avail.customBorderColors != VK_FALSE);
    GM_TRY_EXT(VK_KHR_MAINTENANCE_8_EXTENSION_NAME, ext_maint8,
               maint8_avail.maintenance8 != VK_FALSE);
    GM_TRY_EXT(VK_KHR_SHADER_MAXIMAL_RECONVERGENCE_EXTENSION_NAME, ext_max_reconv,
               max_reconv_avail.shaderMaximalReconvergence != VK_FALSE);
    GM_TRY_EXT(VK_KHR_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_EXTENSION_NAME, ext_sg_ucf,
               sg_ucf_avail.shaderSubgroupUniformControlFlow != VK_FALSE);
    GM_TRY_EXT(VK_KHR_SHADER_FMA_EXTENSION_NAME, ext_fma,
               fma_avail.shaderFmaFloat32 != VK_FALSE || fma_avail.shaderFmaFloat16 != VK_FALSE);
    GM_TRY_EXT(VK_KHR_SHADER_SUBGROUP_ROTATE_EXTENSION_NAME, ext_sg_rot,
               sg_rot_avail.shaderSubgroupRotate != VK_FALSE);
    GM_TRY_EXT(VK_KHR_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_EXTENSION_NAME, ext_wg_layout,
               wg_layout_avail.workgroupMemoryExplicitLayout != VK_FALSE);
    GM_TRY_EXT(VK_KHR_SHADER_QUAD_CONTROL_EXTENSION_NAME, ext_quad,
               ext_max_reconv && quad_avail.shaderQuadControl != VK_FALSE);
    GM_TRY_EXT(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME, ext_att_fb,
               att_fb_avail.attachmentFeedbackLoopLayout != VK_FALSE);
    GM_TRY_EXT(VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME, ext_stencil_exp, true);
    GM_TRY_EXT(VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME, ext_bc_swizzle,
               ext_cbc && bc_swizzle_avail.borderColorSwizzle != VK_FALSE);
    GM_TRY_EXT(VK_EXT_DEPTH_CLAMP_CONTROL_EXTENSION_NAME, ext_depth_clamp_ctrl,
               depth_clamp_ctrl_avail.depthClampControl != VK_FALSE);
    GM_TRY_EXT(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, ext_depth_clip_en,
               depth_clip_en_avail.depthClipEnable != VK_FALSE);
    GM_TRY_EXT(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME, ext_img_i64,
               f2_avail.features.shaderInt64 != VK_FALSE &&
               img_i64_avail.shaderImageInt64Atomics != VK_FALSE);
    #undef GM_TRY_EXT

    /* Enable mandatory Vulkan 1.0/1.1/1.2/1.3 & extension features whenever hardware supports them. */
    VkPhysicalDeviceFeatures core10_en = f2_avail.features;

    VkPhysicalDeviceVulkan13Features vk13_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .robustImageAccess                  = vk13_avail.robustImageAccess,
        .pipelineCreationCacheControl       = vk13_avail.pipelineCreationCacheControl,
        .shaderDemoteToHelperInvocation     = vk13_avail.shaderDemoteToHelperInvocation,
        .shaderTerminateInvocation          = vk13_avail.shaderTerminateInvocation,
        .subgroupSizeControl                = vk13_avail.subgroupSizeControl,
        .computeFullSubgroups               = vk13_avail.computeFullSubgroups,
        .synchronization2                   = vk13_avail.synchronization2,
        .shaderZeroInitializeWorkgroupMemory = vk13_avail.shaderZeroInitializeWorkgroupMemory,
        .dynamicRendering                   = (dr_want && vk13_avail.dynamicRendering) ? VK_TRUE : VK_FALSE,
        .shaderIntegerDotProduct            = vk13_avail.shaderIntegerDotProduct,
        .maintenance4                       = vk13_avail.maintenance4,
    };
    VkPhysicalDeviceVulkan12Features vk12_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &vk13_en,
        .samplerMirrorClampToEdge                              = vk12_avail.samplerMirrorClampToEdge,
        .drawIndirectCount                                     = vk12_avail.drawIndirectCount,
        .storageBuffer8BitAccess                               = vk12_avail.storageBuffer8BitAccess,
        .uniformAndStorageBuffer8BitAccess                     = vk12_avail.uniformAndStorageBuffer8BitAccess,
        .storagePushConstant8                                  = vk12_avail.storagePushConstant8,
        .shaderBufferInt64Atomics                              = vk12_avail.shaderBufferInt64Atomics,
        .shaderSharedInt64Atomics                              = vk12_avail.shaderSharedInt64Atomics,
        .shaderFloat16                                         = vk12_avail.shaderFloat16,
        .shaderInt8                                            = vk12_avail.shaderInt8,
        .descriptorIndexing                                    = vk12_avail.descriptorIndexing,
        .shaderUniformTexelBufferArrayDynamicIndexing          = vk12_avail.shaderUniformTexelBufferArrayDynamicIndexing,
        .shaderStorageTexelBufferArrayDynamicIndexing          = vk12_avail.shaderStorageTexelBufferArrayDynamicIndexing,
        .shaderUniformBufferArrayNonUniformIndexing            = vk12_avail.shaderUniformBufferArrayNonUniformIndexing,
        .shaderSampledImageArrayNonUniformIndexing             = vk12_avail.shaderSampledImageArrayNonUniformIndexing,
        .shaderStorageBufferArrayNonUniformIndexing            = vk12_avail.shaderStorageBufferArrayNonUniformIndexing,
        .shaderStorageImageArrayNonUniformIndexing             = vk12_avail.shaderStorageImageArrayNonUniformIndexing,
        .shaderUniformTexelBufferArrayNonUniformIndexing       = vk12_avail.shaderUniformTexelBufferArrayNonUniformIndexing,
        .shaderStorageTexelBufferArrayNonUniformIndexing       = vk12_avail.shaderStorageTexelBufferArrayNonUniformIndexing,
        .descriptorBindingSampledImageUpdateAfterBind          = vk12_avail.descriptorBindingSampledImageUpdateAfterBind,
        .descriptorBindingStorageImageUpdateAfterBind          = vk12_avail.descriptorBindingStorageImageUpdateAfterBind,
        .descriptorBindingStorageBufferUpdateAfterBind         = vk12_avail.descriptorBindingStorageBufferUpdateAfterBind,
        .descriptorBindingUniformTexelBufferUpdateAfterBind    = vk12_avail.descriptorBindingUniformTexelBufferUpdateAfterBind,
        .descriptorBindingStorageTexelBufferUpdateAfterBind    = vk12_avail.descriptorBindingStorageTexelBufferUpdateAfterBind,
        .descriptorBindingUpdateUnusedWhilePending             = vk12_avail.descriptorBindingUpdateUnusedWhilePending,
        .descriptorBindingPartiallyBound                       = vk12_avail.descriptorBindingPartiallyBound,
        .descriptorBindingVariableDescriptorCount              = vk12_avail.descriptorBindingVariableDescriptorCount,
        .runtimeDescriptorArray                                = vk12_avail.runtimeDescriptorArray,
        .samplerFilterMinmax                                   = vk12_avail.samplerFilterMinmax,
        .scalarBlockLayout                                     = vk12_avail.scalarBlockLayout,
        .uniformBufferStandardLayout                           = vk12_avail.uniformBufferStandardLayout,
        .shaderSubgroupExtendedTypes                           = vk12_avail.shaderSubgroupExtendedTypes,
        .timelineSemaphore                                     = vk12_avail.timelineSemaphore,
        .bufferDeviceAddress                                   = vk12_avail.bufferDeviceAddress,
        .vulkanMemoryModel                                     = vk12_avail.vulkanMemoryModel,
        .vulkanMemoryModelDeviceScope                          = (vk12_avail.vulkanMemoryModel && vk12_avail.vulkanMemoryModelDeviceScope)
                                                                     ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceVulkan11Features vk11_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &vk12_en,
        .storageBuffer16BitAccess           = vk11_avail.storageBuffer16BitAccess,
        .uniformAndStorageBuffer16BitAccess = vk11_avail.uniformAndStorageBuffer16BitAccess,
        .storagePushConstant16              = vk11_avail.storagePushConstant16,
        .storageInputOutput16               = vk11_avail.storageInputOutput16,
        .variablePointersStorageBuffer      = vk11_avail.variablePointersStorageBuffer,
        .variablePointers                  = vk11_avail.variablePointers,
        .shaderDrawParameters              = vk11_avail.shaderDrawParameters,
    };

    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR deriv_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR,
        .computeDerivativeGroupQuads  = ext_deriv ? deriv_avail.computeDerivativeGroupQuads : VK_FALSE,
        .computeDerivativeGroupLinear = ext_deriv ? deriv_avail.computeDerivativeGroupLinear : VK_FALSE,
    };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
        .extendedDynamicState3PolygonMode            = ext_eds3 ? eds3_avail.extendedDynamicState3PolygonMode : VK_FALSE,
        .extendedDynamicState3DepthClampEnable       = ext_eds3 ? eds3_avail.extendedDynamicState3DepthClampEnable : VK_FALSE,
        .extendedDynamicState3DepthClipEnable        = (ext_eds3 && ext_depth_clip_en) ? eds3_avail.extendedDynamicState3DepthClipEnable : VK_FALSE,
        .extendedDynamicState3ColorBlendEnable       = (ext_eds3 && so_want) ? eds3_avail.extendedDynamicState3ColorBlendEnable : VK_FALSE,
        .extendedDynamicState3ColorBlendEquation     = (ext_eds3 && so_want) ? eds3_avail.extendedDynamicState3ColorBlendEquation : VK_FALSE,
        .extendedDynamicState3ColorWriteMask         = (ext_eds3 && so_want) ? eds3_avail.extendedDynamicState3ColorWriteMask : VK_FALSE,
        .extendedDynamicState3RasterizationSamples   = (ext_eds3 && so_want) ? eds3_avail.extendedDynamicState3RasterizationSamples : VK_FALSE,
        .extendedDynamicState3SampleMask             = ext_eds3 ? eds3_avail.extendedDynamicState3SampleMask : VK_FALSE,
        .extendedDynamicState3AlphaToCoverageEnable  = (ext_eds3 && so_want) ? eds3_avail.extendedDynamicState3AlphaToCoverageEnable : VK_FALSE,
        .extendedDynamicState3AlphaToOneEnable       = (ext_eds3 && so_want) ? eds3_avail.extendedDynamicState3AlphaToOneEnable : VK_FALSE,
        .extendedDynamicState3LogicOpEnable          = ext_eds3 ? eds3_avail.extendedDynamicState3LogicOpEnable : VK_FALSE,
        .extendedDynamicState3ProvokingVertexMode    = ext_eds3 ? eds3_avail.extendedDynamicState3ProvokingVertexMode : VK_FALSE,
        .extendedDynamicState3SampleLocationsEnable  = (ext_eds3 && so_want && ext_sample_loc) ? eds3_avail.extendedDynamicState3SampleLocationsEnable : VK_FALSE,
    };
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR dr_lr_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR,
        .dynamicRenderingLocalRead = ext_dr_lr ? dr_lr_avail.dynamicRenderingLocalRead : VK_FALSE,
    };
    VkPhysicalDeviceShaderObjectFeaturesEXT so_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT,
        .shaderObject = ext_so ? so_avail.shaderObject : VK_FALSE,
    };
    VkPhysicalDeviceDescriptorBufferFeaturesEXT desc_buf_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
        .descriptorBuffer = ext_desc_buf ? desc_buf_avail.descriptorBuffer : VK_FALSE,
        .descriptorBufferImageLayoutIgnored =
            (ext_desc_buf && desc_buf_avail.descriptorBufferImageLayoutIgnored) ? VK_TRUE : VK_FALSE,
    };
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    VkPhysicalDevicePipelineBinaryFeaturesKHR pbin_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR,
        .pipelineBinaries = ext_pbin ? pbin_avail.pipelineBinaries : VK_FALSE,
    };
#endif
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bary_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR,
        .fragmentShaderBarycentric = ext_bary ? bary_avail.fragmentShaderBarycentric : VK_FALSE,
    };
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
        .graphicsPipelineLibrary = ext_gpl ? gpl_avail.graphicsPipelineLibrary : VK_FALSE,
    };
    VkPhysicalDeviceHostImageCopyFeaturesEXT hic_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT,
        .hostImageCopy = ext_hic ? hic_avail.hostImageCopy : VK_FALSE,
    };
    VkPhysicalDeviceUnifiedImageLayoutsFeaturesKHR uil_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_UNIFIED_IMAGE_LAYOUTS_FEATURES_KHR,
        .unifiedImageLayouts = ext_uil ? uil_avail.unifiedImageLayouts : VK_FALSE,
    };
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT,
        .taskShader = ext_mesh ? mesh_avail.taskShader : VK_FALSE,
        .meshShader = ext_mesh ? mesh_avail.meshShader : VK_FALSE,
    };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
        .accelerationStructure = ext_as ? as_avail.accelerationStructure : VK_FALSE,
        .accelerationStructureIndirectBuild = ext_as ? as_avail.accelerationStructureIndirectBuild : VK_FALSE,
        .descriptorBindingAccelerationStructureUpdateAfterBind =
            (ext_as && vk12_avail.descriptorIndexing)
                ? as_avail.descriptorBindingAccelerationStructureUpdateAfterBind
                : VK_FALSE,
    };
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR rtp_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR,
        .rayTracingPipeline = ext_rtp ? rtp_avail.rayTracingPipeline : VK_FALSE,
        .rayTraversalPrimitiveCulling = ext_rtp ? rtp_avail.rayTraversalPrimitiveCulling : VK_FALSE,
    };
    VkPhysicalDeviceRayQueryFeaturesKHR rq_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
        .rayQuery = ext_rq ? rq_avail.rayQuery : VK_FALSE,
    };
    VkPhysicalDeviceRayTracingPositionFetchFeaturesKHR rtp_fetch_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_POSITION_FETCH_FEATURES_KHR,
        .rayTracingPositionFetch = ext_rtp_fetch ? rtp_fetch_avail.rayTracingPositionFetch : VK_FALSE,
    };
    VkPhysicalDeviceRayTracingMaintenance1FeaturesKHR rt_maint1_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_MAINTENANCE_1_FEATURES_KHR,
        .rayTracingMaintenance1 =
            ext_rt_maint1 ? rt_maint1_avail.rayTracingMaintenance1 : VK_FALSE,
        .rayTracingPipelineTraceRaysIndirect2 =
            (ext_rt_maint1 && ext_rtp)
                ? rt_maint1_avail.rayTracingPipelineTraceRaysIndirect2 : VK_FALSE,
    };
    VkPhysicalDeviceDeviceGeneratedCommandsFeaturesEXT dgc_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_GENERATED_COMMANDS_FEATURES_EXT,
        .deviceGeneratedCommands = ext_dgc ? dgc_avail.deviceGeneratedCommands : VK_FALSE,
        .dynamicGeneratedPipelineLayout = ext_dgc ? dgc_avail.dynamicGeneratedPipelineLayout : VK_FALSE,
    };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
        .cooperativeMatrix = ext_cm ? cm_avail.cooperativeMatrix : VK_FALSE,
    };
    VkPhysicalDeviceCooperativeMatrixMaintenance1FeaturesEXT cm_maint1_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_MAINTENANCE_1_FEATURES_EXT,
        .cooperativeMatrixProperties2 = ext_cm_maint1 ? cm_maint1_avail.cooperativeMatrixProperties2 : VK_FALSE,
        .cooperativeMatrixReductions = ext_cm_maint1 ? cm_maint1_avail.cooperativeMatrixReductions : VK_FALSE,
        .cooperativeMatrixConversions = ext_cm_maint1 ? cm_maint1_avail.cooperativeMatrixConversions : VK_FALSE,
        .cooperativeMatrixPerElementOperations = ext_cm_maint1 ? cm_maint1_avail.cooperativeMatrixPerElementOperations : VK_FALSE,
        .cooperativeMatrixGetCoordinate = ext_cm_maint1 ? cm_maint1_avail.cooperativeMatrixGetCoordinate : VK_FALSE,
    };
    VkPhysicalDeviceShaderBfloat16FeaturesKHR bf16_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR,
        .shaderBFloat16Type = ext_bf16 ? bf16_avail.shaderBFloat16Type : VK_FALSE,
        .shaderBFloat16DotProduct = ext_bf16 ? bf16_avail.shaderBFloat16DotProduct : VK_FALSE,
        .shaderBFloat16CooperativeMatrix = ext_bf16 ? bf16_avail.shaderBFloat16CooperativeMatrix : VK_FALSE,
    };
    VkPhysicalDeviceShaderFloat8FeaturesEXT fp8_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
        .shaderFloat8 = ext_fp8 ? fp8_avail.shaderFloat8 : VK_FALSE,
        .shaderFloat8CooperativeMatrix = ext_fp8 ? fp8_avail.shaderFloat8CooperativeMatrix : VK_FALSE,
    };
    VkPhysicalDeviceShaderReplicatedCompositesFeaturesEXT rep_comp_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_REPLICATED_COMPOSITES_FEATURES_EXT,
        .shaderReplicatedComposites =
            ext_rep_comp ? rep_comp_avail.shaderReplicatedComposites : VK_FALSE,
    };
    VkPhysicalDeviceRobustness2FeaturesEXT rob2_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
        .robustBufferAccess2 = (ext_rob2 && f2_avail.features.robustBufferAccess && rob2_avail.robustBufferAccess2)
                                   ? VK_TRUE : VK_FALSE,
        .robustImageAccess2  = (ext_rob2 && rob2_avail.robustImageAccess2) ? VK_TRUE : VK_FALSE,
        .nullDescriptor      = ext_rob2 ? rob2_avail.nullDescriptor : VK_FALSE,
    };
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT af_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT,
        .shaderBufferFloat32Atomics   = ext_af ? af_avail.shaderBufferFloat32Atomics : VK_FALSE,
        .shaderBufferFloat32AtomicAdd = ext_af ? af_avail.shaderBufferFloat32AtomicAdd : VK_FALSE,
        .shaderSharedFloat32Atomics   = ext_af ? af_avail.shaderSharedFloat32Atomics : VK_FALSE,
        .shaderSharedFloat32AtomicAdd = ext_af ? af_avail.shaderSharedFloat32AtomicAdd : VK_FALSE,
        .shaderImageFloat32Atomics    = ext_af ? af_avail.shaderImageFloat32Atomics : VK_FALSE,
        .shaderImageFloat32AtomicAdd  = ext_af ? af_avail.shaderImageFloat32AtomicAdd : VK_FALSE,
    };
    VkPhysicalDeviceShaderAtomicFloat2FeaturesEXT af2_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_2_FEATURES_EXT,
        .shaderBufferFloat16Atomics      = ext_af2 ? af2_avail.shaderBufferFloat16Atomics : VK_FALSE,
        .shaderBufferFloat16AtomicAdd    = ext_af2 ? af2_avail.shaderBufferFloat16AtomicAdd : VK_FALSE,
        .shaderBufferFloat16AtomicMinMax = ext_af2 ? af2_avail.shaderBufferFloat16AtomicMinMax : VK_FALSE,
        .shaderSharedFloat16Atomics      = ext_af2 ? af2_avail.shaderSharedFloat16Atomics : VK_FALSE,
        .shaderSharedFloat16AtomicAdd    = ext_af2 ? af2_avail.shaderSharedFloat16AtomicAdd : VK_FALSE,
        .shaderSharedFloat16AtomicMinMax = ext_af2 ? af2_avail.shaderSharedFloat16AtomicMinMax : VK_FALSE,
        .shaderBufferFloat32AtomicMinMax = ext_af2 ? af2_avail.shaderBufferFloat32AtomicMinMax : VK_FALSE,
        .shaderSharedFloat32AtomicMinMax = ext_af2 ? af2_avail.shaderSharedFloat32AtomicMinMax : VK_FALSE,
        .shaderImageFloat32AtomicMinMax  = ext_af2 ? af2_avail.shaderImageFloat32AtomicMinMax : VK_FALSE,
    };
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT,
        .fragmentShaderPixelInterlock = ext_interlock ? interlock_avail.fragmentShaderPixelInterlock : VK_FALSE,
    };
    VkPhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT roaa_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_FEATURES_EXT,
        .rasterizationOrderColorAttachmentAccess =
            ext_roaa ? roaa_avail.rasterizationOrderColorAttachmentAccess : VK_FALSE,
    };
    VkPhysicalDevicePipelineRobustnessFeaturesEXT pipe_rob_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_ROBUSTNESS_FEATURES_EXT,
        .pipelineRobustness = ext_pipe_rob ? pipe_rob_avail.pipelineRobustness : VK_FALSE,
    };
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT vdiv_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor =
            ext_vdiv ? vdiv_avail.vertexAttributeInstanceRateDivisor : VK_FALSE,
        .vertexAttributeInstanceRateZeroDivisor =
            ext_vdiv ? vdiv_avail.vertexAttributeInstanceRateZeroDivisor : VK_FALSE,
    };
    VkPhysicalDeviceShaderSplitBarrierFeaturesEXT split_bar_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SPLIT_BARRIER_FEATURES_EXT,
        .shaderSplitBarrier = ext_split_bar ? split_bar_avail.shaderSplitBarrier : VK_FALSE,
    };
    VkPhysicalDeviceMaintenance5FeaturesKHR maint5_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR,
        .maintenance5 = ext_maint5 ? maint5_avail.maintenance5 : VK_FALSE,
    };
    struct {
        VkStructureType sType;
        void *pNext;
        VkBool32 multiLevelAccelerationStructure;
    } mlas_en = {
        .sType = (VkStructureType)1000648000u,
        .multiLevelAccelerationStructure = ext_mlas ? mlas_avail.multiLevelAccelerationStructure : VK_FALSE,
    };
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT,
        .extendedDynamicState2 = ext_eds2 ? eds2_avail.extendedDynamicState2 : VK_FALSE,
        .extendedDynamicState2LogicOp = ext_eds2 ? eds2_avail.extendedDynamicState2LogicOp : VK_FALSE,
        .extendedDynamicState2PatchControlPoints =
            ext_eds2 ? eds2_avail.extendedDynamicState2PatchControlPoints : VK_FALSE,
    };
    VkPhysicalDeviceProvokingVertexFeaturesEXT pv_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT,
        .provokingVertexLast = ext_pv ? pv_avail.provokingVertexLast : VK_FALSE,
        .transformFeedbackPreservesProvokingVertex =
            ext_pv ? pv_avail.transformFeedbackPreservesProvokingVertex : VK_FALSE,
    };
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT,
        .customBorderColors = ext_cbc ? cbc_avail.customBorderColors : VK_FALSE,
        .customBorderColorWithoutFormat =
            ext_cbc ? cbc_avail.customBorderColorWithoutFormat : VK_FALSE,
    };
    VkPhysicalDeviceMaintenance8FeaturesKHR maint8_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_8_FEATURES_KHR,
        .maintenance8 = ext_maint8 ? maint8_avail.maintenance8 : VK_FALSE,
    };
    VkPhysicalDeviceShaderMaximalReconvergenceFeaturesKHR max_reconv_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MAXIMAL_RECONVERGENCE_FEATURES_KHR,
        .shaderMaximalReconvergence =
            ext_max_reconv ? max_reconv_avail.shaderMaximalReconvergence : VK_FALSE,
    };
    VkPhysicalDeviceShaderSubgroupUniformControlFlowFeaturesKHR sg_ucf_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_UNIFORM_CONTROL_FLOW_FEATURES_KHR,
        .shaderSubgroupUniformControlFlow =
            ext_sg_ucf ? sg_ucf_avail.shaderSubgroupUniformControlFlow : VK_FALSE,
    };
    VkPhysicalDeviceShaderFmaFeaturesKHR fma_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FMA_FEATURES_KHR,
        .shaderFmaFloat16 = ext_fma ? fma_avail.shaderFmaFloat16 : VK_FALSE,
        .shaderFmaFloat32 = ext_fma ? fma_avail.shaderFmaFloat32 : VK_FALSE,
        .shaderFmaFloat64 = (ext_fma && core10_en.shaderFloat64) ? fma_avail.shaderFmaFloat64 : VK_FALSE,
    };
    VkPhysicalDeviceShaderSubgroupRotateFeaturesKHR sg_rot_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_ROTATE_FEATURES_KHR,
        .shaderSubgroupRotate = ext_sg_rot ? sg_rot_avail.shaderSubgroupRotate : VK_FALSE,
        .shaderSubgroupRotateClustered =
            ext_sg_rot ? sg_rot_avail.shaderSubgroupRotateClustered : VK_FALSE,
    };
    VkPhysicalDeviceWorkgroupMemoryExplicitLayoutFeaturesKHR wg_layout_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_WORKGROUP_MEMORY_EXPLICIT_LAYOUT_FEATURES_KHR,
        .workgroupMemoryExplicitLayout =
            ext_wg_layout ? wg_layout_avail.workgroupMemoryExplicitLayout : VK_FALSE,
        .workgroupMemoryExplicitLayoutScalarBlockLayout =
            ext_wg_layout ? wg_layout_avail.workgroupMemoryExplicitLayoutScalarBlockLayout : VK_FALSE,
        .workgroupMemoryExplicitLayout8BitAccess =
            ext_wg_layout ? wg_layout_avail.workgroupMemoryExplicitLayout8BitAccess : VK_FALSE,
        .workgroupMemoryExplicitLayout16BitAccess =
            ext_wg_layout ? wg_layout_avail.workgroupMemoryExplicitLayout16BitAccess : VK_FALSE,
    };
    VkPhysicalDeviceShaderQuadControlFeaturesKHR quad_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_QUAD_CONTROL_FEATURES_KHR,
        .shaderQuadControl = ext_quad ? quad_avail.shaderQuadControl : VK_FALSE,
    };
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT att_fb_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT,
        .attachmentFeedbackLoopLayout =
            ext_att_fb ? att_fb_avail.attachmentFeedbackLoopLayout : VK_FALSE,
    };
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT bc_swizzle_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT,
        .borderColorSwizzle = ext_bc_swizzle ? bc_swizzle_avail.borderColorSwizzle : VK_FALSE,
        .borderColorSwizzleFromImage =
            ext_bc_swizzle ? bc_swizzle_avail.borderColorSwizzleFromImage : VK_FALSE,
    };
    VkPhysicalDeviceDepthClampControlFeaturesEXT depth_clamp_ctrl_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLAMP_CONTROL_FEATURES_EXT,
        .depthClampControl =
            ext_depth_clamp_ctrl ? depth_clamp_ctrl_avail.depthClampControl : VK_FALSE,
    };
    VkPhysicalDeviceDepthClipEnableFeaturesEXT depth_clip_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT,
        .depthClipEnable = ext_depth_clip_en ? depth_clip_en_avail.depthClipEnable : VK_FALSE,
    };
    VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT img_i64_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT,
        .shaderImageInt64Atomics = ext_img_i64 ? img_i64_avail.shaderImageInt64Atomics : VK_FALSE,
        .sparseImageInt64Atomics = ext_img_i64 ? img_i64_avail.sparseImageInt64Atomics : VK_FALSE,
    };

    void **en_tail = &vk13_en.pNext;
    #define GM_CHAIN_EN(COND, VAR) do { \
        if (COND) { \
            *en_tail = &(VAR); \
            en_tail = &(VAR).pNext; \
        } \
    } while (0)
    GM_CHAIN_EN(ext_deriv, deriv_en);
    GM_CHAIN_EN(ext_eds3, eds3_en);
    GM_CHAIN_EN(ext_bary, bary_en);
    GM_CHAIN_EN(ext_gpl, gpl_en);
    GM_CHAIN_EN(ext_hic, hic_en);
    GM_CHAIN_EN(ext_uil, uil_en);
    GM_CHAIN_EN(ext_dr_lr, dr_lr_en);
    GM_CHAIN_EN(ext_so, so_en);
    GM_CHAIN_EN(ext_desc_buf, desc_buf_en);
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    GM_CHAIN_EN(ext_pbin, pbin_en);
#endif
    GM_CHAIN_EN(ext_mesh, mesh_en);
    GM_CHAIN_EN(ext_as, as_en);
    GM_CHAIN_EN(ext_rtp, rtp_en);
    GM_CHAIN_EN(ext_rq, rq_en);
    GM_CHAIN_EN(ext_rtp_fetch, rtp_fetch_en);
    GM_CHAIN_EN(ext_rt_maint1, rt_maint1_en);
    GM_CHAIN_EN(ext_mlas, mlas_en);
    GM_CHAIN_EN(ext_maint5, maint5_en);
    GM_CHAIN_EN(ext_dgc, dgc_en);
    GM_CHAIN_EN(ext_cm, cm_en);
    GM_CHAIN_EN(ext_cm_maint1, cm_maint1_en);
    GM_CHAIN_EN(ext_bf16, bf16_en);
    GM_CHAIN_EN(ext_fp8, fp8_en);
    GM_CHAIN_EN(ext_rep_comp, rep_comp_en);
    GM_CHAIN_EN(ext_rob2, rob2_en);
    GM_CHAIN_EN(ext_af, af_en);
    GM_CHAIN_EN(ext_af2, af2_en);
    GM_CHAIN_EN(ext_interlock, interlock_en);
    GM_CHAIN_EN(ext_roaa, roaa_en);
    GM_CHAIN_EN(ext_pipe_rob, pipe_rob_en);
    GM_CHAIN_EN(ext_vdiv, vdiv_en);
    GM_CHAIN_EN(ext_split_bar, split_bar_en);
    GM_CHAIN_EN(ext_eds2, eds2_en);
    GM_CHAIN_EN(ext_pv, pv_en);
    GM_CHAIN_EN(ext_cbc, cbc_en);
    GM_CHAIN_EN(ext_maint8, maint8_en);
    GM_CHAIN_EN(ext_max_reconv, max_reconv_en);
    GM_CHAIN_EN(ext_sg_ucf, sg_ucf_en);
    GM_CHAIN_EN(ext_fma, fma_en);
    GM_CHAIN_EN(ext_sg_rot, sg_rot_en);
    GM_CHAIN_EN(ext_wg_layout, wg_layout_en);
    GM_CHAIN_EN(ext_quad, quad_en);
    GM_CHAIN_EN(ext_att_fb, att_fb_en);
    GM_CHAIN_EN(ext_bc_swizzle, bc_swizzle_en);
    GM_CHAIN_EN(ext_depth_clamp_ctrl, depth_clamp_ctrl_en);
    GM_CHAIN_EN(ext_depth_clip_en, depth_clip_en);
    GM_CHAIN_EN(ext_img_i64, img_i64_en);
    #undef GM_CHAIN_EN

    /* Optional Vulkan Video decode/encode queue sharing for libgarnetvt (non-WS, non-killed). */
    struct garnet_video_plan video_plan = { .family = { UINT32_MAX, UINT32_MAX } };
    const bool vt_allowed = !is_ws &&
        !gm_gate_vt_env_disabled(gm_vk_env_str(&d->plat, "GARNET_VT"),
                                 gm_vk_env_str(&d->plat, "GARNET_NO_VT")) &&
        !gm_gate_vt_proc_denied(gm_vk_proc_name(&d->plat));
    if (vt_allowed && d->feats.external_memory_host &&
        vk13_avail.synchronization2 != VK_FALSE &&
        vk12_avail.timelineSemaphore != VK_FALSE &&
        avail && qf_cnt > 0u) {
        garnet_video_plan_init(&video_plan, d->pd, d->vk.get_pd_features2,
                               avail, ext_cnt, qfs, qf_cnt);
        if (vk12_avail.hostQueryReset == VK_FALSE) video_plan.family[1] = UINT32_MAX;
        for (uint32_t i = 0u; i < video_plan.extensionCount; ++i) {
            if (!gm_vk_has_ext(avail, ext_cnt, video_plan.extensions[i])) continue;
            (void)gm_vk_add_ext_unique(en_exts, &n_exts, 128u, video_plan.extensions[i]);
        }
        if (video_plan.family[1] != UINT32_MAX) {
            vk12_en.hostQueryReset = VK_TRUE;
        }
    }

    if (video_plan.extensionCount > 0u) {
        garnet_video_plan_enable(&video_plan, &vk13_en);
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[5];
    uint32_t n_qcis = 1u;
    qcis[0] = (VkDeviceQueueCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = d->gfx_qfi,
        .queueCount = 1u,
        .pQueuePriorities = &prio,
    };
    if (d->async_compute_on) {
        qcis[n_qcis++] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = d->compute_qfi,
            .queueCount = 1u,
            .pQueuePriorities = &prio,
        };
    }
    if (d->async_transfer_on) {
        bool seen = false;
        for (uint32_t j = 0u; j < n_qcis; ++j) {
            if (qcis[j].queueFamilyIndex == d->transfer_qfi) { seen = true; break; }
        }
        if (!seen && n_qcis < 5u) {
            qcis[n_qcis++] = (VkDeviceQueueCreateInfo){
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = d->transfer_qfi,
                .queueCount = 1u,
                .pQueuePriorities = &prio,
            };
        }
    }
    for (uint32_t dir = 0u; dir < 2u; ++dir) {
        uint32_t vqf = video_plan.family[dir];
        if (vqf == UINT32_MAX || n_qcis >= 5u) continue;
        bool seen = false;
        for (uint32_t j = 0u; j < n_qcis; ++j) {
            if (qcis[j].queueFamilyIndex == vqf) { seen = true; break; }
        }
        if (!seen) {
            qcis[n_qcis++] = (VkDeviceQueueCreateInfo){
                .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                .queueFamilyIndex = vqf,
                .queueCount = 1u,
                .pQueuePriorities = &prio,
            };
        }
    }

    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &vk11_en,
        .queueCreateInfoCount = n_qcis,
        .pQueueCreateInfos = qcis,
        .enabledExtensionCount = n_exts,
        .ppEnabledExtensionNames = n_exts ? en_exts : NULL,
        .pEnabledFeatures = &core10_en,
    };
    r = d->vk.create_device(d->pd, &dci, NULL, &d->dev);
    free(avail);
    if (r != VK_SUCCESS) {
        if (d->vk.destroy_instance) d->vk.destroy_instance(d->inst, NULL);
        d->inst = VK_NULL_HANDLE;
        gm_mesa_cache_env_restore(&env_guard, &d->plat);
        return r;
    }

    /* Stage 3 (post-vkCreateDevice): resolve all device/queue/cmd procs via GDPA(dev). */
    gm_vk_resolve_device_procs(&d->vk, d->inst, d->dev);
    if (d->vk.get_device_proc_addr && d->dev != VK_NULL_HANDLE) {
        PFN_vkGetDeviceProcAddr gdpa = d->vk.get_device_proc_addr;
        if (!d->cmd_set_depth_bounds_test_enable) {
            d->cmd_set_depth_bounds_test_enable =
                (PFN_vkCmdSetDepthBoundsTestEnable)gdpa(d->dev, "vkCmdSetDepthBoundsTestEnable");
        }
        if (!d->cmd_set_depth_bounds_test_enable) {
            d->cmd_set_depth_bounds_test_enable =
                (PFN_vkCmdSetDepthBoundsTestEnable)gdpa(d->dev, "vkCmdSetDepthBoundsTestEnableEXT");
        }
        if (!d->cmd_set_line_width) {
            d->cmd_set_line_width =
                (PFN_vkCmdSetLineWidth)gdpa(d->dev, "vkCmdSetLineWidth");
        }
        if (!d->cmd_set_sample_locations_enable) {
            d->cmd_set_sample_locations_enable =
                (PFN_vkCmdSetSampleLocationsEnableEXT)gdpa(d->dev, "vkCmdSetSampleLocationsEnableEXT");
        }
        if (!d->cmd_resolve_image) {
            d->cmd_resolve_image =
                (PFN_vkCmdResolveImage)gdpa(d->dev, "vkCmdResolveImage");
        }
    }

    /* Record negotiated feature state strictly from enabled feature bits. */
    d->feats.shader_int64                     = core10_en.shaderInt64 != VK_FALSE;
    d->feats.shader_int16                     = core10_en.shaderInt16 != VK_FALSE;
    d->feats.buffer_device_address            = vk12_en.bufferDeviceAddress != VK_FALSE;
    d->feats.descriptor_indexing              = vk12_en.descriptorIndexing != VK_FALSE &&
                                                vk12_en.runtimeDescriptorArray != VK_FALSE &&
                                                vk12_en.descriptorBindingPartiallyBound != VK_FALSE;
    d->feats.timeline_semaphore               = vk12_en.timelineSemaphore != VK_FALSE;
    d->feats.scalar_block_layout              = vk12_en.scalarBlockLayout != VK_FALSE;
    d->feats.shader_float16                   = vk12_en.shaderFloat16 != VK_FALSE;
    d->feats.shader_int8                      = vk12_en.shaderInt8 != VK_FALSE;
    d->feats.storage_buffer_16bit             = vk11_en.storageBuffer16BitAccess != VK_FALSE;
    d->feats.storage_buffer_8bit              = vk12_en.storageBuffer8BitAccess != VK_FALSE;
    d->feats.variable_pointers                = vk11_en.variablePointers != VK_FALSE &&
                                                vk11_en.variablePointersStorageBuffer != VK_FALSE;
    d->feats.draw_indirect_count              = vk12_en.drawIndirectCount != VK_FALSE;
    d->feats.sampler_filter_minmax            = vk12_en.samplerFilterMinmax != VK_FALSE;
    d->feats.uniform_buffer_standard_layout   = vk12_en.uniformBufferStandardLayout != VK_FALSE;
    d->feats.maintenance4                     = vk13_en.maintenance4 != VK_FALSE;
    d->feats.subgroup_size_control            = vk13_en.subgroupSizeControl != VK_FALSE;
    d->feats.compute_full_subgroups           = vk13_en.computeFullSubgroups != VK_FALSE;
    d->feats.pipeline_cache_control           = vk13_en.pipelineCreationCacheControl != VK_FALSE;
    d->feats.vulkan_memory_model              = vk12_en.vulkanMemoryModel != VK_FALSE;
    d->feats.vulkan_memory_model_device_scope = vk12_en.vulkanMemoryModelDeviceScope != VK_FALSE;
    d->feats.shader_integer_dot_product       = vk13_en.shaderIntegerDotProduct != VK_FALSE;
    d->feats.synchronization2                 = vk13_en.synchronization2 != VK_FALSE;
    d->feats.zero_init_workgroup_memory       = vk13_en.shaderZeroInitializeWorkgroupMemory != VK_FALSE;
    d->feats.compute_derivatives_linear       = ext_deriv && deriv_en.computeDerivativeGroupLinear != VK_FALSE;
    d->feats.compute_derivatives_quads        = ext_deriv && deriv_en.computeDerivativeGroupQuads != VK_FALSE;
    d->feats.gpl                              = ext_gpl && gpl_en.graphicsPipelineLibrary != VK_FALSE;
    d->feats.pipeline_library                 = ext_pipe_lib;
    d->feats.deferred_host_ops                = ext_def_host;
    d->feats.host_image_copy                  = ext_hic && hic_en.hostImageCopy != VK_FALSE;
    d->feats.unified_image_layouts            = ext_uil && uil_en.unifiedImageLayouts != VK_FALSE;
    d->feats.mesh_shader                      = ext_mesh && mesh_en.meshShader != VK_FALSE;
    d->feats.task_shader                      = ext_mesh && mesh_en.taskShader != VK_FALSE;
    d->feats.accel_struct                     = ext_as && as_en.accelerationStructure != VK_FALSE;
    d->feats.accel_indirect_build             = ext_as && as_en.accelerationStructureIndirectBuild != VK_FALSE;
    d->feats.accel_uab                        = ext_as && as_en.descriptorBindingAccelerationStructureUpdateAfterBind != VK_FALSE;
    d->feats.ray_tracing_pipeline             = ext_rtp && rtp_en.rayTracingPipeline != VK_FALSE;
    d->feats.ray_query                        = ext_rq && rq_en.rayQuery != VK_FALSE;
    d->feats.ray_tracing_position_fetch       = ext_rtp_fetch && rtp_fetch_en.rayTracingPositionFetch != VK_FALSE;
    d->feats.ray_tracing_maintenance1         = ext_rt_maint1 && rt_maint1_en.rayTracingMaintenance1 != VK_FALSE;
    d->feats.ray_tracing_pipeline_trace_rays_indirect2 =
        ext_rt_maint1 && rt_maint1_en.rayTracingPipelineTraceRaysIndirect2 != VK_FALSE;
    d->feats.multi_level_ray_tracing          = ext_mlas && mlas_en.multiLevelAccelerationStructure != VK_FALSE;
    d->feats.dgc                              = ext_dgc && dgc_en.deviceGeneratedCommands != VK_FALSE;
    d->feats.dgc_compute_ies                  = d->feats.dgc &&
                                                ((d->dgc_props.supportedIndirectCommandsShaderStagesPipelineBinding & VK_SHADER_STAGE_COMPUTE_BIT) != 0 ||
                                                 d->dgc_props.maxIndirectPipelineCount > 0u);
    d->feats.cooperative_matrix               = ext_cm && cm_en.cooperativeMatrix != VK_FALSE;
    d->feats.cooperative_matrix_maintenance1  = ext_cm_maint1 && (
        cm_maint1_en.cooperativeMatrixProperties2 != VK_FALSE ||
        cm_maint1_en.cooperativeMatrixReductions != VK_FALSE ||
        cm_maint1_en.cooperativeMatrixConversions != VK_FALSE ||
        cm_maint1_en.cooperativeMatrixPerElementOperations != VK_FALSE ||
        cm_maint1_en.cooperativeMatrixGetCoordinate != VK_FALSE);
    d->feats.shader_bfloat16                  = ext_bf16 && (bf16_en.shaderBFloat16Type != VK_FALSE ||
                                                             bf16_en.shaderBFloat16DotProduct != VK_FALSE ||
                                                             bf16_en.shaderBFloat16CooperativeMatrix != VK_FALSE);
    d->feats.shader_bfloat16_dot_product      = ext_bf16 && bf16_en.shaderBFloat16DotProduct != VK_FALSE;
    d->feats.shader_float8                    = ext_fp8 && (fp8_en.shaderFloat8 != VK_FALSE ||
                                                            fp8_en.shaderFloat8CooperativeMatrix != VK_FALSE);
    d->feats.shader_replicated_composites     =
        ext_rep_comp && rep_comp_en.shaderReplicatedComposites != VK_FALSE;
    d->feats.extended_dynamic_state3          = ext_eds3 && so_want && eds3_full_hw_ok;
    d->feats.eds3_polygon_mode                = ext_eds3 && eds3_en.extendedDynamicState3PolygonMode != VK_FALSE;
    d->feats.eds3_depth_clamp_enable          = ext_eds3 && eds3_en.extendedDynamicState3DepthClampEnable != VK_FALSE;
    d->feats.eds3_depth_clip_enable           =
        ext_eds3 && ext_depth_clip_en && eds3_en.extendedDynamicState3DepthClipEnable != VK_FALSE;
    d->feats.eds3_sample_locations_enable     = ext_eds3 && eds3_en.extendedDynamicState3SampleLocationsEnable != VK_FALSE;
    d->feats.eds3_logic_op_enable             = ext_eds3 && eds3_en.extendedDynamicState3LogicOpEnable != VK_FALSE;
    d->feats.eds3_sample_mask                 = ext_eds3 && eds3_en.extendedDynamicState3SampleMask != VK_FALSE;
    d->feats.eds3_provoking_vertex_mode       = ext_eds3 && eds3_en.extendedDynamicState3ProvokingVertexMode != VK_FALSE;
    d->feats.extended_dynamic_state2          = ext_eds2 && eds2_en.extendedDynamicState2 != VK_FALSE;
    d->feats.eds2_logic_op                    = ext_eds2 && eds2_en.extendedDynamicState2LogicOp != VK_FALSE;
    d->feats.logic_op                         = core10_en.logicOp != VK_FALSE;
    d->feats.provoking_vertex                 = ext_pv;
    d->feats.provoking_vertex_last            = ext_pv && pv_en.provokingVertexLast != VK_FALSE;
    d->feats.custom_border_colors             = ext_cbc && cbc_en.customBorderColors != VK_FALSE;
    d->feats.custom_border_color_without_format =
        ext_cbc && cbc_en.customBorderColorWithoutFormat != VK_FALSE;
    d->feats.depth_bounds                     = core10_en.depthBounds != VK_FALSE;
    d->feats.fragment_shader_barycentric      = ext_bary && bary_en.fragmentShaderBarycentric != VK_FALSE;
    d->feats.null_descriptor                  = ext_rob2 && rob2_en.nullDescriptor != VK_FALSE;
    d->feats.robust_buffer_access2            = ext_rob2 && rob2_en.robustBufferAccess2 != VK_FALSE;
    d->feats.robust_buffer_access_uab         = vk12_en.descriptorBindingStorageBufferUpdateAfterBind != VK_FALSE;
    d->feats.robust_image_access2             = ext_rob2 && rob2_en.robustImageAccess2 != VK_FALSE;
    d->feats.pipeline_robustness              = ext_pipe_rob && pipe_rob_en.pipelineRobustness != VK_FALSE;
    d->feats.atomic_int64_buffer              = vk12_en.shaderBufferInt64Atomics != VK_FALSE;
    d->feats.atomic_int64_shared              = vk12_en.shaderSharedInt64Atomics != VK_FALSE;
    d->feats.has_atomic_int64_ext             = has_atomic_int64_ext;
    d->feats.atomic_float                     = ext_af;
    d->feats.atomic_float_buffer              = ext_af && af_en.shaderBufferFloat32Atomics != VK_FALSE;
    d->feats.atomic_float_buffer_add          = ext_af && af_en.shaderBufferFloat32AtomicAdd != VK_FALSE;
    d->feats.atomic_float_shared              = ext_af && af_en.shaderSharedFloat32Atomics != VK_FALSE;
    d->feats.atomic_float_shared_add          = ext_af && af_en.shaderSharedFloat32AtomicAdd != VK_FALSE;
    d->feats.atomic_float_image               = ext_af && af_en.shaderImageFloat32Atomics != VK_FALSE;
    d->feats.atomic_float_image_add           = ext_af && af_en.shaderImageFloat32AtomicAdd != VK_FALSE;
    d->feats.atomic_float2                    = ext_af2;
    d->feats.atomic_float_buffer_minmax       = ext_af2 && af2_en.shaderBufferFloat32AtomicMinMax != VK_FALSE;
    d->feats.atomic_float_shared_minmax       = ext_af2 && af2_en.shaderSharedFloat32AtomicMinMax != VK_FALSE;
    d->feats.atomic_float_image_minmax        = ext_af2 && af2_en.shaderImageFloat32AtomicMinMax != VK_FALSE;
    d->feats.frag_interlock                   = ext_interlock && interlock_en.fragmentShaderPixelInterlock != VK_FALSE;
    d->feats.ordered_color_access             = ext_roaa && roaa_en.rasterizationOrderColorAttachmentAccess != VK_FALSE;
    d->feats.sample_locations                 = ext_sample_loc;
    d->feats.vertex_attribute_divisor         = ext_vdiv && vdiv_en.vertexAttributeInstanceRateDivisor != VK_FALSE;
    d->feats.vertex_zero_divisor              = ext_vdiv && vdiv_en.vertexAttributeInstanceRateZeroDivisor != VK_FALSE;
    d->feats.image_drm_format_modifier        = ext_drm_mod;
    d->feats.shader_split_barrier             = ext_split_bar && split_bar_en.shaderSplitBarrier != VK_FALSE;
    d->feats.memory_budget                    = ext_mem_budget;
    d->feats.maintenance5                     = ext_maint5 && maint5_en.maintenance5 != VK_FALSE;
    d->feats.maintenance8                     = ext_maint8 && maint8_en.maintenance8 != VK_FALSE;
    d->feats.shader_maximal_reconvergence     = ext_max_reconv && max_reconv_en.shaderMaximalReconvergence != VK_FALSE;
    d->feats.shader_subgroup_uniform_control_flow =
        ext_sg_ucf && sg_ucf_en.shaderSubgroupUniformControlFlow != VK_FALSE;
    d->feats.shader_fma_float32               = ext_fma && fma_en.shaderFmaFloat32 != VK_FALSE;
    d->feats.shader_fma_float16               = ext_fma && fma_en.shaderFmaFloat16 != VK_FALSE;
    d->feats.shader_subgroup_rotate           = ext_sg_rot && sg_rot_en.shaderSubgroupRotate != VK_FALSE;
    d->feats.shader_subgroup_rotate_clustered = ext_sg_rot && sg_rot_en.shaderSubgroupRotateClustered != VK_FALSE;
    d->feats.workgroup_memory_explicit_layout =
        ext_wg_layout &&
        wg_layout_en.workgroupMemoryExplicitLayout != VK_FALSE &&
        wg_layout_en.workgroupMemoryExplicitLayoutScalarBlockLayout != VK_FALSE &&
        wg_layout_en.workgroupMemoryExplicitLayout8BitAccess != VK_FALSE &&
        wg_layout_en.workgroupMemoryExplicitLayout16BitAccess != VK_FALSE;
    d->feats.shader_quad_control              =
        ext_quad && d->feats.shader_maximal_reconvergence && quad_en.shaderQuadControl != VK_FALSE;
    d->feats.attachment_feedback_loop_layout  =
        ext_att_fb && att_fb_en.attachmentFeedbackLoopLayout != VK_FALSE;
    d->feats.shader_stencil_export            = ext_stencil_exp;
    d->feats.border_color_swizzle             = ext_bc_swizzle && bc_swizzle_en.borderColorSwizzle != VK_FALSE;
    d->feats.border_color_swizzle_from_image  =
        ext_bc_swizzle && bc_swizzle_en.borderColorSwizzleFromImage != VK_FALSE;
    d->feats.depth_clamp_control              =
        ext_depth_clamp_ctrl && depth_clamp_ctrl_en.depthClampControl != VK_FALSE;
    d->feats.depth_clip_enable                =
        ext_depth_clip_en && depth_clip_en.depthClipEnable != VK_FALSE;
    d->feats.shader_float64                   = core10_en.shaderFloat64 != VK_FALSE;
    d->feats.storage_io16                     = vk11_en.storageInputOutput16 != VK_FALSE;
    d->feats.storage_push_constant16          = vk11_en.storagePushConstant16 != VK_FALSE;
    d->feats.storage_push_constant8           = vk12_en.storagePushConstant8 != VK_FALSE;
    d->feats.atomic_float16                   =
        ext_af2 &&
        d->feats.shader_float16 &&
        af2_en.shaderBufferFloat16Atomics != VK_FALSE &&
        af2_en.shaderBufferFloat16AtomicAdd != VK_FALSE &&
        af2_en.shaderSharedFloat16Atomics != VK_FALSE &&
        af2_en.shaderSharedFloat16AtomicAdd != VK_FALSE &&
        af2_en.shaderSharedFloat16AtomicMinMax != VK_FALSE;
    d->feats.image_int64_atomics              =
        ext_img_i64 && d->feats.shader_int64 && img_i64_en.shaderImageInt64Atomics != VK_FALSE;
    d->feats.a8_unorm_native                  = false;
    if (d->vk.get_pd_format_properties &&
        (d->feats.maintenance5 || d->vk_api_version >= VK_API_VERSION_1_4)) {
        VkFormatProperties a8fp;
        memset(&a8fp, 0, sizeof(a8fp));
        /* VK_FORMAT_A8_UNORM_KHR / VK_FORMAT_A8_UNORM = 1000470001 (Vulkan 1.4 / VK_KHR_maintenance5). */
        d->vk.get_pd_format_properties(d->pd, (VkFormat)1000470001, &a8fp);
        const VkFormatFeatureFlags a8_need =
            VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
        d->feats.a8_unorm_native = (a8fp.optimalTilingFeatures & a8_need) == a8_need;
    }
    d->feats.storage_image_ext_formats        = core10_en.shaderStorageImageExtendedFormats != VK_FALSE;
    d->feats.storage_image_read_without_format  = core10_en.shaderStorageImageReadWithoutFormat != VK_FALSE;
    d->feats.storage_image_write_without_format = core10_en.shaderStorageImageWriteWithoutFormat != VK_FALSE;
    d->feats.fragment_stores_and_atomics      = core10_en.fragmentStoresAndAtomics != VK_FALSE;
    d->feats.vertex_stores_and_atomics        = core10_en.vertexPipelineStoresAndAtomics != VK_FALSE;
    d->feats.tessellation                     = core10_en.tessellationShader != VK_FALSE &&
                                                d->props.limits.maxTessellationGenerationLevel >= 64u &&
                                                d->props.limits.maxTessellationPatchSize >= 32u;
    d->feats.dual_src_blend                   = core10_en.dualSrcBlend != VK_FALSE;
    d->feats.depth_clamp                      = core10_en.depthClamp != VK_FALSE;
    d->feats.fill_mode_non_solid              = core10_en.fillModeNonSolid != VK_FALSE;
    d->feats.multi_draw_indirect              = core10_en.multiDrawIndirect != VK_FALSE;
    d->feats.indirect_first_instance          = core10_en.drawIndirectFirstInstance != VK_FALSE;
    d->feats.sample_rate_shading              = core10_en.sampleRateShading != VK_FALSE;
    d->feats.shader_resource_residency        = core10_en.shaderResourceResidency != VK_FALSE;
    d->feats.sparse_binding                   = core10_en.sparseBinding != VK_FALSE && d->gfx_sparse_queue;
    d->feats.sparse_residency_buffer          = d->feats.sparse_binding && core10_en.sparseResidencyBuffer != VK_FALSE;
    d->feats.sparse_residency_image_2d        = d->feats.sparse_binding && core10_en.sparseResidencyImage2D != VK_FALSE;
    d->feats.sparse_residency_image_3d        = d->feats.sparse_binding && core10_en.sparseResidencyImage3D != VK_FALSE;
    d->feats.sparse_residency_2_samples       = d->feats.sparse_binding && core10_en.sparseResidency2Samples != VK_FALSE;
    d->feats.sparse_residency_4_samples       = d->feats.sparse_binding && core10_en.sparseResidency4Samples != VK_FALSE;
    d->feats.sparse_residency_8_samples       = d->feats.sparse_binding && core10_en.sparseResidency8Samples != VK_FALSE;
    d->feats.sparse_residency_16_samples      = d->feats.sparse_binding && core10_en.sparseResidency16Samples != VK_FALSE;
    d->feats.sparse_residency_aliased         = d->feats.sparse_binding && core10_en.sparseResidencyAliased != VK_FALSE;
    d->feats.non_uniform_sampled_images       = vk12_en.shaderSampledImageArrayNonUniformIndexing != VK_FALSE;
    d->feats.non_uniform_storage_images       = vk12_en.shaderStorageImageArrayNonUniformIndexing != VK_FALSE;
    d->feats.non_uniform_buffers              = vk12_en.shaderUniformBufferArrayNonUniformIndexing != VK_FALSE &&
                                                vk12_en.shaderStorageBufferArrayNonUniformIndexing != VK_FALSE;
    d->feats.uniform_texel_buffers            = vk12_en.runtimeDescriptorArray != VK_FALSE &&
                                                vk12_en.descriptorBindingPartiallyBound != VK_FALSE &&
                                                vk12_en.descriptorBindingUniformTexelBufferUpdateAfterBind != VK_FALSE &&
                                                vk12_en.shaderUniformTexelBufferArrayDynamicIndexing != VK_FALSE &&
                                                vk12_en.shaderUniformTexelBufferArrayNonUniformIndexing != VK_FALSE;
    d->feats.storage_texel_buffers            = vk12_en.runtimeDescriptorArray != VK_FALSE &&
                                                vk12_en.descriptorBindingPartiallyBound != VK_FALSE &&
                                                vk12_en.descriptorBindingStorageTexelBufferUpdateAfterBind != VK_FALSE &&
                                                vk12_en.shaderStorageTexelBufferArrayDynamicIndexing != VK_FALSE &&
                                                vk12_en.shaderStorageTexelBufferArrayNonUniformIndexing != VK_FALSE;
    d->feats.gpu_argument_tables              = vk12_en.runtimeDescriptorArray != VK_FALSE &&
                                                vk12_en.descriptorBindingVariableDescriptorCount != VK_FALSE &&
                                                vk12_en.descriptorBindingPartiallyBound != VK_FALSE &&
                                                vk12_en.descriptorBindingSampledImageUpdateAfterBind != VK_FALSE &&
                                                vk12_en.descriptorBindingStorageImageUpdateAfterBind != VK_FALSE &&
                                                d->feats.non_uniform_sampled_images &&
                                                d->feats.non_uniform_storage_images &&
                                                d->props.limits.maxBoundDescriptorSets >= 5u;
    d->feats.sampler_anisotropy               = core10_en.samplerAnisotropy != VK_FALSE;
    d->feats.sampler_mirror_clamp             = vk12_en.samplerMirrorClampToEdge != VK_FALSE;
    d->feats.garnet_swmmac                    = d->feats.cooperative_matrix && !is_ws;
    d->feats.dynamic_rendering                = vk13_en.dynamicRendering != VK_FALSE;
    d->feats.dynamic_rendering_local_read     = ext_dr_lr && dr_lr_en.dynamicRenderingLocalRead != VK_FALSE;
    d->feats.shader_object                    = ext_so && so_en.shaderObject != VK_FALSE;
    d->feats.descriptor_buffer                = ext_desc_buf && desc_buf_en.descriptorBuffer != VK_FALSE;
#ifdef VK_KHR_PIPELINE_BINARY_EXTENSION_NAME
    d->feats.pipeline_binary                  = ext_pbin && pbin_en.pipelineBinaries != VK_FALSE;
#endif

    /* Query VK_EXT_descriptor_buffer hardware sizes & alignments when negotiated. */
    if (d->feats.descriptor_buffer && d->vk.get_pd_properties2) {
        d->desc_buf_props.sType =
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT;
        d->desc_buf_props.pNext = NULL;
        VkPhysicalDeviceProperties2 p2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &d->desc_buf_props,
        };
        d->vk.get_pd_properties2(d->pd, &p2);
    }

    d->video_qfi[0] = video_plan.family[0];
    d->video_qfi[1] = video_plan.family[1];
    d->video_encode_rgb = (video_plan.family[1] != UINT32_MAX &&
                           video_plan.rgbEncode.videoEncodeRgbConversion != VK_FALSE);
    if (d->vk.get_device_queue) {
        d->vk.get_device_queue(d->dev, d->gfx_qfi, 0u, &d->gfx_q);
        d->vk.get_device_queue(d->dev, d->compute_qfi, 0u, &d->compute_q);
        d->vk.get_device_queue(d->dev, d->transfer_qfi, 0u, &d->transfer_q);
        for (uint32_t dir = 0u; dir < 2u; ++dir) {
            if (d->video_qfi[dir] != UINT32_MAX) {
                d->vk.get_device_queue(d->dev, d->video_qfi[dir], 0u, &d->video_q[dir]);
            }
        }
    }

    /* Create VkPipelineCache seeded from per-process cache (or read-only WS cold seed).
     * When the caller owns sentinel-guarded cache loading (defer_pipecache_load), skip
     * the disk read and cache creation here so the blob is loaded exactly once. */
    if (d->vk.create_pipeline_cache && !d->plat.defer_pipecache_load) {
        uint8_t *seed_blob = NULL;
        size_t seed_len = 0u;
        if (d->disk_cache_enabled) {
            if (d->cache_path[0])
                (void)gm_pipecache_load_blob(d, d->cache_path, &seed_blob, &seed_len);
            if (!seed_blob && !is_ws && d->seed_path[0])
                (void)gm_pipecache_load_blob(d, d->seed_path, &seed_blob, &seed_len);
        }
        VkPipelineCacheCreateInfo pcci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
            .initialDataSize = seed_len,
            .pInitialData = seed_blob,
        };
        (void)d->vk.create_pipeline_cache(d->dev, &pcci, NULL, &d->pc);
        free(seed_blob);
    }

    d->ok = true;
    gm_mesa_cache_env_restore(&env_guard, &d->plat);
    return VK_SUCCESS;
}

void gm_vk_device_close(gm_vk_device_t *d) {
    if (!d) return;
    if (d->ok && d->disk_cache_enabled && !gm_vk_is_quarantined(d))
        (void)gm_pipecache_flush_sync(d);
    for (uint32_t i = 0u; i < 3u; ++i) {
        /* The GPU may still signal a pending fence: leak it. */
        if (d->recovery_probe.fence[i] != VK_NULL_HANDLE && d->vk.destroy_fence &&
            (d->recovery_probe.pending & (1u << i)) == 0u)
            d->vk.destroy_fence(d->dev, d->recovery_probe.fence[i], NULL);
    }
    if (d->pc != VK_NULL_HANDLE && d->vk.destroy_pipeline_cache) {
        d->vk.destroy_pipeline_cache(d->dev, d->pc, NULL);
        d->pc = VK_NULL_HANDLE;
    }
    if (d->dev != VK_NULL_HANDLE && d->vk.destroy_device) {
        d->vk.destroy_device(d->dev, NULL);
        d->dev = VK_NULL_HANDLE;
    }
    if (d->inst != VK_NULL_HANDLE && d->vk.destroy_instance) {
        d->vk.destroy_instance(d->inst, NULL);
        d->inst = VK_NULL_HANDLE;
    }
    d->ok = false;
    gm_mutex_destroy(&d->transfer_q_mu);
    gm_mutex_destroy(&d->compute_q_mu);
    gm_mutex_destroy(&d->queue_mu);
    gm_mutex_destroy(&d->init_mu);
}

uint64_t gm_vk_note_hic_host_write(gm_vk_device_t *d) {
    if (!d) return 0ull;
    return atomic_fetch_add_explicit(&d->hic_host_write_gen, 1ull, memory_order_acq_rel) + 1ull;
}

bool gm_vk_cmd_emit_hic_gl2_barrier(const gm_vk_device_t *d,
                                    VkCommandBuffer cmd,
                                    bool is_compute_queue) {
    if (!d || !d->ok || cmd == VK_NULL_HANDLE) return false;
    /* Emit a global memory barrier (image == NULL) with HOST_WRITE | TRANSFER_WRITE so
     * RADV GFX12 does not elide GL2 invalidation under radv_image_is_l2_coherent() or
     * radv_gfx12_barrier_can_skip_src_l2_flush(). Keep compute-queue stages strictly
     * compute/transfer-legal. */
    if (d->feats.synchronization2 && d->vk.cmd_pipeline_barrier2) {
        VkMemoryBarrier2 mb2 = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            .srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = is_compute_queue
                ? (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT)
                : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = is_compute_queue
                ? (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
                   VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT)
                : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT),
        };
        VkDependencyInfo dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &mb2,
        };
        d->vk.cmd_pipeline_barrier2(cmd, &dep);
        return true;
    }
    if (d->vk.cmd_pipeline_barrier) {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_HOST_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = is_compute_queue
                ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                   VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT)
                : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT),
        };
        const VkPipelineStageFlags src_stage =
            VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        const VkPipelineStageFlags dst_stage = is_compute_queue
            ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
            : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        d->vk.cmd_pipeline_barrier(cmd, src_stage, dst_stage, 0u,
                                   1u, &mb, 0u, NULL, 0u, NULL);
        return true;
    }
    return false;
}

bool gm_vk_cmd_sync_hic_host_writes(gm_vk_device_t *d,
                                    VkCommandBuffer cmd,
                                    bool is_compute_queue,
                                    uint64_t *out_synced_gen) {
    if (out_synced_gen) *out_synced_gen = 0ull;
    if (!d || !d->ok || cmd == VK_NULL_HANDLE) return false;
    const uint32_t q_idx = is_compute_queue ? 1u : 0u;
    const uint64_t write_gen = atomic_load_explicit(&d->hic_host_write_gen, memory_order_acquire);
    const uint64_t synced_gen = atomic_load_explicit(&d->hic_host_synced_gen[q_idx], memory_order_acquire);
    if (write_gen == 0ull || write_gen <= synced_gen) return false;
    if (!gm_vk_cmd_emit_hic_gl2_barrier(d, cmd, is_compute_queue)) return false;
    if (out_synced_gen) *out_synced_gen = write_gen;
    return true;
}

void gm_vk_complete_hic_host_sync(gm_vk_device_t *d,
                                  bool is_compute_queue,
                                  uint64_t synced_gen) {
    if (!d || synced_gen == 0ull) return;
    const uint32_t q_idx = is_compute_queue ? 1u : 0u;
    uint64_t cur = atomic_load_explicit(&d->hic_host_synced_gen[q_idx], memory_order_acquire);
    while (cur < synced_gen) {
        if (atomic_compare_exchange_weak_explicit(
                &d->hic_host_synced_gen[q_idx], &cur, synced_gen,
                memory_order_acq_rel, memory_order_acquire)) {
            break;
        }
    }
}
