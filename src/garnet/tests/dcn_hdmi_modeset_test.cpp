// dcn_hdmi_modeset_test.cpp: Host tests for DCN 4.01 HDMI 2.0 TMDS (>340 MHz SCDC
// scrambling + 1/40 clock ratio), HDMI 2.1 FRL (3x3..4x12 Gbps) mode selection,
// CTA-861 AVI & HDR10 InfoFrame packing, FRL link training, runtime refresh-rate
// switching (60/120/144/240 Hz, SDR & HDR10), and atomic rollback on failure.
#include <array>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <vector>

#include "dcn41_allow_ranges.h"
#include "dcn_hdmi_modeset_pure.h"
#include "dml21-oracle/fixture.h"

// Lock DCN 4.01 DIO HDMI offsets verified against silicon and dcn_4_1_0_offset.h.
static_assert(rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 == 0x20a5u, "DIG0_HDMI_GENERIC_PACKET_CONTROL0");
static_assert(rdna4hdmi::kSeg2Dig0HdmiGc == 0x20a8u, "DIG0_HDMI_GC");
static_assert(rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl1 == 0x20a9u, "DIG0_HDMI_GENERIC_PACKET_CONTROL1");
static_assert(rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl2 == 0x20aau, "DIG0_HDMI_GENERIC_PACKET_CONTROL2");
static_assert(rdna4hdmi::kSeg2Dig0HdmiDbCtrl == 0x20b1u, "DIG0_HDMI_DB_CONTROL");

namespace {

int gChecks = 0;
int gFailed = 0;

void expect(bool cond, const char *what) {
	++gChecks;
	if (!cond) {
		++gFailed;
		std::printf("FAIL: %s\n", what);
	}
}

bool abs_in_allowlist(uint32_t absDw) {
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
		if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
	}
	return false;
}

rdna4edidmodes::DetailedTiming make_timing(uint32_t w, uint32_t h, uint32_t hBlank, uint32_t vBlank,
                                           uint64_t pclkHz) {
	rdna4edidmodes::DetailedTiming t {};
	t.width = w;
	t.height = h;
	t.hBlank = hBlank;
	t.vBlank = vBlank;
	t.hSyncOffset = 48u;
	t.hSyncWidth = 32u;
	t.vSyncOffset = 3u;
	t.vSyncWidth = 5u;
	t.pixelClockHz = pclkHz;
	t.hPositive = true;
	t.vPositive = false;
	t.interlaced = false;
	return t;
}

rdna4hdmiauto::HdmiSinkCaps make_hdmi21_caps(uint8_t maxFrlCode = 6u, uint32_t maxTmdsKhz = 600000u) {
	rdna4hdmiauto::HdmiSinkCaps c {};
	c.valid = true;
	c.isHdmi = true;
	c.hasHfVsdb = true;
	c.scdcPresent = true;
	c.maxFrlRateCode = maxFrlCode;
	c.maxTmdsClockKhz = maxTmdsKhz;
	return c;
}

rdna4hdmiauto::ScdcProbe make_scdc_ok() {
	rdna4hdmiauto::ScdcProbe s {};
	s.attempted = true;
	s.readable = true;
	s.sinkVersion = 1u;
	return s;
}

struct FakeHdmiHw {
	std::map<uint32_t, uint32_t> regs;
	std::map<uint8_t, uint8_t> scdc;
	std::vector<uint32_t> dmubHeaders;
	std::vector<std::array<uint32_t, 16>> dmubCmds;
	uint32_t vpgSlots[16][9] {};
	uint32_t vpgIndex { 0u };
	uint64_t nowUsVal { 1000000ULL };
	uint64_t activeFramePeriodUs { 16667ULL }; // default 60 Hz
	uint64_t lastFrameUs { 1000000ULL };
	uint32_t frameCounter { 100u };
	uint32_t otgIdx { 2u };
	uint32_t digIdx { 3u };
	uint32_t linkIdx { 3u };
	bool sawHazard { false };
	bool sawDisallowed { false };
	bool sawUnclockedAccess { false };
	uint32_t firstUnclockedReg { 0u };
	bool failOptcClk { false };
	struct MmioAccess {
		bool isWrite;
		uint32_t segIdx;
		uint32_t off;
		uint32_t val { 0u };
	};
	std::vector<MmioAccess> mmioTrace;
	static constexpr uint32_t kTraceDmub = 0x10u; // MmioAccess::segIdx of a firmware command
	static constexpr uint32_t kTracePhy = 0x11u;  // MmioAccess::segIdx of a phyControl call
	uint32_t phyOffWhileFrlAttached { 0u };
	bool forceUnderflow { false };
	uint32_t forcedUnderflowBits { 0x00002400u };
	uint32_t optcGlobalStatusBits { 0u }; // persistent non-clearable status bits (e.g. bit 11 0x0800)
	bool injectTransientUnderflowOnFifoEnable { false };
	bool transientUnderflowLatched { false };
	uint32_t fifoEnableFrame { 0u };
	uint32_t lastUnderflowClearFrame { 0u };
	bool sawUnderflowClear { false };
	bool failMasterLock { false };
	bool strictColdStartHw { false };
	bool strictCrbHw { false };
	bool failNextDetGrowOnce { false };
	bool phyPllRunning { false };
	uint32_t faultAt { UINT32_MAX };
	bool failRaiseClocks { false };
	bool failOtgEnable { false };
	uint32_t failDmubOnCall { 0u }; // 1-based call index to fail, 0 = never
	uint32_t raiseClockCalls { 0u };
	uint32_t lastDispClkKhz { 0u };
	uint32_t lastDppClkKhz { 0u };
	uint32_t maxClockCeilingKhz { 0u };
	bool raiseClocksBeforeAnyWrite { false };
	bool injectConcurrentIpReqBit { false };
	bool sinkClearsScdcBeforePhy { false };
	uint32_t scdcTmdsConfigWrites { 0u };

	// FRL training script
	struct FrlStep {
		uint8_t ltp01;
		uint8_t ltp23;
	};
	std::vector<FrlStep> frlScript;
	size_t frlStepCursor { 0u };
	uint32_t fltUpdateDelayPolls { 0u };
	uint32_t fltUpdatePollsSeen { 0u };
	uint8_t fltUpdateIdleVal { 0u };
	bool fltReady { true };
	bool frlStartAck { true };
	uint8_t staleUpdateFlags0 { 0u };
	uint32_t staleUpdateClears { 0u };
	uint32_t failScdcReadCount { 0u };
	uint8_t failScdcReadOff { 0xFFu }; // 0xFF = any offset
	size_t failScdcReadOnStep { SIZE_MAX }; // SIZE_MAX = any frlStepCursor
	uint32_t failScdcReadAfterPolls { 0u }; // good reads allowed on target step before NACKs
	uint32_t failScdcWriteCount { 0u };
	uint8_t failScdcWriteOff { 0xFFu }; // 0xFF = any offset
	uint32_t scdcLastErrStatus { 0u };
	uint32_t scdcLastErrArb { 0u };
	uint32_t scdcLastErrSw { 0u };
	uint8_t lastPhyAction { 0u };
	uint8_t lastPhyRate { 0u };
	uint8_t lastPhyFfe { 0u };
	std::array<uint8_t, 4> lastPhyLtp { 0u, 0u, 0u, 0u };
	std::vector<std::array<uint8_t, 4>> phyLtpHistory;
	std::vector<uint8_t> phyActions;
	bool phyDisableAfterClocksOff { false };
	bool charClkMuxedBeforePhyEnable { false };
	bool otgClkOnDuringDpDtoWrite { false };
	bool sawFirstPhyEnable { false };
	uint32_t writeCount { 0u };
	uint32_t vpg4Index { 0u };
	uint32_t vpg4Slots[16][9] {};
	struct Gen0Write {
		uint32_t frame;
		uint32_t val;
	};
	std::vector<Gen0Write> gen0Writes;

	void extract_vpg4_slot(uint32_t slot, uint8_t out[36]) const {
		for (uint32_t dw = 0u; dw < 9u; ++dw) {
			const uint32_t w = vpg4Slots[slot][dw];
			out[dw * 4u + 0u] = static_cast<uint8_t>(w & 0xFFu);
			out[dw * 4u + 1u] = static_cast<uint8_t>((w >> 8) & 0xFFu);
			out[dw * 4u + 2u] = static_cast<uint8_t>((w >> 16) & 0xFFu);
			out[dw * 4u + 3u] = static_cast<uint8_t>((w >> 24) & 0xFFu);
		}
	}

	static uint32_t segBase(uint32_t segIdx) {
		return (segIdx < 5u) ? dcn41_allow_expected_segs[segIdx] : 0xFFFFFFFFu;
	}

	void init_active_route(uint32_t otg, uint32_t dig, uint32_t link, const rdna4edidmodes::DetailedTiming &cur) {
		otgIdx = otg;
		digIdx = dig;
		const uint32_t seg1 = segBase(1u);
		const uint32_t seg2 = segBase(2u);
		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		const uint32_t be = link * rdna4modeset::kSeg2DigStride;

		rdna4modeset::TimingRegs tr {};
		(void)rdna4modeset::computeTimingRegs(cur, 100000000u, 680u, 300u, &tr);
		regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob] = tr.hTotal;
		regs[seg2 + rdna4modeset::kSeg2Otg0HBlankSE + ob] = tr.hBlankSE;
		regs[seg2 + rdna4modeset::kSeg2Otg0HSyncA + ob] = tr.hSyncA;
		regs[seg2 + rdna4modeset::kSeg2Otg0HSyncACntl + ob] = tr.hSyncACntl;
		regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + ob] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Otg0VTotal + ob] = tr.vTotal;
		regs[seg2 + rdna4modeset::kSeg2Otg0VTotalMin + ob] = tr.vTotalMin;
		regs[seg2 + rdna4modeset::kSeg2Otg0VTotalMax + ob] = tr.vTotalMax;
		regs[seg2 + rdna4modeset::kSeg2Otg0VBlankSE + ob] = tr.vBlankSE;
		regs[seg2 + rdna4modeset::kSeg2Otg0VSyncA + ob] = tr.vSyncA;
		regs[seg2 + rdna4modeset::kSeg2Otg0VSyncACntl + ob] = tr.vSyncACntl;
		regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + ob] = tr.vStartup;
		regs[seg2 + rdna4modeset::kSeg2Otg0VUpdate + ob] = 680u;
		regs[seg2 + rdna4modeset::kSeg2Otg0VReady + ob] = 300u;
		regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] = 0x00010001u; // MASTER_EN | CURRENT_MASTER_EN
		regs[seg2 + rdna4modeset::kSeg2Vtg0Control + otg] = 0u;
		regs[seg2 + rdna4modeset::kSeg2OptcInGlobal + odmB] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + otg * rdna4modeset::kSeg2FmtStride] = 0u;
		regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + dig] = ((link & 7u) << 8) | 0x10u;
		regs[seg2 + rdna4modeset::kSeg2Dig0FeCntl + db] = (otg & 7u) | ((otg & 7u) << 4) | 0x100u;
		regs[seg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db] = (1u << 11) | 0x13u; // SYMCLK_ON + HDMI
		regs[seg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] = 1u;
		regs[seg2 + rdna4modeset::kSeg2Dig0ClockPattern + db] = 0x1Fu;
		regs[seg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] = (1u << 20) | (7u << 2) | 1u;
		regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + be] = (1u << (8u + dig));
		regs[seg2 + rdna4modeset::kSeg2Dig0StreamMap + dig] = link;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiControl + db] = rdna4hdmi::kHdmiCtrlPacketGenV1 |
		                                                  rdna4hdmi::kHdmiCtrlScrambleEnBit |
		                                                  rdna4hdmi::kHdmiCtrlClkRatio40Bit;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGc + db] = 0u;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + db] = rdna4hdmi::kHdmiGen0SendBit | rdna4hdmi::kHdmiGen0ContBit;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl1 + db] = 2u;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl2 + db] = 0u;
		regs[seg2 + rdna4hdmi::kSeg2Dig0HdmiDbCtrl + db] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Vpg0MemPwr + db] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Vpg0Status + db] = 0u;
		scdc[rdna4hdmi::kScdcSinkVersion] = 1u;
		scdc[rdna4hdmi::kScdcTmdsConfig] = rdna4hdmi::kScdcTmdsScrambleEn | rdna4hdmi::kScdcTmdsBitClkRatio40;
		scdc[rdna4hdmi::kScdcConfig1] = 0u;
		scdc[rdna4hdmi::kScdcStatusFlags0] = fltReady ? rdna4hdmi::kScdcStatFltReady : 0u;
	}

	void seed_resize_pipe(uint32_t pipe, uint32_t w, uint32_t h, uint32_t pitchPx,
	                      uint32_t detSegs, uint32_t compbufSegs, uint32_t otg = UINT32_MAX) {
		const uint32_t seg2 = segBase(2u);
		const uint32_t useOtg = (otg < 4u) ? otg : otgIdx;
		const uint32_t ob = useOtg * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = useOtg * rdna4modeset::kSeg2OdmStride;
		const uint32_t hb = pipe * rdna4modeset::kSeg2HubpStride;
		const uint32_t dppB = pipe * rdna4modeset::kSeg2DppStride;
		const uint32_t dpgB = pipe * rdna4modeset::kSeg2DpgStride;
		regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] = 0xFFF00000u | ((pipe & 0xFu) << 16);
		regs[seg2 + rdna4modeset::kSeg2Otg0GlobalCtrl2 + ob] = 0x00000000u;
		regs[seg2 + rdna4modeset::kSeg2Otg0MasterLock + ob] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Otg0PipeUpd + ob] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Otg0PstateReg + ob] = 11u;
		regs[seg2 + rdna4det::kSeg2CompbufCtrl] =
		    rdna4det::kCompbufIntEnable | (compbufSegs & rdna4det::kDetSizeMask) |
		    ((compbufSegs & rdna4det::kDetSizeMask) << rdna4det::kDetCurShift);
		regs[seg2 + rdna4det::kSeg2Det0Ctrl + pipe] =
		    (detSegs & rdna4det::kDetSizeMask) | ((detSegs & rdna4det::kDetSizeMask) << rdna4det::kDetCurShift);
		regs[seg2 + rdna4modeset::kSeg2Hubp0Cntl + hb] = 0x00000100u;
		regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpStart + hb] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
		regs[seg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb] = (pitchPx > 0u ? (pitchPx - 1u) : 0u) & 0x3FFFu;
		regs[seg2 + rdna4modeset::kSeg2HubpReq0Blank0 + hb] = 0x00280123u;
		regs[seg2 + rdna4modeset::kSeg2HubpReq0Prefetch + hb] = 0x00112233u;
		regs[seg2 + rdna4modeset::kSeg2Dscl0SclMode + dppB] = 0x00000001u;
		regs[seg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dppB] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
		regs[seg2 + rdna4modeset::kSeg2Dscl0MpcSize + dppB] = (w & 0x3FFFu) | ((h & 0x3FFFu) << 16);
		regs[seg2 + rdna4modeset::kSeg2Dpg0Control + dpgB] = 0u;
		regs[seg2 + rdna4modeset::kSeg2Dpg0Dimensions + dpgB] = ((w & 0x3FFFu) << 16) | (h & 0x3FFFu);
	}

	uint32_t advance_frame_counter() {
		if (activeFramePeriodUs > 0ULL && nowUsVal >= lastFrameUs) {
			const uint64_t adv = (nowUsVal - lastFrameUs) / activeFramePeriodUs;
			if (adv > 0ULL) {
				frameCounter += static_cast<uint32_t>(adv);
				lastFrameUs += adv * activeFramePeriodUs;
			}
		}
		return frameCounter;
	}

	void check_cold_clock_gate(uint32_t segIdx, uint32_t off) {
		if (!strictColdStartHw) return;
		const uint32_t seg1 = segBase(1u);
		const uint32_t seg2 = segBase(2u);
		const uint32_t ob = otgIdx * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = otgIdx * rdna4modeset::kSeg2OdmStride;
		const uint32_t db = digIdx * rdna4modeset::kSeg2DigStride;
		const uint32_t be = linkIdx * rdna4modeset::kSeg2DigStride;
		const uint32_t fmtOff = otgIdx * rdna4modeset::kSeg2FmtStride;

		auto regVal = [&](uint32_t absDw) -> uint32_t {
			auto it = regs.find(absDw);
			return (it != regs.end()) ? it->second : 0u;
		};
		const bool pgOn = ((regVal(seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + otgIdx * 2u) >> 30) & 3u) == 0u;
		const uint32_t g3Mask = rdna4hdmiauto::dccg_gate_disable3_mask(otgIdx);
		const bool dccgOn = ((regVal(seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3) & g3Mask) == g3Mask) &&
		                    ((regVal(seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5) & (1u << otgIdx)) != 0u);
		const bool optcClkOn = (regVal(seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB) & 4u) != 0u;
		const bool otgClkOn = (regVal(seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob) & (1u << 8)) != 0u;
		const bool digBeClkOn = (regVal(seg2 + rdna4modeset::kSeg2Dig0BeClkCntl + be) & 0x10u) != 0u;
		const bool symClkLinkOnPhy = (regVal(seg1 + rdna4modeset::kSeg1SymClkAClkEn + linkIdx) & 1u) != 0u;
		const bool digBeHasLiveClk = !symClkLinkOnPhy || phyPllRunning;
		const bool symClkFeOn = (regVal(seg1 + rdna4modeset::kSeg1SymClkAClkEn + digIdx) & 0x10u) != 0u;
		const bool digFeClkOn = (regVal(seg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db) & 0x10u) != 0u;

		bool ok = true;
		if (segIdx == 2u) {
			if (off == rdna4modeset::kSeg2OptcInClkCtrl + odmB ||
			    off == rdna4modeset::kSeg2Otg0ClkCtrl + ob ||
			    off == rdna4modeset::kSeg2Fmt0BitDepthCntl + fmtOff ||
			    off == rdna4modeset::kSeg2Fmt0DynExpCntl + fmtOff) {
				ok = pgOn && dccgOn;
			} else if (off == rdna4modeset::kSeg2Otg0HTotal + ob ||
			           off == rdna4modeset::kSeg2Otg0HBlankSE + ob ||
			           off == rdna4modeset::kSeg2Otg0HSyncA + ob ||
			           off == rdna4modeset::kSeg2Otg0HSyncACntl + ob ||
			           off == rdna4modeset::kSeg2Otg0HTimingCntl + ob ||
			           off == rdna4modeset::kSeg2Otg0VTotal + ob ||
			           off == rdna4modeset::kSeg2Otg0VTotalMin + ob ||
			           off == rdna4modeset::kSeg2Otg0VTotalMax + ob ||
			           off == rdna4modeset::kSeg2Otg0VBlankSE + ob ||
			           off == rdna4modeset::kSeg2Otg0VSyncA + ob ||
			           off == rdna4modeset::kSeg2Otg0VSyncACntl + ob ||
			           off == rdna4modeset::kSeg2Otg0VStartup + ob ||
			           off == rdna4modeset::kSeg2Otg0VUpdate + ob ||
			           off == rdna4modeset::kSeg2Otg0VReady + ob ||
			           off == rdna4modeset::kSeg2Otg0PstateReg + ob ||
			           off == rdna4modeset::kSeg2Otg0Control + ob ||
			           off == rdna4modeset::kSeg2Otg0StatusFrame + ob ||
			           off == rdna4modeset::kSeg2Vtg0Control + otgIdx) {
				ok = pgOn && dccgOn && otgClkOn;
			} else if (off == rdna4modeset::kSeg2OptcDataSrcSel + odmB ||
			           off == rdna4modeset::kSeg2OptcDataFmt + odmB ||
			           off == rdna4modeset::kSeg2OptcBytesPerPx + odmB ||
			           off == rdna4modeset::kSeg2OptcMemCfg + odmB ||
			           off == rdna4modeset::kSeg2OptcInGlobal + odmB) {
				ok = pgOn && dccgOn && optcClkOn;
			} else if (off == rdna4modeset::kSeg2Dig0BeClkCntl + be ||
			           off == rdna4modeset::kSeg2Dig0BeEnCntl + be) {
				ok = pgOn && digBeHasLiveClk;
			} else if (off == rdna4modeset::kSeg2Dig0BeCntl + be) {
				ok = pgOn && digBeHasLiveClk && digBeClkOn;
			} else if (off == rdna4modeset::kSeg2Dig0FeCntl + db ||
			           off == rdna4modeset::kSeg2Dig0FeEnCntl + db ||
			           off == rdna4modeset::kSeg2Dig0ClockPattern + db ||
			           off == rdna4modeset::kSeg2Dig0FifoCtrl0 + db ||
			           off == rdna4modeset::kSeg2Dig0StreamMap + digIdx ||
			           off == rdna4hdmi::kSeg2Dig0HdmiControl + db ||
			           off == rdna4hdmi::kSeg2Dig0HdmiGc + db ||
			           off == rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + db ||
			           off == rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl1 + db ||
			           off == rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl2 + db ||
			           off == rdna4hdmi::kSeg2Dig0HdmiDbCtrl + db ||
			           off == rdna4modeset::kSeg2Vpg0MemPwr + db ||
			           off == rdna4modeset::kSeg2Vpg0Status + db ||
			           off == rdna4modeset::kSeg2Vpg0AccessCtrl + db ||
			           off == rdna4modeset::kSeg2Vpg0PacketData + db) {
				ok = pgOn && symClkFeOn && digFeClkOn;
			}
		}
		if (!ok && !sawUnclockedAccess) {
			sawUnclockedAccess = true;
			firstUnclockedReg = segBase(segIdx) + off;
		}
	}

	static uint32_t rd(void *c, uint32_t segIdx, uint32_t off) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		s->mmioTrace.push_back({ false, segIdx, off });
		if (segBase(segIdx) + off == s->faultAt) return UINT32_MAX;
		s->check_cold_clock_gate(segIdx, off);
		const uint32_t absDw = segBase(segIdx) + off;
		if (absDw == 0x000052efu) s->sawHazard = true;
		const uint32_t seg2 = segBase(2u);
		const uint32_t ob = s->otgIdx * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = s->otgIdx * rdna4modeset::kSeg2OdmStride;
		if (absDw == seg2 + rdna4modeset::kSeg2Otg0StatusFrame + ob) {
			return s->advance_frame_counter();
		}
		if (absDw == seg2 + rdna4modeset::kSeg2OptcInGlobal + odmB) {
			auto it = s->regs.find(absDw);
			uint32_t v = (it != s->regs.end()) ? it->second : 0u;
			v |= s->optcGlobalStatusBits;
			if (s->forceUnderflow) v |= s->forcedUnderflowBits;
			if (s->transientUnderflowLatched) v |= rdna4det::kOptcUnderflowMask;
			return v;
		}
		auto it = s->regs.find(absDw);
		return (it != s->regs.end()) ? it->second : 0u;
	}

	static bool wr(void *c, uint32_t segIdx, uint32_t off, uint32_t val) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		s->mmioTrace.push_back({ true, segIdx, off, val });
		s->check_cold_clock_gate(segIdx, off);
		const uint32_t absDw = segBase(segIdx) + off;
		if (absDw == 0x000052efu) {
			s->sawHazard = true;
			return false;
		}
		if (!abs_in_allowlist(absDw)) {
			s->sawDisallowed = true;
			return false;
		}
		const uint32_t seg2 = segBase(2u);
		const uint32_t ob = s->otgIdx * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = s->otgIdx * rdna4modeset::kSeg2OdmStride;
		const uint32_t db = s->digIdx * rdna4modeset::kSeg2DigStride;

		// Emulate DOMAIN<0..3>_PG ungate + concurrent bit on DC_IP_REQUEST_CNTL.
		for (uint32_t pipe = 0u; pipe < rdna4det::kNumPipes; ++pipe) {
			if (absDw == seg2 + rdna4hdmiauto::kSeg2Domain0PgConfig + pipe * 2u) {
				if ((val & 1u) != 0u && (val & (1u << 8)) == 0u) {
					s->regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + pipe * 2u] = 0u;
					if (pipe == s->otgIdx && s->injectConcurrentIpReqBit) {
						s->regs[seg2 + rdna4modeset::kSeg2DcIpReqCntl] |= (1u << 4);
					}
				}
				break;
			}
		}
		const uint32_t seg1 = segBase(1u);
		if (absDw == seg1 + rdna4modeset::kSeg1Otg0PixRateCntl + s->otgIdx * 4u &&
		    (val & 0x1090u) == 0x1090u) {
			const uint32_t optcClk = s->regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB];
			const uint32_t otgClk = s->regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob];
			if ((optcClk & 4u) != 0u || (otgClk & (1u << 8)) != 0u) {
				s->otgClkOnDuringDpDtoWrite = true;
			}
		}
		// Emulate OPTC_INPUT_CLOCK_CONTROL CLK_ON[2] and OTG_CLOCK_CONTROL CLK_ON[8].
		if (absDw == seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB) {
			const bool clkOn = ((val & 3u) == 3u) && !s->failOptcClk;
			val = (val & ~4u) | (clkOn ? 4u : 0u);
		}
		if (absDw == seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob) {
			val = (val & ~(1u << 8)) | (((val & 3u) == 3u) ? (1u << 8) : 0u);
		}
		// Emulate OTG CURRENT_MASTER_EN[16] following MASTER_EN[0].
		// In strictColdStartHw mode, require VTG_ENABLE[31], OPTC CLK_ON[2], OTG CLK_ON[8],
		// OPP_PIPE_CONTROL[0], and DOMAIN_PG powered-on before OTG MASTER_EN latches.
		if (absDw == seg2 + rdna4modeset::kSeg2Otg0Control + ob) {
			bool canEnable = ((val & 1u) != 0u) && !s->failOtgEnable;
			if (canEnable && s->strictColdStartHw) {
				const uint32_t vtg = s->regs[seg2 + rdna4modeset::kSeg2Vtg0Control + s->otgIdx];
				const uint32_t optcClk = s->regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB];
				const uint32_t otgClk = s->regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob];
				const uint32_t opp = s->regs[seg2 + rdna4hdmiauto::kSeg2OppPipe0Control +
				                             s->otgIdx * rdna4hdmiauto::kSeg2OppPipeStride];
				const uint32_t pgStat = s->regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + s->otgIdx * 2u];
				if ((vtg & (1u << 31)) == 0u || (optcClk & 4u) == 0u ||
				    (otgClk & (1u << 8)) == 0u || (opp & 1u) == 0u ||
				    ((pgStat >> 30) & 3u) != 0u) {
					canEnable = false;
				}
			}
			val = (val & ~(1u << 16)) | (canEnable ? (1u << 16) : 0u);
		}
		// Emulate FIFO_RESET_DONE[20] on FIFO_RESET[1] and optional transition underflow latch on FIFO enable.
		if (absDw == seg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db) {
			if ((val & 2u) != 0u) {
				val |= (1u << 20);
			}
			if ((val & 1u) != 0u && (val & 2u) == 0u) {
				s->fifoEnableFrame = s->advance_frame_counter();
				if (s->injectTransientUnderflowOnFifoEnable) {
					s->transientUnderflowLatched = true;
				}
			}
		}
		// Emulate OPTC_UNDERFLOW_CLEAR (bit 12): only clears transient underflow latch once >=1 frame settled.
		if (absDw == seg2 + rdna4modeset::kSeg2OptcInGlobal + odmB &&
		    (val & rdna4det::kOptcUnderflowClear) != 0u) {
			const uint32_t fNow = s->advance_frame_counter();
			s->sawUnderflowClear = true;
			s->lastUnderflowClearFrame = fNow;
			if (s->transientUnderflowLatched && fNow > s->fifoEnableFrame) {
				s->transientUnderflowLatched = false;
			}
		}
		// Emulate OTG_MASTER_UPDATE_LOCK status bit [8] following bit [0].
		if (absDw == seg2 + rdna4modeset::kSeg2Otg0MasterLock + ob) {
			const bool locked = ((val & 1u) != 0u) && !s->failMasterLock;
			val = (val & ~rdna4modeset::kOtgLockStatusMask) |
			      (locked ? rdna4modeset::kOtgLockStatusMask : 0u);
		}
		// Emulate COMPBUF_CTRL / DET0..3_CTRL *_SIZE_CURRENT [12:8] latching *_SIZE [4:0] on write.
		if (absDw == seg2 + rdna4det::kSeg2CompbufCtrl) {
			const uint32_t sz = val & rdna4det::kDetSizeMask;
			val = (val & ~rdna4det::kDetCurMask) | (sz << rdna4det::kDetCurShift);
		} else if (absDw >= seg2 + rdna4det::kSeg2Det0Ctrl &&
		           absDw < seg2 + rdna4det::kSeg2Det0Ctrl + rdna4det::kNumPipes) {
			const uint32_t pipe = absDw - (seg2 + rdna4det::kSeg2Det0Ctrl);
			const uint32_t prevRaw = s->regs[absDw];
			const uint32_t prevCur = (prevRaw & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
			const uint32_t sz = val & rdna4det::kDetSizeMask;
			bool canLatch = true;
			if (s->failNextDetGrowOnce && sz > prevCur) {
				s->failNextDetGrowOnce = false;
				canLatch = false;
			} else if (s->strictCrbHw) {
				if (sz > 0u) {
					const uint32_t otgCtrl = s->regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob];
					const uint32_t vtgCtrl = s->regs[seg2 + rdna4modeset::kSeg2Vtg0Control + s->otgIdx];
					const uint32_t srcSel  = s->regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB];
					const uint32_t pgStat  = s->regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + pipe * 2u];
					const uint32_t hb      = pipe * rdna4modeset::kSeg2HubpStride;
					const uint32_t hubpClk = s->regs[seg2 + rdna4modeset::kSeg2Hubp0ClkCntl + hb];
					const uint32_t hubpCtl = s->regs[seg2 + 0x05f4u + hb];
					bool mapped = false;
					if (srcSel != 0u && srcSel != 0xFFFFFFFFu) {
						const uint32_t nSeg = (srcSel & 3u) + 1u;
						for (uint32_t seg = 0u; seg < nSeg && seg < 4u; ++seg) {
							if (((srcSel >> (16u + seg * 4u)) & 0xFu) == pipe) mapped = true;
						}
					}
					canLatch = mapped &&
					           (otgCtrl & (1u << 16)) != 0u &&
					           (vtgCtrl & (1u << 31)) != 0u &&
					           (pgStat & rdna4det::kDomainPgPwrStatusMask) == 0u &&
					           (hubpClk & rdna4modeset::kHubpClkEnableBit) != 0u &&
					           (hubpCtl & rdna4modeset::kHubpBlankEnBit) == 0u;
				} else if (prevCur > 0u) {
					const uint32_t hb = pipe * rdna4modeset::kSeg2HubpStride;
					const uint32_t hubpClk = s->regs[seg2 + rdna4modeset::kSeg2Hubp0ClkCntl + hb];
					canLatch = (hubpClk & rdna4modeset::kHubpClkEnableBit) != 0u;
				}
			}
			const uint32_t nextCur = canLatch ? sz : prevCur;
			val = (val & ~rdna4det::kDetCurMask) | (nextCur << rdna4det::kDetCurShift);
		}
		// Capture VPG SRAM writes (DIO VPG0..3 and HPO HDMI VPG4)
		const uint32_t seg3 = segBase(3u);
		if (absDw == seg2 + rdna4modeset::kSeg2Vpg0AccessCtrl + db) {
			s->vpgIndex = val & 0xFFu;
		} else if (absDw == seg2 + rdna4modeset::kSeg2Vpg0PacketData + db) {
			const uint32_t slot = s->vpgIndex / 9u;
			const uint32_t dw = s->vpgIndex % 9u;
			if (slot < 16u && dw < 9u) s->vpgSlots[slot][dw] = val;
			++s->vpgIndex;
		} else if (absDw == seg3 + DCN41_SEG3_VPG4_GEN_PKT_ACCESS_CTRL) {
			s->vpg4Index = val & 0xFFu;
		} else if (absDw == seg3 + DCN41_SEG3_VPG4_GEN_PKT_DATA) {
			const uint32_t slot = s->vpg4Index / 9u;
			const uint32_t dw = s->vpg4Index % 9u;
			if (slot < 16u && dw < 9u) s->vpg4Slots[slot][dw] = val;
			++s->vpg4Index;
		}
		// Emulate HPO HDMI clock-on and reset-done status bits
		if (absDw == seg3 + DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL) {
			val = (val & ~DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK) |
			      ((val & DCN41_HDMI_LE_CLK_EN_MASK) ? DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK : 0u);
		} else if (absDw == seg3 + DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL) {
			val = (val & ~(DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK)) |
			      ((val & DCN41_HDMI_SE_CLK_EN_MASK)
			           ? (DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK)
			           : 0u);
		} else if (absDw == seg3 + DCN41_SEG3_HDMI_TB_ENC_CONTROL) {
			val = (val & ~DCN41_HDMI_TB_CTRL_RESET_DONE_MASK) |
			      ((val & DCN41_HDMI_TB_CTRL_RESET_MASK) ? DCN41_HDMI_TB_CTRL_RESET_DONE_MASK : 0u);
		} else if (absDw == seg3 + DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0) {
			val = (val & ~DCN41_HDMI_SE_FIFO_RESET_DONE_MASK) |
			      ((val & DCN41_HDMI_SE_FIFO_RESET_MASK) ? DCN41_HDMI_SE_FIFO_RESET_DONE_MASK : 0u);
		}
		s->regs[absDw] = val;
		++s->writeCount;
		if (absDw == seg2 + rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + db) {
			if (s->activeFramePeriodUs > 0ULL && s->nowUsVal >= s->lastFrameUs) {
				const uint64_t adv = (s->nowUsVal - s->lastFrameUs) / s->activeFramePeriodUs;
				if (adv > 0ULL) {
					s->frameCounter += static_cast<uint32_t>(adv);
					s->lastFrameUs += adv * s->activeFramePeriodUs;
				}
			}
			s->gen0Writes.push_back({ s->frameCounter, val });
		}
		return true;
	}

	static uint64_t now(void *c) {
		return static_cast<FakeHdmiHw *>(c)->nowUsVal;
	}

	static void delay(void *c, uint32_t us) {
		static_cast<FakeHdmiHw *>(c)->nowUsVal += us;
	}

	static bool dmub(void *c, const uint32_t dw[16]) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		s->dmubHeaders.push_back(dw[0]);
		std::array<uint32_t, 16> copy {};
		for (size_t i = 0u; i < 16u; ++i) copy[i] = dw[i];
		s->dmubCmds.push_back(copy);
		s->mmioTrace.push_back({ true, kTraceDmub, dw[0], dw[1] });
		if (dw[0] == rdna4dpms::kDmubHdrXmit &&
		    ((dw[1] >> 8) & 0xFFu) == rdna4dpms::kAtomXmitDisable && s->frl_attached()) {
			++s->phyOffWhileFrlAttached;
		}
		if (s->failDmubOnCall != 0u && s->dmubCmds.size() == s->failDmubOnCall) {
			return false;
		}
		if (dw[0] == rdna4dpms::kDmubHdrXmit) {
			const uint8_t action = static_cast<uint8_t>((dw[1] >> 8) & 0xFFu);
			if (action == rdna4dpms::kAtomXmitEnable) s->phyPllRunning = true;
			else if (action == rdna4dpms::kAtomXmitDisable) s->phyPllRunning = false;
		}
		return true;
	}

	// Any of the three registers that tie PHY{linkIdx} to the HPO HDMI encoder.
	bool frl_attached() {
		const uint32_t seg2 = segBase(2u);
		const uint32_t charClk = regs[seg2 + DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL];
		const uint32_t mux = regs[seg2 + DCN41_SEG2_PHY_MUX0_CONTROL + linkIdx * DCN41_SEG2_PHY_MUX_STRIDE];
		const uint32_t symClk = regs[seg2 + DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + linkIdx];
		return ((charClk & DCN41_HDMICHARCLK0_EN_MASK) != 0u &&
		        ((charClk & DCN41_HDMICHARCLK0_SRC_SEL_MASK) >> DCN41_HDMICHARCLK0_SRC_SEL_SHIFT) == linkIdx) ||
		       (mux & DCN41_PHY_MUX_ENC_TYPE_MASK) != DCN41_PHY_MUX_ENC_TYPE_DIG ||
		       (symClk & DCN41_PHYSYMCLK_SRC_SEL_MASK) != 0u;
	}

	static bool scdc_rd(void *c, uint32_t, uint8_t regOff, uint8_t *dst, uint32_t len) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		if (s->failScdcReadCount > 0u &&
		    (s->failScdcReadOff == 0xFFu || s->failScdcReadOff == regOff) &&
		    (s->failScdcReadOnStep == SIZE_MAX || s->failScdcReadOnStep == s->frlStepCursor)) {
			if (s->failScdcReadAfterPolls > 0u) {
				--s->failScdcReadAfterPolls;
			} else {
				--s->failScdcReadCount;
				return false;
			}
		}
		for (uint32_t i = 0u; i < len; ++i) {
			const uint8_t addr = static_cast<uint8_t>(regOff + i);
			if (addr == rdna4hdmi::kScdcStatusFlags0) {
				dst[i] = s->fltReady ? rdna4hdmi::kScdcStatFltReady : 0u;
			} else if (addr == rdna4hdmi::kScdcUpdateFlags0) {
				if (s->scdc[rdna4hdmi::kScdcConfig1] == 0u) {
					dst[i] = s->staleUpdateFlags0;
				} else if (s->frlStepCursor < s->frlScript.size()) {
					if (s->fltUpdatePollsSeen < s->fltUpdateDelayPolls) {
						++s->fltUpdatePollsSeen;
						dst[i] = s->fltUpdateIdleVal;
					} else {
						dst[i] = rdna4hdmi::kScdcUpdFltUpdate;
					}
				} else if (s->frlStartAck) {
					dst[i] = rdna4hdmi::kScdcUpdFrlStart;
				} else {
					dst[i] = 0u;
				}
			} else if (addr == rdna4hdmi::kScdcStatusFlags1 && s->frlStepCursor < s->frlScript.size()) {
				dst[i] = s->frlScript[s->frlStepCursor].ltp01;
			} else if (addr == rdna4hdmi::kScdcStatusFlags2 && s->frlStepCursor < s->frlScript.size()) {
				dst[i] = s->frlScript[s->frlStepCursor].ltp23;
			} else {
				auto it = s->scdc.find(addr);
				dst[i] = (it != s->scdc.end()) ? it->second : 0u;
			}
		}
		return true;
	}

	static bool scdc_wr(void *c, uint32_t, uint8_t regOff, const uint8_t *src, uint32_t len) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		if (s->failScdcWriteCount > 0u &&
		    (s->failScdcWriteOff == 0xFFu || s->failScdcWriteOff == regOff)) {
			--s->failScdcWriteCount;
			return false;
		}
		for (uint32_t i = 0u; i < len; ++i) {
			const uint8_t addr = static_cast<uint8_t>(regOff + i);
			if (addr == rdna4hdmi::kScdcUpdateFlags0) {
				if (s->scdc[rdna4hdmi::kScdcConfig1] == 0u) {
					s->staleUpdateFlags0 &= static_cast<uint8_t>(~src[i]);
					++s->staleUpdateClears;
				} else if ((src[i] & rdna4hdmi::kScdcUpdFltUpdate) != 0u) {
					if (s->frlStepCursor < s->frlScript.size()) ++s->frlStepCursor;
					s->fltUpdatePollsSeen = 0u;
				}
			} else {
				if (addr == rdna4hdmi::kScdcTmdsConfig) {
					++s->scdcTmdsConfigWrites;
					if (s->sinkClearsScdcBeforePhy && !s->phyPllRunning) {
						s->scdc[addr] = 0u;
						continue;
					}
				}
				s->scdc[addr] = src[i];
			}
		}
		return true;
	}

	static void scdc_last_err(void *c, uint32_t *st, uint32_t *arb, uint32_t *sw) {
		const auto *s = static_cast<const FakeHdmiHw *>(c);
		if (st) *st = s->scdcLastErrStatus;
		if (arb) *arb = s->scdcLastErrArb;
		if (sw) *sw = s->scdcLastErrSw;
	}

	static bool frl_phy(void *c, uint32_t action, uint8_t rateCode, uint8_t ffeLevel, const uint8_t ltp[4]) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		s->lastPhyAction = static_cast<uint8_t>(action);
		s->lastPhyRate = rateCode;
		s->lastPhyFfe = ffeLevel;
		if (ltp) {
			for (size_t i = 0u; i < 4u; ++i) s->lastPhyLtp[i] = ltp[i];
			if (action == 2u) s->phyLtpHistory.push_back(s->lastPhyLtp);
		}
		s->phyActions.push_back(static_cast<uint8_t>(action));
		const uint32_t seg2 = segBase(2u);
		const uint32_t seg3 = segBase(3u);
		if (action == 1u) {
			if (!s->sawFirstPhyEnable) {
				s->sawFirstPhyEnable = true;
				const auto it = s->regs.find(seg2 + DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL);
				if (it != s->regs.end() && (it->second & DCN41_HDMICHARCLK0_EN_MASK) != 0u) {
					s->charClkMuxedBeforePhyEnable = true;
				}
			}
			// Emulate hdmi_frl_phy_op(1): char clocks enabled AFTER DMUB PHY enable, then link clk on.
			s->regs[seg2 + DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL] =
			    ((s->linkIdx & 7u) << DCN41_HDMICHARCLK0_SRC_SEL_SHIFT) | DCN41_HDMICHARCLK0_EN_MASK;
			s->regs[seg2 + DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + s->linkIdx] =
			    (DCN41_PHYSYMCLK_SRC_PHYD18CLK << DCN41_PHYSYMCLK_SRC_SEL_SHIFT) | DCN41_PHYSYMCLK_EN_MASK;
			s->regs[seg3 + DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL] =
			    DCN41_HDMI_LE_CLK_EN_MASK | DCN41_HDMI_LE_CLK_ON_CHARCLK_MASK;
		} else if (action == 0u) {
			const auto it = s->regs.find(seg2 + DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL);
			if (it != s->regs.end() && (it->second & DCN41_HDMICHARCLK0_EN_MASK) == 0u) {
				s->phyDisableAfterClocksOff = true;
			}
			s->regs[seg3 + DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL] = 0u;
			s->regs[seg2 + DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL] &= ~DCN41_HDMICHARCLK0_EN_MASK;
			s->regs[seg2 + DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + s->linkIdx] &= ~DCN41_PHYSYMCLK_SRC_SEL_MASK;
		}
		return true;
	}

	static bool raise_clks(void *c, uint32_t dispKhz, uint32_t dppKhz) {
		auto *s = static_cast<FakeHdmiHw *>(c);
		if (s->raiseClockCalls == 0u && s->writeCount == 0u) {
			s->raiseClocksBeforeAnyWrite = true;
		}
		++s->raiseClockCalls;
		s->lastDispClkKhz = dispKhz;
		s->lastDppClkKhz = dppKhz;
		if (s->maxClockCeilingKhz > 0u &&
		    (dispKhz > s->maxClockCeilingKhz || dppKhz > s->maxClockCeilingKhz)) {
			return false;
		}
		return !s->failRaiseClocks;
	}

	rdna4hdmi::HdmiHw iface() {
		return { this, rd, wr, now, delay, dmub, scdc_rd, scdc_wr, frl_phy, raise_clks, 0u, scdc_last_err };
	}

	void extract_vpg_slot(uint32_t slot, uint8_t out[36]) const {
		for (uint32_t dw = 0u; dw < 9u; ++dw) {
			const uint32_t w = vpgSlots[slot][dw];
			out[dw * 4u + 0u] = static_cast<uint8_t>(w & 0xFFu);
			out[dw * 4u + 1u] = static_cast<uint8_t>((w >> 8) & 0xFFu);
			out[dw * 4u + 2u] = static_cast<uint8_t>((w >> 16) & 0xFFu);
			out[dw * 4u + 3u] = static_cast<uint8_t>((w >> 24) & 0xFFu);
		}
	}
};

void test_hdmi_rate_selector_all_modes() {
	using namespace rdna4hdmi;

	expect(hdmi_frl_boot_enabled(false, 0u), "garnet-hdmi-frl default ON");
	expect(!hdmi_frl_boot_enabled(true, 0u), "garnet-hdmi-frl=0 kill-switch disables FRL");
	expect(hdmi_frl_boot_enabled(true, 1u), "garnet-hdmi-frl=1 keeps FRL enabled");

	// Verify all 6 FRL rate specs strictly monotonic and non-zero
	uint64_t prevEff = 0ULL;
	for (uint8_t c = 1u; c <= 6u; ++c) {
		const auto sp = frl_rate_spec(frl_rate_from_code(c));
		expect(sp.rawKbps > 0ULL && sp.effectivePayloadKbps > prevEff, "FRL rate table monotonic");
		prevEff = sp.effectivePayloadKbps;
	}

	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();

	// 1. 1080p60 8bpc SDR -> HDMI TMDS <= 340 MHz, no scrambling
	const auto t1080p60 = make_timing(1920u, 1080u, 280u, 45u, 148500000ULL);
	const auto p1080 = plan_hdmi_mode(t1080p60, caps21, scdcOk, 8u, false, true);
	expect(p1080.status == HdmiPlanStatus::Ok && p1080.transport == HdmiTransport::HdmiTmds &&
	       !p1080.scrambling && p1080.scdcTmdsConfig == 0x00u,
	       "1080p60 8bpc SDR selects TMDS without scrambling");

	// 2. 4K60 8bpc SDR (594 MHz) -> HDMI 2.0 TMDS > 340 MHz with SCDC scrambling + 1/40 ratio
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto p4k60Sdr = plan_hdmi_mode(t4k60, caps21, scdcOk, 8u, false, false);
	expect(p4k60Sdr.status == HdmiPlanStatus::Ok && p4k60Sdr.transport == HdmiTransport::HdmiTmds &&
	       p4k60Sdr.scrambling && p4k60Sdr.clockRatio1to40 && p4k60Sdr.scdcTmdsConfig == 0x03u,
	       "4K60 8bpc SDR selects HDMI 2.0 TMDS with SCDC scrambling & 1/40 ratio");

	// Without readable SCDC, >340 MHz TMDS fails closed
	rdna4hdmiauto::ScdcProbe noScdc {};
	noScdc.attempted = true;
	noScdc.readable = false;
	const auto p4k60NoScdc = plan_hdmi_mode(t4k60, caps21, noScdc, 8u, false, false);
	expect(p4k60NoScdc.status == HdmiPlanStatus::ScdcRequiredMissing,
	       "4K60 TMDS >340 MHz refused without readable SCDC");

	// 3. 4K60 10bpc HDR10 (742.5 MHz char rate > 600 MHz TMDS) -> FRL 4x6G
	const auto p4k60Hdr = plan_hdmi_mode(t4k60, caps21, scdcOk, 10u, true, true);
	expect(p4k60Hdr.status == HdmiPlanStatus::Ok && p4k60Hdr.transport == HdmiTransport::HdmiFrl &&
	       p4k60Hdr.frlRate == FrlRate::R4x6 && p4k60Hdr.hdr10,
	       "4K60 10bpc HDR10 selects FRL 4x6G");
	expect(plan_hdmi_mode(t4k60, caps21, scdcOk, 10u, true, false).status == HdmiPlanStatus::FrlDisabled,
	       "4K60 10bpc HDR10 fails closed when FRL disabled");

	// 4. 4K120 8bpc SDR (1188 MHz) -> FRL 4x10G; 4K120 10bpc HDR10 -> FRL 4x12G
	const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
	const auto p4k120Sdr = plan_hdmi_mode(t4k120, caps21, scdcOk, 8u, false, true);
	const auto p4k120Hdr = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
	expect(p4k120Sdr.status == HdmiPlanStatus::Ok && p4k120Sdr.frlRate == FrlRate::R4x10,
	       "4K120 8bpc SDR selects FRL 4x10G");
	expect(p4k120Hdr.status == HdmiPlanStatus::Ok && p4k120Hdr.frlRate == FrlRate::R4x12,
	       "4K120 10bpc HDR10 selects FRL 4x12G");

	// 5. 4K144 CVT-RB2 (~1285 MHz): 8bpc SDR -> 4x10G, 10bpc HDR10 -> 4x12G
	const auto t4k144 = make_timing(3840u, 2160u, 80u, 112u, 1285000000ULL);
	expect(plan_hdmi_mode(t4k144, caps21, scdcOk, 8u, false, true).frlRate == FrlRate::R4x10,
	       "4K144 8bpc SDR selects FRL 4x10G");
	expect(plan_hdmi_mode(t4k144, caps21, scdcOk, 10u, true, true).frlRate == FrlRate::R4x12,
	       "4K144 10bpc HDR10 selects FRL 4x12G");

	// 6. 1440p240 CVT-RB2 (~985 MHz): 8bpc SDR -> 4x8G, 10bpc HDR10 -> 4x10G
	const auto t1440p240 = make_timing(2560u, 1440u, 80u, 115u, 985000000ULL);
	expect(plan_hdmi_mode(t1440p240, caps21, scdcOk, 8u, false, true).frlRate == FrlRate::R4x8,
	       "1440p240 8bpc SDR selects FRL 4x8G");
	expect(plan_hdmi_mode(t1440p240, caps21, scdcOk, 10u, true, true).frlRate == FrlRate::R4x10,
	       "1440p240 10bpc HDR10 selects FRL 4x10G");

	// 7. 4K240 10bpc uncompressed (>48 Gbps) fails closed, while 12 bpp DSC fits FRL 4x8G
	const auto t4k240 = make_timing(3840u, 2160u, 80u, 180u, 2200000000ULL);
	expect(plan_hdmi_mode(t4k240, caps21, scdcOk, 10u, true, true).status == HdmiPlanStatus::ExceedsLinkBandwidth,
	       "4K240 10bpc uncompressed exceeds 4x12G FRL");
	const auto p4k240Dsc = plan_hdmi_mode(t4k240, caps21, scdcOk, 10u, true, true, 192u);
	expect(p4k240Dsc.status == HdmiPlanStatus::Ok && p4k240Dsc.frlRate == FrlRate::R4x8 && p4k240Dsc.useDsc,
	       "4K240 10bpc HDR10 with 12bpp DSC selects FRL 4x8G");

	// Sink FRL cap respected (e.g. maxFrlCode=4 -> 4x8G cannot run 4K120 10bpc)
	const auto caps32g = make_hdmi21_caps(4u, 600000u);
	expect(plan_hdmi_mode(t4k120, caps32g, scdcOk, 10u, true, true).status == HdmiPlanStatus::ExceedsLinkBandwidth,
	       "4K120 10bpc rejected on 32G FRL sink");

	// 8. SDR 10->8 bpc TMDS fallback when 10-bpc exceeds TMDS/SCDC ceiling (HDR10 stays strictly fail-closed)
	const auto p4k60Sdr10Fb = plan_hdmi_mode_with_sdr_fallback(t4k60, caps21, scdcOk, 10u, false, false);
	expect(p4k60Sdr10Fb.status == HdmiPlanStatus::Ok &&
	       p4k60Sdr10Fb.transport == HdmiTransport::HdmiTmds &&
	       p4k60Sdr10Fb.bpc == 8u && !p4k60Sdr10Fb.hdr10 &&
	       p4k60Sdr10Fb.scrambling && p4k60Sdr10Fb.scdcTmdsConfig == 0x03u,
	       "HDMI 2.0 4K60 SDR 10-bpc falls back cleanly to 8-bpc scrambled TMDS when FRL disabled");

	rdna4hdmiauto::HdmiSinkCaps caps14 {};
	caps14.valid = true;
	caps14.isHdmi = true;
	caps14.hasHfVsdb = false;
	caps14.scdcPresent = false;
	caps14.maxTmdsClockKhz = 340000u;
	caps14.maxFrlRateCode = 0u;
	const auto t4k30 = make_timing(3840u, 2160u, 560u, 90u, 297000000ULL);
	const auto p4k30Sdr10Fb = plan_hdmi_mode_with_sdr_fallback(t4k30, caps14, noScdc, 10u, false, false);
	expect(p4k30Sdr10Fb.status == HdmiPlanStatus::Ok &&
	       p4k30Sdr10Fb.transport == HdmiTransport::HdmiTmds &&
	       p4k30Sdr10Fb.bpc == 8u && !p4k30Sdr10Fb.scrambling &&
	       p4k30Sdr10Fb.scdcTmdsConfig == 0x00u,
	       "HDMI 1.4 4K30 SDR 10-bpc falls back cleanly to 8-bpc TMDS");

	// HDMI 2.0 4K30 without readable SCDC (371.25 MHz 10-bpc > 340 MHz) falls back to 297 MHz 8-bpc TMDS
	const auto p4k30NoScdcFb = plan_hdmi_mode_with_sdr_fallback(t4k30, caps21, noScdc, 10u, false, false);
	expect(p4k30NoScdcFb.status == HdmiPlanStatus::Ok && p4k30NoScdcFb.bpc == 8u && !p4k30NoScdcFb.scrambling,
	       "HDMI 2.0 4K30 SDR 10-bpc without SCDC falls back to 8-bpc TMDS");

	// Lower-clock SDR 10-bpc mode that fits within TMDS stays at 10-bpc (no unnecessary fallback)
	const auto p1080Sdr10 = plan_hdmi_mode_with_sdr_fallback(t1080p60, caps21, scdcOk, 10u, false, false);
	expect(p1080Sdr10.status == HdmiPlanStatus::Ok && p1080Sdr10.transport == HdmiTransport::HdmiTmds &&
	       p1080Sdr10.bpc == 10u,
	       "1080p60 SDR 10-bpc stays at 10-bpc TMDS without falling back");

	// HDR10 must NEVER fall back to 8-bpc when FRL is disabled
	const auto p4k60HdrNoFb = plan_hdmi_mode_with_sdr_fallback(t4k60, caps21, scdcOk, 10u, true, false);
	expect(p4k60HdrNoFb.status == HdmiPlanStatus::FrlDisabled,
	       "4K60 HDR10 10-bpc remains strictly fail-closed when FRL disabled");

	// Mode exceeding even 8-bpc TMDS (4K120 @ 1188 MHz) still rejects when FRL disabled
	const auto p4k120NoFb = plan_hdmi_mode_with_sdr_fallback(t4k120, caps21, scdcOk, 10u, false, false);
	expect(p4k120NoFb.status == HdmiPlanStatus::FrlDisabled,
	       "4K120 SDR still fails closed when even 8-bpc exceeds TMDS ceiling");
}

void test_cta_infoframe_packers() {
	using namespace rdna4hdmi;

	// SDR AVI InfoFrame (v2)
	AviInfoParams sdrAvi {};
	sdrAvi.encoding = HdmiPixelEncoding::Rgb444;
	sdrAvi.colorimetry = HdmiColorimetry::DefaultSrgb;
	sdrAvi.quantRange = HdmiQuantRange::Full;
	sdrAvi.vic = 16u; // 1080p60
	uint8_t aviPkt[36] {};
	pack_hdmi_avi_infoframe(sdrAvi, aviPkt);
	expect(aviPkt[0] == 0x82u && aviPkt[1] == 0x02u && aviPkt[2] == 0x0Du, "SDR AVI header v2 len 13");
	expect((aviPkt[4u + 3u] & 0x80u) != 0u && ((aviPkt[4u + 5u] >> 4) & 3u) == 0u,
	       "SDR AVI defaults to ITC=1 CN=0 (IT Graphics)");
	expect(aviPkt[4u + 4u] == 16u, "SDR AVI VIC == 16");
	expect(verify_cta_infoframe_checksum(aviPkt), "SDR AVI CTA-861 checksum valid");

	// Explicit ITC=0 clears PB3[7] and PB5[5:4]
	AviInfoParams videoAvi = sdrAvi;
	videoAvi.itContent = false;
	videoAvi.contentType = 3u;
	pack_hdmi_avi_infoframe(videoAvi, aviPkt);
	expect((aviPkt[4u + 3u] & 0x80u) == 0u && (aviPkt[4u + 5u] & 0x30u) == 0u,
	       "AVI ITC=0 clears PB3[7] and PB5[5:4]");
	expect(verify_cta_infoframe_checksum(aviPkt), "AVI ITC=0 CTA-861 checksum valid");

	// Explicit ITC=1 with CN=3 (Game)
	AviInfoParams gameAvi = sdrAvi;
	gameAvi.itContent = true;
	gameAvi.contentType = 3u;
	pack_hdmi_avi_infoframe(gameAvi, aviPkt);
	expect((aviPkt[4u + 3u] & 0x80u) != 0u && ((aviPkt[4u + 5u] >> 4) & 3u) == 3u,
	       "AVI ITC=1 CN=3 encodes Game content type");
	expect(verify_cta_infoframe_checksum(aviPkt), "AVI ITC=1 CN=3 CTA-861 checksum valid");

	// HDMI 2.1 Forum VSIF (HF-VSIF) packer: ALLM-only (PB5=0x02 / CCBPC=0)
	uint8_t hfPkt[36] {};
	pack_hdmi_hf_vsif_infoframe(/*allmMode=*/true, hfPkt);
	expect(hfPkt[0] == 0x81u && hfPkt[1] == 0x01u && hfPkt[2] == 0x05u, "HF-VSIF header 0x81 v1 len 5");
	expect(hfPkt[4u + 1u] == 0xD8u && hfPkt[4u + 2u] == 0x5Du && hfPkt[4u + 3u] == 0xC4u &&
	       hfPkt[4u + 4u] == 0x01u,
	       "HF-VSIF carries HDMI Forum OUI 0xC45DD8 and version 1");
	expect(hfPkt[4u + 5u] == 0x02u, "HF-VSIF ALLM=1 encodes CCBPC=0 and ALLM_Mode=1");
	expect(verify_cta_infoframe_checksum(hfPkt), "HF-VSIF ALLM=1 checksum valid");

	pack_hdmi_hf_vsif_infoframe(/*allmMode=*/false, hfPkt);
	expect(hfPkt[4u + 5u] == 0x00u && verify_cta_infoframe_checksum(hfPkt), "HF-VSIF ALLM=0 encodes PB5=0");

	// HDR10 BT.2020 AVI InfoFrame (v3)
	AviInfoParams hdrAvi {};
	hdrAvi.encoding = HdmiPixelEncoding::Rgb444;
	hdrAvi.colorimetry = HdmiColorimetry::Bt2020Rgb;
	hdrAvi.quantRange = HdmiQuantRange::Full;
	hdrAvi.vic = 97u; // 2160p60
	pack_hdmi_avi_infoframe(hdrAvi, aviPkt);
	expect(aviPkt[0] == 0x82u && aviPkt[1] == 0x03u, "BT.2020 AVI uses v3");
	expect(((aviPkt[4u + 2u] >> 6) & 3u) == 3u && ((aviPkt[4u + 3u] >> 4) & 7u) == 6u,
	       "BT.2020 AVI sets C=3 and EC=6");
	expect(verify_cta_infoframe_checksum(aviPkt), "BT.2020 AVI CTA-861 checksum valid");

	// HDR10 Static Metadata InfoFrame (CTA-861-G)
	const auto meta = rdna4modeset::defaultBt2020HdrMeta(1000u, 50u, 1000u, 400u);
	uint8_t hdrPkt[36] {};
	pack_hdmi_hdr_infoframe(meta, hdrPkt);
	expect(hdrPkt[0] == 0x87u && hdrPkt[1] == 0x01u && hdrPkt[2] == 0x1Au, "HDR SMD header 0x87 v1 len 26");
	expect(hdrPkt[4u + 1u] == 2u && hdrPkt[4u + 2u] == 0u, "HDR SMD EOTF=PQ(2), descriptor=Type1(0)");
	expect(verify_cta_infoframe_checksum(hdrPkt), "HDR SMD CTA-861 checksum valid");
}

void test_frl_training_state_machine() {
	using namespace rdna4hdmi;

	// 1. Multi-step training: pattern req -> FFE bump -> all lanes pass -> FRL_START
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0x55u, 0x55u }, // LTP5 on all 4 lanes
			{ 0xEEu, 0xEEu }, // FFE bump
			{ 0x00u, 0x00u }, // Pass
		};
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x12, FrlRate::R4x10);
		expect(r.status == FrlTrainStatus::Ok && r.trainedRate == FrlRate::R4x12 && r.ffeLevel == 1u,
		       "FRL training passes with LTP + FFE bump");
		expect((hw.scdc[kScdcConfig1] & 0x0Fu) == 6u, "SCDC CONFIG1 programmed to 4x12G");
	}

	// 2. Rate drop from 4x12G -> 4x10G allowed when minRequiredRate == 4x10G
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0xFFu, 0xFFu }, // Request rate drop
			{ 0x00u, 0x00u }, // Pass at 4x10G
		};
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x12, FrlRate::R4x10);
		expect(r.status == FrlTrainStatus::Ok && r.trainedRate == FrlRate::R4x10 && r.rateDrops == 1u,
		       "FRL training succeeds after 1 rate drop 4x12G -> 4x10G");
	}

	// 3. Rate drop below minRequiredRate fails closed and clears SCDC CONFIG1
	{
		FakeHdmiHw hw {};
		hw.frlScript = { { 0xFFu, 0xFFu } };
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x10, FrlRate::R4x10);
		expect(r.status == FrlTrainStatus::RateDropBelowMin, "FRL drop below min fails closed");
		expect(hw.scdc[kScdcConfig1] == 0u && hw.lastPhyAction == 0u, "failed FRL clears CONFIG1 and disables PHY");
	}

	// 4. FLT_READY timeout fails closed
	{
		FakeHdmiHw hw {};
		hw.fltReady = false;
		const auto r = train_hdmi_frl_link(hw.iface(), 3u, FrlRate::R4x8, FrlRate::R4x8);
		expect(r.status == FrlTrainStatus::FltReadyTimeout &&
		       r.diag.stage == FrlTrainStage::FltReadyPoll &&
		       r.diag.scdcOff == kScdcStatusFlags0,
		       "FLT_READY timeout fails closed with FltReadyPoll diag");
	}

	// 5. Transient SCDC NACK retry recovers cleanly + stale Update_Flags_0 cleared before Config_1
	{
		FakeHdmiHw hw {};
		hw.staleUpdateFlags0 = kScdcUpdFltUpdate | kScdcUpdFrlStart;
		hw.failScdcReadCount = 3u; // 3 transient NACKs on 0x40 FLT_READY poll (< max 5 retries)
		hw.failScdcReadOff = kScdcStatusFlags0;
		hw.failScdcWriteCount = 2u; // 2 transient NACKs on 0x31 Config_1 write
		hw.failScdcWriteOff = kScdcConfig1;
		hw.frlScript = {
			{ 0x55u, 0x55u },
			{ 0x00u, 0x00u },
		};
		const auto r = train_hdmi_frl_link(hw.iface(), 2u, FrlRate::R4x6, FrlRate::R4x6);
		expect(r.status == FrlTrainStatus::Ok && r.trainedRate == FrlRate::R4x6 &&
		       hw.staleUpdateFlags0 == 0u && hw.staleUpdateClears == 1u &&
		       hw.failScdcReadCount == 0u && hw.failScdcWriteCount == 0u,
		       "FRL training retries transient SCDC NACKs and clears stale Update_Flags_0 before Config_1");
	}

	// 6. Exhausted SCDC I2C error populates complete FrlTrainDiag (stage/off/i2cStatus/arb/sw)
	{
		FakeHdmiHw hw {};
		hw.failScdcReadCount = 250u; // persistent NACK across entire 1000 ms FltReadyPoll window
		hw.failScdcReadOff = kScdcStatusFlags0;
		hw.scdcLastErrStatus = 7u; // RDNA4DR_NACK
		hw.scdcLastErrArb = 0x00100004u;
		hw.scdcLastErrSw = 0x00000100u;
		const auto r = train_hdmi_frl_link(hw.iface(), 2u, FrlRate::R4x6, FrlRate::R4x6);
		expect(r.status == FrlTrainStatus::ScdcIoError &&
		       r.diag.stage == FrlTrainStage::FltReadyPoll &&
		       r.diag.scdcOff == kScdcStatusFlags0 &&
		       r.diag.i2cStatus == 7u &&
		       r.diag.arb == 0x00100004u &&
		       r.diag.swStatus == 0x00000100u,
		       "exhausted SCDC read error returns ScdcIoError with populated FrlTrainDiag");
	}

	// 7. Mixed LTS:3 0x0E FFE + non-FFE LTP in same step programs BOTH FFE (action=4) and LTP (action=2)
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0x65u, 0x87u }, // Step 1: lane0=5, lane1=6, lane2=7, lane3=8
			{ 0x5Eu, 0xE6u }, // Step 2: lane0=0x0E (FFE), lane1=5, lane2=6, lane3=0x0E (FFE)
			{ 0x00u, 0x00u }, // Step 3: pass
		};
		const auto r = train_hdmi_frl_link(hw.iface(), 2u, FrlRate::R4x6, FrlRate::R4x6);
		expect(r.status == FrlTrainStatus::Ok && r.ffeLevel == 1u &&
		       hw.phyLtpHistory.size() == 2u &&
		       hw.phyLtpHistory[1][0] == 5u && hw.phyLtpHistory[1][1] == 5u &&
		       hw.phyLtpHistory[1][2] == 6u && hw.phyLtpHistory[1][3] == 8u,
		       "mixed LTS:3 0x0E FFE + LTP programs both FFE and preserved/updated lane LTPs");
	}

	// 8. Exhausted FFE (sink still requests 0x0E at maxFfeLevel) triggers clean rate drop
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0xEEu, 0xEEu }, // FFE 0 -> 1
			{ 0xEEu, 0xEEu }, // FFE already at maxFfeLevel=1 -> rate drop 4x12G -> 4x10G
			{ 0x00u, 0x00u }, // pass at 4x10G
		};
		const auto r = train_hdmi_frl_link(hw.iface(), 2u, FrlRate::R4x12, FrlRate::R4x10, /*maxFfeLevel=*/1u);
		expect(r.status == FrlTrainStatus::Ok && r.trainedRate == FrlRate::R4x10 && r.rateDrops == 1u,
		       "exhausted FFE request triggers rate drop 4x12G -> 4x10G cleanly");
	}

	// 9. Graceful FRL fallback planner: 4K60 10bpc -> FRL+DSC (HDR10/DSC sink) or 8bpc TMDS (SDR)
	{
		const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
		auto capsDsc = make_hdmi21_caps(6u, 600000u);
		capsDsc.dsc12Supported = true;
		capsDsc.dsc10bpc = true;
		capsDsc.dscMaxFrlRateCode = 6u;
		capsDsc.dscMaxSlicesCode = 3u; // 4 slices @ 340 MHz
		capsDsc.dscTotalChunkKBytesValid = true;
		capsDsc.dscTotalChunkKBytes = 30u;
		const auto scdcOk = make_scdc_ok();

		const auto base10Hdr = plan_hdmi_mode(t4k60, capsDsc, scdcOk, 10u, true, true);
		expect(base10Hdr.status == HdmiPlanStatus::Ok && base10Hdr.transport == HdmiTransport::HdmiFrl &&
		       base10Hdr.frlRate == FrlRate::R4x6 && !base10Hdr.useDsc,
		       "4K60 10bpc HDR10 baseline selects uncompressed 4x6G FRL");

		const auto fbDsc = plan_hdmi_frl_fallback_mode(t4k60, capsDsc, scdcOk, base10Hdr, true, true, true);
		expect(fbDsc.status == HdmiPlanStatus::Ok && fbDsc.transport == HdmiTransport::HdmiFrl &&
		       fbDsc.useDsc && fbDsc.bpc == 10u && fbDsc.hdr10 &&
		       frl_rate_code(fbDsc.frlRate) < frl_rate_code(FrlRate::R4x6),
		       "4K60 10bpc HDR10 FRL fallback selects compressed FRL+DSC below 4x6G");

		const auto base10Sdr = plan_hdmi_mode(t4k60, capsDsc, scdcOk, 10u, false, true);
		const auto fbTmds = plan_hdmi_frl_fallback_mode(t4k60, capsDsc, scdcOk, base10Sdr, false, true, false);
		expect(fbTmds.status == HdmiPlanStatus::Ok && fbTmds.transport == HdmiTransport::HdmiTmds &&
		       fbTmds.bpc == 8u && fbTmds.scrambling && fbTmds.clockRatio1to40,
		       "4K60 10bpc SDR FRL fallback steps down to 8bpc scrambled TMDS 594 MHz");

		auto capsNoDsc = make_hdmi21_caps(6u, 600000u);
		const auto fbHdrNoDsc = plan_hdmi_frl_fallback_mode(t4k60, capsNoDsc, scdcOk, base10Hdr, true, true, true);
		expect(fbHdrNoDsc.status != HdmiPlanStatus::Ok,
		       "4K60 10bpc HDR10 without DSC fails closed instead of downgrading HDR10 to 8bpc TMDS");

		const HdmiPriorLink prior4k60Tmds8 {
			HdmiTransport::HdmiTmds, 594000u, 8u,
			static_cast<uint8_t>(kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
			FrlRate::None, true
		};
		expect(should_skip_redundant_tmds_fallback(true, true, false, prior4k60Tmds8, fbTmds),
		       "rolled-back identical 8bpc TMDS fallback is reused without redundant teardown");
		expect(!should_skip_redundant_tmds_fallback(false, true, false, prior4k60Tmds8, fbTmds) &&
		       !should_skip_redundant_tmds_fallback(true, false, false, prior4k60Tmds8, fbTmds) &&
		       !should_skip_redundant_tmds_fallback(true, true, true, prior4k60Tmds8, fbTmds) &&
		       !should_skip_redundant_tmds_fallback(true, true, false, prior4k60Tmds8, fbDsc),
		       "redundant TMDS fallback skip requires rollback, sameTiming, SDR, and non-FRL match");
		expect(kMaxFrlReadyPolls == 300u && kFrlPollStepUs == 5000u &&
		       kFrlReadyNackStepUs == 10000u && kFrlReadyNackMaxBudgetUs == 1500000u &&
		       kFrlReadyTotalMaxBudgetUs == 2000000u &&
		       kFrlPostXmitDisableSettleUs == 50000u && kFrlPostClearSettleUs == 10000u &&
		       kFrlFallbackReadyBudgetMs == 1000u,
		       "FRL SCDC poll and settle timing budgets match HDMI 2.1a LTS:2/LTS:3 cadence");

		// Primary HDMI SDR >8-bpc TMDS failure fallback (e.g. 1080p60 10bpc TMDS underflow -> 8bpc TMDS).
		const auto t1080p60 = make_timing(1920u, 1080u, 280u, 45u, 148500000ULL);
		const auto capsHdmi20 = make_hdmi21_caps(/*maxFrlCode=*/0u, /*maxTmdsKhz=*/600000u);
		const auto base1080Tmds10 = plan_hdmi_mode(t1080p60, capsHdmi20, scdcOk, 10u, false, false);
		expect(base1080Tmds10.status == HdmiPlanStatus::Ok &&
		       base1080Tmds10.transport == HdmiTransport::HdmiTmds &&
		       base1080Tmds10.bpc == 10u,
		       "1080p60 10bpc SDR on HDMI 2.0 selects 10bpc TMDS");

		const auto fb1080Tmds8 = plan_hdmi_tmds_sdr_fallback_mode(
		    t1080p60, capsHdmi20, scdcOk, base1080Tmds10, /*hdr10=*/false);
		expect(fb1080Tmds8.status == HdmiPlanStatus::Ok &&
		       fb1080Tmds8.transport == HdmiTransport::HdmiTmds &&
		       fb1080Tmds8.bpc == 8u &&
		       fb1080Tmds8.pixelEncoding == HdmiPixelEncoding::Rgb444,
		       "1080p60 10bpc SDR TMDS failure falls back to 8bpc RGB TMDS");

		const auto fb1080Hdr = plan_hdmi_tmds_sdr_fallback_mode(
		    t1080p60, capsHdmi20, scdcOk, base1080Tmds10, /*hdr10=*/true);
		expect(fb1080Hdr.status != HdmiPlanStatus::Ok,
		       "1080p60 10bpc HDR10 TMDS failure stays fail-closed (no 8bpc downgrade)");

		const auto fbAlready8 = plan_hdmi_tmds_sdr_fallback_mode(
		    t1080p60, capsHdmi20, scdcOk, fb1080Tmds8, /*hdr10=*/false);
		expect(fbAlready8.status != HdmiPlanStatus::Ok,
		       "8bpc TMDS failure has no further TMDS bpc fallback");

		const auto fbFrlIgnored = plan_hdmi_tmds_sdr_fallback_mode(
		    t4k60, capsDsc, scdcOk, base10Sdr, /*hdr10=*/false);
		expect(fbFrlIgnored.status != HdmiPlanStatus::Ok,
		       "TMDS SDR fallback ignores FRL plans (handled by plan_hdmi_frl_fallback_mode)");

		const HdmiPriorLink prior1080Tmds8 {
			HdmiTransport::HdmiTmds, 148500u, 8u, 0u, FrlRate::None, true
		};
		expect(should_skip_redundant_tmds_fallback(true, true, false, prior1080Tmds8, fb1080Tmds8),
		       "rolled-back 1080p60 8bpc TMDS fallback reuses restored link without redundant teardown");
	}

	// 10. Multi-ten-ms transient SCDC NACK burst during LTS:3 FltUpdatePoll recovers within 200 ms T_FLT;
	//     persistent all-NACK across the entire 200 ms poll window still fails closed with ScdcIoError.
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0x65u, 0x87u }, // Step 0: lane0=5, lane1=6, lane2=7, lane3=8
			{ 0x00u, 0x00u }, // Step 1: pass after transient SCDC NACK burst
		};
		hw.fltUpdateDelayPolls = 1u;
		hw.fltUpdateIdleVal = 0x03u; // Status_Update | CED_Update without FLT_UPDATE
		hw.failScdcReadOnStep = 1u;
		hw.failScdcReadAfterPolls = 1u; // 1 good poll (0x03), then 8 consecutive NACKs (40 ms @ 5 ms)
		hw.failScdcReadCount = 8u;
		hw.failScdcReadOff = kScdcUpdateFlags0;
		hw.scdcLastErrStatus = 7u;
		hw.scdcLastErrSw = 0x00001101u;
		const auto r = train_hdmi_frl_link(hw.iface(), 2u, FrlRate::R4x6, FrlRate::R4x6);
		expect(r.status == FrlTrainStatus::Ok &&
		       r.trainedRate == FrlRate::R4x6 &&
		       r.iterations == 2u &&
		       hw.failScdcReadCount == 0u &&
		       hw.nowUsVal >= 40000ULL,
		       "LTS:3 FltUpdatePoll survives 40 ms transient SCDC NACK burst after upd0=0x03 and completes training");
	}
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0x65u, 0x87u },
			{ 0x00u, 0x00u },
		};
		hw.failScdcReadOnStep = 1u;
		hw.failScdcReadAfterPolls = 0u; // zero good reads on step 1 across full 200 ms T_FLT
		hw.failScdcReadCount = 100u;
		hw.failScdcReadOff = kScdcUpdateFlags0;
		hw.scdcLastErrStatus = 7u;
		hw.scdcLastErrSw = 0x00001101u;
		const auto r = train_hdmi_frl_link(hw.iface(), 2u, FrlRate::R4x6, FrlRate::R4x6);
		expect(r.status == FrlTrainStatus::ScdcIoError &&
		       r.diag.stage == FrlTrainStage::FltUpdatePoll &&
		       r.diag.scdcOff == kScdcUpdateFlags0 &&
		       hw.scdc[kScdcConfig1] == 0u &&
		       hw.lastPhyAction == 0u,
		       "persistent all-NACK across entire FltUpdatePoll NACK budget fails closed with ScdcIoError");
	}
	// 10b. Transient 250 ms SCDC NACK burst (50 NACKs @ 5 ms) in FltUpdatePoll does not burn
	//      the 200 ms T_FLT valid-read budget and recovers cleanly once the sink responds.
	{
		FakeHdmiHw hw {};
		hw.frlScript = {
			{ 0x65u, 0x87u },
			{ 0x00u, 0x00u },
		};
		hw.failScdcReadOnStep = 1u;
		hw.failScdcReadAfterPolls = 0u;
		hw.failScdcReadCount = 50u; // 250 ms transient NACK burst (> 200 ms T_FLT, < 400 ms NACK cap)
		hw.failScdcReadOff = kScdcUpdateFlags0;
		hw.scdcLastErrStatus = 7u;
		const auto r = train_hdmi_frl_link(hw.iface(), 2u, FrlRate::R4x12, FrlRate::R4x12);
		expect(r.status == FrlTrainStatus::Ok &&
		       r.trainedRate == FrlRate::R4x12 &&
		       r.iterations == 2u &&
		       hw.failScdcReadCount == 0u &&
		       hw.nowUsVal >= 250000ULL,
		       "LTS:3 FltUpdatePoll survives 250 ms transient SCDC NACK burst and completes training");
	}
	// 10c. Slow-waking sink that ignores initial LTS:2 Config_0=0 asserts FLT_READY after
	//      the 500 ms midpoint re-arm and completes FRL training cleanly.
	{
		struct RearmCtx {
			FakeHdmiHw hw {};
			uint32_t cfg0Writes { 0u };
		};
		RearmCtx ctx {};
		ctx.hw.fltReady = false;
		ctx.hw.frlScript = { { 0x00u, 0x00u } };
		HdmiHw iface {};
		iface.cookie = &ctx;
		iface.nowUs = [](void *c) -> uint64_t { return static_cast<RearmCtx *>(c)->hw.nowUsVal; };
		iface.delayUs = [](void *c, uint32_t us) { FakeHdmiHw::delay(&static_cast<RearmCtx *>(c)->hw, us); };
		iface.scdcRead = [](void *c, uint32_t d, uint8_t o, uint8_t *dst, uint32_t l) {
			return FakeHdmiHw::scdc_rd(&static_cast<RearmCtx *>(c)->hw, d, o, dst, l);
		};
		iface.scdcWrite = [](void *c, uint32_t d, uint8_t o, const uint8_t *src, uint32_t l) {
			auto *rc = static_cast<RearmCtx *>(c);
			const bool ok = FakeHdmiHw::scdc_wr(&rc->hw, d, o, src, l);
			if (ok && o == kScdcConfig0 && l >= 1u && src[0] == 0u) {
				++rc->cfg0Writes;
				if (rc->cfg0Writes >= 2u) rc->hw.fltReady = true;
			}
			return ok;
		};
		iface.frlPhyOp = [](void *c, uint32_t a, uint8_t r, uint8_t f, const uint8_t ltp[4]) {
			return FakeHdmiHw::frl_phy(&static_cast<RearmCtx *>(c)->hw, a, r, f, ltp);
		};
		const auto r = train_hdmi_frl_link(iface, 2u, FrlRate::R4x6, FrlRate::R4x6);
		expect(r.status == FrlTrainStatus::Ok &&
		       r.trainedRate == FrlRate::R4x6 &&
		       ctx.cfg0Writes == 2u &&
		       ctx.hw.nowUsVal >= 500000ULL,
		       "LTS:2 FltReadyPoll re-arms Config_1=0/Config_0=0 at 500 ms midpoint and locks slow sink");
	}

	// 11. 2 s kMaxFrlTrainBudgetUs expiring inside FltUpdatePoll (before any scdcRead runs
	//     or mid-window after a single transient NACK) classifies as TrainingFailed, not ScdcIoError.
	{
		struct BudgetEdgeCtx {
			FakeHdmiHw hw {};
			uint32_t nowCalls { 0u };
			bool expireBeforeFirstRead { true };
		};
		auto runBudgetCase = [](bool expireBeforeFirstRead) {
			BudgetEdgeCtx ctx {};
			ctx.expireBeforeFirstRead = expireBeforeFirstRead;
			ctx.hw.frlScript = { { 0x65u, 0x87u }, { 0x00u, 0x00u } };
			if (!expireBeforeFirstRead) {
				ctx.hw.failScdcReadOnStep = 0u;
				ctx.hw.failScdcReadCount = 1u;
				ctx.hw.failScdcReadOff = kScdcUpdateFlags0;
			}
			HdmiHw iface {};
			iface.cookie = &ctx;
			iface.delayUs = [](void *c, uint32_t us) {
				FakeHdmiHw::delay(&static_cast<BudgetEdgeCtx *>(c)->hw, us);
			};
			iface.scdcRead = [](void *c, uint32_t d, uint8_t o, uint8_t *dst, uint32_t l) {
				return FakeHdmiHw::scdc_rd(&static_cast<BudgetEdgeCtx *>(c)->hw, d, o, dst, l);
			};
			iface.scdcWrite = [](void *c, uint32_t d, uint8_t o, const uint8_t *src, uint32_t l) {
				return FakeHdmiHw::scdc_wr(&static_cast<BudgetEdgeCtx *>(c)->hw, d, o, src, l);
			};
			iface.frlPhyOp = [](void *c, uint32_t a, uint8_t r, uint8_t f, const uint8_t ltp[4]) {
				return FakeHdmiHw::frl_phy(&static_cast<BudgetEdgeCtx *>(c)->hw, a, r, f, ltp);
			};
			iface.scdcLastErr = [](void *c, uint32_t *st, uint32_t *arb, uint32_t *sw) {
				FakeHdmiHw::scdc_last_err(&static_cast<BudgetEdgeCtx *>(c)->hw, st, arb, sw);
			};
			iface.nowUs = [](void *c) -> uint64_t {
				auto *bc = static_cast<BudgetEdgeCtx *>(c);
				const uint32_t call = bc->nowCalls++;
				if (call == 0u) return 0ULL; // trainStartUs
				if (bc->expireBeforeFirstRead) {
					// Call 1 (outer step check) passes; call 2 (inner FltUpdatePoll check) hits 2 s budget
					return (call == 1u) ? (kMaxFrlTrainBudgetUs - 1ULL) : kMaxFrlTrainBudgetUs;
				}
				// Allow 1 transient NACK (5 ms), then hit 2 s budget on the next inner check
				return (call <= 2u) ? (kMaxFrlTrainBudgetUs - 5000ULL) : kMaxFrlTrainBudgetUs;
			};
			return train_hdmi_frl_link(iface, 2u, FrlRate::R4x6, FrlRate::R4x6);
		};

		const auto r0 = runBudgetCase(/*expireBeforeFirstRead=*/true);
		expect(r0.status == FrlTrainStatus::TrainingFailed &&
		       r0.diag.stage == FrlTrainStage::FltUpdatePoll,
		       "2 s train budget expiring on first FltUpdatePoll iteration classifies as TrainingFailed");
		const auto r1 = runBudgetCase(/*expireBeforeFirstRead=*/false);
		expect(r1.status == FrlTrainStatus::TrainingFailed &&
		       r1.diag.stage == FrlTrainStage::FltUpdatePoll,
		       "2 s train budget expiring mid-FltUpdatePoll after single NACK classifies as TrainingFailed");
	}
}

void test_runtime_refresh_switching_and_rollback() {
	using namespace rdna4hdmi;

	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const HdmiRoute route { 2u, 3u, 3u, 3u, 3u, 3u };

	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t1080p120 = make_timing(1920u, 1080u, 280u, 45u, 297000000ULL);
	const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
	const auto t4k144 = make_timing(3840u, 2160u, 80u, 112u, 1285000000ULL);

	HdmiPriorLink prior4k60 {};
	prior4k60.transport = HdmiTransport::HdmiTmds;
	prior4k60.pixelClockKhz = 594000u;
	prior4k60.bpc = 8u;
	prior4k60.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
	prior4k60.scdcPresent = true;

	// 1. TMDS 4K60 (>340 MHz scrambling) -> TMDS 1080p120 (<=340 MHz no scrambling)
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL; // 120 Hz
		const auto plan = plan_hdmi_mode(t1080p120, caps21, scdcOk, 8u, false, true);
		AviInfoParams avi {};
		avi.vic = 63u; // 1080p120
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack, "4K60 TMDS -> 1080p120 TMDS ok");
		expect(!hw.sawHazard && !hw.sawDisallowed, "TMDS switch respects allowlist and avoids 0x52ef");
		expect(hw.scdc[kScdcTmdsConfig] == 0x00u, "SCDC scrambling cleared for 297 MHz TMDS");
		expect(res.aviUploaded && !res.hdrInfoUploaded, "AVI uploaded, HDR InfoFrame not enabled for SDR");
		expect(res.measuredMilliHz >= 115000u && res.measuredMilliHz <= 125000u, "measured rate ~120 Hz");
		uint8_t aviBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotAvi, aviBytes);
		expect(verify_cta_infoframe_checksum(aviBytes) && aviBytes[4u + 4u] == 63u, "VPG slot 0 carries 1080p120 AVI");
	}

	// 2. TMDS 4K60 SDR -> FRL 4K120 HDR10 (4x12G + BT.2020 AVI + PQ HDR10 SMD)
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL; // 120 Hz
		hw.frlScript = { { 0x00u, 0x00u } };
		const auto plan = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		avi.vic = 118u; // 4K120
		const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta(1000u, 50u, 1000u, 400u);
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k120, plan, prior4k60, avi, &hdrMeta);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack, "4K60 TMDS -> 4K120 HDR10 FRL ok");
		expect(res.activeTransport == HdmiTransport::HdmiFrl && res.trainedFrlRate == FrlRate::R4x12,
		       "trained at FRL 4x12G");
		expect(res.aviUploaded && res.hdrInfoUploaded, "both AVI and HDR10 SMD InfoFrames uploaded");
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t seg3 = dcn41_allow_expected_segs[3];
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t otgCtrl = hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob];
		expect(((otgCtrl & DCN41_OTG_OUT_MUX_MASK) >> DCN41_OTG_OUT_MUX_SHIFT) == DCN41_OTG_OUT_MUX_HPO,
		       "FRL sets OTG_OUT_MUX = 2 (HPO)");
		const uint32_t tbGen0 = hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0];
		expect((tbGen0 & (kHdmiGen0SendBit | kHdmiGen3SendBit)) == (kHdmiGen0SendBit | kHdmiGen3SendBit),
		       "HPO HDMI_TB_ENC_GEN_PKT_CONTROL0 enables both AVI (slot 0) and HDR10 (slot 3)");
		expect((hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_CONTROL] & DCN41_HDMI_TB_CTRL_EN_MASK) != 0u,
		       "HPO HDMI_TB_ENC enabled");
		uint8_t hdrBytes[36] {};
		hw.extract_vpg4_slot(kVpgSlotHdrSmd, hdrBytes);
		expect(verify_cta_infoframe_checksum(hdrBytes) && hdrBytes[4u + 1u] == 2u,
		       "HPO VPG4 slot 3 carries valid PQ HDR10 Static Metadata InfoFrame");
	}

	// 3. Rollback on FRL link training failure (4K60 SDR TMDS -> 4K144 HDR10 FRL fails -> restores 4K60 TMDS)
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.frlScript = { { 0xFFu, 0xFFu } }; // Force rate-drop failure below 4x12G
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t origHTotal = hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob];
		const uint32_t origVTotal = hw.regs[seg2 + rdna4modeset::kSeg2Otg0VTotal + ob];
		const uint32_t origHdmiCtrl = hw.regs[seg2 + kSeg2Dig0HdmiControl + db];
		const uint32_t origGen0 = hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db];

		const auto plan = plan_hdmi_mode(t4k144, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k144, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && res.rolledBack,
		       "FRL training failure triggers atomic rollback");
		expect(res.activeTransport == HdmiTransport::HdmiTmds, "active transport rolled back to TMDS");
		expect(hw.scdc[kScdcTmdsConfig] == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
		       "SCDC TMDS_CONFIG restored to 0x03 (>340 MHz scrambling)");
		expect(hw.scdc[kScdcConfig1] == 0u, "SCDC CONFIG1 cleared back to 0");
		expect(hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob] == origHTotal &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VTotal + ob] == origVTotal,
		       "OTG timing restored byte-for-byte");
		expect(hw.regs[seg2 + kSeg2Dig0HdmiControl + db] == origHdmiCtrl &&
		       hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db] == origGen0,
		       "HDMI_CONTROL and InfoFrame control restored");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & 1u) == 1u, "OTG re-enabled after rollback");
		expect((hw.regs[seg2 + kSeg2Dig0HdmiGc + db] & kHdmiGcAvMuteBit) == 0u, "AVMUTE cleared after rollback");
		expect(!hw.sawHazard && !hw.sawDisallowed, "rollback respects allowlist and avoids 0x52ef");
	}

	// 4. Rollback on OPTC underflow after switch
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL;
		hw.forceUnderflow = true;
		const auto plan = plan_hdmi_mode(t1080p120, caps21, scdcOk, 8u, false, true);
		AviInfoParams avi {};
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Underflow && res.rolledBack,
		       "OPTC underflow triggers rollback");
	}

	// 5. decode_hdmi_control_bpc covers 8/10/12/16 bpc and disabled/unreadable values.
	{
		expect(decode_hdmi_control_bpc(0xFFFFFFFFu) == 8u, "unreadable HDMI_CONTROL -> 8 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlPacketGenV1) == 8u, "deep color disabled -> 8 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlDeepColorEnBit | (1u << kHdmiCtrlDeepColorShift)) == 10u,
		       "HDMI_CONTROL deep color code 1 -> 10 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlDeepColorEnBit | (2u << kHdmiCtrlDeepColorShift)) == 12u,
		       "HDMI_CONTROL deep color code 2 -> 12 bpc");
		expect(decode_hdmi_control_bpc(kHdmiCtrlDeepColorEnBit | (3u << kHdmiCtrlDeepColorShift)) == 16u,
		       "HDMI_CONTROL deep color code 3 -> 16 bpc");
	}

	// 6. Null frlPhyOp fails closed on FRL plan BEFORE blanking OTG (zero MMIO writes).
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		auto iface = hw.iface();
		iface.frlPhyOp = nullptr;
		const auto plan = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto res = switch_hdmi_mode(iface, route, t4k120, plan, prior4k60, avi);
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && !res.rolledBack &&
		       hw.writeCount == 0u && (hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & 1u) == 1u,
		       "null frlPhyOp fails closed before blanking OTG");
	}

	// 7. HDR10 -> SDR switch_hdmi_mode transmits EOTF=0 SDR DRM InfoFrame across >= 2 live frames
	//    before clearing GENERIC3_SEND/CONT.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL; // 120 Hz
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db] =
		    kHdmiGen0SendBit | kHdmiGen0ContBit | kHdmiGen3SendBit | kHdmiGen3ContBit;
		const auto plan = plan_hdmi_mode(t1080p120, caps21, scdcOk, 8u, false, false);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::DefaultSrgb;
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok, "HDR10 -> SDR switch succeeds");
		uint8_t sdrBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotHdrSmd, sdrBytes);
		expect(verify_cta_infoframe_checksum(sdrBytes) && sdrBytes[4u + 1u] == 0u,
		       "VPG slot 3 holds valid SDR EOTF=0 DRM InfoFrame on HDR exit");
		expect(hw.gen0Writes.size() >= 2u &&
		       (hw.gen0Writes[0].val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) ==
		           (kHdmiGen3SendBit | kHdmiGen3ContBit) &&
		       (hw.gen0Writes.back().val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) == 0u &&
		       (hw.gen0Writes.back().frame - hw.gen0Writes[0].frame) >= 2u,
		       "HDR10 exit holds GENERIC3 active for >= 2 live frames to deliver EOTF=0 before clearing");
	}

	// 8. Live-OTG sync_hdmi_hdr10_signaling enter + exit transmits EOTF=0 across >= 2 frames.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL;
		rdna4modeset::Hw mhw {};
		mhw.cookie = &hw;
		mhw.rdSeg = FakeHdmiHw::rd;
		mhw.wrSeg = FakeHdmiHw::wr;
		mhw.nowUs = FakeHdmiHw::now;
		mhw.delayUs = FakeHdmiHw::delay;

		const auto pqMeta = rdna4modeset::defaultBt2020HdrMeta(1000u, 50u, 1000u, 400u);
		expect(sync_hdmi_hdr10_signaling(mhw, route.otg, route.dig, true, pqMeta),
		       "sync_hdmi_hdr10_signaling enter succeeds");
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		expect((hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db] & (kHdmiGen3SendBit | kHdmiGen3ContBit)) ==
		           (kHdmiGen3SendBit | kHdmiGen3ContBit),
		       "HDR10 enter enables GENERIC3_SEND | GENERIC3_CONT");

		hw.gen0Writes.clear();
		expect(sync_hdmi_hdr10_signaling(mhw, route.otg, route.dig, false, pqMeta),
		       "sync_hdmi_hdr10_signaling exit succeeds");
		uint8_t sdrBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotHdrSmd, sdrBytes);
		expect(verify_cta_infoframe_checksum(sdrBytes) && sdrBytes[4u + 1u] == 0u,
		       "live exit uploads valid EOTF=0 DRM InfoFrame");
		expect(hw.gen0Writes.size() == 2u &&
		       (hw.gen0Writes[0].val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) ==
		           (kHdmiGen3SendBit | kHdmiGen3ContBit) &&
		       (hw.gen0Writes[1].val & (kHdmiGen3SendBit | kHdmiGen3ContBit)) == 0u &&
		       (hw.gen0Writes[1].frame - hw.gen0Writes[0].frame) >= 2u,
		       "live HDR10 exit transmits EOTF=0 for >= 2 frames before clearing GENERIC3");
	}

	// 8. TMDS SCDC 0x20 write survives transient post-FRL sink MCU NACK burst within bounded retry window.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t1080p120);
		hw.activeFramePeriodUs = 16667ULL; // 60 Hz
		hw.failScdcWriteOff = kScdcTmdsConfig;
		hw.failScdcWriteCount = 6u; // 6 consecutive NACKs (30 ms @ 5 ms backoff < 12-attempt window)
		const auto plan = plan_hdmi_mode(t4k60, caps21, scdcOk, 8u, false, true);
		AviInfoParams avi {};
		avi.vic = 97u; // 4K60
		HdmiPriorLink prior1080p {};
		prior1080p.transport = HdmiTransport::HdmiTmds;
		prior1080p.pixelClockKhz = 297000u;
		prior1080p.bpc = 8u;
		prior1080p.scdcPresent = true;
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k60, plan, prior1080p, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack &&
		       hw.failScdcWriteCount == 0u &&
		       hw.scdc[kScdcTmdsConfig] == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
		       "TMDS SCDC 0x20 write recovers across transient NACK burst");
	}
}

void test_cold_start_secondary_hdmi_and_rollback() {
	using namespace rdna4hdmi;

	const auto caps20 = make_hdmi21_caps(0u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const HdmiRoute secRoute { /*otg=*/1u, /*dig=*/2u, /*link=*/2u, /*hpd=*/2u, /*ddcLine=*/2u, /*pllIdx=*/2u };
	const auto plan = plan_hdmi_mode(t4k60, caps20, scdcOk, 8u, false, false);
	expect(plan.status == HdmiPlanStatus::Ok && plan.transport == HdmiTransport::HdmiTmds &&
	       plan.scrambling && plan.clockRatio1to40,
	       "cold-start 4K60 HDMI plans TMDS with SCDC scrambling + 1/40 clock ratio");

	HdmiPriorLink coldPrior {};
	coldPrior.transport = HdmiTransport::None;
	coldPrior.pixelClockKhz = 0u;
	coldPrior.bpc = 8u;
	coldPrior.scdcPresent = true;

	AviInfoParams avi {};
	avi.encoding = HdmiPixelEncoding::Rgb444;
	avi.colorimetry = HdmiColorimetry::Bt709;
	avi.quantRange = HdmiQuantRange::Full;

	const uint32_t seg1 = dcn41_allow_expected_segs[1];
	const uint32_t seg2 = dcn41_allow_expected_segs[2];
	const uint32_t ob = secRoute.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t odmB = secRoute.otg * rdna4modeset::kSeg2OdmStride;
	const uint32_t db = secRoute.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t be = secRoute.link * rdna4modeset::kSeg2DigStride;
	const uint32_t oppReg = rdna4hdmiauto::kSeg2OppPipe0Control +
	                        secRoute.otg * rdna4hdmiauto::kSeg2OppPipeStride;

	auto seedPrimaryAndColdSecondary = [&](FakeHdmiHw &hw, const HdmiRoute &r) {
		const uint32_t rOb = r.otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t rOdmB = r.otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t rOpp = rdna4hdmiauto::kSeg2OppPipe0Control +
		                      r.otg * rdna4hdmiauto::kSeg2OppPipeStride;
		hw.otgIdx = r.otg;
		hw.digIdx = r.dig;
		hw.linkIdx = r.link;
		hw.strictColdStartHw = true;
		hw.injectConcurrentIpReqBit = true;
		hw.activeFramePeriodUs = 16667ULL; // 60 Hz
		// Primary OTG0 / DIG0 / LINK0 live state
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] = 0x00010201u;
		hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] = rdna4hdmiauto::dccg_gate_disable3_mask(0u);
		hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] = 1u;
		hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + 0u] = 0x00000011u;
		// Cold secondary OTG power-gated, unlit, clocks off
		hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + r.otg * 2u] = 0x80000000u;
		hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgConfig + r.otg * 2u] = (1u << 8);
		hw.regs[seg2 + rdna4modeset::kSeg2DcIpReqCntl] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + rOb] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + r.otg] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + rOdmB] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + rOb] = 0u;
		hw.regs[seg2 + rOpp] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + r.link * rdna4modeset::kSeg2DigStride] = 0x5u;
	};
	for (uint32_t fault : {seg2 + rdna4modeset::kSeg2DcIpReqCntl,
	                       seg2 + rdna4hdmiauto::kSeg2Domain0PgConfig + secRoute.otg * 2u,
	                       seg2 + rdna4modeset::kSeg2Dig0BeClkCntl + be,
	                       seg2 + rdna4modeset::kSeg2Dig0BeCntl + be}) {
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		hw.faultAt = fault;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi, nullptr, true, true);
		const auto &last = hw.mmioTrace.back();
		expect(res.status != HdmiSwitchStatus::Ok && !res.rolledBack && hw.dmubCmds.empty() &&
		       res.fault.lost && FakeHdmiHw::segBase(res.fault.segment) + res.fault.offset == fault &&
		       !last.isWrite && FakeHdmiHw::segBase(last.segIdx) + last.off == fault,
		       "HDMI stops at the first inaccessible register without teardown or firmware calls");
	}
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		hw.faultAt = seg2 + rdna4modeset::kSeg2Otg0StatusFrame + ob;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi, nullptr, true, true);
		const auto &last = hw.mmioTrace.back();
		expect(res.status == HdmiSwitchStatus::RateMismatch && res.fault.lost && !res.rolledBack &&
		       !last.isWrite && FakeHdmiHw::segBase(last.segIdx) + last.off == hw.faultAt,
		       "unreadable frame counter exits verification even when the clock only advances on delay");
	}

	// 1. Happy cold-start secondary 4K60 HDMI bringup alongside live primary OTG0.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack &&
		       res.activeTransport == HdmiTransport::HdmiTmds,
		       "cold-start secondary HDMI succeeds on unlit power-gated OTG1");
		static_assert(kHdmiCtrlKeepoutModeBit == (1u << 0), "HDMI_KEEPOUT_MODE must be bit 0");
		static_assert(kHdmiCtrlScrambleEnBit == (1u << 1), "HDMI_DATA_SCRAMBLE_EN must be bit 1");
		static_assert(kHdmiCtrlClkRatio40Bit == (1u << 2), "HDMI_CLOCK_CHANNEL_RATE must be bit 2");
		static_assert(kHdmiCtrlNoExtraNullBit == (1u << 3), "HDMI_NO_EXTRA_NULL_PACKET_FILLED must be bit 3");
		static_assert(kHdmiCtrlPacketGenV1 == (1u << 4), "HDMI_PACKET_GEN_VERSION must be bit 4");
		expect(hw.regs[seg2 + kSeg2Dig0HdmiControl + db] == 0x0000001Fu &&
		       (hw.regs[seg2 + kSeg2Dig0HdmiControl + db] & kHdmiCtrlUnscrambledMask) == 0u,
		       "cold 4K60 HDMI 2.0 programs DCN 4.01 DIG_HDMI_CONTROL == 0x1F (scramble=bit1, clk40=bit2, pktGen=bit4)");
		expect(hw.regs[seg2 + kSeg2Dig0HdmiVbiPktCtrl + db] ==
		           (kHdmiVbiNullSendBit | kHdmiVbiGcSendBit | kHdmiVbiGcContBit),
		       "cold 4K60 HDMI 2.0 programs DIG_HDMI_VBI_PACKET_CONTROL == 0x31");
		expect(hw.scdc[kScdcSourceVersion] == 1u &&
		       hw.scdc[kScdcTmdsConfig] == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
		       "cold 4K60 HDMI 2.0 writes SCDC Source_Version=0x01 and TMDS_Config=0x03");
		expect(!hw.sawHazard && !hw.sawDisallowed, "cold-start HDMI respects allowlist and hazard guard");
		expect(!hw.sawUnclockedAccess,
		       "cold-start HDMI performs ZERO reads/writes on clock-gated OTG/VTG/OPTC/FMT/DIG/HDMI before clock un-gating");
		// Verify exact MMIO ordering: clock un-gating strictly precedes first OTG/VTG/OPTC/FMT/DIG_FE/HDMI access.
		size_t idxDccg3Wr = SIZE_MAX, idxOptcClkWr = SIZE_MAX, idxOtgClkWr = SIZE_MAX, idxDigFeClkWr = SIZE_MAX;
		size_t idxFirstPipeOrFe = SIZE_MAX;
		for (size_t i = 0u; i < hw.mmioTrace.size(); ++i) {
			const auto &m = hw.mmioTrace[i];
			if (m.isWrite && m.segIdx == 2u && m.off == rdna4hdmiauto::kSeg2DccgGateDisable3 && idxDccg3Wr == SIZE_MAX) {
				idxDccg3Wr = i;
			}
			if (m.isWrite && m.segIdx == 2u && m.off == rdna4modeset::kSeg2OptcInClkCtrl + odmB && idxOptcClkWr == SIZE_MAX) {
				idxOptcClkWr = i;
			}
			if (m.isWrite && m.segIdx == 2u && m.off == rdna4modeset::kSeg2Otg0ClkCtrl + ob && idxOtgClkWr == SIZE_MAX) {
				idxOtgClkWr = i;
			}
			if (m.isWrite && m.segIdx == 2u && m.off == rdna4modeset::kSeg2Dig0FeClkCntl + db && idxDigFeClkWr == SIZE_MAX) {
				idxDigFeClkWr = i;
			}
			if (m.segIdx == 2u &&
			    (m.off == rdna4modeset::kSeg2Otg0HTotal + ob ||
			     m.off == rdna4modeset::kSeg2Otg0Control + ob ||
			     m.off == rdna4modeset::kSeg2Vtg0Control + secRoute.otg ||
			     m.off == rdna4modeset::kSeg2Fmt0BitDepthCntl + secRoute.otg * rdna4modeset::kSeg2FmtStride ||
			     m.off == kSeg2Dig0HdmiControl + db ||
			     m.off == kSeg2Dig0HdmiGc + db ||
			     m.off == rdna4modeset::kSeg2Dig0FeCntl + db ||
			     m.off == rdna4modeset::kSeg2Dig0FifoCtrl0 + db)) {
				if (idxFirstPipeOrFe == SIZE_MAX) idxFirstPipeOrFe = i;
			}
		}
		expect(idxDccg3Wr < idxOptcClkWr && idxOptcClkWr < idxOtgClkWr &&
		       idxOtgClkWr < idxDigFeClkWr && idxDigFeClkWr < idxFirstPipeOrFe &&
		       idxFirstPipeOrFe != SIZE_MAX,
		       "cold-start MMIO order: DCCG3 -> OPTC_CLK -> OTG_CLK -> DIG_FE_CLK strictly before OTG/VTG/FMT/DIG_FE/HDMI");
		expect(hw.raiseClockCalls == 1u && hw.raiseClocksBeforeAnyWrite &&
		       hw.lastDispClkKhz >= 623700u && hw.lastDppClkKhz >= 611820u,
		       "cold-start HDMI raises DISPCLK/DPPCLK before any MMIO write");
		expect(((hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + secRoute.otg * 2u] >> 30) & 3u) == 0u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2DcIpReqCntl] == (1u << 4),
		       "cold-start ungates DOMAIN1_PG and preserves concurrent DC_IP_REQUEST_CNTL bits via RMW");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + secRoute.otg] & (1u << 31)) != 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & 0x10001u) == 0x10001u,
		       "cold-start sets VTG_ENABLE bit 31 and enables OTG1 master state");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeEnCntl + be] & 1u) == 1u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeClkCntl + be] & 0x17u) == 0x13u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + be] & 0x70000007u) ==
		           ((secRoute.hpd << 28) | 5u) &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + be] & (1u << (8u + secRoute.dig))) != 0u &&
		       (hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + secRoute.link] & 1u) == 1u,
		       "cold-start enables DIG BE clocks/enable/mode/HPD/FE-route and SYMCLK link");
		expect((hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] &
		        rdna4hdmiauto::dccg_gate_disable3_mask(secRoute.otg)) ==
		           rdna4hdmiauto::dccg_gate_disable3_mask(secRoute.otg) &&
		       (hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] & (1u << secRoute.otg)) != 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB] & 7u) == 7u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob] & 0x103u) == 0x103u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] == (0xFFF00000u | (secRoute.otg << 16)) &&
		       (hw.regs[seg2 + oppReg] & 1u) == 1u,
		       "cold-start enables DCCG3/5, OPTC/OTG clocks, OPTC_DATA_SOURCE_SELECT, and OPP pipe");
		expect(hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] == 0x00010201u &&
		       (hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] &
		        rdna4hdmiauto::dccg_gate_disable3_mask(0u)) == rdna4hdmiauto::dccg_gate_disable3_mask(0u) &&
		       (hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] & 1u) == 1u &&
		       hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + 0u] == 0x00000011u,
		       "cold-start secondary HDMI preserves primary OTG0/DCCG0/SYMCLK0 bits");
	}

	// 1a2. HDMI 2.0 >340 MHz cold-start re-asserts SCDC 0x20=0x03 after live TMDS clock starts
	//      if the sink cleared 0x20 back to 0x00 while TMDS clock was absent before PHY bringup.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		hw.sinkClearsScdcBeforePhy = true;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::Ok &&
		       hw.scdcTmdsConfigWrites >= 2u &&
		       hw.scdc[kScdcTmdsConfig] == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
		       "cold-start HDMI 2.0 re-asserts SCDC 0x20=0x03 after TMDS clock is live when sink cleared pre-PHY write");
	}

	// 1b. Verify DMUB TRANSMITTER_CONTROL passes one-hot digFeSel == (1u << route.dig) across DIG1..DIG3.
	for (uint32_t dig = 1u; dig <= 3u; ++dig) {
		const HdmiRoute r { /*otg=*/dig, /*dig=*/dig, /*link=*/dig, /*hpd=*/dig,
		                    /*ddcLine=*/dig, /*pllIdx=*/static_cast<uint8_t>(dig) };
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, r);
		const auto res = switch_hdmi_mode(hw.iface(), r, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		bool sawXmitWithDig = false;
		for (const auto &cmd : hw.dmubCmds) {
			if (cmd[0] == rdna4dpms::kDmubHdrXmit &&
			    ((cmd[1] >> 8) & 0xFFu) == rdna4dpms::kAtomXmitEnable) {
				const uint8_t digFeSel = static_cast<uint8_t>((cmd[3] >> 8) & 0xFFu);
				sawXmitWithDig = (digFeSel == static_cast<uint8_t>(1u << dig));
			}
		}
		expect(res.status == HdmiSwitchStatus::Ok && !hw.sawUnclockedAccess && sawXmitWithDig,
		       "cold-start HDMI DIG1..3 passes one-hot digFeSel == (1<<route.dig) to DMUB TRANSMITTER_CONTROL with zero unclocked reads");
	}

	// 2. Cold-start rollback on OTG enable timeout disables PHY & secondary clocks without touching primary.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		hw.failOtgEnable = true;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::OtgEnableTimeout && res.rolledBack &&
		       res.activeTransport == HdmiTransport::None && !hw.sawUnclockedAccess,
		       "cold-start OTG enable timeout rolls back to HdmiTransport::None with zero unclocked accesses");
		// Last DMUB command must be TRANSMITTER_CONTROL DISABLE (digFeSel=0, targeting phyId).
		const bool lastIsXmitDisable = !hw.dmubCmds.empty() &&
		                               hw.dmubCmds.back()[0] == rdna4dpms::kDmubHdrXmit &&
		                               (hw.dmubCmds.back()[1] & 0xFFu) == secRoute.link &&
		                               ((hw.dmubCmds.back()[1] >> 8) & 0xFFu) == rdna4dpms::kAtomXmitDisable &&
		                               ((hw.dmubCmds.back()[3] >> 8) & 0xFFu) == 0u;
		expect(lastIsXmitDisable, "cold-start rollback submits DMUB transmitter DISABLE cleanly");
		expect(hw.scdc[kScdcTmdsConfig] == 0u, "cold-start rollback clears SCDC TMDS scrambling");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + secRoute.otg] & (1u << 31)) == 0u &&
		       (hw.regs[seg2 + oppReg] & 1u) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob] & 3u) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB] & 3u) == 0u &&
		       (hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] &
		        rdna4hdmiauto::dccg_gate_disable3_mask(secRoute.otg)) == 0u &&
		       (hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] & (1u << secRoute.otg)) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeEnCntl + be] & 1u) == 0u &&
		       (hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + secRoute.link] & 1u) == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] & 1u) == 0u,
		       "cold-start rollback turns off secondary VTG/OPP/OTG/OPTC/DCCG/DIG-BE/SYMCLK/FIFO");
		expect(hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] == 0x00010201u &&
		       hw.regs[seg2 + rdna4hdmiauto::kSeg2DccgGateDisable3] == rdna4hdmiauto::dccg_gate_disable3_mask(0u) &&
		       hw.regs[seg1 + rdna4hdmiauto::kSeg1DccgGateDisable5] == 1u &&
		       hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + 0u] == 0x00000011u,
		       "cold-start rollback preserves primary OTG0/DCCG0/SYMCLK0 intact");
	}

	// 3. Cold-start raiseClocks failure fails closed with zero MMIO writes.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		hw.failRaiseClocks = true;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::ClockDmubFailed &&
		       res.failSubstage == HdmiFailSubstage::RaiseClocks &&
		       !res.rolledBack && !hw.sawUnclockedAccess &&
		       hw.writeCount == 0u && hw.dmubHeaders.empty(),
		       "cold-start raiseClocks failure fails closed with RaiseClocks substage before MMIO/DMUB");
	}

	// 4. Cold-start TMDS DMUB failure reports exact substage and rolls back cleanly without reading unclocked blocks.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		hw.failDmubOnCall = 2u; // fail encoder_control after set_pixel_clock
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::ClockDmubFailed &&
		       res.failSubstage == HdmiFailSubstage::TmdsEncDmub &&
		       res.rolledBack && res.activeTransport == HdmiTransport::None && !hw.sawUnclockedAccess,
		       "cold-start TMDS DMUB failure reports TmdsEncDmub substage and rolls back with zero unclocked reads");
		expect((hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeEnCntl + be] & 1u) == 0u &&
		       (hw.regs[seg1 + rdna4modeset::kSeg1SymClkAClkEn + secRoute.link] & 1u) == 0u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] == 0x00010201u,
		       "cold-start TMDS DMUB rollback cleans DIG BE/SYMCLK and preserves primary OTG0");
	}

	// 5. Cold-start early OPTC clock wait failure rolls back cleanly without reading unclocked OTG/DIG_FE.
	{
		FakeHdmiHw hw {};
		seedPrimaryAndColdSecondary(hw, secRoute);
		hw.failOptcClk = true;
		const auto res = switch_hdmi_mode(hw.iface(), secRoute, t4k60, plan, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::ClockDmubFailed &&
		       res.failSubstage == HdmiFailSubstage::OptcClkWait &&
		       res.rolledBack && res.activeTransport == HdmiTransport::None && !hw.sawUnclockedAccess,
		       "cold-start OptcClkWait rollback disables DCCG/BE/SYMCLK without touching unclocked OTG/DIG_FE");
	}

	// 6. Primary VRR disarm & post-disconnect rearm coordination for secondary display bringup.
	expect(rdna4hdmiauto::should_disarm_primary_vrr_for_secondary(true),
	       "prepareForSecondaryDisplay disarms active primary VRR before DET shrink/secondary bringup");
	expect(!rdna4hdmiauto::should_disarm_primary_vrr_for_secondary(false),
	       "prepareForSecondaryDisplay skips VRR teardown when primary VRR is inactive");
	expect(rdna4hdmiauto::should_rearm_primary_vrr_after_secondary(false, false, true, true),
	       "onSecondaryDisplayInactive re-arms eligible primary VRR once secondary is inactive");
	expect(!rdna4hdmiauto::should_rearm_primary_vrr_after_secondary(true, false, true, true) &&
	       !rdna4hdmiauto::should_rearm_primary_vrr_after_secondary(false, true, true, true) &&
	       !rdna4hdmiauto::should_rearm_primary_vrr_after_secondary(false, false, false, true) &&
	       !rdna4hdmiauto::should_rearm_primary_vrr_after_secondary(false, false, true, false),
	       "VRR re-arm stays gated on inactive secondary, inactive VRR, supported caps, and armed policy");
}

void test_dprefclk_720mhz_and_cross_mapped_fmt() {
	using namespace rdna4hdmi;

	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const HdmiRoute route { 2u, 3u, 3u, 3u, 3u, 3u };
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	// >1.6 GHz pixel clock (2200 MHz 4K240 DSC): fails dtoInt > 15 under hardcoded 100 MHz,
	// succeeds cleanly under unified 720 MHz DPREFCLK (explicit or default when dpRefClkHz == 0).
	const auto t4k240 = make_timing(3840u, 2160u, 80u, 180u, 2200000000ULL);

	HdmiPriorLink prior4k60 {};
	prior4k60.transport = HdmiTransport::HdmiTmds;
	prior4k60.pixelClockKhz = 594000u;
	prior4k60.bpc = 8u;
	prior4k60.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
	prior4k60.scdcPresent = true;

	// Confirm 2.2 GHz fails dtoInt > 15 under legacy 100 MHz refclk, proving unified 720 MHz is active.
	{
		rdna4modeset::TimingRegs trBad {}, trGood {};
		expect(!rdna4modeset::computeTimingRegs(t4k240, 100000000u, 680u, 300u, &trBad),
		       "2.2 GHz timing exceeds dtoInt<=15 under hardcoded 100 MHz refclk");
		expect(rdna4modeset::computeTimingRegs(t4k240, 720000000u, 680u, 300u, &trGood),
		       "2.2 GHz timing fits dtoInt<=15 under unified 720 MHz DPREFCLK");
	}

	for (uint32_t refHz : { 720000000u, 0u }) {
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 4167ULL; // 240 Hz
		hw.frlScript = { { 0x00u, 0x00u } };
		auto h = hw.iface();
		h.dpRefClkHz = refHz;
		const auto plan = plan_hdmi_mode(t4k240, caps21, scdcOk, 10u, true, true, 192u);
		expect(plan.status == HdmiPlanStatus::Ok && plan.useDsc, "4K240 DSC plan ok");
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto res = switch_hdmi_mode(h, route, t4k240, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack,
		       "HDMI switch >1.6 GHz succeeds with unified 720 MHz DPREFCLK");
	}

	// Cross-mapped OPTC_DATA_SOURCE_SELECT: OTG2 fed by pipe 1 (0xFFF10000).
	// 10-bpc HDMI switch must program FMT1_BIT_DEPTH_CONTROL (leaving FMT2 untouched)
	// and roll back FMT1 cleanly on underflow.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t odmB = route.otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t fmt1 = seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + 1u * rdna4modeset::kSeg2FmtStride;
		const uint32_t fmt2 = seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + 2u * rdna4modeset::kSeg2FmtStride;
		hw.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] = 0xFFF10000u;
		hw.regs[fmt1] = 0x00000000u;
		hw.regs[fmt2] = 0xCAFE1234u; // sentinel on unmapped OTG-index FMT2
		hw.activeFramePeriodUs = 8333ULL;
		hw.frlScript = { { 0x00u, 0x00u } };
		const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
		const auto plan = plan_hdmi_mode(t4k120, caps21, scdcOk, 10u, true, true);
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;

		const auto ok = switch_hdmi_mode(hw.iface(), route, t4k120, plan, prior4k60, avi);
		expect(ok.status == HdmiSwitchStatus::Ok && !ok.rolledBack,
		       "cross-mapped OTG2<-pipe1 HDMI 10bpc switch succeeds");
		expect(hw.regs[fmt1] == rdna4modeset::fmtBitDepthControl(10u) && hw.regs[fmt2] == 0xCAFE1234u,
		       "cross-mapped HDMI switch programs resolved FMT1 and leaves FMT2 untouched");

		// Rollback on underflow restores FMT1 to its pre-switch value (10-bpc) and still leaves FMT2 untouched.
		hw.activeFramePeriodUs = 16667ULL; // match 60 Hz t4k60 target so verification reaches underflow check
		hw.forceUnderflow = true;
		const auto plan8 = plan_hdmi_mode(t4k60, caps21, scdcOk, 8u, false, true);
		const auto fail = switch_hdmi_mode(hw.iface(), route, t4k60, plan8, prior4k60, avi);
		expect(fail.status == HdmiSwitchStatus::Underflow && fail.rolledBack,
		       "cross-mapped HDMI underflow triggers rollback");
		expect(hw.regs[fmt1] == rdna4modeset::fmtBitDepthControl(10u) && hw.regs[fmt2] == 0xCAFE1234u,
		       "cross-mapped HDMI rollback restores FMT1 and preserves FMT2");
	}
}

void test_hdmi_underflow_mask_and_settle() {
	using namespace rdna4hdmi;

	const auto caps20 = make_hdmi21_caps(0u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const HdmiRoute route { 0u, 0u, 0u, 0u, 0u, 0u };
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t1080p120 = make_timing(1920u, 1080u, 280u, 45u, 297000000ULL);

	HdmiPriorLink prior4k60 {};
	prior4k60.transport = HdmiTransport::HdmiTmds;
	prior4k60.pixelClockKhz = 594000u;
	prior4k60.bpc = 8u;
	prior4k60.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
	prior4k60.scdcPresent = true;

	const auto plan = plan_hdmi_mode(t1080p120, caps20, scdcOk, 8u, false, false);
	AviInfoParams avi {};

	// 1. Non-underflow bit 11 (0x0800) in OPTC_INPUT_GLOBAL_CONTROL must NOT trigger false rollback.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL;
		hw.optcGlobalStatusBits = 0x00000800u;
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack,
		       "bit 11 (0x0800) in OPTC_INPUT_GLOBAL_CONTROL does not cause false underflow rollback");
	}

	// 2. Real underflow bits (0x0400 bit 10 and 0x2000 bit 13) MUST trigger fail-closed rollback.
	for (uint32_t badBit : { 0x00000400u, 0x00002000u }) {
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL;
		hw.forceUnderflow = true;
		hw.forcedUnderflowBits = badBit;
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Underflow && res.rolledBack &&
		       (res.diagReg & badBit) == badBit,
		       "real OPTC underflow bit (0x0400 / 0x2000) triggers rollback and records diagReg");
	}

	// 3. Transient transition underflow latched during DIG FIFO resync settles across >=1 frame
	//    before OPTC_UNDERFLOW_CLEAR (0x1000) runs, avoiding false rollback.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 8333ULL;
		hw.injectTransientUnderflowOnFifoEnable = true;
		const auto res = switch_hdmi_mode(hw.iface(), route, t1080p120, plan, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack,
		       "transient underflow cleared after 1 stabilized frame succeeds without false rollback");
		expect(hw.sawUnderflowClear && hw.lastUnderflowClearFrame > hw.fifoEnableFrame,
		       "underflow latch clear runs strictly after >=1 frame post-FIFO-resync");
	}

	// 4. Cold-start HDMI link bringup has no HUBP/DPP/MPC plane feeding OPTC yet, so OPTC
	//    underflow bits latched on the cold OTG must not trigger false rollback before plane attach.
	{
		FakeHdmiHw hw {};
		hw.activeFramePeriodUs = 16667ULL;
		hw.forceUnderflow = true;
		hw.forcedUnderflowBits = rdna4det::kOptcUnderflowMask;
		const HdmiRoute coldRoute { 2u, 2u, 2u, 2u, 2u, 0u };
		const auto plan4k60 = plan_hdmi_mode(t4k60, caps20, scdcOk, 8u, false, false);
		HdmiPriorLink coldPrior {};
		coldPrior.transport = HdmiTransport::None;
		coldPrior.pixelClockKhz = 0u;
		coldPrior.bpc = 8u;
		coldPrior.scdcPresent = true;
		const auto res = switch_hdmi_mode(hw.iface(), coldRoute, t4k60, plan4k60, coldPrior, avi,
		                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack,
		       "cold-start HDMI link bringup ignores pre-plane OPTC underflow after rate verification");
	}
}

void test_hdmi_dml21_hubp_dpp_resize_and_rollback() {
	using namespace rdna4hdmi;

	auto fillClockTable = [](rdna4dml::ClockTable &dst, const uint32_t *src, size_t n) {
		dst.count = static_cast<uint32_t>(n);
		for (size_t i = 0u; i < n; ++i) dst.kHz[i] = src[i];
	};
	auto makeSoc = [&](const fixture_soc &fs) {
		rdna4dml::Soc s {};
		s.mallMiB = fs.mall_mib;
		s.dramChannels = fs.dram_channels;
		s.dramChannelWidthBytes = FIXTURE_DRAM_CHANNEL_WIDTH_BYTES;
		s.dramTransactionsPerClock = FIXTURE_DRAM_TRANSACTIONS_PER_CLOCK;
		fillClockTable(s.uclk, fixture_uclk_khz, sizeof(fixture_uclk_khz) / sizeof(fixture_uclk_khz[0]));
		fillClockTable(s.fclk, fixture_fclk_khz, sizeof(fixture_fclk_khz) / sizeof(fixture_fclk_khz[0]));
		fillClockTable(s.dcfclk, fixture_dcfclk_khz, sizeof(fixture_dcfclk_khz) / sizeof(fixture_dcfclk_khz[0]));
		fillClockTable(s.socclk, fixture_socclk_khz, sizeof(fixture_socclk_khz) / sizeof(fixture_socclk_khz[0]));
		fillClockTable(s.dispclk, fixture_dispclk_khz, sizeof(fixture_dispclk_khz) / sizeof(fixture_dispclk_khz[0]));
		fillClockTable(s.dppclk, fixture_dppclk_khz, sizeof(fixture_dppclk_khz) / sizeof(fixture_dppclk_khz[0]));
		fillClockTable(s.dtbclk, fixture_dtbclk_khz, sizeof(fixture_dtbclk_khz) / sizeof(fixture_dtbclk_khz[0]));
		s.uclkBlackoutNs = FIXTURE_UCLK_BLACKOUT_NS;
		s.fclkBlackoutNs = FIXTURE_FCLK_BLACKOUT_NS;
		s.stutterEnterExitNs = FIXTURE_STUTTER_ENTER_EXIT_NS;
		s.stutterExitNs = FIXTURE_STUTTER_EXIT_NS;
		s.references.dpRefKHz = 720000u;
		s.references.dchubRefKHz = 50000u;
		s.references.vcoKHz = 4320000u;
		s.crystalKHz = 100000u;
		return s;
	};
	auto solveHdmiDml = [&](const fixture_soc &fs, const rdna4edidmodes::DetailedTiming &t,
	                        uint8_t bpc, rdna4dml::Input &in, rdna4dml::Result &out) -> bool {
		in = rdna4dml::Input {};
		out = rdna4dml::Result {};
		in.soc = makeSoc(fs);
		in.count = 1u;
		auto &st = in.streams[0];
		st.hActive = t.width;
		st.hTotal = static_cast<uint32_t>(t.hTotal());
		st.hFront = t.hSyncOffset;
		st.hSync = t.hSyncWidth;
		st.vActive = t.height;
		st.vTotal = static_cast<uint32_t>(t.vTotal());
		st.vFront = t.vSyncOffset;
		st.vSync = t.vSyncWidth;
		st.pixelKHz = static_cast<uint32_t>((t.pixelClockHz + 500ULL) / 1000ULL);
		st.pitchPixels = (t.width + 63u) & ~63u;
		st.link = rdna4dml::Link::HdmiTmds;
		st.bpc = bpc;
		st.lanes = 0u;
		st.dscSlices = 0u;
		st.dscBppX16 = 0u;
		st.cursorWidth = 64u;
		return rdna4dml::solve(in, out) && out.streams[0].mainHubpRegs[0].valid;
	};

	const auto caps20 = make_hdmi21_caps(0u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t1440p120 = make_timing(2560u, 1440u, 160u, 85u, 497750000ULL);
	const auto t1080p120 = make_timing(1920u, 1080u, 280u, 45u, 297000000ULL);
	const auto t4096p60 = make_timing(4096u, 2160u, 304u, 90u, 594000000ULL);

	auto dmlIn = std::make_unique<rdna4dml::Input>();
	auto dmlOut = std::make_unique<rdna4dml::Result>();

	// 1. Verify real DML 2.1 solver succeeds for HDMI TMDS modes on both RDNA 4 SoC fixtures.
	const rdna4edidmodes::DetailedTiming hdmiModes[] = { t4k60, t1440p120, t1080p120, t4096p60 };
	for (const auto &socFx : fixture_socs) {
		for (const auto &m : hdmiModes) {
			const bool ok = solveHdmiDml(socFx, m, 8u, *dmlIn, *dmlOut);
			expect(ok && dmlOut->streams[0].detSegments[0] > 0u &&
			       dmlOut->streams[0].globalSync.vstartupLines > 0u,
			       "DML 2.1 solves HDMI TMDS mode with valid HUBP/TTU/GlobalSync/DET");
		}
	}

	// 2. Full register-bank HDMI transitions across parameterized OTG/pipe routes:
	//    4K60 -> 1440p120 -> 1080p120 -> 4K60 (including upward clock raise & sibling DET preservation).
	struct RouteCase {
		HdmiRoute route;
		uint32_t primaryPipe;
		uint32_t siblingPipe;
	};
	const RouteCase cases[] = {
		{ { 0u, 0u, 0u, 0u, 0u, 0u }, 0u, 2u },
		{ { 2u, 3u, 3u, 3u, 3u, 3u }, 1u, 0u }, // cross-mapped OTG2 <- pipe 1
	};

	const uint32_t seg2 = dcn41_allow_expected_segs[2];
	for (const auto &rc : cases) {
		FakeHdmiHw hw {};
		hw.init_active_route(rc.route.otg, rc.route.dig, rc.route.link, t4k60);
		hw.seed_resize_pipe(rc.primaryPipe, t4k60.width, t4k60.height, t4k60.width, 9u, 8u, rc.route.otg);
		// Seed a live sibling pipe so CRB reprogramming must preserve sibling DET segments.
		const uint32_t sibOtgOff = rc.siblingPipe * rdna4modeset::kSeg2OtgStride;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + sibOtgOff] = rdna4det::kOtgActiveMask;
		hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + rc.siblingPipe] =
		    4u | (4u << rdna4det::kDetCurShift);

		HdmiPriorLink prior {};
		prior.transport = HdmiTransport::HdmiTmds;
		prior.pixelClockKhz = 594000u;
		prior.bpc = 8u;
		prior.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
		prior.scdcPresent = true;

		struct StepSpec {
			rdna4edidmodes::DetailedTiming timing;
			uint64_t framePeriodUs;
			uint32_t minDispClkKhz;
		};
		const StepSpec seq[] = {
			{ t1440p120, 8333ULL, 623700u }, // prior 594 MHz > target 497.75 MHz -> holds 594 MHz floor
			{ t1080p120, 8333ULL, 522638u }, // prior 497.75 MHz > target 297 MHz
			{ t4k60, 16667ULL, 623700u },    // upward switch 297 MHz -> 594 MHz raises DISPCLK
		};

		const uint32_t ob = rc.route.otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t hb = rc.primaryPipe * rdna4modeset::kSeg2HubpStride;
		const uint32_t dppB = rc.primaryPipe * rdna4modeset::kSeg2DppStride;
		const uint32_t dpgB = rc.primaryPipe * rdna4modeset::kSeg2DpgStride;
		AviInfoParams avi {};

		for (const auto &step : seq) {
			expect(solveHdmiDml(fixture_socs[0], step.timing, 8u, *dmlIn, *dmlOut),
			       "DML 2.1 solves HDMI resize target");
			const uint32_t pitchPx = (step.timing.width + 63u) & ~63u;
			rdna4modeset::ModeGeometry geom {};
			geom.pitchPixels = pitchPx;
			geom.enableResize = true;
			geom.allowOdmCombine = false;
			geom.dchubRefClkKhz = dmlIn->soc.references.dchubRefKHz;
			geom.compbufSegs = dmlOut->compbufSegments;
			geom.detSegsPrimary = dmlOut->streams[0].detSegments[0];
			geom.hubpRegsPrimary = &dmlOut->streams[0].mainHubpRegs[0];
			geom.ttuPrimary = &dmlOut->streams[0].lumaTtu[0];
			geom.globalSync = &dmlOut->streams[0].globalSync;

			auto plan = plan_hdmi_mode(step.timing, caps20, scdcOk, 8u, false, false);
			plan.geom = &geom;
			hw.activeFramePeriodUs = step.framePeriodUs;
			const uint32_t prevRaiseCalls = hw.raiseClockCalls;
			const auto res = switch_hdmi_mode(hw.iface(), rc.route, step.timing, plan, prior, avi);

			expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack && res.resized,
			       "HDMI DML 2.1 resize switch succeeds with resized=true");
			expect(res.crbStatus == rdna4det::kOk && !hw.sawHazard && !hw.sawDisallowed,
			       "HDMI resize CRB commit ok with zero allowlist/hazard violations");
			expect(hw.raiseClockCalls == prevRaiseCalls + 1u && hw.lastDispClkKhz >= step.minDispClkKhz,
			       "live HDMI resize raises DISPCLK to >= 1.05 * max(prior, target)");

			const uint32_t wantDim = (step.timing.width & 0x3FFFu) | ((step.timing.height & 0x3FFFu) << 16);
			expect(hw.regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb] == wantDim,
			       "HUBP primary viewport dimensions match resized HDMI target");
			expect(hw.regs[seg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb] == ((pitchPx - 1u) & 0x3FFFu),
			       "HUBPREQ surface pitch matches resized HDMI target");
			expect(hw.regs[seg2 + rdna4modeset::kSeg2Dscl0SclMode + dppB] == 0u &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dppB] == wantDim &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Dscl0MpcSize + dppB] == wantDim,
			       "DSCL programmed to 1:1 unity bypass at resized HDMI dimensions");
			const uint32_t wantDpgDim = ((step.timing.width & 0x3FFFu) << 16) | (step.timing.height & 0x3FFFu);
			expect(hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Dimensions + dpgB] == wantDpgDim &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control + dpgB] == 0u,
			       "DPG dimensions updated and DPG unblanked after atomic resize");
			expect(hw.regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + ob] ==
			       (dmlOut->streams[0].globalSync.vstartupLines & 0x3FFu),
			       "OTG VSTARTUP reflects DML 2.1 GlobalSync");
			expect((hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + rc.siblingPipe] & rdna4det::kDetSizeMask) == 4u,
			       "HDMI single-pipe CRB preserves sibling active pipe DET segments");

			prior.transport = plan.transport;
			prior.pixelClockKhz = plan.pixelClockKhz;
			prior.bpc = plan.bpc;
			prior.scdcTmdsConfig = plan.scdcTmdsConfig;
		}

		// 3. Atomic rollback on steady-state underflow during 4K60 -> 1440p120 HDMI resize
		//    restores HUBP, HUBPREQ, DSCL, DPG, DET/CRB, OTG, and SCDC registers byte-for-byte.
		{
			const uint32_t origVp = hw.regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb];
			const uint32_t origPitch = hw.regs[seg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb];
			const uint32_t origBlank0 = hw.regs[seg2 + rdna4modeset::kSeg2HubpReq0Blank0 + hb];
			const uint32_t origRecout = hw.regs[seg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dppB];
			const uint32_t origDpgDim = hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Dimensions + dpgB];
			const uint32_t origDet = hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + rc.primaryPipe] & rdna4det::kDetSizeMask;
			const uint32_t origHTotal = hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob];
			const uint32_t origVStartup = hw.regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + ob];
			const uint32_t origPstate = hw.regs[seg2 + rdna4modeset::kSeg2Otg0PstateReg + ob];

			expect(solveHdmiDml(fixture_socs[1], t1440p120, 8u, *dmlIn, *dmlOut),
			       "DML 2.1 solves 1440p120 for rollback test");
			rdna4modeset::ModeGeometry geom {};
			geom.pitchPixels = 2560u;
			geom.enableResize = true;
			geom.dchubRefClkKhz = dmlIn->soc.references.dchubRefKHz;
			geom.compbufSegs = dmlOut->compbufSegments;
			geom.detSegsPrimary = dmlOut->streams[0].detSegments[0];
			geom.hubpRegsPrimary = &dmlOut->streams[0].mainHubpRegs[0];
			geom.ttuPrimary = &dmlOut->streams[0].lumaTtu[0];
			geom.globalSync = &dmlOut->streams[0].globalSync;

			auto plan = plan_hdmi_mode(t1440p120, caps20, scdcOk, 8u, false, false);
			plan.geom = &geom;
			hw.activeFramePeriodUs = 8333ULL;
			hw.forceUnderflow = true;
			hw.forcedUnderflowBits = rdna4det::kOptcUnderflowMask;

			const auto fail = switch_hdmi_mode(hw.iface(), rc.route, t1440p120, plan, prior, avi);
			expect(fail.status == HdmiSwitchStatus::Underflow && fail.rolledBack && !fail.resized,
			       "HDMI resize underflow triggers atomic rollback with resized=false");
			expect(hw.regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb] == origVp &&
			       hw.regs[seg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb] == origPitch &&
			       hw.regs[seg2 + rdna4modeset::kSeg2HubpReq0Blank0 + hb] == origBlank0 &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dppB] == origRecout &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Dimensions + dpgB] == origDpgDim &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control + dpgB] == 0u &&
			       (hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + rc.primaryPipe] & rdna4det::kDetSizeMask) == origDet &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob] == origHTotal &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + ob] == origVStartup &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Otg0PstateReg + ob] == origPstate,
			       "HDMI resize rollback restores HUBP/HUBPREQ/DSCL/DPG/DET/OTG registers byte-for-byte");
			expect(!hw.sawHazard && !hw.sawDisallowed,
			       "HDMI resize rollback respects allowlist and hazard guard");

			// 4. Master update lock timeout fails closed with ResizeFailed/ResizeLock and rolls back.
			hw.forceUnderflow = false;
			hw.failMasterLock = true;
			const auto lockFail = switch_hdmi_mode(hw.iface(), rc.route, t1440p120, plan, prior, avi);
			expect(lockFail.status == HdmiSwitchStatus::ResizeFailed &&
			       lockFail.failSubstage == HdmiFailSubstage::ResizeLock &&
			       lockFail.rolledBack && !lockFail.resized,
			       "HDMI resize OTG_MASTER_UPDATE_LOCK timeout reports ResizeLock and rolls back");
			expect(hw.regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb] == origVp &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob] == origHTotal &&
			       hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control + dpgB] == 0u,
			       "HDMI ResizeLock rollback restores prior OTG, HUBP, and unblanks DPG even when lock times out");

			// 5. HDMI resize without a valid DML2.1 solution (detSegsPrimary==0 or null HUBP/TTU) fails closed.
			hw.failMasterLock = false;
			rdna4modeset::ModeGeometry noDmlGeom {};
			noDmlGeom.pitchPixels = 2560u;
			noDmlGeom.enableResize = true;
			noDmlGeom.detSegsPrimary = 0u;
			noDmlGeom.hubpRegsPrimary = nullptr;
			noDmlGeom.ttuPrimary = nullptr;
			auto noDmlPlan = plan;
			noDmlPlan.geom = &noDmlGeom;
			const auto noDmlRes = switch_hdmi_mode(hw.iface(), rc.route, t1440p120, noDmlPlan, prior, avi);
			expect(noDmlRes.status == HdmiSwitchStatus::ResizeFailed &&
			       noDmlRes.failSubstage == HdmiFailSubstage::ResizeCrbPlan &&
			       noDmlRes.crbStatus == rdna4det::kSkippedBudget &&
			       !noDmlRes.resized && !noDmlRes.rolledBack,
			       "HDMI resize fails closed before hardware writes when DML2.1 CRB/HUBP/TTU is absent");

			// 6. DML 2.1 accepts Link::HdmiFrl for >600 MHz HDMI 2.1 FRL modes (e.g. 4K@120Hz 10-bpc).
			*dmlIn = rdna4dml::Input {};
			*dmlOut = rdna4dml::Result {};
			dmlIn->soc = makeSoc(fixture_socs[1]);
			dmlIn->count = 1u;
			auto &fs = dmlIn->streams[0];
			fs.hActive = 3840u; fs.hTotal = 4400u; fs.hFront = 176u; fs.hSync = 88u;
			fs.vActive = 2160u; fs.vTotal = 2250u; fs.vFront = 8u; fs.vSync = 10u;
			fs.pixelKHz = 1188000u;
			fs.pitchPixels = 3840u;
			fs.link = rdna4dml::Link::HdmiFrl;
			fs.bpc = 10u;
			fs.lanes = 0u;
			fs.cursorWidth = 64u;
			expect(rdna4dml::solve(*dmlIn, *dmlOut) && dmlOut->streams[0].mainHubpRegs[0].valid,
			       "DML 2.1 solves 4K@120Hz 10-bpc via Link::HdmiFrl");
		}
	}
}

void test_hdmi_hotplug_tmds_frl_and_failure_matrix() {
	using namespace rdna4hdmi;

	// Simulated HDMI hotplug, TMDS/FRL mode-switch, and failure matrix across varied profiles:
	// 1920x1080@60 TMDS, 2560x1440@120 TMDS, 3840x2160@60 TMDS, 3840x2160@120 FRL, 5120x2880@60 FRL.
	auto fillClockTable = [](rdna4dml::ClockTable &dst, const uint32_t *src, size_t n) {
		dst.count = static_cast<uint32_t>(n);
		for (size_t i = 0u; i < n; ++i) dst.kHz[i] = src[i];
	};
	auto makeSoc = [&](const fixture_soc &fs) {
		rdna4dml::Soc s {};
		s.mallMiB = fs.mall_mib;
		s.dramChannels = fs.dram_channels;
		s.dramChannelWidthBytes = FIXTURE_DRAM_CHANNEL_WIDTH_BYTES;
		s.dramTransactionsPerClock = FIXTURE_DRAM_TRANSACTIONS_PER_CLOCK;
		fillClockTable(s.uclk, fixture_uclk_khz, sizeof(fixture_uclk_khz) / sizeof(fixture_uclk_khz[0]));
		fillClockTable(s.fclk, fixture_fclk_khz, sizeof(fixture_fclk_khz) / sizeof(fixture_fclk_khz[0]));
		fillClockTable(s.dcfclk, fixture_dcfclk_khz, sizeof(fixture_dcfclk_khz) / sizeof(fixture_dcfclk_khz[0]));
		fillClockTable(s.socclk, fixture_socclk_khz, sizeof(fixture_socclk_khz) / sizeof(fixture_socclk_khz[0]));
		fillClockTable(s.dispclk, fixture_dispclk_khz, sizeof(fixture_dispclk_khz) / sizeof(fixture_dispclk_khz[0]));
		fillClockTable(s.dppclk, fixture_dppclk_khz, sizeof(fixture_dppclk_khz) / sizeof(fixture_dppclk_khz[0]));
		fillClockTable(s.dtbclk, fixture_dtbclk_khz, sizeof(fixture_dtbclk_khz) / sizeof(fixture_dtbclk_khz[0]));
		s.uclkBlackoutNs = FIXTURE_UCLK_BLACKOUT_NS;
		s.fclkBlackoutNs = FIXTURE_FCLK_BLACKOUT_NS;
		s.stutterEnterExitNs = FIXTURE_STUTTER_ENTER_EXIT_NS;
		s.stutterExitNs = FIXTURE_STUTTER_EXIT_NS;
		s.references.dpRefKHz = 720000u;
		s.references.dchubRefKHz = 50000u;
		s.references.vcoKHz = 4320000u;
		s.crystalKHz = 100000u;
		return s;
	};
	auto solveHdmi = [&](const fixture_soc &fs, const rdna4edidmodes::DetailedTiming &t,
	                     uint8_t bpc, rdna4dml::Link link,
	                     rdna4dml::Input &in, rdna4dml::Result &out) -> bool {
		in = rdna4dml::Input {};
		out = rdna4dml::Result {};
		in.soc = makeSoc(fs);
		in.count = 1u;
		auto &st = in.streams[0];
		st.hActive = t.width;
		st.hTotal = static_cast<uint32_t>(t.hTotal());
		st.hFront = t.hSyncOffset;
		st.hSync = t.hSyncWidth;
		st.vActive = t.height;
		st.vTotal = static_cast<uint32_t>(t.vTotal());
		st.vFront = t.vSyncOffset;
		st.vSync = t.vSyncWidth;
		st.pixelKHz = static_cast<uint32_t>((t.pixelClockHz + 500ULL) / 1000ULL);
		st.pitchPixels = (t.width + 63u) & ~63u;
		st.link = link;
		st.bpc = bpc;
		st.lanes = 0u;
		st.cursorWidth = 64u;
		return rdna4dml::solve(in, out) && out.streams[0].mainHubpRegs[0].valid;
	};

	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const auto t1080p60  = make_timing(1920u, 1080u, 280u, 45u,  148500000ULL);
	const auto t1440p120 = make_timing(2560u, 1440u, 160u, 85u,  497750000ULL);
	const auto t4k60     = make_timing(3840u, 2160u, 560u, 90u,  594000000ULL);
	const auto t4k120    = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
	const auto t5k60     = make_timing(5120u, 2880u, 160u, 92u,  941000000ULL);

	auto dmlIn = std::make_unique<rdna4dml::Input>();
	auto dmlOut = std::make_unique<rdna4dml::Result>();

	// 1. Verify TMDS/FRL planning and DML 2.1 solve across all 5 HDMI profiles on both SoC fixtures.
	struct ProfileSpec {
		rdna4edidmodes::DetailedTiming timing;
		uint8_t bpc;
		bool hdr10;
		HdmiTransport wantTransport;
		rdna4dml::Link dmlLink;
	};
	const ProfileSpec profiles[] = {
		{ t1080p60,  8u,  false, HdmiTransport::HdmiTmds, rdna4dml::Link::HdmiTmds },
		{ t1440p120, 8u,  false, HdmiTransport::HdmiTmds, rdna4dml::Link::HdmiTmds },
		{ t4k60,     8u,  false, HdmiTransport::HdmiTmds, rdna4dml::Link::HdmiTmds },
		{ t4k120,    10u, true,  HdmiTransport::HdmiFrl,  rdna4dml::Link::HdmiFrl  },
		{ t5k60,     10u, true,  HdmiTransport::HdmiFrl,  rdna4dml::Link::HdmiFrl  },
	};
	for (const auto &pr : profiles) {
		const auto plan = plan_hdmi_mode(pr.timing, caps21, scdcOk, pr.bpc, pr.hdr10, true);
		expect(plan.status == HdmiPlanStatus::Ok && plan.transport == pr.wantTransport,
		       "HDMI hotplug matrix selects expected TMDS/FRL transport across 1080p..5K");
		for (const auto &socFx : fixture_socs) {
			expect(solveHdmi(socFx, pr.timing, pr.bpc, pr.dmlLink, *dmlIn, *dmlOut) &&
			       dmlOut->streams[0].detSegments[0] > 0u,
			       "DML 2.1 solves HDMI TMDS/FRL profile across 16-ch and 32-ch SoC fixtures");
		}
	}

	// 2. Simulated dual-display HDMI hotplug sequence on non-zero pipe/OTG (OTG1 <- pipe 2, sibling pipe 0):
	//    1080p60 -> upsize !dmlSolved (0 MMIO writes) -> ResizeLock 25 ms timeout rollback (DPG unblanked) ->
	//    valid 1440p120 -> 4K60 -> FRL 4K120 -> SCDC disconnect refusal -> 1080p60 TMDS reconnect.
	const uint32_t seg2 = dcn41_allow_expected_segs[2];
	const HdmiRoute route { 1u, 2u, 2u, 2u, 2u, 2u };
	const uint32_t primaryPipe = 2u;
	const uint32_t siblingPipe = 0u;
	const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t hb = primaryPipe * rdna4modeset::kSeg2HubpStride;
	const uint32_t dpgB = primaryPipe * rdna4modeset::kSeg2DpgStride;

	FakeHdmiHw hw {};
	hw.init_active_route(route.otg, route.dig, route.link, t1080p60);
	hw.seed_resize_pipe(primaryPipe, t1080p60.width, t1080p60.height, t1080p60.width, 6u, 8u, route.otg);
	// Live sibling primary display on pipe 0 holding 6 DET segments.
	hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] = rdna4det::kOtgActiveMask;
	hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + siblingPipe] = 6u | (6u << rdna4det::kDetCurShift);

	HdmiPriorLink prior {};
	prior.transport = HdmiTransport::HdmiTmds;
	prior.pixelClockKhz = 148500u;
	prior.bpc = 8u;
	prior.scdcTmdsConfig = 0x00u;
	prior.scdcPresent = true;
	AviInfoParams avi {};

	// 2a. Upsize 1080p60 -> 4K60 with !dmlSolved must fail closed with ZERO MMIO writes.
	{
		rdna4modeset::ModeGeometry noDmlGeom {};
		noDmlGeom.pitchPixels = t4k60.width;
		noDmlGeom.enableResize = true;
		noDmlGeom.detSegsPrimary = 0u;
		noDmlGeom.hubpRegsPrimary = nullptr;
		noDmlGeom.ttuPrimary = nullptr;
		auto plan = plan_hdmi_mode(t4k60, caps21, scdcOk, 8u, false, true);
		plan.geom = &noDmlGeom;
		const uint32_t writesBefore = hw.writeCount;
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k60, plan, prior, avi);
		expect(res.status == HdmiSwitchStatus::ResizeFailed &&
		       res.failSubstage == HdmiFailSubstage::ResizeCrbPlan &&
		       !res.resized && !res.rolledBack &&
		       hw.writeCount == writesBefore &&
		       (hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + siblingPipe] & rdna4det::kDetSizeMask) == 6u,
		       "HDMI upsize with !dmlSolved fails closed with zero MMIO mutations and preserves sibling DET");
	}

	// 2b. ResizeLock 25 ms timeout during 1080p60 -> 1440p120 unconditionally unblanks DPG and restores OTG/HUBP.
	{
		expect(solveHdmi(fixture_socs[0], t1440p120, 8u, rdna4dml::Link::HdmiTmds, *dmlIn, *dmlOut),
		       "DML 2.1 solves 1440p120 for ResizeLock timeout test");
		rdna4modeset::ModeGeometry geom {};
		geom.pitchPixels = (t1440p120.width + 63u) & ~63u;
		geom.enableResize = true;
		geom.dchubRefClkKhz = dmlIn->soc.references.dchubRefKHz;
		geom.compbufSegs = dmlOut->compbufSegments;
		geom.detSegsPrimary = dmlOut->streams[0].detSegments[0];
		geom.hubpRegsPrimary = &dmlOut->streams[0].mainHubpRegs[0];
		geom.ttuPrimary = &dmlOut->streams[0].lumaTtu[0];
		geom.globalSync = &dmlOut->streams[0].globalSync;

		auto plan = plan_hdmi_mode(t1440p120, caps21, scdcOk, 8u, false, true);
		plan.geom = &geom;
		const uint32_t origVp = hw.regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb];
		const uint32_t origHTotal = hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob];
		const uint64_t tBefore = hw.nowUsVal;
		hw.failMasterLock = true;
		const auto res = switch_hdmi_mode(hw.iface(), route, t1440p120, plan, prior, avi);
		hw.failMasterLock = false;
		expect(res.status == HdmiSwitchStatus::ResizeFailed &&
		       res.failSubstage == HdmiFailSubstage::ResizeLock &&
		       res.rolledBack && !res.resized &&
		       (hw.nowUsVal - tBefore) >= 25000ULL &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control + dpgB] == 0u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb] == origVp &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTotal + ob] == origHTotal &&
		       (hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + siblingPipe] & rdna4det::kDetSizeMask) == 6u,
		       "HDMI ResizeLock 25 ms timeout rollback unblanks DPG and preserves prior OTG/HUBP/sibling DET");
	}

	// 2c. Live TMDS -> TMDS -> FRL transitions preserve sibling pipe DET and update geometry cleanly.
	struct LiveStep {
		rdna4edidmodes::DetailedTiming timing;
		uint8_t bpc;
		bool hdr10;
		rdna4dml::Link dmlLink;
		uint64_t frameUs;
	};
	const LiveStep liveSteps[] = {
		{ t1440p120, 8u,  false, rdna4dml::Link::HdmiTmds, 8333ULL },
		{ t4k60,     8u,  false, rdna4dml::Link::HdmiTmds, 16667ULL },
		{ t4k120,    10u, true,  rdna4dml::Link::HdmiFrl,  8333ULL },
	};
	for (const auto &st : liveSteps) {
		expect(solveHdmi(fixture_socs[1], st.timing, st.bpc, st.dmlLink, *dmlIn, *dmlOut),
		       "DML 2.1 solves dual-display HDMI live step");
		rdna4modeset::ModeGeometry geom {};
		geom.pitchPixels = (st.timing.width + 63u) & ~63u;
		geom.enableResize = true;
		geom.dchubRefClkKhz = dmlIn->soc.references.dchubRefKHz;
		geom.compbufSegs = dmlOut->compbufSegments;
		geom.detSegsPrimary = dmlOut->streams[0].detSegments[0];
		geom.hubpRegsPrimary = &dmlOut->streams[0].mainHubpRegs[0];
		geom.ttuPrimary = &dmlOut->streams[0].lumaTtu[0];
		geom.globalSync = &dmlOut->streams[0].globalSync;

		auto plan = plan_hdmi_mode(st.timing, caps21, scdcOk, st.bpc, st.hdr10, true);
		plan.geom = &geom;
		hw.activeFramePeriodUs = st.frameUs;
		hw.frlScript = { { 0x11u, 0x11u }, { 0x00u, 0x00u } };
		hw.frlStepCursor = 0u;
		hw.frlStartAck = true;
		const auto res = switch_hdmi_mode(hw.iface(), route, st.timing, plan, prior, avi);
		const uint32_t wantDim = (st.timing.width & 0x3FFFu) | ((st.timing.height & 0x3FFFu) << 16);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack && res.resized &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb] == wantDim &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control + dpgB] == 0u &&
		       (hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + siblingPipe] & rdna4det::kDetSizeMask) == 6u,
		       "dual-display HDMI TMDS/FRL resize succeeds while preserving sibling pipe DET");
		prior.transport = plan.transport;
		prior.pixelClockKhz = plan.pixelClockKhz;
		prior.bpc = plan.bpc;
		prior.scdcTmdsConfig = plan.scdcTmdsConfig;
	}

	// 2c-odm. Symmetric sibling 2:1 ODM preservation: when sibling OTG0 runs 2:1 ODM on HUBP0+HUBP1
	//         (OTG1=0, DET0=6, DET1=6), HDMI modeset on OTG2 preserves BOTH DET0 and DET1.
	{
		FakeHdmiHw odmHw {};
		const HdmiRoute odmRoute { 2u, 2u, 2u, 2u, 2u, 2u };
		odmHw.init_active_route(odmRoute.otg, odmRoute.dig, odmRoute.link, t4k60);
		odmHw.seed_resize_pipe(2u, t4k60.width, t4k60.height, t4k60.width, 8u, 1u, odmRoute.otg);
		odmHw.activeFramePeriodUs = 8333ULL;
		odmHw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + 0u * rdna4modeset::kSeg2OtgStride] = rdna4det::kOtgActiveMask;
		odmHw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + 1u * rdna4modeset::kSeg2OtgStride] = 0u;
		odmHw.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + 0u * rdna4modeset::kSeg2OdmStride] =
		    (1u) | (0u << 16u) | (1u << 20u);
		odmHw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 0u] = 6u | (6u << rdna4det::kDetCurShift);
		odmHw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 1u] = 6u | (6u << rdna4det::kDetCurShift);
		expect(solveHdmi(fixture_socs[1], t1440p120, 8u, rdna4dml::Link::HdmiTmds, *dmlIn, *dmlOut),
		       "DML 2.1 solves HDMI resize alongside sibling 2:1 ODM");
		rdna4modeset::ModeGeometry geom {};
		geom.pitchPixels = (t1440p120.width + 63u) & ~63u;
		geom.enableResize = true;
		geom.dchubRefClkKhz = dmlIn->soc.references.dchubRefKHz;
		geom.compbufSegs = dmlOut->compbufSegments;
		geom.detSegsPrimary = dmlOut->streams[0].detSegments[0];
		geom.hubpRegsPrimary = &dmlOut->streams[0].mainHubpRegs[0];
		geom.ttuPrimary = &dmlOut->streams[0].lumaTtu[0];
		geom.globalSync = &dmlOut->streams[0].globalSync;
		auto plan = plan_hdmi_mode(t1440p120, caps21, scdcOk, 8u, false, true);
		plan.geom = &geom;
		HdmiPriorLink priorOdm {};
		priorOdm.transport = HdmiTransport::HdmiTmds;
		priorOdm.pixelClockKhz = 594000u;
		priorOdm.bpc = 8u;
		priorOdm.scdcPresent = true;
		priorOdm.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
		const auto res = switch_hdmi_mode(odmHw.iface(), odmRoute, t1440p120, plan, priorOdm, avi);
		const uint32_t d0 = odmHw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 0u] & rdna4det::kDetSizeMask;
		const uint32_t d1 = odmHw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 1u] & rdna4det::kDetSizeMask;
		const uint32_t d2 = odmHw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 2u] & rdna4det::kDetSizeMask;
		const uint32_t cb = odmHw.regs[seg2 + rdna4det::kSeg2CompbufCtrl] & rdna4det::kDetSizeMask;
		expect(res.status == HdmiSwitchStatus::Ok && d0 == 6u && d1 == 6u &&
		       d2 >= rdna4det::kDisp2DetSegs && cb >= 1u &&
		       (cb + d0 + d1 + d2) <= rdna4det::kHardwareCrbBudgetSegs,
		       "HDMI resize preserves sibling 2:1 ODM partner pipe DET1 alongside DET0 within 21-seg CRB");
	}

	// 2d. Simulated sink unplug/SCDC loss fails closed for >340 MHz TMDS and FRL, then reconnects 1080p60 TMDS.
	rdna4hdmiauto::ScdcProbe disconnectedScdc {};
	disconnectedScdc.attempted = true;
	disconnectedScdc.readable = false;
	expect(plan_hdmi_mode(t4k60, caps21, disconnectedScdc, 8u, false, true).status == HdmiPlanStatus::ScdcRequiredMissing &&
	       plan_hdmi_mode(t4k120, caps21, disconnectedScdc, 10u, true, true).status == HdmiPlanStatus::ScdcRequiredMissing &&
	       plan_hdmi_mode(t1080p60, caps21, disconnectedScdc, 8u, false, true).status == HdmiPlanStatus::Ok,
	       "HDMI hotplug SCDC loss rejects >340 MHz TMDS/FRL and permits 1080p60 TMDS reconnect");
}

void test_detached_plane_runtime_switch_and_global_sync() {
	using namespace rdna4hdmi;
	const HdmiRoute route { /*otg=*/2u, /*dig=*/2u, /*link=*/2u, /*hpd=*/2u, /*ddcLine=*/2u, /*pllIdx=*/2u };
	const auto t1080p60 = make_timing(1920u, 1080u, 280u, 45u, 148500000ULL);
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto caps20 = make_hdmi21_caps(0u, 600000u);
	const auto scdcOk = make_scdc_ok();
	HdmiPriorLink prior {};
	prior.transport = HdmiTransport::HdmiTmds;
	prior.pixelClockKhz = 148500u;
	prior.bpc = 8u;
	prior.scdcTmdsConfig = 0x00u;
	prior.frlRate = FrlRate::None;
	prior.scdcPresent = true;
	const AviInfoParams avi { HdmiPixelEncoding::Rgb444, HdmiColorimetry::Bt709, HdmiQuantRange::Full };

	const uint32_t seg2 = FakeHdmiHw::segBase(2u);
	const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;

	// A. With detachedPlane == false and OPTC reporting underflow (no pixel producer), live switch fails closed.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t1080p60);
		hw.forceUnderflow = true;
		const auto plan = plan_hdmi_mode(t4k60, caps20, scdcOk, 8u, false, false);
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k60, plan, prior, avi, nullptr, true, false);
		expect(res.status == HdmiSwitchStatus::Underflow && res.rolledBack,
		       "attached-plane HDMI runtime switch still fails closed on OPTC underflow");
	}

	// B. With detachedPlane == true (secondary plane torn down prior to DML2.1 plane rebuild),
	//    runtime switch skips no-plane OPTC underflow check while still verifying rate and
	//    programming DML 2.1 GlobalSync onto OTG2.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t1080p60);
		hw.forceUnderflow = true;
		rdna4dml::GlobalSync gs {};
		gs.vstartupLines = 27u;
		gs.vupdateOffsetPixels = 512u;
		gs.vupdateWidthPixels = 256u;
		gs.vreadyOffsetPixels = 192u;
		gs.pstateKeepoutStartLines = 11u;
		rdna4modeset::ModeGeometry syncGeom {};
		syncGeom.enableResize = false;
		syncGeom.globalSync = &gs;

		auto plan = plan_hdmi_mode(t4k60, caps20, scdcOk, 8u, false, false);
		plan.detachedPlane = true;
		plan.geom = &syncGeom;
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k60, plan, prior, avi, nullptr, true, false);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack && !res.resized &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + ob] == 27u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VUpdate + ob] == ((256u << 16) | 512u) &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VReady + ob] == 192u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0PstateReg + ob] & 0x7FFFu) == 11u &&
		       !hw.sawHazard && !hw.sawDisallowed,
		       "detached-plane runtime HDMI switch skips no-plane OPTC underflow and programs DML GlobalSync");
	}
}

void test_hpo_frl_dsc_cvtem_and_matrix() {
	using namespace rdna4hdmi;
	using namespace rdna4hdmifrl;

	// 1. HDMI 2.1a Table 10-7 DSC 1.2a sink decoder (codes 1..7 + fail-closed missing chunk/rate).
	{
		rdna4hdmiauto::HdmiSinkCaps c = make_hdmi21_caps(6u, 600000u);
		c.dsc12Supported = true;
		c.dsc10bpc = true;
		c.dsc12bpc = true;
		c.dscMaxFrlRateCode = 6u;
		c.dscMaxSlicesCode = 5u; // 8 slices @ 400 MHz
		c.dscTotalChunkKBytesValid = true;
		c.dscTotalChunkKBytes = 7u; // (7+1)*1024 = 8192 B

		const auto d5 = decode_hdmi_dsc_caps(c);
		expect(d5.supported && d5.maxSlices == 8u && d5.maxSliceClkKhz == 400000u &&
		       d5.maxPixelClkKhz == 3200000u && d5.maxFrlRateCode == 6u &&
		       d5.maxTotalChunkBytes == 8192u && hdmi_dsc_supports_bpc(d5, 8u) &&
		       hdmi_dsc_supports_bpc(d5, 10u) && hdmi_dsc_supports_bpc(d5, 12u),
		       "Table 10-7 code 5 decodes 8 slices @ 400 MHz, 8192 B chunk, 8/10/12 bpc");

		// Missing dscTotalChunkKBytesValid fails closed
		auto badChunk = c;
		badChunk.dscTotalChunkKBytesValid = false;
		expect(!decode_hdmi_dsc_caps(badChunk).supported, "missing DSC_TotalChunkKBytes fails closed");

		// Invalid slice code 0 or >= 8 fails closed
		auto badSl = c;
		badSl.dscMaxSlicesCode = 0u;
		expect(!decode_hdmi_dsc_caps(badSl).supported, "DSC_Max_Slices=0 fails closed");
		badSl.dscMaxSlicesCode = 8u;
		expect(!decode_hdmi_dsc_caps(badSl).supported, "DSC_Max_Slices=8 fails closed");

		// Clamps DSC max FRL rate to link maxFrlRateCode
		auto capF4 = c;
		capF4.maxFrlRateCode = 4u;
		expect(decode_hdmi_dsc_caps(capF4).maxFrlRateCode == 4u,
		       "DSC max FRL rate clamps to link maxFrlRateCode");
	}

	// 2. Generalized FRL1..FRL6 + DSC 1.2a matrix across diverse resolutions, refresh rates, and bpc.
	{
		rdna4hdmiauto::HdmiSinkCaps sinkDsc = make_hdmi21_caps(6u, 600000u);
		sinkDsc.dsc12Supported = true;
		sinkDsc.dsc10bpc = true;
		sinkDsc.dsc12bpc = true;
		sinkDsc.dscMaxFrlRateCode = 6u;
		sinkDsc.dscMaxSlicesCode = 5u; // 8 slices @ 400 MHz
		sinkDsc.dscTotalChunkKBytesValid = true;
		sinkDsc.dscTotalChunkKBytes = 15u; // 16384 B (supports up to 8K60 @ 12 bpp DSC)
		const auto scdcOk = make_scdc_ok();

		struct MatrixCase {
			const char *name;
			uint32_t w, h, hb, vb;
			uint64_t pclkHz;
			uint8_t bpc;
			bool hdr10;
			bool allowDualDsc;
			bool expectDsc;
			uint8_t minExpectedRate;
			uint8_t maxExpectedRate;
		};
		static constexpr MatrixCase kCases[] = {
			{ "1080p240 8bpc uncomp",  1920u, 1080u, 160u,  78u,  583000000ULL,  8u, false, false, false, 2u, 4u },
			{ "1440p240 10bpc uncomp", 2560u, 1440u, 160u, 115u,  985000000ULL, 10u, true,  false, false, 4u, 6u },
			{ "4K120 10bpc uncomp",    3840u, 2160u, 560u,  90u, 1188000000ULL, 10u, true,  false, false, 5u, 6u },
			{ "4K160 10bpc DSC",       3840u, 2160u, 160u, 115u, 1456000000ULL, 10u, true,  false, true,  3u, 6u },
			{ "4K160 12bpc DSC",       3840u, 2160u, 160u, 115u, 1456000000ULL, 12u, true,  false, true,  3u, 6u },
			{ "5120x2160@120 10bpc",   5120u, 2160u, 160u,  90u, 1425000000ULL, 10u, true,  false, true,  3u, 6u },
			{ "8K60 10bpc dual-DSC",   7680u, 4320u, 1120u, 180u, 2376000000ULL, 10u, true, true,  true,  4u, 6u },
		};
		for (const auto &mc : kCases) {
			const auto tm = make_timing(mc.w, mc.h, mc.hb, mc.vb, mc.pclkHz);
			const auto p = plan_hdmi_frl_and_dsc(tm, sinkDsc, mc.bpc, /*allowDsc=*/true, mc.allowDualDsc);
			expect(p.ok && p.useDsc == mc.expectDsc &&
			       p.frlRateCode >= mc.minExpectedRate && p.frlRateCode <= mc.maxExpectedRate &&
			       p.tb.status == DCN41_FRL_OK,
			       mc.name);
			if (mc.expectDsc) {
				expect(p.dscSlicesH > 0u && p.dscSliceHeight > 0u &&
				       p.tb.hc_active_target > 0u && (p.tb.hc_blank_target % 4u) == 0u,
				       mc.name);
			}
		}

		// Automatic DSC engagement via plan_hdmi_mode on 4K160 10bpc HDR10!
		const auto t4k160 = make_timing(3840u, 2160u, 160u, 115u, 1456000000ULL);
		const auto autoPlan = plan_hdmi_mode(t4k160, sinkDsc, scdcOk, 10u, true, true);
		expect(autoPlan.status == HdmiPlanStatus::Ok && autoPlan.transport == HdmiTransport::HdmiFrl &&
		       autoPlan.useDsc && autoPlan.dscSlicesH == 4u && autoPlan.dscBppX16 >= 128u &&
		       autoPlan.tbParams.status == DCN41_FRL_OK,
		       "plan_hdmi_mode auto-engages HDMI 2.1a DSC 1.2a for 4K160 10bpc HDR10");

		// Tiny chunk buffer (1024 B) rejects 4K160 DSC fail-closed
		auto tinyChunk = sinkDsc;
		tinyChunk.dscTotalChunkKBytes = 0u; // 1024 B total (< 4 slices * 960 px * 8 bpp / 8 = 3840 B)
		expect(!plan_hdmi_frl_and_dsc(t4k160, tinyChunk, 10u, true, false).ok,
		       "insufficient DSC_TotalChunkKBytes fails closed");
	}

	// 3. CVTEM EMP 6-packet framing & lossless 128-byte PPS round-trip + DMUB FRL PHY builder.
	{
		rdna4modeset::DscParams dp {};
		expect(rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &dp, true, 2u, 10u, 192u),
		       "computeDscParams 4K 4-slice 10bpc 12bpp ok");
		uint8_t pps[128] {};
		rdna4modeset::packDscPps128(dp, pps);
		uint8_t pkts[kCvtemPacketCount][kCvtemPacketBytes] {};
		pack_hdmi_dsc_cvtem_emp(pps, 48u, 32u, 80u, 5761u, pkts, /*isNew=*/true);
		uint8_t ppsBack[128] {};
		uint16_t hcOut = 0u;
		expect(pkts[0][4] == 0x86u && pkts[0][6] == 0x01u && pkts[0][7] == 0x00u && pkts[0][8] == 0x02u,
		       "CVTEM Packet 0 sets PB0=0x86 (New=1), OrgID=0x01, Data_Set_Tag=0x0002 (HDMI 2.1a CVTEM)");
		expect(unpack_and_verify_cvtem_emp(pkts, ppsBack, &hcOut) &&
		       memcmp(pps, ppsBack, 128u) == 0 && hcOut == 5761u,
		       "CVTEM EMP 6-packet round-trip reconstructs 128-byte DSC 1.2a PPS and exact non-mod3 HCActiveBytes");
		uint8_t pktsSteady[kCvtemPacketCount][kCvtemPacketBytes] {};
		pack_hdmi_dsc_cvtem_emp(pps, 48u, 32u, 80u, 5761u, pktsSteady, /*isNew=*/false);
		expect(pktsSteady[0][4] == 0x06u && unpack_and_verify_cvtem_emp(pktsSteady, ppsBack),
		       "CVTEM Packet 0 with isNew=false clears PB0 bit 7 (0x06) while keeping valid EMP framing");
		// Verify exact compute_cvtem_hc_active_bytes avoids tri-byte padding overshoot on non-mod3 byte counts.
		rdna4modeset::DscParams oddDsc {};
		oddDsc.numSlicesH = 4u;
		oddDsc.sliceChunkSize = 961u; // 4 * 961 = 3844 bytes (mod 3 == 1 -> tb.hc_active_target = 1282, 1282*3 = 3846)
		struct dcn41_frl_tb_params oddTb {};
		oddTb.hc_active_target = 1282u;
		expect(compute_cvtem_hc_active_bytes(oddDsc, oddTb) == 3844u,
		       "compute_cvtem_hc_active_bytes uses exact numSlicesH * sliceChunkSize (not padded hc_active_target * 3)");

		// DMUB FRL PHY command builder for enable, FFE drive, and disable
		static_assert(rdna4dpms::kDigModeHdmiFrl == 4u,
		              "ATOM_ENCODER_MODE_HDMI_FRL must be 4 (not DP 128b/132b 6)");
		rdna4dpms::DmubCmd cmdOn {}, cmdFfe {}, cmdOff {};
		expect(build_dmub_hdmi_frl_phy_cmd(&cmdOn, 2u, 1u, 1u, 6u, 0u) &&
		       build_dmub_hdmi_frl_phy_cmd(&cmdFfe, 2u, 1u, 2u, 6u, 3u) &&
		       build_dmub_hdmi_frl_phy_cmd(&cmdOff, 2u, 1u, 0u, 0u, 0u) &&
		       !build_dmub_hdmi_frl_phy_cmd(&cmdOn, 2u, 1u, 1u, 7u, 0u),
		       "build_dmub_hdmi_frl_phy_cmd validates rate & builds enable/FFE/disable");
		expect(((cmdOn.dw[1] >> 16) & 0xFFu) == rdna4dpms::kDigModeHdmiFrl &&
		       cmdOn.dw[2] == 66666u &&
		       ((cmdOff.dw[1] >> 16) & 0xFFu) == rdna4dpms::kDigModeHdmiFrl &&
		       ((cmdFfe.dw[1] >> 16) & 0xFFu) == 3u &&
		       (cmdFfe.dw[4] & 0xFFu) == 0u,
		       "DMUB FRL PHY commands encode digmode=4, symclk_10khz, and TxFFE modeLaneSet=ffeLevel & 3, txffeLaneSel=0");
	}

	// 4. End-to-end switch_hdmi_mode: TMDS 4K60 -> HPO FRL6 + DSC 1.2a 4K160 HDR10 -> rollback -> clean TMDS switch.
	{
		const HdmiRoute route { 0u, 0u, 0u, 0u, 0u, 0u };
		const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
		const auto t4k160 = make_timing(3840u, 2160u, 160u, 115u, 1456000000ULL);
		const HdmiPriorLink prior4k60 {
			HdmiTransport::HdmiTmds, 594000u, 8u,
			static_cast<uint8_t>(kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
			FrlRate::None, true
		};
		rdna4hdmiauto::HdmiSinkCaps sinkDsc = make_hdmi21_caps(6u, 600000u);
		sinkDsc.dsc12Supported = true;
		sinkDsc.dsc10bpc = true;
		sinkDsc.dscMaxFrlRateCode = 6u;
		sinkDsc.dscMaxSlicesCode = 5u;
		sinkDsc.dscTotalChunkKBytesValid = true;
		sinkDsc.dscTotalChunkKBytes = 7u;
		const auto scdcOk = make_scdc_ok();

		const auto plan160 = plan_hdmi_mode(t4k160, sinkDsc, scdcOk, 10u, true, true);
		expect(plan160.status == HdmiPlanStatus::Ok && plan160.useDsc, "4K160 DSC plan ready");

		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 6250ULL; // 160 Hz
		hw.frlScript = { { 0x00u, 0x00u } };
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta();

		const auto res = switch_hdmi_mode(hw.iface(), route, t4k160, plan160, prior4k60, avi, &hdrMeta);
		const uint32_t seg2 = dcn41_allow_expected_segs[2];
		const uint32_t seg3 = dcn41_allow_expected_segs[3];
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack &&
		       res.activeTransport == HdmiTransport::HdmiFrl &&
		       res.dscConfigured && res.cvtemUploaded && res.aviUploaded && res.hdrInfoUploaded &&
		       !hw.sawHazard && !hw.sawDisallowed,
		       "TMDS 4K60 -> HPO FRL + DSC 1.2a 4K160 HDR10 succeeds cleanly with allowlist");
		expect(((hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & DCN41_OTG_OUT_MUX_MASK) >>
		        DCN41_OTG_OUT_MUX_SHIFT) == DCN41_OTG_OUT_MUX_HPO,
		       "4K160 DSC routes OTG_OUT_MUX to HPO (2)");
		expect((hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT] & DCN41_HDMI_TB_PF_DSC_MODE_MASK) != 0u &&
		       hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK] != 0u,
		       "HPO Tri-Byte encoder programs DSC_MODE and HC_ACTIVE_BLANK");

		// Extract all 6 CVTEM EMP packets from VPG4 slots 4..9 and verify bit-exact PPS reconstruction!
		uint8_t capturedCvtem[kCvtemPacketCount][kCvtemPacketBytes] {};
		for (uint32_t i = 0u; i < kCvtemPacketCount; ++i) {
			hw.extract_vpg4_slot(kCvtemVpg4BaseSlot + i, capturedCvtem[i]);
		}
		uint8_t extractedPps[128] {};
		uint16_t extractedHcBytes = 0u;
		expect(res.cvtemNewCleared &&
		       capturedCvtem[0][4] == 0x06u && capturedCvtem[0][8] == 0x02u &&
		       unpack_and_verify_cvtem_emp(capturedCvtem, extractedPps, &extractedHcBytes) &&
		       extractedPps[0] == 0x12u && extractedHcBytes > 0u,
		       "VPG4 slots 4..9 carry CVTEM Data_Set_Tag=0x0002, DSC 1.2 PPS (0x12), exact HCActiveBytes, and cleared New=0");

		// Now switch cleanly back from HPO FRL+DSC 4K160 -> TMDS 4K60 SDR
		const HdmiPriorLink priorFrl {
			HdmiTransport::HdmiFrl, 1456000u, 10u, 0u, res.trainedFrlRate, true
		};
		hw.activeFramePeriodUs = 16667ULL;
		const auto plan60 = plan_hdmi_mode(t4k60, sinkDsc, scdcOk, 8u, false, true);
		AviInfoParams aviSdr {};
		const auto resBack = switch_hdmi_mode(hw.iface(), route, t4k60, plan60, priorFrl, aviSdr);
		expect(resBack.status == HdmiSwitchStatus::Ok && resBack.activeTransport == HdmiTransport::HdmiTmds &&
		       ((hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & DCN41_OTG_OUT_MUX_MASK) == 0u) &&
		       (hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_CONTROL] & DCN41_HDMI_TB_CTRL_EN_MASK) == 0u &&
		       !hw.sawHazard && !hw.sawDisallowed,
		       "HPO FRL+DSC -> TMDS 4K60 tears down HPO cleanly and restores OTG_OUT_MUX=0");

		// Failure rollback: OPTC underflow on FRL+DSC tears down HPO + DSCC and restores TMDS 4K60 atomically!
		FakeHdmiHw hwFail {};
		hwFail.init_active_route(route.otg, route.dig, route.link, t4k60);
		hwFail.activeFramePeriodUs = 6250ULL;
		hwFail.frlScript = { { 0x00u, 0x00u } };
		hwFail.forceUnderflow = true;
		const auto resFail = switch_hdmi_mode(hwFail.iface(), route, t4k160, plan160, prior4k60, avi, &hdrMeta);
		expect(resFail.status == HdmiSwitchStatus::Underflow && resFail.rolledBack &&
		       !resFail.dscConfigured && !resFail.cvtemUploaded &&
		       resFail.activeTransport == HdmiTransport::HdmiTmds &&
		       ((hwFail.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & DCN41_OTG_OUT_MUX_MASK) == 0u) &&
		       (hwFail.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_CONTROL] & DCN41_HDMI_TB_CTRL_EN_MASK) == 0u &&
		       !hwFail.sawHazard && !hwFail.sawDisallowed,
		       "FRL+DSC underflow rolls back HPO+DSCC atomically and restores TMDS with OTG_OUT_MUX=0");
	}
}

static void test_hpo_frl_dp_dto_training_and_rollback() {
	using namespace rdna4hdmi;
	const HdmiRoute route { 2u, 2u, 2u, 2u, 2u, 2u }; // secondary OTG2/DIG2/PHY2
	const auto t4k60  = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
	const HdmiPriorLink prior4k60 {
		HdmiTransport::HdmiTmds, 594000u, 8u,
		static_cast<uint8_t>(kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
		FrlRate::None, true
	};
	const auto caps21 = make_hdmi21_caps(6u, 600000u);
	const auto scdcOk = make_scdc_ok();
	const auto plan120 = plan_hdmi_mode(t4k120, caps21, scdcOk, 8u, false, true);
	expect(plan120.status == HdmiPlanStatus::Ok && plan120.transport == HdmiTransport::HdmiFrl,
	       "4K120 8bpc selects HPO HDMI 2.1 FRL");

	// 1. 4K120 FRL uses DCCG DP_DTO + DTBCLK_P (ZERO DMUB SetPixelClock calls), disables prior TMDS
	//    transmitter first, survives >64ms LTS:3 sink poll, uses action=4 for FFE & action=3 for LTS:P.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		const uint32_t seg1 = FakeHdmiHw::segBase(1u);
		const uint32_t priDivBits = 2u << (1u + 0u * 5u); // sibling OTG0 DP_DTO int=2
		hw.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv] = priDivBits;
		hw.regs[seg1 + rdna4hdmiauto::kSeg1DtbclkPCntl]  = 0x6u; // sibling OTG0 DTBCLK_P on
		hw.activeFramePeriodUs = 8333ULL;
		hw.fltUpdateDelayPolls = 20u; // 100 ms per step at 5 ms/poll (> old 64 ms cap)
		hw.frlScript = {
			{ 0x55u, 0x55u }, // LTP5
			{ 0xEEu, 0xEEu }, // FFE change -> must invoke action=4 (not action=1)
			{ 0x00u, 0x00u }, // PASS -> must invoke action=3 (LTS:P stop training)
		};
		AviInfoParams avi {};
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k120, plan120, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack &&
		       res.activeTransport == HdmiTransport::HdmiFrl,
		       "4K120 FRL succeeds with 100ms LTS:3 poll, FFE change, and LTS:P gap exit");

		bool sawPclkDmub = false;
		bool sawTmdsDisable = false;
		for (const auto &cmd : hw.dmubCmds) {
			if (cmd[0] == rdna4dpms::kDmubHdrPclk) sawPclkDmub = true;
			if (cmd[0] == rdna4dpms::kDmubHdrXmit &&
			    ((cmd[1] >> 8) & 0xFFu) == rdna4dpms::kAtomXmitDisable &&
			    ((cmd[1] >> 16) & 0xFFu) == rdna4dpms::kDigModeHdmiTmds) {
				sawTmdsDisable = true;
			}
		}
		expect(!sawPclkDmub, "HPO FRL 4K120 never submits DMUB SetPixelClock (avoids COMBOPHY >600 MHz fault)");
		expect(sawTmdsDisable, "TMDS -> FRL transition disables prior DIO TMDS transmitter before FRL PHY");

		const uint32_t otg2DivShift = 1u + route.otg * 5u;
		const uint32_t pixRateDiv = hw.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv];
		expect(((pixRateDiv >> otg2DivShift) & 0x0Fu) == 1u &&
		       hw.regs[seg1 + rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u] == 720000000u &&
		       hw.regs[seg1 + rdna4modeset::kSeg1DpDto0Phase + route.otg * 4u] == 468000000u &&
		       (hw.regs[seg1 + rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u] & 0x1090u) == 0x1090u,
		       "4K120 FRL programs DCCG DP_DTO (1*720M + 468M = 1188 MHz) and OTG_PIXEL_RATE_CNTL");
		expect((pixRateDiv & (0x0Fu << 1u)) == priDivBits &&
		       (hw.regs[seg1 + rdna4hdmiauto::kSeg1DtbclkPCntl] & 0x7u) == 0x6u &&
		       ((hw.regs[seg1 + rdna4hdmiauto::kSeg1DtbclkPCntl] >> (route.otg * 3u)) & 0x7u) == 0x4u,
		       "OTG2 FRL DP_DTO/DTBCLK_P routes OTG2 from DPREFCLK (src=0, en=1) while preserving OTG0");
		const uint32_t seg2 = FakeHdmiHw::segBase(2u);
		const uint32_t seg3 = FakeHdmiHw::segBase(3u);
		expect(!hw.charClkMuxedBeforePhyEnable &&
		       !hw.otgClkOnDuringDpDtoWrite &&
		       hw.regs[seg2 + DCN41_SEG2_HDMISTREAMCLK0_DTO_PARAM] == 0u &&
		       (hw.regs[seg3 + DCN41_SEG3_HPO_TOP_CLOCK_CONTROL] & 0x3333u) == 0x3333u,
		       "FRL entry defers HDMICHARCLK0/PHYD18CLK until after PHY enable, gates OTG/OPTC clocks across DP_DTO switch, bypasses HDMISTREAMCLK0 DTO, and ungates HPO_SOCCLK");

		bool sawAct2 = false, sawAct3 = false, sawAct4 = false;
		uint32_t act1Count = 0u;
		for (uint8_t a : hw.phyActions) {
			if (a == 1u) ++act1Count;
			if (a == 2u) sawAct2 = true;
			if (a == 3u) sawAct3 = true;
			if (a == 4u) sawAct4 = true;
		}
		expect(act1Count == 1u && sawAct2 && sawAct4 && sawAct3 && hw.lastPhyAction == 3u,
		       "FRL training invokes action=1 once, action=2 (LTP), action=4 (FFE-only), and action=3 (LTS:P stop)");
	}

	// 2. Rollback on FRL training failure restores OTG2 DP_DTO / DTBCLK_P / TMDS PHY without touching OTG0.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		const uint32_t seg1 = FakeHdmiHw::segBase(1u);
		const uint32_t seg2 = FakeHdmiHw::segBase(2u);
		const uint32_t priDivBits = 2u << (1u + 0u * 5u);
		hw.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv] = priDivBits;
		hw.regs[seg1 + rdna4hdmiauto::kSeg1DtbclkPCntl]  = 0x6u;
		hw.regs[seg1 + rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u] = 0u;
		hw.regs[seg1 + rdna4modeset::kSeg1DpDto0Phase + route.otg * 4u]     = 0u;
		hw.regs[seg1 + rdna4modeset::kSeg1DpDto0Modulo + route.otg * 4u]    = 0u;
		hw.frlScript = { { 0xFFu, 0xFFu } }; // Force RateDropBelowMin
		AviInfoParams avi {};
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k120, plan120, prior4k60, avi);
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && res.rolledBack &&
		       !hw.phyDisableAfterClocksOff &&
		       res.activeTransport == HdmiTransport::HdmiTmds &&
		       hw.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv] == priDivBits &&
		       hw.regs[seg1 + rdna4hdmiauto::kSeg1DtbclkPCntl] == 0x6u &&
		       hw.regs[seg1 + rdna4modeset::kSeg1Otg0PixRateCntl + route.otg * 4u] == 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & (1u | (1u << 16))) == (1u | (1u << 16)),
		       "FRL training failure cleanly restores OTG2 DP_DTO/DTBCLK_P/TMDS PHY and active OTG2 while preserving OTG0");
	}

	// 3. Rollback enforces DIG_FE_CNTL.SOURCE_SELECT == route.otg and DIG_STREAM_MAP == route.link
	//    even if pre-snapshot registers were corrupted to OTG0 (0x100) before the failed switch.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		const uint32_t seg2 = FakeHdmiHw::segBase(2u);
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		hw.regs[seg2 + rdna4modeset::kSeg2Dig0FeCntl + db] = 0x00000100u; // Corrupted to OTG0
		hw.regs[seg2 + rdna4modeset::kSeg2Dig0StreamMap + route.dig] = 0u; // Corrupted to link 0
		hw.frlScript = { { 0xFFu, 0xFFu } }; // Force FRL rollback
		AviInfoParams avi {};
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k120, plan120, prior4k60, avi);
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && res.rolledBack &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0FeCntl + db] & 7u) == route.otg &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0FeCntl + db] & ~7u) == 0x00000100u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Dig0StreamMap + route.dig] & 7u) == route.link,
		       "HDMI rollback heals drifted DIG_FE_CNTL.SOURCE_SELECT back to route.otg and DIG_STREAM_MAP to route.link");
	}

	// 4. Pre-PHY SCDC FLT_READY failure never invokes frlPhyOp(0) on an already-off PHY
	//    and cleanly restores OTG/OPTC clocks and prior TMDS output.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.fltReady = false;
		AviInfoParams avi {};
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k120, plan120, prior4k60, avi);
		const uint32_t seg2 = FakeHdmiHw::segBase(2u);
		const uint32_t ob = route.otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = route.otg * rdna4modeset::kSeg2OdmStride;
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && res.rolledBack &&
		       res.frlTrainStatus == FrlTrainStatus::FltReadyTimeout &&
		       hw.phyActions.empty() &&
		       !hw.charClkMuxedBeforePhyEnable &&
		       !hw.otgClkOnDuringDpDtoWrite &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + odmB] & 4u) != 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + ob] & (1u << 8)) != 0u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + ob] & (1u | (1u << 16))) == (1u | (1u << 16)),
		       "Pre-PHY FLT_READY timeout skips frlPhyOp(0) and cleanly restores TMDS + OTG/OPTC clocks");
	}

	// 5. Back-to-back FRL -> FRL switch (4K144 4x12G -> 4K160 4x12G) cleanly disables prior FRL
	//    (action=0 + settle) before retraining, and FRL rollback exits training (action=3).
	{
		const auto t4k144 = make_timing(3840u, 2160u, 160u, 108u, 1306207000ULL);
		const auto t4k160 = make_timing(3840u, 2160u, 160u, 115u, 1462630000ULL);
		const HdmiPriorLink prior144Frl {
			HdmiTransport::HdmiFrl, 1306207u, 10u, 0u, FrlRate::R4x12, true
		};
		const auto plan160 = plan_hdmi_mode(t4k160, caps21, scdcOk, 8u, false, true);
		expect(plan160.status == HdmiPlanStatus::Ok && plan160.transport == HdmiTransport::HdmiFrl,
		       "4K160 8bpc plans uncompressed 4x12G FRL");

		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k144);
		hw.activeFramePeriodUs = 6250ULL;
		hw.frlScript = {
			{ 0x65u, 0x87u },
			{ 0x00u, 0x00u },
		};
		AviInfoParams avi {};
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k160, plan160, prior144Frl, avi);
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack &&
		       res.activeTransport == HdmiTransport::HdmiFrl &&
		       !hw.phyActions.empty() && hw.phyActions.front() == 0u &&
		       hw.lastPhyAction == 3u,
		       "FRL -> FRL cleanly disables prior FRL PHY (action=0) before retraining to LTS:P (action=3)");

		FakeHdmiHw hwRb {};
		hwRb.init_active_route(route.otg, route.dig, route.link, t4k144);
		hwRb.fltReady = false;
		const auto resRb = switch_hdmi_mode(hwRb.iface(), route, t4k160, plan160, prior144Frl, avi);
		expect(resRb.status == HdmiSwitchStatus::FrlTrainFailed && resRb.rolledBack &&
		       hwRb.lastPhyAction == 3u,
		       "FRL -> FRL rollback restores prior FRL PHY and exits training mode (action=3)");
	}
}

static void test_hpo_frl_dsc_teardown_dual_odm_and_boot_args() {
	using namespace rdna4hdmi;
	using namespace rdna4hdmifrl;

	// 1. Diagnostic boot-arg helpers: default=0, force-dsc=1 -> kHdmiDscForceAutoBpp, valid dsc-bpp -> exact, invalid -> fail closed.
	expect(hdmi_dsc_forced_bpp_override(false, 0u, false, 0u) == 0u,
	       "absent HDMI DSC diagnostic boot-args keep automatic mode (0)");
	expect(hdmi_dsc_forced_bpp_override(true, 1u, false, 0u) == kHdmiDscForceAutoBpp,
	       "garnet-hdmi-force-dsc=1 returns kHdmiDscForceAutoBpp sentinel");
	expect(hdmi_dsc_forced_bpp_override(true, 0u, false, 0u) == 0u,
	       "garnet-hdmi-force-dsc=0 keeps automatic mode");
	expect(hdmi_dsc_forced_bpp_override(false, 0u, true, 192u) == 192u,
	       "garnet-hdmi-dsc-bpp=192 (12.0 bpp) accepted");
	expect(hdmi_dsc_forced_bpp_override(true, 1u, true, 128u) == 128u,
	       "explicit valid garnet-hdmi-dsc-bpp takes precedence over force-dsc=1");
	expect(hdmi_dsc_forced_bpp_override(false, 0u, true, 999u) == 0u,
	       "invalid out-of-table garnet-hdmi-dsc-bpp fails closed to 0");

	// 2. Force-DSC on an uncompressed-capable 4K160 8bpc FRL6 sink forces DSC via quality ladder,
	//    and subsequent switch to uncompressed FRL clears BOTH OPTC_DSC_MODE and DSCC/DSCRM/DSCCLK!
	const HdmiRoute route { 0u, 0u, 0u, 0u, 0u, 0u };
	const auto t4k160 = make_timing(3840u, 2160u, 160u, 115u, 1456000000ULL);
	rdna4hdmiauto::HdmiSinkCaps sinkDsc = make_hdmi21_caps(6u, 600000u);
	sinkDsc.dsc12Supported = true;
	sinkDsc.dsc10bpc = true;
	sinkDsc.dsc12bpc = true;
	sinkDsc.dscMaxFrlRateCode = 6u;
	sinkDsc.dscMaxSlicesCode = 5u; // up to 8 slices @ 400 MHz/slice
	sinkDsc.dscTotalChunkKBytesValid = true;
	sinkDsc.dscTotalChunkKBytes = 30u; // 31 KiB
	const auto scdcOk = make_scdc_ok();

	const auto forcedPlan = plan_hdmi_mode(t4k160, sinkDsc, scdcOk, 8u, false, true, kHdmiDscForceAutoBpp);
	expect(forcedPlan.status == HdmiPlanStatus::Ok && forcedPlan.transport == HdmiTransport::HdmiFrl &&
	       forcedPlan.useDsc && forcedPlan.dscBppX16 >= 128u && forcedPlan.dscSlicesH == 4u,
	       "kHdmiDscForceAutoBpp forces FRL+DSC via quality ladder even when uncompressed fits");

	FakeHdmiHw hw {};
	hw.init_active_route(route.otg, route.dig, route.link, t4k160);
	hw.activeFramePeriodUs = 6250ULL;
	hw.frlScript = { { 0x00u, 0x00u } };
	const HdmiPriorLink priorTmds { HdmiTransport::HdmiTmds, 594000u, 8u, 0x03u, FrlRate::None, true };
	AviInfoParams avi {};
	const auto resDsc = switch_hdmi_mode(hw.iface(), route, t4k160, forcedPlan, priorTmds, avi);
	const uint32_t seg1 = dcn41_allow_expected_segs[1];
	const uint32_t seg2 = dcn41_allow_expected_segs[2];
	const uint32_t seg3 = dcn41_allow_expected_segs[3];
	expect(resDsc.status == HdmiSwitchStatus::Ok && resDsc.dscConfigured &&
	       (hw.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward] & 1u) == 1u &&
	       (hw.regs[seg1 + rdna4modeset::kSeg1DscClkDtoCtrl] & 1u) == 1u,
	       "forced FRL+DSC programs DSCRM0 forward and DSCCLK0 DTO");

	// Switch FRL+DSC -> uncompressed FRL (same timing): MUST tear down DSCRM0, DSC_TOP0, DSCCLK0 DTO, and OPTC_DSC_MODE.
	const auto uncompPlan = plan_hdmi_mode(t4k160, sinkDsc, scdcOk, 8u, false, true, 0u);
	expect(uncompPlan.status == HdmiPlanStatus::Ok && uncompPlan.transport == HdmiTransport::HdmiFrl &&
	       !uncompPlan.useDsc,
	       "4K160 8bpc without force-DSC plans uncompressed FRL");
	const HdmiPriorLink priorFrlDsc { HdmiTransport::HdmiFrl, 1456000u, 8u, 0u, resDsc.trainedFrlRate, true };
	hw.frlStepCursor = 0u;
	hw.frlScript = { { 0x00u, 0x00u } };
	const auto resUncomp = switch_hdmi_mode(hw.iface(), route, t4k160, uncompPlan, priorFrlDsc, avi);
	expect(resUncomp.status == HdmiSwitchStatus::Ok && !resUncomp.dscConfigured &&
	       (hw.regs[seg2 + rdna4modeset::kSeg2OptcDataFmt] & (3u << 4)) == 0u &&
	       hw.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward] == 0u &&
	       (hw.regs[seg2 + rdna4modeset::kSeg2DscTop0Ctrl] & 1u) == 0u &&
	       (hw.regs[seg1 + rdna4modeset::kSeg1DscClkDtoCtrl] & 1u) == 0u,
	       "FRL+DSC -> FRL uncompressed tears down DSCRM, DSC_TOP, DSCCLK DTO, and OPTC_DSC_MODE");

	// 3. Dynamic Dual-DSC / 2:1 ODM (>4 slices, e.g. 4K240 10bpc HDR10 on 8-slice FRL6 sink):
	//    Zero monitor hardcoding; programs DSC0 + partner DSC1 with per-engine picWidth/2 (1920),
	//    full 3840 in CVTEM EMP PPS, HDMI_TB_ENC_PIXEL_FORMAT.DSC_MODE=1 (444), FIFO COMP_FMT=0,
	//    OTG_V_SYNC_A_CNTL.OTG_V_SYNC_MODE=1, CVTEM line=2/EMP=0 (0x00020002), and 2-segment OPTC.
	const auto t4k240 = make_timing(3840u, 2160u, 160u, 160u, 2227200000ULL);
	rdna4hdmiauto::HdmiSinkCaps sink8sl = sinkDsc;
	sink8sl.dscMaxSlicesCode = 4u; // up to 8 slices @ 340 MHz/slice -> 4K240 (2227 MHz) requires 8 slices!
	const auto planSingleDeny = plan_hdmi_mode(t4k240, sink8sl, scdcOk, 10u, true, true, 0u, /*allowDualDsc=*/false);
	expect(planSingleDeny.status != HdmiPlanStatus::Ok,
	       "8-slice 4K240 fails closed when allowDualDsc=false");
	const auto planDual = plan_hdmi_mode(t4k240, sink8sl, scdcOk, 10u, true, true, 0u, /*allowDualDsc=*/true);
	expect(planDual.status == HdmiPlanStatus::Ok && planDual.useDsc && planDual.dscDualEngine &&
	       planDual.dscSlicesH == 8u,
	       "8-slice 4K240 10bpc HDR10 plans Dual-DSC (8 slices, 2:1 ODM) when allowDualDsc=true");

	FakeHdmiHw hwDual {};
	hwDual.init_active_route(route.otg, route.dig, route.link, t4k160);
	hwDual.activeFramePeriodUs = 4167ULL; // 240 Hz
	hwDual.frlScript = { { 0x00u, 0x00u } };
	AviInfoParams aviHdr {};
	aviHdr.colorimetry = HdmiColorimetry::Bt2020Rgb;
	const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta();
	const auto resDual = switch_hdmi_mode(hwDual.iface(), route, t4k240, planDual, priorTmds, aviHdr, &hdrMeta);
	expect(resDual.status == HdmiSwitchStatus::Ok && !resDual.rolledBack &&
	       resDual.dscConfigured && resDual.odmCombined && resDual.cvtemUploaded && resDual.cvtemNewCleared &&
	       !hwDual.sawHazard && !hwDual.sawDisallowed,
	       "Dual-DSC 2:1 ODM 8-slice FRL6+DSC modeset succeeds cleanly within allowlist");
	const uint32_t dsc0Pps2 = hwDual.regs[seg2 + rdna4modeset::kSeg2Dscc0Pps0 + 2u];
	const uint32_t dsc1Pps2 = hwDual.regs[seg2 + rdna4modeset::kSeg2Dscc0Pps0 + rdna4modeset::kSeg2DscStride + 2u];
	// Wire CVTEM EMP Packet 0 (VPG4 slot 4): header[0..3]=dw0, PB0..PB6 (7 EMP header bytes), PPS starts at byte 11.
	// PPS[8..9] (pic_width big-endian) lives at packet bytes 19..20 (dw4 byte 3 = 0x0F, dw5 byte 0 = 0x00 -> 3840).
	const uint32_t empWirePicW =
	    (((hwDual.vpg4Slots[4][4] >> 24u) & 0xFFu) << 8u) | (hwDual.vpg4Slots[4][5] & 0xFFu);
	expect((hwDual.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT] & DCN41_HDMI_TB_PF_DSC_MODE_MASK) ==
	       (1u << DCN41_HDMI_TB_PF_DSC_MODE_SHIFT) &&
	       (hwDual.regs[seg3 + DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0] &
	        (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK)) ==
	           DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK &&
	       (hwDual.regs[seg2 + rdna4modeset::kSeg2Otg0VSyncACntl] & (1u << 8u)) != 0u &&
	       hwDual.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 2u] == 0x00020002u &&
	       hwDual.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 3u] == 0x00020002u &&
	       hwDual.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 4u] == 0x00020002u &&
	       (dsc0Pps2 & 0xFFFFu) == 1920u && (dsc1Pps2 & 0xFFFFu) == 1920u && empWirePicW == 3840u &&
	       (hwDual.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel] & 3u) == rdna4modeset::kOptcNumSeg2 &&
	       (hwDual.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward + 0u] & 1u) == 1u &&
	       (hwDual.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward + 1u] & 1u) == 1u,
	       "Dual-DSC 2:1 ODM sets DSC_MODE=1, FIFO COMP_FMT=0, OTG_V_SYNC_MODE=1, CVTEM line=2/EMP=0, DSC0/1 PPS2=1920, wire PPS=3840");

	// Switch Dual-DSC 2:1 ODM -> 1:1 uncompressed FRL: tears down BOTH DSC0 & DSC1, clears OTG_V_SYNC_MODE, and restores 1-segment OPTC.
	const HdmiPriorLink priorDual { HdmiTransport::HdmiFrl, 2227200u, 10u, 0u, resDual.trainedFrlRate, true };
	hwDual.activeFramePeriodUs = 6250ULL;
	hwDual.frlStepCursor = 0u;
	hwDual.frlScript = { { 0x00u, 0x00u } };
	const auto resExitDual = switch_hdmi_mode(hwDual.iface(), route, t4k160, uncompPlan, priorDual, avi);
	expect(resExitDual.status == HdmiSwitchStatus::Ok && !resExitDual.odmCombined && !resExitDual.dscConfigured &&
	       (hwDual.regs[seg2 + rdna4modeset::kSeg2Otg0VSyncACntl] & (1u << 8u)) == 0u &&
	       (hwDual.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel] & 3u) == rdna4modeset::kOptcNumSeg1 &&
	       hwDual.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward + 0u] == 0u &&
	       hwDual.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward + 1u] == 0u,
	       "Dual-DSC 2:1 ODM -> 1:1 uncompressed FRL disables DSC0/1, clears OTG_V_SYNC_MODE, and restores 1-segment OPTC");

	// 4. Early-boot transient SCDC NACK burst (up to 800 ms, e.g. 80 x 10ms) on stage=flt-ready off=0x40
	//    must recover cleanly on Attempt 1 without rolling back the FRL modeset.
	{
		FakeHdmiHw hwNack {};
		hwNack.init_active_route(route.otg, route.dig, route.link, t4k160);
		hwNack.activeFramePeriodUs = 6250ULL;
		hwNack.frlScript = { { 0x00u, 0x00u } };
		hwNack.failScdcReadOff = kScdcStatusFlags0;
		hwNack.failScdcReadCount = 80u;
		const auto resNack = switch_hdmi_mode(hwNack.iface(), route, t4k160, uncompPlan, priorTmds, avi);
		expect(resNack.status == HdmiSwitchStatus::Ok && !resNack.rolledBack &&
		       resNack.frlTrainStatus == FrlTrainStatus::Ok && hwNack.failScdcReadCount == 0u,
		       "80x (800ms) transient SCDC NACKs on stage=flt-ready off=0x40 recover cleanly on Attempt 1");
	}

	// 5. Detached secondary HDMI 2:1 ODM Dual-DSC over FRL -> FRL (4x6G 60Hz -> 4x8G 160Hz,
	//    OTG2 + partner PIPE3): gates OTG2/OPTC2 clocks across DP_DTO2 reprogram, programs DSC2+DSC3,
	//    2-seg OPTC (2,3), OPTC2_MEMORY_CONFIG=0x50 (2 bits/OPP), OPTC2_WIDTH_CONTROL=1920|(480<<16),
	//    OTG_H_TIMING_CNTL=1, and keeps detached partner HUBP3 untouched (never unblanked at MC=0).
	{
		const HdmiRoute secRoute { 2u, 2u, 2u, 2u, 2u, 2u };
		const HdmiPriorLink priorFrl60 { HdmiTransport::HdmiFrl, 594000u, 10u, 0u, FrlRate::R4x6, true };
		auto planSecDual = plan_hdmi_mode(t4k160, sink8sl, scdcOk, 10u, true, true, 0u, /*allowDualDsc=*/true);
		expect(planSecDual.status == HdmiPlanStatus::Ok && planSecDual.useDsc &&
		       planSecDual.dscDualEngine && planSecDual.dscSlicesH == 8u,
		       "4K160 10bpc HDR10 on 340 MHz/slice 8-slice sink plans 8-slice 2:1 ODM Dual-DSC");

		rdna4modeset::ModeGeometry secGeom {};
		secGeom.enableResize = false;
		secGeom.allowOdmCombine = true;
		secGeom.partnerPipe = 3u;
		planSecDual.geom = &secGeom;
		planSecDual.detachedPlane = true;

		FakeHdmiHw hwSec {};
		hwSec.init_active_route(secRoute.otg, secRoute.dig, secRoute.link, t4k160);
		// Ensure OTG0 is active (primary, DPDTO0_INT=1) and OTG3 is free (partner).
		hwSec.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv] = (1u << 1u);
		hwSec.regs[seg2 + rdna4modeset::kSeg2Otg0Control + 0u * rdna4modeset::kSeg2OtgStride] = 0x10001u;
		hwSec.regs[seg2 + rdna4modeset::kSeg2Otg0Control + 3u * rdna4modeset::kSeg2OtgStride] = 0u;
		const uint32_t hubp3CntlReg = seg2 + 0x05f4u + 3u * rdna4det::kSeg2HubpStride;
		hwSec.regs[hubp3CntlReg] = 0x1u; // blanked sentinel
		hwSec.activeFramePeriodUs = 6250ULL;
		hwSec.frlScript = { { 0x00u, 0x00u } };

		const auto resSecDual = switch_hdmi_mode(hwSec.iface(), secRoute, t4k160, planSecDual,
		                                         priorFrl60, aviHdr, &hdrMeta);
		const uint32_t odm2 = 2u * rdna4modeset::kSeg2OdmStride;
		const uint32_t otg2 = 2u * rdna4modeset::kSeg2OtgStride;
		const uint32_t src2 = hwSec.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel + odm2];
		const uint32_t mem2 = hwSec.regs[seg2 + rdna4modeset::kSeg2OptcMemCfg + odm2];
		const uint32_t wid2 = hwSec.regs[seg2 + rdna4modeset::kSeg2OptcWidthCtrl + odm2];
		const uint32_t dtoDivSec = hwSec.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv];
		bool sawOtg2ClkGateOff = false;
		bool sawDto2Disable = false;
		for (const auto &w : hwSec.mmioTrace) {
			if (!w.isWrite) continue;
			if (w.segIdx == 2u && w.off == rdna4modeset::kSeg2Otg0ClkCtrl + otg2 && (w.val & 3u) == 0u) {
				sawOtg2ClkGateOff = true;
			}
			if (w.segIdx == 1u && w.off == rdna4modeset::kSeg1Otg0PixRateCntl + 2u * 4u && (w.val & 0x10u) == 0u) {
				sawDto2Disable = true;
			}
		}
		const uint32_t dsc2Pps2 = hwSec.regs[seg2 + rdna4modeset::kSeg2Dscc0Pps0 + 2u * rdna4modeset::kSeg2DscStride + 2u];
		const uint32_t dsc3Pps2 = hwSec.regs[seg2 + rdna4modeset::kSeg2Dscc0Pps0 + 3u * rdna4modeset::kSeg2DscStride + 2u];
		expect(resSecDual.status == HdmiSwitchStatus::Ok && !resSecDual.rolledBack &&
		       resSecDual.dscConfigured && resSecDual.odmCombined && resSecDual.partnerPipe == 3u &&
		       !hwSec.otgClkOnDuringDpDtoWrite && sawOtg2ClkGateOff && sawDto2Disable &&
		       (src2 & 3u) == rdna4modeset::kOptcNumSeg2 &&
		       ((src2 >> 16u) & 0xFu) == 2u && ((src2 >> 20u) & 0xFu) == 3u &&
		       mem2 == 0x50u && wid2 == ((1920u) | (480u << 16u)) &&
		       (dsc2Pps2 & 0xFFFFu) == 1920u && (dsc3Pps2 & 0xFFFFu) == 1920u &&
		       (hwSec.regs[seg2 + rdna4modeset::kSeg2Otg0VSyncACntl + otg2] & (1u << 8u)) != 0u &&
		       (hwSec.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT] & DCN41_HDMI_TB_PF_DSC_MODE_MASK) ==
		           (1u << DCN41_HDMI_TB_PF_DSC_MODE_SHIFT) &&
		       (hwSec.regs[seg3 + DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0] &
		        (DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK | DCN41_HDMI_SE_FIFO_COMP_FMT_MASK)) ==
		           DCN41_HDMI_SE_FIFO_ENC_TYPE_MASK &&
		       hwSec.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + 2u] == 0x00020002u &&
		       hwSec.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otg2] == 1u &&
		       hwSec.regs[seg1 + rdna4modeset::seg1DscClkDtoParam(2u)] == ((1u << 16u) | 1u) &&
		       hwSec.regs[seg1 + rdna4modeset::kSeg1DscClk3DtoParam] == ((1u << 16u) | 1u) &&
		       (hwSec.regs[seg1 + rdna4modeset::kSeg1DscClkDtoCtrl] & 0xCu) == 0xCu &&
		       ((dtoDivSec >> 1u) & 0xFu) == 1u && ((dtoDivSec >> 11u) & 0xFu) == 2u &&
		       (hwSec.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward + 2u] & 1u) == 1u &&
		       (hwSec.regs[seg2 + rdna4modeset::kSeg2Dscrm0Forward + 3u] & 1u) == 1u &&
		       (hwSec.regs[hubp3CntlReg] & 1u) == 1u,
		       "detached secondary FRL->FRL 2:1 ODM Dual-DSC sets DSC2/3 PPS2=1920, V_SYNC_MODE=1, DSC_MODE=1, COMP_FMT=0, CVTEM line=2/EMP=0, MEM=0x50, WID=1920|(480<<16), DSCCLK3=0x0045");

		// Live HPO FRL HDR10 toggle via sync_hdmi_hdr10_signaling must target HPO VPG4 with
		// frame-synchronized updates (not IMMED) and preserve all 6 CVTEM EMP slots (4..9).
		rdna4modeset::Hw msHw {};
		msHw.cookie = &hwSec;
		msHw.rdSeg = hwSec.iface().rdSeg;
		msHw.wrSeg = hwSec.iface().wrSeg;
		msHw.delayUs = hwSec.iface().delayUs;
		msHw.nowUs = hwSec.iface().nowUs;
		const uint32_t vpgFrameReg = seg3 + DCN41_SEG3_VPG4_GSP_FRAME_UPDATE_CTRL;
		const uint32_t vpgImmedReg = seg3 + DCN41_SEG3_VPG4_GSP_IMMED_UPDATE_CTRL;
		const uint32_t genCtrl0Reg = seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0;
		const uint32_t genCtrl1Reg = seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1;
		hwSec.regs[vpgFrameReg] = 0u;
		hwSec.regs[vpgImmedReg] = 0u;
		const bool hdrEnterOk = sync_hdmi_hdr10_signaling(msHw, secRoute.otg, secRoute.dig, true, hdrMeta);
		const uint32_t ctrl0Enter = hwSec.regs[genCtrl0Reg];
		const uint32_t ctrl1Enter = hwSec.regs[genCtrl1Reg];
		const uint32_t frameEnter = hwSec.regs[vpgFrameReg];
		const uint32_t immedEnter = hwSec.regs[vpgImmedReg];

		hwSec.regs[vpgFrameReg] = 0u;
		hwSec.regs[vpgImmedReg] = 0u;
		const bool hdrExitOk = sync_hdmi_hdr10_signaling(msHw, secRoute.otg, secRoute.dig, false, hdrMeta);
		const uint32_t ctrl0Exit = hwSec.regs[genCtrl0Reg];
		const uint32_t ctrl1Exit = hwSec.regs[genCtrl1Reg];
		const uint32_t frameExit = hwSec.regs[vpgFrameReg];
		const uint32_t immedExit = hwSec.regs[vpgImmedReg];

		expect(hdrEnterOk && hdrExitOk &&
		       frameEnter == (1u << kVpgSlotHdrSmd) && immedEnter == 0u &&
		       ctrl0Enter == 0x33333003u && ctrl1Enter == 0x00000033u &&
		       frameExit == (1u << kVpgSlotHdrSmd) && immedExit == 0u &&
		       ctrl0Exit == 0x33330003u && ctrl1Exit == 0x00000033u,
		       "sync_hdmi_hdr10_signaling uses frame-sync VPG4 updates on live HPO FRL and preserves CVTEM slots 4..9");

		// Frozen OTG frame counter (RateMismatch df==0) captures pre-rollback diagnostics cleanly
		// and DSC3 rollback clears DSCCLK3 (0x0045) without wiping sibling OTG0 DPDTO0_INT in 0x006f.
		FakeHdmiHw hwFrozen {};
		hwFrozen.init_active_route(secRoute.otg, secRoute.dig, secRoute.link, t4k160);
		hwFrozen.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv] = (1u << 1u);
		hwFrozen.regs[seg2 + rdna4modeset::kSeg2Otg0Control + 0u * rdna4modeset::kSeg2OtgStride] = 0x10001u;
		hwFrozen.regs[seg2 + rdna4modeset::kSeg2Otg0Control + 3u * rdna4modeset::kSeg2OtgStride] = 0u;
		hwFrozen.activeFramePeriodUs = 0ULL; // freeze OTG_STATUS_FRAME
		hwFrozen.frlScript = { { 0x00u, 0x00u } };
		const auto resFrozen = switch_hdmi_mode(hwFrozen.iface(), secRoute, t4k160, planSecDual,
		                                        priorFrl60, aviHdr, &hdrMeta);
		expect(resFrozen.status == HdmiSwitchStatus::RateMismatch && resFrozen.rolledBack &&
		       resFrozen.rateDiagF0 == resFrozen.rateDiagF1 && resFrozen.rateDiagDtUs > 0u &&
		       (resFrozen.rateDiagOtgCtrl & 1u) != 0u && resFrozen.rateDiagOtgClk != 0u &&
		       ((resFrozen.rateDiagDtoDiv >> 1u) & 0xFu) == 1u &&
		       ((resFrozen.rateDiagDtoDiv >> 11u) & 0xFu) == 2u &&
		       hwFrozen.regs[seg1 + rdna4modeset::kSeg1DscClk3DtoParam] == 0u &&
		       ((hwFrozen.regs[seg1 + rdna4modeset::kSeg1OtgPixRateDiv] >> 1u) & 0xFu) == 1u,
		       "RateMismatch captures pre-rollback OTG/DTO diagnostics and DSC3 rollback preserves OTG0 DPDTO0_INT in OTG_PIXEL_RATE_DIV");
	}
}

void test_avi_itc_and_hf_vsif_allm() {
	using namespace rdna4hdmi;

	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t4k160 = make_timing(3840u, 2160u, 80u, 172u, 1462630000ULL);
	const auto scdc = make_scdc_ok();

	// 1. Planner gating for enableAllm (sink HF-VSDB ALLM=1 + HDMI + allowAllm policy).
	{
		auto capsAllm = make_hdmi21_caps(6u);
		capsAllm.allmSupported = true;
		capsAllm.dsc12Supported = true;
		capsAllm.dsc10bpc = true;
		capsAllm.dscMaxSlicesCode = 5u;
		capsAllm.dscMaxFrlRateCode = 6u;
		capsAllm.dscTotalChunkKBytesValid = true;
		capsAllm.dscTotalChunkKBytes = 30u;

		const auto pOn = plan_hdmi_mode(t4k60, capsAllm, scdc, 8u, false, true, 0u, false, 0u, true);
		expect(pOn.status == HdmiPlanStatus::Ok && pOn.enableAllm,
		       "plan_hdmi_mode enables ALLM when HDMI sink advertises ALLM=1 and allowAllm=true");

		const auto pKill = plan_hdmi_mode(t4k60, capsAllm, scdc, 8u, false, true, 0u, false, 0u, false);
		expect(pKill.status == HdmiPlanStatus::Ok && !pKill.enableAllm,
		       "plan_hdmi_mode respects allowAllm=false kill-switch");

		auto capsNoAllm = capsAllm;
		capsNoAllm.allmSupported = false;
		const auto pUnsup = plan_hdmi_mode(t4k60, capsNoAllm, scdc, 8u, false, true, 0u, false, 0u, true);
		expect(pUnsup.status == HdmiPlanStatus::Ok && !pUnsup.enableAllm,
		       "plan_hdmi_mode keeps ALLM off when sink HF-VSDB lacks ALLM");

		auto capsDvi = make_hdmi21_caps(0u, 165000u);
		capsDvi.isHdmi = false;
		capsDvi.hasHfVsdb = false;
		capsDvi.scdcPresent = false;
		capsDvi.allmSupported = true;
		const auto t1080p60 = make_timing(1920u, 1080u, 280u, 45u, 148500000ULL);
		const auto pDvi = plan_hdmi_mode(t1080p60, capsDvi, scdc, 8u, false, false, 0u, false, 0u, true);
		expect(pDvi.status == HdmiPlanStatus::Ok && !pDvi.enableAllm,
		       "plan_hdmi_mode never enables ALLM on DVI sinks");

		// SDR fallback and FRL fallback preserve allowAllm gating.
		const auto pSdrFb = plan_hdmi_mode_with_sdr_fallback(t4k60, capsAllm, scdc, 10u, false, false, 0u, false, 0u, true);
		expect(pSdrFb.status == HdmiPlanStatus::Ok && pSdrFb.bpc == 8u && pSdrFb.enableAllm,
		       "plan_hdmi_mode_with_sdr_fallback preserves enableAllm=true");
		const auto pSdrFbOff = plan_hdmi_mode_with_sdr_fallback(t4k60, capsAllm, scdc, 10u, false, false, 0u, false, 0u, false);
		expect(pSdrFbOff.status == HdmiPlanStatus::Ok && pSdrFbOff.bpc == 8u && !pSdrFbOff.enableAllm,
		       "plan_hdmi_mode_with_sdr_fallback preserves allowAllm=false");

		// Uncompressed HPO FRL enables ALLM, while compressed FRL DSC suppresses HF-VSIF ALLM
		// (even with allowAllm=true) to prevent sink DSC decoder slice corruption.
		const auto pFrlUncomp = plan_hdmi_mode(t4k60, capsAllm, scdc, 10u, true, true, 0u, false, 0u, true);
		expect(pFrlUncomp.status == HdmiPlanStatus::Ok &&
		       pFrlUncomp.transport == HdmiTransport::HdmiFrl &&
		       !pFrlUncomp.useDsc && pFrlUncomp.enableAllm,
		       "plan_hdmi_mode enables ALLM on uncompressed HPO FRL");
		const auto pFrlDsc = plan_hdmi_mode(t4k160, capsAllm, scdc, 10u, true, true, 0u, true, 1200000u, true);
		expect(pFrlDsc.status == HdmiPlanStatus::Ok &&
		       pFrlDsc.transport == HdmiTransport::HdmiFrl &&
		       pFrlDsc.useDsc && !pFrlDsc.enableAllm,
		       "plan_hdmi_mode disables HF-VSIF ALLM on compressed HPO FRL DSC");
		const auto pFrlExplicitDsc = plan_hdmi_mode(t4k60, capsAllm, scdc, 10u, false, true, 12u * 16u, false, 0u, true);
		expect(pFrlExplicitDsc.status == HdmiPlanStatus::Ok &&
		       pFrlExplicitDsc.useDsc && !pFrlExplicitDsc.enableAllm,
		       "plan_hdmi_mode disables HF-VSIF ALLM when explicit DSC BPP is requested");
	}

	// 2. DIO TMDS uploads HF-VSIF in VPG slot 1 + AVI ITC=1 in slot 0, and disables slot 1 when ALLM=false.
	{
		auto capsTmds = make_hdmi21_caps(0u, 600000u);
		capsTmds.allmSupported = true;
		const auto planOn = plan_hdmi_mode(t4k60, capsTmds, scdc, 8u, false, false, 0u, false, 0u, true);
		const auto planOff = plan_hdmi_mode(t4k60, capsTmds, scdc, 8u, false, false, 0u, false, 0u, false);
		expect(planOn.status == HdmiPlanStatus::Ok && planOn.transport == HdmiTransport::HdmiTmds && planOn.enableAllm,
		       "TMDS 4K60 plan enables ALLM");

		FakeHdmiHw hw {};
		const HdmiRoute route { 2u, 2u, 2u, 2u, 2u, 2u };
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		HdmiPriorLink prior {};
		prior.transport = HdmiTransport::HdmiTmds;
		prior.pixelClockKhz = 594000u;
		prior.bpc = 8u;
		prior.scdcPresent = true;
		prior.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
		AviInfoParams avi {};
		avi.quantRange = HdmiQuantRange::Full;

		const auto resOn = switch_hdmi_mode(hw.iface(), route, t4k60, planOn, prior, avi);
		const uint32_t seg2 = FakeHdmiHw::segBase(2u);
		const uint32_t db = route.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t gen0On = hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db];
		const uint32_t gen1On = hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl1 + db];
		uint8_t aviBytes[36] {};
		uint8_t hfBytes[36] {};
		hw.extract_vpg_slot(kVpgSlotAvi, aviBytes);
		hw.extract_vpg_slot(kVpgSlotHfVsif, hfBytes);
		expect(resOn.status == HdmiSwitchStatus::Ok && resOn.aviUploaded && resOn.hfVsifUploaded &&
		       (gen0On & (kHdmiGen0SendBit | kHdmiGen0ContBit | kHdmiGen1SendBit | kHdmiGen1ContBit)) ==
		           (kHdmiGen0SendBit | kHdmiGen0ContBit | kHdmiGen1SendBit | kHdmiGen1ContBit) &&
		       gen1On == ((3u << 16) | 2u) &&
		       (aviBytes[4u + 3u] & 0x80u) != 0u &&
		       hfBytes[0] == 0x81u && hfBytes[4u + 5u] == 0x02u && verify_cta_infoframe_checksum(hfBytes),
		       "DIO TMDS modeset uploads AVI ITC=1 (slot 0 line 2) and HF-VSIF ALLM=1 (slot 1 line 3)");

		const auto resOff = switch_hdmi_mode(hw.iface(), route, t4k60, planOff, prior, avi);
		const uint32_t gen0Off = hw.regs[seg2 + kSeg2Dig0HdmiGenPktCtrl0 + db];
		expect(resOff.status == HdmiSwitchStatus::Ok && !resOff.hfVsifUploaded &&
		       (gen0Off & (kHdmiGen1SendBit | kHdmiGen1ContBit)) == 0u &&
		       (gen0Off & (kHdmiGen0SendBit | kHdmiGen0ContBit)) == (kHdmiGen0SendBit | kHdmiGen0ContBit),
		       "DIO TMDS modeset with allowAllm=false clears GENERIC1 while keeping AVI slot 0 active");
	}

	// 3. Uncompressed HPO FRL (4K60 10bpc HDR10) uploads VPG4 slot 1 HF-VSIF, preserves it across
	//    live HDR10<->SDR sync_hdmi_hdr10_signaling toggles, disables slot 1 when allowAllm=false,
	//    and transitioning to compressed HPO FRL Dual-DSC (4K160) actively clears slot 1 while
	//    preserving AVI ITC=1 (slot 0), HDR (slot 3), and CVTEM (slots 4..9).
	{
		auto capsFrl = make_hdmi21_caps(6u);
		capsFrl.allmSupported = true;
		capsFrl.dsc12Supported = true;
		capsFrl.dsc10bpc = true;
		capsFrl.dscMaxSlicesCode = 5u;
		capsFrl.dscMaxFrlRateCode = 6u;
		capsFrl.dscTotalChunkKBytesValid = true;
		capsFrl.dscTotalChunkKBytes = 30u;

		const auto planOn = plan_hdmi_mode(t4k60, capsFrl, scdc, 10u, true, true, 0u, false, 1200000u, true);
		const auto planOff = plan_hdmi_mode(t4k60, capsFrl, scdc, 10u, true, true, 0u, false, 1200000u, false);
		const auto planDsc = plan_hdmi_mode(t4k160, capsFrl, scdc, 10u, true, true, 0u, true, 1200000u, true);
		expect(planOn.status == HdmiPlanStatus::Ok && planOn.transport == HdmiTransport::HdmiFrl &&
		       !planOn.useDsc && planOn.enableAllm,
		       "Uncompressed HPO FRL 4K60 10bpc HDR10 plan enables ALLM");
		expect(planDsc.status == HdmiPlanStatus::Ok && planDsc.transport == HdmiTransport::HdmiFrl &&
		       planDsc.useDsc && planDsc.dscDualEngine && !planDsc.enableAllm,
		       "Compressed HPO FRL 4K160 Dual-DSC HDR10 plan omits HF-VSIF ALLM");

		FakeHdmiHw hw {};
		const HdmiRoute route { 2u, 2u, 2u, 2u, 2u, 2u };
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 16667ULL;
		hw.frlScript = { { 0x00u, 0x00u } };
		HdmiPriorLink prior {};
		prior.transport = HdmiTransport::HdmiTmds;
		prior.pixelClockKhz = 594000u;
		prior.bpc = 8u;
		prior.scdcPresent = true;
		AviInfoParams avi {};
		avi.colorimetry = HdmiColorimetry::Bt2020Rgb;
		avi.quantRange = HdmiQuantRange::Full;
		const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta();

		const auto resOn = switch_hdmi_mode(hw.iface(), route, t4k60, planOn, prior, avi, &hdrMeta);
		const uint32_t seg3 = FakeHdmiHw::segBase(3u);
		const uint32_t genCtrl0Reg = seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0;
		const uint32_t genCtrl1Reg = seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1;
		const uint32_t line01Reg = seg3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE;
		uint8_t aviBytes[36] {};
		uint8_t hfBytes[36] {};
		hw.extract_vpg4_slot(kVpgSlotAvi, aviBytes);
		hw.extract_vpg4_slot(kVpgSlotHfVsif, hfBytes);
		expect(resOn.status == HdmiSwitchStatus::Ok && resOn.aviUploaded && resOn.hfVsifUploaded &&
		       resOn.hdrInfoUploaded && !resOn.cvtemUploaded &&
		       hw.regs[genCtrl0Reg] == 0x00003033u &&
		       hw.regs[genCtrl1Reg] == 0x00000000u &&
		       hw.regs[line01Reg] == 0x00030002u &&
		       (aviBytes[4u + 3u] & 0x80u) != 0u &&
		       hfBytes[0] == 0x81u && hfBytes[4u + 5u] == 0x02u && verify_cta_infoframe_checksum(hfBytes),
		       "Uncompressed HPO FRL uploads AVI ITC=1 (slot 0 line 2), HF-VSIF ALLM=1 (slot 1 line 3), HDR (slot 3)");

		// Live HDR10 -> SDR -> HDR10 toggle preserves slot 1 HF-VSIF and AVI ITC=1.
		rdna4modeset::Hw msHw {};
		msHw.cookie = hw.iface().cookie;
		msHw.rdSeg = hw.iface().rdSeg;
		msHw.wrSeg = hw.iface().wrSeg;
		msHw.delayUs = hw.iface().delayUs;
		msHw.nowUs = hw.iface().nowUs;
		const bool exitOk = sync_hdmi_hdr10_signaling(msHw, route.otg, route.dig, false, hdrMeta);
		const uint32_t ctrl0Sdr = hw.regs[genCtrl0Reg];
		hw.extract_vpg4_slot(kVpgSlotAvi, aviBytes);
		const bool sdrAviItc = (aviBytes[4u + 3u] & 0x80u) != 0u;
		const bool enterOk = sync_hdmi_hdr10_signaling(msHw, route.otg, route.dig, true, hdrMeta);
		const uint32_t ctrl0Hdr = hw.regs[genCtrl0Reg];
		expect(exitOk && enterOk && sdrAviItc &&
		       ctrl0Sdr == 0x00000033u && ctrl0Hdr == 0x00003033u,
		       "sync_hdmi_hdr10_signaling preserves VPG4 slot 1 HF-VSIF and AVI ITC=1 across HDR10<->SDR");

		// Transitioning from uncompressed HPO FRL (slot 1 active) to compressed 4K160 Dual-DSC
		// clears VPG4 slot 1 while keeping AVI ITC=1, HDR, and 6-packet CVTEM active.
		HdmiPriorLink priorFrl {};
		priorFrl.transport = HdmiTransport::HdmiFrl;
		priorFrl.frlRate = planOn.frlRate;
		priorFrl.pixelClockKhz = planOn.pixelClockKhz;
		priorFrl.bpc = 10u;
		priorFrl.scdcPresent = true;
		hw.activeFramePeriodUs = 6250ULL;
		hw.frlStepCursor = 0u;
		hw.frlScript = { { 0x00u, 0x00u } };
		const auto resDsc = switch_hdmi_mode(hw.iface(), route, t4k160, planDsc, priorFrl, avi, &hdrMeta);
		hw.extract_vpg4_slot(kVpgSlotAvi, aviBytes);
		expect(resDsc.status == HdmiSwitchStatus::Ok && resDsc.aviUploaded && !resDsc.hfVsifUploaded &&
		       resDsc.hdrInfoUploaded && resDsc.cvtemUploaded &&
		       hw.regs[genCtrl0Reg] == 0x33333003u &&
		       hw.regs[genCtrl1Reg] == 0x00000033u &&
		       (aviBytes[4u + 3u] & 0x80u) != 0u,
		       "Transition to compressed HPO FRL Dual-DSC clears VPG4 slot 1 while keeping AVI ITC=1, HDR, CVTEM");

		// Re-switching uncompressed FRL with allowAllm=false also disables VPG4 slot 1.
		hw.activeFramePeriodUs = 16667ULL;
		hw.frlStepCursor = 0u;
		hw.frlScript = { { 0x00u, 0x00u } };
		const auto resOff = switch_hdmi_mode(hw.iface(), route, t4k60, planOff, priorFrl, avi, &hdrMeta);
		expect(resOff.status == HdmiSwitchStatus::Ok && !resOff.hfVsifUploaded &&
		       hw.regs[genCtrl0Reg] == 0x00003003u,
		       "Uncompressed HPO FRL with allowAllm=false disables VPG4 slot 1 while keeping AVI/HDR");
	}
}

void test_hdmi_odm_clock_floor_halving_and_rollback() {
	using namespace rdna4hdmi;

	// 1. Direct floor math: 4K@60 (594 MHz) <-> 4K@160 2:1 ODM Dual-DSC (1462.63 MHz)
	//    Both target 2:1 ODM and prior 2:1 ODM must halve pixelClockKhz so rollback
	//    from 4K@160 Dual-DSC back to 4K@60 requests ~768/754 MHz (NOT 1536 MHz > 1200 MHz DPM cap!).
	{
		HdmiModePlan plan160 {};
		plan160.pixelClockKhz = 1462630u;
		plan160.dscDualEngine = true;

		HdmiPriorLink prior60 {};
		prior60.pixelClockKhz = 594000u;
		prior60.odmCombined = false;

		uint32_t dispKhz = 0u, dppKhz = 0u;
		hdmi_switch_clock_floors_khz(plan160, prior60, false, &dispKhz, &dppKhz, false);
		// ceil(1462630/2) = 731315 -> disp = ceil(731315*1.05) = 767881, dpp = ceil(731315*1.03) = 753255
		expect(dispKhz == 767881u && dppKhz == 753255u,
		       "4K60 -> 4K160 2:1 ODM Dual-DSC halves target pixel clock to 768/754 MHz");

		HdmiModePlan plan60 {};
		plan60.pixelClockKhz = 594000u;
		plan60.dscDualEngine = false;

		HdmiPriorLink prior160Odm {};
		prior160Odm.pixelClockKhz = 1462630u;
		prior160Odm.odmCombined = true;

		hdmi_switch_clock_floors_khz(plan60, prior160Odm, false, &dispKhz, &dppKhz, false);
		expect(dispKhz == 767881u && dppKhz == 753255u,
		       "4K160 2:1 ODM Dual-DSC -> 4K60 halves prior ODM pixel clock to 768/754 MHz (stays under 1200 MHz DPM max)");

		// Non-ODM prior at 1188 MHz keeps full unhalved floor during switch to 4K60.
		HdmiPriorLink prior120Single {};
		prior120Single.pixelClockKhz = 1188000u;
		prior120Single.odmCombined = false;
		hdmi_switch_clock_floors_khz(plan60, prior120Single, false, &dispKhz, &dppKhz, false);
		expect(dispKhz == 1247400u && dppKhz == 1223640u,
		       "non-ODM prior keeps full unhalved pixel clock floor");

		// Cold-start ignores prior pixel clock completely.
		hdmi_switch_clock_floors_khz(plan60, prior120Single, true, &dispKhz, &dppKhz, false);
		expect(dispKhz == 623700u && dppKhz == 611820u,
		       "cold-start computes floor strictly from target pixel clock");

		// Single-pipe 4K@120Hz (1188 MHz) with allowOdmCombine=true permission but NO partner
		// pipe (detSegsPartner==0) must NOT halve DISPCLK/DPPCLK (regression: OPTC underflow 0x400).
		rdna4modeset::ModeGeometry singlePipeGeom {};
		singlePipeGeom.enableResize = true;
		singlePipeGeom.allowOdmCombine = true;
		singlePipeGeom.detSegsPrimary = 20u;
		singlePipeGeom.detSegsPartner = 0u;
		HdmiModePlan plan120Single {};
		plan120Single.pixelClockKhz = 1188000u;
		plan120Single.dscDualEngine = false;
		plan120Single.geom = &singlePipeGeom;
		hdmi_switch_clock_floors_khz(plan120Single, prior60, false, &dispKhz, &dppKhz, false);
		expect(dispKhz == 1247400u && dppKhz == 1223640u,
		       "single-pipe 4K120 with allowOdmCombine permission keeps full 1247/1224 MHz clock floor");

		// Actual DML-solved 2:1 ODM partner pipe halves the 4K120 clock floor.
		rdna4dml::PipeHubpRegs dummyPartnerHubp {};
		rdna4det::HubpTtuTiming dummyPartnerTtu {};
		rdna4modeset::ModeGeometry odmGeom = singlePipeGeom;
		odmGeom.detSegsPartner = 10u;
		odmGeom.hubpRegsPartner = &dummyPartnerHubp;
		odmGeom.ttuPartner = &dummyPartnerTtu;
		plan120Single.geom = &odmGeom;
		hdmi_switch_clock_floors_khz(plan120Single, prior60, false, &dispKhz, &dppKhz, false);
		expect(dispKhz == 623700u && dppKhz == 611820u,
		       "actual 2:1 ODM partner pipe halves 4K120 clock floor to 624/612 MHz");
	}

	// 2. End-to-end switch_hdmi_mode with 1200 MHz DPM ceiling:
	//    Switching FROM 4K@160 2:1 ODM Dual-DSC (odmCombined=true) BACK TO 4K@60 FRL succeeds
	//    cleanly instead of failing substage=raise-clocks with 1536 MHz > 1200 MHz!
	{
		const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
		const auto scdc = make_scdc_ok();
		auto capsFrl = make_hdmi21_caps(6u);
		const auto plan60 = plan_hdmi_mode(t4k60, capsFrl, scdc, 10u, false, true, 0u, false, 1200000u, false);
		expect(plan60.status == HdmiPlanStatus::Ok && plan60.transport == HdmiTransport::HdmiFrl,
		       "4K60 10bpc FRL plan succeeds");

		FakeHdmiHw hw {};
		const HdmiRoute route { 2u, 2u, 2u, 2u, 2u, 2u };
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 16667ULL;
		hw.frlScript = { { 0x00u, 0x00u } };
		hw.maxClockCeilingKhz = 1200000u; // realistic 1200 MHz Navi 44 DPM ceiling

		HdmiPriorLink prior160Odm {};
		prior160Odm.transport = HdmiTransport::HdmiFrl;
		prior160Odm.frlRate = FrlRate::R4x8;
		prior160Odm.pixelClockKhz = 1462630u;
		prior160Odm.bpc = 10u;
		prior160Odm.scdcPresent = true;
		prior160Odm.odmCombined = true;

		AviInfoParams avi {};
		avi.quantRange = HdmiQuantRange::Full;

		const auto res = switch_hdmi_mode(hw.iface(), route, t4k60, plan60, prior160Odm, avi);
		expect(res.status == HdmiSwitchStatus::Ok &&
		       hw.lastDispClkKhz == 767881u && hw.lastDppClkKhz == 753255u,
		       "4K160 2:1 ODM Dual-DSC -> 4K60 switch passes 1200 MHz DPM ceiling via halved prior clock floor");
	}
}

void test_hdmi_odd_horizontal_timing_manual_div_mode() {
	using namespace rdna4hdmi;

	// Generic 2560x1440@144Hz with odd HFP=21 (Htotal=2720, HblankStart=2699, HblankEnd=139, Hsync=32).
	auto tOdd144 = make_timing(2560u, 1440u, 160u, 41u, 592000000ULL);
	tOdd144.hSyncOffset = 21u;
	tOdd144.hSyncWidth = 32u;
	const auto tEven60 = make_timing(2560u, 1440u, 160u, 41u, 241500000ULL);
	const auto scdc = make_scdc_ok();
	const auto capsTmds = make_hdmi21_caps(0u, 600000u);
	const auto planOdd = plan_hdmi_mode(tOdd144, capsTmds, scdc, 8u, false, false);
	const auto planEven = plan_hdmi_mode(tEven60, capsTmds, scdc, 8u, false, false);
	expect(planOdd.status == HdmiPlanStatus::Ok && planEven.status == HdmiPlanStatus::Ok,
	       "odd-HFP 1440p144 and even 1440p60 HDMI plans succeed");

	const HdmiRoute route { 2u, 2u, 2u, 2u, 2u, 2u };
	const uint32_t seg2 = FakeHdmiHw::segBase(2u);
	const uint32_t otgOff = route.otg * rdna4modeset::kSeg2OtgStride;
	AviInfoParams avi {};
	avi.quantRange = HdmiQuantRange::Full;

	// 1. Cold-start HDMI with odd HFP sets OTG_H_TIMING_DIV_MODE_MANUAL (bit 8).
	FakeHdmiHw hw {};
	hw.otgIdx = route.otg;
	hw.digIdx = route.dig;
	hw.linkIdx = route.link;
	hw.strictColdStartHw = true;
	const uint64_t oddFrameUs = 1000000000ULL / tOdd144.refreshMilliHz();
	const uint64_t evenFrameUs = 1000000000ULL / tEven60.refreshMilliHz();
	hw.activeFramePeriodUs = oddFrameUs;
	hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + route.otg * 2u] = 0x80000000u;
	hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgConfig + route.otg * 2u] = (1u << 8);
	hw.regs[seg2 + rdna4modeset::kSeg2DcIpReqCntl] = 0u;
	hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control + otgOff] = 0u;
	hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + route.otg] = 0u;
	hw.regs[seg2 + rdna4modeset::kSeg2OptcInClkCtrl + route.otg * rdna4modeset::kSeg2OdmStride] = 0u;
	hw.regs[seg2 + rdna4modeset::kSeg2Otg0ClkCtrl + otgOff] = 0u;
	hw.regs[seg2 + rdna4hdmiauto::kSeg2OppPipe0Control + route.otg * rdna4hdmiauto::kSeg2OppPipeStride] = 0u;
	hw.regs[seg2 + rdna4modeset::kSeg2Dig0BeCntl + route.link * rdna4modeset::kSeg2DigStride] = 0x5u;
	HdmiPriorLink prior {};
	const auto rCold = switch_hdmi_mode(hw.iface(), route, tOdd144, planOdd, prior, avi,
	                                    nullptr, /*verifyFrames=*/true, /*coldStart=*/true);
	expect(rCold.status == HdmiSwitchStatus::Ok &&
	       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otgOff] == rdna4modeset::kOtgHDivModeManualBit,
	       "cold-start HDMI odd-HFP sets OTG_H_TIMING_DIV_MODE_MANUAL (0x100)");
	hw.strictColdStartHw = false;

	// 2. Warm HDMI odd -> failed even rolls back and restores bit 8 (0x100).
	prior.transport = HdmiTransport::HdmiTmds;
	prior.pixelClockKhz = 592000u;
	prior.bpc = 8u;
	prior.scdcPresent = true;
	prior.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
	hw.activeFramePeriodUs = 0ULL; // force RateMismatch rollback
	const auto rRb = switch_hdmi_mode(hw.iface(), route, tEven60, planEven, prior, avi,
	                                  nullptr, /*verifyFrames=*/true, /*coldStart=*/false);
	expect(rRb.status == HdmiSwitchStatus::RateMismatch && rRb.rolledBack &&
	       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otgOff] == rdna4modeset::kOtgHDivModeManualBit,
	       "warm HDMI rollback from even target restores prior odd OTG_H_TIMING_DIV_MODE_MANUAL");

	// 3. Warm HDMI odd -> even clears bit 8, then even -> odd re-sets bit 8.
	hw.activeFramePeriodUs = evenFrameUs;
	const auto rEven = switch_hdmi_mode(hw.iface(), route, tEven60, planEven, prior, avi,
	                                    nullptr, /*verifyFrames=*/true, /*coldStart=*/false);
	expect(rEven.status == HdmiSwitchStatus::Ok &&
	       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otgOff] == 0u,
	       "warm HDMI switch odd -> even clears OTG_H_TIMING_DIV_MODE_MANUAL");

	prior.pixelClockKhz = 241500u;
	prior.scdcTmdsConfig = 0u;
	hw.activeFramePeriodUs = oddFrameUs;
	const auto rOdd2 = switch_hdmi_mode(hw.iface(), route, tOdd144, planOdd, prior, avi,
	                                    nullptr, /*verifyFrames=*/true, /*coldStart=*/false);
	expect(rOdd2.status == HdmiSwitchStatus::Ok &&
	       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otgOff] == rdna4modeset::kOtgHDivModeManualBit,
	       "warm HDMI switch even -> odd re-sets OTG_H_TIMING_DIV_MODE_MANUAL");

	// 4. Non-ODM FRL switch onto odd HFP keeps bit 8 intact (no full 0u clobber in Step 6).
	const auto capsFrl = make_hdmi21_caps(6u);
	auto planFrlOdd = plan_hdmi_mode(tOdd144, capsFrl, scdc, 8u, false, true);
	planFrlOdd.detachedPlane = true;
	hw.frlScript = { { 0x00u, 0x00u } };
	prior.pixelClockKhz = 592000u;
	const auto rFrlOdd = switch_hdmi_mode(hw.iface(), route, tOdd144, planFrlOdd, prior, avi,
	                                      nullptr, /*verifyFrames=*/true, /*coldStart=*/false);
	expect(rFrlOdd.status == HdmiSwitchStatus::Ok &&
	       hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otgOff] == rdna4modeset::kOtgHDivModeManualBit,
	       "warm non-ODM HDMI FRL switch on odd HFP preserves OTG_H_TIMING_DIV_MODE_MANUAL");
}

void test_hdmi_odm_partner_fmt_rollback_and_y420_dither() {
	using namespace rdna4hdmi;

	const HdmiRoute route { 0u, 0u, 0u, 0u, 0u, 0u };
	const uint32_t seg2 = FakeHdmiHw::segBase(2u);
	const uint32_t fb0 = 0u;
	const uint32_t fb1 = 1u * rdna4modeset::kSeg2FmtStride;
	const auto scdcOk = make_scdc_ok();

	auto caps8sl = make_hdmi21_caps(6u, 600000u);
	caps8sl.dsc12Supported = true;
	caps8sl.dsc10bpc = true;
	caps8sl.dscMaxFrlRateCode = 6u;
	caps8sl.dscMaxSlicesCode = 4u; // 8 slices @ 340 MHz/slice -> 4K240 requires 2:1 ODM Dual-DSC
	caps8sl.dscTotalChunkKBytesValid = true;
	caps8sl.dscTotalChunkKBytes = 30u;

	const auto t4k240 = make_timing(3840u, 2160u, 160u, 160u, 2227200000ULL);
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto planDual10 = plan_hdmi_mode(t4k240, caps8sl, scdcOk, 10u, true, true, 0u, /*allowDualDsc=*/true);
	const auto planDual8 = plan_hdmi_mode(t4k240, caps8sl, scdcOk, 8u, false, true, 0u, /*allowDualDsc=*/true);
	expect(planDual10.status == HdmiPlanStatus::Ok && planDual10.dscDualEngine && planDual10.bpc == 10u &&
	       planDual8.status == HdmiPlanStatus::Ok && planDual8.dscDualEngine && planDual8.bpc == 8u,
	       "4K240 10-bpc and 8-bpc plans both select 2:1 ODM Dual-DSC");

	// 1. Non-resize (!resizeActive, !detachedPlane) 2:1 ODM Dual-DSC programs partner pipe FMT regs,
	//    and a failed 10-bpc -> 8-bpc 2:1 ODM switch rolls back BOTH primary and partner pipe FMT regs.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.activeFramePeriodUs = 4167ULL;
		hw.frlScript = { { 0x00u, 0x00u } };
		hw.regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb1] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb1] = 0x11u;

		const HdmiPriorLink priorTmds { HdmiTransport::HdmiTmds, 594000u, 8u, 0x03u, FrlRate::None, true };
		AviInfoParams aviHdr {};
		aviHdr.colorimetry = HdmiColorimetry::Bt2020Rgb;
		const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta();

		const auto res10 = switch_hdmi_mode(hw.iface(), route, t4k240, planDual10, priorTmds, aviHdr, &hdrMeta);
		expect(res10.status == HdmiSwitchStatus::Ok && !res10.rolledBack &&
		       res10.odmCombined && res10.partnerPipe == 1u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb0] == rdna4modeset::fmtBitDepthControl(10u, true) &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb0] == rdna4modeset::fmtDynamicExpControl(10u, false) &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb1] == rdna4modeset::fmtBitDepthControl(10u, true) &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb1] == rdna4modeset::fmtDynamicExpControl(10u, false),
		       "non-resize 2:1 ODM Dual-DSC switch programs partner pipe FMT_BIT_DEPTH_CONTROL and FMT_DYNAMIC_EXP_CNTL");

		// Failed 10-bpc -> 8-bpc 2:1 ODM switch with underflow must roll back primary AND partner FMT regs.
		HdmiPriorLink priorDual10 { HdmiTransport::HdmiFrl, 2227200u, 10u, 0u, res10.trainedFrlRate, true };
		priorDual10.odmCombined = true;
		hw.frlStepCursor = 0u;
		hw.frlScript = { { 0x00u, 0x00u } };
		hw.forceUnderflow = true;
		AviInfoParams aviSdr {};
		const auto resFail = switch_hdmi_mode(hw.iface(), route, t4k240, planDual8, priorDual10, aviSdr);
		expect(resFail.status == HdmiSwitchStatus::Underflow && resFail.rolledBack &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb0] == rdna4modeset::fmtBitDepthControl(10u, true) &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb0] == rdna4modeset::fmtDynamicExpControl(10u, false) &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb1] == rdna4modeset::fmtBitDepthControl(10u, true) &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb1] == rdna4modeset::fmtDynamicExpControl(10u, false) &&
		       !hw.sawHazard && !hw.sawDisallowed,
		       "failed 2:1 ODM -> 2:1 ODM switch rolls back both primary and partner pipe FMT registers");
	}

	// 2. YCbCr 4:2:0 HDMI switch omits FMT_RGB_RANDOM_ENABLE (bit 14), while RGB 4:4:4 sets bit 14.
	{
		const auto capsTmds = make_hdmi21_caps(0u, 600000u);
		const HdmiPriorLink priorTmds { HdmiTransport::HdmiTmds, 594000u, 8u, 0x03u, FrlRate::None, true };
		for (uint8_t bpc : { static_cast<uint8_t>(8u), static_cast<uint8_t>(10u) }) {
			HdmiModePlan planY420 = plan_hdmi_mode(t4k60, capsTmds, scdcOk, 8u, false, false);
			expect(planY420.status == HdmiPlanStatus::Ok, "4K60 baseline plan succeeds");
			planY420.pixelEncoding = HdmiPixelEncoding::YCbCr420;
			planY420.bpc = bpc;
			if (bpc == 10u) {
				planY420.scrambling = true;
				planY420.clockRatio1to40 = true;
				planY420.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
			}
			FakeHdmiHw hw {};
			hw.init_active_route(route.otg, route.dig, route.link, t4k60);
			hw.activeFramePeriodUs = 16667ULL;
			AviInfoParams aviY420 {};
			aviY420.encoding = HdmiPixelEncoding::YCbCr420;
			const auto resY = switch_hdmi_mode(hw.iface(), route, t4k60, planY420, priorTmds, aviY420);
			const uint32_t fmtY = hw.regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb0];
			const uint32_t wantY = (bpc == 10u) ? 0x00009100u : 0x00008900u;
			expect(resY.status == HdmiSwitchStatus::Ok && fmtY == wantY && (fmtY & (1u << 14)) == 0u,
			       "YCbCr 4:2:0 HDMI switch clears FMT_RGB_RANDOM_ENABLE bit 14");

			HdmiModePlan planRgb = planY420;
			planRgb.pixelEncoding = HdmiPixelEncoding::Rgb444;
			AviInfoParams aviRgb {};
			aviRgb.encoding = HdmiPixelEncoding::Rgb444;
			const auto resRgb = switch_hdmi_mode(hw.iface(), route, t4k60, planRgb, priorTmds, aviRgb);
			const uint32_t fmtRgb = hw.regs[seg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb0];
			const uint32_t wantRgb = (bpc == 10u) ? 0x0000d100u : 0x0000c900u;
			expect(resRgb.status == HdmiSwitchStatus::Ok && fmtRgb == wantRgb && (fmtRgb & (1u << 14)) != 0u,
			       "RGB 4:4:4 HDMI switch keeps FMT_RGB_RANDOM_ENABLE bit 14 set");
		}
	}
}

// ---- Secondary head teardown ----

// The driver's own FRL PHY operation (enable, train, disable) on the fake registers,
// so PHY_MUX and the character clocks are programmed by the real sequences.
bool library_frl_phy(void *c, uint32_t action, uint8_t rate, uint8_t ffe, const uint8_t ltp[4]) {
	auto *s = static_cast<FakeHdmiHw *>(c);
	const dcn41_hdmi_frl_io io { c, FakeHdmiHw::rd, FakeHdmiHw::wr, FakeHdmiHw::delay };
	const auto send = [&](uint32_t act) {
		rdna4dpms::DmubCmd cmd {};
		return rdna4hdmifrl::build_dmub_hdmi_frl_phy_cmd(&cmd, static_cast<uint8_t>(s->linkIdx),
		                                                static_cast<uint8_t>(s->linkIdx), act, rate, ffe) &&
		       FakeHdmiHw::dmub(c, cmd.dw);
	};
	switch (action) {
	case 0u:
		(void)dcn41_hpo_hdmi_link_disable(&io);
		(void)dcn41_hpo_hdmi_disable_char_clocks(&io, s->linkIdx);
		return send(0u);
	case 1u:
		return send(1u) && dcn41_hpo_hdmi_enable_char_clocks(&io, s->linkIdx) == DCN41_FRL_OK &&
		       dcn41_hpo_hdmi_link_enable(&io, rate, true) == DCN41_FRL_OK;
	case 2u: return dcn41_hpo_hdmi_link_set_training(&io, rate, true, ltp) == DCN41_FRL_OK;
	case 3u: return dcn41_hpo_hdmi_link_set_training(&io, rate, false, nullptr) == DCN41_FRL_OK;
	case 4u: return send(2u);
	default: return false;
	}
}

struct SecondaryHead {
	FakeHdmiHw hw {};
	rdna4hdmiauto::SecondaryRoute route {};
	uint32_t refuseAt { UINT32_MAX };   // absolute register whose writes are refused
	uint32_t refuseLeft { 0u };
	uint32_t faultAfter { UINT32_MAX }; // reads return all-ones after this many reads
	uint32_t reads { 0u };
	uint32_t callsAfterFault { 0u };

	SecondaryHead() {
		route.otg = route.dig = route.link = route.hpd = route.pll = route.ddcLine = 1u;
		hw.otgIdx = hw.digIdx = hw.linkIdx = 1u;
		hw.activeFramePeriodUs = 8333ULL;
		hw.frlScript = { { 0x00u, 0x00u } };
		// Primary head on OTG0/DIG0/PHY0 stays lit throughout.
		reg(2u, rdna4modeset::kSeg2Otg0Control) = 0x00010201u;
		reg(1u, rdna4modeset::kSeg1SymClkAClkEn) = 0x00000011u;
		reg(1u, rdna4hdmiauto::kSeg1DtbclkPCntl) = 0x6u;
	}

	uint32_t &reg(uint32_t seg, uint32_t off) { return hw.regs[FakeHdmiHw::segBase(seg) + off]; }
	uint32_t &charClk() { return reg(2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL); }
	uint32_t &phyMux() { return reg(2u, DCN41_SEG2_PHY_MUX0_CONTROL + route.link * DCN41_SEG2_PHY_MUX_STRIDE); }
	uint32_t &phySymClk() { return reg(2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + route.link); }

	// prior == nullptr is a cold start; otherwise a live mode change.
	rdna4hdmi::HdmiSwitchResult start(const rdna4edidmodes::DetailedTiming &timing, bool frl,
	                                  const rdna4hdmi::HdmiPriorLink *prior = nullptr) {
		using namespace rdna4hdmi;
		const auto plan = plan_hdmi_mode(timing, make_hdmi21_caps(frl ? 6u : 0u), make_scdc_ok(), 8u, false, frl);
		expect(plan.status == HdmiPlanStatus::Ok &&
		       plan.transport == (frl ? HdmiTransport::HdmiFrl : HdmiTransport::HdmiTmds),
		       "secondary teardown fixture plans the requested transport");
		HdmiPriorLink cold {};
		cold.scdcPresent = true;
		auto ops = hw.iface();
		ops.frlPhyOp = library_frl_phy;
		const HdmiRoute r { route.otg, route.dig, route.link, route.hpd, route.ddcLine, route.pll };
		return switch_hdmi_mode(ops, r, timing, plan, prior ? *prior : cold, AviInfoParams {},
		                        nullptr, /*verifyFrames=*/true, /*coldStart=*/prior == nullptr);
	}

	void noteCall() { if (callsAfterFault != 0u) ++callsAfterFault; }

	rdna4modeset::Hw teardownOps() {
		rdna4modeset::Hw ops {};
		ops.cookie = this;
		ops.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *h = static_cast<SecondaryHead *>(c);
			if (h->reads++ >= h->faultAfter) {
				++h->callsAfterFault;
				return UINT32_MAX;
			}
			return FakeHdmiHw::rd(&h->hw, seg, off);
		};
		ops.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) {
			auto *h = static_cast<SecondaryHead *>(c);
			h->noteCall();
			if (h->refuseLeft != 0u && FakeHdmiHw::segBase(seg) + off == h->refuseAt) {
				--h->refuseLeft;
				return false;
			}
			return FakeHdmiHw::wr(&h->hw, seg, off, val);
		};
		ops.delayUs = [](void *c, uint32_t us) { FakeHdmiHw::delay(&static_cast<SecondaryHead *>(c)->hw, us); };
		ops.nowUs = [](void *c) { return static_cast<SecondaryHead *>(c)->hw.nowUsVal; };
		ops.dmubSubmit = [](void *c, const uint32_t dw[16]) {
			auto *h = static_cast<SecondaryHead *>(c);
			h->noteCall();
			return FakeHdmiHw::dmub(&h->hw, dw);
		};
		// Same firmware effect as the kernel callback: a transmitter-off for the PHY.
		ops.phyControl = [](void *c, uint32_t action, uint8_t rate, uint8_t lanes, uint8_t, uint8_t) {
			auto *h = static_cast<SecondaryHead *>(c);
			h->noteCall();
			h->hw.mmioTrace.push_back({ true, FakeHdmiHw::kTracePhy, action,
			                            rate | (static_cast<uint32_t>(lanes) << 8) });
			if (action == 2u && h->hw.frl_attached()) ++h->hw.phyOffWhileFrlAttached;
			h->hw.phyPllRunning = false;
			return true;
		};
		return ops;
	}

	bool stop(bool frl, rdna4hdmifrl::SecondaryFrlOff *out = nullptr,
	          bool dscEnabled = false, uint32_t dscPriPipe = 0xFFFFFFFFu,
	          uint32_t dscPartnerPipe = 0xFFFFFFFFu) {
		hw.mmioTrace.clear();
		hw.dmubCmds.clear();
		hw.phyOffWhileFrlAttached = 0u;
		reads = 0u;
		return rdna4hdmifrl::disable_secondary_head_hw(
		    teardownOps(), route, /*primaryOtg=*/0u, frl, 0x1Eu, 4u, out,
		    dscEnabled, dscPriPipe, dscPartnerPipe);
	}

	size_t phyOffIndex() const {
		for (size_t i = 0u; i < hw.mmioTrace.size(); ++i) {
			const uint32_t seg = hw.mmioTrace[i].segIdx;
			if (seg == FakeHdmiHw::kTraceDmub || seg == FakeHdmiHw::kTracePhy) return i;
		}
		return SIZE_MAX;
	}

	size_t writeIndex(uint32_t seg, uint32_t off) const {
		for (size_t i = 0u; i < hw.mmioTrace.size(); ++i) {
			const auto &a = hw.mmioTrace[i];
			if (a.isWrite && a.segIdx == seg && a.off == off) return i;
		}
		return SIZE_MAX;
	}

	size_t writes() const {
		size_t n = 0u;
		for (const auto &a : hw.mmioTrace) n += a.isWrite ? 1u : 0u;
		return n;
	}

	bool primaryUntouched() {
		return reg(2u, rdna4modeset::kSeg2Otg0Control) == 0x00010201u &&
		       reg(1u, rdna4modeset::kSeg1SymClkAClkEn) == 0x00000011u &&
		       (reg(1u, rdna4hdmiauto::kSeg1DtbclkPCntl) & 7u) == 0x6u;
	}
};

const auto k4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
const auto k4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);

void test_secondary_frl_teardown_order() {
	using namespace rdna4hdmi;
	using rdna4hdmifrl::SecondaryFrlOff;
	constexpr uint32_t kPixRate1 = rdna4modeset::kSeg1Otg0PixRateCntl + 4u;
	constexpr uint32_t kOtg1 = rdna4modeset::kSeg2Otg0Control + rdna4modeset::kSeg2OtgStride;

	// 1. Unplug, sleep and shutdown all reach this teardown with the link lit.
	{
		SecondaryHead h;
		expect(h.start(k4k120, true).status == HdmiSwitchStatus::Ok, "cold FRL start on the secondary succeeds");
		expect(h.charClk() == 0x11u && h.phyMux() == 0x1u && h.phySymClk() == 0x11u && h.hw.phyPllRunning,
		       "lit FRL head: HDMICHARCLK0, PHY_MUX and PHYSYMCLK are attached to the PHY");
		SecondaryFrlOff out {};
		expect(h.stop(true, &out) && out == SecondaryFrlOff::Off, "FRL teardown completes");
		expect((h.charClk() & DCN41_HDMICHARCLK0_EN_MASK) == 0u, "FRL teardown disables HDMICHARCLK0");
		expect((h.phyMux() & DCN41_PHY_MUX_ENC_TYPE_MASK) == DCN41_PHY_MUX_ENC_TYPE_DIG,
		       "FRL teardown returns PHY_MUX to the DIG encoder");
		expect((h.phySymClk() & DCN41_PHYSYMCLK_SRC_SEL_MASK) == 0u, "FRL teardown returns PHYSYMCLK to SYMCLK");
		expect(h.hw.phyOffWhileFrlAttached == 0u && !h.hw.phyPllRunning,
		       "PHY is powered off only after its clocks and mux are detached");

		const size_t stream = h.writeIndex(3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL);
		const size_t otg = h.writeIndex(2u, kOtg1);
		const size_t link = h.writeIndex(3u, DCN41_SEG3_HDMI_LINK_ENC_CONTROL);
		const size_t linkClk = h.writeIndex(3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL);
		const size_t mux = h.writeIndex(2u, DCN41_SEG2_PHY_MUX0_CONTROL + DCN41_SEG2_PHY_MUX_STRIDE);
		const size_t charClk = h.writeIndex(2u, DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL);
		const size_t symClk = h.writeIndex(2u, DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 1u);
		const size_t phyOff = h.phyOffIndex();
		const size_t streamClk = h.writeIndex(2u, DCN41_SEG2_HDMISTREAMCLK_CNTL);
		expect(stream < otg && otg < link && link < linkClk && linkClk < mux && mux < charClk &&
		       charClk < symClk && symClk < phyOff && phyOff < streamClk && streamClk != SIZE_MAX,
		       "order: stream, OTG, link encoder, PHY_MUX, HDMICHARCLK0, PHYSYMCLK, PHY off, stream clocks");
		expect(h.hw.dmubCmds.size() == 1u &&
		       ((h.hw.dmubCmds[0][1] >> 8) & 0xFFu) == rdna4dpms::kAtomXmitDisable &&
		       ((h.hw.dmubCmds[0][1] >> 16) & 0xFFu) == rdna4dpms::kDigModeHdmiFrl,
		       "the firmware is asked once, for an FRL transmitter-off");
		expect((h.reg(2u, kOtg1) & (0x10001u | DCN41_OTG_OUT_MUX_MASK)) == 0u &&
		       (h.reg(2u, DCN41_SEG2_HDMISTREAMCLK_CNTL) & DCN41_HDMISTREAMCLK0_EN_MASK) == 0u &&
		       (h.reg(1u, kPixRate1) & 0x1090u) == 0u &&
		       (h.reg(1u, rdna4hdmiauto::kSeg1DtbclkPCntl) & DCN41_DTBCLK_P_EN_MASK(1u)) == 0u,
		       "OTG mux, stream clock, pixel DTO and DTBCLK_P of the head are released");
		expect(h.writeIndex(2u, rdna4modeset::kSeg2Dig0FeEnCntl + rdna4modeset::kSeg2DigStride) == SIZE_MAX,
		       "DIG registers that were never clocked for this head are not written");
		expect(h.primaryUntouched() && !h.hw.sawHazard && !h.hw.sawDisallowed, "primary head registers are untouched");

		// 2. The same teardown again finds nothing attached.
		expect(h.stop(true, &out) && out == SecondaryFrlOff::NotAttached && h.writes() == 0u,
		       "second FRL teardown writes nothing and calls no firmware");

		// 3. A plain HDMI monitor on the same connector afterwards.
		h.hw.activeFramePeriodUs = 16667ULL;
		expect(h.start(k4k60, false).status == HdmiSwitchStatus::Ok && !h.hw.frl_attached() && h.hw.phyPllRunning &&
		       (h.reg(1u, kPixRate1) & 0x1090u) == 0u,
		       "TMDS start after FRL teardown drives the PHY from the DIG encoder");
	}

	// 4. A head that was never lit.
	{
		SecondaryHead h;
		SecondaryFrlOff out {};
		expect(h.stop(true, &out) && out == SecondaryFrlOff::NotAttached && h.writes() == 0u,
		       "teardown of a head that was never lit writes nothing");
	}

	// 5. The single HPO encoder belongs to the primary head.
	{
		SecondaryHead h;
		h.charClk() = 0x01u;
		h.reg(2u, DCN41_SEG2_PHY_MUX0_CONTROL) = 0x1u;
		h.reg(3u, DCN41_SEG3_HDMI_LINK_ENC_CLK_CTRL) = 0x3u;
		h.reg(3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL) = 0x1011u;
		expect(h.stop(true) && h.writes() == 0u, "FRL running on the primary is not touched by a secondary teardown");
		h.phyMux() = 0x1u;
		SecondaryFrlOff out {};
		expect(h.stop(true, &out) && out == SecondaryFrlOff::LeftLit && h.writes() == 0u,
		       "HDMICHARCLK0 sourced from another PHY is left alone");
	}

	// 6. Recorded as FRL, but the hardware runs TMDS: the TMDS teardown still runs.
	{
		SecondaryHead h;
		h.hw.activeFramePeriodUs = 16667ULL;
		expect(h.start(k4k60, false).status == HdmiSwitchStatus::Ok, "cold TMDS start succeeds");
		expect(h.stop(true) && h.phyOffIndex() != SIZE_MAX && !h.hw.phyPllRunning,
		       "a stale FRL record still turns a TMDS head off");
	}
}

void test_secondary_frl_teardown_failures() {
	using rdna4hdmifrl::SecondaryFrlOff;

	// 1. No answer to the PHY-off command: everything around the PHY is already detached.
	{
		SecondaryHead h;
		(void)h.start(k4k120, true);
		h.hw.failDmubOnCall = 1u;
		SecondaryFrlOff out {};
		expect(h.stop(true, &out) && out == SecondaryFrlOff::PhyNoAnswer && h.hw.dmubCmds.size() == 1u &&
		       !h.hw.frl_attached() && h.hw.phyOffWhileFrlAttached == 0u &&
		       (h.reg(2u, DCN41_SEG2_HDMISTREAMCLK_CNTL) & DCN41_HDMISTREAMCLK0_EN_MASK) == 0u,
		       "unanswered PHY off leaves clocks and mux detached and does not stop other heads");
	}

	// 2. A write refused once is retried; refused for good, the PHY stays powered.
	for (uint32_t off : { static_cast<uint32_t>(DCN41_SEG2_PHY_MUX0_CONTROL + DCN41_SEG2_PHY_MUX_STRIDE),
	                      static_cast<uint32_t>(DCN41_SEG2_HDMICHARCLK0_CLOCK_CNTL),
	                      static_cast<uint32_t>(DCN41_SEG2_PHYASYMCLK_CLOCK_CNTL + 1u) }) {
		for (uint32_t count : { 1u, 1000u }) {
			SecondaryHead h;
			(void)h.start(k4k120, true);
			h.refuseAt = FakeHdmiHw::segBase(2u) + off;
			h.refuseLeft = count;
			SecondaryFrlOff out {};
			const bool ok = h.stop(true, &out);
			expect(h.hw.phyOffWhileFrlAttached == 0u, "PHY is never powered off while a detach write is refused");
			expect(ok && (count == 1u
			                  ? (out == SecondaryFrlOff::Off && !h.hw.phyPllRunning)
			                  : (out == SecondaryFrlOff::LeftLit && h.hw.phyPllRunning && h.hw.dmubCmds.empty())),
			       "refused detach is retried, and the PHY is left powered if it never succeeds");
		}
	}

	// 3. The device disappears after any number of reads: nothing follows the first all-ones read.
	{
		SecondaryHead probe;
		(void)probe.start(k4k120, true);
		(void)probe.stop(true);
		const uint32_t total = probe.reads;
		bool clean = total > 20u;
		for (uint32_t n = 0u; n < total; ++n) {
			SecondaryHead h;
			(void)h.start(k4k120, true);
			h.faultAfter = n;
			SecondaryFrlOff out {};
			clean &= !h.stop(true, &out) && out == SecondaryFrlOff::Lost && h.callsAfterFault == 1u &&
			         h.hw.phyOffWhileFrlAttached == 0u;
		}
		expect(clean, "a lost device stops FRL teardown at the first all-ones read");
	}

	// 4. The teardown refuses the primary OTG.
	{
		SecondaryHead h;
		h.route.otg = 0u;
		expect(!h.stop(true) && h.hw.mmioTrace.empty(), "FRL teardown refuses the primary OTG without access");
	}
}

// Live mode changes and failed starts release the same three registers.
void test_secondary_frl_release_on_switch_and_failed_start() {
	using namespace rdna4hdmi;
	{
		SecondaryHead h;
		(void)h.start(k4k120, true);
		HdmiPriorLink frl {};
		frl.transport = HdmiTransport::HdmiFrl;
		frl.pixelClockKhz = 1188000u;
		frl.bpc = 8u;
		frl.frlRate = FrlRate::R4x12;
		frl.scdcPresent = true;
		h.hw.activeFramePeriodUs = 16667ULL;
		const auto res = h.start(k4k60, false, &frl);
		expect(res.status == HdmiSwitchStatus::Ok && !h.hw.frl_attached() && h.hw.phyOffWhileFrlAttached == 0u,
		       "live FRL to TMDS change detaches the PHY before powering it off");
	}
	{
		SecondaryHead h;
		h.hw.frlScript = { { 0xFFu, 0xFFu } };
		const auto res = h.start(k4k120, true);
		expect(res.status == HdmiSwitchStatus::FrlTrainFailed && res.rolledBack && !h.hw.frl_attached() &&
		       !h.hw.phyPllRunning && h.hw.phyOffWhileFrlAttached == 0u,
		       "failed cold FRL start releases mux and clocks before PHY off");
		expect(h.stop(true) && h.writes() == 0u, "teardown after a failed FRL start writes nothing");
	}
	{
		// TMDS first, then a live change to FRL: the DIG encoder is still enabled underneath.
		SecondaryHead h;
		h.hw.activeFramePeriodUs = 16667ULL;
		(void)h.start(k4k60, false);
		HdmiPriorLink tmds {};
		tmds.transport = HdmiTransport::HdmiTmds;
		tmds.pixelClockKhz = 594000u;
		tmds.bpc = 8u;
		tmds.scdcTmdsConfig = 3u;
		tmds.scdcPresent = true;
		h.hw.activeFramePeriodUs = 8333ULL;
		expect(h.start(k4k120, true, &tmds).status == HdmiSwitchStatus::Ok, "live TMDS to FRL change succeeds");
		expect(h.stop(true) && !h.hw.frl_attached() && h.hw.phyOffWhileFrlAttached == 0u && !h.hw.phyPllRunning &&
		       (h.reg(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u) & 0x11u) == 0u &&
		       (h.reg(2u, rdna4modeset::kSeg2Dig0BeEnCntl + rdna4modeset::kSeg2DigStride) & 1u) == 0u,
		       "FRL teardown also releases a DIG encoder left over from TMDS");
		expect(h.stop(true) && h.writes() == 0u, "and leaves nothing for a second teardown");
	}
}

// A head started in FRL never enabled its DIG back end, so the first live change to TMDS must.
void test_frl_started_head_changes_to_tmds() {
	using namespace rdna4hdmi;
	HdmiPriorLink frl {};
	frl.transport = HdmiTransport::HdmiFrl;
	frl.pixelClockKhz = 1188000u;
	frl.bpc = 8u;
	frl.frlRate = FrlRate::R4x12;
	frl.scdcPresent = true;
	const uint32_t be = rdna4modeset::kSeg2DigStride;
	{
		SecondaryHead h;
		(void)h.start(k4k120, true);
		expect((h.reg(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u) & 1u) == 0u &&
		       (h.reg(2u, rdna4modeset::kSeg2Dig0BeEnCntl + be) & 1u) == 0u,
		       "an FRL start leaves the DIG back end off");
		h.hw.activeFramePeriodUs = 16667ULL;
		h.hw.mmioTrace.clear();
		const auto res = h.start(k4k60, false, &frl);
		const uint32_t beCntl = h.reg(2u, rdna4modeset::kSeg2Dig0BeCntl + be);
		expect(res.status == HdmiSwitchStatus::Ok &&
		       (h.reg(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u) & 0x711u) == 0x111u &&
		       (h.reg(2u, rdna4modeset::kSeg2Dig0BeClkCntl + be) & 0x10u) != 0u &&
		       (h.reg(2u, rdna4modeset::kSeg2Dig0BeEnCntl + be) & 1u) == 1u &&
		       (beCntl & 0x7f00u) == 0x200u && (beCntl >> 28) == h.route.hpd,
		       "changing an FRL-started head to TMDS enables the DIG back end");
		size_t dmub = 0u, symOn = SIZE_MAX, beOn = SIZE_MAX, lastDmub = 0u;
		for (const auto &a : h.hw.mmioTrace) {
			if (a.segIdx == FakeHdmiHw::kTraceDmub) lastDmub = dmub;
			if (a.isWrite && a.segIdx == 1u && a.off == rdna4modeset::kSeg1SymClkAClkEn + 1u &&
			    (a.val & 1u) != 0u && symOn == SIZE_MAX) symOn = dmub;
			if (a.isWrite && a.segIdx == 2u && a.off == rdna4modeset::kSeg2Dig0BeEnCntl + be &&
			    beOn == SIZE_MAX) beOn = dmub;
			++dmub;
		}
		expect(beOn < lastDmub && symOn != SIZE_MAX && symOn > lastDmub,
		       "the back end is bound on REFCLK and moves to the PHY clock after the PHY is on");
		expect(h.stop(false) && (h.reg(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u) & 0x11u) == 0u,
		       "the TMDS teardown turns that head off again");
	}
	{
		SecondaryHead h;
		(void)h.start(k4k120, true);
		h.hw.activeFramePeriodUs = 16667ULL;
		h.hw.failOtgEnable = true;
		const auto res = h.start(k4k60, false, &frl);
		expect(res.status != HdmiSwitchStatus::Ok && res.activeTransport == HdmiTransport::HdmiFrl &&
		       (h.reg(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u) & 1u) == 0u &&
		       (h.reg(2u, rdna4modeset::kSeg2Dig0BeEnCntl + be) & 1u) == 0u,
		       "a failed change puts the DIG back end back to off");
	}
}

struct TeardownStep {
	uint32_t write;
	uint32_t seg;
	uint32_t off;
	uint32_t val;
};

// Secondary TMDS teardown releases VTG/OPP/OPTC/OTG/DTO/DCCG symmetrically with DP.
// Segment 0x11 is the PHY-off call.
const TeardownStep kTmdsTeardown[] = {
	{ 0, 0x2, 0x21bf, 0x00000000 },
	{ 1, 0x2, 0x21bf, 0x0010001c },
	{ 0, 0x2, 0x1bc3, 0x00000000 },
	{ 1, 0x2, 0x1bc3, 0x00010200 },
	{ 0, 0x2, 0x1bc3, 0x00000000 },
	{ 0, 0x2, 0x0531, 0x00000000 },
	{ 1, 0x2, 0x0531, 0x08c70001 },
	{ 0, 0x2, 0x18e6, 0x00000000 },
	{ 1, 0x2, 0x18e6, 0x00000000 },
	{ 0, 0x2, 0x1c04, 0x00000000 },
	{ 1, 0x2, 0x1c04, 0x00000100 },
	{ 1, 0x2, 0x1adb, 0xffff0000 },
	{ 0, 0x2, 0x1ae0, 0x00000000 },
	{ 1, 0x2, 0x1ae0, 0x00000004 },
	{ 0, 0x1, 0x0084, 0x00000000 },
	{ 1, 0x1, 0x0084, 0x00000000 },
	{ 1, 0x1, 0x0085, 0x00000000 },
	{ 1, 0x1, 0x0086, 0x00000000 },
	{ 0, 0x1, 0x0068, 0x00000000 },
	{ 1, 0x1, 0x0068, 0x00000006 },
	{ 0, 0x2, 0x005a, 0x00000000 },
	{ 1, 0x2, 0x005a, 0x00000000 },
	{ 0, 0x1, 0x0069, 0x00000000 },
	{ 1, 0x1, 0x0069, 0x02080000 },
	{ 0, 0x2, 0x21b9, 0x00000000 },
	{ 1, 0x2, 0x21b9, 0x00000000 },
	{ 0, 0x2, 0x21b8, 0x00000000 },
	{ 1, 0x2, 0x21b8, 0x00000003 },
	{ 0, 0x2, 0x1f0e, 0x00000000 },
	{ 1, 0x2, 0x1f0e, 0x00000000 },
	{ 0, 0x2, 0x21e0, 0x00000000 },
	{ 1, 0x2, 0x21e0, 0x10000000 },
	{ 0, 0x2, 0x21e1, 0x00000000 },
	{ 1, 0x2, 0x21e1, 0x00000000 },
	{ 0, 0x2, 0x21df, 0x00000000 },
	{ 1, 0x2, 0x21df, 0x00000003 },
	{ 1, 0x11, 0x0002, 0x00000400 },
	{ 0, 0x1, 0x00a1, 0x00000000 },
	{ 1, 0x1, 0x00a1, 0x00000001 },
	{ 0, 0x1, 0x00a1, 0x00000000 },
	{ 1, 0x1, 0x00a1, 0x00000000 },
};

const TeardownStep kDpTeardown[] = {
	{ 0, 0x2, 0x2246, 0x00000000 },
	{ 1, 0x2, 0x2246, 0x00000000 },
	{ 0, 0x2, 0x21bf, 0x00000000 },
	{ 1, 0x2, 0x21bf, 0x0010001c },
	{ 0, 0x2, 0x2247, 0x00000000 },
	{ 1, 0x2, 0x2247, 0x00000000 },
	{ 0, 0x2, 0x1bc3, 0x00000000 },
	{ 1, 0x2, 0x1bc3, 0x00010200 },
	{ 0, 0x2, 0x1bc3, 0x00000000 },
	{ 0, 0x2, 0x0531, 0x00000000 },
	{ 1, 0x2, 0x0531, 0x08c70001 },
	{ 0, 0x2, 0x18e6, 0x00000000 },
	{ 1, 0x2, 0x18e6, 0x00000000 },
	{ 0, 0x2, 0x1c04, 0x00000000 },
	{ 1, 0x2, 0x1c04, 0x00000100 },
	{ 1, 0x2, 0x1adb, 0xffff0000 },
	{ 0, 0x2, 0x1ae0, 0x00000000 },
	{ 1, 0x2, 0x1ae0, 0x00000004 },
	{ 0, 0x1, 0x0084, 0x00000000 },
	{ 1, 0x1, 0x0084, 0x00000000 },
	{ 1, 0x1, 0x0085, 0x00000000 },
	{ 1, 0x1, 0x0086, 0x00000000 },
	{ 0, 0x1, 0x0068, 0x00000000 },
	{ 1, 0x1, 0x0068, 0x00000006 },
	{ 0, 0x2, 0x005a, 0x00000000 },
	{ 1, 0x2, 0x005a, 0x00000000 },
	{ 0, 0x1, 0x0069, 0x00000000 },
	{ 1, 0x1, 0x0069, 0x02080000 },
	{ 0, 0x2, 0x21b9, 0x00000000 },
	{ 1, 0x2, 0x21b9, 0x00000000 },
	{ 0, 0x2, 0x21b8, 0x00000000 },
	{ 1, 0x2, 0x21b8, 0x00000003 },
	{ 0, 0x2, 0x1f0e, 0x00000000 },
	{ 1, 0x2, 0x1f0e, 0x00000000 },
	{ 0, 0x2, 0x21e0, 0x00000000 },
	{ 1, 0x2, 0x21e0, 0x10000000 },
	{ 0, 0x2, 0x21e1, 0x00000000 },
	{ 1, 0x2, 0x21e1, 0x00000000 },
	{ 0, 0x2, 0x21df, 0x00000000 },
	{ 1, 0x2, 0x21df, 0x00000003 },
	{ 1, 0x11, 0x0002, 0x0000041e },
	{ 0, 0x1, 0x00a1, 0x00000000 },
	{ 1, 0x1, 0x00a1, 0x00000001 },
	{ 0, 0x1, 0x00a1, 0x00000000 },
	{ 1, 0x1, 0x00a1, 0x00000000 },
};

void test_secondary_tmds_and_dp_teardown_unchanged() {
	const auto same = [](const SecondaryHead &h, const TeardownStep *want, size_t count) {
		if (h.hw.mmioTrace.size() != count) return false;
		for (size_t i = 0u; i < count; ++i) {
			const auto &a = h.hw.mmioTrace[i];
			if (a.isWrite != (want[i].write != 0u) || a.segIdx != want[i].seg || a.off != want[i].off ||
			    a.val != want[i].val) return false;
		}
		return true;
	};
	SecondaryHead tmds;
	tmds.hw.activeFramePeriodUs = 16667ULL;
	(void)tmds.start(k4k60, false);
	expect(tmds.stop(false) && same(tmds, kTmdsTeardown, sizeof(kTmdsTeardown) / sizeof(kTmdsTeardown[0])),
	       "TMDS secondary teardown sequence is unchanged");

	SecondaryHead dp;
	dp.hw.activeFramePeriodUs = 16667ULL;
	(void)dp.start(k4k60, false);
	dp.route.isDp = true;
	expect(dp.stop(false) && same(dp, kDpTeardown, sizeof(kDpTeardown) / sizeof(kDpTeardown[0])),
	       "DisplayPort secondary teardown sequence is unchanged");
}

void test_hdmi_frl_odm_crb_commit_and_rollback_recovery() {
	using namespace rdna4hdmi;

	const uint32_t seg2 = FakeHdmiHw::segBase(2u);
	const uint32_t seg3 = FakeHdmiHw::segBase(3u);
	const HdmiRoute route { 0u, 2u, 2u, 2u, 2u, 2u };
	const auto t4k60  = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t4k120 = make_timing(3840u, 2160u, 560u, 90u, 1188000000ULL);
	const auto t4k160 = make_timing(3840u, 2160u, 80u, 172u, 1462630000ULL);

	rdna4hdmiauto::HdmiSinkCaps sink = make_hdmi21_caps(5u, 600000u); // up to 4x10G
	sink.dsc12Supported = true;
	sink.dsc10bpc = true;
	sink.dscMaxFrlRateCode = 5u;
	sink.dscMaxSlicesCode = 4u; // 8 slices @ 340 MHz/slice -> 4K160 requires Dual-DSC 2:1 ODM
	sink.dscTotalChunkKBytesValid = true;
	sink.dscTotalChunkKBytes = 30u;
	const auto scdc = make_scdc_ok();

	auto planOdm = plan_hdmi_mode(t4k160, sink, scdc, 10u, false, true, 0u, /*allowDualDsc=*/true, 1200000u);
	expect(planOdm.status == HdmiPlanStatus::Ok && planOdm.transport == HdmiTransport::HdmiFrl &&
	       planOdm.useDsc && planOdm.dscDualEngine && planOdm.dscSlicesH == 8u,
	       "4K160 10bpc plans HDMI 2.1 FRL 2:1 ODM Dual-DSC");

	auto planSingle120 = plan_hdmi_mode(t4k120, sink, scdc, 8u, false, true, 0u, /*allowDualDsc=*/true, 1200000u);
	expect(planSingle120.status == HdmiPlanStatus::Ok && planSingle120.transport == HdmiTransport::HdmiFrl &&
	       !planSingle120.useDsc && !planSingle120.dscDualEngine,
	       "4K120 8bpc plans single-pipe uncompressed HDMI 2.1 FRL");

	auto seedActiveFrl60 = [&](FakeHdmiHw &hw, uint32_t det0Segs) {
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.seed_resize_pipe(0u, 3840u, 2160u, 3840u, det0Segs, 1u, route.otg);
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0Control] = 0x00010001u |
		                                                (DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT);
		hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + route.otg] = (1u << 31);
		hw.regs[seg2 + rdna4modeset::kSeg2Hubp0ClkCntl] = rdna4modeset::kHubpClkEnableBit;
		hw.regs[seg2 + 0x05f4u] = 0u; // HUBP0 unblanked
		hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control] = 0u;
		hw.regs[seg2 + rdna4modeset::kSeg2OptcMemCfg] = 0u;
		// Seed active Seg3 HPO HDMI 2.1 FRL stream (4K60 10bpc uncompressed).
		hw.regs[seg3 + DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL] =
		    DCN41_HDMI_SE_CLK_EN_MASK | DCN41_HDMI_SE_CLK_ON_DISPCLK_MASK | DCN41_HDMI_SE_CLK_ON_HDMISTREAMCLK_MASK;
		hw.regs[seg3 + DCN41_SEG3_HDMI_STREAM_ENC_INPUT_MUX_CTRL] = route.otg;
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_H_ACTIVE_BLANK] = (3840u) | (560u << 16);
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_HC_ACTIVE_BLANK] = 0u;
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_MODE] = 0u;
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_PACKET_CONTROL] = 16u;
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT] =
		    DCN41_HDMI_TB_PF_DEEP_COLOR_EN_MASK | (1u << DCN41_HDMI_TB_PF_DEEP_COLOR_DEPTH_SHIFT);
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_VBI_PACKET_CONTROL1] =
		    DCN41_HDMI_TB_VBI1_GC_SEND_MASK | DCN41_HDMI_TB_VBI1_GC_CONT_MASK;
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_CONTROL] = DCN41_HDMI_TB_CTRL_EN_MASK;
		hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_GC_CONTROL] = 0u;
		hw.regs[seg3 + DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0] = DCN41_HDMI_SE_FIFO_ENABLE_MASK;
	};

	rdna4dml::PipeHubpRegs hubp0 {}, hubp1 {};
	hubp0.valid = true;
	hubp1.valid = true;
	rdna4det::HubpTtuTiming ttu0 {}, ttu1 {};
	rdna4modeset::ModeGeometry odmGeom {};
	odmGeom.enableResize = true;
	odmGeom.allowOdmCombine = true;
	odmGeom.pitchPixels = 3840u;
	odmGeom.dchubRefClkKhz = 50000u;
	odmGeom.compbufSegs = 1u;
	odmGeom.detSegsPrimary = 10u;
	odmGeom.detSegsPartner = 10u;
	odmGeom.hubpRegsPrimary = &hubp0;
	odmGeom.hubpRegsPartner = &hubp1;
	odmGeom.ttuPrimary = &ttu0;
	odmGeom.ttuPartner = &ttu1;

	HdmiPriorLink priorFrl60 {};
	priorFrl60.transport = HdmiTransport::HdmiFrl;
	priorFrl60.pixelClockKhz = 594000u;
	priorFrl60.bpc = 10u;
	priorFrl60.frlRate = FrlRate::R4x6;
	priorFrl60.scdcPresent = true;
	priorFrl60.odmCombined = false;
	priorFrl60.pixelEncoding = HdmiPixelEncoding::Rgb444;
	AviInfoParams avi {};

	// 1. Primary HDMI 2.1 FRL 2:1 ODM CRB commit with power-gated partner DOMAIN1_PG:
	//    must ungate DOMAIN1_PG, wire OPTC_MEM_CFG -> OPTC_DATA_SOURCE_SELECT -> VTG_ENABLE -> OTG_ENABLE
	//    BEFORE program_multi_pipe_det(), and commit DET0=10 / DET1=10 / COMPBUF=1 cleanly.
	{
		FakeHdmiHw hw {};
		seedActiveFrl60(hw, 20u);
		hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + 1u * 2u] = (2u << 30); // DOMAIN1 power-gated OFF
		hw.strictCrbHw = true;
		hw.activeFramePeriodUs = 6250ULL;
		hw.frlScript = { { 0x00u, 0x00u } };

		HdmiModePlan p = planOdm;
		p.geom = &odmGeom;
		const auto res = switch_hdmi_mode(hw.iface(), route, t4k160, p, priorFrl60, avi);
		const uint32_t det0 = hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 0u];
		const uint32_t det1 = hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 1u];
		const uint32_t pg1  = hw.regs[seg2 + rdna4hdmiauto::kSeg2Domain0PgStatus + 1u * 2u];
		expect(res.status == HdmiSwitchStatus::Ok && !res.rolledBack &&
		       res.resized && res.odmCombined && res.partnerPipe == 1u &&
		       !hw.sawHazard && !hw.sawDisallowed &&
		       (pg1 & rdna4det::kDomainPgPwrStatusMask) == 0u &&
		       ((det0 & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 10u &&
		       ((det1 & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 10u,
		       "HDMI 2.1 FRL 2:1 ODM ungates partner DOMAIN_PG, wires OPTC/VTG/OTG before CRB, and commits DET0/DET1");
	}

	// 2. Injected ResizeCrbCommit (crb=4, kPollTimeout) failure on 2:1 ODM FRL->FRL switch:
	//    rollback must unblank DPG0, restore 1-segment OPTC0_DATA_SOURCE_SELECT/MEM_CFG,
	//    restore DET0=20/DET1=0 BEFORE disabling partner pipe 1, restore & re-enable HPO FRL stream,
	//    AND a subsequent single-pipe 4K120 FRL resize must succeed cleanly.
	{
		FakeHdmiHw hw {};
		seedActiveFrl60(hw, 20u);
		const uint32_t priorPixFmt = hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT];
		hw.strictCrbHw = true;
		hw.failNextDetGrowOnce = true;
		hw.activeFramePeriodUs = 6250ULL;
		hw.frlScript = { { 0x00u, 0x00u } };

		HdmiModePlan p = planOdm;
		p.geom = &odmGeom;
		const auto resFail = switch_hdmi_mode(hw.iface(), route, t4k160, p, priorFrl60, avi);
		const uint32_t optcSrcAfter = hw.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel];
		const uint32_t optcMemAfter = hw.regs[seg2 + rdna4modeset::kSeg2OptcMemCfg];
		const uint32_t dpg0After    = hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control];
		const uint32_t dpg1After    = hw.regs[seg2 + rdna4modeset::kSeg2Dpg0Control + rdna4modeset::kSeg2DpgStride];
		const uint32_t hubp1Cntl    = hw.regs[seg2 + 0x05f4u + rdna4modeset::kSeg2HubpStride];
		const uint32_t hubp1Clk     = hw.regs[seg2 + rdna4modeset::kSeg2Hubp0ClkCntl + rdna4modeset::kSeg2HubpStride];
		const uint32_t opp1Ctrl     = hw.regs[seg2 + rdna4modeset::kSeg2OppPipe0Control + rdna4modeset::kSeg2OppPipeStride];
		const uint32_t det0After    = hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 0u];
		const uint32_t det1After    = hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 1u];
		const uint32_t tbCtrlAfter  = hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_CONTROL];
		const uint32_t fifoAfter    = hw.regs[seg3 + DCN41_SEG3_HDMI_STREAM_ENC_FIFO_CTRL0];
		const uint32_t gcAfter      = hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_GC_CONTROL];
		const uint32_t pixFmtAfter  = hw.regs[seg3 + DCN41_SEG3_HDMI_TB_ENC_PIXEL_FORMAT];

		expect(resFail.status == HdmiSwitchStatus::ResizeFailed &&
		       resFail.failSubstage == HdmiFailSubstage::ResizeCrbCommit &&
		       resFail.crbStatus == rdna4det::kPollTimeout &&
		       resFail.diagReg != 0u &&
		       resFail.rolledBack &&
		       !resFail.odmCombined &&
		       !resFail.dscConfigured &&
		       dpg0After == 0u &&
		       dpg1After == 0u &&
		       (optcSrcAfter & 3u) == rdna4modeset::kOptcNumSeg1 &&
		       ((optcSrcAfter >> 16u) & 0xFu) == 0u &&
		       ((optcSrcAfter >> 20u) & 0xFu) == rdna4modeset::kOptcSegSrcNone &&
		       optcMemAfter == 0u &&
		       (hubp1Cntl & rdna4modeset::kHubpBlankEnBit) != 0u &&
		       (hubp1Clk & rdna4modeset::kHubpClkEnableBit) == 0u &&
		       (opp1Ctrl & rdna4modeset::kOppPipeClockEnableBit) == 0u &&
		       ((det0After & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 20u &&
		       ((det1After & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 0u &&
		       (tbCtrlAfter & DCN41_HDMI_TB_CTRL_EN_MASK) != 0u &&
		       (fifoAfter & DCN41_HDMI_SE_FIFO_ENABLE_MASK) != 0u &&
		       gcAfter == 0u &&
		       pixFmtAfter == priorPixFmt,
		       "ResizeCrbCommit (crb=4) rollback unblanks DPG0, restores 1-seg OPTC/CRB, disables partner pipe 1, and re-enables HPO FRL stream");

		// Subsequent single-pipe 4K120 FRL resize on the same hardware must succeed cleanly.
		rdna4modeset::ModeGeometry singleGeom {};
		singleGeom.enableResize = true;
		singleGeom.allowOdmCombine = false;
		singleGeom.pitchPixels = 3840u;
		singleGeom.dchubRefClkKhz = 50000u;
		singleGeom.compbufSegs = 1u;
		singleGeom.detSegsPrimary = 20u;
		singleGeom.hubpRegsPrimary = &hubp0;
		singleGeom.ttuPrimary = &ttu0;

		hw.activeFramePeriodUs = 8333ULL; // 120 Hz
		hw.frlStepCursor = 0u;
		hw.frlScript = { { 0x00u, 0x00u } };
		HdmiModePlan p120 = planSingle120;
		p120.geom = &singleGeom;
		const auto res120 = switch_hdmi_mode(hw.iface(), route, t4k120, p120, priorFrl60, avi);
		const uint32_t src120  = hw.regs[seg2 + rdna4modeset::kSeg2OptcDataSrcSel];
		const uint32_t det0120 = hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 0u];
		const uint32_t det1120 = hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 1u];
		expect(res120.status == HdmiSwitchStatus::Ok && !res120.rolledBack &&
		       res120.resized && !res120.odmCombined &&
		       (src120 & 3u) == rdna4modeset::kOptcNumSeg1 &&
		       ((src120 >> 16u) & 0xFu) == 0u &&
		       ((det0120 & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 20u &&
		       ((det1120 & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 0u,
		       "subsequent single-pipe 4K120 HDMI 2.1 FRL resize succeeds cleanly after 2:1 ODM CRB rollback");
	}
}

void test_uefi_hdmi_prior_hydration_global_sync_and_single_pipe_optc_width() {
	using namespace rdna4hdmi;
	const auto t4k60 = make_timing(3840u, 2160u, 560u, 90u, 594000000ULL);
	const auto t1080p60 = make_timing(1920u, 1080u, 280u, 45u, 148500000ULL);
	const rdna4hdmiauto::HdmiSinkCaps tvCaps = make_hdmi21_caps(/*maxFrlCode=*/0u, /*maxTmdsKhz=*/600000u);
	const rdna4hdmiauto::ScdcProbe scdc = make_scdc_ok();
	HdmiRoute route { 0u, 3u, 3u, 3u, 3u, 3u };
	AviInfoParams avi {};
	avi.encoding = HdmiPixelEncoding::Rgb444;
	avi.colorimetry = HdmiColorimetry::DefaultSrgb;
	avi.quantRange = HdmiQuantRange::Full;
	const uint32_t seg2 = FakeHdmiHw::segBase(2u);

	// 1. Hydrating boot HdmiPriorLink from live UEFI DIG_HDMI_CONTROL (4K60 8-bpc scrambled 1/40)
	//    allows rollback() to restore the real 594 MHz PHY clock and SCDC 0x03 instead of
	//    skipping PHY restore or lying rolledBack=true.
	{
		HdmiPriorLink uninitPrior {};
		uninitPrior.transport = HdmiTransport::HdmiTmds;
		uninitPrior.pixelClockKhz = 0u;
		uninitPrior.bpc = 0u;

		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.forceUnderflow = true;
		hw.forcedUnderflowBits = 0x00000400u;
		const HdmiModePlan p1080 = plan_hdmi_mode(t1080p60, tvCaps, scdc, 8u, false, false);
		const auto rUninit = switch_hdmi_mode(hw.iface(), route, t1080p60, p1080, uninitPrior, avi);
		expect(rUninit.status == HdmiSwitchStatus::Underflow && !rUninit.rolledBack,
		       "TMDS rollback with unknown prior.pixelClockKhz=0 never lies rolledBack=true");

		HdmiPriorLink hydrated = uninitPrior;
		const uint32_t liveHdmiCtrl = hw.regs[seg2 + kSeg2Dig0HdmiControl + route.dig * rdna4modeset::kSeg2DigStride];
		hydrate_boot_hdmi_prior(hydrated, 594000u, liveHdmiCtrl, /*scdcPresent=*/true, /*odmCombined=*/false);
		expect(hydrated.pixelClockKhz == 594000u && hydrated.bpc == 8u &&
		       hydrated.scdcTmdsConfig == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40) &&
		       hydrated.scdcPresent,
		       "hydrate_boot_hdmi_prior populates live 594MHz 8bpc scrambling+1/40 SCDC state");

		FakeHdmiHw hw2 {};
		hw2.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw2.forceUnderflow = true;
		hw2.forcedUnderflowBits = 0x00000400u;
		const auto rHydrated = switch_hdmi_mode(hw2.iface(), route, t1080p60, p1080, hydrated, avi);
		expect(rHydrated.status == HdmiSwitchStatus::Underflow && rHydrated.rolledBack &&
		       hw2.scdc[kScdcTmdsConfig] == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40),
		       "hydrated boot HdmiPriorLink restores TMDS PHY clock and SCDC 0x03 on rollback");
	}

	// 2. Non-resize same-timing switch preserves UEFI/DML calibrated VSTARTUP/VUPDATE/VREADY/VTG
	//    instead of clobbering them with computeTimingRegs() fallback defaults.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t1080p60);
		const uint32_t otgOff = route.otg * rdna4modeset::kSeg2OtgStride;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + otgOff] = 14u;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0VUpdate + otgOff] = 0x00280111u;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0VReady + otgOff] = 0x00000099u;
		hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + route.otg] = (1u << 31) | (1121u << 16) | 3u;

		HdmiPriorLink prior {};
		prior.transport = HdmiTransport::HdmiTmds;
		prior.pixelClockKhz = 148500u;
		prior.bpc = 8u;
		prior.scdcPresent = true;
		const HdmiModePlan p1080_10 = plan_hdmi_mode(t1080p60, tvCaps, scdc, 10u, false, false);
		const auto rKeep = switch_hdmi_mode(hw.iface(), route, t1080p60, p1080_10, prior, avi);
		expect(rKeep.status == HdmiSwitchStatus::Ok && !rKeep.resized &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VStartup + otgOff] == 14u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VUpdate + otgOff] == 0x00280111u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Otg0VReady + otgOff] == 0x00000099u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Vtg0Control + route.otg] == ((1u << 31) | (1121u << 16) | 3u),
		       "same-timing non-resize HDMI switch preserves live VSTARTUP/VUPDATE/VREADY/VTG");
	}

	// 3. Single-pipe TMDS resize from UEFI 4K+2x DSCL (and stale 2px/clk OTG_H_TIMING_DIV_MODE)
	//    to 1920x1080 updates OPTC_WIDTH_CONTROL to 1920, clears OTG_H_TIMING_DIV_MODE to 0,
	//    and resets DSCL to 1:1 bypass.
	{
		FakeHdmiHw hw {};
		hw.init_active_route(route.otg, route.dig, route.link, t4k60);
		hw.seed_resize_pipe(0u, 1920u, 1080u, 1920u, /*detSegs=*/9u, /*compbufSegs=*/1u, route.otg);
		const uint32_t odmOff = route.otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t otgOff = route.otg * rdna4modeset::kSeg2OtgStride;
		hw.regs[seg2 + rdna4modeset::kSeg2OptcWidthCtrl + odmOff] = 3840u;
		hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otgOff] = 1u; // stale UEFI 2px/clk div_mode
		hw.regs[seg2 + rdna4modeset::kSeg2Dscl0SclMode] = 1u;
		hw.regs[seg2 + rdna4modeset::kSeg2Dscl0RecoutSize] = (2160u << 16) | 3840u;

		rdna4dml::PipeHubpRegs hubp0 {};
		hubp0.valid = true;
		rdna4det::HubpTtuTiming ttu0 {};
		rdna4dml::GlobalSync gs {};
		gs.vstartupLines = 15u;
		gs.vupdateOffsetPixels = 200u;
		gs.vupdateWidthPixels = 80u;
		gs.vreadyOffsetPixels = 160u;

		rdna4modeset::ModeGeometry geom {};
		geom.enableResize = true;
		geom.allowOdmCombine = false;
		geom.pitchPixels = 1920u;
		geom.dchubRefClkKhz = 50000u;
		geom.compbufSegs = 4u;
		geom.detSegsPrimary = 9u;
		geom.hubpRegsPrimary = &hubp0;
		geom.ttuPrimary = &ttu0;
		geom.globalSync = &gs;

		HdmiPriorLink prior {};
		prior.transport = HdmiTransport::HdmiTmds;
		prior.pixelClockKhz = 594000u;
		prior.bpc = 8u;
		prior.scdcTmdsConfig = kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40;
		prior.scdcPresent = true;

		HdmiModePlan p1080 = plan_hdmi_mode(t1080p60, tvCaps, scdc, 10u, false, false);
		p1080.geom = &geom;
		const auto rResize = switch_hdmi_mode(hw.iface(), route, t1080p60, p1080, prior, avi);
		expect(rResize.status == HdmiSwitchStatus::Ok && rResize.resized && !rResize.odmCombined &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2OptcWidthCtrl + odmOff] & 0x1FFFu) == 1920u &&
		       (hw.regs[seg2 + rdna4modeset::kSeg2Otg0HTimingCntl + otgOff] &
		        rdna4modeset::kOtgHDivModeMask) == 0u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Dscl0SclMode] == 0u &&
		       hw.regs[seg2 + rdna4modeset::kSeg2Dscl0RecoutSize] == ((1080u << 16) | 1920u),
		       "single-pipe TMDS resize from UEFI 4K+DSCL to 1080p updates OPTC_WIDTH_CONTROL, clears OTG_H_TIMING_DIV_MODE, and resets DSCL bypass");

		// 3b. Single-pipe HDMI 1080p resize with DML2.1 minimum DET=2 and COMPBUF=19 commits cleanly.
		geom.compbufSegs = 19u;
		geom.detSegsPrimary = 2u;
		const auto rMinDet = switch_hdmi_mode(hw.iface(), route, t1080p60, p1080, prior, avi);
		expect(rMinDet.status == HdmiSwitchStatus::Ok && rMinDet.resized && !rMinDet.odmCombined &&
		       (hw.regs[seg2 + rdna4det::kSeg2Det0Ctrl + 0u] & rdna4det::kDetSizeMask) == 2u &&
		       (hw.regs[seg2 + rdna4det::kSeg2CompbufCtrl] & rdna4det::kDetSizeMask) == 19u,
		       "single-pipe HDMI resize accepts legal DML2.1 2-segment DET floor with COMPBUF=19");
	}

	// 4. hydrate_boot_hdmi_prior() detects live UEFI YCbCr 4:2:0 from OPTC_DATA_FORMAT_CONTROL
	//    and infers scdcPresent=true from active DIG_HDMI_CONTROL scrambling/1:40 bits even when
	//    early boot SCDC I2C probe was false.
	{
		HdmiPriorLink prior {};
		prior.transport = HdmiTransport::HdmiTmds;
		const uint32_t liveHdmiCtrl = kHdmiCtrlScrambleEnBit | kHdmiCtrlClkRatio40Bit;
		hydrate_boot_hdmi_prior(prior, 594000u, liveHdmiCtrl, /*scdcPresent=*/false,
		                        /*odmCombined=*/false, /*liveOptcDataFmt=*/2u);
		expect(prior.pixelEncoding == HdmiPixelEncoding::YCbCr420 &&
		       prior.scdcPresent &&
		       prior.scdcTmdsConfig == (kScdcTmdsScrambleEn | kScdcTmdsBitClkRatio40) &&
		       prior.pixelClockKhz == 594000u && prior.bpc == 8u,
		       "hydrate_boot_hdmi_prior detects live YCbCr 4:2:0 and infers scdcPresent from DIG_HDMI_CONTROL");
	}
}

void test_quiesce_hdmi_frl_for_shutdown() {
	using namespace rdna4hdmi;
	FakeHdmiHw f {};
	f.otgIdx = 0u;
	f.digIdx = 2u;
	f.linkIdx = 2u;
	HdmiRoute route {};
	route.otg     = 0u;
	route.dig     = 2u;
	route.link    = 2u;
	route.hpd     = 2u;
	route.ddcLine = 2u;

	const uint32_t seg1 = FakeHdmiHw::segBase(1u);
	const uint32_t seg2 = FakeHdmiHw::segBase(2u);
	const uint32_t otgOff = route.otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t muxReg = DCN41_SEG2_PHY_MUX0_CONTROL + route.link * DCN41_SEG2_PHY_MUX_STRIDE;

	// 1. Live TMDS (DIO) link: no-op, does not stop OTG or touch SCDC/PHY.
	f.regs[seg2 + rdna4modeset::kSeg2Otg0Control + otgOff] = 0x00010001u;
	f.regs[seg2 + muxReg] = DCN41_PHY_MUX_ENC_TYPE_DIG;
	f.scdc[kScdcConfig1] = 0x06u;
	expect(quiesce_hdmi_frl_for_shutdown(f.iface(), route),
	       "quiesce_hdmi_frl_for_shutdown returns true no-op on DIO TMDS link");
	expect((f.regs[seg2 + rdna4modeset::kSeg2Otg0Control + otgOff] & 1u) == 1u &&
	       f.scdc[kScdcConfig1] == 0x06u && f.phyActions.empty(),
	       "DIO TMDS shutdown leaves OTG, SCDC, and FRL PHY untouched");

	// 2. Live HPO HDMI 2.1 FRL link: clears SCDC Config1 + TMDS_Config, stops OTG and restores
	//    OTG_OUT_MUX to DIO, disables FRL PHY/clocks, and clears DP_DTO + DTBCLK_P.
	f.regs[seg2 + rdna4modeset::kSeg2Otg0Control + otgOff] =
	    0x00010001u | (DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT);
	f.regs[seg2 + muxReg] = DCN41_PHY_MUX_ENC_TYPE_HDMI_FRL;
	f.regs[seg1 + rdna4modeset::kSeg1Otg0PixRateCntl] = 0x00001090u;
	f.regs[seg1 + rdna4modeset::kSeg1DpDto0Phase] = 1188000u;
	f.regs[seg1 + rdna4modeset::kSeg1DpDto0Modulo] = 720000u;
	f.regs[seg1 + rdna4hdmiauto::kSeg1DtbclkPCntl] = 0x00000007u;
	f.scdc[kScdcConfig1] = 0x06u;
	f.scdc[kScdcTmdsConfig] = 0x03u;

	expect(quiesce_hdmi_frl_for_shutdown(f.iface(), route),
	       "quiesce_hdmi_frl_for_shutdown succeeds on active HPO FRL link");
	expect(f.scdc[kScdcConfig1] == 0x00u && f.scdc[kScdcTmdsConfig] == 0x00u,
	       "shutdown FRL quiesce clears sink SCDC Config_1 and TMDS_Config");
	const uint32_t otgAfter = f.regs[seg2 + rdna4modeset::kSeg2Otg0Control + otgOff];
	expect((otgAfter & 0x10001u) == 0u &&
	       ((otgAfter & DCN41_OTG_OUT_MUX_MASK) >> DCN41_OTG_OUT_MUX_SHIFT) == DCN41_OTG_OUT_MUX_DIO,
	       "shutdown FRL quiesce stops OTG and restores OTG_OUT_MUX to DIO");
	expect(f.phyActions.size() == 1u && f.phyActions[0] == 0u &&
	       (f.regs[seg1 + rdna4modeset::kSeg1Otg0PixRateCntl] & 0x1090u) == 0u &&
	       f.regs[seg1 + rdna4modeset::kSeg1DpDto0Phase] == 0u &&
	       f.regs[seg1 + rdna4modeset::kSeg1DpDto0Modulo] == 0u &&
	       (f.regs[seg1 + rdna4hdmiauto::kSeg1DtbclkPCntl] & 0x7u) == 0u,
	       "shutdown FRL quiesce disables FRL PHY and clears DP_DTO and DTBCLK_P");
}

void test_secondary_frl_dsc_odm_teardown_order_and_pg_guard() {
	using namespace rdna4hdmi;
	using rdna4hdmifrl::SecondaryFrlOff;

	// 1. Secondary HDMI FRL + DSC + 2:1 ODM teardown must stop CVTEM EMP, HPO stream, and OTG
	//    strictly BEFORE disabling OPTC DSC / DSCC / DSCCLK / OTG_H_TIMING_CNTL / partner OPP,
	//    and strictly BEFORE gating off OTG_CLK_CTRL / DCCG_GATE_DISABLE3/5.
	{
		SecondaryHead h;
		expect(h.start(k4k120, true).status == HdmiSwitchStatus::Ok,
		       "secondary FRL bringup succeeds before DSC/ODM unplug test");
		const uint32_t otg1Off = 1u * rdna4modeset::kSeg2OtgStride;
		const uint32_t odm1Off = 1u * rdna4modeset::kSeg2OdmStride;
		h.reg(2u, rdna4modeset::kSeg2OptcDataFmt + odm1Off) = (1u << 4);
		h.reg(2u, rdna4modeset::kSeg2Otg0VSyncACntl + otg1Off) = (1u << 8);
		h.reg(2u, rdna4modeset::kSeg2Otg0HTimingCntl + otg1Off) = 1u;
		h.reg(2u, rdna4modeset::kSeg2Dscrm0Forward + 1u) = 1u;
		h.reg(2u, rdna4modeset::kSeg2Dscrm0Forward + 2u) = 1u;
		h.reg(2u, rdna4modeset::kSeg2DscTop0Ctrl + 1u * rdna4modeset::kSeg2DscStride) = 1u;
		h.reg(2u, rdna4modeset::kSeg2DscTop0Ctrl + 2u * rdna4modeset::kSeg2DscStride) = 1u;
		h.reg(1u, rdna4modeset::kSeg1DscClkDtoCtrl) = (1u << 1) | (1u << 2);
		h.reg(2u, rdna4hdmiauto::kSeg2OppPipe0Control + 2u * rdna4hdmiauto::kSeg2OppPipeStride) = 1u;
		h.reg(2u, rdna4hdmiauto::kSeg2DccgGateDisable3) = rdna4hdmiauto::dccg_gate_disable3_mask(1u);
		h.reg(1u, rdna4hdmiauto::kSeg1DccgGateDisable5) = (1u << 1);
		h.reg(3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0) = 0x33330000u;

		SecondaryFrlOff out {};
		expect(h.stop(true, &out, /*dscEnabled=*/true, /*dscPriPipe=*/1u, /*dscPartnerPipe=*/2u) &&
		       out == SecondaryFrlOff::Off,
		       "secondary FRL+DSC+ODM teardown succeeds");

		const size_t empIdx    = h.writeIndex(3u, DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL0);
		const size_t streamIdx = h.writeIndex(3u, DCN41_SEG3_HDMI_STREAM_ENC_CLOCK_CONTROL);
		const size_t otgIdx    = h.writeIndex(2u, rdna4modeset::kSeg2Otg0Control + otg1Off);
		const size_t optcDsc   = h.writeIndex(2u, rdna4modeset::kSeg2OptcDataFmt + odm1Off);
		const size_t dscClkIdx = h.writeIndex(1u, rdna4modeset::kSeg1DscClkDtoCtrl);
		const size_t hTimIdx   = h.writeIndex(2u, rdna4modeset::kSeg2Otg0HTimingCntl + otg1Off);
		const size_t opp2Idx   = h.writeIndex(2u, rdna4hdmiauto::kSeg2OppPipe0Control +
		                                          2u * rdna4hdmiauto::kSeg2OppPipeStride);
		const size_t otgClkIdx = h.writeIndex(2u, rdna4modeset::kSeg2Otg0ClkCtrl + otg1Off);

		expect(empIdx < streamIdx && streamIdx < otgIdx &&
		       otgIdx < optcDsc && optcDsc < dscClkIdx &&
		       dscClkIdx < hTimIdx && hTimIdx < opp2Idx &&
		       opp2Idx < otgClkIdx && otgClkIdx != SIZE_MAX,
		       "FRL+DSC+ODM unplug order: EMP -> HPO stream -> OTG stop -> DSC/DSCCLK/HTiming/partner OPP -> OTG clock gate-off");
		expect((h.reg(2u, rdna4modeset::kSeg2OptcDataFmt + odm1Off) & (3u << 4)) == 0u &&
		       (h.reg(2u, rdna4modeset::kSeg2Otg0VSyncACntl + otg1Off) & (1u << 8)) == 0u &&
		       h.reg(2u, rdna4modeset::kSeg2Otg0HTimingCntl + otg1Off) == 0u &&
		       (h.reg(1u, rdna4modeset::kSeg1DscClkDtoCtrl) & ((1u << 1) | (1u << 2))) == 0u &&
		       (h.reg(2u, rdna4hdmiauto::kSeg2OppPipe0Control + 2u * rdna4hdmiauto::kSeg2OppPipeStride) & 1u) == 0u &&
		       (h.reg(2u, rdna4hdmiauto::kSeg2DccgGateDisable3) & rdna4hdmiauto::dccg_gate_disable3_mask(1u)) == 0u &&
		       (h.reg(1u, rdna4hdmiauto::kSeg1DccgGateDisable5) & (1u << 1)) == 0u &&
		       h.primaryUntouched(),
		       "FRL+DSC+ODM unplug clears DSC, ODM partner, and per-OTG DCCG gates without touching primary");
	}

	// 2. Power-gated DSC domain (DOMAIN16..19_PG_STATUS[31:30] == 2): configureSingleDscEngine(..., false)
	//    must NOT read or write DSC_TOP_CTRL.
	{
		SecondaryHead h;
		const uint32_t dscInst = 2u;
		const uint32_t pgStatReg = rdna4modeset::kSeg2Domain16PgStat + dscInst * 2u;
		const uint32_t topReg    = rdna4modeset::kSeg2DscTop0Ctrl + dscInst * rdna4modeset::kSeg2DscStride;
		h.reg(2u, pgStatReg) = (2u << 30); // Power-gated off
		h.reg(2u, topReg)    = 0x00000001u;
		h.reg(1u, rdna4modeset::kSeg1DscClkDtoCtrl) = (1u << dscInst);
		h.hw.mmioTrace.clear();

		expect(rdna4modeset::configureSingleDscEngine(h.teardownOps(), dscInst, dscInst, false, nullptr, 0u),
		       "configureSingleDscEngine(disable) succeeds on power-gated DSC domain");
		bool touchedDscTop = false;
		for (const auto &t : h.hw.mmioTrace) {
			if (t.segIdx == 2u && t.off == topReg) touchedDscTop = true;
		}
		expect(!touchedDscTop && h.reg(2u, topReg) == 0x00000001u &&
		       (h.reg(1u, rdna4modeset::kSeg1DscClkDtoCtrl) & (1u << dscInst)) == 0u,
		       "power-gated DSC domain skips DSC_TOP_CTRL MMIO while still clearing DSCRM/DSCCLK");
	}
}

void test_hdmi_mmio_link_loss_early_exit() {
	using namespace rdna4hdmi;

	// 1. detail::reset_and_enable_dig_fifo exits immediately on 0xFFFFFFFF without spinning kMaxFifoPollIters.
	for (uint32_t dig = 0u; dig < 4u; ++dig) {
		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		struct FifoLoss {
			uint32_t fifoOff;
			uint32_t feClkOff;
			uint32_t fifoReads { 0u };
			uint32_t delays { 0u };
		} ctx {
			rdna4modeset::kSeg2Dig0FifoCtrl0 + db,
			rdna4modeset::kSeg2Dig0FeClkCntl + db,
		};
		HdmiHw hw {};
		hw.cookie = &ctx;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *st = static_cast<FifoLoss *>(c);
			if (seg == 2u && off == st->feClkOff) return (1u << 11) | 0x13u;
			if (seg == 2u && off == st->fifoOff) {
				return (st->fifoReads++ < 2u) ? ((7u << 2) | 1u) : 0xFFFFFFFFu;
			}
			return 0u;
		};
		hw.wrSeg = [](void *, uint32_t, uint32_t, uint32_t) -> bool { return true; };
		hw.delayUs = [](void *c, uint32_t) { ++static_cast<FifoLoss *>(c)->delays; };
		expect(!detail::reset_and_enable_dig_fifo(hw, db, 0u) && ctx.delays == 0u,
		       "HDMI reset_and_enable_dig_fifo exits immediately on 0xFFFFFFFF without spinning");
	}

	// 2. switch_hdmi_mode frame verification fails closed as RateMismatch (no wraparound pass)
	//    when OTG_STATUS_FRAME drops to 0xFFFFFFFF mid-verification.
	{
		const HdmiRoute route { 2u, 2u, 2u, 2u, 2u, 2u };
		const auto t1080p60 = make_timing(1920u, 1080u, 280u, 45u, 148500000ULL);
		const auto t1440p120 = make_timing(2560u, 1440u, 160u, 85u, 497750000ULL);
		const auto caps20 = make_hdmi21_caps(0u, 600000u);
		const auto scdcOk = make_scdc_ok();
		HdmiPriorLink prior {};
		prior.transport = HdmiTransport::HdmiTmds;
		prior.pixelClockKhz = 148500u;
		prior.bpc = 8u;
		prior.scdcPresent = true;
		const AviInfoParams avi { HdmiPixelEncoding::Rgb444, HdmiColorimetry::Bt709, HdmiQuantRange::Full };

		FakeHdmiHw fake {};
		fake.init_active_route(route.otg, route.dig, route.link, t1080p60);
		struct FrameLossWrap {
			FakeHdmiHw *inner;
			HdmiHw base;
			uint32_t frameOff;
			uint32_t frameReads { 0u };
			uint32_t framePollDelays { 0u };
		} wrap {
			&fake,
			fake.iface(),
			rdna4modeset::kSeg2Otg0StatusFrame + route.otg * rdna4modeset::kSeg2OtgStride,
		};
		HdmiHw hw = wrap.base;
		hw.cookie = &wrap;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *w = static_cast<FrameLossWrap *>(c);
			if (seg == 2u && off == w->frameOff) {
				// Settle loop reads twice (fSettle0 + fNow), then verify reads f0 (3rd) and f1 (4th -> link lost).
				const uint32_t idx = w->frameReads++;
				if (idx == 0u) return 10u;
				if (idx == 1u || idx == 2u) return 11u;
				return 0xFFFFFFFFu;
			}
			return w->base.rdSeg(w->base.cookie, seg, off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			auto *w = static_cast<FrameLossWrap *>(c);
			return w->base.wrSeg(w->base.cookie, seg, off, val);
		};
		hw.nowUs = [](void *c) -> uint64_t {
			auto *w = static_cast<FrameLossWrap *>(c);
			return w->base.nowUs(w->base.cookie);
		};
		hw.delayUs = [](void *c, uint32_t us) {
			auto *w = static_cast<FrameLossWrap *>(c);
			if (w->frameReads >= 3u) ++w->framePollDelays;
			w->base.delayUs(w->base.cookie, us);
		};
		hw.dmubSubmit = [](void *c, const uint32_t dw[16]) -> bool {
			auto *w = static_cast<FrameLossWrap *>(c);
			return w->base.dmubSubmit(w->base.cookie, dw);
		};
		hw.scdcRead = [](void *c, uint32_t l, uint8_t o, uint8_t *d, uint32_t n) -> bool {
			auto *w = static_cast<FrameLossWrap *>(c);
			return w->base.scdcRead(w->base.cookie, l, o, d, n);
		};
		hw.scdcWrite = [](void *c, uint32_t l, uint8_t o, const uint8_t *s, uint32_t n) -> bool {
			auto *w = static_cast<FrameLossWrap *>(c);
			return w->base.scdcWrite(w->base.cookie, l, o, s, n);
		};
		hw.raiseClocks = [](void *c, uint32_t disp, uint32_t dpp) -> bool {
			auto *w = static_cast<FrameLossWrap *>(c);
			return !w->base.raiseClocks || w->base.raiseClocks(w->base.cookie, disp, dpp);
		};
		hw.frlPhyOp = nullptr;
		hw.scdcLastErr = nullptr;

		const auto plan = plan_hdmi_mode(t1440p120, caps20, scdcOk, 8u, false, false);
		const auto res = switch_hdmi_mode(hw, route, t1440p120, plan, prior, avi);
		expect(res.status == HdmiSwitchStatus::RateMismatch && wrap.framePollDelays == 1u,
		       "HDMI frame verify aborts immediately on first 0xFFFFFFFF OTG_STATUS_FRAME read without UINT32_MAX wraparound");
	}
}

} // namespace

int main() {
	test_hdmi_rate_selector_all_modes();
	test_cta_infoframe_packers();
	test_frl_training_state_machine();
	test_runtime_refresh_switching_and_rollback();
	test_cold_start_secondary_hdmi_and_rollback();
	test_dprefclk_720mhz_and_cross_mapped_fmt();
	test_hdmi_underflow_mask_and_settle();
	test_hdmi_dml21_hubp_dpp_resize_and_rollback();
	test_hdmi_hotplug_tmds_frl_and_failure_matrix();
	test_detached_plane_runtime_switch_and_global_sync();
	test_hpo_frl_dsc_cvtem_and_matrix();
	test_hpo_frl_dp_dto_training_and_rollback();
	test_hpo_frl_dsc_teardown_dual_odm_and_boot_args();
	test_avi_itc_and_hf_vsif_allm();
	test_hdmi_odm_clock_floor_halving_and_rollback();
	test_hdmi_odd_horizontal_timing_manual_div_mode();
	test_hdmi_odm_partner_fmt_rollback_and_y420_dither();
	test_secondary_frl_teardown_order();
	test_secondary_frl_teardown_failures();
	test_secondary_frl_release_on_switch_and_failed_start();
	test_frl_started_head_changes_to_tmds();
	test_secondary_tmds_and_dp_teardown_unchanged();
	test_hdmi_frl_odm_crb_commit_and_rollback_recovery();
	test_uefi_hdmi_prior_hydration_global_sync_and_single_pipe_optc_width();
	test_quiesce_hdmi_frl_for_shutdown();
	test_secondary_frl_dsc_odm_teardown_order_and_pg_guard();
	test_hdmi_mmio_link_loss_early_exit();
	std::printf("dcn_hdmi_modeset_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed ? 1 : 0;
}
