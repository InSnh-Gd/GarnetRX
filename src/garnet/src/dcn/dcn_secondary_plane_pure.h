// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn_secondary_plane_pure.h: Parameterized DCN 4.01 secondary display scanout
// plane bringup (DPPCLK -> BLANK_EN -> HUBP_CLK -> HUBP/HUBPREQ/CNVC/DSCL ->
// atomic OTG_MASTER_UPDATE_LOCK ADDR/MPCC/MPC_OUT_MUX/UNBLANK -> FLIP_PENDING /
// EARLIEST_INUSE / DET_CUR / underflow verify -> DPG disable) and fail-closed
// rollback with HUBP_NO_OUTSTANDING_REQ drain.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "dcn41_det_pure.h"
#include "dcn41_dml21_bridge.h"
#include "dcn41_hazard_pure.h"
#include "dcn41_modeset.h"
#include "dcn41_modeset_resize_pure.h"
#include "dcn_cold_link_pure.h"

namespace rdna4secplane {

constexpr uint32_t kNumPipes            = rdna4det::kNumPipes;
constexpr uint32_t kNoPrimaryPipe       = 0xFFFFFFFFu;
constexpr uint64_t kBufferAlignBytes          = 65536ULL;
constexpr uint32_t kMaxPitchBytes             = 65536u;
constexpr uint64_t kMaxFrameBytes             = 256ULL << 20;
constexpr uint64_t kFullBarMinBar0Bytes       = 512ULL << 20;
constexpr uint64_t kFullBarMinApertureBytes   = 64ULL << 20;
constexpr uint32_t kMaxScaledApertureRowBytes = ((7680u * 4u) + 255u) & ~255u;

// Size the primary secondary-plane aperture (allocA / IOFBSystemAperture) on Full-BAR GPUs
// so scaled HiDPI pixelSpecForMode() bytesPerPlane fits without IOGraphicsFamily VENDOR_BUG.
constexpr uint64_t secondary_aperture_alloc_bytes(uint64_t rawFrameBytes,
                                                  uint32_t height,
                                                  uint64_t bar0LimitBytes) {
	uint64_t target = rawFrameBytes;
	if (bar0LimitBytes >= kFullBarMinBar0Bytes && height > 0u) {
		if (kFullBarMinApertureBytes > target) target = kFullBarMinApertureBytes;
		const uint64_t scaledBytes =
		    static_cast<uint64_t>(kMaxScaledApertureRowBytes) * static_cast<uint64_t>(height);
		if (scaledBytes > target) target = scaledBytes;
	}
	if (target > kMaxFrameBytes) target = kMaxFrameBytes;
	const uint64_t aligned = (target + (kBufferAlignBytes - 1ULL)) & ~(kBufferAlignBytes - 1ULL);
	return (aligned <= kMaxFrameBytes) ? aligned : (kMaxFrameBytes & ~(kBufferAlignBytes - 1ULL));
}
constexpr uint32_t kDefaultRefClkKhz    = 100000u;
constexpr uint32_t kPollMaxIters        = 2000u; // 20 ms at 10 us/step
constexpr uint32_t kVupdateFastPollUs   = 2000u; // 10 us fast phase before 1 ms sleep phase
constexpr uint32_t kLockPollIters       = 100u;
constexpr uint32_t kUnderflowDwellUs    = 1000u;

// ---- Verified DCN 4.01 register offsets (all inside dcn41_allow_ranges.h) ----
// Segment 1 (BASE_IDX 1, default 0x00c0)
constexpr uint32_t kSeg1DppClk0DtoParam     = 0x0099u; // stride 1
constexpr uint32_t kSeg1DppClkCtrl          = 0x00a8u;
constexpr uint32_t kSeg1DccgGateDisable6    = 0x00a9u;
constexpr uint32_t kDppClkDtoUnit           = 0x00ff00ffu;

// Segment 2 (BASE_IDX 2, default 0x34c0)
constexpr uint32_t kSeg2Domain0PgConfig     = 0x0080u; // stride 2 (DOMAIN0..3)
constexpr uint32_t kSeg2Domain0PgStatus     = 0x0081u; // stride 2
constexpr uint32_t kSeg2DcIpReqCntl         = 0x00a0u;

// HUBP / HUBPREQ / HUBPRET (stride 0x00dc)
constexpr uint32_t kSeg2HubpStride          = 0x00dcu;
constexpr uint32_t kSeg2Hubp0SurfConfig     = 0x05e5u;
constexpr uint32_t kSeg2Hubp0AddrConfig     = 0x05e6u;
constexpr uint32_t kSeg2Hubp0TilingConfig   = 0x05e7u;
constexpr uint32_t kSeg2Hubp0PriVpStart     = 0x05e9u;
constexpr uint32_t kSeg2Hubp0PriVpDim       = 0x05ebu;
constexpr uint32_t kSeg2Hubp0SecVpDim       = 0x05efu;
constexpr uint32_t kSeg2Hubp0ReqSizeCfg     = 0x05f2u;
constexpr uint32_t kSeg2Hubp0ReqSizeCfgC    = 0x05f3u;
constexpr uint32_t kSeg2Hubp0Cntl           = 0x05f4u;
constexpr uint32_t kSeg2Hubp0ClkCntl        = 0x05f5u;
constexpr uint32_t kSeg2Hubp0DebugDb        = 0x05fcu;
constexpr uint32_t kSeg2HubpReq0SurfPitch   = 0x0607u;
constexpr uint32_t kSeg2HubpReq0Vmid        = 0x0609u;
constexpr uint32_t kSeg2HubpReq0PriAddrLo   = 0x060au;
constexpr uint32_t kSeg2HubpReq0PriAddrHi   = 0x060bu;
constexpr uint32_t kSeg2HubpReq0SurfCtrl    = 0x0612u;
constexpr uint32_t kSeg2HubpReq0FlipCtrl    = 0x0613u;
constexpr uint32_t kSeg2HubpReq0EarliestLo  = 0x061cu;
constexpr uint32_t kSeg2HubpReq0EarliestHi  = 0x061du;
constexpr uint32_t kSeg2HubpReq0ExpMode     = 0x0620u;
constexpr uint32_t kSeg2HubpReq0TtuQosWm    = 0x0621u;
constexpr uint32_t kSeg2HubpReq0GlobalTtu   = 0x0622u;
constexpr uint32_t kSeg2HubpReq0SurfTtu0    = 0x0623u;
constexpr uint32_t kSeg2HubpReq0SurfTtu1    = 0x0624u;
constexpr uint32_t kSeg2HubpReq0VmAperLo    = 0x062cu;
constexpr uint32_t kSeg2HubpReq0VmAperHi    = 0x062du;
constexpr uint32_t kSeg2HubpReq0VmL1Tlb     = 0x063au;
constexpr uint32_t kSeg2HubpReq0Blank0      = 0x063bu;
constexpr uint32_t kSeg2HubpReq0Blank1      = 0x063cu;
constexpr uint32_t kSeg2HubpReq0DstDim      = 0x063du;
constexpr uint32_t kSeg2HubpReq0AfterSc     = 0x063eu;
constexpr uint32_t kSeg2HubpReq0Prefetch    = 0x063fu;
constexpr uint32_t kSeg2HubpReq0PrefetchC   = 0x0640u;
constexpr uint32_t kSeg2HubpReq0Vblank0     = 0x0641u;
constexpr uint32_t kSeg2HubpReq0PerLinePre  = 0x0651u;
constexpr uint32_t kSeg2HubpReq0PerLine     = 0x0652u;
constexpr uint32_t kSeg2HubpReq0RefToPix    = 0x0654u;
constexpr uint32_t kSeg2HubpRet0Control     = 0x066du;

// DCHUBP_CNTL / HUBP_CLK_CNTL / FLIP_CONTROL bits
constexpr uint32_t kHubpBlankEnMask         = (1u << 0);
constexpr uint32_t kHubpNoOutstandingReq    = (1u << 1);
constexpr uint32_t kHubpInBlankMask         = (1u << 3);
constexpr uint32_t kHubpVtgSelShift         = 4u;
constexpr uint32_t kHubpVtgSelMask          = 0x000000f0u;
constexpr uint32_t kHubpVreadyAtOrAfterBit  = (1u << 8);
constexpr uint32_t kHubpSegAllocErrMask     = (1u << 11);
constexpr uint32_t kHubpUnderflowMask       = 0x70000000u; // bits [30:28]
constexpr uint32_t kHubpUnderflowClear      = (1u << 31);
constexpr uint32_t kHubpClkEnableMask       = 0x00011111u;
constexpr uint32_t kHubpClkStatusMask       = 0x00a00000u;
constexpr uint32_t kFlipPendingMask         = (1u << 8);
constexpr uint32_t kFlipPendingDelayMask    = 0x3FF00000u; // SURFACE_FLIP_PENDING_DELAY[29:20]

// DPP / CNVC / DSCL / CM (stride 0x016b)
constexpr uint32_t kSeg2DppStride           = 0x016bu;
constexpr uint32_t kSeg2DppTop0Control      = 0x0cc5u;
constexpr uint32_t kSeg2Cnvc0PixFmt         = 0x0ccfu;
constexpr uint32_t kSeg2Cnvc0FmtCntl        = 0x0cd0u;
constexpr uint32_t kSeg2Cnvc0Alpha2BitLut   = rdna4modeset::kSeg2Cnvc0Alpha2BitLut;
constexpr uint32_t kSeg2Cnvc0PreCscMode     = 0x0cdfu;
constexpr uint32_t kSeg2Dscl0SclMode        = 0x0d08u;
constexpr uint32_t kSeg2Dscl0TwoTapCntl     = 0x0d0bu;
constexpr uint32_t kSeg2Dscl0HScaleRatio    = 0x0d0du;
constexpr uint32_t kSeg2Dscl0HInit          = 0x0d0eu;
constexpr uint32_t kSeg2Dscl0VScaleRatio    = 0x0d11u;
constexpr uint32_t kSeg2Dscl0VInit          = 0x0d12u;
constexpr uint32_t kSeg2Dscl0OtgHBlank      = 0x0d1cu;
constexpr uint32_t kSeg2Dscl0OtgVBlank      = 0x0d1du;
constexpr uint32_t kSeg2Dscl0RecoutStart    = 0x0d1eu;
constexpr uint32_t kSeg2Dscl0RecoutSize     = 0x0d1fu;
constexpr uint32_t kSeg2Dscl0MpcSize        = 0x0d20u;
constexpr uint32_t kSeg2Dscl0LbMemCtrl      = 0x0d22u;
constexpr uint32_t kSeg2Cm0Control          = 0x0d67u;
constexpr uint32_t kSeg2Cm0PostCscCntl      = rdna4modeset::kSeg2DppCmPostCscCntl;
constexpr uint32_t kSeg2Cm0BiasCrR          = rdna4modeset::kSeg2DppCmBiasCrR;
constexpr uint32_t kSeg2Cm0BiasYgCbB        = rdna4modeset::kSeg2DppCmBiasYgCbB;
constexpr uint32_t kSeg2Cm0GamcorCntl       = rdna4modeset::kSeg2DppCmGamcorCntl;
constexpr uint32_t kSeg2Cm0HdrMultCoef      = rdna4modeset::kSeg2DppCmHdrMultCoef;
constexpr uint32_t kSeg2Cm0Dealpha          = rdna4modeset::kSeg2DppCmDealpha;
constexpr uint32_t kSeg2Cm0CoefFormat       = rdna4modeset::kSeg2DppCmCoefFormat;
constexpr uint32_t kCmControlBypassBit      = 0x00000001u;
constexpr uint32_t kCmHdrMultMask           = 0x0007ffffu; // 19-bit S1.6.12 including sign bit 18
constexpr uint32_t kCmHdrMultOne            = 0x0001f000u; // +1.0 in DCN S1.6.12
constexpr uint32_t kDppClockEnableBit       = 0x00000010u;

// OPP / DPG / OTG (seg2)
constexpr uint32_t kSeg2DpgStride           = 0x005au;
constexpr uint32_t kSeg2Dpg0Control         = 0x1854u;
constexpr uint32_t kSeg2Dpg0Dimensions      = 0x1856u;
constexpr uint32_t kSeg2Dpg0ColourR         = 0x1857u;
constexpr uint32_t kSeg2Dpg0ColourG         = 0x1858u;
constexpr uint32_t kSeg2Dpg0ColourB         = 0x1859u;
constexpr uint32_t kSeg2Dpg0Status          = 0x185bu;
constexpr uint32_t kSeg2OppPipe0Control     = 0x188cu;
constexpr uint32_t kDpgSolidBlankCtrl       = 0x00001041u;
constexpr uint32_t kDpgPendingMask          = 0x00000001u;
constexpr uint32_t kSeg2Otg0MasterLock      = rdna4modeset::kSeg2Otg0MasterLock;
constexpr uint32_t kSeg2Otg0GlobalCtrl2     = 0x1b90u;
constexpr uint32_t kSeg2OtgStride           = rdna4modeset::kSeg2OtgStride;
constexpr uint32_t kOtgLockStatusMask       = (1u << 8);
constexpr uint32_t kOtgLockSelShift         = 25u;
constexpr uint32_t kOtgLockSelMask          = 0x0e000000u;

// Segment 3 (BASE_IDX 3, default 0x9000): MPCC + MPC_OUT
constexpr uint32_t kSeg3MpccStride          = 0x0015u;
constexpr uint32_t kSeg3Mpcc0TopSel         = 0x0000u;
constexpr uint32_t kSeg3Mpcc0BotSel         = 0x0001u;
constexpr uint32_t kSeg3Mpcc0OppId          = 0x0002u;
constexpr uint32_t kSeg3Mpcc0Control        = 0x0003u;
constexpr uint32_t kSeg3Mpcc0UpdateLockSel  = 0x0005u;
constexpr uint32_t kSeg3Mpcc0Status         = 0x000eu;
constexpr uint32_t kSeg3MpcOut0Mux          = 0x02f2u; // stride 0x04
constexpr uint32_t kSeg3MpcOut0Denorm       = 0x02f3u; // stride 0x04
constexpr uint32_t kSeg3MpcOutStride        = 0x0004u;
constexpr uint32_t kSeg3MpcOut0CscMode      = 0x030bu; // stride 0x0d (0x30b, 0x318, 0x325, 0x332)
constexpr uint32_t kSeg3MpcOutCscStride     = 0x000du;
constexpr uint32_t kMpccStatusIdleDisMask   = 0x00000007u;
constexpr uint32_t kMpccStatusIdleDisVal    = 0x00000005u;

constexpr bool is_hazard_seg(uint32_t segIdx, uint32_t off) {
	return rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off);
}

enum class Status : uint32_t {
	Ok = 0u,
	InvalidArgs,
	HazardBlocked,
	BufferUnaligned,
	BufferOutsideBar0,
	BufferPrimaryOverlap,
	BufferOverlapAB,
	DomainPowerFailed,
	ClockFailed,
	BlankTimeout,
	ProgrammingFailed,
	LockTimeout,
	FlipPendingTimeout,
	EarliestMismatch,
	DetBudgetMismatch,
	UnderflowDetected,
	DpgPendingTimeout,
	RollbackDrainTimeout,
	MmioUnavailable,
};

inline const char *status_name(Status st) {
	switch (st) {
		case Status::Ok:                   return "ok";
		case Status::MmioUnavailable:      return "mmio-unavailable";
		case Status::InvalidArgs:          return "invalid-args";
		case Status::HazardBlocked:        return "hazard-blocked";
		case Status::BufferUnaligned:      return "buffer-unaligned";
		case Status::BufferOutsideBar0:    return "buffer-outside-bar0";
		case Status::BufferPrimaryOverlap: return "buffer-primary-overlap";
		case Status::BufferOverlapAB:      return "buffer-overlap-ab";
		case Status::DomainPowerFailed:    return "domain-power-failed";
		case Status::ClockFailed:          return "clock-failed";
		case Status::BlankTimeout:         return "blank-timeout";
		case Status::ProgrammingFailed:    return "programming-failed";
		case Status::LockTimeout:          return "lock-timeout";
		case Status::FlipPendingTimeout:   return "flip-pending-timeout";
		case Status::EarliestMismatch:     return "earliest-inuse-mismatch";
		case Status::DetBudgetMismatch:    return "det-budget-mismatch";
		case Status::UnderflowDetected:    return "underflow-detected";
		case Status::DpgPendingTimeout:    return "dpg-pending-timeout";
		case Status::RollbackDrainTimeout: return "rollback-drain-timeout";
	}
	return "unknown";
}

struct PlaneHw {
	void *cookie { nullptr };
	uint32_t (*rdSeg)(void *cookie, uint32_t segIdx, uint32_t off) { nullptr };
	bool (*wrSeg)(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) { nullptr };
	void (*delayUs)(void *cookie, uint32_t us) { nullptr };
};

inline uint32_t safe_rd(const PlaneHw &hw, uint32_t segIdx, uint32_t off) {
	if (!hw.rdSeg || is_hazard_seg(segIdx, off)) return 0xFFFFFFFFu;
	return hw.rdSeg(hw.cookie, segIdx, off);
}

inline bool safe_wr(const PlaneHw &hw, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (!hw.wrSeg || is_hazard_seg(segIdx, off)) return false;
	return hw.wrSeg(hw.cookie, segIdx, off, val);
}

// Adaptive VUPDATE poll: 10 us fast phase for the first 2 ms, then 1000 us sleep
// phase up to kDetPollBudgetUs (50 ms = ~3 frames at 60 Hz).
template <typename Pred>
inline bool poll_vupdate_adaptive(const PlaneHw &hw, Pred &&ready, const bool *abortFlag = nullptr) {
	for (uint32_t elapsed = 0u; ; ) {
		if (ready()) return true;
		if ((abortFlag && *abortFlag) || elapsed >= rdna4det::kDetPollBudgetUs) return false;
		const uint32_t step = (elapsed < kVupdateFastPollUs) ? 10u : 1000u;
		if (hw.delayUs) hw.delayUs(hw.cookie, step);
		elapsed += step;
	}
}

inline bool ranges_overlap(uint64_t aStart, uint64_t aLen, uint64_t bStart, uint64_t bLen) {
	if (aLen == 0ULL || bLen == 0ULL) return false;
	if (aStart > UINT64_MAX - aLen || bStart > UINT64_MAX - bLen) return true;
	const uint64_t aEnd = aStart + aLen;
	const uint64_t bEnd = bStart + bLen;
	return aStart < bEnd && bStart < aEnd;
}

inline uint32_t aligned_pitch_px(uint32_t width) {
	return (width + 63u) & ~63u;
}

// BAR0 byte offset <-> GPU MC address. vramMcBase is MMHUB FB_LOCATION (gmc.vram_start),
// never the BAR0 workspace offset (GarnetDriver::vramBase).
inline bool bar0_off_to_mc(uint64_t vramMcBase, uint64_t bar0Off, uint64_t bar0Limit, uint64_t *mc) {
	if (mc) *mc = 0ULL;
	if (!mc || vramMcBase == 0ULL || bar0Limit == 0ULL) return false;
	if (bar0Off >= bar0Limit) return false;
	if (vramMcBase > UINT64_MAX - bar0Limit) return false;
	*mc = vramMcBase + bar0Off;
	return true;
}

inline bool mc_to_bar0_off(uint64_t vramMcBase, uint64_t mc, uint64_t bytes,
                           uint64_t bar0Limit, uint64_t *off) {
	if (off) *off = 0ULL;
	if (!off || vramMcBase == 0ULL || bar0Limit == 0ULL || bytes == 0ULL) return false;
	if (vramMcBase > UINT64_MAX - bar0Limit) return false;
	if (mc < vramMcBase || mc > UINT64_MAX - bytes) return false;
	const uint64_t rel = mc - vramMcBase;
	if (rel >= bar0Limit || bytes > bar0Limit - rel) return false;
	*off = rel;
	return true;
}

struct BufferLayout {
	uint64_t mcA { 0ULL };
	uint64_t mcB { 0ULL };
	uint64_t frameBytes { 0ULL };
	uint64_t frameBytesB { 0ULL };
	uint64_t vramMcBase { 0ULL };
	uint64_t bar0LimitBytes { 0ULL };
	uint64_t primaryMc { 0ULL };
	uint64_t primaryBytes { 0ULL };
};

inline Status validate_secondary_buffers(const BufferLayout &b, bool allowSingleBuffer = false) {
	if (b.frameBytes == 0ULL || b.frameBytes > kMaxFrameBytes || b.bar0LimitBytes == 0ULL) {
		return Status::InvalidArgs;
	}
	const uint64_t bytesB = (b.frameBytesB != 0ULL) ? b.frameBytesB : b.frameBytes;
	if (bytesB > kMaxFrameBytes) {
		return Status::InvalidArgs;
	}
	const bool checkB = !(allowSingleBuffer && b.mcB == 0ULL);
	if (b.mcA == 0ULL || (b.mcA & (kBufferAlignBytes - 1ULL)) != 0ULL ||
	    (checkB && (b.mcB == 0ULL || (b.mcB & (kBufferAlignBytes - 1ULL)) != 0ULL))) {
		return Status::BufferUnaligned;
	}
	if (b.mcA > UINT64_MAX - b.frameBytes || (checkB && b.mcB > UINT64_MAX - bytesB) ||
	    b.vramMcBase > UINT64_MAX - b.bar0LimitBytes) {
		return Status::BufferOutsideBar0;
	}
	const uint64_t bar0End = b.vramMcBase + b.bar0LimitBytes;
	if (b.mcA < b.vramMcBase || b.mcA + b.frameBytes > bar0End ||
	    (checkB && (b.mcB < b.vramMcBase || b.mcB + bytesB > bar0End))) {
		return Status::BufferOutsideBar0;
	}
	if (checkB && ranges_overlap(b.mcA, b.frameBytes, b.mcB, bytesB)) {
		return Status::BufferOverlapAB;
	}
	if (b.primaryMc != 0ULL && b.primaryBytes != 0ULL) {
		if (ranges_overlap(b.mcA, b.frameBytes, b.primaryMc, b.primaryBytes) ||
		    (checkB && ranges_overlap(b.mcB, bytesB, b.primaryMc, b.primaryBytes))) {
			return Status::BufferPrimaryOverlap;
		}
	}
	return Status::Ok;
}

struct BringupConfig {
	uint32_t pipe { 1u };
	uint32_t otg { 1u };
	uint32_t primaryPipe { 0u };
	uint32_t partnerPipe { kNoPrimaryPipe };
	uint32_t width { 0u };
	uint32_t height { 0u };
	uint32_t pitchPx { 0u };
	uint32_t hTotal { 0u };
	uint32_t vTotal { 0u };
	uint32_t hBlankStart { 0u };
	uint32_t hBlankEnd { 0u };
	uint32_t vBlankStart { 0u };
	uint32_t vBlankEnd { 0u };
	uint32_t pixelClockKhz { 0u };
	uint32_t refClkKhz { kDefaultRefClkKhz };
	uint32_t plannedDetSegs { rdna4det::kDisp2DetSegs };
	uint32_t plannedDetSegsPartner { 0u };
	BufferLayout buffers {};
	bool coldStartPrimary { false };
	const rdna4dml::PipeHubpRegs *dmlHubp { nullptr };
	const rdna4det::HubpTtuTiming *dmlTtu { nullptr };
	const rdna4dml::PipeHubpRegs *dmlHubpPartner { nullptr };
	const rdna4det::HubpTtuTiming *dmlTtuPartner { nullptr };
	uint32_t dchubRefClkKhz { 0u };
	int32_t planeDepth { 0 }; // 0 = ARGB8888 (fmt 8), 1 = ARGB2101010 (fmt 10)
};

struct BringupResult {
	Status   status { Status::InvalidArgs };
	bool     rolledBack { false };
	bool     drainedOk { true }; // true unless DMA drain failed during rollback
	uint64_t observedEarliestMc { 0ULL };
	uint32_t observedDetCur { 0u };
	uint32_t observedHubpCntl { 0u };
	uint32_t observedOptcGlobal { 0u };
};

struct RollbackResult {
	bool drainedOk { false };
	bool detZeroed { false };
	bool mpccIdle { false };
	bool hubpClkOff { false };
};

inline bool wait_hubp_no_outstanding_req(const PlaneHw &hw, uint32_t pipe) {
	const uint32_t reg = kSeg2Hubp0Cntl + pipe * kSeg2HubpStride;
	for (uint32_t i = 0u; i < kPollMaxIters; ++i) {
		const uint32_t v = safe_rd(hw, 2u, reg);
		if (v == 0xFFFFFFFFu) return false;
		if ((v & kHubpNoOutstandingReq) != 0u) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	return false;
}

// Fail-closed rollback: force DPG solid black, blank HUBP, wait for
// HUBP_NO_OUTSTANDING_REQ before allowing buffer release, zero surface addr,
// detach MPC/MPCC, and gate HUBP + DPP clocks.
inline RollbackResult rollback_secondary_plane(const PlaneHw &hw, uint32_t pipe, uint32_t otg,
                                               uint32_t width, uint32_t height,
                                               uint32_t partnerPipe = kNoPrimaryPipe) {
	RollbackResult res {};
	if (pipe >= kNumPipes || otg >= kNumPipes) return res;
	const bool hasPartner = (partnerPipe < kNumPipes && partnerPipe != pipe);
	const uint32_t segW = (hasPartner && (width & 1u) == 0u) ? (width / 2u) : width;

	auto rollbackOne = [&](uint32_t p, uint32_t oppId, bool gateOpp) -> RollbackResult {
		RollbackResult r {};
		const uint32_t hb = p * kSeg2HubpStride;
		const uint32_t db = p * kSeg2DppStride;
		const uint32_t mb = p * kSeg3MpccStride;
		const uint32_t dpgB = oppId * kSeg2DpgStride;
		const uint32_t muxReg = kSeg3MpcOut0Mux + oppId * kSeg3MpcOutStride;

		// 1. Re-enable DPG solid black so the secondary link sees clean black during detach.
		if (segW > 0u && height > 0u) {
			(void)safe_wr(hw, 2u, kSeg2Dpg0ColourR + dpgB, 0u);
			(void)safe_wr(hw, 2u, kSeg2Dpg0ColourG + dpgB, 0u);
			(void)safe_wr(hw, 2u, kSeg2Dpg0ColourB + dpgB, 0u);
			(void)safe_wr(hw, 2u, kSeg2Dpg0Dimensions + dpgB,
			              ((segW & 0x3fffu) << 16) | (height & 0x3fffu));
			(void)safe_wr(hw, 2u, kSeg2Dpg0Control + dpgB, kDpgSolidBlankCtrl);
		}

		// 2. Blank HUBP and wait strictly for HUBP_NO_OUTSTANDING_REQ == 1 before freeing buffers.
		const uint32_t cntl = safe_rd(hw, 2u, kSeg2Hubp0Cntl + hb);
		if (cntl != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, kSeg2Hubp0Cntl + hb, cntl | kHubpBlankEnMask);
		}
		r.drainedOk = wait_hubp_no_outstanding_req(hw, p);

		// 3. Zero primary surface address (HIGH then LOW) only after DMA drain completes.
		if (r.drainedOk) {
			(void)safe_wr(hw, 2u, kSeg2HubpReq0PriAddrHi + hb, 0u);
			(void)safe_wr(hw, 2u, kSeg2HubpReq0PriAddrLo + hb, 0u);

			// 3b. Zero DET<p> while DPPCLK<p> and HUBP<p>_CLK_CNTL are still active
			//     (before Step 5/6 gates clocks) so DCHUBBUB latches DET<p>_SIZE_CURRENT -> 0
			//     on VUPDATE while OTG<otg> is still ticking.
			const uint32_t detReg = rdna4det::kSeg2Det0Ctrl + p;
			const uint32_t detRaw = safe_rd(hw, 2u, detReg);
			if (detRaw != 0xFFFFFFFFu) {
				const uint32_t detReq = detRaw & rdna4det::kDetSizeMask;
				const uint32_t detCur = (detRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
				if (detReq == 0u && detCur == 0u) {
					r.detZeroed = true;
				} else {
					const uint32_t dppEnBit = 1u << (3u * p);
					const uint32_t dppDto = safe_rd(hw, 1u, kSeg1DppClk0DtoParam + p);
					const uint32_t dppCtrl = safe_rd(hw, 1u, kSeg1DppClkCtrl);
					if (dppDto != 0xFFFFFFFFu && (dppDto & 0xFFFFu) == 0u) {
						(void)safe_wr(hw, 1u, kSeg1DppClk0DtoParam + p, kDppClkDtoUnit);
					}
					if (dppCtrl != 0xFFFFFFFFu && (dppCtrl & dppEnBit) == 0u) {
						(void)safe_wr(hw, 1u, kSeg1DppClkCtrl, dppCtrl | dppEnBit);
					}
					const uint32_t hclkPre = safe_rd(hw, 2u, kSeg2Hubp0ClkCntl + hb);
					if (hclkPre != 0xFFFFFFFFu && (hclkPre & kHubpClkEnableMask) != kHubpClkEnableMask) {
						(void)safe_wr(hw, 2u, kSeg2Hubp0ClkCntl + hb, hclkPre | kHubpClkEnableMask);
						if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
					}
					if (safe_wr(hw, 2u, detReg, detRaw & ~rdna4det::kDetSizeMask)) {
						bool detLost = false;
						r.detZeroed = poll_vupdate_adaptive(hw, [&]() {
							const uint32_t cur = safe_rd(hw, 2u, detReg);
							if (cur == 0xFFFFFFFFu) { detLost = true; return false; }
							return ((cur & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 0u;
						}, &detLost);
					}
				}
			}
		}

		// 4. Detach MPC_OUT_MUX and MPCC, then wait for MPCC_STATUS idle+disabled (&7 == 5).
		const uint32_t curMux = safe_rd(hw, 3u, muxReg);
		if (curMux != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 3u, muxReg, (curMux & ~0x0fu) | 0x0fu);
		} else {
			(void)safe_wr(hw, 3u, muxReg, 0x400fu);
		}
		(void)safe_wr(hw, 3u, kSeg3Mpcc0TopSel + mb, 0x0fu);
		(void)safe_wr(hw, 3u, kSeg3Mpcc0BotSel + mb, 0x0fu);
		(void)safe_wr(hw, 3u, kSeg3Mpcc0OppId + mb, 0x0fu);
		const uint32_t mpccCtrl = safe_rd(hw, 3u, kSeg3Mpcc0Control + mb);
		if (mpccCtrl != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 3u, kSeg3Mpcc0Control + mb, mpccCtrl & ~3u);
		}
		for (uint32_t i = 0u; i < kPollMaxIters; ++i) {
			const uint32_t st = safe_rd(hw, 3u, kSeg3Mpcc0Status + mb);
			if (st == 0xFFFFFFFFu) break;
			if ((st & kMpccStatusIdleDisMask) == kMpccStatusIdleDisVal) {
				r.mpccIdle = true;
				break;
			}
			if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
		}

		// 5. Gate HUBP clock and wait for clock-off status bits.
		const uint32_t hclk = safe_rd(hw, 2u, kSeg2Hubp0ClkCntl + hb);
		if (hclk != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, kSeg2Hubp0ClkCntl + hb, hclk & ~kHubpClkEnableMask);
		}
		for (uint32_t i = 0u; i < kLockPollIters; ++i) {
			const uint32_t cur = safe_rd(hw, 2u, kSeg2Hubp0ClkCntl + hb);
			if (cur == 0xFFFFFFFFu) break;
			if ((cur & kHubpClkStatusMask) == 0u) {
				r.hubpClkOff = true;
				break;
			}
			if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
		}

		// 6. Disable DPP_TOP clock, DPPCLK_CTRL bit, and DPPCLK DTO.
		const uint32_t dppTop = safe_rd(hw, 2u, kSeg2DppTop0Control + db);
		if (dppTop != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, kSeg2DppTop0Control + db, dppTop & ~kDppClockEnableBit);
		}
		const uint32_t dppCtrl = safe_rd(hw, 1u, kSeg1DppClkCtrl);
		if (dppCtrl != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 1u, kSeg1DppClkCtrl, dppCtrl & ~(1u << (3u * p)));
		}
		(void)safe_wr(hw, 1u, kSeg1DppClk0DtoParam + p, 0u);
		if (gateOpp) {
			(void)safe_wr(hw, 2u, kSeg2Dpg0Control + dpgB, 0u);
			const uint32_t oppCtl = safe_rd(hw, 2u, kSeg2OppPipe0Control + dpgB);
			if (oppCtl != 0xFFFFFFFFu && (oppCtl & 1u) != 0u) {
				(void)safe_wr(hw, 2u, kSeg2OppPipe0Control + dpgB, oppCtl & ~1u);
			}
		}
		return r;
	};

	res = rollbackOne(pipe, otg, false);
	if (hasPartner) {
		const RollbackResult rPartner = rollbackOne(partnerPipe, partnerPipe, true);
		res.drainedOk &= rPartner.drainedOk;
		res.detZeroed &= rPartner.detZeroed;
		res.mpccIdle &= rPartner.mpccIdle;
		res.hubpClkOff &= rPartner.hubpClkOff;
	}
	return res;
}

inline bool verify_det_within_budget(const PlaneHw &hw, uint32_t pipe,
                                     uint32_t plannedDetSegs, uint32_t *detCurOut) {
	if (detCurOut) *detCurOut = 0u;
	const uint32_t compRaw = safe_rd(hw, 2u, rdna4det::kSeg2CompbufCtrl);
	if (compRaw == 0xFFFFFFFFu || (compRaw & rdna4det::kCompbufCfgErrMask) != 0u) return false;
	const uint32_t compProg = compRaw & rdna4det::kDetSizeMask;
	const uint32_t compCur = (compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	uint32_t totalCur = (compProg > compCur) ? compProg : compCur;

	uint32_t pipeCur = 0u;
	for (uint32_t p = 0u; p < kNumPipes; ++p) {
		const uint32_t det = safe_rd(hw, 2u, rdna4det::kSeg2Det0Ctrl + p);
		if (det == 0xFFFFFFFFu) return false;
		const uint32_t prog = det & rdna4det::kDetSizeMask;
		const uint32_t cur = (det & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
		totalCur += (prog > cur) ? prog : cur;
		if (p == pipe) {
			if (prog != cur) return false;
			pipeCur = cur;
		}
	}
	if (detCurOut) *detCurOut = pipeCur;
	return totalCur <= rdna4det::kHardwareCrbBudgetSegs && pipeCur >= plannedDetSegs;
}

inline bool ensure_pipe_power_domain_on(const PlaneHw &hw, uint32_t pipe) {
	uint32_t status = 0u;
	return hw.rdSeg && hw.wrSeg && rdna4cold::power_plane(hw, pipe, status);
}

inline BringupResult bringup_secondary_plane(const PlaneHw &source, const BringupConfig &cfg) {
	BringupResult res {};
	rdna4cold::Fault fault {};
	rdna4cold::Guard<PlaneHw> guard { source, fault };
	const auto hw = guard.registers();
	const bool primaryBad = cfg.coldStartPrimary
	                            ? (cfg.primaryPipe != kNoPrimaryPipe && cfg.primaryPipe >= kNumPipes)
	                            : (cfg.primaryPipe >= kNumPipes || cfg.pipe == cfg.primaryPipe || cfg.otg == cfg.primaryPipe);
	const bool usePartner = (cfg.partnerPipe != kNoPrimaryPipe);
	const bool partnerBad = usePartner &&
	                        (cfg.partnerPipe >= kNumPipes || cfg.partnerPipe == cfg.pipe ||
	                         cfg.partnerPipe == cfg.otg ||
	                         (cfg.primaryPipe < kNumPipes && cfg.partnerPipe == cfg.primaryPipe) ||
	                         (cfg.width & 1u) != 0u ||
	                         cfg.plannedDetSegsPartner == 0u ||
	                         cfg.plannedDetSegs + cfg.plannedDetSegsPartner > rdna4det::kHardwareCrbBudgetSegs);
	if (!hw.rdSeg || !hw.wrSeg ||
	    cfg.pipe >= kNumPipes || cfg.otg >= kNumPipes || primaryBad || partnerBad ||
	    cfg.width < 640u || cfg.width > 7680u || cfg.height < 480u || cfg.height > 4320u ||
	    cfg.pitchPx < cfg.width || static_cast<uint64_t>(cfg.pitchPx) * 4ULL > kMaxPitchBytes ||
	    cfg.hTotal <= cfg.width || cfg.vTotal <= cfg.height ||
	    cfg.pixelClockKhz == 0u ||
	    cfg.plannedDetSegs == 0u || cfg.plannedDetSegs > rdna4det::kHardwareCrbBudgetSegs ||
	    (cfg.planeDepth != 0 && cfg.planeDepth != 1)) {
		res.status = Status::InvalidArgs;
		return res;
	}

	const uint64_t minBytes = static_cast<uint64_t>(cfg.pitchPx) * 4ULL * static_cast<uint64_t>(cfg.height);
	if (cfg.buffers.frameBytes < minBytes ||
	    (cfg.buffers.frameBytesB != 0ULL && cfg.buffers.frameBytesB < minBytes)) {
		res.status = Status::InvalidArgs;
		return res;
	}
	const Status bufSt = validate_secondary_buffers(cfg.buffers, cfg.coldStartPrimary);
	if (bufSt != Status::Ok) {
		res.status = bufSt;
		return res;
	}

	auto fail = [&](Status st) -> BringupResult {
		res.status = st;
		if (!fault.lost) {
			const RollbackResult rb = rollback_secondary_plane(
			    hw, cfg.pipe, cfg.otg, cfg.width, cfg.height,
			    usePartner ? cfg.partnerPipe : kNoPrimaryPipe);
			res.rolledBack = !fault.lost;
			res.drainedOk = rb.drainedOk;
			if (!rb.drainedOk) res.status = Status::RollbackDrainTimeout;
		}
		if (fault.lost) {
			res.status = Status::MmioUnavailable;
			res.drainedOk = false;
		}
		return res;
	};

	const uint32_t pipeCount = usePartner ? 2u : 1u;
	const uint32_t pipes[2] = { cfg.pipe, cfg.partnerPipe };
	const uint32_t opps[2] = { cfg.otg, cfg.partnerPipe };
	const uint32_t detPlanned[2] = { cfg.plannedDetSegs, cfg.plannedDetSegsPartner };
	const uint32_t segW = usePartner ? (cfg.width / 2u) : cfg.width;
	const uint32_t priHb = (cfg.primaryPipe < kNumPipes)
	                           ? (cfg.primaryPipe * kSeg2HubpStride)
	                           : (cfg.pipe * kSeg2HubpStride);
	const uint32_t ob = cfg.otg * kSeg2OtgStride;
	const uint32_t odmB = cfg.otg * rdna4det::kSeg2OdmStride;

	// 0..3. Power on pipe domain, enable DPP/HUBP clocks, and blank HUBP on every active pipe.
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		const uint32_t p = pipes[idx];
		const uint32_t hb = p * kSeg2HubpStride;
		if (!ensure_pipe_power_domain_on(hw, p)) {
			if (idx == 0u) {
				res.status = fault.lost ? Status::MmioUnavailable : Status::DomainPowerFailed;
				return res;
			}
			return fail(Status::DomainPowerFailed);
		}
		const uint32_t dppCtrl = safe_rd(hw, 1u, kSeg1DppClkCtrl);
		if (dppCtrl == 0xFFFFFFFFu) {
			if (idx == 0u) {
				res.status = fault.lost ? Status::MmioUnavailable : Status::ClockFailed;
				return res;
			}
			return fail(Status::ClockFailed);
		}
		if (!safe_wr(hw, 1u, kSeg1DppClk0DtoParam + p, kDppClkDtoUnit) ||
		    !safe_wr(hw, 1u, kSeg1DppClkCtrl, dppCtrl | (1u << (3u * p)))) {
			return fail(Status::ClockFailed);
		}
		const uint32_t blankVal = kHubpBlankEnMask |
		                          ((cfg.otg << kHubpVtgSelShift) & kHubpVtgSelMask) |
		                          kHubpUnderflowClear;
		if (!safe_wr(hw, 2u, kSeg2Hubp0Cntl + hb, blankVal)) {
			return fail(Status::BlankTimeout);
		}
		bool blanked = false;
		for (uint32_t i = 0u; i < kLockPollIters; ++i) {
			const uint32_t v = safe_rd(hw, 2u, kSeg2Hubp0Cntl + hb);
			if (v == 0xFFFFFFFFu) break;
			if ((v & kHubpBlankEnMask) != 0u) {
				blanked = true;
				break;
			}
			if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
		}
		if (!blanked) return fail(Status::BlankTimeout);
		const uint32_t hclkPrev = safe_rd(hw, 2u, kSeg2Hubp0ClkCntl + hb);
		if (hclkPrev == 0xFFFFFFFFu ||
		    !safe_wr(hw, 2u, kSeg2Hubp0ClkCntl + hb, hclkPrev | kHubpClkEnableMask)) {
			return fail(Status::ClockFailed);
		}
	}
	if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	const uint32_t wmUrgA = safe_rd(hw, 2u, rdna4det::kSeg2WmUrgA);
	if (wmUrgA != 0xFFFFFFFFu) {
		(void)safe_wr(hw, 2u, rdna4det::kSeg2WmUrgA, wmUrgA);
	}

	// 4. Program HUBP / HUBPREQ / CNVC / DSCL (unity bypass) + CM + OPP/DPG.
	// Mirror live primary HUBP VM system aperture & L1 TLB control so the new HUBP(s)
	// fetch from the exact same VRAM MC address space. On cold-start primary bringup
	// (no live primary pipe), fall back to pipe 0 or synthesize from VRAM MC base/limit.
	uint32_t vmLo = safe_rd(hw, 2u, kSeg2HubpReq0VmAperLo + priHb);
	uint32_t vmHi = safe_rd(hw, 2u, kSeg2HubpReq0VmAperHi + priHb);
	uint32_t vmTlb = safe_rd(hw, 2u, kSeg2HubpReq0VmL1Tlb + priHb);
	if (cfg.coldStartPrimary && cfg.primaryPipe == kNoPrimaryPipe) {
		if ((vmLo == 0u && vmHi == 0u) && cfg.pipe != 0u) {
			const uint32_t p0Lo = safe_rd(hw, 2u, kSeg2HubpReq0VmAperLo);
			const uint32_t p0Hi = safe_rd(hw, 2u, kSeg2HubpReq0VmAperHi);
			const uint32_t p0Tlb = safe_rd(hw, 2u, kSeg2HubpReq0VmL1Tlb);
			if (p0Lo != 0xFFFFFFFFu && p0Hi != 0xFFFFFFFFu && (p0Lo != 0u || p0Hi != 0u)) {
				vmLo = p0Lo;
				vmHi = p0Hi;
				if (p0Tlb != 0xFFFFFFFFu) vmTlb = p0Tlb;
			}
		}
		if ((vmLo == 0u && vmHi == 0u) && cfg.buffers.bar0LimitBytes > 0ULL) {
			vmLo = static_cast<uint32_t>((cfg.buffers.vramMcBase >> 18) & 0x3FFFFFFFu);
			vmHi = static_cast<uint32_t>(((cfg.buffers.vramMcBase + cfg.buffers.bar0LimitBytes - 1ULL) >> 18) & 0x3FFFFFFFu);
			if (vmTlb == 0xFFFFFFFFu) vmTlb = 0u;
		}
	}
	if (vmLo == 0xFFFFFFFFu || vmHi == 0xFFFFFFFFu || vmTlb == 0xFFFFFFFFu) {
		return fail(Status::ProgrammingFailed);
	}

	const uint32_t pixFmt = (cfg.planeDepth == 1) ? 10u : 8u; // ARGB2101010 or ARGB8888
	rdna4modeset::ResizeIo rio {};
	rio.cookie = hw.cookie;
	rio.rdSeg = hw.rdSeg;
	rio.wrSeg = hw.wrSeg;
	rio.delayUs = hw.delayUs;

	const uint32_t addrCfg = (cfg.pipe != 0u) ? safe_rd(hw, 2u, kSeg2Hubp0AddrConfig) : 0u;
	const uint32_t effAddrCfg = (addrCfg != 0xFFFFFFFFu) ? addrCfg : 0u;
	bool progOk = true;
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		const uint32_t p = pipes[idx];
		const uint32_t oppId = opps[idx];
		const uint32_t hb = p * kSeg2HubpStride;
		const uint32_t db = p * kSeg2DppStride;
		const uint32_t dpgB = oppId * kSeg2DpgStride;
		const uint32_t vpX = idx * segW;
		const rdna4dml::PipeHubpRegs *pHubp =
		    (idx == 0u) ? cfg.dmlHubp : (cfg.dmlHubpPartner ? cfg.dmlHubpPartner : cfg.dmlHubp);
		const rdna4det::HubpTtuTiming *pTtu =
		    (idx == 0u) ? cfg.dmlTtu : (cfg.dmlTtuPartner ? cfg.dmlTtuPartner : cfg.dmlTtu);

		progOk &= safe_wr(hw, 2u, kSeg2HubpReq0VmAperLo + hb, vmLo);
		progOk &= safe_wr(hw, 2u, kSeg2HubpReq0VmAperHi + hb, vmHi);
		progOk &= safe_wr(hw, 2u, kSeg2HubpReq0VmL1Tlb + hb, vmTlb);
		progOk &= safe_wr(hw, 2u, kSeg2Hubp0SurfConfig + hb, pixFmt);
		progOk &= safe_wr(hw, 2u, kSeg2Hubp0AddrConfig + hb, effAddrCfg);
		progOk &= safe_wr(hw, 2u, kSeg2Hubp0TilingConfig + hb, 0x80u); // linear SW_MODE=0
		progOk &= safe_wr(hw, 2u, kSeg2HubpReq0Vmid + hb, 0u);
		progOk &= safe_wr(hw, 2u, kSeg2HubpReq0SurfCtrl + hb, 0u);
		const uint32_t flipCtrlCur = safe_rd(hw, 2u, kSeg2HubpReq0FlipCtrl + hb);
		const uint32_t flipCtrlVal = (flipCtrlCur != 0xFFFFFFFFu)
		                                 ? (flipCtrlCur & kFlipPendingDelayMask)
		                                 : 0u;
		progOk &= safe_wr(hw, 2u, kSeg2HubpReq0FlipCtrl + hb, flipCtrlVal);
		// Initialize standard non-swapped ARGB crossbar before DML RMW of plane1BaseAddress.
		progOk &= safe_wr(hw, 2u, kSeg2HubpRet0Control + hb, 0x00e40000u);
		progOk &= rdna4modeset::programHubpGeometryAndDlgLocked(
		    rio, p, vpX, 0u, segW, cfg.height, cfg.pitchPx,
		    cfg.hTotal, cfg.hBlankEnd, cfg.vBlankEnd,
		    cfg.pixelClockKhz, cfg.dchubRefClkKhz,
		    pHubp, pTtu);

		// Enable DPP_TOP clock before reading or programming clock-gated DSCL/CM registers.
		const uint32_t dppTop = safe_rd(hw, 2u, kSeg2DppTop0Control + db);
		if (dppTop == 0xFFFFFFFFu || !safe_wr(hw, 2u, kSeg2DppTop0Control + db, dppTop | kDppClockEnableBit)) {
			return fail(Status::ProgrammingFailed);
		}
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
		const uint32_t cmCtl = safe_rd(hw, 2u, kSeg2Cm0Control + db);
		const uint32_t cmHdrMult = safe_rd(hw, 2u, kSeg2Cm0HdrMultCoef + db);
		if (cmCtl == 0xFFFFFFFFu || cmHdrMult == 0xFFFFFFFFu) {
			return fail(Status::ProgrammingFailed);
		}
		progOk &= safe_wr(hw, 2u, kSeg2Cnvc0PixFmt + db, pixFmt);
		progOk &= safe_wr(hw, 2u, kSeg2Cnvc0FmtCntl + db, 0x24000100u);
		if (cfg.planeDepth == 1) {
			progOk &= safe_wr(hw, 2u, kSeg2Cnvc0Alpha2BitLut + db, 0xffaa5500u);
		}
		progOk &= safe_wr(hw, 2u, kSeg2Cnvc0PreCscMode + db, 0u);
		progOk &= rdna4modeset::programDsclUnityBypass(
		    rio, p, segW, cfg.height,
		    cfg.hBlankStart, cfg.hBlankEnd, cfg.vBlankStart, cfg.vBlankEnd);
		// Initialize DPP CM sub-blocks to identity before clearing CM_BYPASS so cursor
		// composition (CM_CUR0) and CM_POST_CSC work deterministically on every pipe.
		bool cmInitOk = true;
		cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0PostCscCntl + db, 0u);
		cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0BiasCrR + db, 0u);
		cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0BiasYgCbB + db, 0u);
		cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0Dealpha + db, 0u);
		cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0CoefFormat + db, 0u);
		cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0GamcorCntl + db, 0u);
		cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0HdrMultCoef + db,
		                    (cmHdrMult & ~kCmHdrMultMask) | kCmHdrMultOne);
		if (cmInitOk) {
			cmInitOk &= safe_wr(hw, 2u, kSeg2Cm0Control + db, cmCtl & ~kCmControlBypassBit);
		}
		progOk &= cmInitOk;

		// Enable OPP pipe clock before programming DPG solid blank.
		const uint32_t oppCtl = safe_rd(hw, 2u, kSeg2OppPipe0Control + dpgB);
		if (oppCtl == 0xFFFFFFFFu || !safe_wr(hw, 2u, kSeg2OppPipe0Control + dpgB, oppCtl | 1u)) {
			return fail(Status::ProgrammingFailed);
		}
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
		progOk &= safe_wr(hw, 2u, kSeg2Dpg0ColourR + dpgB, 0u);
		progOk &= safe_wr(hw, 2u, kSeg2Dpg0ColourG + dpgB, 0u);
		progOk &= safe_wr(hw, 2u, kSeg2Dpg0ColourB + dpgB, 0u);
		progOk &= safe_wr(hw, 2u, kSeg2Dpg0Dimensions + dpgB,
		                  ((segW & 0x3fffu) << 16) | (cfg.height & 0x3fffu));
		progOk &= safe_wr(hw, 2u, kSeg2Dpg0Control + dpgB, kDpgSolidBlankCtrl);
	}
	if (!progOk) return fail(Status::ProgrammingFailed);

	// 5. Under atomic OTG_MASTER_UPDATE_LOCK: ADDR + MPCC + MPC_OUT_MUX + UNBLANK.
	const uint32_t g2 = safe_rd(hw, 2u, kSeg2Otg0GlobalCtrl2 + ob);
	uint32_t mpccCtlPrev[2] { 0u, 0u };
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		mpccCtlPrev[idx] = safe_rd(hw, 3u, kSeg3Mpcc0Control + pipes[idx] * kSeg3MpccStride);
	}
	const uint32_t otgVStartup = safe_rd(hw, 2u, rdna4modeset::kSeg2Otg0VStartup + ob);
	const uint32_t otgVUpdate  = safe_rd(hw, 2u, rdna4modeset::kSeg2Otg0VUpdate + ob);
	const uint32_t otgVReady   = safe_rd(hw, 2u, rdna4modeset::kSeg2Otg0VReady + ob);
	if (g2 == 0xFFFFFFFFu || mpccCtlPrev[0] == 0xFFFFFFFFu ||
	    (usePartner && mpccCtlPrev[1] == 0xFFFFFFFFu) ||
	    otgVStartup == 0xFFFFFFFFu || otgVUpdate == 0xFFFFFFFFu || otgVReady == 0xFFFFFFFFu) {
		return fail(Status::LockTimeout);
	}
	const uint32_t vStartupLines = otgVStartup & 0x7fffu;
	const uint32_t vUpdOffPx     = otgVUpdate & 0xffffu;
	const uint32_t vUpdWidthPx   = (otgVUpdate >> 16) & 0xffffu;
	const uint32_t vReadyOffPx   = otgVReady & 0xffffu;
	bool vreadyAfterVsync = false;
	if (vStartupLines > 0u && cfg.hTotal > 0u) {
		const uint32_t linesDelta = (vReadyOffPx + vUpdWidthPx + vUpdOffPx) / cfg.hTotal;
		vreadyAfterVsync = (vStartupLines <= linesDelta) ||
		                   ((vStartupLines - linesDelta) <= cfg.vBlankEnd);
	}
	const uint32_t g2Next = (g2 & ~kOtgLockSelMask) | ((cfg.otg << kOtgLockSelShift) & kOtgLockSelMask);
	if (!safe_wr(hw, 2u, kSeg2Otg0GlobalCtrl2 + ob, g2Next) ||
	    !safe_wr(hw, 2u, kSeg2Otg0MasterLock + ob, 1u)) {
		return fail(Status::LockTimeout);
	}
	bool locked = false;
	for (uint32_t i = 0u; i < kLockPollIters; ++i) {
		const uint32_t lv = safe_rd(hw, 2u, kSeg2Otg0MasterLock + ob);
		if (lv == 0xFFFFFFFFu) break;
		if ((lv & kOtgLockStatusMask) != 0u) {
			locked = true;
			break;
		}
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	if (!locked) {
		(void)safe_wr(hw, 2u, kSeg2Otg0MasterLock + ob, 0u);
		return fail(Status::LockTimeout);
	}

	const uint32_t hubpRunCntl =
	    ((cfg.otg << kHubpVtgSelShift) & kHubpVtgSelMask) |
	    (vreadyAfterVsync ? kHubpVreadyAtOrAfterBit : 0u);
	bool commitOk = true;
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		const uint32_t p = pipes[idx];
		const uint32_t oppId = opps[idx];
		const uint32_t hb = p * kSeg2HubpStride;
		const uint32_t mb = p * kSeg3MpccStride;
		const uint32_t muxReg = kSeg3MpcOut0Mux + oppId * kSeg3MpcOutStride;
		const uint32_t denormReg = kSeg3MpcOut0Denorm + oppId * kSeg3MpcOutStride;
		const uint32_t cscReg = kSeg3MpcOut0CscMode + oppId * kSeg3MpcOutCscStride;
		// HIGH before LOW (LOW triggers HUBP double-buffer commit).
		commitOk &= safe_wr(hw, 2u, kSeg2HubpReq0PriAddrHi + hb,
		                    static_cast<uint32_t>((cfg.buffers.mcA >> 32) & 0xFFFFULL));
		commitOk &= safe_wr(hw, 2u, kSeg2HubpReq0PriAddrLo + hb,
		                    static_cast<uint32_t>(cfg.buffers.mcA & 0xFFFFFFFFULL));
		commitOk &= safe_wr(hw, 3u, kSeg3Mpcc0TopSel + mb, p & 0x0fu);
		commitOk &= safe_wr(hw, 3u, kSeg3Mpcc0BotSel + mb, 0x0fu);
		commitOk &= safe_wr(hw, 3u, kSeg3Mpcc0OppId + mb, oppId & 0x0fu);
		commitOk &= safe_wr(hw, 3u, kSeg3Mpcc0Control + mb, (mpccCtlPrev[idx] & ~3u) | 1u);
		commitOk &= safe_wr(hw, 3u, kSeg3Mpcc0UpdateLockSel + mb, cfg.otg & 0x0fu);
		commitOk &= safe_wr(hw, 3u, muxReg, 0x4100u | (p & 0x0fu));
		commitOk &= safe_wr(hw, 3u, denormReg, 0x00fff000u);
		commitOk &= safe_wr(hw, 3u, cscReg, 0u);
		// Unblank HUBP (clear BLANK_EN while preserving VTG_SEL, VREADY_AT_OR_AFTER_VSYNC, and pulsing underflow clear).
		commitOk &= safe_wr(hw, 2u, kSeg2Hubp0Cntl + hb, hubpRunCntl | kHubpUnderflowClear);
		commitOk &= safe_wr(hw, 2u, kSeg2Hubp0Cntl + hb, hubpRunCntl);
	}
	// Always unlock OTG_MASTER_UPDATE_LOCK even if a write failed.
	commitOk &= safe_wr(hw, 2u, kSeg2Otg0MasterLock + ob, 0u);
	if (!commitOk) return fail(Status::ProgrammingFailed);

	// 6a..6c. Verify FLIP_PENDING == 0, EARLIEST_INUSE == mcA, and DET_CUR on every active pipe.
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		const uint32_t p = pipes[idx];
		const uint32_t hb = p * kSeg2HubpStride;
		const bool flipSettled = poll_vupdate_adaptive(hw, [&]() {
			const uint32_t fc = safe_rd(hw, 2u, kSeg2HubpReq0FlipCtrl + hb);
			return fc != 0xFFFFFFFFu && (fc & kFlipPendingMask) == 0u;
		}, &fault.lost);
		if (!flipSettled) return fail(Status::FlipPendingTimeout);

		const bool earliestOk = poll_vupdate_adaptive(hw, [&]() {
			const uint32_t lo = safe_rd(hw, 2u, kSeg2HubpReq0EarliestLo + hb);
			const uint32_t hi = safe_rd(hw, 2u, kSeg2HubpReq0EarliestHi + hb);
			if (lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu) return false;
			const uint64_t curMc = (static_cast<uint64_t>(hi & 0xFFFFu) << 32) | lo;
			res.observedEarliestMc = curMc;
			return curMc == cfg.buffers.mcA;
		}, &fault.lost);
		if (!earliestOk) return fail(Status::EarliestMismatch);

		uint32_t pipeDetCur = 0u;
		const bool detOk = poll_vupdate_adaptive(hw, [&]() {
			return verify_det_within_budget(hw, p, detPlanned[idx], &pipeDetCur);
		}, &fault.lost);
		if (idx == 0u) res.observedDetCur = pipeDetCur;
		if (!detOk) return fail(Status::DetBudgetMismatch);
	}

	// 7. Disable DPG and confirm DPG_DOUBLE_BUFFER_PENDING == 0 on every active OPP BEFORE
	// checking live underflow so HUBP->DPP->MPC->OPP->OPTC scanout is verified live.
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		const uint32_t dpgB = opps[idx] * kSeg2DpgStride;
		if (!safe_wr(hw, 2u, kSeg2Dpg0Control + dpgB, 0u)) {
			return fail(Status::DpgPendingTimeout);
		}
		const bool dpgClear = poll_vupdate_adaptive(hw, [&]() {
			const uint32_t st = safe_rd(hw, 2u, kSeg2Dpg0Status + dpgB);
			return st != 0xFFFFFFFFu && (st & kDpgPendingMask) == 0u;
		}, &fault.lost);
		if (!dpgClear) return fail(Status::DpgPendingTimeout);
	}

	// 8. Clear transition latches and verify zero HUBP underflow/seg-alloc error and zero OPTC
	// underflow on the live unblanked scanout path (never touching OPTC bit 0 SOFT_RESET).
	const uint32_t optcReg = rdna4det::kSeg2Optc0Global + odmB;
	const uint32_t optcBefore = safe_rd(hw, 2u, optcReg);
	if (optcBefore == 0xFFFFFFFFu || (optcBefore & rdna4det::kOptcSoftResetBit) != 0u) {
		return fail(Status::UnderflowDetected);
	}
	const uint32_t optcBase = optcBefore & ~rdna4det::kOptcWriteClearMask;
	if (!safe_wr(hw, 2u, optcReg, optcBase | rdna4det::kOptcUnderflowClear) ||
	    !safe_wr(hw, 2u, optcReg, optcBase)) {
		return fail(Status::UnderflowDetected);
	}
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		const uint32_t hb = pipes[idx] * kSeg2HubpStride;
		if (!safe_wr(hw, 2u, kSeg2Hubp0Cntl + hb, hubpRunCntl | kHubpUnderflowClear) ||
		    !safe_wr(hw, 2u, kSeg2Hubp0Cntl + hb, hubpRunCntl)) {
			return fail(Status::UnderflowDetected);
		}
	}
	if (hw.delayUs) hw.delayUs(hw.cookie, kUnderflowDwellUs);

	const uint32_t optcAfter = safe_rd(hw, 2u, optcReg);
	res.observedOptcGlobal = optcAfter;
	if (optcAfter == 0xFFFFFFFFu ||
	    (optcAfter & (rdna4det::kOptcUnderflowMask | rdna4det::kOptcSoftResetBit)) != 0u) {
		return fail(Status::UnderflowDetected);
	}
	for (uint32_t idx = 0u; idx < pipeCount; ++idx) {
		const uint32_t hubpAfter = safe_rd(hw, 2u, kSeg2Hubp0Cntl + pipes[idx] * kSeg2HubpStride);
		if (idx == 0u) res.observedHubpCntl = hubpAfter;
		if (hubpAfter == 0xFFFFFFFFu ||
		    (hubpAfter & (kHubpUnderflowMask | kHubpSegAllocErrMask)) != 0u) {
			res.observedHubpCntl = hubpAfter;
			return fail(Status::UnderflowDetected);
		}
	}

	if (fault.lost) return fail(Status::MmioUnavailable);
	res.status = Status::Ok;
	res.rolledBack = false;
	res.drainedOk = true;
	return res;
}

inline bool flip_secondary_plane(const PlaneHw &hw, uint32_t pipe, uint64_t targetMc) {
	if (pipe >= kNumPipes || targetMc == 0ULL || (targetMc & (kBufferAlignBytes - 1ULL)) != 0ULL) {
		return false;
	}
	const uint32_t hb = pipe * kSeg2HubpStride;
	if (!safe_wr(hw, 2u, kSeg2HubpReq0PriAddrHi + hb, static_cast<uint32_t>((targetMc >> 32) & 0xFFFFULL)) ||
	    !safe_wr(hw, 2u, kSeg2HubpReq0PriAddrLo + hb, static_cast<uint32_t>(targetMc & 0xFFFFFFFFULL))) {
		return false;
	}
	bool mmioLost = false;
	return poll_vupdate_adaptive(hw, [&]() {
		const uint32_t fc = safe_rd(hw, 2u, kSeg2HubpReq0FlipCtrl + hb);
		const uint32_t lo = safe_rd(hw, 2u, kSeg2HubpReq0EarliestLo + hb);
		const uint32_t hi = safe_rd(hw, 2u, kSeg2HubpReq0EarliestHi + hb);
		if (fc == 0xFFFFFFFFu || lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu) {
			mmioLost = true;
			return false;
		}
		if ((fc & kFlipPendingMask) != 0u) return false;
		const uint64_t cur = (static_cast<uint64_t>(hi & 0xFFFFu) << 32) | lo;
		return cur == targetMc;
	}, &mmioLost);
}

inline bool set_secondary_plane_blank(const PlaneHw &hw, uint32_t pipe, bool blank,
                                      uint32_t partnerPipe = kNoPrimaryPipe) {
	if (pipe >= kNumPipes) return false;
	auto blankOne = [&](uint32_t p) -> bool {
		const uint32_t reg = kSeg2Hubp0Cntl + p * kSeg2HubpStride;
		const uint32_t cur = safe_rd(hw, 2u, reg);
		if (cur == 0xFFFFFFFFu) return false;
		const uint32_t next = blank ? (cur | kHubpBlankEnMask) : (cur & ~kHubpBlankEnMask);
		if (!safe_wr(hw, 2u, reg, next)) return false;
		return blank ? wait_hubp_no_outstanding_req(hw, p) : true;
	};
	bool ok = blankOne(pipe);
	if (partnerPipe < kNumPipes && partnerPipe != pipe) {
		ok &= blankOne(partnerPipe);
	}
	return ok;
}

} // namespace rdna4secplane
