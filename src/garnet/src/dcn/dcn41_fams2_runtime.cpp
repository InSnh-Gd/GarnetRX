// Kernel runtime glue for DCN 4.01 DML2.1 solve, CRB/DET/WM/TTU, FAMS2 v2.1,
// SubVP phantom-pipe MALL, and cursor MALL.
#include "dcn41_fams2_runtime.h"

#include "GarnetDisplayNub.hpp"
#include "GarnetDriver.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "amd/amdgpu_asic.h"
#include "amd/amdgpu_init.h"
#include "amd/amdgpu_smu.h"
#include "amd/native_disp.h"
#include "amd/rdna4_log.h"
#include "amd/smu_dal.h"
#include "dcn.hpp"
#include "dcn_display_pipe.h"
#include "dcn41_hdmi_auto.h"

#include <IOKit/IOLib.h>
#include <machine/machine_routines.h>
#include <string.h>

namespace rdna4fams2rt {
namespace {

constexpr uint32_t kFams2SubmitTimeoutUs = 500000u;

struct KernelOpsCookie {
	GarnetDriver *driver { nullptr };
	bool          allowUclkPin { false };
};

bool ops_dal_active(void *) { return rdna4dcn::dcn_dal_dmub_active(); }
bool ops_dal_faulted(void *) { return rdna4dcn::dcn_dal_dmub_faulted(); }
uint8_t ops_dal_fams2_ver(void *) { return rdna4dcn::dcn_dal_dmub_fams2_ver(); }

void ops_note_fams2_armed(void *, bool armed) {
	rdna4dcn::dcn_dal_dmub_note_fams2_armed(armed);
}

void ops_publish_flip_route(void *, bool active, uint32_t mainPipe, uint32_t phantomPipe) {
	rdna4dcn::dcn_fams2_set_flip_route(active, mainPipe, phantomPipe);
}

bool ops_submit_dmub_batch(void *, const dcn41_dmub_cmd *cmds, uint32_t count) {
	if (!cmds || count == 0u || !rdna4dcn::dcn_dal_dmub_active()) return false;
	return rdna4dcn::dcn_dal_dmub_submit_batch(cmds, count, kFams2SubmitTimeoutUs) == DCN41_OK;
}

bool ops_pin_uclk_top(void *cookie) {
	const auto *c = static_cast<const KernelOpsCookie *>(cookie);
	if (!c || !c->allowUclkPin || !c->driver) return false;
	amdgpu::SmuSeq smu;
	if (!smu.held) return false;
	auto *dev = c->driver->deviceContext();
	const auto *bringup = c->driver->bringupContext();
	if (!dev || !dev->smuOnline || !bringup || bringup->dev != dev ||
	    !bringup->gfxOffSleepObserved || bringup->smu.sleepPending ||
	    bringup->smu.wakeUnverified || dev->graphicsPowerQuarantined()) {
		return false;
	}
	return amdgpu::smu_pin_uclk_top(*dev) == kIOReturnSuccess;
}

uint32_t software_occupied_pipe_mask() {
	return 0u;
}

bool fill_primary_mode(const KernelArmParams &p, PrimaryModeInput &out) {
	out = {};
	if (!p.output.found || p.timing.width == 0u || p.timing.height == 0u ||
	    p.timing.hBlank == 0u || p.timing.vBlank == 0u || p.timing.pixelClockHz < 1000ull) {
		return false;
	}
	out.hActive = p.timing.width;
	out.hTotal = static_cast<uint32_t>(p.timing.hTotal());
	out.hFront = p.timing.hSyncOffset;
	out.hSync = p.timing.hSyncWidth;
	out.vActive = p.timing.height;
	out.vTotal = static_cast<uint32_t>(p.timing.vTotal());
	out.vFront = p.timing.vSyncOffset;
	out.vSync = p.timing.vSyncWidth;
	out.pixelKHz = static_cast<uint32_t>((p.timing.pixelClockHz + 500ull) / 1000ull);
	out.pitchPixels = p.pitchPixels ? p.pitchPixels : p.timing.width;
	out.hPositive = p.timing.hPositive;
	out.vPositive = p.timing.vPositive;
	out.isDp = p.output.isDp;
	out.isHdmiFrl = !p.output.isDp && p.isHdmiFrl;
	out.odmCombined = p.odmCombined;
	// Populate surface mode from live hardware HUBP registers (never optimistic software
	// atomics that may lead an upcoming dispProgramFlip), and fail closed if a DML surface
	// transition is primed/in-flight so FAMS2 never fights apply_pipe_bpp_dml_sync over CRB.
	uint8_t hwBpp = 4u, hwSw = 0u;
	bool hwDcc = false;
	if (!read_live_hubp_surface_mode(p.hw, p.output.otg, &hwBpp, &hwSw, &hwDcc)) {
		return false;
	}
	const uint8_t swBpp = rdna4dcn::dispQueryPipeBppDml(0u);
	const uint8_t swSw = rdna4dcn::dispQueryPipeSwizzleDml(0u);
	const bool swDcc = (swSw == 3u) && rdna4dcn::dispQueryPipeDccDml(0u);
	if (rdna4dcn::dispPipeBppDmlPending() ||
	    hwBpp != swBpp || hwSw != swSw || hwDcc != swDcc) {
		return false;
	}
	out.srcBytesPerPixel = hwBpp;
	out.swizzleMode = hwSw;
	out.dccEnable = hwDcc;
	out.bpc = p.bpc ? p.bpc : 8u;
	out.cursorEnabled = p.cursor.visible && p.cursor.width > 0u && p.cursor.height > 0u;
	out.cursorWidth = p.cursor.width;
	out.cursorHeight = p.cursor.height;

	if (!p.output.isDp) {
		out.lanes = 0u;
		const bool hdmiDscOk = p.isHdmiFrl && p.dscEnabled && p.dscSlices > 0u && p.dscBppX16 > 0u;
		out.dscEnabled = hdmiDscOk;
		out.dscSlices = hdmiDscOk ? p.dscSlices : 0u;
		out.dscBppX16 = hdmiDscOk ? p.dscBppX16 : 0u;
		out.outputYCbCr420 = !hdmiDscOk && p.outputYCbCr420;
		return true;
	}

	out.dpLinkRateCode = p.activeLinkRate ? p.activeLinkRate : p.dpcd.curLinkBwSet;
	out.lanes = p.dpcd.curLaneCountSet ? p.dpcd.curLaneCountSet : 4u;
	out.dscEnabled = p.dscEnabled;
	if (p.dscEnabled) {
		out.dscSlices = p.dscSlices
		                    ? p.dscSlices
		                    : static_cast<uint8_t>(rdna4modeset::chooseDscSlicesH(p.timing.width, p.dpcd));
		out.dscBppX16 = p.dscBppX16 ? p.dscBppX16 : static_cast<uint16_t>(12u * 16u);
	}
	return true;
}

struct DisplayLeaseGuard {
	GarnetDriver *driver { nullptr };
	uint64_t      token { 0u };
	bool          ok { false };
	DisplayLeaseGuard(GarnetDriver *d, uint64_t ownerId, uint32_t kind, bool allowRide,
	                  bool allowStopFallback = false) : driver(d) {
		if (!driver) return;
		if (allowRide && ((ownerId != 0u && driver->displayGateHeldFor(ownerId)) ||
		                  driver->displayGateHeldFor(0u))) {
			ok = true;
			return;
		}
		if (kind == rdna4peer::kLeaseDisplayStop) {
			ok = driver->displayGateBegin(rdna4peer::kLeaseDisplayStop, 0u, &token);
			return;
		}
		if (ownerId != 0u) {
			ok = driver->displayGateBegin(kind, ownerId, &token);
		}
		if (!ok && allowStopFallback) {
			ok = driver->displayGateBegin(rdna4peer::kLeaseDisplayStop, 0u, &token);
		}
	}
	~DisplayLeaseGuard() {
		if (driver && token != 0u) driver->displayGateEnd(token);
	}
};

// Enumerate all active, committed secondary displays into DML 2.1 extra stream descriptors.
// Fails closed if any secondary head is mid-probe, mid-teardown, blanked, has active VRR,
// has mismatched OTG timing, or cannot be mapped cleanly to its owned hardware OTG.
__attribute__((noinline))
bool collect_secondary_streams(const KernelArmParams &params,
                               rdna4dcn::SecondarySlotLinkInfo &linkInfo,
                               SolveRequest &req,
                               ArmContext &ctx) {
	req.extraStreamCount = 0u;
	ctx.extraStreamCount = 0u;
	if (!rdna4dcn::autoSecondaryScanoutLit()) return false;

	uint32_t secOtgMask = 0u;
	rdna4dcn::autoSecondaryOwnedResourceMasks(nullptr, nullptr, nullptr, &secOtgMask);
	secOtgMask &= rdna4fams2::kPipeMask;
	if (secOtgMask == 0u) return false;

	const uint32_t primaryOtg = params.output.otg;
	uint32_t usedPipes = (1u << primaryOtg);
	if (params.odmCombined && params.partnerPipe < rdna4det::kNumPipes && params.partnerPipe != primaryOtg) {
		usedPipes |= (1u << params.partnerPipe);
	}

	constexpr uint32_t kMaxSecondaryDispIdx = rdna4fams2::kPipeCount - 1u;
	struct SecSwSnap {
		uint32_t otg { kNoPipe };
		uint32_t partnerPipe { kNoPipe };
		uint32_t w { 0u };
		uint32_t h { 0u };
		uint32_t hTotal { 0u };
		uint32_t vTotal { 0u };
		uint32_t pixKHz { 0u };
		uint8_t  bpc { 8u };
		uint8_t  dpRate { 0u };
		uint8_t  dpLanes { 0u };
		uint8_t  dscSlices { 0u };
		uint16_t dscBppX16 { 0u };
		uint16_t pixelEncoding { 0u };
		bool     isDp { false };
		bool     odmCombined { false };
		bool     dscEnabled { false };
	};
	SecSwSnap snaps[kMaxSecondaryDispIdx] {};
	uint32_t snapCount = 0u;
	uint32_t seenOtgMask = 0u;

	// Pass A (strictly outside DisplayLeaseGuard so gAutoLock/gNubLock never nest inside display gate):
	// snapshot software metadata and committed nub geometry for every active secondary slot.
	for (uint32_t dispIdx = 1u; dispIdx <= kMaxSecondaryDispIdx; ++dispIdx) {
		linkInfo = rdna4dcn::SecondarySlotLinkInfo {};
		if (!rdna4dcn::querySecondarySlotLinkInfo(dispIdx, &linkInfo)) continue;
		if (!GarnetDisplayNub::onlineForIndex(dispIdx)) return false;

		uint32_t secOtg = kNoPipe;
		uint64_t secPixHz = 0ull;
		uint32_t secW = 0u, secH = 0u, secHTotal = 0u, secVTotal = 0u;
		if (!GarnetDisplayNub::timingForIndex(dispIdx, &secOtg, &secPixHz) ||
		    !GarnetDisplayNub::displayGeometryForIndex(dispIdx, &secW, &secH, nullptr, &secHTotal, &secVTotal) ||
		    secOtg >= rdna4det::kNumPipes || secPixHz < 1000ull || secW == 0u || secH == 0u) {
			return false;
		}
		if ((secOtgMask & (1u << secOtg)) == 0u || (usedPipes & (1u << secOtg)) != 0u) {
			return false;
		}
		rdna4_agdc_port_state agdc {};
		if (!rdna4dcn::querySecondaryAgdcPortState(dispIdx, &agdc) || !agdc.valid || !agdc.connected) {
			return false;
		}
		if (snapCount >= kMaxSecondaryDispIdx) return false;

		SecSwSnap &sn = snaps[snapCount++];
		sn.otg = secOtg;
		sn.odmCombined = linkInfo.odmCombined;
		sn.partnerPipe = linkInfo.odmCombined ? linkInfo.partnerPipe : kNoPipe;
		sn.w = secW;
		sn.h = secH;
		sn.hTotal = secHTotal;
		sn.vTotal = secVTotal;
		sn.pixKHz = static_cast<uint32_t>((secPixHz + 500ull) / 1000ull);
		sn.isDp = linkInfo.isDp;
		sn.bpc = linkInfo.linkBpc ? linkInfo.linkBpc : (agdc.active_bpc ? agdc.active_bpc : 8u);
		sn.dscEnabled = (agdc.dsc_active != 0u);
		sn.pixelEncoding = agdc.pixel_encoding;
		if (sn.dscEnabled) {
			uint8_t slices = 0u;
			if (agdc.dsc_slice_w > 0u && (secW % agdc.dsc_slice_w) == 0u) {
				const uint32_t s = secW / agdc.dsc_slice_w;
				if (s == 1u || s == 2u || s == 4u || s == 8u) slices = static_cast<uint8_t>(s);
			}
			if (slices == 0u && linkInfo.isDp) {
				slices = static_cast<uint8_t>(rdna4modeset::chooseDscSlicesH(secW, linkInfo.dpcd));
			}
			sn.dscSlices = slices ? slices : 4u;
			sn.dscBppX16 = agdc.dsc_bpp_x16 ? agdc.dsc_bpp_x16 : static_cast<uint16_t>(12u * 16u);
		}
		if (linkInfo.isDp) {
			sn.dpRate = linkInfo.trainedLinkRate
			                ? linkInfo.trainedLinkRate
			                : (agdc.trained_link_rate ? agdc.trained_link_rate
			                                          : linkInfo.dpcd.curLinkBwSet);
			sn.dpLanes = agdc.trained_lanes
			                 ? agdc.trained_lanes
			                 : (linkInfo.dpcd.curLaneCountSet ? linkInfo.dpcd.curLaneCountSet : 4u);
		}
		usedPipes |= (1u << secOtg);
		if (sn.odmCombined) {
			if (sn.partnerPipe >= rdna4det::kNumPipes || (usedPipes & (1u << sn.partnerPipe)) != 0u) {
				return false;
			}
			usedPipes |= (1u << sn.partnerPipe);
		}
		seenOtgMask |= (1u << secOtg);
	}
	if (snapCount == 0u || seenOtgMask != secOtgMask) return false;

	// Pass B (strictly MMIO reads under local display lease, zero gAutoLock/gNubLock nesting):
	// read and verify live committed OTG timing, HUBP surface state, ODM partner, and non-VRR HW state.
	DisplayLeaseGuard snapLease(params.driver, params.ownerId, rdna4peer::kLeaseLocalDisplay,
	                            /*allowRide=*/false);
	if (!snapLease.ok) return false;

	for (uint32_t i = 0u; i < snapCount; ++i) {
		const SecSwSnap &sn = snaps[i];
		if (otg_vrr_hw_active(params.hw, sn.otg)) return false;

		PrimaryModeInput secMode {};
		uint32_t hwPartner = kNoPipe;
		if (!read_live_otg_timing(params.hw, sn.otg, sn.pixKHz, secMode, &hwPartner)) {
			return false;
		}
		if (secMode.hActive != sn.w || secMode.vActive != sn.h) return false;
		if (sn.hTotal != 0u && secMode.hTotal != sn.hTotal) return false;
		if (sn.vTotal != 0u && secMode.vTotal != sn.vTotal) return false;
		if (sn.odmCombined != (hwPartner != kNoPipe)) return false;
		if (hwPartner != kNoPipe && hwPartner != sn.partnerPipe) return false;

		secMode.isDp = sn.isDp;
		secMode.bpc = sn.bpc;
		secMode.dscEnabled = sn.dscEnabled;
		secMode.dscSlices = sn.dscSlices;
		secMode.dscBppX16 = sn.dscBppX16;
		if (sn.isDp) {
			secMode.dpLinkRateCode = sn.dpRate;
			secMode.lanes = sn.dpLanes;
		} else {
			const uint32_t otgCtrl = params.hw.rdSeg2(
				params.hw.cookie, rdna4modeset::kSeg2Otg0Control + sn.otg * rdna4modeset::kSeg2OtgStride);
			if (otgCtrl == UINT32_MAX) return false;
			const uint32_t outMux = (otgCtrl >> 20u) & 0x3u;
			// OTG_OUT_MUX == 2 (HPO) or active DSC / >600 MHz pixel clock identifies HDMI 2.1 FRL.
			secMode.isHdmiFrl = (outMux == 2u) || sn.dscEnabled || (sn.pixKHz > 600000u);
			secMode.lanes = 0u;
			secMode.outputYCbCr420 = !sn.dscEnabled && (sn.pixelEncoding == 0x0008u);
		}

		req.extraModes[i] = secMode;
		ctx.extraStreams[i].otg = sn.otg;
		ctx.extraStreams[i].partnerPipe = hwPartner;
		ctx.extraStreams[i].mode = secMode;
	}
	req.extraStreamCount = snapCount;
	ctx.extraStreamCount = snapCount;
	return true;
}

} // namespace

ArmResult kernel_configure_mode(RuntimeState &state, const KernelArmParams &params) {
	ArmResult res {};
	if (state.underflowLatched) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	// Phase 1 runs heap allocation and soft-float DML2.1 solve strictly outside IRQ and display leases.
	if (!params.driver || !params.output.found || params.output.otg >= rdna4det::kNumPipes ||
	    !params.hw.rdSeg2 || !params.hw.wrSeg2 || ml_at_interrupt_context() ||
	    rdna4displaytxn::held_for(0u)) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	// Only invoke DML2.1 / A3 / FAMS2 / SubVP when DAL DMUB is active; otherwise fall
	// back to legacy 9-seg DET0 untouched.
	const bool dalActive = rdna4dcn::dcn_dal_dmub_active();
	const bool dalFaulted = rdna4dcn::dcn_dal_dmub_faulted();
	if (dalFaulted) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	if (!dalActive) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	const bool disp2Active = rdna4dcn::autoSecondaryIsActive();
	if (!params.det0Allowed) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	const auto *asic = amdgpu::asic_current();
	if (!asic || asic->id == amdgpu::AsicId::Unknown) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	// Heap-allocate request, plan, ArmContext, and secondary link snapshot to stay far
	// below the 1536-byte per-frame kernel stack ceiling.
	struct HeapScratch {
		SolveRequest                    req;
		SolvePlan                       plan;
		ArmContext                      ctx;
		rdna4dcn::SecondarySlotLinkInfo secLink;
	};
	auto *scratch = static_cast<HeapScratch *>(IOMalloc(sizeof(HeapScratch)));
	if (!scratch) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	bzero(scratch, sizeof(*scratch));

	// Phase 1: Gather validated VFCT board + 7-domain PMFW clock snapshot + committed secondary
	// streams (if any) + run soft-float DML2.1 solve strictly outside rdna4_display_txn and SmuSeq.
	scratch->req.asic = asic->id;
	scratch->req.boardValid = params.driver->validatedAtomBoard(&scratch->req.board);
	scratch->req.clocksValid = rdna4dcn::dcn_dal_clock_snapshot(&scratch->req.clocks);
	if (!scratch->req.clocksValid && dalActive) {
		scratch->req.clocksValid = rdna4dcn::dcn_dal_refresh_clock_snapshot(params.driver, &scratch->req.clocks);
	}
	const bool vrrActive = rdna4dcn::vrrAnyPipeActive();
	scratch->req.powerSource = rdna4dml::PowerSource::AC;
	scratch->req.fams2Allowed = params.fams2Allowed && !vrrActive;
	scratch->req.mallAllowed = params.mallAllowed && !vrrActive;
	scratch->req.dalActive = dalActive;
	scratch->req.dalFaulted = dalFaulted;
	scratch->req.dalFams2Ver = rdna4dcn::dcn_dal_dmub_fams2_ver();

	Phase1Fail p1Fail = Phase1Fail::kNone;
	if (!scratch->req.boardValid) {
		p1Fail = Phase1Fail::kNoBoard;
	} else if (!scratch->req.clocksValid) {
		p1Fail = Phase1Fail::kNoClocks;
	} else if (!fill_primary_mode(params, scratch->req.mode)) {
		p1Fail = Phase1Fail::kBadMode;
	} else if (disp2Active && !collect_secondary_streams(params, scratch->secLink, scratch->req, scratch->ctx)) {
		p1Fail = Phase1Fail::kBadStream;
	} else if (!prepare_and_solve(scratch->req, &rdna4dml::solve, scratch->plan, &p1Fail)) {
		if (p1Fail == Phase1Fail::kNone) p1Fail = Phase1Fail::kSolveFailed;
	}
	if (p1Fail != Phase1Fail::kNone) {
		const uint8_t logRate = scratch->req.mode.dpLinkRateCode
		                            ? scratch->req.mode.dpLinkRateCode
		                            : (params.activeLinkRate ? params.activeLinkRate : params.dpcd.curLinkBwSet);
		const uint8_t logLanes = scratch->req.mode.lanes ? scratch->req.mode.lanes : params.dpcd.curLaneCountSet;
		const uint32_t logPitch = scratch->req.mode.pitchPixels ? scratch->req.mode.pitchPixels : params.pitchPixels;
		RDNA4LOG("fams2-rt: phase1 fallback (fail=%u streams=%u disp2=%u board=%u clocks=%u dsc=%u %ux%u@%ukHz rate=0x%02x lanes=%u pitch=%u fams2Ver=0x%02x)",
		         static_cast<unsigned>(p1Fail),
		         1u + scratch->req.extraStreamCount,
		         disp2Active ? 1u : 0u,
		         scratch->req.boardValid ? 1u : 0u,
		         scratch->req.clocksValid ? 1u : 0u,
		         params.dscEnabled ? 1u : 0u,
		         params.timing.width, params.timing.height,
		         static_cast<unsigned>((params.timing.pixelClockHz + 500ull) / 1000ull),
		         static_cast<unsigned>(logRate),
		         static_cast<unsigned>(logLanes),
		         logPitch,
		         static_cast<unsigned>(scratch->req.dalFams2Ver));
		IOFree(scratch, sizeof(HeapScratch));
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	// Phase 2: Acquire a fresh local display lease, re-check sleep/shutdown and secondary/VRR
	// stability under that lease, and program A3 + SubVP + FAMS2 v2.1 atomically.
	// Release DisplayLeaseGuard BEFORE Phase 3 DALSMC so SmuSeq never nests inside a display lease.
	bool needSubvp = false;
	{
		DisplayLeaseGuard lease(params.driver, params.ownerId, rdna4peer::kLeaseLocalDisplay,
		                        /*allowRide=*/false);
		const bool transitionsBlocked = garnet_primary_fb_transitions_blocked();
		const bool dmlSurfacePending = rdna4dcn::dispPipeBppDmlPending();
		const bool disp2LiveNow = rdna4dcn::autoSecondaryIsActive();
		const bool secTopologyChanged = (disp2LiveNow != disp2Active) ||
		                                (disp2Active && !rdna4dcn::autoSecondaryScanoutLit());
		if (!lease.ok || transitionsBlocked || dmlSurfacePending || secTopologyChanged) {
			RDNA4LOG("fams2-rt: phase2 blocked (lease=%u transitionsBlocked=%u dmlPending=%u secChanged=%u)",
			         lease.ok ? 1u : 0u, transitionsBlocked ? 1u : 0u,
			         dmlSurfacePending ? 1u : 0u, secTopologyChanged ? 1u : 0u);
			IOFree(scratch, sizeof(HeapScratch));
			res.outcome = (secTopologyChanged || dmlSurfacePending)
			                  ? ArmOutcome::kLegacyFallback
			                  : ArmOutcome::kFailedClosed;
			return res;
		}

		KernelOpsCookie cookie { params.driver, false };
		RuntimeOps ops {};
		ops.hw = params.hw;
		ops.cookie = &cookie;
		ops.dalActive = ops_dal_active;
		ops.dalFaulted = ops_dal_faulted;
		ops.dalFams2Ver = ops_dal_fams2_ver;
		ops.submitDmubBatch = ops_submit_dmub_batch;
		ops.pinUclkTop = ops_pin_uclk_top;
		ops.noteFams2Armed = ops_note_fams2_armed;
		ops.publishFlipRoute = ops_publish_flip_route;

		ArmContext &ctx = scratch->ctx;
		ctx.ownerId = params.ownerId;
		ctx.modeGeneration = params.modeGeneration;
		ctx.mainPipe = params.output.otg;
		ctx.primaryPartnerPipe = params.odmCombined ? params.partnerPipe : kNoPipe;
		ctx.softwareOccupiedPipeMask = software_occupied_pipe_mask();
		const bool vrrLive = rdna4dcn::vrrAnyPipeActive();
		ctx.det0Allowed = params.det0Allowed;
		ctx.disp2Active = disp2LiveNow;
		ctx.fams2Allowed = params.fams2Allowed && !vrrLive;
		ctx.mallAllowed = params.mallAllowed && !vrrLive;
		ctx.subvpStage = params.subvpStage;
		ctx.mode = scratch->req.mode;
		ctx.requireCommittedOtgTiming = (ctx.extraStreamCount > 0u);

		res = arm_hardware(state, ops, ctx, scratch->plan);
		needSubvp = state.requiresSubvp;
	}

	// Phase 3: Run SMU DALSMC FAMS2/SubVP/CAB handshake outside DisplayLeaseGuard.
	if (res.dalsmcPending) {
		auto *dev = params.driver->deviceContext();
		const auto *bringup = params.driver->bringupContext();
		const bool smuReady = dev && dev->smuOnline && bringup && bringup->dev == dev &&
		                      !bringup->smu.sleepPending && !bringup->smu.wakeUnverified &&
		                      !dev->graphicsPowerQuarantined();
		const kern_return_t dalRc = smuReady
		                                ? amdgpu::smu_dal_arm_fams2_subvp(*dev, res.cabWays)
		                                : kIOReturnNotReady;
		if (dalRc == kIOReturnSuccess) {
			commit_dalsmc_arm(state, res, params.subvpStage, needSubvp);
		} else {
			RDNA4LOG("fams2-rt: phase3 DALSMC arm failed (rc=0x%x cabWays=%u stage=%u); disarming",
			         static_cast<unsigned>(dalRc), static_cast<unsigned>(res.cabWays),
			         static_cast<unsigned>(params.subvpStage));
			(void)kernel_disarm(state, params.driver, params.ownerId, params.hw,
			                    DisarmReason::Modeset, /*pinUclk=*/false);
			res.outcome = ArmOutcome::kFailedClosed;
			res.phantomPipe = kNoPipe;
			res.phantomPipeMask = 0u;
			res.fams2CmdCount = 0u;
			res.cabWays = 0u;
			res.dalsmcPending = false;
		}
	}

	RDNA4LOG("fams2-rt: streams=%u otgMask=0x%x mode=%ux%u@%ukHz dsc=%u stage=%u outcome=%u det=%u compbuf=%u phantom=%d phMask=0x%x cmds=%u cabWays=%u pstate=%u unpinOk=%u",
	         res.streamCount ? res.streamCount : (1u + scratch->req.extraStreamCount),
	         res.activeOtgMask,
	         scratch->req.mode.hActive, scratch->req.mode.vActive, scratch->req.mode.pixelKHz,
	         scratch->req.mode.dscEnabled ? 1u : 0u, static_cast<unsigned>(params.subvpStage),
	         static_cast<unsigned>(res.outcome), res.mainDetSegs, res.compbufSegs,
	         res.phantomPipe == kNoPipe ? -1 : static_cast<int>(res.phantomPipe),
	         res.phantomPipeMask,
	         res.fams2CmdCount, static_cast<unsigned>(res.cabWays),
	         scratch->plan.solved.uclkPstateSupported ? 1u : 0u,
	         state.uclkUnpinAllowed ? 1u : 0u);

	if (amdgpu::garnet_unplug_diag_enabled() && params.driver) {
		const auto *dctx = params.driver->deviceContext();
		const uint32_t alive = (dctx && dctx->rmmio) ? amdgpu::RREG32(*dctx, 0x0de3u) : 0u;
		RDNA4LOG("unplug-diag: fams2-rt streams=%u hw0=(bpp=%u sw=%u dcc=%u) outcome=%u det=%u compbuf=%u 0de3=%#010x",
		         res.streamCount ? res.streamCount : (1u + scratch->req.extraStreamCount),
		         static_cast<unsigned>(scratch->req.mode.srcBytesPerPixel),
		         static_cast<unsigned>(scratch->req.mode.swizzleMode),
		         scratch->req.mode.dccEnable ? 1u : 0u,
		         static_cast<unsigned>(res.outcome), res.mainDetSegs, res.compbufSegs, alive);
	}
	IOFree(scratch, sizeof(HeapScratch));
	return res;
}

DisarmResult kernel_disarm(RuntimeState &state, GarnetDriver *driver, uint64_t ownerId,
                           const rdna4det::Hw &hw, DisarmReason reason, bool pinUclk) {
	DisarmResult out {};
	if (!state.fams2Armed && !state.subvpArmed && !state.mallTouched && !state.dalsmcArmed) {
		if (reason == DisarmReason::Underflow) state.underflowLatched = true;
		return out;
	}

	// Step 1: Pin UCLK before acquiring any display lease so SmuSeq never nests inside rdna4_display_txn.
	if (pinUclk) {
		KernelOpsCookie pinCookie { driver, true };
		out.uclkPinAttempted = true;
		out.uclkPinned = ops_pin_uclk_top(&pinCookie);
	}

	const bool hadDalsmc = state.dalsmcArmed;
	const bool hadCab = state.dalsmcCabWays > 0u;
	bool leaseOk = false;

	// Step 2 & 3: Hold (or ride) a display lease across CW4 FAMS2 disable and phantom/MALL clears.
	{
		const bool isStop = (reason == DisarmReason::DriverStop);
		DisplayLeaseGuard lease(driver, ownerId, rdna4peer::kLeaseLocalDisplay,
		                        /*allowRide=*/true, /*allowStopFallback=*/isStop);
		leaseOk = lease.ok;

		KernelOpsCookie cookie { driver, false };
		RuntimeOps ops {};
		ops.hw = lease.ok ? hw : rdna4det::Hw {};
		ops.cookie = &cookie;
		ops.dalActive = ops_dal_active;
		ops.dalFaulted = ops_dal_faulted;
		ops.dalFams2Ver = ops_dal_fams2_ver;
		ops.submitDmubBatch = lease.ok ? ops_submit_dmub_batch : nullptr;
		ops.pinUclkTop = nullptr;
		ops.noteFams2Armed = ops_note_fams2_armed;
		ops.publishFlipRoute = ops_publish_flip_route;

		const DisarmResult inner = disarm(state, ops, reason, /*smuAwake=*/false);
		out.dmubDisabled = inner.dmubDisabled;
		out.pipesCleared = inner.pipesCleared;
	}

	// Step 4: Reverse DALSMC FAMS2/CAB handshake outside DisplayLeaseGuard.
	if (hadDalsmc && driver) {
		auto *dev = driver->deviceContext();
		const auto *bringup = driver->bringupContext();
		if (dev && dev->smuOnline && bringup && bringup->dev == dev &&
		    !bringup->smu.sleepPending && !bringup->smu.wakeUnverified &&
		    !dev->graphicsPowerQuarantined()) {
			out.dalsmcDisarmed = amdgpu::smu_dal_disarm_fams2_subvp(*dev, hadCab) == kIOReturnSuccess;
		}
	}

	RDNA4LOG("fams2-rt: disarmed (reason=%u lease=%u pin=%u/%u dmub=%u pipes=%u dalsmc=%u underflowLatched=%u)",
	         static_cast<unsigned>(reason), leaseOk ? 1u : 0u,
	         out.uclkPinAttempted ? 1u : 0u, out.uclkPinned ? 1u : 0u,
	         out.dmubDisabled ? 1u : 0u, out.pipesCleared ? 1u : 0u,
	         out.dalsmcDisarmed ? 1u : 0u, state.underflowLatched ? 1u : 0u);
	return out;
}

rdna4pwr::Fams2ModeProof kernel_build_proof(const RuntimeState &state, bool fams2Allowed,
                                            uint64_t liveModeGeneration, bool externalUnderflowLatched) {
	return state.build_proof(fams2Allowed, rdna4dcn::dcn_dal_dmub_active(),
	                         rdna4dcn::dcn_dal_dmub_faulted(), rdna4dcn::dcn_dal_dmub_fams2_ver(),
	                         liveModeGeneration, externalUnderflowLatched);
}

} // namespace rdna4fams2rt
