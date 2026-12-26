// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_display_pipe.cpp: Unified GarnetDisplayPipe HUBP/CNVC flip programming,
// DMCUB FAMS2 passthrough flips, multi-pipe VBL sampling, VRR pacing state, and
// primary OTG frame-counter liveness queries.

#include "dcn_display_pipe.h"
#include "dcn_display_pipe_pure.h"
#include "dcn_internal.hpp"
#include "dcn_vrr_pure.h"
#include "dcn41_fams2_pure.h"
#include "dcn41_fams2_runtime_pure.h"
#include "dcn41_gamma_hw.hpp"
#include "dcn41_regs.h"
#include "dcn_secondary_plane.h"
#include "GarnetDisplayNub.hpp"
#include "../GarnetDriverInternal.hpp"
#include "GarnetPrimaryFramebuffer.hpp"
#include "../amd/garnet_boot_default_pure.h"
#include "../amd/garnet_display_vm.h"
#include <pexpert/pexpert.h>

namespace rdna4dcn {

namespace {

struct PipeGeom {
	uint32_t w;
	uint32_t h;
	uint32_t pitchPx;
	uint32_t fmt;
	uint32_t sw;
	bool     dcc;
};

struct DispPipeState {
	IOLock *lock { nullptr };
	IOLock *otgUpdateLocks[DCN41_NUM_PIPES] {};
	rdna4vrrpace::PacerState vrrPacer {};
	rdna4vrrpace::PresentPlan lastVrrPlan {};
	bool     vrrPacerRegDirty { false };
	uint32_t vrrPacerAppliedReg { 0u };
};

DispPipeState gPipe {};

volatile uint32_t gDispFams2FaultPending  = 0u;
volatile uint32_t gPipeFmtMismatchLogged  = 0u;
volatile uint32_t gOtgFmtMismatchLogged   = 0u;
volatile uint32_t gDisplayTransitionCount = 0u;
volatile uint32_t gDispVramFlipOwned      = 0u;

constexpr uint32_t kSeg2Cnvc0PixFmt      = 0x0ccfu;
constexpr uint32_t kSeg2Cnvc0FmtCntl     = 0x0cd0u;
constexpr uint32_t kSeg2Cnvc0FcnvBiasR   = 0x0cd1u;
constexpr uint32_t kSeg2Cnvc0FcnvScaleR  = 0x0cd4u;
constexpr uint32_t kSeg2Cnvc0Alpha2Bit   = 0x0cddu;
constexpr uint32_t kSeg2CnvcStride       = 0x016bu;
constexpr uint32_t kOffHubpRetControl    = 0x066du;
constexpr uint32_t kOffVmidSettings0     = 0x0609u;
constexpr uint32_t kHubpRetCbCrMask      = 0x00F00000u; // CROSSBAR_SRC_CB_B[21:20] | CROSSBAR_SRC_CR_R[23:22]
constexpr uint32_t kHubpRetArgbBar       = (2u << 20) | (3u << 22);
constexpr uint32_t kHubpRetAbgrBar       = (3u << 20) | (2u << 22);
constexpr uint32_t kCnvcFmtCntlStandard  = 0x24000100u; // ALPHA_EN=1, CROSSBAR R=0/G=1/B=2, CNVC_BYPASS=0, CNV16=0
constexpr uint32_t kCnvcFcnvScaleOne     = 0x0001F000u; // 1.0 in S1.6.12 FP19
constexpr uint32_t kCnvcAlpha2BitDefault = 0xFFAA5500u;

IOLock *disp_pipe_lock() {
	if (gPipe.lock == nullptr) {
		IOLock *fresh = IOLockAlloc();
		if (fresh != nullptr &&
		    !OSCompareAndSwapPtr(nullptr, fresh, reinterpret_cast<void *volatile *>(&gPipe.lock))) {
			IOLockFree(fresh);
		}
	}
	return gPipe.lock;
}

IOLock *disp_otg_update_lock(uint32_t otg) {
	if (otg >= DCN41_NUM_PIPES) return nullptr;
	if (gPipe.otgUpdateLocks[otg] == nullptr) {
		IOLock *fresh = IOLockAlloc();
		if (fresh != nullptr &&
		    !OSCompareAndSwapPtr(nullptr, fresh,
		                         reinterpret_cast<void *volatile *>(&gPipe.otgUpdateLocks[otg]))) {
			IOLockFree(fresh);
		}
	}
	return gPipe.otgUpdateLocks[otg];
}

uint32_t cnvc_reg(uint32_t baseOff, uint32_t pipe) {
	return gDcn.seg[2] + baseOff + pipe * kSeg2CnvcStride;
}

uint32_t cnvc_pix_fmt_reg(uint32_t pipe) {
	return cnvc_reg(kSeg2Cnvc0PixFmt, pipe);
}

uint32_t resolve_hubps_for_otg(uint32_t otg, uint32_t pipesOut[4]) {
	if (otg >= DCN41_NUM_PIPES) return 0u;
	constexpr uint32_t kSeg2Optc0DataSrcSel = 0x1acbu;
	constexpr uint32_t kSeg2OdmStride       = 0x0010u;
	const uint32_t srcSel = dcn_rreg(&gDcn, gDcn.seg[2] + kSeg2Optc0DataSrcSel + otg * kSeg2OdmStride);
	return resolve_hubps_from_optc_src_sel(otg, srcSel, pipesOut, DCN41_NUM_PIPES);
}

void clear_pending_fams2_fault() {
	if (__atomic_exchange_n(&gDispFams2FaultPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
		garnet_primary_fb_disarm_fams2_for_fault();
	}
}

// Forward active primary HUBP address-only flips to DMCUB FAMS2 v2.1 outside disp_pipe_lock().
bool disp_fams2_passthrough_flip(uint32_t activeOtg, uint64_t targetMc) {
	const uint32_t routeBits = dcn_fams2_flip_route();
	if ((routeBits & 0x80000000u) == 0u) {
		return true;
	}
	const uint8_t routeOtg = static_cast<uint8_t>((routeBits >> 8) & 0xFFu);
	const uint32_t pipeMask = routeBits & 0xFFu;
	if (routeOtg != activeOtg || activeOtg >= 4u || pipeMask != (1u << activeOtg)) {
		RDNA4LOG("disppipe: fams2 route mismatch route=%#x activeOtg=%u", routeBits, activeOtg);
		return false;
	}
	dcn41_dmub_cmd pkt {};
	if (!rdna4fams2::build_graphics_flip(pkt, routeOtg, pipeMask, targetMc, 0ULL, false)) {
		RDNA4LOG("disppipe: fams2 flip packet build failed mc=%#llx", static_cast<unsigned long long>(targetMc));
		return false;
	}
	const int submitRc = dcn_dal_dmub_submit_batch(&pkt, 1u, 5000u, nullptr);
	if (submitRc != DCN41_OK) {
		RDNA4LOG("disppipe: fams2 flip submit failed mc=%#llx rc=%d",
		         static_cast<unsigned long long>(targetMc), submitRc);
		return false;
	}
	return true;
}

void disp_write_vrr_vtotal_locked(uint32_t otg, uint32_t prevReg, uint32_t targetReg) {
	if (!gDcn.armed || otg >= rdna4vrr::kMaxOtgInstances || targetReg == 0u) return;
	rdna4modeset::Hw hw {};
	hw.cookie = &gDcn;
	hw.rdSeg = [](void *c, uint32_t segIdx, uint32_t off) -> uint32_t {
		auto *d = static_cast<DcnState *>(c);
		if (!d || segIdx >= DCN41_NUM_SEGS) return 0xFFFFFFFFu;
		return dcn_rreg(d, d->seg[segIdx] + off);
	};
	hw.wrSeg = [](void *c, uint32_t segIdx, uint32_t off, uint32_t val) -> bool {
		auto *d = static_cast<DcnState *>(c);
		if (!d || segIdx >= DCN41_NUM_SEGS) return false;
		dcn_wreg(d, d->seg[segIdx] + off, val);
		return true;
	};
	hw.delayUs = &dcn_udelay;
	(void)rdna4vrr::updateVrrFixedTargetVTotal(hw, otg, prevReg, targetReg);
}

void disp_restore_vrr_nominal_locked() {
	if (!gPipe.vrrPacer.configured || !gPipe.vrrPacerRegDirty || !gDcn.armed ||
	    !rdna4displaytxn::held()) {
		return;
	}
	const uint32_t nomLines = gPipe.vrrPacer.cfg.nominalVTotal
	                              ? gPipe.vrrPacer.cfg.nominalVTotal
	                              : gPipe.vrrPacer.cfg.vTotalMin;
	const uint32_t nomReg = (nomLines >= 2u)
	                            ? ((nomLines - 1u) & rdna4vrr::kOtgVTotalRegMask)
	                            : 0u;
	if (nomReg != 0u) {
		const uint32_t prevReg = gPipe.vrrPacerAppliedReg ? gPipe.vrrPacerAppliedReg : nomReg;
		gDcn.tag = "vrrrest";
		disp_write_vrr_vtotal_locked(gPipe.vrrPacer.cfg.otg, prevReg, nomReg);
		gPipe.vrrPacerAppliedReg = nomReg;
	}
	gPipe.vrrPacerRegDirty = false;
}

void disp_read_geom_pipe(uint32_t hubp, PipeGeom *geomOut) {
	const uint32_t vpDim    = dcn_rreg(&gDcn, hubp_reg(kOffViewportDim, hubp));
	const uint32_t pitchReg = dcn_rreg(&gDcn, hubp_reg(kOffSurfPitch, hubp));
	const uint32_t surfCfg  = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, hubp));
	const uint32_t cnvcPix  = dcn_rreg(&gDcn, cnvc_pix_fmt_reg(hubp));
	const uint32_t tileCfg  = dcn_rreg(&gDcn, hubp_reg(kOffTilingConfig, hubp));
	const uint32_t surfCtl  = dcn_rreg(&gDcn, hubp_reg(kOffSurfControl, hubp));

	const uint32_t agreedFmt = resolve_pipe_plane_format(surfCfg, cnvcPix);
	if (agreedFmt == 0u && surfCfg != UINT32_MAX && cnvcPix != UINT32_MAX &&
	    (surfCfg & 0x7Fu) != (cnvcPix & 0x17Fu) && hubp < DCN41_NUM_PIPES) {
		const uint32_t bit = 1u << hubp;
		if ((__atomic_fetch_or(&gPipeFmtMismatchLogged, bit, __ATOMIC_RELAXED) & bit) == 0u) {
			RDNA4LOG("disppipe: HUBP%u/CNVC%u format mismatch hubp=%#x cnvc=%#x (fail-closed)",
			         hubp, hubp, surfCfg & 0x7Fu, cnvcPix & 0x17Fu);
		}
	}

	geomOut->w = vpDim & 0xFFFFu;
	geomOut->h = (vpDim >> 16) & 0xFFFFu;
	geomOut->pitchPx = (pitchReg & 0xFFFFu) + 1u;
	geomOut->fmt = agreedFmt;
	geomOut->sw = (tileCfg == UINT32_MAX) ? UINT32_MAX : (tileCfg & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK);
	const uint32_t dccMask = DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK |
	                         DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__SECONDARY_SURFACE_DCC_EN_MASK;
	geomOut->dcc = (surfCtl & dccMask) != 0u;
}

bool program_hubp_pitch_if_needed(uint32_t hubp, uint32_t pitchPx, bool *outChanged) {
	if (pitchPx == 0u || pitchPx > 16384u) return true;
	const uint32_t pitchReg = hubp_reg(kOffSurfPitch, hubp);
	const uint32_t curPitch = dcn_rreg(&gDcn, pitchReg);
	if (curPitch == UINT32_MAX) return false;
	const uint32_t wantPitch = (pitchPx - 1u) & 0x3FFFu;
	if ((curPitch & 0x3FFFu) != wantPitch) {
		const uint64_t refBefore = gDcn.allow.refused;
		gDcn.tag = "disppitch";
		dcn_wreg(&gDcn, pitchReg, (curPitch & ~0x3FFFu) | wantPitch);
		if (gDcn.allow.refused != refBefore) return false;
		if (outChanged) *outChanged = true;
	}
	return true;
}

bool pipe_needs_format_update(uint32_t hubp, uint32_t targetCnvcFmt, bool swapRb) {
	if (targetCnvcFmt != 8u && targetCnvcFmt != 10u && targetCnvcFmt != 25u) return false;
	const uint32_t wantHubpFmt = (targetCnvcFmt == 25u) ? 24u : targetCnvcFmt;
	const uint32_t wantBar = swapRb ? kHubpRetAbgrBar : kHubpRetArgbBar;
	const uint32_t surfCfg = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, hubp));
	const uint32_t cnvcPix = dcn_rreg(&gDcn, cnvc_pix_fmt_reg(hubp));
	const uint32_t retCtl  = dcn_rreg(&gDcn, hubp_reg(kOffHubpRetControl, hubp));
	if (surfCfg == UINT32_MAX || cnvcPix == UINT32_MAX || retCtl == UINT32_MAX) return true;
	return ((surfCfg & 0x7Fu) != wantHubpFmt) ||
	       ((cnvcPix & 0x17Fu) != targetCnvcFmt) ||
	       ((retCtl & kHubpRetCbCrMask) != wantBar);
}

// Program HUBP + HUBPRET crossbar + CNVC pixel format + FCNV bias/scale for
// ARGB8888 (8), ARGB/ABGR2101010 (10), or ABGR16161616F (HUBP=24 + crossbar + CNVC=25).
// Caller must hold SURFACE_UPDATE_LOCK or OTG_MASTER_UPDATE_LOCK.
bool program_pipe_pixel_format_locked(uint32_t hubp, uint32_t targetCnvcFmt,
                                      bool swapRb, bool *outFmtChanged) {
	if (targetCnvcFmt == 0u) return true;
	if (targetCnvcFmt != 8u && targetCnvcFmt != 10u && targetCnvcFmt != 25u) return false;
	const uint32_t wantHubpFmt = (targetCnvcFmt == 25u) ? 24u : targetCnvcFmt;
	const uint32_t wantBar = swapRb ? kHubpRetAbgrBar : kHubpRetArgbBar;

	const uint32_t retReg  = hubp_reg(kOffHubpRetControl, hubp);
	const uint32_t cfgReg  = hubp_reg(kOffSurfConfig, hubp);
	const uint32_t pixReg  = cnvc_pix_fmt_reg(hubp);
	const uint32_t ctlReg  = cnvc_reg(kSeg2Cnvc0FmtCntl, hubp);

	const uint32_t curRet = dcn_rreg(&gDcn, retReg);
	const uint32_t curCfg = dcn_rreg(&gDcn, cfgReg);
	const uint32_t curPix = dcn_rreg(&gDcn, pixReg);
	const uint32_t curCtl = dcn_rreg(&gDcn, ctlReg);
	if (curRet == UINT32_MAX || curCfg == UINT32_MAX ||
	    curPix == UINT32_MAX || curCtl == UINT32_MAX) {
		return false;
	}

	const bool changed = ((curCfg & 0x7Fu) != wantHubpFmt) ||
	                     ((curPix & 0x17Fu) != targetCnvcFmt) ||
	                     ((curRet & kHubpRetCbCrMask) != wantBar);
	if (!changed) return true;

	const uint64_t refBefore = gDcn.allow.refused;
	gDcn.tag = "dispfmt";
	dcn_wreg(&gDcn, retReg, (curRet & ~kHubpRetCbCrMask) | wantBar);
	dcn_wreg(&gDcn, cfgReg, (curCfg & ~0x7Fu) | wantHubpFmt);
	dcn_wreg(&gDcn, pixReg, (curPix & ~0x17Fu) | targetCnvcFmt);
	dcn_wreg(&gDcn, ctlReg, kCnvcFmtCntlStandard);
	if (targetCnvcFmt == 10u) {
		dcn_wreg(&gDcn, cnvc_reg(kSeg2Cnvc0Alpha2Bit, hubp), kCnvcAlpha2BitDefault);
	}
	// Match DCN 4.01 dpp35_program_bias_and_scale_fcnv defaults (bias=0, scale=1.0 FP19).
	for (uint32_t ch = 0u; ch < 3u; ++ch) {
		dcn_wreg(&gDcn, cnvc_reg(kSeg2Cnvc0FcnvBiasR + ch, hubp), 0u);
		dcn_wreg(&gDcn, cnvc_reg(kSeg2Cnvc0FcnvScaleR + ch, hubp), kCnvcFcnvScaleOne);
	}
	if (gDcn.allow.refused != refBefore) return false;
	if (outFmtChanged) *outFmtChanged = true;
	return true;
}

uint32_t disp_rd_seg2_cb(void *, uint32_t off) {
	return dcn_rreg(&gDcn, gDcn.seg[2] + off);
}

bool disp_wr_seg2_cb(void *, uint32_t off, uint32_t val) {
	const uint64_t refBefore = gDcn.allow.refused;
	gDcn.tag = "dispdml";
	dcn_wreg(&gDcn, gDcn.seg[2] + off, val);
	return gDcn.allow.refused == refBefore;
}

void disp_delay_us_cb(void *, uint32_t us) {
	IODelay(us);
}

bool pipe_needs_swizzle_update(uint32_t hubp, uint32_t targetSw) {
	const uint32_t tileCfg = dcn_rreg(&gDcn, hubp_reg(kOffTilingConfig, hubp));
	if (tileCfg == UINT32_MAX) return true;
	return (tileCfg & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK) != targetSw;
}

bool pipe_needs_dcc_update(uint32_t hubp, bool targetDcc) {
	const uint32_t surfCtl = dcn_rreg(&gDcn, hubp_reg(kOffSurfControl, hubp));
	if (surfCtl == UINT32_MAX) return true;
	const bool curPri = (surfCtl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK) != 0u;
	const bool curSec = (surfCtl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__SECONDARY_SURFACE_DCC_EN_MASK) != 0u;
	return curSec || (curPri != targetDcc);
}

bool pipe_needs_vmid_update(uint32_t hubp, uint32_t targetVmid) {
	const uint32_t vmidReg = dcn_rreg(&gDcn, hubp_reg(kOffVmidSettings0, hubp));
	if (vmidReg == UINT32_MAX) return true;
	return (vmidReg & DCN41_HUBPREQ_VMID_SETTINGS_0__VMID_MASK) != (targetVmid & 0xFu);
}

bool apply_pipe_dcc_mcache_locked(uint32_t hubp, uint32_t idxInHead,
                                  bool dccEn, const PipeSurfaceDmlSnap *snap) {
	gDcn.tag = "dispdcc";
	if (!dccEn) {
		return dcn41_hubp_set_dcc_mcache(&gDcn.d, hubp, false,
		                                 rdna4dml::kMcacheIdUnassigned,
		                                 rdna4dml::kMcacheIdUnassigned,
		                                 rdna4dml::kMcacheSplitUndefined) == DCN41_OK;
	}
	if (!snap || !snap->valid || !snap->dcc) return false;
	const uint32_t sIdx = (idxInHead < 2u && snap->mcache[idxInHead].valid) ? idxInHead : 0u;
	if (!snap->mcache[sIdx].valid) return false;
	return dcn41_hubp_set_dcc_mcache(&gDcn.d, hubp, true,
	                                 snap->mcache[sIdx].mcacheIdFirst,
	                                 snap->mcache[sIdx].mcacheIdSecond,
	                                 snap->mcache[sIdx].splitLocation) == DCN41_OK;
}

bool apply_pipe_dml_snap_locked(uint32_t hubp, uint32_t idxInHead, const PipeSurfaceDmlSnap &snap) {
	if (!snap.valid) return false;
	const uint32_t sIdx = (idxInHead < 2u && snap.hubpRegs[idxInHead].valid) ? idxInHead : 0u;
	if (!snap.hubpRegs[sIdx].valid) return false;
	rdna4det::Hw hw {};
	hw.cookie  = nullptr;
	hw.rdSeg2  = disp_rd_seg2_cb;
	hw.wrSeg2  = disp_wr_seg2_cb;
	hw.delayUs = disp_delay_us_cb;
	const uint32_t hb = hubp * rdna4det::kSeg2HubpStride;
	const uint32_t curHubpRet = disp_rd_seg2_cb(nullptr, rdna4fams2rt::kSeg2HubpRet0Control + hb);
	return rdna4fams2rt::program_hubp_rq_dlg(hw, hubp, curHubpRet, snap.hubpRegs[sIdx]) &&
	       rdna4det::program_hubp_ttu(hw, hubp, snap.ttu[sIdx]);
}

alignas(8) volatile uint64_t gDispVmSysLow  = 0ull;
alignas(8) volatile uint64_t gDispVmSysHigh = 0ull;

bool program_pipe_vm_aperture_locked(uint32_t hubp) {
	const uint64_t sysLow  = __atomic_load_n(&gDispVmSysLow, __ATOMIC_ACQUIRE);
	const uint64_t sysHigh = __atomic_load_n(&gDispVmSysHigh, __ATOMIC_ACQUIRE);
	if (sysHigh <= sysLow) return false;
	rdna4det::Hw hw {};
	hw.cookie  = nullptr;
	hw.rdSeg2  = disp_rd_seg2_cb;
	hw.wrSeg2  = disp_wr_seg2_cb;
	hw.delayUs = disp_delay_us_cb;
	gDcn.tag = "dispvm";
	return rdna4fams2rt::program_hubp_vm_aperture_and_tlb(
	    hw, hubp, sysLow, sysHigh, /*programVmpg=*/false, 0u, nullptr);
}

bool program_single_hubp_flip_atomic(uint32_t hubp, uint64_t targetMc,
                                     uint32_t pitchPx, uint32_t targetCnvcFmt,
                                     bool swapRb, uint32_t targetSw,
                                     bool applySurfaceMode, bool targetDcc,
                                     bool applyDcc, uint32_t targetVmid,
                                     const PipeSurfaceDmlSnap *dmlSnap,
                                     bool *outPitchChanged, bool *outFmtChanged,
                                     bool otgAlreadyLocked) {
	const uint32_t flipReg = hubp_reg(kOffFlipControl, hubp);
	bool lockApplied = false;
	if (!otgAlreadyLocked) {
		const uint32_t flipBefore = dcn_rreg(&gDcn, flipReg);
		lockApplied = (flipBefore != UINT32_MAX) &&
		              ((flipBefore & DCN41_HUBPREQ_DCSURF_FLIP_CONTROL__SURFACE_UPDATE_LOCK_MASK) == 0u);
		if (lockApplied) {
			gDcn.tag = "dispfliplk";
			dcn_wreg(&gDcn, flipReg,
			         flipBefore | DCN41_HUBPREQ_DCSURF_FLIP_CONTROL__SURFACE_UPDATE_LOCK_MASK);
		}
	}
	bool swOk = true;
	if (applySurfaceMode) {
		gDcn.tag = "dispsw";
		swOk = (dcn41_hubp_set_sw_mode(&gDcn.d, hubp, targetSw) == DCN41_OK);
		if (swOk && targetVmid != 0u) {
			swOk = program_pipe_vm_aperture_locked(hubp);
		}
		if (swOk && applyDcc) {
			swOk = apply_pipe_dcc_mcache_locked(hubp, 0u, targetDcc, dmlSnap);
		}
		if (swOk && dmlSnap && dmlSnap->valid) {
			swOk = apply_pipe_dml_snap_locked(hubp, 0u, *dmlSnap);
		}
	}
	bool fmtOk = swOk && program_pipe_pixel_format_locked(hubp, targetCnvcFmt, swapRb, outFmtChanged);
	bool pitchOk = fmtOk && program_hubp_pitch_if_needed(hubp, pitchPx, outPitchChanged);
	gDcn.tag = "dispflip";
	const int flipRc = pitchOk ? dcn41_hubp_program_flip(&gDcn.d, hubp, targetMc, targetVmid, false, false)
	                           : DCN41_E_HW;
	if (lockApplied) {
		const uint32_t flipAfter = dcn_rreg(&gDcn, flipReg);
		if (flipAfter != UINT32_MAX) {
			dcn_wreg(&gDcn, flipReg,
			         flipAfter & ~DCN41_HUBPREQ_DCSURF_FLIP_CONTROL__SURFACE_UPDATE_LOCK_MASK);
		}
	}
	return pitchOk && (flipRc == DCN41_OK);
}

struct VblCache {
	uint64_t atNs;
	uint64_t periodNs;
	uint32_t otg;
	uint32_t hTot;
	uint32_t vTot;
	uint32_t valid;
};

struct VblCacheTable {
	VblCache pipes[DCN41_NUM_PIPES];
	uint32_t primaryOtg;
	uint32_t primaryValid;
};

VblCacheTable gVbl {};
constexpr uint64_t kVblCacheNs = 250ULL * 1000000ULL;

bool vbl_refresh_otg(uint32_t pipeIdx, uint64_t nowNs, uint64_t fallbackPixClkHz) {
	if (pipeIdx >= DCN41_NUM_PIPES) {
		return false;
	}
	VblCache &slot = gVbl.pipes[pipeIdx];
	slot.valid = 0u;
	struct dcn41_dev *hw = &gLr.d;
	bool enabled = false;
	uint32_t actW = 0u;
	uint32_t actH = 0u;
	if (dcn41_otg_get_active_size(hw, pipeIdx, &enabled, &actW, &actH) != DCN41_OK || !enabled) {
		return false;
	}
	uint32_t hTotM1 = 0u;
	uint32_t vTotM1 = 0u;
	if (dcn41_otg_get_totals(hw, pipeIdx, &hTotM1, &vTotM1) != DCN41_OK) {
		return false;
	}
	const uint32_t hTotal = hTotM1 + 1u;
	const uint32_t vTotal = vTotM1 + 1u;

	uint64_t pixClkHz = 0ULL;
	if (!rdna4lr_dp_clock(&gLr, pipeIdx, &pixClkHz)) {
		if (fallbackPixClkHz != 0ULL) {
			pixClkHz = fallbackPixClkHz;
		} else {
			uint32_t ha = 0u, va = 0u, ht = 0u, vt = 0u, hf = 0u, hs = 0u, vf = 0u, vs = 0u;
			uint64_t liveClk = 0ULL;
			if (rdna4lr_live(&gLr, &ha, &va, &ht, &vt, &hf, &hs, &vf, &vs, &liveClk) != 0u &&
			    ht == hTotal && vt == vTotal) {
				pixClkHz = liveClk;
			}
		}
	}
	if (!rdna4lr_raster_matches(&gLr, pipeIdx, actW, actH, hTotal, vTotal)) {
		return false;
	}
	const uint64_t period = rdna4disp::vbl_period_ns(hTotal, vTotal, pixClkHz);
	if (period == 0ULL) {
		return false;
	}
	slot.otg = pipeIdx;
	slot.hTot = hTotal;
	slot.vTot = vTotal;
	slot.periodNs = period;
	slot.atNs = nowNs;
	slot.valid = 1u;
	return true;
}

bool vbl_refresh(uint64_t nowNs) {
	gVbl.primaryValid = 0u;
	struct dcn41_dev *hw = &gLr.d;
	for (uint32_t idx = 0u; idx < DCN41_NUM_PIPES; ++idx) {
		bool enabled = false;
		uint32_t w = 0u;
		uint32_t h = 0u;
		if (dcn41_otg_get_active_size(hw, idx, &enabled, &w, &h) != DCN41_OK) {
			return false;
		}
		if (enabled) {
			if (!vbl_refresh_otg(idx, nowNs, 0ULL)) {
				return false;
			}
			gVbl.primaryOtg = idx;
			gVbl.primaryValid = 1u;
			return true;
		}
	}
	return false;
}

bool vbl_sample_otg_internal(uint32_t pipeIdx,
                             uint64_t fallbackPixClkHz,
                             uint64_t *periodNs,
                             uint64_t *delayNs,
                             uint64_t *nowAbs) {
	if (pipeIdx >= DCN41_NUM_PIPES || !periodNs || !delayNs || !nowAbs || gLr.state != RDNA4LR_READY) {
		return false;
	}
	VblCache &slot = gVbl.pipes[pipeIdx];
	const uint64_t curNs = now_ns();
	const bool stale = !slot.valid || (curNs < slot.atNs) || ((curNs - slot.atNs) > kVblCacheNs);
	if (stale && !vbl_refresh_otg(pipeIdx, curNs, fallbackPixClkHz)) {
		return false;
	}

	uint32_t vbs = 0u;
	uint32_t vbe = 0u;
	uint32_t hPos = 0u;
	uint32_t vPos = 0u;
	const uint64_t sampleAbs = mach_absolute_time();
	if (dcn41_otg_get_scanoutpos(&gLr.d, slot.otg, &vbs, &vbe, &hPos, &vPos) != DCN41_OK) {
		return false;
	}
	uint64_t computedDelay = 0ULL;
	if (!rdna4disp::vbl_delay_ns(vPos, hPos, vbs, slot.hTot, slot.vTot, slot.periodNs, &computedDelay)) {
		slot.valid = 0u;
		return false;
	}
	*periodNs = slot.periodNs;
	*delayNs = computedDelay;
	*nowAbs = sampleAbs;
	return true;
}

} // namespace

void displayTransitionBegin() {
	__atomic_fetch_add(&gDisplayTransitionCount, 1u, __ATOMIC_SEQ_CST);
}

void displayTransitionEnd() {
	__atomic_fetch_sub(&gDisplayTransitionCount, 1u, __ATOMIC_SEQ_CST);
}

bool displayTransitionBusy() {
	return __atomic_load_n(&gDisplayTransitionCount, __ATOMIC_SEQ_CST) != 0u;
}

uint32_t planeFormatForOtg(uint32_t otg) {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || otg >= DCN41_NUM_PIPES) {
		return 0u;
	}
	uint32_t pipes[4] {};
	const uint32_t nPipes = resolve_hubps_for_otg(otg, pipes);
	if (nPipes == 0u) {
		return 0u;
	}
	uint32_t surfCfgs[4] {};
	uint32_t cnvcPixs[4] {};
	for (uint32_t i = 0u; i < nPipes; ++i) {
		surfCfgs[i] = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, pipes[i]));
		cnvcPixs[i] = dcn_rreg(&gDcn, cnvc_pix_fmt_reg(pipes[i]));
	}
	const uint32_t agreedFmt = resolve_otg_plane_format(surfCfgs, cnvcPixs, nPipes);
	if (agreedFmt == 0u) {
		const uint32_t bit = 1u << otg;
		if ((__atomic_fetch_or(&gOtgFmtMismatchLogged, bit, __ATOMIC_RELAXED) & bit) == 0u) {
			RDNA4LOG("disppipe: OTG%u plane format mismatch across %u pipe(s) p0=%u hubp=%#x cnvc=%#x (fail-closed)",
			         otg, nPipes, pipes[0], surfCfgs[0] & 0x7Fu, cnvcPixs[0] & 0x17Fu);
		}
	}
	return agreedFmt;
}

uint32_t primaryPlaneFormat() {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
		return 0u;
	}
	uint32_t otg = garnet_primary_fb_active_otg();
	if (otg >= DCN41_NUM_PIPES) {
		const int lit = lit_otg();
		if (lit < 0 || lit >= static_cast<int>(DCN41_NUM_PIPES)) {
			return 0u;
		}
		otg = static_cast<uint32_t>(lit);
	}
	return planeFormatForOtg(otg);
}

void dispSetVramFlipOwned(bool owned) {
	__atomic_store_n(&gDispVramFlipOwned, owned ? 1u : 0u, __ATOMIC_RELEASE);
}

bool dispSampleOtgFrameCount(uint32_t otg, uint32_t *frameCountOut) {
	if (!frameCountOut || otg >= DCN41_NUM_PIPES) return false;
	*frameCountOut = 0u;
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || gDcn.d.magic != DCN41_DEV_MAGIC) {
		return false;
	}
	bool enabled = false;
	uint32_t actW = 0u, actH = 0u;
	if (dcn41_otg_get_active_size(&gDcn.d, otg, &enabled, &actW, &actH) != DCN41_OK || !enabled) {
		return false;
	}
	uint32_t rawFc = 0u;
	if (dcn41_otg_get_frame_count(&gDcn.d, otg, &rawFc) != DCN41_OK) {
		return false;
	}
	*frameCountOut = rawFc;
	return true;
}

bool dispSamplePrimaryFrameCount(uint32_t *frameCountOut) {
	if (!frameCountOut) return false;
	*frameCountOut = 0u;
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || gDcn.d.magic != DCN41_DEV_MAGIC) {
		return false;
	}
	if (garnet_primary_fb_dpms_blanked() || displayTransitionBusy()) {
		return false;
	}
	uint32_t otg = garnet_primary_fb_active_otg();
	if (otg >= DCN41_NUM_PIPES) {
		const int lit = lit_otg();
		if (lit < 0 || lit >= static_cast<int>(DCN41_NUM_PIPES)) {
			return false;
		}
		otg = static_cast<uint32_t>(lit);
	}
	return dispSampleOtgFrameCount(otg, frameCountOut);
}

bool dispQueryPipeHw(uint32_t dispIdx, DispPipeHwInfo *out) {
	if (!out) return false;
	*out = DispPipeHwInfo {};
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || gDcn.d.magic != DCN41_DEV_MAGIC) {
		return false;
	}

	SecondaryPlaneInfo sec {};
	if (dispIdx != 0u) {
		if (!querySecondaryPlane(dispIdx, &sec) || !sec.active || sec.blanked ||
		    sec.pipe >= DCN41_NUM_PIPES || sec.otg >= DCN41_NUM_PIPES) {
			return false;
		}
	}

	uint64_t fallbackPriMc = 0ull, fallbackPriBytes = 0ull;
	uint32_t fallbackPriPitchPx = 0u;
	if (dispIdx == 0u) {
		uint64_t conOff = 0ull, conLen = 0ull;
		uint32_t conRow = 0u;
		if (rdna4_console_region(&conOff, &conLen, nullptr, nullptr, &conRow) &&
		    gDcn.dev != nullptr && gDcn.dev->vramMcBase != 0ull) {
			fallbackPriMc = gDcn.dev->vramMcBase + conOff;
			fallbackPriBytes = conLen;
			if (conRow >= 4u && (conRow % 4u) == 0u) {
				fallbackPriPitchPx = conRow / 4u;
			}
		}
	}

	IOLock *mtx = disp_pipe_lock();
	if (!mtx) return false;
	IOLockLock(mtx);

	out->scanoutLo = gDcn.d.scanout_lo;
	out->scanoutHi = gDcn.d.scanout_hi;
	if (dispIdx == 0u) {
		out->transitionBusy = rdna4fbprimary::primary_pipe_should_hold_flips(
		    displayTransitionBusy(), garnet_primary_fb_wsaa_deferred());
		uint32_t otg = garnet_primary_fb_active_otg();
		if (otg >= DCN41_NUM_PIPES) {
			const int lit = lit_otg();
			if (lit >= 0 && lit < static_cast<int>(DCN41_NUM_PIPES)) {
				otg = static_cast<uint32_t>(lit);
			}
		}
		if (otg < DCN41_NUM_PIPES) {
			out->otg = otg;
			out->nHubps = resolve_hubps_for_otg(otg, out->hubps);
			if (out->nHubps > 0u) {
				uint32_t totalW = 0u;
				bool okGeom = true;
				PipeGeom g0 {};
				for (uint32_t i = 0u; i < out->nHubps; ++i) {
					PipeGeom gi {};
					disp_read_geom_pipe(out->hubps[i], &gi);
					if (i == 0u) g0 = gi;
					if (gi.w == 0u || gi.h == 0u || gi.fmt == 0u ||
					    gi.h != g0.h || gi.pitchPx != g0.pitchPx || gi.fmt != g0.fmt ||
					    !pipe_geom_swizzle_compatible(gi.sw, g0.sw, gi.dcc, g0.dcc)) {
						okGeom = false;
						break;
					}
					totalW += gi.w;
				}
				if (okGeom) {
					out->width   = totalW;
					out->height  = g0.h;
					out->pitchPx = g0.pitchPx;
					out->fmt     = g0.fmt;
					out->fallbackFmt = (g0.fmt == 25u) ? 10u : g0.fmt;
					out->sw      = g0.sw;
					out->dcc     = g0.dcc;
					(void)dcn41_hubp_read_primary_addr(&gDcn.d, out->hubps[0], &out->currentMc);
					out->fallbackMc      = fallbackPriMc;
					out->fallbackBytes   = fallbackPriBytes;
					out->fallbackPitchPx = fallbackPriPitchPx ? fallbackPriPitchPx : g0.pitchPx;
					out->ready = (out->width != 0u && out->height != 0u && out->fmt != 0u);
				}
			}
		}
	} else {
		out->otg = sec.otg;
		const bool secHasPartner =
		    (sec.partnerPipe < DCN41_NUM_PIPES && sec.partnerPipe != sec.pipe);
		out->nHubps = secHasPartner ? 2u : 1u;
		out->hubps[0] = sec.pipe;
		if (secHasPartner) {
			out->hubps[1] = sec.partnerPipe;
		}
		uint32_t totalW = 0u;
		bool okGeom = true;
		PipeGeom g0 {};
		for (uint32_t i = 0u; i < out->nHubps; ++i) {
			PipeGeom gi {};
			disp_read_geom_pipe(out->hubps[i], &gi);
			if (i == 0u) g0 = gi;
			if (gi.w == 0u || gi.h == 0u || gi.fmt == 0u ||
			    gi.h != g0.h || gi.pitchPx != g0.pitchPx || gi.fmt != g0.fmt ||
			    !pipe_geom_swizzle_compatible(gi.sw, g0.sw, gi.dcc, g0.dcc)) {
				okGeom = false;
				break;
			}
			totalW += gi.w;
		}
		if (okGeom) {
			out->width   = totalW;
			out->height  = g0.h;
			out->pitchPx = g0.pitchPx;
			out->fmt     = g0.fmt;
			out->fallbackFmt = (sec.planeDepth == 1) ? 10u : 8u;
			out->sw      = g0.sw;
			out->dcc     = g0.dcc;
			(void)dcn41_hubp_read_primary_addr(&gDcn.d, out->hubps[0], &out->currentMc);
			out->fallbackMc      = sec.mcA;
			out->fallbackBytes   = sec.frameBytes;
			out->fallbackPitchPx = (sec.pitchBytes >= 4u && (sec.pitchBytes % 4u) == 0u)
			                           ? (sec.pitchBytes / 4u)
			                           : g0.pitchPx;
			out->ready = (out->width != 0u && out->height != 0u && out->fmt != 0u);
		}
	}

	IOLockUnlock(mtx);
	if (out->ready && out->otg < DCN41_NUM_PIPES) {
		bool hdr10On = false;
		if (garnet::dcn::sharedDisplayGammaController().getHdr10Flags(out->otg, &hdr10On, nullptr)) {
			out->hdr10Active = hdr10On;
		}
		const uint8_t curDmlBpp = dispQueryPipeBppDml(dispIdx);
		const uint8_t slotMask  = dispQueryPipeDmlSlotMask(dispIdx);
		out->dmlSlotMask   = slotMask;
		out->fp16DmlReady  = (curDmlBpp == 8u);
		out->tiledDmlReady = (slotMask & (pipe_dml_slot_bit(4u, 3u, false) |
		                                  pipe_dml_slot_bit(8u, 3u, false))) != 0u;
		out->tiledAllowed  = dispTiledScanoutEnabled();
		out->dccDmlReady   = (slotMask & (pipe_dml_slot_bit(4u, 3u, true) |
		                                  pipe_dml_slot_bit(8u, 3u, true))) != 0u;
		out->dccAllowed    = dispDccScanoutEnabled();
		out->vblArmed = (dispIdx == 0u) ? garnet_primary_fb_vbl_armed()
		                                : GarnetDisplayNub::vblArmedForIndex(dispIdx);
	}
	return out->ready;
}

bool dispTiledScanoutEnabled() {
	uint32_t arg = 1u;
	const bool present = PE_parse_boot_argn("garnet-tiled-scanout", &arg, sizeof(arg));
	return garnetboot::on_unless_zero(present, arg);
}

bool dispDccScanoutEnabled() {
	return dispTiledScanoutEnabled() && amdgpu::display_vm_dcc_scanout_enabled();
}

bool dispOtgUpdateLock(uint32_t otg) {
	if (IOLock *mtx = disp_otg_update_lock(otg)) {
		IOLockLock(mtx);
		return true;
	}
	return false;
}

void dispOtgUpdateUnlock(uint32_t otg) {
	if (otg < DCN41_NUM_PIPES) {
		if (IOLock *mtx = __atomic_load_n(&gPipe.otgUpdateLocks[otg], __ATOMIC_ACQUIRE)) {
			IOLockUnlock(mtx);
		}
	}
}

bool dispProgramFlip(uint32_t dispIdx, uint32_t otg, const uint32_t *hubps,
                     uint32_t nHubps, uint64_t targetMc, bool isPrimary,
                     uint32_t pitchPx, bool isRestore,
                     uint32_t targetCnvcFmt, bool swapRb, bool hdr10Fp16,
                     uint32_t targetSwizzle, bool targetDcc, uint32_t targetVmid) {
	if (!hubps || nHubps == 0u || nHubps > 4u || otg >= DCN41_NUM_PIPES || targetMc == 0ull) {
		return false;
	}
	const uint32_t effSw   = isRestore ? 0u : targetSwizzle;
	const bool     effDcc  = isRestore ? false : targetDcc;
	const uint32_t effVmid = isRestore ? 0u : targetVmid;
	if (effSw != 0u && effSw != 3u) {
		return false;
	}
	if (effSw == 3u && !dispTiledScanoutEnabled()) {
		return false;
	}
	if (effDcc) {
		if (effSw != 3u || effVmid != 15u || !dispDccScanoutEnabled()) {
			return false;
		}
	} else if (effVmid != 0u) {
		return false;
	}
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) || gDcn.d.magic != DCN41_DEV_MAGIC) {
		return false;
	}
	// Restore callers (modeset/DPMS) may already hold the calling thread's display lease;
	// only acquire a fast lease when none is held.
	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (!(isRestore && rdna4displaytxn::held()) &&
	    !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (!rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) {
			return false;
		}
		acquiredFast = true;
	}
	auto releaseFastLease = [&]() {
		if (acquiredFast && leaseTok != 0ull) {
			rdna4displaytxn::end(leaseTok);
			leaseTok = 0ull;
			acquiredFast = false;
		}
	};

	// Determine outside disp_pipe_lock() whether HDR10 linear-FP16 OGAM/CSC needs a bank flip.
	const bool wantHdr10Fp16 = (!isRestore && hdr10Fp16);
	bool curHdr10Fp16 = false;
	bool curHdr10Active = false;
	(void)garnet::dcn::sharedDisplayGammaController().getHdr10Flags(otg, &curHdr10Active, &curHdr10Fp16);
	const bool hdr10Fp16Transition = (wantHdr10Fp16 && curHdr10Active && !curHdr10Fp16) ||
	                                 (!wantHdr10Fp16 && curHdr10Fp16);
	bool fmtWillChange = false;
	if (targetCnvcFmt != 0u) {
		for (uint32_t i = 0u; i < nHubps; ++i) {
			if (pipe_needs_format_update(hubps[i], targetCnvcFmt, swapRb)) {
				fmtWillChange = true;
				break;
			}
		}
	}
	uint8_t targetBpp = 4u;
	if (isRestore) {
		targetBpp = (targetCnvcFmt == 25u) ? 8u : 4u;
	} else if (targetCnvcFmt != 0u) {
		targetBpp = pipe_bpp_from_cnvc_fmt(targetCnvcFmt);
	} else {
		const uint32_t surfCfg0 = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, hubps[0]));
		targetBpp = (surfCfg0 != UINT32_MAX) ? pipe_bpp_from_surf_cfg(surfCfg0) : 4u;
	}
	bool bppWillChange = false;
	bool swWillChange = false;
	bool dccWillChange = false;
	bool vmidWillChange = false;
	for (uint32_t i = 0u; i < nHubps; ++i) {
		const uint32_t surfCfg = dcn_rreg(&gDcn, hubp_reg(kOffSurfConfig, hubps[i]));
		if (surfCfg == UINT32_MAX || pipe_bpp_from_surf_cfg(surfCfg) != targetBpp) {
			bppWillChange = true;
		}
		if (pipe_needs_swizzle_update(hubps[i], effSw))   swWillChange = true;
		if (pipe_needs_dcc_update(hubps[i], effDcc))      dccWillChange = true;
		if (pipe_needs_vmid_update(hubps[i], effVmid))    vmidWillChange = true;
	}
	const bool surfaceModeWillChange = swWillChange || dccWillChange || vmidWillChange;
	const bool dmlSnapNeeded = pipe_flip_needs_dml_snap(
	    swWillChange, dccWillChange, vmidWillChange, bppWillChange, isRestore);
	const bool dccMcacheNeeded = pipe_flip_needs_dcc_mcache_update(
	    dccWillChange, effDcc, bppWillChange, isRestore);
	PipeSurfaceDmlSnap dmlSnap {};
	if (dmlSnapNeeded) {
		const bool haveSnap = dispFetchPipeSurfaceDml(
		    dispIdx, targetBpp, static_cast<uint8_t>(effSw), &dmlSnap, effDcc);
		if ((effSw == 3u || targetBpp == 8u) && !haveSnap) {
			releaseFastLease();
			return false;
		}
		if (effDcc && (!haveSnap || !dmlSnap.dcc || !dmlSnap.mcache[0].valid ||
		               (nHubps > 1u && !dmlSnap.mcache[1].valid))) {
			releaseFastLease();
			return false;
		}
	}

	// Lock OTG_MASTER_UPDATE_LOCK whenever switching tiling, DCC/mcache, VMID, HDR10 FP16 PQ,
	// format/BPP, or multi-pipe ODM so HUBP and MPCC registers latch atomically on VUPDATE.
	// Keep ScopedOtgUpdateLock strictly outside disp_pipe_lock() and gamma controller locks.
	// For rare hdr10Fp16Transition, lock OTG before setHdr10Fp16Mode() (which acquires gamma
	// locks outside disp_pipe_lock()); for steady-state flips (!hdr10Fp16Transition), acquire
	// disp_pipe_lock() and run read-only tiling validation BEFORE dcn41_otg_lock() and release
	// dcn41_otg_unlock() BEFORE IOLockUnlock(disp_pipe_lock()) to minimize hardware lock hold time.
	const bool useOtgLock = (nHubps > 1u) || fmtWillChange || hdr10Fp16Transition ||
	                        dmlSnapNeeded;
	const bool otgLockMandatory = fmtWillChange || hdr10Fp16Transition ||
	                              surfaceModeWillChange || bppWillChange ||
	                              (nHubps > 1u && !isRestore);
	ScopedOtgUpdateLock otgUpdateLock(otg, useOtgLock);
	bool lockedOtg = false;
	if (hdr10Fp16Transition) {
		lockedOtg = (dcn41_otg_lock(&gDcn.d, otg) == DCN41_OK);
		if (!lockedOtg) {
			otgUpdateLock.release();
			releaseFastLease();
			return false;
		}
		const dcn41_gamma_status_t gs =
		    garnet::dcn::sharedDisplayGammaController().setHdr10Fp16Mode(
		        hubps, nHubps, wantHdr10Fp16, DCN41_HDR_GAMUT_P3_TO_BT2020);
		if (wantHdr10Fp16 && gs != DCN41_GAMMA_OK) {
			(void)dcn41_otg_unlock(&gDcn.d, otg);
			otgUpdateLock.release();
			releaseFastLease();
			return false;
		}
	}

	IOLock *mtx = disp_pipe_lock();
	if (!mtx) {
		if (lockedOtg) (void)dcn41_otg_unlock(&gDcn.d, otg);
		otgUpdateLock.release();
		releaseFastLease();
		return false;
	}
	IOLockLock(mtx);

	bool ok = false;
	bool pitchChanged = false;
	bool fmtChanged = false;
	const uint32_t prevOwned = __atomic_load_n(&gDispVramFlipOwned, __ATOMIC_ACQUIRE);
	bool setOwnedHere = false;
	do {
		if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) break;
		if (!isRestore && isPrimary &&
		    rdna4fbprimary::primary_pipe_should_hold_flips(
		        displayTransitionBusy(), garnet_primary_fb_wsaa_deferred())) break;
		bool tileOk = true;
		for (uint32_t i = 0u; i < nHubps; ++i) {
			if (dcn41_hubp_require_supported_tiling(&gDcn.d, hubps[i]) != DCN41_OK) {
				tileOk = false;
				break;
			}
		}
		if (!tileOk) break;
		if (useOtgLock && !lockedOtg) {
			lockedOtg = (dcn41_otg_lock(&gDcn.d, otg) == DCN41_OK);
			// Fail closed on multi-pipe ODM and structural transitions: never split-write
			// HUBP2/HUBP3 unlocked across VUPDATE.
			if (!lockedOtg && otgLockMandatory) break;
		}
		if (isPrimary && dispIdx == 0u) {
			if (isRestore) {
				__atomic_store_n(&gDispVramFlipOwned, 0u, __ATOMIC_RELEASE);
			} else {
				__atomic_store_n(&gDispVramFlipOwned, 1u, __ATOMIC_RELEASE);
				setOwnedHere = true;
			}
		}
		if (nHubps == 1u) {
			ok = program_single_hubp_flip_atomic(
			    hubps[0], targetMc, pitchPx, targetCnvcFmt, swapRb,
			    effSw, dmlSnapNeeded, effDcc,
			    dccMcacheNeeded, effVmid,
			    dmlSnap.valid ? &dmlSnap : nullptr,
			    &pitchChanged, &fmtChanged, lockedOtg);
		} else {
			ok = true;
			for (uint32_t i = 0u; i < nHubps; ++i) {
				if (dmlSnapNeeded) {
					gDcn.tag = "dispsw";
					if (dcn41_hubp_set_sw_mode(&gDcn.d, hubps[i], effSw) != DCN41_OK) {
						ok = false;
					}
					if (ok && effVmid != 0u && !program_pipe_vm_aperture_locked(hubps[i])) {
						ok = false;
					}
					if (ok && dccMcacheNeeded &&
					    !apply_pipe_dcc_mcache_locked(hubps[i], i, effDcc, dmlSnap.valid ? &dmlSnap : nullptr)) {
						ok = false;
					}
					if (ok && dmlSnap.valid && !apply_pipe_dml_snap_locked(hubps[i], i, dmlSnap)) {
						ok = false;
					}
				}
				if (ok && !program_pipe_pixel_format_locked(hubps[i], targetCnvcFmt, swapRb, &fmtChanged)) {
					ok = false;
				}
				if (ok && !program_hubp_pitch_if_needed(hubps[i], pitchPx, &pitchChanged)) {
					ok = false;
				}
				if (ok && dcn41_hubp_program_flip(&gDcn.d, hubps[i], targetMc, effVmid, false, false) != DCN41_OK) {
					ok = false;
				}
			}
		}
	} while (false);
	if (!ok && setOwnedHere) {
		__atomic_store_n(&gDispVramFlipOwned, prevOwned, __ATOMIC_RELEASE);
	}
	if (!ok && hdr10Fp16Transition) {
		// The plane still scans the old format. Put its PQ curve back before the OTG lock drops, so
		// the pair latches together.
		IOLockUnlock(mtx);
		(void)garnet::dcn::sharedDisplayGammaController().setHdr10Fp16Mode(
		    hubps, nHubps, !wantHdr10Fp16, DCN41_HDR_GAMUT_P3_TO_BT2020);
		IOLockLock(mtx);
	}
	if (lockedOtg) {
		(void)dcn41_otg_unlock(&gDcn.d, otg);
		lockedOtg = false;
	}

	IOLockUnlock(mtx);
	otgUpdateLock.release();

	bool fams2Disarm = false;
	if (!isRestore && ok && isPrimary && dispIdx == 0u) {
		if ((pitchChanged || fmtChanged || surfaceModeWillChange || effSw != 0u || effDcc) &&
		    dcn_fams2_flip_route() != 0u) {
			// Primary pitch, BPP/format, tiling, or Inline DCC diverged from linear FAMS2 parameters; disarm outside locks.
			fams2Disarm = true;
		} else if (nHubps == 1u && effSw == 0u && !effDcc) {
			fams2Disarm = !disp_fams2_passthrough_flip(otg, targetMc);
		}
	}
	const bool healedVbl = ok && recoverVupdateAckUnderTxn(otg, false);
	releaseFastLease();
	if (healedVbl) {
		dispatchHealedVblMask(rdna4vbl::otg_bit(otg));
	}
	if (!isRestore && ok && effDcc && dccWillChange && dispIdx < 4u) {
		static volatile uint32_t gDccFlipLogMask = 0u;
		if ((__atomic_fetch_or(&gDccFlipLogMask, (1u << dispIdx), __ATOMIC_ACQ_REL) & (1u << dispIdx)) == 0u) {
			RDNA4LOG("disp-pipe: disp=%u OTG%u HUBP%u switched to GFX12 Inline DCC VMID=%u scanout (va=%#llx pitch=%u mcache=%u/%u@%u)",
			         dispIdx, otg, hubps[0], effVmid, static_cast<unsigned long long>(targetMc), pitchPx,
			         dmlSnap.mcache[0].mcacheIdFirst, dmlSnap.mcache[0].mcacheIdSecond,
			         dmlSnap.mcache[0].splitLocation);
		}
	} else if (!isRestore && ok && swWillChange && effSw == 3u && !effDcc && dispIdx < 4u) {
		static volatile uint32_t gTiledFlipLogMask = 0u;
		if ((__atomic_fetch_or(&gTiledFlipLogMask, (1u << dispIdx), __ATOMIC_ACQ_REL) & (1u << dispIdx)) == 0u) {
			RDNA4LOG("disp-pipe: disp=%u OTG%u HUBP%u switched to SW_64KB_2D tiled scanout (mc=%#llx pitch=%u)",
			         dispIdx, otg, hubps[0], static_cast<unsigned long long>(targetMc), pitchPx);
		}
	}
	if (!isRestore && ok && bppWillChange && targetBpp == 8u && dispIdx < 4u) {
		static volatile uint32_t gFp16FlipLogMask = 0u;
		if ((__atomic_fetch_or(&gFp16FlipLogMask, (1u << dispIdx), __ATOMIC_ACQ_REL) & (1u << dispIdx)) == 0u) {
			RDNA4LOG("disp-pipe: disp=%u OTG%u HUBP%u switched to 8-BPP FP16 scanout (sw=%u dcc=%u swathH=%u dstYPref=%#x)",
			         dispIdx, otg, hubps[0], effSw, effDcc ? 1u : 0u,
			         dmlSnap.valid ? dmlSnap.hubpRegs[0].swathHeight : 0xFFu,
			         dmlSnap.valid ? dmlSnap.hubpRegs[0].dstYPrefetch : 0u);
		}
	}
	if (fams2Disarm) {
		__atomic_store_n(&gDispFams2FaultPending, 1u, __ATOMIC_RELEASE);
		if (!rdna4displaytxn::held()) {
			clear_pending_fams2_fault();
		}
	}
	return ok;
}

bool dispPollFlipStatusMulti(const uint32_t *hubps, uint32_t nHubps, uint64_t expectedMc,
                             bool *outLatched, uint64_t *outEarliestMc,
                             uint64_t *outEarliestMcs, uint32_t *outEarliestCount) {
	if (outLatched) *outLatched = false;
	if (outEarliestMc) *outEarliestMc = 0ull;
	if (outEarliestCount) *outEarliestCount = 0u;
	if (!hubps || nHubps == 0u || nHubps > DCN41_NUM_PIPES ||
	    !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
		return false;
	}
	for (uint32_t i = 0u; i < nHubps; ++i) {
		if (hubps[i] >= DCN41_NUM_PIPES) return false;
	}
	IOLock *mtx = disp_pipe_lock();
	if (!mtx) return false;
	IOLockLock(mtx);

	bool     allOk = true;
	bool     hwPend[DCN41_NUM_PIPES] {};
	uint64_t earliest[DCN41_NUM_PIPES] {};
	for (uint32_t i = 0u; i < nHubps; ++i) {
		hwPend[i] = true;
		earliest[i] = 0ull;
		const int rc = dcn41_hubp_is_flip_pending(&gDcn.d, hubps[i], &hwPend[i], &earliest[i]);
		if (rc != DCN41_OK && rc != DCN41_E_NOREQ) {
			allOk = false;
			break;
		}
	}
	IOLockUnlock(mtx);

	if (!allOk) return false;

	bool allLatched = true;
	uint64_t repEarliest = earliest[0];
	for (uint32_t i = 0u; i < nHubps; ++i) {
		if (outEarliestMcs) outEarliestMcs[i] = earliest[i];
		const bool pipeLatched = (!hwPend[i] && earliest[i] == expectedMc);
		if (!pipeLatched) {
			allLatched = false;
			if (repEarliest == expectedMc && earliest[i] != expectedMc) {
				repEarliest = earliest[i];
			}
		}
	}
	if (outEarliestCount) *outEarliestCount = nHubps;
	if (outEarliestMc) *outEarliestMc = repEarliest;
	if (outLatched) *outLatched = allLatched;
	return true;
}

bool dispPollFlipStatus(uint32_t hubp, uint64_t expectedMc,
                        bool *outLatched, uint64_t *outEarliestMc) {
	return dispPollFlipStatusMulti(&hubp, 1u, expectedMc, outLatched, outEarliestMc);
}

bool dispProgramVmidFlip(uint32_t otg, const uint32_t *hubps, uint32_t nHubps,
                         uint64_t targetAddr, uint32_t vmid) {
	if (!hubps || nHubps == 0u || nHubps > DCN41_NUM_PIPES ||
	    otg >= DCN41_NUM_PIPES || vmid > 15u || targetAddr == 0ull) {
		return false;
	}
	for (uint32_t i = 0u; i < nHubps; ++i) {
		if (hubps[i] >= DCN41_NUM_PIPES) return false;
	}
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;

	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (!rdna4displaytxn::held() && !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (!rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) {
			return false;
		}
		acquiredFast = true;
	}

	IOLock *mtx = disp_pipe_lock();
	if (!mtx) {
		if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
		return false;
	}

	ScopedOtgUpdateLock otgUpdateLock(otg);
	const bool lockedOtg = (dcn41_otg_lock(&gDcn.d, otg) == DCN41_OK);
	IOLockLock(mtx);
	bool ok = __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) != 0u;
	gDcn.tag = "dispvmid";
	for (uint32_t i = 0u; ok && i < nHubps; ++i) {
		if (dcn41_hubp_program_flip(&gDcn.d, hubps[i], targetAddr, vmid, false, false) != DCN41_OK) {
			ok = false;
		}
	}
	IOLockUnlock(mtx);
	if (lockedOtg) {
		(void)dcn41_otg_unlock(&gDcn.d, otg);
	}
	otgUpdateLock.release();
	if (acquiredFast && leaseTok != 0ull) {
		rdna4displaytxn::end(leaseTok);
	}
	return ok;
}

void dispSetVmSystemAperture(uint64_t sysLowAddr, uint64_t sysHighAddr) {
	__atomic_store_n(&gDispVmSysLow, sysLowAddr, __ATOMIC_RELEASE);
	__atomic_store_n(&gDispVmSysHigh, sysHighAddr, __ATOMIC_RELEASE);
}

bool dispProgramDcnVmContext15(uint64_t rootWalkerPa, uint64_t startPfn, uint64_t endPfn,
                               uint32_t depth, uint32_t blockSizeMinus9, bool enable) {
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (!rdna4displaytxn::held() && !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (!rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) {
			return false;
		}
		acquiredFast = true;
	}
	IOLock *mtx = disp_pipe_lock();
	if (!mtx) {
		if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
		return false;
	}
	IOLockLock(mtx);
	bool ok = false;
	if (__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) != 0u) {
		rdna4det::Hw hw {};
		hw.cookie  = nullptr;
		hw.rdSeg2  = disp_rd_seg2_cb;
		hw.wrSeg2  = disp_wr_seg2_cb;
		hw.delayUs = disp_delay_us_cb;
		gDcn.tag = "dcnvmctx15";
		ok = rdna4fams2rt::program_dcn_vm_context15(
		    hw, rootWalkerPa, startPfn, endPfn, depth, blockSizeMinus9, enable);
	}
	IOLockUnlock(mtx);
	if (acquiredFast && leaseTok != 0ull) {
		rdna4displaytxn::end(leaseTok);
	}
	return ok;
}

bool dispProgramHubpVmRegs(const uint32_t *hubps, uint32_t nHubps,
                           uint64_t sysLowAddr, uint64_t sysHighAddr,
                           bool programVmpg, uint8_t bigkFragSize,
                           DispHubpVmSaved *savedOut) {
	if (!hubps || nHubps == 0u || nHubps > DCN41_NUM_PIPES || sysHighAddr <= sysLowAddr) return false;
	for (uint32_t i = 0u; i < nHubps; ++i) {
		if (hubps[i] >= DCN41_NUM_PIPES) return false;
	}
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (!rdna4displaytxn::held() && !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (!rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) return false;
		acquiredFast = true;
	}
	IOLock *mtx = disp_pipe_lock();
	if (!mtx) {
		if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
		return false;
	}
	IOLockLock(mtx);
	bool ok = __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) != 0u;
	rdna4det::Hw hw {};
	hw.cookie  = nullptr;
	hw.rdSeg2  = disp_rd_seg2_cb;
	hw.wrSeg2  = disp_wr_seg2_cb;
	hw.delayUs = disp_delay_us_cb;
	gDcn.tag = "dispvmreg";
	for (uint32_t i = 0u; ok && i < nHubps; ++i) {
		rdna4fams2rt::HubpVmRegsSnapshot snap {};
		ok = rdna4fams2rt::program_hubp_vm_aperture_and_tlb(
		    hw, hubps[i], sysLowAddr, sysHighAddr, programVmpg, bigkFragSize,
		    savedOut ? &snap : nullptr);
		if (savedOut) {
			savedOut[i].valid      = snap.valid;
			savedOut[i].sysAperLow = snap.sysAperLow;
			savedOut[i].sysAperHi  = snap.sysAperHi;
			savedOut[i].l1TlbCntl  = snap.l1TlbCntl;
			savedOut[i].vmpgConfig = snap.vmpgConfig;
		}
	}
	IOLockUnlock(mtx);
	if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
	return ok;
}

bool dispRestoreHubpVmRegs(const uint32_t *hubps, uint32_t nHubps,
                           const DispHubpVmSaved *saved) {
	if (!hubps || !saved || nHubps == 0u || nHubps > DCN41_NUM_PIPES) return false;
	for (uint32_t i = 0u; i < nHubps; ++i) {
		if (hubps[i] >= DCN41_NUM_PIPES) return false;
	}
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (!rdna4displaytxn::held() && !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (!rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) return false;
		acquiredFast = true;
	}
	IOLock *mtx = disp_pipe_lock();
	if (!mtx) {
		if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
		return false;
	}
	IOLockLock(mtx);
	bool ok = __atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE) != 0u;
	rdna4det::Hw hw {};
	hw.cookie  = nullptr;
	hw.rdSeg2  = disp_rd_seg2_cb;
	hw.wrSeg2  = disp_wr_seg2_cb;
	hw.delayUs = disp_delay_us_cb;
	gDcn.tag = "dispvmrst";
	for (uint32_t i = 0u; ok && i < nHubps; ++i) {
		if (!saved[i].valid) continue;
		rdna4fams2rt::HubpVmRegsSnapshot snap {
			true, saved[i].sysAperLow, saved[i].sysAperHi, saved[i].l1TlbCntl, saved[i].vmpgConfig
		};
		ok &= rdna4fams2rt::restore_hubp_vm_regs(hw, hubps[i], snap);
	}
	IOLockUnlock(mtx);
	if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
	return ok;
}

bool dispReadDcnVmFault(uint32_t *outStatus, uint64_t *outAddr, bool clearStatus) {
	if (outStatus) *outStatus = 0u;
	if (outAddr) *outAddr = 0ull;
	if (!__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) return false;
	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (clearStatus && !rdna4displaytxn::held() &&
	    !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) {
			acquiredFast = true;
		} else {
			clearStatus = false;
		}
	}
	IOLock *mtx = disp_pipe_lock();
	if (!mtx) {
		if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
		return false;
	}
	IOLockLock(mtx);
	rdna4det::Hw hw {};
	hw.cookie  = nullptr;
	hw.rdSeg2  = disp_rd_seg2_cb;
	hw.wrSeg2  = clearStatus ? disp_wr_seg2_cb : nullptr;
	hw.delayUs = disp_delay_us_cb;
	gDcn.tag = "dcnvmflt";
	rdna4fams2rt::DcnVmFaultSnapshot snap {};
	const bool ok = rdna4fams2rt::read_dcn_vm_fault_status(hw, &snap, clearStatus);
	IOLockUnlock(mtx);
	if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
	if (ok) {
		if (outStatus) *outStatus = snap.status;
		if (outAddr) *outAddr = snap.addr;
	}
	return ok;
}

bool dispReadHubpUnderflow(uint32_t hubp, uint32_t *outSticky, bool clearSticky) {
	if (outSticky) *outSticky = 0u;
	if (hubp >= DCN41_NUM_PIPES || !__atomic_load_n(&gDcn.armed, __ATOMIC_ACQUIRE)) {
		return false;
	}
	uint64_t leaseTok = 0ull;
	bool acquiredFast = false;
	if (clearSticky && !rdna4displaytxn::held() &&
	    !rdna4displaytxn::covers(rdna4peer::kLeaseLocalFast, 0u)) {
		if (rdna4displaytxn::begin_fast(false, &leaseTok, 0u)) {
			acquiredFast = true;
		} else {
			clearSticky = false;
		}
	}
	constexpr uint32_t kOffHubpCntl = 0x05f4u;
	const uint32_t reg = hubp_reg(kOffHubpCntl, hubp);
	IOLock *mtx = disp_pipe_lock();
	if (!mtx) {
		if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
		return false;
	}
	IOLockLock(mtx);
	const uint32_t val = dcn_rreg(&gDcn, reg);
	if (val != UINT32_MAX && clearSticky && (val & 0x70000000u) != 0u) {
		const uint32_t base = val & ~0xF0000000u;
		gDcn.tag = "dispufclr";
		dcn_wreg(&gDcn, reg, base | 0x80000000u);
		dcn_wreg(&gDcn, reg, base);
	}
	IOLockUnlock(mtx);
	if (acquiredFast && leaseTok != 0ull) rdna4displaytxn::end(leaseTok);
	if (val == UINT32_MAX) return false;
	if (outSticky) *outSticky = val & 0x70000000u;
	return true;
}

bool vblSample(uint64_t *periodNs, uint64_t *delayNs, uint64_t *nowAbs) {
	if (!periodNs || !delayNs || !nowAbs || gLr.state != RDNA4LR_READY) {
		return false;
	}
	const uint64_t curNs = now_ns();
	const bool priStale = !gVbl.primaryValid || gVbl.primaryOtg >= DCN41_NUM_PIPES ||
	                      !gVbl.pipes[gVbl.primaryOtg].valid ||
	                      (curNs < gVbl.pipes[gVbl.primaryOtg].atNs) ||
	                      ((curNs - gVbl.pipes[gVbl.primaryOtg].atNs) > kVblCacheNs);
	if (priStale && !vbl_refresh(curNs)) {
		return false;
	}
	return vbl_sample_otg_internal(gVbl.primaryOtg, 0ULL, periodNs, delayNs, nowAbs);
}

bool vblSampleForOtg(uint32_t otg,
                     uint64_t fallbackPixClkHz,
                     uint64_t *periodNs,
                     uint64_t *delayNs,
                     uint64_t *nowAbs) {
	return vbl_sample_otg_internal(otg, fallbackPixClkHz, periodNs, delayNs, nowAbs);
}

void vblInvalidateOtg(uint32_t otg) {
	if (otg < DCN41_NUM_PIPES) {
		gVbl.pipes[otg].valid = 0u;
		if (gVbl.primaryValid && gVbl.primaryOtg == otg) {
			gVbl.primaryValid = 0u;
		}
	}
}

void vrrPacingConfigure(uint32_t otg,
                        uint32_t minHz,
                        uint32_t maxHz,
                        uint32_t vTotalMin,
                        uint32_t vTotalMax,
                        uint32_t nominalVTotal,
                        uint64_t pixelClockHz,
                        uint64_t hTotal) {
	IOLock *mtx = disp_pipe_lock();
	if (mtx == nullptr) return;
	rdna4vrrpace::PacerConfig cfg {};
	cfg.enabled       = true;
	cfg.otg           = otg;
	cfg.minRefreshHz  = minHz;
	cfg.maxRefreshHz  = maxHz;
	cfg.vTotalMin     = vTotalMin;
	cfg.vTotalMax     = vTotalMax;
	cfg.nominalVTotal = nominalVTotal;
	cfg.pixelClockHz  = pixelClockHz;
	cfg.hTotal        = hTotal;
	IOLockLock(mtx);
	(void)rdna4vrrpace::init(gPipe.vrrPacer, cfg);
	gPipe.lastVrrPlan = rdna4vrrpace::PresentPlan {};
	gPipe.vrrPacerRegDirty = false;
	gPipe.vrrPacerAppliedReg = (vTotalMin >= 2u)
	                               ? ((vTotalMin - 1u) & rdna4vrr::kOtgVTotalRegMask)
	                               : 0u;
	IOLockUnlock(mtx);
}

void vrrPacingDisable() {
	IOLock *mtx = gPipe.lock;
	if (mtx == nullptr) return;
	IOLockLock(mtx);
	disp_restore_vrr_nominal_locked();
	rdna4vrrpace::reset(gPipe.vrrPacer);
	gPipe.lastVrrPlan = rdna4vrrpace::PresentPlan {};
	gPipe.vrrPacerRegDirty = false;
	gPipe.vrrPacerAppliedReg = 0u;
	IOLockUnlock(mtx);
}

void vrrPacingDisableForOtg(uint32_t otg) {
	IOLock *mtx = gPipe.lock;
	if (mtx == nullptr) return;
	IOLockLock(mtx);
	if (gPipe.vrrPacer.configured && gPipe.vrrPacer.cfg.otg == otg) {
		disp_restore_vrr_nominal_locked();
		rdna4vrrpace::reset(gPipe.vrrPacer);
		gPipe.lastVrrPlan = rdna4vrrpace::PresentPlan {};
		gPipe.vrrPacerRegDirty = false;
		gPipe.vrrPacerAppliedReg = 0u;
	}
	IOLockUnlock(mtx);
}

void vrrPacingObserveVbl(uint32_t otg, uint64_t nowNs) {
	IOLock *mtx = gPipe.lock;
	if (mtx == nullptr) return;
	IOLockLock(mtx);
	if (gPipe.vrrPacer.configured && otg == gPipe.vrrPacer.cfg.otg) {
		rdna4vrrpace::observe_vbl(gPipe.vrrPacer, nowNs);
	}
	IOLockUnlock(mtx);
}

} // namespace rdna4dcn
