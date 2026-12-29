// dcn_vrr_pure.h: Pure-logic EDID Display Range Limits (0xFD) / AMD FreeSync VSDB /
// CTA-861 HDMI Forum VRR parser, generic integer OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX
// calculator, DP Adaptive-Sync SDP & FreeSync SPD InfoFrame encoders, and DCN 4.01
// OTG/VPG VRR hardware programming.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "amd/garnet_boot_default_pure.h"
#include "dcn41_hdmi_frl.h"
#include "dcn41_modeset.h"
#include "dp_edid_aux.h"
#include "edid_modes_pure.h"

namespace rdna4vrr {

// ---- Default-ON capability gate (`garnet-vrr=0` disables; `garnet-vrr=2` forces HW arming) ----
// Hardware OTG/DPCD VRR remains in standby with zero FAMS2/UCLK impact until the OS enables VRR
// (or `garnet-vrr=2` explicitly requests bench force-arming).
inline bool boot_arg_enabled(bool present, uint32_t value) {
	return garnetboot::on_unless_zero(present, value);
}

inline bool boot_arg_force_arm(bool present, uint32_t value) {
	return present && value == 2u;
}

inline bool should_arm_hardware(bool gateEnabled, bool osEnabled, bool forceArm) {
	return gateEnabled && (osEnabled || forceArm);
}

// ---- Strict FAMS2 <-> VRR mutual-exclusion arbitration across all DCN pipes ----
// Hard invariant: FAMS2 microscheduling and active VRR DRR can NEVER coexist on any pipe.
//   - Arming VRR on any pipe MUST first pin UCLK (if unpinned) and cleanly disarm FAMS2.
//   - Re-arming FAMS2 is permitted ONLY when VRR is inactive on ALL pipes (vrrActiveMask == 0).
struct Fams2VrrArbiterState {
	bool     fams2Armed    { false };
	bool     uclkUnpinned  { false };
	uint32_t vrrActiveMask { 0u }; // bit i = OTG pipe i has active VRR
};

enum class Fams2VrrAction : uint8_t {
	NoOp = 0u,
	AllowDirect,
	DisarmFams2ThenArmVrr,
	DenyFams2VrrActive,
	DisarmVrrKeepFams2Off,
	DisarmVrrAllowFams2,
	InvalidPipe,
};

struct Fams2VrrDecision {
	Fams2VrrAction action            { Fams2VrrAction::NoOp };
	bool           pinUclkFirst      { false };
	bool           disarmFams2First  { false };
	bool           allowVrrArm       { false };
	bool           allowFams2Arm     { false };
	uint32_t       nextVrrMask       { 0u };
};

constexpr uint32_t kAllOtgPipesMask = (1u << 4u) - 1u;

constexpr bool arbiterInvariantHolds(const Fams2VrrArbiterState &s) {
	return !(s.fams2Armed && (s.vrrActiveMask != 0u)) &&
	       ((s.vrrActiveMask & ~kAllOtgPipesMask) == 0u);
}

constexpr Fams2VrrDecision planVrrArmForPipe(const Fams2VrrArbiterState &s, uint32_t pipe) {
	if (pipe >= 4u) {
		return Fams2VrrDecision { Fams2VrrAction::InvalidPipe, false, false, false, false, s.vrrActiveMask };
	}
	const uint32_t bit = 1u << pipe;
	if (s.fams2Armed) {
		return Fams2VrrDecision {
			Fams2VrrAction::DisarmFams2ThenArmVrr,
			s.uclkUnpinned,
			true,
			true,
			false,
			s.vrrActiveMask | bit,
		};
	}
	if ((s.vrrActiveMask & bit) != 0u) {
		return Fams2VrrDecision { Fams2VrrAction::NoOp, false, false, true, false, s.vrrActiveMask };
	}
	return Fams2VrrDecision {
		Fams2VrrAction::AllowDirect,
		s.uclkUnpinned,
		false,
		true,
		false,
		s.vrrActiveMask | bit,
	};
}

constexpr void commitFams2Disarmed(Fams2VrrArbiterState &s) {
	s.fams2Armed = false;
	s.uclkUnpinned = false;
}

constexpr bool commitVrrArmed(Fams2VrrArbiterState &s, uint32_t pipe) {
	if (pipe >= 4u || s.fams2Armed) return false;
	s.vrrActiveMask |= (1u << pipe);
	s.uclkUnpinned = false;
	return true;
}

constexpr Fams2VrrDecision planVrrDisarmForPipe(const Fams2VrrArbiterState &s, uint32_t pipe) {
	if (pipe >= 4u) {
		return Fams2VrrDecision { Fams2VrrAction::InvalidPipe, false, false, false, false, s.vrrActiveMask };
	}
	const uint32_t nextMask = s.vrrActiveMask & ~(1u << pipe);
	if (nextMask == 0u) {
		return Fams2VrrDecision {
			Fams2VrrAction::DisarmVrrAllowFams2,
			false,
			false,
			false,
			true,
			0u,
		};
	}
	return Fams2VrrDecision {
		Fams2VrrAction::DisarmVrrKeepFams2Off,
		false,
		false,
		false,
		false,
		nextMask,
	};
}

constexpr bool commitVrrDisarmed(Fams2VrrArbiterState &s, uint32_t pipe) {
	if (pipe >= 4u) return false;
	s.vrrActiveMask &= ~(1u << pipe);
	return true;
}

constexpr Fams2VrrDecision planFams2Arm(const Fams2VrrArbiterState &s) {
	if (s.vrrActiveMask != 0u) {
		return Fams2VrrDecision {
			Fams2VrrAction::DenyFams2VrrActive,
			false,
			false,
			false,
			false,
			s.vrrActiveMask,
		};
	}
	return Fams2VrrDecision { Fams2VrrAction::AllowDirect, false, false, false, true, 0u };
}

constexpr bool commitFams2Armed(Fams2VrrArbiterState &s) {
	if (s.vrrActiveMask != 0u) return false;
	s.fams2Armed = true;
	return true;
}

constexpr bool fams2PermittedWithVrr(uint32_t vrrActiveMask) {
	return vrrActiveMask == 0u;
}

// The secondary head turns FAMS2 off on the primary head before it arms VRR. Whether the primary has
// to evaluate FAMS2 again afterwards. `disarmTried` counts a failed disarm too: it can already have
// pinned UCLK.
constexpr bool secondaryVrrNeedsFams2Rearm(bool vrrWasActive, bool disarmTried, bool vrrActive,
                                           uint32_t vrrActiveMask) {
	return (vrrWasActive || disarmTried) && !vrrActive && fams2PermittedWithVrr(vrrActiveMask);
}

// ---- DCN 4.01 OTG / VPG / DP / HDMI VRR register offsets (DMU segment 2, dcn_4_1_0_offset.h) ----
constexpr uint32_t kMaxOtgInstances          = 4u;
constexpr uint32_t kMaxDigInstances          = 4u;
constexpr uint32_t kSeg2OtgStride            = rdna4modeset::kSeg2OtgStride;     // 0x0080u
constexpr uint32_t kSeg2DigStride            = rdna4modeset::kSeg2DigStride;     // 0x0124u
constexpr uint32_t kSeg2Otg0VTotal           = rdna4modeset::kSeg2Otg0VTotal;    // 0x1b2fu
constexpr uint32_t kSeg2Otg0VTotalMin        = rdna4modeset::kSeg2Otg0VTotalMin; // 0x1b30u
constexpr uint32_t kSeg2Otg0VTotalMax        = rdna4modeset::kSeg2Otg0VTotalMax; // 0x1b31u
constexpr uint32_t kSeg2Otg0VTotalControl    = 0x1b33u; // OTG0_OTG_V_TOTAL_CONTROL (abs 0x4ff3)
constexpr uint32_t kSeg2Otg0TrigaCntl        = 0x1b3bu; // OTG0_OTG_TRIGA_CNTL (abs 0x4ffb)
constexpr uint32_t kSeg2Otg0TrigaManualTrig  = 0x1b3cu; // OTG0_OTG_TRIGA_MANUAL_TRIG (abs 0x4ffc)
constexpr uint32_t kSeg2Otg0MasterLock       = rdna4modeset::kSeg2Otg0MasterLock; // 0x1b89u
constexpr uint32_t kSeg2Otg0GlobalCtrl2      = 0x1b90u; // OTG0_OTG_GLOBAL_CONTROL2 (abs 0x5050)
constexpr uint32_t kSeg2Otg0ManualFlowControl = 0x1b94u; // OTG0_OTG_MANUAL_FLOW_CONTROL (abs 0x5054)
constexpr uint32_t kSeg2Dp0SecCntl           = rdna4modeset::kSeg2Dp0SecCntl;    // 0x2141u
constexpr uint32_t kSeg2Dp0SecCntl1          = 0x2142u; // DP0_DP_SEC_CNTL1 (abs 0x5602)
constexpr uint32_t kSeg2Dp0SecCntl5          = 0x216cu; // DP0_DP_SEC_CNTL5 (abs 0x562c)
constexpr uint32_t kSeg2Dig0HdmiGenPktCtrl0  = 0x20a5u; // DIG0_HDMI_GENERIC_PACKET_CONTROL0 (GSP4)
constexpr uint32_t kSeg2Dig0HdmiGenPktCtrl3  = 0x20abu; // DIG0_HDMI_GENERIC_PACKET_CONTROL3 (GSP4 line)
constexpr uint32_t kSeg2Dig0HdmiGenPktCtrl4  = 0x20acu; // DIG0_HDMI_GENERIC_PACKET_CONTROL4 (GSP6 line)

// OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX hardware field width (15-bit, 0-based count: max 32767 -> 32768 lines).
constexpr uint32_t kOtgVTotalRegMask         = 0x00007fffu;
constexpr uint32_t kOtgVTotalMaxLines        = 32768u;

// OTG_V_TOTAL_CONTROL bitfields (dcn_4_1_0_sh_mask.h).
// On DCN 4.0.1, OTG_SET_V_TOTAL_MIN_MASK is always enabled; bit 17 ((1 << 1) << 16) selects TRIGA.
constexpr uint32_t kOtgVTotalMinSel          = (1u << 0);  // OTG_V_TOTAL_MIN_SEL [0]
constexpr uint32_t kOtgVTotalMaxSel          = (1u << 1);  // OTG_V_TOTAL_MAX_SEL [1]
constexpr uint32_t kOtgForceLockOnEvent      = (1u << 4);  // OTG_FORCE_LOCK_ON_EVENT [4]
constexpr uint32_t kOtgSetVTotalMinMaskBits  = 0xffff0000u; // OTG_SET_V_TOTAL_MIN_MASK [31:16]
constexpr uint32_t kOtgSetVTotalMinMaskTrigA = (1u << 1) << 16; // 0x00020000u (TRIGA event)
constexpr uint32_t kOtgVrrCtrlManagedMask    = kOtgVTotalMinSel | kOtgVTotalMaxSel |
                                               kOtgForceLockOnEvent | kOtgSetVTotalMinMaskBits;

// OTG_TRIGA_CNTL, OTG_GLOBAL_CONTROL2, and OTG_MASTER_UPDATE_LOCK bitfields (dcn_4_1_0_sh_mask.h).
constexpr uint32_t kOtgTrigaSourceManual             = 22u;         // OTG_TRIGA_SOURCE_SELECT [4:0] = 22
constexpr uint32_t kOtgTrigaPipeShift                = 5u;          // OTG_TRIGA_SOURCE_PIPE_SELECT [7:5]
constexpr uint32_t kOtgTrigaRisingEdge               = (1u << 16);  // OTG_TRIGA_RISING_EDGE_DETECT_CNTL [17:16] = 1
constexpr uint32_t kOtgTrigaClear                    = (1u << 31);  // OTG_TRIGA_CLEAR [31] = 1
constexpr uint32_t kOtgMasterLockStatusMask          = (1u << 8);   // UPDATE_LOCK_STATUS [8]
constexpr uint32_t kOtgGlobalCtrl2ManualFlowSelShift = 16u;         // MANUAL_FLOW_CONTROL_SEL [18:16]
constexpr uint32_t kOtgGlobalCtrl2ManualFlowSelMask  = (7u << 16);  // 0x00070000u

// VPG slots allocated to VRR (disjoint from HDR10 slots 0 & 3, DSC PPS slots 11..14,
// and reserved DP Send Immediate slot 4).
constexpr uint32_t kVpgSlotDpFreeSyncSpd     = 2u; // DP AMD FreeSync SPD (GSP2)
constexpr uint32_t kVpgSlotHdmiFreeSyncSpd   = 4u; // HDMI FreeSync SPD (GENERIC4)
constexpr uint32_t kVpgSlotDpAdaptiveSync    = 5u; // DP 2.0 Adaptive-Sync SDP (GSP5)
constexpr uint32_t kVpgSlotHdmiVtem          = 6u; // HDMI Forum VRR metadata on TMDS (GENERIC6)
// VPG4 slots of the FRL stream encoder; 0, 1, 3 and 4..9 hold AVI, HF-VSIF, HDR and CVTEM.
constexpr uint32_t kVpg4SlotFreeSyncSpd      = 10u;
constexpr uint32_t kVpg4SlotVtem             = 12u;

// DP_SEC_CNTL / DP_SEC_CNTL1 / DP_SEC_CNTL5 bits (dcn_4_1_0_sh_mask.h).
constexpr uint32_t kDpSecStreamEnable        = rdna4modeset::kDpSecStreamEnable; // bit 0
constexpr uint32_t kDpSecGsp2Enable          = (1u << 22); // DP_SEC_GSP2_ENABLE [22] (VPG slot 2)
constexpr uint32_t kDpSecGsp5Enable          = (1u << 25); // DP_SEC_GSP5_ENABLE [25] (VPG slot 5)
constexpr uint32_t kDpSecVrrBitsMask         = kDpSecGsp2Enable | kDpSecGsp5Enable;
constexpr uint32_t kDpSecCntl1Gsp5LineRef    = (1u << 13); // DP_SEC_GSP5_LINE_REFERENCE [13] (1=REFER_TO_OTG_SOF)
constexpr uint32_t kDpSecCntl5Gsp5LineNumMask = 0x0000ffffu; // DP_SEC_GSP5_LINE_NUM [15:0]
constexpr uint32_t kDpSecGsp5LineNum         = 2u;

// DIG_HDMI_GENERIC_PACKET_CONTROL0 / CONTROL3 bits for VPG generic packet 4 (dcn_4_1_0_sh_mask.h).
constexpr uint32_t kHdmiGeneric4Send         = (1u << 16); // HDMI_GENERIC4_SEND [16]
constexpr uint32_t kHdmiGeneric4Cont         = (1u << 17); // HDMI_GENERIC4_CONT [17]
constexpr uint32_t kHdmiGeneric4Mask         = kHdmiGeneric4Send | kHdmiGeneric4Cont;
constexpr uint32_t kHdmiGeneric4LineMask     = 0x0000ffffu; // HDMI_GENERIC4_LINE [15:0]
constexpr uint32_t kHdmiGeneric4LineNum      = 2u;
constexpr uint32_t kHdmiGeneric6Send         = (1u << 24); // HDMI_GENERIC6_SEND [24]
constexpr uint32_t kHdmiGeneric6Cont         = (1u << 25); // HDMI_GENERIC6_CONT [25]
constexpr uint32_t kHdmiGeneric6Mask         = kHdmiGeneric6Send | kHdmiGeneric6Cont;
constexpr uint32_t kHdmiGeneric6LineMask     = 0x0000ffffu; // HDMI_GENERIC6_LINE [15:0] in CONTROL4
constexpr uint32_t kHdmiVrrPacketLine        = 2u;

// DPCD 0x00107 (DOWNSPREAD_CTRL) Adaptive-Sync MSA timing ignore bit.
constexpr uint32_t kDpcdDownspreadCtrl       = 0x0107u;
constexpr uint8_t  kDpcdIgnoreMsaTimingParam = 0x80u; // bit 7: IGNORE_MSA_TIMING_PARAM

// Sanity bounds for EDID VRR range validation (Hz).
constexpr uint32_t kVrrMinSaneHz            = 20u;
constexpr uint32_t kVrrMaxSaneHz            = 1000u;
constexpr uint32_t kVrrMinSpanHz            = 5u;

enum class VrrSource : uint32_t {
	None            = 0u,
	EdidRangeLimits = 1u,
	AmdFreeSyncVsdb = 2u,
	HdmiForumVsdb   = 3u,
};

struct VrrCaps {
	bool valid;
	bool supported;
	VrrSource source;
	uint32_t vMinHz;
	uint32_t vMaxHz;
	bool hasAmdVsdb;
	uint8_t amdVsdbVersion;
	uint8_t amdVsdbFlags;
	bool hasHdmiForumVrr;
	bool hasContinuousFreq;
	bool dpAdaptiveSyncCapable;    // DPCD 0x0007 bit 6 (MSA_TIMING_PAR_IGNORE_EN)
	bool dpAdaptiveSyncSdpSupported; // DPCD 0x2214 bit 0 (ADAPTIVE_SYNC_SDP_SUPPORTED)
};

struct VrrTimingBounds {
	bool valid;
	uint32_t nominalRefreshMilliHz;
	uint32_t effectiveMinHz;
	uint32_t effectiveMaxHz;
	uint32_t nominalVTotal;
	uint32_t vTotalMin;
	uint32_t vTotalMax;
	uint32_t vTotalMinReg;      // OTG_V_TOTAL_MIN (0-based: vTotalMin - 1)
	uint32_t vTotalMaxReg;      // OTG_V_TOTAL_MAX (0-based: vTotalMax - 1)
	uint32_t achievedMinMilliHz;
	uint32_t achievedMaxMilliHz;
	bool lfcEligible;           // effectiveMaxHz >= 2 * effectiveMinHz
	uint32_t baseVFront;        // VTEM Base_Vfront and Base_Refresh_Rate; both 0 for a CTA VIC,
	uint32_t baseRefreshHz;     // whose base timing the sink already knows
};

inline bool vrrRangeSane(uint32_t minHz, uint32_t maxHz) {
	return minHz >= kVrrMinSaneHz && maxHz <= kVrrMaxSaneHz &&
	       maxHz > minHz && (maxHz - minHz) >= kVrrMinSpanHz;
}

inline const char *sourceName(VrrSource src) {
	switch (src) {
		case VrrSource::AmdFreeSyncVsdb: return "amd-freesync-vsdb";
		case VrrSource::HdmiForumVsdb:   return "hdmi-forum-vsdb";
		case VrrSource::EdidRangeLimits: return "edid-range-limits";
		default:                         return "none";
	}
}

// Parse EDID base block 0xFD Display Range Limits, CTA-861 AMD FreeSync VSDB (OUI 0x00001A),
// and CTA-861 HDMI Forum VSDB (OUI 0xC45DD8). On DisplayPort outputs (`isDpOutput == true`),
// VESA DP Adaptive-Sync requires DPCD 0x0007[6] (`dpcdMsaTimingParIgnore == true`) even when
// an AMD FreeSync VSDB is present. Fails closed on null, truncated, or corrupt EDID.
inline bool parseEdidVrrCaps(const uint8_t *edid, size_t len, VrrCaps *out,
                             bool dpcdMsaTimingParIgnore = false,
                             bool dpcdAdaptiveSyncSdp = false,
                             bool isDpOutput = false) {
	if (!out) return false;
	*out = VrrCaps {};
	if (!edid || len < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) {
		return false;
	}
	out->valid = true;
	out->dpAdaptiveSyncCapable = dpcdMsaTimingParIgnore;
	out->dpAdaptiveSyncSdpSupported = dpcdMsaTimingParIgnore && dpcdAdaptiveSyncSdp;
	// EDID 1.4 Feature Support byte 24 bit 0 indicates continuous frequency display.
	out->hasContinuousFreq = (edid[24] & 0x01u) != 0u;

	// 1. Base block 0xFD Display Range Limits (supports EDID 1.4 byte-4 +255 Hz offsets).
	uint32_t rangeMinHz = 0u;
	uint32_t rangeMaxHz = 0u;
	rdna4edidmodes::Limits lim {};
	(void)rdna4edidmodes::parseBaseBlock(edid, nullptr, 0u, &lim);
	if (lim.valid) {
		const uint32_t mn = lim.minRefreshMilliHz / 1000u;
		const uint32_t mx = lim.maxRefreshMilliHz / 1000u;
		if (vrrRangeSane(mn, mx)) {
			rangeMinHz = mn;
			rangeMaxHz = mx;
		}
	}

	// 2. Scan all valid CTA-861 extension blocks for AMD FreeSync VSDB and HDMI Forum VSDB.
	uint32_t amdMinHz = 0u, amdMaxHz = 0u;
	uint32_t hfMinHz = 0u, hfMaxHz = 0u;
	size_t blockIndices[rdna4edidmodes::MaxBlocks] {};
	const size_t validBlocks = rdna4edidmodes::readExtensions(edid, len, blockIndices);

	for (size_t b = 1u; b < validBlocks; ++b) {
		const uint8_t *ext = edid + blockIndices[b] * rdna4edidmodes::BlockSize;
		if (ext[0] != 0x02u) continue; // CTA-861 extension only
		const size_t dtdStart = ext[2];
		if (dtdStart <= 4u || dtdStart > rdna4edidmodes::BlockSize - 1u) continue;
		size_t pos = 4u;
		while (pos < dtdStart) {
			const uint8_t hdr = ext[pos];
			const uint8_t tag = (hdr >> 5) & 0x07u;
			const size_t dbLen = hdr & 0x1fu;
			if (pos + 1u + dbLen > dtdStart) break;
			if (tag == 3u && dbLen >= 3u) { // Vendor-Specific Data Block
				const uint8_t *d = ext + pos + 1u;
				// AMD FreeSync VSDB: IEEE OUI 0x00001A (little-endian: 0x1A, 0x00, 0x00).
				if (d[0] == 0x1au && d[1] == 0x00u && d[2] == 0x00u && dbLen >= 7u) {
					const uint8_t ver = d[3];
					const uint8_t flags = d[4];
					const uint32_t mn = d[5];
					const uint32_t mx = d[6];
					if (ver >= 1u && vrrRangeSane(mn, mx)) {
						out->hasAmdVsdb = true;
						out->amdVsdbVersion = ver;
						out->amdVsdbFlags = flags;
						amdMinHz = mn;
						amdMaxHz = mx;
					}
				}
				// HDMI Forum VSDB (HDMI 2.1 VRR): IEEE OUI 0xC45DD8 (little-endian: 0xD8, 0x5D, 0xC4).
				if (d[0] == 0xd8u && d[1] == 0x5du && d[2] == 0xc4u && dbLen >= 10u) {
					const uint32_t vrrMin = d[8] & 0x3fu;
					const uint32_t vrrMax = ((static_cast<uint32_t>(d[8] & 0xc0u)) << 2) | d[9];
					if (vrrMin > 0u && vrrRangeSane(vrrMin, vrrMax)) {
						out->hasHdmiForumVrr = true;
						hfMinHz = vrrMin;
						hfMaxHz = vrrMax;
					}
				}
			} else if (tag == 7u && dbLen >= 10u && ext[pos + 1u] == 0x79u) {
				// CTA-861-H HDMI Forum Sink Capability Data Block (HF-SCDB, ext 0x79) VRR range.
				// Extended tag and 2 reserved bytes take the place of the VSDB's OUI, so the fields
				// sit at the same offsets as above.
				const uint8_t *d = ext + pos + 1u;
				const uint32_t vrrMin = d[8] & 0x3fu;
				const uint32_t vrrMax = ((static_cast<uint32_t>(d[8] & 0xc0u)) << 2) | d[9];
				if (vrrMin > 0u && vrrRangeSane(vrrMin, vrrMax)) {
					out->hasHdmiForumVrr = true;
					hfMinHz = vrrMin;
					hfMaxHz = vrrMax;
				}
			}
			pos += 1u + dbLen;
		}
	}

	// Prioritize explicit VRR VSDBs over generic EDID 0xFD range limits.
	// On DisplayPort, fail closed unless the sink advertises DPCD 0x0007[6] (MSA_TIMING_PAR_IGNORE_EN).
	if (!isDpOutput || out->dpAdaptiveSyncCapable) {
		if (out->hasAmdVsdb) {
			out->supported = true;
			out->source = VrrSource::AmdFreeSyncVsdb;
			out->vMinHz = amdMinHz;
			out->vMaxHz = amdMaxHz;
		} else if (!isDpOutput && out->hasHdmiForumVrr) {
			out->supported = true;
			out->source = VrrSource::HdmiForumVsdb;
			out->vMinHz = hfMinHz;
			out->vMaxHz = hfMaxHz;
		} else if (rangeMinHz > 0u && rangeMaxHz > 0u &&
		           (out->dpAdaptiveSyncCapable || (!isDpOutput && out->hasContinuousFreq))) {
			out->supported = true;
			out->source = VrrSource::EdidRangeLimits;
			out->vMinHz = rangeMinHz;
			out->vMaxHz = rangeMaxHz;
		}
	}

	return true;
}

// Compute generic OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX bounds for any active display timing
// and monitor VRR range.
inline VrrTimingBounds computeVrrTimingBounds(const rdna4edidmodes::DetailedTiming &timing,
                                              const VrrCaps &caps) {
	VrrTimingBounds out {};
	if (!caps.valid || !caps.supported || !vrrRangeSane(caps.vMinHz, caps.vMaxHz)) return out;
	if (timing.interlaced || timing.pixelClockHz == 0ULL) return out;
	const uint64_t hTotal = timing.hTotal();
	const uint64_t vTotal = timing.vTotal();
	if (hTotal == 0ULL || vTotal < 2ULL || vTotal > kOtgVTotalMaxLines) return out;

	const uint32_t nomMilliHz = timing.refreshMilliHz();
	const uint32_t nomHz = (nomMilliHz + 500u) / 1000u;
	if (nomHz <= caps.vMinHz) return out;

	// Never exceed active mode's nominal refresh rate (vTotalMin must stay >= nominalVTotal).
	const uint32_t effMinHz = caps.vMinHz;
	const uint32_t effMaxHz = (caps.vMaxHz < nomHz) ? caps.vMaxHz : nomHz;
	if (!vrrRangeSane(effMinHz, effMaxHz)) return out;

	// vTotal = pixelClockHz / (hTotal * refreshHz).
	// For vTotalMin (fastest frame), round up and clamp >= nominal vTotal so active blanking never shrinks.
	const uint64_t denomMax = hTotal * static_cast<uint64_t>(effMaxHz);
	uint64_t vTotalMin64 = (timing.pixelClockHz + denomMax - 1ULL) / denomMax;
	if (vTotalMin64 < vTotal) vTotalMin64 = vTotal;
	if (vTotalMin64 > kOtgVTotalMaxLines) return out;

	// For vTotalMax (slowest frame), round down so we stay within monitor's minimum refresh rate,
	// and clamp to DCN 4.01 15-bit hardware ceiling (kOtgVTotalMaxLines = 32768 -> reg 0x7FFF).
	const uint64_t denomMin = hTotal * static_cast<uint64_t>(effMinHz);
	uint64_t vTotalMax64 = timing.pixelClockHz / denomMin;
	if (vTotalMax64 > kOtgVTotalMaxLines) vTotalMax64 = kOtgVTotalMaxLines;
	if (vTotalMax64 <= vTotalMin64) return out;

	auto milliHzForVTotal = [&](uint64_t vt) -> uint32_t {
		const uint64_t d = hTotal * vt;
		if (d == 0ULL) return 0u;
		const uint64_t q = timing.pixelClockHz / d;
		const uint64_t r = timing.pixelClockHz % d;
		return static_cast<uint32_t>(q * 1000ULL + ((r * 1000ULL + d / 2ULL) / d));
	};

	out.valid = true;
	out.nominalRefreshMilliHz = nomMilliHz;
	out.effectiveMinHz = effMinHz;
	out.effectiveMaxHz = effMaxHz;
	out.nominalVTotal = static_cast<uint32_t>(vTotal);
	out.vTotalMin = static_cast<uint32_t>(vTotalMin64);
	out.vTotalMax = static_cast<uint32_t>(vTotalMax64);
	out.vTotalMinReg = (out.vTotalMin - 1u) & kOtgVTotalRegMask;
	out.vTotalMaxReg = (out.vTotalMax - 1u) & kOtgVTotalRegMask;
	out.achievedMinMilliHz = milliHzForVTotal(vTotalMax64);
	out.achievedMaxMilliHz = milliHzForVTotal(vTotalMin64);
	out.lfcEligible = (effMaxHz >= effMinHz * 2u);
	if (rdna4edidmodes::matchCtaVic(timing) == 0u) {
		out.baseVFront = timing.vSyncOffset;
		out.baseRefreshHz = nomHz;
	}
	return out;
}

// Extra vertical blanking lines available for VRR / Adaptive-Sync extension on a timing.
inline uint32_t vrrVBlankExtensionLines(const rdna4edidmodes::DetailedTiming &timing,
                                        const VrrCaps &caps) {
	const VrrTimingBounds b = computeVrrTimingBounds(timing, caps);
	if (!b.valid || b.vTotalMax <= b.nominalVTotal) return 0u;
	return b.vTotalMax - b.nominalVTotal;
}

// IOGraphics kIOFBVariableRefreshRate ('vrr?') get/set attribute validation.
// Query succeeds iff gateEnabled && caps.supported; disabling (0) always succeeds for cleanup,
// while enabling (1) requires gateEnabled && caps.supported.
inline bool vrrAttributeGet(bool gateEnabled, const VrrCaps &caps,
                            bool osEnabled, bool active, uint64_t *valOut) {
	if (!gateEnabled || !caps.valid || !caps.supported) return false;
	if (valOut) *valOut = (osEnabled || active) ? 1ull : 0ull;
	return true;
}

inline bool vrrAttributeSetAllowed(bool gateEnabled, const VrrCaps &caps,
                                   uint64_t val, bool *nextOsEnabledOut = nullptr) {
	if (val > 1ull) return false;
	const bool want = (val != 0ull);
	if (want && (!gateEnabled || !caps.valid || !caps.supported)) return false;
	if (nextOsEnabledOut) *nextOsEnabledOut = want;
	return true;
}

// Pack 36-byte VESA DP 2.0 Adaptive-Sync SDP rev 2 (VPG slot 5, gated on DPCD 0x2214[0]).
// Matches VESA DP 2.0 Table 2-126 / AMD DC mod_build_adaptive_sync_infopacket_v2:
//   HB0=0x00, HB1=0x22 (DP_SDP_ADAPTIVE_SYNC), HB2=0x02 (rev 2), HB3=0x09 (length code 9)
//   DB0=operation mode (0x01=AVT, 0x00=FAVT),
//   DB1=vTotalMin LSB, DB2=vTotalMin MSB, DB3..DB6=0 (no duration inc/dec).
inline void packDpAdaptiveSyncSdp(const VrrTimingBounds &bounds, bool enabled, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	out[0] = 0x00u; // HB0: SDP ID
	out[1] = 0x22u; // HB1: DP_SDP_ADAPTIVE_SYNC
	out[2] = 0x02u; // HB2: Adaptive-Sync SDP revision 2 (AS_SDP_VER_2)
	out[3] = 0x09u; // HB3: VESA DP 2.0 AS-SDP length field (AS_DP_SDP_LENGTH = 9)
	const uint32_t vmin = bounds.valid ? bounds.vTotalMin : 0u;
	out[4] = enabled ? 0x01u : 0x00u;                   // DB0: 0x01 = AVT, 0x00 = FAVT
	out[5] = static_cast<uint8_t>(vmin & 0xffu);        // DB1: Target/Min vTotal LSB
	out[6] = static_cast<uint8_t>((vmin >> 8) & 0xffu); // DB2: Target/Min vTotal MSB
}

// Pack 36-byte DP AMD FreeSync SPD InfoFrame SDP (VPG slot 2, SDP 1.2 v1).
// Matches AMD DC freesync.c v1 packet layout:
//   HB0=0x00, HB1=0x83 (SPD InfoFrame), HB2=0x1B (27 payload bytes), HB3=0x04 (SDP 1.2 v1)
//   DB0=2's-complement checksum over HB0..HB3 + DB1..DB27,
//   DB1..DB3=AMD IEEE OUI 0x00001A (1A, 00, 00), DB4..DB5=0,
//   DB6=flags (bit0=supported, bit1=enabled, bit2=active), DB7=minHz, DB8=maxHz.
inline void packFreeSyncSpdSdp(const VrrTimingBounds &bounds, bool supported, bool enabled,
                               bool active, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	const uint8_t flags = (supported ? 0x01u : 0x00u) |
	                      (enabled   ? 0x02u : 0x00u) |
	                      (active    ? 0x04u : 0x00u);
	const uint8_t minHz = bounds.valid
	    ? static_cast<uint8_t>((bounds.effectiveMinHz > 255u) ? 255u : bounds.effectiveMinHz)
	    : 0u;
	const uint8_t maxHz = bounds.valid
	    ? static_cast<uint8_t>((bounds.effectiveMaxHz > 255u) ? 255u : bounds.effectiveMaxHz)
	    : 0u;

	out[0]  = 0x00u; // HB0: SDP ID
	out[1]  = 0x83u; // HB1: SPD InfoFrame SDP (0x80 | 0x03)
	out[2]  = 0x1bu; // HB2: Payload size (27 bytes)
	out[3]  = 0x04u; // HB3: SDP 1.2 / InfoFrame version 1 (0x01 << 2)
	// out[4] = DB0 checksum (computed below)
	out[5]  = 0x1au; // DB1: AMD IEEE OUI LSB
	out[6]  = 0x00u; // DB2: AMD IEEE OUI mid
	out[7]  = 0x00u; // DB3: AMD IEEE OUI MSB
	out[8]  = 0x00u; // DB4: Reserved
	out[9]  = 0x00u; // DB5: Reserved
	out[10] = flags; // DB6: FreeSync supported / enabled / active
	out[11] = minHz; // DB7: Minimum refresh rate (Hz)
	out[12] = maxHz; // DB8: Maximum refresh rate (Hz)

	uint32_t sum = 0u;
	for (size_t i = 0u; i < 4u; ++i) sum += out[i];
	for (size_t i = 5u; i < 32u; ++i) sum += out[i];
	out[4] = static_cast<uint8_t>((256u - (sum & 0xffu)) & 0xffu);
}

inline void packHdmiFreeSyncSpd(const VrrTimingBounds &bounds, bool supported, bool enabled,
                                bool active, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	const uint8_t flags = (supported ? 0x01u : 0x00u) |
	                      (enabled   ? 0x02u : 0x00u) |
	                      (active    ? 0x04u : 0x00u);
	const uint8_t minHz = bounds.valid
	    ? static_cast<uint8_t>((bounds.effectiveMinHz > 255u) ? 255u : bounds.effectiveMinHz)
	    : 0u;
	const uint8_t maxHz = bounds.valid
	    ? static_cast<uint8_t>((bounds.effectiveMaxHz > 255u) ? 255u : bounds.effectiveMaxHz)
	    : 0u;

	// HDMI Generic Packet format for VPG SRAM (HB0..HB2 + padding byte, then PB0=checksum + PB1..PB9).
	out[0] = 0x83u; // HB0: SPD InfoFrame type
	out[1] = 0x01u; // HB1: Version 1
	out[2] = 0x09u; // HB2: Length = 9
	out[3] = 0x00u; // HB3: reserved in VPG dword0
	// DB0 (out[4]) = checksum; DB1..DB3 = AMD OUI; DB6 = flags; DB7 = minHz; DB8 = maxHz.
	out[5]  = 0x1au;
	out[6]  = 0x00u;
	out[7]  = 0x00u;
	out[8]  = 0x00u;
	out[9]  = 0x00u;
	out[10] = flags;
	out[11] = minHz;
	out[12] = maxHz;

	uint32_t sum = out[0] + out[1] + out[2];
	for (size_t i = 5u; i <= 12u; ++i) sum += out[i];
	out[4] = static_cast<uint8_t>((256u - (sum & 0xffu)) & 0xffu);
}

// Verify live OTG_V_TOTAL register matches expected active timing before arming VRR.
// Fails closed if OTG is unreachable or running a different boot/firmware mode.
inline bool liveOtgVTotalMatches(const rdna4modeset::Hw &hw, uint32_t otg, uint32_t expectedVTotal) {
	if (!hw.rdSeg || otg >= kMaxOtgInstances ||
	    expectedVTotal < 2u || expectedVTotal > kOtgVTotalMaxLines) {
		return false;
	}
	const uint32_t raw = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotal + otg * kSeg2OtgStride);
	if (raw == 0xffffffffu) return false;
	const uint32_t liveVTotal = (raw & kOtgVTotalRegMask) + 1u;
	return liveVTotal == expectedVTotal;
}

// Read-modify-write DPCD 0x0107 (DOWNSPREAD_CTRL) bit 7 (IGNORE_MSA_TIMING_PARAM),
// preserving bits [6:0] (such as SPREAD_AMP). Returns prior byte in *prevOut if non-null.
inline bool setDpcdIgnoreMsaTimingParam(const rdna4modeset::Hw &hw,
                                        const rdna4aux::ActiveOutput &out,
                                        bool enable,
                                        uint8_t *prevOut = nullptr) {
	if (!out.found || !out.isDp || !out.auxValid || !hw.auxIo.read || !hw.auxIo.write) {
		return false;
	}
	uint8_t cur = 0u;
	if (!rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, kDpcdDownspreadCtrl, &cur, 1u)) {
		return false;
	}
	if (prevOut) *prevOut = cur;
	const uint8_t next = enable
	    ? static_cast<uint8_t>(cur | kDpcdIgnoreMsaTimingParam)
	    : static_cast<uint8_t>(cur & static_cast<uint8_t>(~kDpcdIgnoreMsaTimingParam));
	if (next == cur) return true;
	return rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdDownspreadCtrl, &next, 1u);
}

// Acquire OTG_MASTER_UPDATE_LOCK and poll UPDATE_LOCK_STATUS (bit 8).
// When requireAck is true, unlocks and returns false on timeout (fail-closed for enable).
inline bool otgMasterLock(const rdna4modeset::Hw &hw, uint32_t otg, bool requireAck, uint32_t maxPolls) {
	if (!hw.rdSeg || !hw.wrSeg || otg >= kMaxOtgInstances) return false;
	const uint32_t reg = kSeg2Otg0MasterLock + otg * kSeg2OtgStride;
	if (!hw.wrSeg(hw.cookie, 2u, reg, 1u)) return false;
	bool acked = false;
	const uint32_t stepUs = requireAck ? 10u : 1u;
	for (uint32_t i = 0u; i < maxPolls; ++i) {
		const uint32_t st = hw.rdSeg(hw.cookie, 2u, reg);
		if (st == 0xffffffffu) break;
		if ((st & kOtgMasterLockStatusMask) == kOtgMasterLockStatusMask) {
			acked = true;
			break;
		}
		if (hw.delayUs) hw.delayUs(hw.cookie, stepUs);
	}
	if (requireAck && !acked) {
		(void)hw.wrSeg(hw.cookie, 2u, reg, 0u);
		return false;
	}
	return true;
}

// Safely update OTG_V_TOTAL_MIN and OTG_V_TOTAL_MAX to the same ACTIVE_FIXED target
// under OTG_MASTER_UPDATE_LOCK while maintaining MIN <= MAX at every register write:
//   - Increasing (targetReg >= prevReg): write MAX first, then MIN.
//   - Decreasing (targetReg <  prevReg): write MIN first, then MAX.
inline bool updateVrrFixedTargetVTotal(const rdna4modeset::Hw &hw, uint32_t otg,
                                       uint32_t prevReg, uint32_t targetReg) {
	if (!hw.rdSeg || !hw.wrSeg || otg >= kMaxOtgInstances) return false;
	const uint32_t ob = otg * kSeg2OtgStride;
	const uint32_t tgt = targetReg & kOtgVTotalRegMask;
	const uint32_t prev = prevReg & kOtgVTotalRegMask;
	if (tgt == 0u) return false;

	if (!otgMasterLock(hw, otg, /*requireAck=*/false, /*maxPolls=*/10u)) return false;

	bool ok = true;
	if (tgt >= prev) {
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, tgt) && ok;
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, tgt) && ok;
	} else {
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, tgt) && ok;
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, tgt) && ok;
	}
	ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u) && ok;
	return ok;
}

// Video Timing Extended Metadata packet (HDMI 2.1a 10.10.2): the only way an HDMI Forum VRR sink
// learns that the frame rate varies. Same content as mod_build_infopacket_vtem().
inline void packHdmiVtem(const VrrTimingBounds &bounds, uint8_t out[36]) {
	if (!out) return;
	memset(out, 0, 36u);
	out[0] = 0x7fu;       // HB0: Extended Metadata Packet
	out[1] = 0xc0u;       // HB1: First | Last
	uint8_t *pb = out + 4u;
	pb[0] = 0x04u;        // VFR: data belongs to the video format
	pb[2] = 0x01u;        // Organization_ID: this specification
	pb[4] = 0x01u;        // Data_Set_Tag: VTEM
	pb[6] = 0x04u;        // Data_Set_Length
	pb[7] = 0x01u;        // MD0: VRR_EN, FVA factor 1
	pb[8] = static_cast<uint8_t>(bounds.baseVFront > 255u ? 255u : bounds.baseVFront);
	pb[9] = static_cast<uint8_t>((bounds.baseRefreshHz >> 8) & 0x03u);
	pb[10] = static_cast<uint8_t>(bounds.baseRefreshHz & 0xffu);
}

// An HDMI output whose OTG feeds the FRL stream encoder; its DIG packet registers are not clocked.
inline bool hdmiRunsFrl(const rdna4modeset::Hw &hw, const rdna4aux::ActiveOutput &out) {
	if (out.isDp) return false;
	if (out.isHpo) return true;
	const uint32_t ctrl = hw.rdSeg(hw.cookie, 2u, rdna4modeset::kSeg2Otg0Control + out.otg * kSeg2OtgStride);
	return ctrl != 0xffffffffu &&
	       ((ctrl & DCN41_OTG_OUT_MUX_MASK) >> DCN41_OTG_OUT_MUX_SHIFT) == DCN41_OTG_OUT_MUX_HPO;
}

struct VrrHwResult {
	bool ok;
	bool otgProgrammed;
	bool sdpUploaded;
	bool dpcdMsaIgnored;
	uint32_t otg;
	uint32_t dig;
};

// Program DCN 4.01 VRR hardware safely:
//   1. Validate sink capabilities (DP requires DPCD 0x0007[6] and live AUX).
//   2. Upload spec-exact VPG packets first (DP FreeSync SPD -> GSP2 only if AMD VSDB;
//      DP 2.0 Adaptive-Sync SDP -> GSP5 only if DPCD 0x2214[0]; HDMI SPD -> slot 4, VTEM -> slot 6;
//      on FRL both go to VPG4 instead).
//   3. On DP, RMW DPCD 0x0107[7] = 1 (IGNORE_MSA_TIMING_PARAM) BEFORE touching OTG DRR.
//   4. Under OTG_MASTER_UPDATE_LOCK, initialize ACTIVE_FIXED bounds (MAX = MIN = vTotalMinReg,
//      writing MAX strictly before MIN), configure OTG_GLOBAL_CONTROL2.MANUAL_FLOW_CONTROL_SEL,
//      OTG_TRIGA_CNTL (SOURCE_SELECT=22), and OTG_V_TOTAL_CONTROL (SET_V_TOTAL_MIN_MASK=TRIGA).
//   5. Enable secondary packet transmission (DP GSP2/GSP5 + CNTL1/CNTL5 line config; HDMI
//      CONTROL3 line=2 + CONTROL0 SEND|CONT). Roll back OTG and DPCD on any mid-sequence failure.
inline VrrHwResult configureVrrHardware(const rdna4modeset::Hw &hw,
                                        const rdna4aux::ActiveOutput &out,
                                        const VrrCaps &caps,
                                        const VrrTimingBounds &bounds,
                                        bool forceLockOnEvent = false) {
	VrrHwResult res {};
	if (!hw.rdSeg || !hw.wrSeg || !out.found || !caps.valid || !caps.supported || !bounds.valid ||
	    out.otg >= kMaxOtgInstances || out.dig >= kMaxDigInstances) {
		return res;
	}
	if (out.isDp && (!caps.dpAdaptiveSyncCapable || !out.auxValid || !hw.auxIo.read || !hw.auxIo.write)) {
		return res;
	}
	res.otg = out.otg;
	res.dig = out.dig;

	const uint32_t ob = out.otg * kSeg2OtgStride;
	const uint32_t db = out.dig * kSeg2DigStride;
	const bool sendDpFreeSync = out.isDp && caps.hasAmdVsdb;
	const bool sendDpAsSdp = out.isDp && caps.dpAdaptiveSyncSdpSupported;
	const bool frl = hdmiRunsFrl(hw, out);
	const bool sendVtem = !out.isDp && caps.hasHdmiForumVrr;
	const bool sendSpd = !out.isDp && (caps.hasAmdVsdb || !sendVtem);
	const struct dcn41_hdmi_frl_io frlIo { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };

	// 1. Upload VRR packets via VPG SRAM wake + conflict-checked write FIRST,
	// before modifying DPCD or any OTG timing registers.
	const rdna4uhbr::HpoHw hpoHw = rdna4modeset::makeHpoHw(hw);
	if (out.isDp && out.isHpo) {
		if (out.hpoStreamEnc >= kMaxDigInstances) return res;
		if ((sendDpFreeSync || sendDpAsSdp) && !rdna4uhbr::wakeHpoVpgSram(hpoHw, out.hpoStreamEnc)) {
			return res;
		}
		if (sendDpFreeSync) {
			uint8_t fsPkt[36] {};
			packFreeSyncSpdSdp(bounds, /*supported=*/true, /*enabled=*/true, /*active=*/true, fsPkt);
			if (!rdna4uhbr::uploadHpoVpgGenericPacket(hpoHw, out.hpoStreamEnc, kVpgSlotDpFreeSyncSpd,
			                                          fsPkt, fsPkt + 4u, true)) {
				return res;
			}
			res.sdpUploaded = true;
		}
		if (sendDpAsSdp) {
			uint8_t asPkt[36] {};
			packDpAdaptiveSyncSdp(bounds, /*enabled=*/true, asPkt);
			if (!rdna4uhbr::uploadHpoVpgGenericPacket(hpoHw, out.hpoStreamEnc, kVpgSlotDpAdaptiveSync,
			                                          asPkt, asPkt + 4u, true)) {
				return res;
			}
			res.sdpUploaded = true;
		}
	} else if (out.isDp) {
		if (sendDpFreeSync) {
			uint8_t fsPkt[36] {};
			packFreeSyncSpdSdp(bounds, /*supported=*/true, /*enabled=*/true, /*active=*/true, fsPkt);
			if (!rdna4modeset::uploadVpgGenericPacket(hw, out.dig, kVpgSlotDpFreeSyncSpd, fsPkt)) {
				return res;
			}
			res.sdpUploaded = true;
		}
		if (sendDpAsSdp) {
			uint8_t asPkt[36] {};
			packDpAdaptiveSyncSdp(bounds, /*enabled=*/true, asPkt);
			if (!rdna4modeset::uploadVpgGenericPacket(hw, out.dig, kVpgSlotDpAdaptiveSync, asPkt)) {
				return res;
			}
			res.sdpUploaded = true;
		}
	} else if (!frl) {
		if (sendSpd) {
			uint8_t hdmiFs[36] {};
			packHdmiFreeSyncSpd(bounds, /*supported=*/true, /*enabled=*/true, /*active=*/true, hdmiFs);
			if (!rdna4modeset::uploadVpgGenericPacket(hw, out.dig, kVpgSlotHdmiFreeSyncSpd, hdmiFs)) {
				return res;
			}
			res.sdpUploaded = true;
		}
		if (sendVtem) {
			uint8_t vtem[36] {};
			packHdmiVtem(bounds, vtem);
			if (!rdna4modeset::uploadVpgGenericPacket(hw, out.dig, kVpgSlotHdmiVtem, vtem)) return res;
			res.sdpUploaded = true;
		}
	}

	// 2. Snapshot prior OTG registers for rollback BEFORE touching DPCD or OTG.
	const uint32_t prevMin   = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob);
	const uint32_t prevMax   = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob);
	const uint32_t ctrlPrev  = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob);
	const uint32_t trigaPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0TrigaCntl + ob);
	const uint32_t glob2Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0GlobalCtrl2 + ob);
	if (prevMin == 0xffffffffu || prevMax == 0xffffffffu || ctrlPrev == 0xffffffffu ||
	    trigaPrev == 0xffffffffu || glob2Prev == 0xffffffffu) {
		return res;
	}

	// 3. On DP, enable sink IGNORE_MSA_TIMING_PARAM (DPCD 0x0107[7]) BEFORE touching OTG DRR.
	uint8_t prevDownspread = 0u;
	bool dpcdTouched = false;
	if (out.isDp) {
		if (!setDpcdIgnoreMsaTimingParam(hw, out, /*enable=*/true, &prevDownspread)) {
			return res;
		}
		dpcdTouched = ((prevDownspread & kDpcdIgnoreMsaTimingParam) == 0u);
		res.dpcdMsaIgnored = true;
	}

	auto rollbackAll = [&](bool lockAlreadyHeld) {
		if (!lockAlreadyHeld) {
			(void)otgMasterLock(hw, out.otg, /*requireAck=*/false, /*maxPolls=*/10u);
		}
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob, ctrlPrev);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, prevMax);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, prevMin);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0TrigaCntl + ob, trigaPrev);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0GlobalCtrl2 + ob, glob2Prev);
		(void)hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u);
		if (dpcdTouched) {
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd,
			                          kDpcdDownspreadCtrl, &prevDownspread, 1u);
		}
		res.dpcdMsaIgnored = false;
	};

	// 4. Program OTG DRR under OTG_MASTER_UPDATE_LOCK.
	// Initialize ACTIVE_FIXED (MAX = MIN = vTotalMinReg) so idle desktop keeps nominal refresh,
	// writing MAX strictly before MIN and enabling TRIGA mask bit 17 on DCN 4.0.1.
	if (!otgMasterLock(hw, out.otg, /*requireAck=*/true, /*maxPolls=*/500u)) {
		if (dpcdTouched) {
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd,
			                          kDpcdDownspreadCtrl, &prevDownspread, 1u);
		}
		res.dpcdMsaIgnored = false;
		return res;
	}

	const uint32_t glob2Next = (glob2Prev & ~kOtgGlobalCtrl2ManualFlowSelMask) |
	                           ((out.otg & 7u) << kOtgGlobalCtrl2ManualFlowSelShift);
	const uint32_t trigaNext = kOtgTrigaSourceManual |
	                           ((out.otg & 7u) << kOtgTrigaPipeShift) |
	                           kOtgTrigaRisingEdge |
	                           kOtgTrigaClear;
	const uint32_t ctrlNext  = (ctrlPrev & ~kOtgVrrCtrlManagedMask) |
	                           kOtgVTotalMinSel | kOtgVTotalMaxSel |
	                           kOtgSetVTotalMinMaskTrigA |
	                           (forceLockOnEvent ? kOtgForceLockOnEvent : 0u);

	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, bounds.vTotalMinReg) ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, bounds.vTotalMinReg) ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2Otg0GlobalCtrl2 + ob, glob2Next) ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2Otg0TrigaCntl + ob, trigaNext) ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob, ctrlNext)) {
		rollbackAll(/*lockAlreadyHeld=*/true);
		return res;
	}
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u)) {
		rollbackAll(/*lockAlreadyHeld=*/false);
		return res;
	}

	// 5. Enable VRR packet transmission in DP_SEC_CNTL (DIO), DP_SYM32_ENC GSP2/5 (HPO), or HDMI CONTROL3/CONTROL0.
	if (out.isDp && out.isHpo) {
		if (sendDpFreeSync && !rdna4uhbr::configureHpoGsp(hpoHw, out.hpoStreamEnc, kVpgSlotDpFreeSyncSpd, true)) {
			rollbackAll(/*lockAlreadyHeld=*/false);
			return res;
		}
		if (sendDpAsSdp && !rdna4uhbr::configureHpoGsp(hpoHw, out.hpoStreamEnc, kVpgSlotDpAdaptiveSync,
		                                               true, 0u, kDpSecGsp5LineNum, true)) {
			if (sendDpFreeSync) {
				(void)rdna4uhbr::configureHpoGsp(hpoHw, out.hpoStreamEnc, kVpgSlotDpFreeSyncSpd, false);
			}
			rollbackAll(/*lockAlreadyHeld=*/false);
			return res;
		}
	} else if (out.isDp) {
		uint32_t sec1Prev = 0u;
		uint32_t sec5Prev = 0u;
		bool wroteSec1 = false;
		bool wroteSec5 = false;
		auto rollbackDpSec = [&]() {
			if (wroteSec5) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl5 + db, sec5Prev);
			if (wroteSec1) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl1 + db, sec1Prev);
			rollbackAll(/*lockAlreadyHeld=*/false);
		};
		if (sendDpAsSdp) {
			sec1Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl1 + db);
			sec5Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl5 + db);
			if (sec1Prev == 0xffffffffu || sec5Prev == 0xffffffffu) {
				rollbackDpSec();
				return res;
			}
			if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl1 + db, sec1Prev | kDpSecCntl1Gsp5LineRef)) {
				rollbackDpSec();
				return res;
			}
			wroteSec1 = true;
			const uint32_t sec5Next = (sec5Prev & ~kDpSecCntl5Gsp5LineNumMask) | kDpSecGsp5LineNum;
			if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl5 + db, sec5Next)) {
				rollbackDpSec();
				return res;
			}
			wroteSec5 = true;
		}
		if (sendDpFreeSync || sendDpAsSdp) {
			const uint32_t secPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
			const uint32_t secNext = (secPrev & ~kDpSecVrrBitsMask) | kDpSecStreamEnable |
			                         (sendDpFreeSync ? kDpSecGsp2Enable : 0u) |
			                         (sendDpAsSdp ? kDpSecGsp5Enable : 0u);
			if (secPrev == 0xffffffffu ||
			    !hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db, secNext)) {
				rollbackDpSec();
				return res;
			}
		}
	} else if (frl) {
		// Upload and enable in one step: the VPG4 helper starts the slot it writes.
		uint8_t pkt[36] {};
		bool sent = true;
		if (sendVtem) {
			packHdmiVtem(bounds, pkt);
			sent = dcn41_hpo_hdmi_upload_vpg4_packet(&frlIo, kVpg4SlotVtem, pkt, kHdmiVrrPacketLine,
			                                         /*is_emp=*/true, true) == DCN41_FRL_OK;
		}
		if (sent && sendSpd) {
			packHdmiFreeSyncSpd(bounds, /*supported=*/true, /*enabled=*/true, /*active=*/true, pkt);
			sent = dcn41_hpo_hdmi_upload_vpg4_packet(&frlIo, kVpg4SlotFreeSyncSpd, pkt, kHdmiVrrPacketLine,
			                                         /*is_emp=*/false, true) == DCN41_FRL_OK;
		}
		if (!sent) {
			if (sendVtem) (void)dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpg4SlotVtem);
			if (sendSpd)  (void)dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpg4SlotFreeSyncSpd);
			rollbackAll(/*lockAlreadyHeld=*/false);
			return res;
		}
		res.sdpUploaded = true;
	} else {
		const uint32_t gen3Prev = sendSpd  ? hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl3 + db) : 0u;
		const uint32_t gen4Prev = sendVtem ? hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl4 + db) : 0u;
		const uint32_t gen0Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db);
		if ((sendSpd && gen3Prev == 0xffffffffu) ||
		    (sendVtem && gen4Prev == 0xffffffffu) ||
		    gen0Prev == 0xffffffffu) {
			rollbackAll(/*lockAlreadyHeld=*/false);
			return res;
		}
		bool wroteGen3 = false;
		bool wroteGen4 = false;
		auto rollbackHdmiGen = [&]() {
			if (wroteGen4) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl4 + db, gen4Prev);
			if (wroteGen3) (void)hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl3 + db, gen3Prev);
			rollbackAll(/*lockAlreadyHeld=*/false);
		};
		if (sendSpd) {
			const uint32_t gen3Next = (gen3Prev & ~kHdmiGeneric4LineMask) | kHdmiGeneric4LineNum;
			if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl3 + db, gen3Next)) {
				rollbackHdmiGen();
				return res;
			}
			wroteGen3 = true;
		}
		if (sendVtem) {
			const uint32_t gen4Next = (gen4Prev & ~kHdmiGeneric6LineMask) | kHdmiVrrPacketLine;
			if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl4 + db, gen4Next)) {
				rollbackHdmiGen();
				return res;
			}
			wroteGen4 = true;
		}
		const uint32_t gen0Next = gen0Prev |
		                          (sendSpd  ? kHdmiGeneric4Mask : 0u) |
		                          (sendVtem ? kHdmiGeneric6Mask : 0u);
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db, gen0Next)) {
			rollbackHdmiGen();
			return res;
		}
	}

	res.otgProgrammed = true;
	res.ok = true;
	return res;
}

// Cleanly disable VRR on modeset, DPMS off, sleep, or driver stop:
//   1. Under OTG_MASTER_UPDATE_LOCK, clear OTG_V_TOTAL_CONTROL DRR bits, restore fixed
//      OTG_V_TOTAL_MAX / OTG_V_TOTAL_MIN = nominal VTotal - 1 (MAX before MIN), and clear TRIGA.
//   2. Disable VRR packet transmission without disturbing DSC PPS, HDR10, or Audio packets.
//   3. On DP, strictly AFTER OTG DRR disable, clear DPCD 0x0107[7] (IGNORE_MSA_TIMING_PARAM).
inline bool disableVrrHardware(const rdna4modeset::Hw &hw,
                               const rdna4aux::ActiveOutput &out,
                               uint32_t nominalVTotal) {
	if (!hw.rdSeg || !hw.wrSeg || !out.found ||
	    out.otg >= kMaxOtgInstances || out.dig >= kMaxDigInstances) {
		return false;
	}
	const uint32_t ob = out.otg * kSeg2OtgStride;
	const uint32_t db = out.dig * kSeg2DigStride;
	bool ok = true;

	// Determine safe fixed vTotal (fall back to live OTG_V_TOTAL register if nominalVTotal == 0).
	uint32_t fixedReg = 0u;
	if (nominalVTotal >= 2u && nominalVTotal <= kOtgVTotalMaxLines) {
		fixedReg = (nominalVTotal - 1u) & kOtgVTotalRegMask;
	} else {
		const uint32_t curVt = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotal + ob);
		if (curVt != 0xffffffffu) fixedReg = curVt & kOtgVTotalRegMask;
	}

	// 1. Disable OTG DRR under best-effort OTG_MASTER_UPDATE_LOCK, writing MAX before MIN.
	const bool locked = otgMasterLock(hw, out.otg, /*requireAck=*/false, /*maxPolls=*/10u);
	const uint32_t ctrlPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob);
	if (ctrlPrev != 0xffffffffu) {
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalControl + ob,
		              ctrlPrev & ~kOtgVrrCtrlManagedMask) && ok;
	}
	if (fixedReg > 0u) {
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMax + ob, fixedReg) && ok;
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0VTotalMin + ob, fixedReg) && ok;
	}
	ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0TrigaCntl + ob, 0u) && ok;
	if (locked) {
		ok = hw.wrSeg(hw.cookie, 2u, kSeg2Otg0MasterLock + ob, 0u) && ok;
	}

	// 2. Disable VRR packet transmission without touching DP_SEC_STREAM_ENABLE / HDR / Audio / DSC.
	if (out.isDp && out.isHpo) {
		if (out.hpoStreamEnc < kMaxDigInstances) {
			const rdna4uhbr::HpoHw hpoHw = rdna4modeset::makeHpoHw(hw);
			ok = rdna4uhbr::configureHpoGsp(hpoHw, out.hpoStreamEnc, kVpgSlotDpFreeSyncSpd, false) && ok;
			ok = rdna4uhbr::configureHpoGsp(hpoHw, out.hpoStreamEnc, kVpgSlotDpAdaptiveSync, false) && ok;
		}
		if (out.auxValid && hw.auxIo.read && hw.auxIo.write) {
			ok = setDpcdIgnoreMsaTimingParam(hw, out, /*enable=*/false) && ok;
		}
	} else if (out.isDp) {
		const uint32_t secPrev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db);
		if (secPrev != 0xffffffffu) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl + db, secPrev & ~kDpSecVrrBitsMask) && ok;
		}
		const uint32_t sec1Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl1 + db);
		if (sec1Prev != 0xffffffffu && (sec1Prev & kDpSecCntl1Gsp5LineRef) != 0u) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl1 + db,
			              sec1Prev & ~kDpSecCntl1Gsp5LineRef) && ok;
		}
		const uint32_t sec5Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dp0SecCntl5 + db);
		if (sec5Prev != 0xffffffffu && (sec5Prev & kDpSecCntl5Gsp5LineNumMask) != 0u) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dp0SecCntl5 + db,
			              sec5Prev & ~kDpSecCntl5Gsp5LineNumMask) && ok;
		}
		// 3. Strictly AFTER OTG DRR disable, clear sink IGNORE_MSA_TIMING_PARAM (DPCD 0x0107[7]).
		if (out.auxValid && hw.auxIo.read && hw.auxIo.write) {
			ok = setDpcdIgnoreMsaTimingParam(hw, out, /*enable=*/false) && ok;
		}
	} else if (hdmiRunsFrl(hw, out)) {
		const struct dcn41_hdmi_frl_io frlIo { hw.cookie, hw.rdSeg, hw.wrSeg, hw.delayUs };
		ok = dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpg4SlotVtem) == DCN41_FRL_OK && ok;
		ok = dcn41_hpo_hdmi_disable_vpg4_slot(&frlIo, kVpg4SlotFreeSyncSpd) == DCN41_FRL_OK && ok;
	} else {
		const uint32_t gen0Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db);
		if (gen0Prev != 0xffffffffu) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl0 + db,
			              gen0Prev & ~(kHdmiGeneric4Mask | kHdmiGeneric6Mask)) && ok;
		}
		const uint32_t gen3Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl3 + db);
		if (gen3Prev != 0xffffffffu) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl3 + db,
			              gen3Prev & ~kHdmiGeneric4LineMask) && ok;
		}
		const uint32_t gen4Prev = hw.rdSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl4 + db);
		if (gen4Prev != 0xffffffffu) {
			ok = hw.wrSeg(hw.cookie, 2u, kSeg2Dig0HdmiGenPktCtrl4 + db,
			              gen4Prev & ~kHdmiGeneric6LineMask) && ok;
		}
	}
	return ok;
}

}  // namespace rdna4vrr
