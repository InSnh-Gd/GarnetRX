// dcn41_hdmi_auto_pure.h: Unified automatic DP + HDMI dual-display policy,
// EDID/CTA/SCDC HDMI mode negotiation, dynamic CRB/DET dual-pipe arbitration,
// and parameterized HDMI DPMS / HPD / S3 state machine.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "agdc_types.h"
#include "amd/garnet_boot_default_pure.h"
#include "amd/garnet_latch_pure.h"
#include "amd/smu_dal_pure.h"
#include "dcn41_atom_pure.h"
#include "dcn41_det_pure.h"
#include "dcn41_dml21_bridge.h"
#include "dcn41_dpms_pure.h"
#include "dcn41_hpd_pure.h"
#include "dcn_cold_link_pure.h"
#include "dcn_dp_dual_mode_pure.h"
#include "dcn_hdmi_y420_pure.h"
#include "edid_modes_pure.h"

namespace rdna4hdmiauto {

constexpr uint32_t kHdmi14TmdsCeilingKhz   = 340000u; // HDMI 1.4 TMDS max without scrambling
constexpr uint32_t kHdmiTmdsSafeCeilingKhz = 600000u; // HDMI 2.0 TMDS max with SCDC scrambling
constexpr uint32_t kDviBaselineTmdsKhz     = 165000u; // Single-link DVI baseline
constexpr uint32_t kDefaultHpdDebounceMs      = 150u;
constexpr uint32_t kDefaultMaxFailures        = 3u;
constexpr uint32_t kShortPulseWakeCooldownMs  = 2000u;
constexpr uint32_t kMaxSecondaryFallbackModes = 6u;
constexpr uint32_t kSecondaryFallbackBudgetMs = 3000u;
constexpr uint32_t kMinSecondaryDetSegs    = rdna4det::kDisp2DetSegs; // 3 segments (192 KiB)
constexpr uint32_t kMinPrimaryDetSegs      = rdna4det::kDisp2DetSegs; // Never starve primary below 3 segs

// Compute a fair total CRB DET segment reserve for `secondaryHeadCount` secondary
// pipes so high-bandwidth secondary displays (e.g. 4K60 HDMI) are not starved at 3
// segments while primary hogs 17 segments.
inline uint32_t secondary_det_reserve_segs(uint32_t secondaryHeadCount,
                                           bool primaryOdm,
                                           uint32_t compbufSegs) {
	if (secondaryHeadCount == 0u) return 0u;
	const uint32_t priPipes = primaryOdm ? 2u : 1u;
	const uint32_t totalPipes = priPipes + secondaryHeadCount;
	const uint32_t minSecTotal = secondaryHeadCount * kMinSecondaryDetSegs;
	const uint32_t minPriTotal = priPipes * kMinPrimaryDetSegs;
	if (compbufSegs >= rdna4det::kHardwareCrbBudgetSegs) return minSecTotal;
	const uint32_t avail = rdna4det::kHardwareCrbBudgetSegs - compbufSegs;
	if (avail <= minPriTotal + minSecTotal) return minSecTotal;
	const uint32_t perPipe = avail / totalPipes;
	const uint32_t fairSecTotal = secondaryHeadCount * ((perPipe > kMinSecondaryDetSegs) ? perPipe : kMinSecondaryDetSegs);
	const uint32_t maxSecTotal = avail - minPriTotal;
	return (fairSecTotal <= maxSecTotal) ? fairSecTotal : maxSecTotal;
}

// DCN 4.01 DPREFCLK nominal reference (720 MHz) and plausible range (rejects 100 MHz crystal).
constexpr uint32_t kDefaultDprefClkHz      = 720000000u;
constexpr uint32_t kMinPlausibleDprefClkHz = 400000000u;
constexpr uint32_t kMaxPlausibleDprefClkHz = 1200000000u;

// Cold-start secondary DP DCCG/PG/OPP register offsets (all inside dcn41_allow_ranges.h).
constexpr uint32_t kSeg1DtbclkPCntl         = 0x0068u; // DTBCLK_P_CNTL (abs 0x0128)
constexpr uint32_t kSeg1DccgGateDisable5    = 0x0069u; // DCCG_GATE_DISABLE_CNTL5 (abs 0x0129)
constexpr uint32_t kSeg2DccgGateDisable3    = 0x005au; // DCCG_GATE_DISABLE_CNTL3 (abs 0x351a)
constexpr uint32_t kSeg2Domain0PgConfig     = 0x0080u; // DOMAIN0_PG_CONFIG (abs 0x3540, stride 2)
constexpr uint32_t kSeg2Domain0PgStatus     = 0x0081u; // DOMAIN0_PG_STATUS (abs 0x3541, stride 2)
constexpr uint32_t kSeg2OppPipe0Control     = 0x188cu; // OPP_PIPE0_OPP_PIPE_CONTROL (abs 0x4d4c, stride 0x5a)
constexpr uint32_t kSeg2OppPipeStride       = 0x005au;

constexpr uint32_t dccg_gate_disable3_mask(uint32_t otg) {
	return (0x3u << (8u + 2u * otg)) | (0x3u << (20u + 2u * otg));
}

// Resolve true DCN 4.01 DPREFCLK in Hz from live CLK0 PLL + CLK2 DFS divider, or from an active
// primary OTG's DP_DTO_MODULO register, falling back to 720 MHz (never 100 MHz crystal).
inline uint32_t resolve_dpref_clk_hz(uint32_t clk0PllReq,
                                     uint32_t clk0DpRefDfs,
                                     uint32_t primaryDtoModulo) {
	if (clk0PllReq != 0u && clk0PllReq != 0xFFFFFFFFu &&
	    clk0DpRefDfs != 0xFFFFFFFFu && rdna4dal::dfs_did_ok(clk0DpRefDfs)) {
		const uint32_t vcoKhz = rdna4dal::vco_khz(clk0PllReq);
		if (vcoKhz > 0u) {
			const uint64_t hz = static_cast<uint64_t>(rdna4dal::did_khz(vcoKhz, clk0DpRefDfs)) * 1000ULL;
			if (hz >= kMinPlausibleDprefClkHz && hz <= kMaxPlausibleDprefClkHz) {
				return static_cast<uint32_t>(hz);
			}
		}
	}
	if (primaryDtoModulo >= kMinPlausibleDprefClkHz && primaryDtoModulo <= kMaxPlausibleDprefClkHz) {
		return primaryDtoModulo;
	}
	return kDefaultDprefClkHz;
}

// IEEE Registration Identifiers in CTA-861 Vendor-Specific Data Blocks (little-endian wire order).
constexpr uint32_t kIeeeOuiHdmi14    = 0x000C03u;
constexpr uint32_t kIeeeOuiHdmiForum = 0xC45DD8u;

// DCN 4.1 global sync defaults matching optc1_program_timing / VBIOS GOP.
constexpr uint32_t kVstartupLines = 13u;
constexpr uint32_t kVupdateOffset = 680u;
constexpr uint32_t kVupdateWidth  = 320u;
constexpr uint32_t kVreadyOffset  = 300u;

// ---- Unified boot-arg policy (garnet-multi-display default ON; =0 disables;
//      legacy garnet-dual-display=0 honored when garnet-multi-display is absent) ----

using rdna4latch::kLatchUnset;
using rdna4latch::kLatchOff;
using rdna4latch::kLatchOn;

inline bool multi_display_boot_enabled(bool multiPresent, uint32_t multiVal,
                                       bool legacyDualPresent = false, uint32_t legacyDualVal = 1u) {
	if (multiPresent) return garnetboot::on_unless_zero(true, multiVal);
	if (legacyDualPresent) return garnetboot::on_unless_zero(true, legacyDualVal);
	return true;
}

inline uint32_t multi_display_latch_value(bool multiPresent, uint32_t multiVal,
                                          bool legacyDualPresent = false, uint32_t legacyDualVal = 1u) {
	return multi_display_boot_enabled(multiPresent, multiVal, legacyDualPresent, legacyDualVal)
	           ? kLatchOn : kLatchOff;
}

inline bool dual_display_boot_enabled(bool present, uint32_t value) {
	return multi_display_boot_enabled(present, value);
}

inline uint32_t dual_display_latch_value(bool present, uint32_t value) {
	return multi_display_latch_value(present, value);
}

inline bool dual_display_latch_is_on(uint32_t latch) {
	return latch == kLatchOn;
}

inline bool multi_display_latch_is_on(uint32_t latch) {
	return latch == kLatchOn;
}

// Explicit garnet-dmubcmd=0 overrides default-ON garnet-dual-display so users can
// independently disable DMUB command submission without disabling dual-display.
inline bool dmub_cmd_effective(bool dmubArgPresent, uint32_t dmubArgVal, bool dualDisplayOn) {
	if (dmubArgPresent && dmubArgVal == 0u) return false;
	if (dmubArgPresent && dmubArgVal == 1u) return true;
	return dualDisplayOn;
}

struct EffectiveDualFlags {
	bool dualDisplay { false };
	bool disp2 { false };
	bool fb2 { false };
	bool m6 { false };
	bool m6Flip { false };
	bool m6Flip1 { false };
	bool dmubCmd { false };
	bool suppressSinglePipeDet0 { false };
	bool suppressSinglePipeFams2 { false };
};

// When garnet-dual-display is enabled (default ON unless =0), imply secondary display
// plumbing without neutralizing pre-boot m6 safety checks or starving single-monitor
// DET0/FAMS2 before a secondary pipe is actually active. Explicit garnet-dmubcmd=0
// still disables DMUB commands.
inline EffectiveDualFlags effective_dual_flags(bool dualDisplayOn,
                                               bool legacyDisp2,
                                               bool legacyFb2,
                                               bool legacyM6,
                                               bool legacyM6Flip,
                                               bool legacyM6Flip1,
                                               bool legacyDmubCmd,
                                               bool dmubCmdExplicitOff = false,
                                               bool secondaryActive = false) {
	EffectiveDualFlags f {};
	f.dualDisplay = dualDisplayOn;
	f.disp2       = dualDisplayOn || legacyDisp2;
	f.fb2         = dualDisplayOn || legacyFb2;
	f.m6          = legacyM6;
	f.m6Flip      = dualDisplayOn || legacyM6Flip;
	f.m6Flip1     = dualDisplayOn || legacyM6Flip1;
	f.dmubCmd     = !dmubCmdExplicitOff && (dualDisplayOn || legacyDmubCmd);
	f.suppressSinglePipeDet0  = legacyDisp2 || (dualDisplayOn && secondaryActive);
	f.suppressSinglePipeFams2 = legacyDisp2 || (dualDisplayOn && secondaryActive);
	return f;
}

// ---- Failure / status reasons and state machine enums ----

enum class DualDisplayState : uint8_t {
	Off       = 0u,
	Unplugged = 1u,
	Probing   = 2u,
	Active    = 3u,
	DpmsOff   = 4u,
	Faulted   = 5u,
};
using MultiDisplayState = DualDisplayState;

enum class Reason : uint8_t {
	Ok = 0u,
	Disabled,
	Unplugged,
	BadEdid,
	NoSafeMode,
	FrlUnsupported,
	CrbBudgetInsufficient,
	PrimaryCollision,
	DmubFailed,
	PipeBringupFailed,
	NubPublishFailed,
	PrimaryNotReady,
	DpmsOff,
	S3Suspended,
	Busy,
	MmioUnavailable,
};

inline const char *state_name(DualDisplayState st) {
	switch (st) {
		case DualDisplayState::Off:       return "off";
		case DualDisplayState::Unplugged: return "unplugged";
		case DualDisplayState::Probing:   return "probing";
		case DualDisplayState::Active:    return "active";
		case DualDisplayState::DpmsOff:   return "dpms-off";
		case DualDisplayState::Faulted:   return "faulted";
	}
	return "unknown";
}

inline const char *reason_name(Reason r) {
	switch (r) {
		case Reason::Ok:                    return "ok";
		case Reason::Disabled:              return "disabled";
		case Reason::Unplugged:             return "unplugged";
		case Reason::BadEdid:               return "bad-edid";
		case Reason::NoSafeMode:            return "no-safe-mode";
		case Reason::FrlUnsupported:        return "frl-unsupported";
		case Reason::CrbBudgetInsufficient: return "crb-budget";
		case Reason::PrimaryCollision:      return "primary-collision";
		case Reason::DmubFailed:            return "dmub-failed";
		case Reason::PipeBringupFailed:     return "pipe-bringup-failed";
		case Reason::NubPublishFailed:      return "nub-publish-failed";
		case Reason::PrimaryNotReady:       return "primary-not-ready";
		case Reason::DpmsOff:               return "dpms-off";
		case Reason::S3Suspended:           return "s3-suspended";
		case Reason::Busy:                  return "busy";
		case Reason::MmioUnavailable:       return "mmio-unavailable";
	}
	return "unknown";
}

// ---- HDMI sink CTA-861 VSDB / HF-VSDB + SCDC capability parsing ----

struct HdmiSinkCaps {
	bool valid { false };
	bool isHdmi { false };
	bool hasHfVsdb { false };
	bool scdcPresent { false };
	bool scdcReadRequest { false };
	bool supportsScrambleBelow340 { false };
	uint8_t maxFrlRateCode { 0u }; // HF-VSDB byte 7 [7:4] (0=none, 1..6=FRL 3x3..4x12G)
	uint32_t maxTmdsClockKhz { 0u };
	// Extended HDMI 2.1a HF-VSDB (OUI 0xC45DD8 bytes 8..13) / CTA-861-H HF-SCDB (ext 0x79) capabilities.
	bool hasHfScdb { false };
	bool fvaSupported { false };
	bool allmSupported { false };
	bool qmsSupported { false };
	uint16_t vrrMinHz { 0u };
	uint16_t vrrMaxHz { 0u };
	bool dsc12Supported { false };          // byte 11 bit 7 (DSC_1p2)
	bool dscNative420 { false };            // byte 11 bit 6
	bool dscAllBpp { false };               // byte 11 bit 3
	bool dsc10bpc { false };                // byte 11 bit 0
	bool dsc12bpc { false };                // byte 11 bit 1
	bool dsc16bpc { false };                // byte 11 bit 2
	uint8_t dscMaxFrlRateCode { 0u };       // byte 12 [7:4] (0..6)
	uint8_t dscMaxSlicesCode { 0u };        // byte 12 [3:0] (HDMI 2.1a Table 10-7)
	uint8_t dscTotalChunkKBytes { 0u };     // byte 13 [5:0] (total chunk bytes = (val + 1) * 1024)
	bool dscTotalChunkKBytesValid { false };
	// Passive DP++ dual-mode adapter caps (populated when a DP connector operates via DP++ TMDS).
	bool passiveDpPlus { false };
	uint8_t dpDualModeType { 0u };
	uint32_t dpDualModeMaxTmdsKhz { 0u };
	// CTA-861 YCbCr 4:2:0 capabilities (Y420VDB 0x0E, Y420CMDB 0x0F, HF-VSDB/SCDB DC_*_420).
	rdna4hdmi420::HdmiY420Caps y420 {};
};

struct ScdcProbe {
	bool attempted { false };
	bool readable { false };
	uint8_t sinkVersion { 0u };   // SCDC 0x01: >= 1 on HDMI 2.0+ sinks
	uint8_t tmdsConfig { 0u };    // SCDC 0x20: bit0=scrambling, bit1=1/40 bit clock ratio
	uint8_t statusFlags0 { 0u };  // SCDC 0x40: clock/ch0..2 lock
};

// Parse common HDMI Forum capability payload shared by HF-VSDB (starting at byte 4 = Version)
// and CTA-861-H HF-SCDB (ext tag 0x79, starting at byte 2 = Version).
inline void parse_hf_caps_body(const uint8_t *body, size_t bodyLen,
                               HdmiSinkCaps *out, uint32_t *hfMaxKhz) {
	if (!body || bodyLen < 1u || !out) return;
	out->isHdmi = true;
	if (bodyLen >= 2u && body[1] != 0u) {
		const uint32_t khz = static_cast<uint32_t>(body[1]) * 5000u;
		if (hfMaxKhz && khz > *hfMaxKhz) *hfMaxKhz = khz;
	}
	if (bodyLen >= 3u) {
		const uint8_t b6 = body[2];
		if ((b6 & 0x80u) != 0u) out->scdcPresent = true;
		if ((b6 & 0x40u) != 0u) out->scdcReadRequest = true;
		if ((b6 & 0x08u) != 0u) out->supportsScrambleBelow340 = true;
	}
	if (bodyLen >= 4u) {
		const uint8_t frl = static_cast<uint8_t>((body[3] >> 4) & 0x0Fu);
		if (frl <= 6u && frl > out->maxFrlRateCode) out->maxFrlRateCode = frl;
	}
	if (bodyLen >= 5u) {
		const uint8_t b8 = body[4];
		if ((b8 & 0x80u) != 0u) out->fvaSupported = true;
		if ((b8 & 0x02u) != 0u) out->allmSupported = true;
	}
	if (bodyLen >= 7u) {
		const uint16_t vmin = static_cast<uint16_t>(body[5] & 0x3Fu);
		const uint16_t vmax = static_cast<uint16_t>((static_cast<uint16_t>(body[5] & 0xC0u) << 2) | body[6]);
		if (vmin > 0u && vmax >= vmin) {
			if (out->vrrMinHz == 0u || vmin < out->vrrMinHz) out->vrrMinHz = vmin;
			if (vmax > out->vrrMaxHz) out->vrrMaxHz = vmax;
		}
	}
	if (bodyLen >= 8u) {
		const uint8_t b11 = body[7];
		if ((b11 & 0x80u) != 0u) out->dsc12Supported = true;
		if ((b11 & 0x40u) != 0u) out->dscNative420 = true;
		if ((b11 & 0x08u) != 0u) out->dscAllBpp = true;
		if ((b11 & 0x04u) != 0u) out->dsc16bpc = true;
		if ((b11 & 0x02u) != 0u) out->dsc12bpc = true;
		if ((b11 & 0x01u) != 0u) out->dsc10bpc = true;
	}
	if (bodyLen >= 9u) {
		const uint8_t b12 = body[8];
		const uint8_t dscFrl = static_cast<uint8_t>((b12 >> 4) & 0x0Fu);
		const uint8_t dscSlices = static_cast<uint8_t>(b12 & 0x0Fu);
		if (dscFrl <= 6u && dscFrl > out->dscMaxFrlRateCode) out->dscMaxFrlRateCode = dscFrl;
		if (dscSlices > out->dscMaxSlicesCode) out->dscMaxSlicesCode = dscSlices;
	}
	if (bodyLen >= 10u) {
		if ((body[9] & 0x40u) != 0u) out->qmsSupported = true;
		const uint8_t chunkKb = static_cast<uint8_t>(body[9] & 0x3Fu);
		if (!out->dscTotalChunkKBytesValid || chunkKb > out->dscTotalChunkKBytes) {
			out->dscTotalChunkKBytes = chunkKb;
			out->dscTotalChunkKBytesValid = true;
		}
	}
}

inline bool parse_hdmi_cta_caps(const uint8_t *edid, size_t len, HdmiSinkCaps *out) {
	if (!out) return false;
	*out = HdmiSinkCaps {};
	if (!edid || len < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		return false;
	}
	out->valid = true;

	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, len, blockIndices);
	uint32_t hdmi14MaxKhz = 0u;
	uint32_t hfMaxKhz = 0u;

	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] != 0x02u || !rdna4edidmodes::blockChecksumOk(ext)) continue;
		const size_t dtdStart = ext[2];
		if (dtdStart <= 4u || dtdStart > rdna4edidmodes::BlockSize - 1u) continue;

		size_t pos = 4u;
		while (pos < dtdStart) {
			const uint8_t hdr = ext[pos];
			const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x07u);
			const size_t dbLen = static_cast<size_t>(hdr & 0x1Fu);
			if (pos + 1u + dbLen > dtdStart) break;

			if (tag == 3u && dbLen >= 3u) { // CTA-861 Vendor-Specific Data Block
				const uint32_t oui = rdna4edidmodes::readLe24(ext + pos + 1u);
				if (oui == kIeeeOuiHdmi14) {
					out->isHdmi = true;
					if (dbLen >= 7u && ext[pos + 7u] != 0u) {
						const uint32_t khz = static_cast<uint32_t>(ext[pos + 7u]) * 5000u;
						if (khz > hdmi14MaxKhz) hdmi14MaxKhz = khz;
					}
				} else if (oui == kIeeeOuiHdmiForum && dbLen >= 4u) {
					out->hasHfVsdb = true;
					parse_hf_caps_body(ext + pos + 4u, dbLen - 3u, out, &hfMaxKhz);
				}
			} else if (tag == 7u && dbLen >= 4u && ext[pos + 1u] == 0x79u) { // CTA-861-H HF-SCDB
				// Two reserved bytes follow the extended tag; the HF-VSDB body starts after them.
				out->hasHfScdb = true;
				parse_hf_caps_body(ext + pos + 4u, dbLen - 3u, out, &hfMaxKhz);
			}
			pos += 1u + dbLen;
		}
	}

	uint32_t maxKhz = (hfMaxKhz > hdmi14MaxKhz) ? hfMaxKhz : hdmi14MaxKhz;
	if (maxKhz == 0u) {
		// HDMI 1.4 sinks may omit byte 7 (implied up to 340 MHz); DVI defaults to 165 MHz.
		maxKhz = out->isHdmi ? kHdmi14TmdsCeilingKhz : kDviBaselineTmdsKhz;
	}
	out->maxTmdsClockKhz = maxKhz;
	(void)rdna4hdmi420::parse_cta_y420_caps(edid, len, &out->y420);
	return true;
}

// Conservative TMDS pixel clock ceiling:
// - Never exceeds 600 MHz (unproven HDMI 2.1 FRL >600 MHz is refused and falls back to TMDS).
// - Rates >340 MHz require HF-VSDB + SCDC present + live readable SCDC sinkVersion >= 1.
// - Passive DP++ adapters additionally clamp to their VESA DP++ TMDS clock limit (165 MHz Type 1,
//   or adapter MAX_TMDS_CLOCK for Type 2).
inline uint32_t effective_tmds_ceiling_khz(const HdmiSinkCaps &caps, const ScdcProbe &scdc) {
	if (!caps.valid) return 0u;
	uint32_t ceiling = caps.maxTmdsClockKhz;
	if (ceiling == 0u) {
		ceiling = caps.isHdmi ? kHdmi14TmdsCeilingKhz : kDviBaselineTmdsKhz;
	}
	if (caps.passiveDpPlus && caps.dpDualModeMaxTmdsKhz > 0u &&
	    ceiling > caps.dpDualModeMaxTmdsKhz) {
		ceiling = caps.dpDualModeMaxTmdsKhz;
	}
	if (ceiling > kHdmiTmdsSafeCeilingKhz) {
		ceiling = kHdmiTmdsSafeCeilingKhz;
	}
	const bool scdcReady = (caps.hasHfVsdb || caps.hasHfScdb) && caps.scdcPresent &&
	                       scdc.attempted && scdc.readable && scdc.sinkVersion >= 1u;
	if (ceiling > kHdmi14TmdsCeilingKhz && !scdcReady) {
		ceiling = kHdmi14TmdsCeilingKhz;
	}
	return ceiling;
}

// ---- Conservative secondary HDMI mode selection ----

struct HdmiNegotiatedMode {
	bool ok { false };
	Reason reason { Reason::BadEdid };
	HdmiSinkCaps caps {};
	rdna4edidmodes::DetailedTiming timing {};
	uint32_t pixelClockKhz { 0u };
	uint32_t tmdsCharRateKhz { 0u };
	uint32_t tmdsCeilingKhz { 0u };
	uint8_t bpc { 8u };         // Secondary HDMI default 8-bit SDR RGB 4:4:4; upgraded to 10-bit on HDR/30-bit modeset
	bool useYCbCr420 { false };
	bool hdrEnabled { false };  // Primary DP 10-bit/DSC/HDR10 remains isolated and untouched
	bool dscEnabled { false };
	uint8_t dscSlices { 0u };
	uint16_t dscBppX16 { 0u };
	bool isHdmiMode { false };
	bool needsTmdsScrambling { false };
	bool frlDowngraded { false };
	uint32_t matchedAbi2Index { 0u }; // 0=generic, 1=2560x1440@60 ABI2, 2=1920x1080@60 ABI2
	bool isDp { false };
	uint8_t dpLinkRate { 0u };        // DPCD BW code (0x06/0x0a/0x14/0x1e) when isDp
	uint8_t dpLanes { 0u };           // 1, 2, or 4 lanes when isDp
};

inline uint32_t abi2_index_for_timing(const rdna4edidmodes::DetailedTiming &t) {
	const uint32_t mhz = t.refreshMilliHz();
	if (mhz < 58000u || mhz > 62000u) return 0u;
	if (t.width == 2560u && t.height == 1440u) return 1u;
	if (t.width == 1920u && t.height == 1080u) return 2u;
	return 0u;
}

inline uint64_t mode_rank_score(const rdna4edidmodes::DetailedTiming &t, bool preferAbi2Profile) {
	const uint64_t pixels = static_cast<uint64_t>(t.width) * static_cast<uint64_t>(t.height);
	const uint32_t mhz = t.refreshMilliHz();
	const bool near60 = (mhz >= 58000u && mhz <= 62000u);
	const uint32_t abiIdx = abi2_index_for_timing(t);
	uint64_t score = pixels;
	if (preferAbi2Profile && abiIdx != 0u) score += 100000000ULL;
	if (t.preferred && near60) score += 20000000ULL;
	else if (near60) score += 10000000ULL;
	if (t.source == rdna4edidmodes::SourceEdid) score += 100000ULL;
	else if (t.source == rdna4edidmodes::SourceDisplayId) score += 50000ULL;
	// Prefer refresh close to 60 Hz when comparing same-resolution modes for secondary stability.
	const uint32_t dist60 = (mhz >= 60000u) ? (mhz - 60000u) : (60000u - mhz);
	const uint64_t hzBonus = (dist60 < 60000u) ? (60000u - dist60) : 0u;
	score += hzBonus;
	return score;
}

__attribute__((noinline))
inline HdmiNegotiatedMode probe_and_select_hdmi_mode(const uint8_t *edid,
                                                     size_t edidBytes,
                                                     const ScdcProbe &scdc,
                                                     bool preferAbi2Profile = false,
                                                     const rdna4dppp::DpDualModeCaps *dpDualMode = nullptr,
                                                     bool allowY420 = true) {
	HdmiNegotiatedMode res {};
	if (!parse_hdmi_cta_caps(edid, edidBytes, &res.caps)) {
		res.reason = Reason::BadEdid;
		return res;
	}
	if (dpDualMode && dpDualMode->passiveDpPlus) {
		rdna4dppp::apply_dp_dual_mode_to_hdmi_caps(&res.caps, *dpDualMode);
	}
	res.tmdsCeilingKhz = effective_tmds_ceiling_khz(res.caps, scdc);
	if (res.tmdsCeilingKhz == 0u) {
		res.reason = Reason::NoSafeMode;
		return res;
	}
	const bool scdcReady = (res.caps.hasHfVsdb || res.caps.hasHfScdb) && res.caps.scdcPresent &&
	                       scdc.attempted && scdc.readable && scdc.sinkVersion >= 1u;

	// Score all progressive EDID/CTA/DisplayID candidates incrementally to stay well below kernel stack limits.
	rdna4edidmodes::DetailedTiming scratch[6] {};
	size_t candCount = 0u;
	bool sawOverTmdsMode = false;
	bool haveBest = false;
	rdna4edidmodes::DetailedTiming best {};
	rdna4hdmi420::TmdsEncodingPlan bestEnc {};
	uint64_t bestScore = 0ULL;

	auto considerCand = [&](const rdna4edidmodes::DetailedTiming &t) {
		if (candCount >= 64u) return;
		if (t.interlaced || !t.pixelClockHz || !t.width || !t.height || !t.hBlank || !t.vBlank) return;
		if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank) return;
		candCount++;
		const uint64_t pclkKhz64 = (t.pixelClockHz + 500ULL) / 1000ULL;
		if (pclkKhz64 == 0ULL || pclkKhz64 > 0xFFFFFFFFULL) {
			sawOverTmdsMode = true;
			return;
		}
		if (t.width < 640u || t.height < 480u || t.width > 7680u || t.height > 4320u) return;
		const uint32_t mhz = t.refreshMilliHz();
		if (mhz < 24000u || mhz > 360000u) return;

		const rdna4hdmi420::TmdsEncodingPlan enc = rdna4hdmi420::plan_tmds_encoding(
		    t, static_cast<uint32_t>(pclkKhz64), 8u, res.caps.isHdmi,
		    res.tmdsCeilingKhz, scdcReady, res.caps.y420, allowY420);
		if (!enc.ok) {
			if (pclkKhz64 > kHdmiTmdsSafeCeilingKhz) {
				sawOverTmdsMode = true;
			}
			return;
		}

		const uint64_t score = mode_rank_score(t, preferAbi2Profile);
		const bool better = !haveBest || score > bestScore ||
		                    (score == bestScore && !enc.useYCbCr420 && bestEnc.useYCbCr420);
		if (better) {
			haveBest = true;
			best = t;
			bestEnc = enc;
			bestScore = score;
		}
	};

	const size_t nBase = rdna4edidmodes::parseBaseBlock(edid, scratch, 4u, nullptr);
	for (size_t i = 0u; i < nBase; ++i) considerCand(scratch[i]);

	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, edidBytes, blockIndices);
	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] == 0x02u) {
			const size_t nCta = rdna4edidmodes::parseCtaBlock(ext, scratch, 6u);
			for (size_t i = 0u; i < nCta; ++i) considerCand(scratch[i]);
			rdna4edidmodes::forEachCtaVic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerCand(vt);
				return candCount < 64u;
			});
			rdna4edidmodes::forEachCtaY420Vic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerCand(vt);
				return candCount < 64u;
			});
		} else if (ext[0] == 0x70u) {
			(void)rdna4edidmodes::forEachDisplayIdTiming(ext, [&](const rdna4edidmodes::DetailedTiming &dt) -> bool {
				considerCand(dt);
				return candCount < 64u;
			});
		}
	}

	if (!haveBest) {
		res.reason = sawOverTmdsMode ? Reason::FrlUnsupported : Reason::NoSafeMode;
		return res;
	}

	res.ok = true;
	res.reason = Reason::Ok;
	res.timing = best;
	res.pixelClockKhz = static_cast<uint32_t>((best.pixelClockHz + 500ULL) / 1000ULL);
	res.tmdsCharRateKhz = bestEnc.tmdsCharRateKhz;
	res.bpc = 8u;
	res.useYCbCr420 = bestEnc.useYCbCr420;
	res.hdrEnabled = false;
	res.dscEnabled = false;
	res.isHdmiMode = res.caps.isHdmi;
	res.needsTmdsScrambling = bestEnc.scrambling;
	res.frlDowngraded = sawOverTmdsMode;
	res.matchedAbi2Index = abi2_index_for_timing(best);
	return res;
}

// Conservative secondary DisplayPort 1.4 8b/10b mode negotiation (8bpc SDR RGB,
// no DSC/HDR on secondary so primary DP keeps full DSC/HDR headroom).
inline uint8_t dp_rate_code_for_max_mbps(uint32_t maxLinkRateMbps) {
	if (maxLinkRateMbps == 0u || maxLinkRateMbps >= 8100u) return 0x1eu; // HBR3 (UHBR capped at DP 1.4 8b/10b)
	if (maxLinkRateMbps >= 5400u) return 0x14u; // HBR2
	if (maxLinkRateMbps >= 2700u) return 0x0au; // HBR1
	return 0x06u; // RBR
}

__attribute__((noinline))
inline HdmiNegotiatedMode probe_and_select_dp_mode(const uint8_t *edid,
                                                   size_t edidBytes,
                                                   const rdna4aux::DpcdCaps &dpcd,
                                                   uint32_t maxLinkRateMbps = 0u) {
	HdmiNegotiatedMode res {};
	if (!edid || edidBytes < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		res.reason = Reason::BadEdid;
		return res;
	}
	const uint8_t lanes = rdna4modeset::effectiveMaxLanes(dpcd);
	const uint8_t sinkCap = rdna4modeset::effectiveMax8b10bRate(dpcd);
	if (!dpcd.valid || lanes == 0u || sinkCap < 0x06u) {
		res.reason = Reason::NoSafeMode;
		return res;
	}
	if (rdna4aux::dpcdBranchHasNoSink(dpcd)) {
		res.reason = Reason::Unplugged;
		return res;
	}
	const uint64_t pconMaxPclkHz = rdna4aux::pconEffectiveMaxPixelClockHz(dpcd, 8u);
	const uint8_t boardCap = dp_rate_code_for_max_mbps(maxLinkRateMbps);
	const uint8_t maxRate = (sinkCap < boardCap) ? sinkCap : boardCap;

	rdna4edidmodes::DetailedTiming scratch[6] {};
	size_t candCount = 0u;
	bool haveBest = false;
	rdna4edidmodes::DetailedTiming best {};
	uint64_t bestScore = 0ULL;
	uint8_t bestRate = 0u;

	auto minRateForTiming = [&](const rdna4edidmodes::DetailedTiming &t) -> uint8_t {
		if (t.pixelClockHz > pconMaxPclkHz) return 0u;
		const uint64_t reqKbps = rdna4aux::requiredRgbKbps(t.pixelClockHz, 8u);
		static constexpr uint8_t kRates[4] = { 0x06u, 0x0au, 0x14u, 0x1eu };
		for (uint8_t r : kRates) {
			if (r > maxRate) break;
			if (rdna4modeset::linkFitsBandwidth(r, lanes, reqKbps, 1003ULL, 1000ULL, false)) {
				return r;
			}
		}
		return 0u;
	};

	auto considerCand = [&](const rdna4edidmodes::DetailedTiming &t) {
		if (candCount >= 64u) return;
		if (t.interlaced || !t.pixelClockHz || !t.width || !t.height || !t.hBlank || !t.vBlank) return;
		if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank) return;
		candCount++;
		if (t.width < 640u || t.height < 480u || t.width > 7680u || t.height > 4320u) return;
		const uint32_t mhz = t.refreshMilliHz();
		if (mhz < 24000u || mhz > 360000u) return;
		const uint8_t neededRate = minRateForTiming(t);
		if (neededRate == 0u) return;

		const uint64_t score = mode_rank_score(t, false);
		if (!haveBest || score > bestScore) {
			haveBest = true;
			best = t;
			bestScore = score;
			bestRate = neededRate;
		}
	};

	const size_t nBase = rdna4edidmodes::parseBaseBlock(edid, scratch, 4u, nullptr);
	for (size_t i = 0u; i < nBase; ++i) considerCand(scratch[i]);

	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, edidBytes, blockIndices);
	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] == 0x02u) {
			const size_t nCta = rdna4edidmodes::parseCtaBlock(ext, scratch, 6u);
			for (size_t i = 0u; i < nCta; ++i) considerCand(scratch[i]);
			rdna4edidmodes::forEachCtaVic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerCand(vt);
				return candCount < 64u;
			});
		} else if (ext[0] == 0x70u) {
			(void)rdna4edidmodes::forEachDisplayIdTiming(ext, [&](const rdna4edidmodes::DetailedTiming &dt) -> bool {
				considerCand(dt);
				return candCount < 64u;
			});
		}
	}

	if (!haveBest) {
		res.reason = Reason::NoSafeMode;
		return res;
	}

	res.ok = true;
	res.reason = Reason::Ok;
	res.timing = best;
	res.pixelClockKhz = static_cast<uint32_t>((best.pixelClockHz + 500ULL) / 1000ULL);
	res.bpc = 8u;
	res.hdrEnabled = false;
	res.dscEnabled = false;
	res.isHdmiMode = false;
	res.isDp = true;
	res.dpLinkRate = bestRate;
	res.dpLanes = lanes;
	res.matchedAbi2Index = abi2_index_for_timing(best);
	return res;
}

// ---- Dynamic EDID/DPCD/CTA secondary fallback ladder (zero hardcoded modes) ----

struct SecondaryFallbackLadder {
	uint32_t count { 0u };
	HdmiNegotiatedMode modes[kMaxSecondaryFallbackModes] {};
	Reason failReason { Reason::NoSafeMode };
};

// Return true when secondary link fallback MUST abort immediately without walking
// remaining rungs (unplugged sink, shutdown/S3, monotonic time budget exhausted,
// or non-link failures such as bad EDID / busy lease / CRB / DMUB error).
constexpr bool should_abort_secondary_fallback(bool hpdHigh,
                                               Reason stepFailReason,
                                               uint64_t elapsedMs,
                                               uint32_t budgetMs = kSecondaryFallbackBudgetMs,
                                               bool stopping = false) {
	if (stopping || !hpdHigh) return true;
	if (elapsedMs >= static_cast<uint64_t>(budgetMs)) return true;
	switch (stepFailReason) {
	case Reason::PipeBringupFailed:
	case Reason::FrlUnsupported:
	case Reason::NoSafeMode:
		return false;
	default:
		return true;
	}
}

inline bool fallback_mode_equivalent(const HdmiNegotiatedMode &a, const HdmiNegotiatedMode &b) {
	return a.timing.width == b.timing.width &&
	       a.timing.height == b.timing.height &&
	       a.pixelClockKhz == b.pixelClockKhz &&
	       a.bpc == b.bpc &&
	       a.timing.refreshMilliHz() == b.timing.refreshMilliHz();
}

inline void insert_descending_fallback_rung(SecondaryFallbackLadder &out,
                                            const HdmiNegotiatedMode &cand,
                                            bool preferAbi2Profile) {
	if (out.count == 0u || cand.pixelClockKhz == 0u ||
	    cand.pixelClockKhz >= out.modes[0].pixelClockKhz) {
		return;
	}
	for (uint32_t i = 1u; i < out.count; ++i) {
		if (out.modes[i].pixelClockKhz == cand.pixelClockKhz) {
			if (mode_rank_score(cand.timing, preferAbi2Profile) >
			    mode_rank_score(out.modes[i].timing, preferAbi2Profile)) {
				out.modes[i] = cand;
			}
			return;
		}
	}
	uint32_t pos = out.count;
	for (uint32_t i = 1u; i < out.count; ++i) {
		if (cand.pixelClockKhz > out.modes[i].pixelClockKhz) {
			pos = i;
			break;
		}
	}
	if (pos >= kMaxSecondaryFallbackModes) return;
	const uint32_t newCount = (out.count < kMaxSecondaryFallbackModes)
	                              ? (out.count + 1u)
	                              : kMaxSecondaryFallbackModes;
	for (uint32_t j = newCount - 1u; j > pos; --j) {
		out.modes[j] = out.modes[j - 1u];
	}
	out.modes[pos] = cand;
	out.count = newCount;
}

inline void reset_fallback_ladder(SecondaryFallbackLadder *out) {
	if (!out) return;
	memset(static_cast<void *>(out), 0, sizeof(*out));
	out->failReason = Reason::NoSafeMode;
}

// Build an ordered secondary HDMI fallback ladder derived strictly from parsed
// EDID/CTA/DisplayID timings + SCDC caps directly into *out (avoids copying
// SecondaryFallbackLadder on the kernel stack).
inline void build_hdmi_fallback_ladder_into(const uint8_t *edid,
                                            size_t edidBytes,
                                            const ScdcProbe &scdc,
                                            bool preferAbi2Profile,
                                            SecondaryFallbackLadder *outPtr,
                                            const rdna4dppp::DpDualModeCaps *dpDualMode = nullptr,
                                            bool allowY420 = true) {
	if (!outPtr) return;
	reset_fallback_ladder(outPtr);
	SecondaryFallbackLadder &out = *outPtr;
	const HdmiNegotiatedMode primary =
	    probe_and_select_hdmi_mode(edid, edidBytes, scdc, preferAbi2Profile, dpDualMode, allowY420);
	if (!primary.ok) {
		out.failReason = primary.reason;
		return;
	}
	out.modes[out.count++] = primary;
	out.failReason = Reason::Ok;
	const bool scdcReady = (primary.caps.hasHfVsdb || primary.caps.hasHfScdb) &&
	                       primary.caps.scdcPresent && scdc.attempted &&
	                       scdc.readable && scdc.sinkVersion >= 1u;

	rdna4edidmodes::DetailedTiming scratch[6] {};
	auto considerLower = [&](const rdna4edidmodes::DetailedTiming &t) {
		if (t.interlaced || !t.pixelClockHz || !t.width || !t.height || !t.hBlank || !t.vBlank) return;
		if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank) return;
		const uint64_t pclkKhz64 = (t.pixelClockHz + 500ULL) / 1000ULL;
		if (pclkKhz64 == 0ULL || pclkKhz64 >= primary.pixelClockKhz || pclkKhz64 > 0xFFFFFFFFULL) {
			return;
		}
		if (t.width < 640u || t.height < 480u || t.width > 7680u || t.height > 4320u) return;
		const uint32_t mhz = t.refreshMilliHz();
		if (mhz < 24000u || mhz > 360000u) return;
		const rdna4hdmi420::TmdsEncodingPlan enc = rdna4hdmi420::plan_tmds_encoding(
		    t, static_cast<uint32_t>(pclkKhz64), 8u, primary.caps.isHdmi,
		    primary.tmdsCeilingKhz, scdcReady, primary.caps.y420, allowY420);
		if (!enc.ok) return;
		HdmiNegotiatedMode m = primary;
		m.timing = t;
		m.pixelClockKhz = static_cast<uint32_t>(pclkKhz64);
		m.tmdsCharRateKhz = enc.tmdsCharRateKhz;
		m.bpc = 8u;
		m.useYCbCr420 = enc.useYCbCr420;
		m.hdrEnabled = false;
		m.dscEnabled = false;
		m.needsTmdsScrambling = enc.scrambling;
		m.matchedAbi2Index = abi2_index_for_timing(m.timing);
		insert_descending_fallback_rung(out, m, preferAbi2Profile);
	};

	const size_t nBase = rdna4edidmodes::parseBaseBlock(edid, scratch, 4u, nullptr);
	for (size_t i = 0u; i < nBase; ++i) considerLower(scratch[i]);
	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, edidBytes, blockIndices);
	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] == 0x02u) {
			const size_t nCta = rdna4edidmodes::parseCtaBlock(ext, scratch, 6u);
			for (size_t i = 0u; i < nCta; ++i) considerLower(scratch[i]);
			size_t vicSeen = 0u;
			rdna4edidmodes::forEachCtaVic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerLower(vt);
				return ++vicSeen < 12u;
			});
			size_t y420VicSeen = 0u;
			rdna4edidmodes::forEachCtaY420Vic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerLower(vt);
				return ++y420VicSeen < 12u;
			});
		} else if (ext[0] == 0x70u) {
			(void)rdna4edidmodes::forEachDisplayIdTiming(
			    ext,
			    [&](const rdna4edidmodes::DetailedTiming &dt) -> bool {
				    considerLower(dt);
				    return true;
			    },
			    12u);
		}
	}
}

#if !defined(KERNEL)
inline SecondaryFallbackLadder build_hdmi_fallback_ladder(const uint8_t *edid,
                                                          size_t edidBytes,
                                                          const ScdcProbe &scdc,
                                                          bool preferAbi2Profile = false,
                                                          const rdna4dppp::DpDualModeCaps *dpDualMode = nullptr,
                                                          bool allowY420 = true) {
	SecondaryFallbackLadder out {};
	build_hdmi_fallback_ladder_into(edid, edidBytes, scdc, preferAbi2Profile, &out, dpDualMode, allowY420);
	return out;
}
#endif

// Build an ordered secondary DP fallback ladder derived strictly from parsed
// EDID/CTA/DisplayID timings + DPCD caps directly into *outPtr.
inline void build_dp_fallback_ladder_into(const uint8_t *edid,
                                          size_t edidBytes,
                                          const rdna4aux::DpcdCaps &dpcd,
                                          uint32_t maxLinkRateMbps,
                                          SecondaryFallbackLadder *outPtr) {
	if (!outPtr) return;
	reset_fallback_ladder(outPtr);
	SecondaryFallbackLadder &out = *outPtr;
	const HdmiNegotiatedMode primary =
	    probe_and_select_dp_mode(edid, edidBytes, dpcd, maxLinkRateMbps);
	if (!primary.ok) {
		out.failReason = primary.reason;
		return;
	}
	out.modes[out.count++] = primary;
	out.failReason = Reason::Ok;

	const uint64_t pconMaxPclkHz = rdna4aux::pconEffectiveMaxPixelClockHz(dpcd, 8u);
	const uint8_t lanes = primary.dpLanes;
	const uint8_t boardCap = dp_rate_code_for_max_mbps(maxLinkRateMbps);
	const uint8_t sinkCap = rdna4modeset::effectiveMax8b10bRate(dpcd);
	const uint8_t maxRate = (sinkCap < boardCap) ? sinkCap : boardCap;

	auto minRateForTiming = [&](const rdna4edidmodes::DetailedTiming &t) -> uint8_t {
		if (t.pixelClockHz > pconMaxPclkHz) return 0u;
		const uint64_t reqKbps = rdna4aux::requiredRgbKbps(t.pixelClockHz, 8u);
		static constexpr uint8_t kRates[4] = { 0x06u, 0x0au, 0x14u, 0x1eu };
		for (uint8_t r : kRates) {
			if (r > maxRate) break;
			if (rdna4modeset::linkFitsBandwidth(r, lanes, reqKbps, 1003ULL, 1000ULL, false)) {
				return r;
			}
		}
		return 0u;
	};

	rdna4edidmodes::DetailedTiming scratch[6] {};
	auto considerLower = [&](const rdna4edidmodes::DetailedTiming &t) {
		if (t.interlaced || !t.pixelClockHz || !t.width || !t.height || !t.hBlank || !t.vBlank) return;
		if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank) return;
		const uint64_t pclkKhz64 = (t.pixelClockHz + 500ULL) / 1000ULL;
		if (pclkKhz64 == 0ULL || pclkKhz64 >= primary.pixelClockKhz) return;
		if (t.width < 640u || t.height < 480u || t.width > 7680u || t.height > 4320u) return;
		const uint32_t mhz = t.refreshMilliHz();
		if (mhz < 24000u || mhz > 360000u) return;
		const uint8_t rate = minRateForTiming(t);
		if (rate == 0u) return;
		HdmiNegotiatedMode m = primary;
		m.timing = t;
		m.pixelClockKhz = static_cast<uint32_t>(pclkKhz64);
		m.bpc = 8u;
		m.hdrEnabled = false;
		m.dscEnabled = false;
		m.dpLinkRate = rate;
		m.dpLanes = lanes;
		m.matchedAbi2Index = abi2_index_for_timing(m.timing);
		insert_descending_fallback_rung(out, m, false);
	};

	const size_t nBase = rdna4edidmodes::parseBaseBlock(edid, scratch, 4u, nullptr);
	for (size_t i = 0u; i < nBase; ++i) considerLower(scratch[i]);
	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, edidBytes, blockIndices);
	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] == 0x02u) {
			const size_t nCta = rdna4edidmodes::parseCtaBlock(ext, scratch, 6u);
			for (size_t i = 0u; i < nCta; ++i) considerLower(scratch[i]);
			size_t vicSeen = 0u;
			rdna4edidmodes::forEachCtaVic(ext, [&](const rdna4edidmodes::DetailedTiming &vt) -> bool {
				considerLower(vt);
				return ++vicSeen < 12u;
			});
		} else if (ext[0] == 0x70u) {
			(void)rdna4edidmodes::forEachDisplayIdTiming(
			    ext,
			    [&](const rdna4edidmodes::DetailedTiming &dt) -> bool {
				    considerLower(dt);
				    return true;
			    },
			    12u);
		}
	}
}

#if !defined(KERNEL)
inline SecondaryFallbackLadder build_dp_fallback_ladder(const uint8_t *edid,
                                                        size_t edidBytes,
                                                        const rdna4aux::DpcdCaps &dpcd,
                                                        uint32_t maxLinkRateMbps = 0u) {
	SecondaryFallbackLadder out {};
	build_dp_fallback_ladder_into(edid, edidBytes, dpcd, maxLinkRateMbps, &out);
	return out;
}
#endif

// ---- Generic DCN 4.1 OTG timing computation & DMUB packet generation ----

struct OtgTimingWords {
	uint32_t hTotal;
	uint32_t hSyncA;
	uint32_t hBlankStartEnd;
	uint32_t hSyncPol;
	uint32_t vTotal;
	uint32_t vSyncA;
	uint32_t vBlankStartEnd;
	uint32_t vSyncPol;
	uint32_t vstartup;
	uint32_t vupdate;
	uint32_t vready;
	uint32_t vtgVcountInit;
	uint32_t vtgFp2;
	uint32_t hDiv2;
};

inline bool otg_timing_from_mode(const rdna4edidmodes::DetailedTiming &t, OtgTimingWords *out) {
	if (!out || t.interlaced || !t.width || !t.height || !t.hBlank || !t.vBlank) return false;
	if (t.hSyncOffset + t.hSyncWidth > t.hBlank || t.vSyncOffset + t.vSyncWidth > t.vBlank) return false;
	const uint32_t hTotal = t.width + t.hBlank;
	const uint32_t vTotal = t.height + t.vBlank;
	if (hTotal > 0xFFFFu || vTotal > 0xFFFFu) return false;

	const uint32_t vfp = (t.vSyncOffset < 1u) ? 1u : t.vSyncOffset;
	if (vfp > t.vBlank) return false;
	const uint32_t hbs = hTotal - t.hSyncOffset;
	const uint32_t hbe = hbs - t.width;
	const uint32_t vbs = vTotal - vfp;
	const uint32_t vbe = vbs - t.height;

	*out = OtgTimingWords {};
	out->hTotal = hTotal - 1u;
	out->hSyncA = (t.hSyncWidth << 16);
	out->hBlankStartEnd = (hbe << 16) | hbs;
	out->hSyncPol = t.hPositive ? 0u : 1u;
	out->vTotal = vTotal - 1u;
	out->vSyncA = (t.vSyncWidth << 16);
	out->vBlankStartEnd = (vbe << 16) | vbs;
	out->vSyncPol = t.vPositive ? 0u : 1u;
	out->vstartup = kVstartupLines;
	out->vupdate = (kVupdateWidth << 16) | kVupdateOffset;
	out->vready = kVreadyOffset;
	out->vtgVcountInit = vbs;
	const int32_t vls = static_cast<int32_t>(vbe) - static_cast<int32_t>(kVstartupLines) + 1;
	out->vtgFp2 = (vls < 0) ? static_cast<uint32_t>(-vls) : 0u;
	out->hDiv2 = (((hTotal | t.width | t.hSyncOffset | t.hSyncWidth) & 1u) == 0u) ? 1u : 0u;
	return true;
}

struct SecondaryRoute {
	uint8_t  otg { 0u };
	uint8_t  dig { 0u };
	uint8_t  link { 0u };
	uint8_t  pll { 0u };
	uint8_t  hpd { 0u };
	uint8_t  ddcLine { 0u };
	uint8_t  disp2Inst { 0u }; // 1 = OTG1/DIG2/PHYC, 2 = OTG2/DIG3/PHYD, 0 = generic
	bool     isDp { false };
	bool     isPassiveDpPlus { false };
	uint8_t  auxLine { 0u };
	uint32_t maxLinkRateMbps { 0u };
	bool     fromAtomBios { false };
	uint8_t  displayIndex { 1u };
	rdna4dppp::DpDualModeCaps dpDualMode {};
};

inline bool route_valid(const SecondaryRoute &sec) {
	return sec.otg < rdna4det::kNumPipes && sec.dig < 4u && sec.link < 4u &&
	       sec.pll < 4u && sec.hpd < 4u && sec.ddcLine < 6u;
}

// Convert a DisplayPort connector route to HDMI/DVI TMDS for passive DP++ (dual-mode) adapters
// whose AUX channel is absent and whose EDID/SCDC lives on the shared I2C DDC pad.
inline SecondaryRoute route_as_passive_dp_plus_hdmi(const SecondaryRoute &dpRoute,
                                                    const rdna4dppp::DpDualModeCaps *dpDualMode = nullptr) {
	SecondaryRoute hdmi = dpRoute;
	hdmi.isDp = false;
	hdmi.isPassiveDpPlus = true;
	hdmi.dpDualMode = (dpDualMode && dpDualMode->passiveDpPlus)
	                      ? *dpDualMode
	                      : rdna4dppp::make_legacy_type1_fallback();
	return hdmi;
}

struct PrimaryExclusion {
	uint32_t otg   { 0xFFu };
	uint32_t dig   { 0xFFu };
	uint32_t link  { 0xFFu };
	uint32_t hpd   { 0xFFu };
	bool     valid { false };
};

inline uint32_t pack_reserved_primary_output(uint32_t otg,
                                             uint32_t dig,
                                             uint32_t link,
                                             uint32_t hpd) {
	const uint32_t o = (otg < rdna4det::kNumPipes) ? otg : 0xFFu;
	const uint32_t d = (dig < 4u) ? dig : 0xFFu;
	const uint32_t l = (link < 4u) ? link : d;
	const uint32_t h = (hpd < rdna4hpd::kMaxHpdPins) ? hpd : 0xFFu;
	return o | (d << 8u) | (l << 16u) | (h << 24u);
}

inline bool unpack_reserved_primary_output(uint32_t packed, PrimaryExclusion *out) {
	if (!out) return false;
	out->otg   = packed & 0xFFu;
	out->dig   = (packed >> 8u) & 0xFFu;
	out->link  = (packed >> 16u) & 0xFFu;
	out->hpd   = (packed >> 24u) & 0xFFu;
	out->valid = (out->dig < 4u || out->link < 4u || out->hpd < rdna4hpd::kMaxHpdPins);
	return out->valid;
}

// Prefer live hardware detection when primary OTG is lit; fall back to primary FB's
// reserved output when primary OTG is DPMS-blanked (e.g. DarkWake) or cold so
// secondary bringup and HPD filtering never hijack primary's connector.
inline PrimaryExclusion resolve_primary_exclusion(bool liveFound,
                                                  uint32_t liveOtg,
                                                  uint32_t liveDig,
                                                  uint32_t liveLink,
                                                  uint32_t liveHpd,
                                                  bool reservedValid,
                                                  uint32_t reservedOtg,
                                                  uint32_t reservedDig,
                                                  uint32_t reservedLink,
                                                  uint32_t reservedHpd) {
	PrimaryExclusion ex {};
	if (liveFound) {
		ex.otg   = (liveOtg < rdna4det::kNumPipes) ? liveOtg : 0xFFu;
		ex.dig   = (liveDig < 4u) ? liveDig : 0xFFu;
		ex.link  = (liveLink < 4u) ? liveLink : ex.dig;
		ex.hpd   = (liveHpd < rdna4hpd::kMaxHpdPins) ? liveHpd : 0xFFu;
		ex.valid = true;
		return ex;
	}
	if (reservedValid) {
		ex.otg   = (reservedOtg < rdna4det::kNumPipes) ? reservedOtg : 0xFFu;
		ex.dig   = (reservedDig < 4u) ? reservedDig : 0xFFu;
		ex.link  = (reservedLink < 4u) ? reservedLink : ex.dig;
		ex.hpd   = (reservedHpd < rdna4hpd::kMaxHpdPins) ? reservedHpd : 0xFFu;
		ex.valid = (ex.dig < 4u || ex.link < 4u || ex.hpd < rdna4hpd::kMaxHpdPins);
	}
	return ex;
}

inline bool route_conflicts_primary(const SecondaryRoute &sec,
                                    uint32_t primaryOtg,
                                    uint32_t primaryDig,
                                    uint32_t primaryLink,
                                    uint32_t primaryHpd) {
	if (!route_valid(sec)) return true;
	return sec.otg == primaryOtg || sec.dig == primaryDig ||
	       sec.link == primaryLink || sec.hpd == primaryHpd;
}

// Conservative 1:1 fallback route table used only when AtomBIOS DisplayObjectInfo is absent.
inline uint32_t build_secondary_routes(uint32_t primaryOtg,
                                       uint32_t primaryDig,
                                       uint32_t primaryLink,
                                       uint32_t primaryHpd,
                                       SecondaryRoute out[rdna4det::kNumPipes]) {
	if (!out) return 0u;
	uint8_t freeOtgs[rdna4det::kNumPipes] {};
	uint32_t nFreeOtgs = 0u;
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if (p != primaryOtg) freeOtgs[nFreeOtgs++] = static_cast<uint8_t>(p);
	}
	uint32_t count = 0u;
	for (uint32_t port = 0u; port < 4u && count < nFreeOtgs; ++port) {
		if (port == primaryDig || port == primaryLink || port == primaryHpd) continue;
		SecondaryRoute cand {};
		cand.otg = freeOtgs[count];
		cand.dig = static_cast<uint8_t>(port);
		cand.link = static_cast<uint8_t>(port);
		cand.pll = static_cast<uint8_t>(port);
		cand.hpd = static_cast<uint8_t>(port);
		cand.ddcLine = static_cast<uint8_t>(port);
		cand.disp2Inst = (port == 3u) ? 2u : ((port == 2u) ? 1u : 0u);
		cand.isDp = false;
		cand.auxLine = static_cast<uint8_t>(port);
		cand.fromAtomBios = false;
		cand.displayIndex = static_cast<uint8_t>(count + 1u);
		if (!route_conflicts_primary(cand, primaryOtg, primaryDig, primaryLink, primaryHpd)) {
			out[count++] = cand;
		}
	}
	return count;
}

// Build candidate secondary DisplayPort & HDMI routes from AtomBIOS DisplayObjectInfo v1.5
// + gpio_pin_lut v2.1 (handling 2xDP+2xHDMI, 1xDP+2xHDMI, 3xDP+1xHDMI, and non-identity
// AUX/HPD/PHY board routing), falling back cleanly when no valid ROM topology is present.
inline uint32_t build_secondary_routes_from_topology(const rdna4atom::DisplayTopology *topo,
                                                     uint32_t primaryOtg,
                                                     uint32_t primaryDig,
                                                     uint32_t primaryLink,
                                                     uint32_t primaryHpd,
                                                     SecondaryRoute out[rdna4det::kNumPipes]) {
	if (!out) return 0u;
	if (!topo || !topo->valid || topo->count == 0u) {
		return build_secondary_routes(primaryOtg, primaryDig, primaryLink, primaryHpd, out);
	}
	uint8_t freeOtgs[rdna4det::kNumPipes] {};
	uint32_t nFreeOtgs = 0u;
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if (p != primaryOtg) freeOtgs[nFreeOtgs++] = static_cast<uint8_t>(p);
	}
	uint32_t count = 0u;
	for (uint8_t i = 0u; i < topo->count && i < rdna4atom::kMaxConnectors && count < nFreeOtgs; ++i) {
		const rdna4atom::ConnectorInfo &c = topo->connectors[i];
		const bool isDpConn = (c.kind == rdna4atom::ConnectorKind::DisplayPort ||
		                       c.kind == rdna4atom::ConnectorKind::UsbC ||
		                       c.kind == rdna4atom::ConnectorKind::Edp);
		const bool isHdmiConn = (c.kind == rdna4atom::ConnectorKind::Hdmi ||
		                         c.kind == rdna4atom::ConnectorKind::Dvi);
		if (!isDpConn && !isHdmiConn) continue;
		if (c.dig >= 4u || c.phy >= 4u || c.hpdIndex >= 4u || c.ddcLine >= 6u) continue;

		bool dup = false;
		for (uint32_t k = 0u; k < count; ++k) {
			if (out[k].dig == c.dig || out[k].link == c.phy || out[k].hpd == c.hpdIndex) {
				dup = true;
				break;
			}
		}
		if (dup) continue;

		SecondaryRoute cand {};
		cand.otg = freeOtgs[count];
		cand.dig = c.dig;
		cand.link = c.phy;
		cand.pll = c.phy;
		cand.hpd = c.hpdIndex;
		cand.ddcLine = c.ddcLine;
		cand.disp2Inst = (c.phy == 3u) ? 2u : ((c.phy == 2u) ? 1u : 0u);
		cand.isDp = isDpConn;
		cand.auxLine = c.ddcLine;
		cand.maxLinkRateMbps = c.maxLinkRateMbps;
		cand.fromAtomBios = true;
		cand.displayIndex = static_cast<uint8_t>(count + 1u);
		if (!route_conflicts_primary(cand, primaryOtg, primaryDig, primaryLink, primaryHpd)) {
			out[count++] = cand;
		}
	}
	return (count > 0u) ? count
	                    : build_secondary_routes(primaryOtg, primaryDig, primaryLink, primaryHpd, out);
}

// Build candidate primary cold-start routes from AtomBIOS DisplayObjectInfo when no OTG
// was lit by EFI GOP (or after headless boot / primary unplug). Excludes any HPD/DIG/link/OTG
// currently owned by active secondary displays so primary hotplug never hijacks a live
// secondary connector. If `preferredHpd < 4`, rotates the matching non-excluded connector
// to slot 0 so HPD-triggered cold bringup probes the newly connected port first.
inline uint32_t build_primary_cold_routes_from_topology(const rdna4atom::DisplayTopology *topo,
                                                        SecondaryRoute out[rdna4det::kNumPipes],
                                                        uint32_t preferredHpd = 0xFFFFFFFFu,
                                                        uint32_t excludedHpdMask = 0u,
                                                        uint32_t excludedDigMask = 0u,
                                                        uint32_t excludedLinkMask = 0u,
                                                        uint32_t excludedOtgMask = 0u) {
	if (!out) return 0u;
	uint8_t primaryOtg = 0xFFu;
	for (uint8_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if ((excludedOtgMask & (1u << p)) == 0u) {
			primaryOtg = p;
			break;
		}
	}
	if (primaryOtg >= rdna4det::kNumPipes) return 0u;

	SecondaryRoute raw[rdna4det::kNumPipes] {};
	const uint32_t rawCount = build_secondary_routes_from_topology(
	    topo, /*primaryOtg=*/0xFFu, /*primaryDig=*/0xFFu,
	    /*primaryLink=*/0xFFu, /*primaryHpd=*/0xFFu, raw);
	uint32_t count = 0u;
	for (uint32_t i = 0u; i < rawCount; ++i) {
		if (raw[i].hpd < 4u && (excludedHpdMask & (1u << raw[i].hpd)) != 0u) continue;
		if (raw[i].dig < 4u && (excludedDigMask & (1u << raw[i].dig)) != 0u) continue;
		if (raw[i].link < 4u && (excludedLinkMask & (1u << raw[i].link)) != 0u) continue;
		raw[i].displayIndex = 0u;
		raw[i].otg = primaryOtg;
		out[count++] = raw[i];
	}
	if (preferredHpd < 4u && count > 1u) {
		for (uint32_t i = 1u; i < count; ++i) {
			if (out[i].hpd == preferredHpd) {
				const SecondaryRoute match = out[i];
				for (uint32_t j = i; j > 0u; --j) {
					out[j] = out[j - 1u];
				}
				out[0] = match;
				break;
			}
		}
	}
	return count;
}

// Plan CRB/DET for primary cold-bringup on `primaryPipe` without disturbing active sibling
// secondary pipes. When no sibling OTG/pipe is active, uses the full single-pipe budget
// (defaultCompSegs + remaining DET). When sibling pipes are active, preserves every live
// sibling pipe's DET segments verbatim and allocates remaining CRB headroom to `primaryPipe`.
inline rdna4det::CrbPlan plan_primary_cold_crb_preserving_siblings(const rdna4det::Hw &hw,
                                                                   uint32_t primaryPipe,
                                                                   uint32_t defaultCompSegs = 4u) {
	if (!hw.rdSeg2 || primaryPipe >= rdna4det::kNumPipes ||
	    defaultCompSegs == 0u || defaultCompSegs >= rdna4det::kHardwareCrbBudgetSegs) {
		return rdna4det::CrbPlan {};
	}
	uint32_t siblingPipeMask = 0u;
	for (uint32_t otg = 0u; otg < rdna4det::kNumPipes; ++otg) {
		const uint32_t otgCtrl = hw.rdSeg2(hw.cookie, rdna4det::kSeg2Otg0Control + otg * rdna4det::kSeg2OtgStride);
		if (otgCtrl == 0xffffffffu) return rdna4det::CrbPlan {};
		if ((otgCtrl & rdna4det::kOtgActiveMask) == 0u) continue;
		const uint32_t srcSel = hw.rdSeg2(hw.cookie, rdna4det::kSeg2Optc0DataSrcSel + otg * rdna4det::kSeg2OdmStride);
		if (srcSel == 0xffffffffu) return rdna4det::CrbPlan {};
		if (srcSel == 0u) {
			if (otg != primaryPipe) siblingPipeMask |= (1u << otg);
		} else {
			const uint32_t segCountMinus1 = srcSel & 3u;
			bool anyMapped = false;
			for (uint32_t s = 0u; s <= segCountMinus1; ++s) {
				const uint32_t segPipe = (srcSel >> (16u + s * 4u)) & 0xFu;
				if (segPipe < rdna4det::kNumPipes) {
					anyMapped = true;
					if (segPipe != primaryPipe) siblingPipeMask |= (1u << segPipe);
				}
			}
			if (!anyMapped && otg != primaryPipe) siblingPipeMask |= (1u << otg);
		}
	}
	if (siblingPipeMask == 0u) {
		return rdna4det::plan_single_pipe_crb(
		    primaryPipe, defaultCompSegs, rdna4det::kHardwareCrbBudgetSegs - defaultCompSegs);
	}

	const uint32_t compRaw = hw.rdSeg2(hw.cookie, rdna4det::kSeg2CompbufCtrl);
	if (compRaw == 0xffffffffu || (compRaw & rdna4det::kCompbufCfgErrMask) != 0u) {
		return rdna4det::CrbPlan {};
	}
	const uint32_t compProg = compRaw & rdna4det::kDetSizeMask;
	const uint32_t compCur = (compRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	uint32_t compSegs = (compCur > 0u) ? compCur : ((compProg > 0u) ? compProg : 1u);

	uint32_t dets[rdna4det::kNumPipes] {};
	uint32_t activeMask = 1u << primaryPipe;
	uint32_t siblingDetSum = 0u;
	for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
		if ((siblingPipeMask & (1u << p)) == 0u) continue;
		const uint32_t raw = hw.rdSeg2(hw.cookie, rdna4det::kSeg2Det0Ctrl + p);
		if (raw == 0xffffffffu) return rdna4det::CrbPlan {};
		const uint32_t prog = raw & rdna4det::kDetSizeMask;
		const uint32_t cur = (raw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
		const uint32_t segs = (cur > prog) ? cur : prog;
		if (segs > 0u) {
			dets[p] = segs;
			siblingDetSum += segs;
			activeMask |= (1u << p);
		}
	}
	if (siblingDetSum + rdna4det::kDisp2DetSegs + 1u > rdna4det::kHardwareCrbBudgetSegs) {
		return rdna4det::CrbPlan {};
	}
	if (siblingDetSum + compSegs + rdna4det::kDisp2DetSegs > rdna4det::kHardwareCrbBudgetSegs) {
		compSegs = 1u;
	}
	const uint32_t availPrimary = rdna4det::kHardwareCrbBudgetSegs - compSegs - siblingDetSum;
	if (availPrimary < rdna4det::kDisp2DetSegs) {
		return rdna4det::CrbPlan {};
	}
	dets[primaryPipe] = availPrimary;
	return rdna4det::plan_crb_distribution(activeMask, compSegs, dets, false);
}

// Enforce DCN 4.01's single HDMI 2.1 FRL encoder limit (max_num_hdmi_frl_outputs = 1)
// across simultaneous dual-HDMI outputs: if primary already holds FRL, secondary drops to TMDS.
inline bool allow_secondary_hdmi_frl(rdna4atom::FrlEncoderBudget &budget,
                                     bool primaryIsHdmiFrl,
                                     uint8_t primaryDig,
                                     uint8_t secondaryDig,
                                     bool frlOptIn) {
	if (primaryIsHdmiFrl && primaryDig < 4u) {
		(void)budget.try_acquire(primaryDig);
	}
	if (!frlOptIn || secondaryDig >= 4u) return false;
	return budget.try_acquire(secondaryDig);
}

// The same limit for a mode change: `userDigs` holds the DIG of every output that runs FRL now.
inline bool hdmi_frl_free_for(uint32_t dig, const uint32_t *userDigs, uint32_t count) {
	for (uint32_t i = 0u; i < count; ++i) {
		if (userDigs[i] < 4u && userDigs[i] != dig) return false;
	}
	return true;
}

// Same single-FRL-encoder arbitration using an atomic primary FRL DIG and secondary FRL DIG bitmask.
inline bool hdmi_frl_free_for_masks(uint32_t dig, uint32_t primaryFrlDig, uint32_t secondaryFrlDigMask) {
	if (dig >= 4u) return false;
	if (primaryFrlDig < 4u && primaryFrlDig != dig) return false;
	const uint32_t otherMask = secondaryFrlDigMask & 0x0Fu & ~(1u << dig);
	return otherMask == 0u;
}

inline rdna4aux::ActiveOutput active_output_for_route(const SecondaryRoute &sec, bool isHdmiMode) {
	rdna4aux::ActiveOutput out {};
	if (!route_valid(sec)) return out;
	out.found = true;
	out.isDp = sec.isDp;
	out.otg = sec.otg;
	out.dig = sec.dig;
	out.link = sec.link;
	out.hpd = sec.hpd;
	if (sec.isDp) {
		out.digMode = rdna4dpms::kDigModeDp;
		out.aux = sec.auxLine;
		out.auxValid = (sec.auxLine < 6u);
	} else {
		out.digMode = isHdmiMode ? rdna4dpms::kDigModeHdmiTmds : rdna4dpms::kDigModeDviTmds;
		out.aux = sec.ddcLine;
		out.auxValid = false;
	}
	return out;
}

// Build real per-display AGDC port state for an active secondary display from its
// probed EDID, CTA colorimetry/HDR blocks, DPCD caps, and active timing polarity.
inline rdna4_agdc_port_state build_secondary_agdc_port_state(
    const SecondaryRoute &route,
    const HdmiNegotiatedMode &mode,
    const uint8_t *edid,
    size_t edidLen,
    const rdna4aux::DpcdCaps *dpcd,
    uint8_t trainedRate,
    uint32_t maxPipes) {
	rdna4_agdc_port_state st {};
	st.valid = 1u;
	st.connected = 1u;
	st.is_dp = route.isDp ? 1u : 0u;
	st.has_aux = (route.isDp && route.auxLine < 6u) ? 1u : 0u;
	st.has_ddc = (!route.isDp && route.ddcLine < 6u) ? 1u : 0u;
	st.h_positive = mode.timing.hPositive ? 1u : 0u;
	st.v_positive = mode.timing.vPositive ? 1u : 0u;
	st.pixel_encoding = mode.useYCbCr420 ? 0x0008u : 0x0001u; // YCbCr420 vs RGB444

	uint8_t sinkMaxBpc = (edid && edidLen >= rdna4edidmodes::BlockSize)
	                         ? rdna4edidmodes::edidMaxBpc(edid, edidLen)
	                         : 8u;
	if (sinkMaxBpc < 8u) sinkMaxBpc = 8u;
	if (sinkMaxBpc > 12u) sinkMaxBpc = 12u;
	st.sink_max_bpc = sinkMaxBpc;

	const uint8_t activeBpc = (mode.bpc == 10u || mode.bpc == 12u) ? mode.bpc : 8u;
	st.active_bpc = activeBpc;
	st.bits_per_component = (activeBpc >= 12u) ? 0x0008u
	                      : (activeBpc >= 10u) ? 0x0004u
	                                           : 0x0002u;

	rdna4edidmodes::CtaColorCaps cta {};
	if (edid && edidLen >= rdna4edidmodes::BlockSize * 2u) {
		rdna4edidmodes::parseCtaColorCaps(edid, edidLen, &cta);
	}
	const bool hdrCapable = cta.bt2020rgb && ((cta.eotfMask & 0x04u) != 0u) && (sinkMaxBpc >= 10u);
	st.hdr_capable = hdrCapable ? 1u : 0u;
	st.hdr_active = (mode.hdrEnabled && hdrCapable) ? 1u : 0u;
	st.colorimetry = (st.hdr_active != 0u) ? 0x0100u : 0x0002u;
	st.dynamic_range = (st.hdr_active != 0u) ? 0x0002u : 0x0001u;

	if (route.isDp) {
		st.trained_link_rate = (trainedRate != 0u) ? trainedRate : mode.dpLinkRate;
		st.trained_lanes = mode.dpLanes;
		if (dpcd && dpcd->valid) {
			st.dsc_supported = dpcd->dscSupported ? 1u : 0u;
		}
	} else {
		st.dsc_supported = (mode.caps.valid && mode.caps.dsc12Supported) ? 1u : 0u;
	}
	st.dsc_active = mode.dscEnabled ? 1u : 0u;
	st.dsc_bpp_x16 = mode.dscEnabled ? mode.dscBppX16 : 0u;
	st.max_pipes = maxPipes;
	return st;
}

enum class SecondaryDpFailStage : uint8_t {
	None = 0u,
	InvalidArgs,
	TimingRegs,
	RaiseClocks,
	PowerDomainUngate,
	DigBeInit,
	DmubEncoderSetup,
	LinkTrain,
	DigFeBind,
	DccgClockEnable,
	DpDtoProgram,
	OptcInputClkOn,
	OtgClkOn,
	OtgProgram,
	OtgMasterEnTimeout,
	DpMsaProgram,
	SteerFifoReset,
	DigFifoResetTimeout,
	VidStreamUnblankTimeout,
};

inline const char *sec_dp_fail_stage_name(SecondaryDpFailStage st) {
	switch (st) {
	case SecondaryDpFailStage::None:                    return "none";
	case SecondaryDpFailStage::InvalidArgs:             return "invalid-args";
	case SecondaryDpFailStage::TimingRegs:              return "timing-regs";
	case SecondaryDpFailStage::RaiseClocks:             return "raise-clocks";
	case SecondaryDpFailStage::PowerDomainUngate:       return "power-domain-ungate";
	case SecondaryDpFailStage::DigBeInit:               return "dig-be-init";
	case SecondaryDpFailStage::DmubEncoderSetup:        return "dmub-encoder-setup";
	case SecondaryDpFailStage::LinkTrain:               return "link-train";
	case SecondaryDpFailStage::DigFeBind:               return "dig-fe-bind";
	case SecondaryDpFailStage::DccgClockEnable:         return "dccg-clock-enable";
	case SecondaryDpFailStage::DpDtoProgram:            return "dp-dto-program";
	case SecondaryDpFailStage::OptcInputClkOn:          return "optc-input-clk-on";
	case SecondaryDpFailStage::OtgClkOn:                return "otg-clk-on";
	case SecondaryDpFailStage::OtgProgram:              return "otg-program";
	case SecondaryDpFailStage::OtgMasterEnTimeout:      return "otg-master-en-timeout";
	case SecondaryDpFailStage::DpMsaProgram:            return "dp-msa-program";
	case SecondaryDpFailStage::SteerFifoReset:          return "steer-fifo-reset";
	case SecondaryDpFailStage::DigFifoResetTimeout:     return "dig-fifo-reset-timeout";
	case SecondaryDpFailStage::VidStreamUnblankTimeout: return "vid-stream-unblank-timeout";
	default:                                            return "unknown";
	}
}

struct SecondaryDpBringupDiag {
	rdna4cold::Fault fault {};
	SecondaryDpFailStage stage { SecondaryDpFailStage::None };
	uint32_t dprefClkHz { 0u };
	uint32_t domainPgStatus { 0u };
	uint32_t dtbclkPCntl { 0u };
	uint32_t optcInClkCtrl { 0u };
	uint32_t otgClkCtrl { 0u };
	uint32_t otgControl { 0u };
	uint32_t digBeCntl { 0u };
	uint32_t digFifoCtrl0 { 0u };
	uint32_t dpVidStreamCntl { 0u };
	uint8_t  dpcdLane01Status { 0u };
	uint8_t  dpcdLane23Status { 0u };
	uint8_t  dpcdLaneAlignStatus { 0u };
	bool     dpcdStatusValid { false };
};

inline rdna4modeset::Hw guarded_dp_hw(rdna4cold::Guard<rdna4modeset::Hw> &guard) {
	using Guard = rdna4cold::Guard<rdna4modeset::Hw>;
	auto hw = guard.link_ops();
	if (hw.phyControl) hw.phyControl = [](void *ctx, uint32_t action, uint8_t rate, uint8_t lanes, uint8_t swing, uint8_t pre) {
		auto &state = *static_cast<Guard *>(ctx);
		return !state.fault.lost && state.source.phyControl(state.source.cookie, action, rate, lanes, swing, pre);
	};
	hw.auxIo.cookie = &guard;
	if (hw.auxIo.read) hw.auxIo.read = [](void *ctx, uint32_t offset) -> uint32_t {
		auto &state = *static_cast<Guard *>(ctx);
		if (state.fault.lost) return UINT32_MAX;
		const auto &aux = state.source.auxIo;
		const uint32_t value = aux.read(aux.cookie, offset);
		if (value == UINT32_MAX) state.fault = { 2u, offset, true };
		return value;
	};
	if (hw.auxIo.write) hw.auxIo.write = [](void *ctx, uint32_t offset, uint32_t value) {
		auto &state = *static_cast<Guard *>(ctx);
		const auto &aux = state.source.auxIo;
		return !state.fault.lost && aux.write(aux.cookie, offset, value);
	};
	if (hw.auxIo.nowUs) hw.auxIo.nowUs = [](void *ctx) {
		const auto &aux = static_cast<Guard *>(ctx)->source.auxIo;
		return aux.nowUs(aux.cookie);
	};
	if (hw.auxIo.delayUs) hw.auxIo.delayUs = [](void *ctx, uint32_t us) {
		auto &state = *static_cast<Guard *>(ctx);
		const auto &aux = state.source.auxIo;
		if (!state.fault.lost) aux.delayUs(aux.cookie, us);
	};
	hw.auxIo.readSeg = hw.rdSeg;
	hw.hpoPhyControl = nullptr;
	return hw;
}

inline bool bringup_secondary_dp_link(const rdna4modeset::Hw &source,
                                      const SecondaryRoute &sec,
                                      const rdna4aux::DpcdCaps &dpcd,
                                      const HdmiNegotiatedMode &mode,
                                      uint32_t dprefClkHz = kDefaultDprefClkHz,
                                      uint8_t *trainedRateOut = nullptr,
                                      SecondaryDpBringupDiag *diagOut = nullptr,
                                      const rdna4dml::GlobalSync *dmlGlobalSync = nullptr) {
	using namespace rdna4modeset;
	rdna4cold::Fault localFault {};
	rdna4cold::Guard<Hw> guard { source, diagOut ? diagOut->fault : localFault };
	const auto hw = guarded_dp_hw(guard);
	if (diagOut) {
		*diagOut = SecondaryDpBringupDiag {};
		diagOut->dprefClkHz = dprefClkHz;
	}
	if (!hw.rdSeg || !hw.wrSeg || !hw.phyControl || !hw.delayUs ||
	    !route_valid(sec) || !sec.isDp || !mode.ok || !mode.isDp ||
	    mode.dpLinkRate < 0x06u || mode.dpLanes == 0u || mode.dpLanes > 4u || dprefClkHz == 0u) {
		if (diagOut) diagOut->stage = SecondaryDpFailStage::InvalidArgs;
		return false;
	}

	const rdna4aux::ActiveOutput out = active_output_for_route(sec, false);
	TimingRegs tr {};
	if (!computeTimingRegs(mode.timing, dprefClkHz, 0u, 0u, &tr)) {
		if (diagOut) diagOut->stage = SecondaryDpFailStage::TimingRegs;
		return false;
	}
	if (dmlGlobalSync && dmlGlobalSync->vstartupLines > 0u) {
		tr.vStartup = dmlGlobalSync->vstartupLines & 0x3FFu;
		tr.vUpdate = (dmlGlobalSync->vupdateOffsetPixels & 0xFFFFu) |
		             ((dmlGlobalSync->vupdateWidthPixels & 0x3FFu) << 16);
		tr.vReady = dmlGlobalSync->vreadyOffsetPixels & 0x3FFFu;
		const uint32_t vBlankStart = tr.vBlankSE & 0x7FFFu;
		const uint32_t fp2 = (dmlGlobalSync->vstartupLines > tr.vBlankEnd + 1u)
		                         ? (dmlGlobalSync->vstartupLines - (tr.vBlankEnd + 1u))
		                         : 1u;
		tr.vtgCtrl = (vBlankStart << 16) | (fp2 & 0x7FFFu);
		if (dmlGlobalSync->pstateKeepoutStartLines > 0u) {
			tr.pstateReg = (tr.pstateReg & ~0x7FFFu) | (dmlGlobalSync->pstateKeepoutStartLines & 0x7FFFu);
		}
	}

	const uint32_t otg = sec.otg;
	const uint32_t dig = sec.dig;
	const uint32_t link = sec.link;
	const uint32_t ob = otg * kSeg2OtgStride;
	const uint32_t odmB = otg * kSeg2OdmStride;
	const uint32_t db = dig * kSeg2DigStride;
	const uint32_t be = link * kSeg2DigStride;
	const uint32_t fb = otg * kSeg2FmtStride;
	const uint32_t oppReg = kSeg2OppPipe0Control + otg * kSeg2OppPipeStride;
	const uint32_t pgStatReg = kSeg2Domain0PgStatus + otg * 2u;
	const uint32_t divShift = 1u + otg * 5u;
	const uint32_t divMask = 0x0fu << divShift;
	const uint32_t dtbShift = 3u * otg;
	const uint32_t dtbEnBit = 1u << (dtbShift + 2u);

	auto rmw = [&](uint32_t seg, uint32_t off, uint32_t clr, uint32_t set) -> bool {
		const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
		if (cur == 0xffffffffu) return false;
		return hw.wrSeg(hw.cookie, seg, off, (cur & ~clr) | set);
	};

	uint8_t trainedRate = mode.dpLinkRate;
	rdna4cold::DioClocks dio {};
	bool touchedPhy = false;
	bool touchedDigFe = false;
	bool touchedDccg = false;
	uint32_t addedGate3Mask = 0u;
	uint32_t addedGate5Bit = 0u;
	bool touchedDto = false;
	uint32_t origPixRateDiv = 0u;
	bool touchedOptcClk = false;
	bool touchedOtgClk = false;
	bool touchedOpp = false;
	bool touchedOtg = false;
	bool touchedVtg = false;
	bool touchedSteer = false;
	bool touchedDigFifo = false;
	bool touchedVidStream = false;

	auto captureDiag = [&](SecondaryDpFailStage st) {
		if (!diagOut) return;
		diagOut->stage = st;
		diagOut->dprefClkHz = dprefClkHz;
		if (guard.fault.lost) return;
		if (touchedOtg && touchedDigFe) {
			diagOut->domainPgStatus = hw.rdSeg(hw.cookie, 2u, pgStatReg);
			diagOut->dtbclkPCntl = hw.rdSeg(hw.cookie, 1u, kSeg1DtbclkPCntl);
			diagOut->optcInClkCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB);
			diagOut->otgClkCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
			diagOut->otgControl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
			diagOut->digBeCntl = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0BeCntl + be);
			diagOut->digFifoCtrl0 = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
			diagOut->dpVidStreamCntl = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
		}
		if ((st == SecondaryDpFailStage::LinkTrain ||
		     st == SecondaryDpFailStage::DigFifoResetTimeout ||
		     st == SecondaryDpFailStage::VidStreamUnblankTimeout) &&
		    !guard.fault.lost && hw.auxIo.read && out.auxValid) {
			uint8_t laneSt[3] {};
			if (rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, 0x0202u, laneSt, 3u)) {
				diagOut->dpcdLane01Status = laneSt[0];
				diagOut->dpcdLane23Status = laneSt[1];
				diagOut->dpcdLaneAlignStatus = laneSt[2];
				diagOut->dpcdStatusValid = true;
			}
		}
	};

	auto failCleanup = [&](SecondaryDpFailStage st) -> bool {
		captureDiag(st);
		if (guard.fault.lost) return false;

		if (touchedVidStream) {
			(void)rmw(2u, kSeg2Dp0VidStreamCntl + db, 1u, 0u);
		}
		if (touchedDigFifo) {
			(void)rmw(2u, kSeg2Dig0FifoCtrl0 + db, 3u, 0u);
		}
		if (touchedSteer) {
			(void)rmw(2u, kSeg2Dp0SteerFifo + db, 3u, 0u);
		}
		if (touchedOtg) {
			(void)rmw(2u, kSeg2Otg0Control + ob, 0x301u, 2u << 8);
			uint32_t elapsed = 0u;
			for (;;) {
				const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
				if (oc == 0xffffffffu || (oc & 0x10001u) == 0u) break;
				if (elapsed >= 35000u) break;
				const uint32_t step = (elapsed < 1000u) ? 100u : 1000u;
				hw.delayUs(hw.cookie, step);
				elapsed += step;
			}
		}
		if (touchedVtg) {
			(void)rmw(2u, kSeg2Vtg0Control + otg, 1u << 31, 0u);
		}
		if (touchedOpp) {
			(void)rmw(2u, oppReg, 1u, 0u);
		}
		if (touchedOtgClk) {
			(void)rmw(2u, kSeg2Otg0ClkCtrl + ob, 3u, 0u);
		}
		if (touchedOptcClk) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
			(void)rmw(2u, kSeg2OptcInClkCtrl + odmB, 3u, 0u);
		}
		if (touchedDto) {
			(void)rmw(1u, kSeg1Otg0PixRateCntl + otg * 4u, 0x1090u, 0u);
			(void)rmw(1u, kSeg1OtgPixRateDiv, divMask, origPixRateDiv & divMask);
			(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + otg * 4u, 0u);
			(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + otg * 4u, 0u);
		}
		if (touchedDccg) {
			(void)rmw(1u, kSeg1DtbclkPCntl, dtbEnBit, 0u);
			if (addedGate5Bit != 0u) {
				(void)rmw(1u, kSeg1DccgGateDisable5, addedGate5Bit, 0u);
			}
			if (addedGate3Mask != 0u) {
				(void)rmw(2u, kSeg2DccgGateDisable3, addedGate3Mask, 0u);
			}
		}
		if (touchedDigFe) {
			(void)rmw(2u, kSeg2Dig0FeEnCntl + db, 1u, 0u);
			(void)rmw(2u, kSeg2Dig0FeClkCntl + db, 0x10u, 0u);
			(void)rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, 0u);
		}
		dio.restore(hw, link, dig);
		if (touchedPhy) {
			(void)hw.phyControl(hw.cookie, 2u, trainedRate, mode.dpLanes, 0u, 0u);
		}
		return false;
	};

	// 0. Ensure DISPCLK/DPPCLK floors cover the secondary pixel clock before enabling pipes.
	if (hw.raiseClocks) {
		const uint32_t needDispKhz = static_cast<uint32_t>(
		    (static_cast<uint64_t>(mode.pixelClockKhz) * 105ULL + 99ULL) / 100ULL);
		const uint32_t needDppKhz = static_cast<uint32_t>(
		    (static_cast<uint64_t>(mode.pixelClockKhz) * 103ULL + 99ULL) / 100ULL);
		if (!hw.raiseClocks(hw.cookie, needDispKhz, needDppKhz)) {
			return failCleanup(SecondaryDpFailStage::RaiseClocks);
		}
	}

	uint32_t pgStatus = 0u;
	if (!rdna4cold::power_plane(hw, otg, pgStatus)) {
		if (diagOut) diagOut->domainPgStatus = pgStatus;
		return failCleanup(SecondaryDpFailStage::PowerDomainUngate);
	}
	if (!dio.enable(hw, link, dig, sec.hpd, rdna4dpms::kDigModeDp))
		return failCleanup(SecondaryDpFailStage::DigBeInit);

	if (hw.dmubSubmit) {
		rdna4dpms::DmubCmd encCmd {};
		rdna4dpms::build_dmub_encoder_control(&encCmd,
		                                      static_cast<uint8_t>(dig),
		                                      rdna4dpms::kAtomEncStreamSetup,
		                                      static_cast<uint8_t>(rdna4dpms::kDigModeDp),
		                                      mode.dpLanes,
		                                      mode.pixelClockKhz,
		                                      /*bitPerColor=*/0u,
		                                      /*dpLinkRate270Mhz=*/mode.dpLinkRate);
		if (!hw.dmubSubmit(hw.cookie, encCmd.dw)) {
			return failCleanup(SecondaryDpFailStage::DmubEncoderSetup);
		}
	}

	// 3. Train secondary DP 1.4 8b/10b link with automatic rate downgrade fallback.
	const uint8_t wireBpc = (mode.bpc == 10u || mode.bpc == 12u) ? mode.bpc : 8u;
	const uint64_t reqKbps = rdna4aux::requiredRgbKbps(mode.timing.pixelClockHz, wireBpc);
	touchedPhy = true;
	if (!trainDpLinkWithFallback(hw, out, dpcd, mode.dpLinkRate, mode.dpLanes,
	                             /*enableFec=*/false, reqKbps, 1003ULL, 1000ULL, &trainedRate)) {
		return failCleanup(SecondaryDpFailStage::LinkTrain);
	}
	if (trainedRateOut) *trainedRateOut = trainedRate;

	if (hw.dmubSubmit && trainedRate != mode.dpLinkRate) {
		rdna4dpms::DmubCmd encCmd {};
		rdna4dpms::build_dmub_encoder_control(&encCmd,
		                                      static_cast<uint8_t>(dig),
		                                      rdna4dpms::kAtomEncStreamSetup,
		                                      static_cast<uint8_t>(rdna4dpms::kDigModeDp),
		                                      mode.dpLanes,
		                                      mode.pixelClockKhz,
		                                      /*bitPerColor=*/0u,
		                                      /*dpLinkRate270Mhz=*/trainedRate);
		if (!hw.dmubSubmit(hw.cookie, encCmd.dw)) return failCleanup(SecondaryDpFailStage::DmubEncoderSetup);
	}

	// 4. Re-assert DIG BE/SYMCLK routing (in case PHY disable/enable inside link training
	//    reset BE/SYMCLK fields), then bind DIG FE clocks, enable, stream mapper, and FE->OTG.
	{
		bool ok = true;
		if (!dio.enable_symclk(hw, link, dig) ||
		    !dio.bind(hw, link, dig, sec.hpd, rdna4dpms::kDigModeDp))
			return failCleanup(SecondaryDpFailStage::DigFeBind);
		ok &= rmw(2u, kSeg2Dig0FeClkCntl + db, 0x17u, 0x10u);
		ok &= rmw(2u, kSeg2Dig0FeEnCntl + db, 0u, 1u);
		ok &= rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, link & 0x7u);
		ok &= rmw(2u, kSeg2Dig0FeCntl + db, 0x7u, otg & 0x7u);
		touchedDigFe = true;
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::DigFeBind);
		}
	}

	// 5. Ungate DCCG pipe clocks, enable DTBCLK_P for this OTG, and program DP_DTO with true DPREFCLK.
	{
		const uint32_t gate3Before = hw.rdSeg(hw.cookie, 2u, kSeg2DccgGateDisable3);
		const uint32_t gate5Before = hw.rdSeg(hw.cookie, 1u, kSeg1DccgGateDisable5);
		const uint32_t dtbBefore = hw.rdSeg(hw.cookie, 1u, kSeg1DtbclkPCntl);
		if (gate3Before == 0xffffffffu || gate5Before == 0xffffffffu || dtbBefore == 0xffffffffu) {
			return failCleanup(SecondaryDpFailStage::DccgClockEnable);
		}
		const uint32_t gate3Mask = dccg_gate_disable3_mask(otg);
		const uint32_t gate5Bit = 1u << otg;
		addedGate3Mask = (~gate3Before) & gate3Mask;
		addedGate5Bit = (~gate5Before) & gate5Bit;
		const uint32_t nextDtb = (dtbBefore & ~(0x3u << dtbShift)) | dtbEnBit;

		bool ok = true;
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2DccgGateDisable3, gate3Before | gate3Mask);
		ok &= hw.wrSeg(hw.cookie, 1u, kSeg1DccgGateDisable5, gate5Before | gate5Bit);
		ok &= hw.wrSeg(hw.cookie, 1u, kSeg1DtbclkPCntl, nextDtb);
		touchedDccg = true;
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::DccgClockEnable);
		}
	}

	// If this OTG is already running (e.g. primary OTG reused across a port/transport switch),
	// cleanly stop OTG/VTG and gate OTG/OPTC clocks BEFORE switching OTG_PIXEL_RATE_CNTL to DP_DTO.
	// Only read OTG_CONTROL when OTG_CLK_ON (bit 8) is already set so cold power-gated paths never
	// access unclocked OTG registers.
	{
		const uint32_t preOtgClk = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
		if (preOtgClk != 0xffffffffu && (preOtgClk & (1u << 8)) != 0u) {
			const uint32_t preOtgCtrl = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
			if (preOtgCtrl != 0xffffffffu && (preOtgCtrl & rdna4det::kOtgActiveMask) != 0u) {
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
				(void)rmw(2u, kSeg2Otg0Control + ob, 0x301u, 2u << 8); // DISABLE_POINT=2, MASTER_EN=0
				(void)rmw(2u, kSeg2Vtg0Control + otg, 1u << 31, 0u);
				uint32_t stopElapsed = 0u;
				for (;;) {
					const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
					if (oc == 0xffffffffu || (oc & (1u << 16)) == 0u) break;
					if (stopElapsed >= 50000u) break;
					const uint32_t step = (stopElapsed < 1000u) ? 10u : 1000u;
					hw.delayUs(hw.cookie, step);
					stopElapsed += step;
				}
				(void)rmw(2u, kSeg2Otg0ClkCtrl + ob, 3u, 0u);
				(void)rmw(2u, kSeg2OptcInClkCtrl + odmB, 3u, 0u);
			}
		}
	}

	{
		origPixRateDiv = hw.rdSeg(hw.cookie, 1u, kSeg1OtgPixRateDiv);
		if (origPixRateDiv == 0xffffffffu) {
			return failCleanup(SecondaryDpFailStage::DpDtoProgram);
		}
		bool ok = true;
		ok &= hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + otg * 4u, tr.dtoPhase);
		ok &= hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + otg * 4u, tr.dtoModulo);
		ok &= rmw(1u, kSeg1OtgPixRateDiv, divMask, (tr.dtoInt << divShift) & divMask);
		ok &= rmw(1u, kSeg1Otg0PixRateCntl + otg * 4u, 0x1093u, 0x1090u);
		touchedDto = true;
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::DpDtoProgram);
		}
		bool dpDtoOn = false;
		for (uint32_t i = 0u; i < 50u; ++i) {
			const uint32_t pr = hw.rdSeg(hw.cookie, 1u, kSeg1Otg0PixRateCntl + otg * 4u);
			if (pr != 0xffffffffu && (pr & 0x90u) == 0x90u) {
				dpDtoOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 100u);
		}
		if (!dpDtoOn) {
			return failCleanup(SecondaryDpFailStage::DpDtoProgram);
		}
	}

	// 6. Enable OPTC/OTG clocks and verify CLK_ON bits, program OPTC/OTG/OPP/VTG/FMT,
	//    start OTG, and wait for OTG_CURRENT_MASTER_EN_STATE == 1.
	{
		if (!rmw(2u, kSeg2OptcInClkCtrl + odmB, 0u, 3u)) {
			return failCleanup(SecondaryDpFailStage::OptcInputClkOn);
		}
		touchedOptcClk = true;
		bool optcClkOn = false;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2OptcInClkCtrl + odmB);
			if (r != 0xffffffffu && (r & 4u) != 0u) {
				optcClkOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!optcClkOn) {
			return failCleanup(SecondaryDpFailStage::OptcInputClkOn);
		}

		if (!rmw(2u, kSeg2Otg0ClkCtrl + ob, 0u, 3u)) {
			return failCleanup(SecondaryDpFailStage::OtgClkOn);
		}
		touchedOtgClk = true;
		bool otgClkOn = false;
		for (uint32_t i = 0u; i < 200u; ++i) {
			const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0ClkCtrl + ob);
			if (r != 0xffffffffu && (r & (1u << 8)) != 0u) {
				otgClkOn = true;
				break;
			}
			hw.delayUs(hw.cookie, 10u);
		}
		if (!otgClkOn) {
			return failCleanup(SecondaryDpFailStage::OtgClkOn);
		}
	}

	{
		bool ok = true;
		ok &= rmw(2u, kSeg2OptcDataFmt + odmB, (3u << 4) | 3u, 0u);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcBytesPerPx + odmB, 0u);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcMemCfg + odmB, 0u);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xfff00000u | (otg << 16));
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob, tr.hTimingManualBit);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTotal + ob, tr.hTotal);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HSyncA + ob, tr.hSyncA);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HBlankSE + ob, tr.hBlankSE);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HSyncACntl + ob, tr.hSyncACntl);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotal + ob, tr.vTotal);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, tr.vTotalMin);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, tr.vTotalMax);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncA + ob, tr.vSyncA);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VBlankSE + ob, tr.vBlankSE);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VSyncACntl + ob, tr.vSyncACntl);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VStartup + ob, tr.vStartup);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VUpdate + ob, tr.vUpdate);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VReady + ob, tr.vReady);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Otg0PstateReg + ob, tr.pstateReg);
		ok &= rmw(2u, oppReg, 0u, 1u);
		touchedOpp = true;
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Vtg0Control + otg, (tr.vtgCtrl & 0x7fff7fffu) | (1u << 31));
		touchedVtg = true;
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0BitDepthCntl + fb, fmtBitDepthControl(wireBpc));
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Fmt0DynExpCntl + fb, fmtDynamicExpControl(wireBpc));
		ok &= rmw(2u, kSeg2Otg0Control + ob, 0x301u | (3u << 20), (2u << 8) | 1u);
		touchedOtg = true;
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::OtgProgram);
		}

		bool otgMasterOn = false;
		uint32_t elapsed = 0u;
		for (;;) {
			const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
			if (oc != 0xffffffffu && (oc & (1u << 16)) != 0u) {
				otgMasterOn = true;
				break;
			}
			if (elapsed >= 50000u) break;
			const uint32_t step = (elapsed < 1000u) ? 10u : 1000u;
			hw.delayUs(hw.cookie, step);
			elapsed += step;
		}
		if (!otgMasterOn) {
			return failCleanup(SecondaryDpFailStage::OtgMasterEnTimeout);
		}
	}

	// 7. Program DP MSA timing, wireBpc RGB pixel format, and DP_VID_M/N.
	const uint32_t pixPerCycle = (mode.timing.pixelClockHz > 4ULL * dprefClkHz) ? 3u
	                           : (mode.timing.pixelClockHz > 2ULL * dprefClkHz) ? 2u
	                           : (mode.timing.pixelClockHz > dprefClkHz)        ? 1u
	                                                                            : 0u;
	const uint32_t symClkKhz = rdna4aux::linkCodeToRateKbps(trainedRate) / 10u;
	const uint32_t pixClkKhz = mode.pixelClockKhz;
	if (!symClkKhz || !pixClkKhz) {
		return failCleanup(SecondaryDpFailStage::DpMsaProgram);
	}
	const uint32_t mVid = static_cast<uint32_t>((0x8000ULL * pixClkKhz) / symClkKhz);

	const uint32_t prevPf = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0PixelFormat + db);
	const uint32_t prevCol = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0MsaColorim + db);
	if (prevPf == 0xffffffffu || prevCol == 0xffffffffu) {
		return failCleanup(SecondaryDpFailStage::DpMsaProgram);
	}

	{
		bool ok = true;
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam1 + db, tr.msa1);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam2 + db, tr.msa2);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam3 + db, tr.msa3);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaParam4 + db, tr.msa4);
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0PixelFormat + db, dpPixelFormatValue(prevPf, wireBpc, false));
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2Dp0MsaColorim + db, dpMsaColorimetryValue(prevCol, wireBpc));
		ok &= rmw(2u, kSeg2Dp0VidTiming + db, 1u << 8, 0u);
		ok &= rmw(2u, kSeg2Dp0VidN + db, 0xffffffu, 0x8000u);
		ok &= rmw(2u, kSeg2Dp0VidM + db, 0xffffffu, mVid & 0xffffffu);
		ok &= rmw(2u, kSeg2Dp0VidTiming + db, 0x0000c000u, ((pixPerCycle & 3u) << 14) | (1u << 8));
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::DpMsaProgram);
		}
	}

	// 8. Reset steer + DIG FIFO (verifying FIFO reset handshake) and unblank DP video stream.
	{
		bool ok = true;
		ok &= rmw(2u, kSeg2Dp0SteerFifo + db, 0x74u, 2u);
		touchedSteer = true;
		hw.delayUs(hw.cookie, 10u);
		ok &= rmw(2u, kSeg2Dp0SteerFifo + db, 2u, 1u);
		if (!ok) {
			return failCleanup(SecondaryDpFailStage::SteerFifoReset);
		}
	}

	if (!rmw(2u, kSeg2Dp0VidStreamCntl + db, 0x301u, 0x201u)) {
		return failCleanup(SecondaryDpFailStage::VidStreamUnblankTimeout);
	}
	touchedVidStream = true;
	hw.delayUs(hw.cookie, 100u);

	const uint32_t dfBase = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
	if (dfBase == 0xffffffffu) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	const uint32_t df = (dfBase & ~0x3010037fu) | (7u << 2) | ((pixPerCycle & 3u) << 8);
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, df | 2u)) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	touchedDigFifo = true;
	bool resetDoneSet = false;
	for (uint32_t i = 0u; i < 200u; ++i) {
		const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
		if (r != 0xffffffffu && (r & (1u << 20)) != 0u) {
			resetDoneSet = true;
			break;
		}
		hw.delayUs(hw.cookie, 10u);
	}
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, df & ~2u)) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	bool resetDoneClr = false;
	for (uint32_t i = 0u; i < 200u; ++i) {
		const uint32_t r = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db);
		if (r != 0xffffffffu && (r & (1u << 20)) == 0u) {
			resetDoneClr = true;
			break;
		}
		hw.delayUs(hw.cookie, 10u);
	}
	if (!resetDoneSet || !resetDoneClr ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2Dig0FifoCtrl0 + db, (df & ~2u) | 1u)) {
		return failCleanup(SecondaryDpFailStage::DigFifoResetTimeout);
	}
	hw.delayUs(hw.cookie, 100u);

	if (!rmw(2u, kSeg2Dp0VidStreamCntl + db, 0u, 1u)) {
		return failCleanup(SecondaryDpFailStage::VidStreamUnblankTimeout);
	}
	uint32_t unblankElapsed = 0u;
	for (;;) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0VidStreamCntl + db);
		if (v != 0xffffffffu && (v & 0x10001u) == 0x10001u) {
			captureDiag(SecondaryDpFailStage::None);
			return !guard.fault.lost;
		}
		if (guard.fault.lost || unblankElapsed >= 50000u) break;
		const uint32_t step = (unblankElapsed < 1000u) ? 100u : 1000u;
		hw.delayUs(hw.cookie, step);
		unblankElapsed += step;
	}
	return failCleanup(SecondaryDpFailStage::VidStreamUnblankTimeout);
}

// Cleanly roll back secondary link PHY/DIG/SYMCLK/DCCG/DTO/OPTC/OPP/VTG/OTG state
// after Step 2 (CRB) or Step 3 (plane/nub) failure or unplug, never touching primaryOtg.
inline bool disable_secondary_link_hw(const rdna4modeset::Hw &source,
                                      const SecondaryRoute &sec,
                                      uint32_t primaryOtg,
                                      uint8_t dpRateCode = 0x06u,
                                      uint8_t dpLanes = 4u,
                                      bool dscEnabled = false,
                                      uint32_t dscPriPipe = 0xFFFFFFFFu,
                                      uint32_t dscPartnerPipe = 0xFFFFFFFFu) {
	using namespace rdna4modeset;
	rdna4cold::Fault fault {};
	rdna4cold::Guard<Hw> guard { source, fault };
	const auto hw = guarded_dp_hw(guard);
	if (!hw.rdSeg || !hw.wrSeg || !route_valid(sec) || sec.otg == primaryOtg) {
		return false;
	}
	const uint32_t otg = sec.otg;
	const uint32_t dig = sec.dig;
	const uint32_t link = sec.link;
	const uint32_t ob = otg * kSeg2OtgStride;
	const uint32_t odmB = otg * kSeg2OdmStride;
	const uint32_t db = dig * kSeg2DigStride;
	const uint32_t be = link * kSeg2DigStride;
	const uint32_t oppReg = kSeg2OppPipe0Control + otg * kSeg2OppPipeStride;
	const uint32_t dtbShift = 3u * otg;
	const uint32_t dtbEnBit = 1u << (dtbShift + 2u);

	auto rmw = [&](uint32_t seg, uint32_t off, uint32_t clr, uint32_t set) {
		const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
		if (cur != 0xffffffffu) {
			(void)hw.wrSeg(hw.cookie, seg, off, (cur & ~clr) | set);
		}
	};

	if (sec.isDp) {
		rmw(2u, kSeg2Dp0VidStreamCntl + db, 1u, 0u);
		rmw(2u, kSeg2Dig0FifoCtrl0 + db, 3u, 0u);
		rmw(2u, kSeg2Dp0SteerFifo + db, 3u, 0u);
	} else {
		rmw(2u, kSeg2Dig0FifoCtrl0 + db, 3u, 0u);
	}

	// Disable OTG master and wait for OTG_CURRENT_MASTER_EN_STATE == 0.
	rmw(2u, kSeg2Otg0Control + ob, 0x301u, 2u << 8);
	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t oc = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0Control + ob);
		if (oc == 0xffffffffu || (oc & 0x10001u) == 0u) break;
		if (elapsed >= 35000u) break;
		const uint32_t step = (elapsed < 1000u) ? 100u : 1000u;
		if (hw.delayUs) hw.delayUs(hw.cookie, step);
		elapsed += step;
	}

	// Tear down DSC and 2:1 ODM partner state strictly AFTER OTG stops and BEFORE
	// OTG/OPTC clocks are gated off.
	const bool hasPartner = (dscPartnerPipe < 4u && dscPartnerPipe != primaryOtg &&
	                         dscPartnerPipe != otg);
	if (!sec.isDp && (dscEnabled || hasPartner)) {
		const uint32_t priPipe = (dscPriPipe < 4u) ? dscPriPipe : otg;
		configureOptcDsc(hw, otg, false, nullptr, /*isHdmiFrl=*/false);
		(void)configureSingleDscEngine(hw, priPipe, priPipe, false, nullptr, 0u);
		if (hasPartner && dscPartnerPipe != priPipe) {
			(void)configureSingleDscEngine(hw, dscPartnerPipe, dscPartnerPipe, false, nullptr, 0u);
		}
		if (hasPartner) {
			(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0HTimingCntl + ob, 0u);
			rmw(2u, kSeg2OppPipe0Control + dscPartnerPipe * kSeg2OppPipeStride, 1u, 0u);
		}
	}

	// Cleanly release VTG, OPP, OPTC, OTG/DTO clocks, and DCCG gates for both DP and HDMI TMDS.
	rmw(2u, kSeg2Vtg0Control + otg, 1u << 31, 0u);
	rmw(2u, oppReg, 1u, 0u);
	rmw(2u, kSeg2Otg0ClkCtrl + ob, 3u, 0u);
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2OptcDataSrcSel + odmB, 0xffff0000u);
	rmw(2u, kSeg2OptcInClkCtrl + odmB, 3u, 0u);
	rmw(1u, kSeg1Otg0PixRateCntl + otg * 4u, 0x1090u, 0u);
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Phase + otg * 4u, 0u);
	(void)hw.wrSeg(hw.cookie, 1u, kSeg1DpDto0Modulo + otg * 4u, 0u);
	rmw(1u, kSeg1DtbclkPCntl, dtbEnBit, 0u);
	rmw(2u, kSeg2DccgGateDisable3, dccg_gate_disable3_mask(otg), 0u);
	rmw(1u, kSeg1DccgGateDisable5, 1u << otg, 0u);

	rmw(2u, kSeg2Dig0FeEnCntl + db, 1u, 0u);
	rmw(2u, kSeg2Dig0FeClkCntl + db, 0x10u, 0u);
	rmw(2u, kSeg2Dig0StreamMap + dig, 0x7u, 0u);
	rmw(2u, kSeg2Dig0BeCntl + be, 0x100u << dig, 0u);
	rmw(2u, kSeg2Dig0BeEnCntl + be, 1u, 0u);
	rmw(2u, kSeg2Dig0BeClkCntl + be, 0x10u, 0u);
	if (hw.phyControl) {
		const uint8_t lanes = (dpLanes >= 1u && dpLanes <= 4u) ? dpLanes : 4u;
		(void)hw.phyControl(hw.cookie, 2u, sec.isDp ? dpRateCode : 0u, lanes, 0u, 0u);
	}
	rmw(1u, kSeg1SymClkAClkEn + dig, 0x710u, 0u);
	rmw(1u, kSeg1SymClkAClkEn + link, 1u, 0u);
	return !fault.lost;
}

enum class SecondaryDpLinkCheck : uint8_t {
	AuxError = 0u,
	Healthy,
	LinkLost,
};

// Probe DPCD 0x0202..0x0204 on an active secondary DP link after IRQ_HPD short pulse.
// Distinguishes AUX I/O failure (do not tear down) from actual lane/alignment loss.
inline SecondaryDpLinkCheck probe_secondary_dp_link_status(const rdna4aux::Io &auxIo,
                                                           uint32_t auxLine,
                                                           uint32_t hpd,
                                                           uint8_t activeLanes,
                                                           uint8_t laneStOut[3] = nullptr) {
	uint8_t laneSt[3] {};
	if (activeLanes == 0u || activeLanes > 4u ||
	    !rdna4aux::dpcdRead(auxIo, auxLine, hpd, 0x0202u, laneSt, 3u)) {
		return SecondaryDpLinkCheck::AuxError;
	}
	if (laneStOut) {
		laneStOut[0] = laneSt[0];
		laneStOut[1] = laneSt[1];
		laneStOut[2] = laneSt[2];
	}
	if ((laneSt[2] & 0x01u) == 0u) return SecondaryDpLinkCheck::LinkLost; // INTERLANE_ALIGN_DONE
	for (uint8_t l = 0u; l < activeLanes; ++l) {
		const uint8_t nib = static_cast<uint8_t>((laneSt[l >> 1u] >> ((l & 1u) * 4u)) & 0x0Fu);
		if ((nib & 0x07u) != 0x07u) return SecondaryDpLinkCheck::LinkLost; // CR_DONE | EQ_DONE | SYMBOL_LOCKED
	}
	return SecondaryDpLinkCheck::Healthy;
}

inline bool build_hdmi_auto_dmub_bringup(const SecondaryRoute &sec,
                                         const HdmiNegotiatedMode &mode,
                                         rdna4dpms::DmubCmd *pclkCmd,
                                         rdna4dpms::DmubCmd *encCmd,
                                         rdna4dpms::DmubCmd *xmitCmd) {
	const uint8_t bpc = (mode.bpc == 10u || mode.bpc == 12u) ? mode.bpc : 8u;
	const uint32_t tmdsKhz = (mode.tmdsCharRateKhz != 0u)
	                             ? mode.tmdsCharRateKhz
	                             : rdna4hdmi420::tmds_char_rate_khz(mode.pixelClockKhz, bpc, mode.useYCbCr420);
	if (!route_valid(sec) || !mode.ok || tmdsKhz == 0u ||
	    tmdsKhz > kHdmiTmdsSafeCeilingKhz || !pclkCmd || !encCmd || !xmitCmd) {
		return false;
	}
	const uint8_t encMode = static_cast<uint8_t>(
	    mode.isHdmiMode ? rdna4dpms::kDigModeHdmiTmds : rdna4dpms::kDigModeDviTmds);
	const uint8_t miscInfo = mode.useYCbCr420 ? rdna4hdmi420::kDmubPixClkMiscYuv420 : 0u;
	const uint8_t dcRatio = (bpc == 10u) ? 1u : ((bpc == 12u) ? 2u : 0u);
	rdna4dpms::build_dmub_set_pixel_clock(pclkCmd,
	                                      tmdsKhz,
	                                      rdna4dpms::pll_id_for_index(sec.pll),
	                                      rdna4dpms::encoder_obj_id_for_phy(sec.link),
	                                      encMode,
	                                      miscInfo,
	                                      sec.otg,
	                                      dcRatio);
	rdna4dpms::build_dmub_encoder_control(encCmd,
	                                      sec.dig,
	                                      rdna4dpms::kAtomEncStreamSetup,
	                                      encMode,
	                                      4u,
	                                      tmdsKhz,
	                                      dcRatio,
	                                      0u);
	const rdna4aux::ActiveOutput out = active_output_for_route(sec, mode.isHdmiMode);
	return rdna4dpms::build_phy_control_cmd(xmitCmd, out, 1u, 0u, 4u, 0u, 0u, tmdsKhz);
}

// ---- Dynamic CRB / DET dual-pipe arbitration (cooperating with dcn41_det_pure.h) ----

struct DualCrbRequest {
	uint32_t primaryPipe { 0u };
	uint32_t secondaryPipe { 1u };
	uint32_t compbufSegs { 1u };
	uint32_t primaryMinSegs { kMinPrimaryDetSegs };
	uint32_t primaryPreferredSegs { rdna4det::kTargetDet0Segs };
	uint32_t secondaryMinSegs { kMinSecondaryDetSegs };
	uint32_t secondaryPreferredSegs { kMinSecondaryDetSegs };
};

struct DualCrbAllocation {
	bool ok { false };
	Reason reason { Reason::CrbBudgetInsufficient };
	rdna4det::CrbPlan plan {};
	bool suppressSinglePipeDet0 { true };
	bool suppressFams2 { true };
};

// Arbitrate the 21-segment (1344 KiB) DCN 4.01 CRB budget between primary DP and
// secondary HDMI without ever starving primary DP below primaryMinSegs.
inline DualCrbAllocation arbitrate_dual_display_crb(const DualCrbRequest &req) {
	DualCrbAllocation out {};
	if (req.primaryPipe >= rdna4det::kNumPipes || req.secondaryPipe >= rdna4det::kNumPipes ||
	    req.primaryPipe == req.secondaryPipe) {
		out.reason = Reason::PrimaryCollision;
		return out;
	}
	const uint32_t pMin = (req.primaryMinSegs < kMinPrimaryDetSegs) ? kMinPrimaryDetSegs : req.primaryMinSegs;
	const uint32_t sMin = (req.secondaryMinSegs < kMinSecondaryDetSegs) ? kMinSecondaryDetSegs : req.secondaryMinSegs;
	const uint32_t pPref = (req.primaryPreferredSegs < pMin) ? pMin : req.primaryPreferredSegs;
	const uint32_t sPref = (req.secondaryPreferredSegs < sMin) ? sMin : req.secondaryPreferredSegs;

	if (req.compbufSegs >= rdna4det::kHardwareCrbBudgetSegs ||
	    req.compbufSegs + pMin + sMin > rdna4det::kHardwareCrbBudgetSegs) {
		out.reason = Reason::CrbBudgetInsufficient;
		return out;
	}

	uint32_t headroom = rdna4det::kHardwareCrbBudgetSegs - (req.compbufSegs + pMin + sMin);
	const uint32_t pNeed = pPref - pMin;
	const uint32_t pAdd = (pNeed <= headroom) ? pNeed : headroom;
	headroom -= pAdd;
	const uint32_t sNeed = sPref - sMin;
	const uint32_t sAdd = (sNeed <= headroom) ? sNeed : headroom;

	uint32_t modeDet[rdna4det::kNumPipes] {};
	modeDet[req.primaryPipe] = pMin + pAdd;
	modeDet[req.secondaryPipe] = sMin + sAdd;
	const uint32_t mask = (1u << req.primaryPipe) | (1u << req.secondaryPipe);
	out.plan = rdna4det::plan_crb_distribution(mask, req.compbufSegs, modeDet, /*disp2Active=*/false);
	if (out.plan.status != rdna4det::kOk) {
		out.reason = Reason::CrbBudgetInsufficient;
		return out;
	}
	out.ok = true;
	out.reason = Reason::Ok;
	out.suppressSinglePipeDet0 = true;
	out.suppressFams2 = true;
	return out;
}

// Explicit budget-checked coexistence validator replacing a rigid DET0==0x303 check:
// accepts any stable primary DET allocation >= primaryMinSegs as long as
// compbuf + primary + secondary fits inside the 21-segment hardware CRB budget
// with zero COMPBUF CONFIG_ERROR.
inline bool det0_compatible_for_secondary(uint32_t primaryDetRaw,
                                          uint32_t compbufRaw,
                                          uint32_t secondarySegs = kMinSecondaryDetSegs,
                                          uint32_t primaryMinSegs = kMinPrimaryDetSegs) {
	if (primaryDetRaw == 0xFFFFFFFFu || compbufRaw == 0xFFFFFFFFu) return false;
	if ((compbufRaw & rdna4det::kCompbufCfgErrMask) != 0u) return false;
	const uint32_t compProg = compbufRaw & rdna4det::kDetSizeMask;
	const uint32_t compCur  = (compbufRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	const uint32_t compEff  = (compProg > compCur) ? compProg : compCur;
	const uint32_t priProg  = primaryDetRaw & rdna4det::kDetSizeMask;
	const uint32_t priCur   = (primaryDetRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	if (priProg != priCur) return false;
	if (priCur < primaryMinSegs || secondarySegs < kMinSecondaryDetSegs) return false;
	return (compEff + priCur + secondarySegs) <= rdna4det::kHardwareCrbBudgetSegs;
}

struct PrimaryPipeTopology {
	uint32_t primaryPipe { 0u };
	uint32_t partnerPipe { 0xFFFFFFFFu };
	bool odmActive { false };
};

// Decode primary HUBP and optional 2:1 ODM combine partner pipe from ODM<primaryOtg>_OPTC_DATA_SOURCE_SELECT.
inline PrimaryPipeTopology decode_primary_pipe_topology(uint32_t primaryOtg, uint32_t optcSrcSel) {
	PrimaryPipeTopology topo {};
	topo.primaryPipe = primaryOtg;
	if (primaryOtg >= rdna4det::kNumPipes || optcSrcSel == 0u || optcSrcSel == 0xFFFFFFFFu) {
		return topo;
	}
	const uint32_t segCountMinus1 = optcSrcSel & 3u;
	const uint32_t seg0 = (optcSrcSel >> 16u) & 0x0Fu;
	if (seg0 < rdna4det::kNumPipes) {
		topo.primaryPipe = seg0;
	}
	if (segCountMinus1 >= 1u) {
		const uint32_t seg1 = (optcSrcSel >> 20u) & 0x0Fu;
		if (seg1 < rdna4det::kNumPipes && seg1 != topo.primaryPipe) {
			topo.odmActive = true;
			topo.partnerPipe = seg1;
		}
	}
	return topo;
}

// Budget-checked CRB coexistence validator that accounts for both primary DET and any live
// 2:1 ODM combine partner DET so secondary bringup never oversubscribes the 21-segment CRB.
inline bool primary_det_compatible_for_secondary(uint32_t primaryDetRaw,
                                                 bool partnerActive,
                                                 uint32_t partnerDetRaw,
                                                 uint32_t compbufRaw,
                                                 uint32_t secondarySegs = kMinSecondaryDetSegs,
                                                 uint32_t primaryMinSegs = kMinPrimaryDetSegs,
                                                 uint32_t *priCurOut = nullptr,
                                                 uint32_t *partnerCurOut = nullptr) {
	if (priCurOut) *priCurOut = 0u;
	if (partnerCurOut) *partnerCurOut = 0u;
	if (primaryDetRaw == 0xFFFFFFFFu || compbufRaw == 0xFFFFFFFFu) return false;
	if ((compbufRaw & rdna4det::kCompbufCfgErrMask) != 0u) return false;
	const uint32_t compProg = compbufRaw & rdna4det::kDetSizeMask;
	const uint32_t compCur  = (compbufRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	const uint32_t compEff  = (compProg > compCur) ? compProg : compCur;
	const uint32_t priProg  = primaryDetRaw & rdna4det::kDetSizeMask;
	const uint32_t priCur   = (primaryDetRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	if (priProg != priCur || priCur < primaryMinSegs || secondarySegs < kMinSecondaryDetSegs) {
		return false;
	}
	uint32_t partnerCur = 0u;
	if (partnerActive) {
		if (partnerDetRaw == 0xFFFFFFFFu) return false;
		const uint32_t partnerProg = partnerDetRaw & rdna4det::kDetSizeMask;
		partnerCur = (partnerDetRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
		if (partnerProg != partnerCur || partnerCur < primaryMinSegs) return false;
	}
	if ((compEff + priCur + partnerCur + secondarySegs) > rdna4det::kHardwareCrbBudgetSegs) {
		return false;
	}
	if (priCurOut) *priCurOut = priCur;
	if (partnerCurOut) *partnerCurOut = partnerCur;
	return true;
}

struct PrimaryDetShrinkPlan {
	bool feasible { false };
	bool needsShrink { false };
	uint32_t compbufSegs { 0u };
	uint32_t targetPrimarySegs { 0u };
	uint32_t targetPartnerSegs { 0u };
	rdna4det::CrbPlan crbPlan {};
};

// Compute whether an active primary pipe (single-pipe or 2:1 ODM combine) must shrink
// its single-monitor expanded DET or Inline DCC COMPBUF allocation before secondary bringup
// so compbuf + primary + partner + secondary fits inside the 21-segment CRB budget.
inline PrimaryDetShrinkPlan plan_primary_det_shrink_for_secondary(
    uint32_t primaryPipe,
    uint32_t primaryDetRaw,
    bool partnerActive,
    uint32_t partnerPipe,
    uint32_t partnerDetRaw,
    uint32_t compbufRaw,
    uint32_t secondarySegs = kMinSecondaryDetSegs,
    uint32_t primaryMinSegs = kMinPrimaryDetSegs,
    uint32_t minCompbufSegs = 1u) {
	PrimaryDetShrinkPlan out {};
	if (primaryPipe >= rdna4det::kNumPipes ||
	    primaryDetRaw == 0xFFFFFFFFu || compbufRaw == 0xFFFFFFFFu ||
	    (compbufRaw & rdna4det::kCompbufCfgErrMask) != 0u ||
	    secondarySegs < kMinSecondaryDetSegs || primaryMinSegs < kMinPrimaryDetSegs ||
	    minCompbufSegs == 0u) {
		return out;
	}
	if (partnerActive && (partnerPipe >= rdna4det::kNumPipes || partnerPipe == primaryPipe ||
	                      partnerDetRaw == 0xFFFFFFFFu)) {
		return out;
	}

	const uint32_t compProg = compbufRaw & rdna4det::kDetSizeMask;
	const uint32_t compCur  = (compbufRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	const uint32_t compEff  = (compProg > compCur) ? compProg : compCur;
	const uint32_t priProg  = primaryDetRaw & rdna4det::kDetSizeMask;
	const uint32_t priCur   = (primaryDetRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
	if (priProg != priCur || priCur < primaryMinSegs) return out;

	uint32_t partnerCur = 0u;
	if (partnerActive) {
		const uint32_t partnerProg = partnerDetRaw & rdna4det::kDetSizeMask;
		partnerCur = (partnerDetRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
		if (partnerProg != partnerCur || partnerCur < primaryMinSegs) return out;
	}

	const uint32_t liveUsed = compEff + priCur + partnerCur;
	if (liveUsed + secondarySegs <= rdna4det::kHardwareCrbBudgetSegs) {
		out.feasible = true;
		out.needsShrink = false;
		out.compbufSegs = compEff;
		out.targetPrimarySegs = priCur;
		out.targetPartnerSegs = partnerCur;
		return out;
	}

	const uint32_t minPriTotal = partnerActive ? (2u * primaryMinSegs) : primaryMinSegs;
	const uint32_t effCompFloor = (compEff < minCompbufSegs) ? compEff : minCompbufSegs;
	if (effCompFloor + minPriTotal + secondarySegs > rdna4det::kHardwareCrbBudgetSegs) {
		return out;
	}

	uint32_t targetComp = compEff;
	uint32_t targetPri = priCur;
	uint32_t targetPartner = partnerCur;
	uint32_t excess = (liveUsed + secondarySegs) - rdna4det::kHardwareCrbBudgetSegs;

	// 1. Single-head Inline DCC expands COMPBUF into spare CRB segments (e.g. COMPBUF=17, DET0=4).
	//    Reclaim oversized COMPBUF (> 4 segs) down toward effCompFloor before shrinking primary DET.
	if (targetComp > 4u && targetComp > effCompFloor) {
		const uint32_t headroom = targetComp - effCompFloor;
		const uint32_t trim = (excess < headroom) ? excess : headroom;
		targetComp -= trim;
		excess -= trim;
	}

	// 2. Shrink expanded primary DET (symmetrically for 2:1 ODM) down to primaryMinSegs.
	if (excess > 0u) {
		if (!partnerActive) {
			const uint32_t priHead = (targetPri > primaryMinSegs) ? (targetPri - primaryMinSegs) : 0u;
			const uint32_t trim = (excess < priHead) ? excess : priHead;
			targetPri -= trim;
			excess -= trim;
		} else {
			const uint32_t maxEach = (targetPri + targetPartner > excess)
			                             ? ((targetPri + targetPartner - excess) / 2u)
			                             : 0u;
			const uint32_t clampedEach = (maxEach >= primaryMinSegs) ? maxEach : primaryMinSegs;
			const uint32_t freed = (targetPri + targetPartner) - (2u * clampedEach);
			targetPri = clampedEach;
			targetPartner = clampedEach;
			excess = (excess > freed) ? (excess - freed) : 0u;
		}
	}

	// 3. Reclaim remaining COMPBUF down to effCompFloor (1 seg) if tight multi-head budget requires it.
	if (excess > 0u && targetComp > effCompFloor) {
		const uint32_t headroom = targetComp - effCompFloor;
		const uint32_t trim = (excess < headroom) ? excess : headroom;
		targetComp -= trim;
		excess -= trim;
	}
	if (excess > 0u) return out;

	out.compbufSegs = targetComp;
	out.targetPrimarySegs = targetPri;
	out.targetPartnerSegs = targetPartner;
	out.crbPlan = partnerActive
	                  ? rdna4det::plan_odm_split_crb(primaryPipe, partnerPipe, targetComp,
	                                                 targetPri, targetPartner)
	                  : rdna4det::plan_single_pipe_crb(primaryPipe, targetComp, targetPri);
	if (out.crbPlan.status != rdna4det::kOk) return out;
	out.feasible = true;
	out.needsShrink = true;
	return out;
}

// Cleanly disable a secondary OTG after plane teardown (never touching primaryOtg)
// so single-monitor DET0 expansion sees only the primary OTG active.
inline bool disable_secondary_otg(const rdna4det::Hw &hw,
                                  uint32_t secOtg,
                                  uint32_t primaryOtg,
                                  uint32_t pollUs = rdna4det::kDetPollBudgetUs) {
	if (!hw.rdSeg2 || !hw.wrSeg2 || secOtg >= rdna4det::kNumPipes || secOtg == primaryOtg) {
		return false;
	}
	const uint32_t reg = rdna4det::kSeg2Otg0Control + secOtg * rdna4det::kSeg2OtgStride;
	const uint32_t cur = hw.rdSeg2(hw.cookie, reg);
	if (cur == 0xFFFFFFFFu) return false;
	if ((cur & rdna4det::kOtgActiveMask) == 0u) return true;

	const uint32_t next = (cur & ~0x301u) | (2u << 8);
	if (!hw.wrSeg2(hw.cookie, reg, next)) return false;

	uint32_t elapsed = 0u;
	for (;;) {
		const uint32_t v = hw.rdSeg2(hw.cookie, reg);
		if (v == 0xFFFFFFFFu) return false;
		if ((v & rdna4det::kOtgActiveMask) == 0u) return true;
		if (elapsed >= pollUs) return false;
		const uint32_t step = (elapsed < 1000u) ? 10u : 1000u;
		if (hw.delayUs) hw.delayUs(hw.cookie, step);
		elapsed += step;
	}
}

// ---- Live primary display timing decoding & normalization for multi-head planning ----
struct DecodedPrimaryOtgTiming {
	uint32_t hActive { 0u };
	uint32_t vActive { 0u };
	uint32_t hTotal  { 0u };
	uint32_t vTotal  { 0u };
	uint32_t hFront  { 0u };
	uint32_t hSync   { 0u };
	uint32_t vFront  { 0u };
	uint32_t vSync   { 0u };
};

// Decode raw DCN 4.01 OTG timing registers (H/V total, blank start/end, sync A),
// supporting both standard (blank_start > blank_end) and wrapped blanking intervals
// as well as non-zero H_SYNC_A_START / V_SYNC_A_START offsets.
inline DecodedPrimaryOtgTiming decode_primary_otg_timing(uint32_t hTotalReg,
                                                         uint32_t hBlankSeReg,
                                                         uint32_t hSyncAReg,
                                                         uint32_t vTotalReg,
                                                         uint32_t vBlankSeReg,
                                                         uint32_t vSyncAReg) {
	DecodedPrimaryOtgTiming out {};
	constexpr uint32_t kMask15 = 0x7FFFu;

	out.hTotal = (hTotalReg & kMask15) + 1u;
	out.vTotal = (vTotalReg & kMask15) + 1u;

	const uint32_t hbStart = hBlankSeReg & kMask15;
	const uint32_t hbEnd   = (hBlankSeReg >> 16) & kMask15;
	const uint32_t hsStart = hSyncAReg & kMask15;
	const uint32_t hsEnd   = (hSyncAReg >> 16) & kMask15;
	out.hSync = (hsEnd > hsStart) ? (hsEnd - hsStart) : hsEnd;
	if (hbStart > hbEnd && hbStart <= out.hTotal) {
		out.hActive = hbStart - hbEnd;
		out.hFront  = (out.hTotal > hbStart) ? (out.hTotal - hbStart) : 0u;
	} else if (hbEnd > hbStart && hbEnd < out.hTotal) {
		const uint32_t hBlank = hbEnd - hbStart;
		out.hActive = (out.hTotal > hBlank) ? (out.hTotal - hBlank) : 0u;
		out.hFront  = (hsStart > hbStart && hsStart < hbEnd) ? (hsStart - hbStart) : 0u;
	}

	const uint32_t vbStart = vBlankSeReg & kMask15;
	const uint32_t vbEnd   = (vBlankSeReg >> 16) & kMask15;
	const uint32_t vsStart = vSyncAReg & kMask15;
	const uint32_t vsEnd   = (vSyncAReg >> 16) & kMask15;
	out.vSync = (vsEnd > vsStart) ? (vsEnd - vsStart) : vsEnd;
	if (vbStart > vbEnd && vbStart <= out.vTotal) {
		out.vActive = vbStart - vbEnd;
		out.vFront  = (out.vTotal > vbStart) ? (out.vTotal - vbStart) : 0u;
	} else if (vbEnd > vbStart && vbEnd < out.vTotal) {
		const uint32_t vBlank = vbEnd - vbStart;
		out.vActive = (out.vTotal > vBlank) ? (out.vTotal - vBlank) : 0u;
		out.vFront  = (vsStart > vbStart && vsStart < vbEnd) ? (vsStart - vbStart) : 0u;
	}
	return out;
}

inline bool primary_pixel_clock_plausible_hz(uint64_t pixelClockHz,
                                             uint32_t hTotal,
                                             uint32_t vTotal) {
	if (pixelClockHz < 25000000ULL || pixelClockHz > 2500000000ULL ||
	    hTotal == 0u || vTotal == 0u) {
		return false;
	}
	const uint64_t framePixels = static_cast<uint64_t>(hTotal) * static_cast<uint64_t>(vTotal);
	return pixelClockHz >= framePixels * 20ULL && pixelClockHz <= framePixels * 540ULL;
}

struct PrimaryLiveTiming {
	bool     isDp          { true };
	uint32_t width         { 1920u };
	uint32_t height        { 1080u };
	uint32_t hTotal        { 2200u };
	uint32_t vTotal        { 1125u };
	uint32_t hFront        { 88u };
	uint32_t hSync         { 44u };
	uint32_t vFront        { 4u };
	uint32_t vSync         { 5u };
	uint32_t pitchPixels   { 1920u };
	uint32_t pixelClockKhz { 148500u };
	uint8_t  bpc           { 8u };
	bool     fromHardware  { false };
};

inline PrimaryLiveTiming normalize_primary_live_timing(bool isDp,
                                                       uint32_t hActive, uint32_t vActive,
                                                       uint32_t hTotal, uint32_t vTotal,
                                                       uint64_t pixelClockHz, uint8_t bpc,
                                                       uint32_t hFront = 0u, uint32_t hSync = 0u,
                                                       uint32_t vFront = 0u, uint32_t vSync = 0u,
                                                       uint32_t pitchPixels = 0u) {
	PrimaryLiveTiming out {};
	out.isDp = isDp;
	out.bpc  = (bpc == 10u || bpc == 12u) ? bpc : 8u;

	if (hActive >= 640u && vActive >= 480u && hTotal > hActive && vTotal > vActive &&
	    hTotal <= 32767u && vTotal <= 32767u) {
		out.width  = hActive;
		out.height = vActive;
		out.hTotal = hTotal;
		out.vTotal = vTotal;
		out.hFront = hFront;
		out.hSync  = hSync;
		out.vFront = vFront;
		out.vSync  = vSync;
		out.pitchPixels = (pitchPixels >= hActive && pitchPixels <= 32768u)
		                      ? pitchPixels
		                      : ((hActive + 63u) & ~63u);
		if (primary_pixel_clock_plausible_hz(pixelClockHz, hTotal, vTotal)) {
			out.pixelClockKhz = static_cast<uint32_t>((pixelClockHz + 500ULL) / 1000ULL);
		} else {
			// Estimate 60 Hz pixel clock if DTO/raster clock readback was absent or scaled.
			const uint64_t estHz = static_cast<uint64_t>(hTotal) * static_cast<uint64_t>(vTotal) * 60ULL;
			uint64_t estKhz = (estHz + 500ULL) / 1000ULL;
			if (estKhz < 25000ULL) estKhz = 25000ULL;
			if (estKhz > 2500000ULL) estKhz = 2500000ULL;
			out.pixelClockKhz = static_cast<uint32_t>(estKhz);
		}
		out.fromHardware = true;
		return out;
	}
	return out;
}

// ---- Parameterized HDMI DPMS / HPD hotplug / S3 state machine ----

enum class HpdAction : uint8_t {
	None = 0u,
	ScheduleReprobe,
	Teardown,
	CheckLink,
};

struct DualDisplayStateMachine {
	bool enabled { false };
	DualDisplayState state { DualDisplayState::Off };
	Reason reason { Reason::Disabled };
	bool wasActiveBeforeS3 { false };
	bool s3Suspended { false };
	bool deferredForPrimaryDpms { false };
	bool lastHpdHigh { false };
	bool reprobePending { false };
	uint64_t reprobeEarliestMs { 0ULL };
	uint64_t lastEventMs { 0ULL };
	uint64_t faultedAtMs { 0ULL };
	uint64_t lastShortWakeMs { 0ULL };
	uint32_t debounceMs { kDefaultHpdDebounceMs };
	uint32_t shortPulseWakeCooldownMs { kShortPulseWakeCooldownMs };
	uint32_t probeGen { 0u };
	uint32_t consecutiveFailures { 0u };
	uint32_t maxConsecutiveFailures { kDefaultMaxFailures };
	uint8_t probingHpd { 0xFFu };
	uint8_t reprobeHpd { 0xFFu };
	SecondaryRoute activeRoute {};
	HdmiNegotiatedMode activeMode {};

	void init(bool dualDisplayEnabled) {
		*this = DualDisplayStateMachine {};
		enabled = dualDisplayEnabled;
		state = dualDisplayEnabled ? DualDisplayState::Unplugged : DualDisplayState::Off;
		reason = dualDisplayEnabled ? Reason::Unplugged : Reason::Disabled;
	}

	void set_probing_hpd(uint8_t hpd) {
		if (state == DualDisplayState::Probing) {
			probingHpd = hpd;
		}
	}

	bool begin_boot_probe(bool primaryReady, bool hpdHigh) {
		lastHpdHigh = hpdHigh;
		if (!enabled) {
			state = DualDisplayState::Off;
			reason = Reason::Disabled;
			return false;
		}
		if (!primaryReady) {
			state = DualDisplayState::Faulted;
			reason = Reason::PrimaryNotReady;
			return false;
		}
		if (!hpdHigh) {
			state = DualDisplayState::Unplugged;
			reason = Reason::Unplugged;
			return false;
		}
		if (s3Suspended) {
			reason = Reason::S3Suspended;
			return false;
		}
		++probeGen;
		reprobePending = false;
		reprobeHpd = 0xFFu;
		probingHpd = 0xFFu;
		state = DualDisplayState::Probing;
		reason = Reason::Ok;
		return true;
	}

	// True only if the probe started at `expectedProbeGen` is still live (no mid-probe
	// unplug, S3 suspend, or newer probe superseded it).
	bool can_commit_probe(uint32_t expectedProbeGen) const {
		return enabled && !s3Suspended &&
		       state == DualDisplayState::Probing &&
		       lastHpdHigh &&
		       probeGen == expectedProbeGen;
	}

	void complete_probe(const SecondaryRoute &route,
	                    const HdmiNegotiatedMode &mode,
	                    bool hwBringupOk,
	                    bool nubOk,
	                    Reason failReason = Reason::Ok,
	                    uint64_t nowMs = 0ULL) {
		probingHpd = 0xFFu;
		if (!enabled) {
			state = DualDisplayState::Off;
			reason = Reason::Disabled;
			return;
		}
		if (mode.ok && hwBringupOk && nubOk) {
			activeRoute = route;
			activeMode = mode;
			consecutiveFailures = 0u;
			faultedAtMs = 0ULL;
			lastShortWakeMs = 0ULL;
			state = DualDisplayState::Active;
			reason = Reason::Ok;
			return;
		}
		Reason effective = failReason;
		if (effective == Reason::Ok) {
			if (!mode.ok) effective = mode.reason;
			else if (!hwBringupOk) effective = Reason::PipeBringupFailed;
			else effective = Reason::NubPublishFailed;
		}
		if (effective == Reason::Unplugged) {
			faultedAtMs = 0ULL;
			lastShortWakeMs = 0ULL;
			state = DualDisplayState::Unplugged;
			reason = Reason::Unplugged;
			return;
		}
		if (consecutiveFailures < 0xFFFFFFFFu) ++consecutiveFailures;
		faultedAtMs = (nowMs != 0ULL) ? nowMs : lastEventMs;
		state = DualDisplayState::Faulted;
		reason = effective;
	}

	bool on_dpms_off() {
		if (!enabled || state != DualDisplayState::Active) return false;
		state = DualDisplayState::DpmsOff;
		reason = Reason::DpmsOff;
		return true;
	}

	bool on_dpms_on(bool wakeOk) {
		if (!enabled || state != DualDisplayState::DpmsOff || s3Suspended) return false;
		if (wakeOk) {
			state = DualDisplayState::Active;
			reason = Reason::Ok;
			return true;
		}
		if (consecutiveFailures < 0xFFFFFFFFu) ++consecutiveFailures;
		state = DualDisplayState::Faulted;
		reason = Reason::PipeBringupFailed;
		return false;
	}

	HpdAction on_hpd_event(bool senseHigh, uint64_t nowMs, bool isShortPulse = false) {
		lastHpdHigh = senseHigh;
		lastEventMs = nowMs;
		if (!enabled || s3Suspended) return HpdAction::None;

		if (!senseHigh) {
			reprobePending = false;
			reprobeHpd = 0xFFu;
			probingHpd = 0xFFu;
			faultedAtMs = 0ULL;
			lastShortWakeMs = 0ULL;
			const bool wasLive = (state == DualDisplayState::Active || state == DualDisplayState::DpmsOff);
			state = DualDisplayState::Unplugged;
			reason = Reason::Unplugged;
			consecutiveFailures = 0u;
			return wasLive ? HpdAction::Teardown : HpdAction::None;
		}

		// Short pulse (DP IRQ_HPD) with HPD high:
		// - While Active: request a lightweight DPCD link-status check.
		// - While Faulted: allow a wake pulse to schedule a debounced reprobe once
		//   the post-failure cooldown has elapsed and retry budget remains (waking a
		//   monitor that was asleep at boot without cable replug), while still suppressing
		//   immediate post-PHY-disable bounce storms.
		if (isShortPulse) {
			if (state == DualDisplayState::Active) {
				return HpdAction::CheckLink;
			}
			if (state == DualDisplayState::Faulted && !reprobePending &&
			    consecutiveFailures < maxConsecutiveFailures) {
				const uint64_t refMs = (lastShortWakeMs > faultedAtMs) ? lastShortWakeMs : faultedAtMs;
				if (nowMs >= refMs &&
				    (nowMs - refMs) >= static_cast<uint64_t>(shortPulseWakeCooldownMs)) {
					lastShortWakeMs = nowMs;
					reprobePending = true;
					reprobeEarliestMs = nowMs + static_cast<uint64_t>(debounceMs);
					return HpdAction::ScheduleReprobe;
				}
			}
			return HpdAction::None;
		}

		if (state == DualDisplayState::Active || state == DualDisplayState::Probing) {
			return HpdAction::None;
		}
		if (state == DualDisplayState::Faulted && consecutiveFailures >= maxConsecutiveFailures) {
			return HpdAction::None;
		}
		reprobePending = true;
		reprobeEarliestMs = nowMs + static_cast<uint64_t>(debounceMs);
		return HpdAction::ScheduleReprobe;
	}

	// Pin-aware HPD event filter for 3- and 4-port GPUs: ignores disconnect/short-pulse
	// events on unrelated non-primary ports so an unused port bounce never tears down
	// live secondary displays or cancels an in-flight probe on another pin, while
	// allowing long-plug events on an additional free port to schedule multi-display bringup.
	HpdAction on_hpd_event_for_pin(uint32_t hpd,
	                               bool senseHigh,
	                               uint64_t nowMs,
	                               bool isShortPulse = false,
	                               bool otherNonPrimaryHigh = false) {
		if (!enabled || s3Suspended) return HpdAction::None;

		if ((state == DualDisplayState::Active || state == DualDisplayState::DpmsOff) &&
		    route_valid(activeRoute)) {
			if (hpd != activeRoute.hpd) {
				if (state == DualDisplayState::Active && senseHigh && !isShortPulse &&
				    !reprobePending) {
					lastHpdHigh = true;
					lastEventMs = nowMs;
					reprobePending = true;
					reprobeHpd = (hpd < 4u) ? static_cast<uint8_t>(hpd) : 0xFFu;
					reprobeEarliestMs = nowMs + static_cast<uint64_t>(debounceMs);
					return HpdAction::ScheduleReprobe;
				}
				return HpdAction::None;
			}
		} else if (state == DualDisplayState::Probing) {
			if (!senseHigh) {
				if (probingHpd < 4u && hpd != probingHpd) {
					return HpdAction::None;
				}
				if (probingHpd >= 4u && otherNonPrimaryHigh) {
					return HpdAction::None;
				}
			}
		} else if (reprobePending && !senseHigh) {
			if (reprobeHpd < 4u && hpd != reprobeHpd) {
				return HpdAction::None;
			}
		}

		const HpdAction act = on_hpd_event(senseHigh, nowMs, isShortPulse);
		if (act == HpdAction::ScheduleReprobe) {
			reprobeHpd = (hpd < 4u) ? static_cast<uint8_t>(hpd) : 0xFFu;
		} else if (!reprobePending) {
			reprobeHpd = 0xFFu;
		}
		return act;
	}

	bool poll_reprobe_due(uint64_t nowMs) {
		if (!enabled || s3Suspended || !reprobePending) return false;
		if (nowMs < reprobeEarliestMs) return false;
		reprobePending = false;
		if (!lastHpdHigh) {
			reprobeHpd = 0xFFu;
			probingHpd = 0xFFu;
			state = DualDisplayState::Unplugged;
			reason = Reason::Unplugged;
			return false;
		}
		++probeGen;
		probingHpd = reprobeHpd;
		reprobeHpd = 0xFFu;
		state = DualDisplayState::Probing;
		reason = Reason::Ok;
		return true;
	}

	// S3 suspend contract: record whether HDMI was live, block HPD/DPMS wake while asleep,
	// and ask caller to cleanly power down HDMI TMDS without disturbing primary DP.
	bool on_s3_suspend() {
		if (!enabled) return false;
		reprobePending = false;
		reprobeHpd = 0xFFu;
		probingHpd = 0xFFu;
		s3Suspended = true;
		wasActiveBeforeS3 = (state == DualDisplayState::Active) || deferredForPrimaryDpms;
		deferredForPrimaryDpms = false;
		if (wasActiveBeforeS3) {
			state = DualDisplayState::DpmsOff;
			reason = Reason::S3Suspended;
			return true;
		}
		return false;
	}

	// Defer a pending/due secondary probe while primary OTG is DPMS-blanked (e.g. DarkWake)
	// so secondary stays dark during DarkWake and resumes cleanly on primary DPMS unblank.
	void defer_probe_for_primary_dpms() {
		if (!enabled || s3Suspended) return;
		deferredForPrimaryDpms = true;
		reprobePending = false;
		reprobeHpd = 0xFFu;
		probingHpd = 0xFFu;
		if (state == DualDisplayState::Probing || state == DualDisplayState::Unplugged) {
			state = DualDisplayState::DpmsOff;
			reason = Reason::DpmsOff;
		}
	}

	HpdAction on_primary_dpms_unblank(uint64_t nowMs) {
		if (!enabled || s3Suspended || !deferredForPrimaryDpms) {
			return HpdAction::None;
		}
		deferredForPrimaryDpms = false;
		consecutiveFailures = 0u;
		lastHpdHigh = true;
		lastEventMs = nowMs;
		reprobePending = true;
		reprobeHpd = 0xFFu;
		reprobeEarliestMs = nowMs + static_cast<uint64_t>(debounceMs);
		if (state == DualDisplayState::DpmsOff) {
			state = DualDisplayState::Unplugged;
			reason = Reason::Ok;
		}
		return HpdAction::ScheduleReprobe;
	}

	// S3 resume contract: lift suspend block and schedule bounded re-probe if sink is present,
	// or defer cleanly until primary DPMS unblanks when waking into DarkWake.
	HpdAction on_s3_resume(bool hpdHigh, uint64_t nowMs, bool primaryDpmsBlanked = false) {
		lastHpdHigh = hpdHigh;
		s3Suspended = false;
		if (!enabled) {
			deferredForPrimaryDpms = false;
			state = DualDisplayState::Off;
			reason = Reason::Disabled;
			return HpdAction::None;
		}
		const bool shouldReprobe = hpdHigh || wasActiveBeforeS3;
		wasActiveBeforeS3 = false;
		if (primaryDpmsBlanked) {
			if (shouldReprobe) {
				deferredForPrimaryDpms = true;
				reprobePending = false;
				reprobeHpd = 0xFFu;
				probingHpd = 0xFFu;
				consecutiveFailures = 0u;
				state = DualDisplayState::DpmsOff;
				reason = Reason::DpmsOff;
			} else {
				deferredForPrimaryDpms = false;
				state = DualDisplayState::Unplugged;
				reason = Reason::Unplugged;
			}
			return HpdAction::None;
		}
		deferredForPrimaryDpms = false;
		if (!hpdHigh) {
			state = DualDisplayState::Unplugged;
			reason = Reason::Unplugged;
			return HpdAction::None;
		}
		if (shouldReprobe) {
			consecutiveFailures = 0u;
			reprobePending = true;
			reprobeEarliestMs = nowMs + static_cast<uint64_t>(debounceMs);
			state = DualDisplayState::Unplugged;
			reason = Reason::Ok;
			return HpdAction::ScheduleReprobe;
		}
		return HpdAction::None;
	}
};

	// Pure VRR-vs-secondary coordination policy:
	// Disarm active primary VRR before shrinking DET or bringing up a secondary display head
	// so CRB/DET updates never race extended VRR vtotal; re-evaluate VRR policy only after
	// all secondary displays have disconnected.
	inline bool should_disarm_primary_vrr_for_secondary(bool vrrActive) {
		return vrrActive;
	}

	inline bool should_rearm_primary_vrr_after_secondary(bool secondaryActive,
	                                                     bool vrrActive,
	                                                     bool vrrCapsSupported,
	                                                     bool vrrShouldArm) {
		return !secondaryActive && !vrrActive && vrrCapsSupported && vrrShouldArm;
	}

	// Tri-state HPD sense classification so unreadable / quiesced DCN reads
	// (UINT32_MAX) are never mistaken for an unplugged cable (0x0).
	enum class HpdSenseSample : uint8_t {
		Disconnected = 0u,
		Connected    = 1u,
		Unavailable  = 2u,
	};

	inline HpdSenseSample classify_hpd_sense(uint32_t raw) {
		if (raw == 0xFFFFFFFFu) return HpdSenseSample::Unavailable;
		return rdna4hpd::hpd_sense_connected(raw) ? HpdSenseSample::Connected
		                                          : HpdSenseSample::Disconnected;
	}

	// Unplug confirmation debounce window (1.5 s HPD low settle before teardown).
	static constexpr uint32_t kUnplugSettleMs     = 1500u;
	static constexpr uint32_t kUnplugSettlePollMs = 100u;

	// Compute persistent secondary slot count from non-primary AtomBIOS routes.
	inline uint32_t persistent_secondary_slot_count(uint32_t nonPrimaryRouteCount,
	                                                uint32_t maxSlots = 4u) {
		if (nonPrimaryRouteCount == 0u || maxSlots == 0u) return 0u;
		return (nonPrimaryRouteCount > maxSlots) ? maxSlots : nonPrimaryRouteCount;
	}

	// Transport label reported in Garnet,MultiDisplayMode for active secondary outputs.
	constexpr const char *secondary_transport_label(bool isDp, bool isHdmiMode, bool isFrl) {
		if (isDp) return "DP";
		if (isFrl) return "HDMI-FRL";
		return isHdmiMode ? "HDMI-TMDS" : "DVI-TMDS";
	}

	constexpr const char *secondary_short_transport_label(bool isDp, bool isFrl) {
		if (isDp) return "DP";
		return isFrl ? "HDMI-FRL" : "HDMI";
	}

	// Secondary scanout-lit state tracking for dual-display DPMS UCLK unpin and RunPM.
	// Separate from autoSecondaryIsActive() (which tracks pipe/CRB ownership for DET0,
	// FAMS2, and DSC/ODM), a secondary slot drops out of scanout-lit only once live flips
	// are retired AND HUBP_BLANK_EN is asserted and drained (never via audio state).
	// On unblank or hotplug, the slot marks lit and re-pins UCLK strictly before clearing
	// HUBP_BLANK_EN.
	static constexpr uint32_t kMaxSecondaryScanoutSlots = 4u;

	struct SecondaryScanoutSlot {
		bool active { false };
		bool flipsRetired { false };
		bool hubpBlanked { false };
		bool unblankPending { false };
		bool prevFlipsRetired { false };
		bool prevHubpBlanked { false };
	};

	constexpr bool secondary_slot_scanout_lit(const SecondaryScanoutSlot &slot) {
		return slot.active && (slot.unblankPending || !(slot.flipsRetired && slot.hubpBlanked));
	}

	struct SecondaryScanoutTracker {
		bool s3Suspended { false };
		bool probing { false };
		bool teardownInProgress { false };
		SecondaryScanoutSlot slots[kMaxSecondaryScanoutSlots] {};

		void reset() {
			s3Suspended = false;
			probing = false;
			teardownInProgress = false;
			for (uint32_t i = 0u; i < kMaxSecondaryScanoutSlots; ++i) {
				slots[i] = SecondaryScanoutSlot {};
			}
		}

		void set_slot_active(uint32_t slotIdx) {
			if (slotIdx >= kMaxSecondaryScanoutSlots) return;
			slots[slotIdx] = SecondaryScanoutSlot {};
			slots[slotIdx].active = true;
		}

		void clear_slot(uint32_t slotIdx) {
			if (slotIdx >= kMaxSecondaryScanoutSlots) return;
			slots[slotIdx] = SecondaryScanoutSlot {};
		}

		// Marks slot scanout-lit strictly BEFORE UCLK re-pin and HUBP_BLANK_EN clear
		// so concurrent DPMS UCLK unpin or RunPM suspend cannot race ahead of unblank.
		bool begin_unblank(uint32_t slotIdx) {
			if (slotIdx >= kMaxSecondaryScanoutSlots || !slots[slotIdx].active) return false;
			SecondaryScanoutSlot &sl = slots[slotIdx];
			sl.prevFlipsRetired = sl.flipsRetired;
			sl.prevHubpBlanked = sl.hubpBlanked;
			sl.unblankPending = true;
			sl.flipsRetired = false;
			sl.hubpBlanked = false;
			return true;
		}

		void finish_unblank(uint32_t slotIdx, bool ok) {
			if (slotIdx >= kMaxSecondaryScanoutSlots || !slots[slotIdx].active) return;
			SecondaryScanoutSlot &sl = slots[slotIdx];
			sl.unblankPending = false;
			if (ok) {
				sl.flipsRetired = false;
				sl.hubpBlanked = false;
				sl.prevFlipsRetired = false;
				sl.prevHubpBlanked = false;
			} else {
				sl.flipsRetired = sl.prevFlipsRetired;
				sl.hubpBlanked = sl.prevHubpBlanked;
			}
		}

		// Called strictly after flip retirement and HUBP_BLANK_EN drain finish and
		// display lease is released. Fails closed (stays lit) unless both succeeded.
		void record_blank_result(uint32_t slotIdx, bool flipsRetired, bool hubpBlankedOk) {
			if (slotIdx >= kMaxSecondaryScanoutSlots || !slots[slotIdx].active) return;
			SecondaryScanoutSlot &sl = slots[slotIdx];
			sl.unblankPending = false;
			if (flipsRetired && hubpBlankedOk) {
				sl.flipsRetired = true;
				sl.hubpBlanked = true;
			} else {
				sl.flipsRetired = false;
				sl.hubpBlanked = false;
			}
		}

		bool any_active() const {
			if (s3Suspended) return false;
			if (probing || teardownInProgress) return true;
			for (uint32_t i = 0u; i < kMaxSecondaryScanoutSlots; ++i) {
				if (slots[i].active) return true;
			}
			return false;
		}

		bool any_scanout_lit() const {
			if (s3Suspended) return false;
			if (probing || teardownInProgress) return true;
			for (uint32_t i = 0u; i < kMaxSecondaryScanoutSlots; ++i) {
				if (secondary_slot_scanout_lit(slots[i])) return true;
			}
			return false;
		}
	};

	// UCLK pin + GPU wake must succeed strictly before clearing secondary HUBP_BLANK_EN.
	constexpr bool secondary_unblank_requires_uclk_pin(bool slotActive) {
		return slotActive;
	}

	// RunPM runtime-suspend fails closed whenever primary is active or any secondary
	// OTG/link is still unblanked (scanout-lit).
	constexpr bool runpm_may_suspend_displays(bool primaryActive, bool secondaryScanoutLit) {
		return !primaryActive && !secondaryScanoutLit;
	}

	// Never shrink single-head live DET segments (e.g. 20 -> 4) while HUBP still scans
	// SW_LINEAR and transitions to non-DCC SW_64KB_2D: non-DCC scanout needs no COMPBUF
	// growth, and keeping the larger live DET avoids starving SW_LINEAR before flip latch.
	constexpr bool should_skip_linear_to_tiled_det_shrink(uint32_t streamCount,
	                                                      bool haveHwState,
	                                                      uint8_t hwSw,
	                                                      uint8_t targetSw,
	                                                      bool targetDcc,
	                                                      uint32_t liveDetSegs,
	                                                      uint32_t solvedDetSegs) {
		return (streamCount == 1u) && haveHwState && (hwSw == 0u) && (targetSw == 3u) &&
		       !targetDcc && (solvedDetSegs > 0u) && (liveDetSegs >= solvedDetSegs);
	}

} // namespace rdna4hdmiauto
