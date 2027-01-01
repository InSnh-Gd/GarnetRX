// dcn41_det_pure.h: DCN 4.1 21-segment CRB/DET controller (1344 KiB),
// watermark/TTU programming helpers, and OPTC underflow verification helper.
#pragma once

#include <stdint.h>

namespace rdna4det {

// DMU Segment 1 (BASE_IDX 1, default 0x00c0) relative dword offsets for DPPCLK root control.
constexpr uint32_t kSeg1DppClk0DtoParam = 0x0099u; // DPPCLK0..3_DTO_PARAM (stride 1)
constexpr uint32_t kSeg1DppClkCtrl      = 0x00a8u; // DPPCLK_CTRL (bit 3*pipe = DPPCLK<pipe>_EN)
constexpr uint32_t kDppClkDtoUnit       = 0x00ff00ffu;

// DMU Segment 2 (BASE_IDX 2, default 0x34c0) relative dword offsets.
// All DCHUBBUB/HUBP/HUBPREQ offsets (abs 0x397a..0x39e5, 0x3ae1..0x3ae4) fall inside dcn41_allow_ranges.h [0x392f..0x3de1].
constexpr uint32_t kSeg2CompbufCtrl     = 0x04bau; // DCHUBBUB_COMPBUF_CTRL (abs 0x397a)
constexpr uint32_t kSeg2Det0Ctrl        = 0x04bbu; // DCHUBBUB_DET0_CTRL    (abs 0x397b, stride 1)
constexpr uint32_t kSeg2CompbufRsvSpace = 0x04c4u; // COMPBUF_RESERVED_SPACE (abs 0x3984)
constexpr uint32_t kSeg2ArbSatLevel     = 0x04fau; // DCHUBBUB_ARB_SAT_LEVEL (abs 0x39ba)
constexpr uint32_t kSeg2DramStateCntl   = 0x04fcu; // DCHUBBUB_ARB_DRAM_STATE_CNTL (abs 0x39bc)
constexpr uint32_t kDramStateSelfRefreshForceMask    = 0x00000003u; // FORCE_VALUE[0] | FORCE_ENABLE[1]
constexpr uint32_t kDramStateSelfRefreshForceDisable = 0x00000002u; // FORCE_ENABLE=1, FORCE_VALUE=0 (stutter off)
constexpr uint32_t kDramStatePstateForceMask         = 0x00000030u; // PSTATE_CHANGE_FORCE_VALUE[4] | FORCE_ENABLE[5]
constexpr uint32_t kSeg2WmUrgA          = 0x04feu; // DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_A
constexpr uint32_t kSeg2WmUsrA          = 0x04ffu; // DCHUBBUB_ARB_USR_RETRAINING_WATERMARK_A
constexpr uint32_t kSeg2WmTripMemA      = 0x0500u; // DCHUBBUB_ARB_REFCYC_PER_TRIP_TO_MEMORY_A
constexpr uint32_t kSeg2WmMetaTripA     = 0x0501u; // DCHUBBUB_ARB_REFCYC_PER_META_TRIP_A
constexpr uint32_t kSeg2WmSrEnterA      = 0x0502u; // DCHUBBUB_ARB_ALLOW_SR_ENTER_WATERMARK_A (..3 step +2)
constexpr uint32_t kSeg2WmSrExitA       = 0x0503u; // DCHUBBUB_ARB_ALLOW_SR_EXIT_WATERMARK_A  (..3 step +2)
constexpr uint32_t kSeg2WmUclkPstateA   = 0x050au; // DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK_A
constexpr uint32_t kSeg2WmUclkPstate1A  = 0x050bu; // DCHUBBUB_ARB_UCLK_PSTATE_CHANGE_WATERMARK1_A
constexpr uint32_t kSeg2WmFclkPstateA   = 0x050cu; // DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK_A
constexpr uint32_t kSeg2WmFclkPstate1A  = 0x050du; // DCHUBBUB_ARB_FCLK_PSTATE_CHANGE_WATERMARK1_A
constexpr uint32_t kSeg2WmFracNomA      = 0x050eu; // DCHUBBUB_ARB_FRAC_URG_BW_NOM_A
constexpr uint32_t kSeg2WmFracFlipA     = 0x050fu; // DCHUBBUB_ARB_FRAC_URG_BW_FLIP_A
constexpr uint32_t kSeg2WmFracMallA     = 0x0510u; // DCHUBBUB_ARB_FRAC_URG_BW_MALL_A
constexpr uint32_t kSeg2WmUrgB          = 0x0511u; // DCHUBBUB_ARB_DATA_URGENCY_WATERMARK_B (matches set B order)
constexpr uint32_t kSeg2WmChangeCntl    = 0x0524u; // DCHUBBUB_ARB_WATERMARK_CHANGE_CNTL (abs 0x39e4)
constexpr uint32_t kSeg2ArbMallCntl     = 0x0525u; // DCHUBBUB_ARB_MALL_CNTL (abs 0x39e5)
constexpr uint32_t kSeg2GlobalTimerCntl = 0x0527u; // DCHUBBUB_GLOBAL_TIMER_CNTL (abs 0x39e7)
constexpr uint32_t kSeg2CtrlStatus      = 0x053au; // DCHUBBUB_CTRL_STATUS (abs 0x39fa)
constexpr uint32_t kSeg2TimeoutDetect2  = 0x0541u; // DCHUBBUB_TIMEOUT_DETECTION_CTRL2 (abs 0x3a01)
constexpr uint32_t kGlobalTimerEnableBit  = 0x00001000u; // DCHUBBUB_GLOBAL_TIMER_ENABLE [12]
constexpr uint32_t kWmChangeTransientMask = 0x00000120u; // WATERMARK_CHANGE_REQUEST [8] | DONE_STATUS [5]

constexpr uint32_t kSeg2Domain0PgStatus  = 0x0081u; // DOMAIN0_PG_STATUS (abs 0x3541, stride 2)
constexpr uint32_t kSeg2DomainPgStride   = 0x0002u;
constexpr uint32_t kDomainPgPwrStatusMask = 0xC0000000u; // DOMAIN_PGFSM_PWR_STATUS[31:30]: 0=on

constexpr uint32_t kSeg2Hubp0Cntl        = 0x05f4u; // HUBP0_DCHUBP_CNTL
constexpr uint32_t kSeg2Hubp0ClkCntl     = 0x05f5u; // HUBP0_HUBP_CLK_CNTL
constexpr uint32_t kSeg2HubpReq0TtuQosWm = 0x0621u; // HUBPREQ0_DCN_TTU_QOS_WM
constexpr uint32_t kSeg2HubpReq0Ttu0     = 0x0623u; // HUBPREQ0_DCN_SURF0_TTU_CNTL0
constexpr uint32_t kSeg2HubpReq0Ttu1     = 0x0624u; // HUBPREQ0_DCN_SURF0_TTU_CNTL1
constexpr uint32_t kSeg2HubpStride       = 0x00dcu; // HUBPREQ instance stride
constexpr uint32_t kHubpBlankEnBit       = 0x00000001u;
constexpr uint32_t kHubpNoOutstandingBit = 0x00000002u; // HUBP_NO_OUTSTANDING_REQ (bit 1)
constexpr uint32_t kHubpUnderflowShift   = 28u;
constexpr uint32_t kHubpUnderflowMask    = 0x70000000u; // HUBP_UNDERFLOW_STATUS/STICKY [30:28]
constexpr uint32_t kHubpUnderflowClear   = 0x80000000u; // bit 31 HUBP_UNDERFLOW_CLEAR (pulse 1->0)
constexpr uint32_t kHubpClkEnableMask    = 0x00011111u; // All HUBP/HUBPREQ/HUBPRET clock gates

constexpr uint32_t kSeg2Optc0Global     = 0x1acau; // ODM0_OPTC_INPUT_GLOBAL_CONTROL (abs 0x4f8a)
constexpr uint32_t kSeg2Optc0DataSrcSel = 0x1acbu; // ODM0_OPTC_DATA_SOURCE_SELECT (abs 0x4f8b)
constexpr uint32_t kSeg2OdmStride       = 0x0010u; // ODM/OPTC instance stride
constexpr uint32_t kSeg2Otg0Control     = 0x1b43u; // OTG0_OTG_CONTROL (abs 0x5003, stride 0x80)
constexpr uint32_t kSeg2OtgStride       = 0x0080u;
constexpr uint32_t kNumPipes            = 4u;

constexpr uint32_t kDetSizeMask         = 0x0000001Fu; // bits [4:0]
constexpr uint32_t kDetCurShift         = 8u;          // bits [12:8]
constexpr uint32_t kDetCurMask          = 0x00001F00u;
constexpr uint32_t kCompbufIntEnable    = 0x00010000u;
constexpr uint32_t kCompbufCfgErrMask   = 0x80000000u; // DCHUBBUB_COMPBUF_CTRL.CONFIG_ERROR [31]
constexpr uint32_t kCompbufRsvSpaceMask = 0x00000FFFu; // COMPBUF_RESERVED_SPACE_64B [11:0]
constexpr uint32_t kCompbufRsvSpaceDcn401 = 256u;      // dcn401_init_crb: 8192B pixel chunk / 32
constexpr uint32_t kTimeoutPstateStallMask = 0x07FFFFFFu; // DCHUBBUB_TIMEOUT_PSTATE_STALL_THRESHOLD [26:0]
constexpr uint32_t kCtrlStatusRobOverflowClearBit = 0x00000008u; // W1C bit 3; never set during RMW
constexpr uint32_t kCtrlStatusHwDebugShift = 4u;                 // DCHUBBUB_HW_DEBUG [29:4]
constexpr uint32_t kCtrlStatusHwDebugSdpifRateLimitBit = 1u << (kCtrlStatusHwDebugShift + 5u); // bit 5 of HW_DEBUG (reg bit 9)

constexpr uint32_t kOtgActiveMask       = 0x00010001u; // MASTER_EN[0] | CURRENT_MASTER_EN[16]

// ODM0_OPTC_INPUT_GLOBAL_CONTROL fields (NEVER touch bit 0 OPTC_INPUT_SOFT_RESET!)
constexpr uint32_t kOptcSoftResetBit    = 0x00000001u;
constexpr uint32_t kOptcUnderflowMask   = 0x00002400u; // bit 10 OCCURRED_STATUS | bit 13 OCCURRED_CURRENT
constexpr uint32_t kOptcUnderflowClear  = 0x00001000u; // bit 12 OPTC_UNDERFLOW_CLEAR
constexpr uint32_t kOptcWriteClearMask  = 0x80003C00u;

// DCN 4.01 (dcn401_hubbub.h) full hardware CRB budget = 21 x 64 KiB segments (1344 KiB).
// UEFI GOP conservative budget = 13 segments (832 KiB) for single-pipe legacy expand_single_pipe_det0.
constexpr uint32_t kHardwareCrbBudgetSegs = 21u;       // DCN4_01_CRB_SIZE_KB (1344) / 64
constexpr uint32_t kMinDmlDetSegs         = 2u;        // 128 KiB — DCN 4.01 DML2.1 minimum per dml2_core_dcn4_calcs.c
constexpr uint32_t kDisp2DetSegs          = 3u;
constexpr uint32_t kUefiCrbBudgetSegs     = 13u;
constexpr uint32_t kTargetDet0Segs        = 9u;
constexpr uint32_t kDetPollMaxIters       = 2000u;     // legacy 20 ms step count
constexpr uint32_t kDetPollBudgetUs       = 50000u;    // 50 ms (~3 frames @ 60 Hz)

struct Hw {
	void *cookie { nullptr };
	uint32_t (*rdSeg2)(void *cookie, uint32_t seg2Off) { nullptr };
	bool (*wrSeg2)(void *cookie, uint32_t seg2Off, uint32_t val) { nullptr };
	void (*delayUs)(void *cookie, uint32_t us) { nullptr };
	uint32_t (*rdSeg1)(void *cookie, uint32_t seg1Off) { nullptr };
	bool (*wrSeg1)(void *cookie, uint32_t seg1Off, uint32_t val) { nullptr };
	uint32_t (*rdSeg3)(void *cookie, uint32_t seg3Off) { nullptr };
	bool (*wrSeg3)(void *cookie, uint32_t seg3Off, uint32_t val) { nullptr };
};

enum Status : uint32_t {
	kOk = 0u,
	kAlreadyExpanded,
	kSkippedMultiPipe,
	kSkippedBudget,
	kPollTimeout,
	kIoError,
};

struct ExpandResult {
	Status status { kIoError };
	uint32_t compbufCur { 0u };
	uint32_t det0Before { 0u };
	uint32_t det0After { 0u };
};

struct DetDiag {
	uint32_t failedBlock  { 0xFFFFFFFFu }; // 0..3 = DET0..3, 4 = COMPBUF
	bool     growPhase    { false };
	uint32_t targetSegs   { 0u };
	uint32_t rawBefore    { 0u };
	uint32_t rawAfter     { 0u };
	uint32_t otgCtrl      { 0u };
	uint32_t compbufAfter { 0u };
};

inline bool wait_crb_current(const Hw &hw, uint32_t reg, uint32_t wantSegs,
                             uint32_t pollUs = kDetPollBudgetUs) {
	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t v = hw.rdSeg2(hw.cookie, reg);
		if (v == 0xffffffffu) return false;
		if (((v & kDetCurMask) >> kDetCurShift) == wantSegs) return true;
		if (elapsed >= pollUs) return false;
		const uint32_t step = (elapsed < 1000u) ? 10u : 1000u;
		if (hw.delayUs) hw.delayUs(hw.cookie, step);
		elapsed += step;
	}
}

inline bool wait_det_current(const Hw &hw, uint32_t pipe, uint32_t wantSegs) {
	return wait_crb_current(hw, kSeg2Det0Ctrl + pipe, wantSegs);
}

// Safely shrink all inactive DET pipes to 0 and expand DET<activeOtg> to `targetSegs`
// (default 9 = 576 KiB) when ONLY `activeOtg` is lit, following upstream
// dcn401_hubbub.c shrink-before-grow order.
inline ExpandResult expand_single_pipe_det(const Hw &hw, uint32_t activeOtg,
                                           uint32_t targetSegs = kTargetDet0Segs) {
	ExpandResult res {};
	if (!hw.rdSeg2 || !hw.wrSeg2 || activeOtg >= kNumPipes ||
	    targetSegs == 0u || targetSegs > kDetSizeMask) {
		return res;
	}

	// 1. Confirm activeOtg is lit and every other OTG is completely off.
	for (uint32_t p = 0u; p < kNumPipes; ++p) {
		const uint32_t otgp = hw.rdSeg2(hw.cookie, kSeg2Otg0Control + p * kSeg2OtgStride);
		if (otgp == 0xffffffffu) { res.status = kIoError; return res; }
		const bool isLit = (otgp & kOtgActiveMask) != 0u;
		if (p == activeOtg) {
			if (!isLit) { res.status = kSkippedMultiPipe; return res; }
		} else {
			if (isLit) { res.status = kSkippedMultiPipe; return res; }
		}
	}

	// 1b. Resolve the active HUBP/DET pipe feeding activeOtg and refuse if ODM combine is active
	//     (shrinking an ODM partner pipe's DET to 0 would starve a live split-pipe display).
	const uint32_t srcSel = hw.rdSeg2(hw.cookie, kSeg2Optc0DataSrcSel + activeOtg * kSeg2OdmStride);
	if (srcSel == 0xffffffffu) { res.status = kIoError; return res; }
	if ((srcSel & 3u) != 0u) { res.status = kSkippedMultiPipe; return res; }
	uint32_t activePipe = activeOtg;
	if (srcSel != 0u) {
		const uint32_t seg0 = (srcSel >> 16u) & 0x0Fu;
		if (seg0 >= kNumPipes) { res.status = kSkippedMultiPipe; return res; }
		activePipe = seg0;
	}

	// 2. Check CRB budget against max(COMPBUF_SIZE, COMPBUF_SIZE_CURRENT) and DET<activePipe>_SIZE_CURRENT.
	const uint32_t activeDetReg = kSeg2Det0Ctrl + activePipe;
	const uint32_t compRaw = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
	const uint32_t detRaw  = hw.rdSeg2(hw.cookie, activeDetReg);
	if (compRaw == 0xffffffffu || (compRaw & kCompbufCfgErrMask) != 0u || detRaw == 0xffffffffu) {
		res.status = kIoError;
		return res;
	}
	const uint32_t compProg = compRaw & kDetSizeMask;
	const uint32_t compCur = (compRaw & kDetCurMask) >> kDetCurShift;
	res.compbufCur = (compProg > compCur) ? compProg : compCur;
	res.det0Before = (detRaw & kDetCurMask) >> kDetCurShift;
	res.det0After = res.det0Before;
	const bool alreadyAtTarget = (res.det0Before >= targetSegs);
	if (!alreadyAtTarget && (res.compbufCur + targetSegs > kUefiCrbBudgetSegs)) {
		res.status = kSkippedBudget;
		return res;
	}

	// 3. Shrink all inactive pipes to 0 FIRST so total CRB segments never exceed budget
	//    (and reclaim any leaked inactive DET segments even when activePipe is already >= targetSegs).
	bool clearedInactive = false;
	for (uint32_t p = 0u; p < kNumPipes; ++p) {
		if (p == activePipe) continue;
		const uint32_t reg = kSeg2Det0Ctrl + p;
		const uint32_t cur = hw.rdSeg2(hw.cookie, reg);
		if (cur == 0xffffffffu) { res.status = kIoError; return res; }
		if ((cur & kDetSizeMask) != 0u || ((cur & kDetCurMask) >> kDetCurShift) != 0u) {
			if (!hw.wrSeg2(hw.cookie, reg, cur & ~kDetSizeMask)) {
				res.status = kIoError;
				return res;
			}
			if (!wait_det_current(hw, p, 0u)) {
				res.status = kPollTimeout;
				return res;
			}
			clearedInactive = true;
		}
	}

	if (alreadyAtTarget) {
		if (!clearedInactive) {
			res.status = kAlreadyExpanded;
			return res;
		}
		const uint32_t compAfter = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
		if (compAfter == 0xffffffffu || (compAfter & kCompbufCfgErrMask) != 0u) {
			res.status = kIoError;
			return res;
		}
		res.status = kOk;
		return res;
	}

	// 4. Grow DET<activePipe> to targetSegs and wait for hardware DET_SIZE_CURRENT commit.
	const uint32_t nextDet = (detRaw & ~kDetSizeMask) | (targetSegs & kDetSizeMask);
	if (!hw.wrSeg2(hw.cookie, activeDetReg, nextDet)) {
		res.status = kIoError;
		return res;
	}
	if (!wait_det_current(hw, activePipe, targetSegs)) {
		const uint32_t after = hw.rdSeg2(hw.cookie, activeDetReg);
		if (after != 0xffffffffu) res.det0After = (after & kDetCurMask) >> kDetCurShift;
		res.status = kPollTimeout;
		return res;
	}
	const uint32_t compAfter = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
	if (compAfter == 0xffffffffu || (compAfter & kCompbufCfgErrMask) != 0u) {
		res.status = kIoError;
		return res;
	}
	res.det0After = targetSegs;
	res.status = kOk;
	return res;
}

inline ExpandResult expand_single_pipe_det0(const Hw &hw, uint32_t targetSegs = kTargetDet0Segs) {
	return expand_single_pipe_det(hw, 0u, targetSegs);
}

// Zero a blanked & drained pipe's DET segments while its OTG is still ticking so DCHUBBUB
// latches DET<pipe>_SIZE_CURRENT -> 0 on VUPDATE before the secondary OTG is shut down.
// On DCN 4.01, DPPCLK<pipe> is the root clock feeding HUBP<pipe>; when rdSeg1/wrSeg1 are
// supplied, temporarily restore DPPCLK<pipe>_DTO_PARAM + DPPCLK_CTRL bit 3*pipe ahead of
// HUBP_CLK_CNTL and restore both symmetrically on exit.
// Fails closed if HUBP is not both blanked and drained (NO_OUTSTANDING_REQ == 1).
inline Status zero_blanked_pipe_det(const Hw &hw, uint32_t pipe,
                                    uint32_t pollUs = kDetPollBudgetUs * 2u) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || pipe >= kNumPipes) return kIoError;
	const uint32_t reg = kSeg2Det0Ctrl + pipe;
	const uint32_t cur = hw.rdSeg2(hw.cookie, reg);
	if (cur == 0xffffffffu) return kIoError;
	if ((cur & kDetSizeMask) == 0u && ((cur & kDetCurMask) >> kDetCurShift) == 0u) {
		return kOk;
	}

	const uint32_t hb = pipe * kSeg2HubpStride;
	const uint32_t hubpCntl = hw.rdSeg2(hw.cookie, kSeg2Hubp0Cntl + hb);
	if (hubpCntl == 0xffffffffu) return kIoError;
	if ((hubpCntl & kHubpBlankEnBit) == 0u || (hubpCntl & kHubpNoOutstandingBit) == 0u) {
		return kSkippedMultiPipe;
	}

	bool tempDppClocked = false;
	uint32_t dppCtrlBefore = 0u;
	uint32_t dppDtoBefore = 0u;
	if (hw.rdSeg1 && hw.wrSeg1) {
		dppCtrlBefore = hw.rdSeg1(hw.cookie, kSeg1DppClkCtrl);
		dppDtoBefore = hw.rdSeg1(hw.cookie, kSeg1DppClk0DtoParam + pipe);
		if (dppCtrlBefore == 0xffffffffu || dppDtoBefore == 0xffffffffu) return kIoError;
		const uint32_t dppEnBit = 1u << (3u * pipe);
		const bool needDto = (dppDtoBefore & 0xFFFFu) == 0u;
		const bool needEn = (dppCtrlBefore & dppEnBit) == 0u;
		if (needDto || needEn) {
			if (needDto && !hw.wrSeg1(hw.cookie, kSeg1DppClk0DtoParam + pipe, kDppClkDtoUnit)) {
				return kIoError;
			}
			if (needEn && !hw.wrSeg1(hw.cookie, kSeg1DppClkCtrl, dppCtrlBefore | dppEnBit)) {
				if (needDto) (void)hw.wrSeg1(hw.cookie, kSeg1DppClk0DtoParam + pipe, dppDtoBefore);
				return kIoError;
			}
			tempDppClocked = true;
			if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
		}
	}

	auto restoreDppClk = [&]() {
		if (tempDppClocked) {
			(void)hw.wrSeg1(hw.cookie, kSeg1DppClkCtrl, dppCtrlBefore);
			(void)hw.wrSeg1(hw.cookie, kSeg1DppClk0DtoParam + pipe, dppDtoBefore);
		}
	};

	const uint32_t clkReg = kSeg2Hubp0ClkCntl + hb;
	const uint32_t clkBefore = hw.rdSeg2(hw.cookie, clkReg);
	if (clkBefore == 0xffffffffu) {
		restoreDppClk();
		return kIoError;
	}
	const bool tempClocked = (clkBefore & kHubpClkEnableMask) != kHubpClkEnableMask;
	if (tempClocked) {
		if (!hw.wrSeg2(hw.cookie, clkReg, clkBefore | kHubpClkEnableMask)) {
			restoreDppClk();
			return kIoError;
		}
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}

	Status status = kOk;
	if (!hw.wrSeg2(hw.cookie, reg, cur & ~kDetSizeMask)) {
		status = kIoError;
	} else if (!wait_crb_current(hw, reg, 0u, pollUs)) {
		status = kPollTimeout;
	} else {
		const uint32_t compAfter = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
		if (compAfter == 0xffffffffu || (compAfter & kCompbufCfgErrMask) != 0u) {
			status = kIoError;
		}
	}

	if (tempClocked) {
		(void)hw.wrSeg2(hw.cookie, clkReg, clkBefore);
	}
	restoreDppClk();
	return status;
}

// Discover all HUBP/DET pipes driven by live sibling OTGs (otg != excludeOtg),
// including cross-mapped single pipes and 2:1 / 4:1 ODM combine partner pipes
// whose own OTG_CONTROL is disabled. Unreadable OTGs fail safe by marking `otg` active.
template <typename ReadSeg2Fn>
inline uint32_t collect_live_peer_hubp_mask(ReadSeg2Fn &&rdSeg2, uint32_t excludeOtg) {
	uint32_t mask = 0u;
	for (uint32_t otg = 0u; otg < kNumPipes; ++otg) {
		if (otg == excludeOtg) continue;
		const uint32_t ctrl = rdSeg2(kSeg2Otg0Control + otg * kSeg2OtgStride);
		if (ctrl == UINT32_MAX) {
			mask |= (1u << otg);
			continue;
		}
		if ((ctrl & kOtgActiveMask) == 0u) continue;
		const uint32_t srcSel = rdSeg2(kSeg2Optc0DataSrcSel + otg * kSeg2OdmStride);
		if (srcSel == UINT32_MAX || srcSel == 0u) {
			mask |= (1u << otg);
			continue;
		}
		const uint32_t segCountMinus1 = srcSel & 3u;
		bool anyMapped = false;
		for (uint32_t s = 0u; s <= segCountMinus1; ++s) {
			const uint32_t segPipe = (srcSel >> (16u + s * 4u)) & 0xFu;
			if (segPipe < kNumPipes) {
				mask |= (1u << segPipe);
				anyMapped = true;
			}
		}
		if (!anyMapped) {
			mask |= (1u << otg);
		}
	}
	return mask;
}

// Safely zero a single inactive pipe's DET segments (for example, rolling back after a failed
// secondary bringup) after confirming no active OTG or 2:1 ODM combine partner maps that pipe.
inline Status zero_inactive_pipe_det(const Hw &hw, uint32_t pipe,
                                     uint32_t pollUs = kDetPollBudgetUs) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || pipe >= kNumPipes) return kIoError;
	for (uint32_t otg = 0u; otg < kNumPipes; ++otg) {
		const uint32_t otgCtrl = hw.rdSeg2(hw.cookie, kSeg2Otg0Control + otg * kSeg2OtgStride);
		if (otgCtrl == 0xffffffffu) return kIoError;
		if ((otgCtrl & kOtgActiveMask) == 0u) continue;
		const uint32_t srcSel = hw.rdSeg2(hw.cookie, kSeg2Optc0DataSrcSel + otg * kSeg2OdmStride);
		if (srcSel == 0xffffffffu) return kIoError;
		const uint32_t seg0 = (srcSel != 0u) ? ((srcSel >> 16u) & 0x0Fu) : otg;
		if (seg0 == pipe) return kSkippedMultiPipe;
		if ((srcSel & 3u) >= 1u) {
			const uint32_t seg1 = (srcSel >> 20u) & 0x0Fu;
			if (seg1 == pipe) return kSkippedMultiPipe;
		}
	}
	const uint32_t reg = kSeg2Det0Ctrl + pipe;
	const uint32_t cur = hw.rdSeg2(hw.cookie, reg);
	if (cur == 0xffffffffu) return kIoError;
	if ((cur & kDetSizeMask) == 0u && ((cur & kDetCurMask) >> kDetCurShift) == 0u) {
		return kOk;
	}
	if (!hw.wrSeg2(hw.cookie, reg, cur & ~kDetSizeMask)) return kIoError;
	if (!wait_crb_current(hw, reg, 0u, pollUs)) return kPollTimeout;
	const uint32_t compAfter = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
	if (compAfter == 0xffffffffu || (compAfter & kCompbufCfgErrMask) != 0u) return kIoError;
	return kOk;
}

struct CrbPlan {
	Status status { kSkippedBudget };
	uint32_t compbufSegs { 0u };
	uint32_t detSegs[kNumPipes] {};
	bool disp2Preserved { false };
};

// DET and COMPBUF sizes come from the solved mode; pipe counts alone cannot determine them.
inline CrbPlan plan_crb_distribution(uint32_t activePipeMask, uint32_t compbufSegs,
                                     const uint32_t (&modeDetSegs)[kNumPipes], bool disp2Active = false) {
	CrbPlan plan {};
	if (activePipeMask == 0u || activePipeMask >= (1u << kNumPipes) || compbufSegs >= kHardwareCrbBudgetSegs) return plan;
	uint32_t used = compbufSegs;
	for (uint32_t pipe = 0u; pipe < kNumPipes; ++pipe) {
		const bool active = (activePipeMask & (1u << pipe)) != 0u;
		const bool preserve = disp2Active && pipe < 3u;
		const uint32_t target = modeDetSegs[pipe];
		if (target > kHardwareCrbBudgetSegs || active != (target != 0u)) return plan;
		if (preserve && target > kDisp2DetSegs) {
			plan.status = kSkippedMultiPipe;
			return plan;
		}
		plan.detSegs[pipe] = preserve ? kDisp2DetSegs : target;
		used += plan.detSegs[pipe];
	}
	if (used > kHardwareCrbBudgetSegs) return plan;
	plan.compbufSegs = compbufSegs;
	plan.disp2Preserved = disp2Active;
	plan.status = kOk;
	return plan;
}

// Plan a single-pipe full-budget (21-segment = 1344 KiB) CRB distribution for activePipe.
// When targetDetSegs == 0, allocates the remaining budget (21 - compbufSegs) to activePipe.
inline CrbPlan plan_single_pipe_crb(uint32_t activePipe, uint32_t compbufSegs,
                                    uint32_t targetDetSegs = 0u) {
	if (activePipe >= kNumPipes || compbufSegs >= kHardwareCrbBudgetSegs) return CrbPlan {};
	const uint32_t avail = kHardwareCrbBudgetSegs - compbufSegs;
	const uint32_t segs = (targetDetSegs == 0u) ? avail : targetDetSegs;
	if (segs < kMinDmlDetSegs || segs > avail) return CrbPlan {};
	uint32_t dets[kNumPipes] {};
	dets[activePipe] = segs;
	return plan_crb_distribution(1u << activePipe, compbufSegs, dets, false);
}

// Plan a 2-pipe ODM combine CRB distribution strictly inside the 21-segment hardware budget.
// When primaryDetSegs == 0 && partnerDetSegs == 0, splits (21 - compbufSegs) symmetrically.
inline CrbPlan plan_odm_split_crb(uint32_t primaryPipe, uint32_t partnerPipe,
                                  uint32_t compbufSegs,
                                  uint32_t primaryDetSegs = 0u,
                                  uint32_t partnerDetSegs = 0u) {
	if (primaryPipe >= kNumPipes || partnerPipe >= kNumPipes || primaryPipe == partnerPipe ||
	    compbufSegs >= kHardwareCrbBudgetSegs) {
		return CrbPlan {};
	}
	const uint32_t avail = kHardwareCrbBudgetSegs - compbufSegs;
	uint32_t d0 = primaryDetSegs;
	uint32_t d1 = partnerDetSegs;
	if (d0 == 0u && d1 == 0u) {
		const uint32_t half = avail / 2u;
		d0 = half;
		d1 = half;
	} else if (d1 == 0u) {
		d1 = d0;
	} else if (d0 == 0u) {
		d0 = d1;
	}
	if (d0 < kMinDmlDetSegs || d1 < kMinDmlDetSegs || (d0 + d1) > avail) {
		return CrbPlan {};
	}
	uint32_t dets[kNumPipes] {};
	dets[primaryPipe] = d0;
	dets[partnerPipe] = d1;
	return plan_crb_distribution((1u << primaryPipe) | (1u << partnerPipe), compbufSegs, dets, false);
}

// Verify live hardware CRB/DET state can safely host a secondary pipe alongside an active
// primary pipe without starving primary below `primaryMinSegs` or exceeding 21 CRB segments.
inline bool can_coexist_with_secondary(const Hw &hw,
                                       uint32_t primaryPipe,
                                       uint32_t secondaryPipe,
                                       uint32_t secondaryMinSegs = kDisp2DetSegs,
                                       uint32_t primaryMinSegs = kMinDmlDetSegs) {
	if (!hw.rdSeg2 || primaryPipe >= kNumPipes || secondaryPipe >= kNumPipes ||
	    primaryPipe == secondaryPipe || secondaryMinSegs == 0u || primaryMinSegs == 0u) {
		return false;
	}
	const uint32_t compRaw = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
	const uint32_t priRaw  = hw.rdSeg2(hw.cookie, kSeg2Det0Ctrl + primaryPipe);
	const uint32_t secRaw  = hw.rdSeg2(hw.cookie, kSeg2Det0Ctrl + secondaryPipe);
	if (compRaw == 0xffffffffu || (compRaw & kCompbufCfgErrMask) != 0u ||
	    priRaw == 0xffffffffu || secRaw == 0xffffffffu) {
		return false;
	}
	const uint32_t compProg = compRaw & kDetSizeMask;
	const uint32_t compCur  = (compRaw & kDetCurMask) >> kDetCurShift;
	const uint32_t compEff  = (compProg > compCur) ? compProg : compCur;
	const uint32_t priProg  = priRaw & kDetSizeMask;
	const uint32_t priCur   = (priRaw & kDetCurMask) >> kDetCurShift;
	if (priProg != priCur || priCur < primaryMinSegs) return false;
	return (compEff + priCur + secondaryMinSegs) <= kHardwareCrbBudgetSegs;
}

// Caller owns the pipe state and must validate the target allocation against the mode.
// COMPBUF_RESERVED_SPACE is set at CRB initialization from the pixel chunk size, not here.
inline Status program_multi_pipe_det(const Hw &hw, const CrbPlan &plan,
                                     uint32_t pollUs = kDetPollBudgetUs,
                                     DetDiag *diag = nullptr,
                                     uint32_t deferredCurMask = 0u) {
	if (diag) *diag = DetDiag {};
	if (!hw.rdSeg2 || !hw.wrSeg2 || plan.status != kOk) return kIoError;
	if (plan.compbufSegs > kHardwareCrbBudgetSegs) return kSkippedBudget;
	uint32_t sum = plan.compbufSegs;
	for (uint32_t p = 0u; p < kNumPipes; ++p) {
		if (plan.detSegs[p] > kDetSizeMask) return kSkippedBudget;
		sum += plan.detSegs[p];
	}
	if (sum > kHardwareCrbBudgetSegs) return kSkippedBudget;

	// Discover live active HUBP/DET pipes, including cross-mapped single pipes (HUBP != OTG)
	// and 2:1 / 4:1 ODM combine partner pipes whose own OTG is disabled.
	uint32_t otgCtrl[kNumPipes] {};
	bool pipeActive[kNumPipes] {};
	for (uint32_t p = 0u; p < kNumPipes; ++p) {
		otgCtrl[p] = hw.rdSeg2(hw.cookie, kSeg2Otg0Control + p * kSeg2OtgStride);
		if (otgCtrl[p] == 0xffffffffu) {
			if (diag) {
				diag->failedBlock = p;
				diag->otgCtrl = otgCtrl[p];
			}
			return kIoError;
		}
	}
	for (uint32_t p = 0u; p < kNumPipes; ++p) {
		if ((otgCtrl[p] & kOtgActiveMask) == 0u) continue;
		const uint32_t srcSel = hw.rdSeg2(hw.cookie, kSeg2Optc0DataSrcSel + p * kSeg2OdmStride);
		if (srcSel == 0xffffffffu) {
			if (diag) {
				diag->failedBlock = p;
				diag->otgCtrl = otgCtrl[p];
			}
			return kIoError;
		}
		if (srcSel == 0u) {
			pipeActive[p] = true;
		} else {
			const uint32_t segCountMinus1 = srcSel & 3u;
			bool anyMapped = false;
			for (uint32_t s = 0u; s <= segCountMinus1; ++s) {
				const uint32_t segPipe = (srcSel >> (16u + s * 4u)) & 0xFu;
				if (segPipe < kNumPipes) {
					pipeActive[segPipe] = true;
					anyMapped = true;
				}
			}
			if (!anyMapped) {
				pipeActive[p] = true;
			}
		}
	}

	uint32_t raw[kNumPipes + 1u] {};
	uint32_t allocated[kNumPipes + 1u] {};
	uint32_t liveSum = 0u;
	for (uint32_t block = 0u; block <= kNumPipes; ++block) {
		const bool comp = block == kNumPipes;
		const uint32_t reg = comp ? kSeg2CompbufCtrl : kSeg2Det0Ctrl + block;
		raw[block] = hw.rdSeg2(hw.cookie, reg);
		if (raw[block] == 0xffffffffu || (comp && (raw[block] & kCompbufCfgErrMask) != 0u)) {
			if (diag) {
				diag->failedBlock = block;
				diag->targetSegs = comp ? plan.compbufSegs : plan.detSegs[block];
				diag->rawBefore = raw[block];
				diag->rawAfter = raw[block];
				diag->otgCtrl = comp ? 0u : otgCtrl[block];
				diag->compbufAfter = comp ? raw[block] : 0u;
			}
			return kIoError;
		}
		const uint32_t request = raw[block] & kDetSizeMask;
		const uint32_t current = (raw[block] & kDetCurMask) >> kDetCurShift;
		if (plan.disp2Preserved && block < 3u) {
			if (plan.detSegs[block] != kDisp2DetSegs || request != kDisp2DetSegs ||
			    (current != kDisp2DetSegs && (block == 0u || current != 0u))) return kSkippedMultiPipe;
		}
		allocated[block] = request > current ? request : current;
		liveSum += allocated[block];
	}
	if (liveSum > kHardwareCrbBudgetSegs) return kSkippedBudget;

	auto det_value_ok = [&](uint32_t block, uint32_t value, uint32_t target) -> bool {
		const bool comp = (block == kNumPipes);
		const bool deferCur = !comp && ((deferredCurMask & (1u << block)) != 0u);
		if (comp || (pipeActive[block] && !deferCur)) {
			return (value & (kDetSizeMask | kDetCurMask)) == (target | (target << kDetCurShift));
		}
		const uint32_t cur = (value & kDetCurMask) >> kDetCurShift;
		return (value & kDetSizeMask) == target && cur <= target;
	};

	auto fill_diag = [&](uint32_t block, bool grow, uint32_t target,
	                     uint32_t afterVal, uint32_t compVal) {
		if (!diag) return;
		const bool comp = (block == kNumPipes);
		diag->failedBlock = block;
		diag->growPhase = grow;
		diag->targetSegs = target;
		diag->rawBefore = raw[block];
		diag->rawAfter = afterVal;
		diag->otgCtrl = comp ? 0u : otgCtrl[block];
		diag->compbufAfter = compVal;
	};

	// Shrinking must be confirmed before any growth can reuse the released segments.
	for (uint32_t phase = 0u; phase < 2u; ++phase) {
		const bool grow = phase == 1u;
		for (uint32_t block = 0u; block <= kNumPipes; ++block) {
			if (plan.disp2Preserved && block < 3u) continue;
			const bool comp = block == kNumPipes;
			const uint32_t target = comp ? plan.compbufSegs : plan.detSegs[block];
			if ((target > allocated[block]) != grow) continue;
			if (det_value_ok(block, raw[block], target)) continue;
			const uint32_t reg = comp ? kSeg2CompbufCtrl : kSeg2Det0Ctrl + block;
			const uint32_t write = (comp ? raw[block] & kCompbufIntEnable : 0u) | target;
			if (!hw.wrSeg2(hw.cookie, reg, write)) {
				fill_diag(block, grow, target, raw[block], hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl));
				return kIoError;
			}
			bool matched = false;
			uint32_t lastVal = raw[block];
			uint32_t elapsed = 0u;
			for (;;) {
				const uint32_t value = hw.rdSeg2(hw.cookie, reg);
				lastVal = value;
				if (value == 0xffffffffu || (comp && (value & kCompbufCfgErrMask) != 0u)) {
					fill_diag(block, grow, target, value,
					          comp ? value : hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl));
					return kIoError;
				}
				if (det_value_ok(block, value, target)) {
					matched = true;
					break;
				}
				if (elapsed >= pollUs) break;
				const uint32_t step = (elapsed < 1000u) ? 10u : 1000u;
				if (hw.delayUs) hw.delayUs(hw.cookie, step);
				elapsed += step;
			}
			if (!matched) {
				fill_diag(block, grow, target, lastVal,
				          comp ? lastVal : hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl));
				return kPollTimeout;
			}
			if (!comp) {
				const uint32_t compValue = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
				if (compValue == UINT32_MAX || (compValue & kCompbufCfgErrMask) != 0u) {
					fill_diag(block, grow, target, lastVal, compValue);
					return kIoError;
				}
			}
		}
	}
	const uint32_t compAfter = hw.rdSeg2(hw.cookie, kSeg2CompbufCtrl);
	if (compAfter == 0xffffffffu || (compAfter & kCompbufCfgErrMask) != 0u) {
		fill_diag(kNumPipes, true, plan.compbufSegs, compAfter, compAfter);
		return kIoError;
	}
	return kOk;
}

struct WatermarkSet {
	uint32_t urgent;
	uint32_t fracUrgBwNom;
	uint32_t fracUrgBwFlip;
	uint32_t fracUrgBwMall;
	uint32_t refcycPerTripToMem;
	uint32_t refcycPerMetaTrip;
	uint32_t usrRetrain;
	uint32_t srEnter;
	uint32_t srExit;
	uint32_t uclkPstate;
	uint32_t uclkPstate1;
	uint32_t fclkPstate;
	uint32_t fclkPstate1;
};

struct HubbubWatermarks {
	WatermarkSet setA;
	WatermarkSet setB;
};

// Inputs are mode-validated reference-cycle and bandwidth values. DCN 4.01 programs both banks
// without changing the running bank selector or requesting a switch.
inline bool program_hubbub_watermarks(const Hw &hw, const HubbubWatermarks &wm, bool safeToLower = false) {
	if (!hw.rdSeg2 || !hw.wrSeg2) return false;
	constexpr uint32_t kBankRegs = kSeg2WmUrgB - kSeg2WmUrgA;
	const uint32_t values[2][kBankRegs] {
		{ wm.setA.urgent, wm.setA.usrRetrain, wm.setA.refcycPerTripToMem, wm.setA.refcycPerMetaTrip,
		  wm.setA.srEnter, wm.setA.srExit, wm.setA.srEnter, wm.setA.srExit,
		  wm.setA.srEnter, wm.setA.srExit, wm.setA.srEnter, wm.setA.srExit,
		  wm.setA.uclkPstate, wm.setA.uclkPstate1, wm.setA.fclkPstate, wm.setA.fclkPstate1,
		  wm.setA.fracUrgBwNom, wm.setA.fracUrgBwFlip, wm.setA.fracUrgBwMall },
		{ wm.setB.urgent, wm.setB.usrRetrain, wm.setB.refcycPerTripToMem, wm.setB.refcycPerMetaTrip,
		  wm.setB.srEnter, wm.setB.srExit, wm.setB.srEnter, wm.setB.srExit,
		  wm.setB.srEnter, wm.setB.srExit, wm.setB.srEnter, wm.setB.srExit,
		  wm.setB.uclkPstate, wm.setB.uclkPstate1, wm.setB.fclkPstate, wm.setB.fclkPstate1,
		  wm.setB.fracUrgBwNom, wm.setB.fracUrgBwFlip, wm.setB.fracUrgBwMall },
	};
	uint32_t unchanged[2][kBankRegs] {};
	for (uint32_t bank = 0u; bank < 2u; ++bank) {
		for (uint32_t idx = 0u; idx < kBankRegs; ++idx) {
			const uint32_t reg = kSeg2WmUrgA + idx;
			const uint32_t mask = reg < kSeg2WmSrEnterA ? 0x3fffu : reg < kSeg2WmFracNomA ? 0xffffu : 0x3ffu;
			const uint32_t old = hw.rdSeg2(hw.cookie, reg + bank * kBankRegs);
			if (old == UINT32_MAX || values[bank][idx] > mask ||
			    (!safeToLower && values[bank][idx] < (old & mask))) return false;
			unchanged[bank][idx] = old & ~mask;
		}
	}
	for (uint32_t bank = 0u; bank < 2u; ++bank) {
		for (uint32_t idx = 0u; idx < kBankRegs; ++idx) {
			const uint32_t reg = kSeg2WmUrgA + bank * kBankRegs + idx;
			const uint32_t value = unchanged[bank][idx] | values[bank][idx];
			if (!hw.wrSeg2(hw.cookie, reg, value) || hw.rdSeg2(hw.cookie, reg) != value) return false;
		}
	}
	return true;
}

// Linux dcn401_program_arbiter: update DCHUBBUB_TIMEOUT_PSTATE_STALL_THRESHOLD [26:0]
// (preserving upper DETECTION_EN/TIMER_RESET bits) and DCHUBBUB_CTRL_STATUS.DCHUBBUB_HW_DEBUG[5].
inline bool program_hubbub_arbiter(const Hw &hw, uint32_t pstateStallThreshold,
                                   bool allowSdpifRateLimitWhenCstateReq) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || pstateStallThreshold == 0u ||
	    pstateStallThreshold > kTimeoutPstateStallMask) return false;
	const uint32_t oldCtrl2 = hw.rdSeg2(hw.cookie, kSeg2TimeoutDetect2);
	const uint32_t oldStatus = hw.rdSeg2(hw.cookie, kSeg2CtrlStatus);
	if (oldCtrl2 == UINT32_MAX || oldStatus == UINT32_MAX) return false;

	const uint32_t nextCtrl2 = (oldCtrl2 & ~kTimeoutPstateStallMask) | pstateStallThreshold;
	uint32_t nextStatus = oldStatus & ~kCtrlStatusRobOverflowClearBit;
	if (allowSdpifRateLimitWhenCstateReq) {
		nextStatus |= kCtrlStatusHwDebugSdpifRateLimitBit;
	} else {
		nextStatus &= ~kCtrlStatusHwDebugSdpifRateLimitBit;
	}

	if (!hw.wrSeg2(hw.cookie, kSeg2TimeoutDetect2, nextCtrl2)) return false;
	const uint32_t afterCtrl2 = hw.rdSeg2(hw.cookie, kSeg2TimeoutDetect2);
	if (afterCtrl2 == UINT32_MAX || afterCtrl2 != nextCtrl2) return false;

	if (!hw.wrSeg2(hw.cookie, kSeg2CtrlStatus, nextStatus)) return false;
	const uint32_t afterStatus = hw.rdSeg2(hw.cookie, kSeg2CtrlStatus);
	if (afterStatus == UINT32_MAX ||
	    (afterStatus & kCtrlStatusHwDebugSdpifRateLimitBit) !=
	        (nextStatus & kCtrlStatusHwDebugSdpifRateLimitBit)) return false;
	return true;
}

// Linux dcn401_init_crb: reserve 256 x 64B (pixel_chunk_size / 32) in COMPBUF_RESERVED_SPACE[11:0].
inline bool program_compbuf_reserved_space(const Hw &hw,
                                           uint32_t reserved64B = kCompbufRsvSpaceDcn401) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || reserved64B == 0u || reserved64B > kCompbufRsvSpaceMask) {
		return false;
	}
	const uint32_t old = hw.rdSeg2(hw.cookie, kSeg2CompbufRsvSpace);
	if (old == UINT32_MAX) return false;
	const uint32_t next = (old & ~kCompbufRsvSpaceMask) | reserved64B;
	return hw.wrSeg2(hw.cookie, kSeg2CompbufRsvSpace, next) &&
	       hw.rdSeg2(hw.cookie, kSeg2CompbufRsvSpace) == next;
}

// Linux hubbub32_force_wm_propagate_to_pipes: re-write DATA_URGENCY_WATERMARK_A after enabling a
// newly clocked HUBP pipe so DCHUBBUB propagates watermarks to that pipe.
inline bool force_wm_propagate_to_pipes(const Hw &hw) {
	if (!hw.rdSeg2 || !hw.wrSeg2) return false;
	const uint32_t cur = hw.rdSeg2(hw.cookie, kSeg2WmUrgA);
	if (cur == UINT32_MAX) return false;
	return hw.wrSeg2(hw.cookie, kSeg2WmUrgA, cur) &&
	       hw.rdSeg2(hw.cookie, kSeg2WmUrgA) == cur;
}

struct HubpTtuTiming {
	uint32_t qosLevelLowWm;
	uint32_t qosLevelHighWm;
	uint32_t refcycPerReqDelivery;
	uint32_t qosLevelFixed;
	bool qosRampDisable;
	uint32_t refcycPerReqDeliveryPre;
};

// Program per-pipe HUBPREQ TTU timing & QoS watermarks within DCHUBBUB..CURSOR0 allowlist.
inline bool program_hubp_ttu(const Hw &hw, uint32_t pipe, const HubpTtuTiming &t) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || pipe >= kNumPipes ||
	    t.qosLevelLowWm > t.qosLevelHighWm || t.qosLevelHighWm > 0x3fffu ||
	    t.refcycPerReqDelivery > 0x7fffffu || t.qosLevelFixed > 0xfu ||
	    t.refcycPerReqDeliveryPre > 0x7fffffu) return false;
	const uint32_t hb = pipe * kSeg2HubpStride;
	const uint32_t regs[] { kSeg2HubpReq0TtuQosWm + hb, kSeg2HubpReq0Ttu0 + hb, kSeg2HubpReq0Ttu1 + hb };
	const uint32_t masks[] { 0x3fff3fffu, 0x1f7fffffu, 0x007fffffu };
	uint32_t values[] {
		t.qosLevelLowWm | (t.qosLevelHighWm << 16),
		t.refcycPerReqDelivery | (t.qosLevelFixed << 24) | (t.qosRampDisable ? (1u << 28) : 0u),
		t.refcycPerReqDeliveryPre,
	};
	for (uint32_t idx = 0u; idx < 3u; ++idx) {
		const uint32_t old = hw.rdSeg2(hw.cookie, regs[idx]);
		if (old == UINT32_MAX) return false;
		values[idx] |= old & ~masks[idx];
	}
	for (uint32_t idx = 0u; idx < 3u; ++idx) {
		if (!hw.wrSeg2(hw.cookie, regs[idx], values[idx]) || hw.rdSeg2(hw.cookie, regs[idx]) != values[idx]) return false;
	}
	return true;
}

inline bool clear_optc_underflow_before_unpin(const Hw &hw, uint32_t pipe) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || pipe >= kNumPipes) return false;
	const uint32_t reg = kSeg2Optc0Global + pipe * kSeg2OdmStride;
	const uint32_t initial = hw.rdSeg2(hw.cookie, reg);
	if (initial == UINT32_MAX || (initial & kOptcSoftResetBit)) return false;
	const uint32_t base = initial & ~kOptcWriteClearMask;
	if (!hw.wrSeg2(hw.cookie, reg, base | kOptcUnderflowClear) ||
	    !hw.wrSeg2(hw.cookie, reg, base)) return false;
	const uint32_t armed = hw.rdSeg2(hw.cookie, reg);
	return (armed & (kOptcUnderflowMask | kOptcUnderflowClear | kOptcSoftResetBit)) == 0u;
}

inline bool probe_optc_underflow(const Hw &hw, uint32_t pipe, uint32_t dwellUs, uint32_t *outReg = nullptr) {
	if (!hw.rdSeg2 || pipe >= kNumPipes || (dwellUs && !hw.delayUs)) return true;
	const uint32_t reg = kSeg2Optc0Global + pipe * kSeg2OdmStride;
	for (;;) {
		const uint32_t observed = hw.rdSeg2(hw.cookie, reg);
		if (outReg) *outReg = observed;
		if (observed == UINT32_MAX ||
		    (observed & (kOptcUnderflowMask | kOptcUnderflowClear | kOptcSoftResetBit)) != 0u) {
			return true;
		}
		if (!dwellUs) return false;
		const uint32_t stepUs = dwellUs < 1000u ? dwellUs : 1000u;
		hw.delayUs(hw.cookie, stepUs);
		dwellUs -= stepUs;
	}
}

inline bool clear_optc0_underflow_before_unpin(const Hw &hw) {
	return clear_optc_underflow_before_unpin(hw, 0u);
}

inline bool probe_optc0_underflow(const Hw &hw, uint32_t dwellUs, uint32_t *outReg = nullptr) {
	return probe_optc_underflow(hw, 0u, dwellUs, outReg);
}

struct HubpUnderflowSnapshot {
	uint8_t activeMask    { 0u }; // bit i = 1 iff DOMAIN{i} powered on AND OTG{i} active
	uint8_t underflowMask { 0u }; // bit i = 1 iff active pipe i has HUBP_CNTL[30:28] != 0
	uint8_t clearedMask   { 0u }; // bit i = 1 iff bit-31 clear pulse succeeded on pipe i
	uint8_t flags[kNumPipes] { 0u, 0u, 0u, 0u }; // raw 3-bit [30:28] underflow flags per pipe
};

inline uint64_t pack_hubp_underflow_word(const HubpUnderflowSnapshot &s) {
	return static_cast<uint64_t>(s.activeMask & 0xFu) |
	       (static_cast<uint64_t>(s.underflowMask & 0xFu) << 4) |
	       (static_cast<uint64_t>(s.clearedMask & 0xFu) << 8) |
	       (static_cast<uint64_t>(s.flags[0] & 0x7u) << 16) |
	       (static_cast<uint64_t>(s.flags[1] & 0x7u) << 20) |
	       (static_cast<uint64_t>(s.flags[2] & 0x7u) << 24) |
	       (static_cast<uint64_t>(s.flags[3] & 0x7u) << 28);
}

// Read sticky HUBP0..3 underflow status bits [30:28] only for pipes whose power domain
// (DOMAIN{i}_PG_STATUS[31:30] == 0) AND driving OTG master enable (including 2:1 / 4:1 ODM
// partner pipes mapped via OPTC_DATA_SOURCE_SELECT) are both live. Never touches MMIO of a
// power-gated, inactive, or unreadable pipe. When clear==true, pulses bit 31 (1 -> 0).
inline HubpUnderflowSnapshot read_active_hubp_underflows(const Hw &hw, bool clear = false) {
	HubpUnderflowSnapshot out {};
	if (!hw.rdSeg2) return out;
	uint32_t liveHubpMask = 0u;
	for (uint32_t otg = 0u; otg < kNumPipes; ++otg) {
		const uint32_t otgCtrl = hw.rdSeg2(hw.cookie, kSeg2Otg0Control + otg * kSeg2OtgStride);
		if (otgCtrl == UINT32_MAX || (otgCtrl & kOtgActiveMask) == 0u) {
			continue;
		}
		const uint32_t srcSel = hw.rdSeg2(hw.cookie, kSeg2Optc0DataSrcSel + otg * kSeg2OdmStride);
		if (srcSel == UINT32_MAX || srcSel == 0u) {
			liveHubpMask |= (1u << otg);
			continue;
		}
		const uint32_t segCountMinus1 = srcSel & 3u;
		bool anyMapped = false;
		for (uint32_t s = 0u; s <= segCountMinus1; ++s) {
			const uint32_t segPipe = (srcSel >> (16u + s * 4u)) & 0xFu;
			if (segPipe < kNumPipes) {
				liveHubpMask |= (1u << segPipe);
				anyMapped = true;
			}
		}
		if (!anyMapped) {
			liveHubpMask |= (1u << otg);
		}
	}
	for (uint32_t pipe = 0u; pipe < kNumPipes; ++pipe) {
		if ((liveHubpMask & (1u << pipe)) == 0u) {
			continue;
		}
		const uint32_t pgStat = hw.rdSeg2(hw.cookie, kSeg2Domain0PgStatus + pipe * kSeg2DomainPgStride);
		if (pgStat == UINT32_MAX || (pgStat & kDomainPgPwrStatusMask) != 0u) {
			continue;
		}
		out.activeMask |= static_cast<uint8_t>(1u << pipe);

		const uint32_t hubpReg = kSeg2Hubp0Cntl + pipe * kSeg2HubpStride;
		const uint32_t cntl = hw.rdSeg2(hw.cookie, hubpReg);
		if (cntl == UINT32_MAX) {
			continue;
		}
		const uint8_t uflags = static_cast<uint8_t>((cntl & kHubpUnderflowMask) >> kHubpUnderflowShift);
		out.flags[pipe] = uflags;
		if (uflags != 0u) {
			out.underflowMask |= static_cast<uint8_t>(1u << pipe);
		}
		if (clear && hw.wrSeg2 && (uflags != 0u || (cntl & kHubpUnderflowClear) != 0u)) {
			const uint32_t base = cntl & ~(kHubpUnderflowMask | kHubpUnderflowClear);
			if (hw.wrSeg2(hw.cookie, hubpReg, base | kHubpUnderflowClear) &&
			    hw.wrSeg2(hw.cookie, hubpReg, base)) {
				out.clearedMask |= static_cast<uint8_t>(1u << pipe);
			}
		}
	}
	return out;
}

// ---- S3 D3cold DCHUBBUB arbiter / watermark / global-timer snapshot & restore ----
// D3cold hardware-resets DCHUBBUB watermarks, SAT_LEVEL, COMPBUF_RESERVED_SPACE, and
// DCHUBBUB_GLOBAL_TIMER_CNTL to POR defaults (causing >297 MHz modes to underflow on
// cold-bringup). Snapshot the live boot/DML2.1 state before suspend and restore it
// before cold-bringup on wake (all offsets lie inside DCHUBBUB..CURSOR0 allowlist).
struct DchubbubS3Snapshot {
	static constexpr uint32_t kWmRegCount = 38u; // 0x04fe..0x0523 (Bank A + Bank B)
	bool     valid            { false };
	bool     hasArbSatLevel   { false };
	bool     hasDramStateCntl { false };
	uint64_t wmValidMask      { 0ull };           // bit i set iff kSeg2WmUrgA + i was readable
	uint32_t compbufRsvSpace  { 0u };
	uint32_t arbSatLevel      { 0u };
	uint32_t dramStateCntl    { 0u };             // static bits (~0x30), preserving SELF_REFRESH_FORCE_ENABLE
	uint32_t wmRegs[kWmRegCount] {};
	uint32_t wmChangeCntl     { 0u };
	uint32_t globalTimerCntl  { 0u };
	uint32_t ctrlStatus       { 0u };
	uint32_t timeoutDetect2   { 0u };
};

inline bool snapshot_dchubbub_for_s3(const Hw &hw, DchubbubS3Snapshot *out) {
	if (!out) return false;
	*out = DchubbubS3Snapshot {};
	if (!hw.rdSeg2) return false;
	const uint32_t rsv  = hw.rdSeg2(hw.cookie, kSeg2CompbufRsvSpace);
	const uint32_t sat  = hw.rdSeg2(hw.cookie, kSeg2ArbSatLevel);
	const uint32_t dram = hw.rdSeg2(hw.cookie, kSeg2DramStateCntl);
	const uint32_t wmc  = hw.rdSeg2(hw.cookie, kSeg2WmChangeCntl);
	const uint32_t tmr  = hw.rdSeg2(hw.cookie, kSeg2GlobalTimerCntl);
	const uint32_t cst  = hw.rdSeg2(hw.cookie, kSeg2CtrlStatus);
	const uint32_t tmo  = hw.rdSeg2(hw.cookie, kSeg2TimeoutDetect2);
	// DCHUBBUB_ARB_SAT_LEVEL (0x04fa) is unimplemented (reads UINT32_MAX) on DCN 4.01 Navi 44;
	// treat it as optional so it never aborts saving watermarks or COMPBUF_RESERVED_SPACE.
	if (rsv == UINT32_MAX || wmc == UINT32_MAX || tmr == UINT32_MAX ||
	    cst == UINT32_MAX || tmo == UINT32_MAX) {
		return false;
	}
	uint64_t wmMask = 0ull;
	for (uint32_t i = 0u; i < DchubbubS3Snapshot::kWmRegCount; ++i) {
		const uint32_t v = hw.rdSeg2(hw.cookie, kSeg2WmUrgA + i);
		if (v != UINT32_MAX) {
			out->wmRegs[i] = v;
			wmMask |= (1ull << i);
		}
	}
	if ((wmMask & 1ull) == 0ull) return false;
	out->compbufRsvSpace  = ((rsv & kCompbufRsvSpaceMask) != 0u)
	                            ? rsv
	                            : ((rsv & ~kCompbufRsvSpaceMask) | kCompbufRsvSpaceDcn401);
	out->hasArbSatLevel   = (sat != UINT32_MAX);
	out->arbSatLevel      = out->hasArbSatLevel ? sat : 0u;
	out->hasDramStateCntl = (dram != UINT32_MAX);
	out->dramStateCntl    = out->hasDramStateCntl ? (dram & ~kDramStatePstateForceMask) : 0u;
	out->wmValidMask      = wmMask;
	out->wmChangeCntl     = wmc & ~kWmChangeTransientMask;
	out->globalTimerCntl  = tmr | kGlobalTimerEnableBit;
	out->ctrlStatus       = cst & ~kCtrlStatusRobOverflowClearBit;
	out->timeoutDetect2   = tmo;
	out->valid            = true;
	return true;
}

inline bool restore_dchubbub_after_s3(const Hw &hw, const DchubbubS3Snapshot &snap) {
	if (!hw.rdSeg2 || !hw.wrSeg2) return false;
	if (!snap.valid) {
		// Still ensure DCHUBBUB global timer, COMPBUF_RESERVED_SPACE, and self-refresh force-off
		// are initialized after D3cold POR reset.
		const uint32_t curTmr = hw.rdSeg2(hw.cookie, kSeg2GlobalTimerCntl);
		if (curTmr == UINT32_MAX) return false;
		if ((curTmr & kGlobalTimerEnableBit) == 0u) {
			if (!hw.wrSeg2(hw.cookie, kSeg2GlobalTimerCntl, curTmr | kGlobalTimerEnableBit)) {
				return false;
			}
		}
		const uint32_t curRsv = hw.rdSeg2(hw.cookie, kSeg2CompbufRsvSpace);
		if (curRsv != UINT32_MAX && (curRsv & kCompbufRsvSpaceMask) == 0u) {
			if (!hw.wrSeg2(hw.cookie, kSeg2CompbufRsvSpace,
			               (curRsv & ~kCompbufRsvSpaceMask) | kCompbufRsvSpaceDcn401)) {
				return false;
			}
		}
		const uint32_t curDram = hw.rdSeg2(hw.cookie, kSeg2DramStateCntl);
		if (curDram != UINT32_MAX && (curDram & kDramStateSelfRefreshForceMask) == 0u) {
			if (!hw.wrSeg2(hw.cookie, kSeg2DramStateCntl, curDram | kDramStateSelfRefreshForceDisable)) {
				return false;
			}
		}
		return true;
	}
	if (!hw.wrSeg2(hw.cookie, kSeg2GlobalTimerCntl, snap.globalTimerCntl | kGlobalTimerEnableBit)) return false;
	if (!hw.wrSeg2(hw.cookie, kSeg2CompbufRsvSpace, snap.compbufRsvSpace)) return false;
	if (snap.hasArbSatLevel) {
		if (!hw.wrSeg2(hw.cookie, kSeg2ArbSatLevel, snap.arbSatLevel)) return false;
	}
	if (snap.hasDramStateCntl) {
		const uint32_t curDram = hw.rdSeg2(hw.cookie, kSeg2DramStateCntl);
		if (curDram != UINT32_MAX) {
			// Preserve live P-state force bits [5:4] managed by UCLK pin/unpin while restoring
			// pre-S3 static bits (including ALLOW_SELF_REFRESH_FORCE_ENABLE=1 from VBIOS).
			const uint32_t restoredDram =
			    (snap.dramStateCntl & ~kDramStatePstateForceMask) |
			    (curDram & kDramStatePstateForceMask);
			if (restoredDram != curDram && !hw.wrSeg2(hw.cookie, kSeg2DramStateCntl, restoredDram)) {
				return false;
			}
		}
	}
	for (uint32_t i = 0u; i < DchubbubS3Snapshot::kWmRegCount; ++i) {
		if ((snap.wmValidMask & (1ull << i)) == 0ull) continue;
		if (!hw.wrSeg2(hw.cookie, kSeg2WmUrgA + i, snap.wmRegs[i])) return false;
	}
	if (!hw.wrSeg2(hw.cookie, kSeg2WmChangeCntl, snap.wmChangeCntl & ~kWmChangeTransientMask)) return false;
	if (!hw.wrSeg2(hw.cookie, kSeg2CtrlStatus, snap.ctrlStatus & ~kCtrlStatusRobOverflowClearBit)) return false;
	if (!hw.wrSeg2(hw.cookie, kSeg2TimeoutDetect2, snap.timeoutDetect2)) return false;
	(void)force_wm_propagate_to_pipes(hw);
	return true;
}

}  // namespace rdna4det
