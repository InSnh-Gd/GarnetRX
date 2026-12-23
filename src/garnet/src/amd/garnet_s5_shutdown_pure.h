// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_s5_shutdown_pure.h: Freestanding S5 shutdown / warm-restart decision
// state machine, timeout bounds, and strict teardown ordering validator for
// healthy vs. GPU-HUNG (n1c_hung / kAdHung) paths.
#pragma once

#include <stdint.h>

#include "garnet_boot_default_pure.h"

namespace garnet_s5 {

// Default-ON warm-restart Mode-1 reset when GPU HUNG is latched.
// Triage kill-switch: garnet-s5-hung-reset=0 disables Mode-1 reset only while
// preserving fast bounded halts and fail-closed client quarantine.
constexpr bool s5_hung_reset_opt_in(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

// Capture pre-existing power/engine fault BEFORE GfxOffPowerEvent::Shutdown
// sets wakeUnverified. A latched GPU hang (gHungLatch=1) must be treated as
// faulted so S5 skips healthy-unload GFXCLK unclamp and PrepareMp1ForUnload.
constexpr bool s5_pre_existing_power_fault(bool gfxoffPowerQuarantined,
                                           bool wakeUnverified,
                                           bool gpuHung) {
    return gfxoffPowerQuarantined || wakeUnverified || gpuHung;
}

// Inside bringup_hw_suspend(), a hung GPU must:
//   - fail closed (return kIOReturnAborted) when bestEffort==false (stop/S3),
//     so callers never release DMA/VRAM backing under a wedged engine;
//   - skip all blocking queue/ring/PSP/SMU waits and issue immediate halts only
//     when bestEffort==true (S5 shutdown / warm restart).
constexpr bool bringup_hw_suspend_fail_closed(bool gpuHung, bool bestEffort) {
    return gpuHung && !bestEffort;
}

constexpr bool bringup_hw_suspend_skip_waits(bool gpuHung, bool bestEffort) {
    return gpuHung && bestEffort;
}

// Send smu_prepare_mp1_for_unload() only when GC MMIO teardown actually ran
// (gcAwakeForTeardown) and SMU is online and healthy; never notify MP1 when GC
// engine teardown was skipped.
constexpr bool s5_should_send_prepare_mp1_for_unload(bool sendPrepareUnload,
                                                     bool gcAwakeForTeardown,
                                                     bool smuOnline,
                                                     bool smuFaulted,
                                                     bool gpuHung) {
    return sendPrepareUnload && gcAwakeForTeardown && smuOnline &&
           !smuFaulted && !gpuHung;
}

// Legacy RB0 and non-fatal MES fallback paths skip the MES/KGQ mapping that
// GFXOFF arming relies on; keep GFXOFF suppressed whenever either is active.
constexpr bool gfxoff_legacy_path_blocked(bool cpLegacyRb, bool mesFailed) {
    return cpLegacyRb || mesFailed;
}

constexpr uint32_t kHealthySdmaPollMs       = 500u;
constexpr uint32_t kHealthyMesWaitUs        = 1000000u;
constexpr uint32_t kHealthyCpHaltPollMs     = 1000u;
constexpr uint32_t kHealthyPspDestroyWaitMs = 2000u;
constexpr uint32_t kMode1ResetSleepMs       = 1000u;
constexpr uint32_t kMode1EarlyReadyMs       = 3000u;

enum class S5TeardownMode : uint8_t {
    Healthy      = 0u,
    HungFastHalt = 1u,
    NoMmio       = 2u,
};

struct S5ShutdownInput {
    bool powerOff              = false;
    bool gpuHung               = false;
    bool mmioAccessible        = false;
    bool pcieLinkLost          = false;
    bool mp1Resolved           = false;
    bool preExistingPowerFault = false;
    bool hasBringupDev         = false;
    bool hungResetEnabled      = true;
};

struct S5ShutdownPlan {
    S5TeardownMode teardownMode             = S5TeardownMode::NoMmio;
    bool           runEarlyUnclampGfxclk    = false;
    bool           runVcnWaitFence          = false;
    bool           vcnForceRecoveringStop   = false;
    bool           runFbHdrExit             = false;
    bool           runN1cDrainWait          = false;
    bool           forceN1cQuarantine       = true;
    bool           skipHdcpTaUnload         = true;
    bool           sendPrepareMp1ForUnload  = false;
    bool           issueMode1Reset          = false;
    bool           restorePciAfterMode1     = false;
    bool           waitEarlyReadyAfterMode1 = false;
    bool           pciEnterD3hot            = false;
    uint32_t       maxSdmaPollMs            = 0u;
    uint32_t       maxMesWaitUs             = 0u;
    uint32_t       maxCpHaltPollMs          = 0u;
    uint32_t       maxPspDestroyWaitMs      = 0u;
    uint32_t       mode1SleepMs             = 0u;
    uint32_t       earlyReadyTimeoutMs      = 0u;
};

constexpr S5ShutdownPlan plan_s5_shutdown(const S5ShutdownInput &in) {
    S5ShutdownPlan p {};
    p.pciEnterD3hot      = in.powerOff;
    p.forceN1cQuarantine = true;

    if (!in.mmioAccessible || in.pcieLinkLost) {
        p.teardownMode     = S5TeardownMode::NoMmio;
        p.skipHdcpTaUnload = true;
        return p;
    }

    if (in.gpuHung) {
        const bool doMode1 = !in.powerOff && in.hungResetEnabled && in.mp1Resolved;
        p.teardownMode             = S5TeardownMode::HungFastHalt;
        p.runEarlyUnclampGfxclk    = false;
        p.runVcnWaitFence          = false;
        p.vcnForceRecoveringStop   = true;
        p.runFbHdrExit             = false;
        p.runN1cDrainWait          = false;
        p.forceN1cQuarantine       = true;
        p.skipHdcpTaUnload         = true;
        p.sendPrepareMp1ForUnload  = false;
        p.issueMode1Reset          = doMode1;
        p.restorePciAfterMode1     = doMode1;
        p.waitEarlyReadyAfterMode1 = doMode1;
        p.maxSdmaPollMs            = 0u;
        p.maxMesWaitUs             = 0u;
        p.maxCpHaltPollMs          = 0u;
        p.maxPspDestroyWaitMs      = 0u;
        p.mode1SleepMs             = doMode1 ? kMode1ResetSleepMs : 0u;
        p.earlyReadyTimeoutMs      = doMode1 ? kMode1EarlyReadyMs : 0u;
        return p;
    }

    const bool smuHealthy = !in.preExistingPowerFault;
    p.teardownMode             = S5TeardownMode::Healthy;
    p.runEarlyUnclampGfxclk    = smuHealthy;
    p.runVcnWaitFence          = true;
    p.vcnForceRecoveringStop   = false;
    p.runFbHdrExit             = true;
    p.runN1cDrainWait          = in.hasBringupDev;
    p.forceN1cQuarantine       = in.hasBringupDev;
    p.skipHdcpTaUnload         = false;
    p.sendPrepareMp1ForUnload  = smuHealthy;
    p.issueMode1Reset          = false;
    p.restorePciAfterMode1     = false;
    p.waitEarlyReadyAfterMode1 = false;
    p.maxSdmaPollMs            = kHealthySdmaPollMs;
    p.maxMesWaitUs             = kHealthyMesWaitUs;
    p.maxCpHaltPollMs          = kHealthyCpHaltPollMs;
    p.maxPspDestroyWaitMs      = kHealthyPspDestroyWaitMs;
    return p;
}

constexpr const char *teardown_mode_name(S5TeardownMode mode) {
    switch (mode) {
    case S5TeardownMode::Healthy:      return "healthy";
    case S5TeardownMode::HungFastHalt: return "hung-fast-halt";
    case S5TeardownMode::NoMmio:       return "no-mmio";
    default:                           return "unknown";
    }
}

// Strict S5 teardown ordering validator:
//   EarlyQuiesce -> PrimaryFb -> PeerFence -> ClientQuarantine -> IrqTeardown
//   -> HwSuspend -> [Mode1Reset -> PciRestore -> EarlyReady] -> PciS5Quiesce
enum class S5Stage : uint8_t {
    None             = 0u,
    EarlyQuiesce     = 1u,
    PrimaryFb        = 2u,
    PeerFence        = 3u,
    ClientQuarantine = 4u,
    IrqTeardown      = 5u,
    HwSuspend        = 6u,
    Mode1Reset       = 7u,
    PciRestore       = 8u,
    EarlyReady       = 9u,
    PciS5Quiesce     = 10u,
};

struct S5OrderValidator {
    S5Stage last       = S5Stage::None;
    bool    expectM1   = false;
    bool    violated   = false;

    void begin(bool expectMode1Reset) {
        last     = S5Stage::None;
        expectM1 = expectMode1Reset;
        violated = false;
    }

    bool record(S5Stage next) {
        if (violated) return false;
        const uint8_t l = static_cast<uint8_t>(last);
        const uint8_t n = static_cast<uint8_t>(next);
        if (last == S5Stage::HwSuspend && next == S5Stage::PciS5Quiesce && !expectM1) {
            last = next;
            return true;
        }
        if (last == S5Stage::HwSuspend && next == S5Stage::Mode1Reset && expectM1) {
            last = next;
            return true;
        }
        if (n != l + 1u) {
            violated = true;
            return false;
        }
        if ((next == S5Stage::Mode1Reset || next == S5Stage::PciRestore ||
             next == S5Stage::EarlyReady) && !expectM1) {
            violated = true;
            return false;
        }
        last = next;
        return true;
    }

    bool complete() const {
        return !violated && last == S5Stage::PciS5Quiesce;
    }
};

} // namespace garnet_s5
