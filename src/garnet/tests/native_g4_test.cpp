// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for Garnet application access policy:
// default-allow vs strict allowlist, persistent denylist, lock-free dedup,
// per-app 3-strike table, QueryInfo budget reporting, close-time visible-VRAM
// safety, refusal log rate limiter, and small-BAR visible-VRAM sub-caps.

#include <array>
#include <cstdint>
#include <cstdio>

#include "garnet_app_policy_pure.h"

namespace {

using namespace rdna4native::g4;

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

void test_latches_and_admission(Suite &s) {
    // Default-allow latch defaults ON when absent; strict defaults OFF
    s.check(latch_value(false, 0u) == kLatchOn, "apps latch defaults ON");
    s.check(latch_value(true, 0u) == kLatchOff && latch_value(true, 1u) == kLatchOn, "apps latch honors 0/1");
    s.check(strict_latch_value(false, 1u) == kLatchOff && strict_latch_value(true, 1u) == kLatchOn,
            "strict latch requires explicit =1");
    s.check(apps_enabled(true, true) && !apps_enabled(true, false), "apps requires multi-session");

    // Call class restrictions for non-WindowServer apps
    s.check(app_call_allowed(true, kCallOther) && !app_call_allowed(true, kCallReadRegs) &&
            !app_call_allowed(true, kCallScanout), "apps blocked from ReadRegs and Scanout");
    s.check(app_call_allowed(false, kCallScanout), "non-app callers allowed scanout");

    // Admission truth table across listed, strikes, strict, denied
    s.check(app_admit(false, 0u, false, false), "default-allow admits unlisted app with 0 strikes");
    s.check(!app_admit(false, 0u, true, false), "strict mode rejects unlisted app");
    s.check(app_admit(true, 2u, true, false), "strict mode admits listed app with < 3 strikes");
    s.check(!app_admit(true, kStrikeLimit, false, false), "3 strikes always refuses");
    s.check(!app_admit(true, 0u, false, true), "denylist always overrides allowlist");
}

void test_allowlist_denylist_and_strikes(Suite &s) {
    std::array<uint64_t, kMaxEntries> al{};
    std::array<uint64_t, kMaxDenyEntries> dl{};
    uint64_t out[kOutN]{};

    // Role-gated verb refusal
    s.check(verb_run(false, al.data(), rdna4a_arg(RDNA4A_OP_ADD, 0x1234ull), out) == kAllowOff,
            "allow verb refuses when role OFF");
    s.check(deny_verb_run(false, dl.data(), rdna4a_arg(RDNA4A_OP_ADD, 0x1234ull), out) == kAllowOff,
            "deny verb refuses when role OFF");

    // Fill allowlist to capacity and verify dedup & overflow
    for (uint32_t i = 0u; i < kMaxEntries; ++i) {
        const uint64_t key = 0x1000ull + i;
        s.check(al_add(al.data(), key) == kAllowOk, "allowlist insert within capacity");
    }
    s.check(al_count(al.data()) == kMaxEntries, "allowlist count reaches 32");
    s.check(al_add(al.data(), 0x1000ull) == kAllowExists, "duplicate allowlist insert returns EXISTS");
    s.check(al_add(al.data(), 0x9999ull) == kAllowFull, "33rd unique key returns FULL");
    s.check(al_remove(al.data(), 0x1000ull) == kAllowOk && !al_contains(al.data(), 0x1000ull),
            "allowlist remove clears key");
    s.check(al_remove(al.data(), 0x1000ull) == kAllowNotFound, "second remove returns NOT_FOUND");

    // Simulated concurrent rival winning lower slot during keyset_add_h
    std::array<uint64_t, kMaxEntries> race_al{};
    const uint64_t race_key = 0x5555ull;
    const uint32_t race_rc = al_add_h(race_al.data(), race_key, [&](uint32_t phase) {
        if (phase == 0u) {
            race_al[0] = 0x1111ull;  // occupy slot 0 so candidate claims slot 1
        } else if (phase == 1u) {
            race_al[0] = race_key;   // rival lands same key in lower slot 0
        }
    });
    s.check(race_rc == kAllowExists && race_al[0] == race_key && race_al[1] == 0ull,
            "lock-free dedup retreats higher duplicate slot");

    // Denylist add, list, clear
    s.check(deny_verb_run(true, dl.data(), rdna4a_arg(RDNA4A_OP_ADD, 0xABCDull), out) == kAllowOk && out[1] == 1u,
            "deny verb adds key");
    s.check(deny_verb_run(true, dl.data(), rdna4a_arg(RDNA4A_OP_LIST, 0u), out) == kAllowOk && out[4] == 0xABCDull,
            "deny verb lists page 0");
    s.check(deny_verb_run(true, dl.data(), rdna4a_arg(RDNA4A_OP_CLEAR, 0u), out) == kAllowOk && dl_count(dl.data()) == 0u,
            "deny verb clears table");

    // Per-app strike table & fail-closed full behavior
    StrikeTab st{};
    s.check(strike_add(st, 0xA1ull) == 1u && strike_add(st, 0xA1ull) == 2u && strike_add(st, 0xA1ull) == 3u,
            "strikes accumulate per key");
    s.check(strike_refused(strike_count(st, 0xA1ull)), "3 strikes triggers refusal");
    strike_add(st, 0xA2ull);
    strike_add(st, 0xA3ull);
    strike_add(st, 0xA4ull);
    s.check(strike_add(st, 0xA5ull) == kStrikeLimit, "full strike table fails closed");
    s.check(verb_run(true, al.data(), rdna4a_arg(RDNA4A_OP_STRIKES, 0u), out, &st) == kAllowOk &&
            out[4] == 0xA1ull && out[5] == 3u && out[12] == kStrikeLimit, "verb_run reports strike table");

    // Video-helper strike TTL: 3 strikes -> 60 s cooldown refusal -> recovery after cooldown.
    StrikeTab vt{};
    constexpr uint64_t t0 = 1000000000ull;
    s.check(strike_add_at(vt, 0xB1ull, t0) == 1u &&
            strike_add_at(vt, 0xB1ull, t0 + 1000ull) == 2u &&
            strike_add_at(vt, 0xB1ull, t0 + 2000ull) == 3u, "helper accumulates 3 strikes");
    s.check(strike_effective_refused(strike_count(vt, 0xB1ull), strike_last_ns(vt, 0xB1ull),
                                     t0 + 2000ull + kVideoHelperCooldownNs - 1ull, true),
            "helper refused during 60 s cooldown");
    bool reset = false;
    s.check(!strike_effective_refused(strike_count(vt, 0xB1ull), strike_last_ns(vt, 0xB1ull),
                                      t0 + 2000ull + kVideoHelperCooldownNs, true, &reset) && reset,
            "helper recovers after 60 s cooldown");
    strike_decay_and_reset(vt, 0xB1ull, t0 + 2000ull + kVideoHelperCooldownNs, true, &reset);
    s.check(reset && strike_count(vt, 0xB1ull) == 0u, "cooldown clears helper strikes");
    // 5-minute idle decay clears sub-threshold strikes without requiring refusal.
    StrikeTab idle{};
    strike_add_at(idle, 0xB2ull, t0);
    strike_add_at(idle, 0xB2ull, t0 + 1000ull);
    s.check(strike_count(idle, 0xB2ull) == 2u &&
            !strike_effective_refused(2u, t0 + 1000ull, t0 + 1000ull + kVideoHelperStrikeDecayNs - 1ull, true),
            "sub-threshold helper allowed before decay");
    strike_decay_and_reset(idle, 0xB2ull, t0 + 1000ull + kVideoHelperStrikeDecayNs, true, &reset);
    s.check(reset && strike_count(idle, 0xB2ull) == 0u, "5-minute idle decay clears helper strikes");
    // Ordinary apps remain permanently refused at 3 strikes regardless of elapsed time.
    s.check(strike_effective_refused(3u, t0, t0 + kVideoHelperStrikeDecayNs * 10ull, false),
            "ordinary app remains permanently refused at 3 strikes");
    s.check(strike_admit_named(true, 3u, t0 + 1000ull, t0 + 1000ull + kVideoHelperCooldownNs,
                               "VTDecoderXPCSer", false, false) &&
            strike_admit_named(true, 3u, t0 + 1000ull, t0 + 1000ull + kVideoHelperCooldownNs - 1ull,
                               "VTDecoderXPCSer", false, false) == false &&
            strike_admit_named(true, 3u, t0, t0 + kVideoHelperStrikeDecayNs * 2ull,
                               "com.example.app", false, false) == false,
            "named admission applies helper cooldown only to video helpers");
}

void test_budget_close_log_and_appvis(Suite &s) {
    // QueryInfo budget report
    const BudgetReport ws_rep = budget_report(true, true, false, 0u, 8ull << 30, 7ull << 30, 0u);
    s.check(ws_rep.flags == 0u && ws_rep.cap == 0u, "WS gets zero budget flags");
    const BudgetReport app_rep = budget_report(true, false, true, 1ull << 30, 8ull << 30, 6ull << 30, 32ull << 20);
    s.check((app_rep.flags & (RDNA4N_BUDGET_VALID | RDNA4N_BUDGET_APP)) == (RDNA4N_BUDGET_VALID | RDNA4N_BUDGET_APP),
            "app budget sets VALID and APP flags");
    s.check(app_rep.cap > 0ull && app_rep.avail <= app_rep.cap, "app budget cap/avail coherent");

    uint32_t reserved[8]{};
    budget_pack(app_rep, reserved);
    const uint64_t unpacked_cap = static_cast<uint64_t>(reserved[RDNA4N_INFO_R_BUDGET_CAP_LO]) |
                                  (static_cast<uint64_t>(reserved[RDNA4N_INFO_R_BUDGET_CAP_HI]) << 32);
    s.check(unpacked_cap == app_rep.cap, "budget_pack preserves 64-bit cap");

    // Close-time visible-VRAM safety & unmap sweep cap
    s.check(!close_vram_return_ok(true, true, true, 2u), "apps cannot return visible BO while extra mapping refs exist");
    s.check(close_vram_return_ok(true, true, true, 1u), "single-ref visible BO safe to return");
    s.check(unmap_attempts(true, true, true, 5u) == 4u, "unmap_attempts equals extra refs");
    s.check(unmap_attempts(true, true, true, 500u) == kUnmapMaxPerBo, "unmap_attempts clamped to kUnmapMaxPerBo");

    // Refusal log rate limiter (5 lines/sec)
    uint64_t word = 0ull;
    uint32_t admitted = 0u;
    for (int i = 0; i < 8; ++i) {
        bool ok = false;
        uint32_t sup = 0u;
        word = log_gate_step(word, 100ull, &ok, &sup);
        if (ok) ++admitted;
    }
    s.check(admitted == kLogPerSec, "rate limiter admits exactly 5 lines per second");
    bool ok_next = false;
    uint32_t sup_reported = 0u;
    word = log_gate_step(word, 101ull, &ok_next, &sup_reported);
    s.check(ok_next && sup_reported == 3u, "next second resets bucket and reports 3 suppressed lines");

    // Small-BAR vs Full-BAR detection & visible-VRAM sub-cap
    s.check(!is_full_bar_visible(256ull << 20), "256 MiB BAR0 is small-BAR");
    s.check(!is_full_bar_visible(1ull << 30), "1 GiB boundary is small-BAR");
    s.check(is_full_bar_visible(8ull << 30), "8 GiB visible aperture is full-BAR");
    s.check(is_full_bar_visible(15ull << 30), "ReBAR visible aperture < total VRAM is still full-BAR");
    s.check(is_full_bar_visible(32ull << 30), "32 GiB visible aperture is full-BAR");
    s.check(appvis_cap_bytes(false, 0u) == kAppVisDefault, "default appvis cap is 64 MiB");
    s.check(appvis_cap_bytes(true, 8u) == kAppVisDefault, "below-min appvis cap falls back to default");
    s.check(appvis_cap_bytes(true, 128u) == (128ull << 20), "128 MiB appvis cap honored");
    s.check(appvis_active(true, false) && !appvis_active(true, true), "appvis active only on small BAR");
    s.check(hi_first(is_full_bar_visible(256ull << 20), true) &&
            !hi_first(is_full_bar_visible(15ull << 30), true),
            "small BAR prefers high pool when hiOk; full-BAR prefers visible pool");
    s.check(appvis_ok(true, false, 48ull << 20, 16ull << 20, 64ull << 20) &&
            !appvis_ok(true, false, 48ull << 20, 17ull << 20, 64ull << 20), "appvis cap boundary check");
    s.check(appvis_ok(true, true, 64ull << 20, 64ull << 20, 64ull << 20), "WS exempt from appvis cap");
}

void test_multi_sku_vram_caps_and_budget_avail(Suite &s) {
    constexpr uint64_t kMiB = 1ull << 20;

    // 16 GiB Full-BAR (visPool=15384 MiB, hiPool=64 MiB, vis=15472 MiB, real=16304 MiB):
    // appVramCap must never exceed appVisCap + hiPool, and QueryInfo avail must drop to 0
    // when visible cap is saturated and hiFree == 0 (no phantom 561 MiB advertised).
    {
        const uint64_t visPool = 15384ull * kMiB;
        const uint64_t hiPool  = 64ull * kMiB;
        const uint64_t visVram = 15472ull * kMiB;
        const uint64_t realVram = 16304ull * kMiB;
        const uint64_t visCap  = app_vis_cap(visPool, visVram, kAppVisDefault);
        const uint64_t vramCap = app_vram_cap(visPool, hiPool, visVram, realVram, kAppVisDefault);
        s.check(visCap == 11538ull * kMiB, "16 GiB Full-BAR app_vis_cap == 75% of visPool");
        s.check(vramCap == 11586ull * kMiB, "16 GiB Full-BAR app_vram_cap == 75% of allocatable pools");
        s.check(vramCap <= visCap + hiPool, "16 GiB Full-BAR app_vram_cap <= app_vis_cap + hiPool");

        // Saturated visible cap with hiFree == 0 -> 0 available even while visFree > 0 and held < vramCap.
        const uint64_t availFullVisNoHi = app_budget_avail(
            vramCap, visCap, visCap, visCap, visPool - visCap, 0ull);
        s.check(availFullVisNoHi == 0ull, "16 GiB Full-BAR saturated visCap + hiFree=0 -> avail == 0");

        // Saturated visible cap with hiFree == 64 MiB -> remaining aggregate cap (48 MiB).
        const uint64_t availWithHi = app_budget_avail(
            vramCap, visCap, visCap, visCap, visPool - visCap, hiPool);
        s.check(availWithHi == (vramCap - visCap), "16 GiB Full-BAR saturated visCap + hiFree=64 MiB -> capAvail");

        // Saturated visible cap with hiFree == 16 MiB -> bounded by actual hiFree (16 MiB).
        const uint64_t availPartialHi = app_budget_avail(
            vramCap, visCap, visCap, visCap, visPool - visCap, 16ull * kMiB);
        s.check(availPartialHi == 16ull * kMiB, "16 GiB Full-BAR saturated visCap + hiFree=16 MiB -> 16 MiB");
    }

    // 8 GiB, 24 GiB, and 32 GiB Full-BAR SKUs (including zero-hiPool and non-zero hiPool).
    struct FullBarSku {
        const char *name;
        uint64_t visPool;
        uint64_t hiPool;
        uint64_t visVram;
        uint64_t realVram;
    };
    const FullBarSku fullSkus[] = {
        { "8 GiB Full-BAR",  8000ull * kMiB,  0ull,          8192ull * kMiB,  8192ull * kMiB },
        { "24 GiB Full-BAR", 24000ull * kMiB, 256ull * kMiB, 24256ull * kMiB, 24576ull * kMiB },
        { "32 GiB Full-BAR", 32000ull * kMiB, 512ull * kMiB, 32256ull * kMiB, 32768ull * kMiB },
    };
    for (const auto &sku : fullSkus) {
        const uint64_t visCap  = app_vis_cap(sku.visPool, sku.visVram, kAppVisDefault);
        const uint64_t vramCap = app_vram_cap(sku.visPool, sku.hiPool, sku.visVram, sku.realVram, kAppVisDefault);
        s.check(visCap == (sku.visPool * 3ull) / 4ull, sku.name);
        s.check(vramCap <= visCap + sku.hiPool, sku.name);
        s.check(app_budget_avail(vramCap, visCap, visCap, visCap, sku.visPool - visCap, 0ull) == 0ull, sku.name);
        s.check(app_budget_avail(vramCap, 0ull, visCap, 0ull, sku.visPool, sku.hiPool) == vramCap, sku.name);
    }

    // 256 MiB Small-BAR SKU (visPool=200 MiB, hiPool=15800 MiB, bootCap=64 MiB).
    {
        const uint64_t visPool = 200ull * kMiB;
        const uint64_t hiPool  = 15800ull * kMiB;
        const uint64_t visVram = 256ull * kMiB;
        const uint64_t realVram = 16304ull * kMiB;
        const uint64_t visCap  = app_vis_cap(visPool, visVram, kAppVisDefault);
        const uint64_t vramCap = app_vram_cap(visPool, hiPool, visVram, realVram, kAppVisDefault);
        s.check(visCap == 64ull * kMiB, "Small-BAR 256 MiB app_vis_cap preserves 64 MiB default");
        s.check(vramCap == 12000ull * kMiB && vramCap <= visCap + hiPool,
                "Small-BAR 256 MiB app_vram_cap <= 64 MiB + hiPool");
        // Tiny visPool (< 2 * bootCap) still clamps app_vis_cap to visPool / 2.
        s.check(app_vis_cap(100ull * kMiB, visVram, kAppVisDefault) == 50ull * kMiB,
                "Small-BAR tiny visPool clamps app_vis_cap to halfPool");
        // Small-BAR with small hiPool clamps app_vram_cap to app_vis_cap + hiPool.
        s.check(app_vram_cap(visPool, 100ull * kMiB, visVram, 356ull * kMiB, kAppVisDefault) == 164ull * kMiB,
                "Small-BAR small hiPool clamps app_vram_cap to app_vis_cap + hiPool");
        // Small-BAR QueryInfo avail honors visCap when hiFree == 0.
        s.check(app_budget_avail(vramCap, visCap, visCap, visCap, visPool - visCap, 0ull) == 0ull,
                "Small-BAR saturated visCap + hiFree=0 -> avail == 0");
    }

    // Overflow safety at UINT64_MAX boundaries.
    s.check(app_vram_cap(UINT64_MAX - 1024ull, 4096ull, UINT64_MAX, UINT64_MAX, kAppVisDefault) <=
            three_quarters_u64(UINT64_MAX), "app_vram_cap overflow-safe");
    s.check(app_budget_avail(UINT64_MAX, 0ull, UINT64_MAX, 0ull, UINT64_MAX - 10ull, 100ull) == UINT64_MAX,
            "app_budget_avail overflow-safe");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_latches_and_admission(s);
    test_allowlist_denylist_and_strikes(s);
    test_budget_close_log_and_appvis(s);
    test_multi_sku_vram_caps_and_budget_avail(s);
    std::printf("native_g4_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
