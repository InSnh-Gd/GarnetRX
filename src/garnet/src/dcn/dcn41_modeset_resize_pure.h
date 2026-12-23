// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// dcn41_modeset_resize_pure.h: DCN 4.01 physical resolution switching helpers —
// DPG blank/dimensions/unblank, HUBP/HUBPREQ surface pitch/viewport/DLG/TTU
// programming, DSCL 1:1 unity bypass reset, 2:1 ODM combine setup/teardown
// inside the 21-segment CRB budget, and atomic rollback snapshots.
#pragma once

#include <stdint.h>

#include "dcn41_det_pure.h"
#include "dcn41_dml21_bridge.h"
#include "dcn41_hazard_pure.h"

namespace rdna4modeset {

// ---- DCN 4.01 DCCG / HUBP / DPP / DSCL / DPG / OPP / MPC register offsets ----
// Segment 1 (BASE_IDX 1, default 0x00c0)
constexpr uint32_t kSeg1DppClk0DtoParam     = 0x0099u; // DPPCLK0_DTO_PARAM (stride 1)
constexpr uint32_t kSeg1DppClkCtrl          = 0x00a8u; // DPPCLK_CTRL
constexpr uint32_t kSeg1DccgGateDisable6    = 0x00a9u; // DCCG_GATE_DISABLE_CNTL6
constexpr uint32_t kDppClkDtoUnit           = 0x00ff00ffu;

// Segment 2 (BASE_IDX 2, default 0x34c0) — HUBP / HUBPREQ (stride 0x00dc)
constexpr uint32_t kSeg2Hubp0AddrConfig     = 0x05e6u; // HUBP0_DCSURF_ADDR_CONFIG
constexpr uint32_t kSeg2Hubp0TilingConfig   = 0x05e7u; // HUBP0_DCSURF_TILING_CONFIG
constexpr uint32_t kSeg2Hubp0PriVpStart     = 0x05e9u; // HUBP0_DCSURF_PRI_VIEWPORT_START
constexpr uint32_t kSeg2Hubp0PriVpDim       = 0x05ebu; // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION
constexpr uint32_t kSeg2Hubp0PriVpStartC    = 0x05ecu; // HUBP0_DCSURF_PRI_VIEWPORT_START_C
constexpr uint32_t kSeg2Hubp0PriVpDimC      = 0x05edu; // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION_C
constexpr uint32_t kSeg2Hubp0SecVpStart     = 0x05eeu; // HUBP0_DCSURF_SEC_VIEWPORT_START
constexpr uint32_t kSeg2Hubp0SecVpDim       = 0x05efu; // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION
constexpr uint32_t kSeg2Hubp0SecVpStartC    = 0x05f0u; // HUBP0_DCSURF_SEC_VIEWPORT_START_C
constexpr uint32_t kSeg2Hubp0SecVpDimC      = 0x05f1u; // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION_C
constexpr uint32_t kSeg2Hubp0ReqSizeCfg     = 0x05f2u; // HUBP0_DCHUBP_REQ_SIZE_CONFIG
constexpr uint32_t kSeg2Hubp0ReqSizeCfgC    = 0x05f3u; // HUBP0_DCHUBP_REQ_SIZE_CONFIG_C
constexpr uint32_t kSeg2Hubp0ClkCntl        = 0x05f5u; // HUBP0_HUBP_CLK_CNTL
constexpr uint32_t kSeg2Hubp0DebugDb        = 0x05fcu; // HUBP0_HUBPREQ_DEBUG_DB
constexpr uint32_t kSeg2HubpReq0SurfPitch   = 0x0607u; // HUBPREQ0_DCSURF_SURFACE_PITCH
constexpr uint32_t kSeg2HubpReq0SurfPitchC  = 0x0608u; // HUBPREQ0_DCSURF_SURFACE_PITCH_C
constexpr uint32_t kSeg2HubpReq0Vmid        = 0x0609u; // HUBPREQ0_VMID_SETTINGS_0
constexpr uint32_t kSeg2HubpReq0PriAddrLo   = 0x060au; // HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS
constexpr uint32_t kSeg2HubpReq0PriAddrHi   = 0x060bu; // HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH
constexpr uint32_t kSeg2HubpReq0SurfCtrl    = 0x0612u; // HUBPREQ0_DCSURF_SURFACE_CONTROL
constexpr uint32_t kSeg2HubpReq0FlipCtrl    = 0x0613u; // HUBPREQ0_DCSURF_FLIP_CONTROL
constexpr uint32_t kSeg2HubpReq0ExpMode     = 0x0620u; // HUBPREQ0_DCN_EXPANSION_MODE
constexpr uint32_t kSeg2HubpReq0GlobalTtu   = 0x0622u; // HUBPREQ0_DCN_GLOBAL_TTU_CNTL
constexpr uint32_t kSeg2HubpReq0Prefetch    = 0x063fu; // HUBPREQ0_PREFETCH_SETTINGS
constexpr uint32_t kSeg2HubpReq0PrefetchC   = 0x0640u; // HUBPREQ0_PREFETCH_SETTINGS_C
constexpr uint32_t kSeg2HubpReq0Vblank0     = 0x0641u; // HUBPREQ0_VBLANK_PARAMETERS_0
constexpr uint32_t kSeg2HubpReq0Vblank3     = 0x0644u; // HUBPREQ0_VBLANK_PARAMETERS_3
constexpr uint32_t kSeg2HubpReq0Flip0       = 0x0646u; // HUBPREQ0_FLIP_PARAMETERS_0
constexpr uint32_t kSeg2HubpReq0Flip1       = 0x0647u; // HUBPREQ0_FLIP_PARAMETERS_1
constexpr uint32_t kSeg2HubpReq0Flip2       = 0x0648u; // HUBPREQ0_FLIP_PARAMETERS_2
constexpr uint32_t kSeg2HubpReq0Nom0        = 0x0649u; // HUBPREQ0_NOM_PARAMETERS_0
constexpr uint32_t kSeg2HubpReq0Nom4        = 0x064du; // HUBPREQ0_NOM_PARAMETERS_4
constexpr uint32_t kSeg2HubpReq0Nom5        = 0x064eu; // HUBPREQ0_NOM_PARAMETERS_5
constexpr uint32_t kSeg2HubpReq0DrqLimit    = 0x0655u; // HUBPREQ0_DST_Y_DELTA_DRQ_LIMIT

// Segment 2 — DPP / DSCL (stride 0x016b)
constexpr uint32_t kSeg2DppTop0Control      = 0x0cc5u; // DPP_TOP0_DPP_CONTROL
constexpr uint32_t kSeg2Dscl0SclMode        = 0x0d08u; // DSCL0_SCL_MODE
constexpr uint32_t kSeg2Dscl0TapCtrl        = 0x0d09u; // DSCL0_SCL_TAP_CONTROL
constexpr uint32_t kSeg2Dscl0Control        = 0x0d0au; // DSCL0_DSCL_CONTROL
constexpr uint32_t kSeg2Dscl02TapCtrl       = 0x0d0bu; // DSCL0_DSCL_2TAP_CONTROL
constexpr uint32_t kSeg2Dscl0HRatio         = 0x0d0du; // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO
constexpr uint32_t kSeg2Dscl0HInit          = 0x0d0eu; // DSCL0_SCL_HORZ_FILTER_INIT
constexpr uint32_t kSeg2Dscl0HRatioC        = 0x0d0fu; // DSCL0_SCL_HORZ_FILTER_SCALE_RATIO_C
constexpr uint32_t kSeg2Dscl0HInitC         = 0x0d10u; // DSCL0_SCL_HORZ_FILTER_INIT_C
constexpr uint32_t kSeg2Dscl0VRatio         = 0x0d11u; // DSCL0_SCL_VERT_FILTER_SCALE_RATIO
constexpr uint32_t kSeg2Dscl0VInit          = 0x0d12u; // DSCL0_SCL_VERT_FILTER_INIT
constexpr uint32_t kSeg2Dscl0VInitBot       = 0x0d13u; // DSCL0_SCL_VERT_FILTER_INIT_BOT
constexpr uint32_t kSeg2Dscl0VRatioC        = 0x0d14u; // DSCL0_SCL_VERT_FILTER_SCALE_RATIO_C
constexpr uint32_t kSeg2Dscl0VInitC         = 0x0d15u; // DSCL0_SCL_VERT_FILTER_INIT_C
constexpr uint32_t kSeg2Dscl0VInitBotC      = 0x0d16u; // DSCL0_SCL_VERT_FILTER_INIT_BOT_C
constexpr uint32_t kSeg2Dscl0Autocal        = 0x0d19u; // DSCL0_DSCL_AUTOCAL
constexpr uint32_t kSeg2Dscl0OverscanLR     = 0x0d1au; // DSCL0_DSCL_EXT_OVERSCAN_LEFT_RIGHT
constexpr uint32_t kSeg2Dscl0OverscanTB     = 0x0d1bu; // DSCL0_DSCL_EXT_OVERSCAN_TOP_BOTTOM
constexpr uint32_t kSeg2Dscl0OtgHBlank      = 0x0d1cu; // DSCL0_OTG_H_BLANK
constexpr uint32_t kSeg2Dscl0OtgVBlank      = 0x0d1du; // DSCL0_OTG_V_BLANK
constexpr uint32_t kSeg2Dscl0RecoutStart    = 0x0d1eu; // DSCL0_RECOUT_START
constexpr uint32_t kSeg2Dscl0RecoutSize     = 0x0d1fu; // DSCL0_RECOUT_SIZE
constexpr uint32_t kSeg2Dscl0MpcSize        = 0x0d20u; // DSCL0_MPC_SIZE
constexpr uint32_t kSeg2Dscl0LbMemoryCtrl   = 0x0d22u; // DSCL0_LB_MEMORY_CTRL
constexpr uint32_t kSeg2Dscl0EasfHMode      = 0x0d28u; // DSCL0_DSCL_EASF_H_MODE
constexpr uint32_t kSeg2Dscl0EasfVMode      = 0x0d29u; // DSCL0_DSCL_EASF_V_MODE
constexpr uint32_t kSeg2DppStride           = 0x016bu;

// Segment 2 — FMT / DPG / OPP / OTG global control
constexpr uint32_t kSeg2Fmt0DynExpCntl      = 0x183fu; // FMT0_FMT_DYNAMIC_EXP_CNTL (abs 0x4cff, stride 0x5a)
constexpr uint32_t kSeg2Fmt0BitDepthCntl    = 0x1841u; // FMT0_FMT_BIT_DEPTH_CONTROL (0x1841, 0x189b, 0x18f5, 0x194f)
constexpr uint32_t kSeg2FmtStride           = 0x005au; // FMT instance stride
constexpr uint32_t kSeg2Dpg0Control         = 0x1854u; // DPG0_DPG_CONTROL (stride 0x5a)
constexpr uint32_t kSeg2Dpg0RampCtrl        = 0x1855u; // DPG0_DPG_RAMP_CONTROL
constexpr uint32_t kSeg2Dpg0Dimensions      = 0x1856u; // DPG0_DPG_DIMENSIONS
constexpr uint32_t kSeg2Dpg0ColourR         = 0x1857u; // DPG0_DPG_COLOUR_R_CR
constexpr uint32_t kSeg2Dpg0ColourG         = 0x1858u; // DPG0_DPG_COLOUR_G_Y
constexpr uint32_t kSeg2Dpg0ColourB         = 0x1859u; // DPG0_DPG_COLOUR_B_CB
constexpr uint32_t kSeg2Dpg0OffsetSeg       = 0x185au; // DPG0_DPG_OFFSET_SEGMENT
constexpr uint32_t kSeg2Dpg0Status          = 0x185bu; // DPG0_DPG_STATUS
constexpr uint32_t kSeg2DpgStride           = 0x005au;
constexpr uint32_t kSeg2OppPipe0Control     = 0x188cu; // OPP_PIPE0_OPP_PIPE_CONTROL (stride 0x5a)
constexpr uint32_t kSeg2OppPipeStride       = 0x005au;
constexpr uint32_t kSeg2Otg0GlobalCtrl2     = 0x1b90u; // OTG0_OTG_GLOBAL_CONTROL2 (stride 0x80)

// Segment 3 (BASE_IDX 3, default 0x9000) — MPC / MPCC
constexpr uint32_t kSeg3Mpcc0TopSel         = 0x0000u; // MPCC0_MPCC_TOP_SEL (stride 0x15)
constexpr uint32_t kSeg3Mpcc0BotSel         = 0x0001u; // MPCC0_MPCC_BOT_SEL
constexpr uint32_t kSeg3Mpcc0OppId          = 0x0002u; // MPCC0_MPCC_OPP_ID
constexpr uint32_t kSeg3Mpcc0Control        = 0x0003u; // MPCC0_MPCC_CONTROL
constexpr uint32_t kSeg3Mpcc0UpdateLockSel  = 0x0005u; // MPCC0_MPCC_UPDATE_LOCK_SEL
constexpr uint32_t kSeg3MpccStride          = 0x0015u;
constexpr uint32_t kSeg3MpcOut0Mux          = 0x02f2u; // MPC_OUT0_MUX (stride 4)
constexpr uint32_t kSeg3MpcOutStride        = 0x0004u;

// ---- Field encodings ----
constexpr uint32_t kDpgSolidBlankCtrl       = 0x00001041u; // EN=1, MODE=4 (solid), BIT_DEPTH=1 (8 bpc)
constexpr uint32_t kDpgPendingMask          = 0x00000001u; // DPG_DOUBLE_BUFFER_PENDING[0]
constexpr uint32_t kDsclUnityRatio          = 0x01000000u; // 1.0 in u3.24 fixed-point ((1<<19)<<5)
constexpr uint32_t kDsclLbMemoryCtrlDefault = (63u << 8);  // MEMORY_CONFIG=0, LB_MAX_PARTITIONS=63
constexpr uint32_t kHubpClkEnableBit        = 0x00000001u;
constexpr uint32_t kHubpBlankEnBit          = 0x00000001u;
constexpr uint32_t kHubpVtgSelShift         = 4u;
constexpr uint32_t kHubpVtgSelMask          = 0x000000f0u;
constexpr uint32_t kHubpDebugDbMissionMode  = (1u << 8);
constexpr uint32_t kHubpRetPlane1BaseMask   = 0x00007ff0u;
constexpr uint32_t kConservativeReqSizeCfg  = (2u << 8) | (1u << 20); // 8 KiB chunk, 2 KiB dPTE group, linear 1-line swath
constexpr uint32_t kDppClockEnableBit       = 0x00000010u;
constexpr uint32_t kOppPipeClockEnableBit   = 0x00000001u;
constexpr uint32_t kOtgMasterLockSelShift   = 25u;
constexpr uint32_t kOtgMasterLockSelMask    = 0x0e000000u;
constexpr uint32_t kOtgLockStatusMask       = (1u << 8);
constexpr uint32_t kOtgUpdatePendingMask    = (1u << 4);
constexpr uint32_t kOtgHDivModeMask         = 0x00000003u;
constexpr uint32_t kOtgHDivModeManualBit    = 0x00000100u; // bit 8: OTG_H_TIMING_DIV_MODE_MANUAL
constexpr uint32_t kOptcNumSeg1             = 0u;
constexpr uint32_t kOptcNumSeg2             = 1u;
constexpr uint32_t kOptcSegSrcNone          = 0x0fu;
constexpr uint32_t kMpccSrcNone             = 0x0fu;
constexpr uint32_t kMpcOutMuxRateCtrlDis    = 0x00004100u;
constexpr uint32_t kMpcOutMuxOff            = 0x0000410fu;
constexpr uint32_t kNoPartnerPipe           = 0xffu;

using ApplyOdmHookFn = bool (*)(void *cookie,
                                uint32_t otg,
                                uint32_t primaryPipe,
                                uint32_t partnerPipe,
                                bool enableCombine,
                                uint32_t hActive,
                                uint32_t vActive,
                                bool dscEnabled,
                                uint32_t dscSlicesTotal,
                                uint32_t dscSliceChunkBytes);

struct ModeGeometry {
	uint32_t pitchPixels { 0u };         // Aligned linear row stride in pixels (>= width)
	uint32_t dchubRefClkKhz { 50000u };  // DCHUB reference clock in kHz (default 50 MHz)
	bool enableResize { false };         // Reprogram DPG/HUBP/HUBPREQ/DSCL/ODM geometry
	bool allowOdmCombine { false };      // Allow 2:1 ODM combine when pclk > maxDppClk or dscSlices > 4
	bool forceOdmCombine { false };      // Force 2:1 ODM combine when allowOdmCombine is true
	uint32_t partnerPipe { kNoPartnerPipe }; // Optional partner pipe (0..3 != otg), kNoPartnerPipe = auto
	uint32_t compbufSegs { 4u };         // CRB COMPBUF allocation (segments)
	uint32_t detSegsPrimary { 0u };      // Optional solved primary DET segments (0 = auto inside 21)
	uint32_t detSegsPartner { 0u };      // Optional solved partner DET segments (0 = symmetric split)
	const rdna4dml::PipeHubpRegs *hubpRegsPrimary { nullptr };
	const rdna4dml::PipeHubpRegs *hubpRegsPartner { nullptr };
	const rdna4det::HubpTtuTiming *ttuPrimary { nullptr };
	const rdna4det::HubpTtuTiming *ttuPartner { nullptr };
	const rdna4dml::GlobalSync *globalSync { nullptr };
	ApplyOdmHookFn applyOdmHook { nullptr };
	void *applyOdmCookie { nullptr };
};

// Lightweight register access callbacks matching dcn41_modeset::Hw without circular include.
struct ResizeIo {
	void *cookie { nullptr };
	uint32_t (*rdSeg)(void *cookie, uint32_t segIdx, uint32_t off) { nullptr };
	bool (*wrSeg)(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) { nullptr };
	void (*delayUs)(void *cookie, uint32_t us) { nullptr };
};

inline uint32_t resizeRd(const ResizeIo &io, uint32_t segIdx, uint32_t off) {
	if (!io.rdSeg || rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off)) return 0xffffffffu;
	return io.rdSeg(io.cookie, segIdx, off);
}

inline bool resizeWr(const ResizeIo &io, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (!io.wrSeg || rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off)) return false;
	return io.wrSeg(io.cookie, segIdx, off, val);
}

inline rdna4det::Hw makeDetHwAdapter(const ResizeIo *io) {
	rdna4det::Hw hw {};
	hw.cookie = const_cast<ResizeIo *>(io);
	hw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t {
		return resizeRd(*static_cast<const ResizeIo *>(c), 2u, off);
	};
	hw.wrSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool {
		return resizeWr(*static_cast<const ResizeIo *>(c), 2u, off, val);
	};
	hw.delayUs = [](void *c, uint32_t us) {
		const auto *r = static_cast<const ResizeIo *>(c);
		if (r && r->delayUs) r->delayUs(r->cookie, us);
	};
	return hw;
}

// ---- DPG blank / dimensions / unblank ----
inline bool dpgSetDimensions(const ResizeIo &io, uint32_t pipe, uint32_t width, uint32_t height) {
	if (pipe >= rdna4det::kNumPipes || width == 0u || height == 0u || width > 0x3fffu || height > 0x3fffu) {
		return false;
	}
	const uint32_t dpgOff = pipe * kSeg2DpgStride;
	// DPG_DIMENSIONS: DPG_ACTIVE_WIDTH[29:16], DPG_ACTIVE_HEIGHT[13:0].
	const uint32_t dim = ((width & 0x3fffu) << 16) | (height & 0x3fffu);
	return resizeWr(io, 2u, kSeg2Dpg0Dimensions + dpgOff, dim);
}

inline bool dpgSetBlank(const ResizeIo &io, uint32_t pipe, bool blank,
                        uint32_t width = 0u, uint32_t height = 0u) {
	if (pipe >= rdna4det::kNumPipes) return false;
	const uint32_t dpgOff = pipe * kSeg2DpgStride;
	if (blank) {
		(void)resizeWr(io, 2u, kSeg2Dpg0RampCtrl + dpgOff, 0u);
		(void)resizeWr(io, 2u, kSeg2Dpg0ColourR + dpgOff, 0u);
		(void)resizeWr(io, 2u, kSeg2Dpg0ColourG + dpgOff, 0u);
		(void)resizeWr(io, 2u, kSeg2Dpg0ColourB + dpgOff, 0u);
		(void)resizeWr(io, 2u, kSeg2Dpg0OffsetSeg + dpgOff, 0u);
	}
	if (width > 0u && height > 0u) {
		if (!dpgSetDimensions(io, pipe, width, height)) return false;
	}
	if (!resizeWr(io, 2u, kSeg2Dpg0Control + dpgOff, blank ? kDpgSolidBlankCtrl : 0u)) {
		return false;
	}
	for (uint32_t i = 0u; i < 5000u; ++i) {
		const uint32_t st = resizeRd(io, 2u, kSeg2Dpg0Status + dpgOff);
		if (st == 0xffffffffu || (st & kDpgPendingMask) == 0u) break;
		if (io.delayUs) io.delayUs(io.cookie, 10u);
	}
	return true;
}

// ---- DSCL 1:1 bypass / unity reset (clears any UEFI GOP scaling) ----
inline bool programDsclUnityBypass(const ResizeIo &io, uint32_t pipe,
                                   uint32_t outW, uint32_t outH,
                                   uint32_t hBlankStart, uint32_t hBlankEnd,
                                   uint32_t vBlankStart, uint32_t vBlankEnd) {
	if (pipe >= rdna4det::kNumPipes || outW == 0u || outH == 0u || outW > 0x3fffu || outH > 0x3fffu) {
		return false;
	}
	const uint32_t dp = pipe * kSeg2DppStride;
	const uint32_t sizeReg = ((outH & 0x3fffu) << 16) | (outW & 0x3fffu);
	const uint32_t hBlankReg = ((hBlankEnd & 0x3fffu) << 16) | (hBlankStart & 0x3fffu);
	const uint32_t vBlankReg = ((vBlankEnd & 0x3fffu) << 16) | (vBlankStart & 0x3fffu);

	bool ok = true;
	ok &= resizeWr(io, 2u, kSeg2Dscl0Autocal + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0Control + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl02TapCtrl + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0TapCtrl + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0SclMode + dp, 0u); // DCN401_DSCL_MODE_SCALING_444_BYPASS
	ok &= resizeWr(io, 2u, kSeg2Dscl0EasfHMode + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0EasfVMode + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0HRatio + dp, kDsclUnityRatio);
	ok &= resizeWr(io, 2u, kSeg2Dscl0HRatioC + dp, kDsclUnityRatio);
	ok &= resizeWr(io, 2u, kSeg2Dscl0VRatio + dp, kDsclUnityRatio);
	ok &= resizeWr(io, 2u, kSeg2Dscl0VRatioC + dp, kDsclUnityRatio);
	ok &= resizeWr(io, 2u, kSeg2Dscl0HInit + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0HInitC + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0VInit + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0VInitBot + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0VInitC + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0VInitBotC + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0OverscanLR + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0OverscanTB + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0OtgHBlank + dp, hBlankReg);
	ok &= resizeWr(io, 2u, kSeg2Dscl0OtgVBlank + dp, vBlankReg);
	ok &= resizeWr(io, 2u, kSeg2Dscl0RecoutStart + dp, 0u);
	ok &= resizeWr(io, 2u, kSeg2Dscl0RecoutSize + dp, sizeReg);
	ok &= resizeWr(io, 2u, kSeg2Dscl0MpcSize + dp, sizeReg);
	ok &= resizeWr(io, 2u, kSeg2Dscl0LbMemoryCtrl + dp, kDsclLbMemoryCtrlDefault);
	return ok;
}

// ---- HUBP / HUBPREQ geometry + DML2.1 DLG/TTU (or conservative floor) ----
inline bool programHubpGeometryAndDlgLocked(const ResizeIo &io,
                                            uint32_t pipe,
                                            uint32_t vpX, uint32_t vpY,
                                            uint32_t vpW, uint32_t vpH,
                                            uint32_t pitchPixels,
                                            uint32_t hTotal, uint32_t hBlankEnd, uint32_t vBlankEnd,
                                            uint32_t pixClkKhz, uint32_t refClkKhz,
                                            const rdna4dml::PipeHubpRegs *dmlHubp,
                                            const rdna4det::HubpTtuTiming *dmlTtu) {
	if (pipe >= rdna4det::kNumPipes || vpW == 0u || vpH == 0u || pitchPixels < vpW ||
	    pitchPixels > 0x4000u || pixClkKhz == 0u) {
		return false;
	}
	const uint32_t hb = pipe * rdna4det::kSeg2HubpStride;
	const uint32_t effRefKhz = (refClkKhz > 0u) ? refClkKhz : 50000u;
	const uint32_t effHTotal = (hTotal > 0u) ? hTotal : vpW;
	uint64_t perLineVal = (static_cast<uint64_t>(effHTotal) * effRefKhz) / pixClkKhz;
	if (perLineVal == 0ull) perLineVal = 1ull;
	if (perLineVal > 0x1fffu) perLineVal = 0x1fffu;

	bool ok = true;
	// 1. Surface pitch (pixels - 1; linear non-DCC META_PITCH = 0).
	ok &= resizeWr(io, 2u, kSeg2HubpReq0SurfPitch + hb, (pitchPixels - 1u) & 0x3fffu);
	ok &= resizeWr(io, 2u, kSeg2HubpReq0SurfPitchC + hb, 0u);

	// 2. Primary viewport and zeroed secondary/chroma viewports.
	ok &= resizeWr(io, 2u, kSeg2Hubp0PriVpStart + hb, ((vpY & 0xffffu) << 16) | (vpX & 0xffffu));
	ok &= resizeWr(io, 2u, kSeg2Hubp0PriVpDim + hb, ((vpH & 0xffffu) << 16) | (vpW & 0xffffu));
	ok &= resizeWr(io, 2u, kSeg2Hubp0PriVpStartC + hb, 0u);
	ok &= resizeWr(io, 2u, kSeg2Hubp0PriVpDimC + hb, 0u);
	ok &= resizeWr(io, 2u, kSeg2Hubp0SecVpStart + hb, 0u);
	ok &= resizeWr(io, 2u, kSeg2Hubp0SecVpDim + hb, 0u);
	ok &= resizeWr(io, 2u, kSeg2Hubp0SecVpStartC + hb, 0u);
	ok &= resizeWr(io, 2u, kSeg2Hubp0SecVpDimC + hb, 0u);

	// 3. Requestor size config + DLG/TTU/prefetch registers.
	if (dmlHubp && dmlHubp->valid) {
		const rdna4dml::PipeHubpRegs &r = *dmlHubp;
		const uint32_t baseRet = resizeRd(io, 2u, 0x066du + hb);
		if (baseRet != 0xffffffffu) {
			const uint32_t nextRet = (baseRet & ~kHubpRetPlane1BaseMask) |
			                         ((r.plane1BaseAddress << 4) & kHubpRetPlane1BaseMask);
			ok &= resizeWr(io, 2u, 0x066du + hb, nextRet);
		}
		const uint32_t reqSizeCfg =
		    (r.swathHeight & 0x7u) |
		    ((r.pteRowHeightLinear & 0x7u) << 4) |
		    ((r.chunkSize & 0x7u) << 8) |
		    ((r.minChunkSize & 0x3u) << 11) |
		    ((r.dpteGroupSize & 0x7u) << 20) |
		    ((r.mpteGroupSize & 0x7u) << 24);
		const uint32_t expMode =
		    (r.drqExpansionMode & 0x3u) |
		    ((r.crqExpansionMode & 0x3u) << 2) |
		    ((r.mrqExpansionMode & 0x3u) << 4) |
		    ((r.prqExpansionMode & 0x3u) << 6);
		const uint32_t globalTtu =
		    (r.minTtuVblank & 0x00ffffffu) | ((r.qosLevelFlip & 0xfu) << 28);
		const uint32_t blank0 =
		    (r.refcycHBlankEnd & 0x1fffu) | ((r.dlgVBlankEnd & 0x7fffu) << 16);
		const uint32_t afterSc =
		    (r.refcycXAfterScaler & 0x1fffu) | ((r.dstYAfterScaler & 0x7u) << 16);
		const uint32_t prefetch =
		    (r.vratioPrefetch & 0x3fffffu) | ((r.dstYPrefetch & 0xffu) << 24);
		const uint32_t vblank0 =
		    (r.dstYPerVmVblank & 0x7fu) | ((r.dstYPerRowVblank & 0x3fu) << 8);
		const uint32_t flip0 =
		    (r.dstYPerVmFlip & 0x7fu) | ((r.dstYPerRowFlip & 0x3fu) << 8);
		const uint32_t perLinePre =
		    (r.refcycPerLineDeliveryPreL & 0x1fffu) | ((r.refcycPerLineDeliveryPreC & 0x1fffu) << 16);
		const uint32_t perLine =
		    (r.refcycPerLineDeliveryL & 0x1fffu) | ((r.refcycPerLineDeliveryC & 0x1fffu) << 16);

		ok &= resizeWr(io, 2u, kSeg2HubpReq0ExpMode + hb, expMode);
		ok &= resizeWr(io, 2u, kSeg2Hubp0ReqSizeCfg + hb, reqSizeCfg);
		ok &= resizeWr(io, 2u, kSeg2Hubp0ReqSizeCfgC + hb, 0u);
		ok &= resizeWr(io, 2u, kSeg2Hubp0DebugDb + hb, kHubpDebugDbMissionMode);
		ok &= resizeWr(io, 2u, 0x063bu + hb, blank0);
		ok &= resizeWr(io, 2u, 0x063cu + hb, r.minDstYNextStart & 0x3ffffu);
		ok &= resizeWr(io, 2u, 0x063du + hb, r.refcycPerHTotal & 0x1fffffu);
		ok &= resizeWr(io, 2u, 0x063eu + hb, afterSc);
		ok &= resizeWr(io, 2u, 0x0654u + hb, r.refFreqToPixFreq & 0x1fffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Prefetch + hb, prefetch);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0PrefetchC + hb, r.vratioPrefetchC & 0x3fffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Vblank0 + hb, vblank0);
		ok &= resizeWr(io, 2u, 0x0642u + hb, r.refcycPerPteGroupVblankL & 0x7fffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Vblank3 + hb, r.refcycPerMetaChunkVblankL & 0x7fffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Flip0 + hb, flip0);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Flip1 + hb, r.refcycPerPteGroupFlipL & 0x7fffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Flip2 + hb, r.refcycPerMetaChunkFlipL & 0x7fffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Nom0 + hb, r.dstYPerPteRowNomL & 0x1ffffu);
		ok &= resizeWr(io, 2u, 0x064au + hb, r.refcycPerPteGroupNomL & 0x7fffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Nom4 + hb, r.dstYPerMetaRowNomL & 0x1ffffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Nom5 + hb, r.refcycPerMetaChunkNomL & 0x7fffffu);
		ok &= resizeWr(io, 2u, 0x0651u + hb, perLinePre);
		ok &= resizeWr(io, 2u, 0x0652u + hb, perLine);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0DrqLimit + hb, r.dstYDeltaDrqLimit & 0x7fffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0GlobalTtu + hb, globalTtu);
	} else {
		// Timing-derived fallback when DML 2.1 solved registers are unavailable.
		const uint32_t curReq = resizeRd(io, 2u, kSeg2Hubp0ReqSizeCfg + hb);
		const uint32_t nextReq = (curReq != 0u && curReq != 0xffffffffu) ? curReq : kConservativeReqSizeCfg;
		const uint32_t chunkCode = (nextReq >> 8) & 0x7u;
		const uint32_t drqExp = (chunkCode >= 4u) ? 0u : 2u; // <32 KiB chunk uses 4x DRQ expansion
		const uint32_t expMode = drqExp | (1u << 2) | (1u << 4) | (1u << 6);

		ok &= resizeWr(io, 2u, kSeg2HubpReq0ExpMode + hb, expMode);
		ok &= resizeWr(io, 2u, kSeg2Hubp0ReqSizeCfg + hb, nextReq);
		ok &= resizeWr(io, 2u, kSeg2Hubp0ReqSizeCfgC + hb, 0u);
		ok &= resizeWr(io, 2u, kSeg2Hubp0DebugDb + hb, kHubpDebugDbMissionMode);

		const uint64_t refHBlank = (static_cast<uint64_t>(hBlankEnd) * effRefKhz) / pixClkKhz;
		const uint32_t blank0 = ((vBlankEnd & 0x7fffu) << 16) |
		                        static_cast<uint32_t>((refHBlank > 0x1fffu) ? 0x1fffu : refHBlank);
		const uint32_t blank1 = (vpH << 2) & 0x3ffffu; // U16.2 min_dst_y_next_start
		uint64_t refHTotal = ((static_cast<uint64_t>(effHTotal) * effRefKhz) << 8) / pixClkKhz;
		if (refHTotal == 0ull) refHTotal = 1ull;
		if (refHTotal > 0x1fffffu) refHTotal = 0x1fffffu;
		uint64_t refToPix = (static_cast<uint64_t>(effRefKhz) << 19) / pixClkKhz;
		if (refToPix == 0ull) refToPix = 1ull;
		if (refToPix > 0x1fffffu) refToPix = 0x1fffffu;

		const uint32_t dstYPreLines = (vBlankEnd >= 8u) ? 8u : ((vBlankEnd >= 2u) ? vBlankEnd : 2u);
		const uint32_t prefetch = ((dstYPreLines << 2) << 24) | (1u << 19); // U6.2 dst_y_prefetch | U3.19 unity vratio
		const uint32_t globalTtu =
		    (static_cast<uint32_t>(perLineVal) & 0x00ffffffu) | (14u << 28); // QOS_LEVEL_FLIP = 14

		ok &= resizeWr(io, 2u, 0x063bu + hb, blank0);
		ok &= resizeWr(io, 2u, 0x063cu + hb, blank1);
		ok &= resizeWr(io, 2u, 0x063du + hb, static_cast<uint32_t>(refHTotal));
		ok &= resizeWr(io, 2u, 0x063eu + hb, 0u);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Prefetch + hb, prefetch);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0PrefetchC + hb, 0u);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0Vblank0 + hb, 0u);
		ok &= resizeWr(io, 2u, 0x0654u + hb, static_cast<uint32_t>(refToPix));
		ok &= resizeWr(io, 2u, 0x0651u + hb, static_cast<uint32_t>(perLineVal));
		ok &= resizeWr(io, 2u, 0x0652u + hb, static_cast<uint32_t>(perLineVal));
		ok &= resizeWr(io, 2u, kSeg2HubpReq0DrqLimit + hb, 0x7fffu);
		ok &= resizeWr(io, 2u, kSeg2HubpReq0GlobalTtu + hb, globalTtu);
	}

	const rdna4det::Hw detHw = makeDetHwAdapter(&io);
	if (dmlTtu) {
		ok &= rdna4det::program_hubp_ttu(detHw, pipe, *dmlTtu);
	} else {
		const uint32_t reqsPerLine = (vpW + 63u) / 64u;
		uint64_t refPerReq = ((static_cast<uint64_t>(effHTotal) * effRefKhz) << 10) /
		                     (static_cast<uint64_t>(pixClkKhz) * static_cast<uint64_t>(reqsPerLine));
		if (refPerReq == 0ull) refPerReq = 1ull;
		if (refPerReq > 0x7fffffu) refPerReq = 0x7fffffu;
		const uint64_t highWm64 = perLineVal * 4ull;
		rdna4det::HubpTtuTiming fallbackTtu {};
		fallbackTtu.qosLevelLowWm = 0u;
		fallbackTtu.qosLevelHighWm = (highWm64 > 0x3fffu) ? 0x3fffu : static_cast<uint32_t>(highWm64);
		fallbackTtu.refcycPerReqDelivery = static_cast<uint32_t>(refPerReq);
		fallbackTtu.qosLevelFixed = 8u;
		fallbackTtu.qosRampDisable = false;
		fallbackTtu.refcycPerReqDeliveryPre = static_cast<uint32_t>(refPerReq);
		ok &= rdna4det::program_hubp_ttu(detHw, pipe, fallbackTtu);
	}
	return ok;
}

// ---- Partner pipe selection, bring-up, teardown & direct ODM combine ----
inline uint32_t selectFreePartnerPipe(const ResizeIo &io, uint32_t otg,
                                      uint32_t preferredPartner,
                                      uint32_t prevPartnerPipe = kNoPartnerPipe,
                                      uint32_t primaryPipe = kNoPartnerPipe) {
	if (otg >= rdna4det::kNumPipes) return kNoPartnerPipe;
	const uint32_t effPrimary = (primaryPipe < rdna4det::kNumPipes) ? primaryPipe : otg;
	auto pipeUsable = [&](uint32_t p) -> bool {
		if (p >= rdna4det::kNumPipes || p == otg || p == effPrimary) return false;
		if (p == prevPartnerPipe) return true;
		const uint32_t otgCtrl = resizeRd(io, 2u, 0x1b43u + p * 0x0080u);
		return otgCtrl != 0xffffffffu && (otgCtrl & rdna4det::kOtgActiveMask) == 0u;
	};
	if (pipeUsable(preferredPartner)) return preferredPartner;
	if (pipeUsable(prevPartnerPipe)) return prevPartnerPipe;
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if (pipeUsable(p)) return p;
	}
	return kNoPartnerPipe;
}

inline bool enableOdmPartnerPipe(const ResizeIo &io, uint32_t otg,
                                 uint32_t primaryPipe, uint32_t partnerPipe) {
	if (otg >= rdna4det::kNumPipes || primaryPipe >= rdna4det::kNumPipes ||
	    partnerPipe >= rdna4det::kNumPipes || partnerPipe == primaryPipe) {
		return false;
	}
	const uint32_t h0 = primaryPipe * rdna4det::kSeg2HubpStride;
	const uint32_t h1 = partnerPipe * rdna4det::kSeg2HubpStride;
	const uint32_t c0 = primaryPipe * kSeg2DppStride;
	const uint32_t c1 = partnerPipe * kSeg2DppStride;
	const uint32_t opp1 = partnerPipe * kSeg2OppPipeStride;

	// 1. Enable partner DPP root clock and ungate partner DOMAIN<pipe>_PG if power-gated.
	const uint32_t gate6 = resizeRd(io, 1u, kSeg1DccgGateDisable6);
	if (gate6 == 0xffffffffu) return false;
	const uint32_t rootBit = 1u << partnerPipe;
	if ((gate6 & rootBit) == 0u) {
		if (!resizeWr(io, 1u, kSeg1DccgGateDisable6, gate6 | rootBit)) return false;
		if (io.delayUs) io.delayUs(io.cookie, 10u);
	}
	const uint32_t pgCfgReg = 0x0080u + partnerPipe * rdna4det::kSeg2DomainPgStride;
	const uint32_t pgStatReg = rdna4det::kSeg2Domain0PgStatus + partnerPipe * rdna4det::kSeg2DomainPgStride;
	uint32_t pgStat = resizeRd(io, 2u, pgStatReg);
	if (pgStat == 0xffffffffu) return false;
	if ((pgStat & rdna4det::kDomainPgPwrStatusMask) != 0u) {
		const uint32_t pgCfg = resizeRd(io, 2u, pgCfgReg);
		const uint32_t ipReq = resizeRd(io, 2u, 0x00a0u);
		if (pgCfg == 0xffffffffu || ipReq == 0xffffffffu) return false;
		const bool enableIpReq = (ipReq & 1u) == 0u;
		if (enableIpReq && !resizeWr(io, 2u, 0x00a0u, ipReq | 1u)) return false;
		const bool issued = resizeWr(io, 2u, pgCfgReg, (pgCfg & ~0x100u) | 1u);
		if (issued) {
			for (uint32_t poll = 0u; poll < 2000u; ++poll) {
				pgStat = resizeRd(io, 2u, pgStatReg);
				if (pgStat == 0xffffffffu || (pgStat & rdna4det::kDomainPgPwrStatusMask) == 0u) break;
				if (io.delayUs) io.delayUs(io.cookie, 10u);
			}
		}
		if (enableIpReq) {
			const uint32_t curReq = resizeRd(io, 2u, 0x00a0u);
			if (curReq != 0xffffffffu) (void)resizeWr(io, 2u, 0x00a0u, curReq & ~1u);
		}
		if (!issued || pgStat == 0xffffffffu || (pgStat & rdna4det::kDomainPgPwrStatusMask) != 0u) {
			return false;
		}
	}
	const uint32_t dppCtrl = resizeRd(io, 1u, kSeg1DppClkCtrl);
	const uint32_t dppTop = resizeRd(io, 2u, kSeg2DppTop0Control + c1);
	if (dppCtrl == 0xffffffffu || dppTop == 0xffffffffu) return false;
	if (!resizeWr(io, 1u, kSeg1DppClk0DtoParam + partnerPipe, kDppClkDtoUnit)) return false;
	if (!resizeWr(io, 1u, kSeg1DppClkCtrl, dppCtrl | (1u << (3u * partnerPipe)))) return false;
	if (!resizeWr(io, 2u, kSeg2DppTop0Control + c1, dppTop | kDppClockEnableBit)) return false;

	// 2. Enable partner HUBP and OPP pipe clocks.
	const uint32_t hubpClk = resizeRd(io, 2u, kSeg2Hubp0ClkCntl + h1);
	const uint32_t oppCtl = resizeRd(io, 2u, kSeg2OppPipe0Control + opp1);
	if (hubpClk == 0xffffffffu || oppCtl == 0xffffffffu) return false;
	if (!resizeWr(io, 2u, kSeg2Hubp0ClkCntl + h1, hubpClk | kHubpClkEnableBit)) return false;
	if (!resizeWr(io, 2u, kSeg2OppPipe0Control + opp1, oppCtl | kOppPipeClockEnableBit)) return false;

	// 3. Mirror primary surface address, format, tiling, VMID, crossbar, and CNVC format.
	static constexpr uint32_t kHubpCopyRegs[] = {
		0x05e5u, kSeg2Hubp0AddrConfig, kSeg2Hubp0TilingConfig,
		kSeg2HubpReq0Vmid, kSeg2HubpReq0SurfCtrl, kSeg2HubpReq0FlipCtrl, 0x066du
	};
	for (uint32_t reg : kHubpCopyRegs) {
		const uint32_t v = resizeRd(io, 2u, reg + h0);
		if (v != 0xffffffffu) {
			if (!resizeWr(io, 2u, reg + h1, v)) return false;
		}
	}
	const uint32_t addrHi = resizeRd(io, 2u, kSeg2HubpReq0PriAddrHi + h0);
	const uint32_t addrLo = resizeRd(io, 2u, kSeg2HubpReq0PriAddrLo + h0);
	if (addrHi != 0xffffffffu) (void)resizeWr(io, 2u, kSeg2HubpReq0PriAddrHi + h1, addrHi);
	if (addrLo != 0xffffffffu) (void)resizeWr(io, 2u, kSeg2HubpReq0PriAddrLo + h1, addrLo);

	static constexpr uint32_t kCnvcCopyRegs[] = { 0x0ccfu, 0x0cd0u, 0x0cddu };
	for (uint32_t reg : kCnvcCopyRegs) {
		const uint32_t v = resizeRd(io, 2u, reg + c0);
		if (v != 0xffffffffu) {
			if (!resizeWr(io, 2u, reg + c1, v)) return false;
		}
	}

	// 4. Bind partner HUBP to master OTG VTG and unblank partner HUBP.
	const uint32_t hubp1Cntl = resizeRd(io, 2u, 0x05f4u + h1);
	if (hubp1Cntl == 0xffffffffu) return false;
	const uint32_t nextCntl =
	    ((hubp1Cntl & ~(kHubpVtgSelMask | kHubpBlankEnBit)) | ((otg & 0xfu) << kHubpVtgSelShift));
	if (!resizeWr(io, 2u, 0x05f4u + h1, nextCntl)) return false;

	// Propagate DCHUBBUB watermarks to the newly clocked partner HUBP.
	const rdna4det::Hw detHw = makeDetHwAdapter(&io);
	(void)rdna4det::force_wm_propagate_to_pipes(detHw);
	return true;
}

inline void disableOdmPartnerPipe(const ResizeIo &io, uint32_t partnerPipe) {
	if (partnerPipe >= rdna4det::kNumPipes) return;
	const uint32_t h1 = partnerPipe * rdna4det::kSeg2HubpStride;
	const uint32_t c1 = partnerPipe * kSeg2DppStride;
	const uint32_t m1 = partnerPipe * kSeg3MpccStride;
	const uint32_t opp1 = partnerPipe * kSeg2OppPipeStride;

	// Blank partner HUBP, detach partner MPCC/MPC_OUT, clear partner DPG, gate partner clocks.
	const uint32_t hubp1 = resizeRd(io, 2u, 0x05f4u + h1);
	if (hubp1 != 0xffffffffu) {
		(void)resizeWr(io, 2u, 0x05f4u + h1, hubp1 | kHubpBlankEnBit);
	}
	(void)resizeWr(io, 3u, kSeg3Mpcc0TopSel + m1, kMpccSrcNone);
	(void)resizeWr(io, 3u, kSeg3Mpcc0BotSel + m1, kMpccSrcNone);
	(void)resizeWr(io, 3u, kSeg3Mpcc0OppId + m1, kMpccSrcNone);
	(void)resizeWr(io, 3u, kSeg3Mpcc0UpdateLockSel + m1, kMpccSrcNone);
	(void)resizeWr(io, 3u, kSeg3MpcOut0Mux + partnerPipe * kSeg3MpcOutStride, kMpcOutMuxOff);
	(void)resizeWr(io, 2u, kSeg2Dpg0Control + partnerPipe * kSeg2DpgStride, 0u);

	const uint32_t oppCtl = resizeRd(io, 2u, kSeg2OppPipe0Control + opp1);
	if (oppCtl != 0xffffffffu && (oppCtl & kOppPipeClockEnableBit) != 0u) {
		(void)resizeWr(io, 2u, kSeg2OppPipe0Control + opp1, oppCtl & ~kOppPipeClockEnableBit);
	}
	const uint32_t hubpClk = resizeRd(io, 2u, kSeg2Hubp0ClkCntl + h1);
	if (hubpClk != 0xffffffffu && (hubpClk & kHubpClkEnableBit) != 0u) {
		(void)resizeWr(io, 2u, kSeg2Hubp0ClkCntl + h1, hubpClk & ~kHubpClkEnableBit);
	}
	const uint32_t dppTop = resizeRd(io, 2u, kSeg2DppTop0Control + c1);
	if (dppTop != 0xffffffffu && (dppTop & kDppClockEnableBit) != 0u) {
		(void)resizeWr(io, 2u, kSeg2DppTop0Control + c1, dppTop & ~kDppClockEnableBit);
	}
	const uint32_t dppCtrl = resizeRd(io, 1u, kSeg1DppClkCtrl);
	const uint32_t dppEnBit = 1u << (3u * partnerPipe);
	if (dppCtrl != 0xffffffffu && (dppCtrl & dppEnBit) != 0u) {
		(void)resizeWr(io, 1u, kSeg1DppClkCtrl, dppCtrl & ~dppEnBit);
	}
	(void)resizeWr(io, 1u, kSeg1DppClk0DtoParam + partnerPipe, 0u);
}

// DCN 4.01 OPTC_MEMORY_CONFIG.OPTC_MEM_SEL bank allocation:
// Each OPP pipe i owns 2 ODM_MEM banks (2048 px each): bit (i*2) = first preferred, bit (i*2+1) = second.
// 1:1 bypass uses 0 (no ODM_MEM); 2:1 combine uses 2 banks for hActive<=4096 and 4 banks for >4096.
inline uint32_t odmMemoryConfigMask(uint32_t primaryPipe, uint32_t partnerPipe,
                                    bool enableCombine, uint32_t hActive) {
	if (!enableCombine || primaryPipe >= rdna4det::kNumPipes || partnerPipe >= rdna4det::kNumPipes ||
	    partnerPipe == primaryPipe || hActive == 0u) {
		return 0u;
	}
	const uint32_t totalRequired = ((hActive + 4095u) / 4096u) * 2u;
	uint32_t mask = (1u << (primaryPipe * 2u)) | (1u << (partnerPipe * 2u));
	if (totalRequired > 2u) {
		mask |= (2u << (primaryPipe * 2u)) | (2u << (partnerPipe * 2u));
	}
	return mask;
}

// DCN 4.01 OPTC_WIDTH_CONTROL: bits [12:0] = OPTC_SEGMENT_WIDTH (pixels per OPP segment),
// bits [28:16] = OPTC_DSC_SLICE_WIDTH (pixels per horizontal DSC slice when DSC is active).
inline uint32_t optcWidthControlValue(uint32_t segmentWidthPx, bool dscEnabled,
                                      uint32_t dscSliceWidthPx) {
	uint32_t v = segmentWidthPx & 0x1fffu;
	if (dscEnabled && dscSliceWidthPx > 0u) {
		v |= (dscSliceWidthPx & 0x1fffu) << 16u;
	}
	return v;
}

// Program MPCC/MPC_OUT/OPTC/OTG_H_TIMING_CNTL for 2:1 ODM combine or 1:1 bypass.
// Caller must already hold OTG_MASTER_UPDATE_LOCK (or OTG stopped).
inline bool programOdmTopologyLocked(const ResizeIo &io,
                                     uint32_t otg,
                                     uint32_t primaryPipe,
                                     uint32_t partnerPipe,
                                     bool enableCombine,
                                     uint32_t hActive,
                                     uint32_t vActive,
                                     bool dscEnabled,
                                     uint32_t dscSlicesTotal,
                                     uint32_t dscSliceChunkBytes) {
	(void)dscSliceChunkBytes;
	if (otg >= rdna4det::kNumPipes || primaryPipe >= rdna4det::kNumPipes ||
	    hActive == 0u || vActive == 0u || hActive > 0x3fffu || vActive > 0x3fffu) {
		return false;
	}
	if (dscEnabled && (dscSlicesTotal == 0u || (hActive % dscSlicesTotal) != 0u)) {
		return false;
	}
	const uint32_t sliceWidthPx = dscEnabled ? (hActive / dscSlicesTotal) : 0u;
	const uint32_t odmOff = otg * 0x0010u;
	const uint32_t otgOff = otg * 0x0080u;
	const uint32_t m0 = primaryPipe * kSeg3MpccStride;

	bool ok = true;
	ok &= resizeWr(io, 3u, kSeg3Mpcc0TopSel + m0, primaryPipe);
	ok &= resizeWr(io, 3u, kSeg3Mpcc0BotSel + m0, kMpccSrcNone);
	ok &= resizeWr(io, 3u, kSeg3Mpcc0OppId + m0, primaryPipe);
	ok &= resizeWr(io, 3u, kSeg3Mpcc0UpdateLockSel + m0, otg);
	ok &= resizeWr(io, 3u, kSeg3MpcOut0Mux + primaryPipe * kSeg3MpcOutStride,
	               kMpcOutMuxRateCtrlDis | (primaryPipe & 0xfu));

	uint32_t optcSrc = 0u;
	uint32_t optcWid = 0u;
	uint32_t optcMem = 0u;
	uint32_t hDiv = 0u;

	if (enableCombine) {
		if (partnerPipe >= rdna4det::kNumPipes || partnerPipe == primaryPipe || (hActive & 1u) != 0u) {
			return false;
		}
		const uint32_t segWidth = hActive / 2u;
		if (segWidth == 0u || segWidth > 0x1fffu) return false;

		const uint32_t m1 = partnerPipe * kSeg3MpccStride;
		ok &= resizeWr(io, 3u, kSeg3Mpcc0TopSel + m1, partnerPipe);
		ok &= resizeWr(io, 3u, kSeg3Mpcc0BotSel + m1, kMpccSrcNone);
		ok &= resizeWr(io, 3u, kSeg3Mpcc0OppId + m1, partnerPipe);
		ok &= resizeWr(io, 3u, kSeg3Mpcc0UpdateLockSel + m1, otg);
		ok &= resizeWr(io, 3u, kSeg3MpcOut0Mux + partnerPipe * kSeg3MpcOutStride,
		               kMpcOutMuxRateCtrlDis | (partnerPipe & 0xfu));

		optcSrc = kOptcNumSeg2 | ((primaryPipe & 0xfu) << 16) | ((partnerPipe & 0xfu) << 20) |
		          (kOptcSegSrcNone << 24) | (kOptcSegSrcNone << 28);
		optcWid = optcWidthControlValue(segWidth, dscEnabled, sliceWidthPx);
		optcMem = odmMemoryConfigMask(primaryPipe, partnerPipe, true, hActive);
		hDiv = 1u; // 2 pixels/clock
	} else {
		if (hActive > 0x1fffu) return false;
		if (partnerPipe < rdna4det::kNumPipes && partnerPipe != primaryPipe) {
			const uint32_t m1 = partnerPipe * kSeg3MpccStride;
			ok &= resizeWr(io, 3u, kSeg3Mpcc0TopSel + m1, kMpccSrcNone);
			ok &= resizeWr(io, 3u, kSeg3Mpcc0BotSel + m1, kMpccSrcNone);
			ok &= resizeWr(io, 3u, kSeg3Mpcc0OppId + m1, kMpccSrcNone);
			ok &= resizeWr(io, 3u, kSeg3Mpcc0UpdateLockSel + m1, kMpccSrcNone);
			ok &= resizeWr(io, 3u, kSeg3MpcOut0Mux + partnerPipe * kSeg3MpcOutStride, kMpcOutMuxOff);
		}
		optcSrc = kOptcNumSeg1 | ((primaryPipe & 0xfu) << 16) | (kOptcSegSrcNone << 20) |
		          (kOptcSegSrcNone << 24) | (kOptcSegSrcNone << 28);
		optcWid = optcWidthControlValue(hActive, dscEnabled, sliceWidthPx);
		optcMem = 0u;
		hDiv = 0u; // 1 pixel/clock
	}

	ok &= resizeWr(io, 2u, 0x1ad1u + odmOff, optcMem);
	ok &= resizeWr(io, 2u, 0x1aceu + odmOff, optcWid);
	ok &= resizeWr(io, 2u, 0x1acbu + odmOff, optcSrc);
	const uint32_t curDiv = resizeRd(io, 2u, 0x1b2eu + otgOff);
	if (curDiv != 0xffffffffu) {
		ok &= resizeWr(io, 2u, 0x1b2eu + otgOff, (curDiv & ~kOtgHDivModeMask) | hDiv);
	}
	return ok;
}

// ---- Atomic rollback snapshot for DPG / HUBP / HUBPREQ / DSCL / ODM / DET ----
struct ResizeSnapshot {
	bool valid { false };
	uint32_t otg { 0u };
	bool hasPipe { false };
	uint32_t pipe { 0u };
	bool wasOdmCombine { false };
	uint32_t prevPartnerPipe { kNoPartnerPipe };

	uint32_t dpgCtrl { 0u }, dpgDim { 0u }, hubpCtrl { 0u }, hubpBlank0 { 0u };
	uint32_t fmtBitDepth { 0xffffffffu }, fmtDynExp { 0xffffffffu };
	uint32_t otgHTimingCntl { 0u }, otgGlobalCtrl2 { 0u };
	uint32_t mpcRoute[5] {};

	// Primary HUBP / HUBPREQ
	uint32_t surfPitch { 0u }, surfPitchC { 0u };
	uint32_t priVpStart { 0u }, priVpDim { 0u }, priVpStartC { 0u }, priVpDimC { 0u };
	uint32_t secVpStart { 0u }, secVpDim { 0u }, secVpStartC { 0u }, secVpDimC { 0u };
	uint32_t reqSizeCfg { 0u }, reqSizeCfgC { 0u }, debugDb { 0u }, expMode { 0u };
	uint32_t globalTtu { 0u }, hubpRet { 0u };
	uint32_t blank1 { 0u }, dstDim { 0u }, afterSc { 0u }, refToPix { 0u };
	uint32_t prefetch { 0u }, prefetchC { 0u }, vblank0 { 0u }, vblank1 { 0u }, vblank3 { 0u };
	uint32_t flip0 { 0u }, flip1 { 0u }, flip2 { 0u };
	uint32_t nom0 { 0u }, nom1 { 0u }, nom4 { 0u }, nom5 { 0u };
	uint32_t perLineP { 0u }, perLine { 0u }, drqLimit { 0u };
	uint32_t ttuQosWm { 0u }, surfTtu0 { 0u }, surfTtu1 { 0u };

	// Primary DSCL
	uint32_t sclMode { 0u }, tapCtrl { 0u }, dsclCtrl { 0u }, dscl2Tap { 0u };
	uint32_t hRatio { 0u }, hInit { 0u }, hRatioC { 0u }, hInitC { 0u };
	uint32_t vRatio { 0u }, vInit { 0u }, vInitBot { 0u }, vRatioC { 0u }, vInitC { 0u }, vInitBotC { 0u };
	uint32_t autocal { 0u }, overscanLR { 0u }, overscanTB { 0u };
	uint32_t otgHBlank { 0u }, otgVBlank { 0u };
	uint32_t recoutStart { 0u }, recoutSize { 0u }, mpcSize { 0u }, lbMemCtrl { 0u };
	uint32_t easfH { 0u }, easfV { 0u };

	// CRB/DET state
	uint32_t compbufSegs { 0u };
	uint32_t detSegs[rdna4det::kNumPipes] {};
	bool crbCaptured { false };
};

__attribute__((noinline)) inline void captureResizeSnapshot(const ResizeIo &io, uint32_t otg, uint32_t optcDataSrc,
                                  ResizeSnapshot *s, uint32_t primaryPipe = kNoPartnerPipe) {
	if (!s || otg >= rdna4det::kNumPipes) return;
	*s = ResizeSnapshot {};
	const uint32_t effPipe = (primaryPipe < rdna4det::kNumPipes) ? primaryPipe : otg;
	s->otg = otg;
	s->pipe = effPipe;
	s->hasPipe = true;
	const uint32_t hb = effPipe * rdna4det::kSeg2HubpStride;
	const uint32_t dp = effPipe * kSeg2DppStride;
	const uint32_t dpgOff = effPipe * kSeg2DpgStride;
	const uint32_t fmtOff = effPipe * kSeg2FmtStride;
	const uint32_t ob = otg * 0x0080u;

	if (optcDataSrc != 0xffffffffu && (optcDataSrc & 3u) == kOptcNumSeg2) {
		const uint32_t seg1 = (optcDataSrc >> 20) & 0xfu;
		if (seg1 < rdna4det::kNumPipes && seg1 != effPipe) {
			s->wasOdmCombine = true;
			s->prevPartnerPipe = seg1;
		}
	}

	s->dpgCtrl = resizeRd(io, 2u, kSeg2Dpg0Control + dpgOff);
	s->dpgDim = resizeRd(io, 2u, kSeg2Dpg0Dimensions + dpgOff);
	s->fmtBitDepth = resizeRd(io, 2u, kSeg2Fmt0BitDepthCntl + fmtOff);
	s->fmtDynExp = resizeRd(io, 2u, kSeg2Fmt0DynExpCntl + fmtOff);
	s->otgHTimingCntl = resizeRd(io, 2u, 0x1b2eu + ob);
	s->otgGlobalCtrl2 = resizeRd(io, 2u, kSeg2Otg0GlobalCtrl2 + ob);
	const uint32_t mp = effPipe * kSeg3MpccStride;
	s->mpcRoute[0] = resizeRd(io, 3u, kSeg3Mpcc0TopSel + mp);
	s->mpcRoute[1] = resizeRd(io, 3u, kSeg3Mpcc0BotSel + mp);
	s->mpcRoute[2] = resizeRd(io, 3u, kSeg3Mpcc0OppId + mp);
	s->mpcRoute[3] = resizeRd(io, 3u, kSeg3Mpcc0UpdateLockSel + mp);
	s->mpcRoute[4] = resizeRd(io, 3u, kSeg3MpcOut0Mux + effPipe * kSeg3MpcOutStride);

	s->hubpCtrl = resizeRd(io, 2u, 0x05f4u + hb);
	s->hubpBlank0 = resizeRd(io, 2u, 0x063bu + hb);
	s->surfPitch = resizeRd(io, 2u, kSeg2HubpReq0SurfPitch + hb);
	s->surfPitchC = resizeRd(io, 2u, kSeg2HubpReq0SurfPitchC + hb);
	s->priVpStart = resizeRd(io, 2u, kSeg2Hubp0PriVpStart + hb);
	s->priVpDim = resizeRd(io, 2u, kSeg2Hubp0PriVpDim + hb);
	s->priVpStartC = resizeRd(io, 2u, kSeg2Hubp0PriVpStartC + hb);
	s->priVpDimC = resizeRd(io, 2u, kSeg2Hubp0PriVpDimC + hb);
	s->secVpStart = resizeRd(io, 2u, kSeg2Hubp0SecVpStart + hb);
	s->secVpDim = resizeRd(io, 2u, kSeg2Hubp0SecVpDim + hb);
	s->secVpStartC = resizeRd(io, 2u, kSeg2Hubp0SecVpStartC + hb);
	s->secVpDimC = resizeRd(io, 2u, kSeg2Hubp0SecVpDimC + hb);
	s->reqSizeCfg = resizeRd(io, 2u, kSeg2Hubp0ReqSizeCfg + hb);
	s->reqSizeCfgC = resizeRd(io, 2u, kSeg2Hubp0ReqSizeCfgC + hb);
	s->debugDb = resizeRd(io, 2u, kSeg2Hubp0DebugDb + hb);
	s->expMode = resizeRd(io, 2u, kSeg2HubpReq0ExpMode + hb);
	s->globalTtu = resizeRd(io, 2u, kSeg2HubpReq0GlobalTtu + hb);
	s->hubpRet = resizeRd(io, 2u, 0x066du + hb);
	s->blank1 = resizeRd(io, 2u, 0x063cu + hb);
	s->dstDim = resizeRd(io, 2u, 0x063du + hb);
	s->afterSc = resizeRd(io, 2u, 0x063eu + hb);
	s->refToPix = resizeRd(io, 2u, 0x0654u + hb);
	s->prefetch = resizeRd(io, 2u, kSeg2HubpReq0Prefetch + hb);
	s->prefetchC = resizeRd(io, 2u, kSeg2HubpReq0PrefetchC + hb);
	s->vblank0 = resizeRd(io, 2u, kSeg2HubpReq0Vblank0 + hb);
	s->vblank1 = resizeRd(io, 2u, 0x0642u + hb);
	s->vblank3 = resizeRd(io, 2u, kSeg2HubpReq0Vblank3 + hb);
	s->flip0 = resizeRd(io, 2u, kSeg2HubpReq0Flip0 + hb);
	s->flip1 = resizeRd(io, 2u, kSeg2HubpReq0Flip1 + hb);
	s->flip2 = resizeRd(io, 2u, kSeg2HubpReq0Flip2 + hb);
	s->nom0 = resizeRd(io, 2u, kSeg2HubpReq0Nom0 + hb);
	s->nom1 = resizeRd(io, 2u, 0x064au + hb);
	s->nom4 = resizeRd(io, 2u, kSeg2HubpReq0Nom4 + hb);
	s->nom5 = resizeRd(io, 2u, kSeg2HubpReq0Nom5 + hb);
	s->perLineP = resizeRd(io, 2u, 0x0651u + hb);
	s->perLine = resizeRd(io, 2u, 0x0652u + hb);
	s->drqLimit = resizeRd(io, 2u, kSeg2HubpReq0DrqLimit + hb);
	s->ttuQosWm = resizeRd(io, 2u, 0x0621u + hb);
	s->surfTtu0 = resizeRd(io, 2u, 0x0623u + hb);
	s->surfTtu1 = resizeRd(io, 2u, 0x0624u + hb);

	s->sclMode = resizeRd(io, 2u, kSeg2Dscl0SclMode + dp);
	s->tapCtrl = resizeRd(io, 2u, kSeg2Dscl0TapCtrl + dp);
	s->dsclCtrl = resizeRd(io, 2u, kSeg2Dscl0Control + dp);
	s->dscl2Tap = resizeRd(io, 2u, kSeg2Dscl02TapCtrl + dp);
	s->hRatio = resizeRd(io, 2u, kSeg2Dscl0HRatio + dp);
	s->hInit = resizeRd(io, 2u, kSeg2Dscl0HInit + dp);
	s->hRatioC = resizeRd(io, 2u, kSeg2Dscl0HRatioC + dp);
	s->hInitC = resizeRd(io, 2u, kSeg2Dscl0HInitC + dp);
	s->vRatio = resizeRd(io, 2u, kSeg2Dscl0VRatio + dp);
	s->vInit = resizeRd(io, 2u, kSeg2Dscl0VInit + dp);
	s->vInitBot = resizeRd(io, 2u, kSeg2Dscl0VInitBot + dp);
	s->vRatioC = resizeRd(io, 2u, kSeg2Dscl0VRatioC + dp);
	s->vInitC = resizeRd(io, 2u, kSeg2Dscl0VInitC + dp);
	s->vInitBotC = resizeRd(io, 2u, kSeg2Dscl0VInitBotC + dp);
	s->autocal = resizeRd(io, 2u, kSeg2Dscl0Autocal + dp);
	s->overscanLR = resizeRd(io, 2u, kSeg2Dscl0OverscanLR + dp);
	s->overscanTB = resizeRd(io, 2u, kSeg2Dscl0OverscanTB + dp);
	s->otgHBlank = resizeRd(io, 2u, kSeg2Dscl0OtgHBlank + dp);
	s->otgVBlank = resizeRd(io, 2u, kSeg2Dscl0OtgVBlank + dp);
	s->recoutStart = resizeRd(io, 2u, kSeg2Dscl0RecoutStart + dp);
	s->recoutSize = resizeRd(io, 2u, kSeg2Dscl0RecoutSize + dp);
	s->mpcSize = resizeRd(io, 2u, kSeg2Dscl0MpcSize + dp);
	s->lbMemCtrl = resizeRd(io, 2u, kSeg2Dscl0LbMemoryCtrl + dp);
	s->easfH = resizeRd(io, 2u, kSeg2Dscl0EasfHMode + dp);
	s->easfV = resizeRd(io, 2u, kSeg2Dscl0EasfVMode + dp);

	const uint32_t compRaw = resizeRd(io, 2u, rdna4det::kSeg2CompbufCtrl);
	if (compRaw != 0xffffffffu && (compRaw & rdna4det::kCompbufCfgErrMask) == 0u) {
		uint32_t sum = compRaw & rdna4det::kDetSizeMask;
		s->compbufSegs = sum;
		bool allGood = true;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			const uint32_t dr = resizeRd(io, 2u, rdna4det::kSeg2Det0Ctrl + p);
			if (dr == 0xffffffffu) { allGood = false; break; }
			s->detSegs[p] = dr & rdna4det::kDetSizeMask;
			sum += s->detSegs[p];
		}
		if (allGood && sum <= rdna4det::kHardwareCrbBudgetSegs && s->detSegs[effPipe] > 0u) {
			s->crbCaptured = true;
		}
	}
	s->valid = true;
}

__attribute__((noinline)) inline bool restoreResizeSnapshotLocked(const ResizeIo &io, const ResizeSnapshot &s, bool restoreRoute) {
	const uint32_t effPipe = s.hasPipe ? s.pipe : s.otg;
	if (!s.valid || s.otg >= rdna4det::kNumPipes || effPipe >= rdna4det::kNumPipes) return false;
	const uint32_t hb = effPipe * rdna4det::kSeg2HubpStride;
	const uint32_t dp = effPipe * kSeg2DppStride;
	const uint32_t dpgOff = effPipe * kSeg2DpgStride;
	const uint32_t fmtOff = effPipe * kSeg2FmtStride;
	bool ok = true;
	auto wrIf = [&](uint32_t off, uint32_t val) {
		if (val != 0xffffffffu) ok &= resizeWr(io, 2u, off, val);
	};

	wrIf(0x05f4u + hb, s.hubpCtrl);
	wrIf(0x063bu + hb, s.hubpBlank0);
	wrIf(kSeg2HubpReq0SurfPitch + hb, s.surfPitch);
	wrIf(kSeg2HubpReq0SurfPitchC + hb, s.surfPitchC);
	wrIf(kSeg2Hubp0PriVpStart + hb, s.priVpStart);
	wrIf(kSeg2Hubp0PriVpDim + hb, s.priVpDim);
	wrIf(kSeg2Hubp0PriVpStartC + hb, s.priVpStartC);
	wrIf(kSeg2Hubp0PriVpDimC + hb, s.priVpDimC);
	wrIf(kSeg2Hubp0SecVpStart + hb, s.secVpStart);
	wrIf(kSeg2Hubp0SecVpDim + hb, s.secVpDim);
	wrIf(kSeg2Hubp0SecVpStartC + hb, s.secVpStartC);
	wrIf(kSeg2Hubp0SecVpDimC + hb, s.secVpDimC);
	wrIf(kSeg2Hubp0ReqSizeCfg + hb, s.reqSizeCfg);
	wrIf(kSeg2Hubp0ReqSizeCfgC + hb, s.reqSizeCfgC);
	wrIf(kSeg2Hubp0DebugDb + hb, s.debugDb);
	wrIf(kSeg2HubpReq0ExpMode + hb, s.expMode);
	wrIf(kSeg2HubpReq0GlobalTtu + hb, s.globalTtu);
	wrIf(0x066du + hb, s.hubpRet);
	wrIf(0x063cu + hb, s.blank1);
	wrIf(0x063du + hb, s.dstDim);
	wrIf(0x063eu + hb, s.afterSc);
	wrIf(0x0654u + hb, s.refToPix);
	wrIf(kSeg2HubpReq0Prefetch + hb, s.prefetch);
	wrIf(kSeg2HubpReq0PrefetchC + hb, s.prefetchC);
	wrIf(kSeg2HubpReq0Vblank0 + hb, s.vblank0);
	wrIf(0x0642u + hb, s.vblank1);
	wrIf(kSeg2HubpReq0Vblank3 + hb, s.vblank3);
	wrIf(kSeg2HubpReq0Flip0 + hb, s.flip0);
	wrIf(kSeg2HubpReq0Flip1 + hb, s.flip1);
	wrIf(kSeg2HubpReq0Flip2 + hb, s.flip2);
	wrIf(kSeg2HubpReq0Nom0 + hb, s.nom0);
	wrIf(0x064au + hb, s.nom1);
	wrIf(kSeg2HubpReq0Nom4 + hb, s.nom4);
	wrIf(kSeg2HubpReq0Nom5 + hb, s.nom5);
	wrIf(0x0651u + hb, s.perLineP);
	wrIf(0x0652u + hb, s.perLine);
	wrIf(kSeg2HubpReq0DrqLimit + hb, s.drqLimit);
	wrIf(0x0621u + hb, s.ttuQosWm);
	wrIf(0x0623u + hb, s.surfTtu0);
	wrIf(0x0624u + hb, s.surfTtu1);

	wrIf(kSeg2Dscl0Autocal + dp, s.autocal);
	wrIf(kSeg2Dscl0Control + dp, s.dsclCtrl);
	wrIf(kSeg2Dscl02TapCtrl + dp, s.dscl2Tap);
	wrIf(kSeg2Dscl0TapCtrl + dp, s.tapCtrl);
	wrIf(kSeg2Dscl0SclMode + dp, s.sclMode);
	wrIf(kSeg2Dscl0EasfHMode + dp, s.easfH);
	wrIf(kSeg2Dscl0EasfVMode + dp, s.easfV);
	wrIf(kSeg2Dscl0HRatio + dp, s.hRatio);
	wrIf(kSeg2Dscl0HInit + dp, s.hInit);
	wrIf(kSeg2Dscl0HRatioC + dp, s.hRatioC);
	wrIf(kSeg2Dscl0HInitC + dp, s.hInitC);
	wrIf(kSeg2Dscl0VRatio + dp, s.vRatio);
	wrIf(kSeg2Dscl0VInit + dp, s.vInit);
	wrIf(kSeg2Dscl0VInitBot + dp, s.vInitBot);
	wrIf(kSeg2Dscl0VRatioC + dp, s.vRatioC);
	wrIf(kSeg2Dscl0VInitC + dp, s.vInitC);
	wrIf(kSeg2Dscl0VInitBotC + dp, s.vInitBotC);
	wrIf(kSeg2Dscl0OverscanLR + dp, s.overscanLR);
	wrIf(kSeg2Dscl0OverscanTB + dp, s.overscanTB);
	wrIf(kSeg2Dscl0OtgHBlank + dp, s.otgHBlank);
	wrIf(kSeg2Dscl0OtgVBlank + dp, s.otgVBlank);
	wrIf(kSeg2Dscl0RecoutStart + dp, s.recoutStart);
	wrIf(kSeg2Dscl0RecoutSize + dp, s.recoutSize);
	wrIf(kSeg2Dscl0MpcSize + dp, s.mpcSize);
	wrIf(kSeg2Dscl0LbMemoryCtrl + dp, s.lbMemCtrl);

	wrIf(kSeg2Fmt0BitDepthCntl + fmtOff, s.fmtBitDepth);
	wrIf(kSeg2Fmt0DynExpCntl + fmtOff, s.fmtDynExp);
	wrIf(kSeg2Dpg0Dimensions + dpgOff, s.dpgDim);
	wrIf(kSeg2Dpg0Control + dpgOff, s.dpgCtrl);
	if (restoreRoute) {
		const uint32_t mp = effPipe * kSeg3MpccStride;
		ok &= resizeWr(io, 3u, kSeg3Mpcc0TopSel + mp, s.mpcRoute[0]);
		ok &= resizeWr(io, 3u, kSeg3Mpcc0BotSel + mp, s.mpcRoute[1]);
		ok &= resizeWr(io, 3u, kSeg3Mpcc0OppId + mp, s.mpcRoute[2]);
		ok &= resizeWr(io, 3u, kSeg3Mpcc0UpdateLockSel + mp, s.mpcRoute[3]);
		ok &= resizeWr(io, 3u, kSeg3MpcOut0Mux + effPipe * kSeg3MpcOutStride, s.mpcRoute[4]);
	}
	return ok;
}

inline bool restoreResizeCrb(const ResizeIo &io, const ResizeSnapshot &s, uint32_t pollUs) {
	if (!s.crbCaptured) return false;
	uint32_t mask = 0u;
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if (s.detSegs[p] > 0u) mask |= (1u << p);
	}
	const rdna4det::CrbPlan plan = rdna4det::plan_crb_distribution(mask, s.compbufSegs, s.detSegs, false);
	return rdna4det::program_multi_pipe_det(makeDetHwAdapter(&io), plan, pollUs) == rdna4det::kOk;
}

} // namespace rdna4modeset
