// dcn_hdmi_modeset_pure.h: DCN 4.01 HDMI 2.0 TMDS (including >340 MHz SCDC
// scrambling + 1/40 clock ratio) and HDMI 2.1 FRL (3x3..4x12 Gbps) mode/rate
// selector, CTA-861 AVI & HDR10 Static Metadata InfoFrame packers, FRL link
// training state machine, and runtime refresh-rate transition with rollback.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "amd/garnet_latch_pure.h"
#include "dcn41_dpms_pure.h"
#include "dcn41_hazard_pure.h"
#include "dcn41_hdmi_auto_pure.h"
#include "dcn41_hdmi_frl_pure.h"
#include "dcn_hdmi_y420_pure.h"
#include "dcn41_modeset.h"
#include "dcn41_modeset_wait_pure.h"
#include "edid_modes_pure.h"

namespace rdna4hdmi {

// ---- HDMI TMDS / FRL / SCDC constants ----
constexpr uint32_t kHdmiTmdsScrambleThreshKhz = 340000u; // HDMI 2.0 scrambling threshold
constexpr uint32_t kHdmiTmdsMaxCharRateKhz    = 600000u; // HDMI 2.0 TMDS DIO ceiling
constexpr uint32_t kDviMaxPixelClockKhz       = 165000u; // Single-link DVI baseline
constexpr uint32_t kMaxOtgPollIters           = 5000u;   // 50 ms at 10 us/step
constexpr uint32_t kMaxFifoPollIters          = 2000u;   // 20 ms at 10 us/step
constexpr uint32_t kMaxFrlReadyPolls          = 300u;    // 1500 ms at 5 ms/step (HDMI 2.1a LTS:2)
constexpr uint32_t kFrlReadyNackStepUs        = 10000u;  // 10 ms settle backoff on transient FLT_READY NACK
constexpr uint32_t kFrlReadyNackMaxBudgetUs   = 1500000u; // 1500 ms bounded NACK recovery budget in FLT_READY poll
constexpr uint32_t kFrlReadyTotalMaxBudgetUs  = 2000000u; // 2000 ms hard wall-clock cap across FLT_READY poll + NACKs
constexpr uint32_t kMaxFrlTrainSteps          = 64u;     // Bounded LTS:3 training pattern exchanges
constexpr uint32_t kMaxFrlUpdatePolls         = 200u;    // 200 ms per LTS:3 FLT_UPDATE step (T_FLT)
constexpr uint32_t kMaxFrlStartPolls          = 200u;    // 200 ms LTS:P FRL_START poll
constexpr uint64_t kMaxFrlTrainBudgetUs       = 2000000ULL; // 2 s hard cap across all LTS:3 retries
constexpr uint32_t kFrlPostXmitDisableSettleUs = 50000u; // 50 ms sink RX settle after TMDS/FRL xmit disable
constexpr uint32_t kFrlScdcMaxRetries         = 24u;     // Bounded transient SCDC I2C retries (~115 ms window)
constexpr uint32_t kFrlScdcRetryBackoffUs     = 5000u;   // 5 ms backoff between transient SCDC retries
constexpr uint32_t kFrlPollStepUs             = 5000u;   // 5 ms gentle SCDC poll interval (avoids 1 kHz MCU NACKs)
constexpr uint32_t kFrlPollNackBackoffUs      = 5000u;   // 5 ms backoff on transient NACK inside poll loops
constexpr uint32_t kFrlPollNackMaxBudgetUs    = 400000u; // 400 ms bounded NACK recovery budget in poll loops
constexpr uint32_t kFrlPostClearSettleUs      = 10000u;  // 10 ms sink settle after clearing FLT_UPDATE
constexpr uint32_t kFrlFallbackSettleMs       = 40u;     // Minimum sink settle before post-FRL fallback modeset
constexpr uint32_t kFrlFallbackReadyBudgetMs  = 1000u;   // Bounded SCDC 0x01 readiness wait before fallback
constexpr uint32_t kFrlFallbackReadyStepMs    = 20u;     // Poll step while waiting for sink SCDC recovery
constexpr uint32_t kSeg2OdmMemPwrCtrl2Hazard  = rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2;

// Default-ON boot-arg latch helpers for garnet-hdmi-frl (garnet-hdmi-frl=0 disables FRL).
using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

inline bool hdmi_frl_boot_enabled(bool present, uint32_t value) { return !present || value != 0u; }
inline uint32_t hdmi_frl_latch_value(bool present, uint32_t value) {
	return hdmi_frl_boot_enabled(present, value) ? kLatchOn : kLatchOff;
}
inline bool hdmi_frl_latch_is_on(uint32_t latch) { return latch == kLatchOn; }

// Default-ON boot-arg latch helpers for garnet-hdmi-y420 (garnet-hdmi-y420=0 disables YCbCr 4:2:0).
inline bool hdmi_y420_boot_enabled(bool present, uint32_t value) {
	return rdna4hdmi420::boot_arg_enabled(present, value);
}
inline uint32_t hdmi_y420_latch_value(bool present, uint32_t value) {
	return hdmi_y420_boot_enabled(present, value) ? kLatchOn : kLatchOff;
}
inline bool hdmi_y420_latch_is_on(uint32_t latch) { return latch == kLatchOn; }

// Opt-in diagnostic boot-arg resolver for HDMI 2.1 DSC 1.2a:
//   - garnet-hdmi-dsc-bpp=<bpp_x16> (e.g. 192 = 12.0 bpp, 128 = 8.0 bpp) forces a
//     validated DSC BPP target (fails closed to auto if outside the VESA PPS table).
//   - garnet-hdmi-force-dsc=1 forces DSC using the default {15,12,10,8} bpp quality ladder.
//   - Default (neither present) returns 0 (automatic: uncompressed first, DSC when required).
inline uint16_t hdmi_dsc_forced_bpp_override(bool forceDscPresent, uint32_t forceDscVal,
                                             bool bppArgPresent, uint32_t bppArgVal) {
	if (bppArgPresent && bppArgVal > 0u && bppArgVal <= 1024u &&
	    rdna4modeset::dscBppTableIndex(bppArgVal) >= 0) {
		return static_cast<uint16_t>(bppArgVal);
	}
	if (forceDscPresent && forceDscVal != 0u) {
		return rdna4hdmifrl::kHdmiDscForceAutoBpp;
	}
	return 0u;
}

// ---- Verified DCN 4.01 DIO HDMI register offsets (BASE_IDX 2, stride 0x124) ----
// All fall inside dcn41_allow_ranges.h VPG0..DP3 (abs 0x5528..0x59af).
constexpr uint32_t kSeg2Dig0HdmiControl     = 0x209eu; // DIG0_HDMI_CONTROL
constexpr uint32_t kSeg2Dig0HdmiStatus      = 0x209fu; // DIG0_HDMI_STATUS
constexpr uint32_t kSeg2Dig0HdmiVbiPktCtrl  = 0x20a2u; // DIG0_HDMI_VBI_PACKET_CONTROL
constexpr uint32_t kSeg2Dig0HdmiInfoCtrl0   = 0x20a3u; // DIG0_HDMI_INFOFRAME_CONTROL0
constexpr uint32_t kSeg2Dig0HdmiInfoCtrl1   = 0x20a4u; // DIG0_HDMI_INFOFRAME_CONTROL1
constexpr uint32_t kSeg2Dig0HdmiGenPktCtrl0 = 0x20a5u; // DIG0_HDMI_GENERIC_PACKET_CONTROL0 (slots 0..3)
constexpr uint32_t kSeg2Dig0HdmiGenPktCtrl1 = 0x20a6u; // DIG0_HDMI_GENERIC_PACKET_CONTROL1 (lines 0..1)
constexpr uint32_t kSeg2Dig0HdmiGenPktCtrl2 = 0x20a7u; // DIG0_HDMI_GENERIC_PACKET_CONTROL2 (lines 2..3)
constexpr uint32_t kSeg2Dig0HdmiGc          = 0x20b0u; // DIG0_HDMI_GC (AVMUTE[0])
constexpr uint32_t kSeg2Dig0HdmiDbCtrl      = 0x20b9u; // DIG0_HDMI_DB_CONTROL

// DIG_HDMI_CONTROL field bits (verified against DCN 4.01 dcn_4_1_0_sh_mask.h)
constexpr uint32_t kHdmiCtrlKeepoutModeBit  = (1u << 0);   // HDMI_KEEPOUT_MODE
constexpr uint32_t kHdmiCtrlScrambleEnBit   = (1u << 1);   // HDMI_DATA_SCRAMBLE_EN
constexpr uint32_t kHdmiCtrlClkRatio40Bit   = (1u << 2);   // HDMI_CLOCK_CHANNEL_RATE (1/40)
constexpr uint32_t kHdmiCtrlNoExtraNullBit  = (1u << 3);   // HDMI_NO_EXTRA_NULL_PACKET_FILLED
constexpr uint32_t kHdmiCtrlPacketGenV1     = (1u << 4);   // HDMI_PACKET_GEN_VERSION
constexpr uint32_t kHdmiCtrlPixelEncMask    = 0x00001000u; // [12]
constexpr uint32_t kHdmiCtrlColorFmtMask    = 0x00006000u; // [14:13]
constexpr uint32_t kHdmiCtrlUnscrambledMask = 0x003F0000u; // HDMI_UNSCRAMBLED_CONTROL_LINE_NUM [21:16]
constexpr uint32_t kHdmiCtrlDeepColorEnBit  = (1u << 24);  // HDMI_DEEP_COLOR_ENABLE
constexpr uint32_t kHdmiCtrlDeepColorShift  = 28u;         // HDMI_DEEP_COLOR_DEPTH [29:28]
constexpr uint32_t kHdmiCtrlDeepColorMask   = 0x30000000u;

// DIG_HDMI_VBI_PACKET_CONTROL field bits (DCN 4.01)
constexpr uint32_t kHdmiVbiNullSendBit      = (1u << 0);   // HDMI_NULL_SEND
constexpr uint32_t kHdmiVbiGcSendBit        = (1u << 4);   // HDMI_GC_SEND
constexpr uint32_t kHdmiVbiGcContBit        = (1u << 5);   // HDMI_GC_CONT
constexpr uint32_t kHdmiVbiAcpSendBit       = (1u << 12);  // HDMI_ACP_SEND

// DIG_HDMI_GC bits
constexpr uint32_t kHdmiGcAvMuteBit         = (1u << 0);

// DIG_HDMI_GENERIC_PACKET_CONTROL0 bits (VPG slot 0 = AVI, slot 1 = HF-VSIF, slot 3 = HDR SMD)
constexpr uint32_t kHdmiGen0SendBit         = (1u << 0);
constexpr uint32_t kHdmiGen0ContBit         = (1u << 1);
constexpr uint32_t kHdmiGen1SendBit         = (1u << 4);
constexpr uint32_t kHdmiGen1ContBit         = (1u << 5);
constexpr uint32_t kHdmiGen3SendBit         = (1u << 12);
constexpr uint32_t kHdmiGen3ContBit         = (1u << 13);
constexpr uint32_t kVpgSlotAvi              = 0u;
constexpr uint32_t kVpgSlotHfVsif           = 1u;
constexpr uint32_t kVpgSlotHdrSmd           = 3u;

// ---- SCDC I2C (slave 0x54) register addresses & bitfields (HDMI 2.0 / 2.1a) ----
constexpr uint8_t  kScdcSinkVersion         = 0x01u;
constexpr uint8_t  kScdcSourceVersion       = 0x02u;
constexpr uint8_t  kScdcUpdateFlags0        = 0x10u;
constexpr uint8_t  kScdcTmdsConfig          = 0x20u;
constexpr uint8_t  kScdcConfig0             = 0x30u;
constexpr uint8_t  kScdcConfig1             = 0x31u;
constexpr uint8_t  kScdcStatusFlags0        = 0x40u;
constexpr uint8_t  kScdcStatusFlags1        = 0x41u;
constexpr uint8_t  kScdcStatusFlags2        = 0x42u;

constexpr uint8_t  kScdcTmdsScrambleEn      = 0x01u;
constexpr uint8_t  kScdcTmdsBitClkRatio40   = 0x02u;
constexpr uint8_t  kScdcUpdFrlStart         = 0x10u; // bit 4
constexpr uint8_t  kScdcUpdFltUpdate        = 0x20u; // bit 5
constexpr uint8_t  kScdcStatFltReady        = 0x40u; // bit 6
constexpr uint8_t  kScdcLtpPass             = 0x00u;
constexpr uint8_t  kScdcLtpFfeChange        = 0x0Eu;
constexpr uint8_t  kScdcLtpRateDrop         = 0x0Fu;

// ---- HDMI 2.0 TMDS & HDMI 2.1 FRL rate definitions ----

enum class HdmiTransport : uint8_t {
	None     = 0u,
	DviTmds  = 1u,
	HdmiTmds = 2u,
	HdmiFrl  = 3u,
};

enum class HdmiPixelEncoding : uint8_t {
	Rgb444   = 0u,
	YCbCr422 = 1u,
	YCbCr444 = 2u,
	YCbCr420 = 3u,
};

enum class FrlRate : uint8_t {
	None  = 0u,
	R3x3  = 1u, // 3 lanes x  3 Gbps =  9 Gbps
	R3x6  = 2u, // 3 lanes x  6 Gbps = 18 Gbps
	R4x6  = 3u, // 4 lanes x  6 Gbps = 24 Gbps
	R4x8  = 4u, // 4 lanes x  8 Gbps = 32 Gbps
	R4x10 = 5u, // 4 lanes x 10 Gbps = 40 Gbps
	R4x12 = 6u, // 4 lanes x 12 Gbps = 48 Gbps
};

struct FrlRateSpec {
	FrlRate rate;
	uint8_t lanes;
	uint8_t laneGbps;
	uint64_t rawKbps;
	uint64_t effectivePayloadKbps; // 16b/18b channel coding * 97% FRL RS-FEC/superblock efficiency
};

inline FrlRateSpec frl_rate_spec(FrlRate r) {
	// Effective payload = rawKbps * 16 / 18 * 97 / 100 = rawKbps * 1552 / 1800 (pure integer).
	auto makeSpec = [](FrlRate rate, uint8_t lanes, uint8_t gbps) -> FrlRateSpec {
		const uint64_t raw = static_cast<uint64_t>(lanes) * static_cast<uint64_t>(gbps) * 1000000ULL;
		const uint64_t eff = (raw * 16ULL * 97ULL) / (18ULL * 100ULL);
		return { rate, lanes, gbps, raw, eff };
	};
	switch (r) {
		case FrlRate::R3x3:  return makeSpec(FrlRate::R3x3,  3u,  3u);
		case FrlRate::R3x6:  return makeSpec(FrlRate::R3x6,  3u,  6u);
		case FrlRate::R4x6:  return makeSpec(FrlRate::R4x6,  4u,  6u);
		case FrlRate::R4x8:  return makeSpec(FrlRate::R4x8,  4u,  8u);
		case FrlRate::R4x10: return makeSpec(FrlRate::R4x10, 4u, 10u);
		case FrlRate::R4x12: return makeSpec(FrlRate::R4x12, 4u, 12u);
		case FrlRate::None:  break;
	}
	return { FrlRate::None, 0u, 0u, 0ULL, 0ULL };
}

inline uint8_t frl_rate_code(FrlRate r) { return static_cast<uint8_t>(r); }

inline FrlRate frl_rate_from_code(uint8_t code) {
	if (code >= 1u && code <= 6u) return static_cast<FrlRate>(code);
	return FrlRate::None;
}

inline FrlRate next_lower_frl_rate(FrlRate r) {
	const uint8_t c = frl_rate_code(r);
	return (c > 1u && c <= 6u) ? static_cast<FrlRate>(c - 1u) : FrlRate::None;
}

inline const char *frl_rate_name(FrlRate r) {
	switch (r) {
		case FrlRate::None:  return "none";
		case FrlRate::R3x3:  return "3x3G";
		case FrlRate::R3x6:  return "3x6G";
		case FrlRate::R4x6:  return "4x6G";
		case FrlRate::R4x8:  return "4x8G";
		case FrlRate::R4x10: return "4x10G";
		case FrlRate::R4x12: return "4x12G";
	}
	return "unknown";
}

// ---- Pure-integer HDMI mode/rate selector ----

enum class HdmiPlanStatus : uint32_t {
	Ok = 0u,
	InvalidArgs,
	InvalidTiming,
	ScdcRequiredMissing,
	FrlDisabled,
	FrlNotSupportedBySink,
	ExceedsLinkBandwidth,
};

struct HdmiModePlan {
	HdmiPlanStatus status { HdmiPlanStatus::InvalidArgs };
	HdmiTransport transport { HdmiTransport::None };
	HdmiPixelEncoding pixelEncoding { HdmiPixelEncoding::Rgb444 };
	FrlRate frlRate { FrlRate::None };
	FrlRate minFrlRate { FrlRate::None }; // Lowest FRL rate that still carries this mode
	uint32_t pixelClockKhz { 0u };
	uint32_t tmdsCharRateKhz { 0u };
	uint64_t requiredVideoKbps { 0ULL };
	uint8_t bpc { 8u };
	bool scrambling { false };
	bool clockRatio1to40 { false };
	uint8_t scdcTmdsConfig { 0u }; // SCDC 0x20 value
	bool useDsc { false };
	uint16_t dscBppX16 { 0u };
	uint8_t dscSlicesH { 0u };
	uint32_t dscSliceHeight { 0u };
	bool dscDualEngine { false };
	struct dcn41_frl_tb_params tbParams {};
	bool hdr10 { false };
	bool enableAllm { false };         // True on uncompressed HDMI modes when sink HF-VSDB advertises ALLM=1 and policy allows HF-VSIF ALLM_Mode=1
	uint8_t deepColorRatioCode { 0u }; // DMUB SET_PIXEL_CLOCK deep color ratio (0=8bpc, 1=10bpc, 2=12bpc)
	const rdna4modeset::ModeGeometry *geom { nullptr }; // Optional runtime HUBP/DPP/DSCL/DET resize or global-sync plan
	bool detachedPlane { false }; // True when caller detached HUBP/DPP before link switch and will verify underflow after re-attach
};

inline uint8_t hdmi_deep_color_code(uint8_t bpc) {
	if (bpc == 10u) return 1u;
	if (bpc == 12u) return 2u;
	return 0u;
}

inline uint8_t decode_hdmi_control_bpc(uint32_t hdmiCtrl) {
	if (hdmiCtrl == 0xFFFFFFFFu || (hdmiCtrl & kHdmiCtrlDeepColorEnBit) == 0u) return 8u;
	switch ((hdmiCtrl & kHdmiCtrlDeepColorMask) >> kHdmiCtrlDeepColorShift) {
		case 1u: return 10u;
		case 2u: return 12u;
		case 3u: return 16u;
		default: return 8u;
	}
}

inline uint32_t hdmi_tmds_char_rate_khz(uint32_t pixelClockKhz, uint8_t bpc) {
	return static_cast<uint32_t>((static_cast<uint64_t>(pixelClockKhz) * static_cast<uint64_t>(bpc) + 7ULL) / 8ULL);
}

inline uint64_t hdmi_required_video_kbps(uint32_t pixelClockKhz, uint8_t bpc, uint16_t dscBppX16 = 0u) {
	if (dscBppX16 != 0u) {
		return (static_cast<uint64_t>(pixelClockKhz) * static_cast<uint64_t>(dscBppX16) + 15ULL) / 16ULL;
	}
	return static_cast<uint64_t>(pixelClockKhz) * static_cast<uint64_t>(bpc) * 3ULL;
}

// Select optimal HDMI 2.0 TMDS or HDMI 2.1 FRL link parameters for a target timing.
// Pure integer arithmetic: handles 60/120/144/240 Hz, 8/10/12 bpc, SDR & HDR10,
// SCDC scrambling (>340 MHz TMDS), and FRL 3x3..4x12 Gbps (plus optional DSC BPP).
inline HdmiModePlan plan_hdmi_mode(const rdna4edidmodes::DetailedTiming &timing,
                                   const rdna4hdmiauto::HdmiSinkCaps &caps,
                                   const rdna4hdmiauto::ScdcProbe &scdc,
                                   uint8_t bpc,
                                   bool hdr10,
                                   bool allowFrl,
                                   uint16_t dscBppX16 = 0u,
                                   bool allowDualDsc = false,
                                   uint32_t singlePipeMaxClkKhz = 0u,
                                   bool allowAllm = true,
                                   bool allowY420 = true) {
	HdmiModePlan p {};
	if (!caps.valid || (bpc != 8u && bpc != 10u && bpc != 12u)) {
		p.status = HdmiPlanStatus::InvalidArgs;
		return p;
	}
	if (timing.interlaced || !timing.width || !timing.height || !timing.hBlank || !timing.vBlank ||
	    !timing.pixelClockHz || timing.hSyncOffset + timing.hSyncWidth > timing.hBlank ||
	    timing.vSyncOffset + timing.vSyncWidth > timing.vBlank) {
		p.status = HdmiPlanStatus::InvalidTiming;
		return p;
	}
	if (hdr10 && bpc < 10u) {
		p.status = HdmiPlanStatus::InvalidArgs;
		return p;
	}

	const uint32_t pclkKhz = static_cast<uint32_t>((timing.pixelClockHz + 500ULL) / 1000ULL);
	const uint32_t tmdsKhz = hdmi_tmds_char_rate_khz(pclkKhz, bpc);
	const bool hasHfBlock = caps.hasHfVsdb || caps.hasHfScdb;
	const bool scdcReady = hasHfBlock && caps.scdcPresent &&
	                       scdc.attempted && scdc.readable && scdc.sinkVersion >= 1u;
	// Passive DP++ adapters are TMDS-only bridges: never attempt HDMI 2.1 FRL or DSC over DP++.
	const bool effAllowFrl = allowFrl && !caps.passiveDpPlus;
	uint32_t sinkMaxTmds = caps.maxTmdsClockKhz
	                           ? caps.maxTmdsClockKhz
	                           : (caps.isHdmi ? kHdmiTmdsScrambleThreshKhz : kDviMaxPixelClockKhz);
	if (caps.passiveDpPlus && caps.dpDualModeMaxTmdsKhz > 0u &&
	    sinkMaxTmds > caps.dpDualModeMaxTmdsKhz) {
		sinkMaxTmds = caps.dpDualModeMaxTmdsKhz;
	}
	const rdna4hdmi420::TimingY420Support y420Sup =
	    caps.isHdmi ? rdna4hdmi420::classify_timing_y420(timing, caps.y420)
	                : rdna4hdmi420::TimingY420Support::None;

	p.pixelClockKhz = pclkKhz;
	p.tmdsCharRateKhz = tmdsKhz;
	p.bpc = bpc;
	p.hdr10 = hdr10;
	p.deepColorRatioCode = hdmi_deep_color_code(bpc);
	p.useDsc = (dscBppX16 != 0u);
	// Omit HF-VSIF on compressed FRL DSC streams: sinks decoding 6-packet CVTEM EMP + DSC
	// (e.g. Dual-DSC 4K160) can corrupt all slice rows when HF-VSIF ALLM is also active,
	// whereas AVI ITC=1 stays enabled on every HDMI mode and HF-VSIF remains active on
	// uncompressed HDMI TMDS / FRL streams.
	p.enableAllm = caps.isHdmi && caps.allmSupported && allowAllm && !p.useDsc;
	p.dscBppX16 = (dscBppX16 == rdna4hdmifrl::kHdmiDscForceAutoBpp) ? 0u : dscBppX16;
	p.requiredVideoKbps = hdmi_required_video_kbps(pclkKhz, bpc, p.dscBppX16);

	bool sawRgbScdcMissing = false;

	// 1. Try RGB 4:4:4 TMDS path when uncompressed, not Y420-only, and within sink/HDMI 2.0 ceiling.
	if (!p.useDsc && y420Sup != rdna4hdmi420::TimingY420Support::Y420Only &&
	    tmdsKhz <= kHdmiTmdsMaxCharRateKhz && tmdsKhz <= sinkMaxTmds) {
		if (tmdsKhz > kHdmiTmdsScrambleThreshKhz) {
			if (!scdcReady) {
				sawRgbScdcMissing = true;
			} else {
				p.transport = HdmiTransport::HdmiTmds;
				p.pixelEncoding = HdmiPixelEncoding::Rgb444;
				p.scrambling = true;
				p.clockRatio1to40 = true;
				p.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
				p.status = HdmiPlanStatus::Ok;
				return p;
			}
		} else {
			p.transport = caps.isHdmi ? HdmiTransport::HdmiTmds : HdmiTransport::DviTmds;
			p.pixelEncoding = HdmiPixelEncoding::Rgb444;
			p.scrambling = false;
			p.clockRatio1to40 = false;
			p.scdcTmdsConfig = 0u;
			p.status = HdmiPlanStatus::Ok;
			return p;
		}
	}

	// 2. Try HDMI 2.1 FRL RGB 4:4:4 (uncompressed then DSC) before subsampling to YCbCr 4:2:0,
	//    unless this timing is strictly Y420-only or the port is passive DP++.
	const bool canTryFrl = (y420Sup != rdna4hdmi420::TimingY420Support::Y420Only) &&
	                       effAllowFrl && caps.isHdmi && hasHfBlock &&
	                       caps.maxFrlRateCode != 0u && scdcReady;
	if (canTryFrl) {
		const uint8_t sinkMaxCode = (caps.maxFrlRateCode <= 6u) ? caps.maxFrlRateCode : 6u;
		if (!p.useDsc) {
			for (uint8_t code = 1u; code <= sinkMaxCode; ++code) {
				const FrlRate cand = frl_rate_from_code(code);
				const FrlRateSpec spec = frl_rate_spec(cand);
				if (p.requiredVideoKbps > spec.effectivePayloadKbps) continue;

				struct dcn41_frl_tb_input tbin {};
				tbin.frl_rate_code = code;
				tbin.pixel_clock_khz = pclkKhz;
				tbin.h_active = timing.width;
				tbin.h_blank = timing.hBlank;
				tbin.bpc = bpc;
				tbin.pixel_encoding = DCN41_FRL_ENC_RGB444;
				tbin.compressed = 0u;
				tbin.audio_sample_hz = 48000u;
				tbin.audio_channels = 2u;

				struct dcn41_frl_tb_params tb {};
				if (dcn41_hdmi_frl_calc_tb_params(&tbin, &tb) != DCN41_FRL_OK) continue;

				p.transport = HdmiTransport::HdmiFrl;
				p.pixelEncoding = HdmiPixelEncoding::Rgb444;
				p.frlRate = cand;
				p.minFrlRate = cand;
				p.tbParams = tb;
				p.scrambling = false;
				p.clockRatio1to40 = false;
				p.scdcTmdsConfig = 0u;
				p.status = HdmiPlanStatus::Ok;
				return p;
			}
		}

		// 2b. Automatic or explicit HDMI 2.1a DSC 1.2a over FRL when uncompressed exceeds link
		//     bandwidth or caller explicitly requested a compressed BPP target.
		if (caps.dsc12Supported) {
			const rdna4hdmifrl::HdmiFrlDscPlan dscPlan = rdna4hdmifrl::plan_hdmi_frl_and_dsc(
			    timing, caps, bpc, /*allowDsc=*/true, allowDualDsc,
			    /*forcedBppX16=*/dscBppX16, 48000u, 2u, singlePipeMaxClkKhz);
			if (dscPlan.ok) {
				const FrlRate cand = frl_rate_from_code(dscPlan.frlRateCode);
				p.transport = HdmiTransport::HdmiFrl;
				p.pixelEncoding = HdmiPixelEncoding::Rgb444;
				p.frlRate = cand;
				p.minFrlRate = cand;
				p.useDsc = true;
				p.enableAllm = false;
				p.dscBppX16 = dscPlan.dscBppX16;
				p.dscSlicesH = dscPlan.dscSlicesH;
				p.dscSliceHeight = dscPlan.dscSliceHeight;
				p.dscDualEngine = dscPlan.dualDsc;
				p.tbParams = dscPlan.tb;
				p.requiredVideoKbps = hdmi_required_video_kbps(pclkKhz, bpc, dscPlan.dscBppX16);
				p.scrambling = false;
				p.clockRatio1to40 = false;
				p.scdcTmdsConfig = 0u;
				p.status = HdmiPlanStatus::Ok;
				return p;
			}
		} else if (dscBppX16 != 0u && dscBppX16 != rdna4hdmifrl::kHdmiDscForceAutoBpp) {
			// Explicit caller-supplied DSC BPP without HF-VSDB DSC block (legacy callers/tests).
			uint8_t slicesH = 4u;
			if ((timing.width % 4u) != 0u) slicesH = ((timing.width % 2u) == 0u) ? 2u : 1u;
			const uint32_t sliceH = rdna4modeset::chooseDscSliceHeight(timing.height);
			for (uint8_t code = 1u; code <= sinkMaxCode; ++code) {
				const FrlRate cand = frl_rate_from_code(code);
				const FrlRateSpec spec = frl_rate_spec(cand);
				if (p.requiredVideoKbps > spec.effectivePayloadKbps) continue;

				struct dcn41_frl_tb_input tbin {};
				tbin.frl_rate_code = code;
				tbin.pixel_clock_khz = pclkKhz;
				tbin.h_active = timing.width;
				tbin.h_blank = timing.hBlank;
				tbin.bpc = bpc;
				tbin.pixel_encoding = DCN41_FRL_ENC_RGB444;
				tbin.compressed = 1u;
				tbin.dsc_slices_h = slicesH;
				tbin.dsc_slice_width = timing.width / slicesH;
				tbin.dsc_bpp_x16 = dscBppX16;
				tbin.audio_sample_hz = 48000u;
				tbin.audio_channels = 2u;

				struct dcn41_frl_tb_params tb {};
				if (dcn41_hdmi_frl_calc_tb_params(&tbin, &tb) != DCN41_FRL_OK) continue;

				p.transport = HdmiTransport::HdmiFrl;
				p.pixelEncoding = HdmiPixelEncoding::Rgb444;
				p.frlRate = cand;
				p.minFrlRate = cand;
				p.useDsc = true;
				p.enableAllm = false;
				p.dscSlicesH = slicesH;
				p.dscSliceHeight = sliceH;
				p.tbParams = tb;
				p.scrambling = false;
				p.clockRatio1to40 = false;
				p.scdcTmdsConfig = 0u;
				p.status = HdmiPlanStatus::Ok;
				return p;
			}
		}
	}

	// 3. Try HDMI TMDS YCbCr 4:2:0 when uncompressed and sink advertises Y420 for this timing
	//    (Y420-only mode, or RGB exceeded sink/DP++ TMDS ceiling and FRL was unavailable).
	if (!p.useDsc && allowY420 && caps.isHdmi &&
	    y420Sup != rdna4hdmi420::TimingY420Support::None) {
		const rdna4hdmi420::TmdsEncodingPlan enc = rdna4hdmi420::plan_tmds_encoding(
		    timing, pclkKhz, bpc, /*isHdmi=*/true, sinkMaxTmds, scdcReady, caps.y420, true);
		if (enc.ok && enc.useYCbCr420) {
			p.transport = HdmiTransport::HdmiTmds;
			p.pixelEncoding = HdmiPixelEncoding::YCbCr420;
			p.tmdsCharRateKhz = enc.tmdsCharRateKhz;
			p.scrambling = enc.scrambling;
			p.clockRatio1to40 = enc.clockRatio1to40;
			p.scdcTmdsConfig = enc.scrambling ? (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40) : 0u;
			p.requiredVideoKbps = (static_cast<uint64_t>(pclkKhz) * static_cast<uint64_t>(bpc) * 3ULL + 1ULL) / 2ULL;
			p.status = HdmiPlanStatus::Ok;
			return p;
		}
	}

	// 4. Fail closed with accurate diagnostic status.
	if (sawRgbScdcMissing && (!effAllowFrl || caps.maxFrlRateCode == 0u)) {
		p.status = HdmiPlanStatus::ScdcRequiredMissing;
		return p;
	}
	if (y420Sup == rdna4hdmi420::TimingY420Support::Y420Only) {
		const uint32_t y420Khz = rdna4hdmi420::tmds_char_rate_khz(pclkKhz, bpc, true);
		if (allowY420 && !scdcReady && y420Khz > kHdmiTmdsScrambleThreshKhz &&
		    y420Khz <= sinkMaxTmds && y420Khz <= kHdmiTmdsMaxCharRateKhz) {
			p.status = HdmiPlanStatus::ScdcRequiredMissing;
			return p;
		}
		p.status = HdmiPlanStatus::ExceedsLinkBandwidth;
		return p;
	}
	if (!effAllowFrl) {
		p.status = caps.passiveDpPlus ? HdmiPlanStatus::ExceedsLinkBandwidth : HdmiPlanStatus::FrlDisabled;
		return p;
	}
	if (!caps.isHdmi || !hasHfBlock || caps.maxFrlRateCode == 0u) {
		p.status = HdmiPlanStatus::FrlNotSupportedBySink;
		return p;
	}
	if (!scdcReady) {
		p.status = HdmiPlanStatus::ScdcRequiredMissing;
		return p;
	}
	p.status = HdmiPlanStatus::ExceedsLinkBandwidth;
	return p;
}

// Plan an HDMI mode, falling back to 8-bpc TMDS for SDR requests when >8-bpc exceeds
// TMDS/SCDC link limits (e.g. HDMI 2.0 4K60 or HDMI 1.4 4K30). For SDR desktop text quality,
// prefers 8-bpc RGB 4:4:4 over chroma-subsampled 10-bpc YCbCr 4:2:0, then falls back to 8-bpc
// YCbCr 4:2:0 when 8-bpc RGB 4:4:4 does not fit. HDR10 requests stay strictly fail-closed at >=10 bpc
// (allowing 10-bpc YCbCr 4:2:0 when sink advertises DC_30bit_420).
inline HdmiModePlan plan_hdmi_mode_with_sdr_fallback(const rdna4edidmodes::DetailedTiming &timing,
                                                     const rdna4hdmiauto::HdmiSinkCaps &caps,
                                                     const rdna4hdmiauto::ScdcProbe &scdc,
                                                     uint8_t bpc,
                                                     bool hdr10,
                                                     bool allowFrl,
                                                     uint16_t dscBppX16 = 0u,
                                                     bool allowDualDsc = false,
                                                     uint32_t singlePipeMaxClkKhz = 0u,
                                                     bool allowAllm = true,
                                                     bool allowY420 = true) {
	if (!hdr10 && bpc > 8u) {
		const HdmiModePlan primaryNoY420 = plan_hdmi_mode(
		    timing, caps, scdc, bpc, false, allowFrl, dscBppX16, allowDualDsc,
		    singlePipeMaxClkKhz, allowAllm, /*allowY420=*/false);
		if (primaryNoY420.status == HdmiPlanStatus::Ok) {
			return primaryNoY420;
		}
		const HdmiModePlan sdr8Rgb = plan_hdmi_mode(
		    timing, caps, scdc, 8u, false, allowFrl, dscBppX16, allowDualDsc,
		    singlePipeMaxClkKhz, allowAllm, /*allowY420=*/false);
		if (sdr8Rgb.status == HdmiPlanStatus::Ok) {
			return sdr8Rgb;
		}
		if (allowY420) {
			const HdmiModePlan sdr8Y420 = plan_hdmi_mode(
			    timing, caps, scdc, 8u, false, allowFrl, dscBppX16, allowDualDsc,
			    singlePipeMaxClkKhz, allowAllm, /*allowY420=*/true);
			if (sdr8Y420.status == HdmiPlanStatus::Ok) {
				return sdr8Y420;
			}
		}
		return primaryNoY420;
	}
	return plan_hdmi_mode(
	    timing, caps, scdc, bpc, hdr10, allowFrl, dscBppX16, allowDualDsc,
	    singlePipeMaxClkKhz, allowAllm, allowY420);
}

// Compute a graceful fallback plan when an uncompressed HDMI 2.1 FRL modeset fails:
//   1. If `tryDsc` is true and the sink advertises DSC 1.2a caps for `failedPlan.bpc`, try
//      compressed FRL + DSC 1.2a (12/10/8 bpp) at a strictly lower FRL rate than `failedPlan.frlRate`.
//   2. If `!hdr10` and `failedPlan.bpc > 8`, fall back to 8-bpc HDMI TMDS (RGB 4:4:4 or YCbCr 4:2:0).
//   3. If `hdr10 && allowY420`, try 10-bpc HDMI TMDS YCbCr 4:2:0 if sink advertises DC_30bit_420.
inline HdmiModePlan plan_hdmi_frl_fallback_mode(const rdna4edidmodes::DetailedTiming &timing,
                                                const rdna4hdmiauto::HdmiSinkCaps &caps,
                                                const rdna4hdmiauto::ScdcProbe &scdc,
                                                const HdmiModePlan &failedPlan,
                                                bool hdr10,
                                                bool allowFrl,
                                                bool tryDsc = true,
                                                bool allowDualDsc = false,
                                                uint32_t singlePipeMaxClockKhz = 0u,
                                                bool allowAllm = true,
                                                bool allowY420 = true) {
	HdmiModePlan none {};
	if (failedPlan.status != HdmiPlanStatus::Ok || failedPlan.transport != HdmiTransport::HdmiFrl) {
		return none;
	}
	if (tryDsc && allowFrl && !caps.passiveDpPlus && !failedPlan.useDsc && caps.dsc12Supported) {
		static constexpr uint16_t kDscBppsX16[] = { 12u * 16u, 10u * 16u, 8u * 16u };
		for (uint16_t bppX16 : kDscBppsX16) {
			const HdmiModePlan dscPlan = plan_hdmi_mode(
			    timing, caps, scdc, failedPlan.bpc, hdr10, /*allowFrl=*/true, bppX16,
			    allowDualDsc, singlePipeMaxClockKhz, allowAllm, /*allowY420=*/false);
			if (dscPlan.status == HdmiPlanStatus::Ok &&
			    dscPlan.transport == HdmiTransport::HdmiFrl &&
			    dscPlan.useDsc &&
			    frl_rate_code(dscPlan.frlRate) < frl_rate_code(failedPlan.frlRate)) {
				return dscPlan;
			}
		}
	}
	if (!hdr10 && failedPlan.bpc > 8u) {
		const HdmiModePlan tmds8 = plan_hdmi_mode(
		    timing, caps, scdc, 8u, /*hdr10=*/false, /*allowFrl=*/false, /*dscBppX16=*/0u,
		    false, 0u, allowAllm, allowY420);
		if (tmds8.status == HdmiPlanStatus::Ok && tmds8.transport != HdmiTransport::HdmiFrl) {
			return tmds8;
		}
	} else if (hdr10 && allowY420 && failedPlan.bpc >= 10u) {
		const HdmiModePlan tmdsY420 = plan_hdmi_mode(
		    timing, caps, scdc, failedPlan.bpc, /*hdr10=*/true, /*allowFrl=*/false, /*dscBppX16=*/0u,
		    false, 0u, allowAllm, /*allowY420=*/true);
		if (tmdsY420.status == HdmiPlanStatus::Ok && tmdsY420.transport == HdmiTransport::HdmiTmds) {
			return tmdsY420;
		}
	}
	return none;
}

// Compute a graceful 8-bpc TMDS fallback when a >8-bpc SDR HDMI TMDS modeset fails
// (for example, 10-bpc TMDS OPTC underflow or link instability on an HDMI 2.0 sink).
// HDR10 requests stay strictly fail-closed at >=10 bpc and never downgrade to 8-bpc TMDS.
inline HdmiModePlan plan_hdmi_tmds_sdr_fallback_mode(const rdna4edidmodes::DetailedTiming &timing,
                                                     const rdna4hdmiauto::HdmiSinkCaps &caps,
                                                     const rdna4hdmiauto::ScdcProbe &scdc,
                                                     const HdmiModePlan &failedPlan,
                                                     bool hdr10,
                                                     bool allowAllm = true,
                                                     bool allowY420 = true) {
	HdmiModePlan none {};
	if (hdr10 || failedPlan.status != HdmiPlanStatus::Ok ||
	    failedPlan.transport != HdmiTransport::HdmiTmds || failedPlan.bpc <= 8u) {
		return none;
	}
	const HdmiModePlan tmds8 = plan_hdmi_mode(
	    timing, caps, scdc, 8u, /*hdr10=*/false, /*allowFrl=*/false, /*dscBppX16=*/0u,
	    false, 0u, allowAllm, /*allowY420=*/false);
	if (tmds8.status == HdmiPlanStatus::Ok && tmds8.transport != HdmiTransport::HdmiFrl) {
		return tmds8;
	}
	if (allowY420) {
		const HdmiModePlan tmds8Y420 = plan_hdmi_mode(
		    timing, caps, scdc, 8u, /*hdr10=*/false, /*allowFrl=*/false, /*dscBppX16=*/0u,
		    false, 0u, allowAllm, /*allowY420=*/true);
		if (tmds8Y420.status == HdmiPlanStatus::Ok && tmds8Y420.transport != HdmiTransport::HdmiFrl) {
			return tmds8Y420;
		}
	}
	return none;
}

// ---- CTA-861 AVI InfoFrame & HDR10 Static Metadata InfoFrame packers ----

enum class HdmiColorimetry : uint8_t {
	DefaultSrgb = 0u,
	Bt709       = 1u,
	Bt2020Rgb   = 2u,
};

enum class HdmiQuantRange : uint8_t {
	Default = 0u,
	Limited = 1u,
	Full    = 2u,
};

struct AviInfoParams {
	HdmiPixelEncoding encoding { HdmiPixelEncoding::Rgb444 };
	HdmiColorimetry colorimetry { HdmiColorimetry::DefaultSrgb };
	HdmiQuantRange quantRange { HdmiQuantRange::Full };
	uint8_t vic { 0u };        // CTA-861 VIC (0 = non-CEA / CVT)
	uint8_t aspectCode { 2u }; // 1 = 4:3, 2 = 16:9
	bool itContent { true };   // CTA-861 PB3[7] ITC=1 (PC desktop graphics)
	uint8_t contentType { 0u }; // CTA-861 PB5[5:4] CN (0=Graphics, 1=Photo, 2=Cinema, 3=Game) when ITC=1
};

inline uint8_t cta_infoframe_checksum(uint8_t hb0, uint8_t hb1, uint8_t hb2,
                                      const uint8_t *payload, size_t payloadLen) {
	uint32_t sum = static_cast<uint32_t>(hb0) + static_cast<uint32_t>(hb1) + static_cast<uint32_t>(hb2);
	for (size_t i = 0u; i < payloadLen; ++i) sum += payload[i];
	return static_cast<uint8_t>((0x100u - (sum & 0xFFu)) & 0xFFu);
}

// Pack 36-byte HDMI AVI InfoFrame for DCN 4.01 VPG slot 0 (4B header + 32B PB0..PB31).
// PB0 is the CTA-861 checksum: (HB0 + HB1 + HB2 + PB0 + sum(PB1..PB13)) & 0xFF == 0.
inline void pack_hdmi_avi_infoframe(const AviInfoParams &p, uint8_t out[36]) {
	memset(out, 0, 36u);
	const bool isYcbcr = (p.encoding != HdmiPixelEncoding::Rgb444);
	const bool needV3 = (p.vic >= 128u) || (p.colorimetry == HdmiColorimetry::Bt2020Rgb);
	out[0] = 0x82u;                    // HB0: AVI InfoFrame type
	out[1] = needV3 ? 0x03u : 0x02u;   // HB1: Version 2 (or 3 for BT.2020 / VIC >= 128)
	out[2] = 0x0Du;                    // HB2: Length = 13 bytes
	out[3] = 0x00u;                    // HB3: reserved

	uint8_t *pb = out + 4u;            // pb[0] = checksum, pb[1..13] = CTA-861 data bytes
	// PB1: Y[6:5] pixel encoding (0=RGB, 1=422, 2=444, 3=420), A0[4] active format info present = 1
	pb[1] = static_cast<uint8_t>(((static_cast<uint8_t>(p.encoding) & 3u) << 5) | 0x10u);

	// PB2: C[7:6] colorimetry, M[5:4] picture aspect ratio, R[3:0] active format aspect (8 = same as picture)
	uint8_t cBits = 0u;
	uint8_t ecBits = 0u;
	if (p.colorimetry == HdmiColorimetry::Bt2020Rgb) {
		cBits = 3u;  // Extended colorimetry valid
		ecBits = 6u; // BT.2020 RGB / YCbCr (CTA-861-G Table 11)
	} else if (p.colorimetry == HdmiColorimetry::Bt709 || isYcbcr) {
		cBits = 2u;  // ITU-R BT.709 (default explicit colorimetry for SDR YCbCr)
	}
	pb[2] = static_cast<uint8_t>((cBits << 6) | ((p.aspectCode & 3u) << 4) | 0x08u);

	// PB3: ITC[7] IT content valid, EC[6:4] extended colorimetry, Q[3:2] RGB quantization range
	// (CTA-861: Q MUST be 0 when transmitting YCbCr; YCC range is carried in PB5.YQ).
	const uint8_t qBits = isYcbcr ? 0u : static_cast<uint8_t>(static_cast<uint8_t>(p.quantRange) & 3u);
	pb[3] = static_cast<uint8_t>((p.itContent ? 0x80u : 0x00u) |
	                             ((ecBits & 7u) << 4) |
	                             (qBits << 2));

	// PB4: VIC (bits [7:0] in v3, [6:0] in v2)
	pb[4] = needV3 ? p.vic : static_cast<uint8_t>(p.vic & 0x7Fu);

	// PB5: YQ[7:6]=0 (Limited Range YCbCr matching MPC_OUT_CSC limited matrix),
	//      CN[5:4] content type (0=Graphics when ITC=1), PR[3:0]=0 (no pixel repetition)
	pb[5] = static_cast<uint8_t>(p.itContent ? ((p.contentType & 3u) << 4) : 0x00u);

	pb[0] = cta_infoframe_checksum(out[0], out[1], out[2], pb + 1u, 13u);
}

// Pack 36-byte HDMI 2.1 Forum Vendor-Specific InfoFrame (HF-VSIF, OUI 0xC45DD8) for VPG slot 1.
// Only transmit when the sink's EDID HF-VSDB advertises ALLM=1. Keeps CCBPC=0 (standard ALLM-only
// signaling without VRR/FVA metadata) to avoid Dual-DSC sink misinterpretation.
inline void pack_hdmi_hf_vsif_infoframe(bool allmMode, uint8_t out[36]) {
	memset(out, 0, 36u);
	out[0] = 0x81u; // HB0: Vendor-Specific InfoFrame
	out[1] = 0x01u; // HB1: Version 1
	out[2] = 0x05u; // HB2: Length = 5 bytes (PB1..PB5)
	out[3] = 0x00u; // HB3: reserved

	uint8_t *pb = out + 4u;
	pb[1] = 0xD8u; // HDMI Forum IEEE OUI 0xC45DD8 (LSB-first)
	pb[2] = 0x5Du;
	pb[3] = 0xC4u;
	pb[4] = 0x01u; // HF-VSIF Version 1
	// PB5: CCBPC[7:4]=0, ALLM_Mode[1], 3D_Valid[0]=0
	pb[5] = allmMode ? 0x02u : 0x00u;
	pb[0] = cta_infoframe_checksum(out[0], out[1], out[2], pb + 1u, 5u);
}

// Pack 36-byte CTA-861-G Dynamic Range & Mastering (HDR10 Static Metadata) InfoFrame
// for DCN 4.01 VPG slot 3 (4B header + PB0 checksum + PB1..PB26 payload).
inline void pack_hdmi_hdr_infoframe(const rdna4modeset::HdrMeta &meta, uint8_t out[36]) {
	memset(out, 0, 36u);
	auto putLe16 = [&](uint8_t *dst, uint16_t v) {
		dst[0] = static_cast<uint8_t>(v & 0xFFu);
		dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
	};

	out[0] = 0x87u; // HB0: Dynamic Range and Mastering InfoFrame
	out[1] = 0x01u; // HB1: Version 1
	out[2] = 0x1Au; // HB2: Length = 26 bytes
	out[3] = 0x00u; // HB3: reserved

	uint8_t *pb = out + 4u;
	pb[1] = meta.eotf;         // 0 = SDR Traditional Gamma, 2 = SMPTE ST.2084 PQ
	pb[2] = meta.metadataType; // 0 = Static Metadata Type 1
	for (size_t i = 0u; i < 3u; ++i) {
		putLe16(pb + 3u + i * 4u, meta.primaryX[i]);
		putLe16(pb + 5u + i * 4u, meta.primaryY[i]);
	}
	putLe16(pb + 15u, meta.whiteX);
	putLe16(pb + 17u, meta.whiteY);
	putLe16(pb + 19u, meta.maxLuminance);
	putLe16(pb + 21u, meta.minLuminance);
	putLe16(pb + 23u, meta.maxCll);
	putLe16(pb + 25u, meta.maxFall);

	pb[0] = cta_infoframe_checksum(out[0], out[1], out[2], pb + 1u, 26u);
}

inline bool verify_cta_infoframe_checksum(const uint8_t pkt[36]) {
	if (!pkt || pkt[2] > 30u) return false;
	const size_t len = pkt[2];
	uint32_t sum = static_cast<uint32_t>(pkt[0]) + static_cast<uint32_t>(pkt[1]) + static_cast<uint32_t>(pkt[2]);
	for (size_t i = 0u; i <= len; ++i) sum += pkt[4u + i];
	return (sum & 0xFFu) == 0u;
}

// ---- Injectable Hardware Interface for HDMI Modeset + SCDC + FRL Training ----

struct HdmiHw {
	void *cookie { nullptr };
	uint32_t (*rdSeg)(void *cookie, uint32_t segIdx, uint32_t off) { nullptr };
	bool (*wrSeg)(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val) { nullptr };
	uint64_t (*nowUs)(void *cookie) { nullptr };
	void (*delayUs)(void *cookie, uint32_t us) { nullptr };
	bool (*dmubSubmit)(void *cookie, const uint32_t cmdDwords[16]) { nullptr };
	// SCDC I2C (slave 0x54) read/write over the sink's DDC line.
	bool (*scdcRead)(void *cookie, uint32_t ddcLine, uint8_t regOff, uint8_t *dst, uint32_t len) { nullptr };
	bool (*scdcWrite)(void *cookie, uint32_t ddcLine, uint8_t regOff, const uint8_t *src, uint32_t len) { nullptr };
	// Optional FRL PHY link-training hook (sets FRL rate / lane patterns / FFE level on transmitter).
	// action: 0 = disable FRL, 1 = enable FRL at rateCode/ffeLevel (training mode),
	//         2 = set LTP pattern per lane (training active),
	//         3 = exit training patterns (enter LTS:P gap transmission),
	//         4 = update TX FFE drive level only (without resetting HPO link encoder).
	bool (*frlPhyOp)(void *cookie, uint32_t action, uint8_t rateCode, uint8_t ffeLevel,
	                 const uint8_t laneLtp[4]) { nullptr };
	// Optional DISPCLK/DPPCLK floor raise callback (must run outside exclusive display lease).
	bool (*raiseClocks)(void *cookie, uint32_t dispClkKhz, uint32_t dppClkKhz) { nullptr };
	// Optional resolved DPREFCLK in Hz (0 falls back to 720 MHz via resolveDpDtoModuloHz).
	uint32_t dpRefClkHz { 0u };
	// Optional callback reporting the most recent SCDC I2C status/arb/swStatus for diagnostics.
	void (*scdcLastErr)(void *cookie, uint32_t *statusOut, uint32_t *arbOut, uint32_t *swOut) { nullptr };
};

inline bool safe_wr(const HdmiHw &hw, uint32_t segIdx, uint32_t off, uint32_t val) {
	if (!hw.wrSeg) return false;
	if (segIdx == 2u && off == kSeg2OdmMemPwrCtrl2Hazard) return false; // Navi 44 hard deny
	return hw.wrSeg(hw.cookie, segIdx, off, val);
}

inline bool safe_rmw(const HdmiHw &hw, uint32_t segIdx, uint32_t off, uint32_t clearMask, uint32_t setBits) {
	if (!hw.rdSeg || !hw.wrSeg) return false;
	const uint32_t cur = hw.rdSeg(hw.cookie, segIdx, off);
	if (cur == 0xFFFFFFFFu) return false;
	return safe_wr(hw, segIdx, off, (cur & ~clearMask) | (setBits & clearMask));
}

// ---- HDMI 2.1 FRL Link Training Engine (HDMI 2.1a LTS:2 -> LTS:3 -> LTS:P) ----

enum class FrlTrainStatus : uint32_t {
	Ok = 0u,
	InvalidArgs,
	ScdcIoError,
	FltReadyTimeout,
	PhyError,
	RateDropBelowMin,
	TrainingFailed,
	FrlStartTimeout,
};

enum class FrlTrainStage : uint8_t {
	None = 0u,
	SourceVersion,
	Config0,
	FltReadyPoll,
	ClearStaleUpdate,
	Config1Write,
	PhyEnable,
	FltUpdatePoll,
	LtpRead,
	LtpClearUpdate,
	LtpProgram,
	FfeUpdate,
	FrlStartPhy,
	FrlStartPoll,
	FrlStartClear,
};

constexpr const char *frl_train_stage_name(FrlTrainStage s) {
	switch (s) {
		case FrlTrainStage::None:             return "none";
		case FrlTrainStage::SourceVersion:    return "src-ver";
		case FrlTrainStage::Config0:          return "cfg0";
		case FrlTrainStage::FltReadyPoll:     return "flt-ready";
		case FrlTrainStage::ClearStaleUpdate: return "clr-stale-upd";
		case FrlTrainStage::Config1Write:     return "cfg1";
		case FrlTrainStage::PhyEnable:        return "phy-en";
		case FrlTrainStage::FltUpdatePoll:    return "flt-upd";
		case FrlTrainStage::LtpRead:          return "ltp-rd";
		case FrlTrainStage::LtpClearUpdate:   return "ltp-clr-upd";
		case FrlTrainStage::LtpProgram:       return "ltp-prog";
		case FrlTrainStage::FfeUpdate:        return "ffe-upd";
		case FrlTrainStage::FrlStartPhy:      return "frl-start-phy";
		case FrlTrainStage::FrlStartPoll:     return "frl-start-poll";
		case FrlTrainStage::FrlStartClear:    return "frl-start-clr";
	}
	return "unknown";
}

struct FrlTrainDiag {
	FrlTrainStage stage { FrlTrainStage::None };
	uint8_t  scdcOff { 0u };
	uint32_t i2cStatus { 0u };
	uint32_t arb { 0u };
	uint32_t swStatus { 0u };
	uint8_t  st0 { 0u };
	uint8_t  upd0 { 0u };
	uint8_t  laneReq[4] { 0u, 0u, 0u, 0u };
	uint32_t iterations { 0u };
	uint32_t rateDrops { 0u };
};

struct FrlTrainResult {
	FrlTrainStatus status { FrlTrainStatus::InvalidArgs };
	FrlRate trainedRate { FrlRate::None };
	uint8_t ffeLevel { 0u };
	uint32_t iterations { 0u };
	uint32_t rateDrops { 0u };
	bool phyTouched { false };
	bool phyActive { false };
	FrlTrainDiag diag {};
};

inline FrlTrainResult train_hdmi_frl_link(const HdmiHw &hw,
                                          uint32_t ddcLine,
                                          FrlRate startRate,
                                          FrlRate minRequiredRate,
                                          uint8_t maxFfeLevel = 3u) {
	FrlTrainResult res {};
	if (!hw.scdcRead || !hw.scdcWrite || !hw.delayUs || !hw.frlPhyOp ||
	    startRate == FrlRate::None || minRequiredRate == FrlRate::None ||
	    frl_rate_code(startRate) < frl_rate_code(minRequiredRate)) {
		return res;
	}

	auto recordDiag = [&](FrlTrainStage stage, uint8_t off) {
		res.diag.stage = stage;
		res.diag.scdcOff = off;
		res.diag.iterations = res.iterations;
		res.diag.rateDrops = res.rateDrops;
		if (hw.scdcLastErr) {
			hw.scdcLastErr(hw.cookie, &res.diag.i2cStatus, &res.diag.arb, &res.diag.swStatus);
		}
	};

	auto scdcReadRetry = [&](FrlTrainStage stage, uint8_t off, uint8_t *dst, uint32_t len) -> bool {
		for (uint32_t attempt = 0u; attempt < kFrlScdcMaxRetries; ++attempt) {
			if (hw.scdcRead(hw.cookie, ddcLine, off, dst, len)) {
				return true;
			}
			if (attempt + 1u < kFrlScdcMaxRetries) {
				hw.delayUs(hw.cookie, kFrlScdcRetryBackoffUs);
			}
		}
		recordDiag(stage, off);
		res.status = FrlTrainStatus::ScdcIoError;
		return false;
	};

	auto scdcWriteRetry = [&](FrlTrainStage stage, uint8_t off, const uint8_t *src, uint32_t len) -> bool {
		for (uint32_t attempt = 0u; attempt < kFrlScdcMaxRetries; ++attempt) {
			if (hw.scdcWrite(hw.cookie, ddcLine, off, src, len)) {
				return true;
			}
			if (attempt + 1u < kFrlScdcMaxRetries) {
				hw.delayUs(hw.cookie, kFrlScdcRetryBackoffUs);
			}
		}
		recordDiag(stage, off);
		res.status = FrlTrainStatus::ScdcIoError;
		return false;
	};

	// HDMI 2.1a LTS:1/LTS:2 — assert SCDC Source_Version=1, clear Config_1=0 & Config_0=0,
	// and poll FLT_READY (re-arming once at the 500 ms midpoint if the sink stayed silent).
	const uint8_t srcVer = 1u;
	if (!scdcWriteRetry(FrlTrainStage::SourceVersion, kScdcSourceVersion, &srcVer, 1u)) {
		return res;
	}
	const uint8_t cfgZero = 0u;
	if (!scdcWriteRetry(FrlTrainStage::Config0, kScdcConfig1, &cfgZero, 1u)) {
		return res;
	}
	if (!scdcWriteRetry(FrlTrainStage::Config0, kScdcConfig0, &cfgZero, 1u)) {
		return res;
	}

	bool fltReady = false;
	bool fltReadyAnyReadOk = false;
	uint32_t fltReadyRearms = 0u;
	uint32_t consecutiveReadyNacks = 0u;
	const uint32_t readyBudgetUs = kMaxFrlReadyPolls * kFrlPollStepUs;
	auto rearmLts2 = [&]() {
		(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcSourceVersion, &srcVer, 1u);
		(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcConfig1, &cfgZero, 1u);
		(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcConfig0, &cfgZero, 1u);
	};
	for (uint32_t okElapsedUs = 0u, nackElapsedUs = 0u;
	     okElapsedUs < readyBudgetUs && nackElapsedUs < kFrlReadyNackMaxBudgetUs &&
	     (okElapsedUs + nackElapsedUs) < kFrlReadyTotalMaxBudgetUs; ) {
		if (fltReadyRearms == 0u && okElapsedUs >= 500000u) {
			fltReadyRearms = 1u;
			rearmLts2();
		} else if (fltReadyRearms == 1u && okElapsedUs >= 1000000u) {
			fltReadyRearms = 2u;
			rearmLts2();
		}
		uint8_t st0 = 0u;
		if (!hw.scdcRead(hw.cookie, ddcLine, kScdcStatusFlags0, &st0, 1u)) {
			recordDiag(FrlTrainStage::FltReadyPoll, kScdcStatusFlags0);
			++consecutiveReadyNacks;
			hw.delayUs(hw.cookie, kFrlReadyNackStepUs);
			nackElapsedUs += kFrlReadyNackStepUs;
			continue;
		}
		fltReadyAnyReadOk = true;
		res.diag.st0 = st0;
		if ((st0 & kScdcStatFltReady) != 0u) {
			fltReady = true;
			break;
		}
		if (consecutiveReadyNacks > 0u) {
			consecutiveReadyNacks = 0u;
			rearmLts2();
		}
		hw.delayUs(hw.cookie, kFrlPollStepUs);
		okElapsedUs += kFrlPollStepUs;
	}
	if (!fltReady) {
		recordDiag(FrlTrainStage::FltReadyPoll, kScdcStatusFlags0);
		res.status = fltReadyAnyReadOk ? FrlTrainStatus::FltReadyTimeout : FrlTrainStatus::ScdcIoError;
		return res;
	}

	// Clear any stale Update_Flags_0 (FLT_UPDATE / FRL_START) left over from prior link state
	// before writing Config_1 to start LTS:3.
	{
		uint8_t staleUpd = 0u;
		if (!scdcReadRetry(FrlTrainStage::ClearStaleUpdate, kScdcUpdateFlags0, &staleUpd, 1u)) {
			return res;
		}
		res.diag.upd0 = staleUpd;
		const uint8_t staleMask = static_cast<uint8_t>(staleUpd & (kScdcUpdFltUpdate | kScdcUpdFrlStart));
		if (staleMask != 0u) {
			if (!scdcWriteRetry(FrlTrainStage::ClearStaleUpdate, kScdcUpdateFlags0, &staleMask, 1u)) {
				return res;
			}
		}
	}

	FrlRate curRate = startRate;
	uint8_t curFfe = 0u;
	uint8_t laneFfe[4] { 0u, 0u, 0u, 0u };
	uint8_t lastLtp[4] { 0u, 0u, 0u, 0u };
	uint8_t zeros[4] { 0u, 0u, 0u, 0u };

	auto startAtRate = [&](FrlRate r, uint8_t ffe) -> bool {
		for (uint32_t l = 0u; l < 4u; ++l) {
			laneFfe[l] = ffe;
			lastLtp[l] = 0u;
		}
		const uint8_t cfg1 = static_cast<uint8_t>((frl_rate_code(r) & 0x0Fu) | ((maxFfeLevel & 0x0Fu) << 4));
		if (!scdcWriteRetry(FrlTrainStage::Config1Write, kScdcConfig1, &cfg1, 1u)) {
			return false;
		}
		res.phyTouched = true;
		if (!hw.frlPhyOp(hw.cookie, 1u, frl_rate_code(r), ffe, zeros)) {
			res.phyActive = false;
			recordDiag(FrlTrainStage::PhyEnable, kScdcConfig1);
			res.status = FrlTrainStatus::PhyError;
			return false;
		}
		res.phyActive = true;
		return true;
	};

	if (!startAtRate(curRate, curFfe)) return res;

	// LTS:3 — pattern training loop: up to kMaxFrlTrainSteps pattern exchanges,
	// each waiting up to kMaxFrlUpdatePolls (200 ms T_FLT) for SCDC FLT_UPDATE.
	const uint64_t trainStartUs = hw.nowUs ? hw.nowUs(hw.cookie) : 0ULL;
	bool patternsPassed = false;
	bool updatePollAllNack = false;
	const uint32_t updateBudgetUs = kMaxFrlUpdatePolls * 1000u;
	for (uint32_t step = 0u; step < kMaxFrlTrainSteps; ++step) {
		if (hw.nowUs && (hw.nowUs(hw.cookie) - trainStartUs) >= kMaxFrlTrainBudgetUs) {
			break;
		}
		bool gotUpdate = false;
		bool anyUpdateReadAttempted = false;
		bool anyUpdateReadOk = false;
		bool budgetExpired = false;
		for (uint32_t okElapsedUs = 0u, nackElapsedUs = 0u;
		     okElapsedUs < updateBudgetUs && nackElapsedUs < kFrlPollNackMaxBudgetUs; ) {
			if (hw.nowUs && (hw.nowUs(hw.cookie) - trainStartUs) >= kMaxFrlTrainBudgetUs) {
				budgetExpired = true;
				break;
			}
			anyUpdateReadAttempted = true;
			uint8_t upd0 = 0u;
			if (!hw.scdcRead(hw.cookie, ddcLine, kScdcUpdateFlags0, &upd0, 1u)) {
				recordDiag(FrlTrainStage::FltUpdatePoll, kScdcUpdateFlags0);
				hw.delayUs(hw.cookie, kFrlPollNackBackoffUs);
				nackElapsedUs += kFrlPollNackBackoffUs;
				continue;
			}
			anyUpdateReadOk = true;
			res.diag.upd0 = upd0;
			if ((upd0 & kScdcUpdFltUpdate) != 0u) {
				gotUpdate = true;
				break;
			}
			if (hw.nowUs && (hw.nowUs(hw.cookie) - trainStartUs) >= kMaxFrlTrainBudgetUs) {
				budgetExpired = true;
				break;
			}
			hw.delayUs(hw.cookie, kFrlPollStepUs);
			okElapsedUs += kFrlPollStepUs;
		}
		if (!gotUpdate) {
			recordDiag(FrlTrainStage::FltUpdatePoll, kScdcUpdateFlags0);
			if (!budgetExpired && anyUpdateReadAttempted && !anyUpdateReadOk) {
				updatePollAllNack = true;
			}
			break;
		}
		res.iterations = step + 1u;
		res.diag.iterations = res.iterations;

		uint8_t ltpBytes[2] {};
		if (!scdcReadRetry(FrlTrainStage::LtpRead, kScdcStatusFlags1, ltpBytes, 2u)) {
			return res;
		}
		const FrlRateSpec spec = frl_rate_spec(curRate);
		uint8_t laneReq[4] {
			static_cast<uint8_t>(ltpBytes[0] & 0x0Fu),
			static_cast<uint8_t>((ltpBytes[0] >> 4) & 0x0Fu),
			static_cast<uint8_t>(ltpBytes[1] & 0x0Fu),
			static_cast<uint8_t>((ltpBytes[1] >> 4) & 0x0Fu),
		};
		for (uint32_t l = 0u; l < 4u; ++l) {
			res.diag.laneReq[l] = laneReq[l];
		}

		bool allPass = true;
		bool reqDrop = false;
		bool reqFfe = false;
		bool ffeExhausted = false;
		bool hasNonFfeLtp = false;
		for (uint8_t l = 0u; l < spec.lanes; ++l) {
			if (laneReq[l] == kScdcLtpRateDrop) {
				reqDrop = true;
			} else if (laneReq[l] == kScdcLtpFfeChange) {
				reqFfe = true;
				if (laneFfe[l] >= maxFfeLevel) ffeExhausted = true;
			} else if (laneReq[l] != kScdcLtpPass) {
				hasNonFfeLtp = true;
			}
			if (laneReq[l] != kScdcLtpPass) allPass = false;
		}

		// Program requested LTP/FFE BEFORE clearing FLT_UPDATE (HDMI 2.1a LTS:3),
		// except on allPass or rateDrop where Config_1 / LTS:P follows immediately.
		if (allPass) {
			const uint8_t clrUpd = kScdcUpdFltUpdate;
			if (!scdcWriteRetry(FrlTrainStage::LtpClearUpdate, kScdcUpdateFlags0, &clrUpd, 1u)) {
				return res;
			}
			patternsPassed = true;
			break;
		}

		if (reqDrop || ffeExhausted) {
			const uint8_t clrUpd = kScdcUpdFltUpdate;
			if (!scdcWriteRetry(FrlTrainStage::LtpClearUpdate, kScdcUpdateFlags0, &clrUpd, 1u)) {
				return res;
			}
			const FrlRate lower = next_lower_frl_rate(curRate);
			++res.rateDrops;
			res.diag.rateDrops = res.rateDrops;
			if (lower == FrlRate::None || frl_rate_code(lower) < frl_rate_code(minRequiredRate)) {
				const uint8_t zero = 0u;
				(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcConfig1, &zero, 1u);
				(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
				res.phyActive = false;
				recordDiag(FrlTrainStage::LtpRead, kScdcStatusFlags1);
				res.status = FrlTrainStatus::RateDropBelowMin;
				return res;
			}
			curRate = lower;
			curFfe = 0u;
			if (!startAtRate(curRate, curFfe)) return res;
			continue;
		}

		if (reqFfe) {
			uint8_t nextMaxFfe = curFfe;
			uint8_t effLtp[4] { lastLtp[0], lastLtp[1], lastLtp[2], lastLtp[3] };
			for (uint8_t l = 0u; l < spec.lanes; ++l) {
				if (laneReq[l] == kScdcLtpFfeChange) {
					if (laneFfe[l] < maxFfeLevel) ++laneFfe[l];
					if (laneFfe[l] > nextMaxFfe) nextMaxFfe = laneFfe[l];
				} else {
					effLtp[l] = laneReq[l];
					lastLtp[l] = laneReq[l];
				}
			}
			curFfe = nextMaxFfe;
			if (!hw.frlPhyOp(hw.cookie, 4u, frl_rate_code(curRate), curFfe, laneReq)) {
				recordDiag(FrlTrainStage::FfeUpdate, kScdcStatusFlags1);
				res.status = FrlTrainStatus::PhyError;
				return res;
			}
			if (hasNonFfeLtp) {
				if (!hw.frlPhyOp(hw.cookie, 2u, frl_rate_code(curRate), curFfe, effLtp)) {
					recordDiag(FrlTrainStage::LtpProgram, kScdcStatusFlags1);
					res.status = FrlTrainStatus::PhyError;
					return res;
				}
			}
		} else {
			for (uint8_t l = 0u; l < spec.lanes; ++l) {
				lastLtp[l] = laneReq[l];
			}
			if (!hw.frlPhyOp(hw.cookie, 2u, frl_rate_code(curRate), curFfe, laneReq)) {
				recordDiag(FrlTrainStage::LtpProgram, kScdcStatusFlags1);
				res.status = FrlTrainStatus::PhyError;
				return res;
			}
		}

		// Acknowledge FLT_UPDATE (W1C) after transmitter has applied new LTP/FFE,
		// then allow the sink RX to evaluate the new training pattern before polling.
		const uint8_t clrUpd = kScdcUpdFltUpdate;
		if (!scdcWriteRetry(FrlTrainStage::LtpClearUpdate, kScdcUpdateFlags0, &clrUpd, 1u)) {
			return res;
		}
		hw.delayUs(hw.cookie, kFrlPostClearSettleUs);
	}

	if (!patternsPassed) {
		const uint8_t zero = 0u;
		(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcConfig1, &zero, 1u);
		(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
		res.phyActive = false;
		if (res.diag.stage == FrlTrainStage::None) {
			recordDiag(FrlTrainStage::FltUpdatePoll, kScdcUpdateFlags0);
		}
		res.status = updatePollAllNack ? FrlTrainStatus::ScdcIoError : FrlTrainStatus::TrainingFailed;
		return res;
	}

	// LTS:P — stop training patterns (action=3 transmits scrambled FRL gap characters)
	// and wait for FRL_START (SCDC 0x10 bit 4).
	if (!hw.frlPhyOp(hw.cookie, 3u, frl_rate_code(curRate), curFfe, zeros)) {
		recordDiag(FrlTrainStage::FrlStartPhy, kScdcUpdateFlags0);
		res.status = FrlTrainStatus::PhyError;
		return res;
	}
	bool frlStarted = false;
	bool frlStartAnyReadOk = false;
	const uint32_t startBudgetUs = kMaxFrlStartPolls * 1000u;
	for (uint32_t okElapsedUs = 0u, nackElapsedUs = 0u;
	     okElapsedUs < startBudgetUs && nackElapsedUs < kFrlPollNackMaxBudgetUs; ) {
		uint8_t upd0 = 0u;
		if (!hw.scdcRead(hw.cookie, ddcLine, kScdcUpdateFlags0, &upd0, 1u)) {
			recordDiag(FrlTrainStage::FrlStartPoll, kScdcUpdateFlags0);
			hw.delayUs(hw.cookie, kFrlPollNackBackoffUs);
			nackElapsedUs += kFrlPollNackBackoffUs;
			continue;
		}
		frlStartAnyReadOk = true;
		res.diag.upd0 = upd0;
		if ((upd0 & kScdcUpdFrlStart) != 0u) {
			const uint8_t clr = kScdcUpdFrlStart;
			(void)scdcWriteRetry(FrlTrainStage::FrlStartClear, kScdcUpdateFlags0, &clr, 1u);
			frlStarted = true;
			break;
		}
		hw.delayUs(hw.cookie, kFrlPollStepUs);
		okElapsedUs += kFrlPollStepUs;
	}
	if (!frlStarted) {
		const uint8_t zero = 0u;
		(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcConfig1, &zero, 1u);
		(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
		res.phyActive = false;
		recordDiag(FrlTrainStage::FrlStartPoll, kScdcUpdateFlags0);
		res.status = frlStartAnyReadOk ? FrlTrainStatus::FrlStartTimeout : FrlTrainStatus::ScdcIoError;
		return res;
	}

	res.trainedRate = curRate;
	res.ffeLevel = curFfe;
	res.diag.iterations = res.iterations;
	res.diag.rateDrops = res.rateDrops;
	res.status = FrlTrainStatus::Ok;
	return res;
}

// ---- HDMI Runtime Refresh-Rate Switching & Rollback Engine ----

struct HdmiRoute {
	uint32_t otg { 0u };
	uint32_t dig { 0u };
	uint32_t link { 0u };    // PHY index (0..3)
	uint32_t hpd { 0u };     // 0-based HPD pin (0..3)
	uint32_t ddcLine { 2u }; // DC_I2C DDC line
	uint8_t  pllIdx { 0u };  // COMBOPHY PLL index (0..3)
};

struct HdmiPriorLink {
	HdmiTransport transport { HdmiTransport::HdmiTmds };
	uint32_t pixelClockKhz { 0u };
	uint8_t  bpc { 8u };
	uint8_t  scdcTmdsConfig { 0u };
	FrlRate  frlRate { FrlRate::None };
	bool     scdcPresent { false };
	bool     odmCombined { false };
	HdmiPixelEncoding pixelEncoding { HdmiPixelEncoding::Rgb444 };
};

inline bool geom_uses_odm_combine(const rdna4modeset::ModeGeometry *g, bool resizeActive) {
	return resizeActive && g != nullptr && g->allowOdmCombine &&
	       g->detSegsPartner > 0u && g->hubpRegsPartner != nullptr && g->ttuPartner != nullptr;
}

// Hydrate an uninitialized boot-time HdmiPriorLink from live hardware DIG_HDMI_CONTROL,
// OPTC_DATA_FORMAT_CONTROL, and inferred OTG pixel clock so rollback() and Y420 teardown
// always know the real UEFI TMDS clock, pixel encoding, and SCDC state on the first modeset.
inline void hydrate_boot_hdmi_prior(HdmiPriorLink &prior,
                                    uint32_t livePixelClockKhz,
                                    uint32_t liveHdmiCtrl,
                                    bool scdcPresent,
                                    bool odmCombined,
                                    uint32_t liveOptcDataFmt = 0xFFFFFFFFu) {
	if (prior.transport == HdmiTransport::None || prior.transport == HdmiTransport::HdmiFrl) {
		return;
	}
	if (prior.pixelClockKhz == 0u && livePixelClockKhz > 0u) {
		prior.pixelClockKhz = livePixelClockKhz;
	}
	if (prior.bpc == 0u) {
		prior.bpc = (liveHdmiCtrl != 0xFFFFFFFFu) ? decode_hdmi_control_bpc(liveHdmiCtrl) : 8u;
	}
	if (liveOptcDataFmt != 0xFFFFFFFFu &&
	    (liveOptcDataFmt & rdna4hdmi420::kOptcDataFmtMask) == 2u) {
		prior.pixelEncoding = HdmiPixelEncoding::YCbCr420;
	}
	bool liveScdcActive = false;
	if (liveHdmiCtrl != 0xFFFFFFFFu) {
		uint8_t scdcCfg = 0u;
		if ((liveHdmiCtrl & kHdmiCtrlScrambleEnBit) != 0u) scdcCfg |= kScdcTmdsScrambleEn;
		if ((liveHdmiCtrl & kHdmiCtrlClkRatio40Bit) != 0u) scdcCfg |= kScdcTmdsBitClkRatio40;
		prior.scdcTmdsConfig = scdcCfg;
		liveScdcActive = (scdcCfg != 0u);
	}
	prior.scdcPresent = scdcPresent || liveScdcActive;
	prior.odmCombined = odmCombined;
}

// Compute required DISPCLK/DPPCLK floors (kHz) for an HDMI mode switch.
// Halve pixelClockKhz ONLY when 2:1 ODM combine is actually active (Dual-DSC or
// DML-solved partner pipe), never on allowOdmCombine permission alone.
inline void hdmi_switch_clock_floors_khz(const HdmiModePlan &plan,
                                         const HdmiPriorLink &prior,
                                         bool coldStart,
                                         uint32_t *outNeedDispKhz,
                                         uint32_t *outNeedDppKhz,
                                         bool targetOdmCombine = false) {
	const bool geomOdm = (plan.geom != nullptr &&
	                      geom_uses_odm_combine(plan.geom, plan.geom->enableResize));
	const bool targetOdm = plan.dscDualEngine || targetOdmCombine || geomOdm;
	const uint32_t targetClkFloorKhz =
	    targetOdm ? ((plan.pixelClockKhz + 1u) / 2u) : plan.pixelClockKhz;
	const uint32_t priorClkFloorKhz =
	    prior.odmCombined ? ((prior.pixelClockKhz + 1u) / 2u) : prior.pixelClockKhz;
	const uint32_t clockFloorKhz = (!coldStart && priorClkFloorKhz > targetClkFloorKhz)
	                                   ? priorClkFloorKhz
	                                   : targetClkFloorKhz;
	if (outNeedDispKhz) {
		*outNeedDispKhz = static_cast<uint32_t>(
		    (static_cast<uint64_t>(clockFloorKhz) * 105ULL + 99ULL) / 100ULL);
	}
	if (outNeedDppKhz) {
		*outNeedDppKhz = static_cast<uint32_t>(
		    (static_cast<uint64_t>(clockFloorKhz) * 103ULL + 99ULL) / 100ULL);
	}
}

// Return true when a failed FRL switch already rolled back to the exact non-FRL TMDS link
// that a fallback plan would reprogram (same timing, transport, bpc, clock, SCDC config,
// and SDR state), allowing callers to reuse the restored link without a redundant teardown.
inline bool should_skip_redundant_tmds_fallback(bool rolledBack,
                                                bool sameTiming,
                                                bool priorHdr,
                                                const HdmiPriorLink &prior,
                                                const HdmiModePlan &fbPlan) {
	if (!rolledBack || !sameTiming || priorHdr || fbPlan.hdr10) return false;
	if (fbPlan.status != HdmiPlanStatus::Ok || fbPlan.useDsc) return false;
	if (fbPlan.transport == HdmiTransport::None || fbPlan.transport == HdmiTransport::HdmiFrl) {
		return false;
	}
	return prior.transport == fbPlan.transport &&
	       prior.pixelEncoding == fbPlan.pixelEncoding &&
	       prior.bpc == fbPlan.bpc &&
	       prior.pixelClockKhz == fbPlan.pixelClockKhz &&
	       prior.scdcTmdsConfig == fbPlan.scdcTmdsConfig;
}

enum class HdmiSwitchStatus : uint32_t {
	Ok = 0u,
	InvalidArgs,
	SnapshotFailed,
	OtgDisableTimeout,
	ScdcFailed,
	ClockDmubFailed,
	FrlTrainFailed,
	InfoFrameFailed,
	OtgEnableTimeout,
	FifoResyncFailed,
	RateMismatch,
	Underflow,
	ResizeFailed,
};

enum class HdmiFailSubstage : uint8_t {
	None = 0u,
	RaiseClocks,
	DomainPg,
	Snapshot,
	OtgDisable,
	DigBeSetup,
	SymClkLink,
	FrlPclkDmub,
	ScdcWrite,
	TmdsPclkDmub,
	TmdsEncDmub,
	TmdsXmitDmub,
	DccgRead,
	DccgWrite,
	OptcClkEnable,
	OptcClkWait,
	OtgClkEnable,
	OtgClkWait,
	PipeCtrl,
	HdmiCtrlWrite,
	ResizeCrbPlan,
	ResizeCrbCommit,
	ResizeLock,
	ResizeGeometry,
};

constexpr const char *hdmi_fail_substage_name(HdmiFailSubstage s) {
	switch (s) {
	case HdmiFailSubstage::None:            return "none";
	case HdmiFailSubstage::RaiseClocks:     return "raise-clocks";
	case HdmiFailSubstage::DomainPg:        return "domain-pg";
	case HdmiFailSubstage::Snapshot:        return "snapshot";
	case HdmiFailSubstage::OtgDisable:      return "otg-disable";
	case HdmiFailSubstage::DigBeSetup:      return "dig-be";
	case HdmiFailSubstage::SymClkLink:      return "symclk-link";
	case HdmiFailSubstage::FrlPclkDmub:     return "frl-pclk-dmub";
	case HdmiFailSubstage::ScdcWrite:       return "scdc-write";
	case HdmiFailSubstage::TmdsPclkDmub:    return "tmds-pclk-dmub";
	case HdmiFailSubstage::TmdsEncDmub:     return "tmds-enc-dmub";
	case HdmiFailSubstage::TmdsXmitDmub:    return "tmds-xmit-dmub";
	case HdmiFailSubstage::DccgRead:        return "dccg-read";
	case HdmiFailSubstage::DccgWrite:       return "dccg-write";
	case HdmiFailSubstage::OptcClkEnable:   return "optc-clk-en";
	case HdmiFailSubstage::OptcClkWait:     return "optc-clk-wait";
	case HdmiFailSubstage::OtgClkEnable:    return "otg-clk-en";
	case HdmiFailSubstage::OtgClkWait:      return "otg-clk-wait";
	case HdmiFailSubstage::PipeCtrl:        return "pipe-ctrl";
	case HdmiFailSubstage::HdmiCtrlWrite:   return "hdmi-ctrl";
	case HdmiFailSubstage::ResizeCrbPlan:   return "resize-crb-plan";
	case HdmiFailSubstage::ResizeCrbCommit: return "resize-crb-commit";
	case HdmiFailSubstage::ResizeLock:      return "resize-lock";
	case HdmiFailSubstage::ResizeGeometry:  return "resize-geom";
	}
	return "unknown";
}

struct HdmiSwitchResult {
	rdna4cold::Fault fault {};
	HdmiSwitchStatus status { HdmiSwitchStatus::InvalidArgs };
	HdmiFailSubstage failSubstage { HdmiFailSubstage::None };
	HdmiTransport activeTransport { HdmiTransport::None };
	FrlRate trainedFrlRate { FrlRate::None };
	FrlTrainStatus frlTrainStatus { FrlTrainStatus::InvalidArgs };
	FrlTrainDiag frlDiag {};
	uint32_t measuredMilliHz { 0u };
	uint32_t diagReg { 0u };
	uint32_t rateDiagOtgCtrl { 0u };
	uint32_t rateDiagOtgClk { 0u };
	uint32_t rateDiagDtoDiv { 0u };
	uint32_t rateDiagF0 { 0u };
	uint32_t rateDiagF1 { 0u };
	uint32_t rateDiagDtUs { 0u };
	rdna4det::Status crbStatus { rdna4det::kOk };
	bool aviUploaded { false };
	bool hfVsifUploaded { false };
	bool hdrInfoUploaded { false };
	bool dscConfigured { false };
	bool cvtemUploaded { false };
	bool cvtemNewCleared { false };
	bool odmCombined { false };
	uint32_t partnerPipe { rdna4modeset::kNoPartnerPipe };
	bool resized { false };
	bool rolledBack { false };
};

struct HdmiModesetSnapshot {
	bool valid { false };
	uint32_t hTotal, hBlankSE, hSyncA, hSyncACntl, hTimingCntl;
	uint32_t vTotal, vTotalMin, vTotalMax, vBlankSE, vSyncA, vSyncACntl;
	uint32_t vStartup, vUpdate, vReady, pstateReg, otgCtrl, vtgCtrl;
	uint32_t optcDataSrc, optcWidthCtrl, optcMemCfg;
	uint32_t optcDataFmt { 0xFFFFFFFFu };
	uint32_t optcBytesPerPx { 0xFFFFFFFFu };
	uint32_t fmtBitDepth, fmtDynExp, symClkEn;
	uint32_t priorPartner { rdna4modeset::kNoPartnerPipe };
	uint32_t partnerFmtBitDepth { 0xFFFFFFFFu };
	uint32_t partnerFmtDynExp { 0xFFFFFFFFu };
	uint32_t dtbclkPCntl, dpDtoPhase, dpDtoModulo, pixRateDiv, otgPixRateCntl;
	uint32_t digFeCntl, digFeClk, digFeEn, digClkPat, digFifo0, digBeCntl, digStreamMap;
	uint32_t hdmiCtrl, hdmiVbiPktCtrl, hdmiGc, hdmiGen0, hdmiGen1, hdmiGen2, hdmiDbCtrl;
	bool hpoStreamValid { false };
	uint32_t hpoInputMux { 0u };
	uint32_t hpoTbHActiveBlank { 0u };
	uint32_t hpoTbHcActiveBlank { 0u };
	uint32_t hpoTbMode { 0u };
	uint32_t hpoTbPktCtrl { 0u };
	uint32_t hpoTbPixFmt { 0u };
	uint32_t hpoTbVbiPktCtrl1 { 0u };
	uint32_t hpoFifoCtrl0 { 0u };
};

namespace detail {

inline bool upload_vpg_hdmi_packet(const HdmiHw &hw, uint32_t dig, uint32_t slot, const uint8_t pkt[36]) {
	rdna4modeset::Hw msHw {};
	msHw.cookie = hw.cookie;
	msHw.rdSeg = hw.rdSeg;
	msHw.wrSeg = hw.wrSeg;
	msHw.delayUs = hw.delayUs;
	return rdna4modeset::uploadVpgGenericPacket(msHw, dig, slot, pkt);
}

inline bool wait_otg_state(const HdmiHw &hw, uint32_t otgOff, bool wantOn) {
	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t cur = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + otgOff);
		if (cur == 0xFFFFFFFFu) return false;
		const bool isOn = (cur & (1u << 16)) != 0u;
		if (isOn == wantOn) return true;
		if (elapsed >= 50000u) return false;
		// Progressive step releases exclusive display lease once polling exceeds 1 ms.
		const uint32_t step = (elapsed < 1000u) ? 10u : 1000u;
		hw.delayUs(hw.cookie, step);
		elapsed += step;
	}
}

inline bool program_tmds_dmub_clocks(const HdmiHw &hw, const HdmiRoute &route,
                                     uint32_t pixelClockKhz, uint8_t bpc, bool isHdmi,
                                     HdmiFailSubstage *failSubOut = nullptr,
                                     HdmiPixelEncoding pixelEncoding = HdmiPixelEncoding::Rgb444) {
	if (!hw.dmubSubmit || pixelClockKhz == 0u) {
		if (failSubOut) *failSubOut = HdmiFailSubstage::TmdsPclkDmub;
		return false;
	}
	const uint8_t phyId = static_cast<uint8_t>(route.link);
	const uint8_t pllId = rdna4dpms::pll_id_for_index(route.pllIdx);
	const uint8_t encObjId = rdna4dpms::encoder_obj_id_for_phy(phyId);
	const uint8_t encMode = isHdmi ? static_cast<uint8_t>(rdna4dpms::kDigModeHdmiTmds)
	                               : static_cast<uint8_t>(rdna4dpms::kDigModeDviTmds);
	const bool isY420 = isHdmi && (pixelEncoding == HdmiPixelEncoding::YCbCr420);
	const uint32_t tmdsKhz = rdna4hdmi420::tmds_char_rate_khz(pixelClockKhz, bpc, isY420);
	const uint8_t dcRatio = hdmi_deep_color_code(bpc);
	const uint8_t miscInfo = isY420 ? rdna4hdmi420::kDmubPixClkMiscYuv420 : 0u;

	rdna4dpms::DmubCmd pclkCmd {};
	rdna4dpms::build_dmub_set_pixel_clock(&pclkCmd, tmdsKhz, pllId, encObjId, encMode, miscInfo,
	                                      static_cast<uint8_t>(route.otg), dcRatio);
	if (!hw.dmubSubmit(hw.cookie, pclkCmd.dw)) {
		if (failSubOut) *failSubOut = HdmiFailSubstage::TmdsPclkDmub;
		return false;
	}

	rdna4dpms::DmubCmd encCmd {};
	rdna4dpms::build_dmub_encoder_control(&encCmd, static_cast<uint8_t>(route.dig),
	                                      rdna4dpms::kAtomEncStreamSetup, encMode, 4u, tmdsKhz,
	                                      dcRatio, 0u);
	if (!hw.dmubSubmit(hw.cookie, encCmd.dw)) {
		if (failSubOut) *failSubOut = HdmiFailSubstage::TmdsEncDmub;
		return false;
	}

	rdna4dpms::DmubCmd xmitCmd {};
	rdna4dpms::build_dmub_transmitter_control(&xmitCmd, phyId, rdna4dpms::kAtomXmitEnable, encMode, 4u,
	                                          tmdsKhz, static_cast<uint8_t>(route.hpd + 1u),
	                                          static_cast<uint8_t>(1u << route.dig),
	                                          rdna4dpms::kConnObjIdHdmiA, 0u);
	if (!hw.dmubSubmit(hw.cookie, xmitCmd.dw)) {
		if (failSubOut) *failSubOut = HdmiFailSubstage::TmdsXmitDmub;
		return false;
	}
	return true;
}

inline bool reset_and_enable_dig_fifo(const HdmiHw &hw, uint32_t digBase, uint32_t pixPerCycleCode = 0u) {
	const uint32_t cfgBits = (7u << 2) | ((pixPerCycleCode & 3u) << rdna4hdmi420::kDigFifoPixPerCycleShift);
	if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase, 0x37Fu, cfgBits)) return false;
	if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase, 2u, 2u)) return false;
	const uint32_t feClk = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + digBase);
	const bool symOn = (feClk != 0xFFFFFFFFu) && ((feClk & (1u << 11)) != 0u);
	if (symOn) {
		bool done = false;
		for (uint32_t i = 0u; i < kMaxFifoPollIters; ++i) {
			const uint32_t fc = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase);
			if (fc == 0xFFFFFFFFu) return false;
			if ((fc & (1u << 20)) != 0u) {
				done = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!done) return false;
	}
	if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase, 2u, 0u)) return false;
	if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase, 1u, 1u)) return false;
	return true;
}

} // namespace detail

// Execute a runtime HDMI refresh-rate / transport switch on `route`:
//   1. Snapshot live OTG / DIG / HDMI / InfoFrame registers
//   2. Clean OTG blank + disable (AVMUTE -> FIFO/FE off -> OTG disable & wait)
//   3. Reprogram PHY / TMDS clock (+ SCDC scrambling/1:40) or train HDMI 2.1 FRL link
//   4. Program OTG timing, global sync, FMT bit depth, and DIG_HDMI_CONTROL
//   5. Upload CTA-861 AVI + HDR10 Static Metadata InfoFrames into VPG slots 0 & 3
//   6. Re-enable OTG, reconnect DIG FE/BE/SYMCLK, resync FIFO, clear AVMUTE, verify rate & underflow
// On FRL link training failure or any downstream error, rolls back atomically to the snapshot.
inline HdmiSwitchResult switch_hdmi_mode(const HdmiHw &source,
                                         const HdmiRoute &route,
                                         const rdna4edidmodes::DetailedTiming &target,
                                         const HdmiModePlan &plan,
                                         const HdmiPriorLink &prior,
                                         const AviInfoParams &avi,
                                         const rdna4modeset::HdrMeta *hdrMeta = nullptr,
                                         bool verifyFrames = true,
                                         bool coldStart = false,
                                         const rdna4modeset::ModeGeometry *geom = nullptr) {
	HdmiSwitchResult res {};
	if (!source.rdSeg || !source.wrSeg) return res;
	using Guard = rdna4cold::Guard<HdmiHw>;
	Guard guard { source, res.fault };
	HdmiHw hw = source;
	if (coldStart) {
		hw = guard.link_ops();
		if (source.scdcRead) hw.scdcRead = [](void *ctx, uint32_t line, uint8_t reg, uint8_t *dst, uint32_t len) {
			auto &state = *static_cast<Guard *>(ctx);
			return !state.fault.lost && state.source.scdcRead(state.source.cookie, line, reg, dst, len);
		};
		if (source.scdcWrite) hw.scdcWrite = [](void *ctx, uint32_t line, uint8_t reg, const uint8_t *src, uint32_t len) {
			auto &state = *static_cast<Guard *>(ctx);
			return !state.fault.lost && state.source.scdcWrite(state.source.cookie, line, reg, src, len);
		};
		if (source.scdcLastErr) hw.scdcLastErr = [](void *ctx, uint32_t *st, uint32_t *arb, uint32_t *sw) {
			auto &state = *static_cast<Guard *>(ctx);
			state.source.scdcLastErr(state.source.cookie, st, arb, sw);
		};
		if (source.frlPhyOp) hw.frlPhyOp = [](void *ctx, uint32_t action, uint8_t rate, uint8_t ffe, const uint8_t *ltp) {
			auto &state = *static_cast<Guard *>(ctx);
			return !state.fault.lost && state.source.frlPhyOp(state.source.cookie, action, rate, ffe, ltp);
		};
	}
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || !hw.nowUs || !hw.dmubSubmit ||
	    route.otg >= 4u || route.dig >= 4u || route.link >= 4u || route.hpd >= 4u ||
	    plan.status != HdmiPlanStatus::Ok || plan.transport == HdmiTransport::None) {
		res.status = HdmiSwitchStatus::InvalidArgs;
		return res;
	}
	if (plan.transport == HdmiTransport::HdmiFrl && !hw.frlPhyOp) {
		res.status = HdmiSwitchStatus::FrlTrainFailed;
		return res;
	}

	const rdna4modeset::ModeGeometry *effGeom = geom ? geom : plan.geom;
	const bool resizeActive = !coldStart && effGeom != nullptr && effGeom->enableResize;
	const rdna4modeset::ResizeIo rio { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };

	const uint32_t otgOff = route.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t odmOff = route.otg * rdna4modeset::kSeg2OdmStride;
	uint32_t primaryPipe = route.otg;
	if (!coldStart) {
		const uint32_t srcSel = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff);
		if (srcSel != 0u && srcSel != 0xFFFFFFFFu) {
			const uint32_t seg0 = (srcSel >> 16) & 0x0Fu;
			if (seg0 < 4u) primaryPipe = seg0;
		}
	}
	const uint32_t fmtOff = primaryPipe * rdna4modeset::kSeg2FmtStride;
	const uint32_t digBase = route.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t beBase = route.link * rdna4modeset::kSeg2DigStride;
	const uint32_t oppReg = rdna4hdmiauto::kSeg2OppPipe0Control + route.otg * rdna4hdmiauto::kSeg2OppPipeStride;

	const uint32_t digMode = (plan.transport == HdmiTransport::HdmiFrl)
	                             ? rdna4dpms::kDigModeHdmiFrl
	                             : (plan.transport == HdmiTransport::HdmiTmds)
	                                   ? rdna4dpms::kDigModeHdmiTmds
	                                   : rdna4dpms::kDigModeDviTmds;

	const bool activeUseOdm =
	    (plan.transport == HdmiTransport::HdmiFrl && plan.useDsc && plan.dscDualEngine) ||
	    geom_uses_odm_combine(effGeom, resizeActive);

	// 0. Raise DISPCLK/DPPCLK outside display lease before any MMIO write (cold-start and live switches),
	//    holding the higher of prior and target per-pipe clock floors until the new stream is verified.
	if (hw.raiseClocks) {
		uint32_t needDispKhz = 0u;
		uint32_t needDppKhz = 0u;
		hdmi_switch_clock_floors_khz(plan, prior, coldStart, &needDispKhz, &needDppKhz,
		                             activeUseOdm);
		if (!hw.raiseClocks(hw.cookie, needDispKhz, needDppKhz)) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::RaiseClocks;
			return res;
		}
	}

	if (coldStart && !rdna4cold::power_plane(hw, route.otg, res.diagReg)) {
		res.status = HdmiSwitchStatus::SnapshotFailed;
		res.failSubstage = HdmiFailSubstage::DomainPg;
		return res;
	}

	// 1. Capture live register snapshot for atomic rollback (live modesets only).
	//    On coldStart == true, secondary OTG/VTG/OPTC/FMT/DIG/HDMI blocks are still clock-gated
	//    until Steps 2b/3b un-gate them; reading clock-gated DCN 4.01 registers can stall the bus.
	struct SwitchScratch {
		HdmiModesetSnapshot snap;
		rdna4hdmi420::PipeY420Snapshot y420Snap;
		rdna4modeset::ResizeSnapshot resizeSnap;
		struct dcn41_hpo_hdmi_stream_cfg hpoStreamCfg;
		rdna4modeset::DscParams activeDscParams;
	};
#if defined(KERNEL)
	struct ScopedSwitchScratch {
		SwitchScratch *ptr { nullptr };
		~ScopedSwitchScratch() {
			if (ptr) IOFree(ptr, sizeof(SwitchScratch));
		}
	} scratchGuard { static_cast<SwitchScratch *>(IOMalloc(sizeof(SwitchScratch))) };
	if (!scratchGuard.ptr) {
		res.status = HdmiSwitchStatus::SnapshotFailed;
		res.failSubstage = HdmiFailSubstage::Snapshot;
		return res;
	}
	memset(scratchGuard.ptr, 0, sizeof(SwitchScratch));
	scratchGuard.ptr->resizeSnap.prevPartnerPipe = rdna4modeset::kNoPartnerPipe;
	SwitchScratch &sc = *scratchGuard.ptr;
#else
	SwitchScratch sc {};
#endif
	HdmiModesetSnapshot &snap = sc.snap;
	auto rd2 = [&](uint32_t off) -> uint32_t { return hw.rdSeg(hw.cookie, 2u, off); };
	if (!coldStart) {
		snap.hTotal      = rd2(rdna4modeset::kSeg2Otg0HTotal + otgOff);
		snap.hBlankSE    = rd2(rdna4modeset::kSeg2Otg0HBlankSE + otgOff);
		snap.hSyncA      = rd2(rdna4modeset::kSeg2Otg0HSyncA + otgOff);
		snap.hSyncACntl  = rd2(rdna4modeset::kSeg2Otg0HSyncACntl + otgOff);
		snap.hTimingCntl = rd2(rdna4modeset::kSeg2Otg0HTimingCntl + otgOff);
		snap.vTotal      = rd2(rdna4modeset::kSeg2Otg0VTotal + otgOff);
		snap.vTotalMin   = rd2(rdna4modeset::kSeg2Otg0VTotalMin + otgOff);
		snap.vTotalMax   = rd2(rdna4modeset::kSeg2Otg0VTotalMax + otgOff);
		snap.vBlankSE    = rd2(rdna4modeset::kSeg2Otg0VBlankSE + otgOff);
		snap.vSyncA      = rd2(rdna4modeset::kSeg2Otg0VSyncA + otgOff);
		snap.vSyncACntl  = rd2(rdna4modeset::kSeg2Otg0VSyncACntl + otgOff);
		snap.vStartup    = rd2(rdna4modeset::kSeg2Otg0VStartup + otgOff);
		snap.vUpdate     = rd2(rdna4modeset::kSeg2Otg0VUpdate + otgOff);
		snap.vReady      = rd2(rdna4modeset::kSeg2Otg0VReady + otgOff);
		snap.pstateReg   = rd2(rdna4modeset::kSeg2Otg0PstateReg + otgOff);
		snap.otgCtrl     = rd2(rdna4modeset::kSeg2Otg0Control + otgOff);
		snap.vtgCtrl       = rd2(rdna4modeset::kSeg2Vtg0Control + route.otg);
		snap.optcDataSrc   = rd2(rdna4modeset::kSeg2OptcDataSrcSel + odmOff);
		snap.optcWidthCtrl = rd2(rdna4modeset::kSeg2OptcWidthCtrl + odmOff);
		snap.optcMemCfg    = rd2(rdna4modeset::kSeg2OptcMemCfg + odmOff);
		snap.optcDataFmt   = rd2(rdna4modeset::kSeg2OptcDataFmt + odmOff);
		snap.optcBytesPerPx = rd2(rdna4modeset::kSeg2OptcBytesPerPx + odmOff);
		snap.fmtBitDepth = rd2(rdna4modeset::kSeg2Fmt0BitDepthCntl + fmtOff);
		snap.fmtDynExp   = rd2(rdna4modeset::kSeg2Fmt0DynExpCntl + fmtOff);
		snap.priorPartner = rdna4modeset::kNoPartnerPipe;
		snap.partnerFmtBitDepth = 0xFFFFFFFFu;
		snap.partnerFmtDynExp   = 0xFFFFFFFFu;
		if (snap.optcDataSrc != 0xFFFFFFFFu) {
			const uint32_t numSeg = snap.optcDataSrc & 3u;
			const uint32_t seg1 = (snap.optcDataSrc >> 20u) & 0xFu;
			if (numSeg >= 1u && seg1 < rdna4det::kNumPipes && seg1 != primaryPipe) {
				snap.priorPartner = seg1;
				const uint32_t pFmtOff = seg1 * rdna4modeset::kSeg2FmtStride;
				snap.partnerFmtBitDepth = rd2(rdna4modeset::kSeg2Fmt0BitDepthCntl + pFmtOff);
				snap.partnerFmtDynExp   = rd2(rdna4modeset::kSeg2Fmt0DynExpCntl + pFmtOff);
			}
		}
		snap.symClkEn    = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1SymClkAClkEn + route.dig);
		snap.dtbclkPCntl = hw.rdSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl);
		snap.dpDtoPhase  = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1DpDto0Phase + route.otg * 4u);
		snap.dpDtoModulo = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u);
		snap.pixRateDiv  = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1OtgPixRateDiv);
		snap.otgPixRateCntl = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u);
		snap.digFeCntl   = rd2(rdna4modeset::kSeg2Dig0FeCntl + digBase);
		snap.digFeClk    = rd2(rdna4modeset::kSeg2Dig0FeClkCntl + digBase);
		snap.digFeEn     = rd2(rdna4modeset::kSeg2Dig0FeEnCntl + digBase);
		snap.digClkPat   = rd2(rdna4modeset::kSeg2Dig0ClockPattern + digBase);
		snap.digFifo0    = rd2(rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase);
		snap.digBeCntl   = rd2(rdna4modeset::kSeg2Dig0BeCntl + beBase);
		snap.digStreamMap = rd2(rdna4modeset::kSeg2Dig0StreamMap + route.dig);
		snap.hdmiCtrl       = rd2(kSeg2Dig0HdmiControl + digBase);
		snap.hdmiVbiPktCtrl = rd2(kSeg2Dig0HdmiVbiPktCtrl + digBase);
		snap.hdmiGc         = rd2(kSeg2Dig0HdmiGc + digBase);
		snap.hdmiGen0    = rd2(kSeg2Dig0HdmiGenPktCtrl0 + digBase);
		snap.hdmiGen1    = rd2(kSeg2Dig0HdmiGenPktCtrl1 + digBase);
		snap.hdmiGen2    = rd2(kSeg2Dig0HdmiGenPktCtrl2 + digBase);
		snap.hdmiDbCtrl  = rd2(kSeg2Dig0HdmiDbCtrl + digBase);

		if (snap.hTotal == 0xFFFFFFFFu || snap.vTotal == 0xFFFFFFFFu || snap.otgCtrl == 0xFFFFFFFFu ||
		    snap.hdmiCtrl == 0xFFFFFFFFu || snap.digFeCntl == 0xFFFFFFFFu) {
			res.status = HdmiSwitchStatus::SnapshotFailed;
			res.failSubstage = HdmiFailSubstage::Snapshot;
			return res;
		}
		rdna4hdmi420::capture_pipe_y420_snapshot(hw, primaryPipe, route.otg, &sc.y420Snap);
		if (prior.transport == HdmiTransport::HdmiFrl) {
			const uint32_t seClk = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL);
			if (seClk != 0xFFFFFFFFu && (seClk & DCN41_HDMI_SE_CLK_EN_MASK) != 0u) {
				snap.hpoInputMux        = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_STREAM_ENC_INPUT_MUX_CTRL);
				snap.hpoTbHActiveBlank  = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_TB_ENC_H_ACTIVE_BLANK);
				snap.hpoTbHcActiveBlank = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK);
				snap.hpoTbMode          = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_TB_ENC_MODE);
				snap.hpoTbPktCtrl       = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_TB_ENC_PACKET_CONTROL);
				snap.hpoTbPixFmt        = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT);
				snap.hpoTbVbiPktCtrl1   = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL1);
				snap.hpoFifoCtrl0       = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0);
				snap.hpoStreamValid = (snap.hpoInputMux != 0xFFFFFFFFu &&
				                       snap.hpoTbHActiveBlank != 0xFFFFFFFFu &&
				                       snap.hpoTbPixFmt != 0xFFFFFFFFu &&
				                       snap.hpoFifoCtrl0 != 0xFFFFFFFFu);
			}
		}
		snap.valid = true;
	}
	const bool isY420 = (plan.transport == HdmiTransport::HdmiTmds) &&
	                    (plan.pixelEncoding == HdmiPixelEncoding::YCbCr420);
	const bool priorWasY420 = !coldStart &&
	                          (prior.pixelEncoding == HdmiPixelEncoding::YCbCr420 ||
	                           (sc.y420Snap.valid && sc.y420Snap.optcDataFmt != 0xFFFFFFFFu &&
	                            (sc.y420Snap.optcDataFmt & rdna4hdmi420::kOptcDataFmtMask) == 2u));

	rdna4modeset::ResizeSnapshot &resizeSnap = sc.resizeSnap;
	rdna4det::CrbPlan crb {};
	const bool programCrb = resizeActive && effGeom->detSegsPrimary > 0u;
	uint32_t priorPartner = rdna4modeset::kNoPartnerPipe;
	if (!coldStart && snap.optcDataSrc != 0xFFFFFFFFu) {
		const uint32_t numSeg = snap.optcDataSrc & 3u;
		const uint32_t seg1 = (snap.optcDataSrc >> 20u) & 0xFu;
		if (numSeg >= 1u && seg1 < rdna4det::kNumPipes && seg1 != primaryPipe) {
			priorPartner = seg1;
		}
	}
	uint32_t targetPartner = rdna4modeset::kNoPartnerPipe;
	if (resizeActive) {
		if (!programCrb || !effGeom->hubpRegsPrimary || !effGeom->ttuPrimary) {
			res.status = HdmiSwitchStatus::ResizeFailed;
			res.failSubstage = HdmiFailSubstage::ResizeCrbPlan;
			res.crbStatus = rdna4det::kSkippedBudget;
			return res;
		}
		rdna4modeset::captureResizeSnapshot(rio, route.otg, snap.optcDataSrc, &resizeSnap, primaryPipe);
		if (!resizeSnap.valid) {
			res.status = HdmiSwitchStatus::SnapshotFailed;
			res.failSubstage = HdmiFailSubstage::Snapshot;
			return res;
		}
		if (resizeSnap.wasOdmCombine && resizeSnap.prevPartnerPipe < rdna4det::kNumPipes &&
		    resizeSnap.prevPartnerPipe != primaryPipe) {
			priorPartner = resizeSnap.prevPartnerPipe;
		}
	}
	if (activeUseOdm) {
		if (effGeom && effGeom->partnerPipe < rdna4det::kNumPipes &&
		    effGeom->partnerPipe != primaryPipe) {
			targetPartner = effGeom->partnerPipe;
		} else {
			targetPartner = rdna4modeset::selectFreePartnerPipe(rio, route.otg, priorPartner, primaryPipe);
		}
		if (targetPartner >= rdna4det::kNumPipes || targetPartner == primaryPipe) {
			res.status = HdmiSwitchStatus::ResizeFailed;
			res.failSubstage = HdmiFailSubstage::ResizeCrbPlan;
			res.crbStatus = rdna4det::kSkippedBudget;
			return res;
		}
	}
	if (resizeActive && programCrb) {
		if (activeUseOdm && effGeom->detSegsPartner > 0u) {
			uint32_t dets[rdna4det::kNumPipes] {};
			dets[primaryPipe] = effGeom->detSegsPrimary;
			dets[targetPartner] = effGeom->detSegsPartner;
			const uint32_t odmMask = (1u << primaryPipe) | (1u << targetPartner);
			crb = rdna4det::plan_crb_distribution(odmMask, effGeom->compbufSegs, dets);
		} else {
			crb = rdna4det::plan_single_pipe_crb(primaryPipe, effGeom->compbufSegs, effGeom->detSegsPrimary);
		}
		if (resizeSnap.crbCaptured && crb.status == rdna4det::kOk) {
			const uint32_t siblingMask = rdna4det::collect_live_peer_hubp_mask(rd2, route.otg);
			uint32_t siblingDetTotal = 0u;
			for (uint32_t pipe = 0u; pipe < rdna4det::kNumPipes; ++pipe) {
				if (pipe != primaryPipe && (!activeUseOdm || pipe != targetPartner) &&
				    (siblingMask & (1u << pipe)) != 0u) {
					crb.detSegs[pipe] = resizeSnap.detSegs[pipe];
					siblingDetTotal += crb.detSegs[pipe];
				}
			}
			// Single-stream DML 2.1 fills the entire 21-segment CRB budget. When a sibling pipe
			// (including any sibling 2:1 ODM partner) is live, preserve its DET verbatim and trim
			// primary/partner DET (symmetrically for 2:1 ODM) and compbuf to fit <= 21.
			if (siblingDetTotal > 0u) {
				const bool isOdm = activeUseOdm && targetPartner < rdna4det::kNumPipes;
				const uint32_t hardMinOwn = isOdm ? (2u * rdna4det::kMinDmlDetSegs) : rdna4det::kMinDmlDetSegs;
				const uint32_t prefCap = isOdm ? (2u * rdna4det::kDisp2DetSegs) : rdna4det::kDisp2DetSegs;
				const uint32_t reqOwn = isOdm
				                            ? (crb.detSegs[primaryPipe] + crb.detSegs[targetPartner])
				                            : crb.detSegs[primaryPipe];
				const uint32_t minOwnDet = (reqOwn < prefCap)
				                               ? ((reqOwn > hardMinOwn) ? reqOwn : hardMinOwn)
				                               : prefCap;
				if (crb.compbufSegs > 1u &&
				    crb.compbufSegs + siblingDetTotal + minOwnDet > rdna4det::kHardwareCrbBudgetSegs) {
					const uint32_t targetComp =
					    (siblingDetTotal + minOwnDet < rdna4det::kHardwareCrbBudgetSegs)
					        ? (rdna4det::kHardwareCrbBudgetSegs - siblingDetTotal - minOwnDet)
					        : 1u;
					crb.compbufSegs = (targetComp >= 1u) ? targetComp : 1u;
				}
				const uint32_t usedFixed = crb.compbufSegs + siblingDetTotal;
				const uint32_t avail = (usedFixed < rdna4det::kHardwareCrbBudgetSegs)
				                           ? (rdna4det::kHardwareCrbBudgetSegs - usedFixed)
				                           : 0u;
				if (activeUseOdm && targetPartner < rdna4det::kNumPipes) {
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
			uint32_t mask = 0u;
			for (uint32_t pipe = 0u; pipe < rdna4det::kNumPipes; ++pipe) {
				if (crb.detSegs[pipe] != 0u) mask |= (1u << pipe);
			}
			crb = rdna4det::plan_crb_distribution(mask, crb.compbufSegs, crb.detSegs);
		}
		if (crb.status != rdna4det::kOk || !resizeSnap.crbCaptured) {
			res.status = HdmiSwitchStatus::ResizeFailed;
			res.failSubstage = HdmiFailSubstage::ResizeCrbPlan;
			res.crbStatus = resizeSnap.crbCaptured ? crb.status : rdna4det::kIoError;
			return res;
		}
	}

	rdna4modeset::TimingRegs tr {};
	const uint32_t seedVUpdate = coldStart ? 0u : snap.vUpdate;
	const uint32_t seedVReady  = coldStart ? 0u : snap.vReady;
	const uint32_t dtoModuloHz = rdna4modeset::resolveDpDtoModuloHz(hw.dpRefClkHz, 0u);
	if (!rdna4modeset::computeTimingRegs(target, dtoModuloHz, seedVUpdate, seedVReady, &tr)) {
		res.status = HdmiSwitchStatus::InvalidArgs;
		return res;
	}
	const bool applyGlobalSync =
	    (resizeActive || coldStart || plan.detachedPlane) &&
	    effGeom && effGeom->globalSync && effGeom->globalSync->vstartupLines > 0u;
	if (applyGlobalSync) {
		const rdna4dml::GlobalSync &gs = *effGeom->globalSync;
		tr.vStartup = gs.vstartupLines & 0x3FFu;
		tr.vUpdate  = (gs.vupdateOffsetPixels & 0xFFFFu) | ((gs.vupdateWidthPixels & 0x3FFu) << 16);
		tr.vReady   = gs.vreadyOffsetPixels & 0x3FFFu;
		const uint32_t vBlankStart = tr.vBlankSE & 0x7FFFu;
		const uint32_t fp2 = (gs.vstartupLines > tr.vBlankEnd + 1u)
		                         ? (gs.vstartupLines - (tr.vBlankEnd + 1u))
		                         : 1u;
		tr.vtgCtrl = (vBlankStart << 16) | (fp2 & 0x7FFFu);
		const uint32_t pstateBase = (!coldStart && snap.pstateReg != 0xFFFFFFFFu) ? snap.pstateReg : 0u;
		if (gs.pstateKeepoutStartLines > 0u) {
			tr.pstateReg = (pstateBase & ~0x7FFFu) | (gs.pstateKeepoutStartLines & 0x7FFFu);
		} else {
			tr.pstateReg = (pstateBase & ~0x7FFFu) | (tr.pstateReg & 0x7FFFu);
		}
	}

	const uint32_t wantMilliHz = target.refreshMilliHz();
	auto waitOtgMask = [&](uint32_t reg, uint32_t mask, uint32_t want, uint32_t budgetUs) -> bool {
		uint32_t elapsed = 0u;
		for (;;) {
			const uint32_t val = rd2(reg + otgOff);
			if (val == 0xFFFFFFFFu) return false;
			if ((val & mask) == want) return true;
			if (elapsed >= budgetUs) return false;
			const uint32_t step = (elapsed < 1000u) ? 10u : 1000u;
			hw.delayUs(hw.cookie, step);
			elapsed += step;
		}
	};

	rdna4cold::DioClocks dio {};
	struct dcn41_hdmi_frl_io frlIo { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };
	rdna4modeset::Hw msHw {};
	msHw.cookie = hw.cookie;
	msHw.rdSeg = hw.rdSeg;
	msHw.wrSeg = hw.wrSeg;
	msHw.delayUs = hw.delayUs;
	struct dcn41_hpo_hdmi_stream_cfg &hpoStreamCfg = sc.hpoStreamCfg;
	rdna4modeset::DscParams &activeDscParams = sc.activeDscParams;
	bool touchedDigFe = false;
	bool touchedOtg = false;
	bool touchedScdc = false;
	bool touchedDmubPhy = false;
	bool touchedDccg = false;
	uint32_t addedGate3Mask = 0u;
	uint32_t addedGate5Bit = 0u;
	bool touchedOptcClk = false;
	bool touchedOptcSrc = false;
	bool touchedOtgClk = false;
	bool touchedOpp = false;
	bool touchedVtg = false;
	bool crbTouched = false;
	bool touchedHpoClocks = false;
	bool touchedHpoStream = false;
	bool touchedHpoDsc = false;
	bool partnerTouched = false;
	bool odmTouched = false;
	const bool newPartner = activeUseOdm && (targetPartner != priorPartner);
	bool touchedDto = false;
	bool touchedFrlPhy = false;
	bool touchedY420Dccg = false;
	bool touchedY420Pipe = false;
	bool gatedLiveOtgClocks = false;
	const uint32_t dtoDivShift = 1u + route.otg * 5u;
	const uint32_t dtoDivMask = 0x0Fu << dtoDivShift;
	const uint32_t dtbShift = route.otg * 3u;
	const uint32_t dtbMask = 0x7u << dtbShift;
	uint32_t origPixRateDiv = coldStart ? 0xFFFFFFFFu : snap.pixRateDiv;
	uint32_t origDtbclkPCntl = coldStart ? 0xFFFFFFFFu : snap.dtbclkPCntl;

	auto enableLiveOtgOptcClocks = [&]() -> bool {
		if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2OptcInClkCtrl + odmOff, 3u, 3u)) return false;
		bool optcOn = false;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = rd2(rdna4modeset::kSeg2OptcInClkCtrl + odmOff);
			if (r == 0xFFFFFFFFu) return false;
			if ((r & 4u) != 0u) {
				optcOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!optcOn) return false;
		if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0ClkCtrl + otgOff, 3u, 3u)) return false;
		bool otgOn = false;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = rd2(rdna4modeset::kSeg2Otg0ClkCtrl + otgOff);
			if (r == 0xFFFFFFFFu) return false;
			if ((r & (1u << 8)) != 0u) {
				otgOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!otgOn) return false;
		gatedLiveOtgClocks = false;
		return true;
	};

	auto rollback = [&]() {
		if (res.fault.lost) return;
		res.rolledBack = true;
		res.resized = false;
		res.dscConfigured = false;
		res.cvtemUploaded = false;
		res.cvtemNewCleared = false;
		res.odmCombined = false;
		res.partnerPipe = rdna4modeset::kNoPartnerPipe;
		if (resizeActive) {
			(void)rdna4modeset::dpgSetBlank(rio, primaryPipe, true);
		}
		if (touchedHpoStream) {
			rdna4hdmifrl::disable_hdmi_hpo_dsc_emp(&frlIo);
			(void)dcn41_hpo_hdmi_stream_disable(&frlIo, route.otg);
		}
		if (touchedHpoDsc) {
			(void)rdna4hdmifrl::configure_hdmi_hpo_dsc(
			    msHw, primaryPipe, route.otg, false, nullptr, activeUseOdm, targetPartner);
		}
		if (coldStart && partnerTouched && newPartner && targetPartner < rdna4det::kNumPipes) {
			if (plan.detachedPlane) {
				(void)safe_wr(hw, 2u,
				              rdna4modeset::kSeg2Dpg0Control + targetPartner * rdna4modeset::kSeg2DpgStride,
				              0u);
				(void)safe_rmw(hw, 2u,
				               rdna4modeset::kSeg2OppPipe0Control + targetPartner * rdna4modeset::kSeg2OppPipeStride,
				               1u, 0u);
			} else {
				rdna4modeset::disableOdmPartnerPipe(rio, targetPartner);
			}
		}
		bool frlPhyDisabledInRollback = false;
		if (touchedHpoClocks) {
			// Always disable FRL link encoder / char clocks / PHY BEFORE gating off HPO stream clocks
			// so no Seg3 register access or HDMICHARCLK mux ever observes a disabled PHY.
			if (touchedFrlPhy && plan.transport == HdmiTransport::HdmiFrl && hw.frlPhyOp) {
				uint8_t zeros[4] {};
				(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
				frlPhyDisabledInRollback = true;
			}
			if (!frlPhyDisabledInRollback) {
				(void)dcn41_hpo_hdmi_link_disable(&frlIo);
			}
			(void)dcn41_hpo_hdmi_disable_clocks(&frlIo, route.otg, route.link);
		}
		// Ensure OTG is stopped while restoring prior clocks/timing; on cold-start never read
		// or touch unclocked DIG FE or OTG blocks that were not enabled yet, and use immediate
		// disable (point=2) if OTG was activated.
		if (!coldStart || touchedDigFe) {
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase, 1u, 0u);
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FeEnCntl + digBase, 1u, 0u);
		}
		if (!coldStart || touchedOtg) {
			const uint32_t otgNow = rd2(rdna4modeset::kSeg2Otg0Control + otgOff);
			if (otgNow != 0xFFFFFFFFu && (otgNow & (1u | (1u << 16))) != 0u) {
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0Control + otgOff, 0x301u, 2u << 8);
				(void)detail::wait_otg_state(hw, otgOff, false);
			}
		}

		if (coldStart) {
			// Cold-start rollback disables secondary PHY/clocks/DCCG/OPTC/OTG/OPP/VTG
			// instead of re-enabling a link that was inactive before bringup.
			if (touchedScdc && hw.scdcWrite) {
				const uint8_t zero = 0u;
				(void)hw.scdcWrite(hw.cookie, route.ddcLine, kScdcTmdsConfig, &zero, 1u);
				if (plan.transport == HdmiTransport::HdmiFrl) {
					(void)hw.scdcWrite(hw.cookie, route.ddcLine, kScdcConfig1, &zero, 1u);
				}
			}
			if (touchedVtg) {
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff, 0u);
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Vtg0Control + route.otg, 1u << 31, 0u);
			}
			if (touchedY420Pipe) {
				(void)rdna4hdmi420::program_mpc_output_csc(hw, primaryPipe, false, false);
				(void)rdna4hdmi420::program_opp_fmt_y420(hw, primaryPipe, false, 8u);
				(void)rdna4hdmi420::program_optc_y420(hw, route.otg, false, false);
			}
			if (touchedY420Dccg) {
				(void)rdna4hdmi420::program_dccg_tmds_pixel_rate_div(hw, route.otg, false);
			}
			if (touchedOpp) {
				(void)safe_rmw(hw, 2u, oppReg, 1u, 0u);
			}
			if (touchedOtgClk) {
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0ClkCtrl + otgOff, 3u, 0u);
			}
			if (touchedOptcSrc) {
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, 0xFFFF0000u);
			}
			if (touchedOptcClk) {
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2OptcInClkCtrl + odmOff, 3u, 0u);
			}
			if (touchedDccg) {
				if (addedGate5Bit != 0u) {
					(void)safe_rmw(hw, 1u, rdna4hdmiauto::kSeg1DccgGateDisable5, addedGate5Bit, 0u);
				}
				if (addedGate3Mask != 0u) {
					(void)safe_rmw(hw, 2u, rdna4hdmiauto::kSeg2DccgGateDisable3, addedGate3Mask, 0u);
				}
			}
			if (touchedDto) {
				(void)safe_rmw(hw, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u, 0x1090u, 0u);
				if (origPixRateDiv != 0xFFFFFFFFu) {
					(void)safe_rmw(hw, 1u, rdna4modeset::kSeg1OtgPixRateDiv, dtoDivMask, origPixRateDiv & dtoDivMask);
				}
				(void)safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Phase + route.otg * 4u, 0u);
				(void)safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u, 0u);
			}
			if (touchedHpoClocks && origDtbclkPCntl != 0xFFFFFFFFu) {
				(void)safe_rmw(hw, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl, dtbMask, origDtbclkPCntl & dtbMask);
			}
			if (touchedDigFe) {
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0StreamMap + route.dig, 7u, 0u);
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + digBase, 0x10u, 0u);
			}
			dio.restore(hw, route.link, route.dig);
			if (touchedDmubPhy) {
				if (plan.transport == HdmiTransport::HdmiFrl && hw.frlPhyOp) {
					if (!frlPhyDisabledInRollback) {
						uint8_t zeros[4] {};
						(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
					}
				} else {
					const uint8_t phyId = static_cast<uint8_t>(route.link);
					const uint8_t encMode = (plan.transport == HdmiTransport::HdmiTmds)
					                            ? static_cast<uint8_t>(rdna4dpms::kDigModeHdmiTmds)
					                            : static_cast<uint8_t>(rdna4dpms::kDigModeDviTmds);
					rdna4dpms::DmubCmd xmitOff {};
					rdna4dpms::build_dmub_transmitter_control(
					    &xmitOff, phyId, rdna4dpms::kAtomXmitDisable, encMode, 4u, 0u,
					    static_cast<uint8_t>(route.hpd + 1u), 0u,
					    rdna4dpms::kConnObjIdHdmiA, 0u);
					(void)hw.dmubSubmit(hw.cookie, xmitOff.dw);
				}
			}
			res.rolledBack = !res.fault.lost;
			res.activeTransport = HdmiTransport::None;
			return;
		}

		// Restore DCCG DP_DTO / DTBCLK_P slice for this OTG without disturbing sibling OTGs.
		if (touchedDto) {
			if (snap.otgPixRateCntl != 0xFFFFFFFFu) {
				(void)safe_wr(hw, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u, snap.otgPixRateCntl);
			} else {
				(void)safe_rmw(hw, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u, 0x1090u, 0u);
			}
			if (snap.pixRateDiv != 0xFFFFFFFFu) {
				(void)safe_rmw(hw, 1u, rdna4modeset::kSeg1OtgPixRateDiv, dtoDivMask, snap.pixRateDiv & dtoDivMask);
			}
			if (snap.dpDtoPhase != 0xFFFFFFFFu) {
				(void)safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Phase + route.otg * 4u, snap.dpDtoPhase);
			}
			if (snap.dpDtoModulo != 0xFFFFFFFFu) {
				(void)safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u, snap.dpDtoModulo);
			}
		}
		if (touchedHpoClocks && snap.dtbclkPCntl != 0xFFFFFFFFu) {
			(void)safe_rmw(hw, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl, dtbMask, snap.dtbclkPCntl & dtbMask);
		}

		// Undo a DIG back end enabled by this change (no-op otherwise).
		dio.restore(hw, route.link, route.dig);

		// Disable failed FRL PHY cleanly before restoring prior SCDC & TMDS/FRL PHY.
		if (touchedFrlPhy && !frlPhyDisabledInRollback &&
		    plan.transport == HdmiTransport::HdmiFrl && hw.frlPhyOp) {
			uint8_t zeros[4] {};
			(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
		}

		// Restore SCDC & previous PHY transport (TMDS or previous FRL rate).
		if (prior.scdcPresent && hw.scdcWrite) {
			const uint8_t cfg1 = (prior.transport == HdmiTransport::HdmiFrl)
			                         ? frl_rate_code(prior.frlRate)
			                         : 0u;
			(void)hw.scdcWrite(hw.cookie, route.ddcLine, kScdcConfig1, &cfg1, 1u);
			(void)hw.scdcWrite(hw.cookie, route.ddcLine, kScdcTmdsConfig, &prior.scdcTmdsConfig, 1u);
		}
		bool phyRestored = true;
		if (touchedDmubPhy || touchedFrlPhy) {
			if (prior.transport == HdmiTransport::HdmiFrl && hw.frlPhyOp && prior.frlRate != FrlRate::None) {
				if (touchedHpoClocks) {
					(void)dcn41_hpo_hdmi_enable_stream_clocks(&frlIo, route.otg);
				}
				uint8_t zeros[4] {};
				phyRestored = hw.frlPhyOp(hw.cookie, 1u, frl_rate_code(prior.frlRate), 0u, zeros);
				if (phyRestored) {
					(void)hw.frlPhyOp(hw.cookie, 3u, frl_rate_code(prior.frlRate), 0u, zeros);
				}
			} else if (prior.pixelClockKhz > 0u) {
				phyRestored = detail::program_tmds_dmub_clocks(
				    hw, route, prior.pixelClockKhz, prior.bpc,
				    prior.transport == HdmiTransport::HdmiTmds, nullptr, prior.pixelEncoding);
			} else {
				// Never report rolledBack=true when the TMDS PHY was reprogrammed and
				// the prior clock was unknown so PHY restoration was skipped.
				phyRestored = false;
			}
		}
		if (gatedLiveOtgClocks) {
			(void)enableLiveOtgOptcClocks();
		}
		if (touchedY420Dccg || touchedY420Pipe) {
			rdna4hdmi420::restore_pipe_y420_snapshot(hw, primaryPipe, route.otg, sc.y420Snap);
		}

		// Restore OTG timing, FMT, DIG, and HDMI registers.
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HTotal + otgOff, snap.hTotal);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HBlankSE + otgOff, snap.hBlankSE);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HSyncA + otgOff, snap.hSyncA);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HSyncACntl + otgOff, snap.hSyncACntl);
		if (snap.hTimingCntl != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff, snap.hTimingCntl);
		}
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VTotal + otgOff, snap.vTotal);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VTotalMin + otgOff, snap.vTotalMin);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VTotalMax + otgOff, snap.vTotalMax);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VBlankSE + otgOff, snap.vBlankSE);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VSyncA + otgOff, snap.vSyncA);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VSyncACntl + otgOff, snap.vSyncACntl);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VStartup + otgOff, snap.vStartup);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VUpdate + otgOff, snap.vUpdate);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VReady + otgOff, snap.vReady);
		if (resizeActive && snap.pstateReg != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0PstateReg + otgOff, snap.pstateReg);
		}
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Vtg0Control + route.otg, snap.vtgCtrl);
		if (snap.fmtBitDepth != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + fmtOff, snap.fmtBitDepth);
		}
		if (snap.fmtDynExp != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0DynExpCntl + fmtOff, snap.fmtDynExp);
		}
		if (snap.priorPartner < rdna4det::kNumPipes && snap.priorPartner != primaryPipe) {
			const uint32_t pFmtOff = snap.priorPartner * rdna4modeset::kSeg2FmtStride;
			if (snap.partnerFmtBitDepth != 0xFFFFFFFFu) {
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + pFmtOff, snap.partnerFmtBitDepth);
			}
			if (snap.partnerFmtDynExp != 0xFFFFFFFFu) {
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0DynExpCntl + pFmtOff, snap.partnerFmtDynExp);
			}
		}
		if (snap.symClkEn != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 1u, rdna4modeset::kSeg1SymClkAClkEn + route.dig, snap.symClkEn);
		}
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiControl + digBase, snap.hdmiCtrl);
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiVbiPktCtrl + digBase, snap.hdmiVbiPktCtrl);
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiGenPktCtrl0 + digBase, snap.hdmiGen0);
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiGenPktCtrl1 + digBase, snap.hdmiGen1);
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiGenPktCtrl2 + digBase, snap.hdmiGen2);
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiDbCtrl + digBase, snap.hdmiDbCtrl);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Dig0ClockPattern + digBase, snap.digClkPat);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Dig0BeCntl + beBase, snap.digBeCntl);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Dig0FeCntl + digBase,
		              (snap.digFeCntl & ~7u) | (route.otg & 7u));
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + digBase, snap.digFeClk);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Dig0FeEnCntl + digBase, snap.digFeEn);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Dig0StreamMap + route.dig,
		              (snap.digStreamMap & ~7u) | (route.link & 7u));
		// Always restore OPTC topology (memory banks, width, data format, and source select)
		// before re-enabling OTG so resize rollbacks never leave a leaked ODM partner mapped.
		if ((touchedHpoDsc || odmTouched) && snap.optcDataFmt != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataFmt + odmOff, snap.optcDataFmt);
		}
		if ((touchedHpoDsc || odmTouched) && snap.optcBytesPerPx != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcBytesPerPx + odmOff, snap.optcBytesPerPx);
		}
		if (snap.optcMemCfg != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcMemCfg + odmOff, snap.optcMemCfg & 0xFFFFu);
		}
		if (snap.optcWidthCtrl != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcWidthCtrl + odmOff, snap.optcWidthCtrl);
		}
		if (snap.optcDataSrc != 0xFFFFFFFFu) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, snap.optcDataSrc);
		}
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0Control + otgOff, snap.otgCtrl);
		bool otgRestored = true;
		if ((snap.otgCtrl & 1u) != 0u) {
			otgRestored = detail::wait_otg_state(hw, otgOff, true);
		}
		// Restore CRB/DET while OTG is ticking and partner clocks are still alive, then disable
		// any newly enabled ODM partner pipe so partner HUBP/DET is never leaked active.
		if (crbTouched) {
			(void)rdna4modeset::restoreResizeCrb(rio, resizeSnap, 50000u);
		}
		if (partnerTouched && newPartner && targetPartner < rdna4det::kNumPipes) {
			if (plan.detachedPlane) {
				(void)safe_wr(hw, 2u,
				              rdna4modeset::kSeg2Dpg0Control + targetPartner * rdna4modeset::kSeg2DpgStride,
				              0u);
				(void)safe_rmw(hw, 2u,
				               rdna4modeset::kSeg2OppPipe0Control + targetPartner * rdna4modeset::kSeg2OppPipeStride,
				               1u, 0u);
			} else {
				rdna4modeset::disableOdmPartnerPipe(rio, targetPartner);
			}
		}
		if (resizeActive && resizeSnap.valid) {
			if (resizeSnap.otgGlobalCtrl2 != 0xFFFFFFFFu) {
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0GlobalCtrl2 + otgOff,
				              (resizeSnap.otgGlobalCtrl2 & ~rdna4modeset::kOtgMasterLockSelMask) |
				              ((route.otg & 7u) << rdna4modeset::kOtgMasterLockSelShift));
			}
			const bool locked = safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0MasterLock + otgOff, 1u) &&
			                    waitOtgMask(rdna4modeset::kSeg2Otg0MasterLock,
			                                rdna4modeset::kOtgLockStatusMask,
			                                rdna4modeset::kOtgLockStatusMask, 25000u);
			if (locked) {
				(void)rdna4modeset::restoreResizeSnapshotLocked(rio, resizeSnap, /*restoreRoute=*/odmTouched);
			}
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0MasterLock + otgOff, 0u);
			const bool updDone = waitOtgMask(rdna4modeset::kSeg2Otg0PipeUpd,
			                                 rdna4modeset::kOtgUpdatePendingMask, 0u, 50000u);
			if (!locked || !updDone) {
				// Always unblank DPG on rollback even if OTG_MASTER_UPDATE_LOCK or VUPDATE timed out.
				const uint32_t dpgVal = (resizeSnap.dpgCtrl != 0xFFFFFFFFu) ? resizeSnap.dpgCtrl : 0u;
				(void)rdna4modeset::resizeWr(
				    rio, 2u, rdna4modeset::kSeg2Dpg0Control + primaryPipe * rdna4modeset::kSeg2DpgStride,
				    dpgVal);
			}
			if (resizeSnap.otgGlobalCtrl2 != 0xFFFFFFFFu) {
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0GlobalCtrl2 + otgOff, resizeSnap.otgGlobalCtrl2);
			}
		}
		if (prior.transport == HdmiTransport::HdmiFrl) {
			if (snap.hpoStreamValid) {
				constexpr uint32_t kHpoPollIters = 2000u;
				constexpr uint32_t kHpoPollUs = 10u;
				(void)safe_rmw(hw, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL,
				               DCN41_HDMI_SE_CLK_EN_MASK, DCN41_HDMI_SE_CLK_EN_MASK);
				for (uint32_t i = 0u; i < kHpoPollIters; ++i) {
					const uint32_t c = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL);
					if (c == 0xFFFFFFFFu ||
					    (c & (DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK)) ==
					        (DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK)) {
						break;
					}
					hw.delayUs(hw.cookie, kHpoPollUs);
				}
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_STREAM_ENC_INPUT_MUX_CTRL, snap.hpoInputMux);
				(void)safe_rmw(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_MEM_CTRL,
				               DCN41_HDMI_TB_MEM_PWR_DIS_MASK | DCN41_HDMI_TB_MEM_PWR_FORCE_MASK,
				               DCN41_HDMI_TB_MEM_PWR_DIS_MASK);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL, DCN41_HDMI_TB_CTRL_RESET_MASK);
				for (uint32_t i = 0u; i < kHpoPollIters; ++i) {
					const uint32_t r = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL);
					if (r == 0xFFFFFFFFu || (r & DCN41_HDMI_TB_CTRL_RESET_DONE_MASK) != 0u) break;
					hw.delayUs(hw.cookie, kHpoPollUs);
				}
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL, 0u);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_H_ACTIVE_BLANK, snap.hpoTbHActiveBlank);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK, snap.hpoTbHcActiveBlank);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_MODE, snap.hpoTbMode);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_PACKET_CONTROL, snap.hpoTbPktCtrl);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT, snap.hpoTbPixFmt);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL1, snap.hpoTbVbiPktCtrl1);
				const uint32_t fifoFmt = snap.hpoFifoCtrl0 &
				                         (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK |
				                          DCN41_HDMI_SE_FIFO_COMP_FMT_MASK |
				                          DCN41_HDMI_SE_FIFO_UNCOMP_FMT_MASK);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0, fifoFmt);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
				              fifoFmt | DCN41_HDMI_SE_FIFO_RESET_MASK);
				for (uint32_t i = 0u; i < kHpoPollIters; ++i) {
					const uint32_t r = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0);
					if (r == 0xFFFFFFFFu || (r & DCN41_HDMI_SE_FIFO_RESET_DONE_MASK) != 0u) break;
					hw.delayUs(hw.cookie, kHpoPollUs);
				}
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0, fifoFmt);
				for (uint32_t i = 0u; i < kHpoPollIters; ++i) {
					const uint32_t r = hw.rdSeg(hw.cookie, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0);
					if (r == 0xFFFFFFFFu || (r & DCN41_HDMI_SE_FIFO_RESET_DONE_MASK) == 0u) break;
					hw.delayUs(hw.cookie, kHpoPollUs);
				}
				(void)safe_rmw(hw, 3u, DCN41_SEG3_HDMI_TB_ENC_CONTROL,
				               DCN41_HDMI_TB_CTRL_EN_MASK, DCN41_HDMI_TB_CTRL_EN_MASK);
				(void)safe_wr(hw, 3u, DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0,
				              fifoFmt | DCN41_HDMI_SE_FIFO_ENABLE_MASK);
				(void)dcn41_hpo_hdmi_stream_set_avmute(&frlIo, false);
			}
		} else {
			(void)detail::reset_and_enable_dig_fifo(hw, digBase, priorWasY420 ? 1u : 0u);
			(void)safe_wr(hw, 2u, kSeg2Dig0HdmiGc + digBase, snap.hdmiGc & ~kHdmiGcAvMuteBit);
		}
		res.rolledBack = phyRestored && otgRestored && !res.fault.lost;
		res.activeTransport = prior.transport;
	};

	// 2. Clean OTG blank & disable (live modesets only): DPG blank (when resizing), assert AVMUTE,
	//    blank DIG FIFO/FE, disable OTG. On coldStart == true, the target OTG/DIG FE is unlit and
	//    clock-gated until Steps 2b/3b un-gate its clocks.
	if (!coldStart) {
		if (resizeActive) {
			(void)rdna4modeset::dpgSetBlank(rio, primaryPipe, true);
		}
		if (prior.transport == HdmiTransport::HdmiFrl) {
			(void)dcn41_hpo_hdmi_stream_disable(&frlIo, route.otg);
		} else {
			(void)safe_rmw(hw, 2u, kSeg2Dig0HdmiGc + digBase, kHdmiGcAvMuteBit, kHdmiGcAvMuteBit);
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase, 1u, 0u);
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FeEnCntl + digBase, 1u, 0u);
		}
		if (plan.transport == HdmiTransport::HdmiFrl) {
			// Match optc401_disable_crtc before gating OTG/OPTC clocks and reprogramming DP_DTO
			// across BOTH TMDS->FRL and FRL->FRL transitions.
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, 0xFFFF0000u);
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcMemCfg + odmOff, 0u);
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Vtg0Control + route.otg, 1u << 31, 0u);
		}
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0Control + otgOff, 1u, 0u);
		if (!detail::wait_otg_state(hw, otgOff, false)) {
			res.status = HdmiSwitchStatus::OtgDisableTimeout;
			rollback();
			return res;
		}
		// Gate off OTG and OPTC input clocks BEFORE disabling PHYPLL or reprogramming DP_DTO
		// (both TMDS->FRL and FRL->FRL rate/ODM switches require OTG clocks off across DP_DTO).
		if (plan.transport == HdmiTransport::HdmiFrl) {
			for (uint32_t i = 0u; i < 1500u; ++i) {
				const uint32_t oc = rd2(rdna4modeset::kSeg2Otg0ClkCtrl + otgOff);
				if (oc == 0xFFFFFFFFu || (oc & (1u << 16)) == 0u) break;
				hw.delayUs(hw.cookie, 10u);
			}
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0ClkCtrl + otgOff, 3u, 0u);
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2OptcInClkCtrl + odmOff, 3u, 0u);
			gatedLiveOtgClocks = true;
		}
	}

	if (coldStart && plan.transport != HdmiTransport::HdmiFrl &&
	    !dio.enable(hw, route.link, route.dig, route.hpd, digMode)) {
		res.status = HdmiSwitchStatus::ClockDmubFailed;
		res.failSubstage = HdmiFailSubstage::DigBeSetup;
		rollback();
		return res;
	}

	// A head started in FRL never enabled its DIG back end, so the first live change to TMDS
	// has to. SYMCLK[link] is read because DIG_BE itself may have no clock.
	const bool digBeOff = !coldStart && prior.transport == HdmiTransport::HdmiFrl &&
	                      plan.transport != HdmiTransport::HdmiFrl &&
	                      (hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1SymClkAClkEn + route.link) & 1u) == 0u;

	auto scdcWriteBounded = [&](uint8_t off, const uint8_t *src, uint32_t len) -> bool {
		if (!hw.scdcWrite) return false;
		for (uint32_t attempt = 0u; attempt < kFrlScdcMaxRetries; ++attempt) {
			if (hw.scdcWrite(hw.cookie, route.ddcLine, off, src, len)) {
				return true;
			}
			if (attempt + 1u < kFrlScdcMaxRetries) {
				hw.delayUs(hw.cookie, kFrlScdcRetryBackoffUs);
			}
		}
		return false;
	};

	// 3. Reprogram PHY / FRL or TMDS clock (+ SCDC scrambling & 1/40 clock ratio).
	if (plan.transport == HdmiTransport::HdmiFrl) {
		// Clear TMDS scrambling/clock-ratio bits before entering FRL.
		if (hw.scdcWrite) {
			const uint8_t tmdsZero = 0u;
			if (!scdcWriteBounded(kScdcTmdsConfig, &tmdsZero, 1u)) {
				res.status = HdmiSwitchStatus::ScdcFailed;
				rollback();
				return res;
			}
			touchedScdc = true;
		}
		// When leaving an active link (DIO TMDS or prior HPO FRL), cleanly disable the prior
		// transmitter and let the sink RX settle into LTS:2 before starting fresh FRL training.
		if (!coldStart && prior.transport == HdmiTransport::HdmiFrl) {
			if (hw.scdcWrite) {
				const uint8_t frlZero = 0u;
				(void)scdcWriteBounded(kScdcConfig1, &frlZero, 1u);
				touchedScdc = true;
			}
			if (hw.frlPhyOp) {
				uint8_t zeros[4] {};
				(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
			} else {
				(void)dcn41_hpo_hdmi_link_disable(&frlIo);
			}
			touchedDmubPhy = true;
			hw.delayUs(hw.cookie, kFrlPostXmitDisableSettleUs);
		} else if (!coldStart && prior.transport != HdmiTransport::HdmiFrl) {
			const uint8_t phyId = static_cast<uint8_t>(route.link);
			const uint8_t priorEncMode = (prior.transport == HdmiTransport::HdmiTmds)
			                                 ? static_cast<uint8_t>(rdna4dpms::kDigModeHdmiTmds)
			                                 : static_cast<uint8_t>(rdna4dpms::kDigModeDviTmds);
			rdna4dpms::DmubCmd xmitOff {};
			rdna4dpms::build_dmub_transmitter_control(
			    &xmitOff, phyId, rdna4dpms::kAtomXmitDisable, priorEncMode, 4u, 0u,
			    static_cast<uint8_t>(route.hpd + 1u), 0u,
			    rdna4dpms::kConnObjIdHdmiA, 0u);
			if (!hw.dmubSubmit(hw.cookie, xmitOff.dw)) {
				res.status = HdmiSwitchStatus::ClockDmubFailed;
				res.failSubstage = HdmiFailSubstage::FrlPclkDmub;
				rollback();
				return res;
			}
			touchedDmubPhy = true;
			// Allow the sink's HDMI RX controller to settle out of TMDS before LTS:2 SCDC I2C.
			hw.delayUs(hw.cookie, kFrlPostXmitDisableSettleUs);
		}
		if (coldStart) {
			origDtbclkPCntl = hw.rdSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl);
			origPixRateDiv  = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1OtgPixRateDiv);
		}
		// HPO HDMI 2.1 FRL clocks OTG from DTBCLK_P (DPREFCLK) + DP_DTO in DCCG (never COMBOPHY
		// SetPixelClock, which is limited to <=600 MHz TMDS and faults DMCUB at >=1188 MHz).
		// Enable only stream/DTBCLK_P/HPO_TOP clocks here; HDMICHARCLK0 and PHY{phy}SYMCLK are
		// muxed to PHYD18CLK inside frlPhyOp(1) strictly AFTER DMUB enables the FRL PHY.
		if (dcn41_hpo_hdmi_enable_stream_clocks(&frlIo, route.otg) != DCN41_FRL_OK) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::DccgWrite;
			rollback();
			return res;
		}
		touchedHpoClocks = true;
		bool dtoOk = true;
		// Disable DP_DTO before updating PHASE/MODULO/DPDTO_INT so FRL->FRL switches that change
		// DPDTO_INT cleanly reset the DTO accumulator while OTG/OPTC clocks are gated off.
		dtoOk &= safe_rmw(hw, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u,
		                  0x0010u, 0u);
		dtoOk &= safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Phase + route.otg * 4u, tr.dtoPhase);
		dtoOk &= safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u, tr.dtoModulo);
		dtoOk &= safe_rmw(hw, 1u, rdna4modeset::kSeg1OtgPixRateDiv, dtoDivMask,
		                  (tr.dtoInt << dtoDivShift) & dtoDivMask);
		dtoOk &= safe_rmw(hw, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u,
		                  0x1093u, 0x1090u);
		touchedDto = true;
		if (!dtoOk) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::DccgWrite;
			rollback();
			return res;
		}
		if (gatedLiveOtgClocks && !enableLiveOtgOptcClocks()) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::OtgClkWait;
			rollback();
			return res;
		}
		const FrlTrainResult frl = train_hdmi_frl_link(hw, route.ddcLine, plan.frlRate, plan.minFrlRate);
		touchedFrlPhy = frl.phyActive;
		if (frl.phyTouched) touchedDmubPhy = true;
		res.frlTrainStatus = frl.status;
		res.trainedFrlRate = frl.trainedRate;
		res.frlDiag = frl.diag;
		if (frl.status != FrlTrainStatus::Ok) {
			res.status = HdmiSwitchStatus::FrlTrainFailed;
			rollback();
			return res;
		}
		// Confirm HPO FRL training pattern mode is clear now that LTS:P FRL_START succeeded.
		const uint8_t trainedCode = frl_rate_code(frl.trainedRate);
		if (dcn41_hpo_hdmi_link_set_training(&frlIo, trainedCode, false, nullptr) != DCN41_FRL_OK) {
			res.status = HdmiSwitchStatus::FrlTrainFailed;
			rollback();
			return res;
		}
		// Validate Tri-Byte / borrow parameters at the final trained FRL rate.
		struct dcn41_frl_tb_input tbIn {};
		tbIn.frl_rate_code = trainedCode;
		tbIn.pixel_clock_khz = plan.pixelClockKhz;
		tbIn.h_active = target.width;
		tbIn.h_blank = target.hBlank;
		tbIn.bpc = plan.bpc;
		tbIn.pixel_encoding = DCN41_FRL_ENC_RGB444;
		tbIn.compressed = plan.useDsc ? 1u : 0u;
		if (plan.useDsc) {
			const uint8_t slH = (plan.dscSlicesH > 0u) ? plan.dscSlicesH : 4u;
			tbIn.dsc_slices_h = slH;
			tbIn.dsc_slice_width = (slH > 0u) ? (target.width / slH) : 0u;
			tbIn.dsc_bpp_x16 = plan.dscBppX16;
		}
		tbIn.audio_sample_hz = 48000u;
		tbIn.audio_channels = 2u;
		hpoStreamCfg.otg = route.otg;
		hpoStreamCfg.phy = route.link;
		hpoStreamCfg.bpc = plan.bpc;
		hpoStreamCfg.pixel_encoding = DCN41_FRL_ENC_RGB444;
		hpoStreamCfg.compressed = plan.useDsc ? 1u : 0u;
		hpoStreamCfg.odm_combine = activeUseOdm ? 1u : 0u;
		if (dcn41_hdmi_frl_calc_tb_params(&tbIn, &hpoStreamCfg.tb) != DCN41_FRL_OK) {
			res.status = HdmiSwitchStatus::FrlTrainFailed;
			rollback();
			return res;
		}
	} else {
		// TMDS path (HDMI 1.4/2.0 or DVI).
		if (prior.transport == HdmiTransport::HdmiFrl) {
			rdna4hdmifrl::disable_hdmi_hpo_dsc_emp(&frlIo);
			(void)dcn41_hpo_hdmi_stream_disable(&frlIo, route.otg);
			(void)rdna4hdmifrl::configure_hdmi_hpo_dsc(
			    msHw, primaryPipe, route.otg, false, nullptr,
			    priorPartner < rdna4det::kNumPipes, priorPartner);
			if (hw.frlPhyOp) {
				uint8_t zeros[4] {};
				(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
			} else {
				(void)dcn41_hpo_hdmi_link_disable(&frlIo);
			}
			(void)dcn41_hpo_hdmi_disable_clocks(&frlIo, route.otg, route.link);
			(void)safe_rmw(hw, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u, 0x1090u, 0u);
			(void)safe_rmw(hw, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl, dtbMask, 0u);
			if (hw.scdcWrite) {
				const uint8_t frlZero = 0u;
				(void)hw.scdcWrite(hw.cookie, route.ddcLine, kScdcConfig1, &frlZero, 1u);
			}
			if (digBeOff && !dio.enable(hw, route.link, route.dig, route.hpd, digMode)) {
				res.status = HdmiSwitchStatus::ClockDmubFailed;
				res.failSubstage = HdmiFailSubstage::DigBeSetup;
				rollback();
				return res;
			}
		}
		if (plan.scrambling || prior.scdcPresent) {
			if (hw.scdcWrite) {
				const uint8_t srcVer = 1u;
				(void)scdcWriteBounded(kScdcSourceVersion, &srcVer, 1u);
				if (!scdcWriteBounded(kScdcTmdsConfig, &plan.scdcTmdsConfig, 1u)) {
					if (plan.scrambling) {
						res.status = HdmiSwitchStatus::ScdcFailed;
						rollback();
						return res;
					}
				} else {
					touchedScdc = true;
				}
			} else if (plan.scrambling) {
				res.status = HdmiSwitchStatus::ScdcFailed;
				rollback();
				return res;
			}
		}
		touchedDmubPhy = true;
		HdmiFailSubstage tmdsSub = HdmiFailSubstage::None;
		if (!detail::program_tmds_dmub_clocks(hw, route, plan.pixelClockKhz, plan.bpc,
		                                      plan.transport == HdmiTransport::HdmiTmds, &tmdsSub,
		                                      plan.pixelEncoding)) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = tmdsSub;
			rollback();
			return res;
		}
		if (digBeOff && !dio.enable_symclk(hw, route.link, route.dig)) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::DigBeSetup;
			rollback();
			return res;
		}
		if (isY420 || priorWasY420) {
			touchedY420Dccg = true;
			if (!rdna4hdmi420::program_dccg_tmds_pixel_rate_div(hw, route.otg, isY420)) {
				res.status = HdmiSwitchStatus::ClockDmubFailed;
				res.failSubstage = HdmiFailSubstage::DccgWrite;
				rollback();
				return res;
			}
		}
	}

	// 3b. Cold-start SYMCLK switch (now that PHYPLL is running), DCCG pipe clocks,
	//     OPTC/OTG clock enable + CLK_ON, OPTC source select, and OPP enable.
	if (coldStart) {
		if (plan.transport != HdmiTransport::HdmiFrl && !dio.enable_symclk(hw, route.link, route.dig)) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::DigBeSetup;
			rollback();
			return res;
		}
		const uint32_t gate3Before = hw.rdSeg(hw.cookie, 2u, rdna4hdmiauto::kSeg2DccgGateDisable3);
		const uint32_t gate5Before = hw.rdSeg(hw.cookie, 1u, rdna4hdmiauto::kSeg1DccgGateDisable5);
		if (gate3Before == 0xFFFFFFFFu || gate5Before == 0xFFFFFFFFu) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::DccgRead;
			res.diagReg = (gate3Before == 0xFFFFFFFFu) ? gate3Before : gate5Before;
			rollback();
			return res;
		}
		const uint32_t gate3Mask = rdna4hdmiauto::dccg_gate_disable3_mask(route.otg);
		const uint32_t gate5Bit = 1u << route.otg;
		addedGate3Mask = (~gate3Before) & gate3Mask;
		addedGate5Bit = (~gate5Before) & gate5Bit;

		bool clkOk = true;
		clkOk &= safe_wr(hw, 2u, rdna4hdmiauto::kSeg2DccgGateDisable3, gate3Before | gate3Mask);
		clkOk &= safe_wr(hw, 1u, rdna4hdmiauto::kSeg1DccgGateDisable5, gate5Before | gate5Bit);
		touchedDccg = true;
		if (!clkOk) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::DccgWrite;
			rollback();
			return res;
		}

		if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2OptcInClkCtrl + odmOff, 3u, 3u)) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::OptcClkEnable;
			rollback();
			return res;
		}
		touchedOptcClk = true;
		bool optcClkOn = false;
		uint32_t lastOptcClk = 0u;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = rd2(rdna4modeset::kSeg2OptcInClkCtrl + odmOff);
			lastOptcClk = r;
			if (r == 0xFFFFFFFFu) break;
			if ((r & 4u) != 0u) {
				optcClkOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!optcClkOn) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::OptcClkWait;
			res.diagReg = lastOptcClk;
			rollback();
			return res;
		}

		if (!safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0ClkCtrl + otgOff, 3u, 3u)) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::OtgClkEnable;
			rollback();
			return res;
		}
		touchedOtgClk = true;
		bool otgClkOn = false;
		uint32_t lastOtgClk = 0u;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = rd2(rdna4modeset::kSeg2Otg0ClkCtrl + otgOff);
			lastOtgClk = r;
			if (r == 0xFFFFFFFFu) break;
			if ((r & (1u << 8)) != 0u) {
				otgClkOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!otgClkOn) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::OtgClkWait;
			res.diagReg = lastOtgClk;
			rollback();
			return res;
		}

		bool pipeOk = true;
		pipeOk &= safe_rmw(hw, 2u, rdna4modeset::kSeg2OptcDataFmt + odmOff, (3u << 4) | 3u, 0u);
		pipeOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2OptcBytesPerPx + odmOff, 0u);
		pipeOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2OptcMemCfg + odmOff, 0u);
		pipeOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, 0xFFF00000u | (route.otg << 16));
		touchedOptcSrc = true;
		pipeOk &= safe_rmw(hw, 2u, oppReg, 1u, 1u);
		touchedOpp = true;
		if (plan.transport != HdmiTransport::HdmiFrl) {
			pipeOk &= safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + digBase, 0x17u, (digMode & 7u) | 0x10u);
			touchedDigFe = true;
		}
		if (!pipeOk) {
			res.status = HdmiSwitchStatus::ClockDmubFailed;
			res.failSubstage = HdmiFailSubstage::PipeCtrl;
			rollback();
			return res;
		}
	}

	// 4. Program OTG timing, global sync, VTG (with VTG_ENABLE bit 31), FMT bit depth, and DIG_HDMI_CONTROL.
	bool wrOk = true;
	if (coldStart) {
		wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff, tr.hTimingManualBit);
	} else if (resizeActive && !activeUseOdm && !isY420) {
		// Clear any stale UEFI/prior 2px/clk OTG_H_TIMING_DIV_MODE when programming a single-pipe RGB444 mode.
		wrOk &= safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff,
		                 rdna4modeset::kOtgHDivModeMask | rdna4modeset::kOtgHDivModeManualBit,
		                 tr.hTimingManualBit);
	} else {
		wrOk &= safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff,
		                 rdna4modeset::kOtgHDivModeManualBit, tr.hTimingManualBit);
	}
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HTotal + otgOff, tr.hTotal);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HBlankSE + otgOff, tr.hBlankSE);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HSyncA + otgOff, tr.hSyncA);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0HSyncACntl + otgOff, tr.hSyncACntl);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VTotal + otgOff, tr.vTotal);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VTotalMin + otgOff, tr.vTotalMin);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VTotalMax + otgOff, tr.vTotalMax);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VBlankSE + otgOff, tr.vBlankSE);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VSyncA + otgOff, tr.vSyncA);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VSyncACntl + otgOff, tr.vSyncACntl);
	const bool preserveLiveGlobalSync =
	    !coldStart && !resizeActive && !applyGlobalSync && snap.valid &&
	    snap.hTotal == tr.hTotal && snap.vTotal == tr.vTotal &&
	    snap.hBlankSE == tr.hBlankSE && snap.vBlankSE == tr.vBlankSE &&
	    snap.vStartup != 0xFFFFFFFFu && snap.vUpdate != 0xFFFFFFFFu &&
	    snap.vReady != 0xFFFFFFFFu && snap.vtgCtrl != 0xFFFFFFFFu;
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VStartup + otgOff,
	                preserveLiveGlobalSync ? snap.vStartup : tr.vStartup);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VUpdate + otgOff,
	                preserveLiveGlobalSync ? snap.vUpdate : tr.vUpdate);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0VReady + otgOff,
	                preserveLiveGlobalSync ? snap.vReady : tr.vReady);
	if (coldStart || resizeActive || applyGlobalSync) {
		wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0PstateReg + otgOff, tr.pstateReg);
	}
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Vtg0Control + route.otg,
	                (preserveLiveGlobalSync ? snap.vtgCtrl : tr.vtgCtrl) & 0x7FFF7FFFu);
	touchedVtg = true;
	const bool isDviPlan = (plan.transport == HdmiTransport::DviTmds);
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + fmtOff,
	                rdna4modeset::fmtBitDepthControl(plan.bpc, !isY420));
	wrOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0DynExpCntl + fmtOff,
	                rdna4modeset::fmtDynamicExpControl(plan.bpc, isDviPlan));
	if (isY420 || priorWasY420) {
		touchedY420Pipe = true;
		wrOk &= rdna4hdmi420::program_mpc_output_csc(hw, primaryPipe, isY420, plan.hdr10);
		wrOk &= rdna4hdmi420::program_opp_fmt_y420(hw, primaryPipe, isY420, plan.bpc);
		wrOk &= rdna4hdmi420::program_optc_y420(hw, route.otg, isY420, activeUseOdm);
	}

	if (plan.transport == HdmiTransport::HdmiFrl) {
		if (plan.useDsc) {
			if (priorPartner < rdna4det::kNumPipes && (!activeUseOdm || priorPartner != targetPartner)) {
				(void)rdna4modeset::configureSingleDscEngine(msHw, priorPartner, priorPartner, false, nullptr, 0u);
			}
			const uint32_t slH = (plan.dscSlicesH > 0u) ? plan.dscSlicesH : 4u;
			const uint32_t slV = (plan.dscSliceHeight > 0u)
			                         ? plan.dscSliceHeight
			                         : rdna4modeset::chooseDscSliceHeight(target.height);
			if (!rdna4modeset::computeDscParams(target.width, target.height, slH, slV,
			                                    rdna4hdmifrl::kHdmiDscDefaultLbBits,
			                                    &activeDscParams, /*blockPredEnable=*/true,
			                                    /*dscVersionMinor=*/2u, plan.bpc, plan.dscBppX16) ||
			    !rdna4hdmifrl::configure_hdmi_hpo_dsc(msHw, primaryPipe, route.otg, true,
			                                          &activeDscParams, activeUseOdm, targetPartner)) {
				res.status = HdmiSwitchStatus::ClockDmubFailed;
				res.failSubstage = HdmiFailSubstage::HdmiCtrlWrite;
				rollback();
				return res;
			}
			touchedHpoDsc = true;
			res.dscConfigured = true;
		} else {
			// Full DSC -> non-DSC teardown (clears DSCRM, DSC_TOP, DSCCLK DTO, and OPTC_DSC_MODE).
			(void)rdna4hdmifrl::configure_hdmi_hpo_dsc(
			    msHw, primaryPipe, route.otg, false, nullptr,
			    priorPartner < rdna4det::kNumPipes, priorPartner);
		}
		if (dcn41_hpo_hdmi_stream_configure(&frlIo, &hpoStreamCfg) != DCN41_FRL_OK) {
			wrOk = false;
		} else {
			touchedHpoStream = true;
		}
	} else {
		// Update DIO HDMI_CONTROL (packet gen, keepout, no-extra-null, deep color, scrambling, 1/40 clock)
		// and HDMI_VBI_PACKET_CONTROL (NULL_SEND, GC_SEND, GC_CONT; clear ACP_SEND).
		uint32_t nextHdmiCtrl = ((coldStart || digBeOff) ? 0u : snap.hdmiCtrl) &
		                        ~(kHdmiCtrlKeepoutModeBit | kHdmiCtrlScrambleEnBit |
		                          kHdmiCtrlClkRatio40Bit | kHdmiCtrlNoExtraNullBit |
		                          kHdmiCtrlPacketGenV1 | kHdmiCtrlPixelEncMask |
		                          kHdmiCtrlColorFmtMask | kHdmiCtrlUnscrambledMask |
		                          kHdmiCtrlDeepColorEnBit | kHdmiCtrlDeepColorMask);
		if (plan.transport != HdmiTransport::DviTmds) {
			nextHdmiCtrl |= kHdmiCtrlKeepoutModeBit | kHdmiCtrlNoExtraNullBit | kHdmiCtrlPacketGenV1;
			if (plan.scrambling) nextHdmiCtrl |= kHdmiCtrlScrambleEnBit;
			if (plan.clockRatio1to40) nextHdmiCtrl |= kHdmiCtrlClkRatio40Bit;
			if (plan.bpc > 8u) {
				nextHdmiCtrl |= kHdmiCtrlDeepColorEnBit |
				                ((static_cast<uint32_t>(plan.deepColorRatioCode) << kHdmiCtrlDeepColorShift) &
				                 kHdmiCtrlDeepColorMask);
			}
		}
		wrOk &= safe_wr(hw, 2u, kSeg2Dig0HdmiControl + digBase, nextHdmiCtrl);
		if (plan.transport != HdmiTransport::DviTmds) {
			const uint32_t nextVbi = (((coldStart || digBeOff) ? 0u : snap.hdmiVbiPktCtrl) & ~kHdmiVbiAcpSendBit) |
			                         kHdmiVbiNullSendBit | kHdmiVbiGcSendBit | kHdmiVbiGcContBit;
			wrOk &= safe_wr(hw, 2u, kSeg2Dig0HdmiVbiPktCtrl + digBase, nextVbi);
		}
	}
	if (!wrOk) {
		res.status = HdmiSwitchStatus::ClockDmubFailed;
		res.failSubstage = HdmiFailSubstage::HdmiCtrlWrite;
		rollback();
		return res;
	}

	// 5. Upload CTA-861 AVI + HDR10 Static Metadata InfoFrames (+ CVTEM EMP for FRL+DSC).
	AviInfoParams effAvi = avi;
	effAvi.encoding = plan.pixelEncoding;
	if (isY420) {
		if (effAvi.vic == 0u) {
			effAvi.vic = rdna4edidmodes::matchCtaVic(target);
		}
		if (effAvi.colorimetry == HdmiColorimetry::DefaultSrgb) {
			effAvi.colorimetry = plan.hdr10 ? HdmiColorimetry::Bt2020Rgb : HdmiColorimetry::Bt709;
		}
		effAvi.quantRange = HdmiQuantRange::Limited;
	}
	const bool leavingHdr10 = !coldStart && (plan.transport != HdmiTransport::DviTmds) &&
	                          !plan.hdr10 && ((snap.hdmiGen0 & kHdmiGen3SendBit) != 0u);
	if (plan.transport == HdmiTransport::HdmiFrl) {
		uint8_t aviPkt[36] {};
		pack_hdmi_avi_infoframe(effAvi, aviPkt);
		if (dcn41_hpo_hdmi_upload_vpg4_packet(&frlIo, kVpgSlotAvi, aviPkt, 2u, false, true) != DCN41_FRL_OK) {
			res.status = HdmiSwitchStatus::InfoFrameFailed;
			rollback();
			return res;
		}
		res.aviUploaded = true;

		if (plan.enableAllm && !plan.useDsc) {
			uint8_t hfVsifPkt[36] {};
			pack_hdmi_hf_vsif_infoframe(/*allmMode=*/true, hfVsifPkt);
			if (dcn41_hpo_hdmi_upload_vpg4_packet(&frlIo, kVpgSlotHfVsif, hfVsifPkt, 3u, false, true) ==
			    DCN41_FRL_OK) {
				res.hfVsifUploaded = true;
			}
		} else {
			(void)dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpgSlotHfVsif);
		}

		if (plan.hdr10) {
			const rdna4modeset::HdrMeta effectiveMeta =
			    hdrMeta ? *hdrMeta : rdna4modeset::defaultBt2020HdrMeta();
			uint8_t hdrPkt[36] {};
			pack_hdmi_hdr_infoframe(effectiveMeta, hdrPkt);
			if (dcn41_hpo_hdmi_upload_vpg4_packet(&frlIo, kVpgSlotHdrSmd, hdrPkt, 2u, false, true) != DCN41_FRL_OK) {
				res.status = HdmiSwitchStatus::InfoFrameFailed;
				rollback();
				return res;
			}
			res.hdrInfoUploaded = true;
		} else {
			rdna4modeset::HdrMeta sdrMeta {};
			sdrMeta.eotf = rdna4modeset::kHdrEotfSdr;
			sdrMeta.metadataType = 0u;
			uint8_t sdrPkt[36] {};
			pack_hdmi_hdr_infoframe(sdrMeta, sdrPkt);
			if (leavingHdr10) {
				(void)dcn41_hpo_hdmi_upload_vpg4_packet(&frlIo, kVpgSlotHdrSmd, sdrPkt, 2u, false, true);
			} else {
				(void)dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpgSlotHdrSmd);
			}
		}

		if (plan.useDsc) {
			if (!rdna4hdmifrl::upload_hdmi_hpo_dsc_emp(&frlIo, activeDscParams, target, hpoStreamCfg.tb)) {
				res.status = HdmiSwitchStatus::InfoFrameFailed;
				rollback();
				return res;
			}
			res.cvtemUploaded = true;
		} else {
			rdna4hdmifrl::disable_hdmi_hpo_dsc_emp(&frlIo);
		}
	} else if (plan.transport != HdmiTransport::DviTmds) {
		uint8_t aviPkt[36] {};
		pack_hdmi_avi_infoframe(effAvi, aviPkt);
		if (!detail::upload_vpg_hdmi_packet(hw, route.dig, kVpgSlotAvi, aviPkt)) {
			res.status = HdmiSwitchStatus::InfoFrameFailed;
			rollback();
			return res;
		}
		res.aviUploaded = true;

		const uint32_t baseGen0 = (coldStart || digBeOff) ? 0u : snap.hdmiGen0;
		uint32_t gen0 = (baseGen0 & ~(kHdmiGen0SendBit | kHdmiGen0ContBit |
		                              kHdmiGen1SendBit | kHdmiGen1ContBit |
		                              kHdmiGen3SendBit | kHdmiGen3ContBit)) |
		                kHdmiGen0SendBit | kHdmiGen0ContBit;
		uint32_t gen1Lines = 2u; // AVI line ref = 2
		if (plan.enableAllm) {
			uint8_t hfVsifPkt[36] {};
			pack_hdmi_hf_vsif_infoframe(/*allmMode=*/true, hfVsifPkt);
			if (detail::upload_vpg_hdmi_packet(hw, route.dig, kVpgSlotHfVsif, hfVsifPkt)) {
				gen0 |= kHdmiGen1SendBit | kHdmiGen1ContBit;
				gen1Lines |= (3u << 16); // HF-VSIF line ref = 3 (separated from Line 2 AVI/HDR)
				res.hfVsifUploaded = true;
			}
		}
		if (plan.hdr10) {
			const rdna4modeset::HdrMeta effectiveMeta =
			    hdrMeta ? *hdrMeta : rdna4modeset::defaultBt2020HdrMeta();
			uint8_t hdrPkt[36] {};
			pack_hdmi_hdr_infoframe(effectiveMeta, hdrPkt);
			if (!detail::upload_vpg_hdmi_packet(hw, route.dig, kVpgSlotHdrSmd, hdrPkt)) {
				res.status = HdmiSwitchStatus::InfoFrameFailed;
				rollback();
				return res;
			}
			gen0 |= kHdmiGen3SendBit | kHdmiGen3ContBit;
			res.hdrInfoUploaded = true;
		} else {
			// Upload SDR EOTF=0 packet in slot 3. When exiting active HDR10, keep GENERIC3
			// enabled across >= 2 live frames after OTG unblanks so the sink actually receives
			// EOTF=0 before disabling slot 3.
			rdna4modeset::HdrMeta sdrMeta {};
			sdrMeta.eotf = rdna4modeset::kHdrEotfSdr;
			sdrMeta.metadataType = 0u;
			uint8_t sdrPkt[36] {};
			pack_hdmi_hdr_infoframe(sdrMeta, sdrPkt);
			(void)detail::upload_vpg_hdmi_packet(hw, route.dig, kVpgSlotHdrSmd, sdrPkt);
			if (leavingHdr10) {
				gen0 |= kHdmiGen3SendBit | kHdmiGen3ContBit;
			}
		}
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiGenPktCtrl0 + digBase, gen0);
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiGenPktCtrl1 + digBase, gen1Lines);
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiGenPktCtrl2 + digBase, (2u << 16));    // HDR line ref = 2
		(void)safe_wr(hw, 2u, kSeg2Dig0HdmiDbCtrl + digBase, 0u);                 // Double-buffered on VUPDATE
	}

	// 6. Enable OTG, reconnect DIO or HPO stream encoder, resync FIFO, clear AVMUTE.
	if (plan.transport != HdmiTransport::HdmiFrl) {
		if (coldStart || digBeOff) {
			if (!dio.enable_symclk(hw, route.link, route.dig) ||
			    !dio.bind(hw, route.link, route.dig, route.hpd, digMode)) {
				res.status = HdmiSwitchStatus::ClockDmubFailed;
				res.failSubstage = HdmiFailSubstage::DigBeSetup;
				rollback();
				return res;
			}
		}
		(void)safe_rmw(hw, 1u, rdna4modeset::kSeg1SymClkAClkEn + route.dig,
		               0x710u, ((route.link & 7u) << 8) | 0x10u);
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FeCntl + digBase,
		               0x177u, (route.otg & 7u) | ((route.otg & 7u) << 4) | 0x100u);
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0ClockPattern + digBase, 0x3FFu, 0x1Fu);
		if (!coldStart) {
			(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0BeCntl + beBase,
			               1u << (8u + route.dig), 1u << (8u + route.dig));
		}
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FeClkCntl + digBase, 0x17u, (digMode & 7u) | 0x10u);
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0FeEnCntl + digBase, 1u, 1u);
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Dig0StreamMap + route.dig, 7u, route.link & 7u);
	}

	if (activeUseOdm) {
		partnerTouched = true;
		odmTouched = true;
		if (plan.detachedPlane) {
			// Secondary detached-plane 2:1 ODM: do not unblank partner HUBP at MC=0 here;
			// enable only partner OPP clock, solid-black DPGs, FMT bit depth, and OPTC 2-seg
			// combine while bringupSecondaryPlane owns both HUBP/DPP/MPCC pipelines atomically.
			const uint32_t segW = target.width / 2u;
			const uint32_t sliceW = plan.useDsc ? activeDscParams.sliceWidth : 0u;
			const uint32_t partnerOppReg =
			    rdna4modeset::kSeg2OppPipe0Control + targetPartner * rdna4modeset::kSeg2OppPipeStride;
			bool detOdmOk = (segW > 0u && segW <= 0x1FFFu);
			detOdmOk &= safe_rmw(hw, 2u, partnerOppReg, 1u, 1u);
			detOdmOk &= safe_wr(hw, 2u,
			                    rdna4modeset::kSeg2Fmt0BitDepthCntl + targetPartner * rdna4modeset::kSeg2FmtStride,
			                    rdna4modeset::fmtBitDepthControl(plan.bpc, !isY420));
			detOdmOk &= safe_wr(hw, 2u,
			                    rdna4modeset::kSeg2Fmt0DynExpCntl + targetPartner * rdna4modeset::kSeg2FmtStride,
			                    rdna4modeset::fmtDynamicExpControl(plan.bpc, isDviPlan));
			detOdmOk &= rdna4modeset::dpgSetDimensions(rio, primaryPipe, segW, target.height);
			detOdmOk &= rdna4modeset::dpgSetBlank(rio, primaryPipe, true);
			detOdmOk &= rdna4modeset::dpgSetDimensions(rio, targetPartner, segW, target.height);
			detOdmOk &= rdna4modeset::dpgSetBlank(rio, targetPartner, true);
			const uint32_t src2 = rdna4modeset::kOptcNumSeg2 |
			                      ((primaryPipe & 0xFu) << 16u) |
			                      ((targetPartner & 0xFu) << 20u) |
			                      (rdna4modeset::kOptcSegSrcNone << 24u) |
			                      (rdna4modeset::kOptcSegSrcNone << 28u);
			const uint32_t wid2 = rdna4modeset::optcWidthControlValue(segW, plan.useDsc, sliceW);
			const uint32_t mem2 = rdna4modeset::odmMemoryConfigMask(primaryPipe, targetPartner, true, target.width);
			detOdmOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2OptcMemCfg + odmOff, mem2);
			detOdmOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, src2);
			detOdmOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2OptcWidthCtrl + odmOff, wid2);
			detOdmOk &= safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff,
			                     rdna4modeset::kOtgHDivModeMask | rdna4modeset::kOtgHDivModeManualBit,
			                     1u | tr.hTimingManualBit);
			if (!detOdmOk) {
				res.status = HdmiSwitchStatus::ResizeFailed;
				res.failSubstage = HdmiFailSubstage::ResizeGeometry;
				rollback();
				return res;
			}
		} else {
			if (!rdna4modeset::enableOdmPartnerPipe(rio, route.otg, primaryPipe, targetPartner)) {
				res.status = HdmiSwitchStatus::ResizeFailed;
				res.failSubstage = HdmiFailSubstage::ResizeGeometry;
				rollback();
				return res;
			}
			if (!resizeActive) {
				const uint32_t pFmtOff = targetPartner * rdna4modeset::kSeg2FmtStride;
				const bool partnerFmtOk =
				    safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + pFmtOff,
				            rdna4modeset::fmtBitDepthControl(plan.bpc, !isY420)) &&
				    safe_wr(hw, 2u, rdna4modeset::kSeg2Fmt0DynExpCntl + pFmtOff,
				            rdna4modeset::fmtDynamicExpControl(plan.bpc, isDviPlan));
				if (!partnerFmtOk || !rdna4modeset::programOdmTopologyLocked(
				        rio, route.otg, primaryPipe, targetPartner, /*enableCombine=*/true,
				        target.width, target.height, plan.useDsc,
				        plan.useDsc ? activeDscParams.numSlicesH : 0u,
				        plan.useDsc ? activeDscParams.sliceChunkSize : 0u)) {
					res.status = HdmiSwitchStatus::ResizeFailed;
					res.failSubstage = HdmiFailSubstage::ResizeGeometry;
					rollback();
					return res;
				}
			} else {
				const uint32_t src2 = rdna4modeset::kOptcNumSeg2 |
				                      ((primaryPipe & 0xFu) << 16u) |
				                      ((targetPartner & 0xFu) << 20u) |
				                      (rdna4modeset::kOptcSegSrcNone << 24u) |
				                      (rdna4modeset::kOptcSegSrcNone << 28u);
				const uint32_t mem2 = rdna4modeset::odmMemoryConfigMask(primaryPipe, targetPartner, true, target.width);
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcMemCfg + odmOff, mem2);
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, src2);
			}
		}
	} else if (priorPartner < rdna4det::kNumPipes || (!coldStart && plan.transport == HdmiTransport::HdmiFrl)) {
		if (!resizeActive) {
			odmTouched = true;
			if (plan.detachedPlane || priorPartner >= rdna4det::kNumPipes) {
				const uint32_t sliceW = plan.useDsc ? activeDscParams.sliceWidth : 0u;
				const uint32_t src1 = rdna4modeset::kOptcNumSeg1 |
				                      ((primaryPipe & 0xFu) << 16u) |
				                      (rdna4modeset::kOptcSegSrcNone << 20u) |
				                      (rdna4modeset::kOptcSegSrcNone << 24u) |
				                      (rdna4modeset::kOptcSegSrcNone << 28u);
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcMemCfg + odmOff, 0u);
				(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, src1);
				if (target.width > 0u && target.width <= 0x1FFFu) {
					(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcWidthCtrl + odmOff,
					              rdna4modeset::optcWidthControlValue(target.width, plan.useDsc, sliceW));
				}
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff,
				               rdna4modeset::kOtgHDivModeMask | rdna4modeset::kOtgHDivModeManualBit,
				               tr.hTimingManualBit);
			} else {
				(void)rdna4modeset::programOdmTopologyLocked(
				    rio, route.otg, primaryPipe, priorPartner, /*enableCombine=*/false,
				    target.width, target.height, plan.useDsc,
				    plan.useDsc ? activeDscParams.numSlicesH : 0u,
				    plan.useDsc ? activeDscParams.sliceChunkSize : 0u);
			}
			if (isY420) {
				(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff,
				               rdna4hdmi420::kOtgHTimingDivModeMask, 1u);
			}
		} else {
			// Step 2 cleared OPTC_DATA_SOURCE_SELECT to 0xFFFF0000 for FRL; re-bind primaryPipe
			// before starting OTG so program_multi_pipe_det sees an active pipe on VUPDATE.
			const uint32_t src1 = rdna4modeset::kOptcNumSeg1 |
			                      ((primaryPipe & 0xFu) << 16u) |
			                      (rdna4modeset::kOptcSegSrcNone << 20u) |
			                      (rdna4modeset::kOptcSegSrcNone << 24u) |
			                      (rdna4modeset::kOptcSegSrcNone << 28u);
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcMemCfg + odmOff, 0u);
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcDataSrcSel + odmOff, src1);
		}
	}
	if (resizeActive && !activeUseOdm && !plan.detachedPlane &&
	    target.width > 0u && target.width <= 0x1FFFu) {
		// Single-pipe resize (including UEFI GOP scaled -> native transitions) must also
		// align OPTC_WIDTH_CONTROL to target.width while OTG is stopped.
		const uint32_t sliceW = plan.useDsc ? activeDscParams.sliceWidth : 0u;
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcWidthCtrl + odmOff,
		              rdna4modeset::optcWidthControlValue(target.width, plan.useDsc, sliceW));
	}

	(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Vtg0Control + route.otg, 1u << 31, 1u << 31);
	if (coldStart) {
		touchedOtg = true;
		const uint32_t otgMask = 0x301u | DCN41_OTG_OUT_MUX_MASK;
		const uint32_t outMuxVal = (plan.transport == HdmiTransport::HdmiFrl)
		                               ? (DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT)
		                               : (DCN41_OTG_OUT_MUX_DIO << DCN41_OTG_OUT_MUX_SHIFT);
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0Control + otgOff, otgMask, (2u << 8) | 1u | outMuxVal);
	} else {
		const uint32_t outMuxVal = (plan.transport == HdmiTransport::HdmiFrl)
		                               ? (DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT)
		                               : (DCN41_OTG_OUT_MUX_DIO << DCN41_OTG_OUT_MUX_SHIFT);
		(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0Control + otgOff,
		               0x301u | DCN41_OTG_OUT_MUX_MASK, (2u << 8) | 1u | outMuxVal);
	}
	if (!detail::wait_otg_state(hw, otgOff, true)) {
		res.status = HdmiSwitchStatus::OtgEnableTimeout;
		rollback();
		return res;
	}

	if (programCrb) {
		const uint32_t crbPollUs = rdna4modeset::frame_verify_budget_us(wantMilliHz);
		crbTouched = true;
		rdna4det::DetDiag detDiag {};
		res.crbStatus = rdna4det::program_multi_pipe_det(
		    rdna4modeset::makeDetHwAdapter(&rio), crb, crbPollUs, &detDiag);
		if (res.crbStatus != rdna4det::kOk) {
			res.status = HdmiSwitchStatus::ResizeFailed;
			res.failSubstage = HdmiFailSubstage::ResizeCrbCommit;
			res.diagReg = ((detDiag.failedBlock & 0xFu) << 28u) |
			              (detDiag.growPhase ? (1u << 27u) : 0u) |
			              ((detDiag.targetSegs & 0x3Fu) << 20u) |
			              (detDiag.rawAfter & 0xFFFFFu);
			rollback();
			return res;
		}
	}

	if (resizeActive) {
		const uint32_t g2 = rdna4modeset::resizeRd(rio, 2u, rdna4modeset::kSeg2Otg0GlobalCtrl2 + otgOff);
		if (g2 == 0xFFFFFFFFu ||
		    !rdna4modeset::resizeWr(rio, 2u, rdna4modeset::kSeg2Otg0GlobalCtrl2 + otgOff,
		                            (g2 & ~rdna4modeset::kOtgMasterLockSelMask) |
		                            ((route.otg & 7u) << rdna4modeset::kOtgMasterLockSelShift))) {
			res.status = HdmiSwitchStatus::ResizeFailed;
			res.failSubstage = HdmiFailSubstage::ResizeLock;
			res.diagReg = g2;
			rollback();
			return res;
		}
		if (!safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0MasterLock + otgOff, 1u) ||
		    !waitOtgMask(rdna4modeset::kSeg2Otg0MasterLock,
		                 rdna4modeset::kOtgLockStatusMask,
		                 rdna4modeset::kOtgLockStatusMask, 25000u)) {
			(void)safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0MasterLock + otgOff, 0u);
			res.status = HdmiSwitchStatus::ResizeFailed;
			res.failSubstage = HdmiFailSubstage::ResizeLock;
			res.diagReg = rd2(rdna4modeset::kSeg2Otg0MasterLock + otgOff);
			rollback();
			return res;
		}

		const uint32_t pixClkKhz = static_cast<uint32_t>((target.pixelClockHz + 500ULL) / 1000ULL);
		const uint32_t vpW = activeUseOdm ? (target.width / 2u) : target.width;
		const uint32_t pitchPx = (effGeom->pitchPixels >= target.width)
		                             ? effGeom->pitchPixels
		                             : ((target.width + 31u) & ~31u);
		const uint32_t hBlankStart = tr.hBlankSE & 0x7FFFu;
		const uint32_t vBlankStart = tr.vBlankSE & 0x7FFFu;
		bool commitOk = true;
		commitOk &= rdna4modeset::programHubpGeometryAndDlgLocked(
		    rio, primaryPipe, 0u, 0u, vpW, target.height, pitchPx,
		    tr.hTotalVal, tr.hBlankEnd, tr.vBlankEnd, pixClkKhz, effGeom->dchubRefClkKhz,
		    effGeom->hubpRegsPrimary, effGeom->ttuPrimary);
		commitOk &= rdna4modeset::programDsclUnityBypass(
		    rio, primaryPipe, vpW, target.height,
		    hBlankStart, tr.hBlankEnd, vBlankStart, tr.vBlankEnd);
		commitOk &= rdna4modeset::dpgSetDimensions(rio, primaryPipe, vpW, target.height);

		if (activeUseOdm) {
			const rdna4dml::PipeHubpRegs *pRegs =
			    effGeom->hubpRegsPartner ? effGeom->hubpRegsPartner : effGeom->hubpRegsPrimary;
			const rdna4det::HubpTtuTiming *pTtu =
			    effGeom->ttuPartner ? effGeom->ttuPartner : effGeom->ttuPrimary;
			commitOk &= rdna4modeset::programHubpGeometryAndDlgLocked(
			    rio, targetPartner, vpW, 0u, vpW, target.height, pitchPx,
			    tr.hTotalVal, tr.hBlankEnd, tr.vBlankEnd, pixClkKhz, effGeom->dchubRefClkKhz,
			    pRegs, pTtu);
			commitOk &= rdna4modeset::programDsclUnityBypass(
			    rio, targetPartner, vpW, target.height,
			    hBlankStart, tr.hBlankEnd, vBlankStart, tr.vBlankEnd);
			commitOk &= safe_wr(hw, 2u,
			                    rdna4modeset::kSeg2Fmt0BitDepthCntl + targetPartner * rdna4modeset::kSeg2FmtStride,
			                    rdna4modeset::fmtBitDepthControl(plan.bpc, !isY420));
			commitOk &= safe_wr(hw, 2u,
			                    rdna4modeset::kSeg2Fmt0DynExpCntl + targetPartner * rdna4modeset::kSeg2FmtStride,
			                    rdna4modeset::fmtDynamicExpControl(plan.bpc, isDviPlan));
			commitOk &= rdna4modeset::dpgSetDimensions(rio, targetPartner, vpW, target.height);
			commitOk &= rdna4modeset::resizeWr(
			    rio, 2u, rdna4modeset::kSeg2Dpg0Control + targetPartner * rdna4modeset::kSeg2DpgStride, 0u);
		}

		const bool needOdmCommit = activeUseOdm || resizeSnap.wasOdmCombine;
		if (commitOk && needOdmCommit && !effGeom->applyOdmHook) {
			odmTouched = true;
			const uint32_t odmPartner = activeUseOdm ? targetPartner : priorPartner;
			commitOk &= rdna4modeset::programOdmTopologyLocked(
			    rio, route.otg, primaryPipe, odmPartner, activeUseOdm,
			    target.width, target.height, plan.useDsc,
			    plan.useDsc ? activeDscParams.numSlicesH : 0u,
			    plan.useDsc ? activeDscParams.sliceChunkSize : 0u);
			if (commitOk && isY420 && !activeUseOdm) {
				commitOk &= safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0HTimingCntl + otgOff,
				                     rdna4hdmi420::kOtgHTimingDivModeMask, 1u);
			}
		}

		if (effGeom->globalSync && effGeom->globalSync->vstartupLines > 0u && tr.hTotalVal > 0u) {
			const rdna4dml::GlobalSync &gs = *effGeom->globalSync;
			const uint32_t linesDelta =
			    (gs.vreadyOffsetPixels + gs.vupdateWidthPixels + gs.vupdateOffsetPixels) / tr.hTotalVal;
			const bool vreadyAfterVsync =
			    (gs.vstartupLines <= linesDelta) || ((gs.vstartupLines - linesDelta) <= tr.vBlankEnd);
			auto syncHubpVready = [&](uint32_t pipe) {
				const uint32_t hOff = rdna4modeset::kSeg2Hubp0Cntl + pipe * rdna4modeset::kSeg2HubpStride;
				const uint32_t cur = rd2(hOff);
				if (cur != 0xFFFFFFFFu) {
					const uint32_t next = vreadyAfterVsync ? (cur | (1u << 8)) : (cur & ~(1u << 8));
					commitOk &= safe_wr(hw, 2u, hOff, next);
				} else {
					commitOk = false;
				}
			};
			syncHubpVready(primaryPipe);
			if (activeUseOdm && targetPartner < rdna4det::kNumPipes) {
				syncHubpVready(targetPartner);
			}
		}

		// Unblank primary DPG inside the atomic lock when not using an external ODM hook.
		if (!(effGeom->applyOdmHook && needOdmCommit)) {
			commitOk &= rdna4modeset::resizeWr(
			    rio, 2u, rdna4modeset::kSeg2Dpg0Control + primaryPipe * rdna4modeset::kSeg2DpgStride, 0u);
		}
		commitOk &= safe_wr(hw, 2u, rdna4modeset::kSeg2Otg0MasterLock + otgOff, 0u);
		if (commitOk && effGeom->applyOdmHook && needOdmCommit) {
			odmTouched = true;
			const uint32_t odmPartner = activeUseOdm ? targetPartner : priorPartner;
			commitOk &= effGeom->applyOdmHook(
			    effGeom->applyOdmCookie, route.otg, primaryPipe, odmPartner, activeUseOdm,
			    target.width, target.height, plan.useDsc,
			    plan.useDsc ? activeDscParams.numSlicesH : 0u,
			    plan.useDsc ? activeDscParams.sliceChunkSize : 0u);
			if (commitOk) {
				commitOk = rdna4modeset::dpgSetBlank(rio, primaryPipe, false);
			}
		}
		if (commitOk) {
			commitOk = waitOtgMask(rdna4modeset::kSeg2Otg0PipeUpd,
			                       rdna4modeset::kOtgUpdatePendingMask,
			                       0u, rdna4modeset::frame_verify_budget_us(wantMilliHz));
		}
		if (!commitOk) {
			res.status = HdmiSwitchStatus::ResizeFailed;
			res.failSubstage = HdmiFailSubstage::ResizeGeometry;
			rollback();
			return res;
		}
		res.resized = true;
	}

	if (plan.transport == HdmiTransport::HdmiFrl) {
		if (dcn41_hpo_hdmi_stream_enable(&frlIo, &hpoStreamCfg) != DCN41_FRL_OK) {
			res.status = HdmiSwitchStatus::FifoResyncFailed;
			rollback();
			return res;
		}
		(void)dcn41_hpo_hdmi_stream_set_avmute(&frlIo, false);
	} else {
		if (!detail::reset_and_enable_dig_fifo(hw, digBase, isY420 ? 1u : 0u)) {
			res.status = HdmiSwitchStatus::FifoResyncFailed;
			rollback();
			return res;
		}
		(void)safe_rmw(hw, 2u, kSeg2Dig0HdmiGc + digBase, kHdmiGcAvMuteBit, 0u);
	}

	if (leavingHdr10) {
		const uint32_t fStart = rd2(rdna4modeset::kSeg2Otg0StatusFrame + otgOff);
		const uint64_t tStart = hw.nowUs(hw.cookie);
		if (fStart != 0xFFFFFFFFu) {
			for (;;) {
				const uint32_t fNow = rd2(rdna4modeset::kSeg2Otg0StatusFrame + otgOff);
				if (fNow == 0xFFFFFFFFu || static_cast<uint32_t>(fNow - fStart) >= 2u) break;
				const uint64_t tNow = hw.nowUs(hw.cookie);
				if (tNow < tStart || (tNow - tStart) >= 60000ULL) break;
				hw.delayUs(hw.cookie, 1000u);
			}
		}
		if (plan.transport == HdmiTransport::HdmiFrl) {
			(void)dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpgSlotHdrSmd);
		} else {
			(void)safe_rmw(hw, 2u, kSeg2Dig0HdmiGenPktCtrl0 + digBase,
			               kHdmiGen3SendBit | kHdmiGen3ContBit, 0u);
		}
	}

	// 7. Wait one stabilized frame after DIG FIFO resync so transition underflow latches settle,
	//    re-verify HDMI 2.0 SCDC TMDS_Config once live TMDS clock is running, clear the latch
	//    (never touching bit 0 soft reset), then verify rate and live underflow.
	if (verifyFrames) {
		const uint32_t settlePollUs = rdna4modeset::frame_verify_poll_us(wantMilliHz);
		const uint32_t fSettle0 = rd2(rdna4modeset::kSeg2Otg0StatusFrame + otgOff);
		const uint64_t tSettle0 = hw.nowUs(hw.cookie);
		if (fSettle0 != 0xFFFFFFFFu) {
			for (;;) {
				const uint32_t fNow = rd2(rdna4modeset::kSeg2Otg0StatusFrame + otgOff);
				if (fNow == 0xFFFFFFFFu || fNow != fSettle0) break;
				const uint64_t tNow = hw.nowUs(hw.cookie);
				if (tNow < tSettle0 || (tNow - tSettle0) >= 60000ULL) break;
				hw.delayUs(hw.cookie, settlePollUs);
			}
		}
	}

	// HDMI 2.1a Table 10-12: clear CVTEM PB0.New (bit 7) via frame-synchronized update
	// once the initial frame has transmitted with New=1.
	if (plan.transport == HdmiTransport::HdmiFrl && plan.useDsc && res.cvtemUploaded) {
		if (rdna4hdmifrl::clear_hdmi_hpo_dsc_emp_new_bit(&frlIo, activeDscParams, target, hpoStreamCfg.tb)) {
			res.cvtemNewCleared = true;
		}
	}

	// HDMI 2.0 SCDC spec: sinks automatically clear SCDC 0x20 (Scrambling_Enable /
	// TMDS_Bit_Clock_Ratio) whenever TMDS clock was absent >100 ms (such as cold-start
	// PHY bringup). Re-assert TMDS_Config after live TMDS clock + DIG FIFO are active.
	if (plan.transport != HdmiTransport::HdmiFrl && plan.scrambling && hw.scdcWrite) {
		uint8_t curTmdsCfg = 0u;
		const uint8_t wantMask = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
		const bool needReassert =
		    !hw.scdcRead ||
		    !hw.scdcRead(hw.cookie, route.ddcLine, kScdcTmdsConfig, &curTmdsCfg, 1u) ||
		    ((curTmdsCfg & wantMask) != (plan.scdcTmdsConfig & wantMask));
		if (needReassert) {
			const uint8_t srcVer = 1u;
			(void)scdcWriteBounded(kScdcSourceVersion, &srcVer, 1u);
			(void)scdcWriteBounded(kScdcTmdsConfig, &plan.scdcTmdsConfig, 1u);
		}
	}

	uint32_t optcG = rd2(rdna4modeset::kSeg2OptcInGlobal + odmOff);
	if (optcG != 0xFFFFFFFFu && (optcG & rdna4det::kOptcSoftResetBit) == 0u) {
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcInGlobal + odmOff,
		              (optcG & ~rdna4det::kOptcWriteClearMask) | rdna4det::kOptcUnderflowClear);
		(void)safe_wr(hw, 2u, rdna4modeset::kSeg2OptcInGlobal + odmOff,
		              optcG & ~rdna4det::kOptcWriteClearMask);
	}

	if (verifyFrames) {
		const uint32_t budgetUs = rdna4modeset::frame_verify_budget_us(wantMilliHz);
		const uint32_t pollUs = rdna4modeset::frame_verify_poll_us(wantMilliHz);
		const uint64_t t0 = hw.nowUs(hw.cookie);
		const uint32_t f0 = rd2(rdna4modeset::kSeg2Otg0StatusFrame + otgOff);
		bool mmioLost = (f0 == UINT32_MAX);
		rdna4modeset::FrameVerify fv { f0, 0u, 0ULL, 0u, false };
		uint64_t t1 = t0;
		uint32_t f1 = f0;
		while (!mmioLost && t1 >= t0 && (t1 - t0) < budgetUs) {
			hw.delayUs(hw.cookie, pollUs);
			t1 = hw.nowUs(hw.cookie);
			f1 = rd2(rdna4modeset::kSeg2Otg0StatusFrame + otgOff);
			if (f1 == UINT32_MAX) { mmioLost = true; break; }
			if (rdna4modeset::frame_verify_step(fv, f1, t1)) break;
		}
		uint32_t df = 0u;
		uint64_t dtUs = 0ULL;
		if (!mmioLost) {
			df = (fv.synced && fv.frames >= rdna4modeset::kFrameVerifyMinFrames && t1 > fv.tEdgeUs)
			         ? fv.frames
			         : (f1 - f0);
			dtUs = (fv.synced && fv.frames >= rdna4modeset::kFrameVerifyMinFrames && t1 > fv.tEdgeUs)
			           ? (t1 - fv.tEdgeUs)
			           : ((t1 > t0) ? (t1 - t0) : 0ULL);
		}
		auto captureRateDiag = [&]() {
			res.rateDiagOtgCtrl = rd2(rdna4modeset::kSeg2Otg0Control + otgOff);
			res.rateDiagOtgClk  = rd2(rdna4modeset::kSeg2Otg0ClkCtrl + otgOff);
			res.rateDiagDtoDiv  = hw.rdSeg(hw.cookie, 1u, rdna4modeset::kSeg1OtgPixRateDiv);
			res.rateDiagF0      = f0;
			res.rateDiagF1      = f1;
			res.rateDiagDtUs    = static_cast<uint32_t>(dtUs & 0xFFFFFFFFULL);
			res.diagReg         = res.rateDiagOtgClk;
		};
		if (mmioLost || df == 0u || dtUs == 0ULL) {
			captureRateDiag();
			res.status = HdmiSwitchStatus::RateMismatch;
			rollback();
			return res;
		}
		res.measuredMilliHz = rdna4modeset::measured_milli_hz(df, dtUs);
		const uint32_t diff = (res.measuredMilliHz >= wantMilliHz)
		                          ? (res.measuredMilliHz - wantMilliHz)
		                          : (wantMilliHz - res.measuredMilliHz);
		if (static_cast<uint64_t>(diff) * 100ULL > static_cast<uint64_t>(wantMilliHz) * 15ULL + 1500000ULL) {
			captureRateDiag();
			res.status = HdmiSwitchStatus::RateMismatch;
			rollback();
			return res;
		}
	}

	// Match DCN 4.01 kOptcUnderflowMask (0x2400: bits 10 & 13); exclude non-underflow bit 11 (0x0800).
	// Cold-start link bringup and detached-plane runtime switches run before HUBP/DPP/MPC plane attach,
	// so OPTC has no pixel producer yet; bringup_secondary_plane verifies zero OPTC/HUBP underflow live.
	if (!coldStart && !plan.detachedPlane) {
		optcG = rd2(rdna4modeset::kSeg2OptcInGlobal + odmOff);
		if (optcG != 0xFFFFFFFFu && (optcG & rdna4det::kOptcUnderflowMask) != 0u) {
			res.status = HdmiSwitchStatus::Underflow;
			res.diagReg = optcG;
			rollback();
			return res;
		}
	}

	if (res.fault.lost) {
		res.status = HdmiSwitchStatus::SnapshotFailed;
		return res;
	}
	if (priorPartner < rdna4det::kNumPipes && (!activeUseOdm || priorPartner != targetPartner)) {
		rdna4modeset::disableOdmPartnerPipe(rio, priorPartner);
	}
	res.odmCombined = activeUseOdm;
	res.partnerPipe = activeUseOdm ? targetPartner : rdna4modeset::kNoPartnerPipe;
	res.activeTransport = plan.transport;
	res.status = HdmiSwitchStatus::Ok;
	return res;
}

// Enter or exit HDMI HDR10 signaling on a live OTG without performing a full link modeset.
// Supports both DIO TMDS (VPG0..3) and HPO HDMI 2.1 FRL (VPG4). When exiting HDR10,
// transmits the SDR EOTF=0 DRM InfoFrame for >= 2 live frames before disabling slot 3.
inline bool sync_hdmi_hdr10_signaling(const rdna4modeset::Hw &hw,
                                      uint32_t otg,
                                      uint32_t dig,
                                      bool wantHdr,
                                      const rdna4modeset::HdrMeta &hdrMeta,
                                      HdmiPixelEncoding pixelEncoding = HdmiPixelEncoding::Rgb444,
                                      uint32_t primaryPipe = 0xFFFFFFFFu,
                                      uint8_t vic = 0u) {
	if (!hw.rdSeg || !hw.wrSeg || otg >= 4u || dig >= 4u) return false;
	const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
	const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
	const bool isY420 = (pixelEncoding == HdmiPixelEncoding::YCbCr420);

	rdna4modeset::HdrMeta meta = wantHdr ? hdrMeta : rdna4modeset::HdrMeta {};
	if (!wantHdr) {
		meta.eotf = rdna4modeset::kHdrEotfSdr;
		meta.metadataType = 0u;
	}
	uint8_t drmPkt[36] {};
	pack_hdmi_hdr_infoframe(meta, drmPkt);
	uint8_t aviPkt[36] {};
	AviInfoParams avi {};
	avi.encoding    = pixelEncoding;
	avi.colorimetry = wantHdr ? HdmiColorimetry::Bt2020Rgb
	                          : (isY420 ? HdmiColorimetry::Bt709 : HdmiColorimetry::DefaultSrgb);
	avi.quantRange  = isY420 ? HdmiQuantRange::Limited : HdmiQuantRange::Full;
	avi.vic         = vic;
	pack_hdmi_avi_infoframe(avi, aviPkt);

	auto waitFrames = [&](uint32_t minFrames) {
		if (!hw.nowUs || !hw.delayUs) return;
		const uint32_t fStart = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0StatusFrame + ob);
		const uint64_t tStart = hw.nowUs(hw.cookie);
		if (fStart == 0xFFFFFFFFu) return;
		for (;;) {
			const uint32_t fNow = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0StatusFrame + ob);
			if (fNow == 0xFFFFFFFFu || static_cast<uint32_t>(fNow - fStart) >= minFrames) break;
			const uint64_t tNow = hw.nowUs(hw.cookie);
			if (tNow < tStart || (tNow - tStart) >= 80000ULL) break;
			hw.delayUs(hw.cookie, 1000u);
		}
	};

	const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + ob);
	const bool isHpoFrl = (otgCtrl != 0xFFFFFFFFu) &&
	                      (((otgCtrl & DCN41_OTG_OUT_MUX_MASK) >> DCN41_OTG_OUT_MUX_SHIFT) ==
	                       DCN41_OTG_OUT_MUX_HPO);
	if (isHpoFrl) {
		struct dcn41_hdmi_frl_io frlIo { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };
		// Use frame-synchronized VPG4 update on a live HPO FRL stream to avoid mid-frame packet tear.
		if (dcn41_hpo_hdmi_upload_vpg4_packet_ex(&frlIo, kVpgSlotAvi, aviPkt, 2u, false, true, true) != DCN41_FRL_OK ||
		    dcn41_hpo_hdmi_upload_vpg4_packet_ex(&frlIo, kVpgSlotHdrSmd, drmPkt, 2u, false, true, true) != DCN41_FRL_OK) {
			return false;
		}
		if (!wantHdr) {
			waitFrames(3u);
			(void)dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpgSlotHdrSmd);
		}
		return true;
	}

	if (isY420) {
		const uint32_t pipe = (primaryPipe < 4u) ? primaryPipe : otg;
		if (!rdna4hdmi420::program_mpc_output_csc(hw, pipe, true, wantHdr)) {
			return false;
		}
	}
	const bool aviOk = rdna4modeset::uploadVpgGenericPacket(hw, dig, kVpgSlotAvi, aviPkt);
	const bool drmOk = rdna4modeset::uploadVpgGenericPacket(hw, dig, kVpgSlotHdrSmd, drmPkt);
	const uint32_t gen0 = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db);
	if (!aviOk || !drmOk || gen0 == 0xFFFFFFFFu) return false;

	const uint32_t hdrBits = kHdmiGen3SendBit | kHdmiGen3ContBit;
	const uint32_t aviBits = kHdmiGen0SendBit | kHdmiGen0ContBit;
	if (wantHdr) {
		return hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db, gen0 | aviBits | hdrBits);
	}

	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db, gen0 | aviBits | hdrBits)) {
		return false;
	}
	waitFrames(2u);
	return hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db, (gen0 | aviBits) & ~hdrBits);
}

// Return the sink to TMDS: it keeps its FRL state over a warm restart, and firmware sends TMDS.
inline void clear_sink_frl_config(const HdmiHw &hw, uint32_t ddcLine) {
	if (!hw.scdcWrite) return;
	const uint8_t zero = 0u;
	(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcConfig1, &zero, 1u);
	(void)hw.scdcWrite(hw.cookie, ddcLine, kScdcTmdsConfig, &zero, 1u);
}

// Cleanly exit HDMI 2.1 HPO FRL and clear sink SCDC Config_1 / TMDS_Config on S5
// shutdown or warm restart so UEFI GOP / BIOS POST / OpenCore boot on a DIO TMDS
// link instead of hitting a black screen against a sink latched in FRL mode.
inline bool quiesce_hdmi_frl_for_shutdown(const HdmiHw &hw,
                                          const HdmiRoute &route,
                                          bool odmCombined = false,
                                          uint32_t partnerPipe = rdna4modeset::kNoPartnerPipe) {
	if (!hw.rdSeg || !hw.wrSeg || route.otg >= 4u || route.link >= 4u) return false;
	const uint32_t otgOff = route.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t muxReg = DCN41_SEG2_PHY_MUX0_CONTROL + route.link * DCN41_SEG2_PHY_MUX_STRIDE;
	const uint32_t otgCtrl = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + otgOff);
	const uint32_t phyMux = hw.rdSeg(hw.cookie, 2u, muxReg);
	if (otgCtrl == 0xFFFFFFFFu || phyMux == 0xFFFFFFFFu) return false;

	const bool otgHpo =
	    (((otgCtrl & DCN41_OTG_OUT_MUX_MASK) >> DCN41_OTG_OUT_MUX_SHIFT) == DCN41_OTG_OUT_MUX_HPO);
	const bool phyFrl =
	    ((phyMux & DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL);
	if (!otgHpo && !phyFrl) return true;

	struct dcn41_hdmi_frl_io frlIo { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };
	rdna4modeset::Hw msHw {};
	msHw.cookie  = hw.cookie;
	msHw.rdSeg   = hw.rdSeg;
	msHw.wrSeg   = hw.wrSeg;
	msHw.delayUs = hw.delayUs;

	rdna4hdmifrl::disable_hdmi_hpo_dsc_emp(&frlIo);
	(void)dcn41_hpo_hdmi_stream_disable(&frlIo, route.otg);
	const bool hasPartner = odmCombined && partnerPipe < rdna4det::kNumPipes && partnerPipe != route.otg;
	(void)rdna4hdmifrl::configure_hdmi_hpo_dsc(
	    msHw, route.otg, route.otg, false, nullptr, hasPartner, partnerPipe);

	clear_sink_frl_config(hw, route.ddcLine);

	// Stop OTG immediately and return OTG_OUT_MUX to DIO so VBIOS/UEFI GOP sees clean DIO state.
	(void)safe_rmw(hw, 2u, rdna4modeset::kSeg2Otg0Control + otgOff,
	               0x301u | DCN41_OTG_OUT_MUX_MASK,
	               (2u << 8) | (DCN41_OTG_OUT_MUX_DIO << DCN41_OTG_OUT_MUX_SHIFT));
	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t oc = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + otgOff);
		if (oc == 0xFFFFFFFFu || (oc & 0x10001u) == 0u || elapsed >= 35000u) break;
		const uint32_t step = (elapsed < 1000u) ? 100u : 1000u;
		if (hw.delayUs) hw.delayUs(hw.cookie, step);
		elapsed += step;
	}

	if (hw.frlPhyOp) {
		uint8_t zeros[4] {};
		(void)hw.frlPhyOp(hw.cookie, 0u, 0u, 0u, zeros);
	} else {
		(void)dcn41_hpo_hdmi_link_disable(&frlIo);
		(void)dcn41_hpo_hdmi_disable_char_clocks(&frlIo, route.link);
	}
	(void)dcn41_hpo_hdmi_disable_clocks(&frlIo, route.otg, route.link);
	(void)safe_rmw(hw, 1u, rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u, 0x1090u, 0u);
	(void)safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Phase + route.otg * 4u, 0u);
	(void)safe_wr(hw, 1u, rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u, 0u);
	(void)safe_rmw(hw, 1u, rdna4hdmiauto::kSeg1DtbclkPCntl, 0x7u << (route.otg * 3u), 0u);
	return true;
}

} // namespace rdna4hdmi
