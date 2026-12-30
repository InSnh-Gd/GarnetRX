// SPDX-License-Identifier: MIT
// Copyright 2026 Garnet Contributors
//
// Behavioral host tests for PCIe Resizable BAR (Cap 0x15) discovery, BAR0
// aperture planning and fallback, visible/high VRAM pool sizing, and
// bidirectional direct CPU BAR0 <-> GPU high-VRAM verification.

#include <cstdint>
#include <cstdio>
#include <unordered_map>

#include "amd/rebar_bartest_pure.h"
#include "amd/rebar_pure.h"

namespace {

using namespace rdna4rebar;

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

void test_census_and_plan_bar0(Suite &s) {
    // Fake PCIe extended config space containing ReBAR Cap 0x15 at 0x200
    std::unordered_map<uint32_t, uint32_t> cfg;
    cfg[0x000u] = 0x75901002u;
    cfg[0x100u] = (0x200u << 20) | 0x0001u;  // AER -> next 0x200
    cfg[0x200u] = (0x000u << 20) | kExtCapRebar;
    cfg[0x204u] = (0x7FFu << 4);            // supports 1 MiB .. 16 GiB
    cfg[0x208u] = (14u << 8) | (1u << 5) | 0u;  // BAR0, count=1, size code 14 (16 GiB)

    const Census c = census_read([&](uint32_t off) {
        auto it = cfg.find(off);
        return it == cfg.end() ? 0u : it->second;
    });
    s.check(c.extReadable && c.found && c.capOff == 0x200u && c.n == 1u, "census finds ReBAR cap at 0x200");
    const int idx0 = census_entry(c, 0u);
    s.check(idx0 == 0 && entry_bytes(c.e[idx0].ctrlReg) == (16ull * kGiB), "BAR0 ReBAR size decodes to 16 GiB");

    // Nominal 16 GiB full-BAR plan
    PlanIn in{};
    in.ioLen = 16ull * kGiB;
    in.ioAddr = 0x4000000000ull;
    in.cfgAddr = 0x4000000000ull;
    in.rebarPresent = true;
    in.rebarBytes = 16ull * kGiB;
    in.vramBytes = 16ull * kGiB;
    in.hiReserve = 256ull * kMiB;
    in.consoleOff = 0x00100000ull;
    in.consoleLen = 16ull * kMiB;
    in.mapCap = map_cap_for(true);
    in.requireFullBar = true;

    const PlanOut full = plan_bar0(in);
    s.check(full.ok && full.mapLen == 16ull * kGiB && is_full_bar_aperture(in.ioLen, full.vramLimit),
            "16 GiB full-BAR plan succeeds");
    s.check(full.vramLimit <= in.vramBytes - in.hiReserve - kLimitSlack, "vramLimit respects hiReserve + slack");

    // Validation failure paths
    auto expect_reason = [&](auto mut, uint32_t reason, const char *label) {
        PlanIn copy = in;
        mut(copy);
        const PlanOut o = plan_bar0(copy);
        s.check(!o.ok && o.reason == reason, label);
    };
    expect_reason([](PlanIn &x) { x.ioLen = 300ull * kMiB; }, kLenNotPow2, "non-pow2 BAR rejected");
    expect_reason([](PlanIn &x) { x.cfgAddr += 0x1000u; }, kAddrMismatch, "IO vs CFG addr mismatch rejected");
    expect_reason([](PlanIn &x) { x.ioAddr = 0x4000001000ull; x.cfgAddr = x.ioAddr; }, kAddrMisaligned, "misaligned BAR rejected");
    expect_reason([](PlanIn &x) { x.barOverlap = true; }, kBarOverlap, "overlapping BAR rejected");
    expect_reason([](PlanIn &x) { x.rebarPresent = false; }, kNoRebarCap, ">256 MiB without ReBAR rejected");
    expect_reason([](PlanIn &x) { x.rebarBytes = 8ull * kGiB; }, kRebarMismatch, "ReBAR size mismatch rejected");

    // Fallback from full-BAR to 1 GiB cap when firmware only assigned 256 MiB
    PlanIn fb_in = in;
    fb_in.ioLen = 256ull * kMiB;
    fb_in.rebarBytes = 256ull * kMiB;
    bool fell_back = false;
    uint32_t full_ref = kOk;
    const PlanOut fb_out = plan_bar0_with_fallback(fb_in, &fell_back, &full_ref);
    s.check(fb_out.ok && fell_back && full_ref == kFullBarNotAssigned && fb_out.mapLen == 256ull * kMiB,
            "256 MiB BAR falls back cleanly from full-BAR request");

    // Pool sizing & latch conflict detection
    const Pools pools = pool_sizes(0ull, kVisAllocOffset, 256ull * kMiB, 8ull * kGiB, 256ull * kMiB);
    s.check(pools.visBase == kVisAllocOffset && pools.visSize == (256ull * kMiB - kVisAllocOffset) &&
            pools.hi && pools.hiBase == 256ull * kMiB, "small-BAR splits into vis + hi pools");

    const LatchOut latch = bar0_latch(0x4000000000ull, 256ull * kMiB, 0x4000000000ull, 16ull * kGiB);
    s.check(latch.have && latch.conflict && latch.len == 16ull * kGiB, "bar0_latch flags size conflict");
}

void test_bartest_planning_and_execution(Suite &s) {
    const uint64_t vram = 16ull * kGiB;
    const uint64_t limit = vram - 320ull * kMiB;
    const uint64_t vis_base = kVisAllocOffset;
    uint64_t targets[kMaxBarTestTargets]{};
    uint32_t n = 0u;

    // arg=0 requires fullBarMode and produces 4/8/12 GiB straddles + top
    s.check(bartest_plan_targets(false, 0u, vis_base, limit, vram, vram, kNoConsole, 0u, targets, &n) == kBtNotFullBar,
            "full-BAR target plan requires fullBarMode");
    s.check(bartest_plan_targets(true, 0u, vis_base, limit, vram, vram, kNoConsole, 0u, targets, &n) == kBtOk && n == 4u,
            "16 GiB full-BAR plans 4/8/12 GiB straddles + top");
    s.check(targets[0] == 4ull * kGiB - kBarTestHalfBlock &&
            targets[1] == 8ull * kGiB - kBarTestHalfBlock &&
            targets[2] == 12ull * kGiB - kBarTestHalfBlock, "straddle targets center on exact 4/8/12 GiB boundaries");

    // Console + cursor overlap fails closed
    s.check(bartest_range_ok(0x02000000ull, kBarTestBlockBytes, vis_base, limit, vram, vram,
                             0x02000000ull, 0x00100000ull) == kBtConsoleOverlap,
            "range overlapping boot console refused");

    // Bidirectional direct BAR0 <-> GPU copy simulation with 32-bit wrap fault injection
    struct FakeBarMem {
        std::unordered_map<uint64_t, uint32_t> words;
        bool simulate_32bit_wrap = false;
        uint32_t wc_flushes = 0u;
        uint32_t hdp_flushes = 0u;

        uint64_t addr(uint64_t off) const { return simulate_32bit_wrap ? (off & 0xFFFFFFFFull) : off; }
        void bar0_write32(uint64_t off, uint32_t val) { words[addr(off)] = val; }
        uint32_t bar0_read32(uint64_t off) const {
            auto it = words.find(addr(off));
            return it == words.end() ? 0u : it->second;
        }
        void wc_and_hdp_flush() { ++wc_flushes; }
        void hdp_flush() { ++hdp_flushes; }
        bool gpu_copy(uint64_t src_mc, uint64_t dst_mc, uint32_t bytes) {
            const uint64_t base = 0x8000000000ull;
            for (uint32_t i = 0u; i < bytes; i += 4u) {
                words[dst_mc - base + i] = words[src_mc - base + i];
            }
            return true;
        }
    };

    BarTestPointIn pt{};
    pt.vramStart = 0x8000000000ull;
    pt.visBase = vis_base;
    pt.vramLimit = limit;
    pt.bar0Size = vram;
    pt.vramBytes = vram;
    pt.consoleOff = kNoConsole;
    pt.targetOff = 4ull * kGiB - kBarTestHalfBlock;
    pt.lowCanaryOff = 0x04000000ull;
    pt.gpuScratchOff = 0x05000000ull;

    FakeBarMem ok_mem;
    const BarTestPointOut ok_out = bartest_run_point(ok_mem, pt);
    s.check(ok_out.status == kBtOk && ok_mem.wc_flushes >= 3u && ok_mem.hdp_flushes >= 2u,
            "bidirectional 4 GiB straddle test passes and scrubs");

    // 32-bit BAR wrap aliases 4 GiB target onto low canary at same low-32 offset
    BarTestPointIn wrap_pt = pt;
    wrap_pt.targetOff = 4ull * kGiB + 0x04000000ull;
    FakeBarMem wrap_mem;
    wrap_mem.simulate_32bit_wrap = true;
    const BarTestPointOut wrap_out = bartest_run_point(wrap_mem, wrap_pt);
    s.check(wrap_out.status == kBtCanaryCorrupt, "32-bit BAR0 wrap caught immediately by low canary");
}

void test_rebar_hubp_console_fallback(Suite &s) {
    // Verify DCN 4.01 HUBP stride matches hardware census (0x060a + n * 0x00dc).
    s.check(hubp_pri_addr_lo_off(0u) == 0x060au && hubp_pri_addr_hi_off(0u) == 0x060bu,
            "HUBP0 primary surface address offsets match DCN 4.01");
    s.check(hubp_pri_addr_lo_off(1u) == 0x06e6u && hubp_pri_addr_lo_off(2u) == 0x07c2u &&
            hubp_pri_addr_lo_off(3u) == 0x089eu,
            "HUBP1..3 primary surface address offsets parameterized cleanly");

    // Relocated 16 GiB BAR0 at 0x40_0000_0000; MC_VM_FB_LOCATION_BASE = 0x80_0000_0000 (raw 0x8000).
    const uint64_t bar0Phys = 0x4000000000ull;
    const uint64_t bar0Size = 16ull * kGiB;
    const uint64_t consoleLen = 32ull * kMiB;
    const uint32_t fbLocRaw = 0x008000u; // 0x8000 << 24 = 0x80_0000_0000

    // Non-zero active HUBP2 (HUBP0/1 inactive = 0, HUBP2 active at fbBase + 4 MiB).
    const uint64_t hubp2Active[4] = { 0ull, 0ull, 0x8000400000ull, 0ull };
    const HubpConsoleFallback fb2 = rebar_hubp_console_fallback(
        bar0Phys, bar0Size, consoleLen, fbLocRaw, hubp2Active, 4u);
    s.check(fb2.found && fb2.hubpIndex == 2u && fb2.vramOffset == 0x400000ull &&
            fb2.consolePhys == bar0Phys + 0x400000ull,
            "rebar_hubp_console_fallback recovers relocated console on non-zero HUBP2");

    // HUBP0 dead-bus (0xFFFFFFFF), HUBP3 valid at fbBase + 0.
    const uint64_t hubp3Active[4] = { 0xFFFFFFFFFFFFFFFFull, 0x8000000040ull, 0ull, 0x8000000000ull };
    const HubpConsoleFallback fb3 = rebar_hubp_console_fallback(
        bar0Phys, bar0Size, consoleLen, fbLocRaw, hubp3Active, 4u);
    s.check(fb3.found && fb3.hubpIndex == 3u && fb3.vramOffset == 0ull &&
            fb3.consolePhys == bar0Phys,
            "rebar_hubp_console_fallback skips dead-bus/unaligned HUBPs and recovers HUBP3");

    // Fails closed on dead-bus FB_LOCATION_BASE or out-of-BAR0 MC address.
    const HubpConsoleFallback badFb = rebar_hubp_console_fallback(
        bar0Phys, bar0Size, consoleLen, 0xFFFFFFFFu, hubp2Active, 4u);
    s.check(!badFb.found, "rebar_hubp_console_fallback fails closed on dead-bus FB_LOCATION_BASE");

    const uint64_t oobHubp[4] = { 0x8000000000ull + bar0Size, 0ull, 0ull, 0ull };
    const HubpConsoleFallback oob = rebar_hubp_console_fallback(
        bar0Phys, bar0Size, consoleLen, fbLocRaw, oobHubp, 4u);
    s.check(!oob.found, "rebar_hubp_console_fallback rejects MC address beyond BAR0");
}

}  // namespace

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    Suite s;
    test_census_and_plan_bar0(s);
    test_bartest_planning_and_execution(s);
    test_rebar_hubp_console_fallback(s);
    std::printf("native_rebar_test: %d passed, %d failed\n", s.passed, s.failed);
    return s.failed == 0 ? 0 : 1;
}
