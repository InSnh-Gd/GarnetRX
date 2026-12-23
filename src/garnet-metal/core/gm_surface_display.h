/*
 * gm_surface_display.h - IOSurface import cache, linear VkImage reuse cache,
 * WindowServer OPTIMAL hi-pool VRAM surface cache (GFX12 DCC format lists, Class 2
 * admission, capture exclusion, 50 ms idle flush), alias detector, ledger, CRC32,
 * and unified DisplayPipe ioaccel_vram / fallback publication policy.
 */
#ifndef GARNET_METAL_CORE_GM_SURFACE_DISPLAY_H
#define GARNET_METAL_CORE_GM_SURFACE_DISPLAY_H

#include "gm_memory_pool.h"
#include "gm_texture_format.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_IMPCACHE_WS_CAP          128u
#define GM_IMPCACHE_APP_CAP         128u
#define GM_IMPCACHE_WS_MIN_BYTE_CAP  (256ull << 20)
#define GM_IMPCACHE_WS_MAX_BYTE_CAP  (1024ull << 20)
#define GM_IMPCACHE_APP_MIN_BYTE_CAP (128ull << 20)
#define GM_IMPCACHE_APP_MAX_BYTE_CAP (512ull << 20)
#define GM_IMPCACHE_WS_BYTE_CAP      GM_IMPCACHE_WS_MIN_BYTE_CAP
#define GM_IMPCACHE_APP_BYTE_CAP     GM_IMPCACHE_APP_MIN_BYTE_CAP
#define GM_IMPCACHE_IDLE_NS          UINT64_C(2000000000)

#define GM_VS_CACHE_CAP                 64u
#define GM_VS_CLASS2_MIN_DIM            256u
#define GM_VS_CLASS2_WRITES_ADMIT       2u
#define GM_VS_IDLE_FLUSH_NS             UINT64_C(50000000)   /* 50 ms idle writeback */
#define GM_VS_CAPTURE_ACTIVE_WINDOW_NS  UINT64_C(5000000000) /* 5 s Screen Sharing / capture readback window */
#define GM_VS_CLASS2_CAP_NORMAL_BYTES   (512ull << 20)       /* 512 MiB normal pressure ceiling (fits 4K FP16 HDRProcessor + SkyLight surfaces) */
#define GM_VS_CLASS2_CAP_WARN_BYTES     (96ull << 20)        /* 96 MiB warn pressure ceiling */
#define GM_VS_CLASS2_CAP_CRITICAL_BYTES UINT64_C(0)          /* 0 MiB critical pressure ceiling */

#define GM_LEDGER_MAX_ENTRIES       256u
#define GM_ALIAS_MAX_ENTRIES        128u

/* ---- CRC32 (IEEE 802.3 polynomial 0xEDB88320) ---- */
uint32_t gm_crc32_update(uint32_t crc, const void *data, size_t len);
uint32_t gm_crc32(const void *data, size_t len);

/* Row-sampled frame CRC signature for surface diff telemetry. */
uint32_t gm_surface_row_crc(const uint8_t *base, uint32_t width, uint32_t height,
                            uint32_t bpp, size_t bytes_per_row, uint32_t sample_rows);

/* ---- IOSurface Import & Linear VkImage Reuse Cache ---- */
typedef struct {
    uint32_t  iosurface_id;
    uint32_t  width;
    uint32_t  height;
    uint32_t  mtl_fmt;
    uint32_t  bytes_per_row;
    uint32_t  plane;
    uintptr_t host_base;
} gm_imp_key_t;

typedef struct {
    gm_imp_key_t    key;
    VkDeviceMemory  mem;
    VkImage         linear_img;
    void           *owner;
    void          (*release_owner)(void *);
    uint64_t        bytes;
    bool            inited;
    uint32_t        refcnt;
    uint64_t        last_used_ns;
    bool            occupied;
} gm_imp_entry_t;

typedef struct {
    gm_vk_device_t *vkd;
    gm_mutex_t      mu;       /* Rank 4 (CACHE) */
    uint32_t        cap;
    uint32_t        count;
    uint64_t        byte_cap;
    uint64_t        cached_bytes;
    uint64_t        hits;
    uint64_t        misses;
    uint64_t        evictions;
    uint32_t        fault_inject_every;
    uint32_t        import_calls;
    gm_imp_entry_t *entries;
} gm_impcache_t;

/* VRAM-scaled IOSurface import cache byte budget:
 * WindowServer = clamp(vram_pool / 16, 256 MiB, 1024 MiB)
 * App          = clamp(vram_pool / 32, 128 MiB,  512 MiB) */
static inline uint64_t gm_impcache_byte_cap_for_vram(uint64_t vram_pool_bytes, bool is_ws) {
    const uint64_t min_cap = is_ws ? GM_IMPCACHE_WS_MIN_BYTE_CAP : GM_IMPCACHE_APP_MIN_BYTE_CAP;
    const uint64_t max_cap = is_ws ? GM_IMPCACHE_WS_MAX_BYTE_CAP : GM_IMPCACHE_APP_MAX_BYTE_CAP;
    const uint64_t scaled = is_ws ? (vram_pool_bytes / 16ull) : (vram_pool_bytes / 32ull);
    if (scaled < min_cap) return min_cap;
    if (scaled > max_cap) return max_cap;
    return scaled;
}

void gm_impcache_init(gm_impcache_t *c, gm_vk_device_t *vkd, bool is_ws, uint32_t fault_every);
void gm_impcache_resize_budget(gm_impcache_t *c, uint64_t vram_pool_bytes, bool is_ws);
void gm_impcache_destroy(gm_impcache_t *c);
bool gm_impcache_lookup(gm_impcache_t *c, const gm_imp_key_t *key, uint64_t now_ns,
                        VkDeviceMemory *out_mem, VkImage *out_img, bool *out_inited);
bool gm_impcache_insert_sized(gm_impcache_t *c, const gm_imp_key_t *key,
                              VkDeviceMemory mem, VkImage linear_img,
                              void *owner, void (*release_owner)(void *),
                              uint64_t alloc_bytes, uint64_t now_ns);
bool gm_impcache_insert(gm_impcache_t *c, const gm_imp_key_t *key,
                        VkDeviceMemory mem, VkImage linear_img,
                        void *owner, void (*release_owner)(void *), uint64_t now_ns);
void gm_impcache_mark_inited(gm_impcache_t *c, VkDeviceMemory mem);
void gm_impcache_unref(gm_impcache_t *c, VkDeviceMemory mem, uint64_t now_ns);
uint32_t gm_impcache_evict_idle(gm_impcache_t *c, uint64_t now_ns);

/* ---- WindowServer OPTIMAL Hi-Pool VRAM Surface Cache ---- */

typedef struct {
    uint64_t        vs_id;
    uint32_t        iosurface_id;
    uint32_t        width;
    uint32_t        height;
    uint32_t        mtl_fmt;
    VkImage         opt_img;
    VkImageLayout   last_layout;
    uint32_t        last_ios_seed;
    bool            ios_seed_valid;
    gm_mem_alloc_t  vram_mem;
    uint32_t           observed_writes;
    bool               admitted;
    bool               dirty_for_ios;
    bool               needs_read_barrier;
    bool               last_writer_was_gfx_att;
    uint64_t           write_gen;
    bool               has_storage;
    VkImageUsageFlags  vk_usage;
    VkImageCreateFlags image_flags;
    bool               is_class2;
    uint64_t           vram_bytes;
    uint64_t           last_write_ns;
    uint32_t           refcnt;
    bool               occupied;
    /* Optional retained IOSurface owner (prevents kernel IOSurfaceID reuse while cached). */
    void           *ios_owner;
    void          (*ios_release)(void *);
} gm_vram_surf_entry_t;

typedef struct {
    gm_vk_device_t      *vkd;
    gm_memory_pool_t    *pool;
    gm_mutex_t           surface_mu;     /* Rank 3 (always acquired BEFORE pool_mu Rank 5) */
    bool                 enabled;
    bool                 is_ws;
    uint64_t             next_id;
    gm_vram_surf_entry_t entries[GM_VS_CACHE_CAP];
    uint64_t             flushes_completed;
    uint64_t             capture_exclusions;
    uint32_t             vram_pressure_level;
    uint64_t             class2_vram_bytes;
    uint64_t             class2_cap_normal;
    uint64_t             class2_cap_warn;
    uint64_t             class2_cap_critical;
    uint64_t             last_submit_ns;
    uint64_t             quiesce_deferrals;
} gm_vram_surf_cache_t;

void gm_vs_cache_init(gm_vram_surf_cache_t *vc, gm_vk_device_t *vkd,
                      gm_memory_pool_t *pool, bool is_ws, bool kill_flag);
void gm_vs_cache_destroy(gm_vram_surf_cache_t *vc);

/* Exclude screen-capture / readback callers from staying resident in OPTIMAL VRAM. */
bool gm_vs_caller_is_capture(const char *caller_sym);

/* Class 2 owns a private OPTIMAL VRAM copy for single-plane WindowServer intermediates;
 * multi-plane (e.g. 420v/420f YCbCr) IOSurfaces are cross-process media/capture surfaces
 * and must stay on staging writeback so plane 0 and plane 1 never split-brain. */
static inline bool gm_vs_plane_allowed(uint32_t plane, uint32_t plane_count) {
    if (plane != 0u) return false;
    return plane_count <= 1u; /* 0 and 1 both denote single-plane IOSurfaces */
}

/* ---- Refcounted LRU Cache for Imported Producer GPU Timeline Fences ---- */
#define GM_SHADOW_FENCE_CACHE_CAP 32u

typedef int  (*gm_shadow_fence_import_fn)(void *ctx, uint64_t export_token, VkSemaphore *out_sem);
typedef void (*gm_shadow_fence_destroy_fn)(void *ctx, VkSemaphore sem);

typedef struct {
    bool        occupied;
    uint64_t    export_token;
    VkSemaphore sem;
    uint64_t    last_use;
    uint32_t    refcnt;
} gm_shadow_fence_slot_t;

typedef struct gm_shadow_fence_cache gm_shadow_fence_cache_t;

typedef struct gm_shadow_fence_reap {
    uint64_t                     export_token;
    VkSemaphore                  sem;
    bool                         canceled;
    gm_shadow_fence_cache_t     *cache;
    struct gm_shadow_fence_reap *next;
} gm_shadow_fence_reap_t;

struct gm_shadow_fence_cache {
    gm_memory_pool_t          *pool;
    void                      *cb_ctx;
    gm_shadow_fence_import_fn  import_fn;
    gm_shadow_fence_destroy_fn destroy_fn;
    pthread_mutex_t            import_mu;
    pthread_mutex_t            cache_mu;
    gm_shadow_fence_slot_t     slots[GM_SHADOW_FENCE_CACHE_CAP];
    uint64_t                   clock;
    gm_shadow_fence_reap_t    *pending_reap;
};

void        gm_shadow_fence_cache_init(gm_shadow_fence_cache_t *c,
                                       gm_memory_pool_t *pool,
                                       void *cb_ctx,
                                       gm_shadow_fence_import_fn import_fn,
                                       gm_shadow_fence_destroy_fn destroy_fn);
void        gm_shadow_fence_cache_destroy(gm_shadow_fence_cache_t *c);
VkSemaphore gm_shadow_fence_cache_acquire(gm_shadow_fence_cache_t *c, uint64_t export_token);
void        gm_shadow_fence_cache_release(gm_shadow_fence_cache_t *c, uint64_t export_token);

void gm_vs_cache_set_vram_pressure(gm_vram_surf_cache_t *vc, uint32_t pressure_level);
uint64_t gm_vs_cache_class2_active_cap(const gm_vram_surf_cache_t *vc);
bool gm_vs_cache_class2_over_cap(gm_vram_surf_cache_t *vc);
uint32_t gm_vs_cache_evict_class2_for_pressure(gm_vram_surf_cache_t *vc,
                                               bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                               void *flush_ctx);

/* Record latest WindowServer compositor submit timestamp for 50 ms idle-flush quiescence. */
void gm_vs_cache_note_submit(gm_vram_surf_cache_t *vc, uint64_t submit_ns);

/* Observe write & promote recurring Class 2 WindowServer surfaces with GFX12 DCC format list. */
VkResult gm_vs_cache_observe_and_bind(gm_vram_surf_cache_t *vc,
                                      uint32_t iosurface_id,
                                      uint32_t width, uint32_t height,
                                      uint32_t mtl_fmt,
                                      const char *caller_sym,
                                      uint64_t now_ns,
                                      VkImage *out_img,
                                      uint64_t *out_vs_id);
VkResult gm_vs_cache_observe_and_bind_owned(gm_vram_surf_cache_t *vc,
                                            uint32_t iosurface_id,
                                            uint32_t width, uint32_t height,
                                            uint32_t mtl_fmt,
                                            const char *caller_sym,
                                            uint64_t now_ns,
                                            void *ios_owner,
                                            void (*ios_release)(void *),
                                            VkImage *out_img,
                                            uint64_t *out_vs_id);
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
                                               bool *out_has_storage);

/* Bind or immediately admit a Class 1 WindowServer display surface into persistent VRAM. */
VkResult gm_vs_cache_bind_display(gm_vram_surf_cache_t *vc,
                                  uint32_t iosurface_id,
                                  uint32_t width, uint32_t height,
                                  uint32_t mtl_fmt,
                                  uint64_t now_ns,
                                  VkImage *out_img,
                                  uint64_t *out_vs_id,
                                  bool *out_is_new,
                                  VkImageLayout *out_layout);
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
                                        VkImageLayout *out_layout);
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
                                           bool *out_has_storage);
/* Lookup an already-resident VRAM surface without allocating (for read-only WS wraps). */
bool gm_vs_cache_lookup_existing(gm_vram_surf_cache_t *vc,
                                 uint32_t iosurface_id,
                                 uint32_t width, uint32_t height,
                                 uint32_t mtl_fmt,
                                 VkImage *out_img,
                                 uint64_t *out_vs_id,
                                 VkImageLayout *out_layout,
                                 uint32_t *out_ios_seed,
                                 bool *out_seed_valid);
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
                                    uint64_t *out_write_gen);
void gm_vs_cache_clear_read_barrier(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint64_t seen_write_gen);
void gm_vs_cache_set_layout(gm_vram_surf_cache_t *vc, uint64_t vs_id, VkImageLayout layout);
VkImageLayout gm_vs_cache_get_layout(gm_vram_surf_cache_t *vc, uint64_t vs_id);
uint64_t gm_vs_cache_note_write(gm_vram_surf_cache_t *vc, uint64_t vs_id, bool is_gfx_att);
void gm_vs_cache_set_last_writer_gfx_att(gm_vram_surf_cache_t *vc, uint64_t vs_id, bool is_gfx_att);
bool gm_vs_cache_sync_state(gm_vram_surf_cache_t *vc, uint64_t vs_id,
                            VkImageLayout *out_layout,
                            uint64_t *out_write_gen,
                            bool *out_last_writer_gfx_att);
uint64_t gm_vs_cache_note_barrier(gm_vram_surf_cache_t *vc, uint64_t vs_id,
                                  VkImageLayout layout, bool clear_gfx_att);
bool gm_vs_cache_seed_matches(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint32_t ios_seed);
void gm_vs_cache_set_seed(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint32_t ios_seed, bool mark_dirty, uint64_t now_ns);
/* Flush callbacks return false when the write-back failed and must be retried: the entry then
 * stays dirty, as it does when it is written again while the callback runs. */
bool gm_vs_cache_flush_one(gm_vram_surf_cache_t *vc, uint64_t vs_id,
                           bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                           void *ctx);
uint32_t gm_vs_cache_flush_iosurface(gm_vram_surf_cache_t *vc, uint32_t iosurface_id,
                                     bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                     void *ctx);

void gm_vs_cache_put(gm_vram_surf_cache_t *vc, uint64_t vs_id);
void gm_vs_cache_mark_dirty(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint64_t now_ns);
uint32_t gm_vs_cache_flush_idle(gm_vram_surf_cache_t *vc, uint64_t now_ns,
                                bool (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                void *ctx);

/* ---- IOSurface Byte-Range Alias Detector ---- */
typedef struct {
    uintptr_t tex_handle;
    uint32_t  iosurface_id;
    uint64_t  offset;
    uint64_t  length;
    bool      dirty;
    bool      active;
} gm_alias_binding_t;

typedef struct {
    bool               enabled;
    gm_alias_binding_t items[GM_ALIAS_MAX_ENTRIES];
    uint32_t           count;
} gm_ioalias_t;

void     gm_ioalias_init(gm_ioalias_t *a, bool enabled);
bool     gm_ioalias_register(gm_ioalias_t *a, uintptr_t tex, uint32_t sid,
                             uint64_t offset, uint64_t length);
void     gm_ioalias_unregister(gm_ioalias_t *a, uintptr_t tex);
bool     gm_ioalias_overlaps(const gm_ioalias_t *a, uintptr_t tex_a, uintptr_t tex_b);
uint32_t gm_ioalias_mark_overlapping_dirty(gm_ioalias_t *a, uintptr_t writer_tex);

/* ---- Resource Ledger ---- */
typedef struct {
    uint64_t resource_id;
    uint32_t kind;
    uint64_t bytes;
    uint32_t active_uses;
    uint64_t touch_count;
    bool     occupied;
} gm_ledger_entry_t;

typedef struct {
    gm_ledger_entry_t entries[GM_LEDGER_MAX_ENTRIES];
    uint32_t          count;
    uint64_t          total_releases;
} gm_ledger_t;

void gm_ledger_init(gm_ledger_t *l);
bool gm_ledger_insert(gm_ledger_t *l, uint64_t id, uint32_t kind, uint64_t bytes);
bool gm_ledger_touch(gm_ledger_t *l, uint64_t id);
bool gm_ledger_untouch(gm_ledger_t *l, uint64_t id);
bool gm_ledger_remove(gm_ledger_t *l, uint64_t id);
const gm_ledger_entry_t *gm_ledger_find(const gm_ledger_t *l, uint64_t id);

/* ---- Rectangle Helpers & DisplayPipe Publication Policy ---- */
typedef struct {
    int32_t x, y, w, h;
} gm_rect_t;

gm_rect_t gm_rect_union(gm_rect_t a, gm_rect_t b);
gm_rect_t gm_rect_clamp(gm_rect_t r, int32_t max_w, int32_t max_h);

/* Metal treats MTLTextureUsageUnknown (0) as allowing RenderTarget/ShaderWrite. */
static inline bool gm_mtl_usage_allows_rt(uint32_t mtl_usage) {
    return mtl_usage == 0u || (mtl_usage & 4u /* MTLTextureUsageRenderTarget */) != 0u;
}

static inline bool gm_mtl_usage_allows_write(uint32_t mtl_usage) {
    return mtl_usage == 0u ||
           (mtl_usage & (4u /* MTLTextureUsageRenderTarget */ |
                         2u /* MTLTextureUsageShaderWrite */)) != 0u;
}

/* Choose whether an IOSurface texture wrap should take shared-VRAM ioaccel_vram
 * (GarnetSharedVramBo) instead of standin (g_vsCache / host_import).
 * Preserve backing affinity whenever the IOSurfaceID is already resident in g_vsCache
 * so two wraps of the same IOSurfaceID never split-brain across allocations. */
static inline bool gm_iosurface_prefer_ioaccel_vram(bool in_vs_cache,
                                                    bool in_ioaccel_vram_cache) {
    if (in_vs_cache) return false;
    (void)in_ioaccel_vram_cache;
    return true;
}

/* Per-CB WindowServer DisplayPipe completion-sync decision: returns true only when
 * the CB wrote a fallback non-ioaccel_vram DisplaySurface requiring DRAM flush before
 * DisplayPipe reads it. Unified ioaccel_vram display surfaces synchronize via GPU timelines. */
static inline bool gm_cb_needs_display_pipe_sync(bool is_ws,
                                                 bool has_non_ioaccel_disp) {
    return is_ws && has_non_ioaccel_disp;
}

/* Imported host-memory buffer-backed linear texture policy: default ON unless
 * GARNET_NO_BUF_TEX_LINEAR_IMPORTED=1 is explicitly set. */
static inline bool gm_buf_tex_linear_imported_policy_enabled(const char *no_imported_env) {
    return !(no_imported_env != NULL && no_imported_env[0] == '1' && no_imported_env[1] == '\0');
}

/* Whether an IOSurface GPU write requires legacy DRAM staging & synchronous completion sync.
 * Shared-VRAM IOAccelResource2 surfaces synchronize across processes via 64-bit GPU timeline
 * semaphores and kernel SDMA pageon/pageoff, so they bypass legacy staging when a GPU timeline
 * is available (failing closed to synchronous completion if no timeline exists). */
static inline bool gm_cb_iosurface_write_needs_staging_sync(bool is_vs_owned,
                                                            bool is_ioaccel_shared_vram,
                                                            bool has_gpu_timeline) {
    if (is_vs_owned) return false;
    if (is_ioaccel_shared_vram) return !has_gpu_timeline;
    return true;
}

/* Whether waitUntilScheduled must block until GPU completion instead of returning on submit. */
static inline bool gm_cb_wait_scheduled_needs_completion(bool has_ios_handoff,
                                                         bool schedule_after_publish,
                                                         bool allow_ws_async_sched,
                                                         bool only_ioaccel_shared_vram_published) {
    if (has_ios_handoff) return true;
    if (!schedule_after_publish) return false;
    if (only_ioaccel_shared_vram_published) return false;
    return !allow_ws_async_sched;
}

/* Extended waitUntilScheduled completion-sync policy:
 * - GARNET_SYNC_WAIT_SCHEDULED=1 (force_sync_env) forces completion wait for triage.
 * - Real non-ioaccel_vram (host_import CPU staging) handoffs, unsubmitted event segments,
 *   un-run scheduledHandlers, or unsubmitted ioaccel_vram publishes require completion
 *   + CPU publish before returning.
 * - Pure ioaccel_vram CBs published with a GPU timeline syncobj (!has_non_ioaccel_ios_write
 *   && ioaccel_shared_writes_published && !has_unsubmitted_event_segments && !has_sched_handlers)
 *   return once submitted, scheduledHandlers finish, and status reaches Scheduled. */
static inline bool gm_cb_wait_scheduled_needs_completion_ex(bool force_sync_env,
                                                            bool has_ios_handoff,
                                                            bool schedule_after_publish,
                                                            bool allow_ws_async_sched,
                                                            bool has_non_ioaccel_ios_write,
                                                            bool has_ioaccel_writes,
                                                            bool ioaccel_shared_writes_published,
                                                            bool has_unsubmitted_event_segments,
                                                            bool has_sched_handlers) {
    if (force_sync_env) return true;
    if (has_ios_handoff) return true;
    if (has_unsubmitted_event_segments || has_sched_handlers) return true;
    if (has_ioaccel_writes && !ioaccel_shared_writes_published) return true;
    if (has_non_ioaccel_ios_write && !allow_ws_async_sched) return true;
    const bool only_ioaccel_published =
        ioaccel_shared_writes_published && !has_non_ioaccel_ios_write;
    if (only_ioaccel_published) return false;
    return gm_cb_wait_scheduled_needs_completion(
        has_ios_handoff, schedule_after_publish, allow_ws_async_sched, only_ioaccel_published);
}

/* Returns true for processes whose cross-process IOSurface presentation assumes
 * drawn-first synchronous completion inside waitUntilScheduled (e.g. SimMetalHost). */
static inline bool gm_cb_proc_requires_drawn_first_sched(const char *progname) {
    if (!progname || !progname[0]) return false;
    const char *base = progname;
    for (const char *p = progname; *p; ++p) {
        if (*p == '/') base = p + 1;
    }
    return strcmp(base, "SimMetalHost") == 0;
}

/* Resolves forced completion-wait policy for waitUntilScheduled:
 * GARNET_SYNC_WAIT_SCHEDULED=0 disables forced sync (kill-switch), =1 forces sync
 * for any process, and unset enables drawn-first sync for SimMetalHost. */
static inline bool gm_cb_sync_wait_sched_policy(const char *progname, const char *sync_env) {
    if (sync_env && sync_env[0] == '0' && sync_env[1] == '\0') return false;
    if (sync_env && sync_env[0] == '1' && sync_env[1] == '\0') return true;
    return gm_cb_proc_requires_drawn_first_sched(progname);
}

/* Whether periodic idle VRAM->DRAM readback should run: shared-VRAM IOAccelResource2 surfaces
 * never enroll (IOSurfaceLock triggers kernel pageoff on demand); WindowServer OPTIMAL+DCC
 * display surfaces flush to DRAM only when capture/Screen Sharing or explicit readback is active. */
static inline bool gm_vs_idle_flush_should_run(bool is_ioaccel_shared_vram,
                                               bool capture_active,
                                               bool explicit_readback) {
    if (is_ioaccel_shared_vram) return false;
    return capture_active || explicit_readback;
}

/* Returns true when an IOAccelResource2 sync_seed observed an external GPU or CPU write
 * (SDMA pageon completed, synced IOSurface seed changed, or remote timeline fence changed),
 * requiring consumer L2 invalidation / layout barrier while keeping unchanged read-after-read free. */
static inline bool gm_ioaccel_sync_did_external_write(bool did_pageon,
                                                      uint32_t prev_seed,
                                                      uint32_t synced_seed,
                                                      uint64_t prev_token,
                                                      uint64_t prev_val,
                                                      uint64_t out_token,
                                                      uint64_t out_val) {
    if (did_pageon) return true;
    if (synced_seed != prev_seed) return true;
    if (out_token != 0ull && out_val != 0ull &&
        (out_token != prev_token || out_val != prev_val)) {
        return true;
    }
    return false;
}

/* Kernel RDNA4N_IOACCEL_IMPORT_F_WRITABLE decision: only eager-clear cross-process
 * PureVramRecyclePool owner_uid when the descriptor advertises shader/render-target writes
 * (or MTLTextureUsageUnknown == 0), so WindowServer sampling an app's ShaderRead IOSurface
 * keeps same-task live-resize recycling intact. */
static inline bool gm_ioaccel_vram_import_kernel_writable(uint32_t mtl_usage) {
    /* MTLTextureUsageUnknown = 0, ShaderWrite = 1<<1, RenderTarget = 1<<2 */
    return (mtl_usage == 0u) || ((mtl_usage & ((1u << 1) | (1u << 2))) != 0u);
}

/* RADV GPU PTE AMDGPU_VM_PAGE_WRITEABLE decision for imported ioaccel_vram BOs:
 * Metal MTLBlitCommandEncoder (copyFromBuffer:toTexture:, copyFromTexture:toTexture:,
 * generateMipmapsForTexture:) is always valid on any MTLTexture regardless of MTLTextureUsage,
 * matching VK_IMAGE_USAGE_TRANSFER_DST_BIT on the linear VkImage. Mapping the PTE read-only for
 * MTLTextureUsageShaderRead causes GFX12 UTCL2 prot=0x04 rw=1 faults on blit uploads. */
static inline bool gm_ioaccel_vram_import_gpu_writable(uint32_t mtl_usage) {
    (void)mtl_usage;
    return true;
}

/* GFX12 / DCN 4.01 ioaccel_vram swizzle modes (matches DML 2.1 and drm_fourcc.h). */
#define GM_IOACCEL_SWIZZLE_LINEAR    0u
#define GM_IOACCEL_SWIZZLE_64KB_2D   3u
#define GM_IOACCEL_DCC_BLK_64B       0u
#define GM_IOACCEL_DCC_BLK_128B      1u
#define GM_IOACCEL_DCC_BLK_256B      2u

/* Canonical AMD GFX12 DRM format modifiers (drm_fourcc.h):
 *   DRM_FORMAT_MOD_VENDOR_AMD (0x02) << 56 | DCC_MAX_COMPRESSED_BLOCK << 18 |
 *   DCC << 13 | TILE << 8 | TILE_VERSION (5 = GFX12). */
#define GM_DRM_MOD_LINEAR                     UINT64_C(0)
#define GM_DRM_MOD_AMD_GFX12_64K_2D           ((UINT64_C(0x02) << 56) | (UINT64_C(3) << 8) | UINT64_C(5))
#define GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_128B  (GM_DRM_MOD_AMD_GFX12_64K_2D | (UINT64_C(1) << 13) | (UINT64_C(1) << 18))
#define GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_256B  (GM_DRM_MOD_AMD_GFX12_64K_2D | (UINT64_C(1) << 13) | (UINT64_C(2) << 18))

/* Compatible ABI 2.2 import flags and packed status/swizzle/DCC decoding masks
 * (kept in sync with src/garnet/src/GarnetNativeABI.h). */
#ifndef RDNA4N_IOACCEL_IMPORT_F_ALLOW_TILED_64K_2D
#define RDNA4N_IOACCEL_IMPORT_F_ALLOW_TILED_64K_2D (1u << 2)
#endif
#ifndef RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_64K_2D
#define RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_64K_2D   (1u << 3)
#endif
#ifndef RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_128B
#define RDNA4N_IOACCEL_IMPORT_F_ALLOW_DCC_128B     (1u << 4)
#endif
#ifndef RDNA4N_IOACCEL_STATUS_CODE_MASK
#define RDNA4N_IOACCEL_STATUS_CODE_MASK    0x0000FFFFu
#endif
#ifndef RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT
#define RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT 16u
#endif
#ifndef RDNA4N_IOACCEL_STATUS_SWIZZLE_MASK
#define RDNA4N_IOACCEL_STATUS_SWIZZLE_MASK  0x7u
#endif
#ifndef RDNA4N_IOACCEL_STATUS_DCC_BIT
#define RDNA4N_IOACCEL_STATUS_DCC_BIT           (1u << 19)
#endif
#ifndef RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_SHIFT
#define RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_SHIFT 20u
#endif
#ifndef RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_MASK
#define RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_MASK  0x3u
#endif
#ifndef RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT
#define RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT   (1u << 22)
#endif

/* Default-ON 2D tiled ioaccel_vram scanout unless GARNET_TILED_SCANOUT=0 is set. */
static inline bool gm_ioaccel_tiled_scanout_env_enabled(const char *env_val) {
    return !(env_val && env_val[0] == '0' && env_val[1] == '\0');
}

/* Default-ON GFX12 Inline DCC ioaccel_vram scanout unless GARNET_DCC_SCANOUT=0 is set. */
static inline bool gm_ioaccel_dcc_scanout_env_enabled(const char *env_val) {
    return !(env_val && env_val[0] == '0' && env_val[1] == '\0');
}

/* GFX12 SW_64KB_2D tile pitch/height alignment in pixels (matches Mesa ac_surface.c). */
static inline bool gm_gfx12_64k_2d_tile_align(uint32_t bpe,
                                              uint32_t *out_w_align,
                                              uint32_t *out_h_align) {
    uint32_t wa = 0u, ha = 0u;
    switch (bpe) {
        case 1u:  wa = 256u; ha = 256u; break;
        case 2u:  wa = 256u; ha = 128u; break;
        case 4u:  wa = 128u; ha = 128u; break;
        case 8u:  wa = 128u; ha =  64u; break;
        case 16u: wa =  64u; ha =  64u; break;
        default: return false;
    }
    if (out_w_align) *out_w_align = wa;
    if (out_h_align) *out_h_align = ha;
    return true;
}

/* Compute exact GFX12 SW_64KB_2D pitch (bytes), aligned height (px), and minimum BO size. */
static inline bool gm_gfx12_64k_2d_layout(uint32_t width,
                                          uint32_t height,
                                          uint32_t bpe,
                                          uint32_t *out_pitch_bytes,
                                          uint32_t *out_aligned_height,
                                          uint64_t *out_min_bytes) {
    uint32_t wa = 0u, ha = 0u;
    if (width == 0u || height == 0u || !gm_gfx12_64k_2d_tile_align(bpe, &wa, &ha)) {
        return false;
    }
    if (width > UINT32_MAX - (wa - 1u) || height > UINT32_MAX - (ha - 1u)) {
        return false;
    }
    const uint32_t pitch_px = (width + (wa - 1u)) & ~(wa - 1u);
    const uint32_t aligned_h = (height + (ha - 1u)) & ~(ha - 1u);
    const uint64_t pitch_bytes = (uint64_t)pitch_px * (uint64_t)bpe;
    if (pitch_bytes == 0ull || pitch_bytes > UINT32_MAX) return false;
    const uint64_t total_bytes = pitch_bytes * (uint64_t)aligned_h;
    if (total_bytes / (uint64_t)aligned_h != pitch_bytes) return false;
    if (out_pitch_bytes) *out_pitch_bytes = (uint32_t)pitch_bytes;
    if (out_aligned_height) *out_aligned_height = aligned_h;
    if (out_min_bytes) *out_min_bytes = total_bytes;
    return true;
}

static inline uint32_t gm_ioaccel_import_status_code(uint32_t raw_status) {
    return raw_status & RDNA4N_IOACCEL_STATUS_CODE_MASK;
}

static inline uint32_t gm_ioaccel_import_status_swizzle(uint32_t raw_status) {
    return (raw_status >> RDNA4N_IOACCEL_STATUS_SWIZZLE_SHIFT) & RDNA4N_IOACCEL_STATUS_SWIZZLE_MASK;
}

static inline bool gm_ioaccel_import_status_dcc(uint32_t raw_status) {
    return (raw_status & RDNA4N_IOACCEL_STATUS_DCC_BIT) != 0u;
}

static inline uint32_t gm_ioaccel_import_status_dcc_max_blk(uint32_t raw_status) {
    return (raw_status >> RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_SHIFT) & RDNA4N_IOACCEL_STATUS_DCC_MAX_BLK_MASK;
}

static inline bool gm_ioaccel_import_status_pageon_done(uint32_t raw_status) {
    return (raw_status & RDNA4N_IOACCEL_STATUS_PAGEON_DONE_BIT) != 0u;
}

/* Validate kernel-returned RDNA4N_SEL_IOACCEL_RES_IMPORT status/geometry and select the
 * matching DRM format modifier (linear, GFX12 64KB_2D, or GFX12 64KB_2D + Inline DCC).
 * Fails closed on any mismatch or unauthorized DCC return. */
static inline bool gm_ioaccel_import_select_modifier_ex(uint32_t raw_status,
                                                        bool caller_allowed_tiled,
                                                        bool caller_allowed_dcc,
                                                        uint32_t width,
                                                        uint32_t height,
                                                        uint32_t bpe,
                                                        uint32_t vram_pitch,
                                                        uint64_t bo_size,
                                                        uint32_t *out_swizzle,
                                                        bool *out_dcc,
                                                        uint32_t *out_dcc_max_blk,
                                                        uint64_t *out_drm_modifier) {
    if (gm_ioaccel_import_status_code(raw_status) != 0u) {
        return false;
    }
    if (width == 0u || height == 0u || bpe == 0u || bo_size == 0ull || (bo_size & 4095ull) != 0ull) {
        return false;
    }
    const uint32_t sw = gm_ioaccel_import_status_swizzle(raw_status);
    const bool dcc = gm_ioaccel_import_status_dcc(raw_status);
    if (sw == GM_IOACCEL_SWIZZLE_LINEAR) {
        if (dcc) return false;
        const uint64_t min_pitch = (uint64_t)width * (uint64_t)bpe;
        if (min_pitch == 0ull || (uint64_t)vram_pitch < min_pitch || (vram_pitch & 255u) != 0u) {
            return false;
        }
        const uint64_t min_bytes = (uint64_t)vram_pitch * (uint64_t)height;
        if (min_bytes / (uint64_t)height != (uint64_t)vram_pitch || bo_size < min_bytes) {
            return false;
        }
        if (out_swizzle) *out_swizzle = GM_IOACCEL_SWIZZLE_LINEAR;
        if (out_dcc) *out_dcc = false;
        if (out_dcc_max_blk) *out_dcc_max_blk = GM_IOACCEL_DCC_BLK_256B;
        if (out_drm_modifier) *out_drm_modifier = GM_DRM_MOD_LINEAR;
        return true;
    }
    if (sw == GM_IOACCEL_SWIZZLE_64KB_2D) {
        if (!caller_allowed_tiled) return false;
        uint32_t exp_pitch = 0u, aligned_h = 0u;
        uint64_t min_bytes = 0ull;
        if (!gm_gfx12_64k_2d_layout(width, height, bpe, &exp_pitch, &aligned_h, &min_bytes)) {
            return false;
        }
        if (vram_pitch != exp_pitch || (vram_pitch & 255u) != 0u || bo_size < min_bytes) {
            return false;
        }
        uint64_t mod = GM_DRM_MOD_AMD_GFX12_64K_2D;
        uint32_t max_blk = GM_IOACCEL_DCC_BLK_256B;
        if (dcc) {
            if (!caller_allowed_dcc) return false;
            max_blk = gm_ioaccel_import_status_dcc_max_blk(raw_status);
            if (max_blk == GM_IOACCEL_DCC_BLK_256B) {
                mod = GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_256B;
            } else if (max_blk == GM_IOACCEL_DCC_BLK_128B) {
                mod = GM_DRM_MOD_AMD_GFX12_64K_2D_DCC_128B;
            } else {
                return false;
            }
        }
        if (out_swizzle) *out_swizzle = GM_IOACCEL_SWIZZLE_64KB_2D;
        if (out_dcc) *out_dcc = dcc;
        if (out_dcc_max_blk) *out_dcc_max_blk = max_blk;
        if (out_drm_modifier) *out_drm_modifier = mod;
        return true;
    }
    return false;
}

static inline bool gm_ioaccel_import_select_modifier(uint32_t raw_status,
                                                     bool caller_allowed_tiled,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     uint32_t bpe,
                                                     uint32_t vram_pitch,
                                                     uint64_t bo_size,
                                                     uint32_t *out_swizzle,
                                                     uint64_t *out_drm_modifier) {
    return gm_ioaccel_import_select_modifier_ex(raw_status, caller_allowed_tiled, false,
                                                width, height, bpe, vram_pitch, bo_size,
                                                out_swizzle, NULL, NULL, out_drm_modifier);
}

/* Shared-VRAM IOSurface VkImage usage mask (linear and GFX12 SW_64KB_2D).
 * Writable color attachments carry INPUT_ATTACHMENT_BIT (and ATTACHMENT_FEEDBACK_LOOP_BIT_EXT
 * when VK_EXT_attachment_feedback_loop_layout is enabled) so programmable blending
 * ([[color(n)]] framebuffer fetch) matches g_vsCache optimal images. */
static inline VkImageUsageFlags gm_ioaccel_vram_image_usage_ex(bool writable,
                                                               bool want_storage,
                                                               bool feedback_loop) {
    VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (writable) {
        usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
        if (feedback_loop) {
            usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
        }
    }
    if (want_storage) {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }
    return usage;
}

static inline VkImageUsageFlags gm_ioaccel_vram_image_usage(bool writable,
                                                            bool want_storage) {
    return gm_ioaccel_vram_image_usage_ex(writable, want_storage, false);
}

/* Decide whether a shared-VRAM IOSurface texture synced during CB encoding must
 * refresh its kernel producer fence / CPU-seed state again at submit time.
 * Write-only full-clear targets (read_synced == false) skip submit-time resync. */
static inline bool gm_ioaccel_should_resync_at_submit(bool is_shared_vram,
                                                      bool has_iosurface,
                                                      bool read_synced) {
    return is_shared_vram && has_iosurface && read_synced;
}

/* On non-segmented immediate submissions (no event/fence wait and no deferred
 * queue wait between encode and submit), skip a duplicate kernel SYNC_SEED ioctl
 * per read texture when IOSurfaceGetSeed still matches the encode-time synced seed. */
static inline bool gm_ioaccel_should_resync_nonsegmented_submit(bool had_wait_or_defer,
                                                                uint32_t cur_seed,
                                                                uint32_t synced_seed) {
    if (had_wait_or_defer) return true;
    return cur_seed != synced_seed;
}

/* Returns true while an event-segmented CB still has unsubmitted segments pending.
 * Once GM_EVSEG_SUBMIT_ASYNC_TAIL (or trailing chained submit) completes submission
 * and PUBLISH_WRITE, waitUntilScheduled no longer falls through to waitUntilCompleted. */
static inline bool gm_cb_has_unsubmitted_event_segments(bool has_event_segments,
                                                        bool event_segments_submitted) {
    return has_event_segments && !event_segments_submitted;
}

/* View selection policy for bindless programmable-blend color attachment fetch
 * (PF_FETCHED_COLOR). Framebuffer attachment VkImageViews require IDENTITY
 * swizzle in Vulkan, so sampled fetch on A8Unorm or swizzled textures must
 * never bind the IDENTITY attachment view directly into a sampled descriptor. */
typedef enum {
    GM_ATT_FETCH_VIEW_ROOT_SAMPLED    = 0,
    GM_ATT_FETCH_VIEW_REUSE_ATT       = 1,
    GM_ATT_FETCH_VIEW_CREATE_SWIZZLED = 2,
} gm_att_fetch_view_mode_t;

static inline gm_att_fetch_view_mode_t gm_select_att_fetch_view_mode(
    bool att_matches_root_view,
    bool root_view_is_identity,
    bool is_single_2d_root_subres) {
    if (att_matches_root_view) {
        return GM_ATT_FETCH_VIEW_ROOT_SAMPLED;
    }
    if (root_view_is_identity) {
        return GM_ATT_FETCH_VIEW_REUSE_ATT;
    }
    return is_single_2d_root_subres
        ? GM_ATT_FETCH_VIEW_ROOT_SAMPLED
        : GM_ATT_FETCH_VIEW_CREATE_SWIZZLED;
}

/* Recycled DEVICE_LOCAL texture blocks must be zeroed unless zeroing is
 * explicitly skipped or the allocation uses genuinely lazy/transient memory
 * (MTLStorageModeMemoryless backed by a regular VRAM pool still carries stale
 * contents from previous textures and must be zeroed). */
static inline bool gm_texture_should_zero_reused(bool skip_zero,
                                                 bool uses_lazy_memory) {
    return !skip_zero && !uses_lazy_memory;
}

/* Decide whether SYNC_SEED should attach an external timeline wait semaphore to
 * the consumer's VkSubmitInfo. Returns false when the kernel omitted/cleared the
 * fence or when the imported semaphore has already reached out_val. */
static inline bool gm_ioaccel_sync_should_attach_wait(uint64_t out_token,
                                                      uint64_t out_val,
                                                      bool sem_queried_ok,
                                                      uint64_t sem_cur_val) {
    if (out_token == 0ull || out_val == 0ull) return false;
    if (sem_queried_ok && sem_cur_val >= out_val) return false;
    return true;
}

/* Compute and validate the plane offset from locked IOSurface base addresses
 * (never from unlocked IOSurfaceGetBaseAddress reads, which may be NULL or shift
 * upon first IOSurfaceLock). */
static inline bool gm_ios_standin_locked_import_ok(uintptr_t locked_surf_base,
                                                   uintptr_t locked_plane_base,
                                                   uint64_t stage_bytes,
                                                   size_t alloc_size,
                                                   size_t *out_plane_offset) {
    if (out_plane_offset) *out_plane_offset = 0u;
    if (locked_surf_base == 0u || locked_plane_base == 0u ||
        locked_plane_base < locked_surf_base) {
        return false;
    }
    const size_t plane_offset = (size_t)(locked_plane_base - locked_surf_base);
    if (!gm_ios_staging_import_range_ok(locked_surf_base, plane_offset, stage_bytes, alloc_size)) {
        return false;
    }
    if (out_plane_offset) *out_plane_offset = plane_offset;
    return true;
}

/* Decide whether an asynchronous IOSurface standin writeback copy can be safely
 * coalesced (skipped) because a newer writeback for the same IOSurface texture has
 * already been committed on the queue.
 * Always returns false (MUST publish) when:
 *  - force_sync_publish == true (mid-segment event signal, drawable present,
 *    synchronous waitUntilCompleted waiter, or replaceRegion sync publish)
 *  - entry_gen == 0 (untracked / direct synchronous publish)
 *  - entry_gen >= latest_gen (this entry IS the latest committed writeback). */
static inline bool gm_ios_writeback_should_skip_publish(uint64_t entry_gen,
                                                        uint64_t latest_gen,
                                                        bool force_sync_publish) {
    if (force_sync_publish || entry_gen == 0ull) return false;
    return entry_gen < latest_gen;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_SURFACE_DISPLAY_H */
