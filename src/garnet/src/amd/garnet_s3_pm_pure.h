#pragma once

#include <stddef.h>
#include <stdint.h>

#include "garnet_boot_default_pure.h"

namespace garnet_s3 {

constexpr uint64_t kMiB                     = 1ull << 20;
constexpr uint64_t kGiB                     = 1ull << 30;
constexpr uint64_t kDefaultHostReserveBytes = 2ull * kGiB;
constexpr uint64_t kDefaultMaxChunkBytes    = 16ull * kMiB;
constexpr uint64_t kEvictionPageSize        = 4096ull;

// Boot-arg helpers: ACPI S3 and IA32_PAT PA6=WC both default ON (=0 disables).
constexpr bool s3_boot_enabled(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

// Suspend without saving user VRAM when saving fails (=0 refuses the suspend instead).
constexpr bool s3_lossy_enabled(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

constexpr bool pat_wc_boot_enabled(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

// Framebuffers retain kIOPMPreventSystemSleep only when garnet-s3=0 disables S3.
constexpr bool prevent_system_sleep(bool s3OptIn) {
    return !s3OptIn;
}

// On macOS 26, kIOPMPreventSystemSleep alone blocks S3 but permits Idle Sleep
// (0xf -> 0x9). Acquire kIOPMDriverAssertionPreventSystemIdleSleepBit iff !s3OptIn.
constexpr bool prevent_system_idle_sleep(bool s3OptIn) {
    return !s3OptIn;
}

template <class CreateFn>
inline bool acquire_idle_sleep_assertion(bool allowS3, uint64_t &assertionId, CreateFn createFn) {
    if (!prevent_system_idle_sleep(allowS3) || assertionId != 0ull) return false;
    assertionId = createFn();
    return assertionId != 0ull;
}

template <class ReleaseFn>
inline bool release_idle_sleep_assertion(uint64_t &assertionId, ReleaseFn releaseFn) {
    if (assertionId == 0ull) return false;
    const uint64_t id = assertionId;
    assertionId = 0ull;
    releaseFn(id);
    return true;
}

// ---- S3 Suspend / Resume State Machine & Direct-PCI PM Ordering ------------

enum class S3State : uint8_t {
    Running = 0,
    Suspending = 1,
    Evicted = 2,
    Suspended = 3,
    Waking = 4,
    RebarChecked = 5,
    Restored = 6,
    WakeQuarantined = 7, // fail-closed terminal latch; never cleared in-boot
};

enum class QuarantineReason : uint8_t {
    None = 0,
    RebarCapMissing = 1,
    RebarRestoreFailed = 2,
    RebarSizeMismatch = 3,
    BarAddrMismatch = 4,
    Pfm64WindowMismatch = 5,
    DevCtl2RestoreFailed = 6,
    Mode1ResetFailed = 7,
    HwResumeFailed = 8,
    VramRestoreFailed = 9,
    DisplayRestoreFailed = 10,
    PmOrderingViolation = 11,
    PowerLostWhileRunning = 12,
    SuspendFailed = 13,
};

enum class TransitionError : uint8_t {
    Ok = 0,
    InvalidState = 1,
    Quarantined = 2,
    S3Disabled = 3,
    FbStillPoweredOn = 4, // Direct-PCI: FB power-off must precede GPU suspend
    GpuNotResumed = 5,    // Direct-PCI: GPU resume must precede FB power-on
};

constexpr const char *s3_state_name(S3State st) {
    switch (st) {
    case S3State::Running:         return "running";
    case S3State::Suspending:      return "suspending";
    case S3State::Evicted:         return "evicted";
    case S3State::Suspended:       return "suspended";
    case S3State::Waking:          return "waking";
    case S3State::RebarChecked:    return "rebar-checked";
    case S3State::Restored:        return "restored";
    case S3State::WakeQuarantined: return "wake-quarantined";
    }
    return "unknown";
}

constexpr const char *quarantine_reason_name(QuarantineReason r) {
    switch (r) {
    case QuarantineReason::None:                 return "none";
    case QuarantineReason::RebarCapMissing:      return "rebar-cap-missing";
    case QuarantineReason::RebarRestoreFailed:   return "rebar-restore-failed";
    case QuarantineReason::RebarSizeMismatch:    return "rebar-size-mismatch";
    case QuarantineReason::BarAddrMismatch:      return "bar-addr-mismatch";
    case QuarantineReason::Pfm64WindowMismatch:  return "pfm64-window-mismatch";
    case QuarantineReason::DevCtl2RestoreFailed: return "devctl2-restore-failed";
    case QuarantineReason::Mode1ResetFailed:     return "mode1-reset-failed";
    case QuarantineReason::HwResumeFailed:       return "hw-resume-failed";
    case QuarantineReason::VramRestoreFailed:    return "vram-restore-failed";
    case QuarantineReason::DisplayRestoreFailed: return "display-restore-failed";
    case QuarantineReason::PmOrderingViolation:  return "pm-ordering-violation";
    case QuarantineReason::PowerLostWhileRunning: return "power-lost-while-running";
    case QuarantineReason::SuspendFailed:        return "suspend-failed";
    }
    return "unknown";
}

// Aborted-S3 liveness test matching MP0_C2PMSG_81 polled twice ~100 ms apart:
// a live advancing counter means the GPU never lost power and needs Mode 1 reset
// before cold re-initialization.
constexpr bool psp_tos_alive_needs_mode1_reset(uint32_t sample1, uint32_t sample2) {
    if (sample1 == 0u || sample1 == 0xFFFFFFFFu) return false;
    if (sample2 == 0u || sample2 == 0xFFFFFFFFu) return false;
    return sample1 != sample2;
}

// The PSP sign-of-life register reads all ones for a short time after power returns.
constexpr uint32_t kPspSampleTries  = 20u;
constexpr uint32_t kPspSampleGapMs  = 10u;

// macOS sleeps even when the driver refuses to suspend, so a wake in Running does not prove that
// the card kept power. A PSP that was running before and now reads 0, or cannot be read at all,
// lost power together with VRAM and every page table.
constexpr bool wake_power_lost(S3State state, bool pspWasAlive, uint32_t pspSample) {
    return state == S3State::Running && pspWasAlive &&
           (pspSample == 0u || pspSample == 0xFFFFFFFFu);
}

struct S3StateMachine {
    S3State          state            { S3State::Running };
    QuarantineReason quarantineReason { QuarantineReason::None };
    bool             s3Enabled        { false };
    bool             fbPoweredOff     { false };
    bool             gpuResumed       { true };
    bool             abortedS3Wake    { false };
    uint32_t         sleepCycles      { 0u };
    uint32_t         wakeCycles       { 0u };
    uint32_t         abortedCycles    { 0u };
    uint32_t         oomRefusals      { 0u };
    bool             contentLost      { false }; // user VRAM was not saved before power-off
    uint32_t         lossySuspends    { 0u };

    void configure(bool enableS3) {
        if (state == S3State::WakeQuarantined) return;
        s3Enabled = enableS3;
    }

    bool is_quarantined() const { return state == S3State::WakeQuarantined; }

    bool can_gpu_suspend() const {
        return !is_quarantined() && s3Enabled && state == S3State::Running && fbPoweredOff;
    }

    bool can_fb_power_on() const {
        return !is_quarantined() && state == S3State::Running && gpuResumed;
    }

    // Direct-PCI PM ordering: framebuffer must power off before GPU suspend.
    TransitionError on_fb_power_off() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Running) return TransitionError::InvalidState;
        fbPoweredOff = true;
        return TransitionError::Ok;
    }

    // Direct-PCI PM ordering: framebuffer must not power on until GPU resume finishes.
    TransitionError on_fb_power_on() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Running || !gpuResumed) return TransitionError::GpuNotResumed;
        fbPoweredOff = false;
        return TransitionError::Ok;
    }

    TransitionError begin_suspend() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (!s3Enabled) return TransitionError::S3Disabled;
        if (state != S3State::Running) return TransitionError::InvalidState;
        if (!fbPoweredOff) return TransitionError::FbStillPoweredOn;
        state = S3State::Suspending;
        gpuResumed = false;
        abortedS3Wake = false;
        contentLost = false;
        return TransitionError::Ok;
    }

    // Fail-closed OOM refusal before hardware teardown: returns cleanly to Running
    // so caller reports kIOReturnNoMemory and preserves S0 operation with zero loss.
    TransitionError refuse_suspend_oom() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Suspending) return TransitionError::InvalidState;
        state = S3State::Running;
        gpuResumed = true;
        ++oomRefusals;
        return TransitionError::Ok;
    }

    // macOS sleeps anyway, so a suspend that cannot save user VRAM goes on without it.
    TransitionError mark_content_lost() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Suspending) return TransitionError::InvalidState;
        if (!contentLost) ++lossySuspends;
        contentLost = true;
        return TransitionError::Ok;
    }

    TransitionError mark_evicted() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Suspending) return TransitionError::InvalidState;
        state = S3State::Evicted;
        return TransitionError::Ok;
    }

    TransitionError finish_suspend() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Evicted) return TransitionError::InvalidState;
        state = S3State::Suspended;
        ++sleepCycles;
        return TransitionError::Ok;
    }

    // Early S3 abort (e.g. kIOMessageSystemWillNotSleep before D3/PrepareMp1ForUnload):
    // drops staging buffers and resumes S0 without cold re-init.
    TransitionError abort_suspend_early() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Suspending && state != S3State::Evicted) {
            return TransitionError::InvalidState;
        }
        state = S3State::Running;
        gpuResumed = true;
        ++abortedCycles;
        return TransitionError::Ok;
    }

    // Post-suspend wake (genuine S3 power-loss wake OR aborted-S3 after hw_suspend).
    TransitionError begin_wake(bool abortedS3Detected = false) {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Suspended) return TransitionError::InvalidState;
        state = S3State::Waking;
        abortedS3Wake = abortedS3Detected;
        if (abortedS3Detected) ++abortedCycles;
        return TransitionError::Ok;
    }

    TransitionError mark_rebar_checked() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Waking) return TransitionError::InvalidState;
        state = S3State::RebarChecked;
        return TransitionError::Ok;
    }

    TransitionError mark_restored() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::RebarChecked) return TransitionError::InvalidState;
        state = S3State::Restored;
        return TransitionError::Ok;
    }

    TransitionError finish_wake() {
        if (is_quarantined()) return TransitionError::Quarantined;
        if (state != S3State::Restored) return TransitionError::InvalidState;
        state = S3State::Running;
        gpuResumed = true;
        abortedS3Wake = false;
        contentLost = false;
        ++wakeCycles;
        return TransitionError::Ok;
    }

    // Sticky terminal latch: preserves the initial fault reason and blocks all
    // subsequent suspend, wake, or framebuffer power-on transitions.
    void quarantine(QuarantineReason reason) {
        if (quarantineReason == QuarantineReason::None && reason != QuarantineReason::None) {
            quarantineReason = reason;
        }
        state = S3State::WakeQuarantined;
        gpuResumed = false;
    }
};

// Action classifier for kIOMessageSystemWillNotSleep across all S3State values.
// Prevents stranding the GPU/displays suspended when macOS cancels sleep after
// performS3Suspend() already transitioned s3Machine.state to S3State::Suspended.
enum class WillNotSleepAction : uint8_t {
    ResumeTransitionsOnly = 0u, // Running && !fbPoweredOff: nothing torn down
    UnwindFbOnly          = 1u, // Running && fbPoweredOff: FB/DMUB torn down before suspend began
    UnwindEarlySuspend    = 2u, // Suspending / Evicted: abort drain, discard evicted, restore FB/DMUB
    FullS3Resume          = 3u, // Suspended: hw_suspend already ran -> must call performS3Resume()
    QuarantinedNoOp       = 4u, // WakeQuarantined: fail-closed terminal latch
};

constexpr WillNotSleepAction decide_will_not_sleep_action(S3State state, bool fbPoweredOff) {
    if (state == S3State::WakeQuarantined) return WillNotSleepAction::QuarantinedNoOp;
    if (state == S3State::Suspended) return WillNotSleepAction::FullS3Resume;
    if (state == S3State::Suspending || state == S3State::Evicted) {
        return WillNotSleepAction::UnwindEarlySuspend;
    }
    if (state == S3State::Running && fbPoweredOff) {
        return WillNotSleepAction::UnwindFbOnly;
    }
    return WillNotSleepAction::ResumeTransitionsOnly;
}

// Action classifier for kIOMessageSystemWillPowerOn when S3 is enabled.
// Avoids transiently quarantining GFXOFF on an already-resumed live GPU (e.g.
// DarkWake -> FullWake or post-setPowerState(1) WillPowerOn) while staying
// fail-closed whenever suspended, quarantined, or unable to confirm live PSP.
enum class WillPowerOnAction : uint8_t {
    QuarantineUntilVerified = 0u,
    KeepLive                = 1u,
};

constexpr WillPowerOnAction decide_will_power_on_action(S3State state,
                                                        bool s3OptIn,
                                                        bool gfxoffQuarantined,
                                                        bool smuSleepPending,
                                                        bool runPmSuspended,
                                                        bool pspWasAlive,
                                                        bool pspSampled,
                                                        uint32_t pspSample) {
    if (!s3OptIn || state != S3State::Running) {
        return WillPowerOnAction::QuarantineUntilVerified;
    }
    if (gfxoffQuarantined || smuSleepPending || runPmSuspended) {
        return WillPowerOnAction::QuarantineUntilVerified;
    }
    if (!pspWasAlive || !pspSampled || wake_power_lost(state, pspWasAlive, pspSample)) {
        return WillPowerOnAction::QuarantineUntilVerified;
    }
    return WillPowerOnAction::KeepLive;
}

// Action classifier for performS3Resume() when s3Machine.state != S3State::Suspended.
// Preserves terminal WakeQuarantined latches and refused-suspend power-loss quarantine,
// while verifying SMU and clearing transient WillPowerOn/HasPoweredOn quarantine on an
// already-resumed live GPU.
enum class RunningWakeAction : uint8_t {
    NoOp                = 0u,
    KeepQuarantined     = 1u,
    QuarantinePowerLost = 2u,
    VerifySmuAndClear   = 3u,
};

constexpr RunningWakeAction decide_running_wake_action(S3State state,
                                                       bool s3OptIn,
                                                       bool runPmSuspended,
                                                       bool pspWasAlive,
                                                       bool pspSampled,
                                                       uint32_t pspSample,
                                                       bool gfxoffQuarantined,
                                                       bool smuWakeUnverified,
                                                       bool smuSleepPending) {
    if (state == S3State::WakeQuarantined) {
        return RunningWakeAction::KeepQuarantined;
    }
    if (state != S3State::Running || !s3OptIn || runPmSuspended) {
        return RunningWakeAction::NoOp;
    }
    if (pspWasAlive && pspSampled && wake_power_lost(state, pspWasAlive, pspSample)) {
        return RunningWakeAction::QuarantinePowerLost;
    }
    if (gfxoffQuarantined || smuWakeUnverified || smuSleepPending) {
        if (!pspWasAlive || pspSampled) {
            return RunningWakeAction::VerifySmuAndClear;
        }
    }
    return RunningWakeAction::NoOp;
}

// ---- Host-RAM VRAM Eviction Budgeting & Chunk Plan -------------------------

enum class EvictionBudgetStatus : uint8_t {
    Ok = 0,
    InvalidChunkSize = 1,
    HostRamTooSmall = 2,
    ExceedsBudget = 3,
    ChunkCountOverflow = 4,
};

struct EvictionBudgetResult {
    bool                 ok             { false };
    EvictionBudgetStatus status         { EvictionBudgetStatus::ExceedsBudget };
    uint64_t             availableBytes { 0ull };
    uint64_t             chunkCount     { 0ull };
};

constexpr bool eviction_add_bytes(uint64_t &accum, uint64_t addBytes) {
    if (addBytes > ~0ull - accum) return false;
    accum += addBytes;
    return true;
}

constexpr EvictionBudgetResult eval_eviction_budget(uint64_t totalVramBytes,
                                                    uint64_t hostRamBytes,
                                                    uint64_t reserveBytes,
                                                    uint64_t maxChunkBytes) {
    EvictionBudgetResult res {};
    if (maxChunkBytes == 0ull || (maxChunkBytes & (kEvictionPageSize - 1ull)) != 0ull) {
        res.status = EvictionBudgetStatus::InvalidChunkSize;
        return res;
    }
    if (hostRamBytes <= reserveBytes) {
        res.status = EvictionBudgetStatus::HostRamTooSmall;
        return res;
    }
    res.availableBytes = hostRamBytes - reserveBytes;
    if (totalVramBytes > res.availableBytes) {
        res.status = EvictionBudgetStatus::ExceedsBudget;
        return res;
    }
    if (totalVramBytes == 0ull) {
        res.ok = true;
        res.status = EvictionBudgetStatus::Ok;
        res.chunkCount = 0ull;
        return res;
    }
    const uint64_t chunksMinusOne = (totalVramBytes - 1ull) / maxChunkBytes;
    if (chunksMinusOne >= static_cast<uint64_t>(UINT32_MAX)) {
        res.status = EvictionBudgetStatus::ChunkCountOverflow;
        return res;
    }
    res.chunkCount = chunksMinusOne + 1ull;
    res.ok = true;
    res.status = EvictionBudgetStatus::Ok;
    return res;
}

constexpr bool eviction_budget_ok(uint64_t totalVramBytes,
                                  uint64_t hostRamBytes,
                                  uint64_t reserveBytes,
                                  uint64_t maxChunkBytes) {
    return eval_eviction_budget(totalVramBytes, hostRamBytes, reserveBytes, maxChunkBytes).ok;
}

struct EvictionChunk {
    uint64_t offset { 0ull };
    uint64_t length { 0ull };
    uint32_t index  { 0u };
};

struct EvictionChunkPlan {
    uint64_t totalBytes    { 0ull };
    uint64_t maxChunkBytes { 0ull };
    uint64_t cursor        { 0ull };
    uint32_t nextIndex     { 0u };
    bool     valid         { false };

    bool init(uint64_t total, uint64_t maxChunk) {
        totalBytes = 0ull;
        maxChunkBytes = 0ull;
        cursor = 0ull;
        nextIndex = 0u;
        valid = false;
        if (maxChunk == 0ull || (maxChunk & (kEvictionPageSize - 1ull)) != 0ull) return false;
        if (total > 0ull && ((total - 1ull) / maxChunk) >= static_cast<uint64_t>(UINT32_MAX)) return false;
        totalBytes = total;
        maxChunkBytes = maxChunk;
        valid = true;
        return true;
    }

    uint64_t remaining_bytes() const {
        return valid && cursor <= totalBytes ? (totalBytes - cursor) : 0ull;
    }

    bool next(EvictionChunk &out) {
        if (!valid || cursor >= totalBytes) return false;
        const uint64_t rem = totalBytes - cursor;
        const uint64_t len = rem < maxChunkBytes ? rem : maxChunkBytes;
        out.offset = cursor;
        out.length = len;
        out.index = nextIndex++;
        cursor += len;
        return true;
    }
};

// ---- PCIe ReBAR (Ext Cap 0x15) + BAR0..5 + PFM64 + DEVCTL2 Restore ---------

constexpr uint32_t kPciCmdOffset            = 0x04u;
constexpr uint16_t kPciCmdMse               = 0x0002u;
constexpr uint16_t kPciCmdBme               = 0x0004u;
constexpr uint32_t kPciBar0Offset           = 0x10u;
constexpr uint32_t kPciBarCount             = 6u;
constexpr uint32_t kPciExtCapRebar          = 0x15u;
constexpr uint32_t kPciExtCapStart          = 0x100u;
constexpr uint32_t kRebarMaxEntries         = 6u;
constexpr uint32_t kPcieCapRegDevCtl2       = 0x28u;
constexpr uint16_t kPcieDevCtl2AtomicReq    = 1u << 6;
constexpr uint64_t kMaxBar0Bytes            = 32ull * kGiB;

constexpr bool is_pow2_u64(uint64_t v) {
    return v != 0ull && (v & (v - 1ull)) == 0ull;
}

constexpr uint32_t rebar_size_code(uint32_t ctrl) {
    return (ctrl >> 8) & 0x1Fu;
}

constexpr uint64_t rebar_bytes_from_ctrl(uint32_t ctrl) {
    const uint32_t code = rebar_size_code(ctrl);
    return code < 40u ? (1ull << (20u + code)) : 0ull;
}

constexpr uint64_t decode_bar0_phys(uint32_t lo, uint32_t hi) {
    const bool is64 = (lo & 0x6u) == 0x4u;
    return (is64 ? (static_cast<uint64_t>(hi) << 32) : 0ull) | static_cast<uint64_t>(lo & ~0xFu);
}

struct Pfm64Window {
    bool     valid { false };
    bool     is64  { false };
    uint64_t base  { 0ull };
    uint64_t limit { 0ull }; // inclusive upper byte address
};

// Decode PCI-to-PCI bridge Prefetchable Memory Base/Limit registers (0x24/0x26/0x28/0x2C).
constexpr Pfm64Window decode_bridge_pfm64(uint16_t prefBase16,
                                          uint16_t prefLimit16,
                                          uint32_t prefBaseUpper32,
                                          uint32_t prefLimitUpper32) {
    Pfm64Window w {};
    const uint16_t baseType = prefBase16 & 0xFu;
    const uint16_t limitType = prefLimit16 & 0xFu;
    if (baseType != limitType || (baseType != 0x0u && baseType != 0x1u)) {
        return w;
    }
    const bool is64 = (baseType == 0x1u);
    const uint64_t base = (is64 ? (static_cast<uint64_t>(prefBaseUpper32) << 32) : 0ull) |
                          (static_cast<uint64_t>(prefBase16 & 0xFFF0u) << 16);
    const uint64_t limit = (is64 ? (static_cast<uint64_t>(prefLimitUpper32) << 32) : 0ull) |
                           (static_cast<uint64_t>(prefLimit16 & 0xFFF0u) << 16) |
                           0xFFFFFull;
    if (base > limit) return w;
    w.valid = true;
    w.is64 = is64;
    w.base = base;
    w.limit = limit;
    return w;
}

constexpr bool pfm64_encloses(const Pfm64Window &w, uint64_t barPhys, uint64_t barLen) {
    if (!w.valid || barLen == 0ull) return false;
    if (barPhys > ~0ull - (barLen - 1ull)) return false;
    const uint64_t barEnd = barPhys + (barLen - 1ull);
    return barPhys >= w.base && barEnd <= w.limit;
}

struct PciS3Snapshot {
    bool     valid            { false };
    bool     hasRebar         { false };
    uint32_t rebarCapOff      { 0u };
    uint32_t bar0EntryIdx     { 0u };
    uint32_t rebarCtrl        { 0u };
    uint32_t barDwords[kPciBarCount] { 0u, 0u, 0u, 0u, 0u, 0u };
    uint64_t bar0Phys         { 0ull };
    uint64_t bar0Len          { 0ull };
    bool     hasPcieCap       { false };
    uint8_t  pcieCapOff       { 0u };
    bool     restoreAtomicReq { false };
    uint16_t savedDevCtl2     { 0u };
    uint16_t savedPciCmd      { 0u };
};

enum class PciRestoreStatus : uint8_t {
    Ok = 0,
    SnapshotInvalid = 1,
    RebarCapMissing = 2,
    RebarRestoreFailed = 3,
    RebarSizeMismatch = 4,
    BarDwordMismatch = 5,
    Bar0PhysMismatch = 6,
    Pfm64NotEnclosing = 7,
    DevCtl2Mismatch = 8,
};

struct PciRestoreReport {
    PciRestoreStatus status            { PciRestoreStatus::SnapshotInvalid };
    bool             rebarWasReset     { false };
    bool             atomicReqRestored { false };
    uint32_t         preWakeRebarCode  { 0u };
    uint32_t         postWakeRebarCode { 0u };
    QuarantineReason quarantineReason  { QuarantineReason::None };
};

template <class Rd32, class Rd16>
inline PciS3Snapshot capture_pci_s3_snapshot(bool hasRebar,
                                             uint32_t rebarCapOff,
                                             uint32_t bar0EntryIdx,
                                             uint64_t bar0Len,
                                             bool hasPcieCap,
                                             uint8_t pcieCapOff,
                                             bool atomicReqEnabled,
                                             Rd32 rd32,
                                             Rd16 rd16) {
    PciS3Snapshot snap {};
    if (!is_pow2_u64(bar0Len) || bar0Len > kMaxBar0Bytes) return snap;
    if (hasRebar) {
        if (rebarCapOff < kPciExtCapStart || (rebarCapOff & 3u) != 0u || bar0EntryIdx >= kRebarMaxEntries) {
            return snap;
        }
        const uint32_t hdr = rd32(rebarCapOff);
        if (hdr == 0u || hdr == 0xFFFFFFFFu || (hdr & 0xFFFFu) != kPciExtCapRebar) return snap;
        const uint32_t ctrl = rd32(rebarCapOff + 8u + 8u * bar0EntryIdx);
        if (rebar_bytes_from_ctrl(ctrl) != bar0Len) return snap;
        snap.hasRebar = true;
        snap.rebarCapOff = rebarCapOff;
        snap.bar0EntryIdx = bar0EntryIdx;
        snap.rebarCtrl = ctrl;
    }
    for (uint32_t i = 0u; i < kPciBarCount; ++i) {
        snap.barDwords[i] = rd32(kPciBar0Offset + 4u * i);
    }
    snap.bar0Phys = decode_bar0_phys(snap.barDwords[0], snap.barDwords[1]);
    if (snap.bar0Phys == 0ull || (snap.bar0Phys & (bar0Len - 1ull)) != 0ull) return snap;
    if (snap.bar0Phys > ~0ull - (bar0Len - 1ull)) return snap;
    snap.bar0Len = bar0Len;
    snap.savedPciCmd = rd16(kPciCmdOffset);
    if (hasPcieCap) {
        if (pcieCapOff < 0x40u || pcieCapOff > 0xD4u || (pcieCapOff & 3u) != 0u) return snap;
        snap.hasPcieCap = true;
        snap.pcieCapOff = pcieCapOff;
        snap.savedDevCtl2 = rd16(static_cast<uint32_t>(pcieCapOff) + kPcieCapRegDevCtl2);
        snap.restoreAtomicReq = atomicReqEnabled && ((snap.savedDevCtl2 & kPcieDevCtl2AtomicReq) != 0u);
    }
    snap.valid = true;
    return snap;
}

// Restores PCI_REBAR_CTRL (with MSE cleared during BAR reprogramming), BAR0..5,
// and DEVCTL2.ATOMIC_REQ, then verifies PFM64 enclosure. Fails closed on any mismatch.
template <class Rd32, class Wr32, class Rd16, class Wr16>
inline PciRestoreReport restore_and_verify_pci_s3(const PciS3Snapshot &snap,
                                                  const Pfm64Window &bridgePfm,
                                                  Rd32 rd32,
                                                  Wr32 wr32,
                                                  Rd16 rd16,
                                                  Wr16 wr16) {
    PciRestoreReport rep {};
    if (!snap.valid || !is_pow2_u64(snap.bar0Len) || snap.bar0Len > kMaxBar0Bytes || snap.bar0Phys == 0ull) {
        rep.status = PciRestoreStatus::SnapshotInvalid;
        rep.quarantineReason = QuarantineReason::BarAddrMismatch;
        return rep;
    }

    if (snap.hasRebar) {
        if (snap.rebarCapOff < kPciExtCapStart || snap.bar0EntryIdx >= kRebarMaxEntries) {
            rep.status = PciRestoreStatus::RebarCapMissing;
            rep.quarantineReason = QuarantineReason::RebarCapMissing;
            return rep;
        }
        const uint32_t hdr = rd32(snap.rebarCapOff);
        if (hdr == 0u || hdr == 0xFFFFFFFFu || (hdr & 0xFFFFu) != kPciExtCapRebar) {
            rep.status = PciRestoreStatus::RebarCapMissing;
            rep.quarantineReason = QuarantineReason::RebarCapMissing;
            return rep;
        }
        const uint32_t ctrlOff = snap.rebarCapOff + 8u + 8u * snap.bar0EntryIdx;
        const uint32_t curCtrl = rd32(ctrlOff);
        const uint32_t wantCode = rebar_size_code(snap.rebarCtrl);
        rep.preWakeRebarCode = rebar_size_code(curCtrl);
        rep.postWakeRebarCode = rep.preWakeRebarCode;

        if (rep.preWakeRebarCode != wantCode) {
            rep.rebarWasReset = true;
            const uint16_t curCmd = rd16(kPciCmdOffset);
            wr16(kPciCmdOffset, static_cast<uint16_t>(curCmd & ~kPciCmdMse));
            wr32(ctrlOff, snap.rebarCtrl);
            for (uint32_t i = 0u; i < kPciBarCount; ++i) {
                wr32(kPciBar0Offset + 4u * i, snap.barDwords[i]);
            }
            wr16(kPciCmdOffset, static_cast<uint16_t>(curCmd | kPciCmdMse | kPciCmdBme));

            const uint32_t rbCtrl = rd32(ctrlOff);
            rep.postWakeRebarCode = rebar_size_code(rbCtrl);
            if (rep.postWakeRebarCode != wantCode || rebar_bytes_from_ctrl(rbCtrl) != snap.bar0Len) {
                rep.status = PciRestoreStatus::RebarRestoreFailed;
                rep.quarantineReason = QuarantineReason::RebarRestoreFailed;
                return rep;
            }
        } else if (rebar_bytes_from_ctrl(curCtrl) != snap.bar0Len) {
            rep.status = PciRestoreStatus::RebarSizeMismatch;
            rep.quarantineReason = QuarantineReason::RebarSizeMismatch;
            return rep;
        }
    }

    uint32_t rbBars[kPciBarCount] {};
    for (uint32_t i = 0u; i < kPciBarCount; ++i) {
        rbBars[i] = rd32(kPciBar0Offset + 4u * i);
        if (rbBars[i] != snap.barDwords[i]) {
            rep.status = PciRestoreStatus::BarDwordMismatch;
            rep.quarantineReason = QuarantineReason::BarAddrMismatch;
            return rep;
        }
    }
    if (decode_bar0_phys(rbBars[0], rbBars[1]) != snap.bar0Phys) {
        rep.status = PciRestoreStatus::Bar0PhysMismatch;
        rep.quarantineReason = QuarantineReason::BarAddrMismatch;
        return rep;
    }

    if (!pfm64_encloses(bridgePfm, snap.bar0Phys, snap.bar0Len)) {
        rep.status = PciRestoreStatus::Pfm64NotEnclosing;
        rep.quarantineReason = QuarantineReason::Pfm64WindowMismatch;
        return rep;
    }

    if (snap.hasPcieCap && snap.restoreAtomicReq) {
        const uint32_t devCtl2Off = static_cast<uint32_t>(snap.pcieCapOff) + kPcieCapRegDevCtl2;
        const uint16_t curDevCtl2 = rd16(devCtl2Off);
        if ((curDevCtl2 & kPcieDevCtl2AtomicReq) == 0u) {
            wr16(devCtl2Off, static_cast<uint16_t>(curDevCtl2 | kPcieDevCtl2AtomicReq));
            const uint16_t rbDevCtl2 = rd16(devCtl2Off);
            if ((rbDevCtl2 & kPcieDevCtl2AtomicReq) == 0u) {
                rep.status = PciRestoreStatus::DevCtl2Mismatch;
                rep.quarantineReason = QuarantineReason::DevCtl2RestoreFailed;
                return rep;
            }
            rep.atomicReqRestored = true;
        }
    }

    rep.status = PciRestoreStatus::Ok;
    rep.quarantineReason = QuarantineReason::None;
    return rep;
}

// ---- Opt-In All-Core IA32_PAT (MSR 0x277) PA6=WC Pure Helpers --------------

constexpr uint32_t kMsrIa32Pat           = 0x00000277u;
constexpr uint32_t kCpuidLeaf1EdxPatBit  = 1u << 16;
constexpr uint8_t  kPatEntryCount        = 8u;
constexpr uint8_t  kPatTargetIndex       = 6u; // PA6 (PAT=1, PCD=1, PWT=0)
constexpr uint64_t kPatPa6ByteMask       = 0xFFull << 48;

constexpr uint8_t  kPatMemTypeUC         = 0x00u;
constexpr uint8_t  kPatMemTypeWC         = 0x01u;
constexpr uint8_t  kPatMemTypeWT         = 0x04u;
constexpr uint8_t  kPatMemTypeWP         = 0x05u;
constexpr uint8_t  kPatMemTypeWB         = 0x06u;
constexpr uint8_t  kPatMemTypeUCMinus    = 0x07u;
constexpr uint64_t kPatResetDefaultMsr   = 0x0007040600070406ull;

constexpr bool pat_cpu_supported(uint32_t cpuid1Edx) {
    return (cpuid1Edx & kCpuidLeaf1EdxPatBit) != 0u;
}

constexpr bool pat_mem_type_valid(uint8_t memType) {
    return memType == kPatMemTypeUC || memType == kPatMemTypeWC ||
           memType == kPatMemTypeWT || memType == kPatMemTypeWP ||
           memType == kPatMemTypeWB || memType == kPatMemTypeUCMinus;
}

constexpr uint8_t pat_pa_get(uint64_t msr, uint8_t index) {
    if (index >= kPatEntryCount) return 0xFFu;
    return static_cast<uint8_t>((msr >> (static_cast<uint32_t>(index) * 8u)) & 0xFFu);
}

constexpr bool pat_msr_valid(uint64_t msr) {
    for (uint8_t i = 0u; i < kPatEntryCount; ++i) {
        if (!pat_mem_type_valid(pat_pa_get(msr, i))) return false;
    }
    return true;
}

constexpr bool pat_pa6_needs_wc(uint64_t msr) {
    return pat_pa_get(msr, kPatTargetIndex) != kPatMemTypeWC;
}

constexpr uint64_t pat_apply_pa6_wc(uint64_t msr) {
    return (msr & ~kPatPa6ByteMask) | (static_cast<uint64_t>(kPatMemTypeWC) << 48);
}

constexpr bool pat_pa6_wc_preserved_others(uint64_t beforeMsr, uint64_t afterMsr) {
    return pat_msr_valid(afterMsr) &&
           pat_pa_get(afterMsr, kPatTargetIndex) == kPatMemTypeWC &&
           (beforeMsr & ~kPatPa6ByteMask) == (afterMsr & ~kPatPa6ByteMask);
}

// Plans a single-core IA32_PAT update. Returns true only when opt-in is active,
// CPUID advertises PAT, the existing MSR has no reserved encodings, and PA6 != WC.
constexpr bool pat_plan_core_update(bool optIn,
                                    uint32_t cpuid1Edx,
                                    uint64_t currentMsr,
                                    uint64_t &newMsrOut) {
    newMsrOut = currentMsr;
    if (!optIn || !pat_cpu_supported(cpuid1Edx) || !pat_msr_valid(currentMsr)) {
        return false;
    }
    if (!pat_pa6_needs_wc(currentMsr)) {
        return false;
    }
    newMsrOut = pat_apply_pa6_wc(currentMsr);
    return true;
}

struct PatAllCoreVerifyResult {
    bool     ok                { false };
    uint32_t totalCores        { 0u };
    uint32_t matchedCores      { 0u };
    uint32_t firstMismatchCore { 0u };
    uint64_t firstMismatchMsr  { 0ull };
};

// Verifies across all N logical cores that PA6 == WC, every PA0..7 entry is a valid
// architectural PAT type, and PA0..5/PA7 are bit-identical to pre-update values.
inline PatAllCoreVerifyResult pat_verify_all_cores(uint32_t cpuid1Edx,
                                                   const uint64_t *beforePerCore,
                                                   const uint64_t *afterPerCore,
                                                   uint32_t coreCount) {
    PatAllCoreVerifyResult res {};
    res.totalCores = coreCount;
    if (!pat_cpu_supported(cpuid1Edx) || !beforePerCore || !afterPerCore || coreCount == 0u) {
        return res;
    }
    bool recordedMismatch = false;
    for (uint32_t i = 0u; i < coreCount; ++i) {
        if (pat_pa6_wc_preserved_others(beforePerCore[i], afterPerCore[i])) {
            ++res.matchedCores;
        } else if (!recordedMismatch) {
            recordedMismatch = true;
            res.firstMismatchCore = i;
            res.firstMismatchMsr = afterPerCore[i];
        }
    }
    res.ok = (res.matchedCores == coreCount);
    return res;
}

enum class PostUmqKgqVerifyAction : uint8_t {
    Ok = 0,
    SkipNotInited = 1,
    QuarantineHung = 2,
    QuarantineProbeFailed = 3,
};

constexpr PostUmqKgqVerifyAction decide_post_umq_kgq_verify_action(bool cpInited,
                                                                     bool alreadyHung,
                                                                     uint32_t eopKr) {
    if (!cpInited) return PostUmqKgqVerifyAction::SkipNotInited;
    if (alreadyHung) return PostUmqKgqVerifyAction::QuarantineHung;
    return (eopKr == 0u) ? PostUmqKgqVerifyAction::Ok
                         : PostUmqKgqVerifyAction::QuarantineProbeFailed;
}

} // namespace garnet_s3
