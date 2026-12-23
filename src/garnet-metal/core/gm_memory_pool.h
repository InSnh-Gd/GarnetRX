/*
 * gm_memory_pool.h - sub-allocation slab pool, dedicated DEVICE_LOCAL VRAM
 * accounting, fence-ordered deferred retirement, logical heap allocator, MTLHeapTypeAutomatic
 * VRAM vs cached-GTT separation, MTLHeapTypePlacement, and NoCopy host import.
 */
#ifndef GARNET_METAL_CORE_GM_MEMORY_POOL_H
#define GARNET_METAL_CORE_GM_MEMORY_POOL_H

#include "gm_vk_device.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Sub-allocator geometry constants. */
#define GM_POOL_VRAM_SLAB_BYTES      (4ull << 20)
#define GM_POOL_GTT_SLAB_BYTES       (1ull << 20)
#define GM_POOL_MIN_SLAB_BYTES       (512ull << 10)
#define GM_POOL_SUBALLOC_MAX_BYTES   (256ull << 10)
/* Unmapped VRAM only: blocks of their own below 2 MiB are mapped with 4 KiB PTEs, a slab is not. */
#define GM_POOL_PRIVATE_SUBALLOC_MAX_BYTES (1ull << 20)
#define GM_POOL_RECYCLE_BLOCK_MAX    (256ull << 20)
#define GM_POOL_RECYCLE_CAP_DEFAULT  (256ull << 20)
#define GM_POOL_GTT_RECYCLE_CAP_DEFAULT (128ull << 20)
#define GM_POOL_IDLE_RELEASE_NS      UINT64_C(2000000000)
#define GM_POOL_GROW_BACKOFF_NS      UINT64_C(5000000000)
#define GM_POOL_MAX_KEYS             64u
#define GM_POOL_RETIRE_BACKLOG_CAP   (512ull << 20)
#define GM_HEAP_SIZE_QUANTUM         (16ull << 10)
#define GM_AZERO_DRAIN_BUDGET_WS_NS  UINT64_C(5000000000)
#define GM_AZERO_DRAIN_BUDGET_APP_NS UINT64_C(10000000000)

/* Single cumulative wait budget for async-zero draining and one-shot GPU waits. */
static inline uint64_t gm_azero_drain_budget_ns(bool is_ws) {
    return is_ws ? GM_AZERO_DRAIN_BUDGET_WS_NS : GM_AZERO_DRAIN_BUDGET_APP_NS;
}

static inline uint64_t gm_deadline_remaining_ns(uint64_t now_ns, uint64_t deadline_ns) {
    return (now_ns < deadline_ns) ? (deadline_ns - now_ns) : 0ull;
}

/* Metal storage modes (matching MTLStorageMode). */
enum {
    GM_STORAGE_SHARED     = 0u,
    GM_STORAGE_MANAGED    = 1u,
    GM_STORAGE_PRIVATE    = 2u,
    GM_STORAGE_MEMORYLESS = 3u,
};

/* Metal heap types (matching MTLHeapType). */
enum {
    GM_HEAP_AUTOMATIC = 0u,
    GM_HEAP_PLACEMENT = 1u,
};

/* Metal hazard tracking modes (matching MTLHazardTrackingMode). */
enum {
    GM_HAZARD_DEFAULT   = 0u,
    GM_HAZARD_UNTRACKED = 1u,
    GM_HAZARD_TRACKED   = 2u,
};

/* Metal purgeable states (matching MTLPurgeableState). */
enum {
    GM_PURGEABLE_KEEP_CURRENT = 1u,
    GM_PURGEABLE_NON_VOLATILE = 2u,
    GM_PURGEABLE_VOLATILE     = 3u,
    GM_PURGEABLE_EMPTY        = 4u,
};

/* Logical first-fit heap allocator (also backs rdna4ha_* shim). */
typedef struct {
    uint64_t offset;
    uint64_t size;
    uint64_t req_size;
    uint64_t id;
} gm_heap_span_t;

typedef struct {
    uint64_t        size;
    uint64_t        used;
    uint64_t        high_water;
    uint64_t        next_id;
    gm_heap_span_t *spans;
    union {
        size_t      count;
        size_t      nblk;
    };
    size_t          cap;
} gm_heap_alloc_t;

/* Heap-level useHeap/useResidencySet alias deferral gate (guarded by heap _allocMu on slow path). */
typedef struct {
    _Atomic uint32_t use_refs;
    uint64_t        *deferred_ids;
    size_t           deferred_count;
    size_t           deferred_cap;
} gm_heap_alias_gate_t;

/* Sub-allocated or standalone Vulkan memory handle. */
typedef struct {
    VkDeviceMemory mem;
    VkDeviceSize   offset;
    VkDeviceSize   size;
    uint32_t       mem_type;
    bool           is_device_local;
    bool           is_host_imported;
    bool           is_read_only;
    bool           pooled;
    bool           reused;
    uint32_t       slab_idx;
    void          *mapped;
} gm_mem_alloc_t;

typedef void (*gm_retire_cb_fn)(void *ctx);
typedef void (*gm_pool_poll_fn)(void *ctx);
typedef bool (*gm_pool_oom_flush_fn)(void *ctx, uint32_t mem_type, bool is_device_local);

typedef struct {
    VkBuffer        buf;
    VkImage         img;
    VkImageView     view;
    VkDeviceMemory  mem;
    uint64_t        size;
    uint32_t        mem_type;
    bool            is_device_local;
    uint64_t        retire_serial;
    gm_retire_cb_fn cb;
    void           *cb_ctx;
} gm_retire_item_t;

typedef struct {
    uint32_t slab_idx;
    uint64_t offset;
    uint64_t size;
    uint64_t retire_serial;
} gm_slab_deferred_free_t;

typedef struct {
    VkDeviceMemory  mem;
    void           *mapped;
    uint64_t        size;
    uint32_t        mem_type;
    bool            is_device_local;
    uint64_t        last_used_ns;
    uint64_t        ready_serial;
    uint64_t        used_end;
    gm_heap_alloc_t suballoc;
    uint32_t        live_subs;
    bool            active;
} gm_slab_t;

typedef struct {
    VkDeviceMemory  mem;
    void           *mapped;
    uint64_t        size;
    uint32_t        mem_type;
    bool            is_device_local;
    uint64_t        freed_ns;
    uint64_t        ready_serial;
} gm_recycle_block_t;

typedef struct {
    gm_vk_device_t      *vkd;
    gm_mutex_t           pool_mu;          /* Rank 5 */

    /* Lock-free global accounting counters (Rank infinity). */
    _Atomic uint64_t     alloc_total;      /* All live logical Metal resource + heap bytes */
    _Atomic uint64_t     vram_alloc_total; /* Strictly DEVICE_LOCAL VRAM bytes */
    _Atomic uint64_t     heap_reserved;

    _Atomic uint64_t     submitted_serial;
    _Atomic uint64_t     completed_serial;
    _Atomic uint32_t     active_encode_cbs;
    _Atomic uint64_t     abandoned_encode_watermark;
    pthread_mutex_t      serial_mu;        /* Leaf lock: active serial tracking (off pool_mu) */
    uint64_t             active_inline[64];
    uint64_t            *active_heap;
    size_t               nactive;
    size_t               active_cap;
    uint64_t             min_active_serial;
    uint64_t             max_completed_serial;

    uint64_t             recycle_cap_bytes;
    uint64_t             recycle_bytes;
    uint64_t             gtt_recycle_cap_bytes;
    uint64_t             gtt_recycle_bytes;
    uint64_t             retire_backlog_bytes;
    uint64_t             last_grow_fail_ns[GM_POOL_MAX_KEYS];

    gm_slab_t           *slabs;
    size_t               nslabs;
    size_t               slab_cap;

    gm_recycle_block_t  *recycled;
    size_t               nrecycled;
    size_t               recycle_arr_cap;

    gm_retire_item_t        *retired;
    size_t                   nretired;
    size_t                   retire_cap;

    gm_slab_deferred_free_t *slab_deferred;
    size_t                   nslab_deferred;
    size_t                   slab_deferred_cap;

    gm_pool_poll_fn          poll_extra_fn;
    void                    *poll_extra_ctx;
    gm_pool_oom_flush_fn     oom_flush_fn;
    void                    *oom_flush_ctx;
} gm_memory_pool_t;

/* Heap placement policy decision for MTLHeapTypeAutomatic / Placement. */
typedef struct {
    bool     valid;
    bool     use_device_local_vram;
    bool     use_single_slab;
    bool     host_visible;
    int      mem_type;
    int      fallback_mem_type;
    uint64_t rounded_size;
} gm_heap_placement_t;

/* Alignment utilities (overflow-safe). */
static inline bool gm_is_pow2_u64(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

static inline uint64_t gm_align_up_u64(uint64_t value, uint64_t align) {
    if (align <= 1ull) return value;
    uint64_t rem = value % align;
    if (rem == 0ull) return value;
    uint64_t add = align - rem;
    if (value > UINT64_MAX - add) return 0ull;
    return value + add;
}

/* Logical heap allocator API (used by Placement/Automatic heaps and rdna4ha_* shim). */
void     gm_heap_alloc_init(gm_heap_alloc_t *ha, uint64_t size);
void     gm_heap_alloc_destroy(gm_heap_alloc_t *ha);
bool     gm_heap_alloc_ext_ex(gm_heap_alloc_t *ha, uint64_t req_size, uint64_t extent,
                              uint64_t align, uint64_t *offset_out, uint64_t *id_out,
                              bool *reused_out);
bool     gm_heap_alloc_ext(gm_heap_alloc_t *ha, uint64_t req_size, uint64_t extent,
                           uint64_t align, uint64_t *offset_out, uint64_t *id_out);
bool     gm_heap_alloc_at(gm_heap_alloc_t *ha, uint64_t offset, uint64_t req_size,
                          uint64_t extent, uint64_t align, uint64_t *id_out);
bool     gm_heap_alloc_free(gm_heap_alloc_t *ha, uint64_t id);
void     gm_heap_alloc_reset_high_water(gm_heap_alloc_t *ha);
uint64_t gm_heap_alloc_max_avail(const gm_heap_alloc_t *ha, uint64_t align);
void     gm_heap_alias_gate_init(gm_heap_alias_gate_t *g);
void     gm_heap_alias_gate_destroy(gm_heap_alias_gate_t *g);
void     gm_heap_alias_gate_acquire(gm_heap_alias_gate_t *g);
bool     gm_heap_alias_gate_release_begin(gm_heap_alias_gate_t *g);
bool     gm_heap_alias_gate_try_defer_locked(gm_heap_alias_gate_t *g, uint64_t alloc_id);
bool     gm_heap_alias_gate_take_deferred_locked(gm_heap_alias_gate_t *g,
                                                 uint64_t **ids_out, size_t *count_out);
bool     gm_heap_query_extent(uint64_t mr_size, uint64_t mr_align, uint64_t gran,
                              int host_import, uint64_t host_align,
                              uint64_t *size_out, uint64_t *align_out);
bool     gm_heap_buffer_query_fast(uint64_t length, uint64_t min_align, uint64_t gran,
                                   uint64_t *size_out, uint64_t *align_out);

/* Memory pool lifecycle & accounting. */
void     gm_memory_pool_init(gm_memory_pool_t *p, gm_vk_device_t *vkd, uint64_t recycle_cap);
void     gm_memory_pool_destroy(gm_memory_pool_t *p);
void     gm_memory_pool_set_poll_extra(gm_memory_pool_t *p, gm_pool_poll_fn fn, void *ctx);
void     gm_memory_pool_set_oom_flush(gm_memory_pool_t *p, gm_pool_oom_flush_fn fn, void *ctx);

uint64_t gm_memory_pool_next_serial(gm_memory_pool_t *p);
void     gm_memory_pool_complete_serial(gm_memory_pool_t *p, uint64_t completed);
void     gm_memory_pool_encode_cb_begin(gm_memory_pool_t *p);
void     gm_memory_pool_encode_cb_end(gm_memory_pool_t *p, bool abandoned);
uint64_t gm_memory_pool_retire_serial(const gm_memory_pool_t *p);
uint64_t gm_memory_pool_idle_reap_limit(const gm_memory_pool_t *p, uint64_t completed);
void     gm_bar0_wc_flush_after_memset(gm_vk_device_t *vkd, void *bar0_ptr, size_t size);

/* Allocate / free / defer-retire Vulkan device memory with strict VRAM counter isolation. */
VkResult gm_memory_pool_alloc(gm_memory_pool_t *p,
                              uint32_t mem_type,
                              uint64_t size,
                              uint64_t align,
                              bool map_host,
                              bool zero_fill,
                              bool allow_suballoc,
                              gm_mem_alloc_t *out);

void     gm_memory_pool_free(gm_memory_pool_t *p, gm_mem_alloc_t *alloc, uint64_t retire_serial);
void     gm_memory_pool_defer_buffer(gm_memory_pool_t *p, VkBuffer buf, VkDeviceMemory mem,
                                     uint64_t size, uint32_t mem_type, bool is_device_local,
                                     uint64_t retire_serial);
void     gm_memory_pool_defer_image(gm_memory_pool_t *p, VkImage img, VkImageView view,
                                    VkDeviceMemory mem, uint64_t size, uint32_t mem_type,
                                    bool is_device_local, uint64_t retire_serial);
void     gm_memory_pool_defer_callback(gm_memory_pool_t *p, gm_retire_cb_fn cb, void *ctx,
                                       uint64_t retire_serial);
void     gm_memory_pool_reap(gm_memory_pool_t *p, uint64_t completed_serial, uint64_t now_ns);
bool     gm_memory_pool_oom_reclaim_ready(gm_memory_pool_t *p, uint32_t mem_type, bool is_dev_local);
bool     gm_memory_pool_oom_wait_idle(gm_memory_pool_t *p, uint32_t mem_type, bool is_dev_local);

/* Logical Metal resource size tracking (independent of vram_alloc_total). */
void     gm_memory_pool_account_logical(gm_memory_pool_t *p, int64_t delta_bytes);
void     gm_memory_pool_account_vram(gm_memory_pool_t *p, int64_t delta_bytes);

/* Full-BAR MLX compute weight VRAM residency policy (zero SKU hardcoding):
 * active on non-WS devices whose real queried host-visible VRAM >= 1 GiB,
 * default-ON with kill-switch GARNET_MLX_VRAM_RESIDENCY=0 restoring GTT. */
#define GM_MLX_FULL_BAR_MIN_BYTES       (1ull << 30)
#define GM_MLX_VRAM_RESIDENCY_MIN_BYTES (64ull << 10)

bool gm_mlx_vram_residency_env_enabled(const char *env_val);
bool gm_mlx_vram_residency_active(const gm_vk_device_t *vkd, bool env_enabled);

/* Heap placement policy: Private -> DEVICE_LOCAL VRAM; Shared/Managed -> cached GTT,
 * or Full-BAR BAR0 VRAM for eligible non-WS Shared/Managed heaps within budget (with GTT fallback). */
gm_heap_placement_t gm_heap_plan_placement_mlx(const gm_vk_device_t *vkd,
                                               uint64_t vram_used_bytes,
                                               uint32_t storage_mode,
                                               uint32_t heap_type,
                                               uint64_t requested_size,
                                               bool mlx_vram_residency);
gm_heap_placement_t gm_heap_plan_placement_budgeted(const gm_vk_device_t *vkd,
                                                    uint64_t vram_used_bytes,
                                                    uint32_t storage_mode,
                                                    uint32_t heap_type,
                                                    uint64_t requested_size);
gm_heap_placement_t gm_heap_plan_placement(const gm_vk_device_t *vkd,
                                           uint32_t storage_mode,
                                           uint32_t heap_type,
                                           uint64_t requested_size);

/* Validate placement-vs-automatic offset rules and cross-storage-mode matching. */
bool     gm_heap_validate_subresource(uint32_t heap_type, uint32_t heap_storage,
                                      uint32_t res_storage, bool has_explicit_offset,
                                      bool is_optimal_texture);

/* Validate heap subresource type/offset, storage mode, CPU cache mode, and hazard tracking mode. */
bool     gm_heap_validate_resource_options(uint32_t heap_type,
                                           uint32_t heap_storage,
                                           uint32_t heap_cpu_cache,
                                           uint32_t heap_hazard,
                                           uint32_t res_storage,
                                           uint32_t res_cpu_cache,
                                           uint32_t res_hazard,
                                           bool has_explicit_offset,
                                           bool is_optimal_texture);

/* Validate explicit placement offset, non-zero size, alignment/granularity, and overflow-safe bounds. */
bool     gm_heap_validate_placement_range(uint64_t heap_size,
                                          uint64_t offset,
                                          uint64_t size,
                                          uint64_t alignment,
                                          uint64_t granularity);

/* Purgeable state transition (initial NonVolatile). */
uint32_t gm_heap_set_purgeable(uint32_t *cur_state, uint32_t req_state);

/* NoCopy external host memory import validation (alignment + read-only flag). */
bool     gm_nocopy_validate_import(const void *host_ptr, uint64_t length,
                                   uint64_t min_host_align, bool read_only,
                                   uint64_t *aligned_bytes_out);

/* Full-BAR tiered Shared VRAM placement policy (auto >= 1.5 MiB on non-WindowServer
 * with bidirectional GTT <-> BAR0 VRAM OOM spill, scaling up to half VRAM). */
#define GM_SHARED_HOST_IMPORT_THRESHOLD (64ull << 20)
#define GM_SHARED_VRAM_AUTO_THRESHOLD   (1536ull << 10)
#define GM_SHARED_VRAM_SINGLE_BUF_CAP   (4ull << 30)

static inline uint64_t gm_shared_vram_single_buf_cap(uint64_t vram_bytes) {
    if (vram_bytes == 0ull) return GM_SHARED_VRAM_SINGLE_BUF_CAP;
    uint64_t half = vram_bytes / 2ull;
    return half > GM_SHARED_VRAM_SINGLE_BUF_CAP ? half : GM_SHARED_VRAM_SINGLE_BUF_CAP;
}

typedef enum {
    GM_BUF_PLACE_HOST_IMPORT_GTT = 0,
    GM_BUF_PLACE_VRAM_HOST_FIRST = 1,
    GM_BUF_PLACE_POOL_GTT        = 2,
} gm_shared_buf_strategy_t;

typedef struct {
    gm_shared_buf_strategy_t strategy;
    int                      vram_host_mem_type;
    int                      fallback_gtt_mem_type;
    bool                     allow_oom_fallback;
} gm_shared_buf_plan_t;

gm_shared_vram_mode_t gm_buffer_select_shared_vram_mode(gm_shared_vram_mode_t device_mode,
                                                        uint32_t storage_mode,
                                                        bool opt_host_cached,
                                                        bool opt_gtt_only,
                                                        bool is_nocopy_ro_fallback);

gm_shared_buf_plan_t gm_buffer_plan_shared_placement_mlx(const gm_vk_device_t *vkd,
                                                         uint64_t vram_used_bytes,
                                                         uint32_t mem_type_bits,
                                                         bool in_heap,
                                                         uint32_t storage_mode,
                                                         uint64_t length,
                                                         gm_shared_vram_mode_t mode,
                                                         bool mlx_vram_residency);

gm_shared_buf_plan_t gm_buffer_plan_shared_placement_mode(const gm_vk_device_t *vkd,
                                                          uint64_t vram_used_bytes,
                                                          uint32_t mem_type_bits,
                                                          bool in_heap,
                                                          uint32_t storage_mode,
                                                          uint64_t length,
                                                          gm_shared_vram_mode_t mode);

gm_shared_buf_plan_t gm_buffer_plan_shared_placement_bits(const gm_vk_device_t *vkd,
                                                          uint64_t vram_used_bytes,
                                                          uint32_t mem_type_bits,
                                                          bool in_heap,
                                                          uint32_t storage_mode,
                                                          uint64_t length,
                                                          bool force_shared_vram);

gm_shared_buf_plan_t gm_buffer_plan_shared_placement(const gm_vk_device_t *vkd,
                                                     uint64_t vram_used_bytes,
                                                     bool in_heap,
                                                     uint32_t storage_mode,
                                                     uint64_t length,
                                                     bool force_shared_vram);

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
                                                bool *fell_back_out);

VkResult gm_memory_pool_alloc_shared_buffer_mode(gm_memory_pool_t *p,
                                                 uint32_t mem_type_bits,
                                                 bool in_heap,
                                                 uint32_t storage_mode,
                                                 uint64_t length,
                                                 uint64_t align,
                                                 gm_shared_vram_mode_t mode,
                                                 bool zero_fill,
                                                 gm_mem_alloc_t *out,
                                                 bool *fell_back_out);

VkResult gm_memory_pool_alloc_shared_buffer_ex(gm_memory_pool_t *p,
                                               uint32_t mem_type_bits,
                                               bool in_heap,
                                               uint32_t storage_mode,
                                               uint64_t length,
                                               uint64_t align,
                                               bool force_shared_vram,
                                               bool zero_fill,
                                               gm_mem_alloc_t *out,
                                               bool *fell_back_to_gtt_out);

VkResult gm_memory_pool_alloc_shared_buffer(gm_memory_pool_t *p,
                                            bool in_heap,
                                            uint32_t storage_mode,
                                            uint64_t length,
                                            uint64_t align,
                                            bool force_shared_vram,
                                            gm_mem_alloc_t *out,
                                            bool *fell_back_to_gtt_out);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_MEMORY_POOL_H */
