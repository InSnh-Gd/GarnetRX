//
//  garnet_s3_driver_pure.h - S3 suspend/resume, ReBAR wake verification,
//  VRAM eviction budgeting, and runtime D3hot/BAMACO/BACO gating helpers.
//
#pragma once

#include <stdint.h>

#include "garnet_boot_default_pure.h"

namespace garnets3 {

// ACPI S3 deep sleep defaults ON (explicit garnet-s3=0 kill-switch disables);
// Runtime PM (BACO/BAMACO) stays strict opt-in (garnet-runpm=1).
constexpr bool s3_opt_in(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

constexpr bool runpm_opt_in(bool present, uint32_t value) {
    return present && value == 1u;
}

// Keep kIOPMPreventSystemSleep only when ACPI S3 is explicitly disabled (garnet-s3=0).
constexpr bool prevent_system_sleep(bool s3OptIn) {
    return !s3OptIn;
}

// Lock-free suspend barrier packing (phase:32 | inFlight:32) so try_enter()
// cannot race against begin_drain() / finish_suspend().
enum class BarrierPhase : uint32_t {
    Open        = 0u,
    Draining    = 1u,
    Suspended   = 2u,
    Quarantined = 3u,
};

struct SuspendBarrier {
    uint64_t packed = 0ull;

    static constexpr uint64_t encode(BarrierPhase p, uint32_t count) {
        return (static_cast<uint64_t>(static_cast<uint32_t>(p)) << 32) |
               static_cast<uint64_t>(count);
    }
    static constexpr BarrierPhase decode_phase(uint64_t v) {
        return static_cast<BarrierPhase>(static_cast<uint32_t>(v >> 32));
    }
    static constexpr uint32_t decode_count(uint64_t v) {
        return static_cast<uint32_t>(v & 0xFFFFFFFFull);
    }

    void reset() {
        __atomic_store_n(&packed, encode(BarrierPhase::Open, 0u), __ATOMIC_RELEASE);
    }

    BarrierPhase phase() const {
        return decode_phase(__atomic_load_n(&packed, __ATOMIC_ACQUIRE));
    }

    uint32_t in_flight() const {
        return decode_count(__atomic_load_n(&packed, __ATOMIC_ACQUIRE));
    }

    bool try_enter() {
        uint64_t cur = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        for (;;) {
            const BarrierPhase p = decode_phase(cur);
            const uint32_t cnt = decode_count(cur);
            if (p != BarrierPhase::Open || cnt >= 0x7FFFFFFFu) return false;
            const uint64_t next = encode(BarrierPhase::Open, cnt + 1u);
            if (__atomic_compare_exchange_n(&packed, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    void leave() {
        uint64_t cur = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint32_t cnt = decode_count(cur);
            if (cnt == 0u) return; // Fail closed: never borrow from upper 32-bit phase on underflow.
            const uint64_t next = encode(decode_phase(cur), cnt - 1u);
            if (__atomic_compare_exchange_n(&packed, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return;
            }
        }
    }

    bool begin_drain() {
        uint64_t cur = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        for (;;) {
            if (decode_phase(cur) != BarrierPhase::Open) return false;
            const uint64_t next = encode(BarrierPhase::Draining, decode_count(cur));
            if (__atomic_compare_exchange_n(&packed, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    bool finish_suspend() {
        uint64_t cur = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        for (;;) {
            if (decode_phase(cur) != BarrierPhase::Draining || decode_count(cur) != 0u) {
                return false;
            }
            const uint64_t next = encode(BarrierPhase::Suspended, 0u);
            if (__atomic_compare_exchange_n(&packed, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    bool abort_drain() {
        uint64_t cur = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        for (;;) {
            if (decode_phase(cur) != BarrierPhase::Draining) return false;
            const uint64_t next = encode(BarrierPhase::Open, decode_count(cur));
            if (__atomic_compare_exchange_n(&packed, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    bool resume_open() {
        uint64_t cur = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        for (;;) {
            if (decode_phase(cur) != BarrierPhase::Suspended) return false;
            const uint64_t next = encode(BarrierPhase::Open, 0u);
            if (__atomic_compare_exchange_n(&packed, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    void quarantine() {
        uint64_t cur = __atomic_load_n(&packed, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint64_t next = encode(BarrierPhase::Quarantined, decode_count(cur));
            if (__atomic_compare_exchange_n(&packed, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return;
            }
        }
    }
};

// Host-RAM eviction budgeting and chunk sizing for S3/BACO VRAM preservation.
constexpr uint64_t kEvictChunkBytes      = 16ull << 20;   // 16 MiB staging descriptor cap
constexpr uint64_t kSdmaCopyPacketBytes  = 4ull << 20;    // 4 MiB per SDMA linear copy packet
constexpr uint64_t kHostRamHeadroomBytes = 512ull << 20;  // keep at least 512 MiB host headroom

struct EvictionBudget {
    uint64_t requiredBytes;
    uint64_t maxAllowedBytes;
    uint32_t chunkCount;
    bool     ok;
};

constexpr uint64_t eviction_budget_limit(uint64_t hostRamBytes) {
    if (hostRamBytes <= kHostRamHeadroomBytes) return 0ull;
    const uint64_t keepHeadroom = hostRamBytes - kHostRamHeadroomBytes;
    const uint64_t halfRam = hostRamBytes >> 1;
    return keepHeadroom < halfRam ? keepHeadroom : halfRam;
}

constexpr EvictionBudget check_eviction_budget(uint64_t requiredBytes,
                                               uint64_t hostRamBytes,
                                               uint64_t chunkBytes = kEvictChunkBytes) {
    EvictionBudget out { requiredBytes, eviction_budget_limit(hostRamBytes), 0u, false };
    if (chunkBytes == 0ull) return out;
    if (requiredBytes == 0ull) {
        out.ok = true;
        return out;
    }
    if (requiredBytes > out.maxAllowedBytes) return out;
    const uint64_t chunks = (requiredBytes / chunkBytes) + ((requiredBytes % chunkBytes) ? 1ull : 0ull);
    if (chunks > 0xFFFFFFFFull) return out;
    out.chunkCount = static_cast<uint32_t>(chunks);
    out.ok = true;
    return out;
}

constexpr uint64_t eviction_chunk_len(uint64_t totalBytes,
                                      uint64_t offset,
                                      uint64_t chunkBytes = kEvictChunkBytes) {
    if (offset >= totalBytes || chunkBytes == 0ull) return 0ull;
    const uint64_t rem = totalBytes - offset;
    return rem < chunkBytes ? rem : chunkBytes;
}

constexpr uint32_t sdma_subcopy_len(uint64_t remainingBytes) {
    if (remainingBytes == 0ull) return 0u;
    const uint64_t n = remainingBytes < kSdmaCopyPacketBytes ? remainingBytes : kSdmaCopyPacketBytes;
    return static_cast<uint32_t>(n);
}

// SDMA7 DMA S3 VRAM eviction/restore policy (BAR0 CPU fallback preserved strictly
// for tiny < 64 KiB visible chunks, unaligned sizes, or SDMA unavailable).
constexpr uint64_t kS3SdmaMinBytes    = 64ull << 10; // 64 KiB threshold matching bo_zero_sdma_unlocked
constexpr uint32_t kS3SdmaMaxBatchOps = static_cast<uint32_t>(kEvictChunkBytes / kSdmaCopyPacketBytes);

enum class S3VramCopyMode : uint8_t {
    SdmaDma         = 0u,
    Bar0CpuFallback = 1u,
    Unavailable     = 2u,
};

constexpr S3VramCopyMode select_s3_vram_copy_mode(uint64_t bytes,
                                                  bool bar0Visible,
                                                  bool sdmaReady,
                                                  bool pageAligned,
                                                  bool dcc = false) {
    if (bytes == 0ull) return dcc ? S3VramCopyMode::Unavailable : S3VramCopyMode::Bar0CpuFallback;
    if (dcc) {
        return (sdmaReady && pageAligned) ? S3VramCopyMode::SdmaDma : S3VramCopyMode::Unavailable;
    }
    if (bar0Visible) {
        if (sdmaReady && pageAligned && bytes >= kS3SdmaMinBytes) {
            return S3VramCopyMode::SdmaDma;
        }
        return S3VramCopyMode::Bar0CpuFallback;
    }
    return (sdmaReady && pageAligned) ? S3VramCopyMode::SdmaDma : S3VramCopyMode::Unavailable;
}

// Fail closed on timeout, unresolved SDMA fence, device hang, or Inline DCC so CPU BAR0
// never races an in-flight/stalled DMA transaction or bypasses GFX12 DCC metadata.
constexpr bool s3_sdma_fallback_allowed(bool bar0Visible,
                                        bool timedOut,
                                        bool unresolvedFence,
                                        bool deviceHung,
                                        bool dcc = false) {
    return bar0Visible && !dcc && !timedOut && !unresolvedFence && !deviceHung;
}

struct S3SdmaSubCopy {
    uint64_t offset = 0ull;
    uint32_t bytes  = 0u;
};

struct S3SdmaBatchPlan {
    S3SdmaSubCopy ops[kS3SdmaMaxBatchOps] = {};
    uint32_t      count      = 0u;
    uint64_t      totalBytes = 0ull;
    bool          complete   = false;
};

constexpr S3SdmaBatchPlan plan_s3_sdma_batch(uint64_t chunkBytes) {
    S3SdmaBatchPlan plan {};
    if (chunkBytes == 0ull || chunkBytes > kEvictChunkBytes) return plan;
    uint64_t off = 0ull;
    while (off < chunkBytes && plan.count < kS3SdmaMaxBatchOps) {
        const uint32_t step = sdma_subcopy_len(chunkBytes - off);
        if (step == 0u) break;
        plan.ops[plan.count++] = S3SdmaSubCopy{ off, step };
        off += step;
    }
    plan.totalBytes = off;
    plan.complete   = (off == chunkBytes);
    return plan;
}

// Post-S3 ring WB seqno / hang-tracker re-seeding invariant:
// reset_ring_pointers_for_resume() zeroes CP/KCQ WB pages, which would leave
// retired=0 < emitted=N and cause the first post-S3 submit to self-deadlock on
// WAIT_REG_MEM64(seqAddr, N) and trip hang_detect immediately.
struct S3RingResumeSeed {
    uint64_t gfxWbSeq   = 0ull;
    uint64_t gfxRetired = 0ull;
    uint64_t kcqWbSeq   = 0ull;
    uint64_t kcqRetired = 0ull;
    uint64_t gfxWptr    = 0ull;
    uint64_t kcqWptr    = 0ull;
    bool     gfxHung    = false;
    bool     kcqHung    = false;
};

constexpr S3RingResumeSeed s3_ring_resume_seed(uint64_t gfxEmitted,
                                               uint64_t kcqEmitted,
                                               uint64_t cpWptrAfterResume,
                                               uint64_t kcqWptrAfterResume) {
    return S3RingResumeSeed{
        gfxEmitted,
        gfxEmitted,
        kcqEmitted,
        kcqEmitted,
        cpWptrAfterResume,
        kcqWptrAfterResume,
        false,
        false,
    };
}

// PCIe S3 snapshot, active ReBAR/BAR0..5/DEVCTL2 restore, and PFM64 verification.
constexpr uint32_t kPcieCapId                = 0x10u;
constexpr uint32_t kPciPmCapId               = 0x01u;
constexpr uint32_t kPciPmcsrOffset           = 0x04u;
constexpr uint32_t kPcieDevCtl2Offset        = 0x28u;
constexpr uint16_t kPcieDevCtl2AtomicReq     = 0x0040u;
constexpr uint16_t kPciCmdMemoryEnable       = 0x0002u;
constexpr uint16_t kPciCmdBusMasterEnable    = 0x0004u;
constexpr uint32_t kPciBridgePfmBaseOff      = 0x24u;
constexpr uint32_t kPciBridgePfmLimitOff     = 0x26u;
constexpr uint32_t kPciBridgePfmBaseUpperOff = 0x28u;
constexpr uint32_t kPciBridgePfmLimitUpperOff = 0x2Cu;

struct Pfm64Window {
    bool     valid;
    uint64_t base;
    uint64_t limitInclusive;
};

constexpr Pfm64Window decode_pfm64(uint16_t base16, uint16_t limit16,
                                   uint32_t baseUpper, uint32_t limitUpper) {
    Pfm64Window w { false, 0ull, 0ull };
    if ((base16 & 0x000Fu) != 0x0001u || (limit16 & 0x000Fu) != 0x0001u) return w;
    w.base = (static_cast<uint64_t>(baseUpper) << 32) |
             (static_cast<uint64_t>(base16 & 0xFFF0u) << 16);
    w.limitInclusive = (static_cast<uint64_t>(limitUpper) << 32) |
                       (static_cast<uint64_t>(limit16 & 0xFFF0u) << 16) | 0xFFFFFull;
    w.valid = w.base <= w.limitInclusive;
    return w;
}

constexpr bool pfm64_encloses(const Pfm64Window &win, uint64_t addr, uint64_t len) {
    if (!win.valid || len == 0ull || addr == 0ull) return false;
    if (addr > ~0ull - (len - 1ull)) return false;
    const uint64_t endInclusive = addr + (len - 1ull);
    return addr >= win.base && endInclusive <= win.limitInclusive;
}

constexpr uint32_t rebar_ctrl_size_code(uint32_t ctrl) {
    return (ctrl >> 8) & 0x1Fu;
}

constexpr uint32_t rebar_ctrl_patch_size(uint32_t currentCtrl, uint32_t desiredCode) {
    return (currentCtrl & ~(0x1Fu << 8)) | ((desiredCode & 0x1Fu) << 8);
}

constexpr bool rebar_needs_restore(uint32_t savedCtrl, uint32_t currentCtrl) {
    return rebar_ctrl_size_code(savedCtrl) != rebar_ctrl_size_code(currentCtrl);
}

constexpr uint64_t decode_bar_addr(const uint32_t bar[6], uint32_t idx) {
    if (idx >= 6u) return 0ull;
    const uint32_t lo = bar[idx];
    if ((lo & 1u) != 0u) return static_cast<uint64_t>(lo & ~3u);  // I/O BAR
    const bool is64 = ((lo & 0x6u) == 0x4u) && (idx + 1u < 6u);
    const uint64_t hi = is64 ? static_cast<uint64_t>(bar[idx + 1u]) << 32 : 0ull;
    return hi | static_cast<uint64_t>(lo & ~0xFu);
}

struct PciConfigSnapshot {
    uint32_t bar[6]          = {};
    uint64_t bar0Addr        = 0ull;
    uint64_t bar0Len         = 0ull;
    uint64_t bar2Addr        = 0ull;
    uint64_t bar5Addr        = 0ull;
    uint32_t rebarCapOff     = 0u;
    uint32_t rebarEntryIdx   = 0u;
    uint32_t rebarCtrl       = 0u;
    uint16_t command         = 0u;
    uint16_t devCtl2         = 0u;
    uint8_t  pcieCapOff      = 0u;
    bool     rebarPresent    = false;
    bool     devCtl2Valid    = false;
    bool     valid           = false;
};

enum class WakeVerifyResult : uint32_t {
    Ok              = 0u,
    DeviceDead      = 1u,
    RebarShrank     = 2u,
    Bar0Mismatch    = 3u,
    Bar2Mismatch    = 4u,
    Bar5Mismatch    = 5u,
    Pfm64Mismatch   = 6u,
    AtomicReqLost   = 7u,
};

constexpr bool wake_result_fatal(WakeVerifyResult r) {
    return r != WakeVerifyResult::Ok && r != WakeVerifyResult::AtomicReqLost;
}

constexpr const char *wake_verify_name(WakeVerifyResult r) {
    switch (r) {
    case WakeVerifyResult::Ok:            return "ok";
    case WakeVerifyResult::DeviceDead:    return "device-dead";
    case WakeVerifyResult::RebarShrank:   return "rebar-shrank";
    case WakeVerifyResult::Bar0Mismatch:  return "bar0-mismatch";
    case WakeVerifyResult::Bar2Mismatch:  return "bar2-mismatch";
    case WakeVerifyResult::Bar5Mismatch:  return "bar5-mismatch";
    case WakeVerifyResult::Pfm64Mismatch: return "pfm64-out-of-window";
    case WakeVerifyResult::AtomicReqLost: return "devctl2-atomic-lost";
    default:                              return "unknown";
    }
}

constexpr WakeVerifyResult verify_wake_pci(const PciConfigSnapshot &saved,
                                           const PciConfigSnapshot &after,
                                           const Pfm64Window &upstreamPfm64,
                                           bool checkPfm64) {
    if (after.bar[0] == 0xFFFFFFFFu || after.bar[2] == 0xFFFFFFFFu ||
        after.bar[5] == 0xFFFFFFFFu || after.command == 0xFFFFu) {
        return WakeVerifyResult::DeviceDead;
    }
    const uint16_t requiredCmdBits = static_cast<uint16_t>(
        saved.command & (kPciCmdMemoryEnable | kPciCmdBusMasterEnable));
    if (requiredCmdBits != 0u && (after.command & requiredCmdBits) != requiredCmdBits) {
        return WakeVerifyResult::DeviceDead;
    }
    if (saved.rebarPresent) {
        if (!after.rebarPresent ||
            rebar_ctrl_size_code(after.rebarCtrl) != rebar_ctrl_size_code(saved.rebarCtrl)) {
            return WakeVerifyResult::RebarShrank;
        }
    }
    if (after.bar0Addr != saved.bar0Addr || after.bar0Addr == 0ull) {
        return WakeVerifyResult::Bar0Mismatch;
    }
    if (saved.bar2Addr != 0ull && after.bar2Addr != saved.bar2Addr) {
        return WakeVerifyResult::Bar2Mismatch;
    }
    if (saved.bar5Addr != 0ull && after.bar5Addr != saved.bar5Addr) {
        return WakeVerifyResult::Bar5Mismatch;
    }
    if (checkPfm64 && saved.bar0Addr >= (1ull << 32) && saved.bar0Len != 0ull) {
        if (!pfm64_encloses(upstreamPfm64, after.bar0Addr, saved.bar0Len)) {
            return WakeVerifyResult::Pfm64Mismatch;
        }
    }
    if (saved.devCtl2Valid && (saved.devCtl2 & kPcieDevCtl2AtomicReq) != 0u) {
        if (!after.devCtl2Valid || (after.devCtl2 & kPcieDevCtl2AtomicReq) == 0u) {
            return WakeVerifyResult::AtomicReqLost;
        }
    }
    return WakeVerifyResult::Ok;
}

// Upstream soc24_need_reset_on_init/resume heuristic: two MP0_C2PMSG_81 reads
// 100 ms apart. Live ticking PSP TOS after an aborted S3 increments C2PMSG_81.
constexpr bool need_mode1_reset_on_resume(uint32_t sample1, uint32_t sample2) {
    if (sample1 == 0u || sample1 == 0xFFFFFFFFu || sample2 == 0xFFFFFFFFu) return false;
    return sample1 != sample2;
}

// SMU 14.0.2/14.0.3 PowerPlay combo table platform_caps parsing (smu_v14_0_2_pptable.h).
constexpr uint32_t kPptablePlatformCapsOffset = 32u;   // offsetof(smu_14_0_2_powerplay_table, platform_caps)
constexpr uint32_t kPptableMinHeaderBytes     = 36u;
constexpr uint32_t kPlatformCapBaco           = 0x08u; // SMU_14_0_2_PP_PLATFORM_CAP_BACO
constexpr uint32_t kPlatformCapMaco           = 0x10u; // SMU_14_0_2_PP_PLATFORM_CAP_MACO

constexpr bool parse_pptable_platform_caps(const uint8_t *buf, uint32_t len, uint32_t *outCaps) {
    if (!buf || !outCaps || len < kPptableMinHeaderBytes) return false;
    const uint32_t b0 = static_cast<uint32_t>(buf[kPptablePlatformCapsOffset + 0u]);
    const uint32_t b1 = static_cast<uint32_t>(buf[kPptablePlatformCapsOffset + 1u]);
    const uint32_t b2 = static_cast<uint32_t>(buf[kPptablePlatformCapsOffset + 2u]);
    const uint32_t b3 = static_cast<uint32_t>(buf[kPptablePlatformCapsOffset + 3u]);
    *outCaps = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    return true;
}

enum class RunPmMode : uint8_t {
    None   = 0u,
    Baco   = 1u,
    Bamaco = 2u,
};

// MACO extends BACO circuitry; fail closed to None if kPlatformCapBaco is absent.
constexpr RunPmMode select_runpm_mode(uint32_t platformCaps) {
    if ((platformCaps & kPlatformCapBaco) == 0u) return RunPmMode::None;
    if ((platformCaps & kPlatformCapMaco) != 0u) return RunPmMode::Bamaco;
    return RunPmMode::Baco;
}

constexpr const char *runpm_mode_name(RunPmMode mode) {
    switch (mode) {
    case RunPmMode::Bamaco: return "BAMACO";
    case RunPmMode::Baco:   return "BACO";
    case RunPmMode::None:
    default:                return "NONE";
    }
}

// Companion PCI Function 1 HDA audio detection and PMCSR D3 check.
constexpr uint16_t kAmdVendorId = 0x1002u;
constexpr uint8_t  kPciClassMultimedia = 0x04u;

constexpr bool pci_func1_is_amd_audio(uint16_t vendorId, uint32_t classRev) {
    if (vendorId != kAmdVendorId || classRev == 0xFFFFFFFFu) return false;
    const uint8_t baseClass = static_cast<uint8_t>((classRev >> 24) & 0xFFu);
    return baseClass == kPciClassMultimedia;
}

// Fail closed on 0xFFFF (dead link / unreadable config space): never treat 0xFFFF as D3.
constexpr bool pmcsr_is_d3(uint16_t pmcsr) {
    return pmcsr != 0xFFFFu && (pmcsr & 0x0003u) == 0x0003u;
}

// Four-way runtime PM entry gate (plus S3 inhibit, VCN, compute, and active audio stream interlocks).
struct RunPmGateInput {
    bool      optInEnabled          = false;
    bool      quarantined           = false;
    RunPmMode mode                  = RunPmMode::None;
    uint32_t  activeDisplayCount    = 0u;
    uint32_t  liveUserBar0MmapCount = 0u;
    uint32_t  inFlightSubmits       = 0u;
    bool      audioFuncPresent      = false;
    bool      audioFuncInD3         = false;
    bool      s3InProgress          = false;
    uint32_t  vcnActiveSubmits      = 0u;
    uint32_t  computeInFlight       = 0u;
    uint32_t  audioActiveRefCount   = 0u;
};

enum class RunPmGateReason : uint8_t {
    Allow           = 0u,
    Disabled        = 1u,
    Quarantined     = 2u,
    NoBacoCap       = 3u,
    DisplayActive   = 4u,
    UserBar0Mapped  = 5u,
    SubmitsInFlight = 6u,
    AudioInD0       = 7u,
    S3InProgress    = 8u,
    VcnActive       = 9u,
    ComputeInFlight = 10u,
    IdleHysteresis  = 11u,
};

constexpr RunPmGateReason evaluate_runpm_gate(const RunPmGateInput &in) {
    if (!in.optInEnabled) return RunPmGateReason::Disabled;
    if (in.quarantined) return RunPmGateReason::Quarantined;
    if (in.s3InProgress) return RunPmGateReason::S3InProgress;
    if (in.mode == RunPmMode::None) return RunPmGateReason::NoBacoCap;
    if (in.activeDisplayCount != 0u) return RunPmGateReason::DisplayActive;
    if (in.liveUserBar0MmapCount != 0u) return RunPmGateReason::UserBar0Mapped;
    if (in.vcnActiveSubmits != 0u) return RunPmGateReason::VcnActive;
    if (in.computeInFlight != 0u) return RunPmGateReason::ComputeInFlight;
    if (in.inFlightSubmits != 0u) return RunPmGateReason::SubmitsInFlight;
    if (in.audioActiveRefCount != 0u) return RunPmGateReason::AudioInD0;
    if (in.audioFuncPresent && !in.audioFuncInD3) return RunPmGateReason::AudioInD0;
    return RunPmGateReason::Allow;
}

// Detect whether a RunPM wake occurred across ensureAwake/noteActive even if entry
// completed while waiting on runPm.lock (mid-entry wake cancellation / serialization).
constexpr bool runpm_wake_needs_display_reset(bool wasSuspendedBefore,
                                              uint32_t wakeCountBefore,
                                              uint32_t wakeCountAfter,
                                              bool wakeSucceeded) {
    return wakeSucceeded && (wasSuspendedBefore || wakeCountAfter != wakeCountBefore);
}

constexpr const char *runpm_gate_name(RunPmGateReason r) {
    switch (r) {
    case RunPmGateReason::Allow:           return "allow";
    case RunPmGateReason::Disabled:        return "disabled";
    case RunPmGateReason::Quarantined:     return "quarantined";
    case RunPmGateReason::NoBacoCap:       return "no-baco-cap";
    case RunPmGateReason::DisplayActive:   return "display-active";
    case RunPmGateReason::UserBar0Mapped:  return "user-bar0-mapped";
    case RunPmGateReason::SubmitsInFlight: return "submits-in-flight";
    case RunPmGateReason::AudioInD0:       return "audio-func1-d0";
    case RunPmGateReason::S3InProgress:    return "s3-in-progress";
    case RunPmGateReason::VcnActive:       return "vcn-active";
    case RunPmGateReason::ComputeInFlight: return "compute-in-flight";
    case RunPmGateReason::IdleHysteresis:  return "idle-hysteresis";
    default:                               return "unknown";
    }
}

// Monotonic idle-hysteresis tracker for Runtime PM BAMACO/BACO entry.
struct RunPmHysteresis {
    uint64_t idleSinceNs = 0ull;

    void reset() { idleSinceNs = 0ull; }

    bool ready(uint64_t nowNs, bool gateAllowed, uint64_t thresholdNs) {
        if (!gateAllowed) {
            idleSinceNs = 0ull;
            return false;
        }
        if (idleSinceNs == 0ull || nowNs < idleSinceNs) {
            idleSinceNs = nowNs;
            return thresholdNs == 0ull;
        }
        return (nowNs - idleSinceNs) >= thresholdNs;
    }
};

// Multi-display DPMS UCLK unpin & active-output accounting policy:
// UCLK may drop to minimum DPM floor only when hardware DPMS actually blanked the
// primary output, no secondary output is scanning out, the user did not force UCLK
// pinned (garnet-uclk-pin=1), and VCN is idle (avoiding concurrent UCLK / DRAM
// P-state mutations with VCN ScopedPowerUpPstateGuard while OTG_MASTER_EN stays 1).
constexpr uint32_t gpu_active_display_count(bool primaryActive, bool secondaryActive) {
    return (primaryActive ? 1u : 0u) + (secondaryActive ? 1u : 0u);
}

constexpr bool dpms_may_unpin_uclk(bool primaryBlanked, bool secondaryActive,
                                   bool hwDpmsAllowed = true, bool uclkForcePin = false,
                                   bool vcnActive = false) {
    return primaryBlanked && hwDpmsAllowed && !secondaryActive && !uclkForcePin && !vcnActive;
}

// Ordered S3 teardown / wake step verification (DCN -> VCN -> SDMA -> RLC -> MES/CP -> IH/PSP -> SMU/PCIe).
enum class S3SuspendStage : uint8_t {
    None         = 0u,
    Display      = 1u,
    BarrierDrain = 2u,
    VramEvict    = 3u,
    VcnQuiesce   = 4u,
    SdmaQuiesce  = 5u,
    RlcCgOff     = 6u,
    MesCpStop    = 7u,
    IhPspStop    = 8u,
    SmuUnload    = 9u,
    IrqDisabled  = 10u,
};

enum class S3ResumeStage : uint8_t {
    None           = 0u,
    PciRebarVerify = 1u,
    Mode1Check     = 2u,
    ColdPost       = 3u,
    PspBoot        = 4u,
    HwResume       = 5u,
    VramRestore    = 6u,
    ContextRestore = 7u,
    DisplayRestore = 8u,
};

struct S3OrderValidator {
    S3SuspendStage lastSuspend = S3SuspendStage::None;
    S3ResumeStage  lastResume  = S3ResumeStage::None;
    bool           violated    = false;

    void begin_suspend() {
        lastSuspend = S3SuspendStage::None;
        violated = false;
    }

    bool record_suspend(S3SuspendStage next) {
        if (violated || static_cast<uint8_t>(next) != static_cast<uint8_t>(lastSuspend) + 1u) {
            violated = true;
            return false;
        }
        lastSuspend = next;
        return true;
    }

    bool suspend_complete() const {
        return !violated && lastSuspend == S3SuspendStage::IrqDisabled;
    }

    void begin_resume() {
        lastResume = S3ResumeStage::None;
        violated = false;
    }

    bool record_resume(S3ResumeStage next) {
        if (violated || static_cast<uint8_t>(next) != static_cast<uint8_t>(lastResume) + 1u) {
            violated = true;
            return false;
        }
        lastResume = next;
        return true;
    }

    bool resume_complete() const {
        return !violated && lastResume == S3ResumeStage::DisplayRestore;
    }
};

struct S3CycleTelemetry {
    uint32_t lastEvictedMiB  = 0u;
    uint32_t lastSuspendMs   = 0u;
    uint32_t lastResumeMs    = 0u;
    uint32_t oomRefusals     = 0u;
    uint32_t abortedCycles   = 0u;
    bool     lastRebarReset  = false;
};

// PCIe S5 shutdown / warm-restart quiesce helpers (shared by GPU Func 0 and HDA Func 1).
constexpr uint8_t  kPciRegVendorId         = 0x00u;
constexpr uint8_t  kPciRegCommand          = 0x04u;
constexpr uint8_t  kPciRegStatus           = 0x06u;
constexpr uint8_t  kPciRegCapPtr           = 0x34u;
constexpr uint16_t kPciCmdInterruptDisable = 0x0400u;
constexpr uint16_t kPciStatusCapList       = 0x0010u;
constexpr uint16_t kPciPmcsrPowerStateMask = 0x0003u;
constexpr uint16_t kPciPmcsrPmeEn          = 0x0100u;
constexpr uint16_t kPciPmcsrPmeStatus      = 0x8000u;
constexpr uint16_t kPciPmcsrD0             = 0x0000u;
constexpr uint16_t kPciPmcsrD3Hot          = 0x0003u;
constexpr uint32_t kPciCapMaxHops          = 48u;
constexpr uint32_t kPciD3HotDelayMs        = 10u;

constexpr uint16_t pci_s5_command_next(uint16_t curCmd) {
    return static_cast<uint16_t>((curCmd & ~kPciCmdBusMasterEnable) | kPciCmdInterruptDisable);
}

constexpr uint16_t pci_s5_pmcsr_next(uint16_t curPmcsr, bool enterD3hot) {
    return static_cast<uint16_t>(
        (curPmcsr & ~(kPciPmcsrPmeEn | kPciPmcsrPowerStateMask)) |
        kPciPmcsrPmeStatus |
        (enterD3hot ? kPciPmcsrD3Hot : kPciPmcsrD0));
}

struct PciS5QuiesceResult {
    bool     linkAlive   = false;
    bool     cmdUpdated  = false;
    bool     pmFound     = false;
    bool     pmUpdated   = false;
    bool     enteredD3   = false;
    uint8_t  pmCapOff    = 0u;
    uint16_t cmdBefore   = 0xFFFFu;
    uint16_t cmdAfter    = 0xFFFFu;
    uint16_t pmcsrBefore = 0xFFFFu;
    uint16_t pmcsrAfter  = 0xFFFFu;
};

template <class Rd8, class Rd16>
inline bool pci_find_pm_cap_pure(Rd8 &&rd8, Rd16 &&rd16, uint8_t *outOff) {
    if (!outOff) return false;
    *outOff = 0u;
    const uint16_t status = rd16(kPciRegStatus);
    if (status == 0xFFFFu || (status & kPciStatusCapList) == 0u) return false;
    const uint8_t rawCapPtr = rd8(kPciRegCapPtr);
    if (rawCapPtr == 0xFFu) return false;
    uint8_t off = static_cast<uint8_t>(rawCapPtr & 0xFCu);
    uint64_t visited = 0ull;
    for (uint32_t hop = 0u; hop < kPciCapMaxHops && off >= 0x40u; ++hop) {
        const uint32_t slot = static_cast<uint32_t>((off - 0x40u) >> 2);
        if (slot >= kPciCapMaxHops) return false;
        const uint64_t bit = 1ull << slot;
        if ((visited & bit) != 0ull) return false;
        visited |= bit;
        const uint16_t hdr = rd16(off);
        if (hdr == 0xFFFFu) return false;
        if (static_cast<uint8_t>(hdr & 0xFFu) == static_cast<uint8_t>(kPciPmCapId)) {
            if (off > 0xF8u) return false;
            *outOff = off;
            return true;
        }
        const uint8_t next = static_cast<uint8_t>((hdr >> 8) & 0xFCu);
        if (next == 0u) return false;
        off = next;
    }
    return false;
}

template <class Rd8, class Rd16>
inline bool pci_mmio_accessible_pure(Rd8 &&rd8, Rd16 &&rd16) {
    const uint16_t vid = rd16(kPciRegVendorId);
    if (vid == 0xFFFFu || vid == 0x0000u) return false;
    const uint16_t cmd = rd16(kPciRegCommand);
    if (cmd == 0xFFFFu || (cmd & kPciCmdMemoryEnable) == 0u) return false;
    uint8_t pmOff = 0u;
    if (!pci_find_pm_cap_pure(rd8, rd16, &pmOff)) return false;
    const uint16_t pmcsr = rd16(static_cast<uint8_t>(pmOff + kPciPmcsrOffset));
    if (pmcsr == 0xFFFFu) return false;
    return (pmcsr & kPciPmcsrPowerStateMask) == kPciPmcsrD0;
}

template <class Rd8, class Rd16, class Wr16, class DelayMs>
inline PciS5QuiesceResult pci_s5_quiesce_pure(Rd8 &&rd8, Rd16 &&rd16, Wr16 &&wr16,
                                              DelayMs &&delayMs, bool enterD3hot) {
    PciS5QuiesceResult res {};
    const uint16_t cmd = rd16(kPciRegCommand);
    res.cmdBefore = cmd;
    if (cmd == 0xFFFFu) return res;
    res.linkAlive = true;

    const uint16_t nextCmd = pci_s5_command_next(cmd);
    wr16(kPciRegCommand, nextCmd);
    (void)rd16(kPciRegCommand);
    res.cmdAfter   = nextCmd;
    res.cmdUpdated = true;

    uint8_t pmOff = 0u;
    if (!pci_find_pm_cap_pure(rd8, rd16, &pmOff)) return res;
    res.pmFound  = true;
    res.pmCapOff = pmOff;

    const uint8_t pmcsrReg = static_cast<uint8_t>(pmOff + kPciPmcsrOffset);
    const uint16_t pmcsr = rd16(pmcsrReg);
    res.pmcsrBefore = pmcsr;
    if (pmcsr == 0xFFFFu) return res;

    const uint16_t prevState = static_cast<uint16_t>(pmcsr & kPciPmcsrPowerStateMask);
    const uint16_t nextPmcsr = pci_s5_pmcsr_next(pmcsr, enterD3hot);
    wr16(pmcsrReg, nextPmcsr);
    (void)rd16(pmcsrReg);
    res.pmcsrAfter = nextPmcsr;
    res.pmUpdated  = true;
    res.enteredD3  = enterD3hot;
    if ((enterD3hot && prevState != kPciPmcsrD3Hot) ||
        (!enterD3hot && prevState == kPciPmcsrD3Hot)) {
        delayMs(kPciD3HotDelayMs);
    }
    return res;
}

} // namespace garnets3
