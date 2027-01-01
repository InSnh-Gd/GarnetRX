// dcn41_dpms_pure.h: DCN 4.1 DisplayPort, HDMI TMDS, fail-closed HDMI FRL,
// and secondary multi-OTG hardware DPMS sleep/wake helpers.
#pragma once

#include <stdint.h>

#include "dcn41_ddc_pad_pure.h"
#include "dcn_hdmi_y420_pure.h"
#include "dcn41_modeset.h"

namespace rdna4dpms {

constexpr uint32_t kDpcdLinkBwSet          = 0x0100u;
constexpr uint32_t kDpcdLaneCountSet       = 0x0101u;
constexpr uint32_t kDpcdSetPowerState      = 0x0600u;
constexpr uint8_t  kDpPowerStateD0         = 0x01u;
constexpr uint8_t  kDpPowerStateD3         = 0x02u;
constexpr uint32_t kStreamIdlePolls        = 5000u;   // 50 ms at 10 us/step
constexpr uint32_t kHdmiFifoResetPolls     = 1000u;   // 10 ms at 10 us/step
constexpr uint32_t kBlankSettleUs          = 20000u;  // 20 ms idle pattern settle
constexpr uint32_t kWakeSettleUs           = 20000u;  // 20 ms sink wakeup settle
constexpr uint32_t kOptcUnderflowCheckUs   = 1000u;   // 1 ms post-clear underflow observation
constexpr uint32_t kWakeAuxRetries         = 3u;

// HDMI TMDS / FRL classification and DCN 4.01 VBIOS DMUB ABI constants.
constexpr uint32_t kHdmiTmdsMaxPixelClockKhz = 600000u; // HDMI 2.0 TMDS ceiling (600 MHz)
constexpr uint32_t kDigModeDp                = 0u;
constexpr uint32_t kDigModeDviTmds           = 2u;      // ATOM_ENCODER_MODE_DVI
constexpr uint32_t kDigModeHdmiTmds          = 3u;      // ATOM_ENCODER_MODE_HDMI
constexpr uint32_t kDigModeHdmiFrl           = 4u;      // ATOM_ENCODER_MODE_HDMI_FRL
constexpr uint32_t kDigModeDpMst             = 5u;
constexpr uint32_t kOtgOutMuxShift           = 20u;
constexpr uint32_t kOtgOutMuxMask            = 3u << kOtgOutMuxShift;
constexpr uint32_t kOtgOutMuxDio             = 0u;
constexpr uint32_t kOtgOutMuxHpoDp           = 2u;
constexpr uint8_t  kConnObjIdDp              = 0x13u;   // CONNECTOR_ID_DISPLAY_PORT
constexpr uint8_t  kConnObjIdHdmiA           = 0x0Cu;   // CONNECTOR_ID_HDMI_TYPE_A
constexpr uint8_t  kAtomCombophyPll0         = 0x14u;   // ATOM_COMBOPHY_PLL0..3 = 0x14..0x17
constexpr uint8_t  kEncoderObjIdUniphy0      = 0x1Eu;   // ENCODER_OBJECT_ID_INTERNAL_UNIPHY (PHY A/B)
constexpr uint8_t  kEncoderObjIdUniphy1      = 0x20u;   // ENCODER_OBJECT_ID_INTERNAL_UNIPHY1 (PHY C/D)
constexpr uint8_t  kAtomXmitDisable          = 0u;      // ATOM_TRANSMITTER_ACTION_DISABLE
constexpr uint8_t  kAtomXmitEnable           = 1u;      // ATOM_TRANSMITTER_ACTION_ENABLE
constexpr uint8_t  kAtomXmitSetDrive         = 11u;     // TRANSMITTER_CONTROL_SET_VOLTAGE_AND_PREEMPASIS
constexpr uint8_t  kAtomEncStreamSetup       = 0x0Fu;   // ATOM_ENCODER_CMD_STREAM_SETUP
constexpr uint32_t kDmubHdrDigEnc            = 0x0C000080u; // type=0x80, sub=0, payload=12
constexpr uint32_t kDmubHdrXmit              = 0x3C000180u; // type=0x80, sub=1, payload=60
constexpr uint32_t kDmubHdrPclk              = 0x10000280u; // type=0x80, sub=2, payload=16

// Boot-arg `garnet-dpms` (default ON unless explicitly set to 0).
inline bool boot_arg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Effective display power demand from IOFramebuffer kIOPowerAttribute (0/1=off, 2=on)
// and kConnectionPower (0=off, non-zero=on).
inline bool should_be_on(uint32_t fbPowerState, uint32_t connPower) {
	return fbPowerState >= 2u && connPower != 0u;
}

// DPCD D3 -> D0 resets the sink's DSC decoder (DPCD 0x160 / PPS), so waking a
// compressed DP link requires a full modeset/retrain after dpmsWakePrepare().
constexpr bool dp_wake_requires_full_retrain(bool dscActive) {
	return dscActive;
}

enum class OutputKind : uint32_t {
	Unknown  = 0u,
	Dp       = 1u,
	HdmiTmds = 2u,
	HdmiFrl  = 3u,
};

inline bool is_tmds_dig_mode(uint32_t digMode) {
	return digMode == kDigModeDviTmds || digMode == kDigModeHdmiTmds;
}

inline uint8_t tmds_encoder_mode(uint32_t digMode) {
	return (digMode == kDigModeHdmiTmds) ? static_cast<uint8_t>(kDigModeHdmiTmds)
	                                     : static_cast<uint8_t>(kDigModeDviTmds);
}

// Classify an active DCN 4.01 output into DP, HDMI TMDS, or HDMI 2.1 FRL.
// Unproven HDMI 2.1 FRL (HPO OTG_OUT_MUX != 0, >600 MHz pixel clock, or FRL mode)
// is explicitly separated so callers fail closed back to software blanking without
// touching HPO registers blindly.
inline OutputKind classify_output(const rdna4aux::ActiveOutput &out,
                                  uint32_t otgControlReg = 0u,
                                  uint32_t pixelClockKhz = 0u,
                                  bool frlCapsProven = false) {
	(void)frlCapsProven;
	if (!out.found || out.otg >= 4u || out.dig >= 4u) return OutputKind::Unknown;
	const uint32_t outMux = (otgControlReg != 0xffffffffu)
	                            ? ((otgControlReg & kOtgOutMuxMask) >> kOtgOutMuxShift)
	                            : 0u;
	if (out.isDp) {
		if ((outMux != kOtgOutMuxDio && outMux != kOtgOutMuxHpoDp) || !out.auxValid) {
			return OutputKind::Unknown;
		}
		return OutputKind::Dp;
	}
	if (outMux != kOtgOutMuxDio || out.digMode == kDigModeHdmiFrl) {
		return OutputKind::HdmiFrl;
	}
	if (!is_tmds_dig_mode(out.digMode)) return OutputKind::Unknown;
	if (pixelClockKhz > kHdmiTmdsMaxPixelClockKhz) return OutputKind::HdmiFrl;
	const uint32_t link = (out.link < 4u) ? out.link : out.dig;
	if (link >= 4u || out.hpd >= 4u) return OutputKind::Unknown;
	return OutputKind::HdmiTmds;
}

// Hardware DPMS is admitted for proven DP and HDMI TMDS outputs only; unproven FRL fails closed.
inline bool can_hw_dpms_kind(OutputKind kind, bool frlCapsProven = false) {
	(void)frlCapsProven;
	return kind == OutputKind::Dp || kind == OutputKind::HdmiTmds;
}

inline bool can_hw_dpms(const rdna4aux::ActiveOutput &out,
                        uint32_t otgControlReg = 0u,
                        uint32_t pixelClockKhz = 0u) {
	return can_hw_dpms_kind(classify_output(out, otgControlReg, pixelClockKhz));
}

// ---- Pure 64-byte DMUB VBIOS command builders (byte-identical to dcn41_dmub_cmd) ----
struct DmubCmd {
	uint32_t dw[16];
};

inline uint8_t encoder_obj_id_for_phy(uint8_t phyId) {
	return (phyId < 2u) ? kEncoderObjIdUniphy0 : kEncoderObjIdUniphy1;
}

inline uint8_t pll_id_for_index(uint8_t pllIdx) {
	return static_cast<uint8_t>(kAtomCombophyPll0 + (pllIdx & 3u));
}

inline void build_dmub_transmitter_control(DmubCmd *cmd, uint8_t phyId, uint8_t atomAction,
                                           uint8_t modeLaneSet, uint8_t lanes,
                                           uint32_t pixelClockKhz, uint8_t hpdSel1Based,
                                           uint8_t digFeSel, uint8_t connObjId,
                                           uint8_t hpoInstance = 0u,
                                           uint8_t txffeLaneSel = 0u) {
	if (!cmd) return;
	for (uint32_t i = 0u; i < 16u; ++i) cmd->dw[i] = 0u;
	cmd->dw[0] = kDmubHdrXmit;
	cmd->dw[1] = static_cast<uint32_t>(phyId) |
	             (static_cast<uint32_t>(atomAction) << 8) |
	             (static_cast<uint32_t>(modeLaneSet) << 16) |
	             (static_cast<uint32_t>(lanes) << 24);
	cmd->dw[2] = pixelClockKhz / 10u; // symclk_10khz
	cmd->dw[3] = static_cast<uint32_t>(hpdSel1Based) |
	             (static_cast<uint32_t>(digFeSel) << 8) |
	             (static_cast<uint32_t>(connObjId) << 16) |
	             (static_cast<uint32_t>(hpoInstance) << 24);
	cmd->dw[4] = static_cast<uint32_t>(txffeLaneSel); // payload[12] = txffe_lane_sel
}

inline void build_dmub_set_pixel_clock(DmubCmd *cmd, uint32_t pixelClockKhz, uint8_t pllId,
                                       uint8_t encoderObjId, uint8_t encoderMode,
                                       uint8_t miscInfo, uint8_t crtcId,
                                       uint8_t deepColorRatio = 0u) {
	if (!cmd) return;
	for (uint32_t i = 0u; i < 16u; ++i) cmd->dw[i] = 0u;
	cmd->dw[0] = kDmubHdrPclk;
	cmd->dw[1] = pixelClockKhz * 10u; // pixclk_100hz
	cmd->dw[2] = static_cast<uint32_t>(pllId) |
	             (static_cast<uint32_t>(encoderObjId) << 8) |
	             (static_cast<uint32_t>(encoderMode) << 16) |
	             (static_cast<uint32_t>(miscInfo) << 24);
	cmd->dw[3] = static_cast<uint32_t>(crtcId) |
	             (static_cast<uint32_t>(deepColorRatio) << 8);
}

inline void build_dmub_encoder_control(DmubCmd *cmd, uint8_t digId, uint8_t action,
                                       uint8_t digMode, uint8_t lanes, uint32_t pixelClockKhz,
                                       uint8_t bitPerColor = 0u, uint8_t dpLinkRate270Mhz = 0u) {
	if (!cmd) return;
	for (uint32_t i = 0u; i < 16u; ++i) cmd->dw[i] = 0u;
	cmd->dw[0] = kDmubHdrDigEnc;
	cmd->dw[1] = static_cast<uint32_t>(digId) |
	             (static_cast<uint32_t>(action) << 8) |
	             (static_cast<uint32_t>(digMode) << 16) |
	             (static_cast<uint32_t>(lanes) << 24);
	cmd->dw[2] = pixelClockKhz / 10u; // pclk_10khz
	cmd->dw[3] = static_cast<uint32_t>(bitPerColor) |
	             (static_cast<uint32_t>(dpLinkRate270Mhz) << 8);
}

// Build a parameterized DIG1_TRANSMITTER_CONTROL packet for either DP or HDMI TMDS.
// Action matches rdna4modeset::Hw::phyControl: 1=ENABLE, 2=DISABLE, 3=SET_DRIVE (DP only).
inline bool build_phy_control_cmd(DmubCmd *cmd, const rdna4aux::ActiveOutput &out,
                                  uint32_t action, uint8_t rateCode, uint8_t lanes,
                                  uint8_t swing, uint8_t preEmph,
                                  uint32_t pixelClockKhz = 0u) {
	if (!cmd || !out.found || out.dig >= 4u || out.hpd >= 4u) return false;
	const uint8_t phyId = static_cast<uint8_t>((out.link < 4u) ? out.link : out.dig);
	const uint8_t hpdSel = static_cast<uint8_t>(out.hpd + 1u);

	if (out.isDp) {
		const bool isUhbr = rdna4aux::isUhbrRateCode(rateCode) || (out.isHpo && action == 2u);
		// The transmitter firmware takes a tenth of the lane bit rate for both codings (81000 for HBR3,
		// 100000 / 135000 / 200000 for UHBR in 10 kHz units), not the 32-bit symbol clock of 128b/132b.
		const uint32_t symClkKhz = rdna4aux::linkCodeToRateKbps(rateCode) / 10u;
		uint8_t atomAction = kAtomXmitEnable;
		uint8_t modeLaneSet = isUhbr ? static_cast<uint8_t>(kDigModeDpMst) : 0u;
		uint8_t laneCount = lanes;
		uint32_t pclkKhz = symClkKhz;
		uint8_t digFeSel = 0u;
		uint8_t hpoInstance = 0u;
		uint8_t txffeLaneSel = 0u;
		const uint8_t connObjId = kConnObjIdDp;
		if (isUhbr) {
			hpoInstance = static_cast<uint8_t>(out.isHpo ? (out.hpoLinkEnc & 3u) : (preEmph & 3u));
		}
		if (action == 1u) {
			digFeSel = isUhbr ? 0u : static_cast<uint8_t>(1u << out.dig);
		} else if (action == 2u) {
			atomAction = kAtomXmitDisable;
			laneCount = 0u;
			pclkKhz = 0u;
		} else if (action == 3u) {
			atomAction = kAtomXmitSetDrive;
			if (isUhbr) {
				modeLaneSet = static_cast<uint8_t>(swing & 0x0fu); // TX FFE preset 0..15
				txffeLaneSel = (lanes >= 1u && lanes <= 4u)
				                   ? static_cast<uint8_t>((1u << lanes) - 1u)
				                   : 0u;
			} else {
				modeLaneSet = static_cast<uint8_t>((swing & 3u) | ((preEmph & 3u) << 3));
			}
		} else {
			return false;
		}
		build_dmub_transmitter_control(cmd, phyId, atomAction, modeLaneSet, laneCount,
		                               pclkKhz, hpdSel, digFeSel, connObjId, hpoInstance,
		                               txffeLaneSel);
		return true;
	}

	if (!is_tmds_dig_mode(out.digMode)) return false;
	const uint8_t encMode = tmds_encoder_mode(out.digMode);
	if (action == 2u) {
		build_dmub_transmitter_control(cmd, phyId, kAtomXmitDisable,
		                               encMode, 4u,
		                               0u, hpdSel, 0u, kConnObjIdHdmiA, 0u);
		return true;
	}
	if (action == 1u) {
		if (pixelClockKhz == 0u || pixelClockKhz > kHdmiTmdsMaxPixelClockKhz) return false;
		const uint8_t digFeSel = static_cast<uint8_t>(1u << out.dig);
		build_dmub_transmitter_control(cmd, phyId, kAtomXmitEnable,
		                               encMode, 4u,
		                               pixelClockKhz, hpdSel, digFeSel, kConnObjIdHdmiA, 0u);
		return true;
	}
	return false;
}

struct DpSavedState {
	bool valid { false };
	uint8_t linkRate { 0u };
	uint8_t laneCount { 0u };
	bool fecEnabled { false };
	bool isHpo { false };
	rdna4uhbr::PayloadPlan hpoPayload {};
	uint16_t hpoHblankMinSym { 0u };
};

struct HdmiSavedState {
	bool valid { false };
	uint8_t pllIdx { 0u };
	uint8_t digMode { static_cast<uint8_t>(kDigModeDviTmds) };
	uint32_t pixelClockKhz { 0u };
	bool hdmiControlValid { false };
	uint32_t hdmiControl { 0u };
	bool isYCbCr420 { false };
	uint8_t deepColorRatio { 0u };
};

struct OffResult {
	bool streamBlanked { false };
	bool phyDisabled { false };
	bool sinkD3Written { false };
	bool refusedFrl { false };
	OutputKind kind { OutputKind::Unknown };
};

namespace detail {

inline bool update_reg(const rdna4modeset::Hw &hw, uint32_t seg, uint32_t off,
                       uint32_t clearMask, uint32_t setBits) {
	const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
	if (cur == 0xffffffffu) return false;
	return hw.wrSeg(hw.cookie, seg, off, (cur & ~clearMask) | (setBits & clearMask));
}

inline bool verify_optc_no_underflow(const rdna4modeset::Hw &hw, uint32_t otg) {
	if (otg >= 4u) return false;
	const uint32_t regOff = rdna4modeset::kSeg2OptcInGlobal + otg * rdna4modeset::kSeg2OdmStride;
	const uint32_t cur = hw.rdSeg(hw.cookie, 2u, regOff);
	if (cur == 0xffffffffu) return false;
	// Pulse bit 12 (OPTC_UNDERFLOW_CLEAR) then release it while never touching bit 0 soft reset.
	const uint32_t base = cur & ~0x80003c01u;
	if (!hw.wrSeg(hw.cookie, 2u, regOff, base | (1u << 12))) return false;
	if (!hw.wrSeg(hw.cookie, 2u, regOff, base)) return false;
	hw.delayUs(hw.cookie, kOptcUnderflowCheckUs);
	const uint32_t after = hw.rdSeg(hw.cookie, 2u, regOff);
	return after != 0xffffffffu && (after & 0x2400u) == 0u;
}

}  // namespace detail

// ---- DisplayPort stream DPMS off / wake ----
// Blank DP video stream, write DPCD D3, disable PHY via DMUB, and clear link training bits.
// Does NOT stop OTG/DTO registers so captureSnapshot() and secondary HELD pipes stay intact.
inline OffResult dpStreamOff(const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out,
                             DpSavedState *saved = nullptr) {
	OffResult res {};
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || !out.found || !out.isDp ||
	    out.dig >= 4u || out.otg >= 4u) {
		return res;
	}
	res.kind = OutputKind::Dp;
	const uint32_t link = (out.link < 4u) ? out.link : out.dig;
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t be = link * rdna4modeset::kSeg2DigStride;

	if (saved) {
		*saved = DpSavedState {};
		if (out.auxValid && hw.auxIo.read && hw.auxIo.write) {
			uint8_t linkCfg[2] {};
			if (rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, kDpcdLinkBwSet, linkCfg, 2u)) {
				const uint8_t lanes = static_cast<uint8_t>(linkCfg[1] & 0x1fu);
				if (rdna4aux::linkCodeToRateKbps(linkCfg[0]) > 0u && lanes >= 1u && lanes <= 4u) {
					saved->linkRate = linkCfg[0];
					saved->laneCount = lanes;
					saved->isHpo = out.isHpo || rdna4aux::isUhbrRateCode(linkCfg[0]);
					const uint32_t dphy = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0DphyCntl + be);
					saved->fecEnabled = !saved->isHpo && (dphy != 0xffffffffu) && ((dphy & (1u << 4)) != 0u);
					saved->valid = true;
				}
			}
		}
	}

	// 1. Blank DP video stream (HPO DP_SYM32_ENC or DIO DP_VID_STREAM_CNTL).
	if (out.isHpo && out.hpoStreamEnc < 4u) {
		const rdna4uhbr::HpoHw hpoHw = rdna4modeset::makeHpoHw(hw);
		if (saved && saved->valid) {
			const uint32_t hb = hw.rdSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpSym32Enc0HblankCntl +
			                                                out.hpoStreamEnc * rdna4uhbr::kSeg2HpoStride);
			saved->hpoPayload = rdna4uhbr::readUhbrPayload(hpoHw, out.hpoStreamEnc, out.hpoLinkEnc);
			saved->hpoHblankMinSym = static_cast<uint16_t>(hb & 0xffffu);
		}
		res.streamBlanked = rdna4uhbr::blankHpoStream(hpoHw, out.hpoStreamEnc);
		if (res.streamBlanked) hw.delayUs(hw.cookie, kBlankSettleUs);
		// The same order as a mode switch: free the time slots in the sink and the encoder while the link runs.
		if (out.hpoLinkEnc < 4u && out.auxValid && rdna4uhbr::detail::hpdConnected(hpoHw, out.hpd)) {
			(void)hw.wrSeg(hw.cookie, 2u, rdna4uhbr::kSeg2DpDphySym320VcRate0 +
			                                  out.hpoLinkEnc * rdna4uhbr::kSeg2HpoStride + out.hpoStreamEnc, 0u);
			(void)rdna4uhbr::updateUhbrTimeSlots(hpoHw, out, out.hpoStreamEnc, out.hpoLinkEnc, 0u);
		}
		(void)rdna4uhbr::disableHpoStream(hpoHw, out.hpoStreamEnc);
	} else {
		uint32_t v = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db);
		if (v != 0xffffffffu) {
			v = (v & ~(1u | (3u << 8))) | (2u << 8); // ENABLE=0, DIS_DEFER=2
			if (hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db, v)) {
				for (uint32_t i = 0u; i < kStreamIdlePolls; ++i) {
					const uint32_t r = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db);
					if (r == 0xffffffffu) break;
					if ((r & (1u << 16)) == 0u) {
						res.streamBlanked = true;
						break;
					}
					hw.delayUs(hw.cookie, 10u);
				}
			}
		}
		if (res.streamBlanked) {
			const uint32_t sf = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0SteerFifo + db);
			if (sf != 0xffffffffu) {
				(void)hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0SteerFifo + db, sf | 2u);
			}
			hw.delayUs(hw.cookie, kBlankSettleUs);
		}
	}

	// 2. Notify sink to enter D3 sleep (DPCD 0x00600 = 0x02) BEFORE dropping PHY link.
	if (out.auxValid && hw.auxIo.read && hw.auxIo.write) {
		const uint8_t d3 = kDpPowerStateD3;
		res.sinkD3Written = rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd,
		                                        kDpcdSetPowerState, &d3, 1u);
	}

	// 3. Disable PHY transmitter via DMUB DIG1_TRANSMITTER_CONTROL (action=2 -> DISABLE). The HPO encoders
	//    leave its symbol clock first: they hang the bus when the clock stops under them.
	if (out.isHpo && out.hpoLinkEnc < 4u) {
		const rdna4uhbr::HpoHw hpoHw = rdna4modeset::makeHpoHw(hw);
		(void)rdna4uhbr::disableHpoLink(hpoHw, out.hpoLinkEnc);
		(void)rdna4uhbr::stopHpoSymbolClocks(hpoHw, out.hpoStreamEnc, out.hpoLinkEnc);
	}
	if (hw.phyControl) {
		res.phyDisabled = hw.phyControl(hw.cookie, 2u, 0u, 0u, 0u,
		                                out.isHpo ? static_cast<uint8_t>(out.hpoLinkEnc & 3u) : 0u);
	} else if (hw.dmubSubmit) {
		DmubCmd cmd {};
		if (build_phy_control_cmd(&cmd, out, 2u, 0u, 0u, 0u, 0u, 0u)) {
			res.phyDisabled = hw.dmubSubmit(hw.cookie, cmd.dw);
		}
	}
	if (!out.isHpo || out.hpoLinkEnc >= 4u) {
		(void)hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0TrainPatSel + be, 0u);
		const uint32_t lc = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0LinkCntl + be);
		if (lc != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0LinkCntl + be, lc & ~(1u << 4));
		}
		(void)hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0DphyIntCtrl + be, 0u);
	}
	return res;
}

// Backward-compatible DP DPMS-off entry point.
inline OffResult dpmsOff(const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out) {
	return dpStreamOff(hw, out, nullptr);
}

struct WakePrepResult {
	bool auxPadRestored { false };
	bool sinkD0Written { false };
};

// Prepare a DP sink for link retraining on DPMS wake: restore AUX pads, write
// DPCD 0x00600 = 0x01 (D0) with bounded retries, and wait 20 ms for sink wakeup.
inline WakePrepResult dpmsWakePrepare(const rdna4modeset::Hw &hw,
                                      const rdna4aux::ActiveOutput &out,
                                      const rdna4ddcpad::DdcPadHw *padHw) {
	WakePrepResult res {};
	if (!hw.delayUs || !out.found || !out.isDp || !out.auxValid) return res;

	if (padHw && out.aux < rdna4ddcpad::kMaxDdcLines) {
		res.auxPadRestored = rdna4ddcpad::set_ddc_pad_mode(*padHw, static_cast<uint8_t>(out.aux), false);
	}
	if (hw.auxIo.read && hw.auxIo.write) {
		const uint8_t d0 = kDpPowerStateD0;
		for (uint32_t attempt = 0u; attempt < kWakeAuxRetries; ++attempt) {
			if (rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdSetPowerState, &d0, 1u)) {
				res.sinkD0Written = true;
				break;
			}
			hw.delayUs(hw.cookie, 5000u);
		}
	}
	hw.delayUs(hw.cookie, kWakeSettleUs);
	return res;
}

struct DpWakeResult {
	bool ok { false };
	bool auxPadRestored { false };
	bool sinkD0Written { false };
	bool linkTrained { false };
	bool streamUnblanked { false };
	bool underflowFree { false };
};

// Wake a DP output whose OTG timing remained active (used by secondary DP outputs):
// restore AUX pads + DPCD D0, retrain link at saved rate/lanes, unblank DP stream,
// and verify zero OPTC underflows.
inline DpWakeResult dpStreamWake(const rdna4modeset::Hw &hw,
                                 const rdna4aux::ActiveOutput &out,
                                 const rdna4ddcpad::DdcPadHw *padHw,
                                 const DpSavedState &saved) {
	DpWakeResult res {};
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || !hw.phyControl ||
	    !out.found || !out.isDp || !out.auxValid || out.dig >= 4u || out.otg >= 4u) {
		return res;
	}
	const WakePrepResult prep = dpmsWakePrepare(hw, out, padHw);
	res.auxPadRestored = prep.auxPadRestored;
	res.sinkD0Written = prep.sinkD0Written;

	rdna4aux::DpcdCaps dpcd {};
	if (rdna4aux::readDpcdCaps(hw.auxIo, out.aux, out.hpd, &dpcd) != rdna4aux::kOk || !dpcd.valid) {
		return res;
	}
	const uint8_t rate = (saved.valid && rdna4aux::linkCodeToRateKbps(saved.linkRate) > 0u)
	                         ? saved.linkRate
	                         : dpcd.maxLinkRate;
	const uint8_t lanes = (saved.valid && saved.laneCount >= 1u && saved.laneCount <= 4u)
	                          ? saved.laneCount
	                          : dpcd.maxLaneCount;
	const bool wakeHpo = (out.isHpo || saved.isHpo) && rdna4aux::isUhbrRateCode(rate) &&
	                     rdna4aux::dpcdSupportsUhbrRate(dpcd, rate) &&
	                     out.hpoStreamEnc < 4u && out.hpoLinkEnc < 4u;
	if (wakeHpo) {
		const rdna4uhbr::HpoHw hpoHw = rdna4modeset::makeHpoHw(hw);
		const rdna4uhbr::TrainResult tr =
		    rdna4uhbr::trainUhbrLink(hpoHw, out, dpcd, rate, lanes, out.hpoStreamEnc, out.hpoLinkEnc);
		if (tr.status != rdna4uhbr::kTrainOk) return res;
		res.linkTrained = true;
		res.streamUnblanked = rdna4uhbr::enableHpoStream(hpoHw, out.hpoStreamEnc, out.hpoLinkEnc) &&
		                      rdna4uhbr::programUhbrPayload(hpoHw, out, out.hpoStreamEnc, out.hpoLinkEnc,
		                                                    saved.hpoPayload, saved.hpoHblankMinSym) &&
		                      rdna4uhbr::unblankHpoStream(hpoHw, out.hpoStreamEnc, out.otg);
		if (!res.streamUnblanked) return res;
		res.underflowFree = detail::verify_optc_no_underflow(hw, out.otg);
		res.ok = res.linkTrained && res.streamUnblanked && res.underflowFree;
		return res;
	}

	const bool fec = saved.valid ? saved.fecEnabled : false;
	if (!rdna4modeset::trainDpLink(hw, out, dpcd, rate, lanes, fec)) {
		return res;
	}
	res.linkTrained = true;

	const uint32_t link = (out.link < 4u) ? out.link : out.dig;
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t be = link * rdna4modeset::kSeg2DigStride;
	(void)detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0BeCntl + be,
	                         1u << (8u + out.dig), 1u << (8u + out.dig));
	(void)detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0StreamMap + out.dig, 7u, link & 7u);
	(void)detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + db, 0x10u, 0x10u);
	(void)detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FeEnCntl + db, 1u, 1u);

	// Pulse DP_STEER_FIFO reset, enable FIFO, prime DP_VID_STREAM_CNTL with DIS_DEFER=2,
	// then reset/enable DIG_FIFO_CTRL0 (preserving DIG_FIFO_OUTPUT_PIXEL_PER_CYCLE [9:8]).
	uint32_t sf = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0SteerFifo + db);
	if (sf == 0xffffffffu) return res;
	sf &= ~0x74u;
	if (!hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0SteerFifo + db, sf | 2u)) return res;
	hw.delayUs(hw.cookie, 10u);
	if (!hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0SteerFifo + db, sf & ~2u) ||
	    !hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0SteerFifo + db, (sf & ~2u) | 1u)) {
		return res;
	}

	uint32_t vid = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db);
	if (vid == 0xffffffffu ||
	    !hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db, (vid & ~0x301u) | 0x201u)) {
		return res;
	}
	hw.delayUs(hw.cookie, 200u);

	uint32_t df = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db);
	if (df == 0xffffffffu) return res;
	const uint32_t pixPerCycle = df & (3u << 8);
	df = (df & ~0x3010037fu) | (7u << 2) | pixPerCycle;
	if (!hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, df | 2u)) return res;
	bool fifoAck = false;
	for (uint32_t i = 0u; i < kStreamIdlePolls; ++i) {
		const uint32_t r = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db);
		if (r == 0xffffffffu) return res;
		if ((r & (1u << 20)) != 0u) {
			fifoAck = true;
			break;
		}
		hw.delayUs(hw.cookie, 10u);
	}
	if (!fifoAck || !hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, df & ~2u)) return res;
	fifoAck = false;
	for (uint32_t i = 0u; i < kStreamIdlePolls; ++i) {
		const uint32_t r = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db);
		if (r == 0xffffffffu) return res;
		if ((r & (1u << 20)) == 0u) {
			fifoAck = true;
			break;
		}
		hw.delayUs(hw.cookie, 10u);
	}
	if (!fifoAck || !hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, (df & ~2u) | 1u)) return res;
	hw.delayUs(hw.cookie, 100u);

	vid = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db);
	if (vid != 0xffffffffu &&
	    hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db, vid | 1u)) {
		for (uint32_t i = 0u; i < kStreamIdlePolls; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db);
			if (r == 0xffffffffu) return res;
			if ((r & 0x10001u) == 0x10001u) {
				res.streamUnblanked = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
	}
	if (!res.streamUnblanked) return res;

	res.underflowFree = detail::verify_optc_no_underflow(hw, out.otg);
	res.ok = res.linkTrained && res.streamUnblanked && res.underflowFree;
	return res;
}

// ---- Primary DPMS OFF ordering ----
enum class PrimaryOffResult : uint32_t {
	Off         = 0u, // at the gate: go ahead; as the final result: the output is blanked
	Unsupported = 1u, // this output cannot be blanked; nothing was touched
	Busy        = 2u, // display lease not available at the gate; nothing was touched
	Failed      = 3u, // blanking failed after quiescing; restore() has run
};

inline PrimaryOffResult primary_dpms_off_gate(OutputKind kind) {
	return can_hw_dpms_kind(kind) ? PrimaryOffResult::Off : PrimaryOffResult::Unsupported;
}

// gate() must not change any state. quiesce() stops what depends on the output, blank() blanks it
// and drops every lock it took before returning, restore() undoes quiesce().
template <class Gate, class Quiesce, class Blank, class Restore>
inline PrimaryOffResult run_primary_dpms_off(Gate gate, Quiesce quiesce, Blank blank, Restore restore) {
	const PrimaryOffResult admitted = gate();
	if (admitted != PrimaryOffResult::Off) return admitted;
	quiesce();
	if (blank()) return PrimaryOffResult::Off;
	restore();
	return PrimaryOffResult::Failed;
}

// ---- Primary DPMS wake result ----
constexpr uint32_t kPrimaryWakeRetryDelayMs = 500u; // longer than one AUX session (~120 ms)

// Without the display lease nothing was reprogrammed, so only a full modeset can light the output.
inline bool primary_wake_needs_retrain(bool leaseHeld, bool needRetrain) {
	return needRetrain || !leaseHeld;
}

inline bool primary_wake_is_lit(bool leaseHeld, bool needRetrain, bool retrainOk) {
	return !primary_wake_needs_retrain(leaseHeld, needRetrain) || retrainOk;
}

// The delayed retry runs only while the power-on request it serves still stands.
inline bool primary_wake_retry_due(bool pending, bool stopping, bool sleeping, bool transitionsBlocked,
                                   bool connected, bool wantOn) {
	return pending && !stopping && !sleeping && !transitionsBlocked && connected && wantOn;
}

// ---- HDMI TMDS stream DPMS off / wake (fail-closed on unproven HDMI 2.1 FRL) ----
// Blank HDMI TMDS DIG FE/FIFO, disconnect BE-to-FE and FE SYMCLK, and disable PHY
// via DMUB DIG1_TRANSMITTER_CONTROL (connObjId=0x0C, mode=2, lanenum=4).
// Leaves OTG timing and HUBP state intact; never touches ODM_MEM_PWR_CTRL2 or HPO regs.
inline OffResult hdmiTmdsOff(const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out,
                             uint32_t pixelClockKhz, HdmiSavedState *saved = nullptr) {
	OffResult res {};
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || !out.found || out.otg >= 4u || out.dig >= 4u) {
		return res;
	}
	const uint32_t ob = out.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + ob);
	const OutputKind kind = classify_output(out, otgCtrl, pixelClockKhz);
	res.kind = kind;
	if (kind == OutputKind::HdmiFrl) {
		res.refusedFrl = true;
		return res;
	}
	if (kind != OutputKind::HdmiTmds || pixelClockKhz == 0u) {
		return res;
	}

	const uint32_t link = (out.link < 4u) ? out.link : out.dig;
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t be = link * rdna4modeset::kSeg2DigStride;

	if (saved) {
		*saved = HdmiSavedState {};
		const uint32_t pllReg = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1Otg0PhyPllPixRateCntl + out.otg * 4u);
		const uint32_t pllIdx = (pllReg != 0xffffffffu && (pllReg & 7u) < 4u) ? (pllReg & 7u) : link;
		const uint32_t hdmiCtl = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0HdmiControl + db);
		const uint32_t optcFmt = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2OptcDataFmt + out.otg * rdna4modeset::kSeg2OdmStride);
		saved->pllIdx = static_cast<uint8_t>(pllIdx);
		saved->digMode = static_cast<uint8_t>(is_tmds_dig_mode(out.digMode) ? out.digMode : kDigModeDviTmds);
		saved->pixelClockKhz = pixelClockKhz;
		saved->hdmiControlValid = (hdmiCtl != 0xffffffffu);
		saved->hdmiControl = saved->hdmiControlValid ? hdmiCtl : 0u;
		saved->isYCbCr420 = (optcFmt != 0xffffffffu) && ((optcFmt & 3u) == 2u);
		if (saved->hdmiControlValid && (hdmiCtl & (1u << 24)) != 0u) {
			const uint32_t dc = (hdmiCtl >> 28) & 3u;
			if (dc == 1u || dc == 2u) saved->deepColorRatio = static_cast<uint8_t>(dc);
		}
		saved->valid = true;
	}

	// 1. Disable DIG FIFO, DIG FE, BE-to-FE route, SYMCLK FE, and stream mapper.
	const bool fifoOff = detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, 1u, 0u);
	const bool feDis   = detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FeEnCntl + db, 1u, 0u);
	const bool clkDis  = detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + db, 0x10u, 0u);
	const bool beDisc  = detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0BeCntl + be, 1u << (8u + out.dig), 0u);
	const bool symOff  = detail::update_reg(hw, 1u, rdna4modeset::kSeg1SymClkAClkEn + out.dig, 0x710u, 0u);
	const bool mapClr  = detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0StreamMap + out.dig, 7u, 0u);
	res.streamBlanked = fifoOff && feDis && clkDis && beDisc && symOff && mapClr;
	if (res.streamBlanked) {
		hw.delayUs(hw.cookie, kBlankSettleUs);
	}

	// 2. Disable HDMI TMDS PHY via DMUB DIG1_TRANSMITTER_CONTROL (connObjId=0x0C, mode=2, lanes=4).
	DmubCmd xmitCmd {};
	if (build_phy_control_cmd(&xmitCmd, out, 2u, 0u, 4u, 0u, 0u, 0u)) {
		if (hw.dmubSubmit) {
			res.phyDisabled = hw.dmubSubmit(hw.cookie, xmitCmd.dw);
		} else if (hw.phyControl) {
			res.phyDisabled = hw.phyControl(hw.cookie, 2u, 0u, 4u, 0u, 0u);
		}
	}
	return res;
}

// TMDS character clock of the saved link: deep color and 4:2:0 make it differ from the pixel clock.
inline uint32_t hdmi_saved_tmds_khz(const HdmiSavedState &saved) {
	const uint8_t bpc = (saved.deepColorRatio == 2u) ? 12u : ((saved.deepColorRatio == 1u) ? 10u : 8u);
	return rdna4hdmi420::tmds_char_rate_khz(saved.pixelClockKhz, bpc, saved.isYCbCr420);
}

// Above 340 MHz TMDS the sink needs SCDC TMDS_Config, and it clears that once the TMDS clock has
// been absent for more than 100 ms. hdmiTmdsWake() does not write SCDC; the full modeset does.
inline bool hdmi_wake_requires_full_retrain(const HdmiSavedState &saved) {
	return saved.valid && hdmi_saved_tmds_khz(saved) > rdna4hdmi420::kHdmi14TmdsMaxKhz;
}

struct HdmiWakeResult {
	bool ok { false };
	bool pixelClockSet { false };
	bool encoderSetup { false };
	bool phyEnabled { false };
	bool streamUnblanked { false };
	bool underflowFree { false };
	bool refusedFrl { false };
};

// Wake an HDMI TMDS output: reprogram pixel clock (SET_PIXEL_CLOCK), encoder
// (DIGX_ENCODER_CONTROL), and PHY transmitter (DIG1_TRANSMITTER_CONTROL) via DMUB,
// reconnect and unblank DIG FE/BE/FIFO, and verify zero OPTC underflows.
inline HdmiWakeResult hdmiTmdsWake(const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out,
                                   const HdmiSavedState &saved) {
	HdmiWakeResult res {};
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || !hw.dmubSubmit ||
	    !out.found || out.otg >= 4u || out.dig >= 4u || !saved.valid) {
		return res;
	}
	const uint32_t ob = out.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + ob);
	const OutputKind kind = classify_output(out, otgCtrl, saved.pixelClockKhz);
	if (kind == OutputKind::HdmiFrl) {
		res.refusedFrl = true;
		return res;
	}
	if (kind != OutputKind::HdmiTmds || saved.pixelClockKhz == 0u) {
		return res;
	}

	const uint32_t link = (out.link < 4u) ? out.link : out.dig;
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t be = link * rdna4modeset::kSeg2DigStride;
	const uint8_t phyId = static_cast<uint8_t>(link);
	const uint8_t pllId = pll_id_for_index(saved.pllIdx);
	const uint8_t encObjId = encoder_obj_id_for_phy(phyId);
	const uint8_t encMode = tmds_encoder_mode(saved.digMode);
	const uint8_t miscInfo = saved.isYCbCr420 ? 0x04u : 0u; // PIXEL_CLOCK_V7_MISC_YUV420_MODE
	const uint8_t dcRatio = (saved.deepColorRatio <= 2u) ? saved.deepColorRatio : 0u;
	const uint32_t tmdsKhz = hdmi_saved_tmds_khz(saved);
	if (tmdsKhz == 0u || tmdsKhz > kHdmiTmdsMaxPixelClockKhz) return res;

	// 1. DMUB SET_PIXEL_CLOCK
	DmubCmd pclkCmd {};
	build_dmub_set_pixel_clock(&pclkCmd, tmdsKhz, pllId, encObjId,
	                           encMode, miscInfo,
	                           static_cast<uint8_t>(out.otg), dcRatio);
	if (!hw.dmubSubmit(hw.cookie, pclkCmd.dw)) return res;
	res.pixelClockSet = true;

	// 2. DMUB DIGX_ENCODER_CONTROL (ATOM_ENCODER_CMD_STREAM_SETUP)
	DmubCmd encCmd {};
	build_dmub_encoder_control(&encCmd, static_cast<uint8_t>(out.dig), kAtomEncStreamSetup,
	                           encMode, 4u,
	                           tmdsKhz, dcRatio, 0u);
	if (!hw.dmubSubmit(hw.cookie, encCmd.dw)) return res;
	res.encoderSetup = true;

	// 3. DMUB DIG1_TRANSMITTER_CONTROL (ENABLE, connObjId=0x0C, mode=encMode, lanes=4)
	rdna4aux::ActiveOutput wakeOut = out;
	wakeOut.digMode = encMode;
	DmubCmd xmitCmd {};
	if (!build_phy_control_cmd(&xmitCmd, wakeOut, 1u, 0u, 4u, 0u, 0u, tmdsKhz) ||
	    !hw.dmubSubmit(hw.cookie, xmitCmd.dw)) {
		return res;
	}
	res.phyEnabled = true;

	// 4. Re-enable SYMCLK FE, DIG FE, HDMI control, BE-to-FE route, stream mapper, and FIFO.
	const uint32_t feMode = encMode;
	bool unblankOk = true;
	unblankOk &= detail::update_reg(hw, 1u, rdna4modeset::kSeg1SymClkAClkEn + out.dig,
	                                0x710u, ((link & 7u) << 8) | 0x10u);
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FeCntl + db,
	                                0x177u, (out.otg & 7u) | ((out.otg & 7u) << 4) | 0x100u);
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0ClockPattern + db, 0x3ffu, 0x1fu);
	if (saved.hdmiControlValid) {
		unblankOk &= hw.wrSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0HdmiControl + db, saved.hdmiControl);
	} else {
		unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0HdmiControl + db, 0x7000u, 0u);
	}
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0BeCntl + be,
	                                1u << (8u + out.dig), 1u << (8u + out.dig));
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + db,
	                                0x17u, (feMode & 7u) | 0x10u);
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FeEnCntl + db, 1u, 1u);
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0StreamMap + out.dig, 7u, link & 7u);
	// Clear ENABLE[0], RESET[1], READ_START_LEVEL[6:2] (0x7c); set PIX_PER_CYCLE[9:8] (1 for YCbCr420, 0 for RGB444).
	const uint32_t fifoPixPerCycle = saved.isYCbCr420 ? (1u << 8) : 0u;
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, 0x37fu, (7u << 2) | fifoPixPerCycle);

	// FIFO reset handshake (poll RESET_DONE bit 20 when SYMCLK_ON bit 11 is active).
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, 2u, 2u);
	const uint32_t feClk = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + db);
	const bool symOn = (feClk != 0xffffffffu) && ((feClk & (1u << 11)) != 0u);
	if (symOn) {
		bool resetSeen = false;
		for (uint32_t i = 0u; i < kHdmiFifoResetPolls; ++i) {
			const uint32_t fc = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db);
			if (fc == 0xffffffffu) break;
			if ((fc & (1u << 20)) != 0u) { resetSeen = true; break; }
			hw.delayUs(hw.cookie, 10u);
		}
		unblankOk &= resetSeen;
	} else {
		hw.delayUs(hw.cookie, 10u);
	}
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, 2u, 0u);
	if (symOn) {
		bool clearSeen = false;
		for (uint32_t i = 0u; i < kHdmiFifoResetPolls; ++i) {
			const uint32_t fc = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db);
			if (fc == 0xffffffffu) break;
			if ((fc & (1u << 20)) == 0u) { clearSeen = true; break; }
			hw.delayUs(hw.cookie, 10u);
		}
		unblankOk &= clearSeen;
	} else {
		hw.delayUs(hw.cookie, 10u);
	}
	unblankOk &= detail::update_reg(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db, 1u, 1u);
	if (!unblankOk) return res;
	res.streamUnblanked = true;

	hw.delayUs(hw.cookie, kWakeSettleUs);
	res.underflowFree = detail::verify_optc_no_underflow(hw, out.otg);
	res.ok = res.pixelClockSet && res.encoderSetup && res.phyEnabled &&
	         res.streamUnblanked && res.underflowFree;
	return res;
}

// ---- Secondary multi-OTG (OTG1..3) DPMS admission policy ----
enum class SecondaryDpmsAction : uint32_t {
	Refuse = 0u,
	NoOp   = 1u,
	Off    = 2u,
	Wake   = 3u,
};

struct SecondaryDpmsPlan {
	SecondaryDpmsAction action { SecondaryDpmsAction::Refuse };
	const char *reason { "refused" };
};

// Pure fail-closed admission check for GarnetDisplayNub::op_power().
// Never admits the active primary OTG, disables hardware action under garnet-dpms=0,
// and requires an active HELD/pinned secondary plane.
inline SecondaryDpmsPlan plan_secondary_dpms(bool dpmsAllowed, uint32_t otg, bool snapValid,
                                             bool devOk, bool held, bool pinned,
                                             bool wantOn, bool currentlyOff,
                                             uint32_t primaryOtg = 0u) {
	if (!dpmsAllowed) return { SecondaryDpmsAction::Refuse, "garnet-dpms=0" };
	if (!snapValid) return { SecondaryDpmsAction::Refuse, "no-snapshot" };
	if (otg >= 4u || otg == primaryOtg) return { SecondaryDpmsAction::Refuse, "invalid-or-primary-otg" };
	if (!devOk || !held || !pinned) return { SecondaryDpmsAction::Refuse, "plane-not-held" };
	if (wantOn && !currentlyOff) return { SecondaryDpmsAction::NoOp, "already-on" };
	if (!wantOn && currentlyOff) return { SecondaryDpmsAction::NoOp, "already-off" };
	return wantOn ? SecondaryDpmsPlan { SecondaryDpmsAction::Wake, "wake" }
	              : SecondaryDpmsPlan { SecondaryDpmsAction::Off, "off" };
}

// Parameterized admission check for automatic secondary HDMI TMDS DPMS off/on.
// Refuses unproven HDMI 2.1 FRL (>600 MHz) and never admits the active primary OTG.
inline SecondaryDpmsPlan plan_hdmi_auto_dpms(bool dpmsAllowed,
                                             const rdna4aux::ActiveOutput &out,
                                             uint32_t otgControlReg,
                                             uint32_t pixelClockKhz,
                                             bool held,
                                             bool pinned,
                                             bool wantOn,
                                             bool currentlyOff,
                                             uint32_t primaryOtg = 0u) {
	const OutputKind kind = classify_output(out, otgControlReg, pixelClockKhz);
	if (kind == OutputKind::HdmiFrl) {
		return { SecondaryDpmsAction::Refuse, "hdmi-frl-unproven" };
	}
	if (kind != OutputKind::HdmiTmds || pixelClockKhz == 0u ||
	    pixelClockKhz > kHdmiTmdsMaxPixelClockKhz) {
		return { SecondaryDpmsAction::Refuse, "not-hdmi-tmds" };
	}
	return plan_secondary_dpms(dpmsAllowed, out.otg, /*snapValid=*/true, /*devOk=*/true,
	                           held, pinned, wantOn, currentlyOff, primaryOtg);
}

}  // namespace rdna4dpms
