/*
 * gm_pretranslate.h - Background metallib pre-translation pool with
 * single-flight deduplication and zero-wait foreground preemption.
 *
 * Keyed by (metallib_hash, fn_name, profile_fp, opt_mask) with per-entry
 * states QUEUED | RUNNING | DONE:
 *   - QUEUED  : foreground thread steals work immediately (zero wait).
 *   - RUNNING : foreground thread joins condvar (zero duplicate translation).
 *   - DONE    : instant cache hit.
 *
 * Worker count defaults to min(2, ncpu/2) running at QOS_CLASS_UTILITY on
 * macOS. Default-ON for normal apps with kill-switch GARNET_PRETRANSLATE=0,
 * and auto-OFF (fail-closed, zero background threads) for WindowServer and
 * Seatbelt-sandboxed daemons.
 */
#ifndef GARNET_METAL_CORE_GM_PRETRANSLATE_H
#define GARNET_METAL_CORE_GM_PRETRANSLATE_H

#include "gm_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GM_PREXLATE_MAX_WORKERS       2u
#define GM_PREXLATE_DEFAULT_MAX_QUEUE 128u
#define GM_PREXLATE_DEFAULT_MAX_TABLE 256u
#define GM_PREXLATE_FN_NAME_MAX       128u
#define GM_PREXLATE_ERR_MAX           256u

typedef enum {
    GM_PREXLATE_QUEUED  = 0,
    GM_PREXLATE_RUNNING = 1,
    GM_PREXLATE_DONE    = 2,
} gm_pretranslate_state_t;

typedef enum {
    GM_PREXLATE_ENQ_OK       = 0,
    GM_PREXLATE_ENQ_DUP      = 1,
    GM_PREXLATE_ENQ_FULL     = 2,
    GM_PREXLATE_ENQ_DISABLED = 3,
    GM_PREXLATE_ENQ_INVALID  = 4,
} gm_pretranslate_enq_rc_t;

typedef enum {
    GM_PREXLATE_FG_HIT        = 0, /* Entry already DONE */
    GM_PREXLATE_FG_STOLEN     = 1, /* Entry was QUEUED; stolen & executed immediately */
    GM_PREXLATE_FG_JOINED     = 2, /* Entry was RUNNING; waited on condvar, 0 duplicate work */
    GM_PREXLATE_FG_TRANSLATED = 3, /* Entry not queued; translated on foreground */
    GM_PREXLATE_FG_MISS       = 4, /* Pool disabled/stopped or no fallback payload */
} gm_pretranslate_fg_rc_t;

typedef struct {
    char     metallib_hash[65];              /* 64-hex SHA-256 of metallib / AIR payload */
    char     fn_name[GM_PREXLATE_FN_NAME_MAX]; /* Entry point name */
    uint64_t profile_fp;                     /* 64-bit device profile fingerprint */
    uint32_t opt_mask;                       /* Compile option flags bitmask */
} gm_pretranslate_key_t;

typedef int (*gm_pretranslate_work_fn)(const gm_pretranslate_key_t *key,
                                       const void *payload,
                                       size_t payload_len,
                                       void *user_ctx,
                                       char *err,
                                       size_t err_cap);

typedef struct {
    bool                    enabled;
    long                    ncpu;            /* Used when worker_count == 0: min(2, ncpu/2) */
    uint32_t                worker_count;    /* Explicit override (clamped to [1, GM_PREXLATE_MAX_WORKERS]) */
    uint32_t                max_queued;      /* Bounded FIFO queue cap (default 128) */
    uint32_t                max_entries;     /* Bounded table cap (default max(256, 2*max_queued)) */
    size_t                  stack_bytes;     /* Optional pthread stack size (0 = OS default) */
    gm_pretranslate_work_fn work_fn;
    void                   *user_ctx;
} gm_pretranslate_config_t;

typedef struct {
    uint64_t enqueued;
    uint64_t dedup_hits;
    uint64_t backpressure_drops;
    uint64_t bg_completed;
    uint64_t bg_canceled;
    uint64_t fg_hits;
    uint64_t fg_steals;
    uint64_t fg_waits;
    uint64_t fg_translated;
} gm_pretranslate_stats_t;

typedef struct {
    bool                    occupied;
    gm_pretranslate_state_t state;
    gm_pretranslate_key_t   key;
    uint64_t                key_hash;
    void                   *payload;
    size_t                  payload_len;
    uint32_t                waiters;
    uint64_t                lru;
    int                     rc;
    char                    err[GM_PREXLATE_ERR_MAX];
    uint32_t                q_prev;
    uint32_t                q_next;
} gm_pretranslate_entry_t;

typedef struct {
    pthread_mutex_t          mu;
    pthread_cond_t           work_cv;
    pthread_cond_t           state_cv;
    pthread_t                workers[GM_PREXLATE_MAX_WORKERS];
    uint32_t                 target_workers;
    uint32_t                 worker_count;
    uint32_t                 active_workers;
    size_t                   stack_bytes;
    gm_pretranslate_entry_t *entries;
    uint32_t                 max_entries;
    uint32_t                 max_queued;
    uint32_t                 queued_count;
    uint32_t                 q_head;
    uint32_t                 q_tail;
    uint64_t                 lru_seq;
    gm_pretranslate_work_fn  work_fn;
    void                    *user_ctx;
    gm_pretranslate_stats_t  stats;
    bool                     enabled;
    bool                     stopping;
    bool                     initialized;
} gm_pretranslate_pool_t;

/* Policy helpers (pure C, unit-testable without platform dependencies). */
uint32_t gm_pretranslate_default_workers(long ncpu);
bool     gm_pretranslate_should_enable(bool is_windowserver,
                                       bool is_sandboxed,
                                       const char *env_val);

/* 64-bit FNV-1a helper for computing profile_fp from device profile structs. */
uint64_t gm_pretranslate_hash_bytes(const void *data, size_t len);
bool     gm_pretranslate_key_equal(const gm_pretranslate_key_t *a,
                                   const gm_pretranslate_key_t *b);

/* Pool lifecycle. Destroy drains/cancels pending queued jobs and joins all workers. */
int  gm_pretranslate_init(gm_pretranslate_pool_t *p, const gm_pretranslate_config_t *cfg);
void gm_pretranslate_destroy(gm_pretranslate_pool_t *p);

/* Non-blocking background enqueue with single-flight deduplication and bounded backpressure. */
gm_pretranslate_enq_rc_t gm_pretranslate_enqueue(gm_pretranslate_pool_t *p,
                                                 const gm_pretranslate_key_t *key,
                                                 const void *payload,
                                                 size_t payload_len);

/* Foreground single-flight acquire with immediate QUEUED steal, RUNNING condvar join, and DONE hit. */
gm_pretranslate_fg_rc_t gm_pretranslate_foreground(gm_pretranslate_pool_t *p,
                                                   const gm_pretranslate_key_t *key,
                                                   const void *fallback_payload,
                                                   size_t fallback_payload_len,
                                                   int *out_work_rc,
                                                   char *err,
                                                   size_t err_cap);

/* Wait until all currently queued and in-flight background jobs finish (or shutdown begins). */
void gm_pretranslate_wait_idle(gm_pretranslate_pool_t *p);

/* Thread-safe stats snapshot. */
gm_pretranslate_stats_t gm_pretranslate_get_stats(gm_pretranslate_pool_t *p);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_PRETRANSLATE_H */
