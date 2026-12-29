// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_hdcp_hw.cpp: DCN 4.01 HDCP 1.4 / 2.3 live hardware runtime controller.
//
// Bridges rdna4hdcp::HdcpSession to DCN DP AUX, HDMI DC_I2C, and AMD PSP
// v14.0.2 (Navi 44) / v14.0.3 (Navi 48) DTM + HDCP Trusted Applications.
// Strictly fail-closed: never claims authentication or enables encryption
// unless both PSP TAs loaded, invoked, and succeeded AND sink verification passed.

#include "dcn41_hdcp_hw.hpp"

#ifdef KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "../GarnetDriver.hpp"
#include "../amd/amdgpu_log.h"
#include "../amd/amdgpu_psp.h"
#include "../amd/amdgpu_regs.h"
#include "../amd/native_s1c.h"
#include "dcn41_i2c_aux_xfer.hpp"
#include "dcn_internal.hpp"
#endif

namespace garnet {
namespace dcn {
namespace {

constexpr uint32_t kDefaultAuthMaxSteps    = 512u;
constexpr uint32_t kAuthMaxWallBudgetMs    = 8000u;
constexpr uint32_t kAuthPollStepSleepMs    = 10u;
constexpr uint32_t kAuthLcPollSleepMs      = 2u;
constexpr uint32_t kAuthMaxSingleSleepMs   = 25u;
constexpr uint64_t kHostSynthDtmShmemMc    = 0x10000000ull;
constexpr uint64_t kHostSynthHdcpShmemMc   = 0x10010000ull;
#ifdef KERNEL
constexpr uint32_t kAuthDrainMaxIters      = 2000u;
#endif

// Compute bounded wait interval (ms) when rdna4hdcp::step() is waiting on a sink
// computation or spec settle delay. Keeps sleep intervals short (<= 25 ms) so
// HPD unplug, modeset, DPMS blank, or S3 suspend interrupts promptly when lock is dropped.
uint32_t compute_auth_sleep_ms(const rdna4hdcp::HdcpSession &s, uint64_t nowMs) {
    if (s.substep == rdna4hdcp::AuthSubstep::Hdcp2WaitEncDelay) {
        if (nowMs >= s.enc_ready_ms) return 0u;
        const uint64_t rem = s.enc_ready_ms - nowMs;
        return (rem > kAuthMaxSingleSleepMs) ? kAuthMaxSingleSleepMs : static_cast<uint32_t>(rem);
    }
    if (s.substep == rdna4hdcp::AuthSubstep::Hdcp14WaitR0) {
        if (nowMs >= s.r0_ready_ms) return 0u;
        const uint64_t rem = s.r0_ready_ms - nowMs;
        return (rem > kAuthMaxSingleSleepMs) ? kAuthMaxSingleSleepMs : static_cast<uint32_t>(rem);
    }
    if (s.substep == rdna4hdcp::AuthSubstep::Hdcp2WaitLPrime) {
        if (s.deadline_ms > nowMs) {
            const uint64_t rem = s.deadline_ms - nowMs;
            return (rem < kAuthLcPollSleepMs) ? static_cast<uint32_t>(rem) : kAuthLcPollSleepMs;
        }
        return 0u;
    }
    switch (s.substep) {
    case rdna4hdcp::AuthSubstep::Hdcp2WaitCert:
    case rdna4hdcp::AuthSubstep::Hdcp2WaitHPrime:
    case rdna4hdcp::AuthSubstep::Hdcp2WaitPairing:
    case rdna4hdcp::AuthSubstep::Hdcp2WaitRepeaterReady:
    case rdna4hdcp::AuthSubstep::Hdcp2WaitMPrime:
    case rdna4hdcp::AuthSubstep::Hdcp14WaitRepeaterReady: {
        if (s.deadline_ms > nowMs) {
            const uint64_t rem = s.deadline_ms - nowMs;
            return (rem < kAuthPollStepSleepMs) ? static_cast<uint32_t>(rem) : kAuthPollStepSleepMs;
        }
        return 0u;
    }
    default:
        return 0u;
    }
}

bool state_is_in_progress(rdna4hdcp::HdcpState st) {
    switch (st) {
    case rdna4hdcp::HdcpState::CapProbe:
    case rdna4hdcp::HdcpState::Auth23:
    case rdna4hdcp::HdcpState::LocalityCheck:
    case rdna4hdcp::HdcpState::RepeaterTopology:
    case rdna4hdcp::HdcpState::FallbackAuth14:
    case rdna4hdcp::HdcpState::Reauth:
        return true;
    default:
        return false;
    }
}

// Static storage for singleton: zero static C++ destructor (-fno-c++-static-destructors safe).
alignas(DisplayHdcpController) uint8_t gSharedHdcpStorage[sizeof(DisplayHdcpController)] {};
volatile uint32_t gSharedHdcpInited = 0u;

} // namespace

void DisplayHdcpController::initDefaultsInPlace() {
    memset(this, 0, sizeof(*this));
    fBootPolicyEnabled = true;
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        fHeads[h].timeouts         = rdna4hdcp::HdcpTimeouts {};
        fHeads[h].session.timeouts = rdna4hdcp::HdcpTimeouts {};
    }
}

DisplayHdcpController &sharedDisplayHdcpController() {
    if (__atomic_load_n(&gSharedHdcpInited, __ATOMIC_ACQUIRE) == 0u) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&gSharedHdcpInited, &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            auto *ctrl = reinterpret_cast<DisplayHdcpController *>(gSharedHdcpStorage);
            ctrl->initDefaultsInPlace();
            __atomic_store_n(&gSharedHdcpInited, 2u, __ATOMIC_RELEASE);
        } else {
            while (__atomic_load_n(&gSharedHdcpInited, __ATOMIC_ACQUIRE) != 2u) {
            }
        }
    }
    return *reinterpret_cast<DisplayHdcpController *>(gSharedHdcpStorage);
}

void DisplayHdcpController::lock() const {
#ifdef KERNEL
    IOLock *lk = __atomic_load_n(&fLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        IOLock *fresh = IOLockAlloc();
        if (fresh) {
            IOLock *expected = nullptr;
            if (__atomic_compare_exchange_n(&fLock, &expected, fresh, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                lk = fresh;
            } else {
                IOLockFree(fresh);
                lk = expected;
            }
        }
    }
    if (lk) IOLockLock(lk);
#endif
}

void DisplayHdcpController::unlock() const {
#ifdef KERNEL
    IOLock *lk = __atomic_load_n(&fLock, __ATOMIC_ACQUIRE);
    if (lk) IOLockUnlock(lk);
#endif
}

bool DisplayHdcpController::hasCustomOpsLocked() const {
    return fOps.pspTaLoad != nullptr || fOps.pspTaInvoke != nullptr ||
           fOps.dpcdRead != nullptr || fOps.i2cRead != nullptr;
}

uint64_t DisplayHdcpController::nowMsLocked() const {
    if (fOps.nowMs) {
        return fOps.nowMs(fOps.ctx);
    }
#ifdef KERNEL
    return rdna4dcn::now_ns() / 1000000ull;
#else
    return 0ull;
#endif
}

void DisplayHdcpController::sleepMsUnlocked(uint32_t ms) const {
    if (ms == 0u) return;
    if (fOps.sleepMs) {
        fOps.sleepMs(fOps.ctx, ms);
        return;
    }
#ifdef KERNEL
    IOSleep(ms);
#endif
}

// ---- Transport Dispatchers ----

bool DisplayHdcpController::hwDpcdReadLocked(uint32_t head, uint32_t addr, uint8_t *buf, uint32_t len) {
    if (head >= hdcp_hw::kMaxHeads || !buf || len == 0u) return false;
    const HeadSlot &slot = fHeads[head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown || !fBootPolicyEnabled) {
        return false;
    }
    if (fOps.dpcdRead) {
        return fOps.dpcdRead(fOps.ctx, slot.binding, addr, buf, len);
    }
#ifdef KERNEL
    rdna4dcn::DdcBusTarget target {};
    target.isDp      = true;
    target.auxInst   = static_cast<uint8_t>(slot.binding.aux_or_ddc);
    target.hpdInst   = static_cast<uint8_t>(slot.binding.hpd);
    target.mstActive = false;
    return rdna4dcn::hdcp_dpcd_read(target, addr, buf, len);
#else
    return false;
#endif
}

bool DisplayHdcpController::hwDpcdWriteLocked(uint32_t head, uint32_t addr, const uint8_t *buf, uint32_t len) {
    if (head >= hdcp_hw::kMaxHeads || !buf || len == 0u) return false;
    const HeadSlot &slot = fHeads[head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown || !fBootPolicyEnabled) {
        return false;
    }
    if (fOps.dpcdWrite) {
        return fOps.dpcdWrite(fOps.ctx, slot.binding, addr, buf, len);
    }
#ifdef KERNEL
    rdna4dcn::DdcBusTarget target {};
    target.isDp      = true;
    target.auxInst   = static_cast<uint8_t>(slot.binding.aux_or_ddc);
    target.hpdInst   = static_cast<uint8_t>(slot.binding.hpd);
    target.mstActive = false;
    return rdna4dcn::hdcp_dpcd_write(target, addr, buf, len);
#else
    return false;
#endif
}

bool DisplayHdcpController::hwI2cReadLocked(uint32_t head, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len) {
    if (head >= hdcp_hw::kMaxHeads || !buf || len == 0u) return false;
    const HeadSlot &slot = fHeads[head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown || !fBootPolicyEnabled) {
        return false;
    }
    if (fOps.i2cRead) {
        return fOps.i2cRead(fOps.ctx, slot.binding, addr7, offset, buf, len);
    }
#ifdef KERNEL
    return rdna4dcn::hdcp_i2c_read(static_cast<uint8_t>(slot.binding.aux_or_ddc), addr7, offset, buf, len);
#else
    return false;
#endif
}

bool DisplayHdcpController::hwI2cWriteLocked(uint32_t head, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len) {
    if (head >= hdcp_hw::kMaxHeads || !buf || len == 0u) return false;
    const HeadSlot &slot = fHeads[head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown || !fBootPolicyEnabled) {
        return false;
    }
    if (fOps.i2cWrite) {
        return fOps.i2cWrite(fOps.ctx, slot.binding, addr7, offset, buf, len);
    }
#ifdef KERNEL
    return rdna4dcn::hdcp_i2c_write(static_cast<uint8_t>(slot.binding.aux_or_ddc), addr7, offset, buf, len);
#else
    return false;
#endif
}

// ---- PSP TA Shared Memory & Lifecycle ----

bool DisplayHdcpController::ensureTaShmemLocked() {
    if (fShmemAllocated) return true;

    if (fOps.shmemWrite && fOps.shmemRead) {
        fDtmShmemMc       = kHostSynthDtmShmemMc;
        fHdcpShmemMc      = kHostSynthHdcpShmemMc;
        fDtmShmemVramOff  = 0ull;
        fHdcpShmemVramOff = 0ull;
        fShmemAllocated   = true;
        zeroAllShmemLocked();
        return true;
    }

#ifdef KERNEL
    if (!fDriver) return false;
    amdgpu::BringupContext *bc = fDriver->bringupContext();
    amdgpu::DeviceContext *dev = fDriver->deviceContext();
    if (!bc || !dev || !dev->bar0 || !bc->gmc.vram_alloc.is_inited()) {
        return false;
    }

    amdgpu::VRAMAllocation dtmAlloc {};
    if (!amdgpu::n1c_vram_alloc_excl(*bc, amdgpu::psp_ta::kTaDtmSharedMemBytes,
                                     amdgpu::psp_ta::kTaBufAlignBytes, &dtmAlloc)) {
        return false;
    }
    if (dtmAlloc.gpu_va < bc->gmc.vram_start) {
        amdgpu::n1c_vram_free_excl(*bc, dtmAlloc);
        return false;
    }
    const uint64_t dtmOff = dtmAlloc.gpu_va - bc->gmc.vram_start;
    if (!amdgpu::bar0_range_ok(*dev, dtmOff, amdgpu::psp_ta::kTaDtmSharedMemBytes) ||
        amdgpu::psp_ta::validate_shmem_for_ta(amdgpu::psp_ta::TaFwType::Dtm,
                                              dtmAlloc.gpu_va,
                                              amdgpu::psp_ta::kTaDtmSharedMemBytes) != amdgpu::psp_ta::TaStatus::Ok) {
        amdgpu::n1c_vram_free_excl(*bc, dtmAlloc);
        return false;
    }

    amdgpu::VRAMAllocation hdcpAlloc {};
    if (!amdgpu::n1c_vram_alloc_excl(*bc, amdgpu::psp_ta::kTaHdcpSharedMemBytes,
                                     amdgpu::psp_ta::kTaBufAlignBytes, &hdcpAlloc)) {
        amdgpu::n1c_vram_free_excl(*bc, dtmAlloc);
        return false;
    }
    if (hdcpAlloc.gpu_va < bc->gmc.vram_start) {
        amdgpu::n1c_vram_free_excl(*bc, hdcpAlloc);
        amdgpu::n1c_vram_free_excl(*bc, dtmAlloc);
        return false;
    }
    const uint64_t hdcpOff = hdcpAlloc.gpu_va - bc->gmc.vram_start;
    if (!amdgpu::bar0_range_ok(*dev, hdcpOff, amdgpu::psp_ta::kTaHdcpSharedMemBytes) ||
        amdgpu::psp_ta::validate_shmem_for_ta(amdgpu::psp_ta::TaFwType::Hdcp,
                                              hdcpAlloc.gpu_va,
                                              amdgpu::psp_ta::kTaHdcpSharedMemBytes) != amdgpu::psp_ta::TaStatus::Ok) {
        amdgpu::n1c_vram_free_excl(*bc, hdcpAlloc);
        amdgpu::n1c_vram_free_excl(*bc, dtmAlloc);
        return false;
    }

    fDtmVramAlloc     = dtmAlloc;
    fHdcpVramAlloc    = hdcpAlloc;
    fDtmShmemMc       = dtmAlloc.gpu_va;
    fDtmShmemVramOff  = dtmOff;
    fHdcpShmemMc      = hdcpAlloc.gpu_va;
    fHdcpShmemVramOff = hdcpOff;
    fShmemAllocated   = true;
    zeroAllShmemLocked();
    return true;
#else
    return false;
#endif
}

void DisplayHdcpController::zeroAllShmemLocked() {
    hdcp_hw::secure_zero(&fDtmScratch, sizeof(fDtmScratch));
    hdcp_hw::secure_zero(&fHdcpScratch, sizeof(fHdcpScratch));
    if (!fShmemAllocated) return;

    if (fOps.shmemZero) {
        fOps.shmemZero(fOps.ctx, amdgpu::psp_ta::TaFwType::Hdcp);
        fOps.shmemZero(fOps.ctx, amdgpu::psp_ta::TaFwType::Dtm);
        return;
    }

#ifdef KERNEL
    if (fDriver && !fDriver->s3SuspendedOrQuarantined()) {
        amdgpu::DeviceContext *dev = fDriver->deviceContext();
        if (dev && dev->bar0) {
            if (amdgpu::bar0_range_ok(*dev, fHdcpShmemVramOff, amdgpu::psp_ta::kTaHdcpSharedMemBytes)) {
                amdgpu::bar0_memset_vram(*dev, fHdcpShmemVramOff, 0u, amdgpu::psp_ta::kTaHdcpSharedMemBytes);
            }
            if (amdgpu::bar0_range_ok(*dev, fDtmShmemVramOff, amdgpu::psp_ta::kTaDtmSharedMemBytes)) {
                amdgpu::bar0_memset_vram(*dev, fDtmShmemVramOff, 0u, amdgpu::psp_ta::kTaDtmSharedMemBytes);
            }
            amdgpu::amdgpu_hdp_flush(*dev);
        }
    }
#endif
}

void DisplayHdcpController::releaseTaShmemLocked() {
    zeroAllShmemLocked();
    if (!fShmemAllocated) return;

#ifdef KERNEL
    if (!fOps.shmemWrite && fDriver) {
        amdgpu::BringupContext *bc = fDriver->bringupContext();
        if (bc && bc->gmc.vram_alloc.is_inited()) {
            if (fHdcpVramAlloc.size != 0ull) {
                amdgpu::n1c_vram_free_excl(*bc, fHdcpVramAlloc);
            }
            if (fDtmVramAlloc.size != 0ull) {
                amdgpu::n1c_vram_free_excl(*bc, fDtmVramAlloc);
            }
        }
        fDtmVramAlloc  = {};
        fHdcpVramAlloc = {};
    }
#endif
    fDtmShmemMc       = 0ull;
    fDtmShmemVramOff  = 0ull;
    fHdcpShmemMc      = 0ull;
    fHdcpShmemVramOff = 0ull;
    fShmemAllocated   = false;
}

bool DisplayHdcpController::pspTaReadyLocked() const {
    if (!fBootPolicyEnabled || fSuspended || fShuttingDown) return false;
    if (!fDtmTaLoaded || !fHdcpTaLoaded) return false;
    if (fOps.pspTaReady) {
        return fOps.pspTaReady(fOps.ctx);
    }
#ifdef KERNEL
    if (!fDriver || fDriver->s3SuspendedOrQuarantined()) return false;
    const amdgpu::BringupContext *bc = fDriver->bringupContext();
    if (!bc) return false;
    return bc->psp.sosAlive && bc->psp.ringCreated && bc->psp.tmrSetUp &&
           !bc->psp.hdcpDisabledByKillSwitch &&
           bc->psp.taSessions.hdcp_and_dtm_ready();
#else
    return false;
#endif
}

bool DisplayHdcpController::ensureTasLoadedLocked() {
    if (!fBootPolicyEnabled || fSuspended || fShuttingDown) return false;
    if (pspTaReadyLocked()) return true;
    if (fTaInitFailCount >= kMaxTaInitFailures) return false;

    // Reset cached flags before a fresh load attempt so partial states never masquerade as ready.
    fDtmTaLoaded  = false;
    fHdcpTaLoaded = false;

    if (!ensureTaShmemLocked()) {
        return false;
    }

    if (fOps.pspTaLoad) {
        uint32_t dtmSid = 0u, dtmStatus = 0u;
        if (!fOps.pspTaLoad(fOps.ctx, amdgpu::psp_ta::TaFwType::Dtm,
                            fDtmShmemMc, amdgpu::psp_ta::kTaDtmSharedMemBytes,
                            &dtmSid, &dtmStatus) ||
            dtmSid == 0u || dtmStatus != 0u) {
            return false;
        }
        fDtmTaLoaded = true;

        uint32_t hdcpSid = 0u, hdcpStatus = 0u;
        if (!fOps.pspTaLoad(fOps.ctx, amdgpu::psp_ta::TaFwType::Hdcp,
                            fHdcpShmemMc, amdgpu::psp_ta::kTaHdcpSharedMemBytes,
                            &hdcpSid, &hdcpStatus) ||
            hdcpSid == 0u || hdcpStatus != 0u) {
            if (fOps.pspTaUnload) {
                (void)fOps.pspTaUnload(fOps.ctx, amdgpu::psp_ta::TaFwType::Dtm);
            }
            fDtmTaLoaded = false;
            return false;
        }
        fHdcpTaLoaded = true;

        hdcp_hw::fill_hdcp_initialize(fHdcpScratch);
        if (!invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Initialize) ||
            !hdcp_hw::validate_hdcp_status(fHdcpScratch)) {
            ++fTaInitFailCount;
            unloadTasLocked(/*invokeDestroyAll=*/false);
            return false;
        }
        fTaInitFailCount = 0u;
        return pspTaReadyLocked();
    }

#ifdef KERNEL
    if (!fDriver || fDriver->s3SuspendedOrQuarantined()) return false;
    amdgpu::BringupContext *bc = fDriver->bringupContext();
    amdgpu::DeviceContext *dev = fDriver->deviceContext();
    if (!bc || !dev) return false;
    if (!bc->psp.sosAlive || !bc->psp.ringCreated || !bc->psp.tmrSetUp ||
        bc->psp.hdcpDisabledByKillSwitch) {
        return false;
    }
    if (!bc->psp.ta_fw_blob || bc->psp.ta_fw_blob_size == 0ull) {
        return false;
    }

    // Ensure PSP ASD TA (AMD Security Driver) is loaded before DTM/HDCP TAs.
    // On PSP 14.0.x, HDCP TA INITIALIZE returns TEE_ERROR_GENERIC (0xFFFF0000) without ASD.
    if (!bc->psp.asd.loaded) {
        const kern_return_t asdKr = amdgpu::psp_asd_initialize(*dev, bc->psp);
        if (asdKr != kIOReturnSuccess) {
            RDNA4LOG("hdcp: PSP ASD TA load failed (kr=0x%x resp=0x%x)",
                     static_cast<unsigned>(asdKr), bc->psp.asd.resp_status);
        }
    }

    // Load DTM first (HDCP sessions depend on DTM topology table).
    if (!bc->psp.taSessions.is_loaded(amdgpu::psp_ta::TaFwType::Dtm)) {
        uint32_t dtmSid = amdgpu::psp_ta::kInvalidTaSessionId, dtmResp = 0u;
        const kern_return_t kr = amdgpu::psp_ta_load(
            *dev, bc->psp, amdgpu::psp_ta::TaFwType::Dtm,
            nullptr, 0ull, fDtmShmemMc, amdgpu::psp_ta::kTaDtmSharedMemBytes,
            &dtmSid, &dtmResp);
        if (kr != kIOReturnSuccess || dtmSid == amdgpu::psp_ta::kInvalidTaSessionId) {
            RDNA4LOG("hdcp: PSP DTM TA load failed (kr=0x%x resp=0x%x)",
                     static_cast<unsigned>(kr), dtmResp);
            return false;
        }
    }
    fDtmTaLoaded = true;

    // Load HDCP second.
    if (!bc->psp.taSessions.is_loaded(amdgpu::psp_ta::TaFwType::Hdcp)) {
        uint32_t hdcpSid = amdgpu::psp_ta::kInvalidTaSessionId, hdcpResp = 0u;
        const kern_return_t kr = amdgpu::psp_ta_load(
            *dev, bc->psp, amdgpu::psp_ta::TaFwType::Hdcp,
            nullptr, 0ull, fHdcpShmemMc, amdgpu::psp_ta::kTaHdcpSharedMemBytes,
            &hdcpSid, &hdcpResp);
        if (kr != kIOReturnSuccess || hdcpSid == amdgpu::psp_ta::kInvalidTaSessionId) {
            RDNA4LOG("hdcp: PSP HDCP TA load failed (kr=0x%x resp=0x%x) — unloading DTM",
                     static_cast<unsigned>(kr), hdcpResp);
            (void)amdgpu::psp_ta_unload(*dev, bc->psp, amdgpu::psp_ta::TaFwType::Dtm, nullptr);
            fDtmTaLoaded = false;
            return false;
        }
    }
    fHdcpTaLoaded = true;

    // Initialize HDCP TA internal state before accepting any display session.
    hdcp_hw::fill_hdcp_initialize(fHdcpScratch);
    if (!invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Initialize) ||
        !hdcp_hw::validate_hdcp_status(fHdcpScratch)) {
        ++fTaInitFailCount;
        RDNA4LOG("hdcp: PSP HDCP TA INITIALIZE failed (status=0x%x attempt=%u/%u) — unloading TAs",
                 fHdcpScratch.hdcp_status, fTaInitFailCount, kMaxTaInitFailures);
        unloadTasLocked(/*invokeDestroyAll=*/false);
        return false;
    }
    fTaInitFailCount = 0u;
    RDNA4LOG("hdcp: PSP DTM + HDCP TAs loaded and initialized");
    return pspTaReadyLocked();
#else
    return false;
#endif
}

void DisplayHdcpController::unloadTasLocked(bool invokeDestroyAll) {
    if (invokeDestroyAll && fHdcpTaLoaded && !fSuspended) {
        hdcp_hw::fill_hdcp_destroy_all_sessions(fHdcpScratch);
        (void)invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::HdcpDestroyAllSessions);
    }

    zeroAllShmemLocked();

    if (fOps.pspTaUnloadAll) {
        if (fHdcpTaLoaded || fDtmTaLoaded) {
            (void)fOps.pspTaUnloadAll(fOps.ctx);
        }
    } else if (fOps.pspTaUnload) {
        // Strict teardown order: HDCP must unload before DTM.
        if (fHdcpTaLoaded) (void)fOps.pspTaUnload(fOps.ctx, amdgpu::psp_ta::TaFwType::Hdcp);
        if (fDtmTaLoaded)  (void)fOps.pspTaUnload(fOps.ctx, amdgpu::psp_ta::TaFwType::Dtm);
    }
#ifdef KERNEL
    else if (fDriver) {
        amdgpu::BringupContext *bc = fDriver->bringupContext();
        amdgpu::DeviceContext *dev = fDriver->deviceContext();
        if (bc && dev && bc->psp.taSessions.has_active_sessions()) {
            // Unloads HDCP strictly before DTM via TaSessionTable::build_unload_order().
            (void)amdgpu::psp_ta_unload_all(*dev, bc->psp);
        }
    }
#endif

    fHdcpTaLoaded = false;
    fDtmTaLoaded  = false;
}

bool DisplayHdcpController::invokeDtmCmdLocked(uint32_t cmdId) {
    if (!fShmemAllocated || !fDtmTaLoaded) return false;

    if (fOps.shmemWrite && fOps.shmemRead && fOps.pspTaInvoke) {
        if (!fOps.shmemWrite(fOps.ctx, amdgpu::psp_ta::TaFwType::Dtm, &fDtmScratch, sizeof(fDtmScratch))) {
            return false;
        }
        uint32_t respStatus = 0u;
        if (!fOps.pspTaInvoke(fOps.ctx, amdgpu::psp_ta::TaFwType::Dtm, cmdId, &respStatus) ||
            respStatus != 0u) {
            return false;
        }
        return fOps.shmemRead(fOps.ctx, amdgpu::psp_ta::TaFwType::Dtm, &fDtmScratch, sizeof(fDtmScratch));
    }

#ifdef KERNEL
    if (!fDriver || fDriver->s3SuspendedOrQuarantined()) return false;
    amdgpu::BringupContext *bc = fDriver->bringupContext();
    amdgpu::DeviceContext *dev = fDriver->deviceContext();
    if (!bc || !dev || !dev->bar0) return false;
    if (!amdgpu::bar0_range_ok(*dev, fDtmShmemVramOff, sizeof(fDtmScratch))) return false;

    amdgpu::bar0_memcpy_to_vram(*dev, fDtmShmemVramOff, &fDtmScratch, sizeof(fDtmScratch));
    amdgpu::amdgpu_hdp_flush(*dev);

    uint32_t respStatus = 0u;
    const kern_return_t kr = amdgpu::psp_ta_invoke(
        *dev, bc->psp, amdgpu::psp_ta::TaFwType::Dtm, cmdId, nullptr, 0u, &respStatus);
    if (kr != kIOReturnSuccess || respStatus != 0u) {
        return false;
    }

    amdgpu::amdgpu_hdp_invalidate(*dev);
    return amdgpu::bar0_memcpy_from_vram(*dev, fDtmShmemVramOff, &fDtmScratch, sizeof(fDtmScratch));
#else
    return false;
#endif
}

bool DisplayHdcpController::invokeHdcpCmdLocked(uint32_t cmdId) {
    if (!fShmemAllocated || !fHdcpTaLoaded) return false;

    if (fOps.shmemWrite && fOps.shmemRead && fOps.pspTaInvoke) {
        if (!fOps.shmemWrite(fOps.ctx, amdgpu::psp_ta::TaFwType::Hdcp, &fHdcpScratch, sizeof(fHdcpScratch))) {
            return false;
        }
        uint32_t respStatus = 0u;
        if (!fOps.pspTaInvoke(fOps.ctx, amdgpu::psp_ta::TaFwType::Hdcp, cmdId, &respStatus) ||
            respStatus != 0u) {
            return false;
        }
        return fOps.shmemRead(fOps.ctx, amdgpu::psp_ta::TaFwType::Hdcp, &fHdcpScratch, sizeof(fHdcpScratch));
    }

#ifdef KERNEL
    if (!fDriver || fDriver->s3SuspendedOrQuarantined()) return false;
    amdgpu::BringupContext *bc = fDriver->bringupContext();
    amdgpu::DeviceContext *dev = fDriver->deviceContext();
    if (!bc || !dev || !dev->bar0) return false;
    if (!amdgpu::bar0_range_ok(*dev, fHdcpShmemVramOff, sizeof(fHdcpScratch))) return false;

    amdgpu::bar0_memcpy_to_vram(*dev, fHdcpShmemVramOff, &fHdcpScratch, sizeof(fHdcpScratch));
    amdgpu::amdgpu_hdp_flush(*dev);

    uint32_t respStatus = 0u;
    const kern_return_t kr = amdgpu::psp_ta_invoke(
        *dev, bc->psp, amdgpu::psp_ta::TaFwType::Hdcp, cmdId, nullptr, 0u, &respStatus);
    if (kr != kIOReturnSuccess || respStatus != 0u) {
        return false;
    }

    amdgpu::amdgpu_hdp_invalidate(*dev);
    return amdgpu::bar0_memcpy_from_vram(*dev, fHdcpShmemVramOff, &fHdcpScratch, sizeof(fHdcpScratch));
#else
    return false;
#endif
}

// ---- Static Callback Trampolines (rdna4hdcp -> PSP TA + DCN Transports) ----

bool DisplayHdcpController::cbDpcdRead(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    return c && c->self && c->self->hwDpcdReadLocked(c->head, addr, buf, len);
}

bool DisplayHdcpController::cbDpcdWrite(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    return c && c->self && c->self->hwDpcdWriteLocked(c->head, addr, buf, len);
}

bool DisplayHdcpController::cbI2cRead(void *ctx, uint8_t addr7, uint8_t offset, uint8_t *buf, uint32_t len) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    return c && c->self && c->self->hwI2cReadLocked(c->head, addr7, offset, buf, len);
}

bool DisplayHdcpController::cbI2cWrite(void *ctx, uint8_t addr7, uint8_t offset, const uint8_t *buf, uint32_t len) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    return c && c->self && c->self->hwI2cWriteLocked(c->head, addr7, offset, buf, len);
}

bool DisplayHdcpController::cbTaReady(void *ctx) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    return c && c->self && c->self->pspTaReadyLocked();
}

bool DisplayHdcpController::cbDtmUpdateTopology(void *ctx, const rdna4hdcp::DisplayBinding &binding, bool enable) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || c->head >= hdcp_hw::kMaxHeads) return false;
    DisplayHdcpController *self = c->self;
    if (!self->fDtmTaLoaded) return false;

    HeadSlot &slot = self->fHeads[c->head];
    if (enable && slot.dtmRegistered) {
        return true;
    }
    hdcp_hw::HdcpHeadBinding hb(binding, slot.phyId, slot.dioOutputId,
                                slot.dioOutputType, slot.linkHdcpCap,
                                slot.isHpo, slot.isFrl);
    hdcp_hw::fill_dtm_topology_v3(self->fDtmScratch, hb, enable,
                                  slot.isHpo, slot.isFrl, slot.session.policy.allow_hdcp23);
    if (self->invokeDtmCmdLocked(amdgpu::psp_ta::TaDtmCmd::TopologyUpdateV3) &&
        hdcp_hw::validate_dtm_response(self->fDtmScratch)) {
        slot.dtmRegistered = enable;
        return true;
    }

    // Clean fallback to V2 when firmware declines V3 command ID.
    hdcp_hw::fill_dtm_topology_v2(self->fDtmScratch, hb, enable, slot.session.policy.allow_hdcp23);
    if (self->invokeDtmCmdLocked(amdgpu::psp_ta::TaDtmCmd::TopologyUpdateV2) &&
        hdcp_hw::validate_dtm_response(self->fDtmScratch)) {
        slot.dtmRegistered = enable;
        return true;
    }
    return false;
}

bool DisplayHdcpController::cbHdcp2CreateSession(void *ctx, uint32_t displayId, uint32_t *outHandle) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || c->head >= hdcp_hw::kMaxHeads || !outHandle) return false;
    DisplayHdcpController *self = c->self;
    if (!self->pspTaReadyLocked()) return false;

    hdcp_hw::fill_hdcp2_create_session_v2(self->fHdcpScratch, displayId);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2CreateSessionV2)) {
        return false;
    }
    if (!hdcp_hw::parse_hdcp2_create_session_v2(self->fHdcpScratch, outHandle)) {
        return false;
    }
    self->fHeads[c->head].lastDestroyedHandle = 0u;
    return true;
}

bool DisplayHdcpController::cbHdcp2DestroySession(void *ctx, uint32_t handle) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || c->head >= hdcp_hw::kMaxHeads || handle == 0u) return false;
    DisplayHdcpController *self = c->self;
    if (self->fHeads[c->head].lastDestroyedHandle == handle) {
        self->fHeads[c->head].lastDestroyedHandle = 0u;
        return true;
    }
    if (!self->fHdcpTaLoaded) return false;

    hdcp_hw::fill_hdcp2_destroy_session(self->fHdcpScratch, handle);
    const bool ok = self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2DestroySession) &&
                    hdcp_hw::validate_hdcp_status(self->fHdcpScratch);
    hdcp_hw::secure_zero(&self->fHdcpScratch, sizeof(self->fHdcpScratch));
    return ok;
}

bool DisplayHdcpController::cbHdcp2PrepareAkeInit(void *ctx, uint32_t handle,
                                                  uint8_t outRtx[rdna4hdcp::kHdcp2RtxBytes],
                                                  uint8_t outTxCaps[rdna4hdcp::kHdcp2TxCapsBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_prepare_ake_init(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    return hdcp_hw::parse_hdcp2_prepare_ake_init(self->fHdcpScratch, outRtx, outTxCaps);
}

bool DisplayHdcpController::cbHdcp2ValidateCertAndKm(void *ctx, uint32_t handle,
                                                     const uint8_t certRx[rdna4hdcp::kHdcp2CertRxBytes],
                                                     const uint8_t rrx[rdna4hdcp::kHdcp2RrxBytes],
                                                     const uint8_t rxCaps[rdna4hdcp::kHdcp2RxCapsBytes],
                                                     bool *outUseStoredKm,
                                                     uint8_t outEkpubKm[rdna4hdcp::kHdcp2EkpubKmBytes],
                                                     uint8_t outEkhKm[rdna4hdcp::kHdcp2EkhKmBytes],
                                                     uint8_t outM[rdna4hdcp::kHdcp2MBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_validate_cert_and_km(self->fHdcpScratch, handle, certRx, rrx, rxCaps);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    const bool ok = hdcp_hw::parse_hdcp2_validate_cert_and_km(
        self->fHdcpScratch, outUseStoredKm, outEkpubKm, outEkhKm, outM);
    hdcp_hw::secure_zero(&self->fHdcpScratch, sizeof(self->fHdcpScratch));
    return ok;
}

bool DisplayHdcpController::cbHdcp2ValidateHPrime(void *ctx, uint32_t handle,
                                                  const uint8_t hPrime[rdna4hdcp::kHdcp2HPrimeBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_validate_h_prime(self->fHdcpScratch, handle, hPrime);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    return hdcp_hw::validate_hdcp2_msg1_processed(self->fHdcpScratch);
}

bool DisplayHdcpController::cbHdcp2StorePairingInfo(void *ctx, uint32_t handle,
                                                    const uint8_t ekhKm[rdna4hdcp::kHdcp2EkhKmBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_store_pairing_info(self->fHdcpScratch, handle, ekhKm);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    const bool ok = hdcp_hw::validate_hdcp2_msg1_processed(self->fHdcpScratch);
    hdcp_hw::secure_zero(&self->fHdcpScratch, sizeof(self->fHdcpScratch));
    return ok;
}

bool DisplayHdcpController::cbHdcp2PrepareLcInit(void *ctx, uint32_t handle,
                                                 uint8_t outRn[rdna4hdcp::kHdcp2RnBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_prepare_lc_init(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    return hdcp_hw::parse_hdcp2_prepare_lc_init(self->fHdcpScratch, outRn);
}

bool DisplayHdcpController::cbHdcp2ValidateLPrime(void *ctx, uint32_t handle,
                                                  const uint8_t lPrime[rdna4hdcp::kHdcp2LPrimeBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_validate_l_prime(self->fHdcpScratch, handle, lPrime);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    return hdcp_hw::validate_hdcp2_msg1_processed(self->fHdcpScratch);
}

bool DisplayHdcpController::cbHdcp2PrepareSke(void *ctx, uint32_t handle,
                                              uint8_t outEdkeyKs[rdna4hdcp::kHdcp2EdkeyKsBytes],
                                              uint8_t outRiv[rdna4hdcp::kHdcp2RivBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_prepare_ske(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    const bool ok = hdcp_hw::parse_hdcp2_prepare_ske(self->fHdcpScratch, outEdkeyKs, outRiv);
    hdcp_hw::secure_zero(&self->fHdcpScratch, sizeof(self->fHdcpScratch));
    return ok;
}

bool DisplayHdcpController::cbHdcp2ValidateRxIdList(void *ctx, uint32_t handle,
                                                    const uint8_t rxInfo[rdna4hdcp::kHdcp2RxInfoBytes],
                                                    const uint8_t seqNumV[rdna4hdcp::kHdcp2SeqNumBytes],
                                                    const uint8_t vPrime[rdna4hdcp::kHdcp2VPrimeBytes],
                                                    const uint8_t *rxIdList, uint32_t rxIdCount,
                                                    uint8_t outVAck[rdna4hdcp::kHdcp2VAckBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    if (!hdcp_hw::fill_hdcp2_validate_rx_id_list(self->fHdcpScratch, handle,
                                                 rxInfo, seqNumV, vPrime, rxIdList, rxIdCount)) {
        return false;
    }
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    return hdcp_hw::parse_hdcp2_validate_rx_id_list(self->fHdcpScratch, outVAck);
}

bool DisplayHdcpController::cbHdcp2PrepareStreamManage(void *ctx, uint32_t handle, uint8_t contentType,
                                                       uint8_t outSeqNumM[rdna4hdcp::kHdcp2SeqNumBytes],
                                                       uint8_t outK[2],
                                                       uint8_t outStreamIdType[2]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_prepare_stream_manage(self->fHdcpScratch, handle, contentType);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    return hdcp_hw::parse_hdcp2_prepare_stream_manage(self->fHdcpScratch, outSeqNumM, outK, outStreamIdType);
}

bool DisplayHdcpController::cbHdcp2ValidateMPrime(void *ctx, uint32_t handle,
                                                  const uint8_t mPrime[rdna4hdcp::kHdcp2MPrimeBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp2_validate_m_prime(self->fHdcpScratch, handle, mPrime);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2PrepareProcessAuthMsgV2)) {
        return false;
    }
    return hdcp_hw::validate_hdcp2_msg1_processed(self->fHdcpScratch);
}

bool DisplayHdcpController::cbHdcp2SetEncryption(void *ctx, uint32_t handle, bool enable) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || c->head >= hdcp_hw::kMaxHeads || handle == 0u) return false;
    DisplayHdcpController *self = c->self;

    if (!enable) {
        // Immediate fail-closed encryption teardown via PSP HDCP2 destroy + shmem scrub.
        if (self->fHdcpTaLoaded && self->fHeads[c->head].lastDestroyedHandle != handle) {
            hdcp_hw::fill_hdcp2_destroy_session(self->fHdcpScratch, handle);
            (void)self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2DestroySession);
            self->fHeads[c->head].lastDestroyedHandle = handle;
        }
        self->zeroAllShmemLocked();
        return true;
    }

    if (!self->pspTaReadyLocked()) return false;
    const HeadSlot &slot = self->fHeads[c->head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive) return false;

    // 1. Enable link-layer HDCP 2.x cipher in DIO/HPO via PSP TA.
    hdcp_hw::fill_hdcp2_set_encryption(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2SetEncryption) ||
        !hdcp_hw::validate_hdcp_status(self->fHdcpScratch)) {
        return false;
    }

    // 2. For DisplayPort links, also enable DP stream encryption in DIO/HPO via PSP TA.
    if (slot.binding.transport == rdna4hdcp::LinkTransport::DisplayPortAux) {
        hdcp_hw::fill_hdcp2_enable_dp_stream_encryption(
            self->fHdcpScratch, handle, slot.binding.display_id);
        if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2EnableDpStreamEncryption) ||
            !hdcp_hw::validate_hdcp_status(self->fHdcpScratch)) {
            return false;
        }
    }

    // 3. Verify hardware encryption status readback from PSP TA (fail closed if protection_level == 0).
    hdcp_hw::fill_hdcp2_get_encryption_status(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp2GetEncryptionStatus) ||
        !hdcp_hw::parse_hdcp2_encryption_active(self->fHdcpScratch)) {
        return false;
    }
    return true;
}

bool DisplayHdcpController::cbHdcp1CreateSession(void *ctx, uint32_t displayId, uint32_t *outHandle,
                                                 uint8_t outAn[rdna4hdcp::kHdcp14AnBytes],
                                                 uint8_t outAksv[rdna4hdcp::kHdcp14KsvBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || c->head >= hdcp_hw::kMaxHeads || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp1_create_session(self->fHdcpScratch, displayId);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1CreateSession)) {
        return false;
    }
    if (!hdcp_hw::parse_hdcp1_create_session(self->fHdcpScratch, outHandle, outAn, outAksv)) {
        return false;
    }
    self->fHeads[c->head].lastDestroyedHandle = 0u;
    return true;
}

bool DisplayHdcpController::cbHdcp1DestroySession(void *ctx, uint32_t handle) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || c->head >= hdcp_hw::kMaxHeads || handle == 0u) return false;
    DisplayHdcpController *self = c->self;
    if (self->fHeads[c->head].lastDestroyedHandle == handle) {
        self->fHeads[c->head].lastDestroyedHandle = 0u;
        return true;
    }
    if (!self->fHdcpTaLoaded) return false;

    hdcp_hw::fill_hdcp1_destroy_session(self->fHdcpScratch, handle);
    const bool ok = self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1DestroySession) &&
                    hdcp_hw::validate_hdcp_status(self->fHdcpScratch);
    hdcp_hw::secure_zero(&self->fHdcpScratch, sizeof(self->fHdcpScratch));
    return ok;
}

bool DisplayHdcpController::cbHdcp1FirstPartAuth(void *ctx, uint32_t handle,
                                                 const uint8_t bksv[rdna4hdcp::kHdcp14KsvBytes],
                                                 uint8_t bcaps, uint16_t r0Prime) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    hdcp_hw::fill_hdcp1_first_part_auth(self->fHdcpScratch, handle, bksv, bcaps, r0Prime);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1FirstPartAuth)) {
        return false;
    }
    return hdcp_hw::validate_hdcp1_first_part_resp(self->fHdcpScratch);
}

bool DisplayHdcpController::cbHdcp1SecondPartAuth(void *ctx, uint32_t handle, uint16_t binfoOrBstatus,
                                                  const uint8_t *ksvList, uint32_t ksvCount,
                                                  const uint8_t vPrime[rdna4hdcp::kHdcp14VPrimeBytes]) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked()) return false;
    DisplayHdcpController *self = c->self;

    if (!hdcp_hw::fill_hdcp1_second_part_auth(self->fHdcpScratch, handle,
                                              binfoOrBstatus, ksvList, ksvCount, vPrime)) {
        return false;
    }
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1SecondPartAuth)) {
        return false;
    }
    return hdcp_hw::validate_hdcp1_second_part_resp(self->fHdcpScratch);
}

bool DisplayHdcpController::cbHdcp1SetEncryption(void *ctx, uint32_t handle, bool enable) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || c->head >= hdcp_hw::kMaxHeads || handle == 0u) return false;
    DisplayHdcpController *self = c->self;

    if (!enable) {
        if (self->fHdcpTaLoaded && self->fHeads[c->head].lastDestroyedHandle != handle) {
            hdcp_hw::fill_hdcp1_destroy_session(self->fHdcpScratch, handle);
            (void)self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1DestroySession);
            self->fHeads[c->head].lastDestroyedHandle = handle;
        }
        self->zeroAllShmemLocked();
        return true;
    }

    if (!self->pspTaReadyLocked()) return false;
    const HeadSlot &slot = self->fHeads[c->head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive) return false;

    hdcp_hw::fill_hdcp1_enable_encryption(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1EnableEncryption) ||
        !hdcp_hw::validate_hdcp_status(self->fHdcpScratch)) {
        return false;
    }

    if (slot.binding.transport == rdna4hdcp::LinkTransport::DisplayPortAux) {
        hdcp_hw::fill_hdcp1_enable_dp_stream_encryption(
            self->fHdcpScratch, handle, slot.binding.display_id);
        if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1EnableDpStreamEncryption) ||
            !hdcp_hw::validate_hdcp_status(self->fHdcpScratch)) {
            return false;
        }
    }

    hdcp_hw::fill_hdcp1_get_encryption_status(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1GetEncryptionStatus) ||
        !hdcp_hw::parse_hdcp1_encryption_active(self->fHdcpScratch)) {
        return false;
    }
    return true;
}

bool DisplayHdcpController::cbHdcp1VerifyRiPrime(void *ctx, uint32_t handle, uint16_t riPrime) {
    auto *c = static_cast<CallbackCtx *>(ctx);
    if (!c || !c->self || !c->self->pspTaReadyLocked() || handle == 0u || riPrime == 0u) {
        return false;
    }
    DisplayHdcpController *self = c->self;

    // Verify live encryption protection state via PSP HDCP TA; fail closed if PSP reports unencrypted.
    hdcp_hw::fill_hdcp1_get_encryption_status(self->fHdcpScratch, handle);
    if (!self->invokeHdcpCmdLocked(amdgpu::psp_ta::TaHdcpCmd::Hdcp1GetEncryptionStatus)) {
        return false;
    }
    return hdcp_hw::parse_hdcp1_encryption_active(self->fHdcpScratch);
}

void DisplayHdcpController::buildOpsLocked(CallbackCtx &cbCtx,
                                           rdna4hdcp::LinkTransportOps &outIo,
                                           rdna4hdcp::PspTaCryptoOps &outPsp) {
    outIo = {};
    outIo.ctx        = &cbCtx;
    outIo.dpcd_read  = &cbDpcdRead;
    outIo.dpcd_write = &cbDpcdWrite;
    outIo.i2c_read   = &cbI2cRead;
    outIo.i2c_write  = &cbI2cWrite;

    outPsp = {};
    outPsp.ctx                          = &cbCtx;
    outPsp.ta_ready                     = &cbTaReady;
    outPsp.dtm_update_topology          = &cbDtmUpdateTopology;
    outPsp.hdcp2_create_session         = &cbHdcp2CreateSession;
    outPsp.hdcp2_destroy_session        = &cbHdcp2DestroySession;
    outPsp.hdcp2_prepare_ake_init       = &cbHdcp2PrepareAkeInit;
    outPsp.hdcp2_validate_cert_and_km   = &cbHdcp2ValidateCertAndKm;
    outPsp.hdcp2_validate_h_prime       = &cbHdcp2ValidateHPrime;
    outPsp.hdcp2_store_pairing_info     = &cbHdcp2StorePairingInfo;
    outPsp.hdcp2_prepare_lc_init        = &cbHdcp2PrepareLcInit;
    outPsp.hdcp2_validate_l_prime       = &cbHdcp2ValidateLPrime;
    outPsp.hdcp2_prepare_ske            = &cbHdcp2PrepareSke;
    outPsp.hdcp2_validate_rx_id_list    = &cbHdcp2ValidateRxIdList;
    outPsp.hdcp2_prepare_stream_manage  = &cbHdcp2PrepareStreamManage;
    outPsp.hdcp2_validate_m_prime       = &cbHdcp2ValidateMPrime;
    outPsp.hdcp2_set_encryption         = &cbHdcp2SetEncryption;
    outPsp.hdcp1_create_session         = &cbHdcp1CreateSession;
    outPsp.hdcp1_destroy_session        = &cbHdcp1DestroySession;
    outPsp.hdcp1_first_part_auth        = &cbHdcp1FirstPartAuth;
    outPsp.hdcp1_second_part_auth       = &cbHdcp1SecondPartAuth;
    outPsp.hdcp1_set_encryption         = &cbHdcp1SetEncryption;
    outPsp.hdcp1_verify_ri_prime        = &cbHdcp1VerifyRiPrime;
}

void DisplayHdcpController::scrubHeadSessionLocked(HeadSlot &slot) {
    hdcp_hw::secure_zero(slot.session.bksv, sizeof(slot.session.bksv));
    slot.session.bcaps = 0u;
    hdcp_hw::secure_zero(slot.session.cert_rx, sizeof(slot.session.cert_rx));
    hdcp_hw::secure_zero(slot.session.rrx, sizeof(slot.session.rrx));
    hdcp_hw::secure_zero(slot.session.rxcaps, sizeof(slot.session.rxcaps));
    hdcp_hw::secure_zero(slot.session.downstream_ids, sizeof(slot.session.downstream_ids));
    hdcp_hw::secure_zero(slot.session.hdmi_msg_buf, sizeof(slot.session.hdmi_msg_buf));
}

void DisplayHdcpController::applyHeadBindingLocked(HeadSlot &slot,
                                                   const hdcp_hw::HdcpHeadBinding &binding) {
    slot.binding        = binding;
    slot.phyId          = binding.phy_id;
    slot.dioOutputId    = binding.dio_output_id;
    slot.dioOutputType  = binding.dio_output_type ? binding.dio_output_type
                                                   : hdcp_hw::TaDtmDioOutputType::Direct;
    slot.linkHdcpCap    = binding.link_hdcp_cap ? 1u : 0u;
    slot.isHpo          = binding.is_hpo;
    slot.isFrl          = binding.is_frl;
}

void DisplayHdcpController::teardownHeadLocked(uint32_t head,
                                               rdna4hdcp::FailureReason reason,
                                               bool clearCaps) {
    if (head >= hdcp_hw::kMaxHeads) return;
    HeadSlot &slot = fHeads[head];
    slot.generation += 1u;

    CallbackCtx cbCtx { this, head };
    rdna4hdcp::LinkTransportOps io {};
    rdna4hdcp::PspTaCryptoOps psp {};
    buildOpsLocked(cbCtx, io, psp);

    if (reason == rdna4hdcp::FailureReason::HpdUnplugged) {
        rdna4hdcp::on_hpd_unplug(slot.session, psp);
    } else if (reason == rdna4hdcp::FailureReason::S3Suspend) {
        rdna4hdcp::on_s3_suspend(slot.session, psp);
    } else {
        rdna4hdcp::on_modeset_begin(slot.session, psp);
        slot.session.last_failure = reason;
        if (clearCaps) {
            slot.session.sink_hdcp14_cap  = false;
            slot.session.sink_hdcp23_cap  = false;
            slot.session.sink_is_repeater = false;
        }
    }
    scrubHeadSessionLocked(slot);
    slot.dtmRegistered = false;
    zeroAllShmemLocked();
}

// ---- Per-head asynchronous authentication worker ----

bool DisplayHdcpController::authWorkerGateOpen() const {
    return __atomic_load_n(&fAuthStopping, __ATOMIC_ACQUIRE) == 0u;
}

void DisplayHdcpController::scheduleAuthWorkerLocked(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return;
    const HeadSlot &slot = fHeads[head];
    if (!fBootPolicyEnabled || !slot.bound || !slot.connected || slot.dpmsBlanked ||
        slot.modesetActive || fSuspended || fShuttingDown || !slot.authDesired ||
        !authWorkerGateOpen()) {
        return;
    }
    __atomic_store_n(&fAuthPending[head], 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
    if (!fAuthCall[head]) {
        fAuthCall[head] = thread_call_allocate(&DisplayHdcpController::authWorkerTrampoline, this);
    }
    if (fAuthCall[head]) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&fAuthWorkerActive[head], &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            thread_call_enter1(fAuthCall[head],
                               reinterpret_cast<thread_call_param_t>(static_cast<uintptr_t>(head)));
        }
    }
#endif
}

bool DisplayHdcpController::anyHeadAuthenticatedLocked() const {
    if (!fBootPolicyEnabled || fSuspended || fShuttingDown) return false;
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        const HeadSlot &slot = fHeads[h];
        if (slot.bound && slot.connected && !slot.dpmsBlanked && !slot.modesetActive &&
            slot.session.is_authenticated()) {
            return true;
        }
    }
    return false;
}

void DisplayHdcpController::scheduleLinkPollLocked() {
    if (!authWorkerGateOpen() || !anyHeadAuthenticatedLocked()) {
        __atomic_store_n(&fLinkPollArmed, 0u, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&fLinkPollArmed, 1u, __ATOMIC_RELEASE);
#ifdef KERNEL
    if (!fLinkPollCall) {
        fLinkPollCall = thread_call_allocate(&DisplayHdcpController::linkPollTrampoline, this);
    }
    if (fLinkPollCall) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&fLinkPollActive, &expected, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            uint64_t deadline = 0ull;
            clock_interval_to_deadline(kLinkIntegrityPollIntervalMs, kMillisecondScale, &deadline);
            (void)thread_call_enter_delayed(fLinkPollCall, deadline);
        }
    }
#endif
}

bool DisplayHdcpController::isLinkPollArmed() const {
    return __atomic_load_n(&fLinkPollArmed, __ATOMIC_ACQUIRE) != 0u;
}

void DisplayHdcpController::stopAuthWorkersOutsideLock(bool freeCalls, bool drain) {
    __atomic_store_n(&fAuthStopping, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&fLinkPollArmed, 0u, __ATOMIC_RELEASE);
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        __atomic_store_n(&fAuthPending[h], 0u, __ATOMIC_RELEASE);
    }
#ifdef KERNEL
    if (fLinkPollCall) {
        if (thread_call_cancel(fLinkPollCall)) {
            __atomic_store_n(&fLinkPollActive, 0u, __ATOMIC_RELEASE);
        }
    }
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        if (fAuthCall[h]) {
            if (thread_call_cancel(fAuthCall[h])) {
                __atomic_store_n(&fAuthWorkerActive[h], 0u, __ATOMIC_RELEASE);
            }
        }
    }
    if (drain) {
        for (uint32_t iter = 0u; iter < kAuthDrainMaxIters; ++iter) {
            bool busy = (__atomic_load_n(&fLinkPollActive, __ATOMIC_ACQUIRE) != 0u);
            for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads && !busy; ++h) {
                if (__atomic_load_n(&fAuthWorkerActive[h], __ATOMIC_ACQUIRE) != 0u ||
                    __atomic_load_n(&fAuthInFlight[h], __ATOMIC_ACQUIRE) != 0u) {
                    busy = true;
                }
            }
            if (!busy) break;
            IOSleep(1);
        }
    }
    if (freeCalls) {
        if (fLinkPollCall && __atomic_load_n(&fLinkPollActive, __ATOMIC_ACQUIRE) == 0u) {
            thread_call_free(fLinkPollCall);
            fLinkPollCall = nullptr;
        }
        for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
            if (fAuthCall[h] &&
                __atomic_load_n(&fAuthWorkerActive[h], __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&fAuthInFlight[h], __ATOMIC_ACQUIRE) == 0u) {
                thread_call_free(fAuthCall[h]);
                fAuthCall[h] = nullptr;
            }
        }
    }
#else
    (void)freeCalls;
    (void)drain;
    __atomic_store_n(&fLinkPollActive, 0u, __ATOMIC_RELEASE);
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        __atomic_store_n(&fAuthWorkerActive[h], 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&fAuthInFlight[h], 0u, __ATOMIC_RELEASE);
    }
#endif
}

#ifdef KERNEL
void DisplayHdcpController::linkPollTrampoline(thread_call_param_t p0, thread_call_param_t) {
    auto *self = static_cast<DisplayHdcpController *>(p0);
    if (!self) return;
    if (self->authWorkerGateOpen()) {
        (void)self->pollAllAuthenticatedHeads();
    }
    __atomic_store_n(&self->fLinkPollActive, 0u, __ATOMIC_RELEASE);
    self->lock();
    if (self->authWorkerGateOpen() && self->anyHeadAuthenticatedLocked()) {
        self->scheduleLinkPollLocked();
    } else {
        __atomic_store_n(&self->fLinkPollArmed, 0u, __ATOMIC_RELEASE);
    }
    self->unlock();
}
#endif

#ifdef KERNEL
void DisplayHdcpController::authWorkerTrampoline(thread_call_param_t p0, thread_call_param_t p1) {
    auto *self = static_cast<DisplayHdcpController *>(p0);
    const uint32_t head = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1));
    if (!self || head >= hdcp_hw::kMaxHeads) return;
    for (;;) {
        if (!self->authWorkerGateOpen()) break;
        if (__atomic_exchange_n(&self->fAuthPending[head], 0u, __ATOMIC_ACQ_REL) == 0u) break;
        __atomic_store_n(&self->fAuthInFlight[head], 1u, __ATOMIC_RELEASE);
        self->lock();
        if (self->fHeads[head].authDesired && self->authWorkerGateOpen()) {
            (void)self->runAuthLoopLocked(head, kDefaultAuthMaxSteps, /*fromWorker=*/true);
        }
        self->unlock();
        __atomic_store_n(&self->fAuthInFlight[head], 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&self->fAuthWorkerActive[head], 0u, __ATOMIC_RELEASE);
    // Re-check pending bit after clearing active flag to prevent lost wakeups.
    if (self->authWorkerGateOpen() &&
        __atomic_load_n(&self->fAuthPending[head], __ATOMIC_ACQUIRE) != 0u) {
        self->lock();
        self->scheduleAuthWorkerLocked(head);
        self->unlock();
    }
}
#endif

bool DisplayHdcpController::runPendingAuthWork(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads || !authWorkerGateOpen()) return false;
    if (__atomic_exchange_n(&fAuthPending[head], 0u, __ATOMIC_ACQ_REL) == 0u) return false;
    __atomic_store_n(&fAuthInFlight[head], 1u, __ATOMIC_RELEASE);
    lock();
    const bool ok = (fHeads[head].authDesired && authWorkerGateOpen())
                        ? runAuthLoopLocked(head, kDefaultAuthMaxSteps, /*fromWorker=*/true)
                        : false;
    unlock();
    __atomic_store_n(&fAuthInFlight[head], 0u, __ATOMIC_RELEASE);
    return ok;
}

uint32_t DisplayHdcpController::runAllPendingAuthWork() {
    uint32_t done = 0u;
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        if (runPendingAuthWork(h)) ++done;
    }
    return done;
}

// ---- Public Driver / Lifecycle / Attribute API ----

void DisplayHdcpController::attachDriver(GarnetDriver *drv) {
    lock();
    fDriver       = drv;
    fSuspended    = false;
    fShuttingDown = false;
    __atomic_store_n(&fAuthStopping, 0u, __ATOMIC_RELEASE);
    unlock();
}

void DisplayHdcpController::detachDriver() {
    lock();
    fShuttingDown = true;
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        fHeads[h].generation += 1u;
        fHeads[h].authDesired = false;
    }
    unlock();
    stopAuthWorkersOutsideLock(/*freeCalls=*/true, /*drain=*/true);

    lock();
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        teardownHeadLocked(h, rdna4hdcp::FailureReason::S3Suspend, /*clearCaps=*/true);
        fHeads[h].bound       = false;
        fHeads[h].connected   = false;
        fHeads[h].authDesired = false;
    }
    unloadTasLocked(/*invokeDestroyAll=*/true);
    releaseTaShmemLocked();
    fDriver = nullptr;
    unlock();
}

void DisplayHdcpController::setHwOps(const HdcpHwOps &ops) {
    stopAuthWorkersOutsideLock(/*freeCalls=*/false, /*drain=*/true);
    lock();
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        teardownHeadLocked(h, rdna4hdcp::FailureReason::ModesetReset, /*clearCaps=*/true);
        hdcp_hw::secure_zero(&fHeads[h], sizeof(fHeads[h]));
        fHeads[h].timeouts         = rdna4hdcp::HdcpTimeouts {};
        fHeads[h].session.timeouts = rdna4hdcp::HdcpTimeouts {};
    }
    unloadTasLocked(/*invokeDestroyAll=*/false);
    releaseTaShmemLocked();
    fOps               = ops;
    fSuspended         = false;
    fShuttingDown      = false;
    fBootPolicyEnabled = true;
    __atomic_store_n(&fAuthStopping, 0u, __ATOMIC_RELEASE);
    unlock();
}

void DisplayHdcpController::setBootPolicy(bool argPresent, uint32_t argValue) {
    lock();
    const bool enabled = rdna4hdcp::boot_arg_enabled(argPresent, argValue);
    fBootPolicyEnabled = enabled;
    fTaInitFailCount   = 0u;
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        HeadSlot &slot = fHeads[h];
        hdcp_hw::apply_hdcp_limit_mask(slot.limitMask, fBootPolicyEnabled, slot.session.policy);
        if (!fBootPolicyEnabled) {
            slot.authDesired = false;
            teardownHeadLocked(h, rdna4hdcp::FailureReason::KillSwitchDisabled, /*clearCaps=*/true);
        }
    }
    if (!fBootPolicyEnabled) {
        unloadTasLocked(/*invokeDestroyAll=*/true);
    }
    unlock();
}

bool DisplayHdcpController::isBootPolicyEnabled() const {
    lock();
    const bool en = fBootPolicyEnabled;
    unlock();
    return en;
}

bool DisplayHdcpController::areTasLoaded() const {
    lock();
    const bool loaded = pspTaReadyLocked();
    unlock();
    return loaded;
}

void DisplayHdcpController::setHeadTimeouts(uint32_t head, const rdna4hdcp::HdcpTimeouts &timeouts) {
    if (head >= hdcp_hw::kMaxHeads) return;
    lock();
    fHeads[head].timeouts         = timeouts;
    fHeads[head].session.timeouts = timeouts;
    unlock();
}

void DisplayHdcpController::bindHead(uint32_t head,
                                     const hdcp_hw::HdcpHeadBinding &headBinding,
                                     bool connected) {
    if (head >= hdcp_hw::kMaxHeads) return;
    lock();
    HeadSlot &slot = fHeads[head];
    const rdna4hdcp::DisplayBinding &binding = headBinding;
    const bool bindingChanged = !slot.bound ||
        slot.binding.otg != binding.otg ||
        slot.binding.dig != binding.dig ||
        slot.binding.link != binding.link ||
        slot.binding.hpd != binding.hpd ||
        slot.binding.aux_or_ddc != binding.aux_or_ddc ||
        slot.binding.display_id != binding.display_id ||
        slot.binding.transport != binding.transport ||
        slot.isHpo != headBinding.is_hpo ||
        slot.isFrl != headBinding.is_frl;

    if (bindingChanged || !connected) {
        teardownHeadLocked(head,
                           connected ? rdna4hdcp::FailureReason::ModesetReset
                                     : rdna4hdcp::FailureReason::HpdUnplugged,
                           /*clearCaps=*/true);
    }

    applyHeadBindingLocked(slot, headBinding);
    slot.bound         = rdna4hdcp::binding_valid(binding);
    slot.connected     = slot.bound && connected;
    slot.modesetActive = false;

    rdna4hdcp::HdcpPolicy policy {};
    hdcp_hw::apply_hdcp_limit_mask(slot.limitMask, fBootPolicyEnabled, policy);
    if (bindingChanged || !slot.connected) {
        rdna4hdcp::init(slot.session, binding, policy, slot.timeouts);
        if (!fBootPolicyEnabled) {
            slot.session.last_failure = rdna4hdcp::FailureReason::KillSwitchDisabled;
        } else if (!slot.connected) {
            slot.session.last_failure = rdna4hdcp::FailureReason::HpdUnplugged;
        }
    } else {
        slot.session.policy = policy;
    }
    if (slot.connected && fBootPolicyEnabled && !fSuspended && !fShuttingDown &&
        pspTaReadyLocked()) {
        if (registerDtmTopologyLocked(head, true)) {
            slot.session.dtm_active = true;
        }
    }
    if (bindingChanged && slot.connected && slot.authDesired && !slot.dpmsBlanked) {
        scheduleAuthWorkerLocked(head);
    }
    unlock();
}

void DisplayHdcpController::bindHead(uint32_t head,
                                     const rdna4hdcp::DisplayBinding &binding,
                                     bool connected,
                                     bool isHpo,
                                     bool isFrl) {
    // Preserve explicit DTM topology identifiers across routing-only re-binds.
    hdcp_hw::HdcpHeadBinding headBinding(binding);
    headBinding.is_hpo = isHpo;
    headBinding.is_frl = isFrl;
    bindHead(head, headBinding, connected);
}

void DisplayHdcpController::unbindHead(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return;
    lock();
    teardownHeadLocked(head, rdna4hdcp::FailureReason::HpdUnplugged, /*clearCaps=*/true);
    fHeads[head].bound       = false;
    fHeads[head].connected   = false;
    fHeads[head].authDesired = false;
    unlock();
}

// Register this head's current topology with the PSP DTM TA under fLock.
bool DisplayHdcpController::registerDtmTopologyLocked(uint32_t head, bool enable) {
    if (head >= hdcp_hw::kMaxHeads) return false;
    HeadSlot &slot = fHeads[head];
    if (!slot.bound || !enable) return enable ? false : true;
    if (!slot.dtmRegistered && enable) {
        hdcp_hw::HdcpHeadBinding hb(slot.binding, slot.phyId, slot.dioOutputId,
                                    slot.dioOutputType, slot.linkHdcpCap,
                                    slot.isHpo, slot.isFrl);
        hdcp_hw::fill_dtm_topology_v3(fDtmScratch, hb, enable,
                                      slot.isHpo, slot.isFrl,
                                      slot.session.policy.allow_hdcp23);
        if (invokeDtmCmdLocked(amdgpu::psp_ta::TaDtmCmd::TopologyUpdateV3) &&
            hdcp_hw::validate_dtm_response(fDtmScratch)) {
            slot.dtmRegistered = true;
            return true;
        }
        hdcp_hw::fill_dtm_topology_v2(fDtmScratch, hb, enable,
                                      slot.session.policy.allow_hdcp23);
        if (invokeDtmCmdLocked(amdgpu::psp_ta::TaDtmCmd::TopologyUpdateV2) &&
            hdcp_hw::validate_dtm_response(fDtmScratch)) {
            slot.dtmRegistered = true;
            return true;
        }
        return false;
    }
    return slot.dtmRegistered;
}

bool DisplayHdcpController::runAuthLoopLocked(uint32_t head, uint32_t maxSteps, bool fromWorker) {
    (void)fromWorker;
    if (head >= hdcp_hw::kMaxHeads) return false;
    HeadSlot &slot = fHeads[head];
    if (!fBootPolicyEnabled) {
        slot.session.state        = rdna4hdcp::HdcpState::Disabled;
        slot.session.last_failure = rdna4hdcp::FailureReason::KillSwitchDisabled;
        return false;
    }
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown) {
        return false;
    }
    if (!slot.session.policy.enabled) {
        teardownHeadLocked(head, rdna4hdcp::FailureReason::KillSwitchDisabled, /*clearCaps=*/false);
        return false;
    }

    if (!ensureTasLoadedLocked()) {
        slot.session.state        = rdna4hdcp::HdcpState::FailedClosed;
        slot.session.last_failure = rdna4hdcp::FailureReason::PspTaUnavailable;
        return false;
    }

    CallbackCtx cbCtx { this, head };
    rdna4hdcp::LinkTransportOps io {};
    rdna4hdcp::PspTaCryptoOps psp {};
    buildOpsLocked(cbCtx, io, psp);

    const uint64_t startMs = nowMsLocked();
    const uint32_t headGen = slot.generation;
    const uint32_t limitSteps = (maxSteps == 0u) ? kDefaultAuthMaxSteps : maxSteps;

    if (slot.session.state == rdna4hdcp::HdcpState::Authenticated) {
        return slot.session.is_authenticated() && pspTaReadyLocked();
    }

    if (!rdna4hdcp::start_auth(slot.session, io, psp, startMs)) {
        scrubHeadSessionLocked(slot);
        return false;
    }

    for (uint32_t i = 0u; i < limitSteps; ++i) {
        if (fSuspended || fShuttingDown || !fBootPolicyEnabled ||
            !slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
            slot.generation != headGen) {
            teardownHeadLocked(head, rdna4hdcp::FailureReason::ModesetReset, /*clearCaps=*/false);
            return false;
        }

        const uint64_t nowMs = nowMsLocked();
        const bool progressed = rdna4hdcp::step(slot.session, io, psp, nowMs);
        if (slot.session.is_authenticated()) {
            scheduleLinkPollLocked();
            return true;
        }
        if (!progressed || !state_is_in_progress(slot.session.state)) {
            scrubHeadSessionLocked(slot);
            return false;
        }
        if (nowMs >= startMs + kAuthMaxWallBudgetMs) {
            teardownHeadLocked(head, rdna4hdcp::FailureReason::TransportError, /*clearCaps=*/false);
            return false;
        }

        const uint32_t waitMs = compute_auth_sleep_ms(slot.session, nowMs);
        if (waitMs > 0u && i + 1u < limitSteps) {
            // Drop fLock across wait intervals so HPD unplug, DPMS, modeset, or S3
            // never block behind an HDCP handshake timer.
            unlock();
            sleepMsUnlocked(waitMs);
            lock();
            if (fSuspended || fShuttingDown || !fBootPolicyEnabled ||
                !slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
                slot.generation != headGen) {
                teardownHeadLocked(head, rdna4hdcp::FailureReason::ModesetReset, /*clearCaps=*/false);
                return false;
            }
        }
    }

    return slot.session.is_authenticated();
}

bool DisplayHdcpController::authenticateHead(uint32_t head, uint32_t maxSteps) {
    if (head >= hdcp_hw::kMaxHeads) return false;
    lock();
    fHeads[head].authDesired = true;
    const bool ok = runAuthLoopLocked(head, maxSteps);
    unlock();
    return ok;
}

bool DisplayHdcpController::pollLinkIntegrity(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return false;
    lock();
    HeadSlot &slot = fHeads[head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown || !fBootPolicyEnabled) {
        unlock();
        return false;
    }
    if (slot.session.state != rdna4hdcp::HdcpState::Authenticated &&
        slot.session.state != rdna4hdcp::HdcpState::LinkIntegrityPoll) {
        unlock();
        return false;
    }

    CallbackCtx cbCtx { this, head };
    rdna4hdcp::LinkTransportOps io {};
    rdna4hdcp::PspTaCryptoOps psp {};
    buildOpsLocked(cbCtx, io, psp);

    const uint64_t nowMs = nowMsLocked();
    const bool ok = rdna4hdcp::step(slot.session, io, psp, nowMs);
    if (!ok || !slot.session.is_authenticated()) {
        scrubHeadSessionLocked(slot);
        zeroAllShmemLocked();
        if (slot.authDesired && slot.connected && !slot.dpmsBlanked && !slot.modesetActive) {
            scheduleAuthWorkerLocked(head);
        }
        if (!anyHeadAuthenticatedLocked()) {
            __atomic_store_n(&fLinkPollArmed, 0u, __ATOMIC_RELEASE);
        }
        unlock();
        return false;
    }
    scheduleLinkPollLocked();
    unlock();
    return true;
}

uint32_t DisplayHdcpController::pollAllAuthenticatedHeads() {
    uint32_t healthy = 0u;
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        bool shouldPoll = false;
        lock();
        const HeadSlot &slot = fHeads[h];
        shouldPoll = fBootPolicyEnabled && !fSuspended && !fShuttingDown &&
                     slot.bound && slot.connected && !slot.dpmsBlanked && !slot.modesetActive &&
                     (slot.session.state == rdna4hdcp::HdcpState::Authenticated ||
                      slot.session.state == rdna4hdcp::HdcpState::LinkIntegrityPoll);
        unlock();
        if (shouldPoll && pollLinkIntegrity(h)) {
            ++healthy;
        }
    }
    lock();
    if (!anyHeadAuthenticatedLocked()) {
        __atomic_store_n(&fLinkPollArmed, 0u, __ATOMIC_RELEASE);
    }
    unlock();
    return healthy;
}

bool DisplayHdcpController::onCpIrq(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return false;
    lock();
    HeadSlot &slot = fHeads[head];
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown || !fBootPolicyEnabled) {
        unlock();
        return false;
    }
    if (slot.binding.transport != rdna4hdcp::LinkTransport::DisplayPortAux) {
        unlock();
        return false;
    }
    if (slot.session.state == rdna4hdcp::HdcpState::Disabled ||
        slot.session.state == rdna4hdcp::HdcpState::FailedClosed) {
        unlock();
        return false;
    }

    CallbackCtx cbCtx { this, head };
    rdna4hdcp::LinkTransportOps io {};
    rdna4hdcp::PspTaCryptoOps psp {};
    buildOpsLocked(cbCtx, io, psp);

    const bool ok = rdna4hdcp::on_cp_irq(slot.session, io, psp, nowMsLocked());
    if (!ok && !slot.session.is_authenticated()) {
        scrubHeadSessionLocked(slot);
        zeroAllShmemLocked();
        if (slot.authDesired && slot.connected && !slot.dpmsBlanked && !slot.modesetActive) {
            scheduleAuthWorkerLocked(head);
        }
        if (!anyHeadAuthenticatedLocked()) {
            __atomic_store_n(&fLinkPollArmed, 0u, __ATOMIC_RELEASE);
        }
    }
    unlock();
    return ok;
}

bool DisplayHdcpController::forwardDpCpIrqByAux(uint32_t auxInst) {
    uint32_t matchedHead = hdcp_hw::kMaxHeads;
    lock();
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        const HeadSlot &slot = fHeads[h];
        if (slot.bound && slot.connected &&
            slot.binding.transport == rdna4hdcp::LinkTransport::DisplayPortAux &&
            slot.binding.aux_or_ddc == auxInst) {
            matchedHead = h;
            break;
        }
    }
    unlock();
    if (matchedHead >= hdcp_hw::kMaxHeads) return false;
    return onCpIrq(matchedHead);
}

bool DisplayHdcpController::forwardDpCpIrqByOtg(uint32_t otgInst) {
    uint32_t matchedHead = hdcp_hw::kMaxHeads;
    lock();
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        const HeadSlot &slot = fHeads[h];
        if (slot.bound && slot.connected &&
            slot.binding.transport == rdna4hdcp::LinkTransport::DisplayPortAux &&
            slot.binding.otg == otgInst) {
            matchedHead = h;
            break;
        }
    }
    unlock();
    if (matchedHead >= hdcp_hw::kMaxHeads) return false;
    return onCpIrq(matchedHead);
}

HdcpAttrResult DisplayHdcpController::getHdcpLimitAttr(uint32_t head) {
    HdcpAttrResult res {};
    if (head >= hdcp_hw::kMaxHeads) return res;
    lock();
    const HeadSlot &slot = fHeads[head];
    if (!fBootPolicyEnabled || !slot.bound || !slot.connected || fSuspended || fShuttingDown) {
        // Fail closed honestly when disabled by garnet-hdcp=0 or disconnected.
        res.supported = false;
        res.ok        = false;
        res.value     = hdcp_hw::kHdcpLimitDisableAll;
        unlock();
        return res;
    }
    const bool taReady = ensureTasLoadedLocked();
    if (!taReady) {
        res.supported = false;
        res.ok        = false;
        res.value     = hdcp_hw::kHdcpLimitDisableAll;
        unlock();
        return res;
    }
    res.supported = true;
    res.ok        = true;
    res.value     = hdcp_hw::policy_to_hdcp_limit_mask(slot.session.policy, fBootPolicyEnabled, taReady);
    unlock();
    return res;
}

HdcpAttrResult DisplayHdcpController::setHdcpLimitAttr(uint32_t head, uint32_t limitMask) {
    HdcpAttrResult res {};
    if (head >= hdcp_hw::kMaxHeads) return res;
    lock();
    HeadSlot &slot = fHeads[head];
    if (!fBootPolicyEnabled || !slot.bound || !slot.connected || fSuspended || fShuttingDown) {
        res.supported = false;
        res.ok        = false;
        res.value     = hdcp_hw::kHdcpLimitDisableAll;
        unlock();
        return res;
    }

    slot.limitMask = limitMask & hdcp_hw::kHdcpLimitMask;
    hdcp_hw::apply_hdcp_limit_mask(slot.limitMask, fBootPolicyEnabled, slot.session.policy);

    if (!slot.session.policy.enabled) {
        slot.authDesired = false;
        teardownHeadLocked(head, rdna4hdcp::FailureReason::KillSwitchDisabled, /*clearCaps=*/false);
        res.supported = true;
        res.ok        = true;
        res.value     = hdcp_hw::kHdcpLimitDisableAll;
        unlock();
        return res;
    }

    if (!ensureTasLoadedLocked()) {
        slot.session.state        = rdna4hdcp::HdcpState::FailedClosed;
        slot.session.last_failure = rdna4hdcp::FailureReason::PspTaUnavailable;
        res.supported = false;
        res.ok        = false;
        res.value     = hdcp_hw::kHdcpLimitDisableAll;
        unlock();
        return res;
    }

    // If active session violates the stricter limit (e.g. Type 1 / NoHDCP1x applied while on 1.4),
    // tear down immediately so an under-protected link never remains encrypted.
    if (slot.session.is_authenticated()) {
        const bool viol14 = (slot.session.active_version == rdna4hdcp::HdcpVersion::Hdcp14) &&
                            (!slot.session.policy.allow_hdcp14_fallback ||
                             slot.session.policy.content_type == rdna4hdcp::ContentType::Type1);
        const bool viol23 = (slot.session.active_version == rdna4hdcp::HdcpVersion::Hdcp23) &&
                            !slot.session.policy.allow_hdcp23;
        if (viol14 || viol23) {
            teardownHeadLocked(head, rdna4hdcp::FailureReason::Type1RequiresHdcp23, /*clearCaps=*/false);
        }
    }

    res.supported = true;
    res.ok        = true;
    res.value     = hdcp_hw::policy_to_hdcp_limit_mask(slot.session.policy, fBootPolicyEnabled, true);
    unlock();
    return res;
}

HdcpAttrResult DisplayHdcpController::getHdcpStateAttr(uint32_t head) {
    HdcpAttrResult res {};
    if (head >= hdcp_hw::kMaxHeads) return res;
    lock();
    if (!fBootPolicyEnabled || !fHeads[head].bound || fSuspended || fShuttingDown) {
        res.supported = false;
        res.ok        = false;
        res.value     = 0u;
        unlock();
        return res;
    }
    rdna4hdcp::HdcpCapabilityReport rep {};
    (void)buildCapabilityReportLocked(head, rep);
    res.supported = true;
    res.ok        = true;
    res.value     = hdcp_hw::hdcp_state_attr_value(rep);
    unlock();
    return res;
}

HdcpAttrResult DisplayHdcpController::setHdcpStateAttr(uint32_t head, uint32_t requestVal) {
    HdcpAttrResult res {};
    if (head >= hdcp_hw::kMaxHeads) return res;
    lock();
    HeadSlot &slot = fHeads[head];
    if (!fBootPolicyEnabled || !slot.bound || !slot.connected || slot.dpmsBlanked ||
        slot.modesetActive || fSuspended || fShuttingDown) {
        res.supported = false;
        res.ok        = false;
        res.value     = 0u;
        unlock();
        return res;
    }

    if (requestVal == 0u) {
        slot.authDesired = false;
        __atomic_store_n(&fAuthPending[head], 0u, __ATOMIC_RELEASE);
        teardownHeadLocked(head, rdna4hdcp::FailureReason::None, /*clearCaps=*/false);
        res.supported = true;
        res.ok        = true;
        res.value     = 0u;
        unlock();
        return res;
    }

    if (!slot.session.policy.enabled) {
        teardownHeadLocked(head, rdna4hdcp::FailureReason::KillSwitchDisabled, /*clearCaps=*/false);
        res.supported = false;
        res.ok        = false;
        res.value     = 0u;
        unlock();
        return res;
    }

    if (!ensureTasLoadedLocked()) {
        slot.session.state        = rdna4hdcp::HdcpState::FailedClosed;
        slot.session.last_failure = rdna4hdcp::FailureReason::PspTaUnavailable;
        res.supported = false;
        res.ok        = false;
        res.value     = 0u;
        unlock();
        return res;
    }

    // Ensure every currently connected head is registered in PSP DTM before authentication starts
    // so multi-display topology checks never see a partial head set.
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        HeadSlot &hs = fHeads[h];
        if (hs.bound && hs.connected && !hs.dpmsBlanked && !hs.modesetActive && !hs.dtmRegistered) {
            if (registerDtmTopologyLocked(h, true)) {
                hs.session.dtm_active = true;
            }
        }
    }

    slot.authDesired = true;
    if (!slot.session.is_authenticated()) {
        scheduleAuthWorkerLocked(head);
    }
    rdna4hdcp::HdcpCapabilityReport rep {};
    (void)buildCapabilityReportLocked(head, rep);
    res.supported = rep.psp_ta_ready;
    res.ok        = rep.psp_ta_ready;
    res.value     = hdcp_hw::hdcp_state_attr_value(rep);
    unlock();
    return res;
}

void DisplayHdcpController::onHpdUnplug(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return;
    lock();
    HeadSlot &slot = fHeads[head];
    slot.connected   = false;
    slot.authDesired = false;
    __atomic_store_n(&fAuthPending[head], 0u, __ATOMIC_RELEASE);
    teardownHeadLocked(head, rdna4hdcp::FailureReason::HpdUnplugged, /*clearCaps=*/true);
    unlock();
}

void DisplayHdcpController::onModesetBegin(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return;
    lock();
    HeadSlot &slot = fHeads[head];
    slot.modesetActive = true;
    __atomic_store_n(&fAuthPending[head], 0u, __ATOMIC_RELEASE);
    teardownHeadLocked(head, rdna4hdcp::FailureReason::ModesetReset, /*clearCaps=*/false);
    unlock();
}

void DisplayHdcpController::onModesetComplete(uint32_t head,
                                              const rdna4hdcp::DisplayBinding &binding,
                                              bool connected,
                                              bool isHpo,
                                              bool isFrl) {
    if (head >= hdcp_hw::kMaxHeads) return;
    hdcp_hw::HdcpHeadBinding headBinding(binding);
    headBinding.is_hpo = isHpo;
    headBinding.is_frl = isFrl;
    onModesetComplete(head, headBinding, connected);
}

void DisplayHdcpController::onModesetComplete(uint32_t head,
                                              const hdcp_hw::HdcpHeadBinding &headBinding,
                                              bool connected) {
    if (head >= hdcp_hw::kMaxHeads) return;
    const rdna4hdcp::DisplayBinding &binding = headBinding;
    lock();
    HeadSlot &slot = fHeads[head];
    slot.modesetActive = false;
    applyHeadBindingLocked(slot, headBinding);
    slot.bound         = rdna4hdcp::binding_valid(binding);
    slot.connected     = slot.bound && connected;

    rdna4hdcp::HdcpPolicy policy {};
    hdcp_hw::apply_hdcp_limit_mask(slot.limitMask, fBootPolicyEnabled, policy);
    rdna4hdcp::init(slot.session, binding, policy, slot.timeouts);
    if (!fBootPolicyEnabled) {
        slot.session.last_failure = rdna4hdcp::FailureReason::KillSwitchDisabled;
    } else if (!slot.connected) {
        slot.session.last_failure = rdna4hdcp::FailureReason::HpdUnplugged;
    } else if (!fSuspended && !fShuttingDown) {
        if (pspTaReadyLocked() && registerDtmTopologyLocked(head, true)) {
            slot.session.dtm_active = true;
        }
        if (slot.authDesired && !slot.dpmsBlanked) {
            scheduleAuthWorkerLocked(head);
        }
    }
    unlock();
}

void DisplayHdcpController::onDpmsBlank(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return;
    lock();
    HeadSlot &slot = fHeads[head];
    slot.dpmsBlanked = true;
    __atomic_store_n(&fAuthPending[head], 0u, __ATOMIC_RELEASE);
    teardownHeadLocked(head, rdna4hdcp::FailureReason::ModesetReset, /*clearCaps=*/false);
    unlock();
}

void DisplayHdcpController::onDpmsWake(uint32_t head) {
    if (head >= hdcp_hw::kMaxHeads) return;
    lock();
    HeadSlot &slot = fHeads[head];
    slot.dpmsBlanked = false;
    if (slot.connected && fBootPolicyEnabled && !fSuspended && !fShuttingDown &&
        !slot.modesetActive) {
        if (pspTaReadyLocked() && registerDtmTopologyLocked(head, true)) {
            slot.session.dtm_active = true;
        }
        if (slot.authDesired) {
            scheduleAuthWorkerLocked(head);
        }
    }
    unlock();
}

void DisplayHdcpController::onS3Suspend() {
    lock();
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        fHeads[h].generation += 1u;
        fHeads[h].authDesired = false;
    }
    unlock();
    stopAuthWorkersOutsideLock(/*freeCalls=*/false, /*drain=*/true);

    lock();
    // Tear down all display heads BEFORE marking fSuspended so PSP DESTROY_SESSION +
    // DTM deactivate commands reach the still-live GPCOM ring before S3 ring destroy.
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        teardownHeadLocked(h, rdna4hdcp::FailureReason::S3Suspend, /*clearCaps=*/true);
        fHeads[h].authDesired = false;
    }
    unloadTasLocked(/*invokeDestroyAll=*/true);
    fSuspended = true;
    unlock();
}

void DisplayHdcpController::onS3Resume() {
    lock();
    fSuspended       = false;
    fHdcpTaLoaded    = false;
    fDtmTaLoaded     = false;
    fTaInitFailCount = 0u;
    __atomic_store_n(&fAuthStopping, 0u, __ATOMIC_RELEASE);
    zeroAllShmemLocked();
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        HeadSlot &slot = fHeads[h];
        slot.generation += 1u;
        slot.dtmRegistered = false;
        rdna4hdcp::HdcpPolicy policy {};
        hdcp_hw::apply_hdcp_limit_mask(slot.limitMask, fBootPolicyEnabled, policy);
        rdna4hdcp::init(slot.session, slot.binding, policy, slot.timeouts);
        if (!fBootPolicyEnabled) {
            slot.session.last_failure = rdna4hdcp::FailureReason::KillSwitchDisabled;
        }
    }
    unlock();
}

void DisplayHdcpController::onShutdown(bool skipTaUnload) {
    lock();
    fShuttingDown = true;
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        fHeads[h].generation += 1u;
        fHeads[h].authDesired = false;
    }
    unlock();
    stopAuthWorkersOutsideLock(/*freeCalls=*/true, /*drain=*/true);

    lock();
    for (uint32_t h = 0u; h < hdcp_hw::kMaxHeads; ++h) {
        teardownHeadLocked(h, rdna4hdcp::FailureReason::S3Suspend, /*clearCaps=*/true);
        fHeads[h].connected   = false;
        fHeads[h].authDesired = false;
    }
    if (!skipTaUnload) {
        unloadTasLocked(/*invokeDestroyAll=*/true);
        releaseTaShmemLocked();
    } else {
        // Hung GPU / pending Mode-1 reset: skip PSP GPCOM TA unload commands
        // and retain TA shmem so DMA backing is never freed under live PSP.
        fHdcpTaLoaded = false;
        fDtmTaLoaded  = false;
    }
    unlock();
}

bool DisplayHdcpController::buildCapabilityReportLocked(uint32_t head,
                                                        rdna4hdcp::HdcpCapabilityReport &out) const {
    out = {};
    if (head >= hdcp_hw::kMaxHeads) return false;
    const HeadSlot &slot = fHeads[head];
    const bool taReady = pspTaReadyLocked();
    out = slot.session.capability_report(taReady);
    out.policy_enabled = fBootPolicyEnabled && slot.session.policy.enabled;
    // Never claim authenticated if disconnected, blanked, suspended, or TA not ready.
    if (!slot.bound || !slot.connected || slot.dpmsBlanked || slot.modesetActive ||
        fSuspended || fShuttingDown || !taReady || !out.policy_enabled) {
        out.link_authenticated = false;
    }
    // Always false: link-layer HDCP is distinct from Apple-signed FairPlay CDM.
    out.fairplay_cdm_capable = false;
    return slot.bound;
}

bool DisplayHdcpController::getCapabilityReport(uint32_t head,
                                                rdna4hdcp::HdcpCapabilityReport *outReport) const {
    if (!outReport || head >= hdcp_hw::kMaxHeads) return false;
    lock();
    const bool bound = buildCapabilityReportLocked(head, *outReport);
    unlock();
    return bound;
}

size_t DisplayHdcpController::formatStateTelemetry(uint32_t head, char *outBuf, size_t outCap) const {
    if (!outBuf || outCap == 0u || head >= hdcp_hw::kMaxHeads) return 0u;
    lock();
    rdna4hdcp::HdcpCapabilityReport rep {};
    (void)buildCapabilityReportLocked(head, rep);
    const HeadSlot &slot = fHeads[head];
    const uint32_t lim = hdcp_hw::policy_to_hdcp_limit_mask(
        slot.session.policy, fBootPolicyEnabled, rep.psp_ta_ready);
    const bool isDp = (slot.binding.transport == rdna4hdcp::LinkTransport::DisplayPortAux);
    const size_t n = hdcp_hw::format_hdcp_state_telemetry(
        rep, slot.connected, isDp, lim, outBuf, outCap);
    unlock();
    return n;
}

} // namespace dcn
} // namespace garnet
