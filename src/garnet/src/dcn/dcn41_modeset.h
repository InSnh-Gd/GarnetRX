// dcn41_modeset.h: DCN 4.1 hardware mode-switch planner, VESA DSC 1.2a
// integer PPS calculator, DP 1.4 link retraining engine (HBR2/HBR3 + FEC), and
// live OTG/DTO/MSA/HUBP/DSC switcher with automatic register rollback.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(KERNEL)
#include <IOKit/IOLib.h>
#endif

#include "dcn41_hazard_pure.h"
#include "dcn41_modeset_resize_pure.h"
#include "dcn41_modeset_wait_pure.h"
#include "dcn41_uhbr_pure.h"
#include "dp_edid_aux.h"
#include "edid_modes_pure.h"

namespace rdna4modeset {

// ---- DCN 4.1 register offsets (dcn_4_1_0_offset.h) ----
// Segment 1 (BASE_IDX 1, default 0xc0)
constexpr uint32_t kSeg1DscClk3DtoParam  = 0x0045u; // DSCCLK3_DTO_PARAM (non-contiguous; 0x006f is OTG_PIXEL_RATE_DIV)
constexpr uint32_t kSeg1DscClk0DtoParam  = 0x006cu; // DSCCLK0..2_DTO_PARAM (0x006c..0x006e); use seg1DscClkDtoParam()
constexpr uint32_t kSeg1OtgPixRateDiv    = 0x006fu; // OTG_PIXEL_RATE_DIV (DPDTO0_INT bits [4:1])

inline constexpr uint32_t seg1DscClkDtoParam(uint32_t dscInst) {
	switch (dscInst) {
		case 0u: return kSeg1DscClk0DtoParam;
		case 1u: return kSeg1DscClk0DtoParam + 1u;
		case 2u: return kSeg1DscClk0DtoParam + 2u;
		case 3u: return kSeg1DscClk3DtoParam;
		default: return 0xFFFFFFFFu;
	}
}
constexpr uint32_t kSeg1Otg0PixRateCntl  = 0x0080u; // OTG0_PIXEL_RATE_CNTL (stride 4)
constexpr uint32_t kSeg1DpDto0Phase      = 0x0081u; // DP_DTO0_PHASE (stride 4)
constexpr uint32_t kSeg1DpDto0Modulo         = 0x0082u; // DP_DTO0_MODULO (stride 4)
constexpr uint32_t kSeg1Otg0PhyPllPixRateCntl = 0x0083u; // OTG0_PHYPLL_PIXEL_RATE_CNTL (stride 4)
constexpr uint32_t kSeg1SymClkAClkEn         = 0x00a0u; // SYMCLKA_CLOCK_ENABLE (stride 1)
constexpr uint32_t kSeg1DscClkDtoCtrl    = 0x00a7u; // DSCCLK_DTO_CTRL

// Segment 2 (BASE_IDX 2, default 0x34c0)
constexpr uint32_t kSeg2Domain16PgCfg    = 0x0089u; // DOMAIN16_PG_CONFIG (DSC0..3 stride 2; FORCEON[0], GATE[8])
constexpr uint32_t kSeg2Domain16PgStat   = 0x008au; // DOMAIN16_PG_STATUS (PGFSM_PWR_STATUS[31:30]: 0=on, 2=off)
constexpr uint32_t kSeg2DcIpReqCntl      = 0x00a0u; // DC_IP_REQUEST_CNTL (IP_REQUEST_EN[0])
constexpr uint32_t kSeg2Vtg0Control      = 0x0530u; // VTG0_CONTROL (abs 0x39f0; stride 1)
constexpr uint32_t kSeg2Hubp0SurfConfig  = 0x05e5u; // HUBP0_DCSURF_SURFACE_CONFIG (abs 0x3aa5)
constexpr uint32_t kSeg2Hubp0Cntl        = 0x05f4u; // HUBP0_DCHUBP_CNTL (abs 0x3ab4)
constexpr uint32_t kSeg2HubpReq0TtuQosWm = 0x0621u; // HUBPREQ0_DCN_TTU_QOS_WM (abs 0x3ae1)
constexpr uint32_t kSeg2HubpReq0SurfTtu0 = 0x0623u; // HUBPREQ0_DCN_SURF0_TTU_CNTL0 (abs 0x3ae3)
constexpr uint32_t kSeg2HubpReq0SurfTtu1 = 0x0624u; // HUBPREQ0_DCN_SURF0_TTU_CNTL1 (abs 0x3ae4)
constexpr uint32_t kSeg2HubpReq0Blank0   = 0x063bu; // HUBPREQ0_BLANK_OFFSET_0 (abs 0x3afb)
constexpr uint32_t kSeg2HubpReq0Blank1   = 0x063cu; // HUBPREQ0_BLANK_OFFSET_1 (abs 0x3afc)
constexpr uint32_t kSeg2HubpReq0DstDim   = 0x063du; // HUBPREQ0_DST_DIMENSIONS (abs 0x3afd)
constexpr uint32_t kSeg2HubpReq0AfterSc  = 0x063eu; // HUBPREQ0_DST_AFTER_SCALER (abs 0x3afe)
constexpr uint32_t kSeg2HubpReq0Vblank1  = 0x0642u; // HUBPREQ0_VBLANK_PARAMETERS_1 (abs 0x3b02)
constexpr uint32_t kSeg2HubpReq0Nom1     = 0x064au; // HUBPREQ0_NOM_PARAMETERS_1 (abs 0x3b0a)
constexpr uint32_t kSeg2HubpReq0PerLineP = 0x0651u; // HUBPREQ0_PER_LINE_DELIVERY_PRE (abs 0x3b11)
constexpr uint32_t kSeg2HubpReq0PerLine  = 0x0652u; // HUBPREQ0_PER_LINE_DELIVERY (abs 0x3b12)
constexpr uint32_t kSeg2HubpReq0RefToPix = 0x0654u; // HUBPREQ0_REF_FREQ_TO_PIX_FREQ (abs 0x3b14)
constexpr uint32_t kSeg2HubpRet0Control  = 0x066du; // HUBPRET0_HUBPRET_CONTROL (abs 0x3b2d)
constexpr uint32_t kSeg2HubpStride       = 0x00dcu; // HUBP instance stride

constexpr uint32_t kSeg2Cnvc0PixFmt      = 0x0ccfu; // CNVC_CFG0_CNVC_SURFACE_PIXEL_FORMAT (stride 0x16b)
constexpr uint32_t kSeg2Cnvc0FmtCntl     = 0x0cd0u; // CNVC_CFG0_FORMAT_CONTROL
constexpr uint32_t kSeg2Cnvc0Alpha2BitLut = 0x0cddu; // CNVC_CFG0_ALPHA_2BIT_LUT
constexpr uint32_t kSeg2DppCmControl     = 0x0d67u; // CM0_CM_CONTROL (CM_BYPASS bit 0, stride 0x16b)
constexpr uint32_t kSeg2DppCmPostCscCntl = 0x0d68u; // CM0_CM_POST_CSC_CONTROL
constexpr uint32_t kSeg2DppCmBiasCrR     = 0x0d75u; // CM0_CM_BIAS_CR_R
constexpr uint32_t kSeg2DppCmBiasYgCbB   = 0x0d76u; // CM0_CM_BIAS_Y_G_CB_B
constexpr uint32_t kSeg2DppCmGamcorCntl  = 0x0d77u; // CM0_CM_GAMCOR_CONTROL
constexpr uint32_t kSeg2DppCmHdrMultCoef = 0x0dc1u; // CM0_CM_HDR_MULT_COEF
constexpr uint32_t kSeg2DppCmDealpha     = 0x0dc5u; // CM0_CM_DEALPHA
constexpr uint32_t kSeg2DppCmCoefFormat  = 0x0dc6u; // CM0_CM_COEF_FORMAT
constexpr uint32_t kSeg2CnvcStride       = 0x016bu; // CNVC_CFG0..3 / DPP0..3 stride (0x0ccf, 0x0e3a, 0x0fa5, 0x1110)

constexpr uint32_t kSeg2Fmt0Control      = 0x1840u; // FMT0_FMT_CONTROL (stride 0x5a)
constexpr uint32_t kSeg2Fmt0ClampCntl    = 0x1845u; // FMT0_FMT_CLAMP_CNTL

constexpr uint32_t kSeg2Dscrm0Forward    = 0x1a64u; // DSCRM0_DSCRM_DSC_FORWARD_CONFIG (stride 1)
constexpr uint32_t kSeg2OptcInGlobal     = 0x1acau; // ODM0_OPTC_INPUT_GLOBAL_CONTROL (abs 0x4f8a, stride 0x10)
constexpr uint32_t kSeg2OptcDataSrcSel   = 0x1acbu; // ODM0_OPTC_DATA_SOURCE_SELECT
constexpr uint32_t kSeg2OptcDataFmt      = 0x1accu; // ODM0_OPTC_DATA_FORMAT_CONTROL
constexpr uint32_t kSeg2OptcBytesPerPx   = 0x1acdu; // ODM0_OPTC_BYTES_PER_PIXEL
constexpr uint32_t kSeg2OptcWidthCtrl    = 0x1aceu; // ODM0_OPTC_WIDTH_CONTROL
constexpr uint32_t kSeg2OptcInClkCtrl    = 0x1ad0u; // ODM0_OPTC_INPUT_CLOCK_CONTROL (GATE_DIS[0], EN[1], CLK_ON[2])
constexpr uint32_t kSeg2OptcMemCfg       = 0x1ad1u; // ODM0_OPTC_MEMORY_CONFIG
constexpr uint32_t kSeg2OdmStride        = 0x0010u; // ODM/OPTC instance stride (ODM1 = ODM0 + 0x10)

constexpr uint32_t kSeg2Otg0HTotal       = 0x1b2au; // OTG0_OTG_H_TOTAL (abs 0x4fea, stride 0x80)
constexpr uint32_t kSeg2Otg0HBlankSE     = 0x1b2bu; // OTG0_OTG_H_BLANK_START_END
constexpr uint32_t kSeg2Otg0HSyncA       = 0x1b2cu; // OTG0_OTG_H_SYNC_A
constexpr uint32_t kSeg2Otg0HSyncACntl   = 0x1b2du; // OTG0_OTG_H_SYNC_A_CNTL
constexpr uint32_t kSeg2Otg0HTimingCntl  = 0x1b2eu; // OTG0_OTG_H_TIMING_CNTL
constexpr uint32_t kSeg2Otg0VTotal       = 0x1b2fu; // OTG0_OTG_V_TOTAL
constexpr uint32_t kSeg2Otg0VTotalMin    = 0x1b30u; // OTG0_OTG_V_TOTAL_MIN
constexpr uint32_t kSeg2Otg0VTotalMax    = 0x1b31u; // OTG0_OTG_V_TOTAL_MAX
constexpr uint32_t kSeg2Otg0VBlankSE     = 0x1b38u; // OTG0_OTG_V_BLANK_START_END
constexpr uint32_t kSeg2Otg0VSyncA       = 0x1b39u; // OTG0_OTG_V_SYNC_A
constexpr uint32_t kSeg2Otg0VSyncACntl   = 0x1b3au; // OTG0_OTG_V_SYNC_A_CNTL
constexpr uint32_t kSeg2Otg0Control      = 0x1b43u; // OTG0_OTG_CONTROL (MASTER_EN[0], DIS_PT[9:8], CUR_EN[16])
constexpr uint32_t kSeg2Otg0Status       = 0x1b49u; // OTG0_OTG_STATUS (abs 0x5009; V_BLANK[0], V_ACTIVE_DISP[1])
constexpr uint32_t kSeg2Otg0StatusPos    = 0x1b4au; // OTG0_OTG_STATUS_POSITION (abs 0x500a)
constexpr uint32_t kSeg2Otg0StatusFrame  = 0x1b4du; // OTG0_OTG_STATUS_FRAME_COUNT (abs 0x500d)
constexpr uint32_t kSeg2Otg0DbCtrl       = 0x1b5cu; // OTG0_OTG_DOUBLE_BUFFER_CONTROL (abs 0x501c)
constexpr uint32_t kSeg2Otg0ClkCtrl      = 0x1b84u; // OTG0_OTG_CLOCK_CONTROL (EN[0], GATE_DIS[1], CLK_ON[8], BUSY[16])
constexpr uint32_t kSeg2Otg0VStartup     = 0x1b85u; // OTG0_OTG_VSTARTUP_PARAM (abs 0x5045)
constexpr uint32_t kSeg2Otg0VUpdate      = 0x1b86u; // OTG0_OTG_VUPDATE_PARAM (abs 0x5046)
constexpr uint32_t kSeg2Otg0VReady       = 0x1b87u; // OTG0_OTG_VREADY_PARAM (abs 0x5047)
constexpr uint32_t kSeg2Otg0MasterLock   = 0x1b89u; // OTG0_OTG_MASTER_UPDATE_LOCK (abs 0x5049)
constexpr uint32_t kSeg2Otg0PipeUpd      = 0x1b9eu; // OTG0_OTG_PIPE_UPDATE_STATUS (abs 0x505e)
constexpr uint32_t kSeg2Otg0PstateReg    = 0x1b9fu; // OTG0_OTG_PSTATE_REGISTER (abs 0x505f)
constexpr uint32_t kSeg2OtgStride        = 0x0080u;

constexpr uint32_t kSeg2OdmMemPwrCtrl2 = rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2;
constexpr bool is_read_hazard_seg(uint32_t segIdx, uint32_t off) {
	return rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(segIdx, off);
}

constexpr uint32_t kSeg2Dig0StreamMap    = 0x1f0du; // DIG0_STREAM_MAPPER_CONTROL (stride 1)
constexpr uint32_t kSeg2Vpg0AccessCtrl   = 0x2068u; // VPG0_VPG_GENERIC_PACKET_ACCESS_CTRL (stride 0x124)
constexpr uint32_t kSeg2Vpg0PacketData   = 0x2069u; // VPG0_VPG_GENERIC_PACKET_DATA
constexpr uint32_t kSeg2Vpg0ImmUpdate    = 0x206bu; // VPG0_VPG_GSP_IMMEDIATE_UPDATE_CTRL
constexpr uint32_t kSeg2Vpg0Status       = 0x206cu; // VPG0_VPG_GENERIC_STATUS
constexpr uint32_t kSeg2Vpg0MemPwr       = 0x206du; // VPG0_VPG_MEM_PWR (LIGHT_SLEEP_DIS[0], FORCE[4], STATE[8])

constexpr uint32_t kSeg2Dig0FeCntl       = 0x2093u; // DIG0_DIG_FE_CNTL (stride 0x124)
constexpr uint32_t kSeg2Dig0FeClkCntl    = 0x2094u; // DIG0_DIG_FE_CLK_CNTL
constexpr uint32_t kSeg2Dig0FeEnCntl     = 0x2095u; // DIG0_DIG_FE_EN_CNTL
constexpr uint32_t kSeg2Dig0ClockPattern = 0x2098u; // DIG0_DIG_CLOCK_PATTERN
constexpr uint32_t kSeg2Dig0FifoCtrl0    = 0x209bu; // DIG0_DIG_FIFO_CTRL0
constexpr uint32_t kSeg2Dig0HdmiControl  = 0x209eu; // DIG0_HDMI_CONTROL
constexpr uint32_t kSeg2Dig0AfmtCntl     = 0x20bau; // DIG0_AFMT_CNTL (AFMT_AUDIO_CLOCK_EN bit 0)
constexpr uint32_t kSeg2Dig0BeClkCntl    = 0x20bbu; // DIG0_DIG_BE_CLK_CNTL
constexpr uint32_t kSeg2Dig0BeCntl       = 0x20bcu; // DIG0_DIG_BE_CNTL
constexpr uint32_t kSeg2Dig0BeEnCntl     = 0x20bdu; // DIG0_DIG_BE_EN_CNTL
constexpr uint32_t kSeg2Dp0LinkCntl      = 0x211eu; // DP0_DP_LINK_CNTL
constexpr uint32_t kSeg2Dp0PixelFormat   = 0x211fu; // DP0_DP_PIXEL_FORMAT
constexpr uint32_t kSeg2Dp0MsaColorim    = 0x2120u; // DP0_DP_MSA_COLORIMETRY
constexpr uint32_t kSeg2Dp0Config        = 0x2121u; // DP0_DP_CONFIG
constexpr uint32_t kSeg2Dp0VidStreamCntl = 0x2122u; // DP0_DP_VID_STREAM_CNTL
constexpr uint32_t kSeg2Dp0SteerFifo     = 0x2123u; // DP0_DP_STEER_FIFO
constexpr uint32_t kSeg2Dp0MsaMisc       = 0x2124u; // DP0_DP_MSA_MISC
constexpr uint32_t kSeg2Dp0DphyIntCtrl   = 0x2125u; // DP0_DP_DPHY_INTERNAL_CTRL
constexpr uint32_t kSeg2Dp0VidTiming     = 0x2126u; // DP0_DP_VID_TIMING
constexpr uint32_t kSeg2Dp0VidN          = 0x2127u; // DP0_DP_VID_N
constexpr uint32_t kSeg2Dp0VidM          = 0x2128u; // DP0_DP_VID_M
constexpr uint32_t kSeg2Dp0LinkFraming   = 0x2129u; // DP0_DP_LINK_FRAMING_CNTL
constexpr uint32_t kSeg2Dp0DphyCntl      = 0x212du; // DP0_DP_DPHY_CNTL (FEC bits 4/5/6, BYPASS bit 16)
constexpr uint32_t kSeg2Dp0TrainPatSel   = 0x212eu; // DP0_DP_DPHY_TRAINING_PATTERN_SEL
constexpr uint32_t kSeg2Dp0DphyPrbsCntl  = 0x2133u; // DP0_DP_DPHY_PRBS_CNTL
constexpr uint32_t kSeg2Dp0ScramCntl     = 0x2134u; // DP0_DP_DPHY_SCRAM_CNTL
constexpr uint32_t kSeg2Dp0SecCntl       = 0x2141u; // DP0_DP_SEC_CNTL
constexpr uint32_t kSeg2Dp0MsaParam1     = 0x2162u; // DP0_DP_MSA_TIMING_PARAM1 (DP1 = 0x5746)
constexpr uint32_t kSeg2Dp0MsaParam2     = 0x2163u; // DP0_DP_MSA_TIMING_PARAM2
constexpr uint32_t kSeg2Dp0MsaParam3     = 0x2164u; // DP0_DP_MSA_TIMING_PARAM3
constexpr uint32_t kSeg2Dp0MsaParam4     = 0x2165u; // DP0_DP_MSA_TIMING_PARAM4
constexpr uint32_t kSeg2Dp0SecCntl2      = 0x2169u; // DP0_DP_SEC_CNTL2 (GSP11_PPS)
constexpr uint32_t kSeg2Dp0MsaVbidMisc   = 0x2170u; // DP0_DP_MSA_VBID_MISC (VBID6_LINE_REF[15], LINE_NUM[31:16])
constexpr uint32_t kSeg2Dp0Gsp11Cntl     = 0x2177u; // DP0_DP_GSP11_CNTL
constexpr uint32_t kSeg2DigStride        = 0x0124u;

constexpr uint32_t kSeg2DscTop0Ctrl      = 0x3000u; // DSC_TOP0_DSC_TOP_CONTROL (stride 0x5c)
constexpr uint32_t kSeg2Dsccif0Cfg0      = 0x3005u; // DSCCIF0_DSCCIF_CONFIG0
constexpr uint32_t kSeg2Dscc0Cfg0        = 0x300au; // DSCC0_DSCC_CONFIG0
constexpr uint32_t kSeg2Dscc0Cfg1        = 0x300bu; // DSCC0_DSCC_CONFIG1
constexpr uint32_t kSeg2Dscc0Status      = 0x300du; // DSCC0_DSCC_STATUS
constexpr uint32_t kSeg2Dscc0Pps0        = 0x3012u; // DSCC0_DSCC_PPS_CONFIG0..22
constexpr uint32_t kSeg2DscStride        = 0x005cu;

enum class LinkTier : uint32_t {
	Unsupported = 0u,
	Current8bpc = 1u, // Keep current boot link rate, 8 bpc RGB uncompressed
	Hbr3_8bpc   = 2u, // Retrain 4-lane HBR3 (0x1e), 8 bpc RGB uncompressed
	Hbr3_Dsc12  = 3u, // Retrain 4-lane HBR3 (0x1e) + FEC + DSC 1.2a
	Uhbr10      = 4u, // DP 2.0/2.1 128b/132b UHBR10 (0x01) uncompressed
	Uhbr13_5    = 5u, // DP 2.0/2.1 128b/132b UHBR13.5 (0x04) uncompressed
	Uhbr20      = 6u, // DP 2.0/2.1 128b/132b UHBR20 (0x02) uncompressed
	Uhbr_Dsc12  = 7u, // DP 2.0/2.1 128b/132b UHBR + DSC 1.2a
};

enum Status : uint32_t {
	kOk = 0u,
	kInvalid = 1u,
	kUnsupported = 2u,
	kClockFailed = 3u,
	kBlankTimeout = 4u,
	kLinkTrainFailed = 5u,
	kLockTimeout = 6u,
	kResyncFailed = 7u,
	kUnblankTimeout = 8u,
	kRateMismatch = 9u,
	kUnderflow = 10u,
};

struct ModePlan {
	LinkTier tier;
	uint8_t bpc;              // Selected link color depth: 8, 10, or 12 bpc (0 if Unsupported)
	uint8_t targetLinkRate;   // DPCD link BW code (0x06..0x1e for 8b/10b; 0x01/0x04/0x02 for UHBR)
	uint8_t targetLanes;      // 1, 2, or 4
	bool useDsc;
	bool useFec;
	bool dscBlockPred;        // DPCD 0x0066 bit 0
	uint32_t dscVersionMinor; // 1 = DSC 1.1, 2 = DSC 1.2
	uint32_t dscSlicesH;      // 1, 2, 4, or 8 horizontal slices when useDsc
	uint32_t dscSliceHeight;  // e.g. 108 for 2160p
	uint32_t dscBppX16;       // e.g. 12 * 16 = 192 (12.0 bpp)
	uint32_t dscLineBufDepth; // min(sink, kDcn41MaxLineBufDepth)
	uint32_t needDispClkKhz;
	uint32_t needDppClkKhz;
	bool useOdmCombine { false };
	bool useUhbr { false };
};

// Per-connection degraded link ceiling (cleared on HPD replug / S3 resume) so marginal cables
// do not repeatedly thrash failed high-rate tiers on subsequent modesets or short-pulse recovery.
struct DegradedLinkCap {
	bool active { false };
	uint8_t maxCoding { 0u };     // 1 = 8b/10b only, 2 = 128b/132b allowed up to maxRateKbps
	uint32_t maxRateKbps { 0u };  // Per-lane raw bit rate ceiling in kbps
	uint8_t maxLanes { 0u };      // 0 = no limit; set once a link only trained on fewer lanes

	void reset() {
		maxLanes = 0u;
		active = false;
		maxCoding = 0u;
		maxRateKbps = 0u;
	}

	void recordFailure(bool wasUhbr, uint8_t failedRateCode) {
		const uint32_t failedKbps = rdna4aux::linkCodeToRateKbps(failedRateCode);
		if (failedKbps == 0u) return;
		uint8_t nextCoding = wasUhbr ? 2u : 1u;
		uint32_t nextMaxKbps = 0u;
		if (wasUhbr) {
			if (failedKbps >= 20000000u)      { nextCoding = 2u; nextMaxKbps = 13500000u; }
			else if (failedKbps >= 13500000u) { nextCoding = 2u; nextMaxKbps = 10000000u; }
			else                              { nextCoding = 1u; nextMaxKbps = 8100000u;  }
		} else {
			if (failedKbps >= 8100000u)       nextMaxKbps = 5400000u;
			else if (failedKbps >= 5400000u)  nextMaxKbps = 2700000u;
			else                              nextMaxKbps = 1620000u;
		}
		if (!active || nextCoding < maxCoding ||
		    (nextCoding == maxCoding && nextMaxKbps < maxRateKbps)) {
			active = true;
			maxCoding = nextCoding;
			maxRateKbps = nextMaxKbps;
		}
	}

	// Every rate failed on all lanes but this one works on `lanes`: a lane is broken, not the rate.
	void recordReducedLanes(uint8_t lanes, uint8_t rateCode) {
		active = true;
		maxCoding = 1u;
		maxRateKbps = rdna4aux::linkCodeToRateKbps(rateCode);
		maxLanes = lanes;
	}

	bool allows(bool isUhbr, uint8_t rateCode) const {
		if (!active) return true;
		if (isUhbr && maxCoding < 2u) return false;
		const uint32_t kbps = rdna4aux::linkCodeToRateKbps(rateCode);
		return kbps > 0u && kbps <= maxRateKbps;
	}
};

struct LinkFallbackLadder {
	static constexpr size_t kMaxRungs = 10u; // 1 primary, 3 UHBR, 4 8b/10b rates, 2 lane counts
	ModePlan rungs[kMaxRungs] {};
	size_t count { 0u };
	size_t firstReducedLaneRung { kMaxRungs };
};

// DCN 4.01 DP_PIXEL_FORMAT.UNCOMPRESSED_COMPONENT_DEPTH[10:8]: 6/8/10/12/16 bpc -> 0/1/2/3/4.
inline uint32_t dpComponentDepthCode(uint8_t bpc) {
	switch (bpc) {
		case 6u:  return 0u;
		case 8u:  return 1u;
		case 10u: return 2u;
		case 12u: return 3u;
		case 16u: return 4u;
		default:  return 1u;
	}
}

inline uint8_t decodeDpPixelFormatBpc(uint32_t dpPixelFormat) {
	if (dpPixelFormat == 0xffffffffu) return 8u;
	switch ((dpPixelFormat >> 8) & 0x07u) {
		case 0u: return 6u;
		case 1u: return 8u;
		case 2u: return 10u;
		case 3u: return 12u;
		case 4u: return 16u;
		default: return 8u;
	}
}

// Mask 0x00010731 covers PIXEL_ENCODING_TYPE[0], UNCOMPRESSED_PIXEL_FORMAT[5:4] (0=RGB444),
// UNCOMPRESSED_COMPONENT_DEPTH[10:8], and COMPRESSED_PIXEL_FORMAT[16] (0=RGB).
inline uint32_t dpPixelFormatValue(uint32_t prev, uint8_t bpc, bool dsc) {
	return (prev & ~0x00010731u) | (dsc ? 1u : 0u) | (dpComponentDepthCode(bpc) << 8);
}

// DP MSA MISC0 bits [7:5] color depth (full-range sRGB, synchronous clock bit 0 preserved in caller).
inline uint32_t msaMisc0(uint8_t bpc) {
	switch (bpc) {
		case 6u:  return 0x00u;
		case 8u:  return 0x20u;
		case 10u: return 0x40u;
		case 12u: return 0x60u;
		case 16u: return 0x80u;
		default:  return 0x20u;
	}
}

inline uint32_t dpMsaColorimetryValue(uint32_t prev, uint8_t bpc) {
	return (prev & ~0xff000000u) | (msaMisc0(bpc) << 24);
}

// Linux dc_resource default FMT_BIT_DEPTH_CONTROL (0x1841):
// SPATIAL8 (depth=1) for 8 bpc, SPATIAL10 (depth=2) for 10 bpc, disabled for >=12 bpc.
// Omit FMT_RGB_RANDOM_ENABLE (bit 14) on non-RGB (e.g. YCbCr 4:2:0) outputs to avoid
// chroma dither speckle before subsampling.
inline uint32_t fmtBitDepthControl(uint8_t bpc, bool isRgb = true) {
	const uint32_t spatialBase = (1u << 8) | (isRgb ? (1u << 14) : 0u) | (1u << 15);
	if (bpc >= 12u) return 0u;
	if (bpc >= 10u) return spatialBase | (2u << 11); // SPATIAL10 (0x0000d100 RGB, 0x00009100 YCbCr)
	if (bpc <= 6u)  return 0x00000023u | spatialBase; // TRUNCATE10_ROUND + SPATIAL6
	return spatialBase | (1u << 11); // SPATIAL8 (0x0000c900 RGB, 0x00008900 YCbCr)
}

// Linux dcn10_opp.c::opp1_set_dyn_expansion (used by DCN 4.01 via dcn20_opp_funcs):
// FMT_DYNAMIC_EXP_EN = bit 0, FMT_DYNAMIC_EXP_MODE = bit 4 (1 = 8->12b, 0 = 10/12->12b).
// Enabled for DP / HDMI / HDMI FRL at 8, 10, or 12 bpc; disabled (0) for DVI or <=6 bpc.
inline uint32_t fmtDynamicExpControl(uint8_t bpc, bool isDvi = false) {
	if (isDvi) return 0u;
	if (bpc >= 10u) return 0x00000001u; // EN=1, MODE=0 (10/12->12 bit)
	if (bpc >= 8u)  return 0x00000011u; // EN=1, MODE=1 (8->12 bit)
	return 0u;
}

inline uint8_t normalizeLinkBpc(uint8_t bpc) {
	if (bpc >= 12u) return 12u;
	if (bpc >= 10u) return 10u;
	if (bpc == 6u)  return 6u;
	return 8u;
}

struct DscParams {
	uint32_t picWidth;
	uint32_t picHeight;
	uint32_t sliceWidth;
	uint32_t sliceHeight;
	uint32_t numSlicesH;
	uint32_t numSlicesV;
	uint32_t bpc;
	uint32_t bppX16;
	uint32_t lineBufDepth;
	uint32_t dscVersionMinor;   // 1 = DSC 1.1, 2 = DSC 1.2 (0 defaults to 2)
	bool blockPredEnable;       // DPCD 0x0066 bit 0
	uint32_t sliceChunkSize;
	uint32_t initialXmitDelay;
	uint32_t initialDecDelay;
	uint32_t initialScaleValue;
	uint32_t scaleIncrementInterval;
	uint32_t scaleDecrementInterval;
	uint32_t firstLineBpgOffset;
	uint32_t nflBpgOffset;
	uint32_t sliceBpgOffset;
	uint32_t initialOffset;
	uint32_t finalOffset;
	uint32_t flatnessMinQp;
	uint32_t flatnessMaxQp;
	uint32_t rcModelSize;
	uint32_t rcEdgeFactor;
	uint32_t rcQuantIncrLimit0;
	uint32_t rcQuantIncrLimit1;
	uint32_t rcTgtOffsetHi;
	uint32_t rcTgtOffsetLo;
	uint32_t rcBufferModelSize; // rc_bits for DSCC_CONFIG1
	uint32_t optcBytesPerPixel; // u3.28 fixed point for OPTC_DSC_BYTES_PER_PIXEL
	uint8_t rcBufThresh[14];
	uint8_t rangeMinQp[15];
	uint8_t rangeMaxQp[15];
	int8_t rangeBpgOffset[15];
};

// Single-DSCC DCN 4.01 hardware ceilings (dcn401_dsc).
constexpr uint32_t kDcn41MaxLineBufDepth = 13u;
constexpr uint32_t kDcn41MaxSliceWidth   = 5120u;

// VESA DSC 1.2a PPS byte 3[3:0] and DSCC_PPS_CONFIG0[27:24]: 16-bit line buffer encodes as 0.
inline uint32_t encodeDscLineBufDepth(uint32_t bits) {
	return (bits == 16u) ? 0u : (bits & 0x0fu);
}

struct DscSinkStatic {
	uint32_t dscVersionMinor;       // 1 = DSC 1.1, 2 = DSC 1.2
	uint32_t lineBufDepth;          // min(sink, kDcn41MaxLineBufDepth)
	uint32_t peakThroughputMps;     // per-slice Mode 0 throughput (MP/s)
	uint32_t maxSlicesSingleEngine; // highest sink-supported count in {4, 2, 1}
	uint32_t maxSinkSlices;         // highest sink-supported count in DPCD 0x0064/0x006D
	uint64_t rcBufBits;             // sink per-slice RC buffer capacity in bits
	bool blockPredEnable;           // DPCD 0x0066 bit 0
};

// Effective single-DSCC pixel-clock ceiling (Hz) for 1:1 single-pipe DSC (1, 2, or 4 slices).
// Strict peakMps * slices on <=4-slice sinks; on >4-slice decoders (e.g. 8-slice 340 MP/s =
// 2720 MP/s total sink capacity), allows 10% blanking overhead on 4 slices so active pixel rate
// stays <= peakMps/slice (e.g. 4K@160 1408 MHz stays on 1 DSCC without needing ODM).
// Modes above this ceiling (>1500 MHz / 4K240) transition automatically to 2:1 ODM 8-slice DSC
// via odmDscPeakHz() / chooseOdmDscSlicesH().
inline uint64_t singleEngineDscPeakHz(uint32_t peakMps, uint32_t singleEngineSlices, uint32_t maxSinkSlices) {
	const uint64_t baseHz = static_cast<uint64_t>(peakMps) * 1000000ULL * static_cast<uint64_t>(singleEngineSlices);
	if (singleEngineSlices == 4u && maxSinkSlices > 4u) {
		const uint64_t totalSinkHz = static_cast<uint64_t>(peakMps) * 1000000ULL * static_cast<uint64_t>(maxSinkSlices);
		const uint64_t tolHz = (baseHz * 110ULL) / 100ULL;
		return (tolHz < totalSinkHz) ? tolHz : totalSinkHz;
	}
	return baseHz;
}

// Effective 2:1 ODM combine dual-DSCC pixel-clock ceiling (Hz) for 2, 4, or 8 horizontal slices
// (2 DSCC engines x 1..4 slices/engine). Strict peakMps * slices on <=8-slice sinks (e.g.
// 8 slices x 340 MP/s = 2720 MHz, covering 4K@240 ~2100-2400 MHz); on >8-slice sinks (10/12/16
// slices), allows 10% blanking overhead on 8 slices capped at total sink throughput.
inline uint64_t odmDscPeakHz(uint32_t peakMps, uint32_t odmSlices, uint32_t maxSinkSlices) {
	if (odmSlices == 0u || (odmSlices & 1u) != 0u || odmSlices > 8u) return 0ULL;
	const uint64_t baseHz = static_cast<uint64_t>(peakMps) * 1000000ULL * static_cast<uint64_t>(odmSlices);
	if (odmSlices == 8u && maxSinkSlices > 8u) {
		const uint64_t totalSinkHz = static_cast<uint64_t>(peakMps) * 1000000ULL * static_cast<uint64_t>(maxSinkSlices);
		const uint64_t tolHz = (baseHz * 110ULL) / 100ULL;
		return (tolHz < totalSinkHz) ? tolHz : totalSinkHz;
	}
	return baseHz;
}

struct DscValidatedConfig {
	uint32_t dscVersionMinor; // 1 = DSC 1.1, 2 = DSC 1.2
	uint32_t slicesH;         // 1, 2, or 4
	uint32_t sliceHeight;
	uint32_t bpc;
	uint32_t bppX16;
	uint32_t lineBufDepth;    // min(sink, kDcn41MaxLineBufDepth)
	bool blockPredEnable;
};

// Choose horizontal slice count supported by sink DPCD 0x0064/0x006C (and 0x006B when pixelClockHz > 0)
// within single-DSCC DCN 4.01 limits (1, 2, or 4 slices; max slice width 5120 px). Returns 0 if unsupported.
inline uint32_t chooseDscSlicesH(uint32_t width, const rdna4aux::DpcdCaps &dpcd,
                                 uint64_t pixelClockHz = 0ULL) {
	if (!width) return 0u;
	const uint32_t sinkMaxSliceW = rdna4aux::dscMaxSliceWidthPx(dpcd.dscMaxSliceWidth);
	const uint32_t maxSliceW = (sinkMaxSliceW < kDcn41MaxSliceWidth) ? sinkMaxSliceW : kDcn41MaxSliceWidth;
	const uint32_t peakMps = rdna4aux::dscPeakThroughputMode0Mps(dpcd.dscPeakThroughput0, dpcd.dscRcBufBlkSize);
	const uint32_t maxSinkSlices = rdna4aux::dscMaxSinkSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2);
	if (pixelClockHz > 0ULL && peakMps == 0u) return 0u;

	static constexpr uint32_t kCandidates[] = { 4u, 2u, 1u };
	for (uint32_t slices : kCandidates) {
		if ((width % slices) != 0u) continue;
		if (!rdna4aux::dscSinkSupportsSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2, slices)) continue;
		const uint32_t sliceW = width / slices;
		if (sliceW == 0u || sliceW > maxSliceW) continue;
		if (pixelClockHz > 0ULL) {
			const uint64_t capHz = singleEngineDscPeakHz(peakMps, slices, maxSinkSlices);
			if (pixelClockHz > capHz) continue;
		}
		return slices;
	}
	return 0u;
}

// Choose even horizontal slice count (8, 4, or 2) for 2:1 ODM combine (2 DSCC engines, 1..4 slices each).
inline uint32_t chooseOdmDscSlicesH(uint32_t width, const rdna4aux::DpcdCaps &dpcd,
                                    uint64_t pixelClockHz = 0ULL) {
	if (!width || (width & 1u) != 0u) return 0u;
	const uint32_t sinkMaxSliceW = rdna4aux::dscMaxSliceWidthPx(dpcd.dscMaxSliceWidth);
	const uint32_t maxSliceW = (sinkMaxSliceW < kDcn41MaxSliceWidth) ? sinkMaxSliceW : kDcn41MaxSliceWidth;
	const uint32_t peakMps = rdna4aux::dscPeakThroughputMode0Mps(dpcd.dscPeakThroughput0, dpcd.dscRcBufBlkSize);
	const uint32_t maxSinkSlices = rdna4aux::dscMaxSinkSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2);
	if (pixelClockHz > 0ULL && peakMps == 0u) return 0u;

	static constexpr uint32_t kOdmCandidates[] = { 8u, 4u, 2u };
	for (uint32_t slices : kOdmCandidates) {
		if ((width % slices) != 0u) continue;
		if (!rdna4aux::dscSinkSupportsSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2, slices)) continue;
		const uint32_t sliceW = width / slices;
		if (sliceW == 0u || sliceW > maxSliceW) continue;
		if (pixelClockHz > 0ULL) {
			const uint64_t capHz = odmDscPeakHz(peakMps, slices, maxSinkSlices);
			if (pixelClockHz > capHz) continue;
		}
		return slices;
	}
	return 0u;
}

inline uint32_t chooseDscSliceHeight(uint32_t height) {
	static constexpr uint32_t kPreferred[] = { 108u, 120u, 96u, 72u, 60u, 48u, 36u, 32u, 16u, 8u };
	for (uint32_t h : kPreferred) {
		if (h <= height && (height % h) == 0u) return h;
	}
	return 8u;
}

inline int dscBppTableIndex(uint32_t bppX16) {
	switch (bppX16) {
		case 8u * 16u:  return 0;
		case 10u * 16u: return 1;
		case 12u * 16u: return 2;
		case 15u * 16u: return 3;
		default:        return -1;
	}
}

inline bool computeDscParams(uint32_t picW, uint32_t picH,
                             uint32_t numSlicesH, uint32_t sliceH,
                             uint32_t sinkLineBufDepthBits,
                             DscParams *out,
                             bool blockPredEnable = true,
                             uint32_t dscVersionMinor = 2u,
                             uint32_t bpc = 8u,
                             uint32_t bppX16 = 12u * 16u);

// Validate static sink RGB DSC capabilities (DPCD 0x0060..0x006F) for a target bpc and bppX16.
// Zero-field policy per VESA DP 1.4:
//   - 0x0062/0x0063: 0 is valid ((reg+1) * block bytes); 1 KiB (8192 bits) fails the >8192-bit RC gate.
//   - 0x0065: 0 decodes to 9 bits (0..7 -> 9..16, 8 -> 8, 9..15 invalid).
//   - 0x0066: 0 disables block prediction rather than rejecting DSC.
//   - 0x006C: 0 means unspecified -> DP 1.4 baseline 2560 px; non-zero enforces reg * 320 px.
//   - 0x006F: 0 decodes to 1/16 bpp increment (0..4 valid, 5..7 invalid).
//   - 0x0060/0x0061/0x0064/0x0069/0x006A/0x006B: 0 means unsupported -> rejected fail-closed.
inline bool validateDscSinkStatic(const rdna4aux::DpcdCaps &dpcd,
                                  uint32_t bpc, uint32_t bppX16,
                                  DscSinkStatic *out = nullptr,
                                  bool allowOdmSlices = false) {
	if (!dpcd.valid || !dpcd.dscSupported) return false;
	const uint8_t revMajor = rdna4aux::dscMajorRev(dpcd.dscRev);
	const uint8_t revMinor = rdna4aux::dscMinorRev(dpcd.dscRev);
	if (revMajor != 1u || revMinor < 1u) return false;
	if (!rdna4aux::dscSupportsRgb(dpcd.dscColorFormatCap)) return false;
	if (!rdna4aux::dscSupportsBpc(dpcd.dscColorDepthCap, bpc)) return false;

	const uint32_t sinkLbBits = rdna4aux::dscLineBufDepthBits(dpcd.dscLineBufDepth);
	if (sinkLbBits < 8u) return false;

	const uint32_t peakMps = rdna4aux::dscPeakThroughputMode0Mps(dpcd.dscPeakThroughput0, dpcd.dscRcBufBlkSize);
	if (peakMps == 0u) return false;

	const uint32_t bppStepX16 = rdna4aux::dscBppIncrementX16(dpcd.dscMinBppInc);
	if (bppStepX16 == 0u || bppX16 < 8u * 16u || bppX16 >= bpc * 3u * 16u ||
	    (bppX16 % bppStepX16) != 0u) {
		return false;
	}

	const uint64_t rcBufBits = static_cast<uint64_t>(
	    rdna4aux::dscRcBufBytes(dpcd.dscRcBufBlkSize, dpcd.dscRcBufSize)) * 8ULL;
	if (rcBufBits <= 8192ULL) return false;

	uint32_t maxSlices = 0u;
	if (rdna4aux::dscSinkSupportsSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2, 4u)) maxSlices = 4u;
	else if (rdna4aux::dscSinkSupportsSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2, 2u)) maxSlices = 2u;
	else if (rdna4aux::dscSinkSupportsSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2, 1u)) maxSlices = 1u;
	const bool supports8 = allowOdmSlices && rdna4aux::dscSinkSupportsSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2, 8u);
	if (maxSlices == 0u && !supports8) return false;
	const uint32_t maxSinkSlices = rdna4aux::dscMaxSinkSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2);

	if (out) {
		out->dscVersionMinor = (revMinor == 1u) ? 1u : 2u;
		out->lineBufDepth = (sinkLbBits > kDcn41MaxLineBufDepth) ? kDcn41MaxLineBufDepth : sinkLbBits;
		out->peakThroughputMps = peakMps;
		out->maxSlicesSingleEngine = maxSlices;
		out->maxSinkSlices = maxSinkSlices;
		out->rcBufBits = rcBufBits;
		out->blockPredEnable = (dpcd.dscBlockPred & 0x01u) != 0u;
	}
	return true;
}

// Validate sink DPCD 0x0060..0x006F capabilities against a concrete timing, bpc (8/10/12), and bppX16.
inline bool validateDscSinkCaps(const rdna4edidmodes::DetailedTiming &t,
                                const rdna4aux::DpcdCaps &dpcd,
                                uint32_t bpc, uint32_t bppX16,
                                DscValidatedConfig *out = nullptr,
                                bool useOdmSlices = false) {
	if (!t.width || !t.height || !t.pixelClockHz) return false;
	DscSinkStatic stat {};
	if (!validateDscSinkStatic(dpcd, bpc, bppX16, &stat, useOdmSlices)) return false;

	const uint32_t slicesH = useOdmSlices
	                             ? chooseOdmDscSlicesH(t.width, dpcd, t.pixelClockHz)
	                             : chooseDscSlicesH(t.width, dpcd, t.pixelClockHz);
	if (slicesH == 0u) return false;
	const uint32_t sliceH = chooseDscSliceHeight(t.height);
	if (sliceH == 0u || (t.height % sliceH) != 0u) return false;

	uint64_t requiredRcBits = 0ULL;
	if ((bpc == 8u || bpc == 10u || bpc == 12u) && dscBppTableIndex(bppX16) >= 0) {
		DscParams check {};
		if (!computeDscParams(t.width, t.height, slicesH, sliceH, stat.lineBufDepth,
		                      &check, stat.blockPredEnable, stat.dscVersionMinor, bpc, bppX16)) {
			return false;
		}
		requiredRcBits = check.rcBufferModelSize;
	} else {
		const uint32_t sliceW = t.width / slicesH;
		const uint32_t groupsPerLine = (sliceW + 2u) / 3u;
		requiredRcBits = 8192ULL + static_cast<uint64_t>(groupsPerLine) * 12ULL;
	}
	if (requiredRcBits > stat.rcBufBits) return false;

	if (out) {
		out->dscVersionMinor = stat.dscVersionMinor;
		out->slicesH = slicesH;
		out->sliceHeight = sliceH;
		out->bpc = bpc;
		out->bppX16 = bppX16;
		out->lineBufDepth = stat.lineBufDepth;
		out->blockPredEnable = stat.blockPredEnable;
	}
	return true;
}

inline uint8_t clamp8b10bRate(uint8_t rate) {
	if (rate >= 0x1eu) return 0x1eu;
	if (rate >= 0x14u) return 0x14u;
	if (rate >= 0x0au) return 0x0au;
	if (rate >= 0x06u) return 0x06u;
	return 0u;
}

inline uint8_t clampDpLanes(uint8_t lanes) {
	if (lanes >= 4u) return 4u;
	if (lanes >= 2u) return 2u;
	if (lanes >= 1u) return 1u;
	return 0u;
}

inline uint8_t effectiveMax8b10bRate(const rdna4aux::DpcdCaps &dpcd,
                                     uint8_t fallbackRate = 0u) {
	const uint8_t base = (dpcd.valid && dpcd.maxLinkRate != 0u && dpcd.maxLinkRate != 0xffu)
	                         ? dpcd.maxLinkRate
	                         : fallbackRate;
	const uint8_t ext = (dpcd.valid && dpcd.extMaxLinkRate != 0u && dpcd.extMaxLinkRate != 0xffu)
	                        ? dpcd.extMaxLinkRate
	                        : 0u;
	uint8_t best = (ext > base) ? ext : base;
	// A link repeater can be slower than the sink behind it.
	if (dpcd.valid && dpcd.lttprPresent && dpcd.lttprMaxLinkRate >= 0x06u &&
	    dpcd.lttprMaxLinkRate < best) {
		best = dpcd.lttprMaxLinkRate;
	}
	return clamp8b10bRate(best);
}

inline uint8_t effectiveMaxLanes(const rdna4aux::DpcdCaps &dpcd,
                                 uint8_t fallbackLanes = 0u) {
	const uint8_t base = (dpcd.valid && dpcd.maxLaneCount != 0u && dpcd.maxLaneCount != 0xffu)
	                         ? dpcd.maxLaneCount
	                         : fallbackLanes;
	const uint8_t ext = (dpcd.valid && dpcd.extMaxLaneCount != 0u && dpcd.extMaxLaneCount != 0xffu)
	                        ? dpcd.extMaxLaneCount
	                        : 0u;
	uint8_t lanes = clampDpLanes((ext > base) ? ext : base);
	if (dpcd.valid && dpcd.lttprPresent && dpcd.lttprMaxLaneCount >= 1u &&
	    dpcd.lttprMaxLaneCount < lanes) {
		lanes = clampDpLanes(dpcd.lttprMaxLaneCount);
	}
	return lanes;
}

inline uint8_t nextLowerDpRate(uint8_t rate) {
	if (rate >= 0x1eu) return 0x14u;
	if (rate >= 0x14u) return 0x0au;
	if (rate >= 0x0au) return 0x06u;
	return 0u;
}

inline bool linkFitsBandwidth(uint8_t rateCode, uint8_t lanes, uint64_t requiredKbps,
                              uint64_t marginNum, uint64_t marginDen, bool fecOverhead) {
	uint64_t cap = rdna4aux::payloadKbps8b10b(rateCode, lanes);
	if (cap == 0ULL) return false;
	if (fecOverhead) cap = (cap * 97ULL) / 100ULL;
	return requiredKbps * marginNum <= cap * marginDen;
}

// Select the minimum link rate (and fewest lanes at that rate) within sink DPCD caps that carries requiredKbps.
inline bool selectMinDpLink(uint64_t requiredKbps, uint64_t marginNum, uint64_t marginDen,
                            bool fecOverhead, uint8_t maxRate, uint8_t maxLanes,
                            uint8_t *outRate, uint8_t *outLanes) {
	const uint8_t capRate = clamp8b10bRate(maxRate);
	const uint8_t capLanes = clampDpLanes(maxLanes);
	if (!capRate || !capLanes) return false;
	static constexpr uint8_t kRates[4] = { 0x06u, 0x0au, 0x14u, 0x1eu };
	static constexpr uint8_t kLanes[3] = { 1u, 2u, 4u };
	for (uint8_t rate : kRates) {
		if (rate > capRate) break;
		for (uint8_t lanes : kLanes) {
			if (lanes > capLanes) break;
			if (linkFitsBandwidth(rate, lanes, requiredKbps, marginNum, marginDen, fecOverhead)) {
				if (outRate) *outRate = rate;
				if (outLanes) *outLanes = lanes;
				return true;
			}
		}
	}
	return false;
}

inline LinkTier uhbrTierForRate(uint8_t rateCode) {
	switch (rateCode) {
		case rdna4aux::kDpLinkRateUhbr10:   return LinkTier::Uhbr10;
		case rdna4aux::kDpLinkRateUhbr13_5: return LinkTier::Uhbr13_5;
		case rdna4aux::kDpLinkRateUhbr20:   return LinkTier::Uhbr20;
		default:                            return LinkTier::Unsupported;
	}
}

inline bool uhbrLinkFitsBandwidth(uint8_t rateCode, uint8_t lanes, uint64_t requiredKbps,
                                  uint64_t marginNum, uint64_t marginDen) {
	const uint64_t cap = rdna4aux::payloadKbps128b132b(rateCode, lanes);
	if (cap == 0ULL || requiredKbps == 0ULL) return false;
	if (requiredKbps * marginNum > cap * marginDen) return false;
	return rdna4uhbr::computeUhbrPayloadSlots(requiredKbps, rateCode, lanes).valid;
}

// Select the minimum sink-advertised UHBR rate (and fewest lanes) carrying requiredKbps.
// Strictly fail-closed: only rates explicitly advertised in validatedUhbrRatesMask(dpcd).
inline bool selectMinUhbrLink(const rdna4aux::DpcdCaps &dpcd, uint64_t requiredKbps,
                              uint64_t marginNum, uint64_t marginDen, uint8_t maxLanes,
                              uint8_t *outRate, uint8_t *outLanes,
                              const DegradedLinkCap *degradedCap = nullptr) {
	const uint8_t mask = rdna4aux::validatedUhbrRatesMask(dpcd);
	const uint8_t capLanes = clampDpLanes(maxLanes);
	if (mask == 0u || capLanes == 0u) return false;
	static constexpr uint8_t kUhbrRates[3] = {
		rdna4aux::kDpLinkRateUhbr10,
		rdna4aux::kDpLinkRateUhbr13_5,
		rdna4aux::kDpLinkRateUhbr20,
	};
	static constexpr uint8_t kLanes[3] = { 1u, 2u, 4u };
	for (uint8_t rate : kUhbrRates) {
		if (!rdna4aux::dpcdSupportsUhbrRate(dpcd, rate)) continue;
		if (degradedCap && !degradedCap->allows(true, rate)) continue;
		for (uint8_t lanes : kLanes) {
			if (lanes > capLanes) break;
			if (uhbrLinkFitsBandwidth(rate, lanes, requiredKbps, marginNum, marginDen)) {
				if (outRate) *outRate = rate;
				if (outLanes) *outLanes = lanes;
				return true;
			}
		}
	}
	return false;
}

// Horizontal timing divisibility by 2 (matches dcn401_hwseq enable_stream_timing_calc
// and dml2_pmo_dcn4_fams2 is_h_timing_divisible_by): any odd Htotal, Hblank start/end,
// or Hsync width requires OTG_H_TIMING_DIV_MODE_MANUAL (bit 8) and forbids 2:1 ODM.
constexpr bool h_timing_divisible_by_2(const rdna4edidmodes::DetailedTiming &t) {
	if (t.hSyncOffset > t.hBlank) return false;
	const uint32_t hTotal = static_cast<uint32_t>(t.hTotal());
	const uint32_t hBlankStart = hTotal - t.hSyncOffset;
	if (t.width > hBlankStart) return false;
	const uint32_t hBlankEnd = hBlankStart - t.width;
	return ((hTotal & 1u) == 0u) && ((hBlankStart & 1u) == 0u) &&
	       ((hBlankEnd & 1u) == 0u) && ((t.hSyncWidth & 1u) == 0u);
}

constexpr uint32_t otg_h_timing_manual_bit(const rdna4edidmodes::DetailedTiming &t) {
	return h_timing_divisible_by_2(t) ? 0u : kOtgHDivModeManualBit;
}

// Build a capability-driven, strictly monotonic fallback ladder for `target` from live sink DPCD + GPU caps.
// ZERO hardcoded rates/monitors/timings. Rung 0 is the primary optimal plan:
//   - Preserves 8b/10b DIO uncompressed when the mode already fits cleanly in 8b/10b;
//   - Prefers uncompressed DP 2.0/2.1 UHBR over DSC when sink advertises UHBR (strictly fail-closed);
//   - Falls back monotonically down advertised UHBR rates (uncompressed or +DSC) and then 8b/10b (uncompressed or +DSC).
__attribute__((noinline)) inline LinkFallbackLadder buildLinkFallbackLadder(const rdna4edidmodes::DetailedTiming &t,
                                                  const rdna4aux::DpcdCaps &dpcd,
                                                  uint32_t maxDispClkKhz, uint32_t maxDppClkKhz,
                                                  bool allowRetrain = true, bool allowDsc = true,
                                                  uint8_t sinkMaxBpc = 8u, uint8_t capBpc = 10u,
                                                  bool allowOdmCombine = false,
                                                  bool allowUhbr = true,
                                                  const DegradedLinkCap *degradedCap = nullptr) {
	LinkFallbackLadder ladder {};
	if (!t.width || !t.height || !t.pixelClockHz) return ladder;

	const uint32_t pclkKhz = static_cast<uint32_t>((t.pixelClockHz + 999ULL) / 1000ULL);
	const uint32_t needDisp1 = static_cast<uint32_t>((static_cast<uint64_t>(pclkKhz) * 105ULL + 99ULL) / 100ULL);
	const uint32_t needDpp1  = static_cast<uint32_t>((static_cast<uint64_t>(pclkKhz) * 103ULL + 99ULL) / 100ULL);
	const uint32_t halfPclk  = (pclkKhz + 1u) / 2u;
	const uint32_t needDisp2 = static_cast<uint32_t>((static_cast<uint64_t>(halfPclk) * 105ULL + 99ULL) / 100ULL);
	const uint32_t needDpp2  = static_cast<uint32_t>((static_cast<uint64_t>(halfPclk) * 103ULL + 99ULL) / 100ULL);

	const bool singleDispOk = (maxDispClkKhz == 0u || needDisp1 <= maxDispClkKhz);
	const bool singleDppOk  = (maxDppClkKhz == 0u || needDpp1 <= maxDppClkKhz);
	const bool singleWidthOk = (t.width <= kDcn41MaxSliceWidth);
	const bool odmClksOk = allowOdmCombine && h_timing_divisible_by_2(t) &&
	                       (t.width / 2u <= kDcn41MaxSliceWidth) &&
	                       (maxDispClkKhz == 0u || needDisp2 <= maxDispClkKhz) &&
	                       (maxDppClkKhz == 0u || needDpp2 <= maxDppClkKhz);

	bool needOdm = false;
	ModePlan basePlan {};
	if (singleDispOk && singleDppOk && singleWidthOk) {
		basePlan.needDispClkKhz = needDisp1;
		basePlan.needDppClkKhz  = needDpp1;
	} else if (odmClksOk) {
		needOdm = true;
		basePlan.useOdmCombine  = true;
		basePlan.needDispClkKhz = needDisp2;
		basePlan.needDppClkKhz  = needDpp2;
	} else {
		return ladder;
	}

	const bool curIsUhbr = dpcd.valid && dpcd.curCodingSet == rdna4uhbr::kDpCoding128b132b &&
	                       rdna4aux::isUhbrRateCode(dpcd.curLinkBwSet);
	const uint8_t curRate = (dpcd.valid && dpcd.curLinkBwSet) ? dpcd.curLinkBwSet : 0x14u;
	const uint8_t curLanes = (dpcd.valid && dpcd.curLaneCountSet) ? dpcd.curLaneCountSet : 4u;
	const uint8_t max8bRate = effectiveMax8b10bRate(dpcd, curIsUhbr ? 0x1eu : curRate);
	uint8_t maxLanes = effectiveMaxLanes(dpcd, curLanes);
	if (degradedCap && degradedCap->maxLanes != 0u && degradedCap->maxLanes < maxLanes) {
		maxLanes = degradedCap->maxLanes;
	}
	const uint8_t uhbrMask = allowUhbr ? rdna4aux::validatedUhbrRatesMask(dpcd) : 0u;
	const bool uhbrEligible = (uhbrMask != 0u) && (maxLanes > 0u);

	const bool dscAllowed = allowDsc && rdna4aux::pconAllowsDsc(dpcd);
	const uint8_t sinkBpc = normalizeLinkBpc(sinkMaxBpc);
	const uint8_t cap = normalizeLinkBpc(capBpc);
	const uint8_t topBpc = rdna4aux::pconEffectiveMaxBpc(dpcd, (sinkBpc < cap) ? sinkBpc : cap);
	static constexpr uint8_t kBpcOrder[3] = { 12u, 10u, 8u };
	static constexpr uint32_t kDscBppOrder[4] = { 15u, 12u, 10u, 8u };
	auto pconAllowsTiming = [&](uint8_t bpc) -> bool {
		return t.pixelClockHz <= rdna4aux::pconEffectiveMaxPixelClockHz(dpcd, bpc);
	};

	auto appendUnique = [&](const ModePlan &cand) {
		if (cand.tier == LinkTier::Unsupported || ladder.count >= LinkFallbackLadder::kMaxRungs) return;
		for (size_t i = 0u; i < ladder.count; ++i) {
			const auto &e = ladder.rungs[i];
			if (e.useUhbr == cand.useUhbr && e.targetLinkRate == cand.targetLinkRate &&
			    e.targetLanes == cand.targetLanes && e.useDsc == cand.useDsc &&
			    e.bpc == cand.bpc && e.dscBppX16 == cand.dscBppX16) {
				return;
			}
		}
		ladder.rungs[ladder.count++] = cand;
	};

	bool ignoreRateCap = false;
	auto buildDscPlanForRate = [&](bool isUhbr, uint8_t rateCode, uint8_t lanes, ModePlan *outPlan,
	                               uint8_t minBpc = 8u) -> bool {
		if (!allowRetrain || !dscAllowed) return false;
		if (degradedCap && !ignoreRateCap && !degradedCap->allows(isUhbr, rateCode)) return false;
		const bool fec = !isUhbr && ((dpcd.fecCap & 1u) != 0u);
		for (uint8_t bpc : kBpcOrder) {
			if (bpc > topBpc || bpc < minBpc || !pconAllowsTiming(bpc)) continue;
			const uint32_t maxBpp = static_cast<uint32_t>(bpc) * 3u - 1u;
			for (uint32_t bpp : kDscBppOrder) {
				if (bpp > maxBpp) continue;
				const uint64_t dscKbps = (t.pixelClockHz * static_cast<uint64_t>(bpp) + 999ULL) / 1000ULL;
				const bool fits = isUhbr
				                      ? uhbrLinkFitsBandwidth(rateCode, lanes, dscKbps, 102ULL, 100ULL)
				                      : linkFitsBandwidth(rateCode, lanes, dscKbps, 102ULL, 100ULL, fec);
				if (!fits) continue;
				DscValidatedConfig dscCfg {};
				bool dscOk = false;
				bool useOdmHere = needOdm;
				if (!needOdm) dscOk = validateDscSinkCaps(t, dpcd, bpc, bpp * 16u, &dscCfg, false);
				if (!dscOk && odmClksOk) {
					dscOk = validateDscSinkCaps(t, dpcd, bpc, bpp * 16u, &dscCfg, true);
					if (dscOk) useOdmHere = true;
				}
				if (!dscOk) continue;
				ModePlan p = basePlan;
				p.tier = isUhbr ? LinkTier::Uhbr_Dsc12 : LinkTier::Hbr3_Dsc12;
				p.useUhbr = isUhbr;
				p.bpc = bpc;
				p.targetLinkRate = rateCode;
				p.targetLanes = lanes;
				p.useDsc = true;
				p.useFec = fec;
				p.useOdmCombine = useOdmHere || (dscCfg.slicesH > 4u);
				if (p.useOdmCombine) {
					p.needDispClkKhz = needDisp2;
					p.needDppClkKhz  = needDpp2;
				}
				p.dscBlockPred = dscCfg.blockPredEnable;
				p.dscVersionMinor = dscCfg.dscVersionMinor;
				p.dscSlicesH = dscCfg.slicesH;
				p.dscSliceHeight = dscCfg.sliceHeight;
				p.dscBppX16 = dscCfg.bppX16;
				p.dscLineBufDepth = dscCfg.lineBufDepth;
				*outPlan = p;
				return true;
			}
		}
		return false;
	};

	auto buildUncompPlanForRate = [&](bool isUhbr, uint8_t rateCode, uint8_t lanes, ModePlan *outPlan,
	                                  uint8_t minBpc = 8u) -> bool {
		if (degradedCap && !ignoreRateCap && !degradedCap->allows(isUhbr, rateCode)) return false;
		for (uint8_t bpc : kBpcOrder) {
			if (bpc > topBpc || bpc < minBpc || !pconAllowsTiming(bpc)) continue;
			const uint64_t rawRgbKbps = rdna4aux::requiredRgbKbps(t.pixelClockHz, bpc);
			const bool fits = isUhbr
			                      ? uhbrLinkFitsBandwidth(rateCode, lanes, rawRgbKbps, rdna4uhbr::kUhbrSpreadMarginPermille, 1000ULL)
			                      : linkFitsBandwidth(rateCode, lanes, rawRgbKbps, 1003ULL, 1000ULL, false);
			if (!fits) continue;
			ModePlan p = basePlan;
			p.tier = isUhbr ? uhbrTierForRate(rateCode) : LinkTier::Hbr3_8bpc;
			p.useUhbr = isUhbr;
			p.bpc = bpc;
			p.targetLinkRate = rateCode;
			p.targetLanes = lanes;
			*outPlan = p;
			return true;
		}
		return false;
	};

	// ---- Determine primary optimal rung (rung 0) ----
	ModePlan primary {};
	const uint64_t curCapKbps = curIsUhbr
	                                ? (uhbrEligible ? rdna4aux::payloadKbps128b132b(curRate, curLanes) : 0ULL)
	                                : rdna4aux::payloadKbps8b10b(curRate, curLanes);

	// Prefer >=10 bpc (uncompressed 8b/10b -> uncompressed UHBR -> DSC) before degrading
	// to 8-bpc uncompressed so modes between rawBw/30 and rawBw/24 keep 10-bit+DSC.
	auto pickPrimaryForMinBpc = [&](uint8_t minBpc) {
		// Pass 1a: uncompressed 8b/10b or active current link.
		for (uint8_t bpc : kBpcOrder) {
			if (bpc > topBpc || bpc < minBpc || !pconAllowsTiming(bpc)) continue;
			const uint64_t rawRgbKbps = rdna4aux::requiredRgbKbps(t.pixelClockHz, bpc);
			if (curCapKbps > 0ULL && (!degradedCap || degradedCap->allows(curIsUhbr, curRate)) &&
			    rawRgbKbps * 1005ULL <= curCapKbps * 1000ULL &&
			    (!curIsUhbr || rdna4uhbr::computeUhbrPayloadSlots(rawRgbKbps, curRate, curLanes).valid)) {
				primary = basePlan;
				primary.tier = curIsUhbr ? uhbrTierForRate(curRate) : LinkTier::Current8bpc;
				primary.useUhbr = curIsUhbr;
				primary.bpc = bpc;
				primary.targetLinkRate = curRate;
				primary.targetLanes = curLanes;
				return;
			}
			if (allowRetrain && max8bRate > 0u) {
				uint8_t capRate = max8bRate;
				if (degradedCap && degradedCap->active) {
					while (capRate > 0u && !degradedCap->allows(false, capRate)) {
						capRate = nextLowerDpRate(capRate);
					}
				}
				uint8_t rate = 0u, lanes = 0u;
				if (capRate > 0u && selectMinDpLink(rawRgbKbps, 1003ULL, 1000ULL, false, capRate, maxLanes, &rate, &lanes)) {
					primary = basePlan;
					primary.tier = LinkTier::Hbr3_8bpc;
					primary.useUhbr = false;
					primary.bpc = bpc;
					primary.targetLinkRate = rate;
					primary.targetLanes = lanes;
					return;
				}
			}
		}

		// Pass 1b: uncompressed DP 2.0/2.1 UHBR (preferred over DSC when sink advertises UHBR).
		if (allowRetrain && uhbrEligible) {
			for (uint8_t bpc : kBpcOrder) {
				if (bpc > topBpc || bpc < minBpc || !pconAllowsTiming(bpc)) continue;
				const uint64_t rawRgbKbps = rdna4aux::requiredRgbKbps(t.pixelClockHz, bpc);
				uint8_t rate = 0u, lanes = 0u;
				if (selectMinUhbrLink(dpcd, rawRgbKbps, rdna4uhbr::kUhbrSpreadMarginPermille, 1000ULL, maxLanes, &rate, &lanes, degradedCap)) {
					primary = basePlan;
					primary.tier = uhbrTierForRate(rate);
					primary.useUhbr = true;
					primary.bpc = bpc;
					primary.targetLinkRate = rate;
					primary.targetLanes = lanes;
					return;
				}
			}
		}

		// Pass 2: DSC 1.2a (lowest sufficient UHBR+DSC on UHBR sinks, else 8b/10b+DSC).
		if (allowRetrain && dscAllowed) {
			if (uhbrEligible) {
				static constexpr uint8_t kUhbrAsc[3] = {
					rdna4aux::kDpLinkRateUhbr10,
					rdna4aux::kDpLinkRateUhbr13_5,
					rdna4aux::kDpLinkRateUhbr20,
				};
				for (uint8_t r : kUhbrAsc) {
					if (!rdna4aux::dpcdSupportsUhbrRate(dpcd, r)) continue;
					ModePlan cand {};
					if (buildDscPlanForRate(true, r, maxLanes, &cand, minBpc)) {
						primary = cand;
						return;
					}
				}
			}
			if (max8bRate > 0u) {
				uint8_t capRate = max8bRate;
				if (degradedCap && degradedCap->active) {
					while (capRate > 0u && !degradedCap->allows(false, capRate)) {
						capRate = nextLowerDpRate(capRate);
					}
				}
				for (uint8_t bpc : kBpcOrder) {
					if (bpc > topBpc || bpc < minBpc || !pconAllowsTiming(bpc)) continue;
					const uint32_t maxBpp = static_cast<uint32_t>(bpc) * 3u - 1u;
					for (uint32_t bpp : kDscBppOrder) {
						if (bpp > maxBpp) continue;
						const uint64_t dscKbps = (t.pixelClockHz * static_cast<uint64_t>(bpp) + 999ULL) / 1000ULL;
						uint8_t rate = 0u, lanes = 0u;
						if (capRate == 0u || !selectMinDpLink(dscKbps, 102ULL, 100ULL, true, capRate, maxLanes, &rate, &lanes)) {
							continue;
						}
						DscValidatedConfig dscCfg {};
						bool dscOk = false;
						bool useOdmHere = needOdm;
						if (!needOdm) dscOk = validateDscSinkCaps(t, dpcd, bpc, bpp * 16u, &dscCfg, false);
						if (!dscOk && odmClksOk) {
							dscOk = validateDscSinkCaps(t, dpcd, bpc, bpp * 16u, &dscCfg, true);
							if (dscOk) useOdmHere = true;
						}
						if (!dscOk) continue;
						primary = basePlan;
						primary.tier = LinkTier::Hbr3_Dsc12;
						primary.useUhbr = false;
						primary.bpc = bpc;
						primary.targetLinkRate = rate;
						primary.targetLanes = lanes;
						primary.useDsc = true;
						primary.useFec = (dpcd.fecCap & 1u) != 0u;
						primary.useOdmCombine = useOdmHere || (dscCfg.slicesH > 4u);
						if (primary.useOdmCombine) {
							primary.needDispClkKhz = needDisp2;
							primary.needDppClkKhz  = needDpp2;
						}
						primary.dscBlockPred = dscCfg.blockPredEnable;
						primary.dscVersionMinor = dscCfg.dscVersionMinor;
						primary.dscSlicesH = dscCfg.slicesH;
						primary.dscSliceHeight = dscCfg.sliceHeight;
						primary.dscBppX16 = dscCfg.bppX16;
						primary.dscLineBufDepth = dscCfg.lineBufDepth;
						return;
					}
				}
			}
		}
	};

	if (topBpc >= 10u) pickPrimaryForMinBpc(10u);
	if (primary.tier == LinkTier::Unsupported) pickPrimaryForMinBpc(8u);

	if (primary.tier == LinkTier::Unsupported && !(allowRetrain && degradedCap && degradedCap->active)) {
		return ladder;
	}
	appendUnique(primary);
	if (!allowRetrain) return ladder;

	auto appendForLanes = [&](bool isUhbr, uint8_t r, uint8_t lanes) -> bool {
		ModePlan cand {};
		for (uint8_t minBpc = (topBpc >= 10u) ? 10u : 8u; ; minBpc = 8u) {
			if (buildUncompPlanForRate(isUhbr, r, lanes, &cand, minBpc) ||
			    buildDscPlanForRate(isUhbr, r, lanes, &cand, minBpc)) {
				appendUnique(cand);
				return true;
			}
			if (minBpc == 8u) return false;
		}
	};

	// ---- Populate strictly monotonic lower-rate fallback rungs ----
	const uint32_t primaryKbps = rdna4aux::linkCodeToRateKbps(primary.targetLinkRate);
	// 1. Lower sink-advertised UHBR rates (descending: UHBR13.5 -> UHBR10), only if starting on UHBR.
	const bool havePrimary = primary.tier != LinkTier::Unsupported;
	if (havePrimary && primary.useUhbr && uhbrEligible) {
		static constexpr uint8_t kUhbrDesc[3] = {
			rdna4aux::kDpLinkRateUhbr20,
			rdna4aux::kDpLinkRateUhbr13_5,
			rdna4aux::kDpLinkRateUhbr10,
		};
		for (uint8_t r : kUhbrDesc) {
			if (!rdna4aux::dpcdSupportsUhbrRate(dpcd, r)) continue;
			if (rdna4aux::linkCodeToRateKbps(r) >= primaryKbps) continue;
			(void)appendForLanes(true, r, maxLanes);
		}
	}

	// 2. Descending 8b/10b rates (HBR3 -> HBR2 -> HBR -> RBR) strictly below primaryKbps.
	static constexpr uint8_t k8bDesc[4] = { 0x1eu, 0x14u, 0x0au, 0x06u };
	for (uint8_t r : k8bDesc) {
		if (!havePrimary || r > max8bRate) continue;
		if (!primary.useUhbr && rdna4aux::linkCodeToRateKbps(r) >= primaryKbps) continue;
		(void)appendForLanes(false, r, maxLanes);
	}

	// 3. One broken lane fails every rate above. Try the fastest 8b/10b link on fewer lanes; the rate
	//    ceiling learned with all lanes says nothing about it.
	ladder.firstReducedLaneRung = ladder.count;
	ignoreRateCap = true;
	for (uint8_t lanes = maxLanes / 2u; lanes >= 1u; lanes /= 2u) {
		for (uint8_t r : k8bDesc) {
			if (r <= max8bRate && appendForLanes(false, r, lanes)) break;
		}
	}
	return ladder;
}

// Plan the exact hardware link, bpc, clock, ODM combine, and compression tier for a target timing.
// Out of line: the ladder must not land on the modeset path's stack frame.
__attribute__((noinline)) inline ModePlan planMode(const rdna4edidmodes::DetailedTiming &t,
                         const rdna4aux::DpcdCaps &dpcd,
                         uint32_t maxDispClkKhz, uint32_t maxDppClkKhz,
                         bool allowRetrain = true, bool allowDsc = true,
                         uint8_t sinkMaxBpc = 8u, uint8_t capBpc = 10u,
                         bool allowOdmCombine = false,
                         bool allowUhbr = true,
                         const DegradedLinkCap *degradedCap = nullptr) {
	const LinkFallbackLadder ladder = buildLinkFallbackLadder(
	    t, dpcd, maxDispClkKhz, maxDppClkKhz, allowRetrain, allowDsc,
	    sinkMaxBpc, capBpc, allowOdmCombine, allowUhbr, degradedCap);
	return (ladder.count > 0u) ? ladder.rungs[0] : ModePlan {};
}

// Compute the maximum pixel clock (Hz) the live GPU + DP sink link can genuinely drive.
inline uint64_t maxSupportedPixelClockHz(const rdna4aux::DpcdCaps &dpcd,
                                         uint32_t maxDispClkKhz, uint32_t maxDppClkKhz,
                                         bool allowRetrain = true, bool allowDsc = true,
                                         bool allowOdmCombine = false,
                                         bool allowUhbr = true) {
	// Clock ceiling (1 pix/clk single-pipe, or 2 pix/clk with 2:1 ODM combine).
	const uint64_t pipeScale = allowOdmCombine ? 2ULL : 1ULL;
	uint64_t clkCapHz = 1800000000ULL * pipeScale;
	if (maxDispClkKhz > 0u) {
		const uint64_t d = (static_cast<uint64_t>(maxDispClkKhz) * pipeScale * 1000ULL * 100ULL) / 105ULL;
		if (d < clkCapHz) clkCapHz = d;
	}
	if (maxDppClkKhz > 0u) {
		const uint64_t d = (static_cast<uint64_t>(maxDppClkKhz) * pipeScale * 1000ULL * 100ULL) / 103ULL;
		if (d < clkCapHz) clkCapHz = d;
	}

	const uint8_t curRate = (dpcd.valid && dpcd.curLinkBwSet) ? dpcd.curLinkBwSet : 0x14u;
	const uint8_t curLanes = (dpcd.valid && dpcd.curLaneCountSet) ? dpcd.curLaneCountSet : 4u;

	uint64_t curCapKbps = rdna4aux::isUhbrRateCode(curRate)
	                          ? rdna4aux::payloadKbps128b132b(curRate, curLanes)
	                          : rdna4aux::payloadKbps8b10b(curRate, curLanes);
	uint64_t linkCapHz = (curCapKbps * 1000ULL * 1000ULL) / (24ULL * 1005ULL);
	const uint8_t bestRate = effectiveMax8b10bRate(dpcd, curRate);
	const uint8_t bestLanes = effectiveMaxLanes(dpcd, curLanes);

	auto computeSinkDscPeakHz = [&](const DscSinkStatic &dscStat) -> uint64_t {
		uint64_t sinkPeakHz = singleEngineDscPeakHz(
		    dscStat.peakThroughputMps, dscStat.maxSlicesSingleEngine, dscStat.maxSinkSlices);
		if (allowOdmCombine) {
			const uint32_t odmSlices = (dscStat.maxSinkSlices >= 8u &&
			                            rdna4aux::dscSinkSupportsSlices(dpcd.dscSliceCap1, dpcd.dscSliceCap2, 8u))
			                               ? 8u
			                               : dscStat.maxSlicesSingleEngine;
			const uint64_t odmPeakHz = (odmSlices >= 2u && (odmSlices & 1u) == 0u)
			                               ? odmDscPeakHz(dscStat.peakThroughputMps, odmSlices, dscStat.maxSinkSlices)
			                               : 0ULL;
			if (odmPeakHz > sinkPeakHz) sinkPeakHz = odmPeakHz;
		}
		return sinkPeakHz;
	};

	const bool dscAllowed = allowDsc && rdna4aux::pconAllowsDsc(dpcd);

	if (allowRetrain && bestRate && bestLanes) {
		const uint64_t retrainHz = (rdna4aux::payloadKbps8b10b(bestRate, bestLanes) * 1000ULL * 1000ULL) / (24ULL * 1003ULL);
		if (retrainHz > linkCapHz) linkCapHz = retrainHz;
		DscSinkStatic dscStat {};
		if (dscAllowed && validateDscSinkStatic(dpcd, 8u, 8u * 16u, &dscStat, allowOdmCombine)) {
			const uint64_t fecKbps = (rdna4aux::payloadKbps8b10b(bestRate, bestLanes) * 97ULL) / 100ULL;
			uint64_t dscHz = (fecKbps * 1000ULL * 100ULL) / (8ULL * 102ULL);
			const uint64_t sinkPeakHz = computeSinkDscPeakHz(dscStat);
			if (sinkPeakHz < dscHz) dscHz = sinkPeakHz;
			if (dscHz > linkCapHz) linkCapHz = dscHz;
		}
	}

	// DP 2.0/2.1 UHBR bandwidth ceiling (strictly gated by validatedUhbrRatesMask).
	const uint8_t uhbrMask = allowUhbr ? rdna4aux::validatedUhbrRatesMask(dpcd) : 0u;
	if (allowRetrain && uhbrMask != 0u) {
		const uint8_t bestUhbr = (uhbrMask & rdna4aux::kUhbrRateBit20) ? rdna4aux::kDpLinkRateUhbr20
		                       : ((uhbrMask & rdna4aux::kUhbrRateBit13_5) ? rdna4aux::kDpLinkRateUhbr13_5
		                                                                  : rdna4aux::kDpLinkRateUhbr10);
		const uint8_t uhbrLanes = rdna4aux::effectiveMaxLanes(dpcd);
		const uint64_t uhbrKbps = rdna4aux::payloadKbps128b132b(bestUhbr, uhbrLanes);
		const uint64_t uhbrRawHz = (uhbrKbps * 1000ULL * 1000ULL) / (24ULL * rdna4uhbr::kUhbrSpreadMarginPermille);
		if (uhbrRawHz > linkCapHz) linkCapHz = uhbrRawHz;
		DscSinkStatic dscStat {};
		if (dscAllowed && validateDscSinkStatic(dpcd, 8u, 8u * 16u, &dscStat, allowOdmCombine)) {
			uint64_t uhbrDscHz = (uhbrKbps * 1000ULL * 100ULL) / (8ULL * 102ULL);
			const uint64_t sinkPeakHz = computeSinkDscPeakHz(dscStat);
			if (sinkPeakHz < uhbrDscHz) uhbrDscHz = sinkPeakHz;
			if (uhbrDscHz > linkCapHz) linkCapHz = uhbrDscHz;
		}
	}
	uint64_t capHz = (linkCapHz < clkCapHz) ? linkCapHz : clkCapHz;
	const uint64_t pconCapHz = rdna4aux::pconEffectiveMaxPixelClockHz(dpcd, 8u);
	if (pconCapHz < capHz) capHz = pconCapHz;
	return capHz;
}

// ---- VESA DSC 1.2a 4:4:4 RGB RC tables: bpc {8,10,12} x bpp {8,10,12,15} ----
// Ported from Linux drivers/gpu/drm/display/drm_dsc_helper.c rc_parameters_1_2_444
// (SPDX-License-Identifier: MIT).
struct DscRcRangeEntry {
	uint8_t minQp;
	uint8_t maxQp;
	int8_t bpgOffset;
};

struct DscRcTableEntry {
	uint16_t initialXmitDelay;
	uint8_t firstLineBpgOffset;
	uint16_t initialOffset;
	uint8_t flatnessMinQp;
	uint8_t flatnessMaxQp;
	uint8_t quantIncrLimit0;
	uint8_t quantIncrLimit1;
	DscRcRangeEntry ranges[15];
};

inline const DscRcTableEntry *dscRc444Entry(uint32_t bpc, uint32_t bppX16) {
	static constexpr DscRcTableEntry kDscRc444[3][4] = {
		// bpc = 8: bpp = { 8, 10, 12, 15 }
		{
			{ 512u, 12u, 6144u, 3u, 12u, 11u, 11u, {
				{ 0u, 4u, 2 }, { 0u, 4u, 0 }, { 1u, 5u, 0 }, { 1u, 6u, -2 },
				{ 3u, 7u, -4 }, { 3u, 7u, -6 }, { 3u, 7u, -8 }, { 3u, 8u, -8 },
				{ 3u, 9u, -8 }, { 3u, 10u, -10 }, { 5u, 10u, -10 }, { 5u, 11u, -12 },
				{ 5u, 11u, -12 }, { 9u, 12u, -12 }, { 12u, 13u, -12 }
			} },
			{ 410u, 15u, 5632u, 3u, 12u, 11u, 11u, {
				{ 0u, 3u, 2 }, { 0u, 4u, 0 }, { 1u, 5u, 0 }, { 2u, 6u, -2 },
				{ 3u, 7u, -4 }, { 3u, 7u, -6 }, { 3u, 7u, -8 }, { 3u, 8u, -8 },
				{ 3u, 9u, -8 }, { 3u, 9u, -10 }, { 5u, 10u, -10 }, { 5u, 10u, -10 },
				{ 5u, 11u, -12 }, { 7u, 11u, -12 }, { 11u, 12u, -12 }
			} },
			{ 341u, 15u, 2048u, 3u, 12u, 11u, 11u, {
				{ 0u, 2u, 2 }, { 0u, 4u, 0 }, { 1u, 5u, 0 }, { 1u, 6u, -2 },
				{ 3u, 7u, -4 }, { 3u, 7u, -6 }, { 3u, 7u, -8 }, { 3u, 8u, -8 },
				{ 3u, 8u, -8 }, { 3u, 9u, -10 }, { 5u, 9u, -10 }, { 5u, 9u, -12 },
				{ 5u, 9u, -12 }, { 7u, 10u, -12 }, { 10u, 11u, -12 }
			} },
			{ 273u, 15u, 2048u, 3u, 12u, 11u, 11u, {
				{ 0u, 0u, 10 }, { 0u, 1u, 8 }, { 0u, 1u, 6 }, { 0u, 2u, 4 },
				{ 1u, 2u, 2 }, { 1u, 3u, 0 }, { 1u, 3u, -2 }, { 2u, 4u, -4 },
				{ 2u, 5u, -6 }, { 3u, 5u, -8 }, { 4u, 6u, -10 }, { 4u, 7u, -10 },
				{ 5u, 7u, -12 }, { 7u, 8u, -12 }, { 8u, 9u, -12 }
			} },
		},
		// bpc = 10: bpp = { 8, 10, 12, 15 }
		{
			{ 512u, 12u, 6144u, 7u, 16u, 15u, 15u, {
				{ 0u, 8u, 2 }, { 4u, 8u, 0 }, { 5u, 9u, 0 }, { 5u, 10u, -2 },
				{ 7u, 11u, -4 }, { 7u, 11u, -6 }, { 7u, 11u, -8 }, { 7u, 12u, -8 },
				{ 7u, 13u, -8 }, { 7u, 14u, -10 }, { 9u, 14u, -10 }, { 9u, 15u, -12 },
				{ 9u, 15u, -12 }, { 13u, 16u, -12 }, { 16u, 17u, -12 }
			} },
			{ 410u, 15u, 5632u, 7u, 16u, 15u, 15u, {
				{ 0u, 7u, 2 }, { 4u, 8u, 0 }, { 5u, 9u, 0 }, { 6u, 10u, -2 },
				{ 7u, 11u, -4 }, { 7u, 11u, -6 }, { 7u, 11u, -8 }, { 7u, 12u, -8 },
				{ 7u, 13u, -8 }, { 7u, 13u, -10 }, { 9u, 14u, -10 }, { 9u, 14u, -10 },
				{ 9u, 15u, -12 }, { 11u, 15u, -12 }, { 15u, 16u, -12 }
			} },
			{ 341u, 15u, 2048u, 7u, 16u, 15u, 15u, {
				{ 0u, 2u, 2 }, { 2u, 5u, 0 }, { 3u, 7u, 0 }, { 4u, 8u, -2 },
				{ 6u, 9u, -4 }, { 7u, 10u, -6 }, { 7u, 11u, -8 }, { 7u, 12u, -8 },
				{ 7u, 12u, -8 }, { 7u, 13u, -10 }, { 9u, 13u, -10 }, { 9u, 13u, -12 },
				{ 9u, 13u, -12 }, { 11u, 14u, -12 }, { 14u, 15u, -12 }
			} },
			{ 273u, 15u, 2048u, 7u, 16u, 15u, 15u, {
				{ 0u, 2u, 10 }, { 2u, 5u, 8 }, { 3u, 5u, 6 }, { 4u, 6u, 4 },
				{ 5u, 6u, 2 }, { 5u, 7u, 0 }, { 5u, 7u, -2 }, { 6u, 8u, -4 },
				{ 6u, 9u, -6 }, { 7u, 9u, -8 }, { 8u, 10u, -10 }, { 8u, 11u, -10 },
				{ 9u, 11u, -12 }, { 11u, 12u, -12 }, { 12u, 13u, -12 }
			} },
		},
		// bpc = 12: bpp = { 8, 10, 12, 15 }
		{
			{ 512u, 12u, 6144u, 11u, 20u, 19u, 19u, {
				{ 0u, 12u, 2 }, { 4u, 12u, 0 }, { 9u, 13u, 0 }, { 9u, 14u, -2 },
				{ 11u, 15u, -4 }, { 11u, 15u, -6 }, { 11u, 15u, -8 }, { 11u, 16u, -8 },
				{ 11u, 17u, -8 }, { 11u, 18u, -10 }, { 13u, 18u, -10 }, { 13u, 19u, -12 },
				{ 13u, 19u, -12 }, { 17u, 20u, -12 }, { 20u, 21u, -12 }
			} },
			{ 410u, 15u, 5632u, 11u, 20u, 19u, 19u, {
				{ 0u, 11u, 2 }, { 4u, 12u, 0 }, { 9u, 13u, 0 }, { 10u, 14u, -2 },
				{ 11u, 15u, -4 }, { 11u, 15u, -6 }, { 11u, 15u, -8 }, { 11u, 16u, -8 },
				{ 11u, 17u, -8 }, { 11u, 17u, -10 }, { 13u, 18u, -10 }, { 13u, 18u, -10 },
				{ 13u, 19u, -12 }, { 15u, 19u, -12 }, { 19u, 20u, -12 }
			} },
			{ 341u, 15u, 2048u, 11u, 20u, 19u, 19u, {
				{ 0u, 6u, 2 }, { 4u, 9u, 0 }, { 7u, 11u, 0 }, { 8u, 12u, -2 },
				{ 10u, 13u, -4 }, { 11u, 14u, -6 }, { 11u, 15u, -8 }, { 11u, 16u, -8 },
				{ 11u, 16u, -8 }, { 11u, 17u, -10 }, { 13u, 17u, -10 }, { 13u, 17u, -12 },
				{ 13u, 17u, -12 }, { 15u, 18u, -12 }, { 18u, 19u, -12 }
			} },
			{ 273u, 15u, 2048u, 11u, 20u, 19u, 19u, {
				{ 0u, 4u, 10 }, { 2u, 7u, 8 }, { 4u, 9u, 6 }, { 6u, 11u, 4 },
				{ 9u, 11u, 2 }, { 9u, 11u, 0 }, { 9u, 12u, -2 }, { 10u, 12u, -4 },
				{ 11u, 13u, -6 }, { 11u, 13u, -8 }, { 12u, 14u, -10 }, { 13u, 15u, -10 },
				{ 13u, 15u, -12 }, { 15u, 16u, -12 }, { 16u, 17u, -12 }
			} },
		},
	};
	const int bpcIdx = (bpc == 8u) ? 0 : ((bpc == 10u) ? 1 : ((bpc == 12u) ? 2 : -1));
	const int bppIdx = dscBppTableIndex(bppX16);
	if (bpcIdx < 0 || bppIdx < 0) return nullptr;
	return &kDscRc444[bpcIdx][bppIdx];
}

// ---- VESA DSC 1.2a integer PPS + RC parameter calculator (8/10/12 bpc RGB, 8/10/12/15 bpp) ----
inline bool computeDscParams(uint32_t picW, uint32_t picH,
                             uint32_t numSlicesH, uint32_t sliceH,
                             uint32_t sinkLineBufDepthBits,
                             DscParams *out,
                             bool blockPredEnable,
                             uint32_t dscVersionMinor,
                             uint32_t bpc,
                             uint32_t bppX16) {
	if (!out || !picW || !picH || !numSlicesH || !sliceH) return false;
	if ((picW % numSlicesH) != 0u || (picH % sliceH) != 0u) return false;
	if (sinkLineBufDepthBits < 8u || sinkLineBufDepthBits > 16u) return false;
	if (dscVersionMinor != 1u && dscVersionMinor != 2u) return false;
	const DscRcTableEntry *rc = dscRc444Entry(bpc, bppX16);
	if (!rc || bppX16 >= bpc * 3u * 16u) return false;
	*out = DscParams {};

	out->picWidth = picW;
	out->picHeight = picH;
	out->numSlicesH = numSlicesH;
	out->numSlicesV = picH / sliceH;
	out->sliceWidth = picW / numSlicesH;
	out->sliceHeight = sliceH;
	out->bpc = bpc;
	out->bppX16 = bppX16;
	out->lineBufDepth = (sinkLineBufDepthBits > kDcn41MaxLineBufDepth) ? kDcn41MaxLineBufDepth : sinkLineBufDepthBits;
	out->dscVersionMinor = dscVersionMinor;
	out->blockPredEnable = blockPredEnable;

	out->initialXmitDelay = rc->initialXmitDelay;
	out->firstLineBpgOffset = rc->firstLineBpgOffset;
	out->initialOffset = rc->initialOffset;
	out->flatnessMinQp = rc->flatnessMinQp;
	out->flatnessMaxQp = rc->flatnessMaxQp;
	out->rcModelSize = 8192u;
	out->rcEdgeFactor = 6u;
	out->rcQuantIncrLimit0 = rc->quantIncrLimit0;
	out->rcQuantIncrLimit1 = rc->quantIncrLimit1;
	out->rcTgtOffsetHi = 3u;
	out->rcTgtOffsetLo = 3u;

	static constexpr uint8_t kThresh[14] = {
		14u, 28u, 42u, 56u, 70u, 84u, 98u, 105u, 112u, 119u, 121u, 123u, 125u, 126u
	};
	memcpy(out->rcBufThresh, kThresh, sizeof(kThresh));
	for (size_t i = 0u; i < 15u; ++i) {
		out->rangeMinQp[i] = rc->ranges[i].minQp;
		out->rangeMaxQp[i] = rc->ranges[i].maxQp;
		out->rangeBpgOffset[i] = rc->ranges[i].bpgOffset;
	}

	// Exact VESA DSC 1.2a integer RC computation (matches Linux drm_dsc_compute_rc_parameters).
	const uint32_t groupsPerLine = (out->sliceWidth + 2u) / 3u;
	out->sliceChunkSize = static_cast<uint32_t>(
	    (static_cast<uint64_t>(out->sliceWidth) * out->bppX16 + 127ULL) / 128ULL);
	const uint32_t muxWordSize = (out->bpc <= 10u) ? 48u : 64u;
	uint32_t numExtraMuxBits = 3u * (muxWordSize + (4u * out->bpc + 4u) - 2u);
	const uint64_t sliceBits = 8ULL * out->sliceChunkSize * out->sliceHeight;
	if (numExtraMuxBits > sliceBits) numExtraMuxBits = static_cast<uint32_t>(sliceBits);
	while (numExtraMuxBits > 0u && ((sliceBits - numExtraMuxBits) % muxWordSize) != 0u) {
		--numExtraMuxBits;
	}

	uint32_t initScale = (8u * out->rcModelSize) / (out->rcModelSize - out->initialOffset);
	if (groupsPerLine < initScale - 8u) initScale = groupsPerLine + 8u;
	out->initialScaleValue = initScale;
	out->scaleDecrementInterval = (initScale > 8u) ? (groupsPerLine / (initScale - 8u)) : 4095u;

	out->finalOffset = out->rcModelSize - ((out->initialXmitDelay * out->bppX16 + 8u) / 16u) + numExtraMuxBits;
	if (out->finalOffset >= out->rcModelSize) return false;

	const uint32_t finalScale = (out->rcModelSize * 8u) / (out->rcModelSize - out->finalOffset);
	out->nflBpgOffset = (out->sliceHeight > 1u)
	                        ? (((out->firstLineBpgOffset << 11) + (out->sliceHeight - 2u)) / (out->sliceHeight - 1u))
	                        : 0u;
	const uint32_t groupsTotal = groupsPerLine * out->sliceHeight;
	out->sliceBpgOffset = static_cast<uint32_t>(
	    ((static_cast<uint64_t>(out->rcModelSize - out->initialOffset + numExtraMuxBits) << 11) +
	     (groupsTotal - 1u)) / groupsTotal);

	if (finalScale > 9u) {
		const uint64_t denom = static_cast<uint64_t>(out->nflBpgOffset + out->sliceBpgOffset) * (finalScale - 9u);
		out->scaleIncrementInterval = denom ? static_cast<uint32_t>((static_cast<uint64_t>(out->finalOffset) << 11) / denom) : 0u;
	} else {
		out->scaleIncrementInterval = 0u;
	}

	const uint32_t rbsMin = (out->rcModelSize - out->initialOffset) +
	                        ((out->initialXmitDelay * out->bppX16 + 15u) / 16u) +
	                        groupsPerLine * out->firstLineBpgOffset;
	const uint32_t hrdDelay = (rbsMin * 16u + out->bppX16 - 1u) / out->bppX16;
	out->rcBufferModelSize = (hrdDelay * out->bppX16) / 16u;
	out->initialDecDelay = (hrdDelay > out->initialXmitDelay) ? (hrdDelay - out->initialXmitDelay) : 0u;
	out->optcBytesPerPixel = static_cast<uint32_t>(
	    (static_cast<uint64_t>(out->sliceChunkSize) * 0x10000000ULL + (out->sliceWidth - 1u)) / out->sliceWidth);
	return true;
}

// Pack 128-byte VESA DSC 1.2a PPS SDP payload (big-endian per VESA DSC 1.2a Table 4-1).
inline void packDscPps128(const DscParams &d, uint8_t pps[128]) {
	memset(pps, 0, 128u);
	auto put16 = [&](size_t off, uint32_t v) {
		pps[off]     = static_cast<uint8_t>((v >> 8) & 0xffu);
		pps[off + 1] = static_cast<uint8_t>(v & 0xffu);
	};
	const uint32_t verMinor = d.dscVersionMinor ? (d.dscVersionMinor & 0x0fu) : 2u;
	pps[0] = static_cast<uint8_t>((1u << 4) | verMinor);
	pps[3] = static_cast<uint8_t>(((d.bpc & 0x0fu) << 4) | encodeDscLineBufDepth(d.lineBufDepth));
	pps[4] = static_cast<uint8_t>(((d.bppX16 >> 8) & 0x03u) | (1u << 4) |
	                              (d.blockPredEnable ? (1u << 5) : 0u)); // convert_rgb=1
	pps[5] = static_cast<uint8_t>(d.bppX16 & 0xffu);
	put16(6u, d.picHeight);
	put16(8u, d.picWidth);
	put16(10u, d.sliceHeight);
	put16(12u, d.sliceWidth);
	put16(14u, d.sliceChunkSize);
	put16(16u, d.initialXmitDelay & 0x03ffu);
	put16(18u, d.initialDecDelay);
	pps[21] = static_cast<uint8_t>(d.initialScaleValue & 0x3fu);
	put16(22u, d.scaleIncrementInterval);
	put16(24u, d.scaleDecrementInterval & 0x0fffu);
	pps[27] = static_cast<uint8_t>(d.firstLineBpgOffset & 0x1fu);
	put16(28u, d.nflBpgOffset);
	put16(30u, d.sliceBpgOffset);
	put16(32u, d.initialOffset);
	put16(34u, d.finalOffset);
	pps[36] = static_cast<uint8_t>(d.flatnessMinQp & 0x1fu);
	pps[37] = static_cast<uint8_t>(d.flatnessMaxQp & 0x1fu);
	put16(38u, d.rcModelSize);
	pps[40] = static_cast<uint8_t>(d.rcEdgeFactor & 0x0fu);
	pps[41] = static_cast<uint8_t>(d.rcQuantIncrLimit0 & 0x1fu);
	pps[42] = static_cast<uint8_t>(d.rcQuantIncrLimit1 & 0x1fu);
	pps[43] = static_cast<uint8_t>(((d.rcTgtOffsetHi & 0x0fu) << 4) | (d.rcTgtOffsetLo & 0x0fu));
	for (size_t i = 0u; i < 14u; ++i) pps[44u + i] = d.rcBufThresh[i];
	for (size_t i = 0u; i < 15u; ++i) {
		const uint32_t w = (static_cast<uint32_t>(d.rangeMinQp[i] & 0x1fu) << 11) |
		                   (static_cast<uint32_t>(d.rangeMaxQp[i] & 0x1fu) << 6) |
		                   (static_cast<uint32_t>(d.rangeBpgOffset[i]) & 0x3fu);
		put16(58u + i * 2u, w);
	}
}

// DCN 4.01 true DPREFCLK bounds for DP_DTO modulo validation (rejects 0, 0xFFFFFFFF, or 100 MHz crystal).
constexpr uint32_t kDefaultDprefClkHz      = 720000000u;
constexpr uint32_t kMinPlausibleDprefClkHz = 400000000u;
constexpr uint32_t kMaxPlausibleDprefClkHz = 1200000000u;

inline uint32_t resolveDpDtoModuloHz(uint32_t hwDpRefClkHz, uint32_t snapDtoModulo) {
	if (hwDpRefClkHz >= kMinPlausibleDprefClkHz && hwDpRefClkHz <= kMaxPlausibleDprefClkHz) {
		return hwDpRefClkHz;
	}
	if (snapDtoModulo >= kMinPlausibleDprefClkHz && snapDtoModulo <= kMaxPlausibleDprefClkHz) {
		return snapDtoModulo;
	}
	return kDefaultDprefClkHz;
}

// ---- Hardware callback interface (injectable for both kernel and host tests) ----
struct Hw {
	void *cookie;
	uint32_t (*rdSeg)(void *cookie, uint32_t segIdx, uint32_t off);
	bool (*wrSeg)(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val);
	bool (*raiseClocks)(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz);
	// Action: 1=ENABLE(rate,lanes), 2=DISABLE, 3=SET_DRIVE(swing/ffe, preEmph/hpoInst)
	bool (*phyControl)(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
	                   uint8_t swing, uint8_t preEmph);
	uint64_t (*nowUs)(void *cookie);
	void (*delayUs)(void *cookie, uint32_t us);
	rdna4aux::Io auxIo;
	// Optional raw 64-byte (16-dword) DMUB inbox1 command submission (used by HDMI TMDS DPMS).
	bool (*dmubSubmit)(void *cookie, const uint32_t cmdDwords[16]) = nullptr;
	// Optional true DPREFCLK in Hz (read from CLK0 PLL/DFS); 0 falls back to validated DP_DTO0_MODULO / 720 MHz.
	uint32_t dpRefClkHz = 0u;
	// Optional HPO-specific PHY callback (falls back to phyControl with swing=ffePreset, preEmph=hpoInstance).
	bool (*hpoPhyControl)(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
	                      uint8_t ffePreset, uint8_t hpoInstance) = nullptr;
};

inline rdna4uhbr::HpoHw makeHpoHw(const Hw &hw) {
	rdna4uhbr::HpoHw h {};
	h.cookie = hw.cookie;
	h.rdSeg = hw.rdSeg;
	h.wrSeg = hw.wrSeg;
	h.delayUs = hw.delayUs;
	h.auxIo = hw.auxIo;
	h.phyControl = hw.hpoPhyControl ? hw.hpoPhyControl : hw.phyControl;
	return h;
}

struct TimingRegs {
	uint32_t hTotal, hBlankSE, hSyncA, hSyncACntl, hTimingManualBit;
	uint32_t vTotal, vTotalMin, vTotalMax, vBlankSE, vSyncA, vSyncACntl;
	uint32_t vStartup, vUpdate, vReady, pstateReg, vtgCtrl;
	uint32_t msa1, msa2, msa3, msa4;
	uint32_t dtoPhase, dtoModulo, dtoInt;
	uint32_t hTotalVal, hBlankEnd, vBlankEnd;
};

// Compute OTG + VTG + MSA + DP_DTO register values for any timing (matches optc1_program_timing & dccg401_set_dp_dto).
inline bool computeTimingRegs(const rdna4edidmodes::DetailedTiming &t,
                              uint32_t dtoModuloHz,
                              uint32_t curVUpdate, uint32_t curVReady,
                              TimingRegs *out) {
	if (!out || !t.width || !t.height || !t.hBlank || !t.vBlank || !t.pixelClockHz || !dtoModuloHz)
		return false;
	if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank)
		return false;

	const uint32_t hTotal = static_cast<uint32_t>(t.hTotal());
	const uint32_t vTotal = static_cast<uint32_t>(t.vTotal());
	const uint32_t hBlankEnd = t.hBlank - t.hSyncOffset;
	const uint32_t hBlankStart = hBlankEnd + t.width;
	const uint32_t vBlankEnd = t.vBlank - t.vSyncOffset;
	const uint32_t vBlankStart = vBlankEnd + t.height;
	if (hTotal > 0x7fffu || vTotal > 0x7fffu || hBlankStart > hTotal || vBlankStart > vTotal)
		return false;

	*out = TimingRegs {};
	out->hTotalVal = hTotal;
	out->hBlankEnd = hBlankEnd;
	out->vBlankEnd = vBlankEnd;
	out->hTotal = hTotal - 1u;
	out->hSyncA = (t.hSyncWidth << 16);
	out->hBlankSE = (hBlankEnd << 16) | hBlankStart;
	out->hSyncACntl = t.hPositive ? 0u : 1u;
	out->hTimingManualBit = otg_h_timing_manual_bit(t);
	out->vTotal = vTotal - 1u;
	out->vTotalMin = vTotal - 1u;
	out->vTotalMax = vTotal - 1u;
	out->vSyncA = (t.vSyncWidth << 16);
	out->vBlankSE = (vBlankEnd << 16) | vBlankStart;
	out->vSyncACntl = t.vPositive ? 0u : 1u;

	// VSTARTUP sits strictly inside [2, vBlankEnd - 2] (after VSYNC, before VACTIVE) for HUBP prefetch.
	uint32_t vStartup = (vBlankEnd > 6u) ? (vBlankEnd - 2u) : ((vBlankEnd > 2u) ? (vBlankEnd - 1u) : 1u);
	if (vStartup > 64u) vStartup = 64u;
	if (vStartup < 13u && vBlankEnd >= 15u) vStartup = 13u;
	out->vStartup = vStartup;
	out->vUpdate = curVUpdate ? curVUpdate : 0x014003e8u;
	out->vReady = curVReady ? curVReady : 0x0000012cu;
	out->pstateReg = (vStartup > 2u) ? (vStartup - 2u) : 1u;
	const uint32_t fp2 = (vStartup > vBlankEnd + 1u) ? (vStartup - (vBlankEnd + 1u)) : 1u;
	out->vtgCtrl = (vBlankStart << 16) | (fp2 & 0x7fffu);

	// DP1 MSA TIMING PARAM 1..4 (dcn_4_1_0_sh_mask.h).
	const uint32_t hPolBit = t.hPositive ? 0u : (1u << 31);
	const uint32_t vPolBit = t.vPositive ? 0u : (1u << 15);
	out->msa1 = (hTotal << 16) | vTotal;
	out->msa2 = (hBlankEnd << 16) | vBlankEnd;
	out->msa3 = hPolBit | (t.hSyncWidth << 16) | vPolBit | t.vSyncWidth;
	out->msa4 = (t.width << 16) | t.height;

	// DP_DTO (dccg401_set_dp_dto): pixclk = dtoInt * dtoModulo + dtoPhase.
	out->dtoModulo = dtoModuloHz;
	out->dtoInt = static_cast<uint32_t>(t.pixelClockHz / dtoModuloHz);
	out->dtoPhase = static_cast<uint32_t>(t.pixelClockHz - static_cast<uint64_t>(out->dtoInt) * dtoModuloHz);
	if (out->dtoInt > 15u) return false;
	return true;
}

// Bounded monotonic wall-clock budget for forward link ladder + rollback retrain.
constexpr uint64_t kModesetTotalBudgetUs = 1500000ULL;
constexpr uint64_t kRollbackMinBudgetUs  = 300000ULL;

// ---- DP 1.4 link training (Clock Recovery TPS1 + Channel EQ TPS4/TPS3/TPS2 + Passthrough + FEC) ----
__attribute__((noinline)) inline bool trainDpLink(const Hw &hw, const rdna4aux::ActiveOutput &out,
                        const rdna4aux::DpcdCaps &dpcd,
                        uint8_t rateCode, uint8_t lanes, bool enableFec,
                        uint64_t deadlineUs = 0ULL) {
	if (!hw.rdSeg || !hw.wrSeg || !hw.phyControl || !hw.delayUs) return false;
	if (!out.found || !out.isDp || !out.auxValid || lanes == 0u || lanes > 4u) return false;

	auto budgetExpired = [&]() -> bool {
		return deadlineUs != 0ULL && hw.nowUs && hw.nowUs(hw.cookie) >= deadlineUs;
	};
	auto sleepBounded = [&](uint32_t us) {
		if (us == 0u) return;
		if (deadlineUs != 0ULL && hw.nowUs) {
			const uint64_t now = hw.nowUs(hw.cookie);
			if (now >= deadlineUs) return;
			const uint64_t rem = deadlineUs - now;
			if (us > rem) us = static_cast<uint32_t>(rem);
		}
		if (us > 0u) hw.delayUs(hw.cookie, us);
	};
	if (budgetExpired()) return false;

	const uint32_t link = (out.link < 4u) ? out.link : out.dig;
	const uint32_t be = link * kSeg2DigStride;

	auto sendIt = [&](bool trained) -> bool {
		uint32_t lc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0LinkCntl + be);
		if (lc == 0xffffffffu) return false;
		lc = trained ? (lc | (1u << 4)) : (lc & ~(1u << 4));
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0LinkCntl + be, lc)) return false;
		uint32_t dphy = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be);
		if (dphy != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be, dphy & ~(1u << 16)); // DPHY_BYPASS = 0
		}
		uint32_t prbs = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0DphyPrbsCntl + be);
		if (prbs != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0DphyPrbsCntl + be, prbs & ~1u); // DPHY_PRBS_EN = 0
		}
		return true;
	};

	auto setPattern = [&](uint32_t patIdx, bool video) -> bool {
		if (video) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0DphyIntCtrl + be, 0u);
			uint32_t lf = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0LinkFraming + be);
			if (lf != 0xffffffffu) {
				lf = (lf & ~0x1103ffffu) | 0x2000u | (dpcd.enhancedFraming ? (1u << 28) : 0u);
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0LinkFraming + be, lf);
			}
			uint32_t sc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0ScramCntl + be);
			if (sc != 0xffffffffu) {
				sc = (sc & ~(0x3ffu << 8)) | (0x1ffu << 8);
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0ScramCntl + be, sc);
			}
			return sendIt(true);
		}
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0TrainPatSel + be, patIdx)) return false;
		return sendIt(false);
	};

	auto phyOff = [&]() {
		(void)hw.phyControl(hw.cookie, 2u, rateCode, lanes, 0u, 0u);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0TrainPatSel + be, 0u);
		uint32_t lc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0LinkCntl + be);
		if (lc != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0LinkCntl + be, lc & ~(1u << 4));
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0DphyIntCtrl + be, 0u);
	};

	auto sendDrive = [&](uint8_t swing, uint8_t preEmph) -> bool {
		for (uint8_t l = 0u; l < lanes; ++l) {
			if (!hw.phyControl(hw.cookie, 3u, rateCode, lanes, swing, preEmph)) return false;
		}
		return true;
	};

	static constexpr uint8_t kMaxPreForSwing[4] = { 3u, 2u, 1u, 0u };
	const uint32_t crWaitUs = (dpcd.dpcdRev >= 0x12u && dpcd.trainingAuxRdInt != 0u)
	                              ? (static_cast<uint32_t>(dpcd.trainingAuxRdInt) * 4000u)
	                              : 400u;
	const uint32_t eqWaitUs = (dpcd.trainingAuxRdInt != 0u)
	                              ? (static_cast<uint32_t>(dpcd.trainingAuxRdInt) * 4000u)
	                              : 4000u;
	const uint32_t eqWaitClamped = eqWaitUs > 16000u ? 16000u : eqWaitUs;
	const uint32_t crWaitClamped = crWaitUs > 16000u ? 16000u : crWaitUs;

	// Disable transmitter cleanly before the first training attempt (device.cpp: offFirst = true).
	phyOff();

	for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
		if (attempt > 0u) {
			const uint8_t d3 = 0x02u;
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0600u, &d3, 1u);
			phyOff();
			if (budgetExpired()) return false;
			sleepBounded(attempt * 50000u);
			if (budgetExpired()) return false;
		}

		// enc1_configure_encoder: lane count + scrambler advance, and FEC disabled during training.
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0Config + be, (lanes - 1u) & 3u)) return false;
		uint32_t scram = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0ScramCntl + be);
		if (scram != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0ScramCntl + be, scram | (1u << 4));
		}
		uint32_t dphy = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be);
		if (dphy != 0xffffffffu) {
			dphy &= ~(1u << 4); // DPHY_FEC_EN = 0 during training
			if (enableFec) dphy |= (1u << 5); // DPHY_FEC_READY_SHADOW = 1
			else dphy &= ~(1u << 5);
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be, dphy);
		}
		if (!hw.phyControl(hw.cookie, 1u, rateCode, lanes, 0u, 0u)) return false;

		// Wake sink to D0, set/clear FEC_READY (DPCD 0x0120), exit training, configure coding/spread/link.
		const uint8_t d0 = 0x01u;
		(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0600u, &d0, 1u);
		// 8b/10b link training runs with repeaters transparent; 128b/132b training leaves them
		// non-transparent.
		if (dpcd.lttprPresent) {
			const uint8_t transparent = rdna4uhbr::kLttprModeTransparent;
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, rdna4uhbr::kDpcdPhyRepeaterMode,
			                          &transparent, 1u);
		}
		// A 128b/132b link sets MST_EN. The sink keeps it across a warm reboot or a teardown that
		// could not reach it, and would then reject the SST stream.
		if ((dpcd.codingCap & 0x02u) != 0u) {
			const uint8_t mstmOff = 0x00u;
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, rdna4uhbr::kDpcdMstmCtrl, &mstmOff, 1u);
		}
		if ((dpcd.fecCap & 1u) != 0u) {
			const uint8_t fecReady = enableFec ? 1u : 0u;
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0120u, &fecReady, 1u);
		}
		const uint8_t zero = 0x00u;
		const uint8_t coding8b10b = 0x01u;
		const uint8_t downspread = (dpcd.maxDownspread & 1u) ? 0x10u : 0x00u;
		(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0102u, &zero, 1u);
		(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0108u, &coding8b10b, 1u);
		(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0107u, &downspread, 1u);
		const uint8_t linkCfg[2] = {
			rateCode,
			static_cast<uint8_t>(lanes | (dpcd.enhancedFraming ? 0x80u : 0x00u))
		};
		if (!rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0100u, linkCfg, 2u)) return false;

		// ---- Stage 1: Clock Recovery (TPS1) ----
		if (!setPattern(0u, false)) return false; // TPS1
		uint8_t swing = 0u, preEmph = 0u;
		uint8_t dpcdTrain[5] = { 0x21u, 0u, 0u, 0u, 0u }; // TPS1 + scrambling disabled
		bool crOk = false;
		for (uint32_t iter = 0u; iter < 5u; ++iter) {
			if (!sendDrive(swing, preEmph)) return false;
			const uint8_t laneVal = static_cast<uint8_t>((swing & 3u) | (swing == 3u ? 0x04u : 0u) |
			                                             ((preEmph & 3u) << 3) | (preEmph == 3u ? 0x20u : 0u));
			for (uint8_t l = 0u; l < lanes; ++l) dpcdTrain[1u + l] = laneVal;
			const bool wOk = (iter == 0u)
			                     ? rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0102u, dpcdTrain, 1u + lanes)
			                     : rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0103u, dpcdTrain + 1u, lanes);
			if (!wOk) return false;
			sleepBounded(crWaitClamped);
			uint8_t st[6] {};
			if (!rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, 0x0202u, st, 6u)) return false;
			crOk = true;
			for (uint8_t l = 0u; l < lanes; ++l) {
				const uint8_t nib = (st[l / 2u] >> ((l & 1u) * 4u)) & 0x0fu;
				if ((nib & 0x01u) == 0u) crOk = false;
			}
			if (crOk) break;
			if (swing == 3u || budgetExpired()) break;
			uint8_t nextSw = 0u, nextPe = 0u;
			for (uint8_t l = 0u; l < lanes; ++l) {
				const uint8_t adj = (st[4u + l / 2u] >> ((l & 1u) * 4u)) & 0x0fu;
				const uint8_t sw = adj & 3u;
				const uint8_t pe = (adj >> 2) & 3u;
				if (sw > nextSw) nextSw = sw;
				if (pe > nextPe) nextPe = pe;
			}
			if (nextPe > kMaxPreForSwing[nextSw]) nextPe = kMaxPreForSwing[nextSw];
			swing = nextSw;
			preEmph = nextPe;
		}
		if (!crOk) {
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0102u, &zero, 1u);
			continue;
		}

		// ---- Stage 2: Channel Equalization (TPS4 for HBR3 if supported, else TPS3, else TPS2) ----
		const uint32_t eqHwPat = (rateCode >= 0x1eu && dpcd.tps4Supported) ? 3u
		                       : (dpcd.tps3Supported ? 2u : 1u);
		const uint8_t eqDpcdPat = (eqHwPat == 3u) ? 0x07u : (eqHwPat == 2u ? 0x23u : 0x22u);
		if (!setPattern(eqHwPat, false)) return false;
		dpcdTrain[0] = eqDpcdPat;

		bool eqOk = false;
		for (uint32_t iter = 0u; iter < 6u; ++iter) {
			if (!sendDrive(swing, preEmph)) return false;
			const uint8_t laneVal = static_cast<uint8_t>((swing & 3u) | (swing == 3u ? 0x04u : 0u) |
			                                             ((preEmph & 3u) << 3) | (preEmph == 3u ? 0x20u : 0u));
			for (uint8_t l = 0u; l < lanes; ++l) dpcdTrain[1u + l] = laneVal;
			const bool wOk = (iter == 0u)
			                     ? rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0102u, dpcdTrain, 1u + lanes)
			                     : rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0103u, dpcdTrain + 1u, lanes);
			if (!wOk) return false;
			sleepBounded(eqWaitClamped);
			uint8_t st[6] {};
			if (!rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, 0x0202u, st, 6u)) return false;
			bool crStill = true;
			eqOk = (st[2] & 0x01u) != 0u; // INTERLANE_ALIGN_DONE
			for (uint8_t l = 0u; l < lanes; ++l) {
				const uint8_t nib = (st[l / 2u] >> ((l & 1u) * 4u)) & 0x0fu;
				if ((nib & 0x01u) == 0u) crStill = false;
				if ((nib & 0x07u) != 0x07u) eqOk = false; // CR + EQ + SYM_LOCK
			}
			if (!crStill) { eqOk = false; break; }
			if (eqOk || budgetExpired()) break;
			uint8_t nextSw = 0u, nextPe = 0u;
			for (uint8_t l = 0u; l < lanes; ++l) {
				const uint8_t adj = (st[4u + l / 2u] >> ((l & 1u) * 4u)) & 0x0fu;
				const uint8_t sw = adj & 3u;
				const uint8_t pe = (adj >> 2) & 3u;
				if (sw > nextSw) nextSw = sw;
				if (pe > nextPe) nextPe = pe;
			}
			if (nextPe > kMaxPreForSwing[nextSw]) nextPe = kMaxPreForSwing[nextSw];
			swing = nextSw;
			preEmph = nextPe;
		}

		// End training pattern -> passthrough video idle mode.
		(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0102u, &zero, 1u);
		if (!eqOk) continue;

		if (!setPattern(0u, true)) return false;

		// Enable FEC on source after link training completes (enc2_fec_set_enable).
		if (enableFec) {
			uint32_t dphyNow = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be);
			if (dphyNow != 0xffffffffu) {
				dphyNow |= (1u << 4) | (1u << 5);
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be, dphyNow);
				for (uint32_t i = 0u; i < 20u; ++i) {
					const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be);
					if (r == 0xffffffffu || (r & (1u << 6)) != 0u) break;
					hw.delayUs(hw.cookie, 100u);
				}
			}
		}

		// Post-training link stability check (dptrain.cpp: wait 5ms, check LANE0_1..ALIGN).
		sleepBounded(5000u);
		uint8_t post[3] {};
		if (rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, 0x0202u, post, 3u)) {
			bool up = (post[2] & 0x01u) != 0u;
			for (uint8_t l = 0u; l < lanes; ++l) {
				const uint8_t nib = (post[l / 2u] >> ((l & 1u) * 4u)) & 0x0fu;
				if ((nib & 0x07u) != 0x07u) up = false;
			}
			if (up) return true;
		}
	}
	return false;
}

// Train DP link starting at startRate with HBR3 -> HBR2 -> HBR1 downgrade fallback on training failure,
// only stepping down to rates that still satisfy requiredKbps.
__attribute__((noinline)) inline bool trainDpLinkWithFallback(const Hw &hw, const rdna4aux::ActiveOutput &out,
                                    const rdna4aux::DpcdCaps &dpcd,
                                    uint8_t startRate, uint8_t lanes, bool enableFec,
                                    uint64_t requiredKbps, uint64_t marginNum, uint64_t marginDen,
                                    uint8_t *trainedRateOut = nullptr,
                                    uint64_t deadlineUs = 0ULL) {
	const uint8_t minFloorRate = (startRate <= 0x06u) ? 0x06u : 0x0au;
	for (uint8_t rate = clamp8b10bRate(startRate); rate >= minFloorRate; rate = nextLowerDpRate(rate)) {
		if (deadlineUs != 0ULL && hw.nowUs && hw.nowUs(hw.cookie) >= deadlineUs) break;
		if (requiredKbps > 0ULL &&
		    !linkFitsBandwidth(rate, lanes, requiredKbps, marginNum, marginDen, enableFec)) {
			break;
		}
		if (trainDpLink(hw, out, dpcd, rate, lanes, enableFec, deadlineUs)) {
			if (trainedRateOut) *trainedRateOut = rate;
			return true;
		}
		if (rate <= minFloorRate) break;
	}
	return false;
}

// ---- Program OPTC DSC framing (must be called under OTG_MASTER_UPDATE_LOCK) ----
inline void configureOptcDsc(const Hw &hw, uint32_t otg, bool enable,
                             const DscParams *d, bool isHdmiFrl = false) {
	const uint32_t optcBase = otg * kSeg2OdmStride;
	const uint32_t otgBase  = otg * kSeg2OtgStride;
	uint32_t dfmt = hw.rdSeg(hw.cookie, 2u, kSeg2OptcDataFmt + optcBase);
	const uint32_t vsync = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VSyncACntl + otgBase);
	if (enable && d) {
		if (dfmt != 0xffffffffu) {
			dfmt = (dfmt & ~(3u << 4)) | (1u << 4); // OPTC_DSC_MODE = 1 (single-stream DSC)
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataFmt + optcBase, dfmt);
		}
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcBytesPerPx + optcBase, d->optcBytesPerPixel);
		const uint32_t curW = hw.rdSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + optcBase);
		const uint32_t segW = (curW != 0xffffffffu && (curW & 0x1fffu) != 0u)
		                          ? (curW & 0x1fffu)
		                          : (d->picWidth & 0x1fffu);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + optcBase,
		               segW | ((d->sliceWidth & 0x1fffu) << 16));
		if (vsync != 0xffffffffu) {
			const uint32_t nextVsync = isHdmiFrl ? (vsync | (1u << 8)) : (vsync & ~(1u << 8));
			if (nextVsync != vsync) {
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncACntl + otgBase, nextVsync);
			}
		}
	} else {
		if (dfmt != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataFmt + optcBase, dfmt & ~(3u << 4));
		}
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcBytesPerPx + optcBase, 0u);
		const uint32_t curW = hw.rdSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + optcBase);
		if (curW != 0xffffffffu && (curW & (0x1fffu << 16)) != 0u) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + optcBase, curW & 0x1fffu);
		}
		if (vsync != 0xffffffffu && (vsync & (1u << 8)) != 0u) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncACntl + otgBase, vsync & ~(1u << 8));
		}
	}
}

// ---- Power-ungate DSC0..3 domain (dcn32_dsc_pg_control: DOMAIN16..19_PG_CONFIG/STATUS) ----
inline void setDscPowerGate(const Hw &hw, uint32_t dscInst, bool powerOn) {
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || dscInst >= 4u) return;
	const uint32_t pgCfgReg  = kSeg2Domain16PgCfg + dscInst * 2u;
	const uint32_t pgStatReg = kSeg2Domain16PgStat + dscInst * 2u;
	const uint32_t origReq = hw.rdSeg(hw.cookie, 2u, kSeg2DcIpReqCntl);
	if (origReq != 0xffffffffu && (origReq & 1u) == 0u) {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2DcIpReqCntl, origReq | 1u);
	}
	uint32_t cfg = hw.rdSeg(hw.cookie, 2u, pgCfgReg);
	if (cfg != 0xffffffffu) {
		if (powerOn) {
			cfg = (cfg & ~(1u << 8)) | 1u; // DOMAIN_POWER_GATE = 0, DOMAIN_POWER_FORCEON = 1
		} else {
			cfg = (cfg & ~1u) | (1u << 8); // DOMAIN_POWER_FORCEON = 0, DOMAIN_POWER_GATE = 1
		}
		(void)hw.wrSeg(hw.cookie, 2u, pgCfgReg, cfg);
		const uint32_t wantState = powerOn ? 0u : 2u;
		for (uint32_t i = 0u; i < 1000u; ++i) {
			const uint32_t st = hw.rdSeg(hw.cookie, 2u, pgStatReg);
			if (st == 0xffffffffu || ((st >> 30) & 3u) == wantState) break;
			hw.delayUs(hw.cookie, 1u);
		}
	}
	if (origReq != 0xffffffffu && (origReq & 1u) == 0u) {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2DcIpReqCntl, origReq & ~1u);
	}
}

// ---- DCN 4.01 VPG SRAM wake & generic packet upload helpers ----
constexpr uint32_t kVpgMemLightSleepDis     = (1u << 0);
constexpr uint32_t kVpgMemLightSleepForce   = (1u << 4);
constexpr uint32_t kVpgMemPwrState          = (1u << 8);
constexpr uint32_t kVpgGenericConflictOcc   = (1u << 1);
constexpr uint32_t kVpgGenericConflictClr   = (1u << 4);
constexpr uint32_t kVpgGenericDataIndexMask = 0x000000ffu;

// Wake VPG generic-packet SRAM and poll VPG_GSP_MEM_PWR_STATE (bit 8) == 0 fail-closed.
inline bool wakeVpgSram(const Hw &hw, uint32_t digBase) {
	uint32_t vpgPwr = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg0MemPwr + digBase);
	if (vpgPwr == 0xffffffffu) return false;
	const uint32_t wantPwr = (vpgPwr & ~kVpgMemLightSleepForce) | kVpgMemLightSleepDis;
	if (wantPwr != vpgPwr) {
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Vpg0MemPwr + digBase, wantPwr)) return false;
	}
	for (uint32_t i = 0u; i < 500u; ++i) {
		const uint32_t cur = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg0MemPwr + digBase);
		if (cur == 0xffffffffu) return false;
		if ((cur & kVpgMemPwrState) == 0u) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	return false;
}

// Upload 9 dwords into VPG slot 0..14: poll VPG_GENERIC_CONFLICT_OCCURED (bit 1) fail-closed,
// clear conflict, RMW VPG_GENERIC_PACKET_ACCESS_CTRL, write data, and RMW VPG_GSP_IMMEDIATE_UPDATE_CTRL.
inline bool writeVpgSlotWords(const Hw &hw, uint32_t digBase, uint32_t slot, const uint32_t words[9]) {
	if (slot > 14u || !words) return false;
	uint32_t st = 0u;
	bool conflictFree = false;
	for (uint32_t i = 0u; i <= 50u; ++i) {
		st = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg0Status + digBase);
		if (st == 0xffffffffu) return false;
		if ((st & kVpgGenericConflictOcc) == 0u) {
			conflictFree = true;
			break;
		}
		if (i < 50u && hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	if (!conflictFree) return false;

	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Vpg0Status + digBase, st | kVpgGenericConflictClr)) return false;

	const uint32_t accPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg0AccessCtrl + digBase);
	if (accPrev == 0xffffffffu) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Vpg0AccessCtrl + digBase,
	              (accPrev & ~kVpgGenericDataIndexMask) | (slot * 9u))) {
		return false;
	}
	for (uint32_t dw = 0u; dw < 9u; ++dw) {
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Vpg0PacketData + digBase, words[dw])) return false;
	}

	const uint32_t immPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg0ImmUpdate + digBase);
	if (immPrev == 0xffffffffu) return false;
	return hw.wrSeg(hw.cookie, 2u, kSeg2Vpg0ImmUpdate + digBase, immPrev | (1u << slot));
}

constexpr uint32_t kPpsFirstSlot = 11u;
constexpr uint32_t kPpsSlotCount = 4u;

struct DscEngineSnapshot {
	uint32_t forward, dto, top, interfaceConfig, config0, config1;
	uint32_t pps[23];
};

inline bool captureDscEngine(const Hw &hw, uint32_t pipe, DscEngineSnapshot &s) {
	const uint32_t dtoReg = seg1DscClkDtoParam(pipe);
	if (dtoReg == 0xFFFFFFFFu) return false;
	const uint32_t base = pipe * kSeg2DscStride;
	s.forward = hw.rdSeg(hw.cookie, 2u, kSeg2Dscrm0Forward + pipe);
	s.dto = hw.rdSeg(hw.cookie, 1u, dtoReg);
	s.top = hw.rdSeg(hw.cookie, 2u, kSeg2DscTop0Ctrl + base);
	s.interfaceConfig = hw.rdSeg(hw.cookie, 2u, kSeg2Dsccif0Cfg0 + base);
	s.config0 = hw.rdSeg(hw.cookie, 2u, kSeg2Dscc0Cfg0 + base);
	s.config1 = hw.rdSeg(hw.cookie, 2u, kSeg2Dscc0Cfg1 + base);
	if (s.forward == UINT32_MAX || s.dto == UINT32_MAX || s.top == UINT32_MAX ||
	    s.interfaceConfig == UINT32_MAX || s.config0 == UINT32_MAX || s.config1 == UINT32_MAX) return false;
	for (uint32_t i = 0u; i < 23u; ++i) {
		s.pps[i] = hw.rdSeg(hw.cookie, 2u, kSeg2Dscc0Pps0 + base + i);
	}
	return true;
}

inline bool restoreDscEngine(const Hw &hw, uint32_t pipe, const DscEngineSnapshot &s) {
	const uint32_t dtoReg = seg1DscClkDtoParam(pipe);
	if (dtoReg == 0xFFFFFFFFu) return false;
	const uint32_t base = pipe * kSeg2DscStride;
	const uint32_t dtoCtrl = hw.rdSeg(hw.cookie, 1u, kSeg1DscClkDtoCtrl);
	if (dtoCtrl == UINT32_MAX) return false;
	bool ok = hw.wrSeg(hw.cookie, 1u, dtoReg, s.dto);
	ok &= hw.wrSeg(hw.cookie, 1u, kSeg1DscClkDtoCtrl, dtoCtrl | (1u << pipe));
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2DscTop0Ctrl + base, s.top);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dsccif0Cfg0 + base, s.interfaceConfig);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dscc0Cfg0 + base, s.config0);
	ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dscc0Cfg1 + base, s.config1);
	for (uint32_t i = 0u; i < 23u; ++i) {
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dscc0Pps0 + base + i, s.pps[i]);
	}
	return ok && hw.wrSeg(hw.cookie, 2u, kSeg2Dscrm0Forward + pipe, s.forward);
}

inline void unpackDscPps128FromEngine(const DscEngineSnapshot &s, bool dualDsc, uint8_t pps[128]) {
	memset(pps, 0, 128u);
	auto put16 = [&](size_t off, uint32_t v) {
		pps[off]      = static_cast<uint8_t>((v >> 8) & 0xffu);
		pps[off + 1u] = static_cast<uint8_t>(v & 0xffu);
	};
	pps[0] = static_cast<uint8_t>(s.pps[0] & 0xffu);
	pps[3] = static_cast<uint8_t>((((s.pps[0] >> 28) & 0x0fu) << 4) | ((s.pps[0] >> 24) & 0x0fu));
	pps[4] = static_cast<uint8_t>(((s.pps[1] >> 8) & 0x03u) | (((s.pps[1] >> 12) & 0x03u) << 4));
	pps[5] = static_cast<uint8_t>(s.pps[1] & 0xffu);
	put16(6u, (s.pps[2] >> 16) & 0xffffu);
	const uint32_t engWidth = s.pps[2] & 0xffffu;
	put16(8u, dualDsc ? (engWidth * 2u) : engWidth);
	put16(10u, (s.pps[3] >> 16) & 0xffffu);
	put16(12u, s.pps[3] & 0xffffu);
	put16(14u, (s.pps[1] >> 16) & 0xffffu);
	put16(16u, s.pps[4] & 0x03ffu);
	put16(18u, (s.pps[4] >> 16) & 0xffffu);
	pps[21] = static_cast<uint8_t>(s.pps[5] & 0x3fu);
	put16(22u, (s.pps[5] >> 16) & 0xffffu);
	put16(24u, s.pps[6] & 0x0fffu);
	pps[27] = static_cast<uint8_t>((s.pps[6] >> 16) & 0x1fu);
	put16(28u, s.pps[7] & 0xffffu);
	put16(30u, (s.pps[7] >> 16) & 0xffffu);
	put16(32u, s.pps[9] & 0xffffu);
	put16(34u, (s.pps[9] >> 16) & 0xffffu);
	pps[36] = static_cast<uint8_t>(s.pps[10] & 0x1fu);
	pps[37] = static_cast<uint8_t>((s.pps[10] >> 8) & 0x1fu);
	put16(38u, (s.pps[10] >> 16) & 0xffffu);
	pps[40] = static_cast<uint8_t>(s.pps[11] & 0x0fu);
	pps[41] = static_cast<uint8_t>((s.pps[11] >> 8) & 0x1fu);
	pps[42] = static_cast<uint8_t>((s.pps[11] >> 16) & 0x1fu);
	pps[43] = static_cast<uint8_t>((((s.pps[11] >> 28) & 0x0fu) << 4) | ((s.pps[11] >> 24) & 0x0fu));
	for (uint32_t w = 0u; w < 3u; ++w) {
		for (uint32_t b = 0u; b < 4u; ++b) {
			pps[44u + w * 4u + b] = static_cast<uint8_t>((s.pps[12u + w] >> (b * 8u)) & 0xffu);
		}
	}
	pps[56] = static_cast<uint8_t>(s.pps[15] & 0xffu);
	pps[57] = static_cast<uint8_t>((s.pps[15] >> 8) & 0xffu);
	auto unpackRange = [&](size_t idx, uint32_t raw16) {
		const uint32_t w = ((raw16 & 0x1fu) << 11) | (((raw16 >> 5) & 0x1fu) << 6) | ((raw16 >> 10) & 0x3fu);
		put16(58u + idx * 2u, w);
	};
	unpackRange(0u, (s.pps[15] >> 16) & 0xffffu);
	for (size_t r = 0u; r < 7u; ++r) {
		unpackRange(1u + r * 2u, s.pps[16u + r] & 0xffffu);
		unpackRange(2u + r * 2u, (s.pps[16u + r] >> 16) & 0xffffu);
	}
}

inline bool captureDscPackets(const Hw &hw, uint32_t digBase, uint32_t (&slots)[kPpsSlotCount][9]) {
	if (!wakeVpgSram(hw, digBase)) return false;
	const uint32_t accessReg = kSeg2Vpg0AccessCtrl + digBase;
	const uint32_t savedIndex = hw.rdSeg(hw.cookie, 2u, accessReg);
	if (savedIndex == UINT32_MAX) return false;
	bool ok = true;
	for (uint32_t p = 0u; p < kPpsSlotCount && ok; ++p) {
		for (uint32_t word = 0u; word < 9u; ++word) {
			const uint32_t index = (savedIndex & ~kVpgGenericDataIndexMask) | ((kPpsFirstSlot + p) * 9u + word);
			if (!hw.wrSeg(hw.cookie, 2u, accessReg, index)) {
				ok = false;
				break;
			}
			slots[p][word] = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg0PacketData + digBase);
		}
		ok &= (slots[p][0] & 0x00ffff00u) == 0x007f1000u;
	}
	if (!hw.wrSeg(hw.cookie, 2u, accessReg, savedIndex)) return false;
	return ok;
}

// ---- Program a single DCN 4.01 DSCC engine (dscInst 0..3) and DSCRM routing ----
inline bool configureSingleDscEngine(const Hw &hw, uint32_t dscInst, uint32_t oppPipe,
                                     bool enable, const DscParams *d, uint32_t slicesForEngine,
                                     uint32_t enginePicWidth = 0u) {
	if (!hw.rdSeg || !hw.wrSeg || dscInst >= 4u || oppPipe >= 4u) return false;
	const uint32_t dtoReg = seg1DscClkDtoParam(dscInst);
	if (dtoReg == 0xFFFFFFFFu) return false;
	const uint32_t dscBase = dscInst * kSeg2DscStride;
	if (!enable) {
		bool ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dscrm0Forward + dscInst, 0u);
		// Guard DSC_TOP_CTRL against power-gated DOMAIN16..19 (PG_STATUS[31:30] != 0)
		// so disabling ODM/DSC teardown never hits a powered-down DSC block.
		const uint32_t pgStat = hw.rdSeg(hw.cookie, 2u, kSeg2Domain16PgStat + dscInst * 2u);
		if (pgStat != 0xffffffffu && ((pgStat >> 30) & 3u) == 0u) {
			uint32_t top = hw.rdSeg(hw.cookie, 2u, kSeg2DscTop0Ctrl + dscBase);
			if (top != 0xffffffffu) ok &= hw.wrSeg(hw.cookie, 2u, kSeg2DscTop0Ctrl + dscBase, top & ~1u);
		}
		uint32_t dscClk = hw.rdSeg(hw.cookie, 1u, kSeg1DscClkDtoCtrl);
		ok &= dscClk != 0xffffffffu && hw.wrSeg(hw.cookie, 1u, kSeg1DscClkDtoCtrl, dscClk & ~(1u << dscInst));
		ok &= hw.wrSeg(hw.cookie, 1u, dtoReg, 0u);
		return ok;
	}
	if (!d || slicesForEngine == 0u || slicesForEngine > 4u) return false;
	const uint32_t ppsPicWidth = (enginePicWidth != 0u) ? enginePicWidth : d->picWidth;
	if (ppsPicWidth == 0u) return false;

	// 0. Power-ungate DSC domain BEFORE writing any DSC registers (UEFI GOP leaves DOMAIN16..19 gated off).
	setDscPowerGate(hw, dscInst, true);

	// 1. Enable DSCCLK DTO (PHASE=1, MODULO=1, DSCCLK<n>_EN=1).
	if (!hw.wrSeg(hw.cookie, 1u, dtoReg, (1u << 16) | 1u)) return false;
	uint32_t dscClk = hw.rdSeg(hw.cookie, 1u, kSeg1DscClkDtoCtrl);
	if (dscClk == 0xffffffffu) return false;
	if (!hw.wrSeg(hw.cookie, 1u, kSeg1DscClkDtoCtrl, dscClk | (1u << dscInst))) return false;

	// 2. Enable DSC_TOP clock.
	uint32_t top = hw.rdSeg(hw.cookie, 2u, kSeg2DscTop0Ctrl + dscBase);
	if (top == 0xffffffffu) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2DscTop0Ctrl + dscBase, top | 1u)) return false;

	// 3. Program DSCCIF + DSCC CONFIG0/1 + PPS_CONFIG0..22 (dsc401_set_config).
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dsccif0Cfg0 + dscBase, ((d->bpc & 0x0fu) << 16))) return false;
	const uint32_t verMinor = d->dscVersionMinor ? (d->dscVersionMinor & 0x0fu) : 2u;
	const uint32_t ichReset = (slicesForEngine > 1u) ? 0x0fu : 0u;
	// DSC v1.2 sets ALTERNATE_ICH_ENCODING_EN = 1 (bit 8); DSC v1.1 keeps it 0.
	const uint32_t altIch = (verMinor >= 2u) ? (1u << 8) : 0u;
	const uint32_t slicesHCode = (slicesForEngine - 1u) & 3u;
	const uint32_t slicesVCode = d->numSlicesV ? ((d->numSlicesV - 1u) & 0xffffu) : 0u;
	const uint32_t cfg0 = ichReset | (slicesHCode << 4) | altIch | (slicesVCode << 16);
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dscc0Cfg0 + dscBase, cfg0)) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dscc0Cfg1 + dscBase, d->rcBufferModelSize & 0x3ffffu)) return false;

	const uint32_t ppsBase = kSeg2Dscc0Pps0 + dscBase;
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 0u,
	               verMinor | (1u << 4) | (encodeDscLineBufDepth(d->lineBufDepth) << 24) |
	               ((d->bpc & 0x0fu) << 28));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 1u,
	               (d->bppX16 & 0x3ffu) | (1u << 12) | (d->blockPredEnable ? (1u << 13) : 0u) |
	               (d->sliceChunkSize << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 2u, (ppsPicWidth & 0xffffu) | (d->picHeight << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 3u, (d->sliceWidth & 0xffffu) | (d->sliceHeight << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 4u, (d->initialXmitDelay & 0x3ffu) | (d->initialDecDelay << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 5u, (d->initialScaleValue & 0x3fu) | (d->scaleIncrementInterval << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 6u, (d->scaleDecrementInterval & 0xfffu) | (d->firstLineBpgOffset << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 7u, (d->nflBpgOffset & 0xffffu) | (d->sliceBpgOffset << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 8u, 0u);
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 9u, (d->initialOffset & 0xffffu) | (d->finalOffset << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 10u, (d->flatnessMinQp & 0x1fu) | ((d->flatnessMaxQp & 0x1fu) << 8) | (d->rcModelSize << 16));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 11u, (d->rcEdgeFactor & 0xfu) | ((d->rcQuantIncrLimit0 & 0x1fu) << 8) |
	               ((d->rcQuantIncrLimit1 & 0x1fu) << 16) | ((d->rcTgtOffsetLo & 0xfu) << 24) | ((d->rcTgtOffsetHi & 0xfu) << 28));
	auto pack4 = [](const uint8_t *p) -> uint32_t {
		return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
		       (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
	};
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 12u, pack4(d->rcBufThresh + 0u));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 13u, pack4(d->rcBufThresh + 4u));
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 14u, pack4(d->rcBufThresh + 8u));
	auto packRange = [&](size_t idx) -> uint32_t {
		return (static_cast<uint32_t>(d->rangeMinQp[idx] & 0x1fu)) |
		       (static_cast<uint32_t>(d->rangeMaxQp[idx] & 0x1fu) << 5) |
		       ((static_cast<uint32_t>(d->rangeBpgOffset[idx]) & 0x3fu) << 10);
	};
	(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 15u, static_cast<uint32_t>(d->rcBufThresh[12]) |
	               (static_cast<uint32_t>(d->rcBufThresh[13]) << 8) | (packRange(0u) << 16));
	for (size_t r = 0u; r < 7u; ++r) {
		(void)hw.wrSeg(hw.cookie, 2u, ppsBase + 16u + static_cast<uint32_t>(r),
		               packRange(1u + r * 2u) | (packRange(2u + r * 2u) << 16));
	}

	// 4. Route OPP -> DSC (DSCRM). (OPTC DSC framing is programmed while OTG is stopped / locked.)
	return hw.wrSeg(hw.cookie, 2u, kSeg2Dscrm0Forward + dscInst, 1u | (oppPipe << 4));
}

// ---- Program DCN 4.1 DSC (1-pipe or 2:1 ODM combine) + VPG PPS SDP + VBID6 + DPCD 0x0160 ----
__attribute__((noinline)) inline bool configureDscHardware(const Hw &hw, const rdna4aux::ActiveOutput &out,
                                 bool enable, const DscParams *d,
                                 uint32_t partnerPipe = kNoPartnerPipe,
                                 uint32_t primaryPipe = kNoPartnerPipe) {
	if (!hw.rdSeg || !hw.wrSeg) return false;
	const uint32_t otg = out.otg;
	const uint32_t priPipe = (primaryPipe < 4u) ? primaryPipe : otg;
	const uint32_t digBase = out.dig * kSeg2DigStride;
	const bool dualDsc = (partnerPipe < 4u && partnerPipe != priPipe);

	if (!enable) {
		// Disable DSC on sink first, then stream encoder (GSP11/VBID6), DSCRM, DSC_TOP, DSCCLK.
		const uint8_t dscOff = 0u;
		bool ok = rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0160u, &dscOff, 1u);
		if (out.isHpo) {
			const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
			ok &= rdna4uhbr::configureHpoDscPps(hpoHw, out.hpoStreamEnc, false, nullptr, true);
		} else {
			uint32_t gsp = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + digBase);
			ok &= gsp != 0xffffffffu && hw.wrSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + digBase, gsp & ~(1u << 4));
			uint32_t sec2 = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + digBase);
			ok &= sec2 != 0xffffffffu && hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + digBase, sec2 & ~(1u << 28));
			uint32_t vbid = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaVbidMisc + digBase);
			ok &= vbid != 0xffffffffu && hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaVbidMisc + digBase, vbid & ~0xffff8000u);
		}
		ok &= configureSingleDscEngine(hw, priPipe, priPipe, false, nullptr, 0u);
		if (dualDsc) ok &= configureSingleDscEngine(hw, partnerPipe, partnerPipe, false, nullptr, 0u);
		return ok;
	}
	if (!d) return false;

	if (dualDsc && ((d->numSlicesH % 2u) != 0u || (d->picWidth % 2u) != 0u)) return false;
	const uint32_t perEngineSlices = dualDsc ? (d->numSlicesH / 2u) : d->numSlicesH;
	const uint32_t perEngineWidth  = dualDsc ? (d->picWidth / 2u) : d->picWidth;
	if (!configureSingleDscEngine(hw, priPipe, priPipe, true, d, perEngineSlices, perEngineWidth)) return false;
	if (dualDsc) {
		if (!configureSingleDscEngine(hw, partnerPipe, partnerPipe, true, d, perEngineSlices, perEngineWidth)) {
			(void)configureSingleDscEngine(hw, priPipe, priPipe, false, nullptr, 0u);
			return false;
		}
	}

	uint8_t pps[128] {};
	packDscPps128(*d, pps);
	if (out.isHpo) {
		const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
		if (!rdna4uhbr::configureHpoDscPps(hpoHw, out.hpoStreamEnc, true, pps, true)) return false;
	} else {
		// 5. Power on VPG SRAM (vpg31_poweron), wait for VPG_GSP_MEM_PWR_STATE == 0, and upload 128-byte VESA PPS SDP into packets 11..14 + VBID[6].
		if (!wakeVpgSram(hw, digBase)) return false;
		uint32_t sec2 = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + digBase);
		if (sec2 != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + digBase, sec2 | (1u << 28)); // DP_SEC_GSP11_PPS
		uint32_t afmt = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0AfmtCntl + digBase);
		if (afmt != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0AfmtCntl + digBase, afmt | 1u); // AFMT_AUDIO_CLOCK_EN
		for (uint32_t pIdx = 0u; pIdx < kPpsSlotCount; ++pIdx) {
			const uint32_t pkt = kPpsFirstSlot + pIdx;
			uint32_t pktWords[9] {};
			// SDP header: hb0=0, hb1=0x10 (PPS), hb2=127, hb3=0
			pktWords[0] = (0x10u << 8) | (127u << 16);
			for (uint32_t dw = 0u; dw < 8u; ++dw) {
				const uint8_t *src = pps + pIdx * 32u + dw * 4u;
				pktWords[1u + dw] = static_cast<uint32_t>(src[0]) | (static_cast<uint32_t>(src[1]) << 8) |
				                    (static_cast<uint32_t>(src[2]) << 16) | (static_cast<uint32_t>(src[3]) << 24);
			}
			if (!writeVpgSlotWords(hw, digBase, pkt, pktWords)) return false;
		}
		// VBID[6] CompressedStream_Flag line number MUST be > PPS transmit line number (2 < 3).
		uint32_t gsp = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + digBase);
		if (gsp != 0xffffffffu) {
			gsp = (gsp & ~0xffff0020u) | (2u << 16); // LINE_NUM=2, LINE_REFERENCE=0
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + digBase, gsp);
		}
		uint32_t vbid = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaVbidMisc + digBase);
		if (vbid != 0xffffffffu) {
			vbid = (vbid & ~0xffff8000u) | (3u << 16); // DP_VBID6_LINE_REFERENCE=0, DP_VBID6_LINE_NUM=3
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaVbidMisc + digBase, vbid);
		}
		if (gsp != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + digBase, gsp | (1u << 4)); // DP_SEC_GSP11_ENABLE=1
		}
		uint32_t sec = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + digBase);
		if (sec != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + digBase, sec | 1u); // DP_SEC_STREAM_ENABLE=1
	}

	// 6. Enable DSC on sink (DPCD 0x0160 = 1) before unblanking the compressed stream.
	const uint8_t dscOn = 1u;
	return rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0160u, &dscOn, 1u);
}

// Resolve all HUBP/CNVC pipe indices feeding `otg` from ODM<otg>_OPTC_DATA_SOURCE_SELECT.
// Handles 1:1 identity, cross-mapped HUBP != OTG, and 2:1 / 4:1 ODM combine partner pipes.
// Returns 0 (fail-closed) when OPTC_DATA_SOURCE_SELECT explicitly unmaps all segments (0xFFFF0000).
inline uint32_t resolveOtgHubpPipes(const Hw &hw, uint32_t otg, uint32_t pipesOut[4]) {
	if (!pipesOut || otg >= 4u) return 0u;
	const uint32_t srcSel = hw.rdSeg
	                            ? hw.rdSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + otg * kSeg2OdmStride)
	                            : 0u;
	if (srcSel == 0u || srcSel == 0xffffffffu) {
		pipesOut[0] = otg;
		return 1u;
	}
	const uint32_t segCountMinus1 = srcSel & 3u;
	uint32_t count = 0u;
	for (uint32_t s = 0u; s <= segCountMinus1; ++s) {
		const uint32_t p = (srcSel >> (16u + s * 4u)) & 0x0Fu;
		if (p == 0x0Fu || p >= 4u) continue;
		bool seen = false;
		for (uint32_t k = 0u; k < count; ++k) {
			if (pipesOut[k] == p) { seen = true; break; }
		}
		if (!seen && count < 4u) pipesOut[count++] = p;
	}
	return count;
}

// Deterministically clear DPP CM_CONTROL.CM_BYPASS (UEFI GOP / reset default = 1)
// after initializing CM sub-blocks to identity, strictly under caller's OTG update lock.
// When CM_BYPASS is already 0, leave CM registers untouched so active CM_POST_CSC is preserved.
inline bool ensureCmEnabledLocked(const Hw &hw, uint32_t pipe) {
	if (!hw.rdSeg || !hw.wrSeg || pipe >= 4u) return false;
	constexpr uint32_t kCmControlBypassBit = 0x00000001u;
	constexpr uint32_t kCmHdrMultMask      = 0x0007ffffu; // 19-bit S1.6.12 including sign bit 18
	constexpr uint32_t kCmHdrMultOne       = 0x0001f000u; // +1.0 in DCN S1.6.12
	const uint32_t cb = pipe * kSeg2CnvcStride;
	const uint32_t cmCtl = hw.rdSeg(hw.cookie, 2u, kSeg2DppCmControl + cb);
	if (cmCtl == 0xffffffffu) return false;
	if ((cmCtl & kCmControlBypassBit) == 0u) return true;
	const uint32_t hdrVal = hw.rdSeg(hw.cookie, 2u, kSeg2DppCmHdrMultCoef + cb);
	if (hdrVal == 0xffffffffu) return false;
	const uint32_t regs[] = {
		kSeg2DppCmPostCscCntl + cb,
		kSeg2DppCmBiasCrR + cb,
		kSeg2DppCmBiasYgCbB + cb,
		kSeg2DppCmDealpha + cb,
		kSeg2DppCmCoefFormat + cb,
		kSeg2DppCmGamcorCntl + cb,
		kSeg2DppCmHdrMultCoef + cb,
		kSeg2DppCmControl + cb,
	};
	const uint32_t vals[] = {
		0u,
		0u,
		0u,
		0u,
		0u,
		0u,
		(hdrVal & ~kCmHdrMultMask) | kCmHdrMultOne,
		cmCtl & ~kCmControlBypassBit,
	};
	for (uint32_t i = 0u; i < sizeof(regs) / sizeof(regs[0]); ++i) {
		if (!hw.wrSeg(hw.cookie, 2u, regs[i], vals[i])) return false;
	}
	return true;
}

// Program a single HUBP + DPP/CNVC pipe's surface pixel format for depth 0 (ARGB8888, fmt 8) or
// depth 1 (ARGB2101010, fmt 10). Caller must hold OTG_MASTER_UPDATE_LOCK for the owning OTG.
// Restores non-swapped ARGB HUBPRET crossbar (B=2/R=3), standard CNVC_FORMAT_CONTROL, and
// clears UEFI GOP CM_CONTROL.CM_BYPASS with identity sub-blocks.
inline bool programPlaneFormatLocked(const Hw &hw, uint32_t pipe, int32_t depth) {
	if (!hw.rdSeg || !hw.wrSeg || pipe >= 4u || (depth != 0 && depth != 1)) return false;
	constexpr uint32_t kHubpRetCbCrMask     = 0x00f00000u;
	constexpr uint32_t kHubpRetArgbBar      = (2u << 20) | (3u << 22);
	constexpr uint32_t kCnvcFmtCntlStandard = 0x24000100u; // ALPHA_EN=1, CROSSBAR R=0/G=1/B=2, CNVC_BYPASS=0, CNV16=0
	const uint32_t fmt = (depth == 1) ? 10u : 8u;
	const uint32_t hb = pipe * kSeg2HubpStride;
	const uint32_t cb = pipe * kSeg2CnvcStride;

	const uint32_t hubpRet = hw.rdSeg(hw.cookie, 2u, kSeg2HubpRet0Control + hb);
	const uint32_t surfCfg = hw.rdSeg(hw.cookie, 2u, kSeg2Hubp0SurfConfig + hb);
	const uint32_t cnvcPix = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0PixFmt + cb);
	const uint32_t cnvcCtl = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0FmtCntl + cb);
	if (hubpRet == 0xffffffffu || surfCfg == 0xffffffffu || cnvcPix == 0xffffffffu || cnvcCtl == 0xffffffffu) {
		return false;
	}

	if ((hubpRet & kHubpRetCbCrMask) != kHubpRetArgbBar) {
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2HubpRet0Control + hb, (hubpRet & ~kHubpRetCbCrMask) | kHubpRetArgbBar)) {
			return false;
		}
	}
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Hubp0SurfConfig + hb, (surfCfg & ~0x7fu) | fmt)) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Cnvc0PixFmt + cb, (cnvcPix & ~0x17fu) | fmt)) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Cnvc0FmtCntl + cb, kCnvcFmtCntlStandard)) return false;
	if (depth == 1) {
		// Map 2-bit alpha {0,1,2,3} -> {0x00, 0x55, 0xAA, 0xFF} (Linux cnv_alpha_2bit_lut defaults).
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Cnvc0Alpha2BitLut + cb, 0xffaa5500u)) return false;
	}
	if (!ensureCmEnabledLocked(hw, pipe)) return false;
	return true;
}

// Atomic depth-only plane format transition under OTG_MASTER_UPDATE_LOCK (no link retrain).
// Programs every HUBP/CNVC pipe feeding `otg` (including cross-mapped HUBP and 2:1 ODM partners).
// When fmtLinkBpc != 0, also synchronizes FMT_BIT_DEPTH_CONTROL and FMT_DYNAMIC_EXP_CNTL on each
// pipe inside the same OTG lock so same-timing 60 Hz depth switches never inherit raw GOP FMT=0.
inline bool programPlaneFormat(const Hw &hw, uint32_t otg, int32_t depth,
                               uint8_t fmtLinkBpc = 0u, bool fmtIsDvi = false,
                               bool fmtIsRgb = true) {
	if (!hw.rdSeg || !hw.wrSeg || otg >= 4u || (depth != 0 && depth != 1)) return false;
	uint32_t pipes[4] {};
	const uint32_t nPipes = resolveOtgHubpPipes(hw, otg, pipes);
	if (nPipes == 0u) return false;

	uint32_t origRet[4] {};
	uint32_t origSurf[4] {};
	uint32_t origPix[4] {};
	uint32_t origCtl[4] {};
	uint32_t origLut[4] {};
	uint32_t origCmCtl[4] {};
	uint32_t origFmtBpc[4] {};
	uint32_t origFmtDyn[4] {};
	for (uint32_t i = 0u; i < nPipes; ++i) {
		const uint32_t hb = pipes[i] * kSeg2HubpStride;
		const uint32_t cb = pipes[i] * kSeg2CnvcStride;
		const uint32_t fb = pipes[i] * kSeg2FmtStride;
		origRet[i]   = hw.rdSeg(hw.cookie, 2u, kSeg2HubpRet0Control + hb);
		origSurf[i]  = hw.rdSeg(hw.cookie, 2u, kSeg2Hubp0SurfConfig + hb);
		origPix[i]   = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0PixFmt + cb);
		origCtl[i]   = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0FmtCntl + cb);
		origLut[i]   = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0Alpha2BitLut + cb);
		origCmCtl[i] = hw.rdSeg(hw.cookie, 2u, kSeg2DppCmControl + cb);
		if (fmtLinkBpc != 0u) {
			origFmtBpc[i] = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + fb);
			origFmtDyn[i] = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + fb);
		}
		if (origRet[i] == 0xffffffffu || origSurf[i] == 0xffffffffu ||
		    origPix[i] == 0xffffffffu || origCtl[i] == 0xffffffffu ||
		    origCmCtl[i] == 0xffffffffu) {
			return false;
		}
	}

	const uint32_t ob = otg * kSeg2OtgStride;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 1u)) return false;
	bool lockHeld = false;
	// Poll >1 full 50/60 Hz frame so transient VUPDATE contention never drops the lock.
	for (uint32_t us = 0u; us < 25000u; us += 10u) {
		const uint32_t st = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob);
		if (st == 0xffffffffu) break;
		if ((st & kOtgLockStatusMask) == kOtgLockStatusMask) {
			lockHeld = true;
			break;
		}
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	if (!lockHeld) {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u);
		return false;
	}
	bool ok = true;
	for (uint32_t i = 0u; ok && i < nPipes; ++i) {
		ok = programPlaneFormatLocked(hw, pipes[i], depth);
		if (ok && fmtLinkBpc != 0u) {
			const uint32_t fb = pipes[i] * kSeg2FmtStride;
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + fb, fmtBitDepthControl(fmtLinkBpc, fmtIsRgb)) &&
			     hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + fb, fmtDynamicExpControl(fmtLinkBpc, fmtIsDvi));
		}
	}
	if (!ok) {
		for (uint32_t i = 0u; i < nPipes; ++i) {
			const uint32_t hb = pipes[i] * kSeg2HubpStride;
			const uint32_t cb = pipes[i] * kSeg2CnvcStride;
			const uint32_t fb = pipes[i] * kSeg2FmtStride;
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2HubpRet0Control + hb, origRet[i]);
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Hubp0SurfConfig + hb, origSurf[i]);
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Cnvc0PixFmt + cb, origPix[i]);
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Cnvc0FmtCntl + cb, origCtl[i]);
			if (origLut[i] != 0xffffffffu) {
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2Cnvc0Alpha2BitLut + cb, origLut[i]);
			}
			if (origCmCtl[i] != 0xffffffffu) {
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2DppCmControl + cb, origCmCtl[i]);
			}
			if (fmtLinkBpc != 0u) {
				if (origFmtBpc[i] != 0xffffffffu) {
					(void)hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + fb, origFmtBpc[i]);
				}
				if (origFmtDyn[i] != 0xffffffffu) {
					(void)hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + fb, origFmtDyn[i]);
				}
			}
		}
	}
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u);
	return ok;
}

// ---- DP 1.4 HDR10 signaling (VSC SDP rev5 + HDR Static Metadata SDP, VPG slots 0 & 3) ----
constexpr uint32_t kDpSecStreamEnable       = (1u << 0);
constexpr uint32_t kDpSecGsp0Enable         = (1u << 20); // VSC SDP (VPG slot 0)
constexpr uint32_t kDpSecGsp3Enable         = (1u << 23); // HDR SMD SDP (VPG slot 3)
constexpr uint32_t kDpMsaMiscVscColorimetry = 0x00000040u; // DP_MSA_MISC1 bit 6
constexpr uint8_t  kDpColorimetrySrgb       = 0x00u;
constexpr uint8_t  kDpColorimetryBt2020Rgb  = 0x06u;
constexpr uint8_t  kHdrEotfSdr              = 0u;
constexpr uint8_t  kHdrEotfPq               = 2u; // SMPTE ST.2084

struct HdrMeta {
	uint8_t eotf;           // 0 = Traditional Gamma SDR, 2 = SMPTE ST.2084 PQ
	uint8_t metadataType;   // 0 = Static Metadata Type 1
	uint16_t primaryX[3];   // CTA-861-G display_primaries_x[0..2] (0.00002 units; G, B, R per ST.2086)
	uint16_t primaryY[3];   // CTA-861-G display_primaries_y[0..2] (0.00002 units; G, B, R per ST.2086)
	uint16_t whiteX;        // white_point_x (0.00002 units)
	uint16_t whiteY;        // white_point_y (0.00002 units)
	uint16_t maxLuminance;  // max_display_mastering_luminance (cd/m^2)
	uint16_t minLuminance;  // min_display_mastering_luminance (0.0001 cd/m^2)
	uint16_t maxCll;        // max_cll (cd/m^2) -> DB24..DB25
	uint16_t maxFall;       // max_fall (cd/m^2) -> DB26..DB27
};

inline HdrMeta defaultBt2020HdrMeta(uint16_t maxLum = 1000u, uint16_t minLum = 50u,
                                    uint16_t maxCll = 1000u, uint16_t maxFall = 400u) {
	HdrMeta m {};
	m.eotf = kHdrEotfPq;
	m.metadataType = 0u;
	// Standard BT.2020 primaries (G, B, R) and D65 white point in 0.00002 CIE 1931 units.
	m.primaryX[0] = 8500u;  m.primaryY[0] = 39850u; // G (0.170, 0.797)
	m.primaryX[1] = 6550u;  m.primaryY[1] = 2300u;  // B (0.131, 0.046)
	m.primaryX[2] = 35400u; m.primaryY[2] = 14600u; // R (0.708, 0.292)
	m.whiteX = 15635u;      m.whiteY = 16450u;      // D65 (0.3127, 0.3290)
	m.maxLuminance = maxLum;
	m.minLuminance = minLum;
	m.maxCll = maxCll;
	m.maxFall = maxFall;
	return m;
}

constexpr uint32_t kDefaultHdrRefWhiteNits = 203u; // ITU-R BT.2408 SDR reference white

// Convert 64-byte Apple IOFBHDRMetaDataV1 (R/G/B primary order, Avg before Max) into CTA-861-G HdrMeta
// (G/B/R primary order per ST.2086, MaxCLL before MaxFALL). Falls back to BT.2020/D65 if primaries are zero.
inline void hdrMetaFromAppleV1(const uint8_t raw64[64], HdrMeta *out, uint32_t *refWhiteNitsOut = nullptr) {
	if (!out) return;
	auto rdLe16 = [&](size_t off) -> uint16_t {
		return static_cast<uint16_t>(static_cast<uint16_t>(raw64[off]) |
		                             (static_cast<uint16_t>(raw64[off + 1u]) << 8));
	};
	*out = defaultBt2020HdrMeta();
	if (raw64) {
		const uint16_t rx = rdLe16(0u),  ry = rdLe16(2u);
		const uint16_t gx = rdLe16(4u),  gy = rdLe16(6u);
		const uint16_t bx = rdLe16(8u),  by = rdLe16(10u);
		const uint16_t wx = rdLe16(12u), wy = rdLe16(14u);
		if ((rx | ry | gx | gy | bx | by) != 0u) {
			out->primaryX[0] = gx; out->primaryY[0] = gy;
			out->primaryX[1] = bx; out->primaryY[1] = by;
			out->primaryX[2] = rx; out->primaryY[2] = ry;
		}
		if ((wx | wy) != 0u) {
			out->whiteX = wx;
			out->whiteY = wy;
		}
		out->maxLuminance = rdLe16(16u);
		out->minLuminance = rdLe16(18u);
		out->maxFall      = rdLe16(20u); // Apple desiredLightLevel_Avg -> CTA MaxFALL
		out->maxCll       = rdLe16(22u); // Apple desiredLightLevel_Max -> CTA MaxCLL
	}
	if (refWhiteNitsOut) *refWhiteNitsOut = kDefaultHdrRefWhiteNits;
}

// Pack 36-byte DP 1.4 VSC SDP rev5 (4 B header + 32 B DB[0..31]) for RGB444 full range.
// Matches Linux drm_dp_vsc_sdp_pack (DP 1.4a Table 2-116 / 2-117).
inline void packVscSdpRev5(uint8_t bpc, uint8_t colorimetry, uint8_t out[36]) {
	memset(out, 0, 36u);
	out[0] = 0x00u; // HB0: SDP ID
	out[1] = 0x07u; // HB1: DP_SDP_VSC
	out[2] = 0x05u; // HB2: revision 5 (pixel encoding/colorimetry format)
	out[3] = 0x13u; // HB3: valid data bytes = 0x13 (DB0..DB18)
	// DB0..DB15 = 0 (out[4..19])
	out[20] = static_cast<uint8_t>(colorimetry & 0x0fu);             // DB16: RGB (0<<4) | colorimetry
	out[21] = static_cast<uint8_t>(dpComponentDepthCode(bpc) & 0x0fu); // DB17: VESA full range (0<<7) | bpc code
	out[22] = 0x00u;                                                 // DB18: content type undefined
}

// Pack 36-byte DP 1.4 HDR Static Metadata SDP (4 B header + 32 B DB[0..31]).
// Matches Linux amdgpu_dm fill_hdr_info_packet + hdmi_drm_infoframe_pack_only (CTA-861-G).
inline void packHdrSmdSdp(const HdrMeta &meta, uint8_t out[36]) {
	memset(out, 0, 36u);
	auto putLe16 = [&](size_t off, uint16_t v) {
		out[off]     = static_cast<uint8_t>(v & 0xffu);
		out[off + 1] = static_cast<uint8_t>((v >> 8) & 0xffu);
	};
	out[0] = 0x00u; // HB0
	out[1] = 0x87u; // HB1: DRM InfoFrame SDP (0x80 | 0x07)
	out[2] = 0x1du; // HB2: payload length (29)
	out[3] = 0x4cu; // HB3: DP 1.4 version/length encoding (0x13 << 2)
	out[4] = 0x01u; // DB0: DRM InfoFrame version 1
	out[5] = 0x1au; // DB1: DRM InfoFrame length = 26 bytes
	out[6] = meta.eotf;
	out[7] = meta.metadataType;
	for (size_t i = 0u; i < 3u; ++i) {
		putLe16(8u + i * 4u, meta.primaryX[i]);
		putLe16(10u + i * 4u, meta.primaryY[i]);
	}
	putLe16(20u, meta.whiteX);
	putLe16(22u, meta.whiteY);
	putLe16(24u, meta.maxLuminance);
	putLe16(26u, meta.minLuminance);
	putLe16(28u, meta.maxCll);
	putLe16(30u, meta.maxFall);
}

// Upload a 36-byte SDP into VPG generic packet slot 0..10 (never touches DSC PPS slots 11..14).
inline bool uploadVpgGenericPacket(const Hw &hw, uint32_t dig, uint32_t slot, const uint8_t pkt[36]) {
	if (!hw.rdSeg || !hw.wrSeg || dig >= 4u || slot > 10u || !pkt) return false;
	const uint32_t db = dig * kSeg2DigStride;

	if (!wakeVpgSram(hw, db)) return false;

	uint32_t afmt = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0AfmtCntl + db);
	if (afmt != 0xffffffffu && (afmt & 1u) == 0u) {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0AfmtCntl + db, afmt | 1u);
	}

	uint32_t words[9] {};
	for (uint32_t dw = 0u; dw < 9u; ++dw) {
		const uint8_t *s = pkt + dw * 4u;
		words[dw] = static_cast<uint32_t>(s[0]) | (static_cast<uint32_t>(s[1]) << 8) |
		            (static_cast<uint32_t>(s[2]) << 16) | (static_cast<uint32_t>(s[3]) << 24);
	}
	return writeVpgSlotWords(hw, db, slot, words);
}

// Enter DP 1.4/2.1 HDR10 signaling (HDR SMD on VPG slot 3, optional VSC rev5 on slot 0 when DPCD 0x2210 bit 3 = 1).
// Supports both DIO (VPG0..3) and HPO UHBR (VPG5..8). Never touches PPS slots 11..14.
inline bool enterHdr10Signaling(const Hw &hw, const rdna4aux::ActiveOutput &out,
                                const rdna4aux::DpcdCaps &dpcd, uint8_t bpc,
                                const HdrMeta &meta, bool *usedVscOut = nullptr) {
	if (usedVscOut) *usedVscOut = false;
	if (!hw.rdSeg || !hw.wrSeg || !out.found || !out.isDp || out.dig >= 4u || bpc < 10u) return false;
	const bool useVsc = dpcd.valid && ((dpcd.dprxFeature & 0x08u) != 0u);

	uint8_t hdrPkt[36] {};
	packHdrSmdSdp(meta, hdrPkt);

	if (out.isHpo) {
		const uint32_t se = out.hpoStreamEnc;
		if (se >= 4u) return false;
		const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
		if (!rdna4uhbr::wakeHpoVpgSram(hpoHw, se)) return false;
		if (!rdna4uhbr::uploadHpoVpgGenericPacket(hpoHw, se, 3u, hdrPkt, hdrPkt + 4u, true)) return false;
		if (useVsc) {
			uint8_t vscPkt[36] {};
			packVscSdpRev5(bpc, kDpColorimetryBt2020Rgb, vscPkt);
			if (!rdna4uhbr::uploadHpoVpgGenericPacket(hpoHw, se, 0u, vscPkt, vscPkt + 4u, true)) return false;
			const uint32_t msa7Reg = rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + se * rdna4uhbr::kSeg2HpoStride + 7u;
			const uint32_t msa7 = hw.rdSeg(hw.cookie, 2u, msa7Reg);
			if (msa7 == 0xffffffffu ||
			    !hw.wrSeg(hw.cookie, 2u, msa7Reg, (msa7 & ~(0x80u << 24)) | (0x40u << 24))) {
				return false;
			}
			if (!rdna4uhbr::configureHpoGsp(hpoHw, se, 0u, true)) return false;
		}
		if (!rdna4uhbr::configureHpoGsp(hpoHw, se, 3u, true)) return false;
		if (usedVscOut) *usedVscOut = useVsc;
		return true;
	}

	const uint32_t db = out.dig * kSeg2DigStride;
	if (!uploadVpgGenericPacket(hw, out.dig, 3u, hdrPkt)) return false;

	if (useVsc) {
		uint8_t vscPkt[36] {};
		packVscSdpRev5(bpc, kDpColorimetryBt2020Rgb, vscPkt);
		if (!uploadVpgGenericPacket(hw, out.dig, 0u, vscPkt)) return false;
		const uint32_t msaMisc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db);
		if (msaMisc == 0xffffffffu) return false;
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db,
		              (msaMisc & ~0x80u) | kDpMsaMiscVscColorimetry)) {
			return false;
		}
	}

	const uint32_t sec = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
	if (sec == 0xffffffffu) return false;
	const uint32_t nextSec = sec | kDpSecStreamEnable | kDpSecGsp3Enable | (useVsc ? kDpSecGsp0Enable : 0u);
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db, nextSec)) return false;
	if (usedVscOut) *usedVscOut = useVsc;
	return true;
}

// CTA-861.3 recommends transmitting EOTF=0 SDR HDR-SMD for ~2 s on HDR exit before stopping GSP3.
// Kernel callers split HDR exit into beginHdr10Exit() (lock-free, zero busy-wait) + a timer-deferred
// finishHdr10ExitGsp3Disable() gated by HdrExitGsp3DeferState so no kernel lock is held across sleep.
constexpr uint32_t kHdrExitGsp3HoldMs   = 2000u;
constexpr uint32_t kHdrExitMinSdrHoldUs = 35000u;
constexpr uint32_t kHdrExitMaxSdrHoldUs = 120000u;

// Bounded >=2-frame (+4 ms margin) SDR HDR-SMD transmission hold for synchronous DP HDR10 exits.
constexpr uint32_t hdr_exit_sdr_hold_us(uint32_t refreshMilliHz) {
	const uint32_t hold = frame_period_us(refreshMilliHz) * 2u + 4000u;
	if (hold < kHdrExitMinSdrHoldUs) return kHdrExitMinSdrHoldUs;
	if (hold > kHdrExitMaxSdrHoldUs) return kHdrExitMaxSdrHoldUs;
	return hold;
}

struct HdrExitGsp3DeferState {
	bool     pending    { false };
	uint32_t generation { 0u };
	uint32_t dig        { 0u };
	uint32_t holdMs     { kHdrExitGsp3HoldMs };

	uint32_t arm(uint32_t digIdx, uint32_t delayMs = kHdrExitGsp3HoldMs) {
		++generation;
		if (generation == 0u) ++generation;
		pending = (digIdx < 4u);
		dig     = digIdx;
		holdMs  = (delayMs > 0u) ? delayMs : kHdrExitGsp3HoldMs;
		return generation;
	}

	void cancel() {
		++generation;
		if (generation == 0u) ++generation;
		pending = false;
	}

	bool shouldDisable(uint32_t expectedGen, uint32_t currentDig,
	                   bool hdrActive, bool dpmsBlanked, bool stopping) const {
		return pending && expectedGen != 0u && expectedGen == generation &&
		       dig < 4u && currentDig == dig && !hdrActive && !dpmsBlanked && !stopping;
	}

	bool complete(uint32_t expectedGen) {
		if (!pending || expectedGen == 0u || expectedGen != generation) return false;
		pending = false;
		return true;
	}
};

// Phase 1 of DP 1.4/2.1 HDR10 exit (non-blocking): upload EOTF=0 SDR HDR-SMD to VPG slot 3, clear
// DP_MSA_MISC[6] + GSP0, and ensure STREAM_ENABLE + GSP3 remain armed (even if an 8-bpc applyMode
// cleared GSP3 first) so the sink actually receives EOTF=0 frames during the CTA-861.3 hold window.
inline bool beginHdr10Exit(const Hw &hw, const rdna4aux::ActiveOutput &out) {
	if (!hw.rdSeg || !hw.wrSeg || !out.found || !out.isDp || out.dig >= 4u) return false;

	HdrMeta sdrMeta {};
	sdrMeta.eotf = kHdrEotfSdr;
	sdrMeta.metadataType = 0u;
	uint8_t sdrPkt[36] {};
	packHdrSmdSdp(sdrMeta, sdrPkt);

	if (out.isHpo) {
		const uint32_t se = out.hpoStreamEnc;
		if (se >= 4u) return false;
		const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
		if (rdna4uhbr::wakeHpoVpgSram(hpoHw, se)) {
			(void)rdna4uhbr::uploadHpoVpgGenericPacket(hpoHw, se, 3u, sdrPkt, sdrPkt + 4u, true);
		}
		const uint32_t msa7Reg = rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + se * rdna4uhbr::kSeg2HpoStride + 7u;
		const uint32_t msa7 = hw.rdSeg(hw.cookie, 2u, msa7Reg);
		if (msa7 == 0xffffffffu || !hw.wrSeg(hw.cookie, 2u, msa7Reg, msa7 & ~(0x40u << 24))) return false;
		return rdna4uhbr::configureHpoGsp(hpoHw, se, 0u, false) &&
		       rdna4uhbr::configureHpoGsp(hpoHw, se, 3u, true);
	}

	const uint32_t db = out.dig * kSeg2DigStride;
	(void)uploadVpgGenericPacket(hw, out.dig, 3u, sdrPkt);

	// Clear DP_MSA_MISC[6] (VSC colorimetry) before disabling GSP0 so the sink never sees
	// VSC-colorimetry signaling with GSP0 already off.
	const uint32_t msaMisc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db);
	if (msaMisc == 0xffffffffu) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db, msaMisc & ~kDpMsaMiscVscColorimetry)) return false;

	const uint32_t sec = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
	if (sec == 0xffffffffu) return false;
	return hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db,
	                (sec & ~kDpSecGsp0Enable) | kDpSecStreamEnable | kDpSecGsp3Enable);
}

// Phase 2 of DP 1.4/2.1 HDR10 exit: disable GSP3 once the deferred hold window has elapsed (or immediately
// during DPMS-off / teardown). Preserves DP_SEC_STREAM_ENABLE and PPS slots 11..14.
inline bool finishHdr10ExitGsp3Disable(const Hw &hw, uint32_t dig, bool isHpo = false) {
	if (!hw.rdSeg || !hw.wrSeg || dig >= 4u) return false;
	if (isHpo) {
		const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
		return rdna4uhbr::configureHpoGsp(hpoHw, dig, 3u, false);
	}
	const uint32_t db = dig * kSeg2DigStride;
	const uint32_t sec = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
	if (sec == 0xffffffffu) return false;
	return hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db, sec & ~kDpSecGsp3Enable);
}

// Synchronous helper combining EOTF=0 SDR HDR-SMD upload, optional caller-supplied delay,
// and MISC1[6]/GSP0/GSP3 disable. Default sdrHoldUs = 0u never stalls kernel locks;
// runtime HDR exit uses beginHdr10Exit() + timer-deferred finishHdr10ExitGsp3Disable().
inline bool exitHdr10Signaling(const Hw &hw, const rdna4aux::ActiveOutput &out,
                               uint32_t sdrHoldUs = 0u) {
	if (!hw.rdSeg || !hw.wrSeg || !out.found || !out.isDp || out.dig >= 4u) return false;
	if (sdrHoldUs == 0u) {
		return beginHdr10Exit(hw, out) &&
		       finishHdr10ExitGsp3Disable(hw, out.isHpo ? out.hpoStreamEnc : out.dig, out.isHpo);
	}
	HdrMeta sdrMeta {};
	sdrMeta.eotf = kHdrEotfSdr;
	sdrMeta.metadataType = 0u;
	uint8_t sdrPkt[36] {};
	packHdrSmdSdp(sdrMeta, sdrPkt);
	if (out.isHpo) {
		const uint32_t se = out.hpoStreamEnc;
		if (se >= 4u) return false;
		const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
		if (rdna4uhbr::wakeHpoVpgSram(hpoHw, se)) {
			(void)rdna4uhbr::uploadHpoVpgGenericPacket(hpoHw, se, 3u, sdrPkt, sdrPkt + 4u, true);
		}
		const uint32_t gsp3Reg = rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + 3u + se * rdna4uhbr::kSeg2HpoStride;
		const uint32_t gsp3Cur = hw.rdSeg(hw.cookie, 2u, gsp3Reg);
		if (gsp3Cur != 0xffffffffu && (gsp3Cur & 1u) == 0u) {
			(void)rdna4uhbr::configureHpoGsp(hpoHw, se, 3u, true);
		}
		if (hw.delayUs) hw.delayUs(hw.cookie, sdrHoldUs);
		const uint32_t msa7Reg = rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + se * rdna4uhbr::kSeg2HpoStride + 7u;
		const uint32_t msa7 = hw.rdSeg(hw.cookie, 2u, msa7Reg);
		if (msa7 == 0xffffffffu || !hw.wrSeg(hw.cookie, 2u, msa7Reg, msa7 & ~(0x40u << 24))) return false;
		return rdna4uhbr::configureHpoGsp(hpoHw, se, 0u, false) &&
		       rdna4uhbr::configureHpoGsp(hpoHw, se, 3u, false);
	}
	const uint32_t db = out.dig * kSeg2DigStride;
	(void)uploadVpgGenericPacket(hw, out.dig, 3u, sdrPkt);
	const uint32_t secPre = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
	if (secPre != 0xffffffffu &&
	    (secPre & (kDpSecStreamEnable | kDpSecGsp3Enable)) != (kDpSecStreamEnable | kDpSecGsp3Enable)) {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db,
		               secPre | kDpSecStreamEnable | kDpSecGsp3Enable);
	}
	if (hw.delayUs) hw.delayUs(hw.cookie, sdrHoldUs);

	const uint32_t msaMisc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db);
	if (msaMisc == 0xffffffffu) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db, msaMisc & ~kDpMsaMiscVscColorimetry)) return false;

	const uint32_t sec = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
	if (sec == 0xffffffffu) return false;
	return hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db, sec & ~(kDpSecGsp3Enable | kDpSecGsp0Enable));
}

// ---- Register snapshot for atomic rollback ----
struct PlaneFormatSnap {
	uint32_t pipe;
	uint32_t hubpSurfCfg;
	uint32_t cnvcPixFmt;
	uint32_t cnvcFmtCntl;
	uint32_t cnvcAlpha2BitLut;
	uint32_t cmControl;
};

struct Snapshot {
	bool valid;
	uint32_t otg, dig, link;
	uint8_t linkRate, lanes;
	bool dscWasOn, fecWasOn;
	uint32_t streamFmt; // pixel format register of the path in use (DP0 or HPO)
	bool wasHpo;
	uint32_t hpoStreamEnc, hpoLinkEnc, otgCtrl;
	uint32_t dtoPhase, dtoModulo, pixRateDiv;
	uint32_t symClkEn, digBeClk, digBeCntl, digBeEn, digFeClk, digFeCntl, digFeEn, digStreamMap;
	uint32_t hTotal, hBlankSE, hSyncA, hSyncACntl, hTimingCntl;
	uint32_t vTotal, vTotalMin, vTotalMax, vBlankSE, vSyncA, vSyncACntl;
	uint32_t vStartup, vUpdate, vReady, pstateReg, vtgCtrl;
	uint32_t optcDataSrc, optcMemCfg, optcDataFmt, optcBytesPerPx, optcWidthCtrl;
	uint32_t msa1, msa2, msa3, msa4, pixelFmt, msaColorim, msaMisc, secCntl, vidTiming, vidN, vidM, msaVbidMisc;
	rdna4uhbr::PayloadPlan hpoPayload;
	uint32_t hpoMsa[9], hpoMsaDb, hpoPixFmtDb, hpoHblankCntl;
	uint32_t hpoSdpCntl, hpoGsp0, hpoGsp3, hpoGsp11, hpoVbid;
	uint32_t hubpBlank0, fmtBitDepth, fmtDynExp;
	uint32_t partnerPipe, partnerFmtBitDepth, partnerFmtDynExp;
	uint32_t hubpSurfCfg, cnvcPixFmt, cnvcFmtCntl, cnvcAlpha2BitLut;
	uint32_t planePipeCount;
	PlaneFormatSnap planeSnaps[4];
};

inline PlaneFormatSnap capturePlaneFormatSnap(const Hw &hw, uint32_t pipe) {
	PlaneFormatSnap ps {};
	ps.pipe = pipe;
	const uint32_t hb = pipe * kSeg2HubpStride;
	const uint32_t cb = pipe * kSeg2CnvcStride;
	ps.hubpSurfCfg      = hw.rdSeg(hw.cookie, 2u, kSeg2Hubp0SurfConfig + hb);
	ps.cnvcPixFmt       = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0PixFmt + cb);
	ps.cnvcFmtCntl      = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0FmtCntl + cb);
	ps.cnvcAlpha2BitLut = hw.rdSeg(hw.cookie, 2u, kSeg2Cnvc0Alpha2BitLut + cb);
	ps.cmControl        = hw.rdSeg(hw.cookie, 2u, kSeg2DppCmControl + cb);
	return ps;
}

__attribute__((noinline)) inline bool captureSnapshot(const Hw &hw, const rdna4aux::ActiveOutput &out,
                            const rdna4aux::DpcdCaps &dpcd, Snapshot *s) {
	if (!s || !hw.rdSeg || !out.found || !out.isDp) return false;
	*s = Snapshot {};
	s->otg = out.otg;
	s->dig = out.dig;
	s->link = (out.link < 4u) ? out.link : out.dig;
	s->wasHpo = out.isHpo;
	s->hpoStreamEnc = out.isHpo ? out.hpoStreamEnc : (out.otg & 3u);
	s->hpoLinkEnc = out.isHpo ? out.hpoLinkEnc : (s->link & 3u);
	s->linkRate = dpcd.curLinkBwSet ? dpcd.curLinkBwSet : 0x14u;
	s->lanes = dpcd.curLaneCountSet ? dpcd.curLaneCountSet : 4u;
	const uint32_t ob = out.otg * kSeg2OtgStride;
	s->otgCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
	const uint32_t odmB = out.otg * kSeg2OdmStride;
	const uint32_t db = out.dig * kSeg2DigStride;
	const uint32_t be = s->link * kSeg2DigStride;
	uint32_t resolvedPipes[4] {};
	uint32_t nPipes = resolveOtgHubpPipes(hw, out.otg, resolvedPipes);
	if (nPipes == 0u) {
		resolvedPipes[0] = out.otg;
		nPipes = 1u;
	}
	const uint32_t primaryPipe = resolvedPipes[0];
	const uint32_t hb = primaryPipe * kSeg2HubpStride;
	const uint32_t fb = primaryPipe * kSeg2FmtStride;

	s->dtoPhase   = hw.rdSeg(hw.cookie, 1u, kSeg1DpDto0Phase + out.otg * 4u);
	s->dtoModulo  = hw.rdSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + out.otg * 4u);
	s->pixRateDiv = hw.rdSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv);
	s->symClkEn     = hw.rdSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + out.dig);
	s->digBeClk     = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeClkCntl + be);
	s->digBeCntl    = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeCntl + be);
	s->digBeEn      = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeEnCntl + be);
	s->digFeClk     = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FeClkCntl + db);
	s->digFeCntl    = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FeCntl + db);
	s->digFeEn      = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FeEnCntl + db);
	s->digStreamMap = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0StreamMap + out.dig);
	s->hTotal     = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HTotal + ob);
	s->hBlankSE   = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HBlankSE + ob);
	s->hSyncA     = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HSyncA + ob);
	s->hSyncACntl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HSyncACntl + ob);
	s->hTimingCntl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob);
	s->vTotal     = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotal + ob);
	s->vTotalMin  = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob);
	s->vTotalMax  = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob);
	s->vBlankSE   = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VBlankSE + ob);
	s->vSyncA     = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VSyncA + ob);
	s->vSyncACntl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VSyncACntl + ob);
	s->vStartup   = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VStartup + ob);
	s->vUpdate    = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VUpdate + ob);
	s->vReady     = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VReady + ob);
	s->pstateReg  = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0PstateReg + ob);
	s->vtgCtrl    = hw.rdSeg(hw.cookie, 2u, kSeg2Vtg0Control + out.otg);
	s->optcDataSrc    = hw.rdSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB);
	s->optcMemCfg     = hw.rdSeg(hw.cookie, 2u, kSeg2OptcMemCfg + odmB);
	s->optcDataFmt    = hw.rdSeg(hw.cookie, 2u, kSeg2OptcDataFmt + odmB);
	s->optcBytesPerPx = hw.rdSeg(hw.cookie, 2u, kSeg2OptcBytesPerPx + odmB);
	s->optcWidthCtrl  = hw.rdSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + odmB);
	s->msa1        = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaParam1 + db);
	s->msa2        = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaParam2 + db);
	s->msa3        = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaParam3 + db);
	s->msa4        = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaParam4 + db);
	s->pixelFmt    = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0PixelFormat + db);
	s->msaColorim  = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaColorim + db);
	s->msaMisc     = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db);
	s->secCntl     = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
	s->vidTiming   = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidTiming + db);
	s->vidN        = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidN + db);
	s->vidM        = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidM + db);
	s->msaVbidMisc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaVbidMisc + db);
	for (uint32_t i = 0u; i < 9u; ++i) s->hpoMsa[i] = 0xffffffffu;
	s->hpoMsaDb      = 0xffffffffu;
	s->hpoPixFmtDb   = 0xffffffffu;
	s->hpoHblankCntl = 0xffffffffu;
	s->hpoSdpCntl    = 0xffffffffu;
	s->hpoGsp0       = 0xffffffffu;
	s->hpoGsp3       = 0xffffffffu;
	s->hpoGsp11      = 0xffffffffu;
	s->hpoVbid       = 0xffffffffu;
	if (s->wasHpo && s->hpoStreamEnc < 4u) {
		if (s->hpoLinkEnc < 4u) {
			s->hpoPayload = rdna4uhbr::readUhbrPayload(makeHpoHw(hw), s->hpoStreamEnc, s->hpoLinkEnc);
		}
		const uint32_t seBase = s->hpoStreamEnc * rdna4uhbr::kSeg2HpoStride;
		s->hpoMsaDb      = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0MsaDb + seBase);
		s->hpoPixFmtDb   = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0PixFmtDb + seBase);
		for (uint32_t i = 0u; i < 9u; ++i) {
			s->hpoMsa[i] = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + seBase + i);
		}
		s->hpoHblankCntl = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0HblankCntl + seBase);
		s->hpoSdpCntl    = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0SdpCntl + seBase);
		s->hpoGsp0       = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seBase + 0u);
		s->hpoGsp3       = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seBase + 3u);
		s->hpoGsp11      = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seBase + 11u);
		s->hpoVbid       = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0VidVbid + seBase);
	}
	s->hubpBlank0  = hw.rdSeg(hw.cookie, 2u, kSeg2HubpReq0Blank0 + hb);
	s->fmtBitDepth = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + fb);
	s->fmtDynExp   = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + fb);
	s->partnerPipe = kNoPartnerPipe;
	s->partnerFmtBitDepth = 0xffffffffu;
	s->partnerFmtDynExp   = 0xffffffffu;
	if (s->optcDataSrc != 0xffffffffu && (s->optcDataSrc & 3u) == kOptcNumSeg2) {
		const uint32_t seg1 = (s->optcDataSrc >> 20u) & 0xfu;
		if (seg1 < 4u && seg1 != primaryPipe) {
			s->partnerPipe = seg1;
			const uint32_t pfb = seg1 * kSeg2FmtStride;
			s->partnerFmtBitDepth = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + pfb);
			s->partnerFmtDynExp   = hw.rdSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + pfb);
		}
	}
	s->planePipeCount = nPipes;
	for (uint32_t i = 0u; i < nPipes; ++i) {
		s->planeSnaps[i] = capturePlaneFormatSnap(hw, resolvedPipes[i]);
	}
	s->hubpSurfCfg      = s->planeSnaps[0].hubpSurfCfg;
	s->cnvcPixFmt       = s->planeSnaps[0].cnvcPixFmt;
	s->cnvcFmtCntl      = s->planeSnaps[0].cnvcFmtCntl;
	s->cnvcAlpha2BitLut = s->planeSnaps[0].cnvcAlpha2BitLut;
	const uint32_t dphy = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0DphyCntl + be);
	// Each path has its own pixel format register; DP0's says nothing about a live UHBR stream.
	const uint32_t streamFmt = (s->wasHpo && s->hpoStreamEnc < 4u)
	                               ? hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0PixFmt +
	                                                             s->hpoStreamEnc * rdna4uhbr::kSeg2HpoStride)
	                               : s->pixelFmt;
	s->streamFmt = streamFmt;
	s->dscWasOn = (streamFmt != 0xffffffffu) && ((streamFmt & 1u) != 0u);
	s->fecWasOn = (dphy != 0xffffffffu) && ((dphy & (1u << 4)) != 0u);
	s->valid = (s->dtoModulo != 0u && s->dtoModulo != 0xffffffffu && s->hTotal != 0xffffffffu);
	return s->valid;
}

inline uint32_t scaleU32Ratio(uint32_t val, uint64_t num, uint64_t den) {
	if (!den || val == 0u || val == 0xffffffffu) return val;
	const uint64_t r = (static_cast<uint64_t>(val) * num + den / 2ULL) / den;
	return (r > 0xffffffffULL) ? 0xffffffffu : static_cast<uint32_t>(r);
}

inline uint32_t scaleField(uint32_t reg, uint32_t shift, uint32_t widthMask, uint64_t num, uint64_t den) {
	if (reg == 0xffffffffu || !den) return reg;
	const uint32_t raw = (reg >> shift) & widthMask;
	uint32_t scaled = scaleU32Ratio(raw, num, den);
	if (raw > 0u && scaled == 0u) scaled = 1u;
	if (scaled > widthMask) scaled = widthMask;
	return (reg & ~(widthMask << shift)) | ((scaled & widthMask) << shift);
}

struct ApplyResult {
	uint32_t status;
	uint32_t measuredMilliHz;
	LinkTier tierUsed;
	bool rolledBack;
	uint32_t blankIdleUs { 0u };
	uint8_t trainedLinkRate { 0u };
	uint8_t trainedLanes { 0u };
	uint8_t bpcUsed { 0u };
	uint16_t dscBppX16 { 0u };
	bool odmCombined { false };
	uint32_t partnerPipe { kNoPartnerPipe };
	const char *failedStage { nullptr };
	rdna4det::Status crbStatus { rdna4det::kOk };
	bool uhbrActive { false };
	rdna4uhbr::TrainResult uhbrTrain {}; // last 128b/132b attempt; phyStep 0 means none was made
	uint32_t fallbackSteps { 0u };
	bool hdr10Applied { false };
	bool hdr10UsedVsc { false };
	uint32_t diagOptcG { 0u };
};

struct LinkLadderExecOut {
	bool linkReady { false };
	bool linkTrainingAttempted { false };
	bool hpoTouched { false };
	bool hpoCurrentlyActive { false };
	bool dioPhyTouched { false };
	uint8_t activeLinkRate { 0u };
	uint8_t activeLanes { 0u };
	uint8_t activeBpc { 8u };
	bool activeUseDsc { false };
	bool activeUseOdm { false };
	bool activeUseUhbr { false };
	LinkTier tierUsed { LinkTier::Unsupported };
	uint32_t fallbackSteps { 0u };
	const char *failedStage { nullptr };
	rdna4uhbr::TrainResult uhbrTrain {};
};

inline void rebindDigStreamHw(const Hw &hw, const rdna4aux::ActiveOutput &out,
                              uint32_t link, uint32_t db, uint32_t be) {
	// Exact hardware-verified DCN 4.1 stream-to-link binding (dpphy.cpp::streamSteps).
	uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeClkCntl + be);
	if (v != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0BeClkCntl + be, (v & ~0x7u) | 0x10u);
	v = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeEnCntl + be);
	if (v != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0BeEnCntl + be, v | 1u);
	v = hw.rdSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + out.dig);
	if (v != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 1u, kSeg1SymClkAClkEn + out.dig, (v & ~0x710u) | (link << 8) | 0x10u);
	v = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeCntl + be);
	if (v != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0BeCntl + be, v | (0x100u << out.dig));
	v = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FeClkCntl + db);
	if (v != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FeClkCntl + db, (v & ~0x17u) | 0x10u);
	v = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FeEnCntl + db);
	if (v != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FeEnCntl + db, v | 1u);
	v = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0StreamMap + out.dig);
	if (v != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0StreamMap + out.dig, (v & ~7u) | (link & 7u));
}

// Keep LinkFallbackLadder (8 x ModePlan) off applyMode()'s stack frame to respect -Wframe-larger-than=3072.
__attribute__((noinline)) inline LinkLadderExecOut executeLinkFallbackLadder(
    const Hw &hw, const rdna4uhbr::HpoHw &hpoHw, const rdna4aux::ActiveOutput &out,
    const rdna4aux::DpcdCaps &dpcd, const rdna4edidmodes::DetailedTiming &target,
    const Snapshot &snap, const ModePlan &rung0Plan,
    uint32_t maxDispClkKhz, uint32_t maxDppClkKhz,
    bool allowRetrain, bool allowDsc, bool forceRetrain,
    uint8_t sinkMaxBpc, uint8_t capBpc, bool allowOdm, bool allowUhbr,
    DegradedLinkCap *degradedCap,
    uint32_t activeSe, uint32_t activeLe, uint32_t link, uint32_t db, uint32_t be,
    DscParams *dscParamsOut, bool sameTiming,
    uint64_t ladderDeadlineUs = 0ULL) {
	LinkLadderExecOut eo {};
	eo.hpoCurrentlyActive = snap.wasHpo;
	bool dioPhyDisabled = snap.wasHpo;
	LinkFallbackLadder ladder = buildLinkFallbackLadder(
	    target, dpcd, maxDispClkKhz, maxDppClkKhz, allowRetrain, allowDsc,
	    sinkMaxBpc, capBpc, allowOdm, allowUhbr, degradedCap);
	if (ladder.count == 0u) return eo;
	ladder.rungs[0] = rung0Plan;

	if (ladderDeadlineUs == 0ULL) {
		ladderDeadlineUs = hw.nowUs(hw.cookie) + (kModesetTotalBudgetUs - kRollbackMinBudgetUs);
	}
	for (size_t rungIdx = 0u; rungIdx < ladder.count; ++rungIdx) {
		const ModePlan &cand = ladder.rungs[rungIdx];
		if (rungIdx > 0u && hw.nowUs(hw.cookie) >= ladderDeadlineUs) {
			eo.failedStage = "fallback-budget";
			break;
		}
		*dscParamsOut = DscParams {};
		if (cand.useDsc) {
			if (!computeDscParams(target.width, target.height, cand.dscSlicesH, cand.dscSliceHeight,
			                      cand.dscLineBufDepth, dscParamsOut,
			                      cand.dscBlockPred, cand.dscVersionMinor, cand.bpc, cand.dscBppX16)) {
				continue;
			}
		}
		const uint8_t candBpc = cand.bpc ? cand.bpc : 8u;

		if (cand.useUhbr) {
			const uint64_t streamKbps = rdna4uhbr::uhbrStreamKbps(
			    target, candBpc, cand.useDsc, cand.useDsc ? cand.dscSlicesH : 0u,
			    cand.useDsc ? dscParamsOut->bppX16 : 0u);
			const rdna4uhbr::PayloadPlan pp =
			    rdna4uhbr::computeUhbrPayloadSlots(streamKbps, cand.targetLinkRate, cand.targetLanes);
			if (!pp.valid) continue;
			const uint16_t hblankSym = rdna4uhbr::computeHblankMinSymbolWidth(target, streamKbps);

			// Only an unchanged stream (an HDR switch) may keep the running link and its payload.
			// A monitor does not pick up a DSC change on a running 128b/132b link, and expects its
			// DSC state before the training.
			const uint32_t depthCode = candBpc <= 6u ? 0u : candBpc < 10u ? 1u : candBpc == 10u ? 2u : 3u;
			if (rungIdx == 0u && !forceRetrain && snap.wasHpo && sameTiming &&
			    snap.linkRate == cand.targetLinkRate && snap.lanes == cand.targetLanes &&
			    snap.dscWasOn == cand.useDsc && snap.streamFmt != 0xffffffffu &&
			    ((snap.streamFmt >> 8) & 3u) == depthCode) {
				eo.linkReady = true;
			} else {
				const auto setSinkDsc = [&](bool on) -> bool {
					(void)rdna4uhbr::wakeUhbrSink(hpoHw, out);
					const uint8_t v = on ? 1u : 0u;
					return rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0160u, &v, 1u);
				};
				eo.linkTrainingAttempted = true;
				eo.hpoTouched = true;
				if (eo.hpoCurrentlyActive) {
					rdna4uhbr::teardownHpoToDio(hpoHw, out, activeSe, activeLe, /*resetDpcdTo8b10b=*/true);
					eo.hpoCurrentlyActive = false;
				} else if (!dioPhyDisabled && hw.phyControl) {
					(void)hw.phyControl(hw.cookie, 2u, snap.linkRate, snap.lanes, 0u, 0u);
					dioPhyDisabled = true;
				}
				(void)setSinkDsc(cand.useDsc);
				const uint64_t now = hw.nowUs(hw.cookie);
				uint64_t rungDeadline = now + rdna4uhbr::kDefaultTrainBudgetUs;
				if (rungDeadline > ladderDeadlineUs) rungDeadline = ladderDeadlineUs;
				const rdna4uhbr::TrainResult trRes = rdna4uhbr::trainUhbrLink(
				    hpoHw, out, dpcd, cand.targetLinkRate, cand.targetLanes, activeSe, activeLe, rungDeadline);
				eo.uhbrTrain = trRes;
				if (trRes.status == rdna4uhbr::kTrainOk &&
				    rdna4uhbr::enableHpoStream(hpoHw, activeSe, activeLe) &&
				    rdna4uhbr::programUhbrPayload(hpoHw, out, activeSe, activeLe, pp, hblankSym, rungDeadline)) {
					eo.hpoCurrentlyActive = true;
					eo.linkReady = true;
				} else {
					rdna4uhbr::teardownHpoToDio(hpoHw, out, activeSe, activeLe,
					                            /*resetDpcdTo8b10b=*/!trRes.auxDead);
					eo.hpoCurrentlyActive = false;
					if (!trRes.auxDead) (void)setSinkDsc(snap.dscWasOn);
					if (degradedCap && !trRes.auxDead) {
						degradedCap->recordFailure(true, cand.targetLinkRate);
					}
					if (trRes.auxDead) {
						eo.failedStage = "uhbr-aux-dead";
						break;
					}
				}
			}
		} else {
			if (eo.hpoCurrentlyActive) {
				eo.hpoTouched = true;
				rdna4uhbr::teardownHpoToDio(hpoHw, out, activeSe, activeLe, /*resetDpcdTo8b10b=*/true);
				eo.hpoCurrentlyActive = false;
			}
			const bool reuseLive8b = (rungIdx == 0u) && !forceRetrain && !snap.wasHpo &&
			                         !dioPhyDisabled &&
			                         cand.targetLinkRate == snap.linkRate &&
			                         cand.targetLanes == snap.lanes &&
			                         cand.useFec == snap.fecWasOn;
			if (reuseLive8b) {
				eo.linkReady = true;
			} else {
				if (rungIdx > 0u && !rdna4uhbr::detail::hpdConnected(hpoHw, out.hpd)) {
					eo.failedStage = "hpd-disconnected";
					break;
				}
				eo.linkTrainingAttempted = true;
				eo.dioPhyTouched = true;
				dioPhyDisabled = false;
				if (trainDpLink(hw, out, dpcd, cand.targetLinkRate, cand.targetLanes, cand.useFec, ladderDeadlineUs)) {
					rebindDigStreamHw(hw, out, link, db, be);
					eo.linkReady = true;
				} else {
					if (!rdna4uhbr::detail::hpdConnected(hpoHw, out.hpd)) {
						eo.failedStage = "hpd-disconnected";
						break;
					}
					if (degradedCap && rungIdx < ladder.firstReducedLaneRung) {
						degradedCap->recordFailure(false, cand.targetLinkRate);
					}
				}
			}
		}

		if (eo.linkReady) {
			if (degradedCap && rungIdx >= ladder.firstReducedLaneRung) {
				degradedCap->recordReducedLanes(cand.targetLanes, cand.targetLinkRate);
			}
			eo.activeLinkRate = cand.targetLinkRate;
			eo.activeLanes = cand.targetLanes;
			eo.activeBpc = candBpc;
			eo.activeUseDsc = cand.useDsc;
			eo.activeUseOdm = cand.useOdmCombine;
			eo.activeUseUhbr = cand.useUhbr;
			eo.tierUsed = cand.tier;
			eo.fallbackSteps = static_cast<uint32_t>(rungIdx);
			break;
		}
	}
	return eo;
}

// Apply a target timing (with optional plane depth 0/1, physical resize/ODM geometry,
// DP 2.0/2.1 UHBR support, and dynamic capability-driven fallback ladder)
// to the live DCN 4.1 pipe with automatic atomic rollback on failure.
inline ApplyResult applyMode(const Hw &hw, const rdna4aux::ActiveOutput &out,
                             const rdna4aux::DpcdCaps &dpcd,
                             const rdna4edidmodes::DetailedTiming &target,
                             uint32_t maxDispClkKhz, uint32_t maxDppClkKhz,
                             bool allowRetrain = true, bool allowDsc = true,
                             bool forceRetrain = false,
                             uint8_t sinkMaxBpc = 8u, uint8_t capBpc = 10u,
                             int32_t planeDepth = -1,
                             const ModeGeometry *geom = nullptr,
                             bool allowUhbr = true,
                             DegradedLinkCap *degradedCap = nullptr,
                             const HdrMeta *hdrMeta = nullptr,
                             bool hdrStateChanged = false) {
	ApplyResult res { kInvalid, 0u, LinkTier::Unsupported, false };
	if (!hw.rdSeg || !hw.wrSeg || !hw.nowUs || !hw.delayUs || !out.found || !out.isDp || out.otg >= 4u || out.dig >= 4u)
		return res;
	if (planeDepth >= 0 && planeDepth != 0 && planeDepth != 1)
		return res;

	const bool resizeActive = (geom != nullptr && geom->enableResize);
	const bool allowOdm = (geom != nullptr && geom->allowOdmCombine);
	ModePlan plan = planMode(
	    target, dpcd, maxDispClkKhz, maxDppClkKhz, allowRetrain, allowDsc,
	    sinkMaxBpc, capBpc, allowOdm, allowUhbr, degradedCap);
	if (plan.tier == LinkTier::Unsupported) {
		res.status = kUnsupported;
		return res;
	}
	if (geom && geom->forceOdmCombine && allowOdm && !plan.useOdmCombine) {
		if ((target.width & 1u) != 0u) {
			res.status = kUnsupported;
			return res;
		}
		if (plan.useDsc && ((plan.dscSlicesH & 1u) != 0u || plan.dscSlicesH < 2u)) {
			const uint32_t odmSlices = chooseOdmDscSlicesH(target.width, dpcd, target.pixelClockHz);
			if (odmSlices == 0u) {
				res.status = kUnsupported;
				return res;
			}
			plan.dscSlicesH = odmSlices;
		}
		const uint32_t pclkKhz = static_cast<uint32_t>((target.pixelClockHz + 999ULL) / 1000ULL);
		const uint32_t halfPclk = (pclkKhz + 1u) / 2u;
		plan.needDispClkKhz = static_cast<uint32_t>((static_cast<uint64_t>(halfPclk) * 105ULL + 99ULL) / 100ULL);
		plan.needDppClkKhz  = static_cast<uint32_t>((static_cast<uint64_t>(halfPclk) * 103ULL + 99ULL) / 100ULL);
		plan.useOdmCombine = true;
	}
	res.tierUsed = plan.tier;

	const ResizeIo rio { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };

	struct ApplyScratch {
		Snapshot snap;
		ResizeSnapshot resizeSnap;
		ResizeSnapshot priorPartnerSnap;
		DscParams dscParams;
		DscEngineSnapshot priorDsc;
		DscEngineSnapshot priorPartnerDsc;
		uint32_t priorPps[kPpsSlotCount][9];
	};
#if defined(KERNEL)
	struct ScopedApplyScratch {
		ApplyScratch *ptr { nullptr };
		~ScopedApplyScratch() {
			if (ptr) IOFree(ptr, sizeof(ApplyScratch));
		}
	} scratchGuard { static_cast<ApplyScratch *>(IOMalloc(sizeof(ApplyScratch))) };
	if (!scratchGuard.ptr) {
		res.status = kInvalid;
		return res;
	}
	memset(scratchGuard.ptr, 0, sizeof(ApplyScratch));
	scratchGuard.ptr->resizeSnap.prevPartnerPipe = kNoPartnerPipe;
	scratchGuard.ptr->priorPartnerSnap.prevPartnerPipe = kNoPartnerPipe;
	ApplyScratch &sc = *scratchGuard.ptr;
#else
	ApplyScratch sc {};
#endif
	Snapshot &snap = sc.snap;
	if (!captureSnapshot(hw, out, dpcd, &snap)) {
		res.status = kInvalid;
		return res;
	}

	const uint32_t primaryPipe = (snap.planePipeCount > 0u) ? snap.planeSnaps[0].pipe : out.otg;

	ResizeSnapshot &resizeSnap = sc.resizeSnap;
	ResizeSnapshot &priorPartnerSnap = sc.priorPartnerSnap;
	if (resizeActive) {
		captureResizeSnapshot(rio, out.otg, snap.optcDataSrc, &resizeSnap, primaryPipe);
		if (resizeSnap.wasOdmCombine) {
			captureResizeSnapshot(rio, out.otg, UINT32_MAX, &priorPartnerSnap, resizeSnap.prevPartnerPipe);
		}
	}
	const uint32_t priorSrc = (snap.optcDataSrc >> 20) & 0xfu;
	const uint32_t priorPartner = (snap.optcDataSrc & 3u) == kOptcNumSeg2 && priorSrc < 4u && priorSrc != primaryPipe
	                                  ? priorSrc : kNoPartnerPipe;

	uint32_t targetPartner = kNoPartnerPipe;
	if (plan.useOdmCombine) {
		if (!resizeActive || !h_timing_divisible_by_2(target)) {
			res.status = kUnsupported;
			return res;
		}
		targetPartner = selectFreePartnerPipe(rio, out.otg, geom->partnerPipe, resizeSnap.prevPartnerPipe, primaryPipe);
		if (targetPartner == kNoPartnerPipe) {
			res.status = kUnsupported;
			return res;
		}
	}
	const bool programCrb = resizeActive && (plan.useOdmCombine || resizeSnap.wasOdmCombine || geom->detSegsPrimary > 0u);
	rdna4det::CrbPlan crb {};
	if (programCrb) {
		crb = plan.useOdmCombine
		    ? rdna4det::plan_odm_split_crb(primaryPipe, targetPartner, geom->compbufSegs,
		                                  geom->detSegsPrimary, geom->detSegsPartner)
		    : rdna4det::plan_single_pipe_crb(primaryPipe, geom->compbufSegs, geom->detSegsPrimary);
		if (resizeSnap.crbCaptured && crb.status == rdna4det::kOk) {
			const uint32_t peerMask = rdna4det::collect_live_peer_hubp_mask(
			    [&](uint32_t reg) { return hw.rdSeg(hw.cookie, 2u, reg); }, out.otg);
			uint32_t mask = 0u;
			uint32_t peerSegs = 0u;
			for (uint32_t pipe = 0u; pipe < rdna4det::kNumPipes; ++pipe) {
				if (pipe != primaryPipe && (!plan.useOdmCombine || pipe != targetPartner) &&
				    (peerMask & (1u << pipe)) != 0u) {
					crb.detSegs[pipe] = resizeSnap.detSegs[pipe];
					peerSegs += crb.detSegs[pipe];
				}
			}
			// Clamp primary (and optional ODM partner) DET and COMPBUF to remaining CRB budget when peer pipes are live.
			if (peerSegs > 0u) {
				const bool isOdm = plan.useOdmCombine && targetPartner < rdna4det::kNumPipes;
				const uint32_t hardMinOwn = isOdm ? (2u * rdna4det::kMinDmlDetSegs) : rdna4det::kMinDmlDetSegs;
				const uint32_t prefCap = isOdm ? (2u * rdna4det::kDisp2DetSegs) : rdna4det::kDisp2DetSegs;
				const uint32_t reqOwn = isOdm
				                            ? (crb.detSegs[primaryPipe] + crb.detSegs[targetPartner])
				                            : crb.detSegs[primaryPipe];
				const uint32_t minOwnDet = (reqOwn < prefCap)
				                               ? ((reqOwn > hardMinOwn) ? reqOwn : hardMinOwn)
				                               : prefCap;
				if (crb.compbufSegs > 1u &&
				    crb.compbufSegs + peerSegs + minOwnDet > rdna4det::kHardwareCrbBudgetSegs) {
					const uint32_t targetComp =
					    (peerSegs + minOwnDet < rdna4det::kHardwareCrbBudgetSegs)
					        ? (rdna4det::kHardwareCrbBudgetSegs - peerSegs - minOwnDet)
					        : 1u;
					crb.compbufSegs = (targetComp >= 1u) ? targetComp : 1u;
				}
				const uint32_t usedFixed = crb.compbufSegs + peerSegs;
				const uint32_t avail = (usedFixed < rdna4det::kHardwareCrbBudgetSegs)
				                           ? (rdna4det::kHardwareCrbBudgetSegs - usedFixed)
				                           : 0u;
				if (plan.useOdmCombine && targetPartner < rdna4det::kNumPipes) {
					if (crb.detSegs[primaryPipe] + crb.detSegs[targetPartner] > avail &&
					    avail >= 2u * rdna4det::kMinDmlDetSegs) {
						const uint32_t half = avail / 2u;
						crb.detSegs[primaryPipe] = half;
						crb.detSegs[targetPartner] = half;
					}
				} else if (crb.detSegs[primaryPipe] > avail && avail >= rdna4det::kMinDmlDetSegs) {
					crb.detSegs[primaryPipe] = avail;
				}
			}
			for (uint32_t pipe = 0u; pipe < rdna4det::kNumPipes; ++pipe) {
				if (crb.detSegs[pipe] != 0u) mask |= 1u << pipe;
			}
			crb = rdna4det::plan_crb_distribution(mask, crb.compbufSegs, crb.detSegs);
		}
		if (crb.status != rdna4det::kOk || !resizeSnap.crbCaptured) {
			res.status = kResyncFailed;
			res.failedStage = plan.useOdmCombine ? "odm-crb-plan" : "single-crb-plan";
			res.crbStatus = resizeSnap.crbCaptured ? crb.status : rdna4det::kIoError;
			return res;
		}
	}
	const uint32_t divShift = 1u + out.otg * 5u;
	const uint32_t divMask = 0x0fu << divShift;
	const uint32_t snapDtoInt = (snap.pixRateDiv >> divShift) & 0x0fu;
	const uint64_t snapPixHz = static_cast<uint64_t>(snapDtoInt) * snap.dtoModulo + snap.dtoPhase;
	const uint32_t srcSegments = (snap.optcDataSrc == UINT32_MAX) ? 1u : (snap.optcDataSrc & 3u) + 1u;
	const uint32_t priorPipeKHz = static_cast<uint32_t>((snapPixHz + srcSegments * 1000u - 1u) / (srcSegments * 1000u));
	const uint64_t priorPixels = static_cast<uint64_t>((snap.hTotal & 0x7fffu) + 1u) * ((snap.vTotal & 0x7fffu) + 1u);
	const uint32_t priorRefresh = static_cast<uint32_t>((snapPixHz * 1000u) / priorPixels);

	// Resolve true DCN 4.01 DPREFCLK (rejects 0, 0xFFFFFFFF, or 100 MHz UEFI crystal fallback).
	const uint32_t dtoModuloHz = resolveDpDtoModuloHz(hw.dpRefClkHz, snap.dtoModulo);

	TimingRegs tr {};
	if (!computeTimingRegs(target, dtoModuloHz, snap.vUpdate, snap.vReady, &tr)) {
		res.status = kInvalid;
		return res;
	}
	if (resizeActive && geom && geom->globalSync && geom->globalSync->vstartupLines > 0u) {
		const rdna4dml::GlobalSync &gs = *geom->globalSync;
		tr.vStartup = gs.vstartupLines & 0x3ffu;
		tr.vUpdate  = (gs.vupdateOffsetPixels & 0xffffu) | ((gs.vupdateWidthPixels & 0x3ffu) << 16);
		tr.vReady   = gs.vreadyOffsetPixels & 0x3fffu;
		const uint32_t vBlankStart = tr.vBlankSE & 0x7fffu;
		const uint32_t fp2 = (gs.vstartupLines > tr.vBlankEnd + 1u)
		                         ? (gs.vstartupLines - (tr.vBlankEnd + 1u))
		                         : 1u;
		tr.vtgCtrl = (vBlankStart << 16) | (fp2 & 0x7fffu);
		if (gs.pstateKeepoutStartLines > 0u) {
			tr.pstateReg = (snap.pstateReg & ~0x7fffu) | (gs.pstateKeepoutStartLines & 0x7fffu);
		} else {
			tr.pstateReg = (snap.pstateReg & ~0x7fffu) | (tr.pstateReg & 0x7fffu);
		}
	}

	DscParams &dscParams = sc.dscParams;
	if (plan.useDsc) {
		if (!computeDscParams(target.width, target.height, plan.dscSlicesH, plan.dscSliceHeight,
		                      plan.dscLineBufDepth, &dscParams,
		                      plan.dscBlockPred, plan.dscVersionMinor, plan.bpc, plan.dscBppX16)) {
			res.status = kUnsupported;
			return res;
		}
	}

	// 1. Raise SMU DISPCLK / DPPCLK BEFORE touching display timing registers.
	// Retain the old mode's floor until the new stream has been verified.
	const uint32_t priorDisp = (priorPipeKHz * 105u + 99u) / 100u;
	const uint32_t priorDpp = (priorPipeKHz * 103u + 99u) / 100u;
	const uint32_t holdDisp = (forceRetrain || priorDisp < plan.needDispClkKhz) ? plan.needDispClkKhz : priorDisp;
	const uint32_t holdDpp = (forceRetrain || priorDpp < plan.needDppClkKhz) ? plan.needDppClkKhz : priorDpp;
	if (hw.raiseClocks && !hw.raiseClocks(hw.cookie, holdDisp, holdDpp)) {
		res.status = kClockFailed;
		return res;
	}

	const uint32_t link = (out.link < 4u) ? out.link : out.dig;
	const uint32_t ob = out.otg * kSeg2OtgStride;
	const uint32_t odmB = out.otg * kSeg2OdmStride;
	const uint32_t db = out.dig * kSeg2DigStride;
	const uint32_t be = link * kSeg2DigStride;
	const uint32_t hb = primaryPipe * kSeg2HubpStride;
	const uint32_t fb = primaryPipe * kSeg2FmtStride;
	const rdna4uhbr::HpoHw hpoHw = makeHpoHw(hw);
	const uint32_t activeSe = snap.hpoStreamEnc;
	const uint32_t activeLe = snap.hpoLinkEnc;
	PlaneFormatSnap partnerPlaneSnap {};
	bool partnerPlaneSaved = false;
	if (targetPartner < 4u) {
		bool inSnap = false;
		for (uint32_t i = 0u; i < snap.planePipeCount; ++i) {
			if (snap.planeSnaps[i].pipe == targetPartner) { inSnap = true; break; }
		}
		if (!inSnap) {
			partnerPlaneSnap = capturePlaneFormatSnap(hw, targetPartner);
			partnerPlaneSaved = true;
		}
	}
	DscEngineSnapshot &priorDsc = sc.priorDsc;
	DscEngineSnapshot &priorPartnerDsc = sc.priorPartnerDsc;
	uint32_t (&priorPps)[kPpsSlotCount][9] = sc.priorPps;
	uint32_t priorGsp = 0u, priorSec2 = 0u;
	bool savedDsc = false;
	bool savedPps = false;

	auto stopOtg = [&]() {
		// Hardware-verified optc401_disable_crtc + optc1_enable_optc_clock(false) (modeset.cpp:268-276).
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
		uint32_t mc = hw.rdSeg(hw.cookie, 2u, kSeg2OptcMemCfg + odmB);
		if (mc != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcMemCfg + odmB, mc & ~0xffffu);
		uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
		if (oc != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0Control + ob, oc & ~1u);
		uint32_t vt = hw.rdSeg(hw.cookie, 2u, kSeg2Vtg0Control + out.otg);
		if (vt != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Vtg0Control + out.otg, vt & ~(1u << 31));
		for (uint32_t i = 0u; i < 1500u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
			if (r == 0xffffffffu || (r & (1u << 16)) == 0u) break;
			hw.delayUs(hw.cookie, 100u);
		}
		for (uint32_t i = 0u; i < 1500u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
			if (r == 0xffffffffu || (r & (1u << 16)) == 0u) break;
			hw.delayUs(hw.cookie, 100u);
		}
		uint32_t clk = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
		if (clk != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob, clk & ~3u);
		uint32_t iclk = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB);
		if (iclk != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB, iclk & ~3u);
	};

	auto startOtgClocks = [&]() {
		uint32_t iclk = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB);
		if (iclk != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB, iclk | 3u);
		for (uint32_t i = 0u; i < 100u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB);
			if (r == 0xffffffffu || (r & 4u) != 0u) break;
			hw.delayUs(hw.cookie, 10u);
		}
		uint32_t clk = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
		if (clk != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob, clk | 3u);
		for (uint32_t i = 0u; i < 100u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
			if (r == 0xffffffffu || (r & (1u << 8)) != 0u) break;
			hw.delayUs(hw.cookie, 10u);
		}
	};

	auto startOtgWithSrc = [&](uint32_t srcSel, uint32_t memCfg, uint32_t outMux) {
		if (memCfg != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcMemCfg + odmB, memCfg);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, srcSel);
		uint32_t vt = hw.rdSeg(hw.cookie, 2u, kSeg2Vtg0Control + out.otg);
		if (vt != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Vtg0Control + out.otg, vt | (1u << 31));
		uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
		if (oc != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0Control + ob,
			               (oc & ~(0x301u | (3u << 20))) | ((outMux & 3u) << 20) | (2u << 8) | 1u);
		}
		if (outMux == rdna4uhbr::kOtgOutMuxDio) {
			uint32_t fe = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FeCntl + db);
			if (fe != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FeCntl + db, (fe & ~7u) | (out.otg & 7u));
		}
	};

	auto startOtg = [&](uint32_t outMux) {
		const uint32_t srcSel = (snap.optcDataSrc != 0xffffffffu && (snap.optcDataSrc & 0x000f0000u) != 0x000f0000u)
		                            ? snap.optcDataSrc
		                            : (0xfff00000u | (primaryPipe << 16));
		startOtgWithSrc(srcSel, snap.optcMemCfg, outMux);
	};

	auto blankStream = [&](uint32_t idleWaitUs, bool useHpoBlank) -> bool {
		if (useHpoBlank) {
			const bool idle = rdna4uhbr::blankHpoStream(hpoHw, activeSe);
			if (idle) hw.delayUs(hw.cookie, idleWaitUs);
			return idle;
		}
		uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
		if (v == 0xffffffffu) return false;
		v = (v & ~(1u | (3u << 8))) | (2u << 8); // ENABLE=0, DIS_DEFER=2
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db, v)) return false;
		bool idle = false;
		for (uint32_t i = 0u; i < 5000u; ++i) {
			v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
			if (v == 0xffffffffu) return false;
			if ((v & (1u << 16)) == 0u) { idle = true; break; }
			hw.delayUs(hw.cookie, 10u);
		}
		if (!idle) {
			// Fallback to immediate disable (DIS_DEFER=0) if frame-end defer timed out
			// on a mismatched/wedged OTG pixel clock.
			if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db, v & ~(1u | (3u << 8)))) {
				return false;
			}
			for (uint32_t i = 0u; i < 2000u; ++i) {
				v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
				if (v == 0xffffffffu) return false;
				if ((v & (1u << 16)) == 0u) { idle = true; break; }
				hw.delayUs(hw.cookie, 10u);
			}
		}
		if (!idle) return false;
		uint32_t sf = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SteerFifo + db);
		if (sf != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SteerFifo + db, sf | 2u);
		hw.delayUs(hw.cookie, idleWaitUs);
		return true;
	};

	auto programVidMN = [&](uint64_t pixClkHz, uint8_t linkRateCode, uint32_t pixPerCycleCode) {
		const uint32_t symClkKhz = rdna4aux::linkCodeToRateKbps(linkRateCode) / 10u;
		const uint32_t pixClkKhz = static_cast<uint32_t>((pixClkHz + 500ULL) / 1000ULL);
		if (!symClkKhz || !pixClkKhz) return;
		const uint32_t mVid = static_cast<uint32_t>((0x8000ULL * pixClkKhz) / symClkKhz);
		uint32_t vt = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidTiming + db);
		if (vt != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidTiming + db, vt & ~(1u << 8));
		uint32_t vn = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidN + db);
		if (vn != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidN + db, (vn & ~0xffffffu) | 0x8000u);
		uint32_t vm = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidM + db);
		if (vm != 0xffffffffu) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidM + db, (vm & ~0xffffffu) | (mVid & 0xffffffu));
		if (vt != 0xffffffffu) {
			// DP_VID_N_INTERVAL is bits [15:14] (0=1px, 1=2px, 2=4px, 3=8px per cycle).
			vt = (vt & ~0x0000c000u) | ((pixPerCycleCode & 3u) << 14) | (1u << 8);
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidTiming + db, vt);
		}
	};

	auto resyncAndUnblank = [&](uint32_t pixPerCycleCode) -> bool {
		// Exact hardware-verified DCN 4.1 DP unblank sequence (modeset.cpp:365-380 / enc401_stream_encoder_dp_unblank).
		uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
		if (v == 0xffffffffu) return false;
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db, v & ~1u)) return false;
		uint32_t i = 0u;
		for (; i < 500u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
			if (r == 0xffffffffu) return false;
			if ((r & (1u << 16)) == 0u) break;
			hw.delayUs(hw.cookie, 100u);
		}
		if (i == 500u) return false;

		uint32_t sf = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SteerFifo + db);
		if (sf == 0xffffffffu) return false;
		sf &= ~0x74u;
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SteerFifo + db, sf | 2u)) return false;
		hw.delayUs(hw.cookie, 10u);
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SteerFifo + db, sf & ~2u) ||
		    !hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SteerFifo + db, (sf & ~2u) | 1u)) return false;

		// Start video stream before resetting DIG FIFO so FIFO primes cleanly (modeset.cpp:371-380).
		v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
		if (v == 0xffffffffu) return false;
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db, (v & ~0x301u) | 0x201u)) return false;
		hw.delayUs(hw.cookie, 200u);

		// enc401_set_dig_input_mode: DIG_FIFO_OUTPUT_PIXEL_PER_CYCLE [9:8] MUST match OTG output rate
		// (0=1px, 1=2px when pixclk > DPREFCLK, 2=4px when > 2*DPREFCLK, 3=8px when > 4*DPREFCLK).
		uint32_t df = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
		if (df == 0xffffffffu) return false;
		df = (df & ~0x3010037fu) | (7u << 2) | ((pixPerCycleCode & 3u) << 8);
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, df | 2u)) return false;
		for (i = 0u; i < 2000u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
			if (r == 0xffffffffu) return false;
			if ((r & (1u << 20)) != 0u) break;
			hw.delayUs(hw.cookie, 10u);
		}
		if (i == 2000u || !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, df & ~2u)) return false;
		for (i = 0u; i < 2000u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
			if (r == 0xffffffffu) return false;
			if ((r & (1u << 20)) == 0u) break;
			hw.delayUs(hw.cookie, 10u);
		}
		if (i == 2000u || !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, (df & ~2u) | 1u)) return false;
		hw.delayUs(hw.cookie, 100u);

		v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
		if (v == 0xffffffffu) return false;
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db, v | 1u)) return false;
		for (uint32_t i = 0u; i < 1000u; ++i) {
			v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
			if (v == 0xffffffffu) return false;
			if ((v & 0x10001u) == 0x10001u) return true;
			hw.delayUs(hw.cookie, 100u);
		}
		return false;
	};

	auto computePixPerCycleCode = [&](uint64_t pixClkHz, uint32_t refModHz) -> uint32_t {
		if (!refModHz) return 0u;
		if (pixClkHz > 4ULL * refModHz) return 3u; // 8 px/cycle
		if (pixClkHz > 2ULL * refModHz) return 2u; // 4 px/cycle
		if (pixClkHz > static_cast<uint64_t>(refModHz)) return 1u; // 2 px/cycle
		return 0u; // 1 px/cycle
	};
	const uint32_t snapPixCode = computePixPerCycleCode(snapPixHz, snap.dtoModulo);
	const uint32_t targetPixCode = computePixPerCycleCode(target.pixelClockHz, dtoModuloHz);

	const bool sameLinkNoDsc = !snap.wasHpo && !plan.useUhbr && same_link_no_dsc(
	    forceRetrain, snap.linkRate, plan.targetLinkRate, snap.lanes, plan.targetLanes,
	    snap.fecWasOn, plan.useFec, snap.dscWasOn, plan.useDsc);
	const uint32_t forwardBlankIdleUs = blank_idle_us(sameLinkNoDsc);
	res.blankIdleUs = forwardBlankIdleUs;

	uint8_t activeLinkRate = plan.targetLinkRate;
	uint8_t activeLanes = plan.targetLanes;
	uint8_t activeBpc = plan.bpc ? plan.bpc : 8u;
	bool activeUseDsc = plan.useDsc;
	bool activeUseOdm = plan.useOdmCombine;
	bool activeUseUhbr = plan.useUhbr;
	bool hpoTouched = false;
	bool hpoCurrentlyActive = snap.wasHpo;
	bool dioPhyTouched = false;
	bool linkTrainingAttempted = false;
	bool partnerTouched = false;
	bool crbTouched = false;
	bool dscTouched = false;
	bool topologyTouched = false;
	const bool newPartner = activeUseOdm && targetPartner != priorPartner;
	const uint32_t wantMilliHz = target.refreshMilliHz();
	auto waitOtgMask = [&](uint32_t reg, uint32_t mask, uint32_t want, uint32_t budgetUs) {
		for (uint32_t us = 0u; us < budgetUs; us += 10u) {
			const uint32_t value = hw.rdSeg(hw.cookie, 2u, reg + ob);
			if (value == UINT32_MAX) return false;
			if ((value & mask) == want) return true;
			hw.delayUs(hw.cookie, 10u);
		}
		return false;
	};

	const uint64_t modesetStartUs = hw.nowUs(hw.cookie);
	const uint64_t totalDeadlineUs = modesetStartUs + kModesetTotalBudgetUs;
	const uint64_t ladderDeadlineUs = modesetStartUs + (kModesetTotalBudgetUs - kRollbackMinBudgetUs);

	auto rollback = [&]() {
		if (resizeActive) (void)dpgSetBlank(rio, primaryPipe, true);
		bool restored = blankStream(kBlankIdleFullUs, hpoCurrentlyActive);
		stopOtg();
		auto restore = [&](uint32_t seg, uint32_t reg, uint32_t val) {
			restored &= val != UINT32_MAX && hw.wrSeg(hw.cookie, seg, reg, val);
		};
		if (hpoTouched && !snap.wasHpo && hpoCurrentlyActive) {
			rdna4uhbr::teardownHpoToDio(hpoHw, out, activeSe, activeLe, /*resetDpcdTo8b10b=*/true);
			hpoCurrentlyActive = false;
		}
		if (linkTrainingAttempted) {
			if (snap.wasHpo && hpoCurrentlyActive) {
				rdna4uhbr::teardownHpoToDio(hpoHw, out, activeSe, activeLe, /*resetDpcdTo8b10b=*/true);
				hpoCurrentlyActive = false;
			}
			if (!rdna4uhbr::detail::hpdConnected(hpoHw, out.hpd) || hw.nowUs(hw.cookie) >= totalDeadlineUs) {
				restored = false;
			} else if (snap.wasHpo) {
				if (dioPhyTouched) {
					restore(2u, kSeg2Dig0BeClkCntl + be, snap.digBeClk);
					restore(2u, kSeg2Dig0BeEnCntl + be, snap.digBeEn);
					restore(1u, kSeg1SymClkAClkEn + out.dig, snap.symClkEn);
					restore(2u, kSeg2Dig0BeCntl + be, snap.digBeCntl);
					restore(2u, kSeg2Dig0FeClkCntl + db, snap.digFeClk);
					restore(2u, kSeg2Dig0FeEnCntl + db, snap.digFeEn);
					restore(2u, kSeg2Dig0StreamMap + out.dig, snap.digStreamMap);
					restore(2u, kSeg2Dig0FeCntl + db, snap.digFeCntl);
					if (hw.phyControl) {
						(void)hw.phyControl(hw.cookie, 2u, activeLinkRate, activeLanes, 0u, 0u);
					}
				}
				(void)rdna4uhbr::wakeUhbrSink(hpoHw, out);
				const uint8_t priorSinkDsc = snap.dscWasOn ? 1u : 0u;
				restored &= rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0160u, &priorSinkDsc, 1u);
				const uint16_t hblankSym = (snap.hpoHblankCntl != UINT32_MAX)
				                               ? static_cast<uint16_t>(snap.hpoHblankCntl & 0xffffu)
				                               : 0u;
				const auto rbTr = rdna4uhbr::trainUhbrLink(
				    hpoHw, out, dpcd, snap.linkRate, snap.lanes, activeSe, activeLe, totalDeadlineUs);
				if (rbTr.status == rdna4uhbr::kTrainOk &&
				    rdna4uhbr::enableHpoStream(hpoHw, activeSe, activeLe) &&
				    rdna4uhbr::programUhbrPayload(hpoHw, out, activeSe, activeLe,
				                                  snap.hpoPayload, hblankSym, totalDeadlineUs)) {
					hpoCurrentlyActive = true;
				} else {
					rdna4uhbr::teardownHpoToDio(hpoHw, out, activeSe, activeLe,
					                            /*resetDpcdTo8b10b=*/!rbTr.auxDead);
					hpoCurrentlyActive = false;
					restored = false;
				}
			} else {
				const bool linkRestored = trainDpLink(hw, out, dpcd, snap.linkRate, snap.lanes, snap.fecWasOn, totalDeadlineUs);
				restored &= linkRestored;
				if (linkRestored) {
					restore(2u, kSeg2Dig0BeClkCntl + be, snap.digBeClk);
					restore(2u, kSeg2Dig0BeEnCntl + be, snap.digBeEn);
					restore(1u, kSeg1SymClkAClkEn + out.dig, snap.symClkEn);
					restore(2u, kSeg2Dig0BeCntl + be, snap.digBeCntl);
					restore(2u, kSeg2Dig0FeClkCntl + db, snap.digFeClk);
					restore(2u, kSeg2Dig0FeEnCntl + db, snap.digFeEn);
					restore(2u, kSeg2Dig0StreamMap + out.dig, snap.digStreamMap);
					restore(2u, kSeg2Dig0FeCntl + db, snap.digFeCntl);
				}
			}
		}
		if (dscTouched) {
			if (savedDsc) {
				if (newPartner && activeUseDsc) {
					restored &= configureSingleDscEngine(hw, targetPartner, targetPartner, false, nullptr, 0u);
				}
				restored &= restoreDscEngine(hw, primaryPipe, priorDsc);
				if (priorPartner < 4u) restored &= restoreDscEngine(hw, priorPartner, priorPartnerDsc);
				if (snap.wasHpo) {
					if (!activeUseUhbr && activeUseDsc) {
						const uint32_t gsp = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + db);
						if (gsp != UINT32_MAX) restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + db, gsp & ~(1u << 4));
						const uint32_t sec2 = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + db);
						if (sec2 != UINT32_MAX) restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + db, sec2 & ~(1u << 28));
						restore(2u, kSeg2Dp0MsaVbidMisc + db, snap.msaVbidMisc);
					}
					if (hpoCurrentlyActive) {
						uint8_t priorPps128[128] {};
						unpackDscPps128FromEngine(priorDsc, priorPartner < 4u, priorPps128);
						restored &= rdna4uhbr::configureHpoDscPps(hpoHw, activeSe, true, priorPps128, true);
					} else {
						restored = false;
					}
				} else {
					if (savedPps) {
						for (uint32_t p = 0u; p < kPpsSlotCount; ++p) {
							restored &= writeVpgSlotWords(hw, db, kPpsFirstSlot + p, priorPps[p]);
						}
					}
					restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + db, priorSec2);
					restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + db, priorGsp);
					const uint8_t dscOn = 1u;
					restored &= rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0160u, &dscOn, 1u);
				}
			} else {
				if (activeUseUhbr) {
					if (hpoCurrentlyActive) {
						restored &= rdna4uhbr::configureHpoDscPps(hpoHw, activeSe, false, nullptr, true);
					}
				} else {
					const uint32_t gsp = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + db);
					if (gsp != UINT32_MAX) restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + db, gsp & ~(1u << 4));
					const uint32_t sec2 = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + db);
					if (sec2 != UINT32_MAX) restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + db, sec2 & ~(1u << 28));
					const uint32_t vbid = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaVbidMisc + db);
					if (vbid != UINT32_MAX) restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaVbidMisc + db, vbid & ~0xffff8000u);
				}
				restored &= configureSingleDscEngine(hw, primaryPipe, primaryPipe, false, nullptr, 0u);
				if (targetPartner < 4u && targetPartner != primaryPipe) {
					restored &= configureSingleDscEngine(hw, targetPartner, targetPartner, false, nullptr, 0u);
				}
				if (!(snap.wasHpo && linkTrainingAttempted && hpoCurrentlyActive) &&
				    rdna4uhbr::detail::hpdConnected(hpoHw, out.hpd)) {
					const uint8_t dscOff = 0u;
					restored &= rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, 0x0160u, &dscOff, 1u);
				}
				if (snap.dscWasOn) restored = false; // no copy of the prior DSC setup: do not claim it is back
			}
		}
		restore(1u, kSeg1DpDto0Phase + out.otg * 4u, snap.dtoPhase);
		restore(1u, kSeg1DpDto0Modulo + out.otg * 4u, snap.dtoModulo);
		if (snap.pixRateDiv != UINT32_MAX) {
			const uint32_t liveDiv = hw.rdSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv);
			if (liveDiv != UINT32_MAX) {
				restored &= hw.wrSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv,
				                     (liveDiv & ~divMask) | (snap.pixRateDiv & divMask));
			} else {
				restored = false;
			}
		}
		startOtgClocks();
		if (dscTouched || topologyTouched || resizeActive) {
			restore(2u, kSeg2OptcDataFmt + odmB, snap.optcDataFmt);
			restore(2u, kSeg2OptcBytesPerPx + odmB, snap.optcBytesPerPx);
			restore(2u, kSeg2OptcWidthCtrl + odmB, snap.optcWidthCtrl);
		}
		restore(2u, kSeg2Otg0HTimingCntl + ob, topologyTouched ? resizeSnap.otgHTimingCntl : snap.hTimingCntl);
		restore(2u, kSeg2Otg0HTotal + ob, snap.hTotal);
		restore(2u, kSeg2Otg0HBlankSE + ob, snap.hBlankSE);
		restore(2u, kSeg2Otg0HSyncA + ob, snap.hSyncA);
		restore(2u, kSeg2Otg0HSyncACntl + ob, snap.hSyncACntl);
		restore(2u, kSeg2Otg0VTotal + ob, snap.vTotal);
		restore(2u, kSeg2Otg0VTotalMin + ob, snap.vTotalMin);
		restore(2u, kSeg2Otg0VTotalMax + ob, snap.vTotalMax);
		restore(2u, kSeg2Otg0VBlankSE + ob, snap.vBlankSE);
		restore(2u, kSeg2Otg0VSyncA + ob, snap.vSyncA);
		restore(2u, kSeg2Otg0VSyncACntl + ob, snap.vSyncACntl);
		restore(2u, kSeg2Otg0VStartup + ob, snap.vStartup);
		restore(2u, kSeg2Otg0VUpdate + ob, snap.vUpdate);
		restore(2u, kSeg2Otg0VReady + ob, snap.vReady);
		restore(2u, kSeg2Otg0PstateReg + ob, snap.pstateReg);
		restored &= snap.vtgCtrl != UINT32_MAX && hw.wrSeg(hw.cookie, 2u, kSeg2Vtg0Control + out.otg, snap.vtgCtrl & ~(1u << 31));
		startOtg(snap.wasHpo ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio);
		restored &= waitOtgMask(kSeg2Otg0Control, rdna4det::kOtgActiveMask, rdna4det::kOtgActiveMask, 5000u);
		if (crbTouched) {
			restored &= restoreResizeCrb(rio, resizeSnap, frame_verify_budget_us(priorRefresh));
		}
		if (partnerTouched && newPartner) disableOdmPartnerPipe(rio, targetPartner);
		if (resizeActive) {
			restored &= resizeSnap.otgGlobalCtrl2 != UINT32_MAX &&
			            hw.wrSeg(hw.cookie, 2u, kSeg2Otg0GlobalCtrl2 + ob,
			                     (resizeSnap.otgGlobalCtrl2 & ~kOtgMasterLockSelMask) | (out.otg << kOtgMasterLockSelShift));
		}
		const bool locked = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 1u) &&
		                    (!resizeActive || waitOtgMask(kSeg2Otg0MasterLock, kOtgLockStatusMask, kOtgLockStatusMask, 25000u));
		restored &= locked;
		if (locked) {
			if (!resizeActive) restore(2u, kSeg2HubpReq0Blank0 + hb, snap.hubpBlank0);
			restore(2u, kSeg2Fmt0BitDepthCntl + fb, snap.fmtBitDepth);
			restore(2u, kSeg2Fmt0DynExpCntl + fb, snap.fmtDynExp);
			if (snap.partnerPipe < 4u && snap.partnerPipe != primaryPipe) {
				const uint32_t pfb = snap.partnerPipe * kSeg2FmtStride;
				restore(2u, kSeg2Fmt0BitDepthCntl + pfb, snap.partnerFmtBitDepth);
				restore(2u, kSeg2Fmt0DynExpCntl + pfb, snap.partnerFmtDynExp);
			}
			if (planeDepth >= 0) {
				auto restorePlaneSnap = [&](const PlaneFormatSnap &ps) {
					const uint32_t phb = ps.pipe * kSeg2HubpStride;
					const uint32_t pcb = ps.pipe * kSeg2CnvcStride;
					restore(2u, kSeg2Hubp0SurfConfig + phb, ps.hubpSurfCfg);
					restore(2u, kSeg2Cnvc0PixFmt + pcb, ps.cnvcPixFmt);
					restore(2u, kSeg2Cnvc0FmtCntl + pcb, ps.cnvcFmtCntl);
					if (ps.cnvcAlpha2BitLut != UINT32_MAX) {
						restore(2u, kSeg2Cnvc0Alpha2BitLut + pcb, ps.cnvcAlpha2BitLut);
					}
					if (ps.cmControl != UINT32_MAX) {
						restore(2u, kSeg2DppCmControl + pcb, ps.cmControl);
					}
				};
				for (uint32_t i = 0u; i < snap.planePipeCount; ++i) {
					restorePlaneSnap(snap.planeSnaps[i]);
				}
				if (partnerPlaneSaved) {
					restorePlaneSnap(partnerPlaneSnap);
				}
			} else {
				for (uint32_t i = 0u; i < snap.planePipeCount; ++i) {
					const PlaneFormatSnap &ps = snap.planeSnaps[i];
					if (ps.cmControl != UINT32_MAX) {
						restore(2u, kSeg2DppCmControl + ps.pipe * kSeg2CnvcStride, ps.cmControl);
					}
				}
			}
			if (resizeActive) {
				restored &= restoreResizeSnapshotLocked(rio, resizeSnap, topologyTouched);
				if (resizeSnap.wasOdmCombine) restored &= restoreResizeSnapshotLocked(rio, priorPartnerSnap, topologyTouched);
			}
		}
		restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u);
		if (resizeActive) restored &= waitOtgMask(kSeg2Otg0PipeUpd, kOtgUpdatePendingMask, 0u,
		                                         frame_verify_budget_us(priorRefresh));
		if (resizeActive && resizeSnap.otgGlobalCtrl2 != UINT32_MAX) {
			restored &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0GlobalCtrl2 + ob, resizeSnap.otgGlobalCtrl2);
		}
		if (snap.wasHpo) {
			if (hpoCurrentlyActive && activeSe < 4u) {
				const uint32_t seBase = activeSe * rdna4uhbr::kSeg2HpoStride;
				if (snap.hpoMsaDb != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0MsaDb + seBase, snap.hpoMsaDb);
				}
				if (snap.hpoPixFmtDb != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0PixFmtDb + seBase, snap.hpoPixFmtDb);
				}
				if (snap.streamFmt != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0PixFmt + seBase, snap.streamFmt);
				}
				for (uint32_t i = 0u; i < 9u; ++i) {
					if (snap.hpoMsa[i] != UINT32_MAX) {
						restore(2u, rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + seBase + i, snap.hpoMsa[i]);
					}
				}
				if (snap.hpoHblankCntl != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0HblankCntl + seBase, snap.hpoHblankCntl);
				}
				if (snap.hpoVbid != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0VidVbid + seBase, snap.hpoVbid);
				}
				if (snap.hpoGsp0 != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seBase + 0u, snap.hpoGsp0);
				}
				if (snap.hpoGsp3 != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seBase + 3u, snap.hpoGsp3);
				}
				if (snap.hpoGsp11 != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seBase + 11u, snap.hpoGsp11);
				}
				if (snap.hpoSdpCntl != UINT32_MAX) {
					restore(2u, rdna4uhbr::kSeg2DpSym32Enc0SdpCntl + seBase, snap.hpoSdpCntl);
				}
				res.rolledBack = restored && rdna4uhbr::unblankHpoStream(hpoHw, activeSe, out.otg);
			} else {
				res.rolledBack = false;
			}
		} else {
			restore(2u, kSeg2Dp0MsaParam1 + db, snap.msa1);
			restore(2u, kSeg2Dp0MsaParam2 + db, snap.msa2);
			restore(2u, kSeg2Dp0MsaParam3 + db, snap.msa3);
			restore(2u, kSeg2Dp0MsaParam4 + db, snap.msa4);
			restore(2u, kSeg2Dp0PixelFormat + db, snap.pixelFmt);
			restore(2u, kSeg2Dp0MsaColorim + db, snap.msaColorim);
			restore(2u, kSeg2Dp0MsaMisc + db, snap.msaMisc);
			restore(2u, kSeg2Dp0SecCntl + db, snap.secCntl);
			restore(2u, kSeg2Dp0MsaVbidMisc + db, snap.msaVbidMisc);
			restore(2u, kSeg2Dp0VidN + db, snap.vidN);
			restore(2u, kSeg2Dp0VidM + db, snap.vidM);
			restore(2u, kSeg2Dp0VidTiming + db, snap.vidTiming);
			res.rolledBack = restored && resyncAndUnblank(snapPixCode);
		}
	};

	// 2. Blank via DPG (when resizing), blank DP stream (DIO or HPO), and stop OTG cleanly.
	if (resizeActive) {
		(void)dpgSetBlank(rio, primaryPipe, true);
		if (resizeSnap.wasOdmCombine && resizeSnap.prevPartnerPipe < 4u) {
			(void)dpgSetBlank(rio, resizeSnap.prevPartnerPipe, true);
		}
	}
	if (!blankStream(forwardBlankIdleUs, snap.wasHpo)) {
		if (resizeActive) {
			(void)resizeWr(rio, 2u, kSeg2Dpg0Control + primaryPipe * kSeg2DpgStride, resizeSnap.dpgCtrl);
			if (resizeSnap.wasOdmCombine) {
				(void)resizeWr(rio, 2u, kSeg2Dpg0Control + priorPartner * kSeg2DpgStride, priorPartnerSnap.dpgCtrl);
			}
		}
		res.status = kBlankTimeout;
		return res;
	}
	stopOtg();

	// 3. Execute dynamic capability-driven link fallback ladder with bounded monotonic wall-clock budget
	//    and immediate fast-abort on dead AUX / HPD disconnect.
	const LinkLadderExecOut eo = executeLinkFallbackLadder(
	    hw, hpoHw, out, dpcd, target, snap, plan,
	    maxDispClkKhz, maxDppClkKhz, allowRetrain, allowDsc, forceRetrain,
	    sinkMaxBpc, capBpc, allowOdm, allowUhbr, degradedCap,
	    activeSe, activeLe, link, db, be, &dscParams,
	    snap.dtoPhase == tr.dtoPhase && snap.dtoModulo == tr.dtoModulo &&
	        snap.hTotal == tr.hTotal && snap.vTotal == tr.vTotal,
	    ladderDeadlineUs);
	linkTrainingAttempted = eo.linkTrainingAttempted;
	hpoTouched = eo.hpoTouched;
	hpoCurrentlyActive = eo.hpoCurrentlyActive;
	dioPhyTouched = eo.dioPhyTouched;
	if (eo.failedStage) res.failedStage = eo.failedStage;
	res.uhbrTrain = eo.uhbrTrain;
	if (!eo.linkReady) {
		res.status = kLinkTrainFailed;
		if (!forceRetrain) rollback();
		return res;
	}
	activeLinkRate = eo.activeLinkRate;
	activeLanes = eo.activeLanes;
	activeBpc = eo.activeBpc;
	activeUseDsc = eo.activeUseDsc;
	activeUseOdm = eo.activeUseOdm;
	activeUseUhbr = eo.activeUseUhbr;
	res.tierUsed = eo.tierUsed;
	res.fallbackSteps = eo.fallbackSteps;

	rdna4aux::ActiveOutput targetOut = out;
	targetOut.isHpo = activeUseUhbr;
	targetOut.outMux = activeUseUhbr ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio;
	targetOut.hpoStreamEnc = activeSe;
	targetOut.hpoLinkEnc = activeLe;

	// 4. Configure or disable DSC pipeline (1-pipe or 2:1 ODM dual-DSCC; DIO VPG0..3 or HPO VPG5..8).
	if (activeUseDsc != snap.dscWasOn || activeUseDsc) {
		if (snap.dscWasOn && !snap.wasHpo) {
			priorGsp = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0Gsp11Cntl + db);
			priorSec2 = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl2 + db);
			savedDsc = priorGsp != UINT32_MAX && priorSec2 != UINT32_MAX &&
			           captureDscEngine(hw, primaryPipe, priorDsc) &&
			           (priorPartner == kNoPartnerPipe || captureDscEngine(hw, priorPartner, priorPartnerDsc));
			savedPps = activeUseDsc && savedDsc && captureDscPackets(hw, db, priorPps);
			if (!savedDsc || (activeUseDsc && !savedPps)) {
				res.status = kResyncFailed;
				res.failedStage = "dsc-snapshot";
				rollback();
				return res;
			}
		} else if (snap.dscWasOn && snap.wasHpo) {
			savedDsc = snap.hpoGsp11 != UINT32_MAX && snap.hpoVbid != UINT32_MAX &&
			           captureDscEngine(hw, primaryPipe, priorDsc) &&
			           (priorPartner == kNoPartnerPipe || captureDscEngine(hw, priorPartner, priorPartnerDsc));
			if (!savedDsc) {
				res.status = kResyncFailed;
				res.failedStage = "dsc-snapshot";
				rollback();
				return res;
			}
		}
		dscTouched = true;
		const bool detachDsc = snap.dscWasOn && priorPartner != kNoPartnerPipe && activeUseDsc && priorPartner != targetPartner;
		const bool detachOk = !detachDsc || configureSingleDscEngine(hw, priorPartner, priorPartner, false, nullptr, 0u);
		if (!detachOk || !configureDscHardware(hw, targetOut, activeUseDsc, activeUseDsc ? &dscParams : nullptr,
		                                      activeUseDsc ? targetPartner : priorPartner, primaryPipe)) {
			res.status = kResyncFailed;
			res.failedStage = "dsc-configure";
			rollback();
			return res;
		}
	}

	// 5. Program DP_DTO while OTG clocks are off (dccg401_set_dp_dto) and ensure
	//    OTG_PIXEL_RATE_CNTL selects DP_DTO (clearing any stale PHYPLL source bits).
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + out.otg * 4u, tr.dtoPhase);
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + out.otg * 4u, tr.dtoModulo);
	const uint32_t liveDiv = hw.rdSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv);
	if (liveDiv != UINT32_MAX) {
		const uint32_t nextDiv = (liveDiv & ~divMask) | ((tr.dtoInt << divShift) & divMask);
		(void)hw.wrSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv, nextDiv);
	}
	const uint32_t pixRateCntl = hw.rdSeg(hw.cookie, 1u, kSeg1Otg0PixRateCntl + out.otg * 4u);
	if (pixRateCntl != 0xffffffffu) {
		(void)hw.wrSeg(hw.cookie, 1u, kSeg1Otg0PixRateCntl + out.otg * 4u,
		               (pixRateCntl & ~0x1093u) | 0x1090u);
	}

	// 6. Start timing while DP video and the DPG are still blanked.
	startOtgClocks();
	if (activeUseDsc != snap.dscWasOn || activeUseDsc) {
		configureOptcDsc(hw, out.otg, activeUseDsc, activeUseDsc ? &dscParams : nullptr);
	}
	const uint32_t curHTiming = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob);
	if (curHTiming != 0xffffffffu) {
		const uint32_t clearMask = (resizeActive && !activeUseOdm && !activeUseDsc)
		                               ? (kOtgHDivModeMask | kOtgHDivModeManualBit)
		                               : kOtgHDivModeManualBit;
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob,
		               (curHTiming & ~clearMask) | tr.hTimingManualBit);
	}
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTotal + ob, tr.hTotal);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HSyncA + ob, tr.hSyncA);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HBlankSE + ob, tr.hBlankSE);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HSyncACntl + ob, tr.hSyncACntl);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotal + ob, tr.vTotal);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, tr.vTotalMin);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, tr.vTotalMax);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncA + ob, tr.vSyncA);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VBlankSE + ob, tr.vBlankSE);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncACntl + ob, tr.vSyncACntl);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VStartup + ob, tr.vStartup);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VUpdate + ob, tr.vUpdate);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VReady + ob, tr.vReady);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0PstateReg + ob, tr.pstateReg);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2Vtg0Control + out.otg, tr.vtgCtrl & 0x7fff7fffu);

	const uint32_t targetOutMux = activeUseUhbr ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio;
	if (activeUseOdm) {
		partnerTouched = true;
		if (!enableOdmPartnerPipe(rio, out.otg, primaryPipe, targetPartner)) {
			res.status = kResyncFailed;
			res.failedStage = "odm-partner";
			rollback();
			return res;
		}
		const uint32_t src2 = kOptcNumSeg2 | ((primaryPipe & 0xfu) << 16) |
		                      ((targetPartner & 0xfu) << 20) |
		                      (kOptcSegSrcNone << 24) | (kOptcSegSrcNone << 28);
		const uint32_t mem2 = odmMemoryConfigMask(primaryPipe, targetPartner, true, target.width);
		startOtgWithSrc(src2, mem2, targetOutMux);
	} else if (resizeActive && resizeSnap.wasOdmCombine) {
		const uint32_t src1 = kOptcNumSeg1 | ((primaryPipe & 0xfu) << 16) |
		                      (kOptcSegSrcNone << 20) | (kOptcSegSrcNone << 24) | (kOptcSegSrcNone << 28);
		startOtgWithSrc(src1, 0u, targetOutMux);
	} else {
		if (resizeActive && !activeUseDsc && target.width > 0u && target.width <= 0x1fffu) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcWidthCtrl + odmB,
			               optcWidthControlValue(target.width, false, 0u));
		}
		startOtg(targetOutMux);
	}
	if (programCrb) {
		// DET_SIZE_CURRENT advances on VUPDATE, including while the DP stream is blanked.
		const uint32_t pollUs = frame_verify_budget_us(wantMilliHz);
		if (waitOtgMask(kSeg2Otg0Control, rdna4det::kOtgActiveMask, rdna4det::kOtgActiveMask, pollUs)) {
			crbTouched = true;
			res.crbStatus = rdna4det::program_multi_pipe_det(makeDetHwAdapter(&rio), crb, pollUs);
		} else {
			res.crbStatus = rdna4det::kPollTimeout;
			res.failedStage = "crb-otg-start";
		}
		if (res.crbStatus != rdna4det::kOk) {
			res.status = kResyncFailed;
			if (!res.failedStage) res.failedStage = activeUseOdm ? "odm-crb-commit" : "single-crb-commit";
			rollback();
			return res;
		}
	}

	// Atomic latch under OTG_MASTER_UPDATE_LOCK: HUBP geometry + DLG/TTU, DSCL 1:1 bypass,
	// FMT bit depth, plane depth, and DPG dimensions.
	const uint32_t pixClkKhz = static_cast<uint32_t>((target.pixelClockHz + 500ULL) / 1000ULL);
	if (pixClkKhz > 0u) {
		if (resizeActive) {
			const uint32_t g2 = resizeRd(rio, 2u, kSeg2Otg0GlobalCtrl2 + ob);
			if (g2 == UINT32_MAX || !resizeWr(rio, 2u, kSeg2Otg0GlobalCtrl2 + ob,
			                  (g2 & ~kOtgMasterLockSelMask) | ((out.otg & 7u) << kOtgMasterLockSelShift))) {
				res.status = kLockTimeout;
				res.failedStage = "pipe-lock-select";
				rollback();
				return res;
			}
		}
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 1u) ||
		    (resizeActive && !waitOtgMask(kSeg2Otg0MasterLock, kOtgLockStatusMask, kOtgLockStatusMask, 25000u))) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u);
			res.status = kLockTimeout;
			res.failedStage = "pipe-lock";
			rollback();
			return res;
		}

		bool commitOk = true;
		if (resizeActive) {
			const uint32_t vpW = activeUseOdm ? (target.width / 2u) : target.width;
			const uint32_t pitchPx = (geom->pitchPixels >= target.width)
			                             ? geom->pitchPixels
			                             : ((target.width + 31u) & ~31u);
			const uint32_t hBlankStart = tr.hBlankSE & 0x7fffu;
			const uint32_t vBlankStart = tr.vBlankSE & 0x7fffu;
			const bool primaryHubpOk = programHubpGeometryAndDlgLocked(
			    rio, primaryPipe, 0u, 0u, vpW, target.height, pitchPx,
			    tr.hTotalVal, tr.hBlankEnd, tr.vBlankEnd, pixClkKhz, geom->dchubRefClkKhz,
			    geom->hubpRegsPrimary, geom->ttuPrimary);
			const bool primaryScalerOk = programDsclUnityBypass(
			    rio, primaryPipe, vpW, target.height,
			    hBlankStart, tr.hBlankEnd, vBlankStart, tr.vBlankEnd);
			const bool primaryDpgOk = dpgSetDimensions(rio, primaryPipe, vpW, target.height);
			commitOk = primaryHubpOk && primaryScalerOk && primaryDpgOk;
			if (!primaryHubpOk) res.failedStage = "hubp-geometry";
			else if (!primaryScalerOk) res.failedStage = "dscl-geometry";
			else if (!primaryDpgOk) res.failedStage = "dpg-geometry";

			if (activeUseOdm) {
				const rdna4dml::PipeHubpRegs *pRegs =
				    geom->hubpRegsPartner ? geom->hubpRegsPartner : geom->hubpRegsPrimary;
				const rdna4det::HubpTtuTiming *pTtu =
				    geom->ttuPartner ? geom->ttuPartner : geom->ttuPrimary;
				commitOk &= programHubpGeometryAndDlgLocked(
				    rio, targetPartner, vpW, 0u, vpW, target.height, pitchPx,
				    tr.hTotalVal, tr.hBlankEnd, tr.vBlankEnd, pixClkKhz, geom->dchubRefClkKhz,
				    pRegs, pTtu);
				commitOk &= programDsclUnityBypass(
				    rio, targetPartner, vpW, target.height,
				    hBlankStart, tr.hBlankEnd, vBlankStart, tr.vBlankEnd);
				if (planeDepth >= 0) {
					commitOk &= programPlaneFormatLocked(hw, targetPartner, planeDepth);
				}
				commitOk &= dpgSetDimensions(rio, targetPartner, vpW, target.height);
				commitOk &= resizeWr(rio, 2u, kSeg2Dpg0Control + targetPartner * kSeg2DpgStride, 0u);
			}
			// If no external ODM hook is provided, program MPCC/OPTC/OTG_H_TIMING_CNTL inside this lock.
			if (commitOk && !geom->applyOdmHook && (activeUseOdm || resizeSnap.wasOdmCombine)) {
				topologyTouched = true;
				const uint32_t odmPartner = activeUseOdm ? targetPartner : resizeSnap.prevPartnerPipe;
				commitOk = programOdmTopologyLocked(
				    rio, out.otg, primaryPipe, odmPartner, activeUseOdm,
				    target.width, target.height, activeUseDsc,
				    activeUseDsc ? dscParams.numSlicesH : 0u,
				    activeUseDsc ? dscParams.sliceChunkSize : 0u);
				if (!commitOk) res.failedStage = "odm-topology";
			}
		} else {
			const uint32_t refHBlankEnd = static_cast<uint32_t>(
			    (static_cast<uint64_t>(tr.hBlankEnd) * 50000ULL) / pixClkKhz);
			const uint32_t dlgBlank = ((tr.vBlankEnd & 0x7fffu) << 16) | (refHBlankEnd & 0x1fffu);
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2HubpReq0Blank0 + hb, dlgBlank);
		}

		if (resizeActive && geom->globalSync && geom->globalSync->vstartupLines > 0u && tr.hTotalVal > 0u) {
			const rdna4dml::GlobalSync &gs = *geom->globalSync;
			const uint32_t linesDelta = (gs.vreadyOffsetPixels + gs.vupdateWidthPixels + gs.vupdateOffsetPixels) / tr.hTotalVal;
			const bool vreadyAfterVsync = (gs.vstartupLines <= linesDelta) || ((gs.vstartupLines - linesDelta) <= tr.vBlankEnd);
			auto syncHubpVready = [&](uint32_t pipe) {
				const uint32_t hOff = kSeg2Hubp0Cntl + pipe * kSeg2HubpStride;
				const uint32_t cur = hw.rdSeg(hw.cookie, 2u, hOff);
				if (cur != 0xffffffffu) {
					const uint32_t next = vreadyAfterVsync ? (cur | (1u << 8)) : (cur & ~(1u << 8));
					commitOk &= hw.wrSeg(hw.cookie, 2u, hOff, next);
				} else {
					commitOk = false;
				}
			};
			syncHubpVready(primaryPipe);
			if (activeUseOdm && targetPartner < 4u) syncHubpVready(targetPartner);
		}
		commitOk &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + fb, fmtBitDepthControl(activeBpc));
		commitOk &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + fb, fmtDynamicExpControl(activeBpc));
		if (activeUseOdm) {
			const uint32_t fmtPartner = (targetPartner < 4u && targetPartner != primaryPipe)
			                                ? targetPartner
			                                : ((priorPartner < 4u && priorPartner != primaryPipe) ? priorPartner : kNoPartnerPipe);
			if (fmtPartner < 4u) {
				const uint32_t pfb = fmtPartner * kSeg2FmtStride;
				commitOk &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + pfb, fmtBitDepthControl(activeBpc));
				commitOk &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + pfb, fmtDynamicExpControl(activeBpc));
			}
		}
		bool planeOk = true;
		{
			uint32_t pipes[4] {};
			const uint32_t nPipes = resolveOtgHubpPipes(hw, out.otg, pipes);
			if (planeDepth >= 0) {
				planeOk = (nPipes > 0u);
				for (uint32_t i = 0u; planeOk && i < nPipes; ++i) {
					planeOk = programPlaneFormatLocked(hw, pipes[i], planeDepth);
				}
			} else {
				for (uint32_t i = 0u; planeOk && i < nPipes; ++i) {
					planeOk = ensureCmEnabledLocked(hw, pipes[i]);
				}
			}
		}
		commitOk &= planeOk;
		if (!planeOk && !res.failedStage) res.failedStage = "plane-format";

		// Unblank primary DPG inside the atomic lock when not using an external ODM hook.
		if (resizeActive && !(geom->applyOdmHook && (activeUseOdm || resizeSnap.wasOdmCombine))) {
			commitOk &= resizeWr(rio, 2u, kSeg2Dpg0Control + primaryPipe * kSeg2DpgStride, 0u);
		}
		commitOk &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u);

		if (resizeActive && commitOk && geom->applyOdmHook && (activeUseOdm || resizeSnap.wasOdmCombine)) {
			topologyTouched = true;
			// External ODM hook (dcn_multihead.cpp::applyOdmCombine) manages its own OTG_MASTER_UPDATE_LOCK.
			const uint32_t odmPartner = activeUseOdm ? targetPartner : resizeSnap.prevPartnerPipe;
			commitOk &= geom->applyOdmHook(
			    geom->applyOdmCookie, out.otg, primaryPipe, odmPartner, activeUseOdm,
			    target.width, target.height, activeUseDsc,
			    activeUseDsc ? dscParams.numSlicesH : 0u,
			    activeUseDsc ? dscParams.sliceChunkSize : 0u);
			if (commitOk) {
				commitOk = dpgSetBlank(rio, primaryPipe, false);
			}
			if (!commitOk) res.failedStage = "odm-topology";
		}

		if (resizeActive && commitOk) {
			commitOk = waitOtgMask(kSeg2Otg0PipeUpd, kOtgUpdatePendingMask, 0u, frame_verify_budget_us(wantMilliHz));
			if (!commitOk) res.failedStage = "pipe-update";
		}

		if (!commitOk) {
			res.status = kResyncFailed;
			if (!res.failedStage) res.failedStage = "pipe-commit";
			rollback();
			return res;
		}
	}

	// 7 & 8. Program MSA + pixel format, optional pre-unblank HDR10 SDP/VSC, and unblank stream.
	bool hdr10Applied = false;
	bool hdr10UsedVsc = false;
	if (activeUseUhbr) {
		if (!rdna4uhbr::programHpoStreamMsa(hpoHw, activeSe, target, activeBpc, activeUseDsc, false, false)) {
			res.status = kUnblankTimeout;
			rollback();
			return res;
		}
		if (hdrMeta != nullptr && activeBpc >= 10u) {
			hdr10Applied = enterHdr10Signaling(hw, targetOut, dpcd, activeBpc, *hdrMeta, &hdr10UsedVsc);
		} else if (hdrStateChanged && hdrMeta == nullptr) {
			(void)beginHdr10Exit(hw, targetOut);
		}
		if (!rdna4uhbr::unblankHpoStream(hpoHw, activeSe, out.otg)) {
			res.status = kUnblankTimeout;
			rollback();
			return res;
		}
	} else {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam1 + db, tr.msa1);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam2 + db, tr.msa2);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam3 + db, tr.msa3);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam4 + db, tr.msa4);

		const uint32_t pf = dpPixelFormatValue(snap.pixelFmt, activeBpc, activeUseDsc);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0PixelFormat + db, pf);
		const uint32_t col = dpMsaColorimetryValue(snap.msaColorim, activeBpc);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaColorim + db, col);
		if (activeBpc < 10u) {
			if (snap.secCntl != 0xffffffffu && (snap.secCntl & (kDpSecGsp3Enable | kDpSecGsp0Enable)) != 0u) {
				const uint32_t curSec = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
				if (curSec != 0xffffffffu) {
					(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db,
					               curSec & ~(kDpSecGsp3Enable | kDpSecGsp0Enable));
				}
			}
			if (snap.msaMisc != 0xffffffffu && (snap.msaMisc & kDpMsaMiscVscColorimetry) != 0u) {
				const uint32_t curMisc = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db);
				if (curMisc != 0xffffffffu) {
					(void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaMisc + db, curMisc & ~kDpMsaMiscVscColorimetry);
				}
			}
		}
		programVidMN(target.pixelClockHz, activeLinkRate, targetPixCode);

		// Program VSC + HDR SMD (or SDR EOTF=0 exit) before unblanking so the sink latches
		// mode + dynamic range in one transition.
		if (hdrMeta != nullptr && activeBpc >= 10u) {
			hdr10Applied = enterHdr10Signaling(hw, targetOut, dpcd, activeBpc, *hdrMeta, &hdr10UsedVsc);
		} else if (hdrStateChanged && hdrMeta == nullptr) {
			(void)beginHdr10Exit(hw, targetOut);
		}

		if (!resyncAndUnblank(targetPixCode)) {
			res.status = kUnblankTimeout;
			rollback();
			return res;
		}
	}

	// 9. Wait one stabilized frame after unblanking so transition underflow latches settle,
	//    clear the latch (never touching bit 0 soft reset), then verify live frame rate and
	//    DCN 4.01 underflow bits (rdna4det::kOptcUnderflowMask = 0x2400; exclude non-underflow bit 11).
	const uint32_t pollUs = frame_verify_poll_us(wantMilliHz);
	{
		const uint32_t fSettle0 = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0StatusFrame + ob);
		const uint64_t tSettle0 = hw.nowUs(hw.cookie);
		if (fSettle0 != 0xffffffffu) {
			for (;;) {
				const uint32_t fNow = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0StatusFrame + ob);
				if (fNow == 0xffffffffu || fNow != fSettle0) break;
				const uint64_t tNow = hw.nowUs(hw.cookie);
				if (tNow < tSettle0 || (tNow - tSettle0) >= 60000ULL) break;
				hw.delayUs(hw.cookie, pollUs);
			}
		}
	}
	uint32_t optcG = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInGlobal + odmB);
	if (optcG != 0xffffffffu && (optcG & rdna4det::kOptcSoftResetBit) == 0u) {
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcInGlobal + odmB,
		               (optcG & ~rdna4det::kOptcWriteClearMask) | rdna4det::kOptcUnderflowClear);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcInGlobal + odmB,
		               optcG & ~rdna4det::kOptcWriteClearMask);
	}
	const uint32_t budgetUs = frame_verify_budget_us(wantMilliHz);
	const uint64_t t0 = hw.nowUs(hw.cookie);
	const uint32_t f0 = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0StatusFrame + ob);
	bool mmioLost = (f0 == 0xffffffffu);
	FrameVerify fv { f0, 0u, 0ULL, 0u, false };
	uint64_t t1 = t0;
	uint32_t f1 = f0;
	while (!mmioLost && t1 >= t0 && (t1 - t0) < budgetUs) {
		hw.delayUs(hw.cookie, pollUs);
		t1 = hw.nowUs(hw.cookie);
		f1 = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0StatusFrame + ob);
		if (f1 == 0xffffffffu) { mmioLost = true; break; }
		if (frame_verify_step(fv, f1, t1)) break;
	}
	uint32_t df = 0u;
	uint64_t dtUs = 0ULL;
	if (fv.synced && fv.frames >= kFrameVerifyMinFrames && t1 > fv.tEdgeUs) {
		df = fv.frames;
		dtUs = t1 - fv.tEdgeUs;
	} else {
		df = f1 - f0;
		dtUs = (t1 > t0) ? (t1 - t0) : 0ULL;
	}
	if (mmioLost || df == 0u || dtUs == 0ULL) {
		res.status = kRateMismatch;
		rollback();
		return res;
	}
	res.measuredMilliHz = measured_milli_hz(df, dtUs);
	const uint32_t diff = (res.measuredMilliHz >= wantMilliHz)
	                          ? (res.measuredMilliHz - wantMilliHz)
	                          : (wantMilliHz - res.measuredMilliHz);
	if (static_cast<uint64_t>(diff) * 100ULL > static_cast<uint64_t>(wantMilliHz) * 15ULL + 1500000ULL) {
		res.status = kRateMismatch;
		rollback();
		return res;
	}

	optcG = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInGlobal + odmB);
	if (optcG != 0xffffffffu && (optcG & rdna4det::kOptcUnderflowMask) != 0u) {
		res.status = kUnderflow;
		res.diagOptcG = optcG;
		rollback();
		return res;
	}

	// Tear down detached ODM partner pipe clocks only after post-commit verification passes.
	if (resizeActive && resizeSnap.wasOdmCombine && resizeSnap.prevPartnerPipe < 4u &&
	    (!activeUseOdm || resizeSnap.prevPartnerPipe != targetPartner)) {
		disableOdmPartnerPipe(rio, resizeSnap.prevPartnerPipe);
	}

	res.trainedLinkRate = activeLinkRate;
	res.trainedLanes = activeLanes;
	res.bpcUsed = activeBpc;
	res.dscBppX16 = activeUseDsc ? static_cast<uint16_t>(dscParams.bppX16) : 0u;
	res.odmCombined = activeUseOdm;
	res.partnerPipe = activeUseOdm ? targetPartner : kNoPartnerPipe;
	res.uhbrActive = activeUseUhbr;
	res.hdr10Applied = hdr10Applied;
	res.hdr10UsedVsc = hdr10Applied && hdr10UsedVsc;
	if (hw.raiseClocks && (holdDisp != plan.needDispClkKhz || holdDpp != plan.needDppClkKhz)) {
		(void)hw.raiseClocks(hw.cookie, plan.needDispClkKhz, plan.needDppClkKhz);
	}
	res.status = kOk;
	return res;
}

}  // namespace rdna4modeset
