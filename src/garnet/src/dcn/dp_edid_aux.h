// dp_edid_aux.h — DCN 4.1 active-output detector (DIO + HPO DP), spec-compliant
// DP AUX I2C-over-AUX E-DDC reader (blocks 0..7 with 0x30 segment pointer & HF-EEODB),
// and DPCD capability reader (DP 1.4 / DSC 1.2a / DP 2.0-2.1 UHBR / LTTPR).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "edid_modes_pure.h"

namespace rdna4aux {

// DCN 4.1 DMU segment 2 (BASE_IDX 2, typically 0x34c0) relative dword offsets.
constexpr uint32_t kDefaultDmuSeg2Base = 0x34c0u;
constexpr uint32_t kDcnVmFbLocationBase = 0x0475u;
constexpr uint32_t kHubpReq0PriAddrLo  = 0x060au; // stride 0xdc
constexpr uint32_t kHubpReq0PriAddrHi  = 0x060bu;
constexpr uint32_t kHubpStride         = 0x00dcu;
constexpr uint32_t kOptcDataSrcSel0    = 0x1acbu; // stride 0x10
constexpr uint32_t kOdmStride          = 0x0010u;
constexpr uint32_t kOtgControl0        = 0x1b43u; // stride 0x80
constexpr uint32_t kOtgStride          = 0x0080u;
constexpr uint64_t kNoConsoleVramOff   = ~0ULL;
constexpr uint32_t kDigFeCntl0         = 0x2093u; // stride 0x124
constexpr uint32_t kDigFeEnCntl0       = 0x2095u;
constexpr uint32_t kDigBeClkCntl0      = 0x20bbu;
constexpr uint32_t kDigBeCntl0         = 0x20bcu;
constexpr uint32_t kDigBeEnCntl0       = 0x20bdu;
constexpr uint32_t kDigStreamMapper0   = 0x1f0du; // + dig
constexpr uint32_t kDigStride          = 0x0124u;
constexpr uint32_t kAuxBase0           = 0x16b2u; // stride 0x1c; regs 0..6
constexpr uint32_t kAuxStride          = 0x001cu;
constexpr uint32_t kHpdStatus0         = 0x175au; // stride 0x8
constexpr uint32_t kHpdStride          = 0x0008u;

// DCN 4.1 HPO DP (128b/132b) detection registers (verified against DCN 4.1.0 register map).
constexpr uint32_t kHpoSeg1DpstreamclkCntl    = 0x004au; // DMU seg 1: [i*4 +: 3]=SRC_SEL, [i*4+3]=EN
constexpr uint32_t kHpoSeg1Symclk32SeCntl     = 0x0065u; // DMU seg 1: [i*4 +: 3]=SRC_SEL, [i*4+3]=EN
constexpr uint32_t kSeg1Symclk32LeCntl        = 0x0066u; // DMU seg 1: [i*4 +: 3]=SRC_SEL, [i*4+3]=EN
constexpr uint32_t kSeg2HdmiStreamClkCntl     = 0x0059u; // DMU seg 2: SRC_SEL[2:0], EN[3]
constexpr uint32_t kSeg3DpStreamMapper0       = 0x0e56u; // DMU seg 3 (+ se 0..5)
constexpr uint32_t kHpoStride                 = 0x00d4u; // DMU seg 2 HPO inst 0..3
constexpr uint32_t kHpoStreamEnc0ClkCntl      = 0x3623u; // seg 2 + inst * 0xd4: EN[0], ON_DISP[4], ON_SOC[8], ON_DPSTREAM[12], ON_SYMCLK32[16]
constexpr uint32_t kHpoStreamEnc0InputMux     = 0x3624u; // seg 2 + inst * 0xd4
constexpr uint32_t kHpoSym32Enc0Control       = 0x365du; // seg 2 + inst * 0xd4
constexpr uint32_t kHpoSym32Enc0VidStreamCtl  = 0x3685u; // seg 2 + inst * 0xd4
constexpr uint32_t kHpoLinkEnc0ClkCntl        = 0x369fu; // seg 2 + inst * 0xd4: EN[0], ON_SYMCLK32[4]
constexpr uint32_t kHpoDphySym320Control      = 0x36b4u; // seg 2 + inst * 0xd4
constexpr uint32_t kHpoDphySym320SatVc0       = 0x36bfu; // seg 2 + inst * 0xd4 (+ vc 0..3)
constexpr uint32_t kRdpcstx0ClockCntl        = 0x2931u; // seg 2 + phy * 0xd8
constexpr uint32_t kRdpcstxStride            = 0x00d8u;

constexpr uint32_t kAuxRegControl = 0u;
constexpr uint32_t kAuxRegSwCntl  = 1u;
constexpr uint32_t kAuxRegArb     = 2u;
constexpr uint32_t kAuxRegIntAck  = 3u;
constexpr uint32_t kAuxRegSwStat  = 4u;
constexpr uint32_t kAuxRegSwData  = 6u;

// DP 2.0/2.1 UHBR DPCD link rate codes (0x0100) and capability bits (0x2215 / 0xF0007).
constexpr uint8_t kDpLinkRateUhbr10   = 0x01u;
constexpr uint8_t kDpLinkRateUhbr20   = 0x02u;
constexpr uint8_t kDpLinkRateUhbr13_5 = 0x04u;
constexpr uint8_t kUhbrRateBit10      = 0x01u;
constexpr uint8_t kUhbrRateBit20      = 0x02u;
constexpr uint8_t kUhbrRateBit13_5    = 0x04u;

enum Status : uint32_t {
	kOk = 0u,
	kInvalid,
	kBusy,
	kDisconnected,
	kTimeout,
	kIoError,
	kNack,
	kDefer,
	kChecksum,
	kNotDp,
	kNoActiveOutput,
};

struct Io {
	void *cookie;
	uint32_t (*read)(void *cookie, uint32_t seg2Offset);
	bool (*write)(void *cookie, uint32_t seg2Offset, uint32_t value);
	uint64_t (*nowUs)(void *cookie);
	void (*delayUs)(void *cookie, uint32_t us);
	// Optional multi-segment reader (seg 1/2/3) for HPO stream mapper & DCCG clock detection.
	uint32_t (*readSeg)(void *cookie, uint32_t segIdx, uint32_t offset) = nullptr;
};

struct ActiveOutput {
	bool found;
	bool isDp;
	uint32_t otg;
	uint32_t dig;
	uint32_t link;
	uint32_t digMode;
	uint32_t hpd;
	uint32_t aux;
	bool auxValid;
	bool isHpo;
	uint32_t outMux;
	uint32_t hpoStreamEnc;
	uint32_t hpoLinkEnc;
};

struct DpcdCaps {
	bool valid;
	uint8_t dpcdRev;            // 0x0000: 0x12=1.2, 0x14=1.4
	uint8_t maxLinkRate;        // 0x0001: 0x0a=HBR, 0x14=HBR2, 0x1e=HBR3
	uint8_t maxLaneCount;       // 0x0002 & 0x1f
	bool tps3Supported;         // 0x0002 bit 6
	bool enhancedFraming;       // 0x0002 bit 7
	uint8_t maxDownspread;      // 0x0003
	bool tps4Supported;         // 0x0003 bit 7
	uint8_t codingCap;          // 0x0006 (bit 1 = 128b/132b)
	bool msaTimingParIgnore;    // 0x0007 bit 6 (DP Adaptive-Sync / MSA timing ignore)
	uint8_t trainingAuxRdInt;   // 0x000e & 0x7f
	uint8_t extCapPresent;      // 0x000e bit 7
	uint8_t fecCap;             // 0x0090 (bit 0 = FEC_CAPABLE)
	uint8_t curLinkBwSet;       // 0x0100
	uint8_t curLaneCountSet;    // 0x0101 & 0x1f
	uint8_t curCodingSet;       // 0x0108
	uint8_t curDscEnable;       // 0x0160
	uint8_t laneStatus[6];      // 0x0202..0x0207
	bool dscSupported;          // 0x0060 bit 0
	uint8_t dscRev;             // 0x0061
	uint8_t dscRcBufBlkSize;    // 0x0062
	uint8_t dscRcBufSize;       // 0x0063
	uint8_t dscSliceCap1;       // 0x0064
	uint8_t dscLineBufDepth;    // 0x0065
	uint8_t dscBlockPred;       // 0x0066
	uint8_t dscColorFormatCap;  // 0x0069
	uint8_t dscColorDepthCap;   // 0x006a
	uint8_t dscPeakThroughput0; // 0x006b
	uint8_t dscMaxSliceWidth;   // 0x006c
	uint8_t dscSliceCap2;       // 0x006d
	uint8_t dscMinBppInc;       // 0x006f
	bool uhbrValid;
	uint8_t uhbrRates;          // 0x2215: bit0=UHBR10, bit1=UHBR20, bit2=UHBR13.5
	uint8_t dprxFeature;        // 0x2210: bit3=VSC_SDP_EXTENSION_FOR_COLORIMETRY_SUPPORTED
	bool adaptiveSyncSdpSupported; // 0x2214: bit0=ADAPTIVE_SYNC_SDP_SUPPORTED (DP 2.0)
	uint8_t extMaxLinkRate;     // 0x2201
	uint8_t extMaxLaneCount;    // 0x2202 & 0x1f
	uint8_t extDpcdRev;         // 0x2200
	uint8_t extMaxLaneCountRaw; // 0x2202 raw (for stuck-high 0xFF validation)
	uint8_t uhbrAuxRdInt;       // 0x2216 (128B132B_TRAINING_AUX_RD_INTERVAL)
	uint8_t cableAttributes;    // 0x2217: [1:0] 1=UHBR10 2=UHBR20, [2]=UHBR13.5, [5:3] type, 0=unknown
	uint32_t boardMaxMbps;      // AtomBIOS rate limit of the connector per lane, 0=unknown
	uint8_t sinkStatus;         // 0x0205 (bit 3 = INTRA_HOP_AUX_REPLY_INDICATION)
	uint8_t mstmCtrl;           // 0x0021 (MSTM_CAP, read-only)
	bool lttprPresent;          // 0xF0000..0xF0007 valid with repeaterCount 1..8
	uint8_t lttprRev;           // 0xF0000
	uint8_t lttprMaxLinkRate;   // 0xF0001
	uint8_t lttprRepeaterCount; // decoded from 0xF0002 (0..8)
	uint8_t lttprMode;          // 0xF0003 (0x55=transparent, 0xAA=non-transparent)
	uint8_t lttprMaxLaneCount;  // 0xF0004 & 0x1f
	uint8_t lttprCodingCap;     // 0xF0006 (bit 0 = 128b/132b)
	uint8_t lttprUhbrRates;     // 0xF0007 (bit0=UHBR10, bit1=UHBR20, bit2=UHBR13.5)
	// Downstream-facing port (DFP) / active DP-to-HDMI PCON & sink count (0x0005, 0x0007, 0x0080..0x0083, 0x0200).
	bool downstreamPortPresent; // 0x0005 bit 0 (DWN_STRM_PORT_PRESENT)
	uint8_t downstreamPortType; // 0x0005 bits [2:1] (0=DP, 1=VGA, 2=DVI/HDMI/DP++, 3=Other)
	bool downstreamFormatConv;  // 0x0005 bit 3 (FORMAT_CONVERSION)
	bool downstreamDetailedCap; // 0x0005 bit 4 (DETAILED_CAP_INFO_AVAILABLE)
	uint8_t downstreamPortCount;// 0x0007 bits [3:0] (DWN_STRM_PORT_COUNT)
	bool dfpCapsValid;          // 0x0080 (and 0x0081..0x0083 when detailedCap) read OK
	uint8_t dfpType;            // 0x0080 bits [2:0] (0=DP, 1=VGA, 2=DVI, 3=HDMI, 4=Other, 5=DP++)
	uint8_t dfpCapsRaw[4];      // 0x0080..0x0083 raw bytes
	uint32_t dfpMaxTmdsClockKhz;// 0x0081 * 2500 kHz for DVI/HDMI/DP++ (0 = unspecified)
	uint8_t dfpMaxBpc;          // 0x0082[1:0] max bpc (8/10/12; 8 for DVI; 0 = unspecified)
	uint8_t pconMaxFrlBwCode;   // 0x0082[4:2] HDMI 2.1 FRL code (0 = TMDS-only, 1..6 = 9..48 Gbps)
	bool sinkCountValid;        // 0x0200 SINK_COUNT read OK
	uint8_t sinkCountRaw;       // 0x0200 raw register
	uint8_t sinkCount;          // decoded 7-bit sink count: (raw & 0x3F) | ((raw & 0x80) >> 1)
};

// DPCD 0x0080[2:0] DFP port types (VESA DP 1.4a Table 2-151).
constexpr uint8_t kDfpTypeDp     = 0u;
constexpr uint8_t kDfpTypeVga    = 1u;
constexpr uint8_t kDfpTypeDvi    = 2u;
constexpr uint8_t kDfpTypeHdmi   = 3u;
constexpr uint8_t kDfpTypeOther  = 4u;
constexpr uint8_t kDfpTypeDpPlus = 5u;

inline uint8_t parseDpcdSinkCount(uint8_t raw) {
	return static_cast<uint8_t>((raw & 0x3Fu) | ((raw & 0x80u) >> 1));
}

inline void decodeDfpCaps(DpcdCaps *out, const uint8_t raw[4], bool detailed) {
	if (!out || !raw) return;
	out->dfpCapsValid = true;
	out->dfpType = raw[0] & 0x07u;
	out->dfpCapsRaw[0] = raw[0];
	out->dfpCapsRaw[1] = detailed ? raw[1] : 0u;
	out->dfpCapsRaw[2] = detailed ? raw[2] : 0u;
	out->dfpCapsRaw[3] = detailed ? raw[3] : 0u;
	out->dfpMaxTmdsClockKhz = 0u;
	out->dfpMaxBpc = 0u;
	out->pconMaxFrlBwCode = 0u;

	const bool isTmdsDfp = (out->dfpType == kDfpTypeDvi ||
	                        out->dfpType == kDfpTypeHdmi ||
	                        out->dfpType == kDfpTypeDpPlus);
	if (!isTmdsDfp) return;

	if (out->dfpType == kDfpTypeDvi) {
		out->dfpMaxBpc = 8u;
	}
	if (!detailed) return;

	out->dfpMaxTmdsClockKhz = static_cast<uint32_t>(raw[1]) * 2500u;
	if (out->dfpType != kDfpTypeDvi) {
		static constexpr uint8_t kDfpBpcMap[4] = { 8u, 10u, 12u, 12u };
		out->dfpMaxBpc = kDfpBpcMap[raw[2] & 0x03u];
	}
	if (out->dfpType == kDfpTypeHdmi) {
		out->pconMaxFrlBwCode = static_cast<uint8_t>((raw[2] >> 2) & 0x07u);
	}
}

inline bool isTmdsOnlyPcon(const DpcdCaps &dpcd) {
	if (!dpcd.valid || !dpcd.downstreamPortPresent) return false;
	if (dpcd.dfpCapsValid) {
		const bool isTmdsDfp = (dpcd.dfpType == kDfpTypeDvi ||
		                        dpcd.dfpType == kDfpTypeHdmi ||
		                        dpcd.dfpType == kDfpTypeDpPlus);
		return isTmdsDfp && dpcd.pconMaxFrlBwCode == 0u;
	}
	return dpcd.downstreamPortType == 2u;
}

inline bool pconAllowsDsc(const DpcdCaps &dpcd) {
	return !isTmdsOnlyPcon(dpcd);
}

inline uint8_t pconEffectiveMaxBpc(const DpcdCaps &dpcd, uint8_t currentMaxBpc) {
	if (dpcd.valid && dpcd.downstreamPortPresent && dpcd.dfpCapsValid &&
	    dpcd.dfpMaxBpc >= 8u && dpcd.dfpMaxBpc < currentMaxBpc) {
		return dpcd.dfpMaxBpc;
	}
	return currentMaxBpc;
}

inline uint64_t pconEffectiveMaxPixelClockHz(const DpcdCaps &dpcd, uint8_t bpc = 8u) {
	if (!isTmdsOnlyPcon(dpcd)) return UINT64_MAX;
	const uint8_t effBpc = (bpc >= 8u) ? bpc : 8u;
	uint32_t maxTmdsKhz = dpcd.dfpMaxTmdsClockKhz;
	if (maxTmdsKhz == 0u) {
		maxTmdsKhz = (dpcd.dfpCapsValid && dpcd.dfpType == kDfpTypeDvi) ? 330000u : 600000u;
	}
	return (static_cast<uint64_t>(maxTmdsKhz) * 1000ULL * 8ULL) / static_cast<uint64_t>(effBpc);
}

inline bool dpcdBranchHasNoSink(const DpcdCaps &dpcd) {
	return dpcd.valid && dpcd.downstreamPortPresent && dpcd.sinkCountValid && dpcd.sinkCount == 0u;
}

struct AuxDiag {
	uint32_t ctl;
	uint32_t arb;
	uint32_t sw;
	uint32_t sts;
	uint32_t hpd;
};

inline bool isUhbrRateCode(uint8_t code) {
	return code == kDpLinkRateUhbr10 || code == kDpLinkRateUhbr13_5 || code == kDpLinkRateUhbr20;
}

inline uint32_t linkCodeToRateKbps(uint8_t code) {
	// Per-lane raw bit rate in kbps (8b/10b and 128b/132b UHBR).
	switch (code) {
		case 0x06u: return 1620000u;  // RBR     1.62 Gbps/lane
		case 0x0au: return 2700000u;  // HBR     2.70 Gbps/lane
		case 0x14u: return 5400000u;  // HBR2    5.40 Gbps/lane
		case 0x1eu: return 8100000u;  // HBR3    8.10 Gbps/lane
		case 0x01u: return 10000000u; // UHBR10  10.0 Gbps/lane
		case 0x04u: return 13500000u; // UHBR13.5 13.5 Gbps/lane
		case 0x02u: return 20000000u; // UHBR20  20.0 Gbps/lane
		default: return 0u;
	}
}

// DMUB / PHY transmitter symbol clock in 10 kHz units (RBR=16200 .. UHBR20=200000).
inline uint32_t symclk10Khz(uint8_t code) {
	return linkCodeToRateKbps(code) / 100u;
}

// Effective uncompressed payload bandwidth (kbps) for 8b/10b link (80% efficiency).
inline uint64_t payloadKbps8b10b(uint8_t rateCode, uint8_t lanes) {
	if (isUhbrRateCode(rateCode) || (lanes != 1u && lanes != 2u && lanes != 4u)) return 0ULL;
	const uint64_t raw = static_cast<uint64_t>(linkCodeToRateKbps(rateCode)) * lanes;
	return (raw * 8ULL) / 10ULL;
}

// Effective uncompressed payload bandwidth (kbps) for 128b/132b UHBR link.
// DP 2.0/2.1 Table 3-13: 128/132 coding * 383/384 MTP/FEC framing (~96.719% of raw).
inline uint64_t payloadKbps128b132b(uint8_t rateCode, uint8_t lanes) {
	if (!isUhbrRateCode(rateCode) || (lanes != 1u && lanes != 2u && lanes != 4u)) return 0ULL;
	const uint64_t raw = static_cast<uint64_t>(linkCodeToRateKbps(rateCode)) * lanes;
	return ((raw * 128ULL) / 132ULL) * 383ULL / 384ULL;
}

// Decode VESA DP 1.4a Table 2-206 one-hot PHY_REPEATER_CNT (0xF0002): 0x80->1 .. 0x01->8.
inline uint8_t parseLttprRepeaterCount(uint8_t raw) {
	switch (raw) {
		case 0x80u: return 1u;
		case 0x40u: return 2u;
		case 0x20u: return 3u;
		case 0x10u: return 4u;
		case 0x08u: return 5u;
		case 0x04u: return 6u;
		case 0x02u: return 7u;
		case 0x01u: return 8u;
		default:    return 0u;
	}
}

// UHBR rates the attached cable carries. Without a usable report every rate stays allowed. Passive
// cables certified for UHBR10 (DP40, type 0 or 1) may also try UHBR13.5, active ones (type 2 up) not.
constexpr uint8_t cableUhbrRatesMask(uint8_t cableAttributes) {
	if (cableAttributes == 0xffu) return 0x07u;
	const bool active = ((cableAttributes >> 3) & 0x07u) >= 2u;
	const bool rated13_5 = (cableAttributes & 0x04u) != 0u;
	if ((cableAttributes & 0x02u) != 0u) {
		return (active && !rated13_5) ? static_cast<uint8_t>(kUhbrRateBit10 | kUhbrRateBit20) : 0x07u;
	}
	if (rated13_5) return kUhbrRateBit10 | kUhbrRateBit13_5;
	if ((cableAttributes & 0x01u) != 0u) {
		return active ? kUhbrRateBit10 : static_cast<uint8_t>(kUhbrRateBit10 | kUhbrRateBit13_5);
	}
	return 0x07u;
}

// UHBR rates the connector of this board is built for. Boards without the record are not limited.
constexpr uint8_t boardUhbrRatesMask(uint32_t maxMbps) {
	if (maxMbps == 0u) return 0x07u;
	return static_cast<uint8_t>((maxMbps >= 10000u ? kUhbrRateBit10 : 0u) |
	                            (maxMbps >= 13500u ? kUhbrRateBit13_5 : 0u) |
	                            (maxMbps >= 20000u ? kUhbrRateBit20 : 0u));
}

// Rate limit per AUX line, filled once from AtomBIOS before the first display probe.
inline uint32_t gBoardDpMaxMbps[6] {};
inline void setBoardDpMaxMbps(uint32_t auxInst, uint32_t maxMbps) {
	if (auxInst < 6u) __atomic_store_n(&gBoardDpMaxMbps[auxInst], maxMbps, __ATOMIC_RELEASE);
}

// Strict fail-closed DP 2.0/2.1 UHBR capability gate.
// Returns validated 0x2215 rate bitmask [2:0] (bit0=UHBR10, bit1=UHBR20, bit2=UHBR13.5)
// ONLY when every sink DPCD + LTTPR invariant holds; otherwise returns 0 (fail closed to 8b/10b).
inline uint8_t validatedUhbrRatesMask(const DpcdCaps &dpcd) {
	if (!dpcd.valid) return 0u;
	// Monitors may keep 1.2 here for old sources. The extended revision below is the real one.
	if (dpcd.dpcdRev == 0x00u || dpcd.dpcdRev == 0xffu) return 0u;
	if ((dpcd.codingCap & 0x02u) == 0u) return 0u; // 0x0006 bit 1 = 128b/132b
	if (dpcd.extCapPresent == 0u) return 0u;        // 0x000E bit 7 required before trusting 0x2200..0x2215
	if (dpcd.extDpcdRev < 0x14u || dpcd.extDpcdRev == 0xffu) return 0u;
	if (dpcd.extMaxLinkRate == 0x00u || dpcd.extMaxLinkRate == 0xffu) return 0u;
	if (dpcd.extMaxLaneCountRaw == 0x00u || dpcd.extMaxLaneCountRaw == 0xffu) return 0u;
	if (dpcd.extMaxLaneCount != 1u && dpcd.extMaxLaneCount != 2u && dpcd.extMaxLaneCount != 4u) return 0u;
	if (!dpcd.uhbrValid || dpcd.uhbrRates == 0x00u || dpcd.uhbrRates == 0xffu) return 0u;

	uint8_t mask = dpcd.uhbrRates & cableUhbrRatesMask(dpcd.cableAttributes) &
	               boardUhbrRatesMask(dpcd.boardMaxMbps);
	if (mask == 0u) return 0u;

	if (dpcd.lttprPresent) {
		if (dpcd.lttprRev < 0x14u || dpcd.lttprRev == 0xffu) return 0u;
		if ((dpcd.lttprCodingCap & 0x01u) == 0u) return 0u; // 0xF0006 bit 0 = 128b/132b
		if (dpcd.lttprUhbrRates == 0x00u || dpcd.lttprUhbrRates == 0xffu) return 0u;
		mask &= (dpcd.lttprUhbrRates & 0x07u);
	}
	return mask;
}

inline bool dpcdSupportsUhbrRate(const DpcdCaps &dpcd, uint8_t rateCode) {
	const uint8_t mask = validatedUhbrRatesMask(dpcd);
	switch (rateCode) {
		case kDpLinkRateUhbr10:   return (mask & kUhbrRateBit10) != 0u;
		case kDpLinkRateUhbr13_5: return (mask & kUhbrRateBit13_5) != 0u;
		case kDpLinkRateUhbr20:   return (mask & kUhbrRateBit20) != 0u;
		default:                  return false;
	}
}

// Effective lane count (1, 2, or 4) intersected with extended caps and any LTTPR repeaters.
inline uint8_t effectiveMaxLanes(const DpcdCaps &dpcd) {
	uint8_t lanes = dpcd.maxLaneCount;
	if (dpcd.extCapPresent && dpcd.extMaxLaneCountRaw != 0xffu &&
	    dpcd.extMaxLaneCount >= 1u && dpcd.extMaxLaneCount <= 4u) {
		lanes = dpcd.extMaxLaneCount;
	}
	if (dpcd.lttprPresent && dpcd.lttprMaxLaneCount >= 1u && dpcd.lttprMaxLaneCount < lanes) {
		lanes = dpcd.lttprMaxLaneCount;
	}
	if (lanes >= 4u) return 4u;
	if (lanes >= 2u) return 2u;
	return (lanes == 1u) ? 1u : 0u;
}

// DPCD 0x000E[6:0] (8b/10b TRAINING_AUX_RD_INTERVAL) wait in microseconds.
inline uint32_t dpcdAuxRdIntervalUs8b10b(uint8_t trainingAuxRdInt, bool forCr) {
	const uint8_t code = trainingAuxRdInt & 0x7fu;
	if (code == 0u) return forCr ? 100u : 400u;
	const uint8_t clamped = (code <= 4u) ? code : 4u;
	return static_cast<uint32_t>(clamped) * 4000u;
}

// DPCD 0x2216 (128B132B_TRAINING_AUX_RD_INTERVAL) wait in microseconds (DP 2.0 Section 3.5.2.16.1):
// bit 7 = UNIT (0 -> 2 ms, 1 -> 1 ms); bits [6:0] = VALUE -> (VALUE + 1) * UNIT * 1000 us (max 256 ms).
inline uint32_t dpcdAuxRdIntervalUs128b132b(uint8_t uhbrAuxRdInt) {
	const uint32_t unitMs = (uhbrAuxRdInt & 0x80u) ? 1u : 2u;
	const uint32_t val = static_cast<uint32_t>(uhbrAuxRdInt & 0x7fu);
	const uint32_t us = (val + 1u) * unitMs * 1000u;
	return (us <= 256000u) ? us : 256000u;
}

// Required uncompressed RGB payload bandwidth (kbps) at given bpc (usually 8 bpc -> 24 bpp).
inline uint64_t requiredRgbKbps(uint64_t pixelClockHz, uint32_t bpc) {
	return (pixelClockHz * static_cast<uint64_t>(bpc) * 3ULL + 999ULL) / 1000ULL;
}

// DPCD 0x0061 (DP_DSC_REV): bits [3:0] major, bits [7:4] minor (0x11 = DSC 1.1, 0x21 = DSC 1.2).
inline uint8_t dscMajorRev(uint8_t dscRev) { return dscRev & 0x0fu; }
inline uint8_t dscMinorRev(uint8_t dscRev) { return static_cast<uint8_t>((dscRev >> 4) & 0x0fu); }

// DPCD 0x0062[1:0] (1/4/16/64 KiB) and 0x0063 (blocks - 1): sink per-slice RC buffer size in bytes.
inline uint32_t dscRcBufBytes(uint8_t rcBufBlkSize, uint8_t rcBufSize) {
	const uint32_t blkBytes = 1024u << (2u * (rcBufBlkSize & 0x03u));
	return (static_cast<uint32_t>(rcBufSize) + 1u) * blkBytes;
}

// DPCD 0x0064 (SLICE_CAP_1) and 0x006D (SLICE_CAP_2): horizontal slice counts supported by sink.
inline bool dscSinkSupportsSlices(uint8_t sliceCap1, uint8_t sliceCap2, uint32_t slices) {
	switch (slices) {
		case 1u:  return (sliceCap1 & 0x01u) != 0u;
		case 2u:  return (sliceCap1 & 0x02u) != 0u;
		case 4u:  return (sliceCap1 & 0x08u) != 0u;
		case 6u:  return (sliceCap1 & 0x10u) != 0u;
		case 8u:  return (sliceCap1 & 0x20u) != 0u;
		case 10u: return (sliceCap1 & 0x40u) != 0u;
		case 12u: return (sliceCap1 & 0x80u) != 0u;
		case 16u: return (sliceCap2 & 0x01u) != 0u;
		case 20u: return (sliceCap2 & 0x02u) != 0u;
		case 24u: return (sliceCap2 & 0x04u) != 0u;
		default:  return false;
	}
}

// Highest horizontal slice count advertised by sink DPCD 0x0064/0x006D (0 if none).
inline uint32_t dscMaxSinkSlices(uint8_t sliceCap1, uint8_t sliceCap2) {
	static constexpr uint32_t kAllSlices[] = { 24u, 20u, 16u, 12u, 10u, 8u, 6u, 4u, 2u, 1u };
	for (uint32_t s : kAllSlices) {
		if (dscSinkSupportsSlices(sliceCap1, sliceCap2, s)) return s;
	}
	return 0u;
}

// DPCD 0x0065[3:0] (DP_DSC_LINE_BUF_BIT_DEPTH): 0..7 -> 9..16 bits, 8 -> 8 bits, 9..15 -> invalid (0).
inline uint32_t dscLineBufDepthBits(uint8_t raw) {
	const uint8_t code = raw & 0x0fu;
	if (code <= 7u) return 9u + static_cast<uint32_t>(code);
	if (code == 8u) return 8u;
	return 0u;
}

// DPCD 0x0069 (DP_DSC_DEC_COLOR_FORMAT_CAP): bit 0 = RGB.
inline bool dscSupportsRgb(uint8_t colorFormatCap) {
	return (colorFormatCap & 0x01u) != 0u;
}

// DPCD 0x006A (DP_DSC_DEC_COLOR_DEPTH_CAP): bit 1 = 8 bpc, bit 2 = 10 bpc, bit 3 = 12 bpc.
inline bool dscSupportsBpc(uint8_t colorDepthCap, uint32_t bpc) {
	switch (bpc) {
		case 8u:  return (colorDepthCap & 0x02u) != 0u;
		case 10u: return (colorDepthCap & 0x04u) != 0u;
		case 12u: return (colorDepthCap & 0x08u) != 0u;
		default:  return false;
	}
}

// DPCD 0x006B[3:0] (DP_DSC_PEAK_THROUGHPUT Mode 0 for RGB/4:4:4) + 0x0062[7:3]*2 granular delta: per-slice throughput in MP/s (0 = unsupported).
inline uint32_t dscPeakThroughputMode0Mps(uint8_t peakThroughput0, uint8_t rcBufBlkSize = 0u) {
	static constexpr uint16_t kMode0Mps[16] = {
		0u, 340u, 400u, 450u, 500u, 550u, 600u, 650u,
		700u, 750u, 800u, 850u, 900u, 950u, 1000u, 170u
	};
	const uint32_t base = kMode0Mps[peakThroughput0 & 0x0fu];
	if (base == 0u) return 0u;
	return base + (static_cast<uint32_t>(rcBufBlkSize >> 3) * 2u);
}

// DPCD 0x006C (DP_DSC_MAX_SLICE_WIDTH): units of 320 px; 0 = unspecified (DP 1.4 minimum baseline 2560 px).
inline uint32_t dscMaxSliceWidthPx(uint8_t maxSliceWidth) {
	return maxSliceWidth ? static_cast<uint32_t>(maxSliceWidth) * 320u : 2560u;
}

// DPCD 0x006F[2:0] (DP_DSC_BITS_PER_PIXEL_INC): step in 1/16 bpp units (1, 2, 4, 8, 16); 5..7 -> invalid (0).
inline uint32_t dscBppIncrementX16(uint8_t minBppInc) {
	const uint8_t code = minBppInc & 0x07u;
	return (code <= 4u) ? (1u << code) : 0u;
}

inline uint32_t auxReg(uint32_t inst, uint32_t reg) {
	return kAuxBase0 + inst * kAuxStride + reg;
}

// Detect the active display output bound to a specific lit OTG (0..3) from live DCN4.1 registers.
// Supports both legacy DIO (OTG_OUT_MUX == 0) and UEFI-booted HPO DP 128b/132b (OTG_OUT_MUX == 2).
inline ActiveOutput detectOutputForOtg(const Io &io, uint32_t targetOtg) {
	ActiveOutput out {};
	if (!io.read || targetOtg >= 4u) return out;

	const uint32_t otgCtrl = io.read(io.cookie, kOtgControl0 + targetOtg * kOtgStride);
	if (otgCtrl == 0xffffffffu || (otgCtrl & 1u) == 0u) return out;
	const uint32_t outMux = (otgCtrl >> 20) & 3u;

	if (outMux == 2u) {
		// DCN 4.1 shares OTG_OUT_MUX == 2 between HPO DP (128b/132b) and HPO HDMI 2.1 FRL.
		// Never touch unclocked DP_SYM32_ENC or DP_DPHY_SYM32 registers (hangs DCN fabric).
		const uint32_t hdmiStreamClk = io.read(io.cookie, kSeg2HdmiStreamClkCntl);
		const bool isHdmiFrlOtg = (hdmiStreamClk != 0xffffffffu &&
		                           (hdmiStreamClk & 0x8u) != 0u &&
		                           (hdmiStreamClk & 0x7u) == targetOtg);
		const uint32_t dpStreamClk = (!isHdmiFrlOtg && io.readSeg)
		                                 ? io.readSeg(io.cookie, 1u, kHpoSeg1DpstreamclkCntl)
		                                 : 0u;
		const uint32_t symSeClk = (!isHdmiFrlOtg && io.readSeg)
		                              ? io.readSeg(io.cookie, 1u, kHpoSeg1Symclk32SeCntl)
		                              : 0u;
		const uint32_t symLeClk = (!isHdmiFrlOtg && io.readSeg)
		                              ? io.readSeg(io.cookie, 1u, kSeg1Symclk32LeCntl)
		                              : 0u;
		auto seClockReady = [&](uint32_t se) -> bool {
			if (io.readSeg) {
				if (dpStreamClk == 0xffffffffu || symSeClk == 0xffffffffu) return false;
				const uint32_t enBit = 1u << (se * 4u + 3u);
				if ((dpStreamClk & enBit) == 0u || (symSeClk & enBit) == 0u) return false;
			}
			const uint32_t seClk = io.read(io.cookie, kHpoStreamEnc0ClkCntl + se * kHpoStride);
			if (seClk == 0xffffffffu || (seClk & 1u) == 0u) return false;
			// When hardware clock-on readback bits (DISPCLK[4]/SOCCLK[8]) are active,
			// require both DPSTREAMCLK[12] and SYMCLK32[16] ON before reading DP_SYM32_ENC.
			if ((seClk & 0x00110u) != 0u && (seClk & 0x11000u) != 0x11000u) return false;
			return true;
		};
		auto leClockReady = [&](uint32_t le) -> bool {
			if (io.readSeg) {
				if (symLeClk == 0xffffffffu) return false;
				if ((symLeClk & (1u << (le * 4u + 3u))) == 0u) return false;
			}
			const uint32_t leClk = io.read(io.cookie, kHpoLinkEnc0ClkCntl + le * kHpoStride);
			return leClk != 0xffffffffu && (leClk & 0x11u) == 0x11u;
		};

		uint32_t activeSe = 0xffffffffu;
		if (!isHdmiFrlOtg) {
			for (uint32_t se = 0u; se < 4u; ++se) {
				if (!seClockReady(se)) continue;
				const uint32_t off = se * kHpoStride;
				const uint32_t encCtl = io.read(io.cookie, kHpoSym32Enc0Control + off);
				const uint32_t vidCtl = io.read(io.cookie, kHpoSym32Enc0VidStreamCtl + off);
				const uint32_t inMux = io.read(io.cookie, kHpoStreamEnc0InputMux + off);
				if (inMux == 0xffffffffu) continue;
				const bool enabled = (encCtl != 0xffffffffu && (encCtl & 1u) != 0u) ||
				                     (vidCtl != 0xffffffffu && (vidCtl & 1u) != 0u);
				if (enabled && (inMux & 7u) == targetOtg) {
					activeSe = se;
					break;
				}
			}
		}
		uint32_t activeLe = 0xffffffffu;
		if (activeSe != 0xffffffffu && io.readSeg) {
			const uint32_t map = io.readSeg(io.cookie, 3u, kSeg3DpStreamMapper0 + activeSe);
			if (map != 0xffffffffu && (map & 7u) < 4u) activeLe = map & 7u;
		}
		if (activeSe != 0xffffffffu && activeLe == 0xffffffffu) {
			for (uint32_t le = 0u; le < 4u && activeLe == 0xffffffffu; ++le) {
				if (!leClockReady(le)) continue;
				const uint32_t loff = le * kHpoStride;
				const uint32_t dphy = io.read(io.cookie, kHpoDphySym320Control + loff);
				if (dphy == 0xffffffffu || (dphy & 1u) == 0u) continue;
				for (uint32_t vc = 0u; vc < 4u; ++vc) {
					const uint32_t sat = io.read(io.cookie, kHpoDphySym320SatVc0 + loff + vc);
					if (sat == 0xffffffffu) continue;
					const uint32_t slots = (sat >> 8) & 0x7fu;
					if (slots > 0u && (sat & 7u) == activeSe) {
						activeLe = le;
						break;
					}
				}
			}
		}
		if (activeSe != 0xffffffffu && activeLe == 0xffffffffu && leClockReady(activeSe)) {
			const uint32_t dphy = io.read(io.cookie, kHpoDphySym320Control + activeSe * kHpoStride);
			if (dphy != 0xffffffffu && (dphy & 1u) != 0u) activeLe = activeSe;
		}
		if (activeSe != 0xffffffffu && activeLe != 0xffffffffu) {
			uint32_t activePhy = 0xffffffffu;
			if (io.readSeg) {
				const uint32_t leClk = io.readSeg(io.cookie, 1u, kSeg1Symclk32LeCntl);
				if (leClk != 0xffffffffu && ((leClk >> (activeLe * 4u + 3u)) & 1u) != 0u) {
					const uint32_t sel = (leClk >> (activeLe * 4u)) & 7u;
					if (sel < 4u) activePhy = sel;
				}
			}
			if (activePhy == 0xffffffffu) {
				// Fallback: check RDPCSTX clock enable matching activeLe first, else first active PHY.
				const uint32_t ownRdpcs = io.read(io.cookie, kRdpcstx0ClockCntl + activeLe * kRdpcstxStride);
				if (ownRdpcs != 0xffffffffu && (ownRdpcs & 0x200u) != 0u) {
					activePhy = activeLe;
				} else {
					for (uint32_t p = 0u; p < 4u; ++p) {
						const uint32_t rdpcs = io.read(io.cookie, kRdpcstx0ClockCntl + p * kRdpcstxStride);
						if (rdpcs != 0xffffffffu && (rdpcs & 0x200u) != 0u) {
							activePhy = p;
							break;
						}
					}
				}
			}
			if (activePhy == 0xffffffffu) activePhy = activeLe;

			out.found = true;
			out.isDp = true;
			out.isHpo = true;
			out.outMux = outMux;
			out.otg = targetOtg;
			out.hpoStreamEnc = activeSe;
			out.hpoLinkEnc = activeLe;
			out.dig = activeSe;
			out.link = activePhy;
			out.digMode = 5u; // SIGNAL_TYPE_DISPLAY_PORT_MST / HPO DP 128b/132b
			out.hpd = activePhy;

			// Resolve AUX/HPD: prefer DIG_BE{phy} HPD hint if enabled AUX matches, then AUX==phy, then any live AUX+HPD.
			const uint32_t beHint = io.read(io.cookie, kDigBeCntl0 + activePhy * kDigStride);
			if (beHint != 0xffffffffu) {
				const uint32_t hpdHint = (beHint >> 28) & 7u;
				if (hpdHint < 4u) {
					for (uint32_t k = 0u; k < 4u; ++k) {
						const uint32_t ctl = io.read(io.cookie, auxReg(k, kAuxRegControl));
						if (ctl == 0xffffffffu || (ctl & 1u) == 0u) continue;
						if (((ctl >> 20) & 7u) == hpdHint) {
							const uint32_t hs = io.read(io.cookie, kHpdStatus0 + hpdHint * kHpdStride);
							if (hs != 0xffffffffu && (hs & 0x12u) == 0x12u) {
								out.aux = k;
								out.hpd = hpdHint;
								out.auxValid = true;
								break;
							}
						}
					}
				}
			}
			if (!out.auxValid && activePhy < 4u) {
				const uint32_t ctl = io.read(io.cookie, auxReg(activePhy, kAuxRegControl));
				if (ctl != 0xffffffffu && (ctl & 1u) != 0u) {
					const uint32_t h = (ctl >> 20) & 7u;
					if (h < 4u) {
						const uint32_t hs = io.read(io.cookie, kHpdStatus0 + h * kHpdStride);
						if (hs != 0xffffffffu && (hs & 0x12u) == 0x12u) {
							out.aux = activePhy;
							out.hpd = h;
							out.auxValid = true;
						}
					}
				}
			}
			if (!out.auxValid) {
				for (uint32_t k = 0u; k < 4u; ++k) {
					const uint32_t ctl = io.read(io.cookie, auxReg(k, kAuxRegControl));
					if (ctl == 0xffffffffu || (ctl & 1u) == 0u) continue;
					const uint32_t h = (ctl >> 20) & 7u;
					if (h >= 4u) continue;
					const uint32_t hs = io.read(io.cookie, kHpdStatus0 + h * kHpdStride);
					if (hs != 0xffffffffu && (hs & 0x12u) == 0x12u) {
						out.aux = k;
						out.hpd = h;
						out.auxValid = true;
						break;
					}
				}
			}
			return out;
		}
	}

	uint32_t activeDig = 0xffffffffu;
	uint32_t activeLink = 0xffffffffu;
	uint32_t beCntl = 0u;
	uint32_t beClk = 0xffffffffu;
	for (uint32_t j = 0u; j < 4u; ++j) {
		const uint32_t feEn = io.read(io.cookie, kDigFeEnCntl0 + j * kDigStride);
		const uint32_t feCntl = io.read(io.cookie, kDigFeCntl0 + j * kDigStride);
		if (feEn == 0xffffffffu || feCntl == 0xffffffffu) continue;
		if ((feEn & 1u) == 0u || (feCntl & 7u) != targetOtg) continue;
		const uint32_t map = io.read(io.cookie, kDigStreamMapper0 + j);
		uint32_t candLinks[2] = { j, j };
		uint32_t candCount = 1u;
		if (map != 0xffffffffu && (map & 7u) < 4u && (map & 7u) != j) {
			candLinks[0] = map & 7u;
			candLinks[1] = j;
			candCount = 2u;
		}
		for (uint32_t ci = 0u; ci < candCount; ++ci) {
			const uint32_t link = candLinks[ci];
			const uint32_t beEn = io.read(io.cookie, kDigBeEnCntl0 + link * kDigStride);
			const uint32_t be = io.read(io.cookie, kDigBeCntl0 + link * kDigStride);
			const uint32_t bc = io.read(io.cookie, kDigBeClkCntl0 + link * kDigStride);
			if (beEn == 0xffffffffu || be == 0xffffffffu || (beEn & 1u) == 0u) continue;
			if (link != j && (be & (1u << (8u + j))) == 0u) continue;
			activeDig = j;
			activeLink = link;
			beCntl = be;
			beClk = bc;
			break;
		}
		if (activeDig != 0xffffffffu) break;
	}
	if (activeDig == 0xffffffffu) return out;

	out.found = true;
	out.isHpo = false;
	out.outMux = outMux;
	out.otg = targetOtg;
	out.dig = activeDig;
	out.link = activeLink;
	out.digMode = (beClk != 0xffffffffu && (beClk & 0x10u) != 0u) ? (beClk & 7u) : (beCntl & 7u);
	out.isDp = (out.digMode == 0u || out.digMode == 5u);
	out.hpd = (beCntl >> 28) & 7u;

	if (out.isDp) {
		// Prefer DP_AUX whose AUX_EN=1 and AUX_HPD_SEL == out.hpd.
		for (uint32_t k = 0u; k < 4u; ++k) {
			const uint32_t ctl = io.read(io.cookie, auxReg(k, kAuxRegControl));
			if (ctl == 0xffffffffu || (ctl & 1u) == 0u) continue;
			if (((ctl >> 20) & 7u) == out.hpd) {
				out.aux = k;
				out.auxValid = true;
				break;
			}
		}
		// Fallback: any enabled DP_AUX whose paired HPD reports connected & sensed.
		if (!out.auxValid) {
			for (uint32_t k = 0u; k < 4u; ++k) {
				const uint32_t ctl = io.read(io.cookie, auxReg(k, kAuxRegControl));
				if (ctl == 0xffffffffu || (ctl & 1u) == 0u) continue;
				const uint32_t h = (ctl >> 20) & 7u;
				if (h >= 4u) continue;
				const uint32_t hs = io.read(io.cookie, kHpdStatus0 + h * kHpdStride);
				if (hs != 0xffffffffu && (hs & 0x12u) == 0x12u) {
					out.aux = k;
					out.hpd = h;
					out.auxValid = true;
					break;
				}
			}
		}
	}
	return out;
}

inline bool otgMatchesConsoleSurface(const Io &io, uint32_t otg, uint64_t consoleVramOff) {
	if (!io.read || otg >= 4u || consoleVramOff == kNoConsoleVramOff) return false;
	const uint32_t fbBaseReg = io.read(io.cookie, kDcnVmFbLocationBase);
	if (fbBaseReg == 0u || fbBaseReg == 0xffffffffu) return false;
	const uint64_t fbMc = static_cast<uint64_t>(fbBaseReg & 0x00ffffffu) << 24;
	const uint64_t wantMc = fbMc + consoleVramOff;
	if (wantMc < fbMc) return false;

	uint32_t hubp = otg;
	const uint32_t srcSel = io.read(io.cookie, kOptcDataSrcSel0 + otg * kOdmStride);
	if (srcSel != 0u && srcSel != 0xffffffffu) {
		const uint32_t seg0 = (srcSel >> 16) & 0x0fu;
		if (seg0 == 0x0fu) return false;
		if (seg0 < 4u) hubp = seg0;
	}
	const uint32_t priLo = io.read(io.cookie, kHubpReq0PriAddrLo + hubp * kHubpStride);
	const uint32_t priHi = io.read(io.cookie, kHubpReq0PriAddrHi + hubp * kHubpStride);
	if (priLo == 0xffffffffu || priHi == 0xffffffffu) return false;
	const uint64_t priMc = (static_cast<uint64_t>(priHi & 0x0000ffffu) << 32) | priLo;
	return priMc == wantMc;
}

inline ActiveOutput detectActiveOutput(const Io &io,
                                       uint64_t consoleVramOff = kNoConsoleVramOff,
                                       uint32_t excludeOtgMask = 0u,
                                       uint32_t excludeDigMask = 0u,
                                       uint32_t excludeLinkMask = 0u,
                                       uint32_t excludeHpdMask = 0u) {
	if (!io.read) return ActiveOutput {};
	ActiveOutput firstFound {};
	for (uint32_t i = 0u; i < 4u; ++i) {
		if ((excludeOtgMask & (1u << i)) != 0u) continue;
		const uint32_t v = io.read(io.cookie, kOtgControl0 + i * kOtgStride);
		if (v == 0xffffffffu || (v & 1u) == 0u) continue;
		const ActiveOutput cand = detectOutputForOtg(io, i);
		if (!cand.found) continue;
		if ((cand.dig < 4u && (excludeDigMask & (1u << cand.dig)) != 0u) ||
		    (cand.link < 4u && (excludeLinkMask & (1u << cand.link)) != 0u) ||
		    (cand.hpd < 4u && (excludeHpdMask & (1u << cand.hpd)) != 0u)) {
			continue;
		}
		if (consoleVramOff != kNoConsoleVramOff && otgMatchesConsoleSurface(io, i, consoleVramOff)) {
			return cand;
		}
		if (!firstFound.found) firstFound = cand;
	}
	return firstFound;
}

struct Session {
	Io io;
	uint32_t inst;
	uint32_t hpd;
	bool owned;
	bool requested;
	uint64_t startUs;
	uint64_t deadlineUs;
	uint32_t lastFault;
	AuxDiag diag;
};

inline bool sessionTimeOk(Session &s) {
	const uint64_t now = s.io.nowUs(s.io.cookie);
	if (now < s.startUs || now >= s.deadlineUs) {
		s.lastFault = kTimeout;
		return false;
	}
	return true;
}

inline bool sessionRd(Session &s, uint32_t seg2Off, uint32_t *val) {
	const uint32_t v = s.io.read(s.io.cookie, seg2Off);
	if (v == 0xffffffffu) {
		s.lastFault = kIoError;
		return false;
	}
	*val = v;
	return true;
}

inline bool sessionWr(Session &s, uint32_t reg, uint32_t val) {
	if (!sessionTimeOk(s)) return false;
	if (!s.io.write(s.io.cookie, auxReg(s.inst, reg), val)) {
		s.lastFault = kIoError;
		return false;
	}
	return true;
}

inline bool sessionPresent(Session &s) {
	uint32_t ctl = 0u, hs = 0u;
	if (!sessionTimeOk(s) || !sessionRd(s, auxReg(s.inst, kAuxRegControl), &ctl)) return false;
	s.diag.ctl = ctl;
	if ((ctl & 1u) == 0u || ((ctl >> 20) & 7u) != s.hpd) {
		s.lastFault = kInvalid;
		return false;
	}
	if (!sessionRd(s, kHpdStatus0 + s.hpd * kHpdStride, &hs)) return false;
	s.diag.hpd = hs;
	// Require connected + sensed (0x12). Do not fail on stale boot HPD IRQ latch bits (0x101).
	if ((hs & 0x12u) != 0x12u) {
		s.lastFault = kDisconnected;
		return false;
	}
	return true;
}

inline uint32_t auxBegin(Session &s, uint32_t budgetUs) {
	s.owned = false;
	s.requested = false;
	s.lastFault = kInvalid;
	s.diag = AuxDiag {};
	if (!s.io.read || !s.io.write || !s.io.nowUs || !s.io.delayUs || s.inst >= 4u || s.hpd >= 4u)
		return s.lastFault;
	s.startUs = s.io.nowUs(s.io.cookie);
	s.deadlineUs = s.startUs + budgetUs;
	if (!sessionPresent(s)) return s.lastFault;

	// Wait briefly if firmware/DMUB (owner == 2, kDmcuCanAccess) or an active AUX_SW_GO holds the engine.
	// Note: UEFI GOP commonly leaves AUX_REG_RW_CNTL_STATUS == 1 (kSwCanAccess) and AUX_SW_USE_AUX_REG_REQ
	// set; matching Linux dce_aux.c acquire_engine, owner == 0 (free) OR owner == 1 (SW) is acquirable.
	uint32_t arb = 0u, sw = 0u;
	bool freeNow = false;
	for (uint32_t attempt = 0u; attempt < 40u; ++attempt) {
		if (!sessionRd(s, auxReg(s.inst, kAuxRegArb), &arb) ||
		    !sessionRd(s, auxReg(s.inst, kAuxRegSwCntl), &sw))
			return s.lastFault;
		s.diag.arb = arb;
		s.diag.sw = sw;
		const uint32_t owner = (arb >> 2) & 3u;
		if (owner != 2u && (sw & 1u) == 0u) {
			freeNow = true;
			break;
		}
		if (!sessionTimeOk(s)) return s.lastFault;
		s.io.delayUs(s.io.cookie, 250u);
	}
	if (!freeNow) return s.lastFault = kBusy;

	if (!sessionWr(s, kAuxRegArb, (arb & ~0x20000u) | 0x10000u)) return s.lastFault;
	s.requested = true;
	for (uint32_t poll = 0u; poll < 20u; ++poll) {
		if (!sessionRd(s, auxReg(s.inst, kAuxRegArb), &arb)) return s.lastFault;
		s.diag.arb = arb;
		if (((arb >> 2) & 3u) == 1u) {
			s.owned = true;
			return s.lastFault = kOk;
		}
		s.io.delayUs(s.io.cookie, 50u);
	}
	return s.lastFault = kBusy;
}

inline void auxEnd(Session &s) {
	if (!s.requested) {
		s.owned = false;
		return;
	}
	uint32_t arb = 0u;
	if (s.io.read && s.io.write) {
		arb = s.io.read(s.io.cookie, auxReg(s.inst, kAuxRegArb));
		if (arb != 0xffffffffu && ((arb & 0xcu) == 0u || (s.owned && (arb & 0xcu) == 4u))) {
			(void)s.io.write(s.io.cookie, auxReg(s.inst, kAuxRegArb), (arb & ~0x10000u) | 0x20000u);
		}
	}
	s.owned = false;
	s.requested = false;
}

// Single raw DP AUX transaction. Supports len=0 (0-byte I2C-over-AUX STOP) and short I2C reads.
// Returns DP AUX reply nibble (0=ACK, 1=NACK, 2=AUX_DEFER, 4=I2C_NACK, 8=I2C_DEFER), or -1 on transport fault.
inline int auxXferOnce(Session &s, uint8_t action, uint32_t address,
                       const uint8_t *txData, uint8_t len,
                       uint8_t *rxData, uint8_t rxCap, uint8_t *rxGot) {
	if (rxGot) *rxGot = 0u;
	s.lastFault = kInvalid;
	const bool isWrite = (action & 0x10u) == 0u;
	if (!s.owned || address > 0xfffffu || len > 16u || rxCap > 16u) return -1;
	if (isWrite && len > 0u && !txData) return -1;
	if (!isWrite && len > 0u && (!rxData || rxCap < len)) return -1;

	uint32_t arb = 0u, sw = 0u, sts = 0u;
	if (!sessionPresent(s) || !sessionRd(s, auxReg(s.inst, kAuxRegArb), &arb) ||
	    !sessionRd(s, auxReg(s.inst, kAuxRegSwCntl), &sw))
		return -1;
	s.diag.arb = arb;
	s.diag.sw = sw;
	if (((arb >> 2) & 3u) != 1u || (sw & 1u) != 0u) {
		s.lastFault = kBusy;
		return -1;
	}

	// Clear SW_DONE_ACK before launching.
	if (!sessionWr(s, kAuxRegIntAck, 2u)) return -1;
	uint32_t i = 0u;
	for (; i < 100u; ++i) {
		if (!sessionRd(s, auxReg(s.inst, kAuxRegSwStat), &sts)) return -1;
		s.diag.sts = sts;
		if ((sts & 1u) == 0u) break;
		s.io.delayUs(s.io.cookie, 10u);
	}
	if (i == 100u) {
		s.lastFault = kBusy;
		return -1;
	}

	const uint32_t hdrLen = (len > 0u) ? 4u : 3u;
	const uint32_t totalBytes = hdrLen + (isWrite ? static_cast<uint32_t>(len) : 0u);
	if (!sessionRd(s, auxReg(s.inst, kAuxRegSwCntl), &sw)) return -1;
	sw = (sw & ~0x1f0001u) | (totalBytes << 16);
	if (!sessionWr(s, kAuxRegSwCntl, sw)) return -1;

	uint8_t hdr[4];
	hdr[0] = static_cast<uint8_t>(action | ((address >> 16) & 0x0fu));
	hdr[1] = static_cast<uint8_t>((address >> 8) & 0xffu);
	hdr[2] = static_cast<uint8_t>(address & 0xffu);
	hdr[3] = static_cast<uint8_t>(len > 0u ? (len - 1u) : 0u);
	for (i = 0u; i < hdrLen; ++i) {
		const uint32_t word = (static_cast<uint32_t>(hdr[i]) << 8) | (i == 0u ? 0x80000000u : 0u);
		if (!sessionWr(s, kAuxRegSwData, word)) return -1;
	}
	if (isWrite) {
		for (i = 0u; i < len; ++i) {
			if (!sessionWr(s, kAuxRegSwData, static_cast<uint32_t>(txData[i]) << 8)) return -1;
		}
	}

	// Launch GO (bit 0).
	if (!sessionWr(s, kAuxRegSwCntl, sw | 1u)) return -1;
	for (i = 0u; i < 2000u; ++i) {
		if (!sessionRd(s, auxReg(s.inst, kAuxRegSwStat), &sts)) return -1;
		s.diag.sts = sts;
		if ((sts & 1u) != 0u) break;
		s.io.delayUs(s.io.cookie, 10u);
	}
	if (i == 2000u) {
		s.lastFault = kTimeout;
		return -1;
	}
	// Match Linux dce_aux.c get_channel_status: check HPD disconnect (bit 9) and RX timeout (bits [7:4]).
	if (sts & 0x200u) { s.lastFault = kDisconnected; return -1; }
	if (sts & 0xf0u)  { s.lastFault = kTimeout;      return -1; }

	const uint32_t replyCount = (sts >> 24) & 0x1fu;
	if (replyCount == 0u || replyCount > 17u) {
		s.lastFault = kIoError;
		return -1;
	}
	// Reset read FIFO pointer + read reply command byte.
	uint32_t word = 0u;
	if (!sessionWr(s, kAuxRegSwData, 0x80000001u) ||
	    !sessionRd(s, auxReg(s.inst, kAuxRegSwData), &word))
		return -1;

	const int code = static_cast<int>((word >> 12) & 0x0fu);
	if (code != 0) {
		s.lastFault = (code == 2 || code == 8) ? kDefer : kNack;
		return code;
	}
	const uint8_t payloadBytes = static_cast<uint8_t>(replyCount - 1u);
	if (!isWrite && rxData) {
		const uint8_t toCopy = (payloadBytes <= rxCap) ? payloadBytes : rxCap;
		for (i = 0u; i < toCopy; ++i) {
			if (!sessionRd(s, auxReg(s.inst, kAuxRegSwData), &word)) return -1;
			rxData[i] = static_cast<uint8_t>((word >> 8) & 0xffu);
		}
		if (rxGot) *rxGot = toCopy;
	}
	s.lastFault = kOk;
	return 0;
}

constexpr uint8_t kAuxI2cWrite = 0x00u;
constexpr uint8_t kAuxI2cWriteStatusUpdate = 0x20u;
constexpr uint8_t kAuxI2cMot = 0x40u;

inline int auxXferWithDefer(Session &s, uint8_t action, uint32_t address,
                            const uint8_t *txData, uint8_t len,
                            uint8_t *rxData, uint8_t rxCap, uint8_t *rxGot) {
	// DP 2.0 2.11.2: retry a deferring sink at least 7 times and for at least 50 ms.
	const uint64_t startUs = s.io.nowUs(s.io.cookie);
	for (uint32_t retry = 0u; retry < 200u; ++retry) {
		const int rc = auxXferOnce(s, action, address, txData, len, rxData, rxCap, rxGot);
		if (rc == 0) return 0;
		if (rc != 2 && rc != 8) return rc;
		// The sink has the bytes and is still putting them on its I2C bus. Sending them again
		// would write them twice, so ask how the write is going instead.
		if (rc == 8 && len > 0u && (action & ~kAuxI2cMot) == kAuxI2cWrite) {
			action = static_cast<uint8_t>((action & kAuxI2cMot) | kAuxI2cWriteStatusUpdate);
			txData = nullptr;
			len = 0u;
		}
		if (retry >= 6u && s.io.nowUs(s.io.cookie) - startUs >= 50000ULL) break;
		s.io.delayUs(s.io.cookie, 500u);
	}
	s.lastFault = kDefer;
	return 8;
}

inline uint32_t readEdidBlockOverAux(Session &s, uint32_t blockIdx, uint8_t out[128]) {
	if (!out || blockIdx >= rdna4edidmodes::MaxBlocks) return kInvalid;

	for (uint32_t attempt = 0u; attempt < 3u; ++attempt) {
		uint8_t buf[128] {};
		bool ok = true;

		// VESA E-DDC: write segment pointer to I2C 0x30 for blocks >= 2 (MOT=1).
		if (blockIdx >= 2u) {
			const uint8_t seg = static_cast<uint8_t>(blockIdx >> 1);
			if (auxXferWithDefer(s, 0x40u, 0x30u, &seg, 1u, nullptr, 0u, nullptr) != 0) {
				ok = false;
			}
		}
		// Write byte offset inside the 256-byte segment to I2C 0x50 (MOT=1).
		if (ok) {
			const uint8_t off = static_cast<uint8_t>((blockIdx & 1u) * 128u);
			if (auxXferWithDefer(s, 0x40u, 0x50u, &off, 1u, nullptr, 0u, nullptr) != 0) {
				ok = false;
			}
		}
		// Read 128 bytes in <=16-byte chunks, handling short I2C-over-AUX replies cleanly.
		size_t pos = 0u;
		uint32_t emptyReads = 0u;
		while (ok && pos < 128u) {
			const uint8_t want = static_cast<uint8_t>((128u - pos > 16u) ? 16u : (128u - pos));
			uint8_t got = 0u;
			if (auxXferWithDefer(s, 0x50u, 0x50u, nullptr, want, buf + pos, want, &got) != 0) {
				ok = false;
				break;
			}
			if (got == 0u) {
				if (++emptyReads >= 4u) {
					s.lastFault = kIoError;
					ok = false;
					break;
				}
				s.io.delayUs(s.io.cookie, 500u);
				continue;
			}
			emptyReads = 0u;
			pos += got;
		}
		// Always issue 0-byte I2C-over-AUX STOP (MOT=0) so the monitor releases its I2C bus,
		// preserving any prior read fault and diagnostics.
		const uint32_t priorFault = s.lastFault;
		const AuxDiag priorDiag = s.diag;
		(void)auxXferWithDefer(s, 0x10u, 0x50u, nullptr, 0u, nullptr, 0u, nullptr);
		if (!ok) {
			s.lastFault = priorFault;
			s.diag = priorDiag;
		}

		if (ok && pos == 128u) {
			const bool valid = (blockIdx == 0u) ? rdna4edidmodes::baseBlockValid(buf)
			                                    : rdna4edidmodes::blockChecksumOk(buf);
			if (valid) {
				memcpy(out, buf, 128u);
				return kOk;
			}
			s.lastFault = kChecksum;
		}
		if (attempt != 2u) s.io.delayUs(s.io.cookie, 2000u);
	}
	return s.lastFault ? s.lastFault : kChecksum;
}

inline uint32_t readEdidOverAux(const Io &io, uint32_t auxInst, uint32_t hpdIdx,
                                uint8_t *outBuf, size_t maxBlocks, size_t *outLen,
                                bool *outExtWrapped = nullptr, AuxDiag *outDiag = nullptr) {
	if (outLen) *outLen = 0u;
	if (outExtWrapped) *outExtWrapped = false;
	if (outDiag) *outDiag = AuxDiag {};
	if (!outBuf || maxBlocks == 0u) return kInvalid;
	if (maxBlocks > rdna4edidmodes::MaxBlocks) maxBlocks = rdna4edidmodes::MaxBlocks;

	Session s {};
	s.io = io;
	s.inst = auxInst;
	s.hpd = hpdIdx;
	// 400 ms bounded total budget for up to 8 blocks (including HF-EEODB) + retries.
	const uint32_t beginRc = auxBegin(s, 400000u);
	if (beginRc != kOk) {
		if (outDiag) *outDiag = s.diag;
		auxEnd(s);
		return beginRc;
	}

	uint32_t rc = readEdidBlockOverAux(s, 0u, outBuf);
	if (rc != kOk) {
		if (outDiag) *outDiag = s.diag;
		auxEnd(s);
		return rc;
	}

	size_t totalBlocks = 1u;
	size_t declaredExt = outBuf[126];
	if (declaredExt > maxBlocks - 1u) declaredExt = maxBlocks - 1u;

	for (size_t b = 1u; b <= declaredExt; ++b) {
		uint8_t *dst = outBuf + b * rdna4edidmodes::BlockSize;
		const uint32_t extRc = readEdidBlockOverAux(s, static_cast<uint32_t>(b), dst);
		if (extRc != kOk) break;
		// Guard against sinks that ignore segment 0x30 and repeat block 0 for block 2.
		if (b >= 2u && rdna4edidmodes::baseBlockValid(dst) &&
		    memcmp(dst, outBuf, rdna4edidmodes::BlockSize) == 0) {
			if (outExtWrapped) *outExtWrapped = true;
			break;
		}
		totalBlocks = b + 1u;
		// Honor CTA-861-H HF-EEODB (0x78) override in Block 1 so >2-block EDIDs are read completely.
		if (b == 1u) {
			const size_t eeodb = rdna4edidmodes::hfEeodbExtCount(dst);
			if (eeodb > declaredExt) {
				declaredExt = (eeodb > maxBlocks - 1u) ? (maxBlocks - 1u) : eeodb;
			}
		}
	}

	if (outDiag) *outDiag = s.diag;
	auxEnd(s);
	if (outLen) *outLen = totalBlocks * rdna4edidmodes::BlockSize;
	return kOk;
}

inline bool readDpcdBytes(Session &s, uint32_t addr, uint8_t *out, uint8_t len) {
	uint8_t got = 0u;
	return auxXferWithDefer(s, 0x90u, addr, nullptr, len, out, len, &got) == 0 && got == len;
}

inline bool writeDpcdBytes(Session &s, uint32_t addr, const uint8_t *data, uint8_t len) {
	return auxXferWithDefer(s, 0x80u, addr, data, len, nullptr, 0u, nullptr) == 0;
}

inline bool dpcdRead(const Io &io, uint32_t auxInst, uint32_t hpdIdx,
                     uint32_t addr, uint8_t *out, size_t len) {
	if (!out || len == 0u) return false;
	Session s {};
	s.io = io;
	s.inst = auxInst;
	s.hpd = hpdIdx;
	if (auxBegin(s, 100000u) != kOk) {
		auxEnd(s);
		return false;
	}
	bool ok = true;
	for (size_t pos = 0u; pos < len; ) {
		const uint8_t chunk = (len - pos > 16u) ? 16u : static_cast<uint8_t>(len - pos);
		if (!readDpcdBytes(s, addr + static_cast<uint32_t>(pos), out + pos, chunk)) {
			ok = false;
			break;
		}
		pos += chunk;
	}
	auxEnd(s);
	return ok;
}

inline bool dpcdWrite(const Io &io, uint32_t auxInst, uint32_t hpdIdx,
                      uint32_t addr, const uint8_t *data, size_t len) {
	if (!data || len == 0u) return false;
	Session s {};
	s.io = io;
	s.inst = auxInst;
	s.hpd = hpdIdx;
	if (auxBegin(s, 100000u) != kOk) {
		auxEnd(s);
		return false;
	}
	bool ok = true;
	for (size_t pos = 0u; pos < len; ) {
		const uint8_t chunk = (len - pos > 16u) ? 16u : static_cast<uint8_t>(len - pos);
		if (!writeDpcdBytes(s, addr + static_cast<uint32_t>(pos), data + pos, chunk)) {
			ok = false;
			break;
		}
		pos += chunk;
	}
	auxEnd(s);
	return ok;
}

inline uint32_t readDpcdCaps(const Io &io, uint32_t auxInst, uint32_t hpdIdx, DpcdCaps *out) {
	if (!out) return kInvalid;
	*out = DpcdCaps {};
	if (auxInst < 6u) out->boardMaxMbps = __atomic_load_n(&gBoardDpMaxMbps[auxInst], __ATOMIC_ACQUIRE);

	Session s {};
	s.io = io;
	s.inst = auxInst;
	s.hpd = hpdIdx;
	const uint32_t beginRc = auxBegin(s, 100000u);
	if (beginRc != kOk) {
		auxEnd(s);
		return beginRc;
	}

	uint8_t rev[16] {};
	if (!readDpcdBytes(s, 0x0000u, rev, 16u)) {
		auxEnd(s);
		return s.lastFault ? s.lastFault : kIoError;
	}
	out->valid = true;
	out->dpcdRev = rev[0];
	out->maxLinkRate = rev[1];
	out->maxLaneCount = rev[2] & 0x1fu;
	out->tps3Supported = (rev[2] & 0x40u) != 0u;
	out->enhancedFraming = (rev[2] & 0x80u) != 0u;
	out->maxDownspread = rev[3];
	out->tps4Supported = (rev[3] & 0x80u) != 0u;
	out->downstreamPortPresent = (rev[5] & 0x01u) != 0u;
	out->downstreamPortType = static_cast<uint8_t>((rev[5] >> 1) & 0x03u);
	out->downstreamFormatConv = (rev[5] & 0x08u) != 0u;
	out->downstreamDetailedCap = (rev[5] & 0x10u) != 0u;
	out->codingCap = rev[6];
	out->downstreamPortCount = rev[7] & 0x0fu;
	out->msaTimingParIgnore = (rev[7] & 0x40u) != 0u;
	out->trainingAuxRdInt = rev[14] & 0x7fu;
	out->extCapPresent = (rev[14] & 0x80u) != 0u ? 1u : 0u;

	if (out->downstreamPortPresent) {
		uint8_t dfpRaw[4] {};
		const uint8_t dfpLen = out->downstreamDetailedCap ? 4u : 1u;
		if (readDpcdBytes(s, 0x0080u, dfpRaw, dfpLen)) {
			decodeDfpCaps(out, dfpRaw, out->downstreamDetailedCap);
		}
	}

	uint8_t fec = 0u;
	if (readDpcdBytes(s, 0x0090u, &fec, 1u)) {
		out->fecCap = fec;
	}
	uint8_t mstm = 0u;
	if (readDpcdBytes(s, 0x0021u, &mstm, 1u)) {
		out->mstmCtrl = mstm;
	}

	uint8_t cfg[16] {};
	if (readDpcdBytes(s, 0x0100u, cfg, 16u)) {
		out->curLinkBwSet = cfg[0];
		out->curLaneCountSet = cfg[1] & 0x1fu;
		out->curCodingSet = cfg[8];
	}
	uint8_t dscEn = 0u;
	if (readDpcdBytes(s, 0x0160u, &dscEn, 1u)) {
		out->curDscEnable = dscEn;
	}
	uint8_t sinkCnt = 0u;
	if (readDpcdBytes(s, 0x0200u, &sinkCnt, 1u)) {
		out->sinkCountValid = true;
		out->sinkCountRaw = sinkCnt;
		out->sinkCount = parseDpcdSinkCount(sinkCnt);
	}
	if (readDpcdBytes(s, 0x0202u, out->laneStatus, 6u)) {
		out->sinkStatus = out->laneStatus[3]; // 0x0205 DP_SINK_STATUS
	}

	uint8_t dsc[16] {};
	if (readDpcdBytes(s, 0x0060u, dsc, 16u)) {
		out->dscSupported = (dsc[0] & 1u) != 0u;
		out->dscRev = dsc[1];
		out->dscRcBufBlkSize = dsc[2];
		out->dscRcBufSize = dsc[3];
		out->dscSliceCap1 = dsc[4];
		out->dscLineBufDepth = dsc[5];
		out->dscBlockPred = dsc[6];
		out->dscColorFormatCap = dsc[9];
		out->dscColorDepthCap = dsc[10];
		out->dscPeakThroughput0 = dsc[11];
		out->dscMaxSliceWidth = dsc[12];
		out->dscSliceCap2 = dsc[13];
		out->dscMinBppInc = dsc[15];
	}

	uint8_t effectiveRev = out->dpcdRev;
	if (out->extCapPresent) {
		uint8_t ext[16] {};
		if (readDpcdBytes(s, 0x2200u, ext, 16u)) {
			out->extDpcdRev = ext[0];
			if (ext[0] != 0xffu && ext[0] > effectiveRev) effectiveRev = ext[0];
			out->extMaxLinkRate = ext[1];
			out->extMaxLaneCountRaw = ext[2];
			out->extMaxLaneCount = ext[2] & 0x1fu;
			// The extended block replaces the legacy one: a sink may list TPS4 only here.
			if (ext[0] != 0u && ext[0] != 0xffu && ext[0] >= out->dpcdRev) {
				out->tps3Supported = (ext[2] & 0x40u) != 0u;
				out->enhancedFraming = (ext[2] & 0x80u) != 0u;
				out->maxDownspread = ext[3];
				out->tps4Supported = (ext[3] & 0x80u) != 0u;
			}
			if ((ext[7] & 0x40u) != 0u) out->msaTimingParIgnore = true;
		}
		uint8_t feat = 0u;
		if (readDpcdBytes(s, 0x2210u, &feat, 1u)) {
			out->dprxFeature = feat;
		}
		// Only read 0x2215..0x2217 when extended receiver capabilities (0x000E[7]) are present.
		uint8_t uhbr = 0u;
		if (readDpcdBytes(s, 0x2215u, &uhbr, 1u)) {
			out->uhbrValid = true;
			out->uhbrRates = uhbr;
		}
		uint8_t uhbrRdInt = 0u;
		if (readDpcdBytes(s, 0x2216u, &uhbrRdInt, 1u)) {
			out->uhbrAuxRdInt = uhbrRdInt;
		}
		uint8_t cable = 0u;
		if (readDpcdBytes(s, 0x2217u, &cable, 1u)) {
			out->cableAttributes = cable;
		}
	}
	if (effectiveRev >= 0x13u) {
		uint8_t featCont1 = 0u;
		if (readDpcdBytes(s, 0x2214u, &featCont1, 1u)) {
			out->adaptiveSyncSdpSupported = (featCont1 & 0x01u) != 0u;
		}
	}
	// Probe LTTPR repeater capabilities (0xF0000..0xF0007) on DP 1.4+ sinks for UHBR intersection & CDS timeouts.
	if (effectiveRev >= 0x14u) {
		uint8_t lttpr[8] {};
		if (readDpcdBytes(s, 0xF0000u, lttpr, 8u)) {
			const uint8_t cnt = parseLttprRepeaterCount(lttpr[2]);
			if (lttpr[0] >= 0x14u && lttpr[0] != 0xffu && cnt >= 1u && cnt <= 8u) {
				out->lttprPresent = true;
				out->lttprRev = lttpr[0];
				out->lttprMaxLinkRate = lttpr[1];
				out->lttprRepeaterCount = cnt;
				out->lttprMode = lttpr[3];
				out->lttprMaxLaneCount = lttpr[4] & 0x1fu;
				out->lttprCodingCap = lttpr[6];
				out->lttprUhbrRates = lttpr[7];
			}
		}
	}

	auxEnd(s);
	return kOk;
}

// Extract ASCII monitor name from EDID 0xFC descriptor for logging.
inline void extractMonitorName(const uint8_t *edid, size_t len, char out[14]) {
	out[0] = '\0';
	if (!edid || len < rdna4edidmodes::BlockSize || !rdna4edidmodes::baseBlockValid(edid)) return;
	for (size_t i = 0u; i < 4u; ++i) {
		const uint8_t *d = edid + 54u + i * 18u;
		if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xfcu && d[4] == 0u) {
			size_t n = 0u;
			for (size_t j = 0u; j < 13u; ++j) {
				const uint8_t c = d[5u + j];
				if (c == 0x0au || c == 0x00u) break;
				out[n++] = (c >= 0x20u && c <= 0x7eu) ? static_cast<char>(c) : '?';
			}
			while (n > 0u && out[n - 1u] == ' ') --n;
			out[n] = '\0';
			return;
		}
	}
}

}  // namespace rdna4aux
