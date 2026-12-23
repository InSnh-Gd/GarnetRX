// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure fan-control arbiter, firmware-resident safety floor curve synthesis,
// thermal override hysteresis, stale-telemetry failsafe, and power-event rules.

#pragma once

#include <stdint.h>

#include "../GarnetSmcOps.h"
#include "../GarnetUserClientABI.h"
#include "smu14_od_pure.h"

namespace garnet_fan {

using amdgpu::smu14_od::kNumOdFanCurvePoints;
using amdgpu::smu14_od::OdCompositeDesired;
using amdgpu::smu14_od::OdFanCurve;
using amdgpu::smu14_od::OdFanLimits;
using amdgpu::smu14_od::OdPptLimits;
using amdgpu::smu14_od::OdValidationError;
using amdgpu::smu14_od::OdZeroRpmConfig;
using amdgpu::smu14_od::OverDriveTable_t;

// Default monotonic temperature breakpoints (C) and firmware-resident floor PWM (%).
constexpr uint8_t kDefaultTempPoints[kNumOdFanCurvePoints] = { 40u, 60u, 75u, 85u, 95u };
constexpr uint8_t kDefaultFloorPwm[kNumOdFanCurvePoints]   = { 0u,  0u,  40u, 80u, 100u };

// Software thermal override trigger and hysteresis release thresholds (C).
constexpr int32_t kOverrideEdgeTriggerC    = 90;
constexpr int32_t kOverrideHotspotTriggerC = 100;
constexpr int32_t kOverrideVramTriggerC    = 98;
constexpr int32_t kOverrideEdgeReleaseC    = 80;
constexpr int32_t kOverrideHotspotReleaseC = 90;
constexpr int32_t kOverrideVramReleaseC    = 88;

// Stale telemetry failsafe window in MANUAL mode (3 s without a fresh SMU sample).
constexpr uint64_t kStaleThresholdNs = 3000000000ull;

// Fallback max-RPM estimate when no tachometer reading has been observed yet.
constexpr uint32_t kDefaultRpmEstMax = 3000u;

// garnet-fanctl boot-arg: default ON unless explicitly set to 0.
constexpr bool fanctl_boot_enabled(bool present, uint32_t value) {
    return !present || value != 0u;
}

enum class FanMode : uint32_t {
    Auto     = GARNET_FAN_MODE_AUTO,
    Manual   = GARNET_FAN_MODE_MANUAL,
    Override = GARNET_FAN_MODE_OVERRIDE,
};

enum class FanAction : uint8_t {
    None             = 0u,
    WriteManualCurve = 1u,
    WriteZeroRpmAuto = 2u,
    WriteRestoreAuto = 3u,
};

enum class PowerEvent : uint8_t {
    S3Suspend   = 0u,
    S5Shutdown  = 1u,
    Hung        = 2u,
    Mode1Reset  = 3u,
    BacoEnter   = 4u,
    ResumeReady = 5u,
};

enum class FanReason : uint32_t {
    Ok                    = 0u,
    DisabledBootArg       = 1u,
    SmuOffline            = 2u,
    UnverifiedIfVersion   = 3u,
    PptableReadFailed     = 4u,
    PptableLayoutMismatch = 5u,
    OdUnsupported         = 6u,
    OdReadFailed          = 7u,
    PmfwReject            = 8u,
    Suspended             = 9u,
    Hung                  = 10u,
    StaleTelemetry        = 11u,
    ThermalOverride       = 12u,
    NoBaseline            = 13u,
};

constexpr const char *fan_reason_name(FanReason r) {
    switch (r) {
    case FanReason::Ok:                    return "ok";
    case FanReason::DisabledBootArg:       return "disabled-bootarg";
    case FanReason::SmuOffline:            return "smu-offline";
    case FanReason::UnverifiedIfVersion:   return "unverified-if-ver";
    case FanReason::PptableReadFailed:     return "pptable-read-failed";
    case FanReason::PptableLayoutMismatch: return "pptable-layout-mismatch";
    case FanReason::OdUnsupported:         return "od-unsupported";
    case FanReason::OdReadFailed:          return "od-read-failed";
    case FanReason::PmfwReject:            return "pmfw-reject";
    case FanReason::Suspended:             return "suspended";
    case FanReason::Hung:                  return "hung";
    case FanReason::StaleTelemetry:        return "stale-telemetry";
    case FanReason::ThermalOverride:       return "thermal-override";
    case FanReason::NoBaseline:            return "no-baseline";
    default:                               return "unknown";
    }
}

constexpr const char *fan_mode_name(FanMode m) {
    switch (m) {
    case FanMode::Auto:     return "auto";
    case FanMode::Manual:   return "manual";
    case FanMode::Override: return "override";
    default:                return "unknown";
    }
}

constexpr const char *fan_source_name(uint32_t src) {
    switch (src) {
    case GARNET_FAN_SRC_CLI: return "cli";
    case GARNET_FAN_SRC_APP: return "app";
    case GARNET_FAN_SRC_SMC: return "smc";
    default:                 return "none";
    }
}

constexpr uint32_t fan_clamp_pct(const OdFanLimits &limits, uint32_t pct) {
    const uint32_t hi = (limits.pwmMax > 0u && limits.pwmMax <= 100u) ? limits.pwmMax : 100u;
    const uint32_t lo = (limits.pwmMin <= hi) ? limits.pwmMin : hi;
    if (pct < lo) return lo;
    if (pct > hi) return hi;
    return pct;
}

// Synthesizes a 5-point monotonic firmware-resident floor curve:
//   pwm_i = clamp(max(user_pct, floor[i]), limitMin, min(limitMax, 100))
// High-temperature breakpoint always saturates to the upper PWM bound (100% on standard tables).
constexpr OdFanCurve fan_synth_curve(const OdFanLimits &limits,
                                     uint32_t userPct,
                                     const uint8_t floorPwm[kNumOdFanCurvePoints] = kDefaultFloorPwm,
                                     const uint8_t baseTemp[kNumOdFanCurvePoints] = kDefaultTempPoints) {
    OdFanCurve out {};
    const uint8_t tMin = limits.tempMin;
    const uint8_t tMax = (limits.tempMax >= tMin) ? limits.tempMax : tMin;

    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        uint8_t t = baseTemp[i];
        if (t < tMin) t = tMin;
        if (t > tMax) t = tMax;
        out.tempC[i] = t;
    }

    // Preserve strictly increasing temperature points whenever range allows.
    for (uint32_t i = 1u; i < kNumOdFanCurvePoints; ++i) {
        if (out.tempC[i] <= out.tempC[i - 1u]) {
            const uint32_t bumped = static_cast<uint32_t>(out.tempC[i - 1u]) + 1u;
            out.tempC[i] = (bumped <= tMax) ? static_cast<uint8_t>(bumped) : tMax;
        }
    }
    for (uint32_t i = kNumOdFanCurvePoints - 1u; i > 0u; --i) {
        if (out.tempC[i - 1u] >= out.tempC[i]) {
            if (out.tempC[i] > tMin) {
                out.tempC[i - 1u] = static_cast<uint8_t>(out.tempC[i] - 1u);
            } else {
                out.tempC[i - 1u] = tMin;
            }
        }
    }

    uint32_t prevPwm = 0u;
    for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
        const uint32_t fl = floorPwm[i];
        const uint32_t desired = (userPct > fl) ? userPct : fl;
        uint32_t clamped = fan_clamp_pct(limits, desired);
        if (clamped < prevPwm) clamped = prevPwm;
        out.pwmPct[i] = static_cast<uint8_t>(clamped);
        prevPwm = clamped;
    }
    return out;
}

// Evaluates thermal override with 90/100/98 C trigger and 80/90/88 C release hysteresis.
// When prevOverride is true, release requires at least one valid sensor and every valid
// sensor at or below its release threshold.
constexpr bool fan_override_eval(bool edgeValid, int32_t edgeC,
                                 bool hotValid, int32_t hotC,
                                 bool vramValid, int32_t vramC,
                                 bool prevOverride) {
    if ((edgeValid && edgeC >= kOverrideEdgeTriggerC) ||
        (hotValid  && hotC  >= kOverrideHotspotTriggerC) ||
        (vramValid && vramC >= kOverrideVramTriggerC)) {
        return true;
    }
    if (!prevOverride) return false;
    if (!edgeValid && !hotValid && !vramValid) return true;
    const bool edgeCool = !edgeValid || edgeC <= kOverrideEdgeReleaseC;
    const bool hotCool  = !hotValid  || hotC  <= kOverrideHotspotReleaseC;
    const bool vramCool = !vramValid || vramC <= kOverrideVramReleaseC;
    return !(edgeCool && hotCool && vramCool);
}

constexpr bool fan_override_eval(int32_t edgeC, int32_t hotC, int32_t vramC, bool prevOverride) {
    return fan_override_eval(edgeC > 0, edgeC, hotC > 0, hotC, vramC > 0, vramC, prevOverride);
}

constexpr bool fan_stale(uint64_t lastOkNs, uint64_t nowNs,
                         uint64_t thresholdNs = kStaleThresholdNs) {
    if (lastOkNs == 0ull) return true;
    if (nowNs < lastOkNs) return false;
    return (nowNs - lastOkNs) >= thresholdNs;
}

// Gate blocking all OD writes during suspend/wake/quarantine/hang/BACO transitions.
constexpr bool fan_can_write_smu(bool smuOnline, bool sleepPending, bool wakeUnverified,
                                 bool powerQuarantined, bool hung, bool suspended) {
    return smuOnline && !sleepPending && !wakeUnverified &&
           !powerQuarantined && !hung && !suspended;
}

// Lockless seqlock cache for non-blocking SMC read_fan callbacks.
struct FanStateSeqlock {
    uint32_t seq         = 0u;
    uint32_t valid       = 0u;
    uint32_t mode        = 0u;
    uint32_t source      = 0u;
    uint32_t userPct     = 0u;
    uint32_t limitMinPct = 0u;
    uint32_t limitMaxPct = 0u;
    uint32_t rpmEstMax   = 0u;
    uint32_t overrideOn  = 0u;
    uint32_t allowed     = 0u;
    uint32_t suspended   = 0u;
    uint32_t reason      = 0u;
};

inline void fan_seqlock_write(FanStateSeqlock &c, const GarnetFanState &s) {
    const uint32_t seq = __atomic_load_n(&c.seq, __ATOMIC_RELAXED);
    __atomic_store_n(&c.seq, seq + 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.valid, s.valid, __ATOMIC_RELAXED);
    __atomic_store_n(&c.mode, s.mode, __ATOMIC_RELAXED);
    __atomic_store_n(&c.source, s.source, __ATOMIC_RELAXED);
    __atomic_store_n(&c.userPct, s.user_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.limitMinPct, s.limit_min_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.limitMaxPct, s.limit_max_pct, __ATOMIC_RELAXED);
    __atomic_store_n(&c.rpmEstMax, s.rpm_est_max, __ATOMIC_RELAXED);
    __atomic_store_n(&c.overrideOn, s.override, __ATOMIC_RELAXED);
    __atomic_store_n(&c.allowed, s.allowed, __ATOMIC_RELAXED);
    __atomic_store_n(&c.suspended, s.suspended, __ATOMIC_RELAXED);
    __atomic_store_n(&c.reason, s.reason, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&c.seq, seq + 2u, __ATOMIC_RELEASE);
}

inline bool fan_seqlock_read(const FanStateSeqlock &c, GarnetFanState *out) {
    if (!out) return false;
    for (uint32_t tries = 0u; tries < 8u; ++tries) {
        const uint32_t s1 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if ((s1 & 1u) != 0u) continue;
        GarnetFanState tmp {};
        tmp.valid         = __atomic_load_n(&c.valid, __ATOMIC_RELAXED);
        tmp.mode          = __atomic_load_n(&c.mode, __ATOMIC_RELAXED);
        tmp.source        = __atomic_load_n(&c.source, __ATOMIC_RELAXED);
        tmp.user_pct      = __atomic_load_n(&c.userPct, __ATOMIC_RELAXED);
        tmp.limit_min_pct = __atomic_load_n(&c.limitMinPct, __ATOMIC_RELAXED);
        tmp.limit_max_pct = __atomic_load_n(&c.limitMaxPct, __ATOMIC_RELAXED);
        tmp.rpm_est_max   = __atomic_load_n(&c.rpmEstMax, __ATOMIC_RELAXED);
        tmp.override      = __atomic_load_n(&c.overrideOn, __ATOMIC_RELAXED);
        tmp.allowed       = __atomic_load_n(&c.allowed, __ATOMIC_RELAXED);
        tmp.suspended     = __atomic_load_n(&c.suspended, __ATOMIC_RELAXED);
        tmp.reason        = __atomic_load_n(&c.reason, __ATOMIC_RELAXED);
        tmp.reserved0     = 0u;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const uint32_t s2 = __atomic_load_n(&c.seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            *out = tmp;
            return true;
        }
    }
    return false;
}

// Fail-closed administrator privilege check at the IOUserClient trust boundary.
constexpr bool od_check_admin_privilege(bool hasAdminPrivilege) {
    return hasAdminPrivilege;
}

// Persistent non-lease OD profile snapshotted across S3 suspend for safe
// post-resume re-validation and re-application.
struct S3RestoreProfile {
    bool       valid            = false;
    uint32_t   source           = GARNET_FAN_SRC_NONE;
    bool       fanManual        = false;
    bool       customCurve      = false;
    uint32_t   userPct          = 0u;
    OdFanCurve curve            {};
    bool       zeroRpmOverride  = false;
    bool       zeroRpmEnable    = false;
    uint8_t    zeroRpmStopTempC = 0u;
    uint8_t    zeroRpmHystC     = 0u;
    bool       pptActive        = false;
    int16_t    pptOffsetPct     = 0;
};

// Single in-kernel arbiter: last writer wins across CLI/App/SMC, persistent by default
// with optional per-client lease that restores AUTO/stock on clientClose.
struct FanArbiter {
    bool              bootEnabled             = true;
    bool              allowed                 = false;
    bool              baselineValid           = false;
    bool              suspended               = false;
    bool              hung                    = false;
    FanReason         reason                  = FanReason::SmuOffline;
    OdFanLimits       limits                  {};
    OdPptLimits       pptLimits               {};
    uint32_t          smuDriverIfVersion      = 0u;
    uint32_t          smuVersionId            = 0u;
    OdFanCurve        baselineCurve           {};
    uint8_t           baselineZeroRpmEnable   = 0u;
    uint8_t           baselineZeroRpmStopTempC = 0u;
    int16_t           baselinePptPct          = 0;
    FanMode           mode                    = FanMode::Auto;
    uint32_t          source                  = GARNET_FAN_SRC_NONE;
    uint32_t          userPct                 = 0u;
    uint32_t          appliedMinPct           = 0u;
    bool              customCurveActive       = false;
    OdFanCurve        activeCurve             {};
    bool              zeroRpmOverride         = false;
    bool              zeroRpmEnable           = false;
    uint8_t           zeroRpmStopTempC        = 0u;
    uint8_t           zeroRpmHysteresisC      = 0u;
    bool              pptActive               = false;
    int16_t           pptOffsetPct            = 0;
    bool              hasLease                = false;
    bool              leaseIncludesPpt        = false;
    uint64_t          leaseOwnerId            = 0ull;
    uint64_t          pendingReleaseOwner     = 0ull;  // closed client whose settings are still on the card
    bool              overrideThermal         = false;
    bool              overrideStale           = false;
    uint64_t          lastMetricsOkNs         = 0ull;
    uint32_t          rpmEstMax               = kDefaultRpmEstMax;
    OdValidationError lastValidationError     = OdValidationError::Ok;
    uint32_t          s3ReapplyCount          = 0u;
    S3RestoreProfile  savedS3Profile          {};

    void reset_init(bool bootEn, bool hwOk, FanReason failReason, const OdFanLimits &lim) {
        OverDriveTable_t emptyBase {};
        OdPptLimits emptyPpt {};
        reset_init_od(bootEn, hwOk, failReason, lim, emptyPpt, emptyBase, 0u, 0u);
    }

    void reset_init_od(bool bootEn, bool hwOk, FanReason failReason,
                       const OdFanLimits &lim,
                       const OdPptLimits &pptLim,
                       const OverDriveTable_t &baseline,
                       uint32_t driverIfVer,
                       uint32_t smuVerId) {
        bootEnabled              = bootEn;
        limits                   = lim;
        pptLimits                = pptLim;
        smuDriverIfVersion       = driverIfVer;
        smuVersionId             = smuVerId;
        for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
            baselineCurve.tempC[i]  = baseline.FanLinearTempPoints[i];
            baselineCurve.pwmPct[i] = baseline.FanLinearPwmPoints[i];
        }
        baselineZeroRpmEnable    = baseline.FanZeroRpmEnable;
        baselineZeroRpmStopTempC = baseline.FanZeroRpmStopTemp;
        baselinePptPct           = baseline.Ppt;
        suspended                = false;
        mode                     = FanMode::Auto;
        source                   = GARNET_FAN_SRC_NONE;
        userPct                  = 0u;
        appliedMinPct            = 0u;
        customCurveActive        = false;
        activeCurve              = baselineCurve;
        zeroRpmOverride          = false;
        zeroRpmEnable            = (baseline.FanZeroRpmEnable != 0u);
        zeroRpmStopTempC         = baseline.FanZeroRpmStopTemp;
        zeroRpmHysteresisC       = 0u;
        pptActive                = false;
        pptOffsetPct             = baseline.Ppt;
        hasLease                 = false;
        leaseIncludesPpt         = false;
        leaseOwnerId             = 0ull;
        overrideThermal          = false;
        overrideStale            = false;
        lastMetricsOkNs          = 0ull;
        lastValidationError      = OdValidationError::Ok;

        if (!bootEn) {
            allowed       = false;
            baselineValid = hwOk;
            reason        = FanReason::DisabledBootArg;
        } else if (hung) {
            allowed       = false;
            baselineValid = false;
            reason        = FanReason::Hung;
        } else if (!hwOk) {
            allowed       = false;
            baselineValid = false;
            reason        = failReason;
        } else {
            allowed       = true;
            baselineValid = true;
            reason        = FanReason::Ok;
        }
    }

    bool fan_writes_allowed() const {
        return bootEnabled && allowed && baselineValid && !suspended && !hung &&
               limits.fanCurveSupported;
    }

    bool ppt_writes_allowed() const {
        return bootEnabled && allowed && baselineValid && !suspended && !hung &&
               pptLimits.pptSupported;
    }

    void note_observed_rpm(uint32_t rpm, uint32_t pwmPct) {
        if (rpm > rpmEstMax && rpm <= 10000u) {
            rpmEstMax = rpm;
        }
        if (rpm > 0u && pwmPct >= 20u && pwmPct <= 100u) {
            const uint32_t est = (rpm * 100u) / pwmPct;
            if (est > rpmEstMax && est <= 10000u) {
                rpmEstMax = est;
            }
        }
    }

    bool watchdog_should_arm() const {
        return (mode == FanMode::Manual || mode == FanMode::Override || pendingReleaseOwner != 0ull) &&
               allowed && baselineValid && !suspended && !hung;
    }

    OdCompositeDesired build_composite_desired(bool includePptReset = false) const {
        OdCompositeDesired d {};
        const bool inOverride = (mode == FanMode::Override);
        d.fanManualCurve = (mode == FanMode::Manual) && limits.fanCurveSupported;
        d.curve          = activeCurve;
        if (inOverride) {
            d.zeroRpmOverride = false;
            d.zeroRpmEnable   = (baselineZeroRpmEnable != 0u);
            d.zeroRpmStopTemp = baselineZeroRpmStopTempC;
        } else if (zeroRpmOverride) {
            d.zeroRpmOverride = true;
            d.zeroRpmEnable   = zeroRpmEnable;
            d.zeroRpmStopTemp = zeroRpmStopTempC;
        } else {
            d.zeroRpmOverride = false;
            d.zeroRpmEnable   = (baselineZeroRpmEnable != 0u);
            d.zeroRpmStopTemp = baselineZeroRpmStopTempC;
        }

        // During thermal override, temporarily clamp positive PPT boosts back to stock 0%
        // while preserving under-power caps (pptOffsetPct <= 0).
        if (pptActive && pptLimits.pptSupported) {
            if (inOverride && overrideThermal && pptOffsetPct > 0) {
                d.pptActive      = true;
                d.includePptMask = true;
                d.pptOffsetPct   = 0;
            } else {
                d.pptActive      = true;
                d.includePptMask = true;
                d.pptOffsetPct   = pptOffsetPct;
            }
        } else if (includePptReset && pptLimits.pptSupported) {
            d.pptActive      = false;
            d.includePptMask = true;
            d.pptOffsetPct   = baselinePptPct;
        }
        return d;
    }

    bool request_set(uint32_t reqMode, uint32_t reqPct, uint32_t reqSource,
                     bool lease, uint64_t ownerId, uint64_t nowNs, bool canWriteSmu,
                     FanAction *outAction, OdFanCurve *outCurve) {
        if (outAction) *outAction = FanAction::None;
        if (reqMode != GARNET_FAN_MODE_AUTO && reqMode != GARNET_FAN_MODE_MANUAL) return false;
        if (reqPct > 100u) return false;
        if (!fan_writes_allowed() || !canWriteSmu) {
            return false;
        }

        if (reqMode == GARNET_FAN_MODE_AUTO) {
            mode               = FanMode::Auto;
            source             = reqSource;
            userPct            = 0u;
            appliedMinPct      = 0u;
            customCurveActive  = false;
            activeCurve        = baselineCurve;
            zeroRpmOverride    = false;
            zeroRpmEnable      = (baselineZeroRpmEnable != 0u);
            zeroRpmStopTempC   = baselineZeroRpmStopTempC;
            zeroRpmHysteresisC = 0u;
            hasLease           = false;
            leaseIncludesPpt   = false;
            leaseOwnerId       = 0ull;
            overrideThermal    = false;
            overrideStale      = false;
            reason             = FanReason::Ok;
            lastValidationError = OdValidationError::Ok;
            if (outAction) *outAction = FanAction::WriteRestoreAuto;
            return true;
        }

        // 0% maps to firmware AUTO + FanZeroRpmEnable=1 without software temp gating.
        if (reqPct == 0u) {
            mode               = FanMode::Auto;
            source             = reqSource;
            userPct            = 0u;
            appliedMinPct      = 0u;
            customCurveActive  = false;
            activeCurve        = baselineCurve;
            zeroRpmOverride    = limits.zeroFanSupported;
            zeroRpmEnable      = limits.zeroFanSupported;
            zeroRpmStopTempC   = baselineZeroRpmStopTempC;
            zeroRpmHysteresisC = 0u;
            hasLease           = false;
            leaseIncludesPpt   = false;
            leaseOwnerId       = 0ull;
            overrideThermal    = false;
            overrideStale      = false;
            reason             = FanReason::Ok;
            lastValidationError = OdValidationError::Ok;
            if (outAction) *outAction = FanAction::WriteZeroRpmAuto;
            return true;
        }

        const uint32_t clamped = fan_clamp_pct(limits, reqPct);
        const OdFanCurve curve = fan_synth_curve(limits, clamped);
        source             = reqSource;
        userPct            = clamped;
        customCurveActive  = false;
        activeCurve        = curve;
        zeroRpmOverride    = limits.zeroFanSupported;
        zeroRpmEnable      = false;
        zeroRpmStopTempC   = baselineZeroRpmStopTempC;
        zeroRpmHysteresisC = 0u;
        hasLease           = lease;
        leaseIncludesPpt   = false;
        leaseOwnerId       = lease ? ownerId : 0ull;
        lastValidationError = OdValidationError::Ok;

        // If already in thermal override, store the new target for hysteresis release
        // without issuing a manual curve write while temperatures are still critical.
        if (mode == FanMode::Override && overrideThermal) {
            appliedMinPct = 0u;
            if (outAction) *outAction = FanAction::None;
            return true;
        }

        mode            = FanMode::Manual;
        appliedMinPct   = curve.pwmPct[0];
        overrideThermal = false;
        overrideStale   = false;
        lastMetricsOkNs = nowNs;
        reason          = FanReason::Ok;
        if (outCurve)  *outCurve  = curve;
        if (outAction) *outAction = FanAction::WriteManualCurve;
        return true;
    }

    // Transactional OverDrive mutation (5-point fan curve, Zero-RPM hysteresis, PPT limit,
    // or full reset-to-stock). Validates privilege, wire framing, and live SKU bounds before
    // mutating any state.
    bool request_od_set(const RDNA4OdRequest &req, uint32_t reqSource,
                        bool hasAdminPrivilege, uint64_t ownerId,
                        uint64_t nowNs, bool canWriteSmu,
                        bool *outNeedsWrite,
                        OdCompositeDesired *outDesired,
                        OdValidationError *outErr) {
        if (outNeedsWrite) *outNeedsWrite = false;
        if (outErr) *outErr = OdValidationError::Ok;

        if (!od_check_admin_privilege(hasAdminPrivilege)) {
            lastValidationError = OdValidationError::AdminRequired;
            if (outErr) *outErr = lastValidationError;
            return false;
        }
        if (req.version != RDNA4_OD_ABI_VERSION && req.version != RDNA4_UC_ABI_VERSION) {
            lastValidationError = OdValidationError::Unsupported;
            if (outErr) *outErr = lastValidationError;
            return false;
        }
        if ((req.flags & ~RDNA4_OD_FLAG_VALID_MASK) != 0u) {
            lastValidationError = OdValidationError::Unsupported;
            if (outErr) *outErr = lastValidationError;
            return false;
        }
        if (req.reserved0 != 0u || req.reserved1 != 0u ||
            req.reserved2[0] != 0u || req.reserved2[1] != 0u ||
            req.zero_rpm_enable > 1u) {
            lastValidationError = OdValidationError::Unsupported;
            if (outErr) *outErr = lastValidationError;
            return false;
        }
        for (uint32_t i = kNumOdFanCurvePoints; i < 8u; ++i) {
            if (req.curve_temp_c[i] != 0u || req.curve_pwm_pct[i] != 0u) {
                lastValidationError = OdValidationError::BadPointCount;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
        }
        if (!bootEnabled || !allowed || !baselineValid || suspended || hung || !canWriteSmu) {
            lastValidationError = OdValidationError::Unsupported;
            if (outErr) *outErr = lastValidationError;
            return false;
        }

        const bool lease = (req.flags & RDNA4_OD_FLAG_LEASE) != 0u;

        if (req.op == RDNA4_OD_OP_RESET_STOCK) {
            if (req.point_count != 0u) {
                lastValidationError = OdValidationError::BadPointCount;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            const bool resetPpt = pptLimits.pptSupported;
            mode                = FanMode::Auto;
            source              = reqSource;
            userPct             = 0u;
            appliedMinPct       = 0u;
            customCurveActive   = false;
            activeCurve         = baselineCurve;
            zeroRpmOverride     = false;
            zeroRpmEnable       = (baselineZeroRpmEnable != 0u);
            zeroRpmStopTempC    = baselineZeroRpmStopTempC;
            zeroRpmHysteresisC  = 0u;
            pptActive           = false;
            pptOffsetPct        = baselinePptPct;
            hasLease            = false;
            leaseIncludesPpt    = false;
            leaseOwnerId        = 0ull;
            overrideThermal     = false;
            overrideStale       = false;
            savedS3Profile      = S3RestoreProfile {};
            reason              = FanReason::Ok;
            lastValidationError = OdValidationError::Ok;
            if (outDesired) *outDesired = build_composite_desired(/*includePptReset=*/resetPpt);
            if (outNeedsWrite) *outNeedsWrite = true;
            return true;
        }

        bool applyCurve    = false;
        bool applyFanAuto  = false;
        bool applyZeroRpm  = false;
        bool applyPpt      = false;
        bool applyPptReset = false;

        switch (req.op) {
        case RDNA4_OD_OP_SET_FAN_CURVE:
            applyCurve   = true;
            applyZeroRpm = (req.flags & RDNA4_OD_FLAG_HAS_ZERO_RPM) != 0u;
            break;
        case RDNA4_OD_OP_SET_ZERO_RPM:
            if (req.point_count != 0u) {
                lastValidationError = OdValidationError::BadPointCount;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            applyZeroRpm = true;
            break;
        case RDNA4_OD_OP_SET_PPT:
            if (req.point_count != 0u) {
                lastValidationError = OdValidationError::BadPointCount;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            applyPptReset = (req.flags & RDNA4_OD_FLAG_PPT_RESET_STOCK) != 0u;
            applyPpt      = !applyPptReset;
            break;
        case RDNA4_OD_OP_SET_ALL:
            applyCurve    = (req.flags & RDNA4_OD_FLAG_HAS_FAN_CURVE) != 0u;
            applyFanAuto  = (req.flags & RDNA4_OD_FLAG_FAN_AUTO) != 0u;
            applyZeroRpm  = (req.flags & RDNA4_OD_FLAG_HAS_ZERO_RPM) != 0u;
            applyPpt      = (req.flags & RDNA4_OD_FLAG_HAS_PPT) != 0u;
            applyPptReset = (req.flags & RDNA4_OD_FLAG_PPT_RESET_STOCK) != 0u;
            if ((applyCurve && applyFanAuto) || (applyPpt && applyPptReset) ||
                (!applyCurve && !applyFanAuto && !applyZeroRpm && !applyPpt && !applyPptReset)) {
                lastValidationError = OdValidationError::Unsupported;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            if (!applyCurve && req.point_count != 0u) {
                lastValidationError = OdValidationError::BadPointCount;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            break;
        default:
            lastValidationError = OdValidationError::Unsupported;
            if (outErr) *outErr = lastValidationError;
            return false;
        }

        // ---- Validate all sub-parts before mutating state ----
        OdFanCurve nextCurve = activeCurve;
        bool nextHasCustomCurve = (mode == FanMode::Manual || mode == FanMode::Override);
        if (applyCurve) {
            if (!limits.fanCurveSupported) {
                lastValidationError = OdValidationError::Unsupported;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            OdFanCurve candidate {};
            for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
                candidate.tempC[i]  = req.curve_temp_c[i];
                candidate.pwmPct[i] = req.curve_pwm_pct[i];
            }
            const OdValidationError ce =
                amdgpu::smu14_od::od_validate_fan_curve(limits, candidate, req.point_count);
            if (ce != OdValidationError::Ok) {
                lastValidationError = ce;
                if (outErr) *outErr = ce;
                return false;
            }
            nextCurve = candidate;
            nextHasCustomCurve = true;
        } else if (applyFanAuto) {
            if (!limits.fanCurveSupported) {
                lastValidationError = OdValidationError::Unsupported;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            nextCurve = baselineCurve;
            nextHasCustomCurve = false;
        }

        bool nextZeroOverride = zeroRpmOverride;
        bool nextZeroEnable   = zeroRpmEnable;
        uint8_t nextZeroStop  = zeroRpmStopTempC;
        uint8_t nextZeroHyst  = zeroRpmHysteresisC;
        if (applyZeroRpm) {
            OdZeroRpmConfig zcfg {};
            zcfg.enable      = (req.zero_rpm_enable != 0u);
            zcfg.stopTempC   = req.zero_rpm_stop_temp_c;
            zcfg.hysteresisC = req.zero_rpm_hysteresis_c;
            uint8_t resolvedStop = baselineZeroRpmStopTempC;
            const OdValidationError ze = amdgpu::smu14_od::od_validate_zero_rpm(
                limits, baselineZeroRpmStopTempC, zcfg, nextHasCustomCurve, nextCurve, &resolvedStop);
            if (ze != OdValidationError::Ok) {
                lastValidationError = ze;
                if (outErr) *outErr = ze;
                return false;
            }
            nextZeroOverride = true;
            nextZeroEnable   = zcfg.enable;
            nextZeroStop     = resolvedStop;
            nextZeroHyst     = zcfg.hysteresisC;
        } else if (applyCurve && zeroRpmOverride && zeroRpmEnable) {
            // Re-validate active Zero-RPM stop temp + hysteresis against the new 5-point curve.
            OdZeroRpmConfig zcfg {};
            zcfg.enable      = true;
            zcfg.stopTempC   = zeroRpmStopTempC;
            zcfg.hysteresisC = zeroRpmHysteresisC;
            uint8_t resolvedStop = zeroRpmStopTempC;
            const OdValidationError ze = amdgpu::smu14_od::od_validate_zero_rpm(
                limits, baselineZeroRpmStopTempC, zcfg, true, nextCurve, &resolvedStop);
            if (ze != OdValidationError::Ok) {
                lastValidationError = ze;
                if (outErr) *outErr = ze;
                return false;
            }
            nextZeroStop = resolvedStop;
        } else if (applyFanAuto) {
            nextZeroOverride = false;
            nextZeroEnable   = (baselineZeroRpmEnable != 0u);
            nextZeroStop     = baselineZeroRpmStopTempC;
            nextZeroHyst     = 0u;
        }

        if (applyPpt || applyPptReset) {
            if (!pptLimits.pptSupported) {
                lastValidationError = OdValidationError::PptUnsupported;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
            if (applyPpt && !amdgpu::smu14_od::od_ppt_in_range(pptLimits, req.ppt_offset_pct)) {
                lastValidationError = OdValidationError::PptOutOfRange;
                if (outErr) *outErr = lastValidationError;
                return false;
            }
        }

        // ---- Commit validated state transactionally ----
        source              = reqSource;
        lastValidationError = OdValidationError::Ok;

        if (applyCurve) {
            customCurveActive = true;
            activeCurve       = nextCurve;
            userPct           = nextCurve.pwmPct[0];
            if (lease) {
                hasLease     = true;
                leaseOwnerId = ownerId;
            } else {
                hasLease         = false;
                leaseIncludesPpt = false;
                leaseOwnerId     = 0ull;
            }
            if (!(mode == FanMode::Override && overrideThermal)) {
                mode            = FanMode::Manual;
                appliedMinPct   = nextCurve.pwmPct[0];
                overrideThermal = false;
                overrideStale   = false;
                lastMetricsOkNs = nowNs;
                reason          = FanReason::Ok;
            } else {
                appliedMinPct = 0u;
            }
        } else if (applyFanAuto) {
            mode              = FanMode::Auto;
            userPct           = 0u;
            appliedMinPct     = 0u;
            customCurveActive = false;
            activeCurve       = baselineCurve;
            overrideThermal   = false;
            overrideStale     = false;
            if (!applyPpt || !lease) {
                hasLease         = false;
                leaseIncludesPpt = false;
                leaseOwnerId     = 0ull;
            }
            reason = FanReason::Ok;
        }

        zeroRpmOverride    = nextZeroOverride;
        zeroRpmEnable      = nextZeroEnable;
        zeroRpmStopTempC   = nextZeroStop;
        zeroRpmHysteresisC = nextZeroHyst;

        if (applyPpt) {
            pptActive    = true;
            pptOffsetPct = req.ppt_offset_pct;
            if (lease) {
                hasLease         = true;
                leaseIncludesPpt = true;
                leaseOwnerId     = ownerId;
            }
        } else if (applyPptReset) {
            pptActive        = false;
            pptOffsetPct     = baselinePptPct;
            leaseIncludesPpt = false;
        }

        // If already in thermal override and only fan curve/zero-RPM changed without PPT change,
        // wait for hysteresis release before writing manual curve to SMU.
        const bool deferForOverride = (mode == FanMode::Override && overrideThermal) &&
                                      !applyPpt && !applyPptReset && !applyFanAuto;
        if (deferForOverride) {
            if (outNeedsWrite) *outNeedsWrite = false;
            return true;
        }

        if (outDesired) *outDesired = build_composite_desired(/*includePptReset=*/applyPptReset);
        if (outNeedsWrite) *outNeedsWrite = true;
        return true;
    }

    // Re-validates and restores a persistent (non-lease) S3 profile after post-wake fan_init().
    // Returns true and outputs an atomic composite write payload if re-apply should run.
    bool plan_s3_reapply(uint64_t nowNs, bool canWriteSmu, OdCompositeDesired *outDesired) {
        if (!savedS3Profile.valid) return false;
        const S3RestoreProfile prof = savedS3Profile;
        savedS3Profile = S3RestoreProfile {};

        if (!bootEnabled || !allowed || !baselineValid || suspended || hung || !canWriteSmu) {
            return false;
        }

        bool anyApplied = false;
        bool nextManual = false;
        bool nextCustom = false;
        uint32_t nextUserPct = 0u;
        OdFanCurve nextCurve = baselineCurve;

        if (prof.fanManual && limits.fanCurveSupported) {
            if (prof.customCurve) {
                if (amdgpu::smu14_od::od_validate_fan_curve(limits, prof.curve, kNumOdFanCurvePoints) ==
                    OdValidationError::Ok) {
                    nextManual  = true;
                    nextCustom  = true;
                    nextCurve   = prof.curve;
                    nextUserPct = prof.curve.pwmPct[0];
                    anyApplied  = true;
                }
            } else if (prof.userPct > 0u && prof.userPct <= 100u) {
                const uint32_t clamped = fan_clamp_pct(limits, prof.userPct);
                nextManual  = true;
                nextCustom  = false;
                nextCurve   = fan_synth_curve(limits, clamped);
                nextUserPct = clamped;
                anyApplied  = true;
            }
        }

        bool nextZeroOverride = false;
        bool nextZeroEnable   = (baselineZeroRpmEnable != 0u);
        uint8_t nextZeroStop  = baselineZeroRpmStopTempC;
        uint8_t nextZeroHyst  = 0u;
        if (prof.zeroRpmOverride && limits.zeroFanSupported) {
            OdZeroRpmConfig zcfg {};
            zcfg.enable      = prof.zeroRpmEnable;
            zcfg.stopTempC   = prof.zeroRpmStopTempC;
            zcfg.hysteresisC = prof.zeroRpmHystC;
            uint8_t resolvedStop = baselineZeroRpmStopTempC;
            if (amdgpu::smu14_od::od_validate_zero_rpm(
                    limits, baselineZeroRpmStopTempC, zcfg, nextManual, nextCurve, &resolvedStop) ==
                OdValidationError::Ok) {
                nextZeroOverride = true;
                nextZeroEnable   = zcfg.enable;
                nextZeroStop     = resolvedStop;
                nextZeroHyst     = zcfg.hysteresisC;
                anyApplied       = true;
            }
        }

        bool nextPptActive = false;
        int16_t nextPptPct = baselinePptPct;
        if (prof.pptActive && amdgpu::smu14_od::od_ppt_in_range(pptLimits, prof.pptOffsetPct)) {
            nextPptActive = true;
            nextPptPct    = prof.pptOffsetPct;
            anyApplied    = true;
        }

        if (!anyApplied) return false;

        source             = prof.source;
        mode               = nextManual ? FanMode::Manual : FanMode::Auto;
        customCurveActive  = nextCustom;
        activeCurve        = nextCurve;
        userPct            = nextUserPct;
        appliedMinPct      = nextManual ? nextCurve.pwmPct[0] : 0u;
        zeroRpmOverride    = nextZeroOverride;
        zeroRpmEnable      = nextZeroEnable;
        zeroRpmStopTempC   = nextZeroStop;
        zeroRpmHysteresisC = nextZeroHyst;
        pptActive          = nextPptActive;
        pptOffsetPct       = nextPptPct;
        overrideThermal    = false;
        overrideStale      = false;
        lastMetricsOkNs    = nowNs;
        reason             = FanReason::Ok;
        ++s3ReapplyCount;
        if (outDesired) *outDesired = build_composite_desired(/*includePptReset=*/false);
        return true;
    }

    void on_client_close(uint64_t ownerId, bool canWriteSmu, FanAction *outAction,
                         bool *outResetPpt = nullptr) {
        if (outAction) *outAction = FanAction::None;
        if (outResetPpt) *outResetPpt = false;
        if (pendingReleaseOwner == ownerId) pendingReleaseOwner = 0ull;
        if (!hasLease || ownerId == 0ull || leaseOwnerId != ownerId) {
            return;
        }
        const bool hadPptLease = leaseIncludesPpt;
        hasLease           = false;
        leaseIncludesPpt   = false;
        leaseOwnerId       = 0ull;
        mode               = FanMode::Auto;
        userPct            = 0u;
        appliedMinPct      = 0u;
        customCurveActive  = false;
        activeCurve        = baselineCurve;
        zeroRpmOverride    = false;
        zeroRpmEnable      = (baselineZeroRpmEnable != 0u);
        zeroRpmStopTempC   = baselineZeroRpmStopTempC;
        zeroRpmHysteresisC = 0u;
        if (hadPptLease) {
            pptActive    = false;
            pptOffsetPct = baselinePptPct;
        }
        overrideThermal = false;
        overrideStale   = false;
        if (allowed && baselineValid && !suspended && !hung && canWriteSmu) {
            reason = FanReason::Ok;
            if (outResetPpt) *outResetPpt = hadPptLease && pptLimits.pptSupported;
            if (outAction) *outAction = FanAction::WriteRestoreAuto;
        }
    }

    void on_watchdog_tick(uint64_t nowNs, bool metricsFreshOk,
                          bool edgeValid, int32_t edgeC,
                          bool hotValid, int32_t hotC,
                          bool vramValid, int32_t vramC,
                          bool canWriteSmu,
                          FanAction *outAction, OdFanCurve *outCurve) {
        if (outAction) *outAction = FanAction::None;
        if (mode == FanMode::Auto || !allowed || !baselineValid || suspended || hung || !canWriteSmu) {
            return;
        }

        if (metricsFreshOk) {
            lastMetricsOkNs = nowNs;
        }
        const bool staleNow = fan_stale(lastMetricsOkNs, nowNs);
        const bool thermalNow = metricsFreshOk
            ? fan_override_eval(edgeValid, edgeC, hotValid, hotC, vramValid, vramC, overrideThermal)
            : overrideThermal;

        if (mode == FanMode::Manual) {
            if (thermalNow || staleNow) {
                overrideThermal = thermalNow;
                overrideStale   = staleNow;
                mode            = FanMode::Override;
                appliedMinPct   = 0u;
                reason          = thermalNow ? FanReason::ThermalOverride : FanReason::StaleTelemetry;
                if (outAction) *outAction = FanAction::WriteRestoreAuto;
            }
            return;
        }

        // Mode == Override
        overrideThermal = thermalNow;
        overrideStale   = staleNow;
        if (!overrideThermal && !overrideStale) {
            OdFanCurve curve {};
            if (customCurveActive) {
                curve = activeCurve;
            } else {
                const uint32_t clamped = fan_clamp_pct(limits, userPct);
                curve = fan_synth_curve(limits, clamped);
                activeCurve = curve;
            }
            mode          = FanMode::Manual;
            appliedMinPct = curve.pwmPct[0];
            reason        = FanReason::Ok;
            if (outCurve)  *outCurve  = curve;
            if (outAction) *outAction = FanAction::WriteManualCurve;
        } else {
            reason = overrideThermal ? FanReason::ThermalOverride : FanReason::StaleTelemetry;
        }
    }

    void on_write_result(bool ok, bool readbackOk) {
        if (ok && readbackOk) return;
        allowed            = false;
        mode               = FanMode::Auto;
        userPct            = 0u;
        appliedMinPct      = 0u;
        customCurveActive  = false;
        activeCurve        = baselineCurve;
        zeroRpmOverride    = false;
        zeroRpmEnable      = (baselineZeroRpmEnable != 0u);
        zeroRpmStopTempC   = baselineZeroRpmStopTempC;
        zeroRpmHysteresisC = 0u;
        pptActive          = false;
        pptOffsetPct       = baselinePptPct;
        hasLease           = false;
        leaseIncludesPpt   = false;
        leaseOwnerId       = 0ull;
        overrideThermal    = false;
        overrideStale      = false;
        savedS3Profile     = S3RestoreProfile {};
        reason             = FanReason::PmfwReject;
    }

    // Power transitions and hangs perform software reset only (zero SMU writes).
    // On S3Suspend, persistent non-lease custom OD settings are snapshotted for
    // safe re-validation and re-application after S3 resume.
    void on_power_event(PowerEvent ev) {
        switch (ev) {
        case PowerEvent::S3Suspend:
            if (!hasLease && !hung &&
                (mode == FanMode::Manual || mode == FanMode::Override ||
                 customCurveActive || zeroRpmOverride || pptActive)) {
                savedS3Profile.valid            = true;
                savedS3Profile.source           = source;
                savedS3Profile.fanManual        = (mode == FanMode::Manual || mode == FanMode::Override);
                savedS3Profile.customCurve      = customCurveActive;
                savedS3Profile.userPct          = userPct;
                savedS3Profile.curve            = activeCurve;
                savedS3Profile.zeroRpmOverride  = zeroRpmOverride;
                savedS3Profile.zeroRpmEnable    = zeroRpmEnable;
                savedS3Profile.zeroRpmStopTempC = zeroRpmStopTempC;
                savedS3Profile.zeroRpmHystC     = zeroRpmHysteresisC;
                savedS3Profile.pptActive        = pptActive;
                savedS3Profile.pptOffsetPct     = pptOffsetPct;
            } else {
                savedS3Profile = S3RestoreProfile {};
            }
            [[fallthrough]];
        case PowerEvent::S5Shutdown:
        case PowerEvent::Mode1Reset:
        case PowerEvent::BacoEnter:
            if (ev != PowerEvent::S3Suspend) {
                savedS3Profile = S3RestoreProfile {};
            }
            suspended          = true;
            baselineValid      = false;
            mode               = FanMode::Auto;
            userPct            = 0u;
            appliedMinPct      = 0u;
            customCurveActive  = false;
            activeCurve        = baselineCurve;
            zeroRpmOverride    = false;
            zeroRpmEnable      = (baselineZeroRpmEnable != 0u);
            zeroRpmStopTempC   = baselineZeroRpmStopTempC;
            zeroRpmHysteresisC = 0u;
            pptActive          = false;
            pptOffsetPct       = baselinePptPct;
            hasLease           = false;
            leaseIncludesPpt   = false;
            leaseOwnerId       = 0ull;
            overrideThermal    = false;
            overrideStale      = false;
            if (bootEnabled && !hung) reason = FanReason::Suspended;
            break;
        case PowerEvent::Hung:
            hung               = true;
            allowed            = false;
            baselineValid      = false;
            mode               = FanMode::Auto;
            userPct            = 0u;
            appliedMinPct      = 0u;
            customCurveActive  = false;
            activeCurve        = baselineCurve;
            zeroRpmOverride    = false;
            zeroRpmEnable      = (baselineZeroRpmEnable != 0u);
            zeroRpmStopTempC   = baselineZeroRpmStopTempC;
            zeroRpmHysteresisC = 0u;
            pptActive          = false;
            pptOffsetPct       = baselinePptPct;
            hasLease           = false;
            leaseIncludesPpt   = false;
            leaseOwnerId       = 0ull;
            overrideThermal    = false;
            overrideStale      = false;
            savedS3Profile     = S3RestoreProfile {};
            reason             = FanReason::Hung;
            break;
        case PowerEvent::ResumeReady:
            suspended = false;
            break;
        }
    }

    GarnetFanState to_smc_state() const {
        GarnetFanState s {};
        s.valid         = 1u;
        s.mode          = static_cast<uint32_t>(mode);
        s.source        = source;
        s.user_pct      = userPct;
        s.limit_min_pct = limits.pwmMin;
        s.limit_max_pct = limits.pwmMax;
        s.rpm_est_max   = rpmEstMax;
        s.override      = (mode == FanMode::Override) ? 1u : 0u;
        s.allowed       = fan_writes_allowed() ? 1u : 0u;
        s.suspended     = suspended ? 1u : 0u;
        s.reason        = static_cast<uint32_t>(reason);
        s.reserved0     = 0u;
        return s;
    }

    RDNA4FanState to_uc_state(uint32_t liveRpm, uint32_t livePwmPct) const {
        RDNA4FanState s {};
        s.version         = RDNA4_FAN_ABI_VERSION;
        s.mode            = static_cast<uint32_t>(mode);
        s.source          = source;
        s.user_pct        = userPct;
        s.applied_min_pct = appliedMinPct;
        s.limit_min_pct   = limits.pwmMin;
        s.limit_max_pct   = limits.pwmMax;
        s.override        = (mode == FanMode::Override) ? 1u : 0u;
        s.allowed         = fan_writes_allowed() ? 1u : 0u;
        s.fan_rpm         = liveRpm;
        s.fan_pwm_pct     = livePwmPct;
        s.reason          = static_cast<uint32_t>(reason);
        return s;
    }

    RDNA4OdState to_od_state(uint32_t liveRpm, uint32_t livePwmPct,
                             uint32_t socketPowerW, uint32_t boardPowerW) const {
        RDNA4OdState s {};
        s.version          = RDNA4_OD_ABI_VERSION;
        if (limits.fanCurveSupported) s.caps_mask |= RDNA4_OD_CAP_FAN_CURVE;
        if (limits.zeroFanSupported)  s.caps_mask |= RDNA4_OD_CAP_ZERO_RPM;
        if (pptLimits.pptSupported)   s.caps_mask |= RDNA4_OD_CAP_PPT;
        s.fan_mode         = static_cast<uint32_t>(mode);
        s.fan_custom_curve = customCurveActive ? 1u : 0u;
        s.source           = source;
        s.allowed          = fan_writes_allowed() ? 1u : 0u;
        s.override_active  = (mode == FanMode::Override) ? 1u : 0u;
        s.reason           = static_cast<uint32_t>(reason);
        s.validation_error = static_cast<uint32_t>(lastValidationError);
        s.fan_rpm          = liveRpm;
        s.fan_pwm_pct      = livePwmPct;
        s.socket_power_w   = socketPowerW;
        s.board_power_w    = boardPowerW;
        s.s3_reapply_count = s3ReapplyCount;
        const OdFanCurve &shown = (mode == FanMode::Manual || mode == FanMode::Override)
            ? activeCurve
            : baselineCurve;
        for (uint32_t i = 0u; i < kNumOdFanCurvePoints; ++i) {
            s.curve_temp_c[i]  = shown.tempC[i];
            s.curve_pwm_pct[i] = shown.pwmPct[i];
        }
        s.limit_pwm_min                 = limits.pwmMin;
        s.limit_pwm_max                 = limits.pwmMax;
        s.limit_temp_min_c              = limits.tempMin;
        s.limit_temp_max_c              = limits.tempMax;
        s.zero_rpm_enable               = zeroRpmEnable ? 1u : 0u;
        s.zero_rpm_stop_temp_c          = zeroRpmStopTempC;
        s.zero_rpm_hysteresis_c         = zeroRpmHysteresisC;
        s.baseline_zero_rpm_stop_temp_c = baselineZeroRpmStopTempC;
        s.ppt_offset_pct                = pptOffsetPct;
        s.ppt_min_pct                   = pptLimits.pptMinPct;
        s.ppt_max_pct                   = pptLimits.pptMaxPct;
        s.ppt_baseline_pct              = baselinePptPct;
        s.ppt_active                    = pptActive ? 1u : 0u;
        s.ppt_allowed                   = ppt_writes_allowed() ? 1u : 0u;
        s.smu_driver_if_version         = smuDriverIfVersion;
        s.smu_version_id                = smuVersionId;
        return s;
    }
};

// kIOReturn* values; garnet_fan_control.cpp checks that they match.
constexpr int32_t kFanWriteOk          = 0;
constexpr int32_t kFanWriteNoResources = static_cast<int32_t>(0xe00002beu);
constexpr int32_t kFanWriteIoError     = static_cast<int32_t>(0xe00002cau);
constexpr int32_t kFanWriteBusy        = static_cast<int32_t>(0xe00002d5u);
constexpr int32_t kFanWriteNotReady    = static_cast<int32_t>(0xe00002d8u);

// The SMU was not available and the write never started.
constexpr bool fan_write_busy(int32_t kr) {
    return kr == kFanWriteNotReady || kr == kFanWriteNoResources || kr == kFanWriteBusy;
}

// Sends the state `arb` has just moved to; `before` is the state it left. If the SMU is busy the
// move is undone and the caller gets the error. A failed write or readback is tried once more, and
// only a second failure turns fan control off. write(bool *readbackOk) returns an IOReturn.
template <class Write>
inline int32_t fan_commit_write(FanArbiter &arb, const FanArbiter &before, Write &&write) {
    bool readbackOk = true;
    int32_t kr = write(&readbackOk);
    if (fan_write_busy(kr)) {
        arb = before;
        return kr;
    }
    if (kr != kFanWriteOk || !readbackOk) {
        readbackOk = true;
        kr = write(&readbackOk);
        if (kr == kFanWriteOk && !readbackOk) kr = kFanWriteIoError;
    }
    arb.on_write_result(kr == kFanWriteOk, readbackOk);
    return kr;
}

} // namespace garnet_fan
