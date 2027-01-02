// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbModeset.cpp: DCN 4.01 hardware modeset orchestration
// (DP link/MSA/DSC via dcn41_modeset.h, HDMI 2.0/2.1 via dcn_hdmi_modeset.h,
// DALSMC DISPCLK/DPPCLK caps and hard-min raises, DML2.1 DET/FAMS2/UCLK hook),
// HUBP/CNVC 8/10-bpc plane switching, HDR10 signaling, and VRR/Audio sync.

#include "GarnetPrimaryFramebufferInternal.hpp"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_smu.h"
#include "amd/native_disp.h"
#include "amd/smu_dal.h"
#include "amd/smu_dal_pure.h"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dml21_bridge.h"
#include "dcn/dcn41_dml21_soc.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_hdmi_frl_pure.h"
#include "dcn/dcn41_i2c_aux_xfer.hpp"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn41_uhbr_pure.h"
#include "dcn/GarnetAudioRate.h"
#include "dcn/GarnetDisplayDdc.hpp"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_multihead.h"
#include "dcn/dcn_display_pipe.h"
#include "dcn/dcn_secondary_plane_pure.h"
#include "dcn/dcn_vrr.h"

namespace garnet_primary_fb_internal {

namespace {

rdna4modeset::DegradedLinkCap sDegradedLinkCaps[4] {};

bool uhbr_boot_arg_allowed() {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-uhbr", &arg, sizeof(arg));
    return rdna4uhbr::boot_arg_enabled(present, arg);
}

bool dp_dsc_boot_arg_allowed() {
    uint32_t arg = 1u;
    const bool present = PE_parse_boot_argn("garnet-dp-dsc", &arg, sizeof(arg));
    return rdna4uhbr::dp_dsc_boot_arg_enabled(present, arg);
}

rdna4dml::Link dp_rate_to_dml_link(uint8_t rateCode) {
    switch (rateCode) {
    case 0x06u: return rdna4dml::Link::DpRbr;
    case 0x0au: return rdna4dml::Link::DpHbr;
    case 0x14u: return rdna4dml::Link::DpHbr2;
    case 0x1eu: return rdna4dml::Link::DpHbr3;
    case 0x01u: return rdna4dml::Link::DpUhbr10;
    case 0x04u: return rdna4dml::Link::DpUhbr13_5;
    case 0x02u: return rdna4dml::Link::DpUhbr20;
    default:    return rdna4dml::Link::DpHbr2;
    }
}

bool odm_apply_modeset_hook(void *cookie,
                            uint32_t otg,
                            uint32_t primaryPipe,
                            uint32_t partnerPipe,
                            bool enableCombine,
                            uint32_t hActive,
                            uint32_t vActive,
                            bool dscEnabled,
                            uint32_t dscSlicesTotal,
                            uint32_t dscSliceChunkBytes) {
    auto *drv = static_cast<GarnetDriver *>(cookie);
    if (!drv) return false;
    const rdna4multi::OdmCombineRegs regs = rdna4multi::compute_odm_combine_regs(
        otg, primaryPipe, partnerPipe, hActive, vActive, enableCombine,
        dscEnabled, dscSlicesTotal, dscSliceChunkBytes);
    if (!regs.valid) return false;
    return rdna4dcn::applyOdmCombine(drv, regs, /*modeRequired=*/true);
}

bool hw_reg_needs_rmw_lease(uint32_t segIdx, uint32_t off) {
    return segIdx == 1u ||
           (segIdx == 2u && (off == rdna4hdmiauto::kSeg2DccgGateDisable3 ||
                             off == rdna4modeset::kSeg2DcIpReqCntl)) ||
           (segIdx == 3u && (off == rdna4uhbr::kSeg3HpoTopClkCntl ||
                             off == rdna4uhbr::kSeg3HpoTopHwCntl));
}

uint32_t hw_rd_seg(void *cookie, uint32_t segIdx, uint32_t off) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease && hw_reg_needs_rmw_lease(segIdx, off) && !c->lease->ensure()) {
        return 0xffffffffu;
    }
    return rdna4dcn::readSeg(segIdx, off);
}

bool hw_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease && !c->lease->ensure()) return false;
    return rdna4dcn::writeSegAllowlisted(segIdx, off, val, (c && c->tag) ? c->tag : "primaryfb");
}

uint32_t hw_rd_seg1(void *cookie, uint32_t seg1Off) {
    return hw_rd_seg(cookie, 1u, seg1Off);
}

bool hw_wr_seg1(void *cookie, uint32_t seg1Off, uint32_t val) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease && !c->lease->ensure()) return false;
    return rdna4dcn::writeSegAllowlisted(1u, seg1Off, val, (c && c->tag) ? c->tag : "primaryfb-seg1");
}

uint32_t hw_rd_seg2(void *cookie, uint32_t seg2Off) {
    return hw_rd_seg(cookie, 2u, seg2Off);
}

bool hw_wr_seg2(void *cookie, uint32_t seg2Off, uint32_t val) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease && !c->lease->ensure()) return false;
    return rdna4dcn::writeSegAllowlisted(2u, seg2Off, val, (c && c->tag) ? c->tag : "primaryfb-seg2");
}

uint32_t hw_rd_seg3(void *cookie, uint32_t seg3Off) {
    return hw_rd_seg(cookie, 3u, seg3Off);
}

bool hw_wr_seg3(void *cookie, uint32_t seg3Off, uint32_t val) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease && !c->lease->ensure()) return false;
    return rdna4dcn::writeSegAllowlisted(3u, seg3Off, val, (c && c->tag) ? c->tag : "primaryfb-seg3");
}

uint64_t hw_now_us(void *) {
    return fb_now_ns() / 1000ull;
}

void hw_delay_us(void *cookie, uint32_t us) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (us >= 1000u) {
        // Yield exclusive display lease across >=1 ms waits (link training, polls) while
        // ScopedDisplayTransition keeps scanout transitions serialized.
        if (c && c->lease) c->lease->release();
        IOSleep(us / 1000u);
    }
    const uint32_t rem = us % 1000u;
    if (rem > 0u) IODelay(rem);
}

void hw_sleep_ms(void *cookie, uint32_t ms) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (ms > 0u) {
        if (c && c->lease) c->lease->release();
        IOSleep(ms);
    }
}

bool hw_raise_clocks(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease) c->lease->release();
    if (!c || !c->drv || !c->drv->deviceContext()) return false;
    const auto &dev = *c->drv->deviceContext();
    if (!dev.smuOnline) return false;

    const uint32_t otgIdx = (c->out && c->out->found) ? c->out->otg : 0u;
    // Skip SMU RPC only when our last SMU-requested hard-min already covers need
    // (never live DFS, which can reflect transient PMFW policy above a lowered hard-min).
    if (amdgpu::smu_dal_requested_clocks_satisfy(dispClkKhz, dppClkKhz)) {
        amdgpu::smu_dal_record_pipe_display_clocks(otgIdx, dispClkKhz, dppClkKhz);
        return true;
    }
    if (c->maxDispClkKhz > 0u && dispClkKhz > c->maxDispClkKhz) return false;
    if (c->maxDppClkKhz > 0u && dppClkKhz > c->maxDppClkKhz) return false;

    rdna4dal::Decoded after {};
    return amdgpu::smu_dal_set_pipe_display_clocks(
               dev, otgIdx, dispClkKhz, dppClkKhz, c->maxDispClkKhz, c->maxDppClkKhz, &after) == kIOReturnSuccess;
}

bool hw_dmub_submit(void *cookie, const uint32_t cmdDwords[16]) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease && !c->lease->ensure()) return false;
    return rdna4dcn::dmubSubmitRaw(c ? c->drv : nullptr, cmdDwords);
}

bool hw_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                    uint8_t swing, uint8_t preEmph) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (!c || !c->out || !c->out->found) return false;
    if (c->lease && !c->lease->ensure()) return false;
    rdna4dpms::DmubCmd cmd {};
    if (!rdna4dpms::build_phy_control_cmd(&cmd, *c->out, action, rateCode, lanes, swing, preEmph, 0u)) {
        return false;
    }
    return rdna4dcn::dmubSubmitRaw(c->drv, cmd.dw);
}

bool hw_hpo_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                        uint8_t ffePreset, uint8_t hpoInstance) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (!c || !c->out || !c->out->found) return false;
    if (c->lease && !c->lease->ensure()) return false;
    rdna4aux::ActiveOutput hpoOut = *c->out;
    hpoOut.isHpo      = true;
    hpoOut.outMux     = rdna4uhbr::kOtgOutMuxHpoDp;
    hpoOut.hpoLinkEnc = hpoInstance & 3u;
    rdna4dpms::DmubCmd cmd {};
    if (!rdna4dpms::build_phy_control_cmd(&cmd, hpoOut, action, rateCode, lanes, ffePreset, 0u, 0u)) {
        return false;
    }
    return rdna4dcn::dmubSubmitRaw(c->drv, cmd.dw);
}

bool hw_wr_azalia(void *cookie, uint32_t seg2Off, uint32_t val) {
    auto *c = static_cast<PrimaryHwCookie *>(cookie);
    if (c && c->lease && !c->lease->ensure()) return false;
    return rdna4dcn::writeAzaliaSeg2(seg2Off, val);
}

uint32_t resolve_dp_dto_source_clock_hz(const PrimaryHwCookie *cookie) {
    uint32_t pll = 0u;
    uint32_t dfs = 0u;
    rdna4dal::ClockSnapshot snap {};
    if (rdna4dcn::dcn_dal_clock_snapshot(&snap)) {
        pll = snap.references.pllRequest;
        dfs = snap.references.dpRefDfs;
    }
    if ((pll == 0u || pll == 0xffffffffu || dfs == 0u || dfs == 0xffffffffu) &&
        cookie && cookie->drv) {
        pll = cookie->drv->mmioRead32(rdna4dal::kRegPllReq);
        dfs = cookie->drv->mmioRead32(rdna4dal::kRegDpRefDfs);
    }
    const uint32_t dtoMod = (cookie && cookie->out && cookie->out->found && cookie->out->otg < 4u)
                                ? rdna4dcn::readSeg(1u, rdna4modeset::kSeg1DpDto0Modulo + cookie->out->otg * 4u)
                                : 0u;
    return rdna4hdmiauto::resolve_dpref_clk_hz(pll, dfs, dtoMod);
}

} // namespace

void reset_degraded_link_cap(uint32_t aux) {
    if (aux < 4u) sDegradedLinkCaps[aux].reset();
}

rdna4modeset::Hw make_modeset_hw(PrimaryHwCookie *cookie) {
    rdna4modeset::Hw hw {};
    hw.cookie      = cookie;
    hw.rdSeg       = hw_rd_seg;
    hw.wrSeg       = hw_wr_seg;
    hw.raiseClocks   = hw_raise_clocks;
    hw.phyControl    = hw_phy_control;
    hw.hpoPhyControl = hw_hpo_phy_control;
    hw.nowUs         = hw_now_us;
    hw.delayUs     = hw_delay_us;
    hw.auxIo       = rdna4aux::Io{ cookie, hw_rd_seg2, hw_wr_seg2, hw_now_us, hw_delay_us, hw_rd_seg };
    hw.dmubSubmit  = hw_dmub_submit;
    hw.dpRefClkHz  = resolve_dp_dto_source_clock_hz(cookie);
    return hw;
}

rdna4ddcpad::DdcPadHw make_ddc_pad_hw(PrimaryHwCookie *cookie) {
    rdna4ddcpad::DdcPadHw hw {};
    hw.cookie  = cookie;
    hw.rdSeg2  = hw_rd_seg2;
    hw.wrSeg2  = hw_wr_seg2;
    hw.sleepMs = hw_sleep_ms;
    return hw;
}

rdna4audio::AudioHw make_audio_hw(PrimaryHwCookie *cookie) {
    rdna4audio::AudioHw hw {};
    hw.cookie       = cookie;
    hw.rdSeg1       = hw_rd_seg1;
    hw.wrSeg1       = hw_wr_seg1;
    hw.rdSeg2       = hw_rd_seg2;
    hw.wrSeg2       = hw_wr_seg2;
    hw.wrAzaliaSeg2 = hw_wr_azalia;
    hw.dpDtoSourceClockKhz = resolve_dp_dto_source_clock_hz(cookie) / 1000u;
    return hw;
}

rdna4det::Hw make_det_hw(PrimaryHwCookie *cookie) {
    rdna4det::Hw hw {};
    hw.cookie  = cookie;
    hw.rdSeg2  = hw_rd_seg2;
    hw.wrSeg2  = hw_wr_seg2;
    hw.delayUs = hw_delay_us;
    hw.rdSeg1  = hw_rd_seg1;
    hw.wrSeg1  = hw_wr_seg1;
    hw.rdSeg3  = hw_rd_seg3;
    hw.wrSeg3  = hw_wr_seg3;
    return hw;
}

void query_max_display_clocks(GarnetDriver *drv, uint32_t *maxDispKhz, uint32_t *maxDppKhz) {
    uint32_t dispKhz = 0u;
    uint32_t dppKhz  = 0u;
    if (drv && drv->deviceContext() && drv->deviceContext()->smuOnline) {
        const auto &dev = *drv->deviceContext();
        (void)amdgpu::smu_dal_query_clock_max_khz(dev, rdna4dal::kClkDispclk, &dispKhz);
        (void)amdgpu::smu_dal_query_clock_max_khz(dev, rdna4dal::kClkDppclk, &dppKhz);
    }
    if (maxDispKhz) *maxDispKhz = dispKhz;
    if (maxDppKhz)  *maxDppKhz  = dppKhz;
}

} // namespace garnet_primary_fb_internal

using namespace garnet_primary_fb_internal;

bool AMDGarnetPrimaryFramebuffer::disarmFams2BeforeVrrLocked(GarnetDriver *driver) {
    const uint32_t otg = activeOtg();
    rdna4vrr::Fams2VrrArbiterState arb {};
    arb.fams2Armed = fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed;
    arb.uclkUnpinned = (fUclkFloor == UclkFloor::MayBeLowered);
    arb.vrrActiveMask = rdna4dcn::vrrActivePipeMask();
    const rdna4vrr::Fams2VrrDecision dec = rdna4vrr::planVrrArmForPipe(arb, otg);
    if (!dec.allowVrrArm) return false;

    // Pin UCLK and disarm FAMS2 strictly OUTSIDE any display lease so SmuSeq never nests inside rdna4_display_txn.
    if (dec.pinUclkFirst) {
        if (!driver || !pinUclkForModesetLocked(driver)) {
            RDNA4LOG("primary-fb: VRR arm refused (UCLK pin failed before FAMS2 disarm)");
            return false;
        }
    }
    if (dec.disarmFams2First) {
        ++fUclkWatchGeneration;
        disarmFams2Locked(driver, rdna4fams2rt::DisarmReason::VrrActive, /*pinUclk=*/false);
        if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.dalsmcArmed) {
            RDNA4LOG("primary-fb: VRR arm refused (FAMS2 remained armed after disarm)");
            return false;
        }
    }
    return true;
}

void AMDGarnetPrimaryFramebuffer::syncVrrOnlyLocked(GarnetDriver *driver,
                                                    const rdna4edidmodes::DetailedTiming &timing,
                                                    bool auxAlreadyHeld) {
    if (!driver || !fActiveOutput.found) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    const bool wantArm = rdna4vrr::should_arm_hardware(fVrr.gateEnabled, fVrr.osEnabled, fVrr.forceArm);
    if (wantArm && fVrr.caps.supported && !disarmFams2BeforeVrrLocked(driver)) {
        return;
    }

    PrimaryLeaseHolder lease(getRegistryEntryID());
    if (!lease.ensure()) {
        RDNA4LOG("primary-fb: VRR sync skipped (display lease busy)");
        return;
    }

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-vrr", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4modeset::Hw msHw = make_modeset_hw(&cookie);

    rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps, &timing, fActiveOutput.isDp);
    if (rdna4vrr::should_arm_hardware(fVrr.gateEnabled, fVrr.osEnabled, fVrr.forceArm) &&
        fVrr.caps.supported && fActiveOutput.isDp && fActiveOutput.auxValid) {
        const uint8_t auxIdx = static_cast<uint8_t>(fActiveOutput.aux);
        if (!auxAlreadyHeld) {
            rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
            if (auxTxn.held()) {
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
                garnet_ddc_on_modeset_complete(0u);
            } else {
                RDNA4LOG("primary-fb: VRR apply skipped (AUX%u busy)", auxIdx);
            }
        } else {
            rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
            (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
            rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
        }
    } else {
        (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
    }
}

void AMDGarnetPrimaryFramebuffer::teardownVrrOnlyLocked(GarnetDriver *driver,
                                                        const char *reason,
                                                        bool auxAlreadyHeld) {
    if (!driver || !fActiveOutput.found || !fVrr.active) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    PrimaryLeaseHolder lease(getRegistryEntryID());
    if (!lease.ensure()) {
        RDNA4LOG("primary-fb: VRR teardown skipped (display lease busy)");
        return;
    }

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-vrroff", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4modeset::Hw msHw = make_modeset_hw(&cookie);
    rdna4edidmodes::DetailedTiming cur {};
    const uint32_t vTot = rdna4fbprimary::modeForId(fModes, fCurrentMode, &cur)
                              ? static_cast<uint32_t>(cur.vTotal())
                              : 0u;
    if (fActiveOutput.isDp && fActiveOutput.auxValid) {
        const uint8_t auxIdx = static_cast<uint8_t>(fActiveOutput.aux);
        if (!auxAlreadyHeld) {
            rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
            if (auxTxn.held()) {
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
            } else {
                rdna4aux::ActiveOutput noAuxOut = fActiveOutput;
                noAuxOut.auxValid = false;
                rdna4dcn::vrrTeardown(this, fVrr, msHw, noAuxOut, vTot, reason);
            }
        } else {
            rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
            rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
            rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
        }
    } else {
        rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::applyVrrOsToggleLocked(GarnetDriver *driver,
                                                             bool enable,
                                                             bool fromAttr,
                                                             bool *outNeedUclkWatchdog) {
    if (outNeedUclkWatchdog) *outNeedUclkWatchdog = false;
    if (enable && (!fVrr.gateEnabled || !fVrr.caps.valid || !fVrr.caps.supported)) {
        return kIOReturnUnsupported;
    }

    if (fromAttr) {
        fVrrAttrEnabled = enable;
        if (!enable) fVrrModeEnabled = false;
    } else {
        fVrrModeEnabled = enable;
    }
    const bool nextOs = fVrrAttrEnabled || fVrrModeEnabled;
    fVrr.osEnabled = nextOs;

    const bool hwAllowed = driver != nullptr && fActiveOutput.found && !fDpmsBlanked &&
                           __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
                           __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u &&
                           !garnet_primary_fb_transitions_blocked();
    rdna4edidmodes::DetailedTiming curTiming {};
    const bool haveTiming = rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming);

    if (!hwAllowed) {
        rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps,
                                         haveTiming ? &curTiming : nullptr,
                                         fActiveOutput.found ? fActiveOutput.isDp : fIsDp);
        return kIOReturnSuccess;
    }

    if (rdna4vrr::should_arm_hardware(fVrr.gateEnabled, fVrr.osEnabled, fVrr.forceArm)) {
        if (!disarmFams2BeforeVrrLocked(driver)) {
            if (fromAttr) fVrrAttrEnabled = false;
            else fVrrModeEnabled = false;
            fVrr.osEnabled = fVrrAttrEnabled || fVrrModeEnabled;
            return kIOReturnNotReady;
        }
        if (haveTiming) {
            syncVrrOnlyLocked(driver, curTiming);
        }
        if (outNeedUclkWatchdog) *outNeedUclkWatchdog = true;
        return kIOReturnSuccess;
    }

    if (fVrr.active) {
        teardownVrrOnlyLocked(driver, "os-vrr-off");
    }
    rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps,
                                     haveTiming ? &curTiming : nullptr,
                                     fActiveOutput.isDp);

    // Re-arm FAMS2 / dynamic UCLK ONLY when VRR is inactive across ALL active pipes.
    rdna4vrr::Fams2VrrArbiterState arb {};
    arb.fams2Armed = fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed;
    arb.uclkUnpinned = (fUclkFloor == UclkFloor::MayBeLowered);
    arb.vrrActiveMask = rdna4dcn::vrrActivePipeMask();
    const rdna4vrr::Fams2VrrDecision dec = rdna4vrr::planVrrDisarmForPipe(arb, activeOtg());
    if (dec.allowFams2Arm && !rdna4dcn::autoSecondaryIsActive()) {
        optimizeDet0AndUclkLocked(driver);
    }
    if (outNeedUclkWatchdog) *outNeedUclkWatchdog = true;
    return kIOReturnSuccess;
}

void AMDGarnetPrimaryFramebuffer::syncAudioAndVrrLocked(GarnetDriver *driver,
                                                        const rdna4edidmodes::DetailedTiming &timing,
                                                        bool auxAlreadyHeld) {
    if (!driver || !fActiveOutput.found) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    // Enforce strict FAMS2 <-> VRR mutual exclusion strictly BEFORE acquiring any display lease.
    bool vrrArbOk = true;
    if (rdna4vrr::should_arm_hardware(fVrr.gateEnabled, fVrr.osEnabled, fVrr.forceArm) &&
        fVrr.caps.supported) {
        vrrArbOk = disarmFams2BeforeVrrLocked(driver);
    }

    bool audioApplied = false;
    {
        PrimaryLeaseHolder lease(getRegistryEntryID());
        if (!lease.ensure()) {
            RDNA4LOG("primary-fb: audio/VRR sync skipped (display lease busy)");
            return;
        }

        PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-av", fMaxDispClkKhz, fMaxDppClkKhz };
        const rdna4modeset::Hw msHw = make_modeset_hw(&cookie);
        const rdna4audio::AudioHw audHw = make_audio_hw(&cookie);

        rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps, &timing, fActiveOutput.isDp);
        if (vrrArbOk &&
            rdna4vrr::should_arm_hardware(fVrr.gateEnabled, fVrr.osEnabled, fVrr.forceArm) &&
            fVrr.caps.supported && fActiveOutput.isDp && fActiveOutput.auxValid) {
            const uint8_t auxIdx = static_cast<uint8_t>(fActiveOutput.aux);
            if (!auxAlreadyHeld) {
                rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
                if (auxTxn.held()) {
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                    (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
                    garnet_ddc_on_modeset_complete(0u);
                } else {
                    RDNA4LOG("primary-fb: VRR apply skipped (AUX%u busy)", auxIdx);
                }
            } else {
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
            }
        } else if (vrrArbOk) {
            (void)rdna4dcn::vrrApply(this, fVrr, msHw, fActiveOutput, timing);
        }

        rdna4dcn::audioRefreshCapabilities(this, fAudio, fEdid, fEdidLen, fActiveOutput);
        audioApplied = rdna4dcn::audioApply(this, fAudio, audHw, fActiveOutput, timing.pixelClockHz, fTrainedLinkRate);
    }
    if (audioApplied && fAudio.requestedValid) {
        replayCachedAudioRateLocked(&timing);
    }
}

void AMDGarnetPrimaryFramebuffer::teardownAudioAndVrrLocked(GarnetDriver *driver,
                                                            const char *reason,
                                                            bool auxAlreadyHeld) {
    if (!driver || !fActiveOutput.found) return;
    if (!fAudio.active && !fVrr.active) return;
    if (rdna4dcn::bind(driver) != 0u) return;

    PrimaryLeaseHolder lease(getRegistryEntryID());
    if (!lease.ensure()) {
        RDNA4LOG("primary-fb: audio/VRR teardown skipped (display lease busy)");
        return;
    }

    PrimaryHwCookie cookie { driver, &fActiveOutput, "primaryfb-avoff", fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4modeset::Hw msHw = make_modeset_hw(&cookie);
    const rdna4audio::AudioHw audHw = make_audio_hw(&cookie);

    if (fAudio.active) {
        rdna4dcn::audioTeardown(this, fAudio, audHw, fActiveOutput, reason);
    }
    if (fVrr.active) {
        rdna4edidmodes::DetailedTiming cur {};
        const uint32_t vTot = rdna4fbprimary::modeForId(fModes, fCurrentMode, &cur)
                                  ? static_cast<uint32_t>(cur.vTotal())
                                  : 0u;
        if (fActiveOutput.isDp && fActiveOutput.auxValid) {
            const uint8_t auxIdx = static_cast<uint8_t>(fActiveOutput.aux);
            if (!auxAlreadyHeld) {
                rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
                if (auxTxn.held()) {
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                    rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
                    rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
                } else {
                    // Always disable OTG DRR and SDPs even if AUX lock is busy.
                    rdna4aux::ActiveOutput noAuxOut = fActiveOutput;
                    noAuxOut.auxValid = false;
                    rdna4dcn::vrrTeardown(this, fVrr, msHw, noAuxOut, vTot, reason);
                }
            } else {
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
                rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
                rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
            }
        } else {
            rdna4dcn::vrrTeardown(this, fVrr, msHw, fActiveOutput, vTot, reason);
        }
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::message(UInt32 type, IOService *provider, void *argument) {
    if (type != kGarnetAudioSetRateMessage) {
        return fbSuperMessage(this, type, provider, argument);
    }
    if (!provider || !provider->getProperty("Garnet,HDAVersion")) {
        return kIOReturnNotPrivileged;
    }
    const auto *req = static_cast<const GarnetAudioRateRequest *>(argument);
    if (!req || req->magic != kGarnetAudioRateMagic ||
        req->version != kGarnetAudioRateVersion || !fFbLock) {
        return kIOReturnBadArgument;
    }
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        return kIOReturnNotReady;
    }
    IOLockLock(fFbLock);
    const bool ok = applyAudioRateLocked(req->sample_rate_hz, req->channels, req->endpoint);
    if (ok) {
        rdna4audio::AudioRateCache cache {};
        if (rdna4audio::recordAudioRateRequest(cache, req->sample_rate_hz,
                                               req->channels, req->endpoint)) {
            fAudio.requestedValid    = cache.valid;
            fAudio.requestedRateHz   = cache.requestedRateHz;
            fAudio.requestedChannels = cache.requestedChannels;
            fAudio.requestedEndpoint = cache.requestedEndpoint;
        }
    }
    IOLockUnlock(fFbLock);
    return ok ? kIOReturnSuccess : kIOReturnNotReady;
}

void AMDGarnetPrimaryFramebuffer::replayCachedAudioRateLocked(
    const rdna4edidmodes::DetailedTiming *overrideTiming) {
    if (!fAudio.requestedValid) return;
    rdna4audio::AudioRateCache cache {};
    cache.valid             = fAudio.requestedValid;
    cache.requestedRateHz   = fAudio.requestedRateHz;
    cache.requestedChannels = fAudio.requestedChannels;
    cache.requestedEndpoint = fAudio.requestedEndpoint;
    if (!rdna4audio::shouldReplayAudioRate(cache, fAudio.gateEnabled, fActiveOutput.found,
                                           fAudio.caps, fAudio.endpoint)) {
        return;
    }
    (void)applyAudioRateLocked(fAudio.requestedRateHz, fAudio.requestedChannels,
                               fAudio.requestedEndpoint, overrideTiming);
}

bool AMDGarnetPrimaryFramebuffer::applyAudioRateLocked(
    uint32_t rate_hz, uint32_t channels, uint32_t endpoint,
    const rdna4edidmodes::DetailedTiming *overrideTiming) {
    if (!fAudio.gateEnabled || !fActiveOutput.found ||
        !fAudio.caps.audioSupported || channels < 2u || channels > 8u ||
        (channels & 1u) != 0u) {
        return false;
    }
    const uint8_t rate_bit = rdna4audio::rateBitForHz(rate_hz);
    if (rate_bit == 0u || (fAudio.caps.lpcmRateMask & rate_bit) == 0u) return false;
    if (endpoint == 0xFFFFFFFFu) endpoint = fAudio.endpoint;
    if (endpoint != fAudio.endpoint || endpoint >= rdna4audio::kMaxAzaliaEndpoints) {
        return false;
    }

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) return false;
    if (rdna4dcn::bind(drv) != 0u) {
        drv->release();
        return false;
    }
    rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
    if (!txn.ok) {
        drv->release();
        return false;
    }
    rdna4edidmodes::DetailedTiming timing {};
    if (overrideTiming) {
        timing = *overrideTiming;
    } else if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &timing)) {
        drv->release();
        return false;
    }
    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-audio-rate",
                             fMaxDispClkKhz, fMaxDppClkKhz };
    const rdna4audio::AudioHw audHw = make_audio_hw(&cookie);
    rdna4audio::AudioConfig cfg {};
    cfg.sampleRateHz = rate_hz;
    cfg.channels = static_cast<uint8_t>(channels);
    cfg.bitsPerSample = 16u;
    cfg.speakerAlloc = fAudio.caps.speakerAlloc ? fAudio.caps.speakerAlloc : 0x01u;
    cfg.endpoint = endpoint;
    const bool ok = rdna4dcn::audioApply(this, fAudio, audHw, fActiveOutput,
                                         timing.pixelClockHz, fTrainedLinkRate, &cfg);
    drv->release();
    return ok;
}

IOReturn AMDGarnetPrimaryFramebuffer::applyPlaneDepthOnlyLocked(IOIndex depth,
                                                                bool *outHdrChanged,
                                                                bool *outHdrActive) {
    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) return kIOReturnBadArgument;

    if (depth == 1 && !allow30BitLocked()) {
        return kIOReturnUnsupported;
    }

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) return kIOReturnNotReady;
    (void)drv->ensureAwakeForDisplay();

    if (rdna4fbprimary::should_exit_hdr10_before_depth_switch(
            static_cast<int32_t>(depth), fHdrActive, fHdrRequested)) {
        bool chg = false, act = false;
        const IOIndex prevDepth = fCurrentDepth;
        fCurrentDepth = 0;
        syncHdr10SignalingLocked(&chg, &act);
        fCurrentDepth = prevDepth;
        if (chg) {
            if (outHdrChanged) *outHdrChanged = true;
            if (outHdrActive) *outHdrActive = act;
        }
    }

    IOReturn rc = kIOReturnIOError;
    if (rdna4dcn::bind(drv) == 0u) {
        if (!fActiveOutput.found) {
            rdna4aux::ActiveOutput live {};
            (void)detectLiveOutputLocked(drv, &live);
        }
        const uint32_t otg = activeOtg();
        rdna4dcn::ScopedDisplayTransition transGuard;
        PrimaryLeaseHolder lease(getRegistryEntryID());
        if (lease.ensure()) {
            const uint64_t clearBytes64 =
                (fConsoleRow != 0u && fConsoleH != 0u)
                    ? static_cast<uint64_t>(fConsoleRow) * static_cast<uint64_t>(fConsoleH)
                    : fConsoleLen;
            const uint32_t clearBytes = (clearBytes64 > 0xFFFFFFFFull)
                                            ? 0xFFFFFFFFu
                                            : static_cast<uint32_t>(clearBytes64);
            // Zero dirty console VRAM before rdna4disp_on_primary_modeset(true) points live HUBP0
            // back to fConsoleVram; under HDR10 PQ MPCC_OGAM is unblanked 10,000-nit bypass.
            if (rdna4fbprimary::should_clear_console_vram(/*geomChanged=*/false, isConsoleCleanLocked(),
                                                          rdna4disp_is_armed())) {
                clearConsoleVram(clearBytes);
            }
            rdna4disp_on_primary_modeset(true);
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-depth", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
            const uint8_t fmtBpc = rdna4modeset::normalizeLinkBpc(fLinkBpc);
            const bool fmtIsDvi = activeOutputIsDviLocked();
            const bool fmtIsRgb = activeOutputIsRgbLocked();
            if (rdna4modeset::programPlaneFormat(hw, otg, static_cast<int32_t>(depth), fmtBpc, fmtIsDvi, fmtIsRgb)) {
                rc = kIOReturnSuccess;
                RDNA4LOG("primary-fb: programmed OTG%u plane depth=%d (hubpFmt=%u cnvcFmt=%u fmtBpc=%u)",
                         otg, static_cast<int>(depth), pf.hubpFmt, pf.cnvcFmt,
                         static_cast<unsigned>(fmtBpc));
            } else {
                RDNA4LOG("primary-fb: programPlaneFormat(otg=%u depth=%d) FAILED", otg, static_cast<int>(depth));
            }
        } else {
            RDNA4LOG("primary-fb: applyPlaneDepthOnlyLocked(otg=%u depth=%d) lease busy",
                     otg, static_cast<int>(depth));
            rc = kIOReturnBusy;
        }
    }
    drv->release();
    return rc;
}

__attribute__((noinline))
bool AMDGarnetPrimaryFramebuffer::coldBringupPrimaryLocked(GarnetDriver *driver, uint32_t preferredHpd) {
    if (!driver || !driver->hasVerifiedBar0() || fBar0Phys == 0ull ||
        fConsolePhys < fBar0Phys || fConsoleLen < 4096ull ||
        rdna4dcn::bind(driver) != 0u) {
        return false;
    }
    auto *dev = driver->deviceContext();
    if (!dev || !dev->rmmio) return false;

    if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
        queryClockCapsLocked(driver);
    }

    struct ColdBringupScratch {
        rdna4atom::DisplayTopology            atomTopo {};
        rdna4atom::Board                      atomBoard {};
        rdna4hdmiauto::SecondaryRoute         routes[rdna4det::kNumPipes] {};
        uint8_t                               edid[rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize] {};
        rdna4aux::DpcdCaps                    dpcd {};
        rdna4hdmiauto::ScdcProbe              scdc {};
        rdna4hdmiauto::SecondaryFallbackLadder ladder {};
    };
    auto *sc = static_cast<ColdBringupScratch *>(IOMalloc(sizeof(ColdBringupScratch)));
    if (!sc) return false;
    bzero(sc, sizeof(*sc));

    const uint8_t *romBytes = nullptr;
    uint32_t romSize = 0u;
    if (driver->validatedVfctRom(&romBytes, &romSize) && romBytes && romSize > 0u) {
        (void)rdna4atom::parse_display_topology(romBytes, romSize, sc->atomTopo);
    }
    uint32_t secHpdMask = 0u, secDigMask = 0u, secLinkMask = 0u, secOtgMask = 0u;
    rdna4dcn::autoSecondaryOwnedResourceMasks(&secHpdMask, &secDigMask, &secLinkMask, &secOtgMask);
    const uint32_t nRoutes = rdna4hdmiauto::build_primary_cold_routes_from_topology(
        sc->atomTopo.valid ? &sc->atomTopo : nullptr, sc->routes, preferredHpd,
        secHpdMask, secDigMask, secLinkMask, secOtgMask);

    const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
                                 ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
                                 : rdna4aux::kDefaultDmuSeg2Base;
    PrimaryHwCookie dprefCk { driver, nullptr, "primaryfb-cold-dpref", fMaxDispClkKhz, fMaxDppClkKhz, nullptr };
    const uint32_t dprefClkHz = resolve_dp_dto_source_clock_hz(&dprefCk);
    const uint32_t refClkKhz = (driver->validatedAtomBoard(&sc->atomBoard) && sc->atomBoard.crystalKhz != 0u)
                                   ? sc->atomBoard.crystalKhz
                                   : rdna4secplane::kDefaultRefClkKhz;
    const uint64_t consoleVramOff = fConsolePhys - fBar0Phys;
    if (dev->vramMcBase == 0ull) {
        IOFree(sc, sizeof(ColdBringupScratch));
        return false;
    }
    uint64_t mcA = 0ULL;
    if (!rdna4secplane::bar0_off_to_mc(dev->vramMcBase, consoleVramOff, driver->bar0Limit, &mcA) ||
        (mcA & (rdna4secplane::kBufferAlignBytes - 1ULL)) != 0ULL) {
        RDNA4LOG("primary-fb: cold-bringup skipped (unaligned or out-of-BAR0 console MC %#llx)",
                 static_cast<unsigned long long>(mcA));
        IOFree(sc, sizeof(ColdBringupScratch));
        return false;
    }

    bool broughtUp = false;
    bool mmioUnavailable = false;
    uint32_t seenHpdMask = 0u;
    for (uint32_t ri = 0u; ri < nRoutes && !broughtUp && !mmioUnavailable; ++ri) {
        rdna4hdmiauto::SecondaryRoute cand = sc->routes[ri];
        if (!rdna4hdmiauto::route_valid(cand)) continue;
        const uint32_t hpdVal = driver->mmioRead32(dmuSeg2 + rdna4hpd::hpd_status_reg(cand.hpd));
        if (hpdVal == 0xFFFFFFFFu || !rdna4hpd::hpd_sense_connected(hpdVal)) continue;
        seenHpdMask |= (1u << cand.hpd);

        bzero(sc->edid, sizeof(sc->edid));
        uint32_t edidLen = 0u;
        sc->dpcd = rdna4aux::DpcdCaps {};
        sc->scdc = rdna4hdmiauto::ScdcProbe {};
        rdna4hdmiauto::reset_fallback_ladder(&sc->ladder);

        bool probed = false;
        if (cand.isDp) {
            const uint8_t auxLine = cand.auxLine;
            rdna4dcn::ScopedAuxExclusive auxTxn(auxLine);
            if (auxTxn.held()) {
                rdna4dcn::ddc_aux_set_dpms_blanked(auxLine, false);
                rdna4dcn::ddc_aux_set_modeset_active(auxLine, true);
                PrimaryLeaseHolder probeLease(getRegistryEntryID());
                const rdna4aux::ActiveOutput tmpOut = rdna4hdmiauto::active_output_for_route(cand, false);
                PrimaryHwCookie probeCk { driver, &tmpOut, "primaryfb-cold-probe",
                                          fMaxDispClkKhz, fMaxDppClkKhz, &probeLease };
                const rdna4modeset::Hw probeHw = make_modeset_hw(&probeCk);
                const rdna4ddcpad::DdcPadHw padHw = make_ddc_pad_hw(&probeCk);
                (void)rdna4hpd::restore_aux_routing(padHw, probeHw.auxIo, cand.auxLine, cand.hpd);
                // Pre-S3 DPMS blank places DP sinks into DPCD D3 (0x00600=0x02); wake to D0
                // before EDID/DPCD probing so primary DP recovers directly on D3cold wake.
                const rdna4dpms::WakePrepResult dpWake =
                    rdna4dpms::dpmsWakePrepare(probeHw, tmpOut, &padHw);

                size_t got = 0u;
                const uint32_t er = rdna4aux::readEdidOverAux(
                    probeHw.auxIo, cand.auxLine, cand.hpd, sc->edid, rdna4edidmodes::MaxBlocks, &got);
                uint32_t dpcdRc = rdna4aux::kTimeout;
                const bool edidOk = (er == rdna4aux::kOk && got >= rdna4edidmodes::BlockSize &&
                                     rdna4edidmodes::baseBlockValid(sc->edid));
                if (edidOk) {
                    dpcdRc = rdna4aux::readDpcdCaps(probeHw.auxIo, cand.auxLine, cand.hpd, &sc->dpcd);
                }
                if (edidOk && dpcdRc == rdna4aux::kOk &&
                    sc->dpcd.valid && !rdna4aux::dpcdBranchHasNoSink(sc->dpcd)) {
                    edidLen = static_cast<uint32_t>((got > sizeof(sc->edid)) ? sizeof(sc->edid) : got);
                    if (edidLen < sizeof(sc->edid)) bzero(sc->edid + edidLen, sizeof(sc->edid) - edidLen);
                    rdna4hdmiauto::build_dp_fallback_ladder_into(
                        sc->edid, edidLen, sc->dpcd, cand.maxLinkRateMbps, &sc->ladder);
                    probed = (sc->ladder.count > 0u && sc->ladder.modes[0].ok);
                } else {
                    RDNA4LOG("primary-fb: cold-bringup DP probe miss AUX%u HPD%u (d0=%u edidRc=%u got=%zu dpcdRc=%u valid=%u)",
                             cand.auxLine, cand.hpd, dpWake.sinkD0Written ? 1u : 0u,
                             er, got, dpcdRc, sc->dpcd.valid ? 1u : 0u);
                    if (cand.ddcLine < rdna4ddcpad::kMaxDdcLines) {
                    // Passive DP++ I2C fallback on the same connector pad (up to 8 blocks / 1024 B).
                    const bool padSwitched = rdna4ddcpad::set_ddc_pad_mode(padHw, cand.ddcLine, /*i2cMode=*/true);
                    probeLease.release();
                    size_t i2cGot = 0u;
                    if (padSwitched &&
                        rdna4dcn::ddcEdidReadBlocks(driver, cand.ddcLine, sc->edid,
                                                    rdna4edidmodes::MaxBlocks, &i2cGot) &&
                        i2cGot >= rdna4edidmodes::BlockSize &&
                        rdna4edidmodes::baseBlockValid(sc->edid)) {
                        edidLen = static_cast<uint32_t>((i2cGot > sizeof(sc->edid)) ? sizeof(sc->edid) : i2cGot);
                        if (edidLen < sizeof(sc->edid)) bzero(sc->edid + edidLen, sizeof(sc->edid) - edidLen);
                        rdna4dppp::DpDualModeCaps dm {};
                        (void)rdna4dcn::probeDpDualModeLine(driver, cand.ddcLine, /*isDpFallback=*/true, &dm);
                        uint8_t scdcVer = 0u;
                        sc->scdc.attempted = true;
                        if (rdna4dcn::scdcProbeLine(driver, cand.ddcLine, &scdcVer)) {
                            sc->scdc.readable = true;
                            sc->scdc.sinkVersion = scdcVer;
                        }
                        rdna4hdmiauto::build_hdmi_fallback_ladder_into(
                            sc->edid, edidLen, sc->scdc, false, &sc->ladder,
                            &dm, rdna4dcn::hdmiY420LatchedOn());
                        if (sc->ladder.count > 0u && sc->ladder.modes[0].ok) {
                            cand = rdna4hdmiauto::route_as_passive_dp_plus_hdmi(cand, &dm);
                            probed = true;
                            RDNA4LOG("primary-fb: cold-bringup passive DP++ I2C fallback on DDC%u (%u B, type=%s cap=%ukHz)",
                                     cand.ddcLine, edidLen, rdna4dppp::dual_mode_type_name(dm.type),
                                     dm.maxTmdsClockKhz);
                        }
                    }
                    if (!probed) {
                        (void)rdna4ddcpad::set_ddc_pad_mode(padHw, cand.ddcLine, /*i2cMode=*/false);
                    }
                    }
                }
                probeLease.release();
                rdna4dcn::ddc_aux_set_modeset_active(auxLine, false);
            }
        } else {
            size_t i2cGot = 0u;
            if (rdna4dcn::ddcEdidReadBlocks(driver, cand.ddcLine, sc->edid,
                                            rdna4edidmodes::MaxBlocks, &i2cGot) &&
                i2cGot >= rdna4edidmodes::BlockSize &&
                rdna4edidmodes::baseBlockValid(sc->edid)) {
                edidLen = static_cast<uint32_t>((i2cGot > sizeof(sc->edid)) ? sizeof(sc->edid) : i2cGot);
                if (edidLen < sizeof(sc->edid)) bzero(sc->edid + edidLen, sizeof(sc->edid) - edidLen);
                rdna4dppp::DpDualModeCaps dm {};
                (void)rdna4dcn::probeDpDualModeLine(driver, cand.ddcLine, /*isDpFallback=*/false, &dm);
                if (dm.passiveDpPlus) {
                    cand.isPassiveDpPlus = true;
                    cand.dpDualMode = dm;
                }
                uint8_t scdcVer = 0u;
                sc->scdc.attempted = true;
                if (rdna4dcn::scdcProbeLine(driver, cand.ddcLine, &scdcVer)) {
                    sc->scdc.readable = true;
                    sc->scdc.sinkVersion = scdcVer;
                }
                rdna4hdmiauto::build_hdmi_fallback_ladder_into(
                    sc->edid, edidLen, sc->scdc, false, &sc->ladder,
                    dm.passiveDpPlus ? &dm : nullptr, rdna4dcn::hdmiY420LatchedOn());
                probed = (sc->ladder.count > 0u && sc->ladder.modes[0].ok);
            }
        }
        if (!probed) continue;

        for (uint32_t rung = 0u; rung < sc->ladder.count && !broughtUp; ++rung) {
            const rdna4hdmiauto::HdmiNegotiatedMode &mode = sc->ladder.modes[rung];
            const uint32_t pitchPx = rdna4secplane::aligned_pitch_px(mode.timing.width);
            const uint32_t pitchBytes = pitchPx * 4u;
            const uint64_t rawFrameBytes = static_cast<uint64_t>(pitchBytes) * static_cast<uint64_t>(mode.timing.height);
            if (rawFrameBytes == 0ULL || rawFrameBytes > fConsoleLen || rawFrameBytes > 0xFFFFFFFFULL) {
                continue;
            }
            rdna4hdmiauto::OtgTimingWords otgWords {};
            if (!rdna4hdmiauto::otg_timing_from_mode(mode.timing, &otgWords)) {
                continue;
            }

            amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
            amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
            rdna4dcn::ScopedDisplayTransition transGuard;
            const rdna4aux::ActiveOutput candOut = rdna4hdmiauto::active_output_for_route(
                cand, !cand.isDp && mode.isHdmiMode);
            uint8_t trainedRate = mode.dpLinkRate;
            rdna4hdmi::HdmiModePlan hdmiPlan {};
            rdna4hdmi::HdmiSwitchResult hdmiRes {};
            bool linkOk = false;

            if (cand.isDp) {
                rdna4dcn::ScopedAuxExclusive auxTxn(cand.auxLine);
                if (!auxTxn.held()) continue;
                rdna4dcn::ddc_aux_set_modeset_active(cand.auxLine, true);
                PrimaryLeaseHolder dpLease(getRegistryEntryID());
                PrimaryHwCookie dpCk { driver, &candOut, "primaryfb-cold-dp",
                                       fMaxDispClkKhz, fMaxDppClkKhz, &dpLease };
                const rdna4modeset::Hw dpHw = make_modeset_hw(&dpCk);
                rdna4hdmiauto::SecondaryDpBringupDiag diag {};
                linkOk = rdna4hdmiauto::bringup_secondary_dp_link(
                    dpHw, cand, sc->dpcd, mode, dprefClkHz, &trainedRate, &diag);
                dpLease.release();
                rdna4dcn::ddc_aux_set_modeset_active(cand.auxLine, false);
                mmioUnavailable = diag.fault.lost;
                if (!linkOk) {
                    RDNA4LOG("primary-fb: cold-bringup DP rung %u/%u failed stage=%s OTG%u DIG%u AUX%u",
                             rung + 1u, sc->ladder.count, rdna4hdmiauto::sec_dp_fail_stage_name(diag.stage),
                             cand.otg, cand.dig, cand.auxLine);
                }
            } else {
                hdmiPlan = rdna4dcn::planHdmiRuntimeMode(
                    cand.dig, mode.timing, mode.caps, sc->scdc, 8u, /*hdr10=*/false, 0u, /*allowSdrBpcFallback=*/false);
                if (hdmiPlan.status == rdna4hdmi::HdmiPlanStatus::Ok) {
                    rdna4hdmi::HdmiRoute hRoute {};
                    hRoute.otg     = cand.otg;
                    hRoute.dig     = cand.dig;
                    hRoute.link    = cand.link;
                    hRoute.hpd     = cand.hpd;
                    hRoute.ddcLine = cand.ddcLine;
                    hRoute.pllIdx  = cand.pll;
                    rdna4hdmi::HdmiPriorLink prior {};
                    prior.transport = rdna4hdmi::HdmiTransport::None;
                    prior.bpc = 8u;
                    prior.scdcPresent = mode.caps.scdcPresent && sc->scdc.readable;
                    rdna4hdmi::AviInfoParams avi {};
                    avi.encoding = hdmiPlan.pixelEncoding;
                    avi.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
                    avi.quantRange = (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420)
                                         ? rdna4hdmi::HdmiQuantRange::Limited
                                         : rdna4hdmi::HdmiQuantRange::Full;
                    avi.vic = rdna4edidmodes::matchCtaVic(mode.timing);
                    hdmiRes = rdna4dcn::switchHdmiRefreshRate(
                        driver, hRoute, mode.timing, hdmiPlan, prior, avi, nullptr, /*coldStart=*/true);
                    linkOk = (hdmiRes.status == rdna4hdmi::HdmiSwitchStatus::Ok);
                    mmioUnavailable = hdmiRes.fault.lost;
                }
            }
            if (mmioUnavailable) break;
            if (!linkOk) continue;

            // Program CRB/DET budget preserving any active sibling secondary pipes,
            // then bring up the primary HUBP/DPP/MPC scanout plane.
            bool planeOk = false;
            {
                PrimaryLeaseHolder planeLease(getRegistryEntryID());
                PrimaryHwCookie planeCk { driver, &candOut, "primaryfb-cold-plane",
                                          fMaxDispClkKhz, fMaxDppClkKhz, &planeLease };
                if (planeLease.ensure()) {
                    const rdna4det::Hw detHw = make_det_hw(&planeCk);
                    const rdna4det::CrbPlan crb =
                        rdna4hdmiauto::plan_primary_cold_crb_preserving_siblings(detHw, cand.otg, 4u);
                    // Defer DET_SIZE_CURRENT latch verification on the cold power-gated pipe:
                    // DOMAIN<otg> is still off until bringup_secondary_plane() powers it on.
                    rdna4det::DetDiag detDiag {};
                    const rdna4det::Status detSt = (crb.status == rdna4det::kOk)
                        ? rdna4det::program_multi_pipe_det(detHw, crb, 50000u, &detDiag, (1u << cand.otg))
                        : crb.status;
                    if (detSt != rdna4det::kOk) {
                        RDNA4LOG("primary-fb: cold-bringup CRB/DET FAILED on OTG%u (crb=%u det=%u blk=%u target=%u raw=%#x->%#x)",
                                 cand.otg, static_cast<unsigned>(crb.status), static_cast<unsigned>(detSt),
                                 detDiag.failedBlock, detDiag.targetSegs, detDiag.rawBefore, detDiag.rawAfter);
                    } else {
                        clearConsoleVram(static_cast<uint32_t>(rawFrameBytes));
                        rdna4secplane::PlaneHw phw {};
                        phw.cookie = &planeCk;
                        phw.rdSeg = hw_rd_seg;
                        phw.wrSeg = hw_wr_seg;
                        phw.delayUs = hw_delay_us;

                        rdna4secplane::BringupConfig cfg {};
                        cfg.pipe = cand.otg;
                        cfg.otg = cand.otg;
                        cfg.primaryPipe = rdna4secplane::kNoPrimaryPipe;
                        cfg.coldStartPrimary = true;
                        cfg.width = mode.timing.width;
                        cfg.height = mode.timing.height;
                        cfg.pitchPx = pitchPx;
                        cfg.hTotal = mode.timing.width + mode.timing.hBlank;
                        cfg.vTotal = mode.timing.height + mode.timing.vBlank;
                        cfg.hBlankStart = otgWords.hBlankStartEnd & 0xFFFFu;
                        cfg.hBlankEnd = (otgWords.hBlankStartEnd >> 16) & 0xFFFFu;
                        cfg.vBlankStart = otgWords.vBlankStartEnd & 0xFFFFu;
                        cfg.vBlankEnd = (otgWords.vBlankStartEnd >> 16) & 0xFFFFu;
                        cfg.pixelClockKhz = mode.pixelClockKhz;
                        cfg.refClkKhz = refClkKhz;
                        cfg.plannedDetSegs = crb.detSegs[cand.otg];
                        cfg.buffers.mcA = mcA;
                        cfg.buffers.mcB = 0ULL;
                        cfg.buffers.frameBytes = rawFrameBytes;
                        cfg.buffers.vramMcBase = dev->vramMcBase;
                        cfg.buffers.bar0LimitBytes = driver->bar0Limit;

                        const rdna4secplane::BringupResult pr =
                            rdna4secplane::bringup_secondary_plane(phw, cfg);
                        planeOk = (pr.status == rdna4secplane::Status::Ok);
                        mmioUnavailable = pr.status == rdna4secplane::Status::MmioUnavailable;
                        if (!planeOk) {
                            RDNA4LOG("primary-fb: cold-bringup plane FAILED on OTG%u (%s, optc=%#x hubp=%#x)",
                                     cand.otg, rdna4secplane::status_name(pr.status),
                                     pr.observedOptcGlobal, pr.observedHubpCntl);
                        }
                    }
                }
                if (!planeOk && !mmioUnavailable) {
                    const rdna4modeset::Hw rbHw = make_modeset_hw(&planeCk);
                    (void)rdna4hdmifrl::disable_secondary_head_hw(
                        rbHw, cand, /*primaryOtg=*/0xFFFFFFFFu,
                        !cand.isDp && hdmiPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl,
                        trainedRate ? trainedRate : 0x06u,
                        mode.dpLanes ? mode.dpLanes : 4u);
                }
                planeLease.release();
            }
            if (mmioUnavailable) break;
            if (!planeOk) continue;

            // Commit live primary output, EDID, console geometry, and mode table.
            fActiveOutput = candOut;
            publishReservedOutputLocked(fActiveOutput);
            __atomic_store_n(&fActiveOutputFoundAtomic, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&fVblOtg, cand.otg, __ATOMIC_RELEASE);
            __atomic_store_n(&fHpdPin, cand.hpd, __ATOMIC_RELEASE);
            fIsDp = cand.isDp;
            fAuxInst = cand.auxLine;
            fDdcLine = cand.ddcLine;
            memcpy(fEdid, sc->edid, edidLen);
            fEdidLen = edidLen;
            if (cand.isDp) {
                fDpcdCaps = sc->dpcd;
                fDpDualMode = rdna4dppp::DpDualModeCaps {};
                fTrainedLinkRate = trainedRate;
                fTrainedLanes = mode.dpLanes ? mode.dpLanes : 4u;
            } else {
                fDpcdCaps = rdna4aux::DpcdCaps {};
                fDpDualMode = cand.isPassiveDpPlus ? cand.dpDualMode : rdna4dppp::DpDualModeCaps {};
                fHdmiCaps = mode.caps;
                fScdcProbe = sc->scdc;
                fHdmiPrior.transport = hdmiPlan.transport;
                fHdmiPrior.pixelEncoding = hdmiPlan.pixelEncoding;
                fHdmiPrior.pixelClockKhz = hdmiPlan.pixelClockKhz;
                fHdmiPrior.bpc = hdmiPlan.bpc;
                fHdmiPrior.scdcTmdsConfig = hdmiPlan.scdcTmdsConfig;
                fHdmiPrior.frlRate = hdmiRes.trainedFrlRate;
                fHdmiPrior.scdcPresent = mode.caps.scdcPresent && sc->scdc.readable;
                fHdmiPrior.odmCombined = false;
            }
            syncFrlDigAtomicLocked();
            fLinkBpc = 8u;
            fDscOn = false;
            fDscSlices = 0u;
            fDscBppX16 = 0u;
            fOdmCombined = false;
            __atomic_store_n(&fPartnerPipe, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            fConsoleW = mode.timing.width;
            fConsoleH = mode.timing.height;
            fConsoleRow = pitchBytes;
            (void)driver->updateConsoleGeometry(fConsoleW, fConsoleH, fConsoleRow);
            decodeEdidCapsLocked();
            rebuildModeTableLocked();
            fCurrentMode  = static_cast<IODisplayModeID>(fModes.activeModeId);
            fCurrentDepth = 0;
            // Record the cold-brought-up mode/depth immediately so a follow-up pre-S3
            // mode restore compares against the live brought-up timing, not stale pre-S3 state.
            recordHwCommittedLocked();
            publishActiveModeDimsLocked();
            fDisplayConnected = true;
            __atomic_store_n(&fDisplayConnectedAtomic, 1u, __ATOMIC_RELEASE);

            RDNA4LOG("primary-fb: cold-bringup OK %s OTG%u DIG%u HPD%u %ux%u@%ukHz (row=%u)",
                     cand.isDp ? "DP" : "HDMI", cand.otg, cand.dig, cand.hpd,
                     fConsoleW, fConsoleH, mode.pixelClockKhz, fConsoleRow);
            broughtUp = true;
        }
    }

    IOFree(sc, sizeof(ColdBringupScratch));
    if (!broughtUp) {
        RDNA4LOG("primary-fb: cold-bringup exhausted %u route(s) (hpdMask=%#x secHpdMask=%#x mmioLost=%u)",
                 nRoutes, seenHpdMask, secHpdMask, mmioUnavailable ? 1u : 0u);
        fActiveOutput = rdna4aux::ActiveOutput {};
        __atomic_store_n(&fActiveOutputFoundAtomic, 0u, __ATOMIC_RELEASE);
        syncFrlDigAtomicLocked();
        fDisplayConnected = false;
        __atomic_store_n(&fDisplayConnectedAtomic, 0u, __ATOMIC_RELEASE);
    }
    return broughtUp;
}

namespace {

__attribute__((noinline))
bool probe_live_pipe_geom_and_hydrate_hdmi(GarnetDriver *drv,
                                           uint64_t ownerRegId,
                                           uint32_t probeOtg,
                                           const rdna4aux::ActiveOutput &activeOutput,
                                           uint32_t maxDispClkKhz,
                                           uint32_t maxDppClkKhz,
                                           const rdna4fbprimary::ModeTable &modes,
                                           const rdna4edidmodes::DetailedTiming &timing,
                                           bool wantOdmCombine,
                                           bool geomChanged,
                                           bool scdcReadable,
                                           rdna4hdmi::HdmiPriorLink &hdmiPrior) {
    rdna4fbprimary::LivePipeGeom liveGeom {};
    uint32_t liveHdmiCtrl = 0xFFFFFFFFu;
    uint32_t liveOptcDataFmt = 0xFFFFFFFFu;
    {
        PrimaryLeaseHolder probeLease(ownerRegId);
        if (probeLease.ensure() && probeOtg < DCN41_NUM_PIPES) {
            PrimaryHwCookie probeCookie { drv, &activeOutput, "primaryfb-probe-geom",
                                          maxDispClkKhz, maxDppClkKhz, &probeLease };
            const rdna4modeset::Hw probeHw = make_modeset_hw(&probeCookie);
            const uint32_t ob = probeOtg * rdna4modeset::kSeg2OtgStride;
            const uint32_t odmB = probeOtg * rdna4modeset::kSeg2OdmStride;
            const uint32_t otgCtrl = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + ob);
            if (otgCtrl != 0xFFFFFFFFu && (otgCtrl & rdna4det::kOtgActiveMask) != 0u) {
                const uint32_t rawH = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Otg0HTotal + ob);
                const uint32_t rawHB = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Otg0HBlankSE + ob);
                const uint32_t rawV = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Otg0VTotal + ob);
                const uint32_t rawVB = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Otg0VBlankSE + ob);
                const uint32_t srcSel = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmB);
                const uint32_t optcW = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2OptcWidthCtrl + odmB);
                liveOptcDataFmt = probeHw.rdSeg(probeHw.cookie, 2u, rdna4hdmi420::kSeg2Optc0DataFmt + odmB);
                if (rawH != 0xFFFFFFFFu && rawHB != 0xFFFFFFFFu &&
                    rawV != 0xFFFFFFFFu && rawVB != 0xFFFFFFFFu && srcSel != 0xFFFFFFFFu) {
                    const uint32_t hTot = (rawH & 0x7FFFu) + 1u;
                    const uint32_t hBS  = rawHB & 0x7FFFu;
                    const uint32_t hBE  = (rawHB >> 16) & 0x7FFFu;
                    const uint32_t vTot = (rawV & 0x7FFFu) + 1u;
                    const uint32_t vBS  = rawVB & 0x7FFFu;
                    const uint32_t vBE  = (rawVB >> 16) & 0x7FFFu;
                    if (hBS > hBE && hBS < hTot && vBS > vBE && vBS < vTot) {
                        liveGeom.valid       = true;
                        liveGeom.hActive     = hBS - hBE;
                        liveGeom.vActive     = vBS - vBE;
                        liveGeom.hTotal      = hTot;
                        liveGeom.vTotal      = vTot;
                        liveGeom.odmCombined = ((srcSel & 3u) != 0u);
                        if (optcW != 0xFFFFFFFFu) {
                            liveGeom.optcWidth = optcW & 0x1FFFu;
                        }
                        const uint32_t seg0 = (srcSel >> 16) & 0xFu;
                        const uint32_t pipe = (seg0 < DCN41_NUM_PIPES) ? seg0 : probeOtg;
                        const uint32_t dp = pipe * rdna4modeset::kSeg2DppStride;
                        const uint32_t hb = pipe * rdna4det::kSeg2HubpStride;
                        const uint32_t sclMode = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Dscl0SclMode + dp);
                        const uint32_t recout = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Dscl0RecoutSize + dp);
                        const uint32_t vpDim = probeHw.rdSeg(probeHw.cookie, 2u, rdna4modeset::kSeg2Hubp0PriVpDim + hb);
                        if (sclMode != 0xFFFFFFFFu) liveGeom.dsclSclMode = sclMode;
                        if (recout != 0xFFFFFFFFu) {
                            liveGeom.dsclRecoutW = recout & 0x3FFFu;
                            liveGeom.dsclRecoutH = (recout >> 16) & 0x3FFFu;
                        }
                        if (vpDim != 0xFFFFFFFFu) {
                            liveGeom.hubpVpW = vpDim & 0xFFFFu;
                            liveGeom.hubpVpH = (vpDim >> 16) & 0xFFFFu;
                        }
                    }
                }
            }
            if (!activeOutput.isDp && activeOutput.dig < 4u) {
                liveHdmiCtrl = probeHw.rdSeg(
                    probeHw.cookie, 2u,
                    rdna4hdmi::kSeg2Dig0HdmiControl + activeOutput.dig * rdna4modeset::kSeg2DigStride);
            }
        }
    }
    if (!activeOutput.isDp && liveGeom.valid && hdmiPrior.pixelClockKhz == 0u) {
        if (hdmiPrior.transport == rdna4hdmi::HdmiTransport::None) {
            if (activeOutput.digMode == rdna4dpms::kDigModeDviTmds) {
                hdmiPrior.transport = rdna4hdmi::HdmiTransport::DviTmds;
            } else if (activeOutput.digMode == rdna4dpms::kDigModeHdmiFrl) {
                hdmiPrior.transport = rdna4hdmi::HdmiTransport::HdmiFrl;
            } else {
                hdmiPrior.transport = rdna4hdmi::HdmiTransport::HdmiTmds;
            }
        }
        const uint32_t inferredKhz = rdna4fbprimary::infer_live_otg_pixel_clock_khz(modes, liveGeom);
        rdna4hdmi::hydrate_boot_hdmi_prior(
            hdmiPrior, inferredKhz, liveHdmiCtrl, scdcReadable, liveGeom.odmCombined, liveOptcDataFmt);
    }
    const bool hwGeomMismatch = rdna4fbprimary::live_hw_pipe_geom_mismatch(
        liveGeom, timing.width, timing.height,
        static_cast<uint32_t>(timing.hTotal()), static_cast<uint32_t>(timing.vTotal()),
        wantOdmCombine);
    if (hwGeomMismatch && !geomChanged) {
        RDNA4LOG("primary-fb: live HW geometry mismatch (otg=%ux%u[%ux%u] optcW=%u dsclMode=%u recout=%ux%u vp=%ux%u vs target %ux%u[%ux%u]) — forcing DML2.1 resize",
                 liveGeom.hActive, liveGeom.vActive, liveGeom.hTotal, liveGeom.vTotal,
                 liveGeom.optcWidth, liveGeom.dsclSclMode & 0x7u,
                 liveGeom.dsclRecoutW, liveGeom.dsclRecoutH,
                 liveGeom.hubpVpW, liveGeom.hubpVpH,
                 timing.width, timing.height,
                 static_cast<uint32_t>(timing.hTotal()), static_cast<uint32_t>(timing.vTotal()));
    }
    return hwGeomMismatch;
}

}  // namespace

IOReturn AMDGarnetPrimaryFramebuffer::applyHardwareModeLocked(IODisplayModeID modeId,
                                                              IOIndex depth,
                                                              bool forceRetrain,
                                                              bool deferPostModePolicy,
                                                              bool *outHdrChanged,
                                                              bool hdrStateChanged,
                                                              bool forceDmlResize) {
    if (outHdrChanged) *outHdrChanged = false;
    rdna4edidmodes::DetailedTiming timing {};
    if (!rdna4fbprimary::modeForId(fModes, modeId, &timing)) {
        return kIOReturnBadArgument;
    }

    rdna4fbprimary::PlaneFormatSpec pf {};
    if (!rdna4fbprimary::planeFormatForDepth(depth, &pf)) {
        return kIOReturnBadArgument;
    }

    if (depth == 1 && !allow30BitLocked()) {
        return kIOReturnUnsupported;
    }

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) return kIOReturnNotReady;

    (void)drv->ensureAwakeForDisplay();
    if (rdna4dcn::bind(drv) != 0u) {
        drv->release();
        return kIOReturnNotReady;
    }

    if (!fActiveOutput.found) {
        rdna4aux::ActiveOutput live {};
        (void)detectLiveOutputLocked(drv, &live);
    }
    if (!fActiveOutput.found) {
        drv->release();
        return kIOReturnNotReady;
    }
    const uint8_t lockedAux = static_cast<uint8_t>(fAuxInst);
    rdna4dcn::ScopedAuxExclusive auxTxn(lockedAux);
    if (!auxTxn.held()) {
        drv->release();
        return kIOReturnBusy;
    }
    const bool vrrAuxHeld = fActiveOutput.isDp && fActiveOutput.auxValid &&
                            (static_cast<uint8_t>(fActiveOutput.aux) == lockedAux);

    const bool allow30 = allow30BitLocked();
    const uint8_t effectiveLinkBpcCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);

    rdna4fbprimary::PixelSpec targetPx {};
    const bool haveTargetPx = rdna4fbprimary::pixelSpecForMode(
        fModes, modeId, depth, /*isSystemAperture=*/true, &targetPx, allow30,
        /*physicalConsoleOnly=*/true);
    const uint64_t targetPlaneBytes = haveTargetPx
        ? static_cast<uint64_t>(targetPx.bytesPerRow) * static_cast<uint64_t>(targetPx.activeHeight)
        : 0ull;
    if (!haveTargetPx || targetPx.activeWidth == 0u || targetPx.activeHeight == 0u ||
        (targetPx.bytesPerRow & 3u) != 0u ||
        static_cast<uint64_t>(targetPx.bytesPerRow) < static_cast<uint64_t>(targetPx.activeWidth) * 4ull ||
        targetPlaneBytes == 0ull || targetPlaneBytes > fConsoleLen ||
        static_cast<uint64_t>(targetPx.bytesPerPlane) != targetPlaneBytes) {
        drv->release();
        return kIOReturnUnsupported;
    }
    const uint32_t targetPitchPixels = targetPx.bytesPerRow / 4u;
    const bool allowOdm = rdna4dcn::odmCombineAllowed(/*modeRequired=*/true);
    const bool allowUhbr = uhbr_boot_arg_allowed();
    const bool allowDpDsc = dp_dsc_boot_arg_allowed();
    rdna4modeset::DegradedLinkCap *degradedCap =
        (lockedAux < 4u) ? &sDegradedLinkCaps[lockedAux] : nullptr;
    rdna4modeset::ModePlan prePlan {};
    rdna4hdmi::HdmiModePlan hdmiPlan {};
    uint8_t hdmiWantBpc = 8u;
    bool hdmiWantHdr = false;

    if (fActiveOutput.isDp) {
        if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
            queryClockCapsLocked(drv);
        }
        if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
            RDNA4LOG("primary-fb: DP modeset refused: SMU DAL clock caps unavailable");
            drv->release();
            return kIOReturnNotReady;
        }
        const uint8_t sinkMaxBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
        prePlan = rdna4modeset::planMode(
            timing, fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz,
            /*allowRetrain=*/true, /*allowDsc=*/allowDpDsc, sinkMaxBpc, effectiveLinkBpcCap,
            allowOdm, allowUhbr, degradedCap);
        if (prePlan.tier == rdna4modeset::LinkTier::Unsupported) {
            RDNA4LOG("primary-fb: DP modeset refused before teardown: unsupported %ux%u@%u.%03uHz pclk=%lluHz",
                     timing.width, timing.height,
                     timing.refreshMilliHz() / 1000u, timing.refreshMilliHz() % 1000u,
                     static_cast<unsigned long long>(timing.pixelClockHz));
            drv->release();
            return kIOReturnUnsupported;
        }
    } else {
        if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
            queryClockCapsLocked(drv);
        }
        if (!fHdmiCaps.valid) {
            (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
            if (fDpDualMode.passiveDpPlus) {
                rdna4dppp::apply_dp_dual_mode_to_hdmi_caps(&fHdmiCaps, fDpDualMode);
            }
        }
        hdmiWantBpc =
            ((depth == 1 || fHdrRequested) && fSinkMaxBpc >= 10u && effectiveLinkBpcCap >= 10u) ? 10u : 8u;
        hdmiWantHdr = rdna4fbprimary::hdr10_preconditions_met(
            fHdr10Gate, fCtaCaps, hdmiWantBpc, static_cast<int32_t>(depth), fHdrRequested);
        const bool allowHdmiDualDsc = allowOdm && !rdna4dcn::autoSecondaryIsActive();
        uint32_t singlePipeMaxClkKhz = 0u;
        if (fMaxDispClkKhz > 0u) {
            singlePipeMaxClkKhz = static_cast<uint32_t>(
                (static_cast<uint64_t>(fMaxDispClkKhz) * 100ULL) / 105ULL);
        }
        if (fMaxDppClkKhz > 0u) {
            const uint32_t dppCap = static_cast<uint32_t>(
                (static_cast<uint64_t>(fMaxDppClkKhz) * 100ULL) / 103ULL);
            if (singlePipeMaxClkKhz == 0u || dppCap < singlePipeMaxClkKhz) {
                singlePipeMaxClkKhz = dppCap;
            }
        }
        hdmiPlan = rdna4dcn::planHdmiRuntimeMode(
            fActiveOutput.dig, timing, fHdmiCaps, fScdcProbe, hdmiWantBpc, hdmiWantHdr, /*dscBppX16=*/0u,
            /*allowSdrBpcFallback=*/!hdmiWantHdr, allowHdmiDualDsc, singlePipeMaxClkKhz);
        if (hdmiPlan.status != rdna4hdmi::HdmiPlanStatus::Ok ||
            !rdna4fbprimary::depth_supported_on_link(static_cast<int32_t>(depth), hdmiPlan.bpc)) {
            RDNA4LOG("primary-fb: HDMI plan rejected %ux%u@%u.%03uHz depth=%d wantBpc=%u planBpc=%u hdr=%u (planStatus=%u)",
                     timing.width, timing.height, timing.refreshMilliHz() / 1000u, timing.refreshMilliHz() % 1000u,
                     static_cast<int>(depth), static_cast<unsigned>(hdmiWantBpc),
                     static_cast<unsigned>(hdmiPlan.bpc), hdmiWantHdr ? 1u : 0u,
                     static_cast<uint32_t>(hdmiPlan.status));
            drv->release();
            return kIOReturnUnsupported;
        }
        if (hdmiPlan.bpc < hdmiWantBpc) {
            RDNA4LOG("primary-fb: HDMI SDR %ux%u@%u.%03uHz fell back %u->%u bpc TMDS",
                     timing.width, timing.height, timing.refreshMilliHz() / 1000u, timing.refreshMilliHz() % 1000u,
                     static_cast<unsigned>(hdmiWantBpc), static_cast<unsigned>(hdmiPlan.bpc));
        }
    }

    rdna4edidmodes::DetailedTiming curTiming {};
    const uint64_t curPixClkHz =
        rdna4fbprimary::modeForId(fModes, fHwCommittedMode, &curTiming) ? curTiming.pixelClockHz : 0ull;
    const bool geomChanged = (targetPx.activeWidth != fConsoleW ||
                              targetPx.activeHeight != fConsoleH ||
                              targetPx.bytesPerRow != fConsoleRow);
    const bool wantOdmCombine = fActiveOutput.isDp ? prePlan.useOdmCombine : hdmiPlan.dscDualEngine;

    // Probe live hardware OTG/OPTC/DSCL/HUBP geometry under a short local lease (released
    // before DML solve and SMU/DF/GFXOFF guards) to catch UEFI GOP scaled scanout mismatches
    // (e.g., PE_Video 1920x1080 on an OTG0 3840x2160 + 2x DSCL pipeline) and hydrate boot
    // fHdmiPrior so HDMI rollback always knows the real live UEFI TMDS clock and SCDC state.
    const bool hwGeomMismatch = probe_live_pipe_geom_and_hydrate_hdmi(
        drv, getRegistryEntryID(), activeOtg(), fActiveOutput,
        fMaxDispClkKhz, fMaxDppClkKhz, fModes, timing, wantOdmCombine, geomChanged,
        fHdmiCaps.scdcPresent && fScdcProbe.readable, fHdmiPrior);
    syncFrlDigAtomicLocked();
    const bool needResizePath = rdna4fbprimary::need_modeset_dml_resize(
        geomChanged, fActiveOutput.isDp, wantOdmCombine, fOdmCombined,
        timing.pixelClockHz, curPixClkHz, forceDmlResize || hwGeomMismatch);

    // Pre-solve DML2.1 resize/ODM geometry before acquiring the modeset display lease.
    struct ModesetDmlScratch {
        rdna4atom::Board           board;
        rdna4dal::ClockSnapshot    clocks;
        rdna4dml::Input            input;
        rdna4dml::Result           result;
        rdna4modeset::ModeGeometry fbGeom;
    };
    ModesetDmlScratch *dml = nullptr;
    bool dmlSolved = false;
    rdna4modeset::ModeGeometry geom {};
    if (needResizePath) {
        dml = static_cast<ModesetDmlScratch *>(IOMalloc(sizeof(ModesetDmlScratch)));
        if (dml) {
            bzero(dml, sizeof(*dml));
            const amdgpu::AsicInfo *asic = amdgpu::asic_current();
            if (asic && asic->id != amdgpu::AsicId::Unknown &&
                drv->validatedAtomBoard(&dml->board) &&
                rdna4dcn::dcn_dal_refresh_clock_snapshot(drv, &dml->clocks) &&
                rdna4dml::prepareSoc(asic->id, dml->board, dml->clocks,
                                     rdna4dml::PowerSource::AC, dml->input.soc)) {
                // rdna4disp_on_primary_modeset(true) restores HUBP to 4-BPP SW_LINEAR non-DCC
                // console VRAM before applyMode() / switchHdmiRefreshRate() programs DML 2.1 regs.
                const rdna4fbprimary::ModesetSurfaceHint surfHint =
                    rdna4fbprimary::resolve_modeset_dml_surface(
                        rdna4dcn::dispQueryPipeBppDml(0u),
                        rdna4dcn::dispQueryPipeSwizzleDml(0u),
                        rdna4dcn::dispQueryPipeDccDml(0u),
                        /*restoreToLinearConsole=*/true);
                dml->input.count = 1u;
                dml->input.enableFams2 = false;
                dml->input.enableSubVp = false;
                auto &st = dml->input.streams[0];
                st.hActive = timing.width;
                st.hTotal  = timing.hTotal();
                st.hFront  = timing.hSyncOffset;
                st.hSync   = timing.hSyncWidth;
                st.vActive = timing.height;
                st.vTotal  = timing.vTotal();
                st.vFront  = timing.vSyncOffset;
                st.vSync   = timing.vSyncWidth;
                st.pixelKHz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
                st.srcBytesPerPixel = surfHint.srcBytesPerPixel;
                st.swizzleMode      = surfHint.swizzleMode;
                st.dccEnable        = surfHint.dccEnable;
                st.pitchPixels = rdna4fbprimary::dmlAlignedPitchPixels(
                    targetPitchPixels, timing.width, surfHint.swizzleMode);
                if (fActiveOutput.isDp) {
                    st.link = dp_rate_to_dml_link(prePlan.targetLinkRate);
                    st.bpc = prePlan.bpc ? prePlan.bpc : 8u;
                    st.lanes = rdna4fbprimary::dmlStreamLanes(true, prePlan.targetLanes);
                    st.dscSlices = prePlan.useDsc ? static_cast<uint8_t>(prePlan.dscSlicesH) : 0u;
                    st.dscBppX16 = prePlan.useDsc ? static_cast<uint16_t>(prePlan.dscBppX16) : 0u;
                } else {
                    st.link = (hdmiPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl)
                                  ? rdna4dml::Link::HdmiFrl
                                  : rdna4dml::Link::HdmiTmds;
                    st.bpc = hdmiPlan.bpc ? hdmiPlan.bpc : 8u;
                    st.lanes = rdna4fbprimary::dmlStreamLanes(false, 0u);
                    st.dscSlices = hdmiPlan.useDsc ? hdmiPlan.dscSlicesH : 0u;
                    st.dscBppX16 = hdmiPlan.useDsc ? hdmiPlan.dscBppX16 : 0u;
                    st.outputYCbCr420 = (hdmiPlan.transport == rdna4hdmi::HdmiTransport::HdmiTmds) &&
                                        (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
                }
                st.cursorWidth = 64u;
                dmlSolved = rdna4dml::solve(dml->input, dml->result) &&
                            dml->result.streams[0].mainHubpRegs[0].valid;
                if (!dmlSolved && (surfHint.swizzleMode != 0u || surfHint.srcBytesPerPixel != 4u)) {
                    // Fail closed to SW_LINEAR 4-BPP if the live tiled/DCC solve fails.
                    st.srcBytesPerPixel = 4u;
                    st.swizzleMode      = 0u;
                    st.dccEnable        = false;
                    st.pitchPixels      = rdna4fbprimary::dmlAlignedPitchPixels(targetPitchPixels, timing.width);
                    dml->result         = {};
                    dmlSolved = rdna4dml::solve(dml->input, dml->result) &&
                                dml->result.streams[0].mainHubpRegs[0].valid;
                }
            }
        }
        if (!fActiveOutput.isDp && !dmlSolved) {
            if (dml) IOFree(dml, sizeof(ModesetDmlScratch));
            RDNA4LOG("primary-fb: HDMI resize %ux%u@%u.%03uHz refused: DML2.1 solve failed (fail-closed)",
                     timing.width, timing.height, timing.refreshMilliHz() / 1000u,
                     timing.refreshMilliHz() % 1000u);
            drv->release();
            return kIOReturnUnsupported;
        }
        const bool allowResizeOdm = fActiveOutput.isDp
                                        ? allowOdm
                                        : (allowOdm && (hdmiPlan.dscDualEngine || !rdna4dcn::autoSecondaryIsActive()));
        geom.pitchPixels = targetPitchPixels;
        geom.enableResize = true;
        geom.allowOdmCombine = allowResizeOdm;
        geom.dchubRefClkKhz = (dmlSolved && dml->input.soc.references.dchubRefKHz > 0u)
                                  ? dml->input.soc.references.dchubRefKHz
                                  : 50000u;
        geom.applyOdmHook = allowResizeOdm ? odm_apply_modeset_hook : nullptr;
        geom.applyOdmCookie = allowResizeOdm ? drv : nullptr;
        if (dmlSolved) {
            auto &sr = dml->result.streams[0];
            if (!dml->result.uclkPstateSupported) {
                sr.globalSync.pstateKeepoutStartLines = 0u;
            }
            geom.compbufSegs = dml->result.compbufSegments;
            geom.detSegsPrimary = sr.detSegments[0];
            geom.detSegsPartner = (allowResizeOdm && sr.odmCount >= 2u) ? sr.detSegments[1] : 0u;
            geom.hubpRegsPrimary = &sr.mainHubpRegs[0];
            geom.hubpRegsPartner = (allowResizeOdm && sr.odmCount >= 2u && sr.mainHubpRegs[1].valid)
                                       ? &sr.mainHubpRegs[1]
                                       : nullptr;
            geom.ttuPrimary = &sr.lumaTtu[0];
            geom.ttuPartner = (allowResizeOdm && sr.odmCount >= 2u) ? &sr.lumaTtu[1] : nullptr;
            geom.globalSync = &sr.globalSync;
        }
    }

    // Disarm FAMS2, cancel any deferred HDR exit timer, and confirm UCLK pinned before touching OTG timing or link state.
    fHdrExitDefer.cancel();
    ++fUclkWatchGeneration;
    if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed) {
        const bool pinned = (fUclkFloor != UclkFloor::MayBeLowered) || pinUclkForModesetLocked(drv);
        disarmFams2Locked(drv, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/!pinned);
    } else if (!pinUclkForModesetLocked(drv)) {
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));
        RDNA4LOG("primary-fb: modeset refused: UCLK floor not confirmed");
        drv->release();
        return kIOReturnError;
    }

    // Hold DF C-state disallow and GFXOFF wake guards strictly outside modeLease
    // so SMU/DF/GC power transitions cannot race OTG VUPDATE or nest SmuSeq inside a display lease.
    auto *devCtx = drv->deviceContext();
    if (!devCtx) {
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));
        drv->release();
        return kIOReturnNotReady;
    }
    // Keep drv retained until after dfCstateGuard and gfxOffGuard destruct.
    struct DrvHold {
        GarnetDriver *d;
        ~DrvHold() { if (d) d->release(); }
    } drvHold { drv };
    amdgpu::ScopedDfCstateGuard dfCstateGuard(devCtx);
    amdgpu::ScopedGfxOffGuard gfxOffGuard(*devCtx);

    // Hold display transition guard across the entire modeset while yielding the exclusive
    // display lease across >=1 ms link-training/poll sleeps (matching sec_dp_delay_us) so
    // IH VBL/HPD ACKs and secondary fast-txns are never stalled, yet DisplayPipe
    // cannot race stale-format writes across format/geometry changes.
    rdna4dcn::ScopedDisplayTransition transGuard;
    PrimaryLeaseHolder modeLease(getRegistryEntryID());
    if (!modeLease.ensure()) {
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));
        return kIOReturnBusy;
    }

    const bool needConsoleClear = (depth != fHwCommittedDepth) ||
                                  (targetPx.activeWidth != fConsoleW ||
                                   targetPx.activeHeight != fConsoleH ||
                                   targetPx.bytesPerRow != fConsoleRow);
    const uint64_t curPlaneBytes = static_cast<uint64_t>(fConsoleRow) * static_cast<uint64_t>(fConsoleH);
    const uint64_t clearBytes64 = (targetPlaneBytes > curPlaneBytes) ? targetPlaneBytes : curPlaneBytes;
    const uint32_t clearBytes = (clearBytes64 > 0xFFFFFFFFull)
                                    ? 0xFFFFFFFFu
                                    : static_cast<uint32_t>(clearBytes64);
    if (rdna4fbprimary::should_clear_console_vram(needConsoleClear || geomChanged,
                                                  isConsoleCleanLocked(),
                                                  rdna4disp_is_armed())) {
        // Clear console VRAM before rdna4disp_on_primary_modeset(true) switches live HUBP0
        // back to fConsoleVram; under HDR10 PQ MPCC_OGAM is unblanked so dirty bytes flash white.
        clearConsoleVram(clearBytes);
    }

    rdna4disp_on_primary_modeset(true);
    teardownAudioAndVrrLocked(drv, "modeset", vrrAuxHeld);

    const uint32_t otg = activeOtg();
    const uint32_t modesetPriorPartner = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
    rdna4dcn::vblInvalidateOtg(otg);
    const uint32_t refreshMilliHz = timing.refreshMilliHz();
    IOReturn rc = kIOReturnUnsupported;

    if (fActiveOutput.isDp) {
        // Bracket DP AUX so in-flight DDC/CI yields cleanly during link training & modeset.
        rdna4dcn::ddc_aux_set_modeset_active(lockedAux, true);

        PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-modeset",
                                 fMaxDispClkKhz, fMaxDppClkKhz, &modeLease };
        const rdna4modeset::Hw hw = make_modeset_hw(&cookie);

        rdna4aux::DpcdCaps dpcd = fDpcdCaps;
        if (fActiveOutput.auxValid) {
            rdna4aux::DpcdCaps fresh {};
            if (rdna4aux::readDpcdCaps(hw.auxIo, fActiveOutput.aux, fActiveOutput.hpd, &fresh) == rdna4aux::kOk &&
                fresh.valid) {
                dpcd = fresh;
                fDpcdCaps = fresh;
            }
        }

        const uint8_t dpPlanBpc = prePlan.bpc ? prePlan.bpc : 8u;
        const bool dpWantHdr = rdna4fbprimary::hdr10_preconditions_met(
            fHdr10Gate, fCtaCaps, dpPlanBpc, static_cast<int32_t>(depth), fHdrRequested);
        const bool dpHdrStateChanged = hdrStateChanged || (dpWantHdr != fHdrActive);
        const int32_t planeDepth = static_cast<int32_t>(depth);
        const rdna4modeset::ApplyResult ar = rdna4modeset::applyMode(
            hw, fActiveOutput, dpcd, timing, fMaxDispClkKhz, fMaxDppClkKhz,
            /*allowRetrain=*/true, /*allowDsc=*/allowDpDsc, forceRetrain,
            fSinkMaxBpc, effectiveLinkBpcCap, planeDepth, needResizePath ? &geom : nullptr,
            allowUhbr, degradedCap, dpWantHdr ? &fHdrMeta : nullptr, dpHdrStateChanged);

        if (ar.status == rdna4modeset::kOk && fActiveOutput.auxValid) {
            rdna4aux::DpcdCaps postCaps {};
            if (rdna4aux::readDpcdCaps(hw.auxIo, fActiveOutput.aux, fActiveOutput.hpd, &postCaps) == rdna4aux::kOk &&
                postCaps.valid) {
                fDpcdCaps = postCaps;
            }
        }

        rdna4dcn::ddc_aux_set_modeset_active(lockedAux, false);
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));

        if (ar.uhbrTrain.phyStep != 0u) {
            RDNA4LOG("primary-fb: DP 128b/132b training otg=%u status=%u step=%u eqLoops=%u ffe=%u sink=%02x %02x %02x %02x -> uhbr=%u",
                     otg, static_cast<unsigned>(ar.uhbrTrain.status), static_cast<unsigned>(ar.uhbrTrain.phyStep),
                     ar.uhbrTrain.eqLoops, static_cast<unsigned>(ar.uhbrTrain.finalFfePreset),
                     ar.uhbrTrain.sinkStatus[0], ar.uhbrTrain.sinkStatus[1],
                     ar.uhbrTrain.sinkStatus[2], ar.uhbrTrain.sinkStatus[3],
                     ar.uhbrActive ? 1u : 0u);
        }
        if (ar.status == rdna4modeset::kOk) {
            fLinkBpc         = ar.bpcUsed ? ar.bpcUsed : 8u;
            fTrainedLinkRate = ar.trainedLinkRate ? ar.trainedLinkRate : fDpcdCaps.curLinkBwSet;
            fTrainedLanes    = ar.trainedLanes ? ar.trainedLanes : fDpcdCaps.curLaneCountSet;
            fDscOn           = ((fDpcdCaps.curDscEnable & 1u) != 0u) ||
                               (ar.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12) ||
                               (ar.tierUsed == rdna4modeset::LinkTier::Uhbr_Dsc12) ||
                               (ar.dscBppX16 != 0u);
            fDscBppX16       = fDscOn ? ar.dscBppX16 : 0u;
            fDscSlices       = fDscOn ? static_cast<uint8_t>(
                                            rdna4modeset::chooseDscSlicesH(timing.width, fDpcdCaps))
                                      : 0u;
            const uint32_t priorPartner = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
            const uint32_t nextPartner = (ar.odmCombined && ar.partnerPipe < DCN41_NUM_PIPES && ar.partnerPipe != otg)
                                             ? ar.partnerPipe
                                             : 0xFFFFFFFFu;
            fOdmCombined = (nextPartner < DCN41_NUM_PIPES);
            __atomic_store_n(&fPartnerPipe, nextPartner, __ATOMIC_RELEASE);
            if (priorPartner < DCN41_NUM_PIPES && priorPartner != nextPartner && modeLease.ensure()) {
                (void)garnet::dcn::sharedDisplayGammaController().releaseOdmPartner(priorPartner);
            }
            if (ar.hdr10Applied) {
                fHdrExitDefer.cancel();
                if (!fHdrActive && outHdrChanged) *outHdrChanged = true;
                fHdrActive = true;
                fHdrPayloadDirty = false;
                rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked, true,
                                                   fHdrMetaValid ? fHdrMeta.maxLuminance : 0u,
                                                   fCtaCaps.maxLum);
                __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
                if (modeLease.ensure()) {
                    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
                    const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
                    (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
                        gammaPipes, gammaPipeCount,
                        rdna4dcn::hdrRefWhiteEffectiveNits(0u),
                        rdna4dcn::hdrRefWhitePeakNits(0u),
                        /*applyHwNow=*/false);
                    (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
                        gammaPipes, gammaPipeCount, true);
                }
            } else if (dpWantHdr && fLinkBpc >= 10u) {
                fHdrPayloadDirty = true;
            }
            fActiveOutput.isHpo  = ar.uhbrActive;
            fActiveOutput.outMux = ar.uhbrActive ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio;
            if (ar.uhbrActive) {
                fActiveOutput.hpoStreamEnc = fActiveOutput.otg & 3u;
                fActiveOutput.hpoLinkEnc   = ((fActiveOutput.link < 4u) ? fActiveOutput.link : fActiveOutput.dig) & 3u;
            }
            if (dmlSolved && needResizePath && geom.detSegsPrimary > 0u) {
                fDet0Expanded = (geom.detSegsPrimary >= rdna4det::kTargetDet0Segs);
            }
            rc = kIOReturnSuccess;
            RDNA4LOG("primary-fb: DP modeset OK otg=%u %ux%u@%u.%03uHz measured=%umHz bpc=%u rate=%#x lanes=%u dsc=%u odm=%u uhbr=%u hdr=%u(vsc=%u) fb=%u dml=%u",
                     otg, timing.width, timing.height,
                     refreshMilliHz / 1000u, refreshMilliHz % 1000u, ar.measuredMilliHz,
                     static_cast<unsigned>(fLinkBpc), static_cast<unsigned>(fTrainedLinkRate),
                     static_cast<unsigned>(fTrainedLanes), fDscOn ? 1u : 0u,
                     ar.odmCombined ? 1u : 0u, ar.uhbrActive ? 1u : 0u,
                     ar.hdr10Applied ? 1u : 0u, ar.hdr10UsedVsc ? 1u : 0u,
                     ar.fallbackSteps, dmlSolved ? 1u : 0u);
        } else {
            RDNA4LOG("primary-fb: DP modeset FAILED otg=%u %ux%u status=%u rolledBack=%u stage=%s crb=%u dml=%u det=%u/%u compbuf=%u optc=%#x",
                     otg, timing.width, timing.height, ar.status, ar.rolledBack ? 1u : 0u,
                     ar.failedStage ? ar.failedStage : "none", static_cast<unsigned>(ar.crbStatus),
                     dmlSolved ? 1u : 0u, geom.detSegsPrimary, geom.detSegsPartner, geom.compbufSegs,
                     ar.diagOptcG);
            rc = (ar.status == rdna4modeset::kUnsupported) ? kIOReturnUnsupported : kIOReturnIOError;
        }
    } else {
        // HDMI 2.0 TMDS / opt-in HDMI 2.1 FRL modeset path via dcn_hdmi_modeset.cpp.
        // Keep dml alive across switchHdmiRefreshRate because geom points into dml->result.
        if (needResizePath) {
            hdmiPlan.geom = &geom;
        }

        rdna4hdmi::HdmiRoute route {};
        route.otg     = fActiveOutput.otg;
        route.dig     = fActiveOutput.dig;
        route.link    = (fActiveOutput.link < 4u) ? fActiveOutput.link : fActiveOutput.dig;
        route.hpd     = __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE);
        route.ddcLine = fDdcLine;
        route.pllIdx  = static_cast<uint8_t>(route.link & 3u);

        rdna4hdmi::AviInfoParams avi {};
        const bool isY420Plan = (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
        avi.encoding    = hdmiPlan.pixelEncoding;
        avi.colorimetry = hdmiWantHdr ? rdna4hdmi::HdmiColorimetry::Bt2020Rgb
                                      : (isY420Plan ? rdna4hdmi::HdmiColorimetry::Bt709
                                                    : rdna4hdmi::HdmiColorimetry::DefaultSrgb);
        avi.quantRange  = isY420Plan ? rdna4hdmi::HdmiQuantRange::Limited
                                     : rdna4hdmi::HdmiQuantRange::Full;
        avi.vic         = rdna4edidmodes::matchCtaVic(timing);

        // Yield modeLease before switchHdmiRefreshRate so HdmiLeaseHolder can yield across >=1 ms waits.
        modeLease.release();
        const rdna4modeset::HdrMeta *hdrPtr = hdmiWantHdr ? &fHdrMeta : nullptr;
        rdna4hdmi::HdmiSwitchResult hr = rdna4dcn::switchHdmiRefreshRate(
            drv, route, timing, hdmiPlan, fHdmiPrior, avi, hdrPtr);

        // Graceful primary HDMI fallback when FRL training, non-resize TMDS underflow,
        // or >8-bpc SDR TMDS fails:
        //   - FRL failure: Pass 0 tries compressed FRL+DSC (unless pre-PHY SCDC I2C failed);
        //     Pass 1 tries 8-bpc TMDS (SDR) or 10-bpc YCbCr 4:2:0 TMDS (HDR10).
        //   - Non-resize TMDS OPTC underflow: retries the same plan with full DML2.1
        //     HUBP/DSCL/OPTC/GlobalSync reprogramming first, then (for >8-bpc SDR) 8-bpc TMDS.
        //   - >8-bpc SDR TMDS failure: tries 8-bpc TMDS (accepted for depth=1 via FMT spatial dithering).
        if (hr.status != rdna4hdmi::HdmiSwitchStatus::Ok) {
            const bool failedFrl = (hdmiPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
            const bool failedHighBpcSdrTmds =
                (hdmiPlan.transport == rdna4hdmi::HdmiTransport::HdmiTmds &&
                 hdmiPlan.bpc > 8u && !hdmiWantHdr);
            const bool retryTmdsUnderflowWithDml =
                (!failedFrl && hr.status == rdna4hdmi::HdmiSwitchStatus::Underflow &&
                 !needResizePath && !forceDmlResize);
            if (failedFrl || failedHighBpcSdrTmds || retryTmdsUnderflowWithDml) {
                const bool sameTiming =
                    !hwGeomMismatch && (curPixClkHz != 0ull) &&
                    rdna4fbprimary::same_physical_timing(curTiming, timing);
                const bool allowFrlNow = rdna4dcn::hdmiFrlAllowedFor(fActiveOutput.dig);
                const bool allowHdmiDualDsc = allowOdm && !rdna4dcn::autoSecondaryIsActive();
                uint32_t singlePipeMaxClkKhz = 0u;
                if (fMaxDispClkKhz > 0u) {
                    singlePipeMaxClkKhz = static_cast<uint32_t>(
                        (static_cast<uint64_t>(fMaxDispClkKhz) * 100ULL) / 105ULL);
                }
                if (fMaxDppClkKhz > 0u) {
                    const uint32_t dppCap = static_cast<uint32_t>(
                        (static_cast<uint64_t>(fMaxDppClkKhz) * 100ULL) / 103ULL);
                    if (singlePipeMaxClkKhz == 0u || dppCap < singlePipeMaxClkKhz) {
                        singlePipeMaxClkKhz = dppCap;
                    }
                }
                const uint32_t maxPasses = failedFrl
                                               ? 2u
                                               : ((retryTmdsUnderflowWithDml && failedHighBpcSdrTmds) ? 2u : 1u);
                const bool tryDscPass = failedFrl && !hdmiPlan.useDsc &&
                                        (hr.frlTrainStatus != rdna4hdmi::FrlTrainStatus::ScdcIoError);
                for (uint32_t fbPass = 0u;
                     fbPass < maxPasses && hr.status != rdna4hdmi::HdmiSwitchStatus::Ok;
                     ++fbPass) {
                    if (failedFrl && fbPass == 0u && !tryDscPass) continue;
                    const bool wantDsc = (failedFrl && fbPass == 0u);
                    const bool isDmlRetryPass = retryTmdsUnderflowWithDml && fbPass == 0u;
                    rdna4hdmi::HdmiModePlan fbPlan = isDmlRetryPass
                        ? hdmiPlan
                        : (failedFrl
                               ? rdna4hdmi::plan_hdmi_frl_fallback_mode(
                                     timing, fHdmiCaps, fScdcProbe, hdmiPlan, hdmiWantHdr, allowFrlNow,
                                     wantDsc, allowHdmiDualDsc, singlePipeMaxClkKhz,
                                     rdna4dcn::hdmiAllmEnabled(), rdna4dcn::hdmiY420LatchedOn())
                               : rdna4hdmi::plan_hdmi_tmds_sdr_fallback_mode(
                                     timing, fHdmiCaps, fScdcProbe, hdmiPlan, hdmiWantHdr,
                                     rdna4dcn::hdmiAllmEnabled(), rdna4dcn::hdmiY420LatchedOn()));
                    fbPlan.geom = nullptr;
                    if (fbPlan.status != rdna4hdmi::HdmiPlanStatus::Ok ||
                        !rdna4fbprimary::depth_supported_on_link(static_cast<int32_t>(depth), fbPlan.bpc)) {
                        continue;
                    }
                    if (wantDsc && !fbPlan.useDsc) continue;

                    const bool fbFrl = (fbPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
                    const bool fbY420 = !fbFrl &&
                                        (fbPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
                    const bool fbHdr = hdmiWantHdr && fbPlan.bpc >= 10u;

                    if (!isDmlRetryPass &&
                        rdna4hdmi::should_skip_redundant_tmds_fallback(
                            hr.rolledBack, sameTiming, fHdrActive, fHdmiPrior, fbPlan)) {
                        RDNA4LOG("primary-fb: HDMI %s failed (status=%u frlTrain=%u); reusing rolled-back %ubpc TMDS link",
                                 failedFrl ? rdna4hdmi::frl_rate_name(hdmiPlan.frlRate) : "TMDS",
                                 static_cast<unsigned>(hr.status),
                                 static_cast<unsigned>(hr.frlTrainStatus),
                                 static_cast<unsigned>(fbPlan.bpc));
                        hr.status = rdna4hdmi::HdmiSwitchStatus::Ok;
                        hr.activeTransport = fbPlan.transport;
                        hr.trainedFrlRate = rdna4hdmi::FrlRate::None;
                        hr.resized = false;
                        hr.odmCombined = fOdmCombined;
                        hr.partnerPipe = fOdmCombined
                                             ? __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE)
                                             : rdna4modeset::kNoPartnerPipe;
                        hdmiPlan = fbPlan;
                        hdmiPlan.geom = nullptr;
                        hdmiWantHdr = fbHdr;
                        break;
                    }

                    const bool fbNeedResize = rdna4fbprimary::need_modeset_dml_resize(
                        geomChanged, /*isDp=*/false, fbPlan.dscDualEngine, fOdmCombined,
                        timing.pixelClockHz, curPixClkHz,
                        forceDmlResize || hwGeomMismatch || retryTmdsUnderflowWithDml);
                    bool fbDmlSolved = false;
                    if (fbNeedResize) {
                        if (!dml) {
                            dml = static_cast<ModesetDmlScratch *>(IOMalloc(sizeof(ModesetDmlScratch)));
                            if (dml) bzero(dml, sizeof(*dml));
                        }
                        if (dml) {
                            dml->fbGeom = rdna4modeset::ModeGeometry {};
                            const amdgpu::AsicInfo *asic = amdgpu::asic_current();
                            const bool socReady =
                                (dml->input.soc.references.dchubRefKHz > 0u) ||
                                (asic && asic->id != amdgpu::AsicId::Unknown &&
                                 drv->validatedAtomBoard(&dml->board) &&
                                 rdna4dcn::dcn_dal_refresh_clock_snapshot(drv, &dml->clocks) &&
                                 rdna4dml::prepareSoc(asic->id, dml->board, dml->clocks,
                                                      rdna4dml::PowerSource::AC, dml->input.soc));
                            if (socReady) {
                                const rdna4fbprimary::ModesetSurfaceHint surfHint =
                                    rdna4fbprimary::resolve_modeset_dml_surface(
                                        rdna4dcn::dispQueryPipeBppDml(0u),
                                        rdna4dcn::dispQueryPipeSwizzleDml(0u),
                                        rdna4dcn::dispQueryPipeDccDml(0u),
                                        /*restoreToLinearConsole=*/true);
                                dml->input.count = 1u;
                                dml->input.enableFams2 = false;
                                dml->input.enableSubVp = false;
                                auto &st = dml->input.streams[0];
                                st.hActive = timing.width;
                                st.hTotal  = timing.hTotal();
                                st.hFront  = timing.hSyncOffset;
                                st.hSync   = timing.hSyncWidth;
                                st.vActive = timing.height;
                                st.vTotal  = timing.vTotal();
                                st.vFront  = timing.vSyncOffset;
                                st.vSync   = timing.vSyncWidth;
                                st.pixelKHz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
                                st.srcBytesPerPixel = surfHint.srcBytesPerPixel;
                                st.swizzleMode      = surfHint.swizzleMode;
                                st.dccEnable        = surfHint.dccEnable;
                                st.pitchPixels = rdna4fbprimary::dmlAlignedPitchPixels(
                                    targetPitchPixels, timing.width, surfHint.swizzleMode);
                                st.link = fbFrl ? rdna4dml::Link::HdmiFrl : rdna4dml::Link::HdmiTmds;
                                st.bpc = fbPlan.bpc ? fbPlan.bpc : 8u;
                                st.lanes = rdna4fbprimary::dmlStreamLanes(false, 0u);
                                st.dscSlices = fbPlan.useDsc ? fbPlan.dscSlicesH : 0u;
                                st.dscBppX16 = fbPlan.useDsc ? fbPlan.dscBppX16 : 0u;
                                st.outputYCbCr420 = fbY420;
                                st.cursorWidth = 64u;
                                dml->result = {};
                                fbDmlSolved = rdna4dml::solve(dml->input, dml->result) &&
                                              dml->result.streams[0].mainHubpRegs[0].valid;
                                if (!fbDmlSolved && (surfHint.swizzleMode != 0u || surfHint.srcBytesPerPixel != 4u)) {
                                    st.srcBytesPerPixel = 4u;
                                    st.swizzleMode      = 0u;
                                    st.dccEnable        = false;
                                    st.pitchPixels      = rdna4fbprimary::dmlAlignedPitchPixels(
                                        targetPitchPixels, timing.width);
                                    dml->result         = {};
                                    fbDmlSolved = rdna4dml::solve(dml->input, dml->result) &&
                                                  dml->result.streams[0].mainHubpRegs[0].valid;
                                }
                            }
                        }
                        if (!fbDmlSolved) {
                            continue;
                        }
                        const bool fbAllowResizeOdm =
                            allowOdm && (fbPlan.dscDualEngine || !rdna4dcn::autoSecondaryIsActive());
                        rdna4modeset::ModeGeometry &fbGeom = dml->fbGeom;
                        fbGeom.pitchPixels = targetPitchPixels;
                        fbGeom.enableResize = true;
                        fbGeom.allowOdmCombine = fbAllowResizeOdm;
                        fbGeom.dchubRefClkKhz = (dml->input.soc.references.dchubRefKHz > 0u)
                                                    ? dml->input.soc.references.dchubRefKHz
                                                    : 50000u;
                        fbGeom.applyOdmHook = fbAllowResizeOdm ? odm_apply_modeset_hook : nullptr;
                        fbGeom.applyOdmCookie = fbAllowResizeOdm ? drv : nullptr;
                        auto &sr = dml->result.streams[0];
                        if (!dml->result.uclkPstateSupported) {
                            sr.globalSync.pstateKeepoutStartLines = 0u;
                        }
                        fbGeom.compbufSegs = dml->result.compbufSegments;
                        fbGeom.detSegsPrimary = sr.detSegments[0];
                        fbGeom.detSegsPartner = (fbAllowResizeOdm && sr.odmCount >= 2u) ? sr.detSegments[1] : 0u;
                        fbGeom.hubpRegsPrimary = &sr.mainHubpRegs[0];
                        fbGeom.hubpRegsPartner = (fbAllowResizeOdm && sr.odmCount >= 2u && sr.mainHubpRegs[1].valid)
                                                     ? &sr.mainHubpRegs[1]
                                                     : nullptr;
                        fbGeom.ttuPrimary = &sr.lumaTtu[0];
                        fbGeom.ttuPartner = (fbAllowResizeOdm && sr.odmCount >= 2u) ? &sr.lumaTtu[1] : nullptr;
                        fbGeom.globalSync = &sr.globalSync;
                        fbPlan.geom = &fbGeom;
                    } else {
                        fbPlan.geom = nullptr;
                    }

                    RDNA4LOG("primary-fb: HDMI %s failed (status=%u frlTrain=%u); trying %s %ubpc %s%s%s",
                             failedFrl ? rdna4hdmi::frl_rate_name(hdmiPlan.frlRate) : "TMDS",
                             static_cast<unsigned>(hr.status),
                             static_cast<unsigned>(hr.frlTrainStatus),
                             isDmlRetryPass ? "DML2.1 resize retry" : "fallback",
                             static_cast<unsigned>(fbPlan.bpc),
                             fbFrl ? rdna4hdmi::frl_rate_name(fbPlan.frlRate)
                                   : (fbY420 ? "TMDS-Y420" : "TMDS"),
                             fbPlan.useDsc ? "+DSC" : "",
                             fbPlan.geom ? "+DML" : "");
                    if (failedFrl) {
                        IOSleep(rdna4hdmi::kFrlFallbackSettleMs);
                        bool scdcReady = !fHdmiCaps.scdcPresent;
                        if (fHdmiCaps.scdcPresent) {
                            uint8_t sinkVer = 0u;
                            for (uint32_t waited = rdna4hdmi::kFrlFallbackSettleMs;
                                 waited < rdna4hdmi::kFrlFallbackReadyBudgetMs;
                                 waited += rdna4hdmi::kFrlFallbackReadyStepMs) {
                                if (rdna4dcn::scdcProbeLine(drv, route.ddcLine, &sinkVer) &&
                                    sinkVer >= 1u) {
                                    scdcReady = true;
                                    break;
                                }
                                IOSleep(rdna4hdmi::kFrlFallbackReadyStepMs);
                            }
                        }
                        if (fbFrl && !scdcReady) {
                            RDNA4LOG("primary-fb: skipping FRL fallback (SCDC still unresponsive after %ums)",
                                     rdna4hdmi::kFrlFallbackReadyBudgetMs);
                            continue;
                        }
                    }

                    rdna4hdmi::AviInfoParams fbAvi = avi;
                    fbAvi.encoding = fbPlan.pixelEncoding;
                    fbAvi.colorimetry = fbHdr ? rdna4hdmi::HdmiColorimetry::Bt2020Rgb
                                              : (fbY420 ? rdna4hdmi::HdmiColorimetry::Bt709
                                                        : rdna4hdmi::HdmiColorimetry::DefaultSrgb);
                    fbAvi.quantRange = fbY420 ? rdna4hdmi::HdmiQuantRange::Limited
                                              : rdna4hdmi::HdmiQuantRange::Full;
                    const rdna4modeset::HdrMeta *fbHdrPtr = fbHdr ? &fHdrMeta : nullptr;
                    const rdna4hdmi::HdmiSwitchResult fbHr = rdna4dcn::switchHdmiRefreshRate(
                        drv, route, timing, fbPlan, fHdmiPrior, fbAvi, fbHdrPtr);
                    if (fbHr.status == rdna4hdmi::HdmiSwitchStatus::Ok) {
                        hr = fbHr;
                        hdmiPlan = fbPlan;
                        hdmiPlan.geom = nullptr;
                        geom = (fbNeedResize && fbDmlSolved && dml) ? dml->fbGeom : rdna4modeset::ModeGeometry {};
                        dmlSolved = fbDmlSolved;
                        hdmiWantHdr = fbHdr;
                        break;
                    }
                }
            }
        }
        if (dml) IOFree(dml, sizeof(ModesetDmlScratch));

        if (hr.status == rdna4hdmi::HdmiSwitchStatus::Ok) {
            fLinkBpc     = hdmiPlan.bpc;
            fDscOn       = hdmiPlan.useDsc;
            fDscSlices   = hdmiPlan.useDsc ? hdmiPlan.dscSlicesH : 0u;
            fDscBppX16   = hdmiPlan.useDsc ? hdmiPlan.dscBppX16 : 0u;
            const uint32_t priorPartner = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
            const uint32_t nextPartner = (hr.odmCombined && hr.partnerPipe < DCN41_NUM_PIPES && hr.partnerPipe != otg)
                                             ? hr.partnerPipe
                                             : 0xFFFFFFFFu;
            fOdmCombined = (nextPartner < DCN41_NUM_PIPES);
            __atomic_store_n(&fPartnerPipe, nextPartner, __ATOMIC_RELEASE);
            fHdmiPrior.transport      = hdmiPlan.transport;
            fHdmiPrior.pixelEncoding  = hdmiPlan.pixelEncoding;
            fHdmiPrior.pixelClockKhz  = hdmiPlan.pixelClockKhz;
            fHdmiPrior.bpc            = hdmiPlan.bpc;
            fHdmiPrior.scdcTmdsConfig = hdmiPlan.scdcTmdsConfig;
            fHdmiPrior.frlRate        = hr.trainedFrlRate;
            fHdmiPrior.scdcPresent    = fHdmiCaps.scdcPresent && fScdcProbe.readable;
            fHdmiPrior.odmCombined    = fOdmCombined;
            syncFrlDigAtomicLocked();

            if (hr.resized && dmlSolved && geom.detSegsPrimary > 0u) {
                fDet0Expanded = (geom.detSegsPrimary >= rdna4det::kTargetDet0Segs);
            }
            bool planeOk = false;
            if (modeLease.ensure()) {
                PrimaryHwCookie pCookie { drv, &fActiveOutput, "primaryfb-hdmi-depth",
                                          fMaxDispClkKhz, fMaxDppClkKhz, &modeLease };
                const rdna4modeset::Hw pHw = make_modeset_hw(&pCookie);
                // programPlaneFormat(pHw, otg, depth) already resolves and atomically updates all
                // 2:1 ODM HUBP/CNVC pipes feeding otg under OTG{otg}_MASTER_UPDATE_LOCK.
                const bool hdmiIsDvi = (hdmiPlan.transport == rdna4hdmi::HdmiTransport::DviTmds);
                const bool hdmiIsY420 = (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
                planeOk = rdna4modeset::programPlaneFormat(
                    pHw, otg, static_cast<int32_t>(depth), rdna4modeset::normalizeLinkBpc(fLinkBpc),
                    hdmiIsDvi, !hdmiIsY420);
                if (priorPartner < DCN41_NUM_PIPES && priorPartner != nextPartner) {
                    (void)garnet::dcn::sharedDisplayGammaController().releaseOdmPartner(priorPartner);
                }
                if (planeOk && hdmiWantHdr && hr.hdrInfoUploaded) {
                    if (!fHdrActive && outHdrChanged) *outHdrChanged = true;
                    fHdrActive = true;
                    fHdrPayloadDirty = false;
                    rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked, true,
                                                       fHdrMetaValid ? fHdrMeta.maxLuminance : 0u,
                                                       fCtaCaps.maxLum);
                    __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
                    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
                    const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
                    (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
                        gammaPipes, gammaPipeCount,
                        rdna4dcn::hdrRefWhiteEffectiveNits(0u),
                        rdna4dcn::hdrRefWhitePeakNits(0u),
                        /*applyHwNow=*/false);
                    (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
                        gammaPipes, gammaPipeCount, true);
                }
            }
            if (!planeOk) {
                RDNA4LOG("primary-fb: HDMI modeset plane format program failed otg=%u depth=%d",
                         otg, static_cast<int>(depth));
                rc = kIOReturnIOError;
            } else {
                RDNA4LOG("primary-fb: HDMI modeset OK otg=%u %ux%u@%u.%03uHz measured=%umHz bpc=%u resized=%u dml=%u det=%u compbuf=%u",
                         otg, timing.width, timing.height,
                         refreshMilliHz / 1000u, refreshMilliHz % 1000u, hr.measuredMilliHz,
                         static_cast<unsigned>(fLinkBpc), hr.resized ? 1u : 0u,
                         dmlSolved ? 1u : 0u, geom.detSegsPrimary, geom.compbufSegs);
                rc = kIOReturnSuccess;
            }
        } else {
            RDNA4LOG("primary-fb: HDMI modeset FAILED otg=%u %ux%u status=%u substage=%s crb=%u diag=%#x rolledBack=%u dml=%u det=%u compbuf=%u",
                     otg, timing.width, timing.height, static_cast<uint32_t>(hr.status),
                     rdna4hdmi::hdmi_fail_substage_name(hr.failSubstage),
                     static_cast<uint32_t>(hr.crbStatus), hr.diagReg,
                     hr.rolledBack ? 1u : 0u, dmlSolved ? 1u : 0u,
                     geom.detSegsPrimary, geom.compbufSegs);
            rc = kIOReturnIOError;
        }
    }

    if (rc == kIOReturnSuccess) {
        if (targetPx.activeWidth != fConsoleW || targetPx.activeHeight != fConsoleH ||
            targetPx.bytesPerRow != fConsoleRow) {
            fConsoleW              = targetPx.activeWidth;
            fConsoleH              = targetPx.activeHeight;
            fConsoleRow            = targetPx.bytesPerRow;
            fModes.consoleWidth    = fConsoleW;
            fModes.consoleHeight   = fConsoleH;
            fModes.consoleRowBytes = fConsoleRow;
            const bool drvSynced = drv->updateConsoleGeometry(fConsoleW, fConsoleH, fConsoleRow);
            RDNA4LOG("primary-fb: console geometry updated %ux%u row=%u (aperture=%llu drvSync=%u)",
                     fConsoleW, fConsoleH, fConsoleRow,
                     static_cast<unsigned long long>(fConsoleLen), drvSynced ? 1u : 0u);
        }
        if (refreshMilliHz > 0u) {
            uint32_t period = static_cast<uint32_t>(1000000000ull / static_cast<uint64_t>(refreshMilliHz));
            if (period < 2000u) period = 2000u;
            if (period > 50000u) period = 50000u;
            __atomic_store_n(&fVblPeriodUs, period, __ATOMIC_RELEASE);
        }
        const uint32_t pclkKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
        __atomic_store_n(&fActivePixClkKhz, pclkKhz, __ATOMIC_RELEASE);
        rdna4dcn::vblInvalidateOtg(otg);
        publishActiveModeDimsLocked(modeId);
    }

    // Release the display lease and transition guard strictly before SMU/DML/audio/VRR policy work.
    modeLease.release();
    transGuard.release();

    if (rc == kIOReturnSuccess) {
        const uint32_t finalPclkKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ull) / 1000ull);
        uint32_t finalDispKhz = 0u, finalDppKhz = 0u;
        rdna4dal::pipe_clock_floors_for_mode(finalPclkKhz, fOdmCombined, &finalDispKhz, &finalDppKhz);
        amdgpu::smu_dal_record_pipe_display_clocks(otg, finalDispKhz, finalDppKhz);
        const uint32_t activePartner = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
        if (modesetPriorPartner < DCN41_NUM_PIPES && modesetPriorPartner != activePartner &&
            modesetPriorPartner != otg) {
            amdgpu::smu_dal_clear_pipe_display_clocks(modesetPriorPartner);
        }
        if (fOdmCombined && activePartner < DCN41_NUM_PIPES && activePartner != otg) {
            amdgpu::smu_dal_record_pipe_display_clocks(activePartner, finalDispKhz, finalDppKhz);
        }

        syncAudioAndVrrLocked(drv, timing, vrrAuxHeld);
        if (!deferPostModePolicy) {
            configureDmlFams2AndDetLocked(drv, &timing, fDscOn);
            updateUclkPolicyLocked(drv, &timing, fDscOn);
        }
        // Lower DISPCLK/DPPCLK to active pipe + boot floors strictly outside display lease
        // and outside S3/wake/transition windows.
        if (!deferPostModePolicy && !drv->s3SuspendedOrQuarantined() &&
            !garnet_primary_fb_transitions_blocked()) {
            if (const auto *dev = drv->deviceContext()) {
                (void)amdgpu::smu_dal_lower_display_clocks_to_floors(*dev, fMaxDispClkKhz, fMaxDppClkKhz);
            }
        }
    }

    garnet_ddc_on_modeset_complete(0u);
    return rc;
}

void AMDGarnetPrimaryFramebuffer::syncHdr10SignalingLocked(bool *outHdrChanged,
                                                           bool *outHdrActive,
                                                           bool forceReprogram) {
    if (outHdrChanged) *outHdrChanged = false;
    if (outHdrActive) *outHdrActive = fHdrActive;

    const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
    const uint8_t effHdrLinkBpc = (fLinkBpc < colorCap) ? fLinkBpc : colorCap;
    const bool want = rdna4fbprimary::hdr10_preconditions_met(
        fHdr10Gate, fCtaCaps, effHdrLinkBpc, fCurrentDepth, fHdrRequested);
    bool gammaHdrActive = false;
    (void)garnet::dcn::sharedDisplayGammaController().getHdr10Flags(
        activeOtg(), &gammaHdrActive, nullptr);
    const rdna4fbprimary::HdrSyncAction action = rdna4fbprimary::classify_hdr10_sync_action(
        want, fHdrActive, gammaHdrActive, fHdrPayloadDirty, forceReprogram);
    if (action == rdna4fbprimary::HdrSyncAction::NoOp) return;

    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
    const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
    if (action == rdna4fbprimary::HdrSyncAction::SyncGammaOnly) {
        rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked, fHdrActive,
                                           fHdrMetaValid ? fHdrMeta.maxLuminance : 0u,
                                           fCtaCaps.maxLum);
        __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
        bool gammaSynced = false;
        if (GarnetDriver *drv = retainOwnerDriver()) {
            if (rdna4dcn::bind(drv) == 0u && fActiveOutput.found) {
                PrimaryLeaseHolder lease(getRegistryEntryID());
                if (lease.ensure()) {
                    if (fHdrActive) {
                        (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
                            gammaPipes, gammaPipeCount,
                            rdna4dcn::hdrRefWhiteEffectiveNits(0u),
                            rdna4dcn::hdrRefWhitePeakNits(0u),
                            /*applyHwNow=*/false);
                    }
                    (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
                        gammaPipes, gammaPipeCount, fHdrActive);
                    gammaSynced = true;
                }
            }
            drv->release();
        }
        if (!gammaSynced && !fActiveOutput.found) {
            if (fHdrActive) {
                (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
                    gammaPipes, gammaPipeCount,
                    rdna4dcn::hdrRefWhiteEffectiveNits(0u),
                    rdna4dcn::hdrRefWhitePeakNits(0u),
                    /*applyHwNow=*/false);
            }
            (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
                gammaPipes, gammaPipeCount, fHdrActive);
        }
        return;
    }

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) return;

    bool hwOk = false;
    bool gammaSynced = false;
    if (rdna4dcn::bind(drv) == 0u && fActiveOutput.found) {
        PrimaryLeaseHolder lease(getRegistryEntryID());
        if (lease.ensure()) {
            PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hdr10", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
            if (fActiveOutput.isDp) {
                if (want) {
                    fHdrExitDefer.cancel();
                    bool usedVsc = false;
                    hwOk = rdna4modeset::enterHdr10Signaling(
                        hw, fActiveOutput, fDpcdCaps, fLinkBpc, fHdrMeta, &usedVsc);
                    RDNA4LOG("primary-fb: DP HDR10 enter -> %s (otg=%u bpc=%u vsc=%u)",
                             hwOk ? "OK" : "FAILED", activeOtg(),
                             static_cast<unsigned>(fLinkBpc), usedVsc ? 1u : 0u);
                } else if (fHdrExitTimer && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
                    hwOk = rdna4modeset::beginHdr10Exit(hw, fActiveOutput);
                    if (hwOk) {
                        (void)fHdrExitDefer.arm(fActiveOutput.dig);
                    }
                    RDNA4LOG("primary-fb: DP HDR10 exit (deferred GSP3 off %u ms) -> %s (otg=%u)",
                             fHdrExitDefer.holdMs, hwOk ? "OK" : "FAILED", activeOtg());
                } else {
                    fHdrExitDefer.cancel();
                    hwOk = rdna4modeset::exitHdr10Signaling(hw, fActiveOutput, 0u);
                    RDNA4LOG("primary-fb: DP HDR10 exit (immediate) -> %s (otg=%u)",
                             hwOk ? "OK" : "FAILED", activeOtg());
                }
            } else {
                const uint32_t dig = fActiveOutput.dig;
                rdna4edidmodes::DetailedTiming curT {};
                const uint8_t curVic = rdna4fbprimary::modeForId(fModes, fCurrentMode, &curT)
                                           ? rdna4edidmodes::matchCtaVic(curT)
                                           : 0u;
                hwOk = rdna4hdmi::sync_hdmi_hdr10_signaling(
                    hw, activeOtg(), dig, want, fHdrMeta,
                    fHdmiPrior.pixelEncoding, activeOtg(), curVic);
                RDNA4LOG("primary-fb: HDMI HDR10 %s -> %s (otg=%u dig=%u y420=%u)",
                         want ? "enter" : "exit", hwOk ? "OK" : "FAILED", activeOtg(), dig,
                         (fHdmiPrior.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420) ? 1u : 0u);
            }

            if (hwOk) {
                fHdrPayloadDirty = false;
                if (want != fHdrActive) {
                    fHdrActive = want;
                    if (outHdrChanged) *outHdrChanged = true;
                }
            }
            rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked, fHdrActive,
                                               fHdrMetaValid ? fHdrMeta.maxLuminance : 0u,
                                               fCtaCaps.maxLum);
            __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
            // Enforce HDR10 PQ lock guard on MPCC_OGAM / CM_POST_CSC (mirroring 2:1 ODM partner
            // pipe) inside the same display lease so dual-display lease contention can never
            // leave SDR gamma unlocked on top of HDR10 PQ.
            if (fHdrActive) {
                (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
                    gammaPipes, gammaPipeCount,
                    rdna4dcn::hdrRefWhiteEffectiveNits(0u),
                    rdna4dcn::hdrRefWhitePeakNits(0u),
                    /*applyHwNow=*/false);
            }
            (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
                gammaPipes, gammaPipeCount, fHdrActive);
            gammaSynced = true;
        } else {
            RDNA4LOG("primary-fb: HDR10 %s deferred (display lease busy, otg=%u)",
                     want ? "enter" : "exit", activeOtg());
        }
    }
    drv->release();

    if (outHdrActive) *outHdrActive = fHdrActive;
    if (!gammaSynced && !fActiveOutput.found) {
        rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked, fHdrActive,
                                           fHdrMetaValid ? fHdrMeta.maxLuminance : 0u,
                                           fCtaCaps.maxLum);
        __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
        if (fHdrActive) {
            (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
                gammaPipes, gammaPipeCount,
                rdna4dcn::hdrRefWhiteEffectiveNits(0u),
                rdna4dcn::hdrRefWhitePeakNits(0u),
                /*applyHwNow=*/false);
        }
        (void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
            gammaPipes, gammaPipeCount, fHdrActive);
    }
}

void AMDGarnetPrimaryFramebuffer::syncHdrExitTimer() {
    if (!fFbLock) return;
    IOTimerEventSource *timer = nullptr;
    bool want = false;
    uint32_t holdMs = rdna4modeset::kHdrExitGsp3HoldMs;
    IOLockLock(fFbLock);
    want = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
           !fDpmsBlanked && !fHdrActive && fHdrExitDefer.pending;
    holdMs = fHdrExitDefer.holdMs;
    if (fHdrExitTimer) {
        timer = fHdrExitTimer;
        timer->retain();
    }
    IOLockUnlock(fFbLock);
    if (timer) {
        if (want) (void)timer->setTimeoutMS(holdMs);
        else timer->cancelTimeout();
        timer->release();
    }
}

void AMDGarnetPrimaryFramebuffer::teardownHdrExitTimer() {
    IOTimerEventSource *hdrTimer = nullptr;
    IOWorkLoop *wl = nullptr;
    if (fFbLock) {
        IOLockLock(fFbLock);
        fHdrExitDefer.cancel();
        hdrTimer = fHdrExitTimer;
        fHdrExitTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
        IOLockUnlock(fFbLock);
    } else {
        fHdrExitDefer.cancel();
        hdrTimer = fHdrExitTimer;
        fHdrExitTimer = nullptr;
        wl = fWorkLoop;
        if (wl) wl->retain();
    }
    if (hdrTimer) {
        hdrTimer->cancelTimeout();
        hdrTimer->disable();
        if (wl) wl->removeEventSource(hdrTimer);
        hdrTimer->release();
    }
    if (wl) wl->release();
}

void AMDGarnetPrimaryFramebuffer::hdrExitTimerTrampoline(OSObject *target, IOTimerEventSource *) {
    auto *fb = castPrimaryFb(target);
    if (fb) fb->onHdrExitTimer();
}

void AMDGarnetPrimaryFramebuffer::onHdrExitTimer() {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fFbLock) return;
    IOLockLock(fFbLock);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t gen = fHdrExitDefer.generation;
    const uint32_t dig = fHdrExitDefer.dig;
    if (fHdrExitDefer.shouldDisable(gen, fActiveOutput.dig, fHdrActive, fDpmsBlanked, stopping)) {
        if (garnet_primary_fb_transitions_blocked()) {
            fHdrExitDefer.cancel();
        } else if (GarnetDriver *drv = retainOwnerDriver()) {
            bool ok = false;
            if (rdna4dcn::bind(drv) == 0u && fActiveOutput.found && fActiveOutput.isDp) {
                rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                if (txn.ok) {
                    PrimaryHwCookie cookie { drv, &fActiveOutput, "primaryfb-hdr10-gsp3-off",
                                             fMaxDispClkKhz, fMaxDppClkKhz };
                    const rdna4modeset::Hw hw = make_modeset_hw(&cookie);
                    ok = rdna4modeset::finishHdr10ExitGsp3Disable(
                        hw, fActiveOutput.isHpo ? fActiveOutput.hpoStreamEnc : dig, fActiveOutput.isHpo);
                }
            }
            (void)fHdrExitDefer.complete(gen);
            RDNA4LOG("primary-fb: DP HDR10 deferred GSP3 disable -> %s (dig=%u)",
                     ok ? "OK" : "FAILED", dig);
            drv->release();
        }
    }
    IOLockUnlock(fFbLock);
}
