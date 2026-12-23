// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/smu_v14_0.cpp) with Garnet shared recursive mailbox locking,
// pending-reply draining, UCLK hard-min/wake-repin, and S3/BACO/Mode-1 reset.

#include "amdgpu_smu.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSAtomic.h>

#include "amdgpu_log.h"
#include "garnet_s3_driver_pure.h"

namespace amdgpu {

namespace {

constexpr uint64_t kPpsmcTimeoutUs  = 2000000ull; // 2 s PPSMC reply bound
constexpr uint64_t kPpsmcSpinMaxUs  = 1000ull;    // spin up to 1 ms before IOSleep(1) fallback
constexpr uint32_t kPpsmcSpinStepUs = 10u;
constexpr uint32_t kPpsmcSpinIters  = 100u;       // 100 x 10 us = 1000 us spin cap
constexpr uint32_t kTestMsgPayload  = 0xABCD0001u;

// Shared recursive lock serializing PPSMC and DALSMC mailbox transactions.
void *volatile gSmuLockPtr = nullptr;
thread_t       gSmuOwner   = nullptr;
uint32_t       gSmuDepth   = 0u;

// Pending PPSMC reply state (protected by SmuSeq).
bool                 gPpsmcPending    = false;
const DeviceContext *gPpsmcPendingDev = nullptr;

// Registered SMU driver DRAM table (used for metrics and PPTable transfers).
const DeviceContext *gTableDev  = nullptr;
uint64_t             gTableMc   = 0ull;
void                *gTableCpu  = nullptr;
size_t               gTableSize = 0u;

uint64_t smu_now_us() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns / 1000ull;
}

bool smu_reg_mapped(const DeviceContext &dev, uint32_t regDword) {
    if (!dev.rmmio) return false;
    return static_cast<uint64_t>(regDword) * 4ull + 4ull <= dev.rmmioSize;
}

void resolve_ppsmc_regs(const DeviceContext &dev, uint32_t &msgReg,
                        uint32_t &paramReg, uint32_t &respReg) {
    const uint32_t mp1Seg1 = dev.ip.getBase(IPBlock::MP1, 1);
    const uint32_t base = (mp1Seg1 != 0u && mp1Seg1 != 0xFFFFFFFFu) ? mp1Seg1 : 0x16200u;
    msgReg   = base + MP1Regs::C2PMSG_66;
    paramReg = base + MP1Regs::C2PMSG_82;
    respReg  = base + MP1Regs::C2PMSG_90;
}

kern_return_t map_ppsmc_resp(uint32_t resp) {
    switch (resp) {
    case SMUResp::OK:                return kIOReturnSuccess;
    case SMUResp::Failed:            return kIOReturnError;
    case SMUResp::UnknownCmd:        return kIOReturnUnsupported;
    case SMUResp::CmdRejectedPrereq: return kIOReturnNotReady;
    case SMUResp::CmdRejectedBusy:   return kIOReturnBusy;
    case 0u:                         return kIOReturnTimeout;
    default:                         return kIOReturnInternalError;
    }
}

IOLock *get_or_alloc_smu_lock() {
    void *cur = __atomic_load_n(&gSmuLockPtr, __ATOMIC_ACQUIRE);
    if (cur) return static_cast<IOLock *>(cur);
    IOLock *fresh = IOLockAlloc();
    if (!fresh) return nullptr;
    if (OSCompareAndSwapPtr(nullptr, fresh, &gSmuLockPtr)) {
        return fresh;
    }
    IOLockFree(fresh);
    return static_cast<IOLock *>(__atomic_load_n(&gSmuLockPtr, __ATOMIC_ACQUIRE));
}

bool query_dpm_top_mhz_locked(const DeviceContext &dev, uint32_t clk, uint32_t &topMhz) {
    topMhz = 0u;
    uint32_t rawCount = 0u;
    if (smu_send_msg_with_param(dev, PPSMC::GetDpmFreqByIndex,
                                (clk << 16) | 0xFFu, &rawCount) != kIOReturnSuccess) {
        return false;
    }
    const bool fine = (rawCount & 0x80000000u) != 0u;
    const uint32_t count = fine ? 2u : (rawCount & 0xFFu);
    if (count == 0u || count > 16u) return false;

    uint32_t rawFreq = 0u;
    if (smu_send_msg_with_param(dev, PPSMC::GetDpmFreqByIndex,
                                (clk << 16) | (count - 1u), &rawFreq) != kIOReturnSuccess) {
        return false;
    }
    const uint32_t mhz = rawFreq & 0xFFFFu;
    if (mhz < 100u || mhz > 5000u) return false;
    topMhz = mhz;
    return true;
}

} // namespace

bool smu_lock_enter() {
    IOLock *lock = get_or_alloc_smu_lock();
    if (!lock) return false;
    const thread_t self = current_thread();
    if (__atomic_load_n(&gSmuOwner, __ATOMIC_ACQUIRE) == self) {
        gSmuDepth++;
        return true;
    }
    IOLockLock(lock);
    __atomic_store_n(&gSmuOwner, self, __ATOMIC_RELEASE);
    gSmuDepth = 1u;
    return true;
}

bool smu_lock_try_enter() {
    IOLock *lock = static_cast<IOLock *>(__atomic_load_n(&gSmuLockPtr, __ATOMIC_ACQUIRE));
    if (!lock) return false;
    const thread_t self = current_thread();
    if (__atomic_load_n(&gSmuOwner, __ATOMIC_ACQUIRE) == self) {
        gSmuDepth++;
        return true;
    }
    if (!IOLockTryLock(lock)) return false;
    __atomic_store_n(&gSmuOwner, self, __ATOMIC_RELEASE);
    gSmuDepth = 1u;
    return true;
}

void smu_lock_exit() {
    if (gSmuDepth > 1u) {
        gSmuDepth--;
        return;
    }
    gSmuDepth = 0u;
    __atomic_store_n(&gSmuOwner, nullptr, __ATOMIC_RELEASE);
    IOLock *lock = static_cast<IOLock *>(__atomic_load_n(&gSmuLockPtr, __ATOMIC_ACQUIRE));
    if (lock) IOLockUnlock(lock);
}

kern_return_t smu_drain_pending_reply_locked(const DeviceContext &dev) {
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;
    if (!gPpsmcPending) return kIOReturnSuccess;
    if (gPpsmcPendingDev != &dev) return kIOReturnBusy;

    uint32_t msgReg = 0u, paramReg = 0u, respReg = 0u;
    resolve_ppsmc_regs(dev, msgReg, paramReg, respReg);
    if (!smu_reg_mapped(dev, respReg)) return kIOReturnNoDevice;

    const uint64_t t0 = smu_now_us();
    constexpr uint64_t kDrainWaitUs = 1000000ull; // 1 s bounded sleepable drain
    while (true) {
        const uint32_t resp = RREG32(dev, respReg);
        if (resp == 0xFFFFFFFFu) {
            if (pcie_check_mmio_val(dev, respReg, resp)) return kIOReturnNotAttached;
            return kIOReturnIOError;
        }
        if (resp != 0u) {
            gPpsmcPending    = false;
            gPpsmcPendingDev = nullptr;
            return kIOReturnSuccess;
        }
        if (smu_now_us() - t0 >= kDrainWaitUs) {
            return kIOReturnTimeout;
        }
        IOSleep(1);
    }
}

static kern_return_t uclk_wait_pending_reply(const DeviceContext &dev) {
    return smu_drain_pending_reply_locked(dev);
}

kern_return_t smu_send_msg_with_param(const DeviceContext &dev, uint32_t msg,
                                      uint32_t param, uint32_t *readArg) {
    if (pcie_link_lost(dev)) return kIOReturnNotAttached;
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    uint32_t msgReg = 0u, paramReg = 0u, respReg = 0u;
    resolve_ppsmc_regs(dev, msgReg, paramReg, respReg);
    if (!smu_reg_mapped(dev, msgReg) || !smu_reg_mapped(dev, paramReg) ||
        !smu_reg_mapped(dev, respReg)) {
        return kIOReturnNoDevice;
    }

    const kern_return_t drainKr = smu_drain_pending_reply_locked(dev);
    if (drainKr != kIOReturnSuccess) return drainKr;

    const uint64_t t0 = smu_now_us();
    WREG32(dev, respReg,  0u);
    WREG32(dev, paramReg, param);
    WREG32(dev, msgReg,   msg);

    uint32_t resp = 0u;
    uint32_t spins = 0u;
    while (true) {
        resp = RREG32(dev, respReg);
        if (resp != 0u) break;
        const uint64_t nowUs = smu_now_us();
        const uint64_t elapsedUs = (nowUs >= t0) ? (nowUs - t0) : 0ull;
        if (elapsedUs >= kPpsmcTimeoutUs) break;
        // Spin-poll for the first 1 ms so sub-ms PMFW replies avoid XNU IOSleep(1) timer coalescing.
        if (spins < kPpsmcSpinIters && elapsedUs < kPpsmcSpinMaxUs) {
            ++spins;
            IODelay(kPpsmcSpinStepUs);
        } else {
            IOSleep(1);
        }
    }

    if (resp == 0u) {
        gPpsmcPending    = true;
        gPpsmcPendingDev = &dev;
        return kIOReturnTimeout;
    }
    if (resp == 0xFFFFFFFFu) {
        if (pcie_check_mmio_val(dev, respReg, resp)) return kIOReturnNotAttached;
        return kIOReturnIOError;
    }

    if (readArg) {
        *readArg = RREG32(dev, paramReg);
    }
    return map_ppsmc_resp(resp);
}

kern_return_t smu_send_msg(const DeviceContext &dev, uint32_t msg) {
    return smu_send_msg_with_param(dev, msg, 0u, nullptr);
}

kern_return_t smu_test_message(const DeviceContext &dev, uint32_t *echo) {
    uint32_t arg = 0u;
    const kern_return_t kr = smu_send_msg_with_param(dev, PPSMC::TestMessage,
                                                     kTestMsgPayload, &arg);
    if (echo) *echo = arg;
    if (kr != kIOReturnSuccess) return kr;
    if (arg != kTestMsgPayload + 1u) return kIOReturnIOError;
    return kIOReturnSuccess;
}

kern_return_t smu_get_version(const DeviceContext &dev, uint32_t *version) {
    if (!version) return kIOReturnBadArgument;
    return smu_send_msg_with_param(dev, PPSMC::GetSmuVersion, 0u, version);
}

kern_return_t smu_get_driver_if_version(const DeviceContext &dev, uint32_t *version) {
    if (!version) return kIOReturnBadArgument;
    return smu_send_msg_with_param(dev, PPSMC::GetDriverIfVersion, 0u, version);
}

uint64_t smu_driver_table_mc(const DeviceContext &dev) {
    if (gTableDev == &dev && gTableMc != 0ull) return gTableMc;
    if (dev.vramMcBase == 0ull || dev.vramLimit == 0ull) return 0ull;
    const uint64_t off = dev.vramBase + kSMUDriverTableVRAMOffset;
    if (off + kSMUDriverTableSize > dev.vramLimit) return 0ull;
    return dev.vramMC(off);
}

void *smu_driver_table_cpu(const DeviceContext &dev, size_t *outSize) {
    if (gTableDev != &dev) {
        if (outSize) *outSize = 0u;
        return nullptr;
    }
    if (outSize) *outSize = gTableSize;
    return gTableCpu;
}

void smu_set_driver_table(const DeviceContext &dev, uint64_t mcAddr, void *cpuVirt, size_t size) {
    gTableDev  = &dev;
    gTableMc   = mcAddr;
    gTableCpu  = cpuVirt;
    gTableSize = size;
    __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);
}

kern_return_t
smu_smc_hw_setup(const DeviceContext &dev, uint64_t driverTableMc) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);

    uint64_t tableMc = driverTableMc;
    if (tableMc == 0ull) {
        tableMc = smu_driver_table_mc(dev);
        if (tableMc == 0ull) {
            SMU_LOG("smc_hw_setup: no VRAM slot for driver_table");
            return kIOReturnNoSpace;
        }
    }
    if (dev.bar0 != nullptr && dev.vramMcBase != 0ull && dev.vramLimit != 0ull) {
        const uint64_t slotOff = dev.vramBase + kSMUDriverTableVRAMOffset;
        if (slotOff + kSMUDriverTableSize <= dev.vramLimit &&
            tableMc == dev.vramMC(slotOff)) {
            bar0_memset_vram(dev, slotOff, 0u, kSMUDriverTableSize);
        }
    }

    const kern_return_t dramHiKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrHigh, static_cast<uint32_t>(tableMc >> 32), nullptr);
    if (dramHiKr != kIOReturnSuccess) {
        SMU_LOG("smc_hw_setup: SetDriverDramAddrHigh failed kr=0x%x", (unsigned)dramHiKr);
        return dramHiKr;
    }
    const kern_return_t dramLoKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrLow, static_cast<uint32_t>(tableMc & 0xFFFFFFFFull), nullptr);
    if (dramLoKr != kIOReturnSuccess) {
        SMU_LOG("smc_hw_setup: SetDriverDramAddrLow failed kr=0x%x", (unsigned)dramLoKr);
        return dramLoKr;
    }

    (void)smu_send_msg(dev, PPSMC::UseDefaultPPTable);

    const kern_return_t btcKr = smu_send_msg(dev, PPSMC::RunDcBtc);
    if (btcKr != kIOReturnSuccess) {
        SMU_LOG("smc_hw_setup: RunDcBtc failed kr=0x%x", (unsigned)btcKr);
        return btcKr;
    }

    // SMU 14 AC power source is 0 (DC is 1).
    const kern_return_t acKr = smu_send_msg_with_param(dev, PPSMC::NotifyPowerSource, 0u, nullptr);
    if (acKr != kIOReturnSuccess) {
        SMU_LOG("NotifyPowerSource(AC=0) returned 0x%x (continuing)", (unsigned)acKr);
    }

    // Commit allowed features mask: high word first; skip low-word commit if high rejected.
    const kern_return_t hiKr = smu_send_msg_with_param(dev, PPSMC::SetAllowedFeaturesMaskHigh,
                                                       0xFFFFFFFFu, nullptr);
    if (hiKr == kIOReturnSuccess) {
        (void)smu_send_msg_with_param(dev, PPSMC::SetAllowedFeaturesMaskLow,
                                      0xFFFFFFFFu, nullptr);
    }

    const kern_return_t enKr = smu_send_msg(dev, PPSMC::EnableAllSmuFeatures);
    const bool featuresEnabled = (enKr == kIOReturnSuccess);

    // Unconditionally clear any stale warm-reboot GFXCLK soft clamp.
    (void)smu_send_msg_with_param(dev, PPSMC::SetSoftMaxByFreq,
                                  (PPCLK::GFXCLK << 16) | 0xFFFFu, nullptr);
    (void)smu_send_msg_with_param(dev, PPSMC::SetSoftMinByFreq,
                                  (PPCLK::GFXCLK << 16) | 0u, nullptr);

    if (featuresEnabled) {
        uint32_t rawCount = 0u;
        const kern_return_t cKr = smu_send_msg_with_param(
            dev, PPSMC::GetDpmFreqByIndex, (PPCLK::UCLK << 16) | 0xFFu, &rawCount);
        if (cKr == kIOReturnSuccess) {
            const bool fine = (rawCount & 0x80000000u) != 0u;
            const uint32_t count = fine ? 2u : (rawCount & 0xFFu);
            if (count >= 1u && count <= 16u) {
                uint32_t rawFreq = 0u;
                const kern_return_t fKr = smu_send_msg_with_param(
                    dev, PPSMC::GetDpmFreqByIndex,
                    (PPCLK::UCLK << 16) | (count - 1u), &rawFreq);
                const uint32_t topMhz = rawFreq & 0xFFFFu;
                if (fKr == kIOReturnSuccess && topMhz >= 100u && topMhz <= 4000u) {
                    const uint32_t param = (PPCLK::UCLK << 16) | topMhz;
                    if (smu_send_msg_with_param(dev, PPSMC::SetHardMinByFreq, param, nullptr) !=
                        kIOReturnSuccess) {
                        (void)smu_send_msg_with_param(dev, PPSMC::SetSoftMinByFreq, param, nullptr);
                    }
                }
            }
        }
    }

    __atomic_store_n(&dev.smuUclkUnpinned, false, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

kern_return_t
smu_teardown_unclamp_gfxclk(const DeviceContext &dev, SMUContext &smu) {
    if (!dev.smuOnline || dev.graphicsPowerQuarantined() ||
        smu.sleepPending || smu.wakeUnverified) {
        return kIOReturnNotReady;
    }

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    const kern_return_t r1 = smu_send_msg_with_param(
        dev, PPSMC::SetSoftMaxByFreq, (PPCLK::GFXCLK << 16) | 0xFFFFu, nullptr);
    const kern_return_t r2 = smu_send_msg_with_param(
        dev, PPSMC::SetSoftMinByFreq, (PPCLK::GFXCLK << 16) | 0u, nullptr);

    smu.idleDpm.currentState    = rdna4pwr::IdleDpmGovernor::kStateAuto;
    smu.idleDpm.lowProbePending = false;
    return (r1 != kIOReturnSuccess) ? r1 : r2;
}

//============================================================

kern_return_t
smu_set_uclk_hard_min(const DeviceContext &dev, uint32_t mhz) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    if (!dev.smuOnline) return kIOReturnNotReady;

    const kern_return_t drainKr = uclk_wait_pending_reply(dev);
    if (drainKr != kIOReturnSuccess) return drainKr;

    if (mhz == 0u) {
        const kern_return_t softKr = smu_send_msg_with_param(
            dev, PPSMC::SetSoftMinByFreq, (PPCLK::UCLK << 16) | 0u, nullptr);
        if (softKr != kIOReturnSuccess) return softKr;
        const kern_return_t hardKr = smu_send_msg_with_param(
            dev, PPSMC::SetHardMinByFreq, (PPCLK::UCLK << 16) | 0u, nullptr);
        if (hardKr == kIOReturnSuccess) {
            __atomic_store_n(&dev.smuUclkUnpinned, true, __ATOMIC_RELEASE);
        }
        return hardKr;
    }

    const kern_return_t setKr = smu_send_msg_with_param(
        dev, PPSMC::SetHardMinByFreq, (PPCLK::UCLK << 16) | (mhz & 0xFFFFu), nullptr);
    if (setKr == kIOReturnSuccess) {
        __atomic_store_n(&dev.smuUclkUnpinned, false, __ATOMIC_RELEASE);
    }
    return setKr;
}

kern_return_t
smu_pin_uclk_top(const DeviceContext &dev, uint32_t *outMhz) {
    if (outMhz) *outMhz = 0u;

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    if (!dev.smuOnline) return kIOReturnNotReady;

    const kern_return_t drainKr = uclk_wait_pending_reply(dev);
    if (drainKr != kIOReturnSuccess) return drainKr;

    uint32_t rawCount = 0u;
    const kern_return_t cKr = smu_send_msg_with_param(
        dev, PPSMC::GetDpmFreqByIndex, (PPCLK::UCLK << 16) | 0xFFu, &rawCount);
    if (cKr != kIOReturnSuccess) return cKr;

    const bool fine = (rawCount & 0x80000000u) != 0u;
    const uint32_t count = fine ? 2u : (rawCount & 0xFFu);
    if (count == 0u || count > 16u) return kIOReturnError;

    uint32_t rawFreq = 0u;
    const kern_return_t fKr = smu_send_msg_with_param(
        dev, PPSMC::GetDpmFreqByIndex, (PPCLK::UCLK << 16) | (count - 1u), &rawFreq);
    if (fKr != kIOReturnSuccess) return fKr;

    const uint32_t topMhz = rawFreq & 0xFFFFu;
    if (topMhz < 100u || topMhz > 4000u) return kIOReturnError;

    const kern_return_t pKr = smu_send_msg_with_param(
        dev, PPSMC::SetHardMinByFreq, (PPCLK::UCLK << 16) | topMhz, nullptr);
    if (pKr != kIOReturnSuccess) return pKr;

    __atomic_store_n(&dev.smuUclkUnpinned, false, __ATOMIC_RELEASE);
    if (outMhz) *outMhz = topMhz;
    return kIOReturnSuccess;
}

bool smu_display_wake_pin_allowed(const SMUContext &smu) {
    return !smu.shutdownSeen && smu.displayWakePhase == 3u && smu.displayWakeDev != nullptr;
}

kern_return_t smu_repin_uclk_after_wake(const DeviceContext &dev, SMUContext &smu,
                                        uint32_t expectedSmuVersion) {
    if (!smu_display_wake_pin_allowed(smu) || smu.displayWakeDev != &dev) {
        return kIOReturnNotPermitted;
    }
    if (!dev.smuOnline || expectedSmuVersion == 0u || dev.smuDriverIfVersion == 0u) {
        return kIOReturnNotReady;
    }

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    const kern_return_t drainKr = uclk_wait_pending_reply(dev);
    if (drainKr != kIOReturnSuccess) return drainKr;

    uint32_t echo = 0u;
    const kern_return_t tKr = smu_test_message(dev, &echo);
    if (tKr != kIOReturnSuccess) return tKr;

    uint32_t liveVer = 0u;
    const kern_return_t vKr = smu_get_version(dev, &liveVer);
    if (vKr != kIOReturnSuccess || liveVer != expectedSmuVersion) {
        return (vKr != kIOReturnSuccess) ? vKr : kIOReturnError;
    }

    uint32_t liveIf = 0u;
    const kern_return_t iKr = smu_get_driver_if_version(dev, &liveIf);
    if (iKr != kIOReturnSuccess || liveIf != dev.smuDriverIfVersion) {
        return (iKr != kIOReturnSuccess) ? iKr : kIOReturnError;
    }

    uint32_t topMhz = 0u;
    if (!query_dpm_top_mhz_locked(dev, PPCLK::UCLK, topMhz) || topMhz > 4000u) {
        return kIOReturnError;
    }

    const kern_return_t repinKr = smu_send_msg_with_param(
        dev, PPSMC::SetHardMinByFreq, (PPCLK::UCLK << 16) | topMhz, nullptr);
    if (repinKr == kIOReturnSuccess) {
        __atomic_store_n(&dev.smuUclkUnpinned, false, __ATOMIC_RELEASE);
    }
    return repinKr;
}

kern_return_t smu_hw_init(DeviceContext &dev, SMUContext &smu, uint64_t driverTableMc) {
    smu_invalidate_metrics_cache(dev);

    uint32_t echo = 0u;
    const kern_return_t tKr = smu_test_message(dev, &echo);
    if (tKr != kIOReturnSuccess) {
        SMU_LOG("hw_init: TestMessage failed (kr=0x%x)", (unsigned)tKr);
        return tKr;
    }

    (void)smu_get_version(dev, &smu.smuVersion);
    if (smu_get_driver_if_version(dev, &smu.driverIfVersion) == kIOReturnSuccess) {
        dev.smuDriverIfVersion = smu.driverIfVersion;
        if (smu.driverIfVersion != 0u) {
            __atomic_store_n(&dev.smuMetricsIfVersion, smu.driverIfVersion, __ATOMIC_RELEASE);
        }
    }

    const uint64_t tableMc = (driverTableMc != 0ull) ? driverTableMc : smu_driver_table_mc(dev);
    smu.driverTableMc = tableMc;
    if (tableMc != 0ull) {
        smu_set_driver_table(dev, tableMc, nullptr, kSMUDriverTableSize);
    }

    const kern_return_t sKr = smu_smc_hw_setup(dev, smu.driverTableMc);
    if (sKr != kIOReturnSuccess) return sKr;
    smu_df_cstate_on_hw_reset();

    smu.initialized = true;
    smu.dpmEnabled  = true;
    SMU_LOG("hw_init: SMU ver=0x%08x driver_if=0x%x", smu.smuVersion, smu.driverIfVersion);
    return kIOReturnSuccess;
}

// ---- S3 / Mode-1 Reset / Runtime PM BACO-BAMACO ----

kern_return_t smu_prepare_mp1_for_unload(const DeviceContext &dev) {
    smu_invalidate_metrics_cache(dev);
    smu_df_cstate_on_hw_reset();
    if (!dev.smuOnline) return kIOReturnNotReady;
    return smu_send_msg_with_param(dev, PPSMC::PrepareMp1ForUnload, 0u, nullptr);
}

kern_return_t smu_mode1_reset(const DeviceContext &dev) {
    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;
    smu_invalidate_metrics_cache(dev);
    smu_df_cstate_on_hw_reset();
    if (pcie_link_lost(dev)) {
        SMU_LOG("mode1_reset: PCIe link lost — aborting reset write");
        return kIOReturnNotAttached;
    }
    if (!dev.ip.isResolved(IPBlock::MP1, 1)) {
        SMU_LOG("mode1_reset: MP1 BASE_IDX 1 unresolved");
        return kIOReturnNotReady;
    }

    const uint32_t regMsg   = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1, MP1Regs::C2PMSG_75);
    const uint32_t regParam = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1, MP1Regs::C2PMSG_53);
    const uint32_t regResp  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::MP1, 1, MP1Regs::C2PMSG_54);
    if (!smu_reg_mapped(dev, regParam) || !smu_reg_mapped(dev, regResp) ||
        !smu_reg_mapped(dev, regMsg)) {
        return kIOReturnNoDevice;
    }

    SMU_LOG("mode1_reset: issuing DebugSMC::Mode1Reset (0x%x)", DebugSMC::Mode1Reset);
    WREG32(dev, regResp,  0u);
    WREG32(dev, regParam, 0u);
    WREG32(dev, regMsg,   DebugSMC::Mode1Reset);

    gPpsmcPending    = false;
    gPpsmcPendingDev = nullptr;

    // Fabric teardown invalidates MMIO reads during Mode-1 reset; wait without polling.
    IOSleep(1000);
    return kIOReturnSuccess;
}

kern_return_t smu_read_platform_caps(const DeviceContext &dev, uint32_t *outCaps) {
    if (!outCaps) return kIOReturnBadArgument;
    *outCaps = 0u;
    if (!dev.smuOnline) return kIOReturnNotReady;

    SmuSeq seq;
    if (!seq.held) return kIOReturnNoResources;

    const uint64_t mc = smu_driver_table_mc(dev);
    if (mc == 0ull) return kIOReturnNotReady;

    __atomic_store_n(&dev.smuDriverDramAddrMc, 0ull, __ATOMIC_RELEASE);
    const kern_return_t hiKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrHigh, static_cast<uint32_t>(mc >> 32), nullptr);
    if (hiKr != kIOReturnSuccess) return hiKr;
    const kern_return_t loKr = smu_send_msg_with_param(
        dev, PPSMC::SetDriverDramAddrLow, static_cast<uint32_t>(mc & 0xFFFFFFFFull), nullptr);
    if (loKr != kIOReturnSuccess) return loKr;
    __atomic_store_n(&dev.smuDriverDramAddrMc, mc, __ATOMIC_RELEASE);

    const kern_return_t trKr = smu_send_msg_with_param(
        dev, PPSMC::TransferTableSmu2Dram, SMUTable::COMBO_PPTABLE, nullptr);
    if (trKr != kIOReturnSuccess) return trKr;

    uint8_t hdr[garnets3::kPptableMinHeaderBytes] = {};
    const uint64_t slotOff = dev.vramBase + kSMUDriverTableVRAMOffset;
    const bool useVramSlot = (dev.vramMcBase != 0ull && dev.vramLimit != 0ull &&
                              slotOff + kSMUDriverTableSize <= dev.vramLimit &&
                              mc == dev.vramMC(slotOff));
    if (useVramSlot) {
        for (uint32_t i = 0u; i < garnets3::kPptableMinHeaderBytes / 4u; ++i) {
            const uint32_t w = RVRAM32_via_mm(dev, slotOff + static_cast<uint64_t>(i) * 4ull);
            hdr[i * 4u + 0u] = static_cast<uint8_t>(w & 0xFFu);
            hdr[i * 4u + 1u] = static_cast<uint8_t>((w >> 8) & 0xFFu);
            hdr[i * 4u + 2u] = static_cast<uint8_t>((w >> 16) & 0xFFu);
            hdr[i * 4u + 3u] = static_cast<uint8_t>((w >> 24) & 0xFFu);
        }
    } else {
        size_t tblSize = 0u;
        void *cpu = smu_driver_table_cpu(dev, &tblSize);
        if (!cpu || tblSize < sizeof(hdr)) return kIOReturnNotReady;
        memcpy(hdr, cpu, sizeof(hdr));
    }

    uint32_t caps = 0u;
    if (!garnets3::parse_pptable_platform_caps(hdr, sizeof(hdr), &caps)) {
        return kIOReturnError;
    }
    *outCaps = caps;
    return kIOReturnSuccess;
}

kern_return_t smu_baco_audio_d3_pme(const DeviceContext &dev) {
    if (!dev.smuOnline) return kIOReturnNotReady;
    return smu_send_msg_with_param(dev, PPSMC::BacoAudioD3PME, 0u, nullptr);
}

kern_return_t smu_baco_enter(const DeviceContext &dev, bool isBamaco, bool useArmD3) {
    smu_invalidate_metrics_cache(dev);
    if (!dev.smuOnline) return kIOReturnNotReady;
    const uint32_t seqParam = isBamaco ? D3HotSeq::Bamaco : D3HotSeq::Baco;
    const uint32_t msg = useArmD3 ? PPSMC::ArmD3 : PPSMC::EnterBaco;
    return smu_send_msg_with_param(dev, msg, seqParam, nullptr);
}

kern_return_t smu_baco_exit(const DeviceContext &dev, bool usedArmD3) {
    smu_invalidate_metrics_cache(dev);
    if (!dev.smuOnline) return kIOReturnNotReady;
    if (usedArmD3) {
        IOSleep(10);
        return smu_send_msg_with_param(dev, PPSMC::ArmD3, D3HotSeq::Ulps, nullptr);
    }
    return smu_send_msg(dev, PPSMC::ExitBaco);
}

} // namespace amdgpu
