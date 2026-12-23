// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Arbiter, firmware-resident floor curve, thermal override hysteresis,
// stale-telemetry failsafe, persistent vs lease ownership, power-event
// zero-write guarantees, and seqlock concurrency tests.

#include <IOKit/IOReturn.h>
#include "amd/garnet_fan_control_pure.h"

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <initializer_list>
#include <thread>

namespace {

using namespace garnet_fan;
using amdgpu::smu14_od::kNumOdFanCurvePoints;
using amdgpu::smu14_od::OdFanCurve;
using amdgpu::smu14_od::OdFanLimits;

unsigned gRun  = 0u;
unsigned gFail = 0u;

void expect(bool cond, const char *what) {
    ++gRun;
    if (!cond) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %llu want %llu\n",
                    what, static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

OdFanLimits make_limits(uint8_t pwmMin = 25u, uint8_t pwmMax = 100u,
                        uint8_t tempMin = 30u, uint8_t tempMax = 100u,
                        bool zeroFan = true) {
    OdFanLimits l {};
    l.featureMaskMin    = 1u;
    l.featureMaskMax    = amdgpu::smu14_od::kOdFeatureFanCurveMask |
                          (zeroFan ? amdgpu::smu14_od::kOdFeatureZeroFanMask : 0u);
    l.pwmMin            = pwmMin;
    l.pwmMax            = pwmMax;
    l.tempMin           = tempMin;
    l.tempMax           = tempMax;
    l.zeroRpmMin        = 0u;
    l.zeroRpmMax        = zeroFan ? 1u : 0u;
    l.fanCurveSupported = true;
    l.zeroFanSupported  = zeroFan;
    return l;
}

void test_floor_curve_and_clamping() {
    const OdFanLimits profiles[] = {
        make_limits(25u, 100u, 30u, 100u),
        make_limits(15u, 100u, 45u, 90u),
        make_limits(30u, 100u, 60u, 64u),
    };
    const uint32_t userPcts[] = { 1u, 10u, 25u, 40u, 65u, 85u, 100u };

    for (const OdFanLimits &lim : profiles) {
        for (uint32_t u : userPcts) {
            const OdFanCurve c = fan_synth_curve(lim, u);
            for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
                expect(c.tempC[i] >= lim.tempMin && c.tempC[i] <= lim.tempMax,
                       "curve temp point within firmware limits");
                expect(c.pwmPct[i] >= kDefaultFloorPwm[i],
                       "curve pwm >= firmware-resident floor");
                expect(c.pwmPct[i] >= lim.pwmMin && c.pwmPct[i] <= lim.pwmMax,
                       "curve pwm within firmware limits");
                if (i > 0u) {
                    expect(c.tempC[i] > c.tempC[i - 1u], "temp points strictly monotonic");
                    expect(c.pwmPct[i] >= c.pwmPct[i - 1u], "pwm points monotonically non-decreasing");
                }
            }
            expect_u("high-temperature breakpoint is 100%", c.pwmPct[4], 100u);
        }
    }

    // Clamp below limitMin and above limitMax.
    const OdFanLimits lim = make_limits(25u, 100u, 30u, 100u);
    expect_u("clamp 10% -> 25%", fan_clamp_pct(lim, 10u), 25u);
    expect_u("clamp 50% -> 50%", fan_clamp_pct(lim, 50u), 50u);
    expect_u("clamp 120% -> 100%", fan_clamp_pct(lim, 120u), 100u);

    // Concrete curve check at user_pct=50% with limitMin=25%.
    const OdFanCurve c50 = fan_synth_curve(lim, 50u);
    const uint8_t wantT[5] = { 40u, 60u, 75u, 85u, 95u };
    const uint8_t wantP[5] = { 50u, 50u, 50u, 80u, 100u };
    for (uint32_t i = 0u; i < 5u; ++i) {
        expect_u("50% curve temp", c50.tempC[i], wantT[i]);
        expect_u("50% curve pwm", c50.pwmPct[i], wantP[i]);
    }
}

void test_zero_pct_maps_to_auto_zero_rpm() {
    FanArbiter arb {};
    arb.reset_init(true, true, FanReason::Ok, make_limits());

    FanAction act = FanAction::None;
    OdFanCurve curve {};
    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 0u, GARNET_FAN_SRC_CLI,
                           false, 1ull, 1000ull, true, &act, &curve),
           "0% request accepted");
    expect_u("0% maps to WriteZeroRpmAuto", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::WriteZeroRpmAuto));
    expect_u("arbiter remains Auto on 0%", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Auto));
    expect(!arb.watchdog_should_arm(), "watchdog stays disarmed on 0% AUTO+ZeroRpm");
}

void test_thermal_override_boundaries() {
    // Edge trigger 90 C, release 80 C.
    expect(!fan_override_eval(true, 89, true, 70, true, 70, false), "edge 89 does not trigger");
    expect(fan_override_eval(true, 90, true, 70, true, 70, false), "edge 90 triggers");
    expect(fan_override_eval(true, 81, true, 70, true, 70, true), "edge 81 stays in override");
    expect(!fan_override_eval(true, 80, true, 70, true, 70, true), "edge 80 releases");

    // Hotspot trigger 100 C, release 90 C.
    expect(!fan_override_eval(true, 70, true, 99, true, 70, false), "hotspot 99 does not trigger");
    expect(fan_override_eval(true, 70, true, 100, true, 70, false), "hotspot 100 triggers");
    expect(fan_override_eval(true, 70, true, 91, true, 70, true), "hotspot 91 stays in override");
    expect(!fan_override_eval(true, 70, true, 90, true, 70, true), "hotspot 90 releases");

    // VRAM trigger 98 C, release 88 C.
    expect(!fan_override_eval(true, 70, true, 70, true, 97, false), "vram 97 does not trigger");
    expect(fan_override_eval(true, 70, true, 70, true, 98, false), "vram 98 triggers");
    expect(fan_override_eval(true, 70, true, 70, true, 89, true), "vram 89 stays in override");
    expect(!fan_override_eval(true, 70, true, 70, true, 88, true), "vram 88 releases");

    // Multi-sensor release requires all valid sensors cool; no valid sensors never releases.
    expect(fan_override_eval(true, 75, true, 85, true, 89, true), "warm vram blocks release");
    expect(fan_override_eval(false, 0, false, 0, false, 0, true), "all-invalid sensors stay overridden");

    // End-to-end arbiter override + recovery preserves user source and pct.
    FanArbiter arb {};
    arb.reset_init(true, true, FanReason::Ok, make_limits());
    FanAction act = FanAction::None;
    OdFanCurve curve {};
    const uint64_t t0 = 1000000000ull;
    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 45u, GARNET_FAN_SRC_SMC,
                           false, 0ull, t0, true, &act, &curve),
           "enter manual 45% from SMC");
    expect(arb.watchdog_should_arm(), "watchdog armed in Manual");

    // Hotspot hits 100 C -> Override + WriteRestoreAuto.
    arb.on_watchdog_tick(t0 + 1000000000ull, true, true, 78, true, 100, true, 80, true, &act, &curve);
    expect_u("hotspot 100 triggers restore AUTO", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::WriteRestoreAuto));
    expect_u("arbiter enters Override", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Override));
    expect_u("reason is ThermalOverride", static_cast<uint64_t>(arb.reason),
             static_cast<uint64_t>(FanReason::ThermalOverride));
    expect(arb.watchdog_should_arm(), "watchdog remains armed in Override");

    // Hotspot cools to 91 C -> stays Override, no SMU write.
    arb.on_watchdog_tick(t0 + 2000000000ull, true, true, 72, true, 91, true, 76, true, &act, &curve);
    expect_u("91 C stays Override with no action", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::None));
    expect_u("still Override", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Override));

    // Hotspot cools to 90 C -> returns to Manual 45% preserving SMC source.
    arb.on_watchdog_tick(t0 + 3000000000ull, true, true, 70, true, 90, true, 76, true, &act, &curve);
    expect_u("90 C restores Manual curve", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::WriteManualCurve));
    expect_u("back to Manual", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Manual));
    expect_u("preserved SMC source", arb.source, GARNET_FAN_SRC_SMC);
    expect_u("preserved 45% target", arb.userPct, 45u);
    expect_u("curve[0] == 45%", curve.pwmPct[0], 45u);
}

void test_stale_telemetry_failsafe() {
    const uint64_t t0 = 5000000000ull;
    expect(fan_stale(0ull, t0), "lastOkNs=0 is stale");
    expect(!fan_stale(t0, t0 + kStaleThresholdNs - 1ull), "2.999999999s is fresh");
    expect(fan_stale(t0, t0 + kStaleThresholdNs), "3.0s is stale");

    FanArbiter arb {};
    arb.reset_init(true, true, FanReason::Ok, make_limits());
    FanAction act = FanAction::None;
    OdFanCurve curve {};
    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 55u, GARNET_FAN_SRC_CLI,
                           false, 1ull, t0, true, &act, &curve),
           "enter manual 55%");

    // 2 s without fresh sample: still manual.
    arb.on_watchdog_tick(t0 + 2000000000ull, false, false, 0, false, 0, false, 0, true, &act, &curve);
    expect_u("2s stale does not trip yet", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::None));
    expect_u("still Manual at 2s", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Manual));

    // 3 s without fresh sample: failsafe triggers restore AUTO.
    arb.on_watchdog_tick(t0 + 3000000000ull, false, false, 0, false, 0, false, 0, true, &act, &curve);
    expect_u("3s stale triggers restore AUTO", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::WriteRestoreAuto));
    expect_u("mode becomes Override on stale", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Override));
    expect_u("reason is StaleTelemetry", static_cast<uint64_t>(arb.reason),
             static_cast<uint64_t>(FanReason::StaleTelemetry));

    // Remaining stale does not spam SMU writes.
    arb.on_watchdog_tick(t0 + 4000000000ull, false, false, 0, false, 0, false, 0, true, &act, &curve);
    expect_u("continued stale emits no duplicate write", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::None));

    // Fresh cool telemetry recovers back to Manual 55%.
    arb.on_watchdog_tick(t0 + 5000000000ull, true, true, 55, true, 65, true, 60, true, &act, &curve);
    expect_u("fresh telemetry restores Manual", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::WriteManualCurve));
    expect_u("mode back to Manual", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Manual));
}

void test_persistent_vs_lease_and_last_writer_wins() {
    FanArbiter arb {};
    arb.reset_init(true, true, FanReason::Ok, make_limits());
    FanAction act = FanAction::None;
    OdFanCurve curve {};
    const uint64_t t0 = 1000000000ull;

    // Persistent CLI write survives clientClose.
    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 40u, GARNET_FAN_SRC_CLI,
                           /*lease=*/false, 101ull, t0, true, &act, &curve),
           "CLI persistent 40%");
    arb.on_client_close(101ull, true, &act);
    expect_u("persistent setting emits no restore on clientClose", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::None));
    expect_u("persistent setting remains Manual", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Manual));
    expect_u("persistent pct preserved", arb.userPct, 40u);

    // Last writer wins across App and SMC.
    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 60u, GARNET_FAN_SRC_APP,
                           false, 202ull, t0 + 100u, true, &act, &curve),
           "App overrides to 60%");
    expect_u("source is App", arb.source, GARNET_FAN_SRC_APP);
    expect_u("pct is 60%", arb.userPct, 60u);

    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 50u, GARNET_FAN_SRC_SMC,
                           false, 0ull, t0 + 200u, true, &act, &curve),
           "SMC overrides to 50%");
    expect_u("source is SMC", arb.source, GARNET_FAN_SRC_SMC);
    expect_u("pct is 50%", arb.userPct, 50u);

    // Lease CLI write restores AUTO when owning client closes, ignores unrelated clients.
    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 70u, GARNET_FAN_SRC_CLI,
                           /*lease=*/true, 303ull, t0 + 300u, true, &act, &curve),
           "CLI lease 70%");
    arb.on_client_close(999ull, true, &act);
    expect_u("unrelated clientClose does not drop lease", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::None));
    expect_u("still Manual for lease owner", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Manual));

    arb.on_client_close(303ull, true, &act);
    expect_u("owning clientClose restores AUTO", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::WriteRestoreAuto));
    expect_u("arbiter returns to Auto after lease release", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Auto));
    expect(!arb.watchdog_should_arm(), "watchdog disarmed after lease release");
}

void test_power_events_zero_smu_writes_and_gates() {
    // Transition gate tests.
    expect(fan_can_write_smu(true, false, false, false, false, false), "healthy online allows write");
    expect(!fan_can_write_smu(false, false, false, false, false, false), "smu offline blocks write");
    expect(!fan_can_write_smu(true, true, false, false, false, false), "sleepPending blocks write");
    expect(!fan_can_write_smu(true, false, true, false, false, false), "wakeUnverified blocks write");
    expect(!fan_can_write_smu(true, false, false, true, false, false), "powerQuarantined blocks write");
    expect(!fan_can_write_smu(true, false, false, false, true, false), "hung blocks write");
    expect(!fan_can_write_smu(true, false, false, false, false, true), "suspended blocks write");

    // S3 / S5 / Mode-1 / BACO / HUNG never produce SMU writes.
    const PowerEvent events[] = {
        PowerEvent::S3Suspend,
        PowerEvent::S5Shutdown,
        PowerEvent::Mode1Reset,
        PowerEvent::BacoEnter,
        PowerEvent::Hung,
    };
    for (PowerEvent ev : events) {
        FanArbiter arb {};
        arb.reset_init(true, true, FanReason::Ok, make_limits());
        FanAction act = FanAction::None;
        OdFanCurve curve {};
        expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 60u, GARNET_FAN_SRC_CLI,
                               true, 42ull, 1000ull, true, &act, &curve),
               "setup manual before power event");

        arb.on_power_event(ev);
        expect_u("power event resets mode to Auto", static_cast<uint64_t>(arb.mode),
                 static_cast<uint64_t>(FanMode::Auto));
        expect(!arb.baselineValid, "power event invalidates baseline");
        expect(!arb.watchdog_should_arm(), "power event disarms watchdog");

        // Subsequent request, clientClose, and watchdog tick emit zero SMU writes.
        act = FanAction::WriteManualCurve;
        expect(!arb.request_set(GARNET_FAN_MODE_MANUAL, 50u, GARNET_FAN_SRC_CLI,
                                false, 42ull, 2000ull, true, &act, &curve),
               "request refused while suspended/hung");
        expect_u("refused request emits None", static_cast<uint64_t>(act),
                 static_cast<uint64_t>(FanAction::None));

        arb.on_client_close(42ull, true, &act);
        expect_u("clientClose emits None after power event", static_cast<uint64_t>(act),
                 static_cast<uint64_t>(FanAction::None));

        arb.on_watchdog_tick(9000000000ull, false, false, 0, false, 0, false, 0, true, &act, &curve);
        expect_u("watchdog tick emits None after power event", static_cast<uint64_t>(act),
                 static_cast<uint64_t>(FanAction::None));
    }
}

void test_bootarg_and_fail_closed_readback() {
    expect(fanctl_boot_enabled(false, 0u), "garnet-fanctl absent defaults ON");
    expect(fanctl_boot_enabled(true, 1u), "garnet-fanctl=1 enables fanctl");
    expect(!fanctl_boot_enabled(true, 0u), "garnet-fanctl=0 disables fanctl");

    // garnet-fanctl=0 blocks all writes.
    FanArbiter arb {};
    arb.reset_init(/*bootEn=*/false, true, FanReason::Ok, make_limits());
    expect(!arb.allowed, "garnet-fanctl=0 sets allowed=false");
    expect_u("reason is DisabledBootArg", static_cast<uint64_t>(arb.reason),
             static_cast<uint64_t>(FanReason::DisabledBootArg));
    FanAction act = FanAction::None;
    OdFanCurve curve {};
    expect(!arb.request_set(GARNET_FAN_MODE_MANUAL, 50u, GARNET_FAN_SRC_CLI,
                            false, 1ull, 1000ull, true, &act, &curve),
           "garnet-fanctl=0 refuses manual write");
    expect_u("garnet-fanctl=0 emits None", static_cast<uint64_t>(act),
             static_cast<uint64_t>(FanAction::None));

    // Readback mismatch trips fail-closed (allowed=0, reason=pmfw-reject).
    arb.reset_init(/*bootEn=*/true, true, FanReason::Ok, make_limits());
    expect(arb.request_set(GARNET_FAN_MODE_MANUAL, 50u, GARNET_FAN_SRC_CLI,
                           false, 1ull, 1000ull, true, &act, &curve),
           "write before reject");
    arb.on_write_result(/*ok=*/true, /*readbackOk=*/false);
    expect(!arb.allowed, "readback mismatch latches allowed=false");
    expect_u("readback mismatch reason is PmfwReject", static_cast<uint64_t>(arb.reason),
             static_cast<uint64_t>(FanReason::PmfwReject));
    expect_u("readback mismatch resets mode to Auto", static_cast<uint64_t>(arb.mode),
             static_cast<uint64_t>(FanMode::Auto));
    expect(!arb.request_set(GARNET_FAN_MODE_MANUAL, 60u, GARNET_FAN_SRC_CLI,
                            false, 1ull, 2000ull, true, &act, &curve),
           "subsequent write refused after PmfwReject");
}

void test_write_retry_and_busy() {
    FanArbiter arb {};
    FanAction act = FanAction::None;
    OdFanCurve curve {};
    unsigned writes = 0u;
    // Each attempt takes the next result; -1 stands for a write whose readback did not match.
    auto commit = [&](const FanArbiter &before, IOReturn first, IOReturn second) {
        writes = 0u;
        return fan_commit_write(arb, before, [&](bool *readbackOk) -> IOReturn {
            const IOReturn kr = (writes++ == 0u) ? first : second;
            if (kr == -1) { *readbackOk = false; return kIOReturnSuccess; }
            return kr;
        });
    };
    auto manual = [&](uint32_t pct) {
        const FanArbiter before = arb;
        expect(arb.request_set(GARNET_FAN_MODE_MANUAL, pct, GARNET_FAN_SRC_CLI, false, 1ull, 1000ull,
                               true, &act, &curve), "manual request accepted");
        return before;
    };

    // Busy: the previous setting stays, the caller sees the error, and control stays available.
    for (const IOReturn busy : { kIOReturnNotReady, kIOReturnNoResources, kIOReturnBusy }) {
        arb = FanArbiter {};
        arb.reset_init(true, true, FanReason::Ok, make_limits());
        FanArbiter before = manual(40u);
        expect(commit(before, kIOReturnSuccess, kIOReturnSuccess) == kIOReturnSuccess && writes == 1u,
               "a good write is sent once");
        before = manual(70u);
        expect(commit(before, busy, kIOReturnSuccess) == busy && writes == 1u, "a busy SMU is reported");
        expect(arb.allowed && arb.mode == FanMode::Manual && arb.userPct == 40u,
               "a busy SMU leaves the previous setting in place");
    }

    // One failure, then success.
    for (const IOReturn bad : { static_cast<IOReturn>(kIOReturnIOError), static_cast<IOReturn>(-1) }) {
        const FanArbiter before = manual(60u);
        expect(commit(before, bad, kIOReturnSuccess) == kIOReturnSuccess && writes == 2u,
               "one failed write is retried");
        expect(arb.allowed && arb.mode == FanMode::Manual && arb.userPct == 60u, "the retried setting is active");
    }

    // Two failures.
    FanArbiter before = manual(50u);
    expect(commit(before, kIOReturnIOError, -1) == kIOReturnIOError && writes == 2u,
           "a second failure is reported and not retried again");
    expect(!arb.allowed && arb.mode == FanMode::Auto && arb.reason == FanReason::PmfwReject,
           "a second failure turns fan control off");

    // Overheating while the SMU is busy: the next tick asks for the automatic curve again.
    arb = FanArbiter {};
    arb.reset_init(true, true, FanReason::Ok, make_limits());
    (void)manual(40u);
    for (const IOReturn kr : { static_cast<IOReturn>(kIOReturnNoResources), static_cast<IOReturn>(kIOReturnSuccess) }) {
        before = arb;
        arb.on_watchdog_tick(2000ull, true, true, 95, false, 0, false, 0, true, &act, &curve);
        expect(act == FanAction::WriteRestoreAuto, "overheating asks for the automatic curve");
        (void)commit(before, kr, kr);
    }
    expect(arb.mode == FanMode::Override && arb.allowed, "the override holds once the SMU accepted it");

    // A client closes while the SMU is busy: the watchdog keeps running until its lease is undone.
    arb = FanArbiter {};
    arb.reset_init(true, true, FanReason::Ok, make_limits());
    arb.hasLease = true;
    arb.leaseOwnerId = 9ull;
    arb.pendingReleaseOwner = 9ull;
    expect(arb.watchdog_should_arm(), "an unfinished release keeps the watchdog armed");
    arb.on_client_close(5ull, true, &act);
    expect(arb.watchdog_should_arm() && arb.hasLease, "another client closing does not cancel it");
    arb.on_client_close(9ull, true, &act);
    expect(act == FanAction::WriteRestoreAuto && !arb.hasLease && !arb.watchdog_should_arm(),
           "the repeated release completes");
}

void test_seqlock_concurrency() {
    FanStateSeqlock cache {};
    std::atomic<bool> stop { false };
    std::atomic<uint32_t> readersReady { 0u };
    std::atomic<uint64_t> readsOk { 0ull };
    std::atomic<uint64_t> torn { 0ull };

    auto reader = [&]() {
        readersReady.fetch_add(1u, std::memory_order_release);
        while (!stop.load(std::memory_order_acquire)) {
            GarnetFanState s {};
            if (fan_seqlock_read(cache, &s) && s.valid != 0u) {
                const uint32_t tag = s.user_pct;
                if (s.rpm_est_max != 2000u + tag * 10u ||
                    s.reason != (tag % 7u)) {
                    torn.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    readsOk.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
    };

    std::thread r1(reader);
    std::thread r2(reader);
    while (readersReady.load(std::memory_order_acquire) < 2u) {
        std::this_thread::yield();
    }
    for (uint32_t i = 1u; i <= 40000u; ++i) {
        GarnetFanState s {};
        s.valid       = 1u;
        s.mode        = GARNET_FAN_MODE_MANUAL;
        s.source      = GARNET_FAN_SRC_CLI;
        s.user_pct    = i % 101u;
        s.rpm_est_max = 2000u + (i % 101u) * 10u;
        s.reason      = (i % 101u) % 7u;
        fan_seqlock_write(cache, s);
    }
    stop.store(true, std::memory_order_release);
    r1.join();
    r2.join();

    expect_u("seqlock zero torn reads", torn.load(), 0ull);
    expect(readsOk.load() > 0ull, "seqlock observed live snapshots");
}

} // namespace

int main() {
    test_floor_curve_and_clamping();
    test_zero_pct_maps_to_auto_zero_rpm();
    test_thermal_override_boundaries();
    test_stale_telemetry_failsafe();
    test_persistent_vs_lease_and_last_writer_wins();
    test_power_events_zero_smu_writes_and_gates();
    test_bootarg_and_fail_closed_readback();
    test_write_retry_and_busy();
    test_seqlock_concurrency();
    std::printf("garnet_fan_control_test: %u checks, %u failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
