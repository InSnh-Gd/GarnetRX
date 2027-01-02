// DCN 4.01 CRB/DET, watermark/TTU, FAMS2 v2.1 ring, SubVP phantom-pipe,
// and cursor MALL runtime state machine.
#pragma once

#include "amd/amdgpu_asic.h"
#include "amd/garnet_power_policy_pure.h"
#include "amd/smu_dal_pure.h"
#include "dcn41_atom_pure.h"
#include "dcn41_cursor_pure.h"
#include "dcn41_det_pure.h"
#include "dcn41_dml21_bridge.h"
#include "dcn41_dml21_soc.h"
#include "dcn41_fams2_dml_pure.h"
#include "dcn41_fams2_pure.h"
#include "dcn41_mall_pure.h"
#include "dcn41_modeset.h"
#include "../../../dcn41/dcn41_regs.h"

#include <stdint.h>

namespace rdna4fams2rt {

constexpr uint32_t kNoPipe = 0xffffffffu;
constexpr uint32_t kOtgDisablePollIters   = 1500u;
constexpr uint32_t kOtgClockPollIters     = 100u;
constexpr uint32_t kOtgLockPollIters      = 10u;   // 100 us at 10 us/step (optc3_lock)
constexpr uint32_t kOtgUpdatePendingIters = 2500u; // 25 ms at 10 us/step (>1 full 60 Hz frame)
constexpr uint32_t kHubpDrainPollIters    = 20u;   // 200 us at 10 us/step
constexpr uint32_t kDmubInbox0AckIters    = 3000u; // 30 ms at 10 us/step (DMUB_CMD_DEFAULT_MAX_WAIT_US)

// DMU seg1 (BASE_IDX 1, default 0x00c0) offsets inside dcn41_allow_ranges.h [0x0100..0x017e].
constexpr uint32_t kSeg1DtbclkPCntl         = 0x0068u; // DTBCLK_P_CNTL
constexpr uint32_t kSeg1DccgGateDisable5    = 0x0069u; // DCCG_GATE_DISABLE_CNTL5
constexpr uint32_t kSeg1DppClk0DtoParam     = 0x0099u; // DPPCLK0_DTO_PARAM (stride 1)
constexpr uint32_t kSeg1DppClkCtrl          = 0x00a8u; // DPPCLK_CTRL
constexpr uint32_t kSeg1DccgGateDisable6    = 0x00a9u; // DCCG_GATE_DISABLE_CNTL6 (abs 0x0169)
constexpr uint32_t kDppClkDtoUnit           = 0x00ff00ffu;
constexpr uint32_t kOtgPixRateDpDtoBits     = 0x00001010u; // DP_DTO_ENABLE[4] | PIPE_DTO_SRC_SEL[12]

// DMU seg2 (BASE_IDX 2, default 0x34c0) offsets inside dcn41_allow_ranges.h.
constexpr uint32_t kSeg2DccgGateDisable3    = 0x005au; // DCCG_GATE_DISABLE_CNTL3 (abs 0x351a)
constexpr uint32_t kSeg2Domain0PgStatus     = 0x0081u; // DOMAIN0_PG_STATUS (stride 2)
constexpr uint32_t kSeg2DomainPgStride      = 0x0002u;
constexpr uint32_t kDomainPgPwrStatusMask   = 0xc0000000u; // DOMAIN_PGFSM_PWR_STATUS[31:30]: 0=on, 2=off
constexpr uint32_t kSeg2DppTop0Control      = 0x0cc5u; // DPP_TOP0_DPP_CONTROL (stride 0x16b)
constexpr uint32_t kSeg2DppStride           = 0x016bu;
constexpr uint32_t kDppClockEnableBit       = 0x00000010u;
constexpr uint32_t kSeg2OppPipe0Control     = 0x188cu; // OPP_PIPE0_OPP_PIPE_CONTROL (stride 0x5a)
constexpr uint32_t kSeg2OppPipeStride       = 0x005au;
constexpr uint32_t kOppPipeClockEnableBit   = 0x00000001u;
constexpr uint32_t kSeg2Dpg0Control         = 0x1854u; // DPG0_DPG_CONTROL (abs 0x4d14, stride 0x5a)
constexpr uint32_t kSeg2Dpg0Dimensions      = 0x1856u; // DPG0_DPG_DIMENSIONS
constexpr uint32_t kSeg2Dpg0ColourR         = 0x1857u; // DPG0_DPG_COLOUR_R_CR
constexpr uint32_t kSeg2Dpg0ColourG         = 0x1858u; // DPG0_DPG_COLOUR_G_Y
constexpr uint32_t kSeg2Dpg0ColourB         = 0x1859u; // DPG0_DPG_COLOUR_B_CB
constexpr uint32_t kSeg2Dpg0Status          = 0x185bu; // DPG0_DPG_STATUS
constexpr uint32_t kSeg2DpgStride           = 0x005au;
constexpr uint32_t kDpgPendingMask          = 0x00000001u; // DPG_DOUBLE_BUFFER_PENDING[0]
constexpr uint32_t kDpgSolidBlankCtrl       = 0x00001041u; // EN=1, MODE=4 (solid), BIT_DEPTH=1 (8 bpc)
constexpr uint32_t kOptcDataSrcBypassMask   = 0xfff00000u;
constexpr uint32_t kOptcDataSrcDisabled     = 0xffff0000u;
constexpr uint32_t kOptcInClkOnBit          = 0x00000004u;
constexpr uint32_t kOtgDisablePointShift      = 8u;
constexpr uint32_t kOtgDisablePointEndFrame   = (2u << kOtgDisablePointShift); // OTG_DISABLE_POINT_CNTL=2
constexpr uint32_t kOtgCtrlClearMask          = 0x00000301u; // MASTER_EN[0] | DISABLE_POINT_CNTL[9:8]
constexpr uint32_t kOtgBusyMask               = (1u << 16);  // OTG_CLOCK_CONTROL.OTG_BUSY[16]
constexpr uint32_t kSeg2Otg0GlobalCtrl2       = 0x1b90u;     // OTG0_OTG_GLOBAL_CONTROL2 (stride 0x80)
constexpr uint32_t kOtgMasterLockSelShift     = 25u;         // OTG_MASTER_UPDATE_LOCK_SEL[27:25]
constexpr uint32_t kOtgMasterLockSelMask      = 0x0e000000u;
constexpr uint32_t kOtgUpdateLockStatusMask   = (1u << 8);   // OTG_MASTER_UPDATE_LOCK.UPDATE_LOCK_STATUS[8]
constexpr uint32_t kOtgDcRegUpdatePendingMask = (1u << 4);   // OTG_PIPE_UPDATE_STATUS.OTG_DC_REG_UPDATE_PENDING[4]
constexpr uint32_t kOtgStatusVActiveMask      = (1u << 1);   // OTG_STATUS.OTG_V_ACTIVE_DISP[1]
constexpr uint32_t kOtgVStartupMask           = 0x000003ffu; // OTG_VSTARTUP_PARAM.VSTARTUP_START[9:0]
constexpr uint32_t kOtgVUpdateWidthMask       = 0x000003ffu; // OTG_VUPDATE_PARAM.VUPDATE_WIDTH[25:16]
constexpr uint32_t kOtgPstateKeepoutMask      = 0x00007fffu; // OTG_PSTATE_REGISTER.OTG_PSTATE_KEEPOUT_START[14:0]
constexpr uint32_t kSeg2Otg0VTotalControl     = 0x1b33u;     // OTG0_OTG_V_TOTAL_CONTROL (stride 0x80)
constexpr uint32_t kOtgVTotalVrrActiveMask    = 0x00000003u; // OTG_V_TOTAL_MIN_SEL[0] | OTG_V_TOTAL_MAX_SEL[1]
constexpr uint32_t kCnvcPixFmtArgb16161616F   = 25u;         // CNVC_SURFACE_PIXEL_FORMAT FP16 (8 BPP)

// DMU seg3 (BASE_IDX 3, default 0x9000) MPC offsets inside dcn41_allow_ranges.h [0x9000..0x91ef], [0x92b2..0x935c].
constexpr uint32_t kSeg3Mpcc0TopSel         = 0x0000u; // MPCC0_MPCC_TOP_SEL (stride 0x15)
constexpr uint32_t kSeg3Mpcc0BotSel         = 0x0001u; // MPCC0_MPCC_BOT_SEL
constexpr uint32_t kSeg3Mpcc0OppId          = 0x0002u; // MPCC0_MPCC_OPP_ID
constexpr uint32_t kSeg3Mpcc0Control        = 0x0003u; // MPCC0_MPCC_CONTROL
constexpr uint32_t kSeg3MpccStride          = 0x0015u;
constexpr uint32_t kSeg3MpcOut0Mux          = 0x02f2u; // MPC_OUT0_MUX (abs 0x92f2, stride 4)
constexpr uint32_t kSeg3MpcOutStride        = 0x0004u;
constexpr uint32_t kMpccModeMask            = 0x00000003u;
constexpr uint32_t kMpccModeTopOnly         = 0x00000001u;
constexpr uint32_t kMpccSelDisconnected     = 0x0000000fu;

constexpr uint32_t dccg_gate_disable3_mask(uint32_t pipe) {
	return (0x3u << (8u + 2u * pipe)) | (0x3u << (20u + 2u * pipe));
}

// DCHUBBUB VMID 15 context and DCN VM fault registers (DMU seg2; inside allowlist [0x392f..0x3de1]).
constexpr uint32_t kSeg2DcnVmCtx15Cntl       = 0x05c2u; // DCN_VM_CONTEXT15_CNTL
constexpr uint32_t kSeg2DcnVmCtx15BaseHi     = 0x05c3u; // DCN_VM_CONTEXT15_PAGE_TABLE_BASE_ADDR_HI32
constexpr uint32_t kSeg2DcnVmCtx15BaseLo     = 0x05c4u; // DCN_VM_CONTEXT15_PAGE_TABLE_BASE_ADDR_LO32
constexpr uint32_t kSeg2DcnVmCtx15StartHi    = 0x05c5u; // DCN_VM_CONTEXT15_PAGE_TABLE_START_ADDR_HI32
constexpr uint32_t kSeg2DcnVmCtx15StartLo    = 0x05c6u; // DCN_VM_CONTEXT15_PAGE_TABLE_START_ADDR_LO32
constexpr uint32_t kSeg2DcnVmCtx15EndHi      = 0x05c7u; // DCN_VM_CONTEXT15_PAGE_TABLE_END_ADDR_HI32
constexpr uint32_t kSeg2DcnVmCtx15EndLo      = 0x05c8u; // DCN_VM_CONTEXT15_PAGE_TABLE_END_ADDR_LO32
constexpr uint32_t kSeg2DcnVmFaultCntl       = 0x05cbu; // DCN_VM_FAULT_CNTL
constexpr uint32_t kSeg2DcnVmFaultStatus     = 0x05ccu; // DCN_VM_FAULT_STATUS
constexpr uint32_t kSeg2DcnVmFaultAddrMsb    = 0x05cdu; // DCN_VM_FAULT_ADDR_MSB
constexpr uint32_t kSeg2DcnVmFaultAddrLsb    = 0x05ceu; // DCN_VM_FAULT_ADDR_LSB

// HUBP/HUBPREQ/HUBPRET instance-0 DMU seg2 offsets (stride 0x00dc; all pipes 0..3 fall
// inside dcn41_allow_ranges.h [0x392f..0x3de1]).
constexpr uint32_t kSeg2Hubp0SurfConfig      = 0x05e5u; // HUBP0_DCSURF_SURFACE_CONFIG
constexpr uint32_t kSeg2Hubp0AddrConfig      = 0x05e6u; // HUBP0_DCSURF_ADDR_CONFIG
constexpr uint32_t kSeg2Hubp0TilingConfig    = 0x05e7u; // HUBP0_DCSURF_TILING_CONFIG
constexpr uint32_t kSeg2Hubp0PriVpStart      = 0x05e9u; // HUBP0_DCSURF_PRI_VIEWPORT_START
constexpr uint32_t kSeg2Hubp0PriVpDim        = 0x05ebu; // HUBP0_DCSURF_PRI_VIEWPORT_DIMENSION
constexpr uint32_t kSeg2Hubp0SecVpDim        = 0x05efu; // HUBP0_DCSURF_SEC_VIEWPORT_DIMENSION
constexpr uint32_t kSeg2Hubp0ReqSizeCfg      = 0x05f2u; // HUBP0_DCHUBP_REQ_SIZE_CONFIG
constexpr uint32_t kSeg2Hubp0ReqSizeCfgC     = 0x05f3u; // HUBP0_DCHUBP_REQ_SIZE_CONFIG_C
constexpr uint32_t kSeg2Hubp0ClkCntl         = 0x05f5u; // HUBP0_HUBP_CLK_CNTL
constexpr uint32_t kSeg2Hubp0VmpgConfig      = 0x05f6u; // HUBP0_DCHUBP_VMPG_CONFIG
constexpr uint32_t kSeg2Hubp0DebugDb         = 0x05fcu; // HUBP0_HUBPREQ_DEBUG_DB
constexpr uint32_t kSeg2HubpReq0SurfPitch    = 0x0607u; // HUBPREQ0_DCSURF_SURFACE_PITCH
constexpr uint32_t kSeg2HubpReq0Vmid         = 0x0609u; // HUBPREQ0_VMID_SETTINGS_0
constexpr uint32_t kSeg2HubpReq0PriAddrLo    = 0x060au; // HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS
constexpr uint32_t kSeg2HubpReq0PriAddrHi    = 0x060bu; // HUBPREQ0_DCSURF_PRIMARY_SURFACE_ADDRESS_HIGH
constexpr uint32_t kSeg2HubpReq0SurfCtrl     = 0x0612u; // HUBPREQ0_DCSURF_SURFACE_CONTROL
constexpr uint32_t kSeg2HubpReq0FlipCtrl     = 0x0613u; // HUBPREQ0_DCSURF_FLIP_CONTROL
constexpr uint32_t kSeg2HubpReq0FlipCtrl2    = 0x0614u; // HUBPREQ0_DCSURF_FLIP_CONTROL2
constexpr uint32_t kSeg2HubpReq0ExpMode      = 0x0620u; // HUBPREQ0_DCN_EXPANSION_MODE
constexpr uint32_t kSeg2HubpReq0GlobalTtu    = 0x0622u; // HUBPREQ0_DCN_GLOBAL_TTU_CNTL
constexpr uint32_t kSeg2HubpReq0VmSysAperLow  = 0x062cu; // HUBPREQ0_DCN_VM_SYSTEM_APERTURE_LOW_ADDR (abs 0x3aec)
constexpr uint32_t kSeg2HubpReq0VmSysAperHigh = 0x062du; // HUBPREQ0_DCN_VM_SYSTEM_APERTURE_HIGH_ADDR (abs 0x3aed)
constexpr uint32_t kSeg2HubpReq0VmL1TlbCntl   = 0x063au; // HUBPREQ0_DCN_VM_MX_L1_TLB_CNTL (abs 0x3afa)
constexpr uint32_t kSeg2HubpReq0Prefetch     = 0x063fu; // HUBPREQ0_PREFETCH_SETTINGS
constexpr uint32_t kSeg2HubpReq0PrefetchC    = 0x0640u; // HUBPREQ0_PREFETCH_SETTINGS_C
constexpr uint32_t kSeg2HubpReq0Vblank0      = 0x0641u; // HUBPREQ0_VBLANK_PARAMETERS_0
constexpr uint32_t kSeg2HubpReq0Vblank3      = 0x0644u; // HUBPREQ0_VBLANK_PARAMETERS_3
constexpr uint32_t kSeg2HubpReq0Flip0        = 0x0646u; // HUBPREQ0_FLIP_PARAMETERS_0
constexpr uint32_t kSeg2HubpReq0Flip1        = 0x0647u; // HUBPREQ0_FLIP_PARAMETERS_1
constexpr uint32_t kSeg2HubpReq0Flip2        = 0x0648u; // HUBPREQ0_FLIP_PARAMETERS_2
constexpr uint32_t kSeg2HubpReq0Nom0         = 0x0649u; // HUBPREQ0_NOM_PARAMETERS_0
constexpr uint32_t kSeg2HubpReq0Nom4         = 0x064du; // HUBPREQ0_NOM_PARAMETERS_4
constexpr uint32_t kSeg2HubpReq0Nom5         = 0x064eu; // HUBPREQ0_NOM_PARAMETERS_5
constexpr uint32_t kSeg2HubpReq0DrqLimit     = 0x0655u; // HUBPREQ0_DST_Y_DELTA_DRQ_LIMIT
constexpr uint32_t kSeg2HubpReq0Vblank5      = 0x065au; // HUBPREQ0_VBLANK_PARAMETERS_5 (REFCYC_PER_VM_GROUP_VBLANK)
constexpr uint32_t kSeg2HubpReq0Vblank6      = 0x065bu; // HUBPREQ0_VBLANK_PARAMETERS_6 (REFCYC_PER_VM_REQ_VBLANK)
constexpr uint32_t kSeg2HubpReq0Flip3        = 0x065cu; // HUBPREQ0_FLIP_PARAMETERS_3 (REFCYC_PER_VM_GROUP_FLIP)
constexpr uint32_t kSeg2HubpReq0Flip4        = 0x065du; // HUBPREQ0_FLIP_PARAMETERS_4 (REFCYC_PER_VM_REQ_FLIP)
constexpr uint32_t kSeg2HubpRet0Control      = 0x066du; // HUBPRET0_HUBPRET_CONTROL

constexpr uint32_t kHubpClkEnableBit         = 0x00000001u;
constexpr uint32_t kHubpNoOutstandingReqMask = (1u << 1);
constexpr uint32_t kHubpInBlankMask          = (1u << 3);
constexpr uint32_t kHubpVreadyAtOrAfterBit   = (1u << 8); // HUBP_VREADY_AT_OR_AFTER_VSYNC
constexpr uint32_t kHubpSoftResetBit         = (1u << 2);
constexpr uint32_t kHubpTimeoutClearBit      = (1u << 26);
constexpr uint32_t kHubpUnderflowClearBit    = (1u << 31);
constexpr uint32_t kHubpUnboundedReqMask     = (1u << 10);
constexpr uint32_t kHubpTtuDisableMask       = (1u << 12);
constexpr uint32_t kHubpDebugDbMissionMode   = (1u << 8); // HUBPREQ_DEBUG_DB mission mode
constexpr uint32_t kHubpRetPlane1BaseMask    = 0x00007ff0u; // DET_BUF_PLANE1_BASE_ADDRESS[14:4]
constexpr uint32_t kHubpVmpgSizeBit          = (1u << 0);   // DCHUBP_VMPG_CONFIG.VMPG_SIZE
constexpr uint32_t kHubpVmpgPteBufModeBit    = (1u << 1);   // DCHUBP_VMPG_CONFIG.PTE_BUFFER_MODE
constexpr uint32_t kHubpVmpgBigkFragShift    = 2u;          // DCHUBP_VMPG_CONFIG.BIGK_FRAGMENT_SIZE[6:2]
constexpr uint32_t kHubpVmpgBigkFragMask     = 0x0000007cu;
constexpr uint32_t kHubpForceOneRowBit       = (1u << 7);   // DCHUBP_VMPG_CONFIG.FORCE_ONE_ROW_FOR_FRAME
constexpr uint32_t kHubpVmSysAperMask        = 0x3fffffffu; // MC_VM_SYSTEM_APERTURE_{LOW,HIGH}_ADDR[29:0] (addr >> 18)
constexpr uint32_t kHubpVmL1TlbEnableVal     = (1u << 0) | (3u << 3); // ENABLE_L1_TLB=1, SYSTEM_ACCESS_MODE=3
constexpr uint32_t kDcnVmCtxDepthShift       = 1u;          // DCN_VM_CONTEXT*_CNTL.PAGE_TABLE_DEPTH[2:1]
constexpr uint32_t kDcnVmCtxBlockSizeShift   = 3u;          // DCN_VM_CONTEXT*_CNTL.PAGE_TABLE_BLOCK_SIZE[6:3]
constexpr uint32_t kDcnVmFaultClearBit       = (1u << 0);   // DCN_VM_FAULT_CNTL.DCN_VM_ERROR_STATUS_CLEAR
constexpr uint32_t kHubpFlipCtrl2GslBit      = (1u << 8); // SURFACE_GSL_ENABLE
constexpr uint32_t kCursorReqModeBit         = (1u << 2); // CURSOR_REQ_MODE
constexpr uint32_t kSurfCtrlDisallowedMask =
	DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_TMZ_MASK |
	DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK |
	DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__SECONDARY_SURFACE_DCC_EN_MASK;

// HUBP*_DCHUBP_MALL_CONFIG fields owned by MALL/SubVP (dcn401_hubp.c / dcn32_hwseq.c).
constexpr uint32_t kMallOwnedFieldsMask =
	DCN41_HUBP_DCHUBP_MALL_CONFIG__USE_MALL_SEL_MASK |
	DCN41_HUBP_DCHUBP_MALL_CONFIG__USE_MALL_FOR_CURSOR_MASK |
	DCN41_HUBP_DCHUBP_MALL_CONFIG__MALL_PREF_CMD_TYPE_MASK |
	DCN41_HUBP_DCHUBP_MALL_CONFIG__MALL_PREF_MODE_MASK;

constexpr uint32_t kMallPrefCmdTypeBit =
	(1u << DCN41_HUBP_DCHUBP_MALL_CONFIG__MALL_PREF_CMD_TYPE__SHIFT);

struct PrimaryModeInput {
	uint32_t hActive { 0u };
	uint32_t hTotal { 0u };
	uint32_t hFront { 0u };
	uint32_t hSync { 0u };
	uint32_t vActive { 0u };
	uint32_t vTotal { 0u };
	uint32_t vFront { 0u };
	uint32_t vSync { 0u };
	uint32_t pixelKHz { 0u };
	uint32_t pitchPixels { 0u };
	bool     hPositive { true };
	bool     vPositive { true };
	bool     isDp { false };
	uint8_t  dpLinkRateCode { 0u };
	uint8_t  lanes { 0u };
	bool     dscEnabled { false };
	uint8_t  dscSlices { 0u };
	uint16_t dscBppX16 { 0u };
	uint8_t  bpc { 8u };
	bool     outputYCbCr420 { false };
	bool     cursorEnabled { false };
	uint32_t cursorWidth { 0u };
	uint32_t cursorHeight { 0u };
	bool     isHdmiFrl { false };
	bool     odmCombined { false };
	uint8_t  srcBytesPerPixel { 4u }; // 4 = 32-bit, 8 = FP16
	uint8_t  swizzleMode { 0u };      // 0 = linear, 3 = SW_64KB_2D
	bool     dccEnable { false };
};

inline bool map_dp_link_rate(uint8_t rateCode, rdna4dml::Link &out) {
	switch (rateCode) {
	case 0x06u: out = rdna4dml::Link::DpRbr; return true;
	case 0x0au: out = rdna4dml::Link::DpHbr; return true;
	case 0x14u: out = rdna4dml::Link::DpHbr2; return true;
	case 0x1eu: out = rdna4dml::Link::DpHbr3; return true;
	case 0x01u: out = rdna4dml::Link::DpUhbr10; return true;
	case 0x04u: out = rdna4dml::Link::DpUhbr13_5; return true;
	case 0x02u: out = rdna4dml::Link::DpUhbr20; return true;
	default: return false;
	}
}

inline bool build_primary_stream(const PrimaryModeInput &mode, rdna4dml::Stream &out) {
	out = {};
	if (!mode.hActive || mode.hActive >= mode.hTotal || !mode.hFront || !mode.hSync ||
	    !mode.vActive || mode.vActive >= mode.vTotal || !mode.vFront || !mode.vSync ||
	    !mode.pixelKHz || mode.pitchPixels < mode.hActive || (mode.pitchPixels % 32u) != 0u) {
		return false;
	}
	if (mode.hFront >= mode.hTotal - mode.hActive || mode.hSync > mode.hTotal - mode.hActive - mode.hFront ||
	    mode.vFront >= mode.vTotal - mode.vActive || mode.vSync > mode.vTotal - mode.vActive - mode.vFront) {
		return false;
	}
	if (mode.cursorEnabled && (mode.cursorWidth == 0u || mode.cursorWidth > 256u ||
	                           mode.cursorHeight == 0u || mode.cursorHeight > 256u)) {
		return false;
	}
	const uint8_t bpc = mode.bpc ? mode.bpc : 8u;
	if (bpc != 8u && bpc != 10u && bpc != 12u) return false;
	const uint8_t bpp = mode.srcBytesPerPixel ? mode.srcBytesPerPixel : 4u;
	if (bpp != 4u && bpp != 8u) return false;
	if (mode.swizzleMode != 0u && mode.swizzleMode != 3u) return false;
	if (mode.dccEnable && mode.swizzleMode != 3u) return false;

	out.hActive = mode.hActive;
	out.hTotal = mode.hTotal;
	out.hFront = mode.hFront;
	out.hSync = mode.hSync;
	out.vActive = mode.vActive;
	out.vTotal = mode.vTotal;
	out.vFront = mode.vFront;
	out.vSync = mode.vSync;
	out.pixelKHz = mode.pixelKHz;
	out.pitchPixels = mode.pitchPixels;
	out.bpc = bpc;
	out.cursorWidth = mode.cursorEnabled ? static_cast<uint16_t>(mode.cursorWidth) : 0u;
	out.srcBytesPerPixel = bpp;
	out.swizzleMode = mode.swizzleMode;
	out.dccEnable = mode.dccEnable;

	if (!mode.isDp) {
		out.lanes = 0u;
		if (mode.isHdmiFrl) {
			out.link = rdna4dml::Link::HdmiFrl;
			if (mode.dscEnabled) {
				if ((mode.dscSlices != 1u && mode.dscSlices != 2u &&
				     mode.dscSlices != 4u && mode.dscSlices != 8u) ||
				    mode.dscBppX16 < 128u || mode.dscBppX16 > 256u) {
					return false;
				}
				out.dscSlices = mode.dscSlices;
				out.dscBppX16 = mode.dscBppX16;
				out.outputYCbCr420 = false;
			} else {
				out.dscSlices = 0u;
				out.dscBppX16 = 0u;
				out.outputYCbCr420 = mode.outputYCbCr420;
			}
			return true;
		}
		if (mode.dscEnabled) return false;
		out.link = rdna4dml::Link::HdmiTmds;
		out.dscSlices = 0u;
		out.dscBppX16 = 0u;
		out.outputYCbCr420 = mode.outputYCbCr420;
		return true;
	}

	if (!map_dp_link_rate(mode.dpLinkRateCode, out.link)) return false;
	if (mode.lanes != 1u && mode.lanes != 2u && mode.lanes != 4u) return false;
	out.lanes = mode.lanes;
	if (mode.dscEnabled) {
		if ((mode.dscSlices != 1u && mode.dscSlices != 2u && mode.dscSlices != 4u && mode.dscSlices != 8u) ||
		    mode.dscBppX16 < 128u || mode.dscBppX16 > 256u) {
			return false;
		}
		out.dscSlices = mode.dscSlices;
		out.dscBppX16 = mode.dscBppX16;
	} else {
		out.dscSlices = 0u;
		out.dscBppX16 = 0u;
	}
	return true;
}

inline rdna4det::WatermarkSet to_watermark_set(const rdna4dml::Watermarks &w) {
	rdna4det::WatermarkSet s {};
	s.urgent = w.urgent;
	s.fracUrgBwNom = (w.fracUrgBwNom > 0x3ffu) ? 0x3ffu : w.fracUrgBwNom;
	s.fracUrgBwFlip = (w.fracUrgBwFlip > 0x3ffu) ? 0x3ffu : w.fracUrgBwFlip;
	s.fracUrgBwMall = (w.fracUrgBwMall > 0x3ffu) ? 0x3ffu : w.fracUrgBwMall;
	s.refcycPerTripToMem = w.refcycPerTripToMem;
	s.refcycPerMetaTrip = w.refcycPerMetaTrip;
	s.usrRetrain = w.usrRetrain;
	s.srEnter = w.srEnter;
	s.srExit = w.srExit;
	s.uclkPstate = w.uclkPstate;
	s.uclkPstate1 = w.tempReadOrPpt ? w.tempReadOrPpt : w.uclkPstate;
	s.fclkPstate = w.fclkPstate;
	s.fclkPstate1 = w.fclkPstate;
	return s;
}

inline bool convert_watermarks(const rdna4dml::Result &solved, rdna4det::HubbubWatermarks &out) {
	if (solved.watermarkCount == 0u || solved.watermarkCount > rdna4dml::kMaxWatermarks) return false;
	out.setA = to_watermark_set(solved.watermarks[0]);
	out.setB = to_watermark_set(solved.watermarkCount >= 2u ? solved.watermarks[1] : solved.watermarks[0]);
	return true;
}

// Compute compacted FAMS2 slot route for one physical pipe instance.
inline bool route_for_single_pipe(uint32_t enabledPipes, uint32_t inst, rdna4fams2::PlaneRoute &out) {
	out = {};
	if (inst >= rdna4fams2::kPipeCount || (enabledPipes & (1u << inst)) == 0u ||
	    (enabledPipes & ~rdna4fams2::kPipeMask) != 0u) {
		return false;
	}
	uint32_t slot = 0u;
	for (uint32_t p = 0u; p < rdna4fams2::kPipeCount; ++p) {
		if ((enabledPipes & (1u << p)) == 0u) continue;
		if (p == inst) {
			const uint8_t slotBit = static_cast<uint8_t>(1u << slot);
			out.otg = static_cast<uint8_t>(inst);
			out.planeCount = 1u;
			out.pipeSlots = slotBit;
			out.odmHeads = slotBit;
			out.hubps = static_cast<uint8_t>(1u << inst);
			return true;
		}
		++slot;
	}
	return false;
}

// Compute compacted FAMS2 slot route for a 1:1 or 2:1 ODM stream.
inline bool route_for_pipes(uint32_t enabledPipes, uint32_t leadInst, uint32_t partnerInst,
                            rdna4fams2::PlaneRoute &out) {
	if (partnerInst == kNoPipe) {
		return route_for_single_pipe(enabledPipes, leadInst, out);
	}
	out = {};
	if (leadInst >= rdna4fams2::kPipeCount || partnerInst >= rdna4fams2::kPipeCount ||
	    leadInst == partnerInst || (enabledPipes & ~rdna4fams2::kPipeMask) != 0u) {
		return false;
	}
	const uint32_t needMask = (1u << leadInst) | (1u << partnerInst);
	if ((enabledPipes & needMask) != needMask) return false;
	uint8_t slotMask = 0u;
	uint32_t slot = 0u;
	for (uint32_t p = 0u; p < rdna4fams2::kPipeCount; ++p) {
		if ((enabledPipes & (1u << p)) == 0u) continue;
		if (p == leadInst || p == partnerInst) {
			slotMask = static_cast<uint8_t>(slotMask | (1u << slot));
		}
		++slot;
	}
	out.otg = static_cast<uint8_t>(leadInst);
	out.planeCount = 1u;
	out.pipeSlots = slotMask;
	out.odmHeads = slotMask;
	out.hubps = static_cast<uint8_t>(needMask);
	return true;
}

inline uint32_t read_enabled_pipes_mask(const rdna4det::Hw &hw) {
	if (!hw.rdSeg2) return 0u;
	const uint32_t pipeDis = hw.rdSeg2(hw.cookie, DCN41_CC_DC_PIPE_DIS);
	if (pipeDis == UINT32_MAX) return 0u;
	return (~pipeDis) & rdna4fams2::kPipeMask;
}

// Verify the set of lit hardware OTGs equals expectedOtgMask exactly (no missing or unaccounted active OTGs).
inline bool active_otgs_match(const rdna4det::Hw &hw, uint32_t expectedOtgMask) {
	if (!hw.rdSeg2 || expectedOtgMask == 0u || (expectedOtgMask & ~rdna4fams2::kPipeMask) != 0u) {
		return false;
	}
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		const uint32_t otg = hw.rdSeg2(hw.cookie, rdna4det::kSeg2Otg0Control + p * rdna4det::kSeg2OtgStride);
		if (otg == UINT32_MAX) return false;
		const bool active = (otg & rdna4det::kOtgActiveMask) != 0u;
		const bool expectActive = (expectedOtgMask & (1u << p)) != 0u;
		if (active != expectActive) return false;
	}
	return true;
}

// Verify mainPipe is the sole lit primary OTG.
inline bool single_active_otg(const rdna4det::Hw &hw, uint32_t mainPipe) {
	if (mainPipe >= rdna4det::kNumPipes) return false;
	return active_otgs_match(hw, 1u << mainPipe);
}

// Hardware defense-in-depth VRR check: returns true (fail closed) if OTG has VRR enabled or is unreadable.
inline bool otg_vrr_hw_active(const rdna4det::Hw &hw, uint32_t otg) {
	if (!hw.rdSeg2 || otg >= rdna4det::kNumPipes) return true;
	const uint32_t ctrl = hw.rdSeg2(hw.cookie, kSeg2Otg0VTotalControl + otg * rdna4modeset::kSeg2OtgStride);
	if (ctrl == UINT32_MAX) return true;
	return (ctrl & kOtgVTotalVrrActiveMask) != 0u;
}

inline bool any_active_otg_vrr_hw_active(const rdna4det::Hw &hw, uint32_t otgMask) {
	if (!hw.rdSeg2 || (otgMask & ~rdna4fams2::kPipeMask) != 0u) return true;
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if ((otgMask & (1u << p)) != 0u && otg_vrr_hw_active(hw, p)) {
			return true;
		}
	}
	return false;
}

// Verify committed OTG total registers match mode geometry (if programmed, or unconditionally when requireNonZero).
inline bool verify_live_otg_timing(const rdna4det::Hw &hw, uint32_t otg,
                                   const PrimaryModeInput &mode, bool requireNonZero) {
	if (!hw.rdSeg2 || otg >= rdna4det::kNumPipes || mode.hTotal == 0u || mode.vTotal == 0u) return false;
	const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t rawH = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HTotal + ob);
	const uint32_t rawV = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VTotal + ob);
	if (rawH == UINT32_MAX || rawV == UINT32_MAX) return false;
	if (rawH == 0u && rawV == 0u) return !requireNonZero;
	return ((rawH & 0x7fffu) + 1u) == mode.hTotal && ((rawV & 0x7fffu) + 1u) == mode.vTotal;
}

// Read committed OTG timing, HUBP surface/pitch/tiling/DCC, and OPTC 2:1 ODM topology from live DCN regs.
// Fails closed if OTG is inactive, HUBP is blanked, TMZ is set, swizzle is unsupported, or timing is invalid.
inline bool read_live_otg_timing(const rdna4det::Hw &hw, uint32_t otg, uint32_t pixelKHz,
                                 PrimaryModeInput &out, uint32_t *outPartnerPipe = nullptr) {
	if (outPartnerPipe) *outPartnerPipe = kNoPipe;
	if (!hw.rdSeg2 || otg >= rdna4det::kNumPipes || pixelKHz == 0u) return false;
	const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t odmB = otg * rdna4modeset::kSeg2OdmStride;
	const uint32_t otgCtrl = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0Control + ob);
	if (otgCtrl == UINT32_MAX || (otgCtrl & rdna4det::kOtgActiveMask) == 0u) return false;

	const uint32_t rawH = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HTotal + ob);
	const uint32_t rawHBlank = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HBlankSE + ob);
	const uint32_t rawHSync = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HSyncA + ob);
	const uint32_t rawHSyncCntl = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HSyncACntl + ob);
	const uint32_t rawV = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VTotal + ob);
	const uint32_t rawVBlank = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VBlankSE + ob);
	const uint32_t rawVSync = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VSyncA + ob);
	const uint32_t rawVSyncCntl = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VSyncACntl + ob);
	if (rawH == UINT32_MAX || rawHBlank == UINT32_MAX || rawHSync == UINT32_MAX ||
	    rawHSyncCntl == UINT32_MAX || rawV == UINT32_MAX || rawVBlank == UINT32_MAX ||
	    rawVSync == UINT32_MAX || rawVSyncCntl == UINT32_MAX) {
		return false;
	}
	const uint32_t hTotal = (rawH & 0x7fffu) + 1u;
	const uint32_t hBlankStart = rawHBlank & 0x7fffu;
	const uint32_t hBlankEnd = (rawHBlank >> 16) & 0x7fffu;
	const uint32_t hSync = (rawHSync >> 16) & 0x7fffu;
	const uint32_t vTotal = (rawV & 0x7fffu) + 1u;
	const uint32_t vBlankStart = rawVBlank & 0x7fffu;
	const uint32_t vBlankEnd = (rawVBlank >> 16) & 0x7fffu;
	const uint32_t vSync = (rawVSync >> 16) & 0x7fffu;
	if (hBlankStart <= hBlankEnd || hBlankStart >= hTotal || hSync == 0u ||
	    vBlankStart <= vBlankEnd || vBlankStart >= vTotal || vSync == 0u) {
		return false;
	}
	const uint32_t hActive = hBlankStart - hBlankEnd;
	const uint32_t hFront = hTotal - hBlankStart;
	const uint32_t vActive = vBlankStart - vBlankEnd;
	const uint32_t vFront = vTotal - vBlankStart;
	if (hSync > hBlankEnd || vSync > vBlankEnd) return false;

	const uint32_t srcSel = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2OptcDataSrcSel + odmB);
	if (srcSel == UINT32_MAX) return false;
	const uint32_t odmSegsMinus1 = srcSel & 3u;
	if (odmSegsMinus1 > 1u) return false; // 4:1 ODM not supported for FAMS2
	uint32_t leadPipe = otg;
	uint32_t partnerPipe = kNoPipe;
	if (srcSel != 0u) {
		const uint32_t seg0 = (srcSel >> 16) & 0xfu;
		if (seg0 >= rdna4det::kNumPipes || seg0 != otg) return false;
		leadPipe = seg0;
		if (odmSegsMinus1 == 1u) {
			const uint32_t seg1 = (srcSel >> 20) & 0xfu;
			if (seg1 >= rdna4det::kNumPipes || seg1 == leadPipe) return false;
			partnerPipe = seg1;
		}
	}

	const uint32_t mh = leadPipe * rdna4det::kSeg2HubpStride;
	const uint32_t hubpCntl = hw.rdSeg2(hw.cookie, DCN41_HUBP_DCHUBP_CNTL(leadPipe));
	const uint32_t rawPitch = hw.rdSeg2(hw.cookie, kSeg2HubpReq0SurfPitch + mh);
	const uint32_t tiling = hw.rdSeg2(hw.cookie, kSeg2Hubp0TilingConfig + mh);
	const uint32_t surfCtrl = hw.rdSeg2(hw.cookie, kSeg2HubpReq0SurfCtrl + mh);
	const uint32_t cnvcFmt = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Cnvc0PixFmt +
	                                              leadPipe * rdna4modeset::kSeg2CnvcStride);
	if (hubpCntl == UINT32_MAX || rawPitch == UINT32_MAX || tiling == UINT32_MAX ||
	    surfCtrl == UINT32_MAX || cnvcFmt == UINT32_MAX) {
		return false;
	}
	if ((hubpCntl & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u) return false;
	if ((surfCtrl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_TMZ_MASK) != 0u) return false;
	const uint32_t pitch = (rawPitch & 0x3fffu) + 1u;
	if (pitch < hActive || (pitch % 32u) != 0u) return false;
	const uint32_t swMode = tiling & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK;
	if (swMode != 0u && swMode != 3u) return false;
	const bool dccEn =
		(surfCtrl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK) != 0u;
	if (dccEn && swMode != 3u) return false;
	if (partnerPipe != kNoPipe) {
		const uint32_t pCntl = hw.rdSeg2(hw.cookie, DCN41_HUBP_DCHUBP_CNTL(partnerPipe));
		if (pCntl == UINT32_MAX || (pCntl & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u) {
			return false;
		}
	}

	out.hActive = hActive;
	out.hTotal = hTotal;
	out.hFront = hFront;
	out.hSync = hSync;
	out.vActive = vActive;
	out.vTotal = vTotal;
	out.vFront = vFront;
	out.vSync = vSync;
	out.pixelKHz = pixelKHz;
	out.pitchPixels = pitch;
	out.hPositive = (rawHSyncCntl & 1u) == 0u;
	out.vPositive = (rawVSyncCntl & 1u) == 0u;
	out.odmCombined = (partnerPipe != kNoPipe);
	out.srcBytesPerPixel = ((cnvcFmt & 0x7fu) == kCnvcPixFmtArgb16161616F) ? 8u : 4u;
	out.swizzleMode = static_cast<uint8_t>(swMode);
	out.dccEnable = dccEn;
	if (outPartnerPipe) *outPartnerPipe = partnerPipe;
	return true;
}

// Select an idle, non-conflicting phantom pipe (preferring OTG1..3/HUBP1..3) that is unfused,
// powered on, not in reservedMask (active main pipes, ODM partners, already-allocated phantoms,
// or software-occupied pipes), OTG-off, and HUBP-idle/blanked.
inline bool select_phantom_pipe_excluding(const rdna4det::Hw &hw, uint32_t mainPipe,
                                          uint32_t reservedMask,
                                          uint32_t *outPhantomPipe, uint32_t *outEnabledPipes) {
	if (!hw.rdSeg2 || mainPipe >= rdna4det::kNumPipes || !outPhantomPipe || !outEnabledPipes) return false;
	*outPhantomPipe = kNoPipe;
	*outEnabledPipes = 0u;

	const uint32_t enabledPipes = read_enabled_pipes_mask(hw);
	if ((enabledPipes & (1u << mainPipe)) == 0u) return false;

	const uint32_t mainOtg = hw.rdSeg2(hw.cookie, rdna4det::kSeg2Otg0Control + mainPipe * rdna4det::kSeg2OtgStride);
	const uint32_t mainHubp = hw.rdSeg2(hw.cookie, DCN41_HUBP_DCHUBP_CNTL(mainPipe));
	if (mainOtg == UINT32_MAX || mainHubp == UINT32_MAX) return false;
	if ((mainOtg & rdna4det::kOtgActiveMask) == 0u) return false;
	if ((mainHubp & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u) return false;
	const uint32_t mainVtgSel = (mainHubp & DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL_MASK) >>
	                            DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL__SHIFT;
	if (mainVtgSel != mainPipe) return false;

	uint32_t busyMask = reservedMask | (1u << mainPipe);
	static constexpr uint32_t kOrder[rdna4det::kNumPipes] = { 1u, 2u, 3u, 0u };
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if ((enabledPipes & (1u << p)) == 0u) {
			busyMask |= (1u << p);
			continue;
		}
		if ((busyMask & (1u << p)) != 0u) continue;
		// Check DOMAIN_PG_STATUS before reading HUBP/OTG so power-gated pipes are never poked.
		const uint32_t pgStat = hw.rdSeg2(hw.cookie, kSeg2Domain0PgStatus + p * kSeg2DomainPgStride);
		if (pgStat == UINT32_MAX) return false;
		if ((pgStat & kDomainPgPwrStatusMask) != 0u) {
			busyMask |= (1u << p);
			continue;
		}
		const uint32_t otg = hw.rdSeg2(hw.cookie, rdna4det::kSeg2Otg0Control + p * rdna4det::kSeg2OtgStride);
		const uint32_t hubp = hw.rdSeg2(hw.cookie, DCN41_HUBP_DCHUBP_CNTL(p));
		const uint32_t hubpClk = hw.rdSeg2(hw.cookie, kSeg2Hubp0ClkCntl + p * rdna4det::kSeg2HubpStride);
		if (otg == UINT32_MAX || hubp == UINT32_MAX || hubpClk == UINT32_MAX) {
			return false;
		}
		const bool otgLit = (otg & rdna4det::kOtgActiveMask) != 0u;
		const bool hubpActive = ((hubpClk & kHubpClkEnableBit) != 0u) &&
		    ((hubp & (DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK | kHubpInBlankMask)) == 0u);
		if (otgLit || hubpActive) busyMask |= (1u << p);
	}

	for (uint32_t idx = 0u; idx < rdna4det::kNumPipes; ++idx) {
		const uint32_t cand = kOrder[idx];
		if ((busyMask & (1u << cand)) == 0u) {
			*outPhantomPipe = cand;
			*outEnabledPipes = enabledPipes;
			return true;
		}
	}
	return false;
}

inline bool select_phantom_pipe(const rdna4det::Hw &hw, uint32_t mainPipe,
                                uint32_t softwareOccupiedMask,
                                uint32_t *outPhantomPipe, uint32_t *outEnabledPipes) {
	return select_phantom_pipe_excluding(hw, mainPipe, softwareOccupiedMask, outPhantomPipe, outEnabledPipes);
}

inline bool poll_seg2_bits(const rdna4det::Hw &hw, uint32_t reg, uint32_t mask,
                           bool wantSet, uint32_t maxIters) {
	for (uint32_t i = 0u; i < maxIters; ++i) {
		const uint32_t v = hw.rdSeg2(hw.cookie, reg);
		if (v == UINT32_MAX) return false;
		if (((v & mask) != 0u) == wantSet) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	return false;
}

// Decode live hardware HUBP surface mode (BPP, swizzle, DCC) on `pipe`.
// Rejects 0xFFFFFFFFu MMIO loss, TMZ, unsupported swizzle modes, and DCC without SW_64KB_2D.
inline bool read_live_hubp_surface_mode(const rdna4det::Hw &hw, uint32_t pipe,
                                        uint8_t *bppOut, uint8_t *swOut, bool *dccOut) {
	if (!hw.rdSeg2 || pipe >= rdna4det::kNumPipes) return false;
	const uint32_t mh = pipe * rdna4det::kSeg2HubpStride;
	const uint32_t surfCfg = hw.rdSeg2(hw.cookie, kSeg2Hubp0SurfConfig + mh);
	const uint32_t tiling = hw.rdSeg2(hw.cookie, kSeg2Hubp0TilingConfig + mh);
	const uint32_t surfCtrl = hw.rdSeg2(hw.cookie, kSeg2HubpReq0SurfCtrl + mh);
	const uint32_t cnvcFmt = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Cnvc0PixFmt +
	                                              pipe * rdna4modeset::kSeg2CnvcStride);
	if (surfCfg == UINT32_MAX || tiling == UINT32_MAX || surfCtrl == UINT32_MAX ||
	    cnvcFmt == UINT32_MAX) {
		return false;
	}
	if ((surfCtrl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_TMZ_MASK) != 0u) {
		return false;
	}
	const uint32_t swMode = tiling & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK;
	if (swMode != 0u && swMode != 3u) return false;
	const bool dccEn =
		(surfCtrl & DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK) != 0u;
	if (dccEn && swMode != 3u) return false;
	const bool isFp16 = ((cnvcFmt & 0x7fu) == kCnvcPixFmtArgb16161616F) ||
	                    ((surfCfg & 0x7fu) == kCnvcPixFmtArgb16161616F);
	if (bppOut) *bppOut = isFp16 ? 8u : 4u;
	if (swOut) *swOut = static_cast<uint8_t>(swMode);
	if (dccOut) *dccOut = dccEn;
	return true;
}

inline bool enable_phantom_dtbclk_p(const rdna4det::Hw &hw, uint32_t phantomPipe) {
	if (!hw.rdSeg1 || !hw.wrSeg1 || phantomPipe >= rdna4det::kNumPipes) {
		return false;
	}
	const uint32_t gate5 = hw.rdSeg1(hw.cookie, kSeg1DccgGateDisable5);
	const uint32_t dtbCntl = hw.rdSeg1(hw.cookie, kSeg1DtbclkPCntl);
	if (gate5 == UINT32_MAX || dtbCntl == UINT32_MAX) return false;
	const uint32_t dtbShift = 3u * phantomPipe;
	const uint32_t nextDtb = (dtbCntl & ~(0x3u << dtbShift)) | (1u << (dtbShift + 2u));
	// DCCG_GATE_DISABLE_CNTL3 SYMCLK32_SE/LE bits belong exclusively to DP 128b/132b HPO;
	// SubVP phantom pipes only use DTBCLK_P in CNTL5 + DTBCLK_P_CNTL.
	return hw.wrSeg1(hw.cookie, kSeg1DccgGateDisable5, gate5 | (1u << phantomPipe)) &&
	       hw.wrSeg1(hw.cookie, kSeg1DtbclkPCntl, nextDtb);
}

inline bool program_phantom_dp_dto(const rdna4det::Hw &hw, uint32_t phantomPipe,
                                   uint32_t pixelKHz, uint32_t dpRefKHz) {
	if (!hw.rdSeg1 || !hw.wrSeg1 || phantomPipe >= rdna4det::kNumPipes ||
	    pixelKHz == 0u || dpRefKHz == 0u) {
		return false;
	}
	const uint64_t pixclkHz = static_cast<uint64_t>(pixelKHz) * 1000ull;
	const uint64_t refclkHz = static_cast<uint64_t>(dpRefKHz) * 1000ull;
	const uint64_t dtoInt = pixclkHz / refclkHz;
	const uint64_t dtoPhase = pixclkHz - dtoInt * refclkHz;
	const uint64_t dtoModulo = refclkHz;
	if (dtoInt > 0xfu || (dtoInt == 0u && dtoPhase == 0u) || dtoModulo > UINT32_MAX) {
		return false;
	}
	const uint32_t rateDiv = hw.rdSeg1(hw.cookie, rdna4modeset::kSeg1OtgPixRateDiv);
	const uint32_t rateCntl = hw.rdSeg1(hw.cookie, rdna4modeset::kSeg1Otg0PixRateCntl + phantomPipe * 4u);
	if (rateDiv == UINT32_MAX || rateCntl == UINT32_MAX) return false;
	const uint32_t divShift = 1u + 5u * phantomPipe;
	const uint32_t nextDiv = (rateDiv & ~(0xfu << divShift)) |
	                         ((static_cast<uint32_t>(dtoInt) & 0xfu) << divShift);
	return hw.wrSeg1(hw.cookie, rdna4modeset::kSeg1DpDto0Phase + phantomPipe * 4u,
	                 static_cast<uint32_t>(dtoPhase)) &&
	       hw.wrSeg1(hw.cookie, rdna4modeset::kSeg1DpDto0Modulo + phantomPipe * 4u,
	                 static_cast<uint32_t>(dtoModulo)) &&
	       hw.wrSeg1(hw.cookie, rdna4modeset::kSeg1OtgPixRateDiv, nextDiv) &&
	       hw.wrSeg1(hw.cookie, rdna4modeset::kSeg1Otg0PixRateCntl + phantomPipe * 4u,
	                 rateCntl | kOtgPixRateDpDtoBits);
}

inline bool connect_phantom_mpcc(const rdna4det::Hw &hw, uint32_t phantomPipe) {
	if (!hw.rdSeg3 || !hw.wrSeg3 || phantomPipe >= rdna4det::kNumPipes) return false;
	const uint32_t mb = phantomPipe * kSeg3MpccStride;
	const uint32_t muxReg = kSeg3MpcOut0Mux + phantomPipe * kSeg3MpcOutStride;
	const uint32_t mpccCtrl = hw.rdSeg3(hw.cookie, kSeg3Mpcc0Control + mb);
	const uint32_t outMux = hw.rdSeg3(hw.cookie, muxReg);
	if (mpccCtrl == UINT32_MAX || outMux == UINT32_MAX) return false;
	return hw.wrSeg3(hw.cookie, kSeg3Mpcc0TopSel + mb, phantomPipe) &&
	       hw.wrSeg3(hw.cookie, kSeg3Mpcc0BotSel + mb, kMpccSelDisconnected) &&
	       hw.wrSeg3(hw.cookie, kSeg3Mpcc0OppId + mb, phantomPipe) &&
	       hw.wrSeg3(hw.cookie, kSeg3Mpcc0Control + mb, (mpccCtrl & ~kMpccModeMask) | kMpccModeTopOnly) &&
	       hw.wrSeg3(hw.cookie, muxReg, (outMux & ~0xfu) | phantomPipe);
}

inline void disconnect_phantom_mpcc(const rdna4det::Hw &hw, uint32_t phantomPipe) {
	if (!hw.rdSeg3 || !hw.wrSeg3 || phantomPipe >= rdna4det::kNumPipes) return;
	const uint32_t mb = phantomPipe * kSeg3MpccStride;
	const uint32_t muxReg = kSeg3MpcOut0Mux + phantomPipe * kSeg3MpcOutStride;
	const uint32_t outMux = hw.rdSeg3(hw.cookie, muxReg);
	if (outMux != UINT32_MAX) {
		(void)hw.wrSeg3(hw.cookie, muxReg, (outMux & ~0xfu) | kMpccSelDisconnected);
	}
	(void)hw.wrSeg3(hw.cookie, kSeg3Mpcc0TopSel + mb, kMpccSelDisconnected);
	(void)hw.wrSeg3(hw.cookie, kSeg3Mpcc0BotSel + mb, kMpccSelDisconnected);
	(void)hw.wrSeg3(hw.cookie, kSeg3Mpcc0OppId + mb, kMpccSelDisconnected);
	const uint32_t mpccCtrl = hw.rdSeg3(hw.cookie, kSeg3Mpcc0Control + mb);
	if (mpccCtrl != UINT32_MAX && (mpccCtrl & kMpccModeMask) != 0u) {
		(void)hw.wrSeg3(hw.cookie, kSeg3Mpcc0Control + mb, mpccCtrl & ~kMpccModeMask);
	}
}

inline void disable_phantom_pixel_clock(const rdna4det::Hw &hw, uint32_t phantomPipe) {
	if (!hw.rdSeg1 || !hw.wrSeg1 || phantomPipe >= rdna4det::kNumPipes) return;
	const uint32_t rateCntlReg = rdna4modeset::kSeg1Otg0PixRateCntl + phantomPipe * 4u;
	const uint32_t rateCntl = hw.rdSeg1(hw.cookie, rateCntlReg);
	if (rateCntl != UINT32_MAX && (rateCntl & kOtgPixRateDpDtoBits) != 0u) {
		(void)hw.wrSeg1(hw.cookie, rateCntlReg, rateCntl & ~kOtgPixRateDpDtoBits);
	}
	const uint32_t dtbEnBit = 1u << (3u * phantomPipe + 2u);
	const uint32_t dtbCntl = hw.rdSeg1(hw.cookie, kSeg1DtbclkPCntl);
	if (dtbCntl != UINT32_MAX && (dtbCntl & dtbEnBit) != 0u) {
		(void)hw.wrSeg1(hw.cookie, kSeg1DtbclkPCntl, dtbCntl & ~dtbEnBit);
	}
	const uint32_t gateBit = 1u << phantomPipe;
	const uint32_t gate5 = hw.rdSeg1(hw.cookie, kSeg1DccgGateDisable5);
	if (gate5 != UINT32_MAX && (gate5 & gateBit) != 0u) {
		(void)hw.wrSeg1(hw.cookie, kSeg1DccgGateDisable5, gate5 & ~gateBit);
	}
	(void)hw.wrSeg1(hw.cookie, rdna4modeset::kSeg1DpDto0Phase + phantomPipe * 4u, 0u);
	(void)hw.wrSeg1(hw.cookie, rdna4modeset::kSeg1DpDto0Modulo + phantomPipe * 4u, 0u);
}

inline bool enable_phantom_dpp_clock(const rdna4det::Hw &hw, uint32_t phantomPipe) {
	if (!hw.rdSeg1 || !hw.wrSeg1 || !hw.rdSeg2 || !hw.wrSeg2 || phantomPipe >= rdna4det::kNumPipes) {
		return false;
	}
	const uint32_t gate6 = hw.rdSeg1(hw.cookie, kSeg1DccgGateDisable6);
	const uint32_t dppCtrl = hw.rdSeg1(hw.cookie, kSeg1DppClkCtrl);
	const uint32_t dppTopReg = kSeg2DppTop0Control + phantomPipe * kSeg2DppStride;
	const uint32_t dppTop = hw.rdSeg2(hw.cookie, dppTopReg);
	if (gate6 == UINT32_MAX || dppCtrl == UINT32_MAX || dppTop == UINT32_MAX) return false;
	// Ensure DPPCLK<p>_ROOT_GATE_DISABLE=1 (dccg35_set_dppclk_rcg); leave UEFI-set bits intact on disarm.
	const uint32_t rootGateBit = 1u << phantomPipe;
	if ((gate6 & rootGateBit) == 0u) {
		if (!hw.wrSeg1(hw.cookie, kSeg1DccgGateDisable6, gate6 | rootGateBit)) return false;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	return hw.wrSeg1(hw.cookie, kSeg1DppClk0DtoParam + phantomPipe, kDppClkDtoUnit) &&
	       hw.wrSeg1(hw.cookie, kSeg1DppClkCtrl, dppCtrl | (1u << (3u * phantomPipe))) &&
	       hw.wrSeg2(hw.cookie, dppTopReg, dppTop | kDppClockEnableBit);
}

inline void disable_phantom_dpp_clock(const rdna4det::Hw &hw, uint32_t phantomPipe) {
	if (phantomPipe >= rdna4det::kNumPipes) return;
	if (hw.rdSeg2 && hw.wrSeg2) {
		const uint32_t dppTopReg = kSeg2DppTop0Control + phantomPipe * kSeg2DppStride;
		const uint32_t dppTop = hw.rdSeg2(hw.cookie, dppTopReg);
		if (dppTop != UINT32_MAX && (dppTop & kDppClockEnableBit) != 0u) {
			(void)hw.wrSeg2(hw.cookie, dppTopReg, dppTop & ~kDppClockEnableBit);
		}
	}
	if (hw.rdSeg1 && hw.wrSeg1) {
		const uint32_t dppEnBit = 1u << (3u * phantomPipe);
		const uint32_t dppCtrl = hw.rdSeg1(hw.cookie, kSeg1DppClkCtrl);
		if (dppCtrl != UINT32_MAX && (dppCtrl & dppEnBit) != 0u) {
			(void)hw.wrSeg1(hw.cookie, kSeg1DppClkCtrl, dppCtrl & ~dppEnBit);
		}
		(void)hw.wrSeg1(hw.cookie, kSeg1DppClk0DtoParam + phantomPipe, 0u);
	}
}

inline bool clear_arb_mall_ss(const rdna4det::Hw &hw) {
	if (!hw.rdSeg2 || !hw.wrSeg2) return false;
	const uint32_t raw = hw.rdSeg2(hw.cookie, DCN41_DCHUBBUB_ARB_MALL_CNTL);
	if (raw == UINT32_MAX) return false;
	constexpr uint32_t kSsBit = DCN41_DCHUBBUB_ARB_MALL_CNTL__GLOBAL_USE_MALL_FOR_SS_MASK;
	if ((raw & kSsBit) == 0u) return true;
	if (!hw.wrSeg2(hw.cookie, DCN41_DCHUBBUB_ARB_MALL_CNTL, raw & ~kSsBit)) return false;
	const uint32_t rb = hw.rdSeg2(hw.cookie, DCN41_DCHUBBUB_ARB_MALL_CNTL);
	return rb != UINT32_MAX && (rb & kSsBit) == 0u;
}

inline bool write_hubp_mall_fields(const rdna4det::Hw &hw, uint32_t pipe, uint32_t ownedFields) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || pipe >= rdna4det::kNumPipes) return false;
	const uint32_t reg = DCN41_HUBP_DCHUBP_MALL_CONFIG(pipe);
	const uint32_t cur = hw.rdSeg2(hw.cookie, reg);
	if (cur == UINT32_MAX) return false;
	const uint32_t next = (cur & ~kMallOwnedFieldsMask) | (ownedFields & kMallOwnedFieldsMask);
	if (!hw.wrSeg2(hw.cookie, reg, next)) return false;
	const uint32_t rb = hw.rdSeg2(hw.cookie, reg);
	return rb != UINT32_MAX && (rb & kMallOwnedFieldsMask) == (ownedFields & kMallOwnedFieldsMask);
}

// Disarm one or more phantom pipes and clear MALL_CONFIG/FORCE_ONE_ROW across all main pipes
// (leaving DMUB-owned HUBP*_DCHUBP_MALL_SUB_VP0..2 untouched).
inline void disarm_subvp_pipes_multi(const rdna4det::Hw &hw, uint32_t mainPipeMask,
                                     uint32_t phantomPipeMask, bool hadSubvp) {
	if (!hw.rdSeg2 || !hw.wrSeg2) return;
	if (hadSubvp) {
		for (uint32_t phantomPipe = 0u; phantomPipe < rdna4det::kNumPipes; ++phantomPipe) {
			if ((phantomPipeMask & (1u << phantomPipe)) == 0u) continue;
			const uint32_t hubpReg = DCN41_HUBP_DCHUBP_CNTL(phantomPipe);
			const uint32_t hubpCur = hw.rdSeg2(hw.cookie, hubpReg);
			if (hubpCur != UINT32_MAX) {
				(void)hw.wrSeg2(hw.cookie, hubpReg, hubpCur | DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK);
			}
			const uint32_t ob = phantomPipe * rdna4modeset::kSeg2OtgStride;
			const uint32_t odmB = phantomPipe * rdna4modeset::kSeg2OdmStride;
			const uint32_t otgCur = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0Control + ob);
			if (otgCur != UINT32_MAX && (otgCur & rdna4det::kOtgActiveMask) != 0u) {
				(void)hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0Control + ob, otgCur & ~1u);
				(void)poll_seg2_bits(hw, rdna4modeset::kSeg2Otg0Control + ob, (1u << 16), false, kOtgDisablePollIters);
				(void)poll_seg2_bits(hw, rdna4modeset::kSeg2Otg0ClkCtrl + ob, kOtgBusyMask, false, kOtgDisablePollIters);
			}
			const uint32_t vtgCur = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Vtg0Control + phantomPipe);
			if (vtgCur != UINT32_MAX && (vtgCur & (1u << 31)) != 0u) {
				(void)hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Vtg0Control + phantomPipe, vtgCur & ~(1u << 31));
			}
			(void)hw.wrSeg2(hw.cookie, kSeg2Dpg0Control + phantomPipe * kSeg2DpgStride, 0u);
			disconnect_phantom_mpcc(hw, phantomPipe);
			(void)hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2OptcDataSrcSel + odmB, kOptcDataSrcDisabled);
			const uint32_t oppReg = kSeg2OppPipe0Control + phantomPipe * kSeg2OppPipeStride;
			const uint32_t oppCur = hw.rdSeg2(hw.cookie, oppReg);
			if (oppCur != UINT32_MAX && (oppCur & kOppPipeClockEnableBit) != 0u) {
				(void)hw.wrSeg2(hw.cookie, oppReg, oppCur & ~kOppPipeClockEnableBit);
			}
			const uint32_t clkCur = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0ClkCtrl + ob);
			if (clkCur != UINT32_MAX && (clkCur & 3u) != 0u) {
				(void)hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0ClkCtrl + ob, clkCur & ~3u);
			}
			const uint32_t odmClkReg = rdna4modeset::kSeg2OptcInClkCtrl + odmB;
			const uint32_t odmClk = hw.rdSeg2(hw.cookie, odmClkReg);
			if (odmClk != UINT32_MAX && (odmClk & 3u) != 0u) {
				(void)hw.wrSeg2(hw.cookie, odmClkReg, odmClk & ~3u);
			}
			disable_phantom_pixel_clock(hw, phantomPipe);
			(void)write_hubp_mall_fields(hw, phantomPipe, 0u);
			const uint32_t phHb = phantomPipe * rdna4det::kSeg2HubpStride;
			(void)hw.wrSeg2(hw.cookie, kSeg2HubpReq0PriAddrLo + phHb, 0u);
			(void)hw.wrSeg2(hw.cookie, kSeg2HubpReq0PriAddrHi + phHb, 0u);
			const uint32_t phClk = hw.rdSeg2(hw.cookie, kSeg2Hubp0ClkCntl + phHb);
			if (phClk != UINT32_MAX && (phClk & kHubpClkEnableBit) != 0u) {
				(void)hw.wrSeg2(hw.cookie, kSeg2Hubp0ClkCntl + phHb, phClk & ~kHubpClkEnableBit);
			}
			disable_phantom_dpp_clock(hw, phantomPipe);
		}
	}
	for (uint32_t mainPipe = 0u; mainPipe < rdna4det::kNumPipes; ++mainPipe) {
		if ((mainPipeMask & (1u << mainPipe)) == 0u) continue;
		const uint32_t vmpgReg = kSeg2Hubp0VmpgConfig + mainPipe * rdna4det::kSeg2HubpStride;
		const uint32_t vmpgCur = hw.rdSeg2(hw.cookie, vmpgReg);
		if (vmpgCur != UINT32_MAX && (vmpgCur & kHubpForceOneRowBit) != 0u) {
			(void)hw.wrSeg2(hw.cookie, vmpgReg, vmpgCur & ~kHubpForceOneRowBit);
		}
		(void)write_hubp_mall_fields(hw, mainPipe, 0u);
	}
	(void)clear_arb_mall_ss(hw);
}

// Disarm phantom OTG/ODM/OPP/DPG/MPC/DTO/DPP/HUBP and clear MALL_CONFIG (leaving DMUB-owned SUB_VP0..2 untouched).
inline void disarm_subvp_pipes(const rdna4det::Hw &hw, uint32_t mainPipe,
                               uint32_t phantomPipe, bool hadSubvp) {
	const uint32_t mMask = (mainPipe < rdna4det::kNumPipes) ? (1u << mainPipe) : 0u;
	const uint32_t pMask = (phantomPipe < rdna4det::kNumPipes) ? (1u << phantomPipe) : 0u;
	disarm_subvp_pipes_multi(hw, mMask, pMask, hadSubvp);
}

// Program DML2.1 double-buffered HUBP requestor, DLG deadline, global TTU, and DEBUG_DB
// (Linux hubp401_program_requestor + hubp401_program_deadline + hubp401_setup_interdependent).
// Preserves unrelated HUBPRET_CONTROL bits (crossbar/pack/spare) via baseHubpRet.
inline bool program_hubp_rq_dlg(const rdna4det::Hw &hw, uint32_t pipe, uint32_t baseHubpRet,
                                const rdna4dml::PipeHubpRegs &r) {
	if (!hw.wrSeg2 || pipe >= rdna4det::kNumPipes || !r.valid || baseHubpRet == UINT32_MAX) {
		return false;
	}
	const uint32_t hb = pipe * rdna4det::kSeg2HubpStride;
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
	const uint32_t hubpRet = (baseHubpRet & ~kHubpRetPlane1BaseMask) |
		((r.plane1BaseAddress << 4) & kHubpRetPlane1BaseMask);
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

	uint32_t vmpgVal = ((r.pteBufferMode & 1u) << 1) |
	                   ((static_cast<uint32_t>(r.vmpgBigkFragSize) & 0x1fu) << kHubpVmpgBigkFragShift);
	if (hw.rdSeg2) {
		const uint32_t curVmpg = hw.rdSeg2(hw.cookie, kSeg2Hubp0VmpgConfig + hb);
		if (curVmpg != UINT32_MAX) {
			vmpgVal |= (curVmpg & kHubpForceOneRowBit);
		}
	}

	return hw.wrSeg2(hw.cookie, kSeg2HubpRet0Control + hb, hubpRet) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0ExpMode + hb, expMode) &&
	       hw.wrSeg2(hw.cookie, kSeg2Hubp0ReqSizeCfg + hb, reqSizeCfg) &&
	       hw.wrSeg2(hw.cookie, kSeg2Hubp0ReqSizeCfgC + hb, 0u) &&
	       hw.wrSeg2(hw.cookie, kSeg2Hubp0VmpgConfig + hb, vmpgVal) &&
	       hw.wrSeg2(hw.cookie, kSeg2Hubp0DebugDb + hb, kHubpDebugDbMissionMode) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0Blank0 + hb, blank0) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0Blank1 + hb, r.minDstYNextStart & 0x3ffffu) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0DstDim + hb, r.refcycPerHTotal & 0x1fffffu) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0AfterSc + hb, afterSc) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0RefToPix + hb, r.refFreqToPixFreq & 0x1fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Prefetch + hb, prefetch) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0PrefetchC + hb, r.vratioPrefetchC & 0x3fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Vblank0 + hb, vblank0) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0Vblank1 + hb, r.refcycPerPteGroupVblankL & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Vblank3 + hb, r.refcycPerMetaChunkVblankL & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Vblank5 + hb, r.refcycPerVmGroupVblank & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Vblank6 + hb, r.refcycPerVmReqVblank & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Flip0 + hb, flip0) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Flip1 + hb, r.refcycPerPteGroupFlipL & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Flip2 + hb, r.refcycPerMetaChunkFlipL & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Flip3 + hb, r.refcycPerVmGroupFlip & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Flip4 + hb, r.refcycPerVmReqFlip & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Nom0 + hb, r.dstYPerPteRowNomL & 0x1ffffu) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0Nom1 + hb, r.refcycPerPteGroupNomL & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Nom4 + hb, r.dstYPerMetaRowNomL & 0x1ffffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0Nom5 + hb, r.refcycPerMetaChunkNomL & 0x7fffffu) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0PerLineP + hb, perLinePre) &&
	       hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2HubpReq0PerLine + hb, perLine) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0DrqLimit + hb, r.dstYDeltaDrqLimit & 0x7fffu) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0GlobalTtu + hb, globalTtu);
}

struct HubpVmRegsSnapshot {
	bool     valid      { false };
	uint32_t sysAperLow { 0u };
	uint32_t sysAperHi  { 0u };
	uint32_t l1TlbCntl  { 0u };
	uint32_t vmpgConfig { 0u };
};

// Programs per-pipe HUBPREQ VM system aperture and L1 TLB control (ENABLE_L1_TLB=1,
// SYSTEM_ACCESS_MODE=3) before scanning from a non-zero VMID.
inline bool program_hubp_vm_aperture_and_tlb(const rdna4det::Hw &hw, uint32_t pipe,
                                             uint64_t sysLowAddr, uint64_t sysHighAddr,
                                             bool programVmpg, uint8_t bigkFragSize,
                                             HubpVmRegsSnapshot *savedOut = nullptr) {
	if (savedOut) *savedOut = HubpVmRegsSnapshot {};
	if (!hw.wrSeg2 || pipe >= rdna4det::kNumPipes || sysHighAddr <= sysLowAddr) return false;
	const uint32_t hb = pipe * rdna4det::kSeg2HubpStride;
	if (savedOut && hw.rdSeg2) {
		savedOut->sysAperLow = hw.rdSeg2(hw.cookie, kSeg2HubpReq0VmSysAperLow + hb);
		savedOut->sysAperHi  = hw.rdSeg2(hw.cookie, kSeg2HubpReq0VmSysAperHigh + hb);
		savedOut->l1TlbCntl  = hw.rdSeg2(hw.cookie, kSeg2HubpReq0VmL1TlbCntl + hb);
		savedOut->vmpgConfig = hw.rdSeg2(hw.cookie, kSeg2Hubp0VmpgConfig + hb);
		savedOut->valid = (savedOut->sysAperLow != UINT32_MAX && savedOut->sysAperHi != UINT32_MAX &&
		                   savedOut->l1TlbCntl != UINT32_MAX && savedOut->vmpgConfig != UINT32_MAX);
	}
	const uint32_t loReg = static_cast<uint32_t>((sysLowAddr >> 18) & kHubpVmSysAperMask);
	const uint32_t hiReg = static_cast<uint32_t>((sysHighAddr >> 18) & kHubpVmSysAperMask);
	bool ok = hw.wrSeg2(hw.cookie, kSeg2HubpReq0VmSysAperLow + hb, loReg) &&
	          hw.wrSeg2(hw.cookie, kSeg2HubpReq0VmSysAperHigh + hb, hiReg) &&
	          hw.wrSeg2(hw.cookie, kSeg2HubpReq0VmL1TlbCntl + hb, kHubpVmL1TlbEnableVal);
	if (ok && programVmpg) {
		uint32_t vmpg = (static_cast<uint32_t>(bigkFragSize) & 0x1fu) << kHubpVmpgBigkFragShift;
		if (hw.rdSeg2) {
			const uint32_t cur = hw.rdSeg2(hw.cookie, kSeg2Hubp0VmpgConfig + hb);
			if (cur != UINT32_MAX) vmpg |= (cur & kHubpForceOneRowBit);
		}
		ok = hw.wrSeg2(hw.cookie, kSeg2Hubp0VmpgConfig + hb, vmpg);
	}
	return ok;
}

inline bool restore_hubp_vm_regs(const rdna4det::Hw &hw, uint32_t pipe,
                                 const HubpVmRegsSnapshot &saved) {
	if (!hw.wrSeg2 || pipe >= rdna4det::kNumPipes || !saved.valid) return false;
	const uint32_t hb = pipe * rdna4det::kSeg2HubpStride;
	return hw.wrSeg2(hw.cookie, kSeg2HubpReq0VmSysAperLow + hb, saved.sysAperLow) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0VmSysAperHigh + hb, saved.sysAperHi) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0VmL1TlbCntl + hb, saved.l1TlbCntl) &&
	       hw.wrSeg2(hw.cookie, kSeg2Hubp0VmpgConfig + hb, saved.vmpgConfig);
}

// Programs DCHUBBUB DCN_VM_CONTEXT15_* in hardware order (START -> END -> CNTL ->
// BASE_HI -> BASE_LO last, polling BASE_LO bit 0 when enabling).
inline bool program_dcn_vm_context15(const rdna4det::Hw &hw, uint64_t rootWalkerPa,
                                     uint64_t startPfn, uint64_t endPfn,
                                     uint32_t depth, uint32_t blockSizeMinus9, bool enable) {
	if (!hw.wrSeg2) return false;
	const uint32_t startHi = enable ? static_cast<uint32_t>((startPfn >> 32) & 0xfu) : 0u;
	const uint32_t startLo = enable ? static_cast<uint32_t>(startPfn & 0xffffffffu) : 0u;
	const uint32_t endHi   = enable ? static_cast<uint32_t>((endPfn >> 32) & 0xfu) : 0u;
	const uint32_t endLo   = enable ? static_cast<uint32_t>(endPfn & 0xffffffffu) : 0u;
	const uint32_t cntl    = enable
	                             ? (((depth & 0x3u) << kDcnVmCtxDepthShift) |
	                                ((blockSizeMinus9 & 0xfu) << kDcnVmCtxBlockSizeShift))
	                             : 0u;
	const uint64_t baseVal = enable ? ((rootWalkerPa & 0x0000fffffffff000ull) | 1ull) : 0ull;
	const uint32_t baseHi  = static_cast<uint32_t>(baseVal >> 32);
	const uint32_t baseLo  = static_cast<uint32_t>(baseVal & 0xffffffffu);

	if (!hw.wrSeg2(hw.cookie, kSeg2DcnVmCtx15StartHi, startHi) ||
	    !hw.wrSeg2(hw.cookie, kSeg2DcnVmCtx15StartLo, startLo) ||
	    !hw.wrSeg2(hw.cookie, kSeg2DcnVmCtx15EndHi, endHi) ||
	    !hw.wrSeg2(hw.cookie, kSeg2DcnVmCtx15EndLo, endLo) ||
	    !hw.wrSeg2(hw.cookie, kSeg2DcnVmCtx15Cntl, cntl) ||
	    !hw.wrSeg2(hw.cookie, kSeg2DcnVmCtx15BaseHi, baseHi) ||
	    !hw.wrSeg2(hw.cookie, kSeg2DcnVmCtx15BaseLo, baseLo)) {
		return false;
	}
	if (!enable || !hw.rdSeg2) return true;
	for (uint32_t i = 0u; i < 2000u; ++i) {
		const uint32_t lo = hw.rdSeg2(hw.cookie, kSeg2DcnVmCtx15BaseLo);
		if (lo == UINT32_MAX) return false;
		if ((lo & 1u) != 0u) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 5u);
	}
	return false;
}

struct DcnVmFaultSnapshot {
	uint32_t status { 0u };
	uint64_t addr   { 0ull };
};

inline bool read_dcn_vm_fault_status(const rdna4det::Hw &hw, DcnVmFaultSnapshot *out,
                                     bool clearStatus = false) {
	if (out) *out = DcnVmFaultSnapshot {};
	if (!hw.rdSeg2) return false;
	const uint32_t st  = hw.rdSeg2(hw.cookie, kSeg2DcnVmFaultStatus);
	const uint32_t msb = hw.rdSeg2(hw.cookie, kSeg2DcnVmFaultAddrMsb);
	const uint32_t lsb = hw.rdSeg2(hw.cookie, kSeg2DcnVmFaultAddrLsb);
	if (st == UINT32_MAX) return false;
	if (out) {
		out->status = st;
		if (msb != UINT32_MAX && lsb != UINT32_MAX) {
			out->addr = (static_cast<uint64_t>(msb) << 32) | static_cast<uint64_t>(lsb);
		}
	}
	if (clearStatus && hw.wrSeg2) {
		const uint32_t cntl = hw.rdSeg2(hw.cookie, kSeg2DcnVmFaultCntl);
		if (cntl != UINT32_MAX) {
			(void)hw.wrSeg2(hw.cookie, kSeg2DcnVmFaultCntl, cntl | kDcnVmFaultClearBit);
			(void)hw.wrSeg2(hw.cookie, kSeg2DcnVmFaultCntl, cntl & ~kDcnVmFaultClearBit);
		}
	}
	return true;
}

inline bool compute_vready_at_or_after_vsync(uint32_t vStartup, uint32_t vUpdOff,
                                             uint32_t vUpdW, uint32_t vReady,
                                             uint32_t hTotal, uint32_t vBlankEnd) {
	if (hTotal == 0u) return false;
	const uint32_t linesDelta = (vReady + vUpdW + vUpdOff) / hTotal;
	return (vStartup <= linesDelta) || ((vStartup - linesDelta) <= vBlankEnd);
}

// Atomically update active main-pipe DML2.1 global sync (OTG VSTARTUP/VUPDATE/VREADY/PSTATE,
// VTG FP2/VCOUNT_INIT during VACTIVE, HUBP_VREADY_AT_OR_AFTER_VSYNC) and RQ/DLG/TTU under
// OTG_MASTER_UPDATE_LOCK (Linux optc3_lock -> dcn401_program_tg -> hubp401_setup -> optc1_unlock),
// for a 1:1 pipe or 2:1 ODM pair, then wait for OTG_DC_REG_UPDATE_PENDING==0.
inline bool program_main_stream_pipes_locked(const rdna4det::Hw &hw, uint32_t mainPipe,
                                             uint32_t partnerPipe,
                                             const PrimaryModeInput &mode,
                                             const rdna4dml::GlobalSync &gs,
                                             const rdna4dml::PipeHubpRegs &r0,
                                             const rdna4det::HubpTtuTiming &ttu0,
                                             const rdna4dml::PipeHubpRegs *r1 = nullptr,
                                             const rdna4det::HubpTtuTiming *ttu1 = nullptr) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || mainPipe >= rdna4det::kNumPipes || !r0.valid) return false;
	const bool hasPartner = (partnerPipe != kNoPipe);
	if (hasPartner) {
		if (partnerPipe >= rdna4det::kNumPipes || partnerPipe == mainPipe ||
		    !r1 || !r1->valid || !ttu1) {
			return false;
		}
	}
	if (mode.hTotal == 0u || mode.vActive == 0u || mode.vActive >= mode.vTotal ||
	    mode.vFront >= (mode.vTotal - mode.vActive)) {
		return false;
	}
	const uint32_t vBlankStart = mode.vTotal - mode.vFront;
	const uint32_t vBlankEnd = vBlankStart - mode.vActive;
	if (vBlankStart > 0x7fffu || vBlankEnd == 0u) return false;
	if (gs.vstartupLines == 0u || gs.vstartupLines > kOtgVStartupMask ||
	    gs.vupdateOffsetPixels > 0xffffu || gs.vupdateWidthPixels == 0u ||
	    gs.vupdateWidthPixels > kOtgVUpdateWidthMask || gs.vreadyOffsetPixels > 0xffffu ||
	    gs.pstateKeepoutStartLines > kOtgPstateKeepoutMask) {
		return false;
	}
	const uint32_t fp2 = (gs.vstartupLines > vBlankEnd + 1u) ? (gs.vstartupLines - (vBlankEnd + 1u)) : 0u;
	if (fp2 > 0x7fffu) return false;
	const uint32_t vUpdate = gs.vupdateOffsetPixels | (gs.vupdateWidthPixels << 16);
	const bool vreadyAtOrAfterVsync = compute_vready_at_or_after_vsync(
		gs.vstartupLines, gs.vupdateOffsetPixels, gs.vupdateWidthPixels,
		gs.vreadyOffsetPixels, mode.hTotal, vBlankEnd);

	const uint32_t mh = mainPipe * rdna4det::kSeg2HubpStride;
	const uint32_t ob = mainPipe * rdna4modeset::kSeg2OtgStride;
	const uint32_t mainHubpReg = DCN41_HUBP_DCHUBP_CNTL(mainPipe);
	const uint32_t vtgReg = rdna4modeset::kSeg2Vtg0Control + mainPipe;
	const uint32_t mainRet = hw.rdSeg2(hw.cookie, kSeg2HubpRet0Control + mh);
	const uint32_t mainHubpCntl = hw.rdSeg2(hw.cookie, mainHubpReg);
	const uint32_t vtgCur = hw.rdSeg2(hw.cookie, vtgReg);
	const uint32_t global2 = hw.rdSeg2(hw.cookie, kSeg2Otg0GlobalCtrl2 + ob);
	const bool writePstate = gs.pstateKeepoutStartLines > 0u;
	const uint32_t pstateCur = writePstate ? hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0PstateReg + ob) : 0u;
	if (mainRet == UINT32_MAX || mainHubpCntl == UINT32_MAX || vtgCur == UINT32_MAX ||
	    global2 == UINT32_MAX || (writePstate && pstateCur == UINT32_MAX)) {
		return false;
	}
	uint32_t partnerRet = 0u, partnerHubpCntl = 0u;
	if (hasPartner) {
		const uint32_t ph = partnerPipe * rdna4det::kSeg2HubpStride;
		partnerRet = hw.rdSeg2(hw.cookie, kSeg2HubpRet0Control + ph);
		partnerHubpCntl = hw.rdSeg2(hw.cookie, DCN41_HUBP_DCHUBP_CNTL(partnerPipe));
		if (partnerRet == UINT32_MAX || partnerHubpCntl == UINT32_MAX) return false;
	}
	const uint32_t nextVtg = (vtgCur & (1u << 31)) | ((vBlankStart & 0x7fffu) << 16) | (fp2 & 0x7fffu);
	const uint32_t hubpPreserveMask =
		~(kHubpVreadyAtOrAfterBit | kHubpSoftResetBit | kHubpTimeoutClearBit | kHubpUnderflowClearBit);
	const uint32_t nextHubpCntl =
		(mainHubpCntl & hubpPreserveMask) | (vreadyAtOrAfterVsync ? kHubpVreadyAtOrAfterBit : 0u);
	const uint32_t nextPartnerHubpCntl =
		(partnerHubpCntl & hubpPreserveMask) | (vreadyAtOrAfterVsync ? kHubpVreadyAtOrAfterBit : 0u);

	const uint32_t nextGlobal2 =
		(global2 & ~kOtgMasterLockSelMask) | ((mainPipe << kOtgMasterLockSelShift) & kOtgMasterLockSelMask);
	if (!hw.wrSeg2(hw.cookie, kSeg2Otg0GlobalCtrl2 + ob, nextGlobal2)) return false;
	if (!hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0MasterLock + ob, 1u)) return false;

	bool ok = poll_seg2_bits(hw, rdna4modeset::kSeg2Otg0MasterLock + ob,
	                         kOtgUpdateLockStatusMask, true, kOtgLockPollIters);
	if (ok) {
		ok = hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VStartup + ob, gs.vstartupLines) &&
		     hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VUpdate + ob, vUpdate) &&
		     hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VReady + ob, gs.vreadyOffsetPixels);
		if (ok && writePstate) {
			const uint32_t nextPstate =
				(pstateCur & ~kOtgPstateKeepoutMask) | (gs.pstateKeepoutStartLines & kOtgPstateKeepoutMask);
			ok = hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0PstateReg + ob, nextPstate);
		}
		if (ok && nextVtg != vtgCur) {
			// VTG_CONTROL is not double-buffered: wait for VACTIVE before updating FP2/VCOUNT_INIT.
			ok = poll_seg2_bits(hw, rdna4modeset::kSeg2Otg0Status + ob,
			                    kOtgStatusVActiveMask, true, kOtgUpdatePendingIters) &&
			     hw.wrSeg2(hw.cookie, vtgReg, nextVtg);
		}
		if (ok) {
			ok = hw.wrSeg2(hw.cookie, mainHubpReg, nextHubpCntl) &&
			     program_hubp_rq_dlg(hw, mainPipe, mainRet, r0) &&
			     rdna4det::program_hubp_ttu(hw, mainPipe, ttu0);
		}
		if (ok && hasPartner) {
			ok = hw.wrSeg2(hw.cookie, DCN41_HUBP_DCHUBP_CNTL(partnerPipe), nextPartnerHubpCntl) &&
			     program_hubp_rq_dlg(hw, partnerPipe, partnerRet, *r1) &&
			     rdna4det::program_hubp_ttu(hw, partnerPipe, *ttu1);
		}
	}
	const bool unlocked = hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0MasterLock + ob, 0u);
	if (!ok || !unlocked) return false;

	return poll_seg2_bits(hw, rdna4modeset::kSeg2Otg0PipeUpd + ob,
	                      kOtgDcRegUpdatePendingMask, false, kOtgUpdatePendingIters);
}

inline bool program_main_hubp_locked(const rdna4det::Hw &hw, uint32_t mainPipe,
                                     const PrimaryModeInput &mode,
                                     const rdna4dml::GlobalSync &gs,
                                     const rdna4dml::PipeHubpRegs &r,
                                     const rdna4det::HubpTtuTiming &ttu) {
	return program_main_stream_pipes_locked(hw, mainPipe, kNoPipe, mode, gs, r, ttu);
}

// Pre-validate live main HUBP surface eligibility for SubVP phantom mirroring (linear, non-DCC,
// non-TMZ, non-zero surface address, valid pitch >= minWidth, non-zero viewport).
inline bool validate_subvp_main_surface(const rdna4det::Hw &hw, uint32_t mainPipe, uint32_t minWidth) {
	if (!hw.rdSeg2 || mainPipe >= rdna4det::kNumPipes || minWidth == 0u) return false;
	const uint32_t mh = mainPipe * rdna4det::kSeg2HubpStride;
	const uint32_t addrLo   = hw.rdSeg2(hw.cookie, kSeg2HubpReq0PriAddrLo + mh);
	const uint32_t addrHi   = hw.rdSeg2(hw.cookie, kSeg2HubpReq0PriAddrHi + mh);
	const uint32_t surfCtrl = hw.rdSeg2(hw.cookie, kSeg2HubpReq0SurfCtrl + mh);
	const uint32_t tiling   = hw.rdSeg2(hw.cookie, kSeg2Hubp0TilingConfig + mh);
	const uint32_t pitch    = hw.rdSeg2(hw.cookie, kSeg2HubpReq0SurfPitch + mh);
	const uint32_t vpDim    = hw.rdSeg2(hw.cookie, kSeg2Hubp0PriVpDim + mh);
	const uint32_t vmid     = hw.rdSeg2(hw.cookie, kSeg2HubpReq0Vmid + mh);
	const uint32_t mainRet  = hw.rdSeg2(hw.cookie, kSeg2HubpRet0Control + mh);

	if (addrLo == UINT32_MAX || addrHi == UINT32_MAX ||
	    (addrLo == 0u && (addrHi & 0xffffu) == 0u)) {
		return false;
	}
	if (surfCtrl == UINT32_MAX || (surfCtrl & kSurfCtrlDisallowedMask) != 0u) return false;
	if (tiling == UINT32_MAX || (tiling & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK) != 0u) return false;
	if (pitch == UINT32_MAX || ((pitch & 0x3fffu) + 1u) < minWidth) return false;
	const uint32_t vpWidth = vpDim & 0xffffu;
	const uint32_t vpHeight = (vpDim >> 16) & 0xffffu;
	if (vpDim == UINT32_MAX || vpWidth == 0u || vpHeight == 0u) return false;
	if (vmid == UINT32_MAX || mainRet == UINT32_MAX) return false;
	return true;
}

// Mirror live main HUBP surface/format/VMID state onto the blanked phantom HUBP and
// program phantom RQ, DLG, global TTU, and HUBP_VREADY_AT_OR_AFTER_VSYNC directly from DML2.1.
// Fails closed before touching phantom registers if the main surface is absent, TMZ, DCC, or tiled.
inline bool mirror_main_hubp_to_phantom(const rdna4det::Hw &hw, uint32_t mainPipe,
                                        uint32_t phantomPipe, uint32_t minWidth,
                                        uint32_t phantomVActive, bool vreadyAtOrAfterVsync,
                                        const rdna4dml::PipeHubpRegs &r) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || mainPipe >= rdna4det::kNumPipes ||
	    phantomPipe >= rdna4det::kNumPipes || mainPipe == phantomPipe ||
	    phantomVActive == 0u || phantomVActive > 0xffffu || !r.valid) {
		return false;
	}
	const uint32_t mh = mainPipe * rdna4det::kSeg2HubpStride;
	const uint32_t ph = phantomPipe * rdna4det::kSeg2HubpStride;

	const uint32_t addrLo   = hw.rdSeg2(hw.cookie, kSeg2HubpReq0PriAddrLo + mh);
	const uint32_t addrHi   = hw.rdSeg2(hw.cookie, kSeg2HubpReq0PriAddrHi + mh);
	const uint32_t surfCtrl = hw.rdSeg2(hw.cookie, kSeg2HubpReq0SurfCtrl + mh);
	const uint32_t tiling   = hw.rdSeg2(hw.cookie, kSeg2Hubp0TilingConfig + mh);
	const uint32_t pitch    = hw.rdSeg2(hw.cookie, kSeg2HubpReq0SurfPitch + mh);
	const uint32_t vpDim    = hw.rdSeg2(hw.cookie, kSeg2Hubp0PriVpDim + mh);
	const uint32_t vmid     = hw.rdSeg2(hw.cookie, kSeg2HubpReq0Vmid + mh);
	const uint32_t mainRet  = hw.rdSeg2(hw.cookie, kSeg2HubpRet0Control + mh);

	if (addrLo == UINT32_MAX || addrHi == UINT32_MAX ||
	    (addrLo == 0u && (addrHi & 0xffffu) == 0u)) {
		return false;
	}
	if (surfCtrl == UINT32_MAX || (surfCtrl & kSurfCtrlDisallowedMask) != 0u) return false;
	if (tiling == UINT32_MAX || (tiling & DCN41_HUBP_DCSURF_TILING_CONFIG__SW_MODE_MASK) != 0u) return false;
	if (pitch == UINT32_MAX || ((pitch & 0x3fffu) + 1u) < minWidth) return false;
	const uint32_t vpWidth = vpDim & 0xffffu;
	const uint32_t vpHeight = (vpDim >> 16) & 0xffffu;
	if (vpDim == UINT32_MAX || vpWidth == 0u || vpHeight == 0u) return false;
	if (vmid == UINT32_MAX || mainRet == UINT32_MAX) return false;

	if (!enable_phantom_dpp_clock(hw, phantomPipe)) return false;

	// Blank phantom HUBP, bind VTG_SEL, set HUBP_VREADY_AT_OR_AFTER_VSYNC, clear GSL,
	// and wait for NO_OUTSTANDING_REQ BEFORE enabling HUBP_CLK_CNTL or writing phantom regs.
	const uint32_t phHubpReg = DCN41_HUBP_DCHUBP_CNTL(phantomPipe);
	const uint32_t phHubpCur = hw.rdSeg2(hw.cookie, phHubpReg);
	if (phHubpCur == UINT32_MAX) return false;
	const uint32_t phHubpNext =
		(phHubpCur & ~(DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL_MASK |
		               kHubpTtuDisableMask | kHubpUnboundedReqMask |
		               kHubpVreadyAtOrAfterBit)) |
		DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK |
		(vreadyAtOrAfterVsync ? kHubpVreadyAtOrAfterBit : 0u) |
		((phantomPipe << DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL__SHIFT) &
		 DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL_MASK);
	const uint32_t phFlip2Reg = kSeg2HubpReq0FlipCtrl2 + ph;
	const uint32_t phFlip2 = hw.rdSeg2(hw.cookie, phFlip2Reg);
	if (phFlip2 == UINT32_MAX ||
	    !hw.wrSeg2(hw.cookie, phHubpReg, phHubpNext) ||
	    !hw.wrSeg2(hw.cookie, phFlip2Reg, phFlip2 & ~kHubpFlipCtrl2GslBit) ||
	    !poll_seg2_bits(hw, phHubpReg, kHubpNoOutstandingReqMask, true, kHubpDrainPollIters)) {
		return false;
	}

	const uint32_t phClkCur = hw.rdSeg2(hw.cookie, kSeg2Hubp0ClkCntl + ph);
	if (phClkCur == UINT32_MAX ||
	    !hw.wrSeg2(hw.cookie, kSeg2Hubp0ClkCntl + ph, phClkCur | kHubpClkEnableBit)) {
		return false;
	}

	// Copy only surface/format/geometry/VMID registers from the live main plane.
	static constexpr uint32_t kSurfaceOffsets[] = {
		kSeg2Hubp0SurfConfig,
		kSeg2Hubp0AddrConfig,
		kSeg2Hubp0TilingConfig,
		kSeg2Hubp0PriVpStart,
		kSeg2HubpReq0SurfPitch,
		kSeg2HubpReq0Vmid,
		kSeg2HubpReq0SurfCtrl,
	};
	for (uint32_t off : kSurfaceOffsets) {
		const uint32_t val = hw.rdSeg2(hw.cookie, off + mh);
		if (val == UINT32_MAX || !hw.wrSeg2(hw.cookie, off + ph, val)) return false;
	}
	// Conditionally mirror per-HUBP VM aperture / L1 TLB registers only when the live
	// main pipe programmed a non-zero value (zero writes when VBIOS leaves them zero).
	static constexpr uint32_t kConditionalVmOffsets[] = {
		kSeg2HubpReq0VmSysAperLow,
		kSeg2HubpReq0VmSysAperHigh,
		kSeg2HubpReq0VmL1TlbCntl,
	};
	for (uint32_t off : kConditionalVmOffsets) {
		const uint32_t val = hw.rdSeg2(hw.cookie, off + mh);
		if (val == UINT32_MAX) return false;
		if (val != 0u && !hw.wrSeg2(hw.cookie, off + ph, val)) return false;
	}

	const uint32_t phVpDim = ((phantomVActive & 0xffffu) << 16) | vpWidth;
	return program_hubp_rq_dlg(hw, phantomPipe, mainRet, r) &&
	       hw.wrSeg2(hw.cookie, kSeg2Hubp0PriVpDim + ph, phVpDim) &&
	       hw.wrSeg2(hw.cookie, kSeg2Hubp0SecVpDim + ph, phVpDim) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0FlipCtrl + ph, 0u) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0PriAddrHi + ph, addrHi) &&
	       hw.wrSeg2(hw.cookie, kSeg2HubpReq0PriAddrLo + ph, addrLo);
}

// Program phantom HUBP (DML2.1 RQ/DLG/TTU), MALL_CONFIG, DTBCLK_P -> OPTC/OTG clocks -> DP DTO ->
// OTG timing (OTG_H_TIMING_CNTL=0) -> OPP/DPG blank + MPCC connect -> VTG/OTG enable ->
// DPG double-buffer settle -> OTG disable + OTG_BUSY=0 for one stream.
// Leaves DMUB-owned HUBP*_DCHUBP_MALL_SUB_VP0..2 untouched, OTG_MASTER_EN=0, VTG_EN=1, HUBP_BLANK_EN=1.
inline bool program_subvp_stream_pipes(const rdna4det::Hw &hw, uint32_t mainPipe, uint32_t phantomPipe,
                                       const PrimaryModeInput &mode,
                                       const rdna4dml::StreamResult &stream,
                                       uint32_t dpRefKHz, uint32_t cursorMallReservedBytes,
                                       bool *outCursorMallUsed = nullptr) {
	if (outCursorMallUsed) *outCursorMallUsed = false;
	if (!hw.rdSeg2 || !hw.wrSeg2 || !hw.rdSeg1 || !hw.wrSeg1 || !hw.rdSeg3 || !hw.wrSeg3 ||
	    mainPipe >= rdna4det::kNumPipes || phantomPipe >= rdna4det::kNumPipes ||
	    mainPipe == phantomPipe || mode.pixelKHz == 0u || dpRefKHz == 0u) {
		return false;
	}
	if (!stream.phantom || !stream.phantomHubpRegs[0].valid) return false;

	const auto &pv = stream.phantomVertical;
	if (!pv.active || pv.active >= pv.total || pv.total > 0x7fffu ||
	    pv.frontPorch >= pv.total - pv.active || mode.hActive == 0u ||
	    mode.hActive >= mode.hTotal || mode.hTotal > 0x7fffu) {
		return false;
	}
	const uint32_t hBlank = mode.hTotal - mode.hActive;
	if (mode.hFront >= hBlank || mode.hSync == 0u || mode.hSync > hBlank - mode.hFront) return false;
	const uint32_t hBlankEnd = hBlank - mode.hFront;
	const uint32_t hBlankStart = hBlankEnd + mode.hActive;
	const uint32_t vBlank = pv.total - pv.active;
	const uint32_t vBlankEnd = vBlank - pv.frontPorch;
	const uint32_t vBlankStart = vBlankEnd + pv.active;
	if (vBlankEnd == 0u || hBlankStart > mode.hTotal || vBlankStart > pv.total) return false;
	const uint32_t pvSync = (mode.vSync >= 1u && mode.vSync <= vBlankEnd) ? mode.vSync : 1u;

	// Validate DP DTO arithmetic up front so invalid clock parameters never mutate phantom regs.
	const uint64_t pixclkHz = static_cast<uint64_t>(mode.pixelKHz) * 1000ull;
	const uint64_t refclkHz = static_cast<uint64_t>(dpRefKHz) * 1000ull;
	if (pixclkHz / refclkHz > 0xfu || refclkHz > UINT32_MAX) return false;

	// Validate phantom OTG is off before mutating phantom registers.
	const uint32_t ob = phantomPipe * rdna4modeset::kSeg2OtgStride;
	const uint32_t odmB = phantomPipe * rdna4modeset::kSeg2OdmStride;
	const uint32_t otgCtrl = hw.rdSeg2(hw.cookie, rdna4modeset::kSeg2Otg0Control + ob);
	if (otgCtrl == UINT32_MAX || (otgCtrl & rdna4det::kOtgActiveMask) != 0u) {
		return false;
	}

	const auto &gs = stream.phantomGlobalSync;
	uint32_t vStartup = gs.vstartupLines;
	if (vStartup == 0u || vStartup > 0x3fffu) {
		vStartup = (vBlankEnd > 2u) ? (vBlankEnd - 1u) : 1u;
	}
	const uint32_t vUpdOff = (gs.vupdateOffsetPixels || gs.vupdateWidthPixels) ? gs.vupdateOffsetPixels : 0x03e8u;
	const uint32_t vUpdW   = (gs.vupdateOffsetPixels || gs.vupdateWidthPixels) ? gs.vupdateWidthPixels  : 0x0140u;
	const uint32_t vReady  = gs.vreadyOffsetPixels ? (gs.vreadyOffsetPixels & 0xffffu) : 0x012cu;
	const uint32_t vUpdate = (vUpdOff & 0xffffu) | ((vUpdW & 0xffffu) << 16);
	const uint32_t pstateReg = gs.pstateKeepoutStartLines
	                               ? (gs.pstateKeepoutStartLines & 0x7fffu)
	                               : ((vStartup > 2u) ? (vStartup - 2u) : 1u);
	const uint32_t fp2 = (vStartup > vBlankEnd + 1u) ? (vStartup - (vBlankEnd + 1u)) : 0u;
	const bool vreadyAtOrAfterVsync = compute_vready_at_or_after_vsync(
		vStartup, vUpdOff, vUpdW, vReady, mode.hTotal, vBlankEnd);

	// 1. Validate live main HUBP surface, enable phantom DPPCLK, blank+drain phantom HUBP,
	//    enable HUBP_CLK_CNTL, copy main surface state, and program DML2.1 RQ/DLG/TTU-global.
	if (!mirror_main_hubp_to_phantom(hw, mainPipe, phantomPipe, mode.hActive, pv.active,
	                                 vreadyAtOrAfterVsync, stream.phantomHubpRegs[0])) {
		return false;
	}

	// 2. Program phantom HUBP TTU, main pipe SubVP HUBP/cursor bits, and MALL_CONFIG
	//    (never touch DMUB-owned HUBP*_DCHUBP_MALL_SUB_VP0..2).
	if (!rdna4det::program_hubp_ttu(hw, phantomPipe, stream.phantomLumaTtu[0])) return false;

	const uint32_t mainVmpgReg = kSeg2Hubp0VmpgConfig + mainPipe * rdna4det::kSeg2HubpStride;
	const uint32_t mainVmpg = hw.rdSeg2(hw.cookie, mainVmpgReg);
	const uint32_t mainCurCtrlReg = rdna4cursor::hubp_reg(mainPipe, rdna4cursor::kSeg2HubpCursorControl);
	const uint32_t mainCurCtrl = hw.rdSeg2(hw.cookie, mainCurCtrlReg);
	if (mainVmpg == UINT32_MAX || mainCurCtrl == UINT32_MAX ||
	    !hw.wrSeg2(hw.cookie, mainVmpgReg, mainVmpg | kHubpForceOneRowBit) ||
	    !hw.wrSeg2(hw.cookie, mainCurCtrlReg, mainCurCtrl | kCursorReqModeBit)) {
		return false;
	}

	if (!clear_arb_mall_ss(hw)) return false;

	const uint32_t mainMallFields = rdna4cursor::mall_cursor_select(
		kMallPrefCmdTypeBit, cursorMallReservedBytes,
		mode.cursorEnabled, mode.cursorWidth, mode.cursorHeight, /*phantom=*/false);
	const uint32_t phantomMallFields = rdna4cursor::mall_cursor_select(
		(1u << DCN41_HUBP_DCHUBP_MALL_CONFIG__USE_MALL_SEL__SHIFT) | kMallPrefCmdTypeBit,
		0u, mode.cursorEnabled, mode.cursorWidth, mode.cursorHeight, /*phantom=*/true);
	if (!write_hubp_mall_fields(hw, mainPipe, mainMallFields) ||
	    !write_hubp_mall_fields(hw, phantomPipe, phantomMallFields)) {
		return false;
	}

	// 3. Upstream dcn401_hwseq.c enable_stream_timing order:
	//    DTBCLK_P -> OPTC/OTG clocks -> DP DTO -> OTG timing (H_TIMING_CNTL=0) ->
	//    OPP clock + DPG solid blank + MPCC connect -> VTG_EN=1 + OTG_MASTER_EN=1 ->
	//    wait DPG_DOUBLE_BUFFER_PENDING==0 -> OTG_MASTER_EN=0 + OTG_BUSY==0.
	if (!enable_phantom_dtbclk_p(hw, phantomPipe)) return false;

	const uint32_t odmClkReg = rdna4modeset::kSeg2OptcInClkCtrl + odmB;
	const uint32_t odmClkBefore = hw.rdSeg2(hw.cookie, odmClkReg);
	if (odmClkBefore == UINT32_MAX ||
	    !hw.wrSeg2(hw.cookie, odmClkReg, odmClkBefore | 3u) ||
	    !poll_seg2_bits(hw, odmClkReg, kOptcInClkOnBit, true, kOtgClockPollIters)) {
		return false;
	}

	const uint32_t otgClkReg = rdna4modeset::kSeg2Otg0ClkCtrl + ob;
	const uint32_t clkBefore = hw.rdSeg2(hw.cookie, otgClkReg);
	if (clkBefore == UINT32_MAX ||
	    !hw.wrSeg2(hw.cookie, otgClkReg, clkBefore | 3u) ||
	    !poll_seg2_bits(hw, otgClkReg, (1u << 8), true, kOtgClockPollIters)) {
		return false;
	}

	if (!program_phantom_dp_dto(hw, phantomPipe, mode.pixelKHz, dpRefKHz)) return false;

	const uint32_t oppReg = kSeg2OppPipe0Control + phantomPipe * kSeg2OppPipeStride;
	const uint32_t oppCur = hw.rdSeg2(hw.cookie, oppReg);
	if (oppCur == UINT32_MAX) return false;

	// Phantom OTG uses uncompressed virtual timing: OTG_H_TIMING_CNTL = 0 (H_TIMING_NO_DIV).
	const uint32_t dpgB = phantomPipe * kSeg2DpgStride;
	const uint32_t dpgDim = ((mode.hActive & 0x3fffu) << 16) | (pv.active & 0x3fffu);
	// VTG_EN[31] stays 1 so DMUB toggling OTG_MASTER_EN ticks phantom HUBP immediately.
	const uint32_t vtgCtrl = (1u << 31) | ((vBlankStart & 0x7fffu) << 16) | (fp2 & 0x7fffu);
	const uint32_t otgBase = otgCtrl & ~kOtgCtrlClearMask;

	const bool otgOk =
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2OptcDataSrcSel + odmB,
		          kOptcDataSrcBypassMask | (phantomPipe << 16)) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2OptcMemCfg + odmB, 0u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HTimingCntl + ob, 0u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HTotal + ob, mode.hTotal - 1u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HBlankSE + ob, (hBlankEnd << 16) | hBlankStart) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HSyncA + ob, mode.hSync << 16) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0HSyncACntl + ob, mode.hPositive ? 0u : 1u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VTotal + ob, pv.total - 1u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VTotalMin + ob, pv.total - 1u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VTotalMax + ob, pv.total - 1u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VBlankSE + ob, (vBlankEnd << 16) | vBlankStart) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VSyncA + ob, pvSync << 16) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VSyncACntl + ob, mode.vPositive ? 0u : 1u) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VStartup + ob, vStartup) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VUpdate + ob, vUpdate) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0VReady + ob, vReady) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0PstateReg + ob, pstateReg) &&
		hw.wrSeg2(hw.cookie, oppReg, oppCur | kOppPipeClockEnableBit) &&
		hw.wrSeg2(hw.cookie, kSeg2Dpg0ColourR + dpgB, 0u) &&
		hw.wrSeg2(hw.cookie, kSeg2Dpg0ColourG + dpgB, 0u) &&
		hw.wrSeg2(hw.cookie, kSeg2Dpg0ColourB + dpgB, 0u) &&
		hw.wrSeg2(hw.cookie, kSeg2Dpg0Dimensions + dpgB, dpgDim) &&
		hw.wrSeg2(hw.cookie, kSeg2Dpg0Control + dpgB, kDpgSolidBlankCtrl) &&
		connect_phantom_mpcc(hw, phantomPipe) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Vtg0Control + phantomPipe, vtgCtrl) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0Control + ob,
		          otgBase | kOtgDisablePointEndFrame | 1u) &&
		poll_seg2_bits(hw, kSeg2Dpg0Status + dpgB, kDpgPendingMask, false, kOtgDisablePollIters) &&
		hw.wrSeg2(hw.cookie, rdna4modeset::kSeg2Otg0Control + ob, otgBase) &&
		poll_seg2_bits(hw, rdna4modeset::kSeg2Otg0Control + ob, (1u << 16), false, kOtgDisablePollIters) &&
		poll_seg2_bits(hw, otgClkReg, kOtgBusyMask, false, kOtgDisablePollIters);
	if (!otgOk) return false;

	const uint32_t phHubpAfter = hw.rdSeg2(hw.cookie, DCN41_HUBP_DCHUBP_CNTL(phantomPipe));
	if (phHubpAfter == UINT32_MAX ||
	    (phHubpAfter & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) == 0u ||
	    (phHubpAfter & kHubpNoOutstandingReqMask) == 0u) {
		return false;
	}
	if (outCursorMallUsed) *outCursorMallUsed = (mainMallFields & rdna4cursor::kMallUseForCursorBit) != 0u;
	return true;
}

inline bool program_subvp_pipes(const rdna4det::Hw &hw, uint32_t mainPipe, uint32_t phantomPipe,
                                const PrimaryModeInput &mode, const rdna4dml::Result &solved,
                                uint32_t dpRefKHz, uint32_t cursorMallReservedBytes,
                                bool *outCursorMallUsed = nullptr) {
	return program_subvp_stream_pipes(hw, mainPipe, phantomPipe, mode, solved.streams[0],
	                                  dpRefKHz, cursorMallReservedBytes, outCursorMallUsed);
}

// Phase 1 input & solved plan (runs OUTSIDE display transaction lease and SMU lock).
struct SolveRequest {
	amdgpu::AsicId asic { amdgpu::AsicId::Unknown };
	bool boardValid { false };
	rdna4atom::Board board {};
	bool clocksValid { false };
	rdna4dal::ClockSnapshot clocks {};
	rdna4dml::PowerSource powerSource { rdna4dml::PowerSource::AC };
	PrimaryModeInput mode {};
	bool fams2Allowed { true };
	bool mallAllowed { false };
	bool dalActive { false };
	bool dalFaulted { false };
	uint8_t dalFams2Ver { 0u };
	uint32_t extraStreamCount { 0u }; // 0..kPipeCount-1 additional active displays
	PrimaryModeInput extraModes[rdna4fams2::kPipeCount - 1u] {};
};

inline uint32_t request_stream_count(const SolveRequest &req) {
	return (req.extraStreamCount < rdna4fams2::kPipeCount) ? (1u + req.extraStreamCount) : 0u;
}

inline const PrimaryModeInput &request_stream_mode(const SolveRequest &req, uint32_t idx) {
	return (idx == 0u) ? req.mode : req.extraModes[idx - 1u];
}

struct SolvePlan {
	bool valid { false };
	uint64_t mallBudgetBytes { 0u };
	uint32_t cursorMallBytes { 0u };
	bool cursorSubvpEligible { false };
	rdna4dml::Input input {};
	rdna4dml::Result solved {};
};

enum class Phase1Fail : uint8_t {
	kNone = 0u,
	kNoBoard,
	kNoClocks,
	kBadMode,
	kBadSoc,
	kBadStream,
	kSolveFailed,
	kMultiPipe,
};

inline bool prepare_and_solve(const SolveRequest &req,
                              bool (*solveFn)(const rdna4dml::Input &, rdna4dml::Result &),
                              SolvePlan &out, Phase1Fail *outFail = nullptr) {
	const auto fail = [&](Phase1Fail why) {
		__builtin_memset(&out, 0, sizeof(out));
		if (outFail) *outFail = why;
		return false;
	};
	__builtin_memset(&out, 0, sizeof(out));
	if (outFail) *outFail = Phase1Fail::kNone;
	if (!req.boardValid) return fail(Phase1Fail::kNoBoard);
	if (!req.clocksValid) return fail(Phase1Fail::kNoClocks);
	if (!solveFn) return fail(Phase1Fail::kSolveFailed);
	const uint32_t streamCount = request_stream_count(req);
	if (streamCount == 0u || streamCount > rdna4fams2::kPipeCount) return fail(Phase1Fail::kBadStream);
	if (!rdna4dml::prepareSoc(req.asic, req.board, req.clocks, req.powerSource, out.input.soc)) {
		return fail(Phase1Fail::kBadSoc);
	}

	uint64_t totalCursorMall = 0ull;
	bool allCursorsSubvpOk = true;
	for (uint32_t i = 0u; i < streamCount; ++i) {
		const PrimaryModeInput &sm = request_stream_mode(req, i);
		if (!build_primary_stream(sm, out.input.streams[i])) {
			return fail(Phase1Fail::kBadStream);
		}
		totalCursorMall += rdna4cursor::mall_cursor_bytes(sm.cursorEnabled, sm.cursorWidth, sm.cursorHeight);
		if (!rdna4cursor::mall_cursor_subvp_eligible(sm.cursorEnabled, sm.cursorWidth, sm.cursorHeight)) {
			allCursorsSubvpOk = false;
		}
	}
	if (totalCursorMall > UINT32_MAX) {
		allCursorsSubvpOk = false;
		totalCursorMall = UINT32_MAX;
	}
	const uint32_t channels = req.clocks.umcChannels ? req.clocks.umcChannels : req.board.channels;
	out.mallBudgetBytes = rdna4mall::display_budget(req.asic, channels);
	out.cursorMallBytes = static_cast<uint32_t>(totalCursorMall);
	out.cursorSubvpEligible = allCursorsSubvpOk;

	const bool dalFams221 = req.fams2Allowed && req.dalActive && !req.dalFaulted &&
	                        req.dalFams2Ver == rdna4pwr::kFams21Version;
	out.input.count = streamCount;
	out.input.enableFams2 = dalFams221;
	out.input.enableSubVp = dalFams221 && req.mallAllowed && out.mallBudgetBytes > 0u &&
	                        out.cursorSubvpEligible;

	if (!solveFn(out.input, out.solved)) {
		return fail(Phase1Fail::kSolveFailed);
	}
	// Verify every solved stream matches live hardware single-pipe (1:1) vs 2:1 ODM topology
	// and total active main pipes stay within DCN 4.01 physical pipe capacity.
	uint32_t totalMainPipes = 0u;
	for (uint32_t i = 0u; i < streamCount; ++i) {
		const PrimaryModeInput &sm = request_stream_mode(req, i);
		const uint32_t expectPipes = sm.odmCombined ? 2u : 1u;
		if (out.solved.streams[i].dppCount != expectPipes ||
		    out.solved.streams[i].odmCount != expectPipes) {
			return fail(Phase1Fail::kMultiPipe);
		}
		totalMainPipes += out.solved.streams[i].dppCount;
	}
	if (totalMainPipes > rdna4fams2::kPipeCount) {
		return fail(Phase1Fail::kMultiPipe);
	}
	out.valid = true;
	return true;
}

struct RuntimeOps {
	rdna4det::Hw hw {};
	void *cookie { nullptr };
	bool (*dalActive)(void *cookie) { nullptr };
	bool (*dalFaulted)(void *cookie) { nullptr };
	uint8_t (*dalFams2Ver)(void *cookie) { nullptr };
	bool (*submitDmubBatch)(void *cookie, const dcn41_dmub_cmd *cmds, uint32_t count) { nullptr };
	bool (*pinUclkTop)(void *cookie) { nullptr };
	void (*noteFams2Armed)(void *cookie, bool armed) { nullptr };
	void (*publishFlipRoute)(void *cookie, bool active, uint32_t mainPipe, uint32_t phantomPipe) { nullptr };
	bool (*armDalsmcSubvp)(void *cookie, uint8_t cabWays) { nullptr };
	bool (*disarmDalsmcSubvp)(void *cookie, bool hadCab) { nullptr };
};

struct ArmContext {
	struct ExtraStream {
		uint32_t otg { kNoPipe };
		uint32_t partnerPipe { kNoPipe };
		PrimaryModeInput mode {};
	};
	uint64_t ownerId { 0u };
	uint64_t modeGeneration { 0u };
	uint32_t mainPipe { 0u };
	uint32_t softwareOccupiedPipeMask { 0u };
	bool     det0Allowed { true };
	bool     disp2Active { false };
	bool     fams2Allowed { true };
	bool     mallAllowed { false };
	rdna4pwr::SubvpStage subvpStage { rdna4pwr::SubvpStage::kFullUnpin };
	PrimaryModeInput mode {};
	uint32_t primaryPartnerPipe { kNoPipe };
	bool     requireCommittedOtgTiming { false };
	uint32_t extraStreamCount { 0u };
	ExtraStream extraStreams[rdna4fams2::kPipeCount - 1u] {};
};

enum class ArmOutcome : uint32_t {
	kLegacyFallback = 0u,
	kA3Only,
	kFams2Armed,
	kSubvpArmed,
	kFailedClosed,
	kSubvpStage1Mmio,
	kSubvpStage2Dmub,
	kSubvpStage3Dalsmc,
};

enum class DisarmReason : uint8_t {
	Modeset = 0u,
	DpmsOff,
	SleepOrShutdown,
	DriverStop,
	Underflow,
	CursorIneligible,
	LeaseContention,
	VrrActive,
};

struct DisarmResult {
	bool uclkPinAttempted { false };
	bool uclkPinned { false };
	bool dmubDisabled { false };
	bool pipesCleared { false };
	bool dalsmcDisarmed { false };
};

struct RuntimeState {
	bool     a3Applied { false };
	bool     fams2Armed { false };
	bool     subvpArmed { false };
	bool     requiresSubvp { false };
	bool     mallTouched { false };
	bool     cursorMallActive { false };
	bool     dmlPstateSupported { false };
	bool     dalsmcArmed { false };
	uint8_t  dalsmcCabWays { 0u };
	bool     uclkUnpinAllowed { false };
	bool     underflowLatched { false };
	uint32_t mainPipe { 0u };
	uint32_t phantomPipe { kNoPipe };
	uint32_t mainDetSegs { 0u };
	uint32_t compbufSegs { 0u };
	uint64_t configGeneration { 0u };
	uint32_t armedStreamCount { 0u };
	uint32_t activeOtgMask { 0u };
	uint32_t mainPipeMask { 0u };
	uint32_t phantomPipeMask { 0u };
	uint32_t streamMainPipes[rdna4fams2::kPipeCount] { kNoPipe, kNoPipe, kNoPipe, kNoPipe };
	uint32_t streamPhantomPipes[rdna4fams2::kPipeCount] { kNoPipe, kNoPipe, kNoPipe, kNoPipe };
	uint32_t streamPixelKHz[rdna4fams2::kPipeCount] {};

	rdna4pwr::Fams2ModeProof build_proof(bool fams2Allowed, bool dalActive, bool dalFaulted,
	                                     uint8_t dalFams2Ver, uint64_t liveModeGeneration,
	                                     bool externalUnderflowLatched) const {
		rdna4pwr::Fams2ModeProof p {};
		p.allowed = fams2Allowed;
		p.dalActive = dalActive && !dalFaulted;
		p.dmlPstateSupported = dmlPstateSupported;
		p.configCompleted = fams2Armed && dalsmcArmed && uclkUnpinAllowed;
		p.mallProgrammed = fams2Armed && dalsmcArmed && (!requiresSubvp || subvpArmed);
		p.fwVersion = (dalActive && !dalFaulted) ? dalFams2Ver : 0u;
		p.configGeneration = configGeneration;
		p.liveModeGeneration = liveModeGeneration;
		p.underflowLatched = underflowLatched || externalUnderflowLatched;
		return p;
	}
};

struct ArmResult {
	ArmOutcome outcome { ArmOutcome::kLegacyFallback };
	uint32_t mainDetSegs { 0u };
	uint32_t compbufSegs { 0u };
	uint32_t phantomPipe { kNoPipe };
	uint32_t fams2CmdCount { 0u };
	uint8_t  cabWays { 0u };
	bool     dalsmcPending { false };
	uint32_t streamCount { 0u };
	uint32_t activeOtgMask { 0u };
	uint32_t phantomPipeMask { 0u };
	uint32_t streamPhantomPipes[rdna4fams2::kPipeCount] { kNoPipe, kNoPipe, kNoPipe, kNoPipe };
};

inline void commit_dalsmc_arm(RuntimeState &state, ArmResult &res,
                              rdna4pwr::SubvpStage stage, bool needSubvp) {
	state.dalsmcArmed = true;
	state.dalsmcCabWays = res.cabWays;
	res.dalsmcPending = false;
	if (needSubvp && stage == rdna4pwr::SubvpStage::kDalsmcCab) {
		state.uclkUnpinAllowed = false;
		res.outcome = ArmOutcome::kSubvpStage3Dalsmc;
	} else {
		state.uclkUnpinAllowed = true;
		res.outcome = needSubvp ? ArmOutcome::kSubvpArmed : ArmOutcome::kFams2Armed;
	}
}

// Linux dcn401_dmub_hw_control_lock / dmub_hw_lock_mgr_inbox0_cmd:
// clear SCRATCH17, write DMUB_INBOX0_CMD__HW_LOCK to INBOX0_WPTR, poll SCRATCH17 != 0.
inline bool dmub_inbox0_hw_lock(const rdna4det::Hw &hw, bool lock) {
	if (!hw.rdSeg2 || !hw.wrSeg2) return false;
	if (!hw.wrSeg2(hw.cookie, rdna4fams2::kSeg2DmubScratch17, 0u)) return false;
	if (!hw.wrSeg2(hw.cookie, rdna4fams2::kSeg2DmubInbox0Wptr, rdna4fams2::encode_inbox0_hw_lock(lock))) {
		return false;
	}
	for (uint32_t i = 0u; i < kDmubInbox0AckIters; ++i) {
		const uint32_t ack = hw.rdSeg2(hw.cookie, rdna4fams2::kSeg2DmubScratch17);
		if (ack == UINT32_MAX) return false;
		if (ack != 0u) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	return false;
}

inline bool submit_fams2_config_locked(const RuntimeOps &ops, const dcn41_dmub_cmd *cmds, uint32_t count) {
	if (!ops.submitDmubBatch || !cmds || count == 0u) return false;
	if (!dmub_inbox0_hw_lock(ops.hw, true)) return false;
	const bool sent = ops.submitDmubBatch(ops.cookie, cmds, count);
	const bool unlocked = dmub_inbox0_hw_lock(ops.hw, false);
	return sent && unlocked;
}

// Disarm sequence (exact order):
//   1. Re-pin UCLK to top DPM (when SMU is awake).
//   2. Submit FAMS2 disable (ring subtype 4) bracketed by INBOX0 HW lock if DAL DMUB is still active.
//   3. Disarm all phantom OTGs/HUBPs/MPC/DPG and clear DCHUBBUB_ARB_MALL_CNTL and HUBP*_DCHUBP_MALL_CONFIG.
//   4. Reverse SMU DALSMC handshake (when callback supplied; kernel runs it after releasing display lease).
//   5. Clear live armed state and latch sticky underflowLatched on OPTC underflow.
inline DisarmResult disarm(RuntimeState &state, const RuntimeOps &ops, DisarmReason reason, bool smuAwake) {
	DisarmResult out {};
	if (smuAwake && ops.pinUclkTop) {
		out.uclkPinAttempted = true;
		out.uclkPinned = ops.pinUclkTop(ops.cookie);
	}
	const bool dmubUsable = ops.dalActive && ops.dalActive(ops.cookie) &&
	                        (!ops.dalFaulted || !ops.dalFaulted(ops.cookie)) &&
	                        ops.submitDmubBatch != nullptr &&
	                        ops.hw.rdSeg2 != nullptr && ops.hw.wrSeg2 != nullptr;
	if (state.fams2Armed && dmubUsable) {
		const dcn41_dmub_cmd disableCmd = rdna4fams2::build_disable_config();
		out.dmubDisabled = submit_fams2_config_locked(ops, &disableCmd, 1u);
	}
	if (ops.noteFams2Armed) {
		ops.noteFams2Armed(ops.cookie, false);
	}
	if (state.subvpArmed || state.mallTouched) {
		const uint32_t mMask = state.mainPipeMask
		                           ? state.mainPipeMask
		                           : ((state.mainPipe < rdna4det::kNumPipes) ? (1u << state.mainPipe) : 0u);
		const uint32_t pMask = state.phantomPipeMask
		                           ? state.phantomPipeMask
		                           : ((state.phantomPipe < rdna4det::kNumPipes) ? (1u << state.phantomPipe) : 0u);
		disarm_subvp_pipes_multi(ops.hw, mMask, pMask, state.subvpArmed);
		out.pipesCleared = ops.hw.rdSeg2 != nullptr && ops.hw.wrSeg2 != nullptr;
	}
	if (ops.publishFlipRoute) {
		ops.publishFlipRoute(ops.cookie, false, kNoPipe, kNoPipe);
	}
	const bool hadDalsmc = state.dalsmcArmed;
	const bool hadCab = state.dalsmcCabWays > 0u;
	state.fams2Armed = false;
	state.subvpArmed = false;
	state.requiresSubvp = false;
	state.mallTouched = false;
	state.cursorMallActive = false;
	state.dmlPstateSupported = false;
	state.dalsmcArmed = false;
	state.dalsmcCabWays = 0u;
	state.uclkUnpinAllowed = false;
	state.phantomPipe = kNoPipe;
	state.configGeneration = 0u;
	state.armedStreamCount = 0u;
	state.activeOtgMask = 0u;
	state.mainPipeMask = 0u;
	state.phantomPipeMask = 0u;
	for (uint32_t i = 0u; i < rdna4fams2::kPipeCount; ++i) {
		state.streamMainPipes[i] = kNoPipe;
		state.streamPhantomPipes[i] = kNoPipe;
		state.streamPixelKHz[i] = 0u;
	}
	if (hadDalsmc && ops.disarmDalsmcSubvp) {
		out.dalsmcDisarmed = ops.disarmDalsmcSubvp(ops.cookie, hadCab);
	}
	if (reason == DisarmReason::Underflow) {
		state.underflowLatched = true;
	}
	return out;
}

inline bool verify_fams21_ring_commands(const dcn41_dmub_cmd *cmds, uint32_t count) {
	if (!cmds || count == 0u) return false;
	for (uint32_t i = 0u; i < count; ++i) {
		const uint32_t type = cmds[i].header & 0xffu;
		const uint32_t subtype = (cmds[i].header >> DCN41_DMUB_HDR_SUB_TYPE_SHIFT) & 0xffu;
		if (type != rdna4fams2::kCommandType || !rdna4fams2::supports_subtype(subtype) ||
		    subtype == rdna4fams2::kIbConfigSubtype) {
			return false;
		}
	}
	return true;
}

// Phase 2 hardware arm sequence (runs under fDpmsLock + display transaction lease with UCLK pinned):
//   1. Validate active OTG topology, committed timing, and multi-pipe VRR mutual exclusion.
//   2. Program A3 21-seg CRB/DET + HUBBUB watermarks + Main HUBP TTU across all active streams.
//   3. If SubVP selected and admitted: program disjoint phantom OTG/HUBP + MALL registers.
//   4. Lower DML2.1 -> FAMS2 v2.1 ring CONFIG (subtypes 4/5/6 only, zero IB_CONFIG=7) and submit atomically.
//   5. Record live generation-bound proof state and execute/defer DALSMC CAB handshake.
inline ArmResult arm_hardware(RuntimeState &state, const RuntimeOps &ops,
                              const ArmContext &ctx, const SolvePlan &plan) {
	ArmResult res {};
	if (state.underflowLatched) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	if (!plan.valid || ctx.mainPipe >= rdna4det::kNumPipes || !ops.hw.rdSeg2 || !ops.hw.wrSeg2 ||
	    ctx.extraStreamCount >= rdna4fams2::kPipeCount) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	if (!ctx.det0Allowed) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	// Preserve legacy single-stream fail-closed behavior whenever disp2Active is signaled
	// without committed multi-stream descriptors (protects DET0=0x303, DET1/2=3 untouched).
	if (ctx.disp2Active && ctx.extraStreamCount == 0u) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	const uint32_t streamCount = 1u + ctx.extraStreamCount;
	if (plan.input.count != streamCount) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}

	uint32_t sOtg[rdna4fams2::kPipeCount] { kNoPipe, kNoPipe, kNoPipe, kNoPipe };
	uint32_t sPartner[rdna4fams2::kPipeCount] { kNoPipe, kNoPipe, kNoPipe, kNoPipe };
	const PrimaryModeInput *sMode[rdna4fams2::kPipeCount] {};
	uint32_t expectedOtgMask = 0u;
	uint32_t mainPipeMask = 0u;
	for (uint32_t i = 0u; i < streamCount; ++i) {
		const uint32_t otg = (i == 0u) ? ctx.mainPipe : ctx.extraStreams[i - 1u].otg;
		const uint32_t partner = (i == 0u) ? ctx.primaryPartnerPipe : ctx.extraStreams[i - 1u].partnerPipe;
		const PrimaryModeInput &mode = (i == 0u) ? ctx.mode : ctx.extraStreams[i - 1u].mode;
		if (otg >= rdna4det::kNumPipes || (mainPipeMask & (1u << otg)) != 0u) {
			res.outcome = ArmOutcome::kLegacyFallback;
			return res;
		}
		mainPipeMask |= (1u << otg);
		expectedOtgMask |= (1u << otg);
		if (partner != kNoPipe) {
			if (partner >= rdna4det::kNumPipes || (mainPipeMask & (1u << partner)) != 0u) {
				res.outcome = ArmOutcome::kLegacyFallback;
				return res;
			}
			mainPipeMask |= (1u << partner);
		}
		const uint32_t expectPipes = (partner != kNoPipe) ? 2u : 1u;
		const auto &solvedStream = plan.solved.streams[i];
		if (solvedStream.dppCount != expectPipes || solvedStream.odmCount != expectPipes) {
			res.outcome = ArmOutcome::kLegacyFallback;
			return res;
		}
		sOtg[i] = otg;
		sPartner[i] = partner;
		sMode[i] = &mode;
	}

	if (!active_otgs_match(ops.hw, expectedOtgMask)) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	uint32_t enabledPipes = read_enabled_pipes_mask(ops.hw);
	if ((enabledPipes & mainPipeMask) != mainPipeMask) {
		res.outcome = ArmOutcome::kLegacyFallback;
		return res;
	}
	for (uint32_t i = 0u; i < streamCount; ++i) {
		if (!verify_live_otg_timing(ops.hw, sOtg[i], *sMode[i], ctx.requireCommittedOtgTiming)) {
			res.outcome = ArmOutcome::kLegacyFallback;
			return res;
		}
		// Never latch DML2.1 DET/COMPBUF/RQ/DLG/TTU onto a pipe whose live HUBP surface
		// mode (BPP, swizzle, Inline DCC) diverged from the Phase-1 solved plan.
		uint8_t hwBpp = 4u, hwSw = 0u;
		bool hwDcc = false;
		const uint8_t planBpp = (sMode[i]->srcBytesPerPixel == 8u) ? 8u : 4u;
		if (!read_live_hubp_surface_mode(ops.hw, sOtg[i], &hwBpp, &hwSw, &hwDcc) ||
		    hwBpp != planBpp || hwSw != sMode[i]->swizzleMode || hwDcc != sMode[i]->dccEnable) {
			res.outcome = ArmOutcome::kFailedClosed;
			return res;
		}
	}

	// Defense-in-depth VRR mutual exclusion across ALL active pipes (both SW flag and HW OTG regs).
	const bool hwVrrActive = any_active_otg_vrr_hw_active(ops.hw, expectedOtgMask);
	const bool dalOk = ops.dalActive && ops.dalActive(ops.cookie) &&
	                   (!ops.dalFaulted || !ops.dalFaulted(ops.cookie)) &&
	                   ops.dalFams2Ver && ops.dalFams2Ver(ops.cookie) == rdna4pwr::kFams21Version;
	const bool wantFams2 = ctx.fams2Allowed && !hwVrrActive && dalOk &&
	                       plan.solved.uclkPstateSupported && plan.solved.fams2Required &&
	                       ops.submitDmubBatch != nullptr && ctx.ownerId != 0u && ctx.modeGeneration != 0u;

	bool needSubvp = false;
	uint64_t totalSvpMallBytes = 0ull;
	bool subvpTopologySupported = true;
	bool allCursorsSubvpOk = true;
	for (uint32_t i = 0u; i < streamCount; ++i) {
		if (!rdna4cursor::mall_cursor_subvp_eligible(
		        sMode[i]->cursorEnabled, sMode[i]->cursorWidth, sMode[i]->cursorHeight)) {
			allCursorsSubvpOk = false;
		}
		if (wantFams2 && plan.solved.streams[i].phantom) {
			needSubvp = true;
			totalSvpMallBytes += static_cast<uint64_t>(plan.solved.streams[i].svpMallBytes);
			if (sPartner[i] != kNoPipe || plan.solved.streams[i].dppCount != 1u) {
				subvpTopologySupported = false;
			}
		}
	}

	uint32_t phPipes[rdna4fams2::kPipeCount] { kNoPipe, kNoPipe, kNoPipe, kNoPipe };
	uint32_t phantomPipeMask = 0u;
	uint32_t firstPhantom = kNoPipe;
	uint8_t cabWays = 0u;
	bool subvpAdmitted = false;
	if (needSubvp && subvpTopologySupported && ctx.subvpStage != rdna4pwr::SubvpStage::kOff &&
	    ops.hw.rdSeg1 && ops.hw.wrSeg1 && ops.hw.rdSeg3 && ops.hw.wrSeg3 &&
	    plan.input.soc.references.dpRefKHz > 0u) {
		const uint64_t needMallBytes = totalSvpMallBytes + plan.cursorMallBytes;
		const uint8_t computedWays = rdna4mall::cab_ways(
			plan.mallBudgetBytes, totalSvpMallBytes, plan.cursorMallBytes);
		const bool mallFits = ctx.mallAllowed && plan.mallBudgetBytes > 0u &&
		                      totalSvpMallBytes > 0ull && needMallBytes <= plan.mallBudgetBytes &&
		                      computedWays > 0u && computedWays != rdna4mall::kDoesNotFit &&
		                      allCursorsSubvpOk;
		if (mallFits) {
			bool allAllocated = true;
			uint32_t reservedMask = ctx.softwareOccupiedPipeMask | mainPipeMask;
			for (uint32_t i = 0u; i < streamCount; ++i) {
				if (!plan.solved.streams[i].phantom) continue;
				uint32_t cand = kNoPipe;
				uint32_t enPipes = 0u;
				if (!select_phantom_pipe_excluding(ops.hw, sOtg[i], reservedMask, &cand, &enPipes)) {
					allAllocated = false;
					break;
				}
				phPipes[i] = cand;
				phantomPipeMask |= (1u << cand);
				reservedMask |= (1u << cand);
				enabledPipes = enPipes;
				if (firstPhantom == kNoPipe) firstPhantom = cand;
			}
			if (allAllocated) {
				cabWays = computedWays;
				subvpAdmitted = true;
			} else {
				for (uint32_t i = 0u; i < rdna4fams2::kPipeCount; ++i) phPipes[i] = kNoPipe;
				phantomPipeMask = 0u;
				firstPhantom = kNoPipe;
			}
		}
	}

	// For multi-stream configurations, fail closed BEFORE mutating live multi-display CRB/DET/HUBP
	// whenever FAMS2 cannot arm, SubVP pipes/MALL are exhausted, or a SubVP main surface is ineligible.
	if (streamCount > 1u) {
		if (!wantFams2) {
			res.outcome = ArmOutcome::kLegacyFallback;
			return res;
		}
		if (needSubvp && !subvpAdmitted) {
			res.outcome = (ctx.subvpStage == rdna4pwr::SubvpStage::kOff)
			                  ? ArmOutcome::kLegacyFallback
			                  : ArmOutcome::kFailedClosed;
			return res;
		}
		if (needSubvp) {
			for (uint32_t i = 0u; i < streamCount; ++i) {
				if (plan.solved.streams[i].phantom &&
				    !validate_subvp_main_surface(ops.hw, sOtg[i], sMode[i]->hActive)) {
					res.outcome = ArmOutcome::kFailedClosed;
					return res;
				}
			}
		}
	}

	// Step 1: Program A3 21-segment CRB/DET + HUBBUB watermarks (sets A/B) + main HUBP TTU across all streams.
	uint32_t detSegs[rdna4det::kNumPipes] {};
	uint32_t activePipeMask = 0u;
	for (uint32_t i = 0u; i < streamCount; ++i) {
		const auto &solvedStream = plan.solved.streams[i];
		detSegs[sOtg[i]] = solvedStream.detSegments[0];
		activePipeMask |= (1u << sOtg[i]);
		if (sPartner[i] != kNoPipe) {
			detSegs[sPartner[i]] = solvedStream.detSegments[1];
			activePipeMask |= (1u << sPartner[i]);
		}
		if (subvpAdmitted && solvedStream.phantom && phPipes[i] < rdna4det::kNumPipes &&
		    solvedStream.phantomDetSegments[0] > 0u) {
			detSegs[phPipes[i]] = solvedStream.phantomDetSegments[0];
			activePipeMask |= (1u << phPipes[i]);
		}
	}
	const rdna4det::CrbPlan crbPlan = rdna4det::plan_crb_distribution(
		activePipeMask, plan.solved.compbufSegments, detSegs, /*disp2Active=*/false);
	if (crbPlan.status != rdna4det::kOk) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	if (rdna4det::program_multi_pipe_det(ops.hw, crbPlan) != rdna4det::kOk) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	rdna4det::HubbubWatermarks wm {};
	const uint32_t compbufRsv64B =
		plan.solved.compbufReservedSpace64B ? plan.solved.compbufReservedSpace64B
		                                    : rdna4det::kCompbufRsvSpaceDcn401;
	if (!rdna4det::program_compbuf_reserved_space(ops.hw, compbufRsv64B) ||
	    !convert_watermarks(plan.solved, wm) ||
	    !rdna4det::program_hubbub_watermarks(ops.hw, wm, /*safeToLower=*/true) ||
	    !rdna4det::program_hubbub_arbiter(ops.hw, plan.solved.pstateStallThreshold,
	                                      plan.solved.allowSdpifRateLimitWhenCstateReq)) {
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}
	for (uint32_t i = 0u; i < streamCount; ++i) {
		const auto &solvedStream = plan.solved.streams[i];
		const bool hasPartner = (sPartner[i] != kNoPipe);
		if (!program_main_stream_pipes_locked(
		        ops.hw, sOtg[i], sPartner[i], *sMode[i], solvedStream.globalSync,
		        solvedStream.mainHubpRegs[0], solvedStream.lumaTtu[0],
		        hasPartner ? &solvedStream.mainHubpRegs[1] : nullptr,
		        hasPartner ? &solvedStream.lumaTtu[1] : nullptr)) {
			res.outcome = ArmOutcome::kFailedClosed;
			return res;
		}
	}

	state.a3Applied = true;
	state.mainPipe = ctx.mainPipe;
	state.mainDetSegs = crbPlan.detSegs[ctx.mainPipe];
	state.compbufSegs = crbPlan.compbufSegs;
	res.mainDetSegs = state.mainDetSegs;
	res.compbufSegs = state.compbufSegs;
	res.streamCount = streamCount;
	res.activeOtgMask = expectedOtgMask;

	if (!wantFams2 || (needSubvp && !subvpAdmitted)) {
		// Ensure USE_MALL_FOR_CURSOR stays 0 when MALL/SubVP is inactive.
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			if ((mainPipeMask & (1u << p)) != 0u) {
				(void)write_hubp_mall_fields(ops.hw, p, 0u);
			}
		}
		(void)clear_arb_mall_ss(ops.hw);
		res.outcome = ArmOutcome::kA3Only;
		return res;
	}

	// Step 2: Program SubVP phantom OTG/HUBP/MPC/DPG + MALL registers across all SubVP streams.
	bool cursorMallUsed = false;
	if (needSubvp) {
		state.mallTouched = true;
		state.mainPipeMask = mainPipeMask;
		state.phantomPipeMask = phantomPipeMask;
		state.phantomPipe = firstPhantom;
		bool subvpOk = true;
		for (uint32_t i = 0u; i < streamCount; ++i) {
			if (!plan.solved.streams[i].phantom) continue;
			bool streamCursorMall = false;
			const uint32_t streamCursorBytes = rdna4cursor::mall_cursor_bytes(
				sMode[i]->cursorEnabled, sMode[i]->cursorWidth, sMode[i]->cursorHeight);
			if (!program_subvp_stream_pipes(ops.hw, sOtg[i], phPipes[i], *sMode[i],
			                                plan.solved.streams[i],
			                                plan.input.soc.references.dpRefKHz,
			                                streamCursorBytes, &streamCursorMall)) {
				subvpOk = false;
				break;
			}
			cursorMallUsed = cursorMallUsed || streamCursorMall;
		}
		if (!subvpOk || !rdna4det::force_wm_propagate_to_pipes(ops.hw)) {
			disarm_subvp_pipes_multi(ops.hw, mainPipeMask, phantomPipeMask, true);
			state.mallTouched = false;
			state.mainPipeMask = 0u;
			state.phantomPipeMask = 0u;
			state.phantomPipe = kNoPipe;
			res.outcome = ArmOutcome::kFailedClosed;
			return res;
		}
		if (ctx.subvpStage == rdna4pwr::SubvpStage::kPhantomMmioOnly) {
			// Stage 1 isolation: stop after phantom MMIO with zero DMUB FAMS2_CONFIG or DALSMC.
			state.fams2Armed = false;
			state.requiresSubvp = true;
			state.subvpArmed = true;
			state.cursorMallActive = cursorMallUsed;
			state.dmlPstateSupported = true;
			state.dalsmcArmed = false;
			state.dalsmcCabWays = 0u;
			state.uclkUnpinAllowed = false;
			state.configGeneration = ctx.modeGeneration;
			state.armedStreamCount = streamCount;
			state.activeOtgMask = expectedOtgMask;
			for (uint32_t i = 0u; i < rdna4fams2::kPipeCount; ++i) {
				state.streamMainPipes[i] = (i < streamCount) ? sOtg[i] : kNoPipe;
				state.streamPhantomPipes[i] = (i < streamCount) ? phPipes[i] : kNoPipe;
				state.streamPixelKHz[i] = (i < streamCount) ? sMode[i]->pixelKHz : 0u;
				res.streamPhantomPipes[i] = state.streamPhantomPipes[i];
			}
			res.outcome = ArmOutcome::kSubvpStage1Mmio;
			res.phantomPipe = firstPhantom;
			res.phantomPipeMask = phantomPipeMask;
			res.cabWays = cabWays;
			return res;
		}
	}

	// Step 3: Lower DML2.1 -> FAMS2 v2.1 CONFIG (ring subtypes 4/5/6 only, zero IB_CONFIG=7) & submit.
	const rdna4fams2::TopologyStamp stamp { ctx.ownerId, ctx.modeGeneration };
	rdna4fams2::Topology topo {};
	topo.stamp = stamp;
	topo.streamCount = static_cast<uint8_t>(streamCount);
	topo.enabledPipes = static_cast<uint8_t>(enabledPipes);
	bool routesOk = true;
	for (uint32_t i = 0u; i < streamCount; ++i) {
		if (!route_for_pipes(enabledPipes, sOtg[i], sPartner[i], topo.streams[i].main)) {
			routesOk = false;
			break;
		}
		if (plan.solved.streams[i].phantom &&
		    !route_for_single_pipe(enabledPipes, phPipes[i], topo.streams[i].phantom)) {
			routesOk = false;
			break;
		}
	}
	if (!routesOk) {
		if (needSubvp) disarm_subvp_pipes_multi(ops.hw, mainPipeMask, phantomPipeMask, true);
		state.mallTouched = false;
		state.mainPipeMask = 0u;
		state.phantomPipeMask = 0u;
		state.phantomPipe = kNoPipe;
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}

	rdna4fams2::Config famsCfg {};
	rdna4fams2::ConfigCommands cmds {};
	unsigned cmdCount = 0u;
	if (rdna4fams2::lower_config(plan.solved, stamp, topo, stamp, famsCfg)) {
		// Enable FAMS2 offload flip for single-stream (DCN401 default) and any SubVP topology
		// so DMUB mirrors future flips to phantom pipes cleanly.
		if (streamCount == 1u || needSubvp) {
			famsCfg.global[rdna4fams2::mapping::kFeatureOffset] |= rdna4fams2::kFeatureEnableOffloadFlip;
		}
		cmdCount = rdna4fams2::build_config(famsCfg, cmds);
	}
	if (cmdCount == 0u || !verify_fams21_ring_commands(cmds, cmdCount) ||
	    !submit_fams2_config_locked(ops, cmds, cmdCount)) {
		if (needSubvp) disarm_subvp_pipes_multi(ops.hw, mainPipeMask, phantomPipeMask, true);
		state.mallTouched = false;
		state.mainPipeMask = 0u;
		state.phantomPipeMask = 0u;
		state.phantomPipe = kNoPipe;
		res.outcome = ArmOutcome::kFailedClosed;
		return res;
	}

	// Step 4: Record armed state, publish atomic flip route when primary offload_flip is armed,
	// and notify DMUB suspend guard.
	const bool offloadFlipEnabled =
		(cmds[0].payload[rdna4fams2::mapping::kFeatureOffset] & rdna4fams2::kFeatureEnableOffloadFlip) != 0u;
	state.fams2Armed = true;
	state.requiresSubvp = needSubvp;
	state.subvpArmed = needSubvp;
	state.cursorMallActive = cursorMallUsed;
	state.dmlPstateSupported = true;
	state.dalsmcArmed = false;
	state.dalsmcCabWays = 0u;
	state.uclkUnpinAllowed = false;
	state.phantomPipe = needSubvp ? firstPhantom : kNoPipe;
	state.configGeneration = ctx.modeGeneration;
	state.armedStreamCount = streamCount;
	state.activeOtgMask = expectedOtgMask;
	state.mainPipeMask = mainPipeMask;
	state.phantomPipeMask = needSubvp ? phantomPipeMask : 0u;
	for (uint32_t i = 0u; i < rdna4fams2::kPipeCount; ++i) {
		state.streamMainPipes[i] = (i < streamCount) ? sOtg[i] : kNoPipe;
		state.streamPhantomPipes[i] = (i < streamCount && needSubvp) ? phPipes[i] : kNoPipe;
		state.streamPixelKHz[i] = (i < streamCount) ? sMode[i]->pixelKHz : 0u;
		res.streamPhantomPipes[i] = state.streamPhantomPipes[i];
	}
	if (ops.publishFlipRoute) {
		const bool publishPrimaryRoute =
			offloadFlipEnabled && (sPartner[0] == kNoPipe) &&
			(streamCount == 1u || phPipes[0] != kNoPipe);
		ops.publishFlipRoute(ops.cookie, publishPrimaryRoute,
		                     publishPrimaryRoute ? ctx.mainPipe : kNoPipe,
		                     publishPrimaryRoute ? phPipes[0] : kNoPipe);
	}
	if (ops.noteFams2Armed) ops.noteFams2Armed(ops.cookie, true);

	res.phantomPipe = state.phantomPipe;
	res.phantomPipeMask = state.phantomPipeMask;
	res.fams2CmdCount = cmdCount;
	res.cabWays = needSubvp ? cabWays : 0u;

	if (needSubvp && ctx.subvpStage == rdna4pwr::SubvpStage::kFams2Config) {
		// Stage 2 isolation: DMUB FAMS2_CONFIG submitted; stop before DALSMC CAB and keep UCLK pinned.
		res.outcome = ArmOutcome::kSubvpStage2Dmub;
		return res;
	}

	// Step 5: SMU DALSMC FAMS2/SubVP/CAB handshake (inline when callback supplied; deferred to
	// kernel Phase 3 outside DisplayLeaseGuard when armDalsmcSubvp is nullptr).
	if (ops.armDalsmcSubvp) {
		if (!ops.armDalsmcSubvp(ops.cookie, res.cabWays)) {
			(void)disarm(state, ops, DisarmReason::Modeset, /*smuAwake=*/false);
			res.outcome = ArmOutcome::kFailedClosed;
			res.phantomPipe = kNoPipe;
			res.phantomPipeMask = 0u;
			res.fams2CmdCount = 0u;
			res.cabWays = 0u;
			for (uint32_t i = 0u; i < rdna4fams2::kPipeCount; ++i) res.streamPhantomPipes[i] = kNoPipe;
			return res;
		}
		commit_dalsmc_arm(state, res, ctx.subvpStage, needSubvp);
	} else {
		res.dalsmcPending = true;
		res.outcome = ArmOutcome::kSubvpStage2Dmub;
	}
	return res;
}

inline const char *subvp_status_string(rdna4pwr::SubvpStage stage,
                                       ArmOutcome outcome,
                                       bool underflowLatched = false) {
	if (stage == rdna4pwr::SubvpStage::kOff) return "off";
	if (underflowLatched) return "fallback:underflow";
	switch (outcome) {
	case ArmOutcome::kSubvpArmed:        return "active";
	case ArmOutcome::kSubvpStage1Mmio:   return "staged:1";
	case ArmOutcome::kSubvpStage2Dmub:   return "staged:2";
	case ArmOutcome::kSubvpStage3Dalsmc: return "staged:3";
	case ArmOutcome::kFams2Armed:
	case ArmOutcome::kA3Only:            return "not-needed";
	case ArmOutcome::kLegacyFallback:    return "fallback:legacy";
	case ArmOutcome::kFailedClosed:      return "fallback:failed-closed";
	}
	return "fallback:unknown";
}

inline const char *subvp_disarm_status_string(rdna4pwr::SubvpStage stage,
                                              DisarmReason reason) {
	if (stage == rdna4pwr::SubvpStage::kOff) return "off";
	switch (reason) {
	case DisarmReason::Underflow:        return "fallback:underflow";
	case DisarmReason::CursorIneligible: return "fallback:cursor";
	case DisarmReason::DpmsOff:          return "fallback:dpms-off";
	case DisarmReason::SleepOrShutdown:  return "fallback:sleep";
	case DisarmReason::DriverStop:       return "off";
	case DisarmReason::Modeset:          return "fallback:modeset";
	case DisarmReason::LeaseContention:  return "fallback:lease";
	case DisarmReason::VrrActive:        return "fallback:vrr";
	}
	return "fallback:disarmed";
}

} // namespace rdna4fams2rt
