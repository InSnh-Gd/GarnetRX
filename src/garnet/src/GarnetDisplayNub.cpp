// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// GarnetDisplayNub.cpp: Persistent ABI 3 secondary display nub lifecycle,
// IOFBDependentID/Index publication, PM passthrough, DCN gamma forwarding,
// and async connect-change ('dci ') dispatch for cold boot and hotplug.
#include "GarnetDisplayNub.hpp"
#include "GarnetBootSequencer.hpp"
#include "GarnetDriver.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "garnet_sw_vbl_deadline_pure.h"
#include "garnet_version.h"
#include "amd/amdgpu_log.h"
#include "amd/garnet_trace_ring.hpp"
#include "amd/garnet_trace_ring_pure.h"
#include "amd/native_disp.h"
#include "amd/native_edid_map_pure.h"
#include "amd/native_s1c.h"
#include "dcn/GarnetAudioRate.h"
#include "dcn/GarnetDisplayDdc.hpp"
#include "dcn/dcn.hpp"
#include "dcn/dcn41_cursor_pure.h"
#include "dcn/dcn41_gamma_hw.hpp"
#include "dcn/dcn41_hdcp_hw.hpp"
#include "dcn/dcn41_hdmi_auto.h"
#include "dcn/dcn_hdr_refwhite.hpp"
#include "dcn/dcn41_i2c_aux_xfer.hpp"
#include "dcn/dcn_audio.h"
#include "dcn/dcn_hdmi_modeset.h"
#include "dcn/dcn_multihead.h"
#include "dcn/dcn_display_pipe.h"
#include "dcn/dcn_secondary_plane.h"
#include "dcn/dcn_secondary_plane_pure.h"
#include "dcn/garnet_display_lease.h"
#include "dcn/primary_fb_pure.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <string.h>

#define NUBLOG(fmt, ...) AMDGPU_LOG("dispnub", fmt, ##__VA_ARGS__)

#define super IOService
OSDefineMetaClassAndStructors(GarnetDisplayNub, IOService)

namespace {

IOLock *gNubLock = nullptr;
GarnetDisplayNub *gNubs[GARNET_DISP_INDEX_MAX] {};
IOLock *gVblLookupLock = nullptr;
GarnetDisplayNub *gVblNubs[GARNET_DISP_INDEX_MAX] {};
rdna4swvbl::DeadlineState gNubSwVblState[GARNET_DISP_INDEX_MAX] {};
volatile uint32_t gNubVblArmedMask = 0u;
volatile uint32_t gPublishedCount = 0u;
volatile uint32_t gSlotCapacity = 1u;

rdna4swvbl::DeadlineState &sw_vbl_state_for_slot(uint32_t slotIndex) {
	const uint32_t idx = (slotIndex >= 1u && slotIndex <= GARNET_DISP_INDEX_MAX)
	                         ? (slotIndex - 1u) : 0u;
	return gNubSwVblState[idx];
}

uint64_t nub_vbl_us_to_abs(uint32_t us) {
	uint64_t ticks = 0ull;
	clock_interval_to_absolutetime_interval(us, kMicrosecondScale, &ticks);
	return ticks;
}

uint64_t nub_now_ns() {
	uint64_t abstime = 0ull, ns = 0ull;
	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns;
}

uint32_t vbl_period_us_from_timing(uint64_t pixHz, uint32_t hTotal, uint32_t vTotal) {
	if (pixHz == 0ull || hTotal == 0u || vTotal == 0u) return 16667u;
	const uint64_t totalPx = static_cast<uint64_t>(hTotal) * static_cast<uint64_t>(vTotal);
	if (totalPx == 0ull || totalPx > (UINT64_MAX / 1000000ull)) return 16667u;
	const uint64_t us = (totalPx * 1000000ull) / pixHz;
	if (us < 1000ull) return 1000u;
	if (us > 100000ull) return 100000u;
	return static_cast<uint32_t>(us);
}

void ensure_vbl_lookup_lock() {
	if (gVblLookupLock) return;
	IOLock *l = IOLockAlloc();
	if (l && !OSCompareAndSwapPtr(nullptr, l, &gVblLookupLock)) IOLockFree(l);
}

// Clean 2-state PM passthrough: state 1 outputs kIOPMPowerOn so child
// IOFramebuffer's inputPowerRequirement (kIOPMPowerOn) is satisfied immediately
// without pinning child power states or deadlocking PMHaltWorker on shutdown.
IOPMPowerState gNubPowerStates[2] = {
	{ kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
	{ kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};

void ensure_nub_lock() {
	if (gNubLock) return;
	IOLock *l = IOLockAlloc();
	if (l && !OSCompareAndSwapPtr(nullptr, l, &gNubLock)) IOLockFree(l);
}

void recount_published_locked() {
	uint32_t cnt = 0u;
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		if (gNubs[i] != nullptr && gNubs[i]->getProperty("Garnet,Online") == kOSBooleanTrue) {
			++cnt;
		}
	}
	__atomic_store_n(&gPublishedCount, cnt, __ATOMIC_RELEASE);
}

bool nub_owned_locked(const void *raw, uint32_t *indexOut) {
	if (!raw) return false;
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		if (gNubs[i] == raw) {
			if (indexOut) *indexOut = i + 1u;
			return true;
		}
	}
	return false;
}

bool nub_disp_permanently_disarmed(bool runtimeHung) {
	if (runtimeHung || !rdna4disp_pipe_adopted()) return false;
	if (rdna4disp_is_armed()) return false;
	if (rdna4disp_ws_rearm_pending()) return false;
	return !rdna4disp_is_armed();
}

thread_call_t gConnectNotifyCall = nullptr;
volatile uint32_t gConnectNotifyPendingMask = 0u;

void schedule_connect_notify_async(uint32_t slotIndex, thread_call_func_t fn) {
	if (slotIndex < 1u || slotIndex > GARNET_DISP_INDEX_MAX || !fn) return;
	thread_call_t call = __atomic_load_n(&gConnectNotifyCall, __ATOMIC_ACQUIRE);
	if (!call) {
		thread_call_t created = thread_call_allocate(fn, nullptr);
		if (!created) return;
		if (!OSCompareAndSwapPtr(nullptr, created, &gConnectNotifyCall)) {
			thread_call_free(created);
		}
		call = __atomic_load_n(&gConnectNotifyCall, __ATOMIC_ACQUIRE);
	}
	if (!call) return;
	(void)__atomic_fetch_or(&gConnectNotifyPendingMask, 1u << (slotIndex - 1u), __ATOMIC_ACQ_REL);
	(void)thread_call_enter(call);
}

IOReturn gamma_status_to_ioreturn(dcn41_gamma_status_t st) {
	switch (st) {
	case DCN41_GAMMA_OK:
	case DCN41_GAMMA_ERR_HW_UNAVAILABLE:
	case DCN41_GAMMA_ERR_HDR10_LOCKED:
		return kIOReturnSuccess;
	case DCN41_GAMMA_ERR_NULL:
	case DCN41_GAMMA_ERR_BAD_PIPE:
	case DCN41_GAMMA_ERR_BAD_CHANNELS:
	case DCN41_GAMMA_ERR_BAD_COUNT:
	case DCN41_GAMMA_ERR_BAD_WIDTH:
		return kIOReturnBadArgument;
	case DCN41_GAMMA_ERR_QUIESCED:
		return kIOReturnNotReady;
	default:
		return kIOReturnIOError;
	}
}

static_assert(sizeof(IODetailedTimingInformationV2) == 160u,
              "IODetailedTimingInformationV2 size drift");
static_assert(sizeof(IODisplayTimingRangeV2) == 312u,
              "IODisplayTimingRangeV2 size drift");
static_assert(sizeof(IODisplayScalerInformation) == 48u,
              "IODisplayScalerInformation size drift");
static_assert(__builtin_offsetof(IOFBDisplayModeDescription, timingInfo.detailedInfo.v2) == 44u,
              "IOFBDisplayModeDescription detailedInfo.v2 offset drift");

constexpr size_t kSecV2MaxStretchOff = 150u;
constexpr size_t kSecV2MaxShrinkOff  = 152u;
constexpr size_t kSecModeDescV2Off   = __builtin_offsetof(IOFBDisplayModeDescription, timingInfo.detailedInfo.v2);

rdna4fbprimary::DetailedTimingCandidate sec_candidate_from_v2(const IODetailedTimingInformationV2 &v2) {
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
	const uint8_t *raw = reinterpret_cast<const uint8_t *>(&v2);
	memcpy(&c.vBlankMaxStretch, raw + kSecV2MaxStretchOff, sizeof(c.vBlankMaxStretch));
	memcpy(&c.vBlankMaxShrink, raw + kSecV2MaxShrinkOff, sizeof(c.vBlankMaxShrink));
	return c;
}

void sec_fill_timing_range_v2(const rdna4fbprimary::TimingRangeV2Spec &s, IODisplayTimingRangeV2 *tr) {
	bzero(tr, sizeof(*tr));
	tr->version                        = s.version;
	tr->minPixelClock                  = s.minPixelClock;
	tr->maxPixelClock                  = s.maxPixelClock;
	tr->maxPixelError                  = s.maxPixelError;
	tr->supportedSyncFlags             = s.supportedSyncFlags;
	tr->supportedSignalLevels          = s.supportedSignalLevels;
	tr->supportedSignalConfigs         = s.supportedSignalConfigs;
	tr->minFrameRate                   = s.minFrameRate;
	tr->maxFrameRate                   = s.maxFrameRate;
	tr->minLineRate                    = s.minLineRate;
	tr->maxLineRate                    = s.maxLineRate;
	tr->maxHorizontalTotal             = s.maxHorizontalTotal;
	tr->maxVerticalTotal               = s.maxVerticalTotal;
	tr->charSizeHorizontalActive       = s.charSizeHorizontalActive;
	tr->charSizeHorizontalBlanking     = s.charSizeHorizontalBlanking;
	tr->charSizeHorizontalSyncOffset   = s.charSizeHorizontalSyncOffset;
	tr->charSizeHorizontalSyncPulse    = s.charSizeHorizontalSyncPulse;
	tr->charSizeVerticalActive         = s.charSizeVerticalActive;
	tr->charSizeVerticalBlanking       = s.charSizeVerticalBlanking;
	tr->charSizeVerticalSyncOffset     = s.charSizeVerticalSyncOffset;
	tr->charSizeVerticalSyncPulse      = s.charSizeVerticalSyncPulse;
	tr->charSizeHorizontalBorderLeft   = s.charSizeHorizontalBorderLeft;
	tr->charSizeHorizontalBorderRight  = s.charSizeHorizontalBorderRight;
	tr->charSizeVerticalBorderTop      = s.charSizeVerticalBorderTop;
	tr->charSizeVerticalBorderBottom   = s.charSizeVerticalBorderBottom;
	tr->charSizeHorizontalTotal        = s.charSizeHorizontalTotal;
	tr->charSizeVerticalTotal          = s.charSizeVerticalTotal;
	tr->minHorizontalActiveClocks      = s.minHorizontalActiveClocks;
	tr->maxHorizontalActiveClocks      = s.maxHorizontalActiveClocks;
	tr->minHorizontalBlankingClocks    = s.minHorizontalBlankingClocks;
	tr->maxHorizontalBlankingClocks    = s.maxHorizontalBlankingClocks;
	tr->minHorizontalSyncOffsetClocks  = s.minHorizontalSyncOffsetClocks;
	tr->maxHorizontalSyncOffsetClocks  = s.maxHorizontalSyncOffsetClocks;
	tr->minHorizontalPulseWidthClocks  = s.minHorizontalPulseWidthClocks;
	tr->maxHorizontalPulseWidthClocks  = s.maxHorizontalPulseWidthClocks;
	tr->minVerticalActiveClocks        = s.minVerticalActiveClocks;
	tr->maxVerticalActiveClocks        = s.maxVerticalActiveClocks;
	tr->minVerticalBlankingClocks      = s.minVerticalBlankingClocks;
	tr->maxVerticalBlankingClocks      = s.maxVerticalBlankingClocks;
	tr->minVerticalSyncOffsetClocks    = s.minVerticalSyncOffsetClocks;
	tr->maxVerticalSyncOffsetClocks    = s.maxVerticalSyncOffsetClocks;
	tr->minVerticalPulseWidthClocks    = s.minVerticalPulseWidthClocks;
	tr->maxVerticalPulseWidthClocks    = s.maxVerticalPulseWidthClocks;
	tr->minHorizontalBorderLeft        = s.minHorizontalBorderLeft;
	tr->maxHorizontalBorderLeft        = s.maxHorizontalBorderLeft;
	tr->minHorizontalBorderRight       = s.minHorizontalBorderRight;
	tr->maxHorizontalBorderRight       = s.maxHorizontalBorderRight;
	tr->minVerticalBorderTop           = s.minVerticalBorderTop;
	tr->maxVerticalBorderTop           = s.maxVerticalBorderTop;
	tr->minVerticalBorderBottom        = s.minVerticalBorderBottom;
	tr->maxVerticalBorderBottom        = s.maxVerticalBorderBottom;
	tr->maxNumLinks                    = s.maxNumLinks;
	tr->minLink0PixelClock             = s.minLink0PixelClock;
	tr->maxLink0PixelClock             = s.maxLink0PixelClock;
	tr->minLink1PixelClock             = s.minLink1PixelClock;
	tr->maxLink1PixelClock             = s.maxLink1PixelClock;
	tr->supportedPixelEncoding         = s.supportedPixelEncoding;
	tr->supportedBitsPerColorComponent = s.supportedBitsPerColorComponent;
	tr->supportedColorimetryModes      = s.supportedColorimetryModes;
	tr->supportedDynamicRangeModes     = s.supportedDynamicRangeModes;
	tr->maxBandwidth                   = s.maxBandwidth;
	tr->dscMinSliceHeight              = s.dscMinSliceHeight;
	tr->dscMaxSliceHeight              = s.dscMaxSliceHeight;
	tr->dscMinSliceWidth               = s.dscMinSliceWidth;
	tr->dscMaxSliceWidth               = s.dscMaxSliceWidth;
	tr->dscMinSlicePerLine             = s.dscMinSlicePerLine;
	tr->dscMaxSlicePerLine             = s.dscMaxSlicePerLine;
	tr->dscMinBPC                      = s.dscMinBPC;
	tr->dscMaxBPC                      = s.dscMaxBPC;
	tr->dscMinBPP                      = s.dscMinBPP;
	tr->dscMaxBPP                      = s.dscMaxBPP;
	tr->dscVBR                         = s.dscVBR;
	tr->dscBlockPredEnable             = s.dscBlockPredEnable;
}

bool audio_boot_arg_enabled() {
	uint32_t arg = 1u;
	const bool present = PE_parse_boot_argn("garnet-audio", &arg, sizeof(arg));
	return rdna4audio::boot_arg_enabled(present, arg);
}

struct SecAudioHwCookie {
	GarnetDriver *drv { nullptr };
	uint32_t otg { 0u };
};

uint32_t sec_audio_rd_seg1(void *, uint32_t off) {
	return rdna4dcn::readSeg(1u, off);
}

bool sec_audio_wr_seg1(void *, uint32_t off, uint32_t val) {
	return rdna4dcn::writeSegAllowlisted(1u, off, val, "dispnub-audio");
}

uint32_t sec_audio_rd_seg2(void *, uint32_t off) {
	return rdna4dcn::readSeg(2u, off);
}

bool sec_audio_wr_seg2(void *, uint32_t off, uint32_t val) {
	return rdna4dcn::writeSegAllowlisted(2u, off, val, "dispnub-audio");
}

bool sec_audio_wr_azalia(void *, uint32_t off, uint32_t val) {
	return rdna4dcn::writeAzaliaSeg2(off, val);
}

uint32_t sec_resolve_dp_dto_khz(const SecAudioHwCookie *cookie) {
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
	const uint32_t dtoMod = (cookie && cookie->otg < 4u)
	                            ? rdna4dcn::readSeg(1u, rdna4modeset::kSeg1DpDto0Modulo + cookie->otg * 4u)
	                            : 0u;
	return rdna4hdmiauto::resolve_dpref_clk_hz(pll, dfs, dtoMod) / 1000u;
}

rdna4audio::AudioHw make_sec_audio_hw(SecAudioHwCookie *cookie) {
	rdna4audio::AudioHw hw {};
	hw.cookie              = cookie;
	hw.rdSeg1              = sec_audio_rd_seg1;
	hw.wrSeg1              = sec_audio_wr_seg1;
	hw.rdSeg2              = sec_audio_rd_seg2;
	hw.wrSeg2              = sec_audio_wr_seg2;
	hw.wrAzaliaSeg2        = sec_audio_wr_azalia;
	hw.dpDtoSourceClockKhz = sec_resolve_dp_dto_khz(cookie);
	return hw;
}

bool vrr_boot_arg_enabled() {
	uint32_t arg = 1u;
	const bool present = PE_parse_boot_argn("garnet-vrr", &arg, sizeof(arg));
	return rdna4vrr::boot_arg_enabled(present, arg);
}

bool vrr_boot_arg_force_arm() {
	uint32_t arg = 1u;
	const bool present = PE_parse_boot_argn("garnet-vrr", &arg, sizeof(arg));
	return rdna4vrr::boot_arg_force_arm(present, arg);
}

bool rotate_boot_arg_enabled() {
	uint32_t arg = 1u;
	const bool present = PE_parse_boot_argn("garnet-rotate", &arg, sizeof(arg));
	return rdna4fbprimary::rotate_boot_arg_enabled(present, arg);
}

bool uhbr_boot_arg_enabled() {
	uint32_t arg = 1u;
	const bool present = PE_parse_boot_argn("garnet-uhbr", &arg, sizeof(arg));
	return rdna4uhbr::boot_arg_enabled(present, arg);
}

bool dp_dsc_boot_arg_enabled() {
	uint32_t arg = 1u;
	const bool present = PE_parse_boot_argn("garnet-dp-dsc", &arg, sizeof(arg));
	return rdna4uhbr::dp_dsc_boot_arg_enabled(present, arg);
}

uint32_t sec_vrr_rd_seg(void *, uint32_t seg, uint32_t off) {
	return rdna4dcn::readSeg(seg, off);
}

bool sec_vrr_wr_seg(void *, uint32_t seg, uint32_t off, uint32_t val) {
	return rdna4dcn::writeSegAllowlisted(seg, off, val, "dispnub-vrr");
}

uint32_t sec_vrr_rd_seg2(void *, uint32_t off) {
	return rdna4dcn::readSeg(2u, off);
}

bool sec_vrr_wr_seg2(void *, uint32_t off, uint32_t val) {
	return rdna4dcn::writeSegAllowlisted(2u, off, val, "dispnub-vrr");
}

uint64_t sec_vrr_now_us(void *) {
	return nub_now_ns() / 1000ull;
}

void sec_vrr_delay_us(void *, uint32_t us) {
	if (us > 0u) IODelay(us);
}

rdna4modeset::Hw make_sec_vrr_hw(SecAudioHwCookie *cookie) {
	rdna4modeset::Hw hw {};
	hw.cookie  = cookie;
	hw.rdSeg   = sec_vrr_rd_seg;
	hw.wrSeg   = sec_vrr_wr_seg;
	hw.nowUs   = sec_vrr_now_us;
	hw.delayUs = sec_vrr_delay_us;
	hw.auxIo   = rdna4aux::Io { cookie, sec_vrr_rd_seg2, sec_vrr_wr_seg2,
	                            sec_vrr_now_us, sec_vrr_delay_us, sec_vrr_rd_seg };
	return hw;
}

} // namespace

const GarnetDispOps GarnetDisplayNub::kDispOps = {
	GARNET_DISP_OPS_MAGIC,
	GARNET_DISP_ABI,
	GARNET_DISP_OPS_MIN,
	GARNET_KEXT_BUILD,
	GARNET_DISP_F_DYNAMIC_GEOM,
	0u,
	&GarnetDisplayNub::opSnapshot,
	&GarnetDisplayNub::opPower,
	&GarnetDisplayNub::opTrace,
	nullptr,
	nullptr,
	nullptr,
};

unsigned long GarnetDisplayNub::maxCapabilityForDomainState(IOPMPowerFlags domainState) {
	return (domainState & kIOPMPowerOn) ? 1ul : 0ul;
}

unsigned long GarnetDisplayNub::initialPowerStateForDomainState(IOPMPowerFlags domainState) {
	return (domainState & kIOPMPowerOn) ? 1ul : 0ul;
}

IOReturn GarnetDisplayNub::setPowerState(unsigned long, IOService *) {
	return kIOPMAckImplied;
}

void GarnetDisplayNub::systemWillShutdown(IOOptionBits specifier) {
	__atomic_store_n(&fStopping, 1u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&fCursorOnline, 0u, __ATOMIC_RELEASE);
	OSObject *dropTarget = nullptr;
	uint32_t slotIndex = 0u;
	bool wasDdc = false;
	if (gNubLock) {
		IOLockLock(gNubLock);
		slotIndex = fSlotIndex;
		wasDdc = fDdcAttached;
		fSnapValid = false;
		fIrqEnabled = false;
		fIrqPending = false;
		fIrqProc = nullptr;
		dropTarget = fIrqTarget;
		fIrqTarget = nullptr;
		fIrqRef = nullptr;
		IOLockUnlock(gNubLock);
	}
	if (dropTarget) dropTarget->release();
	teardownVbl(/*destroyWorkLoop=*/true);
	if (wasDdc && slotIndex < rdna4ddc::kMaxHeads) {
		garnet_ddc_on_s3_suspend(slotIndex);
	}
	teardownSecondaryAudio("s5-shutdown", /*touchHw=*/false);
	super::systemWillShutdown(specifier);
}

void GarnetDisplayNub::connectNotifyCallback(void *, void *) {
	const uint32_t mask = __atomic_exchange_n(&gConnectNotifyPendingMask, 0u, __ATOMIC_ACQ_REL);
	if (mask == 0u || !gNubLock) return;
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		if ((mask & (1u << i)) == 0u) continue;
		GarnetDispIrqProc proc = nullptr;
		OSObject *target = nullptr;
		void *ref = nullptr;
		IOLockLock(gNubLock);
		GarnetDisplayNub *nub = gNubs[i];
		if (nub && __atomic_load_n(&nub->fStopping, __ATOMIC_ACQUIRE) == 0u &&
		    nub->fIrqEnabled && nub->fIrqProc && nub->fIrqTarget) {
			proc = nub->fIrqProc;
			target = nub->fIrqTarget;
			target->retain();
			ref = nub->fIrqRef;
			nub->fIrqPending = false;
		}
		IOLockUnlock(gNubLock);
		if (proc && target) {
			proc(target, ref);
			target->release();
		}
	}
}

void GarnetDisplayNub::dispatchConnectChange() {
	if (!gNubLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;
	bool shouldSchedule = false;
	uint32_t slotIndex = 0u;
	IOLockLock(gNubLock);
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
		if (fIrqEnabled && fIrqProc && fIrqTarget) {
			fIrqPending = false;
			shouldSchedule = true;
			slotIndex = fSlotIndex;
		} else {
			fIrqPending = true;
		}
	}
	IOLockUnlock(gNubLock);
	if (shouldSchedule) {
		schedule_connect_notify_async(slotIndex, &GarnetDisplayNub::connectNotifyCallback);
	}
}

IOReturn GarnetDisplayNub::handleGammaRequest(const GarnetDispGammaReq *req) {
	if (!req || !req->data) return kIOReturnBadArgument;
	if (!gNubLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return kIOReturnSuccess;
	}

	GarnetDriver *owner = nullptr;
	uint32_t pipe = 0xFFFFFFFFu;
	uint32_t dispIdx = 0u;
	bool online = false;
	bool hdrLocked = false;
	IOLockLock(gNubLock);
	if (nub_owned_locked(this, nullptr) && fSnapValid && fOwner) {
		online = true;
		pipe = fSnap.otg;
		dispIdx = fSlotIndex;
		hdrLocked = fHdrActive;
		owner = fOwner;
		owner->retain();
	}
	IOLockUnlock(gNubLock);
	if (!online || !owner || pipe >= DCN41_NUM_PIPES) {
		if (owner) owner->release();
		return kIOReturnSuccess;
	}

	uint32_t gammaPipes[2] { pipe, 0xFFFFFFFFu };
	uint32_t gammaPipeCount = 1u;
	rdna4dcn::SecondarySlotLinkInfo linkInfo {};
	if (dispIdx >= 1u && rdna4dcn::querySecondarySlotLinkInfo(dispIdx, &linkInfo) &&
	    linkInfo.odmCombined && linkInfo.partnerPipe < DCN41_NUM_PIPES &&
	    linkInfo.partnerPipe != pipe) {
		gammaPipes[gammaPipeCount++] = linkInfo.partnerPipe;
	}

	dcn41_gamma_status_t st = DCN41_GAMMA_ERR_HW_UNAVAILABLE;
	if (req->kind == GARNET_DISP_GAMMA_TABLE) {
		if (dcn41_gamma_validate_table(req->channelCount, req->dataCount, req->dataWidth, req->data) != DCN41_GAMMA_OK) {
			owner->release();
			return kIOReturnBadArgument;
		}
		if (hdrLocked) {
			(void)garnet::dcn::sharedDisplayGammaController().stageDeferredSdrGammaForPipes(
			    gammaPipes, gammaPipeCount, req->channelCount, req->dataCount,
			    req->dataWidth, req->data);
			owner->release();
			return kIOReturnSuccess;
		}
		if (rdna4dcn::bind(owner) == 0u) {
			rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
			if (txn.ok) {
				st = garnet::dcn::sharedDisplayGammaController().applyGammaTableForPipes(
				    gammaPipes, gammaPipeCount, req->channelCount, req->dataCount,
				    req->dataWidth, req->data, true);
			}
		}
	} else if (req->kind == GARNET_DISP_GAMMA_CLUT) {
		const uint32_t numEntries = req->dataCount;
		const uint32_t index = req->clutIndex;
		const bool byValue = (req->clutOptions & kSetCLUTByValue) != 0u;
		const bool withLuma = (req->clutOptions & kSetCLUTWithLuminance) != 0u;
		if (numEntries == 0u || numEntries > DCN41_GAMMA_CLUT_ENTRIES ||
		    (!byValue && (index >= DCN41_GAMMA_CLUT_ENTRIES || numEntries > (DCN41_GAMMA_CLUT_ENTRIES - index)))) {
			owner->release();
			return kIOReturnBadArgument;
		}
		const auto *colors = static_cast<const IOColorEntry *>(req->data);
		const dcn41_clut_entry_t *clutPtr = nullptr;
		dcn41_clut_entry_t *staging = nullptr;
		constexpr size_t kStagingBytes = sizeof(dcn41_clut_entry_t) * DCN41_GAMMA_CLUT_ENTRIES;
		if (!byValue && !withLuma && index == 0u && numEntries == DCN41_GAMMA_CLUT_ENTRIES) {
			clutPtr = reinterpret_cast<const dcn41_clut_entry_t *>(colors);
		} else {
			staging = static_cast<dcn41_clut_entry_t *>(IOMalloc(kStagingBytes));
			if (!staging) {
				owner->release();
				return kIOReturnNoMemory;
			}
			for (uint32_t i = 0u; i < DCN41_GAMMA_CLUT_ENTRIES; ++i) {
				const uint16_t ramp = static_cast<uint16_t>((i * 65535u) / (DCN41_GAMMA_CLUT_ENTRIES - 1u));
				staging[i].index = static_cast<uint16_t>(i);
				staging[i].red = ramp;
				staging[i].green = ramp;
				staging[i].blue = ramp;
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
				staging[dstIdx].red = r;
				staging[dstIdx].green = g;
				staging[dstIdx].blue = b;
			}
			clutPtr = staging;
		}
		if (hdrLocked) {
			(void)garnet::dcn::sharedDisplayGammaController().stageDeferredSdrClutForPipes(
			    gammaPipes, gammaPipeCount, clutPtr, DCN41_GAMMA_CLUT_ENTRIES);
			if (staging) IOFree(staging, kStagingBytes);
			owner->release();
			return kIOReturnSuccess;
		}
		if (rdna4dcn::bind(owner) == 0u) {
			rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
			if (txn.ok) {
				st = garnet::dcn::sharedDisplayGammaController().applyClutForPipes(
				    gammaPipes, gammaPipeCount, clutPtr, DCN41_GAMMA_CLUT_ENTRIES);
			}
		}
		if (staging) IOFree(staging, kStagingBytes);
	} else {
		owner->release();
		return kIOReturnBadArgument;
	}

	owner->release();
	return gamma_status_to_ioreturn(st);
}

IOReturn GarnetDisplayNub::handleIrqRequest(const GarnetDispIrqReg *reg) {
	if (!reg || !gNubLock) return kIOReturnBadArgument;
	OSObject *oldTarget = nullptr;
	bool scheduleNow = false;
	uint32_t slotIndex = 0u;

	IOLockLock(gNubLock);
	if (reg->action == 0u) {
		fIrqEnabled = false;
		fIrqPending = false;
		fIrqProc = nullptr;
		oldTarget = fIrqTarget;
		fIrqTarget = nullptr;
		fIrqRef = nullptr;
	} else if (reg->action == 1u) {
		oldTarget = fIrqTarget;
		fIrqProc = reg->proc;
		fIrqTarget = static_cast<OSObject *>(reg->target);
		if (fIrqTarget) fIrqTarget->retain();
		fIrqRef = reg->ref;
		fIrqEnabled = (reg->enabled != 0u);
		if (fIrqEnabled && fIrqPending && fIrqProc && fIrqTarget &&
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
			fIrqPending = false;
			scheduleNow = true;
			slotIndex = fSlotIndex;
		}
	} else if (reg->action == 2u) {
		fIrqEnabled = (reg->enabled != 0u);
		if (fIrqEnabled && fIrqPending && fIrqProc && fIrqTarget &&
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
			fIrqPending = false;
			scheduleNow = true;
			slotIndex = fSlotIndex;
		}
	}
	IOLockUnlock(gNubLock);

	if (oldTarget) oldTarget->release();
	if (scheduleNow) {
		schedule_connect_notify_async(slotIndex, &GarnetDisplayNub::connectNotifyCallback);
	}
	return kIOReturnSuccess;
}

void GarnetDisplayNub::updateVblArmedLocked() {
	const bool armed = rdna4vbl::vbl_armed_for_flip(
	    fVblUsed, fVblProc != nullptr, fVblEnabled,
	    fHwVblArmed, fVblTimer != nullptr,
	    __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u,
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
	__atomic_store_n(&fVblArmedAtomic, armed ? 1u : 0u, __ATOMIC_RELEASE);
	if (fSlotIndex >= 1u && fSlotIndex <= GARNET_DISP_INDEX_MAX) {
		const uint32_t bit = 1u << (fSlotIndex - 1u);
		if (armed) {
			__atomic_or_fetch(&gNubVblArmedMask, bit, __ATOMIC_ACQ_REL);
		} else {
			__atomic_and_fetch(&gNubVblArmedMask, ~bit, __ATOMIC_ACQ_REL);
		}
	}
}

void GarnetDisplayNub::vblDispatchDrain() {
	for (uint32_t i = 0u; i < 500u; ++i) {
		if (__atomic_load_n(&fVblInFlight, __ATOMIC_ACQUIRE) == 0u) break;
		IOSleep(1);
	}
}

void GarnetDisplayNub::ensureVblTimer() {
	if (!fVblLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return;
	IOLockLock(fVblLock);
	const bool already = (fVblWorkLoop != nullptr) && (fVblTimer != nullptr);
	IOLockUnlock(fVblLock);
	if (already) return;

	IOWorkLoop *wl = IOWorkLoop::workLoop();
	if (!wl) return;
	IOTimerEventSource *vbl = IOTimerEventSource::timerEventSource(
	    this, &GarnetDisplayNub::vblTimerTrampoline);
	if (!vbl || wl->addEventSource(vbl) != kIOReturnSuccess) {
		if (vbl) vbl->release();
		wl->release();
		return;
	}
	vbl->enable();

	bool install = false;
	IOLockLock(fVblLock);
	if (!fVblWorkLoop && !fVblTimer && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
		fVblWorkLoop = wl;
		fVblTimer = vbl;
		updateVblArmedLocked();
		install = true;
	}
	IOLockUnlock(fVblLock);

	if (!install) {
		vbl->cancelTimeout();
		vbl->disable();
		wl->removeEventSource(vbl);
		vbl->release();
		wl->release();
	}
}

void GarnetDisplayNub::syncHardwareVbl(bool want) {
	if (!fVblLock) return;
	const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
	const bool online = (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u);
	const bool stopping = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);

	if (!want || stopping || !online || otg >= DCN41_NUM_PIPES) {
		IOLockLock(fVblLock);
		fHwVblArmed = false;
		fLastHwVblNs = 0ull;
		rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		updateVblArmedLocked();
		IOLockUnlock(fVblLock);
		if (otg < DCN41_NUM_PIPES) {
			(void)rdna4dcn::secondaryVblIrqSet(nullptr, otg, false);
		}
		return;
	}

	uint32_t arg = 1u;
	if (!rdna4vbl::boot_arg_enabled(PE_parse_boot_argn("garnet-vbl-irq", &arg, sizeof(arg)), arg)) {
		return;
	}

	GarnetDriver *drv = fOwner;
	if (drv) drv->retain();
	const bool armed = drv && rdna4dcn::secondaryVblIrqSet(drv, otg, true);
	if (drv) drv->release();

	bool disarmRace = false;
	IOLockLock(fVblLock);
	const bool allowNow = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
	                      (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u) &&
	                      (__atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE) == otg) &&
	                      fVblUsed;
	fHwVblArmed = armed && allowNow;
	if (fHwVblArmed) {
		rdna4vbl::reset_storm(fVblStorm);
	}
	rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
	updateVblArmedLocked();
	disarmRace = armed && !fHwVblArmed;
	IOLockUnlock(fVblLock);

	if (disarmRace) {
		(void)rdna4dcn::secondaryVblIrqSet(nullptr, otg, false);
	}
}

void GarnetDisplayNub::updateVblOnlineState(bool online, uint32_t otg, uint32_t periodUs,
                                            bool allowOfflineDrain) {
	if (!fVblLock) return;
	const uint32_t prevOtg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
	if (!online) {
		const uint32_t drainPeriodUs = periodUs ? periodUs : rdna4vbl::kOfflineVblDrainPeriodUs;
		__atomic_store_n(&fVblOnline, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&fVblOtg, 0xFFFFFFFFu, __ATOMIC_RELEASE);
		__atomic_store_n(&fVblPeriodUs, drainPeriodUs, __ATOMIC_RELEASE);
		IOTimerEventSource *vblTimer = nullptr;
		bool enterDrain = false;
		IOLockLock(fVblLock);
		const bool stoppingNow = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
		fHwVblArmed = false;
		fLastHwVblNs = 0ull;
		rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		enterDrain = rdna4vbl::offline_drain_begin(
		    fVblOfflineDrain, allowOfflineDrain && !garnet_primary_fb_transitions_blocked(),
		    stoppingNow, fVblUsed, fVblEnabled, fVblProc != nullptr && fVblTarget != nullptr);
		if (!enterDrain) {
			fLastVblDispatchNs = 0ull;
		}
		if (fVblTimer) {
			vblTimer = fVblTimer;
			vblTimer->retain();
		}
		updateVblArmedLocked();
		IOLockUnlock(fVblLock);
		if (prevOtg < DCN41_NUM_PIPES) {
			(void)rdna4dcn::secondaryVblIrqSet(nullptr, prevOtg, false);
		}
		if (vblTimer) {
			vblTimer->cancelTimeout();
			vblTimer->release();
			vblTimer = nullptr;
		}
		vblDispatchDrain();
		if (enterDrain) {
			ensureVblTimer();
			IOLockLock(fVblLock);
			if (fVblOfflineDrain.active && fVblTimer && fVblUsed && fVblEnabled &&
			    fVblProc && fVblTarget &&
			    __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) == 0u &&
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
			    !garnet_primary_fb_transitions_blocked()) {
				vblTimer = fVblTimer;
				vblTimer->retain();
			} else if (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) == 0u) {
				rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
			}
			IOLockUnlock(fVblLock);
			if (vblTimer) {
				(void)vblTimer->setTimeoutUS(rdna4vbl::kOfflineVblDrainPeriodUs);
				vblTimer->release();
			}
		}
		return;
	}

	if (prevOtg < DCN41_NUM_PIPES && prevOtg != otg) {
		(void)rdna4dcn::secondaryVblIrqSet(nullptr, prevOtg, false);
	}
	__atomic_store_n(&fVblPeriodUs, periodUs ? periodUs : 16667u, __ATOMIC_RELEASE);
	__atomic_store_n(&fVblOtg, otg, __ATOMIC_RELEASE);
	__atomic_store_n(&fVblOnline, 1u, __ATOMIC_RELEASE);

	bool wantArmHw = false;
	bool wantTimer = false;
	IOTimerEventSource *vblTimer = nullptr;
	IOLockLock(fVblLock);
	rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
	if (prevOtg != otg) {
		fHwVblArmed = false;
		fLastHwVblNs = 0ull;
	}
	fLastVblDispatchNs = 0ull;
	wantArmHw = fVblUsed && (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u);
	wantTimer = wantArmHw && fVblEnabled;
	updateVblArmedLocked();
	IOLockUnlock(fVblLock);

	if (wantArmHw) {
		ensureVblTimer();
		syncHardwareVbl(true);
		uint32_t initUs = 16667u;
		IOLockLock(fVblLock);
		rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		if (wantTimer && fVblTimer && fVblUsed && fVblEnabled &&
		    __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u &&
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
			vblTimer = fVblTimer;
			vblTimer->retain();
			initUs = rdna4vbl::initial_timer_us(
			    __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE), fHwVblArmed);
		}
		updateVblArmedLocked();
		IOLockUnlock(fVblLock);
		if (vblTimer) {
			(void)vblTimer->setTimeoutUS(initUs);
			vblTimer->release();
		}
	}
}

void GarnetDisplayNub::teardownVbl(bool destroyWorkLoop) {
	if (!fVblLock) return;
	const uint32_t prevOtg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
	__atomic_store_n(&fVblOnline, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&fVblOtg, 0xFFFFFFFFu, __ATOMIC_RELEASE);

	IOTimerEventSource *vbl = nullptr;
	IOWorkLoop *wl = nullptr;
	OSObject *dropTarget = nullptr;
	IOLockLock(fVblLock);
	rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
	fVblUsed = false;
	fVblEnabled = false;
	fVblProc = nullptr;
	dropTarget = fVblTarget;
	fVblTarget = nullptr;
	fVblRef = nullptr;
	fHwVblArmed = false;
	fLastHwVblNs = 0ull;
	fLastVblDispatchNs = 0ull;
	rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
	if (destroyWorkLoop) {
		vbl = fVblTimer;
		fVblTimer = nullptr;
		wl = fVblWorkLoop;
		fVblWorkLoop = nullptr;
	} else if (fVblTimer) {
		vbl = fVblTimer;
		vbl->retain();
	}
	updateVblArmedLocked();
	IOLockUnlock(fVblLock);

	if (prevOtg < DCN41_NUM_PIPES) {
		(void)rdna4dcn::secondaryVblIrqSet(nullptr, prevOtg, false);
	}
	if (destroyWorkLoop) {
		if (vbl) {
			vbl->cancelTimeout();
			vbl->disable();
			if (wl) wl->removeEventSource(vbl);
			vbl->release();
		}
		if (wl) wl->release();
	} else if (vbl) {
		vbl->cancelTimeout();
		vbl->release();
	}
	vblDispatchDrain();
	if (dropTarget) dropTarget->release();
}

void GarnetDisplayNub::vblTimerTrampoline(OSObject *target, IOTimerEventSource *) {
	auto *nub = OSDynamicCast(GarnetDisplayNub, target);
	if (nub) nub->onVblTimer();
}

void GarnetDisplayNub::onHardwareVbl(uint32_t otg) {
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
	    __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) == 0u || !fVblLock) {
		return;
	}
	if (otg != __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE)) return;

	const uint64_t nowNs = nub_now_ns();
	const uint32_t periodUs = __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE);
	GarnetDispIrqProc proc = nullptr;
	OSObject *target = nullptr;
	void *ref = nullptr;
	bool stormTripped = false;
	uint64_t prevVblNs = 0ull;

	IOLockLock(fVblLock);
	if (rdna4vbl::record_irq(fVblStorm, nowNs)) {
		fHwVblArmed = false;
		stormTripped = true;
		updateVblArmedLocked();
	} else if (fHwVblArmed &&
	           __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
	           __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u) {
		fLastHwVblNs = nowNs;
		rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		if (fVblUsed && fVblEnabled && fVblProc && fVblTarget &&
		    rdna4vbl::should_dispatch_vbl_edge(nowNs, fLastVblDispatchNs, periodUs)) {
			prevVblNs = fLastVblDispatchNs;
			fLastVblDispatchNs = nowNs;
			proc = fVblProc;
			target = fVblTarget;
			ref = fVblRef;
			target->retain();
			__atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
		}
	}
	IOLockUnlock(fVblLock);

	if (stormTripped) {
		(void)rdna4dcn::secondaryVblIrqSet(nullptr, otg, false);
		NUBLOG("VBL IRQ storm guard tripped on index=%u otg=%u (falling back to timer)", fSlotIndex, otg);
		return;
	}

	// Wake DisplayPipe flip/retire waiters BEFORE invoking IOFramebuffer VBL callback.
	rdna4disp_notify_vbl(otg);
	if (proc) {
		if (amdgpu::trace_ring_enabled()) {
			const uint64_t periodNs = static_cast<uint64_t>(periodUs) * 1000ull;
			const uint64_t deltaNs = (prevVblNs != 0ull && nowNs > prevVblNs) ? (nowNs - prevVblNs) : periodNs;
			const uint32_t vflags = (prevVblNs != 0ull && periodNs > 0ull && deltaNs > periodNs + (periodNs >> 2u))
			                            ? amdgpu::trace_ring::kTraceFlagVblLate
			                            : 0u;
			amdgpu::trace_ring_emit(RDNA4N_TRACE_EV_OTG_VBLANK, otg, fSlotIndex, 0u, 0ull, periodNs, deltaNs, vflags);
		}
		proc(target, ref);
		if (target) target->release();
		__atomic_fetch_sub(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
	}
}

void GarnetDisplayNub::onVblTimer() {
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !fVblLock) {
		return;
	}
	const uint64_t nowAbs = mach_absolute_time();
	uint64_t nowNs = 0ull;
	absolutetime_to_nanoseconds(nowAbs, &nowNs);
	const uint32_t periodUs = __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE);

	GarnetDispIrqProc proc = nullptr;
	OSObject *target = nullptr;
	void *ref = nullptr;
	uint32_t nextUs = periodUs;
	uint64_t nextAbs = 0ull;
	bool useAbsDeadline = false;
	bool needAckRecover = false;
	bool notifyPipeVbl = false;
	uint32_t notifyOtg = 0xFFFFFFFFu;
	uint64_t prevVblNs = 0ull;
	IOTimerEventSource *vblTimer = nullptr;

	IOLockLock(fVblLock);
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
		rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
		rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		IOLockUnlock(fVblLock);
		return;
	}
	if (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) == 0u) {
		// Bounded software VBL drain while offline so IOAccelDisplayPipe::finishTransactionQueue()
		// completes cleanly during HPD unplug suspend(); never touch DCN HW or rdna4disp_notify_vbl.
		rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		const rdna4vbl::OfflineVblTickAction drainAct = rdna4vbl::offline_drain_on_timer(
		    fVblOfflineDrain, garnet_primary_fb_transitions_blocked(),
		    fVblUsed, fVblEnabled, fVblProc != nullptr && fVblTarget != nullptr);
		if (drainAct.dispatchCallback &&
		    rdna4vbl::should_dispatch_vbl_edge(nowNs, fLastVblDispatchNs, drainAct.nextPeriodUs)) {
			fLastVblDispatchNs = nowNs;
			proc = fVblProc;
			target = fVblTarget;
			ref = fVblRef;
			target->retain();
			__atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
		}
		nextUs = drainAct.nextPeriodUs;
		if (drainAct.rearmTimer && fVblTimer) {
			vblTimer = fVblTimer;
			vblTimer->retain();
		}
		IOLockUnlock(fVblLock);
	} else {
		rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
		const bool hwActive = fHwVblArmed;
		const bool suppressed = rdna4vbl::should_suppress_timer(hwActive, nowNs, fLastHwVblNs, periodUs);
		nextUs = rdna4vbl::rearm_timer_us(periodUs, hwActive, suppressed);
		if (hwActive && suppressed) {
			rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		} else {
			needAckRecover = hwActive;
			if (fVblUsed && fVblEnabled && fVblProc && fVblTarget &&
			    rdna4vbl::should_dispatch_vbl_edge(nowNs, fLastVblDispatchNs, periodUs)) {
				prevVblNs = fLastVblDispatchNs;
				fLastVblDispatchNs = nowNs;
				proc = fVblProc;
				target = fVblTarget;
				ref = fVblRef;
				target->retain();
				__atomic_fetch_add(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
				notifyPipeVbl = true;
				notifyOtg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
			}
		}
		const bool rearm = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
		                   (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u) &&
		                   fVblUsed && fVblEnabled;
		if (rearm && fVblTimer) {
			vblTimer = fVblTimer;
			vblTimer->retain();
			if (!(hwActive && suppressed)) {
				nextAbs = rdna4swvbl::advance(
				    sw_vbl_state_for_slot(fSlotIndex), nowAbs, nub_vbl_us_to_abs(nextUs));
				useAbsDeadline = (nextAbs != 0ull);
			}
		} else {
			rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		}
		IOLockUnlock(fVblLock);
	}

	if (needAckRecover) {
		const uint32_t otg = __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE);
		if (otg < DCN41_NUM_PIPES) {
			rdna4dcn::primaryVblRecoverAckIfNeeded(otg);
		}
	}

	if (proc) {
		if (notifyPipeVbl && amdgpu::trace_ring_enabled()) {
			const uint64_t periodNs = static_cast<uint64_t>(periodUs) * 1000ull;
			const uint64_t deltaNs = (prevVblNs != 0ull && nowNs > prevVblNs) ? (nowNs - prevVblNs) : periodNs;
			uint32_t vflags = amdgpu::trace_ring::kTraceFlagVblSwFallback;
			if (prevVblNs != 0ull && periodNs > 0ull && deltaNs > periodNs + (periodNs >> 2u)) {
				vflags |= amdgpu::trace_ring::kTraceFlagVblLate;
			}
			amdgpu::trace_ring_emit(RDNA4N_TRACE_EV_OTG_VBLANK, notifyOtg, fSlotIndex, 0u, 0ull, periodNs, deltaNs, vflags);
		}
		proc(target, ref);
		if (target) target->release();
		__atomic_fetch_sub(&fVblInFlight, 1u, __ATOMIC_ACQ_REL);
		if (notifyPipeVbl && notifyOtg < DCN41_NUM_PIPES) {
			rdna4disp_notify_vbl(notifyOtg);
		}
	}
	if (vblTimer) {
		if (useAbsDeadline) {
			(void)vblTimer->wakeAtTime(nextAbs);
		} else {
			(void)vblTimer->setTimeoutUS(nextUs);
		}
		vblTimer->release();
	}
}

IOReturn GarnetDisplayNub::handleVblIrqRequest(const GarnetDispIrqReg *reg) {
	if (!reg || !fVblLock) return kIOReturnBadArgument;

	if (reg->action == 0u) {
		OSObject *oldTarget = nullptr;
		IOTimerEventSource *vblTimer = nullptr;
		IOLockLock(fVblLock);
		rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
		oldTarget = fVblTarget;
		fVblUsed = false;
		fVblEnabled = false;
		fVblProc = nullptr;
		fVblTarget = nullptr;
		fVblRef = nullptr;
		fHwVblArmed = false;
		fLastHwVblNs = 0ull;
		fLastVblDispatchNs = 0ull;
		rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
		if (fVblTimer) {
			vblTimer = fVblTimer;
			vblTimer->retain();
		}
		updateVblArmedLocked();
		IOLockUnlock(fVblLock);

		syncHardwareVbl(false);
		if (vblTimer) {
			vblTimer->cancelTimeout();
			vblTimer->release();
		}
		vblDispatchDrain();
		if (oldTarget) oldTarget->release();
		return kIOReturnSuccess;
	}

	if (reg->action == 1u) {
		if (!reg->proc || !reg->target) return kIOReturnBadArgument;
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return kIOReturnNotReady;
		ensureVblTimer();

		OSObject *newTarget = static_cast<OSObject *>(reg->target);
		newTarget->retain();
		OSObject *oldTarget = nullptr;
		bool armNow = false;

		IOLockLock(fVblLock);
		rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
		oldTarget = fVblTarget;
		fVblUsed = true;
		fVblEnabled = (reg->enabled != 0u);
		fVblProc = reg->proc;
		fVblTarget = newTarget;
		fVblRef = reg->ref;
		fLastVblDispatchNs = 0ull;
		armNow = fVblEnabled &&
		         (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u) &&
		         (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u);
		updateVblArmedLocked();
		IOLockUnlock(fVblLock);

		if (oldTarget) {
			vblDispatchDrain();
			oldTarget->release();
		}
		if (armNow) {
			syncHardwareVbl(true);
			IOTimerEventSource *vblTimer = nullptr;
			uint32_t initUs = 16667u;
			IOLockLock(fVblLock);
			rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
			if (fVblTimer && fVblUsed && fVblEnabled &&
			    __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u &&
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
				vblTimer = fVblTimer;
				vblTimer->retain();
				initUs = rdna4vbl::initial_timer_us(
				    __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE), fHwVblArmed);
			}
			updateVblArmedLocked();
			IOLockUnlock(fVblLock);
			if (vblTimer) {
				(void)vblTimer->setTimeoutUS(initUs);
				vblTimer->release();
			}
		}
		return kIOReturnSuccess;
	}

	if (reg->action == 2u) {
		bool armVbl = false;
		bool armOfflineDrain = false;
		bool needArmHw = false;
		bool disarmHw = false;
		IOTimerEventSource *vblTimer = nullptr;
		IOLockLock(fVblLock);
		if (!fVblUsed) {
			IOLockUnlock(fVblLock);
			return kIOReturnSuccess;
		}
		const bool onlineNow = (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u);
		const bool stoppingNow = (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u);
		fVblEnabled = (reg->enabled != 0u);
		armVbl = fVblEnabled && onlineNow && !stoppingNow;
		needArmHw = armVbl && !fHwVblArmed;
		disarmHw = !armVbl && rdna4vbl::should_disarm_hw_vbl_on_state_toggle(onlineNow, stoppingNow);
		if (armVbl) {
			rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
		} else if (!onlineNow && fVblEnabled && !stoppingNow &&
		           !garnet_primary_fb_transitions_blocked()) {
			armOfflineDrain = rdna4vbl::offline_drain_begin(
			    fVblOfflineDrain, /*allowDrain=*/true, stoppingNow,
			    fVblUsed, fVblEnabled, fVblProc != nullptr && fVblTarget != nullptr);
		} else {
			rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
		}
		if (!armVbl && !armOfflineDrain && fVblTimer) {
			vblTimer = fVblTimer;
			vblTimer->retain();
		}
		updateVblArmedLocked();
		IOLockUnlock(fVblLock);

		if (armVbl) {
			if (needArmHw) {
				syncHardwareVbl(true);
			}
			uint32_t initUs = 16667u;
			IOLockLock(fVblLock);
			rdna4swvbl::reset(sw_vbl_state_for_slot(fSlotIndex));
			if (fVblTimer && fVblUsed && fVblEnabled &&
			    __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u &&
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
				vblTimer = fVblTimer;
				vblTimer->retain();
				initUs = rdna4vbl::initial_timer_us(
				    __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE), fHwVblArmed);
			}
			updateVblArmedLocked();
			IOLockUnlock(fVblLock);
			if (vblTimer) {
				(void)vblTimer->setTimeoutUS(initUs);
				vblTimer->release();
			}
		} else if (armOfflineDrain) {
			if (disarmHw) {
				syncHardwareVbl(false);
			}
			ensureVblTimer();
			IOLockLock(fVblLock);
			if (fVblOfflineDrain.active && fVblTimer && fVblUsed && fVblEnabled &&
			    fVblProc && fVblTarget &&
			    __atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) == 0u &&
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
			    !garnet_primary_fb_transitions_blocked()) {
				vblTimer = fVblTimer;
				vblTimer->retain();
			} else if (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) == 0u) {
				rdna4vbl::offline_drain_cancel(fVblOfflineDrain);
			}
			IOLockUnlock(fVblLock);
			if (vblTimer) {
				(void)vblTimer->setTimeoutUS(rdna4vbl::kOfflineVblDrainPeriodUs);
				vblTimer->release();
			}
		} else {
			if (disarmHw) {
				syncHardwareVbl(false);
			}
			if (vblTimer) {
				vblTimer->cancelTimeout();
				vblTimer->release();
			}
		}
		return kIOReturnSuccess;
	}

	return kIOReturnBadArgument;
}

void GarnetDisplayNub::notifyHardwareVbl(uint32_t otg) {
	if (otg >= DCN41_NUM_PIPES || !gVblLookupLock) return;
	GarnetDisplayNub *matched = nullptr;
	IOLockLock(gVblLookupLock);
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		GarnetDisplayNub *nub = gVblNubs[i];
		if (!nub) continue;
		if (__atomic_load_n(&nub->fVblOnline, __ATOMIC_ACQUIRE) != 0u &&
		    __atomic_load_n(&nub->fVblOtg, __ATOMIC_ACQUIRE) == otg) {
			matched = nub;
			matched->retain();
			break;
		}
	}
	IOLockUnlock(gVblLookupLock);
	if (matched) {
		matched->onHardwareVbl(otg);
		matched->release();
	}
}

bool GarnetDisplayNub::vblArmedForIndex(uint32_t index) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX) return false;
	return (__atomic_load_n(&gNubVblArmedMask, __ATOMIC_ACQUIRE) & (1u << (index - 1u))) != 0u;
}

uint64_t GarnetDisplayNub::computeMaxPixelClockHzLocked(bool allowDualDsc,
                                                        uint64_t *outBwBps,
                                                        bool *outDscCap) const {
	if (outBwBps) *outBwBps = 0ULL;
	if (outDscCap) *outDscCap = false;
	if (fIsDp) {
		const bool allowUhbr = uhbr_boot_arg_enabled();
		const bool allowDpDsc = dp_dsc_boot_arg_enabled();
		const bool allowOdm = allowDualDsc && rdna4dcn::odmCombineAllowed(/*modeRequired=*/true);
		const uint8_t effRate = rdna4modeset::effectiveMax8b10bRate(fDpcdCaps);
		const uint8_t effLanes = rdna4modeset::effectiveMaxLanes(fDpcdCaps);
		const uint8_t uhbrMask = (fDpcdCaps.valid && allowUhbr)
		                             ? rdna4aux::validatedUhbrRatesMask(fDpcdCaps)
		                             : 0u;
		if (fDpcdCaps.valid && effLanes > 0u && (effRate >= 0x06u || uhbrMask != 0u)) {
			uint64_t kbps = (effRate >= 0x06u) ? rdna4aux::payloadKbps8b10b(effRate, effLanes) : 0ULL;
			if (uhbrMask != 0u) {
				const uint8_t bestUhbr =
				    (uhbrMask & rdna4aux::kUhbrRateBit20) ? rdna4aux::kDpLinkRateUhbr20
				  : ((uhbrMask & rdna4aux::kUhbrRateBit13_5) ? rdna4aux::kDpLinkRateUhbr13_5
				                                             : rdna4aux::kDpLinkRateUhbr10);
				const uint64_t uhbrKbps = rdna4aux::payloadKbps128b132b(bestUhbr, effLanes);
				if (uhbrKbps > kbps) kbps = uhbrKbps;
			}
			if (outBwBps) *outBwBps = kbps * 1000ULL;
			const bool dpDscUsable =
			    allowDpDsc && fDpcdCaps.dscSupported && rdna4aux::pconAllowsDsc(fDpcdCaps) &&
			    rdna4modeset::validateDscSinkStatic(fDpcdCaps, 8u, 8u * 16u, nullptr, allowOdm);
			if (outDscCap) *outDscCap = dpDscUsable;
			uint64_t maxPclk = rdna4modeset::maxSupportedPixelClockHz(
			    fDpcdCaps, fMaxDispClkKhz, fMaxDppClkKhz,
			    /*allowRetrain=*/true, dpDscUsable, allowOdm, allowUhbr);
			if (maxPclk >= fSnap.pixHz) return maxPclk;
		}
		return fSnap.pixHz ? fSnap.pixHz : 600000000ULL;
	}

	uint64_t maxPclk = 600000000ULL;
	uint64_t bwBps = 0ULL;
	bool dscCap = false;
	const bool allowHdmiFrl = rdna4dcn::hdmiFrlAllowedFor(fDig);
	const bool allowHdmiY420 = rdna4dcn::hdmiY420LatchedOn();
	rdna4fbprimary::hdmiFrlTimingLimits(
	    fHdmiCaps, fMaxDispClkKhz, fMaxDppClkKhz, allowHdmiFrl,
	    /*allowDsc=*/allowHdmiFrl, /*allowDualDsc=*/allowHdmiFrl && allowDualDsc,
	    &maxPclk, &bwBps, &dscCap, allowHdmiY420);
	if (outBwBps) *outBwBps = bwBps;
	if (outDscCap) *outDscCap = dscCap;
	return (maxPclk >= fSnap.pixHz) ? maxPclk : fSnap.pixHz;
}

const uint8_t *GarnetDisplayNub::edidBytesLocked(size_t *lenOut) const {
	if (fFullEdidLen >= rdna4edidmodes::BlockSize && fFullEdidLen <= sizeof(fFullEdid)) {
		if (lenOut) *lenOut = fFullEdidLen;
		return fFullEdid;
	}
	if (fSnap.edidLen >= rdna4edidmodes::BlockSize && fSnap.edidLen <= sizeof(fSnap.edid)) {
		if (lenOut) *lenOut = fSnap.edidLen;
		return fSnap.edid;
	}
	if (lenOut) *lenOut = 0u;
	return nullptr;
}

void GarnetDisplayNub::syncDesktopMetalGateLocked() {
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

	const bool runtimeHung = amdgpu::n1c_hung();
	const bool runtimeDispDisarm = nub_disp_permanently_disarmed(runtimeHung);
	rdna4fbprimary::AccelLatchState st { fAccelUnavailable, fAccelRuntimeDegraded };
	(void)rdna4fbprimary::sync_accel_latch(
	    &st, garnet_boot_accel_unavailable(), runtimeHung, runtimeDispDisarm);
	fAccelUnavailable = st.unavailable;
	fAccelRuntimeDegraded = st.runtimeDegraded;
}

rdna4fbprimary::DisplayAccelModeGates GarnetDisplayNub::effectiveAccelGatesLocked() const {
	rdna4fbprimary::DesktopMetalGateIn gate = fDesktopMetalGate;
	const bool runtimeHung = amdgpu::n1c_hung();
	const bool runtimeDispDisarm = nub_disp_permanently_disarmed(runtimeHung);
	gate.accelUnavailable = fAccelUnavailable || garnet_boot_accel_unavailable() ||
	                        runtimeHung || runtimeDispDisarm;
	return rdna4fbprimary::effective_display_accel_gates(
	    gate, fAllow30Bit, fScalerOn, fHdrAdvOn, fHdr10Gate);
}

bool GarnetDisplayNub::desktopMetalBackedLocked() const {
	return effectiveAccelGatesLocked().metalBacked;
}

bool GarnetDisplayNub::allow30BitLocked() const {
	return effectiveAccelGatesLocked().allow30Bit;
}

bool GarnetDisplayNub::allowScaledModesLocked() const {
	return effectiveAccelGatesLocked().allowScaledModes;
}

void GarnetDisplayNub::rebuildModesLocked(const rdna4dcn::SecondarySlotLinkInfo *linkInfo,
                                          bool allowDualDsc) {
	if (!fModes) {
		fModes = static_cast<rdna4fbprimary::ModeTable *>(IOMalloc(sizeof(rdna4fbprimary::ModeTable)));
		if (!fModes) return;
		bzero(fModes, sizeof(rdna4fbprimary::ModeTable));
	}
	syncDesktopMetalGateLocked();

	if (linkInfo && linkInfo->fullEdid && linkInfo->fullEdidLen >= rdna4edidmodes::BlockSize) {
		size_t copyLen = (linkInfo->fullEdidLen > sizeof(fFullEdid)) ? sizeof(fFullEdid) : linkInfo->fullEdidLen;
		copyLen -= (copyLen % rdna4edidmodes::BlockSize);
		memcpy(fFullEdid, linkInfo->fullEdid, copyLen);
		if (copyLen < sizeof(fFullEdid)) bzero(fFullEdid + copyLen, sizeof(fFullEdid) - copyLen);
		fFullEdidLen = copyLen;
	} else if (fSnap.edidLen >= rdna4edidmodes::BlockSize && fSnap.edidLen <= sizeof(fSnap.edid) &&
	           (fFullEdidLen == 0u || memcmp(fFullEdid, fSnap.edid, fSnap.edidLen) != 0)) {
		memcpy(fFullEdid, fSnap.edid, fSnap.edidLen);
		bzero(fFullEdid + fSnap.edidLen, sizeof(fFullEdid) - fSnap.edidLen);
		fFullEdidLen = fSnap.edidLen;
	}

	size_t edidLen = 0u;
	const uint8_t *edidPtr = edidBytesLocked(&edidLen);

	uint32_t arg = 1u;
	const bool fb30Arg = !PE_parse_boot_argn("garnet-fb30", &arg, sizeof(arg)) || arg != 0u;
	arg = 1u;
	fHdrAdvOn = !PE_parse_boot_argn("garnet-hdradv", &arg, sizeof(arg)) || arg != 0u;
	arg = 1u;
	fHdr10Gate = !PE_parse_boot_argn("garnet-hdr10", &arg, sizeof(arg)) || arg != 0u;
	arg = 1u;
	fSynthOn = rdna4fbprimary::synth_modes_enabled(
	    PE_parse_boot_argn("garnet-synth-modes", &arg, sizeof(arg)), arg);
	arg = 1u;
	fScalerOn = rdna4fbprimary::scaler_enabled(
	    PE_parse_boot_argn("garnet-scaler", &arg, sizeof(arg)), arg);
	fRotateAllowed = rotate_boot_arg_enabled();
	fVrrGateSnap = vrr_boot_arg_enabled();
	fVrrForceArmSnap = vrr_boot_arg_force_arm();
	uint32_t bpcArg = 10u;
	if (PE_parse_boot_argn("garnet-linkbpc", &bpcArg, sizeof(bpcArg))) {
		fLinkBpcCap = (bpcArg >= 12u) ? 12u : ((bpcArg >= 10u) ? 10u : 8u);
	} else {
		fLinkBpcCap = 10u;
	}
	fAllow30Bit = fb30Arg;

	if (linkInfo) {
		fDpcdCaps = linkInfo->dpcd;
		fHdmiCaps = linkInfo->hdmiCaps;
		fMaxDispClkKhz = linkInfo->maxDispClkKhz;
		fMaxDppClkKhz = linkInfo->maxDppClkKhz;
		fLinkBpc = linkInfo->linkBpc ? linkInfo->linkBpc : 8u;
		fHdrActive = linkInfo->hdrActive;
		fDig = linkInfo->dig;
		fLink = linkInfo->link;
		fHpdInst = linkInfo->hpd;
		fAuxInst = linkInfo->auxLine;
		fTrainedLinkRate = linkInfo->trainedLinkRate;
		fIsHdmiMode = linkInfo->isHdmiMode;
	} else {
		fDpcdCaps = rdna4aux::DpcdCaps {};
		fHdmiCaps = rdna4hdmiauto::HdmiSinkCaps {};
		if (!fIsDp && edidPtr && edidLen >= rdna4edidmodes::BlockSize) {
			(void)rdna4hdmiauto::parse_hdmi_cta_caps(edidPtr, edidLen, &fHdmiCaps);
		}
		fIsHdmiMode = !fIsDp && fHdmiCaps.valid && fHdmiCaps.isHdmi;
	}

	fCtaCaps = rdna4edidmodes::CtaColorCaps {};
	if (edidPtr && edidLen >= rdna4edidmodes::BlockSize) {
		rdna4edidmodes::parseCtaColorCaps(edidPtr, edidLen, &fCtaCaps);
	}
	fVrrCapsSnap = rdna4vrr::VrrCaps {};
	if (edidPtr && edidLen >= rdna4edidmodes::BlockSize) {
		const bool dpAdaptive = fIsDp && fDpcdCaps.valid && fDpcdCaps.msaTimingParIgnore;
		const bool dpAsSdp = dpAdaptive && fDpcdCaps.adaptiveSyncSdpSupported;
		(void)rdna4vrr::parseEdidVrrCaps(edidPtr, edidLen, &fVrrCapsSnap, dpAdaptive, dpAsSdp, fIsDp);
	}
	fVrrModeEnabled = false;
	fTransform = 0u;

	const auto accelGates = effectiveAccelGatesLocked();
	const uint8_t sinkBpc = (edidPtr && edidLen >= rdna4edidmodes::BlockSize)
	                            ? rdna4edidmodes::edidMaxBpc(edidPtr, edidLen)
	                            : 8u;
	const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(accelGates.allow30Bit, fLinkBpcCap);
	const uint8_t effLinkBpc = rdna4fbprimary::effective30BitLinkBpc(true, fLinkBpc, colorCap);
	const bool allowBuiltinHdr10 = rdna4fbprimary::allowBuiltinHdr10ForCaps(
	    fHdrAdvOn, fHdr10Gate, accelGates.allow30Bit, fCtaCaps, sinkBpc, effLinkBpc);
	uint64_t bwBps = 0ULL;
	bool secDscCap = false;
	const uint64_t maxPixClkHz = computeMaxPixelClockHzLocked(allowDualDsc, &bwBps, &secDscCap);
	const uint64_t maxBuiltinHdr10ClockHz =
	    (fIsDp && !secDscCap && bwBps > 0ULL) ? (bwBps / 30ULL) : 0ULL;
	const uint64_t maxAperBytes = rdna4secplane::kMaxFrameBytes;

	rdna4fbprimary::buildModeTable(
	    edidPtr,
	    edidLen,
	    fSnap.w, fSnap.h, fSnap.pitchBytes,
	    fModes,
	    maxPixClkHz,
	    /*sameSizeOnly=*/false,
	    /*synthesizeRefreshSteps=*/fSynthOn,
	    /*capToFramebuffer=*/true,
	    /*maxApertureBytes=*/maxAperBytes,
	    allowBuiltinHdr10,
	    accelGates.allowScaledModes,
	    maxBuiltinHdr10ClockHz);

	fCurrentMode = static_cast<int32_t>(fModes->activeModeId ? fModes->activeModeId : 1u);
	fCurrentDepth = 0;
	__atomic_store_n(&fCursorTransform, fTransform, __ATOMIC_RELEASE);
	publishCursorModeDimsLocked();
}

__attribute__((noinline))
IOReturn GarnetDisplayNub::handleModeRequest(GarnetDispModeReq *req) {
	if (!req || req->abi != GARNET_DISP_MODES_ABI || !gNubLock) return kIOReturnBadArgument;

	switch (req->op) {
	case GARNET_DISP_MODE_OP_COUNT: {
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) || !fSnapValid || !fModes ||
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
			req->outCount = 1u;
			req->flags = 0u;
			IOLockUnlock(gNubLock);
			return kIOReturnSuccess;
		}
		const size_t cnt = rdna4fbprimary::displayModeCount(*fModes);
		req->outCount = static_cast<uint32_t>(cnt ? cnt : 1u);
		const auto accelGates = effectiveAccelGatesLocked();
		uint32_t caps = 0u;
		if (accelGates.allow30Bit) caps |= GARNET_DISP_CAP_ALLOW_30BIT;
		if (accelGates.allowScaledModes) caps |= GARNET_DISP_CAP_SCALER;
		size_t edidLenCount = 0u;
		if (edidBytesLocked(&edidLenCount) != nullptr) caps |= GARNET_DISP_CAP_TIMING_RANGE;
		if (accelGates.allowHdr10 && rdna4fbprimary::ctaHdr10Supported(fCtaCaps)) {
			caps |= GARNET_DISP_CAP_HDR10;
		}
		req->flags = caps;
		IOLockUnlock(gNubLock);
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_LIST: {
		if (!req->buf || req->count == 0u) return kIOReturnBadArgument;
		auto *dst = static_cast<int32_t *>(req->buf);
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) || !fSnapValid || !fModes) {
			dst[0] = 1;
			req->outCount = 1u;
			IOLockUnlock(gNubLock);
			return kIOReturnSuccess;
		}
		const size_t copied = rdna4fbprimary::copyDisplayModeIds(*fModes, dst, req->count);
		req->outCount = static_cast<uint32_t>(copied ? copied : 1u);
		if (copied == 0u) dst[0] = 1;
		IOLockUnlock(gNubLock);
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_INFO: {
		if (!req->buf || req->bufLen < sizeof(GarnetDispModeInfo)) return kIOReturnBadArgument;
		auto *out = static_cast<GarnetDispModeInfo *>(req->buf);
		bzero(out, sizeof(*out));
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr)) {
			IOLockUnlock(gNubLock);
			return kIOReturnNotReady;
		}
		rdna4fbprimary::ModeInfoSummary s {};
		const bool haveModes = (fModes != nullptr);
		const bool online = fSnapValid && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u;
		const auto accelGates = effectiveAccelGatesLocked();
		const bool ok = haveModes && rdna4fbprimary::modeInfoForId(*fModes, req->modeId, &s, accelGates.allow30Bit);
		IOLockUnlock(gNubLock);
		if (!ok) {
			if (!online && req->modeId == 1) {
				out->nominalWidth  = 64u;
				out->nominalHeight = 64u;
				out->refresh1616   = 60u << 16;
				out->maxDepthIndex = 0;
				out->flags         = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
				return kIOReturnSuccess;
			}
			return kIOReturnBadArgument;
		}
		out->nominalWidth  = s.nominalWidth;
		out->nominalHeight = s.nominalHeight;
		out->refresh1616   = s.refreshFixed16_16;
		out->maxDepthIndex = static_cast<int32_t>(s.maxDepthIndex);
		out->imageWidth    = s.imageWidthMm;
		out->imageHeight   = s.imageHeightMm;
		out->flags         = kDisplayModeValidFlag | kDisplayModeSafeFlag |
		                     kDisplayModeValidForHiResFlag |
		                     (accelGates.metalBacked ? kDisplayModeAcceleratorBackedFlag : 0u);
		if ((s.flags & 0x4u) != 0u) out->flags |= kDisplayModeDefaultFlag;
		if ((s.flags & kDisplayModeNativeFlag) != 0u) out->flags |= kDisplayModeNativeFlag;
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_PIXEL: {
		if (!req->buf || req->bufLen < sizeof(GarnetDispPixelInfo) || req->depth < 0) {
			return kIOReturnBadArgument;
		}
		auto *out = static_cast<GarnetDispPixelInfo *>(req->buf);
		bzero(out, sizeof(*out));
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr)) {
			IOLockUnlock(gNubLock);
			return kIOReturnNotReady;
		}
		rdna4fbprimary::PixelSpec spec {};
		const bool haveModes = (fModes != nullptr);
		const bool online = fSnapValid && __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u;
		const bool ok = haveModes && rdna4fbprimary::pixelSpecForMode(
		    *fModes, req->modeId, req->depth, req->aperture == kIOFBSystemAperture, &spec, allow30BitLocked());
		IOLockUnlock(gNubLock);
		if (!ok) {
			if (!online && req->modeId == 1 && req->depth == 0 && req->aperture == kIOFBSystemAperture) {
				out->bytesPerRow       = 256u;
				out->bytesPerPlane     = 256u * 64u;
				out->bitsPerPixel      = 32u;
				out->pixelType         = kIORGBDirectPixels;
				out->componentCount    = 3u;
				out->bitsPerComponent  = 8u;
				out->componentMasks[0] = 0x00FF0000u;
				out->componentMasks[1] = 0x0000FF00u;
				out->componentMasks[2] = 0x000000FFu;
				out->flags             = DCN41_GAMMA_IOFB_PIXEL_FLAG;
				out->activeWidth       = 64u;
				out->activeHeight      = 64u;
				static constexpr char kFmt32[] = "--------RRRRRRRRGGGGGGGGBBBBBBBB";
				memcpy(out->pixelFormat, kFmt32, sizeof(kFmt32));
				return kIOReturnSuccess;
			}
			return kIOReturnBadArgument;
		}
		out->bytesPerRow       = spec.bytesPerRow;
		out->bytesPerPlane     = spec.bytesPerPlane;
		out->bitsPerPixel      = spec.bitsPerPixel;
		out->pixelType         = kIORGBDirectPixels;
		out->componentCount    = spec.componentCount;
		out->bitsPerComponent  = spec.bitsPerComponent;
		out->componentMasks[0] = spec.componentMasks[0];
		out->componentMasks[1] = spec.componentMasks[1];
		out->componentMasks[2] = spec.componentMasks[2];
		out->flags             = DCN41_GAMMA_IOFB_PIXEL_FLAG;
		out->activeWidth       = spec.activeWidth;
		out->activeHeight      = spec.activeHeight;
		memcpy(out->pixelFormat, spec.pixelFormat, sizeof(out->pixelFormat));
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_CURRENT: {
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) || !fSnapValid || !fModes) {
			req->modeId = 1;
			req->depth = 0;
			req->value = 1ull;
			IOLockUnlock(gNubLock);
			return kIOReturnSuccess;
		}
		req->modeId = fCurrentMode;
		req->depth = fCurrentDepth;
		req->value = fModes->activeModeId ? fModes->activeModeId : 1ull;
		IOLockUnlock(gNubLock);
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_SET: {
		if (garnet_primary_fb_transitions_blocked()) return kIOReturnNotReady;
		constexpr size_t kEdidBufBytes = rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize;
		GarnetDriver *owner = nullptr;
		rdna4edidmodes::DetailedTiming target {};
		auto *edidCopy = static_cast<uint8_t *>(IOMalloc(kEdidBufBytes));
		if (!edidCopy) return kIOReturnNoMemory;
		bzero(edidCopy, kEdidBufBytes);
		size_t edidLen = 0u;
		uint32_t dispIdx = 0u;
		uint8_t bpcCap = 10u;
		bool wantHdr = false;
		bool noOp = false;
		bool modeIdChanged = false;
		bool cursorDimsChanged = false;
		uint32_t targetRot = 0u;
		uint32_t prevRot = 0u;
		bool targetVrr = false;
		bool rotChanged = false;
		bool vrrModeChanged = false;
		bool hdrMetaValid = false;
		rdna4modeset::HdrMeta hdrMetaCopy = rdna4modeset::defaultBt2020HdrMeta();
		IOService *fbForProps = nullptr;

		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, &dispIdx) || !fSnapValid || !fModes || !fOwner ||
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
			IOLockUnlock(gNubLock);
			IOFree(edidCopy, kEdidBufBytes);
			return kIOReturnNotReady;
		}
		const bool allow30 = allow30BitLocked();
		if (req->depth != 0 && !(req->depth == 1 && allow30)) {
			IOLockUnlock(gNubLock);
			IOFree(edidCopy, kEdidBufBytes);
			return kIOReturnUnsupported;
		}
		if (!rdna4fbprimary::modeForId(*fModes, req->modeId, &target)) {
			IOLockUnlock(gNubLock);
			IOFree(edidCopy, kEdidBufBytes);
			return kIOReturnBadArgument;
		}
		rdna4edidmodes::DetailedTiming curTiming {};
		const bool sameTiming =
		    (req->modeId == fCurrentMode) ||
		    (rdna4fbprimary::modeForId(*fModes, fCurrentMode, &curTiming) &&
		     rdna4fbprimary::same_physical_timing(target, curTiming));
		rdna4fbprimary::InstalledMode targetInstalled {};
		if (rdna4fbprimary::installedModeForId(*fModes, req->modeId, &targetInstalled)) {
			targetRot = fRotateAllowed ? targetInstalled.rotateFlags() : 0u;
			targetVrr = targetInstalled.isVrr();
		}
		prevRot = fTransform;
		const bool targetIsHdr10 = rdna4fbprimary::modeIsHdr10(*fModes, req->modeId);
		const bool wantHdrReq = targetIsHdr10 || fHdrMetaValid;
		size_t curEdidLen = 0u;
		const uint8_t *curEdid = edidBytesLocked(&curEdidLen);
		const uint8_t sinkBpc = (curEdid && curEdidLen >= rdna4edidmodes::BlockSize)
		                            ? rdna4edidmodes::edidMaxBpc(curEdid, curEdidLen)
		                            : 8u;
		const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);
		const bool canUpgrade = rdna4fbprimary::canUpgradeLinkBpc(
		    true, fIsDp, fHdmiCaps.valid, fHdmiCaps.isHdmi);
		const uint8_t effLinkBpc =
		    rdna4fbprimary::effective30BitLinkBpc(canUpgrade, fLinkBpc, colorCap);
		const uint8_t hdrLinkBpc = (sinkBpc < effLinkBpc) ? sinkBpc : effLinkBpc;
		wantHdr = allow30 &&
		          rdna4fbprimary::hdr10_preconditions_met(
		              fHdrAdvOn && fHdr10Gate, fCtaCaps, hdrLinkBpc, req->depth, wantHdrReq);
		if (sameTiming && req->depth == fCurrentDepth && wantHdr == fHdrActive) {
			noOp = true;
			modeIdChanged = (req->modeId != fCurrentMode);
			const uint64_t prevDims = __atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE);
			fCurrentMode = req->modeId;
			if (targetIsHdr10) {
				fHdrRequested = true;
			} else if (!fHdrMetaValid) {
				fHdrRequested = false;
			}
			rotChanged = (targetRot != fTransform);
			vrrModeChanged = (targetVrr != fVrrModeEnabled);
			if (rotChanged) {
				fTransform = targetRot;
				__atomic_store_n(&fCursorTransform, targetRot, __ATOMIC_RELEASE);
				if (fFb) {
					fbForProps = fFb;
					fbForProps->retain();
				}
			}
			if (vrrModeChanged) {
				fVrrModeEnabled = targetVrr;
			}
			publishCursorModeDimsLocked();
			cursorDimsChanged = (__atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE) != prevDims);
		} else {
			owner = fOwner;
			owner->retain();
			bpcCap = colorCap;
			hdrMetaValid = fHdrMetaValid;
			hdrMetaCopy = fHdrMeta;
			edidLen = (curEdidLen > kEdidBufBytes) ? kEdidBufBytes : curEdidLen;
			if (curEdid && edidLen > 0u) memcpy(edidCopy, curEdid, edidLen);
		}
		IOLockUnlock(gNubLock);

		if (noOp) {
			IOFree(edidCopy, kEdidBufBytes);
			if (rotChanged) {
				publishTransformProperties(fbForProps, targetRot);
				if (targetRot != 0u) suspendCursorForRotation();
				else if (prevRot != 0u) restoreCursorAfterRotation();
			} else if (cursorDimsChanged && targetRot == 0u) {
				reprogramCursorAfterModeset();
			}
			if (fbForProps) fbForProps->release();
			if (vrrModeChanged) {
				syncSecondaryVrr();
			}
			if (modeIdChanged || rotChanged) {
				rdna4disp_on_mode_change();
			}
			return kIOReturnSuccess;
		}
		if (!owner) {
			IOFree(edidCopy, kEdidBufBytes);
			return kIOReturnNotReady;
		}

		suspendCursorForModeset();
		if (dispIdx > 0u && dispIdx < garnet::dcn::hdcp_hw::kMaxHeads) {
			garnet::dcn::sharedDisplayHdcpController().onModesetBegin(dispIdx);
		}
		teardownSecondaryVrr("modeset", /*touchHw=*/true);
		teardownSecondaryAudio("modeset", /*touchHw=*/true);
		syncHardwareVbl(false);
		vblDispatchDrain();

		uint8_t newLinkBpc = 8u;
		bool newHdrActive = false;
		GarnetDispSnap newSnap {};
		uint32_t newHTotal = 0u, newVTotal = 0u;
		const bool ok = rdna4dcn::autoSecondarySwitchMode(
		    owner, dispIdx, target, req->depth, wantHdr, bpcCap,
		    edidCopy, edidLen, &newLinkBpc, &newHdrActive, &newSnap, &newHTotal, &newVTotal,
		    hdrMetaValid ? &hdrMetaCopy : nullptr);
		IOFree(edidCopy, kEdidBufBytes);
		owner->release();
		if (!ok) {
			uint32_t rearmOtg = DCN41_NUM_PIPES;
			uint32_t rearmPeriodUs = 16667u;
			const bool onlineNow = (__atomic_load_n(&fVblOnline, __ATOMIC_ACQUIRE) != 0u) &&
			                       (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u);
			if (rdna4vbl::rearm_otg_after_modeset(
			        /*modesetOk=*/false, /*didUpdate=*/false, DCN41_NUM_PIPES, 0u,
			        onlineNow, __atomic_load_n(&fVblOtg, __ATOMIC_ACQUIRE),
			        __atomic_load_n(&fVblPeriodUs, __ATOMIC_ACQUIRE),
			        &rearmOtg, &rearmPeriodUs)) {
				updateVblOnlineState(true, rearmOtg, rearmPeriodUs);
			}
			syncSecondaryAudio();
			syncSecondaryVrr();
			syncSecondaryHdcpBinding(true);
			reprogramCursorAfterModeset();
			return kIOReturnUnsupported;
		}

		uint32_t updatedOtg = DCN41_NUM_PIPES;
		uint32_t updatedPeriodUs = 16667u;
		bool didUpdate = false;
		rdna4dcn::SecondarySlotLinkInfo refreshedLink {};
		const bool haveRefreshedLink =
		    rdna4dcn::querySecondarySlotLinkInfo(dispIdx, &refreshedLink);
		IOLockLock(gNubLock);
		if (nub_owned_locked(this, nullptr) && fSnapValid && fModes) {
			fCurrentMode = req->modeId;
			fCurrentDepth = req->depth;
			fLinkBpc = newLinkBpc;
			fHdrActive = newHdrActive;
			if (rdna4fbprimary::modeIsHdr10(*fModes, req->modeId)) {
				fHdrRequested = true;
			} else if (!fHdrMetaValid) {
				fHdrRequested = false;
			}
			fTransform = targetRot;
			__atomic_store_n(&fCursorTransform, targetRot, __ATOMIC_RELEASE);
			fVrrModeEnabled = targetVrr;
			if (fFb) {
				fbForProps = fFb;
				fbForProps->retain();
			}
			if (haveRefreshedLink) {
				fTrainedLinkRate = refreshedLink.trainedLinkRate;
				fIsHdmiMode = refreshedLink.isHdmiMode;
			}
			const uint32_t effHTotal = newHTotal ? newHTotal : (target.width + target.hBlank);
			const uint32_t effVTotal = newVTotal ? newVTotal : (target.height + target.vBlank);
			if (garnetdisp_snap_valid_dynamic(&newSnap) == GARNET_DSV_OK) {
				fSnap = newSnap;
			} else {
				if (target.pixelClockHz > 0ULL) {
					fSnap.pixHz = target.pixelClockHz;
					const uint64_t totalPx =
					    static_cast<uint64_t>(effHTotal) * static_cast<uint64_t>(effVTotal);
					if (totalPx > 0ULL) {
						fSnap.refresh1616 = static_cast<uint32_t>((target.pixelClockHz << 16) / totalPx);
					}
				}
				if (target.width > 0u && target.height > 0u) {
					fSnap.w = target.width;
					fSnap.h = target.height;
				}
			}
			if (effHTotal > 0u) fHTotal = effHTotal;
			if (effVTotal > 0u) fVTotal = effVTotal;
			fModes->consoleWidth = fSnap.w;
			fModes->consoleHeight = fSnap.h;
			fModes->consoleRowBytes = fSnap.pitchBytes;
			publishCursorModeDimsLocked();
			updatedOtg = fSnap.otg;
			updatedPeriodUs = vbl_period_us_from_timing(fSnap.pixHz, fHTotal, fVTotal);
			didUpdate = true;
			++fGeneration;
		}
		IOLockUnlock(gNubLock);
		if (didUpdate) {
			syncCursorTopologyFromSlot(dispIdx, true);
			uint32_t rearmOtg = DCN41_NUM_PIPES;
			uint32_t rearmPeriodUs = 16667u;
			if (rdna4vbl::rearm_otg_after_modeset(
			        /*modesetOk=*/true, /*didUpdate=*/true, updatedOtg, updatedPeriodUs,
			        /*onlineNow=*/true, updatedOtg, updatedPeriodUs,
			        &rearmOtg, &rearmPeriodUs)) {
				rdna4dcn::vblInvalidateOtg(rearmOtg);
				updateVblOnlineState(true, rearmOtg, rearmPeriodUs);
			}
			(void)rdna4disp_refresh_pipes();
			if (dispIdx < rdna4ddc::kMaxHeads) {
				garnet_ddc_set_hdr_active(dispIdx, newHdrActive);
				garnet_ddc_on_modeset_complete(dispIdx);
			}
			publishTransformProperties(fbForProps, targetRot);
			syncSecondaryAudio();
			syncSecondaryVrr();
			syncSecondaryHdcpBinding(true);
			if (targetRot != 0u) {
				suspendCursorForRotation();
			} else if (prevRot != 0u) {
				restoreCursorAfterRotation();
			} else {
				reprogramCursorAfterModeset();
			}
		}
		if (fbForProps) fbForProps->release();
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_TIMING: {
		if (!req->buf || req->bufLen < sizeof(IOTimingInformation)) return kIOReturnBadArgument;
		auto *info = static_cast<IOTimingInformation *>(req->buf);
		bzero(info, sizeof(*info));

		rdna4fbprimary::InstalledMode im {};
		rdna4fbprimary::TimingSpec ts {};
		rdna4fbprimary::BuiltinTimingWireInfo wire {};
		bool isInstalled = false;
		bool ok = false;

		IOLockLock(gNubLock);
		if (nub_owned_locked(this, nullptr) && fSnapValid && fModes) {
			isInstalled = rdna4fbprimary::installedModeForId(*fModes, req->modeId, &im);
			if (isInstalled) {
				ok = true;
			} else if (rdna4fbprimary::timingSpecForMode(*fModes, req->modeId, &ts)) {
				size_t eLen = 0u;
				const uint8_t *ePtr = edidBytesLocked(&eLen);
				const uint8_t sinkBpc = ePtr ? rdna4edidmodes::edidMaxBpc(ePtr, eLen) : 8u;
				const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
				ok = rdna4fbprimary::builtinTimingWireInfoForMode(
				    *fModes, req->modeId, sinkBpc, fLinkBpc, colorCap, true, fIsDp, &wire);
			}
		}
		IOLockUnlock(gNubLock);
		if (!ok) return kIOReturnBadArgument;

		info->flags = kIODetailedTimingValid;
		auto &d = info->detailedInfo.v2;
		if (isInstalled) {
			if (im.isScaled() || im.isRotated()) info->flags |= kIOScalingInfoValid;
			info->appleTimingID         = im.appleTimingId ? im.appleTimingId : kIOTimingIDInvalid;
			d.__reservedA[0]            = im.modeId;
			d.__reservedA[1]            = im.appleTimingId;
			d.scalerFlags               = im.scalerFlags;
			d.horizontalScaled          = im.horizontalScaled;
			d.verticalScaled            = im.verticalScaled;
			d.signalConfig              = im.signalConfig;
			d.signalLevels              = im.signalLevels;
			d.pixelClock                = im.timing.pixelClockHz;
			d.minPixelClock             = im.minPixelClockHz ? im.minPixelClockHz : im.timing.pixelClockHz;
			d.maxPixelClock             = im.maxPixelClockHz ? im.maxPixelClockHz : im.timing.pixelClockHz;
			d.horizontalActive          = im.timing.width;
			d.horizontalBlanking        = im.timing.hBlank;
			d.horizontalSyncOffset      = im.timing.hSyncOffset;
			d.horizontalSyncPulseWidth  = im.timing.hSyncWidth;
			d.verticalActive            = im.timing.height;
			d.verticalBlanking          = im.timing.vBlank;
			d.verticalSyncOffset        = im.timing.vSyncOffset;
			d.verticalSyncPulseWidth    = im.timing.vSyncWidth;
			d.horizontalSyncConfig      = im.timing.hPositive ? kIOSyncPositivePolarity : 0u;
			d.verticalSyncConfig        = im.timing.vPositive ? kIOSyncPositivePolarity : 0u;
			d.numLinks                  = im.numLinks ? im.numLinks : 1u;
			d.verticalBlankingExtension = im.verticalBlankingExtension;
			d.pixelEncoding             = im.color.pixelEncoding;
			d.bitsPerColorComponent     = im.color.bitsPerColorComponent;
			d.colorimetry               = im.color.colorimetry;
			d.dynamicRange              = im.color.dynamicRange;
			d.dscCompressedBitsPerPixel = im.dscCompressedBitsPerPixel;
			d.dscSliceHeight            = im.dscSliceHeight;
			d.dscSliceWidth             = im.dscSliceWidth;
			uint8_t *rawDst = reinterpret_cast<uint8_t *>(&d);
			memcpy(rawDst + kSecV2MaxStretchOff, &im.vBlankMaxStretch, sizeof(im.vBlankMaxStretch));
			memcpy(rawDst + kSecV2MaxShrinkOff, &im.vBlankMaxShrink, sizeof(im.vBlankMaxShrink));
			return kIOReturnSuccess;
		}
		info->appleTimingID        = kIOTimingIDInvalid;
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
		d.numLinks                 = wire.numLinks;
		d.pixelEncoding            = wire.color.pixelEncoding;
		d.bitsPerColorComponent    = wire.color.bitsPerColorComponent;
		d.colorimetry              = wire.color.colorimetry;
		d.dynamicRange             = wire.color.dynamicRange;
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_VALIDATE: {
		if (!req->buf) return kIOReturnBadArgument;
		const bool isModeDesc = (req->bufLen == sizeof(IOFBDisplayModeDescription));
		if (!isModeDesc && req->bufLen != sizeof(IODetailedTimingInformationV2)) {
			return kIOReturnBadArgument;
		}
		uint8_t *v2Bytes = static_cast<uint8_t *>(req->buf) + (isModeDesc ? kSecModeDescV2Off : 0u);
		struct ValidateScratch {
			IODetailedTimingInformationV2 v2Local;
			rdna4fbprimary::InstalledMode validated;
		};
		struct ScopedValidateScratch {
			ValidateScratch *ptr { nullptr };
			~ScopedValidateScratch() {
				if (ptr) IOFree(ptr, sizeof(ValidateScratch));
			}
		} valGuard { static_cast<ValidateScratch *>(IOMalloc(sizeof(ValidateScratch))) };
		if (!valGuard.ptr) return kIOReturnNoMemory;
		bzero(valGuard.ptr, sizeof(ValidateScratch));
		IODetailedTimingInformationV2 &v2Local = valGuard.ptr->v2Local;
		memcpy(&v2Local, v2Bytes, sizeof(v2Local));
		const rdna4fbprimary::DetailedTimingCandidate cand = sec_candidate_from_v2(v2Local);

		rdna4fbprimary::InstalledMode &validated = valGuard.ptr->validated;
		bool ok = false;
		bool nativeSdr = false;
		bool allow30 = false;
		bool metalBacked = false;
		uint16_t imgW = 0u, imgH = 0u;

		const bool allowDualDsc = rdna4dcn::secondaryCanUseDualDsc(fSlotIndex);
		IOLockLock(gNubLock);
		if (nub_owned_locked(this, nullptr) && fSnapValid && fModes) {
			size_t eLen = 0u;
			const uint8_t *ePtr = edidBytesLocked(&eLen);
			const uint8_t sinkBpc = ePtr ? rdna4edidmodes::edidMaxBpc(ePtr, eLen) : 8u;
			const auto accelGates = effectiveAccelGatesLocked();
			metalBacked = accelGates.metalBacked;
			allow30 = accelGates.allow30Bit;
			const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);
			const bool allowHdr10 = accelGates.allowHdr10;
			uint64_t bwBps = 0ULL;
			bool secDscCap = false;
			const uint64_t maxPclk = computeMaxPixelClockHzLocked(allowDualDsc, &bwBps, &secDscCap);
			const uint64_t rangeBwBps = secDscCap
			    ? rdna4fbprimary::effectiveMaxBandwidthBps(bwBps, maxPclk, /*dscEffective=*/true, sinkBpc, colorCap)
			    : bwBps;
			const rdna4fbprimary::TimingRangeCaps trCaps =
			    rdna4fbprimary::buildTimingRangeCaps(sinkBpc, colorCap, fCtaCaps, maxPclk, rangeBwBps, allowHdr10);
			const bool smallBar = (fOwner != nullptr) &&
			                      !rdna4fbprimary::isFullBarDisplayAperture(fOwner->bar0Limit);
			rdna4fbprimary::DetailedTimingValidationCaps vcaps {};
			vcaps.maxPixelClockHz        = trCaps.maxPixelClockHz;
			vcaps.maxApertureBytes       = (smallBar && fSnap.aperLen > 0ULL)
			                                   ? fSnap.aperLen
			                                   : rdna4secplane::kMaxFrameBytes;
			vcaps.consoleWidth           = fModes->consoleWidth;
			vcaps.consoleHeight          = fModes->consoleHeight;
			vcaps.consoleRowBytes        = fModes->consoleRowBytes;
			vcaps.limits                 = fModes->list.limits;
			vcaps.supportedPixelEncoding = trCaps.supportedPixelEncoding;
			vcaps.supportedBpc           = trCaps.supportedBitsPerColorComponent;
			vcaps.supportedColorimetry   = trCaps.supportedColorimetryModes;
			vcaps.supportedDynamicRange  = trCaps.supportedDynamicRangeModes;
			vcaps.allow30Bit             = allow30;
			vcaps.dscSupported           = secDscCap;
			vcaps.allowScaledModes       = fModes->allowScaledModes;
			vcaps.allowRotate            = fModes->allowScaledModes && fRotateAllowed;
			vcaps.allowVrr               = fVrrGateSnap && fVrrCapsSnap.valid && fVrrCapsSnap.supported;
			vcaps.smallBar               = smallBar;
			vcaps.maxNonDscBandwidthBps  = (fIsDp && !secDscCap) ? bwBps : 0ull;
			ok = rdna4fbprimary::validateDetailedTimingCandidate(cand, vcaps, &validated);
			nativeSdr = ok && rdna4fbprimary::isNativeSdrMode(
			                      *fModes, validated.timing.width, validated.timing.height,
			                      validated.isScaled(), validated.isRotated(), validated.isHdr10());
			imgW  = fModes->imageWidthMm;
			imgH  = fModes->imageHeightMm;
		}
		IOLockUnlock(gNubLock);
		if (!ok) return kIOReturnUnsupported;

		if (v2Local.minPixelClock == 0ull) v2Local.minPixelClock = validated.minPixelClockHz;
		if (v2Local.maxPixelClock == 0ull) v2Local.maxPixelClock = validated.maxPixelClockHz;
		if (v2Local.numLinks == 0u)        v2Local.numLinks      = 1u;
		memcpy(v2Bytes, &v2Local, sizeof(v2Local));
		if (isModeDesc) {
			auto *modeDesc = static_cast<IOFBDisplayModeDescription *>(req->buf);
			bzero(&modeDesc->info, sizeof(modeDesc->info));
			modeDesc->info.nominalWidth  = validated.nominalWidth();
			modeDesc->info.nominalHeight = validated.nominalHeight();
			modeDesc->info.refreshRate   = static_cast<IOFixed1616>(validated.timing.refresh1616());
			modeDesc->info.maxDepthIndex = allow30 ? 1 : 0;
			modeDesc->info.imageWidth    = imgW;
			modeDesc->info.imageHeight   = imgH;
			modeDesc->info.flags         = kDisplayModeValidFlag | kDisplayModeSafeFlag |
			                               kDisplayModeValidForHiResFlag |
			                               (metalBacked ? kDisplayModeAcceleratorBackedFlag : 0u);
			if (nativeSdr) {
				modeDesc->info.flags |= kDisplayModeNativeFlag;
			}
			modeDesc->timingInfo.flags |= kIODetailedTimingValid;
			if (validated.isScaled() || validated.isRotated()) modeDesc->timingInfo.flags |= kIOScalingInfoValid;
			else modeDesc->timingInfo.flags &= ~kIOScalingInfoValid;
		}
		return kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_INSTALL: {
		auto *array = static_cast<OSArray *>(req->buf);
		req->outObj = nullptr;
		if (!array) {
			bool dimsChanged = false;
			IOLockLock(gNubLock);
			if (nub_owned_locked(this, nullptr) && fModes) {
				rdna4fbprimary::clearInstalledModes(*fModes);
				rdna4edidmodes::DetailedTiming tmp {};
				if (!rdna4fbprimary::modeForId(*fModes, fCurrentMode, &tmp)) {
					fCurrentMode = static_cast<int32_t>(fModes->activeModeId ? fModes->activeModeId : 1u);
				}
				const uint64_t prevDims = __atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE);
				publishCursorModeDimsLocked();
				dimsChanged = (__atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE) != prevDims);
			}
			IOLockUnlock(gNubLock);
			if (dimsChanged) {
				reprogramCursorAfterModeset();
			}
			return kIOReturnSuccess;
		}
		struct InstallScratch {
			uint16_t acceptedIdx[rdna4fbprimary::kMaxInstalledModes];
			IODetailedTimingInformationV2 tLocal;
			rdna4fbprimary::InstalledMode im;
		};
		struct ScopedInstallScratch {
			InstallScratch *ptr { nullptr };
			~ScopedInstallScratch() {
				if (ptr) IOFree(ptr, sizeof(InstallScratch));
			}
		} instGuard { static_cast<InstallScratch *>(IOMalloc(sizeof(InstallScratch))) };
		if (!instGuard.ptr) return kIOReturnNoMemory;
		uint16_t (&acceptedIdx)[rdna4fbprimary::kMaxInstalledModes] = instGuard.ptr->acceptedIdx;
		for (size_t k = 0u; k < rdna4fbprimary::kMaxInstalledModes; ++k) acceptedIdx[k] = 0xFFFFu;
		size_t acceptedCount = 0u;
		bool sawAny = false;
		const unsigned int n = array->getCount();

		const bool allowDualDsc = rdna4dcn::secondaryCanUseDualDsc(fSlotIndex);
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) || !fSnapValid || !fModes) {
			IOLockUnlock(gNubLock);
			return kIOReturnNotReady;
		}
		rdna4fbprimary::clearInstalledModes(*fModes);
		size_t eLen = 0u;
		const uint8_t *ePtr = edidBytesLocked(&eLen);
		const uint8_t sinkBpc = ePtr ? rdna4edidmodes::edidMaxBpc(ePtr, eLen) : 8u;
		const auto accelGates = effectiveAccelGatesLocked();
		const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(accelGates.allow30Bit, fLinkBpcCap);
		const bool allowHdr10 = accelGates.allowHdr10;
		uint64_t bwBps = 0ULL;
		bool secDscCap = false;
		const uint64_t maxPclk = computeMaxPixelClockHzLocked(allowDualDsc, &bwBps, &secDscCap);
		const uint64_t rangeBwBps = secDscCap
		    ? rdna4fbprimary::effectiveMaxBandwidthBps(bwBps, maxPclk, /*dscEffective=*/true, sinkBpc, colorCap)
		    : bwBps;
		const rdna4fbprimary::TimingRangeCaps trCaps =
		    rdna4fbprimary::buildTimingRangeCaps(sinkBpc, colorCap, fCtaCaps, maxPclk, rangeBwBps, allowHdr10);
		const bool smallBar = (fOwner != nullptr) &&
		                      !rdna4fbprimary::isFullBarDisplayAperture(fOwner->bar0Limit);
		rdna4fbprimary::DetailedTimingValidationCaps vcaps {};
		vcaps.maxPixelClockHz        = trCaps.maxPixelClockHz;
		vcaps.maxApertureBytes       = (smallBar && fSnap.aperLen > 0ULL)
		                                   ? fSnap.aperLen
		                                   : rdna4secplane::kMaxFrameBytes;
		vcaps.consoleWidth           = fModes->consoleWidth;
		vcaps.consoleHeight          = fModes->consoleHeight;
		vcaps.consoleRowBytes        = fModes->consoleRowBytes;
		vcaps.limits                 = fModes->list.limits;
		vcaps.supportedPixelEncoding = trCaps.supportedPixelEncoding;
		vcaps.supportedBpc           = trCaps.supportedBitsPerColorComponent;
		vcaps.supportedColorimetry   = trCaps.supportedColorimetryModes;
		vcaps.supportedDynamicRange  = trCaps.supportedDynamicRangeModes;
		vcaps.allow30Bit             = accelGates.allow30Bit;
		vcaps.dscSupported           = secDscCap;
		vcaps.allowScaledModes       = fModes->allowScaledModes;
		vcaps.allowRotate            = fModes->allowScaledModes && fRotateAllowed;
		vcaps.allowVrr               = fVrrGateSnap && fVrrCapsSnap.valid && fVrrCapsSnap.supported;
		vcaps.smallBar               = smallBar;
		vcaps.maxNonDscBandwidthBps  = (fIsDp && !secDscCap) ? bwBps : 0ull;

		for (unsigned int i = 0u; i < n && i < 2048u && fModes->installedCount < rdna4fbprimary::kMaxInstalledModes; ++i) {
			OSData *d = OSDynamicCast(OSData, array->getObject(i));
			if (!d || !d->getBytesNoCopy()) continue;
			const unsigned int dlen = d->getLength();
			size_t v2Off = 0u;
			if (dlen == sizeof(IOFBDisplayModeDescription)) v2Off = kSecModeDescV2Off;
			else if (dlen >= sizeof(IODetailedTimingInformationV2)) v2Off = 0u;
			else continue;
			IODetailedTimingInformationV2 &tLocal = instGuard.ptr->tLocal;
			bzero(&tLocal, sizeof(tLocal));
			memcpy(&tLocal, static_cast<const uint8_t *>(d->getBytesNoCopy()) + v2Off, sizeof(tLocal));
			sawAny = true;
			rdna4fbprimary::InstalledMode &im = instGuard.ptr->im;
			bzero(&im, sizeof(im));
			size_t slot = 0u;
			if (rdna4fbprimary::validateDetailedTimingCandidate(sec_candidate_from_v2(tLocal), vcaps, &im) &&
			    im.modeId != 0u &&
			    rdna4fbprimary::upsertInstalledMode(*fModes, im, &slot) &&
			    slot < rdna4fbprimary::kMaxInstalledModes) {
				acceptedIdx[slot] = static_cast<uint16_t>(i);
			}
		}
		acceptedCount = fModes->installedCount;
		rdna4edidmodes::DetailedTiming curTmp {};
		if (!rdna4fbprimary::modeForId(*fModes, fCurrentMode, &curTmp)) {
			fCurrentMode = static_cast<int32_t>(fModes->activeModeId ? fModes->activeModeId : 1u);
		}
		const uint64_t prevDims = __atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE);
		publishCursorModeDimsLocked();
		const bool dimsChanged = (__atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE) != prevDims);
		IOLockUnlock(gNubLock);

		if (dimsChanged) {
			reprogramCursorAfterModeset();
		}

		if (acceptedCount > 0u) {
			if (OSArray *filtered = OSArray::withCapacity(static_cast<unsigned int>(acceptedCount))) {
				for (size_t k = 0u; k < acceptedCount; ++k) {
					if (acceptedIdx[k] < n) {
						if (OSObject *obj = array->getObject(acceptedIdx[k])) {
							filtered->setObject(obj);
						}
					}
				}
				if (filtered->getCount() > 0u) {
					req->outObj = filtered; // caller owns reference
				} else {
					filtered->release();
				}
			}
		}
		return (sawAny && acceptedCount == 0u) ? kIOReturnUnsupported : kIOReturnSuccess;
	}

	case GARNET_DISP_MODE_OP_CONN_GET: {
		if (req->attr == garnet::dcn::hdcp_hw::kAttrLimitHdcp ||
		    req->attr == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
			uint32_t headIdx = 0u;
			IOService *fb = nullptr;
			bool valid = false;
			IOLockLock(gNubLock);
			if (nub_owned_locked(this, &headIdx) && fSnapValid &&
			    headIdx > 0u && headIdx < garnet::dcn::hdcp_hw::kMaxHeads) {
				valid = true;
				if (fFb) {
					fb = fFb;
					fb->retain();
				}
			}
			IOLockUnlock(gNubLock);
			if (!valid) {
				if (fb) fb->release();
				return kIOReturnUnsupported;
			}
			auto &ctrl = garnet::dcn::sharedDisplayHdcpController();
			const garnet::dcn::HdcpAttrResult hres =
			    (req->attr == garnet::dcn::hdcp_hw::kAttrLimitHdcp)
			        ? ctrl.getHdcpLimitAttr(headIdx)
			        : ctrl.getHdcpStateAttr(headIdx);
			publishHdcpStateProperties(fb);
			if (fb) fb->release();
			if (!hres.supported || !hres.ok) return kIOReturnUnsupported;
			req->value = hres.value;
			return kIOReturnSuccess;
		}
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) || !fSnapValid) {
			IOLockUnlock(gNubLock);
			return kIOReturnUnsupported;
		}
		size_t eLen = 0u;
		const uint8_t *ePtr = edidBytesLocked(&eLen);
		const uint8_t sinkBpc = ePtr ? rdna4edidmodes::edidMaxBpc(ePtr, eLen) : 8u;
		const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
		const uint8_t effLinkBpc = rdna4fbprimary::effective30BitLinkBpc(true, fLinkBpc, colorCap);
		IOReturn rc = kIOReturnSuccess;
		switch (req->attr) {
		case kConnectionColorMode:
			req->value = rdna4fbprimary::connectionColorMode();
			break;
		case kConnectionColorModesSupported:
			req->value = rdna4fbprimary::connectionColorModesSupported();
			break;
		case kConnectionColorDepthsSupported:
			req->value = rdna4fbprimary::connectionColorDepthsSupported(sinkBpc, effLinkBpc);
			break;
		case kConnectionControllerDepthsSupported:
			req->value = rdna4fbprimary::controllerDepthsSupported(colorCap);
			break;
		case kConnectionControllerColorDepth: {
			const uint8_t activeBpc = (fLinkBpc < colorCap) ? fLinkBpc : colorCap;
			req->value = rdna4fbprimary::controllerColorDepth(activeBpc);
			break;
		}
		case kIOFBVariableRefreshRate: {
			uint64_t vrrVal = 0ull;
			if (rdna4vrr::vrrAttributeGet(fVrrGateSnap, fVrrCapsSnap,
			                              fVrrAttrEnabled || fVrrModeEnabled,
			                              fVrrActiveSnap, &vrrVal)) {
				req->value = vrrVal;
			} else {
				rc = kIOReturnUnsupported;
			}
			break;
		}
		case rdna4fbprimary::kFbAttrTransform: {
			if (fRotateAllowed && allowScaledModesLocked()) {
				req->value = fTransform;
			} else {
				rc = kIOReturnUnsupported;
			}
			break;
		}
		default:
			rc = kIOReturnUnsupported;
			break;
		}
		IOLockUnlock(gNubLock);
		return rc;
	}

	case GARNET_DISP_MODE_OP_CONN_SET: {
		if (req->attr == garnet::dcn::hdcp_hw::kAttrLimitHdcp ||
		    req->attr == garnet::dcn::hdcp_hw::kAttrLimitHdcpState) {
			uint32_t headIdx = 0u;
			IOService *fb = nullptr;
			bool valid = false;
			IOLockLock(gNubLock);
			if (nub_owned_locked(this, &headIdx) && fSnapValid &&
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
			    headIdx > 0u && headIdx < garnet::dcn::hdcp_hw::kMaxHeads) {
				valid = true;
				if (fFb) {
					fb = fFb;
					fb->retain();
				}
			}
			IOLockUnlock(gNubLock);
			if (!valid) {
				if (fb) fb->release();
				return kIOReturnUnsupported;
			}
			auto &ctrl = garnet::dcn::sharedDisplayHdcpController();
			const garnet::dcn::HdcpAttrResult hres =
			    (req->attr == garnet::dcn::hdcp_hw::kAttrLimitHdcp)
			        ? ctrl.setHdcpLimitAttr(headIdx, static_cast<uint32_t>(req->value))
			        : ctrl.setHdcpStateAttr(headIdx, static_cast<uint32_t>(req->value));
			publishHdcpStateProperties(fb);
			if (fb) fb->release();
			if (!hres.supported) return kIOReturnUnsupported;
			return hres.ok ? kIOReturnSuccess : kIOReturnNotPermitted;
		}
		if (req->attr == kIOFBVariableRefreshRate) {
			bool wantArm = false;
			IOReturn rc = kIOReturnUnsupported;
			IOLockLock(gNubLock);
			if (nub_owned_locked(this, nullptr) && fSnapValid &&
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
				if (rdna4vrr::vrrAttributeSetAllowed(fVrrGateSnap, fVrrCapsSnap, req->value)) {
					fVrrAttrEnabled = (req->value != 0ull);
					wantArm = rdna4vrr::should_arm_hardware(
					    fVrrGateSnap, fVrrAttrEnabled || fVrrModeEnabled, fVrrForceArmSnap);
					rc = kIOReturnSuccess;
				}
			}
			IOLockUnlock(gNubLock);
			if (rc == kIOReturnSuccess) {
				if (wantArm) {
					syncSecondaryVrr();
				} else {
					teardownSecondaryVrr("os-vrr-off", /*touchHw=*/true);
				}
			}
			return rc;
		}

		if (req->attr == rdna4fbprimary::kFbAttrTransform) {
			const uint32_t nextRot = static_cast<uint32_t>(req->value);
			uint32_t prevRot = 0u;
			IOService *fb = nullptr;
			IOReturn rc = kIOReturnUnsupported;
			IOLockLock(gNubLock);
			if (nub_owned_locked(this, nullptr) && fSnapValid &&
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u &&
			    fRotateAllowed && allowScaledModesLocked()) {
				if (!rdna4fbprimary::rotate_flags_valid(nextRot)) {
					rc = kIOReturnBadArgument;
				} else {
					prevRot = fTransform;
					fTransform = nextRot;
					__atomic_store_n(&fCursorTransform, nextRot, __ATOMIC_RELEASE);
					if (fFb) {
						fb = fFb;
						fb->retain();
					}
					rc = kIOReturnSuccess;
				}
			}
			IOLockUnlock(gNubLock);
			if (rc == kIOReturnSuccess) {
				publishTransformProperties(fb, nextRot);
				if (nextRot != 0u) suspendCursorForRotation();
				else if (prevRot != 0u) restoreCursorAfterRotation();
			}
			if (fb) fb->release();
			return rc;
		}

		if (req->attr == kIOFBHDRMetaDataAttribute) {
			if (garnet_primary_fb_transitions_blocked()) return kIOReturnNotReady;
			GarnetDriver *owner = nullptr;
			uint32_t dispIdx = 0u;
			bool wantHdr = false;
			rdna4modeset::HdrMeta metaCopy = rdna4modeset::defaultBt2020HdrMeta();
			IOReturn rc = kIOReturnUnsupported;

			IOLockLock(gNubLock);
			if (!nub_owned_locked(this, &dispIdx) || !fSnapValid || !fOwner ||
			    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
				IOLockUnlock(gNubLock);
				return kIOReturnNotReady;
			}
			if (req->flags == 0u) {
				// Scalar IOFramebuffer::setAttribute('hdrm', value): only 0 (clear) is valid.
				if (req->value != 0ull) {
					IOLockUnlock(gNubLock);
					return kIOReturnUnsupported;
				}
				fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
				fHdrRefWhiteNits = rdna4dcn::hdrRefWhiteEffectiveNits(dispIdx);
				fHdrMetaValid = false;
				fHdrRequested = false;
				rc = kIOReturnSuccess;
			} else {
				if (!fHdrAdvOn || !fHdr10Gate) {
					IOLockUnlock(gNubLock);
					return kIOReturnUnsupported;
				}
				const auto act = rdna4fbprimary::classifyHdrMetaPayload(
				    req->buf != nullptr, static_cast<size_t>(req->bufLen), req->value == 0ull);
				if (act == rdna4fbprimary::HdrMetaPayloadAction::Invalid) {
					IOLockUnlock(gNubLock);
					return kIOReturnBadArgument;
				}
				if (act == rdna4fbprimary::HdrMetaPayloadAction::Apply &&
				    req->buf && req->bufLen == 64u) {
					if (!allow30BitLocked()) {
						IOLockUnlock(gNubLock);
						return kIOReturnUnsupported;
					}
					rdna4modeset::hdrMetaFromAppleV1(
					    static_cast<const uint8_t *>(req->buf), &fHdrMeta, nullptr);
					fHdrRefWhiteNits = rdna4dcn::hdrRefWhiteEffectiveNits(dispIdx);
					fHdrMetaValid = true;
					fHdrRequested = true;
				} else {
					fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
					fHdrRefWhiteNits = rdna4dcn::hdrRefWhiteEffectiveNits(dispIdx);
					fHdrMetaValid = false;
					fHdrRequested = false;
				}
				rc = kIOReturnSuccess;
			}
			const bool allow30 = allow30BitLocked();
			const bool modeWantsHdr = (fModes != nullptr) &&
			                          rdna4fbprimary::modeIsHdr10(*fModes, fCurrentMode);
			const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30, fLinkBpcCap);
			const uint8_t effBpc = (fLinkBpc < colorCap) ? fLinkBpc : colorCap;
			wantHdr = allow30 &&
			          rdna4fbprimary::hdr10_preconditions_met(
			              fHdrAdvOn && fHdr10Gate, fCtaCaps, effBpc, fCurrentDepth,
			              modeWantsHdr || fHdrRequested);
			metaCopy = fHdrMeta;
			const uint8_t ctaMaxLumCopy = fCtaCaps.maxLum;
			owner = fOwner;
			owner->retain();
			IOLockUnlock(gNubLock);

			// Program secondary HDMI/DP HDR10 signaling, gamma HDR lock, and DDC state strictly
			// outside gNubLock.
			bool newHdrActive = false;
			(void)rdna4dcn::autoSecondarySyncHdrMeta(owner, dispIdx, wantHdr, metaCopy, &newHdrActive);
			if (dispIdx > 0u && dispIdx < rdna4ddc::kMaxHeads) {
				rdna4dcn::hdrRefWhiteNoteHeadState(dispIdx, true, newHdrActive,
				                                   newHdrActive ? metaCopy.maxLuminance : 0u,
				                                   ctaMaxLumCopy);
				const uint32_t effRw = rdna4dcn::hdrRefWhiteEffectiveNits(dispIdx);
				GarnetDisplayNub::publishHdrRefWhite(dispIdx, effRw);
				garnet_ddc_set_hdr_active(dispIdx, newHdrActive);
				if (newHdrActive) {
					garnet_ddc_sync_hdr_refwhite(dispIdx, effRw, rdna4dcn::hdrRefWhiteSliderMaxNits(dispIdx));
				}
			}
			owner->release();

			IOLockLock(gNubLock);
			if (nub_owned_locked(this, nullptr) && fSnapValid) {
				fHdrActive = newHdrActive;
			}
			IOLockUnlock(gNubLock);
			return rc;
		}

		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) || !fSnapValid) {
			IOLockUnlock(gNubLock);
			return kIOReturnUnsupported;
		}
		size_t eLen = 0u;
		const uint8_t *ePtr = edidBytesLocked(&eLen);
		const uint8_t sinkBpc = ePtr ? rdna4edidmodes::edidMaxBpc(ePtr, eLen) : 8u;
		const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(allow30BitLocked(), fLinkBpcCap);
		const uint8_t effLinkBpc = rdna4fbprimary::effective30BitLinkBpc(true, fLinkBpc, colorCap);
		IOReturn rc = kIOReturnUnsupported;
		if (req->attr == kConnectionColorMode) {
			rc = rdna4fbprimary::connectionColorModeRequestAllowed(req->value)
			         ? kIOReturnSuccess : kIOReturnUnsupported;
		} else if (req->attr == kConnectionColorDepthsSupported ||
		           req->attr == kConnectionControllerColorDepth) {
			const uint32_t mask = (req->attr == kConnectionControllerColorDepth)
			                          ? rdna4fbprimary::controllerDepthsSupported(colorCap)
			                          : rdna4fbprimary::connectionColorDepthsSupported(sinkBpc, effLinkBpc);
			rc = rdna4fbprimary::connectionColorDepthRequestAllowed(req->value, mask)
			         ? kIOReturnSuccess : kIOReturnUnsupported;
		}
		IOLockUnlock(gNubLock);
		return rc;
	}

	case GARNET_DISP_MODE_OP_PROPS: {
		if (!req->buf || req->bufLen < sizeof(GarnetDispCapsProps)) return kIOReturnBadArgument;
		auto *out = static_cast<GarnetDispCapsProps *>(req->buf);
		bzero(out, sizeof(*out));
		const bool allowDualDsc = rdna4dcn::secondaryCanUseDualDsc(fSlotIndex);
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) || !fSnapValid || !fModes ||
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
			IOLockUnlock(gNubLock);
			return kIOReturnSuccess;
		}
		const auto accelGates = effectiveAccelGatesLocked();
		out->allow30Bit = accelGates.allow30Bit ? 1u : 0u;
		out->edidLen = (fSnap.edidLen <= sizeof(out->edid)) ? fSnap.edidLen : 0u;
		if (out->edidLen > 0u) {
			memcpy(out->edid, fSnap.edid, out->edidLen);
		}
		if (fSnap.edidLen >= rdna4edidmodes::BlockSize) {
			size_t eLen = 0u;
			const uint8_t *ePtr = edidBytesLocked(&eLen);
			const uint8_t sinkBpc = ePtr ? rdna4edidmodes::edidMaxBpc(ePtr, eLen) : 8u;
			const uint8_t colorCap = rdna4fbprimary::gatedColorLinkBpcCap(accelGates.allow30Bit, fLinkBpcCap);
			const bool allowHdr10 = accelGates.allowHdr10;
			uint64_t bwBps = 0ULL;
			bool secDscCap = false;
			uint64_t maxPclk = computeMaxPixelClockHzLocked(allowDualDsc, &bwBps, &secDscCap);
			if (secDscCap) {
				bwBps = rdna4fbprimary::effectiveMaxBandwidthBps(
				    bwBps, maxPclk, /*dscEffective=*/true, sinkBpc, colorCap);
			}
			const uint32_t dscSliceW = !secDscCap ? 0u
			    : (fIsDp ? rdna4aux::dscMaxSliceWidthPx(fDpcdCaps.dscMaxSliceWidth)
			             : rdna4hdmifrl::kHdmiDscMaxSliceWidth);
			const bool dscBp = secDscCap && (!fIsDp || (fDpcdCaps.dscBlockPred & 1u) != 0u);
			const uint8_t dscMaxSl =
			    (secDscCap && allowDualDsc &&
			     (fIsDp ? ((fDpcdCaps.dscSliceCap1 & (1u << 4)) != 0u)
			            : (fHdmiCaps.dscMaxSlicesCode >= 4u))) ? 8u : 4u;
			const rdna4fbprimary::TimingRangeCaps caps =
			    rdna4fbprimary::buildTimingRangeCaps(sinkBpc, colorCap, fCtaCaps, maxPclk, bwBps, allowHdr10);
			const bool vrrSupported = fVrrGateSnap && fVrrCapsSnap.valid && fVrrCapsSnap.supported;
			const rdna4fbprimary::TimingRangeV2Spec spec = rdna4fbprimary::buildTimingRangeV2Spec(
			    caps, fModes->list.limits, secDscCap, sinkBpc, colorCap,
			    dscSliceW, dscBp, vrrSupported, dscMaxSl);
			IODisplayTimingRangeV2 tr {};
			sec_fill_timing_range_v2(spec, &tr);
			memcpy(out->timingRange, &tr, sizeof(tr));
			out->hasTimingRange = 1u;
		}
		if (fModes->allowScaledModes) {
			IODisplayScalerInformation si {};
			bzero(&si, sizeof(si));
			const bool fullBar = !fOwner ||
			                     rdna4fbprimary::isFullBarDisplayAperture(fOwner->bar0Limit);
			const rdna4fbprimary::ScalerInfoSpec ss =
			    rdna4fbprimary::buildScalerInfoSpec(fullBar, fModes->consoleWidth,
			                                        fModes->consoleHeight, fRotateAllowed);
			si.version             = ss.version;
			si.scalerFeatures      = ss.scalerFeatures;
			si.maxHorizontalPixels = ss.maxHorizontalPixels;
			si.maxVerticalPixels   = ss.maxVerticalPixels;
			memcpy(out->scalerInfo, &si, sizeof(si));
			out->hasScaler = 1u;
		}
		IOLockUnlock(gNubLock);
		return kIOReturnSuccess;
	}

	default:
		return kIOReturnUnsupported;
	}
}

void GarnetDisplayNub::publishCursorModeDimsLocked() {
	uint32_t timingW = fSnap.w;
	uint32_t timingH = fSnap.h;
	uint32_t scaledW = fSnap.w;
	uint32_t scaledH = fSnap.h;
	if (fModes) {
		rdna4edidmodes::DetailedTiming t {};
		if (rdna4fbprimary::modeForId(*fModes, fCurrentMode, &t) && t.width > 0u && t.height > 0u) {
			timingW = t.width;
			timingH = t.height;
			scaledW = t.width;
			scaledH = t.height;
			rdna4fbprimary::InstalledMode im {};
			if (rdna4fbprimary::installedModeForId(*fModes, fCurrentMode, &im)) {
				scaledW = im.nominalWidth();
				scaledH = im.nominalHeight();
			}
		}
	}
	const uint64_t packed = rdna4cursor::pack_cursor_mode_dims(timingW, timingH, scaledW, scaledH);
	__atomic_store_n(&fCursorModeDims, packed, __ATOMIC_RELEASE);
}

void GarnetDisplayNub::syncCursorTopologyFromSlot(uint32_t dispIdx, bool online) {
	if (!online || dispIdx < 1u || dispIdx > GARNET_DISP_INDEX_MAX) {
		__atomic_store_n(&fCursorOnline, 0u, __ATOMIC_RELEASE);
		return;
	}
	uint32_t otg = 0xFFFFFFFFu;
	uint32_t hubp = 0xFFFFFFFFu;
	uint32_t partnerHubp = UINT32_MAX;
	uint32_t segW = 0u;
	uint32_t pixClkKhz = 0u;

	rdna4dcn::SecondaryPlaneInfo plane {};
	if (rdna4dcn::querySecondaryPlane(dispIdx, &plane) && plane.active) {
		otg = plane.otg;
		hubp = plane.pipe;
		pixClkKhz = static_cast<uint32_t>(plane.pixHz / 1000ull);
		if (plane.partnerPipe < rdna4cursor::kCursorMaxPipes && plane.partnerPipe != plane.pipe &&
		    plane.width >= 2u && (plane.width & 1u) == 0u) {
			partnerHubp = plane.partnerPipe;
			segW = plane.width / 2u;
		}
	}
	if (otg >= rdna4cursor::kCursorMaxPipes && gNubLock) {
		IOLockLock(gNubLock);
		if (fSnapValid) {
			otg = fSnap.otg;
			hubp = fSnap.otg;
			pixClkKhz = static_cast<uint32_t>(fSnap.pixHz / 1000ull);
		}
		IOLockUnlock(gNubLock);
	}
	rdna4dcn::SecondarySlotLinkInfo linkInfo {};
	if (partnerHubp == UINT32_MAX &&
	    rdna4dcn::querySecondarySlotLinkInfo(dispIdx, &linkInfo) &&
	    linkInfo.odmCombined && linkInfo.partnerPipe < rdna4cursor::kCursorMaxPipes &&
	    hubp < rdna4cursor::kCursorMaxPipes && linkInfo.partnerPipe != hubp) {
		uint32_t tW = 0u, tH = 0u, sW = 0u, sH = 0u;
		rdna4cursor::unpack_cursor_mode_dims(
		    __atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE), &tW, &tH, &sW, &sH);
		if (tW >= 2u && (tW & 1u) == 0u) {
			partnerHubp = linkInfo.partnerPipe;
			segW = tW / 2u;
		}
	}

	__atomic_store_n(&fCursorOtg, otg, __ATOMIC_RELEASE);
	__atomic_store_n(&fCursorHubp, hubp, __ATOMIC_RELEASE);
	__atomic_store_n(&fCursorPartnerHubp, partnerHubp, __ATOMIC_RELEASE);
	__atomic_store_n(&fCursorSegW, segW, __ATOMIC_RELEASE);
	__atomic_store_n(&fCursorPixClkKhz, pixClkKhz, __ATOMIC_RELEASE);
	__atomic_store_n(&fCursorOnline,
	                 (otg < rdna4cursor::kCursorMaxPipes && hubp < rdna4cursor::kCursorMaxPipes) ? 1u : 0u,
	                 __ATOMIC_RELEASE);
}

bool GarnetDisplayNub::initCursorSlot() {
	if (!fCursorLock || !fOwner || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return false;

	uint32_t hwCursorArg = 1u;
	if (PE_parse_boot_argn("garnet-hwcursor", &hwCursorArg, sizeof(hwCursorArg)) && hwCursorArg == 0u) {
		return false;
	}

	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
		return true;
	}

	GarnetDriver *drv = fOwner;
	drv->retain();
	auto *bc = drv->bringupContext();
	auto *dev = drv->deviceContext();
	if (!bc || !dev || !dev->rmmio) {
		drv->release();
		return false;
	}

	amdgpu::VRAMAllocation vramAlloc {};
	uint32_t allocBytes = rdna4cursor::kCursorTotalBytes;
	bool allocated = amdgpu::n1c_vram_alloc_excl(*bc, allocBytes, rdna4cursor::kCursorSlotAlign, &vramAlloc);
	if (!allocated) {
		allocBytes = rdna4cursor::kCursorSlotBytes;
		allocated = amdgpu::n1c_vram_alloc_excl(*bc, allocBytes, rdna4cursor::kCursorSlotAlign, &vramAlloc);
	}
	if (!allocated || vramAlloc.gpu_va < bc->gmc.vram_start) {
		if (allocated) amdgpu::n1c_vram_free_excl(*bc, vramAlloc);
		drv->release();
		return false;
	}
	const uint64_t barOff = vramAlloc.gpu_va - bc->gmc.vram_start;
	if (!amdgpu::bar0_range_ok(*dev, barOff, allocBytes)) {
		amdgpu::n1c_vram_free_excl(*bc, vramAlloc);
		drv->release();
		return false;
	}

	uint32_t *stage = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
	uint32_t *packed = static_cast<uint32_t *>(IOMalloc(rdna4cursor::kCursorSlotBytes));
	if (!stage || !packed) {
		if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
		if (packed) IOFree(packed, rdna4cursor::kCursorSlotBytes);
		amdgpu::n1c_vram_free_excl(*bc, vramAlloc);
		drv->release();
		return false;
	}
	bzero(stage, rdna4cursor::kCursorSlotBytes);
	bzero(packed, rdna4cursor::kCursorSlotBytes);

	// Zero the VRAM cursor slot(s) before publishing.
	for (uint32_t off = 0u; off < allocBytes; off += rdna4cursor::kCursorSlotBytes) {
		amdgpu::bar0_memcpy_to_vram(*dev, barOff + off, packed, rdna4cursor::kCursorSlotBytes);
	}
	amdgpu::storeFence();
	(void)amdgpu::gmc_hdp_flush(*dev);

	bool published = false;
	IOLockLock(fCursorLock);
	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u &&
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
		fCursorVram           = vramAlloc;
		fCursorMcAddr         = vramAlloc.gpu_va;
		fCursorSlotTotalBytes = allocBytes;
		fCursorActiveSlot     = 0u;
		fCursorProgrammedSlot = 0u;
		fCursorOdmVisMask     = 0u;
		fCursorStage          = stage;
		fCursorPacked         = packed;
		__atomic_store_n(&fCursorReady, 1u, __ATOMIC_RELEASE);
		published = true;
	}
	IOLockUnlock(fCursorLock);

	if (!published) {
		IOFree(stage, rdna4cursor::kCursorSlotBytes);
		IOFree(packed, rdna4cursor::kCursorSlotBytes);
		amdgpu::n1c_vram_free_excl(*bc, vramAlloc);
		drv->release();
		return __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u;
	}

	NUBLOG("hwcursor slot index=%u mc=%#llx size=%u",
	       fSlotIndex, static_cast<unsigned long long>(vramAlloc.gpu_va), allocBytes);
	drv->release();
	return true;
}

void GarnetDisplayNub::teardownCursorSlot() {
	amdgpu::VRAMAllocation a {};
	uint32_t *stage = nullptr;
	uint32_t *packed = nullptr;
	if (fCursorLock) {
		IOLockLock(fCursorLock);
		fCursorVisible = false;
		fCursorDpmsSavedVisible = false;
		__atomic_store_n(&fCursorReady, 0u, __ATOMIC_RELEASE);
		__atomic_store_n(&fCursorOnline, 0u, __ATOMIC_RELEASE);
		a = fCursorVram;
		fCursorVram = amdgpu::VRAMAllocation {};
		fCursorMcAddr = 0ull;
		fCursorSlotTotalBytes = 0u;
		fCursorActiveSlot = 0u;
		fCursorProgrammedSlot = 0u;
		fCursorOdmVisMask = 0u;
		stage = fCursorStage;
		fCursorStage = nullptr;
		packed = fCursorPacked;
		fCursorPacked = nullptr;
		fCursorRawW = 0u;
		fCursorRawH = 0u;
		fCursorRawHotX = 0u;
		fCursorRawHotY = 0u;
		fCursorW = 0u;
		fCursorH = 0u;
		fCursorHotX = 0u;
		fCursorHotY = 0u;
		fCursorPackedTimingW = 0u;
		fCursorPackedTimingH = 0u;
		fCursorPackedScaledW = 0u;
		fCursorPackedScaledH = 0u;
		IOLockUnlock(fCursorLock);
	}
	if (stage) IOFree(stage, rdna4cursor::kCursorSlotBytes);
	if (packed) IOFree(packed, rdna4cursor::kCursorSlotBytes);
	if (a.size != 0ull && fOwner && fOwner->bringupContext()) {
		amdgpu::n1c_vram_free_excl(*fOwner->bringupContext(), a);
	}
}

void GarnetDisplayNub::disableCursorHwLocked(GarnetDriver *driver, uint32_t otg,
                                             uint32_t hubp, uint32_t partnerHubp) {
	if (!driver || otg >= rdna4cursor::kCursorMaxPipes || hubp >= rdna4cursor::kCursorMaxPipes ||
	    garnet_primary_fb_transitions_blocked()) {
		return;
	}
	auto *dev = driver->deviceContext();
	if (!dev || !dev->rmmio) return;
	const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
	                             ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
	                             : rdna4aux::kDefaultDmuSeg2Base;
	const uint32_t dmuSeg3 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 3)
	                             ? dev->ip.getBase(amdgpu::IPBlock::DMU, 3)
	                             : rdna4cursor::kDefaultDmuSeg3Base;
	rdna4_display_fast_txn txn(false, getRegistryEntryID());
	if (!txn.ok) return;
	struct CursorMmioCtx {
		GarnetDriver *drv;
		uint32_t      seg2;
		uint32_t      seg3;
	} mmioCtx { driver, dmuSeg2, dmuSeg3 };
	rdna4cursor::CursorHw hw {};
	hw.cookie = &mmioCtx;
	hw.rdSeg2 = [](void *c, uint32_t seg2Off) -> uint32_t {
		const auto *ctx = static_cast<const CursorMmioCtx *>(c);
		return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg2 + seg2Off) : 0xFFFFFFFFu;
	};
	hw.wrSeg2 = [](void *c, uint32_t seg2Off, uint32_t val) -> bool {
		const auto *ctx = static_cast<const CursorMmioCtx *>(c);
		if (!ctx || !ctx->drv) return false;
		ctx->drv->mmioWrite32(ctx->seg2 + seg2Off, val);
		return true;
	};
	hw.delayUs = [](void *, uint32_t us) { IODelay(us); };
	hw.rdSeg3 = [](void *c, uint32_t seg3Off) -> uint32_t {
		const auto *ctx = static_cast<const CursorMmioCtx *>(c);
		return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg3 + seg3Off) : 0xFFFFFFFFu;
	};
	hw.wrSeg3 = [](void *c, uint32_t seg3Off, uint32_t val) -> bool {
		const auto *ctx = static_cast<const CursorMmioCtx *>(c);
		if (!ctx || !ctx->drv) return false;
		ctx->drv->mmioWrite32(ctx->seg3 + seg3Off, val);
		return true;
	};
	fCursorOdmVisMask = 0u;
	(void)rdna4cursor::disable_cursor_plane_pipes(hw, otg, hubp, partnerHubp);
}

bool GarnetDisplayNub::packAndUploadCursorLocked(GarnetDriver *driver,
                                                 uint32_t timingW, uint32_t timingH,
                                                 uint32_t scaledW, uint32_t scaledH) {
	if (!driver || !fCursorStage || !fCursorPacked || fCursorRawW == 0u || fCursorRawH == 0u) {
		return false;
	}
	uint32_t outW = fCursorRawW;
	uint32_t outH = fCursorRawH;
	uint32_t outHotX = fCursorRawHotX;
	uint32_t outHotY = fCursorRawHotY;
	rdna4cursor::scale_cursor_dims(
	    fCursorRawW, fCursorRawH, fCursorRawHotX, fCursorRawHotY,
	    scaledW, scaledH, timingW, timingH,
	    &outW, &outH, &outHotX, &outHotY);

	rdna4cursor::scale_and_pack_cursor_surface(
	    fCursorStage, fCursorRawW, fCursorRawH, outW, outH, fCursorPacked);

	const uint8_t nextSlot = rdna4cursor::cursor_next_slot(fCursorProgrammedSlot, fCursorSlotTotalBytes);
	const uint64_t slotOff = rdna4cursor::cursor_slot_byte_offset(nextSlot);
	bool uploaded = false;
	auto *dev = driver->deviceContext();
	auto *bc  = driver->bringupContext();
	if (dev && bc && fCursorVram.gpu_va >= bc->gmc.vram_start &&
	    fCursorVram.size >= slotOff + rdna4cursor::kCursorSlotBytes) {
		const uint64_t off = (fCursorVram.gpu_va - bc->gmc.vram_start) + slotOff;
		if (amdgpu::bar0_range_ok(*dev, off, rdna4cursor::kCursorSlotBytes)) {
			amdgpu::bar0_memcpy_to_vram(*dev, off, fCursorPacked, rdna4cursor::kCursorSlotBytes);
			amdgpu::storeFence();
			(void)amdgpu::gmc_hdp_flush(*dev);
			uploaded = true;
		}
	}
	if (!uploaded) {
		fCursorNeedsProgram = true;
		return false;
	}

	fCursorActiveSlot    = nextSlot;
	fCursorW             = outW;
	fCursorH             = outH;
	fCursorHotX          = outHotX;
	fCursorHotY          = outHotY;
	fCursorPackedTimingW = timingW;
	fCursorPackedTimingH = timingH;
	fCursorPackedScaledW = scaledW;
	fCursorPackedScaledH = scaledH;
	fCursorNeedsProgram  = true;
	return true;
}

bool GarnetDisplayNub::programCursorHardwareLocked(bool moveOnly, bool visibilityChanged) {
	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u || fCursorMcAddr == 0ull) {
		return false;
	}
	if ((fCursorW == 0u || fCursorH == 0u) && (fCursorRawW == 0u || fCursorRawH == 0u)) {
		return true;
	}
	if (__atomic_load_n(&fCursorOnline, __ATOMIC_ACQUIRE) == 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		fCursorNeedsProgram = true;
		return true;
	}

	GarnetDriver *drv = fOwner;
	if (!drv) return false;
	drv->retain();
	auto *dev = drv->deviceContext();
	if (!dev || !dev->rmmio) {
		drv->release();
		return false;
	}

	uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
	rdna4cursor::unpack_cursor_mode_dims(
	    __atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE),
	    &timingW, &timingH, &scaledW, &scaledH);
	if (fCursorRawW > 0u && fCursorRawH > 0u && fCursorStage && fCursorPacked &&
	    (timingW != fCursorPackedTimingW || timingH != fCursorPackedTimingH ||
	     scaledW != fCursorPackedScaledW || scaledH != fCursorPackedScaledH)) {
		if (!packAndUploadCursorLocked(drv, timingW, timingH, scaledW, scaledH)) {
			drv->release();
			return false;
		}
		moveOnly = false;
	}
	if (fCursorW == 0u || fCursorH == 0u) {
		drv->release();
		return true;
	}

	const uint32_t otg = __atomic_load_n(&fCursorOtg, __ATOMIC_ACQUIRE);
	const uint32_t hubp = __atomic_load_n(&fCursorHubp, __ATOMIC_ACQUIRE);
	const uint32_t partnerHubp = __atomic_load_n(&fCursorPartnerHubp, __ATOMIC_ACQUIRE);
	const uint32_t segW = __atomic_load_n(&fCursorSegW, __ATOMIC_ACQUIRE);
	if (otg >= rdna4cursor::kCursorMaxPipes || hubp >= rdna4cursor::kCursorMaxPipes) {
		fCursorNeedsProgram = true;
		drv->release();
		return true;
	}

	const uint32_t dmuSeg2 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 2)
	                             ? dev->ip.getBase(amdgpu::IPBlock::DMU, 2)
	                             : rdna4aux::kDefaultDmuSeg2Base;
	const uint32_t dmuSeg3 = dev->ip.isResolved(amdgpu::IPBlock::DMU, 3)
	                             ? dev->ip.getBase(amdgpu::IPBlock::DMU, 3)
	                             : rdna4cursor::kDefaultDmuSeg3Base;

	bool ok = false;
	rdna4_display_fast_txn txn(false, getRegistryEntryID());
	if (txn.ok) {
		struct CursorMmioCtx {
			GarnetDriver *drv;
			uint32_t      seg2;
			uint32_t      seg3;
		} mmioCtx { drv, dmuSeg2, dmuSeg3 };
		rdna4cursor::CursorHw hw {};
		hw.cookie = &mmioCtx;
		hw.rdSeg2 = [](void *c, uint32_t seg2Off) -> uint32_t {
			const auto *ctx = static_cast<const CursorMmioCtx *>(c);
			return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg2 + seg2Off) : 0xFFFFFFFFu;
		};
		hw.wrSeg2 = [](void *c, uint32_t seg2Off, uint32_t val) -> bool {
			const auto *ctx = static_cast<const CursorMmioCtx *>(c);
			if (!ctx || !ctx->drv) return false;
			ctx->drv->mmioWrite32(ctx->seg2 + seg2Off, val);
			return true;
		};
		hw.delayUs = [](void *, uint32_t us) { IODelay(us); };
		hw.rdSeg3 = [](void *c, uint32_t seg3Off) -> uint32_t {
			const auto *ctx = static_cast<const CursorMmioCtx *>(c);
			return (ctx && ctx->drv) ? ctx->drv->mmioRead32(ctx->seg3 + seg3Off) : 0xFFFFFFFFu;
		};
		hw.wrSeg3 = [](void *c, uint32_t seg3Off, uint32_t val) -> bool {
			const auto *ctx = static_cast<const CursorMmioCtx *>(c);
			if (!ctx || !ctx->drv) return false;
			ctx->drv->mmioWrite32(ctx->seg3 + seg3Off, val);
			return true;
		};

		int32_t physX = fCursorX;
		int32_t physY = fCursorY;
		rdna4cursor::scale_cursor_position(
		    fCursorX, fCursorY,
		    fCursorRawHotX, fCursorRawHotY,
		    fCursorHotX, fCursorHotY,
		    scaledW, scaledH, timingW, timingH,
		    &physX, &physY);

		rdna4cursor::CursorPlaneConfig cfg {};
		cfg.pipe         = otg;
		cfg.hubp         = hubp;
		cfg.partnerHubp  = partnerHubp;
		cfg.segmentWidth = segW;
		cfg.rasterHeight = timingH;
		cfg.mcAddr       = rdna4cursor::cursor_slot_mc_addr(fCursorMcAddr, fCursorActiveSlot, fCursorSlotTotalBytes);
		cfg.width        = fCursorW;
		cfg.height       = fCursorH;
		cfg.x            = physX;
		cfg.y            = physY;
		cfg.hotX         = 0u;
		cfg.hotY         = 0u;
		cfg.pixClkKhz    = __atomic_load_n(&fCursorPixClkKhz, __ATOMIC_ACQUIRE);
		cfg.enabled      = fCursorVisible;

		if (moveOnly && !fCursorNeedsProgram) {
			ok = rdna4cursor::move_cursor_plane(hw, cfg, visibilityChanged, &fCursorOdmVisMask);
		} else {
			fCursorOdmVisMask = 0u;
			amdgpu::storeFence();
			(void)amdgpu::gmc_hdp_flush(*dev);
			rdna4dcn::ScopedOtgUpdateLock otgLock(otg, rdna4cursor::cursor_program_needs_otg_lock(hw, cfg));
			ok = rdna4cursor::program_cursor_plane(hw, cfg, &fCursorOdmVisMask);
			if (ok) {
				fCursorProgrammedSlot = fCursorActiveSlot;
				fCursorNeedsProgram = false;
			}
		}
	}
	drv->release();
	return ok;
}

void GarnetDisplayNub::suspendCursorForDpms() {
	if (!fCursorLock) return;
	GarnetDriver *drv = fOwner;
	if (drv) drv->retain();
	IOLockLock(fCursorLock);
	if (!fCursorDpmsBlanked) {
		fCursorDpmsSavedVisible = fCursorVisible || fCursorDpmsSavedVisible;
	}
	fCursorDpmsBlanked = true;
	const bool wasVis = fCursorVisible;
	fCursorVisible = false;
	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
		if (wasVis && drv) {
			disableCursorHwLocked(drv,
			                      __atomic_load_n(&fCursorOtg, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorHubp, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorPartnerHubp, __ATOMIC_ACQUIRE));
		}
		fCursorNeedsProgram = true;
	}
	IOLockUnlock(fCursorLock);
	if (drv) drv->release();
}

void GarnetDisplayNub::restoreCursorAfterDpms() {
	if (!fCursorLock) return;
	IOLockLock(fCursorLock);
	const bool wasBlanked = fCursorDpmsBlanked;
	fCursorDpmsBlanked = false;
	const bool wantVisible = rdna4fbprimary::cursor_restore_visible_after_dpms(
	    wasBlanked, fCursorVisible, fCursorDpmsSavedVisible);
	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
		fCursorNeedsProgram = true;
		fCursorPackedTimingW = 0u;
		fCursorPackedTimingH = 0u;
		fCursorOdmVisMask = 0u;
		if (__atomic_load_n(&fCursorOnline, __ATOMIC_ACQUIRE) != 0u &&
		    __atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) == 0u) {
			if (wantVisible && (fCursorW > 0u || fCursorRawW > 0u)) {
				fCursorVisible = true;
				(void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
			} else {
				fCursorVisible = wantVisible;
			}
		} else {
			fCursorVisible = wantVisible && (__atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) == 0u);
		}
	} else {
		fCursorVisible = wantVisible && (__atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) == 0u);
	}
	IOLockUnlock(fCursorLock);
}

void GarnetDisplayNub::suspendCursorForRotation() {
	if (!fCursorLock) return;
	GarnetDriver *drv = fOwner;
	if (drv) drv->retain();
	IOLockLock(fCursorLock);
	if (fCursorVisible) {
		fCursorDpmsSavedVisible = true;
		fCursorVisible = false;
		if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u && drv) {
			disableCursorHwLocked(drv,
			                      __atomic_load_n(&fCursorOtg, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorHubp, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorPartnerHubp, __ATOMIC_ACQUIRE));
		}
	}
	fCursorNeedsProgram = true;
	IOLockUnlock(fCursorLock);
	if (drv) drv->release();
}

void GarnetDisplayNub::restoreCursorAfterRotation() {
	if (!fCursorLock) return;
	IOLockLock(fCursorLock);
	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u &&
	    __atomic_load_n(&fCursorOnline, __ATOMIC_ACQUIRE) != 0u &&
	    !fCursorDpmsBlanked &&
	    __atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) == 0u) {
		fCursorNeedsProgram = true;
		if (fCursorDpmsSavedVisible && (fCursorW > 0u || fCursorRawW > 0u)) {
			fCursorVisible = true;
			(void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
		}
	}
	IOLockUnlock(fCursorLock);
}

void GarnetDisplayNub::suspendCursorForModeset() {
	if (!fCursorLock) return;
	GarnetDriver *drv = fOwner;
	if (drv) drv->retain();
	IOLockLock(fCursorLock);
	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) {
		if (fCursorVisible && drv) {
			disableCursorHwLocked(drv,
			                      __atomic_load_n(&fCursorOtg, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorHubp, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorPartnerHubp, __ATOMIC_ACQUIRE));
		}
		fCursorNeedsProgram = true;
	}
	IOLockUnlock(fCursorLock);
	if (drv) drv->release();
}

void GarnetDisplayNub::suspendCursorForQuiesce(bool touchHw) {
	__atomic_store_n(&fCursorOnline, 0u, __ATOMIC_RELEASE);
	if (!fCursorLock) return;
	GarnetDriver *drv = (touchHw && fOwner) ? fOwner : nullptr;
	if (drv) drv->retain();
	IOLockLock(fCursorLock);
	if (fCursorVisible) {
		fCursorDpmsSavedVisible = true;
	}
	fCursorDpmsBlanked = false;
	if (touchHw && drv && __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u && fCursorVisible) {
		disableCursorHwLocked(drv,
		                      __atomic_load_n(&fCursorOtg, __ATOMIC_ACQUIRE),
		                      __atomic_load_n(&fCursorHubp, __ATOMIC_ACQUIRE),
		                      __atomic_load_n(&fCursorPartnerHubp, __ATOMIC_ACQUIRE));
	}
	fCursorNeedsProgram = true;
	fCursorPackedTimingW = 0u;
	fCursorPackedTimingH = 0u;
	fCursorOdmVisMask = 0u;
	IOLockUnlock(fCursorLock);
	if (drv) drv->release();
}

void GarnetDisplayNub::reprogramCursorAfterModeset() {
	if (!fCursorLock) return;
	IOLockLock(fCursorLock);
	if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u &&
	    __atomic_load_n(&fCursorOnline, __ATOMIC_ACQUIRE) != 0u &&
	    !fCursorDpmsBlanked &&
	    __atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) == 0u) {
		fCursorNeedsProgram = true;
		if ((fCursorVisible || fCursorDpmsSavedVisible) && (fCursorW > 0u || fCursorRawW > 0u)) {
			fCursorVisible = true;
			(void)programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/true);
		}
	}
	IOLockUnlock(fCursorLock);
}

IOReturn GarnetDisplayNub::handleCursorRequest(GarnetDispCursorReq *req) {
	if (!req || req->abi != GARNET_DISP_CURSOR_ABI || !fCursorLock) {
		return kIOReturnBadArgument;
	}

	switch (req->op) {
	case GARNET_DISP_CURSOR_OP_QUERY: {
		if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u &&
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
			(void)initCursorSlot();
		}
		const bool ready = (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u) &&
		                   (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) &&
		                   (__atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) == 0u);
		req->flags = ready ? GARNET_DISP_CURSOR_CAP_READY : 0u;
		return kIOReturnSuccess;
	}

	case GARNET_DISP_CURSOR_OP_CLEAR: {
		GarnetDriver *drv = fOwner;
		if (drv) drv->retain();
		IOLockLock(fCursorLock);
		const bool wasVis = fCursorVisible;
		fCursorRawW = 0u;
		fCursorRawH = 0u;
		fCursorRawHotX = 0u;
		fCursorRawHotY = 0u;
		fCursorW = 0u;
		fCursorH = 0u;
		fCursorHotX = 0u;
		fCursorHotY = 0u;
		fCursorPackedTimingW = 0u;
		fCursorPackedTimingH = 0u;
		fCursorPackedScaledW = 0u;
		fCursorPackedScaledH = 0u;
		fCursorVisible = false;
		fCursorDpmsSavedVisible = false;
		fCursorOdmVisMask = 0u;
		if (wasVis && drv && __atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) != 0u &&
		    __atomic_load_n(&fCursorOnline, __ATOMIC_ACQUIRE) != 0u) {
			disableCursorHwLocked(drv,
			                      __atomic_load_n(&fCursorOtg, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorHubp, __ATOMIC_ACQUIRE),
			                      __atomic_load_n(&fCursorPartnerHubp, __ATOMIC_ACQUIRE));
		}
		IOLockUnlock(fCursorLock);
		if (drv) drv->release();
		return kIOReturnSuccess;
	}

	case GARNET_DISP_CURSOR_OP_IMAGE: {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
		    __atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) != 0u) {
			return kIOReturnUnsupported;
		}
		if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u && !initCursorSlot()) {
			return kIOReturnUnsupported;
		}
		if (!req->data || req->width == 0u || req->height == 0u ||
		    req->width > rdna4cursor::kCursorMaxDim || req->height > rdna4cursor::kCursorMaxDim) {
			return kIOReturnBadArgument;
		}
		const uint64_t needBytes = static_cast<uint64_t>(req->width) *
		                           static_cast<uint64_t>(req->height) * 4ull;
		if (req->dataBytes < needBytes || needBytes > rdna4cursor::kCursorSlotBytes) {
			return kIOReturnBadArgument;
		}
		GarnetDriver *drv = fOwner;
		if (!drv) return kIOReturnUnsupported;
		drv->retain();

		IOLockLock(fCursorLock);
		if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
		    !fCursorStage || !fCursorPacked) {
			IOLockUnlock(fCursorLock);
			drv->release();
			return kIOReturnUnsupported;
		}
		bzero(fCursorStage, rdna4cursor::kCursorSlotBytes);
		memcpy(fCursorStage, req->data, static_cast<size_t>(needBytes));
		fCursorRawW    = req->width;
		fCursorRawH    = req->height;
		fCursorRawHotX = req->hotX;
		fCursorRawHotY = req->hotY;

		uint32_t timingW = 0u, timingH = 0u, scaledW = 0u, scaledH = 0u;
		rdna4cursor::unpack_cursor_mode_dims(
		    __atomic_load_n(&fCursorModeDims, __ATOMIC_ACQUIRE),
		    &timingW, &timingH, &scaledW, &scaledH);
		const bool uploaded = packAndUploadCursorLocked(drv, timingW, timingH, scaledW, scaledH);
		if (!uploaded) {
			fCursorPackedTimingW = 0u;
			fCursorPackedTimingH = 0u;
			fCursorPackedScaledW = 0u;
			fCursorPackedScaledH = 0u;
			IOLockUnlock(fCursorLock);
			drv->release();
			return kIOReturnError;
		}

		bool ok = true;
		if (fCursorVisible && !fCursorDpmsBlanked &&
		    __atomic_load_n(&fCursorOnline, __ATOMIC_ACQUIRE) != 0u &&
		    __atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) == 0u) {
			ok = programCursorHardwareLocked(/*moveOnly=*/false, /*visibilityChanged=*/false);
		}
		IOLockUnlock(fCursorLock);
		drv->release();
		return ok ? kIOReturnSuccess : kIOReturnError;
	}

	case GARNET_DISP_CURSOR_OP_STATE: {
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
		    __atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) != 0u) {
			return kIOReturnUnsupported;
		}
		if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u) {
			return kIOReturnUnsupported;
		}
		IOLockLock(fCursorLock);
		if (__atomic_load_n(&fCursorReady, __ATOMIC_ACQUIRE) == 0u ||
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
			IOLockUnlock(fCursorLock);
			return kIOReturnUnsupported;
		}

		const bool vis = (req->visible != 0u);
		const bool visibilityChanged = (vis != fCursorVisible);
		const bool posChanged = (req->x != fCursorX || req->y != fCursorY);
		fCursorX = req->x;
		fCursorY = req->y;

		if (fCursorDpmsBlanked ||
		    __atomic_load_n(&fCursorOnline, __ATOMIC_ACQUIRE) == 0u ||
		    __atomic_load_n(&fCursorTransform, __ATOMIC_ACQUIRE) != 0u) {
			fCursorDpmsSavedVisible = vis;
			fCursorNeedsProgram = true;
			IOLockUnlock(fCursorLock);
			return kIOReturnSuccess;
		}

		fCursorVisible = vis;
		fCursorDpmsSavedVisible = vis;
		if (((fCursorW == 0u || fCursorH == 0u) && (fCursorRawW == 0u || fCursorRawH == 0u)) ||
		    (!visibilityChanged && !fCursorNeedsProgram && (!vis || !posChanged))) {
			IOLockUnlock(fCursorLock);
			return kIOReturnSuccess;
		}

		const bool ok = programCursorHardwareLocked(/*moveOnly=*/!fCursorNeedsProgram, visibilityChanged);
		IOLockUnlock(fCursorLock);
		return ok ? kIOReturnSuccess : kIOReturnError;
	}

	default:
		return kIOReturnUnsupported;
	}
}

rdna4aux::ActiveOutput GarnetDisplayNub::buildActiveOutputLocked() const {
	rdna4aux::ActiveOutput out {};
	if (!fSnapValid || fSnap.otg >= DCN41_NUM_PIPES || fDig >= rdna4audio::kMaxDigInstances) {
		return out;
	}
	out.found = true;
	out.isDp = fIsDp;
	out.otg = fSnap.otg;
	out.dig = fDig;
	out.link = fLink;
	out.hpd = fHpdInst;
	if (fIsDp) {
		const bool isHpo = rdna4aux::isUhbrRateCode(fTrainedLinkRate);
		out.isHpo = isHpo;
		out.outMux = isHpo ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio;
		out.hpoStreamEnc = isHpo ? (fSnap.otg & 3u) : 0u;
		out.hpoLinkEnc = isHpo ? (fLink & 3u) : 0u;
		out.digMode = isHpo ? rdna4dpms::kDigModeDpMst : rdna4dpms::kDigModeDp;
		out.aux = fAuxInst;
		out.auxValid = (fAuxInst < 6u);
	} else {
		out.digMode = fIsHdmiMode ? rdna4dpms::kDigModeHdmiTmds : rdna4dpms::kDigModeDviTmds;
		out.aux = fSnap.ddcLine;
		out.auxValid = false;
	}
	return out;
}

void GarnetDisplayNub::syncDdcAfterOnline(IOService *fbArg, bool forceAttach) {
	if (!gNubLock) return;
	IOService *fb = nullptr;
	GarnetDdcHeadConfig cfg {};
	rdna4ddc::SecondaryDdcBusKey nextKey {};
	rdna4ddc::SecondaryDdcOnlineAction act = rdna4ddc::SecondaryDdcOnlineAction::kNone;

	IOLockLock(gNubLock);
	const bool online = nub_owned_locked(this, nullptr) && fSnapValid &&
	                    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u;
	if (online) {
		fb = fbArg ? fbArg : fFb;
		if (fb) {
			fb->retain();
			nextKey.isDp = fIsDp;
			nextKey.ddcLine = static_cast<uint8_t>(fSnap.ddcLine);
			nextKey.auxInst = fAuxInst;
			nextKey.hpdInst = fHpdInst;
			size_t fpEdidLen = 0u;
			const uint8_t *fpEdid = edidBytesLocked(&fpEdidLen);
			nextKey.edidFingerprint = fpEdid ? rdna4ddc::edid_fingerprint(fpEdid, fpEdidLen) : 0u;
			act = forceAttach
			          ? ((fSlotIndex > 0u && fSlotIndex < rdna4ddc::kMaxHeads)
			                 ? rdna4ddc::SecondaryDdcOnlineAction::kAttach
			                 : rdna4ddc::SecondaryDdcOnlineAction::kNone)
			          : rdna4ddc::decide_secondary_ddc_online_action(
			                fSlotIndex, true, fDdcAttached, fDdcBusKey, nextKey);
			cfg.headIndex = fSlotIndex;
			cfg.isDp = fIsDp;
			cfg.ddcLine = nextKey.ddcLine;
			cfg.auxInst = nextKey.auxInst;
			cfg.hpdInst = nextKey.hpdInst;
			cfg.mstActive = false;
			cfg.hdr10Active = fHdrActive;
			cfg.interfaceId = 0u;
		}
	}
	IOLockUnlock(gNubLock);

	if (!fb || act == rdna4ddc::SecondaryDdcOnlineAction::kNone) {
		if (fb) fb->release();
		return;
	}

	// All GarnetDisplayDdc lifecycle calls execute strictly OUTSIDE gNubLock.
	if (act == rdna4ddc::SecondaryDdcOnlineAction::kAttach ||
	    act == rdna4ddc::SecondaryDdcOnlineAction::kReattach) {
		if (garnet_ddc_attach_display(fb, cfg)) {
			IOLockLock(gNubLock);
			fDdcAttached = true;
			fDdcBusKey = nextKey;
			IOLockUnlock(gNubLock);
		}
	} else if (act == rdna4ddc::SecondaryDdcOnlineAction::kResetAndReconnect) {
		garnet_ddc_on_hpd(cfg.headIndex, false, nullptr);
		garnet_ddc_on_hpd(cfg.headIndex, true, &cfg);
		garnet_ddc_set_hdr_active(cfg.headIndex, cfg.hdr10Active);
		IOLockLock(gNubLock);
		fDdcBusKey = nextKey;
		IOLockUnlock(gNubLock);
	} else if (act == rdna4ddc::SecondaryDdcOnlineAction::kHpdReconnect) {
		garnet_ddc_on_hpd(cfg.headIndex, true, &cfg);
		garnet_ddc_set_hdr_active(cfg.headIndex, cfg.hdr10Active);
		IOLockLock(gNubLock);
		fDdcBusKey = nextKey;
		IOLockUnlock(gNubLock);
	}
	fb->release();
}

void GarnetDisplayNub::mirrorAudioPropertiesToFb(IOService *fb) {
	if (!fb || !fAudioLock) return;
	IOLockLock(fAudioLock);
	rdna4dcn::audioPublishProperties(fb, fAudio);
	IOLockUnlock(fAudioLock);
}

void GarnetDisplayNub::syncSecondaryAudio(const rdna4audio::AudioConfig *overrideCfg,
                                          bool *outApplied) {
	if (outApplied) *outApplied = false;
	if (!gNubLock || !fAudioLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return;
	}

	GarnetDriver *owner = nullptr;
	IOService *fb = nullptr;
	rdna4aux::ActiveOutput out {};
	constexpr size_t kAudEdidBytes = rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize;
	auto *edidCopy = static_cast<uint8_t *>(IOMalloc(kAudEdidBytes));
	if (!edidCopy) return;
	bzero(edidCopy, kAudEdidBytes);
	size_t edidLen = 0u;
	uint64_t pixHz = 0ull;
	uint8_t trainedRate = 0x1eu;

	IOLockLock(gNubLock);
	if (nub_owned_locked(this, nullptr) && fSnapValid && fOwner &&
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
		out = buildActiveOutputLocked();
		if (out.found) {
			owner = fOwner;
			owner->retain();
			if (fFb) {
				fb = fFb;
				fb->retain();
			}
			size_t curLen = 0u;
			const uint8_t *curEdid = edidBytesLocked(&curLen);
			edidLen = (curLen > kAudEdidBytes) ? kAudEdidBytes : curLen;
			if (curEdid && edidLen > 0u) memcpy(edidCopy, curEdid, edidLen);
			pixHz = fSnap.pixHz;
			trainedRate = fTrainedLinkRate ? fTrainedLinkRate : 0x1eu;
		}
	}
	IOLockUnlock(gNubLock);

	if (!owner || !out.found) {
		IOFree(edidCopy, kAudEdidBytes);
		if (fb) fb->release();
		if (owner) owner->release();
		return;
	}

	bool applied = false;
	IOLockLock(fAudioLock);
	fAudio.gateEnabled = audio_boot_arg_enabled();
	rdna4dcn::audioRefreshCapabilities(this, fAudio, edidCopy, edidLen, out);
	IOFree(edidCopy, kAudEdidBytes);
	if (rdna4dcn::bind(owner) == 0u) {
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
		if (txn.ok) {
			SecAudioHwCookie cookie { owner, out.otg };
			const rdna4audio::AudioHw audHw = make_sec_audio_hw(&cookie);
			if (overrideCfg) {
				applied = rdna4dcn::audioApply(this, fAudio, audHw, out, pixHz,
				                               trainedRate, overrideCfg);
			} else {
				applied = rdna4dcn::audioApply(this, fAudio, audHw, out, pixHz, trainedRate);
				if (applied && fAudio.requestedValid) {
					rdna4audio::AudioRateCache cache {
						fAudio.requestedValid, fAudio.requestedRateHz,
						fAudio.requestedChannels, fAudio.requestedEndpoint
					};
					uint32_t ep = 0u;
					if (rdna4audio::shouldReplayAudioRate(
					        cache, fAudio.gateEnabled, out.found, fAudio.caps,
					        rdna4audio::selectEndpointForOutput(out), &ep)) {
						rdna4audio::AudioConfig replayCfg {};
						replayCfg.sampleRateHz = cache.requestedRateHz;
						replayCfg.channels = static_cast<uint8_t>(cache.requestedChannels);
						replayCfg.bitsPerSample = 16u;
						replayCfg.speakerAlloc =
						    fAudio.caps.speakerAlloc ? fAudio.caps.speakerAlloc : 0x01u;
						replayCfg.endpoint = ep;
						(void)rdna4dcn::audioApply(this, fAudio, audHw, out, pixHz,
						                           trainedRate, &replayCfg);
					}
				}
			}
		}
	}
	if (fb) {
		rdna4dcn::audioPublishProperties(fb, fAudio);
	}
	IOLockUnlock(fAudioLock);

	if (outApplied) *outApplied = applied;
	if (fb) fb->release();
	owner->release();
}

void GarnetDisplayNub::teardownSecondaryAudio(const char *reason, bool touchHw) {
	if (!gNubLock || !fAudioLock) return;

	GarnetDriver *owner = nullptr;
	IOService *fb = nullptr;
	rdna4aux::ActiveOutput out {};

	IOLockLock(gNubLock);
	out = buildActiveOutputLocked();
	if (touchHw && fOwner && !garnet_primary_fb_transitions_blocked()) {
		owner = fOwner;
		owner->retain();
	}
	if (fFb) {
		fb = fFb;
		fb->retain();
	}
	IOLockUnlock(gNubLock);

	IOLockLock(fAudioLock);
	if (touchHw && owner && fAudio.active && out.found && rdna4dcn::bind(owner) == 0u) {
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
		if (txn.ok) {
			SecAudioHwCookie cookie { owner, out.otg };
			const rdna4audio::AudioHw audHw = make_sec_audio_hw(&cookie);
			rdna4dcn::audioTeardown(this, fAudio, audHw, out, reason);
		} else {
			rdna4audio::AudioHw noHw {};
			rdna4aux::ActiveOutput noOut {};
			rdna4dcn::audioTeardown(this, fAudio, noHw, noOut, reason);
		}
	} else {
		rdna4audio::AudioHw noHw {};
		rdna4aux::ActiveOutput noOut {};
		rdna4dcn::audioTeardown(this, fAudio, noHw, noOut, reason);
	}
	if (fb) {
		rdna4dcn::audioPublishProperties(fb, fAudio);
	}
	IOLockUnlock(fAudioLock);

	if (fb) fb->release();
	if (owner) owner->release();
}

void GarnetDisplayNub::publishTransformProperties(IOService *fb, uint32_t transform) {
	const uint32_t deg = rdna4fbprimary::rotate_degrees(transform);
	setProperty("IOFBTransform", static_cast<uint64_t>(transform), 32);
	setProperty("Garnet,RotationDeg", static_cast<uint64_t>(deg), 32);
	if (fb) {
		fb->setProperty("IOFBTransform", static_cast<uint64_t>(transform), 32);
		fb->setProperty("Garnet,RotationDeg", static_cast<uint64_t>(deg), 32);
	}
}

void GarnetDisplayNub::publishHdcpStateProperties(IOService *fb) {
	if (fSlotIndex == 0u || fSlotIndex >= garnet::dcn::hdcp_hw::kMaxHeads) return;
	char buf[192] {};
	if (garnet::dcn::sharedDisplayHdcpController().formatStateTelemetry(fSlotIndex, buf, sizeof(buf)) > 0u) {
		setProperty("Garnet,HdcpState", buf);
		if (fb) {
			fb->setProperty("Garnet,HdcpState", buf);
		}
	}
}

void GarnetDisplayNub::syncSecondaryHdcpBinding(bool connected) {
	if (!gNubLock) return;
	uint32_t headIdx = 0u;
	garnet::dcn::hdcp_hw::HdcpHeadBinding binding {};
	bool online = false;
	bool headOnline = false;
	IOService *fb = nullptr;
	uint32_t phyLink = 0u;
	IOLockLock(gNubLock);
	if (nub_owned_locked(this, &headIdx) && headIdx > 0u &&
	    headIdx < garnet::dcn::hdcp_hw::kMaxHeads) {
		headOnline = fSnapValid && (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u);
		binding.otg        = fSnap.otg;
		binding.dig        = fDig;
		binding.link       = fLink;
		phyLink            = fLink;
		binding.hpd        = fHpdInst;
		binding.aux_or_ddc = fIsDp ? fAuxInst : static_cast<uint8_t>(fSnap.ddcLine);
		binding.display_id = headIdx + 1u;
		binding.transport  = fIsDp ? rdna4hdcp::LinkTransport::DisplayPortAux
		                           : rdna4hdcp::LinkTransport::HdmiI2c;
		binding.link_hdcp_cap = 1u;
		if (fFb) {
			fb = fFb;
			fb->retain();
		}
	}
	IOLockUnlock(gNubLock);
	if (headIdx == 0u || headIdx >= garnet::dcn::hdcp_hw::kMaxHeads) {
		if (fb) fb->release();
		return;
	}
	bool isHpo = false, isFrl = false;
	(void)rdna4dcn::secondary_link_encoder_flags(headIdx, &isHpo, &isFrl);
	online = headOnline && connected;
	if (isHpo && binding.transport == rdna4hdcp::LinkTransport::DisplayPortAux) {
		binding.dig  = binding.otg & 3u;
		binding.link = phyLink & 3u;
	}
	binding.phy_id          = phyLink;
	binding.dio_output_id   = phyLink;
	binding.dio_output_type = garnet::dcn::hdcp_hw::TaDtmDioOutputType::Direct;
	binding.is_hpo          = isHpo;
	binding.is_frl          = isFrl;
	garnet::dcn::sharedDisplayHdcpController().bindHead(headIdx, binding, online);
	publishHdcpStateProperties(fb);
	if (fb) fb->release();
}

void GarnetDisplayNub::mirrorVrrPropertiesToFb(IOService *fb) {
	if (!fb || !fVrrLock) return;
	IOLockLock(fVrrLock);
	rdna4dcn::vrrPublishProperties(fb, fVrr, /*publishAgdc=*/false);
	IOLockUnlock(fVrrLock);
}

void GarnetDisplayNub::syncSecondaryVrr() {
	if (!gNubLock || !fVrrLock || __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return;
	}

	GarnetDriver *owner = nullptr;
	IOService *fb = nullptr;
	rdna4aux::ActiveOutput out {};
	rdna4aux::DpcdCaps dpcd {};
	rdna4edidmodes::DetailedTiming activeTiming {};
	bool osEnabled = false;
	bool gateEnabled = false;
	bool forceArm = false;
	constexpr size_t kVrrEdidBytes = rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize;
	auto *edidCopy = static_cast<uint8_t *>(IOMalloc(kVrrEdidBytes));
	if (!edidCopy) return;
	bzero(edidCopy, kVrrEdidBytes);
	size_t edidLen = 0u;

	IOLockLock(gNubLock);
	if (nub_owned_locked(this, nullptr) && fSnapValid && fOwner &&
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u) {
		out = buildActiveOutputLocked();
		if (out.found) {
			owner = fOwner;
			owner->retain();
			if (fFb) {
				fb = fFb;
				fb->retain();
			}
			dpcd = fDpcdCaps;
			gateEnabled = fVrrGateSnap;
			forceArm = fVrrForceArmSnap;
			osEnabled = fVrrAttrEnabled || fVrrModeEnabled;
			size_t curLen = 0u;
			const uint8_t *curEdid = edidBytesLocked(&curLen);
			edidLen = (curLen > kVrrEdidBytes) ? kVrrEdidBytes : curLen;
			if (curEdid && edidLen > 0u) memcpy(edidCopy, curEdid, edidLen);
			if (!fModes || !rdna4fbprimary::modeForId(*fModes, fCurrentMode, &activeTiming)) {
				activeTiming.width = fSnap.w;
				activeTiming.height = fSnap.h;
				activeTiming.pixelClockHz = fSnap.pixHz;
				activeTiming.hBlank = (fHTotal > fSnap.w) ? (fHTotal - fSnap.w) : 160u;
				activeTiming.vBlank = (fVTotal > fSnap.h) ? (fVTotal - fSnap.h) : 45u;
			}
		}
	}
	IOLockUnlock(gNubLock);

	if (!owner || !out.found) {
		IOFree(edidCopy, kVrrEdidBytes);
		if (fb) fb->release();
		if (owner) owner->release();
		return;
	}

	bool notifyVrrInactive = false;
	bool liveActive = false;
	rdna4vrr::VrrCaps liveCaps {};

	IOLockLock(fVrrLock);
	const bool vrrWasActive = fVrr.active;
	fVrr.gateEnabled = gateEnabled;
	fVrr.forceArm = forceArm;
	fVrr.osEnabled = osEnabled;
	rdna4dcn::vrrRefreshCapabilities(this, fVrr, edidCopy, edidLen, dpcd, &activeTiming,
	                                 out.isDp, /*publishAgdc=*/false);
	IOFree(edidCopy, kVrrEdidBytes);

	const bool wantArm =
	    rdna4vrr::should_arm_hardware(fVrr.gateEnabled, fVrr.osEnabled, fVrr.forceArm) &&
	    fVrr.caps.supported;
	if (wantArm) {
		// Strict FAMS2 <-> VRR mutual exclusion: disarm FAMS2 (and pin UCLK) strictly
		// BEFORE acquiring the display lease and arming VRR on any pipe.
		if (garnet_primary_fb_disarm_fams2_for_vrr(owner) && rdna4dcn::bind(owner) == 0u) {
			rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
			if (txn.ok) {
				SecAudioHwCookie cookie { owner, out.otg };
				const rdna4modeset::Hw vrrHw = make_sec_vrr_hw(&cookie);
				if (out.isDp && out.auxValid) {
					const uint8_t auxIdx = static_cast<uint8_t>(out.aux);
					rdna4dcn::ScopedAuxExclusive auxTxn(auxIdx);
					if (auxTxn.held()) {
						rdna4dcn::ddc_aux_set_modeset_active(auxIdx, true);
						(void)rdna4dcn::vrrApply(this, fVrr, vrrHw, out, activeTiming,
						                         /*publishAgdc=*/false);
						rdna4dcn::ddc_aux_set_modeset_active(auxIdx, false);
					}
				} else {
					(void)rdna4dcn::vrrApply(this, fVrr, vrrHw, out, activeTiming,
					                         /*publishAgdc=*/false);
				}
			}
		}
	} else if (fVrr.active) {
		const uint32_t nomVTotal = activeTiming.height + activeTiming.vBlank;
		if (rdna4dcn::bind(owner) == 0u) {
			rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
			if (txn.ok) {
				SecAudioHwCookie cookie { owner, out.otg };
				const rdna4modeset::Hw vrrHw = make_sec_vrr_hw(&cookie);
				rdna4dcn::vrrTeardown(this, fVrr, vrrHw, out, nomVTotal, "vrr-standby",
				                      /*publishAgdc=*/false);
			} else {
				rdna4modeset::Hw noHw {};
				rdna4aux::ActiveOutput noOut {};
				rdna4dcn::vrrTeardown(this, fVrr, noHw, noOut, nomVTotal, "vrr-standby",
				                      /*publishAgdc=*/false);
			}
		} else {
			rdna4modeset::Hw noHw {};
			rdna4aux::ActiveOutput noOut {};
			rdna4dcn::vrrTeardown(this, fVrr, noHw, noOut, nomVTotal, "vrr-standby",
			                      /*publishAgdc=*/false);
		}
	}
	notifyVrrInactive = rdna4vrr::secondaryVrrNeedsFams2Rearm(vrrWasActive, /*disarmTried=*/wantArm, fVrr.active,
	                                                        rdna4dcn::vrrActivePipeMask());
	if (fb) {
		rdna4dcn::vrrPublishProperties(fb, fVrr, /*publishAgdc=*/false);
	}
	liveActive = fVrr.active;
	liveCaps = fVrr.caps;
	IOLockUnlock(fVrrLock);

	IOLockLock(gNubLock);
	if (nub_owned_locked(this, nullptr)) {
		fVrrActiveSnap = liveActive;
		fVrrCapsSnap = liveCaps;
	}
	IOLockUnlock(gNubLock);

	if (notifyVrrInactive) {
		garnet_primary_fb_notify_vrr_inactive(owner);
	}
	if (fb) fb->release();
	owner->release();
}

void GarnetDisplayNub::teardownSecondaryVrr(const char *reason, bool touchHw) {
	if (!gNubLock || !fVrrLock) return;

	GarnetDriver *owner = nullptr;
	GarnetDriver *notifyOwner = nullptr;
	IOService *fb = nullptr;
	rdna4aux::ActiveOutput out {};
	uint32_t nomVTotal = 0u;

	IOLockLock(gNubLock);
	out = buildActiveOutputLocked();
	nomVTotal = fVTotal;
	if (fOwner) {
		notifyOwner = fOwner;
		notifyOwner->retain();
		if (touchHw && !garnet_primary_fb_transitions_blocked()) {
			owner = fOwner;
			owner->retain();
		}
	}
	if (fFb) {
		fb = fFb;
		fb->retain();
	}
	IOLockUnlock(gNubLock);

	bool wasActive = false;
	IOLockLock(fVrrLock);
	wasActive = fVrr.active;
	if (touchHw && owner && fVrr.active && out.found && rdna4dcn::bind(owner) == 0u) {
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay, getRegistryEntryID());
		if (txn.ok) {
			SecAudioHwCookie cookie { owner, out.otg };
			const rdna4modeset::Hw vrrHw = make_sec_vrr_hw(&cookie);
			rdna4dcn::vrrTeardown(this, fVrr, vrrHw, out, nomVTotal, reason, /*publishAgdc=*/false);
		} else {
			rdna4modeset::Hw noHw {};
			rdna4aux::ActiveOutput noOut {};
			rdna4dcn::vrrTeardown(this, fVrr, noHw, noOut, nomVTotal, reason, /*publishAgdc=*/false);
		}
	} else {
		rdna4modeset::Hw noHw {};
		rdna4aux::ActiveOutput noOut {};
		rdna4dcn::vrrTeardown(this, fVrr, noHw, noOut, nomVTotal, reason, /*publishAgdc=*/false);
	}
	if (fb) {
		rdna4dcn::vrrPublishProperties(fb, fVrr, /*publishAgdc=*/false);
	}
	IOLockUnlock(fVrrLock);

	IOLockLock(gNubLock);
	if (nub_owned_locked(this, nullptr)) {
		fVrrActiveSnap = false;
	}
	IOLockUnlock(gNubLock);

	if (wasActive && notifyOwner && !rdna4dcn::vrrAnyPipeActive() &&
	    !garnet_primary_fb_transitions_blocked()) {
		garnet_primary_fb_notify_vrr_inactive(notifyOwner);
	}
	if (fb) fb->release();
	if (owner) owner->release();
	if (notifyOwner) notifyOwner->release();
}

IOReturn GarnetDisplayNub::handleDdcRequest(const GarnetDispDdcReq *req) {
	if (!req || req->abi != GARNET_DISP_DDC_ABI || !gNubLock) return kIOReturnBadArgument;

	switch (req->op) {
	case GARNET_DISP_DDC_OP_ATTACH_FB: {
		IOService *fb = static_cast<IOService *>(req->obj);
		if (!fb) return kIOReturnBadArgument;
		IOService *oldFb = nullptr;
		uint32_t curTransform = 0u;
		IOLockLock(gNubLock);
		if (!nub_owned_locked(this, nullptr) ||
		    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) {
			IOLockUnlock(gNubLock);
			return kIOReturnNotReady;
		}
		if (fFb != fb) {
			oldFb = fFb;
			fFb = fb;
			fFb->retain();
		}
		curTransform = fTransform;
		IOLockUnlock(gNubLock);
		if (oldFb) oldFb->release();
		syncDdcAfterOnline(fb, /*forceAttach=*/false);
		mirrorAudioPropertiesToFb(fb);
		mirrorVrrPropertiesToFb(fb);
		publishTransformProperties(fb, curTransform);
		return kIOReturnSuccess;
	}

	case GARNET_DISP_DDC_OP_DETACH_FB: {
		IOService *fb = static_cast<IOService *>(req->obj);
		IOService *dropFb = nullptr;
		uint32_t slotIdx = 0u;
		bool wasDdc = false;
		IOLockLock(gNubLock);
		slotIdx = fSlotIndex;
		if (!fb || fFb == fb) {
			dropFb = fFb;
			fFb = nullptr;
			wasDdc = fDdcAttached;
			fDdcAttached = false;
			fDdcBusKey = {};
		}
		IOLockUnlock(gNubLock);
		if (wasDdc && slotIdx < rdna4ddc::kMaxHeads) {
			if (garnet_primary_fb_transitions_blocked()) {
				garnet_ddc_on_s3_suspend(slotIdx);
			} else {
				garnet_ddc_detach_display(slotIdx);
			}
		}
		if (dropFb) {
			rdna4dcn::audioCancelPropertyNotify(dropFb);
			dropFb->release();
		}
		return kIOReturnSuccess;
	}

	case GARNET_DISP_DDC_OP_I2C_REQ: {
		auto *i2cReq = static_cast<IOI2CRequest *>(req->obj);
		if (!i2cReq) return kIOReturnBadArgument;
		if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u) return kIOReturnNotReady;
		const uint32_t slotIdx = fSlotIndex;
		if (slotIdx == 0u || slotIdx >= rdna4ddc::kMaxHeads) return kIOReturnUnsupported;
		return garnet_ddc_do_i2c_request(slotIdx, i2cReq);
	}

	default:
		return kIOReturnUnsupported;
	}
}

IOReturn GarnetDisplayNub::message(UInt32 type, IOService *provider, void *argument) {
	if (type != kGarnetAudioSetRateMessage) {
		return super::message(type, provider, argument);
	}
	if (!provider || !provider->getProperty("Garnet,HDAVersion")) {
		return kIOReturnNotPrivileged;
	}
	const auto *req = static_cast<const GarnetAudioRateRequest *>(argument);
	if (!req || req->magic != kGarnetAudioRateMagic ||
	    req->version != kGarnetAudioRateVersion || !gNubLock || !fAudioLock) {
		return kIOReturnBadArgument;
	}
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return kIOReturnNotReady;
	}

	rdna4aux::ActiveOutput out {};
	IOLockLock(gNubLock);
	if (nub_owned_locked(this, nullptr) && fSnapValid) {
		out = buildActiveOutputLocked();
	}
	IOLockUnlock(gNubLock);
	if (!out.found) return kIOReturnNotReady;

	const uint32_t activeEp = rdna4audio::selectEndpointForOutput(out);
	if (req->endpoint != 0xFFFFFFFFu && req->endpoint != activeEp) {
		return kIOReturnBadArgument;
	}

	rdna4audio::AudioConfig cfg {};
	bool validCaps = false;
	IOLockLock(fAudioLock);
	const uint8_t rateBit = rdna4audio::rateBitForHz(req->sample_rate_hz);
	if (fAudio.gateEnabled && fAudio.caps.audioSupported &&
	    rateBit != 0u && (fAudio.caps.lpcmRateMask & rateBit) != 0u &&
	    req->channels >= 2u && req->channels <= fAudio.caps.maxChannels &&
	    (req->channels & 1u) == 0u) {
		cfg.sampleRateHz = req->sample_rate_hz;
		cfg.channels = static_cast<uint8_t>(req->channels);
		cfg.bitsPerSample = 16u;
		cfg.speakerAlloc = fAudio.caps.speakerAlloc ? fAudio.caps.speakerAlloc : 0x01u;
		cfg.endpoint = activeEp;
		validCaps = true;
	}
	IOLockUnlock(fAudioLock);

	if (!validCaps) return kIOReturnUnsupported;

	bool applied = false;
	syncSecondaryAudio(&cfg, &applied);
	if (applied) {
		IOLockLock(fAudioLock);
		rdna4audio::AudioRateCache cache {};
		if (rdna4audio::recordAudioRateRequest(cache, req->sample_rate_hz,
		                                       req->channels, req->endpoint)) {
			fAudio.requestedValid    = cache.valid;
			fAudio.requestedRateHz   = cache.requestedRateHz;
			fAudio.requestedChannels = cache.requestedChannels;
			fAudio.requestedEndpoint = cache.requestedEndpoint;
		}
		IOLockUnlock(fAudioLock);
	}
	return applied ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn GarnetDisplayNub::callPlatformFunction(const OSSymbol *functionName,
                                                bool waitForFunction,
                                                void *param1,
                                                void *param2,
                                                void *param3,
                                                void *param4) {
	if (functionName) {
		const char *name = functionName->getCStringNoCopy();
		// Fast-path cursor state/image updates first (highest-frequency platform function).
		if (name && strcmp(name, GARNET_DISP_FN_CURSOR) == 0) {
			return handleCursorRequest(static_cast<GarnetDispCursorReq *>(param1));
		}
		if (name && strcmp(name, GARNET_DISP_FN_SYMBOL) == 0) {
			if (!param1) return kIOReturnBadArgument;
			*static_cast<const GarnetDispOps **>(param1) = &kDispOps;
			return kIOReturnSuccess;
		}
		if (name && strcmp(name, GARNET_DISP_FN_STATE) == 0) {
			if (!param1 || !gNubLock) return kIOReturnBadArgument;
			auto *out = static_cast<GarnetDispState *>(param1);
			bzero(out, sizeof(*out));
			out->abi = GARNET_DISP_STATE_ABI;
			IOLockLock(gNubLock);
			const bool owned = nub_owned_locked(this, nullptr);
			if (owned) {
				const bool liveOnline = fSnapValid &&
				                        __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) == 0u;
				out->online = liveOnline ? 1u : 0u;
				out->generation = fGeneration;
				out->offlineAperPhys = fOfflineAperPhys;
				out->offlineAperLen = fOfflineAperLen;
				if (liveOnline) {
					out->snap = fSnap;
				} else {
					out->snap.index = fSlotIndex;
				}
			}
			IOLockUnlock(gNubLock);
			return owned ? kIOReturnSuccess : kIOReturnNotAttached;
		}
		if (name && strcmp(name, GARNET_DISP_FN_GAMMA) == 0) {
			return handleGammaRequest(static_cast<const GarnetDispGammaReq *>(param1));
		}
		if (name && strcmp(name, GARNET_DISP_FN_IRQ) == 0) {
			return handleIrqRequest(static_cast<const GarnetDispIrqReg *>(param1));
		}
		if (name && strcmp(name, GARNET_DISP_FN_VBL_IRQ) == 0) {
			return handleVblIrqRequest(static_cast<const GarnetDispIrqReg *>(param1));
		}
		if (name && strcmp(name, GARNET_DISP_FN_MODES) == 0) {
			return handleModeRequest(static_cast<GarnetDispModeReq *>(param1));
		}
		if (name && strcmp(name, GARNET_DISP_FN_DDC) == 0) {
			return handleDdcRequest(static_cast<const GarnetDispDdcReq *>(param1));
		}
	}
	return super::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

void GarnetDisplayNub::free(void) {
	teardownVbl(/*destroyWorkLoop=*/true);
	teardownCursorSlot();
	if (fCursorLock) {
		IOLockFree(fCursorLock);
		fCursorLock = nullptr;
	}
	if (fVblLock) {
		IOLockFree(fVblLock);
		fVblLock = nullptr;
	}
	rdna4dcn::audioCancelPropertyNotify(this);
	if (fFb) {
		rdna4dcn::audioCancelPropertyNotify(fFb);
		fFb->release();
		fFb = nullptr;
	}
	if (fAudioLock) {
		IOLockFree(fAudioLock);
		fAudioLock = nullptr;
	}
	if (fVrrLock) {
		IOLockFree(fVrrLock);
		fVrrLock = nullptr;
	}
	if (fModes) {
		IOFree(fModes, sizeof(rdna4fbprimary::ModeTable));
		fModes = nullptr;
	}
	if (fIrqTarget) {
		fIrqTarget->release();
		fIrqTarget = nullptr;
	}
	fIrqProc = nullptr;
	fIrqRef = nullptr;
	if (fPmInited) {
		PMstop();
		fPmInited = false;
	}
	if (fOwner) {
		if (fHasOfflineBacking && fOwner->bringupContext()) {
			amdgpu::n1c_vram_free_excl(*fOwner->bringupContext(), fOfflineBacking);
			fOfflineBacking = amdgpu::VRAMAllocation {};
			fHasOfflineBacking = false;
		}
		fOwner->release();
		fOwner = nullptr;
	}
	super::free();
}

int GarnetDisplayNub::opSnapshot(void *nub, struct GarnetDispSnap *out) {
	if (!nub || !out || !gNubLock) return -1;
	IOLockLock(gNubLock);
	uint32_t idx = 0u;
	if (!nub_owned_locked(nub, &idx)) {
		IOLockUnlock(gNubLock);
		return -1;
	}
	GarnetDisplayNub *self = gNubs[idx - 1u];
	if (!self || !self->fSnapValid || self->fSnap.index != idx) {
		IOLockUnlock(gNubLock);
		return -1;
	}
	*out = self->fSnap;
	IOLockUnlock(gNubLock);
	return (garnetdisp_snap_valid_dynamic(out) == GARNET_DSV_OK) ? 0 : -1;
}

int GarnetDisplayNub::opPower(void *nub, uint32_t state) {
	if (!nub || !gNubLock) return 0;
	if (garnet_primary_fb_transitions_blocked()) return 0;
	GarnetDriver *owner = nullptr;
	GarnetDisplayNub *self = nullptr;
	uint32_t idx = 0u;
	bool online = false;
	bool isDp = false;
	uint8_t auxInst = 0u;
	IOLockLock(gNubLock);
	if (nub_owned_locked(nub, &idx)) {
		GarnetDisplayNub *cand = gNubs[idx - 1u];
		if (cand && __atomic_load_n(&cand->fStopping, __ATOMIC_ACQUIRE) == 0u &&
		    cand->fSnapValid && cand->fOwner && !cand->fOwner->isDriverStopping()) {
			online = true;
			isDp = cand->fIsDp;
			auxInst = cand->fAuxInst;
			self = cand;
			self->retain();
			owner = cand->fOwner;
			owner->retain();
		}
	}
	IOLockUnlock(gNubLock);
	if (!online || !owner || !self || idx == 0u) {
		if (self) self->release();
		if (owner) owner->release();
		return 0;
	}

	const bool powerOn = (state >= 2u);
	if (!powerOn) {
		self->suspendCursorForDpms();
		if (idx < garnet::dcn::hdcp_hw::kMaxHeads) {
			garnet::dcn::sharedDisplayHdcpController().onDpmsBlank(idx);
			self->publishHdcpStateProperties(nullptr);
		}
		if (isDp) rdna4dcn::ddc_aux_set_dpms_blanked(auxInst, true);
		if (idx < rdna4ddc::kMaxHeads) garnet_ddc_on_dpms(idx, true);
		self->teardownSecondaryVrr("dpms-off", /*touchHw=*/true);
		self->teardownSecondaryAudio("dpms-off", /*touchHw=*/true);
	}
	const bool ok = rdna4dcn::setSecondaryPlanePower(owner, idx, powerOn);
	if (powerOn && ok) {
		if (isDp) rdna4dcn::ddc_aux_set_dpms_blanked(auxInst, false);
		if (idx < rdna4ddc::kMaxHeads) garnet_ddc_on_dpms(idx, false);
		if (idx < garnet::dcn::hdcp_hw::kMaxHeads) {
			garnet::dcn::sharedDisplayHdcpController().onDpmsWake(idx);
			self->publishHdcpStateProperties(nullptr);
		}
		self->syncSecondaryAudio();
		self->syncSecondaryVrr();
		self->restoreCursorAfterDpms();
	}
	self->release();
	owner->release();
	return ok ? 0 : -1;
}

void GarnetDisplayNub::opTrace(uint32_t ev, uint64_t a, uint64_t b) {
	NUBLOG("trace ev=%u a=%#llx b=%llu",
	       ev, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
}

bool GarnetDisplayNub::createSlotLockedUnlocked(GarnetDriver *owner, uint32_t index) {
	if (!owner || !owner->pci() || index < 1u || index > GARNET_DISP_INDEX_MAX) return false;
	ensure_nub_lock();
	if (!gNubLock) return false;

	IOLockLock(gNubLock);
	const bool exists = (gNubs[index - 1u] != nullptr);
	IOLockUnlock(gNubLock);
	if (exists) return true;

	GarnetDisplayNub *nub = OSTypeAlloc(GarnetDisplayNub);
	if (!nub) return false;
	if (!nub->init()) {
		nub->release();
		return false;
	}

	owner->retain();
	nub->fOwner = owner;
	nub->fSlotIndex = index;
	nub->fSnapValid = false;
	nub->fGeneration = 1ull;
	ensure_vbl_lookup_lock();
	nub->fVblLock = IOLockAlloc();
	nub->fAudioLock = IOLockAlloc();
	nub->fVrrLock = IOLockAlloc();
	nub->fCursorLock = IOLockAlloc();
	nub->fAudio.gateEnabled = audio_boot_arg_enabled();
	nub->fVrrGateSnap = vrr_boot_arg_enabled();
	nub->fVrrForceArmSnap = vrr_boot_arg_force_arm();
	nub->fVrr.gateEnabled = nub->fVrrGateSnap;
	nub->fVrr.forceArm = nub->fVrrForceArmSnap;
	nub->fRotateAllowed = rotate_boot_arg_enabled();
	if (!nub->fVblLock || !nub->fAudioLock || !nub->fVrrLock || !nub->fCursorLock) {
		nub->release();
		return false;
	}
	(void)nub->initCursorSlot();

	// Allocate a tiny 64 KiB zeroed offline BAR0 backing so GarnetFramebuffer::getApertureRange()
	// always returns a valid IODeviceMemory while the persistent connector slot is unplugged.
	if (auto *ctx = owner->bringupContext();
	    ctx && owner->hasVerifiedBar0() && owner->bar0Phys != 0ull &&
	    owner->bar0Phys <= UINT64_MAX - owner->bar0Limit) {
		constexpr uint64_t kOfflineBytes = rdna4secplane::kBufferAlignBytes;
		uint64_t off = 0ull;
		if (amdgpu::n1c_vram_alloc_excl(*ctx, kOfflineBytes, kOfflineBytes, &nub->fOfflineBacking)) {
			if (rdna4secplane::mc_to_bar0_off(ctx->gmc.vram_start, nub->fOfflineBacking.gpu_va,
			                                  kOfflineBytes, owner->bar0Limit, &off)) {
				const uint8_t zeros[256] {};
				for (uint64_t pos = 0ull; pos < kOfflineBytes; pos += sizeof(zeros)) {
					(void)owner->vramWrite(off + pos, zeros, sizeof(zeros));
				}
				nub->fHasOfflineBacking = true;
				nub->fOfflineAperPhys = owner->bar0Phys + off;
				nub->fOfflineAperLen = kOfflineBytes;
			} else {
				amdgpu::n1c_vram_free_excl(*ctx, nub->fOfflineBacking);
				nub->fOfflineBacking = amdgpu::VRAMAllocation {};
			}
		}
	}

	IOPCIDevice *pci = owner->pci();
	const uint64_t depId = pci->getRegistryEntryID()
	                           ? pci->getRegistryEntryID()
	                           : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(pci));

	nub->setProperty(GARNET_DISP_INDEX_KEY, index, 32);
	nub->setProperty("IOFBDependentID", depId, 64);
	nub->setProperty("IOFBDependentIndex", static_cast<uint64_t>(index), 32);
	nub->setProperty("Garnet,Online", kOSBooleanFalse);

	if (!nub->attach(pci)) {
		NUBLOG("slot index=%u attach to IOPCIDevice failed", index);
		nub->release();
		return false;
	}

	nub->PMinit();
	nub->fPmInited = true;
	// When ACPI S3 is enabled (default ON unless garnet-s3=0), parent secondary display
	// nubs under GarnetDriver so all GarnetFramebuffers power down before
	// GarnetDriver::setPowerState(0) and wake after GarnetDriver::setPowerState(1).
	if (!owner->registerFramebufferPowerChild(nub)) {
		pci->joinPMtree(nub);
	}
	(void)nub->registerPowerDriver(nub, gNubPowerStates, 2);
	(void)nub->changePowerStateTo(1ul);

	IOLockLock(gNubLock);
	if (gNubs[index - 1u] != nullptr) {
		IOLockUnlock(gNubLock);
		nub->detach(pci);
		nub->release();
		return true;
	}
	gNubs[index - 1u] = nub;
	recount_published_locked();
	IOLockUnlock(gNubLock);

	if (gVblLookupLock) {
		IOLockLock(gVblLookupLock);
		gVblNubs[index - 1u] = nub;
		IOLockUnlock(gVblLookupLock);
	}

	nub->registerService();
	NUBLOG("persistent slot created index=%u depIdx=%u offlineAper=%#llx+%llu",
	       index, index, static_cast<unsigned long long>(nub->fOfflineAperPhys),
	       static_cast<unsigned long long>(nub->fOfflineAperLen));
	return true;
}

uint32_t GarnetDisplayNub::ensureSlots(GarnetDriver *owner, uint32_t count) {
	if (!owner || !owner->pci()) return 0u;
	if (count > GARNET_DISP_INDEX_MAX) count = GARNET_DISP_INDEX_MAX;
	uint32_t created = 0u;
	for (uint32_t idx = 1u; idx <= count; ++idx) {
		if (createSlotLockedUnlocked(owner, idx)) {
			++created;
		}
	}
	const uint32_t cap = 1u + created;
	const uint32_t prevCap = __atomic_load_n(&gSlotCapacity, __ATOMIC_ACQUIRE);
	if (cap > prevCap) {
		__atomic_store_n(&gSlotCapacity, cap, __ATOMIC_RELEASE);
	}
	return created;
}

bool GarnetDisplayNub::publishDynamic(GarnetDriver *owner,
                                      const GarnetDispSnap &snap,
                                      uint32_t hTotal,
                                      uint32_t vTotal,
                                      bool isDp,
                                      const rdna4dcn::SecondarySlotLinkInfo *linkInfoArg) {
	if (!owner || !owner->pci()) return false;
	const uint32_t sv = garnetdisp_snap_valid_dynamic(&snap);
	if (sv != GARNET_DSV_OK) {
		NUBLOG("publish refused: snapshot invalid (code=%u index=%u)", sv, snap.index);
		return false;
	}

	if (!createSlotLockedUnlocked(owner, snap.index)) {
		return false;
	}
	const uint32_t neededCap = 1u + snap.index;
	if (neededCap > __atomic_load_n(&gSlotCapacity, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&gSlotCapacity, neededCap, __ATOMIC_RELEASE);
	}

	rdna4dcn::SecondarySlotLinkInfo queriedLinkInfo {};
	const rdna4dcn::SecondarySlotLinkInfo *effectiveLinkInfo = linkInfoArg;
	if (!effectiveLinkInfo && rdna4dcn::querySecondarySlotLinkInfo(snap.index, &queriedLinkInfo)) {
		effectiveLinkInfo = &queriedLinkInfo;
	}

	const bool allowDualDsc = !isDp && rdna4dcn::secondaryCanUseDualDsc(snap.index);
	GarnetDisplayNub *nub = nullptr;
	IOLockLock(gNubLock);
	nub = gNubs[snap.index - 1u];
	if (!nub || __atomic_load_n(&nub->fStopping, __ATOMIC_ACQUIRE) != 0u) {
		IOLockUnlock(gNubLock);
		return false;
	}
	nub->retain();
	nub->fSnap = snap;
	nub->fHTotal = hTotal;
	nub->fVTotal = vTotal;
	nub->fIsDp = isDp;
	nub->fSnapValid = true;
	nub->rebuildModesLocked(effectiveLinkInfo, allowDualDsc);
	const uint8_t pubCtaMaxLum = nub->fCtaCaps.maxLum;
	const bool pubHdrActive = nub->fHdrActive;
	const uint32_t pubMetaMaxLum = nub->fHdrMetaValid ? nub->fHdrMeta.maxLuminance : 0u;
	++nub->fGeneration;
	nub->setProperty("Garnet,DisplayTransport", isDp ? "DP" : "HDMI");
	nub->setProperty("Garnet,DisplayOTG", snap.otg, 32);
	nub->setProperty("Garnet,Online", kOSBooleanTrue);
	recount_published_locked();
	IOLockUnlock(gNubLock);

	if (snap.index > 0u && snap.index < rdna4ddc::kMaxHeads) {
		rdna4dcn::hdrRefWhiteNoteHeadState(snap.index, true, pubHdrActive, pubMetaMaxLum, pubCtaMaxLum);
		GarnetDisplayNub::publishHdrRefWhite(snap.index, rdna4dcn::hdrRefWhiteEffectiveNits(snap.index));
	}

	NUBLOG("online index=%u otg=%u %ux%u pitch=%u %s gen=%llu",
	       snap.index, snap.otg, snap.w, snap.h, snap.pitchBytes, isDp ? "DP" : "HDMI",
	       static_cast<unsigned long long>(nub->fGeneration));
	nub->syncCursorTopologyFromSlot(snap.index, true);
	(void)nub->initCursorSlot();
	nub->updateVblOnlineState(true, snap.otg, vbl_period_us_from_timing(snap.pixHz, hTotal, vTotal));
	nub->syncDdcAfterOnline(nullptr, /*forceAttach=*/false);
	nub->syncSecondaryAudio();
	nub->syncSecondaryVrr();
	nub->syncSecondaryHdcpBinding(true);
	nub->publishTransformProperties(nullptr, 0u);
	nub->reprogramCursorAfterModeset();
	nub->dispatchConnectChange();
	nub->release();
	return true;
}

bool GarnetDisplayNub::quiesce(uint32_t index, bool notifyOs, bool deferConnectNotify) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return false;
	GarnetDisplayNub *audioNub = nullptr;
	IOLockLock(gNubLock);
	audioNub = gNubs[index - 1u];
	if (audioNub) audioNub->retain();
	IOLockUnlock(gNubLock);
	if (audioNub) {
		const bool touch = !garnet_primary_fb_transitions_blocked();
		audioNub->suspendCursorForQuiesce(touch);
		audioNub->teardownSecondaryVrr(notifyOs ? "hpd-unplug" : "s3-sleep", /*touchHw=*/touch);
		audioNub->teardownSecondaryAudio(notifyOs ? "hpd-unplug" : "s3-sleep", /*touchHw=*/touch);
		audioNub->release();
	}

	GarnetDisplayNub *nub = nullptr;
	bool wasOnline = false;
	bool doNotify = false;
	bool wasDdc = false;
	IOLockLock(gNubLock);
	nub = gNubs[index - 1u];
	if (nub) {
		wasOnline = nub->fSnapValid;
		wasDdc = nub->fDdcAttached;
		nub->fSnapValid = false;
		nub->fFullEdidLen = 0u;
		nub->fTransform = 0u;
		__atomic_store_n(&nub->fCursorTransform, 0u, __ATOMIC_RELEASE);
		nub->fVrrModeEnabled = false;
		nub->fVrrActiveSnap = false;
		nub->fHdrMetaValid = false;
		nub->fHdrRequested = false;
		nub->fHdrMeta = rdna4modeset::defaultBt2020HdrMeta();
		nub->fHdrRefWhiteNits = rdna4dcn::hdrRefWhiteEffectiveNits(index);
		++nub->fGeneration;
		nub->setProperty("Garnet,Online", kOSBooleanFalse);
		nub->removeProperty("Garnet,DisplayOTG");
		recount_published_locked();
		doNotify = wasOnline && notifyOs && __atomic_load_n(&nub->fStopping, __ATOMIC_ACQUIRE) == 0u;
		nub->retain();
	}
	IOLockUnlock(gNubLock);

	if (index < garnet::dcn::hdcp_hw::kMaxHeads) {
		if (notifyOs) {
			garnet::dcn::sharedDisplayHdcpController().onHpdUnplug(index);
		} else {
			garnet::dcn::sharedDisplayHdcpController().onDpmsBlank(index);
		}
		if (nub) nub->publishHdcpStateProperties(nullptr);
	}
	if (index > 0u && index < rdna4ddc::kMaxHeads) {
		rdna4dcn::hdrRefWhiteNoteHeadState(index, false, false, 0u, 0u);
	}

	if (wasDdc && index < rdna4ddc::kMaxHeads) {
		if (notifyOs) {
			garnet_ddc_on_hpd(index, false, nullptr);
		} else {
			garnet_ddc_on_s3_suspend(index);
		}
	}
	if (wasOnline) {
		NUBLOG("offline index=%u (notify=%u)", index, notifyOs ? 1u : 0u);
	}
	if (nub) {
		nub->updateVblOnlineState(false, 0xFFFFFFFFu, rdna4vbl::kOfflineVblDrainPeriodUs,
		                          /*allowOfflineDrain=*/doNotify);
		if (doNotify && !deferConnectNotify) {
			nub->dispatchConnectChange();
		}
		nub->release();
	}
	return doNotify && deferConnectNotify;
}

void GarnetDisplayNub::notifyConnectChange(uint32_t index) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return;
	GarnetDisplayNub *nub = nullptr;
	IOLockLock(gNubLock);
	nub = gNubs[index - 1u];
	if (nub && __atomic_load_n(&nub->fStopping, __ATOMIC_ACQUIRE) == 0u) {
		nub->retain();
	} else {
		nub = nullptr;
	}
	IOLockUnlock(gNubLock);
	if (nub) {
		nub->dispatchConnectChange();
		nub->release();
	}
}

void GarnetDisplayNub::quiesceAllForShutdown() {
	if (!gNubLock) return;
	GarnetDisplayNub *nubs[GARNET_DISP_INDEX_MAX] {};
	OSObject *dropTargets[GARNET_DISP_INDEX_MAX] {};
	bool ddcQuiesce[GARNET_DISP_INDEX_MAX] {};
	IOLockLock(gNubLock);
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		GarnetDisplayNub *nub = gNubs[i];
		if (!nub) continue;
		__atomic_store_n(&nub->fStopping, 1u, __ATOMIC_SEQ_CST);
		__atomic_store_n(&nub->fCursorOnline, 0u, __ATOMIC_RELEASE);
		ddcQuiesce[i] = nub->fDdcAttached;
		nub->fSnapValid = false;
		nub->fIrqEnabled = false;
		nub->fIrqPending = false;
		nub->fIrqProc = nullptr;
		dropTargets[i] = nub->fIrqTarget;
		nub->fIrqTarget = nullptr;
		nub->fIrqRef = nullptr;
		nub->setProperty("Garnet,Online", kOSBooleanFalse);
		nub->retain();
		nubs[i] = nub;
	}
	recount_published_locked();
	IOLockUnlock(gNubLock);
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		if (dropTargets[i]) dropTargets[i]->release();
		const uint32_t slotIdx = i + 1u;
		if (slotIdx < garnet::dcn::hdcp_hw::kMaxHeads) {
			garnet::dcn::sharedDisplayHdcpController().unbindHead(slotIdx);
		}
		if (ddcQuiesce[i] && slotIdx < rdna4ddc::kMaxHeads) {
			garnet_ddc_on_s3_suspend(slotIdx);
		}
		if (nubs[i]) {
			nubs[i]->teardownVbl(/*destroyWorkLoop=*/true);
			nubs[i]->teardownSecondaryVrr("s5-shutdown", /*touchHw=*/false);
			nubs[i]->teardownSecondaryAudio("s5-shutdown", /*touchHw=*/false);
			nubs[i]->release();
		}
	}
}

void GarnetDisplayNub::withdraw(uint32_t index) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return;
	GarnetDisplayNub *nub = nullptr;
	OSObject *dropTarget = nullptr;
	bool wasDdc = false;
	IOLockLock(gNubLock);
	nub = gNubs[index - 1u];
	gNubs[index - 1u] = nullptr;
	if (nub) {
		__atomic_store_n(&nub->fStopping, 1u, __ATOMIC_SEQ_CST);
		__atomic_store_n(&nub->fCursorOnline, 0u, __ATOMIC_RELEASE);
		wasDdc = nub->fDdcAttached;
		nub->fDdcAttached = false;
		nub->fDdcBusKey = {};
		nub->fSnapValid = false;
		nub->fIrqEnabled = false;
		nub->fIrqPending = false;
		nub->fIrqProc = nullptr;
		dropTarget = nub->fIrqTarget;
		nub->fIrqTarget = nullptr;
		nub->fIrqRef = nullptr;
	}
	recount_published_locked();
	IOLockUnlock(gNubLock);

	if (gVblLookupLock) {
		IOLockLock(gVblLookupLock);
		gVblNubs[index - 1u] = nullptr;
		IOLockUnlock(gVblLookupLock);
	}
	if (dropTarget) dropTarget->release();
	if (!nub) return;
	nub->teardownVbl(/*destroyWorkLoop=*/true);
	const bool blocked = garnet_primary_fb_transitions_blocked();
	if (index < garnet::dcn::hdcp_hw::kMaxHeads) {
		garnet::dcn::sharedDisplayHdcpController().unbindHead(index);
	}
	if (wasDdc && index < rdna4ddc::kMaxHeads) {
		if (blocked) {
			garnet_ddc_on_s3_suspend(index);
		} else {
			garnet_ddc_detach_display(index);
		}
	}
	nub->teardownSecondaryVrr("stop", /*touchHw=*/!blocked);
	nub->teardownSecondaryAudio("stop", /*touchHw=*/!blocked);
	rdna4dcn::audioCancelPropertyNotify(nub);
	// Never call terminate(kIOServiceSynchronous) or PMstop() here: synchronous
	// terminate on a PM-managed IOFramebuffer provider deadlocks IOPMrootDomain
	// / PMHaltWorker during shutdown or sleep. free() balances PMstop() cleanly.
	nub->release();
	NUBLOG("withdrew index=%u", index);
}

void GarnetDisplayNub::shutdownAll() {
	for (uint32_t idx = 1u; idx <= GARNET_DISP_INDEX_MAX; ++idx) {
		withdraw(idx);
	}
	__atomic_store_n(&gSlotCapacity, 1u, __ATOMIC_RELEASE);
}

bool GarnetDisplayNub::anyPublished() {
	return __atomic_load_n(&gPublishedCount, __ATOMIC_ACQUIRE) != 0u;
}

uint32_t GarnetDisplayNub::publishedCount() {
	return __atomic_load_n(&gPublishedCount, __ATOMIC_ACQUIRE);
}

uint32_t GarnetDisplayNub::slotCapacity() {
	return __atomic_load_n(&gSlotCapacity, __ATOMIC_ACQUIRE);
}

bool GarnetDisplayNub::onlineForIndex(uint32_t index) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return false;
	IOLockLock(gNubLock);
	const GarnetDisplayNub *nub = gNubs[index - 1u];
	const bool online = nub && nub->fSnapValid &&
	                    __atomic_load_n(&nub->fStopping, __ATOMIC_ACQUIRE) == 0u;
	IOLockUnlock(gNubLock);
	return online;
}

IOService *GarnetDisplayNub::framebufferOf(uint32_t index, bool requireOnline) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return nullptr;

	GarnetDisplayNub *nub = nullptr;
	bool snapValid = false;
	uint32_t snapIndex = 0u;
	IOLockLock(gNubLock);
	nub = gNubs[index - 1u];
	if (nub) {
		nub->retain();
		snapValid = nub->fSnapValid;
		snapIndex = nub->fSnapValid ? nub->fSnap.index : nub->fSlotIndex;
	}
	IOLockUnlock(gNubLock);
	if (!nub) return nullptr;

	const bool opsOk = (garnetdisp_ops_check_for(&kDispOps, index) == GARNET_DOV_OK);
	const bool indexOk = (snapIndex == index);

	IOService *foundFb = nullptr;
	uint32_t fbChildren = 0u;
	bool classOk = false;
	if (OSIterator *it = nub->getChildIterator(gIOServicePlane)) {
		while (OSObject *obj = it->getNextObject()) {
			IOService *child = OSDynamicCast(IOService, obj);
			if (!child) continue;
			++fbChildren;
			const OSMetaClass *mc = child->getMetaClass();
			const char *cname = mc ? mc->getClassName() : nullptr;
			if (!foundFb && cname && strcmp(cname, "GarnetFramebuffer") == 0) {
				classOk = true;
				foundFb = child;
				foundFb->retain();
			}
		}
		it->release();
	}

	const rdna4edid::FbVerdict v = rdna4edid::framebuffer_verdict(
	    /*ownNub=*/true, opsOk, !requireOnline || indexOk,
	    !requireOnline || snapValid, fbChildren, classOk);
	if (v != rdna4edid::kFbOk || !foundFb) {
		if (foundFb) foundFb->release();
		nub->release();
		return nullptr;
	}
	nub->release();
	return foundFb;
}

bool GarnetDisplayNub::activeRegionForIndex(uint32_t index,
                                            uint64_t *w,
                                            uint64_t *h,
                                            uint64_t *stride,
                                            uint64_t *bytes) {
	if (!w || !h || !stride || !bytes || index < 1u || index > GARNET_DISP_INDEX_MAX) return false;
	rdna4dcn::SecondaryPlaneInfo info {};
	if (!rdna4dcn::querySecondaryPlane(index, &info) || !info.active) return false;
	*w = info.width;
	*h = info.height;
	*stride = info.pitchBytes;
	*bytes = info.frameBytes;
	return true;
}

bool GarnetDisplayNub::displayGeometryForIndex(uint32_t index,
                                               uint32_t *wOut,
                                               uint32_t *hOut,
                                               uint64_t *pixHzOut,
                                               uint32_t *hTotalOut,
                                               uint32_t *vTotalOut) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return false;
	IOLockLock(gNubLock);
	const GarnetDisplayNub *nub = gNubs[index - 1u];
	if (!nub || !nub->fSnapValid ||
	    __atomic_load_n(&nub->fStopping, __ATOMIC_ACQUIRE) != 0u ||
	    nub->fSnap.w == 0u || nub->fSnap.h == 0u) {
		IOLockUnlock(gNubLock);
		return false;
	}
	if (wOut) *wOut = nub->fSnap.w;
	if (hOut) *hOut = nub->fSnap.h;
	if (pixHzOut) *pixHzOut = nub->fSnap.pixHz;
	if (hTotalOut) *hTotalOut = nub->fHTotal;
	if (vTotalOut) *vTotalOut = nub->fVTotal;
	IOLockUnlock(gNubLock);
	return true;
}

bool GarnetDisplayNub::writeRegion(uint32_t index, uint64_t offset, const void *src, size_t len) {
	return rdna4dcn::writeSecondaryPlaneRegion(index, offset, src, len);
}

bool GarnetDisplayNub::timingForIndex(uint32_t index, uint32_t *otgOut, uint64_t *pixHzOut) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return false;
	IOLockLock(gNubLock);
	GarnetDisplayNub *nub = gNubs[index - 1u];
	if (!nub || !nub->fSnapValid) {
		IOLockUnlock(gNubLock);
		return false;
	}
	if (otgOut) *otgOut = nub->fSnap.otg;
	if (pixHzOut) *pixHzOut = nub->fSnap.pixHz;
	IOLockUnlock(gNubLock);
	return true;
}

void GarnetDisplayNub::publishHdrRefWhite(uint32_t index, uint32_t effNits) {
	if (index < 1u || index > GARNET_DISP_INDEX_MAX || !gNubLock) return;
	const uint32_t clamped = dcn41_hdr_refwhite_clamp(effNits);
	GarnetDisplayNub *nub = nullptr;
	IOLockLock(gNubLock);
	nub = gNubs[index - 1u];
	if (nub) {
		nub->fHdrRefWhiteNits = clamped;
		nub->retain();
	}
	IOLockUnlock(gNubLock);
	if (nub) {
		nub->setProperty("Garnet,HdrRefWhiteNits", static_cast<uint64_t>(clamped), 32u);
		nub->release();
	}
}

void GarnetDisplayNub::onAccelUnavailable(GarnetDriver *driver) {
	if (__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u || !gNubLock) return;
	const bool runtimeHung = amdgpu::n1c_hung();
	const bool runtimeDispDisarm = nub_disp_permanently_disarmed(runtimeHung);
	const bool runtimeDegrade = runtimeHung || runtimeDispDisarm;

	uint32_t dispIdx = 0u;
	bool isDp = false;
	IOLockLock(gNubLock);
	if (!nub_owned_locked(this, &dispIdx) || (driver && fOwner && fOwner != driver)) {
		IOLockUnlock(gNubLock);
		return;
	}
	isDp = fIsDp;
	IOLockUnlock(gNubLock);

	rdna4dcn::SecondarySlotLinkInfo queriedLinkInfo {};
	const bool haveLinkInfo = (dispIdx >= 1u) &&
	    rdna4dcn::querySecondarySlotLinkInfo(dispIdx, &queriedLinkInfo);
	const bool allowDualDsc = !isDp && (dispIdx >= 1u) &&
	    rdna4dcn::secondaryCanUseDualDsc(dispIdx);

	constexpr size_t kEdidBufBytes = rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize;
	uint8_t *edidCopy = runtimeDegrade ? static_cast<uint8_t *>(IOMalloc(kEdidBufBytes)) : nullptr;
	if (edidCopy) bzero(edidCopy, kEdidBufBytes);
	size_t edidLen = 0u;
	GarnetDriver *owner = nullptr;
	rdna4edidmodes::DetailedTiming curTiming {};
	bool needDepthDowngrade = false;
	bool shouldNotify = false;
	bool clearDdcHdr = false;

	IOLockLock(gNubLock);
	if (!nub_owned_locked(this, &dispIdx) ||
	    __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE) != 0u ||
	    (driver && fOwner && fOwner != driver)) {
		IOLockUnlock(gNubLock);
		if (edidCopy) IOFree(edidCopy, kEdidBufBytes);
		return;
	}
	syncDesktopMetalGateLocked();
	if (runtimeDegrade) {
		fAccelRuntimeDegraded = true;
	}
	const bool alreadyNotified = fAccelUnavailNotified;
	if (!alreadyNotified || (runtimeDegrade && (fCurrentDepth != 0 || fHdrActive))) {
		fAccelUnavailNotified = true;
		fAccelUnavailable = true;
		if (runtimeDegrade) {
			fHdrRequested = false;
			fHdrMetaValid = false;
			clearDdcHdr = true;
		} else if (!fHdrMetaValid) {
			fHdrRequested = false;
		}
		if (fSnapValid && fModes) {
			const int32_t prevMode = fCurrentMode;
			const bool wasDepth1OrHdr = (fCurrentDepth != 0 || fHdrActive);
			const bool haveCurTiming = rdna4fbprimary::modeForId(*fModes, prevMode, &curTiming);
			if (runtimeDegrade && wasDepth1OrHdr && haveCurTiming && fOwner && edidCopy &&
			    !garnet_primary_fb_transitions_blocked()) {
				size_t curEdidLen = 0u;
				const uint8_t *curEdid = edidBytesLocked(&curEdidLen);
				edidLen = (curEdidLen > kEdidBufBytes) ? kEdidBufBytes : curEdidLen;
				if (curEdid && edidLen > 0u) memcpy(edidCopy, curEdid, edidLen);
				owner = fOwner;
				owner->retain();
				needDepthDowngrade = true;
			}
			rebuildModesLocked(haveLinkInfo ? &queriedLinkInfo : nullptr, allowDualDsc);
			rdna4edidmodes::DetailedTiming tmp {};
			if (rdna4fbprimary::modeForId(*fModes, prevMode, &tmp)) {
				fCurrentMode = prevMode;
				publishCursorModeDimsLocked();
			}
			shouldNotify = true;
		}
	}
	IOLockUnlock(gNubLock);

	if (needDepthDowngrade && owner) {
		uint8_t newLinkBpc = 8u;
		bool newHdrActive = false;
		GarnetDispSnap newSnap {};
		uint32_t newHTotal = 0u, newVTotal = 0u;
		const bool ok = rdna4dcn::autoSecondarySwitchMode(
		    owner, dispIdx, curTiming, /*depth=*/0, /*wantHdr10=*/false, /*linkBpcCap=*/8u,
		    edidCopy, edidLen, &newLinkBpc, &newHdrActive, &newSnap, &newHTotal, &newVTotal,
		    nullptr);
		if (ok) {
			IOLockLock(gNubLock);
			if (nub_owned_locked(this, nullptr) && fSnapValid) {
				fCurrentDepth = 0;
				fLinkBpc = newLinkBpc;
				fHdrActive = newHdrActive;
				if (garnetdisp_snap_valid_dynamic(&newSnap) == GARNET_DSV_OK) {
					fSnap = newSnap;
				}
				if (newHTotal) fHTotal = newHTotal;
				if (newVTotal) fVTotal = newVTotal;
			}
			IOLockUnlock(gNubLock);
		}
		owner->release();
	}
	if (edidCopy) {
		IOFree(edidCopy, kEdidBufBytes);
	}
	if (clearDdcHdr && dispIdx > 0u && dispIdx < rdna4ddc::kMaxHeads) {
		garnet_ddc_set_hdr_active(dispIdx, false);
	}
	if (shouldNotify) {
		NUBLOG("index=%u: %s; gating 30-bit FB, HDR10, scaled HiDPI, and accelerator-backed mode flag off",
		       dispIdx,
		       runtimeHung ? "runtime GPU HUNG latched"
		                   : (runtimeDispDisarm ? "DisplayPipe auto-disarmed"
		                                        : "boot sequence finished without armed accelerator"));
		reprogramCursorAfterModeset();
		dispatchConnectChange();
	}
}

void GarnetDisplayNub::notifyAccelUnavailable(GarnetDriver *driver) {
	if (!gNubLock) return;
	for (uint32_t i = 0u; i < GARNET_DISP_INDEX_MAX; ++i) {
		GarnetDisplayNub *nub = nullptr;
		IOLockLock(gNubLock);
		nub = gNubs[i];
		if (nub) nub->retain();
		IOLockUnlock(gNubLock);
		if (nub) {
			nub->onAccelUnavailable(driver);
			nub->release();
		}
	}
}

void garnet_display_nub_notify_accel_unavailable(GarnetDriver *driver) {
	GarnetDisplayNub::notifyAccelUnavailable(driver);
}
