// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFbCore.cpp: AMDGarnetPrimaryFramebuffer IOKit lifecycle, mode
// table publication, aperture/VRAM ranges, pixel formats, setDisplayMode,
// get/setAttribute, setDetailedTimings, setGammaTable/CLUT, privileged
// setProperties("Garnet,HdrMetaV1"), peer registration, and zero-fbLock
// GarnetDisplayDdc attach/detach + doI2CRequest forwarding.

#include "GarnetPrimaryFramebufferInternal.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/i386/boot.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/kauth.h>

#include "GarnetBootSequencer.hpp"
#include "amd/amdgpu_init.h"
#include "amd/amdgpu_log.h"
#include "amd/amdgpu_regs.h"
#include "amd/garnet_boot_watchdog_pure.h"
#include "amd/garnet_power_policy_pure.h"
#include "amd/native_disp.h"
#include "amd/native_s1c.h"
#include "dcn/agdc_service.hpp"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_cursor_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_multihead.h"
#include "dcn/dcn_display_pipe.h"

#if !GARNET_BOOTKC_LATEBIND
OSDefineMetaClassAndStructors(AMDGarnetPrimaryFramebuffer, IOFramebuffer)
#endif

namespace garnet_primary_fb_internal {

volatile uint32_t                gSystemTransitionsBlocked { 0u };
rdna4fbprimary::WsaaDeferMirror  gPrimaryWsaaDefer         {};
volatile uint32_t                gPrimaryConsoleDirty      { 0u };
using LateDisplayCallbackFn = void (*)(GarnetDriver *);
LateDisplayCallbackFn gLateDisplayCallback { nullptr };

void notify_late_display_available(GarnetDriver *drv) {
    LateDisplayCallbackFn cb = __atomic_load_n(&gLateDisplayCallback, __ATOMIC_ACQUIRE);
    if (cb && drv) cb(drv);
}

AMDGarnetPrimaryFramebuffer *retain_primary_fb() {
    return static_cast<AMDGarnetPrimaryFramebuffer *>(garnet_registry_primary_fb_retained());
}

AMDGarnetPrimaryFramebuffer *retain_primary_fb_for_driver(GarnetDriver *driver) {
    if (!driver || driver->pciRegistryId() == 0ull) return nullptr;
    return static_cast<AMDGarnetPrimaryFramebuffer *>(
        garnet_registry_primary_fb_for_pci_retained(driver->pciRegistryId()));
}

AMDGarnetPrimaryFramebuffer *retain_primary_fb_for_gpu(uint32_t gpuIdx) {
    return static_cast<AMDGarnetPrimaryFramebuffer *>(
        garnet_registry_primary_fb_for_index_retained(gpuIdx));
}

uint64_t fb_now_ns() {
    uint64_t t = 0ull, ns = 0ull;
    clock_get_uptime(&t);
    absolutetime_to_nanoseconds(t, &ns);
    return ns;
}

constexpr char kIOFBRedGammaScaleKey[] = "IOFBRedGammaScale";
constexpr char kIOFBGreenGammaScaleKey[] = "IOFBGreenGammaScale";
constexpr char kIOFBBlueGammaScaleKey[] = "IOFBBlueGammaScale";

const char *gammaScalePropertyKey(IOSelect attribute) {
    switch (attribute) {
    case kIOFBRedGammaScaleAttribute:
        return kIOFBRedGammaScaleKey;
    case kIOFBGreenGammaScaleAttribute:
        return kIOFBGreenGammaScaleKey;
    case kIOFBBlueGammaScaleAttribute:
        return kIOFBBlueGammaScaleKey;
    default:
        return nullptr;
    }
}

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

uint64_t compute_max_pixel_clock_hz(const rdna4aux::ActiveOutput &activeOut,
                                    const rdna4aux::DpcdCaps &dpcd,
                                    const rdna4hdmiauto::HdmiSinkCaps &hdmiCaps,
                                    uint32_t maxDispClkKhz, uint32_t maxDppClkKhz) {
    const bool canDpSwitch = activeOut.found && activeOut.isDp && activeOut.auxValid && dpcd.valid;
    const bool allowOdm = canDpSwitch && rdna4dcn::odmCombineAllowed(/*modeRequired=*/true);
    const bool allowUhbr = uhbr_boot_arg_allowed();
    const bool allowDpDsc = dp_dsc_boot_arg_allowed();
    uint64_t maxPclk = 600000000ULL;
    if (canDpSwitch) {
        maxPclk = rdna4modeset::maxSupportedPixelClockHz(
            dpcd, maxDispClkKhz, maxDppClkKhz, true, allowDpDsc, allowOdm, allowUhbr);
    } else if (activeOut.found && !activeOut.isDp) {
        const bool allowHdmiFrl = rdna4dcn::hdmiFrlAllowedFor(activeOut.dig);
        const bool allowHdmiY420 = rdna4dcn::hdmiY420LatchedOn();
        rdna4fbprimary::hdmiFrlTimingLimits(
            hdmiCaps, maxDispClkKhz, maxDppClkKhz, allowHdmiFrl,
            /*allowDsc=*/allowHdmiFrl, /*allowDualDsc=*/allowOdm,
            &maxPclk, nullptr, nullptr, allowHdmiY420);
    }
    return maxPclk;
}

static_assert(sizeof(IODetailedTimingInformationV2) == 160u,
              "IODetailedTimingInformationV2 size drift");
static_assert(__builtin_offsetof(IODetailedTimingInformationV2, dscSliceWidth) == 148u,
              "IODetailedTimingInformationV2 dscSliceWidth offset drift");
static_assert(__builtin_offsetof(IOFBDisplayModeDescription, timingInfo.detailedInfo.v2) == 44u,
              "IOFBDisplayModeDescription detailedInfo.v2 offset drift");

constexpr size_t kV2MaxStretchOff = 150u;
constexpr size_t kV2MaxShrinkOff  = 152u;
constexpr size_t kModeDescV2Off   = __builtin_offsetof(IOFBDisplayModeDescription, timingInfo.detailedInfo.v2);

rdna4fbprimary::DetailedTimingCandidate candidate_from_v2(const IODetailedTimingInformationV2 &v2) {
    rdna4fbprimary::DetailedTimingCandidate c {};
    c.modeId                    = v2.__reservedA[0];
    c.appleTimingId             = v2.__reservedA[1];
    c.horizontalScaledInset     = v2.horizontalScaledInset;
    c.verticalScaledInset       = v2.verticalScaledInset;
    c.scalerFlags               = v2.scalerFlags;
    c.horizontalScaled          = v2.horizontalScaled;
    c.verticalScaled            = v2.verticalScaled;
    c.signalConfig              = v2.signalConfig;
    c.signalLevels              = v2.signalLevels;
    c.pixelClockHz              = v2.pixelClock;
    c.minPixelClockHz           = v2.minPixelClock;
    c.maxPixelClockHz           = v2.maxPixelClock;
    c.hActive                   = v2.horizontalActive;
    c.hBlank                    = v2.horizontalBlanking;
    c.hSyncOffset               = v2.horizontalSyncOffset;
    c.hSyncWidth                = v2.horizontalSyncPulseWidth;
    c.vActive                   = v2.verticalActive;
    c.vBlank                    = v2.verticalBlanking;
    c.vSyncOffset               = v2.verticalSyncOffset;
    c.vSyncWidth                = v2.verticalSyncPulseWidth;
    c.hSyncConfig               = v2.horizontalSyncConfig;
    c.vSyncConfig               = v2.verticalSyncConfig;
    c.numLinks                  = v2.numLinks;
    c.verticalBlankingExtension = v2.verticalBlankingExtension;
    c.pixelEncoding             = v2.pixelEncoding;
    c.bitsPerColorComponent     = v2.bitsPerColorComponent;
    c.colorimetry               = v2.colorimetry;
    c.dynamicRange              = v2.dynamicRange;
    c.dscCompressedBitsPerPixel = v2.dscCompressedBitsPerPixel;
    c.dscSliceHeight            = v2.dscSliceHeight;
    c.dscSliceWidth             = v2.dscSliceWidth;
    // Portable across older MKSDK (__reservedB[5]) and macOS 26 SDK (verticalBlankingMax{Stretch,Shrink}PerFrame).
    const uint8_t *raw = reinterpret_cast<const uint8_t *>(&v2);
    memcpy(&c.vBlankMaxStretch, raw + kV2MaxStretchOff, sizeof(c.vBlankMaxStretch));
    memcpy(&c.vBlankMaxShrink, raw + kV2MaxShrinkOff, sizeof(c.vBlankMaxShrink));
    return c;
}

rdna4_agdc_port_state make_primary_agdc_state(bool displayConnected,
                                              const rdna4aux::ActiveOutput &activeOut,
                                              bool isDpFallback,
                                              const rdna4aux::DpcdCaps &dpcd,
                                              const rdna4edidmodes::CtaColorCaps &cta,
                                              const uint8_t *edid, size_t edidLen,
                                              uint8_t linkBpc, uint8_t linkBpcCap,
                                              bool allow30, bool hdrAdvOn, bool hdr10Gate,
                                              bool hdrActive, bool dscOn, uint16_t dscBppX16,
                                              uint8_t trainedLinkRate, uint8_t trainedLanes,
                                              const rdna4fbprimary::ModeTable &modes,
                                              IODisplayModeID currentMode,
                                              bool desktopMetalBacked) {
    rdna4_agdc_port_state ps {};
    const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(edid, edidLen);
    const bool isDp = activeOut.found ? activeOut.isDp : isDpFallback;
    const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, linkBpcCap);
    const uint8_t reportBpc = (linkBpc < colorCap) ? linkBpc : colorCap;
    const uint8_t effBpc = (sinkBpc < colorCap) ? sinkBpc : colorCap;
    const bool hdrCapable = hdrAdvOn && hdr10Gate && allow30 &&
                            rdna4fbprimary::ctaHdr10Supported(cta) && effBpc >= 10u;
    rdna4edidmodes::DetailedTiming curTiming {};
    const bool haveCur = rdna4fbprimary::modeForId(modes, currentMode, &curTiming);
    const rdna4fbprimary::TimingColorInfo activeColor =
        rdna4fbprimary::timingColorInfoForBpc(reportBpc, hdrActive);

    ps.valid              = 1u;
    ps.connected          = displayConnected ? 1u : 0u;
    ps.is_dp              = isDp ? 1u : 0u;
    ps.has_aux            = (isDp && (!activeOut.found || activeOut.auxValid)) ? 1u : 0u;
    ps.has_ddc            = (!isDp || edidLen >= rdna4edidmodes::BlockSize) ? 1u : 0u;
    ps.mst_supported      = 0u;
    ps.dsc_supported      = (isDp && dpcd.valid && dpcd.dscSupported) ? 1u : 0u;
    ps.dsc_active         = dscOn ? 1u : 0u;
    ps.hdr_capable        = hdrCapable ? 1u : 0u;
    ps.hdr_active         = hdrActive ? 1u : 0u;
    ps.sink_max_bpc       = sinkBpc;
    ps.active_bpc         = reportBpc;
    ps.trained_link_rate  = isDp ? (trainedLinkRate ? trainedLinkRate
                                                    : (dpcd.valid ? dpcd.maxLinkRate : 0x14u))
                                 : 0u;
    ps.trained_lanes      = isDp ? (trainedLanes ? trainedLanes
                                                 : (dpcd.valid ? dpcd.maxLaneCount : 4u))
                                 : 0u;
    ps.h_positive         = (!haveCur || curTiming.hPositive) ? 1u : 0u;
    ps.v_positive         = (!haveCur || curTiming.vPositive) ? 1u : 0u;
    ps.pixel_encoding     = activeColor.pixelEncoding;
    ps.bits_per_component = activeColor.bitsPerColorComponent;
    ps.colorimetry        = activeColor.colorimetry;
    ps.dynamic_range      = activeColor.dynamicRange;
    ps.dsc_bpp_x16        = dscOn ? dscBppX16 : 0u;
    ps.desktop_metal_backed = desktopMetalBacked ? 1u : 0u;
    ps.max_pipes          = rdna4det::kNumPipes;
    return ps;
}

} // namespace garnet_primary_fb_internal

using namespace garnet_primary_fb_internal;

GarnetDriver *AMDGarnetPrimaryFramebuffer::retainOwnerDriver() const {
    if (!fPci) return nullptr;
    const uint64_t regId = fPci->getRegistryEntryID()
                               ? fPci->getRegistryEntryID()
                               : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fPci));
    return static_cast<GarnetDriver *>(garnet_driver_for_pci_reg_id_retained(regId));
}

bool AMDGarnetPrimaryFramebuffer::canUpgradeLinkBpcLocked() const {
    return rdna4fbprimary::canUpgradeLinkBpc(
        fActiveOutput.found, fActiveOutput.isDp, fHdmiCaps.valid, fHdmiCaps.isHdmi);
}

bool AMDGarnetPrimaryFramebuffer::activeOutputIsDviLocked() const {
    const bool isDp = fActiveOutput.found ? fActiveOutput.isDp : fIsDp;
    const bool priorKnown = (fHdmiPrior.transport != rdna4hdmi::HdmiTransport::None);
    const bool priorIsDvi = (fHdmiPrior.transport == rdna4hdmi::HdmiTransport::DviTmds);
    const bool digIsDvi = fActiveOutput.found &&
                          (fActiveOutput.digMode == rdna4dpms::kDigModeDviTmds);
    return rdna4fbprimary::output_is_dvi_tmds(
        isDp, priorKnown, priorIsDvi, digIsDvi,
        fDpDualMode.forceDvi, fHdmiCaps.valid, fHdmiCaps.isHdmi);
}

bool AMDGarnetPrimaryFramebuffer::activeOutputIsRgbLocked() const {
    const bool isDp = fActiveOutput.found ? fActiveOutput.isDp : fIsDp;
    const bool y420 = (fHdmiPrior.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
    return rdna4fbprimary::output_is_rgb(isDp, y420);
}

static_assert(rdna4fbprimary::kDesktopMetalMinStage == static_cast<uint32_t>(amdgpu::BringupStage::ComputeDispatch),
              "kDesktopMetalMinStage must match BringupStage::ComputeDispatch");

bool AMDGarnetPrimaryFramebuffer::desktopMetalBackedLocked() const {
    rdna4fbprimary::DesktopMetalGateIn gate = fDesktopMetalGate;
    gate.accelUnavailable = fAccelUnavailable || garnet_boot_accel_unavailable() || amdgpu::n1c_hung();
    return rdna4fbprimary::desktop_metal_accel_allowed(gate);
}

namespace {

// Treat DisplayPipe as permanently disarmed only when adopted, disarmed, and NOT
// in bounded WindowServer respawn soft-disarm (ws_rearm_pending). Re-checking
// is_armed() after ws_rearm_pending()==false closes the init_fb_flow re-arm race
// where armed transitions 0->1 just before ws_rearm_pending clears 1->0.
bool runtime_disp_permanently_disarmed(bool runtimeHung) {
    if (runtimeHung || !rdna4disp_pipe_adopted()) return false;
    if (rdna4disp_is_armed()) return false;
    if (rdna4disp_ws_rearm_pending()) return false;
    return !rdna4disp_is_armed();
}

} // namespace

void AMDGarnetPrimaryFramebuffer::syncAccelUnavailableLocked() {
    const bool runtimeHung = amdgpu::n1c_hung();
    const bool runtimeDispDisarm = runtime_disp_permanently_disarmed(runtimeHung);
    rdna4fbprimary::AccelLatchState st { fAccelUnavailable, fAccelRuntimeDegraded };
    const bool changed = rdna4fbprimary::sync_accel_latch(
        &st, garnet_boot_accel_unavailable(), runtimeHung, runtimeDispDisarm);
    fAccelUnavailable = st.unavailable;
    fAccelRuntimeDegraded = st.runtimeDegraded;
    if (!changed) {
        return;
    }
    if (fAccelUnavailable) {
        if (runtimeHung || !fHdrMetaValid) {
            fHdrRequested = false;
        }
    } else {
        fAccelUnavailNotified = false;
    }
    if (rdna4fbprimary::desktop_metal_accel_allowed(fDesktopMetalGate)) {
        rebuildModeTableLocked();
        clampModesAfterRebuildLocked();
        if (fCurrentDepth != 0 && !allow30BitLocked()) {
            fCurrentDepth = 0;
        }
        publishActiveModeDimsLocked();
    }
}

bool AMDGarnetPrimaryFramebuffer::allow30BitLocked() const {
    if (!desktopMetalBackedLocked()) return false;
    const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
    const uint8_t effLinkBpc =
        rdna4fbprimary::effective30BitLinkBpc(canUpgradeLinkBpcLocked(), fLinkBpc, fLinkBpcCap);
    return rdna4fbprimary::fb30_allowed(fAllow30Bit, sinkBpc, effLinkBpc);
}

void AMDGarnetPrimaryFramebuffer::clearConsoleVram(uint32_t bytes) {
    if (!fConsolePhys || !fConsoleLen || bytes == 0u) return;
    const uint64_t len = (static_cast<uint64_t>(bytes) < fConsoleLen)
                             ? static_cast<uint64_t>(bytes)
                             : fConsoleLen;
    IODeviceMemory *mem = IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(fConsolePhys),
                                                    static_cast<IOPhysicalLength>(len));
    if (!mem) return;
    IOMemoryMap *map = mem->map(kIOMapWriteCombineCache);
    if (!map) map = mem->map();
    const uint64_t activePlaneBytes =
        (fConsoleRow != 0u && fConsoleH != 0u)
            ? static_cast<uint64_t>(fConsoleRow) * static_cast<uint64_t>(fConsoleH)
            : fConsoleLen;
    const bool fullClear = (len >= activePlaneBytes || len >= fConsoleLen);
    if (fullClear && __atomic_load_n(&fGpuIndex, __ATOMIC_ACQUIRE) != 0xFFFFFFFFu) {
        __atomic_store_n(&gPrimaryConsoleDirty, 0u, __ATOMIC_RELEASE);
    }
    bool cleared = false;
    if (map && map->getVirtualAddress() && map->getLength() >= len) {
        bzero(reinterpret_cast<void *>(map->getVirtualAddress()), static_cast<size_t>(len));
        amdgpu::storeFence();
        cleared = true;
    }
    if (map) map->release();
    mem->release();
    if (GarnetDriver *drv = retainOwnerDriver()) {
        if (auto *dev = drv->deviceContext()) {
            amdgpu::amdgpu_hdp_flush(*dev);
        }
        drv->release();
    }
    if (cleared && fullClear) {
        fConsoleClean = true;
    }
}

bool AMDGarnetPrimaryFramebuffer::isConsoleCleanLocked() const {
    if (!fConsoleClean) return false;
    if (__atomic_load_n(&fGpuIndex, __ATOMIC_ACQUIRE) != 0xFFFFFFFFu &&
        __atomic_load_n(&gPrimaryConsoleDirty, __ATOMIC_ACQUIRE) != 0u) {
        return false;
    }
    return true;
}

void AMDGarnetPrimaryFramebuffer::markConsoleDirtyLocked() {
    fConsoleClean = false;
    if (__atomic_load_n(&fGpuIndex, __ATOMIC_ACQUIRE) != 0xFFFFFFFFu) {
        __atomic_store_n(&gPrimaryConsoleDirty, 1u, __ATOMIC_RELEASE);
    }
}

void AMDGarnetPrimaryFramebuffer::publishAttrTelemetry() {
    if (!fFbLock) return;
    char buf[768] {};
    IOLockLock(fFbLock);
    rdna4fbprimary::formatFbAttrSeen(fTelem, buf, sizeof(buf));
    IOLockUnlock(fFbLock);
    setProperty("Garnet,FbAttrSeen", buf);
}

bool AMDGarnetPrimaryFramebuffer::readRegistryTransformUnlocked(uint32_t *outTransform) {
    if (!outTransform) return false;
    OSObject *obj = copyProperty("IOFBTransform");
    if (!obj) return false;
    OSNumber *num = OSDynamicCast(OSNumber, obj);
    uint32_t norm = rdna4fbprimary::kRotate0;
    const bool ok = num && rdna4fbprimary::normalize_iofb_transform_checked(
                               num->unsigned32BitValue(), &norm);
    obj->release();
    if (!ok) return false;
    *outTransform = norm;
    return true;
}

// ---- IOKit lifecycle -------------------------------------------------------
IOService *AMDGarnetPrimaryFramebuffer::probe(IOService *provider, SInt32 *score) {
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    if (!garnet_probe_admit_pci(pci, "AMDGarnetPrimaryFramebuffer::probe")) {
        return nullptr;
    }
    if (score) *score = 200000;
    return this;
}

bool AMDGarnetPrimaryFramebuffer::start(IOService *provider) {
    fPci = OSDynamicCast(IOPCIDevice, provider);
    if (!fPci) return false;

    // Arm NVRAM boot watchdog and hard boot-hang deadline before entering IOGraphicsFamily.
    if (!garnet_arm_boot_watchdog_once(this)) {
        RDNA4LOG("primary-fb: parked by boot watchdog before IOFramebuffer::start");
        return false;
    }
    garnet_boot_deadline_arm(kBootPhaseFbStart);

    fFbLock     = IOLockAlloc();
    fVblLock    = IOLockAlloc();
    fHpdLock    = IOLockAlloc();
    fCursorLock = IOLockAlloc();
    if (!fFbLock || !fVblLock || !fHpdLock || !fCursorLock) {
        garnet_boot_deadline_disarm();
        return false;
    }

    fPowerState = 2u;
    fConnPower  = 1u;
    fDpmsBlanked = false;
    __atomic_store_n(&fDpmsBlankedAtomic, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fSystemSleeping, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&fStopping, 0u, __ATOMIC_RELEASE);
    fPmRegistered = false;

    uint32_t arg = 1u;
    fDpmsAllowed = rdna4dpms::boot_arg_enabled(
        PE_parse_boot_argn("garnet-dpms", &arg, sizeof(arg)), arg);
    arg = 1u;
    fWakeRetryAllowed = rdna4dpms::boot_arg_enabled(
        PE_parse_boot_argn("garnet-wake-retry", &arg, sizeof(arg)), arg);
    arg = 1u;
    fAllow30Bit = rdna4fbprimary::fb30_enabled(
        PE_parse_boot_argn("garnet-fb30", &arg, sizeof(arg)), arg);
    {
        static constexpr char kSafeModeBootArg[] = "-x";
        uint32_t safeArg = 0u, metalArg = 1u, auxArg = 1u, dispArg = 1u, wsArg = 1u;
        uint32_t stageArg = rdna4fbprimary::kDesktopMetalMinStage, nativeArg = 1u;
        fDesktopMetalGate = {};
        fDesktopMetalGate.safeMode               = PE_parse_boot_argn(kSafeModeBootArg, &safeArg, sizeof(safeArg));
        fDesktopMetalGate.garnetMetalPresent     = PE_parse_boot_argn("garnet-metal", &metalArg, sizeof(metalArg));
        fDesktopMetalGate.garnetMetalVal         = metalArg;
        fDesktopMetalGate.garnetAuxPresent       = PE_parse_boot_argn("garnet-aux", &auxArg, sizeof(auxArg));
        fDesktopMetalGate.garnetAuxVal           = auxArg;
        fDesktopMetalGate.garnetMetalDispPresent = PE_parse_boot_argn("garnet-metal-disp", &dispArg, sizeof(dispArg));
        fDesktopMetalGate.garnetMetalDispVal     = dispArg;
        fDesktopMetalGate.garnetMetalWsPresent   = PE_parse_boot_argn("garnet-metal-ws", &wsArg, sizeof(wsArg));
        fDesktopMetalGate.garnetMetalWsVal       = wsArg;
        fDesktopMetalGate.garnetStagePresent     = PE_parse_boot_argn("garnet-stage", &stageArg, sizeof(stageArg));
        fDesktopMetalGate.garnetStageVal         = stageArg;
        fDesktopMetalGate.garnetNativePresent    = PE_parse_boot_argn("garnet-native", &nativeArg, sizeof(nativeArg));
        fDesktopMetalGate.garnetNativeVal        = nativeArg;
        fDesktopMetalGate.accelUnavailable       = false;
        fAccelUnavailable                        = garnet_boot_accel_unavailable();
        fAccelUnavailNotified                    = fAccelUnavailable;
        if (!desktopMetalBackedLocked()) {
            RDNA4LOG("primary-fb: desktop Metal acceleration disabled/unavailable "
                     "(safe=%u metal=%u/%u aux=%u/%u disp=%u/%u ws=%u/%u stage=%u/%u native=%u/%u bootUnavail=%u); "
                     "gating 30-bit FB, scaled HiDPI, and accelerator-backed mode flag off",
                     fDesktopMetalGate.safeMode ? 1u : 0u,
                     fDesktopMetalGate.garnetMetalPresent ? 1u : 0u, fDesktopMetalGate.garnetMetalVal,
                     fDesktopMetalGate.garnetAuxPresent ? 1u : 0u, fDesktopMetalGate.garnetAuxVal,
                     fDesktopMetalGate.garnetMetalDispPresent ? 1u : 0u, fDesktopMetalGate.garnetMetalDispVal,
                     fDesktopMetalGate.garnetMetalWsPresent ? 1u : 0u, fDesktopMetalGate.garnetMetalWsVal,
                     fDesktopMetalGate.garnetStagePresent ? 1u : 0u, fDesktopMetalGate.garnetStageVal,
                     fDesktopMetalGate.garnetNativePresent ? 1u : 0u, fDesktopMetalGate.garnetNativeVal,
                     fAccelUnavailable ? 1u : 0u);
        }
    }
    arg = 1u;
    fHdrAdvOn = rdna4fbprimary::hdradv_enabled(
        PE_parse_boot_argn("garnet-hdradv", &arg, sizeof(arg)), arg);
    arg = 1u;
    fHdr10Gate = rdna4fbprimary::hdr10_enabled(
        PE_parse_boot_argn("garnet-hdr10", &arg, sizeof(arg)), arg);
    arg = 10u;
    fLinkBpcCap = rdna4fbprimary::link_bpc_cap(
        PE_parse_boot_argn("garnet-linkbpc", &arg, sizeof(arg)), arg);
    arg = 0u;
    fAudio.gateEnabled = rdna4audio::boot_arg_enabled(
        PE_parse_boot_argn("garnet-audio", &arg, sizeof(arg)), arg);
    arg = 1u;
    const bool vrrArgPresent = PE_parse_boot_argn("garnet-vrr", &arg, sizeof(arg));
    fVrr.gateEnabled = rdna4vrr::boot_arg_enabled(vrrArgPresent, arg);
    fVrr.forceArm    = rdna4vrr::boot_arg_force_arm(vrrArgPresent, arg);
    fVrrAttrEnabled  = false;
    fVrrModeEnabled  = false;
    arg = 1u;
    fRotateAllowed = rdna4fbprimary::rotate_boot_arg_enabled(
        PE_parse_boot_argn("garnet-rotate", &arg, sizeof(arg)), arg);
    fTransform = rdna4fbprimary::kRotate0;
    __atomic_store_n(&fTransformAtomic, rdna4fbprimary::kRotate0, __ATOMIC_RELEASE);

    arg = 1u;
    fDet0Allowed = rdna4pwr::det0_expand_enabled(
        PE_parse_boot_argn("garnet-det0", &arg, sizeof(arg)), arg);
    arg = 0u;
    fUclkForcePin = rdna4pwr::uclk_force_pin(
        PE_parse_boot_argn("garnet-uclk-pin", &arg, sizeof(arg)), arg);
    arg = 1u;
    fFams2Allowed = rdna4pwr::fams2_enabled(
        PE_parse_boot_argn("garnet-fams2", &arg, sizeof(arg)), arg);
    uint32_t subvpArg = 0u, subvpStageArg = 0u, mallArg = 1u;
    const bool subvpPresent      = PE_parse_boot_argn("garnet-subvp", &subvpArg, sizeof(subvpArg));
    const bool subvpStagePresent = PE_parse_boot_argn("garnet-subvp-stage", &subvpStageArg, sizeof(subvpStageArg));
    const bool mallPresent       = PE_parse_boot_argn("garnet-mall", &mallArg, sizeof(mallArg));
    fSubvpStage  = rdna4pwr::subvp_stage(subvpPresent, subvpArg, subvpStagePresent, subvpStageArg,
                                         mallPresent, mallArg);
    fMallAllowed = (fSubvpStage != rdna4pwr::SubvpStage::kOff);

    arg = 1u;
    fHpdRecoverAllowed = rdna4hpd::boot_arg_enabled(
        PE_parse_boot_argn("garnet-hpd-recover", &arg, sizeof(arg)), arg);

    fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
    fHdrMetaValid = false;
    fHdrRequested = false;
    fHdrActive = false;
    fHdrPayloadDirty = false;
    rdna4dcn::hdrRefWhiteInitBootArgs();
    __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
    fConsoleClean = false;
    fHdmiPrior = rdna4hdmi::HdmiPriorLink {};
    syncFrlDigAtomicLocked();
    fDet0Expanded = false;
    fUclkFloor = UclkFloor::Unmanaged;
    fUclkPinned = false;
    fUclkUnpinTripped = false;
    fModeGeneration = 0ull;
    __atomic_store_n(&fFams2Live, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&fSubvpActive, 0u, __ATOMIC_SEQ_CST);

    if (!captureBootConsole()) {
        RDNA4LOG("primary-fb: boot console capture failed");
        garnet_boot_deadline_disarm();
        return false;
    }

    // Probe live hardware EDID first (falling back to provider EDID) before super::start()
    // so IOGraphicsFamily / WindowServer see the complete mode table from boot.
    GarnetDriver *earlyDrv = retainOwnerDriver();
    IOLockLock(fFbLock);
    const bool liveOk = refreshLiveEdidLocked(earlyDrv);
    if (earlyDrv) {
        queryClockCapsLocked(earlyDrv);
    }
    if (!liveOk) {
        (void)loadProviderEdidLocked();
    }
    decodeEdidCapsLocked();
    rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected, false, 0u, fCtaCaps.maxLum);
    __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
    rebuildModeTableLocked();
    fCurrentMode              = static_cast<IODisplayModeID>(fModes.activeModeId);
    fCurrentDepth             = 0;
    fWsaaState                = rdna4fbprimary::kWsaaUnaccelerated;
    __atomic_store_n(&fWsaaDeferAtomic, 0u, __ATOMIC_RELEASE);
    fWsaaTransactional        = false;
    fWsaaDeferredModePending  = false;
    fWsaaDeferredGammaPending = false;
    recordHwCommittedLocked();
    publishActiveModeDimsLocked();
    IOLockUnlock(fFbLock);

    // Guard against dual-RDNA4 GPU split-brain: if GarnetDriver already claimed
    // a different IOPCIDevice, decline binding the secondary GPU as primary FB.
    if (IOService *activePci = garnet_driver_pci(); activePci && activePci != fPci) {
        if (earlyDrv) earlyDrv->release();
        RDNA4LOG("primary-fb: declining secondary RDNA4 GPU (GarnetDriver owns a different PCI device)");
        garnet_boot_deadline_disarm();
        return false;
    }

    const uint64_t pciRegId = fPci->getRegistryEntryID()
                                  ? fPci->getRegistryEntryID()
                                  : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fPci));
    uint32_t claimedGpuIdx = 0xFFFFFFFFu;
    if (!garnet_registry_claim_primary_fb(pciRegId, this, &claimedGpuIdx)) {
        if (earlyDrv) earlyDrv->release();
        RDNA4LOG("primary-fb: declining RDNA4 GPU framebuffer (registry full or duplicate regId=%#llx)",
                 static_cast<unsigned long long>(pciRegId));
        garnet_boot_deadline_disarm();
        return false;
    }
    __atomic_store_n(&fGpuIndex, claimedGpuIdx, __ATOMIC_RELEASE);
    setWsaaDeferAtomic(false);

    publishEdidProperty();
    publishTimingRangeProperty();
    setProperty("Garnet,HdrRefWhiteNits",
                static_cast<uint64_t>(rdna4dcn::hdrRefWhiteEffectiveNits(0u)), 32u);
    // IOFramebuffer::start() reads these before the first setGammaTable().
    // CoreDisplay also probes the per-channel gamma-scale properties when it
    // rebuilds a display; extGetAttribute() returns kIOReturnNotReadable when
    // they are absent, leaving the recreated plane without gamma capabilities.
    const rdna4fbprimary::GammaPublication gamma = rdna4fbprimary::gammaPublication();
    setProperty(kIOFBGammaWidthKey, static_cast<uint64_t>(gamma.dataWidthBits), 32);
    setProperty(kIOFBGammaCountKey, static_cast<uint64_t>(gamma.entryCount), 32);
    setProperty("IOFBGammaHeaderSize", static_cast<uint64_t>(gamma.headerBytes), 32);
    setProperty(kIOFBRedGammaScaleKey, static_cast<uint64_t>(gamma.scaleOneQ16), 32);
    setProperty(kIOFBGreenGammaScaleKey, static_cast<uint64_t>(gamma.scaleOneQ16), 32);
    setProperty(kIOFBBlueGammaScaleKey, static_cast<uint64_t>(gamma.scaleOneQ16), 32);
    // Publish IOFBDependentID/Index before IOFramebuffer::start() so IOGraphicsFamily
    // groups primary (index 0) and persistent secondary framebuffers (1..N)
    // under one IOFBController for CoreDisplay cold boot and runtime hotplug.
    setProperty("IOFBDependentID", pciRegId, 64);
    setProperty("IOFBDependentIndex", static_cast<uint64_t>(0u), 32);
    setProperty("IOFBTransform", static_cast<uint64_t>(fTransform), 32);
    setProperty("Garnet,RotationDeg", static_cast<uint64_t>(rdna4fbprimary::rotate_degrees(fTransform)), 32);
    // Publish "AAPL,boot-display" before IOFramebuffer::start() when we own the active UEFI GOP
    // boot console so IOFramebuffer::initFB() preserves the boot framebuffer without clearing VRAM.
    if (rdna4fbprimary::should_publish_boot_display(fOwnsBootConsole, fConsolePhys)) {
        if (OSData *bootDisp = OSData::withCapacity(0)) {
            setProperty("AAPL,boot-display", bootDisp);
            bootDisp->release();
        }
    }
    refreshPmBootPropertiesUnlocked(/*publishBootHandoff=*/true);
    // Arm the hardware cursor slot BEFORE super::start() so IOGraphicsFamily / WindowServer
    // see kIOHardwareCursorAttribute == 1 on initial probe (never falling back to SW cursor).
    (void)initCursorSlot(earlyDrv);
    if (earlyDrv) earlyDrv->release();
    if (!fbSuperStart(this, provider)) {
        setWsaaDeferAtomic(false);
        garnet_registry_release_primary_fb(this);
        __atomic_store_n(&fGpuIndex, 0xFFFFFFFFu, __ATOMIC_RELEASE);
        garnet_boot_deadline_disarm();
        return false;
    }

    setProperty("Garnet,GpuIndex", static_cast<uint64_t>(fGpuIndex), 32);
    if (GarnetDriver *drv = retainOwnerDriver()) {
        onDriverReady(drv);
        drv->release();
    }

    garnet_boot_deadline_disarm();
    RDNA4LOG("primary-fb: started console %ux%u (rowBytes=%u, modes=%zu, edid=%zuB, phys=%#llx, gpu=%u)",
             fConsoleW, fConsoleH, fConsoleRow, fModes.list.count, fEdidLen,
             static_cast<unsigned long long>(fConsolePhys), fGpuIndex);
    return true;
}

void AMDGarnetPrimaryFramebuffer::stop(IOService *provider) {
    __atomic_store_n(&fStopping, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&fFrlDigAtomic, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    setWsaaDeferAtomic(false);

    // Detach GarnetDisplayDdc and tear down primary HDCP BEFORE locking fFbLock or tearing down hardware.
    garnet::dcn::sharedDisplayHdcpController().unbindHead(0u);
    detachDdcUnlocked();

    if (fFbLock) {
        IOLockLock(fFbLock);
        resetWsaaDeferStateLocked();
        IOLockUnlock(fFbLock);
    } else {
        setWsaaDeferAtomic(false);
    }

    if (GarnetDriver *drv = retainOwnerDriver()) {
        const bool mmioOk = drv->mmioAccessibleForShutdown();
        if (mmioOk && fFbLock) {
            IOLockLock(fFbLock);
            teardownAudioAndVrrLocked(drv, "stop");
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

    fbSuperStop(this, provider);
}

void AMDGarnetPrimaryFramebuffer::free(void) {
    setWsaaDeferAtomic(false);
    garnet_registry_release_primary_fb(this);
    __atomic_store_n(&fGpuIndex, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    if (fCursorLock) { IOLockFree(fCursorLock); fCursorLock = nullptr; }
    if (fHpdLock)    { IOLockFree(fHpdLock);    fHpdLock    = nullptr; }
    if (fVblLock)    { IOLockFree(fVblLock);    fVblLock    = nullptr; }
    if (fFbLock)     { IOLockFree(fFbLock);     fFbLock     = nullptr; }
    fbSuperFree(this);
}

bool AMDGarnetPrimaryFramebuffer::captureBootConsole() {
    if (!fPci) return false;
    IODeviceMemory *bar0 = fPci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar0) return false;
    fBar0Phys = bar0->getPhysicalAddress();
    fBar0Size = bar0->getLength();

    const PE_Video &v = PE_state.video;
    const rdna4fbprimary::BootConsolePlan plan = rdna4fbprimary::planBootConsole(
        fBar0Phys, fBar0Size,
        static_cast<uint64_t>(v.v_baseAddr),
        static_cast<uint32_t>(v.v_width),
        static_cast<uint32_t>(v.v_height),
        static_cast<uint32_t>(v.v_rowBytes));
    if (!plan.valid) return false;

    fOwnsBootConsole = plan.ownsBootConsole;
    fConsolePhys     = plan.consolePhys;
    fConsoleLen      = plan.consoleLen;
    fConsoleW        = plan.width;
    fConsoleH        = plan.height;
    fConsoleRow      = plan.rowBytes;
    fConsoleDepth    = 32u;
    if (!fOwnsBootConsole) {
        RDNA4LOG("primary-fb: non-console GPU fallback aperture [%#llx +%#llx) (%ux%u, bar0=%#llx)",
                 static_cast<unsigned long long>(fConsolePhys),
                 static_cast<unsigned long long>(fConsoleLen),
                 fConsoleW, fConsoleH,
                 static_cast<unsigned long long>(fBar0Size));
    }
    return fConsolePhys != 0ull && fConsoleLen >= 4096ull;
}

IOReturn AMDGarnetPrimaryFramebuffer::enableController(void) {
    if (!fFbLock) return kIOReturnNotReady;

    initForPM();
    setupVblAndHpdTimers();

    GarnetDriver *drv = retainOwnerDriver();
    IOLockLock(fFbLock);
    fControllerUp = true;
    if (drv && fDriverReady) {
        // Re-evaluate UCLK policy now that fUclkTimer exists (onDriverReady may have run in start()).
        updateUclkPolicyLocked(drv);
    }
    IOLockUnlock(fFbLock);
    if (drv) {
        syncUclkWatchdog();
        drv->release();
    }
    rdna4dcn::vblInvalidateOtg(activeOtg());

    RDNA4LOG("primary-fb: enableController ready (%ux%u mode=%d edid=%zu)",
             fConsoleW, fConsoleH, static_cast<int>(fCurrentMode), fEdidLen);
    return kIOReturnSuccess;
}

bool AMDGarnetPrimaryFramebuffer::isConsoleDevice(void) {
    return fOwnsBootConsole && fConsolePhys != 0ull && fConsoleLen != 0ull;
}

void AMDGarnetPrimaryFramebuffer::rebuildModeTableLocked() {
    const bool canDpSwitch = fActiveOutput.found && fActiveOutput.isDp &&
                             fActiveOutput.auxValid && fDpcdCaps.valid;
    const bool canHdmiSwitch = fActiveOutput.found && !fActiveOutput.isDp;
    uint32_t synthArg = 1u;
    const bool synth = rdna4fbprimary::mode_table_synth_enabled(
        rdna4fbprimary::synth_modes_enabled(
            PE_parse_boot_argn("garnet-synth-modes", &synthArg, sizeof(synthArg)), synthArg),
        canDpSwitch, canHdmiSwitch);

    const uint64_t maxPixClkHz = compute_max_pixel_clock_hz(
        fActiveOutput, fDpcdCaps, fHdmiCaps, fMaxDispClkKhz, fMaxDppClkKhz);

    uint32_t sameSizeArg = 0u;
    const bool forceSameSize =
        PE_parse_boot_argn("garnet-same-size", &sameSizeArg, sizeof(sameSizeArg)) && sameSizeArg != 0u;
    // Allow physical resolution switches on DP and HDMI whenever the surface fits fConsoleLen;
    // keep explicit garnet-same-size=1 locked to the boot console dimensions.
    const bool sameSizeOnly = rdna4fbprimary::mode_table_same_size_only(
        forceSameSize, canDpSwitch, canHdmiSwitch);
    const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
    const bool allow30 = allow30BitLocked();
    const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);
    const uint8_t effLinkBpc =
        rdna4fbprimary::effective30BitLinkBpc(canUpgradeLinkBpcLocked(), fLinkBpc, colorCap);
    const bool allowBuiltinHdr10 = rdna4fbprimary::allowBuiltinHdr10ForCaps(
        fHdrAdvOn, fHdr10Gate, allow30, fCtaCaps, sinkBpc, effLinkBpc);
    uint32_t scalerArg = 1u;
    const bool allowScaledModes = desktopMetalBackedLocked() && rdna4fbprimary::scaler_enabled(
        PE_parse_boot_argn("garnet-scaler", &scalerArg, sizeof(scalerArg)), scalerArg);
    rdna4fbprimary::buildModeTable(
        fEdidLen >= rdna4edidmodes::BlockSize ? fEdid : nullptr,
        fEdidLen,
        fConsoleW, fConsoleH, fConsoleRow,
        &fModes,
        maxPixClkHz,
        sameSizeOnly,
        /*synthesizeRefreshSteps=*/synth,
        /*capToFramebuffer=*/true,
        /*maxApertureBytes=*/fConsoleLen,
        allowBuiltinHdr10,
        allowScaledModes);

    rdna4edidmodes::DetailedTiming act {};
    if (rdna4fbprimary::modeForId(fModes, static_cast<IODisplayModeID>(fModes.activeModeId), &act)) {
        const uint32_t pclkKhz = static_cast<uint32_t>((act.pixelClockHz + 500ull) / 1000ull);
        __atomic_store_n(&fActivePixClkKhz, pclkKhz, __ATOMIC_RELEASE);
        const uint32_t mhz = act.refreshMilliHz();
        if (mhz > 0u) {
            uint32_t period = static_cast<uint32_t>(1000000000ull / static_cast<uint64_t>(mhz));
            if (period < 2000u) period = 2000u;
            if (period > 50000u) period = 50000u;
            __atomic_store_n(&fVblPeriodUs, period, __ATOMIC_RELEASE);
        }
    }
}

void AMDGarnetPrimaryFramebuffer::clampModesAfterRebuildLocked() {
    rdna4edidmodes::DetailedTiming tmp {};
    if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &tmp)) {
        fCurrentMode = static_cast<IODisplayModeID>(fModes.activeModeId);
    }
    if (!rdna4fbprimary::modeForId(fModes, fHwCommittedMode, &tmp)) {
        fHwCommittedMode = static_cast<IODisplayModeID>(fModes.activeModeId);
    }
}

void AMDGarnetPrimaryFramebuffer::publishActiveModeDimsLocked(IODisplayModeID modeId) {
    uint32_t timingW = fConsoleW;
    uint32_t timingH = fConsoleH;
    uint32_t scaledW = fConsoleW;
    uint32_t scaledH = fConsoleH;
    rdna4edidmodes::DetailedTiming t {};
    if (rdna4fbprimary::modeForId(fModes, modeId, &t) && t.width > 0u && t.height > 0u) {
        timingW = t.width;
        timingH = t.height;
        scaledW = t.width;
        scaledH = t.height;
        rdna4fbprimary::InstalledMode im {};
        if (rdna4fbprimary::installedModeForId(fModes, modeId, &im)) {
            scaledW = im.nominalWidth();
            scaledH = im.nominalHeight();
        }
    }
    const uint64_t packed = rdna4cursor::pack_cursor_mode_dims(timingW, timingH, scaledW, scaledH);
    __atomic_store_n(&fActiveModeDims, packed, __ATOMIC_RELEASE);
}

void AMDGarnetPrimaryFramebuffer::publishActiveModeDimsLocked() {
    publishActiveModeDimsLocked(fCurrentMode);
}

void AMDGarnetPrimaryFramebuffer::recordHwCommittedLocked() {
    fHwCommittedMode            = fCurrentMode;
    fHwCommittedDepth           = fCurrentDepth;
    fHwCommittedTransform       = fTransform;
    fHwCommittedVrrMode         = fVrrModeEnabled;
    fHwCommittedHdrReq          = fHdrRequested;
    fHwCommittedHdrMetaValid    = fHdrMetaValid;
    fHwCommittedHdrRefWhiteNits = __atomic_load_n(&fHdrRefWhiteNits, __ATOMIC_ACQUIRE);
    fHwCommittedHdrMeta         = fHdrMeta;
    fWakeUnconfirmed            = false;
    fWakeRetryPending           = false;
}

void AMDGarnetPrimaryFramebuffer::setWsaaDeferAtomic(bool deferred) {
    const bool allowDefer = deferred &&
                            (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
                            (__atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u) &&
                            !garnet_primary_fb_transitions_blocked();
    __atomic_store_n(&fWsaaDeferAtomic, allowDefer ? 1u : 0u, __ATOMIC_RELEASE);
    if (__atomic_load_n(&fGpuIndex, __ATOMIC_ACQUIRE) != 0xFFFFFFFFu) {
        gPrimaryWsaaDefer.set(allowDefer, allowDefer ? fb_now_ns() : 0ull);
    }
}

void AMDGarnetPrimaryFramebuffer::resetWsaaDeferStateLocked() {
    fWsaaState                = rdna4fbprimary::kWsaaUnaccelerated;
    fWsaaTransactional        = false;
    fWsaaDeferredModePending  = false;
    fWsaaDeferredGammaPending = false;
    fWsaaDeferEnterNs         = 0ull;
    setWsaaDeferAtomic(false);
}

void AMDGarnetPrimaryFramebuffer::enforceWsaaDeferWatchdogLocked() {
    const uint64_t nowNs = fb_now_ns();
    if (rdna4fbprimary::wsaa_watchdog_may_reset(fWsaaState, fWsaaDeferredModePending,
                                                fWsaaDeferEnterNs, nowNs)) {
        const uint64_t elapsedMs = (nowNs - fWsaaDeferEnterNs) / 1000000ull;
        resetWsaaDeferStateLocked();
        RDNA4LOG("primary-fb: WSAA defer hold watchdog auto-exited after %llu ms",
                 static_cast<unsigned long long>(elapsedMs));
    }
}

void AMDGarnetPrimaryFramebuffer::rollbackStagedWsaaStateLocked(rdna4_agdc_port_state *outAgdc) {
    fCurrentMode     = fHwCommittedMode;
    fCurrentDepth    = fHwCommittedDepth;
    fTransform       = fHwCommittedTransform;
    __atomic_store_n(&fTransformAtomic, fHwCommittedTransform, __ATOMIC_RELEASE);
    fVrrModeEnabled  = fHwCommittedVrrMode;
    fVrr.osEnabled   = fVrrAttrEnabled || fVrrModeEnabled;
    fHdrRequested    = fHwCommittedHdrReq;
    fHdrMetaValid    = fHwCommittedHdrMetaValid;
    fHdrMeta         = fHwCommittedHdrMeta;
    __atomic_store_n(&fHdrRefWhiteNits, fHwCommittedHdrRefWhiteNits, __ATOMIC_RELEASE);
    fHdrPayloadDirty = false;
    publishActiveModeDimsLocked();
    if (outAgdc) {
        *outAgdc = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());
    }
}

void AMDGarnetPrimaryFramebuffer::publishTransformPropertiesUnlocked(uint32_t transform) {
    uint32_t regTransform = rdna4fbprimary::kRotate0;
    const bool haveReg = readRegistryTransformUnlocked(&regTransform);
    if (!haveReg || regTransform != transform) {
        setProperty("IOFBTransform", static_cast<uint64_t>(transform), 32);
    }
    setProperty("Garnet,RotationDeg",
                static_cast<uint64_t>(rdna4fbprimary::rotate_degrees(transform)), 32);
}

void AMDGarnetPrimaryFramebuffer::resetWsaaDeferForWsClose() {
    if (!fFbLock) {
        setWsaaDeferAtomic(false);
        return;
    }
    bool wasDeferred = false;
    bool needCursorFlush = false;
    bool needSyncTransform = false;
    uint32_t rolledTransform = rdna4fbprimary::kRotate0;
    rdna4_agdc_port_state agdcSnap {};
    IOLockLock(fFbLock);
    wasDeferred = rdna4fbprimary::wsaa_state_is_defer(fWsaaState) ||
                  (__atomic_load_n(&fWsaaDeferAtomic, __ATOMIC_ACQUIRE) != 0u);
    if (wasDeferred) {
        if (fWsaaDeferredModePending) {
            needSyncTransform = (fTransform != fHwCommittedTransform);
            rollbackStagedWsaaStateLocked(&agdcSnap);
            rolledTransform = fTransform;
        }
        needCursorFlush = !fDpmsBlanked && !garnet_primary_fb_transitions_blocked() &&
                          (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
                          (__atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u);
    }
    resetWsaaDeferStateLocked();
    IOLockUnlock(fFbLock);

    if (wasDeferred) {
        if (needSyncTransform) {
            publishTransformPropertiesUnlocked(rolledTransform);
        }
        if (agdcSnap.valid) {
            rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        }
        if (needCursorFlush) {
            flushDeferredCursorAfterWsaa();
        }
        RDNA4LOG("primary-fb: cleared latched WSAA defer state on WindowServer disconnect");
    }
}

void AMDGarnetPrimaryFramebuffer::loadActiveModeDims(uint32_t *timingW, uint32_t *timingH,
                                                     uint32_t *scaledW, uint32_t *scaledH) const {
    const uint64_t packed = __atomic_load_n(&fActiveModeDims, __ATOMIC_ACQUIRE);
    rdna4cursor::unpack_cursor_mode_dims(packed, timingW, timingH, scaledW, scaledH);
}

// ---- GarnetDisplayDdc zero-fbLock helpers ----------------------------------
GarnetDdcHeadConfig AMDGarnetPrimaryFramebuffer::buildDdcHeadConfigLocked() const {
    GarnetDdcHeadConfig cfg {};
    cfg.headIndex   = 0u;
    cfg.isDp        = fIsDp;
    cfg.ddcLine     = static_cast<uint8_t>(fDdcLine);
    cfg.auxInst     = static_cast<uint8_t>(fAuxInst);
    cfg.hpdInst     = static_cast<uint8_t>(__atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE));
    cfg.mstActive   = false;
    cfg.hdr10Active = fHdrActive;
    cfg.interfaceId = const_cast<AMDGarnetPrimaryFramebuffer *>(this)->getRegistryEntryID();
    return cfg;
}

void AMDGarnetPrimaryFramebuffer::attachDdcUnlocked() {
    GarnetDdcHeadConfig cfg {};
    bool already = false;
    IOLockLock(fFbLock);
    already = fDdcAttached;
    cfg = buildDdcHeadConfigLocked();
    IOLockUnlock(fFbLock);
    if (already) return;
    // Call GarnetDisplayDdc strictly OUTSIDE fFbLock.
    if (garnet_ddc_attach_display(this, cfg)) {
        IOLockLock(fFbLock);
        fDdcAttached = true;
        IOLockUnlock(fFbLock);
    }
}

void AMDGarnetPrimaryFramebuffer::detachDdcUnlocked() {
    bool wasAttached = false;
    IOLockLock(fFbLock);
    wasAttached = fDdcAttached;
    fDdcAttached = false;
    IOLockUnlock(fFbLock);
    if (wasAttached) {
        // Call GarnetDisplayDdc strictly OUTSIDE fFbLock.
        garnet_ddc_detach_display(0u);
    }
}

rdna4hdcp::DisplayBinding AMDGarnetPrimaryFramebuffer::buildHdcpBindingLocked(
    bool *outIsHpo, bool *outIsFrl) const {
    rdna4hdcp::DisplayBinding b {};
    const bool isDp = fActiveOutput.found ? fActiveOutput.isDp : fIsDp;
    b.otg        = activeOtg();
    b.dig        = fActiveOutput.found
                       ? (fActiveOutput.isHpo ? fActiveOutput.hpoStreamEnc : fActiveOutput.dig)
                       : 0u;
    b.link       = fActiveOutput.found
                       ? (fActiveOutput.isHpo ? fActiveOutput.hpoLinkEnc : fActiveOutput.link)
                       : 0u;
    b.hpd        = fActiveOutput.found
                       ? fActiveOutput.hpd
                       : __atomic_load_n(&fHpdPin, __ATOMIC_ACQUIRE);
    b.aux_or_ddc = isDp ? ((fActiveOutput.found && fActiveOutput.auxValid) ? fActiveOutput.aux : fAuxInst)
                        : fDdcLine;
    b.display_id = 1u;
    b.transport  = isDp ? rdna4hdcp::LinkTransport::DisplayPortAux
                        : rdna4hdcp::LinkTransport::HdmiI2c;
    if (outIsHpo) *outIsHpo = fActiveOutput.found && fActiveOutput.isHpo;
    if (outIsFrl) *outIsFrl = !isDp && (fHdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
    return b;
}

void AMDGarnetPrimaryFramebuffer::publishHdcpStateProperty() {
    char buf[192] {};
    if (garnet::dcn::sharedDisplayHdcpController().formatStateTelemetry(0u, buf, sizeof(buf)) > 0u) {
        setProperty("Garnet,HdcpState", buf);
    }
}

void AMDGarnetPrimaryFramebuffer::syncHdcpBindingUnlocked(bool connected,
                                                          const rdna4hdcp::DisplayBinding &binding,
                                                          bool isHpo, bool isFrl) {
    uint32_t phyId = binding.link;
    if (fFbLock) {
        IOLockLock(fFbLock);
        if (fActiveOutput.found) phyId = fActiveOutput.link;
        IOLockUnlock(fFbLock);
    }
    garnet::dcn::hdcp_hw::HdcpHeadBinding hb(
        binding, phyId, phyId,
        garnet::dcn::hdcp_hw::TaDtmDioOutputType::Direct,
        1u, isHpo, isFrl);
    garnet::dcn::sharedDisplayHdcpController().bindHead(0u, hb, connected);
    publishHdcpStateProperty();
}

IOReturn AMDGarnetPrimaryFramebuffer::handleHdcpGetAttrUnlocked(IOSelect attribute, uintptr_t *value) {
    auto &ctrl = garnet::dcn::sharedDisplayHdcpController();
    garnet::dcn::HdcpAttrResult res {};
    if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcp) {
        res = ctrl.getHdcpLimitAttr(0u);
    } else if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
        res = ctrl.getHdcpStateAttr(0u);
    } else {
        return kIOReturnUnsupported;
    }
    publishHdcpStateProperty();
    if (!res.supported || !res.ok) {
        return kIOReturnUnsupported;
    }
    if (value) *value = static_cast<uintptr_t>(res.value);
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::handleHdcpSetAttrUnlocked(IOSelect attribute, uintptr_t value) {
    auto &ctrl = garnet::dcn::sharedDisplayHdcpController();
    garnet::dcn::HdcpAttrResult res {};
    if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcp) {
        res = ctrl.setHdcpLimitAttr(0u, static_cast<uint32_t>(value));
    } else if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
        res = ctrl.setHdcpStateAttr(0u, static_cast<uint32_t>(value));
    } else {
        return kIOReturnUnsupported;
    }
    publishHdcpStateProperty();
    if (!res.supported) return kIOReturnUnsupported;
    return res.ok ? kIOReturnSuccess : kIOReturnNotPermitted;
}

// ---- Peer registration with GarnetDriver -----------------------------------
void AMDGarnetPrimaryFramebuffer::registerPeerWithDriver(GarnetDriver *driver) {
    if (!driver || !fFbLock) return;
    rdna4peer::Snapshot snap {};
    if (!driver->snapshotDisplayState(&snap)) return;

    rdna4peer::PrimaryView pv = rdna4fbprimary::makePrimaryView(snap, getRegistryEntryID());
    const uint32_t liveOtg = activeOtg();
    if (liveOtg < 4u) {
        pv.head = liveOtg;
        pv.otg = liveOtg;
    }
    const uint32_t st = driver->registerPrimaryFramebuffer(this, pv, &snap, nullptr);
    if (st == rdna4peer::kOk) {
        IOLockLock(fFbLock);
        fPeerGen = snap.generation;
        fPeerReg = true;
        IOLockUnlock(fFbLock);
    }
}

void AMDGarnetPrimaryFramebuffer::unregisterPeerFromDriver() {
    uint64_t gen = 0ull;
    bool wasReg = false;
    if (fFbLock) {
        IOLockLock(fFbLock);
        gen = fPeerGen;
        wasReg = fPeerReg;
        fPeerReg = false;
        fPeerGen = 0ull;
        IOLockUnlock(fFbLock);
    }
    if (!wasReg) return;
    if (GarnetDriver *drv = retainOwnerDriver()) {
        (void)drv->unregisterPrimaryFramebuffer(this, gen);
        drv->release();
    }
}

void AMDGarnetPrimaryFramebuffer::onDriverReady(GarnetDriver *driver) {
    if (!driver || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fFbLock) return;
    if (fPci && driver->pci() && driver->pci() != fPci) {
        RDNA4LOG("primary-fb: ignoring onDriverReady from mismatched PCI device");
        return;
    }
    if (fPmRegistered && !fRegisteredPmChild && driver->s3OptInEnabled()) {
        fRegisteredPmChild = driver->registerFramebufferPowerChild(this);
    }

    bool connected = false;
    bool edidChanged = false;
    IOLockLock(fFbLock);
    fDriverReady = true;
    const size_t prevEdidLen = fEdidLen;
    const size_t prevModeCount = rdna4fbprimary::displayModeCount(fModes);
    const size_t prevInstalledCount = fModes.installedCount;

    if (fMaxDispClkKhz == 0u || fMaxDppClkKhz == 0u) {
        queryClockCapsLocked(driver);
    }

    // Probe live active output & OTG FIRST so fVblOtg, fIsDp, fAuxInst, fHpdPin, fDdcLine
    // are populated before configuring DET/FAMS2, VBL IRQ, HPD IRQ, or GarnetDisplayDdc.
    // Note: refreshLiveEdidLocked() can succeed via AUX/DDC probe even when GOP lit no OTG;
    // foundOutput tracks whether a live hardware OTG/DIG output is actually running.
    bool foundOutput = false;
    if (refreshLiveEdidLocked(driver)) {
        foundOutput = fActiveOutput.found;
        decodeEdidCapsLocked();
        rebuildModeTableLocked();
        fCurrentMode = static_cast<IODisplayModeID>(fModes.activeModeId);
        edidChanged = (prevEdidLen < rdna4edidmodes::BlockSize) ||
                      (rdna4fbprimary::displayModeCount(fModes) != prevModeCount) ||
                      (prevInstalledCount != 0u);
    } else {
        rdna4aux::ActiveOutput liveOut {};
        foundOutput = detectLiveOutputLocked(driver, &liveOut);
        if (fEdidLen >= rdna4edidmodes::BlockSize) {
            rebuildModeTableLocked();
            rdna4edidmodes::DetailedTiming tmp {};
            if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &tmp)) {
                fCurrentMode = static_cast<IODisplayModeID>(fModes.activeModeId);
            }
            if (rdna4fbprimary::displayModeCount(fModes) != prevModeCount || prevInstalledCount != 0u) {
                edidChanged = true;
            }
        }
    }
    publishActiveModeDimsLocked();
    recordHwCommittedLocked();

    // Unlit-GOP & headless discovery: if no OTG is lit, check HPD sense via DCN discovery.
    // When HPD is sensed on an unlit GPU, perform AtomBIOS cold-bringup onto a free OTG/pipe;
    // fail closed (fDisplayConnected=false) if cold-bringup fails so WindowServer never binds
    // an unlit OTG0.
    uint32_t hpdSenseMask = 0u;
    if (!foundOutput) {
        (void)rdna4dcn::dcn_has_lit_otg_or_hpd(driver, nullptr, &hpdSenseMask);
    }
    const bool anyHpdSense = (hpdSenseMask != 0u);
    const rdna4fbprimary::PrimaryBringupAction action =
        rdna4fbprimary::decide_primary_bringup_action(foundOutput, anyHpdSense);
    bool coldBroughtUp = false;
    if (action == rdna4fbprimary::PrimaryBringupAction::ColdBringup) {
        RDNA4LOG("primary-fb: no lit GOP OTG but HPD sense=%#x — attempting AtomBIOS cold-bringup",
                 hpdSenseMask);
        coldBroughtUp = coldBringupPrimaryLocked(driver);
        if (coldBroughtUp) {
            foundOutput = true;
            edidChanged = true;
            recordHwCommittedLocked();
        } else {
            RDNA4LOG("primary-fb: AtomBIOS cold-bringup failed (hpdMask=%#x); clearing fDisplayConnected",
                     hpdSenseMask);
        }
    } else if (action == rdna4fbprimary::PrimaryBringupAction::HeadlessDisconnected) {
        RDNA4LOG("primary-fb: headless boot (no live output or HPD sense); cleared fDisplayConnected");
    }
    fDisplayConnected = rdna4fbprimary::primary_connected_after_bringup(foundOutput, coldBroughtUp);
    __atomic_store_n(&fDisplayConnectedAtomic, fDisplayConnected ? 1u : 0u, __ATOMIC_RELEASE);
    connected = fDisplayConnected;

    rdna4edidmodes::DetailedTiming activeTiming {};
    const bool haveTiming = rdna4fbprimary::modeForId(fModes, fCurrentMode, &activeTiming);
    rdna4dcn::vrrRefreshCapabilities(this, fVrr, fEdid, fEdidLen, fDpcdCaps,
                                     haveTiming ? &activeTiming : nullptr,
                                     fActiveOutput.found ? fActiveOutput.isDp : fIsDp);
    rdna4dcn::audioRefreshCapabilities(this, fAudio, fEdid, fEdidLen, fActiveOutput);
    if (haveTiming && connected) {
        syncAudioAndVrrLocked(driver, activeTiming);
    }
    if (connected) {
        optimizeDet0AndUclkLocked(driver);
    }
    bool hdcpIsHpo = false, hdcpIsFrl = false;
    const rdna4hdcp::DisplayBinding hdcpBinding = buildHdcpBindingLocked(&hdcpIsHpo, &hdcpIsFrl);
    IOLockUnlock(fFbLock);

    syncHdcpBindingUnlocked(connected, hdcpBinding, hdcpIsHpo, hdcpIsFrl);

    if (coldBroughtUp) {
        driver->notePrimaryDisplayActive(true);
        (void)rdna4disp_refresh_pipes();
    }

    // Register primary peer AFTER live output discovery so PrimaryView carries the real OTG (0..3).
    registerPeerWithDriver(driver);

    publishEdidProperty();
    publishTimingRangeProperty();
    setProperty("Garnet,HdrRefWhiteNits",
                static_cast<uint64_t>(rdna4dcn::hdrRefWhiteEffectiveNits(0u)), 32u);
    (void)initCursorSlot(driver);
    if (connected) {
        syncHardwareVbl(true, driver);
        scheduleVblTimerIfEnabled();
    }
    syncHardwareHpd(true, driver);
    syncUclkWatchdog();
    // Attach GarnetDisplayDdc OUTSIDE fFbLock once live connector/AUX/DDC route is known.
    attachDdcUnlocked();

    // Notify WindowServer/CoreDisplay so it picks up the full EDID mode table discovered here.
    if (edidChanged && connected) {
        fireConnectInterrupt();
    }
}

void AMDGarnetPrimaryFramebuffer::onAccelUnavailable(GarnetDriver *driver) {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fFbLock) return;
    if (fPci && driver && driver->pci() && driver->pci() != fPci) return;

    bool shouldPublish = false;
    bool controllerUp = false;
    bool connected = false;
    bool clearDdcHdr = false;
    const bool runtimeHung = amdgpu::n1c_hung();
    const bool runtimeDispDisarm = runtime_disp_permanently_disarmed(runtimeHung);
    const bool runtimeDegrade = runtimeHung || runtimeDispDisarm;
    __atomic_fetch_add(&fTransitionCount, 1u, __ATOMIC_ACQ_REL);
    IOLockLock(fFbLock);
    const bool bootAllowed = rdna4fbprimary::desktop_metal_accel_allowed(fDesktopMetalGate);
    if (runtimeDegrade) {
        fAccelRuntimeDegraded = true;
    }
    if (!fAccelUnavailNotified) {
        fAccelUnavailNotified = true;
        fAccelUnavailable = true;
        resetWsaaDeferStateLocked();
        if (bootAllowed) {
            if (runtimeDegrade) {
                fHdrRequested = false;
                fHdrMetaValid = false;
                clearDdcHdr = true;
            } else if (!fHdrMetaValid) {
                fHdrRequested = false;
            }
            rebuildModeTableLocked();
            clampModesAfterRebuildLocked();
            publishActiveModeDimsLocked();
            // Runtime GPU HUNG or DisplayPipe auto-disarm drops WindowServer onto 8-bit software
            // IOFramebuffer writes; restore a 10-bit ARGB2101010 plane to 8-bit ARGB8888 immediately.
            if (runtimeDegrade && fCurrentDepth != 0 && fControllerUp && fDisplayConnected &&
                !fDpmsBlanked && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&gSystemTransitionsBlocked, __ATOMIC_ACQUIRE) == 0u) {
                if (applyPlaneDepthOnlyLocked(0) == kIOReturnSuccess) {
                    fCurrentDepth = 0;
                }
            }
            recordHwCommittedLocked();
            shouldPublish = true;
            controllerUp = fControllerUp;
            connected = fDisplayConnected;
        }
    }
    IOLockUnlock(fFbLock);
    __atomic_fetch_sub(&fTransitionCount, 1u, __ATOMIC_ACQ_REL);

    if (clearDdcHdr) {
        garnet_ddc_set_hdr_active(0u, false);
    }
    if (shouldPublish) {
        publishTimingRangeProperty();
        reprogramCursorAfterModeset();
        RDNA4LOG("primary-fb: %s; gating 30-bit FB, scaled HiDPI, and accelerator-backed mode flag off",
                 runtimeHung ? "runtime GPU HUNG latched"
                             : (runtimeDispDisarm ? "DisplayPipe auto-disarmed"
                                                  : "boot sequence finished without armed accelerator"));
        if (controllerUp && connected) {
            fireConnectInterrupt();
        }
    }
}

void AMDGarnetPrimaryFramebuffer::onAccelAvailable(GarnetDriver *driver) {
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fFbLock) return;
    if (fPci && driver && driver->pci() && driver->pci() != fPci) return;

    const bool runtimeHung = amdgpu::n1c_hung();
    const bool runtimeDispDisarm = runtime_disp_permanently_disarmed(runtimeHung);
    bool shouldPublish = false;
    bool controllerUp = false;
    bool connected = false;
    __atomic_fetch_add(&fTransitionCount, 1u, __ATOMIC_ACQ_REL);
    IOLockLock(fFbLock);
    rdna4fbprimary::AccelLatchState st { fAccelUnavailable, fAccelRuntimeDegraded };
    const bool changed = rdna4fbprimary::sync_accel_latch(
        &st, garnet_boot_accel_unavailable(), runtimeHung, runtimeDispDisarm);
    fAccelUnavailable = st.unavailable;
    fAccelRuntimeDegraded = st.runtimeDegraded;
    if (changed && !fAccelUnavailable) {
        fAccelUnavailNotified = false;
        if (rdna4fbprimary::desktop_metal_accel_allowed(fDesktopMetalGate)) {
            rebuildModeTableLocked();
            clampModesAfterRebuildLocked();
            publishActiveModeDimsLocked();
            shouldPublish = true;
            controllerUp = fControllerUp;
            connected = fDisplayConnected;
        }
    }
    IOLockUnlock(fFbLock);
    __atomic_fetch_sub(&fTransitionCount, 1u, __ATOMIC_ACQ_REL);

    if (shouldPublish) {
        publishTimingRangeProperty();
        reprogramCursorAfterModeset();
        RDNA4LOG("primary-fb: late accelerator bind recovered; re-enabling Metal-backed modes, 30-bit FB, and HiDPI scaler");
        if (controllerUp && connected) {
            fireConnectInterrupt();
        }
    }
}

// ---- IOFramebuffer mode, pixel, aperture, attribute, gamma, I2C methods ----
const char *AMDGarnetPrimaryFramebuffer::getPixelFormats(void) {
    if (!fFbLock) return rdna4fbprimary::pixelFormatsList(false);
    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    const bool allow30 = allow30BitLocked();
    IOLockUnlock(fFbLock);
    return rdna4fbprimary::pixelFormatsList(allow30);
}

IOItemCount AMDGarnetPrimaryFramebuffer::getDisplayModeCount(void) {
    if (!fFbLock) return 1u;
    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    const size_t cnt = rdna4fbprimary::displayModeCount(fModes);
    IOLockUnlock(fFbLock);
    return static_cast<IOItemCount>(cnt ? cnt : 1u);
}

IOReturn AMDGarnetPrimaryFramebuffer::getDisplayModes(IODisplayModeID *allDisplayModes) {
    if (!allDisplayModes || !fFbLock) return kIOReturnBadArgument;
    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    const size_t cnt = rdna4fbprimary::displayModeCount(fModes);
    (void)rdna4fbprimary::copyDisplayModeIds(fModes, allDisplayModes, cnt);
    IOLockUnlock(fFbLock);
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::getInformationForDisplayMode(IODisplayModeID displayMode,
                                                                   IODisplayModeInformation *info) {
    if (!info || !fFbLock) return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    const bool desktopMetal = desktopMetalBackedLocked();
    const bool allow30 = allow30BitLocked();
    rdna4fbprimary::ModeInfoSummary s {};
    const bool ok = rdna4fbprimary::modeInfoForId(fModes, displayMode, &s, allow30);
    IOLockUnlock(fFbLock);
    if (!ok) return kIOReturnBadArgument;

    info->nominalWidth  = s.nominalWidth;
    info->nominalHeight = s.nominalHeight;
    info->refreshRate   = static_cast<IOFixed1616>(s.refreshFixed16_16);
    info->maxDepthIndex = static_cast<IOIndex>(s.maxDepthIndex);
    info->imageWidth    = s.imageWidthMm;
    info->imageHeight   = s.imageHeightMm;
    info->flags         = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                          kDisplayModeValidForHiResFlag |
                          (desktopMetal ? kDisplayModeAcceleratorBackedFlag : 0u);
    if ((s.flags & 0x4u) != 0u) {
        info->flags |= kDisplayModeDefaultFlag;
    }
    if ((s.flags & kDisplayModeNativeFlag) != 0u) {
        info->flags |= kDisplayModeNativeFlag;
    }
    return kIOReturnSuccess;
}

UInt64 AMDGarnetPrimaryFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) {
    return 0ull;
}

IOReturn AMDGarnetPrimaryFramebuffer::getPixelInformation(IODisplayModeID displayMode,
                                                          IOIndex depth,
                                                          IOPixelAperture aperture,
                                                          IOPixelInformation *pixelInfo) {
    if (!pixelInfo || !fFbLock || depth < 0) return kIOReturnBadArgument;
    static_assert(kFramebufferSupportsGammaCorrection == DCN41_GAMMA_IOFB_PIXEL_FLAG,
                  "IOGraphics gamma capability bit drift");
    bzero(pixelInfo, sizeof(*pixelInfo));
    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    const bool allow30 = allow30BitLocked();
    rdna4fbprimary::PixelSpec spec {};
    const bool ok = rdna4fbprimary::pixelSpecForMode(
        fModes, displayMode, depth, aperture == kIOFBSystemAperture, &spec, allow30);
    IOLockUnlock(fFbLock);
    if (!ok) return kIOReturnBadArgument;

    pixelInfo->bytesPerRow       = spec.bytesPerRow;
    pixelInfo->bytesPerPlane     = spec.bytesPerPlane;
    pixelInfo->bitsPerPixel      = spec.bitsPerPixel;
    pixelInfo->pixelType         = kIORGBDirectPixels;
    pixelInfo->componentCount    = spec.componentCount;
    pixelInfo->bitsPerComponent  = spec.bitsPerComponent;
    pixelInfo->componentMasks[0] = spec.componentMasks[0];
    pixelInfo->componentMasks[1] = spec.componentMasks[1];
    pixelInfo->componentMasks[2] = spec.componentMasks[2];
    pixelInfo->flags            = DCN41_GAMMA_IOFB_PIXEL_FLAG;
    memcpy(pixelInfo->pixelFormat, spec.pixelFormat, sizeof(pixelInfo->pixelFormat));
    pixelInfo->activeWidth       = spec.activeWidth;
    pixelInfo->activeHeight      = spec.activeHeight;
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::getCurrentDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    if (!displayMode || !depth || !fFbLock) return kIOReturnBadArgument;
    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    if (fCurrentDepth != 0 && !allow30BitLocked()) {
        fCurrentDepth = 0;
    }
    *displayMode = fCurrentMode;
    *depth       = fCurrentDepth;
    IOLockUnlock(fFbLock);
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::getStartupDisplayMode(IODisplayModeID *displayMode, IOIndex *depth) {
    if (!displayMode || !depth || !fFbLock) return kIOReturnBadArgument;
    IOLockLock(fFbLock);
    *displayMode = static_cast<IODisplayModeID>(fModes.activeModeId);
    *depth       = 0;
    IOLockUnlock(fFbLock);
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setDisplayMode(IODisplayModeID displayMode, IOIndex depth) {
    return commitDisplayModeUnlocked(displayMode, depth, /*fromWsaaFlush=*/false);
}

IOReturn AMDGarnetPrimaryFramebuffer::commitDisplayModeUnlocked(IODisplayModeID displayMode,
                                                                IOIndex depth,
                                                                bool fromWsaaFlush,
                                                                bool transitionAlreadyCounted) {
    struct ScopedTransitionCount {
        uint32_t *counter;
        explicit ScopedTransitionCount(uint32_t *c, bool alreadyCounted) : counter(c) {
            if (counter && !alreadyCounted) {
                __atomic_fetch_add(counter, 1u, __ATOMIC_ACQ_REL);
            }
        }
        ~ScopedTransitionCount() {
            if (counter) {
                __atomic_fetch_sub(counter, 1u, __ATOMIC_ACQ_REL);
            }
        }
    } transCountGuard(&fTransitionCount, transitionAlreadyCounted);

    if (!fFbLock) return kIOReturnNotReady;
    if (__atomic_load_n(&gSystemTransitionsBlocked, __ATOMIC_ACQUIRE) != 0u) {
        if (fromWsaaFlush) {
            rdna4_agdc_port_state rbAgdc {};
            uint32_t rbTransform = rdna4fbprimary::kRotate0;
            IOLockLock(fFbLock);
            rollbackStagedWsaaStateLocked(&rbAgdc);
            rbTransform = fTransform;
            IOLockUnlock(fFbLock);
            publishTransformPropertiesUnlocked(rbTransform);
            if (rbAgdc.valid) {
                rdna4dcn::agdcUpdatePrimaryDisplayState(rbAgdc);
            }
        }
        return kIOReturnNotReady;
    }

    uint32_t regTransform = rdna4fbprimary::kRotate0;
    const bool haveRegTransform = readRegistryTransformUnlocked(&regTransform);
    IOLockLock(fFbLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        rdna4_agdc_port_state rbAgdc {};
        uint32_t rbTransform = rdna4fbprimary::kRotate0;
        if (fromWsaaFlush) {
            rollbackStagedWsaaStateLocked(&rbAgdc);
            rbTransform = fTransform;
        }
        IOLockUnlock(fFbLock);
        if (fromWsaaFlush) {
            publishTransformPropertiesUnlocked(rbTransform);
            if (rbAgdc.valid) {
                rdna4dcn::agdcUpdatePrimaryDisplayState(rbAgdc);
            }
        }
        return kIOReturnNotReady;
    }
    syncAccelUnavailableLocked();

    const bool allow30 = allow30BitLocked();
    if (depth != 0 && !(depth == 1 && allow30)) {
        rdna4_agdc_port_state rbAgdc {};
        uint32_t rbTransform = rdna4fbprimary::kRotate0;
        if (fromWsaaFlush) {
            rollbackStagedWsaaStateLocked(&rbAgdc);
            rbTransform = fTransform;
        }
        IOLockUnlock(fFbLock);
        if (fromWsaaFlush) {
            publishTransformPropertiesUnlocked(rbTransform);
            if (rbAgdc.valid) {
                rdna4dcn::agdcUpdatePrimaryDisplayState(rbAgdc);
            }
        }
        return kIOReturnUnsupported;
    }

    rdna4fbprimary::PixelSpec px {};
    const bool pxOk = rdna4fbprimary::pixelSpecForMode(
        fModes, displayMode, depth, true, &px, allow30, /*physicalConsoleOnly=*/true);
    const uint64_t planeBytes64 = pxOk
        ? static_cast<uint64_t>(px.bytesPerRow) * static_cast<uint64_t>(px.activeHeight)
        : 0ull;
    if (!pxOk || px.activeWidth == 0u || px.activeHeight == 0u ||
        (px.bytesPerRow & 3u) != 0u ||
        static_cast<uint64_t>(px.bytesPerRow) < static_cast<uint64_t>(px.activeWidth) * 4ull ||
        planeBytes64 == 0ull || planeBytes64 > fConsoleLen ||
        static_cast<uint64_t>(px.bytesPerPlane) != planeBytes64) {
        rdna4_agdc_port_state rbAgdc {};
        uint32_t rbTransform = rdna4fbprimary::kRotate0;
        if (fromWsaaFlush) {
            rollbackStagedWsaaStateLocked(&rbAgdc);
            rbTransform = fTransform;
        }
        IOLockUnlock(fFbLock);
        if (fromWsaaFlush) {
            publishTransformPropertiesUnlocked(rbTransform);
            if (rbAgdc.valid) {
                rdna4dcn::agdcUpdatePrimaryDisplayState(rbAgdc);
            }
        }
        return kIOReturnUnsupported;
    }

    const bool targetIsHdr10 = rdna4fbprimary::modeIsHdr10(fModes, displayMode);
    const bool wantHdrReq    = targetIsHdr10 || fHdrMetaValid;
    rdna4fbprimary::InstalledMode targetIm {};
    const bool targetIsInstalled = rdna4fbprimary::installedModeForId(fModes, displayMode, &targetIm);
    const bool targetWantsVrr = targetIsInstalled && targetIm.isVrr() &&
                                fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;
    const bool rotateActive = fRotateAllowed && desktopMetalBackedLocked();
    const uint32_t targetTransform = rdna4fbprimary::resolve_display_mode_transform(
        targetIsInstalled, targetIm.rotateFlags(),
        haveRegTransform, regTransform, fTransform, rotateActive);

    // Native WSAA transactional Defer coalescing (states 2..4): validate and stage software
    // mode/depth/HDR/VRR/rotation without touching DCN hardware; commit once on Defer exit (<= 1).
    enforceWsaaDeferWatchdogLocked();
    if (!fromWsaaFlush && rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
        const bool swTransformChanged = (targetTransform != fTransform);
        fCurrentMode    = displayMode;
        fCurrentDepth   = depth;
        fTransform      = targetTransform;
        __atomic_store_n(&fTransformAtomic, targetTransform, __ATOMIC_RELEASE);
        fVrrModeEnabled = targetWantsVrr;
        fVrr.osEnabled  = fVrrAttrEnabled || fVrrModeEnabled;
        if (targetIsHdr10) {
            fHdrRequested = true;
        } else if (!fHdrMetaValid) {
            fHdrRequested = false;
        }
        fWsaaDeferredModePending = true;
        const uint64_t prevDeferDims = __atomic_load_n(&fActiveModeDims, __ATOMIC_ACQUIRE);
        publishActiveModeDimsLocked();
        if (__atomic_load_n(&fActiveModeDims, __ATOMIC_ACQUIRE) != prevDeferDims) {
            markCursorNeedsProgram();
        }
        const rdna4_agdc_port_state agdcSnap = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30, fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());
        IOLockUnlock(fFbLock);
        if (swTransformChanged) {
            if (!haveRegTransform || regTransform != targetTransform) {
                setProperty("IOFBTransform", static_cast<uint64_t>(targetTransform), 32);
            }
            setProperty("Garnet,RotationDeg",
                        static_cast<uint64_t>(rdna4fbprimary::rotate_degrees(targetTransform)), 32);
        }
        if (agdcSnap.valid) {
            rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        }
        return kIOReturnSuccess;
    }

    const IODisplayModeID baseMode  = fromWsaaFlush ? fHwCommittedMode : fCurrentMode;
    const IOIndex         baseDepth = fromWsaaFlush ? fHwCommittedDepth : fCurrentDepth;
    const uint32_t        baseTransform = fromWsaaFlush ? fHwCommittedTransform : fTransform;
    const bool            baseVrrMode   = fromWsaaFlush ? fHwCommittedVrrMode : fVrrModeEnabled;
    const bool            baseHdrReq    = fromWsaaFlush ? fHwCommittedHdrReq : fHdrRequested;
    const bool transformChanged = (targetTransform != baseTransform);
    const bool vrrModeChanged   = (targetWantsVrr != baseVrrMode);
    const bool hdrReqChanged    = (wantHdrReq != baseHdrReq);
    const bool hdrMetaChanged   = fromWsaaFlush &&
                                  (fHdrMetaValid != fHwCommittedHdrMetaValid ||
                                   memcmp(&fHdrMeta, &fHwCommittedHdrMeta, sizeof(fHdrMeta)) != 0);

    if (displayMode == baseMode && depth == baseDepth && !hdrReqChanged &&
        !transformChanged && !vrrModeChanged && !fHdrPayloadDirty && !hdrMetaChanged) {
        fCurrentMode    = displayMode;
        fCurrentDepth   = depth;
        fTransform      = targetTransform;
        __atomic_store_n(&fTransformAtomic, targetTransform, __ATOMIC_RELEASE);
        fVrrModeEnabled = targetWantsVrr;
        fVrr.osEnabled  = fVrrAttrEnabled || fVrrModeEnabled;
        fHdrRequested   = wantHdrReq;
        recordHwCommittedLocked();
        publishActiveModeDimsLocked();
        rdna4_agdc_port_state agdcSnap {};
        if (fromWsaaFlush) {
            agdcSnap = make_primary_agdc_state(
                fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
                fLinkBpc, fLinkBpcCap, allow30, fHdrAdvOn, fHdr10Gate, fHdrActive,
                fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
                desktopMetalBackedLocked());
        }
        IOLockUnlock(fFbLock);
        if (fromWsaaFlush && (!haveRegTransform || regTransform != targetTransform)) {
            publishTransformPropertiesUnlocked(targetTransform);
        }
        if (agdcSnap.valid) {
            rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        }
        return kIOReturnSuccess;
    }

    // While DPMS-blanked, defer hardware programming until DPMS wake retrains fCurrentMode.
    if (fDpmsBlanked) {
        fCurrentMode  = displayMode;
        fCurrentDepth = depth;
        fTransform    = targetTransform;
        __atomic_store_n(&fTransformAtomic, targetTransform, __ATOMIC_RELEASE);
        fVrrModeEnabled = targetWantsVrr;
        fVrr.osEnabled  = fVrrAttrEnabled || fVrrModeEnabled;
        publishActiveModeDimsLocked();
        if (targetIsHdr10) {
            fHdrRequested = true;
        } else if (!fHdrMetaValid) {
            fHdrRequested = false;
        }
        const rdna4_agdc_port_state agdcSnap = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30, fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());
        IOLockUnlock(fFbLock);
        if (transformChanged || (fromWsaaFlush && (!haveRegTransform || regTransform != targetTransform))) {
            publishTransformPropertiesUnlocked(targetTransform);
        }
        rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        rdna4disp_on_mode_change();
        return kIOReturnSuccess;
    }

    rdna4edidmodes::DetailedTiming curTiming {};
    rdna4edidmodes::DetailedTiming targetTiming {};
    const bool sameTiming =
        (displayMode == baseMode) ||
        (rdna4fbprimary::modeForId(fModes, baseMode, &curTiming) &&
         rdna4fbprimary::modeForId(fModes, displayMode, &targetTiming) &&
         rdna4fbprimary::same_physical_timing(curTiming, targetTiming));
    const bool geomChanged = (px.activeWidth != fConsoleW ||
                              px.activeHeight != fConsoleH ||
                              px.bytesPerRow != fConsoleRow);
    const bool needLinkUpgrade = ((depth == 1 || targetIsHdr10) &&
                                  fActiveOutput.found && fLinkBpc < 10u);
    const bool isDpOut = fActiveOutput.found ? fActiveOutput.isDp : fIsDp;
    const rdna4fbprimary::PrimaryModesetKind modesetKind =
        rdna4fbprimary::classify_primary_modeset(
            sameTiming, geomChanged, depth != baseDepth,
            needLinkUpgrade, vrrModeChanged, fActiveOutput.found,
            hdrReqChanged, isDpOut);

    // Same physical wire timing, same console geometry, same depth, and no link-bpc or VRR
    // transition (including same-timing SDR<->HDR10, 4-way rotation, and HiDPI scaled mode-ID
    // switches): skip OTG/link teardown, exclusive display lease contention, FAMS2 disarm, and
    // SMU clock mailbox calls; update mode/transform/HDR signaling online without stream blanking.
    if (modesetKind == rdna4fbprimary::PrimaryModesetKind::NoHwChange) {
        const uint32_t prevTransform = baseTransform;
        const bool prevHdrRequested  = baseHdrReq;
        uint32_t prevTW = 0u, prevTH = 0u, prevSW = 0u, prevSH = 0u;
        loadActiveModeDims(&prevTW, &prevTH, &prevSW, &prevSH);

        fCurrentMode  = displayMode;
        fCurrentDepth = depth;
        fTransform    = targetTransform;
        __atomic_store_n(&fTransformAtomic, targetTransform, __ATOMIC_RELEASE);
        if (targetIsHdr10) {
            fHdrRequested = true;
        } else if (!fHdrMetaValid) {
            fHdrRequested = false;
        }
        publishActiveModeDimsLocked();

        uint32_t newTW = 0u, newTH = 0u, newSW = 0u, newSH = 0u;
        loadActiveModeDims(&newTW, &newTH, &newSW, &newSH);
        const bool cursorDimsChanged = (newSW != prevSW || newSH != prevSH);

        bool hdrChanged = false, hdrActive = false;
        if (fHdrRequested != prevHdrRequested || fHdrPayloadDirty) {
            syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
        }
        recordHwCommittedLocked();
        const rdna4_agdc_port_state agdcSnap = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());
        if (targetTransform == 0u && (prevTransform != 0u || cursorDimsChanged)) {
            markCursorNeedsProgram();
        }
        GarnetDriver *drv = retainOwnerDriver();
        IOLockUnlock(fFbLock);

        if (transformChanged || (fromWsaaFlush && (!haveRegTransform || regTransform != targetTransform))) {
            publishTransformPropertiesUnlocked(targetTransform);
        }
        if (targetTransform != 0u) {
            suspendCursorForRotation(drv);
        } else if (prevTransform != 0u) {
            restoreCursorAfterRotation(drv);
        }
        if (drv) drv->release();
        if (agdcSnap.valid) {
            rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        }
        rdna4disp_on_mode_change();
        if (hdrChanged) {
            garnet_ddc_set_hdr_active(0u, hdrActive);
        }
        if (targetTransform == 0u && prevTransform == 0u && cursorDimsChanged) {
            reprogramCursorAfterModeset();
        }
        syncHdrExitTimer();
        return kIOReturnSuccess;
    }

    const bool depthOnly = (modesetKind == rdna4fbprimary::PrimaryModesetKind::DepthOnly);

    // Pause HW VBL and drain callbacks, mark cursor for reprogram, and disarm FAMS2 before modeset.
    syncHardwareVbl(false);
    vblDispatchDrain();
    markCursorNeedsProgram();

    GarnetDriver *drv = retainOwnerDriver();
    if (!drv) {
        rdna4_agdc_port_state rbAgdc {};
        uint32_t rbTransform = rdna4fbprimary::kRotate0;
        if (fromWsaaFlush) {
            rollbackStagedWsaaStateLocked(&rbAgdc);
            rbTransform = fTransform;
        }
        IOLockUnlock(fFbLock);
        syncHardwareVbl(true);
        scheduleVblTimerIfEnabled();
        if (fromWsaaFlush) {
            publishTransformPropertiesUnlocked(rbTransform);
            if (rbAgdc.valid) {
                rdna4dcn::agdcUpdatePrimaryDisplayState(rbAgdc);
            }
        }
        return kIOReturnNotReady;
    }
    if (!depthOnly && !pinUclkForModesetLocked(drv)) {
        RDNA4LOG("primary-fb: modeset refused: UCLK floor not confirmed");
        rdna4_agdc_port_state rbAgdc {};
        uint32_t rbTransform = rdna4fbprimary::kRotate0;
        if (fromWsaaFlush) {
            rollbackStagedWsaaStateLocked(&rbAgdc);
            rbTransform = fTransform;
        }
        drv->release();
        IOLockUnlock(fFbLock);
        syncHardwareVbl(true);
        scheduleVblTimerIfEnabled();
        if (fromWsaaFlush) {
            publishTransformPropertiesUnlocked(rbTransform);
            if (rbAgdc.valid) {
                rdna4dcn::agdcUpdatePrimaryDisplayState(rbAgdc);
            }
        }
        return kIOReturnError;
    }
    if (!depthOnly && (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed)) {
        ++fUclkWatchGeneration;
        disarmFams2Locked(drv, rdna4fams2rt::DisarmReason::Modeset, /*pinUclk=*/false);
    }

    // Propagate target mode's dynamicRange, VRR intent, and rotation before applyHardwareModeLocked()
    // so modeset and post-mode VRR/FAMS2 arbitration see target intent; roll back on failure.
    const bool prevHdrRequested  = baseHdrReq;
    const bool prevVrrMode       = baseVrrMode;
    const uint32_t prevTransform = baseTransform;
    if (targetIsHdr10) {
        fHdrRequested = true;
    } else if (!fHdrMetaValid) {
        fHdrRequested = false;
    }
    fVrrModeEnabled = targetWantsVrr;
    fVrr.osEnabled  = fVrrAttrEnabled || fVrrModeEnabled;
    fTransform      = targetTransform;
    __atomic_store_n(&fTransformAtomic, targetTransform, __ATOMIC_RELEASE);

    const bool prevHdrActive = fHdrActive;
    bool modesetHdrChanged = false;
    bool depthRestoredTo8Bit = false;
    bool hdrChanged = false, hdrActive = false;
    IOReturn rc = kIOReturnSuccess;
    {
        rdna4dcn::ScopedDisplayTransition transGuard;
        if (depthOnly) {
            rc = applyPlaneDepthOnlyLocked(depth, &modesetHdrChanged, &hdrActive);
        } else {
            // Immediately disable active HDCP encryption and scrub secrets before reprogramming link/OTG.
            garnet::dcn::sharedDisplayHdcpController().onModesetBegin(0u);
            rc = applyHardwareModeLocked(displayMode, depth, /*forceRetrain=*/false,
                                         /*deferPostModePolicy=*/true, &modesetHdrChanged,
                                         /*hdrStateChanged=*/hdrReqChanged);
        }

        if (rc == kIOReturnSuccess) {
            if (!rdna4fbprimary::depth_supported_on_link(static_cast<int32_t>(depth), fLinkBpc)) {
                // Never return kIOReturnSuccess for depth=1 when link fell back below 10 bpc:
                // reconcile hardware plane to 8-bit ARGB8888 and fail closed so WindowServer
                // retries with depth=0 instead of rendering ARGB2101010 into an 8-bit plane.
                const IOReturn restoreRc = applyPlaneDepthOnlyLocked(0, &modesetHdrChanged, &hdrActive);
                if (restoreRc == kIOReturnSuccess) {
                    fCurrentMode  = displayMode;
                    fCurrentDepth = 0;
                    depthRestoredTo8Bit = true;
                    publishActiveModeDimsLocked();
                    RDNA4LOG("primary-fb: rejected depth=1 on %u-bpc link; restored plane to depth=0",
                             static_cast<unsigned>(fLinkBpc));
                    rc = kIOReturnUnsupported;
                } else {
                    RDNA4LOG("primary-fb: rejected depth=1 on %u-bpc link and depth=0 restore failed (%#x)",
                             static_cast<unsigned>(fLinkBpc), restoreRc);
                    rc = kIOReturnIOError;
                }
            } else {
                if (depth == 1 && fLinkBpc < 10u) {
                    RDNA4LOG("primary-fb: accepted depth=1 on %u-bpc link via FMT spatial dithering",
                             static_cast<unsigned>(fLinkBpc));
                }
                fCurrentMode  = displayMode;
                fCurrentDepth = depth;
                publishActiveModeDimsLocked();
                // Keep DisplayPipe flips gated until DP/HDMI HDR10 VSC/InfoFrame signaling
                // and gamma HDR lock match the newly programmed plane format.
                syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
                hdrChanged = hdrChanged || modesetHdrChanged || (fHdrActive != prevHdrActive);
                hdrActive = fHdrActive;
                recordHwCommittedLocked();
            }
        }
    }

    rdna4_agdc_port_state agdcSnap {};
    if (rc == kIOReturnSuccess) {
        if (!depthOnly) {
            optimizeDet0AndUclkLocked(drv);
        }
        agdcSnap = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());

        // Check OPTC underflow immediately post-modeset; pin UCLK and disarm FAMS2 if tripped.
        const uint32_t otg = activeOtg();
        if (fActiveOutput.found && otg < rdna4det::kNumPipes && rdna4dcn::bind(drv) == 0u) {
            PrimaryHwCookie ufCookie { drv, &fActiveOutput, "primaryfb-uf", fMaxDispClkKhz, fMaxDppClkKhz };
            const rdna4det::Hw ufHw = make_det_hw(&ufCookie);
            uint32_t optcReg = 0xFFFFFFFFu;
            if (rdna4det::probe_optc_underflow(ufHw, otg, 0u, &optcReg)) {
                fUclkUnpinTripped = true;
                const bool pinned = pinUclkForModesetLocked(drv);
                RDNA4LOG("primary-fb: post-modeset OPTC%u underflow (%#010x, pinned=%u)",
                         otg, optcReg, pinned ? 1u : 0u);
                if (fFams2.fams2Armed || fFams2.subvpArmed || fFams2.mallTouched || fFams2.dalsmcArmed) {
                    disarmFams2Locked(drv, rdna4fams2rt::DisarmReason::Underflow, /*pinUclk=*/!pinned);
                }
            }
        }
    } else if (depthRestoredTo8Bit) {
        fHdrRequested   = prevHdrRequested;
        fVrrModeEnabled = prevVrrMode;
        fVrr.osEnabled  = fVrrAttrEnabled || fVrrModeEnabled;
        fTransform      = prevTransform;
        __atomic_store_n(&fTransformAtomic, prevTransform, __ATOMIC_RELEASE);
        if (fromWsaaFlush) {
            fHdrMetaValid = fHwCommittedHdrMetaValid;
            fHdrMeta = fHwCommittedHdrMeta;
            __atomic_store_n(&fHdrRefWhiteNits, fHwCommittedHdrRefWhiteNits, __ATOMIC_RELEASE);
            fHdrPayloadDirty = false;
        }
        recordHwCommittedLocked();
        if (fromWsaaFlush) {
            agdcSnap = make_primary_agdc_state(
                fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
                fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
                fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
                desktopMetalBackedLocked());
        }
    } else if (fromWsaaFlush) {
        rollbackStagedWsaaStateLocked(&agdcSnap);
    } else {
        fCurrentMode    = baseMode;
        fCurrentDepth   = baseDepth;
        fHdrRequested   = prevHdrRequested;
        fVrrModeEnabled = prevVrrMode;
        fVrr.osEnabled  = fVrrAttrEnabled || fVrrModeEnabled;
        fTransform      = prevTransform;
        __atomic_store_n(&fTransformAtomic, prevTransform, __ATOMIC_RELEASE);
        publishActiveModeDimsLocked();
    }
    const bool finalHdrChanged = hdrChanged || modesetHdrChanged || (fHdrActive != prevHdrActive);
    const bool finalHdrActive = fHdrActive;
    const uint32_t finalTransform = fTransform;
    bool hdcpIsHpo = false, hdcpIsFrl = false;
    const rdna4hdcp::DisplayBinding hdcpBinding = buildHdcpBindingLocked(&hdcpIsHpo, &hdcpIsFrl);
    const bool hdcpConnected = fDisplayConnected && (rc == kIOReturnSuccess);
    IOLockUnlock(fFbLock);

    if (!depthOnly) {
        garnet::dcn::sharedDisplayHdcpController().onModesetComplete(
            0u, hdcpBinding, hdcpConnected, hdcpIsHpo, hdcpIsFrl);
        publishHdcpStateProperty();
    }

    syncHardwareVbl(true, drv);
    scheduleVblTimerIfEnabled();
    if (rc == kIOReturnSuccess &&
        (transformChanged || (fromWsaaFlush && (!haveRegTransform || regTransform != finalTransform)))) {
        publishTransformPropertiesUnlocked(finalTransform);
    } else if (rc != kIOReturnSuccess && fromWsaaFlush) {
        publishTransformPropertiesUnlocked(finalTransform);
        if (agdcSnap.valid) {
            rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        }
    }
    if (rc == kIOReturnSuccess && finalTransform != 0u) {
        suspendCursorForRotation(drv);
    } else if (rc == kIOReturnSuccess && prevTransform != 0u && finalTransform == 0u) {
        restoreCursorAfterRotation(drv);
    }
    drv->release();

    if (rc == kIOReturnSuccess) {
        if (agdcSnap.valid) {
            rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        }
        rdna4disp_on_mode_change();
        if (finalHdrChanged) {
            // Update DDC HDR10 state strictly OUTSIDE fFbLock.
            garnet_ddc_set_hdr_active(0u, finalHdrActive);
        }
        if (finalTransform == 0u && prevTransform == 0u) {
            reprogramCursorAfterModeset();
        }
        syncUclkWatchdog();
        syncHdrExitTimer();
    } else if (finalHdrChanged) {
        // Update DDC HDR10 state strictly OUTSIDE fFbLock even if modeset rolled back after HDR exit.
        garnet_ddc_set_hdr_active(0u, finalHdrActive);
    }
    return rc;
}

IODeviceMemory *AMDGarnetPrimaryFramebuffer::getApertureRange(IOPixelAperture aperture) {
    if (aperture != kIOFBSystemAperture || fConsolePhys == 0ull || fConsoleLen == 0ull) {
        return nullptr;
    }
    return IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(fConsolePhys),
                                     static_cast<IOByteCount>(fConsoleLen));
}

IODeviceMemory *AMDGarnetPrimaryFramebuffer::getVRAMRange(void) {
    if (fConsolePhys == 0ull || fConsoleLen == 0ull) return nullptr;
    return IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(fConsolePhys),
                                     static_cast<IOByteCount>(fConsoleLen));
}

IOReturn AMDGarnetPrimaryFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                                  IOTimingInformation *info) {
    if (!info || !fFbLock) return kIOReturnBadArgument;
    bzero(info, sizeof(*info));

    rdna4fbprimary::InstalledMode im {};
    rdna4fbprimary::TimingSpec ts {};
    rdna4fbprimary::BuiltinTimingWireInfo builtinWire {};
    bool isInstalled = false;
    bool ok = false;

    IOLockLock(fFbLock);
    isInstalled = rdna4fbprimary::installedModeForId(fModes, displayMode, &im);
    if (isInstalled) {
        ok = true;
    } else {
        ok = rdna4fbprimary::timingSpecForMode(fModes, displayMode, &ts);
        if (ok) {
            const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
            const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
            const bool isDp = fActiveOutput.found ? fActiveOutput.isDp : fIsDp;
            ok = rdna4fbprimary::builtinTimingWireInfoForMode(
                fModes, displayMode, sinkBpc, fLinkBpc, colorCap,
                canUpgradeLinkBpcLocked(), isDp, &builtinWire);
        }
    }
    IOLockUnlock(fFbLock);
    if (!ok) return kIOReturnBadArgument;

    info->flags = kIODetailedTimingValid;
    auto &d = info->detailedInfo.v2;
    if (isInstalled) {
        if (im.isScaled() || im.isRotated()) {
            info->flags |= kIOScalingInfoValid;
        }
        info->appleTimingID               = im.appleTimingId ? im.appleTimingId : kIOTimingIDInvalid;
        d.__reservedA[0]                  = im.modeId;
        d.__reservedA[1]                  = im.appleTimingId;
        d.scalerFlags                     = im.scalerFlags;
        d.horizontalScaled                = im.horizontalScaled;
        d.verticalScaled                  = im.verticalScaled;
        d.signalConfig                    = im.signalConfig;
        d.signalLevels                    = im.signalLevels;
        d.pixelClock                      = im.timing.pixelClockHz;
        d.minPixelClock                   = im.minPixelClockHz ? im.minPixelClockHz : im.timing.pixelClockHz;
        d.maxPixelClock                   = im.maxPixelClockHz ? im.maxPixelClockHz : im.timing.pixelClockHz;
        d.horizontalActive                = im.timing.width;
        d.horizontalBlanking              = im.timing.hBlank;
        d.horizontalSyncOffset            = im.timing.hSyncOffset;
        d.horizontalSyncPulseWidth        = im.timing.hSyncWidth;
        d.verticalActive                  = im.timing.height;
        d.verticalBlanking                = im.timing.vBlank;
        d.verticalSyncOffset              = im.timing.vSyncOffset;
        d.verticalSyncPulseWidth          = im.timing.vSyncWidth;
        d.horizontalSyncConfig            = im.timing.hPositive ? kIOSyncPositivePolarity : 0u;
        d.verticalSyncConfig              = im.timing.vPositive ? kIOSyncPositivePolarity : 0u;
        d.numLinks                        = im.numLinks ? im.numLinks : 1u;
        d.verticalBlankingExtension       = im.verticalBlankingExtension;
        d.pixelEncoding                   = im.color.pixelEncoding;
        d.bitsPerColorComponent           = im.color.bitsPerColorComponent;
        d.colorimetry                     = im.color.colorimetry;
        d.dynamicRange                    = im.color.dynamicRange;
        d.dscCompressedBitsPerPixel       = im.dscCompressedBitsPerPixel;
        d.dscSliceHeight                  = im.dscSliceHeight;
        d.dscSliceWidth                   = im.dscSliceWidth;
        uint8_t *rawDst = reinterpret_cast<uint8_t *>(&d);
        memcpy(rawDst + kV2MaxStretchOff, &im.vBlankMaxStretch, sizeof(im.vBlankMaxStretch));
        memcpy(rawDst + kV2MaxShrinkOff, &im.vBlankMaxShrink, sizeof(im.vBlankMaxShrink));
        return kIOReturnSuccess;
    }

    info->appleTimingID        = kIOTimingIDInvalid;
    // Leave signalConfig=0 for progressive digital timings: CoreDisplay CheckTimingWithRange rejects bit 0 (kIODigitalSignal).
    d.signalConfig             = 0u;
    d.pixelClock               = ts.pixelClockHz;
    d.minPixelClock            = ts.pixelClockHz;
    d.maxPixelClock            = ts.pixelClockHz;
    d.horizontalActive         = ts.hActive;
    d.horizontalBlanking       = ts.hBlank;
    d.horizontalSyncOffset     = ts.hSyncOffset;
    d.horizontalSyncPulseWidth = ts.hSyncWidth;
    d.verticalActive           = ts.vActive;
    d.verticalBlanking         = ts.vBlank;
    d.verticalSyncOffset       = ts.vSyncOffset;
    d.verticalSyncPulseWidth   = ts.vSyncWidth;
    d.horizontalSyncConfig     = ts.hPositive ? kIOSyncPositivePolarity : 0u;
    d.verticalSyncConfig       = ts.vPositive ? kIOSyncPositivePolarity : 0u;
    d.numLinks                 = builtinWire.numLinks;
    d.pixelEncoding            = builtinWire.color.pixelEncoding;
    d.bitsPerColorComponent    = builtinWire.color.bitsPerColorComponent;
    d.colorimetry              = builtinWire.color.colorimetry;
    d.dynamicRange             = builtinWire.color.dynamicRange;
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::validateDetailedTiming(void *description, IOByteCount descripSize) {
    if (!description || !fFbLock) return kIOReturnBadArgument;
    const bool isModeDesc = (descripSize == sizeof(IOFBDisplayModeDescription));
    if (!isModeDesc && descripSize != sizeof(IODetailedTimingInformationV2)) {
        return kIOReturnBadArgument;
    }

    // IOFBDisplayModeDescription is pack(4), placing detailedInfo.v2 at offset 44 (4-byte aligned);
    // copy through a properly aligned local IODetailedTimingInformationV2 to avoid UB.
    uint8_t *v2Bytes = static_cast<uint8_t *>(description) + (isModeDesc ? kModeDescV2Off : 0u);
    IODetailedTimingInformationV2 v2Local {};
    memcpy(&v2Local, v2Bytes, sizeof(v2Local));
    const rdna4fbprimary::DetailedTimingCandidate cand = candidate_from_v2(v2Local);

    rdna4fbprimary::InstalledMode validated {};
    bool ok = false;
    bool nativeSdr = false;
    bool desktopMetal = false;
    bool allow30 = false;
    uint16_t imgW = 0u, imgH = 0u;

    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    rdna4fbprimary::fbTelemetryRecordTiming(
        fTelem, 'V', v2Local.horizontalActive, v2Local.verticalActive,
        static_cast<uint32_t>(v2Local.pixelClock / 1000ULL),
        v2Local.pixelEncoding, v2Local.bitsPerColorComponent, v2Local.colorimetry, v2Local.dynamicRange);

    const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
    desktopMetal = desktopMetalBackedLocked();
    allow30 = allow30BitLocked();
    const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);
    const bool allowHdr10 = fHdrAdvOn && fHdr10Gate && allow30;
    const uint64_t maxPclk = compute_max_pixel_clock_hz(
        fActiveOutput, fDpcdCaps, fHdmiCaps, fMaxDispClkKhz, fMaxDppClkKhz);
    const rdna4fbprimary::TimingRangeCaps trCaps =
        rdna4fbprimary::buildTimingRangeCaps(sinkBpc, colorCap, fCtaCaps, maxPclk, 0ull, allowHdr10);

    rdna4fbprimary::DetailedTimingValidationCaps vcaps {};
    vcaps.maxPixelClockHz        = trCaps.maxPixelClockHz;
    vcaps.maxApertureBytes       = fConsoleLen;
    vcaps.consoleWidth           = fModes.consoleWidth;
    vcaps.consoleHeight          = fModes.consoleHeight;
    vcaps.consoleRowBytes        = fModes.consoleRowBytes;
    vcaps.limits                 = fModes.list.limits;
    vcaps.supportedPixelEncoding = trCaps.supportedPixelEncoding;
    vcaps.supportedBpc           = trCaps.supportedBitsPerColorComponent;
    vcaps.supportedColorimetry   = trCaps.supportedColorimetryModes;
    vcaps.supportedDynamicRange  = trCaps.supportedDynamicRangeModes;
    vcaps.allow30Bit             = allow30;
    const bool allowHdmiFrl = rdna4dcn::hdmiFrlAllowedFor(fActiveOutput.dig);
    const bool allowHdmiY420 = rdna4dcn::hdmiY420LatchedOn();
    bool hdmiDscCap = false;
    if (fActiveOutput.found && !fActiveOutput.isDp) {
        rdna4fbprimary::hdmiFrlTimingLimits(
            fHdmiCaps, fMaxDispClkKhz, fMaxDppClkKhz, allowHdmiFrl,
            /*allowDsc=*/allowHdmiFrl, /*allowDualDsc=*/true,
            nullptr, nullptr, &hdmiDscCap, allowHdmiY420);
    }
    vcaps.dscSupported           = (fActiveOutput.found && fActiveOutput.isDp &&
                                    fDpcdCaps.valid && fDpcdCaps.dscSupported) ||
                                   hdmiDscCap;
    vcaps.allowScaledModes       = desktopMetal && fModes.allowScaledModes;
    vcaps.smallBar               = !rdna4fbprimary::isFullBarDisplayAperture(fBar0Size);
    vcaps.allowRotate            = vcaps.allowScaledModes && fRotateAllowed;
    vcaps.allowVrr               = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;

    ok = rdna4fbprimary::validateDetailedTimingCandidate(cand, vcaps, &validated);
    nativeSdr = ok && rdna4fbprimary::isNativeSdrMode(
                          fModes, validated.timing.width, validated.timing.height,
                          validated.isScaled(), validated.isRotated(), validated.isHdr10());
    imgW  = fModes.imageWidthMm;
    imgH  = fModes.imageHeightMm;
    IOLockUnlock(fFbLock);

    publishAttrTelemetry();
    if (!ok) return kIOReturnUnsupported;

    if (v2Local.minPixelClock == 0ull) v2Local.minPixelClock = validated.minPixelClockHz;
    if (v2Local.maxPixelClock == 0ull) v2Local.maxPixelClock = validated.maxPixelClockHz;
    if (v2Local.numLinks == 0u)        v2Local.numLinks      = 1u;
    memcpy(v2Bytes, &v2Local, sizeof(v2Local));

    if (isModeDesc) {
        auto *modeDesc = static_cast<IOFBDisplayModeDescription *>(description);
        bzero(&modeDesc->info, sizeof(modeDesc->info));
        modeDesc->info.nominalWidth  = validated.nominalWidth();
        modeDesc->info.nominalHeight = validated.nominalHeight();
        modeDesc->info.refreshRate   = static_cast<IOFixed1616>(validated.timing.refresh1616());
        modeDesc->info.maxDepthIndex = allow30 ? 1 : 0;
        modeDesc->info.imageWidth    = imgW;
        modeDesc->info.imageHeight   = imgH;
        modeDesc->info.flags         = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                                       kDisplayModeValidForHiResFlag |
                                       (desktopMetal ? kDisplayModeAcceleratorBackedFlag : 0u);
        if (nativeSdr) {
            modeDesc->info.flags |= kDisplayModeNativeFlag;
        }
        modeDesc->timingInfo.flags |= kIODetailedTimingValid;
        if (validated.isScaled() || validated.isRotated()) {
            modeDesc->timingInfo.flags |= kIOScalingInfoValid;
        } else {
            modeDesc->timingInfo.flags &= ~kIOScalingInfoValid;
        }
    }
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setDetailedTimings(OSArray *array) {
    if (!fFbLock) return kIOReturnNotReady;
    struct SetTimingsScratch {
        rdna4_agdc_port_state agdcSnap;
        uint16_t acceptedSrcIdx[rdna4fbprimary::kMaxInstalledModes];
        IODetailedTimingInformationV2 tLocal;
    };
    struct ScopedSetTimingsScratch {
        SetTimingsScratch *ptr { nullptr };
        ~ScopedSetTimingsScratch() {
            if (ptr) IOFree(ptr, sizeof(SetTimingsScratch));
        }
    } scGuard { static_cast<SetTimingsScratch *>(IOMalloc(sizeof(SetTimingsScratch))) };
    if (!scGuard.ptr) return kIOReturnNoMemory;
    bzero(scGuard.ptr, sizeof(SetTimingsScratch));
    rdna4_agdc_port_state &agdcSnap = scGuard.ptr->agdcSnap;

    if (!array) {
        bool resetCurrent = false;
        IOLockLock(fFbLock);
        rdna4fbprimary::clearInstalledModes(fModes);
        rdna4edidmodes::DetailedTiming curTmp {};
        if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTmp)) {
            fCurrentMode = static_cast<IODisplayModeID>(fModes.activeModeId);
            if (!fHdrMetaValid && !fHdrActive) fHdrRequested = false;
            resetCurrent = true;
            agdcSnap = make_primary_agdc_state(
                fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
                fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
                fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
                desktopMetalBackedLocked());
        }
        if (!rdna4fbprimary::modeForId(fModes, fHwCommittedMode, &curTmp)) {
            fHwCommittedMode = static_cast<IODisplayModeID>(fModes.activeModeId);
        }
        if (fCurrentDepth != 0 && !allow30BitLocked()) {
            fCurrentDepth = 0;
        }
        const uint64_t prevDims = __atomic_load_n(&fActiveModeDims, __ATOMIC_ACQUIRE);
        publishActiveModeDimsLocked();
        const bool dimsChanged = (__atomic_load_n(&fActiveModeDims, __ATOMIC_ACQUIRE) != prevDims);
        const bool wsaaDefer = rdna4fbprimary::wsaa_state_is_defer(fWsaaState);
        IOLockUnlock(fFbLock);
        if (resetCurrent && agdcSnap.valid) {
            rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        }
        if (dimsChanged) {
            if (wsaaDefer) markCursorNeedsProgram();
            else reprogramCursorAfterModeset();
        }
        removeProperty(kIOFBDetailedTimingsKey);
        return kIOReturnSuccess;
    }

    bool sawAny = false;
    bool resetCurrent = false;
    uint16_t (&acceptedSrcIdx)[rdna4fbprimary::kMaxInstalledModes] = scGuard.ptr->acceptedSrcIdx;
    for (size_t k = 0u; k < rdna4fbprimary::kMaxInstalledModes; ++k) acceptedSrcIdx[k] = 0xFFFFu;
    size_t acceptedCount = 0u;
    const unsigned int n = array->getCount();

    IOLockLock(fFbLock);
    syncAccelUnavailableLocked();
    rdna4fbprimary::clearInstalledModes(fModes);

    const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
    const bool allow30 = allow30BitLocked();
    const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);
    const bool allowHdr10 = fHdrAdvOn && fHdr10Gate && allow30;
    const uint64_t maxPclk = compute_max_pixel_clock_hz(
        fActiveOutput, fDpcdCaps, fHdmiCaps, fMaxDispClkKhz, fMaxDppClkKhz);
    const rdna4fbprimary::TimingRangeCaps trCaps =
        rdna4fbprimary::buildTimingRangeCaps(sinkBpc, colorCap, fCtaCaps, maxPclk, 0ull, allowHdr10);

    rdna4fbprimary::DetailedTimingValidationCaps vcaps {};
    vcaps.maxPixelClockHz        = trCaps.maxPixelClockHz;
    vcaps.maxApertureBytes       = fConsoleLen;
    vcaps.consoleWidth           = fModes.consoleWidth;
    vcaps.consoleHeight          = fModes.consoleHeight;
    vcaps.consoleRowBytes        = fModes.consoleRowBytes;
    vcaps.limits                 = fModes.list.limits;
    vcaps.supportedPixelEncoding = trCaps.supportedPixelEncoding;
    vcaps.supportedBpc           = trCaps.supportedBitsPerColorComponent;
    vcaps.supportedColorimetry   = trCaps.supportedColorimetryModes;
    vcaps.supportedDynamicRange  = trCaps.supportedDynamicRangeModes;
    vcaps.allow30Bit             = allow30;
    const bool allowHdmiFrl = rdna4dcn::hdmiFrlAllowedFor(fActiveOutput.dig);
    const bool allowHdmiY420 = rdna4dcn::hdmiY420LatchedOn();
    bool hdmiDscCap = false;
    if (fActiveOutput.found && !fActiveOutput.isDp) {
        rdna4fbprimary::hdmiFrlTimingLimits(
            fHdmiCaps, fMaxDispClkKhz, fMaxDppClkKhz, allowHdmiFrl,
            /*allowDsc=*/allowHdmiFrl, /*allowDualDsc=*/true,
            nullptr, nullptr, &hdmiDscCap, allowHdmiY420);
    }
    vcaps.dscSupported           = (fActiveOutput.found && fActiveOutput.isDp &&
                                    fDpcdCaps.valid && fDpcdCaps.dscSupported) ||
                                   hdmiDscCap;
    vcaps.allowScaledModes       = desktopMetalBackedLocked() && fModes.allowScaledModes;
    vcaps.smallBar               = !rdna4fbprimary::isFullBarDisplayAperture(fBar0Size);
    vcaps.allowRotate            = vcaps.allowScaledModes && fRotateAllowed;
    vcaps.allowVrr               = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;

    for (unsigned int i = 0u; i < n && i < 2048u && fModes.installedCount < rdna4fbprimary::kMaxInstalledModes; ++i) {
        OSData *d = OSDynamicCast(OSData, array->getObject(i));
        if (!d || !d->getBytesNoCopy()) continue;
        const unsigned int dlen = d->getLength();
        size_t v2Off = 0u;
        if (dlen == sizeof(IOFBDisplayModeDescription)) {
            v2Off = kModeDescV2Off;
        } else if (dlen >= sizeof(IODetailedTimingInformationV2)) {
            v2Off = 0u;
        } else {
            continue;
        }
        IODetailedTimingInformationV2 &tLocal = scGuard.ptr->tLocal;
        bzero(&tLocal, sizeof(tLocal));
        memcpy(&tLocal, static_cast<const uint8_t *>(d->getBytesNoCopy()) + v2Off, sizeof(tLocal));
        sawAny = true;
        if (i < 32u) {
            rdna4fbprimary::fbTelemetryRecordTiming(
                fTelem, 'D', tLocal.horizontalActive, tLocal.verticalActive,
                static_cast<uint32_t>(tLocal.pixelClock / 1000ULL),
                tLocal.pixelEncoding, tLocal.bitsPerColorComponent,
                tLocal.colorimetry, tLocal.dynamicRange);
        }
        rdna4fbprimary::InstalledMode im {};
        size_t slot = 0u;
        if (rdna4fbprimary::validateDetailedTimingCandidate(candidate_from_v2(tLocal), vcaps, &im) &&
            im.modeId != 0u &&
            rdna4fbprimary::upsertInstalledMode(fModes, im, &slot) &&
            slot < rdna4fbprimary::kMaxInstalledModes) {
            acceptedSrcIdx[slot] = static_cast<uint16_t>(i);
        }
    }
    acceptedCount = fModes.installedCount;

    rdna4edidmodes::DetailedTiming curTmp {};
    if (!rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTmp)) {
        fCurrentMode = static_cast<IODisplayModeID>(fModes.activeModeId);
        if (!fHdrMetaValid && !fHdrActive) fHdrRequested = false;
        resetCurrent = true;
        agdcSnap = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30, fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());
    }
    if (!rdna4fbprimary::modeForId(fModes, fHwCommittedMode, &curTmp)) {
        fHwCommittedMode = static_cast<IODisplayModeID>(fModes.activeModeId);
    }
    const uint64_t prevDims = __atomic_load_n(&fActiveModeDims, __ATOMIC_ACQUIRE);
    publishActiveModeDimsLocked();
    const bool dimsChanged = (__atomic_load_n(&fActiveModeDims, __ATOMIC_ACQUIRE) != prevDims);
    const bool wsaaDefer = rdna4fbprimary::wsaa_state_is_defer(fWsaaState);
    IOLockUnlock(fFbLock);

    if (dimsChanged) {
        if (wsaaDefer) markCursorNeedsProgram();
        else reprogramCursorAfterModeset();
    }

    if (acceptedCount > 0u) {
        if (OSArray *filtered = OSArray::withCapacity(static_cast<unsigned int>(acceptedCount))) {
            for (size_t k = 0u; k < acceptedCount; ++k) {
                if (acceptedSrcIdx[k] < n) {
                    if (OSObject *obj = array->getObject(acceptedSrcIdx[k])) {
                        filtered->setObject(obj);
                    }
                }
            }
            if (filtered->getCount() > 0u) {
                setProperty(kIOFBDetailedTimingsKey, filtered);
            } else {
                removeProperty(kIOFBDetailedTimingsKey);
            }
            filtered->release();
        }
    } else {
        removeProperty(kIOFBDetailedTimingsKey);
    }
    if (resetCurrent && agdcSnap.valid) {
        rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
    }
    if (sawAny) publishAttrTelemetry();
    // Mode catalog installation does NOT activate HDR10; setDisplayMode() activates HDR10 when selected.
    return kIOReturnSuccess;
}

IOItemCount AMDGarnetPrimaryFramebuffer::getConnectionCount(void) {
    return 1u;
}

IOReturn AMDGarnetPrimaryFramebuffer::handlePowerStateTransitionUnlocked(IOSelect attribute,
                                                                         uintptr_t value) {
    const uint32_t next = (static_cast<uint32_t>(value) > 2u) ? 2u : static_cast<uint32_t>(value);
    const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
    const bool hwAllowed = rdna4fbprimary::dpms_hw_allowed(
        stopping,
        __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u,
        garnet_primary_fb_transitions_blocked(),
        true);
    IOLockLock(fFbLock);
    const uint32_t prev = fPowerState;
    const auto evPlan = rdna4fbprimary::plan_fb_power_events(prev, next);
    rdna4fbprimary::fbTelemetryRecordAttr(fTelem, 'S', attribute, static_cast<uint64_t>(value));
    if (rdna4fbprimary::wsaa_defer_should_clear_on_power_attr(attribute, static_cast<uint64_t>(value))) {
        resetWsaaDeferStateLocked();
    }
    IOLockUnlock(fFbLock);
    // IOFramebuffer::handleEvent() updates IOGraphicsFamily/IOAcceleratorFamily2 software
    // state on IOGraphicsWorkLoop and must not be gated on hwAllowed/fSystemSleeping.
    if (!stopping) {
        if (evPlan.preWillPowerOff) (void)fbParentHandleEvent(this, kIOFBNotifyWillPowerOff, nullptr);
        if (evPlan.preWillSleep)    (void)fbParentHandleEvent(this, kIOFBNotifyWillSleep, reinterpret_cast<void *>(1));
        if (evPlan.preWillPowerOn)  (void)fbParentHandleEvent(this, kIOFBNotifyWillPowerOn, nullptr);
    }

    IOLockLock(fFbLock);
    const bool wasBlank = fDpmsBlanked;
    fPowerState = next;
    __atomic_store_n(&fPowerStateAtomic, next, __ATOMIC_RELEASE);
    const bool blank = !rdna4dpms::should_be_on(fPowerState, fConnPower);
    bool dpmsColdWoke = false;
    bool dpmsColdHdrActive = false;
    IOReturn rc = kIOReturnSuccess;
    if (hwAllowed) {
        rc = applyDpmsLocked(blank, &dpmsColdWoke, &dpmsColdHdrActive);
    } else {
        fDpmsBlanked = blank;
        __atomic_store_n(&fDpmsBlankedAtomic, blank ? 1u : 0u, __ATOMIC_RELEASE);
        if (!blank) clearCursorDpmsSuspended(/*invalidateVram=*/false);
    }
    IOLockUnlock(fFbLock);
    if (hwAllowed) {
        if (!blank && wasBlank && rc == kIOReturnSuccess) {
            garnet::dcn::sharedDisplayHdcpController().onDpmsWake(0u);
            publishHdcpStateProperty();
        } else if (blank) {
            publishHdcpStateProperty();
        }
        if (dpmsColdWoke) {
            GarnetDriver *drv = retainOwnerDriver();
            finishColdWakeUnlocked(drv, dpmsColdHdrActive);
            if (drv) drv->release();
        }
        if (!blank && wasBlank && rc == kIOReturnSuccess) {
            syncGammaForDisplayTransition(false);
            if (GarnetDriver *drv = retainOwnerDriver()) {
                rdna4dcn::autoSecondaryOnPrimaryDpmsUnblank(drv);
                drv->release();
            }
        }
        // A wake that failed stays blanked: keep delivering VBL to DisplayPipe until the retry.
        scheduleVblTimerIfEnabled(/*beginBlankDrain=*/(blank && !wasBlank) ||
                                  (!blank && rc != kIOReturnSuccess));
        syncWakeRetry();
        syncUclkWatchdog();
        syncHdrExitTimer();
    }
    if (!stopping) {
        if (evPlan.postDidPowerOff) (void)fbParentHandleEvent(this, kIOFBNotifyDidPowerOff, nullptr);
        if (evPlan.postDidWake)     (void)fbParentHandleEvent(this, kIOFBNotifyDidWake, reinterpret_cast<void *>(1));
        if (evPlan.postDidPowerOn)  (void)fbParentHandleEvent(this, kIOFBNotifyDidPowerOn, nullptr);
    }
    return rc;
}

IOReturn AMDGarnetPrimaryFramebuffer::handleSystemPowerAttrUnlocked(uintptr_t value) {
    IOLockLock(fFbLock);
    rdna4fbprimary::fbTelemetryRecordAttr(fTelem, 'S', kIOSystemPowerAttribute, static_cast<uint64_t>(value));
    const auto act = rdna4fbprimary::classify_system_power_attr(static_cast<uint64_t>(value));
    if (act == rdna4fbprimary::SystemPowerAttrAction::ShutdownQuiesce ||
        act == rdna4fbprimary::SystemPowerAttrAction::SleepQuiesce) {
        fSystemPowerState = 0u;
        resetWsaaDeferStateLocked();
    } else if (act == rdna4fbprimary::SystemPowerAttrAction::WakeResume) {
        fSystemPowerState = 1u;
        if (rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
            resetWsaaDeferStateLocked();
        }
    }
    IOLockUnlock(fFbLock);

    if (act == rdna4fbprimary::SystemPowerAttrAction::ShutdownQuiesce) {
        onSystemShutdown(nullptr, static_cast<uint32_t>(value));
        return kIOReturnSuccess;
    }
    if (act == rdna4fbprimary::SystemPowerAttrAction::SleepQuiesce) {
        return kIOReturnSuccess;
    }
    if (act == rdna4fbprimary::SystemPowerAttrAction::WakeResume) {
        refreshPmBootPropertiesUnlocked(/*publishBootHandoff=*/false);
        return kIOReturnSuccess;
    }
    return fbSuperSetAttribute(this, kIOSystemPowerAttribute, value);
}

IOReturn AMDGarnetPrimaryFramebuffer::ingestSecondaryDataPacketLocked(const uint8_t *raw, size_t len) {
    rdna4fbprimary::SdpPacketRecord rec {};
    if (!rdna4fbprimary::validate_sdp_packet(raw, len, &rec)) {
        return kIOReturnBadArgument;
    }
    fLastSdp = rec;
    ++fSdpIngestCount;
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::setAttribute(IOSelect attribute, uintptr_t value) {
    if (!fFbLock) return kIOReturnNotReady;
    if (const char *gammaKey = gammaScalePropertyKey(attribute)) {
        return setProperty(gammaKey, static_cast<uint64_t>(value), 32)
                   ? kIOReturnSuccess
                   : kIOReturnNotWritable;
    }
    if (attribute == kIOPowerStateAttribute) {
        return handlePowerStateTransitionUnlocked(attribute, value);
    }
    if (attribute == kIOPowerAttribute) {
        // Preserve IOFramebuffer::setAttribute('powr') base forwarding for IODisplay DPMS;
        // fall back to direct DPMS transition only if base returns kIOReturnUnsupported.
        const IOReturn baseRc = fbSuperSetAttribute(this, attribute, value);
        if (baseRc != kIOReturnUnsupported) {
            return baseRc;
        }
        return handlePowerStateTransitionUnlocked(attribute, value);
    }
    if (attribute == kIOSystemPowerAttribute) {
        return handleSystemPowerAttrUnlocked(value);
    }
    if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcp ||
        attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
        IOLockLock(fFbLock);
        rdna4fbprimary::fbTelemetryRecordAttr(fTelem, 'S', attribute, static_cast<uint64_t>(value));
        IOLockUnlock(fFbLock);
        return handleHdcpSetAttrUnlocked(attribute, value);
    }

    IOLockLock(fFbLock);
    rdna4fbprimary::fbTelemetryRecordAttr(fTelem, 'S', attribute, static_cast<uint64_t>(value));
    if (attribute == rdna4fbprimary::kFbAttrWsrv || attribute == rdna4fbprimary::kFbAttrWsaa) {
        // No watchdog here: a late Defer exit must still commit what was staged.
        const auto wsaaAct = rdna4fbprimary::classify_wsaa_transition(
            fWsaaState, static_cast<uint64_t>(value));
        if (wsaaAct == rdna4fbprimary::WsaaTransitionAction::Invalid) {
            IOLockUnlock(fFbLock);
            return kIOReturnBadArgument;
        }
        const uint32_t nextState = static_cast<uint32_t>(value);
        const bool nextTransactional = ((value & rdna4fbprimary::kWsaaTransactionalBit) != 0u);
        const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
        const bool blocked = garnet_primary_fb_transitions_blocked();
        const bool dpmsBlanked = fDpmsBlanked;

        if (stopping) {
            resetWsaaDeferStateLocked();
            IOLockUnlock(fFbLock);
            return kIOReturnNotReady;
        }

        if (wsaaAct == rdna4fbprimary::WsaaTransitionAction::AbortDefer) {
            const bool hadStagedMode = fWsaaDeferredModePending;
            rdna4_agdc_port_state agdcSnap {};
            uint32_t rolledTransform = fTransform;
            if (hadStagedMode) {
                rollbackStagedWsaaStateLocked(&agdcSnap);
                rolledTransform = fTransform;
            }
            fWsaaState = nextState;
            fWsaaTransactional = nextTransactional;
            fWsaaDeferredModePending = false;
            fWsaaDeferredGammaPending = false;
            fWsaaDeferEnterNs = 0ull;
            setWsaaDeferAtomic(false);
            const bool doCursorFlush = !dpmsBlanked && !blocked;
            IOLockUnlock(fFbLock);

            if (hadStagedMode) {
                publishTransformPropertiesUnlocked(rolledTransform);
                if (agdcSnap.valid) {
                    rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
                }
            }
            if (doCursorFlush) {
                flushDeferredCursorAfterWsaa();
            }
            return kIOReturnSuccess;
        }

        if (blocked) {
            if (wsaaAct == rdna4fbprimary::WsaaTransitionAction::CommitFlush) {
                // Refuse commit while system transitions are blocked without mutating
                // fWsaaState or losing fWsaaDeferredModePending; never latch Defer.
                setWsaaDeferAtomic(false);
                IOLockUnlock(fFbLock);
                return kIOReturnNotReady;
            }
            if (wsaaAct == rdna4fbprimary::WsaaTransitionAction::EnterDefer ||
                rdna4fbprimary::wsaa_state_is_defer(nextState)) {
                setWsaaDeferAtomic(false);
                IOLockUnlock(fFbLock);
                return kIOReturnNotReady;
            }
            fWsaaState = nextState;
            fWsaaTransactional = nextTransactional;
            setWsaaDeferAtomic(false);
            IOLockUnlock(fFbLock);
            return kIOReturnSuccess;
        }

        if (wsaaAct == rdna4fbprimary::WsaaTransitionAction::CommitFlush) {
            if (dpmsBlanked) {
                // Display is DPMS-blanked: leave fWsaaDeferredModePending intact so DPMS wake
                // retrains the staged mode, and release WSAA flip gating cleanly.
                fWsaaState = nextState;
                fWsaaTransactional = nextTransactional;
                fWsaaDeferredGammaPending = false;
                fWsaaDeferEnterNs = 0ull;
                setWsaaDeferAtomic(false);
                IOLockUnlock(fFbLock);
                return kIOReturnSuccess;
            }
            if (fWsaaDeferredModePending) {
                // Increment fTransitionCount before unlocking fFbLock so drainSystemTransitions()
                // waits for the in-flight commit, and keep fWsaaState / fWsaaDeferredModePending
                // unmutated until commitDisplayModeUnlocked() succeeds.
                const IODisplayModeID flushMode = fCurrentMode;
                const IOIndex flushDepth = fCurrentDepth;
                __atomic_fetch_add(&fTransitionCount, 1u, __ATOMIC_ACQ_REL);
                setWsaaDeferAtomic(true);
                IOLockUnlock(fFbLock);

                const IOReturn rc = commitDisplayModeUnlocked(
                    flushMode, flushDepth, /*fromWsaaFlush=*/true,
                    /*transitionAlreadyCounted=*/true);

                bool replayGamma = false;
                bool doCursorFlush = false;
                IOLockLock(fFbLock);
                const bool nowStopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
                const bool nowBlocked = garnet_primary_fb_transitions_blocked();
                if (nowStopping) {
                    resetWsaaDeferStateLocked();
                } else if (rc == kIOReturnSuccess) {
                    fWsaaState = nextState;
                    fWsaaTransactional = nextTransactional;
                    fWsaaDeferredModePending = false;
                    replayGamma = fWsaaDeferredGammaPending && !fHdrActive && !fDpmsBlanked && !nowBlocked;
                    fWsaaDeferredGammaPending = false;
                    fWsaaDeferEnterNs = 0ull;
                    setWsaaDeferAtomic(false);
                    doCursorFlush = !fDpmsBlanked && !nowBlocked;
                } else {
                    // Commit failed and rolled back to fHwCommitted*: exit Defer cleanly to
                    // nextState so subsequent setDisplayMode() calls from WindowServer commit
                    // to hardware instead of being silently swallowed into a stale Defer state.
                    fWsaaState = nextState;
                    fWsaaTransactional = nextTransactional;
                    fWsaaDeferredModePending = false;
                    fWsaaDeferredGammaPending = false;
                    fWsaaDeferEnterNs = 0ull;
                    setWsaaDeferAtomic(false);
                    doCursorFlush = !fDpmsBlanked && !nowBlocked;
                }
                IOLockUnlock(fFbLock);

                if (replayGamma) {
                    syncGammaForDisplayTransition(false);
                }
                if (doCursorFlush) {
                    flushDeferredCursorAfterWsaa();
                }
                return rc;
            }

            // Defer exit with no staged mode change: replay any staged SDR gamma and cursor.
            fWsaaState = nextState;
            fWsaaTransactional = nextTransactional;
            const bool replayGamma = fWsaaDeferredGammaPending && !fHdrActive;
            fWsaaDeferredGammaPending = false;
            fWsaaDeferEnterNs = 0ull;
            setWsaaDeferAtomic(false);
            IOLockUnlock(fFbLock);

            if (replayGamma) {
                syncGammaForDisplayTransition(false);
            }
            flushDeferredCursorAfterWsaa();
            return kIOReturnSuccess;
        }

        // EnterDefer / ActiveOnly / NoChange (unblocked, not stopping).
        fWsaaState = nextState;
        fWsaaTransactional = nextTransactional;
        const bool deferNow = rdna4fbprimary::wsaa_state_is_defer(fWsaaState);
        if (deferNow) {
            if (fWsaaDeferEnterNs == 0ull) {
                const uint64_t nowNs = fb_now_ns();
                fWsaaDeferEnterNs = (nowNs != 0ull) ? nowNs : 1ull;
            }
        } else {
            fWsaaDeferEnterNs = 0ull;
        }
        setWsaaDeferAtomic(deferNow);
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    IOLockUnlock(fFbLock);

    if (attribute == kIOFBVariableRefreshRate || attribute == rdna4fbprimary::kFbAttrVrrState) {
        GarnetDriver *drv = retainOwnerDriver();
        bool wantVrr = false;
        bool needWatchdog = false;
        IOReturn rc = kIOReturnUnsupported;
        IOLockLock(fFbLock);
        if (rdna4vrr::vrrAttributeSetAllowed(fVrr.gateEnabled, fVrr.caps,
                                             static_cast<uint64_t>(value), &wantVrr)) {
            rc = applyVrrOsToggleLocked(drv, wantVrr, /*fromAttr=*/true, &needWatchdog);
        }
        IOLockUnlock(fFbLock);
        if (drv) drv->release();
        if (needWatchdog) syncUclkWatchdog();
        return rc;
    }

    if (attribute == rdna4fbprimary::kFbAttrDsdp) {
        // Never dereference unvalidated scalar pointers from setAttribute; value == 0 clears cached SDP.
        if (value != 0u) return kIOReturnUnsupported;
        IOLockLock(fFbLock);
        fLastSdp = rdna4fbprimary::SdpPacketRecord {};
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }

    if (attribute == rdna4fbprimary::kFbAttrTransform) {
        uint32_t nextRot = rdna4fbprimary::kRotate0;
        const bool validRot = rdna4fbprimary::normalize_iofb_transform_checked(
            static_cast<uint32_t>(value), &nextRot);
        uint32_t prevRot = 0u;
        bool allowed = false;
        bool wsaaDefer = false;
        IOLockLock(fFbLock);
        allowed = fRotateAllowed && desktopMetalBackedLocked();
        if (allowed && validRot) {
            prevRot = fTransform;
            fTransform = nextRot;
            __atomic_store_n(&fTransformAtomic, nextRot, __ATOMIC_RELEASE);
            wsaaDefer = rdna4fbprimary::wsaa_state_is_defer(fWsaaState);
            if (wsaaDefer) {
                fWsaaDeferredModePending = true;
            } else {
                fHwCommittedTransform = nextRot;
            }
        } else {
            allowed = false;
        }
        IOLockUnlock(fFbLock);
        if (!allowed) {
            return validRot ? kIOReturnUnsupported : kIOReturnBadArgument;
        }
        setProperty("IOFBTransform", static_cast<uint64_t>(nextRot), 32);
        setProperty("Garnet,RotationDeg",
                    static_cast<uint64_t>(rdna4fbprimary::rotate_degrees(nextRot)), 32);
        if (!wsaaDefer) {
            GarnetDriver *drv = retainOwnerDriver();
            if (nextRot != 0u) suspendCursorForRotation(drv);
            else if (prevRot != 0u) restoreCursorAfterRotation(drv);
            if (drv) drv->release();
        }
        return kIOReturnSuccess;
    }

    if (attribute == kIOFBHDRMetaDataAttribute) {
        if (!fHdrAdvOn) return fbSuperSetAttribute(this, attribute, value);
        // Reject non-zero scalar pointers from setAttribute; callers must use setProperties("Garnet,HdrMetaV1").
        if (value != 0u) return kIOReturnUnsupported;
        bool hdrChanged = false, hdrActive = false;
        IOLockLock(fFbLock);
        fHdrMetaValid = false;
        fHdrRequested = false;
        fHdrPayloadDirty = false;
        fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
        rdna4fbprimary::fbTelemetryRecordHdrm(fTelem, false);
        if (rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
            fWsaaDeferredModePending = true;
        } else {
            syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
            fHwCommittedHdrReq          = fHdrRequested;
            fHwCommittedHdrMetaValid    = fHdrMetaValid;
            fHwCommittedHdrRefWhiteNits = __atomic_load_n(&fHdrRefWhiteNits, __ATOMIC_ACQUIRE);
            fHwCommittedHdrMeta         = fHdrMeta;
        }
        const rdna4_agdc_port_state agdcSnap = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());
        IOLockUnlock(fFbLock);
        rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        if (hdrChanged) {
            garnet_ddc_set_hdr_active(0u, hdrActive);
        }
        syncHdrExitTimer();
        return kIOReturnSuccess;
    }
    return fbSuperSetAttribute(this, attribute, value);
}

IOReturn AMDGarnetPrimaryFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value) {
    if (!fFbLock) return kIOReturnNotReady;
    if (attribute == kIOHardwareCursorAttribute) {
        uint32_t regTransform = rdna4fbprimary::kRotate0;
        const bool haveReg = fRotateAllowed && readRegistryTransformUnlocked(&regTransform);
        const uint32_t curTransform = __atomic_load_n(&fTransformAtomic, __ATOMIC_ACQUIRE);
        const uint32_t effTransform = (curTransform != rdna4fbprimary::kRotate0)
                                          ? curTransform
                                          : (haveReg ? regTransform : rdna4fbprimary::kRotate0);
        const bool hwCursorOk = rdna4fbprimary::cursor_hw_advertised(
            __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u,
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u,
            effTransform);
        if (value) *value = hwCursorOk ? 1u : 0u;
        return kIOReturnSuccess;
    }
    if (const char *gammaKey = gammaScalePropertyKey(attribute)) {
        OSNumber *num = OSDynamicCast(OSNumber, getProperty(gammaKey));
        if (!num) return kIOReturnNotReadable;
        if (value) *value = num->unsigned32BitValue();
        return kIOReturnSuccess;
    }
    IOLockLock(fFbLock);
    rdna4fbprimary::fbTelemetryRecordAttr(fTelem, 'G', attribute, 0ull);
    if (attribute == kIOPowerAttribute || attribute == kIOPowerStateAttribute) {
        if (value) *value = fPowerState;
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kIOSystemPowerAttribute) {
        if (value) *value = fSystemPowerState;
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kIOVRAMSaveAttribute) {
        if (value) *value = rdna4fbprimary::vram_save_attribute_value(fOwnsBootConsole, fDisplayConnected);
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrWsrv || attribute == rdna4fbprimary::kFbAttrWsaa) {
        if (value) *value = static_cast<uintptr_t>(fWsaaState);
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kIOFBVariableRefreshRate) {
        uint64_t vrrVal = 0ull;
        const bool ok = rdna4vrr::vrrAttributeGet(
            fVrr.gateEnabled, fVrr.caps, fVrr.osEnabled, fVrr.active, &vrrVal);
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(vrrVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrVrrState) {
        const bool ok = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;
        const uint64_t vrrsVal = rdna4fbprimary::encode_vrrs_state(
            fVrr.gateEnabled, fVrr.caps.valid, fVrr.caps.supported,
            fVrr.osEnabled, fVrr.active, __atomic_load_n(&fFams2Live, __ATOMIC_ACQUIRE) != 0u);
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(vrrsVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrFsRate) {
        const bool ok = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;
        uint32_t nominalHz = fVrr.caps.vMaxHz;
        rdna4edidmodes::DetailedTiming curTiming {};
        if (rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming)) {
            nominalHz = (curTiming.refreshMilliHz() + 500u) / 1000u;
        }
        const uint64_t fsrtVal = rdna4fbprimary::encode_fsrt_rate_info(
            fVrr.caps.vMinHz, fVrr.caps.vMaxHz, nominalHz, fVrr.active);
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(fsrtVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrTxInfo) {
        const uint64_t txniVal = rdna4fbprimary::encode_txni_info(
            activeOtg(), static_cast<uint32_t>(fCurrentDepth),
            fDisplayConnected, fDpmsBlanked,
            rdna4fbprimary::wsaa_state_is_defer(fWsaaState),
            fHdrActive, fVrr.active, fDscOn, fOdmCombined,
            rdna4disp_is_armed(), fModeGeneration);
        IOLockUnlock(fFbLock);
        if (value) *value = static_cast<uintptr_t>(txniVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrDsdp) {
        const uint64_t dsdpVal = rdna4fbprimary::encode_dsdp_attr_value(
            fLastSdp.valid, fLastSdp.packetType, fSdpIngestCount);
        IOLockUnlock(fFbLock);
        if (value) *value = static_cast<uintptr_t>(dsdpVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrTriageState) {
        IOLockUnlock(fFbLock);
        rdna4fbprimary::PrimaryFbTriageData td {};
        if (!getTriageData(&td, nullptr, 0u)) return kIOReturnNotReady;
        if (value) *value = static_cast<uintptr_t>(rdna4fbprimary::encode_triage_state_word(td));
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrTransform) {
        const bool ok = fRotateAllowed && desktopMetalBackedLocked();
        const uint32_t curRot = fTransform;
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(curRot);
        return kIOReturnSuccess;
    }
    if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcp ||
        attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
        IOLockUnlock(fFbLock);
        return handleHdcpGetAttrUnlocked(attribute, value);
    }
    if (attribute == rdna4fbprimary::kFbAttrHdcpStatus) {
        IOLockUnlock(fFbLock);
        return handleHdcpGetAttrUnlocked(garnet::dcn::hdcp_hw::kAttrLimitHdcpState, value);
    }
    IOLockUnlock(fFbLock);
    return fbSuperGetAttribute(this, attribute, value);
}

IOReturn AMDGarnetPrimaryFramebuffer::setAttributeForConnection(IOIndex connectIndex,
                                                                IOSelect attribute,
                                                                uintptr_t value) {
    if (connectIndex != 0) return kIOReturnBadArgument;
    if (!fFbLock) return kIOReturnNotReady;
    IOLockLock(fFbLock);
    rdna4fbprimary::fbTelemetryRecordAttr(fTelem, 's', attribute, static_cast<uint64_t>(value));
    if (attribute == kConnectionPower) {
        const bool wasBlank = fDpmsBlanked;
        fConnPower = static_cast<uint32_t>(value);
        const bool blank = !rdna4dpms::should_be_on(fPowerState, fConnPower);
        const bool hwAllowed = rdna4fbprimary::dpms_hw_allowed(
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u,
            __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u,
            garnet_primary_fb_transitions_blocked(),
            true);
        bool dpmsColdWoke = false;
        bool dpmsColdHdrActive = false;
        IOReturn rc = kIOReturnSuccess;
        if (hwAllowed) {
            rc = applyDpmsLocked(blank, &dpmsColdWoke, &dpmsColdHdrActive);
        } else {
            fDpmsBlanked = blank;
            __atomic_store_n(&fDpmsBlankedAtomic, blank ? 1u : 0u, __ATOMIC_RELEASE);
            if (!blank) clearCursorDpmsSuspended(/*invalidateVram=*/false);
        }
        IOLockUnlock(fFbLock);
        if (hwAllowed) {
            if (!blank && wasBlank && rc == kIOReturnSuccess) {
                garnet::dcn::sharedDisplayHdcpController().onDpmsWake(0u);
                publishHdcpStateProperty();
            } else if (blank) {
                publishHdcpStateProperty();
            }
            if (dpmsColdWoke) {
                GarnetDriver *drv = retainOwnerDriver();
                finishColdWakeUnlocked(drv, dpmsColdHdrActive);
                if (drv) drv->release();
            }
            if (!blank && wasBlank && rc == kIOReturnSuccess) {
                syncGammaForDisplayTransition(false);
                if (GarnetDriver *drv = retainOwnerDriver()) {
                    rdna4dcn::autoSecondaryOnPrimaryDpmsUnblank(drv);
                    drv->release();
                }
            }
            // A wake that failed stays blanked: keep delivering VBL to DisplayPipe until the retry.
            scheduleVblTimerIfEnabled(/*beginBlankDrain=*/(blank && !wasBlank) ||
                                      (!blank && rc != kIOReturnSuccess));
            syncWakeRetry();
            syncUclkWatchdog();
            syncHdrExitTimer();
        }
        return rc;
    }
    if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcp ||
        attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
        IOLockUnlock(fFbLock);
        return handleHdcpSetAttrUnlocked(attribute, value);
    }
    if (attribute == kConnectionColorMode) {
        const bool ok = rdna4fbprimary::connectionColorModeRequestAllowed(static_cast<uint64_t>(value));
        IOLockUnlock(fFbLock);
        return ok ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    if (attribute == kConnectionColorDepthsSupported ||
        attribute == kConnectionControllerColorDepth) {
        const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
        const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
        const uint8_t effLinkBpc =
            rdna4fbprimary::effective30BitLinkBpc(canUpgradeLinkBpcLocked(), fLinkBpc, colorCap);
        const uint32_t mask = (attribute == kConnectionControllerColorDepth)
                                  ? rdna4fbprimary::controllerDepthsSupported(colorCap)
                                  : rdna4fbprimary::connectionColorDepthsSupported(sinkBpc, effLinkBpc);
        const bool ok = rdna4fbprimary::connectionColorDepthRequestAllowed(
            static_cast<uint64_t>(value), mask);
        IOLockUnlock(fFbLock);
        return ok ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    IOLockUnlock(fFbLock);

    if (attribute == kIOFBVariableRefreshRate || attribute == rdna4fbprimary::kFbAttrVrrState) {
        GarnetDriver *drv = retainOwnerDriver();
        bool wantVrr = false;
        bool needWatchdog = false;
        IOReturn rc = kIOReturnUnsupported;
        IOLockLock(fFbLock);
        if (rdna4vrr::vrrAttributeSetAllowed(fVrr.gateEnabled, fVrr.caps,
                                             static_cast<uint64_t>(value), &wantVrr)) {
            rc = applyVrrOsToggleLocked(drv, wantVrr, /*fromAttr=*/true, &needWatchdog);
        }
        IOLockUnlock(fFbLock);
        if (drv) drv->release();
        if (needWatchdog) syncUclkWatchdog();
        return rc;
    }

    if (attribute == rdna4fbprimary::kFbAttrDsdp) {
        // Never dereference unvalidated scalar pointers from setAttributeForConnection;
        // value == 0 clears staged SDP state and callers pass validated bytes via setProperties("Garnet,SdpPacket").
        if (value != 0u) return kIOReturnUnsupported;
        IOLockLock(fFbLock);
        fLastSdp = rdna4fbprimary::SdpPacketRecord {};
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }

    if (attribute == rdna4fbprimary::kFbAttrTransform) {
        uint32_t nextRot = rdna4fbprimary::kRotate0;
        const bool validRot = rdna4fbprimary::normalize_iofb_transform_checked(
            static_cast<uint32_t>(value), &nextRot);
        uint32_t prevRot = 0u;
        bool allowed = false;
        bool wsaaDefer = false;
        IOLockLock(fFbLock);
        allowed = fRotateAllowed && desktopMetalBackedLocked();
        if (allowed && validRot) {
            prevRot = fTransform;
            fTransform = nextRot;
            __atomic_store_n(&fTransformAtomic, nextRot, __ATOMIC_RELEASE);
            wsaaDefer = rdna4fbprimary::wsaa_state_is_defer(fWsaaState);
            if (wsaaDefer) {
                fWsaaDeferredModePending = true;
            } else {
                fHwCommittedTransform = nextRot;
            }
        } else {
            allowed = false;
        }
        IOLockUnlock(fFbLock);
        if (!allowed) {
            return validRot ? kIOReturnUnsupported : kIOReturnBadArgument;
        }
        setProperty("IOFBTransform", static_cast<uint64_t>(nextRot), 32);
        setProperty("Garnet,RotationDeg",
                    static_cast<uint64_t>(rdna4fbprimary::rotate_degrees(nextRot)), 32);
        if (!wsaaDefer) {
            GarnetDriver *drv = retainOwnerDriver();
            if (nextRot != 0u) suspendCursorForRotation(drv);
            else if (prevRot != 0u) restoreCursorAfterRotation(drv);
            if (drv) drv->release();
        }
        return kIOReturnSuccess;
    }

    if (attribute == kIOFBHDRMetaDataAttribute) {
        if (!fHdrAdvOn) return fbSuperSetAttributeForConnection(this, connectIndex, attribute, value);
        // Reject non-zero scalar pointers from setAttributeForConnection; callers must use setProperties("Garnet,HdrMetaV1").
        if (value != 0u) return kIOReturnUnsupported;
        bool hdrChanged = false, hdrActive = false;
        IOLockLock(fFbLock);
        fHdrMetaValid = false;
        fHdrRequested = false;
        fHdrPayloadDirty = false;
        fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
        rdna4fbprimary::fbTelemetryRecordHdrm(fTelem, false);
        if (rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
            fWsaaDeferredModePending = true;
        } else {
            syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
            fHwCommittedHdrReq          = fHdrRequested;
            fHwCommittedHdrMetaValid    = fHdrMetaValid;
            fHwCommittedHdrRefWhiteNits = __atomic_load_n(&fHdrRefWhiteNits, __ATOMIC_ACQUIRE);
            fHwCommittedHdrMeta         = fHdrMeta;
        }
        const rdna4_agdc_port_state agdcSnap = make_primary_agdc_state(
            fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
            fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
            fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
            desktopMetalBackedLocked());
        IOLockUnlock(fFbLock);
        rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
        if (hdrChanged) {
            garnet_ddc_set_hdr_active(0u, hdrActive);
        }
        syncHdrExitTimer();
        return kIOReturnSuccess;
    }
    return fbSuperSetAttributeForConnection(this, connectIndex, attribute, value);
}

IOReturn AMDGarnetPrimaryFramebuffer::getAttributeForConnection(IOIndex connectIndex,
                                                                IOSelect attribute,
                                                                uintptr_t *value) {
    if (connectIndex != 0) return kIOReturnBadArgument;
    if (!fFbLock) return kIOReturnNotReady;
    IOLockLock(fFbLock);
    rdna4fbprimary::fbTelemetryRecordAttr(fTelem, 'g', attribute, 0ull);
    if (attribute == kConnectionFlags) {
        if (value) *value = 0u;
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionCheckEnable || attribute == kConnectionEnable) {
        if (value) *value = fDisplayConnected ? 1u : 0u;
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionSyncEnable) {
        if (value) *value = 0xffu;
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionPower) {
        if (value) *value = fConnPower;
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionSupportsHLDDCSense) {
        IOLockUnlock(fFbLock);
        return hasDDCConnect(connectIndex) ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    if (attribute == kConnectionSupportsAppleSense || attribute == kConnectionSupportsLLDDCSense) {
        IOLockUnlock(fFbLock);
        return kIOReturnUnsupported;
    }
    if (attribute == kConnectionColorMode) {
        if (value) *value = rdna4fbprimary::connectionColorMode();
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionColorModesSupported) {
        if (value) *value = rdna4fbprimary::connectionColorModesSupported();
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionColorDepthsSupported) {
        const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(fEdid, fEdidLen);
        const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
        const uint8_t effLinkBpc =
            rdna4fbprimary::effective30BitLinkBpc(canUpgradeLinkBpcLocked(), fLinkBpc, colorCap);
        if (value) *value = rdna4fbprimary::connectionColorDepthsSupported(sinkBpc, effLinkBpc);
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionControllerDepthsSupported) {
        const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
        if (value) *value = rdna4fbprimary::controllerDepthsSupported(colorCap);
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kConnectionControllerColorDepth) {
        const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
        const uint8_t activeBpc = (fLinkBpc < colorCap) ? fLinkBpc : colorCap;
        if (value) *value = rdna4fbprimary::controllerColorDepth(activeBpc);
        IOLockUnlock(fFbLock);
        return kIOReturnSuccess;
    }
    if (attribute == kIOFBVariableRefreshRate) {
        uint64_t vrrVal = 0ull;
        const bool ok = rdna4vrr::vrrAttributeGet(
            fVrr.gateEnabled, fVrr.caps, fVrr.osEnabled, fVrr.active, &vrrVal);
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(vrrVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrVrrState) {
        const bool ok = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;
        const uint64_t vrrsVal = rdna4fbprimary::encode_vrrs_state(
            fVrr.gateEnabled, fVrr.caps.valid, fVrr.caps.supported,
            fVrr.osEnabled, fVrr.active, __atomic_load_n(&fFams2Live, __ATOMIC_ACQUIRE) != 0u);
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(vrrsVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrFsRate) {
        const bool ok = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;
        uint32_t nominalHz = fVrr.caps.vMaxHz;
        rdna4edidmodes::DetailedTiming curTiming {};
        if (rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming)) {
            nominalHz = (curTiming.refreshMilliHz() + 500u) / 1000u;
        }
        const uint64_t fsrtVal = rdna4fbprimary::encode_fsrt_rate_info(
            fVrr.caps.vMinHz, fVrr.caps.vMaxHz, nominalHz, fVrr.active);
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(fsrtVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrTxInfo) {
        const uint64_t txniVal = rdna4fbprimary::encode_txni_info(
            activeOtg(), static_cast<uint32_t>(fCurrentDepth),
            fDisplayConnected, fDpmsBlanked,
            rdna4fbprimary::wsaa_state_is_defer(fWsaaState),
            fHdrActive, fVrr.active, fDscOn, fOdmCombined,
            rdna4disp_is_armed(), fModeGeneration);
        IOLockUnlock(fFbLock);
        if (value) *value = static_cast<uintptr_t>(txniVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrDsdp) {
        const uint64_t dsdpVal = rdna4fbprimary::encode_dsdp_attr_value(
            fLastSdp.valid, fLastSdp.packetType, fSdpIngestCount);
        IOLockUnlock(fFbLock);
        if (value) *value = static_cast<uintptr_t>(dsdpVal);
        return kIOReturnSuccess;
    }
    if (attribute == rdna4fbprimary::kFbAttrTransform) {
        const bool ok = fRotateAllowed && desktopMetalBackedLocked();
        const uint32_t curRot = fTransform;
        IOLockUnlock(fFbLock);
        if (!ok) return kIOReturnUnsupported;
        if (value) *value = static_cast<uintptr_t>(curRot);
        return kIOReturnSuccess;
    }
    if (attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcp ||
        attribute == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
        IOLockUnlock(fFbLock);
        return handleHdcpGetAttrUnlocked(attribute, value);
    }
    if (attribute == rdna4fbprimary::kFbAttrHdcpStatus) {
        IOLockUnlock(fFbLock);
        return handleHdcpGetAttrUnlocked(garnet::dcn::hdcp_hw::kAttrLimitHdcpState, value);
    }
    IOLockUnlock(fFbLock);
    return fbSuperGetAttributeForConnection(this, connectIndex, attribute, value);
}

static IOReturn gamma_status_to_ioreturn(dcn41_gamma_status_t st) {
    switch (st) {
    case DCN41_GAMMA_OK:
    case DCN41_GAMMA_ERR_HDR10_LOCKED:
        return kIOReturnSuccess;
    case DCN41_GAMMA_ERR_NULL:
    case DCN41_GAMMA_ERR_BAD_PIPE:
    case DCN41_GAMMA_ERR_BAD_CHANNELS:
    case DCN41_GAMMA_ERR_BAD_COUNT:
    case DCN41_GAMMA_ERR_BAD_WIDTH:
        return kIOReturnBadArgument;
    case DCN41_GAMMA_ERR_QUIESCED:
    case DCN41_GAMMA_ERR_HW_UNAVAILABLE:
        return kIOReturnNotReady;
    case DCN41_GAMMA_ERR_HW_WRITE_FAILED:
    default:
        return kIOReturnIOError;
    }
}

IOReturn AMDGarnetPrimaryFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                                    UInt32 dataWidth, void *data) {
    return setGammaTable(channelCount, dataCount, dataWidth, data, true);
}

IOReturn AMDGarnetPrimaryFramebuffer::setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                                    UInt32 dataWidth, void *data, bool syncToVBL) {
    if (!fFbLock) return kIOReturnNotReady;
    if (dcn41_gamma_validate_table(channelCount, dataCount, dataWidth, data) != DCN41_GAMMA_OK) {
        return kIOReturnBadArgument;
    }

    uint32_t first = 0u, last = 0u;
    if (dataWidth <= 8u) {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        first = p[0];
        last = p[dataCount - 1u];
    } else {
        const uint16_t *p = static_cast<const uint16_t *>(data);
        first = p[0];
        last = p[dataCount - 1u];
    }

    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
    uint32_t gammaPipeCount = 1u;
    bool hdrActive = false;
    uint32_t wsaaState = 0u;
    IOLockLock(fFbLock);
    enforceWsaaDeferWatchdogLocked();
    rdna4fbprimary::fbTelemetryRecordGamma(fTelem, channelCount, dataCount, dataWidth, syncToVBL, first, last);
    gammaPipeCount = activeGammaPipes(gammaPipes);
    hdrActive = fHdrActive;
    wsaaState = fWsaaState;
    const bool pipeArmed = rdna4disp_is_armed();
    const bool deferGamma = rdna4fbprimary::gamma_should_noop_success(hdrActive, wsaaState, pipeArmed);
    if (deferGamma && rdna4fbprimary::wsaa_state_is_defer(wsaaState)) {
        fWsaaDeferredGammaPending = true;
    }
    IOLockUnlock(fFbLock);

    if (deferGamma) {
        (void)garnet::dcn::sharedDisplayGammaController().stageDeferredSdrGammaForPipes(
            gammaPipes, gammaPipeCount, channelCount, dataCount, dataWidth, data);
        return kIOReturnSuccess;
    }

    // Program MPCC_OGAM strictly outside fFbLock and any I2C lock (mirroring 2:1 ODM partner pipe).
    dcn41_gamma_status_t st = DCN41_GAMMA_ERR_HW_UNAVAILABLE;
    if (GarnetDriver *drv = retainOwnerDriver()) {
        if (rdna4dcn::bind(drv) == 0u) {
            rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (txn.ok) {
                st = garnet::dcn::sharedDisplayGammaController().applyGammaTableForPipes(
                    gammaPipes, gammaPipeCount, channelCount, dataCount, dataWidth, data, syncToVBL);
            }
        }
        drv->release();
    } else {
        st = garnet::dcn::sharedDisplayGammaController().applyGammaTableForPipes(
            gammaPipes, gammaPipeCount, channelCount, dataCount, dataWidth, data, syncToVBL);
    }

    if (st == DCN41_GAMMA_ERR_HW_UNAVAILABLE) {
        return kIOReturnSuccess;
    }
    return gamma_status_to_ioreturn(st);
}

IOReturn AMDGarnetPrimaryFramebuffer::setCLUTWithEntries(IOColorEntry *colors, UInt32 index,
                                                         UInt32 numEntries, IOOptionBits options) {
    if (!fFbLock) return kIOReturnNotReady;
    IOLockLock(fFbLock);
    const bool directColorNoop = rdna4fbprimary::clut_should_noop_direct_color(
        fConsoleDepth, static_cast<int32_t>(fCurrentDepth));
    IOLockUnlock(fFbLock);
    if (directColorNoop) {
        return kIOReturnSuccess;
    }
    if (!colors || numEntries == 0u || numEntries > DCN41_GAMMA_CLUT_ENTRIES) {
        return kIOReturnBadArgument;
    }
    const bool byValue  = (options & kSetCLUTByValue) != 0u;
    const bool withLuma = (options & kSetCLUTWithLuminance) != 0u;
    if (!byValue && (index >= DCN41_GAMMA_CLUT_ENTRIES || numEntries > (DCN41_GAMMA_CLUT_ENTRIES - index))) {
        return kIOReturnBadArgument;
    }

    static_assert(sizeof(IOColorEntry) == sizeof(dcn41_clut_entry_t), "IOColorEntry layout match");
    static_assert(__builtin_offsetof(IOColorEntry, red) == __builtin_offsetof(dcn41_clut_entry_t, red), "red offset");
    static_assert(__builtin_offsetof(IOColorEntry, green) == __builtin_offsetof(dcn41_clut_entry_t, green), "green offset");
    static_assert(__builtin_offsetof(IOColorEntry, blue) == __builtin_offsetof(dcn41_clut_entry_t, blue), "blue offset");

    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
    uint32_t gammaPipeCount = 1u;
    bool hdrActive = false;
    uint32_t wsaaState = 0u;
    IOLockLock(fFbLock);
    gammaPipeCount = activeGammaPipes(gammaPipes);
    hdrActive = fHdrActive;
    wsaaState = fWsaaState;
    const bool deferGamma = rdna4fbprimary::gamma_should_noop_success(hdrActive, wsaaState);
    if (deferGamma && rdna4fbprimary::wsaa_state_is_defer(wsaaState)) {
        fWsaaDeferredGammaPending = true;
    }
    IOLockUnlock(fFbLock);

    const dcn41_clut_entry_t *clutPtr = nullptr;
    dcn41_clut_entry_t *staging = nullptr;
    constexpr size_t kStagingBytes = sizeof(dcn41_clut_entry_t) * DCN41_GAMMA_CLUT_ENTRIES;

    if (!byValue && !withLuma && index == 0u && numEntries == DCN41_GAMMA_CLUT_ENTRIES) {
        clutPtr = reinterpret_cast<const dcn41_clut_entry_t *>(colors);
    } else {
        staging = static_cast<dcn41_clut_entry_t *>(IOMalloc(kStagingBytes));
        if (!staging) return kIOReturnNoMemory;
        for (uint32_t i = 0u; i < DCN41_GAMMA_CLUT_ENTRIES; ++i) {
            const uint16_t ramp = static_cast<uint16_t>((i * 65535u) / (DCN41_GAMMA_CLUT_ENTRIES - 1u));
            staging[i].index = static_cast<uint16_t>(i);
            staging[i].red   = ramp;
            staging[i].green = ramp;
            staging[i].blue  = ramp;
        }
        for (uint32_t i = 0u; i < numEntries; ++i) {
            const uint32_t dstIdx = byValue ? static_cast<uint32_t>(colors[i].index) : (index + i);
            if (dstIdx >= DCN41_GAMMA_CLUT_ENTRIES) continue;
            uint16_t r = colors[i].red;
            uint16_t g = colors[i].green;
            uint16_t b = colors[i].blue;
            if (withLuma) {
                const uint16_t y = static_cast<uint16_t>((54u * r + 183u * g + 19u * b + 128u) >> 8);
                r = g = b = y;
            }
            staging[dstIdx].index = static_cast<uint16_t>(dstIdx);
            staging[dstIdx].red   = r;
            staging[dstIdx].green = g;
            staging[dstIdx].blue  = b;
        }
        clutPtr = staging;
    }

    if (deferGamma) {
        (void)garnet::dcn::sharedDisplayGammaController().stageDeferredSdrClutForPipes(
            gammaPipes, gammaPipeCount, clutPtr, DCN41_GAMMA_CLUT_ENTRIES);
        if (staging) {
            IOFree(staging, kStagingBytes);
        }
        return kIOReturnSuccess;
    }

    dcn41_gamma_status_t st = DCN41_GAMMA_ERR_HW_UNAVAILABLE;
    if (GarnetDriver *drv = retainOwnerDriver()) {
        if (rdna4dcn::bind(drv) == 0u) {
            rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (txn.ok) {
                st = garnet::dcn::sharedDisplayGammaController().applyClutForPipes(
                    gammaPipes, gammaPipeCount, clutPtr, DCN41_GAMMA_CLUT_ENTRIES);
            }
        }
        drv->release();
    } else {
        st = garnet::dcn::sharedDisplayGammaController().applyClutForPipes(
            gammaPipes, gammaPipeCount, clutPtr, DCN41_GAMMA_CLUT_ENTRIES);
    }

    if (staging) {
        IOFree(staging, kStagingBytes);
    }
    if (st == DCN41_GAMMA_ERR_HW_UNAVAILABLE) {
        return kIOReturnSuccess;
    }
    return gamma_status_to_ioreturn(st);
}

void AMDGarnetPrimaryFramebuffer::syncGammaForDisplayTransition(bool reconnect) {
    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
    const uint32_t gammaPipeCount = activeGammaPipes(gammaPipes);
    GarnetDriver *drv = retainOwnerDriver();
    if (drv) {
        if (rdna4dcn::bind(drv) == 0u) {
            rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
            if (txn.ok) {
                (void)garnet::dcn::sharedDisplayGammaController().syncTransitionForPipes(
                    gammaPipes, gammaPipeCount, reconnect);
            }
        }
        drv->release();
        return;
    }

    (void)garnet::dcn::sharedDisplayGammaController().syncTransitionForPipes(
        gammaPipes, gammaPipeCount, reconnect);
}

IOReturn AMDGarnetPrimaryFramebuffer::setProperties(OSObject *properties) {
    OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
    OSObject *hdrObj = dict ? dict->getObject("Garnet,HdrMetaV1") : nullptr;
    OSObject *vrrObj = dict ? dict->getObject("Garnet,VrrEnabled") : nullptr;
    OSObject *sdpObj = dict ? dict->getObject("Garnet,SdpPacket") : nullptr;
    if (!hdrObj && !vrrObj && !sdpObj) return fbSuperSetProperties(this, properties);
    if (!fFbLock) return kIOReturnNotReady;

    // Require root + Administrator privilege at the IORegistry boundary.
    const bool isAdmin = (kauth_cred_getuid(kauth_cred_get()) == 0u) &&
                         (IOUserClient::clientHasPrivilege(current_task(),
                                                           kIOClientPrivilegeAdministrator) ==
                          kIOReturnSuccess);
    if (!isAdmin) return kIOReturnNotPrivileged;

    if (sdpObj) {
        IOReturn sdpRc = kIOReturnBadArgument;
        const OSData *sdpData = OSDynamicCast(OSData, sdpObj);
        const OSBoolean *sdpBool = OSDynamicCast(OSBoolean, sdpObj);
        IOLockLock(fFbLock);
        if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
            sdpRc = kIOReturnNotReady;
        } else if (sdpBool && sdpBool->isFalse()) {
            fLastSdp = rdna4fbprimary::SdpPacketRecord {};
            sdpRc = kIOReturnSuccess;
        } else if (sdpData) {
            const uint8_t *bytes = static_cast<const uint8_t *>(sdpData->getBytesNoCopy());
            sdpRc = ingestSecondaryDataPacketLocked(bytes, static_cast<size_t>(sdpData->getLength()));
        }
        IOLockUnlock(fFbLock);
        if ((!vrrObj && !hdrObj) || sdpRc != kIOReturnSuccess) return sdpRc;
    }

    if (vrrObj) {
        const OSBoolean *vb = OSDynamicCast(OSBoolean, vrrObj);
        if (!vb) return kIOReturnBadArgument;
        const IOReturn vrc = setAttribute(kIOFBVariableRefreshRate, vb->isTrue() ? 1u : 0u);
        if (!hdrObj || vrc != kIOReturnSuccess) return vrc;
    }

    if (!fHdrAdvOn || !fHdr10Gate) return kIOReturnUnsupported;

    const OSData *data = OSDynamicCast(OSData, hdrObj);
    const OSBoolean *b = OSDynamicCast(OSBoolean, hdrObj);
    const auto act = rdna4fbprimary::classifyHdrMetaPayload(
        data != nullptr, data ? static_cast<size_t>(data->getLength()) : 0u,
        b != nullptr && b->isFalse());
    if (act == rdna4fbprimary::HdrMetaPayloadAction::Invalid) return kIOReturnBadArgument;

    bool hdrChanged = false, hdrActive = false;
    IOLockLock(fFbLock);
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
        IOLockUnlock(fFbLock);
        return kIOReturnNotReady;
    }
    if (act == rdna4fbprimary::HdrMetaPayloadAction::Apply && data && data->getLength() == 64u) {
        if (!allow30BitLocked()) {
            IOLockUnlock(fFbLock);
            return kIOReturnUnsupported;
        }
        const uint8_t *raw64 = static_cast<const uint8_t *>(data->getBytesNoCopy());
        if (!raw64) {
            IOLockUnlock(fFbLock);
            return kIOReturnBadArgument;
        }
        const rdna4modeset::HdrMeta prevMeta = fHdrMeta;
        rdna4modeset::hdrMetaFromAppleV1(raw64, &fHdrMeta, nullptr);
        rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked,
                                           fHdrActive, fHdrMeta.maxLuminance, fCtaCaps.maxLum);
        __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
        if (memcmp(&prevMeta, &fHdrMeta, sizeof(fHdrMeta)) != 0) {
            fHdrPayloadDirty = true;
        }
        fHdrMetaValid = true;
        fHdrRequested = true;
    } else {
        fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
        rdna4dcn::hdrRefWhiteNoteHeadState(0u, fDisplayConnected && !fDpmsBlanked,
                                           fHdrActive, 0u, fCtaCaps.maxLum);
        __atomic_store_n(&fHdrRefWhiteNits, rdna4dcn::hdrRefWhiteEffectiveNits(0u), __ATOMIC_RELEASE);
        fHdrMetaValid = false;
        fHdrRequested = false;
        fHdrPayloadDirty = false;
    }
    rdna4fbprimary::fbTelemetryRecordHdrm(fTelem, act == rdna4fbprimary::HdrMetaPayloadAction::Apply);
    if (rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) {
        fWsaaDeferredModePending = true;
    } else {
        syncHdr10SignalingLocked(&hdrChanged, &hdrActive);
        fHwCommittedHdrReq          = fHdrRequested;
        fHwCommittedHdrMetaValid    = fHdrMetaValid;
        fHwCommittedHdrRefWhiteNits = __atomic_load_n(&fHdrRefWhiteNits, __ATOMIC_ACQUIRE);
        fHwCommittedHdrMeta         = fHdrMeta;
    }
    const rdna4_agdc_port_state agdcSnap = make_primary_agdc_state(
        fDisplayConnected, fActiveOutput, fIsDp, fDpcdCaps, fCtaCaps, fEdid, fEdidLen,
        fLinkBpc, fLinkBpcCap, allow30BitLocked(), fHdrAdvOn, fHdr10Gate, fHdrActive,
        fDscOn, fDscBppX16, fTrainedLinkRate, fTrainedLanes, fModes, fCurrentMode,
        desktopMetalBackedLocked());
    IOLockUnlock(fFbLock);

    rdna4dcn::agdcUpdatePrimaryDisplayState(agdcSnap);
    const uint32_t effRw = rdna4dcn::hdrRefWhiteEffectiveNits(0u);
    setProperty("Garnet,HdrRefWhiteNits", static_cast<uint64_t>(effRw), 32u);
    if (hdrChanged) {
        garnet_ddc_set_hdr_active(0u, hdrActive);
    } else if (hdrActive) {
        garnet_ddc_sync_hdr_refwhite(0u, effRw, rdna4dcn::hdrRefWhiteSliderMaxNits(0u));
    }
    syncHdrExitTimer();
    publishAttrTelemetry();
    return kIOReturnSuccess;
}

IOReturn AMDGarnetPrimaryFramebuffer::doI2CRequest(UInt32 bus, struct IOI2CBusTiming *,
                                                   struct IOI2CRequest *request) {
    (void)bus;
    // Zero fFbLock held: delegate straight to decoupled GarnetDisplayDdc bus engine.
    return garnet_ddc_do_i2c_request(0u, request);
}

bool AMDGarnetPrimaryFramebuffer::hdrState(uint32_t *refWhiteNitsOut) const {
    const bool active = __atomic_load_n(&fHdrActive, __ATOMIC_ACQUIRE);
    if (refWhiteNitsOut) {
        *refWhiteNitsOut = active ? rdna4dcn::hdrRefWhiteEffectiveNits(0u) : 0u;
    }
    return active;
}

void AMDGarnetPrimaryFramebuffer::applyHdrRefWhite(uint32_t effNits, uint32_t peakNits) {
    if (!fFbLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;
    const uint32_t clamped = dcn41_hdr_refwhite_clamp(effNits);
    uint32_t gammaPipes[2] { 0u, 0xFFFFFFFFu };
    uint32_t gammaPipeCount = 0u;
    bool canProgramHw = false;
    bool hdrActive = false;

    IOLockLock(fFbLock);
    __atomic_store_n(&fHdrRefWhiteNits, clamped, __ATOMIC_RELEASE);
    hdrActive = fHdrActive;
    gammaPipeCount = activeGammaPipes(gammaPipes);
    canProgramHw = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
                   (__atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u) &&
                   !fDpmsBlanked && fActiveOutput.found;
    IOLockUnlock(fFbLock);

    setProperty("Garnet,HdrRefWhiteNits", static_cast<uint64_t>(clamped), 32u);

    if (canProgramHw && hdrActive) {
        if (GarnetDriver *drv = retainOwnerDriver()) {
            if (rdna4dcn::bind(drv) == 0u) {
                rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
                if (txn.ok) {
                    (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
                        gammaPipes, gammaPipeCount, clamped, peakNits, /*applyHwNow=*/true);
                }
            }
            drv->release();
        }
    } else if (gammaPipeCount > 0u) {
        (void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
            gammaPipes, gammaPipeCount, clamped, peakNits, /*applyHwNow=*/false);
    }
}

// ---- Cross-module C++ hooks declared in GarnetPrimaryFramebuffer.hpp -------
void garnet_primary_fb_notify_driver_ready(GarnetDriver *driver) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb_for_driver(driver)) {
        fb->onDriverReady(driver);
        fb->release();
    }
}

void garnet_primary_fb_notify_accel_unavailable(GarnetDriver *driver) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (fb) {
        fb->onAccelUnavailable(driver);
        fb->release();
    }
}

void garnet_primary_fb_notify_accel_available(GarnetDriver *driver) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (fb) {
        fb->onAccelAvailable(driver);
        fb->release();
    }
}

void garnet_primary_fb_notify_sleep(GarnetDriver *driver, bool enteringSleep) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb_for_driver(driver)) {
        fb->onSystemSleep(driver, enteringSleep);
        fb->release();
    }
}

void garnet_primary_fb_notify_wake(GarnetDriver *driver) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb_for_driver(driver)) {
        fb->onSystemWake(driver);
        fb->release();
    }
}

void garnet_primary_fb_on_shutdown(GarnetDriver *driver, uint32_t specifier) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (fb) {
        fb->onSystemShutdown(driver, specifier);
        fb->release();
    }
}

void garnet_primary_fb_disarm_fams2_for_sleep(GarnetDriver *driver) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb_for_driver(driver)) {
        fb->disarmFams2ForSleep(driver);
        fb->release();
    }
}

void garnet_primary_fb_disarm_fams2_for_fault() {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        fb->disarmFams2ForFault();
        fb->release();
    }
}

bool garnet_primary_fb_disarm_fams2_for_vrr(GarnetDriver *driver) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (!fb) return true;
    const bool ok = fb->disarmFams2ForVrr(driver);
    fb->release();
    return ok;
}

void garnet_primary_fb_notify_vrr_inactive(GarnetDriver *driver) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (fb) {
        fb->onVrrInactive(driver);
        fb->release();
    }
}

void garnet_primary_fb_block_system_transitions(bool block) {
    __atomic_store_n(&gSystemTransitionsBlocked, block ? 1u : 0u, __ATOMIC_RELEASE);
}

void garnet_primary_fb_resume_system_transitions() {
    __atomic_store_n(&gSystemTransitionsBlocked, 0u, __ATOMIC_RELEASE);
}

bool garnet_primary_fb_transitions_blocked() {
    return __atomic_load_n(&gSystemTransitionsBlocked, __ATOMIC_ACQUIRE) != 0u;
}

void garnet_primary_fb_drain_system_transitions() {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        fb->drainSystemTransitions();
        fb->release();
    }
}

uint32_t garnet_primary_fb_active_otg() {
    uint32_t otg = 0u;
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        otg = fb->activeOtg();
        fb->release();
    }
    return otg;
}

bool garnet_primary_fb_reserved_output(uint32_t *otgOut, uint32_t *digOut,
                                       uint32_t *linkOut, uint32_t *hpdOut) {
    bool valid = false;
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        valid = fb->reservedOutput(otgOut, digOut, linkOut, hpdOut);
        fb->release();
    }
    return valid;
}

uint32_t garnet_primary_fb_frl_dig() {
    uint32_t dig = 0xFFFFFFFFu;
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        dig = fb->hdmiFrlDig();
        fb->release();
    }
    return dig;
}

bool garnet_primary_fb_hdr_state(uint32_t *refWhiteNitsOut) {
    bool active = false;
    if (refWhiteNitsOut) *refWhiteNitsOut = rdna4dcn::hdrRefWhiteEffectiveNits(0u);
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        active = fb->hdrState(refWhiteNitsOut);
        fb->release();
    }
    return active;
}

void garnet_primary_fb_apply_hdr_refwhite(uint32_t effNits, uint32_t peakNits) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        fb->applyHdrRefWhite(effNits, peakNits);
        fb->release();
    }
}

bool garnet_primary_fb_dpms_blanked() {
    bool blanked = false;
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        blanked = fb->dpmsBlanked();
        fb->release();
    }
    return blanked;
}

bool garnet_primary_fb_vbl_armed() {
    bool armed = false;
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        armed = fb->vblArmed();
        fb->release();
    }
    return armed;
}

bool garnet_primary_fb_wsaa_deferred() {
    if (!gPrimaryWsaaDefer.active() || garnet_primary_fb_transitions_blocked()) {
        return false;
    }
    bool expired = false;
    uint64_t elapsedMs = 0ull;
    const bool stillDeferred = gPrimaryWsaaDefer.queryAndEnforceWatchdog(
        fb_now_ns(), &expired, &elapsedMs);
    if (expired) {
        RDNA4LOG("primary-fb: WSAA defer watchdog expired after %llu ms; releasing flip gate",
                 static_cast<unsigned long long>(elapsedMs));
    }
    return stillDeferred;
}

void garnet_primary_fb_reset_wsaa_defer() {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        fb->resetWsaaDeferForWsClose();
        fb->release();
    } else {
        gPrimaryWsaaDefer.clear();
    }
}

void garnet_primary_fb_note_console_dirty() {
    __atomic_store_n(&gPrimaryConsoleDirty, 1u, __ATOMIC_RELEASE);
}

void garnet_primary_fb_notify_vbl(uint32_t otg) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        fb->onHardwareVbl(otg);
        fb->release();
    }
}

void garnet_primary_fb_notify_hpd(uint32_t hpd, bool isShortPulse, bool senseHigh) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb()) {
        fb->onHardwareHpd(hpd, isShortPulse, senseHigh);
        fb->release();
    }
}

void garnet_primary_fb_notify_vbl_for_gpu(uint32_t gpuIdx, uint32_t otg) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb_for_gpu(gpuIdx)) {
        fb->onHardwareVbl(otg);
        fb->release();
    }
}

void garnet_primary_fb_notify_hpd_for_gpu(uint32_t gpuIdx, uint32_t hpd, bool isShortPulse, bool senseHigh) {
    if (AMDGarnetPrimaryFramebuffer *fb = retain_primary_fb_for_gpu(gpuIdx)) {
        fb->onHardwareHpd(hpd, isShortPulse, senseHigh);
        fb->release();
    }
}

bool garnet_primary_fb_prepare_for_secondary(GarnetDriver *driver, uint32_t secondarySegs) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (!fb) return true;
    const bool ok = fb->prepareForSecondaryDisplay(driver, secondarySegs);
    fb->release();
    return ok;
}

void garnet_primary_fb_notify_secondary_inactive(GarnetDriver *driver) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (fb) {
        fb->onSecondaryDisplayInactive(driver);
        fb->release();
    }
}

bool AMDGarnetPrimaryFramebuffer::getTriageData(rdna4fbprimary::PrimaryFbTriageData *outData,
                                                char *outText, size_t outTextCap) {
    if (!fFbLock || (!outData && (!outText || outTextCap == 0u))) return false;
    rdna4fbprimary::PrimaryFbTriageData td {};
    IOLockLock(fFbLock);
    td.version         = rdna4fbprimary::kTriageDataVersion;
    td.gpuIndex        = __atomic_load_n(&fGpuIndex, __ATOMIC_ACQUIRE);
    td.activeOtg       = activeOtg();
    td.partnerPipe     = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
    td.powerState      = fPowerState;
    td.connPower       = fConnPower;
    td.wsaaState       = fWsaaState;
    td.currentMode     = static_cast<uint32_t>(fCurrentMode);
    td.currentDepth    = static_cast<int32_t>(fCurrentDepth);
    td.transform       = fTransform;
    td.vblPeriodUs     = __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE);
    td.activePixClkKhz = __atomic_load_n(&fActivePixClkKhz, __ATOMIC_ACQUIRE);
    uint32_t flags = 0u;
    if (fDisplayConnected) flags |= rdna4fbprimary::kTriageFlagConnected;
    if (fDpmsBlanked) flags |= rdna4fbprimary::kTriageFlagDpmsBlanked;
    if (fHdrActive) flags |= rdna4fbprimary::kTriageFlagHdrActive;
    if (fVrr.active) flags |= rdna4fbprimary::kTriageFlagVrrActive;
    if (fDscOn) flags |= rdna4fbprimary::kTriageFlagDscOn;
    if (fOdmCombined) flags |= rdna4fbprimary::kTriageFlagOdmCombined;
    if (__atomic_load_n(&fFams2Live, __ATOMIC_ACQUIRE) != 0u) flags |= rdna4fbprimary::kTriageFlagFams2Live;
    if (rdna4fbprimary::wsaa_state_is_defer(fWsaaState)) flags |= rdna4fbprimary::kTriageFlagWsaaDefer;
    if (rdna4disp_is_armed()) flags |= rdna4fbprimary::kTriageFlagPipeArmed;
    if (fOwnsBootConsole) flags |= rdna4fbprimary::kTriageFlagBootConsole;
    if (__atomic_load_n(&fDarkWakeAtomic, __ATOMIC_ACQUIRE) != 0u) flags |= rdna4fbprimary::kTriageFlagDarkWake;
    if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) flags |= rdna4fbprimary::kTriageFlagStopping;
    td.flags          = flags;
    td.hibernateState = fPmBootState.hibernateState;
    td.sdpCount       = fSdpIngestCount;
    td.lastSdpType    = fLastSdp.valid ? static_cast<uint32_t>(fLastSdp.packetType) : 0u;
    td.modeGeneration = fModeGeneration;
    td.vblCount       = __atomic_load_n(&fVblCountAtomic, __ATOMIC_ACQUIRE);
    td.lastVblNs      = __atomic_load_n(&fLastVblNsAtomic, __ATOMIC_ACQUIRE);
    IOLockUnlock(fFbLock);

    if (outData) *outData = td;
    if (outText && outTextCap > 0u) {
        (void)rdna4fbprimary::format_triage_summary(td, outText, outTextCap);
    }
    return true;
}

bool AMDGarnetPrimaryFramebuffer::getVrrStampInfo(rdna4fbprimary::VrrStampInfo *outInfo) {
    if (!fFbLock || !outInfo) return false;
    rdna4fbprimary::VrrStampInfo vi {};
    IOLockLock(fFbLock);
    vi.version     = rdna4fbprimary::kVrrStampInfoVersion;
    vi.activeOtg   = activeOtg();
    const bool sup = fVrr.gateEnabled && fVrr.caps.valid && fVrr.caps.supported;
    uint32_t flags = 0u;
    if (sup) flags |= rdna4fbprimary::kVrrStampFlagSupported;
    if (sup && fVrr.osEnabled) flags |= rdna4fbprimary::kVrrStampFlagOsEnabled;
    if (sup && fVrr.active) flags |= rdna4fbprimary::kVrrStampFlagActive;
    if (vblArmed()) flags |= rdna4fbprimary::kVrrStampFlagVblArmed;
    vi.flags       = flags;
    vi.minHz       = sup ? fVrr.caps.vMinHz : 0u;
    vi.maxHz       = sup ? fVrr.caps.vMaxHz : 0u;
    vi.nominalHz   = vi.maxHz;
    rdna4edidmodes::DetailedTiming curTiming {};
    if (rdna4fbprimary::modeForId(fModes, fCurrentMode, &curTiming)) {
        vi.nominalHz = (curTiming.refreshMilliHz() + 500u) / 1000u;
    }
    vi.vblPeriodUs    = __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE);
    vi.vblCount       = __atomic_load_n(&fVblCountAtomic, __ATOMIC_ACQUIRE);
    vi.lastVblNs      = __atomic_load_n(&fLastVblNsAtomic, __ATOMIC_ACQUIRE);
    vi.modeGeneration = fModeGeneration;
    IOLockUnlock(fFbLock);
    *outInfo = vi;
    return true;
}

void garnet_primary_fb_set_late_display_callback(void (*callback)(GarnetDriver *driver)) {
    __atomic_store_n(&gLateDisplayCallback, callback, __ATOMIC_RELEASE);
}

bool garnet_primary_fb_get_triage_data(GarnetDriver *driver,
                                       rdna4fbprimary::PrimaryFbTriageData *outData,
                                       char *outText, size_t outTextCap) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (!fb) return false;
    const bool ok = fb->getTriageData(outData, outText, outTextCap);
    fb->release();
    return ok;
}

bool garnet_primary_fb_vrr_stamp_info(GarnetDriver *driver,
                                      rdna4fbprimary::VrrStampInfo *outInfo) {
    AMDGarnetPrimaryFramebuffer *fb =
        driver ? retain_primary_fb_for_driver(driver) : retain_primary_fb();
    if (!fb) return false;
    const bool ok = fb->getVrrStampInfo(outInfo);
    fb->release();
    return ok;
}
