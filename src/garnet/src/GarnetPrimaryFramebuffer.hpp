// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetPrimaryFramebuffer.hpp: Public interface for AMDGarnetPrimaryFramebuffer
// (exact 350-slot IOFramebuffer vtable; decomposed across 6 translation units)
// and BootKC-latebind-safe cross-module lifecycle hooks.

#ifndef GarnetPrimaryFramebuffer_hpp
#define GarnetPrimaryFramebuffer_hpp

#include <stddef.h>
#include <stdint.h>

#ifndef GARNET_BOOTKC_LATEBIND
#define GARNET_BOOTKC_LATEBIND 0
#endif

class GarnetDriver;
namespace rdna4fbprimary {
struct PrimaryFbTriageData;
struct VrrStampInfo;
}

// Cross-module primary framebuffer lifecycle hooks (stubbed in syskc_latebind.cpp
// when GARNET_BOOTKC_LATEBIND=1).
void     garnet_primary_fb_notify_driver_ready(GarnetDriver *driver);
void     garnet_primary_fb_notify_accel_unavailable(GarnetDriver *driver);
void     garnet_display_nub_notify_accel_unavailable(GarnetDriver *driver);
void     garnet_primary_fb_notify_accel_available(GarnetDriver *driver);
void     garnet_primary_fb_notify_sleep(GarnetDriver *driver, bool enteringSleep);
void     garnet_primary_fb_notify_wake(GarnetDriver *driver);
void     garnet_primary_fb_on_shutdown(GarnetDriver *driver, uint32_t specifier);
void     garnet_primary_fb_disarm_fams2_for_sleep(GarnetDriver *driver);
void     garnet_primary_fb_disarm_fams2_for_fault();
bool     garnet_primary_fb_disarm_fams2_for_vrr(GarnetDriver *driver);
void     garnet_primary_fb_notify_vrr_inactive(GarnetDriver *driver);
void     garnet_primary_fb_block_system_transitions(bool block);
void     garnet_primary_fb_resume_system_transitions();
bool     garnet_primary_fb_transitions_blocked();
void     garnet_primary_fb_drain_system_transitions();
uint32_t garnet_primary_fb_active_otg();
bool     garnet_primary_fb_reserved_output(uint32_t *otgOut, uint32_t *digOut,
                                           uint32_t *linkOut, uint32_t *hpdOut);
uint32_t garnet_primary_fb_frl_dig(); // DIG of a primary display that runs HDMI FRL, or ~0u
bool     garnet_primary_fb_hdr_state(uint32_t *refWhiteNitsOut);
void     garnet_primary_fb_apply_hdr_refwhite(uint32_t effNits, uint32_t peakNits);
bool     garnet_primary_fb_dpms_blanked();
bool     garnet_primary_fb_vbl_armed();
bool     garnet_primary_fb_wsaa_deferred();
void     garnet_primary_fb_reset_wsaa_defer();
void     garnet_primary_fb_note_console_dirty();
void     garnet_primary_fb_notify_vbl(uint32_t otg);
void     garnet_primary_fb_notify_hpd(uint32_t hpd, bool isShortPulse, bool senseHigh);
void     garnet_primary_fb_notify_vbl_for_gpu(uint32_t gpuIdx, uint32_t otg);
void     garnet_primary_fb_notify_hpd_for_gpu(uint32_t gpuIdx, uint32_t hpd, bool isShortPulse, bool senseHigh);
bool     garnet_primary_fb_prepare_for_secondary(GarnetDriver *driver, uint32_t secondarySegs);
void     garnet_primary_fb_notify_secondary_inactive(GarnetDriver *driver);
void     garnet_primary_fb_set_late_display_callback(void (*callback)(GarnetDriver *driver));
bool     garnet_primary_fb_get_triage_data(GarnetDriver *driver,
                                           rdna4fbprimary::PrimaryFbTriageData *outData,
                                           char *outText, size_t outTextCap);
bool     garnet_primary_fb_vrr_stamp_info(GarnetDriver *driver,
                                          rdna4fbprimary::VrrStampInfo *outInfo);

#include <IOKit/IOLocks.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>

#include "amd/amdgpu_vram.h"
#include "amd/garnet_power_policy_pure.h"
#include "dcn/GarnetDisplayDdc.hpp"
#include "dcn/dcn41_cursor_pure.h"
#include "dcn/dcn41_det_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_fams2_runtime.h"
#include "dcn/dcn41_gamma_hw.hpp"
#include "dcn/dcn41_hdcp_hw.hpp"
#include "dcn/dcn41_hdmi_auto_pure.h"
#include "dcn/dcn41_hpd_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn41_vbl_irq_pure.h"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_vrr.h"
#include "dcn/display_state_pure.h"
#include "dcn/dp_edid_aux.h"
#include "dcn/primary_fb_pure.h"

#if GARNET_BOOTKC_LATEBIND
#define GARNET_FB_BASE_CLASS IOService
#define GARNET_FB_OVERRIDE
#else
#define GARNET_FB_BASE_CLASS IOFramebuffer
#define GARNET_FB_OVERRIDE APPLE_KEXT_OVERRIDE
#endif

namespace garnet_primary_fb_internal {
struct SuperAccess;
}

class AMDGarnetPrimaryFramebuffer : public GARNET_FB_BASE_CLASS {
#if !GARNET_BOOTKC_LATEBIND
    OSDeclareDefaultStructors(AMDGarnetPrimaryFramebuffer)
#else
public:
    static constexpr uint32_t kLateParentReserveBytes = 512u;
    static void *operator new(size_t, void *p) noexcept { return p; }
    using IOService::operator delete;
    explicit AMDGarnetPrimaryFramebuffer(const OSMetaClass *meta) : IOService(meta) {}
private:
    uint8_t fLateFbParentPad[kLateParentReserveBytes - sizeof(IOService)] {};
#endif

public:
    friend struct garnet_primary_fb_internal::SuperAccess;

    // Exact IOFramebuffer/IOService overrides only (no new virtual slots).
    IOReturn message(UInt32 type, IOService *provider, void *argument = NULL) APPLE_KEXT_OVERRIDE;
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    bool       start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void       stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    bool       didTerminate(IOService *provider, IOOptionBits options, bool *defer) APPLE_KEXT_OVERRIDE;
    void       free(void) APPLE_KEXT_OVERRIDE;
    void       systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) APPLE_KEXT_OVERRIDE;
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) APPLE_KEXT_OVERRIDE;
    unsigned long powerStateForDomainState(IOPMPowerFlags domainState) APPLE_KEXT_OVERRIDE;

    IOReturn        enableController(void) GARNET_FB_OVERRIDE;
    bool            isConsoleDevice(void) GARNET_FB_OVERRIDE;
    const char     *getPixelFormats(void) GARNET_FB_OVERRIDE;
    IOItemCount     getDisplayModeCount(void) GARNET_FB_OVERRIDE;
    IOReturn        getDisplayModes(IODisplayModeID *allDisplayModes) GARNET_FB_OVERRIDE;
    IOReturn        getInformationForDisplayMode(IODisplayModeID displayMode,
                                                 IODisplayModeInformation *info) GARNET_FB_OVERRIDE;
    UInt64          getPixelFormatsForDisplayMode(IODisplayModeID displayMode,
                                                  IOIndex depth) GARNET_FB_OVERRIDE;
    IOReturn        getPixelInformation(IODisplayModeID displayMode, IOIndex depth,
                                        IOPixelAperture aperture,
                                        IOPixelInformation *pixelInfo) GARNET_FB_OVERRIDE;
    IOReturn        getCurrentDisplayMode(IODisplayModeID *displayMode,
                                          IOIndex *depth) GARNET_FB_OVERRIDE;
    IOReturn        getStartupDisplayMode(IODisplayModeID *displayMode,
                                          IOIndex *depth) GARNET_FB_OVERRIDE;
    IOReturn        setDisplayMode(IODisplayModeID displayMode, IOIndex depth) GARNET_FB_OVERRIDE;
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) GARNET_FB_OVERRIDE;
    IODeviceMemory *getVRAMRange(void) GARNET_FB_OVERRIDE;
    IOReturn        getTimingInfoForDisplayMode(IODisplayModeID displayMode,
                                                IOTimingInformation *info) GARNET_FB_OVERRIDE;
    IOReturn        validateDetailedTiming(void *description,
                                           IOByteCount descripSize) GARNET_FB_OVERRIDE;
    IOReturn        setDetailedTimings(OSArray *array) GARNET_FB_OVERRIDE;
    IOItemCount     getConnectionCount(void) GARNET_FB_OVERRIDE;
    IOReturn        setAttribute(IOSelect attribute, uintptr_t value) GARNET_FB_OVERRIDE;
    IOReturn        getAttribute(IOSelect attribute, uintptr_t *value) GARNET_FB_OVERRIDE;
    IOReturn        setAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                              uintptr_t value) GARNET_FB_OVERRIDE;
    IOReturn        getAttributeForConnection(IOIndex connectIndex, IOSelect attribute,
                                              uintptr_t *value) GARNET_FB_OVERRIDE;
    bool            hasDDCConnect(IOIndex connectIndex) GARNET_FB_OVERRIDE;
    IOReturn        getDDCBlock(IOIndex connectIndex, UInt32 blockNumber,
                                IOSelect blockType, IOOptionBits options,
                                UInt8 *data, IOByteCount *length) GARNET_FB_OVERRIDE;
    IOReturn        setCLUTWithEntries(IOColorEntry *colors, UInt32 index,
                                       UInt32 numEntries, IOOptionBits options) GARNET_FB_OVERRIDE;
    IOReturn        setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                  UInt32 dataWidth, void *data) GARNET_FB_OVERRIDE;
    IOReturn        setGammaTable(UInt32 channelCount, UInt32 dataCount,
                                  UInt32 dataWidth, void *data, bool syncToVBL) GARNET_FB_OVERRIDE;
    IOReturn        setCursorImage(void *cursorImage) GARNET_FB_OVERRIDE;
    IOReturn        setCursorState(SInt32 x, SInt32 y, bool visible) GARNET_FB_OVERRIDE;
    IOReturn        setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;
    IOReturn        registerForInterruptType(IOSelect interruptType, IOFBInterruptProc proc,
                                             OSObject *target, void *ref,
                                             void **interruptRef) GARNET_FB_OVERRIDE;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Woverloaded-virtual"
    IOReturn        unregisterInterrupt(void *interruptRef) GARNET_FB_OVERRIDE;
#pragma clang diagnostic pop
    IOReturn        setInterruptState(void *interruptRef, UInt32 state) GARNET_FB_OVERRIDE;
    IOReturn        doI2CRequest(UInt32 bus, struct IOI2CBusTiming *timing,
                                 struct IOI2CRequest *request) GARNET_FB_OVERRIDE;

    // Non-virtual lifecycle & subsystem helpers across the 6 Primary FB TUs.
    void     onDriverReady(GarnetDriver *driver);
    void     onAccelUnavailable(GarnetDriver *driver);
    void     onAccelAvailable(GarnetDriver *driver);
    void     onSystemSleep(GarnetDriver *driver, bool enteringSleep);
    void     onSystemWake(GarnetDriver *driver);
    void     onSystemShutdown(GarnetDriver *driver, uint32_t specifier);
    void     disarmFams2ForSleep(GarnetDriver *driver);
    void     disarmFams2ForFault();
    bool     disarmFams2ForVrr(GarnetDriver *driver);
    void     onVrrInactive(GarnetDriver *driver);
    void     drainSystemTransitions();
    uint32_t activeOtg() const { return __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE); }
    bool     reservedOutput(uint32_t *otgOut, uint32_t *digOut,
                            uint32_t *linkOut, uint32_t *hpdOut) const {
        rdna4hdmiauto::PrimaryExclusion ex {};
        if (!rdna4hdmiauto::unpack_reserved_primary_output(
                __atomic_load_n(&fReservedOutputAtomic, __ATOMIC_ACQUIRE), &ex)) {
            return false;
        }
        if (otgOut)  *otgOut  = ex.otg;
        if (digOut)  *digOut  = ex.dig;
        if (linkOut) *linkOut = ex.link;
        if (hpdOut)  *hpdOut  = ex.hpd;
        return true;
    }
    void     publishReservedOutputLocked(const rdna4aux::ActiveOutput &out) {
        if (!out.found) return;
        const uint32_t packed = rdna4hdmiauto::pack_reserved_primary_output(
            out.otg, out.dig, (out.link < 4u) ? out.link : out.dig, out.hpd);
        __atomic_store_n(&fReservedOutputAtomic, packed, __ATOMIC_RELEASE);
    }
    void     syncFrlDigAtomicLocked() {
        const uint32_t dig = (fActiveOutput.found && !fActiveOutput.isDp &&
                              fHdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl)
                                 ? fActiveOutput.dig
                                 : 0xFFFFFFFFu;
        __atomic_store_n(&fFrlDigAtomic, dig, __ATOMIC_RELEASE);
    }
    uint32_t hdmiFrlDig() const {
        return __atomic_load_n(&fFrlDigAtomic, __ATOMIC_ACQUIRE);
    }
    bool     hdrState(uint32_t *refWhiteNitsOut) const;
    void     applyHdrRefWhite(uint32_t effNits, uint32_t peakNits);
    bool     dpmsBlanked() const { return __atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) != 0u; }
    bool     vblArmed() const {
        return (__atomic_load_n(&fVblArmedAtomic, __ATOMIC_ACQUIRE) != 0u) &&
               (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
               (__atomic_load_n(&fDpmsBlankedAtomic, __ATOMIC_ACQUIRE) == 0u) &&
               (__atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) == 0u);
    }
    bool     wsaaDeferredAtomic() const {
        if (__atomic_load_n(&fWsaaDeferAtomic, __ATOMIC_ACQUIRE) == 0u ||
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&fSystemSleeping, __ATOMIC_ACQUIRE) != 0u) {
            return false;
        }
        return (__atomic_load_n(&fGpuIndex, __ATOMIC_ACQUIRE) == 0xFFFFFFFFu) ||
               garnet_primary_fb_wsaa_deferred();
    }
    void     resetWsaaDeferForWsClose();
    void     onHardwareVbl(uint32_t otg);
    void     onHardwareHpd(uint32_t hpd, bool isShortPulse, bool senseHigh);
    bool     prepareForSecondaryDisplay(GarnetDriver *driver, uint32_t secondarySegs);
    void     onSecondaryDisplayInactive(GarnetDriver *driver);
    bool     getTriageData(rdna4fbprimary::PrimaryFbTriageData *outData,
                           char *outText = nullptr, size_t outTextCap = 0u);
    bool     getVrrStampInfo(rdna4fbprimary::VrrStampInfo *outInfo);

private:
    struct IrqSlot {
        bool              used    { false };
        bool              enabled { false };
        IOSelect          type    { 0u };
        IOFBInterruptProc proc    { nullptr };
        OSObject         *target  { nullptr };
        void             *ref     { nullptr };
    };

    // Core & peer registration (GarnetPrimaryFbCore.cpp)
    bool                captureBootConsole();
    bool                canUpgradeLinkBpcLocked() const;
    bool                activeOutputIsDviLocked() const;
    bool                activeOutputIsRgbLocked() const;
    bool                desktopMetalBackedLocked() const;
    bool                allow30BitLocked() const;
    void                syncAccelUnavailableLocked();
    void                clearConsoleVram(uint32_t bytes);
    bool                isConsoleCleanLocked() const;
    void                markConsoleDirtyLocked();
    void                rebuildModeTableLocked();
    void                clampModesAfterRebuildLocked();
    IOReturn            handlePowerStateTransitionUnlocked(IOSelect attribute, uintptr_t value);
    IOReturn            handleSystemPowerAttrUnlocked(uintptr_t value);
    IOReturn            ingestSecondaryDataPacketLocked(const uint8_t *raw, size_t len);
    void                refreshPmBootPropertiesUnlocked(bool publishBootHandoff = false);
    void                enforceWsaaDeferWatchdogLocked();
    void                publishActiveModeDimsLocked();
    void                publishActiveModeDimsLocked(IODisplayModeID modeId);
    void                recordHwCommittedLocked();
    void                setWsaaDeferAtomic(bool deferred);
    void                resetWsaaDeferStateLocked();
    void                rollbackStagedWsaaStateLocked(rdna4_agdc_port_state *outAgdc);
    void                publishTransformPropertiesUnlocked(uint32_t transform);
    IOReturn            commitDisplayModeUnlocked(IODisplayModeID displayMode, IOIndex depth,
                                                  bool fromWsaaFlush,
                                                  bool transitionAlreadyCounted = false);
    void                loadActiveModeDims(uint32_t *timingW, uint32_t *timingH,
                                           uint32_t *scaledW, uint32_t *scaledH) const;
    void                registerPeerWithDriver(GarnetDriver *driver);
    void                unregisterPeerFromDriver();
    GarnetDdcHeadConfig buildDdcHeadConfigLocked() const;
    void                attachDdcUnlocked();
    void                detachDdcUnlocked();
    rdna4hdcp::DisplayBinding buildHdcpBindingLocked(bool *outIsHpo, bool *outIsFrl) const;
    void                publishHdcpStateProperty();
    void                syncHdcpBindingUnlocked(bool connected,
                                                const rdna4hdcp::DisplayBinding &binding,
                                                bool isHpo, bool isFrl);
    IOReturn            handleHdcpGetAttrUnlocked(IOSelect attribute, uintptr_t *value);
    IOReturn            handleHdcpSetAttrUnlocked(IOSelect attribute, uintptr_t value);
    void                publishAttrTelemetry();
    void                syncGammaForDisplayTransition(bool reconnect);
    bool                readRegistryTransformUnlocked(uint32_t *outTransform);

    // EDID & AUX/I2C readback (GarnetPrimaryFbEdidAux.cpp)
    bool detectLiveOutputLocked(GarnetDriver *driver, rdna4aux::ActiveOutput *out);
    bool loadProviderEdidLocked();
    bool refreshLiveEdidLocked(GarnetDriver *driver);
    void queryClockCapsLocked(GarnetDriver *driver);
    void decodeEdidCapsLocked();
    void publishEdidProperty();
    void publishTimingRangeProperty();

    // Modeset, HDR10, Audio, VRR (GarnetPrimaryFbModeset.cpp)
    bool     coldBringupPrimaryLocked(GarnetDriver *driver, uint32_t preferredHpd = 0xFFFFFFFFu);
    bool     coldWakePrimaryLocked(GarnetDriver *driver, bool *outHdrChanged,
                                   bool *outHdrActive, bool *outSameEdid);
    IOReturn applyHardwareModeLocked(IODisplayModeID modeId, IOIndex depth,
                                     bool forceRetrain = false,
                                     bool deferPostModePolicy = false,
                                     bool *outHdrChanged = nullptr,
                                     bool hdrStateChanged = false,
                                     bool forceDmlResize = false);
    IOReturn applyPlaneDepthOnlyLocked(IOIndex depth,
                                       bool *outHdrChanged = nullptr,
                                       bool *outHdrActive = nullptr);
    void     syncHdr10SignalingLocked(bool *outHdrChanged, bool *outHdrActive,
                                      bool forceReprogram = false);
    void     syncHdrExitTimer();
    void     teardownHdrExitTimer();
    static void wakeRetryTrampoline(OSObject *target, IOTimerEventSource *sender);
    void     onWakeRetry();
    void     armWakeRetryLocked();
    void     syncWakeRetry();
    void     teardownWakeRetry();
    void     onHdrExitTimer();
    static void hdrExitTimerTrampoline(OSObject *target, IOTimerEventSource *sender);
    void     syncAudioAndVrrLocked(GarnetDriver *driver, const rdna4edidmodes::DetailedTiming &timing,
                                   bool auxAlreadyHeld = false);
    void     teardownAudioAndVrrLocked(GarnetDriver *driver, const char *reason,
                                       bool auxAlreadyHeld = false);
    bool     disarmFams2BeforeVrrLocked(GarnetDriver *driver);
    void     syncVrrOnlyLocked(GarnetDriver *driver, const rdna4edidmodes::DetailedTiming &timing,
                               bool auxAlreadyHeld = false);
    void     teardownVrrOnlyLocked(GarnetDriver *driver, const char *reason,
                                   bool auxAlreadyHeld = false);
    IOReturn applyVrrOsToggleLocked(GarnetDriver *driver, bool enable, bool fromAttr,
                                    bool *outNeedUclkWatchdog);
    bool     applyAudioRateLocked(uint32_t rate_hz, uint32_t channels, uint32_t endpoint,
                                  const rdna4edidmodes::DetailedTiming *overrideTiming = nullptr);
    void     replayCachedAudioRateLocked(const rdna4edidmodes::DetailedTiming *overrideTiming = nullptr);

    // FAMS2, DET, UCLK pin/watchdog, DPMS, idle sleep (GarnetPrimaryFbFams2Pm.cpp)
    void     initForPM();
    void     configureDetForActivePipe(GarnetDriver *driver, uint32_t targetDetSegs = 0u);
    void     configureDmlFams2AndDetLocked(GarnetDriver *driver,
                                           const rdna4edidmodes::DetailedTiming *overrideTiming,
                                           bool dscEnabled);
    void     optimizeDet0AndUclkLocked(GarnetDriver *driver);
    bool     pinUclkForModesetLocked(GarnetDriver *driver);
    void     updateUclkPolicyLocked(GarnetDriver *driver,
                                    const rdna4edidmodes::DetailedTiming *overrideTiming = nullptr,
                                    bool dscEnabled = false);
    void     syncFams2AtomicsLocked();
    void     publishSubvpStatusLocked(GarnetDriver *driver, const char *status);
    rdna4pwr::Fams2ModeProof currentFams2ProofLocked() const;
    uint32_t currentDetBytesLocked() const;
    void     resetFams2AfterWakeLocked();
    void     disarmFams2Locked(GarnetDriver *driver, rdna4fams2rt::DisarmReason reason, bool pinUclk);
    void     checkSubvpCursorEligibility(GarnetDriver *driver, bool visible, uint32_t w, uint32_t h);
    void     scheduleUclkWatchdogLocked();
    void     syncUclkWatchdog();
    void     teardownUclkWatchdog();
    void     onUclkWatchdog();
    IOReturn applyDpmsLocked(bool blank, bool *coldWokeOut = nullptr, bool *coldHdrActiveOut = nullptr);
    void     finishColdWakeUnlocked(GarnetDriver *driver, bool hdrActive);
    void     acquireIdleSleepAssertionIfNeeded();
    void     releaseIdleSleepAssertion();
    static void uclkWatchdogTrampoline(OSObject *target, IOTimerEventSource *sender);

    // VBL & HPD IRQ + timers + drain (GarnetPrimaryFbVblHpd.cpp)
    uint32_t vblInitialTimeoutUs() const;
    void     setupVblAndHpdTimers();
    void     teardownVblAndHpdTimers();
    void     vblDispatchDrain();
    void     connectDispatchDrain();
    void     fireConnectInterrupt();
    void     scheduleConnectReplayIfOwed();
    void     onVblTimer();
    void     onHpdTimer();
    void     onConnectReplayTimer();
    void     syncHardwareVbl(bool want, GarnetDriver *knownDriver = nullptr);
    void     syncHardwareHpd(bool want, GarnetDriver *knownDriver = nullptr);
    void     scheduleVblTimerIfEnabled(bool beginBlankDrain = false);
    void     armHardwareVblIfReady(GarnetDriver *driver);
    void     armHardwareHpdIfReady(GarnetDriver *driver);
    static void vblTimerTrampoline(OSObject *target, IOTimerEventSource *sender);
    static void hpdTimerTrampoline(OSObject *target, IOTimerEventSource *sender);
    static void connectReplayTimerTrampoline(OSObject *target, IOTimerEventSource *sender);

    // Hardware cursor (GarnetPrimaryFbCursor.cpp)
    bool     initCursorSlot(GarnetDriver *driver);
    void     teardownCursorSlot();
    void     disableCursorLocked(GarnetDriver *driver, bool forceHw = false);
    void     suspendCursorForDpms(GarnetDriver *driver);
    void     clearCursorDpmsSuspended(bool invalidateVram);
    void     restoreCursorAfterDpms(GarnetDriver *driver);
    void     suspendCursorForRotation(GarnetDriver *driver);
    void     restoreCursorAfterRotation(GarnetDriver *driver);
    void     markCursorNeedsProgram();
    bool     packAndUploadCursorLocked(GarnetDriver *driver,
                                       uint32_t timingW, uint32_t timingH,
                                       uint32_t scaledW, uint32_t scaledH);
    bool     programCursorHardwareLocked(bool moveOnly = false, bool visibilityChanged = false);
    void     reprogramCursorAfterModeset();
    void     flushDeferredCursorAfterWsaa();

    // Core IOKit / console / mode state
    // Lock hierarchy: fFbLock -> fCursorLock -> fVblLock / fHpdLock (never reversed).
    // IH callbacks (onHardwareVbl / onHardwareHpd) touch ONLY fVblLock / fHpdLock and never sleep.
    IOPCIDevice                *fPci          { nullptr };
    IOLock                     *fFbLock       { nullptr };
    IOLock                     *fVblLock      { nullptr };
    IOLock                     *fHpdLock      { nullptr };
    IOLock                     *fCursorLock   { nullptr };
    uint32_t                    fGpuIndex     { 0xFFFFFFFFu };
    GarnetDriver               *retainOwnerDriver() const;
    uint64_t                    fBar0Phys     { 0ull };
    uint64_t                    fBar0Size     { 0ull };
    uint64_t                    fConsolePhys  { 0ull };
    uint64_t                    fConsoleLen   { 0ull };
    uint32_t                    fConsoleW     { 0u };
    uint32_t                    fConsoleH     { 0u };
    uint32_t                    fConsoleRow   { 0u };
    uint32_t                    fConsoleDepth { 32u };
    uint64_t                    fPeerGen      { 0ull };
    bool                        fPeerReg      { false };
    bool                        fControllerUp { false };
    bool                        fDriverReady  { false };
    bool                        fOwnsBootConsole { false };
    volatile uint32_t           fStopping     { 0u };

    // Active pipe, connector, EDID, mode table, color/HDR state
    // Always use fVblOtg (never fActiveOtg) for active OTG identity!
    volatile uint32_t           fVblOtg       { 0u };
    volatile uint32_t           fHpdPin       { 0u };
    volatile uint32_t           fReservedOutputAtomic { 0xFFFFFFFFu };
    volatile uint32_t           fFrlDigAtomic { 0xFFFFFFFFu };
    uint32_t                    fAuxInst      { 0u };
    uint32_t                    fDdcLine      { 0u };
    bool                        fIsDp         { true };
    bool                        fDisplayConnected { true };
    volatile uint32_t           fDisplayConnectedAtomic { 1u };
    volatile uint32_t           fActiveOutputFoundAtomic { 0u };
    bool                        fDpmsBlanked  { false };
    volatile uint32_t           fDpmsBlankedAtomic { 0u };
    volatile uint32_t           fSystemSleeping { 0u };
    volatile uint32_t           fS5Quiesced   { 0u };
    bool                        fDpmsAllowed  { true };
    bool                        fPmRegistered { false };
    bool                        fRegisteredPmChild { false };
    uint32_t                    fPowerState   { 2u };
    volatile uint32_t           fPowerStateAtomic { 2u };
    uint32_t                    fConnPower    { 1u };
    uint32_t                    fSystemPowerState { 1u };
    volatile uint32_t           fDarkWakeAtomic { 0u };
    rdna4fbprimary::HibernateBootState fPmBootState {};
    rdna4fbprimary::SdpPacketRecord fLastSdp  {};
    uint32_t                    fSdpIngestCount { 0u };
    bool                        fDdcAttached  { false };
    rdna4det::DchubbubS3Snapshot fDchubbubS3Snap {};
    rdna4aux::ActiveOutput      fActiveOutput {};
    rdna4aux::DpcdCaps          fDpcdCaps     {};
    uint32_t                    fMaxDispClkKhz { 0u };
    uint32_t                    fMaxDppClkKhz  { 0u };
    rdna4modeset::HdrMeta       fHdrMeta      {};
    rdna4dpms::DpSavedState     fDpmsSavedDp  {};
    rdna4dpms::HdmiSavedState   fDpmsSavedHdmi {};
    rdna4hdmiauto::HdmiSinkCaps fHdmiCaps     {};
    rdna4dppp::DpDualModeCaps   fDpDualMode   {};
    rdna4hdmiauto::ScdcProbe    fScdcProbe    {};
    rdna4hdmi::HdmiPriorLink    fHdmiPrior    {};
    rdna4dcn::AudioRuntimeState fAudio        {};
    rdna4dcn::VrrRuntimeState   fVrr          {};
    bool                        fVrrAttrEnabled { false };
    bool                        fVrrModeEnabled { false };
    bool                        fRotateAllowed  { true };
    uint32_t                    fTransform      { 0u };
    volatile uint32_t           fTransformAtomic { 0u };
    uint8_t                     fTrainedLinkRate { 0x14u };
    uint8_t                     fTrainedLanes    { 4u };
    uint16_t                    fDscBppX16       { 0u };
    uint8_t                     fDscSlices       { 0u };
    bool                        fDscOn           { false };
    bool                        fOdmCombined     { false };
    volatile uint32_t           fPartnerPipe     { 0xFFFFFFFFu };

    uint32_t activeGammaPipes(uint32_t outPipes[2]) const {
        const uint32_t pri = activeOtg();
        outPipes[0] = pri;
        const uint32_t partner = __atomic_load_n(&fPartnerPipe, __ATOMIC_ACQUIRE);
        if (partner < DCN41_NUM_PIPES && partner != pri) {
            outPipes[1] = partner;
            return 2u;
        }
        return 1u;
    }

    uint8_t                     fEdid[rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize] {};
    size_t                      fEdidLen      { 0u };
    rdna4edidmodes::CtaColorCaps fCtaCaps     {};
    uint8_t                     fSinkMaxBpc   { 8u };
    uint8_t                     fLinkBpc      { 8u };
    uint8_t                     fLinkBpcCap   { 10u };
    rdna4fbprimary::DesktopMetalGateIn fDesktopMetalGate {};
    bool                        fAccelUnavailable { false };
    bool                        fAccelUnavailNotified { false };
    bool                        fAccelRuntimeDegraded { false };
    bool                        fAllow30Bit   { false };
    bool                        fHdrAdvOn     { false };
    bool                        fHdr10Gate    { false };
    bool                        fHdrRequested { false };
    bool                        fHdrMetaValid { false };
    bool                        fHdrActive    { false };
    bool                        fHdrPayloadDirty { false };
    bool                        fConsoleClean { false };
    uint32_t                    fHdrRefWhiteNits { 203u };
    rdna4modeset::HdrExitGsp3DeferState fHdrExitDefer {};

    rdna4fbprimary::ModeTable        fModes   {};
    rdna4fbprimary::FbTelemetryState fTelem   {};
    IODisplayModeID                  fCurrentMode  { 1 };
    IOIndex                          fCurrentDepth { 0 };
    uint32_t                         fWsaaState    { 0u };
    volatile uint32_t                fWsaaDeferAtomic { 0u };
    uint64_t                         fWsaaDeferEnterNs { 0ull };
    bool                             fWsaaTransactional { false };
    bool                             fWsaaDeferredModePending { false };
    bool                             fWsaaDeferredGammaPending { false };
    IODisplayModeID                  fHwCommittedMode { 1 };
    IOIndex                          fHwCommittedDepth { 0 };
    uint32_t                         fHwCommittedTransform { 0u };
    bool                             fHwCommittedVrrMode { false };
    bool                             fHwCommittedHdrReq { false };
    bool                             fHwCommittedHdrMetaValid { false };
    uint32_t                         fHwCommittedHdrRefWhiteNits { 203u };
    rdna4modeset::HdrMeta            fHwCommittedHdrMeta {};

    // VBL / HPD workloop, timers, slots, storm guard
    IOWorkLoop                 *fWorkLoop       { nullptr };
    IOTimerEventSource         *fVblTimer       { nullptr };
    IOTimerEventSource         *fHpdTimer       { nullptr };
    IOTimerEventSource         *fConnectReplayTimer { nullptr };
    IOTimerEventSource         *fUclkTimer      { nullptr };
    IOTimerEventSource         *fHdrExitTimer   { nullptr };
    // One delayed retry after a DPMS wake that did not light the output (all under fFbLock).
    IOTimerEventSource         *fWakeRetryTimer { nullptr };
    bool                        fWakeRetryAllowed { true };
    bool                        fWakeRetryPending { false };
    bool                        fInWakeRetry      { false };
    bool                        fWakeUnconfirmed  { false };
    IrqSlot                     fVblSlot        {};
    IrqSlot                     fConnectSlot    {};
    rdna4hpd::ConnectOwedLatch  fConnectOwed    {};
    bool                        fHwVblArmed     { false };
    bool                        fHwHpdArmed     { false };
    bool                        fHpdRecoverAllowed { true };
    volatile uint32_t           fVblPeriodUs    { 16667u };
    volatile uint32_t           fActivePixClkKhz { 0u };
    // Packed active physical timing & backing/scaled dims for tear-free lockless cursor reads:
    // [15:0]=timingW, [31:16]=timingH, [47:32]=scaledW, [63:48]=scaledH (updated under fFbLock).
    alignas(8) volatile uint64_t fActiveModeDims { 0ull };
    uint64_t                    fLastHwVblNs    { 0ull };
    uint64_t                    fLastVblDispatchNs { 0ull };
    alignas(8) volatile uint64_t fVblCountAtomic { 0ull };
    alignas(8) volatile uint64_t fLastVblNsAtomic { 0ull };
    void     updateVblArmedLocked() {
        const bool armed = rdna4vbl::vbl_armed_for_flip(
            fVblSlot.used, fVblSlot.proc != nullptr, fVblSlot.enabled,
            fHwVblArmed, fVblTimer != nullptr, /*online=*/true,
            __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
        __atomic_store_n(&fVblArmedAtomic, armed ? 1u : 0u, __ATOMIC_RELEASE);
    }
    uint32_t                    fVblInFlight    { 0u };
    volatile uint32_t           fVblArmedAtomic { 0u };
    uint32_t                    fConnectInFlight { 0u };
    uint32_t                    fHpdPendingSense { 1u };
    bool                        fHpdPendingShort { false };
    bool                        fHpdSawDisconnect { false };
    rdna4vbl::RateStormGuard    fVblStorm       {};
    rdna4vbl::OfflineVblDrain   fVblOfflineDrain {};
    rdna4vbl::RateStormGuard    fHpdStorm[rdna4hpd::kMaxHpdPins] {};

    // FAMS2 / DET / UCLK / Idle sleep assertion state
    bool                        fDet0Allowed    { true };
    bool                        fUclkForcePin   { false };
    bool                        fFams2Allowed   { true };
    bool                        fMallAllowed    { false };
    rdna4pwr::SubvpStage        fSubvpStage     { rdna4pwr::SubvpStage::kOff };
    bool                        fDet0Expanded   { false };
    uint64_t                    fModeGeneration { 0ull };
    rdna4fams2rt::RuntimeState  fFams2          {};
    volatile uint32_t           fFams2Live      { 0u };
    volatile uint32_t           fSubvpActive    { 0u };
    enum class UclkFloor : uint8_t { Unmanaged = 0, Pinned = 1, MayBeLowered = 2 };
    UclkFloor                   fUclkFloor      { UclkFloor::Unmanaged };
    bool                        fUclkPinned     { false };
    bool                        fUclkUnpinTripped { false };
    uint64_t                    fUclkWatchGeneration { 0ull };
    uint8_t                     fUclkRecoveryAttempts { 0u };
    uint64_t                    fIdleSleepAssertion { 0ull };
    uint32_t                    fTransitionCount { 0u };

    // Hardware cursor state (protected by fCursorLock)
    amdgpu::VRAMAllocation      fCursorVram     {};
    IODeviceMemory             *fCursorSlotMem  { nullptr };
    IOMemoryMap                *fCursorSlotMap  { nullptr };
    uint64_t                    fCursorMcAddr   { 0ull };
    uint32_t                    fCursorSlotTotalBytes { 0u };
    uint8_t                     fCursorActiveSlot { 0u };
    uint8_t                     fCursorProgrammedSlot { 0u };
    uint32_t                   *fCursorStage    { nullptr };
    uint32_t                   *fCursorPacked   { nullptr };
    uint32_t                    fCursorW        { 0u };
    uint32_t                    fCursorH        { 0u };
    uint32_t                    fCursorHotX     { 0u };
    uint32_t                    fCursorHotY     { 0u };
    uint32_t                    fCursorRawW     { 0u };
    uint32_t                    fCursorRawH     { 0u };
    uint32_t                    fCursorRawHotX  { 0u };
    uint32_t                    fCursorRawHotY  { 0u };
    uint32_t                    fCursorPackedTimingW { 0u };
    uint32_t                    fCursorPackedTimingH { 0u };
    uint32_t                    fCursorPackedScaledW { 0u };
    uint32_t                    fCursorPackedScaledH { 0u };
    SInt32                      fCursorX        { 0 };
    SInt32                      fCursorY        { 0 };
    bool                        fCursorVisible  { false };
    volatile uint32_t           fCursorReady    { 0u };
    bool                        fCursorNeedsProgram { false };
    bool                        fCursorDpmsSuspended { false };
    bool                        fDpmsSavedCursorVisible { false };
    uint8_t                     fCursorOdmVisMask { 0u };
};

#undef GARNET_FB_BASE_CLASS
#undef GARNET_FB_OVERRIDE

#endif /* GarnetPrimaryFramebuffer_hpp */
