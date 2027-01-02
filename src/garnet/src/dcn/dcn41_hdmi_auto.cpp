// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_hdmi_auto.cpp: Automatic AtomBIOS-routed secondary DP/HDMI display
// bringup, secondary scanout plane + GarnetDisplayNub publication, HPD hotplug,
// and S3 suspend/resume lifecycle (default ON; garnet-dual-display=0 disables).
#include <kern/thread_call.h>

#include "dcn41_hdmi_auto.h"
#include "dcn_internal.hpp"
#include "dcn41_fams2_runtime_pure.h"
#include "dcn41_gamma_hw.hpp"
#include "dcn41_hdcp_hw.hpp"
#include "dcn_hdr_refwhite.hpp"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn41_sec_dp_pure.h"
#include "dcn41_hpd_pure.h"
#include "dcn41_i2c_aux_xfer.hpp"
#include "dcn41_multihead_dml.h"
#include "dcn_hdmi_modeset.h"
#include "dcn_multihead.h"
#include "dcn_display_pipe.h"
#include "dcn_display_pipe_pure.h"
#include "dcn_secondary_plane.h"
#include "primary_fb_pure.h"
#include "GarnetDisplayNub.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/amdgpu_smu.h"
#include "amd/native_disp.h"
#include "amd/smu_dal.h"
#include "dp_edid_aux.h"

namespace rdna4dcn {

namespace {

struct ActiveSecondarySlot {
	bool                              active { false };
	uint32_t                          displayIndex { 0u };
	uint32_t                          otg { 0xFFFFFFFFu };
	uint32_t                          hubp { 0xFFFFFFFFu };
	uint32_t                          partnerPipe { rdna4multi::kPipeNone };
	bool                              odmCombined { false };
	rdna4hdmiauto::SecondaryRoute     route {};
	rdna4hdmiauto::HdmiNegotiatedMode mode {};
	uint8_t                           trainedRate { 0u };
	uint32_t                          hpoSe { 0xFFFFFFFFu };
	uint32_t                          hpoLe { 0xFFFFFFFFu };
	rdna4aux::DpcdCaps                dpcd {};
	rdna4hdmiauto::ScdcProbe          scdc {};
	rdna4hdmi::HdmiPriorLink          hdmiPrior {};
	rdna4_agdc_port_state             agdcState {};
	uint32_t                          plannedDetSegs { 0u };
	uint32_t                          plannedDetSegsPartner { 0u };
	int32_t                           planeDepth { 0 };
	uint8_t                           ctaMaxLumCode { 0u };
	bool                              dpmsLinkOff { false };
	rdna4dpms::DpSavedState           dpmsSavedDp {};
	rdna4hdmiauto::SecondaryScanoutSlot scanout {};
};

struct ScopedJointPlan {
	rdna4mhdml::JointPlan *ptr { nullptr };
	ScopedJointPlan() : ptr(allocJointMultiHeadPlan()) {}
	~ScopedJointPlan() { freeJointMultiHeadPlan(ptr); }
	ScopedJointPlan(const ScopedJointPlan &) = delete;
	ScopedJointPlan &operator=(const ScopedJointPlan &) = delete;
};

constexpr uint32_t kMaxSecondarySlots = GARNET_DISP_INDEX_MAX;

void quiesce_pipe_bpp_dml_worker(bool freeCall);
void resume_pipe_bpp_dml_worker();
void schedule_sec_pm_sync_async();
void quiesce_sec_pm_sync_worker(bool freeCall);
void resume_sec_pm_sync_worker();

IOLock *gAutoLock = nullptr;
IOLock *gAutoHwLock = nullptr;
volatile uint32_t gAutoStopReq = 0u;
volatile uint32_t gAutoThreadsAlive = 0u;
volatile uint32_t gPreparedSlotCount = 0u;
rdna4hdmiauto::DualDisplayStateMachine gAutoSm {};
bool gAutoSmInited = false;
char gAutoModeStr[160] = "none";
ActiveSecondarySlot gActiveSlots[kMaxSecondarySlots] {};
volatile uint32_t gOwnedHpdMask = 0u;
volatile uint32_t gOwnedDigMask = 0u;
volatile uint32_t gOwnedLinkMask = 0u;
volatile uint32_t gOwnedOtgMask = 0u;
volatile uint32_t gOwnedFrlDigMask = 0u;
bool gAutoWorkerRunning = false;
bool gAutoTeardownPending = false;
uint32_t gPendingTeardownHpdMask = 0u;
uint32_t gPendingForceTeardownHpdMask = 0u;
bool gAutoTeardownInProgress = false;
bool gAutoBootProbePending = false;
bool gAutoReprobePending = false;
bool gAutoCheckLinkPending = false;
uint32_t gPendingCheckLinkHpdMask = 0u;
uint32_t gModesetHpdMask = 0u;
uint64_t gModesetGraceUntilMs[rdna4hpd::kMaxHpdPins] {};
constexpr uint64_t kPostModesetIrqHpdGraceMs = 600ULL;

void sync_owned_resource_masks_locked() {
	uint32_t hpdMask = 0u;
	uint32_t digMask = 0u;
	uint32_t linkMask = 0u;
	uint32_t otgMask = 0u;
	uint32_t frlDigMask = 0u;
	if (!gAutoSmInited || !gAutoSm.s3Suspended) {
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active) continue;
			const ActiveSecondarySlot &sl = gActiveSlots[i];
			if (sl.route.hpd < rdna4hpd::kMaxHpdPins) hpdMask |= (1u << sl.route.hpd);
			if (sl.route.dig < 4u) digMask |= (1u << sl.route.dig);
			if (sl.route.link < 4u) linkMask |= (1u << sl.route.link);
			if (sl.otg < DCN41_NUM_PIPES) otgMask |= (1u << sl.otg);
			if (sl.hubp < DCN41_NUM_PIPES) otgMask |= (1u << sl.hubp);
			if (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES) otgMask |= (1u << sl.partnerPipe);
			if (!sl.route.isDp && sl.route.dig < 4u &&
			    sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl) {
				frlDigMask |= (1u << sl.route.dig);
			}
		}
		if (gAutoSmInited && gAutoSm.state == rdna4hdmiauto::DualDisplayState::Probing &&
		    gAutoSm.probingHpd < rdna4hpd::kMaxHpdPins) {
			hpdMask |= (1u << gAutoSm.probingHpd);
		}
	}
	__atomic_store_n(&gOwnedHpdMask, hpdMask, __ATOMIC_RELEASE);
	__atomic_store_n(&gOwnedDigMask, digMask, __ATOMIC_RELEASE);
	__atomic_store_n(&gOwnedLinkMask, linkMask, __ATOMIC_RELEASE);
	__atomic_store_n(&gOwnedOtgMask, otgMask, __ATOMIC_RELEASE);
	__atomic_store_n(&gOwnedFrlDigMask, frlDigMask, __ATOMIC_RELEASE);
}

uint32_t count_active_slots_locked() {
	uint32_t n = 0u;
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		if (gActiveSlots[i].active) ++n;
	}
	return n;
}

// Keep DF C-state disallowed while any secondary display pipe is active (>1 pipe total).
// Always call strictly outside gAutoLock and display leases.
void sync_secondary_df_cstate_hold(GarnetDriver *owner) {
	bool wantHold = false;
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		wantHold = (count_active_slots_locked() > 0u);
		IOLockUnlock(gAutoLock);
	}
	const amdgpu::DeviceContext *dev = owner ? owner->deviceContext() : nullptr;
	(void)amdgpu::smu_df_cstate_set_client(dev, rdna4dfcstate::Client::SecondaryDisplay, wantHold);
}

bool find_active_slot_by_hpd_locked(uint32_t hpd, uint32_t *slotIdxOut = nullptr) {
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		if (gActiveSlots[i].active && gActiveSlots[i].route.hpd == hpd) {
			if (slotIdxOut) *slotIdxOut = i;
			return true;
		}
	}
	return false;
}

void format_active_summary_locked() {
	uint32_t n = 0u;
	const ActiveSecondarySlot *activeList[kMaxSecondarySlots] {};
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		if (gActiveSlots[i].active && gActiveSlots[i].mode.ok) {
			activeList[n++] = &gActiveSlots[i];
		}
	}
	if (n == 0u) {
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		return;
	}
	const ActiveSecondarySlot *first = activeList[0];
	const uint32_t hz = (first->mode.timing.refreshMilliHz() + 500u) / 1000u;
	const bool firstFrl = !first->mode.isDp &&
	                      (first->hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
	const uint8_t firstRate = first->trainedRate ? first->trainedRate : first->mode.dpLinkRate;
	const bool firstDpUhbr = first->mode.isDp && rdna4aux::isUhbrRateCode(firstRate);
	const char *transport = rdna4hdmiauto::secondary_transport_label(
	    first->mode.isDp, first->mode.isHdmiMode, firstFrl, firstDpUhbr);
	const char *rangeStr = first->mode.hdrEnabled ? "HDR10" : "SDR";
	if (n == 1u) {
		snprintf(gAutoModeStr, sizeof(gAutoModeStr), "2 displays (%ux%u@%uHz %ubpc %s %s)",
		         first->mode.timing.width, first->mode.timing.height, hz,
		         static_cast<unsigned>(first->mode.bpc ? first->mode.bpc : 8u), rangeStr, transport);
		return;
	}
	size_t pos = static_cast<size_t>(
	    snprintf(gAutoModeStr, sizeof(gAutoModeStr), "%u displays (", 1u + n));
	for (uint32_t i = 0u; i < n && pos + 4u < sizeof(gAutoModeStr); ++i) {
		const ActiveSecondarySlot *sl = activeList[i];
		const uint32_t shz = (sl->mode.timing.refreshMilliHz() + 500u) / 1000u;
		const bool slFrl = !sl->mode.isDp &&
		                   (sl->hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
		const uint8_t slRate = sl->trainedRate ? sl->trainedRate : sl->mode.dpLinkRate;
		const bool slDpUhbr = sl->mode.isDp && rdna4aux::isUhbrRateCode(slRate);
		const char *st = rdna4hdmiauto::secondary_short_transport_label(sl->mode.isDp, slFrl, slDpUhbr);
		const int w = snprintf(gAutoModeStr + pos, sizeof(gAutoModeStr) - pos, "%s%ux%u@%uHz %s",
		                       i > 0u ? ", " : "", sl->mode.timing.width, sl->mode.timing.height, shz, st);
		if (w <= 0) break;
		pos += static_cast<size_t>(w);
		if (pos >= sizeof(gAutoModeStr)) {
			pos = sizeof(gAutoModeStr) - 1u;
			break;
		}
	}
	if (pos + 2u <= sizeof(gAutoModeStr)) {
		gAutoModeStr[pos++] = ')';
		gAutoModeStr[pos] = '\0';
	}
}

void ensure_auto_lock() {
	if (!gAutoLock) {
		IOLock *l = IOLockAlloc();
		if (l && !OSCompareAndSwapPtr(nullptr, l, &gAutoLock)) IOLockFree(l);
	}
	if (!gAutoHwLock) {
		IOLock *hl = IOLockAlloc();
		if (hl && !OSCompareAndSwapPtr(nullptr, hl, &gAutoHwLock)) IOLockFree(hl);
	}
}

struct AutoHwLockGuard {
	bool locked { false };
	AutoHwLockGuard() {
		if (gAutoHwLock) {
			IOLockLock(gAutoHwLock);
			locked = true;
		}
	}
	~AutoHwLockGuard() {
		if (locked && gAutoHwLock) {
			IOLockUnlock(gAutoHwLock);
		}
	}
	AutoHwLockGuard(const AutoHwLockGuard &) = delete;
	AutoHwLockGuard &operator=(const AutoHwLockGuard &) = delete;
};

struct SecondaryModesetHpdGuard {
	uint32_t hpd { 0xFFu };
	bool active { false };

	explicit SecondaryModesetHpdGuard(uint32_t pin) : hpd(pin) {
		if (hpd < rdna4hpd::kMaxHpdPins && gAutoLock) {
			IOLockLock(gAutoLock);
			gModesetHpdMask |= (1u << hpd);
			gPendingCheckLinkHpdMask &= ~(1u << hpd);
			IOLockUnlock(gAutoLock);
			active = true;
		}
	}

	~SecondaryModesetHpdGuard() {
		if (active && hpd < rdna4hpd::kMaxHpdPins && gAutoLock) {
			const uint64_t graceUntil = (now_ns() / 1000000ULL) + kPostModesetIrqHpdGraceMs;
			IOLockLock(gAutoLock);
			gModesetHpdMask &= ~(1u << hpd);
			gPendingCheckLinkHpdMask &= ~(1u << hpd);
			if (graceUntil > gModesetGraceUntilMs[hpd]) {
				gModesetGraceUntilMs[hpd] = graceUntil;
			}
			IOLockUnlock(gAutoLock);
		}
	}

	SecondaryModesetHpdGuard(const SecondaryModesetHpdGuard &) = delete;
	SecondaryModesetHpdGuard &operator=(const SecondaryModesetHpdGuard &) = delete;
};

bool hpd_suppressed_for_modeset_locked(uint32_t hpd, uint64_t nowMs) {
	if (hpd >= rdna4hpd::kMaxHpdPins) return false;
	return ((gModesetHpdMask & (1u << hpd)) != 0u) || (nowMs < gModesetGraceUntilMs[hpd]);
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

void ensure_sm_inited_locked() {
	if (!gAutoSmInited) {
		gAutoSm.init(multiDisplayLatchedOn());
		gAutoSmInited = true;
	}
}

void publish_multi_props(GarnetDriver *owner, bool enabled, const char *state, const char *mode,
                         const char *reason, uint32_t activeCount, uint32_t slotCount) {
	if (!owner) return;
	owner->setProperty("Garnet,MultiDisplayEnabled", enabled);
	owner->setProperty("Garnet,MultiDisplayState", state ? state : "off");
	owner->setProperty("Garnet,MultiDisplayMode", mode ? mode : "none");
	owner->setProperty("Garnet,MultiDisplayReason", reason ? reason : "disabled");
	owner->setProperty("Garnet,MultiDisplayActiveCount", static_cast<uint64_t>(activeCount), 32);
	owner->setProperty("Garnet,MultiDisplaySlotCount", static_cast<uint64_t>(slotCount), 32);
}

void publish_sm_properties(GarnetDriver *owner) {
	if (!owner) return;
	bool enabled = false;
	const char *st = "off";
	const char *rs = "disabled";
	uint32_t activeCount = 0u;
	const uint32_t slotCount = __atomic_load_n(&gPreparedSlotCount, __ATOMIC_ACQUIRE);
	char modeBuf[160] {};
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		enabled = gAutoSm.enabled;
		st = rdna4hdmiauto::state_name(gAutoSm.state);
		rs = rdna4hdmiauto::reason_name(gAutoSm.reason);
		activeCount = count_active_slots_locked();
		strlcpy(modeBuf, gAutoModeStr, sizeof(modeBuf));
		IOLockUnlock(gAutoLock);
	} else {
		enabled = multiDisplayLatchedOn();
		st = enabled ? "unplugged" : "off";
		rs = enabled ? "unplugged" : "disabled";
		strlcpy(modeBuf, "none", sizeof(modeBuf));
	}
	publish_multi_props(owner, enabled, st, modeBuf, rs, activeCount, slotCount);
}

uint32_t read_hpd_sense_ro(uint32_t hpd) {
	if (hpd >= rdna4hpd::kMaxHpdPins || !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) {
		return 0xFFFFFFFFu;
	}
	return dcn_rreg(&gDcn, gDcn.seg[2] + rdna4hpd::hpd_status_reg(hpd));
}

// Confirm that HPD pins in hpdMask remain unambiguously Disconnected (never
// Connected and never Unavailable / 0xFFFFFFFF) across kUnplugSettleMs before
// tearing down a live secondary display.
uint32_t confirm_hpd_unplug_mask(uint32_t hpdMask) {
	uint32_t pending = hpdMask & 0x0Fu;
	if (pending == 0u) return 0u;
	uint32_t lastSense[rdna4hpd::kMaxHpdPins] {};
	uint32_t elapsed = 0u;
	while (pending != 0u && elapsed < rdna4hdmiauto::kUnplugSettleMs) {
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
		    garnet_primary_fb_transitions_blocked()) {
			return 0u;
		}
		for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
			if ((pending & (1u << p)) == 0u) continue;
			const uint32_t raw = read_hpd_sense_ro(p);
			lastSense[p] = raw;
			if (rdna4hdmiauto::classify_hpd_sense(raw) != rdna4hdmiauto::HpdSenseSample::Disconnected) {
				pending &= ~(1u << p);
			}
		}
		if (pending == 0u) break;
		IOSleep(rdna4hdmiauto::kUnplugSettlePollMs);
		elapsed += rdna4hdmiauto::kUnplugSettlePollMs;
	}
	if (pending != 0u) {
		for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
			if ((pending & (1u << p)) == 0u) continue;
			const uint32_t raw = read_hpd_sense_ro(p);
			lastSense[p] = raw;
			if (rdna4hdmiauto::classify_hpd_sense(raw) != rdna4hdmiauto::HpdSenseSample::Disconnected) {
				pending &= ~(1u << p);
			}
		}
	}
	if (pending != 0u) {
		uint32_t repSense = 0u;
		for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
			if ((pending & (1u << p)) != 0u) {
				repSense = lastSense[p];
				break;
			}
		}
		RDNA4LOG("multi-display: HPD unplug confirmed after %ums settle (mask=%#x sense=%#x)",
		         elapsed, pending, repSense);
	}
	return pending;
}

bool read_primary_output_ro(uint32_t primaryOtg, rdna4aux::ActiveOutput *out) {
	if (!out || !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || !gDcn.dev) return false;
	struct RoCtx {
		amdgpu::DeviceContext *dev;
		uint32_t seg1;
		uint32_t seg2;
		uint32_t seg3;
	} ro { gDcn.dev, gDcn.seg[1], gDcn.seg[2], gDcn.seg[3] };
	rdna4aux::Io io {};
	io.cookie = &ro;
	io.read = [](void *c, uint32_t seg2Off) -> uint32_t {
		const auto *r = static_cast<const RoCtx *>(c);
		if (rdna4modeset::is_read_hazard_seg(2u, seg2Off)) return 0xFFFFFFFFu;
		const uint32_t absDw = r->seg2 + seg2Off;
		if (!r->dev || !r->dev->rmmio || absDw >= (r->dev->rmmioSize / 4u)) return 0xFFFFFFFFu;
		return amdgpu::RREG32(*r->dev, absDw);
	};
	io.readSeg = [](void *c, uint32_t segIdx, uint32_t off) -> uint32_t {
		const auto *r = static_cast<const RoCtx *>(c);
		if (!r || rdna4modeset::is_read_hazard_seg(segIdx, off)) return 0xFFFFFFFFu;
		const uint32_t base = (segIdx == 1u) ? r->seg1 : ((segIdx == 3u) ? r->seg3 : ((segIdx == 2u) ? r->seg2 : 0u));
		if (base == 0u || !r->dev || !r->dev->rmmio) return 0xFFFFFFFFu;
		const uint32_t absDw = base + off;
		if (absDw >= (r->dev->rmmioSize / 4u)) return 0xFFFFFFFFu;
		return amdgpu::RREG32(*r->dev, absDw);
	};
	*out = rdna4aux::detectOutputForOtg(io, primaryOtg);
	return out->found;
}

bool read_primary_exclusion(uint32_t primaryOtg,
                            rdna4aux::ActiveOutput *liveOut,
                            rdna4hdmiauto::PrimaryExclusion *exOut) {
	rdna4aux::ActiveOutput tmpOut {};
	rdna4aux::ActiveOutput *out = liveOut ? liveOut : &tmpOut;
	const bool liveFound = read_primary_output_ro(primaryOtg, out);
	uint32_t resOtg = 0xFFu, resDig = 0xFFu, resLink = 0xFFu, resHpd = 0xFFu;
	const bool resValid = garnet_primary_fb_reserved_output(&resOtg, &resDig, &resLink, &resHpd);
	// detectOutputForOtg reports activeSe in out->dig for HPO DP; use the connector's DIO DIG
	// for DIO connector exclusion and track HPO SE/LE separately via HpoEncoderExclusion.
	const uint32_t liveDioDig = (liveFound && out->isDp && out->isHpo)
	                                ? ((resValid && resLink == out->link && resDig < 4u) ? resDig : out->link)
	                                : out->dig;
	const rdna4hdmiauto::PrimaryExclusion ex = rdna4hdmiauto::resolve_primary_exclusion(
	    liveFound, out->otg, liveDioDig, out->link, out->hpd,
	    resValid, resOtg, resDig, resLink, resHpd);
	if (exOut) *exOut = ex;
	return liveFound;
}

// ---- Allowlist-enforced hardware callbacks for secondary DP AUX + link bringup ----

struct SecDpLeaseHolder {
	uint64_t token { 0ull };

	bool ensure() {
		if (token != 0ull) return true;
		if (rdna4displaytxn::covers(rdna4peer::kLeaseLocalDisplay, 0ull)) return true;
		for (uint32_t retry = 0u; retry < 80u; ++retry) {
			uint64_t tok = 0ull;
			if (rdna4displaytxn::begin(rdna4peer::kLeaseLocalDisplay, 0ull, &tok)) {
				token = tok;
				return true;
			}
			IOSleep(1);
		}
		return false;
	}

	void release() {
		if (token != 0ull) {
			rdna4displaytxn::end(token);
			token = 0ull;
		}
	}

	~SecDpLeaseHolder() { release(); }
	SecDpLeaseHolder() = default;
	SecDpLeaseHolder(const SecDpLeaseHolder &) = delete;
	SecDpLeaseHolder &operator=(const SecDpLeaseHolder &) = delete;
};

struct SecDpHwCookie {
	GarnetDriver *drv { nullptr };
	rdna4aux::ActiveOutput out {};
	SecDpLeaseHolder *lease { nullptr };
	uint32_t maxDispClkKhz { 0u };
	uint32_t maxDppClkKhz { 0u };
};

bool sec_dp_reg_needs_rmw_lease(uint32_t segIdx, uint32_t off) {
	return segIdx == 1u ||
	       (segIdx == 2u && (off == rdna4hdmiauto::kSeg2DccgGateDisable3 ||
	                         off == rdna4modeset::kSeg2DcIpReqCntl)) ||
	       (segIdx == 3u && (off == rdna4uhbr::kSeg3HpoTopClkCntl ||
	                         off == rdna4uhbr::kSeg3HpoTopHwCntl));
}

uint32_t sec_dp_rd_seg(void *cookie, uint32_t segIdx, uint32_t off) {
	if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off)) return 0xFFFFFFFFu;
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (c && c->lease && sec_dp_reg_needs_rmw_lease(segIdx, off)) {
		if (!c->lease->ensure()) return 0xFFFFFFFFu;
	}
	return readSeg(segIdx, off);
}

bool sec_dp_wr_seg(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off)) return false;
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (c && c->lease && !c->lease->ensure()) return false;
	return writeSegAllowlisted(segIdx, off, val, "sec-dp");
}

uint32_t sec_dp_rd_seg1(void *cookie, uint32_t seg1Off) {
	return sec_dp_rd_seg(cookie, 1u, seg1Off);
}

bool sec_dp_wr_seg1(void *cookie, uint32_t seg1Off, uint32_t val) {
	return sec_dp_wr_seg(cookie, 1u, seg1Off, val);
}

uint32_t sec_dp_rd_seg2(void *cookie, uint32_t seg2Off) {
	return sec_dp_rd_seg(cookie, 2u, seg2Off);
}

bool sec_dp_wr_seg2(void *cookie, uint32_t seg2Off, uint32_t val) {
	return sec_dp_wr_seg(cookie, 2u, seg2Off, val);
}

uint64_t sec_dp_now_us(void *) {
	return now_ns() / 1000ULL;
}

void sec_dp_delay_us(void *cookie, uint32_t us) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (us >= 1000u) {
		// Release exclusive display lease across >=1 ms waits so IH VBL/HPD ACKs
		// and primary scanout flips are never stalled by link training or polls.
		if (c && c->lease) c->lease->release();
		IOSleep(us / 1000u);
		const uint32_t rem = us % 1000u;
		if (rem > 0u) dcn_udelay(nullptr, rem);
		return;
	}
	if (us > 0u) dcn_udelay(nullptr, us);
}

bool sec_dp_raise_clocks(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	// Always drop display lease before taking SmuSeq inside smu_dal_set_display_clocks.
	if (c && c->lease) c->lease->release();
	auto *dev = (c && c->drv) ? c->drv->deviceContext() : nullptr;
	if (!dev || !dev->rmmio || !dev->smuOnline) return true;

	const uint32_t otgIdx = c ? c->out.otg : 0xFFFFFFFFu;
	// Skip SMU RPC only when our last SMU-requested hard-min already covers need
	// (never live DFS, which can sit transiently above a lowered hard-min).
	if (amdgpu::smu_dal_requested_clocks_satisfy(dispClkKhz, dppClkKhz)) {
		amdgpu::smu_dal_record_pipe_display_clocks(otgIdx, dispClkKhz, dppClkKhz);
		return true;
	}

	// Validate requested target against DPM ceiling (not un-clamped live DFS quantization).
	if (c->maxDispClkKhz > 0u && dispClkKhz > c->maxDispClkKhz) return false;
	if (c->maxDppClkKhz > 0u && dppClkKhz > c->maxDppClkKhz) return false;

	// Never undercut an active or unrecorded boot clock floor during a raise; clamp to DPM ceilings.
	uint32_t reqDisp = dispClkKhz;
	uint32_t reqDpp  = dppClkKhz;
	uint32_t prevReqDisp = 0u, prevReqDpp = 0u;
	if (amdgpu::smu_dal_requested_display_clocks(&prevReqDisp, &prevReqDpp)) {
		if (prevReqDisp > reqDisp) reqDisp = prevReqDisp;
		if (prevReqDpp > reqDpp)   reqDpp  = prevReqDpp;
	} else {
		const uint32_t pllReq = amdgpu::RREG32(*dev, rdna4dal::kRegPllReq);
		const uint32_t dfs0 = amdgpu::RREG32(*dev, rdna4dal::kRegDfs0);
		const uint32_t dfs1 = amdgpu::RREG32(*dev, rdna4dal::kRegDfs1);
		const uint32_t dent = readSeg(1u, rdna4dal::kDmuDentistOff);
		const rdna4dal::Decoded live = rdna4dal::decode_clocks(pllReq, dfs0, dfs1, dent);
		if (live.ok && live.dispKhz > reqDisp) reqDisp = live.dispKhz;
		if (live.ok && live.dppKhz > reqDpp)   reqDpp  = live.dppKhz;
	}
	if (c->maxDispClkKhz > 0u && reqDisp > c->maxDispClkKhz) reqDisp = c->maxDispClkKhz;
	if (c->maxDppClkKhz > 0u && reqDpp > c->maxDppClkKhz) reqDpp = c->maxDppClkKhz;
	if (reqDisp > dispClkKhz || reqDpp > dppClkKhz) {
		const kern_return_t rc = amdgpu::smu_dal_set_display_clocks(
		    *dev, reqDisp, reqDpp, c->maxDispClkKhz, c->maxDppClkKhz);
		if (rc == kIOReturnSuccess) {
			amdgpu::smu_dal_record_pipe_display_clocks(otgIdx, dispClkKhz, dppClkKhz);
			return true;
		}
		return false;
	}
	return amdgpu::smu_dal_set_pipe_display_clocks(
	           *dev, otgIdx, dispClkKhz, dppClkKhz, c->maxDispClkKhz, c->maxDppClkKhz) == kIOReturnSuccess;
}

bool sec_dp_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                        uint8_t swing, uint8_t preEmph) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (!c || !c->out.found) return false;
	if (c->lease && !c->lease->ensure()) return false;
	rdna4dpms::DmubCmd cmd {};
	if (!rdna4dpms::build_phy_control_cmd(&cmd, c->out, action, rateCode, lanes, swing, preEmph, 0u)) {
		return false;
	}
	return dmubSubmitRaw(c->drv, cmd.dw);
}

bool sec_dp_hpo_phy_control(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
                            uint8_t ffePreset, uint8_t hpoInstance) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (!c || !c->out.found) return false;
	if (c->lease && !c->lease->ensure()) return false;
	rdna4aux::ActiveOutput hpoOut = c->out;
	hpoOut.isHpo = true;
	hpoOut.outMux = rdna4uhbr::kOtgOutMuxHpoDp;
	hpoOut.hpoLinkEnc = hpoInstance & 3u;
	rdna4dpms::DmubCmd cmd {};
	if (!rdna4dpms::build_phy_control_cmd(&cmd, hpoOut, action, rateCode, lanes, ffePreset, 0u, 0u)) {
		return false;
	}
	return dmubSubmitRaw(c->drv, cmd.dw);
}

bool sec_dp_dmub_submit(void *cookie, const uint32_t cmdDwords[16]) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (c && c->lease && !c->lease->ensure()) return false;
	return dmubSubmitRaw(c ? c->drv : nullptr, cmdDwords);
}

void sec_dp_sleep_ms(void *cookie, uint32_t ms) {
	auto *c = static_cast<SecDpHwCookie *>(cookie);
	if (ms > 0u) {
		if (c && c->lease) c->lease->release();
		IOSleep(ms);
	}
}

rdna4aux::Io make_sec_aux_io(SecDpHwCookie *cookie) {
	return rdna4aux::Io { cookie, sec_dp_rd_seg2, sec_dp_wr_seg2, sec_dp_now_us, sec_dp_delay_us, sec_dp_rd_seg };
}

rdna4ddcpad::DdcPadHw make_sec_pad_hw(SecDpHwCookie *cookie) {
	return rdna4ddcpad::DdcPadHw { cookie, sec_dp_rd_seg2, sec_dp_wr_seg2, sec_dp_sleep_ms };
}

rdna4modeset::Hw make_sec_dp_hw(SecDpHwCookie *cookie) {
	rdna4modeset::Hw hw {};
	hw.cookie = cookie;
	hw.rdSeg = sec_dp_rd_seg;
	hw.wrSeg = sec_dp_wr_seg;
	hw.raiseClocks = sec_dp_raise_clocks;
	hw.phyControl = sec_dp_phy_control;
	hw.hpoPhyControl = sec_dp_hpo_phy_control;
	hw.nowUs = sec_dp_now_us;
	hw.delayUs = sec_dp_delay_us;
	hw.auxIo = make_sec_aux_io(cookie);
	hw.dmubSubmit = sec_dp_dmub_submit;
	return hw;
}

uint32_t resolve_live_dpref_clk_hz(GarnetDriver *owner,
                                   uint32_t primaryOtg,
                                   uint32_t *maxDispKhzOut,
                                   uint32_t *maxDppKhzOut) {
	if (maxDispKhzOut) *maxDispKhzOut = 0u;
	if (maxDppKhzOut) *maxDppKhzOut = 0u;

	rdna4dal::ClockSnapshot snap {};
	bool haveSnap = dcn_dal_clock_snapshot(&snap);
	if (!haveSnap && owner) {
		haveSnap = dcn_dal_refresh_clock_snapshot(owner, &snap);
	}
	uint32_t pllReq = haveSnap ? snap.references.pllRequest : 0u;
	uint32_t dpRefDfs = haveSnap ? snap.references.dpRefDfs : 0u;
	if (haveSnap) {
		if (maxDispKhzOut && snap.dispclk.count > 0u && snap.dispclk.count <= rdna4dal::kDpmMaxLevels) {
			*maxDispKhzOut = snap.dispclk.kHz[snap.dispclk.count - 1u];
		}
		if (maxDppKhzOut && snap.dppclk.count > 0u && snap.dppclk.count <= rdna4dal::kDpmMaxLevels) {
			*maxDppKhzOut = snap.dppclk.kHz[snap.dppclk.count - 1u];
		}
	}

	auto *dev = owner ? owner->deviceContext() : nullptr;
	if ((pllReq == 0u || pllReq == 0xFFFFFFFFu || dpRefDfs == 0u || dpRefDfs == 0xFFFFFFFFu) &&
	    dev && dev->rmmio) {
		pllReq = amdgpu::RREG32(*dev, rdna4dal::kRegPllReq);
		dpRefDfs = amdgpu::RREG32(*dev, rdna4dal::kRegDpRefDfs);
	}
	const uint32_t priDtoMod = (primaryOtg < DCN41_NUM_PIPES)
	    ? readSeg(1u, rdna4modeset::kSeg1DpDto0Modulo + primaryOtg * 4u)
	    : 0u;
	return rdna4hdmiauto::resolve_dpref_clk_hz(pllReq, dpRefDfs, priDtoMod);
}

bool wait_display_transition_idle(uint32_t maxWaitMs = 1500u) {
	constexpr uint32_t kStepMs = 5u;
	uint32_t waitedMs = 0u;
	while (displayTransitionBusy()) {
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
		    garnet_primary_fb_transitions_blocked() ||
		    waitedMs >= maxWaitMs) {
			return false;
		}
		IOSleep(kStepMs);
		waitedMs += kStepMs;
	}
	return true;
}

void rollback_blanked_secondary_det_hw(GarnetDriver *owner, uint32_t secPipe) {
	if (!owner || secPipe >= rdna4det::kNumPipes ||
	    garnet_primary_fb_transitions_blocked() || bind(owner) != 0u) {
		return;
	}
	(void)wait_display_transition_idle();
	if (garnet_primary_fb_transitions_blocked()) return;
	const auto *dev = owner->deviceContext();
	if (!dev) return;
	amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
	amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
	SecDpLeaseHolder lease;
	if (!lease.ensure()) {
		RDNA4LOG("multi-display: DET%u blanked rollback skipped (lease busy)", secPipe);
		return;
	}
	SecDpHwCookie ck { owner, {}, &lease, 0u, 0u };
	rdna4det::Hw hw {};
	hw.cookie = &ck;
	hw.rdSeg1 = sec_dp_rd_seg1;
	hw.wrSeg1 = sec_dp_wr_seg1;
	hw.rdSeg2 = sec_dp_rd_seg2;
	hw.wrSeg2 = sec_dp_wr_seg2;
	hw.delayUs = sec_dp_delay_us;
	const rdna4det::Status st = rdna4det::zero_blanked_pipe_det(hw, secPipe);
	lease.release();
	if (st != rdna4det::kOk) {
		RDNA4LOG("multi-display: DET%u blanked rollback failed (status=%u)", secPipe, static_cast<unsigned>(st));
	}
}

void rollback_secondary_det_hw(GarnetDriver *owner, uint32_t secPipe) {
	if (!owner || secPipe >= rdna4det::kNumPipes ||
	    garnet_primary_fb_transitions_blocked() || bind(owner) != 0u) {
		return;
	}
	const auto *dev = owner->deviceContext();
	if (!dev) return;
	amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
	amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
	SecDpLeaseHolder lease;
	if (!lease.ensure()) {
		RDNA4LOG("multi-display: DET%u rollback skipped (lease busy)", secPipe);
		return;
	}
	SecDpHwCookie ck { owner, {}, &lease, 0u, 0u };
	rdna4det::Hw hw {};
	hw.cookie = &ck;
	hw.rdSeg1 = sec_dp_rd_seg1;
	hw.wrSeg1 = sec_dp_wr_seg1;
	hw.rdSeg2 = sec_dp_rd_seg2;
	hw.wrSeg2 = sec_dp_wr_seg2;
	hw.delayUs = sec_dp_delay_us;
	const rdna4det::Status st = rdna4det::zero_inactive_pipe_det(hw, secPipe);
	lease.release();
	if (st != rdna4det::kOk) {
		RDNA4LOG("multi-display: DET%u rollback failed (status=%u)", secPipe, static_cast<unsigned>(st));
	}
}

bool disable_secondary_link_hw(GarnetDriver *owner,
                               const rdna4hdmiauto::SecondaryRoute &route,
                               uint32_t secOtg,
                               uint32_t secDig,
                               uint32_t primaryOtg,
                               uint8_t dpRateCode,
                               uint8_t dpLanes,
                               bool hdmiFrl = false,
                               bool dscEnabled = false,
                               uint32_t dscPriPipe = 0xFFFFFFFFu,
                               uint32_t dscPartnerPipe = 0xFFFFFFFFu,
                               uint32_t hpoSe = 0xFFFFFFFFu,
                               uint32_t hpoLe = 0xFFFFFFFFu) {
	if (!owner || secOtg >= DCN41_NUM_PIPES || secOtg == primaryOtg ||
	    garnet_primary_fb_transitions_blocked() || bind(owner) != 0u) {
		return false;
	}
	(void)wait_display_transition_idle();
	if (garnet_primary_fb_transitions_blocked()) return false;
	rdna4hdmiauto::SecondaryRoute resolved = route;
	resolved.otg = static_cast<uint8_t>(secOtg);
	if (secDig < 4u) resolved.dig = static_cast<uint8_t>(secDig);
	SecDpLeaseHolder lease;
	SecDpHwCookie ck {
		owner,
		rdna4hdmiauto::active_output_for_route(resolved, !resolved.isDp),
		&lease,
		0u,
		0u,
	};
	const rdna4modeset::Hw hw = make_sec_dp_hw(&ck);
	rdna4hdmifrl::SecondaryFrlOff frlOff = rdna4hdmifrl::SecondaryFrlOff::Off;
	const bool ok = rdna4hdmifrl::disable_secondary_head_hw(
	    hw, resolved, primaryOtg, hdmiFrl, dpRateCode ? dpRateCode : 0x06u, dpLanes ? dpLanes : 4u,
	    &frlOff, dscEnabled, dscPriPipe, dscPartnerPipe, hpoSe, hpoLe);
	lease.release();
	if (hdmiFrl) {
		RDNA4LOG("multi-display: HDMI FRL off on OTG%u PHY%u: %s",
		         secOtg, static_cast<unsigned>(resolved.link), rdna4hdmifrl::secondary_frl_off_name(frlOff));
	}
	return ok;
}

__attribute__((noinline))
void teardown_secondary_slots(GarnetDriver *owner, uint32_t hpdMask, bool refreshPipes,
                              bool forPowerEvent = false) {
	constexpr size_t kTearSlotsBytes = sizeof(ActiveSecondarySlot) * kMaxSecondarySlots;
	struct ScopedTearSlots {
		ActiveSecondarySlot *ptr { nullptr };
		ScopedTearSlots() {
			ptr = static_cast<ActiveSecondarySlot *>(IOMalloc(kTearSlotsBytes));
			if (ptr) bzero(ptr, kTearSlotsBytes);
		}
		~ScopedTearSlots() {
			if (ptr) IOFree(ptr, kTearSlotsBytes);
		}
	} tearBuf;
	ActiveSecondarySlot *toTear = tearBuf.ptr;
	uint32_t tearCount = 0u;
	if (!toTear) {
		RDNA4LOG("multi-display: teardown_secondary_slots IOMalloc(%zu) failed", kTearSlotsBytes);
		return;
	}
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active) continue;
			const bool match = (hpdMask == 0xFFFFFFFFu) ||
			                   (gActiveSlots[i].route.hpd < 32u &&
			                    ((hpdMask & (1u << gActiveSlots[i].route.hpd)) != 0u));
			if (match) {
				toTear[tearCount++] = gActiveSlots[i];
				gActiveSlots[i] = ActiveSecondarySlot {};
			}
		}
		// Keep gAutoSm.activeRoute aligned with any remaining live secondary display.
		if (count_active_slots_locked() > 0u) {
			for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
				if (gActiveSlots[i].active) {
					gAutoSm.activeRoute = gActiveSlots[i].route;
					gAutoSm.activeMode = gActiveSlots[i].mode;
					break;
				}
			}
		}
		format_active_summary_locked();
		sync_owned_resource_masks_locked();
		IOLockUnlock(gAutoLock);
	}
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	if (tearCount > 0u && owner && !wait_display_transition_idle()) {
		RDNA4LOG("multi-display: teardown_secondary_slots proceeding while primary transition busy/stopped");
	}
	auto logUnplugDiag = [&](const char *phase, uint32_t secOtg) {
		if (!amdgpu::garnet_unplug_diag_enabled() || !owner) return;
		const auto *dctx = owner->deviceContext();
		if (!dctx || !dctx->rmmio) return;
		const uint32_t alive = amdgpu::RREG32(*dctx, 0x0de3u);
		const uint32_t dmuSeg2 = dctx->ip.isResolved(amdgpu::IPBlock::DMU, 2)
		                             ? dctx->ip.getBase(amdgpu::IPBlock::DMU, 2)
		                             : 0u;
		const uint32_t dram = dmuSeg2 ? amdgpu::RREG32(*dctx, dmuSeg2 + rdna4det::kSeg2DramStateCntl) : 0u;
		const uint32_t detPri = (dmuSeg2 && primaryOtg < rdna4det::kNumPipes)
		                            ? amdgpu::RREG32(*dctx, dmuSeg2 + rdna4det::kSeg2Det0Ctrl + primaryOtg)
		                            : 0u;
		const uint32_t detSec = (dmuSeg2 && secOtg < rdna4det::kNumPipes)
		                            ? amdgpu::RREG32(*dctx, dmuSeg2 + rdna4det::kSeg2Det0Ctrl + secOtg)
		                            : 0u;
		RDNA4LOG("unplug-diag: tear[%s] priOtg=%u secOtg=%u dfAllow=%u dram=%#010x detPri=%#010x detSec=%#010x 0de3=%#010x",
		         phase, primaryOtg, secOtg, amdgpu::smu_df_cstate_allowed_now() ? 1u : 0u,
		         dram, detPri, detSec, alive);
	};
	auto runTeardown = [&]() {
		if (tearCount > 0u) logUnplugDiag("pre", toTear[0].otg);
		bool anyNubQuiesced = false;
		uint32_t deferredNotify[kMaxSecondarySlots] {};
		uint32_t deferredNotifyCount = 0u;
		for (uint32_t i = 0u; i < tearCount; ++i) {
			const ActiveSecondarySlot &sl = toTear[i];
			if (sl.otg < DCN41_NUM_PIPES) {
				vblInvalidateOtg(sl.otg);
				amdgpu::smu_dal_clear_pipe_display_clocks(sl.otg);
			}
			if (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES && sl.partnerPipe != sl.otg) {
				amdgpu::smu_dal_clear_pipe_display_clocks(sl.partnerPipe);
			}
			if (sl.displayIndex >= 1u && sl.displayIndex <= GARNET_DISP_INDEX_MAX) {
				// Transition persistent slot offline in place (never call synchronous
				// terminate() on unplug, S3, or S5), deferring WindowServer connect-change
				// until DCN/CRB/HPO/DMUB teardown finishes so primary modeset cannot interleave.
				if (GarnetDisplayNub::quiesce(sl.displayIndex, /*notifyOs=*/!forPowerEvent,
				                              /*deferConnectNotify=*/true) &&
				    deferredNotifyCount < kMaxSecondarySlots) {
					deferredNotify[deferredNotifyCount++] = sl.displayIndex;
				}
				anyNubQuiesced = true;
				(void)teardownSecondaryPlane(owner, sl.displayIndex);
			}
			const uint32_t rollbackPipe = (sl.hubp < rdna4det::kNumPipes) ? sl.hubp : sl.otg;
			const uint32_t rollbackPartner = (sl.odmCombined && sl.partnerPipe < rdna4det::kNumPipes &&
			                                  sl.partnerPipe != rollbackPipe)
			                                     ? sl.partnerPipe
			                                     : rdna4multi::kPipeNone;
			if (owner && rollbackPipe < rdna4det::kNumPipes) {
				// Release DET_SIZE_CURRENT -> 0 while OTG is still ticking and HUBP is blanked/drained.
				rollback_blanked_secondary_det_hw(owner, rollbackPipe);
				if (rollbackPartner < rdna4det::kNumPipes) {
					rollback_blanked_secondary_det_hw(owner, rollbackPartner);
				}
			}
			if (owner && sl.otg < DCN41_NUM_PIPES) {
				// Tear down EMP, HPO stream, and OTG strictly BEFORE DSC/DSCCLK/ODM teardown
				// inside disable_secondary_link_hw(), then release software ODM gamma ownership.
				const bool linkOffOk = disable_secondary_link_hw(
				    owner, sl.route, sl.otg, sl.route.dig, primaryOtg,
				    sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate,
				    sl.mode.dpLanes,
				    sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl,
				    sl.mode.dscEnabled,
				    rollbackPipe,
				    rollbackPartner,
				    sl.hpoSe,
				    sl.hpoLe);
				if (rollbackPartner < rdna4det::kNumPipes) {
					(void)garnet::dcn::sharedDisplayGammaController().releaseOdmPartner(rollbackPartner);
				}
				if (!linkOffOk) {
					RDNA4LOG("multi-display: disable_secondary_link_hw failed on OTG%u; continuing DET rollback",
					         sl.otg);
					if (owner->s3SuspendedOrQuarantined()) break;
				}
			}
			if (owner && rollbackPipe < rdna4det::kNumPipes) {
				rollback_secondary_det_hw(owner, rollbackPipe);
				if (rollbackPartner < rdna4det::kNumPipes) {
					rollback_secondary_det_hw(owner, rollbackPartner);
				}
			}
			logUnplugDiag("post-slot", sl.otg);
		}
		if (refreshPipes && anyNubQuiesced) {
			(void)rdna4disp_refresh_pipes();
		}
		for (uint32_t i = 0u; i < deferredNotifyCount; ++i) {
			GarnetDisplayNub::notifyConnectChange(deferredNotify[i]);
		}
		sync_secondary_df_cstate_hold(owner);
		if (tearCount > 0u) logUnplugDiag("post-df", toTear[0].otg);
		if (!forPowerEvent && tearCount > 0u && owner && !owner->s3SuspendedOrQuarantined() &&
		    !garnet_primary_fb_transitions_blocked() && !displayTransitionBusy()) {
			if (const auto *dev = owner->deviceContext()) {
				(void)amdgpu::smu_dal_lower_display_clocks_to_floors(*dev);
			}
			schedule_sec_pm_sync_async();
		}
	};
	const auto *dev = (tearCount > 0u && owner) ? owner->deviceContext() : nullptr;
	if (dev) {
		amdgpu::ScopedDfCstateGuard tearDfCstateGuard(dev);
		amdgpu::ScopedGfxOffGuard tearGfxOffGuard(*dev);
		runTeardown();
	} else {
		runTeardown();
	}
}

void teardown_active_secondary(GarnetDriver *owner, bool refreshPipes, bool forPowerEvent = false) {
	teardown_secondary_slots(owner, 0xFFFFFFFFu, refreshPipes, forPowerEvent);
}

__attribute__((noinline))
bool probe_secondary_dp_sink(GarnetDriver *owner,
                             const rdna4hdmiauto::SecondaryRoute &cand,
                             uint8_t *edid,
                             size_t maxBlocks,
                             uint32_t *edidLenOut,
                             rdna4aux::DpcdCaps *dpcdOut,
                             rdna4hdmiauto::SecondaryFallbackLadder *ladderOut) {
	*edidLenOut = 0u;
	*dpcdOut = rdna4aux::DpcdCaps {};
	rdna4hdmiauto::reset_fallback_ladder(ladderOut);
	if (!edid || maxBlocks == 0u) {
		ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
		return false;
	}
	if (maxBlocks > rdna4edidmodes::MaxBlocks) maxBlocks = rdna4edidmodes::MaxBlocks;

	SecDpHwCookie ck { owner, rdna4hdmiauto::active_output_for_route(cand, false), nullptr, 0u, 0u };
	const rdna4aux::Io auxIo = make_sec_aux_io(&ck);
	const rdna4ddcpad::DdcPadHw padHw = make_sec_pad_hw(&ck);

	// 1. Short exclusive lease ONLY for shared GPIO AUX pad routing restoration.
	{
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			ladderOut->failReason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		(void)rdna4hpd::restore_aux_routing(padHw, auxIo, cand.auxLine, cand.hpd);
	}

	// 2. Shared fast lease for secondary AUX EDID + DPCD transactions so primary scanout
	//    and IH VBL/HPD ACKs continue concurrently without exclusive lease stalls.
	{
		rdna4_display_fast_txn fastTxn(false);
		if (!fastTxn.ok) {
			ladderOut->failReason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		size_t edidBytesRead = 0u;
		const uint32_t er = rdna4aux::readEdidOverAux(auxIo, cand.auxLine, cand.hpd, edid, maxBlocks, &edidBytesRead);
		if (er != rdna4aux::kOk || edidBytesRead < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
			ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
			return false;
		}
		const size_t capBytes = maxBlocks * rdna4edidmodes::BlockSize;
		const size_t clamped = (edidBytesRead > capBytes) ? capBytes : edidBytesRead;
		*edidLenOut = static_cast<uint32_t>(clamped - (clamped % rdna4edidmodes::BlockSize));
		if (*edidLenOut < capBytes) bzero(edid + *edidLenOut, capBytes - *edidLenOut);

		if (rdna4aux::readDpcdCaps(auxIo, cand.auxLine, cand.hpd, dpcdOut) != rdna4aux::kOk || !dpcdOut->valid) {
			ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
			return false;
		}
	}

	*dpcdOut = rdna4secdp::apply_board_cap_to_dpcd(*dpcdOut, cand.maxLinkRateMbps);
	uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
	(void)resolve_live_dpref_clk_hz(owner, garnet_primary_fb_active_otg(), &maxDispKhz, &maxDppKhz);
	rdna4secdp::build_sec_dp_cold_ladder_into(
	    edid, *edidLenOut, *dpcdOut, cand.maxLinkRateMbps, ladderOut,
	    uhbr_boot_arg_allowed(), dp_dsc_boot_arg_allowed(), maxDispKhz, maxDppKhz);
	return ladderOut->count > 0u && ladderOut->modes[0].ok;
}

__attribute__((noinline))
bool probe_secondary_hdmi_sink(GarnetDriver *owner,
                               rdna4hdmiauto::SecondaryRoute *cand,
                               uint8_t *edid,
                               size_t maxBlocks,
                               uint32_t *edidLenOut,
                               rdna4hdmiauto::ScdcProbe *scdcOut,
                               rdna4hdmiauto::SecondaryFallbackLadder *ladderOut) {
	*edidLenOut = 0u;
	*scdcOut = rdna4hdmiauto::ScdcProbe {};
	rdna4hdmiauto::reset_fallback_ladder(ladderOut);
	if (!cand || !edid || maxBlocks == 0u) {
		ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
		return false;
	}
	if (maxBlocks > rdna4edidmodes::MaxBlocks) maxBlocks = rdna4edidmodes::MaxBlocks;

	uint32_t es = RDNA4DR_BUSY;
	size_t edidBytes = 0u;
	bool segNack = false;
	{
		rdna4_display_txn txn(rdna4peer::kLeaseLocalDisplay);
		if (!txn.ok) {
			ladderOut->failReason = rdna4hdmiauto::Reason::Busy;
			return false;
		}
		es = dcn_ddc_edid_read_blocks(cand->ddcLine, edid, maxBlocks, &edidBytes, &segNack);
	}
	if (es != RDNA4DR_OK || edidBytes < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		RDNA4LOG("multi-display: DDC%u EDID read failed (status %u bytes=%zu)", cand->ddcLine, es, edidBytes);
		ladderOut->failReason = rdna4hdmiauto::Reason::BadEdid;
		return false;
	}
	const size_t capBytes = maxBlocks * rdna4edidmodes::BlockSize;
	const size_t clamped = (edidBytes > capBytes) ? capBytes : edidBytes;
	const uint32_t edidLen = static_cast<uint32_t>(clamped - (clamped % rdna4edidmodes::BlockSize));
	if (edidLen < capBytes) bzero(edid + edidLen, capBytes - edidLen);
	*edidLenOut = edidLen;
	if (segNack) {
		RDNA4LOG("multi-display: DDC%u segment pointer 0x30 NACK; fell back to %u B", cand->ddcLine, edidLen);
	}

	// Probe VESA DP++ dual-mode register block at I2C 0x40 (enables TMDS_OEN on Type-2 adapters
	// and falls back to conservative Type-1 165 MHz cap when cand->isPassiveDpPlus is true and
	// 0x40 NACKs; leaves native HDMI monitors untouched when 0x40 NACKs).
	rdna4dppp::DpDualModeCaps dm {};
	if (probeDpDualModeLine(owner, cand->ddcLine, cand->isPassiveDpPlus, &dm) && dm.passiveDpPlus) {
		cand->isPassiveDpPlus = true;
		cand->dpDualMode = dm;
	} else if (!cand->isPassiveDpPlus) {
		cand->dpDualMode = rdna4dppp::DpDualModeCaps {};
	}

	scdcOut->attempted = true;
	uint64_t scdcWords[13] {};
	const uint64_t scdcArg = static_cast<uint64_t>(cand->ddcLine) |
	                         (static_cast<uint64_t>(RDNA4DR_SCDC_SINK_VERSION) << 8) | (1ULL << 16);
	if (scdcRead(scdcArg, scdcWords, 13u) == RDNA4DR_OK) {
		uint8_t scdcBytes[RDNA4DR_SCDC_LEN_MAX] {};
		rdna4dr_scdc_extract(scdcWords, scdcBytes);
		scdcOut->readable = true;
		scdcOut->sinkVersion = scdcBytes[0];
	}

	rdna4hdmiauto::build_hdmi_fallback_ladder_into(
	    edid, edidLen, *scdcOut, /*preferAbi2Profile=*/false, ladderOut,
	    cand->isPassiveDpPlus ? &cand->dpDualMode : nullptr, hdmiY420LatchedOn());
	return ladderOut->count > 0u && ladderOut->modes[0].ok;
}

__attribute__((noinline))
bool publish_secondary_plane_and_nub(GarnetDriver *owner,
                                     const rdna4hdmiauto::SecondaryRoute &route,
                                     const rdna4multi::PipeTuple &secPipe,
                                     uint32_t primaryOtg,
                                     const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                     uint8_t trainedRate,
                                     bool allowFrl,
                                     const rdna4mhdml::SolvedHead *solvedSec,
                                     uint32_t dchubRefClkKhz,
                                     const rdna4aux::DpcdCaps &dpcd,
                                     const rdna4hdmiauto::ScdcProbe &scdc,
                                     const uint8_t *edid,
                                     uint32_t edidLen,
                                     uint32_t displayIndex,
                                     rdna4hdmiauto::Reason *failReasonOut) {
	if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::Ok;

	SecondaryPlaneDmlInput dmlIn {};
	if (solvedSec && solvedSec->valid && solvedSec->hubpRegs[0].valid) {
		dmlIn.dmlHubp = &solvedSec->hubpRegs[0];
		dmlIn.dmlTtu = &solvedSec->ttu[0];
		dmlIn.dchubRefClkKhz = dchubRefClkKhz;
	}
	dmlIn.planeDepth = 0;
	dmlIn.isDp = route.isDp;
	dmlIn.isHdmiFrl = !route.isDp && !route.isPassiveDpPlus && allowFrl && !mode.useYCbCr420 &&
	                  (mode.pixelClockKhz > rdna4hdmiauto::kHdmiTmdsSafeCeilingKhz || mode.dscEnabled);
	dmlIn.outputYCbCr420 = !route.isDp && !dmlIn.isHdmiFrl && mode.useYCbCr420;
	dmlIn.linkBpc = mode.bpc ? mode.bpc : 8u;
	dmlIn.dpLanes = route.isDp ? mode.dpLanes : 0u;
	dmlIn.dpLinkRate = route.isDp ? (trainedRate ? trainedRate : mode.dpLinkRate) : 0u;
	dmlIn.dscSlices = mode.dscEnabled ? mode.dscSlices : 0u;
	dmlIn.dscBppX16 = mode.dscEnabled ? mode.dscBppX16 : 0u;

	const uint32_t solvedDet = (solvedSec && solvedSec->valid && solvedSec->detSegments[0] > 0u)
	                               ? solvedSec->detSegments[0]
	                               : secPipe.detSegsPrimary;

	// 1. Allocate VRAM A/B buffers and bring up the secondary HUBP/DPP/MPC scanout plane.
	SecondaryPlaneInfo plane {};
	const rdna4secplane::Status plSt = bringupSecondaryPlane(
	    owner, displayIndex, secPipe.hubp, secPipe.otg, primaryOtg,
	    mode.timing, solvedDet, &plane, &dmlIn);
	if (plSt != rdna4secplane::Status::Ok) {
		RDNA4LOG("multi-display: secondary plane bringup failed on pipe=%u otg=%u (%s)",
		         secPipe.hubp, secPipe.otg, rdna4secplane::status_name(plSt));
		if (failReasonOut) *failReasonOut = plSt == rdna4secplane::Status::MmioUnavailable
		    ? rdna4hdmiauto::Reason::MmioUnavailable : rdna4hdmiauto::Reason::PipeBringupFailed;
		return false;
	}

	// 2. Build dynamic ABI 3 GarnetDispSnap and publish GarnetDisplayNub under IOPCIDevice.
	const uint64_t totalPx = static_cast<uint64_t>(plane.hTotal) * static_cast<uint64_t>(plane.vTotal);
	const size_t maxEdidBytes = rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize;
	if (totalPx == 0ULL || !edid || edidLen < rdna4edidmodes::BlockSize ||
	    (edidLen % rdna4edidmodes::BlockSize) != 0u || edidLen > maxEdidBytes) {
		(void)teardownSecondaryPlane(owner, displayIndex);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::NubPublishFailed;
		return false;
	}

	GarnetDispSnap snap {};
	snap.index = displayIndex;
	snap.otg = plane.otg;
	snap.ddcLine = route.ddcLine;
	snap.w = plane.width;
	snap.h = plane.height;
	snap.pitchBytes = plane.pitchBytes;
	snap.fmt = GARNET_DISP_FMT_ARGB8888;
	snap.refresh1616 = static_cast<uint32_t>((plane.pixHz << 16) / totalPx);
	snap.pixHz = plane.pixHz;
	snap.aperPhys = plane.aperPhysA;
	snap.aperLen = plane.frameBytes;
	snap.mcA = plane.mcA;
	snap.mcB = plane.mcB;
	const uint32_t snapEdidLen = (edidLen > GARNET_DISP_EDID_BYTES) ? GARNET_DISP_EDID_BYTES : edidLen;
	snap.edidLen = snapEdidLen;
	memcpy(snap.edid, edid, snapEdidLen);

	SecondarySlotLinkInfo linkInfo {};
	linkInfo.isDp = route.isDp;
	linkInfo.isHdmiMode = mode.isHdmiMode;
	linkInfo.linkBpc = mode.bpc ? mode.bpc : 8u;
	linkInfo.hdrActive = mode.hdrEnabled;
	linkInfo.dig = static_cast<uint8_t>(secPipe.dig);
	linkInfo.link = route.link;
	linkInfo.hpd = route.hpd;
	linkInfo.ddcLine = route.ddcLine;
	linkInfo.auxLine = route.auxLine;
	linkInfo.trainedLinkRate = trainedRate ? trainedRate : mode.dpLinkRate;
	linkInfo.dpcd = dpcd;
	linkInfo.hdmiCaps = mode.caps;
	linkInfo.scdc = scdc;
	linkInfo.fullEdid = edid;
	linkInfo.fullEdidLen = edidLen;
	rdna4dal::ClockSnapshot clkSnap {};
	if (dcn_dal_clock_snapshot(&clkSnap)) {
		if (clkSnap.dispclk.count > 0u && clkSnap.dispclk.count <= rdna4dal::kDpmMaxLevels) {
			linkInfo.maxDispClkKhz = clkSnap.dispclk.kHz[clkSnap.dispclk.count - 1u];
		}
		if (clkSnap.dppclk.count > 0u && clkSnap.dppclk.count <= rdna4dal::kDpmMaxLevels) {
			linkInfo.maxDppClkKhz = clkSnap.dppclk.kHz[clkSnap.dppclk.count - 1u];
		}
	}

	if (!GarnetDisplayNub::publishDynamic(owner, snap, plane.hTotal, plane.vTotal, route.isDp, &linkInfo)) {
		RDNA4LOG("multi-display: GarnetDisplayNub publish failed for index=%u otg=%u", displayIndex, plane.otg);
		(void)teardownSecondaryPlane(owner, displayIndex);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::NubPublishFailed;
		return false;
	}

	// 3. Wait briefly for GarnetFramebuffer to match our nub, then refresh multi-pipe table.
	for (uint32_t waitedMs = 0u; waitedMs < 1500u; waitedMs += 25u) {
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) break;
		if (IOService *fb = GarnetDisplayNub::framebufferOf(displayIndex)) {
			fb->release();
			break;
		}
		IOSleep(25);
	}
	// Avoid synchronous requestProbe(1) inside S3 resume / PM callbacks where
	// IOFramebuffer::checkPowerWork() may hold IOGraphics locks and invoke
	// GarnetDisplayPipe::fb_notify (AB-BA deadlock with IOGraphicsAccelerator2).
	const bool pipesRefreshed = rdna4disp_pipe_adopted();
	if (pipesRefreshed) {
		rdna4disp_refresh_pipes_async();
	}
	RDNA4LOG("multi-display: index=%u otg=%u hubp=%u %s published (%ux%u, pipesRefreshed=%u)",
	         displayIndex, plane.otg, plane.pipe, route.isDp ? "DP" : "HDMI",
	         plane.width, plane.height, pipesRefreshed ? 1u : 0u);
	return true;
}

// Execute bounded secondary bringup (DP or HDMI) routed through AtomBIOS topology,
// joint DML 2.1 plan, link bringup, dcn_secondary_plane.cpp, and GarnetDisplayNub.
__attribute__((noinline))
rdna4hdmiauto::Reason bringup_route(GarnetDriver *owner,
                                    const rdna4hdmiauto::SecondaryRoute &route,
                                    uint32_t displayIndex,
                                    uint32_t targetDisplayId,
                                    uint32_t primaryOtg,
                                    const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                                    const rdna4hdmiauto::ScdcProbe &scdc,
                                    const rdna4aux::DpcdCaps &dpcd,
                                    bool allowFrl,
                                    const rdna4secdp::HpoEncoderExclusion &hpoExcl,
                                    const rdna4mhdml::JointPlan &jointPlan,
                                    const uint8_t *edid,
                                    uint32_t edidLen,
                                    bool *hubpAndNubReadyOut,
                                    uint8_t *trainedRateOut,
                                    rdna4multi::PipeTuple *secPipeOut,
                                    uint32_t *hpoSeOut = nullptr,
                                    uint32_t *hpoLeOut = nullptr) {
	if (hubpAndNubReadyOut) *hubpAndNubReadyOut = false;
	if (trainedRateOut) *trainedRateOut = 0u;
	if (secPipeOut) *secPipeOut = rdna4multi::PipeTuple {};
	if (hpoSeOut) *hpoSeOut = 0xFFFFFFFFu;
	if (hpoLeOut) *hpoLeOut = 0xFFFFFFFFu;
	amdgpu::BringupContext *ctx = owner ? owner->bringupContext() : nullptr;
	if (!ctx) return rdna4hdmiauto::Reason::PrimaryNotReady;

	const rdna4multi::PipeTuple *secPipe = rdna4mhdml::find_pipe_tuple(jointPlan, targetDisplayId);
	const rdna4mhdml::SolvedHead *solvedSec = rdna4mhdml::find_solved_head(jointPlan, targetDisplayId);
	if (!secPipe || !solvedSec) return rdna4hdmiauto::Reason::PipeBringupFailed;
	if (secPipeOut) *secPipeOut = *secPipe;

	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return rdna4hdmiauto::Reason::Busy;
	}

	const auto *dev = owner->deviceContext();
	if (!dev) return rdna4hdmiauto::Reason::PrimaryNotReady;
	amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
	amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
	SecondaryModesetHpdGuard hpdGuard(route.hpd);
	uint8_t trainedRate = mode.dpLinkRate;
	uint32_t trainedHpoSe = 0xFFFFFFFFu;
	uint32_t trainedHpoLe = 0xFFFFFFFFu;
	bool linkIsFrl = false;

	// 1. Train/enable the secondary link BEFORE mutating multi-head CRB/DET so a cold-start
	//    link failure never leaves secondary DET dirty or triggers collateral primary fallback.
	if (route.isDp) {
		// 1a. Secondary DisplayPort cold-start bringup on allocated OTG/DIG/PHY (DIO 8b/10b or HPO UHBR).
		rdna4hdmiauto::SecondaryRoute resolved = route;
		resolved.otg = static_cast<uint8_t>(secPipe->otg);
		resolved.dig = static_cast<uint8_t>(secPipe->dig);

		uint32_t maxDispKhz = 0u;
		uint32_t maxDppKhz = 0u;
		const uint32_t dprefClkHz =
		    resolve_live_dpref_clk_hz(owner, primaryOtg, &maxDispKhz, &maxDppKhz);

		const bool wantHpo = rdna4aux::isUhbrRateCode(mode.dpLinkRate);
		rdna4secdp::SecDpBringupOptions dpOpts {};
		dpOpts.primaryPipe = secPipe->hubp;
		dpOpts.hpoExclusion = hpoExcl;

		SecDpLeaseHolder lease;
		SecDpHwCookie ck {
			owner,
			rdna4secdp::make_secondary_dp_output(
			    resolved, wantHpo, resolved.otg & 3u, resolved.link & 3u),
			&lease,
			maxDispKhz,
			maxDppKhz,
		};
		const rdna4modeset::Hw dpHw = make_sec_dp_hw(&ck);
		rdna4hdmiauto::SecondaryDpBringupDiag diag {};
		const bool dpOk = rdna4secdp::bringup_secondary_dp_link_ex(
		    dpHw, resolved, dpcd, mode, dprefClkHz, &trainedRate, &diag,
		    &solvedSec->globalSync, &dpOpts);
		lease.release();
		if (!dpOk) {
			if (diag.fault.lost) {
				RDNA4LOG("multi-display: DP OTG%u DIG%u stopped at %s, unreadable seg%u+%#x",
				         resolved.otg, resolved.dig, rdna4hdmiauto::sec_dp_fail_stage_name(diag.stage),
				         diag.fault.segment, diag.fault.offset);
				return rdna4hdmiauto::Reason::MmioUnavailable;
			}
			RDNA4LOG("multi-display: DP secondary link bringup failed stage=%s OTG%u DIG%u AUX%u dpref=%uHz "
			         "pg=%#x dtb=%#x optcClk=%#x otgClk=%#x otgCtrl=%#x beCntl=%#x fifo=%#x vid=%#x dpcd=%u(%#02x/%#02x/%#02x)",
			         rdna4hdmiauto::sec_dp_fail_stage_name(diag.stage),
			         resolved.otg, resolved.dig, resolved.auxLine, diag.dprefClkHz,
			         diag.domainPgStatus, diag.dtbclkPCntl, diag.optcInClkCtrl,
			         diag.otgClkCtrl, diag.otgControl, diag.digBeCntl,
			         diag.digFifoCtrl0, diag.dpVidStreamCntl,
			         diag.dpcdStatusValid ? 1u : 0u,
			         diag.dpcdLane01Status, diag.dpcdLane23Status, diag.dpcdLaneAlignStatus);
			return rdna4hdmiauto::Reason::PipeBringupFailed;
		}
		if (trainedRateOut) *trainedRateOut = trainedRate;
		trainedHpoSe = diag.hpoSe;
		trainedHpoLe = diag.hpoLe;
		if (hpoSeOut) *hpoSeOut = trainedHpoSe;
		if (hpoLeOut) *hpoLeOut = trainedHpoLe;
		RDNA4LOG("multi-display: DP secondary link trained %s rate=%#x lanes=%u dsc=%u on OTG%u DIG%u PHY%u AUX%u (%ux%u@%ukHz, dpref=%uHz)",
		         rdna4aux::isUhbrRateCode(trainedRate) ? "UHBR" : "8b/10b",
		         trainedRate, mode.dpLanes, mode.dscEnabled ? 1u : 0u,
		         resolved.otg, resolved.dig, resolved.link, resolved.auxLine,
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz, dprefClkHz);
	} else {
		// 1b. Secondary HDMI bringup enforcing single-FRL-encoder silicon limit.
		rdna4hdmi::HdmiModePlan hdmiPlan = rdna4hdmi::plan_hdmi_mode(
		    mode.timing, mode.caps, scdc, mode.bpc, /*hdr10=*/false, allowFrl,
		    mode.dscEnabled ? mode.dscBppX16 : hdmiDscForcedBppX16(),
		    /*allowDualDsc=*/false, /*singlePipeMaxClkKhz=*/0u, hdmiAllmEnabled(), hdmiY420LatchedOn());
		if (hdmiPlan.status != rdna4hdmi::HdmiPlanStatus::Ok) {
			RDNA4LOG("multi-display: plan_hdmi_mode rejected %ux%u@%ukHz (status=%u allowFrl=%u)",
			         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
			         static_cast<unsigned>(hdmiPlan.status), allowFrl ? 1u : 0u);
			return (hdmiPlan.status == rdna4hdmi::HdmiPlanStatus::FrlDisabled ||
			        hdmiPlan.status == rdna4hdmi::HdmiPlanStatus::FrlNotSupportedBySink)
			           ? rdna4hdmiauto::Reason::FrlUnsupported
			           : rdna4hdmiauto::Reason::NoSafeMode;
		}
		rdna4modeset::ModeGeometry hdmiSyncGeom {};
		hdmiSyncGeom.enableResize = false;
		hdmiSyncGeom.globalSync = &solvedSec->globalSync;
		hdmiPlan.geom = &hdmiSyncGeom;
		hdmiPlan.detachedPlane = true;

		rdna4hdmi::HdmiRoute hRoute {};
		hRoute.otg = secPipe->otg;
		hRoute.dig = secPipe->dig;
		hRoute.link = route.link;
		hRoute.hpd = route.hpd;
		hRoute.ddcLine = route.ddcLine;
		hRoute.pllIdx = route.pll;

		// Cold-start secondary HDMI: prior link was never active, so prior.pixelClockKhz=0
		// ensures rollback disables clocks/PHY instead of re-enabling an inactive link.
		rdna4hdmi::HdmiPriorLink prior {};
		prior.transport = rdna4hdmi::HdmiTransport::None;
		prior.pixelClockKhz = 0u;
		prior.bpc = 8u;
		prior.scdcPresent = mode.caps.scdcPresent && scdc.readable;

		rdna4hdmi::AviInfoParams avi {};
		avi.encoding = hdmiPlan.pixelEncoding;
		avi.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
		avi.quantRange = (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420)
		                     ? rdna4hdmi::HdmiQuantRange::Limited
		                     : rdna4hdmi::HdmiQuantRange::Full;
		avi.vic = rdna4edidmodes::matchCtaVic(mode.timing);

		const rdna4hdmi::HdmiSwitchResult sw =
		    switchHdmiRefreshRate(owner, hRoute, mode.timing, hdmiPlan, prior, avi, nullptr, /*coldStart=*/true);
		if (sw.status != rdna4hdmi::HdmiSwitchStatus::Ok) {
			if (sw.fault.lost) return rdna4hdmiauto::Reason::MmioUnavailable;
			return (sw.status == rdna4hdmi::HdmiSwitchStatus::ClockDmubFailed)
			           ? rdna4hdmiauto::Reason::DmubFailed
			           : rdna4hdmiauto::Reason::PipeBringupFailed;
		}
		linkIsFrl = (sw.activeTransport == rdna4hdmi::HdmiTransport::HdmiFrl);
		RDNA4LOG("multi-display: HDMI secondary link trained on OTG%u DIG%u DDC%u (%ux%u@%ukHz, %ubpc %s SDR)",
		         secPipe->otg, secPipe->dig, route.ddcLine,
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
		         static_cast<unsigned>(hdmiPlan.bpc ? hdmiPlan.bpc : 8u),
		         (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420) ? "YCbCr420" : "RGB444");
	}

	// 2. Program multi-head CRB/DET budget only once the secondary link is live.
	//    The newly brought-up secondary HUBP is not unblanked until Step 3, so defer
	//    DET_SIZE_CURRENT verification for that pipe until bringup_secondary_plane Step 6c.
	const uint32_t deferredCurMask =
	    (secPipe->hubp < rdna4det::kNumPipes) ? (1u << secPipe->hubp) : 0u;
	const rdna4det::Status crbSt = applyMultiHeadCrbPlan(owner, jointPlan.topoPlan, deferredCurMask);
	if (crbSt != rdna4det::kOk) {
		RDNA4LOG("multi-display: applyMultiHeadCrbPlan failed (status=%u); rolling back secondary link",
		         static_cast<unsigned>(crbSt));
		rollback_blanked_secondary_det_hw(owner, secPipe->hubp);
		if (!disable_secondary_link_hw(owner, route, secPipe->otg, secPipe->dig, primaryOtg,
		                               trainedRate, mode.dpLanes, linkIsFrl,
		                               mode.dscEnabled, secPipe->hubp, 0xFFFFFFFFu,
		                               trainedHpoSe, trainedHpoLe)) {
			return rdna4hdmiauto::Reason::MmioUnavailable;
		}
		rollback_secondary_det_hw(owner, secPipe->hubp);
		return rdna4hdmiauto::Reason::CrbBudgetInsufficient;
	}

	// 3. Bring up secondary scanout plane and publish GarnetDisplayNub on distinct displayIndex.
	rdna4hdmiauto::Reason pubFail = rdna4hdmiauto::Reason::Ok;
	const bool ready = publish_secondary_plane_and_nub(
	    owner, route, *secPipe, primaryOtg, mode, trainedRate, allowFrl,
	    solvedSec, jointPlan.dchubRefClkKhz, dpcd, scdc, edid, edidLen, displayIndex, &pubFail);
	if (!ready && pubFail != rdna4hdmiauto::Reason::MmioUnavailable) {
		amdgpu::smu_dal_clear_pipe_display_clocks(secPipe->otg);
		// Zero blanked HUBP DET while OTG is still ticking so DET_SIZE_CURRENT drains to 0 cleanly.
		rollback_blanked_secondary_det_hw(owner, secPipe->hubp);
		if (!disable_secondary_link_hw(owner, route, secPipe->otg, secPipe->dig, primaryOtg,
		                               trainedRate, mode.dpLanes, linkIsFrl,
		                               mode.dscEnabled, secPipe->hubp, 0xFFFFFFFFu,
		                               trainedHpoSe, trainedHpoLe)) {
			return rdna4hdmiauto::Reason::MmioUnavailable;
		}
		rollback_secondary_det_hw(owner, secPipe->hubp);
		if (owner && !owner->s3SuspendedOrQuarantined() &&
		    !garnet_primary_fb_transitions_blocked() && !displayTransitionBusy()) {
			if (const auto *dev = owner->deviceContext()) {
				(void)amdgpu::smu_dal_lower_display_clocks_to_floors(*dev);
			}
		}
	}
	if (hubpAndNubReadyOut) *hubpAndNubReadyOut = ready;
	return ready ? rdna4hdmiauto::Reason::Ok : pubFail;
}

struct PrimaryPlanContext {
	uint32_t primaryOtg { 0u };
	uint32_t priDetPipe { 0u };
	uint32_t priDig { 0xFFu };
	uint32_t priLink { 0xFFu };
	uint32_t priHpd { 0xFFu };
	rdna4hdmiauto::PrimaryPipeTopology priTopo {};
	rdna4hdmiauto::PrimaryLiveTiming priLive {};
	bool priIsHpo { false };
	uint8_t priHpoSe { 0xFFu };
	uint8_t priHpoLe { 0xFFu };
	bool priDscActive { false };
	uint8_t priDscSlicesH { 0u };
	uint16_t priDscBppX16 { 0u };
	bool primaryIsHdmiFrl { false };
	bool primaryIsYCbCr420 { false };
};

__attribute__((noinline))
void capture_primary_plan_context(GarnetDriver *owner, PrimaryPlanContext *out) {
	if (!out) return;
	*out = PrimaryPlanContext {};
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	rdna4aux::ActiveOutput priOut {};
	rdna4hdmiauto::PrimaryExclusion priEx {};
	const bool priFound = read_primary_exclusion(primaryOtg, &priOut, &priEx);
	const uint32_t priDig  = priEx.valid ? priEx.dig  : 0xFFu;
	const uint32_t priLink = priEx.valid ? priEx.link : 0xFFu;
	const uint32_t priHpd  = priEx.valid ? priEx.hpd  : 0xFFu;

	uint32_t priW = 0u, priH = 0u, priHTot = 0u, priVTot = 0u;
	uint32_t priHFront = 0u, priHSync = 0u, priVFront = 0u, priVSync = 0u;
	uint64_t priClkHz = 0ULL;
	struct dcn41_otg_timing priRawTiming {};
	if (primaryOtg < DCN41_NUM_PIPES &&
	    dcn41_otg_read_timing(&gDcn.d, primaryOtg, &priRawTiming) == DCN41_OK) {
		const rdna4hdmiauto::DecodedPrimaryOtgTiming dec = rdna4hdmiauto::decode_primary_otg_timing(
		    priRawTiming.w[DCN41_TW_H_TOTAL], priRawTiming.w[DCN41_TW_H_BLANK_START_END],
		    priRawTiming.w[DCN41_TW_H_SYNC_A], priRawTiming.w[DCN41_TW_V_TOTAL],
		    priRawTiming.w[DCN41_TW_V_BLANK_START_END], priRawTiming.w[DCN41_TW_V_SYNC_A]);
		priW      = dec.hActive;
		priH      = dec.vActive;
		priHTot   = dec.hTotal;
		priVTot   = dec.vTotal;
		priHFront = dec.hFront;
		priHSync  = dec.hSync;
		priVFront = dec.vFront;
		priVSync  = dec.vSync;
	}
	if (primaryOtg < DCN41_NUM_PIPES) {
		uint64_t dtoHz = 0ULL;
		if (rdna4lr_dp_clock(&gLr, primaryOtg, &dtoHz) &&
		    (priHTot == 0u || priVTot == 0u ||
		     rdna4hdmiauto::primary_pixel_clock_plausible_hz(dtoHz, priHTot, priVTot))) {
			priClkHz = dtoHz;
		}
	}
	if (priW == 0u || priH == 0u || priClkHz == 0ULL) {
		uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
		uint64_t liveClk = 0ULL;
		if (liveRaster(&ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &liveClk) != 0u) {
			if (priW == 0u || priH == 0u) {
				priW = ha; priH = va; priHTot = ht; priVTot = vt;
				priHFront = hf; priHSync = hs; priVFront = vf; priVSync = vs;
				if (priClkHz == 0ULL) priClkHz = liveClk;
			} else if (ht == priHTot && vt == priVTot) {
				if (priHFront == 0u) priHFront = hf;
				if (priHSync == 0u) priHSync = hs;
				if (priVFront == 0u) priVFront = vf;
				if (priVSync == 0u) priVSync = vs;
				if (priClkHz == 0ULL) priClkHz = liveClk;
			}
		}
	}
	uint32_t consoleRowBytes = 0u;
	if (owner) {
		uint64_t conOff = 0ULL, conLen = 0ULL;
		uint32_t cw = 0u, ch = 0u, crow = 0u;
		if (owner->consoleGeometry(&conOff, &conLen, &cw, &ch, &crow)) {
			consoleRowBytes = crow;
			if ((priW == 0u || priH == 0u) && cw >= 640u && ch >= 480u) {
				priW = cw;
				priH = ch;
				priHTot = cw + 160u;
				priVTot = ch + 62u;
				priHFront = 48u;
				priHSync = 32u;
				priVFront = 3u;
				priVSync = 6u;
			}
		}
	}
	const uint32_t priOptcSrc = (primaryOtg < DCN41_NUM_PIPES)
	    ? dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2OptcDataSrcSel +
	                          primaryOtg * rdna4modeset::kSeg2OdmStride)
	    : 0u;
	const rdna4hdmiauto::PrimaryPipeTopology priTopo =
	    rdna4hdmiauto::decode_primary_pipe_topology(primaryOtg, priOptcSrc);
	const uint32_t priDetPipe = (priTopo.primaryPipe < DCN41_NUM_PIPES) ? priTopo.primaryPipe : primaryOtg;

	uint32_t priPitchPx = 0u;
	if (priDetPipe < DCN41_NUM_PIPES) {
		const uint32_t pitchReg = dcn_rreg(
		    &gDcn, gDcn.seg[2] + rdna4secplane::kSeg2HubpReq0SurfPitch +
		               priDetPipe * rdna4secplane::kSeg2HubpStride);
		if (pitchReg != 0xFFFFFFFFu) {
			const uint32_t p = (pitchReg & 0x3FFFu) + 1u;
			if (p >= priW && p <= 32768u) priPitchPx = p;
		}
	}
	if (priPitchPx == 0u && consoleRowBytes >= priW * 4u && (consoleRowBytes % 4u) == 0u) {
		const uint32_t cp = consoleRowBytes / 4u;
		if (cp <= 32768u) priPitchPx = cp;
	}

	uint8_t priBpc = 8u;
	bool priIsHpo = false;
	uint8_t priHpoSe = 0xFFu;
	uint8_t priHpoLe = 0xFFu;
	bool priDscActive = false;
	uint8_t priDscSlicesH = 0u;
	uint16_t priDscBppX16 = 0u;
	bool primaryIsHdmiFrl = false;
	bool primaryIsYCbCr420 = false;
	if (priFound && priOut.isDp) {
		priIsHpo = priOut.isHpo && (priOut.hpoStreamEnc < 4u);
		priHpoSe = priIsHpo ? static_cast<uint8_t>(priOut.hpoStreamEnc) : 0xFFu;
		priHpoLe = (priIsHpo && priOut.hpoLinkEnc < 4u) ? static_cast<uint8_t>(priOut.hpoLinkEnc) : 0xFFu;
		const uint32_t priHpoPf = priIsHpo
		    ? dcn_rreg(&gDcn, gDcn.seg[2] + rdna4uhbr::kSeg2DpSym32Enc0PixFmt +
		                          priOut.hpoStreamEnc * rdna4uhbr::kSeg2HpoStride)
		    : 0xFFFFFFFFu;
		const uint32_t priDioPf = (!priIsHpo && priDig < 4u)
		    ? dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dp0PixelFormat +
		                          priDig * rdna4modeset::kSeg2DigStride)
		    : 0xFFFFFFFFu;
		bool streamDsc = false;
		rdna4secdp::decode_primary_dp_stream_format(priIsHpo, priHpoPf, priDioPf, &priBpc, &streamDsc);
		if (streamDsc && priTopo.primaryPipe < DCN41_NUM_PIPES) {
			const uint32_t dscBase = priTopo.primaryPipe * rdna4modeset::kSeg2DscStride;
			const uint32_t dscCfg0 = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dscc0Cfg0 + dscBase);
			const uint32_t dscPps1 = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dscc0Pps0 + dscBase + 1u);
			if (dscCfg0 != 0xFFFFFFFFu && dscPps1 != 0xFFFFFFFFu) {
				const uint32_t perOpp = ((dscCfg0 >> 4u) & 3u) + 1u;
				const uint32_t slices = priTopo.odmActive ? (perOpp * 2u) : perOpp;
				const uint16_t bppX16 = static_cast<uint16_t>(dscPps1 & 0x3FFu);
				const bool validSlices = (slices == 1u || slices == 2u || slices == 4u || slices == 8u);
				if (validSlices && bppX16 >= 128u && bppX16 <= 256u &&
				    priW >= slices * 2u && (priW % slices) == 0u) {
					priDscActive = true;
					priDscSlicesH = static_cast<uint8_t>(slices);
					priDscBppX16 = bppX16;
				}
			}
		}
	} else if (priFound && !priOut.isDp && priDig < 4u) {
		const uint32_t otgCtrl = (primaryOtg < DCN41_NUM_PIPES)
		    ? dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Otg0Control + primaryOtg * rdna4modeset::kSeg2OtgStride)
		    : 0xFFFFFFFFu;
		const bool otgOnHpo = (otgCtrl != 0xFFFFFFFFu) &&
		                      (((otgCtrl & DCN41_OTG_OUT_MUX_MASK) >> DCN41_OTG_OUT_MUX_SHIFT) == DCN41_OTG_OUT_MUX_HPO);
		if (otgOnHpo) {
			primaryIsHdmiFrl = true;
			const uint32_t dfmt = dcn_rreg(
			    &gDcn, gDcn.seg[2] + rdna4modeset::kSeg2OptcDataFmt + primaryOtg * rdna4modeset::kSeg2OdmStride);
			if (dfmt != 0xFFFFFFFFu && ((dfmt >> 4u) & 3u) != 0u && priTopo.primaryPipe < DCN41_NUM_PIPES) {
				const uint32_t dscBase = priTopo.primaryPipe * rdna4modeset::kSeg2DscStride;
				const uint32_t dscCfg0 = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dscc0Cfg0 + dscBase);
				const uint32_t dscPps0 = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dscc0Pps0 + dscBase);
				const uint32_t dscPps1 = dcn_rreg(&gDcn, gDcn.seg[2] + rdna4modeset::kSeg2Dscc0Pps0 + dscBase + 1u);
				if (dscCfg0 != 0xFFFFFFFFu && dscPps0 != 0xFFFFFFFFu && dscPps1 != 0xFFFFFFFFu) {
					const uint8_t ppsBpc = static_cast<uint8_t>((dscPps0 >> 28u) & 0x0Fu);
					if (ppsBpc == 8u || ppsBpc == 10u || ppsBpc == 12u) priBpc = ppsBpc;
					const uint32_t perOpp = ((dscCfg0 >> 4u) & 3u) + 1u;
					const uint32_t slices = priTopo.odmActive ? (perOpp * 2u) : perOpp;
					const uint16_t bppX16 = static_cast<uint16_t>(dscPps1 & 0x3FFu);
					const bool validSlices = (slices == 1u || slices == 2u || slices == 4u || slices == 8u);
					if (validSlices && bppX16 >= 128u && bppX16 <= 256u &&
					    priW >= slices * 2u && (priW % slices) == 0u) {
						priDscActive = true;
						priDscSlicesH = static_cast<uint8_t>(slices);
						priDscBppX16 = bppX16;
					}
				}
			}
		} else {
			const uint32_t hdmiCtrl = dcn_rreg(
			    &gDcn, gDcn.seg[2] + rdna4hdmi::kSeg2Dig0HdmiControl + priDig * rdna4modeset::kSeg2DigStride);
			if (hdmiCtrl != 0xFFFFFFFFu) {
				priBpc = rdna4hdmi::decode_hdmi_control_bpc(hdmiCtrl);
			}
			const uint32_t dfmt = dcn_rreg(
			    &gDcn, gDcn.seg[2] + rdna4modeset::kSeg2OptcDataFmt + primaryOtg * rdna4modeset::kSeg2OdmStride);
			if (dfmt != 0xFFFFFFFFu && (dfmt & 3u) == 2u) {
				primaryIsYCbCr420 = true;
			}
		}
	}
	const rdna4hdmiauto::PrimaryLiveTiming priLive = rdna4hdmiauto::normalize_primary_live_timing(
	    priFound ? priOut.isDp : true, priW, priH, priHTot, priVTot, priClkHz, priBpc,
	    priHFront, priHSync, priVFront, priVSync, priPitchPx);

	out->primaryOtg = primaryOtg;
	out->priDetPipe = priDetPipe;
	out->priDig = priDig;
	out->priLink = priLink;
	out->priHpd = priHpd;
	out->priTopo = priTopo;
	out->priLive = priLive;
	out->priIsHpo = priIsHpo;
	out->priHpoSe = priHpoSe;
	out->priHpoLe = priHpoLe;
	out->priDscActive = priDscActive;
	out->priDscSlicesH = priDscSlicesH;
	out->priDscBppX16 = priDscBppX16;
	out->primaryIsYCbCr420 = primaryIsYCbCr420;
	out->primaryIsHdmiFrl =
	    primaryIsHdmiFrl ||
	    (priFound && !priOut.isDp && !primaryIsYCbCr420 &&
	     priLive.pixelClockKhz > rdna4hdmiauto::kHdmiTmdsSafeCeilingKhz);
}

rdna4secdp::HpoEncoderExclusion build_hpo_exclusion(const PrimaryPlanContext &pctx,
                                                    const ActiveSecondarySlot *slots,
                                                    uint32_t slotCount,
                                                    uint32_t skipDisplayIndex = 0u) {
	rdna4secdp::HpoEncoderExclusion excl {};
	if (pctx.priIsHpo) {
		rdna4secdp::note_hpo_encoder_in_use(&excl, pctx.priHpoSe, pctx.priHpoLe);
	}
	for (uint32_t i = 0u; i < slotCount; ++i) {
		const ActiveSecondarySlot &sl = slots[i];
		if (!sl.active || sl.displayIndex == skipDisplayIndex || !sl.route.isDp) continue;
		const uint8_t effRate = sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate;
		if (rdna4aux::isUhbrRateCode(effRate) && sl.otg < 4u && sl.route.link < 4u) {
			rdna4secdp::note_hpo_encoder_in_use(&excl, sl.otg & 3u, sl.route.link & 3u);
		}
	}
	return excl;
}

rdna4secdp::HpoEncoderExclusion collect_live_hpo_exclusion(uint32_t skipDisplayIndex = 0u) {
	rdna4secdp::HpoEncoderExclusion excl {};
	rdna4aux::ActiveOutput priOut {};
	if (read_primary_output_ro(garnet_primary_fb_active_otg(), &priOut) &&
	    priOut.isDp && priOut.isHpo) {
		rdna4secdp::note_hpo_encoder_in_use(&excl, priOut.hpoStreamEnc, priOut.hpoLinkEnc);
	}
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			const ActiveSecondarySlot &sl = gActiveSlots[i];
			if (!sl.active || sl.displayIndex == skipDisplayIndex || !sl.route.isDp) continue;
			const uint8_t effRate = sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate;
			if (rdna4aux::isUhbrRateCode(effRate) && sl.otg < 4u && sl.route.link < 4u) {
				rdna4secdp::note_hpo_encoder_in_use(&excl, sl.otg & 3u, sl.route.link & 3u);
			}
		}
		IOLockUnlock(gAutoLock);
	}
	return excl;
}

bool read_live_hubp_surface_state(uint32_t otg, uint8_t *outBpp, uint8_t *outSw, bool *outDcc);

void populate_live_hubp_surface_on_spec(uint32_t otg, rdna4mhdml::HeadStreamSpec &sp) {
	uint8_t hwBpp = 4u, hwSw = 0u;
	bool hwDcc = false;
	if (!read_live_hubp_surface_state(otg, &hwBpp, &hwSw, &hwDcc)) return;
	if (hwSw != 0u && hwSw != 3u) return;
	if (hwDcc && hwSw != 3u) hwDcc = false;
	sp.srcBytesPerPixel = (hwBpp == 8u) ? 8u : 4u;
	sp.swizzleMode = hwSw;
	sp.dccEnable = hwDcc;
	sp.pitchPixels = rdna4mhdml::aligned_pitch_pixels(
	    sp.pitchPixels, sp.width, sp.srcBytesPerPixel, sp.swizzleMode);
}

rdna4mhdml::HeadStreamSpec build_primary_stream_spec(const PrimaryPlanContext &pctx) {
	rdna4mhdml::HeadStreamSpec sp {};
	sp.displayId = 1u;
	sp.isPrimary = true;
	sp.isDp = pctx.priLive.isDp;
	sp.isHdmiFrl = pctx.primaryIsHdmiFrl;
	sp.outputYCbCr420 = !pctx.priLive.isDp && !pctx.primaryIsHdmiFrl && pctx.primaryIsYCbCr420;
	sp.width = pctx.priLive.width;
	sp.height = pctx.priLive.height;
	sp.hTotal = pctx.priLive.hTotal;
	sp.vTotal = pctx.priLive.vTotal;
	sp.hFront = pctx.priLive.hFront;
	sp.hSync = pctx.priLive.hSync;
	sp.vFront = pctx.priLive.vFront;
	sp.vSync = pctx.priLive.vSync;
	sp.pixelClockKhz = pctx.priLive.pixelClockKhz;
	sp.pitchPixels = pctx.priLive.pitchPixels;
	sp.bpc = pctx.priLive.bpc;
	sp.dpLanes = pctx.priLive.isDp ? 4u : 0u;
	sp.dpLinkRate = 0u; // Auto-select minimum DP link rate fitting live timing/DSC
	if (pctx.priDscActive && pctx.priDscSlicesH > 0u && pctx.priDscBppX16 > 0u) {
		sp.dscSlices = pctx.priDscSlicesH;
		sp.dscBppX16 = pctx.priDscBppX16;
	}
	sp.cursorWidth = 64u;
	sp.preferredOtg = pctx.priDetPipe;
	sp.preferredPartnerPipe = pctx.priTopo.odmActive ? pctx.priTopo.partnerPipe : rdna4multi::kPipeNone;
	sp.dig = (pctx.priDig < 4u) ? pctx.priDig : rdna4multi::kPipeNone;
	sp.hpd = (pctx.priHpd < 4u) ? pctx.priHpd : 0u;
	sp.forceOdm2to1 = pctx.priTopo.odmActive;
	return sp;
}

rdna4mhdml::HeadStreamSpec build_secondary_stream_spec(uint32_t displayIndex,
                                                       const rdna4hdmiauto::SecondaryRoute &route,
                                                       uint32_t prefOtg,
                                                       const rdna4edidmodes::DetailedTiming &timing,
                                                       uint8_t bpc,
                                                       uint8_t dpLanes,
                                                       uint8_t dpRateCode,
                                                       bool isHdmiFrl,
                                                       int32_t planeDepth,
                                                       uint8_t dscSlices = 0u,
                                                       uint16_t dscBppX16 = 0u,
                                                       bool forceOdm2to1 = false,
                                                       uint32_t preferredPartnerPipe = rdna4multi::kPipeNone,
                                                       bool outputYCbCr420 = false) {
	rdna4mhdml::HeadStreamSpec sp {};
	sp.displayId = 1u + displayIndex;
	sp.isPrimary = false;
	sp.isDp = route.isDp;
	sp.isHdmiFrl = !route.isDp && isHdmiFrl;
	sp.outputYCbCr420 = !route.isDp && !isHdmiFrl && outputYCbCr420;
	sp.width = timing.width;
	sp.height = timing.height;
	sp.hTotal = timing.width + timing.hBlank;
	sp.vTotal = timing.height + timing.vBlank;
	sp.hFront = timing.hSyncOffset;
	sp.hSync = timing.hSyncWidth;
	sp.vFront = timing.vSyncOffset;
	sp.vSync = timing.vSyncWidth;
	sp.pixelClockKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ULL) / 1000ULL);
	sp.pitchPixels = rdna4secplane::aligned_pitch_px(timing.width);
	sp.bpc = (bpc == 10u || bpc == 12u) ? bpc : 8u;
	sp.dpLanes = route.isDp ? dpLanes : 0u;
	sp.dpLinkRate = route.isDp ? dpRateCode : 0u;
	if (dscSlices > 0u && dscBppX16 > 0u) {
		sp.dscSlices = dscSlices;
		sp.dscBppX16 = dscBppX16;
	}
	sp.cursorWidth = 64u;
	sp.preferredOtg = prefOtg;
	sp.preferredPartnerPipe = forceOdm2to1 ? preferredPartnerPipe : rdna4multi::kPipeNone;
	sp.forceOdm2to1 = forceOdm2to1;
	sp.dig = route.dig;
	sp.hpd = route.hpd;
	sp.planeDepth = planeDepth;
	return sp;
}

__attribute__((noinline))
uint32_t build_routes_from_vfct(GarnetDriver *owner,
                                uint32_t primaryOtg,
                                uint32_t priDig,
                                uint32_t priLink,
                                uint32_t priHpd,
                                rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes]) {
	rdna4atom::DisplayTopology atomTopo {};
	const uint8_t *romBytes = nullptr;
	uint32_t romSize = 0u;
	if (owner && owner->validatedVfctRom(&romBytes, &romSize) && romBytes && romSize > 0u) {
		if (rdna4atom::parse_display_topology(romBytes, romSize, atomTopo)) {
			RDNA4LOG("multi-display: AtomBIOS topology %u connectors (%u DP, %u HDMI, gpio_lut=%u)",
			         atomTopo.count, atomTopo.dpCount, atomTopo.hdmiCount, atomTopo.hasGpioLut ? 1u : 0u);
			for (uint32_t ci = 0u; ci < atomTopo.count && ci < rdna4atom::kMaxConnectors; ++ci) {
				const auto &c = atomTopo.connectors[ci];
				if (c.kind != rdna4atom::ConnectorKind::DisplayPort &&
				    c.kind != rdna4atom::ConnectorKind::UsbC &&
				    c.kind != rdna4atom::ConnectorKind::Edp &&
				    c.kind != rdna4atom::ConnectorKind::Hdmi &&
				    c.kind != rdna4atom::ConnectorKind::Dvi) {
					continue;
				}
				if (c.dig >= 4u || c.phy >= 4u || c.hpdIndex >= rdna4hpd::kMaxHpdPins || c.ddcLine >= 6u) {
					RDNA4LOG("multi-display: AtomBIOS connector[%u] exceeds DCN41 HW bounds "
					         "(dig=%u phy=%u hpd=%u ddc=%u); skipped",
					         ci, c.dig, c.phy, c.hpdIndex, c.ddcLine);
				}
			}
		}
	}
	return rdna4hdmiauto::build_secondary_routes_from_topology(
	    atomTopo.valid ? &atomTopo : nullptr, primaryOtg, priDig, priLink, priHpd, routes);
}

__attribute__((noinline))
bool plan_and_try_rung(GarnetDriver *owner,
                       const PrimaryPlanContext &pctx,
                       const ActiveSecondarySlot *activeSnap,
                       uint32_t activeSnapCount,
                       const rdna4hdmiauto::SecondaryRoute &cand,
                       uint32_t dispIdx,
                       uint32_t secPrefOtg,
                       const rdna4hdmiauto::HdmiNegotiatedMode &mode,
                       const rdna4hdmiauto::ScdcProbe &scdc,
                       const rdna4aux::DpcdCaps &dpcd,
                       uint32_t *preparedSecDetSegs,
                       bool probeStarted,
                       uint32_t probeGen,
                       uint32_t rung,
                       uint32_t ladderCount,
                       const uint8_t *edid,
                       uint32_t edidLen,
                       rdna4atom::FrlEncoderBudget &frlBudget,
                       ActiveSecondarySlot *slotOut,
                       rdna4hdmiauto::Reason *failReasonOut,
                       bool *abortLoopOut) {
	if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::PipeBringupFailed;
	if (abortLoopOut) *abortLoopOut = false;

	const bool allowFrl = !cand.isDp && !cand.isPassiveDpPlus && rdna4hdmiauto::allow_secondary_hdmi_frl(
	    frlBudget, pctx.primaryIsHdmiFrl, static_cast<uint8_t>(pctx.priDig), cand.dig,
	    hdmiFrlAllowedFor(cand.dig));
	const rdna4secdp::HpoEncoderExclusion hpoExcl =
	    build_hpo_exclusion(pctx, activeSnap, activeSnapCount);
	rdna4hdmiauto::HdmiNegotiatedMode effMode = mode;
	bool candIsFrl = !cand.isDp && allowFrl && !mode.useYCbCr420 &&
	                 (mode.pixelClockKhz > rdna4hdmiauto::kHdmiTmdsSafeCeilingKhz);
	if (cand.isDp && rdna4aux::isUhbrRateCode(effMode.dpLinkRate) &&
	    !rdna4secdp::resolve_secondary_hpo_encoders(secPrefOtg, cand.link, hpoExcl)) {
		const rdna4secdp::SecDpPlan dioPlan = rdna4secdp::plan_sec_dp_mode(
		    mode.timing, dpcd, cand.maxLinkRateMbps, 0u, 0u,
		    /*desiredBpc=*/8u, /*allowSdrBpcFallback=*/true,
			/*allowUhbr=*/false, dp_dsc_boot_arg_allowed(), /*allowDualDsc=*/false);
		if (!dioPlan.ok) {
			if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::NoSafeMode;
			return false;
		}
		rdna4secdp::apply_plan_to_negotiated_mode(mode.timing, dioPlan, false, &effMode);
	} else if (!cand.isDp) {
		const rdna4hdmi::HdmiModePlan coldPlan = rdna4hdmi::plan_hdmi_mode(
		    mode.timing, mode.caps, scdc, mode.bpc ? mode.bpc : 8u, /*hdr10=*/false,
		    allowFrl, hdmiDscForcedBppX16(), /*allowDualDsc=*/false, /*singlePipeMaxClkKhz=*/0u,
		    hdmiAllmEnabled(), hdmiY420LatchedOn());
		if (coldPlan.status == rdna4hdmi::HdmiPlanStatus::Ok) {
			candIsFrl = (coldPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
			effMode.useYCbCr420 = (coldPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
			effMode.tmdsCharRateKhz = coldPlan.tmdsCharRateKhz;
			effMode.needsTmdsScrambling = coldPlan.scrambling;
			effMode.dscEnabled = coldPlan.useDsc;
			effMode.dscSlices = coldPlan.useDsc ? coldPlan.dscSlicesH : 0u;
			effMode.dscBppX16 = coldPlan.useDsc ? coldPlan.dscBppX16 : 0u;
		}
	}

	// 1. Pre-flight joint multi-stream DML 2.1 across primary + active secondaries + candidate
	//    BEFORE touching any link, OTG, FAMS2, or CRB/DET register.
	rdna4mhdml::HeadStreamSpec specs[rdna4dml::kMaxStreams] {};
	uint32_t nSpecs = 0u;
	specs[nSpecs] = build_primary_stream_spec(pctx);
	// Preserve live primary HUBP surface mode (SW_64KB_2D / Inline DCC / 8-BPP FP16) so
	// applyMultiHeadCrbPlan never shrinks COMPBUF under a live Inline DCC primary pipe.
	populate_live_hubp_surface_on_spec(pctx.primaryOtg, specs[nSpecs]);
	++nSpecs;
	for (uint32_t ai = 0u; ai < activeSnapCount && nSpecs + 1u < rdna4dml::kMaxStreams; ++ai) {
		const ActiveSecondarySlot &sl = activeSnap[ai];
		const bool slFrl = !sl.route.isDp &&
		                   (sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
		specs[nSpecs] = build_secondary_stream_spec(
		    sl.displayIndex, sl.route, sl.otg, sl.mode.timing,
		    sl.mode.bpc ? sl.mode.bpc : 8u, sl.mode.dpLanes,
		    sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate, slFrl, sl.planeDepth,
		    sl.mode.dscEnabled ? sl.mode.dscSlices : 0u,
		    sl.mode.dscEnabled ? sl.mode.dscBppX16 : 0u,
		    sl.odmCombined, sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
		    sl.mode.useYCbCr420);
		populate_live_hubp_surface_on_spec(sl.otg, specs[nSpecs]);
		++nSpecs;
	}
	const uint32_t targetDisplayId = 1u + dispIdx;
	specs[nSpecs++] = build_secondary_stream_spec(
	    dispIdx, cand, secPrefOtg, effMode.timing,
	    effMode.bpc ? effMode.bpc : 8u, effMode.dpLanes, effMode.dpLinkRate, candIsFrl, /*planeDepth=*/0,
	    effMode.dscEnabled ? effMode.dscSlices : 0u,
	    effMode.dscEnabled ? effMode.dscBppX16 : 0u,
	    /*forceOdm2to1=*/false, rdna4multi::kPipeNone, effMode.useYCbCr420);

	ScopedJointPlan jointPlan;
	if (!jointPlan.ptr || !solveMultiHeadDml(owner, specs, nSpecs, jointPlan.ptr)) {
		if (allowFrl) frlBudget.release(cand.dig);
		RDNA4LOG("multi-display: joint DML2.1 rejected %s%u rung %u/%u %ux%u@%ukHz "
		         "(stage=%s idx=%u detail=%u topo=%s pri=%ux%u(%ux%u %u/%u/%u/%u @%ukHz pitch=%u bpc=%u dsc=%u/%u) "
		         "sec=%ux%u(%ux%u @%ukHz bpc=%u dig=%u otg=%u)); stepping down",
		         cand.isDp ? "AUX" : "DDC",
		         cand.isDp ? cand.auxLine : cand.ddcLine,
		         rung + 1u, ladderCount,
		         mode.timing.width, mode.timing.height, mode.pixelClockKhz,
		         jointPlan.ptr ? rdna4mhdml::fail_stage_name(jointPlan.ptr->failStage) : "oom",
		         jointPlan.ptr ? jointPlan.ptr->failHeadIndex : 0u,
		         jointPlan.ptr ? jointPlan.ptr->failDetail : 0u,
		         jointPlan.ptr ? rdna4multi::alloc_status_name(jointPlan.ptr->topoStatus) : "oom",
		         specs[0].width, specs[0].height, specs[0].hTotal, specs[0].vTotal,
		         specs[0].hFront, specs[0].hSync, specs[0].vFront, specs[0].vSync,
		         specs[0].pixelClockKhz, specs[0].pitchPixels, static_cast<unsigned>(specs[0].bpc),
		         static_cast<unsigned>(specs[0].dscSlices), static_cast<unsigned>(specs[0].dscBppX16),
		         specs[nSpecs - 1u].width, specs[nSpecs - 1u].height,
		         specs[nSpecs - 1u].hTotal, specs[nSpecs - 1u].vTotal,
		         specs[nSpecs - 1u].pixelClockKhz, static_cast<unsigned>(specs[nSpecs - 1u].bpc),
		         specs[nSpecs - 1u].dig, specs[nSpecs - 1u].preferredOtg);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::NoSafeMode;
		return false;
	}

	// 2. Wake RunPM and prepare primary (pin UCLK strictly before bringing up secondary HUBP,
	//    auto-disarm FAMS2/VRR, shrink primary DET if needed) after joint DML 2.1 certified this rung.
	if (owner->ensureAwakeForDisplay() != kIOReturnSuccess) {
		if (allowFrl) frlBudget.release(cand.dig);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::MmioUnavailable;
		if (abortLoopOut) *abortLoopOut = true;
		return false;
	}
	const uint32_t solvedSecDetTotal = rdna4mhdml::secondary_det_total(*jointPlan.ptr, 1u);
	const uint32_t neededSecDet = (solvedSecDetTotal > 0u)
	                                  ? solvedSecDetTotal
	                                  : rdna4hdmiauto::kMinSecondaryDetSegs;
	const bool needDetShrink = (preparedSecDetSegs != nullptr && neededSecDet > *preparedSecDetSegs);
	if (!garnet_primary_fb_prepare_for_secondary(owner, needDetShrink ? neededSecDet : 0u)) {
		if (allowFrl) frlBudget.release(cand.dig);
		RDNA4LOG("multi-display: primary FB prepare for %u secondary head(s) (%u DET segs) failed",
		         activeSnapCount + 1u, needDetShrink ? neededSecDet : 0u);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::CrbBudgetInsufficient;
		if (abortLoopOut) *abortLoopOut = true;
		return false;
	}
	if (needDetShrink) {
		*preparedSecDetSegs = neededSecDet;
	}

	bool probeStillValid = true;
	IOLockLock(gAutoLock);
	probeStillValid = (!probeStarted || gAutoSm.can_commit_probe(probeGen)) && !gAutoTeardownPending;
	IOLockUnlock(gAutoLock);
	if (!probeStillValid) {
		if (allowFrl) frlBudget.release(cand.dig);
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::Unplugged;
		return false;
	}

	bool routeNubOk = false;
	uint8_t trainedRate = 0u;
	uint32_t trainedHpoSe = 0xFFFFFFFFu;
	uint32_t trainedHpoLe = 0xFFFFFFFFu;
	rdna4multi::PipeTuple secPipe {};
	const rdna4hdmiauto::Reason br = bringup_route(
	    owner, cand, dispIdx, targetDisplayId, pctx.primaryOtg, effMode, scdc, dpcd,
	    allowFrl, hpoExcl, *jointPlan.ptr, edid, edidLen, &routeNubOk, &trainedRate, &secPipe,
	    &trainedHpoSe, &trainedHpoLe);
	if (br == rdna4hdmiauto::Reason::Ok && routeNubOk) {
		if (slotOut) {
			ActiveSecondarySlot slot {};
			slot.active = true;
			slot.scanout.active = true;
			slot.displayIndex = dispIdx;
			slot.otg = secPipe.otg;
			slot.hubp = secPipe.hubp;
			slot.route = cand;
			slot.route.displayIndex = static_cast<uint8_t>(dispIdx);
			slot.route.otg = static_cast<uint8_t>(secPipe.otg);
			slot.route.dig = static_cast<uint8_t>(secPipe.dig);
			slot.mode = effMode;
			if (cand.isDp && trainedRate != 0u) slot.mode.dpLinkRate = trainedRate;
			slot.trainedRate = trainedRate;
			slot.hpoSe = trainedHpoSe;
			slot.hpoLe = trainedHpoLe;
			slot.dpcd = dpcd;
			slot.scdc = scdc;
			slot.plannedDetSegs = secPipe.detSegsPrimary;
			slot.planeDepth = 0;
			if (!cand.isDp) {
				slot.hdmiPrior.transport = candIsFrl
				                               ? rdna4hdmi::HdmiTransport::HdmiFrl
				                               : (effMode.isHdmiMode ? rdna4hdmi::HdmiTransport::HdmiTmds
				                                                     : rdna4hdmi::HdmiTransport::DviTmds);
				slot.hdmiPrior.pixelClockKhz = effMode.pixelClockKhz;
				slot.hdmiPrior.bpc = effMode.bpc ? effMode.bpc : 8u;
				slot.hdmiPrior.pixelEncoding = (!candIsFrl && effMode.useYCbCr420)
				                                   ? rdna4hdmi::HdmiPixelEncoding::YCbCr420
				                                   : rdna4hdmi::HdmiPixelEncoding::Rgb444;
				slot.hdmiPrior.scdcTmdsConfig = (!candIsFrl && effMode.needsTmdsScrambling) ? 0x03u : 0x00u;
				slot.hdmiPrior.scdcPresent = effMode.caps.scdcPresent && scdc.readable;
				slot.hdmiPrior.odmCombined = slot.odmCombined;
			}
			slot.agdcState = rdna4hdmiauto::build_secondary_agdc_port_state(
			    slot.route, effMode, edid, edidLen,
			    cand.isDp ? &dpcd : nullptr, trainedRate, DCN41_NUM_PIPES);
			*slotOut = slot;
		}
		return true;
	}
	if (allowFrl) frlBudget.release(cand.dig);
	if (failReasonOut) {
		*failReasonOut = (br != rdna4hdmiauto::Reason::Ok) ? br : rdna4hdmiauto::Reason::NubPublishFailed;
	}
	return false;
}

__attribute__((noinline))
bool probe_and_bringup_candidate(GarnetDriver *owner,
                                 const PrimaryPlanContext &pctx,
                                 const ActiveSecondarySlot *activeSnap,
                                 uint32_t activeSnapCount,
                                 const rdna4hdmiauto::SecondaryRoute &cand,
                                 uint32_t dispIdx,
                                 uint32_t secPrefOtg,
                                 bool probeStarted,
                                 uint32_t probeGen,
                                 uint32_t *preparedSecDetSegs,
                                 rdna4atom::FrlEncoderBudget &frlBudget,
                                 ActiveSecondarySlot *slotOut,
                                 rdna4hdmiauto::Reason *failReasonOut,
                                 bool *abortLoopOut) {
	if (abortLoopOut) *abortLoopOut = false;
	rdna4hdmiauto::SecondaryRoute activeCand = cand;
	constexpr size_t kMaxEdidBytes = rdna4edidmodes::MaxBlocks * rdna4edidmodes::BlockSize;
	struct ProbeWorkBuf {
		uint8_t edid[kMaxEdidBytes];
		rdna4hdmiauto::SecondaryFallbackLadder ladder;
	};
	struct ScopedProbeWorkBuf {
		ProbeWorkBuf *ptr { nullptr };
		ScopedProbeWorkBuf() {
			ptr = static_cast<ProbeWorkBuf *>(IOMalloc(sizeof(ProbeWorkBuf)));
			if (ptr) bzero(ptr, sizeof(ProbeWorkBuf));
		}
		~ScopedProbeWorkBuf() {
			if (ptr) IOFree(ptr, sizeof(ProbeWorkBuf));
		}
	} workBuf;
	if (!workBuf.ptr) {
		if (failReasonOut) *failReasonOut = rdna4hdmiauto::Reason::BadEdid;
		return false;
	}
	uint8_t *edid = workBuf.ptr->edid;
	uint32_t edidLen = 0u;
	rdna4hdmiauto::ScdcProbe scdc {};
	rdna4aux::DpcdCaps dpcd {};
	rdna4hdmiauto::SecondaryFallbackLadder &ladder = workBuf.ptr->ladder;
	bool probed = activeCand.isDp
	    ? probe_secondary_dp_sink(owner, activeCand, edid, rdna4edidmodes::MaxBlocks, &edidLen, &dpcd, &ladder)
	    : probe_secondary_hdmi_sink(owner, &activeCand, edid, rdna4edidmodes::MaxBlocks, &edidLen, &scdc, &ladder);
	if (!probed && activeCand.isDp &&
	    ladder.failReason == rdna4hdmiauto::Reason::BadEdid &&
	    activeCand.ddcLine < rdna4ddcpad::kMaxDdcLines) {
		// Passive DP++ (dual-mode) I2C DDC fallback on the shared connector pad.
		rdna4hdmiauto::SecondaryRoute hdmiCand =
		    rdna4hdmiauto::route_as_passive_dp_plus_hdmi(activeCand);
		SecDpHwCookie padCk { owner, rdna4hdmiauto::active_output_for_route(hdmiCand, true), nullptr, 0u, 0u };
		const rdna4ddcpad::DdcPadHw padHw = make_sec_pad_hw(&padCk);
		bool padSwitched = false;
		{
			rdna4_display_txn padTxn(rdna4peer::kLeaseLocalDisplay);
			if (padTxn.ok) {
				padSwitched = rdna4ddcpad::set_ddc_pad_mode(padHw, hdmiCand.ddcLine, /*i2cMode=*/true);
			}
		}
		if (padSwitched) {
			if (probe_secondary_hdmi_sink(owner, &hdmiCand, edid, rdna4edidmodes::MaxBlocks, &edidLen, &scdc, &ladder) && ladder.count > 0u) {
				activeCand = hdmiCand;
				probed = true;
				RDNA4LOG("multi-display: passive DP++ I2C EDID fallback succeeded on DDC%u (%u B, %s cap=%ukHz)",
				         activeCand.ddcLine, edidLen,
				         rdna4dppp::dual_mode_type_name(activeCand.dpDualMode.type),
				         activeCand.dpDualMode.maxTmdsClockKhz);
			} else {
				rdna4_display_txn padTxn(rdna4peer::kLeaseLocalDisplay);
				if (padTxn.ok) {
					(void)rdna4ddcpad::set_ddc_pad_mode(padHw, hdmiCand.ddcLine, /*i2cMode=*/false);
				}
			}
		}
	}
	if (!probed || ladder.count == 0u) {
		RDNA4LOG("multi-display: %s%u no safe mode (%s)",
		         activeCand.isDp ? "AUX" : "DDC",
		         activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
		         rdna4hdmiauto::reason_name(ladder.failReason));
		if (failReasonOut) *failReasonOut = ladder.failReason;
		return false;
	}

	const uint64_t fallbackStartMs = now_ns() / 1000000ULL;
	for (uint32_t rung = 0u; rung < ladder.count; ++rung) {
		const uint64_t nowMs = now_ns() / 1000000ULL;
		const uint64_t elapsedMs = (nowMs >= fallbackStartMs) ? (nowMs - fallbackStartMs) : 0ULL;
		const bool stopping = (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) ||
		                      garnet_primary_fb_transitions_blocked();
		const bool liveHpdHigh =
		    rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(activeCand.hpd)) !=
		    rdna4hdmiauto::HpdSenseSample::Disconnected;
		if (stopping || !liveHpdHigh || elapsedMs >= rdna4hdmiauto::kSecondaryFallbackBudgetMs) {
			if (failReasonOut) {
				*failReasonOut = !liveHpdHigh ? rdna4hdmiauto::Reason::Unplugged : rdna4hdmiauto::Reason::Busy;
			}
			return false;
		}

		rdna4hdmiauto::Reason rungFail = rdna4hdmiauto::Reason::PipeBringupFailed;
		bool rungAbort = false;
		if (plan_and_try_rung(owner, pctx, activeSnap, activeSnapCount, activeCand, dispIdx, secPrefOtg,
		                      ladder.modes[rung], scdc, dpcd, preparedSecDetSegs,
		                      probeStarted, probeGen, rung, ladder.count, edid, edidLen,
		                      frlBudget, slotOut, &rungFail, &rungAbort)) {
			if (rung > 0u) {
				RDNA4LOG("multi-display: fallback rung %u/%u succeeded on %s%u (%ux%u@%ukHz)",
				         rung + 1u, ladder.count,
				         activeCand.isDp ? "AUX" : "DDC",
				         activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
				         ladder.modes[rung].timing.width,
				         ladder.modes[rung].timing.height,
				         ladder.modes[rung].pixelClockKhz);
			}
			return true;
		}
		if (failReasonOut) *failReasonOut = rungFail;
		if (rungAbort || rungFail == rdna4hdmiauto::Reason::MmioUnavailable) {
			if (abortLoopOut) *abortLoopOut = true;
			return false;
		}
		const bool postHpd =
		    rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(activeCand.hpd)) !=
		    rdna4hdmiauto::HpdSenseSample::Disconnected;
		const uint64_t postNowMs = now_ns() / 1000000ULL;
		const uint64_t postElapsed = (postNowMs >= fallbackStartMs) ? (postNowMs - fallbackStartMs) : 0ULL;
		const bool postStop = (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) ||
		                      garnet_primary_fb_transitions_blocked();
		if (rdna4hdmiauto::should_abort_secondary_fallback(
		        postHpd, rungFail, postElapsed, rdna4hdmiauto::kSecondaryFallbackBudgetMs, postStop)) {
			RDNA4LOG("multi-display: aborting fallback on %s%u after rung %u/%u (reason=%s hpd=%u elapsed=%llums)",
			         activeCand.isDp ? "AUX" : "DDC", activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
			         rung + 1u, ladder.count, rdna4hdmiauto::reason_name(rungFail),
			         postHpd ? 1u : 0u, static_cast<unsigned long long>(postElapsed));
			return false;
		}
		if (rung + 1u < ladder.count) {
			RDNA4LOG("multi-display: stepping down %s%u after rung %u/%u failed (%s, elapsed=%llums)",
			         activeCand.isDp ? "AUX" : "DDC", activeCand.isDp ? activeCand.auxLine : activeCand.ddcLine,
			         rung + 1u, ladder.count, rdna4hdmiauto::reason_name(rungFail),
			         static_cast<unsigned long long>(postElapsed));
		}
	}
	return false;
}

__attribute__((noinline))
void run_probe_and_bringup(GarnetDriver *owner, bool isHpdReprobe) {
	if (!owner) return;
	ensure_auto_lock();
	if (!multiDisplayLatchedOn()) {
		publish_sm_properties(owner);
		return;
	}
	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return;
	}
	// Defer secondary bringup while primary OTG is DPMS-blanked (e.g. DarkWake)
	// so secondary stays dark and resumes cleanly on primary DPMS unblank.
	if (garnet_primary_fb_dpms_blanked() && gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		if (garnet_primary_fb_dpms_blanked()) {
			gAutoSm.defer_probe_for_primary_dpms();
			gAutoBootProbePending = false;
			gAutoReprobePending = false;
			IOLockUnlock(gAutoLock);
			publish_sm_properties(owner);
			RDNA4LOG("multi-display: deferring secondary bringup while primary OTG is DPMS-blanked");
			return;
		}
		IOLockUnlock(gAutoLock);
	}
	uint32_t probeGen = 0u;
	bool probeStarted = false;
	if (isHpdReprobe && gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		if (!gAutoSm.poll_reprobe_due(now_ns() / 1000000ULL)) {
			IOLockUnlock(gAutoLock);
			return;
		}
		probeGen = gAutoSm.probeGen;
		probeStarted = true;
		IOLockUnlock(gAutoLock);
	}

	do {
		const auto *dev = owner->deviceContext();
		if (!dev || owner->ensureAwakeForDisplay() != kIOReturnSuccess || bind(owner) != 0u) {
			IOLockLock(gAutoLock);
			ensure_sm_inited_locked();
			if (!probeStarted || gAutoSm.can_commit_probe(probeGen)) {
				gAutoSm.complete_probe({}, {}, false, false, rdna4hdmiauto::Reason::PrimaryNotReady);
			}
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
			IOLockUnlock(gAutoLock);
			break;
		}

		struct ProbeScratch {
			PrimaryPlanContext pctx;
			rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes];
			ActiveSecondarySlot activeSnap[kMaxSecondarySlots];
		};
		struct ScopedProbeScratch {
			ProbeScratch *ptr { nullptr };
			~ScopedProbeScratch() {
				if (ptr) IOFree(ptr, sizeof(ProbeScratch));
			}
		} probeScratchGuard { static_cast<ProbeScratch *>(IOMalloc(sizeof(ProbeScratch))) };
		if (!probeScratchGuard.ptr) {
			break;
		}
		bzero(probeScratchGuard.ptr, sizeof(ProbeScratch));
		PrimaryPlanContext &pctx = probeScratchGuard.ptr->pctx;
		capture_primary_plan_context(owner, &pctx);
		const uint32_t primaryOtg = pctx.primaryOtg;
		const uint32_t priDig = pctx.priDig;
		const uint32_t priLink = pctx.priLink;
		const uint32_t priHpd = pctx.priHpd;
		const uint32_t priDetPipe = pctx.priDetPipe;
		const rdna4hdmiauto::PrimaryPipeTopology priTopo = pctx.priTopo;

		rdna4hdmiauto::SecondaryRoute (&routes)[rdna4det::kNumPipes] = probeScratchGuard.ptr->routes;
		const uint32_t routeCount = build_routes_from_vfct(
		    owner, primaryOtg, priDig, priLink, priHpd, routes);

		rdna4atom::FrlEncoderBudget frlBudget {};

		// Snapshot already-active secondary displays so multi-display bringup/hotplug
		// preserves existing heads and allocates distinct pipes/displayIndex slots.
		ActiveSecondarySlot (&activeSnap)[kMaxSecondarySlots] = probeScratchGuard.ptr->activeSnap;
		uint32_t activeSnapCount = 0u;
		uint32_t usedOtgsMask = 0u;
		uint32_t usedDigsMask = 0u;
		uint32_t usedLinksMask = 0u;
		uint32_t usedHpdsMask = 0u;
		uint32_t usedDispIdxMask = 0u;
		if (primaryOtg < DCN41_NUM_PIPES) usedOtgsMask |= (1u << primaryOtg);
		if (priDetPipe < DCN41_NUM_PIPES) usedOtgsMask |= (1u << priDetPipe);
		if (priTopo.odmActive && priTopo.partnerPipe < DCN41_NUM_PIPES) {
			usedOtgsMask |= (1u << priTopo.partnerPipe);
		}
		if (priDig < 4u) usedDigsMask |= (1u << priDig);
		if (priLink < 4u) usedLinksMask |= (1u << priLink);
		if (priHpd < rdna4hpd::kMaxHpdPins) usedHpdsMask |= (1u << priHpd);

		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active) continue;
			const ActiveSecondarySlot &sl = gActiveSlots[i];
			activeSnap[activeSnapCount++] = sl;
			if (sl.otg < DCN41_NUM_PIPES) usedOtgsMask |= (1u << sl.otg);
			if (sl.hubp < DCN41_NUM_PIPES) usedOtgsMask |= (1u << sl.hubp);
			if (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES) {
				usedOtgsMask |= (1u << sl.partnerPipe);
			}
			if (sl.route.dig < 4u) usedDigsMask |= (1u << sl.route.dig);
			if (sl.route.link < 4u) usedLinksMask |= (1u << sl.route.link);
			if (sl.route.hpd < rdna4hpd::kMaxHpdPins) usedHpdsMask |= (1u << sl.route.hpd);
			if (sl.displayIndex >= 1u && sl.displayIndex <= kMaxSecondarySlots) {
				usedDispIdxMask |= (1u << sl.displayIndex);
			}
		}
		IOLockUnlock(gAutoLock);

		bool anyConnected = (activeSnapCount > 0u);
		uint32_t preparedSecDetSegs = 0u;
		bool broughtUpNew = false;
		uint32_t newlyBroughtUpHpdMask = 0u;
		rdna4hdmiauto::Reason lastFail = rdna4hdmiauto::Reason::Unplugged;

		for (uint32_t idx = 0u; idx < routeCount; ++idx) {
			if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
			    garnet_primary_fb_transitions_blocked()) {
				break;
			}
			{
				IOLockLock(gAutoLock);
				const bool s3Susp = gAutoSmInited && gAutoSm.s3Suspended;
				IOLockUnlock(gAutoLock);
				if (s3Susp) break;
			}
			const auto &cand = routes[idx];
			if (rdna4hdmiauto::route_conflicts_primary(cand, primaryOtg, priDig, priLink, priHpd)) {
				lastFail = rdna4hdmiauto::Reason::PrimaryCollision;
				continue;
			}
			if ((cand.dig < 4u && (usedDigsMask & (1u << cand.dig)) != 0u) ||
			    (cand.link < 4u && (usedLinksMask & (1u << cand.link)) != 0u) ||
			    (cand.hpd < rdna4hpd::kMaxHpdPins && (usedHpdsMask & (1u << cand.hpd)) != 0u)) {
				continue;
			}
			const uint32_t hpdReg = read_hpd_sense_ro(cand.hpd);
			if (rdna4hdmiauto::classify_hpd_sense(hpdReg) != rdna4hdmiauto::HpdSenseSample::Connected) continue;
			anyConnected = true;

			uint32_t dispIdx = 0u;
			if (cand.displayIndex >= 1u && cand.displayIndex <= kMaxSecondarySlots &&
			    (usedDispIdxMask & (1u << cand.displayIndex)) == 0u) {
				dispIdx = cand.displayIndex;
			} else {
				for (uint32_t d = 1u; d <= kMaxSecondarySlots; ++d) {
					if ((usedDispIdxMask & (1u << d)) == 0u) {
						dispIdx = d;
						break;
					}
				}
			}
			if (dispIdx == 0u || (1u + activeSnapCount) >= rdna4multi::kMaxDisplays) {
				break;
			}

			uint32_t secPrefOtg = rdna4multi::kPipeNone;
			if (cand.otg < rdna4det::kNumPipes && (usedOtgsMask & (1u << cand.otg)) == 0u) {
				secPrefOtg = cand.otg;
			} else {
				for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
					if ((usedOtgsMask & (1u << p)) == 0u) {
						secPrefOtg = p;
						break;
					}
				}
			}
			if (secPrefOtg == rdna4multi::kPipeNone) {
				RDNA4LOG("multi-display: no free OTG/pipe remaining for connector HPD%u", cand.hpd);
				lastFail = rdna4hdmiauto::Reason::PipeBringupFailed;
				break;
			}

			if (!probeStarted) {
				bool entered = false;
				IOLockLock(gAutoLock);
				ensure_sm_inited_locked();
				entered = gAutoSm.begin_boot_probe(/*primaryReady=*/true, /*hpdHigh=*/true);
				if (entered) {
					gAutoSm.set_probing_hpd(cand.hpd);
					sync_owned_resource_masks_locked();
					probeGen = gAutoSm.probeGen;
					probeStarted = true;
				}
				IOLockUnlock(gAutoLock);
				if (!entered && activeSnapCount == 0u) {
					lastFail = rdna4hdmiauto::Reason::Busy;
					break;
				}
				if (entered) publish_sm_properties(owner);
			} else {
				IOLockLock(gAutoLock);
				if (gAutoSm.can_commit_probe(probeGen)) {
					gAutoSm.set_probing_hpd(cand.hpd);
					sync_owned_resource_masks_locked();
				}
				IOLockUnlock(gAutoLock);
			}

			ActiveSecondarySlot slot {};
			bool abortLoop = false;
			bool candBroughtUp = false;
			{
				// Span prepareForSecondaryDisplay -> bringup_route -> gActiveSlots commit ->
				// sync_secondary_df_cstate_hold so DF C-state never bounces 0 -> 1 -> 0 while
				// dual-display is live, and GC stays awake across all DCN CRB/DET/OTG writes.
				amdgpu::ScopedDfCstateGuard candDfCstateGuard(dev);
				amdgpu::ScopedGfxOffGuard candGfxOffGuard(*dev);
				candBroughtUp = probe_and_bringup_candidate(
				    owner, pctx, activeSnap, activeSnapCount,
				    cand, dispIdx, secPrefOtg, probeStarted, probeGen,
				    &preparedSecDetSegs, frlBudget, &slot, &lastFail, &abortLoop);
				if (candBroughtUp) {
					IOLockLock(gAutoLock);
					gActiveSlots[dispIdx - 1u] = slot;
					sync_owned_resource_masks_locked();
					IOLockUnlock(gAutoLock);
					sync_secondary_df_cstate_hold(owner);
				}
			}
			if (candBroughtUp) {

				if (activeSnapCount < kMaxSecondarySlots) {
					activeSnap[activeSnapCount++] = slot;
				}
				if (slot.otg < DCN41_NUM_PIPES) usedOtgsMask |= (1u << slot.otg);
				if (slot.hubp < DCN41_NUM_PIPES) usedOtgsMask |= (1u << slot.hubp);
				if (slot.route.dig < 4u) usedDigsMask |= (1u << slot.route.dig);
				if (slot.route.link < 4u) usedLinksMask |= (1u << slot.route.link);
				if (slot.route.hpd < rdna4hpd::kMaxHpdPins) {
					usedHpdsMask |= (1u << slot.route.hpd);
					newlyBroughtUpHpdMask |= (1u << slot.route.hpd);
				}
				usedDispIdxMask |= (1u << dispIdx);
				broughtUpNew = true;
			} else if (abortLoop) {
				break;
			}
		}

		if (lastFail == rdna4hdmiauto::Reason::MmioUnavailable) {
			IOLockLock(gAutoLock);
			if (probeStarted && gAutoSm.can_commit_probe(probeGen))
				gAutoSm.complete_probe({}, {}, false, false, lastFail, now_ns() / 1000000ULL);
			IOLockUnlock(gAutoLock);
			break;
		}

		// Verify live HPD for every newly brought-up slot before committing SM state.
		// Treat Unavailable (0xFFFFFFFF) as fail-open so transient DCN quiesce never
		// aborts a freshly trained secondary link.
		uint32_t abortHpdMask = 0u;
		for (uint32_t i = 0u; i < activeSnapCount; ++i) {
			const uint32_t h = activeSnap[i].route.hpd;
			if (h < rdna4hpd::kMaxHpdPins && ((newlyBroughtUpHpdMask & (1u << h)) != 0u)) {
				if (rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(h)) ==
				    rdna4hdmiauto::HpdSenseSample::Disconnected) {
					abortHpdMask |= (1u << h);
				}
			}
		}

		bool needAbortTeardown = false;
		const uint64_t commitNowMs = now_ns() / 1000000ULL;

		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		const bool stopOrBlocked =
		    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
		    garnet_primary_fb_transitions_blocked();
		const bool commitAllowed =
		    !stopOrBlocked &&
		    (!probeStarted || gAutoSm.can_commit_probe(probeGen)) &&
		    !gAutoTeardownPending;

		if (!commitAllowed && newlyBroughtUpHpdMask != 0u) {
			abortHpdMask |= newlyBroughtUpHpdMask;
		}
		if (abortHpdMask != 0u) {
			needAbortTeardown = true;
			gAutoTeardownInProgress = true;
		}

		// Find first remaining live secondary display (excluding any slated for abort teardown).
		rdna4hdmiauto::SecondaryRoute repRoute {};
		rdna4hdmiauto::HdmiNegotiatedMode repMode {};
		uint32_t remainingLive = 0u;
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active) continue;
			const uint32_t h = gActiveSlots[i].route.hpd;
			if (h < 32u && ((abortHpdMask & (1u << h)) != 0u)) continue;
			if (remainingLive == 0u) {
				repRoute = gActiveSlots[i].route;
				repMode = gActiveSlots[i].mode;
			}
			++remainingLive;
		}

		if (remainingLive > 0u) {
			if (probeStarted && gAutoSm.can_commit_probe(probeGen)) {
				gAutoSm.complete_probe(repRoute, repMode, /*hwBringupOk=*/true,
				                       /*nubOk=*/true, rdna4hdmiauto::Reason::Ok, commitNowMs);
			}
			format_active_summary_locked();
		} else if (!anyConnected) {
			if (probeStarted) {
				if (gAutoSm.can_commit_probe(probeGen)) {
					gAutoSm.complete_probe({}, {}, false, false, rdna4hdmiauto::Reason::Unplugged, commitNowMs);
				}
			} else if (!gAutoReprobePending && !gAutoSm.reprobePending &&
			           gAutoSm.state != rdna4hdmiauto::DualDisplayState::Active &&
			           gAutoSm.state != rdna4hdmiauto::DualDisplayState::DpmsOff) {
				(void)gAutoSm.begin_boot_probe(/*primaryReady=*/true, /*hpdHigh=*/false);
			}
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		} else {
			if (broughtUpNew && abortHpdMask != 0u && probeStarted && gAutoSm.can_commit_probe(probeGen)) {
				(void)gAutoSm.on_hpd_event(false, commitNowMs);
			} else if (!probeStarted || gAutoSm.can_commit_probe(probeGen)) {
				gAutoSm.complete_probe({}, {}, false, false, lastFail, commitNowMs);
			}
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		}
		sync_owned_resource_masks_locked();
		IOLockUnlock(gAutoLock);

		auto runAbortAndNotify = [&]() {
			if (needAbortTeardown) {
				teardown_secondary_slots(owner, abortHpdMask, /*refreshPipes=*/true);
				IOLockLock(gAutoLock);
				gAutoTeardownInProgress = false;
				IOLockUnlock(gAutoLock);
			}

			uint32_t finalActiveCount = 0u;
			IOLockLock(gAutoLock);
			finalActiveCount = count_active_slots_locked();
			IOLockUnlock(gAutoLock);
			if (finalActiveCount == 0u) {
				// Restore primary DET0 whenever zero secondary displays remain active.
				garnet_primary_fb_notify_secondary_inactive(owner);
			} else if (broughtUpNew) {
				schedule_sec_pm_sync_async();
			}
		};
		if (needAbortTeardown) {
			amdgpu::ScopedDfCstateGuard abortDfGuard(dev);
			amdgpu::ScopedGfxOffGuard abortGfxGuard(*dev);
			runAbortAndNotify();
		} else {
			runAbortAndNotify();
		}
	} while (false);

	publish_sm_properties(owner);
}

__attribute__((noinline))
void check_active_secondary_dp_link(GarnetDriver *owner) {
	if (!owner || !gAutoLock || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return;
	}
	const uint64_t checkNowMs = now_ns() / 1000000ULL;
	struct ScopedDpSlots {
		ActiveSecondarySlot *ptr { nullptr };
		~ScopedDpSlots() {
			if (ptr) IOFree(ptr, sizeof(ActiveSecondarySlot) * kMaxSecondarySlots);
		}
	} dpSlotsGuard { static_cast<ActiveSecondarySlot *>(
	      IOMalloc(sizeof(ActiveSecondarySlot) * kMaxSecondarySlots)) };
	if (!dpSlotsGuard.ptr) return;
	bzero(dpSlotsGuard.ptr, sizeof(ActiveSecondarySlot) * kMaxSecondarySlots);
	ActiveSecondarySlot *const dpSlots = dpSlotsGuard.ptr;
	uint32_t dpCount = 0u;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	const uint32_t mask = gPendingCheckLinkHpdMask;
	gPendingCheckLinkHpdMask = 0u;
	for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
		const ActiveSecondarySlot &candSl = gActiveSlots[i];
		if (!candSl.active || !candSl.route.isDp || !candSl.mode.isDp) continue;
		if (candSl.dpmsLinkOff || candSl.scanout.hubpBlanked || candSl.scanout.unblankPending) continue;
		const uint32_t h = candSl.route.hpd;
		if (hpd_suppressed_for_modeset_locked(h, checkNowMs)) continue;
		if (mask == 0u || (h < 32u && ((mask & (1u << h)) != 0u))) {
			dpSlots[dpCount++] = candSl;
		}
	}
	IOLockUnlock(gAutoLock);
	if (dpCount == 0u || bind(owner) != 0u) return;

	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	for (uint32_t i = 0u; i < dpCount; ++i) {
		const ActiveSecondarySlot &sl = dpSlots[i];
		const rdna4hdmiauto::SecondaryRoute activeRt = sl.route;
		const uint8_t activeLanes = sl.mode.dpLanes;
		const uint8_t curRate = sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate;
		const bool curIsUhbr = rdna4aux::isUhbrRateCode(curRate);
		if (activeLanes == 0u || activeLanes > 4u) continue;
		// Abort link-status AUX read immediately if HPD already dropped.
		if (rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(activeRt.hpd)) ==
		    rdna4hdmiauto::HpdSenseSample::Disconnected) continue;

		auto readLinkStatus = [&](uint8_t laneStOut[3]) -> rdna4hdmiauto::SecondaryDpLinkCheck {
			rdna4_display_fast_txn fastTxn(false);
			if (!fastTxn.ok) return rdna4hdmiauto::SecondaryDpLinkCheck::AuxError;
			SecDpHwCookie ck {
				owner,
				rdna4secdp::make_secondary_dp_output(activeRt, curIsUhbr, sl.otg & 3u, activeRt.link & 3u),
				nullptr, 0u, 0u,
			};
			const rdna4aux::Io auxIo = make_sec_aux_io(&ck);
			return rdna4secdp::probe_secondary_dp_link_status_ex(
			    auxIo, activeRt.auxLine, activeRt.hpd, activeLanes, curIsUhbr, laneStOut);
		};

		uint8_t laneSt[3] {};
		const rdna4hdmiauto::SecondaryDpLinkCheck chk = readLinkStatus(laneSt);
		if (chk != rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost) {
			// Link is up: check DPCD 0x00201 bit 2 (CP_IRQ) so HDCP link integrity or
			// repeater topology events on secondary DP heads are serviced immediately.
			if (sl.displayIndex > 0u && sl.displayIndex < garnet::dcn::hdcp_hw::kMaxHeads) {
				uint8_t irqVec = 0u;
				rdna4dcn::DdcBusTarget cpTarget {};
				cpTarget.isDp    = true;
				cpTarget.auxInst = static_cast<uint8_t>(activeRt.auxLine);
				cpTarget.hpdInst = static_cast<uint8_t>(activeRt.hpd);
				if (rdna4dcn::hdcp_dpcd_read(cpTarget, rdna4hdcp::kDpcdDeviceServiceIrq, &irqVec, 1u)) {
					const uint8_t ack = irqVec & rdna4hdcp::kDpcdIrqCpBit;
					if (ack != 0u) {
						// Write 1 to clear only the consumed CP_IRQ bit so unread bits stay intact.
						(void)rdna4dcn::hdcp_dpcd_write(cpTarget, rdna4hdcp::kDpcdDeviceServiceIrq, &ack, 1u);
						(void)garnet::dcn::sharedDisplayHdcpController().onCpIrq(sl.displayIndex);
					}
				}
			}
			continue;
		}

		// Confirm link loss after a 100 ms settle so transient sink glitches never disrupt desktop.
		IOSleep(100);
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
		    garnet_primary_fb_transitions_blocked()) {
			return;
		}
		bool enteredDpms = false;
		if (sl.displayIndex >= 1u && sl.displayIndex <= kMaxSecondarySlots) {
			IOLockLock(gAutoLock);
			const ActiveSecondarySlot &liveNow = gActiveSlots[sl.displayIndex - 1u];
			enteredDpms = !liveNow.active || liveNow.dpmsLinkOff || liveNow.scanout.hubpBlanked;
			IOLockUnlock(gAutoLock);
		}
		if (enteredDpms) continue;
		if (rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(activeRt.hpd)) ==
		    rdna4hdmiauto::HpdSenseSample::Disconnected) continue;
		if (readLinkStatus(laneSt) != rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost) continue;

		// Try in-place DP link retrain first without taking GarnetDisplayNub offline.
		bool recoveredInPlace = false;
		if (sl.otg < DCN41_NUM_PIPES && sl.otg != primaryOtg) {
			const auto *dev = owner->deviceContext();
			if (!dev) continue;
			amdgpu::ScopedDfCstateGuard retrainDfGuard(dev);
			amdgpu::ScopedGfxOffGuard retrainGfxGuard(*dev);
			SecondaryModesetHpdGuard hpdGuard(activeRt.hpd);
			uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
			const uint32_t dprefClkHz = resolve_live_dpref_clk_hz(owner, primaryOtg, &maxDispKhz, &maxDppKhz);
			const uint8_t curBpc = sl.mode.bpc ? sl.mode.bpc : 8u;
			const rdna4secdp::HpoEncoderExclusion hpoExcl = collect_live_hpo_exclusion(sl.displayIndex);
			const bool allowUhbrNow =
			    uhbr_boot_arg_allowed() &&
			    rdna4secdp::resolve_secondary_hpo_encoders(sl.otg, activeRt.link, hpoExcl);
			rdna4hdmiauto::HdmiNegotiatedMode retrainMode = sl.mode;
			const rdna4secdp::SecDpPlan retrainPlan = rdna4secdp::plan_sec_dp_mode(
			    sl.mode.timing, sl.dpcd, activeRt.maxLinkRateMbps, maxDispKhz, maxDppKhz,
			    curBpc, !sl.mode.hdrEnabled, allowUhbrNow, dp_dsc_boot_arg_allowed(), sl.odmCombined);
			if (retrainPlan.ok && retrainPlan.useOdmCombine == sl.odmCombined) {
				rdna4secdp::apply_plan_to_negotiated_mode(
				    sl.mode.timing, retrainPlan, sl.mode.hdrEnabled, &retrainMode);
			} else {
				retrainMode.bpc = curBpc;
				retrainMode.dpLinkRate = curRate;
			}

			rdna4secdp::SecDpBringupOptions dpOpts {};
			dpOpts.primaryPipe = sl.hubp;
			dpOpts.partnerPipe = sl.odmCombined ? sl.partnerPipe : 0xFFFFFFFFu;
			dpOpts.odmCombine = sl.odmCombined;
			dpOpts.hpoExclusion = hpoExcl;

			ScopedAuxExclusive auxTxn(activeRt.auxLine);
			if (auxTxn.held()) ddc_aux_set_modeset_active(activeRt.auxLine, true);
			(void)disable_secondary_link_hw(
			    owner, activeRt, sl.otg, activeRt.dig, primaryOtg, curRate, activeLanes,
			    /*hdmiFrl=*/false, sl.mode.dscEnabled, sl.hubp,
			    sl.odmCombined ? sl.partnerPipe : 0xFFFFFFFFu,
			    sl.hpoSe, sl.hpoLe);
			SecDpLeaseHolder lease;
			SecDpHwCookie ck {
				owner,
				rdna4secdp::make_secondary_dp_output(
				    activeRt, rdna4aux::isUhbrRateCode(retrainMode.dpLinkRate),
				    sl.otg & 3u, activeRt.link & 3u),
				&lease, maxDispKhz, maxDppKhz,
			};
			const rdna4modeset::Hw dpHw = make_sec_dp_hw(&ck);
			rdna4hdmiauto::SecondaryDpBringupDiag diag {};
			uint8_t newRate = retrainMode.dpLinkRate;
			recoveredInPlace = rdna4secdp::bringup_secondary_dp_link_ex(
			    dpHw, activeRt, sl.dpcd, retrainMode, dprefClkHz, &newRate, &diag, nullptr, &dpOpts);
			if (recoveredInPlace && retrainMode.hdrEnabled && lease.ensure()) {
				bool usedVsc = false;
				const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta();
				const uint32_t wokeSe = (diag.hpoSe < 4u) ? diag.hpoSe : (sl.otg & 3u);
				const uint32_t wokeLe = (diag.hpoLe < 4u) ? diag.hpoLe : (activeRt.link & 3u);
				const auto wokeOut = rdna4secdp::make_secondary_dp_output(
				    activeRt, rdna4aux::isUhbrRateCode(newRate), wokeSe, wokeLe);
				(void)rdna4modeset::enterHdr10Signaling(
				    dpHw, wokeOut, sl.dpcd, retrainMode.bpc ? retrainMode.bpc : curBpc, hdrMeta, &usedVsc);
			}
			lease.release();
			if (auxTxn.held()) ddc_aux_set_modeset_active(activeRt.auxLine, false);
			if (recoveredInPlace) {
				IOLockLock(gAutoLock);
				if (sl.displayIndex >= 1u && sl.displayIndex <= kMaxSecondarySlots &&
				    gActiveSlots[sl.displayIndex - 1u].active) {
					ActiveSecondarySlot &live = gActiveSlots[sl.displayIndex - 1u];
					live.mode = retrainMode;
					live.mode.dpLinkRate = newRate;
					live.trainedRate = newRate;
					live.hpoSe = diag.hpoSe;
					live.hpoLe = diag.hpoLe;
					live.agdcState.trained_link_rate = newRate;
					format_active_summary_locked();
				}
				IOLockUnlock(gAutoLock);
				RDNA4LOG("multi-display: DP secondary AUX%u recovered in place (%s rate=%#x lanes=%u %ubpc dsc=%u)",
				         activeRt.auxLine, rdna4aux::isUhbrRateCode(newRate) ? "UHBR" : "8b/10b",
				         newRate, retrainMode.dpLanes, static_cast<unsigned>(retrainMode.bpc),
				         retrainMode.dscEnabled ? 1u : 0u);
			}
		}
		if (recoveredInPlace) continue;

		RDNA4LOG("multi-display: DP secondary IRQ_HPD link loss confirmed on AUX%u (dpcd=%#02x/%#02x/%#02x); falling back to teardown+reprobe",
		         activeRt.auxLine, laneSt[0], laneSt[1], laneSt[2]);
		const bool hpdStillHigh =
		    rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(activeRt.hpd)) !=
		    rdna4hdmiauto::HpdSenseSample::Disconnected;
		const uint64_t nowMs = now_ns() / 1000000ULL;
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		const uint32_t activeCount = count_active_slots_locked();
		if (activeRt.hpd < 32u) {
			gPendingTeardownHpdMask |= (1u << activeRt.hpd);
			gPendingForceTeardownHpdMask |= (1u << activeRt.hpd);
		}
		gAutoTeardownPending = true;
		if (activeCount <= 1u && gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active) {
			(void)gAutoSm.on_hpd_event(false, nowMs, false);
			strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
			if (hpdStillHigh &&
			    gAutoSm.on_hpd_event(true, nowMs, false) == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
				gAutoReprobePending = true;
			}
		} else if (hpdStillHigh) {
			if (gAutoSm.on_hpd_event_for_pin(activeRt.hpd, true, nowMs, false, true) ==
			    rdna4hdmiauto::HpdAction::ScheduleReprobe) {
				gAutoReprobePending = true;
			}
		}
		IOLockUnlock(gAutoLock);
	}
}

void auto_worker_main(void *arg, wait_result_t) {
	GarnetDriver *owner = static_cast<GarnetDriver *>(arg);
	for (;;) {
		bool doTeardown = false;
		uint32_t tearMask = 0xFFFFFFFFu;
		uint32_t forceTearMask = 0u;
		bool doCheckLink = false;
		bool doBootProbe = false;
		bool doReprobe = false;
		uint64_t waitMs = 0ULL;

		IOLockLock(gAutoLock);
		if (!owner || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
			break;
		}
		ensure_sm_inited_locked();
		if (gAutoReprobePending && !gAutoSm.reprobePending) {
			gAutoReprobePending = false;
		}
		if (gAutoTeardownPending) {
			gAutoTeardownPending = false;
			tearMask = (gPendingTeardownHpdMask != 0u) ? gPendingTeardownHpdMask : 0xFFFFFFFFu;
			forceTearMask = gPendingForceTeardownHpdMask;
			gPendingTeardownHpdMask = 0u;
			gPendingForceTeardownHpdMask = 0u;
			gAutoTeardownInProgress = true;
			doTeardown = true;
		} else if (gAutoCheckLinkPending) {
			gAutoCheckLinkPending = false;
			doCheckLink = true;
		} else if (gAutoBootProbePending) {
			gAutoBootProbePending = false;
			doBootProbe = true;
		} else if (gAutoReprobePending) {
			const uint64_t nowMs = now_ns() / 1000000ULL;
			if (nowMs < gAutoSm.reprobeEarliestMs) {
				waitMs = gAutoSm.reprobeEarliestMs - nowMs;
			} else {
				gAutoReprobePending = false;
				doReprobe = true;
			}
		} else {
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
			break;
		}
		IOLockUnlock(gAutoLock);

		if (waitMs > 0ULL) {
			const uint32_t sliceMs = (waitMs > 10ULL) ? 10u : static_cast<uint32_t>(waitMs);
			IOSleep(sliceMs);
			continue;
		}
		if (doTeardown) {
			AutoHwLockGuard hwGuard;
			uint32_t effectiveMask = 0u;
			if (tearMask == 0xFFFFFFFFu) {
				effectiveMask = 0xFFFFFFFFu;
			} else {
				const uint32_t forcePins = tearMask & forceTearMask;
				const uint32_t unplugPins = tearMask & ~forceTearMask;
				const uint32_t confirmedUnplug = unplugPins ? confirm_hpd_unplug_mask(unplugPins) : 0u;
				effectiveMask = forcePins | confirmedUnplug;
			}
			if (effectiveMask != 0u) {
				auto runTeardownAndNotify = [&]() {
					teardown_secondary_slots(owner, effectiveMask, /*refreshPipes=*/true);
					uint32_t remaining = 0u;
					const uint64_t nowMs = now_ns() / 1000000ULL;
					IOLockLock(gAutoLock);
					gAutoTeardownInProgress = false;
					remaining = count_active_slots_locked();
					if (remaining == 0u &&
					    gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active) {
						(void)gAutoSm.on_hpd_event(false, nowMs, false);
						strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
					}
					IOLockUnlock(gAutoLock);
					publish_sm_properties(owner);
					if (remaining == 0u) {
						garnet_primary_fb_notify_secondary_inactive(owner);
					}
				};
				const auto *dev = owner ? owner->deviceContext() : nullptr;
				if (dev) {
					// Hold DF C-state disallow + GFXOFF wake across teardown AND primary DET0 re-expand
					// so DF C-state is re-allowed only after onSecondaryDisplayInactive finishes.
					amdgpu::ScopedDfCstateGuard tearOuterDfGuard(dev);
					amdgpu::ScopedGfxOffGuard tearOuterGfxGuard(*dev);
					runTeardownAndNotify();
				} else {
					runTeardownAndNotify();
				}
			} else {
				IOLockLock(gAutoLock);
				gAutoTeardownInProgress = false;
				IOLockUnlock(gAutoLock);
				publish_sm_properties(owner);
			}
		} else if (doCheckLink) {
			AutoHwLockGuard hwGuard;
			check_active_secondary_dp_link(owner);
		} else if (doBootProbe) {
			AutoHwLockGuard hwGuard;
			run_probe_and_bringup(owner, /*isHpdReprobe=*/false);
		} else if (doReprobe) {
			AutoHwLockGuard hwGuard;
			run_probe_and_bringup(owner, /*isHpdReprobe=*/true);
		}
	}

	if (owner) owner->release();
	__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
}

// Caller holds gAutoLock and has already queued pending work.
// Increments gAutoThreadsAlive under gAutoLock so autoSecondaryShutdown() cannot
// race past a freshly claimed spawn before auto_worker_main starts.
bool claim_worker_spawn_locked() {
	if (gAutoWorkerRunning || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return false;
	}
	gAutoWorkerRunning = true;
	__atomic_add_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
	return true;
}

void start_claimed_auto_worker(GarnetDriver *owner) {
	if (!owner || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		if (gAutoLock) {
			IOLockLock(gAutoLock);
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
		}
		__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
		return;
	}
	owner->retain();
	thread_t th = nullptr;
	if (kernel_thread_start(&auto_worker_main, owner, &th) != KERN_SUCCESS) {
		owner->release();
		if (gAutoLock) {
			IOLockLock(gAutoLock);
			gAutoWorkerRunning = false;
			IOLockUnlock(gAutoLock);
		}
		__atomic_sub_fetch(&gAutoThreadsAlive, 1u, __ATOMIC_ACQ_REL);
		return;
	}
	thread_deallocate(th);
}

} // namespace

void autoPreparePersistentSlots(GarnetDriver *owner) {
	if (!owner || !multiDisplayLatchedOn() || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return;
	}
	ensure_auto_lock();
	if (bind(owner) != 0u) return;

	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	rdna4hdmiauto::PrimaryExclusion priEx {};
	(void)read_primary_exclusion(primaryOtg, nullptr, &priEx);
	const uint32_t priDig  = priEx.valid ? priEx.dig  : 0xFFu;
	const uint32_t priLink = priEx.valid ? priEx.link : 0xFFu;
	const uint32_t priHpd  = priEx.valid ? priEx.hpd  : 0xFFu;

	rdna4hdmiauto::SecondaryRoute routes[rdna4det::kNumPipes] {};
	const uint32_t routeCount = build_routes_from_vfct(
	    owner, primaryOtg, priDig, priLink, priHpd, routes);
	uint32_t nonPrimaryCount = 0u;
	for (uint32_t i = 0u; i < routeCount; ++i) {
		if (!rdna4hdmiauto::route_conflicts_primary(routes[i], primaryOtg, priDig, priLink, priHpd)) {
			++nonPrimaryCount;
		}
	}
	const uint32_t slotCount = rdna4hdmiauto::persistent_secondary_slot_count(
	    nonPrimaryCount > 0u ? nonPrimaryCount : 3u, GARNET_DISP_INDEX_MAX);
	const uint32_t created = GarnetDisplayNub::ensureSlots(owner, slotCount);
	__atomic_store_n(&gPreparedSlotCount, created, __ATOMIC_RELEASE);
	RDNA4LOG("multi-display: prepared %u persistent secondary framebuffer slot(s) (routes=%u, maxHeads=%u)",
	         created, nonPrimaryCount, 1u + created);
}

void autoBringupSecondary(GarnetDriver *owner) {
	if (!owner || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) return;
	ensure_auto_lock();
	const uint32_t slotCount = __atomic_load_n(&gPreparedSlotCount, __ATOMIC_ACQUIRE);
	if (!multiDisplayLatchedOn()) {
		publish_multi_props(owner, false, "off", "none", "disabled", 0u, slotCount);
		return;
	}
	if (!gAutoLock) return;
	bool spawn = false;
	bool accepted = false;
	IOLockLock(gAutoLock);
	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) == 0u) {
		ensure_sm_inited_locked();
		gAutoBootProbePending = true;
		spawn = claim_worker_spawn_locked();
		accepted = true;
	}
	IOLockUnlock(gAutoLock);
	if (!accepted) return;
	publish_multi_props(owner, true, "probing", "none", "ok", 0u, slotCount);
	if (spawn) {
		start_claimed_auto_worker(owner);
	}
}

void autoSecondaryOnHpd(GarnetDriver *owner, uint32_t hpd, bool senseHigh, bool isShortPulse) {
	if (!owner || !multiDisplayLatchedOn() || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) return;
	ensure_auto_lock();
	if (!gAutoLock) return;

	// Never react to primary display's HPD pin (including while primary is DPMS-blanked).
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	rdna4hdmiauto::PrimaryExclusion priEx {};
	(void)read_primary_exclusion(primaryOtg, nullptr, &priEx);
	const uint32_t priHpd = priEx.valid ? priEx.hpd : 0xFFu;
	if (priEx.valid && priHpd == hpd) return;

	bool otherNonPrimaryHigh = false;
	if (!senseHigh) {
		for (uint32_t p = 0u; p < rdna4hpd::kMaxHpdPins; ++p) {
			if (p == priHpd || p == hpd) continue;
			if (rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(p)) ==
			    rdna4hdmiauto::HpdSenseSample::Connected) {
				otherNonPrimaryHigh = true;
				break;
			}
		}
	}

	// Runs inside GPU IH workloop callback: only update gAutoSm under leaf gAutoLock
	// and schedule the serialized async worker (never sleep or take fFbLock/SmuSeq/lease).
	const uint64_t nowMs = now_ns() / 1000000ULL;
	bool spawn = false;

	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	const bool pinActive = find_active_slot_by_hpd_locked(hpd);
	if (!senseHigh && pinActive) {
		// Queue debounced unplug confirmation; auto_worker_main will confirm HPD stays
		// unambiguously Disconnected across kUnplugSettleMs before tearing down or
		// transitioning SM state out of Active.
		if (hpd < 32u) gPendingTeardownHpdMask |= (1u << hpd);
		gAutoTeardownPending = true;
		spawn = claim_worker_spawn_locked();
	} else if (senseHigh && isShortPulse && pinActive) {
		if (!hpd_suppressed_for_modeset_locked(hpd, nowMs)) {
			if (hpd < 32u) gPendingCheckLinkHpdMask |= (1u << hpd);
			gAutoCheckLinkPending = true;
			spawn = claim_worker_spawn_locked();
		}
	} else if (senseHigh && !isShortPulse && !pinActive &&
	           gAutoSm.state == rdna4hdmiauto::MultiDisplayState::Active &&
	           !gAutoSm.s3Suspended) {
		// Hotplug of an additional (3rd/4th) monitor while 2+ displays are already active:
		// always schedule a debounced reprobe so the new head is brought up independently.
		gAutoSm.lastHpdHigh = true;
		gAutoSm.lastEventMs = nowMs;
		gAutoSm.reprobePending = true;
		gAutoSm.reprobeHpd = (hpd < 4u) ? static_cast<uint8_t>(hpd) : 0xFFu;
		gAutoSm.reprobeEarliestMs = nowMs + static_cast<uint64_t>(gAutoSm.debounceMs);
		gAutoReprobePending = true;
		spawn = claim_worker_spawn_locked();
	} else {
		const rdna4hdmiauto::HpdAction act =
		    gAutoSm.on_hpd_event_for_pin(hpd, senseHigh, nowMs, isShortPulse, otherNonPrimaryHigh);
		if (act == rdna4hdmiauto::HpdAction::Teardown) {
			if (hpd < 32u) gPendingTeardownHpdMask |= (1u << hpd);
			gAutoReprobePending = false;
			gAutoCheckLinkPending = false;
			gAutoTeardownPending = true;
			spawn = claim_worker_spawn_locked();
		} else if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
			gAutoReprobePending = true;
			spawn = claim_worker_spawn_locked();
		} else if (act == rdna4hdmiauto::HpdAction::CheckLink) {
			if (hpd < 32u) gPendingCheckLinkHpdMask |= (1u << hpd);
			gAutoCheckLinkPending = true;
			spawn = claim_worker_spawn_locked();
		} else if (!senseHigh) {
			if (!gAutoSm.reprobePending) gAutoReprobePending = false;
			if (gAutoSm.state != rdna4hdmiauto::DualDisplayState::Active) gAutoCheckLinkPending = false;
		}
	}
	IOLockUnlock(gAutoLock);

	if (spawn) {
		start_claimed_auto_worker(owner);
	}
}

void autoSecondarySuspendForS3(GarnetDriver *owner) {
	if (!multiDisplayLatchedOn()) return;
	ensure_auto_lock();
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		ensure_sm_inited_locked();
		gAutoBootProbePending = false;
		gAutoReprobePending = false;
		gAutoTeardownPending = false;
		gPendingTeardownHpdMask = 0u;
		gPendingForceTeardownHpdMask = 0u;
		gAutoCheckLinkPending = false;
		gPendingCheckLinkHpdMask = 0u;
		(void)gAutoSm.on_s3_suspend();
		sync_owned_resource_masks_locked();
		IOLockUnlock(gAutoLock);

		// Drain any in-flight auto_worker_main iteration before tearing down secondary
		// hardware or letting performS3Suspend touch DCN/SMU.
		constexpr uint32_t kS3WorkerDrainMaxMs = 2000u;
		for (uint32_t waitedMs = 0u; waitedMs < kS3WorkerDrainMaxMs; ++waitedMs) {
			IOLockLock(gAutoLock);
			const bool running = gAutoWorkerRunning;
			IOLockUnlock(gAutoLock);
			if (!running) break;
			IOSleep(1);
		}
	}
	quiesce_pipe_bpp_dml_worker(/*freeCall=*/false);
	quiesce_sec_pm_sync_worker(/*freeCall=*/false);
	teardown_active_secondary(owner, /*refreshPipes=*/false, /*forPowerEvent=*/true);
	if (owner) publish_sm_properties(owner);
}

void autoSecondaryPrepareShutdown(GarnetDriver *owner, bool mmioOk) {
	quiesce_pipe_bpp_dml_worker(/*freeCall=*/false);
	quiesce_sec_pm_sync_worker(/*freeCall=*/false);
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
		ensure_sm_inited_locked();
		gAutoBootProbePending = false;
		gAutoReprobePending = false;
		gAutoTeardownPending = false;
		gPendingTeardownHpdMask = 0u;
		gPendingForceTeardownHpdMask = 0u;
		gAutoCheckLinkPending = false;
		gPendingCheckLinkHpdMask = 0u;
		(void)gAutoSm.on_s3_suspend();
		sync_owned_resource_masks_locked();
		IOLockUnlock(gAutoLock);
	} else {
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
	}

	// Bounded wait for any in-flight secondary bringup/HPD worker to observe gAutoStopReq.
	constexpr uint32_t kS5WorkerDrainMaxMs = 2000u;
	for (uint32_t waitedMs = 0u;
	     waitedMs < kS5WorkerDrainMaxMs && __atomic_load_n(&gAutoThreadsAlive, __ATOMIC_ACQUIRE) != 0u;
	     ++waitedMs) {
		IOSleep(1);
	}

	if (mmioOk && owner) {
		uint8_t frlDdcLines[kMaxSecondarySlots] {};
		uint32_t frlCount = 0u;
		if (gAutoLock) {
			IOLockLock(gAutoLock);
			for (const ActiveSecondarySlot &sl : gActiveSlots) {
				if (sl.active && !sl.route.isDp &&
				    sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl) {
					frlDdcLines[frlCount++] = sl.route.ddcLine;
				}
			}
			IOLockUnlock(gAutoLock);
		}
		teardown_active_secondary(owner, /*refreshPipes=*/false, /*forPowerEvent=*/true);
		for (uint32_t i = 0u; i < frlCount; ++i) {
			clearHdmiSinkFrlForShutdown(owner, frlDdcLines[i]);
		}
	} else {
		teardown_active_secondary(nullptr, /*refreshPipes=*/false, /*forPowerEvent=*/true);
	}
	GarnetDisplayNub::quiesceAllForShutdown();
}

void autoSecondaryResumeFromS3(GarnetDriver *owner) {
	resume_pipe_bpp_dml_worker();
	resume_sec_pm_sync_worker();
	if (!owner || !multiDisplayLatchedOn()) return;
	ensure_auto_lock();
	if (!gAutoLock) return;
	(void)bind(owner);

	bool wasActiveBeforeS3 = false;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	wasActiveBeforeS3 = gAutoSm.wasActiveBeforeS3;
	IOLockUnlock(gAutoLock);

	auto probeSecondaryHpd = [&]() -> bool {
		const uint32_t primaryOtg = garnet_primary_fb_active_otg();
		rdna4hdmiauto::PrimaryExclusion priEx {};
		(void)read_primary_exclusion(primaryOtg, nullptr, &priEx);
		const uint32_t priHpd = priEx.valid ? priEx.hpd : 0xFFu;
		for (uint32_t h = 0u; h < rdna4hpd::kMaxHpdPins; ++h) {
			if (h == priHpd) continue;
			if (rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(h)) ==
			    rdna4hdmiauto::HpdSenseSample::Connected) {
				return true;
			}
		}
		return false;
	};

	const bool priBlankedAtStart = garnet_primary_fb_dpms_blanked();
	bool anyHpdHigh = probeSecondaryHpd();
	// After D3cold / BACO reset, secondary HDMI/DP sinks waking from standby may
	// need up to ~500 ms after 5V/PHY restore before asserting HPD high.
	if (!priBlankedAtStart && wasActiveBeforeS3 && !anyHpdHigh) {
		constexpr uint32_t kWakeSettleSlices = 20u;
		constexpr uint32_t kWakeSettleStepMs = 25u;
		for (uint32_t i = 0u; i < kWakeSettleSlices && !anyHpdHigh; ++i) {
			if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
			    garnet_primary_fb_dpms_blanked()) break;
			IOSleep(kWakeSettleStepMs);
			anyHpdHigh = probeSecondaryHpd();
		}
	}

	const uint64_t nowMs = now_ns() / 1000000ULL;
	rdna4hdmiauto::HpdAction act = rdna4hdmiauto::HpdAction::None;
	bool spawn = false;
	bool deferred = false;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	const bool priBlankedNow = garnet_primary_fb_dpms_blanked();
	act = gAutoSm.on_s3_resume(anyHpdHigh, nowMs, priBlankedNow);
	deferred = gAutoSm.deferredForPrimaryDpms;
	if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		gAutoReprobePending = true;
		spawn = claim_worker_spawn_locked();
	}
	IOLockUnlock(gAutoLock);

	if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		if (spawn) {
			start_claimed_auto_worker(owner);
		}
	} else {
		if (deferred) {
			RDNA4LOG("multi-display: S3 resume deferred while primary OTG is DPMS-blanked");
		}
		publish_sm_properties(owner);
	}
}

void autoSecondaryOnPrimaryDpmsUnblank(GarnetDriver *owner) {
	if (!owner || !multiDisplayLatchedOn() || __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return;
	}
	ensure_auto_lock();
	if (!gAutoLock) return;
	const uint64_t nowMs = now_ns() / 1000000ULL;
	bool spawn = false;
	rdna4hdmiauto::HpdAction act = rdna4hdmiauto::HpdAction::None;
	IOLockLock(gAutoLock);
	ensure_sm_inited_locked();
	act = gAutoSm.on_primary_dpms_unblank(nowMs);
	if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		gAutoReprobePending = true;
		spawn = claim_worker_spawn_locked();
	}
	IOLockUnlock(gAutoLock);
	if (act == rdna4hdmiauto::HpdAction::ScheduleReprobe) {
		RDNA4LOG("multi-display: primary DPMS unblanked — resuming deferred secondary bringup");
		if (spawn) {
			start_claimed_auto_worker(owner);
		}
	}
}

bool autoSecondaryIsActive() {
	if (!multiDisplayLatchedOn() || !gAutoLock) return false;
	bool active = false;
	IOLockLock(gAutoLock);
	if (gAutoSmInited && !gAutoSm.s3Suspended) {
		active = (gAutoSm.state == rdna4hdmiauto::DualDisplayState::Active ||
		          gAutoSm.state == rdna4hdmiauto::DualDisplayState::Probing ||
		          gAutoTeardownPending ||
		          gAutoTeardownInProgress ||
		          count_active_slots_locked() > 0u);
	}
	IOLockUnlock(gAutoLock);
	return active;
}

bool autoSecondaryScanoutLit() {
	if (!multiDisplayLatchedOn() || !gAutoLock) return false;
	bool lit = false;
	IOLockLock(gAutoLock);
	if (gAutoSmInited && !gAutoSm.s3Suspended) {
		if (gAutoSm.state == rdna4hdmiauto::DualDisplayState::Probing ||
		    gAutoTeardownInProgress) {
			lit = true;
		} else {
			for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
				if (!gActiveSlots[i].active) continue;
				rdna4hdmiauto::SecondaryScanoutSlot st = gActiveSlots[i].scanout;
				st.active = true;
				if (rdna4hdmiauto::secondary_slot_scanout_lit(st)) {
					lit = true;
					break;
				}
			}
		}
	}
	IOLockUnlock(gAutoLock);
	return lit;
}

bool autoSecondaryBeforePlaneUnblank(GarnetDriver *owner, uint32_t displayIndex) {
	if (!owner || displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock ||
	    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked()) {
		return false;
	}
	bool needDpLinkWake = false;
	IOLockLock(gAutoLock);
	ActiveSecondarySlot &sl = gActiveSlots[displayIndex - 1u];
	if (!sl.active) {
		IOLockUnlock(gAutoLock);
		return false;
	}
	sl.scanout.active = true;
	sl.scanout.prevFlipsRetired = sl.scanout.flipsRetired;
	sl.scanout.prevHubpBlanked = sl.scanout.hubpBlanked;
	sl.scanout.unblankPending = true;
	sl.scanout.flipsRetired = false;
	sl.scanout.hubpBlanked = false;
	needDpLinkWake = sl.route.isDp && sl.mode.isDp && sl.dpmsLinkOff;
	IOLockUnlock(gAutoLock);

	auto rollbackPending = [&]() {
		IOLockLock(gAutoLock);
		ActiveSecondarySlot &cur = gActiveSlots[displayIndex - 1u];
		if (cur.active) {
			cur.scanout.unblankPending = false;
			cur.scanout.flipsRetired = cur.scanout.prevFlipsRetired;
			cur.scanout.hubpBlanked = cur.scanout.prevHubpBlanked;
		}
		IOLockUnlock(gAutoLock);
		schedule_sec_pm_sync_async();
	};

	// Wake RunPM, raise active display count, and re-pin UCLK strictly outside gAutoLock
	// and strictly before waking any DPMS-asleep DP link or clearing HUBP_BLANK_EN.
	bool ok = (owner->ensureAwakeForDisplay() == kIOReturnSuccess);
	if (ok) {
		owner->notePrimaryDisplayActive(!garnet_primary_fb_dpms_blanked());
		ok = garnet_primary_fb_prepare_for_secondary(owner, /*secondarySegs=*/0u);
	}
	if (!ok) {
		rollbackPending();
		return false;
	}

	if (needDpLinkWake) {
		if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
		    garnet_primary_fb_transitions_blocked() || bind(owner) != 0u) {
			rollbackPending();
			return false;
		}
		const auto *dev = owner->deviceContext();
		if (!dev) {
			rollbackPending();
			return false;
		}
		struct ScopedSlotSnap {
			ActiveSecondarySlot *ptr { nullptr };
			~ScopedSlotSnap() {
				if (ptr) IOFree(ptr, sizeof(ActiveSecondarySlot));
			}
		} snapGuard { static_cast<ActiveSecondarySlot *>(IOMalloc(sizeof(ActiveSecondarySlot))) };
		if (!snapGuard.ptr) {
			rollbackPending();
			return false;
		}
		bzero(snapGuard.ptr, sizeof(ActiveSecondarySlot));

		AutoHwLockGuard hwGuard;
		bool stillNeedsWake = false;
		IOLockLock(gAutoLock);
		const ActiveSecondarySlot &cur = gActiveSlots[displayIndex - 1u];
		if (cur.active && cur.route.isDp && cur.mode.isDp && cur.dpmsLinkOff) {
			*snapGuard.ptr = cur;
			stillNeedsWake = true;
		}
		IOLockUnlock(gAutoLock);

		if (stillNeedsWake) {
			const ActiveSecondarySlot &snap = *snapGuard.ptr;
			if (rdna4hdmiauto::classify_hpd_sense(read_hpd_sense_ro(snap.route.hpd)) ==
			    rdna4hdmiauto::HpdSenseSample::Disconnected) {
				rollbackPending();
				return false;
			}
			amdgpu::ScopedDfCstateGuard wakeDfGuard(dev);
			amdgpu::ScopedGfxOffGuard wakeGfxGuard(*dev);
			SecondaryModesetHpdGuard hpdGuard(snap.route.hpd);
			uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
			const uint32_t dprefClkHz =
			    resolve_live_dpref_clk_hz(owner, garnet_primary_fb_active_otg(), &maxDispKhz, &maxDppKhz);
			const rdna4secdp::HpoEncoderExclusion hpoExcl = collect_live_hpo_exclusion(displayIndex);
			rdna4secdp::SecDpBringupOptions dpOpts {};
			dpOpts.primaryPipe = snap.hubp;
			dpOpts.partnerPipe = snap.odmCombined ? snap.partnerPipe : 0xFFFFFFFFu;
			dpOpts.odmCombine = snap.odmCombined;
			dpOpts.hpoExclusion = hpoExcl;

			const uint8_t savedRate = snap.trainedRate ? snap.trainedRate : snap.mode.dpLinkRate;
			const rdna4aux::ActiveOutput dpOut = rdna4secdp::make_secondary_dp_output(
			    snap.route, rdna4aux::isUhbrRateCode(savedRate), snap.otg & 3u, snap.route.link & 3u);
			ScopedAuxExclusive auxTxn(snap.route.auxLine);
			if (auxTxn.held()) ddc_aux_set_modeset_active(snap.route.auxLine, true);
			SecDpLeaseHolder lease;
			SecDpHwCookie ck { owner, dpOut, &lease, maxDispKhz, maxDppKhz };
			const rdna4modeset::Hw dpHw = make_sec_dp_hw(&ck);
			const rdna4ddcpad::DdcPadHw padHw = make_sec_pad_hw(&ck);
			uint8_t wokeRate = savedRate;
			const bool woke = rdna4secdp::wake_secondary_dp_link_hw(
			    dpHw, &padHw, snap.route, snap.dpcd, snap.mode, snap.dpmsSavedDp,
			    dprefClkHz, &dpOpts, &wokeRate);
			if (woke && snap.mode.hdrEnabled && lease.ensure()) {
				bool usedVsc = false;
				const auto wokeOut = rdna4secdp::make_secondary_dp_output(
				    snap.route, rdna4aux::isUhbrRateCode(wokeRate), snap.otg & 3u, snap.route.link & 3u);
				(void)rdna4modeset::enterHdr10Signaling(
				    dpHw, wokeOut, snap.dpcd, snap.mode.bpc ? snap.mode.bpc : 10u,
				    rdna4modeset::defaultBt2020HdrMeta(), &usedVsc);
			}
			lease.release();
			if (auxTxn.held()) ddc_aux_set_modeset_active(snap.route.auxLine, false);
			if (!woke) {
				RDNA4LOG("multi-display: DP index=%u OTG%u AUX%u DPMS wake failed",
				         displayIndex, snap.otg, snap.route.auxLine);
				rollbackPending();
				return false;
			}
			IOLockLock(gAutoLock);
			ActiveSecondarySlot &live = gActiveSlots[displayIndex - 1u];
			if (live.active && live.otg == snap.otg) {
				live.dpmsLinkOff = false;
				live.dpmsSavedDp = {};
				live.trainedRate = wokeRate;
				live.mode.dpLinkRate = wokeRate;
				live.agdcState.trained_link_rate = wokeRate;
				format_active_summary_locked();
			}
			IOLockUnlock(gAutoLock);
			RDNA4LOG("multi-display: DP index=%u OTG%u AUX%u woke from DPMS D3 (%s rate=%#x dsc=%u)",
			         displayIndex, snap.otg, snap.route.auxLine,
			         rdna4aux::isUhbrRateCode(wokeRate) ? "UHBR" : "8b/10b",
			         wokeRate, snap.mode.dscEnabled ? 1u : 0u);
		}
	}
	return true;
}

void autoSecondaryOnPlanePowerDone(GarnetDriver *owner, uint32_t displayIndex,
                                   bool powerOn, bool flipsRetired, bool hwOk) {
	if (displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock) return;
	bool wantDpLinkSleep = false;
	IOLockLock(gAutoLock);
	ActiveSecondarySlot &sl = gActiveSlots[displayIndex - 1u];
	if (sl.active) {
		sl.scanout.active = true;
		sl.scanout.unblankPending = false;
		if (!powerOn) {
			if (flipsRetired && hwOk) {
				sl.scanout.flipsRetired = true;
				sl.scanout.hubpBlanked = true;
				wantDpLinkSleep = (owner != nullptr) && sl.route.isDp && sl.mode.isDp && !sl.dpmsLinkOff;
			} else {
				sl.scanout.flipsRetired = false;
				sl.scanout.hubpBlanked = false;
			}
		} else if (hwOk) {
			sl.scanout.flipsRetired = false;
			sl.scanout.hubpBlanked = false;
			sl.scanout.prevFlipsRetired = false;
			sl.scanout.prevHubpBlanked = false;
			sl.dpmsLinkOff = false;
			sl.dpmsSavedDp = {};
		} else {
			sl.scanout.flipsRetired = sl.scanout.prevFlipsRetired;
			sl.scanout.hubpBlanked = sl.scanout.prevHubpBlanked;
		}
	}
	IOLockUnlock(gAutoLock);

	if (wantDpLinkSleep && owner &&
	    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) == 0u &&
	    !garnet_primary_fb_transitions_blocked() &&
	    owner->ensureAwakeForDisplay() == kIOReturnSuccess &&
	    bind(owner) == 0u) {
		const auto *dev = owner->deviceContext();
		struct ScopedSlotSnap {
			ActiveSecondarySlot *ptr { nullptr };
			~ScopedSlotSnap() {
				if (ptr) IOFree(ptr, sizeof(ActiveSecondarySlot));
			}
		} snapGuard { static_cast<ActiveSecondarySlot *>(IOMalloc(sizeof(ActiveSecondarySlot))) };
		if (dev && snapGuard.ptr) {
			bzero(snapGuard.ptr, sizeof(ActiveSecondarySlot));
			AutoHwLockGuard hwGuard;
			bool canSleepLink = false;
			IOLockLock(gAutoLock);
			const ActiveSecondarySlot &cur = gActiveSlots[displayIndex - 1u];
			if (cur.active && cur.route.isDp && cur.mode.isDp &&
			    cur.scanout.hubpBlanked && !cur.scanout.unblankPending && !cur.dpmsLinkOff) {
				*snapGuard.ptr = cur;
				canSleepLink = true;
			}
			IOLockUnlock(gAutoLock);

			if (canSleepLink) {
				const ActiveSecondarySlot &snap = *snapGuard.ptr;
				amdgpu::ScopedDfCstateGuard sleepDfGuard(dev);
				amdgpu::ScopedGfxOffGuard sleepGfxGuard(*dev);
				SecondaryModesetHpdGuard hpdGuard(snap.route.hpd);
				const uint8_t curRate = snap.trainedRate ? snap.trainedRate : snap.mode.dpLinkRate;
				const bool isHpo = rdna4aux::isUhbrRateCode(curRate);
				const rdna4aux::ActiveOutput dpOut = rdna4secdp::make_secondary_dp_output(
				    snap.route, isHpo, snap.otg & 3u, snap.route.link & 3u);
				ScopedAuxExclusive auxTxn(snap.route.auxLine);
				if (auxTxn.held()) ddc_aux_set_modeset_active(snap.route.auxLine, true);
				SecDpLeaseHolder lease;
				SecDpHwCookie ck { owner, dpOut, &lease, 0u, 0u };
				const rdna4modeset::Hw dpHw = make_sec_dp_hw(&ck);
				if (snap.mode.hdrEnabled && lease.ensure()) {
					(void)rdna4modeset::exitHdr10Signaling(dpHw, dpOut, 0u);
				}
				rdna4dpms::DpSavedState saved {};
				const rdna4dpms::OffResult offRes = rdna4dpms::dpStreamOff(dpHw, dpOut, &saved);
				if (!saved.valid) {
					saved.valid = true;
					saved.linkRate = curRate;
					saved.laneCount = snap.mode.dpLanes ? snap.mode.dpLanes : 4u;
					saved.isHpo = isHpo;
				}
				lease.release();
				if (auxTxn.held()) ddc_aux_set_modeset_active(snap.route.auxLine, false);
				if (offRes.streamBlanked || offRes.phyDisabled || offRes.sinkD3Written) {
					IOLockLock(gAutoLock);
					ActiveSecondarySlot &live = gActiveSlots[displayIndex - 1u];
					if (live.active && live.otg == snap.otg && live.scanout.hubpBlanked) {
						live.dpmsLinkOff = true;
						live.dpmsSavedDp = saved;
					}
					IOLockUnlock(gAutoLock);
					RDNA4LOG("multi-display: DP index=%u OTG%u AUX%u entered DPMS D3 (%s rate=%#x d3=%u phyOff=%u)",
					         displayIndex, snap.otg, snap.route.auxLine,
					         isHpo ? "UHBR" : "8b/10b", curRate,
					         offRes.sinkD3Written ? 1u : 0u, offRes.phyDisabled ? 1u : 0u);
				}
			}
		}
	}
	// Dispatch UCLK / RunPM recompute asynchronously via thread_call outside gAutoLock and lease.
	schedule_sec_pm_sync_async();
}

uint32_t autoSecondaryOwnedHpdMask() {
	if (!multiDisplayLatchedOn()) return 0u;
	return __atomic_load_n(&gOwnedHpdMask, __ATOMIC_ACQUIRE);
}

void autoSecondaryOwnedResourceMasks(uint32_t *hpdMask,
                                     uint32_t *digMask,
                                     uint32_t *linkMask,
                                     uint32_t *otgMask) {
	const bool enabled = multiDisplayLatchedOn();
	if (hpdMask)  *hpdMask  = enabled ? __atomic_load_n(&gOwnedHpdMask, __ATOMIC_ACQUIRE) : 0u;
	if (digMask)  *digMask  = enabled ? __atomic_load_n(&gOwnedDigMask, __ATOMIC_ACQUIRE) : 0u;
	if (linkMask) *linkMask = enabled ? __atomic_load_n(&gOwnedLinkMask, __ATOMIC_ACQUIRE) : 0u;
	if (otgMask)  *otgMask  = enabled ? __atomic_load_n(&gOwnedOtgMask, __ATOMIC_ACQUIRE) : 0u;
}

bool querySecondaryAgdcPortState(uint32_t displayIndex, rdna4_agdc_port_state *out) {
	if (!out || displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock) return false;
	bool found = false;
	IOLockLock(gAutoLock);
	const ActiveSecondarySlot &sl = gActiveSlots[displayIndex - 1u];
	if (sl.active) {
		*out = sl.agdcState;
		found = true;
	}
	IOLockUnlock(gAutoLock);
	return found;
}

void sync_secondary_hdr10_gamma_locked(uint32_t displayIndex,
                                       uint32_t leadOtg,
                                       uint32_t activePartner,
                                       uint32_t priorPartner,
                                       bool hdr10Active,
                                       uint32_t metaMaxLumNits,
                                       uint8_t ctaMaxLumCode) {
	if (leadOtg >= DCN41_NUM_PIPES) return;
	if (displayIndex < RDNA4_HDR_REFWHITE_MAX_HEADS) {
		hdrRefWhiteNoteHeadState(displayIndex, true, hdr10Active, metaMaxLumNits, ctaMaxLumCode);
	}
	uint32_t pipes[2] { leadOtg, 0xFFFFFFFFu };
	uint32_t pipeCount = 1u;
	if (activePartner < DCN41_NUM_PIPES && activePartner != leadOtg) {
		pipes[pipeCount++] = activePartner;
	}
	if (hdr10Active && displayIndex < RDNA4_HDR_REFWHITE_MAX_HEADS) {
		(void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
		    pipes, pipeCount,
		    hdrRefWhiteEffectiveNits(displayIndex),
		    hdrRefWhitePeakNits(displayIndex),
		    /*applyHwNow=*/false);
	}
	(void)garnet::dcn::sharedDisplayGammaController().setHdr10ActiveForPipes(
	    pipes, pipeCount, hdr10Active);
	if (priorPartner < DCN41_NUM_PIPES && priorPartner != leadOtg && priorPartner != activePartner) {
		(void)garnet::dcn::sharedDisplayGammaController().releaseOdmPartner(priorPartner);
	}
}

bool hdmiFrlAllowedFor(uint32_t dig) {
	if (!hdmiFrlLatchedOn() || !hdmiFrlPhyReady()) return false;
	const uint32_t primaryFrlDig = garnet_primary_fb_frl_dig();
	const uint32_t secFrlMask = __atomic_load_n(&gOwnedFrlDigMask, __ATOMIC_ACQUIRE);
	return rdna4hdmiauto::hdmi_frl_free_for_masks(dig, primaryFrlDig, secFrlMask);
}

bool secondary_link_encoder_flags(uint32_t displayIndex, bool *outIsHpo, bool *outIsFrl) {
	if (outIsHpo) *outIsHpo = false;
	if (outIsFrl) *outIsFrl = false;
	if (displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock) return false;
	bool isHpo = false;
	bool isFrl = false;
	bool active = false;
	IOLockLock(gAutoLock);
	const ActiveSecondarySlot &sl = gActiveSlots[displayIndex - 1u];
	if (sl.active) {
		const uint8_t effRate = sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate;
		isFrl  = !sl.route.isDp &&
		         sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl;
		isHpo  = sl.route.isDp && rdna4aux::isUhbrRateCode(effRate);
		active = true;
	}
	IOLockUnlock(gAutoLock);
	if (active) {
		if (outIsHpo) *outIsHpo = isHpo;
		if (outIsFrl) *outIsFrl = isFrl;
	}
	return active;
}

bool querySecondarySlotLinkInfo(uint32_t displayIndex, SecondarySlotLinkInfo *out) {
	if (!out || displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock) return false;
	*out = SecondarySlotLinkInfo {};
	bool found = false;
	IOLockLock(gAutoLock);
	const ActiveSecondarySlot &sl = gActiveSlots[displayIndex - 1u];
	if (sl.active) {
		out->isDp = sl.route.isDp;
		out->isHdmiMode = sl.mode.isHdmiMode;
		out->linkBpc = sl.mode.bpc ? sl.mode.bpc : 8u;
		out->hdrActive = sl.mode.hdrEnabled;
		out->dig = sl.route.dig;
		out->link = sl.route.link;
		out->hpd = sl.route.hpd;
		out->ddcLine = sl.route.ddcLine;
		out->auxLine = sl.route.auxLine;
		out->trainedLinkRate = sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate;
		out->odmCombined = sl.odmCombined;
		out->partnerPipe = sl.odmCombined ? sl.partnerPipe : 0xFFFFFFFFu;
		out->dpcd = sl.dpcd;
		out->hdmiCaps = sl.mode.caps;
		out->scdc = sl.scdc;
		found = true;
	}
	IOLockUnlock(gAutoLock);
	if (found) {
		rdna4dal::ClockSnapshot snap {};
		if (dcn_dal_clock_snapshot(&snap)) {
			if (snap.dispclk.count > 0u && snap.dispclk.count <= rdna4dal::kDpmMaxLevels) {
				out->maxDispClkKhz = snap.dispclk.kHz[snap.dispclk.count - 1u];
			}
			if (snap.dppclk.count > 0u && snap.dppclk.count <= rdna4dal::kDpmMaxLevels) {
				out->maxDppClkKhz = snap.dppclk.kHz[snap.dppclk.count - 1u];
			}
		}
	}
	return found;
}

bool secondaryCanUseDualDsc(uint32_t displayIndex) {
	if (displayIndex < 1u || displayIndex > kMaxSecondarySlots) return false;
	uint32_t usedMask = 0u;
	bool selfRegistered = false;
	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	if (primaryOtg < DCN41_NUM_PIPES) {
		usedMask |= (1u << primaryOtg);
		if (gDcn.armed && gDcn.dev != nullptr) {
			uint32_t priHubps[4] {};
			const uint32_t src = readSeg(
			    2u, rdna4modeset::kSeg2OptcDataSrcSel + primaryOtg * rdna4modeset::kSeg2OdmStride);
			const uint32_t nPri =
			    rdna4dcn::resolve_hubps_from_optc_src_sel(primaryOtg, src, priHubps, DCN41_NUM_PIPES);
			for (uint32_t i = 0u; i < nPri; ++i) {
				if (priHubps[i] < DCN41_NUM_PIPES) usedMask |= (1u << priHubps[i]);
			}
		}
	}
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			const ActiveSecondarySlot &sl = gActiveSlots[i];
			if (!sl.active) continue;
			if (sl.displayIndex == displayIndex) selfRegistered = true;
			if (sl.otg < DCN41_NUM_PIPES) usedMask |= (1u << sl.otg);
			if (sl.hubp < DCN41_NUM_PIPES) usedMask |= (1u << sl.hubp);
			if (sl.displayIndex != displayIndex && sl.odmCombined &&
			    sl.partnerPipe < DCN41_NUM_PIPES) {
				usedMask |= (1u << sl.partnerPipe);
			}
		}
		IOLockUnlock(gAutoLock);
	}
	uint32_t freePipes = 0u;
	for (uint32_t p = 0u; p < DCN41_NUM_PIPES; ++p) {
		if ((usedMask & (1u << p)) == 0u) ++freePipes;
	}
	return freePipes >= (selfRegistered ? 1u : 2u);
}

namespace {

__attribute__((noinline))
bool solve_runtime_switch_joint_dml(GarnetDriver *owner,
                                    uint32_t displayIndex,
                                    const ActiveSecondarySlot &sl,
                                    const rdna4edidmodes::DetailedTiming &timing,
                                    uint8_t bpc,
                                    uint8_t dpLanes,
                                    uint8_t dpRateCode,
                                    bool isHdmiFrl,
                                    int32_t planeDepth,
                                    rdna4mhdml::JointPlan *outPlan,
                                    uint8_t dscSlices = 0u,
                                    uint16_t dscBppX16 = 0u,
                                    bool forceOdm2to1 = false,
                                    uint32_t preferredPartnerPipe = rdna4multi::kPipeNone,
                                    bool outputYCbCr420 = false) {
	if (!owner || !outPlan) return false;
	struct SwitchDmlScratch {
		PrimaryPlanContext pctx;
		rdna4mhdml::HeadStreamSpec specs[rdna4dml::kMaxStreams];
		ActiveSecondarySlot others[kMaxSecondarySlots];
	};
	struct ScopedSwitchDmlScratch {
		SwitchDmlScratch *ptr { nullptr };
		~ScopedSwitchDmlScratch() {
			if (ptr) IOFree(ptr, sizeof(SwitchDmlScratch));
		}
	} scratchGuard { static_cast<SwitchDmlScratch *>(IOMalloc(sizeof(SwitchDmlScratch))) };
	if (!scratchGuard.ptr) {
		rdna4mhdml::reset_joint_plan(outPlan);
		outPlan->failStage = rdna4mhdml::FailStage::Oom;
		return false;
	}
	bzero(scratchGuard.ptr, sizeof(SwitchDmlScratch));
	PrimaryPlanContext &pctx = scratchGuard.ptr->pctx;
	capture_primary_plan_context(owner, &pctx);

	rdna4mhdml::HeadStreamSpec (&specs)[rdna4dml::kMaxStreams] = scratchGuard.ptr->specs;
	uint32_t nSpecs = 0u;
	specs[nSpecs] = build_primary_stream_spec(pctx);
	populate_live_hubp_surface_on_spec(pctx.primaryOtg, specs[nSpecs]);
	++nSpecs;

	ActiveSecondarySlot (&others)[kMaxSecondarySlots] = scratchGuard.ptr->others;
	uint32_t otherCount = 0u;
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			if (!gActiveSlots[i].active || gActiveSlots[i].displayIndex == displayIndex) continue;
			others[otherCount++] = gActiveSlots[i];
		}
		IOLockUnlock(gAutoLock);
	}
	for (uint32_t oi = 0u; oi < otherCount && nSpecs + 1u < rdna4dml::kMaxStreams; ++oi) {
		const ActiveSecondarySlot &o = others[oi];
		const bool oFrl = !o.route.isDp &&
		                  (o.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
		specs[nSpecs] = build_secondary_stream_spec(
		    o.displayIndex, o.route, o.otg, o.mode.timing,
		    o.mode.bpc ? o.mode.bpc : 8u, o.mode.dpLanes,
		    o.trainedRate ? o.trainedRate : o.mode.dpLinkRate, oFrl, o.planeDepth,
		    o.mode.dscEnabled ? o.mode.dscSlices : 0u,
		    o.mode.dscEnabled ? o.mode.dscBppX16 : 0u,
		    o.odmCombined, o.odmCombined ? o.partnerPipe : rdna4multi::kPipeNone,
		    o.mode.useYCbCr420);
		populate_live_hubp_surface_on_spec(o.otg, specs[nSpecs]);
		++nSpecs;
	}

	specs[nSpecs++] = build_secondary_stream_spec(
	    displayIndex, sl.route, sl.otg, timing,
	    bpc, dpLanes, dpRateCode, isHdmiFrl, planeDepth, dscSlices, dscBppX16,
	    forceOdm2to1, preferredPartnerPipe, outputYCbCr420);

	return solveMultiHeadDml(owner, specs, nSpecs, outPlan);
}

SecondaryPlaneDmlInput make_sec_plane_dml_input(const rdna4mhdml::SolvedHead *solved,
                                                uint32_t dchubRefClkKhz,
                                                int32_t planeDepth,
                                                bool isDp,
                                                bool isHdmiFrl,
                                                uint8_t linkBpc,
                                                uint8_t dpLanes,
                                                uint8_t dpLinkRate,
                                                uint8_t dscSlices = 0u,
                                                uint16_t dscBppX16 = 0u,
                                                uint32_t partnerPipe = rdna4secplane::kNoPrimaryPipe,
                                                uint32_t plannedDetSegsPartner = 0u,
                                                bool outputYCbCr420 = false) {
	SecondaryPlaneDmlInput dmlIn {};
	if (solved && solved->valid && solved->hubpRegs[0].valid) {
		dmlIn.dmlHubp = &solved->hubpRegs[0];
		dmlIn.dmlTtu = &solved->ttu[0];
		if (partnerPipe < rdna4secplane::kNumPipes && solved->dppCount >= 2u && solved->hubpRegs[1].valid) {
			dmlIn.dmlHubpPartner = &solved->hubpRegs[1];
			dmlIn.dmlTtuPartner = &solved->ttu[1];
		}
		dmlIn.dchubRefClkKhz = dchubRefClkKhz;
	}
	dmlIn.partnerPipe = partnerPipe;
	dmlIn.plannedDetSegsPartner = (partnerPipe < rdna4secplane::kNumPipes) ? plannedDetSegsPartner : 0u;
	dmlIn.planeDepth = planeDepth;
	dmlIn.isDp = isDp;
	dmlIn.isHdmiFrl = isHdmiFrl;
	dmlIn.outputYCbCr420 = !isDp && !isHdmiFrl && outputYCbCr420;
	dmlIn.linkBpc = linkBpc ? linkBpc : 8u;
	dmlIn.dpLanes = isDp ? dpLanes : 0u;
	dmlIn.dpLinkRate = isDp ? dpLinkRate : 0u;
	dmlIn.dscSlices = dscSlices;
	dmlIn.dscBppX16 = dscBppX16;
	return dmlIn;
}

void ensure_secondary_dig_routing_hw(GarnetDriver *owner, const ActiveSecondarySlot &sl) {
	if (!owner || sl.otg >= DCN41_NUM_PIPES || sl.route.dig >= 4u || sl.route.link >= 4u) return;
	if (!sl.route.isDp && sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl) return;
	if (sl.route.isDp && rdna4aux::isUhbrRateCode(sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate)) return;
	if (bind(owner) != 0u) return;

	SecDpLeaseHolder lease;
	if (!lease.ensure()) return;

	const uint32_t digBase = sl.route.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t feReg = rdna4modeset::kSeg2Dig0FeCntl + digBase;
	const uint32_t mapReg = rdna4modeset::kSeg2Dig0StreamMap + sl.route.dig;
	const uint32_t feCur = readSeg(2u, feReg);
	const uint32_t mapCur = readSeg(2u, mapReg);
	const uint32_t wantOtg = sl.otg & 7u;
	const uint32_t wantLink = sl.route.link & 7u;

	const bool feDrift = (feCur != 0xFFFFFFFFu) && ((feCur & 7u) != wantOtg);
	const bool mapDrift = (mapCur != 0xFFFFFFFFu) && ((mapCur & 7u) != wantLink);
	if (feDrift || mapDrift) {
		const uint32_t feNext = feDrift ? ((feCur & ~7u) | wantOtg) : feCur;
		const uint32_t mapNext = mapDrift ? ((mapCur & ~7u) | wantLink) : mapCur;
		if (feDrift) (void)writeSegAllowlisted(2u, feReg, feNext, "sec-dig-heal");
		if (mapDrift) (void)writeSegAllowlisted(2u, mapReg, mapNext, "sec-dig-heal");
		RDNA4LOG("multi-display: repaired DIG%u routing (fe=%#x->%#x map=%#x->%#x) for OTG%u",
		         static_cast<unsigned>(sl.route.dig), feCur, feNext, mapCur, mapNext, sl.otg);
	}
	lease.release();
}

void restore_previous_secondary_plane(GarnetDriver *owner,
                                      uint32_t displayIndex,
                                      uint32_t primaryOtg,
                                      const ActiveSecondarySlot &sl,
                                      const rdna4mhdml::JointPlan *rollbackPlan,
                                      SecondaryPlaneInfo *planeInfoOut) {
	ensure_secondary_dig_routing_hw(owner, sl);
	const uint32_t targetDisplayId = 1u + displayIndex;
	const rdna4mhdml::SolvedHead *rbSolved =
	    (rollbackPlan && rollbackPlan->ok) ? rdna4mhdml::find_solved_head(*rollbackPlan, targetDisplayId) : nullptr;
	const uint32_t rbPartner = (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES && sl.partnerPipe != sl.hubp)
	                               ? sl.partnerPipe
	                               : rdna4secplane::kNoPrimaryPipe;
	const uint32_t rbUnclocked = (1u << sl.hubp) |
	                             ((rbPartner < DCN41_NUM_PIPES) ? (1u << rbPartner) : 0u);
	if (rollbackPlan && rollbackPlan->ok) {
		(void)applyMultiHeadCrbPlan(owner, rollbackPlan->topoPlan, rbUnclocked);
	}
	const uint32_t rbDet = (rbSolved && rbSolved->detSegments[0] > 0u)
	                           ? rbSolved->detSegments[0]
	                           : (sl.plannedDetSegs > 0u ? sl.plannedDetSegs : rdna4hdmiauto::kMinSecondaryDetSegs);
	const uint32_t rbDetPartner = (rbPartner < DCN41_NUM_PIPES)
	                                  ? ((rbSolved && rbSolved->detSegments[1] > 0u)
	                                         ? rbSolved->detSegments[1]
	                                         : (sl.plannedDetSegsPartner > 0u ? sl.plannedDetSegsPartner : rbDet))
	                                  : 0u;
	const bool rbFrl = !sl.route.isDp && (sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
	const SecondaryPlaneDmlInput rbDml = make_sec_plane_dml_input(
	    rbSolved, rollbackPlan ? rollbackPlan->dchubRefClkKhz : 0u,
	    sl.planeDepth, sl.route.isDp, rbFrl,
	    sl.mode.bpc ? sl.mode.bpc : 8u, sl.mode.dpLanes,
	    sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate,
	    sl.mode.dscEnabled ? sl.mode.dscSlices : 0u,
	    sl.mode.dscEnabled ? sl.mode.dscBppX16 : 0u,
	    rbPartner, rbDetPartner, sl.mode.useYCbCr420);
	(void)bringupSecondaryPlane(owner, displayIndex, sl.hubp, sl.otg, primaryOtg,
	                            sl.mode.timing, rbDet, planeInfoOut, &rbDml);
}

} // namespace

__attribute__((noinline))
bool autoSecondarySwitchMode(GarnetDriver *owner,
                             uint32_t displayIndex,
                             const rdna4edidmodes::DetailedTiming &target,
                             int32_t depth,
                             bool wantHdr10,
                             uint8_t linkBpcCap,
                             const uint8_t *edid,
                             size_t edidLen,
                             uint8_t *outLinkBpc,
                             bool *outHdrActive,
                             GarnetDispSnap *outSnap,
                             uint32_t *outHTotal,
                             uint32_t *outVTotal,
                             const rdna4modeset::HdrMeta *hdrMetaOverride) {
	if (!owner || displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock ||
	    (depth != 0 && depth != 1) || target.width < 640u || target.height < 480u ||
	    target.pixelClockHz < 25000000ULL) {
		return false;
	}
	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked() ||
	    owner->ensureAwakeForDisplay() != kIOReturnSuccess ||
	    bind(owner) != 0u) {
		return false;
	}

	AutoHwLockGuard hwGuard;
	struct SwitchModeScratch {
		ActiveSecondarySlot sl;
		SecondaryPlaneInfo planeInfo;
		rdna4secdp::SecDpPlanLadder dpLadder;
	};
	struct ScopedSwitchModeScratch {
		SwitchModeScratch *ptr { nullptr };
		~ScopedSwitchModeScratch() {
			if (ptr) IOFree(ptr, sizeof(SwitchModeScratch));
		}
	} modeScratchGuard { static_cast<SwitchModeScratch *>(IOMalloc(sizeof(SwitchModeScratch))) };
	if (!modeScratchGuard.ptr) return false;
	bzero(modeScratchGuard.ptr, sizeof(SwitchModeScratch));
	ActiveSecondarySlot &sl = modeScratchGuard.ptr->sl;
	sl.otg = 0xFFFFFFFFu;
	sl.hubp = 0xFFFFFFFFu;
	IOLockLock(gAutoLock);
	if (gActiveSlots[displayIndex - 1u].active) {
		sl = gActiveSlots[displayIndex - 1u];
	}
	IOLockUnlock(gAutoLock);
	if (!sl.active || sl.otg >= DCN41_NUM_PIPES || sl.hubp >= DCN41_NUM_PIPES) {
		return false;
	}

	const auto *dev = owner->deviceContext();
	if (!dev) return false;
	amdgpu::ScopedDfCstateGuard dfCstateGuard(dev);
	amdgpu::ScopedGfxOffGuard gfxOffGuard(*dev);
	SecondaryModesetHpdGuard hpdGuard(sl.route.hpd);

	const uint32_t primaryOtg = garnet_primary_fb_active_otg();
	if (sl.otg == primaryOtg) return false;

	const uint32_t targetPitchPx = rdna4secplane::aligned_pitch_px(target.width);
	const uint32_t targetPitchBytes = targetPitchPx * 4u;
	const uint64_t targetFrameBytes = static_cast<uint64_t>(targetPitchBytes) * target.height;
	if (targetPitchBytes > rdna4secplane::kMaxPitchBytes ||
	    targetFrameBytes == 0ULL || targetFrameBytes > rdna4secplane::kMaxFrameBytes) {
		return false;
	}

	const bool sameGeom = (target.width == sl.mode.timing.width &&
	                       target.height == sl.mode.timing.height);
	const bool sameTiming = sameGeom &&
	                        target.pixelClockHz == sl.mode.timing.pixelClockHz &&
	                        target.hBlank == sl.mode.timing.hBlank &&
	                        target.vBlank == sl.mode.timing.vBlank &&
	                        target.hSyncOffset == sl.mode.timing.hSyncOffset &&
	                        target.hSyncWidth == sl.mode.timing.hSyncWidth &&
	                        target.vSyncOffset == sl.mode.timing.vSyncOffset &&
	                        target.vSyncWidth == sl.mode.timing.vSyncWidth;

	const uint8_t sinkMaxBpc = (edid && edidLen >= rdna4edidmodes::BlockSize)
	                               ? rdna4edidmodes::edidMaxBpc(edid, edidLen)
	                               : 8u;
	const uint8_t cappedBpc = (linkBpcCap >= 10u) ? ((linkBpcCap >= 12u) ? 12u : 10u) : 8u;
	const uint8_t desiredBpc = ((depth == 1 || wantHdr10) && sinkMaxBpc >= 10u && cappedBpc >= 10u) ? 10u : 8u;
	const auto hdrMeta = hdrMetaOverride ? *hdrMetaOverride : rdna4modeset::defaultBt2020HdrMeta();
	rdna4edidmodes::CtaColorCaps secCtaCaps {};
	if (edid && edidLen >= 256u) {
		rdna4edidmodes::parseCtaColorCaps(edid, edidLen, &secCtaCaps);
	}
	const uint8_t secCtaMaxLum = (secCtaCaps.maxLum != 0u) ? secCtaCaps.maxLum : sl.ctaMaxLumCode;
	const uint32_t targetDisplayId = 1u + displayIndex;

	uint8_t nextLinkBpc = sl.mode.bpc ? sl.mode.bpc : 8u;
	bool nextHdrActive = sl.mode.hdrEnabled;
	bool nextUseYCbCr420 = sl.mode.useYCbCr420;
	uint32_t nextTmdsCharRateKhz = sl.mode.tmdsCharRateKhz;
	bool nextNeedsScrambling = sl.mode.needsTmdsScrambling;
	bool nextDscEnabled = sl.mode.dscEnabled;
	uint8_t nextDscSlices = sl.mode.dscEnabled ? sl.mode.dscSlices : 0u;
	uint16_t nextDscBppX16 = sl.mode.dscEnabled ? sl.mode.dscBppX16 : 0u;
	bool nextOdmCombined = sl.odmCombined;
	uint32_t nextPartnerPipe = sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone;
	uint8_t nextTrainedRate = sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate;
	uint32_t nextHpoSe = sl.hpoSe;
	uint32_t nextHpoLe = sl.hpoLe;
	uint32_t nextPlannedDetSegs = sl.plannedDetSegs;
	uint32_t nextPlannedDetSegsPartner = sl.odmCombined ? sl.plannedDetSegsPartner : 0u;
	rdna4hdmi::HdmiPriorLink nextHdmiPrior = sl.hdmiPrior;
	SecondaryPlaneInfo &planeInfo = modeScratchGuard.ptr->planeInfo;
	bool planeReplaced = false;

	if (!sl.route.isDp) {
		const bool allowSecDualDsc = secondaryCanUseDualDsc(displayIndex);
		uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
		(void)resolve_live_dpref_clk_hz(owner, primaryOtg, &maxDispKhz, &maxDppKhz);
		uint32_t singlePipeMaxClkKhz = 0u;
		if (maxDispKhz > 0u) {
			singlePipeMaxClkKhz = static_cast<uint32_t>(
			    (static_cast<uint64_t>(maxDispKhz) * 100ULL) / 105ULL);
		}
		if (maxDppKhz > 0u) {
			const uint32_t dppCap = static_cast<uint32_t>(
			    (static_cast<uint64_t>(maxDppKhz) * 100ULL) / 103ULL);
			if (singlePipeMaxClkKhz == 0u || dppCap < singlePipeMaxClkKhz) {
				singlePipeMaxClkKhz = dppCap;
			}
		}
		rdna4hdmi::HdmiModePlan hdmiPlan = planHdmiRuntimeMode(
		    sl.route.dig, target, sl.mode.caps, sl.scdc, desiredBpc, wantHdr10, /*dscBppX16=*/0u,
		    /*allowSdrBpcFallback=*/!wantHdr10, allowSecDualDsc, singlePipeMaxClkKhz);
		if (hdmiPlan.status != rdna4hdmi::HdmiPlanStatus::Ok ||
		    !rdna4fbprimary::depth_supported_on_link(depth, hdmiPlan.bpc)) {
			RDNA4LOG("multi-display: HDMI index=%u mode switch rejected %ux%u@%lluHz bpc=%u hdr=%u dual=%u (status=%u)",
			         displayIndex, target.width, target.height,
			         static_cast<unsigned long long>(target.pixelClockHz),
			         static_cast<unsigned>(desiredBpc), wantHdr10 ? 1u : 0u,
			         allowSecDualDsc ? 1u : 0u,
			         static_cast<unsigned>(hdmiPlan.status));
			return false;
		}
		const bool effectiveHdr = wantHdr10 && hdmiPlan.bpc >= 10u;
		const bool needLinkRetrain = !sameTiming ||
		                             (hdmiPlan.bpc != nextLinkBpc) ||
		                             (hdmiPlan.pixelEncoding != sl.hdmiPrior.pixelEncoding) ||
		                             (hdmiPlan.useDsc != sl.mode.dscEnabled) ||
		                             (hdmiPlan.dscDualEngine != sl.odmCombined) ||
		                             (hdmiPlan.useDsc && hdmiPlan.dscBppX16 != sl.mode.dscBppX16);

		if (!needLinkRetrain) {
			SecDpLeaseHolder lease;
			if (!lease.ensure()) return false;
			SecDpHwCookie ck { owner, rdna4hdmiauto::active_output_for_route(sl.route, sl.mode.isHdmiMode),
			                   &lease, 0u, 0u };
			const rdna4modeset::Hw hw = make_sec_dp_hw(&ck);
			// programPlaneFormat(hw, sl.otg, depth, ...) already resolves and atomically updates all
			// 2:1 ODM HUBP/CNVC/FMT pipes feeding sl.otg under OTG{sl.otg}_MASTER_UPDATE_LOCK;
			// never pass sl.partnerPipe (its OTG is disabled in 2:1 ODM).
			const bool fmtOk = rdna4modeset::programPlaneFormat(
			    hw, sl.otg, depth, rdna4modeset::normalizeLinkBpc(hdmiPlan.bpc),
			    hdmiPlan.transport == rdna4hdmi::HdmiTransport::DviTmds,
			    hdmiPlan.pixelEncoding != rdna4hdmi::HdmiPixelEncoding::YCbCr420);
			if (!fmtOk) {
				lease.release();
				RDNA4LOG("multi-display: HDMI index=%u otg=%u same-timing format program failed (depth=%d odm=%u)",
				         displayIndex, sl.otg, static_cast<int>(depth), sl.odmCombined ? 1u : 0u);
				return false;
			}
			const bool hdrOk = rdna4hdmi::sync_hdmi_hdr10_signaling(
			    hw, sl.otg, sl.route.dig, effectiveHdr, hdrMeta,
			    sl.hdmiPrior.pixelEncoding, sl.hubp, rdna4edidmodes::matchCtaVic(target));
			if (wantHdr10 && !hdrOk) {
				lease.release();
				RDNA4LOG("multi-display: HDMI index=%u otg=%u HDR10 signaling sync failed",
				         displayIndex, sl.otg);
				return false;
			}
			sync_secondary_hdr10_gamma_locked(
			    displayIndex, sl.otg, sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
			    rdna4multi::kPipeNone, effectiveHdr && hdrOk,
			    hdrMeta.maxLuminance, secCtaMaxLum);
			lease.release();
			nextLinkBpc = hdmiPlan.bpc;
			nextHdrActive = effectiveHdr && hdrOk;
		} else {
			// Pre-flight joint DML 2.1 BEFORE touching any hardware registers.
			const bool targetFrl = (hdmiPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
			const bool targetY420 = !targetFrl &&
			                        (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
			const bool targetWantOdm = hdmiPlan.useDsc && hdmiPlan.dscDualEngine;
			const uint32_t prefPartner = (targetWantOdm && sl.odmCombined)
			                                 ? sl.partnerPipe
			                                 : rdna4multi::kPipeNone;
			ScopedJointPlan targetPlan;
			if (!targetPlan.ptr ||
			    !solve_runtime_switch_joint_dml(owner, displayIndex, sl, target,
			                                    hdmiPlan.bpc, 0u, 0u, targetFrl, depth, targetPlan.ptr,
			                                    hdmiPlan.useDsc ? hdmiPlan.dscSlicesH : 0u,
			                                    hdmiPlan.useDsc ? hdmiPlan.dscBppX16 : 0u,
			                                    targetWantOdm, prefPartner, targetY420)) {
				RDNA4LOG("multi-display: HDMI index=%u mode switch %ux%u@%ukHz rejected by joint DML2.1 "
				         "(stage=%s idx=%u detail=%u topo=%s)",
				         displayIndex, target.width, target.height, hdmiPlan.pixelClockKhz,
				         targetPlan.ptr ? rdna4mhdml::fail_stage_name(targetPlan.ptr->failStage) : "oom",
				         targetPlan.ptr ? targetPlan.ptr->failHeadIndex : 0u,
				         targetPlan.ptr ? targetPlan.ptr->failDetail : 0u,
				         targetPlan.ptr ? rdna4multi::alloc_status_name(targetPlan.ptr->topoStatus) : "oom");
				return false;
			}
			const rdna4mhdml::SolvedHead *solvedTarget =
			    rdna4mhdml::find_solved_head(*targetPlan.ptr, targetDisplayId);
			const rdna4multi::PipeTuple *targetPipe =
			    rdna4mhdml::find_pipe_tuple(*targetPlan.ptr, targetDisplayId);
			if (!solvedTarget || !targetPipe || solvedTarget->detSegments[0] == 0u) return false;
			if (targetWantOdm &&
			    (!targetPipe->odmCombine || targetPipe->partnerPipe >= DCN41_NUM_PIPES ||
			     targetPipe->partnerPipe == sl.hubp)) {
				RDNA4LOG("multi-display: HDMI index=%u 2:1 ODM Dual-DSC rejected: no free partner pipe",
				         displayIndex);
				return false;
			}

			// Pre-solve prior mode for clean DML 2.1 rollback if link or plane fails.
			ScopedJointPlan rollbackPlan;
			if (rollbackPlan.ptr) {
				const bool priorFrl = (sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
				(void)solve_runtime_switch_joint_dml(owner, displayIndex, sl, sl.mode.timing,
				                                     sl.mode.bpc ? sl.mode.bpc : 8u, 0u, 0u, priorFrl,
				                                     sl.planeDepth, rollbackPlan.ptr,
				                                     sl.mode.dscEnabled ? sl.mode.dscSlices : 0u,
				                                     sl.mode.dscEnabled ? sl.mode.dscBppX16 : 0u,
				                                     sl.odmCombined,
				                                     sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
				                                     sl.mode.useYCbCr420);
			}

			// Pre-flight DISPCLK/DPPCLK BEFORE shrinking primary DET0 or tearing down the live
			// secondary plane so a transient clock failure leaves the working display untouched.
			if (!preflightHdmiSwitchClocks(owner, sl.otg, hdmiPlan, sl.hdmiPrior, /*coldStart=*/false)) {
				RDNA4LOG("multi-display: HDMI index=%u mode switch %ux%u@%ukHz clock preflight failed; keeping active mode intact",
				         displayIndex, target.width, target.height, hdmiPlan.pixelClockKhz);
				return false;
			}

			const uint32_t needSecDet = rdna4mhdml::secondary_det_total(*targetPlan.ptr, 1u);
			if (needSecDet > 0u && !garnet_primary_fb_prepare_for_secondary(owner, needSecDet)) {
				return false;
			}

			// Always detach secondary plane across timing/link switches so HUBP/DLG/TTU/DET
			// are reprogrammed cleanly from joint DML 2.1 and verified live post-DPG.
			if (!teardownSecondaryPlane(owner, displayIndex)) return false;
			planeReplaced = true;
			rollback_blanked_secondary_det_hw(owner, sl.hubp);
			if (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES && sl.partnerPipe != sl.hubp) {
				rollback_blanked_secondary_det_hw(owner, sl.partnerPipe);
			}

			rdna4modeset::ModeGeometry hdmiSyncGeom {};
			hdmiSyncGeom.enableResize = false;
			hdmiSyncGeom.allowOdmCombine = targetWantOdm;
			hdmiSyncGeom.partnerPipe = targetWantOdm ? targetPipe->partnerPipe : rdna4modeset::kNoPartnerPipe;
			hdmiSyncGeom.globalSync = &solvedTarget->globalSync;
			hdmiPlan.geom = &hdmiSyncGeom;
			hdmiPlan.detachedPlane = true;

			rdna4hdmi::HdmiRoute hRoute {};
			hRoute.otg = sl.otg;
			hRoute.dig = sl.route.dig;
			hRoute.link = sl.route.link;
			hRoute.hpd = sl.route.hpd;
			hRoute.ddcLine = sl.route.ddcLine;
			hRoute.pllIdx = sl.route.pll;

			rdna4hdmi::AviInfoParams avi {};
			avi.encoding = hdmiPlan.pixelEncoding;
			avi.colorimetry = effectiveHdr ? rdna4hdmi::HdmiColorimetry::Bt2020Rgb
			                               : rdna4hdmi::HdmiColorimetry::Bt709;
			avi.quantRange = (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420)
			                     ? rdna4hdmi::HdmiQuantRange::Limited
			                     : rdna4hdmi::HdmiQuantRange::Full;
			avi.vic = rdna4edidmodes::matchCtaVic(target);

			bool effectiveHdrMut = effectiveHdr;
			bool targetFrlMut = targetFrl;
			rdna4hdmi::HdmiSwitchResult sw = switchHdmiRefreshRate(
			    owner, hRoute, target, hdmiPlan, sl.hdmiPrior, avi,
			    effectiveHdrMut ? &hdrMeta : nullptr, /*coldStart=*/false);
			if (sw.status != rdna4hdmi::HdmiSwitchStatus::Ok &&
			    hdmiPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl &&
			    !hdmiPlan.useDsc) {
				// Graceful fallback when uncompressed HDMI 2.1 FRL fails:
				//   Pass 0: compressed FRL + DSC 1.2a at a lower FRL rate (if sink supports DSC and
				//           the failure was not a pre-PHY SCDC I2C bus failure).
				//   Pass 1: 8-bpc HDMI 2.0 TMDS for SDR requests (!wantHdr10).
				const bool allowFrlNow = hdmiFrlAllowedFor(sl.route.dig);
				const bool tryDscPass = (sw.frlTrainStatus != rdna4hdmi::FrlTrainStatus::ScdcIoError);
				for (uint32_t fbPass = 0u; fbPass < 2u && sw.status != rdna4hdmi::HdmiSwitchStatus::Ok; ++fbPass) {
					if (fbPass == 0u && !tryDscPass) continue;
					const bool wantDsc = (fbPass == 0u);
					rdna4hdmi::HdmiModePlan fbPlan = rdna4hdmi::plan_hdmi_frl_fallback_mode(
					    target, sl.mode.caps, sl.scdc, hdmiPlan, wantHdr10, allowFrlNow, wantDsc,
					    allowSecDualDsc, singlePipeMaxClkKhz, hdmiAllmEnabled(), hdmiY420LatchedOn());
					if (fbPlan.status != rdna4hdmi::HdmiPlanStatus::Ok ||
					    !rdna4fbprimary::depth_supported_on_link(depth, fbPlan.bpc)) {
						continue;
					}
					if (wantDsc && !fbPlan.useDsc) continue;
					const bool fbFrl = (fbPlan.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
					const bool fbY420 = !fbFrl &&
					                    (fbPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
					const bool fbHdr = wantHdr10 && fbPlan.bpc >= 10u;
					const bool fbNeedDualDsc = fbPlan.useDsc &&
					                           (fbPlan.dscDualEngine || fbPlan.dscSlicesH > 4u);
					if (fbNeedDualDsc && !allowSecDualDsc) continue;
					ScopedJointPlan fbJointPlan;
					if (!fbJointPlan.ptr ||
					    !solve_runtime_switch_joint_dml(owner, displayIndex, sl, target,
					                                    fbPlan.bpc, 0u, 0u, fbFrl, depth, fbJointPlan.ptr,
					                                    fbPlan.useDsc ? fbPlan.dscSlicesH : 0u,
					                                    fbPlan.useDsc ? fbPlan.dscBppX16 : 0u,
					                                    fbNeedDualDsc, rdna4multi::kPipeNone, fbY420)) {
						continue;
					}
					const rdna4mhdml::SolvedHead *fbSolved =
					    rdna4mhdml::find_solved_head(*fbJointPlan.ptr, targetDisplayId);
					const rdna4multi::PipeTuple *fbPipe =
					    rdna4mhdml::find_pipe_tuple(*fbJointPlan.ptr, targetDisplayId);
					const bool fbWantOdm = fbPipe && fbPipe->odmCombine &&
					                       fbPipe->partnerPipe < DCN41_NUM_PIPES &&
					                       fbPipe->partnerPipe != sl.hubp;
					if (!fbSolved || fbSolved->detSegments[0] == 0u ||
					    (fbNeedDualDsc && !fbWantOdm)) {
						continue;
					}
					const uint32_t fbNeedDet = rdna4mhdml::secondary_det_total(*fbJointPlan.ptr, 1u);
					if (fbNeedDet > 0u && !garnet_primary_fb_prepare_for_secondary(owner, fbNeedDet)) {
						continue;
					}
					rdna4modeset::ModeGeometry fbSyncGeom {};
					fbSyncGeom.enableResize = false;
					fbSyncGeom.allowOdmCombine = fbWantOdm;
					fbSyncGeom.partnerPipe = fbWantOdm ? fbPipe->partnerPipe : rdna4modeset::kNoPartnerPipe;
					fbSyncGeom.globalSync = &fbSolved->globalSync;
					fbPlan.geom = &fbSyncGeom;
					fbPlan.detachedPlane = true;
					rdna4hdmi::AviInfoParams fbAvi = avi;
					fbAvi.encoding = fbPlan.pixelEncoding;
					fbAvi.colorimetry = fbHdr ? rdna4hdmi::HdmiColorimetry::Bt2020Rgb
					                          : rdna4hdmi::HdmiColorimetry::Bt709;
					fbAvi.quantRange = (fbPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420)
					                       ? rdna4hdmi::HdmiQuantRange::Limited
					                       : rdna4hdmi::HdmiQuantRange::Full;
					if (rdna4hdmi::should_skip_redundant_tmds_fallback(
					        sw.rolledBack, sameTiming, sl.mode.hdrEnabled, sl.hdmiPrior, fbPlan)) {
						RDNA4LOG("multi-display: HDMI index=%u FRL %s failed (status=%u frlTrain=%u); "
						         "reusing rolled-back %ubpc TMDS link",
						         displayIndex, rdna4hdmi::frl_rate_name(hdmiPlan.frlRate),
						         static_cast<unsigned>(sw.status), static_cast<unsigned>(sw.frlTrainStatus),
						         static_cast<unsigned>(fbPlan.bpc));
						sw.status = rdna4hdmi::HdmiSwitchStatus::Ok;
						sw.activeTransport = fbPlan.transport;
						sw.trainedFrlRate = rdna4hdmi::FrlRate::None;
						hdmiPlan = fbPlan;
						hdmiPlan.geom = nullptr;
						effectiveHdrMut = fbHdr;
						targetFrlMut = fbFrl;
						*targetPlan.ptr = *fbJointPlan.ptr;
						solvedTarget = rdna4mhdml::find_solved_head(*targetPlan.ptr, targetDisplayId);
						break;
					}
					RDNA4LOG("multi-display: HDMI index=%u FRL %s failed (status=%u frlTrain=%u); trying fallback %ubpc %s%s",
					         displayIndex, rdna4hdmi::frl_rate_name(hdmiPlan.frlRate),
					         static_cast<unsigned>(sw.status), static_cast<unsigned>(sw.frlTrainStatus),
					         static_cast<unsigned>(fbPlan.bpc),
					         fbFrl ? rdna4hdmi::frl_rate_name(fbPlan.frlRate)
					               : (fbY420 ? "TMDS-Y420" : "TMDS"),
					         fbPlan.useDsc ? "+DSC" : "");
					// Allow the sink MCU to finish settling after rolled-back FRL and wait (bounded)
					// until SCDC 0x01 responds cleanly before issuing the fallback modeset.
					IOSleep(rdna4hdmi::kFrlFallbackSettleMs);
					bool scdcReady = !sl.mode.caps.scdcPresent;
					if (sl.mode.caps.scdcPresent) {
						uint8_t sinkVer = 0u;
						for (uint32_t waited = rdna4hdmi::kFrlFallbackSettleMs;
						     waited < rdna4hdmi::kFrlFallbackReadyBudgetMs;
						     waited += rdna4hdmi::kFrlFallbackReadyStepMs) {
							if (rdna4dcn::scdcProbeLine(owner, hRoute.ddcLine, &sinkVer) &&
							    sinkVer >= 1u) {
								scdcReady = true;
								break;
							}
							IOSleep(rdna4hdmi::kFrlFallbackReadyStepMs);
						}
					}
					if (fbFrl && !scdcReady) {
						RDNA4LOG("multi-display: HDMI index=%u skipping FRL fallback (SCDC still unresponsive after %ums)",
						         displayIndex, rdna4hdmi::kFrlFallbackReadyBudgetMs);
						continue;
					}
					const rdna4hdmi::HdmiSwitchResult fbSw = switchHdmiRefreshRate(
					    owner, hRoute, target, fbPlan, sl.hdmiPrior, fbAvi,
					    fbHdr ? &hdrMeta : nullptr, /*coldStart=*/false);
					if (fbSw.status == rdna4hdmi::HdmiSwitchStatus::Ok) {
						sw = fbSw;
						hdmiPlan = fbPlan;
						hdmiPlan.geom = nullptr;
						effectiveHdrMut = fbHdr;
						targetFrlMut = fbFrl;
						*targetPlan.ptr = *fbJointPlan.ptr;
						solvedTarget = rdna4mhdml::find_solved_head(*targetPlan.ptr, targetDisplayId);
					}
				}
			}
			if (sw.status != rdna4hdmi::HdmiSwitchStatus::Ok || !solvedTarget) {
				RDNA4LOG("multi-display: HDMI index=%u switchHdmiRefreshRate failed (status=%u)",
				         displayIndex, static_cast<unsigned>(sw.status));
				restore_previous_secondary_plane(owner, displayIndex, primaryOtg, sl, rollbackPlan.ptr, &planeInfo);
				return false;
			}

			if (!targetFrlMut) {
				ensure_secondary_dig_routing_hw(owner, sl);
			}
			const rdna4multi::PipeTuple *finalTuple =
			    rdna4mhdml::find_pipe_tuple(*targetPlan.ptr, targetDisplayId);
			const uint32_t activePartnerPipe =
			    (sw.odmCombined && sw.partnerPipe < DCN41_NUM_PIPES && sw.partnerPipe != sl.hubp)
			        ? sw.partnerPipe
			        : ((finalTuple && finalTuple->odmCombine && finalTuple->partnerPipe < DCN41_NUM_PIPES &&
			            finalTuple->partnerPipe != sl.hubp)
			               ? finalTuple->partnerPipe
			               : rdna4secplane::kNoPrimaryPipe);
			const uint32_t crbUnclockedMask =
			    (1u << sl.hubp) |
			    ((activePartnerPipe < DCN41_NUM_PIPES) ? (1u << activePartnerPipe) : 0u);
			const rdna4det::Status crbSt = applyMultiHeadCrbPlan(owner, targetPlan.ptr->topoPlan, crbUnclockedMask);
			const uint32_t targetDet = solvedTarget->detSegments[0];
			const uint32_t targetDetPartner =
			    (activePartnerPipe < DCN41_NUM_PIPES)
			        ? ((solvedTarget->detSegments[1] > 0u) ? solvedTarget->detSegments[1] : targetDet)
			        : 0u;
			const bool finalY420 = !targetFrlMut &&
			                       (hdmiPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420);
			const SecondaryPlaneDmlInput targetDml = make_sec_plane_dml_input(
			    solvedTarget, targetPlan.ptr->dchubRefClkKhz, depth,
			    /*isDp=*/false, targetFrlMut, hdmiPlan.bpc, 0u, 0u,
			    hdmiPlan.useDsc ? hdmiPlan.dscSlicesH : 0u,
			    hdmiPlan.useDsc ? hdmiPlan.dscBppX16 : 0u,
			    activePartnerPipe, targetDetPartner, finalY420);
			const bool planeOk = (crbSt == rdna4det::kOk) &&
			    (bringupSecondaryPlane(owner, displayIndex, sl.hubp, sl.otg, primaryOtg,
			                           target, targetDet, &planeInfo, &targetDml) == rdna4secplane::Status::Ok);
			if (!planeOk) {
				RDNA4LOG("multi-display: HDMI index=%u plane/CRB bringup failed (crb=%u); restoring prior mode",
				         displayIndex, static_cast<unsigned>(crbSt));
				rollback_blanked_secondary_det_hw(owner, sl.hubp);
				if (activePartnerPipe < DCN41_NUM_PIPES) {
					rollback_blanked_secondary_det_hw(owner, activePartnerPipe);
				}
				const rdna4mhdml::SolvedHead *rbSolved =
				    (rollbackPlan.ptr && rollbackPlan.ptr->ok)
				        ? rdna4mhdml::find_solved_head(*rollbackPlan.ptr, targetDisplayId)
				        : nullptr;
				rdna4hdmi::HdmiModePlan rbPlan = planHdmiRuntimeMode(
				    sl.route.dig, sl.mode.timing, sl.mode.caps, sl.scdc, sl.mode.bpc ? sl.mode.bpc : 8u,
				    sl.mode.hdrEnabled, /*dscBppX16=*/0u, /*allowSdrBpcFallback=*/!sl.mode.hdrEnabled,
				    sl.odmCombined, singlePipeMaxClkKhz);
				bool rbLinkOk = false;
				rdna4hdmi::HdmiTransport linkNow = sw.activeTransport;
				if (rbPlan.status == rdna4hdmi::HdmiPlanStatus::Ok) {
					rdna4modeset::ModeGeometry rbGeom {};
					rbGeom.enableResize = false;
					rbGeom.allowOdmCombine = sl.odmCombined;
					rbGeom.partnerPipe = sl.odmCombined ? sl.partnerPipe : rdna4modeset::kNoPartnerPipe;
					rbGeom.globalSync = rbSolved ? &rbSolved->globalSync : nullptr;
					rbPlan.geom = &rbGeom;
					rbPlan.detachedPlane = true;
					rdna4hdmi::HdmiPriorLink curLink {};
					curLink.transport = hdmiPlan.transport;
					curLink.pixelClockKhz = hdmiPlan.pixelClockKhz;
					curLink.bpc = hdmiPlan.bpc;
					curLink.pixelEncoding = hdmiPlan.pixelEncoding;
					curLink.scdcTmdsConfig = hdmiPlan.scdcTmdsConfig;
					curLink.frlRate = sw.trainedFrlRate;
					curLink.scdcPresent = sl.mode.caps.scdcPresent && sl.scdc.readable;
					curLink.odmCombined = (activePartnerPipe < DCN41_NUM_PIPES);
					rdna4hdmi::AviInfoParams rbAvi = avi;
					rbAvi.encoding = rbPlan.pixelEncoding;
					rbAvi.colorimetry = sl.mode.hdrEnabled ? rdna4hdmi::HdmiColorimetry::Bt2020Rgb
					                                       : rdna4hdmi::HdmiColorimetry::Bt709;
					rbAvi.quantRange = (rbPlan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420)
					                       ? rdna4hdmi::HdmiQuantRange::Limited
					                       : rdna4hdmi::HdmiQuantRange::Full;
					rbAvi.vic = rdna4edidmodes::matchCtaVic(sl.mode.timing);
					const rdna4hdmi::HdmiSwitchResult rbSw = switchHdmiRefreshRate(
					    owner, hRoute, sl.mode.timing, rbPlan, curLink, rbAvi,
					    sl.mode.hdrEnabled ? &hdrMeta : nullptr, /*coldStart=*/false);
					rbLinkOk = (rbSw.status == rdna4hdmi::HdmiSwitchStatus::Ok);
					linkNow = rbSw.activeTransport;
					if (!rbLinkOk) {
						RDNA4LOG("multi-display: HDMI index=%u rollback switchHdmiRefreshRate FAILED (status=%u substage=%s); skipping plane restore to avoid ODM mismatch underflow",
						         displayIndex, static_cast<unsigned>(rbSw.status),
						         rdna4hdmi::hdmi_fail_substage_name(rbSw.failSubstage));
					}
				}
				if (rbLinkOk) {
					restore_previous_secondary_plane(owner, displayIndex, primaryOtg, sl, rollbackPlan.ptr, &planeInfo);
				} else if (linkNow == rdna4hdmi::HdmiTransport::HdmiFrl) {
					// The link still runs FRL. Record that, or the next teardown would
					// treat the head as TMDS and power the PHY off under its clocks.
					IOLockLock(gAutoLock);
					ActiveSecondarySlot &live = gActiveSlots[displayIndex - 1u];
					if (live.active) {
						live.hdmiPrior.transport = rdna4hdmi::HdmiTransport::HdmiFrl;
						live.hdmiPrior.frlRate = sw.trainedFrlRate;
						sync_owned_resource_masks_locked();
					}
					IOLockUnlock(gAutoLock);
				}
				return false;
			}
			{
				SecDpLeaseHolder gammaLease;
				if (gammaLease.ensure()) {
					sync_secondary_hdr10_gamma_locked(
					    displayIndex, sl.otg, activePartnerPipe,
					    sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
					    effectiveHdrMut, hdrMeta.maxLuminance, secCtaMaxLum);
					gammaLease.release();
				}
			}
			nextLinkBpc = hdmiPlan.bpc;
			nextHdrActive = effectiveHdrMut;
			nextUseYCbCr420 = finalY420;
			nextTmdsCharRateKhz = hdmiPlan.tmdsCharRateKhz;
			nextNeedsScrambling = hdmiPlan.scrambling;
			nextDscEnabled = hdmiPlan.useDsc;
			nextDscSlices = hdmiPlan.useDsc ? hdmiPlan.dscSlicesH : 0u;
			nextDscBppX16 = hdmiPlan.useDsc ? hdmiPlan.dscBppX16 : 0u;
			nextOdmCombined = (activePartnerPipe < DCN41_NUM_PIPES);
			nextPartnerPipe = nextOdmCombined ? activePartnerPipe : rdna4multi::kPipeNone;
			nextPlannedDetSegs = targetDet;
			nextPlannedDetSegsPartner = nextOdmCombined ? targetDetPartner : 0u;
			nextHdmiPrior.transport = hdmiPlan.transport;
			nextHdmiPrior.pixelClockKhz = hdmiPlan.pixelClockKhz;
			nextHdmiPrior.bpc = hdmiPlan.bpc;
			nextHdmiPrior.pixelEncoding = hdmiPlan.pixelEncoding;
			nextHdmiPrior.scdcTmdsConfig = hdmiPlan.scdcTmdsConfig;
			nextHdmiPrior.frlRate = sw.trainedFrlRate;
			nextHdmiPrior.scdcPresent = sl.mode.caps.scdcPresent && sl.scdc.readable;
			nextHdmiPrior.odmCombined = nextOdmCombined;
		}
	} else {
		const bool dpSwitchOk = [&]() __attribute__((noinline)) -> bool {
		uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
		const uint32_t dprefClkHz = resolve_live_dpref_clk_hz(owner, primaryOtg, &maxDispKhz, &maxDppKhz);
		const rdna4secdp::HpoEncoderExclusion hpoExcl = collect_live_hpo_exclusion(displayIndex);
		const bool allowUhbrNow =
		    uhbr_boot_arg_allowed() &&
		    rdna4secdp::resolve_secondary_hpo_encoders(sl.otg, sl.route.link, hpoExcl);
		const bool allowDpDsc = dp_dsc_boot_arg_allowed();
		const bool allowSecDualDsc =
		    secondaryCanUseDualDsc(displayIndex) && odmCombineAllowed(/*modeRequired=*/true);

		rdna4secdp::SecDpPlanLadder &dpLadder = modeScratchGuard.ptr->dpLadder;
		dpLadder = rdna4secdp::build_sec_dp_plan_ladder(
		    target, sl.dpcd, sl.route.maxLinkRateMbps, maxDispKhz, maxDppKhz,
		    desiredBpc, /*allowSdrBpcFallback=*/!wantHdr10,
		    allowUhbrNow, allowDpDsc, allowSecDualDsc);
		if (dpLadder.count == 0u) {
			RDNA4LOG("multi-display: DP index=%u mode switch rejected %ux%u@%lluHz bpc=%u hdr=%u uhbr=%u dsc=%u dual=%u",
			         displayIndex, target.width, target.height,
			         static_cast<unsigned long long>(target.pixelClockHz),
			         static_cast<unsigned>(desiredBpc), wantHdr10 ? 1u : 0u,
			         allowUhbrNow ? 1u : 0u, allowDpDsc ? 1u : 0u, allowSecDualDsc ? 1u : 0u);
			return false;
		}

		const rdna4secdp::SecDpPlan &topPlan = dpLadder.rungs[0];
		const bool topCompat = topPlan.ok &&
		                       rdna4fbprimary::depth_supported_on_link(depth, topPlan.bpc) &&
		                       (!wantHdr10 || topPlan.bpc >= 10u);
		const bool curIsUhbr = rdna4aux::isUhbrRateCode(nextTrainedRate);
		const bool sameWire =
		    sameTiming && !sl.dpmsLinkOff && topCompat &&
		    (topPlan.bpc == nextLinkBpc) &&
		    (topPlan.useDsc == sl.mode.dscEnabled) &&
		    (topPlan.useOdmCombine == sl.odmCombined) &&
		    (topPlan.useUhbr == curIsUhbr) &&
		    (!topPlan.useDsc || (topPlan.dscBppX16 == sl.mode.dscBppX16 &&
		                         topPlan.dscSlicesH == sl.mode.dscSlices));

		if (sameWire) {
			const uint8_t dpBpc = topPlan.bpc;
			const bool effectiveHdr = wantHdr10 && dpBpc >= 10u;
			const rdna4aux::ActiveOutput dpOut =
			    rdna4secdp::make_secondary_dp_output(sl.route, curIsUhbr, sl.otg & 3u, sl.route.link & 3u);
			SecDpLeaseHolder lease;
			if (!lease.ensure()) return false;
			SecDpHwCookie ck { owner, dpOut, &lease, 0u, 0u };
			const rdna4modeset::Hw hw = make_sec_dp_hw(&ck);
			const bool fmtOk = rdna4modeset::programPlaneFormat(
			    hw, sl.otg, depth, rdna4modeset::normalizeLinkBpc(dpBpc), false);
			if (!fmtOk) {
				lease.release();
				return false;
			}
			bool hdrOk = true;
			if (effectiveHdr != nextHdrActive) {
				if (effectiveHdr) {
					bool usedVsc = false;
					hdrOk = rdna4modeset::enterHdr10Signaling(hw, dpOut, sl.dpcd, dpBpc, hdrMeta, &usedVsc);
				} else {
					// Hold EOTF=0 SDR HDR-SMD for >=2 live frames; sec_dp_delay_us yields the display lease.
					hdrOk = rdna4modeset::exitHdr10Signaling(
					    hw, dpOut, rdna4modeset::hdr_exit_sdr_hold_us(target.refreshMilliHz()));
				}
			}
			if (wantHdr10 && !hdrOk) {
				lease.release();
				return false;
			}
			if (lease.ensure()) {
				sync_secondary_hdr10_gamma_locked(
				    displayIndex, sl.otg, sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
				    rdna4multi::kPipeNone, effectiveHdr && hdrOk,
				    hdrMeta.maxLuminance, secCtaMaxLum);
			}
			lease.release();
			nextLinkBpc = dpBpc;
			nextHdrActive = effectiveHdr && hdrOk;
		} else {
			// Pre-flight joint DML 2.1 across candidate DP rungs BEFORE touching hardware registers.
			ScopedJointPlan targetPlan;
			if (!targetPlan.ptr) return false;
			size_t chosenIdx = dpLadder.count;
			const rdna4mhdml::SolvedHead *solvedTarget = nullptr;
			const rdna4multi::PipeTuple *targetPipe = nullptr;
			for (size_t ri = 0u; ri < dpLadder.count; ++ri) {
				const rdna4secdp::SecDpPlan &cand = dpLadder.rungs[ri];
				if (!cand.ok || !rdna4fbprimary::depth_supported_on_link(depth, cand.bpc) ||
				    (wantHdr10 && cand.bpc < 10u)) {
					continue;
				}
				const uint32_t prefPartner = (cand.useOdmCombine && sl.odmCombined)
				                                 ? sl.partnerPipe
				                                 : rdna4multi::kPipeNone;
				if (!solve_runtime_switch_joint_dml(
				        owner, displayIndex, sl, target, cand.bpc, cand.lanes, cand.linkRate,
				        false, depth, targetPlan.ptr,
				        cand.useDsc ? cand.dscSlicesH : 0u,
				        cand.useDsc ? cand.dscBppX16 : 0u,
				        cand.useOdmCombine, prefPartner)) {
					continue;
				}
				const rdna4mhdml::SolvedHead *sh =
				    rdna4mhdml::find_solved_head(*targetPlan.ptr, targetDisplayId);
				const rdna4multi::PipeTuple *pt =
				    rdna4mhdml::find_pipe_tuple(*targetPlan.ptr, targetDisplayId);
				if (!sh || !pt || sh->detSegments[0] == 0u) continue;
				if (cand.useOdmCombine &&
				    (!pt->odmCombine || pt->partnerPipe >= DCN41_NUM_PIPES || pt->partnerPipe == sl.hubp)) {
					continue;
				}
				chosenIdx = ri;
				solvedTarget = sh;
				targetPipe = pt;
				break;
			}
			if (chosenIdx >= dpLadder.count || !solvedTarget || !targetPipe) {
				RDNA4LOG("multi-display: DP index=%u mode switch %ux%u@%lluHz rejected by joint DML2.1 "
				         "(stage=%s idx=%u detail=%u topo=%s)",
				         displayIndex, target.width, target.height,
				         static_cast<unsigned long long>(target.pixelClockHz),
				         rdna4mhdml::fail_stage_name(targetPlan.ptr->failStage),
				         targetPlan.ptr->failHeadIndex, targetPlan.ptr->failDetail,
				         rdna4multi::alloc_status_name(targetPlan.ptr->topoStatus));
				return false;
			}

			rdna4secdp::SecDpPlan chosenPlan = dpLadder.rungs[chosenIdx];
			ScopedJointPlan rollbackPlan;
			if (rollbackPlan.ptr) {
				(void)solve_runtime_switch_joint_dml(
				    owner, displayIndex, sl, sl.mode.timing,
				    sl.mode.bpc ? sl.mode.bpc : 8u,
				    sl.mode.dpLanes ? sl.mode.dpLanes : 4u,
				    nextTrainedRate, false, sl.planeDepth, rollbackPlan.ptr,
				    sl.mode.dscEnabled ? sl.mode.dscSlices : 0u,
				    sl.mode.dscEnabled ? sl.mode.dscBppX16 : 0u,
				    sl.odmCombined, sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone);
			}
			const rdna4mhdml::SolvedHead *rbSolved =
			    (rollbackPlan.ptr && rollbackPlan.ptr->ok)
			        ? rdna4mhdml::find_solved_head(*rollbackPlan.ptr, targetDisplayId)
			        : nullptr;

			// Pre-flight DISPCLK/DPPCLK BEFORE shrinking primary DET0 or tearing down the live
			// secondary DP plane so a clock failure leaves the active display untouched.
			{
				const rdna4aux::ActiveOutput preOut = rdna4secdp::make_secondary_dp_output(
				    sl.route, chosenPlan.useUhbr, sl.otg & 3u, sl.route.link & 3u);
				SecDpHwCookie preCk { owner, preOut, nullptr, maxDispKhz, maxDppKhz };
				if (!sec_dp_raise_clocks(&preCk, chosenPlan.needDispClkKhz, chosenPlan.needDppClkKhz)) {
					RDNA4LOG("multi-display: DP index=%u mode switch %ux%u clock preflight failed; keeping active mode intact",
					         displayIndex, target.width, target.height);
					return false;
				}
			}

			const uint32_t needSecDet = rdna4mhdml::secondary_det_total(*targetPlan.ptr, 1u);
			if (needSecDet > 0u && !garnet_primary_fb_prepare_for_secondary(owner, needSecDet)) {
				return false;
			}

			if (!teardownSecondaryPlane(owner, displayIndex)) return false;
			planeReplaced = true;
			rollback_blanked_secondary_det_hw(owner, sl.hubp);
			if (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES && sl.partnerPipe != sl.hubp) {
				rollback_blanked_secondary_det_hw(owner, sl.partnerPipe);
			}

			ScopedAuxExclusive auxTxn(sl.route.auxLine);
			if (auxTxn.held()) ddc_aux_set_modeset_active(sl.route.auxLine, true);
			(void)disable_secondary_link_hw(
			    owner, sl.route, sl.otg, sl.route.dig, primaryOtg, nextTrainedRate,
			    sl.mode.dpLanes ? sl.mode.dpLanes : 4u, /*hdmiFrl=*/false,
			    sl.mode.dscEnabled, sl.hubp,
			    sl.odmCombined ? sl.partnerPipe : 0xFFFFFFFFu,
			    sl.hpoSe, sl.hpoLe);
			rollback_secondary_det_hw(owner, sl.hubp);
			if (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES && sl.partnerPipe != sl.hubp) {
				rollback_secondary_det_hw(owner, sl.partnerPipe);
			}

			auto restorePriorDpLink = [&](SecDpLeaseHolder &lease) {
				rdna4secdp::SecDpBringupOptions rbOpts {};
				rbOpts.primaryPipe = sl.hubp;
				rbOpts.partnerPipe = sl.odmCombined ? sl.partnerPipe : 0xFFFFFFFFu;
				rbOpts.odmCombine = sl.odmCombined;
				rbOpts.hpoExclusion = hpoExcl;
				SecDpHwCookie rbCk {
					owner,
					rdna4secdp::make_secondary_dp_output(
					    sl.route, curIsUhbr, sl.otg & 3u, sl.route.link & 3u),
					&lease, maxDispKhz, maxDppKhz,
				};
				const rdna4modeset::Hw rbHw = make_sec_dp_hw(&rbCk);
				uint8_t restoreRate = nextTrainedRate;
				rdna4hdmiauto::SecondaryDpBringupDiag restoreDiag {};
				(void)rdna4secdp::bringup_secondary_dp_link_ex(
				    rbHw, sl.route, sl.dpcd, sl.mode, dprefClkHz, &restoreRate, &restoreDiag,
				    rbSolved ? &rbSolved->globalSync : nullptr, &rbOpts);
				lease.release();
			};

			rdna4hdmiauto::HdmiNegotiatedMode dpTarget = sl.mode;
			uint8_t newRate = chosenPlan.linkRate;
			bool dpOk = false;
			rdna4hdmiauto::SecondaryDpBringupDiag diag {};
			for (size_t ri = chosenIdx; ri < dpLadder.count; ++ri) {
				const rdna4secdp::SecDpPlan &tryPlan = dpLadder.rungs[ri];
				if (!tryPlan.ok || !rdna4fbprimary::depth_supported_on_link(depth, tryPlan.bpc) ||
				    (wantHdr10 && tryPlan.bpc < 10u)) {
					continue;
				}
				if (ri != chosenIdx) {
					ScopedJointPlan fbJointPlan;
					const uint32_t prefPartner = (tryPlan.useOdmCombine && sl.odmCombined)
					                                 ? sl.partnerPipe
					                                 : rdna4multi::kPipeNone;
					if (!fbJointPlan.ptr ||
					    !solve_runtime_switch_joint_dml(
					        owner, displayIndex, sl, target, tryPlan.bpc, tryPlan.lanes,
					        tryPlan.linkRate, false, depth, fbJointPlan.ptr,
					        tryPlan.useDsc ? tryPlan.dscSlicesH : 0u,
					        tryPlan.useDsc ? tryPlan.dscBppX16 : 0u,
					        tryPlan.useOdmCombine, prefPartner)) {
						continue;
					}
					const rdna4mhdml::SolvedHead *fbSolved =
					    rdna4mhdml::find_solved_head(*fbJointPlan.ptr, targetDisplayId);
					const rdna4multi::PipeTuple *fbPipe =
					    rdna4mhdml::find_pipe_tuple(*fbJointPlan.ptr, targetDisplayId);
					if (!fbSolved || !fbPipe || fbSolved->detSegments[0] == 0u) continue;
					if (tryPlan.useOdmCombine &&
					    (!fbPipe->odmCombine || fbPipe->partnerPipe >= DCN41_NUM_PIPES ||
					     fbPipe->partnerPipe == sl.hubp)) {
						continue;
					}
					const uint32_t fbDet = rdna4mhdml::secondary_det_total(*fbJointPlan.ptr, 1u);
					if (fbDet > 0u && !garnet_primary_fb_prepare_for_secondary(owner, fbDet)) {
						continue;
					}
					*targetPlan.ptr = *fbJointPlan.ptr;
					solvedTarget = rdna4mhdml::find_solved_head(*targetPlan.ptr, targetDisplayId);
					targetPipe = rdna4mhdml::find_pipe_tuple(*targetPlan.ptr, targetDisplayId);
					chosenPlan = tryPlan;
				}
				rdna4secdp::apply_plan_to_negotiated_mode(target, chosenPlan, wantHdr10, &dpTarget);
				rdna4secdp::SecDpBringupOptions dpOpts {};
				dpOpts.primaryPipe = sl.hubp;
				dpOpts.partnerPipe =
				    (chosenPlan.useOdmCombine && targetPipe) ? targetPipe->partnerPipe : 0xFFFFFFFFu;
				dpOpts.odmCombine = chosenPlan.useOdmCombine;
				dpOpts.allowUhbrFallbackToDio = !chosenPlan.useDsc;
				dpOpts.hpoExclusion = hpoExcl;

				SecDpLeaseHolder tryLease;
				SecDpHwCookie tryCk {
					owner,
					rdna4secdp::make_secondary_dp_output(
					    sl.route, chosenPlan.useUhbr, sl.otg & 3u, sl.route.link & 3u),
					&tryLease, maxDispKhz, maxDppKhz,
				};
				const rdna4modeset::Hw tryHw = make_sec_dp_hw(&tryCk);
				newRate = dpTarget.dpLinkRate;
				dpOk = rdna4secdp::bringup_secondary_dp_link_ex(
				    tryHw, sl.route, sl.dpcd, dpTarget, dprefClkHz, &newRate, &diag,
				    solvedTarget ? &solvedTarget->globalSync : nullptr, &dpOpts);
				tryLease.release();
				if (dpOk) break;
			}

			if (!dpOk || !solvedTarget || !targetPipe) {
				RDNA4LOG("multi-display: DP index=%u mode switch failed stage=%s; restoring previous link",
				         displayIndex, rdna4hdmiauto::sec_dp_fail_stage_name(diag.stage));
				SecDpLeaseHolder rbLease;
				restorePriorDpLink(rbLease);
				if (auxTxn.held()) ddc_aux_set_modeset_active(sl.route.auxLine, false);
				restore_previous_secondary_plane(owner, displayIndex, primaryOtg, sl, rollbackPlan.ptr, &planeInfo);
				return false;
			}

			const bool newIsUhbr = rdna4aux::isUhbrRateCode(newRate);
			const uint8_t dpBpc = dpTarget.bpc ? dpTarget.bpc : 8u;
			const bool effectiveHdr = wantHdr10 && dpBpc >= 10u;
			const uint32_t activePartnerPipe =
			    (chosenPlan.useOdmCombine && targetPipe->odmCombine &&
			     targetPipe->partnerPipe < DCN41_NUM_PIPES && targetPipe->partnerPipe != sl.hubp)
			        ? targetPipe->partnerPipe
			        : rdna4secplane::kNoPrimaryPipe;
			if (!newIsUhbr) {
				const uint8_t prevTrained = sl.trainedRate;
				const uint8_t prevDpRate = sl.mode.dpLinkRate;
				sl.trainedRate = newRate;
				sl.mode.dpLinkRate = newRate;
				ensure_secondary_dig_routing_hw(owner, sl);
				sl.trainedRate = prevTrained;
				sl.mode.dpLinkRate = prevDpRate;
			}
			const uint32_t crbUnclockedMask =
			    (1u << sl.hubp) |
			    ((activePartnerPipe < DCN41_NUM_PIPES) ? (1u << activePartnerPipe) : 0u);
			const rdna4det::Status crbSt = applyMultiHeadCrbPlan(owner, targetPlan.ptr->topoPlan, crbUnclockedMask);
			const uint32_t targetDet = solvedTarget->detSegments[0];
			const uint32_t targetDetPartner =
			    (activePartnerPipe < DCN41_NUM_PIPES)
			        ? ((solvedTarget->detSegments[1] > 0u) ? solvedTarget->detSegments[1] : targetDet)
			        : 0u;
			const SecondaryPlaneDmlInput targetDml = make_sec_plane_dml_input(
			    solvedTarget, targetPlan.ptr->dchubRefClkKhz, depth,
			    /*isDp=*/true, /*isHdmiFrl=*/false, dpBpc, dpTarget.dpLanes, newRate,
			    dpTarget.dscEnabled ? dpTarget.dscSlices : 0u,
			    dpTarget.dscEnabled ? dpTarget.dscBppX16 : 0u,
			    activePartnerPipe, targetDetPartner);
			const bool planeOk = (crbSt == rdna4det::kOk) &&
			    (bringupSecondaryPlane(owner, displayIndex, sl.hubp, sl.otg, primaryOtg,
			                           target, targetDet, &planeInfo, &targetDml) == rdna4secplane::Status::Ok);
			if (!planeOk) {
				RDNA4LOG("multi-display: DP index=%u plane/CRB bringup failed (crb=%u); restoring prior mode",
				         displayIndex, static_cast<unsigned>(crbSt));
				rollback_blanked_secondary_det_hw(owner, sl.hubp);
				if (activePartnerPipe < DCN41_NUM_PIPES) {
					rollback_blanked_secondary_det_hw(owner, activePartnerPipe);
				}
				(void)disable_secondary_link_hw(
				    owner, sl.route, sl.otg, sl.route.dig, primaryOtg, newRate, dpTarget.dpLanes,
				    /*hdmiFrl=*/false, dpTarget.dscEnabled, sl.hubp, activePartnerPipe,
				    diag.hpoSe, diag.hpoLe);
				rollback_secondary_det_hw(owner, sl.hubp);
				if (activePartnerPipe < DCN41_NUM_PIPES) {
					rollback_secondary_det_hw(owner, activePartnerPipe);
				}
				SecDpLeaseHolder rbLease;
				restorePriorDpLink(rbLease);
				if (auxTxn.held()) ddc_aux_set_modeset_active(sl.route.auxLine, false);
				restore_previous_secondary_plane(owner, displayIndex, primaryOtg, sl, rollbackPlan.ptr, &planeInfo);
				return false;
			}

			const uint32_t finalSe = (diag.hpoSe < 4u) ? diag.hpoSe : (sl.otg & 3u);
			const uint32_t finalLe = (diag.hpoLe < 4u) ? diag.hpoLe : (sl.route.link & 3u);
			const rdna4aux::ActiveOutput finalDpOut =
			    rdna4secdp::make_secondary_dp_output(sl.route, newIsUhbr, finalSe, finalLe);
			SecDpLeaseHolder lease;
			SecDpHwCookie ck { owner, finalDpOut, &lease, maxDispKhz, maxDppKhz };
			const rdna4modeset::Hw dpHw = make_sec_dp_hw(&ck);
			bool hdrOk = true;
			if (lease.ensure()) {
				if (effectiveHdr) {
					bool usedVsc = false;
					hdrOk = rdna4modeset::enterHdr10Signaling(dpHw, finalDpOut, sl.dpcd, dpBpc, hdrMeta, &usedVsc);
				} else if (sl.mode.hdrEnabled) {
					(void)rdna4modeset::exitHdr10Signaling(
					    dpHw, finalDpOut, rdna4modeset::hdr_exit_sdr_hold_us(target.refreshMilliHz()));
				}
				if (lease.ensure()) {
					sync_secondary_hdr10_gamma_locked(
					    displayIndex, sl.otg, activePartnerPipe,
					    sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
					    effectiveHdr && hdrOk, hdrMeta.maxLuminance, secCtaMaxLum);
				}
				lease.release();
			}
			if (auxTxn.held()) ddc_aux_set_modeset_active(sl.route.auxLine, false);
			nextTrainedRate = newRate;
			nextHpoSe = diag.hpoSe;
			nextHpoLe = diag.hpoLe;
			nextLinkBpc = dpBpc;
			nextHdrActive = effectiveHdr && hdrOk;
			nextDscEnabled = dpTarget.dscEnabled;
			nextDscSlices = dpTarget.dscEnabled ? dpTarget.dscSlices : 0u;
			nextDscBppX16 = dpTarget.dscEnabled ? dpTarget.dscBppX16 : 0u;
			nextOdmCombined = (activePartnerPipe < DCN41_NUM_PIPES);
			nextPartnerPipe = nextOdmCombined ? activePartnerPipe : rdna4multi::kPipeNone;
			nextPlannedDetSegs = targetDet;
			nextPlannedDetSegsPartner = nextOdmCombined ? targetDetPartner : 0u;
			sl.mode.dpLanes = dpTarget.dpLanes;
		}
		return true;
		}();
		if (!dpSwitchOk) return false;
	}

	vblInvalidateOtg(sl.otg);
	if (!planeReplaced) {
		(void)querySecondaryPlane(displayIndex, &planeInfo);
	}
	const uint32_t newHTotal = target.width + target.hBlank;
	const uint32_t newVTotal = target.height + target.vBlank;
	const uint64_t totalPx = static_cast<uint64_t>(newHTotal) * static_cast<uint64_t>(newVTotal);
	if (outHTotal) *outHTotal = newHTotal;
	if (outVTotal) *outVTotal = newVTotal;
	if (outLinkBpc) *outLinkBpc = nextLinkBpc;
	if (outHdrActive) *outHdrActive = nextHdrActive;
	if (outSnap && planeInfo.active && totalPx > 0ULL && edid &&
	    edidLen >= 128u && (edidLen % 128u) == 0u) {
		const uint32_t snapEdidLen =
		    (edidLen > GARNET_DISP_EDID_BYTES) ? GARNET_DISP_EDID_BYTES : static_cast<uint32_t>(edidLen);
		GarnetDispSnap snap {};
		snap.index = displayIndex;
		snap.otg = planeInfo.otg;
		snap.ddcLine = sl.route.ddcLine;
		snap.w = planeInfo.width;
		snap.h = planeInfo.height;
		snap.pitchBytes = planeInfo.pitchBytes;
		snap.fmt = GARNET_DISP_FMT_ARGB8888;
		snap.refresh1616 = static_cast<uint32_t>((target.pixelClockHz << 16) / totalPx);
		snap.pixHz = target.pixelClockHz;
		snap.aperPhys = planeInfo.aperPhysA;
		snap.aperLen = planeInfo.frameBytes;
		snap.mcA = planeInfo.mcA;
		snap.mcB = planeInfo.mcB;
		snap.edidLen = snapEdidLen;
		memcpy(snap.edid, edid, snapEdidLen);
		*outSnap = snap;
	}

	IOLockLock(gAutoLock);
	ActiveSecondarySlot &live = gActiveSlots[displayIndex - 1u];
	if (live.active) {
		live.mode.timing = target;
		live.mode.pixelClockKhz = static_cast<uint32_t>((target.pixelClockHz + 500ULL) / 1000ULL);
		live.mode.bpc = nextLinkBpc;
		live.mode.hdrEnabled = nextHdrActive;
		live.mode.useYCbCr420 = nextUseYCbCr420;
		live.mode.tmdsCharRateKhz = nextTmdsCharRateKhz;
		live.mode.needsTmdsScrambling = nextNeedsScrambling;
		live.mode.dscEnabled = nextDscEnabled;
		live.mode.dscSlices = nextDscSlices;
		live.mode.dscBppX16 = nextDscBppX16;
		if (live.route.isDp) {
			live.mode.dpLanes = sl.mode.dpLanes;
			live.mode.dpLinkRate = nextTrainedRate;
		}
		live.odmCombined = nextOdmCombined;
		live.partnerPipe = nextPartnerPipe;
		live.trainedRate = nextTrainedRate;
		live.hpoSe = nextHpoSe;
		live.hpoLe = nextHpoLe;
		live.hdmiPrior = nextHdmiPrior;
		live.plannedDetSegs = nextPlannedDetSegs;
		live.plannedDetSegsPartner = nextPlannedDetSegsPartner;
		live.planeDepth = depth;
		live.ctaMaxLumCode = secCtaMaxLum;
		if (planeReplaced) {
			live.dpmsLinkOff = false;
			live.dpmsSavedDp = {};
			live.scanout = rdna4hdmiauto::SecondaryScanoutSlot {};
			live.scanout.active = true;
		}
		live.agdcState = rdna4hdmiauto::build_secondary_agdc_port_state(
		    live.route, live.mode, edid, edidLen,
		    live.route.isDp ? &live.dpcd : nullptr, nextTrainedRate, DCN41_NUM_PIPES);
		format_active_summary_locked();
		sync_owned_resource_masks_locked();
	}
	IOLockUnlock(gAutoLock);
	if (planeReplaced) {
		schedule_sec_pm_sync_async();
	}

	if (sl.otg < DCN41_NUM_PIPES) {
		const uint32_t secPclkKhz = static_cast<uint32_t>((target.pixelClockHz + 500ULL) / 1000ULL);
		uint32_t secDispKhz = 0u, secDppKhz = 0u;
		rdna4dal::pipe_clock_floors_for_mode(secPclkKhz, nextOdmCombined, &secDispKhz, &secDppKhz);
		amdgpu::smu_dal_record_pipe_display_clocks(sl.otg, secDispKhz, secDppKhz);
		if (sl.odmCombined && sl.partnerPipe < DCN41_NUM_PIPES &&
		    sl.partnerPipe != nextPartnerPipe && sl.partnerPipe != sl.otg) {
			amdgpu::smu_dal_clear_pipe_display_clocks(sl.partnerPipe);
		}
		if (nextOdmCombined && nextPartnerPipe < DCN41_NUM_PIPES && nextPartnerPipe != sl.otg) {
			amdgpu::smu_dal_record_pipe_display_clocks(nextPartnerPipe, secDispKhz, secDppKhz);
		}
		if (!owner->s3SuspendedOrQuarantined() &&
		    !garnet_primary_fb_transitions_blocked() && !displayTransitionBusy()) {
			if (const auto *dev = owner->deviceContext()) {
				(void)amdgpu::smu_dal_lower_display_clocks_to_floors(*dev);
			}
		}
	}

	(void)rdna4disp_refresh_pipes();
	publish_sm_properties(owner);
	RDNA4LOG("multi-display: index=%u switched to %ux%u@%u.%03uHz depth=%d %ubpc %s",
	         displayIndex, target.width, target.height,
	         target.refreshMilliHz() / 1000u, target.refreshMilliHz() % 1000u,
	         static_cast<int>(depth), static_cast<unsigned>(nextLinkBpc),
	         nextHdrActive ? "HDR10" : "SDR");
	dispResetPipeBppDml(displayIndex);
	return true;
}

__attribute__((noinline))
bool autoSecondarySyncHdrMeta(GarnetDriver *owner,
                              uint32_t displayIndex,
                              bool wantHdr10,
                              const rdna4modeset::HdrMeta &hdrMeta,
                              bool *outHdrActive) {
	if (outHdrActive) *outHdrActive = false;
	if (!owner || displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock) {
		return false;
	}
	if (__atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked() ||
	    owner->ensureAwakeForDisplay() != kIOReturnSuccess ||
	    bind(owner) != 0u) {
		return false;
	}

	AutoHwLockGuard hwGuard;
	struct SwitchModeScratch {
		ActiveSecondarySlot sl;
		SecondaryPlaneInfo planeInfo;
	};
	struct ScopedSwitchModeScratch {
		SwitchModeScratch *ptr { nullptr };
		~ScopedSwitchModeScratch() {
			if (ptr) IOFree(ptr, sizeof(SwitchModeScratch));
		}
	} modeScratchGuard { static_cast<SwitchModeScratch *>(IOMalloc(sizeof(SwitchModeScratch))) };
	if (!modeScratchGuard.ptr) return false;
	bzero(modeScratchGuard.ptr, sizeof(SwitchModeScratch));
	ActiveSecondarySlot &sl = modeScratchGuard.ptr->sl;
	sl.otg = 0xFFFFFFFFu;
	sl.hubp = 0xFFFFFFFFu;
	IOLockLock(gAutoLock);
	if (gActiveSlots[displayIndex - 1u].active) {
		sl = gActiveSlots[displayIndex - 1u];
	}
	IOLockUnlock(gAutoLock);
	if (!sl.active || sl.otg >= DCN41_NUM_PIPES) {
		return false;
	}

	const uint8_t curBpc = sl.mode.bpc ? sl.mode.bpc : 8u;
	const bool effectiveHdr = wantHdr10 && curBpc >= 10u;
	bool hdrOk = false;

	SecDpLeaseHolder lease;
	if (!lease.ensure()) return false;
	const uint8_t curRate = sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate;
	const rdna4aux::ActiveOutput out = sl.route.isDp
	    ? rdna4secdp::make_secondary_dp_output(
	          sl.route, rdna4aux::isUhbrRateCode(curRate), sl.otg & 3u, sl.route.link & 3u)
	    : rdna4hdmiauto::active_output_for_route(sl.route, sl.mode.isHdmiMode);
	SecDpHwCookie ck { owner, out, &lease, 0u, 0u };
	const rdna4modeset::Hw hw = make_sec_dp_hw(&ck);

	if (!sl.route.isDp) {
		hdrOk = rdna4hdmi::sync_hdmi_hdr10_signaling(
		    hw, sl.otg, sl.route.dig, effectiveHdr, hdrMeta,
		    sl.hdmiPrior.pixelEncoding, sl.hubp, rdna4edidmodes::matchCtaVic(sl.mode.timing));
	} else if (sl.dpmsLinkOff) {
		hdrOk = effectiveHdr;
	} else if (effectiveHdr) {
		bool usedVsc = false;
		hdrOk = rdna4modeset::enterHdr10Signaling(hw, out, sl.dpcd, curBpc, hdrMeta, &usedVsc);
	} else {
		const uint32_t exitHoldUs = sl.mode.hdrEnabled
		    ? rdna4modeset::hdr_exit_sdr_hold_us(sl.mode.timing.refreshMilliHz())
		    : 0u;
		hdrOk = rdna4modeset::exitHdr10Signaling(hw, out, exitHoldUs);
	}
	const bool finalHdr = effectiveHdr && hdrOk;
	if (lease.ensure()) {
		sync_secondary_hdr10_gamma_locked(
		    displayIndex, sl.otg, sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
		    rdna4multi::kPipeNone, finalHdr, hdrMeta.maxLuminance, sl.ctaMaxLumCode);
	}
	lease.release();

	IOLockLock(gAutoLock);
	ActiveSecondarySlot &live = gActiveSlots[displayIndex - 1u];
	if (live.active) {
		live.mode.hdrEnabled = finalHdr;
		live.agdcState.hdr_active = finalHdr ? 1u : 0u;
	}
	IOLockUnlock(gAutoLock);

	if (outHdrActive) *outHdrActive = finalHdr;
	RDNA4LOG("multi-display: index=%u otg=%u HDR10 metadata sync -> %s (want=%u bpc=%u ok=%u)",
	         displayIndex, sl.otg, finalHdr ? "HDR10" : "SDR",
	         wantHdr10 ? 1u : 0u, static_cast<unsigned>(curBpc), hdrOk ? 1u : 0u);
	return !wantHdr10 || finalHdr;
}

bool autoSecondaryApplyHdrRefWhite(GarnetDriver *owner,
                                   uint32_t displayIndex,
                                   uint32_t effNits,
                                   uint32_t peakNits) {
	if (displayIndex < 1u || displayIndex > kMaxSecondarySlots || !gAutoLock) {
		return false;
	}
	const uint32_t clamped = dcn41_hdr_refwhite_clamp(effNits);
	uint32_t otg = 0xFFFFFFFFu;
	uint32_t partner = rdna4multi::kPipeNone;
	bool active = false;
	bool hdrActive = false;

	IOLockLock(gAutoLock);
	const ActiveSecondarySlot &sl = gActiveSlots[displayIndex - 1u];
	if (sl.active && sl.otg < DCN41_NUM_PIPES) {
		active = true;
		otg = sl.otg;
		partner = sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone;
		hdrActive = sl.mode.hdrEnabled;
	}
	IOLockUnlock(gAutoLock);

	if (!active || otg >= DCN41_NUM_PIPES) {
		return false;
	}

	uint32_t pipes[2] { otg, 0xFFFFFFFFu };
	uint32_t pipeCount = 1u;
	if (partner < DCN41_NUM_PIPES && partner != otg) {
		pipes[pipeCount++] = partner;
	}

	if (!hdrActive || !owner ||
	    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    garnet_primary_fb_transitions_blocked() ||
	    owner->ensureAwakeForDisplay() != kIOReturnSuccess ||
	    bind(owner) != 0u) {
		(void)garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
		    pipes, pipeCount, clamped, peakNits, /*applyHwNow=*/false);
		return true;
	}

	SecDpLeaseHolder lease;
	if (!lease.ensure()) {
		return false;
	}
	const dcn41_gamma_status_t st =
	    garnet::dcn::sharedDisplayGammaController().setHdr10RefWhiteForPipes(
	        pipes, pipeCount, clamped, peakNits, /*applyHwNow=*/true);
	lease.release();
	return st == DCN41_GAMMA_OK;
}

namespace {
volatile uint32_t gPipeDmlBpp[4]           = { 4u, 4u, 4u, 4u };
volatile uint32_t gPipeDmlSw[4]            = { 0u, 0u, 0u, 0u };
volatile uint32_t gPipeDmlDcc[4]           = { 0u, 0u, 0u, 0u };
volatile uint32_t gPipeDmlSlotFailMask[4]  = { 0u, 0u, 0u, 0u }; // 6 bits per display (pipe_dml_surface_slot)
volatile uint32_t gPipeDmlSlotValidMask[4] = { 0u, 0u, 0u, 0u }; // 6 bits per display (valid cached snapshots)
volatile uint32_t gPipeDmlPendingMask      = 0u;
volatile uint32_t gPipeDmlReqBpp[4]        = { 4u, 4u, 4u, 4u };
volatile uint32_t gPipeDmlReqSw[4]         = { 0u, 0u, 0u, 0u };
volatile uint32_t gPipeDmlReqDcc[4]        = { 0u, 0u, 0u, 0u };
volatile uint32_t gPipeDmlReqPitchPx[4]    = { 0u, 0u, 0u, 0u };
volatile uint32_t gPipeDmlEpoch[4]         = { 0u, 0u, 0u, 0u };
thread_call_t     gPipeDmlCall             = nullptr;
volatile uint32_t gPipeDmlStopping         = 0u;
volatile uint32_t gPipeDmlInFlight         = 0u;
volatile uint32_t gPipeDmlWorkerActive     = 0u; // Strictly serializes concurrent XNU thread_call_enter invocations

struct PipeDmlCacheSlot {
	volatile uint32_t  seq { 0u }; // even = quiescent, odd = writer active (seqlock)
	PipeSurfaceDmlSnap snap {};
};
PipeDmlCacheSlot gPipeDmlCache[4][kPipeDmlSlotCount] {};

void store_pipe_dml_cache(uint32_t dispIdx, uint8_t bpp, uint8_t sw, bool dcc,
                          const PipeSurfaceDmlSnap &snap) {
	if (dispIdx >= 4u) return;
	const uint32_t slotIdx = pipe_dml_surface_slot(bpp, sw, dcc);
	const uint32_t slotBit = (1u << slotIdx);
	if (!snap.valid) {
		__atomic_and_fetch(&gPipeDmlSlotValidMask[dispIdx], ~slotBit, __ATOMIC_ACQ_REL);
	}
	PipeDmlCacheSlot &sl = gPipeDmlCache[dispIdx][slotIdx];
	const uint32_t s = __atomic_load_n(&sl.seq, __ATOMIC_RELAXED);
	__atomic_store_n(&sl.seq, s + 1u, __ATOMIC_RELEASE);
	sl.snap = snap;
	__atomic_store_n(&sl.seq, s + 2u, __ATOMIC_RELEASE);
	if (snap.valid) {
		__atomic_or_fetch(&gPipeDmlSlotValidMask[dispIdx], slotBit, __ATOMIC_ACQ_REL);
	}
}

void invalidate_pipe_dml_cache(uint32_t dispIdx) {
	if (dispIdx >= 4u) return;
	__atomic_store_n(&gPipeDmlSlotValidMask[dispIdx], 0u, __ATOMIC_RELEASE);
	PipeSurfaceDmlSnap empty {};
	store_pipe_dml_cache(dispIdx, 4u, 0u, false, empty);
	store_pipe_dml_cache(dispIdx, 4u, 3u, false, empty);
	store_pipe_dml_cache(dispIdx, 4u, 3u, true,  empty);
	store_pipe_dml_cache(dispIdx, 8u, 0u, false, empty);
	store_pipe_dml_cache(dispIdx, 8u, 3u, false, empty);
	store_pipe_dml_cache(dispIdx, 8u, 3u, true,  empty);
}

uint32_t resolve_live_hubps_for_otg(uint32_t otg, uint32_t outHubps[4]) {
	if (!outHubps || otg >= DCN41_NUM_PIPES) return 0u;
	const uint32_t src = readSeg(2u, rdna4modeset::kSeg2OptcDataSrcSel + otg * rdna4modeset::kSeg2OdmStride);
	uint32_t n = rdna4dcn::resolve_hubps_from_optc_src_sel(otg, src, outHubps, DCN41_NUM_PIPES);
	if (n == 0u) outHubps[n++] = otg;
	return n;
}

bool read_live_hubp_surface_state(uint32_t otg, uint8_t *outBpp, uint8_t *outSw, bool *outDcc) {
	if (otg >= DCN41_NUM_PIPES) return false;
	uint32_t hubps[4] {};
	const uint32_t count = resolve_live_hubps_for_otg(otg, hubps);
	if (count == 0u) return false;
	uint8_t bpp0 = 4u, sw0 = 0u;
	bool dcc0 = false;
	for (uint32_t i = 0u; i < count; ++i) {
		if (hubps[i] >= DCN41_NUM_PIPES) return false;
		const uint32_t hb = hubps[i] * rdna4det::kSeg2HubpStride;
		const uint32_t surfCfg = readSeg(2u, rdna4fams2rt::kSeg2Hubp0SurfConfig + hb);
		const uint32_t tileCfg = readSeg(2u, rdna4fams2rt::kSeg2Hubp0TilingConfig + hb);
		const uint32_t surfCtl = readSeg(2u, rdna4fams2rt::kSeg2HubpReq0SurfCtrl + hb);
		if (surfCfg == UINT32_MAX || tileCfg == UINT32_MAX || surfCtl == UINT32_MAX) {
			return false;
		}
		const uint8_t bpp = pipe_bpp_from_surf_cfg(surfCfg);
		const uint8_t sw  = static_cast<uint8_t>(tileCfg & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK);
		const bool dcc =
		    (surfCtl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK) != 0u;
		if (i == 0u) {
			bpp0 = bpp;
			sw0  = sw;
			dcc0 = dcc;
		} else if (bpp != bpp0 || sw != sw0 || dcc != dcc0) {
			return false;
		}
	}
	if (outBpp) *outBpp = bpp0;
	if (outSw)  *outSw  = sw0;
	if (outDcc) *outDcc = dcc0;
	return true;
}

bool peer_hubp_dcc_active(uint32_t otg) {
	bool dcc = false;
	if (read_live_hubp_surface_state(otg, nullptr, nullptr, &dcc)) {
		return dcc;
	}
	if (otg >= DCN41_NUM_PIPES) return false;
	uint32_t hubps[4] {};
	const uint32_t count = resolve_live_hubps_for_otg(otg, hubps);
	for (uint32_t i = 0u; i < count; ++i) {
		if (hubps[i] >= DCN41_NUM_PIPES) continue;
		const uint32_t sctl =
		    readSeg(2u, rdna4modeset::kSeg2HubpReq0SurfCtrl + hubps[i] * rdna4det::kSeg2HubpStride);
		if (sctl != UINT32_MAX &&
		    (sctl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK) != 0u) {
			return true;
		}
	}
	return false;
}

__attribute__((noinline))
void apply_pipe_bpp_dml_sync(uint32_t dispIdx, uint8_t targetBpp, uint8_t targetSw,
                             bool targetDcc, uint32_t pitchPixels, uint32_t reqEpoch) {
	if (dispIdx >= 4u || (targetBpp != 4u && targetBpp != 8u) ||
	    (targetSw != 0u && targetSw != 3u) || (targetDcc && targetSw != 3u)) {
		return;
	}
	if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch) return;
	const uint32_t targetSlotBit = pipe_dml_slot_bit(targetBpp, targetSw, targetDcc);
	const bool haveCached =
	    (__atomic_load_n(&gPipeDmlSlotValidMask[dispIdx], __ATOMIC_ACQUIRE) & targetSlotBit) != 0u;
	const bool bppMatch = (__atomic_load_n(&gPipeDmlBpp[dispIdx], __ATOMIC_ACQUIRE) == targetBpp);
	const bool swMatch  = (__atomic_load_n(&gPipeDmlSw[dispIdx], __ATOMIC_ACQUIRE) == targetSw);
	const bool dccMatch = ((__atomic_load_n(&gPipeDmlDcc[dispIdx], __ATOMIC_ACQUIRE) != 0u) == targetDcc);
	if (bppMatch && swMatch && dccMatch && ((targetSw == 0u && targetBpp == 4u) || haveCached)) return;
	if ((__atomic_load_n(&gPipeDmlSlotFailMask[dispIdx], __ATOMIC_ACQUIRE) & targetSlotBit) != 0u) {
		return;
	}
	if (__atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u ||
	    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) ||
	    garnet_primary_fb_transitions_blocked() ||
	    displayTransitionBusy()) {
		return;
	}

	auto memoizeFail = [&]() {
		if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch) return;
		__atomic_or_fetch(&gPipeDmlSlotFailMask[dispIdx], targetSlotBit, __ATOMIC_ACQ_REL);
	};

	IOService *svc = garnet_driver_service_retained();
	auto *owner = static_cast<GarnetDriver *>(svc);
	do {
		if (!owner) break;
		if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch) {
			break;
		}
		struct PipeBppScratch {
			PrimaryPlanContext pctx;
			rdna4mhdml::HeadStreamSpec specs[rdna4dml::kMaxStreams];
			rdna4mhdml::HeadStreamSpec baselineSpecs[rdna4dml::kMaxStreams];
			ActiveSecondarySlot activeSnap[kMaxSecondarySlots];
			PipeSurfaceDmlSnap snap;
			PipeSurfaceDmlSnap peerSnap;
		};
		struct ScopedPipeBppScratch {
			PipeBppScratch *ptr { nullptr };
			~ScopedPipeBppScratch() {
				if (ptr) IOFree(ptr, sizeof(PipeBppScratch));
			}
		} bppScratchGuard { static_cast<PipeBppScratch *>(IOMalloc(sizeof(PipeBppScratch))) };
		if (!bppScratchGuard.ptr) {
			break;
		}
		bzero(bppScratchGuard.ptr, sizeof(PipeBppScratch));
		PrimaryPlanContext &pctx = bppScratchGuard.ptr->pctx;
		PipeSurfaceDmlSnap &snap = bppScratchGuard.ptr->snap;
		PipeSurfaceDmlSnap &peerSnap = bppScratchGuard.ptr->peerSnap;
		capture_primary_plan_context(owner, &pctx);

		rdna4mhdml::HeadStreamSpec (&specs)[rdna4dml::kMaxStreams] = bppScratchGuard.ptr->specs;
		uint32_t specOtgs[rdna4dml::kMaxStreams] {};
		uint32_t specDispIdx[rdna4dml::kMaxStreams] {};
		bool specPeerHwDcc[rdna4dml::kMaxStreams] {};
		uint32_t nSpecs = 0u;
		uint32_t targetSpecIdx = 0xFFFFFFFFu;

		specs[nSpecs] = build_primary_stream_spec(pctx);
		specs[nSpecs].srcBytesPerPixel = (dispIdx == 0u) ? targetBpp : dispQueryPipeBppDml(0u);
		specs[nSpecs].swizzleMode      = (dispIdx == 0u) ? targetSw  : dispQueryPipeSwizzleDml(0u);
		if (dispIdx == 0u) {
			specs[nSpecs].dccEnable = targetDcc;
		} else {
			const bool peerHwDcc = peer_hubp_dcc_active(pctx.primaryOtg);
			const bool peerReqDcc = (__atomic_load_n(&gPipeDmlReqDcc[0], __ATOMIC_ACQUIRE) != 0u);
			specPeerHwDcc[nSpecs] = peerHwDcc;
			rdna4mhdml::resolve_peer_dcc_state(dispQueryPipeDccDml(0u), peerReqDcc, peerHwDcc,
			                                   specs[nSpecs].swizzleMode, specs[nSpecs].dccEnable);
		}
		if (dispIdx == 0u && pitchPixels >= specs[nSpecs].width) {
			specs[nSpecs].pitchPixels = pitchPixels;
		}
		specOtgs[nSpecs] = pctx.primaryOtg;
		specDispIdx[nSpecs] = 0u;
		if (dispIdx == 0u) targetSpecIdx = nSpecs;
		++nSpecs;

		ActiveSecondarySlot (&activeSnap)[kMaxSecondarySlots] = bppScratchGuard.ptr->activeSnap;
		uint32_t snapCount = 0u;
		if (gAutoLock) {
			IOLockLock(gAutoLock);
			for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
				if (gActiveSlots[i].active) activeSnap[snapCount++] = gActiveSlots[i];
			}
			IOLockUnlock(gAutoLock);
		}
		for (uint32_t i = 0u; i < snapCount && nSpecs < rdna4dml::kMaxStreams; ++i) {
			const ActiveSecondarySlot &sl = activeSnap[i];
			const bool slFrl = !sl.route.isDp &&
			                   (sl.hdmiPrior.transport == rdna4hdmi::HdmiTransport::HdmiFrl);
			specs[nSpecs] = build_secondary_stream_spec(
			    sl.displayIndex, sl.route, sl.otg, sl.mode.timing,
			    sl.mode.bpc ? sl.mode.bpc : 8u, sl.mode.dpLanes,
			    sl.trainedRate ? sl.trainedRate : sl.mode.dpLinkRate, slFrl, sl.planeDepth,
			    sl.mode.dscEnabled ? sl.mode.dscSlices : 0u,
			    sl.mode.dscEnabled ? sl.mode.dscBppX16 : 0u,
			    sl.odmCombined, sl.odmCombined ? sl.partnerPipe : rdna4multi::kPipeNone,
			    sl.mode.useYCbCr420);
			const bool isTarget = (sl.displayIndex == dispIdx);
			specs[nSpecs].srcBytesPerPixel = isTarget ? targetBpp : dispQueryPipeBppDml(sl.displayIndex);
			specs[nSpecs].swizzleMode      = isTarget ? targetSw  : dispQueryPipeSwizzleDml(sl.displayIndex);
			if (isTarget) {
				specs[nSpecs].dccEnable = targetDcc;
			} else {
				const bool peerHwDcc = peer_hubp_dcc_active(sl.otg);
				const bool peerReqDcc =
				    (sl.displayIndex < 4u) &&
				    (__atomic_load_n(&gPipeDmlReqDcc[sl.displayIndex], __ATOMIC_ACQUIRE) != 0u);
				specPeerHwDcc[nSpecs] = peerHwDcc;
				rdna4mhdml::resolve_peer_dcc_state(dispQueryPipeDccDml(sl.displayIndex), peerReqDcc, peerHwDcc,
				                                   specs[nSpecs].swizzleMode, specs[nSpecs].dccEnable);
			}
			if (isTarget && pitchPixels >= specs[nSpecs].width) {
				specs[nSpecs].pitchPixels = pitchPixels;
			}
			specOtgs[nSpecs] = sl.otg;
			specDispIdx[nSpecs] = sl.displayIndex;
			if (isTarget) targetSpecIdx = nSpecs;
			++nSpecs;
		}
		if (targetSpecIdx == 0xFFFFFFFFu || specOtgs[targetSpecIdx] >= DCN41_NUM_PIPES) {
			memoizeFail();
			break;
		}

		// Populate a 4-BPP baseline cache slot (linear for console restore, or matching tiled/DCC
		// for immediate atomic 8-BPP -> 4-BPP return without shrinking DET while live HW is 8-BPP).
		auto ensureBaselineCached = [&](uint8_t baseSw, bool baseDcc) -> bool {
			if (dispFetchPipeSurfaceDml(dispIdx, 4u, baseSw, &snap, baseDcc)) {
				return true;
			}
			rdna4mhdml::HeadStreamSpec (&baseSpecs)[rdna4dml::kMaxStreams] =
			    bppScratchGuard.ptr->baselineSpecs;
			for (uint32_t i = 0u; i < nSpecs; ++i) baseSpecs[i] = specs[i];
			baseSpecs[targetSpecIdx].swizzleMode      = baseSw;
			baseSpecs[targetSpecIdx].dccEnable        = baseDcc;
			baseSpecs[targetSpecIdx].srcBytesPerPixel = 4u;
			baseSpecs[targetSpecIdx].pitchPixels      = rdna4mhdml::aligned_pitch_pixels(
			    baseSpecs[targetSpecIdx].width, baseSpecs[targetSpecIdx].width, 4u, baseSw);
			ScopedJointPlan basePlan;
			if (!basePlan.ptr || !solveMultiHeadDml(owner, baseSpecs, nSpecs, basePlan.ptr)) {
				return false;
			}
			const rdna4mhdml::SolvedHead *shBase =
			    rdna4mhdml::find_solved_head(*basePlan.ptr, 1u + dispIdx);
			if (!shBase || !shBase->valid || !shBase->hubpRegs[0].valid) {
				return false;
			}
			if (baseDcc &&
			    (!shBase->mcache[0].valid ||
			     (shBase->dppCount >= 2u && !shBase->mcache[1].valid) ||
			     !rdna4mhdml::dcc_mcaches_disjoint(*basePlan.ptr, baseSpecs, nSpecs))) {
				return false;
			}
			__builtin_memset(&snap, 0, sizeof(snap));
			snap.valid       = true;
			snap.bpp         = 4u;
			snap.swizzle     = baseSw;
			snap.dcc         = baseDcc;
			snap.hubpCount   = shBase->dppCount ? shBase->dppCount : 1u;
			snap.hubpRegs[0] = shBase->hubpRegs[0];
			snap.ttu[0]      = shBase->ttu[0];
			snap.mcache[0]   = shBase->mcache[0];
			if (shBase->dppCount >= 2u && shBase->hubpRegs[1].valid) {
				snap.hubpRegs[1] = shBase->hubpRegs[1];
				snap.ttu[1]      = shBase->ttu[1];
				snap.mcache[1]   = shBase->mcache[1];
			}
			if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch) {
				return false;
			}
			store_pipe_dml_cache(dispIdx, 4u, baseSw, baseDcc, snap);
			return true;
		};

		if (targetSw == 3u || targetBpp == 8u) {
			if (!ensureBaselineCached(0u, false)) {
				memoizeFail();
				break;
			}
		}
		if (targetBpp == 8u && targetSw == 3u) {
			// Best-effort 4-BPP tiled/DCC baseline so exiting an 8-BPP app (e.g. Blender)
			// flips back to 4-BPP atomically on frame 1 with matching 4-BPP swathHeight/DLG/TTU.
			(void)ensureBaselineCached(targetSw, targetDcc);
		}

		ScopedJointPlan jointPlan;
		if (!jointPlan.ptr || !solveMultiHeadDml(owner, specs, nSpecs, jointPlan.ptr)) {
			memoizeFail();
			RDNA4LOG("disp: DML2.1 %u-BPP sw=%u dcc=%u rejected disp=%u (stage=%s idx=%u detail=%u)",
			         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
			         targetDcc ? 1u : 0u, dispIdx,
			         jointPlan.ptr ? rdna4mhdml::fail_stage_name(jointPlan.ptr->failStage) : "oom",
			         jointPlan.ptr ? jointPlan.ptr->failHeadIndex : 0u,
			         jointPlan.ptr ? jointPlan.ptr->failDetail : 0u);
			break;
		}

		const uint32_t targetDisplayId = 1u + dispIdx;
		const rdna4mhdml::SolvedHead *solvedTarget =
		    rdna4mhdml::find_solved_head(*jointPlan.ptr, targetDisplayId);
		if (!solvedTarget || !solvedTarget->valid || !solvedTarget->hubpRegs[0].valid) {
			memoizeFail();
			break;
		}
		if (targetDcc &&
		    (!solvedTarget->mcache[0].valid ||
		     (solvedTarget->dppCount >= 2u && !solvedTarget->mcache[1].valid) ||
		     !rdna4mhdml::dcc_mcaches_disjoint(*jointPlan.ptr, specs, nSpecs))) {
			memoizeFail();
			RDNA4LOG("disp: DML2.1 DCC mcache missing or colliding disp=%u dpp=%u",
			         dispIdx, solvedTarget->dppCount);
			break;
		}

		if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch ||
		    __atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u) {
			break;
		}

		// Disarm FAMS2 and raise global DISPCLK/DPPCLK strictly outside display leases.
		if (dispIdx == 0u || targetBpp == 8u || targetSw != 0u || targetDcc || jointPlan.ptr->disarmFams2) {
			garnet_primary_fb_disarm_fams2_for_fault();
		}
		uint32_t maxDispKhz = 0u, maxDppKhz = 0u;
		(void)resolve_live_dpref_clk_hz(owner, pctx.primaryOtg, &maxDispKhz, &maxDppKhz);
		if (jointPlan.ptr->requiredDispClkKhz > 0u || jointPlan.ptr->requiredDppClkKhz > 0u) {
			SecDpHwCookie clkCk { owner, {}, nullptr, maxDispKhz, maxDppKhz };
			clkCk.out.otg = specOtgs[targetSpecIdx];
			if (!sec_dp_raise_clocks(&clkCk, jointPlan.ptr->requiredDispClkKhz,
			                         jointPlan.ptr->requiredDppClkKhz)) {
				memoizeFail();
				RDNA4LOG("disp: DML2.1 %u-BPP sw=%u dcc=%u clock raise failed disp=%u (disp=%u dpp=%u)",
				         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
				         targetDcc ? 1u : 0u, dispIdx,
				         jointPlan.ptr->requiredDispClkKhz, jointPlan.ptr->requiredDppClkKhz);
				break;
			}
		}

		// Rebalance DET segments (safe for linear, SW_64KB_2D, and Inline DCC) under display lease.
		if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch ||
		    __atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u ||
		    garnet_primary_fb_transitions_blocked() ||
		    displayTransitionBusy()) {
			break;
		}
		const auto *dev = owner->deviceContext();
		if (!dev) break;
		amdgpu::ScopedDfCstateGuard dmlDfCstateGuard(dev);
		amdgpu::ScopedGfxOffGuard dmlGfxOffGuard(*dev);
		SecDpLeaseHolder lease;
		if (!lease.ensure()) {
			// Transient display-lease contention: do not permanently memoize failure so the
			// next frame retries zero-copy DML2.1 bringup instead of sticking in CPU copy.
			RDNA4LOG("disp: DML2.1 %u-BPP sw=%u dcc=%u deferred disp=%u (display lease busy)",
			         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
			         targetDcc ? 1u : 0u, dispIdx);
			break;
		}
		if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch ||
		    __atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u ||
		    garnet_primary_fb_transitions_blocked() ||
		    displayTransitionBusy()) {
			lease.release();
			break;
		}
		SecDpHwCookie ck { owner, {}, &lease, maxDispKhz, maxDppKhz };
		rdna4det::Hw detHw {};
		detHw.cookie = &ck;
		detHw.rdSeg2 = sec_dp_rd_seg2;
		detHw.wrSeg2 = sec_dp_wr_seg2;
		detHw.delayUs = sec_dp_delay_us;

		const uint32_t targetOtg = specOtgs[targetSpecIdx];
		uint8_t targetHwBpp = 4u, targetHwSw = 0u;
		bool targetHwDcc = false;
		const bool haveTargetHwState =
		    read_live_hubp_surface_state(targetOtg, &targetHwBpp, &targetHwSw, &targetHwDcc);
		const bool targetHwMatches =
		    haveTargetHwState &&
		    targetHwBpp == targetBpp &&
		    targetHwSw == targetSw &&
		    targetHwDcc == targetDcc;
		// Never shrink live DET segments while target HUBP still scans 8-BPP FP16; cache the
		// 4-BPP snapshot first so dispProgramFlip can switch HUBP back to 4-BPP atomically,
		// then reclaim DET once hardware is scanning 4-BPP. Also avoid shrinking live SW_LINEAR
		// DET when priming non-DCC SW_64KB_2D (single- or multi-head), and never shrink a live
		// SW_LINEAR or 8-BPP peer head's DET below its current hardware allocation.
		const bool deferDetShrinkForLiveFp16 =
		    haveTargetHwState && targetHwBpp == 8u && targetBpp == 4u;

		rdna4det::CrbPlan crbPlan {};
		crbPlan.status = rdna4det::kOk;
		crbPlan.compbufSegs = jointPlan.ptr->compbufSegments;
		bool allLiveDetSatisfied = true;
		uint32_t liveCompSegs = 0u;
		const uint32_t rawComp = detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2CompbufCtrl);
		if (rawComp != 0xFFFFFFFFu) {
			liveCompSegs = (rawComp & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
		}
		if (liveCompSegs < crbPlan.compbufSegs) {
			allLiveDetSatisfied = false;
		}
		bool skipLinearToTiledDetShrink = false;
		uint32_t targetLiveDet0 = 0u;
		bool haveTargetLiveDet0 = false;
		for (uint32_t h = 0u; h < nSpecs; ++h) {
			const rdna4mhdml::SolvedHead *sh =
			    rdna4mhdml::find_solved_head(*jointPlan.ptr, specs[h].displayId);
			if (!sh || !sh->valid) continue;
			uint32_t hHubps[4] {};
			const uint32_t hCount = resolve_live_hubps_for_otg(specOtgs[h], hHubps);
			uint8_t hHwBpp = 4u, hHwSw = 0u;
			bool hHwDcc = false;
			const bool haveHHw = (h == targetSpecIdx)
			                         ? haveTargetHwState
			                         : read_live_hubp_surface_state(specOtgs[h], &hHwBpp, &hHwSw, &hHwDcc);
			if (h == targetSpecIdx) {
				hHwBpp = targetHwBpp;
				hHwSw = targetHwSw;
				hHwDcc = targetHwDcc;
			}
			for (uint32_t p = 0u; p < hCount && p < 2u; ++p) {
				if (hHubps[p] < rdna4det::kNumPipes) {
					uint32_t seg = (sh->detSegments[p] > 0u) ? sh->detSegments[p] : sh->detSegments[0];
					const uint32_t rawDet = detHw.rdSeg2(detHw.cookie, rdna4det::kSeg2Det0Ctrl + hHubps[p]);
					if (rawDet != 0xFFFFFFFFu) {
						const uint32_t liveSeg = (rawDet & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
						if (h == targetSpecIdx && p == 0u) {
							targetLiveDet0 = liveSeg;
							haveTargetLiveDet0 = true;
						}
						if (h != targetSpecIdx) {
							seg = rdna4hdmiauto::peer_live_det_floor_for_crb(
							    haveHHw, hHwBpp, hHwSw, liveSeg, seg);
						}
						if (liveSeg < seg) {
							allLiveDetSatisfied = false;
						}
					} else {
						allLiveDetSatisfied = false;
					}
					crbPlan.detSegs[hHubps[p]] = seg;
				}
			}
		}
		if (!deferDetShrinkForLiveFp16 && haveTargetHwState && haveTargetLiveDet0 && allLiveDetSatisfied) {
			skipLinearToTiledDetShrink = rdna4hdmiauto::should_skip_linear_to_tiled_det_shrink(
			    nSpecs, haveTargetHwState, targetHwSw, targetSw, targetDcc,
			    targetLiveDet0, solvedTarget->detSegments[0]);
		}

		if (!deferDetShrinkForLiveFp16 && !skipLinearToTiledDetShrink) {
			uint32_t crbSum = crbPlan.compbufSegs;
			for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) crbSum += crbPlan.detSegs[p];
			if (crbSum > rdna4det::kHardwareCrbBudgetSegs) {
				// Preserving a live SW_LINEAR / 8-BPP peer's DET left insufficient CRB for
				// this head's COMPBUF/DET update; defer cleanly without memoizing failure so
				// we retry on the next frame once the peer transitions off SW_LINEAR / 8-BPP.
				lease.release();
				RDNA4LOG("disp: DML2.1 %u-BPP sw=%u dcc=%u deferred disp=%u (preserving live peer DET, sum=%u)",
				         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
				         targetDcc ? 1u : 0u, dispIdx, crbSum);
				break;
			}
			if (amdgpu::garnet_unplug_diag_enabled() && dev->rmmio) {
				RDNA4LOG("unplug-diag: dml-det[pre] disp=%u n=%u hw=(%u,%u,%u) tgt=(%u,%u,%u) comp=%u->%u det=(%u,%u,%u,%u) 0de3=%#010x",
				         dispIdx, nSpecs,
				         static_cast<unsigned>(targetHwBpp), static_cast<unsigned>(targetHwSw),
				         targetHwDcc ? 1u : 0u,
				         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
				         targetDcc ? 1u : 0u,
				         liveCompSegs, crbPlan.compbufSegs,
				         crbPlan.detSegs[0], crbPlan.detSegs[1], crbPlan.detSegs[2], crbPlan.detSegs[3],
				         amdgpu::RREG32(*dev, 0x0de3u));
			}
			const rdna4det::Status detSt = rdna4det::program_multi_pipe_det(detHw, crbPlan);
			if (amdgpu::garnet_unplug_diag_enabled() && dev->rmmio) {
				RDNA4LOG("unplug-diag: dml-det[post] disp=%u st=%u 0de3=%#010x",
				         dispIdx, static_cast<unsigned>(detSt), amdgpu::RREG32(*dev, 0x0de3u));
			}
			if (detSt != rdna4det::kOk) {
				lease.release();
				if (!displayTransitionBusy() && !garnet_primary_fb_transitions_blocked()) {
					memoizeFail();
				}
				RDNA4LOG("disp: DML2.1 %u-BPP sw=%u dcc=%u DET rebalance failed disp=%u (status=%u)",
				         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
				         targetDcc ? 1u : 0u, dispIdx, static_cast<unsigned>(detSt));
				break;
			}
		}

		uint32_t nTargetHubps = 0u;
		bool progOk = true;
		bool leaseBusy = false;
		for (uint32_t h = 0u; h < nSpecs; ++h) {
			const rdna4mhdml::SolvedHead *sh =
			    rdna4mhdml::find_solved_head(*jointPlan.ptr, specs[h].displayId);
			if (!sh || !sh->valid || !sh->hubpRegs[0].valid || specOtgs[h] >= DCN41_NUM_PIPES) {
				if (h == targetSpecIdx) progOk = false;
				continue;
			}
			uint32_t hHubps[4] {};
			const uint32_t hCount = resolve_live_hubps_for_otg(specOtgs[h], hHubps);
			if (h == targetSpecIdx) {
				nTargetHubps = hCount;
				if (hCount == 0u) {
					progOk = false;
					continue;
				}
			}
			if (hCount == 0u) continue;
			// Whenever the target pipe's live HUBP hardware does not yet match (targetBpp, targetSw, targetDcc)
			// (e.g. 4-BPP -> 8-BPP, linear -> SW_64KB_2D, or non-DCC -> Inline DCC), defer writing
			// RQ/DLG/TTU/mcache until dispProgramFlip locks OTG_MASTER_UPDATE_LOCK together with
			// DCSURF_SURFACE_CONFIG, DCSURF_TILING_CONFIG, DCC_EN, MCACHEID_CONFIG, VMID, and address.
			if (h == targetSpecIdx && !targetHwMatches) {
				continue;
			}
			// Likewise, if a peer's live HUBP still scans a different surface mode (or DET rebalance
			// was deferred while target is live 8-BPP), never overwrite live peer RQ/DLG/TTU/DCC;
			// only cache the solved peer snapshot for its upcoming atomic flip.
			uint8_t peerHwBpp = 4u, peerHwSw = 0u;
			bool peerHwDccLive = specPeerHwDcc[h];
			const bool peerHwMatches =
			    (h == targetSpecIdx) ||
			    (!deferDetShrinkForLiveFp16 &&
			     read_live_hubp_surface_state(specOtgs[h], &peerHwBpp, &peerHwSw, &peerHwDccLive) &&
			     peerHwBpp == (specs[h].srcBytesPerPixel ? specs[h].srcBytesPerPixel : 4u) &&
			     peerHwSw == specs[h].swizzleMode &&
			     peerHwDccLive == specs[h].dccEnable);
			const bool peerDeferLiveWrite = (h != targetSpecIdx && !peerHwMatches);
			bool headProgOk = true;
			if (!peerDeferLiveWrite) {
				// program_multi_pipe_det may release `lease` across >=1 ms polls inside sec_dp_delay_us;
				// re-check primary transition state and re-acquire the exclusive display lease before
				// direct dcn41_otg_lock / mcache writes.
				if (__atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) != reqEpoch ||
				    __atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u ||
				    garnet_primary_fb_transitions_blocked() ||
				    displayTransitionBusy() ||
				    !lease.ensure()) {
					leaseBusy = true;
					progOk = false;
					break;
				}
				if (displayTransitionBusy() || garnet_primary_fb_transitions_blocked()) {
					leaseBusy = true;
					progOk = false;
					break;
				}
				ScopedOtgUpdateLock otgLock(specOtgs[h]);
				if (dcn41_otg_lock(&gDcn.d, specOtgs[h]) != DCN41_OK) {
					if (h == targetSpecIdx || specs[h].dccEnable) progOk = false;
					continue;
				}
				for (uint32_t p = 0u; p < hCount; ++p) {
					const uint32_t hb = hHubps[p] * rdna4det::kSeg2HubpStride;
					const uint32_t curHubpRet = sec_dp_rd_seg2(&ck, rdna4fams2rt::kSeg2HubpRet0Control + hb);
					const uint32_t sIdx = (p < 2u && sh->hubpRegs[p].valid) ? p : 0u;
					const bool rqOk = rdna4fams2rt::program_hubp_rq_dlg(detHw, hHubps[p], curHubpRet,
					                                                    sh->hubpRegs[sIdx]);
					const bool ttuOk = rdna4det::program_hubp_ttu(detHw, hHubps[p], sh->ttu[sIdx]);
					bool mcacheOk = true;
					if (h != targetSpecIdx && specs[h].dccEnable) {
						const uint32_t mIdx = (p < 2u && sh->mcache[p].valid) ? p : 0u;
						if (!sh->mcache[mIdx].valid) {
							mcacheOk = false;
						} else if (!lease.ensure()) {
							leaseBusy = true;
							mcacheOk = false;
						} else {
							gDcn.tag = "dispdccpeer";
							mcacheOk = (dcn41_hubp_set_dcc_mcache(
							                &gDcn.d, hHubps[p], true,
							                sh->mcache[mIdx].mcacheIdFirst,
							                sh->mcache[mIdx].mcacheIdSecond,
							                sh->mcache[mIdx].splitLocation) == DCN41_OK);
						}
					}
					headProgOk &= (rqOk && ttuOk && mcacheOk);
				}
				if (!lease.ensure()) {
					leaseBusy = true;
					headProgOk = false;
				} else {
					(void)dcn41_otg_unlock(&gDcn.d, specOtgs[h]);
				}
				if (h == targetSpecIdx || specs[h].dccEnable) {
					progOk &= headProgOk;
				}
			}
			if (headProgOk && h != targetSpecIdx && specDispIdx[h] < 4u) {
				__builtin_memset(&peerSnap, 0, sizeof(peerSnap));
				peerSnap.valid       = true;
				peerSnap.bpp         = specs[h].srcBytesPerPixel ? specs[h].srcBytesPerPixel : 4u;
				peerSnap.swizzle     = specs[h].swizzleMode;
				peerSnap.dcc         = specs[h].dccEnable;
				peerSnap.hubpCount   = (hCount > 0u && hCount <= 2u) ? hCount : 1u;
				peerSnap.hubpRegs[0] = sh->hubpRegs[0];
				peerSnap.ttu[0]      = sh->ttu[0];
				peerSnap.mcache[0]   = sh->mcache[0];
				if (sh->dppCount >= 2u && sh->hubpRegs[1].valid) {
					peerSnap.hubpRegs[1] = sh->hubpRegs[1];
					peerSnap.ttu[1]      = sh->ttu[1];
					peerSnap.mcache[1]   = sh->mcache[1];
				}
				store_pipe_dml_cache(specDispIdx[h], peerSnap.bpp, peerSnap.swizzle, peerSnap.dcc, peerSnap);
				if (specs[h].dccEnable) {
					RDNA4LOG("disp: DML2.1 peer DCC mcache %s disp=%u otg=%u pipes=%u mcache=(%u,%u@%u)",
					         peerDeferLiveWrite ? "cached" : "updated",
					         specDispIdx[h], specOtgs[h], hCount,
					         static_cast<unsigned>(peerSnap.mcache[0].mcacheIdFirst),
					         static_cast<unsigned>(peerSnap.mcache[0].mcacheIdSecond),
					         static_cast<unsigned>(peerSnap.mcache[0].splitLocation));
				}
			}
		}
		lease.release();

		if (progOk && __atomic_load_n(&gPipeDmlEpoch[dispIdx], __ATOMIC_ACQUIRE) == reqEpoch) {
			__builtin_memset(&snap, 0, sizeof(snap));
			snap.valid     = true;
			snap.bpp       = targetBpp;
			snap.swizzle   = targetSw;
			snap.dcc       = targetDcc;
			snap.hubpCount = (nTargetHubps > 0u && nTargetHubps <= 2u) ? nTargetHubps : 1u;
			snap.hubpRegs[0] = solvedTarget->hubpRegs[0];
			snap.ttu[0]      = solvedTarget->ttu[0];
			snap.mcache[0]   = solvedTarget->mcache[0];
			if (solvedTarget->dppCount >= 2u && solvedTarget->hubpRegs[1].valid) {
				snap.hubpRegs[1] = solvedTarget->hubpRegs[1];
				snap.ttu[1]      = solvedTarget->ttu[1];
				snap.mcache[1]   = solvedTarget->mcache[1];
			}
			store_pipe_dml_cache(dispIdx, targetBpp, targetSw, targetDcc, snap);
			if (!deferDetShrinkForLiveFp16) {
				__atomic_store_n(&gPipeDmlBpp[dispIdx], static_cast<uint32_t>(targetBpp), __ATOMIC_RELEASE);
				__atomic_store_n(&gPipeDmlSw[dispIdx], static_cast<uint32_t>(targetSw), __ATOMIC_RELEASE);
				__atomic_store_n(&gPipeDmlDcc[dispIdx], targetDcc ? 1u : 0u, __ATOMIC_RELEASE);
			}
			__atomic_and_fetch(&gPipeDmlSlotFailMask[dispIdx], ~targetSlotBit, __ATOMIC_ACQ_REL);
			RDNA4LOG("disp: DML2.1 surface ready disp=%u bpp=%u sw=%u dcc=%u swathH=%u dstYPref=%#x mcache=(%u,%u@%u) otg=%u pipes=%u det=%u compbuf=%u%s",
			         dispIdx, static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
			         targetDcc ? 1u : 0u,
			         snap.hubpRegs[0].swathHeight, snap.hubpRegs[0].dstYPrefetch,
			         static_cast<unsigned>(snap.mcache[0].mcacheIdFirst),
			         static_cast<unsigned>(snap.mcache[0].mcacheIdSecond),
			         static_cast<unsigned>(snap.mcache[0].splitLocation),
			         targetOtg, nTargetHubps, solvedTarget->detSegments[0], jointPlan.ptr->compbufSegments,
			         deferDetShrinkForLiveFp16 ? " (cached; DET shrink deferred)" : "");
		} else if (!progOk) {
			if (leaseBusy) {
				RDNA4LOG("disp: DML2.1 %u-BPP sw=%u dcc=%u deferred disp=%u (lease busy after DET)",
				         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
				         targetDcc ? 1u : 0u, dispIdx);
			} else {
				memoizeFail();
				RDNA4LOG("disp: DML2.1 %u-BPP sw=%u dcc=%u prog failed disp=%u otg=%u",
				         static_cast<unsigned>(targetBpp), static_cast<unsigned>(targetSw),
				         targetDcc ? 1u : 0u, dispIdx, targetOtg);
			}
		}
	} while (false);

	if (svc) svc->release();
}

void pipe_bpp_dml_worker_cb(thread_call_param_t, thread_call_param_t) {
	__atomic_fetch_add(&gPipeDmlInFlight, 1u, __ATOMIC_SEQ_CST);
	// XNU thread_call_enter can dispatch overlapping callbacks when re-entered while running.
	// Strictly serialize DML2.1 surface transitions so two heads never concurrently solve
	// against stale peer gPipeDmlDcc[] state and collide on MCACHE ID 0.
	if (__atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) == 0u &&
	    __atomic_exchange_n(&gPipeDmlWorkerActive, 1u, __ATOMIC_ACQ_REL) == 0u) {
		for (;;) {
			const uint32_t mask = __atomic_exchange_n(&gPipeDmlPendingMask, 0u, __ATOMIC_ACQ_REL);
			if (mask == 0u ||
			    __atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u ||
			    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
				__atomic_store_n(&gPipeDmlWorkerActive, 0u, __ATOMIC_SEQ_CST);
				if (__atomic_load_n(&gPipeDmlPendingMask, __ATOMIC_SEQ_CST) != 0u &&
				    __atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) == 0u &&
				    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) == 0u &&
				    __atomic_exchange_n(&gPipeDmlWorkerActive, 1u, __ATOMIC_ACQ_REL) == 0u) {
					continue;
				}
				break;
			}
			for (uint32_t d = 0u; d < 4u; ++d) {
				if ((mask & (1u << d)) == 0u) continue;
				const uint32_t epoch = __atomic_load_n(&gPipeDmlEpoch[d], __ATOMIC_ACQUIRE);
				const uint8_t bpp =
				    (__atomic_load_n(&gPipeDmlReqBpp[d], __ATOMIC_ACQUIRE) == 8u) ? 8u : 4u;
				const uint8_t sw =
				    (__atomic_load_n(&gPipeDmlReqSw[d], __ATOMIC_ACQUIRE) == 3u) ? 3u : 0u;
				const bool dcc = (sw == 3u) &&
				    (__atomic_load_n(&gPipeDmlReqDcc[d], __ATOMIC_ACQUIRE) != 0u);
				const uint32_t pitch = __atomic_load_n(&gPipeDmlReqPitchPx[d], __ATOMIC_ACQUIRE);
				apply_pipe_bpp_dml_sync(d, bpp, sw, dcc, pitch, epoch);
			}
		}
	}
	__atomic_fetch_sub(&gPipeDmlInFlight, 1u, __ATOMIC_RELEASE);
}

void schedule_pipe_bpp_dml_async() {
	if (__atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u) return;
	thread_call_t call = __atomic_load_n(&gPipeDmlCall, __ATOMIC_ACQUIRE);
	if (!call) {
		thread_call_t created = thread_call_allocate(&pipe_bpp_dml_worker_cb, nullptr);
		if (created &&
		    !OSCompareAndSwapPtr(nullptr, created,
		                         reinterpret_cast<void *volatile *>(&gPipeDmlCall))) {
			(void)thread_call_free(created);
		}
		call = __atomic_load_n(&gPipeDmlCall, __ATOMIC_ACQUIRE);
	}
	if (!call || __atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u) return;
	(void)thread_call_enter(call);
}

void resume_pipe_bpp_dml_worker() {
	__atomic_store_n(&gPipeDmlStopping, 0u, __ATOMIC_SEQ_CST);
}

void quiesce_pipe_bpp_dml_worker(bool freeCall) {
	__atomic_store_n(&gPipeDmlStopping, 1u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&gPipeDmlPendingMask, 0u, __ATOMIC_RELEASE);
	thread_call_t call = freeCall
	    ? __atomic_exchange_n(&gPipeDmlCall, static_cast<thread_call_t>(nullptr), __ATOMIC_ACQ_REL)
	    : __atomic_load_n(&gPipeDmlCall, __ATOMIC_ACQUIRE);
	if (call) {
		(void)thread_call_cancel(call);
		for (uint32_t i = 0u;
		     i < 2000u && __atomic_load_n(&gPipeDmlInFlight, __ATOMIC_ACQUIRE) != 0u;
		     ++i) {
			IOSleep(1);
		}
		if (freeCall && __atomic_load_n(&gPipeDmlInFlight, __ATOMIC_ACQUIRE) == 0u) {
			(void)thread_call_free(call);
		}
	}
}

thread_call_t     gSecPmSyncCall         = nullptr;
volatile uint32_t gSecPmSyncPending      = 0u;
volatile uint32_t gSecPmSyncStopping     = 0u;
volatile uint32_t gSecPmSyncInFlight     = 0u;
volatile uint32_t gSecPmSyncWorkerActive = 0u;

void sec_pm_sync_worker_cb(thread_call_param_t, thread_call_param_t) {
	__atomic_fetch_add(&gSecPmSyncInFlight, 1u, __ATOMIC_SEQ_CST);
	if (__atomic_load_n(&gSecPmSyncStopping, __ATOMIC_SEQ_CST) == 0u &&
	    __atomic_exchange_n(&gSecPmSyncWorkerActive, 1u, __ATOMIC_ACQ_REL) == 0u) {
		for (;;) {
			const uint32_t pending = __atomic_exchange_n(&gSecPmSyncPending, 0u, __ATOMIC_ACQ_REL);
			if (pending == 0u ||
			    __atomic_load_n(&gSecPmSyncStopping, __ATOMIC_SEQ_CST) != 0u ||
			    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
				__atomic_store_n(&gSecPmSyncWorkerActive, 0u, __ATOMIC_SEQ_CST);
				if (__atomic_load_n(&gSecPmSyncPending, __ATOMIC_SEQ_CST) != 0u &&
				    __atomic_load_n(&gSecPmSyncStopping, __ATOMIC_SEQ_CST) == 0u &&
				    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) == 0u &&
				    __atomic_exchange_n(&gSecPmSyncWorkerActive, 1u, __ATOMIC_ACQ_REL) == 0u) {
					continue;
				}
				break;
			}
			if (!garnet_primary_fb_transitions_blocked()) {
				if (IOService *svc = garnet_driver_service_retained()) {
					auto *drv = static_cast<GarnetDriver *>(svc);
					if (!drv->isDriverStopping() && !drv->s3SuspendedOrQuarantined()) {
						garnet_primary_fb_notify_secondary_inactive(drv);
						drv->notePrimaryDisplayActive(!garnet_primary_fb_dpms_blanked());
					}
					svc->release();
				}
			}
		}
	}
	__atomic_fetch_sub(&gSecPmSyncInFlight, 1u, __ATOMIC_RELEASE);
}

void schedule_sec_pm_sync_async() {
	if (__atomic_load_n(&gSecPmSyncStopping, __ATOMIC_SEQ_CST) != 0u ||
	    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u) {
		return;
	}
	__atomic_store_n(&gSecPmSyncPending, 1u, __ATOMIC_RELEASE);
	thread_call_t call = __atomic_load_n(&gSecPmSyncCall, __ATOMIC_ACQUIRE);
	if (!call) {
		thread_call_t created = thread_call_allocate(&sec_pm_sync_worker_cb, nullptr);
		if (created &&
		    !OSCompareAndSwapPtr(nullptr, created,
		                         reinterpret_cast<void *volatile *>(&gSecPmSyncCall))) {
			(void)thread_call_free(created);
		}
		call = __atomic_load_n(&gSecPmSyncCall, __ATOMIC_ACQUIRE);
	}
	if (!call || __atomic_load_n(&gSecPmSyncStopping, __ATOMIC_SEQ_CST) != 0u) return;
	(void)thread_call_enter(call);
}

void resume_sec_pm_sync_worker() {
	__atomic_store_n(&gSecPmSyncStopping, 0u, __ATOMIC_SEQ_CST);
}

void quiesce_sec_pm_sync_worker(bool freeCall) {
	__atomic_store_n(&gSecPmSyncStopping, 1u, __ATOMIC_SEQ_CST);
	__atomic_store_n(&gSecPmSyncPending, 0u, __ATOMIC_RELEASE);
	thread_call_t call = freeCall
	    ? __atomic_exchange_n(&gSecPmSyncCall, static_cast<thread_call_t>(nullptr), __ATOMIC_ACQ_REL)
	    : __atomic_load_n(&gSecPmSyncCall, __ATOMIC_ACQUIRE);
	if (call) {
		(void)thread_call_cancel(call);
		for (uint32_t i = 0u;
		     i < 2000u && __atomic_load_n(&gSecPmSyncInFlight, __ATOMIC_ACQUIRE) != 0u;
		     ++i) {
			IOSleep(1);
		}
		if (freeCall && __atomic_load_n(&gSecPmSyncInFlight, __ATOMIC_ACQUIRE) == 0u) {
			(void)thread_call_free(call);
		}
	}
}
} // namespace

uint8_t dispQueryPipeBppDml(uint32_t dispIdx) {
	if (dispIdx >= 4u) return 4u;
	const uint32_t bpp = __atomic_load_n(&gPipeDmlBpp[dispIdx], __ATOMIC_ACQUIRE);
	return (bpp == 8u) ? 8u : 4u;
}

uint8_t dispQueryPipeSwizzleDml(uint32_t dispIdx) {
	if (dispIdx >= 4u) return 0u;
	const uint32_t sw = __atomic_load_n(&gPipeDmlSw[dispIdx], __ATOMIC_ACQUIRE);
	return (sw == 3u) ? 3u : 0u;
}

bool dispQueryPipeDccDml(uint32_t dispIdx) {
	if (dispIdx >= 4u) return false;
	return __atomic_load_n(&gPipeDmlDcc[dispIdx], __ATOMIC_ACQUIRE) != 0u;
}

uint8_t dispQueryPipeDmlSlotMask(uint32_t dispIdx) {
	if (dispIdx >= 4u) return 0u;
	return static_cast<uint8_t>(__atomic_load_n(&gPipeDmlSlotValidMask[dispIdx], __ATOMIC_ACQUIRE) & 0x3Fu);
}

bool dispPipeBppDmlPending() {
	return (__atomic_load_n(&gPipeDmlPendingMask, __ATOMIC_ACQUIRE) != 0u) ||
	       (__atomic_load_n(&gPipeDmlWorkerActive, __ATOMIC_ACQUIRE) != 0u);
}

bool dispFetchPipeSurfaceDml(uint32_t dispIdx, uint8_t bpp, uint8_t swizzle,
                             PipeSurfaceDmlSnap *out, bool dcc) {
	if (!out || dispIdx >= 4u || (bpp != 4u && bpp != 8u) ||
	    (swizzle != 0u && swizzle != 3u) || (dcc && swizzle != 3u)) {
		return false;
	}
	const PipeDmlCacheSlot &sl = gPipeDmlCache[dispIdx][pipe_dml_surface_slot(bpp, swizzle, dcc)];
	for (uint32_t tries = 0u; tries < 8u; ++tries) {
		const uint32_t s0 = __atomic_load_n(&sl.seq, __ATOMIC_ACQUIRE);
		if ((s0 & 1u) != 0u) continue;
		const PipeSurfaceDmlSnap copy = sl.snap;
		const uint32_t s1 = __atomic_load_n(&sl.seq, __ATOMIC_ACQUIRE);
		if (s0 == s1) {
			if (copy.valid && copy.bpp == bpp && copy.swizzle == swizzle && copy.dcc == dcc) {
				*out = copy;
				return true;
			}
			*out = PipeSurfaceDmlSnap {};
			return false;
		}
	}
	*out = PipeSurfaceDmlSnap {};
	return false;
}

void dispResetPipeBppDml(uint32_t dispIdx) {
	if (dispIdx >= 4u) {
		for (uint32_t i = 0u; i < 4u; ++i) {
			__atomic_add_fetch(&gPipeDmlEpoch[i], 1u, __ATOMIC_ACQ_REL);
			__atomic_store_n(&gPipeDmlBpp[i], 4u, __ATOMIC_RELEASE);
			__atomic_store_n(&gPipeDmlSw[i], 0u, __ATOMIC_RELEASE);
			__atomic_store_n(&gPipeDmlDcc[i], 0u, __ATOMIC_RELEASE);
			__atomic_store_n(&gPipeDmlSlotFailMask[i], 0u, __ATOMIC_RELEASE);
			invalidate_pipe_dml_cache(i);
		}
		__atomic_store_n(&gPipeDmlPendingMask, 0u, __ATOMIC_RELEASE);
		return;
	}
	__atomic_add_fetch(&gPipeDmlEpoch[dispIdx], 1u, __ATOMIC_ACQ_REL);
	__atomic_and_fetch(&gPipeDmlPendingMask, ~(1u << dispIdx), __ATOMIC_ACQ_REL);
	__atomic_store_n(&gPipeDmlBpp[dispIdx], 4u, __ATOMIC_RELEASE);
	__atomic_store_n(&gPipeDmlSw[dispIdx], 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gPipeDmlDcc[dispIdx], 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gPipeDmlSlotFailMask[dispIdx], 0u, __ATOMIC_RELEASE);
	invalidate_pipe_dml_cache(dispIdx);
}

bool dispEnsurePipeBppDml(uint32_t dispIdx, uint8_t targetBpp, uint32_t pitchPixels,
                          uint8_t targetSwizzle, bool targetDcc) {
	if (dispIdx >= 4u || (targetBpp != 4u && targetBpp != 8u) ||
	    (targetSwizzle != 0u && targetSwizzle != 3u) ||
	    (targetDcc && targetSwizzle != 3u)) {
		return false;
	}
	const uint32_t targetSlotBit = pipe_dml_slot_bit(targetBpp, targetSwizzle, targetDcc);
	const bool haveCached =
	    (__atomic_load_n(&gPipeDmlSlotValidMask[dispIdx], __ATOMIC_ACQUIRE) & targetSlotBit) != 0u;
	if (__atomic_load_n(&gPipeDmlBpp[dispIdx], __ATOMIC_ACQUIRE) == targetBpp &&
	    __atomic_load_n(&gPipeDmlSw[dispIdx], __ATOMIC_ACQUIRE) == targetSwizzle &&
	    ((__atomic_load_n(&gPipeDmlDcc[dispIdx], __ATOMIC_ACQUIRE) != 0u) == targetDcc) &&
	    ((targetSwizzle == 0u && targetBpp == 4u) || haveCached)) {
		return true;
	}
	if ((__atomic_load_n(&gPipeDmlSlotFailMask[dispIdx], __ATOMIC_ACQUIRE) & targetSlotBit) != 0u) {
		return false;
	}
	if (__atomic_load_n(&gPipeDmlStopping, __ATOMIC_SEQ_CST) != 0u ||
	    __atomic_load_n(&gAutoStopReq, __ATOMIC_ACQUIRE) != 0u ||
	    !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) ||
	    garnet_primary_fb_transitions_blocked() ||
	    displayTransitionBusy()) {
		return false;
	}
	// Never block or take display/SMU locks on WindowServer's submitTransaction thread;
	// queue the DML 2.1 transition asynchronously and fall back cleanly for 1 frame.
	__atomic_store_n(&gPipeDmlReqBpp[dispIdx], static_cast<uint32_t>(targetBpp), __ATOMIC_RELEASE);
	__atomic_store_n(&gPipeDmlReqSw[dispIdx], static_cast<uint32_t>(targetSwizzle), __ATOMIC_RELEASE);
	__atomic_store_n(&gPipeDmlReqDcc[dispIdx], targetDcc ? 1u : 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&gPipeDmlReqPitchPx[dispIdx], pitchPixels, __ATOMIC_RELEASE);
	__atomic_fetch_or(&gPipeDmlPendingMask, (1u << dispIdx), __ATOMIC_ACQ_REL);
	schedule_pipe_bpp_dml_async();
	return false;
}

void autoSecondaryResetStop() {
	ensure_auto_lock();
	__atomic_store_n(&gPipeDmlStopping, 0u, __ATOMIC_SEQ_CST);
	resume_sec_pm_sync_worker();
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		__atomic_store_n(&gAutoStopReq, 0u, __ATOMIC_RELEASE);
		IOLockUnlock(gAutoLock);
	} else {
		__atomic_store_n(&gAutoStopReq, 0u, __ATOMIC_RELEASE);
	}
}

void autoSecondaryShutdown() {
	quiesce_pipe_bpp_dml_worker(/*freeCall=*/true);
	quiesce_sec_pm_sync_worker(/*freeCall=*/true);
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
		gAutoTeardownPending = false;
		gPendingTeardownHpdMask = 0u;
		gPendingForceTeardownHpdMask = 0u;
		gAutoBootProbePending = false;
		gAutoReprobePending = false;
		gAutoCheckLinkPending = false;
		gPendingCheckLinkHpdMask = 0u;
		IOLockUnlock(gAutoLock);
	} else {
		__atomic_store_n(&gAutoStopReq, 1u, __ATOMIC_RELEASE);
	}
	for (uint32_t waited = 0u;
	     waited < 5000u && __atomic_load_n(&gAutoThreadsAlive, __ATOMIC_ACQUIRE) != 0u;
	     ++waited) {
		IOSleep(1);
	}
	if (gAutoLock) {
		IOLockLock(gAutoLock);
		for (uint32_t i = 0u; i < kMaxSecondarySlots; ++i) {
			gActiveSlots[i] = ActiveSecondarySlot {};
		}
		strlcpy(gAutoModeStr, "none", sizeof(gAutoModeStr));
		sync_owned_resource_masks_locked();
		IOLockUnlock(gAutoLock);
	}
	sync_secondary_df_cstate_hold(nullptr);
	GarnetDisplayNub::shutdownAll();
	teardownAllSecondaryPlanes(nullptr);
}

} // namespace rdna4dcn
