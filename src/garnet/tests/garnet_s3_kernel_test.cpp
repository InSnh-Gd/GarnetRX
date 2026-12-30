#include "garnet_s3_driver_pure.h"
#include "garnet_s3_pm_pure.h"
#include "garnet_ioaccel_res_pure.h"
#include "dcn/dcn41_det_pure.h"
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

static unsigned gRun = 0, gFail = 0;

static void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

static void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %#llx want %#llx\n",
                    what, (unsigned long long)got, (unsigned long long)want);
    }
}

static std::string slurp(const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void test_opt_in_gates() {
    using namespace garnets3;
    expect(s3_opt_in(false, 0u) && s3_opt_in(false, 1u), "garnet-s3 absent defaults ON");
    expect(!s3_opt_in(true, 0u), "garnet-s3=0 kill-switch disables S3");
    expect(s3_opt_in(true, 1u) && s3_opt_in(true, 2u), "garnet-s3 nonzero keeps S3 ON");

    expect(!runpm_opt_in(false, 0u) && !runpm_opt_in(false, 1u), "garnet-runpm absent defaults OFF");
    expect(!runpm_opt_in(true, 0u) && !runpm_opt_in(true, 2u), "garnet-runpm non-1 stays OFF");
    expect(runpm_opt_in(true, 1u), "garnet-runpm=1 opts in");

    expect(prevent_system_sleep(false), "kIOPMPreventSystemSleep preserved when garnet-s3=0");
    expect(!prevent_system_sleep(true), "kIOPMPreventSystemSleep cleared when garnet-s3 enabled");
}

static void test_suspend_barrier() {
    using namespace garnets3;
    SuspendBarrier b {};
    expect_u("initial phase Open", (uint32_t)b.phase(), (uint32_t)BarrierPhase::Open);
    expect_u("initial in_flight 0", b.in_flight(), 0u);

    expect(b.try_enter() && b.try_enter(), "two concurrent entries succeed");
    expect_u("in_flight == 2", b.in_flight(), 2u);
    expect(b.begin_drain(), "begin_drain transitions Open -> Draining");
    expect(!b.try_enter(), "try_enter refused while Draining");
    expect(!b.finish_suspend(), "finish_suspend refused while in_flight > 0");

    b.leave();
    expect_u("in_flight == 1", b.in_flight(), 1u);
    expect(!b.finish_suspend(), "finish_suspend still refused at in_flight == 1");
    b.leave();
    expect_u("in_flight == 0", b.in_flight(), 0u);
    expect(b.finish_suspend(), "finish_suspend succeeds at in_flight == 0");
    expect_u("phase Suspended", (uint32_t)b.phase(), (uint32_t)BarrierPhase::Suspended);
    expect(!b.try_enter(), "try_enter refused while Suspended");
    expect(!b.begin_drain(), "begin_drain refused while Suspended");
    expect(b.resume_open(), "resume_open transitions Suspended -> Open");
    expect(b.try_enter(), "try_enter succeeds after resume_open");
    b.leave();

    // Abort drain path (e.g. OOM refusal)
    expect(b.begin_drain(), "begin_drain for abort test");
    expect(b.abort_drain(), "abort_drain returns to Open");
    expect(b.try_enter(), "try_enter succeeds after abort_drain");
    b.leave();

    // Quarantine is sticky and never reopens
    b.quarantine();
    expect_u("phase Quarantined", (uint32_t)b.phase(), (uint32_t)BarrierPhase::Quarantined);
    expect(!b.try_enter() && !b.begin_drain() && !b.resume_open() && !b.abort_drain(),
           "Quarantined barrier refuses every transition");

    // Multi-threaded stress test: 6 workers contend with 40 suspend/resume cycles
    b.reset();
    std::atomic<bool> stop { false };
    std::atomic<uint32_t> ready { 0 };
    std::atomic<uint64_t> enteredOk { 0 };
    std::atomic<uint64_t> refused { 0 };
    std::atomic<uint32_t> suspendedViolation { 0 };
    std::vector<std::thread> workers;
    for (int t = 0; t < 6; ++t) {
        workers.emplace_back([&]() {
            ready.fetch_add(1u, std::memory_order_release);
            while (!stop.load(std::memory_order_acquire)) {
                if (b.try_enter()) {
                    if (b.phase() == BarrierPhase::Suspended) {
                        suspendedViolation.fetch_add(1u, std::memory_order_relaxed);
                    }
                    enteredOk.fetch_add(1u, std::memory_order_release);
                    b.leave();
                } else {
                    refused.fetch_add(1u, std::memory_order_relaxed);
                    std::this_thread::yield();
                }
            }
        });
    }
    // Wait until workers are scheduled and enter the open barrier so slow runners
    // cannot exhaust all 40 cycles before thread startup.
    while (ready.load(std::memory_order_acquire) < 6u ||
           enteredOk.load(std::memory_order_acquire) == 0u) {
        std::this_thread::yield();
    }
    for (int cyc = 0; cyc < 40; ++cyc) {
        while (!b.begin_drain()) std::this_thread::yield();
        while (b.in_flight() != 0u) std::this_thread::yield();
        expect(b.finish_suspend(), "mt cycle finish_suspend");
        expect_u("mt cycle zero in_flight while suspended", b.in_flight(), 0u);
        expect(b.resume_open(), "mt cycle resume_open");
        std::this_thread::yield();
    }
    stop.store(true, std::memory_order_release);
    for (auto &w : workers) w.join();
    expect_u("zero workers inside barrier while Suspended", suspendedViolation.load(), 0u);
    expect(enteredOk.load() > 0u, "workers entered barrier during open windows");
    expect_u("final in_flight == 0 after join", b.in_flight(), 0u);
}

static void test_eviction_budget_and_chunking() {
    using namespace garnets3;
    constexpr uint64_t kGiB = 1ull << 30;
    constexpr uint64_t kMiB = 1ull << 20;

    // 16 GiB RAM -> 8 GiB max staging cap (50% cap)
    expect_u("16 GiB host cap is 8 GiB", eviction_budget_limit(16ull * kGiB), 8ull * kGiB);
    // 1 GiB RAM -> 512 MiB cap (headroom = 512 MiB)
    expect_u("1 GiB host cap is 512 MiB", eviction_budget_limit(1ull * kGiB), 512ull * kMiB);
    // <= 512 MiB RAM -> 0 cap (fail closed)
    expect_u("512 MiB host cap is 0", eviction_budget_limit(512ull * kMiB), 0ull);
    expect_u("0 host RAM cap is 0", eviction_budget_limit(0ull), 0ull);

    const EvictionBudget empty = check_eviction_budget(0ull, 0ull);
    expect(empty.ok && empty.chunkCount == 0u, "0-byte live VRAM always succeeds");

    const EvictionBudget fit = check_eviction_budget(4ull * kGiB, 16ull * kGiB);
    expect(fit.ok && fit.chunkCount == 256u, "4 GiB live VRAM on 16 GiB RAM fits in 256x 16 MiB chunks");

    const EvictionBudget oom = check_eviction_budget(10ull * kGiB, 16ull * kGiB);
    expect(!oom.ok && oom.chunkCount == 0u, "10 GiB live VRAM on 16 GiB RAM fails closed (OOM)");

    const EvictionBudget bigHost = check_eviction_budget(16ull * kGiB, 64ull * kGiB);
    expect(bigHost.ok && bigHost.chunkCount == 1024u, "16 GiB live VRAM on 64 GiB RAM fits");

    // Chunk & SDMA packet slicing
    expect_u("eviction_chunk_len full 16 MiB", eviction_chunk_len(35ull * kMiB, 0ull), 16ull * kMiB);
    expect_u("eviction_chunk_len tail 3 MiB", eviction_chunk_len(35ull * kMiB, 32ull * kMiB), 3ull * kMiB);
    expect_u("eviction_chunk_len past end 0", eviction_chunk_len(35ull * kMiB, 35ull * kMiB), 0ull);
    expect_u("sdma_subcopy_len caps at 4 MiB", sdma_subcopy_len(16ull * kMiB), 4ull * kMiB);
    expect_u("sdma_subcopy_len tail", sdma_subcopy_len(12288ull), 12288ull);
}

static void test_pci_rebar_and_pfm64_wake() {
    using namespace garnets3;
    constexpr uint64_t kGiB = 1ull << 30;

    // Type-1 bridge PFM64 window covering [0x40_0000_0000, 0x47_FFFF_FFFF] (32 GiB)
    const Pfm64Window win = decode_pfm64(0x0001u, 0xFFF1u, 0x00000040u, 0x00000047u);
    expect(win.valid, "PFM64 window valid");
    expect_u("PFM64 base", win.base, 0x0000004000000000ull);
    expect_u("PFM64 limit inclusive", win.limitInclusive, 0x00000047FFFFFFFFull);
    expect(pfm64_encloses(win, 0x0000004000000000ull, 16ull * kGiB), "16 GiB BAR0 fits inside PFM64");
    expect(!pfm64_encloses(win, 0x0000004400000000ull, 32ull * kGiB), "overflowing BAR0 rejected by PFM64");
    expect(!decode_pfm64(0x0000u, 0xFFF0u, 0u, 0u).valid, "32-bit PFM rejected as non-PFM64");

    // ReBAR control size-code patching preserves all non-[12:8] bits
    const uint32_t ctrl256M = 0x00000840u; // bar=0, num=2, size_code=8 (256 MiB)
    const uint32_t ctrl16G  = rebar_ctrl_patch_size(ctrl256M, 14u); // code 14 = 16 GiB
    expect_u("patched ReBAR code == 14", rebar_ctrl_size_code(ctrl16G), 14u);
    expect_u("non-size bits preserved", ctrl16G & ~(0x1Fu << 8), ctrl256M & ~(0x1Fu << 8));
    expect(rebar_needs_restore(ctrl16G, ctrl256M), "shrink from 16 GiB to 256 MiB detected");
    expect(!rebar_needs_restore(ctrl16G, ctrl16G), "matching ReBAR code needs no rewrite");

    PciConfigSnapshot saved {};
    saved.bar[0]        = 0x0000000Cu; // 64-bit prefetchable
    saved.bar[1]        = 0x00000040u; // 0x40_0000_0000
    saved.bar[2]        = 0x0000000Cu;
    saved.bar[3]        = 0x00000044u; // BAR2 at 0x44_0000_0000
    saved.bar[5]        = 0xFC000000u; // BAR5 32-bit MMIO
    saved.bar0Addr      = decode_bar_addr(saved.bar, 0u);
    saved.bar0Len       = 16ull * kGiB;
    saved.bar2Addr      = decode_bar_addr(saved.bar, 2u);
    saved.bar5Addr      = decode_bar_addr(saved.bar, 5u);
    saved.rebarPresent  = true;
    saved.rebarCtrl     = ctrl16G;
    saved.command       = 0x0007u;
    saved.devCtl2       = kPcieDevCtl2AtomicReq;
    saved.devCtl2Valid  = true;
    saved.valid         = true;

    PciConfigSnapshot after = saved;
    expect_u("nominal wake verifies Ok",
             (uint32_t)verify_wake_pci(saved, after, win, true), (uint32_t)WakeVerifyResult::Ok);

    // Silent ReBAR shrinkage fails closed (fatal)
    after = saved;
    after.rebarCtrl = ctrl256M;
    const WakeVerifyResult rShrink = verify_wake_pci(saved, after, win, true);
    expect_u("ReBAR shrink detected", (uint32_t)rShrink, (uint32_t)WakeVerifyResult::RebarShrank);
    expect(wake_result_fatal(rShrink), "ReBAR shrink is fatal -> quarantine");

    // BAR0 relocation mismatch fails closed
    after = saved;
    after.bar0Addr += 0x10000000ull;
    expect_u("BAR0 mismatch fatal", (uint32_t)verify_wake_pci(saved, after, win, true),
             (uint32_t)WakeVerifyResult::Bar0Mismatch);

    // Upstream PFM64 window shrank below BAR0 -> fatal
    const Pfm64Window tightWin = decode_pfm64(0x0001u, 0x0FF1u, 0x00000040u, 0x00000040u);
    expect_u("PFM64 shrinkage fatal", (uint32_t)verify_wake_pci(saved, saved, tightWin, true),
             (uint32_t)WakeVerifyResult::Pfm64Mismatch);

    // Dead device (0xFFFFFFFF) -> fatal
    after = saved;
    after.bar[0] = 0xFFFFFFFFu;
    expect_u("0xFFFFFFFF -> DeviceDead", (uint32_t)verify_wake_pci(saved, after, win, true),
             (uint32_t)WakeVerifyResult::DeviceDead);

    // DEVCTL2.ATOMIC_REQ lost -> reported but non-fatal
    after = saved;
    after.devCtl2 = 0u;
    const WakeVerifyResult rAtom = verify_wake_pci(saved, after, win, true);
    expect_u("DEVCTL2.ATOMIC_REQ lost reported", (uint32_t)rAtom, (uint32_t)WakeVerifyResult::AtomicReqLost);
    expect(!wake_result_fatal(rAtom), "DEVCTL2.ATOMIC_REQ loss is non-fatal");
}

static void test_aborted_s3_and_runpm() {
    using namespace garnets3;

    // Aborted-S3 MP0_C2PMSG_81 two-read heuristic
    expect(!need_mode1_reset_on_resume(0u, 0u), "cold wake C2PMSG_81==0 needs no Mode1Reset");
    expect(!need_mode1_reset_on_resume(0xFFFFFFFFu, 0xFFFFFFFFu), "0xFFFFFFFF needs no Mode1Reset");
    expect(!need_mode1_reset_on_resume(0x1234u, 0x1234u), "static non-ticking C2PMSG_81 needs no Mode1Reset");
    expect(need_mode1_reset_on_resume(0x1234u, 0x1235u), "ticking C2PMSG_81 triggers Mode1Reset");

    // SMU 14.0.2/14.0.3 PPTable platform_caps parser + BAMACO preference
    uint8_t ppt[40] = {};
    uint32_t caps = 0u;
    expect(!parse_pptable_platform_caps(ppt, 32u, &caps), "truncated pptable rejected");
    // Write little-endian 0x00000018 (BACO | MACO) at offset 32
    ppt[32] = 0x18u; ppt[33] = 0x00u; ppt[34] = 0x00u; ppt[35] = 0x00u;
    expect(parse_pptable_platform_caps(ppt, sizeof(ppt), &caps) && caps == 0x18u,
           "platform_caps parsed at byte offset 32");
    expect_u("BACO|MACO selects BAMACO", (uint32_t)select_runpm_mode(0x18u), (uint32_t)RunPmMode::Bamaco);
    expect_u("MACO-only without BACO fails closed to None", (uint32_t)select_runpm_mode(0x10u), (uint32_t)RunPmMode::None);
    expect_u("BACO-only selects BACO", (uint32_t)select_runpm_mode(0x08u), (uint32_t)RunPmMode::Baco);
    expect_u("no cap selects None", (uint32_t)select_runpm_mode(0x00u), (uint32_t)RunPmMode::None);

    // Companion PCI Func 1 HDA audio detection & PMCSR D3
    expect(pci_func1_is_amd_audio(0x1002u, 0x04030000u), "1002:AB40 class 0x0403 detected as AMD audio");
    expect(!pci_func1_is_amd_audio(0x8086u, 0x04030000u), "non-AMD audio ignored");
    expect(!pci_func1_is_amd_audio(0x1002u, 0x03000000u), "display controller class 0x03 ignored");
    expect(pmcsr_is_d3(0x0003u) && pmcsr_is_d3(0x800Bu), "PMCSR[1:0]==3 is D3");
    expect(!pmcsr_is_d3(0x0000u) && !pmcsr_is_d3(0x0002u), "PMCSR D0/D2 is not D3");

    // 4-way Runtime PM gate
    RunPmGateInput okIn {};
    okIn.optInEnabled          = true;
    okIn.quarantined           = false;
    okIn.mode                  = RunPmMode::Bamaco;
    okIn.activeDisplayCount    = 0u;
    okIn.liveUserBar0MmapCount = 0u;
    okIn.inFlightSubmits       = 0u;
    okIn.audioFuncPresent      = true;
    okIn.audioFuncInD3         = true;
    expect_u("4-way gate allows idle headless GPU with Func 1 in D3",
             (uint32_t)evaluate_runpm_gate(okIn), (uint32_t)RunPmGateReason::Allow);

    RunPmGateInput t = okIn; t.audioFuncPresent = false; t.audioFuncInD3 = false;
    expect_u("absent Func 1 audio allowed", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::Allow);

    t = okIn; t.optInEnabled = false;
    expect_u("opt-in OFF blocks", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::Disabled);
    t = okIn; t.quarantined = true;
    expect_u("quarantined blocks", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::Quarantined);
    t = okIn; t.mode = RunPmMode::None;
    expect_u("no BACO/MACO cap blocks", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::NoBacoCap);
    t = okIn; t.activeDisplayCount = 1u;
    expect_u("active display blocks", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::DisplayActive);
    t = okIn; t.liveUserBar0MmapCount = 1u;
    expect_u("live user BAR0 mmap blocks", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::UserBar0Mapped);
    t = okIn; t.inFlightSubmits = 1u;
    expect_u("in-flight submits block", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::SubmitsInFlight);
    t = okIn; t.audioFuncInD3 = false;
    expect_u("Func 1 HDA audio in D0 blocks", (uint32_t)evaluate_runpm_gate(t), (uint32_t)RunPmGateReason::AudioInD0);
}

static void test_pci_s5_quiesce() {
    using namespace garnets3;

    // Pure bit helpers
    expect_u("pci_s5_command_next clears BME and sets INTX_DIS",
             pci_s5_command_next(0x0007u), 0x0403u);
    expect_u("pci_s5_command_next preserves unrelated command bits",
             pci_s5_command_next(0x0146u), 0x0542u);
    expect_u("pci_s5_pmcsr_next PowerOff clears PME_En, RW1C PME_Status, sets D3hot",
             pci_s5_pmcsr_next(0x0108u, true), 0x800Bu);
    expect_u("pci_s5_pmcsr_next Restart clears PME_En, RW1C PME_Status, keeps D0",
             pci_s5_pmcsr_next(0x010Bu, false), 0x8008u);

    auto makeCfg = [](uint16_t cmd, uint16_t status, uint8_t capPtr) {
        std::vector<uint8_t> cfg(256u, 0u);
        auto w16 = [&](uint8_t off, uint16_t v) {
            cfg[off] = static_cast<uint8_t>(v & 0xFFu);
            cfg[off + 1u] = static_cast<uint8_t>(v >> 8);
        };
        w16(kPciRegCommand, cmd);
        w16(kPciRegStatus, status);
        cfg[kPciRegCapPtr] = capPtr;
        return cfg;
    };
    auto set16 = [](std::vector<uint8_t> &cfg, uint8_t off, uint16_t v) {
        cfg[off] = static_cast<uint8_t>(v & 0xFFu);
        cfg[off + 1u] = static_cast<uint8_t>(v >> 8);
    };
    auto runQuiesce = [](std::vector<uint8_t> &cfg, bool enterD3hot,
                         uint32_t *writeCount, uint32_t *delayCalls, uint32_t *lastDelayMs) {
        *writeCount = 0u;
        *delayCalls = 0u;
        *lastDelayMs = 0u;
        return pci_s5_quiesce_pure(
            [&](uint8_t off) -> uint8_t { return cfg[off]; },
            [&](uint8_t off) -> uint16_t {
                return static_cast<uint16_t>(cfg[off] | (cfg[off + 1u] << 8));
            },
            [&](uint8_t off, uint16_t val) {
                (*writeCount)++;
                cfg[off] = static_cast<uint8_t>(val & 0xFFu);
                cfg[off + 1u] = static_cast<uint8_t>(val >> 8);
            },
            [&](uint32_t ms) {
                (*delayCalls)++;
                *lastDelayMs = ms;
            },
            enterD3hot);
    };

    uint32_t writes = 0u, delays = 0u, delayMs = 0u;

    // 1. PowerOff: walk cap list 0x48 (PCIe 0x10) -> 0x64 (PM 0x01), enter D3hot + 10 ms delay
    {
        auto cfg = makeCfg(0x0007u, kPciStatusCapList, 0x48u);
        set16(cfg, 0x48u, 0x6410u); // CapID=0x10, Next=0x64
        set16(cfg, 0x64u, 0x0001u); // CapID=0x01 (PM), Next=0x00
        set16(cfg, 0x68u, 0x0108u); // PMCSR: PME_En=1, No_Soft_Reset=1, D0
        const PciS5QuiesceResult r = runQuiesce(cfg, true, &writes, &delays, &delayMs);
        expect(r.linkAlive && r.cmdUpdated && r.pmFound && r.pmUpdated && r.enteredD3,
               "S5 PowerOff quiesce updates Command and enters D3hot");
        expect_u("S5 PowerOff pmCapOff", r.pmCapOff, 0x64u);
        expect_u("S5 PowerOff Command", r.cmdAfter, 0x0403u);
        expect_u("S5 PowerOff PMCSR", r.pmcsrAfter, 0x800Bu);
        expect_u("S5 PowerOff write count", writes, 2u);
        expect_u("S5 PowerOff D3hot delay calls", delays, 1u);
        expect_u("S5 PowerOff D3hot delay ms", delayMs, 10u);
    }

    // 2. Warm restart from D3hot: clear PME_En/PME_Status, transition D3hot->D0 + 10 ms recovery delay
    {
        auto cfg = makeCfg(0x0007u, kPciStatusCapList, 0x64u);
        set16(cfg, 0x64u, 0x0001u);
        set16(cfg, 0x68u, 0x010Bu); // PME_En=1, No_Soft_Reset=1, D3hot
        const PciS5QuiesceResult r = runQuiesce(cfg, false, &writes, &delays, &delayMs);
        expect(r.linkAlive && r.cmdUpdated && r.pmFound && r.pmUpdated && !r.enteredD3,
               "Warm restart quiesce from D3hot returns to D0");
        expect_u("Warm restart PMCSR D0", r.pmcsrAfter, 0x8008u);
        expect_u("Warm restart D3hot->D0 recovery delay calls", delays, 1u);
        expect_u("Warm restart D3hot->D0 recovery delay ms", delayMs, 10u);
    }

    // 2b. Warm restart already in D0: keeps D0 with zero delay
    {
        auto cfg = makeCfg(0x0007u, kPciStatusCapList, 0x64u);
        set16(cfg, 0x64u, 0x0001u);
        set16(cfg, 0x68u, 0x0108u); // PME_En=1, No_Soft_Reset=1, D0
        const PciS5QuiesceResult r = runQuiesce(cfg, false, &writes, &delays, &delayMs);
        expect(r.linkAlive && r.cmdUpdated && r.pmFound && r.pmUpdated && !r.enteredD3,
               "Warm restart already in D0 stays D0");
        expect_u("Warm restart already-D0 PMCSR", r.pmcsrAfter, 0x8008u);
        expect_u("Warm restart already-D0 zero delay", delays, 0u);
    }

    // 3. PowerOff already in D3hot: still clears PME_En and RW1C PME_Status without redundant sleep
    {
        auto cfg = makeCfg(0x0003u, kPciStatusCapList, 0x64u);
        set16(cfg, 0x64u, 0x0001u);
        set16(cfg, 0x68u, 0x010Bu);
        const PciS5QuiesceResult r = runQuiesce(cfg, true, &writes, &delays, &delayMs);
        expect(r.pmUpdated && r.enteredD3, "Already-D3hot still clears PME_En");
        expect_u("Already-D3hot PMCSR", r.pmcsrAfter, 0x800Bu);
        expect_u("Already-D3hot skips redundant D3 delay", delays, 0u);
    }

    // 4. Dead link (0xFFFF): fail closed with zero writes
    {
        std::vector<uint8_t> cfg(256u, 0xFFu);
        const PciS5QuiesceResult r = runQuiesce(cfg, true, &writes, &delays, &delayMs);
        expect(!r.linkAlive && !r.cmdUpdated && !r.pmFound && !r.pmUpdated,
               "Dead link fails closed");
        expect_u("Dead link zero writes", writes, 0u);
        expect_u("Dead link zero delays", delays, 0u);
    }

    // 5. Missing CapList status bit: updates Command only, skips PMCSR
    {
        auto cfg = makeCfg(0x0007u, 0x0000u, 0x64u);
        set16(cfg, 0x64u, 0x0001u);
        const PciS5QuiesceResult r = runQuiesce(cfg, true, &writes, &delays, &delayMs);
        expect(r.linkAlive && r.cmdUpdated && !r.pmFound && !r.pmUpdated,
               "Missing CapList skips PM cap walk");
        expect_u("Missing CapList single Command write", writes, 1u);
    }

    // 6. Cyclic cap list (0x48 -> 0x64 -> 0x48): bounded fail-closed termination
    {
        auto cfg = makeCfg(0x0007u, kPciStatusCapList, 0x48u);
        set16(cfg, 0x48u, 0x6410u);
        set16(cfg, 0x64u, 0x4805u);
        const PciS5QuiesceResult r = runQuiesce(cfg, true, &writes, &delays, &delayMs);
        expect(r.linkAlive && r.cmdUpdated && !r.pmFound && !r.pmUpdated,
               "Cyclic cap list terminates cleanly");
        expect_u("Cyclic cap list single Command write", writes, 1u);
    }

    // 7. Malformed / 0xFF cap pointer: bounded fail-closed termination
    {
        auto cfg = makeCfg(0x0007u, kPciStatusCapList, 0xFFu);
        const PciS5QuiesceResult r = runQuiesce(cfg, true, &writes, &delays, &delayMs);
        expect(r.linkAlive && r.cmdUpdated && !r.pmFound && !r.pmUpdated,
               "0xFF cap pointer fails closed");
        expect_u("0xFF cap pointer single Command write", writes, 1u);
    }

    // 8. Non-PM 4-byte cap at 0xFC traverses cleanly to PM Cap at 0x64; PM Cap at 0xFC rejected
    {
        auto cfg = makeCfg(0x0007u, kPciStatusCapList, 0xFCu);
        set16(cfg, 0xFCu, 0x6405u); // Non-PM cap at 0xFC, Next=0x64
        set16(cfg, 0x64u, 0x0001u); // PM Cap at 0x64
        set16(cfg, 0x68u, 0x0108u);
        const PciS5QuiesceResult r = runQuiesce(cfg, true, &writes, &delays, &delayMs);
        expect(r.pmFound && r.pmUpdated && r.pmCapOff == 0x64u,
               "Non-PM cap at 0xFC traverses to PM cap at 0x64");
        expect_u("0xFC traversal PMCSR updated", r.pmcsrAfter, 0x800Bu);

        auto badPm = makeCfg(0x0007u, kPciStatusCapList, 0xFCu);
        set16(badPm, 0xFCu, 0x0001u); // PM Cap at 0xFC would place PMCSR out of bounds (0x100)
        const PciS5QuiesceResult rb = runQuiesce(badPm, true, &writes, &delays, &delayMs);
        expect(!rb.pmFound && !rb.pmUpdated, "PM cap at 0xFC rejected fail-closed");
    }

    // 9. pci_mmio_accessible_pure: requires live VendorID, Command.MSE=1, and PMCSR D0
    {
        auto checkMmio = [](const std::vector<uint8_t> &cfg) {
            return pci_mmio_accessible_pure(
                [&](uint8_t off) -> uint8_t { return cfg[off]; },
                [&](uint8_t off) -> uint16_t {
                    return static_cast<uint16_t>(cfg[off] | (cfg[off + 1u] << 8));
                });
        };

        auto cfg = makeCfg(0x0007u, kPciStatusCapList, 0x64u);
        set16(cfg, kPciRegVendorId, 0x1002u);
        set16(cfg, 0x64u, 0x0001u);
        set16(cfg, 0x68u, 0x0008u); // D0
        expect(checkMmio(cfg), "Live VendorID + MSE=1 + D0 allows MMIO");

        // D3hot still reports VendorID=0x1002 but MUST reject MMIO
        set16(cfg, 0x68u, 0x000Bu); // D3hot
        expect(!checkMmio(cfg), "D3hot with VendorID=0x1002 rejects MMIO");

        // D0 with Command.MSE=0 rejects MMIO
        set16(cfg, 0x68u, 0x0008u);
        set16(cfg, kPciRegCommand, 0x0004u); // BME=1, MSE=0
        expect(!checkMmio(cfg), "Command.MSE=0 rejects MMIO");

        // Dead VendorID (0xFFFF / 0x0000) rejects MMIO
        set16(cfg, kPciRegCommand, 0x0007u);
        set16(cfg, kPciRegVendorId, 0xFFFFu);
        expect(!checkMmio(cfg), "VendorID=0xFFFF rejects MMIO");
        set16(cfg, kPciRegVendorId, 0x0000u);
        expect(!checkMmio(cfg), "VendorID=0x0000 rejects MMIO");

        // Missing PM cap rejects MMIO fail-closed
        set16(cfg, kPciRegVendorId, 0x1002u);
        set16(cfg, kPciRegStatus, 0x0000u);
        expect(!checkMmio(cfg), "Missing PM cap rejects MMIO fail-closed");
    }
}

static void test_sdma7_eviction_policy_and_ring_seed() {
    using namespace garnets3;

    // 1. Copy-mode selection: visible VRAM >= 64 KiB uses SDMA7 DMA (fixes 109.5 s BAR0 readback),
    //    tiny < 64 KiB / unaligned / SDMA-down keeps BAR0 CPU fallback safety rail; hi VRAM requires SDMA.
    expect(select_s3_vram_copy_mode(16ull << 20, true, true, true) == S3VramCopyMode::SdmaDma,
           "16 MiB visible VRAM uses SDMA7 DMA");
    expect(select_s3_vram_copy_mode(64ull << 10, true, true, true) == S3VramCopyMode::SdmaDma,
           "64 KiB visible VRAM boundary uses SDMA7 DMA");
    expect(select_s3_vram_copy_mode(4096ull, true, true, true) == S3VramCopyMode::Bar0CpuFallback,
           "4 KiB visible VRAM uses BAR0 CPU fallback safety rail");
    expect(select_s3_vram_copy_mode((64ull << 10) - 4096ull, true, true, true) == S3VramCopyMode::Bar0CpuFallback,
           "60 KiB visible VRAM uses BAR0 CPU fallback");
    expect(select_s3_vram_copy_mode(16ull << 20, true, false, true) == S3VramCopyMode::Bar0CpuFallback,
           "SDMA down falls back to BAR0 CPU on visible VRAM");
    expect(select_s3_vram_copy_mode(100000ull, true, true, false) == S3VramCopyMode::Bar0CpuFallback,
           "unaligned visible VRAM falls back to BAR0 CPU");
    expect(select_s3_vram_copy_mode(4096ull, false, true, true) == S3VramCopyMode::SdmaDma,
           "4 KiB high VRAM (non-BAR0) still uses SDMA7 DMA");
    expect(select_s3_vram_copy_mode(16ull << 20, false, false, true) == S3VramCopyMode::Unavailable,
           "high VRAM without SDMA fails closed Unavailable");
    expect(select_s3_vram_copy_mode(100000ull, false, true, false) == S3VramCopyMode::Unavailable,
           "unaligned high VRAM fails closed Unavailable");

    // 2. Fallback safety gate: never race timed-out/unresolved SDMA DMA or hung GPU with BAR0 CPU.
    expect(s3_sdma_fallback_allowed(true, false, false, false),
           "non-timeout setup error on visible VRAM permits BAR0 fallback");
    expect(!s3_sdma_fallback_allowed(false, false, false, false),
           "non-visible VRAM forbids BAR0 fallback");
    expect(!s3_sdma_fallback_allowed(true, true, false, false),
           "SDMA timeout forbids BAR0 fallback");
    expect(!s3_sdma_fallback_allowed(true, false, true, false),
           "unresolved SDMA fence forbids BAR0 fallback");
    expect(!s3_sdma_fallback_allowed(true, false, false, true),
           "hung device forbids BAR0 fallback");

    // 3. Batched SDMA7 copy plan: 16 MiB -> 4x4 MiB single kick, 5 MiB -> 4+1 MiB, 64 KiB -> 1x64 KiB.
    {
        const auto p16 = plan_s3_sdma_batch(16ull << 20);
        expect(p16.complete && p16.count == 4u && p16.totalBytes == (16ull << 20),
               "16 MiB chunk packs into 4 batched 4 MiB SDMA ops");
        for (uint32_t i = 0u; i < 4u; ++i) {
            expect_u("16 MiB op offset", p16.ops[i].offset, static_cast<uint64_t>(i) * (4ull << 20));
            expect_u("16 MiB op bytes", p16.ops[i].bytes, static_cast<uint32_t>(4ull << 20));
        }
    }
    {
        const auto p5 = plan_s3_sdma_batch(5ull << 20);
        expect(p5.complete && p5.count == 2u && p5.totalBytes == (5ull << 20) &&
               p5.ops[0].offset == 0ull && p5.ops[0].bytes == (4ull << 20) &&
               p5.ops[1].offset == (4ull << 20) && p5.ops[1].bytes == (1ull << 20),
               "5 MiB chunk splits cleanly into 4 MiB + 1 MiB");
    }
    {
        const auto p64k = plan_s3_sdma_batch(64ull << 10);
        expect(p64k.complete && p64k.count == 1u && p64k.ops[0].bytes == (64u << 10),
               "64 KiB chunk produces 1 SDMA op");
    }
    expect(!plan_s3_sdma_batch(0ull).complete, "0-byte SDMA batch rejected");
    expect(!plan_s3_sdma_batch((16ull << 20) + 4096ull).complete, ">16 MiB SDMA batch rejected");

    // 4. Post-S3 CP/KCQ ring WB seqno re-seeding prevents WAIT_REG_MEM64(N) deadlock + instant hang latch.
    {
        const auto seed = s3_ring_resume_seed(4217ull, 99ull, 16ull, 8ull);
        expect_u("gfxWbSeq seeded to pre-S3 emitted", seed.gfxWbSeq, 4217ull);
        expect_u("gfxRetired seeded to pre-S3 emitted", seed.gfxRetired, 4217ull);
        expect_u("kcqWbSeq seeded to pre-S3 emitted", seed.kcqWbSeq, 99ull);
        expect_u("kcqRetired seeded to pre-S3 emitted", seed.kcqRetired, 99ull);
        expect_u("gfxWptr synced to post-resume cp.wptr", seed.gfxWptr, 16ull);
        expect_u("kcqWptr synced to post-resume kcq.wptr", seed.kcqWptr, 8ull);
        expect(!seed.gfxHung && !seed.kcqHung, "hang latches cleared on clean S3 resume");
    }
}

static void test_source_contracts(const std::string &root) {
    const std::string srcDir = root + "/src/garnet/src";
    const std::string drv   = slurp(srcDir + "/GarnetDriverCore.cpp") + "\n" +
                              slurp(srcDir + "/GarnetDriverPmS3.cpp") + "\n" +
                              slurp(srcDir + "/GarnetDriverStages.cpp");
    const std::string smu   = slurp(srcDir + "/amd/smu_v14_0.cpp");
    const std::string ip    = slurp(srcDir + "/amd/amdgpu_ip.h");
    const std::string init  = slurp(srcDir + "/amd/amdgpu_init.cpp");
    const std::string vram  = slurp(srcDir + "/amd/garnet_vram_alloc.cpp");
    const std::string iores = slurp(srcDir + "/amd/garnet_ioaccel_res.cpp");
    const std::string ring  = slurp(srcDir + "/amd/garnet_session_vm.cpp") + "\n" +
                              slurp(srcDir + "/amd/garnet_ring_gfx.cpp") + "\n" +
                              slurp(srcDir + "/amd/garnet_ring_compute.cpp");
    const std::string life  = slurp(srcDir + "/amd/garnet_s3_lifecycle.cpp");
    const std::string dvm   = slurp(srcDir + "/amd/garnet_display_vm.cpp");
    const std::string vcn   = slurp(srcDir + "/amd/garnet_vcn_device.cpp");
    const std::string umq   = slurp(srcDir + "/amd/mes_umq.cpp");
    const std::string dmub  = slurp(srcDir + "/dcn/dcn_dmub_handoff.cpp");
    const std::string dcn   = slurp(srcDir + "/dcn/dcn.cpp");
    const std::string pfb   = slurp(srcDir + "/GarnetPrimaryFbFams2Pm.cpp");
    const std::string pfbM  = slurp(srcDir + "/GarnetPrimaryFbModeset.cpp");
    const std::string mes   = slurp(srcDir + "/amd/mes_v12_1.cpp");
    const std::string accel = slurp(root + "/src/garnet-accel/src/garnet_accel_display_impl.inc");

    expect(ip.find("EnterBaco                  = 0x15") != std::string::npos &&
           ip.find("ExitBaco                   = 0x16") != std::string::npos &&
           ip.find("ArmD3                      = 0x17") != std::string::npos &&
           ip.find("BacoAudioD3PME             = 0x18") != std::string::npos &&
           ip.find("PrepareMp1ForUnload        = 0x2E") != std::string::npos &&
           ip.find("Mode1Reset = 0x02") != std::string::npos,
           "amdgpu_ip.h defines all verified SMU 14.0.2/14.0.3 S3/BACO/Mode1Reset opcodes");
    expect(smu.find("smu_prepare_mp1_for_unload") != std::string::npos &&
           smu.find("smu_mode1_reset") != std::string::npos &&
           smu.find("smu_read_platform_caps") != std::string::npos &&
           smu.find("smu_baco_enter") != std::string::npos &&
           smu.find("smu_baco_exit") != std::string::npos,
           "smu_v14_0.cpp implements S3/BACO/Mode1Reset/platform_caps helpers");
    expect(drv.find("PMinit();") != std::string::npos &&
           drv.find("pciDevice->joinPMtree(this);") != std::string::npos &&
           drv.find("registerPowerDriver(this,") != std::string::npos &&
           drv.find("kIOPMPreventSystemSleep") != std::string::npos &&
           drv.find("\"Garnet,S3Status\"") != std::string::npos,
           "GarnetDriver wires IOKit PM preserving kIOPMPreventSystemSleep when default OFF");
    expect(drv.find("s3_restore_and_verify_pci") != std::string::npos &&
           drv.find("need_mode1_reset_on_resume") != std::string::npos &&
           drv.find("coldReinitAfterS3(") != std::string::npos &&
           drv.find("bringup_hw_resume") != std::string::npos &&
           drv.find("n1c_s3_restore_vram") != std::string::npos &&
           drv.find("n1c_s3_restore_contexts") != std::string::npos &&
           drv.find("decide_will_not_sleep_action") != std::string::npos &&
           drv.find("dmubHandoffPrepareS3Resume") != std::string::npos &&
           drv.find("s3ResetHwIrqCache") != std::string::npos &&
           drv.find("vcn5::resume(bringup, /*hwReset=*/true)") != std::string::npos,
           "GarnetDriver::performS3Resume and WillNotSleep wire all 4 S3 blocker fixes");
    {
        using garnet_s3::PostUmqKgqVerifyAction;
        using garnet_s3::decide_post_umq_kgq_verify_action;
        expect(decide_post_umq_kgq_verify_action(false, false, 0u) == PostUmqKgqVerifyAction::SkipNotInited &&
               decide_post_umq_kgq_verify_action(false, true, 0xdeadbeefu) == PostUmqKgqVerifyAction::SkipNotInited &&
               decide_post_umq_kgq_verify_action(true, true, 0u) == PostUmqKgqVerifyAction::QuarantineHung &&
               decide_post_umq_kgq_verify_action(true, false, 0u) == PostUmqKgqVerifyAction::Ok &&
               decide_post_umq_kgq_verify_action(true, false, 0xe00002d6u) == PostUmqKgqVerifyAction::QuarantineProbeFailed,
               "decide_post_umq_kgq_verify_action handles skip, hung, ok, and EOP failure");
        const size_t posVerify = drv.find("n1c_s3_verify_kgq_after_umq()");
        const size_t posQuar = drv.find("quarantined-post-umq-kgq", posVerify);
        const size_t posOpen = drv.find("n1c_pm_resume_open()", posVerify);
        expect(posVerify != std::string::npos &&
               posQuar != std::string::npos &&
               posOpen != std::string::npos &&
               posQuar < posOpen &&
               drv.find("return kgqKr;", posQuar) < posOpen,
               "GarnetDriverPmS3 quarantines and returns before opening submission barrier on post-UMQ KGQ EOP failure");
    }
    expect(init.find("bringup_hw_suspend(") != std::string::npos &&
           init.find("bringup_hw_resume(") != std::string::npos &&
           init.find("smu_prepare_mp1_for_unload") != std::string::npos &&
           init.find("kSDMAWBPageBytes") != std::string::npos &&
           init.find("resource_1_vram") != std::string::npos,
           "amdgpu_init.cpp provides non-destructive hw_suspend/hw_resume and zeroes SDMA/MES VRAM");
    expect(vram.find("n1c_live_user_bar0_mmap_count()") != std::string::npos &&
           vram.find("n1c_s3_evict_vram(") != std::string::npos &&
           vram.find("n1c_s3_restore_vram(") != std::string::npos &&
           vram.find("s3_sdma_transfer_chunk(") != std::string::npos &&
           vram.find("n1c_sdma_copy_batch_locked(") != std::string::npos &&
           vram.find("select_s3_vram_copy_mode(") != std::string::npos &&
           vram.find("s3_sdma_fallback_allowed(") != std::string::npos &&
           vram.find("ioaccel_res::s3_collect_vram_ranges(pushSharedCb, &pushRange") != std::string::npos &&
           vram.find("ioaccel_res_describe_allocations(") != std::string::npos,
           "garnet_vram_alloc.cpp evicts/restores VRAM via SDMA7 with selective purgeable discard and allocation accounting");
    expect(iores.find("IOReturn ioaccel_res_set_purgeable(") != std::string::npos &&
           iores.find("transition_purgeable_state(") != std::string::npos &&
           iores.find("classify_shared_bo_for_s3(") != std::string::npos &&
           iores.find("void collect_shared_allocations(") != std::string::npos &&
           iores.find("s_set_resources_purgeable") == std::string::npos,
           "garnet_ioaccel_res.cpp implements singular UMQ-safe setPurgeable, selective S3 discard, and shared accounting without plural stub");
    expect(ring.find("n1c_pm_begin_suspend(") != std::string::npos &&
           ring.find("wait_gfx_seq(") != std::string::npos &&
           ring.find("n1c_s3_restore_contexts(") != std::string::npos &&
           ring.find("s3_ring_resume_seed(") != std::string::npos &&
           ring.find("kcq_s3_reset_state_locked()") != std::string::npos &&
           ring.find("display_vm_s3_resume(ctx)") != std::string::npos &&
           ring.find("gHdpInvTracker.reset()") != std::string::npos,
           "M3 decomposed engine re-seeds CP/KCQ WB seqnos, hang trackers, HDP tracker, and DisplayVM on S3 resume");
    expect(dvm.find("display_vm_s3_resume(") != std::string::npos &&
           vcn.find("load_firmware(ctx, index)") != std::string::npos &&
           umq.find("garnet_umq_sync_mqd_ptrs(") != std::string::npos,
           "DisplayVM, VCN5, and MES UMQ rebuild post-D3cold state cleanly");
    expect(dmub.find("dmubHandoffPrepareS3Resume()") != std::string::npos &&
           dmub.find("dcn41_dmub_prepare_cold_reset(") != std::string::npos &&
           dcn.find("s3ResetHwIrqCache(") != std::string::npos &&
           pfb.find("coldWakePrimaryLocked(") != std::string::npos &&
           pfb.find("finishColdWakeUnlocked(") != std::string::npos &&
           pfb.find("decide_primary_s3_wake_action(") != std::string::npos,
           "DCN display resume resets IRQ cache, unlocks DMUB handoff, and runs cold-bringup on cold DCN");
    {
        const auto dpmsPos = pfb.find("AMDGarnetPrimaryFramebuffer::applyDpmsLocked(");
        const auto dpmsEnd = (dpmsPos != std::string::npos)
            ? pfb.find("\n}\n", dpmsPos + 1u)
            : std::string::npos;
        const std::string dpmsBody = (dpmsPos != std::string::npos)
            ? pfb.substr(dpmsPos, dpmsEnd == std::string::npos ? std::string::npos : (dpmsEnd - dpmsPos))
            : std::string();
        const std::string pfbCore = slurp(root + "/src/garnet/src/GarnetPrimaryFbCore.cpp");
        expect(!dpmsBody.empty() &&
               dpmsBody.find("rdna4disp_refresh_pipes(") == std::string::npos &&
               pfb.find("void AMDGarnetPrimaryFramebuffer::finishColdWakeUnlocked(") != std::string::npos &&
               pfbCore.find("finishColdWakeUnlocked(") != std::string::npos,
               "applyDpmsLocked defers cold-wake pipe refresh outside fFbLock to finishColdWakeUnlocked");
    }
    expect(life.find("s3_inspect_companion_audio") != std::string::npos &&
           life.find("\"Garnet,RunPmStatus\"") != std::string::npos &&
           life.find("evaluate_runpm_gate") != std::string::npos &&
           life.find("vcn5::resume(*ctl.bringup, /*hwReset=*/true)") != std::string::npos,
           "garnet_s3_lifecycle.cpp implements companion Func 1 check, RunPM telemetry, and BACO VCN fw reload");
    expect(accel.find("PE_parse_boot_argn(\"garnet-s3\"") != std::string::npos &&
           accel.find("kIOPMPreventSystemSleep") != std::string::npos,
           "garnet_accel_display_impl.inc gates sleep veto strictly on garnet-s3=1");

    // Live-silicon S3 regression guards:
    // 1) WillSleep with garnet-s3=1 must NOT call performS3Suspend() before IOGraphicsFamily;
    //    suspend runs in setPowerState(0) after framebuffer child power-down.
    {
        const std::string pmS3 = slurp(srcDir + "/GarnetDriverPmS3.cpp");
        const auto optInPos = pmS3.find("if (messageType == kIOMessageCanSystemSleep)");
        const auto willSleepPos = (optInPos != std::string::npos)
            ? pmS3.find("if (messageType == kIOMessageSystemWillSleep)", optInPos)
            : std::string::npos;
        const auto willNotSleepPos = (willSleepPos != std::string::npos)
            ? pmS3.find("if (messageType == kIOMessageSystemWillNotSleep)", willSleepPos)
            : std::string::npos;
        const std::string willSleepBody = (willSleepPos != std::string::npos && willNotSleepPos != std::string::npos)
            ? pmS3.substr(willSleepPos, willNotSleepPos - willSleepPos)
            : std::string();
        const auto setPsPos = pmS3.find("IOReturn GarnetDriver::setPowerState(");
        const auto setPsEnd = (setPsPos != std::string::npos)
            ? pmS3.find("\n}\n", setPsPos + 1u)
            : std::string::npos;
        const std::string setPsBody = (setPsPos != std::string::npos && setPsEnd != std::string::npos)
            ? pmS3.substr(setPsPos, setPsEnd - setPsPos)
            : std::string();
        expect(!willSleepBody.empty() &&
               willSleepBody.find("performS3Suspend()") == std::string::npos &&
               !setPsBody.empty() &&
               setPsBody.find("performS3Suspend()") != std::string::npos &&
               setPsBody.find("on_fb_power_off()") != std::string::npos,
               "garnet-s3=1 defers GPU suspend from WillSleep to setPowerState(0) after IOGraphicsFamily");
    }
    // 2) Cold-DCN wake clears DPMS AUX blank gate, wakes DP sink to D0 before AUX probe,
    //    and defers DET_SIZE_CURRENT latch check for cold power-gated pipe.
    expect(pfbM.find("rdna4dpms::dpmsWakePrepare(probeHw, tmpOut, &padHw)") != std::string::npos &&
           pfbM.find("rdna4det::program_multi_pipe_det(detHw, crb, 50000u, &detDiag, (1u << cand.otg))") != std::string::npos &&
           pfb.find("ddc_aux_set_dpms_blanked(static_cast<uint8_t>(fAuxInst), false)") != std::string::npos,
           "cold-DCN S3 wake clears AUX blank gate, wakes DP sink D0, and defers cold-pipe DET current check");
    // 3) Post-S3 MES/CP hygiene: SCHQ unmap sets unmap_legacy_queue, resume zeroes MES/IH/KCQ
    //    sysmem buffers, and bringup_hw_resume verifies KGQ EOP+IB pre-CG and post-CG.
    expect(mes.find("pkt.flags           = kRemoveQueueFlag_unmap_legacy_queue;") != std::string::npos &&
           init.find("mp.sch_ctx_mem.cpu") != std::string::npos &&
           init.find("ctx.ih.ring_mem.cpu") != std::string::npos &&
           init.find("ctx.cp.fence_counter = 0u;") != std::string::npos &&
           init.find("hw_resume: pre-CG KGQ") != std::string::npos &&
           init.find("hw_resume: post-CG KGQ") != std::string::npos,
           "MES SCHQ unmap, resume SysMem buffer zeroing, and pre/post-CG KGQ EOP+IB self-checks wired");
    // 4) Post-D3cold live-silicon S3 regression guards:
    //    - finishColdWakeUnlocked uses async pipe refresh (no sync requestProbe AB-BA deadlock).
    //    - ScopedPmAccess sleeps on n1c_pm_wait_for_open across S3 instead of returning ENXIO.
    //    - performS3Resume brings up primary & secondary DCN BEFORE n1c_timeline_s3_resume / n1c_pm_resume_open.
    //    - coldWakePrimaryLocked raises DCFCLK via DALSMC and restores DCHUBBUB S3 snapshot before cold-bringup.
    //    - Primary & secondary framebuffers pair kIOFBNotifyWillSleep(info=1) on >0->0 with
    //      kIOFBNotifyDidWake(info=1) on 0->=1 via plan_fb_power_events() gated only on !stopping
    //      (re-enables IOGraphicsAccelerator2::fEnabled without duplicating systemWork's WillSleep(NULL)).
    {
        const std::string pmS3   = slurp(srcDir + "/GarnetDriverPmS3.cpp");
        const std::string subInt = slurp(srcDir + "/amd/garnet_submit_internal.hpp");
        const std::string pfbCore = slurp(srcDir + "/GarnetPrimaryFbCore.cpp");
        const std::string dal    = slurp(srcDir + "/amd/smu_dal.cpp");
        const std::string secPl  = slurp(srcDir + "/dcn/dcn_secondary_plane.cpp");
        const std::string ndisp  = slurp(srcDir + "/amd/native_disp.cpp");
        const auto resumePos = pmS3.find("IOReturn GarnetDriver::performS3Resume()");
        const std::string resumeBody = (resumePos != std::string::npos) ? pmS3.substr(resumePos) : std::string();
        const auto pfbWakePos  = resumeBody.find("garnet_primary_fb_notify_wake(this);");
        const auto secWakePos  = resumeBody.find("autoSecondaryResumeFromS3(this);");
        const auto umqResPos   = resumeBody.find("amdgpu::n1c_timeline_s3_resume();");
        const auto openResPos  = resumeBody.find("amdgpu::n1c_pm_resume_open();");
        const auto secPowPos   = secPl.find("bool setSecondaryPlanePower(");
        const std::string secPowBody = (secPowPos != std::string::npos) ? secPl.substr(secPowPos) : std::string();
        const auto secDpmsRetPos = secPowBody.find("rdna4disp_on_secondary_dpms_off(");
        const auto secBlankPos   = secPowBody.find("set_secondary_plane_blank(");
        expect(pfb.find("rdna4disp_refresh_pipes_async();") != std::string::npos &&
               subInt.find("n1c_pm_wait_for_open()") != std::string::npos &&
               ring.find("n1c_pm_wake_waiters()") != std::string::npos &&
               pfb.find("snapshot_dchubbub_for_s3(") != std::string::npos &&
               pfb.find("restore_dchubbub_after_s3(") != std::string::npos &&
               pfb.find("smu_dal_set_dcfclk_floor(") != std::string::npos &&
               dal.find("param_hardmin(kClkDcfclk, reqMhz)") != std::string::npos &&
               pfbCore.find("rdna4fbprimary::plan_fb_power_events(prev, next)") != std::string::npos &&
               pfbCore.find("fbParentHandleEvent(this, kIOFBNotifyWillSleep, reinterpret_cast<void *>(1))") != std::string::npos &&
               pfbCore.find("fbParentHandleEvent(this, kIOFBNotifyDidWake, reinterpret_cast<void *>(1))") != std::string::npos &&
               ndisp.find("void rdna4disp_on_secondary_dpms_off(") != std::string::npos &&
               secDpmsRetPos != std::string::npos &&
               secBlankPos != std::string::npos &&
               secDpmsRetPos < secBlankPos &&
               pfbWakePos != std::string::npos &&
               secWakePos != std::string::npos &&
               umqResPos != std::string::npos &&
               openResPos != std::string::npos &&
               pfbWakePos < umqResPos &&
               secWakePos < umqResPos &&
               umqResPos < openResPos,
               "S3 wake avoids sync requestProbe deadlock, waits in ScopedPmAccess, restores DCHUBBUB+DALSMC DCFCLK, retires secondary flips before DPMS blank, pairs WillSleep(1)/DidWake(1) via plan_fb_power_events, and lights DCN before UMQ/open");
    }
}

static void test_dchubbub_s3_snapshot_and_restore() {
    using namespace rdna4det;
    struct FakeDchubbub {
        uint32_t regs[0x2000] {};
        uint32_t wmChangeWrites = 0u;
        uint32_t wmUrgAWrites = 0u;
        uint32_t satWrites = 0u;
        uint32_t holeWrites = 0u;
        uint32_t holeOff = 0u;
    } fake {};

    fake.regs[kSeg2CompbufRsvSpace] = 0x00000100u;
    fake.regs[kSeg2ArbSatLevel]     = 0x0000ea60u;
    fake.regs[kSeg2DramStateCntl]   = 0x20001032u; // live VBIOS bit 1 (SELF_REFRESH_FORCE_ENABLE) + dynamic 0x30
    for (uint32_t i = 0u; i < DchubbubS3Snapshot::kWmRegCount; ++i) {
        fake.regs[kSeg2WmUrgA + i] = 0x00010000u + i;
    }
    fake.regs[kSeg2WmChangeCntl]    = 0x00000123u; // includes transient request|done bits 0x120
    fake.regs[kSeg2GlobalTimerCntl] = 0x00000001u; // timer enable bit 0x1000 initially clear
    fake.regs[kSeg2CtrlStatus]      = 0x00000208u; // includes W1C ROB overflow bit 0x8
    fake.regs[kSeg2TimeoutDetect2]  = 0x00004000u;

    Hw hw {};
    hw.cookie = &fake;
    hw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t {
        auto *f = static_cast<FakeDchubbub *>(c);
        return (off < 0x2000u) ? f->regs[off] : UINT32_MAX;
    };
    hw.wrSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool {
        auto *f = static_cast<FakeDchubbub *>(c);
        if (off >= 0x2000u) return false;
        if (off == kSeg2WmChangeCntl) ++f->wmChangeWrites;
        if (off == kSeg2WmUrgA) ++f->wmUrgAWrites;
        if (off == kSeg2ArbSatLevel) ++f->satWrites;
        if (f->holeOff != 0u && off == f->holeOff) ++f->holeWrites;
        f->regs[off] = val;
        return true;
    };
    hw.delayUs = [](void *, uint32_t) {};

    DchubbubS3Snapshot snap {};
    expect(snapshot_dchubbub_for_s3(hw, &snap) && snap.valid && snap.hasArbSatLevel && snap.hasDramStateCntl,
           "DCHUBBUB S3 snapshot captures valid registers including optional SAT_LEVEL and DRAM_STATE_CNTL");
    expect_u("snapshot strips dynamic P-state force bits [5:4] while keeping SELF_REFRESH_FORCE_ENABLE",
             snap.dramStateCntl, 0x20001002u);
    expect_u("snapshot masks WM transient bits", snap.wmChangeCntl, 0x00000003u);
    expect_u("snapshot forces global timer enable bit", snap.globalTimerCntl, 0x00001001u);
    expect_u("snapshot masks W1C ROB overflow bit", snap.ctrlStatus, 0x00000200u);

    // Simulate D3cold hardware POR reset zeroing DCHUBBUB registers while pinUclkForModesetLocked
    // has already set live P-state force bits [5:4] on POR 0x20001000 -> 0x20001030.
    std::memset(fake.regs, 0, sizeof(fake.regs));
    fake.regs[kSeg2DramStateCntl] = 0x20001030u;
    fake.wmChangeWrites = 0u;
    fake.wmUrgAWrites = 0u;
    fake.satWrites = 0u;
    expect(restore_dchubbub_after_s3(hw, snap), "DCHUBBUB S3 restore succeeds");
    expect_u("restored COMPBUF_RESERVED_SPACE", fake.regs[kSeg2CompbufRsvSpace], 0x00000100u);
    expect_u("restored ARB_SAT_LEVEL", fake.regs[kSeg2ArbSatLevel], 0x0000ea60u);
    expect_u("restored DRAM_STATE_CNTL preserves live 0x30 while restoring VBIOS bit 1",
             fake.regs[kSeg2DramStateCntl], 0x20001032u);
    expect_u("restored GLOBAL_TIMER_CNTL", fake.regs[kSeg2GlobalTimerCntl], 0x00001001u);
    expect_u("restored CTRL_STATUS without W1C bit", fake.regs[kSeg2CtrlStatus], 0x00000200u);
    expect_u("restored TIMEOUT_DETECTION_CTRL2", fake.regs[kSeg2TimeoutDetect2], 0x00004000u);
    bool allWmOk = true;
    for (uint32_t i = 0u; i < DchubbubS3Snapshot::kWmRegCount; ++i) {
        if (fake.regs[kSeg2WmUrgA + i] != 0x00010000u + i) allWmOk = false;
    }
    expect(allWmOk, "restored all 38 Bank A/B watermark registers");
    expect_u("restore writes WM_CHANGE_CNTL cleanly once", fake.wmChangeWrites, 1u);
    expect_u("restore writes WM_URG_A and triggers propagate rewrite", fake.wmUrgAWrites, 2u);
    expect_u("restore writes ARB_SAT_LEVEL when present", fake.satWrites, 1u);

    // DCN 4.01 Navi 44 live silicon case: ARB_SAT_LEVEL (0x04fa) reads UINT32_MAX, optional
    // WM register hole reads UINT32_MAX, and COMPBUF_RESERVED_SPACE was 0. Snapshot must still
    // succeed, preserve valid WMs + default 256 COMPBUF_RSV, and never write UINT32_MAX holes.
    std::memset(fake.regs, 0, sizeof(fake.regs));
    fake.holeOff = kSeg2WmUrgA + 17u;
    fake.regs[kSeg2CompbufRsvSpace] = 0x00000000u;
    fake.regs[kSeg2ArbSatLevel]     = UINT32_MAX;
    for (uint32_t i = 0u; i < DchubbubS3Snapshot::kWmRegCount; ++i) {
        fake.regs[kSeg2WmUrgA + i] = (i == 17u) ? UINT32_MAX : (0x00020000u + i);
    }
    fake.regs[kSeg2WmChangeCntl]    = 0x00000010u;
    fake.regs[kSeg2GlobalTimerCntl] = 0x00001002u;
    fake.regs[kSeg2CtrlStatus]      = 0x00000000u;
    fake.regs[kSeg2TimeoutDetect2]  = 0x0fffffffu;

    DchubbubS3Snapshot naviSnap {};
    expect(snapshot_dchubbub_for_s3(hw, &naviSnap) && naviSnap.valid && !naviSnap.hasArbSatLevel,
           "Navi 44 snapshot succeeds when ARB_SAT_LEVEL and optional WM hole read UINT32_MAX");
    expect_u("zero COMPBUF_RESERVED_SPACE promotes to DCN 4.01 256 reservation",
             naviSnap.compbufRsvSpace, kCompbufRsvSpaceDcn401);
    expect((naviSnap.wmValidMask & (1ull << 17u)) == 0ull && (naviSnap.wmValidMask & 1ull) != 0ull,
           "wmValidMask skips unreadable WM hole while keeping WM_URG_A");

    std::memset(fake.regs, 0, sizeof(fake.regs));
    fake.regs[kSeg2ArbSatLevel] = UINT32_MAX;
    fake.regs[fake.holeOff]     = UINT32_MAX;
    fake.satWrites = 0u;
    fake.holeWrites = 0u;
    expect(restore_dchubbub_after_s3(hw, naviSnap), "Navi 44 DCHUBBUB restore succeeds");
    expect_u("Navi 44 restore skips ARB_SAT_LEVEL write", fake.satWrites, 0u);
    expect_u("Navi 44 restore skips WM hole write", fake.holeWrites, 0u);
    expect_u("Navi 44 restore programs COMPBUF_RESERVED_SPACE=256",
             fake.regs[kSeg2CompbufRsvSpace], kCompbufRsvSpaceDcn401);
    expect_u("Navi 44 restore preserves readable WM register", fake.regs[kSeg2WmUrgA + 18u], 0x00020012u);

    // Fallback when snapshot is invalid still enables GLOBAL_TIMER_ENABLE, COMPBUF_RESERVED_SPACE,
    // and ALLOW_SELF_REFRESH_FORCE_ENABLE (stutter force-off) on POR DRAM_STATE_CNTL.
    DchubbubS3Snapshot emptySnap {};
    fake.regs[kSeg2GlobalTimerCntl] = 0x00000004u;
    fake.regs[kSeg2CompbufRsvSpace] = 0x00000000u;
    fake.regs[kSeg2DramStateCntl]   = 0x20001030u;
    expect(restore_dchubbub_after_s3(hw, emptySnap), "invalid snapshot fallback succeeds");
    expect_u("fallback enables GLOBAL_TIMER_ENABLE", fake.regs[kSeg2GlobalTimerCntl], 0x00001004u);
    expect_u("fallback initializes zero COMPBUF_RESERVED_SPACE",
             fake.regs[kSeg2CompbufRsvSpace], kCompbufRsvSpaceDcn401);
    expect_u("fallback enforces SELF_REFRESH_FORCE_ENABLE on POR DRAM_STATE_CNTL",
             fake.regs[kSeg2DramStateCntl], 0x20001032u);
}

static void test_selective_s3_purgeable_eviction() {
    using namespace garnet_ioaccel;

    // 1. Live UMQ-mapped BO refuses discard for Volatile and Empty (fail closed).
    const PurgeableState liveNonVol { static_cast<uint8_t>(kPurgeNonVolatile), false };
    const PurgeTransitionResult mappedEmpty = transition_purgeable_state(
        liveNonVol, kPurgeEmpty, /*umqMapped=*/true, /*scanoutPinned=*/false, true);
    expect(!mappedEmpty.ok && mappedEmpty.action == PurgeAction::kRefuseMapped &&
           !mappedEmpty.newPurged,
           "active UMQ-mapped BO refuses live Empty discard");
    expect(!can_discard_purgeable_live(PurgeableState{ static_cast<uint8_t>(kPurgeVolatile), false },
                                       /*umqMapped=*/true, /*scanoutPinned=*/false, true),
           "active UMQ-mapped Volatile BO refuses live discard");

    // 2. Unmapped, unpinned Empty BO discards immediately.
    const PurgeTransitionResult unmappedEmpty = transition_purgeable_state(
        liveNonVol, kPurgeEmpty, /*umqMapped=*/false, /*scanoutPinned=*/false, true);
    expect(unmappedEmpty.ok && unmappedEmpty.action == PurgeAction::kDiscardNow &&
           unmappedEmpty.newState == kPurgeEmpty && unmappedEmpty.newPurged,
           "unmapped unpinned Empty BO discards immediately");

    // 3. Quiesced S3 discards Volatile BOs without queueing SDMA copy ranges while preserving
    //    NonVolatile live & orphaned gLiveSharedBos ranges with DCC deduplication.
    struct S3MockBo {
        uint64_t       mc           { 0ull };
        uint64_t       size         { 0ull };
        bool           hi           { false };
        bool           dcc          { false };
        uint8_t        dccMaxBlock  { kDccMaxBlock256B };
        bool           scanoutPin   { false };
        PurgeableState purge        {};
        S3MockBo      *live_prev    { nullptr };
        S3MockBo      *live_next    { nullptr };
        bool           live_linked  { false };
    };
    LiveSharedBoList<S3MockBo> live {};
    S3MockBo nonVol   { 0x80000000ull, 0x100000ull, false, true,  kDccMaxBlock128B, false, { static_cast<uint8_t>(kPurgeNonVolatile), false } };
    S3MockBo orphan   { 0x90000000ull, 0x200000ull, true,  true,  kDccMaxBlock64B,  false, { static_cast<uint8_t>(kPurgeNonVolatile), false } };
    S3MockBo orphanDu { 0x90000000ull, 0x100000ull, true,  false, kDccMaxBlock256B, false, { static_cast<uint8_t>(kPurgeNonVolatile), false } };
    S3MockBo volBo    { 0xA0000000ull, 0x400000ull, false, true,  kDccMaxBlock256B, false, { static_cast<uint8_t>(kPurgeVolatile),    false } };
    live.link(&nonVol);
    live.link(&orphan);
    live.link(&orphanDu);
    live.link(&volBo);

    S3VramRangeSnap queued[8] {};
    uint32_t queuedCount = 0u;
    uint32_t purgedCount = 0u;
    for (S3MockBo *b = live.head; b; b = b->live_next) {
        const S3SharedBoSelectResult sel = classify_shared_bo_for_s3(
            b->purge, b->scanoutPin, /*s3Quiesced=*/true, b->size, b->size);
        if (sel.pushRange) {
            expect(s3_vram_range_merge_or_append(
                       queued, 8u, &queuedCount, b->mc, b->size, b->hi, b->dcc, b->dccMaxBlock),
                   "S3 non-purgeable range appended");
        } else if (sel.markPurged) {
            b->purge.purged = true;
            ++purgedCount;
        }
    }
    expect_u("quiesced S3 discards 1 Volatile BO", purgedCount, 1u);
    expect(volBo.purge.purged && !nonVol.purge.purged && !orphan.purge.purged,
           "quiesced S3 marks only Volatile BO purged");
    expect_u("quiesced S3 queues 2 deduplicated NonVolatile ranges", queuedCount, 2u);
    bool foundNonVol = false, foundOrphan = false, foundVol = false;
    for (uint32_t i = 0u; i < queuedCount; ++i) {
        if (queued[i].mc == 0x80000000ull) {
            foundNonVol = (queued[i].size == 0x100000ull && queued[i].dcc &&
                           queued[i].dccMaxBlock == kDccMaxBlock128B);
        } else if (queued[i].mc == 0x90000000ull) {
            foundOrphan = (queued[i].size == 0x200000ull && queued[i].hi && queued[i].dcc &&
                           queued[i].dccMaxBlock == kDccMaxBlock64B);
        } else if (queued[i].mc == 0xA0000000ull) {
            foundVol = true;
        }
    }
    expect(foundNonVol && foundOrphan && !foundVol,
           "quiesced S3 preserves NonVolatile + orphaned DCC ranges and skips Volatile BO");

    // 4. Returning NonVolatile after S3 discard honestly reports kPurgeEmpty.
    const PurgeTransitionResult postS3 = transition_purgeable_state(
        volBo.purge, kPurgeNonVolatile, /*umqMapped=*/true, /*scanoutPinned=*/false, true);
    expect(postS3.ok && postS3.oldState == kPurgeEmpty &&
           postS3.newState == kPurgeNonVolatile && !postS3.newPurged,
           "returning NonVolatile after S3 discard honestly reports kPurgeEmpty");
}

int main(int argc, char **argv) {
    test_opt_in_gates();
    test_suspend_barrier();
    test_eviction_budget_and_chunking();
    test_pci_rebar_and_pfm64_wake();
    test_aborted_s3_and_runpm();
    test_pci_s5_quiesce();
    test_sdma7_eviction_policy_and_ring_seed();
    test_dchubbub_s3_snapshot_and_restore();
    test_selective_s3_purgeable_eviction();
    if (argc > 1) test_source_contracts(argv[1]);
    std::printf("garnet_s3_kernel_test: %u checks, %u failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
