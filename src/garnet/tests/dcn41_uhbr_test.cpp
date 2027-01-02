// Host unit & simulated-DCN4.1 regression tests for DP 2.0/2.1 UHBR (128b/132b) HPO support.
// Covers:
//   1. Exact DCN 4.01 allowlist verification for all HPO/DCCG/VPG5..8/APG0..3 registers
//   2. Mandatory fail-closed negative UHBR gating (7+ edge cases + zero HPO/128b/132b writes on DP 1.4 sinks)
//   3. DP 2.0/2.1 Section 3.5.2.16.1 128b/132b link training state machine (TPS1 -> TPS2/FFE -> CDS -> ACTIVE,
//      DPCD 0x2216 interval, LTTPR non-transparent, LT_FAILED)
//   4. Mandatory SST MST-framed payload allocation (SAT/ACT/VC_RATE X.Y + HBLANK symbol width)
//   5. Dynamic capability-driven link fallback ladder (UHBR -> lower UHBR -> HBR3+DSC with 0x0108=0x01,
//      dead-AUX/HPD fast-abort within monotonic budget, atomic rollback, DegradedLinkCap + replug reset)
//   6. UEFI HPO detectOutputForOtg()
//   7. HPO HDR10, DSC PPS, VRR, Audio, and DMUB UHBR transmitter control wire layout

#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_modeset.h"
#include "dcn/dcn_audio_pure.h"
#include "dcn/dcn_vrr_pure.h"
#include "dcn41_allow.h"
#include "dcn41_dmub.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>
#include <vector>

namespace {

constexpr uint32_t kSeg1 = 0x00c0u;
constexpr uint32_t kSeg2 = 0x34c0u;
constexpr uint32_t kSeg3 = 0x9000u;

int gChecks = 0;
int gFail = 0;

void expect(bool cond, const char *msg) {
	++gChecks;
	if (!cond) {
		++gFail;
		fprintf(stderr, "FAIL: %s\n", msg);
	}
}

uint32_t segBase(uint32_t seg) {
	if (seg == 1u) return kSeg1;
	if (seg == 2u) return kSeg2;
	if (seg == 3u) return kSeg3;
	return 0u;
}

rdna4aux::DpcdCaps makeUhbrDpcd(uint8_t uhbrMask = 0x07u, bool extCap = true, uint8_t codingCap = 0x03u) {
	rdna4aux::DpcdCaps d {};
	d.valid = true;
	d.dpcdRev = 0x14u;
	d.maxLinkRate = 0x1eu;
	d.maxLaneCount = 4u;
	d.enhancedFraming = true;
	d.tps3Supported = true;
	d.tps4Supported = true;
	d.maxDownspread = 0x01u;
	d.codingCap = codingCap;
	d.trainingAuxRdInt = 0x01u;
	d.extCapPresent = extCap;
	d.extDpcdRev = 0x14u;
	d.extMaxLinkRate = 0x1eu;
	d.extMaxLaneCountRaw = 0xc4u;
	d.extMaxLaneCount = 4u;
	d.uhbrValid = extCap;
	d.uhbrRates = uhbrMask;
	d.uhbrAuxRdInt = 0x81u; // unit=1ms, val=1 -> 2ms
	d.fecCap = 0x01u;
	d.curLinkBwSet = 0x14u;
	d.curLaneCountSet = 4u;
	d.dscSupported = true;
	d.dscRev = 0x21u;
	d.dscRcBufBlkSize = 0x01u;
	d.dscRcBufSize = 0x0fu;
	d.dscSliceCap1 = 0x0au; // 2 & 4 slices
	d.dscLineBufDepth = 0x04u;
	d.dscBlockPred = 0x01u;
	d.dscColorFormatCap = 0x01u;
	d.dscColorDepthCap = 0x0eu; // 8, 10, 12 bpc
	d.dscPeakThroughput0 = 0x02u; // 400 MP/s
	d.dscMaxSliceWidth = 0x08u; // 2560 px
	d.dscMinBppInc = 0x00u;
	return d;
}

rdna4aux::ActiveOutput makeDpOut(uint32_t otg = 0u, uint32_t dig = 1u, uint32_t aux = 1u,
                                 bool isHpo = false, uint32_t se = 0u, uint32_t le = 1u) {
	rdna4aux::ActiveOutput o {};
	o.found = true;
	o.isDp = true;
	o.isHpo = isHpo;
	o.outMux = isHpo ? rdna4uhbr::kOtgOutMuxHpoDp : rdna4uhbr::kOtgOutMuxDio;
	o.otg = otg;
	o.dig = isHpo ? se : dig;
	o.link = le;
	o.hpoStreamEnc = se;
	o.hpoLinkEnc = le;
	o.digMode = isHpo ? 5u : 0u;
	o.hpd = aux;
	o.aux = aux;
	o.auxValid = true;
	return o;
}

struct MockUhbrDcn {
	std::unordered_map<uint32_t, uint32_t> regs;
	std::unordered_map<uint32_t, uint8_t> dpcd;
	std::vector<uint32_t> writeLog;
	std::vector<std::pair<uint32_t, uint8_t>> dpcdWriteLog;

	uint64_t nowUs = 1000000ULL;
	uint64_t frameAccum = 0ULL;
	uint32_t frameCount = 100u;
	uint32_t deniedWrites = 0u;
	uint32_t phyEnableCalls = 0u;
	uint32_t phyDisableCalls = 0u;
	uint32_t phyDriveCalls = 0u;
	uint32_t hpoPhyEnableCalls = 0u;
	uint32_t hpoPhyOnTwice = 0u; // enabled while it was already on
	bool hpoPhyOn = false;
	uint32_t hpoOffUnclean = 0u; // transmitter off while the sink still held time slots or was not in D3
	uint32_t writesWhileAsleep = 0u;
	uint32_t trainedAsleep = 0u; // training pattern requested from a sink in D3
	uint8_t sinkDscAtTrain = 0xffu; // DPCD 0x0160 when the UHBR transmitter was last enabled
	uint32_t hpoPhyDisableCalls = 0u;
	uint32_t hpoPhyFfeCalls = 0u;
	uint8_t lastFfePreset = 0u;
	uint8_t lastHpoRate = 0u;
	uint8_t lastHpoInstance = 0xffu;

	// HPO clock model. SYMCLK32 with EN=0 runs from the reference clock, so its registers always answer.
	// With EN=1 it needs the selected PHY's PHYD32CLK, and DPSTREAMCLK needs a running DTBCLK_P.
	// A register access on a stopped clock takes the whole GPU off the bus.
	int phyD32On = -1;                 // PHY whose transmitter runs in 128b/132b mode, or -1
	// Link encoder 1: STATUS follows ENABLE some reads later; RESET clears what the last link left.
	uint32_t dphyStatus = 0u;
	uint32_t dphyStopReads = 0u;
	uint32_t dphyResets = 0u;
	uint32_t dphyClockCuts = 0u;       // encoder clock switched off while the encoder still ran
	bool deadPhyD32 = false;           // fault: transmitter command returns, but PHYD32CLK never starts
	uint32_t stoppedClockAccesses = 0u;

	void checkHpoClock(uint32_t seg, uint32_t off) {
		if (seg != 2u || off < rdna4uhbr::kSeg2DpStreamEnc0ClkCntl ||
		    off > rdna4uhbr::kSeg2DpDphySym320TpConfig + 3u * rdna4uhbr::kSeg2HpoStride) return;
		const uint32_t inst = (off - rdna4uhbr::kSeg2DpStreamEnc0ClkCntl) / rdna4uhbr::kSeg2HpoStride;
		const uint32_t rel = (off - rdna4uhbr::kSeg2DpStreamEnc0ClkCntl) % rdna4uhbr::kSeg2HpoStride;
		if (inst >= 4u) return;
		const uint32_t field = inst * 4u;
		const bool linkSide = rel >= rdna4uhbr::kSeg2DpLinkEnc0ClkCntl - rdna4uhbr::kSeg2DpStreamEnc0ClkCntl;
		const uint32_t sym = regs[kSeg1 + (linkSide ? rdna4uhbr::kSeg1Symclk32LeCntl
		                                            : rdna4uhbr::kSeg1Symclk32SeCntl)] >> field;
		const bool clkCntl = off == rdna4uhbr::kSeg2DpLinkEnc0ClkCntl + inst * rdna4uhbr::kSeg2HpoStride;
		if (!clkCntl && (sym & 8u) != 0u && static_cast<int>(sym & 7u) != phyD32On) ++stoppedClockAccesses;
		if (linkSide) return;
		const uint32_t dps = regs[kSeg1 + rdna4uhbr::kSeg1DpstreamclkCntl] >> field;
		if ((dps & 8u) == 0u) return;
		const uint32_t dtb = regs[kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl] >> ((dps & 7u) * 3u);
		if ((dtb & 7u) != 4u) ++stoppedClockAccesses; // only DPREFCLK (SRC_SEL=0) runs; DTBCLK0 is never started
	}

	// Fault injection
	bool deadAux = false;
	bool disconnectHpdOnTraining = false;
	bool failUhbrAll = false;
	uint8_t failUhbrMinKbpsTier = 0u; // 1=fail UHBR20, 2=fail UHBR13.5+20, 3=fail all UHBR
	bool injectLtFailed = false;
	bool injectFrameStall = false;
	bool fail8bAll = false;
	uint32_t fail8bMaxPhyEnables = 0u;
	uint32_t eqLoopsBeforePass = 1u;
	uint32_t cdsPollsBeforePass = 1u;
	uint32_t eqLoopsSeen = 0u;
	uint32_t cdsPollsSeen = 0u;
	uint32_t intraHopPollsRemaining = 1u;
	uint32_t actPollsRemaining = 1u;

	// AUX state machine
	uint8_t auxTx[20] {};
	uint32_t auxTxIdx = 0u;
	uint8_t auxRx[20] {};
	uint32_t auxRxLen = 0u;
	uint32_t auxRxIdx = 0u;
	uint32_t auxSw = 0u;
	uint32_t auxSts = 0u;

	uint32_t otg = 0u;
	uint32_t dig = 1u;
	uint32_t aux = 1u;
	uint32_t hpd = 1u;

	// Azalia indirect regs for audio testing + DIO VPG packet RAM
	std::unordered_map<uint32_t, uint32_t> azRegs;
	uint32_t azIndex = 0u;
	uint32_t vpgSlots[15][9] {};
	uint32_t vpgAccessIdx = 0u;
	uint32_t hpoVpg[15][9] {};
	uint32_t hpoVpgIdx = 0u;

	void initLiveDio4k60() {
		regs.clear();
		dpcd.clear();
		writeLog.clear();
		dpcdWriteLog.clear();
		azRegs.clear();
		frameAccum = 0ULL;
		eqLoopsSeen = 0u;
		cdsPollsSeen = 0u;

		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		const uint32_t hb = otg * rdna4modeset::kSeg2HubpStride;
		const uint32_t cb = otg * rdna4modeset::kSeg2CnvcStride;
		const uint32_t fb = otg * rdna4modeset::kSeg2FmtStride;
		const uint32_t odmB = otg * rdna4modeset::kSeg2OdmStride;

		regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase + otg * 4u]  = 533250000u;
		regs[kSeg1 + rdna4modeset::kSeg1DpDto0Modulo + otg * 4u] = 720000000u;
		regs[kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv]           = 0x00000000u;
		regs[kSeg1 + rdna4modeset::kSeg1SymClkAClkEn + dig]      = 0x00000001u;
		regs[kSeg1 + rdna4modeset::kSeg1DscClkDtoCtrl]           = 0x00000000u;
		// Read from a live 8b/10b head: DTBCLK_P{otg} = DPREFCLK, PHY symbol clock on.
		regs[kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl]                = 4u << (otg * 3u);
		regs[kSeg2 + rdna4uhbr::kSeg2PhyASymclkCntl + dig]       = 0x00000001u;
		phyD32On = -1;
		stoppedClockAccesses = 0u;

		regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal + ob]       = 0x00000f9fu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0HSyncA + ob]       = 0x00200000u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0HBlankSE + ob]     = 0x00700f70u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0HSyncACntl + ob]   = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotal + ob]       = 0x000008adu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotalMin + ob]    = 0x000008adu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotalMax + ob]    = 0x000008adu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncA + ob]       = 0x00050000u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VBlankSE + ob]     = 0x003b08abu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncACntl + ob]   = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VStartup + ob]     = 0x0000000du;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VUpdate + ob]      = 0x014003e8u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VReady + ob]       = 0x0000012cu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0PstateReg + ob]    = 0x0000000bu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0DbCtrl + ob]       = 0x02000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0MasterLock + ob]   = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0StatusFrame + ob]  = frameCount;
		regs[kSeg2 + rdna4modeset::kSeg2Vtg0Control + otg]     = 0x88ab0001u;
		regs[kSeg2 + rdna4det::kSeg2Otg0Control + ob]          = 0x00010001u; // OTG_OUT_MUX=0 (DIO)

		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Blank0 + hb]   = (0x3bu << 16) | 0x0015u;
		regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb]  = 0x00000008u;
		regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb]      = 0x00000008u;
		regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb]     = 0x00000100u;
		regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb] = 0xffaa5500u;
		regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb] = 0x0000d100u;
		regs[kSeg2 + rdna4modeset::kSeg2OptcInGlobal + odmB]   = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2OptcDataFmt + odmB]    = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] = 0x00000000u;

		regs[kSeg2 + rdna4modeset::kSeg2Dig0StreamMap + dig]   = dig;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeClkCntl + db]    = 0x00000010u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeCntl + db]       = (hpd << 28) | ((1u << dig) << 8);
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + db]     = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db]    = 0x00000010u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeCntl + db]       = otg;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db]     = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db]    = 0x0000001du;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0LinkCntl + db]      = 0x00000110u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db]   = 0x00000200u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaColorim + db]    = 0x40000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0Config + db]        = 0x00000003u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] = 0x00010001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0SteerFifo + db]     = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0VidTiming + db]     = 0x00000100u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0LinkFraming + db]   = 0x10002000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0DphyCntl + db]      = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2DscTop0Ctrl]           = 0x00000000u;

		regs[kSeg2 + rdna4aux::kHpdStatus0 + hpd * rdna4aux::kHpdStride] = 0x00000012u;
		const uint32_t ab = kSeg2 + rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
		regs[ab + rdna4aux::kAuxRegControl] = 0x00000001u | (hpd << 20);
		regs[ab + rdna4aux::kAuxRegArb]     = 0x00010004u;

		dpcd[0x0100u] = 0x14u;
		dpcd[0x0101u] = 0x84u;
		dpcd[0x0108u] = 0x01u;
		dpcd[0x0160u] = 0x00u;
		dpcd[0x0202u] = 0x77u;
		dpcd[0x0203u] = 0x77u;
		dpcd[0x0204u] = 0x01u;
		dpcd[0x0205u] = 0x00u;
		dpcd[0x0206u] = 0x33u; // TX FFE preset 3 request on lanes 0/1
		dpcd[0x0207u] = 0x33u; // TX FFE preset 3 request on lanes 2/3
		dpcd[0x02c0u] = 0x00u;
	}

	bool uhbrRateShouldFail(uint8_t rateCode) const {
		if (failUhbrAll) return true;
		if (failUhbrMinKbpsTier >= 3u) return true;
		if (failUhbrMinKbpsTier == 2u &&
		    (rateCode == rdna4aux::kDpLinkRateUhbr20 || rateCode == rdna4aux::kDpLinkRateUhbr13_5)) return true;
		if (failUhbrMinKbpsTier == 1u && rateCode == rdna4aux::kDpLinkRateUhbr20) return true;
		return false;
	}

	uint64_t livePixClkHz() const {
		const uint32_t ph = regs.count(kSeg1 + rdna4modeset::kSeg1DpDto0Phase + otg * 4u)
		                        ? regs.at(kSeg1 + rdna4modeset::kSeg1DpDto0Phase + otg * 4u) : 0u;
		const uint32_t md = regs.count(kSeg1 + rdna4modeset::kSeg1DpDto0Modulo + otg * 4u)
		                        ? regs.at(kSeg1 + rdna4modeset::kSeg1DpDto0Modulo + otg * 4u) : 1u;
		const uint32_t dv = regs.count(kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv)
		                        ? ((regs.at(kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv) >> (1u + otg * 5u)) & 0x0fu) : 0u;
		return static_cast<uint64_t>(dv) * md + ph;
	}

	void advanceTime(uint32_t us) {
		nowUs += us;
		if (injectFrameStall) return;
		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
		const uint64_t hTot = (regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal + ob] & 0x7fffu) + 1ULL;
		const uint64_t vTot = (regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotal + ob] & 0x7fffu) + 1ULL;
		const uint64_t pclk = livePixClkHz();
		if (hTot && vTot && pclk && us > 0u) {
			const uint64_t denom = hTot * vTot * 1000000ULL;
			const unsigned __int128 total = static_cast<unsigned __int128>(frameAccum) +
			                                static_cast<unsigned __int128>(pclk) * us;
			const uint64_t frames = static_cast<uint64_t>(total / denom);
			frameAccum = static_cast<uint64_t>(total % denom);
			frameCount += static_cast<uint32_t>(frames);
			regs[kSeg2 + rdna4modeset::kSeg2Otg0StatusFrame + ob] = frameCount;
		}
	}

	void handleAuxGo(uint32_t swVal) {
		const uint32_t numBytes = (swVal >> 16) & 0x1fu;
		auxRxLen = 0u;
		auxRxIdx = 0u;
		if (deadAux) {
			auxSts = 0x1u | 0x4u; // DONE + RX_REPLY_TIMEOUT
			return;
		}
		if (numBytes < 3u) {
			auxSts = 0x100u;
			return;
		}
		const uint8_t cmd = (auxTx[0] >> 4) & 0x0fu;
		const uint32_t addr = (static_cast<uint32_t>(auxTx[0] & 0x0fu) << 16) |
		                      (static_cast<uint32_t>(auxTx[1]) << 8) | auxTx[2];
		const uint32_t len = (numBytes >= 4u) ? (static_cast<uint32_t>(auxTx[3]) + 1u) : 0u;
		if (cmd == 0x8u) { // Native DPCD write
			for (uint32_t i = 0u; i < len && (4u + i) < sizeof(auxTx); ++i) {
				if (dpcd[0x0600u] == 2u && addr + i != 0x0600u) {
					++writesWhileAsleep; // a sink in D3 may drop these
					continue;
				}
				dpcd[addr + i] = auxTx[4u + i];
				dpcdWriteLog.push_back({ addr + i, auxTx[4u + i] });
			}
			// Payload allocation table update sets DPCD 0x02C0 bit 0 (PAYLOAD_TABLE_UPDATED) + bit 1 (ACT_HANDLED).
			if (addr <= 0x01c2u && addr + len > 0x01c0u) {
				dpcd[0x02c0u] = 0x03u;
			}
			if (addr == 0x02c0u && (dpcd[0x02c0u] & 1u) != 0u) {
				dpcd[0x02c0u] = 0x00u;
			}
			// Link training status updates
			if (addr <= 0x0102u && addr + len > 0x0102u) {
				if (disconnectHpdOnTraining) {
					regs[kSeg2 + rdna4aux::kHpdStatus0 + hpd * rdna4aux::kHpdStride] = 0u;
				}
				const uint8_t pat = dpcd[0x0102u] & 0x0fu;
				if (pat != 0u && dpcd[0x0600u] == 2u) ++trainedAsleep;
				const bool is128 = (dpcd[0x0108u] == 0x02u);
				if (is128) {
					if (pat == 0x01u) { // 128b/132b TPS1
						eqLoopsSeen = 0u;
						cdsPollsSeen = 0u;
						dpcd[0x0202u] = 0x00u;
						dpcd[0x0203u] = 0x00u;
						dpcd[0x0204u] = 0x00u;
						dpcd[0x0205u] = 0x08u; // INTRA_HOP_AUX_REPLY_INDICATION while training
					} else if (pat == 0x02u) { // 128b/132b TPS2
						++eqLoopsSeen;
						if (injectLtFailed) {
							dpcd[0x0202u] = 0x00u;
							dpcd[0x0203u] = 0x00u;
							dpcd[0x0204u] = 0x10u; // LT_FAILED
						} else if (uhbrRateShouldFail(dpcd[0x0100u])) {
							dpcd[0x0202u] = 0x00u;
							dpcd[0x0203u] = 0x00u;
							dpcd[0x0204u] = 0x10u; // LT_FAILED -> fast fail into fallback!
						} else if (eqLoopsSeen >= eqLoopsBeforePass) {
							dpcd[0x0202u] = 0x22u; // CHANNEL_EQ_DONE on all 4 lanes
							dpcd[0x0203u] = 0x22u;
							dpcd[0x0204u] = 0x04u; // EQ_INTERLANE_ALIGN_DONE_128B_132B
						} else {
							dpcd[0x0202u] = 0x00u;
							dpcd[0x0203u] = 0x00u;
							dpcd[0x0204u] = 0x00u;
						}
					} else if (pat == 0x03u) { // 128b/132b TPS2_CDS (7 is 8b/10b TPS4)
						cdsPollsSeen = 0u;
						dpcd[0x0202u] = 0x22u;
						dpcd[0x0203u] = 0x22u;
						dpcd[0x0204u] = 0x04u;
					} else if (pat == 0x00u) {
						// Training ended; clear intra-hop after configured polls
						if (intraHopPollsRemaining == 0u) dpcd[0x0205u] = 0x00u;
					}
				} else {
					// Legacy 8b/10b training simulation
					if (pat == 1u) {
						dpcd[0x0202u] = 0x11u;
						dpcd[0x0203u] = 0x11u;
						dpcd[0x0204u] = 0x00u;
					} else if (pat == 2u || pat == 3u || pat == 7u) {
						const bool fail8 = fail8bAll &&
						                   (fail8bMaxPhyEnables == 0u || phyEnableCalls <= fail8bMaxPhyEnables);
						dpcd[0x0202u] = fail8 ? 0x11u : 0x77u;
						dpcd[0x0203u] = fail8 ? 0x11u : 0x77u;
						dpcd[0x0204u] = fail8 ? 0x00u : 0x01u;
					}
				}
			} else if (addr == 0x0103u && dpcd[0x0108u] == 0x02u && (dpcd[0x0102u] & 0x0fu) == 0x02u) {
				++eqLoopsSeen;
				if (!injectLtFailed && !uhbrRateShouldFail(dpcd[0x0100u]) && eqLoopsSeen >= eqLoopsBeforePass) {
					dpcd[0x0202u] = 0x22u;
					dpcd[0x0203u] = 0x22u;
					dpcd[0x0204u] = 0x04u;
				}
			}
			auxRx[0] = 0x00u;
			auxRxLen = 1u;
		} else if (cmd == 0x9u) { // Native DPCD read
			// Simulate CDS convergence on 0x0202..0x0204 read during TPS2_CDS (3)
			if (addr == 0x0202u && dpcd[0x0108u] == 0x02u && (dpcd[0x0102u] & 0x0fu) == 0x03u) {
				++cdsPollsSeen;
				if (!uhbrRateShouldFail(dpcd[0x0100u]) && cdsPollsSeen >= cdsPollsBeforePass) {
					dpcd[0x0202u] = 0x66u; // CHANNEL_EQ_DONE | SYMBOL_LOCKED
					dpcd[0x0203u] = 0x66u;
					dpcd[0x0204u] = 0x0cu; // EQ_INTERLANE_ALIGN_DONE | CDS_INTERLANE_ALIGN_DONE
				}
			}
			// Simulate INTRA_HOP_AUX_REPLY_INDICATION clearing on 0x0205 read after training exit
			if (addr == 0x0205u && dpcd[0x0108u] == 0x02u && (dpcd[0x0102u] & 0x0fu) == 0x00u) {
				if (intraHopPollsRemaining > 0u) {
					--intraHopPollsRemaining;
					dpcd[0x0205u] = (intraHopPollsRemaining == 0u) ? 0x00u : 0x08u;
				}
			}
			auxRx[0] = 0x00u;
			for (uint32_t i = 0u; i < len && (1u + i) < sizeof(auxRx); ++i) {
				auxRx[1u + i] = dpcd.count(addr + i) ? dpcd[addr + i] : 0u;
			}
			auxRxLen = 1u + len;
		} else {
			auxRx[0] = 0x10u;
			auxRxLen = 1u;
		}
		auxSts = 0x1u | ((auxRxLen & 0x1fu) << 24);
	}

	uint32_t rdSeg(uint32_t seg, uint32_t off) {
		const uint32_t absDw = segBase(seg) + off;
		checkHpoClock(seg, off);
		for (uint32_t le = 0u; le < 4u; ++le) {
			if (seg != 2u || off != rdna4uhbr::kSeg2DpLinkEnc0ClkCntl + le * rdna4uhbr::kSeg2HpoStride) continue;
			// DP_LINK_ENC_CLOCK_ON_SYMCLK32 [4] follows the clock that really runs.
			const uint32_t sym = regs[kSeg1 + rdna4uhbr::kSeg1Symclk32LeCntl] >> (le * 4u);
			const bool runs = (sym & 8u) == 0u || static_cast<int>(sym & 7u) == phyD32On;
			return (regs[absDw] & ~0x10u) | (((regs[absDw] & 1u) != 0u && runs) ? 0x10u : 0u);
		}
		if (seg == 2u) {
			const uint32_t ab = rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
			if (off == ab + rdna4aux::kAuxRegSwStat) return auxSts;
			if (off == ab + rdna4aux::kAuxRegSwCntl) return auxSw & ~1u;
			if (off == ab + rdna4aux::kAuxRegSwData) {
				const uint8_t b = (auxRxIdx < auxRxLen) ? auxRx[auxRxIdx++] : 0u;
				return static_cast<uint32_t>(b) << 8;
			}
			if (off == rdna4modeset::kSeg2Vpg0PacketData + dig * rdna4modeset::kSeg2DigStride) {
				const uint32_t pkt = vpgAccessIdx / 9u;
				const uint32_t w = vpgAccessIdx % 9u;
				return (pkt < 15u && w < 9u) ? vpgSlots[pkt][w] : 0u;
			}
			// Azalia indirect data read
			for (uint32_t ep = 0u; ep < 4u; ++ep) {
				if (off == rdna4audio::kSeg2AzEp0Data + ep * rdna4audio::kSeg2AzEpStride) {
					return azRegs.count(azIndex) ? azRegs[azIndex] : 0u;
				}
			}
			// HPO SAT_UPDATE auto-clears after actPollsRemaining reads
			for (uint32_t le = 0u; le < 4u; ++le) {
				if (off == rdna4uhbr::kSeg2DpDphySym320SatUpdate + le * rdna4uhbr::kSeg2HpoStride) {
					uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					if ((cur & 3u) != 0u) {
						if (actPollsRemaining > 0u) --actPollsRemaining;
						if (actPollsRemaining == 0u) {
							cur &= ~3u;
							regs[absDw] = cur;
						}
					}
					return cur;
				}
				// OTG_MASTER_UPDATE_LOCK status bit 8 mirrors lock bit 0
				if (off == rdna4modeset::kSeg2Otg0MasterLock + le * rdna4modeset::kSeg2OtgStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 1u) ? (cur | (1u << 8)) : cur;
				}
			}
		}
		if (seg == 2u && off == rdna4uhbr::kSeg2DpDphySym320Status + dig * rdna4uhbr::kSeg2HpoStride) {
			if (dphyStopReads != 0u && --dphyStopReads == 0u) dphyStatus &= ~1u;
			return (regs.count(absDw) ? regs[absDw] : 0u) | dphyStatus;
		}
		return regs.count(absDw) ? regs[absDw] : 0u;
	}

	bool wrSeg(uint32_t seg, uint32_t off, uint32_t val) {
		const uint32_t absDw = segBase(seg) + off;
		checkHpoClock(seg, off);
		writeLog.push_back(absDw);
		if (dcn41_allow_classify(absDw, 0x100000u, nullptr, nullptr) != DCN41_ALLOW_OK) {
			++deniedWrites;
			return false;
		}
		if (off == rdna4uhbr::kSeg2DpDphySym320Control + dig * rdna4uhbr::kSeg2HpoStride && seg == 2u) {
			if ((val & 2u) != 0u) { ++dphyResets; dphyStatus = 2u; }
			else if ((val & 1u) != 0u) { dphyStatus = 1u; }
			else { dphyStatus &= 1u; dphyStopReads = 3u; }
		}
		if (off == rdna4uhbr::kSeg2DpLinkEnc0ClkCntl + dig * rdna4uhbr::kSeg2HpoStride && seg == 2u &&
		    (val & 1u) == 0u && (dphyStatus & 1u) != 0u) ++dphyClockCuts;
		if (seg == 2u) {
			const uint32_t ab = rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
			if (off == ab + rdna4aux::kAuxRegSwData) {
				if (val & 1u) {
					auxRxIdx = 0u; // read-mode FIFO pointer reset (0x80000001)
				} else {
					if (val & 0x80000000u) auxTxIdx = 0u; // write-mode autoincrement reset with byte 0
					if (auxTxIdx < sizeof(auxTx)) {
						auxTx[auxTxIdx++] = static_cast<uint8_t>((val >> 8) & 0xffu);
					}
				}
				return true;
			}
			if (off == ab + rdna4aux::kAuxRegSwCntl) {
				auxSw = val;
				if (val & 1u) handleAuxGo(val);
				return true;
			}
			if (off == ab + rdna4aux::kAuxRegIntAck) {
				if (val & 0x2u) auxSts &= ~0x1u;
				return true;
			}
			if (off == ab + rdna4aux::kAuxRegArb) {
				if (val & 0x10000u) regs[absDw] = 0x00010004u;
				else if (val & 0x20000u) regs[absDw] = 0u;
				return true;
			}
			// VPG5..8 (HPO stream encoders 0..3): bits 7:0 select the word, which then advances by itself
			for (uint32_t se = 0u; se < 4u; ++se) {
				const uint32_t voff = se * rdna4uhbr::kSeg2HpoStride;
				if (off == rdna4uhbr::kSeg2Vpg5AccessCtrl + voff) {
					hpoVpgIdx = val & 0xffu;
					regs[absDw] = val;
					return true;
				}
				if (off == rdna4uhbr::kSeg2Vpg5Data + voff) {
					if (hpoVpgIdx < 15u * 9u) hpoVpg[hpoVpgIdx / 9u][hpoVpgIdx % 9u] = val;
					++hpoVpgIdx;
					regs[absDw] = val;
					return true;
				}
			}
			if (off == rdna4modeset::kSeg2Vpg0AccessCtrl + dig * rdna4modeset::kSeg2DigStride) {
				vpgAccessIdx = val & 0xffu;
				regs[absDw] = val;
				return true;
			}
			if (off == rdna4modeset::kSeg2Vpg0PacketData + dig * rdna4modeset::kSeg2DigStride) {
				const uint32_t pkt = vpgAccessIdx / 9u;
				const uint32_t w = vpgAccessIdx % 9u;
				if (pkt < 15u && w < 9u) vpgSlots[pkt][w] = val;
				++vpgAccessIdx;
				regs[absDw] = val;
				return true;
			}
			for (uint32_t ep = 0u; ep < 4u; ++ep) {
				if (off == rdna4audio::kSeg2AzEp0Index + ep * rdna4audio::kSeg2AzEpStride) {
					azIndex = val;
					regs[absDw] = val;
					return true;
				}
				if (off == rdna4audio::kSeg2AzEp0Data + ep * rdna4audio::kSeg2AzEpStride) {
					azRegs[azIndex] = val;
					regs[absDw] = val;
					return true;
				}
			}
			// Mirror hardware status bits on OTG, DIG FIFO, DIO/HPO VID_STREAM, HPO FIFO, SAT_UPDATE, APG
			for (uint32_t i = 0u; i < 4u; ++i) {
				if (off == rdna4modeset::kSeg2Otg0Control + i * rdna4modeset::kSeg2OtgStride) {
					regs[absDw] = (val & 1u) ? (val | (1u << 16)) : (val & ~(1u << 16));
					return true;
				}
				if (off == rdna4modeset::kSeg2Dig0FifoCtrl0 + i * rdna4modeset::kSeg2DigStride) {
					regs[absDw] = (val & 2u) ? (val | (1u << 20)) : (val & ~(1u << 20));
					return true;
				}
				if (off == rdna4modeset::kSeg2Dp0VidStreamCntl + i * rdna4modeset::kSeg2DigStride) {
					regs[absDw] = (val & 1u) ? (val | 0x00010000u) : (val & ~0x00010000u);
					return true;
				}
				if (off == rdna4uhbr::kSeg2DpSym32Enc0VidStream + i * rdna4uhbr::kSeg2HpoStride) {
					regs[absDw] = (val & 1u) ? (val | 0x00000100u) : (val & ~0x00000100u);
					return true;
				}
				if (off == rdna4uhbr::kSeg2DpSym32Enc0Control + i * rdna4uhbr::kSeg2HpoStride ||
				    off == rdna4uhbr::kSeg2DpSym32Enc0VidFifo + i * rdna4uhbr::kSeg2HpoStride) {
					regs[absDw] = (val & 0x10u) ? (val | 0x100u) : (val & ~0x100u);
					return true;
				}
				if (off == rdna4uhbr::kSeg2DpStreamEnc0RampFifo0 + i * rdna4uhbr::kSeg2HpoStride) {
					regs[absDw] = (val & 0x10u) ? (val | 0x100000u) : (val & ~0x100000u);
					return true;
				}
				if (off == rdna4uhbr::kSeg2DpDphySym320SatUpdate + i * rdna4uhbr::kSeg2HpoStride) {
					regs[absDw] = val;
					if ((val & 3u) != 0u) actPollsRemaining = 1u;
					return true;
				}
				// Mirror APG_RESET_DONE (bit 2) when APG_RESET (bit 1) is asserted
				if (off == rdna4uhbr::kSeg2Apg0Control + i * rdna4uhbr::kSeg2HpoStride) {
					regs[absDw] = (val & 2u) ? (val | 4u) : (val & ~4u);
					return true;
				}
			}
		}
		regs[absDw] = val;
		return true;
	}

	bool wroteAnyAbsRange(uint32_t lo, uint32_t hi) const {
		for (uint32_t a : writeLog) {
			if (a >= lo && a <= hi) return true;
		}
		return false;
	}

	bool wroteDpcd(uint32_t addr, uint8_t val) const {
		for (const auto &kv : dpcdWriteLog) {
			if (kv.first == addr && kv.second == val) return true;
		}
		return false;
	}

	bool wroteDpcdAddr(uint32_t addr) const {
		for (const auto &kv : dpcdWriteLog) {
			if (kv.first == addr) return true;
		}
		return false;
	}

	rdna4modeset::Hw makeHw() {
		rdna4modeset::Hw hw {};
		hw.cookie = this;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			return static_cast<MockUhbrDcn *>(c)->rdSeg(seg, off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			return static_cast<MockUhbrDcn *>(c)->wrSeg(seg, off, val);
		};
		hw.phyControl = [](void *c, uint32_t action, uint8_t, uint8_t, uint8_t, uint8_t) -> bool {
			auto *m = static_cast<MockUhbrDcn *>(c);
			if (action == 1u) ++m->phyEnableCalls;
			if (action == 2u) ++m->phyDisableCalls;
			if (action == 3u) ++m->phyDriveCalls;
			return true;
		};
		hw.hpoPhyControl = [](void *c, uint32_t action, uint8_t rateCode, uint8_t, uint8_t preset, uint8_t hpoInst) -> bool {
			auto *m = static_cast<MockUhbrDcn *>(c);
			m->lastHpoRate = rateCode;
			m->lastHpoInstance = hpoInst;
			if (action == 1u) {
				++m->hpoPhyEnableCalls;
				if (m->hpoPhyOn) ++m->hpoPhyOnTwice;
				m->hpoPhyOn = true;
				m->sinkDscAtTrain = m->dpcd[0x0160u];
				m->phyD32On = m->deadPhyD32 ? -1 : static_cast<int>(m->dig);
			}
			if (action == 2u) {
				++m->hpoPhyDisableCalls;
				if (m->hpoPhyOn && (m->dpcd[0x01c2u] != 0u || m->dpcd[0x0600u] != 2u)) ++m->hpoOffUnclean;
				m->hpoPhyOn = false;
				m->phyD32On = -1;
			}
			if (action == 3u) {
				++m->hpoPhyFfeCalls;
				m->lastFfePreset = preset;
			}
			return true;
		};
		hw.raiseClocks = [](void *, uint32_t, uint32_t) -> bool { return true; };
		hw.nowUs = [](void *c) -> uint64_t { return static_cast<MockUhbrDcn *>(c)->nowUs; };
		hw.delayUs = [](void *c, uint32_t us) { static_cast<MockUhbrDcn *>(c)->advanceTime(us); };
		hw.dpRefClkHz = 720000000u;
		hw.auxIo = rdna4aux::Io {
			this,
			[](void *c, uint32_t off) -> uint32_t { return static_cast<MockUhbrDcn *>(c)->rdSeg(2u, off); },
			[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockUhbrDcn *>(c)->wrSeg(2u, off, val); },
			[](void *c) -> uint64_t { return static_cast<MockUhbrDcn *>(c)->nowUs; },
			[](void *c, uint32_t us) { static_cast<MockUhbrDcn *>(c)->advanceTime(us); },
			[](void *c, uint32_t seg, uint32_t off) -> uint32_t { return static_cast<MockUhbrDcn *>(c)->rdSeg(seg, off); },
		};
		return hw;
	}

	rdna4audio::AudioHw makeAudioHw() {
		rdna4audio::AudioHw ahw {};
		ahw.cookie = this;
		ahw.rdSeg1 = [](void *c, uint32_t off) -> uint32_t { return static_cast<MockUhbrDcn *>(c)->rdSeg(1u, off); };
		ahw.wrSeg1 = [](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockUhbrDcn *>(c)->wrSeg(1u, off, val); };
		ahw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t { return static_cast<MockUhbrDcn *>(c)->rdSeg(2u, off); };
		ahw.wrSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockUhbrDcn *>(c)->wrSeg(2u, off, val); };
		ahw.wrAzaliaSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool {
			auto *m = static_cast<MockUhbrDcn *>(c);
			if (!rdna4audio::isAzaliaEndpointSeg2(off)) return false;
			for (uint32_t ep = 0u; ep < 4u; ++ep) {
				if (off == rdna4audio::kSeg2AzEp0Index + ep * rdna4audio::kSeg2AzEpStride) {
					m->azIndex = val;
					m->regs[kSeg2 + off] = val;
					return true;
				}
				if (off == rdna4audio::kSeg2AzEp0Data + ep * rdna4audio::kSeg2AzEpStride) {
					m->azRegs[m->azIndex] = val;
					m->regs[kSeg2 + off] = val;
					return true;
				}
			}
			return false;
		};
		ahw.dpDtoSourceClockKhz = 720000u;
		return ahw;
	}
};

// 1. Verify EVERY single DCN 4.01 HPO/DCCG/VPG5..8/APG0..3 register constant is within dcn41_allow_ranges!
void testAllowlistCoverage() {
	using namespace rdna4uhbr;
	auto checkAbs = [](uint32_t seg, uint32_t off, const char *name) {
		const uint32_t absDw = segBase(seg) + off;
		expect(dcn41_allow_classify(absDw, 0x100000u, nullptr, nullptr) == DCN41_ALLOW_OK, name);
	};

	// Seg 1 DCCG HPO clock controls
	checkAbs(1u, kSeg1DpstreamclkCntl, "DCCG DPSTREAMCLK_CNTL allowed");
	checkAbs(1u, kSeg1Symclk32SeCntl,  "DCCG SYMCLK32_SE_CNTL allowed");
	checkAbs(1u, kSeg1Symclk32LeCntl,  "DCCG SYMCLK32_LE_CNTL allowed");
	checkAbs(1u, kSeg1DtbclkPCntl,     "DCCG DTBCLK_P_CNTL allowed");
	checkAbs(1u, kSeg1DccgGateDisCntl5,"DCCG GATE_DISABLE_CNTL5 allowed");
	checkAbs(1u, kSeg1DccgGateDisCntl2,"DCCG GATE_DISABLE_CNTL2 allowed");

	// Seg 2 DCCG + Seg 3 HPO_TOP + per-instance HPO SE/LE/VPG5..8/APG0..3
	checkAbs(2u, kSeg2DccgGateDisCntl3, "DCCG GATE_DISABLE_CNTL3 allowed");
	checkAbs(3u, kSeg3HpoTopHwCntl,     "HPO_TOP_HW_CONTROL allowed");
	checkAbs(3u, kSeg3HpoTopClkCntl,    "HPO_TOP_CLOCK_CONTROL allowed");
	for (uint32_t i = 0u; i < 4u; ++i) {
		const uint32_t h = i * kSeg2HpoStride;
		checkAbs(2u, kSeg2PhyASymclkCntl + i,          "PHY{A..D}SYMCLK_CLOCK_CNTL allowed");
		checkAbs(2u, kSeg2Otg0Control + i * kSeg2OtgStride, "OTG_CONTROL allowed");
		checkAbs(2u, kSeg2DpStreamEnc0ClkCntl + h,     "DP_STREAM_ENC_CLOCK_CONTROL allowed");
		checkAbs(2u, kSeg2DpStreamEnc0InputMux + h,    "DP_STREAM_ENC_INPUT_MUX_CONTROL allowed");
		checkAbs(2u, kSeg2DpStreamEnc0AudioCntl + h,   "DP_STREAM_ENC_AUDIO_CONTROL allowed");
		checkAbs(2u, kSeg2DpStreamEnc0RampFifo0 + h,   "DP_STREAM_ENC_RAMP_FIFO0 allowed");
		checkAbs(2u, kSeg2Apg0Control + h,             "APG_CONTROL allowed");
		checkAbs(2u, kSeg2Apg0Control2 + h,            "APG_CONTROL2 allowed");
		checkAbs(2u, kSeg2Apg0PacketControl + h,       "APG_PACKET_CONTROL allowed");
		checkAbs(2u, kSeg2Apg0MemPwr + h,              "APG_MEM_PWR allowed");
		checkAbs(2u, kSeg2Vpg5AccessCtrl + h,          "VPG5..8 GENERIC_PACKET_ACCESS_CTRL allowed");
		checkAbs(2u, kSeg2Vpg5Data + h,                "VPG5..8 GENERIC_PACKET_DATA allowed");
		checkAbs(2u, kSeg2Vpg5FrameUpdate + h,         "VPG5..8 GENERIC_FRAME_UPDATE allowed");
		checkAbs(2u, kSeg2Vpg5ImmUpdate + h,           "VPG5..8 GENERIC_IMM_UPDATE allowed");
		checkAbs(2u, kSeg2Vpg5Status + h,              "VPG5..8 GENERIC_STATUS allowed");
		checkAbs(2u, kSeg2Vpg5MemPwr + h,              "VPG5..8 MEM_PWR allowed");
		checkAbs(2u, kSeg2DpSym32Enc0Control + h,      "DP_SYM32_ENC_CONTROL allowed");
		checkAbs(2u, kSeg2DpSym32Enc0SdpCntl + h,      "DP_SYM32_ENC_SDP_CONTROL allowed");
		checkAbs(2u, kSeg2DpSym32Enc0SdpAudio0 + h,    "DP_SYM32_ENC_SDP_AUDIO_CONTROL0 allowed");
		checkAbs(2u, kSeg2DpSym32Enc0SdpGsp0 + h,      "DP_SYM32_ENC_SDP_GSP_CONTROL0 allowed");
		checkAbs(2u, kSeg2DpSym32Enc0SdpGsp0 + 11u + h,"DP_SYM32_ENC_SDP_GSP_CONTROL11 allowed");
		checkAbs(2u, kSeg2DpSym32Enc0VidCrc + h,       "DP_SYM32_ENC_VID_CRC_CONTROL allowed");
		checkAbs(2u, kSeg2DpSym32Enc0PixFmt + h,       "DP_SYM32_ENC_VID_PIXEL_FORMAT allowed");
		checkAbs(2u, kSeg2DpSym32Enc0VidMsa0 + h,      "DP_SYM32_ENC_VID_MSA0 allowed");
		checkAbs(2u, kSeg2DpSym32Enc0VidMsa0 + 8u + h, "DP_SYM32_ENC_VID_MSA8 allowed");
		checkAbs(2u, kSeg2DpSym32Enc0VidFifo + h,      "DP_SYM32_ENC_VID_FIFO_CONTROL allowed");
		checkAbs(2u, kSeg2DpSym32Enc0VidStream + h,    "DP_SYM32_ENC_VID_STREAM_CONTROL allowed");
		checkAbs(2u, kSeg2DpSym32Enc0VidVbid + h,      "DP_SYM32_ENC_VID_VBID_CONTROL allowed");
		checkAbs(2u, kSeg2DpSym32Enc0HblankCntl + h,   "DP_SYM32_ENC_HBLANK_CONTROL allowed");
		checkAbs(2u, kSeg2DpLinkEnc0ClkCntl + h,       "DP_LINK_ENC_CLOCK_CONTROL allowed");
		checkAbs(2u, kSeg2DpDphySym320Control + h,     "DP_DPHY_SYM32_CONTROL allowed");
		checkAbs(2u, kSeg2DpDphySym320Status + h,      "DP_DPHY_SYM32_STATUS allowed");
		checkAbs(2u, kSeg2DpDphySym320TpConfig + h,    "DP_DPHY_SYM32_TP_CONFIG allowed");
		checkAbs(2u, kSeg2DpDphySym320SatVc0 + h,      "DP_DPHY_SYM32_SAT_VC0 allowed");
		checkAbs(2u, kSeg2DpDphySym320SatUpdate + h,   "DP_DPHY_SYM32_SAT_UPDATE allowed");
		checkAbs(2u, kSeg2DpDphySym320VcRate0 + h,     "DP_DPHY_SYM32_VC_RATE_CNTL0 allowed");
		// Seg 3 DP_STREAM_MAPPER_CONTROL0..3
		checkAbs(3u, kSeg3DpStreamMapper0 + i,         "DP_STREAM_MAPPER_CONTROL0..3 allowed");
	}
}

// 2. Mandatory fail-closed negative UHBR gating (ALL 7+ required cases) + zero HPO writes on non-UHBR sinks!
void testFailClosedUhbrGatingAndZeroNonUhbrWrites() {
	using namespace rdna4aux;
	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const auto t4k240 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 240u, 352000u, 2500000000ULL);

	// Case 1: extCapPresent == 0 with garbage 0x2215 == 0xFF -> UHBR disabled!
	{
		DpcdCaps d = makeUhbrDpcd(0xffu, /*extCap=*/false, 0x03u);
		d.uhbrValid = true; // even if caller erroneously marked valid
		expect(validatedUhbrRatesMask(d) == 0u,
		       "Gate 1: extCapPresent==0 with garbage 0x2215==0xFF disables UHBR");
		const auto p = rdna4modeset::planMode(t4k160, d, 1900000u, 1800000u);
		expect(!p.useUhbr && p.tier == rdna4modeset::LinkTier::Hbr3_Dsc12,
		       "Gate 1: planMode falls back to 8b/10b HBR3+DSC when extCapPresent==0");
	}

	// Case 2: codingCap bit 1 == 0 with 0x2215 == 0x07 -> UHBR disabled!
	{
		DpcdCaps d = makeUhbrDpcd(0x07u, true, /*codingCap=*/0x01u);
		expect(validatedUhbrRatesMask(d) == 0u,
		       "Gate 2: codingCap bit1==0 with 0x2215==0x07 disables UHBR");
		const auto p = rdna4modeset::planMode(t4k160, d, 1900000u, 1800000u);
		expect(!p.useUhbr, "Gate 2: planMode never enables UHBR when codingCap bit1==0");
	}

	// Case 3: 0x2215 == 0xFF (all-ones bus error) -> UHBR disabled!
	{
		DpcdCaps d = makeUhbrDpcd(0xffu, true, 0x03u);
		expect(validatedUhbrRatesMask(d) == 0u,
		       "Gate 3: 0x2215==0xFF (stuck-high/bus error) disables UHBR");
	}

	// Case 4: 0x2215 == 0x01 (UHBR10 only) -> UHBR13.5 & UHBR20 strictly refused!
	{
		DpcdCaps d = makeUhbrDpcd(0x01u, true, 0x03u);
		expect(validatedUhbrRatesMask(d) == 0x01u &&
		       dpcdSupportsUhbrRate(d, kDpLinkRateUhbr10) &&
		       !dpcdSupportsUhbrRate(d, kDpLinkRateUhbr13_5) &&
		       !dpcdSupportsUhbrRate(d, kDpLinkRateUhbr20),
		       "Gate 4: 0x2215==0x01 admits UHBR10 only and refuses UHBR13.5/UHBR20");
		// 4K@160 8bpc uncompressed needs 33.8 Gbps -> fits UHBR10 (38.7 Gbps), never picks UHBR13.5/20!
		const auto p160 = rdna4modeset::planMode(t4k160, d, 1900000u, 1800000u, true, true, 8u, 8u);
		expect(p160.useUhbr && p160.targetLinkRate == kDpLinkRateUhbr10,
		       "Gate 4: UHBR10-only sink uses UHBR10 for 4K@160 8bpc");
		// 4K@240 8bpc uncompressed needs ~51 Gbps -> with ODM/high clock cap MUST use UHBR10+DSC, NEVER UHBR13.5/20!
		d.dscPeakThroughput0 = 0x06u; // 600 MP/s per slice -> 2400 MHz @ 4 slices
		const auto p240 = rdna4modeset::planMode(t4k240, d, 2500000u, 2500000u, true, true, 8u, 8u);
		expect(p240.useUhbr && p240.useDsc && p240.targetLinkRate == kDpLinkRateUhbr10,
		       "Gate 4: UHBR10-only sink never promotes to unadvertised UHBR13.5/20");
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const auto hpoHw = rdna4modeset::makeHpoHw(mock.makeHw());
		const auto tr13 = rdna4uhbr::trainUhbrLink(hpoHw, makeDpOut(), d, kDpLinkRateUhbr13_5, 4u, 0u, 1u);
		const auto tr20 = rdna4uhbr::trainUhbrLink(hpoHw, makeDpOut(), d, kDpLinkRateUhbr20, 4u, 0u, 1u);
		expect(tr13.status == rdna4uhbr::kTrainUnsupported && tr20.status == rdna4uhbr::kTrainUnsupported &&
		       mock.writeLog.empty() && mock.dpcdWriteLog.empty(),
		       "Gate 4: trainUhbrLink refuses unadvertised UHBR13.5/20 with zero HW/AUX writes");
	}

	// Case 5: 0x2215 == 0x05 (UHBR10 + UHBR13.5) -> UHBR20 strictly refused!
	{
		DpcdCaps d = makeUhbrDpcd(0x05u, true, 0x03u);
		expect(validatedUhbrRatesMask(d) == 0x05u &&
		       dpcdSupportsUhbrRate(d, kDpLinkRateUhbr10) &&
		       dpcdSupportsUhbrRate(d, kDpLinkRateUhbr13_5) &&
		       !dpcdSupportsUhbrRate(d, kDpLinkRateUhbr20),
		       "Gate 5: 0x2215==0x05 admits UHBR10+UHBR13.5 and strictly refuses UHBR20");
	}

	// Case 6: LTTPR repeater without 128b/132b -> UHBR disabled; LTTPR with subset -> intersected!
	{
		DpcdCaps d = makeUhbrDpcd(0x07u, true, 0x03u);
		d.lttprPresent = true;
		d.lttprRev = 0x14u;
		d.lttprRepeaterCount = 1u;
		d.lttprMaxLaneCount = 4u;
		d.lttprCodingCap = 0x00u; // repeater does NOT advertise 128b/132b!
		d.lttprUhbrRates = 0x07u;
		expect(validatedUhbrRatesMask(d) == 0u,
		       "Gate 6a: LTTPR repeater without 128b/132b coding cap disables UHBR");

		d.lttprCodingCap = 0x01u;
		d.lttprUhbrRates = 0x01u; // repeater only supports UHBR10
		expect(validatedUhbrRatesMask(d) == 0x01u &&
		       dpcdSupportsUhbrRate(d, kDpLinkRateUhbr10) &&
		       !dpcdSupportsUhbrRate(d, kDpLinkRateUhbr13_5) &&
		       !dpcdSupportsUhbrRate(d, kDpLinkRateUhbr20),
		       "Gate 6b: LTTPR repeater intersects sink UHBR rates down to UHBR10");
	}

	// Case 6c: a DP 2.1 monitor that keeps 1.2 in the base block and lists 1.4 in the extended block.
	{
		DpcdCaps d = makeUhbrDpcd(0x05u, true, 0x03u);
		d.dpcdRev = 0x12u;
		expect(validatedUhbrRatesMask(d) == 0x05u,
		       "Gate 6c: the extended DPCD revision decides when the extended block is present");
		d.extDpcdRev = 0x12u;
		expect(validatedUhbrRatesMask(d) == 0u, "Gate 6c: an extended revision below 1.4 disables UHBR");
		d.extDpcdRev = 0x14u;
		d.dpcdRev = 0x00u;
		expect(validatedUhbrRatesMask(d) == 0u, "Gate 6c: an empty base revision disables UHBR");
		d.dpcdRev = 0xffu;
		expect(validatedUhbrRatesMask(d) == 0u, "Gate 6c: a stuck-high base revision disables UHBR");
	}

	// Case 6d: 0x2217 reports the cable. Rates above the cable are not tried; 0 or 0xff says nothing.
	{
		DpcdCaps d = makeUhbrDpcd(0x07u, true, 0x03u);
		struct { uint8_t cable; uint8_t mask; } const cases[] = {
			{0x00u, 0x07u}, {0xffu, 0x07u}, {0x08u, 0x07u},
			{0x01u, 0x05u}, {0x09u, 0x05u}, {0x11u, 0x01u}, {0x19u, 0x01u}, // UHBR10: unknown, passive, active
			{0x05u, 0x05u}, {0x04u, 0x05u}, {0x15u, 0x05u},
			{0x02u, 0x07u}, {0x06u, 0x07u}, {0x12u, 0x03u}, {0x16u, 0x07u},
		};
		for (const auto &c : cases) {
			d.cableAttributes = c.cable;
			expect(validatedUhbrRatesMask(d) == c.mask, "Gate 6d: the cable rating limits the UHBR rates");
		}
		d.cableAttributes = 0x00u;
		struct { uint32_t mbps; uint8_t mask; } const boards[] = {
			{0u, 0x07u}, {8100u, 0x00u}, {10000u, 0x01u}, {13500u, 0x05u}, {20000u, 0x07u},
		};
		for (const auto &b : boards) {
			d.boardMaxMbps = b.mbps;
			expect(validatedUhbrRatesMask(d) == b.mask, "Gate 6d: the board rating limits the UHBR rates");
		}
		d.boardMaxMbps = 0u;
		d.uhbrRates = 0x05u;
		d.cableAttributes = 0x11u;
		const auto p = rdna4modeset::planMode(t4k160, d, 1900000u, 1800000u, true, true, 10u, 10u);
		expect(p.useUhbr && p.useDsc && p.bpc == 10u && p.targetLinkRate == kDpLinkRateUhbr10,
		       "Gate 6d: 4K160 10 bpc on an active UHBR10 cable uses UHBR10 with DSC, not UHBR13.5");
		d.cableAttributes = 0x01u;
		const auto q = rdna4modeset::planMode(t4k160, d, 1900000u, 1800000u, true, true, 10u, 10u);
		expect(q.useUhbr && !q.useDsc && q.bpc == 10u && q.targetLinkRate == kDpLinkRateUhbr13_5,
		       "Gate 6d: on a passive UHBR10 cable the same mode uses UHBR13.5 without DSC");
	}

	// Case 7: garnet-uhbr=0 kill-switch -> UHBR disabled; default absent -> ON!
	{
		expect(rdna4uhbr::boot_arg_enabled(false, 0u), "Gate 7: absent garnet-uhbr defaults ON");
		expect(rdna4uhbr::boot_arg_enabled(true, 1u), "Gate 7: garnet-uhbr=1 enables UHBR");
		expect(!rdna4uhbr::boot_arg_enabled(true, 0u), "Gate 7: garnet-uhbr=0 kill-switch disables UHBR");
		const DpcdCaps d = makeUhbrDpcd(0x07u, true, 0x03u);
		const auto pOff = rdna4modeset::planMode(t4k160, d, 1900000u, 1800000u, true, true, 10u, 10u,
		                                         /*allowOdm=*/true, /*allowUhbr=*/false);
		expect(!pOff.useUhbr && pOff.tier == rdna4modeset::LinkTier::Hbr3_Dsc12,
		       "Gate 7: allowUhbr=false forces 8b/10b HBR3+DSC even on full UHBR20 sink");
	}

	// Case 8: Non-DP output (!out.isDp) refused by trainUhbrLink with zero writes!
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		auto hdmiOut = makeDpOut();
		hdmiOut.isDp = false;
		const auto tr = rdna4uhbr::trainUhbrLink(rdna4modeset::makeHpoHw(mock.makeHw()),
		                                         hdmiOut, makeUhbrDpcd(), kDpLinkRateUhbr10, 4u, 0u, 1u);
		expect(tr.status == rdna4uhbr::kTrainInvalid && mock.writeLog.empty() && mock.dpcdWriteLog.empty(),
		       "Gate 8: non-DP output strictly refused by trainUhbrLink with zero writes");
	}

	// Case 9: ZERO HPO / 128b/132b register or DPCD writes during full applyMode() on a DP 1.4 sink!
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		DpcdCaps dp14 = makeUhbrDpcd(0xffu, /*extCap=*/false, 0x01u); // classic DP 1.4 sink + garbage 0x2215
		const auto out = makeDpOut();
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dp14, t4k160, 1900000u, 1800000u);
		expect(r.status == rdna4modeset::kOk && !r.uhbrActive && !r.rolledBack,
		       "DP 1.4 sink applyMode 4K@160Hz succeeds purely on 8b/10b HBR3+DSC");
		expect(!mock.wroteDpcd(0x0108u, 0x02u), "DP 1.4 sink: NEVER writes DPCD 0x0108=0x02 (128b/132b)");
		expect(!mock.wroteDpcdAddr(0x0111u), "DP 1.4 sink: NEVER writes DPCD 0x0111 (MSTM_CTRL)");
		expect(!mock.wroteDpcdAddr(0x0021u), "DP 1.4 sink: NEVER writes DPCD 0x0021 (read-only MSTM_CAP)");
		expect(!mock.wroteAnyAbsRange(kSeg2 + rdna4uhbr::kSeg2DpStreamEnc0ClkCntl,
		                              kSeg2 + rdna4uhbr::kSeg2DpDphySym320TpConfig + 3u * rdna4uhbr::kSeg2HpoStride),
		       "DP 1.4 sink: ZERO writes to HPO / DP_SYM32_ENC / DP_DPHY_SYM32 / APG / VPG5..8");
		expect(!mock.wroteAnyAbsRange(kSeg3 + rdna4uhbr::kSeg3HpoTopClkCntl,
		                              kSeg3 + rdna4uhbr::kSeg3DpStreamMapper0 + 5u),
		       "DP 1.4 sink: ZERO writes to HPO_TOP or DP_STREAM_MAPPER_CONTROL");
		expect(!mock.wroteAnyAbsRange(kSeg1 + rdna4uhbr::kSeg1Symclk32SeCntl,
		                              kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl),
		       "DP 1.4 sink: ZERO writes to SYMCLK32_SE/LE or DTBCLK_P_CNTL");
		expect(mock.hpoPhyEnableCalls == 0u && mock.hpoPhyFfeCalls == 0u && mock.deniedWrites == 0u,
		       "DP 1.4 sink: ZERO HPO DMUB calls and zero denied writes");
	}
}

// 3. Complete 128b/132b Link Training state machine + SAT/ACT/VC_RATE X.Y math
void test128b132bTrainingAndPayloadMath() {
	using namespace rdna4aux;
	using namespace rdna4uhbr;

	// DPCD 0x2216 interval decoding
	expect(dpcdAuxRdIntervalUs128b132b(0x00u) == 2000u, "0x2216=0x00 -> (0+1)*2ms = 2ms");
	expect(dpcdAuxRdIntervalUs128b132b(0x03u) == 8000u, "0x2216=0x03 -> (3+1)*2ms = 8ms");
	expect(dpcdAuxRdIntervalUs128b132b(0x80u) == 1000u, "0x2216=0x80 -> (0+1)*1ms = 1ms");
	expect(dpcdAuxRdIntervalUs128b132b(0x84u) == 5000u, "0x2216=0x84 -> (4+1)*1ms = 5ms");

	// VC_RATE X.Y & payload slot math (pure 64-bit, zero __uint128 division)
	{
		// 4K@160Hz (1408 MHz) * 10bpc (30bpp) = 42.24 Gbps on 4-lane UHBR13.5 (52.22 Gbps eff) -> ~52/63 slots
		const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const uint64_t req160Kbps = requiredRgbKbps(t160.pixelClockHz, 10u);
		const PayloadPlan p135 = computeUhbrPayloadSlots(req160Kbps, kDpLinkRateUhbr13_5, 4u);
		expect(p135.valid && p135.slots >= 48u && p135.slots <= 63u &&
		       p135.x >= 48u && p135.x <= p135.slots && p135.y < (1u << 25),
		       "UHBR13.5 4K@160 10bpc payload slots and X.Y within valid 63-slot MTP bounds");

		// 4K@240Hz (2124 MHz) * 10bpc (30bpp) = 63.72 Gbps on 4-lane UHBR20 (77.37 Gbps eff) -> ~53/63 slots
		const PayloadPlan p20 = computeUhbrPayloadSlots(requiredRgbKbps(2124000000ULL, 10u), kDpLinkRateUhbr20, 4u);
		expect(p20.valid && p20.slots >= 50u && p20.slots <= 63u,
		       "UHBR20 4K@240 10bpc fits uncompressed in <=63 MTP slots");

		// Oversubscribed mode (4K@240 10bpc on UHBR10) must fail cleanly
		const PayloadPlan pBad = computeUhbrPayloadSlots(requiredRgbKbps(2124000000ULL, 10u), kDpLinkRateUhbr10, 4u);
		expect(!pBad.valid, "Oversubscribed payload (>63 slots) cleanly rejected");

		const uint32_t hblankSym = computeHblankMinSymbolWidth(t160, uhbrStreamKbps(t160, 10u, false, 0u, 0u));
		expect(hblankSym == t160.hBlank * 30u / 128u, "HBLANK_MIN_SYMBOL_WIDTH follows the stream's own slots");
		// Same values as set_hpo_dp_hblank_min_symbol_width() for an 80-pixel CVT-RB2 HBLANK.
		rdna4edidmodes::DetailedTiming rb2 {};
		rb2.width = 1280u; // a whole number of 128-bit symbols at every depth below
		rb2.hBlank = 80u;
		rb2.pixelClockHz = 100000000ULL;
		expect(computeHblankMinSymbolWidth(rb2, uhbrStreamKbps(rb2, 10u, false, 0u, 0u)) == 18u, "10 bpc RGB: 80 px * 30 bpp");
		expect(computeHblankMinSymbolWidth(rb2, uhbrStreamKbps(rb2, 8u, false, 0u, 0u)) == 15u, "8 bpc RGB: 80 px * 24 bpp");
		expect(computeHblankMinSymbolWidth(rb2, uhbrStreamKbps(rb2, 10u, true, 0u, 12u * 16u)) == 7u, "DSC: 80 px * 12 bpp");

		// 4K@160 10 bpc at 15 bpp in 4 slices needs 36 slots; the bare pixel rate gives 35 and overflows.
		rdna4edidmodes::DetailedTiming dsc160 {};
		dsc160.width = 3840u;
		dsc160.height = 2160u;
		dsc160.hBlank = 160u;
		dsc160.vBlank = 40u;
		dsc160.pixelClockHz = 1408000000ULL;
		const uint64_t dscKbps = uhbrStreamKbps(dsc160, 10u, true, 4u, 15u * 16u);
		// (21120000 kbps of pixels + 360448 kbps of slice padding) * 1.006
		expect(dscKbps == 21609331ULL, "DSC stream carries 256 bits per slice and line on top of the pixels");
		// 4K@120 CTA timing, 30 bpp: 58.97 slots at the nominal link rate, 59.3 on a downspread link.
		rdna4edidmodes::DetailedTiming raw120 = dsc160;
		raw120.hBlank = 560u;
		raw120.vBlank = 90u;
		raw120.pixelClockHz = 1188000000ULL;
		expect(computeUhbrPayloadSlots(uhbrStreamKbps(raw120, 10u, false, 0u, 0u), kDpLinkRateUhbr10, 4u).slots == 60u,
		       "uncompressed 4K@120 on UHBR10 leaves room for spread spectrum");
		expect(computeUhbrPayloadSlots(dscKbps, kDpLinkRateUhbr10, 4u).slots == 36u, "4K@160 DSC on UHBR10 gets 36 slots");
		expect(computeHblankMinSymbolWidth(dsc160, dscKbps) == 19u, "4K@160 DSC blanking carries 19 symbols");
		// 1366 px * 24 bpp = 256.125 symbols, sent as 257.
		dsc160.width = 1366u;
		dsc160.pixelClockHz = 100000000ULL;
		expect(uhbrStreamKbps(dsc160, 8u, false, 0u, 0u) == 2422650ULL, "an uncompressed line is rounded up to whole symbols");
	}

	// Full 128b/132b LT state machine (TPS1 -> 2x TPS2+FFE -> CDS -> exit+ACTIVE) + LTTPR non-transparent
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		mock.eqLoopsBeforePass = 2u; // require 2 FFE iterations before EQ align
		mock.cdsPollsBeforePass = 2u;
		mock.intraHopPollsRemaining = 2u;

		auto dpcd = makeUhbrDpcd(0x07u, true, 0x03u);
		dpcd.lttprPresent = true;
		dpcd.lttprRev = 0x14u;
		dpcd.lttprRepeaterCount = 2u;
		dpcd.lttprMaxLaneCount = 4u;
		dpcd.lttprCodingCap = 0x01u;
		dpcd.lttprUhbrRates = 0x07u;

		const auto out = makeDpOut();
		const auto hw = mock.makeHw();
		const auto hpoHw = rdna4modeset::makeHpoHw(hw);
		const TrainResult tr = trainUhbrLink(hpoHw, out, dpcd, kDpLinkRateUhbr20, 4u, 0u, 1u);
		expect(tr.status == kTrainOk && !tr.auxDead && tr.eqLoops == 2u,
		       "128b/132b LT passes TPS1 -> 2x TPS2/FFE -> CDS -> exit+ACTIVE with LTTPR");
		expect(mock.wroteDpcd(0xf0003u, 0xaau), "LTTPR non-transparent mode (0xF0003=0xAA) written");
		expect(mock.wroteDpcd(0x0108u, 0x02u), "DPCD 0x0108=0x02 (128b/132b coding) written");
		expect(mock.wroteDpcd(0x0100u, kDpLinkRateUhbr20), "DPCD 0x0100=0x02 (UHBR20) written");
		expect(mock.wroteDpcd(0x0102u, 0x01u) && mock.wroteDpcd(0x0102u, 0x02u) &&
		       mock.wroteDpcd(0x0102u, 0x03u) && !mock.wroteDpcd(0x0102u, 0x07u) && mock.wroteDpcd(0x0102u, 0x00u),
		       "DPCD 0x0102 transitioned cleanly through TPS1(1) -> TPS2(2) -> CDS(3) -> OFF(0)");
		expect(mock.hpoPhyFfeCalls >= 2u && mock.lastFfePreset == 3u,
		       "TX FFE preset loop updated DMUB action=3 to sink-requested preset 3");
		expect((mock.regs[kSeg2 + kSeg2DpDphySym320Control + 1u * kSeg2HpoStride] & 0x33u) ==
		       ((kDphyModeActive << 4) | 1u),
		       "DP_DPHY_SYM32_CONTROL set to DPHY_RESET=0, DPHY_ENABLE=1, MODE=ACTIVE(2)");
		expect(mock.dpcd[0x0205u] == 0x00u, "Polled DPCD 0x0205 INTRA_HOP_AUX_REPLY_INDICATION cleared");
		expect(mock.deniedWrites == 0u, "128b/132b LT stays 100% inside DCN41 allowlist");

		// Program SST MST-framed payload + SAT + ACT + VC_RATE + HBLANK
		const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const PayloadPlan pp = computeUhbrPayloadSlots(requiredRgbKbps(t160.pixelClockHz, 10u), kDpLinkRateUhbr20, 4u);
		const uint32_t hblankSym = computeHblankMinSymbolWidth(t160, uhbrStreamKbps(t160, 10u, false, 0u, 0u));
		expect(programUhbrPayload(hpoHw, out, 0u, 1u, pp, hblankSym),
		       "programUhbrPayload writes MSTM_CTRL, 0x2C0/0x1C0..0x1C2, SAT_VC0, SAT_UPDATE, ACT, VC_RATE");
		expect(mock.dpcd[0x0111u] == 0u && !mock.wroteDpcd(0x0111u, 0x01u), "one stream never switches the sink to MST (0x0111 stays 0)");
		expect(!mock.wroteDpcdAddr(0x0021u), "read-only MSTM_CAP (0x0021) is never written");
		expect(mock.wroteDpcd(0x01c0u, 0x01u) && mock.dpcd[0x01c1u] == 0u && mock.dpcd[0x01c2u] == pp.slots,
		       "DPCD payload table 0x01C0..0x01C2 allocated VCID=1 start=0 slots=pp.slots");
		expect(((mock.regs[kSeg2 + kSeg2DpDphySym320SatVc0 + 1u * kSeg2HpoStride] >> 8) & 0x7fu) == pp.slots,
		       "DP_DPHY_SYM32_SAT_VC0 programmed with exact slot count");
		expect(mock.deniedWrites == 0u, "programUhbrPayload stays 100% inside DCN41 allowlist");
	}

	// Every HPO packet lands in its own VPG slot: DSC parameters in 11..14, others untouched by them.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const auto hpoHw = rdna4modeset::makeHpoHw(mock.makeHw());
		uint8_t pps[128];
		for (uint32_t i = 0u; i < 128u; ++i) pps[i] = static_cast<uint8_t>(i + 1u);
		const uint8_t hdr[4] = { 0x00u, 0x87u, 0x1du, 0x4cu };
		const uint8_t body[32] = { 0x01u, 0x1au };
		expect(configureHpoDscPps(hpoHw, 0u, true, pps) && uploadHpoVpgGenericPacket(hpoHw, 0u, 3u, hdr, body, true),
		       "HPO DSC parameters and HDR packet uploaded");
		bool ppsOk = true;
		for (uint32_t i = 0u; i < 128u; ++i) {
			const uint32_t w = mock.hpoVpg[11u + i / 32u][1u + (i % 32u) / 4u];
			ppsOk &= ((w >> ((i % 4u) * 8u)) & 0xffu) == pps[i];
		}
		for (uint32_t i = 0u; i < 4u; ++i) ppsOk &= mock.hpoVpg[11u + i][0] == 0x007f1000u;
		expect(ppsOk, "VPG slots 11..14 hold the 128-byte PPS with its SDP header");
		expect(mock.hpoVpg[3][0] == 0x4c1d8700u && mock.hpoVpg[3][1] == 0x00001a01u && mock.hpoVpg[0][0] == 0u,
		       "the HDR packet goes to slot 3 and leaves slot 0 alone");
	}

	// A repeater left in non-transparent mode by 128b/132b training goes back to transparent
	// before 8b/10b training sets up the link.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		auto dpcd = makeUhbrDpcd(0x07u, true, 0x03u);
		dpcd.lttprPresent = true;
		dpcd.lttprRev = 0x14u;
		dpcd.lttprRepeaterCount = 2u;
		dpcd.lttprMaxLaneCount = 4u;
		dpcd.lttprCodingCap = 0x01u;
		dpcd.lttprUhbrRates = 0x07u;

		const auto out = makeDpOut();
		const auto hw = mock.makeHw();
		const auto hpoHw = rdna4modeset::makeHpoHw(hw);
		(void)trainUhbrLink(hpoHw, out, dpcd, kDpLinkRateUhbr20, 4u, 0u, 1u);
		const size_t mark = mock.dpcdWriteLog.size();
		(void)rdna4modeset::trainDpLink(hw, out, dpcd, 0x1eu, 4u, false);
		size_t transparentAt = SIZE_MAX, linkCfgAt = SIZE_MAX, mstOffAt = SIZE_MAX;
		for (size_t i = mark; i < mock.dpcdWriteLog.size(); ++i) {
			const auto &kv = mock.dpcdWriteLog[i];
			if (kv.first == 0xf0003u && kv.second == 0x55u && transparentAt == SIZE_MAX) transparentAt = i;
			if (kv.first == 0x0111u && kv.second == 0x00u && mstOffAt == SIZE_MAX) mstOffAt = i;
			if (kv.first == 0x0100u && linkCfgAt == SIZE_MAX) linkCfgAt = i;
		}
		expect(linkCfgAt != SIZE_MAX && transparentAt < linkCfgAt,
		       "8b/10b training writes 0xF0003=0x55 before the link configuration");
		expect(mstOffAt < linkCfgAt, "8b/10b training clears MSTM_CTRL (0x0111) before the link configuration");
		mock.dpcdWriteLog.clear();
		teardownHpoToDio(hpoHw, out, 0u, 1u, /*resetDpcdTo8b10b=*/true);
		expect(mock.wroteDpcd(0x0111u, 0x00u) && !mock.wroteDpcdAddr(0x0021u),
		       "HPO teardown clears MSTM_CTRL at 0x0111");

		MockUhbrDcn plain;
		plain.initLiveDio4k60();
		const auto plainHw = plain.makeHw();
		(void)rdna4modeset::trainDpLink(plainHw, out, makeUhbrDpcd(0x07u, true, 0x03u), 0x1eu, 4u, false);
		expect(!plain.wroteDpcdAddr(0xf0003u), "no repeater: 0xF0003 is never written");
	}

	// LT_FAILED immediate abort
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		mock.injectLtFailed = true;
		const TrainResult tr = trainUhbrLink(rdna4modeset::makeHpoHw(mock.makeHw()),
		                                     makeDpOut(), makeUhbrDpcd(), kDpLinkRateUhbr20, 4u, 0u, 1u);
		expect(tr.status == kTrainLtFailed, "DP_LANE_ALIGN LT_FAILED_128B_132B aborts immediately");
	}
}

// HPO encoder registers are only touched while their clocks run, and an 8b/10b head keeps its pixel clock.
void testHpoClockOrder() {
	using namespace rdna4aux;
	using namespace rdna4uhbr;
	const auto dpcd = makeUhbrDpcd(0x07u, true, 0x03u);

	// Every head, every stream encoder: DTBCLK_P{otg} from DPREFCLK, DPSTREAMCLK{se} from that OTG's DTBCLK_P.
	for (uint32_t otg = 0u; otg < 4u; ++otg) {
		const uint32_t se = 3u - otg;
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		mock.regs[kSeg1 + kSeg1DtbclkPCntl] = 0u;
		const auto hpoHw = rdna4modeset::makeHpoHw(mock.makeHw());
		const auto out = makeDpOut(otg);
		const TrainResult tr = trainUhbrLink(hpoHw, out, dpcd, kDpLinkRateUhbr10, 4u, se, 1u);
		expect(tr.status == kTrainOk && enableHpoStream(hpoHw, se, 1u), "UHBR10 trains and the stream encoder starts");
		expect(((mock.regs[kSeg1 + kSeg1DtbclkPCntl] >> (otg * 3u)) & 7u) == 4u,
		       "DTBCLK_P{otg} = DPREFCLK (0) + EN, never the DTBCLK0 nobody starts");
		expect(((mock.regs[kSeg1 + kSeg1DpstreamclkCntl] >> (se * 4u)) & 0xfu) == (8u | otg),
		       "DPSTREAMCLK{se} selects the DTBCLK_P of its own OTG");
		expect((mock.regs[kSeg3 + kSeg3HpoTopClkCntl] & 0x003f0033u) == 0x003f0033u,
		       "HPO_TOP ungates DISPCLK, SOCCLK, DPSTREAMCLK and SYMCLK32");
		expect(mock.stoppedClockAccesses == 0u, "bring-up never touches an HPO encoder on a stopped clock");
		expect(mock.regs[kSeg2 + kSeg2PhyASymclkCntl + 1u] == 1u, "PHYSYMCLK stays with the transmitter firmware");

		teardownHpoToDio(hpoHw, out, se, 1u, /*resetDpcdTo8b10b=*/true);
		expect(((mock.regs[kSeg1 + kSeg1DtbclkPCntl] >> (otg * 3u)) & 7u) == 4u,
		       "teardown keeps DTBCLK_P{otg}: DP_DTO of the 8b/10b link runs from it");
		expect(mock.regs[kSeg2 + kSeg2PhyASymclkCntl + 1u] == 1u, "teardown leaves PHYSYMCLK alone");
		expect((mock.regs[kSeg1 + rdna4uhbr::kSeg1Symclk32LeCntl] | mock.regs[kSeg1 + kSeg1Symclk32SeCntl] |
		        mock.regs[kSeg1 + kSeg1DpstreamclkCntl]) == 0u, "teardown parks the HPO clocks");
		(void)hpoHw.rdSeg(hpoHw.cookie, 2u, kSeg2DpDphySym320Status + kSeg2HpoStride);
		(void)hpoHw.rdSeg(hpoHw.cookie, 2u, kSeg2DpSym32Enc0Control + se * kSeg2HpoStride);
		expect(mock.stoppedClockAccesses == 0u, "teardown never touches an HPO encoder on a stopped clock");
	}

	// The transmitter command returns but its clock never comes up: give up without reading the encoder.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		mock.deadPhyD32 = true;
		const auto hpoHw = rdna4modeset::makeHpoHw(mock.makeHw());
		const TrainResult tr = trainUhbrLink(hpoHw, makeDpOut(), dpcd, kDpLinkRateUhbr10, 4u, 0u, 1u);
		expect(tr.status == kTrainPhyFailed, "no PHYD32CLK: training reports a PHY failure");
		teardownHpoToDio(hpoHw, makeDpOut(), 0u, 1u, /*resetDpcdTo8b10b=*/true);
		expect(mock.stoppedClockAccesses == 0u, "no PHYD32CLK: the encoder registers are left alone");
	}

	// The transmitter firmware hands the link encoder over already enabled: every training still resets it,
	// and every stop waits until it is idle before its clock goes off.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const auto hpoHw = rdna4modeset::makeHpoHw(mock.makeHw());
		const auto out = makeDpOut();
		for (uint32_t n = 1u; n <= 3u; ++n) {
			mock.dphyStatus = 1u;
			expect(trainUhbrLink(hpoHw, out, dpcd, kDpLinkRateUhbr10, 4u, 0u, 1u).status == kTrainOk, "UHBR10 trains");
			expect(mock.dphyResets == n, "training resets a link encoder that is already enabled");
			expect(mock.dphyStatus == 1u, "the link encoder runs after training");
			teardownHpoToDio(hpoHw, out, 0u, 1u, /*resetDpcdTo8b10b=*/false);
			expect(mock.dphyClockCuts == 0u, "the link encoder is idle before its clock goes off");
		}
	}

	// Allocating time slots writes the table and nothing else. A monitor that handles MSTM_CTRL or a second
	// status clear late would drop the table it just got.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const auto hpoHw = rdna4modeset::makeHpoHw(mock.makeHw());
		const auto out = makeDpOut();
		const PayloadPlan pp = computeUhbrPayloadSlots(20000000ULL, kDpLinkRateUhbr10, 4u);
		mock.dpcd[0x0111u] = 1u;
		expect(trainUhbrLink(hpoHw, out, dpcd, kDpLinkRateUhbr10, 4u, 0u, 1u).status == kTrainOk &&
		       mock.dpcd[0x0111u] == 0u, "training clears a stale MSTM_CTRL");
		mock.dpcdWriteLog.clear();
		expect(enableHpoStream(hpoHw, 0u, 1u) && programUhbrPayload(hpoHw, out, 0u, 1u, pp, 7u), "payload allocated");
		const std::vector<std::pair<uint32_t, uint8_t>> want = {
			{ 0x02c0u, 1u }, { 0x01c0u, 1u }, { 0x01c1u, 0u }, { 0x01c2u, static_cast<uint8_t>(pp.slots) } };
		expect(mock.dpcdWriteLog == want, "the payload allocation writes the table and nothing else");
	}

	// Display sleep and wake on a live 128b/132b link.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const auto hw = mock.makeHw();
		const auto hpoHw = rdna4modeset::makeHpoHw(hw);
		const auto out = makeDpOut(0u, 1u, 1u, /*isHpo=*/true, 0u, 1u);
		const PayloadPlan pp = computeUhbrPayloadSlots(20000000ULL, kDpLinkRateUhbr10, 4u);
		expect(trainUhbrLink(hpoHw, out, dpcd, kDpLinkRateUhbr10, 4u, 0u, 1u).status == kTrainOk &&
		       enableHpoStream(hpoHw, 0u, 1u) && programUhbrPayload(hpoHw, out, 0u, 1u, pp, 7u) &&
		       unblankHpoStream(hpoHw, 0u, 0u), "live UHBR10 link");
		rdna4dpms::DpSavedState saved {};
		mock.dpcdWriteLog.clear();
		(void)rdna4dpms::dpStreamOff(hw, out, &saved);
		size_t freedAt = SIZE_MAX, d3At = SIZE_MAX;
		for (size_t i = 0u; i < mock.dpcdWriteLog.size(); ++i) {
			const auto &w = mock.dpcdWriteLog[i];
			if (w.first == 0x01c2u && w.second == 0u) freedAt = i;
			if (w.first == 0x0600u && w.second == 2u && d3At == SIZE_MAX) d3At = i;
		}
		expect(freedAt < d3At && d3At != SIZE_MAX, "display sleep frees the time slots before the sink goes to D3");
		expect(saved.hpoPayload.valid && saved.hpoPayload.slots == pp.slots, "display sleep remembers the payload");
		(void)hpoHw.rdSeg(hpoHw.cookie, 2u, kSeg2DpDphySym320Status + kSeg2HpoStride);
		(void)hpoHw.rdSeg(hpoHw.cookie, 2u, kSeg2DpSym32Enc0Control);
		expect(mock.stoppedClockAccesses == 0u, "display sleep parks the HPO clocks before the PHY goes off");
		const uint8_t caps[16] = { 0x12u, 0x14u, 0xc4u, 0x81u, 0x01u, 0x00u, 0x03u, 0xc0u,
		                           0x02u, 0x02u, 0x06u, 0x00u, 0x00u, 0x00u, 0x81u, 0x00u };
		for (uint32_t i = 0u; i < 16u; ++i) {
			mock.dpcd[i] = caps[i];
			mock.dpcd[0x2200u + i] = (i == 0u) ? 0x14u : (i == 1u) ? 0x1eu : caps[i];
		}
		mock.dpcd[0x2215u] = 0x05u;
		mock.dpcdWriteLog.clear();
		(void)rdna4dpms::dpStreamWake(hw, out, nullptr, saved);
		expect(mock.stoppedClockAccesses == 0u, "display wake never touches an HPO encoder on a stopped clock");
		expect(!mock.wroteDpcd(0x0111u, 0x01u) && mock.wroteDpcd(0x01c0u, 0x01u) && mock.dpcd[0x01c1u] == 0u &&
		       mock.dpcd[0x01c2u] == pp.slots,
		       "display wake gives the sink its payload table back");
	}
}

// 4. End-to-end DIO<->HPO modeset, dynamic fallback ladder, fast-abort, DegradedLinkCap, and atomic rollback!
void testModesetUhbrFallbackLadderAndRollback() {
	using namespace rdna4aux;
	using namespace rdna4modeset;
	const auto out = makeDpOut();
	const auto dpcd = makeUhbrDpcd(0x07u, true, 0x03u);
	const auto t4k60  = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u, 352000u, 1420000000ULL);
	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);

	// 4a. Happy path: DIO 4K@60 -> HPO UHBR13.5 uncompressed 4K@160 (prefers uncompressed UHBR over DSC!) -> back to DIO 4K@60
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const auto hw = mock.makeHw();
		const ApplyResult rUp = applyMode(hw, out, dpcd, t4k160, 1900000u, 1800000u,
		                                  true, true, false, 10u, 10u);
		expect(rUp.status == rdna4modeset::kOk && !rUp.rolledBack && rUp.uhbrActive &&
		       rUp.tierUsed == LinkTier::Uhbr13_5 && rUp.trainedLinkRate == kDpLinkRateUhbr13_5 &&
		       rUp.dscBppX16 == 0u && rUp.fallbackSteps == 0u,
		       "4K@160 10bpc on UHBR sink selects uncompressed UHBR13.5 over DSC");
		expect(((mock.regs[kSeg2 + rdna4uhbr::kSeg2Otg0Control] >> 20) & 3u) == rdna4uhbr::kOtgOutMuxHpoDp,
		       "OTG_OUT_MUX switched cleanly to HPO DP (2)");
		expect(mock.dpcd[0x0108u] == 0x02u && mock.dpcd[0x0100u] == kDpLinkRateUhbr13_5,
		       "DPCD 0x0108=0x02 and 0x0100=UHBR13.5 active");
		expect(mock.deniedWrites == 0u, "DIO->HPO modeset zero denied writes");

		// Pre-unblank HPO HDR10 in applyMode(): programs HPO VPG0/VPG3 + VID_MSA7 MISC1[6] + GSP0/GSP3 atomically.
		{
			MockUhbrDcn hdrMock;
			hdrMock.initLiveDio4k60();
			auto dpcdVsc = dpcd;
			dpcdVsc.dprxFeature = 0x08u;
			const HdrMeta meta = defaultBt2020HdrMeta();
			const ApplyResult rHdr = applyMode(hdrMock.makeHw(), out, dpcdVsc, t4k160, 1900000u, 1800000u,
			                                   true, true, false, 10u, 10u, 1, nullptr, true, nullptr, &meta);
			expect(rHdr.status == rdna4modeset::kOk && !rHdr.rolledBack && rHdr.uhbrActive &&
			       rHdr.hdr10Applied && rHdr.hdr10UsedVsc,
			       "HPO UHBR applyMode with hdrMeta applies HDR10 + VSC atomically before unblank");
			expect((hdrMock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0] & 1u) != 0u &&
			       (hdrMock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + 3u] & 1u) != 0u &&
			       (hdrMock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + 7u] & (0x40u << 24)) != 0u &&
			       hdrMock.deniedWrites == 0u,
			       "HPO applyMode leaves GSP0+GSP3+VID_MSA7 MISC1[6] armed with zero denied writes");
		}

		// Transition HPO -> DIO back to 4K@60Hz (fits HBR2 8b/10b)
		auto hpoOut = out;
		hpoOut.isHpo = true;
		hpoOut.outMux = rdna4uhbr::kOtgOutMuxHpoDp;
		hpoOut.hpoStreamEnc = 0u;
		hpoOut.hpoLinkEnc = 1u;
		auto dpcdLive = dpcd;
		dpcdLive.curLinkBwSet = kDpLinkRateUhbr13_5;
		const ApplyResult rDn = applyMode(hw, hpoOut, dpcdLive, t4k60, 1900000u, 1800000u,
		                                  true, true, false, 10u, 10u);
		expect(rDn.status == rdna4modeset::kOk && !rDn.rolledBack && !rDn.uhbrActive,
		       "HPO->DIO transition back to 4K@60Hz succeeds cleanly");
		expect(((mock.regs[kSeg2 + rdna4uhbr::kSeg2Otg0Control] >> 20) & 3u) == rdna4uhbr::kOtgOutMuxDio,
		       "OTG_OUT_MUX restored to DIO (0) on HPO->DIO transition");
		expect(mock.dpcd[0x0108u] == 0x01u, "DPCD 0x0108 reset to 0x01 (8b/10b) on HPO->DIO");
		expect(mock.deniedWrites == 0u, "HPO->DIO transition zero denied writes");
		expect(mock.stoppedClockAccesses == 0u, "DIO->HPO->DIO never touches an HPO encoder on a stopped clock");
		expect((mock.regs[kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl] & 7u) == 4u, "HPO->DIO keeps the pixel clock source");
	}

	// 4a2. Mode changes on a live UHBR10 link: every one trains again, with the sink DSC state set
	//      before the training, and takes the running link down first.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const auto hw = mock.makeHw();
		auto cable10 = dpcd;
		cable10.cableAttributes = 0x11u;
		const auto gsp11 = [&]() { return mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + 11u] & 1u; };
		const auto pixFmtDsc = [&]() { return mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0PixFmt] & 1u; };
		const ApplyResult r160 = applyMode(hw, out, cable10, t4k160, 1900000u, 1800000u, true, true, false, 10u, 10u);
		expect(r160.status == rdna4modeset::kOk && r160.uhbrActive && r160.trainedLinkRate == kDpLinkRateUhbr10 &&
		       r160.dscBppX16 != 0u && mock.dpcd[0x0160u] == 1u && gsp11() == 1u && pixFmtDsc() == 1u,
		       "4K@160 on a UHBR10 cable uses DSC");

		auto hpoOut = out;
		hpoOut.isHpo = true;
		hpoOut.outMux = rdna4uhbr::kOtgOutMuxHpoDp;
		hpoOut.hpoStreamEnc = 0u;
		hpoOut.hpoLinkEnc = 1u;
		auto live10 = cable10;
		live10.curLinkBwSet = kDpLinkRateUhbr10;
		live10.curCodingSet = rdna4uhbr::kDpCoding128b132b;
		live10.curDscEnable = 1u;
		const auto t4k120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
		const uint32_t trainedOnce = mock.hpoPhyEnableCalls;
		const ApplyResult r120 = applyMode(hw, hpoOut, live10, t4k120, 1900000u, 1800000u, true, true, false, 10u, 10u);
		expect(r120.status == rdna4modeset::kOk && r120.uhbrActive && r120.dscBppX16 == 0u && pixFmtDsc() == 0u,
		       "4K@120 fits UHBR10 without DSC");
		expect(mock.dpcd[0x0160u] == 0u && gsp11() == 0u, "leaving DSC on a live UHBR link turns it off in the sink");
		expect(mock.hpoPhyEnableCalls == trainedOnce + 1u && mock.sinkDscAtTrain == 0u && mock.hpoPhyOnTwice == 0u,
		       "4K@160 to 4K@120 stops the link, turns sink DSC off and trains again");

		live10.curDscEnable = 0u;
		const ApplyResult rBack = applyMode(hw, hpoOut, live10, t4k160, 1900000u, 1800000u, true, true, false, 10u, 10u);
		expect(rBack.status == rdna4modeset::kOk && rBack.dscBppX16 != 0u && mock.dpcd[0x0160u] == 1u &&
		       gsp11() == 1u && pixFmtDsc() == 1u, "going back to 4K@160 turns DSC on again");
		expect(mock.hpoPhyEnableCalls == trainedOnce + 2u && mock.sinkDscAtTrain == 1u && mock.hpoPhyOnTwice == 0u,
		       "4K@120 to 4K@160 turns sink DSC on before it trains again");

		expect(mock.hpoOffUnclean == 0u && mock.trainedAsleep == 0u &&
		       mock.writesWhileAsleep == 0u && mock.dpcd[0x0600u] == 1u,
		       "a mode change frees the time slots and puts the sink in D3 before the link stops");
		mock.hpoPhyOnTwice = 0u;
		live10.curDscEnable = 1u;
		const HdrMeta hdrOn = defaultBt2020HdrMeta();
		const ApplyResult rHdrOn = applyMode(hw, hpoOut, live10, t4k160, 1900000u, 1800000u, true, true, false, 10u, 10u,
		                                     1, nullptr, true, nullptr, &hdrOn, /*hdrStateChanged=*/true);
		expect(rHdrOn.status == rdna4modeset::kOk && rHdrOn.uhbrActive && rHdrOn.hdr10Applied &&
		       mock.hpoPhyEnableCalls == trainedOnce + 2u && mock.dpcd[0x0160u] == 1u && gsp11() == 1u,
		       "an HDR switch in the same mode keeps the link and DSC");
		const ApplyResult rForce = applyMode(hw, hpoOut, live10, t4k160, 1900000u, 1800000u, true, true, true, 10u, 10u);
		expect(rForce.status == rdna4modeset::kOk && rForce.uhbrActive && mock.hpoPhyEnableCalls == trainedOnce + 3u &&
		       mock.hpoPhyOnTwice == 0u && mock.stoppedClockAccesses == 0u,
		       "retraining a live UHBR link switches its transmitter off first");
	}

	// 4b0. Only UHBR13.5 fails, as on a UHBR10 cable that is too long for it: the same mode uses UHBR10 with DSC.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		mock.failUhbrMinKbpsTier = 2u;
		DegradedLinkCap cap {};
		const ApplyResult r = applyMode(mock.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
		                                true, true, false, 10u, 10u, -1, nullptr, true, &cap);
		expect(r.status == rdna4modeset::kOk && !r.rolledBack && r.uhbrActive &&
		       r.trainedLinkRate == kDpLinkRateUhbr10 && r.dscBppX16 != 0u && mock.dpcd[0x0160u] == 1u,
		       "a failed UHBR13.5 training falls back to UHBR10 with DSC");
		expect(cap.active && !cap.allows(true, kDpLinkRateUhbr13_5) && cap.allows(true, kDpLinkRateUhbr10),
		       "only UHBR13.5 is skipped until the next hot plug");
		expect(mock.stoppedClockAccesses == 0u, "the fallback to UHBR10 keeps every clock it uses running");
	}

	// 4b. Dynamic fallback cascade: UHBR13.5 + UHBR10 fail LT -> resets 0x0108=0x01, tears down HPO, succeeds on HBR3+DSC!
	//     DegradedLinkCap remembers failure so next modeset starts directly on HBR3+DSC, and reset() restores UHBR on replug.
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		mock.failUhbrAll = true;
		DegradedLinkCap cap {};
		const ApplyResult rFb = applyMode(mock.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
		                                  true, true, false, 10u, 10u, -1, nullptr, true, &cap);
		expect(rFb.status == rdna4modeset::kOk && !rFb.rolledBack && !rFb.uhbrActive &&
		       rFb.trainedLinkRate == 0x1eu && rFb.dscBppX16 != 0u && rFb.fallbackSteps >= 2u,
		       "UHBR LT failure automatically cascades down to HBR3+DSC on DIO");
		expect(mock.dpcd[0x0108u] == 0x01u && mock.dpcd[0x0100u] == 0x1eu && mock.dpcd[0x0160u] == 0x01u,
		       "UHBR->8b/10b fallback resets DPCD 0x0108=0x01 and trains HBR3+DSC");
		expect(mock.phyEnableCalls >= 1u && mock.phyDisableCalls >= 1u,
		       "UHBR->8b/10b fallback re-enables DIO PHY cleanly after disabling it for UHBR");
		expect(((mock.regs[kSeg2 + rdna4uhbr::kSeg2Otg0Control] >> 20) & 3u) == rdna4uhbr::kOtgOutMuxDio,
		       "UHBR->8b/10b fallback tears down HPO back to DIO OTG_OUT_MUX=0");
		expect(mock.stoppedClockAccesses == 0u && (mock.regs[kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl] & 7u) == 4u,
		       "UHBR->8b/10b fallback keeps every clock it uses running");
		expect(cap.active && !cap.allows(true, kDpLinkRateUhbr10) && cap.allows(false, 0x1eu),
		       "DegradedLinkCap records UHBR failure ceiling while keeping HBR3 allowed");

		// A mode that needs DSC only on UHBR must not leave it on in the sink after the fallback.
		{
			MockUhbrDcn back;
			back.initLiveDio4k60();
			back.failUhbrAll = true;
			const ApplyResult rNone = applyMode(back.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
			                                    true, true, false, 10u, 10u);
			expect(rNone.status == rdna4modeset::kOk &&
			       back.dpcd[0x0160u] == (rNone.dscBppX16 != 0u ? 1u : 0u),
			       "sink DSC state matches the mode after a failed UHBR training");
		}

		// Next modeset with same DegradedLinkCap skips UHBR immediately (0 HPO calls, 0 fallback steps!)
		const uint32_t prevHpoCalls = mock.hpoPhyEnableCalls;
		auto dpcdAfter = dpcd;
		dpcdAfter.curLinkBwSet = 0x1eu;
		const ApplyResult rNext = applyMode(mock.makeHw(), out, dpcdAfter, t4k160, 1900000u, 1800000u,
		                                    true, true, false, 10u, 10u, -1, nullptr, true, &cap);
		expect(rNext.status == rdna4modeset::kOk && !rNext.uhbrActive && rNext.fallbackSteps == 0u &&
		       mock.hpoPhyEnableCalls == prevHpoCalls,
		       "Subsequent modeset honors DegradedLinkCap with zero UHBR thrashing");

		// Replug clears DegradedLinkCap -> UHBR is re-enabled!
		cap.reset();
		expect(!cap.active && cap.allows(true, kDpLinkRateUhbr20),
		       "DegradedLinkCap::reset() on HPD replug restores full UHBR eligibility");
	}

	// 4c. Dead AUX fast-abort: stops immediately well within monotonic budget (never stalls!)
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		mock.deadAux = true;
		const uint64_t t0 = mock.nowUs;
		const ApplyResult rDead = applyMode(mock.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
		                                    true, true, false, 10u, 10u);
		const uint64_t elapsedUs = mock.nowUs - t0;
		expect(rDead.status == kLinkTrainFailed && rDead.failedStage != nullptr &&
		       strcmp(rDead.failedStage, "uhbr-aux-dead") == 0,
		       "Dead AUX triggers immediate uhbr-aux-dead fast-abort");
		expect(mock.hpoPhyEnableCalls == 1u && mock.phyEnableCalls <= 3u && elapsedUs < 1000000ULL,
		       "Dead AUX never walks remaining ladder rungs and completes well under 1s");
	}

	// 4d. Total failure across all rungs (UHBR + HBR3 + HBR2) atomically restores pre-modeset HBR2 4K@60Hz!
	{
		MockUhbrDcn mock;
		mock.initLiveDio4k60();
		const uint32_t origHTot = mock.regs[kSeg2 + kSeg2Otg0HTotal];
		const uint32_t origDtoP = mock.regs[kSeg1 + kSeg1DpDto0Phase];
		mock.failUhbrAll = true;
		mock.fail8bAll = true;
		mock.fail8bMaxPhyEnables = 9u; // fail HBR3+DSC, HBR2+DSC and two lanes (3 each), allow rollback retrain (#10)
		const ApplyResult rTot = applyMode(mock.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
		                                   true, true, false, 10u, 10u);
		expect(rTot.status == kLinkTrainFailed && rTot.rolledBack,
		       "Total ladder exhaustion triggers atomic rollback");
		expect(mock.regs[kSeg2 + kSeg2Otg0HTotal] == origHTot &&
		       mock.regs[kSeg1 + kSeg1DpDto0Phase] == origDtoP &&
		       mock.dpcd[0x0108u] == 0x01u && mock.dpcd[0x0100u] == 0x14u &&
		       mock.dpcd[0x0160u] == 0x00u && mock.deniedWrites == 0u,
		       "Atomic rollback restores exact pre-modeset HBR2 4K@60Hz OTG/DTO/DPCD state");
	}

}

__attribute__((noinline)) void testLiveHpoFallbackAndRollback() {
	using namespace rdna4modeset;
	using namespace rdna4aux;

	MockUhbrDcn mock;
	mock.otg = 1u;
	mock.dig = 2u;
	mock.aux = 2u;
	mock.hpd = 2u;
	mock.initLiveDio4k60();
	const auto hw = mock.makeHw();
	const auto dioOut = makeDpOut(1u, 2u, 2u, /*isHpo=*/false, /*se=*/1u, /*le=*/2u);
	const auto hpoOut = makeDpOut(1u, 2u, 2u, /*isHpo=*/true, /*se=*/1u, /*le=*/2u);
	const uint32_t seOff = 1u * rdna4uhbr::kSeg2HpoStride;
	const uint32_t leOff = 2u * rdna4uhbr::kSeg2HpoStride;
	const auto tUw180 = rdna4edidmodes::makeCvtRb2Timing(5120u, 1440u, 180u, 440000u, 1500000000ULL);
	const auto t4k120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	auto dpcd135 = makeUhbrDpcd(0x05u, true, 0x03u); // UHBR10 + UHBR13.5
	dpcd135.dprxFeature = 0x08u;
	const HdrMeta hdrMeta = defaultBt2020HdrMeta();

	const ApplyResult rUp = applyMode(hw, dioOut, dpcd135, tUw180, 1900000u, 1800000u,
	                                  true, true, false, 10u, 10u, 1, nullptr, true, nullptr,
	                                  &hdrMeta, /*hdrStateChanged=*/true);
	expect(rUp.status == rdna4modeset::kOk && rUp.uhbrActive && rUp.trainedLinkRate == kDpLinkRateUhbr13_5 &&
	       rUp.dscBppX16 == 0u && rUp.hdr10Applied,
	       "Bring up live uncompressed UHBR13.5 + HDR10 on OTG1/SE1/LE2");
	const uint8_t savedSlots135 = mock.dpcd[0x01c2u];
	const uint32_t savedSat135 = mock.regs[kSeg2 + rdna4uhbr::kSeg2DpDphySym320SatVc0 + leOff];
	const uint32_t savedRate135 = mock.regs[kSeg2 + rdna4uhbr::kSeg2DpDphySym320VcRate0 + leOff + 1u];
	const uint32_t savedMsa4 = mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + seOff + 4u];
	const uint32_t savedMsa7 = mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + seOff + 7u];
	const uint32_t savedPixFmt135 = mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0PixFmt + seOff];

	auto live135 = dpcd135;
	live135.curLinkBwSet = kDpLinkRateUhbr13_5;
	live135.curCodingSet = rdna4uhbr::kDpCoding128b132b;
	mock.failUhbrMinKbpsTier = 2u;
	mock.injectFrameStall = true;
	auto hwStallRb = hw;
	hwStallRb.delayUs = [](void *c, uint32_t us) {
		auto *m = static_cast<MockUhbrDcn *>(c);
		if (m->injectFrameStall && m->dpcd[0x0100u] == rdna4aux::kDpLinkRateUhbr10 &&
		    m->dpcd[0x01c2u] != 0u) {
			m->failUhbrMinKbpsTier = 0u;
		}
		m->advanceTime(us);
	};
	const ApplyResult rRb135 = applyMode(hwStallRb, hpoOut, live135, t4k160, 1900000u, 1800000u,
	                                     true, true, false, 10u, 10u, 1);
	mock.injectFrameStall = false;
	mock.failUhbrMinKbpsTier = 0u;
	expect(rRb135.status == kRateMismatch && rRb135.rolledBack,
	       "Post-DSC failure on live UHBR13.5 -> UHBR10+DSC fallback rolls back cleanly");
	expect(mock.dpcd[0x0108u] == 0x02u && mock.dpcd[0x0100u] == kDpLinkRateUhbr13_5 &&
	       mock.dpcd[0x0160u] == 0u && mock.dpcd[0x01c2u] == savedSlots135 &&
	       mock.regs[kSeg2 + rdna4uhbr::kSeg2DpDphySym320SatVc0 + leOff] == savedSat135 &&
	       mock.regs[kSeg2 + rdna4uhbr::kSeg2DpDphySym320VcRate0 + leOff + 1u] == savedRate135,
	       "Live HPO rollback restores UHBR13.5 link, sink DSC=0, and exact MTP time-slot payload");
	expect((mock.regs[kSeg2 + rdna4uhbr::kSeg2DpStreamEnc0ClkCntl + seOff] & 1u) == 1u &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0Control + seOff] & 1u) == 1u &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidStream + seOff] & 0x101u) == 0x101u &&
	       mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0PixFmt + seOff] == savedPixFmt135 &&
	       mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + seOff + 4u] == savedMsa4 &&
	       mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + seOff + 7u] == savedMsa7 &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seOff + 0u] & 1u) == 1u &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seOff + 3u] & 1u) == 1u &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seOff + 11u] & 1u) == 0u &&
	       mock.stoppedClockAccesses == 0u && mock.hpoPhyOnTwice == 0u &&
	       mock.hpoOffUnclean == 0u && mock.deniedWrites == 0u,
	       "Live HPO rollback re-enables stream encoder, restores MSA/HDR10, clears temporary DSC, 0 stopped-clock hits");

	mock.failUhbrMinKbpsTier = 2u;
	DegradedLinkCap liveCap {};
	const ApplyResult rLiveFb = applyMode(hw, hpoOut, live135, t4k160, 1900000u, 1800000u,
	                                      true, true, false, 10u, 10u, 1, nullptr, true, &liveCap);
	mock.failUhbrMinKbpsTier = 0u;
	expect(rLiveFb.status == rdna4modeset::kOk && !rLiveFb.rolledBack && rLiveFb.uhbrActive &&
	       rLiveFb.trainedLinkRate == kDpLinkRateUhbr10 && rLiveFb.dscBppX16 != 0u &&
	       mock.dpcd[0x0160u] == 1u && mock.dpcd[0x01c2u] > 0u &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seOff + 11u] & 1u) == 1u &&
	       mock.stoppedClockAccesses == 0u && mock.hpoPhyOnTwice == 0u && mock.hpoOffUnclean == 0u,
	       "Live HPO UHBR13.5 failure falls back cleanly to UHBR10+DSC with 0 stopped-clock accesses");

	uint32_t savedPpsSlots[4][9] {};
	memcpy(savedPpsSlots, &mock.hpoVpg[11], sizeof(savedPpsSlots));
	const uint8_t savedSlots10 = mock.dpcd[0x01c2u];
	const uint32_t savedDscPps1 = mock.regs[kSeg2 + kSeg2Dscc0Pps0 + 1u * kSeg2DscStride + 1u];
	auto live10Dsc = dpcd135;
	live10Dsc.curLinkBwSet = kDpLinkRateUhbr10;
	live10Dsc.curCodingSet = rdna4uhbr::kDpCoding128b132b;
	live10Dsc.curDscEnable = 1u;
	memset(&mock.hpoVpg[11], 0, sizeof(savedPpsSlots));
	mock.injectFrameStall = true;
	const ApplyResult rRbDsc = applyMode(hw, hpoOut, live10Dsc, t4k120, 1900000u, 1800000u,
	                                     true, true, false, 10u, 10u, 1);
	mock.injectFrameStall = false;
	expect(rRbDsc.status == kRateMismatch && rRbDsc.rolledBack,
	       "Failed switch off live UHBR10+DSC rolls back compressed UHBR10 stream");
	expect(mock.dpcd[0x0160u] == 1u && mock.dpcd[0x0100u] == kDpLinkRateUhbr10 &&
	       mock.dpcd[0x01c2u] == savedSlots10 &&
	       mock.regs[kSeg2 + kSeg2Dscc0Pps0 + 1u * kSeg2DscStride + 1u] == savedDscPps1 &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0PixFmt + seOff] & 1u) == 1u &&
	       (mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seOff + 11u] & 1u) == 1u &&
	       memcmp(savedPpsSlots, &mock.hpoVpg[11], sizeof(savedPpsSlots)) == 0 &&
	       mock.stoppedClockAccesses == 0u && mock.deniedWrites == 0u,
	       "Live HPO DSC rollback restores DSCC registers, bit-exact VPG PPS slots 11..14, GSP11, and payload");

	mock.disconnectHpdOnTraining = true;
	const ApplyResult rDisc = applyMode(hw, hpoOut, live10Dsc, t4k120, 1900000u, 1800000u,
	                                    true, true, false, 10u, 10u, 1);
	expect(rDisc.status == kLinkTrainFailed && !rDisc.rolledBack &&
	       mock.stoppedClockAccesses == 0u && mock.deniedWrites == 0u,
	       "HPD disconnect during live-HPO modeset fails closed with 0 stopped-clock accesses");
}

// 5. UEFI-booted HPO DP detection in detectOutputForOtg() + unclocked HPO / HDMI FRL safety
void testUefiHpoDetectOutputForOtg() {
	MockUhbrDcn mock;
	mock.initLiveDio4k60();
	mock.phyD32On = 3;
	// Configure OTG0 with OTG_OUT_MUX=2 -> HPO SE 2 -> HPO LE 1 -> PHY 3 (AUX3/HPD3)
	mock.regs[kSeg2 + rdna4uhbr::kSeg2Otg0Control] = (rdna4uhbr::kOtgOutMuxHpoDp << 20) | 1u;
	mock.regs[kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl] = 4u; // DTBCLK_P0 enabled on DPREFCLK
	mock.regs[kSeg1 + rdna4uhbr::kSeg1DpstreamclkCntl] = (0u << 8) | (1u << 11); // SE2 -> OTG0, EN=1
	mock.regs[kSeg1 + rdna4uhbr::kSeg1Symclk32SeCntl] = (3u << 8) | (1u << 11);  // SE2 -> PHY3, EN=1
	mock.regs[kSeg2 + rdna4uhbr::kSeg2DpStreamEnc0ClkCntl + 2u * rdna4uhbr::kSeg2HpoStride] = 0x11111u;
	mock.regs[kSeg2 + rdna4uhbr::kSeg2DpStreamEnc0InputMux + 2u * rdna4uhbr::kSeg2HpoStride] = 0u; // OTG0
	mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0Control + 2u * rdna4uhbr::kSeg2HpoStride] = 1u;
	mock.regs[kSeg3 + rdna4uhbr::kSeg3DpStreamMapper0 + 2u] = 1u; // SE2 -> LE1
	mock.regs[kSeg2 + rdna4uhbr::kSeg2DpLinkEnc0ClkCntl + 1u * rdna4uhbr::kSeg2HpoStride] = 0x11u;
	mock.regs[kSeg2 + rdna4uhbr::kSeg2DpDphySym320Control + 1u * rdna4uhbr::kSeg2HpoStride] = 7u;
	mock.regs[kSeg1 + rdna4uhbr::kSeg1Symclk32LeCntl] = (3u << 4) | (1u << 7); // LE1 -> PHY3, EN=1
	mock.regs[kSeg2 + rdna4aux::kHpdStatus0 + 3u * rdna4aux::kHpdStride] = 0x12u;
	mock.regs[kSeg2 + rdna4aux::kAuxBase0 + 3u * rdna4aux::kAuxStride + rdna4aux::kAuxRegControl] = 1u | (3u << 20);

	const auto hw = mock.makeHw();
	const auto det = rdna4aux::detectOutputForOtg(hw.auxIo, 0u);
	expect(det.found && det.isDp && det.isHpo && det.outMux == 2u &&
	       det.otg == 0u && det.hpoStreamEnc == 2u && det.hpoLinkEnc == 1u &&
	       det.link == 3u && det.hpd == 3u && det.aux == 3u && det.auxValid &&
	       mock.stoppedClockAccesses == 0u,
	       "detectOutputForOtg detects UEFI-booted HPO DP (OTG0 -> SE2 -> LE1 -> PHY3/AUX3/HPD3)");

	// Regression: HDMI 2.1 FRL on OTG0 shares OTG_OUT_MUX == 2. Even if an idle HPO SE2
	// was previously used and torn down (CLOCK_EN=0 or CLOCK_ON_SYMCLK32=0), detectOutputForOtg
	// must perform ZERO reads of DP_SYM32_ENC* or DP_DPHY_SYM32* registers.
	struct StrictNoHpoRead {
		std::unordered_map<uint64_t, uint32_t> regs;
		uint32_t forbiddenHpoReads = 0u;
		uint32_t rd(uint32_t seg, uint32_t off) {
			if (seg == 2u) {
				for (uint32_t i = 0u; i < 4u; ++i) {
					const uint32_t h = i * rdna4aux::kHpoStride;
					if (off == rdna4aux::kHpoSym32Enc0Control + h ||
					    off == rdna4aux::kHpoSym32Enc0VidStreamCtl + h ||
					    off == rdna4aux::kHpoStreamEnc0InputMux + h ||
					    off == rdna4aux::kHpoDphySym320Control + h ||
					    (off >= rdna4aux::kHpoDphySym320SatVc0 + h &&
					     off < rdna4aux::kHpoDphySym320SatVc0 + h + 4u)) {
						++forbiddenHpoReads;
					}
				}
			}
			const uint64_t k = (static_cast<uint64_t>(seg) << 32) | off;
			return regs.count(k) ? regs[k] : 0u;
		}
	} frlGuard;
	frlGuard.regs[(2ULL << 32) | rdna4aux::kOtgControl0] = (2u << 20) | 1u;
	frlGuard.regs[(2ULL << 32) | rdna4aux::kSeg2HdmiStreamClkCntl] = 0x8u | 0u; // HDMISTREAMCLK0 EN=1 -> OTG0
	frlGuard.regs[(2ULL << 32) | (rdna4aux::kDigFeEnCntl0 + 2u * rdna4aux::kDigStride)] = 1u;
	frlGuard.regs[(2ULL << 32) | (rdna4aux::kDigFeCntl0 + 2u * rdna4aux::kDigStride)] = 0u; // OTG0
	frlGuard.regs[(2ULL << 32) | (rdna4aux::kDigBeEnCntl0 + 2u * rdna4aux::kDigStride)] = 1u;
	frlGuard.regs[(2ULL << 32) | (rdna4aux::kDigBeCntl0 + 2u * rdna4aux::kDigStride)] = 3u | (2u << 28);
	rdna4aux::Io frlIo {};
	frlIo.cookie = &frlGuard;
	frlIo.read = [](void *c, uint32_t off) -> uint32_t { return static_cast<StrictNoHpoRead *>(c)->rd(2u, off); };
	frlIo.readSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t { return static_cast<StrictNoHpoRead *>(c)->rd(seg, off); };
	const auto frlDet = rdna4aux::detectOutputForOtg(frlIo, 0u);
	expect(frlDet.found && !frlDet.isDp && !frlDet.isHpo && frlDet.dig == 2u &&
	       frlGuard.forbiddenHpoReads == 0u,
	       "detectOutputForOtg short-circuits HDMI 2.1 FRL (OTG_OUT_MUX=2) with zero DP_SYM32/DPHY reads");

	// Even without HDMISTREAMCLK_CNTL set, unclocked SE0..3 (CLOCK_EN=0 or CLOCK_ON_SYMCLK32=0)
	// must never be touched by detectOutputForOtg.
	frlGuard.regs[(2ULL << 32) | rdna4aux::kSeg2HdmiStreamClkCntl] = 0u;
	frlGuard.regs[(1ULL << 32) | rdna4aux::kHpoSeg1DpstreamclkCntl] = (1u << 7); // SE1 enabled in DCCG
	frlGuard.regs[(1ULL << 32) | rdna4aux::kHpoSeg1Symclk32SeCntl] = (1u << 7);  // SE1 enabled in DCCG
	frlGuard.regs[(2ULL << 32) | (rdna4aux::kHpoStreamEnc0ClkCntl + 1u * rdna4aux::kHpoStride)] = 0x00111u; // DISP+SOC ON, SYMCLK32 OFF!
	frlGuard.forbiddenHpoReads = 0u;
	const auto frlDetNoClk = rdna4aux::detectOutputForOtg(frlIo, 0u);
	expect(frlDetNoClk.found && !frlDetNoClk.isDp && !frlDetNoClk.isHpo &&
	       frlGuard.forbiddenHpoReads == 0u,
	       "detectOutputForOtg skips HPO SE when CLOCK_EN=0 or CLOCK_ON_SYMCLK32=0 with zero DP_SYM32 reads");
}

// 6. HPO HDR10, DSC PPS, VRR, Audio, and DMUB UHBR transmitter control wire layout
void testHpoPacketsAudioVrrAndDmub() {
	using namespace rdna4modeset;
	using namespace rdna4uhbr;

	MockUhbrDcn mock;
	mock.initLiveDio4k60();
	const auto hpoOut = makeDpOut(0u, 0u, 1u, /*isHpo=*/true, /*se=*/0u, /*le=*/1u);
	const auto hw = mock.makeHw();
	const uint32_t hoff = hpoOut.hpoStreamEnc * kSeg2HpoStride;

	// HPO HDR10 enter & exit
	auto dpcdHdr = makeUhbrDpcd(0x07u, true, 0x03u);
	dpcdHdr.dprxFeature = 0x08u; // DPCD 0x2210 bit 3: VSC SDP colorimetry supported
	HdrMeta meta {};
	meta.eotf = kHdrEotfPq;
	meta.metadataType = 0u;
	meta.maxLuminance = 1000u;
	expect(enterHdr10Signaling(hw, hpoOut, dpcdHdr, 10u, meta), "HPO enterHdr10Signaling succeeds");
	expect((mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + hoff] & 1u) != 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 3u + hoff] & 1u) != 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0VidMsa0 + 7u + hoff] & (0x40u << 24)) != 0u,
	       "HPO HDR10 enables GSP0+GSP3 and sets VID_MSA7 MISC1[6]");
	// beginHdr10Exit must re-arm HPO GSP3 to transmit EOTF=0 even if an 8-bpc modeset disabled it first.
	mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 3u + hoff] = 0u;
	expect(beginHdr10Exit(hw, hpoOut), "HPO beginHdr10Exit succeeds after GSP3 cleared");
	expect((mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + hoff] & 1u) == 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 3u + hoff] & 1u) != 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0VidMsa0 + 7u + hoff] & (0x40u << 24)) == 0u,
	       "HPO beginHdr10Exit clears GSP0 + MISC1[6] and re-arms GSP3 for EOTF=0");
	expect(exitHdr10Signaling(hw, hpoOut, 1000u), "HPO exitHdr10Signaling succeeds");
	expect((mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + hoff] & 1u) == 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 3u + hoff] & 1u) == 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0VidMsa0 + 7u + hoff] & (0x40u << 24)) == 0u,
	       "HPO HDR10 exit disables GSP0+GSP3 and clears VID_MSA7 MISC1[6]");

	// HPO DSC PPS (VPG5 slots 11..14 + VBID + DSCC) & HPO stream pixel format
	DscParams dsc {};
	expect(computeDscParams(3840u, 2160u, 4u, 108u, 13u, &dsc, true, 2u, 10u, 12u * 16u),
	       "computeDscParams valid for HPO DSC PPS test");
	expect(configureDscHardware(hw, hpoOut, true, &dsc), "HPO configureDscHardware(enable) succeeds");
	const auto t160Msa = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	expect(programHpoStreamMsa(makeHpoHw(hw), hpoOut.hpoStreamEnc, t160Msa, 10u, /*useDsc=*/true),
	       "HPO programHpoStreamMsa(useDsc=true) succeeds");
	expect((mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 11u + hoff] & 1u) != 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0PixFmt + hoff] & 1u) != 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0VidVbid + hoff] & 0xffff0000u) != 0u &&
	       mock.dpcd[0x0160u] == 1u,
	       "HPO DSC enables VPG5 GSP11, PIXEL_FORMAT compressed, VBID line number, and DPCD 0x0160=1");
	expect(configureDscHardware(hw, hpoOut, false, nullptr), "HPO configureDscHardware(disable) succeeds");
	expect(programHpoStreamMsa(makeHpoHw(hw), hpoOut.hpoStreamEnc, t160Msa, 10u, /*useDsc=*/false),
	       "HPO programHpoStreamMsa(useDsc=false) succeeds");
	expect((mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 11u + hoff] & 1u) == 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0PixFmt + hoff] & 1u) == 0u &&
	       mock.dpcd[0x0160u] == 0u,
	       "HPO DSC disable clears GSP11, PIXEL_FORMAT compressed, and DPCD 0x0160=0");

	// HPO VRR (VPG5 GSP2 FreeSync + GSP5 Adaptive-Sync SDP)
	rdna4vrr::VrrCaps vcaps {};
	vcaps.valid = true;
	vcaps.supported = true;
	vcaps.vMinHz = 48u;
	vcaps.vMaxHz = 160u;
	vcaps.hasAmdVsdb = true;
	vcaps.dpAdaptiveSyncCapable = true;
	vcaps.dpAdaptiveSyncSdpSupported = true;
	const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const auto bounds = rdna4vrr::computeVrrTimingBounds(t160, vcaps);
	const auto vr = rdna4vrr::configureVrrHardware(hw, hpoOut, vcaps, bounds);
	expect(vr.ok && vr.sdpUploaded && vr.otgProgrammed && vr.dpcdMsaIgnored,
	       "HPO configureVrrHardware succeeds with VPG5 GSP2+GSP5");
	expect((mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 2u + hoff] & 1u) != 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 5u + hoff] & 1u) != 0u,
	       "HPO VRR enables DP_SYM32_ENC_SDP_GSP_CONTROL2 and CONTROL5");
	expect(rdna4vrr::disableVrrHardware(hw, hpoOut, bounds.nominalVTotal), "HPO disableVrrHardware succeeds");
	expect((mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 2u + hoff] & 1u) == 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpGsp0 + 5u + hoff] & 1u) == 0u,
	       "HPO VRR disable clears GSP2 and GSP5");

	// HPO Audio (APG0 + DP_STREAM_ENC_AUDIO_CONTROL + DP_SYM32_ENC_SDP_AUDIO_CONTROL0)
	rdna4audio::EdidAudioCaps acaps {};
	acaps.valid = true;
	acaps.audioSupported = true;
	acaps.basicAudio = true;
	acaps.maxChannels = 2u;
	acaps.lpcmRateMask = rdna4audio::kRateBit48k;
	acaps.lpcmBitMask = 0x07u;
	acaps.sadCount = 1u;
	acaps.sads[0].format = rdna4audio::kFormatLpcm;
	acaps.sads[0].maxChannels = 2u;
	acaps.sads[0].rateMask = rdna4audio::kRateBit48k;
	acaps.sads[0].byte2 = 0x07u;
	rdna4audio::AudioConfig acfg {};
	acfg.endpoint = 1u;
	acfg.sampleRateHz = 48000u;
	acfg.channels = 2u;
	acfg.bitsPerSample = 24u;
	mock.regs[kSeg2 + kSeg2DpStreamEnc0ClkCntl + hoff] = 0x11111u;
	const auto ar = rdna4audio::configureDisplayAudio(mock.makeAudioHw(), hpoOut, acaps,
	                                                  1408000000ULL, rdna4aux::kDpLinkRateUhbr13_5, &acfg);
	expect(ar.ok && ar.azaliaProgrammed && ar.afmtProgrammed && ar.transportProgrammed,
	       "HPO configureDisplayAudio succeeds via APG0 + DP_STREAM_ENC_AUDIO_CONTROL + SDP_AUDIO_CONTROL0");
	expect((mock.regs[kSeg2 + kSeg2DpStreamEnc0AudioCntl + hoff] & 7u) == 1u &&
	       (mock.regs[kSeg2 + kSeg2Apg0Control2 + hoff] & 1u) != 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpAudio0 + hoff] & 0x05u) == 0x05u,
	       "HPO audio binds endpoint=1, enables APG0, and enables SDP audio + infoframe");
	expect(rdna4audio::disableDisplayAudio(mock.makeAudioHw(), hpoOut, 1u), "HPO disableDisplayAudio succeeds");
	expect((mock.regs[kSeg2 + kSeg2Apg0Control2 + hoff] & 1u) == 0u &&
	       (mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpAudio0 + hoff] & 0x0fu) == 0u,
	       "HPO disableDisplayAudio disables APG0 and SDP audio");
	// Unclocked HPO SE (CLOCK_EN=0) must skip DP_SYM32_ENC_SDP_AUDIO0 and APG_CONTROL2 writes.
	mock.regs[kSeg2 + kSeg2DpStreamEnc0ClkCntl + hoff] = 0u;
	mock.regs[kSeg2 + kSeg2Apg0Control2 + hoff] = 1u;
	mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpAudio0 + hoff] = 0x07u;
	expect(rdna4audio::disableDisplayAudio(mock.makeAudioHw(), hpoOut, 1u) &&
	       mock.regs[kSeg2 + kSeg2Apg0Control2 + hoff] == 1u &&
	       mock.regs[kSeg2 + kSeg2DpSym32Enc0SdpAudio0 + hoff] == 0x07u,
	       "HPO disableDisplayAudio skips DP_SYM32/APG writes when DP_STREAM_ENC_CLOCK_EN=0");
	expect(mock.deniedWrites == 0u, "All HPO HDR10/DSC/VRR/Audio writes stay strictly inside DCN41 allowlist");

	// C DMUB UHBR builder wire-layout verification (UHBR20 = 20 Gbps / 10 -> 200000 x 10 kHz)
	dcn41_dmub_cmd cmd {};
	dcn41_dmub_build_transmitter_control_uhbr(&cmd, /*phyid=*/2u, /*action=*/1u, /*mode_laneset=*/5u,
	                                          /*lanenum=*/4u, /*symclk_10khz=*/200000u, /*hpdsel=*/3u,
	                                          /*connobj_id=*/0x13u, /*hpo_instance=*/1u,
	                                          /*txffe_lane_sel=*/0x0fu, /*skip_ssc=*/false);
	const uint32_t symLe = static_cast<uint32_t>(cmd.payload[4]) |
	                       (static_cast<uint32_t>(cmd.payload[5]) << 8) |
	                       (static_cast<uint32_t>(cmd.payload[6]) << 16) |
	                       (static_cast<uint32_t>(cmd.payload[7]) << 24);
	expect((cmd.header & 0xffu) == DCN41_DMUB_CMD_VBIOS &&
	       ((cmd.header >> 8) & 0xffu) == DCN41_DMUB_VBIOS_DIG1_TRANSMITTER_CONTROL &&
	       cmd.payload[0] == 2u && cmd.payload[1] == 1u &&
	       cmd.payload[2] == 5u && cmd.payload[3] == 4u &&
	       symLe == 200000u && cmd.payload[8] == 3u &&
	       cmd.payload[10] == 0x13u && cmd.payload[11] == 1u && cmd.payload[12] == 0x0fu,
	       "dcn41_dmub_build_transmitter_control_uhbr packs exact UHBR20 DMUB wire fields");
}

void testHpoMmioLinkLossEarlyExit() {
	using namespace rdna4uhbr;

	struct LossCtx {
		uint32_t targetOff { 0u };
		uint32_t initialVal { 0u };
		uint32_t failAfterReads { 1u };
		uint32_t targetReads { 0u };
		uint32_t delays { 0u };
	};
	auto makeLossHw = [](LossCtx *ctx) {
		HpoHw hw {};
		hw.cookie = ctx;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *st = static_cast<LossCtx *>(c);
			if (seg == 2u && off == st->targetOff) {
				if (st->targetReads++ >= st->failAfterReads) return 0xffffffffu;
				return st->initialVal;
			}
			return 0u;
		};
		hw.wrSeg = [](void *, uint32_t, uint32_t, uint32_t) -> bool { return true; };
		hw.delayUs = [](void *c, uint32_t) { ++static_cast<LossCtx *>(c)->delays; };
		return hw;
	};

	for (uint32_t se = 0u; se < 4u; ++se) {
		const uint32_t off = se * kSeg2HpoStride;
		{
			LossCtx ctx { kSeg2DpSym32Enc0VidStream + off, 0x101u, 1u, 0u, 0u };
			expect(!blankHpoStream(makeLossHw(&ctx), se) && ctx.delays == 0u,
			       "blankHpoStream exits immediately on 0xFFFFFFFF without spinning 5000x10us");
		}
		{
			LossCtx ctx { kSeg2DpSym32Enc0Control + off, 0u, 1u, 0u, 0u };
			expect(!enableHpoStream(makeLossHw(&ctx), se, se) && ctx.delays == 0u,
			       "enableHpoStream exits immediately on 0xFFFFFFFF reset poll");
		}
		{
			LossCtx ctx { kSeg2DpSym32Enc0VidFifo + off, 0u, 1u, 0u, 0u };
			expect(!unblankHpoStream(makeLossHw(&ctx), se, se) && ctx.delays == 0u,
			       "unblankHpoStream exits immediately on 0xFFFFFFFF FIFO reset poll");
		}
		{
			LossCtx ctx { kSeg2Vpg5MemPwr + off, 0x300u, 1u, 0u, 0u };
			expect(!wakeHpoVpgSram(makeLossHw(&ctx), se) && ctx.delays == 0u,
			       "wakeHpoVpgSram exits immediately on 0xFFFFFFFF SRAM poll");
		}
		{
			uint32_t words[9] {};
			LossCtx ctx { kSeg2Vpg5Status + off, 1u, 0u, 0u, 0u };
			expect(!writeHpoVpgSlotWords(makeLossHw(&ctx), se, 0u, words, true) && ctx.delays == 0u,
			       "writeHpoVpgSlotWords exits immediately on 0xFFFFFFFF lock status poll");
		}
	}

	// disableHpoLink must NEVER touch DP_DPHY_SYM32 registers when CLOCK_EN=1 but
	// DP_LINK_ENC_CLOCK_ON_SYMCLK32 (bit 4) is 0 (e.g. PHY clock dropped on hot-unplug).
	for (uint32_t le = 0u; le < 4u; ++le) {
		struct Sym32GuardCtx {
			uint32_t off;
			uint32_t clkVal;
			bool touchedDphy;
			bool clearedClkEn;
		} ctx { le * kSeg2HpoStride, 1u, false, false };
		HpoHw hw {};
		hw.cookie = &ctx;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *st = static_cast<Sym32GuardCtx *>(c);
			if (seg == 2u && off == kSeg2DpLinkEnc0ClkCntl + st->off) return st->clkVal;
			if (seg == 2u && (off == kSeg2DpDphySym320Control + st->off ||
			                  off == kSeg2DpDphySym320Status + st->off)) {
				st->touchedDphy = true;
			}
			return 0u;
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			auto *st = static_cast<Sym32GuardCtx *>(c);
			if (seg == 2u && off == kSeg2DpLinkEnc0ClkCntl + st->off) {
				st->clkVal = val;
				if ((val & 1u) == 0u) st->clearedClkEn = true;
				return true;
			}
			if (seg == 2u && off == kSeg2DpDphySym320Control + st->off) {
				st->touchedDphy = true;
			}
			return true;
		};
		expect(disableHpoLink(hw, le) && !ctx.touchedDphy && ctx.clearedClkEn,
		       "disableHpoLink skips DPHY_SYM32 access when bit-4 CLOCK_ON_SYMCLK32 is 0");
	}
}

}  // namespace

int main() {
	testAllowlistCoverage();
	testFailClosedUhbrGatingAndZeroNonUhbrWrites();
	test128b132bTrainingAndPayloadMath();
	testHpoClockOrder();
	testModesetUhbrFallbackLadderAndRollback();
	testLiveHpoFallbackAndRollback();
	testUefiHpoDetectOutputForOtg();
	testHpoPacketsAudioVrrAndDmub();
	testHpoMmioLinkLossEarlyExit();
	printf("dcn41_uhbr_test: %d checks, %d failed\n", gChecks, gFail);
	return gFail ? 1 : 0;
}
