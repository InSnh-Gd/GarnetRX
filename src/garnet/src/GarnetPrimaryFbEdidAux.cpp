// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbEdidAux.cpp: Active OTG/output detection (assigning fVblOtg),
// provider EDID fallback, live DP AUX E-DDC (3x retry + pad-mode recovery +
// passive DP++ I2C fallback), HDMI DC_I2C DDC/SCDC readback, DPCD/CTA decoding,
// DALSMC clock cap query, and IOFBTimingRange (IODisplayTimingRangeV2) publication.

#include "GarnetPrimaryFramebufferInternal.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <kern/clock.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "amd/amdgpu_log.h"
#include "dcn/agdc_service.hpp"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_ddc_pad_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn41_uhbr_pure.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_multihead.h"
#include "dcn/dispread_flow.h"
#include "dcn/dp_edid_aux.h"

extern "C" {
#include "dcn41_allow.h"
}

namespace garnet_primary_fb_internal {
void reset_degraded_link_cap(uint32_t aux);
}

using namespace garnet_primary_fb_internal;

namespace {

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

// Lightweight MMIO access supporting both GarnetDriver BAR5 and temporary early-start PCI BAR5 map.
struct EdidMmioGuard {
    volatile uint32_t *rmmio { nullptr };
    uint32_t           rmmioDwords { 0u };
    uint32_t           seg1Base { 0x00c0u };
    uint32_t           seg2Base { rdna4aux::kDefaultDmuSeg2Base };
    uint32_t           seg3Base { 0x9000u };
    IOMemoryMap       *tempMap { nullptr };

    bool open(IOPCIDevice *pci, GarnetDriver *driver) {
        if (driver && driver->deviceContext() && driver->deviceContext()->rmmio &&
            driver->deviceContext()->rmmioSize >= 0x40000ull) {
            const auto *dev = driver->deviceContext();
            rmmio = static_cast<volatile uint32_t *>(dev->rmmio);
            rmmioDwords = static_cast<uint32_t>(dev->rmmioSize / 4ull);
            if (dev->ip.isResolved(amdgpu::IPBlock::DMU, 1)) {
                seg1Base = dev->ip.getBase(amdgpu::IPBlock::DMU, 1);
            }
            if (dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)) {
                seg2Base = dev->ip.getBase(amdgpu::IPBlock::DMU, 2);
            }
            if (dev->ip.isResolved(amdgpu::IPBlock::DMU, 3)) {
                seg3Base = dev->ip.getBase(amdgpu::IPBlock::DMU, 3);
            }
            return true;
        }
        if (pci) {
            tempMap = pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress5);
            if (tempMap && tempMap->getVirtualAddress() && tempMap->getLength() >= 0x40000ull) {
                rmmio = reinterpret_cast<volatile uint32_t *>(tempMap->getVirtualAddress());
                rmmioDwords = static_cast<uint32_t>(tempMap->getLength() / 4ull);
                return true;
            }
            if (tempMap) {
                tempMap->release();
                tempMap = nullptr;
            }
        }
        return false;
    }

    ~EdidMmioGuard() {
        if (tempMap) {
            tempMap->release();
            tempMap = nullptr;
        }
    }

    uint32_t rdSeg(uint32_t segIdx, uint32_t off) const {
        if (!rmmio || rdna4modeset::is_read_hazard_seg(segIdx, off)) return 0xFFFFFFFFu;
        const uint32_t base = (segIdx == 1u) ? seg1Base : ((segIdx == 3u) ? seg3Base : seg2Base);
        const uint64_t dw = static_cast<uint64_t>(base) + off;
        return (dw < rmmioDwords) ? rmmio[dw] : 0xFFFFFFFFu;
    }

    bool wrSeg2(uint32_t off, uint32_t val) const {
        if (!rmmio) return false;
        const uint64_t dw = static_cast<uint64_t>(seg2Base) + off;
        if (dw >= rmmioDwords || dw > UINT32_MAX) return false;
        if (dcn41_allow_classify(static_cast<uint32_t>(dw), rmmioDwords, nullptr, nullptr) !=
            DCN41_ALLOW_OK) {
            return false;
        }
        rmmio[dw] = val;
        return true;
    }
};

rdna4aux::Io make_edid_aux_io(EdidMmioGuard *m) {
    rdna4aux::Io io {};
    io.cookie = m;
    io.read = [](void *c, uint32_t off) -> uint32_t {
        const auto *g = static_cast<const EdidMmioGuard *>(c);
        return g ? g->rdSeg(2u, off) : 0xFFFFFFFFu;
    };
    io.write = [](void *c, uint32_t off, uint32_t val) -> bool {
        const auto *g = static_cast<const EdidMmioGuard *>(c);
        return g ? g->wrSeg2(off, val) : false;
    };
    io.nowUs = [](void *) -> uint64_t {
        return fb_now_ns() / 1000ull;
    };
    io.delayUs = [](void *, uint32_t us) {
        if (us >= 1000u) IOSleep(us / 1000u);
        else IODelay(us);
    };
    io.readSeg = [](void *c, uint32_t segIdx, uint32_t off) -> uint32_t {
        const auto *g = static_cast<const EdidMmioGuard *>(c);
        return g ? g->rdSeg(segIdx, off) : 0xFFFFFFFFu;
    };
    return io;
}

rdna4ddcpad::DdcPadHw make_edid_pad_hw(EdidMmioGuard *m) {
    rdna4ddcpad::DdcPadHw hw {};
    hw.cookie = m;
    hw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t {
        const auto *g = static_cast<const EdidMmioGuard *>(c);
        return g ? g->rdSeg(2u, off) : 0xFFFFFFFFu;
    };
    hw.wrSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool {
        const auto *g = static_cast<const EdidMmioGuard *>(c);
        return g ? g->wrSeg2(off, val) : false;
    };
    hw.sleepMs = [](void *, uint32_t ms) { IOSleep(ms); };
    return hw;
}

struct RawI2cDdcEnv {
    const EdidMmioGuard *m { nullptr };
    bool                 ref { false };

    uint32_t rd(uint32_t baseIdx, uint32_t off) const {
        return m ? m->rdSeg(baseIdx, off) : 0xFFFFFFFFu;
    }
    void wr2(uint32_t off, uint32_t value) {
        if (!m || !m->wrSeg2(off, value)) ref = true;
    }
    bool refused() const { return ref; }
    void delay_us(uint32_t us) const {
        if (us >= 1000u) IOSleep(us / 1000u);
        else IODelay(us);
    }
};

bool read_i2c_edid_blocks(const EdidMmioGuard &m, const rdna4ddcpad::DdcPadHw &padHw,
                          GarnetDriver *driver, uint64_t ownerId,
                          uint32_t line, uint8_t *outBuf, size_t maxBlocks, size_t *outLen) {
    if (!outBuf || !outLen || maxBlocks == 0u || line >= rdna4ddcpad::kMaxDdcLines) return false;
    *outLen = 0u;
    if (maxBlocks > rdna4edidmodes::MaxBlocks) maxBlocks = rdna4edidmodes::MaxBlocks;

    bool isAux = false;
    const bool havePad = rdna4ddcpad::is_ddc_pad_aux(padHw, static_cast<uint8_t>(line), &isAux);
    if (havePad && isAux) {
        if (driver && rdna4dcn::bind(driver) == 0u) {
            rdna4_display_txn padTxn(rdna4peer::kLeaseLocalDisplay, ownerId);
            if (padTxn.ok) {
                (void)rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(line), /*i2cMode=*/true);
            }
        } else {
            (void)rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(line), /*i2cMode=*/true);
        }
    }

    bzero(outBuf, maxBlocks * rdna4edidmodes::BlockSize);
    bool segNack = false;
    if (driver && rdna4dcn::bind(driver) == 0u) {
        size_t got = 0u;
        if (rdna4dcn::ddcEdidReadBlocks(driver, line, outBuf, maxBlocks, &got, &segNack) &&
            got >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(outBuf)) {
            *outLen = got;
            if (segNack) {
                RDNA4LOG("primary-fb: DDC%u segment pointer 0x30 NACK; fell back to %zu B", line, got);
            }
            return true;
        }
        return false;
    }

    // Early start() fallback before GarnetDriver binds: direct allowlisted DC_I2C E-DDC read (up to 8 blocks).
    RawI2cDdcEnv env { &m, false };
    size_t got = 0u;
    bool wrapped = false;
    if (rdna4dr::ddc_read_edid_multiblock(env, line, outBuf, maxBlocks, &got, &wrapped, &segNack) == RDNA4DR_OK &&
        got >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(outBuf)) {
        *outLen = got;
        if (segNack || wrapped) {
            RDNA4LOG("primary-fb: early DDC%u E-DDC fallback (%zu B, segNack=%u wrapped=%u)",
                     line, got, segNack ? 1u : 0u, wrapped ? 1u : 0u);
        }
        return true;
    }
    return false;
}

} // namespace

bool AMDGarnetPrimaryFramebuffer::loadProviderEdidLocked() {
    if (!fPci) return false;
    static const char *const kKeys[] = {
        "DDC,EDID", "ATY,EDID", "AAPL00,override-no-connect", "EDID", "IODisplayEDID"
    };
    for (const char *key : kKeys) {
        OSObject *obj = fPci->copyProperty(key);
        if (!obj) continue;
        OSData *data = OSDynamicCast(OSData, obj);
        if (data && data->getBytesNoCopy() && data->getLength() >= rdna4edidmodes::BlockSize) {
            size_t len = data->getLength();
            if (len > sizeof(fEdid)) len = sizeof(fEdid);
            len -= (len % rdna4edidmodes::BlockSize);
            const uint8_t *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
            if (len >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(bytes)) {
                memcpy(fEdid, bytes, len);
                fEdidLen = len;
                obj->release();
                return true;
            }
        }
        obj->release();
    }
    return false;
}

void AMDGarnetPrimaryFramebuffer::queryClockCapsLocked(GarnetDriver *driver) {
    if (!driver) return;
    uint32_t dispMax = 0u, dppMax = 0u;
    query_max_display_clocks(driver, &dispMax, &dppMax);
    if (dispMax > 0u) fMaxDispClkKhz = dispMax;
    if (dppMax > 0u)  fMaxDppClkKhz  = dppMax;
    if (fMaxDispClkKhz || fMaxDppClkKhz) {
        RDNA4LOG("primary-fb: DAL clock caps DISPCLK=%u kHz DPPCLK=%u kHz",
                 fMaxDispClkKhz, fMaxDppClkKhz);
    }
}

bool AMDGarnetPrimaryFramebuffer::detectLiveOutputLocked(GarnetDriver *driver, rdna4aux::ActiveOutput *out) {
    if (out) *out = rdna4aux::ActiveOutput{};
    EdidMmioGuard mmio {};
    if (!mmio.open(fPci, driver)) return false;

    const rdna4aux::Io io = make_edid_aux_io(&mmio);
    const uint64_t consoleVramOff = (fConsolePhys >= fBar0Phys && fBar0Phys != 0ull)
                                        ? (fConsolePhys - fBar0Phys)
                                        : rdna4aux::kNoConsoleVramOff;
    uint32_t secHpdMask = 0u, secDigMask = 0u, secLinkMask = 0u, secOtgMask = 0u;
    rdna4dcn::autoSecondaryOwnedResourceMasks(&secHpdMask, &secDigMask, &secLinkMask, &secOtgMask);
    const rdna4aux::ActiveOutput live = rdna4aux::detectActiveOutput(
        io, consoleVramOff, secOtgMask, secDigMask, secLinkMask, secHpdMask);
    if (!live.found || live.otg >= 4u) return false;

    fActiveOutput = live;
    publishReservedOutputLocked(fActiveOutput);
    __atomic_store_n(&fActiveOutputFoundAtomic, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&fVblOtg, live.otg, __ATOMIC_RELEASE);
    fIsDp    = live.isDp;
    const uint32_t hpdPin = (live.hpd < 4u) ? live.hpd : 0u;
    __atomic_store_n(&fHpdPin, hpdPin, __ATOMIC_RELEASE);
    fAuxInst = live.auxValid ? live.aux : hpdPin;
    fDdcLine = (live.link < 4u) ? live.link : ((live.dig < 4u) ? live.dig : hpdPin);

    if (live.isDp) {
        fHdmiPrior = rdna4hdmi::HdmiPriorLink {};
        if (live.isHpo && live.hpoStreamEnc < 4u) {
            const uint32_t hpf = mmio.rdSeg(
                2u, rdna4uhbr::kSeg2DpSym32Enc0PixFmt + live.hpoStreamEnc * rdna4uhbr::kSeg2HpoStride);
            if (hpf != 0xFFFFFFFFu) {
                static constexpr uint8_t kHpoBpc[4] = { 6u, 8u, 10u, 12u };
                fLinkBpc = kHpoBpc[(hpf >> 8) & 3u];
            }
        } else {
            const uint32_t db = live.dig * rdna4modeset::kSeg2DigStride;
            const uint32_t pf = mmio.rdSeg(2u, rdna4modeset::kSeg2Dp0PixelFormat + db);
            if (pf != 0xFFFFFFFFu) {
                fLinkBpc = rdna4modeset::decodeDpPixelFormatBpc(pf);
            }
        }
        if (live.auxValid) {
            rdna4aux::DpcdCaps caps {};
            if (rdna4aux::readDpcdCaps(io, live.aux, live.hpd, &caps) == rdna4aux::kOk && caps.valid) {
                fDpcdCaps = caps;
                if (caps.curLinkBwSet != 0u) fTrainedLinkRate = caps.curLinkBwSet;
                if (caps.curLaneCountSet != 0u) fTrainedLanes = caps.curLaneCountSet;
                fDscOn = (caps.curDscEnable & 1u) != 0u;
            }
        }
    } else if (live.dig < 4u) {
        if (live.digMode == rdna4dpms::kDigModeDviTmds) {
            fHdmiPrior.transport = rdna4hdmi::HdmiTransport::DviTmds;
            fHdmiPrior.pixelEncoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
        } else if (live.digMode == rdna4dpms::kDigModeHdmiFrl) {
            fHdmiPrior.transport = rdna4hdmi::HdmiTransport::HdmiFrl;
        } else if (live.digMode == rdna4dpms::kDigModeHdmiTmds) {
            if (fHdmiPrior.transport == rdna4hdmi::HdmiTransport::None) {
                fHdmiPrior.transport = rdna4hdmi::HdmiTransport::HdmiTmds;
            }
        } else {
            fHdmiPrior = rdna4hdmi::HdmiPriorLink {};
        }
        const uint32_t db = live.dig * rdna4modeset::kSeg2DigStride;
        const uint32_t hdmiCtrl = mmio.rdSeg(2u, rdna4hdmi::kSeg2Dig0HdmiControl + db);
        if (hdmiCtrl != 0xFFFFFFFFu) {
            fLinkBpc = rdna4hdmi::decode_hdmi_control_bpc(hdmiCtrl);
        }
    }
    syncFrlDigAtomicLocked();

    if (out) *out = live;
    const uint8_t validatedUhbr = fDpcdCaps.valid ? rdna4aux::validatedUhbrRatesMask(fDpcdCaps) : 0u;
    RDNA4LOG("primary-fb: detected live output OTG%u DIG%u link=%u %s hpd=%u aux=%u(valid=%u) ddc=%u bpc=%u "
             "dpcd(rev=%#x/%#x max=%#x ext=%#x uhbr=%#x/%#x cable=%#x dsc=%u) dscOn=%u uhbrActive=%u",
             live.otg, live.dig, live.link, live.isDp ? (live.isHpo ? "DP-HPO" : "DP") : "HDMI/TMDS",
             live.hpd, live.aux, live.auxValid ? 1u : 0u, fDdcLine, static_cast<unsigned>(fLinkBpc),
             static_cast<unsigned>(fDpcdCaps.dpcdRev), static_cast<unsigned>(fDpcdCaps.extDpcdRev),
             static_cast<unsigned>(fDpcdCaps.maxLinkRate),
             static_cast<unsigned>(fDpcdCaps.extMaxLinkRate),
             static_cast<unsigned>(validatedUhbr), static_cast<unsigned>(fDpcdCaps.uhbrRates),
             static_cast<unsigned>(fDpcdCaps.cableAttributes),
             fDpcdCaps.dscSupported ? 1u : 0u,
             fDscOn ? 1u : 0u, live.isHpo ? 1u : 0u);
    return true;
}

bool AMDGarnetPrimaryFramebuffer::refreshLiveEdidLocked(GarnetDriver *driver) {
    EdidMmioGuard mmio {};
    if (!mmio.open(fPci, driver)) return false;

    rdna4aux::ActiveOutput live {};
    const bool haveLive = detectLiveOutputLocked(driver, &live);

    const rdna4aux::Io io = make_edid_aux_io(&mmio);
    const rdna4ddcpad::DdcPadHw padHw = make_edid_pad_hw(&mmio);
    const uint64_t ownerId = getRegistryEntryID();

    const size_t maxStoredBlocks = sizeof(fEdid) / rdna4edidmodes::BlockSize;
    auto *buf = static_cast<uint8_t *>(IOMalloc(rdna4edidmodes::BlockSize * rdna4edidmodes::MaxBlocks));
    if (!buf) return false;
    bzero(buf, rdna4edidmodes::BlockSize * rdna4edidmodes::MaxBlocks);

    bool gotEdid = false;

    // 1. DisplayPort E-DDC readback over DP AUX (3x retry + pad-mode recovery + passive DP++ I2C fallback).
    if (!haveLive || live.isDp) {
        if (haveLive && live.isDp && live.auxValid) {
            reset_degraded_link_cap(live.aux);
            size_t got = 0u;
            bool extWrapped = false;
            rdna4aux::AuxDiag diag {};
            uint32_t rc = rdna4aux::kIoError;
            for (uint32_t tryIdx = 0u; tryIdx < 3u; ++tryIdx) {
                rc = rdna4aux::readEdidOverAux(io, live.aux, live.hpd, buf,
                                               maxStoredBlocks, &got, &extWrapped, &diag);
                if (rc == rdna4aux::kOk && got >= rdna4edidmodes::BlockSize &&
                    rdna4edidmodes::baseBlockValid(buf)) {
                    break;
                }
                IOSleep(5u);
            }
            // Recover DDC/AUX pad routing to AUX mode and retry once if AUX read failed.
            if ((rc != rdna4aux::kOk || got < rdna4edidmodes::BlockSize ||
                 !rdna4edidmodes::baseBlockValid(buf)) &&
                live.aux < rdna4ddcpad::kMaxDdcLines &&
                rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(live.aux), /*i2cMode=*/false)) {
                rc = rdna4aux::readEdidOverAux(io, live.aux, live.hpd, buf,
                                               maxStoredBlocks, &got, &extWrapped, &diag);
            }
            rdna4aux::DpcdCaps dpcd {};
            if (rdna4aux::readDpcdCaps(io, live.aux, live.hpd, &dpcd) == rdna4aux::kOk && dpcd.valid) {
                fDpcdCaps = dpcd;
                if (dpcd.curLinkBwSet != 0u) fTrainedLinkRate = dpcd.curLinkBwSet;
                if (dpcd.curLaneCountSet != 0u) fTrainedLanes = dpcd.curLaneCountSet;
                fDscOn = (dpcd.curDscEnable & 1u) != 0u;
            }

            if (rc == rdna4aux::kOk && got >= rdna4edidmodes::BlockSize &&
                rdna4edidmodes::baseBlockValid(buf)) {
                const size_t copyLen = (got > sizeof(fEdid)) ? sizeof(fEdid) : got;
                memcpy(fEdid, buf, copyLen);
                fEdidLen = copyLen;
                fIsDp    = true;
                fDpDualMode = rdna4dppp::DpDualModeCaps {};
                fHdmiPrior = rdna4hdmi::HdmiPriorLink {};
                syncFrlDigAtomicLocked();
                fAuxInst = live.aux;
                __atomic_store_n(&fHpdPin, live.hpd < 4u ? live.hpd : 0u, __ATOMIC_RELEASE);
                fDdcLine = (live.link < 4u) ? live.link : live.aux;
                fDisplayConnected = true;
                __atomic_store_n(&fDisplayConnectedAtomic, 1u, __ATOMIC_RELEASE);
                gotEdid = true;
            } else if (live.aux < rdna4ddcpad::kMaxDdcLines) {
                // Passive DP++ I2C EDID fallback on the same connector line (up to 8 blocks / 1024 B).
                size_t i2cGot = 0u;
                if (read_i2c_edid_blocks(mmio, padHw, driver, ownerId, live.aux, buf, maxStoredBlocks, &i2cGot) &&
                    i2cGot >= rdna4edidmodes::BlockSize) {
                    const size_t copyLen = (i2cGot > sizeof(fEdid)) ? sizeof(fEdid) : i2cGot;
                    memcpy(fEdid, buf, copyLen);
                    fEdidLen = copyLen;
                    fIsDp    = false;
                    fDdcLine = live.aux;
                    fDisplayConnected = true;
                    __atomic_store_n(&fDisplayConnectedAtomic, 1u, __ATOMIC_RELEASE);
                    (void)rdna4dcn::probeDpDualModeLine(driver, live.aux, /*isDpFallback=*/true, &fDpDualMode);
                    if (fActiveOutput.found) {
                        fActiveOutput.isDp     = false;
                        fActiveOutput.auxValid = false;
                        fActiveOutput.digMode  = fDpDualMode.forceDvi ? rdna4dpms::kDigModeDviTmds
                                                                      : rdna4dpms::kDigModeHdmiTmds;
                    }
                    (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
                    if (fDpDualMode.passiveDpPlus) {
                        rdna4dppp::apply_dp_dual_mode_to_hdmi_caps(&fHdmiCaps, fDpDualMode);
                    }
                    fHdmiPrior.transport = (fDpDualMode.forceDvi || (fHdmiCaps.valid && !fHdmiCaps.isHdmi) ||
                                            fActiveOutput.digMode == rdna4dpms::kDigModeDviTmds)
                                               ? rdna4hdmi::HdmiTransport::DviTmds
                                               : rdna4hdmi::HdmiTransport::HdmiTmds;
                    if (fHdmiPrior.transport == rdna4hdmi::HdmiTransport::DviTmds) {
                        fHdmiPrior.pixelEncoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
                    }
                    syncFrlDigAtomicLocked();
                    fScdcProbe = rdna4hdmiauto::ScdcProbe{};
                    if (driver && fHdmiCaps.valid && fHdmiCaps.scdcPresent) {
                        uint8_t scdcVer = 0u;
                        fScdcProbe.attempted = true;
                        if (rdna4dcn::scdcProbeLine(driver, live.aux, &scdcVer)) {
                            fScdcProbe.readable    = true;
                            fScdcProbe.sinkVersion = scdcVer;
                        }
                    }
                    gotEdid = true;
                    RDNA4LOG("primary-fb: passive DP++ I2C EDID succeeded on DDC%u (%zu B, type=%s cap=%ukHz)",
                             live.aux, i2cGot, rdna4dppp::dual_mode_type_name(fDpDualMode.type),
                             fDpDualMode.maxTmdsClockKhz);
                } else {
                    (void)rdna4ddcpad::set_ddc_pad_mode(padHw, static_cast<uint8_t>(live.aux), /*i2cMode=*/false);
                    RDNA4LOG("primary-fb: DP AUX%u/HPD%u EDID failed rc=%u (ctl=%#x arb=%#x sw=%#x sts=%#x)",
                             live.aux, live.hpd, rc, diag.ctl, diag.arb, diag.sw, diag.sts);
                }
            }
        }

        if (!gotEdid && !haveLive) {
            for (uint32_t aux = 0u; aux < 4u; ++aux) {
                const uint32_t hpdVal = mmio.rdSeg(2u, rdna4hpd::hpd_status_reg(aux));
                if (hpdVal == 0xFFFFFFFFu || !rdna4hpd::hpd_sense_connected(hpdVal)) continue;

                size_t got = 0u;
                uint32_t rc = rdna4aux::kIoError;
                for (uint32_t tryIdx = 0u; tryIdx < 3u; ++tryIdx) {
                    rc = rdna4aux::readEdidOverAux(io, aux, aux, buf, maxStoredBlocks, &got);
                    if (rc == rdna4aux::kOk && got >= rdna4edidmodes::BlockSize &&
                        rdna4edidmodes::baseBlockValid(buf)) {
                        break;
                    }
                    IOSleep(5u);
                }
                if (rc == rdna4aux::kOk && got >= rdna4edidmodes::BlockSize &&
                    rdna4edidmodes::baseBlockValid(buf)) {
                    const size_t copyLen = (got > sizeof(fEdid)) ? sizeof(fEdid) : got;
                    memcpy(fEdid, buf, copyLen);
                    fEdidLen = copyLen;
                    reset_degraded_link_cap(aux);
                    fIsDp    = true;
                    fDpDualMode = rdna4dppp::DpDualModeCaps {};
                    fHdmiPrior = rdna4hdmi::HdmiPriorLink {};
                    syncFrlDigAtomicLocked();
                    fAuxInst = aux;
                    __atomic_store_n(&fHpdPin, aux, __ATOMIC_RELEASE);
                    fDdcLine = aux;
                    fDisplayConnected = true;
                    __atomic_store_n(&fDisplayConnectedAtomic, 1u, __ATOMIC_RELEASE);
                    gotEdid = true;
                    break;
                }
            }
        }
    }

    // 2. HDMI / DVI I2C DDC readback via DCN DC_I2C engine + DDC pad routing.
    if (!gotEdid && (!haveLive || !live.isDp)) {
        uint32_t probeOrder[rdna4ddcpad::kMaxDdcLines] {};
        const uint32_t hpdHint  = haveLive ? live.hpd  : 0u;
        const uint32_t linkHint = haveLive ? live.link : 0u;
        const uint32_t nProbe = rdna4ddcpad::build_ddc_probe_order(hpdHint, linkHint, -1, probeOrder);

        for (uint32_t idx = 0u; idx < nProbe; ++idx) {
            const uint32_t line = probeOrder[idx];
            size_t got = 0u;
            if (read_i2c_edid_blocks(mmio, padHw, driver, ownerId, line, buf, maxStoredBlocks, &got) &&
                got >= rdna4edidmodes::BlockSize) {
                const size_t copyLen = (got > sizeof(fEdid)) ? sizeof(fEdid) : got;
                memcpy(fEdid, buf, copyLen);
                fEdidLen = copyLen;
                fIsDp    = false;
                fDdcLine = line;
                const uint32_t pin = (haveLive && live.hpd < 4u) ? live.hpd : line;
                __atomic_store_n(&fHpdPin, pin, __ATOMIC_RELEASE);
                fDisplayConnected = true;
                __atomic_store_n(&fDisplayConnectedAtomic, 1u, __ATOMIC_RELEASE);

                bool isPhysicalDpConn = false;
                if (driver) {
                    const uint8_t *romBytes = nullptr;
                    uint32_t romSize = 0u;
                    if (driver->validatedVfctRom(&romBytes, &romSize) && romBytes && romSize > 0u) {
                        rdna4atom::DisplayTopology topo {};
                        if (rdna4atom::parse_display_topology(romBytes, romSize, topo) && topo.valid) {
                            for (uint8_t ci = 0u; ci < topo.count && ci < rdna4atom::kMaxConnectors; ++ci) {
                                const auto &c = topo.connectors[ci];
                                if (c.ddcLine == line || (haveLive && c.phy == live.link)) {
                                    isPhysicalDpConn = (c.kind == rdna4atom::ConnectorKind::DisplayPort ||
                                                        c.kind == rdna4atom::ConnectorKind::UsbC);
                                    break;
                                }
                            }
                        }
                    }
                }
                (void)rdna4dcn::probeDpDualModeLine(driver, line, isPhysicalDpConn, &fDpDualMode);
                (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
                if (fDpDualMode.passiveDpPlus) {
                    rdna4dppp::apply_dp_dual_mode_to_hdmi_caps(&fHdmiCaps, fDpDualMode);
                }
                if (fDpDualMode.forceDvi || (fHdmiCaps.valid && !fHdmiCaps.isHdmi) ||
                    (haveLive && fActiveOutput.digMode == rdna4dpms::kDigModeDviTmds)) {
                    fHdmiPrior.transport = rdna4hdmi::HdmiTransport::DviTmds;
                    fHdmiPrior.pixelEncoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
                } else if (haveLive && fActiveOutput.digMode == rdna4dpms::kDigModeHdmiFrl) {
                    fHdmiPrior.transport = rdna4hdmi::HdmiTransport::HdmiFrl;
                } else if ((haveLive && fActiveOutput.digMode == rdna4dpms::kDigModeHdmiTmds) ||
                           (fHdmiCaps.valid && fHdmiCaps.isHdmi)) {
                    fHdmiPrior.transport = rdna4hdmi::HdmiTransport::HdmiTmds;
                }
                syncFrlDigAtomicLocked();
                fScdcProbe = rdna4hdmiauto::ScdcProbe{};
                if (driver && fHdmiCaps.valid && fHdmiCaps.scdcPresent) {
                    uint8_t scdcVer = 0u;
                    fScdcProbe.attempted = true;
                    if (rdna4dcn::scdcProbeLine(driver, line, &scdcVer)) {
                        fScdcProbe.readable    = true;
                        fScdcProbe.sinkVersion = scdcVer;
                    }
                }
                RDNA4LOG("primary-fb: read live HDMI DDC EDID (%zu B) on line=%u scdc=%u(ver=%u)",
                         got, line, fScdcProbe.readable ? 1u : 0u,
                         static_cast<unsigned>(fScdcProbe.sinkVersion));
                gotEdid = true;
                break;
            }
        }
    }

    IOFree(buf, rdna4edidmodes::BlockSize * rdna4edidmodes::MaxBlocks);
    return gotEdid;
}

void AMDGarnetPrimaryFramebuffer::decodeEdidCapsLocked() {
    fCtaCaps = rdna4edidmodes::CtaColorCaps{};
    fSinkMaxBpc = 8u;
    if (fEdidLen < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(fEdid)) return;

    fSinkMaxBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
    if (fEdidLen >= 256u) {
        rdna4edidmodes::parseCtaColorCaps(fEdid, fEdidLen, &fCtaCaps);
    }
    rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked,
                                       fHdrActive, fHdrMetaValid ? fHdrMeta.maxLuminance : 0u,
                                       fCtaCaps.maxLum);
    (void)rdna4hdmiauto::parse_hdmi_cta_caps(fEdid, fEdidLen, &fHdmiCaps);
    if (fDpDualMode.passiveDpPlus) {
        rdna4dppp::apply_dp_dual_mode_to_hdmi_caps(&fHdmiCaps, fDpDualMode);
    }
    const bool isDp = fActiveOutput.found ? fActiveOutput.isDp : fIsDp;
    if (!isDp && (fDpDualMode.forceDvi || (fHdmiCaps.valid && !fHdmiCaps.isHdmi))) {
        fHdmiPrior.transport = rdna4hdmi::HdmiTransport::DviTmds;
        fHdmiPrior.pixelEncoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
        syncFrlDigAtomicLocked();
    }
    const bool dpAdaptive = fDpcdCaps.valid && fDpcdCaps.msaTimingParIgnore;
    const bool dpAsSdp = dpAdaptive && fDpcdCaps.adaptiveSyncSdpSupported;
    (void)rdna4vrr::parseEdidVrrCaps(fEdid, fEdidLen, &fVrr.caps, dpAdaptive, dpAsSdp, isDp);
}

void AMDGarnetPrimaryFramebuffer::publishEdidProperty() {
    if (!fFbLock) return;
    uint8_t copy[sizeof(fEdid)] {};
    size_t len = 0u;
    IOLockLock(fFbLock);
    const bool isDp = fIsDp;
    if (fEdidLen >= rdna4edidmodes::BlockSize && fEdidLen <= sizeof(copy)) {
        memcpy(copy, fEdid, fEdidLen);
        len = fEdidLen;
    }
    IOLockUnlock(fFbLock);
    if (len >= rdna4edidmodes::BlockSize) {
        (void)rdna4edidmodes::promotePreferredBaseDtdChecksumInvariant(copy, len);
        for (size_t off = rdna4edidmodes::BlockSize; isDp && off + rdna4edidmodes::BlockSize <= len;
             off += rdna4edidmodes::BlockSize) {
            (void)rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(copy + off);
        }
        if (OSData *edidProp = OSData::withBytes(copy, static_cast<unsigned int>(len))) {
            setProperty("DDC,EDID", edidProp);
            edidProp->release();
        }
    }
}

void AMDGarnetPrimaryFramebuffer::publishTimingRangeProperty() {
    if (!fFbLock) return;

    IODisplayTimingRangeV2 tr {};
    bzero(&tr, sizeof(tr));
    rdna4_agdc_port_state agdcSnap {};
    bool publishRange = false;
    bool publishScaler = false;
    bool allowRotate = false;
    bool fullBar = true;
    uint32_t consoleW = 0u;
    uint32_t consoleH = 0u;

    IOLockLock(fFbLock);
    const bool isDp = fActiveOutput.found ? fActiveOutput.isDp : fIsDp;
    const uint8_t rawSinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
    const uint8_t sinkBpc = (isDp && fDpcdCaps.valid)
                                ? rdna4aux::pconEffectiveMaxBpc(fDpcdCaps, rawSinkBpc)
                                : rawSinkBpc;
    const bool canDpSwitch = fActiveOutput.found && fActiveOutput.isDp &&
                             fActiveOutput.auxValid && fDpcdCaps.valid;
    const bool allowOdm = canDpSwitch && rdna4dcn::odmCombineAllowed(/*modeRequired=*/true);
    const bool allow30 = allow30BitLocked();
    const bool allowHdr10 = fHdrAdvOn && fHdr10Gate && allow30;
    publishRange = fHdrAdvOn;
    publishScaler = desktopMetalBackedLocked() && fModes.allowScaledModes;
    allowRotate = publishScaler && fRotateAllowed;
    fullBar = rdna4fbprimary::isFullBarDisplayAperture(fBar0Size);
    consoleW = fModes.consoleWidth;
    consoleH = fModes.consoleHeight;

    uint64_t maxPclk = 600000000ULL;
    uint64_t maxBwBps = 17280000000ULL; // HBR2 4-lane DP default
    bool hdmiDscCap = false;
    const bool allowUhbr = uhbr_boot_arg_allowed();
    const bool allowDpDsc = dp_dsc_boot_arg_allowed();
    if (canDpSwitch) {
        maxPclk = rdna4modeset::maxSupportedPixelClockHz(
            fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz, true, allowDpDsc, allowOdm, allowUhbr);
    } else if (!isDp) {
        const bool allowHdmiFrl = fActiveOutput.found && !fActiveOutput.isDp &&
                                  rdna4dcn::hdmiFrlAllowedFor(fActiveOutput.dig);
        const bool allowHdmiY420 = rdna4dcn::hdmiY420LatchedOn();
        rdna4fbprimary::hdmiFrlTimingLimits(
            fHdmiCaps, fMaxDispClkKhz, fMaxDppClkKhz, allowHdmiFrl,
            /*allowDsc=*/allowHdmiFrl, /*allowDualDsc=*/allowOdm,
            &maxPclk, &maxBwBps, &hdmiDscCap, allowHdmiY420);
    }
    if (isDp && fDpcdCaps.valid) {
        const uint8_t r = rdna4modeset::effectiveMax8b10bRate(fDpcdCaps);
        const uint8_t l = rdna4aux::effectiveMaxLanes(fDpcdCaps);
        uint64_t kbps = rdna4aux::payloadKbps8b10b(r, l);
        const uint8_t uhbrMask = allowUhbr ? rdna4aux::validatedUhbrRatesMask(fDpcdCaps) : 0u;
        if (uhbrMask != 0u) {
            const uint8_t bestUhbr = (uhbrMask & rdna4aux::kUhbrRateBit20) ? rdna4aux::kDpLinkRateUhbr20
                                   : ((uhbrMask & rdna4aux::kUhbrRateBit13_5) ? rdna4aux::kDpLinkRateUhbr13_5
                                                                              : rdna4aux::kDpLinkRateUhbr10);
            const uint64_t uhbrKbps = rdna4aux::payloadKbps128b132b(bestUhbr, l);
            if (uhbrKbps > kbps) kbps = uhbrKbps;
        }
        if (kbps > 0ULL) maxBwBps = kbps * 1000ULL;
    }
    const uint8_t gatedColorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);
    const bool pconDscOk = !isDp || !fDpcdCaps.valid || rdna4aux::pconAllowsDsc(fDpcdCaps);
    const bool dpDscUsable =
        isDp && allowDpDsc && canDpSwitch && fDpcdCaps.valid && fDpcdCaps.dscSupported && pconDscOk &&
        rdna4modeset::validateDscSinkStatic(fDpcdCaps, 8u, 8u * 16u, nullptr, allowOdm);
    if (dpDscUsable || hdmiDscCap) {
        maxBwBps = rdna4fbprimary::effectiveMaxBandwidthBps(
            maxBwBps, maxPclk, /*dscEffective=*/true, sinkBpc, gatedColorCap);
    }
    const rdna4fbprimary::TimingRangeCaps caps =
        rdna4fbprimary::buildTimingRangeCaps(
            sinkBpc, gatedColorCap, fCtaCaps, maxPclk, maxBwBps, allowHdr10);

    // Build live primary display snapshot for GarnetAGDC (0x980 / 0x921 / 0x0941).
    rdna4edidmodes::DetailedTiming curTiming {};
    const bool haveCur = rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming);
    const uint8_t agdcColorCap = gatedColorCap;
    const uint8_t reportBpc = (fLinkBpc < agdcColorCap) ? fLinkBpc : agdcColorCap;
    const rdna4fbprimary::TimingColorInfo activeColor =
        rdna4fbprimary::timingColorInfoForBpc(reportBpc, fHdrActive);
    agdcSnap.valid             = 1u;
    agdcSnap.connected         = fDisplayConnected ? 1u : 0u;
    agdcSnap.is_dp             = isDp ? 1u : 0u;
    agdcSnap.has_aux           = (isDp && (!fActiveOutput.found || fActiveOutput.auxValid)) ? 1u : 0u;
    agdcSnap.has_ddc           = (!isDp || fEdidLen >= rdna4edidmodes::BlockSize) ? 1u : 0u;
    agdcSnap.mst_supported     = 0u;
    agdcSnap.dsc_supported     = ((isDp && fDpcdCaps.valid && fDpcdCaps.dscSupported) || hdmiDscCap) ? 1u : 0u;
    agdcSnap.dsc_active        = fDscOn ? 1u : 0u;
    agdcSnap.hdr_capable       = ((caps.supportedDynamicRangeModes & 0x0002u) != 0u) ? 1u : 0u;
    agdcSnap.hdr_active        = fHdrActive ? 1u : 0u;
    agdcSnap.sink_max_bpc      = sinkBpc;
    agdcSnap.active_bpc        = reportBpc;
    agdcSnap.trained_link_rate = isDp ? (fTrainedLinkRate ? fTrainedLinkRate
                                                          : (fDpcdCaps.valid ? fDpcdCaps.maxLinkRate : 0x14u))
                                      : 0u;
    agdcSnap.trained_lanes     = isDp ? (fTrainedLanes ? fTrainedLanes
                                                       : (fDpcdCaps.valid ? fDpcdCaps.maxLaneCount : 4u))
                                      : 0u;
    agdcSnap.h_positive         = (!haveCur || curTiming.hPositive) ? 1u : 0u;
    agdcSnap.v_positive         = (!haveCur || curTiming.vPositive) ? 1u : 0u;
    agdcSnap.pixel_encoding     = (!isDp && fHdmiPrior.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420)
                                      ? 0x0008u
                                      : activeColor.pixelEncoding;
    agdcSnap.bits_per_component = activeColor.bitsPerColorComponent;
    agdcSnap.colorimetry        = activeColor.colorimetry;
    agdcSnap.dynamic_range      = activeColor.dynamicRange;
    agdcSnap.dsc_bpp_x16        = fDscOn ? fDscBppX16 : 0u;
    agdcSnap.desktop_metal_backed = desktopMetalBackedLocked() ? 1u : 0u;
    agdcSnap.max_pipes          = rdna4det::kNumPipes;

    if (publishRange) {
        static_assert(sizeof(IODisplayTimingRangeV2) == 312u,
                      "IODisplayTimingRangeV2 size drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, charSizeHorizontalActive) == 0x60u,
                      "IODisplayTimingRangeV2 charSizeHorizontalActive offset drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, charSizeVerticalTotal) == 0x6du,
                      "IODisplayTimingRangeV2 charSizeVerticalTotal offset drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, minHorizontalSyncOffsetClocks) == 0x80u,
                      "IODisplayTimingRangeV2 minHorizontalSyncOffsetClocks offset drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, maxNumLinks) == 0xd0u,
                      "IODisplayTimingRangeV2 maxNumLinks offset drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, maxLink0PixelClock) == 0xd8u,
                      "IODisplayTimingRangeV2 maxLink0PixelClock offset drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, supportedColorimetryModes) == 0xe8u,
                      "IODisplayTimingRangeV2 supportedColorimetryModes offset drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, maxBandwidth) == 0xf0u,
                      "IODisplayTimingRangeV2 maxBandwidth offset drift");
        static_assert(__builtin_offsetof(IODisplayTimingRangeV2, dscMaxSlicePerLine) == 0x10cu,
                      "IODisplayTimingRangeV2 dscMaxSlicePerLine offset drift");

        const bool dpDscCap = isDp && allowDpDsc && fDpcdCaps.valid && fDpcdCaps.dscSupported && pconDscOk;
        const bool dscCap = dpDscCap || hdmiDscCap;
        const uint32_t dscSliceW = dpDscCap ? rdna4aux::dscMaxSliceWidthPx(fDpcdCaps.dscMaxSliceWidth)
                                            : (hdmiDscCap ? rdna4hdmifrl::kHdmiDscMaxSliceWidth : 0u);
        const bool dscBp = dpDscCap ? ((fDpcdCaps.dscBlockPred & 1u) != 0u) : hdmiDscCap;
        const bool vrrSupported = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;
        const uint8_t dscMaxSl =
            ((dpDscCap && allowOdm && (fDpcdCaps.dscSliceCap1 & (1u << 4)) != 0u) ||
             (hdmiDscCap && allowOdm && fHdmiCaps.dscMaxSlicesCode >= 4u)) ? 8u : 4u;
        const rdna4fbprimary::TimingRangeV2Spec s = rdna4fbprimary::buildTimingRangeV2Spec(
            caps, fModes.list.limits, dscCap, sinkBpc, gatedColorCap, dscSliceW, dscBp, vrrSupported,
            dscMaxSl);

        tr.version                        = s.version;
        tr.minPixelClock                  = s.minPixelClock;
        tr.maxPixelClock                  = s.maxPixelClock;
        tr.maxPixelError                  = s.maxPixelError;
        tr.supportedSyncFlags             = s.supportedSyncFlags;
        tr.supportedSignalLevels          = s.supportedSignalLevels;
        tr.supportedSignalConfigs         = s.supportedSignalConfigs;
        tr.minFrameRate                   = s.minFrameRate;
        tr.maxFrameRate                   = s.maxFrameRate;
        tr.minLineRate                    = s.minLineRate;
        tr.maxLineRate                    = s.maxLineRate;
        tr.maxHorizontalTotal             = s.maxHorizontalTotal;
        tr.maxVerticalTotal               = s.maxVerticalTotal;
        tr.charSizeHorizontalActive       = s.charSizeHorizontalActive;
        tr.charSizeHorizontalBlanking     = s.charSizeHorizontalBlanking;
        tr.charSizeHorizontalSyncOffset   = s.charSizeHorizontalSyncOffset;
        tr.charSizeHorizontalSyncPulse    = s.charSizeHorizontalSyncPulse;
        tr.charSizeVerticalActive         = s.charSizeVerticalActive;
        tr.charSizeVerticalBlanking       = s.charSizeVerticalBlanking;
        tr.charSizeVerticalSyncOffset     = s.charSizeVerticalSyncOffset;
        tr.charSizeVerticalSyncPulse      = s.charSizeVerticalSyncPulse;
        tr.charSizeHorizontalBorderLeft   = s.charSizeHorizontalBorderLeft;
        tr.charSizeHorizontalBorderRight  = s.charSizeHorizontalBorderRight;
        tr.charSizeVerticalBorderTop      = s.charSizeVerticalBorderTop;
        tr.charSizeVerticalBorderBottom   = s.charSizeVerticalBorderBottom;
        tr.charSizeHorizontalTotal        = s.charSizeHorizontalTotal;
        tr.charSizeVerticalTotal          = s.charSizeVerticalTotal;
        tr.minHorizontalActiveClocks      = s.minHorizontalActiveClocks;
        tr.maxHorizontalActiveClocks      = s.maxHorizontalActiveClocks;
        tr.minHorizontalBlankingClocks    = s.minHorizontalBlankingClocks;
        tr.maxHorizontalBlankingClocks    = s.maxHorizontalBlankingClocks;
        tr.minHorizontalSyncOffsetClocks  = s.minHorizontalSyncOffsetClocks;
        tr.maxHorizontalSyncOffsetClocks  = s.maxHorizontalSyncOffsetClocks;
        tr.minHorizontalPulseWidthClocks  = s.minHorizontalPulseWidthClocks;
        tr.maxHorizontalPulseWidthClocks  = s.maxHorizontalPulseWidthClocks;
        tr.minVerticalActiveClocks        = s.minVerticalActiveClocks;
        tr.maxVerticalActiveClocks        = s.maxVerticalActiveClocks;
        tr.minVerticalBlankingClocks      = s.minVerticalBlankingClocks;
        tr.maxVerticalBlankingClocks      = s.maxVerticalBlankingClocks;
        tr.minVerticalSyncOffsetClocks    = s.minVerticalSyncOffsetClocks;
        tr.maxVerticalSyncOffsetClocks    = s.maxVerticalSyncOffsetClocks;
        tr.minVerticalPulseWidthClocks    = s.minVerticalPulseWidthClocks;
        tr.maxVerticalPulseWidthClocks    = s.maxVerticalPulseWidthClocks;
        tr.minHorizontalBorderLeft        = s.minHorizontalBorderLeft;
        tr.maxHorizontalBorderLeft        = s.maxHorizontalBorderLeft;
        tr.minHorizontalBorderRight       = s.minHorizontalBorderRight;
        tr.maxHorizontalBorderRight       = s.maxHorizontalBorderRight;
        tr.minVerticalBorderTop           = s.minVerticalBorderTop;
        tr.maxVerticalBorderTop           = s.maxVerticalBorderTop;
        tr.minVerticalBorderBottom        = s.minVerticalBorderBottom;
        tr.maxVerticalBorderBottom        = s.maxVerticalBorderBottom;
        tr.maxNumLinks                    = s.maxNumLinks;
        tr.minLink0PixelClock             = s.minLink0PixelClock;
        tr.maxLink0PixelClock             = s.maxLink0PixelClock;
        tr.minLink1PixelClock             = s.minLink1PixelClock;
        tr.maxLink1PixelClock             = s.maxLink1PixelClock;
        tr.supportedPixelEncoding         = s.supportedPixelEncoding;
        tr.supportedBitsPerColorComponent = s.supportedBitsPerColorComponent;
        tr.supportedColorimetryModes      = s.supportedColorimetryModes;
        tr.supportedDynamicRangeModes     = s.supportedDynamicRangeModes;
        tr.maxBandwidth                   = s.maxBandwidth;
        tr.dscMinSliceHeight              = s.dscMinSliceHeight;
        tr.dscMaxSliceHeight              = s.dscMaxSliceHeight;
        tr.dscMinSliceWidth               = s.dscMinSliceWidth;
        tr.dscMaxSliceWidth               = s.dscMaxSliceWidth;
        tr.dscMinSlicePerLine             = s.dscMinSlicePerLine;
        tr.dscMaxSlicePerLine             = s.dscMaxSlicePerLine;
        tr.dscMinBPC                      = s.dscMinBPC;
        tr.dscMaxBPC                      = s.dscMaxBPC;
        tr.dscMinBPP                      = s.dscMinBPP;
        tr.dscMaxBPP                      = s.dscMaxBPP;
        tr.dscVBR                         = s.dscVBR;
        tr.dscBlockPredEnable             = s.dscBlockPredEnable;
    }
    IOLockUnlock(fFbLock);

    rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);

    if (!publishRange) {
        removeProperty(kIOFBTimingRangeKey);
    } else if (OSData *d = OSData::withBytes(&tr, static_cast<unsigned int>(sizeof(tr)))) {
        setProperty(kIOFBTimingRangeKey, d);
        d->release();
    }

    static_assert(sizeof(IODisplayScalerInformation) == 48u,
                  "IODisplayScalerInformation size drift");
    static_assert(__builtin_offsetof(IODisplayScalerInformation, scalerFeatures) == 0x10u,
                  "IODisplayScalerInformation scalerFeatures offset drift");
    static_assert(__builtin_offsetof(IODisplayScalerInformation, maxHorizontalPixels) == 0x14u,
                  "IODisplayScalerInformation maxHorizontalPixels offset drift");
    static_assert(__builtin_offsetof(IODisplayScalerInformation, maxVerticalPixels) == 0x18u,
                  "IODisplayScalerInformation maxVerticalPixels offset drift");
    uint32_t probeOpts = 0u;
    if (publishScaler) {
        IODisplayScalerInformation si {};
        bzero(&si, sizeof(si));
        const rdna4fbprimary::ScalerInfoSpec ss =
            rdna4fbprimary::buildScalerInfoSpec(fullBar, consoleW, consoleH, allowRotate);
        si.version             = ss.version;
        si.scalerFeatures      = ss.scalerFeatures;
        si.maxHorizontalPixels = ss.maxHorizontalPixels;
        si.maxVerticalPixels   = ss.maxVerticalPixels;
        if (OSData *sd = OSData::withBytes(&si, static_cast<unsigned int>(sizeof(si)))) {
            setProperty(kIOFBScalerInfoKey, sd);
            sd->release();
        }
        probeOpts = rdna4fbprimary::probe_options_for_scaler(true, ss.scalerFeatures);
    } else {
        removeProperty(kIOFBScalerInfoKey);
    }
    if (probeOpts != 0u) {
        setProperty("IOFBProbeOptions", static_cast<uint64_t>(probeOpts), 32);
    } else {
        removeProperty("IOFBProbeOptions");
    }
}

bool AMDGarnetPrimaryFramebuffer::hasDDCConnect(IOIndex connectIndex) {
    if (connectIndex != 0 || !fFbLock) return false;
    bool needProbe = false;
    bool ok = false;
    IOLockLock(fFbLock);
    ok = fDisplayConnected && fEdidLen >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(fEdid);
    needProbe = !ok && fPci != nullptr && (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u);
    IOLockUnlock(fFbLock);

    if (needProbe) {
        GarnetDriver *drv = retainOwnerDriver();
        bool probed = false;
        IOLockLock(fFbLock);
        if (fEdidLen < rdna4edidmodes::BlockSize && refreshLiveEdidLocked(drv)) {
            if (drv && (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u)) {
                queryClockCapsLocked(drv);
            }
            decodeEdidCapsLocked();
            rebuildModeTableLocked();
            fCurrentMode = static_cast<IODisplayModeID>(fModes.activeModeId);
            recordHwCommittedLocked();
            publishActiveModeDimsLocked();
            probed = true;
        }
        ok = fDisplayConnected && fEdidLen >= rdna4edidmodes::BlockSize && rdna4edidmodes::baseBlockValid(fEdid);
        IOLockUnlock(fFbLock);
        if (drv) drv->release();
        if (probed) {
            publishEdidProperty();
            publishTimingRangeProperty();
        }
    }
    return ok;
}

IOReturn AMDGarnetPrimaryFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                                   IOSelect blockType, IOOptionBits,
                                                   UInt8 *data, IOByteCount *length) {
    if (connectIndex != 0 || blockType != kIODDCBlockTypeEDID) {
        return kIOReturnUnsupported;
    }
    if (!data || !length || *length < rdna4edidmodes::BlockSize) {
        return kIOReturnBadArgument;
    }
    if (!fFbLock) return kIOReturnNotReady;

    uint8_t blk[rdna4edidmodes::BlockSize] {};
    IOLockLock(fFbLock);
    const bool ok = rdna4fbprimary::sliceDdcBlock(fEdid, fEdidLen, blockNumber, blk);
    const bool isDp = fIsDp;
    IOLockUnlock(fFbLock);
    if (!ok) return kIOReturnNotFound;
    // macOS offers variable refresh on DisplayPort only.
    if (isDp) (void)rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(blk);

    memcpy(data, blk, rdna4edidmodes::BlockSize);
    *length = rdna4edidmodes::BlockSize;
    return kIOReturnSuccess;
}
