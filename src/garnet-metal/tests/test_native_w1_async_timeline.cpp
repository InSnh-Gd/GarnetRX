/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_w1_async_timeline.cpp - Offline Linux ASan+UBSan verification for
 * Wave 1 Track 1:
 *   - 'GRTL' (0x80000004) RO timeline page validation & lock-free acquire reads
 *   - Zero-trap NativeTimelineEvent::completed_seq() / is_satisfied() / wait()
 *   - Clean fallback when 'GRTL' page is absent or behind target
 *   - GARNET_NATIVE_SYNC_SUBMIT=1 kill-switch (default async enabled)
 *   - Bounded NativeInFlightRing allocation, backpressure, abort, drain, timeout
 *   - FIFO NativeStagingRing setBytes: lifetime retention & safe wrap reclamation
 *   - Cross-queue submit_with_timelines DAG forwarding, elision & fail-closed checks
 *   - TimelineEventState::observe_external() listener wakeup & poison safety
 */
#include "native/gm_native_mtl_heap_sync_state.h"
#include "native/gm_native_sync.h"

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const char *label) {
    if (cond) {
        ++g_pass;
        std::printf("[PASS] %s\n", label);
    } else {
        ++g_fail;
        std::fprintf(stderr, "[FAIL] %s\n", label);
    }
}

struct FakeTimelineCtx {
    rdna4n_timeline_ro_page ro_page = {};
    size_t map_size = sizeof(rdna4n_timeline_ro_page);
    int map_rc = 0;
    int map_calls = 0;
    int unmap_calls = 0;
    uint32_t last_map_handle = 0u;
    uint32_t next_handle = 1u;

    int query_calls = 0;
    int wait_calls = 0;
    int signal_calls = 0;
    int submit_calls = 0;
    int submit_rc = 0;
    uint64_t next_seqno = 100ull;

    std::unordered_map<uint32_t, uint64_t> values;
    std::unordered_map<uint32_t, uint32_t> gens;
    std::vector<gm::native::NativeTimelineDep> last_waits;
    std::vector<gm::native::NativeTimelineDep> last_signals;

    void init_valid_ro_page() {
        std::memset(&ro_page, 0, sizeof(ro_page));
        ro_page.magic = RDNA4N_TIMELINE_RO_MAGIC;
        ro_page.version = RDNA4N_TIMELINE_RO_VERSION;
        ro_page.slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS;
    }

    void publish_ro(uint32_t handle, uint64_t val) {
        assert(handle >= 1u && handle <= RDNA4N_TIMELINE_RO_MAX_SLOTS);
        uint32_t gen = gens[handle];
        if (gen == 0u) {
            gen = 1u;
            gens[handle] = gen;
        }
        auto &slot = ro_page.slots[handle - 1u];
        const uint64_t hg = static_cast<uint64_t>(handle) | (static_cast<uint64_t>(gen) << 32);
        __atomic_store_n(&slot.value, val, __ATOMIC_RELEASE);
        __atomic_store_n(&slot.handle_gen, hg, __ATOMIC_RELEASE);
    }

    void recycle_ro_slot(uint32_t handle) {
        assert(handle >= 1u && handle <= RDNA4N_TIMELINE_RO_MAX_SLOTS);
        gens[handle] += 1u;
        auto &slot = ro_page.slots[handle - 1u];
        __atomic_store_n(&slot.handle_gen, 0ull, __ATOMIC_RELEASE);
        __atomic_store_n(&slot.value, 0ull, __ATOMIC_RELEASE);
    }
};

int fake_create(void *ctx, uint64_t initial_value, uint32_t, uint32_t *out_handle) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    const uint32_t h = f->next_handle++;
    f->values[h] = initial_value;
    f->gens[h] = 1u;
    *out_handle = h;
    return 0;
}

int fake_destroy(void *ctx, uint32_t handle) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    f->values.erase(handle);
    return 0;
}

int fake_query(void *ctx, uint32_t handle, uint64_t *out_value, uint64_t *out_flags) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    ++f->query_calls;
    auto it = f->values.find(handle);
    if (it == f->values.end()) return -EINVAL;
    *out_value = it->second;
    *out_flags = 0ull;
    return 0;
}

int fake_signal(void *ctx, uint32_t handle, uint64_t value, uint64_t *out_new_value) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    ++f->signal_calls;
    f->values[handle] = value;
    *out_new_value = value;
    return 0;
}

int fake_wait(void *ctx, uint32_t handle, uint64_t target, uint64_t,
              bool *out_sat, uint64_t *out_cur) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    ++f->wait_calls;
    auto it = f->values.find(handle);
    if (it == f->values.end()) return -EINVAL;
    *out_cur = it->second;
    *out_sat = (it->second >= target);
    return 0;
}

int fake_submit(void *ctx, uint32_t, const gm::native::NativeSubmitIb *, uint32_t,
                const gm::native::NativeTimelineDep *waits, uint32_t num_waits,
                const gm::native::NativeTimelineDep *signals, uint32_t num_signals,
                uint64_t, gm::native::NativeTimelineSubmitOut *out) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    ++f->submit_calls;
    if (f->submit_rc != 0) return f->submit_rc;
    f->last_waits.assign(waits, waits + num_waits);
    f->last_signals.assign(signals, signals + num_signals);
    out->seqno = (1ull << 59) | (f->next_seqno++);
    out->flags = 0u;
    out->deferred_id = num_waits ? 1u : 0u;
    return 0;
}

int fake_map_ro(void *ctx, uint32_t mem_handle, void **out_addr, size_t *out_size) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    ++f->map_calls;
    f->last_map_handle = mem_handle;
    if (f->map_rc != 0) return f->map_rc;
    *out_addr = &f->ro_page;
    *out_size = f->map_size;
    return 0;
}

int fake_unmap_ro(void *ctx, uint32_t, void *) {
    auto *f = static_cast<FakeTimelineCtx *>(ctx);
    ++f->unmap_calls;
    return 0;
}

gm::native::NativeTimelineBackendOps make_fake_ops(FakeTimelineCtx &f) {
    gm::native::NativeTimelineBackendOps ops{};
    ops.create = fake_create;
    ops.destroy = fake_destroy;
    ops.query = fake_query;
    ops.signal = fake_signal;
    ops.wait = fake_wait;
    ops.submit_timeline = fake_submit;
    ops.map_ro_page = fake_map_ro;
    ops.unmap_ro_page = fake_unmap_ro;
    ops.ctx = &f;
    return ops;
}

void test_grtl_ro_page_validation() {
    FakeTimelineCtx f;
    f.init_valid_ro_page();
    auto ops = make_fake_ops(f);

    check(gm::native::kMemTimelineRoPage == 0x80000004u, "GRTL handle is 0x80000004");
    check(gm::native::kMemTimelineRoPage != gm::native::kMemBar2DoorbellDeny,
          "GRTL handle distinct from BAR2 Page 0 deny handle");

    gm::native::NativeTimelineRoPage ro;

    /* Bad magic fails closed and unmaps immediately. */
    f.ro_page.magic = 0xDEADBEEFu;
    check(!ro.attach(ops) && !ro.is_attached() && f.unmap_calls == 1,
          "GRTL bad magic fails closed and unmaps");

    /* Bad version fails closed and unmaps immediately. */
    f.init_valid_ro_page();
    f.ro_page.version = 99u;
    check(!ro.attach(ops) && !ro.is_attached() && f.unmap_calls == 2,
          "GRTL bad version fails closed and unmaps");

    /* Bad slot count (0 and >252) fail closed. */
    f.init_valid_ro_page();
    f.ro_page.slot_count = 0u;
    check(!ro.attach(ops) && !ro.is_attached() && f.unmap_calls == 3,
          "GRTL zero slot_count fails closed");
    f.ro_page.slot_count = RDNA4N_TIMELINE_RO_MAX_SLOTS + 1u;
    check(!ro.attach(ops) && !ro.is_attached() && f.unmap_calls == 4,
          "GRTL oversized slot_count fails closed");

    /* Wrong mapping size fails closed. */
    f.init_valid_ro_page();
    f.map_size = 2048u;
    check(!ro.attach(ops) && !ro.is_attached() && f.unmap_calls == 5,
          "GRTL wrong mapping size fails closed");

    /* Valid page attaches cleanly and detaches once. */
    f.map_size = sizeof(rdna4n_timeline_ro_page);
    check(ro.attach(ops) && ro.is_attached() && ro.slot_count() == RDNA4N_TIMELINE_RO_MAX_SLOTS,
          "GRTL valid page attaches cleanly");
    check(f.last_map_handle == 0x80000004u, "GRTL maps exact handle 0x80000004");

    /* Unbound and out-of-bounds handles miss cleanly. */
    uint64_t val = 999ull;
    check(!ro.try_read(0u, val), "GRTL handle 0 misses cleanly");
    check(!ro.try_read(RDNA4N_TIMELINE_RO_MAX_SLOTS + 1u, val), "GRTL OOB handle misses cleanly");
    check(!ro.try_read(1u, val), "GRTL unbound slot misses cleanly");

    /* Published slot reads lock-free with exact 64-bit monotonic value. */
    f.publish_ro(3u, 0x0000000200000042ull);
    check(ro.try_read(3u, val) && val == 0x0000000200000042ull,
          "GRTL published 64-bit value reads cleanly");
    check(ro.completed_seq(3u) == 0x0000000200000042ull,
          "GRTL completed_seq matches published value");

    /* Recycled slot misses cleanly. */
    f.recycle_ro_slot(3u);
    check(!ro.try_read(3u, val), "GRTL recycled slot returns miss");

    /* Borrowed raw attach does not invoke unmap on detach. */
    const int unmaps_before = f.unmap_calls;
    ro.detach();
    check(f.unmap_calls == unmaps_before + 1, "GRTL owned attach unmaps on detach");
    check(ro.attach_raw(&f.ro_page, sizeof(f.ro_page)), "GRTL attach_raw succeeds");
    ro.detach();
    check(f.unmap_calls == unmaps_before + 1, "GRTL borrowed raw attach never unmaps");
}

void test_grtl_zero_trap_and_fallback() {
    FakeTimelineCtx f;
    f.init_valid_ro_page();
    auto ops = make_fake_ops(f);

    gm::native::NativeTimelineRoPage ro;
    check(ro.attach(ops), "RO page attached for event test");

    gm::native::NativeTimelineEvent ev;
    std::string err;
    check(ev.create(ops, 0ull, true, err), "NativeTimelineEvent created");
    ev.set_ro_page(&ro);

    /* Publish GPU progress ONLY on GRTL page (no CPU query trap yet). */
    f.publish_ro(ev.kernel_handle(), 10ull);
    check(ev.completed_seq() == 10ull, "event completed_seq reads GRTL directly");
    check(ev.is_satisfied(8ull), "event is_satisfied hits GRTL");
    check(ev.wait(10ull, 0ull) == gm::native::TimelineWaitStatus::Satisfied,
          "event wait hits GRTL fast path");
    check(f.query_calls == 0 && f.wait_calls == 0,
          "GRTL satisfied checks execute ZERO query/wait syscalls");
    check(ev.stats().ro_page_hits >= 1u, "GRTL ro_page_hits counter incremented");

    /* Target ahead of GRTL page cleanly falls back to backend wait/query. */
    f.values[ev.kernel_handle()] = 20ull;
    check(ev.wait(20ull, 1000000ull) == gm::native::TimelineWaitStatus::Satisfied,
          "event wait falls back cleanly when GRTL lags");
    check(f.wait_calls == 1, "fallback issued exactly one wait trap");

    /* Detached RO page continues working cleanly via fallback traps. */
    ev.set_ro_page(nullptr);
    f.values[ev.kernel_handle()] = 30ull;
    check(ev.is_satisfied(30ull) && f.query_calls == 1,
          "detached GRTL falls back to query trap");
}

void test_grtl_concurrent_monotonic() {
    FakeTimelineCtx f;
    f.init_valid_ro_page();
    gm::native::NativeTimelineRoPage ro;
    check(ro.attach_raw(&f.ro_page, sizeof(f.ro_page)), "concurrent GRTL attach_raw");

    std::atomic<bool> done{false};
    std::atomic<bool> torn_or_regressed{false};
    f.publish_ro(1u, 1ull);

    std::thread writer([&]() {
        for (uint64_t v = 2ull; v <= 50000ull; ++v) {
            f.publish_ro(1u, v);
        }
        done.store(true, std::memory_order_release);
    });

    std::thread reader([&]() {
        uint64_t prev = 0ull;
        while (!done.load(std::memory_order_acquire)) {
            uint64_t v = 0ull;
            if (ro.try_read(1u, v)) {
                if (v < prev || v > 50000ull) {
                    torn_or_regressed.store(true, std::memory_order_release);
                }
                prev = v;
            }
        }
    });

    writer.join();
    reader.join();
    check(!torn_or_regressed.load(std::memory_order_acquire),
          "concurrent GRTL reads are monotonic and tear-free");
    check(ro.completed_seq(1u) == 50000ull, "concurrent GRTL reaches final seq");
}

void test_sync_submit_kill_switch() {
    check(!gm::native::native_sync_submit_enabled(""), "kill-switch empty => async enabled");
    check(!gm::native::native_sync_submit_enabled("0"), "kill-switch 0 => async enabled");
    check(!gm::native::native_sync_submit_enabled("false"), "kill-switch false => async enabled");
    check(gm::native::native_sync_submit_enabled("1"), "kill-switch 1 => sync fallback");
    check(gm::native::native_sync_submit_enabled("true"), "kill-switch true => sync fallback");
    check(gm::native::native_sync_submit_enabled("TRUE"), "kill-switch TRUE => sync fallback");
    check(gm::native::native_sync_submit_enabled("yes"), "kill-switch yes => sync fallback");
}

void test_in_flight_ring_backpressure_and_retirement() {
    gm::native::NativeInFlightRing ring(4u);
    std::atomic<uint64_t> gpu_seq{0ull};

    auto is_done = [&](uint64_t s) { return gpu_seq.load(std::memory_order_acquire) >= s; };
    auto wait_none = [&](uint64_t, uint64_t) { return false; };

    uint32_t s[4] = {};
    for (uint32_t i = 0u; i < 4u; ++i) {
        check(ring.try_acquire(is_done, s[i]), "ring acquires unique slot while space remains");
        ring.commit(s[i], 10ull + i);
    }
    check(ring.in_flight_count() == 4u, "ring tracks all 4 in-flight slots");
    check(ring.oldest_in_flight_seq() == 10ull, "oldest_in_flight_seq returns 10");

    uint32_t extra = 0u;
    check(!ring.try_acquire(is_done, extra), "ring rejects 5th acquire while all slots in flight");

    /* Backpressure timeout fails closed honestly when GPU hasn't retired. */
    bool waited = false;
    check(!ring.acquire_with_backpressure(is_done, wait_none, 2000000ull, extra, &waited) && waited,
          "ring backpressure timeout fails closed");

    /* Backpressure waits until GPU retires oldest seq, then reclaims that exact slot. */
    std::thread gpu_sim([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        gpu_seq.store(10ull, std::memory_order_release);
    });
    auto wait_poll = [&](uint64_t target, uint64_t) {
        for (int i = 0; i < 200; ++i) {
            if (is_done(target)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    check(ring.acquire_with_backpressure(is_done, wait_poll, 2000000000ull, extra, &waited),
          "ring backpressure succeeds after oldest slot retires");
    gpu_sim.join();
    check(extra == s[0], "ring reused retired slot 0 (never active slot 1..3)");

    /* Abort returns uncommitted slot immediately. */
    ring.abort(extra);
    check(ring.in_flight_count() == 3u, "ring abort immediately releases uncommitted slot");

    /* Drain waits cleanly for all remaining in-flight slots. */
    std::thread gpu_drain([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        gpu_seq.store(13ull, std::memory_order_release);
    });
    check(ring.drain_all(is_done, wait_poll, 2000000000ull), "ring drain_all retires remaining slots");
    gpu_drain.join();
    check(ring.in_flight_count() == 0u, "ring idle after drain_all");
}

void test_staging_ring_lifetime_and_wrap() {
    gm::native::NativeStagingRing sr(1024u, 256u);
    gm::native::NativeStagingRing::Slice a, b, c, d, overflow;

    check(sr.try_alloc(100u, 0ull, a) && a.offset == 0u && a.size == 256u, "staging slice A at 0");
    check(sr.try_alloc(200u, 0ull, b) && b.offset == 256u && b.size == 256u, "staging slice B at 256");
    check(sr.try_alloc(300u, 0ull, c) && c.offset == 512u && c.size == 512u, "staging slice C at 512");
    check(!sr.try_alloc(16u, 0ull, overflow), "staging ring full rejects overwrite");

    /* Mark A=1, B=2, C=3. Advancing completed_seq to 1 frees ONLY A (never B or C). */
    sr.mark_submitted(a.ticket_id, 1ull);
    sr.mark_submitted(b.ticket_id, 2ull);
    sr.mark_submitted(c.ticket_id, 3ull);
    check(sr.reclaim(0ull) == 0u && sr.live_slices() == 3u, "staging retains all slices at seq 0");
    check(sr.reclaim(1ull) == 1u && sr.live_slices() == 2u, "staging reclaims only slice A at seq 1");

    /* Wrap allocation reuses freed offset 0 safely without touching B or C. */
    check(sr.try_alloc(128u, 1ull, d) && d.offset == 0u && d.size == 256u,
          "staging wraps safely to retired offset 0");
    sr.mark_submitted(d.ticket_id, 4ull);

    /* Cancelling uncommitted slice while head is still in flight preserves FIFO safety. */
    check(sr.reclaim(3ull) == 2u && sr.live_slices() == 1u, "staging reclaims B & C at seq 3");
    gm::native::NativeStagingRing::Slice e;
    check(sr.try_alloc(64u, 3ull, e), "staging alloc E after B & C retire");
    sr.cancel_uncommitted(e.ticket_id);
    check(sr.reclaim(3ull) == 0u, "cancelled E waits behind live D");
    check(sr.reclaim(4ull) == 2u && sr.used_bytes() == 0u, "retiring D reclaims D and cancelled E");
}

void test_cross_queue_submit_timeline_dag() {
    FakeTimelineCtx f;
    f.init_valid_ro_page();
    auto ops = make_fake_ops(f);

    gm::native::NativeTimelineRoPage ro;
    check(ro.attach(ops), "attach GRTL for DAG test");

    gm::native::NativeTimelineEvent wait_done, wait_pending, sig_ev;
    std::string err;
    check(wait_done.create(ops, 0ull, true, err), "create wait_done");
    check(wait_pending.create(ops, 0ull, true, err), "create wait_pending");
    check(sig_ev.create(ops, 0ull, false, err), "create sig_ev");
    wait_done.set_ro_page(&ro);
    wait_pending.set_ro_page(&ro);
    sig_ev.set_ro_page(&ro);

    /* wait_done already reached 5 on GRTL => elided with zero kernel wait dep! */
    f.publish_ro(wait_done.kernel_handle(), 5ull);
    f.publish_ro(wait_pending.kernel_handle(), 1ull);

    gm::native::NativeSubmitIb ib{};
    ib.va_start = 0x100000ull;
    ib.ib_bytes = 64u;
    ib.ip_type = 1u;

    gm::native::NativeTimelineSubmitOut out{};
    uint32_t elided = 0u;
    check(gm::native::submit_with_timelines(
              ops, 7u, &ib, 1u,
              {{&wait_done, 5ull, 0u}, {&wait_pending, 2ull, 0u}},
              {{&sig_ev, 9ull, 0u}},
              1000000000ull, out, &elided, err),
          "submit_with_timelines succeeds");
    check(elided == 1u, "GRTL-satisfied wait elided before kernel trap");
    check(f.last_waits.size() == 1u && f.last_waits[0].handle == wait_pending.kernel_handle() &&
              f.last_waits[0].value == 2ull,
          "unsatisfied wait forwarded verbatim to SUBMIT_TIMELINE");
    check(f.last_signals.size() == 1u && f.last_signals[0].handle == sig_ev.kernel_handle() &&
              f.last_signals[0].value == 9ull,
          "signal dep forwarded verbatim to SUBMIT_TIMELINE");
    check((out.seqno & (1ull << 59)) != 0ull, "returns real hardware UMQ ticket");

    /* Backend failure fails closed. */
    f.submit_rc = -EIO;
    check(!gm::native::submit_with_timelines(ops, 7u, &ib, 1u, {}, {{&sig_ev, 10ull, 0u}},
                                             1000000000ull, out, &elided, err),
          "submit_with_timelines fails closed on backend error");
    f.submit_rc = 0;

    /* Exceeding kTimelineMaxDeps fails closed. */
    std::vector<gm::native::NativeTimelineSubmitSignal> too_many;
    for (uint32_t i = 0u; i <= gm::native::kTimelineMaxDeps; ++i) {
        too_many.push_back({&sig_ev, i + 1ull, 0u});
    }
    check(!gm::native::submit_with_timelines(ops, 7u, &ib, 1u, {}, too_many,
                                             1000000000ull, out, &elided, err),
          "submit_with_timelines rejects > kTimelineMaxDeps signals");
}

void test_timeline_state_observe_external() {
    gm::native::mtl::TimelineEventState st(0ull);
    uint64_t l1 = 0, l2 = 0;
    bool sat = false, poisoned = false;
    (void)st.register_listener(5ull, l1, sat, poisoned);
    check(!sat && !poisoned, "listener l1 registered for value 5");
    (void)st.register_listener(10ull, l2, sat, poisoned);
    check(!sat && !poisoned, "listener l2 registered for value 10");

    std::vector<uint64_t> ready;
    check(st.observe_external(5ull, ready) && ready.size() == 1u && ready[0] == l1,
          "observe_external(5) wakes l1 only");
    /* Duplicate observation is harmless no-op and never re-fires l1. */
    check(!st.observe_external(5ull, ready) && ready.empty(),
          "duplicate observe_external(5) does not re-fire listener");
    /* Lower observation ignored cleanly. */
    check(!st.observe_external(3ull, ready) && st.value() == 5ull,
          "lower observe_external ignored");
    /* Higher observation wakes l2. */
    check(st.observe_external(12ull, ready) && ready.size() == 1u && ready[0] == l2 &&
              st.value() == 12ull,
          "observe_external(12) wakes l2");

    /* Poisoned event never advances from external observations. */
    std::vector<uint64_t> cancelled;
    st.poison("gpu hang", cancelled);
    check(!st.observe_external(100ull, ready) && st.value() == 12ull && st.is_poisoned(),
          "poisoned event rejects observe_external");
}

void test_umq_bit_and_sdma_timeline_order() {
    using namespace gm::native;
    constexpr uint64_t kUmq = 1ull << 59;
    constexpr uint64_t kKernelSdma = 1ull << 60;
    constexpr uint64_t kKernelCompute = 1ull << 62;
    check(DualTagRetiredSeq::is_umq(kUmq) &&
              DualTagRetiredSeq::is_umq(kUmq | kKernelCompute | 3ull),
          "DualTagRetiredSeq::is_umq true for UMQ (bit 59)");
    check(!DualTagRetiredSeq::is_umq(kKernelSdma | 1ull) &&
              !DualTagRetiredSeq::is_umq(kKernelCompute | 1ull) &&
              !DualTagRetiredSeq::is_umq(1ull),
          "DualTagRetiredSeq::is_umq false for kernel SDMA/Compute (bits 60/62)");

    QueueEngineState q{};
    q.last_compute_seq = 200ull;
    q.last_compute_tl_val = 9ull;
    const auto plan = plan_cross_engine_order(PendingGpuEngine::Sdma, q, CrossEngineCaps{true, true, true});
    check(!plan.has_cpu_wait() && plan.gpu_timeline_wait_val == 9ull && plan.emit_gpu_timeline_signal,
          "CrossEngineOrderPlan pipelines Compute->SDMA on GPU timeline with no CPU wait");
    const auto no_tl = plan_cross_engine_order(PendingGpuEngine::Sdma, q, CrossEngineCaps{true, false, true});
    check(no_tl.wait_compute_cpu && no_tl.compute_cpu_seq == 200ull && !no_tl.emit_gpu_timeline_signal,
          "CrossEngineOrderPlan falls back to CPU wait without SDMA timeline support");
}

void test_shared_deadline_and_slot_quarantine() {
    using namespace gm::native;
    NativeWaitDeadline deadline(20000000ull);
    const uint64_t first = deadline.remaining_ns();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const uint64_t second = deadline.remaining_ns();
    check(first > second && second > 0ull,
          "shared deadline decreases monotonically instead of resetting per wait");

    NativeInFlightRing ring(1u);
    uint32_t slot = 0u;
    check(ring.try_acquire([](uint64_t) { return false; }, slot),
          "quarantine test acquires initial slot");
    ring.commit(slot, 7ull);
    auto never_retires = [](uint64_t, uint64_t) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return false;
    };
    uint32_t replacement = 0u;
    check(!ring.acquire_with_backpressure(
              [](uint64_t) { return false; }, never_retires, 1000000ull, replacement) &&
              ring.quarantined_count() == 1u && ring.active_in_flight_count() == 0u,
          "deadline timeout quarantines a still-active slot and never reuses it");

    /* A transient timeout must not poison the process forever.  Once the original
     * GPU ticket retires, the quarantined slot is safe to reclaim and reuse. */
    check(ring.reclaim([](uint64_t seq) { return seq == 7ull; }) == 1u &&
              ring.quarantined_count() == 0u && ring.in_flight_count() == 0u,
          "retired quarantined slot is reclaimed instead of leaking permanently");
    check(ring.try_acquire([](uint64_t) { return false; }, replacement),
          "ring reuses a quarantined slot after confirmed retirement");
    ring.abort(replacement);

    /* Mixed UMQ (bit 59) and kernel-ring (tag=0) tickets must drain in commit
     * order, not numeric seqno order, so a lower kernel ticket committed later
     * cannot hide an older in-flight UMQ slot. */
    NativeInFlightRing mixed(2u);
    uint32_t s_umq = 0u, s_kern = 0u;
    check(mixed.try_acquire([](uint64_t) { return false; }, s_umq),
          "mixed-order test acquires UMQ slot");
    mixed.commit(s_umq, (1ull << 59) | 10ull);
    check(mixed.try_acquire([](uint64_t) { return false; }, s_kern),
          "mixed-order test acquires kernel slot");
    mixed.commit(s_kern, 5ull);
    uint32_t oldest_idx = 0u;
    uint64_t oldest_seq = 0ull;
    check(mixed.oldest_in_flight_slot(oldest_idx, oldest_seq) &&
              oldest_idx == s_umq && oldest_seq == ((1ull << 59) | 10ull),
          "oldest_in_flight_slot picks older UMQ commit over lower numeric kernel seqno");
}

void test_clear_retired_queue_engine_watermarks() {
    using namespace gm::native;
    FakeTimelineCtx ctx;
    ctx.init_valid_ro_page();
    NativeTimelineBackendOps ops = make_fake_ops(ctx);
    NativeTimelineRoPage ro;
    check(ro.attach(ops), "watermark clear test attaches RO timeline page");

    NativeTimelineEvent queue_tl;
    std::string err;
    check(queue_tl.create(ops, 0ull, false, err), "watermark clear test creates queue timeline");
    queue_tl.set_ro_page(&ro);

    QueueEngineState st{};
    st.last_compute_seq = 101ull;
    st.last_compute_tl_val = 4ull;
    st.last_sdma_seq = 202ull;
    st.last_sdma_tl_val = 7ull;
    st.last_gfx_seq = 303ull;
    st.last_gfx_tl_val = 9ull;

    /* Before RO page advances, nothing clears and GFX still waits on Compute/SDMA. */
    check(!clear_retired_queue_engine_watermarks(st, queue_tl.completed_seq()) &&
              st.last_compute_seq == 101ull && st.last_sdma_seq == 202ull &&
              st.last_gfx_seq == 303ull && ctx.query_calls == 0,
          "unsignaled RO page leaves all queue engine watermarks intact with zero traps");

    /* Signal value 5 via lock-free RO page: clears Compute (4) only; SDMA (7) and GFX (9) stay. */
    ctx.publish_ro(queue_tl.kernel_handle(), 5ull);
    check(clear_retired_queue_engine_watermarks(st, queue_tl.completed_seq()) &&
              st.last_compute_seq == 0ull && st.last_compute_tl_val == 0ull &&
              st.last_sdma_seq == 202ull && st.last_sdma_tl_val == 7ull &&
              st.last_gfx_seq == 303ull && st.last_gfx_tl_val == 9ull &&
              ctx.query_calls == 0,
          "partial RO timeline progress clears only retired Compute watermark with zero traps");

    /* Signal value 9 via lock-free RO page: clears SDMA (7) and GFX (9); next GFX returns to UMQ. */
    ctx.publish_ro(queue_tl.kernel_handle(), 9ull);
    check(clear_retired_queue_engine_watermarks(st, queue_tl.completed_seq()) &&
              st.last_sdma_seq == 0ull && st.last_sdma_tl_val == 0ull &&
              st.last_gfx_seq == 0ull && st.last_gfx_tl_val == 0ull &&
              ctx.query_calls == 0,
          "retired SDMA and GFX watermarks clear once RO page reaches their timeline values");

    const auto gfx_plan =
        plan_cross_engine_order(PendingGpuEngine::Gfx, st, CrossEngineCaps{true, true, true});
    check(!gfx_plan.has_cpu_wait() && gfx_plan.gpu_timeline_wait_val == 0ull,
          "cleared queue state needs no cross-engine wait so pure-GFX can return to UMQ");

    /* Non-timeline entries (tl_val == 0) and GFX gang passes (last_gfx_comp_seq != 0) must stay. */
    QueueEngineState guarded{};
    guarded.last_compute_seq = 500ull;
    guarded.last_compute_tl_val = 0ull;
    guarded.last_sdma_seq = 600ull;
    guarded.last_sdma_tl_val = 0ull;
    guarded.last_gfx_seq = 700ull;
    guarded.last_gfx_comp_seq = 701ull;
    guarded.last_gfx_tl_val = 3ull;
    check(!clear_retired_queue_engine_watermarks(guarded, 100ull) &&
              guarded.last_compute_seq == 500ull && guarded.last_sdma_seq == 600ull &&
              guarded.last_gfx_seq == 700ull && guarded.last_gfx_comp_seq == 701ull &&
              guarded.last_gfx_tl_val == 3ull,
          "non-timeline watermarks and GFX gang passes are never cleared by timeline progress");
}

} // namespace

int main() {
    test_grtl_ro_page_validation();
    test_grtl_zero_trap_and_fallback();
    test_grtl_concurrent_monotonic();
    test_sync_submit_kill_switch();
    test_in_flight_ring_backpressure_and_retirement();
    test_staging_ring_lifetime_and_wrap();
    test_cross_queue_submit_timeline_dag();
    test_timeline_state_observe_external();
    test_umq_bit_and_sdma_timeline_order();
    test_shared_deadline_and_slot_quarantine();
    test_clear_retired_queue_engine_watermarks();

    std::printf("\n=== Wave 1 Async Timeline Summary: %d PASS, %d FAIL ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
