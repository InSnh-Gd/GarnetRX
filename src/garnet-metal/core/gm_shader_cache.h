/*
 * gm_shader_cache.h - Pure gm2vrt_* (ABI v2) shader translation coordinator,
 * cached opaque AIR module handles, 64 MiB-stack worker pool & 64-slot coalescer,
 * Seatbelt-safe atomic disk cache & Tier-2 memcache, SPIR-V binary reflection,
 * and WindowServer hot-swap state machine.
 */
#ifndef GARNET_METAL_CORE_GM_SHADER_CACHE_H
#define GARNET_METAL_CORE_GM_SHADER_CACHE_H

#include "gm_common.h"
#include "../garnet_shader_pool.h"
#include "../garnet_shader_inflight.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Shader cache & metadata contract constants (synced with crates/garnet-m2vrt). */
#define GM_XLATE_V4_ABI_VERSION          4u
#define GM_XLATE_WMMA_VERSION            2u
#define GM_XLATE_V4_KEY_TAG              "rdna4x-v4-m2v02-bindless"
#define GM_XLATE_V4_LIB_NAME             "libgarnet_m2vrt.dylib"
#define GM_XLATE_V4_CACHE_SUB            "org.garnet.xlate-v4"
#define GM_XLATE_PATH_MAX                1024u
#define GM_XLATE_MAX_AIR                 (16u * 1024u * 1024u)
#define GM_XLATE_MAX_SPV                 (64u * 1024u * 1024u)
#define GM_XLATE_MAX_META                (8u * 1024u * 1024u)
#define GM_XLATE_MEMCACHE_CAP            (64u * 1024u * 1024u)
#define GM_XLATE_MEMCACHE_DIR            ":mem:"
#define GM_XLATE_V4_DEEP_TG_THRESHOLD    64u
#define GM_XLATE_V4_SLOT_GUEST_BIAS      (UINT64_C(1) << 31)

/* SPIR-V reflection bounds (shared with garnet_spvrefl.h). */
#define GM_SPV_MAGIC                     0x07230203u
#define GM_SPV_MAX_ID_BOUND              (1u << 22)
#define GM_SPV_MAXSET                    8u
#define GM_SPV_MAXBIND                   768u

/* Nonuniform / capability flags extracted by SPIR-V reflector. */
enum {
    GM_SPV_NONUNIFORM_SAMPLED        = (1u << 0),
    GM_SPV_NONUNIFORM_STORAGE        = (1u << 1),
    GM_SPV_NONUNIFORM_BUFFERS        = (1u << 2),
    GM_SPV_NONUNIFORM_UNIFORM_TEXEL  = (1u << 3),
    GM_SPV_NONUNIFORM_STORAGE_TEXEL  = (1u << 4),
    GM_SPV_NONUNIFORM_OTHER          = (1u << 5),
    GM_SPV_RUNTIME_ARRAY             = (1u << 6),
    GM_SPV_IMAGE_GATHER_EXTENDED     = (1u << 7),
};

/* SPIR-V parsed ID record (exact layout reused by garnet_spvrefl.h shim). */
typedef struct {
    uint32_t  op;
    uint32_t  width;
    uint32_t  signedness;
    uint32_t  n;
    uint32_t  elem;
    uint32_t  sc;
    int32_t   builtin;
    int32_t   loc;
    int32_t   set;
    union {
        int32_t binding;
        int32_t bind;
    };
    uint32_t  stride;
    uint32_t  cval;
    uint32_t  dim;
    uint32_t  arrayed;
    uint32_t  ms;
    uint32_t  sampled;
    uint8_t   nonwritable;
    uint8_t   nonreadable;
    uint8_t   block;
    uint8_t   nonuniform;
    uint8_t   patch;
    uint32_t *mem;
    uint32_t *moff;
    uint32_t *mstride;
    uint8_t  *mnonwritable;
} gm_spv_id_t;

typedef struct {
    uint32_t     bound;
    gm_spv_id_t *id;
    int          has_ep;
    uint32_t     ep_model;
    uint32_t     ep_id;
    char         ep_name[128];
    int          uses_subgroup;
    int          uses_mlas;
    uint32_t     cap_flags;
    uint32_t     tess_domain;
    bool         logical_addressing;
} gm_spv_mod_t;

typedef struct {
    uint8_t          used;
    uint8_t          runtime;
    uint8_t          writable;
    uint8_t          nonuniform;
    uint32_t         count;
    uint32_t         texelComponentKinds;
#ifdef GM_HAS_VULKAN
    VkDescriptorType type;
#else
    uint32_t         type;
#endif
} gm_spv_bind_t;

typedef struct {
    gm_spv_bind_t bind[GM_SPV_MAXSET][GM_SPV_MAXBIND];
    uint32_t      maxset;
    uint32_t      outmask;
    uint32_t      nout;
    union {
        uint32_t  push_size;
        uint32_t  pc_size;
    };
    uint32_t      cap_flags;
    int           uses_subgroup;
    int           uses_mlas;
    uint64_t      argumentNullImages;
    uint8_t       argumentNullShapesInvalid;
    uint32_t      argumentNullShapeCount;
    uint32_t      argumentNullShapes[64];
    char          why[128];
} gm_spv_refl_t;

/* SPIR-V parser & reflector API. */
int  gm_spv_parse(const uint32_t *words, size_t count, gm_spv_mod_t *mod,
                  char *why, size_t why_cap);
void gm_spv_free(gm_spv_mod_t *mod);
/* Garnet-private binding after the translator's seven set-1 arrays. */
#define GM_A8_FORMAT_BINDING 7u
bool gm_spv_storage_alpha(const uint32_t *words, size_t *count, uint32_t **patched);
bool gm_spv_alpha_to_red(const uint32_t *words, size_t *count, uint32_t attachment_mask, uint32_t **patched);
int  gm_spv_reflect(const gm_spv_mod_t *mod, uint32_t stage_slot, gm_spv_refl_t *out);
struct rdna4x_v4_bind_plan;
uint32_t gm_spv_readonly_compute_slots(const uint32_t *words, size_t bytes,
                                      const struct rdna4x_v4_bind_plan *plan);

/* Minimal built-in SPIR-V 1.0 fallback module generator (zero inputs/descriptors). */
#define GM_SPV_MODEL_VERTEX              0u
#define GM_SPV_MODEL_FRAGMENT            4u
#define GM_SPV_MODEL_GLCOMPUTE           5u
bool gm_spv_fallback_module(uint32_t exec_model, uint32_t **out_words, size_t *out_word_count);

/* ---- Tier-2 In-Memory Shader Cache ---- */
typedef struct gm_mc_parsed_v4 gm_mc_parsed_v4_t;

typedef struct gm_mc_node {
    char               sha[65];
    uint8_t           *spv;
    size_t             spv_len;
    uint8_t           *meta;
    size_t             meta_len;
    gm_mc_parsed_v4_t *parsed_v4;
    uint64_t           lru;
    struct gm_mc_node *next;
} gm_mc_node_t;

typedef struct {
    gm_fast_mutex_t mu; /* Rank 4 (pure-memory Tier-2 shader LRU) */
    size_t          cap_bytes;
    size_t          used_bytes;
    uint64_t        seq;
    gm_mc_node_t   *head;
} gm_xlate_memcache_t;

void gm_xlate_memcache_init(gm_xlate_memcache_t *mc, size_t cap_bytes);
void gm_xlate_memcache_destroy(gm_xlate_memcache_t *mc);
int  gm_xlate_memcache_put(gm_xlate_memcache_t *mc, const char *sha,
                           const uint8_t *spv, size_t spv_len,
                           const uint8_t *meta, size_t meta_len);
int  gm_xlate_memcache_get(gm_xlate_memcache_t *mc, const char *sha,
                           uint8_t **out_spv, size_t *out_spv_len,
                           uint8_t **out_meta, size_t *out_meta_len,
                           char *err, size_t err_cap);
bool gm_xlate_memcache_contains(gm_xlate_memcache_t *mc, const char *sha);
bool gm_xlate_memcache_get_v4_parsed(gm_xlate_memcache_t *mc, const char *sha,
                                     struct rdna4x_v4_bind_plan *out_plan,
                                     bool *out_needs_json_dict,
                                     bool *out_has_ro_slots,
                                     uint32_t *out_ro_slots);
void gm_xlate_memcache_put_v4_parsed(gm_xlate_memcache_t *mc, const char *sha,
                                     const struct rdna4x_v4_bind_plan *plan,
                                     bool needs_json_dict,
                                     bool has_ro_slots,
                                     uint32_t ro_slots);
int  gm_xlate_memcache_get_or_parse_v4(gm_xlate_memcache_t *mc, const char *sha,
                                       struct rdna4x_v4_bind_plan *out_plan,
                                       bool *out_needs_json_dict,
                                       uint32_t *out_ro_slots,
                                       bool *out_cache_hit,
                                       char *err, size_t err_cap);

/* ---- Seatbelt-Safe Atomic Disk Cache & Directory Selection ---- */
bool gm_xlate_sha_valid(const char *sha);
bool gm_xlate_key_valid(const char *key);
/* Directory key of translated shaders: the translator binary, the OS build and the device profile. */
void gm_xlate_dir_key(char out[65], const char *xl_uuid_hex, const char *os_ver,
                      const uint8_t profile_fp[32]);
int  gm_xlate_write_atomic_ex(const char *path, const void *data, size_t len,
                              int (*fsync_fn)(void *ctx, int fd), void *fsync_ctx);
int  gm_xlate_write_atomic(const char *path, const void *data, size_t len);
int  gm_xlate_store_cache_entry(const char *dir, gm_xlate_memcache_t *mc,
                                const char *sha,
                                const uint8_t *spv, size_t spv_len,
                                const uint8_t *meta, size_t meta_len,
                                int (*fsync_fn)(void *ctx, int fd), void *fsync_ctx,
                                bool *fell_back_to_mem_out);
int  gm_xlate_select_disk_cache(const char *user_cache_dir, const char *tmp_dir,
                                const char *sub_dir, const char *key,
                                char *out_dir, size_t out_cap);
uint32_t gm_xlate_trim_dir(const char *dir, size_t max_bytes, uint64_t max_age_sec);
bool gm_xlate_meta_needs_full_json(const char *meta, size_t len);
bool gm_xlate_meta_is_v4_compatible(const char *meta, size_t len, bool allow_wmma);

/* ---- Bounded Single-Parse In-Process AIR Module Pool ---- */
#define GM_XLATE_MODPOOL_DEFAULT_CAP 64u

typedef int  (*gm_xlate_mod_create_fn)(const uint8_t *air, size_t air_len,
                                       void **out_handle, char *err, size_t err_cap,
                                       void *user_ctx);
typedef void (*gm_xlate_mod_destroy_fn)(void *handle, void *user_ctx);

typedef struct {
    void                   *handle;
    uint32_t                slot;
    bool                    pooled;
    gm_xlate_mod_destroy_fn destroy_fn;
    void                   *destroy_ctx;
} gm_xlate_mod_lease_t;

typedef enum {
    GM_MOD_SLOT_EMPTY   = 0,
    GM_MOD_SLOT_LOADING = 1,
    GM_MOD_SLOT_READY   = 2,
} gm_mod_slot_state_t;

typedef struct {
    gm_mod_slot_state_t     state;
    char                    sha[65];
    void                   *handle;
    gm_xlate_mod_destroy_fn destroy_fn;
    void                   *destroy_ctx;
    uint32_t                refcnt;
    uint32_t                waiters;
    uint64_t                lru;
    int                     load_rc;
    char                    load_err[256];
} gm_xlate_mod_slot_t;

typedef struct {
    gm_mutex_t           mu; /* Rank 4 */
    pthread_cond_t       cv;
    gm_xlate_mod_slot_t *slots;
    uint32_t             cap;
    uint64_t             lru_seq;
    _Atomic uint64_t     hits;
    _Atomic uint64_t     misses;
    _Atomic uint64_t     coalesced;
    _Atomic uint64_t     evictions;
    bool                 initialized;
} gm_xlate_modpool_t;

int  gm_xlate_modpool_init(gm_xlate_modpool_t *mp, uint32_t capacity);
void gm_xlate_modpool_destroy(gm_xlate_modpool_t *mp);
int  gm_xlate_modpool_acquire(gm_xlate_modpool_t *mp,
                              const char *sha64,
                              const uint8_t *air, size_t air_len,
                              gm_xlate_mod_create_fn create_fn,
                              gm_xlate_mod_destroy_fn destroy_fn,
                              void *user_ctx,
                              gm_xlate_mod_lease_t *out_lease,
                              char *err, size_t err_cap);
void gm_xlate_modpool_release(gm_xlate_modpool_t *mp, gm_xlate_mod_lease_t *lease);

/* ---- WindowServer Hot-Swap Fallback State Machine ---- */
typedef enum {
    GM_HS_FALLBACK = 0,
    GM_HS_BUILDING = 1,
    GM_HS_SWAPPED  = 2,
    GM_HS_GAVEUP   = 3,
} gm_hs_state_t;

#define GM_HS_MAX_ATTEMPTS 3u

typedef struct {
    gm_hs_state_t      st;
    uint32_t           attempts;
    uint64_t           created_ns;
    uint64_t           last_poll_ns;
    uint64_t           poll_interval_ns;
    uint64_t           min_age_ns;
    uint64_t           meta_grace_ns;
    _Atomic uint32_t   refcnt;
    _Atomic uintptr_t  active_handle;
    uintptr_t          old_handle;
    bool               old_retired;
} gm_hotswap_entry_t;

void      gm_hs_init(gm_hotswap_entry_t *e, uintptr_t fallback_handle, uint64_t now_ns);
bool      gm_hs_tick(gm_hotswap_entry_t *e, uint64_t now_ns, bool spv_ready, bool meta_ready);
bool      gm_hs_build_done(gm_hotswap_entry_t *e, bool ok, uintptr_t real_handle, uint64_t now_ns);
uintptr_t gm_hs_acquire(gm_hotswap_entry_t *e);
bool      gm_hs_release(gm_hotswap_entry_t *e, uintptr_t *retired_old_out);

/* ---- Translator Coordinator (Worker Pool + 64-Slot Coalescer + Cache) ---- */
typedef struct {
    garnet_xlate_pool_t     pool;
    garnet_xlate_inflight_t inflight;
    gm_xlate_memcache_t     memcache;
    gm_xlate_modpool_t      modpool;
    bool                    pool_ready;
    bool                    hide_bundle_spv;
    char                    disk_dir[GM_XLATE_PATH_MAX];
    char                    bundle_seed_dir[GM_XLATE_PATH_MAX];
} gm_shader_xlate_ctx_t;

int  gm_shader_xlate_ctx_init(gm_shader_xlate_ctx_t *ctx, long ncpu, size_t stack_bytes,
                              const char *disk_dir, const char *bundle_seed_dir,
                              bool hide_bundle_spv);
void gm_shader_xlate_ctx_destroy(gm_shader_xlate_ctx_t *ctx);

/* ---- Persistent 3-Tier Disk Cache, UUID-Aware Pruning & Timely Eviction ---- */
#define GM_CACHE_BUDGET_APP_BYTES      (4ull << 30)
#define GM_CACHE_BUDGET_WS_BYTES       (512ull << 20)
#define GM_CACHE_PRESSURE_LOW_FREE     (4ull << 30)
#define GM_CACHE_PRESSURE_CRIT_FREE    (1ull << 30)
#define GM_CACHE_CLAMP_APP_BYTES       (256ull << 20)
#define GM_CACHE_CLAMP_WS_BYTES        (128ull << 20)
#define GM_CACHE_TTL_SEC               (60ull * 86400ull)
#define GM_CACHE_N1_GRACE_SEC          (7ull * 86400ull)
#define GM_CACHE_TOUCH_INTERVAL_SEC    86400ull
#define GM_CACHE_ACTIVE_SKIP_SEC       60ull
#define GM_CACHE_TMP_REAP_SEC          3600ull

typedef struct {
    char     cache_root[GM_XLATE_PATH_MAX];
    char     xlate_parent[GM_XLATE_PATH_MAX];
    char     xlate_dir[GM_XLATE_PATH_MAX];
    char     msl_dir[GM_XLATE_PATH_MAX];
    char     pipecache_path[GM_XLATE_PATH_MAX];
    char     pipecache_ro_seed[GM_XLATE_PATH_MAX];
    char     radv_parent[GM_XLATE_PATH_MAX];
    char     radv_dir[GM_XLATE_PATH_MAX];
    char     mesa_max_size[16];
    uint64_t effective_budget_bytes;
    bool     disk_writes_allowed;
    bool     drop_n1_grace;
    bool     mesa_cache_disable;
    bool     use_memcache_only;
} gm_cache_tier_plan_t;

typedef struct {
    uint32_t reaped_tmp;
    uint32_t ttl_evicted;
    uint32_t lru_evicted;
    uint32_t skipped_active;
    uint64_t bytes_before;
    uint64_t bytes_after;
    bool     lock_busy;
} gm_cache_trim_stats_t;

uint64_t gm_cache_effective_budget(bool is_ws, uint64_t free_bytes,
                                   bool *disk_writes_ok, bool *drop_n1_grace);
int      gm_cache_plan_tiers(bool is_ws, bool sandboxed, bool no_disk_cache,
                             const char *home_dir, const char *user_cache_dir,
                             const char *pcache_dir_override, const char *prog_name,
                             const char *xlate_key, const char *radv_uuid8,
                             const char *user_mesa_max_override, uint64_t free_bytes,
                             gm_cache_tier_plan_t *out);
int      gm_cache_mark_dir_hygiene(const char *dir);
int      gm_cache_mark_dir_hygiene_ex(const char *dir, bool allow_xattr);
bool     gm_cache_touch_on_hit(const char *path, uint64_t now_sec);
uint32_t gm_cache_touch_render_pair(const char *dir, const char *sha, uint64_t now_sec);
int      gm_cache_write_keymeta(const char *key_dir, const char *xl_uuid, const char *os_ver);
uint32_t gm_cache_prune_stale_keys(const char *xlate_parent_dir, const char *active_key,
                                   const char *active_xl_uuid, const char *active_os_ver,
                                   uint64_t now_sec, uint64_t free_bytes);
uint32_t gm_cache_prune_radv_dirs(const char *radv_parent_dir, const char *active_radv_uuid8,
                                  uint64_t now_sec, uint64_t free_bytes);
int      gm_cache_trim_tier(const char *cache_root, uint64_t budget_bytes,
                            uint64_t now_sec, const char *skip_abs_prefix,
                            gm_cache_trim_stats_t *stats_out);
int      gm_pipecache_loading_begin(const char *pc_path, int pid,
                                    char *out_sentinel, size_t cap);
void     gm_pipecache_loading_end(const char *sentinel_path);
bool     gm_pipecache_reap_crashed_loading(const char *pc_path, int self_pid,
                                           bool (*pid_alive_fn)(int));
uint64_t gm_pipecache_save_debounce_ns(size_t blob_bytes);
int      gm_msl_cache_device_tag(uint32_t vendor_id, uint32_t device_id, uint32_t revision_id,
                                 const char *os_ver, char *out, size_t cap);

/* ---- Shader Cache & Hot-Swap Inline Helpers ---- */
#define RDNA4X_PATH_MAX      GM_XLATE_PATH_MAX
#define RDNA4X_MAX_AIR       GM_XLATE_MAX_AIR
#define RDNA4X_MAX_SPV       (64u * 1024u * 1024u)
#define RDNA4X_MAX_META      GM_XLATE_MAX_META
#define RDNA4X_MEMCACHE_CAP  GM_XLATE_MEMCACHE_CAP
#define RDNA4X_MEMCACHE_DIR  GM_XLATE_MEMCACHE_DIR
#define RDNA4X_CACHE_CAP     (2048ull * 1024ull * 1024ull)
#define RDNA4X_EXT_SPV       ".spv"
#define RDNA4X_EXT_META      ".meta.json"
#define RDNA4X_OK            0
#define RDNA4X_E_REFUSED     1
#define RDNA4X_E_IO          2
#define RDNA4X_E_CAP         3
#define RDNA4X_C_PRESENT     1

typedef gm_xlate_memcache_t rdna4x_memcache_t;

static inline void rdna4x_memcache_init(rdna4x_memcache_t *mc, size_t cap) {
    gm_xlate_memcache_init(mc, cap);
}
static inline void rdna4x_memcache_destroy(rdna4x_memcache_t *mc) {
    gm_xlate_memcache_destroy(mc);
}
static inline int rdna4x_memcache_get(rdna4x_memcache_t *mc, const char *sha,
                                      uint8_t **spv, size_t *spv_len,
                                      uint8_t **meta, size_t *meta_len,
                                      char *err, size_t err_cap) {
    return gm_xlate_memcache_get(mc, sha, spv, spv_len, meta, meta_len, err, err_cap);
}
static inline int rdna4x_applies(int is_ws, int admitted, int root_allow,
                                 int test_inproc, int killed, int env_dirty) {
    if (killed || env_dirty) return 0;
    if (is_ws) return 1;
    if (admitted) return 1;
    if (root_allow && test_inproc) return 1;
    return 0;
}
static inline int rdna4x_key_ok(const char *key) { return gm_xlate_key_valid(key) ? 1 : 0; }
static inline int rdna4x_sha_ok(const char *sha) { return gm_xlate_sha_valid(sha) ? 1 : 0; }
static inline int rdna4x_air_size_ok(size_t n) { return (n >= 4u && n <= RDNA4X_MAX_AIR) ? 1 : 0; }
static inline int rdna4x_spv_size_ok(size_t n) { return (n >= 20u && (n & 3u) == 0u && n <= RDNA4X_MAX_SPV) ? 1 : 0; }
static inline int rdna4x_meta_size_ok(size_t n) { return (n >= 2u && n <= RDNA4X_MAX_META) ? 1 : 0; }
static inline int rdna4x_is_mem_dir(const char *dir) {
    return (!dir || strcmp(dir, RDNA4X_MEMCACHE_DIR) == 0) ? 1 : 0;
}
static inline int rdna4x_write_atomic(const char *path, const void *data, size_t len) {
    return gm_xlate_write_atomic(path, data, len);
}
static inline int rdna4x_select_disk_cache(const char *user_dir, const char *tmp_dir,
                                           const char *key, char *out_dir, size_t cap) {
    return gm_xlate_select_disk_cache(user_dir, tmp_dir, "org.garnet.xlate", key, out_dir, cap);
}
static inline uint32_t rdna4x_trim_dir(const char *dir, size_t max_bytes) {
    return gm_xlate_trim_dir(dir, max_bytes, 30ull * 86400ull);
}
static inline void rdna4x_hex(char *out, const uint8_t *in, size_t n) {
    gm_hex_encode(in, n, out);
}

typedef gm_hotswap_entry_t rdna4hs_entry;

#define RDNA4HS_FALLBACK GM_HS_FALLBACK
#define RDNA4HS_BUILDING GM_HS_BUILDING
#define RDNA4HS_SWAPPED  GM_HS_SWAPPED
#define RDNA4HS_GAVEUP   GM_HS_GAVEUP

static inline void rdna4hs_init(rdna4hs_entry *e, uintptr_t fb, uint64_t now_ns) {
    if (!e) return;
    memset(e, 0, sizeof(*e));
    e->st = GM_HS_FALLBACK;
    e->created_ns = now_ns;
    e->last_poll_ns = now_ns;
    e->poll_interval_ns = UINT64_C(250000000);
    e->min_age_ns = UINT64_C(500000000);
    e->meta_grace_ns = UINT64_C(1000000000);
    atomic_init(&e->refcnt, 0u);
    atomic_init(&e->active_handle, fb);
}

static inline int rdna4hs_build_done(rdna4hs_entry *e, int ok, int64_t now_ns) {
    if (!e || e->st != GM_HS_BUILDING) return 0;
    e->last_poll_ns = (uint64_t)(now_ns > 0 ? now_ns : 0);
    if (ok) {
        e->st = GM_HS_SWAPPED;
        return 1;
    }
    e->st = (e->attempts >= GM_HS_MAX_ATTEMPTS) ? GM_HS_GAVEUP : GM_HS_FALLBACK;
    return 0;
}

static inline uintptr_t rdna4hs_load(const _Atomic uintptr_t *slot) {
    return slot ? atomic_load_explicit(slot, memory_order_acquire) : 0u;
}

static inline int rdna4hs_install(_Atomic uintptr_t *slot, uintptr_t h) {
    if (!slot) return 0;
    uintptr_t expected = 0u;
    return atomic_compare_exchange_strong_explicit(slot, &expected, h,
                                                   memory_order_acq_rel, memory_order_acquire) ? 1 : 0;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_SHADER_CACHE_H */
