/*
 * test-core-pretranslate.c - ASan+UBSan unit tests for core/gm_pretranslate
 * background metallib pre-translation pool with foreground preemption.
 */
#include "core/gm_pretranslate.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static gm_pretranslate_key_t make_key(const char *tag, const char *fn,
                                      uint64_t prof_fp, uint32_t opt_mask) {
    gm_pretranslate_key_t k;
    memset(&k, 0, sizeof(k));
    gm_sha256_hex(tag, strlen(tag), k.metallib_hash);
    snprintf(k.fn_name, sizeof(k.fn_name), "%s", fn);
    k.profile_fp = prof_fp;
    k.opt_mask = opt_mask;
    return k;
}

static void test_policy_and_disabled_mode(void) {
    assert(gm_pretranslate_default_workers(1) == 1u);
    assert(gm_pretranslate_default_workers(2) == 1u);
    assert(gm_pretranslate_default_workers(3) == 1u);
    assert(gm_pretranslate_default_workers(4) == 2u);
    assert(gm_pretranslate_default_workers(16) == 2u);

    /* Default-ON for normal apps; kill-switch GARNET_PRETRANSLATE=0 disables */
    assert(gm_pretranslate_should_enable(false, false, NULL) == true);
    assert(gm_pretranslate_should_enable(false, false, "") == true);
    assert(gm_pretranslate_should_enable(false, false, "1") == true);
    assert(gm_pretranslate_should_enable(false, false, "0") == false);

    /* Auto-OFF for WindowServer and Seatbelt-sandboxed daemons (even if env="1") */
    assert(gm_pretranslate_should_enable(true, false, NULL) == false);
    assert(gm_pretranslate_should_enable(true, false, "1") == false);
    assert(gm_pretranslate_should_enable(false, true, NULL) == false);
    assert(gm_pretranslate_should_enable(false, true, "1") == false);

    /* Disabled pool spawns 0 threads and cleanly refuses enqueue/foreground */
    gm_pretranslate_pool_t p;
    gm_pretranslate_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = gm_pretranslate_should_enable(false, false, "0");
    assert(gm_pretranslate_init(&p, &cfg) == 0);
    assert(p.initialized == true);
    assert(p.enabled == false);
    assert(p.worker_count == 0u);
    assert(p.entries == NULL);

    gm_pretranslate_key_t k = make_key("lib0", "kern_a", 0x1111ull, 0u);
    const char payload[] = "AIR";
    assert(gm_pretranslate_enqueue(&p, &k, payload, sizeof(payload)) == GM_PREXLATE_ENQ_DISABLED);
    int wrc = 99;
    assert(gm_pretranslate_foreground(&p, &k, payload, sizeof(payload), &wrc, NULL, 0u) == GM_PREXLATE_FG_MISS);
    gm_pretranslate_wait_idle(&p);
    gm_pretranslate_destroy(&p);
    gm_pretranslate_destroy(&p); /* idempotent */
}

/* ---- Background completion + DONE instant hit + key uniqueness ---- */

typedef struct {
    _Atomic uint32_t calls;
} count_ctx_t;

static int count_work_fn(const gm_pretranslate_key_t *key,
                         const void *payload,
                         size_t payload_len,
                         void *user_ctx,
                         char *err,
                         size_t err_cap) {
    (void)key; (void)err; (void)err_cap;
    assert(payload != NULL && payload_len > 0u);
    count_ctx_t *ctx = (count_ctx_t *)user_ctx;
    atomic_fetch_add_explicit(&ctx->calls, 1u, memory_order_acq_rel);
    return 0;
}

static void test_background_complete_and_done_hit(void) {
    count_ctx_t cctx = { .calls = 0u };
    gm_pretranslate_pool_t p;
    gm_pretranslate_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = true;
    cfg.ncpu = 8;
    cfg.max_queued = 32u;
    cfg.max_entries = 64u;
    cfg.work_fn = count_work_fn;
    cfg.user_ctx = &cctx;
    assert(gm_pretranslate_init(&p, &cfg) == 0);
    assert(p.worker_count == 0u); /* Lazy spawn: 0 threads before first enqueue */

    gm_pretranslate_key_t keys[8];
    const char pl[] = "BC\xc0\xde_test_air";
    for (uint32_t i = 0u; i < 8u; ++i) {
        char fn[32];
        snprintf(fn, sizeof(fn), "kernel_%u", i);
        keys[i] = make_key("metallib_A", fn, 0xABCDull, i & 1u);
        assert(gm_pretranslate_enqueue(&p, &keys[i], pl, sizeof(pl)) == GM_PREXLATE_ENQ_OK);
        if (i == 0u) assert(p.worker_count == 2u);
        /* Exact duplicate is deduplicated immediately */
        assert(gm_pretranslate_enqueue(&p, &keys[i], pl, sizeof(pl)) == GM_PREXLATE_ENQ_DUP);
    }

    gm_pretranslate_wait_idle(&p);
    assert(atomic_load_explicit(&cctx.calls, memory_order_acquire) == 8u);

    /* Every completed entry must be an instant DONE hit with zero extra translation */
    for (uint32_t i = 0u; i < 8u; ++i) {
        int wrc = -1;
        assert(gm_pretranslate_foreground(&p, &keys[i], NULL, 0u, &wrc, NULL, 0u) == GM_PREXLATE_FG_HIT);
        assert(wrc == 0);
    }
    assert(atomic_load_explicit(&cctx.calls, memory_order_acquire) == 8u);

    gm_pretranslate_stats_t st = gm_pretranslate_get_stats(&p);
    assert(st.enqueued == 8u);
    assert(st.dedup_hits == 8u);
    assert(st.bg_completed == 8u);
    assert(st.fg_hits == 8u);

    /* Different opt_mask or profile_fp is a distinct key -> foreground translates once */
    gm_pretranslate_key_t diff_opt = keys[0];
    diff_opt.opt_mask ^= 0x10u;
    int wrc = -1;
    assert(gm_pretranslate_foreground(&p, &diff_opt, pl, sizeof(pl), &wrc, NULL, 0u) == GM_PREXLATE_FG_TRANSLATED);
    assert(wrc == 0);
    assert(atomic_load_explicit(&cctx.calls, memory_order_acquire) == 9u);

    gm_pretranslate_destroy(&p);
}

/* ---- Deterministic gate for foreground steal (QUEUED), join (RUNNING), and backpressure ---- */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  entered_cv;
    pthread_cond_t  release_cv;
    bool            entered;
    bool            released;
    _Atomic uint32_t block_calls;
    _Atomic uint32_t steal_calls;
    pthread_t        steal_tid;
    _Atomic uint32_t other_calls;
} gated_ctx_t;

static int gated_work_fn(const gm_pretranslate_key_t *key,
                         const void *payload,
                         size_t payload_len,
                         void *user_ctx,
                         char *err,
                         size_t err_cap) {
    (void)payload; (void)payload_len; (void)err; (void)err_cap;
    gated_ctx_t *g = (gated_ctx_t *)user_ctx;
    if (strcmp(key->fn_name, "k_block") == 0) {
        atomic_fetch_add_explicit(&g->block_calls, 1u, memory_order_acq_rel);
        pthread_mutex_lock(&g->mu);
        g->entered = true;
        pthread_cond_broadcast(&g->entered_cv);
        while (!g->released) {
            pthread_cond_wait(&g->release_cv, &g->mu);
        }
        pthread_mutex_unlock(&g->mu);
        return 0;
    }
    if (strcmp(key->fn_name, "k_steal") == 0) {
        g->steal_tid = pthread_self();
        atomic_fetch_add_explicit(&g->steal_calls, 1u, memory_order_acq_rel);
        return 0;
    }
    atomic_fetch_add_explicit(&g->other_calls, 1u, memory_order_acq_rel);
    return 0;
}

typedef struct {
    gm_pretranslate_pool_t *pool;
    gm_pretranslate_key_t   key;
    gm_pretranslate_fg_rc_t fg_rc;
    int                     work_rc;
} joiner_arg_t;

static void *joiner_thread_main(void *opaque) {
    joiner_arg_t *a = (joiner_arg_t *)opaque;
    a->fg_rc = gm_pretranslate_foreground(a->pool, &a->key, NULL, 0u, &a->work_rc, NULL, 0u);
    return NULL;
}

static void test_steal_queued_join_running_and_backpressure(void) {
    gated_ctx_t g;
    memset(&g, 0, sizeof(g));
    pthread_mutex_init(&g.mu, NULL);
    pthread_cond_init(&g.entered_cv, NULL);
    pthread_cond_init(&g.release_cv, NULL);

    gm_pretranslate_pool_t p;
    gm_pretranslate_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = true;
    cfg.worker_count = 1u; /* Single worker so QUEUED/RUNNING states are 100% deterministic */
    cfg.max_queued = 4u;
    cfg.max_entries = 16u;
    cfg.work_fn = gated_work_fn;
    cfg.user_ctx = &g;
    assert(gm_pretranslate_init(&p, &cfg) == 0);
    assert(p.worker_count == 0u); /* Lazy spawn */

    const char pl[] = "AIR_DATA";
    gm_pretranslate_key_t k_block = make_key("lib_gate", "k_block", 0x42ull, 0u);
    assert(gm_pretranslate_enqueue(&p, &k_block, pl, sizeof(pl)) == GM_PREXLATE_ENQ_OK);
    assert(p.worker_count == 1u);

    /* Wait until the sole worker is actively executing k_block (RUNNING) */
    pthread_mutex_lock(&g.mu);
    while (!g.entered) pthread_cond_wait(&g.entered_cv, &g.mu);
    pthread_mutex_unlock(&g.mu);

    /* 1. Enqueue k_steal while sole worker is blocked -> guaranteed QUEUED */
    gm_pretranslate_key_t k_steal = make_key("lib_gate", "k_steal", 0x42ull, 0u);
    assert(gm_pretranslate_enqueue(&p, &k_steal, pl, sizeof(pl)) == GM_PREXLATE_ENQ_OK);

    /* Foreground steals k_steal immediately (zero wait despite blocked worker!) */
    int steal_wrc = -1;
    gm_pretranslate_fg_rc_t steal_rc = gm_pretranslate_foreground(
        &p, &k_steal, NULL, 0u, &steal_wrc, NULL, 0u);
    assert(steal_rc == GM_PREXLATE_FG_STOLEN);
    assert(steal_wrc == 0);
    assert(atomic_load_explicit(&g.steal_calls, memory_order_acquire) == 1u);
    assert(pthread_equal(g.steal_tid, pthread_self()) != 0);

    /* 2. Fill bounded queue (max_queued = 4) and verify non-blocking backpressure */
    for (uint32_t i = 0u; i < 4u; ++i) {
        char fn[32];
        snprintf(fn, sizeof(fn), "k_fill_%u", i);
        gm_pretranslate_key_t kf = make_key("lib_gate", fn, 0x42ull, 0u);
        assert(gm_pretranslate_enqueue(&p, &kf, pl, sizeof(pl)) == GM_PREXLATE_ENQ_OK);
    }
    gm_pretranslate_key_t k_over = make_key("lib_gate", "k_overflow", 0x42ull, 0u);
    assert(gm_pretranslate_enqueue(&p, &k_over, pl, sizeof(pl)) == GM_PREXLATE_ENQ_FULL);

    /* 3. Spawn two foreground threads that request RUNNING k_block -> must join condvar (0 dup work) */
    joiner_arg_t j1 = { .pool = &p, .key = k_block, .fg_rc = GM_PREXLATE_FG_MISS, .work_rc = -1 };
    joiner_arg_t j2 = { .pool = &p, .key = k_block, .fg_rc = GM_PREXLATE_FG_MISS, .work_rc = -1 };
    pthread_t t1, t2;
    assert(pthread_create(&t1, NULL, joiner_thread_main, &j1) == 0);
    assert(pthread_create(&t2, NULL, joiner_thread_main, &j2) == 0);

    /* Wait briefly until both joiners are parked on k_block, then release k_block */
    for (int spin = 0; spin < 200; ++spin) {
        gm_pretranslate_stats_t s = gm_pretranslate_get_stats(&p);
        if (s.fg_waits >= 2u) break;
        usleep(1000);
    }
    pthread_mutex_lock(&g.mu);
    g.released = true;
    pthread_cond_broadcast(&g.release_cv);
    pthread_mutex_unlock(&g.mu);

    assert(pthread_join(t1, NULL) == 0);
    assert(pthread_join(t2, NULL) == 0);
    assert(j1.fg_rc == GM_PREXLATE_FG_JOINED && j1.work_rc == 0);
    assert(j2.fg_rc == GM_PREXLATE_FG_JOINED && j2.work_rc == 0);
    assert(atomic_load_explicit(&g.block_calls, memory_order_acquire) == 1u); /* zero duplicate translation */

    gm_pretranslate_wait_idle(&p);
    assert(atomic_load_explicit(&g.steal_calls, memory_order_acquire) == 1u);
    assert(atomic_load_explicit(&g.other_calls, memory_order_acquire) == 4u);

    gm_pretranslate_stats_t st = gm_pretranslate_get_stats(&p);
    assert(st.fg_steals == 1u);
    assert(st.fg_waits == 2u);
    assert(st.backpressure_drops == 1u);

    gm_pretranslate_destroy(&p);
    pthread_cond_destroy(&g.release_cv);
    pthread_cond_destroy(&g.entered_cv);
    pthread_mutex_destroy(&g.mu);
}

/* ---- Clean shutdown drain with active worker + queued payloads ---- */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t  entered_cv;
    bool            entered;
    _Atomic uint32_t started;
} shutdown_ctx_t;

static int slow_shutdown_work_fn(const gm_pretranslate_key_t *key,
                                 const void *payload,
                                 size_t payload_len,
                                 void *user_ctx,
                                 char *err,
                                 size_t err_cap) {
    (void)key; (void)payload; (void)payload_len; (void)err; (void)err_cap;
    shutdown_ctx_t *sc = (shutdown_ctx_t *)user_ctx;
    atomic_fetch_add_explicit(&sc->started, 1u, memory_order_acq_rel);
    pthread_mutex_lock(&sc->mu);
    sc->entered = true;
    pthread_cond_broadcast(&sc->entered_cv);
    pthread_mutex_unlock(&sc->mu);
    usleep(15000); /* 15 ms so queued items are canceled cleanly during destroy */
    return 0;
}

static void test_clean_shutdown_drain(void) {
    shutdown_ctx_t sc;
    memset(&sc, 0, sizeof(sc));
    pthread_mutex_init(&sc.mu, NULL);
    pthread_cond_init(&sc.entered_cv, NULL);

    gm_pretranslate_pool_t p;
    gm_pretranslate_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = true;
    cfg.worker_count = 1u;
    cfg.max_queued = 16u;
    cfg.max_entries = 32u;
    cfg.work_fn = slow_shutdown_work_fn;
    cfg.user_ctx = &sc;
    assert(gm_pretranslate_init(&p, &cfg) == 0);

    uint8_t big_pl[1024];
    memset(big_pl, 0x5A, sizeof(big_pl));
    gm_pretranslate_key_t k0 = make_key("lib_sd", "sd_0", 0x99ull, 0u);
    assert(gm_pretranslate_enqueue(&p, &k0, big_pl, sizeof(big_pl)) == GM_PREXLATE_ENQ_OK);

    /* Wait until worker is inside slow_shutdown_work_fn */
    pthread_mutex_lock(&sc.mu);
    while (!sc.entered) pthread_cond_wait(&sc.entered_cv, &sc.mu);
    pthread_mutex_unlock(&sc.mu);

    /* Enqueue 10 more items that will still be QUEUED when destroy runs */
    for (uint32_t i = 1u; i <= 10u; ++i) {
        char fn[32];
        snprintf(fn, sizeof(fn), "sd_%u", i);
        gm_pretranslate_key_t ki = make_key("lib_sd", fn, 0x99ull, 0u);
        assert(gm_pretranslate_enqueue(&p, &ki, big_pl, sizeof(big_pl)) == GM_PREXLATE_ENQ_OK);
    }

    /* Destroy must cancel pending queued items, free all payloads (ASan checked), and join worker */
    gm_pretranslate_destroy(&p);
    assert(p.initialized == false);
    assert(p.worker_count == 0u);
    /* Only k0 (already running) should have executed; queued items canceled without running */
    assert(atomic_load_explicit(&sc.started, memory_order_acquire) == 1u);

    pthread_cond_destroy(&sc.entered_cv);
    pthread_mutex_destroy(&sc.mu);
}

static void test_lazy_init_zero_enqueue_destroy(void) {
    count_ctx_t cctx = { .calls = 0u };
    gm_pretranslate_pool_t p;
    gm_pretranslate_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.enabled = true;
    cfg.ncpu = 8;
    cfg.max_queued = 16u;
    cfg.max_entries = 32u;
    cfg.work_fn = count_work_fn;
    cfg.user_ctx = &cctx;
    assert(gm_pretranslate_init(&p, &cfg) == 0);
    assert(p.initialized == true);
    assert(p.enabled == true);
    assert(p.worker_count == 0u);
    gm_pretranslate_wait_idle(&p);
    gm_pretranslate_stats_t st = gm_pretranslate_get_stats(&p);
    assert(st.enqueued == 0u && st.bg_completed == 0u);
    gm_pretranslate_destroy(&p);
    assert(p.initialized == false);
    assert(p.worker_count == 0u);
    assert(atomic_load_explicit(&cctx.calls, memory_order_acquire) == 0u);
}

int main(void) {
    test_policy_and_disabled_mode();
    test_lazy_init_zero_enqueue_destroy();
    test_background_complete_and_done_hit();
    test_steal_queued_join_running_and_backpressure();
    test_clean_shutdown_drain();
    printf("PASS test-core-pretranslate\n");
    return 0;
}
