// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbFams2Pm.cpp: DML2.1 + FAMS2 v2.1 + SubVP + single-pipe DET
// expansion (parameterized by fVblOtg), dynamic UCLK unpin + OPTC underflow
// watchdog, DCN 4.01 DP/HDMI hardware DPMS blank/unblank, F1A idle-sleep
// assertion, and S3 sleep/abort/wake lifecycle.

#include "GarnetPrimaryFramebufferInternal.hpp"

#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/amdgpu_init.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_smu.h"
#include "amd/garnet_vcn_pstate_guard_pure.h"
#include "amd/native_disp.h"
#include "amd/native_s1c.h"
#include "amd/smu_dal.h"
#include "amd/garnet_s3_driver_pure.h"
#include "amd/garnet_s3_pm_pure.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn_display_pipe.h"
#include "dcn/dcn41_ddc_pad_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_fams2_runtime.h"
#include "dcn/dcn41_hpd_pure.h"
#include "dcn/dcn41_i2c_aux_xfer.hpp"

using namespace garnet_primary_fb_internal;

namespace {

constexpr uint32_t kUclkWatchdogPeriodMs = 50u;
constexpr uint8_t  kUclkRecoveryLimit    = 3u;

amdgpu::DeviceContext *awake_uclk_device(GarnetDriver *driver, const amdgpu::SmuSeq &smu) {
    if (!smu.held || !driver) return nullptr;
    auto *dev = driver->deviceContext();
    const auto *bringup = driver->bringupContext();
    if (!dev || !dev->smuOnline || !bringup || bringup->dev != dev) return nullptr;
    if (bringup->smu.sleepPending || bringup->smu.wakeUnverified || dev->graphicsPowerQuarantined()) {
        return nullptr;
    }
    if (amdgpu::smu_display_wake_pin_allowed(bringup->smu)) return nullptr;
    return dev;
}

struct PrimaryUclkPstateCtx {
    GarnetDriver                 *driver { nullptr };
    const rdna4aux::ActiveOutput *output { nullptr };
    uint64_t                      ownerId { 0ull };
    uint32_t                      maxDispClkKhz { 0u };
    uint32_t                      maxDppClkKhz { 0u };
    const char                   *tag { "primaryfb-pstate" };
    bool                          requireAwakeCheck { false };
};

amdgpu::vcn5::PrimaryUclkPstateOps make_uclk_pstate_ops(PrimaryUclkPstateCtx *ctx) {
    amdgpu::vcn5::PrimaryUclkPstateOps ops {};
    ops.ctx = ctx;
    ops.pinUclkTop = [](void *c) -> bool {
        auto *p = static_cast<PrimaryUclkPstateCtx *>(c);
        if (!p || !p->driver || !p->driver->deviceContext() || !p->driver->deviceContext()->smuOnline) {
            return false;
        }
        amdgpu::SmuSeq smu;
        if (!smu.held) return false;
        return amdgpu::smu_pin_uclk_top(*p->driver->deviceContext()) == kIOReturnSuccess;
    };
    ops.unpinUclk = [](void *c) -> bool {
        auto *p = static_cast<PrimaryUclkPstateCtx *>(c);
        if (!p || !p->driver) return false;
        amdgpu::SmuSeq smu;
        if (!smu.held) return false;
        amdgpu::DeviceContext *dev = p->requireAwakeCheck
            ? awake_uclk_device(p->driver, smu)
            : p->driver->deviceContext();
        if (!dev || !dev->smuOnline) return false;
        return amdgpu::smu_set_uclk_hard_min(*dev, 0u) == kIOReturnSuccess;
    };
    ops.setDalPstateAllow = [](void *c, bool allow) {
        auto *p = static_cast<PrimaryUclkPstateCtx *>(c);
        if (!p || !p->driver) return;
        amdgpu::SmuSeq smu;
        if (!smu.held) return;
        amdgpu::DeviceContext *dev = p->requireAwakeCheck
            ? awake_uclk_device(p->driver, smu)
            : p->driver->deviceContext();
        if (!dev || !dev->smuOnline) return;
        const kern_return_t rc = amdgpu::smu_dal_set_uclk_pstate_allow(*dev, allow);
        if (rc != kIOReturnSuccess) {
            RDNA4LOG("primary-fb: DALSMC SetUclkPstateAllow(%u) rc=0x%x",
                     allow ? 1u : 0u, static_cast<unsigned>(rc));
        }
    };
    ops.readDramState = [](void *c) -> uint32_t {
        auto *p = static_cast<PrimaryUclkPstateCtx *>(c);
        if (!p || !p->driver || rdna4dcn::bind(p->driver) != 0u) return 0xFFFFFFFFu;
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, p->ownerId);
        if (!txn.ok) return 0xFFFFFFFFu;
        PrimaryHwCookie cookie { p->driver, p->output, p->tag, p->maxDispClkKhz, p->maxDppClkKhz };
        const rdna4det::Hw detHw = make_det_hw(&cookie);
        return detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, amdgpu::vcn5::kSeg2DramStateCntl) : 0xFFFFFFFFu;
    };
    ops.writeDramState = [](void *c, uint32_t val) -> bool {
        auto *p = static_cast<PrimaryUclkPstateCtx *>(c);
        if (!p || !p->driver || rdna4dcn::bind(p->driver) != 0u) return false;
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, p->ownerId);
        if (!txn.ok) return false;
        PrimaryHwCookie cookie { p->driver, p->output, p->tag, p->maxDispClkKhz, p->maxDppClkKhz };
        const rdna4det::Hw detHw = make_det_hw(&cookie);
        return detHw.wrSeg2 && detHw.wrSeg2(detHw.cookie, amdgpu::vcn5::kSeg2DramStateCntl, val);
    };
    return ops;
}

} // namespace

void AMDGarnetPrimaryFramebuffer::syncFams2AtomicsLocked() {
    const uint32_t live = (fFams2.fams2Armed || fFams2.subvpArmed ||
                           fFams2.mallTouched || fFams2.dalsmcArmed) ? 1u : 0u;
    __atomic_store_n(&fFams2Live, live, __ATOMIC_SEQ_CST);
    __atomic_store_n(&fSubvpActive, fFams2.subvpArmed ? 1u : 0u, __ATOMIC_SEQ_CST);
}

void AMDGarnetPrimaryFramebuffer::publishSubvpStatusLocked(GarnetDriver *driver, const char *status) {
    if (!status) status = "off";
    GarnetDriver *d = driver ? driver : retainOwnerDriver();
    if (!d) return;
    d->setProperty("Garnet,SubVP", status);
    if (!driver) d->release();
}

rdna4pwr::Fams2ModeProof AMDGarnetPrimaryFramebuffer::currentFams2ProofLocked() const {
    return rdna4fams2rt::kernel_build_proof(
        fFams2, fFams2Allowed && !fVrr.active && !rdna4dcn::vrrAnyPipeActive(),
        fModeGeneration, fUclkUnpinTripped);
}

uint32_t AMDGarnetPrimaryFramebuffer::currentDetBytesLocked() const {
    if (fFams2.a3Applied && fFams2.mainDetSegs > 0u) {
        return fFams2.mainDetSegs * 65536u;
    }
    return fDet0Expanded ? rdna4pwr::kDet0ExpandedBytes : 0u;
}

void AMDGarnetPrimaryFramebuffer::resetFams2AfterWakeLocked() {
    const bool tripped = fFams2.underflowLatched;
    fFams2 = {};
    fFams2.underflowLatched = tripped;
    syncFams2AtomicsLocked();
    publishSubvpStatusLocked(nullptr, fSubvpStage == rdna4pwr::SubvpStage::kOff
                                          ? "off"
                                          : (tripped ? "fallback:underflow" : "fallback:wake"));
}

void AMDGarnetPrimaryFramebuffer::disarmFams2Locked(GarnetDriver *driver,
                                                    rdna4fams2rt::DisarmReason reason,
                                                    bool pinUclk) {
    if (!fFams2.fams2Armed && !fFams2.subvpArmed &&
        !fFams2.mallTouched && !fFams2.dalsmcArmed) {
        if (reason == rdna4fams2rt::DisarmReason::Underflow) fFams2.underflowLatched = true;
        return;
    }
    GarnetDriver *d = driver ? driver : retainOwnerDriver();
    const bool ownDrv = (driver == nullptr && d != nullptr);
    const uint32_t oldMainMask = fFams2.mainPipeMask ? fFams2.mainPipeMask : (1u << activeOtg());
    const uint32_t oldPhantomMask = fFams2.phantomPipeMask
                                        ? fFams2.phantomPipeMask
                                        : ((fFams2.phantomPipe < rdna4det::kNumPipes)
                                               ? (1u << fFams2.phantomPipe)
                                               : 0u);
    PrimaryHwCookie cookie { d, &fActiveOutput, "primaryfb-fams2-disarm", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4det::Hw hw = make_det_hw(&cookie);
    const rdna4fams2rt::DisarmResult dr =
        rdna4fams2rt::kernel_disarm(fFams2, d, getRegistryEntryID(), hw, reason, pinUclk);
    for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
        if ((oldPhantomMask & (1u << p)) != 0u && (oldMainMask & (1u << p)) == 0u && p != activeOtg()) {
            amdgpu::smu_dal_clear_pipe_display_clocks(p);
        }
    }
    if (pinUclk) {
        if (dr.uclkPinned) {
            fUclkFloor = UclkFloor::Pinned;
            fUclkPinned = true;
            if (d && d->deviceContext() && !amdgpu::smu_uclk_is_unpinned(*d->deviceContext())) {
                PrimaryUclkPstateCtx pctx {
                    d, &fActiveOutput, getRegistryEntryID(),
                    fMaxDispClkKhz, fMaxDppClkKhz, "primaryfb-disarm-pstate", false
                };
                uint32_t before = 0u, after = 0u;
                (void)amdgpu::vcn5::pin_uclk_and_force_pstate_allow(
                    make_uclk_pstate_ops(&pctx), /*alreadyPinned=*/true, &before, &after);
                if (before != after) {
                    RDNA4LOG("primary-fb: DCHUBBUB_ARB_DRAM_STATE_CNTL %#010x -> %#010x (forceAllow=1)",
                             before, after);
                }
            }
        } else if (fUclkFloor == UclkFloor::MayBeLowered) {
            fUclkUnpinTripped = true;
        }
    }
    syncFams2AtomicsLocked();
    publishSubvpStatusLocked(d, rdna4fams2rt::subvp_disarm_status_string(fSubvpStage, reason));
    if (ownDrv) d->release();
}

void AMDGarnetPrimaryFramebuffer::configureDetForActivePipe(GarnetDriver *driver, uint32_t targetDetSegs) {
    if (!driver || !fDet0Allowed || rdna4dcn::autoSecondaryIsActive()) return;
    if (rdna4dcn::bind(driver) != 0u) return;
    auto *dev = driver->deviceContext();
    if (!dev) return;
    const uint32_t otg = activeOtg();
    const uint32_t segs = targetDetSegs ? targetDetSegs : rdna4det::kTargetDet0Segs;

    amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
    amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) return;

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-det", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4det::Hw hw = make_det_hw(&cookie);
    const rdna4det::ExpandResult er = rdna4det::expand_single_pipe_det(hw, otg, segs);
    if (er.status == rdna4det::kOk || er.status == rdna4det::kAlreadyExpanded) {
        fDet0Expanded = (er.det0After >= rdna4det::kTargetDet0Segs);
    }
}

void AMDGarnetPrimaryFramebuffer::configureDmlFams2AndDetLocked(
    GarnetDriver *driver, const rdna4edidmodes::DetailedTiming *overrideTiming, bool dscEnabled) {
    if (!driver || !fPci || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    if (fUclkFloor == UclkFloor::MayBeLowered && !pinUclkForModesetLocked(driver)) return;
    auto *dev = driver->deviceContext();
    if (!dev) return;
    // Hold DF C-state disallow and GFXOFF wake strictly outside DisplayLeaseGuard / rdna4_display_txn
    // so live DET/CRB/FAMS2/SubVP mutations never race DF C-state or GFXOFF entry.
    amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
    amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
    if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed) {
        disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/false);
    }

    rdna4edidmodes::DetailedTiming timing {};
    if (overrideTiming) {
        timing = *overrideTiming;
    } else if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &timing)) {
        timing = {};
    }

    // Compute effective cursor footprint for the active (possibly just-switched) mode dims
    // under fCursorLock before reprogramCursorAfterModeset() uploads the rescaled surface.
    auto snapshotEffectiveCursor = [&](bool *visOut, uint32_t *wOut, uint32_t *hOut) {
        if (!fCursorLock) {
            *visOut = false;
            *wOut = 0u;
            *hOut = 0u;
            return;
        }
        uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
        loadActiveModeDims(&timingW, &timingH, &scaledW, &scaledH);
        IOLockLock(fCursorLock);
        const bool vis = fCursorVisible && !fCursorDpmsSuspended &&
                         (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u);
        uint32_t w = fCursorW;
        uint32_t h = fCursorH;
        if (fCursorRawW > 0u && fCursorRawH > 0u &&
            (timingW != fCursorPackedTimingW || timingH != fCursorPackedTimingH ||
             scaledW != fCursorPackedScaledW || scaledH != fCursorPackedScaledH)) {
            rdna4cursor::scale_cursor_dims(
                fCursorRawW, fCursorRawH, fCursorRawHotX, fCursorRawHotY,
                scaledW, scaledH, timingW, timingH, &w, &h, nullptr, nullptr);
        }
        IOLockUnlock(fCursorLock);
        *visOut = vis;
        *wOut = w;
        *hOut = h;
    };

    rdna4fams2rt::KernelCursorSnapshot cursorSnap {};
    snapshotEffectiveCursor(&cursorSnap.visible, &cursorSnap.width, &cursorSnap.height);

    ++fModeGeneration;
    if (fModeGeneration == 0ull) fModeGeneration = 1ull;

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-fams2", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4det::Hw detHw = make_det_hw(&cookie);

    uint32_t pitchPixels = 0u;
    const uint32_t otg = activeOtg();
    if (fActiveOutput.found && otg < rdna4det::kNumPipes && detHw.rdSeg2) {
        const uint32_t rawPitch = detHw.rdSeg2(
            detHw.cookie, rdna4fams2rt::kSeg2HubpReq0SurfPitch + otg * rdna4det::kSeg2HubpStride);
        if (rawPitch != 0u && rawPitch != 0xFFFFFFFFu) {
            const uint32_t hwPitch = (rawPitch & 0x3FFFu) + 1u;
            if (hwPitch >= timing.width && (hwPitch % 32u) == 0u) pitchPixels = hwPitch;
        }
    }
    if (pitchPixels == 0u && timing.width > 0u) {
        rdna4fbprimary::PixelSpec px {};
        if (!overrideTiming &&
            rdna4fbprimary::pixelSpecForMode(fModes, fCurrentMode, fCurrentDepth, true, &px, allow30BitLocked()) &&
            px.bytesPerRow >= timing.width * 4u) {
            pitchPixels = px.bytesPerRow / 4u;
        } else {
            pitchPixels = ((timing.width * 4u + 255u) & ~255u) / 4u;
        }
    }

    rdna4fams2rt::KernelArmParams params {};
    params.driver         = driver;
    params.hw             = detHw;
    params.ownerId        = getRegistryEntryID();
    params.modeGeneration = fModeGeneration;
    params.output         = fActiveOutput;
    params.dpcd           = fDpcdCaps;
    params.timing         = timing;
    params.pitchPixels    = pitchPixels;
    params.activeLinkRate = fTrainedLinkRate;
    params.bpc            = fLinkBpc;
    params.outputYCbCr420 = !fActiveOutput.isDp &&
                            (fHdmiPrior.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
    params.dscSlices      = dscEnabled ? fDscSlices : 0u;
    params.dscBppX16      = dscEnabled ? fDscBppX16 : 0u;
    params.dscEnabled     = dscEnabled;
    params.isHdmiFrl      = !fActiveOutput.isDp &&
                            (fHdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
    params.odmCombined    = fOdmCombined;
    params.partnerPipe    = fOdmCombined
                                ? __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE)
                                : rdna4fams2rt::kNoPipe;
    params.det0Allowed    = fDet0Allowed;
    params.fams2Allowed   = fFams2Allowed && !fVrr.active && !rdna4dcn::vrrAnyPipeActive();
    params.mallAllowed    = fMallAllowed && !fVrr.active && !rdna4dcn::vrrAnyPipeActive();
    params.subvpStage     = fSubvpStage;
    params.cursor         = cursorSnap;

    // Dekker barrier: publish live flag before checking transition block so disarmFams2ForSleep sees us.
    __atomic_store_n(&fFams2Live, 1u, __ATOMIC_SEQ_CST);
    if (garnet_primary_fb_transitions_blocked()) {
        syncFams2AtomicsLocked();
        return;
    }

    const rdna4fams2rt::ArmResult arm = rdna4fams2rt::kernel_configure_mode(fFams2, params);
    if (fFams2.subvpArmed) {
        const uint32_t fallbackPclkKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
        const uint32_t count = (fFams2.armedStreamCount > 0u && fFams2.armedStreamCount <= rdna4fams2::kPipeCount)
                                   ? fFams2.armedStreamCount
                                   : 1u;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t p = (i == 0u && fFams2.streamPhantomPipes[0] == rdna4fams2rt::kNoPipe)
                                   ? fFams2.phantomPipe
                                   : fFams2.streamPhantomPipes[i];
            if (p < rdna4det::kNumPipes && (fFams2.mainPipeMask & (1u << p)) == 0u && p != otg) {
                const uint32_t phPclkKhz = fFams2.streamPixelKHz[i] ? fFams2.streamPixelKHz[i] : fallbackPclkKhz;
                uint32_t phDispKhz = 0u, phDppKhz = 0u;
                rdna4dal::pipe_clock_floors_for_mode(phPclkKhz, false, &phDispKhz, &phDppKhz);
                amdgpu::smu_dal_record_pipe_display_clocks(p, phDispKhz, phDppKhz);
            }
        }
    }
    syncFams2AtomicsLocked();
    publishSubvpStatusLocked(driver, rdna4fams2rt::subvp_status_string(
                                         fSubvpStage, arm.outcome,
                                         fFams2.underflowLatched || fUclkUnpinTripped));

    if (fFams2.subvpArmed && fCursorLock) {
        bool curVis = false;
        uint32_t curW = 0u, curH = 0u;
        snapshotEffectiveCursor(&curVis, &curW, &curH);
        if (!rdna4cursor::mall_cursor_subvp_eligible(curVis, curW, curH)) {
            disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::CursorIneligible, /*pinUclk=*/false);
            RDNA4LOG("primary-fb: SubVP disarmed after cursor update (%ux%u)", curW, curH);
        }
    }

    if (arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only ||
        arm.outcome == rdna4fams2rt::ArmOutcome::kFams2Armed ||
        arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed ||
        arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage1Mmio ||
        arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage2Dmub ||
        arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage3Dalsmc) {
        fDet0Expanded = (fFams2.mainDetSegs >= rdna4det::kTargetDet0Segs);
        return;
    }

    if (arm.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
        fDet0Allowed && !fDet0Expanded && !rdna4dcn::autoSecondaryIsActive()) {
        rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
        if (txn.ok) {
            const rdna4det::ExpandResult er =
                rdna4det::expand_single_pipe_det(detHw, otg, rdna4det::kTargetDet0Segs);
            if (er.status == rdna4det::kOk || er.status == rdna4det::kAlreadyExpanded) {
                fDet0Expanded = true;
                RDNA4LOG("primary-fb: DCN41 DET%u CRB %s: %u -> %u segs (%u KiB, compbuf=%u segs)",
                         otg, er.status == rdna4det::kOk ? "expanded" : "already expanded",
                         er.det0Before, er.det0After, er.det0After * 64u, er.compbufCur);
            }
        }
    }
}

void AMDGarnetPrimaryFramebuffer::optimizeDet0AndUclkLocked(GarnetDriver *driver) {
    if (!driver || !fPci || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        garnet_primary_fb_transitions_blocked()) {
        return;
    }
    rdna4edidmodes::DetailedTiming timing {};
    const bool haveTiming = rdna4fbprimary::modeForId(fModes, fCurrentMode, &timing);
    const bool dscEnabled = fDscOn || ((fDpcdCaps.curDscEnable & 1u) != 0u);
    configureDmlFams2AndDetLocked(driver, haveTiming ? &timing : nullptr, dscEnabled);
    updateUclkPolicyLocked(driver, haveTiming ? &timing : nullptr, dscEnabled);
}

bool AMDGarnetPrimaryFramebuffer::prepareForSecondaryDisplay(GarnetDriver *driver,
                                                             uint32_t secondarySegs) {
    if (!driver || !fFbLock || !fPci ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        garnet_primary_fb_transitions_blocked()) {
        return false;
    }

    bool ok = true;
    IOLockLock(fFbLock);
    if (!fPci || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        garnet_primary_fb_transitions_blocked()) {
        IOLockUnlock(fFbLock);
        return false;
    }

    // 1. Pin UCLK strictly outside any display lease so SmuSeq never nests inside rdna4_display_txn.
    auto *dev = driver->deviceContext();
    if (!dev) {
        IOLockUnlock(fFbLock);
        return false;
    }
    if (dev->smuOnline &&
        (fUclkFloor != UclkFloor::Pinned || amdgpu::smu_uclk_is_unpinned(*dev))) {
        if (!pinUclkForModesetLocked(driver)) {
            IOLockUnlock(fFbLock);
            return false;
        }
    }

    // Hold DF C-state disallow and GFXOFF wake strictly outside display leases across FAMS2 disarm,
    // VRR teardown, and live primary DET shrink so OTG0 VUPDATE never races SMU power-gating.
    {
        amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
        amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);

        // 2. Disarm FAMS2 / SubVP before shrinking primary DET or activating a second pipe.
        if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed) {
            disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/false);
        }
        ++fUclkWatchGeneration;

        // secondarySegs == 0u: UCLK re-pin and FAMS2 disarm only (used before unblanking a
        // secondary plane whose DET segments are already allocated, even while primary is blanked).
        if (secondarySegs != 0u) {
            // 2b. Disarm active primary VRR before shrinking DET or activating a secondary display head
            //     so multi-head CRB/DET updates never race extended VRR vtotal or corrupt secondary bringup.
            if (rdna4hdmiauto::should_disarm_primary_vrr_for_secondary(fVrr.active) && fActiveOutput.found) {
                if (rdna4dcn::bind(driver) != 0u) {
                    ok = false;
                } else {
                    rdna4_display_txn vrrTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                    if (!vrrTxn.ok) {
                        ok = false;
                    } else {
                        PrimaryHwCookie vrrCookie {
                            driver, &fActiveOutput, "primaryfb-sec-vrr-off", fMaxDispClkKhz, fMaxDppClkKhz
                        };
                        const rdna4modeset::Hw msHw = make_modeset_hw(&vrrCookie);
                        rdna4edidmodes::DetailedTiming cur {};
                        const uint32_t vTot = rdna4fbprimary::modeForId(fModes, fCurrentMode, &cur)
                                                  ? static_cast<uint32_t>(cur.vTotal())
                                                  : 0u;
                        if (fActiveOutput.isDp && fActiveOutput.auxValid) {
                            const uint8_t auxIdx = static_cast<uint8_t>(fActiveOutput.aux);
                            rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
                            if (auxTxn.held()) {
                                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                                rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, "secondary-display");
                                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
                            } else {
                                rdna4aux::ActiveOutput noAuxOut = fActiveOutput;
                                noAuxOut.auxValid = false;
                                rdna4dcn::vrrTeardown(this, fVrr, msHw, noAuxOut, vTot, "secondary-display");
                            }
                        } else {
                            rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, "secondary-display");
                        }
                    }
                }
            }

            // 3. Shrink expanded single-monitor DET / Inline DCC COMPBUF if needed so primary + secondary fit within 21 CRB segs.
            const uint32_t otg = activeOtg();
            if (ok && otg < rdna4det::kNumPipes && rdna4dcn::bind(driver) == 0u) {
                PrimaryLeaseHolder lease(getRegistryEntryID());
                if (!lease.ensure()) {
                    RDNA4LOG("primary-fb: prepare for secondary deferred (display lease busy, otg=%u)", otg);
                    ok = false;
                } else {
                    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-sec-prep",
                                             fMaxDispClkKhz, fMaxDppClkKhz, &lease };
                    const rdna4det::Hw detHw = make_det_hw(&cookie);
                    const uint32_t optcSrc = detHw.rdSeg2(
                        detHw.cookie, rdna4det::kSeg2Optc0DataSrcSel + otg * rdna4det::kSeg2OdmStride);
                    const rdna4hdmiauto::PrimaryPipeTopology topo =
                        rdna4hdmiauto::decode_primary_pipe_topology(otg, optcSrc);
                    const uint32_t priPipe = (topo.primaryPipe < rdna4det::kNumPipes) ? topo.primaryPipe : otg;
                    const uint32_t priDetRaw = detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2Det0Ctrl + priPipe);
                    const uint32_t partnerDetRaw = topo.odmActive
                        ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2Det0Ctrl + topo.partnerPipe)
                        : 0u;
                    const uint32_t compRaw = detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2CompbufCtrl);
                    const uint32_t secReq = (secondarySegs >= rdna4hdmiauto::kMinSecondaryDetSegs)
                        ? secondarySegs : rdna4hdmiauto::kMinSecondaryDetSegs;

                    const rdna4hdmiauto::PrimaryDetShrinkPlan shrink =
                        rdna4hdmiauto::plan_primary_det_shrink_for_secondary(
                            priPipe, priDetRaw, topo.odmActive, topo.partnerPipe, partnerDetRaw,
                            compRaw, secReq, rdna4hdmiauto::kMinPrimaryDetSegs);
                    if (!shrink.feasible) {
                        RDNA4LOG("primary-fb: cannot shrink DET%u for secondary display "
                                 "(pri=%#010x partner=%#010x odm=%u compbuf=%#010x)",
                                 priPipe, priDetRaw, partnerDetRaw, topo.odmActive ? 1u : 0u, compRaw);
                        ok = false;
                    } else if (shrink.needsShrink) {
                        rdna4det::DetDiag diag {};
                        const rdna4det::Status st = rdna4det::program_multi_pipe_det(
                            detHw, shrink.crbPlan, rdna4det::kDetPollBudgetUs, &diag);
                        if (st != rdna4det::kOk) {
                            RDNA4LOG("primary-fb: DET%u shrink for secondary failed status=%u block=%u "
                                     "target=%u raw=%#x->%#x compbuf=%#x",
                                     priPipe, static_cast<unsigned>(st), diag.failedBlock, diag.targetSegs,
                                     diag.rawBefore, diag.rawAfter, diag.compbufAfter);
                            ok = false;
                        } else {
                            fDet0Expanded = (shrink.targetPrimarySegs >= rdna4det::kTargetDet0Segs);
                            fFams2.mainDetSegs = shrink.targetPrimarySegs;
                            RDNA4LOG("primary-fb: shrank DET%u for secondary display -> %u segs "
                                     "(partner=%u compbuf=%u)",
                                     priPipe, shrink.targetPrimarySegs, shrink.targetPartnerSegs,
                                     shrink.compbufSegs);
                        }
                    }
                }
            } else {
                ok = false;
            }
        }
    }

    IOLockUnlock(fFbLock);
    syncUclkWatchdog();
    return ok;
}

void AMDGarnetPrimaryFramebuffer::onSecondaryDisplayInactive(GarnetDriver *driver) {
    if (!driver || !fFbLock || !fPci ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        garnet_primary_fb_transitions_blocked()) {
        return;
    }

    bool reoptimized = false;
    bool notifyDriverPm = false;
    bool dpmsBlankedSnap = false;
    IOLockLock(fFbLock);
    if (fPci && fDriverReady &&
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
        !garnet_primary_fb_transitions_blocked()) {
        dpmsBlankedSnap = fDpmsBlanked;
        notifyDriverPm = true;
        if (fDpmsBlanked) {
            // Re-evaluate DPMS UCLK unpin once secondary scanout finishes blanking or unplugs.
            updateUclkPolicyLocked(driver);
            reoptimized = true;
        } else if (!rdna4dcn::autoSecondaryIsActive()) {
            if (rdna4hdmiauto::should_rearm_primary_vrr_after_secondary(
                    /*secondaryActive=*/false, fVrr.active, fVrr.caps.supported,
                    rdna4vrr::should_arm_hardware(fVrr.gateEnabled, fVrr.osEnabled, fVrr.forceArm))) {
                rdna4edidmodes::DetailedTiming curTiming {};
                if (rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming)) {
                    syncAudioAndVrrLocked(driver, curTiming);
                }
            }
            fDet0Expanded = false;
            optimizeDet0AndUclkLocked(driver);
            reoptimized = true;
        } else if (rdna4dcn::autoSecondaryScanoutLit() &&
                   !fVrr.active && !rdna4dcn::vrrAnyPipeActive()) {
            // Secondary bringup/modeset/unblank settled with committed OTG timing; re-evaluate
            // multi-stream DML 2.1 FAMS2 v2.1 UCLK P-state switching (fails closed if unsupported).
            optimizeDet0AndUclkLocked(driver);
            reoptimized = true;
        }
    }
    IOLockUnlock(fFbLock);

    if (notifyDriverPm) {
        driver->notePrimaryDisplayActive(!dpmsBlankedSnap);
    }
    if (reoptimized) {
        syncUclkWatchdog();
    }
}

bool AMDGarnetPrimaryFramebuffer::disarmFams2ForVrr(GarnetDriver *driver) {
    if (!fFbLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return false;
    bool ok = true;
    IOLockLock(fFbLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || garnet_primary_fb_transitions_blocked()) {
        ok = false;
    } else {
        const bool fams2Busy = fFams2.fams2Armed || fFams2.subvpArmed ||
                               fFams2.mallTouched || fFams2.dalsmcArmed;
        if (fUclkFloor == UclkFloor::MayBeLowered) {
            if (!driver || !pinUclkForModesetLocked(driver)) {
                ok = false;
            }
        }
        if (ok && fams2Busy) {
            ++fUclkWatchGeneration;
            disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::VrrActive, /*pinUclk=*/false);
            if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.dalsmcArmed) {
                ok = false;
            }
        }
    }
    IOLockUnlock(fFbLock);
    syncUclkWatchdog();
    return ok;
}

void AMDGarnetPrimaryFramebuffer::onVrrInactive(GarnetDriver *driver) {
    if (!driver || !fFbLock || !fPci ||
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        garnet_primary_fb_transitions_blocked()) {
        return;
    }
    bool reoptimized = false;
    IOLockLock(fFbLock);
    if (fPci && fDriverReady && !fDpmsBlanked &&
        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
        !garnet_primary_fb_transitions_blocked() &&
        !fVrr.active && !rdna4dcn::vrrAnyPipeActive()) {
        optimizeDet0AndUclkLocked(driver);
        reoptimized = true;
    }
    IOLockUnlock(fFbLock);
    if (reoptimized) {
        syncUclkWatchdog();
    }
}

bool AMDGarnetPrimaryFramebuffer::pinUclkForModesetLocked(GarnetDriver *driver) {
    if (!driver || !driver->deviceContext() || !driver->deviceContext()->smuOnline) return false;
    auto &dev = *driver->deviceContext();
    const bool alreadyPinned = (fUclkFloor == UclkFloor::Pinned && fUclkPinned &&
                                !amdgpu::smu_uclk_is_unpinned(dev));
    PrimaryUclkPstateCtx pctx {
        driver, &fActiveOutput, getRegistryEntryID(),
        fMaxDispClkKhz, fMaxDppClkKhz, "primaryfb-uclk-pin", false
    };
    uint32_t before = 0u, after = 0u;
    if (amdgpu::vcn5::pin_uclk_and_force_pstate_allow(
            make_uclk_pstate_ops(&pctx), alreadyPinned, &before, &after)) {
        fUclkFloor  = UclkFloor::Pinned;
        fUclkPinned = true;
        if (before != after) {
            RDNA4LOG("primary-fb: DCHUBBUB_ARB_DRAM_STATE_CNTL %#010x -> %#010x (forceAllow=1)",
                     before, after);
        }
        return true;
    }
    return false;
}

void AMDGarnetPrimaryFramebuffer::updateUclkPolicyLocked(GarnetDriver *driver,
                                                         const rdna4edidmodes::DetailedTiming *overrideTiming,
                                                         bool dscEnabled) {
    if (!driver || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
        garnet_primary_fb_transitions_blocked()) {
        return;
    }
    auto *dev = driver->deviceContext();
    if (!dev || !dev->smuOnline) return;

    const bool secondaryActive = rdna4dcn::autoSecondaryIsActive();
    const bool secondaryLit = rdna4dcn::autoSecondaryScanoutLit();
    const bool vcnActive = (driver->bringupContext() != nullptr) &&
                           amdgpu::vcn5::is_active(*driver->bringupContext());
    if (garnets3::dpms_may_unpin_uclk(fDpmsBlanked, secondaryLit,
                                      fDpmsAllowed, fUclkForcePin, vcnActive)) {
        if (fUclkFloor == UclkFloor::MayBeLowered && !fUclkPinned &&
            amdgpu::smu_uclk_is_unpinned(*dev)) {
            return;
        }
        PrimaryUclkPstateCtx pctx {
            driver, &fActiveOutput, getRegistryEntryID(),
            fMaxDispClkKhz, fMaxDppClkKhz, "primaryfb-dpms-unpin", true
        };
        uint32_t before = 0u, after = 0u;
        if (amdgpu::vcn5::clear_pstate_force_and_unpin_uclk(
                make_uclk_pstate_ops(&pctx), &before, &after)) {
            fUclkFloor  = UclkFloor::MayBeLowered;
            fUclkPinned = false;
            if (before != after) {
                RDNA4LOG("primary-fb: DCHUBBUB_ARB_DRAM_STATE_CNTL %#010x -> %#010x (forceAllow=0, dpms)",
                         before, after);
            }
        }
        return;
    }
    if (fDpmsBlanked) return;

    rdna4edidmodes::DetailedTiming timing {};
    if (overrideTiming) {
        timing = *overrideTiming;
    } else if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &timing)) {
        timing = {};
    }

    const uint32_t hActive = timing.width;
    const uint32_t hTotal  = static_cast<uint32_t>(timing.hTotal());
    const uint32_t vActive = timing.height;
    const uint32_t vTotal  = static_cast<uint32_t>(timing.vTotal());
    const uint64_t pclkHz  = timing.pixelClockHz;
    const uint32_t detBytes = currentDetBytesLocked();
    const uint32_t detBufUs = rdna4pwr::det0_buffer_us(detBytes, hActive, hTotal, pclkHz);
    const uint32_t vbUs     = rdna4pwr::vblank_us(vActive, vTotal, hTotal, pclkHz);
    const rdna4pwr::Fams2ModeProof fams2Proof = currentFams2ProofLocked();
    const uint32_t otg = activeOtg();
    const bool singleDisplaySafe =
        !secondaryActive &&
        rdna4pwr::uclk_unpin_safe_for_mode(
            fUclkForcePin, fDet0Expanded, dscEnabled, detBufUs, vbUs, fams2Proof);
    // Multi-display UCLK unpin is permitted strictly when DML 2.1 multi-stream FAMS2 v2.1
    // is armed and proven across all active pipes (never via single-pipe legacy DET0 fallback).
    const bool multiStreamFams2Safe =
        secondaryActive && !fUclkForcePin &&
        rdna4pwr::fams2_proof_valid(fams2Proof) &&
        fFams2.armedStreamCount >= 2u;
    const bool safe = (singleDisplaySafe || multiStreamFams2Safe) &&
                      !fUclkUnpinTripped &&
                      !fVrr.active && !rdna4dcn::vrrAnyPipeActive() &&
                      otg < rdna4det::kNumPipes;
    const uint32_t watchOtgMask = (fFams2.activeOtgMask != 0u)
                                      ? fFams2.activeOtgMask
                                      : ((otg < rdna4det::kNumPipes) ? (1u << otg) : 0u);

    bool needFams2Disarm = false;
    if (fUclkFloor != UclkFloor::Pinned) {
        if (!pinUclkForModesetLocked(driver)) {
            fUclkUnpinTripped = true;
            needFams2Disarm = true;
            RDNA4LOG("primary-fb: UCLK floor not confirmed; dynamic UCLK disabled");
        }
    }

    if (!needFams2Disarm) {
        ++fUclkWatchGeneration;
        if (safe && fUclkTimer && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
            fUclkRecoveryAttempts = 0u;
            PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-uclk", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4det::Hw detHw = make_det_hw(&cookie);
            bool cleared = false;
            bool pstateForceCleared = false;
            bool otgGeomMismatch = false;
            uint32_t liveOtgW = 0u, liveOtgH = 0u;
            uint32_t dramBefore = 0u, dramAfter = 0u;
            if (rdna4dcn::bind(driver) == 0u) {
                rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                if (txn.ok) {
                    bool otgGeomOk = true;
                    if (detHw.rdSeg2 && otg < rdna4det::kNumPipes && hActive > 0u && vActive > 0u) {
                        const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
                        const uint32_t otgCtrl = detHw.rdSeg2(detHw.cookie, rdna4modeset::kSeg2Otg0Control + ob);
                        if (otgCtrl != 0xFFFFFFFFu && (otgCtrl & rdna4det::kOtgActiveMask) != 0u) {
                            const uint32_t rawH  = detHw.rdSeg2(detHw.cookie, rdna4modeset::kSeg2Otg0HTotal + ob);
                            const uint32_t rawHB = detHw.rdSeg2(detHw.cookie, rdna4modeset::kSeg2Otg0HBlankSE + ob);
                            const uint32_t rawV  = detHw.rdSeg2(detHw.cookie, rdna4modeset::kSeg2Otg0VTotal + ob);
                            const uint32_t rawVB = detHw.rdSeg2(detHw.cookie, rdna4modeset::kSeg2Otg0VBlankSE + ob);
                            if (rawH != 0xFFFFFFFFu && rawHB != 0xFFFFFFFFu &&
                                rawV != 0xFFFFFFFFu && rawVB != 0xFFFFFFFFu) {
                                const uint32_t hTot = (rawH & 0x7FFFu) + 1u;
                                const uint32_t hBS  = rawHB & 0x7FFFu;
                                const uint32_t hBE  = (rawHB >> 16) & 0x7FFFu;
                                const uint32_t vTot = (rawV & 0x7FFFu) + 1u;
                                const uint32_t vBS  = rawVB & 0x7FFFu;
                                const uint32_t vBE  = (rawVB >> 16) & 0x7FFFu;
                                if (hBS > hBE && hBS < hTot && vBS > vBE && vBS < vTot) {
                                    liveOtgW = hBS - hBE;
                                    liveOtgH = vBS - vBE;
                                    otgGeomOk = rdna4fbprimary::uclk_unpin_otg_geom_matches(
                                        true, liveOtgW, liveOtgH, hActive, vActive);
                                    otgGeomMismatch = !otgGeomOk;
                                }
                            }
                        }
                    }
                    cleared = otgGeomOk && (watchOtgMask != 0u);
                    for (uint32_t p = 0u; cleared && p < rdna4det::kNumPipes; ++p) {
                        if ((watchOtgMask & (1u << p)) != 0u) {
                            cleared = rdna4det::clear_optc_underflow_before_unpin(detHw, p);
                        }
                    }
                    if (cleared) {
                        amdgpu::vcn5::PrimaryUclkPstateOps dramOps {};
                        dramOps.ctx = const_cast<rdna4det::Hw *>(&detHw);
                        dramOps.readDramState = [](void *c) -> uint32_t {
                            const auto *h = static_cast<const rdna4det::Hw *>(c);
                            return (h && h->rdSeg2)
                                ? h->rdSeg2(h->cookie, amdgpu::vcn5::kSeg2DramStateCntl)
                                : 0xFFFFFFFFu;
                        };
                        dramOps.writeDramState = [](void *c, uint32_t val) -> bool {
                            const auto *h = static_cast<const rdna4det::Hw *>(c);
                            return h && h->wrSeg2 &&
                                   h->wrSeg2(h->cookie, amdgpu::vcn5::kSeg2DramStateCntl, val);
                        };
                        pstateForceCleared = amdgpu::vcn5::clear_pstate_force_allow(
                            dramOps, &dramBefore, &dramAfter);
                    }
                }
            }
            if (otgGeomMismatch) {
                RDNA4LOG("primary-fb: keeping UCLK pinned (live OTG%u %ux%u != timing %ux%u)",
                         otg, liveOtgW, liveOtgH, hActive, vActive);
                return;
            }
            if (dramBefore != dramAfter) {
                RDNA4LOG("primary-fb: DCHUBBUB_ARB_DRAM_STATE_CNTL %#010x -> %#010x (forceAllow=0, unpin)",
                         dramBefore, dramAfter);
            }
            uint32_t optcReg = 0xFFFFFFFFu;
            uint32_t failedOtg = otg;
            if (cleared && pstateForceCleared) {
                kern_return_t unpinRc = kIOReturnBusy;
                {
                    amdgpu::SmuSeq smu;
                    if (auto *smuDev = awake_uclk_device(driver, smu)) {
                        fUclkFloor  = UclkFloor::MayBeLowered;
                        fUclkPinned = false;
                        const kern_return_t dalRc = amdgpu::smu_dal_set_uclk_pstate_allow(*smuDev, true);
                        if (dalRc != kIOReturnSuccess) {
                            RDNA4LOG("primary-fb: DALSMC SetUclkPstateAllow(1) rc=0x%x",
                                     static_cast<unsigned>(dalRc));
                        }
                        unpinRc = amdgpu::smu_set_uclk_hard_min(*smuDev, 0u);
                    }
                }
                bool underflow = rdna4det::probe_optc_underflow(
                    detHw, otg, unpinRc == kIOReturnSuccess ? 250000u : 0u, &optcReg);
                if (!underflow && unpinRc == kIOReturnSuccess) {
                    for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
                        if (p == otg || (watchOtgMask & (1u << p)) == 0u) continue;
                        uint32_t sibReg = 0xFFFFFFFFu;
                        if (rdna4det::probe_optc_underflow(detHw, p, 0u, &sibReg)) {
                            underflow = true;
                            failedOtg = p;
                            optcReg = sibReg;
                            break;
                        }
                    }
                }
                if (unpinRc == kIOReturnSuccess && !underflow) {
                    scheduleUclkWatchdogLocked();
                    RDNA4LOG("primary-fb: UCLK unpinned cleanly with %u KiB DET%u (%ux%u, streams=%u, otgMask=0x%x, dsc=%u, fams2=%u, detBuf=%u us, vblank=%u us)",
                             detBytes / 1024u, otg, hActive, vActive,
                             fFams2.armedStreamCount ? fFams2.armedStreamCount : 1u,
                             watchOtgMask, dscEnabled ? 1u : 0u,
                             rdna4pwr::fams2_proof_valid(fams2Proof) ? 1u : 0u, detBufUs, vbUs);
                    return;
                }
                ++fUclkRecoveryAttempts;
                (void)pinUclkForModesetLocked(driver);
            }
            fUclkUnpinTripped = true;
            if (fUclkFloor == UclkFloor::MayBeLowered) {
                scheduleUclkWatchdogLocked();
            } else {
                needFams2Disarm = true;
            }
            RDNA4LOG("primary-fb: UCLK guard tripped (OPTC%u=%#010x, floor=%u); dynamic UCLK disabled",
                     failedOtg, optcReg, fUclkFloor == UclkFloor::Pinned ? 1u : 0u);
        } else if (fUclkFloor == UclkFloor::Pinned && !amdgpu::smu_uclk_is_unpinned(*dev)) {
            PrimaryUclkPstateCtx pctx {
                driver, &fActiveOutput, getRegistryEntryID(),
                fMaxDispClkKhz, fMaxDppClkKhz, "primaryfb-uclk-hold", false
            };
            uint32_t before = 0u, after = 0u;
            (void)amdgpu::vcn5::pin_uclk_and_force_pstate_allow(
                make_uclk_pstate_ops(&pctx), /*alreadyPinned=*/true, &before, &after);
            if (before != after) {
                RDNA4LOG("primary-fb: DCHUBBUB_ARB_DRAM_STATE_CNTL %#010x -> %#010x (forceAllow=1)",
                         before, after);
            }
        }
    }

    if (needFams2Disarm) {
        disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::Underflow, /*pinUclk=*/false);
    }
}

void AMDGarnetPrimaryFramebuffer::checkSubvpCursorEligibility(GarnetDriver *driver,
                                                              bool visible, uint32_t w, uint32_t h) {
    if (__atomic_load_n(&fSubvpActive, __ATOMIC_SEQ_CST) == 0u) return;
    if (rdna4cursor::mall_cursor_subvp_eligible(visible, w, h)) return;
    if (!fFbLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;

    IOLockLock(fFbLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u && fFams2.subvpArmed) {
        ++fUclkWatchGeneration;
        const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) ||
                            (driver && pinUclkForModesetLocked(driver));
        disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::CursorIneligible, /*pinUclk=*/!pinned);
        RDNA4LOG("primary-fb: SubVP disarmed — cursor %ux%u ineligible for MALL/SubVP", w, h);
    }
    IOLockUnlock(fFbLock);
}

void AMDGarnetPrimaryFramebuffer::scheduleUclkWatchdogLocked() {
    // Never call IOTimerEventSource::setTimeoutMS under fFbLock (fWorkLoop gate AB-BA with
    // onHpdTimer/onUclkWatchdog); callers invoke syncUclkWatchdog() after unlocking fFbLock.
}

void AMDGarnetPrimaryFramebuffer::syncUclkWatchdog() {
    if (!fFbLock) return;
    IOTimerEventSource *timer = nullptr;
    bool want = false;
    IOLockLock(fFbLock);
    want = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
           !fDpmsBlanked && fUclkFloor == UclkFloor::MayBeLowered &&
           fUclkRecoveryAttempts < kUclkRecoveryLimit;
    if (fUclkTimer) {
        timer = fUclkTimer;
        timer->retain();
    }
    IOLockUnlock(fFbLock);
    if (timer) {
        if (want) (void)timer->setTimeoutMS(kUclkWatchdogPeriodMs);
        else timer->cancelTimeout();
        timer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::teardownUclkWatchdog() {
    IOTimerEventSource *uclkTimer = nullptr;
    IOWorkLoop *wl = nullptr;
    if (fFbLock) {
        IOLockLock(fFbLock);
        uclkTimer = fUclkTimer;
        fUclkTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
        IOLockUnlock(fFbLock);
    } else {
        uclkTimer = fUclkTimer;
        fUclkTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
    }
    if (uclkTimer) {
        uclkTimer->cancelTimeout();
        uclkTimer->disable();
        if (wl) wl->removeEventSource(uclkTimer);
        uclkTimer->release();
    }
    if (wl) wl->release();
}

void AMDGarnetPrimaryFramebuffer::uclkWatchdogTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = castPrimaryFb(target);
    if (fb) fb->onUclkWatchdog();
}

void AMDGarnetPrimaryFramebuffer::onUclkWatchdog() {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fFbLock) return;

    bool rearm = false;
    IOTimerEventSource *timer = nullptr;
    IOLockLock(fFbLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
        !fDpmsBlanked && fUclkFloor == UclkFloor::MayBeLowered &&
        fUclkRecoveryAttempts < kUclkRecoveryLimit) {
        if (garnet_primary_fb_transitions_blocked()) {
            rearm = true;
        } else if (GarnetDriver *drv = retainOwnerDriver()) {
            const uint32_t otg = activeOtg();
            const uint32_t watchOtgMask = (fFams2.activeOtgMask != 0u)
                                              ? fFams2.activeOtgMask
                                              : ((otg < rdna4det::kNumPipes) ? (1u << otg) : 0u);
            bool needPin = fUclkUnpinTripped;
            uint32_t optcReg = 0xFFFFFFFFu;
            uint32_t trippedOtg = otg;
            if (!needPin) {
                if (fFams2.fams2Armed && rdna4dcn::dcn_dal_dmub_faulted()) {
                    fUclkUnpinTripped = true;
                    needPin = true;
                } else if (fFams2.fams2Armed && (fVrr.active || rdna4dcn::vrrAnyPipeActive())) {
                    // Defense-in-depth: if VRR ever became active on any pipe while FAMS2 is armed,
                    // immediately pin UCLK and disarm FAMS2.
                    needPin = true;
                } else if (watchOtgMask != 0u && rdna4dcn::bind(drv) == 0u) {
                    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-uclk-wd", fMaxDispClkKhz, fMaxDppClkKhz };
                    const rdna4det::Hw detHw = make_det_hw(&cookie);
                    for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
                        if ((watchOtgMask & (1u << p)) == 0u) continue;
                        uint32_t regVal = 0xFFFFFFFFu;
                        if (rdna4det::probe_optc_underflow(detHw, p, 0u, &regVal)) {
                            fUclkUnpinTripped = true;
                            needPin = true;
                            trippedOtg = p;
                            optcReg = regVal;
                            break;
                        }
                    }
                }
            }
            if (needPin) {
                ++fUclkRecoveryAttempts;
                const bool pinned = pinUclkForModesetLocked(drv);
                RDNA4LOG("primary-fb: UCLK watchdog tripped (OPTC%u=%#010x attempt=%u pinned=%u)",
                         trippedOtg, optcReg, fUclkRecoveryAttempts, pinned ? 1u : 0u);
                if (pinned || fUclkRecoveryAttempts >= kUclkRecoveryLimit) {
                    disarmFams2Locked(drv,
                                      fUclkUnpinTripped ? rdna4fams2rt::DisarmReason::Underflow
                                                        : rdna4fams2rt::DisarmReason::VrrActive,
                                      /*pinUclk=*/false);
                }
            }
            if (fUclkFloor == UclkFloor::MayBeLowered && fUclkRecoveryAttempts < kUclkRecoveryLimit) {
                rearm = true;
            }
            drv->release();
        }
    }
    if (rearm && fUclkTimer) {
        timer = fUclkTimer;
        timer->retain();
    }
    IOLockUnlock(fFbLock);

    if (timer) {
        (void)timer->setTimeoutMS(kUclkWatchdogPeriodMs);
        timer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::finishColdWakeUnlocked(GarnetDriver *driver, bool hdrActive) {
    if (driver) {
        driver->notePrimaryDisplayActive(true);
        registerPeerWithDriver(driver);
        (void)initCursorSlot(driver);
    }
    rdna4disp_refresh_pipes_async();
    rdna4disp_on_mode_change();
    attachDdcUnlocked();
    garnet_ddc_on_dpms(0u, false);
    garnet_ddc_set_hdr_active(0u, hdrActive);
    publishEdidProperty();
    publishTimingRangeProperty();
}

void AMDGarnetPrimaryFramebuffer::armWakeRetryLocked() {
    // One retry per failed wake; `garnet-wake-retry=0` disables it.
    if (fWakeRetryAllowed && !fInWakeRetry) fWakeRetryPending = true;
}

void AMDGarnetPrimaryFramebuffer::syncWakeRetry() {
    // Never call setTimeoutMS under fFbLock (same rule as syncUclkWatchdog).
    if (!fFbLock) return;
    IOTimerEventSource *timer = nullptr;
    IOLockLock(fFbLock);
    const bool want = fWakeRetryPending && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u;
    if (fWakeRetryTimer) {
        timer = fWakeRetryTimer;
        timer->retain();
    }
    IOLockUnlock(fFbLock);
    if (timer) {
        if (want) (void)timer->setTimeoutMS(rdna4dpms::kPrimaryWakeRetryDelayMs);
        else timer->cancelTimeout();
        timer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::teardownWakeRetry() {
    IOTimerEventSource *timer = nullptr;
    IOWorkLoop *wl = nullptr;
    if (fFbLock) IOLockLock(fFbLock);
    timer = fWakeRetryTimer;
    fWakeRetryTimer = nullptr;
    fWakeRetryPending = false;
    wl = fWorkLoop;
    if (wl) wl->retain();
    if (fFbLock) IOLockUnlock(fFbLock);
    if (timer) {
        timer->cancelTimeout();
        timer->disable();
        if (wl) wl->removeEventSource(timer); // waits out a running action
        timer->release();
    }
    if (wl) wl->release();
}

void AMDGarnetPrimaryFramebuffer::wakeRetryTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = castPrimaryFb(target);
    if (fb) fb->onWakeRetry();
}

void AMDGarnetPrimaryFramebuffer::onWakeRetry() {
    if (!fFbLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;

    bool coldWoke = false, hdrActive = false, wasBlank = false;
    IOReturn rc = kIOReturnAborted;
    IOLockLock(fFbLock);
    const bool due = rdna4dpms::primary_wake_retry_due(
        fWakeRetryPending, __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u,
        __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u,
        garnet_primary_fb_transitions_blocked(), fDisplayConnected,
        rdna4dpms::should_be_on(fPowerState, fConnPower));
    fWakeRetryPending = false;
    if (due) {
        fInWakeRetry = true;
        wasBlank = fDpmsBlanked;
        if (wasBlank) {
            rc = applyDpmsLocked(/*blank=*/false, &coldWoke, &hdrActive);
        } else if (fWakeUnconfirmed) {
            // S3 wake with a live output: nothing is blanked, only the modeset is outstanding.
            rc = applyHardwareModeLocked(fCurrentMode, fCurrentDepth,
                                         /*forceRetrain=*/true, /*deferPostModePolicy=*/false);
            if (rc == kIOReturnSuccess) {
                syncHdr10SignalingLocked(nullptr, &hdrActive);
                garnet_ddc_set_hdr_active(0u, hdrActive);
                recordHwCommittedLocked();
                rdna4disp_on_mode_change();
            }
        }
        fInWakeRetry = false;
    }
    IOLockUnlock(fFbLock);
    if (!due) return;
    RDNA4LOG("primary-fb: DPMS wake retry rc=%#x", rc);

    // The same follow-ups as a power-on through setAttribute().
    if (wasBlank && rc == kIOReturnSuccess) {
        garnet::dcn::sharedDisplayHdcpController().onDpmsWake(0u);
        publishHdcpStateProperty();
    }
    if (coldWoke) {
        GarnetDriver *drv = retainOwnerDriver();
        finishColdWakeUnlocked(drv, hdrActive);
        if (drv) drv->release();
    }
    if (rc == kIOReturnSuccess) syncGammaForDisplayTransition(false);
    if (wasBlank && rc == kIOReturnSuccess) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            rdna4dcn::autoSecondaryOnPrimaryDpmsUnblank(drv);
            drv->release();
        }
    }
    scheduleVblTimerIfEnabled(/*beginBlankDrain=*/rc != kIOReturnSuccess);
    syncUclkWatchdog();
    syncHdrExitTimer();
}

// `garnet-hdmi-wake-retrain=0` keeps the fast wake for HDMI links above 340 MHz TMDS.
static bool hdmi_wake_retrain_boot_arg_allowed() {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-hdmi-wake-retrain", &arg, sizeof(arg));
    return rdna4dpms::boot_arg_enabled(present, arg);
}

IOReturn AMDGarnetPrimaryFramebuffer::applyDpmsLocked(bool blank,
                                                      bool *coldWokeOut,
                                                      bool *coldHdrActiveOut) {
    if (coldWokeOut) *coldWokeOut = false;
    if (coldHdrActiveOut) *coldHdrActiveOut = false;
    if (blank) fWakeRetryPending = false;
    if (blank == fDpmsBlanked) return kIOReturnSuccess;
    if (!fDpmsAllowed ||
        !rdna4fbprimary::dpms_hw_allowed(
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u,
            __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u,
            garnet_primary_fb_transitions_blocked(),
            true)) {
        fDpmsBlanked = blank;
        __atomic_store_n(&fDpmsBlankedAtomic, blank ? 1u : 0u, __ATOMIC_RELEASE);
        if (!blank) clearCursorDpmsSuspended(/*invalidateVram=*/false);
        return kIOReturnSuccess;
    }

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) {
        fDpmsBlanked = blank;
        __atomic_store_n(&fDpmsBlankedAtomic, blank ? 1u : 0u, __ATOMIC_RELEASE);
        if (!blank) clearCursorDpmsSuspended(/*invalidateVram=*/false);
        return kIOReturnSuccess;
    }
    if (!drv->mmioAccessibleForShutdown()) {
        drv->release();
        fDpmsBlanked = blank;
        __atomic_store_n(&fDpmsBlankedAtomic, blank ? 1u : 0u, __ATOMIC_RELEASE);
        if (!blank) clearCursorDpmsSuspended(/*invalidateVram=*/false);
        return kIOReturnSuccess;
    }

    const bool bound = (rdna4dcn::bind(drv) == 0u);
    if (blank && !bound) {
        drv->release();
        return kIOReturnNotReady;
    }

    // Hold display transition guard across DPMS OFF / WAKE so DisplayPipe flips cannot
    // race against stream blanking, link training, or fDpmsBlankedAtomic updates.
    rdna4dcn::ScopedDisplayTransition transGuard;

    if (bound) {
        if (!fActiveOutput.found) {
            rdna4aux::ActiveOutput live {};
            (void)detectLiveOutputLocked(drv, &live);
        }
        rdna4edidmodes::DetailedTiming curTiming {};
        const bool haveTiming = rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming);
        const uint32_t pclkKhz = haveTiming
                                     ? static_cast<uint32_t>((curTiming.pixelClockHz + 500ull) / 1000ull)
                                     : 0u;

        if (blank) {
            bool offLeaseBusy = false;
            // Ask before touching anything: FRL cannot be blanked and a busy lease changes nothing.
            const auto gate = [&]() {
                if (!fActiveOutput.found) return rdna4dpms::PrimaryOffResult::Unsupported;
                PrimaryLeaseHolder lease(getRegistryEntryID());
                if (!lease.ensure()) return rdna4dpms::PrimaryOffResult::Busy;
                PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-dpms-gate", fMaxDispClkKhz, fMaxDppClkKhz };
                const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u,
                    rdna4modeset::kSeg2Otg0Control + fActiveOutput.otg * rdna4modeset::kSeg2OtgStride);
                return rdna4dpms::primary_dpms_off_gate(
                    rdna4dpms::classify_output(fActiveOutput, otgCtrl, pclkKhz));
            };
            const auto quiesce = [&]() {
                if (fActiveOutput.isDp) {
                    rdna4dcn::ddc_aux_set_dpms_blanked(static_cast<uint8_t>(fAuxInst), true);
                }
                garnet_ddc_on_dpms(0u, true);
                garnet::dcn::sharedDisplayHdcpController().onDpmsBlank(0u);
                // Pause HW VBL + drain callbacks, suspend cursor, disarm FAMS2, then blank stream & PHY.
                syncHardwareVbl(false, drv);
                vblDispatchDrain();
                suspendCursorForDpms(drv);
                if (!isConsoleCleanLocked()) {
                    const uint64_t clearBytes64 =
                        (fConsoleRow != 0u && fConsoleH != 0u)
                            ? static_cast<uint64_t>(fConsoleRow) * static_cast<uint64_t>(fConsoleH)
                            : fConsoleLen;
                    clearConsoleVram((clearBytes64 > 0xFFFFFFFFull)
                                         ? 0xFFFFFFFFu
                                         : static_cast<uint32_t>(clearBytes64));
                }
                rdna4disp_on_primary_modeset(true);

                if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed) {
                    ++fUclkWatchGeneration;
                    const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) || pinUclkForModesetLocked(drv);
                    disarmFams2Locked(drv, rdna4fams2rt::DisarmReason::DpmsOff, /*pinUclk=*/!pinned);
                }

                teardownAudioAndVrrLocked(drv, "dpms-off");
            };
            const auto blankOutput = [&]() {
                bool blankOk = false;
                if (fActiveOutput.found) {
                    PrimaryLeaseHolder lease(getRegistryEntryID());
                    if (!lease.ensure()) {
                        offLeaseBusy = true;
                    } else {
                        PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-dpms-off", fMaxDispClkKhz, fMaxDppClkKhz };
                        const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                        const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u,
                            rdna4modeset::kSeg2Otg0Control + fActiveOutput.otg * rdna4modeset::kSeg2OtgStride);
                        const rdna4dpms::OutputKind kind =
                            rdna4dpms::classify_output(fActiveOutput, otgCtrl, pclkKhz);

                        if (fHdrExitDefer.pending || (fHdrActive && fActiveOutput.isDp)) {
                            fHdrExitDefer.cancel();
                            if (fActiveOutput.isDp) {
                                (void)rdna4modeset::exitHdr10Signaling(hw, fActiveOutput, 0u);
                            }
                            if (fHdrActive) {
                                __atomic_store_n(&fHdrActive, false, __ATOMIC_RELEASE);
                                fHdrPayloadDirty = false;
                                rdna4dcn::hdrRefWhiteNoteHeadState(0u, false, false,
                                                                   fHdrMetaValid ? fHdrMeta.maxLuminance : 0u,
                                                                   fCtaCaps.maxLum);
                                // syncHdr10SignalingLocked() early-returns when both sides are
                                // already false, so release the gamma controller and DDC locks here
                                // or post-DPMS SDR gamma and brightness stay HDR10-locked.
                                uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
                                const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
                                (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
                                    gammaPipes, gammaPipeCount, false);
                                garnet_ddc_set_hdr_active(0u, false);
                            }
                        }
                        if (kind == rdna4dpms::OutputKind::Dp) {
                            rdna4dcn::ScopedAuxExclusive auxTxn(static_cast<uint8_t>(fAuxInst));
                            if (auxTxn.held()) {
                                rdna4dcn::ddc_aux_set_modeset_active(
                                    static_cast<uint8_t>(fAuxInst), true);
                                const rdna4dpms::OffResult off =
                                    rdna4dpms::dpStreamOff(hw, fActiveOutput, &fDpmsSavedDp);
                                rdna4dcn::ddc_aux_set_modeset_active(
                                    static_cast<uint8_t>(fAuxInst), false);
                                blankOk = off.streamBlanked || off.phyDisabled;
                                RDNA4LOG("primary-fb: DP DPMS OFF otg=%u blanked=%u d3=%u phyOff=%u",
                                         fActiveOutput.otg, off.streamBlanked ? 1u : 0u,
                                         off.sinkD3Written ? 1u : 0u, off.phyDisabled ? 1u : 0u);
                            }
                        } else if (kind == rdna4dpms::OutputKind::HdmiTmds) {
                            const rdna4dpms::OffResult off =
                                rdna4dpms::hdmiTmdsOff(hw, fActiveOutput, pclkKhz, &fDpmsSavedHdmi);
                            blankOk = !off.refusedFrl && (off.streamBlanked || off.phyDisabled);
                            RDNA4LOG("primary-fb: HDMI TMDS DPMS OFF otg=%u blanked=%u phyOff=%u",
                                     fActiveOutput.otg, off.streamBlanked ? 1u : 0u, off.phyDisabled ? 1u : 0u);
                        } else if (kind == rdna4dpms::OutputKind::HdmiFrl) {
                            RDNA4LOG("primary-fb: HDMI FRL DPMS OFF refused fail-closed on otg=%u", fActiveOutput.otg);
                        }
                    }
                }
                return blankOk;
            };
            const auto restore = [&]() {
                if (fActiveOutput.isDp) {
                    rdna4dcn::ddc_aux_set_dpms_blanked(
                        static_cast<uint8_t>(fAuxInst), false);
                }
                garnet_ddc_on_dpms(0u, false);
                restoreCursorAfterDpms(drv);
                if (haveTiming) {
                    syncAudioAndVrrLocked(drv, curTiming);
                }
                bool hdrAct = false;
                syncHdr10SignalingLocked(nullptr, &hdrAct);
                garnet_ddc_set_hdr_active(0u, hdrAct);
                garnet::dcn::sharedDisplayHdcpController().onDpmsWake(0u);
                optimizeDet0AndUclkLocked(drv); // re-arm FAMS2 and restore the UCLK policy
                syncHardwareVbl(true, drv);
                transGuard.release();
                rdna4disp_on_mode_change(); // quiesce tore down the flip state
            };
            const rdna4dpms::PrimaryOffResult offResult =
                rdna4dpms::run_primary_dpms_off(gate, quiesce, blankOutput, restore);
            if (offResult != rdna4dpms::PrimaryOffResult::Off) {
                RDNA4LOG("primary-fb: DPMS OFF not done (result=%u leaseBusy=%u otg=%u)",
                         static_cast<unsigned>(offResult), offLeaseBusy ? 1u : 0u, activeOtg());
                drv->release();
                return (offResult == rdna4dpms::PrimaryOffResult::Busy || offLeaseBusy)
                           ? kIOReturnBusy
                           : kIOReturnUnsupported;
            }
        } else {
            // Wake: ensure GPU awake, pin UCLK, restore AUX pads + DPCD D0 + retrain/unblank link.
            // If DCN 4.01 is cold (post-D3cold / post-BACO), execute cold-bringup instead of
            // live applyMode() (which would fail captureSnapshot with status=1).
            (void)drv->ensureAwakeForDisplay();
            drv->notePrimaryDisplayActive(true);
            if (!pinUclkForModesetLocked(drv)) {
                RDNA4LOG("primary-fb: DPMS wake UCLK floor pin failed (will recheck post-wake)");
            }

            rdna4aux::ActiveOutput dpmsLive {};
            const bool dpmsLiveFound = detectLiveOutputLocked(drv, &dpmsLive);
            bool coldWokeInDpms = false;
            IOReturn wakeRc = kIOReturnSuccess;
            if (!dpmsLiveFound) {
                // The cold bring-up needs the lease; if it is busy, do not tear state down for nothing.
                PrimaryLeaseHolder probe(getRegistryEntryID());
                if (!probe.ensure()) wakeRc = kIOReturnBusy;
            }
            if (!dpmsLiveFound && wakeRc == kIOReturnSuccess) {
                bool hdrChg = false, hdrAct = false, sameEdid = true;
                coldWokeInDpms = coldWakePrimaryLocked(drv, &hdrChg, &hdrAct, &sameEdid);
                if (coldWokeInDpms) {
                    if (coldWokeOut) *coldWokeOut = true;
                    if (coldHdrActiveOut) *coldHdrActiveOut = hdrAct;
                } else {
                    RDNA4LOG("primary-fb: DPMS wake cold-bringup failed on cold DCN");
                }
            }

            bool needFullRetrain = fWakeUnconfirmed ||
                                   (fCurrentMode != fHwCommittedMode) ||
                                   (fVrrModeEnabled != fHwCommittedVrrMode) ||
                                   fWsaaDeferredModePending;
            bool wakeLeaseHeld = true;
            if (!coldWokeInDpms && dpmsLiveFound && fActiveOutput.found) {
                PrimaryLeaseHolder lease(getRegistryEntryID());
                wakeLeaseHeld = lease.ensure();
                if (wakeLeaseHeld) {
                    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-dpms-wake", fMaxDispClkKhz, fMaxDppClkKhz };
                    const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                    const rdna4ddcpad::DdcPadHw padHw = make_ddc_pad_hw(&cookie);
                    const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u,
                        rdna4modeset::kSeg2Otg0Control + fActiveOutput.otg * rdna4modeset::kSeg2OtgStride);
                    const rdna4dpms::OutputKind kind =
                        rdna4dpms::classify_output(fActiveOutput, otgCtrl, pclkKhz);

                    if (kind == rdna4dpms::OutputKind::Dp) {
                        const bool dscActive = fDscOn || ((fDpcdCaps.curDscEnable & 1u) != 0u);
                        rdna4dcn::ScopedAuxExclusive auxTxn(static_cast<uint8_t>(fAuxInst));
                        if (auxTxn.held()) {
                            rdna4dcn::ddc_aux_set_modeset_active(
                                static_cast<uint8_t>(fAuxInst), true);
                            if (needFullRetrain || rdna4dpms::dp_wake_requires_full_retrain(dscActive)) {
                                const rdna4dpms::WakePrepResult prep =
                                    rdna4dpms::dpmsWakePrepare(hw, fActiveOutput, &padHw);
                                RDNA4LOG("primary-fb: DP DPMS WAKE otg=%u dsc=%u deferred=%u d0=%u pad=%u -> full retrain",
                                         fActiveOutput.otg, dscActive ? 1u : 0u,
                                         needFullRetrain ? 1u : 0u,
                                         prep.sinkD0Written ? 1u : 0u,
                                         prep.auxPadRestored ? 1u : 0u);
                                needFullRetrain = true;
                            } else {
                                const rdna4dpms::DpWakeResult wr =
                                    rdna4dpms::dpStreamWake(hw, fActiveOutput, &padHw, fDpmsSavedDp);
                                RDNA4LOG("primary-fb: DP DPMS WAKE otg=%u ok=%u d0=%u train=%u unblank=%u uflowFree=%u",
                                         fActiveOutput.otg, wr.ok ? 1u : 0u, wr.sinkD0Written ? 1u : 0u,
                                         wr.linkTrained ? 1u : 0u, wr.streamUnblanked ? 1u : 0u,
                                         wr.underflowFree ? 1u : 0u);
                                if (!wr.ok) needFullRetrain = true;
                            }
                            rdna4dcn::ddc_aux_set_modeset_active(
                                static_cast<uint8_t>(fAuxInst), false);
                        } else {
                            needFullRetrain = true;
                        }
                    } else if (!needFullRetrain && kind == rdna4dpms::OutputKind::HdmiTmds &&
                               hdmi_wake_retrain_boot_arg_allowed() &&
                               rdna4dpms::hdmi_wake_requires_full_retrain(fDpmsSavedHdmi)) {
                        RDNA4LOG("primary-fb: HDMI TMDS DPMS WAKE otg=%u tmds=%u kHz -> full modeset (SCDC)",
                                 fActiveOutput.otg, rdna4dpms::hdmi_saved_tmds_khz(fDpmsSavedHdmi));
                        needFullRetrain = true;
                    } else if (!needFullRetrain && kind == rdna4dpms::OutputKind::HdmiTmds) {
                        const rdna4dpms::HdmiWakeResult wr =
                            rdna4dpms::hdmiTmdsWake(hw, fActiveOutput, fDpmsSavedHdmi);
                        RDNA4LOG("primary-fb: HDMI TMDS DPMS WAKE otg=%u ok=%u pclk=%u enc=%u phy=%u unblank=%u",
                                 fActiveOutput.otg, wr.ok ? 1u : 0u, wr.pixelClockSet ? 1u : 0u,
                                 wr.encoderSetup ? 1u : 0u, wr.phyEnabled ? 1u : 0u,
                                 wr.streamUnblanked ? 1u : 0u);
                        if (!wr.ok) needFullRetrain = true;
                    }
                    const uint8_t wakeFmtBpc = rdna4modeset::normalizeLinkBpc(fLinkBpc);
                    const bool wakeFmtIsDvi = activeOutputIsDviLocked();
                    const bool wakeFmtIsRgb = activeOutputIsRgbLocked();
                    if (!needFullRetrain &&
                        !rdna4modeset::programPlaneFormat(hw, fActiveOutput.otg,
                                                          static_cast<int32_t>(fCurrentDepth),
                                                          wakeFmtBpc, wakeFmtIsDvi, wakeFmtIsRgb)) {
                        RDNA4LOG("primary-fb: DPMS fast wake plane format sync failed otg=%u depth=%d — retraining",
                                 fActiveOutput.otg, static_cast<int>(fCurrentDepth));
                        needFullRetrain = true;
                    }
                }
            }
            needFullRetrain = rdna4dpms::primary_wake_needs_retrain(wakeLeaseHeld, needFullRetrain);
            if (!coldWokeInDpms && dpmsLiveFound) {
                IOReturn retrainRc = kIOReturnSuccess;
                if (needFullRetrain) {
                    retrainRc = applyHardwareModeLocked(fCurrentMode, fCurrentDepth,
                                                        /*forceRetrain=*/true, /*deferPostModePolicy=*/true);
                } else if (haveTiming) {
                    syncAudioAndVrrLocked(drv, curTiming);
                }
                if (rdna4dpms::primary_wake_is_lit(wakeLeaseHeld, needFullRetrain,
                                                   retrainRc == kIOReturnSuccess)) {
                    bool hdrChg = false, hdrAct = false;
                    syncHdr10SignalingLocked(&hdrChg, &hdrAct, /*forceReprogram=*/!needFullRetrain);
                    garnet_ddc_set_hdr_active(0u, hdrAct);
                    if (!rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
                        fWsaaDeferredModePending = false;
                    }
                    recordHwCommittedLocked();
                } else {
                    wakeRc = retrainRc;
                }
            } else if (coldWokeInDpms) {
                if (!rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
                    fWsaaDeferredModePending = false;
                }
                recordHwCommittedLocked();
            }
            if (wakeRc != kIOReturnSuccess) {
                // Stay recorded as blanked so that the retry, or the next power-on, runs again.
                RDNA4LOG("primary-fb: DPMS wake failed (rc=%#x lease=%u otg=%u)",
                         wakeRc, wakeLeaseHeld ? 1u : 0u, activeOtg());
                fWakeUnconfirmed = true;
                armWakeRetryLocked();
                drv->release();
                return wakeRc;
            }
        }
    }

    if (!blank) {
        if (fActiveOutput.isDp) {
            rdna4dcn::ddc_aux_set_dpms_blanked(static_cast<uint8_t>(fAuxInst), false);
        }
        garnet_ddc_on_dpms(0u, false);
    }

    fDpmsBlanked = blank;
    __atomic_store_n(&fDpmsBlankedAtomic, blank ? 1u : 0u, __ATOMIC_RELEASE);
    drv->notePrimaryDisplayActive(!blank);

    if (!blank) {
        // Recover any level-triggered HPD IRQ (pins 0..3) latched during DPMS blank,
        // then restore cursor/DET/UCLK, clear sticky wake underflow, and refresh VBL.
        rdna4dcn::primaryHpdRecoverAckAll();
        restoreCursorAfterDpms(drv);
        optimizeDet0AndUclkLocked(drv);
        if (bound && fActiveOutput.found) {
            rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (txn.ok) {
                PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-dpms-uflow", fMaxDispClkKhz, fMaxDppClkKhz };
                const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                if (!rdna4dpms::detail::verify_optc_no_underflow(hw, fActiveOutput.otg)) {
                    RDNA4LOG("primary-fb: DPMS wake post-clear OPTC%u underflow still active", fActiveOutput.otg);
                }
            }
        }
        rdna4dcn::vblInvalidateOtg(activeOtg());
        syncHardwareVbl(true, drv);
        transGuard.release();
        rdna4disp_on_mode_change();
    } else {
        transGuard.release();
        updateUclkPolicyLocked(drv);
    }

    drv->release();
    RDNA4LOG("primary-fb: DPMS %s (otg=%u)", blank ? "BLANK" : "UNBLANK", activeOtg());
    return kIOReturnSuccess;
}

void AMDGarnetPrimaryFramebuffer::initForPM() {
    if (fPmRegistered) return;
    fPmRegistered = true;

    static IOPMPowerState powerStates[3] = {
        { 1, kIOPMPreventSystemSleep,                     0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMPreventSystemSleep,                     0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable | kIOPMPreventSystemSleep, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    static IOPMPowerState s3PowerStates[3] = {
        { 1, 0,                 0,            0,            0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, 0,                 0,            kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };

    uint32_t s3Arg = 1u;
    bool allowS3 = garnet_s3::s3_boot_enabled(
        PE_parse_boot_argn("garnet-s3", &s3Arg, sizeof(s3Arg)), s3Arg);
    if (GarnetDriver *drv = retainOwnerDriver()) {
        allowS3 = drv->s3OptInEnabled();
        if (allowS3 && (!fPci || !drv->pci() || drv->pci() == fPci)) {
            fRegisteredPmChild = drv->registerFramebufferPowerChild(this);
        }
        drv->release();
    }

    registerPowerDriver(this, allowS3 ? s3PowerStates : powerStates, 3);
    acquireIdleSleepAssertionIfNeeded();
    temporaryPowerClampOn();
    changePowerStateTo(fDpmsAllowed ? 1ul : 2ul);
    if (IOService *p = getProvider()) {
        p->setProperty("IOPMIsPowerManaged", true);
    }
    refreshPmBootPropertiesUnlocked(/*publishBootHandoff=*/false);
}

namespace {

bool copy_u32_registry_prop(IORegistryEntry *entry, const char *key, uint32_t *out) {
    if (!entry || !key || !out) return false;
    OSObject *obj = entry->copyProperty(key);
    if (!obj) return false;
    bool ok = false;
    if (const OSNumber *num = OSDynamicCast(OSNumber, obj)) {
        *out = num->unsigned32BitValue();
        ok = true;
    } else if (const OSData *data = OSDynamicCast(OSData, obj)) {
        if (data->getLength() >= sizeof(uint32_t) && data->getBytesNoCopy()) {
            uint32_t v = 0u;
            memcpy(&v, data->getBytesNoCopy(), sizeof(v));
            *out = v;
            ok = true;
        }
    } else if (const OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
        *out = b->isTrue() ? 1u : 0u;
        ok = true;
    }
    obj->release();
    return ok;
}

bool copy_bool_registry_prop(IORegistryEntry *entry, const char *key, bool *out) {
    if (!entry || !key || !out) return false;
    OSObject *obj = entry->copyProperty(key);
    if (!obj) return false;
    bool ok = false;
    if (const OSBoolean *b = OSDynamicCast(OSBoolean, obj)) {
        *out = b->isTrue();
        ok = true;
    } else if (const OSNumber *num = OSDynamicCast(OSNumber, obj)) {
        *out = (num->unsigned32BitValue() != 0u);
        ok = true;
    } else if (const OSData *data = OSDynamicCast(OSData, obj)) {
        if (data->getLength() >= 1u && data->getBytesNoCopy()) {
            *out = (static_cast<const uint8_t *>(data->getBytesNoCopy())[0] != 0u);
            ok = true;
        }
    }
    obj->release();
    return ok;
}

bool has_registry_prop(IORegistryEntry *entry, const char *key) {
    if (!entry || !key) return false;
    OSObject *obj = entry->copyProperty(key);
    if (!obj) return false;
    obj->release();
    return true;
}

} // namespace

void AMDGarnetPrimaryFramebuffer::refreshPmBootPropertiesUnlocked(bool publishBootHandoff) {
    IOPMrootDomain *rd = IOService::getPMRootDomain();
    IOPlatformExpert *pe = IOService::getPlatform();
    IOService *prov = getProvider();

    uint32_t hibState = 0u;
    const bool haveHibState = copy_u32_registry_prop(rd, "IOHibernateState", &hibState) ||
                              copy_u32_registry_prop(prov, "IOHibernateState", &hibState);

    uint32_t efiGfxStatus = 0u;
    const bool haveEfiGfxStatus = copy_u32_registry_prop(rd, "IOHibernateEFIGfxStatus", &efiGfxStatus) ||
                                  copy_u32_registry_prop(pe, "IOHibernateEFIGfxStatus", &efiGfxStatus) ||
                                  copy_u32_registry_prop(prov, "IOHibernateEFIGfxStatus", &efiGfxStatus);

    bool previewActive = false;
    const bool havePreview = copy_bool_registry_prop(rd, "IOHibernatePreviewActive", &previewActive) ||
                             copy_bool_registry_prop(prov, "IOHibernatePreviewActive", &previewActive);

    bool darkWake = false;
    if (!copy_bool_registry_prop(rd, "DarkWake", &darkWake)) {
        bool userActive = true;
        if (copy_bool_registry_prop(rd, "IOPMUserIsActive", &userActive) && !userActive &&
            __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u &&
            !publishBootHandoff) {
            darkWake = true;
        }
    }

    const bool hasStartupTiming = has_registry_prop(this, "startup-timing") ||
                                  has_registry_prop(prov, "startup-timing");

    uint32_t explicitGray = rdna4fbprimary::kBootGrayBlackTheme;
    const bool haveSelfGray = copy_u32_registry_prop(this, "AAPL,gray-value", &explicitGray);
    const bool haveExplicitGray = haveSelfGray ||
                                  copy_u32_registry_prop(prov, "AAPL,gray-value", &explicitGray);

    bool ownsBootConsole = false;
    uint64_t consolePhys = 0ull;
    if (fFbLock) {
        IOLockLock(fFbLock);
        ownsBootConsole = fOwnsBootConsole;
        consolePhys     = fConsolePhys;
        IOLockUnlock(fFbLock);
    } else {
        ownsBootConsole = fOwnsBootConsole;
        consolePhys     = fConsolePhys;
    }

    const rdna4fbprimary::HibernateBootState st = rdna4fbprimary::classify_hibernate_boot_state(
        hibState, efiGfxStatus, previewActive, darkWake,
        ownsBootConsole, consolePhys, hasStartupTiming,
        haveExplicitGray, explicitGray, /*blackBootTheme=*/true);

    __atomic_store_n(&fDarkWakeAtomic, st.darkWake ? 1u : 0u, __ATOMIC_RELEASE);
    if (fFbLock) {
        IOLockLock(fFbLock);
        fPmBootState = st;
        IOLockUnlock(fFbLock);
    } else {
        fPmBootState = st;
    }

    if (haveHibState) {
        setProperty("IOHibernateState", static_cast<uint64_t>(st.hibernateState), 32);
    }
    if (haveEfiGfxStatus) {
        setProperty("IOHibernateEFIGfxStatus", static_cast<uint64_t>(st.efiGfxStatus), 32);
    }
    if (havePreview) {
        setProperty("IOHibernatePreviewActive", st.previewActive);
    }
    if (publishBootHandoff && st.publishGrayValue && !haveSelfGray) {
        const uint32_t gray = st.grayValue;
        if (OSData *grayData = OSData::withBytes(&gray, static_cast<unsigned int>(sizeof(gray)))) {
            setProperty("AAPL,gray-value", grayData);
            grayData->release();
        }
    }
}

unsigned long AMDGarnetPrimaryFramebuffer::maxCapabilityForDomainState(IOPMPowerFlags domainState) {
    return static_cast<unsigned long>(
        rdna4fbprimary::max_capability_for_domain_state(static_cast<uint32_t>(domainState)));
}

unsigned long AMDGarnetPrimaryFramebuffer::initialPowerStateForDomainState(IOPMPowerFlags domainState) {
    const bool darkWake = (__atomic_load_n(&fDarkWakeAtomic, __ATOMIC_ACQUIRE) != 0u);
    return static_cast<unsigned long>(
        rdna4fbprimary::initial_power_state_for_domain_state(static_cast<uint32_t>(domainState),
                                                             darkWake));
}

unsigned long AMDGarnetPrimaryFramebuffer::powerStateForDomainState(IOPMPowerFlags domainState) {
    const bool darkWake = (__atomic_load_n(&fDarkWakeAtomic, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t curState = __atomic_load_n(&fPowerStateAtomic, __ATOMIC_ACQUIRE);
    return static_cast<unsigned long>(
        rdna4fbprimary::power_state_for_domain_state(static_cast<uint32_t>(domainState),
                                                     curState, darkWake));
}

void AMDGarnetPrimaryFramebuffer::acquireIdleSleepAssertionIfNeeded() {
    uint32_t s3Arg = 1u;
    const bool s3OptIn = garnet_s3::s3_boot_enabled(
        PE_parse_boot_argn("garnet-s3", &s3Arg, sizeof(s3Arg)), s3Arg);
    (void)garnet_s3::acquire_idle_sleep_assertion(s3OptIn, fIdleSleepAssertion, [this]() -> uint64_t {
        IOPMrootDomain *rd = IOService::getPMRootDomain();
        if (!rd) return 0ull;
        return rd->createPMAssertion(kIOPMDriverAssertionPreventSystemIdleSleepBit,
                                     kIOPMDriverAssertionLevelOn,
                                     this, "GarnetPrimaryFramebuffer-F1A");
    });
}

void AMDGarnetPrimaryFramebuffer::releaseIdleSleepAssertion() {
    (void)garnet_s3::release_idle_sleep_assertion(fIdleSleepAssertion, [](uint64_t id) {
        if (IOPMrootDomain *rd = IOService::getPMRootDomain()) {
            (void)rd->releasePMAssertion(id);
        }
    });
}

void AMDGarnetPrimaryFramebuffer::disarmFams2ForSleep(GarnetDriver *driver) {
    rdna4disp_on_primary_modeset(true);
    if (__atomic_load_n(&fFams2Live, __ATOMIC_SEQ_CST) == 0u) return;
    if (!fFbLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;
    IOLockLock(fFbLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
        (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed)) {
        ++fUclkWatchGeneration;
        const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) ||
                            (driver && pinUclkForModesetLocked(driver));
        disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::SleepOrShutdown, /*pinUclk=*/!pinned);
    }
    IOLockUnlock(fFbLock);
}

void AMDGarnetPrimaryFramebuffer::disarmFams2ForFault() {
    if (!fFbLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;
    IOLockLock(fFbLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
        ++fUclkWatchGeneration;
        fUclkUnpinTripped = true;
        GarnetDriver *drv = retainOwnerDriver();
        const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) ||
                            (drv && pinUclkForModesetLocked(drv));
        disarmFams2Locked(drv, rdna4fams2rt::DisarmReason::Underflow, /*pinUclk=*/!pinned);
        if (drv) drv->release();
    }
    IOLockUnlock(fFbLock);
}

void AMDGarnetPrimaryFramebuffer::drainSystemTransitions() {
    for (uint32_t i = 0u; i < 500u; ++i) {
        if (__atomic_load_n(&fTransitionCount, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(2);
    }
}

void AMDGarnetPrimaryFramebuffer::onSystemSleep(GarnetDriver *driver, bool enteringSleep) {
    if (!enteringSleep) {
        // Aborted sleep: unblock transitions and restore VBL/HPD/DDC/gamma state.
        __atomic_store_n(&fSystemSleeping, 0u, __ATOMIC_RELEASE);
        garnet_primary_fb_resume_system_transitions();
        if (fFbLock) {
            IOLockLock(fFbLock);
            resetWsaaDeferStateLocked();
            if (fWakeUnconfirmed) armWakeRetryLocked();
            if (driver) {
                auto *dev = driver->deviceContext();
                if (fUclkFloor == UclkFloor::Pinned && !fDpmsBlanked && dev &&
                    !amdgpu::smu_uclk_is_unpinned(*dev)) {
                    PrimaryUclkPstateCtx pctx {
                        driver, &fActiveOutput, getRegistryEntryID(),
                        fMaxDispClkKhz, fMaxDppClkKhz, "primaryfb-s3-abort", false
                    };
                    (void)amdgpu::vcn5::pin_uclk_and_force_pstate_allow(
                        make_uclk_pstate_ops(&pctx), /*alreadyPinned=*/true);
                }
            }
            IOLockUnlock(fFbLock);
        } else {
            setWsaaDeferAtomic(false);
        }
        if (driver) {
            if (!__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE)) {
                syncHardwareVbl(true, driver);
                scheduleVblTimerIfEnabled();
            }
            syncHardwareHpd(true, driver);
            if (rdna4dcn::bind(driver) == 0u) {
                PrimaryLeaseHolder gammaLease(getRegistryEntryID());
                if (gammaLease.ensure()) {
                    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
                    const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
                    (void)garnet::dcn::sharedDisplayGammaController().syncTransitionForPipes(
                        gammaPipes, gammaPipeCount, /*reconnect=*/false);
                }
            }
        }
        garnet_ddc_on_s3_resume(0u);
        garnet::dcn::sharedDisplayHdcpController().onDpmsWake(0u);
        publishHdcpStateProperty();
        syncWakeRetry();
        syncUclkWatchdog();
        return;
    }

    __atomic_store_n(&fSystemSleeping, 1u, __ATOMIC_RELEASE);
    garnet_primary_fb_block_system_transitions(true);
    setWsaaDeferAtomic(false);
    drainSystemTransitions();
    disarmFams2ForSleep(driver);
    if (fFbLock) {
        IOLockLock(fFbLock);
        fWakeRetryPending = false;
        IOLockUnlock(fFbLock);
        syncWakeRetry(); // cancels the timer
    }

    // Notify GarnetDisplayDdc, DisplayGammaController, and DisplayHdcpController strictly OUTSIDE fFbLock.
    garnet_ddc_on_s3_suspend(0u);
    garnet::dcn::sharedDisplayGammaController().quiesceAllForS3();
    garnet::dcn::sharedDisplayHdcpController().onDpmsBlank(0u);
    publishHdcpStateProperty();

    syncHardwareVbl(false, driver);
    scheduleVblTimerIfEnabled();
    vblDispatchDrain();
    syncHardwareHpd(false, driver);

    if (fFbLock) {
        IOLockLock(fFbLock);
        resetWsaaDeferStateLocked();
        if (driver) {
            // Snapshot live DCHUBBUB watermarks, SAT_LEVEL, COMPBUF_RESERVED_SPACE, and
            // GLOBAL_TIMER_CNTL before D3cold resets them to POR defaults.
            if (rdna4dcn::bind(driver) == 0u) {
                PrimaryLeaseHolder snapLease(getRegistryEntryID());
                if (snapLease.ensure()) {
                    PrimaryHwCookie snapCk {
                        driver, &fActiveOutput, "primaryfb-s3-snap", fMaxDispClkKhz, fMaxDppClkKhz
                    };
                    const rdna4det::Hw detHw = make_det_hw(&snapCk);
                    if (rdna4det::snapshot_dchubbub_for_s3(detHw, &fDchubbubS3Snap)) {
                        RDNA4LOG("primary-fb: DCHUBBUB S3 snapshot saved (timer=%#x rsv=%#x dram=%#x wmUrgA=%#x wmMask=%#llx hasSat=%u)",
                                 fDchubbubS3Snap.globalTimerCntl, fDchubbubS3Snap.compbufRsvSpace,
                                 fDchubbubS3Snap.dramStateCntl,
                                 fDchubbubS3Snap.wmRegs[0],
                                 static_cast<unsigned long long>(fDchubbubS3Snap.wmValidMask),
                                 fDchubbubS3Snap.hasArbSatLevel ? 1u : 0u);
                    } else {
                        RDNA4LOG("primary-fb: DCHUBBUB S3 snapshot FAILED (timer=%#x rsv=%#x wmUrgA=%#x wmc=%#x)",
                                 detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2GlobalTimerCntl) : 0u,
                                 detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2CompbufRsvSpace) : 0u,
                                 detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2WmUrgA) : 0u,
                                 detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2WmChangeCntl) : 0u);
                    }
                }
            }

            PrimaryUclkPstateCtx pctx {
                driver, &fActiveOutput, getRegistryEntryID(),
                fMaxDispClkKhz, fMaxDppClkKhz, "primaryfb-s3-sleep", false
            };
            uint32_t before = 0u, after = 0u;
            (void)amdgpu::vcn5::clear_pstate_force_allow(
                make_uclk_pstate_ops(&pctx), &before, &after);
            if (before != after) {
                RDNA4LOG("primary-fb: DCHUBBUB_ARB_DRAM_STATE_CNTL %#010x -> %#010x (forceAllow=0, s3)",
                         before, after);
            }
        }
        fHdrExitDefer.cancel();
        teardownAudioAndVrrLocked(driver, "s3-sleep");
        IOLockUnlock(fFbLock);
    } else {
        setWsaaDeferAtomic(false);
    }
    syncHdrExitTimer();
}

__attribute__((noinline))
bool AMDGarnetPrimaryFramebuffer::coldWakePrimaryLocked(GarnetDriver *driver,
                                                        bool *outHdrChanged,
                                                        bool *outHdrActive,
                                                        bool *outSameEdid) {
    if (outHdrChanged) *outHdrChanged = false;
    if (outHdrActive)  *outHdrActive  = false;
    if (outSameEdid)   *outSameEdid   = true;
    if (!driver) return false;

    // Snapshot pre-S3 connector, EDID, mode/depth, and CoreDisplay installed modes
    // on the heap before clearing stale state and running AtomBIOS cold-bringup.
    const uint32_t savedHpd = fActiveOutput.found
                                  ? fActiveOutput.hpd
                                  : __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE);
    const IODisplayModeID savedModeId = fCurrentMode;
    const IOIndex savedDepth          = fCurrentDepth;
    rdna4edidmodes::DetailedTiming savedTiming {};
    const bool hadSavedTiming = rdna4fbprimary::modeForId(fModes, savedModeId, &savedTiming);
    const bool savedWasHdr10  = rdna4fbprimary::modeIsHdr10(fModes, savedModeId);

    const size_t savedEdidLen = fEdidLen;
    uint8_t *savedEdid = nullptr;
    if (savedEdidLen >= rdna4edidmodes::BlockSize && savedEdidLen <= sizeof(fEdid)) {
        savedEdid = static_cast<uint8_t *>(IOMalloc(savedEdidLen));
        if (savedEdid) memcpy(savedEdid, fEdid, savedEdidLen);
    }
    const size_t savedInstalledCount = fModes.installedCount;
    const size_t savedInstalledBytes = savedInstalledCount * sizeof(rdna4fbprimary::InstalledMode);
    rdna4fbprimary::InstalledMode *savedInstalled = nullptr;
    if (savedInstalledCount > 0u && savedInstalledCount <= rdna4fbprimary::kMaxInstalledModes) {
        savedInstalled = static_cast<rdna4fbprimary::InstalledMode *>(IOMalloc(savedInstalledBytes));
        if (savedInstalled) memcpy(savedInstalled, fModes.installed, savedInstalledBytes);
    }

    auto freeSnapshots = [&]() {
        if (savedEdid) {
            IOFree(savedEdid, savedEdidLen);
            savedEdid = nullptr;
        }
        if (savedInstalled) {
            IOFree(savedInstalled, savedInstalledBytes);
            savedInstalled = nullptr;
        }
    };

    fActiveOutput = rdna4aux::ActiveOutput {};
    __atomic_store_n(&fActiveOutputFoundAtomic, 0u, __ATOMIC_RELEASE);
    syncFrlDigAtomicLocked();
    // Clear pre-S3 DPMS blank gate before AUX probing so DPCD D0 wake and EDID/DPCD
    // reads are not blocked by stale blanked state from pre-sleep DPMS OFF.
    if (fAuxInst < rdna4ddcpad::kMaxDdcLines) {
        rdna4dcn::ddc_aux_set_dpms_blanked(static_cast<uint8_t>(fAuxInst), false);
    }

    (void)pinUclkForModesetLocked(driver);
    // Raise DCFCLK floor via DALSMC (outside any display lease so SmuSeq never nests)
    // and restore pre-S3 DCHUBBUB watermarks / SAT_LEVEL / GLOBAL_TIMER_CNTL before
    // cold-bringup so >297 MHz modes do not underflow after hardware D3cold POR reset.
    if (auto *dev = driver->deviceContext(); dev && dev->smuOnline) {
        uint32_t dcfResp = 0u;
        uint32_t dcfApplied = 0u;
        const kern_return_t dcfRc = amdgpu::smu_dal_set_dcfclk_floor(*dev, 800u, &dcfResp, &dcfApplied);
        RDNA4LOG("primary-fb: post-D3cold DALSMC DCFCLK floor=%u MHz (rc=%#x resp=%#x)",
                 dcfApplied, static_cast<unsigned>(dcfRc), dcfResp);
    }
    if (rdna4dcn::bind(driver) == 0u) {
        PrimaryLeaseHolder restLease(getRegistryEntryID());
        if (restLease.ensure()) {
            PrimaryHwCookie restCk {
                driver, &fActiveOutput, "primaryfb-s3-dchubbub", fMaxDispClkKhz, fMaxDppClkKhz
            };
            const rdna4det::Hw detHw = make_det_hw(&restCk);
            const uint32_t preTmr  = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2GlobalTimerCntl) : 0u;
            const uint32_t preRsv  = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2CompbufRsvSpace) : 0u;
            const uint32_t preDram = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2DramStateCntl) : 0u;
            const uint32_t preWm   = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2WmUrgA) : 0u;
            const bool restOk = rdna4det::restore_dchubbub_after_s3(detHw, fDchubbubS3Snap);
            const uint32_t postTmr  = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2GlobalTimerCntl) : 0u;
            const uint32_t postRsv  = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2CompbufRsvSpace) : 0u;
            const uint32_t postDram = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2DramStateCntl) : 0u;
            const uint32_t postWm   = detHw.rdSeg2 ? detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2WmUrgA) : 0u;
            RDNA4LOG("primary-fb: post-D3cold DCHUBBUB restore=%u valid=%u timer=%#x->%#x rsv=%#x->%#x dram=%#x->%#x wmUrgA=%#x->%#x wmMask=%#llx",
                     restOk ? 1u : 0u, fDchubbubS3Snap.valid ? 1u : 0u,
                     preTmr, postTmr, preRsv, postRsv, preDram, postDram, preWm, postWm,
                     static_cast<unsigned long long>(fDchubbubS3Snap.wmValidMask));
        }
    }
    RDNA4LOG("primary-fb: post-D3cold wake detected cold DCN — running cold-bringup (prefHpd=%u)",
             savedHpd);
    if (!coldBringupPrimaryLocked(driver, savedHpd)) {
        RDNA4LOG("primary-fb: post-D3cold cold-bringup failed (prefHpd=%u)", savedHpd);
        fDisplayConnected = false;
        __atomic_store_n(&fDisplayConnectedAtomic, 0u, __ATOMIC_RELEASE);
        freeSnapshots();
        return false;
    }

    fDpmsBlanked = false;
    __atomic_store_n(&fDpmsBlankedAtomic, 0u, __ATOMIC_RELEASE);
    clearCursorDpmsSuspended(/*invalidateVram=*/true);
    if (fActiveOutput.isDp) {
        rdna4dcn::ddc_aux_set_dpms_blanked(static_cast<uint8_t>(fAuxInst), false);
    }

    const bool sameEdid = (savedEdid != nullptr && savedEdidLen == fEdidLen &&
                           memcmp(savedEdid, fEdid, savedEdidLen) == 0);
    if (outSameEdid) *outSameEdid = sameEdid;

    if (sameEdid && savedInstalled && savedInstalledCount > 0u) {
        memcpy(fModes.installed, savedInstalled, savedInstalledBytes);
        fModes.installedCount = savedInstalledCount;
    }

    const uint32_t targetModeU32 = rdna4fbprimary::resolve_s3_wake_target_mode(
        fModes, static_cast<int32_t>(savedModeId), hadSavedTiming, savedTiming, sameEdid);
    const IODisplayModeID targetModeId = static_cast<IODisplayModeID>(targetModeU32);
    const IOIndex targetDepth = sameEdid ? savedDepth : 0;

    rdna4edidmodes::DetailedTiming broughtUpTiming {}, targetTiming {};
    const bool hadBroughtUp = rdna4fbprimary::modeForId(fModes, fCurrentMode, &broughtUpTiming);
    const bool hadTarget    = rdna4fbprimary::modeForId(fModes, targetModeId, &targetTiming);
    const bool targetHdr10  = rdna4fbprimary::modeIsHdr10(fModes, targetModeId);
    const bool needSwitch   = hadTarget && (
        (targetDepth != 0) ||
        (sameEdid && savedWasHdr10) ||
        targetHdr10 ||
        !hadBroughtUp ||
        !rdna4fbprimary::timing_matches_for_wake(broughtUpTiming, targetTiming));

    const bool prevColdHdrActive = fHdrActive;
    bool coldModeHdrChanged = false;
    if (needSwitch) {
        RDNA4LOG("primary-fb: post-D3cold restoring pre-S3 mode=%#x depth=%d (%ux%u@%ukHz)",
                 static_cast<unsigned>(targetModeId), static_cast<int>(targetDepth),
                 targetTiming.width, targetTiming.height,
                 static_cast<unsigned>((targetTiming.pixelClockHz + 500ull) / 1000ull));
        if (applyHardwareModeLocked(targetModeId, targetDepth,
                                    /*forceRetrain=*/false, /*deferPostModePolicy=*/true,
                                    &coldModeHdrChanged, /*hdrStateChanged=*/false,
                                    /*forceDmlResize=*/true) == kIOReturnSuccess) {
            fCurrentMode  = targetModeId;
            fCurrentDepth = targetDepth;
            publishActiveModeDimsLocked();
        }
    } else if (hadTarget) {
        fCurrentMode  = targetModeId;
        fCurrentDepth = targetDepth;
        publishActiveModeDimsLocked();
    }

    rdna4edidmodes::DetailedTiming activeTiming {};
    const bool haveTiming = rdna4fbprimary::modeForId(fModes, fCurrentMode, &activeTiming);
    rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps,
                                     haveTiming ? &activeTiming : nullptr,
                                     fActiveOutput.isDp);
    rdna4dcn::audioRefreshCapabilities(this, fAudio, fEdid, fEdidLen, fActiveOutput);
    if (haveTiming) {
        syncAudioAndVrrLocked(driver, activeTiming);
    }
    syncHdr10SignalingLocked(outHdrChanged, outHdrActive);
    if (outHdrChanged && (coldModeHdrChanged || (fHdrActive != prevColdHdrActive))) {
        *outHdrChanged = true;
    }
    if (outHdrActive) *outHdrActive = fHdrActive;
    fWsaaDeferredModePending = false;
    recordHwCommittedLocked();
    optimizeDet0AndUclkLocked(driver);
    markCursorNeedsProgram();
    freeSnapshots();
    return true;
}

void AMDGarnetPrimaryFramebuffer::onSystemWake(GarnetDriver *driver) {
    garnet_primary_fb_resume_system_transitions();
    __atomic_store_n(&fSystemSleeping, 0u, __ATOMIC_RELEASE);

    // After D3cold, monitors waking from standby may need briefly (~50-300 ms) to assert HPD
    // after 5V/PHY restore. Poll OUTSIDE fFbLock only when DCN has neither lit OTG nor HPD.
    if (driver && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
        bool anyLit = false;
        uint32_t hpdMask = 0u;
        if (rdna4dcn::dcn_has_lit_otg_or_hpd(driver, &anyLit, &hpdMask) && !anyLit && hpdMask == 0u) {
            for (uint32_t i = 0u; i < 12u; ++i) {
                if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) break;
                IOSleep(25);
                if (rdna4dcn::dcn_has_lit_otg_or_hpd(driver, &anyLit, &hpdMask) && (anyLit || hpdMask != 0u)) {
                    break;
                }
            }
        }
    }

    bool hdrChanged    = false;
    bool hdrActive     = false;
    bool coldBroughtUp = false;
    bool sameEdid      = true;
    if (driver && fFbLock && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
        IOLockLock(fFbLock);
        // S3 resume may reset CRB/DET back to firmware defaults; re-verify DET, FAMS2, and UCLK.
        markConsoleDirtyLocked();
        fDet0Expanded = false;
        resetFams2AfterWakeLocked();
        ++fUclkWatchGeneration;
        if (fUclkFloor == UclkFloor::Pinned) {
            fUclkFloor  = UclkFloor::MayBeLowered;
            fUclkPinned = false;
        }
        const bool hadDeferredMode = fWsaaDeferredModePending;
        fWsaaState                = rdna4fbprimary::kWsaaUnaccelerated;
        fWsaaTransactional        = false;
        fWsaaDeferredGammaPending = false;
        setWsaaDeferAtomic(false);

        rdna4aux::ActiveOutput live {};
        const bool liveFound = detectLiveOutputLocked(driver, &live);
        const auto wakeAct = rdna4fbprimary::decide_primary_s3_wake_action(
            liveFound, fDpmsBlanked, rdna4dpms::should_be_on(fPowerState, fConnPower));

        if (wakeAct == rdna4fbprimary::PrimaryS3WakeAction::ColdBringup) {
            coldBroughtUp = coldWakePrimaryLocked(driver, &hdrChanged, &hdrActive, &sameEdid);
        } else if (wakeAct == rdna4fbprimary::PrimaryS3WakeAction::DpmsUnblankLive) {
            bool dpmsCold = false, dpmsHdr = false;
            (void)applyDpmsLocked(/*blank=*/false, &dpmsCold, &dpmsHdr);
            if (dpmsCold) {
                coldBroughtUp = true;
                hdrChanged = true;
                hdrActive = dpmsHdr;
            }
        } else if (wakeAct == rdna4fbprimary::PrimaryS3WakeAction::FastWakeLive) {
            (void)pinUclkForModesetLocked(driver);
            bool wakeNeedsRetrain = (fCurrentMode != fHwCommittedMode) ||
                                    (fVrrModeEnabled != fHwCommittedVrrMode) ||
                                    hadDeferredMode;
            bool wakeLeaseHeld = true;
            if (fActiveOutput.found && rdna4dcn::bind(driver) == 0u) {
                PrimaryLeaseHolder lease(getRegistryEntryID());
                wakeLeaseHeld = lease.ensure();
                if (wakeLeaseHeld) {
                    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-wake", fMaxDispClkKhz, fMaxDppClkKhz };
                    if (fActiveOutput.isDp && fActiveOutput.auxValid) {
                        const rdna4ddcpad::DdcPadHw padHw = make_ddc_pad_hw(&cookie);
                        if (fActiveOutput.aux < rdna4ddcpad::kMaxDdcLines &&
                            rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(fActiveOutput.aux), /*i2cMode=*/false)) {
                            RDNA4LOG("primary-fb: wake restored DP AUX%u pads to AUX mode", fActiveOutput.aux);
                        }
                        if (fHpdRecoverAllowed && fActiveOutput.hpd < rdna4hpd::kMaxHpdPins &&
                            fActiveOutput.dig < rdna4hpd::kMaxDigInsts) {
                            const uint32_t hs   = rdna4dcn::readSeg(2u, rdna4hpd::hpd_status_reg(fActiveOutput.hpd));
                            const uint32_t fifo = rdna4dcn::readSeg(2u, rdna4hpd::dig_fifo_ctrl0_reg(fActiveOutput.dig));
                            const uint32_t vid  = rdna4dcn::readSeg(2u, rdna4modeset::kSeg2Dp0VidStreamCntl +
                                                                    fActiveOutput.dig * rdna4hpd::kSeg2DigStride);
                            if (rdna4hpd::hpd_sense_connected(hs) &&
                                (rdna4hpd::dig_fifo_has_error(fifo) || vid == 0xFFFFFFFFu ||
                                 (vid & 0x00010001u) != 0x00010001u)) {
                                wakeNeedsRetrain = true;
                            }
                        }
                    }
                    if (!wakeNeedsRetrain) {
                        const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                        const uint8_t wakeFmtBpc = rdna4modeset::normalizeLinkBpc(fLinkBpc);
                        const bool wakeFmtIsDvi = activeOutputIsDviLocked();
                        const bool wakeFmtIsRgb = activeOutputIsRgbLocked();
                        if (!rdna4modeset::programPlaneFormat(hw, fActiveOutput.otg,
                                                              static_cast<int32_t>(fCurrentDepth),
                                                              wakeFmtBpc, wakeFmtIsDvi, wakeFmtIsRgb)) {
                            RDNA4LOG("primary-fb: S3 fast wake plane format sync failed otg=%u depth=%d — retraining",
                                     fActiveOutput.otg, static_cast<int>(fCurrentDepth));
                            wakeNeedsRetrain = true;
                        }
                    }
                }
            }
            wakeNeedsRetrain = rdna4dpms::primary_wake_needs_retrain(wakeLeaseHeld, wakeNeedsRetrain);
            const bool prevWakeHdrActive = fHdrActive;
            bool wakeHdrChanged = false;
            IOReturn wakeRetrainRc = kIOReturnSuccess;
            if (wakeNeedsRetrain) {
                RDNA4LOG("primary-fb: S3 wake detected DIG FIFO/stream fault or deferred mode on otg=%u — retraining", activeOtg());
                wakeRetrainRc = applyHardwareModeLocked(fCurrentMode, fCurrentDepth,
                                                        /*forceRetrain=*/true, /*deferPostModePolicy=*/true,
                                                        &wakeHdrChanged);
            } else {
                rdna4edidmodes::DetailedTiming curTiming {};
                if (rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming)) {
                    syncAudioAndVrrLocked(driver, curTiming);
                }
            }
            syncHdr10SignalingLocked(&hdrChanged, &hdrActive, /*forceReprogram=*/!wakeNeedsRetrain);
            hdrChanged = hdrChanged || wakeHdrChanged || (fHdrActive != prevWakeHdrActive);
            hdrActive = fHdrActive;
            fWsaaDeferredModePending = false;
            if (rdna4dpms::primary_wake_is_lit(wakeLeaseHeld, wakeNeedsRetrain,
                                               wakeRetrainRc == kIOReturnSuccess)) {
                recordHwCommittedLocked();
            } else {
                RDNA4LOG("primary-fb: S3 wake retrain failed (rc=%#x lease=%u)",
                         wakeRetrainRc, wakeLeaseHeld ? 1u : 0u);
                fWakeUnconfirmed = true;
                armWakeRetryLocked();
            }
            optimizeDet0AndUclkLocked(driver);
            clearCursorDpmsSuspended(/*invalidateVram=*/false);
            markCursorNeedsProgram();
        }
        resetWsaaDeferStateLocked();
        bool wakeHdcpIsHpo = false, wakeHdcpIsFrl = false;
        const rdna4hdcp::DisplayBinding wakeHdcpBinding = buildHdcpBindingLocked(&wakeHdcpIsHpo, &wakeHdcpIsFrl);
        const bool wakeHdcpConn = fDisplayConnected;
        IOLockUnlock(fFbLock);

        garnet::dcn::sharedDisplayHdcpController().onDpmsWake(0u);
        syncHdcpBindingUnlocked(wakeHdcpConn, wakeHdcpBinding, wakeHdcpIsHpo, wakeHdcpIsFrl);

        if (coldBroughtUp) {
            finishColdWakeUnlocked(driver, hdrActive);
        }

        syncHardwareVbl(!__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE), driver);
        scheduleVblTimerIfEnabled(/*beginBlankDrain=*/fWakeUnconfirmed);
        syncWakeRetry();
        syncHardwareHpd(true, driver);
        rdna4dcn::primaryHpdRecoverAckAll();
        reprogramCursorAfterModeset();
    } else if (fFbLock) {
        IOLockLock(fFbLock);
        resetWsaaDeferStateLocked();
        IOLockUnlock(fFbLock);
    } else {
        setWsaaDeferAtomic(false);
    }

    // Notify GarnetDisplayDdc and restore DCN 4.1 hardware gamma strictly OUTSIDE fFbLock.
    garnet_ddc_on_s3_resume(0u);
    if (hdrChanged) {
        garnet_ddc_set_hdr_active(0u, hdrActive);
    }
    refreshPmBootPropertiesUnlocked(/*publishBootHandoff=*/false);
    if (driver && rdna4dcn::bind(driver) == 0u) {
        PrimaryLeaseHolder gammaLease(getRegistryEntryID());
        if (gammaLease.ensure()) {
            uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
            const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
            (void)garnet::dcn::sharedDisplayGammaController().syncTransitionForPipes(
                gammaPipes, gammaPipeCount, /*reconnect=*/coldBroughtUp && !sameEdid);
        }
    }
    syncUclkWatchdog();
    syncHdrExitTimer();
}

void AMDGarnetPrimaryFramebuffer::onSystemShutdown(GarnetDriver *knownDriver, uint32_t specifier) {
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&fS5Quiesced, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0u; i < 2000u; ++i) {
            if (__atomic_load_n(&fS5Quiesced, __ATOMIC_ACQUIRE) == 2u) break;
            IOSleep(1);
        }
        return;
    }

    (void)specifier;
    __atomic_store_n(&fSystemSleeping, 1u, __ATOMIC_RELEASE);
    garnet_primary_fb_block_system_transitions(true);
    setWsaaDeferAtomic(false);

    GarnetDriver *drv = knownDriver ? knownDriver : retainOwnerDriver();
    const bool ownDrv = (knownDriver == nullptr && drv != nullptr);

    // Ensure RunPM is awake and stopped (and FAMS2 disarmed) before any BAR5 MMIO
    // and before fStopping=1 fences disarmFams2ForSleep().
    if (drv) {
        drv->quiesceForEarlyShutdown();
    }

    // Fence all subsequent cursor, property, audio, timer, and IRQ callbacks before D3hot.
    __atomic_store_n(&fStopping, 1u, __ATOMIC_SEQ_CST);
    drainSystemTransitions();
    if (fCursorLock) {
        IOLockLock(fCursorLock);
        IOLockUnlock(fCursorLock);
    }

    const bool mmioOk = drv && drv->mmioAccessibleForShutdown();

    // Quiesce DDC, gamma, and HDCP strictly OUTSIDE fFbLock.
    garnet_ddc_on_s3_suspend(0u);
    garnet::dcn::sharedDisplayGammaController().quiesceAllForS3();
    garnet::dcn::sharedDisplayHdcpController().onHpdUnplug(0u);

    // Permanently cancel and remove UCLK, HDR exit, VBL, and HPD timers (strictly outside locks).
    teardownWakeRetry();
    teardownUclkWatchdog();
    teardownHdrExitTimer();
    if (mmioOk) {
        syncHardwareVbl(false, drv);
        syncHardwareHpd(false, drv);
    }
    teardownVblAndHpdTimers();

    if (fFbLock) {
        IOLockLock(fFbLock);
        resetWsaaDeferStateLocked();
        if (mmioOk) {
            teardownAudioAndVrrLocked(drv, "s5-shutdown");
            const bool runtimeHung = amdgpu::n1c_hung();
            if (fActiveOutput.found && (fHdrActive || fHdrExitDefer.pending) &&
                !runtimeHung && rdna4dcn::bind(drv) == 0u) {
                fHdrExitDefer.cancel();
                rdna4_display_txn hdrTxn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                if (hdrTxn.ok) {
                    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-s5-hdr",
                                             fMaxDispClkKhz, fMaxDppClkKhz };
                    const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                    if (fActiveOutput.isDp) {
                        // Keep GSP3 armed transmitting EOTF=0 SDR HDR-SMD across remaining shutdown
                        // frames instead of clearing GSP3 immediately (0 us).
                        (void)rdna4modeset::beginHdr10Exit(hw, fActiveOutput);
                    } else {
                        rdna4edidmodes::DetailedTiming curT {};
                        const uint8_t curVic = rdna4fbprimary::modeForId(fModes, fCurrentMode, &curT)
                                                   ? rdna4edidmodes::matchCtaVic(curT)
                                                   : 0u;
                        (void)rdna4hdmi::sync_hdmi_hdr10_signaling(
                            hw, activeOtg(), fActiveOutput.dig, false, fHdrMeta,
                            fHdmiPrior.pixelEncoding, activeOtg(), curVic);
                    }
                    fHdrActive = false;
                    fHdrPayloadDirty = false;
                }
            } else if (runtimeHung) {
                // Hung GPU / pending warm-restart Mode-1 reset: do not take a display
                // lease or send HDR10 exit MMIO writes.
                fHdrExitDefer.cancel();
                fHdrActive = false;
                fHdrPayloadDirty = false;
            }
            if (fActiveOutput.found && !fActiveOutput.isDp && !runtimeHung &&
                (fHdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl || fActiveOutput.isHpo) &&
                rdna4dcn::bind(drv) == 0u) {
                rdna4hdmi::HdmiRoute route {};
                route.otg     = activeOtg();
                route.dig     = fActiveOutput.dig;
                route.link    = (fActiveOutput.link < 4u) ? fActiveOutput.link : fActiveOutput.dig;
                route.hpd     = __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE);
                route.ddcLine = fDdcLine;
                route.pllIdx  = static_cast<uint8_t>(route.link & 3u);
                const uint32_t partner =
                    fOdmCombined ? __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE)
                                 : rdna4modeset::kNoPartnerPipe;
                const bool frlOffOk = rdna4dcn::quiesceHdmiFrlForShutdown(drv, route, fOdmCombined, partner);
                fHdmiPrior.transport = rdna4hdmi::HdmiTransport::None;
                fHdmiPrior.frlRate   = rdna4hdmi::FrlRate::None;
                syncFrlDigAtomicLocked();
                RDNA4LOG("primary-fb: s5 HDMI FRL quiesce otg=%u link=%u ddc=%u ok=%u",
                         route.otg, route.link, route.ddcLine, frlOffOk ? 1u : 0u);
            }
        }
        IOLockUnlock(fFbLock);
    } else {
        setWsaaDeferAtomic(false);
    }

    if (mmioOk) {
        rdna4dcn::primaryHpdShutdown();
        rdna4dcn::primaryVblShutdown();
    }

    // Release the IOPMrootDomain idle-sleep assertion explicitly on S5/restart so
    // power-management shutdown never waits on a lingering framebuffer assertion.
    releaseIdleSleepAssertion();

    __atomic_store_n(&fS5Quiesced, 2u, __ATOMIC_RELEASE);
    if (ownDrv) drv->release();
}

void AMDGarnetPrimaryFramebuffer::systemWillShutdown(IOOptionBits specifier) {
    onSystemShutdown(nullptr, static_cast<uint32_t>(specifier));
    fbSuperSystemWillShutdown(this, specifier);
}

bool AMDGarnetPrimaryFramebuffer::didTerminate(IOService *provider, IOOptionBits options, bool *defer) {
    // Surprise-removal / eGPU disconnect teardown: fence all callbacks and avoid touching
    // BAR5 MMIO when PCI link is already gone.
    __atomic_store_n(&fStopping, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&fFrlDigAtomic, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    setWsaaDeferAtomic(false);

    garnet::dcn::sharedDisplayHdcpController().unbindHead(0u);
    detachDdcUnlocked();

    if (fFbLock) {
        IOLockLock(fFbLock);
        resetWsaaDeferStateLocked();
        fDisplayConnected = false;
        __atomic_store_n(&fDisplayConnectedAtomic, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(fFbLock);
    }

    if (GarnetDriver *drv = retainOwnerDriver()) {
        const bool mmioOk = drv->mmioAccessibleForShutdown();
        if (mmioOk && fFbLock) {
            IOLockLock(fFbLock);
            teardownAudioAndVrrLocked(drv, "didTerminate");
            IOLockUnlock(fFbLock);
        }
        rdna4dcn::audioCancelPropertyNotify(this);
        if (mmioOk) {
            syncHardwareVbl(false, drv);
            syncHardwareHpd(false, drv);
        }
        drv->release();
    }

    teardownWakeRetry();
    teardownUclkWatchdog();
    teardownHdrExitTimer();
    teardownVblAndHpdTimers();
    teardownCursorSlot();
    unregisterPeerFromDriver();
    releaseIdleSleepAssertion();

    setWsaaDeferAtomic(false);
    garnet_registry_release_primary_fb(this);
    __atomic_store_n(&fGpuIndex, 0xFFFFFFFFu, __ATOMIC_RELEASE);

#if GARNET_BOOTKC_LATEBIND
    return IOService::didTerminate(provider, options, defer);
#else
    return IOFramebuffer::didTerminate(provider, options, defer);
#endif
}
