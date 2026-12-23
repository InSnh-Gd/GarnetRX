/*
 * gm_timeline_sync.h - ABI 2.0 kernel tier client helpers for GarnetMetal:
 *   - 64-bit kernel timeline syncobj + IRQ async Mach notify (selectors 46..54)
 *   - Per-session 4 KiB read-only WB seqno page reader (0x80000001)
 *   - VRAM pressure watermark evaluator (RDNA4N_VRAM_PRESSURE_*)
 *   - MES 12.1 UMQ capability plumbing and exclusive BAR2 Page >= 1 validator (0x80000003)
 *
 * Fail-closed zero-trust boundary: BAR2 Page 0 (0x80000002) is unconditionally refused.
 */
#ifndef GARNET_METAL_CORE_GM_TIMELINE_SYNC_H
#define GARNET_METAL_CORE_GM_TIMELINE_SYNC_H

#include "gm_common.h"
#include "GarnetNativeABI.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef RDNA4N_MEM_TIMELINE_RO_PAGE
#define RDNA4N_MEM_TIMELINE_RO_PAGE  0x80000004u /* Per-session 4 KiB read-only timeline counter page */
#define RDNA4N_TIMELINE_RO_MAGIC     0x4752544Cu /* 'GRTL' */
#define RDNA4N_TIMELINE_RO_VERSION   1u
#define RDNA4N_TIMELINE_RO_MAX_SLOTS 252u

struct rdna4n_timeline_ro_slot {
    uint64_t value;
    uint64_t handle_gen;
};
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_timeline_ro_slot) == 16u,
                     "rdna4n_timeline_ro_slot must be 16 B");

struct rdna4n_timeline_ro_page {
    uint32_t magic;
    uint32_t version;
    uint32_t slot_count;
    uint32_t reserved0;
    uint64_t reserved[6];
    struct rdna4n_timeline_ro_slot slots[RDNA4N_TIMELINE_RO_MAX_SLOTS];
};
#endif
RDNA4N_STATIC_ASSERT(sizeof(struct rdna4n_timeline_ro_page) == 4096u,
                     "rdna4n_timeline_ro_page must be 4 KiB");

/* Ring selector matching rdna4n_session_seqno_page fields. */
typedef enum {
    GM_SEQNO_RING_GFX     = 0u,
    GM_SEQNO_RING_COMPUTE = 1u,
    GM_SEQNO_RING_SDMA    = 2u,
    GM_SEQNO_RING_VCN     = 3u,
} gm_seqno_ring_t;

/* Result of a kernel timeline wait or async arm attempt. */
typedef enum {
    GM_TL_WAIT_SATISFIED = 0, /* Target value reached */
    GM_TL_WAIT_ARMED     = 1, /* Async IRQ Mach wake registered */
    GM_TL_WAIT_TIMEOUT   = 2, /* Wait deadline expired */
    GM_TL_WAIT_POISONED  = 3, /* Timeline poisoned or GPU hung */
    GM_TL_WAIT_FALLBACK  = 4, /* Kernel timeline unavailable; caller falls back */
} gm_timeline_wait_rc_t;

/* Pure-C transport vtable injected by Darwin IOKit shell or host unit tests. */
typedef struct gm_grnt_tier_ops {
    void *ctx;
    int (*call_method)(void *ctx, uint32_t selector,
                       const uint64_t *sin, uint32_t nsin,
                       const void *stin, size_t stinsz,
                       uint64_t *sout, uint32_t *nsout,
                       void *stout, size_t *stoutsz);
    int (*call_async_method)(void *ctx, uint32_t selector,
                             const uint64_t *sin, uint32_t nsin,
                             uint64_t *sout, uint32_t *nsout,
                             void (*cb)(void *refcon, int kr, uint64_t value),
                             void *refcon);
    int (*map_memory)(void *ctx, uint32_t mem_handle, bool read_only,
                      void **out_addr, size_t *out_size);
    int (*unmap_memory)(void *ctx, uint32_t mem_handle, void *addr);
    uint64_t (*now_ns)(void *ctx);
} gm_grnt_tier_ops_t;

/* Zero-trust map-handle allowlist: permits ONLY 0x80000001, 0x80000003, and 0x80000004;
 * NEVER 0x80000002 (BAR2 Page 0 kernel doorbells). */
bool gm_grnt_map_handle_allowed(uint32_t mem_handle);

/* ---- Per-session 4 KiB RO WB seqno page (0x80000001) ---- */
typedef struct {
    const struct rdna4n_session_seqno_page *page;
    size_t                                  mapped_size;
    gm_grnt_tier_ops_t                      ops;
    bool                                    attached;
} gm_seqno_page_t;

bool     gm_seqno_page_attach(gm_seqno_page_t *sp, const gm_grnt_tier_ops_t *ops, uint32_t info_flags);
void     gm_seqno_page_detach(gm_seqno_page_t *sp);
uint64_t gm_seqno_page_read_retired(const gm_seqno_page_t *sp, gm_seqno_ring_t ring);
bool     gm_seqno_page_is_retired(const gm_seqno_page_t *sp, uint64_t tagged_seqno);
bool     gm_seqno_page_is_faulted(const gm_seqno_page_t *sp, bool *out_hung, bool *out_poisoned);
bool     gm_seqno_page_shadow_state(const gm_seqno_page_t *sp,
                                    uint32_t *out_active_count,
                                    uint64_t *out_bind_gen);

/* ---- Kernel 64-bit timeline syncobj + IRQ async notify (selectors 46..54) ---- */
typedef struct {
    gm_grnt_tier_ops_t                    ops;
    uint32_t                              info_flags;
    bool                                  capable;
    bool                                  async_capable;
    const struct rdna4n_timeline_ro_page *tl_ro_page;
    size_t                                tl_ro_size;
    uint32_t                              tl_ro_slots;
    _Atomic uint64_t                      ro_query_hits;
    _Atomic uint64_t                      sync_waits;
    _Atomic uint64_t                      async_arms;
    _Atomic uint64_t                      fallback_waits;
} gm_timeline_sync_t;

void gm_timeline_sync_init(gm_timeline_sync_t *ts,
                           const gm_grnt_tier_ops_t *ops,
                           uint32_t info_flags);
void gm_timeline_sync_destroy(gm_timeline_sync_t *ts);

/* Lock-free zero-syscall read from mapped RO timeline counter page (0x80000004).
 * Returns false on unmapped page, out-of-range handle, or generation mismatch so callers
 * fall back seamlessly to RDNA4N_SEL_TIMELINE_QUERY. */
bool gm_timeline_sync_try_read_ro(const gm_timeline_sync_t *ts,
                                  uint32_t handle,
                                  uint64_t *out_value);

bool gm_timeline_create(gm_timeline_sync_t *ts, uint64_t initial_value,
                        bool shared, uint32_t *out_handle);
bool gm_timeline_destroy(gm_timeline_sync_t *ts, uint32_t handle);
bool gm_timeline_query(gm_timeline_sync_t *ts, uint32_t handle,
                       uint64_t *out_value, uint32_t *out_state_flags);
bool gm_timeline_signal(gm_timeline_sync_t *ts, uint32_t handle,
                        uint64_t value, uint64_t *out_new_value);
bool gm_timeline_export(gm_timeline_sync_t *ts, uint32_t handle, uint64_t *out_token);
bool gm_timeline_import(gm_timeline_sync_t *ts, uint64_t token,
                        uint32_t *out_handle, uint64_t *out_value);

/* Blocking wait sliced by RDNA4N_WAIT_CAP_NS (2 s) without CPU spin-polling. */
gm_timeline_wait_rc_t gm_timeline_wait_sync(gm_timeline_sync_t *ts,
                                            uint32_t handle,
                                            uint64_t target_value,
                                            uint64_t timeout_ns,
                                            uint64_t *out_current_value);

/* Arms kernel IRQ Mach wake via RDNA4N_SEL_TIMELINE_WAIT_ASYNC (selector 51). */
gm_timeline_wait_rc_t gm_timeline_wait_async(gm_timeline_sync_t *ts,
                                             uint32_t handle,
                                             uint64_t target_value,
                                             void (*cb)(void *refcon, int kr, uint64_t value),
                                             void *refcon);

/* ---- VRAM pressure watermark state (rdna4n_info ABI 2.0) ---- */
typedef struct {
    bool     supported;
    uint32_t level;
    uint32_t util_permille;
    uint64_t free_bytes;
    uint64_t budget_bytes;
    bool     reap_recycled;
    bool     shed_caches;
    bool     allow_shadow_bind;
} gm_vram_pressure_state_t;

void gm_vram_pressure_init(gm_vram_pressure_state_t *vp);
void gm_vram_pressure_update(gm_vram_pressure_state_t *vp, const struct rdna4n_info *info);

/* ---- MES 12.1 UMQ capability & exclusive BAR2 Page >= 1 validator (0x80000003) ---- */
typedef struct {
    bool     capable;
    bool     active;
    uint32_t queue_id;
    uint32_t queue_type;
    uint32_t doorbell_page_index;
    uint32_t doorbell_dword_offset;
    uint64_t doorbell_bar2_byte_offset;
    uint32_t doorbell_in_page_offset;
    void    *doorbell_page;
    size_t   doorbell_size;
    gm_grnt_tier_ops_t ops;
} gm_umq_session_t;

void gm_umq_session_init(gm_umq_session_t *u, const gm_grnt_tier_ops_t *ops, uint32_t info_flags);
bool gm_umq_validate_create_in(const struct rdna4n_umq_create_in *in);
bool gm_umq_validate_create_out(const struct rdna4n_umq_create_out *out);
bool gm_umq_create(gm_umq_session_t *u, const struct rdna4n_umq_create_in *in, bool map_doorbell);
void gm_umq_destroy(gm_umq_session_t *u);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_TIMELINE_SYNC_H */
