// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDisplayNub.hpp: Persistent IOService nubs published under IOPCIDevice
// for secondary display heads, exposing "garnet.disp.ops" (ABI 3) and optional
// state/gamma/connect-IRQ/VBL-IRQ/DDC/mode platform functions so GarnetFramebuffer
// attaches at boot and transitions online <-> offline cleanly across cold boot
// and hotplug.
#pragma once

#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <stddef.h>
#include <stdint.h>

#include "GarnetDisplayOps.h"
#include "amd/amdgpu_gmc.h"
#include "dcn/dcn41_ddc_ci_pure.h"
#include "dcn/dcn41_hdmi_auto_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn41_vbl_irq_pure.h"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_vrr.h"
#include "dcn/edid_modes_pure.h"
#include "dcn/primary_fb_pure.h"

namespace rdna4dcn {
struct SecondarySlotLinkInfo;
}

class GarnetDriver;

void garnet_display_nub_notify_accel_unavailable(GarnetDriver *driver);

class GarnetDisplayNub : public IOService {
	OSDeclareDefaultStructors(GarnetDisplayNub)

public:
	using IOService::callPlatformFunction;

	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
	                              void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;
	IOReturn message(UInt32 type, IOService *provider, void *argument) APPLE_KEXT_OVERRIDE;
	unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) APPLE_KEXT_OVERRIDE;
	unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) APPLE_KEXT_OVERRIDE;
	IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) APPLE_KEXT_OVERRIDE;
	void systemWillShutdown(IOOptionBits specifier) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;

	// Pre-create persistent offline secondary nubs (1..count) under owner->pci()
	// before GarnetAccel/WindowServer enumerate framebuffers.
	static uint32_t ensureSlots(GarnetDriver *owner, uint32_t count);

	// Upgrade slot snap.index to online in place (creating the slot first if needed)
	// and dispatch an async connect-change notification to GarnetFramebuffer.
	static bool publishDynamic(GarnetDriver *owner,
	                           const GarnetDispSnap &snap,
	                           uint32_t hTotal,
	                           uint32_t vTotal,
	                           bool isDp,
	                           const rdna4dcn::SecondarySlotLinkInfo *linkInfo = nullptr);

	// Transition slot index offline in place without calling synchronous terminate().
	// When deferConnectNotify is true, returns true if the caller must later invoke
	// notifyConnectChange(index) after hardware teardown finishes.
	static bool quiesce(uint32_t index, bool notifyOs = true, bool deferConnectNotify = false);
	static void notifyConnectChange(uint32_t index);

	// Fence all nubs for S5/restart without terminating or acquiring display leases.
	static void quiesceAllForShutdown();

	static void withdraw(uint32_t index);
	static void shutdownAll();

	static bool anyPublished();
	static uint32_t publishedCount();
	static uint32_t slotCapacity();
	static bool onlineForIndex(uint32_t index);
	static IOService *framebufferOf(uint32_t index, bool requireOnline = false);

	static bool activeRegionForIndex(uint32_t index,
	                                 uint64_t *w,
	                                 uint64_t *h,
	                                 uint64_t *stride,
	                                 uint64_t *bytes);
	static bool displayGeometryForIndex(uint32_t index,
	                                    uint32_t *wOut,
	                                    uint32_t *hOut,
	                                    uint64_t *pixHzOut = nullptr,
	                                    uint32_t *hTotalOut = nullptr,
	                                    uint32_t *vTotalOut = nullptr);
	static bool writeRegion(uint32_t index, uint64_t offset, const void *src, size_t len);
	static bool timingForIndex(uint32_t index, uint32_t *otgOut, uint64_t *pixHzOut);
	static void notifyHardwareVbl(uint32_t otg);
	static bool vblArmedForIndex(uint32_t index);
	static void publishHdrRefWhite(uint32_t index, uint32_t effNits);
	static void notifyAccelUnavailable(GarnetDriver *driver);

private:
	static const GarnetDispOps kDispOps;
	static int opSnapshot(void *nub, struct GarnetDispSnap *out);
	static int opPower(void *nub, uint32_t state);
	static void opTrace(uint32_t ev, uint64_t a, uint64_t b);
	static void connectNotifyCallback(void *p0, void *p1);
	static void vblTimerTrampoline(OSObject *target, IOTimerEventSource *sender);
	static bool createSlotLockedUnlocked(GarnetDriver *owner, uint32_t index);

	void dispatchConnectChange();
	void ensureVblTimer();
	void teardownVbl(bool destroyWorkLoop);
	void vblDispatchDrain();
	void updateVblArmedLocked();
	void syncHardwareVbl(bool want);
	void updateVblOnlineState(bool online, uint32_t otg, uint32_t periodUs, bool allowOfflineDrain = false);
	void onHardwareVbl(uint32_t otg);
	void onVblTimer();
	void rebuildModesLocked(const rdna4dcn::SecondarySlotLinkInfo *linkInfo, bool allowDualDsc = false);
	void syncDesktopMetalGateLocked();
	rdna4fbprimary::DisplayAccelModeGates effectiveAccelGatesLocked() const;
	bool desktopMetalBackedLocked() const;
	bool allow30BitLocked() const;
	bool allowScaledModesLocked() const;
	void onAccelUnavailable(GarnetDriver *driver);
	const uint8_t *edidBytesLocked(size_t *lenOut) const;
	uint64_t computeMaxPixelClockHzLocked(bool allowDualDsc = false,
	                                      uint64_t *outBwBps = nullptr,
	                                      bool *outDscCap = nullptr) const;
	rdna4aux::ActiveOutput buildActiveOutputLocked() const;
	IOReturn handleGammaRequest(const GarnetDispGammaReq *req);
	IOReturn handleIrqRequest(const GarnetDispIrqReg *reg);
	IOReturn handleVblIrqRequest(const GarnetDispIrqReg *reg);
	IOReturn handleModeRequest(GarnetDispModeReq *req);
	IOReturn handleDdcRequest(const GarnetDispDdcReq *req);
	IOReturn handleCursorRequest(GarnetDispCursorReq *req);
	bool initCursorSlot();
	void teardownCursorSlot();
	void publishCursorModeDimsLocked();
	void syncCursorTopologyFromSlot(uint32_t dispIdx, bool online);
	bool packAndUploadCursorLocked(GarnetDriver *driver, uint32_t timingW, uint32_t timingH,
	                               uint32_t scaledW, uint32_t scaledH);
	bool programCursorHardwareLocked(bool moveOnly, bool visibilityChanged);
	void disableCursorHwLocked(GarnetDriver *driver, uint32_t otg, uint32_t hubp, uint32_t partnerHubp);
	void suspendCursorForDpms();
	void restoreCursorAfterDpms();
	void suspendCursorForRotation();
	void restoreCursorAfterRotation();
	void suspendCursorForModeset();
	void suspendCursorForQuiesce(bool touchHw);
	void reprogramCursorAfterModeset();
	void syncDdcAfterOnline(IOService *fb, bool forceAttach);
	void syncSecondaryAudio(const rdna4audio::AudioConfig *overrideCfg = nullptr,
	                        bool *outApplied = nullptr);
	void teardownSecondaryAudio(const char *reason, bool touchHw = true);
	void mirrorAudioPropertiesToFb(IOService *fb);
	void syncSecondaryVrr();
	void teardownSecondaryVrr(const char *reason, bool touchHw = true);
	void mirrorVrrPropertiesToFb(IOService *fb);
	void publishTransformProperties(IOService *fb, uint32_t transform);
	void syncSecondaryHdcpBinding(bool connected);
	void publishHdcpStateProperties(IOService *fb);

	GarnetDriver           *fOwner { nullptr };
	GarnetDispSnap          fSnap {};
	amdgpu::VRAMAllocation  fOfflineBacking {};
	bool                    fHasOfflineBacking { false };
	uint64_t                fOfflineAperPhys { 0ull };
	uint64_t                fOfflineAperLen { 0ull };
	uint64_t                fGeneration { 0ull };
	uint32_t                fSlotIndex { 0u };
	uint32_t                fHTotal { 0u };
	uint32_t                fVTotal { 0u };
	bool                    fIsDp { false };
	bool                    fSnapValid { false };
	bool                    fPmInited { false };
	volatile uint32_t       fStopping { 0u };

	rdna4fbprimary::ModeTable *fModes { nullptr };
	uint8_t                 fFullEdid[rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize] {};
	size_t                  fFullEdidLen { 0u };
	rdna4edidmodes::CtaColorCaps fCtaCaps {};
	rdna4aux::DpcdCaps      fDpcdCaps {};
	rdna4hdmiauto::HdmiSinkCaps fHdmiCaps {};
	uint32_t                fMaxDispClkKhz { 0u };
	uint32_t                fMaxDppClkKhz { 0u };
	int32_t                 fCurrentMode { 1 };
	int32_t                 fCurrentDepth { 0 };
	uint8_t                 fLinkBpc { 8u };
	uint8_t                 fLinkBpcCap { 10u };
	bool                    fHdrActive { false };
	bool                    fAllow30Bit { true };
	bool                    fHdrAdvOn { true };
	bool                    fHdr10Gate { true };
	bool                    fSynthOn { true };
	bool                    fScalerOn { true };
	bool                    fRotateAllowed { true };
	uint32_t                fTransform { 0u };
	bool                    fVrrAttrEnabled { false };
	bool                    fVrrModeEnabled { false };
	bool                    fVrrGateSnap { true };
	bool                    fVrrForceArmSnap { false };
	bool                    fVrrActiveSnap { false };
	rdna4vrr::VrrCaps       fVrrCapsSnap {};
	rdna4modeset::HdrMeta   fHdrMeta { rdna4modeset::defaultBt2020HdrMeta() };
	bool                    fHdrMetaValid { false };
	bool                    fHdrRequested { false };
	uint32_t                fHdrRefWhiteNits { 203u };
	rdna4fbprimary::DesktopMetalGateIn fDesktopMetalGate {};
	bool                    fAccelUnavailable { false };
	bool                    fAccelRuntimeDegraded { false };
	bool                    fAccelUnavailNotified { false };

	GarnetDispIrqProc       fIrqProc { nullptr };
	OSObject               *fIrqTarget { nullptr };
	void                   *fIrqRef { nullptr };
	bool                    fIrqEnabled { false };
	bool                    fIrqPending { false };

	IOLock                  *fVblLock { nullptr };
	IOWorkLoop              *fVblWorkLoop { nullptr };
	IOTimerEventSource      *fVblTimer { nullptr };
	GarnetDispIrqProc        fVblProc { nullptr };
	OSObject                *fVblTarget { nullptr };
	void                    *fVblRef { nullptr };
	bool                     fVblUsed { false };
	bool                     fVblEnabled { false };
	bool                     fHwVblArmed { false };
	uint64_t                 fLastHwVblNs { 0ull };
	uint64_t                 fLastVblDispatchNs { 0ull };
	rdna4vbl::RateStormGuard fVblStorm {};
	rdna4vbl::OfflineVblDrain fVblOfflineDrain {};
	volatile uint32_t        fVblInFlight { 0u };
	volatile uint32_t        fVblOtg { 0xFFFFFFFFu };
	volatile uint32_t        fVblPeriodUs { 16667u };
	volatile uint32_t        fVblOnline { 0u };
	volatile uint32_t        fVblArmedAtomic { 0u };

	uint8_t                 fDig { 0u };
	uint8_t                 fLink { 0u };
	uint8_t                 fHpdInst { 0u };
	uint8_t                 fAuxInst { 0u };
	uint8_t                 fTrainedLinkRate { 0u };
	bool                    fIsHdmiMode { false };

	IOService              *fFb { nullptr };
	bool                    fDdcAttached { false };
	rdna4ddc::SecondaryDdcBusKey fDdcBusKey {};

	IOLock                 *fAudioLock { nullptr };
	rdna4dcn::AudioRuntimeState fAudio {};
	IOLock                 *fVrrLock { nullptr };
	rdna4dcn::VrrRuntimeState fVrr {};

	IOLock                 *fCursorLock { nullptr };
	amdgpu::VRAMAllocation  fCursorVram {};
	uint64_t                fCursorMcAddr { 0ull };
	uint32_t                fCursorSlotTotalBytes { 0u };
	uint8_t                 fCursorActiveSlot { 0u };
	uint8_t                 fCursorProgrammedSlot { 0u };
	uint8_t                 fCursorOdmVisMask { 0u };
	uint32_t               *fCursorStage { nullptr };
	uint32_t               *fCursorPacked { nullptr };
	uint32_t                fCursorRawW { 0u };
	uint32_t                fCursorRawH { 0u };
	uint32_t                fCursorRawHotX { 0u };
	uint32_t                fCursorRawHotY { 0u };
	uint32_t                fCursorW { 0u };
	uint32_t                fCursorH { 0u };
	uint32_t                fCursorHotX { 0u };
	uint32_t                fCursorHotY { 0u };
	uint32_t                fCursorPackedTimingW { 0u };
	uint32_t                fCursorPackedTimingH { 0u };
	uint32_t                fCursorPackedScaledW { 0u };
	uint32_t                fCursorPackedScaledH { 0u };
	int32_t                 fCursorX { 0 };
	int32_t                 fCursorY { 0 };
	bool                    fCursorVisible { false };
	bool                    fCursorNeedsProgram { false };
	bool                    fCursorDpmsBlanked { false };
	bool                    fCursorDpmsSavedVisible { false };
	volatile uint32_t       fCursorReady { 0u };
	volatile uint32_t       fCursorOnline { 0u };
	volatile uint32_t       fCursorOtg { 0xFFFFFFFFu };
	volatile uint32_t       fCursorHubp { 0xFFFFFFFFu };
	volatile uint32_t       fCursorPartnerHubp { 0xFFFFFFFFu };
	volatile uint32_t       fCursorSegW { 0u };
	volatile uint32_t       fCursorPixClkKhz { 0u };
	volatile uint32_t       fCursorTransform { 0u };
	volatile uint64_t       fCursorModeDims { 0ull };
};
