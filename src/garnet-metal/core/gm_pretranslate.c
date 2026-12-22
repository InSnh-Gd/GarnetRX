/*
 * gm_pretranslate.c - Background metallib pre-translation pool with
 * single-flight deduplication and foreground preemption.
 */
#include "gm_pretranslate.h"

#ifdef __APPLE__
#  include <pthread/qos.h>
#  include <sys/qos.h>
#endif

#define GM_PX_NONE UINT32_MAX

uint32_t gm_pretranslate_default_workers(long ncpu) {
    if (ncpu < 2) return 1u;
    long half = ncpu / 2;
    if (half < 1) half = 1;
    if (half > (long)GM_PREXLATE_MAX_WORKERS) half = (long)GM_PREXLATE_MAX_WORKERS;
    return (uint32_t)half;
}

bool gm_pretranslate_should_enable(bool is_windowserver,
                                   bool is_sandboxed,
                                   const char *env_val) {
    /* Fail-closed auto-OFF for WindowServer and Seatbelt-sandboxed daemons. */
    if (is_windowserver || is_sandboxed) return false;
    /* Default-ON for normal apps; explicit GARNET_PRETRANSLATE=0 kill-switch disables. */
    if (env_val && strcmp(env_val, "0") == 0) return false;
    return true;
}

uint64_t gm_pretranslate_hash_bytes(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static bool gm_px_key_valid(const gm_pretranslate_key_t *k) {
    if (!k) return false;
    if (k->metallib_hash[0] == '\0' || k->fn_name[0] == '\0') return false;
    if (memchr(k->metallib_hash, '\0', sizeof(k->metallib_hash)) == NULL) return false;
    if (memchr(k->fn_name, '\0', sizeof(k->fn_name)) == NULL) return false;
    return true;
}

static uint64_t gm_px_key_hash(const gm_pretranslate_key_t *k) {
    uint64_t h = gm_pretranslate_hash_bytes(k->metallib_hash, strlen(k->metallib_hash));
    h ^= gm_pretranslate_hash_bytes(k->fn_name, strlen(k->fn_name)) * UINT64_C(0x9e3779b97f4a7c15);
    h ^= k->profile_fp * UINT64_C(0xbf58476d1ce4e5b9);
    h ^= ((uint64_t)k->opt_mask + 1ull) * UINT64_C(0x94d049bb133111eb);
    h ^= h >> 33;
    return h;
}

bool gm_pretranslate_key_equal(const gm_pretranslate_key_t *a,
                               const gm_pretranslate_key_t *b) {
    if (!a || !b) return false;
    return a->profile_fp == b->profile_fp &&
           a->opt_mask == b->opt_mask &&
           strcmp(a->metallib_hash, b->metallib_hash) == 0 &&
           strcmp(a->fn_name, b->fn_name) == 0;
}

static uint32_t gm_px_find_locked(const gm_pretranslate_pool_t *p,
                                  const gm_pretranslate_key_t *key,
                                  uint64_t kh) {
    for (uint32_t i = 0u; i < p->max_entries; ++i) {
        const gm_pretranslate_entry_t *e = &p->entries[i];
        if (!e->occupied || e->key_hash != kh) continue;
        if (gm_pretranslate_key_equal(&e->key, key)) return i;
    }
    return GM_PX_NONE;
}

static uint32_t gm_px_alloc_slot_locked(gm_pretranslate_pool_t *p) {
    uint32_t lru_idx = GM_PX_NONE;
    uint64_t lru_min = UINT64_MAX;
    for (uint32_t i = 0u; i < p->max_entries; ++i) {
        gm_pretranslate_entry_t *e = &p->entries[i];
        if (!e->occupied) return i;
        if (e->state == GM_PREXLATE_DONE && e->waiters == 0u && e->lru < lru_min) {
            lru_min = e->lru;
            lru_idx = i;
        }
    }
    if (lru_idx != GM_PX_NONE) {
        free(p->entries[lru_idx].payload);
        memset(&p->entries[lru_idx], 0, sizeof(p->entries[lru_idx]));
        p->entries[lru_idx].q_prev = GM_PX_NONE;
        p->entries[lru_idx].q_next = GM_PX_NONE;
    }
    return lru_idx;
}

static void gm_px_q_push_locked(gm_pretranslate_pool_t *p, uint32_t idx) {
    gm_pretranslate_entry_t *e = &p->entries[idx];
    e->q_prev = p->q_tail;
    e->q_next = GM_PX_NONE;
    if (p->q_tail != GM_PX_NONE) {
        p->entries[p->q_tail].q_next = idx;
    } else {
        p->q_head = idx;
    }
    p->q_tail = idx;
    p->queued_count++;
}

static void gm_px_q_unlink_locked(gm_pretranslate_pool_t *p, uint32_t idx) {
    gm_pretranslate_entry_t *e = &p->entries[idx];
    if (e->q_prev != GM_PX_NONE) {
        p->entries[e->q_prev].q_next = e->q_next;
    } else if (p->q_head == idx) {
        p->q_head = e->q_next;
    }
    if (e->q_next != GM_PX_NONE) {
        p->entries[e->q_next].q_prev = e->q_prev;
    } else if (p->q_tail == idx) {
        p->q_tail = e->q_prev;
    }
    e->q_prev = GM_PX_NONE;
    e->q_next = GM_PX_NONE;
    if (p->queued_count > 0u) p->queued_count--;
}

static void *gm_px_worker_main(void *opaque) {
    gm_pretranslate_pool_t *p = (gm_pretranslate_pool_t *)opaque;
#ifdef __APPLE__
    (void)pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
    pthread_mutex_lock(&p->mu);
    for (;;) {
        while (p->q_head == GM_PX_NONE && !p->stopping) {
            pthread_cond_wait(&p->work_cv, &p->mu);
        }
        if (p->stopping) break;

        const uint32_t idx = p->q_head;
        gm_px_q_unlink_locked(p, idx);
        gm_pretranslate_entry_t *e = &p->entries[idx];
        e->state = GM_PREXLATE_RUNNING;
        e->waiters++;
        p->active_workers++;

        const gm_pretranslate_key_t key_copy = e->key;
        void *payload = e->payload;
        const size_t payload_len = e->payload_len;
        e->payload = NULL;
        e->payload_len = 0u;
        pthread_mutex_unlock(&p->mu);

        char errbuf[GM_PREXLATE_ERR_MAX];
        errbuf[0] = '\0';
        const int rc = p->work_fn(&key_copy, payload, payload_len, p->user_ctx,
                                  errbuf, sizeof(errbuf));
        free(payload);

        pthread_mutex_lock(&p->mu);
        e->rc = rc;
        snprintf(e->err, sizeof(e->err), "%s", errbuf);
        e->state = GM_PREXLATE_DONE;
        e->lru = ++p->lru_seq;
        e->waiters--;
        p->active_workers--;
        p->stats.bg_completed++;
        pthread_cond_broadcast(&p->state_cv);
    }
    pthread_mutex_unlock(&p->mu);
    return NULL;
}

int gm_pretranslate_init(gm_pretranslate_pool_t *p, const gm_pretranslate_config_t *cfg) {
    if (!p || !cfg) return -EINVAL;
    memset(p, 0, sizeof(*p));
    p->q_head = GM_PX_NONE;
    p->q_tail = GM_PX_NONE;

    if (!cfg->enabled) {
        p->enabled = false;
        p->initialized = true;
        return 0;
    }
    if (!cfg->work_fn) return -EINVAL;

    uint32_t nworkers = cfg->worker_count
        ? cfg->worker_count
        : gm_pretranslate_default_workers(cfg->ncpu > 0 ? cfg->ncpu : 2);
    if (nworkers < 1u) nworkers = 1u;
    if (nworkers > GM_PREXLATE_MAX_WORKERS) nworkers = GM_PREXLATE_MAX_WORKERS;

    uint32_t max_q = cfg->max_queued ? cfg->max_queued : GM_PREXLATE_DEFAULT_MAX_QUEUE;
    uint32_t max_t = cfg->max_entries ? cfg->max_entries : (max_q * 2u);
    if (max_t < max_q) max_t = max_q;
    if (max_t < 16u) max_t = 16u;

    p->entries = (gm_pretranslate_entry_t *)calloc(max_t, sizeof(*p->entries));
    if (!p->entries) return -ENOMEM;
    for (uint32_t i = 0u; i < max_t; ++i) {
        p->entries[i].q_prev = GM_PX_NONE;
        p->entries[i].q_next = GM_PX_NONE;
    }

    if (pthread_mutex_init(&p->mu, NULL) != 0) {
        free(p->entries);
        memset(p, 0, sizeof(*p));
        return -1;
    }
    if (pthread_cond_init(&p->work_cv, NULL) != 0) {
        pthread_mutex_destroy(&p->mu);
        free(p->entries);
        memset(p, 0, sizeof(*p));
        return -1;
    }
    if (pthread_cond_init(&p->state_cv, NULL) != 0) {
        pthread_cond_destroy(&p->work_cv);
        pthread_mutex_destroy(&p->mu);
        free(p->entries);
        memset(p, 0, sizeof(*p));
        return -1;
    }

    p->target_workers = nworkers;
    p->stack_bytes = cfg->stack_bytes;
    p->max_entries = max_t;
    p->max_queued = max_q;
    p->work_fn = cfg->work_fn;
    p->user_ctx = cfg->user_ctx;
    p->enabled = true;
    p->initialized = true;
    return 0;
}

static int gm_px_ensure_workers_locked(gm_pretranslate_pool_t *p) {
    if (p->worker_count > 0u || p->stopping) return 0;
    uint32_t nworkers = p->target_workers;
    if (nworkers < 1u) nworkers = 1u;
    if (nworkers > GM_PREXLATE_MAX_WORKERS) nworkers = GM_PREXLATE_MAX_WORKERS;

    pthread_attr_t attr;
    bool use_attr = false;
    if (p->stack_bytes > 0u && pthread_attr_init(&attr) == 0) {
        if (pthread_attr_setstacksize(&attr, p->stack_bytes) == 0) {
            use_attr = true;
        } else {
            pthread_attr_destroy(&attr);
        }
    }

    int first_err = 0;
    for (uint32_t i = 0u; i < nworkers; ++i) {
        int rc = pthread_create(&p->workers[i], use_attr ? &attr : NULL, gm_px_worker_main, p);
        if (rc != 0) {
            first_err = rc;
            break;
        }
        p->worker_count++;
    }
    if (use_attr) pthread_attr_destroy(&attr);
    return p->worker_count > 0u ? 0 : (first_err ? -first_err : -EAGAIN);
}

void gm_pretranslate_destroy(gm_pretranslate_pool_t *p) {
    if (!p || !p->initialized) return;
    if (!p->enabled) {
        memset(p, 0, sizeof(*p));
        return;
    }

    pthread_mutex_lock(&p->mu);
    p->stopping = true;
    while (p->q_head != GM_PX_NONE) {
        const uint32_t idx = p->q_head;
        gm_px_q_unlink_locked(p, idx);
        gm_pretranslate_entry_t *e = &p->entries[idx];
        free(e->payload);
        e->payload = NULL;
        e->payload_len = 0u;
        e->rc = -ECANCELED;
        snprintf(e->err, sizeof(e->err), "pretranslate shutdown");
        e->state = GM_PREXLATE_DONE;
        p->stats.bg_canceled++;
    }
    const uint32_t nw = p->worker_count;
    pthread_cond_broadcast(&p->work_cv);
    pthread_cond_broadcast(&p->state_cv);
    pthread_mutex_unlock(&p->mu);

    for (uint32_t i = 0u; i < nw; ++i) {
        (void)pthread_join(p->workers[i], NULL);
    }

    for (uint32_t i = 0u; i < p->max_entries; ++i) {
        free(p->entries[i].payload);
        p->entries[i].payload = NULL;
    }
    free(p->entries);
    pthread_cond_destroy(&p->state_cv);
    pthread_cond_destroy(&p->work_cv);
    pthread_mutex_destroy(&p->mu);
    memset(p, 0, sizeof(*p));
}

gm_pretranslate_enq_rc_t gm_pretranslate_enqueue(gm_pretranslate_pool_t *p,
                                                 const gm_pretranslate_key_t *key,
                                                 const void *payload,
                                                 size_t payload_len) {
    if (!p || !p->initialized || !p->enabled) return GM_PREXLATE_ENQ_DISABLED;
    if (!gm_px_key_valid(key)) return GM_PREXLATE_ENQ_INVALID;
    if (payload_len > 0u && !payload) return GM_PREXLATE_ENQ_INVALID;

    const uint64_t kh = gm_px_key_hash(key);
    void *copy = NULL;
    if (payload_len > 0u) {
        copy = malloc(payload_len);
        if (!copy) return GM_PREXLATE_ENQ_FULL;
        memcpy(copy, payload, payload_len);
    }

    pthread_mutex_lock(&p->mu);
    if (p->stopping) {
        pthread_mutex_unlock(&p->mu);
        free(copy);
        return GM_PREXLATE_ENQ_DISABLED;
    }

    const uint32_t existing = gm_px_find_locked(p, key, kh);
    if (existing != GM_PX_NONE) {
        p->stats.dedup_hits++;
        pthread_mutex_unlock(&p->mu);
        free(copy);
        return GM_PREXLATE_ENQ_DUP;
    }

    if (p->queued_count >= p->max_queued) {
        p->stats.backpressure_drops++;
        pthread_mutex_unlock(&p->mu);
        free(copy);
        return GM_PREXLATE_ENQ_FULL;
    }

    const uint32_t slot = gm_px_alloc_slot_locked(p);
    if (slot == GM_PX_NONE) {
        p->stats.backpressure_drops++;
        pthread_mutex_unlock(&p->mu);
        free(copy);
        return GM_PREXLATE_ENQ_FULL;
    }

    gm_pretranslate_entry_t *e = &p->entries[slot];
    e->occupied = true;
    e->state = GM_PREXLATE_QUEUED;
    e->key = *key;
    e->key_hash = kh;
    e->payload = copy;
    e->payload_len = payload_len;
    e->waiters = 0u;
    e->lru = ++p->lru_seq;
    e->rc = 0;
    e->err[0] = '\0';
    gm_px_q_push_locked(p, slot);
    p->stats.enqueued++;
    if (gm_px_ensure_workers_locked(p) != 0) {
        gm_px_q_unlink_locked(p, slot);
        if (p->stats.enqueued > 0u) p->stats.enqueued--;
        free(e->payload);
        memset(e, 0, sizeof(*e));
        e->q_prev = GM_PX_NONE;
        e->q_next = GM_PX_NONE;
        pthread_mutex_unlock(&p->mu);
        return GM_PREXLATE_ENQ_DISABLED;
    }
    pthread_cond_signal(&p->work_cv);
    pthread_mutex_unlock(&p->mu);
    return GM_PREXLATE_ENQ_OK;
}

gm_pretranslate_fg_rc_t gm_pretranslate_foreground(gm_pretranslate_pool_t *p,
                                                   const gm_pretranslate_key_t *key,
                                                   const void *fallback_payload,
                                                   size_t fallback_payload_len,
                                                   int *out_work_rc,
                                                   char *err,
                                                   size_t err_cap) {
    if (out_work_rc) *out_work_rc = 0;
    if (err && err_cap) err[0] = '\0';
    if (!p || !p->initialized || !p->enabled || !gm_px_key_valid(key)) {
        return GM_PREXLATE_FG_MISS;
    }

    const uint64_t kh = gm_px_key_hash(key);
    pthread_mutex_lock(&p->mu);
    if (p->stopping) {
        pthread_mutex_unlock(&p->mu);
        return GM_PREXLATE_FG_MISS;
    }

    uint32_t idx = gm_px_find_locked(p, key, kh);
    if (idx != GM_PX_NONE) {
        gm_pretranslate_entry_t *e = &p->entries[idx];
        if (e->state == GM_PREXLATE_DONE) {
            e->lru = ++p->lru_seq;
            p->stats.fg_hits++;
            if (out_work_rc) *out_work_rc = e->rc;
            if (err && err_cap) snprintf(err, err_cap, "%s", e->err);
            pthread_mutex_unlock(&p->mu);
            return GM_PREXLATE_FG_HIT;
        }
        if (e->state == GM_PREXLATE_QUEUED) {
            /* Zero-wait foreground preemption: steal directly from FIFO queue. */
            gm_px_q_unlink_locked(p, idx);
            e->state = GM_PREXLATE_RUNNING;
            e->waiters++;
            const gm_pretranslate_key_t key_copy = e->key;
            void *payload = e->payload;
            const size_t payload_len = e->payload_len;
            e->payload = NULL;
            e->payload_len = 0u;
            p->stats.fg_steals++;
            pthread_mutex_unlock(&p->mu);

            char errbuf[GM_PREXLATE_ERR_MAX];
            errbuf[0] = '\0';
            const int rc = p->work_fn(&key_copy, payload, payload_len, p->user_ctx,
                                      errbuf, sizeof(errbuf));
            free(payload);

            pthread_mutex_lock(&p->mu);
            e->rc = rc;
            snprintf(e->err, sizeof(e->err), "%s", errbuf);
            e->state = GM_PREXLATE_DONE;
            e->lru = ++p->lru_seq;
            e->waiters--;
            pthread_cond_broadcast(&p->state_cv);
            pthread_mutex_unlock(&p->mu);

            if (out_work_rc) *out_work_rc = rc;
            if (err && err_cap) snprintf(err, err_cap, "%s", errbuf);
            return GM_PREXLATE_FG_STOLEN;
        }
        /* GM_PREXLATE_RUNNING: join condvar so zero duplicate translation occurs. */
        e->waiters++;
        p->stats.fg_waits++;
        while (e->state == GM_PREXLATE_RUNNING) {
            pthread_cond_wait(&p->state_cv, &p->mu);
        }
        const int rc = e->rc;
        if (err && err_cap) snprintf(err, err_cap, "%s", e->err);
        e->lru = ++p->lru_seq;
        e->waiters--;
        pthread_mutex_unlock(&p->mu);
        if (out_work_rc) *out_work_rc = rc;
        return GM_PREXLATE_FG_JOINED;
    }

    /* Key not yet in table. */
    if (!fallback_payload && fallback_payload_len == 0u) {
        pthread_mutex_unlock(&p->mu);
        return GM_PREXLATE_FG_MISS;
    }

    idx = gm_px_alloc_slot_locked(p);
    if (idx != GM_PX_NONE) {
        gm_pretranslate_entry_t *e = &p->entries[idx];
        e->occupied = true;
        e->state = GM_PREXLATE_RUNNING;
        e->key = *key;
        e->key_hash = kh;
        e->payload = NULL;
        e->payload_len = 0u;
        e->waiters = 1u;
        e->lru = ++p->lru_seq;
        e->rc = 0;
        e->err[0] = '\0';
        p->stats.fg_translated++;
        pthread_mutex_unlock(&p->mu);

        char errbuf[GM_PREXLATE_ERR_MAX];
        errbuf[0] = '\0';
        const int rc = p->work_fn(key, fallback_payload, fallback_payload_len, p->user_ctx,
                                  errbuf, sizeof(errbuf));

        pthread_mutex_lock(&p->mu);
        e->rc = rc;
        snprintf(e->err, sizeof(e->err), "%s", errbuf);
        e->state = GM_PREXLATE_DONE;
        e->lru = ++p->lru_seq;
        e->waiters--;
        pthread_cond_broadcast(&p->state_cv);
        pthread_mutex_unlock(&p->mu);

        if (out_work_rc) *out_work_rc = rc;
        if (err && err_cap) snprintf(err, err_cap, "%s", errbuf);
        return GM_PREXLATE_FG_TRANSLATED;
    }

    /* Table completely pinned by in-flight entries: execute directly without blocking. */
    p->stats.fg_translated++;
    pthread_mutex_unlock(&p->mu);

    char errbuf[GM_PREXLATE_ERR_MAX];
    errbuf[0] = '\0';
    const int rc = p->work_fn(key, fallback_payload, fallback_payload_len, p->user_ctx,
                              errbuf, sizeof(errbuf));
    if (out_work_rc) *out_work_rc = rc;
    if (err && err_cap) snprintf(err, err_cap, "%s", errbuf);
    return GM_PREXLATE_FG_TRANSLATED;
}

void gm_pretranslate_wait_idle(gm_pretranslate_pool_t *p) {
    if (!p || !p->initialized || !p->enabled) return;
    pthread_mutex_lock(&p->mu);
    while (!p->stopping && (p->queued_count > 0u || p->active_workers > 0u)) {
        pthread_cond_wait(&p->state_cv, &p->mu);
    }
    pthread_mutex_unlock(&p->mu);
}

gm_pretranslate_stats_t gm_pretranslate_get_stats(gm_pretranslate_pool_t *p) {
    gm_pretranslate_stats_t out;
    memset(&out, 0, sizeof(out));
    if (!p || !p->initialized || !p->enabled) return out;
    pthread_mutex_lock(&p->mu);
    out = p->stats;
    pthread_mutex_unlock(&p->mu);
    return out;
}
