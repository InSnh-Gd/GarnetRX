/*
 * test-core-timeline-sync.c - ASan+UBSan behavioral unit tests for core/gm_timeline_sync:
 *   - 64-bit timeline syncobj create/signal/query/export/import, sliced wait > 5s,
 *     IRQ async Mach notify arm/immediate-signaled, poisoned fail-closed & fallback
 *   - Per-session 4 KiB RO WB seqno page (0x80000001) lock-free reads, magic/size check,
 *     and unconditional refusal of BAR2 Page 0 (0x80000002)
 *   - VRAM pressure watermark evaluation (NORMAL/WARN/CRITICAL + unknown clamp)
 *   - MES UMQ create/destroy + BAR2 Page 0 refusal
 */
#include "core/gm_timeline_sync.h"
#include "core/gm_gate_policy.h"

#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    uint64_t now_ns;
    uint64_t step_ns;
    uint64_t timeline_val;
    uint32_t timeline_state;
    uint32_t query_calls;
    uint32_t wait_calls;
    uint32_t async_calls;
    uint32_t satisfy_on_wait_call;
    bool     async_already_signaled;
    int      force_rc;
    uint32_t last_map_handle;
    bool     last_map_ro;
    uint32_t unmap_calls;
    uint32_t umq_destroy_calls;
    uint32_t umq_reply_page_idx;
    uint32_t umq_reply_map_handle;
    bool     tl_ro_supported;
    size_t   tl_ro_map_size_override;
    struct rdna4n_session_seqno_page seqno_page;
    struct rdna4n_timeline_ro_page   tl_ro_page;
    uint8_t  umq_doorbell_buf[4096];
    void (*armed_cb)(void *, int, uint64_t);
    void *armed_refcon;
} fake_tier_ctx_t;

static uint64_t fake_now(void *ctx) {
    return ((fake_tier_ctx_t *)ctx)->now_ns;
}

static int fake_call(void *ctx, uint32_t sel,
                     const uint64_t *sin, uint32_t nsin,
                     const void *stin, size_t stinsz,
                     uint64_t *sout, uint32_t *nsout,
                     void *stout, size_t *stoutsz) {
    fake_tier_ctx_t *f = (fake_tier_ctx_t *)ctx;
    (void)nsin;
    if (f->force_rc != 0) return f->force_rc;

    switch (sel) {
    case RDNA4N_SEL_TIMELINE_CREATE: {
        assert(stinsz == sizeof(struct rdna4n_timeline_create_in));
        const struct rdna4n_timeline_create_in *in = (const struct rdna4n_timeline_create_in *)stin;
        f->timeline_val = in->initial_value;
        struct rdna4n_timeline_create_out out = {
            .handle = 7u,
            .status = 0u,
            .value = in->initial_value,
        };
        memcpy(stout, &out, sizeof(out));
        *stoutsz = sizeof(out);
        return 0;
    }
    case RDNA4N_SEL_TIMELINE_DESTROY:
        assert(sin && sin[0] == 7u);
        return 0;
    case RDNA4N_SEL_TIMELINE_QUERY:
        f->query_calls++;
        sout[0] = f->timeline_val;
        sout[1] = f->timeline_state;
        *nsout = 2u;
        return 0;
    case RDNA4N_SEL_TIMELINE_SIGNAL:
        if (sin[1] > f->timeline_val) f->timeline_val = sin[1];
        sout[0] = f->timeline_val;
        *nsout = 1u;
        return 0;
    case RDNA4N_SEL_TIMELINE_EXPORT:
        sout[0] = UINT64_C(0xCAFEBABE12345678);
        *nsout = 1u;
        return 0;
    case RDNA4N_SEL_TIMELINE_IMPORT:
        assert(sin[0] == UINT64_C(0xCAFEBABE12345678));
        sout[0] = 9u;
        sout[1] = f->timeline_val;
        *nsout = 2u;
        return 0;
    case RDNA4N_SEL_TIMELINE_WAIT: {
        const struct rdna4n_timeline_wait_in *in = (const struct rdna4n_timeline_wait_in *)stin;
        assert(stinsz == sizeof(*in));
        assert(in->timeout_ns <= RDNA4N_WAIT_CAP_NS);
        f->wait_calls++;
        f->now_ns += f->step_ns;
        if (f->satisfy_on_wait_call && f->wait_calls >= f->satisfy_on_wait_call) {
            f->timeline_val = in->target_value;
        }
        struct rdna4n_timeline_wait_out out = {
            .current_value = f->timeline_val,
            .satisfied = (f->timeline_val >= in->target_value) ? 1u : 0u,
            .status = (f->timeline_state & RDNA4N_TIMELINE_STATE_POISONED) ? 0xe00002ebu : 0u,
            .reserved = 0ull,
        };
        memcpy(stout, &out, sizeof(out));
        *stoutsz = sizeof(out);
        return 0;
    }
    case RDNA4N_SEL_UMQ_CREATE: {
        assert(stinsz == sizeof(struct rdna4n_umq_create_in));
        const struct rdna4n_umq_create_in *uin = (const struct rdna4n_umq_create_in *)stin;
        uint32_t pidx = f->umq_reply_page_idx;
        uint32_t in_page = (uin->queue_type == RDNA4N_UMQ_TYPE_GFX) ? 0x480u : 0u;
        struct rdna4n_umq_create_out out = {
            .queue_id = 3u,
            .status = 0u,
            .doorbell_page_index = pidx,
            .doorbell_dword_offset = pidx * 1024u + (in_page >> 2),
            .doorbell_bar2_byte_offset = (uint64_t)pidx * 4096ull,
            .doorbell_in_page_offset = in_page,
            .map_handle = f->umq_reply_map_handle,
        };
        memcpy(stout, &out, sizeof(out));
        *stoutsz = sizeof(out);
        return 0;
    }
    case RDNA4N_SEL_UMQ_DESTROY:
        f->umq_destroy_calls++;
        return 0;
    default:
        return -1;
    }
}

static int fake_async(void *ctx, uint32_t sel,
                      const uint64_t *sin, uint32_t nsin,
                      uint64_t *sout, uint32_t *nsout,
                      void (*cb)(void *, int, uint64_t), void *refcon) {
    fake_tier_ctx_t *f = (fake_tier_ctx_t *)ctx;
    assert(sel == RDNA4N_SEL_TIMELINE_WAIT_ASYNC && nsin == 3u && sin);
    if (f->force_rc != 0) return f->force_rc;
    f->async_calls++;
    f->armed_cb = cb;
    f->armed_refcon = refcon;
    sout[0] = f->async_already_signaled ? 1ull : 0ull;
    *nsout = 1u;
    return 0;
}

static int fake_map(void *ctx, uint32_t handle, bool ro, void **addr, size_t *sz) {
    fake_tier_ctx_t *f = (fake_tier_ctx_t *)ctx;
    f->last_map_handle = handle;
    f->last_map_ro = ro;
    if (handle == RDNA4N_MEM_SEQNO_RO_PAGE) {
        *addr = &f->seqno_page;
        *sz = sizeof(f->seqno_page);
        return 0;
    }
    if (handle == RDNA4N_MEM_UMQ_DOORBELL_PAGE) {
        *addr = f->umq_doorbell_buf;
        *sz = sizeof(f->umq_doorbell_buf);
        return 0;
    }
    if (handle == RDNA4N_MEM_TIMELINE_RO_PAGE && f->tl_ro_supported) {
        *addr = &f->tl_ro_page;
        *sz = f->tl_ro_map_size_override ? f->tl_ro_map_size_override : sizeof(f->tl_ro_page);
        return 0;
    }
    return -1;
}

static int fake_unmap(void *ctx, uint32_t handle, void *addr) {
    (void)handle; (void)addr;
    ((fake_tier_ctx_t *)ctx)->unmap_calls++;
    return 0;
}

static void dummy_async_cb(void *refcon, int kr, uint64_t val) {
    (void)kr;
    *(uint64_t *)refcon = val;
}

static void test_timeline_syncobj_and_async_notify(void) {
    fake_tier_ctx_t f;
    memset(&f, 0, sizeof(f));
    f.now_ns = 1000ull;
    f.step_ns = RDNA4N_WAIT_CAP_NS;

    gm_grnt_tier_ops_t ops = {
        .ctx = &f,
        .call_method = fake_call,
        .call_async_method = fake_async,
        .map_memory = fake_map,
        .unmap_memory = fake_unmap,
        .now_ns = fake_now,
    };

    /* Fallback cleanly when capability bit is absent. */
    gm_timeline_sync_t no_cap;
    gm_timeline_sync_init(&no_cap, &ops, 0u);
    assert(!no_cap.capable && !no_cap.async_capable);
    uint32_t h = 0u;
    assert(!gm_timeline_create(&no_cap, 0ull, true, &h));
    assert(gm_timeline_wait_sync(&no_cap, 1u, 1ull, 1000ull, NULL) == GM_TL_WAIT_FALLBACK);

    /* Full ABI 2.0 timeline lifecycle + sliced wait > 5s (eliminating 5s polling timeout). */
    gm_timeline_sync_t ts;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.capable && ts.async_capable);
    assert(gm_timeline_create(&ts, 1ull, true, &h) && h == 7u);

    uint64_t cur = 0ull;
    uint32_t st = 0u;
    assert(gm_timeline_signal(&ts, h, 3ull, &cur) && cur == 3ull);
    assert(gm_timeline_query(&ts, h, &cur, &st) && cur == 3ull && st == 0u);

    uint64_t tok = 0ull;
    uint32_t imp_h = 0u;
    assert(gm_timeline_export(&ts, h, &tok) && tok == UINT64_C(0xCAFEBABE12345678));
    assert(gm_timeline_import(&ts, tok, &imp_h, &cur) && imp_h == 9u && cur == 3ull);

    /* 7 s total wait slices across 2s kernel cap -> satisfies on 4th slice (> 5s). */
    f.satisfy_on_wait_call = 4u;
    assert(gm_timeline_wait_sync(&ts, h, 10ull, 8000000000ull, &cur) == GM_TL_WAIT_SATISFIED);
    assert(f.wait_calls == 4u && cur == 10ull);

    /* Async IRQ Mach notify: armed vs already-signaled vs poisoned. */
    uint64_t cb_val = 0ull;
    f.async_already_signaled = false;
    assert(gm_timeline_wait_async(&ts, h, 20ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_ARMED);
    assert(f.armed_cb == dummy_async_cb);
    f.armed_cb(f.armed_refcon, 0, 20ull);
    assert(cb_val == 20ull);

    f.async_already_signaled = true;
    assert(gm_timeline_wait_async(&ts, h, 20ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_SATISFIED);

    f.force_rc = (int)0xe00002ebu;
    assert(gm_timeline_wait_async(&ts, h, 25ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_POISONED);
    f.force_rc = 0;

    assert(gm_timeline_destroy(&ts, h));
}

static void test_seqno_ro_page_and_bar2_deny(void) {
    /* Zero-trust map-handle policy: permit 0x80000001, 0x80000003, 0x80000004;
     * NEVER permit BAR2 Page 0 (0x80000002). */
    assert(gm_grnt_map_handle_allowed(RDNA4N_MEM_SEQNO_RO_PAGE));
    assert(gm_grnt_map_handle_allowed(RDNA4N_MEM_UMQ_DOORBELL_PAGE));
    assert(gm_grnt_map_handle_allowed(RDNA4N_MEM_TIMELINE_RO_PAGE));
    assert(!gm_grnt_map_handle_allowed(RDNA4N_MEM_BAR2_DOORBELL_DENY));
    assert(!gm_grnt_map_handle_allowed(0x80000005u));
    assert(!gm_grnt_map_handle_allowed(0u));

    fake_tier_ctx_t f;
    memset(&f, 0, sizeof(f));
    gm_grnt_tier_ops_t ops = {
        .ctx = &f,
        .map_memory = fake_map,
        .unmap_memory = fake_unmap,
    };

    /* Bad magic fails closed and unmaps immediately. */
    gm_seqno_page_t sp;
    assert(!gm_seqno_page_attach(&sp, &ops, RDNA4N_CAP_SEQNO_RO_PAGE));
    assert(f.unmap_calls == 1u);

    /* Valid RO WB seqno page supports lock-free multi-ring reads and fault flags. */
    f.seqno_page.magic = RDNA4N_SEQNO_PAGE_MAGIC;
    f.seqno_page.version = RDNA4N_SEQNO_PAGE_VERSION;
    f.seqno_page.gfx_retired = 42ull;
    f.seqno_page.compute_retired = 17ull;
    f.seqno_page.sdma_retired = 9ull;
    f.seqno_page.vcn_retired = 5ull;
    assert(gm_seqno_page_attach(&sp, &ops, RDNA4N_CAP_SEQNO_RO_PAGE));
    assert(f.last_map_handle == RDNA4N_MEM_SEQNO_RO_PAGE && f.last_map_ro);
    assert(gm_seqno_page_is_retired(&sp, 42ull));
    assert(!gm_seqno_page_is_retired(&sp, 43ull));
    assert(gm_seqno_page_is_retired(&sp, 17ull | RDNA4N_SEQ_RING_COMPUTE));
    assert(gm_seqno_page_is_retired(&sp, 9ull | RDNA4N_SEQ_RING_SDMA));
    assert(gm_seqno_page_is_retired(&sp, 5ull | RDNA4N_SEQ_RING_VCN));
    assert(!gm_seqno_page_is_retired(&sp, RDNA4N_SEQ_LAST));

    bool hung = false, poisoned = false;
    assert(!gm_seqno_page_is_faulted(&sp, &hung, &poisoned));
    f.seqno_page.flags = RDNA4N_SEQNO_PAGE_F_POISONED;
    assert(gm_seqno_page_is_faulted(&sp, &hung, &poisoned) && !hung && poisoned);
    f.seqno_page.flags = RDNA4N_SEQNO_PAGE_F_HUNG;
    assert(gm_seqno_page_is_faulted(&sp, &hung, &poisoned) && hung && !poisoned);

    uint32_t sh_cnt = 99u;
    uint64_t sh_gen = 99ull;
    assert(!gm_seqno_page_shadow_state(&sp, &sh_cnt, &sh_gen) && sh_cnt == 0u && sh_gen == 0ull);
    f.seqno_page.shadow_state = (7ull << 16) | 2ull;
    f.seqno_page.flags = RDNA4N_SEQNO_PAGE_F_SHADOW_STATE;
    assert(gm_seqno_page_shadow_state(&sp, &sh_cnt, &sh_gen) && sh_cnt == 2u && sh_gen == 7ull);
    f.seqno_page.shadow_state = (8ull << 16) | 0ull;
    assert(gm_seqno_page_shadow_state(&sp, &sh_cnt, &sh_gen) && sh_cnt == 0u && sh_gen == 8ull);

    gm_seqno_page_detach(&sp);
    assert(f.unmap_calls == 2u);
}

static void test_vram_pressure_and_mes_umq(void) {
    gm_vram_pressure_state_t vp;
    struct rdna4n_info info;
    memset(&info, 0, sizeof(info));
    info.flags = RDNA4N_CAP_VRAM_PRESSURE;
    info.vram_pressure_level = RDNA4N_VRAM_PRESSURE_NORMAL;
    info.vram_free_bytes = 10ull << 30;
    info.vram_budget_bytes = 14ull << 30;
    gm_vram_pressure_update(&vp, &info);
    assert(vp.supported && !vp.reap_recycled && !vp.shed_caches && vp.allow_shadow_bind);

    info.vram_pressure_level = RDNA4N_VRAM_PRESSURE_WARN;
    gm_vram_pressure_update(&vp, &info);
    assert(vp.reap_recycled && !vp.shed_caches && vp.allow_shadow_bind);

    info.vram_pressure_level = RDNA4N_VRAM_PRESSURE_CRITICAL;
    gm_vram_pressure_update(&vp, &info);
    assert(vp.reap_recycled && vp.shed_caches && !vp.allow_shadow_bind);

    /* MES UMQ: refuse Page 0 / wrong map_handle fail-closed; accept exclusive Page >= 1. */
    fake_tier_ctx_t f;
    memset(&f, 0, sizeof(f));
    gm_grnt_tier_ops_t ops = {
        .ctx = &f,
        .call_method = fake_call,
        .map_memory = fake_map,
        .unmap_memory = fake_unmap,
    };

    struct rdna4n_umq_create_in uin = {
        .abi = GARNET_NATIVE_ABI_VERSION,
        .queue_type = RDNA4N_UMQ_TYPE_GFX,
        .ring_size_bytes = 65536u,
        .flags = 0u,
        .ring_gpu_va = 0x100000ull,
        .rptr_gpu_va = 0x200000ull,
        .wptr_gpu_va = 0x200008ull,
        .eop_gpu_va = 0x300000ull,
        .reserved = 0ull,
    };

    gm_umq_session_t umq;
    gm_umq_session_init(&umq, &ops, RDNA4N_CAP_MES_UMQ);
    f.umq_reply_page_idx = 0u; /* Page 0 forbidden! */
    f.umq_reply_map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE;
    assert(!gm_umq_create(&umq, &uin, true));
    assert(f.umq_destroy_calls == 1u);

    f.umq_reply_page_idx = 2u;
    f.umq_reply_map_handle = RDNA4N_MEM_BAR2_DOORBELL_DENY; /* Denied handle! */
    assert(!gm_umq_create(&umq, &uin, true));
    assert(f.umq_destroy_calls == 2u);

    f.umq_reply_page_idx = 2u;
    f.umq_reply_map_handle = RDNA4N_MEM_UMQ_DOORBELL_PAGE;
    assert(gm_umq_create(&umq, &uin, true));
    assert(umq.active && umq.queue_id == 3u && umq.doorbell_page_index == 2u);
    assert(umq.doorbell_page == f.umq_doorbell_buf && umq.doorbell_size == 4096u);
    gm_umq_destroy(&umq);
    assert(!umq.active && f.umq_destroy_calls == 3u && f.unmap_calls == 1u);
}

typedef struct {
    fake_tier_ctx_t tier;
    uint32_t        hello_calls;
    uint32_t        queryinfo_calls;
    uint32_t        vram_pressure_level;
    uint32_t        vram_util_permille;
    uint64_t        vram_free_bytes;
    uint64_t        vram_budget_bytes;
} fake_radv_session_ctx_t;

static int fake_radv_grnt_probe_call(void *ctx, uint32_t sel,
                                     const uint64_t *sin, uint32_t nsin,
                                     uint64_t *sout, uint32_t *nsout,
                                     void *stout, size_t *stoutsz) {
    fake_radv_session_ctx_t *s = (fake_radv_session_ctx_t *)ctx;
    (void)sin; (void)nsin;
    if (sel == GM_GRNT_SEL_HELLO) {
        s->hello_calls++;
        if (sout && nsout && *nsout >= 4u) {
            sout[0] = (uint64_t)GM_GRNT_ABI_VERSION | (UINT64_C(2) << 16);
            sout[1] = GM_GRNT_MIN_KEXT_BUILD;
            sout[2] = 64u;
            sout[3] = 1u;
            *nsout = 4u;
        }
        return 0;
    }
    if (sel == GM_GRNT_SEL_QUERYINFO) {
        s->queryinfo_calls++;
        if (stout && stoutsz && *stoutsz >= sizeof(struct rdna4n_info)) {
            struct rdna4n_info info;
            memset(&info, 0, sizeof(info));
            info.abi_version = GARNET_NATIVE_ABI_VERSION;
            info.flags = GM_GRNT_INFO_FLAG_READY | RDNA4N_CAP_TIMELINE_SYNCOBJ |
                         RDNA4N_CAP_SEQNO_RO_PAGE | RDNA4N_CAP_VRAM_PRESSURE |
                         GM_GRNT_INFO_FLAG_DISPLAY_ACTIVE;
            info.vram_pressure_level = s->vram_pressure_level;
            info.vram_pressure_util_permille = s->vram_util_permille;
            info.vram_free_bytes = s->vram_free_bytes;
            info.vram_budget_bytes = s->vram_budget_bytes;
            memcpy(stout, &info, sizeof(info));
            *stoutsz = sizeof(info);
            return 0;
        }
    }
    return -1;
}

typedef struct {
    pthread_mutex_t mu;
    _Atomic bool    open_done;
    bool            ok;
    uint32_t        attempts;
    uint32_t        succeed_on_attempt;
    _Atomic bool    surf_ready;
    uint32_t        surf_init_count;
} retryable_open_state_t;

static bool retryable_open_step(retryable_open_state_t *st) {
    if (atomic_load_explicit(&st->open_done, memory_order_acquire)) return st->ok;
    pthread_mutex_lock(&st->mu);
    if (!atomic_load_explicit(&st->open_done, memory_order_acquire)) {
        st->attempts++;
        if (st->attempts >= st->succeed_on_attempt) {
            st->ok = true;
            atomic_store_explicit(&st->open_done, true, memory_order_release);
        }
    }
    bool ok = st->ok;
    pthread_mutex_unlock(&st->mu);
    return ok;
}

static bool retryable_surface_ensure(retryable_open_state_t *st) {
    if (atomic_load_explicit(&st->surf_ready, memory_order_acquire)) return true;
    pthread_mutex_lock(&st->mu);
    if (!st->ok) {
        pthread_mutex_unlock(&st->mu);
        return false;
    }
    if (!atomic_load_explicit(&st->surf_ready, memory_order_relaxed)) {
        st->surf_init_count++;
        atomic_store_explicit(&st->surf_ready, true, memory_order_release);
    }
    pthread_mutex_unlock(&st->mu);
    return true;
}

static void *retryable_create_resource(retryable_open_state_t *st) {
    if (!st->ok) (void)retryable_open_step(st);
    if (!st->ok) return NULL;
    return (void *)st;
}

static void test_ws_radv_session_routing_and_retryable_open(void) {
    /* 1. WindowServer 'GRNT' reuse via single RADV session callback (no second IOServiceOpen). */
    fake_radv_session_ctx_t sess;
    memset(&sess, 0, sizeof(sess));
    sess.vram_pressure_level = RDNA4N_VRAM_PRESSURE_WARN;
    sess.vram_util_permille = 835u;
    sess.vram_free_bytes = UINT64_C(2) << 30;
    sess.vram_budget_bytes = UINT64_C(16) << 30;

    gm_platform_ops_t plat = gm_platform_posix_default();
    plat.ctx = &sess;
    plat.grnt_call_fn = fake_radv_grnt_probe_call;

    gm_grnt_probe_t probe;
    assert(gm_gate_probe_grnt(&plat, &probe));
    assert(probe.ok && probe.has_vram_pressure && probe.has_timeline_syncobj && probe.has_seqno_ro_page);
    assert(probe.vram_pressure_level == RDNA4N_VRAM_PRESSURE_WARN);
    assert(sess.hello_calls == 1u && sess.queryinfo_calls == 1u);

    /* Without borrowed io_connect_t (map_memory == NULL), timeline sync & VRAM pressure still work
     * cleanly via radvRdna4nCall while seqno page declines cleanly instead of failing the session. */
    gm_grnt_tier_ops_t radv_only_ops = {
        .ctx = &sess.tier,
        .call_method = fake_call,
        .call_async_method = NULL,
        .map_memory = NULL,
        .unmap_memory = NULL,
        .now_ns = fake_now,
    };
    gm_seqno_page_t sp;
    assert(!gm_seqno_page_attach(&sp, &radv_only_ops, probe.info_flags));

    gm_timeline_sync_t ts;
    gm_timeline_sync_init(&ts, &radv_only_ops, probe.info_flags);
    assert(ts.capable && !ts.async_capable);
    uint32_t h = 0u;
    uint64_t new_val = 0ull;
    assert(gm_timeline_create(&ts, 5ull, false, &h) && h == 7u);
    assert(gm_timeline_signal(&ts, h, 9ull, &new_val) && new_val == 9ull);
    uint64_t v = 0ull;
    uint32_t st_flags = 0u;
    assert(gm_timeline_query(&ts, h, &v, &st_flags) && v == 9ull);
    assert(gm_timeline_destroy(&ts, h));

    struct rdna4n_info snap;
    memset(&snap, 0, sizeof(snap));
    snap.flags = probe.info_flags;
    snap.vram_pressure_level = probe.vram_pressure_level;
    snap.vram_pressure_util_permille = probe.vram_pressure_util_permille;
    snap.vram_free_bytes = probe.vram_free_bytes;
    snap.vram_budget_bytes = probe.vram_budget_bytes;
    gm_vram_pressure_state_t vp;
    gm_vram_pressure_update(&vp, &snap);
    assert(vp.supported && vp.level == RDNA4N_VRAM_PRESSURE_WARN && vp.reap_recycled && !vp.shed_caches);

    /* 2. Retryable open + nil resource return + surface init gating when !ok. */
    retryable_open_state_t ro;
    memset(&ro, 0, sizeof(ro));
    pthread_mutex_init(&ro.mu, NULL);
    ro.succeed_on_attempt = 3u;

    assert(!retryable_open_step(&ro));
    assert(!retryable_surface_ensure(&ro)); /* Must NOT permanently latch while !ok */
    assert(ro.surf_init_count == 0u);
    assert(retryable_create_resource(&ro) == NULL); /* Attempt #2 still transient failure -> nil */
    assert(!retryable_surface_ensure(&ro));
    assert(ro.surf_init_count == 0u);

    /* Attempt #3 succeeds -> resource creation & surface init now succeed and latch cleanly. */
    assert(retryable_create_resource(&ro) != NULL);
    assert(ro.attempts == 3u && ro.ok);
    assert(retryable_open_step(&ro) && ro.attempts == 3u); /* Latched once ok */
    assert(retryable_surface_ensure(&ro) && ro.surf_init_count == 1u);
    assert(retryable_surface_ensure(&ro) && ro.surf_init_count == 1u);
    pthread_mutex_destroy(&ro.mu);
}

typedef struct {
    bool     called;
    int      kr;
    uint64_t val;
} shared_ev_wake_rec_t;

static void shared_ev_wake_cb(void *refcon, int kr, uint64_t val) {
    shared_ev_wake_rec_t *r = (shared_ev_wake_rec_t *)refcon;
    r->called = true;
    r->kr = kr;
    r->val = val;
}

static void test_shared_event_timeline_chaining_and_coherence(void) {
    fake_tier_ctx_t ft;
    memset(&ft, 0, sizeof(ft));
    ft.now_ns = 1000000ull;

    gm_grnt_tier_ops_t ops = {
        .ctx = &ft,
        .call_method = fake_call,
        .call_async_method = fake_async,
        .map_memory = NULL,
        .unmap_memory = NULL,
        .now_ns = fake_now,
    };

    gm_timeline_sync_t ts;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.capable && ts.async_capable);

    /* Shared event timeline syncobj creation + export token for Vulkan semaphore import. */
    uint32_t h = 0u;
    uint64_t token = 0ull;
    assert(gm_timeline_create(&ts, 0ull, true, &h) && h == 7u);
    assert(gm_timeline_export(&ts, h, &token) && token == UINT64_C(0xCAFEBABE12345678));

    /* CPU setSignaledValue coherence: advancing kernel timeline satisfies waits <= value. */
    uint64_t new_val = 0ull;
    uint64_t cur_val = 0ull;
    assert(gm_timeline_signal(&ts, h, 3ull, &new_val) && new_val == 3ull);
    assert(gm_timeline_query(&ts, h, &cur_val, NULL) && cur_val == 3ull);
    ft.async_already_signaled = true;
    shared_ev_wake_rec_t rec = {0};
    assert(gm_timeline_wait_async(&ts, h, 3ull, shared_ev_wake_cb, &rec) == GM_TL_WAIT_SATISFIED);
    assert(!rec.called);

    /* GPU signal propagation: arm async wake for future value 7, simulate GPU signal, verify wake + query. */
    ft.async_already_signaled = false;
    assert(gm_timeline_wait_async(&ts, h, 7ull, shared_ev_wake_cb, &rec) == GM_TL_WAIT_ARMED);
    assert(!rec.called && ft.armed_cb != NULL);
    assert(gm_timeline_signal(&ts, h, 7ull, &new_val) && new_val == 7ull);
    ft.armed_cb(ft.armed_refcon, 0, 7ull);
    assert(rec.called && rec.kr == 0 && rec.val == 7ull);
    assert(gm_timeline_query(&ts, h, &cur_val, NULL) && cur_val == 7ull);

    /* Poisoned timeline reports GM_TL_WAIT_POISONED without falsely advancing host value. */
    ft.timeline_state = RDNA4N_TIMELINE_STATE_POISONED;
    assert(gm_timeline_wait_sync(&ts, h, 9ull, UINT64_C(1000000000), &cur_val) == GM_TL_WAIT_POISONED);
    assert(cur_val == 7ull);
    assert(gm_timeline_destroy(&ts, h));

    /* Verify escape hatch & GPU chaining entrypoints are wired in garnet_commands.m. */
    FILE *cfp = fopen("../garnet_commands.m", "rb");
    if (!cfp) cfp = fopen("src/garnet-metal/garnet_commands.m", "rb");
    assert(cfp != NULL);
    assert(fseek(cfp, 0, SEEK_END) == 0);
    long clen = ftell(cfp);
    assert(clen > 0);
    rewind(cfp);
    char *cbuf = (char *)malloc((size_t)clen + 1u);
    assert(cbuf != NULL);
    assert(fread(cbuf, 1u, (size_t)clen, cfp) == (size_t)clen);
    cbuf[clen] = '\0';
    fclose(cfp);
    assert(strstr(cbuf, "GARNET_NO_SHARED_EVENT_TIMELINE") != NULL);
    assert(strstr(cbuf, "radv_import_timeline_syncobj_v1") != NULL);
    assert(strstr(cbuf, "rdna4_event_prepare_gpu_wait") != NULL);
    assert(strstr(cbuf, "rdna4_event_prepare_gpu_signal") != NULL);
    assert(strstr(cbuf, "gm_timeline_signal_is_fresh") != NULL);
    assert(strstr(cbuf, "rdna4_event_propagate_gpu_signal_async") != NULL);
    assert(strstr(cbuf, "_cpuSigVal") != NULL);
    free(cbuf);

    /* Verify standin upload capture waits on pending IOSurface publish before reading seed/pixels. */
    FILE *tfp = fopen("../garnet_textures.m", "rb");
    if (!tfp) tfp = fopen("src/garnet-metal/garnet_textures.m", "rb");
    assert(tfp != NULL);
    assert(fseek(tfp, 0, SEEK_END) == 0);
    long tlen = ftell(tfp);
    assert(tlen > 0);
    rewind(tfp);
    char *tbuf = (char *)malloc((size_t)tlen + 1u);
    assert(tbuf != NULL);
    assert(fread(tbuf, 1u, (size_t)tlen, tfp) == (size_t)tlen);
    tbuf[tlen] = '\0';
    fclose(tfp);
    const char *cap_fn = strstr(tbuf, "rdna4_ios_capture_uploads(");
    assert(cap_fn != NULL);
    const char *wait_pub = strstr(cap_fn, "rdna4_ios_wait_pending_publish");
    const char *cap_surf = strstr(cap_fn, "gm_capture_surface");
    assert(wait_pub != NULL && cap_surf != NULL && wait_pub < cap_surf);
    assert(strstr(tbuf, "gm_ioaccel_vram_destroy_batch_async_cb") != NULL);
    assert(strstr(tbuf, "gm_ios_staging_release_batch_async_cb") != NULL);
    assert(strstr(tbuf, "gm_ioaccel_vram_cache_observe_miss") != NULL);
    assert(strstr(tbuf, "gm_ios_staging_cache_observe_miss") != NULL);
    free(tbuf);
}

typedef struct {
    struct rdna4n_timeline_ro_page *page;
    uint32_t                        handle;
    _Atomic bool                    started;
    _Atomic bool                    stop;
} ro_aba_writer_ctx_t;

static void *ro_aba_writer_thread(void *arg) {
    ro_aba_writer_ctx_t *w = (ro_aba_writer_ctx_t *)arg;
    struct rdna4n_timeline_ro_slot *slot = &w->page->slots[w->handle - 1u];
    atomic_store_explicit(&w->started, true, memory_order_release);
    for (uint64_t iter = 1ull; !atomic_load_explicit(&w->stop, memory_order_relaxed); ++iter) {
        const uint64_t gen = (iter & 1ull) ? 1ull : 2ull;
        const uint64_t val = (gen << 48) | iter;
        /* Kernel destroy/recycle protocol: clear handle_gen -> write value -> publish new gen. */
        __atomic_store_n(&slot->handle_gen, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->value, val, __ATOMIC_RELEASE);
        __atomic_store_n(&slot->handle_gen, (gen << 32) | (uint64_t)w->handle, __ATOMIC_RELEASE);
    }
    return NULL;
}

/* The value load of a slot faults exactly once. The handler recycles the slot, so the reader has
 * already seen the old generation and is about to read the value of the next one. */
static struct {
    struct rdna4n_timeline_ro_slot *slot;
    void                           *page;
    size_t                          page_size;
    uint64_t                        next_gen;
    uint64_t                        next_value;
    volatile sig_atomic_t           faults;
} g_ro_recycle;

static void ro_recycle_on_fault(int sig, siginfo_t *info, void *uc) {
    (void)uc;
    const uintptr_t at = (uintptr_t)info->si_addr;
    const uintptr_t lo = (uintptr_t)g_ro_recycle.page;
    if (at < lo || at >= lo + g_ro_recycle.page_size || g_ro_recycle.faults != 0 ||
        mprotect(g_ro_recycle.page, g_ro_recycle.page_size, PROT_READ | PROT_WRITE) != 0) {
        signal(sig, SIG_DFL);
        return;
    }
    g_ro_recycle.faults = 1;
    __atomic_store_n(&g_ro_recycle.slot->handle_gen, 0ull, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ro_recycle.slot->value, g_ro_recycle.next_value, __ATOMIC_RELEASE);
    __atomic_store_n(&g_ro_recycle.slot->handle_gen, g_ro_recycle.next_gen, __ATOMIC_RELEASE);
}

static void test_timeline_ro_rejects_recycle_between_loads(void) {
    typedef struct rdna4n_timeline_ro_slot slot_t;
    RDNA4N_STATIC_ASSERT(offsetof(slot_t, value) == 0u && offsetof(slot_t, handle_gen) == 8u,
                         "value must precede handle_gen for the page split below");
    const uint32_t h = 7u;
    const size_t ps = (size_t)sysconf(_SC_PAGESIZE);
    uint8_t *map = mmap(NULL, 2u * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(map != MAP_FAILED);

    /* Put the page boundary between value (first page) and handle_gen (second page). */
    const size_t slot_off = offsetof(struct rdna4n_timeline_ro_page, slots) + (h - 1u) * sizeof(slot_t);
    struct rdna4n_timeline_ro_page *pg =
        (struct rdna4n_timeline_ro_page *)(void *)(map + ps - 8u - slot_off);
    gm_timeline_sync_t ts;
    memset(&ts, 0, sizeof(ts));
    ts.tl_ro_page = pg;
    ts.tl_ro_slots = 64u;
    slot_t *slot = &pg->slots[h - 1u];

    struct sigaction sa, old_segv, old_bus;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = ro_recycle_on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    assert(sigaction(SIGSEGV, &sa, &old_segv) == 0 && sigaction(SIGBUS, &sa, &old_bus) == 0);

    const uint64_t old_gen = (UINT64_C(1) << 32) | h;
    const uint64_t next_gens[] = {(UINT64_C(2) << 32) | h, 0ull, old_gen};
    for (uint32_t i = 0u; i < 3u; ++i) {
        slot->value = 11ull;
        slot->handle_gen = old_gen;
        g_ro_recycle.slot = slot;
        g_ro_recycle.page = map;
        g_ro_recycle.page_size = ps;
        g_ro_recycle.next_gen = next_gens[i];
        g_ro_recycle.next_value = 22ull;
        g_ro_recycle.faults = 0;
        assert(mprotect(map, ps, PROT_NONE) == 0);
        uint64_t v = 77ull;
        const bool ok = gm_timeline_sync_try_read_ro(&ts, h, &v);
        assert(g_ro_recycle.faults == 1);
        /* Recycled or destroyed: reject and leave the output alone. Unchanged generation: accept. */
        if (next_gens[i] == old_gen) assert(ok && v == 22ull);
        else assert(!ok && v == 77ull);
    }

    assert(sigaction(SIGSEGV, &old_segv, NULL) == 0 && sigaction(SIGBUS, &old_bus, NULL) == 0);
    assert(munmap(map, 2u * ps) == 0);
}

static void test_timeline_ro_page_zero_syscall_and_fallback(void) {
    fake_tier_ctx_t f;
    memset(&f, 0, sizeof(f));
    f.now_ns = 1000ull;
    f.step_ns = RDNA4N_WAIT_CAP_NS;
    f.timeline_val = 55ull;
    f.timeline_state = RDNA4N_TIMELINE_STATE_SHARED;

    gm_grnt_tier_ops_t ops = {
        .ctx = &f,
        .call_method = fake_call,
        .call_async_method = fake_async,
        .map_memory = fake_map,
        .unmap_memory = fake_unmap,
        .now_ns = fake_now,
    };

    /* 1. Older kext without 0x80000004 support leaves tl_ro_page == NULL and falls back cleanly. */
    gm_timeline_sync_t ts;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.capable && ts.tl_ro_page == NULL && f.unmap_calls == 0u);
    uint64_t val = 0ull;
    assert(gm_timeline_query(&ts, 7u, &val, NULL) && val == 55ull && f.query_calls == 1u);
    gm_timeline_sync_destroy(&ts);

    /* 2. Corrupted magic, bad version, invalid slot_count, and wrong size fail closed + unmap. */
    f.tl_ro_supported = true;
    f.tl_ro_page.magic = 0xDEADBEEFu;
    f.tl_ro_page.version = RDNA4N_TIMELINE_RO_VERSION;
    f.tl_ro_page.slot_count = 64u;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.tl_ro_page == NULL && f.unmap_calls == 1u);
    assert(gm_timeline_query(&ts, 7u, &val, NULL) && val == 55ull && f.query_calls == 2u);

    f.tl_ro_page.magic = RDNA4N_TIMELINE_RO_MAGIC;
    f.tl_ro_page.version = 99u;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.tl_ro_page == NULL && f.unmap_calls == 2u);

    f.tl_ro_page.version = RDNA4N_TIMELINE_RO_VERSION;
    f.tl_ro_page.slot_count = 0u;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.tl_ro_page == NULL && f.unmap_calls == 3u);

    f.tl_ro_page.slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS + 1u;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.tl_ro_page == NULL && f.unmap_calls == 4u);

    f.tl_ro_page.slot_count = 64u;
    f.tl_ro_map_size_override = 2048u;
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.tl_ro_page == NULL && f.unmap_calls == 5u);
    f.tl_ro_map_size_override = 0u;

    /* 3. Valid 4 KiB 'GRTL' v1 page: zero-syscall query and already-satisfied waits hit 0 ioctls. */
    gm_timeline_sync_init(&ts, &ops, RDNA4N_CAP_TIMELINE_SYNCOBJ);
    assert(ts.capable && ts.tl_ro_page == &f.tl_ro_page && ts.tl_ro_slots == 64u);
    assert(f.last_map_handle == RDNA4N_MEM_TIMELINE_RO_PAGE && f.last_map_ro);

    const uint32_t h = 7u;
    f.tl_ro_page.slots[h - 1u].value = 42ull;
    f.tl_ro_page.slots[h - 1u].handle_gen = (UINT64_C(1) << 32) | h;
    f.query_calls = 0u;
    f.wait_calls = 0u;
    f.async_calls = 0u;

    assert(gm_timeline_query(&ts, h, &val, NULL) && val == 42ull);
    assert(f.query_calls == 0u && atomic_load(&ts.ro_query_hits) == 1ull);

    /* Advancing counter in shared page is visible immediately with 0 syscalls. */
    __atomic_store_n(&f.tl_ro_page.slots[h - 1u].value, 99ull, __ATOMIC_RELEASE);
    assert(gm_timeline_query(&ts, h, &val, NULL) && val == 99ull && f.query_calls == 0u);

    /* Already-satisfied sync & async waits return SATISFIED with 0 kernel wait ioctls. */
    assert(gm_timeline_wait_sync(&ts, h, 99ull, 1000000ull, &val) == GM_TL_WAIT_SATISFIED);
    assert(val == 99ull && f.wait_calls == 0u);
    uint64_t cb_val = 0ull;
    assert(gm_timeline_wait_async(&ts, h, 99ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_SATISFIED);
    assert(f.async_calls == 0u);

    /* Unsatisfied future value still blocks via kernel TIMELINE_WAIT / TIMELINE_WAIT_ASYNC. */
    f.satisfy_on_wait_call = 1u;
    assert(gm_timeline_wait_sync(&ts, h, 120ull, 1000000ull, &val) == GM_TL_WAIT_SATISFIED);
    assert(val == 120ull && f.wait_calls == 1u);
    f.async_already_signaled = false;
    assert(gm_timeline_wait_async(&ts, h, 150ull, dummy_async_cb, &cb_val) == GM_TL_WAIT_ARMED);
    assert(f.async_calls == 1u);

    /* Query requesting explicit kernel state_flags falls through to TIMELINE_QUERY. */
    uint32_t st_flags = 0u;
    f.timeline_val = 120ull;
    assert(gm_timeline_query(&ts, h, &val, &st_flags) && val == 120ull);
    assert(st_flags == RDNA4N_TIMELINE_STATE_SHARED && f.query_calls == 1u);

    /* 4. Cleared handle_gen, mismatched handle, and out-of-range handles fall back cleanly. */
    f.tl_ro_page.slots[h - 1u].handle_gen = 0ull;
    assert(!gm_timeline_sync_try_read_ro(&ts, h, &val));
    assert(gm_timeline_query(&ts, h, &val, NULL) && val == 120ull && f.query_calls == 2u);

    f.tl_ro_page.slots[h - 1u].handle_gen = (UINT64_C(2) << 32) | (h + 1u);
    assert(!gm_timeline_sync_try_read_ro(&ts, h, &val));
    assert(gm_timeline_query(&ts, h, &val, NULL) && val == 120ull && f.query_calls == 3u);

    assert(!gm_timeline_sync_try_read_ro(&ts, 0u, &val));
    assert(!gm_timeline_sync_try_read_ro(&ts, 65u, &val));
    assert(!gm_timeline_sync_try_read_ro(&ts, RDNA4N_TIMELINE_RO_MAX_SLOTS + 1u, &val));
    assert(gm_timeline_query(&ts, 65u, &val, NULL) && val == 120ull && f.query_calls == 4u);

    /* 5. Concurrent ABA generation flip: reader never accepts a torn value across generations. */
    f.tl_ro_page.slots[h - 1u].value = (UINT64_C(1) << 48);
    f.tl_ro_page.slots[h - 1u].handle_gen = (UINT64_C(1) << 32) | h;
    ro_aba_writer_ctx_t wctx = { .page = &f.tl_ro_page, .handle = h };
    atomic_init(&wctx.started, false);
    atomic_init(&wctx.stop, false);
    pthread_t wtid;
    assert(pthread_create(&wtid, NULL, ro_aba_writer_thread, &wctx) == 0);
    while (!atomic_load_explicit(&wctx.started, memory_order_acquire)) {}
    uint32_t ok_reads = 0u;
    for (uint32_t i = 0u; i < 50000u || (ok_reads == 0u && i < 100000000u); ++i) {
        uint64_t rv = 0ull;
        if (gm_timeline_sync_try_read_ro(&ts, h, &rv)) {
            const uint64_t tag = rv >> 48;
            assert(tag == 1ull || tag == 2ull);
            ok_reads++;
        } else {
            /* The writer may be descheduled mid-flip; let it publish on busy or single-core hosts. */
            sched_yield();
        }
    }
    atomic_store_explicit(&wctx.stop, true, memory_order_release);
    assert(pthread_join(wtid, NULL) == 0);
    assert(ok_reads > 0u);
    assert(gm_timeline_sync_try_read_ro(&ts, h, &val) && val == f.tl_ro_page.slots[h - 1u].value);

    const uint32_t unmaps_before = f.unmap_calls;
    gm_timeline_sync_destroy(&ts);
    assert(ts.tl_ro_page == NULL && f.unmap_calls == unmaps_before + 1u);
}

int main(void) {
    test_timeline_syncobj_and_async_notify();
    test_seqno_ro_page_and_bar2_deny();
    test_timeline_ro_page_zero_syscall_and_fallback();
    test_timeline_ro_rejects_recycle_between_loads();
    test_vram_pressure_and_mes_umq();
    test_ws_radv_session_routing_and_retryable_open();
    test_shared_event_timeline_chaining_and_coherence();
    printf("PASS test-core-timeline-sync\n");
    return 0;
}
