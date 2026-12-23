#pragma once
#include <stdint.h>
#include "garnet_boot_default_pure.h"
#include "garnet_boot_watchdog_pure.h"
#include "native_agdc_pure.h"

namespace garnetboot {

enum class ProbeVerdict : uint8_t {
    Admit = 0,
    KillSwitch,
    UnsupportedPci,
    KickerSilicon,
    FirmwareIncomplete,
    WatchdogParked,
    SafeBoot,
    RecoveryOrInstaller,
};

struct ProbeGateIn {
    bool garnetArgPresent;
    uint32_t garnetArgValue;
    bool asicSupported;
    bool isKicker;
    bool fwComplete;
    bool watchdogBypass;
    bool watchdogArmedThisBoot;
    uint32_t watchdogCount;
    bool safeBoot { false };
    bool recoveryOrInstaller { false };
    bool garnetSafeOptIn { false };
};

// Explicit Safe Boot / Recovery / Installer opt-in (`garnet-safe=1`).
constexpr bool safe_opt_in_enabled(bool argPresent, uint32_t argValue) {
    return argPresent && argValue == 1u;
}

constexpr bool boot_arg_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Match a standalone whitespace-delimited boot-arg token (and optionally `token=...`).
constexpr bool boot_args_has_token(const char *args, const char *token, bool allowEqValue) {
    if (!args || !token || token[0] == '\0') return false;
    const char *p = args;
    while (*p != '\0') {
        while (boot_arg_is_space(*p)) ++p;
        if (*p == '\0') break;
        const char *tokStart = p;
        while (*p != '\0' && !boot_arg_is_space(*p)) ++p;
        const char *t = token;
        const char *s = tokStart;
        while (s < p && *t != '\0' && *s == *t) {
            ++s;
            ++t;
        }
        if (*t == '\0') {
            if (s == p) return true;
            if (allowEqValue && *s == '=') return true;
        }
    }
    return false;
}

constexpr bool boot_args_is_safe_mode(const char *args) {
    return boot_args_has_token(args, "-x", false);
}

// Lilu-style boot-arg scan for macOS Recovery / Installer environments.
constexpr bool boot_args_is_recovery_or_installer(const char *args) {
    return boot_args_has_token(args, "rp0", true) ||
           boot_args_has_token(args, "root-dmg", true) ||
           boot_args_has_token(args, "auth-root-dmg", true) ||
           boot_args_has_token(args, "container-dmg", true);
}

// Shared fail-closed probe gate for GarnetDriver and AMDGarnetPrimaryFramebuffer.
constexpr ProbeVerdict probe_gate(const ProbeGateIn &in) {
    if (!on_unless_zero(in.garnetArgPresent, in.garnetArgValue)) return ProbeVerdict::KillSwitch;
    if (!in.asicSupported) return ProbeVerdict::UnsupportedPci;
    if (in.safeBoot && !in.garnetSafeOptIn) return ProbeVerdict::SafeBoot;
    if (in.recoveryOrInstaller && !in.garnetSafeOptIn) return ProbeVerdict::RecoveryOrInstaller;
    if (in.isKicker) return ProbeVerdict::KickerSilicon;
    if (!in.fwComplete) return ProbeVerdict::FirmwareIncomplete;
    if (!in.watchdogArmedThisBoot) {
        const WatchdogDecisionResult wd = garnet_watchdog_decide(true, in.watchdogBypass, in.watchdogCount);
        if (wd.decision == kWatchdogPark) return ProbeVerdict::WatchdogParked;
    }
    return ProbeVerdict::Admit;
}

enum class SingleGpuClaimVerdict : uint8_t {
    Admit = 0,
    DeclineOtherActive,
    YieldToConsoleSibling,
};

// Prefer the boot-console-owning RDNA4 GPU when claiming the single-active-GPU slot.
constexpr SingleGpuClaimVerdict single_gpu_claim_decide(bool otherGpuActive,
                                                        bool selfOwnsConsole,
                                                        bool siblingRdna4OwnsConsole) {
    if (otherGpuActive) return SingleGpuClaimVerdict::DeclineOtherActive;
    if (!selfOwnsConsole && siblingRdna4OwnsConsole) {
        return SingleGpuClaimVerdict::YieldToConsoleSibling;
    }
    return SingleGpuClaimVerdict::Admit;
}

constexpr int32_t kConsoleProbeScoreBoost = 5000;

constexpr int32_t probe_score_for_console(int32_t baseScore, bool ownsConsole) {
    if (!ownsConsole) return baseScore;
    return baseScore <= (INT32_MAX - kConsoleProbeScoreBoost)
               ? (baseScore + kConsoleProbeScoreBoost)
               : INT32_MAX;
}

// Decoupled display boot gate: admit display bring-up whenever display latch is ON
// and either EFI GOP console is on this GPU OR DCN discovery found a display candidate
// (any lit OTG or any HPD-sensed connector).
constexpr bool display_boot_enabled(bool dispLatchedOn,
                                    bool hasConsoleFb,
                                    bool hasDisplayCandidate = false) {
    return dispLatchedOn && (hasConsoleFb || hasDisplayCandidate);
}

// Explicit pre-boot multi-display override (`garnet-m6=1`); decoupled from default-ON
// `garnet-dual-display` so stale pre-boot DisplayNub checks stay intact.
constexpr bool m6_preboot_override(bool m6Present, uint32_t m6Val) {
    return m6Present && m6Val == 1u;
}

enum class State : uint8_t {
    Idle = 0,
    Holding,
    Linking,
    Armed,
    ReadyHeadless,
    Skipped,
    Failed,
};

enum class Reason : uint8_t {
    None = 0,
    MetalOff,
    StageOff,
    S1b,
    Hung,
    AuxOff,
    DispNub,
    NoFramebuffer,
    NoWrangler,
    Agdc,
    AccelTimeout,
    Adopt,
    Arm,
    HoldTimeout,
    Stopped,
    WatchdogParked,
    WatchdogUnreadable,
};

struct Pre {
    bool metalOn;
    bool stageFull;
    bool s1bOk;
    bool hung;
    bool auxOn;
    bool dispNub;
    bool m6;
};

// Evaluation order: metal, stage, s1b, hung, aux, dispNub && !m6.
constexpr Reason precheck(const Pre &p) {
    if (!p.metalOn) return Reason::MetalOff;
    if (!p.stageFull) return Reason::StageOff;
    if (!p.s1bOk) return Reason::S1b;
    if (p.hung) return Reason::Hung;
    if (!p.auxOn) return Reason::AuxOff;
    if (p.dispNub && !p.m6) return Reason::DispNub;
    return Reason::None;
}

// Outer safety ceiling on GarnetDriver::adjustBusy(+1) so a missing external
// dependency can never stall macOS boot indefinitely. Individual stages wait
// event-driven (IOKit matching notifications / condition wakeups) with bounded
// dead-letter rematch nudges. BootKC MUST stay strictly under XNU's 60 s
// IOKitWaitQuiet busy-timeout and the 60 s desktop recovery watchdog; late
// GarnetAccel arrival still promotes via link_admits_late() after release.
constexpr uint32_t kHoldCapMs            = 15000u;
constexpr uint32_t kBootKcHoldCapMs      = 45000u;
constexpr uint32_t kBootKcMatchBudgetMs  = 20000u;
constexpr uint32_t kWranglerAgdcCapMs    = 8000u;

constexpr uint32_t hold_cap_ms(bool bootKcLateBind) {
    return bootKcLateBind ? kBootKcHoldCapMs : kHoldCapMs;
}

// Compute the remaining hold-cap budget without ever extending total
// adjustBusy(+1) duration past capMs (keeping BootKC strictly < 60 s).
constexpr uint32_t rearm_match_timeout_ms(uint64_t elapsedMs,
                                          uint32_t capMs,
                                          uint32_t desiredMinMs) {
    (void)desiredMinMs;
    if (elapsedMs >= static_cast<uint64_t>(capMs)) return 0u;
    return static_cast<uint32_t>(static_cast<uint64_t>(capMs) - elapsedMs);
}

// Exponential backoff (500 -> 1000 -> 2000 -> 4000 ms) for dead-letter
// IOPCIDevice rematch nudges when an async matching event is coalesced/dropped.
constexpr uint32_t rematch_backoff_ms(uint32_t attempt) {
    if (attempt == 0u) return 500u;
    if (attempt == 1u) return 1000u;
    if (attempt == 2u) return 2000u;
    return 4000u;
}

// AGDC publish statuses that can clear while demand-loaded kexts (AppleGraphicsDeviceControl,
// IOAcceleratorFamily2) or peer services finish registering; fatal layout/ABI/start errors fail immediately.
constexpr bool agdc_status_transient(uint32_t st) {
    return st == rdna4agdc::kNoAgdc ||
           st == rdna4agdc::kNoFamily ||
           st == rdna4agdc::kNoFbPci ||
           st == rdna4agdc::kNoWrangler ||
           st == rdna4agdc::kHeld;
}

// Bounded retry backoff (50 -> 100 -> 200 -> 250 ms) while AGDC / IOAcceleratorFamily2
// metaclasses finish registering under the outer hold-cap ceiling.
constexpr uint32_t agdc_retry_delay_ms(uint32_t attempt) {
    if (attempt == 0u) return 50u;
    if (attempt == 1u) return 100u;
    if (attempt == 2u) return 200u;
    return 250u;
}

constexpr bool link_admits(State s, bool holdHeld) {
    return s == State::Linking && holdHeld;
}

// Late GarnetAccel arrival (or first-HPD display promotion from ReadyHeadless)
// is admitted after a hold-cap/AGDC timeout or headless boot provided the offer
// stayed open and neither shutdown nor GPU hang occurred.
constexpr bool link_admits_late(State s, bool holdHeld, bool lateLinkOpen,
                                bool cancelReq, bool hung) {
    if (cancelReq || hung) return false;
    if (link_admits(s, holdHeld)) return true;
    return lateLinkOpen && (s == State::Failed || s == State::ReadyHeadless);
}

// Keep lateLinkOpen active for HoldTimeout, AccelTimeout, Agdc, and NoWrangler
// so transient AGDC/Wrangler/matching delays never permanently lock out Metal.
constexpr bool should_keep_late_link(State finalState, Reason finalReason,
                                     bool offerActive, bool cancelReq, bool hung) {
    if (cancelReq || hung || !offerActive) return false;
    if (finalState != State::Failed) return false;
    return finalReason == Reason::HoldTimeout ||
           finalReason == Reason::AccelTimeout ||
           finalReason == Reason::Agdc ||
           finalReason == Reason::NoWrangler;
}

// On AGDC or Wrangler failure/timeout, degrade display state cleanly and still
// offer GarnetAccelerator unless cancelled or GPU-hung.
constexpr bool should_degrade_offer_on_agdc_failure(Reason agdcFailReason,
                                                    bool cancelReq, bool hung) {
    if (cancelReq || hung) return false;
    return agdcFailReason == Reason::Agdc ||
           agdcFailReason == Reason::NoWrangler ||
           agdcFailReason == Reason::HoldTimeout;
}

// On a headless boot (dispOn=false), the first HPD connect can re-latch display
// availability and open late link admission so DisplayPipe can arm without reboot.
constexpr bool should_promote_headless_on_hpd(bool dispLatchedOn,
                                              bool dispCurrentlyOn,
                                              bool dispDegraded,
                                              bool cancelReq,
                                              bool hung,
                                              State curState) {
    if (!dispLatchedOn || dispCurrentlyOn || dispDegraded || cancelReq || hung) {
        return false;
    }
    return curState == State::ReadyHeadless || curState == State::Failed;
}

// Monotonic boot-thread generation check so a stale thread that outlived stop()
// cannot touch a newer garnet_boot_hold() cycle's state.
constexpr bool boot_thread_gen_current(uint64_t threadGen, uint64_t activeGen) {
    return threadGen != 0ull && threadGen == activeGen;
}

// Secondary display bringup runs whenever the primary framebuffer is up and
// the GPU is neither stopping nor hung, even if GarnetAccel timed out or was disabled.
constexpr bool should_bringup_secondary(bool dispOn, bool primaryFbReady,
                                        bool cancelReq, bool hung,
                                        State finalState, Reason finalReason) {
    if (!dispOn || !primaryFbReady || cancelReq || hung) return false;
    if (finalState == State::Armed) return true;
    if (finalReason == Reason::Stopped || finalReason == Reason::Hung ||
        finalReason == Reason::NoFramebuffer ||
        finalReason == Reason::WatchdogParked || finalReason == Reason::WatchdogUnreadable) {
        return false;
    }
    return true;
}

constexpr State terminal_ready_state(bool dispOn) {
    return dispOn ? State::Armed : State::ReadyHeadless;
}

// Overflow-safe check for whether a bounded wait step still fits inside capMs.
constexpr bool step_fits_cap(uint64_t elapsedMs, uint32_t stepMs, uint32_t capMs) {
    return elapsedMs <= static_cast<uint64_t>(capMs) &&
           static_cast<uint64_t>(stepMs) <= static_cast<uint64_t>(capMs) - elapsedMs;
}

constexpr bool step_fits(uint64_t elapsedMs, uint32_t stepMs) {
    return step_fits_cap(elapsedMs, stepMs, kHoldCapMs);
}

constexpr const char *state_token(State s) {
    switch (s) {
    case State::Idle:          return "IDLE";
    case State::Holding:       return "HOLDING";
    case State::Linking:       return "LINKING";
    case State::Armed:         return "ARMED";
    case State::ReadyHeadless: return "READY_HEADLESS";
    case State::Skipped:       return "SKIPPED";
    case State::Failed:        return "FAILED";
    }
    return "UNKNOWN";
}

constexpr const char *reason_token(Reason r) {
    switch (r) {
    case Reason::None:          return "none";
    case Reason::MetalOff:      return "metal";
    case Reason::StageOff:      return "stage";
    case Reason::S1b:           return "s1b";
    case Reason::Hung:          return "hung";
    case Reason::AuxOff:        return "aux";
    case Reason::DispNub:       return "dispnub";
    case Reason::NoFramebuffer: return "framebuffer";
    case Reason::NoWrangler:    return "wrangler";
    case Reason::Agdc:          return "agdc";
    case Reason::AccelTimeout:  return "accel";
    case Reason::Adopt:         return "adopt";
    case Reason::Arm:           return "arm";
    case Reason::HoldTimeout:   return "hold-timeout";
    case Reason::Stopped:       return "stopped";
    case Reason::WatchdogParked:     return "watchdog-parked";
    case Reason::WatchdogUnreadable: return "watchdog-unreadable";
    }
    return "unknown";
}

// Atomic 1 -> 0 CAS; the single gate protecting adjustBusy(-1).
inline bool release_once(uint32_t *held) {
    if (!held) return false;
    uint32_t expected = 1u;
    return __atomic_compare_exchange_n(held, &expected, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

} // namespace garnetboot
