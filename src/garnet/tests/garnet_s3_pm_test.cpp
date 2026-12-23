#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "garnet_s3_pm_pure.h"
#include "garnet_s3_driver_pure.h"

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s\n", what);
    }
}

void expect_u64(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::fprintf(stderr, "FAIL: %s: got %#llx want %#llx\n",
                     what,
                     static_cast<unsigned long long>(got),
                     static_cast<unsigned long long>(want));
    }
}

struct PciWriteOp {
    uint32_t off;
    uint32_t width; // 16 or 32
    uint32_t val;
};

struct MockPciCfg {
    std::unordered_map<uint32_t, uint32_t> dwords;
    std::unordered_map<uint32_t, uint16_t> words;
    std::vector<PciWriteOp> writes;
    bool lockRebarCtrl = false;
    bool lockDevCtl2 = false;

    uint32_t rd32(uint32_t off) const {
        auto it = dwords.find(off);
        return it != dwords.end() ? it->second : 0xFFFFFFFFu;
    }
    void wr32(uint32_t off, uint32_t val) {
        writes.push_back({ off, 32u, val });
        if (lockRebarCtrl && off >= garnet_s3::kPciExtCapStart) return;
        dwords[off] = val;
    }
    uint16_t rd16(uint32_t off) const {
        auto it = words.find(off);
        return it != words.end() ? it->second : 0xFFFFu;
    }
    void wr16(uint32_t off, uint16_t val) {
        writes.push_back({ off, 16u, val });
        if (lockDevCtl2 && off >= 0x40u) return;
        words[off] = val;
    }
};

constexpr uint32_t make_rebar_ctrl(uint32_t barIdx, uint32_t numBars, uint32_t sizeCode) {
    return (barIdx & 7u) | ((numBars & 7u) << 5) | ((sizeCode & 0x1Fu) << 8);
}

// Build a clean 64-bit PCIe bridge PFM64 window covering [base, limit] (1 MiB granularity).
constexpr garnet_s3::Pfm64Window make_pfm64(uint64_t base, uint64_t limit) {
    const uint16_t b16 = static_cast<uint16_t>(((base >> 16) & 0xFFF0u) | 0x1u);
    const uint16_t l16 = static_cast<uint16_t>(((limit >> 16) & 0xFFF0u) | 0x1u);
    const uint32_t bHi = static_cast<uint32_t>(base >> 32);
    const uint32_t lHi = static_cast<uint32_t>(limit >> 32);
    return garnet_s3::decode_bridge_pfm64(b16, l16, bHi, lHi);
}

void populate_mock_gpu(MockPciCfg &cfg,
                       uint32_t rebarOff,
                       uint32_t sizeCode,
                       uint64_t bar0Phys,
                       uint8_t pcieCapOff,
                       uint16_t devCtl2) {
    cfg.words[garnet_s3::kPciCmdOffset] = garnet_s3::kPciCmdMse | garnet_s3::kPciCmdBme;
    cfg.dwords[garnet_s3::kPciBar0Offset + 0u]  = static_cast<uint32_t>((bar0Phys & 0xFFFFFFF0ull) | 0xCu);
    cfg.dwords[garnet_s3::kPciBar0Offset + 4u]  = static_cast<uint32_t>(bar0Phys >> 32);
    cfg.dwords[garnet_s3::kPciBar0Offset + 8u]  = 0xF000000Cu;
    cfg.dwords[garnet_s3::kPciBar0Offset + 12u] = 0x00000004u;
    cfg.dwords[garnet_s3::kPciBar0Offset + 16u] = 0x0000E001u;
    cfg.dwords[garnet_s3::kPciBar0Offset + 20u] = 0xFE800000u;
    cfg.dwords[rebarOff] = garnet_s3::kPciExtCapRebar | (1u << 16);
    cfg.dwords[rebarOff + 4u] = 0x000FFFF0u;
    cfg.dwords[rebarOff + 8u] = make_rebar_ctrl(0u, 2u, sizeCode);
    cfg.words[static_cast<uint32_t>(pcieCapOff) + garnet_s3::kPcieCapRegDevCtl2] = devCtl2;
}

void test_boot_arg_and_sleep_veto() {
    using namespace garnet_s3;
    expect(s3_boot_enabled(false, 0u), "garnet-s3 absent defaults ON");
    expect(s3_boot_enabled(false, 1u), "garnet-s3 absent with value=1 defaults ON");
    expect(!s3_boot_enabled(true, 0u), "garnet-s3=0 kill-switch disables S3");
    expect(s3_boot_enabled(true, 2u), "garnet-s3 nonzero keeps S3 ON");
    expect(s3_boot_enabled(true, 1u), "garnet-s3=1 keeps S3 ON");

    expect(prevent_system_sleep(false), "S3 off retains kIOPMPreventSystemSleep");
    expect(!prevent_system_sleep(true), "S3 on lifts kIOPMPreventSystemSleep");
    expect(prevent_system_idle_sleep(false), "S3 off requests idle-sleep assertion");
    expect(!prevent_system_idle_sleep(true), "S3 on does not request idle-sleep assertion");

    {
        uint64_t id = 0ull;
        uint32_t creates = 0u, releases = 0u;
        uint64_t releasedId = 0ull;
        expect(!acquire_idle_sleep_assertion(true, id, [&]() { ++creates; return 0x42ull; }),
               "garnet-s3=1 never acquires idle-sleep assertion");
        expect(creates == 0u && id == 0ull, "garnet-s3=1 leaves assertion ID zero without calling PM root");
        expect(!release_idle_sleep_assertion(id, [&](uint64_t v) { ++releases; releasedId = v; }),
               "releasing unset assertion is a no-op");
        expect(releases == 0u, "no releasePMAssertion call when ID is zero");

        expect(acquire_idle_sleep_assertion(false, id, [&]() { ++creates; return 0x42ull; }),
               "garnet-s3=0 acquires idle-sleep assertion");
        expect(creates == 1u && id == 0x42ull, "assertion ID saved on acquire");
        expect(!acquire_idle_sleep_assertion(false, id, [&]() { ++creates; return 0x99ull; }),
               "second acquire while already held is idempotent");
        expect(creates == 1u && id == 0x42ull, "held assertion ID preserved");
        expect(release_idle_sleep_assertion(id, [&](uint64_t v) { ++releases; releasedId = v; }),
               "stop releases held idle-sleep assertion");
        expect(releases == 1u && releasedId == 0x42ull && id == 0ull,
               "released exact ID and cleared stored assertion ID");
        expect(!release_idle_sleep_assertion(id, [&](uint64_t v) { ++releases; releasedId = v; }),
               "repeated stop release is idempotent");
        expect(releases == 1u, "releasePMAssertion not called twice");
    }

    expect(pat_wc_boot_enabled(false, 0u), "garnet-pat-wc absent defaults ON");
    expect(pat_wc_boot_enabled(false, 1u), "garnet-pat-wc absent with stale value defaults ON");
    expect(!pat_wc_boot_enabled(true, 0u), "garnet-pat-wc=0 disables");
    expect(pat_wc_boot_enabled(true, 1u), "garnet-pat-wc=1 stays ON");
}

void test_state_machine_and_direct_pci_ordering() {
    using namespace garnet_s3;

    // 1. Default OFF refuses suspend cleanly.
    {
        S3StateMachine sm {};
        expect(sm.on_fb_power_off() == TransitionError::Ok, "fb power off succeeds while running");
        expect(sm.begin_suspend() == TransitionError::S3Disabled, "begin_suspend blocked when S3 disabled");
        expect(sm.state == S3State::Running, "state stays Running when S3 disabled");
    }

    // 2. Direct-PCI ordering: FB power-off MUST precede GPU suspend; GPU resume MUST precede FB power-on.
    {
        S3StateMachine sm {};
        sm.configure(true);
        expect(!sm.can_gpu_suspend(), "cannot suspend GPU while FB is still powered on");
        expect(sm.begin_suspend() == TransitionError::FbStillPoweredOn, "begin_suspend enforces FB power-off first");

        expect(sm.on_fb_power_off() == TransitionError::Ok, "FB power off recorded");
        expect(sm.can_gpu_suspend(), "GPU suspend permitted once FB powered off");
        expect(sm.begin_suspend() == TransitionError::Ok && sm.state == S3State::Suspending, "Running -> Suspending");
        expect(!sm.can_fb_power_on(), "FB cannot power on during Suspending");
        expect(sm.on_fb_power_on() == TransitionError::GpuNotResumed, "FB power-on blocked in Suspending");

        // Out-of-order transition guard (skipping Evicted).
        expect(sm.finish_suspend() == TransitionError::InvalidState, "cannot skip Evicted -> Suspended");
        expect(sm.mark_evicted() == TransitionError::Ok && sm.state == S3State::Evicted, "Suspending -> Evicted");
        expect(sm.on_fb_power_on() == TransitionError::GpuNotResumed, "FB power-on blocked in Evicted");

        expect(sm.finish_suspend() == TransitionError::Ok && sm.state == S3State::Suspended, "Evicted -> Suspended");
        expect_u64("sleepCycles incremented", sm.sleepCycles, 1u);
        expect(sm.on_fb_power_on() == TransitionError::GpuNotResumed, "FB power-on blocked in Suspended");

        // Full normal wake chain.
        expect(sm.begin_wake(false) == TransitionError::Ok && sm.state == S3State::Waking, "Suspended -> Waking");
        expect(!sm.abortedS3Wake, "genuine wake clears abortedS3Wake");
        expect(sm.on_fb_power_on() == TransitionError::GpuNotResumed, "FB power-on blocked in Waking");
        expect(sm.mark_restored() == TransitionError::InvalidState, "cannot skip RebarChecked");
        expect(sm.mark_rebar_checked() == TransitionError::Ok && sm.state == S3State::RebarChecked,
               "Waking -> RebarChecked");
        expect(sm.on_fb_power_on() == TransitionError::GpuNotResumed, "FB power-on blocked in RebarChecked");
        expect(sm.mark_restored() == TransitionError::Ok && sm.state == S3State::Restored,
               "RebarChecked -> Restored");
        expect(sm.on_fb_power_on() == TransitionError::GpuNotResumed, "FB power-on blocked in Restored");
        expect(sm.finish_wake() == TransitionError::Ok && sm.state == S3State::Running, "Restored -> Running");
        expect_u64("wakeCycles incremented", sm.wakeCycles, 1u);

        expect(sm.can_fb_power_on(), "FB power-on allowed after GPU Running");
        expect(sm.on_fb_power_on() == TransitionError::Ok && !sm.fbPoweredOff, "FB power-on succeeds after GPU resumed");
    }

    // 3. OOM refusal rolls back Suspending -> Running cleanly without quarantine.
    {
        S3StateMachine sm {};
        sm.configure(true);
        expect(sm.on_fb_power_off() == TransitionError::Ok, "fb off before OOM test");
        expect(sm.begin_suspend() == TransitionError::Ok, "enter Suspending");
        expect(sm.refuse_suspend_oom() == TransitionError::Ok, "OOM refusal rolls back");
        expect(sm.state == S3State::Running && sm.gpuResumed && !sm.is_quarantined(),
               "OOM refusal restores Running state without quarantine");
        expect_u64("oomRefusals == 1", sm.oomRefusals, 1u);
        expect(sm.on_fb_power_on() == TransitionError::Ok, "FB can power back on after OOM refusal");
    }

    // 3b. A refused suspend does not stop macOS from sleeping, so the wake must check the hardware.
    {
        S3StateMachine sm {};
        sm.configure(true);
        (void)sm.on_fb_power_off();
        (void)sm.begin_suspend();
        (void)sm.refuse_suspend_oom();
        (void)sm.on_fb_power_on();
        expect(!wake_power_lost(sm.state, true, 0x00312345u), "refused, then wake with PSP alive: power kept");
        expect(sm.state == S3State::Running, "refused, then wake with power kept stays running");
        expect(wake_power_lost(sm.state, true, 0u), "refused, then wake with PSP cleared: power lost");
        expect(wake_power_lost(sm.state, true, 0xFFFFFFFFu), "registers still unreadable count as power lost");
        sm.quarantine(QuarantineReason::PowerLostWhileRunning);
        expect(sm.is_quarantined() && sm.on_fb_power_on() == TransitionError::Quarantined,
               "power lost without a saved state fails closed");
        expect(std::strcmp(quarantine_reason_name(sm.quarantineReason), "power-lost-while-running") == 0,
               "power loss has its own reason");
        expect(!wake_power_lost(S3State::Running, false, 0u), "PSP that never ran proves nothing");
        expect(!wake_power_lost(S3State::Suspended, true, 0u), "a completed suspend takes the normal path");
        expect(!wake_power_lost(S3State::WakeQuarantined, true, 0u), "quarantine stays as it is");
    }

    // 3c. A suspend that cannot save VRAM still suspends, and the loss is remembered until the wake ends.
    {
        S3StateMachine sm {};
        sm.configure(true);
        expect(sm.mark_content_lost() == TransitionError::InvalidState, "running GPU has lost nothing");
        (void)sm.on_fb_power_off();
        (void)sm.begin_suspend();
        expect(sm.mark_content_lost() == TransitionError::Ok && sm.contentLost, "content lost while suspending");
        expect(sm.mark_evicted() == TransitionError::Ok && sm.finish_suspend() == TransitionError::Ok &&
               sm.state == S3State::Suspended, "content-lost suspend still reaches Suspended");
        expect(decide_will_not_sleep_action(sm.state, sm.fbPoweredOff) == WillNotSleepAction::FullS3Resume,
               "cancelled sleep after a content-lost suspend runs the full resume");
        expect(!wake_power_lost(sm.state, true, 0u), "content-lost suspend wakes through the cold path");
        (void)sm.begin_wake(false);
        (void)sm.mark_rebar_checked();
        (void)sm.mark_restored();
        expect(sm.contentLost, "loss is still known while restoring");
        expect(sm.finish_wake() == TransitionError::Ok && sm.state == S3State::Running && !sm.contentLost,
               "finished wake clears the loss");
        expect_u64("one lossy suspend counted", sm.lossySuspends, 1u);
        sm.quarantine(QuarantineReason::SuspendFailed);
        expect(sm.mark_content_lost() == TransitionError::Quarantined, "quarantine is final");
        expect(std::strcmp(quarantine_reason_name(sm.quarantineReason), "suspend-failed") == 0,
               "failed suspend has its own reason");
    }
    expect(s3_lossy_enabled(false, 0u) && s3_lossy_enabled(true, 1u) && !s3_lossy_enabled(true, 0u),
           "garnet-s3-lossy defaults on and 0 disables it");

    // 4. Aborted S3 paths: both early (Suspending/Evicted) and post-suspend (PSP TOS alive).
    {
        S3StateMachine sm {};
        sm.configure(true);
        expect(sm.on_fb_power_off() == TransitionError::Ok, "fb off early abort");
        expect(sm.begin_suspend() == TransitionError::Ok, "enter Suspending early abort");
        expect(sm.mark_evicted() == TransitionError::Ok, "enter Evicted early abort");
        expect(sm.abort_suspend_early() == TransitionError::Ok && sm.state == S3State::Running,
               "Evicted -> Running on early WillNotSleep abort");
        expect_u64("abortedCycles == 1", sm.abortedCycles, 1u);

        // Post-suspend aborted S3 (MP0_C2PMSG_81 advancing -> Mode 1 reset path).
        expect(psp_tos_alive_needs_mode1_reset(0x100u, 0x104u), "advancing MP0_C2PMSG_81 triggers Mode 1 reset");
        expect(!psp_tos_alive_needs_mode1_reset(0u, 0u), "zero MP0_C2PMSG_81 indicates genuine cold wake");
        expect(!psp_tos_alive_needs_mode1_reset(0x100u, 0x100u), "static MP0_C2PMSG_81 does not trigger Mode 1 reset");
        expect(!psp_tos_alive_needs_mode1_reset(0xFFFFFFFFu, 0x100u), "dead link 0xFFFFFFFF does not claim TOS alive");
        expect(!psp_tos_alive_needs_mode1_reset(0x100u, 0xFFFFFFFFu), "second sample 0xFFFFFFFF does not claim TOS alive");

        expect(sm.begin_suspend() == TransitionError::Ok &&
               sm.mark_evicted() == TransitionError::Ok &&
               sm.finish_suspend() == TransitionError::Ok, "reach Suspended");
        expect(sm.begin_wake(true) == TransitionError::Ok && sm.abortedS3Wake, "begin_wake(abortedS3=true)");
        expect_u64("abortedCycles == 2", sm.abortedCycles, 2u);
        expect(sm.mark_rebar_checked() == TransitionError::Ok &&
               sm.mark_restored() == TransitionError::Ok &&
               sm.finish_wake() == TransitionError::Ok && !sm.abortedS3Wake,
               "aborted-S3 wake completes back to Running");
    }

    // 5. Terminal WakeQuarantined fail-closed latch preserves initial reason forever.
    {
        S3StateMachine sm {};
        sm.configure(true);
        expect(sm.on_fb_power_off() == TransitionError::Ok, "fb off quarantine");
        expect(sm.begin_suspend() == TransitionError::Ok &&
               sm.mark_evicted() == TransitionError::Ok &&
               sm.finish_suspend() == TransitionError::Ok &&
               sm.begin_wake(false) == TransitionError::Ok, "reach Waking");
        sm.quarantine(QuarantineReason::RebarRestoreFailed);
        sm.quarantine(QuarantineReason::Pfm64WindowMismatch); // must not overwrite first reason
        expect(sm.is_quarantined() && sm.quarantineReason == QuarantineReason::RebarRestoreFailed,
               "WakeQuarantined preserves first fault reason");
        sm.configure(true);
        expect(sm.mark_rebar_checked() == TransitionError::Quarantined, "cannot advance out of WakeQuarantined");
        expect(sm.begin_suspend() == TransitionError::Quarantined, "cannot suspend once WakeQuarantined");
        expect(sm.on_fb_power_on() == TransitionError::Quarantined, "FB power-on permanently blocked in WakeQuarantined");
        expect(sm.abort_suspend_early() == TransitionError::Quarantined, "abort cannot clear WakeQuarantined");
    }
}

void test_eviction_budget_and_chunk_plan() {
    using namespace garnet_s3;

    // 1. Typical 32 GiB host RAM, 2 GiB reserve, 16 MiB chunks: 8 GiB & 16 GiB VRAM fit; 30 GiB fits exact; 30 GiB + 4 KiB refused.
    expect(eviction_budget_ok(0ull, 32ull * kGiB, kDefaultHostReserveBytes, kDefaultMaxChunkBytes),
           "0 bytes live VRAM fits");
    expect(eviction_budget_ok(8ull * kGiB, 32ull * kGiB, kDefaultHostReserveBytes, kDefaultMaxChunkBytes),
           "8 GiB live VRAM fits in 32 GiB host");
    expect(eviction_budget_ok(30ull * kGiB, 32ull * kGiB, kDefaultHostReserveBytes, kDefaultMaxChunkBytes),
           "exact headroom boundary fits");
    const auto over = eval_eviction_budget(30ull * kGiB + 4096ull, 32ull * kGiB,
                                           kDefaultHostReserveBytes, kDefaultMaxChunkBytes);
    expect(!over.ok && over.status == EvictionBudgetStatus::ExceedsBudget,
           "exceeding headroom by 1 page fails closed (kIOReturnNoMemory)");

    // 2. 16 GiB host RAM + 16 GiB VRAM live exceeds safe budget with 2 GiB reserve.
    expect(!eviction_budget_ok(16ull * kGiB, 16ull * kGiB, kDefaultHostReserveBytes, kDefaultMaxChunkBytes),
           "16 GiB live VRAM on 16 GiB host refused cleanly");

    // 3. Invalid inputs & overflow guards.
    expect(eval_eviction_budget(kMiB, 16ull * kGiB, kDefaultHostReserveBytes, 0ull).status ==
           EvictionBudgetStatus::InvalidChunkSize, "chunkSize == 0 rejected");
    expect(eval_eviction_budget(kMiB, 16ull * kGiB, kDefaultHostReserveBytes, 5000ull).status ==
           EvictionBudgetStatus::InvalidChunkSize, "non-page-aligned chunkSize rejected");
    expect(eval_eviction_budget(kMiB, 2ull * kGiB, 2ull * kGiB, kDefaultMaxChunkBytes).status ==
           EvictionBudgetStatus::HostRamTooSmall, "hostRam == reserve rejected");
    expect(eval_eviction_budget(kMiB, 1ull * kGiB, 2ull * kGiB, kDefaultMaxChunkBytes).status ==
           EvictionBudgetStatus::HostRamTooSmall, "hostRam < reserve rejected");
    expect(eval_eviction_budget(~0ull, ~0ull, 0ull, kEvictionPageSize).status ==
           EvictionBudgetStatus::ChunkCountOverflow, "uint64 max / 4 KiB catches chunk count overflow");

    // 4. Overflow-safe byte accumulation.
    uint64_t acc = ~0ull - 4095ull;
    expect(!eviction_add_bytes(acc, 4096ull), "eviction_add_bytes rejects uint64 wrap");
    expect_u64("accumulator unchanged on wrap", acc, ~0ull - 4095ull);
    acc = 0ull;
    expect(eviction_add_bytes(acc, 512ull * kMiB) && eviction_add_bytes(acc, 128ull * kMiB),
           "eviction_add_bytes sums normal regions");
    expect_u64("summed bytes", acc, 640ull * kMiB);

    // 5. Chunk plan iterator: non-multiple total bytes (37 MiB with 16 MiB chunks -> 16 + 16 + 5 MiB).
    EvictionChunkPlan plan {};
    expect(!plan.init(37ull * kMiB, 0ull), "plan rejects zero chunk size");
    expect(!plan.init(37ull * kMiB, 1234ull), "plan rejects unaligned chunk size");
    expect(plan.init(37ull * kMiB, kDefaultMaxChunkBytes), "plan init succeeds");
    uint64_t covered = 0ull;
    uint32_t chunks = 0u;
    EvictionChunk c {};
    while (plan.next(c)) {
        expect_u64("chunk offset contiguous", c.offset, covered);
        expect_u64("chunk index sequential", c.index, chunks);
        expect(c.length > 0ull && c.length <= kDefaultMaxChunkBytes, "chunk length bounded");
        covered += c.length;
        ++chunks;
    }
    expect_u64("chunk count for 37 MiB / 16 MiB", chunks, 3u);
    expect_u64("total covered bytes", covered, 37ull * kMiB);
    expect_u64("remaining bytes == 0", plan.remaining_bytes(), 0ull);
    expect(!plan.next(c), "iterator stops cleanly at end");

    // 6. Zero-byte chunk plan yields 0 chunks cleanly.
    expect(plan.init(0ull, kDefaultMaxChunkBytes) && !plan.next(c), "0-byte plan yields 0 chunks");
}

void test_pci_rebar_bar_pfm64_and_devctl2_restore() {
    using namespace garnet_s3;

    // Test across representative BAR apertures: 256 MiB (code 8), 8 GiB (code 13), 16 GiB (code 14), 32 GiB (code 15).
    const struct { uint32_t code; uint64_t bytes; uint64_t phys; } profiles[] = {
        { 8u,  256ull * kMiB, 0x00000000D0000000ull },
        { 13u, 8ull * kGiB,   0x0000004000000000ull },
        { 14u, 16ull * kGiB,  0x0000004000000000ull },
        { 15u, 32ull * kGiB,  0x0000008000000000ull },
    };

    for (const auto &p : profiles) {
        MockPciCfg cfg {};
        constexpr uint32_t kRebarOff = 0x200u;
        constexpr uint8_t  kPcieOff  = 0x64u;
        populate_mock_gpu(cfg, kRebarOff, p.code, p.phys, kPcieOff, 0x0005u | kPcieDevCtl2AtomicReq);

        const auto snap = capture_pci_s3_snapshot(
            true, kRebarOff, 0u, p.bytes, true, kPcieOff, true,
            [&](uint32_t off) { return cfg.rd32(off); },
            [&](uint32_t off) { return cfg.rd16(off); });
        expect(snap.valid && snap.bar0Phys == p.phys && snap.bar0Len == p.bytes && snap.restoreAtomicReq,
               "PCI S3 snapshot captured validly for profile");

        const Pfm64Window pfm = make_pfm64(p.phys, p.phys + p.bytes + (256ull * kMiB) - 1ull);
        expect(pfm.valid && pfm64_encloses(pfm, p.phys, p.bytes), "bridge PFM64 encloses BAR0");

        // Simulate firmware resetting ReBAR to 256 MiB (code 8), zeroing BAR0, and clearing DEVCTL2.ATOMIC_REQ.
        cfg.dwords[kRebarOff + 8u] = make_rebar_ctrl(0u, 2u, 8u);
        if (p.code != 8u) {
            cfg.dwords[kPciBar0Offset + 0u] = 0u;
            cfg.dwords[kPciBar0Offset + 4u] = 0u;
        }
        cfg.words[static_cast<uint32_t>(kPcieOff) + kPcieCapRegDevCtl2] = 0x0005u;
        cfg.writes.clear();

        const auto rep = restore_and_verify_pci_s3(
            snap, pfm,
            [&](uint32_t off) { return cfg.rd32(off); },
            [&](uint32_t off, uint32_t v) { cfg.wr32(off, v); },
            [&](uint32_t off) { return cfg.rd16(off); },
            [&](uint32_t off, uint16_t v) { cfg.wr16(off, v); });

        expect(rep.status == PciRestoreStatus::Ok && rep.quarantineReason == QuarantineReason::None,
               "PCI S3 restore succeeded");
        expect(rep.atomicReqRestored, "DEVCTL2.ATOMIC_REQ restored");
        expect_u64("postWakeRebarCode matches snapshot", rep.postWakeRebarCode, p.code);
        expect(rep.rebarWasReset == (p.code != 8u), "rebarWasReset matches firmware drift");
        if (p.code != 8u) {
            // Verify strict PCIe ordering: MSE cleared BEFORE writing PCI_REBAR_CTRL and BAR0..5, then MSE|BME re-enabled.
            expect(cfg.writes.size() >= 9u, "ReBAR restore issued CMD clear + ReBAR + BAR0..5 + CMD restore");
            expect(cfg.writes[0].off == kPciCmdOffset && (cfg.writes[0].val & kPciCmdMse) == 0u,
                   "first write clears PCI_COMMAND.MSE");
            expect(cfg.writes[1].off == kRebarOff + 8u, "second write restores PCI_REBAR_CTRL");
            expect(cfg.writes[8].off == kPciCmdOffset &&
                   (cfg.writes[8].val & (kPciCmdMse | kPciCmdBme)) == (kPciCmdMse | kPciCmdBme),
                   "ninth write re-enables MSE|BME after BAR0..5");
        }
    }

    // Fail-closed cases -> each must map to WakeQuarantined reason without returning Ok.
    constexpr uint32_t kRebarOff = 0x200u;
    constexpr uint8_t  kPcieOff  = 0x64u;
    constexpr uint64_t kBar0Phys = 0x0000004000000000ull;
    constexpr uint64_t kBar0Len  = 16ull * kGiB;

    MockPciCfg baseCfg {};
    populate_mock_gpu(baseCfg, kRebarOff, 14u, kBar0Phys, kPcieOff, 0x0005u | kPcieDevCtl2AtomicReq);
    const auto snap = capture_pci_s3_snapshot(
        true, kRebarOff, 0u, kBar0Len, true, kPcieOff, true,
        [&](uint32_t off) { return baseCfg.rd32(off); },
        [&](uint32_t off) { return baseCfg.rd16(off); });
    const Pfm64Window goodPfm = make_pfm64(kBar0Phys, kBar0Phys + kBar0Len - 1ull);

    // A. Locked ReBAR hardware ignores resize write -> silent BAR shrinkage rejected!
    {
        MockPciCfg cfg = baseCfg;
        cfg.dwords[kRebarOff + 8u] = make_rebar_ctrl(0u, 2u, 8u);
        cfg.lockRebarCtrl = true;
        const auto rep = restore_and_verify_pci_s3(
            snap, goodPfm,
            [&](uint32_t off) { return cfg.rd32(off); },
            [&](uint32_t off, uint32_t v) { cfg.wr32(off, v); },
            [&](uint32_t off) { return cfg.rd16(off); },
            [&](uint32_t off, uint16_t v) { cfg.wr16(off, v); });
        expect(rep.status == PciRestoreStatus::RebarRestoreFailed &&
               rep.quarantineReason == QuarantineReason::RebarRestoreFailed,
               "silent BAR shrinkage fails closed to RebarRestoreFailed");
    }

    // B. Ext Cap 0x15 missing/unreadable after wake -> RebarCapMissing.
    {
        MockPciCfg cfg = baseCfg;
        cfg.dwords[kRebarOff] = 0xFFFFFFFFu;
        const auto rep = restore_and_verify_pci_s3(
            snap, goodPfm,
            [&](uint32_t off) { return cfg.rd32(off); },
            [&](uint32_t off, uint32_t v) { cfg.wr32(off, v); },
            [&](uint32_t off) { return cfg.rd16(off); },
            [&](uint32_t off, uint16_t v) { cfg.wr16(off, v); });
        expect(rep.status == PciRestoreStatus::RebarCapMissing &&
               rep.quarantineReason == QuarantineReason::RebarCapMissing,
               "missing Ext Cap 0x15 fails closed");
    }

    // C. Firmware relocated BAR5 -> BarDwordMismatch.
    {
        MockPciCfg cfg = baseCfg;
        cfg.dwords[kPciBar0Offset + 20u] = 0xFD000000u;
        const auto rep = restore_and_verify_pci_s3(
            snap, goodPfm,
            [&](uint32_t off) { return cfg.rd32(off); },
            [&](uint32_t off, uint32_t v) { cfg.wr32(off, v); },
            [&](uint32_t off) { return cfg.rd16(off); },
            [&](uint32_t off, uint16_t v) { cfg.wr16(off, v); });
        expect(rep.status == PciRestoreStatus::BarDwordMismatch &&
               rep.quarantineReason == QuarantineReason::BarAddrMismatch,
               "relocated BAR dword fails closed");
    }

    // D. Upstream bridge PFM64 truncated to 256 MiB -> Pfm64NotEnclosing.
    {
        MockPciCfg cfg = baseCfg;
        const Pfm64Window shrunkPfm = make_pfm64(kBar0Phys, kBar0Phys + (256ull * kMiB) - 1ull);
        const auto rep = restore_and_verify_pci_s3(
            snap, shrunkPfm,
            [&](uint32_t off) { return cfg.rd32(off); },
            [&](uint32_t off, uint32_t v) { cfg.wr32(off, v); },
            [&](uint32_t off) { return cfg.rd16(off); },
            [&](uint32_t off, uint16_t v) { cfg.wr16(off, v); });
        expect(rep.status == PciRestoreStatus::Pfm64NotEnclosing &&
               rep.quarantineReason == QuarantineReason::Pfm64WindowMismatch,
               "truncated upstream PFM64 fails closed");
    }

    // E. DEVCTL2.ATOMIC_REQ write ignored -> DevCtl2Mismatch.
    {
        MockPciCfg cfg = baseCfg;
        cfg.words[static_cast<uint32_t>(kPcieOff) + kPcieCapRegDevCtl2] = 0x0005u;
        cfg.lockDevCtl2 = true;
        const auto rep = restore_and_verify_pci_s3(
            snap, goodPfm,
            [&](uint32_t off) { return cfg.rd32(off); },
            [&](uint32_t off, uint32_t v) { cfg.wr32(off, v); },
            [&](uint32_t off) { return cfg.rd16(off); },
            [&](uint32_t off, uint16_t v) { cfg.wr16(off, v); });
        expect(rep.status == PciRestoreStatus::DevCtl2Mismatch &&
               rep.quarantineReason == QuarantineReason::DevCtl2RestoreFailed,
               "stuck DEVCTL2.ATOMIC_REQ fails closed");
    }

    // F. Disabled bridge PFM64 window (base > limit) rejected.
    {
        const Pfm64Window disabled = decode_bridge_pfm64(0xFFF1u, 0x0001u, 1u, 0u);
        expect(!disabled.valid && !pfm64_encloses(disabled, kBar0Phys, kBar0Len),
               "disabled bridge PFM64 (base > limit) rejected");
    }
}

void test_ia32_pat_pa6_wc_helpers() {
    using namespace garnet_s3;

    // 1. Bit-exact extraction and modification on standard x86_64 IA32_PAT reset value.
    expect_u64("PA0 default WB", pat_pa_get(kPatResetDefaultMsr, 0u), kPatMemTypeWB);
    expect_u64("PA1 default WT", pat_pa_get(kPatResetDefaultMsr, 1u), kPatMemTypeWT);
    expect_u64("PA2 default UC-", pat_pa_get(kPatResetDefaultMsr, 2u), kPatMemTypeUCMinus);
    expect_u64("PA3 default UC", pat_pa_get(kPatResetDefaultMsr, 3u), kPatMemTypeUC);
    expect_u64("PA4 default WB", pat_pa_get(kPatResetDefaultMsr, 4u), kPatMemTypeWB);
    expect_u64("PA5 default WT", pat_pa_get(kPatResetDefaultMsr, 5u), kPatMemTypeWT);
    expect_u64("PA6 default UC-", pat_pa_get(kPatResetDefaultMsr, 6u), kPatMemTypeUCMinus);
    expect_u64("PA7 default UC", pat_pa_get(kPatResetDefaultMsr, 7u), kPatMemTypeUC);
    expect_u64("out-of-range PA8 returns 0xFF", pat_pa_get(kPatResetDefaultMsr, 8u), 0xFFu);

    expect(pat_pa6_needs_wc(kPatResetDefaultMsr), "reset IA32_PAT needs PA6=WC");
    const uint64_t updated = pat_apply_pa6_wc(kPatResetDefaultMsr);
    expect_u64("exact updated IA32_PAT value", updated, 0x0001040600070406ull);
    expect(!pat_pa6_needs_wc(updated), "updated IA32_PAT no longer needs PA6=WC");
    expect(pat_pa6_wc_preserved_others(kPatResetDefaultMsr, updated), "PA0..5 and PA7 untouched");

    // 2. Non-default PA0..5/PA7 entries (e.g. OS customized PA4=WP, PA5=WC, PA7=WB) stay bit-identical.
    const uint64_t customBefore = 0x0607010500070406ull;
    const uint64_t customAfter = pat_apply_pa6_wc(customBefore);
    expect_u64("custom PA0..5/PA7 preserved", customAfter, 0x0601010500070406ull);
    expect(pat_pa6_wc_preserved_others(customBefore, customAfter), "custom entries verified intact");
    // Corrupting PA2 or PA7 fails verification.
    expect(!pat_pa6_wc_preserved_others(customBefore, customAfter ^ 0x010000ull),
           "mutating PA2 detected");
    expect(!pat_pa6_wc_preserved_others(customBefore, customAfter ^ (1ull << 56)),
           "mutating PA7 detected");

    // 3. CPUID PAT feature gate, opt-in gate, and reserved encoding rejection.
    uint64_t planned = 0ull;
    expect(!pat_plan_core_update(false, kCpuidLeaf1EdxPatBit, kPatResetDefaultMsr, planned) &&
           planned == kPatResetDefaultMsr, "opt-in OFF plans no MSR write");
    expect(!pat_plan_core_update(true, 0u, kPatResetDefaultMsr, planned) &&
           planned == kPatResetDefaultMsr, "non-PAT CPU rejected");
    const uint64_t reservedMsr = (kPatResetDefaultMsr & ~(0xFFull << 8)) | (0x02ull << 8); // PA1=2 (reserved)
    expect(!pat_msr_valid(reservedMsr), "reserved PAT type 0x02 rejected");
    expect(!pat_msr_valid((kPatResetDefaultMsr & ~(0xFFull << 16)) | (0x03ull << 16)),
           "reserved PAT type 0x03 rejected");
    expect(!pat_msr_valid((kPatResetDefaultMsr & ~(0xFFull << 24)) | (0x08ull << 24)),
           "reserved PAT type 0x08 rejected");
    expect(!pat_plan_core_update(true, kCpuidLeaf1EdxPatBit, reservedMsr, planned),
           "corrupt/reserved MSR refuses update");
    expect(pat_plan_core_update(true, kCpuidLeaf1EdxPatBit, kPatResetDefaultMsr, planned) &&
           planned == 0x0001040600070406ull, "opt-in + PAT CPU plans exact PA6=WC");
    expect(!pat_plan_core_update(true, kCpuidLeaf1EdxPatBit, planned, planned),
           "already-WC PA6 needs no redundant WRMSR");

    // 4. All-core verification across N cores (1, 16, 64) including partial-core S3 wake drift.
    const uint32_t coreCounts[] = { 1u, 16u, 64u };
    for (uint32_t n : coreCounts) {
        std::vector<uint64_t> before(n, kPatResetDefaultMsr);
        std::vector<uint64_t> after(n, pat_apply_pa6_wc(kPatResetDefaultMsr));

        const auto okRes = pat_verify_all_cores(kCpuidLeaf1EdxPatBit, before.data(), after.data(), n);
        expect(okRes.ok && okRes.matchedCores == n && okRes.totalCores == n,
               "all N cores verified PA6=WC");

        const auto noPatRes = pat_verify_all_cores(0u, before.data(), after.data(), n);
        expect(!noPatRes.ok && noPatRes.matchedCores == 0u, "non-PAT CPU fails all-core verify");

        // Simulate one secondary core losing PA6=WC across S3 resume.
        const uint32_t driftedCore = n - 1u;
        after[driftedCore] = kPatResetDefaultMsr;
        const auto driftRes = pat_verify_all_cores(kCpuidLeaf1EdxPatBit, before.data(), after.data(), n);
        expect(!driftRes.ok &&
               driftRes.matchedCores == n - 1u &&
               driftRes.firstMismatchCore == driftedCore &&
               driftRes.firstMismatchMsr == kPatResetDefaultMsr,
               "single drifted core detected with exact index and MSR");
    }

    // Zero cores / null pointers fail closed.
    expect(!pat_verify_all_cores(kCpuidLeaf1EdxPatBit, nullptr, nullptr, 0u).ok,
           "0 cores / null arrays fail closed");
}

void test_will_not_sleep_unwind_matrix() {
    using namespace garnet_s3;

    // Every S3State x fbPoweredOff combination must map cleanly with zero stuck-suspended gaps.
    expect(decide_will_not_sleep_action(S3State::Suspended, true) == WillNotSleepAction::FullS3Resume,
           "WillNotSleep while Suspended (fb off) runs FullS3Resume");
    expect(decide_will_not_sleep_action(S3State::Suspended, false) == WillNotSleepAction::FullS3Resume,
           "WillNotSleep while Suspended (fb on) runs FullS3Resume");
    expect(decide_will_not_sleep_action(S3State::Suspending, true) == WillNotSleepAction::UnwindEarlySuspend,
           "WillNotSleep while Suspending unwinds early suspend");
    expect(decide_will_not_sleep_action(S3State::Evicted, true) == WillNotSleepAction::UnwindEarlySuspend,
           "WillNotSleep while Evicted unwinds early suspend");
    expect(decide_will_not_sleep_action(S3State::Running, true) == WillNotSleepAction::UnwindFbOnly,
           "WillNotSleep while Running with fbPoweredOff unwinds FB/DMUB/secondary");
    expect(decide_will_not_sleep_action(S3State::Running, false) == WillNotSleepAction::ResumeTransitionsOnly,
           "WillNotSleep while Running with fb on only resumes transitions");
    expect(decide_will_not_sleep_action(S3State::WakeQuarantined, true) == WillNotSleepAction::QuarantinedNoOp,
           "WillNotSleep while WakeQuarantined stays quarantined fail-closed");
    expect(decide_will_not_sleep_action(S3State::WakeQuarantined, false) == WillNotSleepAction::QuarantinedNoOp,
           "WillNotSleep while WakeQuarantined (fb on) stays quarantined fail-closed");

    // End-to-end simulation: WillSleep reaches Suspended -> WillNotSleep triggers FullS3Resume ->
    // subsequent HasPoweredOn is an idempotent no-op because state is already Running.
    S3StateMachine sm {};
    sm.configure(true);
    expect(sm.on_fb_power_off() == TransitionError::Ok &&
           sm.begin_suspend() == TransitionError::Ok &&
           sm.mark_evicted() == TransitionError::Ok &&
           sm.finish_suspend() == TransitionError::Ok &&
           sm.state == S3State::Suspended,
           "setup Suspended state before WillNotSleep");
    expect(decide_will_not_sleep_action(sm.state, sm.fbPoweredOff) == WillNotSleepAction::FullS3Resume,
           "WillNotSleep detects Suspended and selects FullS3Resume");
    expect(sm.begin_wake(/*abortedS3Detected=*/true) == TransitionError::Ok &&
           sm.mark_rebar_checked() == TransitionError::Ok &&
           sm.mark_restored() == TransitionError::Ok &&
           sm.finish_wake() == TransitionError::Ok &&
           sm.on_fb_power_on() == TransitionError::Ok &&
           sm.state == S3State::Running && !sm.fbPoweredOff,
           "FullS3Resume from WillNotSleep restores Running + fbPoweredOff=false");
    expect(decide_will_not_sleep_action(sm.state, sm.fbPoweredOff) == WillNotSleepAction::ResumeTransitionsOnly,
           "subsequent WillNotSleep/HasPoweredOn sees Running cleanly");
}

void test_suspend_barrier_underflow_and_wake_pci_hardening() {
    using namespace garnets3;

    // 1. SuspendBarrier::leave() at count==0 MUST NOT underflow or corrupt BarrierPhase.
    {
        SuspendBarrier sb {};
        sb.reset();
        sb.leave();
        expect(sb.phase() == BarrierPhase::Open && sb.in_flight() == 0u,
               "SuspendBarrier::leave() at 0 in Open does not underflow");

        expect(sb.try_enter() && sb.in_flight() == 1u, "try_enter increments in_flight");
        expect(sb.begin_drain() && sb.phase() == BarrierPhase::Draining, "begin_drain enters Draining");
        expect(!sb.try_enter(), "try_enter rejected while Draining");
        sb.leave();
        expect(sb.phase() == BarrierPhase::Draining && sb.in_flight() == 0u, "leave drains to 0");
        // Extra spurious leave in Draining MUST keep Draining (not decrement into Open!).
        sb.leave();
        expect(sb.phase() == BarrierPhase::Draining && sb.in_flight() == 0u,
               "spurious leave() in Draining preserves BarrierPhase::Draining");

        expect(sb.finish_suspend() && sb.phase() == BarrierPhase::Suspended, "finish_suspend succeeds");
        sb.leave();
        expect(sb.phase() == BarrierPhase::Suspended && sb.in_flight() == 0u,
               "spurious leave() in Suspended preserves BarrierPhase::Suspended");

        expect(sb.resume_open() && sb.phase() == BarrierPhase::Open, "resume_open restores Open");

        // Stress 100 rapid drain/abort/suspend/resume cycles.
        for (uint32_t i = 0u; i < 100u; ++i) {
            expect(sb.try_enter(), "stress enter");
            expect(sb.begin_drain(), "stress begin_drain");
            if ((i & 1u) == 0u) {
                expect(sb.abort_drain() && sb.phase() == BarrierPhase::Open, "stress abort_drain");
                sb.leave();
            } else {
                sb.leave();
                expect(sb.finish_suspend() && sb.phase() == BarrierPhase::Suspended, "stress suspend");
                expect(sb.resume_open() && sb.phase() == BarrierPhase::Open, "stress resume");
            }
        }

        // Terminal quarantine preserves Quarantined even across spurious leave().
        sb.quarantine();
        sb.leave();
        expect(sb.phase() == BarrierPhase::Quarantined && sb.in_flight() == 0u && !sb.try_enter(),
               "quarantined SuspendBarrier stays Quarantined and rejects try_enter");
    }

    // 2. garnets3::verify_wake_pci() BAR0/BAR2/BAR5, MSE/BME, ReBAR, PFM64, and DEVCTL2 invariants.
    {
        PciConfigSnapshot saved {};
        saved.valid = true;
        saved.bar[0] = 0x0000000Cu;
        saved.bar[1] = 0x00000040u; // 0x40_0000_0000 (256 GiB)
        saved.bar[2] = 0x0000000Cu;
        saved.bar[3] = 0x00000044u; // 0x44_0000_0000
        saved.bar[5] = 0xFE800000u;
        saved.bar0Addr = 0x4000000000ull;
        saved.bar0Len  = 16ull << 30; // 16 GiB ReBAR
        saved.bar2Addr = 0x4400000000ull;
        saved.bar5Addr = 0xFE800000ull;
        saved.command  = kPciCmdMemoryEnable | kPciCmdBusMasterEnable;
        saved.rebarPresent = true;
        saved.rebarCtrl    = (14u << 8); // 16 GiB
        saved.devCtl2Valid = true;
        saved.devCtl2      = kPcieDevCtl2AtomicReq;

        const Pfm64Window goodPfm { true, 0x4000000000ull, 0x47FFFFFFFFull };

        expect(verify_wake_pci(saved, saved, goodPfm, true) == WakeVerifyResult::Ok,
               "identical post-wake PCI snapshot passes verify_wake_pci");

        // Dead BAR2 or BAR5 (0xFFFFFFFF) -> DeviceDead.
        {
            auto after = saved;
            after.bar[2] = 0xFFFFFFFFu;
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::DeviceDead,
                   "BAR2=0xFFFFFFFF fails closed as DeviceDead");
        }
        {
            auto after = saved;
            after.bar[5] = 0xFFFFFFFFu;
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::DeviceDead,
                   "BAR5=0xFFFFFFFF fails closed as DeviceDead");
        }
        // Lost MSE or BME command bits -> DeviceDead.
        {
            auto after = saved;
            after.command = kPciCmdBusMasterEnable; // MSE cleared!
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::DeviceDead &&
                   wake_result_fatal(WakeVerifyResult::DeviceDead),
                   "lost PCI_COMMAND.MSE fails closed as fatal DeviceDead");
        }
        {
            auto after = saved;
            after.command = kPciCmdMemoryEnable; // BME cleared!
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::DeviceDead,
                   "lost PCI_COMMAND.BME fails closed as fatal DeviceDead");
        }
        // ReBAR shrink -> fatal RebarShrank.
        {
            auto after = saved;
            after.rebarCtrl = (8u << 8); // 256 MiB
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::RebarShrank &&
                   wake_result_fatal(WakeVerifyResult::RebarShrank),
                   "ReBAR shrink detected as fatal RebarShrank");
        }
        // BAR0 / BAR2 / BAR5 drift -> fatal mismatch.
        {
            auto after = saved;
            after.bar0Addr += 0x10000000ull;
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::Bar0Mismatch,
                   "BAR0 drift detected");
        }
        {
            auto after = saved;
            after.bar2Addr += 0x01000000ull;
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::Bar2Mismatch,
                   "BAR2 drift detected");
        }
        {
            auto after = saved;
            after.bar5Addr += 0x00100000ull;
            expect(verify_wake_pci(saved, after, goodPfm, true) == WakeVerifyResult::Bar5Mismatch,
                   "BAR5 drift detected");
        }
        // Truncated upstream PFM64 -> fatal Pfm64Mismatch.
        {
            const Pfm64Window smallPfm { true, 0x4000000000ull, 0x400FFFFFFFull };
            expect(verify_wake_pci(saved, saved, smallPfm, true) == WakeVerifyResult::Pfm64Mismatch,
                   "truncated PFM64 detected");
        }
        // Lost DEVCTL2.ATOMIC_REQ -> non-fatal warning AtomicReqLost.
        {
            auto after = saved;
            after.devCtl2 = 0u;
            const auto r = verify_wake_pci(saved, after, goodPfm, true);
            expect(r == WakeVerifyResult::AtomicReqLost && !wake_result_fatal(r),
                   "DEVCTL2.ATOMIC_REQ loss reported as non-fatal warning");
        }
    }
}

void test_will_power_on_and_running_wake_decisions() {
    using namespace garnet_s3;

    // 1. Already-resumed live GPU (e.g. post-setPowerState(1) or DarkWake -> FullWake):
    //    WillPowerOn skips transient quarantine when PSP is live and unquarantined;
    //    HasPoweredOn is a NoOp when unquarantined, or VerifySmuAndClear when transient flags remain.
    expect(decide_will_power_on_action(S3State::Running, true, false, false, false, true, true, 0x00420001u) ==
               WillPowerOnAction::KeepLive,
           "WillPowerOn keeps live Running GPU unquarantined when PSP is alive");
    expect(decide_running_wake_action(S3State::Running, true, false, true, true, 0x00420001u, false, false, false) ==
               RunningWakeAction::NoOp,
           "HasPoweredOn on already-live unquarantined GPU is NoOp");
    expect(decide_running_wake_action(S3State::Running, true, false, true, true, 0x00420001u, true, false, false) ==
               RunningWakeAction::VerifySmuAndClear,
           "HasPoweredOn on live Running GPU with transient gfxoffPowerQuarantined verifies SMU and clears");
    expect(decide_running_wake_action(S3State::Running, true, false, true, true, 0x00420001u, false, true, false) ==
               RunningWakeAction::VerifySmuAndClear,
           "HasPoweredOn on live Running GPU with wakeUnverified verifies SMU and clears");
    expect(decide_running_wake_action(S3State::Running, true, false, true, true, 0x00420001u, false, false, true) ==
               RunningWakeAction::VerifySmuAndClear,
           "HasPoweredOn on live Running GPU with sleepPending verifies SMU and clears");

    // 2. Refused-suspend power-lost wake (garnet-s3-lossy=0, Running + PSP cleared/unreadable):
    //    WillPowerOn quarantines until verified; HasPoweredOn MUST quarantine as PowerLostWhileRunning.
    expect(decide_will_power_on_action(S3State::Running, true, false, false, false, true, true, 0u) ==
               WillPowerOnAction::QuarantineUntilVerified,
           "WillPowerOn quarantines Running GPU when PSP reads 0");
    expect(decide_will_power_on_action(S3State::Running, true, false, false, false, true, true, 0xFFFFFFFFu) ==
               WillPowerOnAction::QuarantineUntilVerified,
           "WillPowerOn quarantines Running GPU when PSP reads 0xFFFFFFFF");
    expect(decide_running_wake_action(S3State::Running, true, false, true, true, 0u, true, true, false) ==
               RunningWakeAction::QuarantinePowerLost,
           "HasPoweredOn quarantines Running GPU when PSP reads 0 (power lost)");
    expect(decide_running_wake_action(S3State::Running, true, false, true, true, 0xFFFFFFFFu, false, false, false) ==
               RunningWakeAction::QuarantinePowerLost,
           "HasPoweredOn quarantines Running GPU when PSP reads 0xFFFFFFFF (power lost)");

    // 3. Terminal WakeQuarantined latch is NEVER cleared by WillPowerOn or HasPoweredOn.
    expect(decide_will_power_on_action(S3State::WakeQuarantined, true, true, false, false, true, true, 0x00420001u) ==
               WillPowerOnAction::QuarantineUntilVerified,
           "WillPowerOn never treats WakeQuarantined as KeepLive");
    expect(decide_running_wake_action(S3State::WakeQuarantined, true, false, true, true, 0x00420001u, true, true, true) ==
               RunningWakeAction::KeepQuarantined,
           "HasPoweredOn never clears terminal WakeQuarantined latch");

    // 4. Normal Suspended -> WillPowerOn -> HasPoweredOn and fail-closed boundary guards.
    expect(decide_will_power_on_action(S3State::Suspended, true, true, true, false, true, true, 0u) ==
               WillPowerOnAction::QuarantineUntilVerified,
           "WillPowerOn on Suspended GPU quarantines until resume verifies SMU");
    expect(decide_will_power_on_action(S3State::Running, true, false, true, false, true, true, 0x00420001u) ==
               WillPowerOnAction::QuarantineUntilVerified,
           "WillPowerOn with sleepPending stays fail-closed");
    expect(decide_will_power_on_action(S3State::Running, true, false, false, true, true, true, 0x00420001u) ==
               WillPowerOnAction::QuarantineUntilVerified,
           "WillPowerOn while RunPM suspended stays fail-closed");
    expect(decide_will_power_on_action(S3State::Running, true, false, false, false, true, false, 0u) ==
               WillPowerOnAction::QuarantineUntilVerified,
           "WillPowerOn without PSP sample stays fail-closed");
    expect(decide_running_wake_action(S3State::Running, true, true, true, true, 0x00420001u, true, true, false) ==
               RunningWakeAction::NoOp,
           "HasPoweredOn while RunPM suspended does not touch SMU or clear quarantine");
    expect(decide_running_wake_action(S3State::Running, true, false, true, false, 0u, true, true, false) ==
               RunningWakeAction::NoOp,
           "HasPoweredOn without PSP sample does not clear quarantine when PSP was alive");
}

void test_s3_dcc_copy_mode_and_fallback_fail_closed() {
    using namespace garnets3;

    // Inline DCC chunks MUST use SDMA7 DMA even for < 64 KiB visible chunks and never BAR0 CPU.
    expect(select_s3_vram_copy_mode(4096ull, true, true, true, /*dcc=*/true) == S3VramCopyMode::SdmaDma,
           "4 KiB visible Inline DCC chunk requires SDMA7 DMA (no BAR0 CPU)");
    expect(select_s3_vram_copy_mode(16ull << 20, true, true, true, /*dcc=*/true) == S3VramCopyMode::SdmaDma,
           "16 MiB visible Inline DCC chunk uses SDMA7 DMA");
    expect(select_s3_vram_copy_mode(4096ull, false, true, true, /*dcc=*/true) == S3VramCopyMode::SdmaDma,
           "4 KiB high Inline DCC chunk uses SDMA7 DMA");
    expect(select_s3_vram_copy_mode(4096ull, true, false, true, /*dcc=*/true) == S3VramCopyMode::Unavailable,
           "Inline DCC chunk fails closed Unavailable when SDMA is not ready");
    expect(select_s3_vram_copy_mode(100000ull, true, true, false, /*dcc=*/true) == S3VramCopyMode::Unavailable,
           "unaligned Inline DCC chunk fails closed Unavailable");
    expect(select_s3_vram_copy_mode(0ull, true, true, true, /*dcc=*/true) == S3VramCopyMode::Unavailable,
           "zero-length Inline DCC chunk fails closed Unavailable");

    // Non-DCC behavior preserved.
    expect(select_s3_vram_copy_mode(4096ull, true, true, true, /*dcc=*/false) == S3VramCopyMode::Bar0CpuFallback,
           "4 KiB non-DCC visible chunk keeps BAR0 CPU path");

    // Inline DCC chunks MUST NEVER fall back to BAR0 CPU on any SDMA error.
    expect(!s3_sdma_fallback_allowed(true, false, false, false, /*dcc=*/true),
           "Inline DCC forbids BAR0 CPU fallback on SDMA error");
    expect(s3_sdma_fallback_allowed(true, false, false, false, /*dcc=*/false),
           "non-DCC visible chunk still permits BAR0 CPU fallback on setup error");
}

} // namespace

int main() {
    test_boot_arg_and_sleep_veto();
    test_state_machine_and_direct_pci_ordering();
    test_eviction_budget_and_chunk_plan();
    test_pci_rebar_bar_pfm64_and_devctl2_restore();
    test_ia32_pat_pa6_wc_helpers();
    test_will_not_sleep_unwind_matrix();
    test_suspend_barrier_underflow_and_wake_pci_hardening();
    test_will_power_on_and_running_wake_decisions();
    test_s3_dcc_copy_mode_and_fallback_fail_closed();

    if (gFail != 0) {
        std::fprintf(stderr, "garnet_s3_pm_test: %d/%d FAILED\n", gFail, gRun);
        return 1;
    }
    std::printf("garnet_s3_pm_test: %d/%d PASS\n", gRun, gRun);
    return 0;
}
