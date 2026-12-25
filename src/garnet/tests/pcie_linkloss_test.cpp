// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// pcie_linkloss_test.cpp: Host ASan+UBSan tests for lightweight PCIe
// 0xFFFFFFFF link-loss confirmation, atomic per-device latching, clean
// init/S3 re-probe reset, and fail-closed MMIO polling helpers.

#include "garnet_version_check.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include <IOKit/IOLib.h>

namespace {

uint64_t gSleepCalls = 0ull;
[[maybe_unused]] uint64_t gSleepTotalMs = 0ull;
void (*gOnSleepHook)(void *ctx, uint64_t callIndex) = nullptr;
void *gOnSleepCtx = nullptr;

void test_io_sleep(unsigned int ms) {
    ++gSleepCalls;
    gSleepTotalMs += ms;
    if (gOnSleepHook) {
        gOnSleepHook(gOnSleepCtx, gSleepCalls);
    }
}

} // namespace

#define IOSleep(ms) test_io_sleep((ms))
#include "amd/amdgpu_regs.h"
#undef IOSleep

using namespace amdgpu;

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool ok, const char *what) {
    ++gRun;
    if (!ok) {
        ++gFail;
        std::printf("FAIL: %s\n", what);
    }
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
    ++gRun;
    if (got != want) {
        ++gFail;
        std::printf("FAIL: %s: got %#llx want %#llx\n",
                    what,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

struct MockPci {
    uint32_t vidDid = 0x75901002u; // AMD Navi 44 (RX 9060 XT)
    uint32_t reads  = 0u;

    static uint32_t read32(void *opaque, uint8_t off) {
        auto *p = static_cast<MockPci *>(opaque);
        ++p->reads;
        return (off == 0x00u) ? p->vidDid : 0u;
    }
};

constexpr size_t   kRegDwords = 0x2000u; // covers RCC_CONFIG_MEMSIZE (0x0DE3)
constexpr uint32_t kTestReg   = 0x0100u;

void reset_sleep_counters() {
    gSleepCalls   = 0ull;
    gSleepTotalMs = 0ull;
    gOnSleepHook  = nullptr;
    gOnSleepCtx   = nullptr;
}

void test_legitimate_all_ones_no_false_positive() {
    std::array<uint32_t, kRegDwords> regs {};
    regs[BootstrapRegs::RCC_CONFIG_MEMSIZE] = 16384u; // 16 GiB live VRAM strap
    regs[kTestReg] = 0xFFFFFFFFu;

    MockPci pci {};
    pci.vidDid = 0x75901002u;

    DeviceContext dev {};
    dev.rmmio           = regs.data();
    dev.rmmioSize       = regs.size() * sizeof(uint32_t);
    dev.pciDeviceId     = 0x7590u;
    dev.pciConfigRead32 = &MockPci::read32;
    dev.pciConfigCtx    = &pci;

    // 1. Confirmation check on legitimate 0xFFFFFFFF register must NOT false-positive.
    expect(!pcie_check_mmio_val(dev, kTestReg, 0xFFFFFFFFu),
           "legitimate 0xFFFFFFFF register with live PCI+NBIF does not trigger link loss");
    expect(!pcie_link_lost(dev), "link_lost remains false after legitimate 0xFFFFFFFF");
    expect_u("detectCount remains 0", dev.linkLoss.detectCount, 0u);
    expect(pci.reads == 1u, "confirmation read queried PCI config once");

    // 2. Healthy fast path (non-0xFFFFFFFF) issues ZERO confirmation reads.
    const uint32_t pciBefore = pci.reads;
    expect(!pcie_check_mmio_val(dev, kTestReg, 0x12345678u), "healthy value returns false");
    expect_u("healthy fast path performs zero PCI confirmation reads", pci.reads, pciBefore);

    // 3. poll_reg / poll_reg_adaptive waiting for all-1s mask succeed on legitimate 0xFFFFFFFF.
    reset_sleep_counters();
    uint32_t out = 0u;
    expect(poll_reg(dev, kTestReg, 0xFFFFu, 0xFFFFu, 50000u, &out) && out == 0xFFFFFFFFu,
           "poll_reg succeeds when live register legitimately holds 0xFFFFFFFF");
    expect_u("poll_reg zero sleeps on immediate match", gSleepCalls, 0ull);
    expect(!pcie_link_lost(dev), "link_lost still false after poll_reg on 0xFFFFFFFF");

    out = 0u;
    expect(poll_reg_adaptive(dev, kTestReg, 0xFFFFu, 0xFFFFu, 50000u, &out) && out == 0xFFFFFFFFu,
           "poll_reg_adaptive succeeds when live register legitimately holds 0xFFFFFFFF");
    expect_u("poll_reg_adaptive zero sleeps on immediate match", gSleepCalls, 0ull);
    expect(!pcie_link_lost(dev), "link_lost still false after poll_reg_adaptive on 0xFFFFFFFF");

    // 4. Register transiently holds 0xFFFFFFFF then clears to 0 on sleep 2 (live GPU).
    reset_sleep_counters();
    gOnSleepCtx = regs.data();
    gOnSleepHook = [](void *ctx, uint64_t callIdx) {
        auto *r = static_cast<uint32_t *>(ctx);
        if (callIdx >= 2ull) r[kTestReg] = 0u;
    };
    out = 0xDEADBEEFu;
    expect(poll_reg(dev, kTestReg, 1u, 0u, 50000u, &out) && out == 0u,
           "poll_reg continues across transient 0xFFFFFFFF on live GPU and succeeds when bit clears");
    expect_u("transient 0xFFFFFFFF took exactly 2 sleeps", gSleepCalls, 2ull);
    expect(!pcie_link_lost(dev), "transient 0xFFFFFFFF on live GPU never latches link_lost");

    // 5. BAR5-only (no PCI callback) also avoids false positives using RCC_CONFIG_MEMSIZE.
    dev.pciConfigRead32 = nullptr;
    dev.pciConfigCtx    = nullptr;
    regs[kTestReg]      = 0xFFFFFFFFu;
    expect(!pcie_check_mmio_val(dev, kTestReg, 0xFFFFFFFFu),
           "BAR5-only confirmation avoids false positive when RCC_CONFIG_MEMSIZE is live");
    expect(!pcie_link_lost(dev), "BAR5-only link_lost remains false");
}

void test_confirmed_link_loss_immediate_fail_closed() {
    // Case A: BAR5-only confirmed link loss (all BAR5 dwords read 0xFFFFFFFF).
    {
        std::array<uint32_t, kRegDwords> regs {};
        regs.fill(0xFFFFFFFFu);

        DeviceContext dev {};
        dev.rmmio     = regs.data();
        dev.rmmioSize = regs.size() * sizeof(uint32_t);

        // Critical regression check: poll_reg waiting for (v & mask) == mask MUST NOT
        // fake-succeed when PCIe link is dead and returns 0xFFFFFFFF!
        reset_sleep_counters();
        uint32_t out = 0u;
        expect(!poll_reg(dev, kTestReg, 0x00FFu, 0x00FFu, 5000000ull, &out),
               "poll_reg fails closed (never fake-succeeds on expected==mask) on confirmed link loss");
        expect_u("poll_reg exits immediately with zero spin/sleep loops", gSleepCalls, 0ull);
        expect(pcie_link_lost(dev), "poll_reg latches per-device link_lost");
        expect_u("recorded trigger reg", dev.linkLoss.lastTriggerReg, kTestReg);
        expect_u("recorded confirm val", dev.linkLoss.lastConfirmVal, 0xFFFFFFFFu);

        // Subsequent poll_reg_adaptive and poll_psp_response fail closed immediately (0 sleeps).
        reset_sleep_counters();
        expect(!poll_reg_adaptive(dev, kTestReg, 1u, 0u, 5000000ull, &out),
               "poll_reg_adaptive exits immediately when link_lost is latched");
        expect_u("poll_reg_adaptive zero sleeps", gSleepCalls, 0ull);

        expect_u("poll_psp_response returns kIOReturnNotAttached immediately",
                 static_cast<uint32_t>(poll_psp_response(dev, kTestReg, 0x80000000u, 0x80000000u, 5000000ull, &out)),
                 static_cast<uint32_t>(kIOReturnNotAttached));
        expect_u("poll_psp_response zero sleeps", gSleepCalls, 0ull);
    }

    // Case B: PCI config Vendor/Device ID returns 0xFFFFFFFF (PCIe AER / surprise unplug).
    {
        std::array<uint32_t, kRegDwords> regs {};
        regs[BootstrapRegs::RCC_CONFIG_MEMSIZE] = 16384u; // even if stale shadow held value
        regs[kTestReg] = 0xFFFFFFFFu;

        MockPci pci {};
        pci.vidDid = 0xFFFFFFFFu;

        DeviceContext dev {};
        dev.rmmio           = regs.data();
        dev.rmmioSize       = regs.size() * sizeof(uint32_t);
        dev.pciDeviceId     = 0x7550u; // Navi 48 (RX 9070 XT)
        dev.pciConfigRead32 = &MockPci::read32;
        dev.pciConfigCtx    = &pci;

        reset_sleep_counters();
        uint32_t out = 0u;
        expect_u("poll_psp_response detects PCI 0xFFFFFFFF link loss immediately",
                 static_cast<uint32_t>(poll_psp_response(dev, kTestReg, 0x80000000u, 0x80000000u, 5000000ull, &out)),
                 static_cast<uint32_t>(kIOReturnNotAttached));
        expect_u("PCI link loss zero sleeps", gSleepCalls, 0ull);
        expect(pcie_link_lost(dev), "PCI 0xFFFFFFFF latches link_lost");
        expect_u("recorded lastPciVidDid == 0xFFFFFFFF", dev.linkLoss.lastPciVidDid, 0xFFFFFFFFu);

        // Once latched, further calls short-circuit without touching PCI config or MMIO.
        const uint32_t pciReadsAfterLatch = pci.reads;
        regs[kTestReg] = 0x11223344u;
        expect_u("latched RREG32 short-circuits to 0xFFFFFFFF", RREG32(dev, kTestReg), 0xFFFFFFFFu);
        WREG32(dev, kTestReg, 0x55667788u);
        expect_u("latched WREG32 does not touch dead MMIO", regs[kTestReg], 0x11223344u);
        expect(!poll_reg_adaptive(dev, kTestReg, 1u, 1u, 1000000ull, &out),
               "latched poll_reg_adaptive short-circuits");
        expect_u("latched path issues zero extra PCI config reads", pci.reads, pciReadsAfterLatch);
    }

    // Case C: PCI config valid (0x75901002) BUT BAR5 memory decode lost (RCC_CONFIG_MEMSIZE == 0xFFFFFFFF).
    {
        std::array<uint32_t, kRegDwords> regs {};
        regs.fill(0xFFFFFFFFu);

        MockPci pci {};
        pci.vidDid = 0x75901002u;

        DeviceContext dev {};
        dev.rmmio           = regs.data();
        dev.rmmioSize       = regs.size() * sizeof(uint32_t);
        dev.pciDeviceId     = 0x7590u;
        dev.pciConfigRead32 = &MockPci::read32;
        dev.pciConfigCtx    = &pci;

        reset_sleep_counters();
        expect(!poll_reg_adaptive(dev, kTestReg, 1u, 0u, 5000000ull, nullptr),
               "BAR5 decode loss with intact PCI config still fails closed immediately");
        expect_u("BAR5 decode loss zero sleeps", gSleepCalls, 0ull);
        expect(pcie_link_lost(dev), "BAR5 decode loss latches link_lost");
    }

    // Case D: Wrong PCI Device ID or wrong Vendor ID fails closed.
    {
        std::array<uint32_t, kRegDwords> regs {};
        regs[BootstrapRegs::RCC_CONFIG_MEMSIZE] = 16384u;
        regs[kTestReg] = 0xFFFFFFFFu;

        MockPci pci {};
        pci.vidDid = 0x75501002u; // Navi 48 ID when Navi 44 expected

        DeviceContext dev {};
        dev.rmmio           = regs.data();
        dev.rmmioSize       = regs.size() * sizeof(uint32_t);
        dev.pciDeviceId     = 0x7590u;
        dev.pciConfigRead32 = &MockPci::read32;
        dev.pciConfigCtx    = &pci;

        expect(pcie_check_mmio_val(dev, kTestReg, 0xFFFFFFFFu),
               "PCI Device ID mismatch confirms link loss / wrong device");
        expect(pcie_link_lost(dev), "PCI mismatch latches link_lost");
    }
}

void test_latch_persistence_and_s3_reprobe() {
    std::array<uint32_t, kRegDwords> regs {};
    regs.fill(0xFFFFFFFFu);

    MockPci pci {};
    pci.vidDid = 0xFFFFFFFFu;

    DeviceContext dev {};
    dev.rmmio           = regs.data();
    dev.rmmioSize       = regs.size() * sizeof(uint32_t);
    dev.pciDeviceId     = 0x7590u;
    dev.pciConfigRead32 = &MockPci::read32;
    dev.pciConfigCtx    = &pci;

    // Trigger link loss.
    expect(pcie_check_mmio_val(dev, kTestReg, 0xFFFFFFFFu), "initial link loss confirmed");
    expect(pcie_link_lost(dev), "link_lost latched");

    // S3 resume re-probe while link is STILL dead must refuse to clear latch (never fake-succeed!).
    expect(!pcie_link_probe_alive(dev), "S3 re-probe fails closed while PCI + BAR5 are still 0xFFFFFFFF");
    expect(pcie_link_lost(dev), "link_lost stays latched after failed re-probe");

    // Partial recovery: PCI ID alive, BAR5 still dead -> MUST stay latched!
    pci.vidDid = 0x75901002u;
    expect(!pcie_link_probe_alive(dev), "S3 re-probe fails closed when PCI alive but BAR5 still 0xFFFFFFFF");
    expect(pcie_link_lost(dev), "link_lost stays latched on partial recovery");

    // Full clean recovery: PCI ID valid AND BAR5 RCC_CONFIG_MEMSIZE live -> clears latch cleanly!
    regs[BootstrapRegs::RCC_CONFIG_MEMSIZE] = 16384u;
    regs[kTestReg] = 0xCAFEBABEu;
    expect(pcie_link_probe_alive(dev), "clean S3 re-probe succeeds when PCI + BAR5 are both live");
    expect(!pcie_link_lost(dev), "clean S3 re-probe clears link_lost latch");
    expect_u("RREG32 works normally after clean re-probe", RREG32(dev, kTestReg), 0xCAFEBABEu);
    WREG32(dev, kTestReg, 0x13572468u);
    expect_u("WREG32 works normally after clean re-probe", regs[kTestReg], 0x13572468u);

    // Slow-path stalled-fence probe detects sudden mid-wait disconnect.
    expect(!pcie_poll_link_lost(dev), "pcie_poll_link_lost returns false on live link");
    regs[BootstrapRegs::RCC_CONFIG_MEMSIZE] = 0xFFFFFFFFu;
    expect(pcie_poll_link_lost(dev), "pcie_poll_link_lost detects mid-wait BAR5 drop");
    expect(pcie_link_lost(dev), "pcie_poll_link_lost latches link_lost");

    // bzero'd DeviceContext still defaults confirmation reg to RCC_CONFIG_MEMSIZE (0x0DE3).
    DeviceContext zeroed {};
    std::memset(&zeroed, 0, sizeof(zeroed));
    zeroed.rmmio     = regs.data();
    zeroed.rmmioSize = regs.size() * sizeof(uint32_t);
    expect_u("bzero'd DeviceContext resolves confirm reg to RCC_CONFIG_MEMSIZE",
             pcie_confirm_reg_of(zeroed), BootstrapRegs::RCC_CONFIG_MEMSIZE);
    expect(pcie_check_mmio_val(zeroed, kTestReg, 0xFFFFFFFFu),
           "bzero'd DeviceContext confirms link loss via default RCC_CONFIG_MEMSIZE");
    expect(pcie_link_lost(zeroed), "bzero'd DeviceContext latches link_lost");
}

void test_unmapped_rmmio_fail_closed_no_spin() {
    DeviceContext unmapped {};
    unmapped.rmmio = nullptr;
    unmapped.rmmioSize = 0u;

    reset_sleep_counters();
    uint32_t out = 0u;
    expect(!poll_reg(unmapped, kTestReg, 1u, 1u, 5000000ull, &out) && out == 0xFFFFFFFFu,
           "unmapped poll_reg fails closed without spinning");
    expect_u("unmapped poll_reg zero sleeps", gSleepCalls, 0ull);
    expect(!poll_reg_adaptive(unmapped, kTestReg, 1u, 1u, 5000000ull, &out),
           "unmapped poll_reg_adaptive fails closed without spinning");
    expect_u("unmapped poll_reg_adaptive zero sleeps", gSleepCalls, 0ull);
    expect_u("unmapped poll_psp_response returns kIOReturnNoDevice without spinning",
             static_cast<uint32_t>(poll_psp_response(unmapped, kTestReg, 1u, 1u, 5000000ull, &out)),
             static_cast<uint32_t>(kIOReturnNoDevice));
    expect_u("unmapped poll_psp_response zero sleeps", gSleepCalls, 0ull);
}

} // namespace

int main() {
    test_legitimate_all_ones_no_false_positive();
    test_confirmed_link_loss_immediate_fail_closed();
    test_latch_persistence_and_s3_reprobe();
    test_unmapped_rmmio_fail_closed_no_spin();
    std::printf("pcie_linkloss_test: %d checks, %d failed\n", gRun, gFail);
    return gFail ? 1 : 0;
}
