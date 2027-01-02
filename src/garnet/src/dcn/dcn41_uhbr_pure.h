// dcn41_uhbr_pure.h — Pure DCN 4.01 (Navi 44 / Navi 48) DisplayPort 2.0/2.1 UHBR
// (128b/132b: UHBR10 / UHBR13.5 / UHBR20) HPO link/stream encoder, DCCG clock
// management, DP 2.0 Section 3.5.2.16.1 link training state machine, SST MST-framed
// payload allocation (SAT/ACT/VC_RATE X.Y), VPG5..8 packet upload, and DIO<->HPO transitions.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "dp_edid_aux.h"
#include "edid_modes_pure.h"

namespace rdna4uhbr {

// Boot-arg `garnet-uhbr` (default ON unless explicitly set to 0 for triage).
inline bool boot_arg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// Boot-arg `garnet-dp-dsc` (default ON unless explicitly set to 0 for triage).
constexpr bool dp_dsc_boot_arg_enabled(bool present, uint32_t value) {
	return !present || value != 0u;
}

// ---- Verified DCN 4.01 (DMU segments 1, 2, 3) register offsets & fields ----
// DMU Segment 1 (DCCG HPO clocks)
constexpr uint32_t kSeg1DpstreamclkCntl       = 0x004au; // [i*4 +: 3]=SRC_SEL, [i*4+3]=EN
constexpr uint32_t kSeg1Symclk32SeCntl        = 0x0065u; // [i*4 +: 3]=SRC_SEL, [i*4+3]=EN
constexpr uint32_t kSeg1Symclk32LeCntl        = 0x0066u; // [i*4 +: 3]=SRC_SEL, [i*4+3]=EN
constexpr uint32_t kSeg1DtbclkPCntl           = 0x0068u; // [i*3 +: 2]=SRC_SEL, [i*3+2]=EN
constexpr uint32_t kSeg1DccgGateDisCntl5      = 0x0069u; // DTBCLK_P[0..3], DPSTREAMCLK{i}_ROOT/GATE
constexpr uint32_t kSeg1DccgGateDisCntl2      = 0x007cu; // PHY{A..D}SYMCLK_ROOT_GATE_DISABLE [24..27]

// DMU Segment 2 (DCCG PHY clock, OTG mux, HPO Stream/Link/VPG5..8/APG0..3)
constexpr uint32_t kSeg2PhyASymclkCntl        = 0x0052u; // + phy (0..3): EN[0], SRC_SEL[5:4] (2=PHYD32CLK)
constexpr uint32_t kSeg2DccgGateDisCntl3      = 0x005au; // SYMCLK32_SE{i} [8+2i,9+2i], LE{i} [20+2i,21+2i]
constexpr uint32_t kSeg2Otg0Control           = 0x1b43u; // + otg * 0x80: OTG_OUT_MUX[21:20]
constexpr uint32_t kSeg2OtgStride             = 0x0080u;
constexpr uint32_t kSeg2HpdStatus0            = 0x175au; // + hpd * 0x8
constexpr uint32_t kSeg2HpdStride             = 0x0008u;

constexpr uint32_t kSeg2HpoStride             = 0x00d4u; // uniform stride for HPO inst 0..3
constexpr uint32_t kSeg2DpStreamEnc0ClkCntl   = 0x3623u; // CLOCK_EN[0]
constexpr uint32_t kSeg2DpStreamEnc0InputMux  = 0x3624u; // PIXEL_STREAM_SOURCE_SEL[2:0]
constexpr uint32_t kSeg2DpStreamEnc0AudioCntl = 0x3625u; // AUDIO_STREAM_SOURCE_SEL[2:0]
constexpr uint32_t kSeg2DpStreamEnc0RampFifo0 = 0x3626u; // ENABLE[0], RESET[4], RESET_DONE[20]
constexpr uint32_t kSeg2Apg0Control           = 0x3630u; // APG_RESET[1], APG_RESET_DONE[2]
constexpr uint32_t kSeg2Apg0Control2          = 0x3631u; // APG_ENABLE[0]
constexpr uint32_t kSeg2Apg0PacketControl     = 0x3633u; // APG_AUDIO_INFO_SOURCE[2]
constexpr uint32_t kSeg2Apg0MemPwr            = 0x3644u; // MEM_PWR_DIS[0], FORCE[5:4], STATE[9:8]
constexpr uint32_t kSeg2Vpg5AccessCtrl        = 0x3651u; // VPG5..8 (+ inst * 0xd4)
constexpr uint32_t kSeg2Vpg5Data              = 0x3652u;
constexpr uint32_t kSeg2Vpg5FrameUpdate       = 0x3653u;
constexpr uint32_t kSeg2Vpg5ImmUpdate         = 0x3654u;
constexpr uint32_t kSeg2Vpg5Status            = 0x3655u;
constexpr uint32_t kSeg2Vpg5MemPwr            = 0x3656u;
constexpr uint32_t kSeg2DpSym32Enc0Control    = 0x365du; // ENABLE[0], RESET[4], RESET_DONE[8]
constexpr uint32_t kSeg2DpSym32Enc0VidFifo    = 0x365eu; // ENABLE[0], RESET[4], RESET_DONE[8]
constexpr uint32_t kSeg2DpSym32Enc0MsaDb      = 0x365fu; // MSA_DOUBLE_BUFFER_ENABLE[0]
constexpr uint32_t kSeg2DpSym32Enc0PixFmtDb   = 0x3660u; // PIXEL_FORMAT_DOUBLE_BUFFER_ENABLE[0]
constexpr uint32_t kSeg2DpSym32Enc0PixFmt     = 0x3661u; // COMP[0], ENC[5:4], DEPTH[9:8]
constexpr uint32_t kSeg2DpSym32Enc0VidMsa0    = 0x3662u; // MSA0..MSA8 (0x3662..0x366a)
constexpr uint32_t kSeg2DpSym32Enc0HblankCntl = 0x366bu; // HBLANK_MINIMUM_SYMBOL_WIDTH[15:0]
constexpr uint32_t kSeg2DpSym32Enc0SdpGsp0    = 0x366cu; // + slot (0..14)
constexpr uint32_t kSeg2DpSym32Enc0SdpCntl    = 0x367bu; // SDP_STREAM_ENABLE[0]
constexpr uint32_t kSeg2DpSym32Enc0SdpAudio0  = 0x367cu; // ASP[0], ATP[1], AIP[2], ACM[3]
constexpr uint32_t kSeg2DpSym32Enc0VidCrc     = 0x3687u; // CRC_ENABLE[0], CONT_MODE[4]; results follow
constexpr uint32_t kSeg2DpSym32Enc0VidVbid    = 0x3684u; // SOF_REF[0], LINE_NUMBER[31:16]
constexpr uint32_t kSeg2DpSym32Enc0VidStream  = 0x3685u; // ENABLE[0], DIS_DEFER[5:4], STATUS[8]
constexpr uint32_t kSeg2DpLinkEnc0ClkCntl     = 0x369fu; // DP_LINK_ENC_CLOCK_EN[0]
constexpr uint32_t kSeg2DpDphySym320Control   = 0x36b4u; // EN[0], RST[1], PRECODER[2], MODE[5:4], LANES[9:8]
constexpr uint32_t kSeg2DpDphySym320Status    = 0x36b5u; // STATUS[0], RATE_PEND[12], SAT_PEND[17:16]
constexpr uint32_t kSeg2DpDphySym320SatUpdate = 0x36b8u; // SAT_UPDATE[1:0] (1=with ACT)
constexpr uint32_t kSeg2DpDphySym320VcRate0   = 0x36b9u; // + vc (0..3): Y[24:0], X[31:25]
constexpr uint32_t kSeg2DpDphySym320SatVc0    = 0x36bfu; // + vc (0..3): SRC[2:0], SLOTS[14:8]
constexpr uint32_t kSeg2DpDphySym320TpConfig  = 0x36d4u;

// DMU Segment 3 (HPO TOP & Stream Mapper)
constexpr uint32_t kSeg3HpoTopClkCntl         = 0x0e43u; // DISP[1:0], DPSTREAM[17:16], SE[19:18], LE[21:20]
// DISPCLK [1:0], SOCCLK [5:4], DPSTREAMCLK [17:16], SYMCLK32_SE [19:18], SYMCLK32_LE [21:20].
constexpr uint32_t kHpoTopClkUngateMask       = 0x003f0033u;
constexpr uint32_t kSeg3HpoTopHwCntl          = 0x0e44u; // HPO_IO_EN[0]
constexpr uint32_t kSeg3DpStreamMapper0       = 0x0e56u; // + se (0..5): DP_STREAM_LINK_TARGET[2:0]

// DP_DPHY_SYM32_CONTROL.MODE values
constexpr uint32_t kDphyModeTps1              = 0u;
constexpr uint32_t kDphyModeTps2              = 1u;
constexpr uint32_t kDphyModeActive            = 2u;
constexpr uint32_t kDphyModeTestPattern       = 3u;

// OTG_CONTROL.OTG_OUT_MUX values
constexpr uint32_t kOtgOutMuxDio              = 0u;
constexpr uint32_t kOtgOutMuxHpoDp            = 2u;

// DPCD addresses for 128b/132b LT and SST MST-framed payload allocation
constexpr uint32_t kDpcdMstmCtrl              = 0x0111u; // 0x0021 is the read-only MSTM_CAP
constexpr uint32_t kDpcdLinkBwSet             = 0x0100u;
constexpr uint32_t kDpcdLaneCountSet          = 0x0101u;
constexpr uint32_t kDpcdTrainingPatternSet    = 0x0102u;
constexpr uint32_t kDpcdSinkPower             = 0x0600u; // 1 = D0, 2 = D3
constexpr uint32_t kDpcdTrainingLane0Set      = 0x0103u;
constexpr uint32_t kDpcdDownspreadCtrl        = 0x0107u;
constexpr uint32_t kDpcdMainLinkChannelCoding = 0x0108u;
constexpr uint32_t kDpcdPayloadAllocateSet    = 0x01C0u;
constexpr uint32_t kDpcdLane01Status          = 0x0202u;
constexpr uint32_t kDpcdSinkStatus            = 0x0205u;
constexpr uint32_t kDpcdPayloadTableUpdate    = 0x02C0u;
constexpr uint32_t kDpcdUhbrAuxRdInt          = 0x2216u;
constexpr uint32_t kDpcdPhyRepeaterMode       = 0xF0003u;

constexpr uint8_t  kDpCoding8b10b             = 0x01u;
constexpr uint8_t  kDpCoding128b132b          = 0x02u;
constexpr uint8_t  kDpTp128b132bDisable       = 0x00u;
constexpr uint8_t  kDpTp128b132bTps1          = 0x01u;
constexpr uint8_t  kDpTp128b132bTps2          = 0x02u;
constexpr uint8_t  kDpTp128b132bTps2Cds       = 0x03u; // not 7, that is 8b/10b TPS4
constexpr uint8_t  kLttprModeNonTransparent   = 0xAAu;
constexpr uint8_t  kLttprModeTransparent      = 0x55u;

// Bounded non-blocking timing constants (DP 2.0 Section 3.5.2.16.1)
constexpr uint32_t kMaxEqLoops                = 20u;
constexpr uint32_t kEqPollStepUs              = 2500u;
constexpr uint32_t kEqWaitLimitUs             = 400000u;
constexpr uint32_t kCdsPollStepUs             = 2500u;
constexpr uint32_t kCdsPerHopWaitUs           = 20000u;
constexpr uint32_t kDefaultTrainBudgetUs      = 600000u;

struct HpoHw {
	void *cookie;
	uint32_t (*rdSeg)(void *cookie, uint32_t segIdx, uint32_t off);
	bool (*wrSeg)(void *cookie, uint32_t segIdx, uint32_t off, uint32_t val);
	void (*delayUs)(void *cookie, uint32_t us);
	rdna4aux::Io auxIo;
	// action: 1=ENABLE, 2=DISABLE, 3=SET_TX_FFE; ffePreset: 0..15; hpoInstance: 0..3.
	bool (*phyControl)(void *cookie, uint32_t action, uint8_t rateCode, uint8_t lanes,
	                   uint8_t ffePreset, uint8_t hpoInstance);
};

struct PayloadPlan {
	bool valid { false };
	uint32_t slots { 0u }; // Integer allocated MTP payload slots [1..63]
	uint32_t x { 0u };     // STREAM_VC_RATE_X (integer part of avg slots/MTP)
	uint32_t y { 0u };     // STREAM_VC_RATE_Y (25-bit fractional part, ceiling-rounded)
};

enum TrainStatus : uint32_t {
	kTrainOk = 0u,
	kTrainInvalid = 1u,
	kTrainUnsupported = 2u,
	kTrainAuxDead = 3u,
	kTrainDisconnected = 4u,
	kTrainPhyFailed = 5u,
	kTrainEqFailed = 6u,
	kTrainLtFailed = 7u,
	kTrainEqTimeout = 8u,
	kTrainCdsTimeout = 9u,
	kTrainBudgetExceeded = 10u,
	kTrainPayloadFailed = 11u,
};

struct TrainResult {
	uint8_t sinkStatus[6] {}; // last DPCD 0x0202..0x0207
	TrainStatus status { kTrainInvalid };
	uint8_t finalFfePreset { 0u };
	uint32_t eqLoops { 0u };
	bool eqDone { false };
	bool cdsDone { false };
	bool auxDead { false };
	uint8_t phyStep { 0u }; // 1 stream clocks, 2 transmitter, 3 symbol clock + link encoder, 4 PHY up
};

namespace detail {

inline bool updSeg(const HpoHw &hw, uint32_t seg, uint32_t off, uint32_t mask, uint32_t val) {
	if (!hw.rdSeg || !hw.wrSeg) return false;
	const uint32_t cur = hw.rdSeg(hw.cookie, seg, off);
	if (cur == 0xffffffffu) return false;
	return hw.wrSeg(hw.cookie, seg, off, (cur & ~mask) | (val & mask));
}

// DP_DPHY_SYM32_STATUS of the link encoder at `off`: up to 1 ms, reads only. The encoder clock must run.
inline bool waitDphyStatus(const HpoHw &hw, uint32_t off, uint32_t mask, uint32_t want) {
	for (uint32_t i = 0u; i < 100u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpDphySym320Status + off);
		if (v == 0xffffffffu) return false;
		if ((v & mask) == want) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	return false;
}

inline bool hpdConnected(const HpoHw &hw, uint32_t hpd) {
	if (!hw.rdSeg || hpd >= 4u) return false;
	const uint32_t hs = hw.rdSeg(hw.cookie, 2u, kSeg2HpdStatus0 + hpd * kSeg2HpdStride);
	return hs != 0xffffffffu && (hs & 0x12u) == 0x12u;
}

inline uint64_t nowUs(const HpoHw &hw) {
	return hw.auxIo.nowUs ? hw.auxIo.nowUs(hw.auxIo.cookie) : 0ULL;
}

inline bool budgetExpired(const HpoHw &hw, uint64_t deadlineUs) {
	if (deadlineUs == 0ULL || !hw.auxIo.nowUs) return false;
	return hw.auxIo.nowUs(hw.auxIo.cookie) >= deadlineUs;
}

inline void sleepBounded(const HpoHw &hw, uint32_t us, uint64_t deadlineUs) {
	if (!hw.delayUs || us == 0u) return;
	if (deadlineUs != 0ULL && hw.auxIo.nowUs) {
		const uint64_t now = hw.auxIo.nowUs(hw.auxIo.cookie);
		if (now >= deadlineUs) return;
		const uint64_t rem = deadlineUs - now;
		if (us > rem) us = static_cast<uint32_t>(rem);
	}
	if (us > 0u) hw.delayUs(hw.cookie, us);
}

inline bool lanesHaveBit(const uint8_t laneStatus[6], uint8_t lanes, uint8_t bitMask) {
	for (uint8_t lane = 0u; lane < lanes; ++lane) {
		const uint8_t bits = static_cast<uint8_t>((laneStatus[lane / 2u] >> (4u * (lane % 2u))) & 0x0fu);
		if ((bits & bitMask) == 0u) return false;
	}
	return true;
}

// Extract unified TX FFE preset (0..15) from DPCD 0x0206..0x0207 (laneStatus[4..5]).
inline uint8_t extractFfePreset(const uint8_t laneStatus[6], uint8_t lanes) {
	uint8_t preset = 0u;
	for (uint8_t lane = 0u; lane < lanes; ++lane) {
		const uint8_t req = static_cast<uint8_t>((laneStatus[4u + (lane / 2u)] >> (4u * (lane % 2u))) & 0x0fu);
		if (req > preset) preset = req;
	}
	return preset & 0x0fu;
}

}  // namespace detail

// Compute 128b/132b SST-over-MST MTP slot count [1..63] and fixed-point VC_RATE X.Y (25-bit Y).
// Pure 64-bit integer arithmetic (no __uint128 division; safe under -mkernel):
// effKbps <= ~77.4M (<2^27), so rem < 2^27 and (rem << 25) < 2^52 << 2^64.
inline PayloadPlan computeUhbrPayloadSlots(uint64_t requiredKbps, uint8_t rateCode, uint8_t lanes) {
	PayloadPlan p {};
	const uint64_t effKbps = rdna4aux::payloadKbps128b132b(rateCode, lanes);
	if (requiredKbps == 0ULL || effKbps == 0ULL || requiredKbps > effKbps) return p;

	const uint64_t num = requiredKbps * 64ULL;
	uint64_t x = num / effKbps;
	const uint64_t rem = num % effKbps;
	uint64_t y = ((rem << 25) + effKbps - 1ULL) / effKbps;
	if (y >= (1ULL << 25)) {
		x += 1ULL;
		y = 0ULL;
	}
	uint32_t slots = static_cast<uint32_t>(x + (y != 0ULL ? 1ULL : 0ULL));
	if (slots == 0u) slots = 1u;
	if (slots > 63u) return p;

	p.valid = true;
	p.slots = slots;
	p.x = static_cast<uint32_t>(x);
	p.y = static_cast<uint32_t>(y);
	return p;
}

// DP 2.1 2.6.4.1: 5300 ppm downspread plus 300 ppm reference clock tolerance.
constexpr uint64_t kUhbrSpreadMarginPermille = 1006ULL;

// Bandwidth a stream needs on a 128b/132b link: pixels plus end-of-chunk padding per DSC slice and
// line, or an active line rounded up to whole 128-bit symbols (dc_bandwidth_in_kbps_from_timing).
// The link itself runs up to 0.6 % below its nominal rate. Without both the throttled rate is too low and the pixel-to-symbol FIFO overflows.
inline uint64_t uhbrStreamKbps(const rdna4edidmodes::DetailedTiming &t, uint32_t bpc,
                               bool useDsc, uint32_t dscSlicesH, uint32_t dscBppX16) {
	const uint64_t bppX16 = useDsc ? dscBppX16 : bpc * 3ULL * 16ULL;
	uint64_t kbps = (t.pixelClockHz * bppX16 + 15999ULL) / 16000ULL;
	if (kbps == 0ULL || t.hTotal() == 0u || t.width == 0u) return kbps;
	if (useDsc) {
		const uint64_t lineHz = static_cast<uint64_t>(t.hTotal()) * 1000ULL;
		kbps += (dscSlicesH * 256ULL * t.pixelClockHz + lineHz - 1ULL) / lineHz;
	} else {
		const uint64_t lineBits = static_cast<uint64_t>(t.width) * bpc * 3ULL;
		const uint64_t symBits = ((lineBits + 127ULL) / 128ULL) * 128ULL;
		kbps = (kbps * symBits + lineBits - 1ULL) / lineBits;
	}
	return (kbps * kUhbrSpreadMarginPermille + 999ULL) / 1000ULL;
}

// Blanking symbols the stream's own share of the link carries (set_hpo_dp_hblank_min_symbol_width).
inline uint16_t computeHblankMinSymbolWidth(const rdna4edidmodes::DetailedTiming &t, uint64_t streamKbps) {
	if (t.pixelClockHz == 0ULL) return 0u;
	const uint64_t minSym = (static_cast<uint64_t>(t.hBlank) * streamKbps * 1000ULL) / (t.pixelClockHz * 128ULL);
	return static_cast<uint16_t>(minSym > 0xffffULL ? 0xffffULL : minSym);
}

// ---- DCCG HPO Clocks & HPO TOP Control ----
// SYMCLK32_SE/LE with EN=0 run from the reference clock and their encoders always answer. With EN=1 they
// need PHYD32CLK of a running PHY: one encoder access before that takes the GPU off the PCIe bus. So the
// order is startHpoStreamClocks -> transmitter on -> startHpoSymbolClocks, and the reverse on the way down.
inline bool stopHpoSymbolClocks(const HpoHw &hw, uint32_t se, uint32_t le) {
	if (se >= 4u || le >= 4u) return false;
	bool ok = detail::updSeg(hw, 1u, kSeg1Symclk32LeCntl, 0x0fu << (le * 4u), 0u);
	ok &= detail::updSeg(hw, 1u, kSeg1Symclk32SeCntl, 0x0fu << (se * 4u), 0u);
	return ok;
}

// Clocks that do not depend on the PHY. DTBCLK_P{otg} comes from DPREFCLK (0), the DP_DTO reference and the
// source an 8b/10b link uses too; nothing starts DTBCLK0 (2). DPSTREAMCLK{se} selects a DTBCLK_P by OTG.
inline bool startHpoStreamClocks(const HpoHw &hw, uint32_t otg, uint32_t se, uint32_t le) {
	if (otg >= 4u || se >= 4u || le >= 4u) return false;
	bool ok = stopHpoSymbolClocks(hw, se, le);
	ok &= detail::updSeg(hw, 3u, kSeg3HpoTopClkCntl, kHpoTopClkUngateMask, kHpoTopClkUngateMask);
	ok &= detail::updSeg(hw, 3u, kSeg3HpoTopHwCntl, 1u, 1u);
	const uint32_t gate5Mask = (1u << otg) | (3u << (6u + 2u * se));
	ok &= detail::updSeg(hw, 1u, kSeg1DccgGateDisCntl5, gate5Mask, gate5Mask);
	const uint32_t gate3Mask = (3u << (8u + 2u * se)) | (3u << (20u + 2u * le));
	ok &= detail::updSeg(hw, 2u, kSeg2DccgGateDisCntl3, gate3Mask, gate3Mask);
	const uint32_t dtbShift = otg * 3u;
	ok &= detail::updSeg(hw, 1u, kSeg1DtbclkPCntl, 7u << dtbShift, 4u << dtbShift);
	const uint32_t seShift = se * 4u;
	ok &= detail::updSeg(hw, 1u, kSeg1DpstreamclkCntl, 0x0fu << seShift, (otg | 8u) << seShift);
	return ok;
}

// Only after the transmitter runs at a 128b/132b rate. PHY{phy}SYMCLK belongs to the transmitter firmware.
inline bool startHpoSymbolClocks(const HpoHw &hw, uint32_t se, uint32_t le, uint32_t phy) {
	if (se >= 4u || le >= 4u || phy >= 4u) return false;
	bool ok = detail::updSeg(hw, 1u, kSeg1Symclk32LeCntl, 0x0fu << (le * 4u), (phy | 8u) << (le * 4u));
	ok &= detail::updSeg(hw, 1u, kSeg1Symclk32SeCntl, 0x0fu << (se * 4u), (phy | 8u) << (se * 4u));
	return ok;
}

// DTBCLK_P{otg} stays on: the 8b/10b link that takes over runs its DP_DTO from it.
// Keep DCCG_GATE_DISABLE_CNTL3/5 SYMCLK32 & DPSTREAMCLK root-gate disables ungated
// (matching DCN 4.01 root_clock_optimization=0): clearing them cuts refclk to idle
// HPO encoders so a later probe hangs the DCN fabric and drops the GPU off PCIe.
inline bool stopHpoStreamClocks(const HpoHw &hw, uint32_t se, uint32_t le) {
	if (se >= 4u || le >= 4u) return false;
	return detail::updSeg(hw, 1u, kSeg1DpstreamclkCntl, 0x0fu << (se * 4u), 0u);
}

inline bool mapHpoStreamToLink(const HpoHw &hw, uint32_t se, uint32_t le) {
	if (se >= 4u || le >= 4u) return false;
	return detail::updSeg(hw, 3u, kSeg3DpStreamMapper0 + se, 7u, le & 7u);
}

inline bool setOtgOutMux(const HpoHw &hw, uint32_t otg, uint32_t mux) {
	if (otg >= 4u || mux > 3u) return false;
	return detail::updSeg(hw, 2u, kSeg2Otg0Control + otg * kSeg2OtgStride, 3u << 20, mux << 20);
}

// ---- HPO Link Encoder Control ----
inline bool enableHpoLink(const HpoHw &hw, uint32_t le, uint8_t lanes) {
	if (le >= 4u || (lanes != 1u && lanes != 2u && lanes != 4u)) return false;
	const uint32_t off = le * kSeg2HpoStride;
	if (!detail::updSeg(hw, 2u, kSeg2DpLinkEnc0ClkCntl + off, 1u, 1u)) return false;
	// DP_LINK_ENC_CLOCK_ON_SYMCLK32 [4]: without it, the DPHY_SYM32 registers must not be touched.
	bool clockOn = false;
	for (uint32_t i = 0u; i < 100u && !clockOn; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpLinkEnc0ClkCntl + off);
		if (v == 0xffffffffu) return false;
		clockOn = (v & 0x10u) != 0u;
		if (!clockOn && hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	if (!clockOn) {
		(void)detail::updSeg(hw, 2u, kSeg2DpLinkEnc0ClkCntl + off, 1u, 0u);
		return false;
	}
	// Always reset: the transmitter firmware may hand the encoder over already enabled, and then it still
	// holds the scheduler state of the previous link.
	if (!detail::updSeg(hw, 2u, kSeg2DpDphySym320Control + off, 3u, 2u)) return false;
	(void)detail::waitDphyStatus(hw, off, 2u, 2u);
	if (!detail::updSeg(hw, 2u, kSeg2DpDphySym320Control + off, 2u, 0u)) return false;
	(void)detail::waitDphyStatus(hw, off, 2u, 0u);
	const uint32_t laneEnc = (lanes == 1u) ? 0u : (lanes == 2u ? 1u : 3u);
	return detail::updSeg(hw, 2u, kSeg2DpDphySym320Control + off, 0x305u,
	                      1u | (1u << 2) | (laneEnc << 8));
}

inline bool setHpoLinkMode(const HpoHw &hw, uint32_t le, uint32_t mode) {
	if (le >= 4u || mode > 3u) return false;
	return detail::updSeg(hw, 2u, kSeg2DpDphySym320Control + le * kSeg2HpoStride,
	                      3u << 4, mode << 4);
}

inline bool disableHpoLink(const HpoHw &hw, uint32_t le) {
	if (le >= 4u) return false;
	const uint32_t off = le * kSeg2HpoStride;
	const uint32_t clk = hw.rdSeg ? hw.rdSeg(hw.cookie, 2u, kSeg2DpLinkEnc0ClkCntl + off) : 0xffffffffu;
	if (clk == 0xffffffffu) return false;
	if ((clk & 1u) == 0u) return true; // never started
	bool ok = true;
	// DP_LINK_ENC_CLOCK_ON_SYMCLK32 [4]: without it, touching DPHY_SYM32 hangs the display fabric.
	if ((clk & 0x10u) != 0u) {
		ok &= detail::updSeg(hw, 2u, kSeg2DpDphySym320Control + off, 1u, 0u);
		// The encoder stops at a symbol boundary. Without its clock it would stay enabled.
		(void)detail::waitDphyStatus(hw, off, 1u, 0u);
	}
	ok &= detail::updSeg(hw, 2u, kSeg2DpLinkEnc0ClkCntl + off, 1u, 0u);
	return ok;
}

// ---- DP 2.0/2.1 Section 3.5.2.16.1 128b/132b Link Training State Machine ----
// Non-blocking: strictly honors monotonic `deadlineUs`, checks live HPD, fast-aborts on dead AUX,
// and derives every training wait from sink DPCD 0x2216 (never hardcoded sink delays).
__attribute__((noinline)) inline TrainResult trainUhbrLink(const HpoHw &hw, const rdna4aux::ActiveOutput &out,
                                 const rdna4aux::DpcdCaps &dpcd, uint8_t rateCode,
                                 uint8_t lanes, uint32_t se, uint32_t le,
                                 uint64_t deadlineUs = 0ULL) {
	TrainResult res {};
	if (!hw.rdSeg || !hw.wrSeg || !hw.delayUs || !hw.phyControl ||
	    !out.found || !out.isDp || !out.auxValid || out.otg >= 4u || se >= 4u || le >= 4u) {
		res.status = kTrainInvalid;
		return res;
	}
	if (!rdna4aux::dpcdSupportsUhbrRate(dpcd, rateCode) ||
	    (lanes != 1u && lanes != 2u && lanes != 4u)) {
		res.status = kTrainUnsupported;
		return res;
	}
	const uint32_t phy = (out.link < 4u) ? out.link : le;
	if (phy >= 4u) {
		res.status = kTrainInvalid;
		return res;
	}
	if (!detail::hpdConnected(hw, out.hpd)) {
		res.status = kTrainDisconnected;
		return res;
	}
	if (deadlineUs == 0ULL && hw.auxIo.nowUs) {
		deadlineUs = detail::nowUs(hw) + kDefaultTrainBudgetUs;
	}

	uint32_t auxErrs = 0u;
	auto auxWr = [&](uint32_t addr, const uint8_t *buf, size_t len) -> bool {
		if (rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, addr, buf, len)) {
			auxErrs = 0u;
			return true;
		}
		++auxErrs;
		return false;
	};
	auto auxRd = [&](uint32_t addr, uint8_t *buf, size_t len) -> bool {
		if (rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, addr, buf, len)) {
			auxErrs = 0u;
			return true;
		}
		++auxErrs;
		return false;
	};
	auto abortCleanup = [&](TrainStatus st) -> TrainResult {
		res.status = st;
		res.auxDead = (st == kTrainAuxDead || st == kTrainDisconnected);
		if (!res.auxDead) {
			const uint8_t tpOff = kDpTp128b132bDisable;
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdTrainingPatternSet, &tpOff, 1u);
		}
		return res;
	};

	// LTTPR non-transparent mode awareness before 128b/132b LT.
	const uint32_t lttprHops = dpcd.lttprPresent ? static_cast<uint32_t>(dpcd.lttprRepeaterCount) : 0u;
	if (dpcd.lttprPresent) {
		const uint8_t nt = kLttprModeNonTransparent;
		if (!auxWr(kDpcdPhyRepeaterMode, &nt, 1u) && auxErrs >= 2u) {
			return abortCleanup(kTrainAuxDead);
		}
	}

	// Stream clocks, then the PHY via DMUB (SIGNAL_TYPE_DISPLAY_PORT_MST), then its symbol clock and the encoder.
	res.phyStep = 1u;
	if (!startHpoStreamClocks(hw, out.otg, se, le)) return abortCleanup(kTrainPhyFailed);
	res.phyStep = 2u;
	if (!hw.phyControl(hw.cookie, 1u, rateCode, lanes, 0u, static_cast<uint8_t>(le))) {
		return abortCleanup(kTrainPhyFailed);
	}
	res.phyStep = 3u;
	if (!startHpoSymbolClocks(hw, se, le, phy) || !enableHpoLink(hw, le, lanes)) {
		(void)stopHpoSymbolClocks(hw, se, le);
		return abortCleanup(kTrainPhyFailed);
	}
	res.phyStep = 4u;

	// Write DPCD link configuration: 0x0108=0x02 (128b/132b), 0x0100=rate, 0x0101=lanes|ENHANCED, 0x0107=downspread.
	// One stream is not MST: MSTM_CTRL (0x0111) = 0, here and not next to the payload allocation.
	const uint8_t mstmOff = 0x00u;
	(void)auxWr(kDpcdMstmCtrl, &mstmOff, 1u);
	const uint8_t coding = kDpCoding128b132b;
	const uint8_t bwAndLanes[2] = { rateCode, static_cast<uint8_t>(lanes | 0x80u) };
	const uint8_t downspread = (dpcd.maxDownspread & 1u) ? 0x10u : 0x00u;
	if (!auxWr(kDpcdMainLinkChannelCoding, &coding, 1u) ||
	    !auxWr(kDpcdLinkBwSet, bwAndLanes, 2u) ||
	    !auxWr(kDpcdDownspreadCtrl, &downspread, 1u)) {
		return abortCleanup(kTrainAuxDead);
	}

	// Phase 1: 128b/132b TPS1
	(void)hw.wrSeg(hw.cookie, 2u, kSeg2DpDphySym320TpConfig + le * kSeg2HpoStride, 0u);
	(void)setHpoLinkMode(hw, le, kDphyModeTps1);
	const uint8_t tp1 = kDpTp128b132bTps1;
	if (!auxWr(kDpcdTrainingPatternSet, &tp1, 1u)) {
		return abortCleanup(kTrainAuxDead);
	}

	// Read DPCD 0x2216 wait interval + initial lane status / FFE request.
	uint8_t rdIntRaw = dpcd.uhbrAuxRdInt;
	(void)auxRd(kDpcdUhbrAuxRdInt, &rdIntRaw, 1u);
	uint32_t auxRdUs = rdna4aux::dpcdAuxRdIntervalUs128b132b(rdIntRaw);

	uint8_t (&laneSt)[6] = res.sinkStatus;
	if (!auxRd(kDpcdLane01Status, laneSt, 6u)) {
		return abortCleanup(kTrainAuxDead);
	}
	uint8_t ffePreset = detail::extractFfePreset(laneSt, lanes);

	// Phase 2: 128b/132b TPS2 + TX FFE preset negotiation loop (max 20 iterations)
	if (!hw.phyControl(hw.cookie, 3u, rateCode, lanes, ffePreset, static_cast<uint8_t>(le))) {
		return abortCleanup(kTrainPhyFailed);
	}
	(void)setHpoLinkMode(hw, le, kDphyModeTps2);

	// Burst-write 0x0102 (TPS2) + 0x0103..0x0106 (TX_FFE_PRESET_VALUE) in ONE AUX transaction.
	uint8_t tp2Burst[5] = { kDpTp128b132bTps2, ffePreset, ffePreset, ffePreset, ffePreset };
	if (!auxWr(kDpcdTrainingPatternSet, tp2Burst, static_cast<size_t>(1u + lanes))) {
		return abortCleanup(kTrainAuxDead);
	}

	uint32_t eqWaitUs = 0u;
	bool chEqDone = false;
	for (uint32_t loop = 1u; loop <= kMaxEqLoops; ++loop) {
		res.eqLoops = loop;
		if (!detail::hpdConnected(hw, out.hpd)) return abortCleanup(kTrainDisconnected);
		if (detail::budgetExpired(hw, deadlineUs)) return abortCleanup(kTrainBudgetExceeded);

		detail::sleepBounded(hw, auxRdUs, deadlineUs);
		eqWaitUs += auxRdUs;
		if (!auxRd(kDpcdLane01Status, laneSt, 6u)) {
			if (auxErrs >= 2u || !detail::hpdConnected(hw, out.hpd)) {
				return abortCleanup(detail::hpdConnected(hw, out.hpd) ? kTrainAuxDead : kTrainDisconnected);
			}
			continue;
		}
		if (auxRd(kDpcdUhbrAuxRdInt, &rdIntRaw, 1u)) {
			auxRdUs = rdna4aux::dpcdAuxRdIntervalUs128b132b(rdIntRaw);
		}
		if ((laneSt[2] & 0x10u) != 0u) { // LT_FAILED_128B_132B
			return abortCleanup(kTrainLtFailed);
		}
		if (detail::lanesHaveBit(laneSt, lanes, 0x02u)) { // CHANNEL_EQ_DONE on all active lanes
			chEqDone = true;
			break;
		}
		if (loop == kMaxEqLoops) break;

		ffePreset = detail::extractFfePreset(laneSt, lanes);
		res.finalFfePreset = ffePreset;
		if (!hw.phyControl(hw.cookie, 3u, rateCode, lanes, ffePreset, static_cast<uint8_t>(le))) {
			return abortCleanup(kTrainPhyFailed);
		}
		uint8_t laneFfe[4] = { ffePreset, ffePreset, ffePreset, ffePreset };
		if (!auxWr(kDpcdTrainingLane0Set, laneFfe, lanes)) {
			return abortCleanup(kTrainAuxDead);
		}
	}
	res.finalFfePreset = ffePreset;
	if (!chEqDone) {
		return abortCleanup(kTrainEqFailed);
	}

	// Poll EQ_INTERLANE_ALIGN_DONE_128B_132B (0x0204 bit 2) every 2.5 ms up to 400 ms.
	while ((laneSt[2] & 0x04u) == 0u) {
		if ((laneSt[2] & 0x10u) != 0u) return abortCleanup(kTrainLtFailed);
		if (eqWaitUs >= kEqWaitLimitUs) return abortCleanup(kTrainEqTimeout);
		if (!detail::hpdConnected(hw, out.hpd)) return abortCleanup(kTrainDisconnected);
		if (detail::budgetExpired(hw, deadlineUs)) return abortCleanup(kTrainBudgetExceeded);

		detail::sleepBounded(hw, kEqPollStepUs, deadlineUs);
		eqWaitUs += kEqPollStepUs;
		if (!auxRd(kDpcdLane01Status, laneSt, 6u)) {
			return abortCleanup(kTrainAuxDead);
		}
	}
	res.eqDone = true;

	// Phase 3: 128b/132b CDS (0x0102 = 0x03), poll SYMBOL_LOCKED + CDS_INTERLANE_ALIGN_DONE.
	const uint8_t tpCds = kDpTp128b132bTps2Cds;
	if (!auxWr(kDpcdTrainingPatternSet, &tpCds, 1u)) {
		return abortCleanup(kTrainAuxDead);
	}
	const uint32_t cdsLimitUs = (lttprHops + 1u) * kCdsPerHopWaitUs;
	uint32_t cdsWaitUs = 0u;
	bool cdsOk = false;
	while (cdsWaitUs <= cdsLimitUs) {
		if (!detail::hpdConnected(hw, out.hpd)) return abortCleanup(kTrainDisconnected);
		if (detail::budgetExpired(hw, deadlineUs)) return abortCleanup(kTrainBudgetExceeded);

		detail::sleepBounded(hw, kCdsPollStepUs, deadlineUs);
		cdsWaitUs += kCdsPollStepUs;
		if (!auxRd(kDpcdLane01Status, laneSt, 6u)) {
			return abortCleanup(kTrainAuxDead);
		}
		if ((laneSt[2] & 0x10u) != 0u) {
			return abortCleanup(kTrainLtFailed);
		}
		if (detail::lanesHaveBit(laneSt, lanes, 0x04u) && ((laneSt[2] & 0x08u) != 0u)) {
			cdsOk = true;
			break;
		}
	}
	if (!cdsOk) {
		return abortCleanup(kTrainCdsTimeout);
	}
	res.cdsDone = true;

	// Phase 4: Exit training (0x0102 = 0x00), poll 0x0205 bit 3 == 0, switch HPO DPHY to ACTIVE.
	const uint8_t tpOff = kDpTp128b132bDisable;
	if (!auxWr(kDpcdTrainingPatternSet, &tpOff, 1u)) {
		return abortCleanup(kTrainAuxDead);
	}
	for (uint32_t poll = 0u; poll < 10u; ++poll) {
		uint8_t sinkSt = 0u;
		if (!auxRd(kDpcdSinkStatus, &sinkSt, 1u)) break;
		if ((sinkSt & 0x08u) == 0u) break; // INTRA_HOP_AUX_REPLY_INDICATION cleared
		detail::sleepBounded(hw, 1000u, deadlineUs);
	}
	if (!setHpoLinkMode(hw, le, kDphyModeActive)) {
		return abortCleanup(kTrainPhyFailed);
	}
	res.status = kTrainOk;
	return res;
}

// Read back the payload a live link runs with, so that display wake can allocate it again.
inline PayloadPlan readUhbrPayload(const HpoHw &hw, uint32_t se, uint32_t le) {
	PayloadPlan p {};
	if (!hw.rdSeg || se >= 4u || le >= 4u) return p;
	const uint32_t loff = le * kSeg2HpoStride;
	const uint32_t sat = hw.rdSeg(hw.cookie, 2u, kSeg2DpDphySym320SatVc0 + loff);
	const uint32_t rate = hw.rdSeg(hw.cookie, 2u, kSeg2DpDphySym320VcRate0 + loff + se);
	if (sat == 0xffffffffu || rate == 0xffffffffu) return p;
	p.slots = (sat >> 8) & 0x7fu;
	p.x = rate >> 25;
	p.y = rate & 0x01ffffffu;
	p.valid = p.slots != 0u && p.slots <= 63u;
	return p;
}

// Give the single stream (VC 1) `slots` time slots in the sink and the link encoder; 0 frees them.
__attribute__((noinline)) inline bool updateUhbrTimeSlots(const HpoHw &hw, const rdna4aux::ActiveOutput &out,
                               uint32_t se, uint32_t le, uint32_t slots, uint64_t deadlineUs = 0ULL) {
	if (slots > 63u || se >= 4u || le >= 4u || !out.auxValid) return false;
	const uint32_t loff = le * kSeg2HpoStride;

	// 1. Sink DPCD: clear 0x02C0, write 0x01C0..0x01C2. Nothing else: a monitor may act on a write to
	// MSTM_CTRL (0x0111), or on another 0x02C0 clear after the ACT, later and then drop the new table.
	const uint8_t clrUpd = 0x01u;
	const uint8_t alloc[3] = { 1u, 0u, static_cast<uint8_t>(slots) }; // VCID=1, start=0 (no MTP header slot), count=slots
	if (!rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdPayloadTableUpdate, &clrUpd, 1u) ||
	    !rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdPayloadAllocateSet, alloc, 3u)) {
		return false;
	}

	// Poll sink PAYLOAD_TABLE_UPDATED (0x02C0 bit 0).
	bool tableUpdated = false;
	for (uint32_t p = 0u; p < 20u; ++p) {
		uint8_t st = 0u;
		if (!rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, kDpcdPayloadTableUpdate, &st, 1u)) return false;
		if ((st & 0x01u) != 0u) { tableUpdated = true; break; }
		if (detail::budgetExpired(hw, deadlineUs)) return false;
		detail::sleepBounded(hw, 1000u, deadlineUs);
	}
	if (!tableUpdated) return false;

	// 2. Hardware SAT_VC0..3 + SAT_UPDATE=1 (with ACT trigger) + wait SAT_UPDATE_PENDING==0.
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2DpDphySym320SatVc0 + loff,
	              (se & 7u) | ((slots & 0x7fu) << 8)) ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2DpDphySym320SatVc0 + loff + 1u, 0u) ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2DpDphySym320SatVc0 + loff + 2u, 0u) ||
	    !hw.wrSeg(hw.cookie, 2u, kSeg2DpDphySym320SatVc0 + loff + 3u, 0u)) {
		return false;
	}
	if (!detail::updSeg(hw, 2u, kSeg2DpDphySym320SatUpdate + loff, 3u, 1u)) return false;

	bool hwSatDone = false;
	for (uint32_t p = 0u; p < 200u; ++p) {
		const uint32_t sts = hw.rdSeg(hw.cookie, 2u, kSeg2DpDphySym320Status + loff);
		if (sts == 0xffffffffu) return false;
		if ((sts & 0x00030000u) == 0u) { hwSatDone = true; break; }
		if (detail::budgetExpired(hw, deadlineUs)) return false;
		detail::sleepBounded(hw, 100u, deadlineUs);
	}
	if (!hwSatDone) return false;

	// Poll sink ACT handled (0x02C0 bit 1).
	bool actHandled = false;
	for (uint32_t p = 0u; p < 30u; ++p) {
		uint8_t st = 0u;
		if (!rdna4aux::dpcdRead(hw.auxIo, out.aux, out.hpd, kDpcdPayloadTableUpdate, &st, 1u)) return false;
		if ((st & 0x02u) != 0u) { actHandled = true; break; }
		if (detail::budgetExpired(hw, deadlineUs)) return false;
		detail::sleepBounded(hw, 1000u, deadlineUs);
	}
	return actHandled;
}

// ---- Mandatory DP 2.0 SST-over-MST Payload Table + SAT + ACT + VC_RATE Allocation ----
__attribute__((noinline)) inline bool programUhbrPayload(const HpoHw &hw, const rdna4aux::ActiveOutput &out,
                               uint32_t se, uint32_t le, const PayloadPlan &plan,
                               uint16_t hblankMinSym, uint64_t deadlineUs = 0ULL) {
	if (!plan.valid || plan.slots == 0u || !updateUhbrTimeSlots(hw, out, se, le, plan.slots, deadlineUs)) return false;
	const uint32_t loff = le * kSeg2HpoStride;
	const uint32_t soff = se * kSeg2HpoStride;

	// 3. Program throttled VC rate X.Y and poll RATE_UPDATE_PENDING (bit 12) == 0.
	const uint32_t vcRate = ((plan.x & 0x7fu) << 25) | (plan.y & 0x01ffffffu);
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2DpDphySym320VcRate0 + loff + se, vcRate)) return false;
	for (uint32_t p = 0u; p < 10u; ++p) {
		const uint32_t sts = hw.rdSeg(hw.cookie, 2u, kSeg2DpDphySym320Status + loff);
		if (sts == 0xffffffffu) return false;
		if ((sts & (1u << 12)) == 0u) break;
		detail::sleepBounded(hw, 1u, deadlineUs);
	}

	// 4. Program HBLANK_MINIMUM_SYMBOL_WIDTH on the stream encoder.
	return hw.wrSeg(hw.cookie, 2u, kSeg2DpSym32Enc0HblankCntl + soff, hblankMinSym);
}

// ---- HPO Stream Encoder Lifecycle & MSA Programming ----
inline bool enableHpoStream(const HpoHw &hw, uint32_t se, uint32_t le) {
	if (se >= 4u || le >= 4u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	if (!mapHpoStreamToLink(hw, se, le)) return false;
	if (!detail::updSeg(hw, 2u, kSeg2DpStreamEnc0ClkCntl + off, 1u, 1u)) return false;
	if (!detail::updSeg(hw, 2u, kSeg2DpSym32Enc0Control + off, 0x10u, 0x10u)) return false;
	for (uint32_t i = 0u; i < 10u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpSym32Enc0Control + off);
		if (v == 0xffffffffu) return false;
		if ((v & 0x100u) != 0u) break;
		if (hw.delayUs) hw.delayUs(hw.cookie, 1u);
	}
	if (!detail::updSeg(hw, 2u, kSeg2DpSym32Enc0Control + off, 0x10u, 0u)) return false;
	for (uint32_t i = 0u; i < 10u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpSym32Enc0Control + off);
		if (v == 0xffffffffu) return false;
		if ((v & 0x100u) == 0u) break;
		if (hw.delayUs) hw.delayUs(hw.cookie, 1u);
	}
	return detail::updSeg(hw, 2u, kSeg2DpSym32Enc0Control + off, 1u, 1u);
}

// Program DP 2.0 Section 2.7.4.1 MSA0..8 and VID_PIXEL_FORMAT on DP_SYM32_ENC{se}.
__attribute__((noinline)) inline bool programHpoStreamMsa(const HpoHw &hw, uint32_t se, const rdna4edidmodes::DetailedTiming &t,
                                uint32_t bpc, bool compressed, bool useVscSdp = false,
                                bool doubleBuffer = false) {
	if (se >= 4u || t.width == 0u || t.height == 0u || t.hBlank == 0u || t.vBlank == 0u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	bool ok = true;
	ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0MsaDb + off, 1u, doubleBuffer ? 1u : 0u);
	ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0PixFmtDb + off, 1u, doubleBuffer ? 1u : 0u);

	uint32_t depthCode = 1u; // 8 bpc
	uint8_t misc0 = 0x20u;   // RGB, 8 bpc
	if (bpc <= 6u)       { depthCode = 0u; misc0 = 0x00u; }
	else if (bpc == 10u) { depthCode = 2u; misc0 = 0x40u; }
	else if (bpc >= 12u) { depthCode = 3u; misc0 = 0x60u; }
	const uint8_t misc1 = useVscSdp ? 0x40u : 0x00u;

	const uint32_t pixFmt = (compressed ? 1u : 0u) | (0u << 4) | (depthCode << 8);
	ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0PixFmt + off, 0x331u, pixFmt);

	const uint32_t hTotal = static_cast<uint32_t>(t.hTotal());
	const uint32_t vTotal = static_cast<uint32_t>(t.vTotal());
	const uint32_t hStart = (t.hBlank > t.hSyncOffset) ? (t.hBlank - t.hSyncOffset) : 0u;
	const uint32_t vStart = (t.vBlank > t.vSyncOffset) ? (t.vBlank - t.vSyncOffset) : 0u;
	const uint8_t hsp = t.hPositive ? 0u : 0x80u;
	const uint8_t vsp = t.vPositive ? 0u : 0x80u;
	const uint64_t vFreq = t.pixelClockHz;

	auto packMsa = [](uint8_t l0, uint8_t l1, uint8_t l2, uint8_t l3) -> uint32_t {
		return static_cast<uint32_t>(l0) | (static_cast<uint32_t>(l1) << 8) |
		       (static_cast<uint32_t>(l2) << 16) | (static_cast<uint32_t>(l3) << 24);
	};
	const uint32_t msa[9] = {
		packMsa(0u, 0u, 0u, static_cast<uint8_t>((vFreq >> 40) & 0xffu)),
		packMsa(0u, 0u, 0u, static_cast<uint8_t>((vFreq >> 32) & 0xffu)),
		packMsa(0u, 0u, 0u, static_cast<uint8_t>((vFreq >> 24) & 0xffu)),
		packMsa(static_cast<uint8_t>(hTotal >> 8), static_cast<uint8_t>(hStart >> 8),
		        static_cast<uint8_t>(t.width >> 8), static_cast<uint8_t>((vFreq >> 16) & 0xffu)),
		packMsa(static_cast<uint8_t>(hTotal & 0xffu), static_cast<uint8_t>(hStart & 0xffu),
		        static_cast<uint8_t>(t.width & 0xffu), static_cast<uint8_t>((vFreq >> 8) & 0xffu)),
		packMsa(static_cast<uint8_t>(vTotal >> 8), static_cast<uint8_t>(vStart >> 8),
		        static_cast<uint8_t>(t.height >> 8), static_cast<uint8_t>(vFreq & 0xffu)),
		packMsa(static_cast<uint8_t>(vTotal & 0xffu), static_cast<uint8_t>(vStart & 0xffu),
		        static_cast<uint8_t>(t.height & 0xffu), misc0),
		packMsa(static_cast<uint8_t>(hsp | ((t.hSyncWidth >> 8) & 0x7fu)),
		        static_cast<uint8_t>(vsp | ((t.vSyncWidth >> 8) & 0x7fu)), 0u, misc1),
		packMsa(static_cast<uint8_t>(t.hSyncWidth & 0xffu),
		        static_cast<uint8_t>(t.vSyncWidth & 0xffu), 0u, 0u),
	};
	for (uint32_t i = 0u; i < 9u; ++i) {
		ok &= hw.wrSeg(hw.cookie, 2u, kSeg2DpSym32Enc0VidMsa0 + off + i, msa[i]);
	}
	return ok;
}

inline bool unblankHpoStream(const HpoHw &hw, uint32_t se, uint32_t otg) {
	if (se >= 4u || otg >= 4u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	bool ok = true;
	ok &= detail::updSeg(hw, 2u, kSeg2DpStreamEnc0InputMux + off, 7u, otg & 7u);
	ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidStream + off, 1u, 1u);

	// Reset and enable Pixel-to-Symbol FIFO
	ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidFifo + off, 0x10u, 0x10u);
	for (uint32_t i = 0u; i < 10u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpSym32Enc0VidFifo + off);
		if (v == 0xffffffffu) return false;
		if ((v & 0x100u) != 0u) break;
		if (hw.delayUs) hw.delayUs(hw.cookie, 1u);
	}
	ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidFifo + off, 0x10u, 0u);
	for (uint32_t i = 0u; i < 10u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpSym32Enc0VidFifo + off);
		if (v == 0xffffffffu) return false;
		if ((v & 0x100u) == 0u) break;
		if (hw.delayUs) hw.delayUs(hw.cookie, 1u);
	}
	ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidFifo + off, 1u, 1u);

	// Reset and enable Clock Ramp Adjuster FIFO
	ok &= detail::updSeg(hw, 2u, kSeg2DpStreamEnc0RampFifo0 + off, 0x10u, 0x10u);
	for (uint32_t i = 0u; i < 10u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpStreamEnc0RampFifo0 + off);
		if (v == 0xffffffffu) return false;
		if ((v & 0x100000u) != 0u) break;
		if (hw.delayUs) hw.delayUs(hw.cookie, 1u);
	}
	ok &= detail::updSeg(hw, 2u, kSeg2DpStreamEnc0RampFifo0 + off, 0x10u, 0u);
	for (uint32_t i = 0u; i < 10u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpStreamEnc0RampFifo0 + off);
		if (v == 0xffffffffu) return false;
		if ((v & 0x100000u) == 0u) break;
		if (hw.delayUs) hw.delayUs(hw.cookie, 1u);
	}
	// Running CRC of the encoder output: tells a dead stream from a sink that does not take it.
	(void)detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidCrc + off, 0x11u, 0x11u);
	ok &= detail::updSeg(hw, 2u, kSeg2DpStreamEnc0RampFifo0 + off, 1u, 1u);
	return ok;
}

inline bool blankHpoStream(const HpoHw &hw, uint32_t se) {
	if (se >= 4u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	if (!detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidStream + off, 1u, 0u)) return false;
	bool idle = false;
	for (uint32_t i = 0u; i < 5000u; ++i) {
		const uint32_t v = hw.rdSeg(hw.cookie, 2u, kSeg2DpSym32Enc0VidStream + off);
		if (v == 0xffffffffu) return false;
		if ((v & 0x100u) == 0u) { idle = true; break; }
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	(void)detail::updSeg(hw, 2u, kSeg2DpSym32Enc0SdpCntl + off, 1u, 0u);
	(void)detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidFifo + off, 1u, 0u);
	(void)detail::updSeg(hw, 2u, kSeg2DpStreamEnc0RampFifo0 + off, 1u, 0u);
	return idle;
}

inline bool disableHpoStream(const HpoHw &hw, uint32_t se) {
	if (se >= 4u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	const uint32_t clk = hw.rdSeg ? hw.rdSeg(hw.cookie, 2u, kSeg2DpStreamEnc0ClkCntl + off) : 0xffffffffu;
	if (clk == 0xffffffffu) return false;
	if ((clk & 1u) == 0u) return true;
	bool ok = true;
	if ((clk & 0x00110u) == 0u || (clk & 0x11000u) == 0x11000u) {
		ok &= detail::updSeg(hw, 2u, kSeg2DpSym32Enc0Control + off, 1u, 0u);
	}
	ok &= detail::updSeg(hw, 2u, kSeg2DpStreamEnc0ClkCntl + off, 1u, 0u);
	return ok;
}

// Cleanly tear down HPO DP back to DIO (8b/10b) and optionally reset DPCD 0x0108 = 0x01.
__attribute__((noinline)) inline void teardownHpoToDio(const HpoHw &hw, const rdna4aux::ActiveOutput &out,
                             uint32_t se, uint32_t le, bool resetDpcdTo8b10b) {
	const bool sinkPresent = out.auxValid && detail::hpdConnected(hw, out.hpd);
	if (se < 4u) {
		const uint32_t clk = hw.rdSeg(hw.cookie, 2u, kSeg2DpStreamEnc0ClkCntl + se * kSeg2HpoStride);
		if (clk != 0xffffffffu && (clk & 1u) != 0u) {
			(void)blankHpoStream(hw, se);
			// Tell the sink that its stream ends before the link does. A monitor that loses a running
			// 128b/132b link may keep the old stream state.
			if (le < 4u && sinkPresent) {
				(void)hw.wrSeg(hw.cookie, 2u, kSeg2DpDphySym320VcRate0 + le * kSeg2HpoStride + se, 0u);
				(void)updateUhbrTimeSlots(hw, out, se, le, 0u);
			}
			(void)disableHpoStream(hw, se);
		}
	}
	if (sinkPresent) {
		if (resetDpcdTo8b10b) {
			const uint8_t tpOff = kDpTp128b132bDisable;
			const uint8_t mstmOff = 0x00u;
			const uint8_t coding8b = kDpCoding8b10b;
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdTrainingPatternSet, &tpOff, 1u);
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdMstmCtrl, &mstmOff, 1u);
			(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdMainLinkChannelCoding, &coding8b, 1u);
		}
		const uint8_t d3 = 0x02u;
		(void)rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdSinkPower, &d3, 1u);
	}
	if (le < 4u) {
		(void)disableHpoLink(hw, le);
		(void)stopHpoSymbolClocks(hw, se, le);
		if (hw.phyControl) {
			(void)hw.phyControl(hw.cookie, 2u, 0u, 0u, 0u, static_cast<uint8_t>(le));
		}
	}
	if (out.otg < 4u) {
		(void)setOtgOutMux(hw, out.otg, kOtgOutMuxDio);
	}
	(void)stopHpoStreamClocks(hw, se, le);
}

// Wake the sink. In D3 it may miss the first request, and may drop writes to any other register.
inline bool wakeUhbrSink(const HpoHw &hw, const rdna4aux::ActiveOutput &out) {
	const uint8_t d0 = 0x01u;
	for (uint32_t i = 0u; i < 3u; ++i) {
		if (rdna4aux::dpcdWrite(hw.auxIo, out.aux, out.hpd, kDpcdSinkPower, &d0, 1u)) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 1000u);
	}
	return false;
}

// ---- HPO VPG5..8 Generic Packet Upload & DSC PPS (GSP11..14) ----
inline bool wakeHpoVpgSram(const HpoHw &hw, uint32_t se) {
	if (se >= 4u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	const uint32_t mp = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg5MemPwr + off);
	if (mp == 0xffffffffu) return false;
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Vpg5MemPwr + off, (mp & ~0x30u) | 1u)) return false;
	for (uint32_t i = 0u; i < 200u; ++i) {
		const uint32_t cur = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg5MemPwr + off);
		if (cur == 0xffffffffu) return false;
		if (((cur >> 8) & 3u) == 0u) return true;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	return false;
}

inline bool writeHpoVpgSlotWords(const HpoHw &hw, uint32_t se, uint32_t slot,
                                 const uint32_t words[9], bool immediate) {
	if (se >= 4u || slot >= 15u || !words) return false;
	const uint32_t off = se * kSeg2HpoStride;
	// GENERIC_STATUS: LOCK_STATUS[0], CONFLICT_CLR[4]
	for (uint32_t p = 0u; p < 100u; ++p) {
		const uint32_t st = hw.rdSeg(hw.cookie, 2u, kSeg2Vpg5Status + off);
		if (st == 0xffffffffu) return false;
		if ((st & 1u) == 0u) break;
		if (hw.delayUs) hw.delayUs(hw.cookie, 10u);
	}
	if (!detail::updSeg(hw, 2u, kSeg2Vpg5Status + off, 0x10u, 0x10u)) return false;
	// GENERIC_DATA_INDEX[7:0] counts words: 9 per slot, same as VPG0..3.
	if (!hw.wrSeg(hw.cookie, 2u, kSeg2Vpg5AccessCtrl + off, slot * 9u)) return false;
	for (uint32_t w = 0u; w < 9u; ++w) {
		if (!hw.wrSeg(hw.cookie, 2u, kSeg2Vpg5Data + off, words[w])) return false;
	}
	const uint32_t updReg = (immediate ? kSeg2Vpg5ImmUpdate : kSeg2Vpg5FrameUpdate) + off;
	return detail::updSeg(hw, 2u, updReg, 1u << slot, 1u << slot);
}

inline bool uploadHpoVpgGenericPacket(const HpoHw &hw, uint32_t se, uint32_t slot,
                                      const uint8_t hdr[4], const uint8_t payload[32],
                                      bool immediate) {
	if (!hdr || !payload) return false;
	uint32_t words[9] {};
	words[0] = static_cast<uint32_t>(hdr[0]) | (static_cast<uint32_t>(hdr[1]) << 8) |
	           (static_cast<uint32_t>(hdr[2]) << 16) | (static_cast<uint32_t>(hdr[3]) << 24);
	for (uint32_t i = 0u; i < 8u; ++i) {
		const uint8_t *p = payload + i * 4u;
		words[1u + i] = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
		                (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
	}
	return writeHpoVpgSlotWords(hw, se, slot, words, immediate);
}

inline bool configureHpoGsp(const HpoHw &hw, uint32_t se, uint32_t slot, bool enable,
                            uint32_t payloadSizeCode = 0u, uint32_t lineNum = 0u,
                            bool otgSofRef = false) {
	if (se >= 4u || slot >= 15u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	const uint32_t reg = kSeg2DpSym32Enc0SdpGsp0 + off + slot;
	const uint32_t mask = 1u | (3u << 5) | (1u << 7) | 0xffff0000u;
	const uint32_t val = (enable ? 1u : 0u) | ((payloadSizeCode & 3u) << 5) |
	                     (otgSofRef ? (1u << 7) : 0u) | ((lineNum & 0xffffu) << 16);
	if (!detail::updSeg(hw, 2u, reg, mask, val)) return false;
	if (enable) {
		return detail::updSeg(hw, 2u, kSeg2DpSym32Enc0SdpCntl + off, 1u, 1u);
	}
	return true;
}

// Configure HPO DSC 128-byte PPS packet across VPG{5+se} slots 11..14 + GSP11 + VBID[6].
inline bool configureHpoDscPps(const HpoHw &hw, uint32_t se, bool enable,
                               const uint8_t pps128[128], bool immediate = true) {
	if (se >= 4u) return false;
	const uint32_t off = se * kSeg2HpoStride;
	if (!enable) {
		return detail::updSeg(hw, 2u, kSeg2DpSym32Enc0SdpGsp0 + off + 11u, 1u | (3u << 5), 0u);
	}
	if (!pps128 || !wakeHpoVpgSram(hw, se)) return false;
	const uint8_t hdr[4] = { 0x00u, 0x10u, 0x7fu, 0x00u }; // DP PPS SDP header
	for (uint32_t i = 0u; i < 4u; ++i) {
		if (!uploadHpoVpgGenericPacket(hw, se, 11u + i, hdr, pps128 + i * 32u, immediate)) {
			return false;
		}
	}
	// VBID[6] update line number (3) must be > PPS transmit line number (2).
	if (!detail::updSeg(hw, 2u, kSeg2DpSym32Enc0VidVbid + off, 1u | 0xffff0000u, 3u << 16)) {
		return false;
	}
	return configureHpoGsp(hw, se, 11u, true, 3u /*128B*/, 2u, false);
}

}  // namespace rdna4uhbr
