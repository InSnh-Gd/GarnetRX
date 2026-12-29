// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for multi-session VMID allocation, submission owner
// attribution, budgeted GFX/KCQ hang recovery, host-system memory reservation,
// and WindowServer slot reservation invariants.

#include <array>
#include <cstdint>
#include <cstdio>

#include "garnet_multisession_pure.h"

namespace {

using namespace rdna4native;
using namespace rdna4native::g2;

struct Suite {
    int passed = 0;
    int failed = 0;

    void check(bool cond, const char *label) {
        if (cond) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    }
};

void test_slot_picker_and_vmids(Suite &s) {
    s.check(latch_value(false, 0u) == kLatchOn && latch_value(true, 0u) == kLatchOff,
            "multi-session latch defaults ON");
    s.check(slots_in_use(true) == kMaxSessions && kMaxSessions == 256u && slots_in_use(false) == 1u,
            "slot count expanded to 256");
    s.check(vmid_of_slot(0u) == kNativeVmid && vmid_of_slot(7u) == kNativeVmid + 7u &&
            vmid_of_slot(8u) == kNativeVmid && vmid_of_slot(255u) == kNativeVmid + 7u,
            "256 sessions multiplex onto 8 hardware VMIDs");

    // statPage range covers 0..8 and 100..355 (100 + kMaxSessions - 1)
    s.check(args_ok(kActSessStat, 100ull) && args_ok(kActSessStat, 355ull) &&
            !args_ok(kActSessStat, 356ull) &&
            stat_slot_of_page(100ull) == 0u && stat_slot_of_page(355ull) == 255u &&
            stat_slot_of_page(356ull) == kNoSlot,
            "statPage query range covers slots 0..255 (pages 100..355)");

    // global_out saturates 8-bit open/dead counters at 255 instead of wrapping 256 -> 0
    {
        GlobalView gv{};
        gv.open = kMaxSessions;
        gv.dead = kMaxSessions;
        uint64_t out[kOutN]{};
        global_out(gv, out);
        s.check((out[2] & 0xFFull) == 255ull && ((out[2] >> 8) & 0xFFull) == 255ull,
                "global_out saturates 256 open/dead sessions to 255 without wrapping");
    }

    std::array<uint8_t, kMaxSessions> st{};
    st.fill(kSlotFree);

    // Non-multi mode allows only slot 0
    s.check(open_pick(false, st.data(), 0u, false, false).slot == 0u, "single-session opens slot 0");
    s.check(open_pick(false, st.data(), 1u, false, false).rc == kExclusive, "single-session rejects second client");

    // G1 active blocks all multi-session opens
    s.check(open_pick(true, st.data(), 0u, false, true).rc == kExclusive, "active hang test blocks open");

    // Apps ON: last free slot (255) is reserved for WindowServer when WS is not open
    st.fill(kSlotOpen);
    st[255] = kSlotFree;
    s.check(open_pick(true, st.data(), 255u, false, false, true, false).rc == kExclusive,
            "non-WS app refuses last slot reserved for WS");
    s.check(open_pick(true, st.data(), 255u, true, false, true, false).slot == 255u,
            "WS claims its reserved last slot 255");
    s.check(open_pick(true, st.data(), 255u, true, false, true, true).rc == kExclusive,
            "duplicate WS session refused");

    s.check(slot_after_close(true, true) == kSlotFree, "idle parked slot returns to Free");
    s.check(slot_after_close(true, false) == kSlotDead, "in-flight slot quarantined as Dead");
    s.check(slot_after_close(false, true) == kSlotDead, "unparked slot quarantined as Dead");

    // sess_wipe_keep_lock zeroes fields around lock while preserving lock
    struct DummySess {
        uint64_t a;
        uint64_t lock;
        uint64_t b;
    } sess{0x1111ull, 0xCAFEBABEull, 0x2222ull};
    sess_wipe_keep_lock(&sess);
    s.check(sess.a == 0ull && sess.lock == 0xCAFEBABEull && sess.b == 0ull, "sess_wipe_keep_lock preserves lock");
}

void test_owner_log_and_recovery(Suite &s) {
    OwnerLog log{};
    owner_note(log, 10u, 3u, 103u, 512u, 11u, 1000ull);
    owner_note(log, 11u, 255u, 355u, 640u, 15u, 2000ull);

    const Guilty g = guilty_of(log, 9u, 11u);
    s.check(g.known && g.seq == 10u && g.slot == 3u && g.sessId == 103u && g.vmid == 11u,
            "guilty_of identifies oldest unretired submission");
    const Guilty g255 = guilty_of(log, 10u, 11u);
    s.check(g255.known && g255.seq == 11u && g255.slot == 255u && g255.slot != kOwnerKernel &&
            g255.sessId == 355u && g255.vmid == 15u,
            "slot 255 owner attribution does not collide with kOwnerKernel");
    s.check(!guilty_of(log, 11u, 11u).known, "no guilty when retired==emitted");
    s.check(!guilty_of(log, 0u, kOwnerN + 1u).known, "wrapped owner log reports unknown guilty");

    // Two sessions and one kernel job are queued behind retired job 20 when the queue is reset.
    static OwnerLog lost {};
    static ResetImpact impact {};
    owner_note(lost, 20u, 5u, 500u, 0u);
    owner_note(lost, 21u, 3u, 103u, 0u);
    owner_note(lost, 22u, 4u, 104u, 0u);
    owner_note(lost, 23u, kOwnerKernel, 0u, 0u);
    owner_note(lost, 24u, 4u, 104u, 0u);
    s.check(reset_impact_note(impact, lost, 20u, 24u) == 2u && impact.resets == 1u && impact.jobs == 4u &&
            impact.sessions == 2u && impact.unattributed == 1u, "a reset counts dropped jobs and their sessions");
    s.check(impact.sessJobs[3] == 1u && impact.sessJobs[4] == 2u && impact.sessJobs[5] == 0u,
            "dropped jobs belong to their sessions, finished jobs to nobody");
    s.check(reset_impact_note(impact, lost, 24u, 24u) == 0u && impact.resets == 1u, "an idle queue drops nothing");
    owner_note(lost, 25u, 4u, 105u, 0u);
    s.check(reset_impact_note(impact, lost, 24u, 25u) == 1u && impact.sessId[4] == 105u && impact.sessJobs[4] == 1u,
            "a new session in the slot starts at zero");
    s.check(reset_impact_note(impact, lost, 25u, 25u + 2u * kOwnerN) == 0u &&
            impact.unattributed == 1u + 2u * kOwnerN, "jobs beyond the owner log stay unattributed");
    s.check(collateral(10u, 13u) == 3u, "collateral counts submissions queued behind guilty");

    // Recovery decisions & budget cap (kMaxAutoRecoveries == 3)
    s.check(stall_action_budgeted(true, true, 2u, true, false, false, false, 0u) == kStallRecover,
            "guilty app within budget triggers auto-recovery");
    s.check(stall_action_budgeted(true, true, 2u, true, true, false, false, 0u) == kStallLatch,
            "WS guilty latches instead of auto-recovering");
    s.check(stall_action_budgeted(true, true, 2u, true, false, false, false, kMaxAutoRecoveries) == kStallLatch,
            "exhausted recovery budget latches");
    s.check(kcq_stall_action_budgeted(false, true, 2u, true, false, false, false, 0u) == kStallLatch,
            "unmapped KCQ latches");

    // KCQ recovery pipeline order and failure short-circuits
    struct FakeKcqEnv {
        int fail_stage = 0;
        bool locked = false;
        int steps = 0;
        bool wake_gfxoff() { ++steps; return fail_stage != 1; }
        void lock_kcq() { locked = true; }
        void unlock_kcq() { locked = false; }
        void scrub_and_poison_guilty() { ++steps; }
        bool reset_and_unmap() { ++steps; return fail_stage != 2; }
        void clear_ring_state() { ++steps; }
        bool init_mqd() { ++steps; return fail_stage != 3; }
        bool remap_queue() { ++steps; return fail_stage != 4; }
        bool emit_probe() { ++steps; return fail_stage != 5; }
        bool wait_probe() { ++steps; return fail_stage != 6; }
    };

    FakeKcqEnv ok_env;
    s.check(kcq_recovery_exec(ok_env) == kKcqRecOk && !ok_env.locked && ok_env.steps == 8,
            "kcq_recovery_exec completes all 8 stages and unlocks");

    FakeKcqEnv fail_mqd;
    fail_mqd.fail_stage = 3;
    s.check(kcq_recovery_exec(fail_mqd) == kKcqRecMqdInitFailed && !fail_mqd.locked,
            "kcq_recovery_exec unlocks on MQD init failure");
}

void test_host_memory_budgets(Suite &s) {
    // 16 GiB RAM: min(16-2=14, 16*3/4=12) = 12 GiB
    s.check(host_sys_cap(16ull << 30) == (12ull << 30), "16 GiB host cap is 12 GiB");
    // 4 GiB RAM: min(4-2=2, 4*3/4=3) = 2 GiB
    s.check(host_sys_cap(4ull << 30) == (2ull << 30), "4 GiB host cap preserves 2 GiB reserve");
    s.check(host_effective_cap(0ull) == kSysGlobalCap, "unknown physMem falls back to 6 GiB");

    const uint64_t cap = 4ull << 30;
    s.check(host_reserve_ok(2ull << 30, 1ull << 30, 1ull << 30, cap), "reservation fits exact cap");
    s.check(!host_reserve_ok(2ull << 30, 1ull << 30, (1ull << 30) + 1ull, cap), "reservation exceeding cap refused");
    const HostCommit c = host_commit(1ull << 30, 512ull << 20, 512ull << 20);
    s.check(c.held == (1536ull << 20) && c.pending == 0ull, "host_commit moves pending into held");

    uint64_t resolved = 0u;
    s.check(own_wait_resolve(RDNA4N_SEQ_LAST, 50u, 42u, &resolved) == kOk && resolved == 42u,
            "SEQ_LAST resolves to session's own last seq");
    s.check(ctx_state2(false, true) == (RDNA4N_CTX_QUERY2_RESET | RDNA4N_CTX_QUERY2_GUILTY),
            "poisoned session sets RESET|GUILTY flags");

    // True 3-entry sliding-window RecoveryBudget expiry, clock regression, and refill=0 kill-switch.
    {
        RecoveryBudget b {};
        const uint64_t r = kRecoveryRefillNs;
        const uint64_t t1 = 10ull;
        const uint64_t t2 = 10ull + (r * 6ull) / 10ull;
        const uint64_t t3 = 10ull + (r * 9ull) / 10ull;
        b = recovery_budget_charge(b, t1, r);
        b = recovery_budget_charge(b, t2, r);
        b = recovery_budget_charge(b, t3, r);
        s.check(b.count == 3u && !recovery_budget_left(recovery_budget_used(b, t3, r)),
                "three resets within one window exhaust budget");
        s.check(!recovery_budget_left(recovery_budget_used(b, t1 + r - 1ull, r)),
                "no expiry before oldest stamp reaches full refill period");
        // First stamp expires at t1 + r even though t3 was only 0.1*r ago.
        s.check(recovery_budget_used(b, t1 + r, r) == 2ull &&
                recovery_budget_left(recovery_budget_used(b, t1 + r, r)),
                "oldest stamp expires independently at t1+R despite recent t3");
        s.check(recovery_budget_used(b, t2 + r, r) == 1ull,
                "second stamp expires independently at t2+R");
        s.check(recovery_budget_used(b, t3 + r, r) == 0ull,
                "third stamp expires at t3+R leaving full budget");
        s.check(recovery_budget_used(b, t3 + 100ull * r, r) == 0ull,
                "refill stops at zero used");
        s.check(recovery_budget_used(b, 0ull, r) == 3ull &&
                recovery_budget_used(b, t1 + r / 2ull, r) == 3ull,
                "clock regression behind recorded stamps fails closed");
        s.check(recovery_budget_used(b, t3 + 100ull * r, 0ull) == 3ull,
                "refill disabled keeps every charge until reboot");
        b = recovery_budget_charge(b, t1 + r, r);
        s.check(b.count == 3u &&
                recovery_budget_used(b, t1 + r, r) == 3ull &&
                recovery_budget_used(b, t2 + r, r) == 2ull,
                "charging after oldest expiry compacts expired stamp and preserves t2/t3 expiry");
    }
    s.check(!bofree_needs_drain(0u, false), "unmapped idle bofree frees at once");
    s.check(bofree_needs_drain(1u, false), "mapped bofree drains first");
    s.check(bofree_needs_drain(0u, true), "unmapped SDMA user fence drains first");
    s.check(bofree_retry_flush(false, false, 0u), "bofree retries first transient wait/flush failure");
    s.check(bofree_retry_flush(false, false, kBoFreeFlushMaxAttempts - 2u), "bofree retries up to max attempts - 1");
    s.check(!bofree_retry_flush(false, false, kBoFreeFlushMaxAttempts - 1u), "bofree stops retrying at attempt ceiling");
    s.check(!bofree_retry_flush(false, true, 0u), "bofree does not retry after success");
    s.check(!bofree_retry_flush(true, false, 0u), "bofree never retries when GPU is hung");
    s.check(!bofree_release_leaks(false, true, true), "clean drain+flush reclaims normally");
    s.check(bofree_release_leaks(false, false, true), "failed drain fails closed to kRelLeak");
    s.check(bofree_release_leaks(false, true, false), "failed TLB flush fails closed to kRelLeak");
    s.check(bofree_release_leaks(true, true, true), "hung GPU fails closed to kRelLeak");
}

void test_gfx_ring_depth_qos(Suite &s) {
    // Boot-arg parsing: default ON (depth=1), =0 unlimited kill-switch, 1..16 clamped.
    s.check(gfx_qos_depth_value(false, 0u) == kGfxQosDefaultDepth && kGfxQosDefaultDepth == 1u,
            "garnet-gfx-depth defaults to 1 when absent");
    s.check(gfx_qos_depth_value(true, 0u) == 0u,
            "garnet-gfx-depth=0 disables QoS throttling (unlimited kill-switch)");
    s.check(gfx_qos_depth_value(true, 3u) == 3u &&
            gfx_qos_depth_value(true, kGfxQosMaxDepth) == kGfxQosMaxDepth &&
            gfx_qos_depth_value(true, 99u) == kGfxQosMaxDepth,
            "garnet-gfx-depth honors 1..kGfxQosMaxDepth and clamps above ceiling");

    // WindowServer activity window boundary checks.
    s.check(gfx_qos_ws_active(true, 1000ull, 1000ull + kGfxQosWsWindowNs - 1ull),
            "WS active inside 250ms QoS window");
    s.check(!gfx_qos_ws_active(true, 1000ull, 1000ull + kGfxQosWsWindowNs),
            "WS inactive at exact 250ms boundary");
    s.check(!gfx_qos_ws_active(false, 1000ull, 2000ull) &&
            !gfx_qos_ws_active(true, 0ull, 2000ull) &&
            !gfx_qos_ws_active(true, 5000ull, 2000ull),
            "closed WS, zero timestamp, or backwards clock treated as inactive");

    // Per-client tracker: depth=1 caps client to 1 in-flight GFX submit when WS is active.
    GfxQosTracker t{};
    gfx_qos_reset(t);
    s.check(gfx_qos_in_flight(t, 0ull) == 0u &&
            gfx_qos_wait_target(t, 0ull, 1u, false, true, true) == 0ull,
            "idle client submits without waiting");

    gfx_qos_note_submit(t, 10ull);
    s.check(gfx_qos_in_flight(t, 9ull) == 1u &&
            gfx_qos_wait_target(t, 9ull, 1u, false, true, true) == 10ull,
            "depth=1 throttles second GFX submit on oldest in-flight seq 10");
    s.check(gfx_qos_wait_target(t, 10ull, 1u, false, true, true) == 0ull,
            "once seq 10 retires, depth=1 admits immediately");

    // Exemptions: WindowServer, non-GFX IP (compute/VCN), inactive WS, and kill-switch (depth=0).
    s.check(gfx_qos_wait_target(t, 9ull, 1u, true, true, true) == 0ull,
            "WindowServer is never throttled");
    s.check(gfx_qos_wait_target(t, 9ull, 1u, false, false, true) == 0ull,
            "non-GFX engines (KCQ/VCN) are never throttled by GFX QoS");
    s.check(gfx_qos_wait_target(t, 9ull, 1u, false, true, false) == 0ull,
            "inactive WindowServer releases client to unlimited throughput");
    s.check(gfx_qos_wait_target(t, 9ull, 0u, false, true, true) == 0ull,
            "depth=0 kill-switch disables throttling even while WS is active");

    // Depth=2 allows 2 in-flight submits and waits only for the oldest of the 2.
    gfx_qos_note_submit(t, 12ull);
    s.check(gfx_qos_in_flight(t, 9ull) == 2u &&
            gfx_qos_wait_target(t, 9ull, 2u, false, true, true) == 10ull &&
            gfx_qos_wait_target(t, 10ull, 2u, false, true, true) == 0ull,
            "depth=2 waits only for oldest of 2 in-flight seqs and resumes once seq 10 retires");

    // Wraparound beyond kGfxQosMaxDepth (16) and mid-burst WS activation.
    for (uint64_t seq = 20ull; seq < 45ull; ++seq) {
        gfx_qos_note_submit(t, seq);
    }
    // Latest recorded seqs are 29..44 (16 entries). With retired=40, in-flight={41,42,43,44} (4).
    s.check(gfx_qos_in_flight(t, 40ull) == 4u &&
            gfx_qos_wait_target(t, 40ull, 1u, false, true, true) == 44ull &&
            gfx_qos_wait_target(t, 40ull, 2u, false, true, true) == 43ull &&
            gfx_qos_wait_target(t, 40ull, 4u, false, true, true) == 41ull &&
            gfx_qos_wait_target(t, 40ull, 5u, false, true, true) == 0ull,
            "ring wraparound selects exact target seqno to drain client below maxDepth");

    gfx_qos_reset(t);
    s.check(gfx_qos_in_flight(t, 0ull) == 0u &&
            gfx_qos_wait_target(t, 0ull, 1u, false, true, true) == 0ull,
            "gfx_qos_reset clears stale seqnos (e.g. across S3 resume)");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_slot_picker_and_vmids(s);
    test_owner_log_and_recovery(s);
    test_host_memory_budgets(s);
    test_gfx_ring_depth_qos(s);
    std::printf("native_g2_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
