/*
 * gm_managed_lifecycle.h - BDA-safe adaptive dual-copy Managed buffer
 * lifecycle and 85%/70% hysteresis idle VRAM shadow-demotion engine.
 */
#ifndef GARNET_METAL_CORE_GM_MANAGED_LIFECYCLE_H
#define GARNET_METAL_CORE_GM_MANAGED_LIFECYCLE_H

#include "gm_memory_pool.h"
#include "../garnet_managed_dirty.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Hysteresis watermarks & timing thresholds (optimize-managed-dualcopy). */
#define GM_MANAGED_MIN_BYTES          (64ull << 10)
#define GM_MANAGED_HIGH_WATER_PCT     85u
#define GM_MANAGED_LOW_WATER_PCT      70u
#define GM_MANAGED_IDLE_AGE_NS        UINT64_C(2000000000)  /* 2.0 s normal idle demotion */
#define GM_MANAGED_OOM_IDLE_AGE_NS    UINT64_C(250000000)   /* 250 ms emergency OOM demotion */
#define GM_MANAGED_REPROMOTE_COOL_NS  UINT64_C(1000000000)  /* 1.0 s anti-thrash cooldown */
#define GM_MANAGED_HIGH_PRESS_TOUCHES 4u                    /* Touches required above 70% */

/* All 6 external persistent BDA capture categories (each pins bda_pinned = true). */
typedef enum {
    GM_BDA_PIN_GPU_ADDRESS      = 1,
    GM_BDA_PIN_ARG_ENCODER      = 2,
    GM_BDA_PIN_MTL4_TENSOR      = 3,
    GM_BDA_PIN_ICB_REF          = 4,
    GM_BDA_PIN_RT_AS_SBT        = 5,
    GM_BDA_PIN_TEXEL_BUFFER     = 6,
} gm_bda_pin_site_t;

/* Promotion trigger classification. */
typedef enum {
    GM_PROMOTE_NONE             = 0,
    GM_PROMOTE_CLEAN_ZERO_DMA   = 1, /* Clean zero-DMA GPU touch #1 */
    GM_PROMOTE_OPTIMAL_TEX_WRAP = 2, /* Over-buffer optimal texture wrap */
    GM_PROMOTE_MULTI_OR_WRITE   = 3, /* Host-dirty touch >= 2 or GPU write #1 */
    GM_PROMOTE_EAGER            = 4, /* Eager creation/touch VRAM promotion (default on Full-BAR) */
    GM_PROMOTE_COMPUTE_READ     = 5, /* Read-only compute >= 64 KiB first use under healthy Full-BAR VRAM */
} gm_promote_reason_t;

/* Per-buffer C11 Managed lifecycle state. */
typedef struct gm_managed_buf {
    uint64_t                 id;
    uint64_t                 length;
    uint32_t                 storage_mode;
    bool                     is_heap;
    bool                     is_imported;

    /* Immutable GTT shadow (created with full usage + SHADER_DEVICE_ADDRESS). */
    VkBuffer                 shadow_buf;
    gm_mem_alloc_t           shadow_mem;
    VkDeviceAddress          shadow_va;
    void                    *contents; /* Immutable for buffer lifetime. */

    /* Active VRAM half (valid iff managed_dual == true). */
    VkBuffer                 vram_buf;
    gm_mem_alloc_t           vram_mem;
    VkDeviceAddress          vram_va;

    /* Active backing pointers (point to vram_* when managed_dual, else shadow_*). */
    VkBuffer                 active_buf;
    VkDeviceAddress          active_va;

    bool                     managed_dual;
    bool                     vram_single_copy;
    bool                     init_bytes;
    bool                     host_modified;
    bool                     shadow_gpu_written;
    bool                     vram_dirty_for_host;
    bool                     in_encode_segment;
    _Atomic uint32_t         encode_refs;
    bool                     promoting;
    bool                     demoting;
    bool                     destroying;

    _Atomic bool             bda_pinned;
    _Atomic uint8_t          bda_pin_state; /* 0=UNPINNED, 1=PINNING, 2=PINNED */
    _Atomic uint32_t         backing_gen;
    _Atomic uint32_t         gpu_touches;
    _Atomic uint32_t         touches_since_modify;
    _Atomic uint32_t         write_then_sync_count;
    bool                     write_then_sync_demoted;
    _Atomic uint64_t         last_use_serial;
    _Atomic uint64_t         last_use_ns;
    uint64_t                 last_demote_ns;

    garnet_managed_dirty_t   dirty;

    struct gm_managed_buf   *next;
    struct gm_managed_buf   *prev;
} gm_managed_buf_t;

typedef struct {
    gm_vk_device_t          *vkd;
    gm_memory_pool_t        *pool;
    gm_mutex_t               mu; /* Rank 5 */

    uint64_t                 working_set_bytes;
    int                      vram_primary_mt;
    int                      vram_fallback_mt;
    int                      gtt_mt;

    bool                     dualcopy_enabled;  /* GARNET_MANAGED_DUALCOPY != 0 */
    bool                     adaptive_enabled;  /* Lazy adaptive mode: default OFF on Full-BAR w/ headroom; =1 opts in */

    gm_managed_buf_t        *head;
    gm_managed_buf_t        *tail;
    uint32_t                 buf_count;
    uint64_t                 next_buf_id;
    _Atomic uint32_t         any_dirty_count;

    /* Device-global Managed upload timeline & drain/submit serialization. */
    VkSemaphore              managed_timeline;
    uint32_t                 managed_tl_khandle; /* Kernel timeline syncobj handle (0 if unavailable) */
    _Atomic uint64_t         managed_upload; /* Timeline value in bits 63:1, compute queue in bit 0. */
    _Atomic uint64_t         managed_completed_seq;
    _Atomic uint32_t         prep_active;
    pthread_mutex_t          submit_mu;

    /* Statistics for verification & telemetry. */
    uint64_t                 promotions_total;
    uint64_t                 demotions_clean;
    uint64_t                 demotions_dirty_sync;
    uint64_t                 demotions_skipped_pinned;
    uint64_t                 demotions_skipped_inflight;
    uint64_t                 vram_single_copy_fallbacks;
} gm_managed_mgr_t;

/* Callback invoked during Pass-2 demotion to record & complete vram->shadow sync copy. */
typedef VkResult (*gm_managed_sync_copy_fn)(void *ctx, gm_managed_buf_t *buf);

void gm_managed_mgr_init(gm_managed_mgr_t *mgr,
                         gm_vk_device_t *vkd,
                         gm_memory_pool_t *pool,
                         uint64_t working_set_bytes);
void gm_managed_mgr_destroy(gm_managed_mgr_t *mgr);

/* Usable VRAM and watermark calculations. */
uint64_t gm_managed_usable_vram(uint64_t working_set_bytes);
uint64_t gm_managed_high_watermark(uint64_t working_set_bytes);
uint64_t gm_managed_low_watermark(uint64_t working_set_bytes);
uint64_t gm_managed_headroom_cap(const gm_managed_mgr_t *mgr);

/* Buffer creation & teardown (starts in full-usage cached-GTT shadow; eager promotes if !adaptive). */
VkResult gm_managed_buf_create(gm_managed_mgr_t *mgr,
                               uint64_t length,
                               bool has_init_bytes,
                               const void *init_data,
                               gm_managed_buf_t *out);
void     gm_managed_buf_destroy(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf, uint64_t retire_serial);

/* Internal non-pinning GPU VA lookup vs external persistent BDA pinning (6 capture sites). */
VkDeviceAddress gm_managed_internal_va(const gm_managed_buf_t *buf);
VkDeviceAddress gm_managed_pin_bda(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                   gm_bda_pin_site_t site);

/* Record host modification range (`didModifyRange:`). */
bool gm_managed_did_modify_range(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                 uint64_t offset, uint64_t length);

/* Pre-encode touch evaluation: decides adaptive lazy promotion strictly before segment recording. */
gm_promote_reason_t gm_managed_on_pre_encode_touch(gm_managed_mgr_t *mgr,
                                                   gm_managed_buf_t *buf,
                                                   bool is_gpu_write,
                                                   bool is_optimal_tex_wrap,
                                                   uint64_t now_ns);
gm_promote_reason_t gm_managed_on_pre_encode_touch_ex(gm_managed_mgr_t *mgr,
                                                      gm_managed_buf_t *buf,
                                                      bool is_gpu_write,
                                                      bool is_optimal_tex_wrap,
                                                      bool is_compute_use,
                                                      uint64_t now_ns);

/* Explicit pre-encode promotion / zero-allocation demotion (forbids mid-segment mutation). */
VkResult gm_managed_promote_vram(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf, uint64_t now_ns);
VkResult gm_managed_demote_to_gtt(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                  uint64_t retire_serial, uint64_t now_ns,
                                  gm_managed_sync_copy_fn sync_fn, void *sync_ctx);
bool     gm_managed_note_write_then_sync(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                         uint64_t retire_serial, uint64_t now_ns);

/* 85%/70% hysteresis idle VRAM shadow-demotion sweep (two-pass LRU oldest-first). */
uint32_t gm_managed_sweep_demote(gm_managed_mgr_t *mgr,
                                 uint64_t completed_serial,
                                 uint64_t now_ns,
                                 bool emergency_oom,
                                 gm_managed_sync_copy_fn sync_fn,
                                 void *sync_ctx);

/* Drain pending host dirty ranges for a single buffer (CB-scoped) or globally (fail-closed). */
uint32_t gm_managed_drain_buf_dirty(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                    garnet_managed_range_t *out_ranges, uint32_t max_ranges);
uint32_t gm_managed_drain_buf_dirty_locked(gm_managed_mgr_t *mgr, gm_managed_buf_t *buf,
                                           garnet_managed_range_t *out_ranges, uint32_t max_ranges);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_MANAGED_LIFECYCLE_H */
