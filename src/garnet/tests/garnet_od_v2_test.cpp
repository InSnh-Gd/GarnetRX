// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host tests for SMU OverDrive V2 limits/clamping, IdleDpmGovernor soft range
// preservation, Smart Busy Boost gating, and dual anti-brick rollback.

#include <stdio.h>
#include <string.h>

#include "../src/GarnetUserClientABI.h"
#include "../src/amd/garnet_compute_power_pure.h"
#include "../src/amd/garnet_od_rollback_pure.h"
#include "../src/amd/garnet_power_policy_pure.h"
#include "../src/amd/smu14_od_pure.h"

namespace {

int gChecks = 0;
int gFails  = 0;

void check(bool cond, const char *msg) {
    ++gChecks;
    if (!cond) {
        ++gFails;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

using namespace amdgpu::smu14_od;
using namespace garnet_od_rb;
using namespace rdna4pwr;

void test_v2_limits_and_undervolt_clamping() {
    OverDriveLimits_t minLim {};
    OverDriveLimits_t maxLim {};
    maxLim.FeatureCtrlMask = kOdFeatureFanCurveMask | kOdFeatureZeroFanMask |
                             kOdFeaturePptMask | kOdFeatureGfxVfCurveMask |
                             kOdFeatureGfxclkMask | kOdFeatureUclkBit;
    // Board advertises -200 mV floor and +50 mV ceiling; Garnet must clamp floor to -120 mV and ceiling to 0 mV.
    for (uint32_t i = 0u; i < kNumOdVfCurvePoints; ++i) {
        minLim.VoltageOffsetPerZoneBoundary[i] = -200;
        maxLim.VoltageOffsetPerZoneBoundary[i] = 50;
    }
    minLim.GfxclkFoffset = -500;
    maxLim.GfxclkFoffset = 500;

    OdV2Limits lim {};
    check(od_parse_v2_limits(minLim, maxLim, &lim), "parse V2 limits with wide board floor");
    check(lim.vfSupported && lim.vfMinMv == -120 && lim.vfMaxMv == 0,
          "VF floor clamped to -120 mV and max forced to 0 mV");
    check(lim.gfxclkOffsetSupported && lim.gfxclkOffsetMinMhz == -500 && lim.gfxclkOffsetMaxMhz == 500,
          "GfxclkFoffset bounds parsed from board limits");

    // Tighter board floor (-80 mV) takes precedence over -120 mV.
    minLim.VoltageOffsetPerZoneBoundary[3] = -80;
    OdV2Limits tightLim {};
    check(od_parse_v2_limits(minLim, maxLim, &tightLim), "parse V2 limits with tighter board floor");
    check(tightLim.vfMinMv == -80 && tightLim.vfMaxMv == 0, "tightest VF zone floor (-80 mV) wins");

    const int16_t validUv[6] = { -40, -50, -60, -80, -70, -60 };
    const int16_t overvolt[6] = { 0, 0, 1, 0, 0, 0 };
    const int16_t tooLow[6]   = { -85, -50, -50, -50, -50, -50 };
    check(od_vf_offsets_valid(tightLim, validUv), "valid undervolt curve accepted");
    check(!od_vf_offsets_valid(tightLim, overvolt), "positive voltage offset rejected (never overvolt)");
    check(!od_vf_offsets_valid(tightLim, tooLow), "offset below tight board floor rejected");
    check(od_clamp_vf_offset(tightLim, 25) == 0, "clamp positive offset to 0 mV");
    check(od_clamp_vf_offset(tightLim, -150) == -80, "clamp below board floor to -80 mV");

    // Split SMU 14.0.2 vs 14.0.3 IF ceilings still enforced.
    check(od_if_version_verified_for_smu(0x33u, kOdSmuVersion14_0_2), "SMU 14.0.2 accepts 0x33");
    check(!od_if_version_verified_for_smu(0x34u, kOdSmuVersion14_0_2), "SMU 14.0.2 rejects 0x34");
    check(od_if_version_verified_for_smu(0x36u, kOdSmuVersion14_0_3), "SMU 14.0.3 accepts 0x36");

    // Composite encode never sets UCLK/Vmax bits and passes readback verification.
    OverDriveTable_t base {};
    OdFanLimits fanLim {};
    fanLim.fanCurveSupported = true;
    fanLim.pwmMin = 20u; fanLim.pwmMax = 100u;
    fanLim.tempMin = 25u; fanLim.tempMax = 100u;
    OdPptLimits pptLim {};
    pptLim.pptSupported = true; pptLim.pptMinPct = -30; pptLim.pptMaxPct = 10;

    OdCompositeDesired desired {};
    desired.vfActive = true;
    desired.includeVfMask = true;
    for (uint32_t i = 0u; i < 6u; ++i) desired.vfOffsetMv[i] = validUv[i];
    desired.gfxclkOffsetActive = true;
    desired.includeGfxclkMask = true;
    desired.gfxclkOffsetMhz = 125;

    OverDriveTable_t encoded {};
    check(od_encode_composite(base, fanLim, pptLim, desired, &encoded, &tightLim),
          "encode V2 composite table");
    check((encoded.FeatureCtrlMask & kOdFeatureGfxVfCurveMask) != 0u, "VF curve mask bit set");
    check((encoded.FeatureCtrlMask & kOdFeatureGfxclkMask) != 0u, "GfxclkFoffset mask bit set");
    check((encoded.FeatureCtrlMask & (1u << kOdFeatureUclkBit)) == 0u, "UclkFmax bit never set");
    check((encoded.FeatureCtrlMask & (1u << kOdFeatureGfxVmaxBit)) == 0u, "GfxVmax bit never set");
    check(od_verify_readback_composite(encoded, encoded, true, false, false, true, true),
          "V2 composite readback passes on exact match");

    OverDriveTable_t badRb = encoded;
    badRb.VoltageOffsetPerZoneBoundary[2] = 0;
    check(!od_verify_readback_composite(encoded, badRb, true, false, false, true, true),
          "V2 composite readback fails on VF mismatch");
}

void test_soft_gfxclk_and_idle_governor_preservation() {
    // Live DPM table bounds validation (e.g. 500..3100 MHz).
    check(validate_soft_gfxclk_range(0u, 0u, 500u, 3100u), "stock (0,0) always valid");
    check(validate_soft_gfxclk_range(800u, 2600u, 500u, 3100u), "range inside DPM bounds valid");
    check(!validate_soft_gfxclk_range(2700u, 2600u, 500u, 3100u), "min > max rejected");
    check(!validate_soft_gfxclk_range(400u, 2600u, 500u, 3100u), "min below DPM floor rejected");
    check(!validate_soft_gfxclk_range(800u, 3200u, 500u, 3100u), "max above DPM ceiling rejected");
    check(!validate_soft_gfxclk_range(800u, 2600u, 0u, 0u), "unknown DPM table fails closed");

    // Auto preserves user SoftMin/SoftMax instead of unclamping to 0xFFFF.
    uint32_t outMin = 0u, outMax = 0u;
    resolve_power_state_gfxclk_range(0u /*Auto*/, SoftGfxclkRange{ 800u, 2600u }, 3100u, &outMin, &outMax);
    check(outMin == 800u && outMax == 2600u, "Auto restores user SoftMin/SoftMax");

    // Low respects user floor above 600 MHz and user ceiling below 600 MHz.
    resolve_power_state_gfxclk_range(1u /*Low*/, SoftGfxclkRange{ 800u, 2600u }, 3100u, &outMin, &outMax);
    check(outMin == 800u && outMax == 800u, "Low clamps up to user floor when floor > 600 MHz");
    resolve_power_state_gfxclk_range(1u /*Low*/, SoftGfxclkRange{ 0u, 500u }, 3100u, &outMin, &outMax);
    check(outMin == 0u && outMax == 500u, "Low respects user ceiling below 600 MHz");
    resolve_power_state_gfxclk_range(1u /*Low*/, SoftGfxclkRange{ 0u, 2600u }, 3100u, &outMin, &outMax);
    check(outMin == 0u && outMax == kIdleDpmLowMaxMhz, "Low uses 600 MHz when user max > 600 MHz");

    // UMQ wake from Low -> Auto restores user SoftMax (not 0xFFFF).
    IdleDpmGovernor gov {};
    constexpr uint64_t kMs = 1000ULL * 1000ULL;
    gov.init(true, false, 1000ULL * kMs, kIdleDpmTimeoutNs, 0ULL);
    gov.commit(gov.on_tick(5000ULL * kMs, false), true);
    check(gov.is_low(), "governor enters Low after 4 s idle");
    const UmqWatchHint hint = idle_dpm_umq_watch(UmqActivity::Compute, true, 0u);
    check(hint.note && hint.heavy && hint.compute, "UMQ compute watch triggers wake");
    const IdleDpmAction act = gov.on_activity((5000ULL + kIdleDpmUmqWatchMs + kIdleDpmUmqConfirmMs) * kMs);
    check(act == IdleDpmAction::SetAuto, "UMQ watch lifts Low -> Auto");
    resolve_power_state_gfxclk_range(0u, SoftGfxclkRange{ 0u, 2600u }, 3100u, &outMin, &outMax);
    check(outMax == 2600u, "UMQ wake restores user SoftMax instead of 0xFFFF");
}

void test_smart_busy_boost_gating() {
    check(rdna4cpw::should_note_compute_submit(1u /*COMPUTE*/, false, false),
          "compute submit eligible for Smart Busy Boost");
    check(rdna4cpw::should_note_compute_submit(0u /*GFX*/, false, false),
          "non-WS 3D GFX submit eligible for Smart Busy Boost");
    check(!rdna4cpw::should_note_compute_submit(0u /*GFX*/, true, false),
          "WindowServer desktop submit ignored by Smart Busy Boost");
    check(!rdna4cpw::should_note_compute_submit(0u /*GFX*/, false, true),
          "VCN video/browser playback session ignored by Smart Busy Boost");
    check(rdna4cpw::want_active(rdna4cpw::Mode::Auto, 1000ull, 900ull, false, false, true),
          "busyBoostEnabled=true activates COMPUTE workload");
    check(!rdna4cpw::want_active(rdna4cpw::Mode::Auto, 1000ull, 900ull, false, false, false),
          "busyBoostEnabled=false suppresses COMPUTE workload in Auto");
}

void test_dual_anti_brick_rollback() {
    // Marker format/parse round-trip.
    PersistedMarker m { true, 1u, false, RDNA4_OD_ROLLBACK_REASON_NONE };
    char buf[24] {};
    const size_t n = format_marker(m, buf, sizeof(buf));
    check(n == 15u, "marker formats to 15 bytes");
    PersistedMarker decoded {};
    check(parse_marker(reinterpret_cast<const uint8_t *>(buf), n, &decoded) && decoded == m,
          "marker round-trips cleanly");
    check(!parse_marker(reinterpret_cast<const uint8_t *>("corrupt"), 7u, &decoded),
          "corrupt NVRAM marker rejected");

    // Clean boot -> apply non-stock V2 -> run=1 armed -> clean shutdown clears run=0.
    RollbackState rb {};
    bool writeNvram = false;
    rb.on_boot(/*killSwitch=*/false, PersistedMarker{}, &writeNvram);
    check(rb.state == RDNA4_OD_ROLLBACK_NONE && !writeNvram, "clean stock boot stays NONE without NVRAM write");
    rb.on_apply(/*nonStock=*/true, /*ack=*/false, &writeNvram);
    check(rb.state == RDNA4_OD_ROLLBACK_ARMED && writeNvram && rb.desired_marker().runMarker,
          "non-stock apply arms run=1 marker");
    rb.note_nvram_committed(rb.desired_marker());
    rb.on_clean_shutdown(&writeNvram);
    check(rb.state == RDNA4_OD_ROLLBACK_NONE && writeNvram && !rb.desired_marker().runMarker,
          "clean shutdown clears run=0 marker");

    // Two consecutive unclean boots trip rollback and block persisted replay until ack.
    PersistedMarker crash1 = { true, 0u, false, RDNA4_OD_ROLLBACK_REASON_NONE };
    rb.on_boot(false, crash1, &writeNvram);
    check(rb.state == RDNA4_OD_ROLLBACK_NONE && rb.uncleanBootCount == 1u && writeNvram,
          "1st unclean boot increments count to 1 without tripping");
    PersistedMarker crash2 = { true, 1u, false, RDNA4_OD_ROLLBACK_REASON_NONE };
    rb.on_boot(false, crash2, &writeNvram);
    check(rb.state == RDNA4_OD_ROLLBACK_TRIPPED &&
          rb.reason == RDNA4_OD_ROLLBACK_REASON_UNCLEAN_BOOTS &&
          rb.uncleanBootCount == 2u && writeNvram,
          "2nd consecutive unclean boot trips rollback");
    check(!rb.can_apply(/*persisted=*/true, /*ack=*/false, /*resetStock=*/false),
          "persisted replay blocked while TRIPPED");
    check(rb.can_apply(/*persisted=*/true, /*ack=*/true, /*resetStock=*/false),
          "explicit ack unblocks persisted apply");

    // GPU reset while ARMED immediately trips rollback.
    RollbackState rbReset {};
    rbReset.on_boot(false, PersistedMarker{}, &writeNvram);
    rbReset.on_apply(true, false, &writeNvram);
    rbReset.note_nvram_committed(rbReset.desired_marker());
    check(rbReset.on_gpu_reset(&writeNvram), "GPU reset trips ARMED V2 state");
    check(rbReset.state == RDNA4_OD_ROLLBACK_TRIPPED &&
          rbReset.reason == RDNA4_OD_ROLLBACK_REASON_GPU_RESET && writeNvram,
          "GPU reset records GPU_RESET rollback reason and clears run marker");

    // garnet-od=0 kill-switch blocks all V2 writes.
    RollbackState rbKill {};
    rbKill.on_boot(/*killSwitch=*/true, PersistedMarker{}, &writeNvram);
    check(rbKill.state == RDNA4_OD_ROLLBACK_DISABLED &&
          rbKill.reason == RDNA4_OD_ROLLBACK_REASON_KILL_SWITCH,
          "garnet-od=0 enters DISABLED state");
    check(!rbKill.can_apply(false, true, false) && !rbKill.can_apply(false, false, true),
          "garnet-od=0 refuses all V2 writes");
}

} // namespace

int main() {
    test_v2_limits_and_undervolt_clamping();
    test_soft_gfxclk_and_idle_governor_preservation();
    test_smart_busy_boost_gating();
    test_dual_anti_brick_rollback();
    printf("garnet_od_v2_test: %d checks, %d failed\n", gChecks, gFails);
    return gFails ? 1 : 0;
}
