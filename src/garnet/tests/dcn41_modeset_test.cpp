// Host unit & simulated-DCN4.1 regression tests for dcn41_modeset.h.
// Covers: 3-tier mode planning (Current8bpc / Hbr3_8bpc / Hbr3_Dsc12),
// VESA DSC 1.2a integer RC + 128B PPS packing, OTG/VTG/MSA/DP_DTO golden
// verification against reference Navi 44 4K@60Hz timing registers,
// end-to-end 4K@60->75->120->160->60Hz switches with HUBP DLG/TTU scaling
// and DIG FE<->BE re-binding, failure rollbacks (CR/EQ fail, underflow,
// frame stall), and strict dcn41_allow_ranges.h enforcement on every write.

#include "dcn/dcn41_modeset.h"
#include "dcn41_allow_ranges.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>

namespace {

constexpr uint32_t kSeg1 = 0x00c0u;
constexpr uint32_t kSeg2 = 0x34c0u;
constexpr uint32_t kSeg3 = 0x9000u;

bool absAllowed(uint32_t absDw) {
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
		if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
		if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
	}
	return false;
}

struct MockDcn {
	std::unordered_map<uint32_t, uint32_t> regs; // absDw -> val
	std::unordered_map<uint32_t, uint8_t> dpcd;  // dpcdAddr -> byte
	uint64_t nowUs = 1000000ULL;
	uint64_t frameAccum = 0ULL;
	uint32_t frameCount = 100u;
	uint32_t phyEnableCalls = 0u;
	uint32_t phyDisableCalls = 0u;
	uint32_t phyDriveCalls = 0u;
	uint32_t hpoPhyEnableCalls = 0u;
	uint32_t hpoPhyDisableCalls = 0u;
	uint32_t firstHpoStreamDisableSeq = 0u;
	uint32_t lastHpoStreamEnableSeq = 0u;
	uint32_t lastHpoHdrGspSeq = 0u;
	uint8_t lastPhyRate = 0u;
	uint8_t lastPhyLanes = 0u;
	uint32_t lastDispClkKhz = 0u;
	uint32_t lastDppClkKhz = 0u;
	uint32_t raiseClocksCalls = 0u;
	uint32_t totalWrites = 0u;
	uint32_t lastHdrSecWriteSeq = 0u;
	uint32_t firstVidStreamDisableSeq = 0u;
	uint32_t lastVidStreamEnableSeq = 0u;
	uint32_t maxSingleDelayUs = 0u;
	uint32_t deniedWrites = 0u;
	uint32_t hazard52efTouches = 0u;
	uint32_t maxLiveCrbSum = 0u;
	uint8_t vpgPps[128] {};
	uint8_t vpgSlots[15][36] {};
	uint32_t vpgSlotWrites[15] {};
	uint32_t vpgAccessIdx = 0u;
	bool vpgPpsValid = false;

	// Fault injection knobs
	bool failClocks = false;
	bool failLinkCr = false;
	bool failLinkEq = false;
	uint8_t failEqMinRate = 0u;
	uint32_t failEqMaxPhyEnableCalls = 0u;
	uint8_t failEqAboveLanes = 0u;
	bool injectUnderflow = false;
	bool injectFrameStall = false;
	bool detLatchesOnVupdate = false;
	bool holdDetCurrent = false;
	uint32_t rejectNextWrite = 0u;
	bool clobberDigOnPhyDisable = true;
	bool wedgeDeferredBlank = false;
	uint32_t blankDeferredAttempts = 0u;
	uint32_t blankImmediateAttempts = 0u;
	uint32_t otgLockDelayPolls = 0u;
	bool otgLockStuck = false;
	uint32_t otgLockPollsRemaining = 0u;
	uint32_t otgLockPollsSeen = 0u;
	uint32_t otgLockDisabledMask = 0u;
	uint32_t otgLockWrites[4] {};

	// AUX state machine (DPCD native read/write over DP_AUX1)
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

	void initLiveMiMonitor4k60() {
		regs.clear();
		dpcd.clear();
		frameAccum = 0ULL;
		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		const uint32_t hb = otg * rdna4modeset::kSeg2HubpStride;
		const uint32_t cb = otg * rdna4modeset::kSeg2CnvcStride;
		const uint32_t fb = otg * rdna4modeset::kSeg2FmtStride;
		const uint32_t odmB = otg * rdna4modeset::kSeg2OdmStride;

		// Reference Navi 44 4K@60Hz CVT-RB2 registers
		regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase + otg * 4u]  = 533250000u;
		regs[kSeg1 + rdna4modeset::kSeg1DpDto0Modulo + otg * 4u] = 720000000u;
		regs[kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv]           = 0x00000000u;
		regs[kSeg1 + rdna4modeset::kSeg1SymClkAClkEn + dig]      = 0x00000001u;
		regs[kSeg1 + rdna4modeset::kSeg1DscClkDtoCtrl]           = 0x00000000u;

		regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal + ob]       = 0x00000f9fu; // 4000 - 1
		regs[kSeg2 + rdna4modeset::kSeg2Otg0HSyncA + ob]       = 0x00200000u; // width 32
		regs[kSeg2 + rdna4modeset::kSeg2Otg0HBlankSE + ob]     = 0x00700f70u; // end 112, start 3952
		regs[kSeg2 + rdna4modeset::kSeg2Otg0HSyncACntl + ob]   = 0x00000000u; // H+
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotal + ob]       = 0x000008adu; // 2222 - 1
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotalMin + ob]    = 0x000008adu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotalMax + ob]    = 0x000008adu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncA + ob]       = 0x00050000u; // width 5
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VBlankSE + ob]     = 0x003b08abu; // end 59, start 2219
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VSyncACntl + ob]   = 0x00000001u; // V-
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VStartup + ob]     = 0x0000000du;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VUpdate + ob]      = 0x014003e8u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VReady + ob]       = 0x0000012cu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0PstateReg + ob]    = 0x0000000bu;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0DbCtrl + ob]       = 0x02000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0MasterLock + ob]   = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0StatusFrame + ob]  = frameCount;
		regs[kSeg2 + rdna4modeset::kSeg2Vtg0Control + otg]     = 0x88ab0001u;

		// HUBP0 4K@60Hz baseline DLG/TTU values
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Blank0 + hb]   = (0x3bu << 16) | 0x0015u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Blank1 + hb]   = 0x0000171cu;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0DstDim + hb]   = 0x00018000u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0AfterSc + hb]  = 0x00000020u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Vblank1 + hb]  = 0x00000100u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Nom1 + hb]     = 0x00002000u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PerLineP + hb] = 0x00000180u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PerLine + hb]  = 0x00000180u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0RefToPix + hb] = 0x00012000u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfTtu0 + hb] = 0x08002800u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfTtu1 + hb] = 0x00002800u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0TtuQosWm + hb] = 0x06000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb]  = 0x00000008u; // ARGB8888
		regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb]  = 0x00003210u; // non-swapped ARGB crossbar
		regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb]      = 0x00000008u; // ARGB8888
		regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb]     = 0x00000100u; // ALPHA_EN=1
		regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb] = 0xffaa5500u;
		regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb] = 0x0000d100u; // GOP 10 bpc SPATIAL10
		regs[kSeg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb]   = 0x00000000u; // GOP dyn-exp default 0

		// ODM0/OPTC
		regs[kSeg2 + rdna4modeset::kSeg2OptcInGlobal + odmB]   = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2OptcDataFmt + odmB]    = 0x00000000u;
		regs[kSeg2 + rdna4det::kSeg2Otg0Control + ob]          = 0x00010001u;
		regs[kSeg2 + rdna4det::kSeg2CompbufCtrl]               = 0x00040101u;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + p] = (p == otg) ? 0x00000303u : 0x00000003u;
		}
		const uint32_t dpB = otg * rdna4modeset::kSeg2DpgStride;
		const uint32_t dsB = otg * rdna4modeset::kSeg2DppStride;
		regs[kSeg2 + rdna4modeset::kSeg2Dpg0Control + dpB]     = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions + dpB]  = (3840u << 16) | 2160u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb]= 3840u - 1u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfCtrl + hb] = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PriAddrLo + hb]= 0x00100000u;
		regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PriAddrHi + hb]= 0x0000007cu;
		regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpStart + hb]  = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb]    = (2160u << 16) | 3840u;
		regs[kSeg2 + rdna4modeset::kSeg2Hubp0ReqSizeCfg + hb]  = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dscl0Autocal + dsB]    = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dscl0Control + dsB]    = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dsB] = (2160u << 16) | 3840u;
		regs[kSeg2 + rdna4modeset::kSeg2Dscl0MpcSize + dsB]    = (2160u << 16) | 3840u;
		regs[kSeg1 + rdna4modeset::kSeg1DppClkCtrl]            = (1u << (otg * 8u));
		regs[kSeg3 + rdna4modeset::kSeg3Mpcc0TopSel + otg * rdna4modeset::kSeg3MpccStride] = otg;
		regs[kSeg3 + rdna4modeset::kSeg3Mpcc0BotSel + otg * rdna4modeset::kSeg3MpccStride] = rdna4modeset::kMpccSrcNone;
		regs[kSeg3 + rdna4modeset::kSeg3Mpcc0OppId + otg * rdna4modeset::kSeg3MpccStride] = otg;
		regs[kSeg3 + rdna4modeset::kSeg3MpcOut0Mux + otg * rdna4modeset::kSeg3MpcOutStride] =
			rdna4modeset::kMpcOutMuxRateCtrlDis | otg;
		hazard52efTouches = 0u;
		maxLiveCrbSum = 0u;

		// DIG1 + DP1 (UEFI GOP boot: 4-lane HBR2, 10 bpc RGB, DP SST)
		regs[kSeg2 + rdna4modeset::kSeg2Dig0StreamMap + dig]   = dig;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeClkCntl + db]    = 0x00000010u; // DP SST, CLK_EN=1
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeCntl + db]       = (hpd << 28) | ((1u << dig) << 8);
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + db]     = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db]    = 0x00000010u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeCntl + db]       = otg;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db]     = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db]    = 0x0000001du;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0LinkCntl + db]      = 0x00000110u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db]   = 0x00000200u; // 10 bpc RGB
		regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaColorim + db]    = 0x40000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0Config + db]        = 0x00000003u; // 4 lanes
		regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] = 0x00010001u; // ENABLE + STATUS
		regs[kSeg2 + rdna4modeset::kSeg2Dp0SteerFifo + db]     = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0VidTiming + db]     = 0x00000100u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0LinkFraming + db]   = 0x10002000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0DphyCntl + db]      = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaParam1 + db]     = (4000u << 16) | 2222u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaParam2 + db]     = (112u << 16) | 59u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaParam3 + db]     = (32u << 16) | (1u << 15) | 5u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaParam4 + db]     = (3840u << 16) | 2160u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db]       = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl2 + db]      = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0Gsp11Cntl + db]     = 0x00000000u;
		regs[kSeg2 + rdna4modeset::kSeg2DscTop0Ctrl]           = 0x00000000u;

		// HPD1 connected + sensed (SENSE | SENSE_DELAYED = 0x12) + AUX1 pre-owned by UEFI SW
		regs[kSeg2 + rdna4aux::kHpdStatus0 + hpd * rdna4aux::kHpdStride] = 0x00000012u;
		const uint32_t ab = kSeg2 + rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
		regs[ab + rdna4aux::kAuxRegControl] = 0x00000001u | (hpd << 20);
		regs[ab + rdna4aux::kAuxRegArb]     = 0x00010004u; // SW owns AUX (the exact GOP state!)

		// Sink DPCD state (HBR3 + DSC 1.2a + FEC + TPS3/TPS4)
		dpcd[0x0100u] = 0x14u;
		dpcd[0x0101u] = 0x84u;
		dpcd[0x0160u] = 0x00u;
		dpcd[0x0202u] = 0x77u;
		dpcd[0x0203u] = 0x77u;
		dpcd[0x0204u] = 0x01u;
		dpcd[0x0206u] = 0x11u; // ask swing=1 on first CR try if needed
		dpcd[0x0207u] = 0x11u;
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
		if (us > maxSingleDelayUs) maxSingleDelayUs = us;
		nowUs += us;
		if (injectFrameStall) return;
		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
		if (detLatchesOnVupdate && (regs[kSeg2 + rdna4modeset::kSeg2Otg0Control + ob] & 1u) == 0u) return;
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
			if (detLatchesOnVupdate && !holdDetCurrent && frames != 0u) {
				for (uint32_t p = 0; p < rdna4det::kNumPipes; ++p) {
					auto &det = regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + p];
					det = (det & ~rdna4det::kDetCurMask) | ((det & rdna4det::kDetSizeMask) << rdna4det::kDetCurShift);
				}
			}
		}
	}

	void handleAuxGo(uint32_t swVal) {
		const uint32_t numBytes = (swVal >> 16) & 0x1fu;
		auxRxLen = 0u;
		auxRxIdx = 0u;
		if (numBytes < 3u) {
			auxSts = 0x100u; // DONE
			return;
		}
		const uint8_t cmd = (auxTx[0] >> 4) & 0x0fu;
		const uint32_t addr = (static_cast<uint32_t>(auxTx[0] & 0x0fu) << 16) |
		                      (static_cast<uint32_t>(auxTx[1]) << 8) | auxTx[2];
		const uint32_t len = (numBytes >= 4u) ? (static_cast<uint32_t>(auxTx[3]) + 1u) : 0u;
		if (cmd == 0x8u) { // Native DPCD write
			for (uint32_t i = 0u; i < len && (4u + i) < sizeof(auxTx); ++i) {
				dpcd[addr + i] = auxTx[4u + i];
			}
			if (addr == 0x01c0u) {
				dpcd[0x02c0u] = 0x03u; // VC payload table updated + ACT handled
			} else if (addr == 0x02c0u && (dpcd[0x02c0u] & 1u) != 0u) {
				dpcd[0x02c0u] = 0x00u; // W1C
			}
			// Update simulated link training status when DPCD 0x0102 is written
			if (addr <= 0x0102u && addr + len > 0x0102u) {
				const uint8_t pat = dpcd[0x0102u] & 0x0fu;
				if (pat == 1u) { // TPS1 CR
					dpcd[0x0202u] = failLinkCr ? 0x00u : 0x11u;
					dpcd[0x0203u] = failLinkCr ? 0x00u : 0x11u;
					dpcd[0x0204u] = 0x00u;
				} else if (pat == 2u || pat == 3u || pat == 7u) { // EQ
					const bool eqFail = failLinkEq ||
					                    (failEqAboveLanes != 0u && (dpcd[0x0101u] & 0x1fu) > failEqAboveLanes) ||
					                    (failEqMinRate != 0u && dpcd[0x0100u] >= failEqMinRate &&
					                     (failEqMaxPhyEnableCalls == 0u || phyEnableCalls <= failEqMaxPhyEnableCalls));
					dpcd[0x0202u] = eqFail ? 0x11u : 0x77u;
					dpcd[0x0203u] = eqFail ? 0x11u : 0x77u;
					dpcd[0x0204u] = eqFail ? 0x00u : 0x01u;
				}
			}
			auxRx[0] = 0x00u; // ACK
			auxRxLen = 1u;
		} else if (cmd == 0x9u) { // Native DPCD read
			auxRx[0] = 0x00u; // ACK
			for (uint32_t i = 0u; i < len && (1u + i) < sizeof(auxRx); ++i) {
				auxRx[1u + i] = dpcd.count(addr + i) ? dpcd[addr + i] : 0u;
			}
			auxRxLen = 1u + len;
		} else {
			auxRx[0] = 0x10u; // NACK
			auxRxLen = 1u;
		}
		auxSts = 0x1u | ((auxRxLen & 0x1fu) << 24); // bit 0 = AUX_SW_DONE
	}

	uint32_t liveCrbSum() const {
		uint32_t sum = 0u;
		for (uint32_t block = 0u; block <= rdna4det::kNumPipes; ++block) {
			const uint32_t reg = block == rdna4det::kNumPipes ? rdna4det::kSeg2CompbufCtrl : rdna4det::kSeg2Det0Ctrl + block;
			const auto it = regs.find(kSeg2 + reg);
			if (it == regs.end()) continue;
			const uint32_t request = it->second & rdna4det::kDetSizeMask;
			const uint32_t current = (it->second & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
			sum += request > current ? request : current;
		}
		return sum;
	}

	uint32_t rdAbs(uint32_t absDw) {
		if (absDw == 0x52efu) ++hazard52efTouches;
		const uint32_t ab = kSeg2 + rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
		if (absDw == ab + rdna4aux::kAuxRegSwStat) return auxSts;
		if (absDw == ab + rdna4aux::kAuxRegSwCntl) return auxSw & ~1u;
		if (absDw == ab + rdna4aux::kAuxRegSwData) {
			const uint8_t b = (auxRxIdx < auxRxLen) ? auxRx[auxRxIdx++] : 0u;
			return static_cast<uint32_t>(b) << 8;
		}
		if (absDw == kSeg2 + rdna4modeset::kSeg2Vpg0PacketData + dig * rdna4modeset::kSeg2DigStride) {
			const uint32_t slot = vpgAccessIdx / 9u;
			if (slot >= 15u) return 0u;
			const uint8_t *word = vpgSlots[slot] + (vpgAccessIdx % 9u) * 4u;
			return word[0] | (uint32_t{word[1]} << 8) | (uint32_t{word[2]} << 16) | (uint32_t{word[3]} << 24);
		}
		if (injectUnderflow && absDw == kSeg2 + rdna4modeset::kSeg2OptcInGlobal + otg * rdna4modeset::kSeg2OdmStride) {
			return regs[absDw] | 0x0400u; // UNDERFLOW_OCCURRED_STATUS
		}
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			if (absDw == kSeg2 + rdna4modeset::kSeg2Otg0MasterLock + p * rdna4modeset::kSeg2OtgStride) {
				uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
				if ((cur & 1u) != 0u) {
					++otgLockPollsSeen;
					if (otgLockStuck || ((otgLockDisabledMask & (1u << p)) != 0u)) {
						return 1u; // LOCK=1, UPDATE_LOCK_STATUS=0 (stuck or OTG disabled)
					}
					if (otgLockPollsRemaining > 0u) {
						--otgLockPollsRemaining;
						return 1u; // LOCK=1, status not latched yet
					}
					regs[absDw] = 0x00000101u;
					return 0x00000101u;
				}
				return cur;
			}
		}
		return regs.count(absDw) ? regs[absDw] : 0u;
	}

	bool wrAbs(uint32_t absDw, uint32_t val) {
		if (absDw == rejectNextWrite) {
			rejectNextWrite = 0u;
			return false;
		}
		if (absDw == 0x52efu) ++hazard52efTouches;
		if (!absAllowed(absDw)) {
			++deniedWrites;
			return false;
		}
		++totalWrites;
		const uint32_t ab = kSeg2 + rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
		if (absDw == ab + rdna4aux::kAuxRegSwData) {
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
		if (absDw == ab + rdna4aux::kAuxRegSwCntl) {
			auxSw = val;
			if (val & 1u) handleAuxGo(val);
			return true;
		}
		if (absDw == ab + rdna4aux::kAuxRegIntAck) {
			if (val & 0x2u) auxSts &= ~0x1u;
			return true;
		}
		if (absDw == ab + rdna4aux::kAuxRegArb) {
			if (val & 0x10000u) regs[absDw] = 0x00010004u;
			else if (val & 0x20000u) regs[absDw] = 0x00000000u;
			return true;
		}

		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		if (absDw == kSeg2 + rdna4modeset::kSeg2Vpg0AccessCtrl + db) {
			vpgAccessIdx = val;
			regs[absDw] = val;
			return true;
		}
		if (absDw == kSeg2 + rdna4modeset::kSeg2Vpg0PacketData + db) {
			const uint32_t pkt = vpgAccessIdx / 9u;
			const uint32_t w = vpgAccessIdx % 9u;
			if (pkt < 15u && w < 9u) {
				vpgSlots[pkt][w * 4u + 0u] = static_cast<uint8_t>(val & 0xffu);
				vpgSlots[pkt][w * 4u + 1u] = static_cast<uint8_t>((val >> 8) & 0xffu);
				vpgSlots[pkt][w * 4u + 2u] = static_cast<uint8_t>((val >> 16) & 0xffu);
				vpgSlots[pkt][w * 4u + 3u] = static_cast<uint8_t>((val >> 24) & 0xffu);
				if (w == 8u) ++vpgSlotWrites[pkt];
			}
			if (pkt >= 11u && pkt <= 14u && w >= 1u && w <= 8u) {
				const size_t base = static_cast<size_t>(pkt - 11u) * 32u + static_cast<size_t>(w - 1u) * 4u;
				vpgPps[base + 0u] = static_cast<uint8_t>(val & 0xffu);
				vpgPps[base + 1u] = static_cast<uint8_t>((val >> 8) & 0xffu);
				vpgPps[base + 2u] = static_cast<uint8_t>((val >> 16) & 0xffu);
				vpgPps[base + 3u] = static_cast<uint8_t>((val >> 24) & 0xffu);
				vpgPpsValid = true;
			}
			++vpgAccessIdx;
			regs[absDw] = val;
			return true;
		}
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			if (absDw == kSeg2 + rdna4modeset::kSeg2Otg0MasterLock + p * rdna4modeset::kSeg2OtgStride) {
				++otgLockWrites[p];
				if (val & 1u) {
					otgLockPollsRemaining = otgLockDelayPolls;
					const bool stuck = otgLockStuck || ((otgLockDisabledMask & (1u << p)) != 0u);
					regs[absDw] = (stuck || otgLockDelayPolls > 0u) ? 0x00000001u : 0x00000101u;
				} else {
					otgLockPollsRemaining = 0u;
					regs[absDw] = 0x00000000u;
				}
				return true;
			}
			if (absDw == kSeg2 + rdna4modeset::kSeg2Otg0Control + p * rdna4modeset::kSeg2OtgStride) {
				regs[absDw] = (val & 1u) ? (val | (1u << 16)) : (val & ~(1u << 16)); // mirror CURRENT_MASTER_EN_STATE
				return true;
			}
		}
		if (absDw == kSeg2 + rdna4det::kSeg2CompbufCtrl ||
		    (absDw >= kSeg2 + rdna4det::kSeg2Det0Ctrl &&
		     absDw < kSeg2 + rdna4det::kSeg2Det0Ctrl + rdna4det::kNumPipes)) {
			const bool isComp = (absDw == kSeg2 + rdna4det::kSeg2CompbufCtrl);
			const uint32_t req = val & rdna4det::kDetSizeMask;
			const uint32_t status = isComp ? (regs[absDw] & 0x80040000u) : 0u;
			const uint32_t current = (!isComp && detLatchesOnVupdate)
			                             ? (regs[absDw] & rdna4det::kDetCurMask)
			                             : (req << rdna4det::kDetCurShift);
			regs[absDw] = status | (val & 0x0001001fu) | current;
			const uint32_t sum = liveCrbSum();
			if (sum > maxLiveCrbSum) maxLiveCrbSum = sum;
			return true;
		}
		if (absDw == kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db &&
		    (val & (rdna4modeset::kDpSecGsp3Enable | rdna4modeset::kDpSecStreamEnable)) ==
		        (rdna4modeset::kDpSecGsp3Enable | rdna4modeset::kDpSecStreamEnable)) {
			lastHdrSecWriteSeq = totalWrites;
		}
		if (absDw == kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db) {
			if ((val & 1u) != 0u) {
				lastVidStreamEnableSeq = totalWrites;
			} else if (firstVidStreamDisableSeq == 0u) {
				firstVidStreamDisableSeq = totalWrites;
			}
			if ((val & 1u) == 0u && wedgeDeferredBlank) {
				if (((val >> 8) & 3u) != 0u) {
					++blankDeferredAttempts;
					regs[absDw] = val | 0x00010000u; // keep STATUS stuck under DIS_DEFER=2
					return true;
				}
				++blankImmediateAttempts;
			}
			regs[absDw] = (val & 1u) ? (val | 0x00010000u) : (val & ~0x00010000u); // mirror STATUS
			return true;
		}
		if (absDw == kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db) {
			regs[absDw] = (val & 2u) ? (val | (1u << 20)) : (val & ~(1u << 20)); // mirror RESET_DONE
			return true;
		}
		for (uint32_t se = 0u; se < 4u; ++se) {
			const uint32_t seOff = se * rdna4uhbr::kSeg2HpoStride;
			if (absDw == kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidStream + seOff) {
				if ((val & 1u) != 0u) lastHpoStreamEnableSeq = totalWrites;
				else if (firstHpoStreamDisableSeq == 0u) firstHpoStreamDisableSeq = totalWrites;
				regs[absDw] = (val & 1u) ? (val | 0x00000100u) : (val & ~0x00000100u);
				return true;
			}
			if (absDw == kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0Control + seOff ||
			    absDw == kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidFifo + seOff) {
				regs[absDw] = (val & 0x10u) ? (val | 0x100u) : (val & ~0x100u);
				return true;
			}
			if (absDw == kSeg2 + rdna4uhbr::kSeg2DpStreamEnc0RampFifo0 + seOff) {
				regs[absDw] = (val & 0x10u) ? (val | 0x100000u) : (val & ~0x100000u);
				return true;
			}
			if (absDw == kSeg2 + rdna4uhbr::kSeg2DpDphySym320SatUpdate + seOff) {
				regs[absDw] = val & ~3u;
				return true;
			}
			if (absDw == kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + seOff + 3u && (val & 1u) != 0u) {
				lastHpoHdrGspSeq = totalWrites;
			}
		}
		regs[absDw] = val;
		return true;
	}

	rdna4modeset::Hw makeHw() {
		rdna4modeset::Hw hw {};
		hw.cookie = this;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *m = static_cast<MockDcn *>(c);
			const uint32_t base = (seg == 1u) ? kSeg1 : (seg == 3u ? kSeg3 : kSeg2);
			return m->rdAbs(base + off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			auto *m = static_cast<MockDcn *>(c);
			const uint32_t base = (seg == 1u) ? kSeg1 : (seg == 3u ? kSeg3 : kSeg2);
			return m->wrAbs(base + off, val);
		};
		hw.raiseClocks = [](void *c, uint32_t disp, uint32_t dpp) -> bool {
			auto *m = static_cast<MockDcn *>(c);
			++m->raiseClocksCalls;
			if (m->failClocks) return false;
			m->lastDispClkKhz = disp;
			m->lastDppClkKhz = dpp;
			return true;
		};
		hw.phyControl = [](void *c, uint32_t action, uint8_t rate, uint8_t lanes, uint8_t, uint8_t) -> bool {
			auto *m = static_cast<MockDcn *>(c);
			if (action == 2u) {
				++m->phyDisableCalls;
				if (m->clobberDigOnPhyDisable) {
					// Simulate DMUB TRANSMITTER_CONTROL_DISABLE resetting DIG FE/BE enable bits!
					const uint32_t db = m->dig * rdna4modeset::kSeg2DigStride;
					m->regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + db] = 0u;
					m->regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] = 0u;
					m->regs[kSeg2 + rdna4modeset::kSeg2Dig0StreamMap + m->dig] = 0u;
				}
			} else if (action == 1u) {
				++m->phyEnableCalls;
				m->lastPhyRate = rate;
				m->lastPhyLanes = lanes;
			} else if (action == 3u) {
				++m->phyDriveCalls;
			}
			return true;
		};
		hw.hpoPhyControl = [](void *c, uint32_t action, uint8_t, uint8_t, uint8_t, uint8_t) -> bool {
			auto *m = static_cast<MockDcn *>(c);
			if (action == 1u) ++m->hpoPhyEnableCalls;
			else if (action == 2u) ++m->hpoPhyDisableCalls;
			return true;
		};
		hw.nowUs = [](void *c) -> uint64_t { return static_cast<MockDcn *>(c)->nowUs; };
		hw.delayUs = [](void *c, uint32_t us) { static_cast<MockDcn *>(c)->advanceTime(us); };
		hw.auxIo = rdna4aux::Io {
			this,
			[](void *c, uint32_t off) -> uint32_t { return static_cast<MockDcn *>(c)->rdAbs(kSeg2 + off); },
			[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockDcn *>(c)->wrAbs(kSeg2 + off, val); },
			[](void *c) -> uint64_t { return static_cast<MockDcn *>(c)->nowUs; },
			[](void *c, uint32_t us) { static_cast<MockDcn *>(c)->advanceTime(us); },
		};
		return hw;
	}
};

rdna4aux::DpcdCaps makeMiMonitorDpcd(uint8_t curRate = 0x14u) {
	rdna4aux::DpcdCaps d {};
	d.valid = true;
	d.dpcdRev = 0x14u;
	d.maxLinkRate = 0x1eu; // HBR3
	d.maxLaneCount = 4u;
	d.tps3Supported = true;
	d.tps4Supported = true;
	d.enhancedFraming = true;
	d.trainingAuxRdInt = 1u;
	d.fecCap = 0x01u;
	d.curLinkBwSet = curRate;
	d.curLaneCountSet = 4u;
	d.dscSupported = true;
	d.dscRev = 0x21u; // DSC 1.2 (major=1 [3:0], minor=2 [7:4])
	d.dscRcBufBlkSize = 0x01u; // 4 KiB blocks
	d.dscRcBufSize = 0x01u; // 2 blocks = 8 KiB per slice
	d.dscSliceCap1 = 0x0au; // 2 and 4 slices
	d.dscLineBufDepth = 0x04u; // DPCD 0x0065: 4 -> 13 bits
	d.dscBlockPred = 0x01u; // block prediction supported
	d.dscColorFormatCap = 0x01u; // RGB
	d.dscColorDepthCap = 0x0eu; // 8, 10, 12 bpc
	d.dscPeakThroughput0 = 0x02u; // 400 MP/s per slice (1600 MHz @ 4 slices)
	d.dscMaxSliceWidth = 0x08u; // 8 * 320 = 2560 px
	d.dscMinBppInc = 0x00u; // 1/16 bpp
	return d;
}

rdna4aux::ActiveOutput makeOut() {
	rdna4aux::ActiveOutput out {};
	out.found = true;
	out.isDp = true;
	out.otg = 0u;
	out.dig = 1u;
	out.link = 1u;
	out.digMode = 0u;
	out.hpd = 1u;
	out.aux = 1u;
	out.auxValid = true;
	return out;
}

void testPlanModeTiers() {
	const auto dpcd = makeMiMonitorDpcd(0x14u); // booted on HBR2
	// Reference Navi 44 SMU DPM ceilings: DISPCLK ~1900 MHz, DPPCLK ~1800 MHz
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;

	const auto t60  = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u, 352000u, 1420000000ULL);
	const auto t75  = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 75u, 352000u, 1420000000ULL);
	const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
	const auto t144 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 144u, 352000u, 1420000000ULL);
	const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);

	const auto p60 = rdna4modeset::planMode(t60, dpcd, kDispMax, kDppMax);
	assert(p60.tier == rdna4modeset::LinkTier::Current8bpc);
	assert(!p60.useDsc && !p60.useFec && p60.targetLinkRate == 0x14u);

	const auto p75 = rdna4modeset::planMode(t75, dpcd, kDispMax, kDppMax);
	assert(p75.tier == rdna4modeset::LinkTier::Current8bpc);
	assert(!p75.useDsc && p75.targetLinkRate == 0x14u);

	const auto p120 = rdna4modeset::planMode(t120, dpcd, kDispMax, kDppMax);
	assert(p120.tier == rdna4modeset::LinkTier::Hbr3_8bpc);
	assert(!p120.useDsc && !p120.useFec && p120.targetLinkRate == 0x1eu && p120.targetLanes == 4u);

	const auto p144 = rdna4modeset::planMode(t144, dpcd, kDispMax, kDppMax);
	assert(p144.tier == rdna4modeset::LinkTier::Hbr3_Dsc12);
	assert(p144.useDsc && p144.useFec && p144.dscSlicesH == 4u && p144.dscSliceHeight == 108u);

	const auto p160 = rdna4modeset::planMode(t160, dpcd, kDispMax, kDppMax);
	assert(p160.tier == rdna4modeset::LinkTier::Hbr3_Dsc12);
	assert(p160.useDsc && p160.useFec && p160.targetLinkRate == 0x1eu);
	assert(p160.dscSlicesH == 4u && p160.dscSliceHeight == 108u && p160.dscBppX16 == 240u); // 15.0 bpp fits HBR3 4-lane

	// Fail closed when DSC is disabled or clock ceiling is too low
	const auto p160NoDsc = rdna4modeset::planMode(t160, dpcd, kDispMax, kDppMax, true, false);
	assert(p160NoDsc.tier == rdna4modeset::LinkTier::Unsupported);
	const auto p160LowClk = rdna4modeset::planMode(t160, dpcd, 1000000u, 1000000u);
	assert(p160LowClk.tier == rdna4modeset::LinkTier::Unsupported);

	const uint64_t maxClk = rdna4modeset::maxSupportedPixelClockHz(dpcd, kDispMax, kDppMax);
	assert(maxClk >= t160.pixelClockHz);
}

void testDscParamsAndPps() {
	rdna4modeset::DscParams d {};
	assert(rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &d));
	assert(d.sliceWidth == 960u);
	assert(d.numSlicesV == 20u);
	assert(d.sliceChunkSize == 1440u); // 960 * 12 / 8 = 1440 bytes exactly
	assert(d.initialXmitDelay == 341u);
	assert(d.initialScaleValue == 10u); // 8 * 8192 / (8192 - 2048) = 10
	assert(d.scaleDecrementInterval == 160u); // 320 / (10 - 8) = 160
	assert(d.finalOffset < d.rcModelSize);
	assert(d.initialDecDelay > 0u);
	assert(d.optcBytesPerPixel == 0x18000000u); // 1.5 bytes/px in u3.28 fixed point (12 bpp!)

	uint8_t pps[128] {};
	rdna4modeset::packDscPps128(d, pps);
	assert(pps[0] == 0x12u); // DSC 1.2
	assert(pps[3] == 0x8du); // 8 bpc, 13-bit linebuf
	assert(pps[4] == 0x30u); // convert_rgb=1, block_pred=1, bpp_hi=0
	assert(pps[5] == 0xc0u); // 192 = 12.0 bpp
	assert(((pps[6] << 8) | pps[7]) == 2160u);
	assert(((pps[8] << 8) | pps[9]) == 3840u);
	assert(((pps[10] << 8) | pps[11]) == 108u);
	assert(((pps[12] << 8) | pps[13]) == 960u);
	assert(((pps[14] << 8) | pps[15]) == 1440u);
}

void testTimingRegsMatchesHardware4k60Golden() {
	// Reference Navi 44 4K@60Hz CVT-RB2 timing fixture
	rdna4edidmodes::DetailedTiming t {};
	t.pixelClockHz = 533250000ULL;
	t.width = 3840u;
	t.hBlank = 160u;
	t.hSyncOffset = 48u;
	t.hSyncWidth = 32u;
	t.height = 2160u;
	t.vBlank = 62u;
	t.vSyncOffset = 3u;
	t.vSyncWidth = 5u;
	t.hPositive = true;
	t.vPositive = false;

	rdna4modeset::TimingRegs tr {};
	assert(rdna4modeset::computeTimingRegs(t, 720000000u, 0x014003e8u, 0x0000012cu, &tr));
	assert(tr.hTotal == 0x0f9fu);
	assert(tr.hSyncA == 0x00200000u);
	assert(tr.hBlankSE == 0x00700f70u);
	assert(tr.hSyncACntl == 0u);
	assert(tr.vTotal == 0x08adu);
	assert(tr.vSyncA == 0x00050000u);
	assert(tr.vBlankSE == 0x003b08abu);
	assert(tr.vSyncACntl == 1u);
	assert(tr.vtgCtrl == 0x08ab0001u);
	assert(tr.dtoInt == 0u && tr.dtoPhase == 533250000u && tr.dtoModulo == 720000000u);
	assert(tr.msa1 == ((4000u << 16) | 2222u));
	assert(tr.msa2 == ((112u << 16) | 59u));
	assert(tr.msa3 == ((32u << 16) | (1u << 15) | 5u));
	assert(tr.msa4 == ((3840u << 16) | 2160u));
}

void testEndToEndSwitchesAndAllowlist() {
	MockDcn mock;
	mock.initLiveMiMonitor4k60();
	const auto hw = mock.makeHw();
	const auto out = makeOut();
	auto dpcd = makeMiMonitorDpcd(0x14u);

	// 1. 4K@60Hz -> 4K@75Hz (Tier 1: keep HBR2, switch to 8 bpc, no retrain, no DSC)
	const auto t75 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 75u, 352000u, 1420000000ULL);
	const auto r75 = rdna4modeset::applyMode(hw, out, dpcd, t75, 1900000u, 1800000u);
	assert(r75.status == rdna4modeset::kOk);
	assert(r75.tierUsed == rdna4modeset::LinkTier::Current8bpc);
	assert(!r75.rolledBack);
	assert(mock.phyEnableCalls == 0u);
	assert(mock.deniedWrites == 0u);

	// 2. 4K@75Hz -> 4K@120Hz (Tier 2: HBR3 retrain, 8 bpc, no DSC, dtoInt == 1)
	const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
	const auto r120 = rdna4modeset::applyMode(hw, out, dpcd, t120, 1900000u, 1800000u);
	if (r120.status != rdna4modeset::kOk) {
		fprintf(stderr, "r120 failed: status=%u measured=%u tier=%u deniedWrites=%u\n",
		        r120.status, r120.measuredMilliHz, static_cast<unsigned>(r120.tierUsed), mock.deniedWrites);
	}
	assert(r120.status == rdna4modeset::kOk);
	assert(r120.tierUsed == rdna4modeset::LinkTier::Hbr3_8bpc);
	assert(mock.phyEnableCalls == 1u && mock.lastPhyRate == 0x1eu && mock.lastPhyLanes == 4u);
	assert(mock.dpcd[0x0100u] == 0x1eu);
	assert(mock.dpcd[0x0160u] == 0x00u);
	// Verify DIG FE/BE were re-bound even though PHY disable clobbered them!
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + db] & 1u) == 1u);
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] & 1u) == 1u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0StreamMap + out.dig] == out.dig);
	assert(((mock.regs[kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv] >> 1) & 0x0fu) == 1u);
	assert(((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] >> 8) & 3u) == 1u); // 2 px/cycle (>720MHz)
	assert(((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidTiming + db] >> 14) & 3u) == 1u); // DP_VID_N_INTERVAL=1
	assert(mock.deniedWrites == 0u);
	dpcd.curLinkBwSet = mock.dpcd[0x0100u];

	// 3. 4K@120Hz -> 4K@160Hz (Tier 3: HBR3 + FEC + DSC 1.2a + PPS SDP + DPCD 0x0160=1)
	const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const auto r160 = rdna4modeset::applyMode(hw, out, dpcd, t160, 1900000u, 1800000u);
	assert(r160.status == rdna4modeset::kOk);
	assert(r160.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12);
	assert(mock.dpcd[0x0120u] == 0x01u); // FEC_READY
	assert(mock.dpcd[0x0160u] == 0x01u); // DSC_ENABLE
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0DphyCntl + db] & 0x30u) == 0x30u); // FEC_EN + FEC_READY_SHADOW
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db] & 1u) == 1u); // DSC enabled in stream
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl2 + db] & (1u << 28)) != 0u); // GSP11_PPS
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0AfmtCntl + db] & 1u) != 0u); // AFMT_AUDIO_CLOCK_EN
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0Gsp11Cntl + db] & 0x10u) != 0u); // GSP11_ENABLE
	assert(((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaVbidMisc + db] >> 16) & 0xffffu) == 3u); // VBID6_LINE_NUM=3 > 2
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidN + db] & 0xffffffu) == 0x8000u);
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidM + db] & 0xffffffu) > 0u);
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataFmt] & 0x30u) == 0x10u); // OPTC_DSC_MODE=1
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Cfg0] & 0x13fu) == 0x13fu); // ICH_RESET=0xf, 4 slices=3, ALT_ICH=1
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Domain16PgCfg] & 0x101u) == 0x001u); // DSC0 un-power-gated
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Vpg0MemPwr + db] & 0x11u) == 0x01u); // VPG SRAM powered on
	// Verify HUBP BLANK_OFFSET_0 DLG_V_BLANK_END matches new OTG_V_BLANK_END, and VSTARTUP < vBlankEnd!
	const uint32_t newVBlankEnd = (mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VBlankSE] >> 16) & 0x7fffu;
	const uint32_t hubpVBlankEnd = (mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Blank0] >> 16) & 0x7fffu;
	const uint32_t newVStartup = mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VStartup] & 0x3ffu;
	assert(newVBlankEnd == hubpVBlankEnd);
	assert(newVStartup > 0u && newVStartup < newVBlankEnd);
	assert(mock.phyDriveCalls >= 8u); // per-lane drive calls during CR + EQ
	assert(mock.deniedWrites == 0u);
	dpcd.curLinkBwSet = mock.dpcd[0x0100u];
	dpcd.curDscEnable = mock.dpcd[0x0160u];

	// 4. 4K@160Hz -> 4K@60Hz (Clean DSC teardown + FEC off!)
	const auto t60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u, 352000u, 1420000000ULL);
	const auto r60 = rdna4modeset::applyMode(hw, out, dpcd, t60, 1900000u, 1800000u);
	assert(r60.status == rdna4modeset::kOk);
	assert(mock.dpcd[0x0160u] == 0x00u);
	assert(mock.dpcd[0x0120u] == 0x00u); // FEC_READY cleared on FEC teardown
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaVbidMisc + db] & 0xffff8000u) == 0u);
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db] & 1u) == 0u);
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataFmt] & 0x30u) == 0u);
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2DscTop0Ctrl] & 1u) == 0u);
	assert(((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] >> 8) & 3u) == 0u); // back to 1 px/cycle (<=720MHz)
	assert(((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidTiming + db] >> 14) & 3u) == 0u);
	assert(mock.deniedWrites == 0u);
}

void testFailureRollbacksRestoreExactState() {
	const auto out = makeOut();
	const auto dpcd = makeMiMonitorDpcd(0x14u);
	const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);

	// Case A0: HBR3 EQ failure automatically falls back to HBR2+DSC when HBR2 can carry the mode
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.failEqMinRate = 0x1eu;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kOk && !r.rolledBack);
		assert(r.fallbackSteps == 1u);
		assert(r.trainedLinkRate == 0x14u && r.dscBppX16 != 0u);
		assert(mock.dpcd[0x0100u] == 0x14u);
		assert(mock.dpcd[0x0160u] == 0x01u);
		assert(mock.deniedWrites == 0u);
	}

	// Case A1: a cable with a broken lane trains on two lanes, and the next modeset starts there
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.failEqAboveLanes = 2u;
		rdna4modeset::DegradedLinkCap cap {};
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t160, 1900000u, 1800000u,
		                                       true, true, false, 8u, 10u, -1, nullptr, true, &cap);
		assert(r.status == rdna4modeset::kOk && !r.rolledBack);
		assert(r.trainedLinkRate == 0x1eu && (mock.dpcd[0x0101u] & 0x1fu) == 2u && r.dscBppX16 != 0u);
		assert(cap.maxLanes == 2u && cap.allows(false, 0x1eu) && !cap.allows(true, 0x01u));
		auto live = dpcd;
		live.curLinkBwSet = 0x1eu;
		live.curLaneCountSet = 2u;
		const auto ladder = rdna4modeset::buildLinkFallbackLadder(t160, live, 1900000u, 1800000u,
		                                                          true, true, 8u, 10u, false, true, &cap);
		assert(ladder.count >= 1u && ladder.rungs[0].targetLanes == 2u && ladder.rungs[0].targetLinkRate == 0x1eu);
		cap.reset();
		assert(cap.maxLanes == 0u);
		// A ceiling left by a modeset that ran out of time must not hide the narrower link.
		cap.recordFailure(false, 0x0au);
		const auto narrow = rdna4modeset::buildLinkFallbackLadder(t160, dpcd, 1900000u, 1800000u,
		                                                          true, true, 8u, 10u, false, true, &cap);
		assert(narrow.count == 1u && narrow.firstReducedLaneRung == 0u && narrow.rungs[0].targetLanes == 2u);
	}

	// Case A: Link EQ training failure across all valid rungs rolls back to HBR2 + 4K@60Hz untouched
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const uint32_t origHTot = mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal];
		const uint32_t origDtoP = mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase];
		const uint32_t origHubpB0 = mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Blank0];
		mock.failEqMinRate = 0x14u;
		mock.failEqMaxPhyEnableCalls = 9u; // 3 attempts each for HBR3+DSC, HBR2+DSC and two lanes; allow rollback retrain on call #10
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kLinkTrainFailed && r.rolledBack);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal] == origHTot);
		assert(mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase] == origDtoP);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Blank0] == origHubpB0);
		assert(mock.dpcd[0x0100u] == 0x14u);
		assert(mock.dpcd[0x0160u] == 0x00u);
		assert(mock.deniedWrites == 0u);
	}

	// Case B: OPTC underflow after unblank rolls back completely (including DSC disable & HBR2 restore)
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const uint32_t origVTot = mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotal];
		const uint32_t origPfmt = mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + rdna4modeset::kSeg2DigStride];
		mock.injectUnderflow = true;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kUnderflow && r.rolledBack);
		assert((r.diagOptcG & rdna4det::kOptcUnderflowMask) == 0x0400u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotal] == origVTot);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + rdna4modeset::kSeg2DigStride] == origPfmt);
		assert(mock.dpcd[0x0100u] == 0x14u);
		assert(mock.dpcd[0x0160u] == 0x00u);
		assert(mock.deniedWrites == 0u);
	}

	// Case B2: Non-underflow OPTC bit 11 (0x0800) must not falsely trigger kUnderflow
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.regs[kSeg2 + rdna4modeset::kSeg2OptcInGlobal] = 0x00000800u;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kOk);
		assert(r.diagOptcG == 0u);
		assert(mock.deniedWrites == 0u);
	}

	// Case C: OTG frame stall triggers kRateMismatch and full rollback
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const uint32_t origDtoP = mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase];
		mock.injectFrameStall = true;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kRateMismatch && r.rolledBack);
		assert(mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase] == origDtoP);
		assert(mock.dpcd[0x0100u] == 0x14u);
		assert(mock.dpcd[0x0160u] == 0x00u);
		assert(mock.deniedWrites == 0u);
	}

	// Case D: forceRetrain=true retrains DP link & rebinds DIG even on same rate (DPMS wake)
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto t60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u, 352000u, 1420000000ULL);
		const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
		// Simulate post-DPMS-off blanked stream & cleared DIG enables
		mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] = 0x00000200u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + db] = 0u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] = 0u;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t60, 1900000u, 1800000u,
		                                       /*allowRetrain=*/true, /*allowDsc=*/true,
		                                       /*forceRetrain=*/true);
		assert(r.status == rdna4modeset::kOk && !r.rolledBack);
		assert(mock.phyEnableCalls == 1u && mock.lastPhyRate == 0x14u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + db] & 1u) != 0u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] & 1u) != 0u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] & 0x10001u) == 0x10001u);
		assert(mock.deniedWrites == 0u);
	}

	// Case E: forceRetrain=true with link training failure does NOT roll back & unblank dead PHY
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto t60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u, 352000u, 1420000000ULL);
		const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] = 0x00000200u;
		mock.failLinkEq = true;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, dpcd, t60, 1900000u, 1800000u,
		                                       /*allowRetrain=*/true, /*allowDsc=*/true,
		                                       /*forceRetrain=*/true);
		assert(r.status == rdna4modeset::kLinkTrainFailed && !r.rolledBack);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] & 0x10001u) == 0u);
		assert(mock.deniedWrites == 0u);
	}
}

void testDscCapabilityGating() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;
	const auto t4k144 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 144u, 352000u, 1420000000ULL);
	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const auto t1440p240 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 240u);
	const auto tUw240 = rdna4edidmodes::makeCvtRb2Timing(3440u, 1440u, 240u);

	const auto base = makeMiMonitorDpcd(0x14u);
	const uint64_t hbr3OnlyMaxHz = rdna4modeset::maxSupportedPixelClockHz(base, kDispMax, kDppMax, true, false);
	const uint64_t fullDscMaxHz = rdna4modeset::maxSupportedPixelClockHz(base, kDispMax, kDppMax, true, true);
	assert(fullDscMaxHz == 1600000000ULL); // 400 MP/s * 4 slices < link & clock ceiling
	assert(fullDscMaxHz > hbr3OnlyMaxHz);

	// 1. RGB color format gate (DPCD 0x0069 bit 0)
	{
		auto d = base;
		d.dscColorFormatCap = 0x00u; // none
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(rdna4modeset::planMode(t4k160, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		d.dscColorFormatCap = 0x10u; // YCbCr 4:2:0 native only, no RGB
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(rdna4modeset::planMode(tUw240, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		d.dscColorFormatCap = 0x1fu; // RGB + YCbCr
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
	}

	// 2. Color depth gate (DPCD 0x006A: bit1=8bpc, bit2=10bpc, bit3=12bpc) parameterized by bpc
	{
		auto d = base;
		d.dscColorDepthCap = 0x02u; // 8 bpc only
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 192u));
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 12u, 192u));

		d.dscColorDepthCap = 0x06u; // 8 + 10 bpc (no 12 bpc)
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 192u));
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 12u, 192u));

		d.dscColorDepthCap = 0x04u; // 10 bpc only (missing 8 bpc -> 8 bpc planMode/maxClk must reject DSC)
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 192u));
		assert(rdna4modeset::planMode(t4k160, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		d.dscColorDepthCap = 0x00u; // none
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 192u));
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 12u, 192u));

		d.dscColorDepthCap = 0x0eu; // 8 + 10 + 12 bpc
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 192u));
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 12u, 192u));
	}

	// 3. Slice capability (0x0064/0x006D) and max slice width (0x006C) — no blind fallback
	{
		auto d = base;
		d.dscSliceCap1 = 0x02u; // 2 slices only
		d.dscMaxSliceWidth = 0x04u; // 4 * 320 = 1280 px (< 3840 / 2 = 1920)
		assert(rdna4modeset::chooseDscSlicesH(3840u, d) == 0u);
		assert(rdna4modeset::planMode(t4k160, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);

		d.dscSliceCap1 = 0x0au; // 2 and 4 slices
		d.dscMaxSliceWidth = 0x02u; // 640 px (< 3840 / 4 = 960)
		assert(rdna4modeset::chooseDscSlicesH(3840u, d) == 0u);
		assert(rdna4modeset::planMode(t4k160, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);

		d.dscMaxSliceWidth = 0x03u; // 960 px == 3840 / 4 -> exact fit
		assert(rdna4modeset::chooseDscSlicesH(3840u, d) == 4u);
		assert(rdna4modeset::planMode(t4k160, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Hbr3_Dsc12);

		d.dscMaxSliceWidth = 0x00u; // unspecified -> DP 1.4 2560 px baseline
		assert(rdna4modeset::chooseDscSlicesH(3840u, d) == 4u);

		d.dscSliceCap1 = 0x20u; // 8 slices only (exceeds single-DSCC 4-slice limit)
		assert(rdna4modeset::chooseDscSlicesH(3840u, d) == 0u);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		d.dscSliceCap1 = 0x00u;
		d.dscSliceCap2 = 0x01u; // 16 slices only
		assert(rdna4modeset::chooseDscSlicesH(3840u, d) == 0u);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		// 1-slice sink fits 2560x1440@165Hz (~680 MHz <= 1000 MP/s), rejects 2560x1440@240Hz (> 1000 MP/s)
		// and rejects 3840-wide (3840 > 2560 max slice width)
		const auto t1440p165 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 165u);
		d.dscSliceCap1 = 0x01u;
		d.dscSliceCap2 = 0x00u;
		d.dscMaxSliceWidth = 0x08u; // 2560 px
		d.dscPeakThroughput0 = 0x0eu; // 1000 MP/s
		assert(rdna4modeset::chooseDscSlicesH(2560u, d, t1440p165.pixelClockHz) == 1u);
		assert(rdna4modeset::chooseDscSlicesH(2560u, d, t1440p240.pixelClockHz) == 0u);
		assert(rdna4modeset::chooseDscSlicesH(3840u, d, t4k144.pixelClockHz) == 0u);
	}

	// 4. Peak throughput Mode 0 (0x006B[3:0]) per-slice gating
	{
		auto d = base;
		d.dscPeakThroughput0 = 0x00u; // Mode 0 unsupported
		assert(rdna4modeset::chooseDscSlicesH(3840u, d, t4k144.pixelClockHz) == 0u);
		assert(rdna4modeset::planMode(t4k144, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		d.dscPeakThroughput0 = 0x01u; // 340 MP/s per slice -> 1360 MHz @ 4-slice-max sink
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == 1360000000ULL);
		assert(rdna4modeset::planMode(t4k144, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Hbr3_Dsc12);
		assert(rdna4modeset::planMode(t4k160, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);

		// Real 8-slice 340 MP/s sink (DPCD 0x64=0x3b, 0x6b=0x11): 4K@160Hz (1408 MHz, active 331.8 MP/s/slice) passes, 8K@60 (2084 MHz) stays refused
		auto d8 = base;
		d8.dscRcBufBlkSize = 0x03u;
		d8.dscRcBufSize = 0x7fu;
		d8.dscSliceCap1 = 0x3bu;
		d8.dscLineBufDepth = 0x07u;
		d8.dscColorFormatCap = 0x0fu;
		d8.dscColorDepthCap = 0x0eu;
		d8.dscPeakThroughput0 = 0x11u;
		d8.dscMinBppInc = 0x04u;
		assert(rdna4modeset::maxSupportedPixelClockHz(d8, kDispMax, kDppMax) == 1496000000ULL);
		const auto p160Real = rdna4modeset::planMode(t4k160, d8, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(p160Real.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && p160Real.dscSlicesH == 4u && p160Real.bpc == 10u);
		rdna4edidmodes::DetailedTiming t8k60 {};
		t8k60.width = 7680u; t8k60.height = 4320u; t8k60.hBlank = 280u; t8k60.vBlank = 45u;
		t8k60.pixelClockHz = 2084724000ULL;
		assert(rdna4modeset::planMode(t8k60, d8, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);

		d.dscPeakThroughput0 = 0x0fu; // 170 MP/s per slice -> 680 MHz @ 4 slices (< HBR3 uncompressed)
		assert(rdna4modeset::planMode(t4k144, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		// 2-slice-only sink: 400 MP/s * 2 = 800 MHz rejects 4K@144, 800 MP/s * 2 = 1600 MHz accepts 2 slices
		d.dscSliceCap1 = 0x02u;
		d.dscPeakThroughput0 = 0x02u; // 400 MP/s
		assert(rdna4modeset::planMode(t4k144, d, kDispMax, kDppMax).tier == rdna4modeset::LinkTier::Unsupported);
		d.dscPeakThroughput0 = 0x0au; // 800 MP/s
		const auto p2 = rdna4modeset::planMode(t4k144, d, kDispMax, kDppMax);
		assert(p2.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && p2.dscSlicesH == 2u);
	}

	// 5. RC buffer capacity (0x0062/0x0063)
	{
		auto d = base;
		d.dscRcBufBlkSize = 0x00u; // 1 KiB
		d.dscRcBufSize = 0x00u;    // 1 block = 1 KiB (8192 bits) -> too small
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		d.dscRcBufSize = 0x01u; // 2 blocks = 2 KiB (16384 bits): 4K 4-slice (15036 b) fits, 2-slice (19836 b) does not
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		d.dscSliceCap1 = 0x02u; // 2-slice only
		d.dscPeakThroughput0 = 0x0au; // 800 MP/s
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));

		d.dscRcBufBlkSize = 0x02u; // 16 KiB
		d.dscRcBufSize = 0x00u;    // 1 block = 16 KiB -> fits 2-slice easily
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
	}

	// 6. Min BPP increment (0x006F[2:0]) and DSC rev (0x0061)
	{
		auto d = base;
		d.dscMinBppInc = 0x04u; // 1/1 bpp (step 16): 12.0 bpp passes, 10.5 bpp fails
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 12u * 16u));
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 10u * 16u + 8u));

		d.dscMinBppInc = 0x78u | 0x03u; // upper DP 2.0 bits set + 1/2 bpp (step 8)
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 10u * 16u + 8u));
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 10u, 10u * 16u + 4u));

		d.dscMinBppInc = 0x05u; // reserved
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) == hbr3OnlyMaxHz);

		d = base;
		d.dscRev = 0x00u;
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		d.dscRev = 0x12u; // major=2 != 1 -> rejected
		assert(!rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u));
		d.dscRev = 0x11u; // DSC 1.1 -> accepted with versionMinor=1
		rdna4modeset::DscValidatedConfig cfg {};
		assert(rdna4modeset::validateDscSinkCaps(t4k160, d, 8u, 192u, &cfg));
		assert(cfg.dscVersionMinor == 1u);
	}
}

void testDscRejectBeforeTeardownAndBlockPredHw() {
	const auto out = makeOut();
	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;

	// Case 1: Unsupported DSC sinks MUST fail closed in applyMode() with ZERO register writes / teardown
	auto verifyZeroTeardown = [&](const rdna4aux::DpcdCaps &badDpcd) {
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const uint32_t origStream = mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db];
		const uint32_t origHTot = mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal];
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, badDpcd, t4k160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kUnsupported);
		assert(!r.rolledBack);
		assert(mock.totalWrites == 0u);
		assert(mock.phyDisableCalls == 0u && mock.phyEnableCalls == 0u);
		assert(mock.raiseClocksCalls == 0u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] == origStream);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal] == origHTot);
		assert(mock.dpcd[0x0160u] == 0x00u);
	};
	{
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscColorFormatCap = 0x10u; // no RGB
		verifyZeroTeardown(d);
	}
	{
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscColorDepthCap = 0x04u; // 10 bpc only, no 8 bpc
		verifyZeroTeardown(d);
	}
	{
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscPeakThroughput0 = 0x01u; // 340 MP/s * 4 = 1360 MHz < 1408 MHz
		verifyZeroTeardown(d);
	}
	{
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscMaxSliceWidth = 0x02u; // 640 px < 960 px
		verifyZeroTeardown(d);
	}

	// Case 2: blockPred=0 vs blockPred=1 propagates to both HW DSCC_PPS_CONFIG1 bit 13 and VPG PPS byte 4 bit 5
	for (uint8_t bp = 0u; bp <= 1u; ++bp) {
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscBlockPred = bp;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, d, t4k160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kOk && r.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12);
		const uint32_t ppsCfg1 = mock.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Pps0 + 1u];
		assert((ppsCfg1 & (1u << 12)) != 0u); // CONVERT_RGB = 1
		assert(((ppsCfg1 >> 13) & 1u) == bp); // BLOCK_PRED_ENABLE matches DPCD 0x0066[0]
		assert(mock.vpgPpsValid);
		assert(mock.vpgPps[4] == (bp ? 0x30u : 0x10u));
		assert(mock.deniedWrites == 0u);
	}

	// Case 3: DSC 1.1 sink (0x0061 = 0x11) emits version_minor=1 and clears ALTERNATE_ICH_ENCODING_EN (bit 8)
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscRev = 0x11u;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, d, t4k160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kOk);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Cfg0] & (1u << 8)) == 0u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Pps0] & 0xffu) == 0x11u);
		assert(mock.vpgPpsValid && mock.vpgPps[0] == 0x11u);
		assert(mock.deniedWrites == 0u);
	}
}

void testLineBufDepthDecodeAndOverflowFix() {
	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const auto out0 = makeOut();

	// 1. End-to-end DPCD 0x0065 decoding through applyMode(): 0x00->9, 0x08->8, 0x04->13, 0x07->16 clamped to 13
	struct LbCase { uint8_t raw65; uint32_t expectEncoded; };
	static constexpr LbCase kCases[] = {
		{ 0x00u, 9u },  // code 0 is 9 bits (must NOT default to 13!)
		{ 0x08u, 8u },  // code 8 is 8 bits (must NOT produce 16 or 13!)
		{ 0x04u, 13u }, // code 4 is 13 bits
		{ 0x07u, 13u }, // code 7 is 16 bits, clamped to DCN 4.01 encoder max 13 bits
	};
	for (const auto &c : kCases) {
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscLineBufDepth = c.raw65;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out0, d, t4k160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kOk);
		const uint32_t pps0 = mock.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Pps0];
		assert(((pps0 >> 24) & 0x0fu) == c.expectEncoded);
		assert(((pps0 >> 28) & 0x0fu) == 8u);
		assert(mock.vpgPpsValid && mock.vpgPps[3] == static_cast<uint8_t>((8u << 4) | c.expectEncoded));
		assert(mock.deniedWrites == 0u);
	}
	// Reserved DPCD 0x0065 code (0x09..0x0f) must fail closed before teardown
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		auto d = makeMiMonitorDpcd(0x14u);
		d.dscLineBufDepth = 0x09u;
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out0, d, t4k160, 1900000u, 1800000u);
		assert(r.status == rdna4modeset::kUnsupported && !r.rolledBack && mock.totalWrites == 0u);
	}

	// 2. Direct lineBufDepth=13 vs lineBufDepth=16 encoding across 8/10/12 bpc in both PPS byte 3
	//    and HW DSCC_PPS_CONFIG0 (tested on OTG0/DIG1 and non-zero OTG2/DIG2 for pipe generality).
	const uint32_t testOtgs[2] = { 0u, 2u };
	const uint32_t testBpcs[3] = { 8u, 10u, 12u };
	for (uint32_t otgIdx : testOtgs) {
		MockDcn mock;
		mock.otg = otgIdx;
		mock.dig = (otgIdx == 0u) ? 1u : 2u;
		mock.aux = mock.dig;
		mock.hpd = mock.dig;
		mock.initLiveMiMonitor4k60();
		rdna4aux::ActiveOutput out {};
		out.found = true;
		out.isDp = true;
		out.otg = mock.otg;
		out.dig = mock.dig;
		out.link = mock.dig;
		out.aux = mock.aux;
		out.hpd = mock.hpd;
		out.auxValid = true;
		const uint32_t ppsBase = kSeg2 + rdna4modeset::kSeg2Dscc0Pps0 + mock.otg * rdna4modeset::kSeg2DscStride;

		for (uint32_t bpc : testBpcs) {
			rdna4modeset::DscParams dp {};
			assert(rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &dp, false, 2u));
			dp.bpc = bpc;

			// lineBufDepth = 13 -> encoded nibble 0x0d, bpc intact
			dp.lineBufDepth = 13u;
			uint8_t pps13[128] {};
			rdna4modeset::packDscPps128(dp, pps13);
			assert(pps13[3] == static_cast<uint8_t>((bpc << 4) | 0x0du));
			assert(rdna4modeset::configureDscHardware(mock.makeHw(), out, true, &dp));
			const uint32_t hw13 = mock.regs[ppsBase + 0u];
			assert(((hw13 >> 24) & 0x0fu) == 13u);
			assert(((hw13 >> 28) & 0x0fu) == bpc);
			assert(hw13 == (0x00000012u | (13u << 24) | (bpc << 28)));
			assert(mock.vpgPps[3] == pps13[3]);

			// lineBufDepth = 16 -> encoded nibble 0x00, ZERO overflow into bit 28 (bpc preserved!)
			dp.lineBufDepth = 16u;
			uint8_t pps16[128] {};
			rdna4modeset::packDscPps128(dp, pps16);
			assert(pps16[3] == static_cast<uint8_t>((bpc << 4) | 0x00u));
			assert(rdna4modeset::configureDscHardware(mock.makeHw(), out, true, &dp));
			const uint32_t hw16 = mock.regs[ppsBase + 0u];
			assert(((hw16 >> 24) & 0x0fu) == 0u);
			assert(((hw16 >> 28) & 0x0fu) == bpc);
			assert(hw16 == (0x00000012u | (bpc << 28)));
			assert(mock.vpgPps[3] == pps16[3]);
			assert(mock.deniedWrites == 0u);
		}
	}
}

void testModesetWaitPureAndBlankIdle() {
	// 1. Dynamic edge-synced frame verification across generic refresh rates
	static constexpr uint32_t kRatesMilliHz[] = {
		24000u, 48000u, 59940u, 60000u, 120000u, 144000u, 160000u, 240000u, 300000u, 360000u
	};
	assert(rdna4modeset::frame_period_us(0u) == rdna4modeset::kFrameVerifyCapUs);
	assert(rdna4modeset::frame_verify_budget_us(0u) == rdna4modeset::kFrameVerifyCapUs);
	for (uint32_t rateMHz : kRatesMilliHz) {
		const uint32_t periodUs = rdna4modeset::frame_period_us(rateMHz);
		const uint32_t budgetUs = rdna4modeset::frame_verify_budget_us(rateMHz);
		const uint32_t pollUs = rdna4modeset::frame_verify_poll_us(rateMHz);
		assert(pollUs >= 50u && pollUs <= 500u);
		if (rateMHz <= 26000u) {
			assert(budgetUs == rdna4modeset::kFrameVerifyCapUs);
		} else {
			assert(budgetUs <= rdna4modeset::kFrameVerifyCapUs);
			assert(budgetUs == (rdna4modeset::kFrameVerifyMinFrames + 2u) * periodUs);
		}

		// Synthetic frame counter starting mid-frame with small poll jitter (+/- 15 us).
		const uint64_t tStart = 500000ULL;
		const uint64_t phaseOffsetUs = periodUs / 3u;
		uint32_t fBase = 1000u;
		auto synthFrameAt = [&](uint64_t tUs) -> uint32_t {
			const uint64_t dt = tUs - tStart + phaseOffsetUs;
			const uint64_t adv = (dt * rateMHz) / 1000000000ULL;
			return fBase + static_cast<uint32_t>(adv);
		};

		rdna4modeset::FrameVerify fv { synthFrameAt(tStart), 0u, 0u, 0u, false };
		uint64_t tNow = tStart;
		bool finished = false;
		uint32_t iter = 0u;
		while (tNow - tStart < budgetUs) {
			const int32_t jitter = ((iter & 1u) != 0u) ? 15 : -15;
			const uint32_t stepUs = (pollUs > 20u) ? static_cast<uint32_t>(static_cast<int32_t>(pollUs) + jitter) : pollUs;
			tNow += stepUs;
			++iter;
			if (rdna4modeset::frame_verify_step(fv, synthFrameAt(tNow), tNow)) {
				finished = true;
				break;
			}
		}
		if (rateMHz <= 26000u) {
			// Cap path: even if < 3 post-sync edges fit inside 150 ms, fallback computes quantized mHz.
			const uint32_t fEnd = synthFrameAt(tNow);
			const uint32_t got = (finished && fv.synced && fv.frames >= rdna4modeset::kFrameVerifyMinFrames)
			                         ? rdna4modeset::measured_milli_hz(fv.frames, tNow - fv.tEdgeUs)
			                         : rdna4modeset::measured_milli_hz(fEnd - fv.f0, tNow - tStart);
			assert(got > 0u);
		} else {
			assert(finished && fv.synced && fv.frames >= rdna4modeset::kFrameVerifyMinFrames);
			const uint32_t got = rdna4modeset::measured_milli_hz(fv.frames, tNow - fv.tEdgeUs);
			const uint32_t diff = (got >= rateMHz) ? (got - rateMHz) : (rateMHz - got);
			// Measured mHz must be within 1% at 3 edge-synced frames.
			assert(diff * 100u <= rateMHz);
		}

		// Missing edge (stalled counter): never finishes early and never divides by zero.
		rdna4modeset::FrameVerify stalled { 42u, 0u, 0u, 0u, false };
		assert(!rdna4modeset::frame_verify_step(stalled, 42u, tStart + pollUs));
		assert(!stalled.synced && stalled.frames == 0u);
		assert(rdna4modeset::measured_milli_hz(0u, 0u) == 0u);
	}

	// 2. blank_idle_us / same_link_no_dsc truth table across generic profiles
	//    1080p300 HBR2x4, 1440p240 HBR3x4, 4K160 HBR3x4 DSC, 4K60 HBR2x4
	struct LinkProfile {
		uint8_t rate;
		uint8_t lanes;
		bool fec;
		bool dsc;
	};
	constexpr LinkProfile k1080p300Hbr2 { 0x14u, 4u, false, false };
	constexpr LinkProfile k1440p240Hbr3 { 0x1eu, 4u, false, false };
	constexpr LinkProfile k4k160Hbr3Dsc { 0x1eu, 4u, true,  true  };
	constexpr LinkProfile k4k60Hbr2     { 0x14u, 4u, false, false };

	auto idleFor = [](LinkProfile cur, LinkProfile tgt, bool forceRetrain) {
		return rdna4modeset::blank_idle_us(rdna4modeset::same_link_no_dsc(
		    forceRetrain, cur.rate, tgt.rate, cur.lanes, tgt.lanes,
		    cur.fec, tgt.fec, cur.dsc, tgt.dsc));
	};
	// Same link, no DSC either side, no forceRetrain -> 2000 us
	assert(idleFor(k4k60Hbr2, k1080p300Hbr2, false) == rdna4modeset::kBlankIdleSameLinkUs);
	assert(idleFor(k1440p240Hbr3, k1440p240Hbr3, false) == rdna4modeset::kBlankIdleSameLinkUs);
	// forceRetrain -> 20000 us
	assert(idleFor(k4k60Hbr2, k1080p300Hbr2, true) == rdna4modeset::kBlankIdleFullUs);
	// Rate difference -> 20000 us
	assert(idleFor(k4k60Hbr2, k1440p240Hbr3, false) == rdna4modeset::kBlankIdleFullUs);
	// Lane difference -> 20000 us
	assert(idleFor(LinkProfile{ 0x14u, 2u, false, false }, k4k60Hbr2, false) == rdna4modeset::kBlankIdleFullUs);
	// FEC difference -> 20000 us
	assert(idleFor(LinkProfile{ 0x1eu, 4u, true, false }, k1440p240Hbr3, false) == rdna4modeset::kBlankIdleFullUs);
	// DSC entering, leaving, or DSC -> DSC -> 20000 us
	assert(idleFor(k1440p240Hbr3, k4k160Hbr3Dsc, false) == rdna4modeset::kBlankIdleFullUs);
	assert(idleFor(k4k160Hbr3Dsc, k1440p240Hbr3, false) == rdna4modeset::kBlankIdleFullUs);
	assert(idleFor(k4k160Hbr3Dsc, k4k160Hbr3Dsc, false) == rdna4modeset::kBlankIdleFullUs);

	// 3. End-to-end applyMode records blankIdleUs: 2000 us on same-link non-DSC, 20000 us on DSC switch.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto out = makeOut();
		const auto d = makeMiMonitorDpcd(0x14u);
		const auto t1080p240 = rdna4edidmodes::makeCvtRb2Timing(1920u, 1080u, 240u, 420000u, 540000000ULL);
		const auto rFast = rdna4modeset::applyMode(mock.makeHw(), out, d, t1080p240, 1900000u, 1800000u);
		assert(rFast.status == rdna4modeset::kOk);
		assert(rFast.blankIdleUs == rdna4modeset::kBlankIdleSameLinkUs);
		assert(mock.deniedWrites == 0u);
	}
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto out = makeOut();
		const auto d = makeMiMonitorDpcd(0x14u);
		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const auto rDsc = rdna4modeset::applyMode(mock.makeHw(), out, d, t4k160, 1900000u, 1800000u);
		assert(rDsc.status == rdna4modeset::kOk);
		assert(rDsc.blankIdleUs == rdna4modeset::kBlankIdleFullUs);
		assert(mock.deniedWrites == 0u);
	}
}

void testParameterizedLinkAndDowngradeFallback() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;
	const auto out = makeOut();

	// 1. DP 1.2 sink (max HBR2 0x14, 4 lanes) booted on RBR (0x06): planMode upgrades to HBR2 4-lane for 4K@60Hz.
	{
		auto d = makeMiMonitorDpcd(0x06u);
		d.maxLinkRate = 0x14u;
		d.extMaxLinkRate = 0x14u;
		d.dscSupported = false;
		const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
		const auto p = rdna4modeset::planMode(t4k60, d, kDispMax, kDppMax);
		assert(p.tier == rdna4modeset::LinkTier::Hbr3_8bpc && p.targetLinkRate == 0x14u && p.targetLanes == 4u && !p.useDsc);
		assert(rdna4modeset::maxSupportedPixelClockHz(d, kDispMax, kDppMax) >= t4k60.pixelClockHz);
	}

	// 2. 2-lane HBR3 USB-C DP Alt Mode sink booted on 2-lane HBR1: planMode selects 2-lane HBR3 for 1440p@120Hz.
	{
		auto d = makeMiMonitorDpcd(0x0au);
		d.curLaneCountSet = 2u;
		d.maxLaneCount = 2u;
		d.extMaxLaneCount = 2u;
		d.dscSupported = false;
		const auto t1440p120 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 120u);
		const auto p = rdna4modeset::planMode(t1440p120, d, kDispMax, kDppMax);
		assert(p.tier == rdna4modeset::LinkTier::Hbr3_8bpc && p.targetLinkRate == 0x1eu && p.targetLanes == 2u && !p.useDsc);
	}

	// 3. Direct trainDpLinkWithFallback: HBR3 -> HBR2 -> HBR1 downgrade on marginal cable.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		auto d = makeMiMonitorDpcd(0x1eu);
		mock.failEqMinRate = 0x1eu; // HBR3 fails, HBR2 succeeds
		uint8_t trained = 0u;
		const uint64_t req4k60 = rdna4aux::requiredRgbKbps(533250000ULL, 8u);
		assert(rdna4modeset::trainDpLinkWithFallback(mock.makeHw(), out, d, 0x1eu, 4u, false,
		                                             req4k60, 1003ULL, 1000ULL, &trained));
		assert(trained == 0x14u && mock.dpcd[0x0100u] == 0x14u);

		// HBR3 and HBR2 both fail -> downgrades to HBR1 for 1080p@60Hz (148.5 MHz).
		mock.failEqMinRate = 0x14u;
		trained = 0u;
		const uint64_t req1080p60 = rdna4aux::requiredRgbKbps(148500000ULL, 8u);
		assert(rdna4modeset::trainDpLinkWithFallback(mock.makeHw(), out, d, 0x1eu, 4u, false,
		                                             req1080p60, 1003ULL, 1000ULL, &trained));
		assert(trained == 0x0au && mock.dpcd[0x0100u] == 0x0au);
	}

	// 4. applyMode: 4K@120Hz planned as uncompressed HBR3 degrades cleanly to HBR2 + FEC + DSC when HBR3 fails EQ.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.failEqMinRate = 0x1eu;
		const auto d = makeMiMonitorDpcd(0x14u);
		const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, d, t120, kDispMax, kDppMax);
		assert(r.status == rdna4modeset::kOk && !r.rolledBack);
		assert(r.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12);
		assert(r.trainedLinkRate == 0x14u && r.trainedLanes == 4u);
		assert(mock.dpcd[0x0100u] == 0x14u && mock.dpcd[0x0160u] == 0x01u);
		assert(mock.deniedWrites == 0u);
	}

	// 5. applyMode: 4K@120Hz with allowDsc=false fails closed and rolls back when HBR3 fails (HBR2 cannot fit uncompressed).
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.failEqMinRate = 0x1eu;
		const auto d = makeMiMonitorDpcd(0x14u);
		const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
		const auto r = rdna4modeset::applyMode(mock.makeHw(), out, d, t120, kDispMax, kDppMax, true, false);
		assert(r.status == rdna4modeset::kLinkTrainFailed && r.rolledBack);
		assert(mock.dpcd[0x0100u] == 0x14u && mock.dpcd[0x0160u] == 0x00u);
		assert(mock.deniedWrites == 0u);
	}
}

void testTenBitSdrLinkAndPlaneFormat() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;
	const auto out = makeOut();
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
	const uint32_t fb = out.otg * rdna4modeset::kSeg2FmtStride;
	const uint32_t hb = out.otg * rdna4modeset::kSeg2HubpStride;
	const uint32_t cb = out.otg * rdna4modeset::kSeg2CnvcStride;

	// 1. Pure DP_PIXEL_FORMAT / DP_MSA_COLORIMETRY / FMT_BIT_DEPTH_CONTROL bitfield preservation.
	assert(rdna4modeset::dpComponentDepthCode(6u) == 0u);
	assert(rdna4modeset::dpComponentDepthCode(8u) == 1u);
	assert(rdna4modeset::dpComponentDepthCode(10u) == 2u);
	assert(rdna4modeset::dpComponentDepthCode(12u) == 3u);
	assert(rdna4modeset::decodeDpPixelFormatBpc(0x00000000u) == 6u);
	assert(rdna4modeset::decodeDpPixelFormatBpc(0x00000100u) == 8u);
	assert(rdna4modeset::decodeDpPixelFormatBpc(0x00000200u) == 10u);
	assert(rdna4modeset::decodeDpPixelFormatBpc(0x00000300u) == 12u);
	assert(rdna4modeset::dpPixelFormatValue(0xa50107ffu, 10u, false) == 0xa50002ceu);
	assert(rdna4modeset::dpPixelFormatValue(0xa50107ffu, 10u, true) == 0xa50002cfu);
	assert(rdna4modeset::dpPixelFormatValue(0x00000200u, 8u, false) == 0x00000100u);
	assert(rdna4modeset::msaMisc0(6u) == 0x00u);
	assert(rdna4modeset::msaMisc0(8u) == 0x20u);
	assert(rdna4modeset::msaMisc0(10u) == 0x40u);
	assert(rdna4modeset::msaMisc0(12u) == 0x60u);
	assert(rdna4modeset::dpMsaColorimetryValue(0x20abcdefu, 10u) == 0x40abcdefu);
	assert(rdna4modeset::dpMsaColorimetryValue(0x40123456u, 8u) == 0x20123456u);
	assert(rdna4modeset::fmtBitDepthControl(8u) == 0x0000c900u);  // SPATIAL8
	assert(rdna4modeset::fmtBitDepthControl(10u) == 0x0000d100u); // SPATIAL10
	assert(rdna4modeset::fmtBitDepthControl(12u) == 0x00000000u); // passthrough

	// 2. DSC 1.2a 10 bpc and 12 bpc parameter / PPS verification (Linux drm_dsc_helper.c 1.2 4:4:4 @ 12 bpp).
	{
		rdna4modeset::DscParams p10 {}, p12 {};
		uint8_t pps10[128] {}, pps12[128] {};
		assert(rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &p10, true, 2u, 10u));
		rdna4modeset::packDscPps128(p10, pps10);
		assert(p10.bpc == 10u && p10.bppX16 == 192u && p10.flatnessMinQp == 7u && p10.rcQuantIncrLimit0 == 15u);
		assert(((pps10[3] >> 4) & 0xfu) == 10u);
		assert(p10.rangeMinQp[0] == 0u && p10.rangeMaxQp[0] == 2u && p10.rangeMinQp[14] == 14u && p10.rangeMaxQp[14] == 15u);

		assert(rdna4modeset::computeDscParams(3840u, 2160u, 4u, 108u, 13u, &p12, true, 2u, 12u));
		rdna4modeset::packDscPps128(p12, pps12);
		assert(p12.bpc == 12u && p12.bppX16 == 192u && p12.flatnessMinQp == 11u && p12.rcQuantIncrLimit0 == 19u);
		assert(((pps12[3] >> 4) & 0xfu) == 12u);
		assert(p12.rangeMinQp[0] == 0u && p12.rangeMaxQp[0] == 6u && p12.rangeMinQp[14] == 18u && p12.rangeMaxQp[14] == 19u);
	}

	// 3. planMode invariant sweep across timings, link caps, sinkMaxBpc {8,10,12}, and capBpc {8,10,12}.
	{
		const rdna4edidmodes::DetailedTiming timings[] = {
			rdna4edidmodes::makeCvtRb2Timing(1920u, 1080u, 60u),
			rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 144u),
			rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u),
			rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u),
			rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL),
		};
		const uint8_t sinkBpcs[] = { 8u, 10u, 12u };
		const uint8_t capBpcs[]  = { 8u, 10u, 12u };
		const auto dFull = makeMiMonitorDpcd(0x14u); // HBR2 live, HBR3+DSC 8/10/12 bpc cap (0x0e)
		for (const auto &t : timings) {
			for (uint8_t sb : sinkBpcs) {
				uint8_t prevBpc = 0u;
				for (uint8_t cbpc : capBpcs) {
					const auto p = rdna4modeset::planMode(t, dFull, kDispMax, kDppMax, true, true, sb, cbpc);
					assert(p.tier != rdna4modeset::LinkTier::Unsupported);
					const uint8_t lim = (sb < cbpc) ? sb : cbpc;
					assert(p.bpc >= 8u && p.bpc <= lim);
					assert(p.bpc >= prevBpc); // monotonic with cap
					prevBpc = p.bpc;
					if (!p.useDsc) {
						const uint64_t cap = rdna4aux::payloadKbps8b10b(p.targetLinkRate, p.targetLanes);
						const uint64_t req = rdna4aux::requiredRgbKbps(t.pixelClockHz, p.bpc);
						assert(req * 1003ULL <= cap * 1000ULL);
					}
				}
			}
		}

		// 4K@60Hz (533.25 MHz) on 4-lane HBR2 fits 10 bpc uncompressed (15.998 Gbps <= 17.28 Gbps)!
		const auto p4k60_10 = rdna4modeset::planMode(timings[2], dFull, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(p4k60_10.tier == rdna4modeset::LinkTier::Current8bpc && !p4k60_10.useDsc && p4k60_10.bpc == 10u);

		// 4K@120Hz (~1083 MHz) on 4-lane HBR3 (25.92 Gbps): 10 bpc uncompressed needs ~32.5 Gbps ->
		// uncompressed 8 bpc fits HBR3 (25.99 Gbps? CVT-RB2 4K120 is ~1066 MHz -> 25.58 Gbps <= 25.92 Gbps).
		// On 4K@160Hz (1420 MHz), DSC is required; with sink DSC 0x006A supporting 10 bpc -> picks 10 bpc DSC!
		const auto p4k160_10 = rdna4modeset::planMode(timings[4], dFull, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(p4k160_10.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && p4k160_10.useDsc && p4k160_10.bpc == 10u);

		// When sink DSC 0x006A only advertises 8 bpc (0x02), 4K@160Hz gracefully falls back to 8 bpc DSC.
		auto dDsc8Only = dFull;
		dDsc8Only.dscColorDepthCap = 0x02u;
		const auto p4k160_8 = rdna4modeset::planMode(timings[4], dDsc8Only, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(p4k160_8.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && p4k160_8.useDsc && p4k160_8.bpc == 8u);
	}

	// 4. applyMode preserves GOP 10 bpc across modeset AND DPMS forceRetrain, programs FMT SPATIAL10,
	//    honors capBpc=8 kill switch, and rolls back FMT + DP_PIXEL_FORMAT + plane regs on failure.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto d = makeMiMonitorDpcd(0x14u);
		const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
		const auto r10 = rdna4modeset::applyMode(mock.makeHw(), out, d, t4k60, kDispMax, kDppMax,
		                                         true, true, /*forceRetrain=*/true, /*sinkMaxBpc=*/10u, /*capBpc=*/10u,
		                                         /*planeDepth=*/1);
		assert(r10.status == rdna4modeset::kOk && r10.bpcUsed == 10u && !r10.rolledBack);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db] & 0x700u) == (2u << 8));
		assert(((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaColorim + db] >> 24) & 0xffu) == 0x40u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb] == 0x0000d100u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb] == 0x00000001u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb] & 0x7fu) == 10u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb] & 0x17fu) == 10u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb] & (1u << 8)) != 0u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb] == 0xffaa5500u);
		assert(mock.deniedWrites == 0u);

		// capBpc=8 kill switch downgrades link to 8 bpc + SPATIAL8 + 8->12 dyn-exp, and planeDepth=0 restores fmt 8.
		const auto r8 = rdna4modeset::applyMode(mock.makeHw(), out, d, t4k60, kDispMax, kDppMax,
		                                        true, true, false, /*sinkMaxBpc=*/10u, /*capBpc=*/8u,
		                                        /*planeDepth=*/0);
		assert(r8.status == rdna4modeset::kOk && r8.bpcUsed == 8u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db] & 0x700u) == (1u << 8));
		assert(((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaColorim + db] >> 24) & 0xffu) == 0x20u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb] == 0x0000c900u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb] == 0x00000011u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb] & 0x7fu) == 8u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb] & 0x17fu) == 8u);
		assert(mock.deniedWrites == 0u);

		// Frame stall during 8->10 bpc + depth 1 switch rolls back FMT, DYN_EXP, MSA, DP_PIXEL_FORMAT, and HUBP/CNVC!
		mock.injectFrameStall = true;
		const auto rFail = rdna4modeset::applyMode(mock.makeHw(), out, d, t4k60, kDispMax, kDppMax,
		                                           true, true, false, /*sinkMaxBpc=*/10u, /*capBpc=*/10u,
		                                           /*planeDepth=*/1);
		assert(rFail.status == rdna4modeset::kRateMismatch && rFail.rolledBack);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0PixelFormat + db] & 0x700u) == (1u << 8));
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb] == 0x0000c900u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + fb] == 0x00000011u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb] & 0x7fu) == 8u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb] & 0x17fu) == 8u);
		assert(mock.deniedWrites == 0u);
	}

	// 5. Atomic depth-only programPlaneFormat on OTG0 and non-zero OTG2 (all writes inside allow ranges),
	//    verifying UPDATE_LOCK_STATUS polling and fail-closed timeout without mutating HUBP/CNVC.
	{
		for (uint32_t pipe : { 0u, 2u }) {
			MockDcn mock;
			mock.otg = pipe;
			mock.initLiveMiMonitor4k60();
			const uint32_t pOb = pipe * rdna4modeset::kSeg2OtgStride;
			const uint32_t pHb = pipe * rdna4modeset::kSeg2HubpStride;
			const uint32_t pCb = pipe * rdna4modeset::kSeg2CnvcStride;

			// Delayed UPDATE_LOCK_STATUS (3 polls) must be waited on before programming format.
			// Also seed stale ABGR HUBPRET crossbar, CNVC_BYPASS=1, GOP FMT=0, and CM_BYPASS=1
			// to prove atomic ARGB/CNVC/FMT/DYN_EXP/CM identity programming under OTG lock.
			const uint32_t pFb = pipe * rdna4modeset::kSeg2FmtStride;
			mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + pHb] = 0x00b40032u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + pCb] = 0x00000001u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + pFb] = 0x00000000u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + pFb] = 0x00000000u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmControl + pCb] = 0x00000001u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmPostCscCntl + pCb] = 0x00000003u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmHdrMultCoef + pCb] = 0x00000000u;
			mock.otgLockDelayPolls = 3u;
			mock.otgLockPollsSeen = 0u;
			assert(rdna4modeset::fmtDynamicExpControl(8u) == 0x00000011u);
			assert(rdna4modeset::fmtDynamicExpControl(10u) == 0x00000001u);
			assert(rdna4modeset::fmtDynamicExpControl(12u) == 0x00000001u);
			assert(rdna4modeset::fmtDynamicExpControl(10u, /*isDvi=*/true) == 0x00000000u);
			assert(rdna4modeset::fmtDynamicExpControl(6u) == 0x00000000u);
			assert(rdna4modeset::programPlaneFormat(mock.makeHw(), pipe, 1, /*fmtLinkBpc=*/10u));
			assert(mock.otgLockPollsSeen == 4u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + pHb] == 0x00e40032u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + pHb] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + pCb] & 0x17fu) == 10u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + pCb] == 0x24000100u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + pCb] == 0xffaa5500u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + pFb] == 0x0000d100u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + pFb] == 0x00000001u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmControl + pCb] & 1u) == 0u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmPostCscCntl + pCb] == 0u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmHdrMultCoef + pCb] & 0x0003ffffu) == 0x0001f000u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0MasterLock + pOb] == 0u);

			// Once CM_BYPASS == 0, subsequent programPlaneFormat preserves active CM_POST_CSC_CONTROL!
			mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmPostCscCntl + pCb] = 0x00000002u;
			assert(rdna4modeset::programPlaneFormat(mock.makeHw(), pipe, 1, /*fmtLinkBpc=*/8u, /*fmtIsDvi=*/false));
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2DppCmPostCscCntl + pCb] == 0x00000002u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + pFb] == 0x0000c900u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0DynExpCntl + pFb] == 0x00000011u);

			// Stuck UPDATE_LOCK_STATUS fails closed, unlocks OTG, and leaves HUBP/CNVC untouched.
			mock.otgLockDelayPolls = 0u;
			mock.otgLockStuck = true;
			assert(!rdna4modeset::programPlaneFormat(mock.makeHw(), pipe, 0));
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0MasterLock + pOb] == 0u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + pHb] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + pCb] & 0x17fu) == 10u);

			mock.otgLockStuck = false;
			assert(rdna4modeset::programPlaneFormat(mock.makeHw(), pipe, 0));
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + pHb] & 0x7fu) == 8u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + pCb] & 0x17fu) == 8u);
			assert(!rdna4modeset::programPlaneFormat(mock.makeHw(), pipe, 2));
			assert(mock.deniedWrites == 0u);
		}

		// Cross-mapped single pipe (OTG2 fed by HUBP1): programPlaneFormat(otg=2) must update
		// HUBP1/CNVC1 under OTG2's master lock and leave HUBP2/CNVC2 untouched.
		{
			MockDcn mock;
			mock.otg = 2u;
			mock.initLiveMiMonitor4k60();
			const uint32_t hb1 = 1u * rdna4modeset::kSeg2HubpStride;
			const uint32_t cb1 = 1u * rdna4modeset::kSeg2CnvcStride;
			const uint32_t hb2 = 2u * rdna4modeset::kSeg2HubpStride;
			const uint32_t cb2 = 2u * rdna4modeset::kSeg2CnvcStride;
			mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb1] = 0x00000032u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb1] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb1] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb1] = 0u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + 2u * rdna4modeset::kSeg2OdmStride] = 0xFFF10000u;

			assert(rdna4modeset::programPlaneFormat(mock.makeHw(), 2u, 1));
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb1] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb1] & 0x17fu) == 10u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb1] == 0xffaa5500u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb2] & 0x7fu) == 8u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb2] & 0x17fu) == 8u);
			assert(mock.deniedWrites == 0u);
		}

		// 2:1 ODM combine (OTG0 fed by HUBP0 + HUBP1): programPlaneFormat(otg=0) must update
		// BOTH primary and partner HUBP/CNVC atomically, and roll back HUBP0 if HUBP1 fails.
		{
			MockDcn mock;
			mock.otg = 0u;
			mock.initLiveMiMonitor4k60();
			const uint32_t hb0 = 0u;
			const uint32_t cb0 = 0u;
			const uint32_t hb1 = 1u * rdna4modeset::kSeg2HubpStride;
			const uint32_t cb1 = 1u * rdna4modeset::kSeg2CnvcStride;
			mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb1] = 0x00000032u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb1] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb1] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb1] = 0u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel] = 1u | (0u << 16u) | (1u << 20u);

			assert(rdna4modeset::programPlaneFormat(mock.makeHw(), 0u, 1));
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb0] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb1] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb0] & 0x17fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb1] & 0x17fu) == 10u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb1] == 0xffaa5500u);

			// Partner HUBPRET_CONTROL unreadable (0xffffffff) -> fails and rolls back HUBP0 (including HUBPRET crossbar).
			mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb0] = 0x00b40032u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb1] = 0xffffffffu;
			assert(!rdna4modeset::programPlaneFormat(mock.makeHw(), 0u, 0));
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb0] == 0x00b40032u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb0] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb0] & 0x17fu) == 10u);
			assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0MasterLock] == 0u);

			// Explicitly unmapped OPTC_DATA_SOURCE_SELECT (0xFFFF0000) fails closed.
			mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel] = 0xFFFF0000u;
			assert(!rdna4modeset::programPlaneFormat(mock.makeHw(), 0u, 0));
			assert(mock.deniedWrites == 0u);
		}

		// Secondary 2:1 ODM combine (OTG2 fed by HUBP2 + HUBP3, with partner OTG3 disabled):
		// a single programPlaneFormat(hw, 2, depth) updates BOTH HUBP2/CNVC2 and HUBP3/CNVC3
		// under OTG2_MASTER_UPDATE_LOCK without touching disabled OTG3, whereas calling
		// programPlaneFormat(hw, 3, depth) on disabled OTG3 fails with lock timeout.
		{
			MockDcn mock;
			mock.otg = 2u;
			mock.initLiveMiMonitor4k60();
			mock.otgLockDisabledMask = (1u << 3u);
			const uint32_t hb2 = 2u * rdna4modeset::kSeg2HubpStride;
			const uint32_t cb2 = 2u * rdna4modeset::kSeg2CnvcStride;
			const uint32_t hb3 = 3u * rdna4modeset::kSeg2HubpStride;
			const uint32_t cb3 = 3u * rdna4modeset::kSeg2CnvcStride;
			mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb2] = 0x00000032u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb2] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb2] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb2] = 0u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb3] = 0x00000032u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb3] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb3] = 8u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb3] = 0u;
			mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + 2u * rdna4modeset::kSeg2OdmStride] = 0xff320001u;

			assert(rdna4modeset::programPlaneFormat(mock.makeHw(), 2u, 1));
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb2] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb3] & 0x7fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb2] & 0x17fu) == 10u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb3] & 0x17fu) == 10u);
			assert(mock.otgLockWrites[2] >= 2u && mock.otgLockWrites[3] == 0u);

			assert(rdna4modeset::programPlaneFormat(mock.makeHw(), 2u, 0));
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb2] & 0x7fu) == 8u);
			assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb3] & 0x7fu) == 8u);
			assert(mock.otgLockWrites[3] == 0u);

			// Passing partnerPipe (3) as OTG index fails on disabled OTG3.
			assert(!rdna4modeset::programPlaneFormat(mock.makeHw(), 3u, 1));
			assert(mock.otgLockWrites[3] >= 2u);
			assert(mock.deniedWrites == 0u);
		}
	}
}

void testMultiBppDscAndHdr10Signaling() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;
	const auto out = makeOut();
	const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;

	// 1. Multi-bpp DSC planner steps through {15, 12, 10, 8} bpp as link capacity tightens.
	{
		auto dHbr2 = makeMiMonitorDpcd(0x14u);
		dHbr2.maxLinkRate = 0x14u; // 4-lane HBR2: 17.28 Gbps raw, ~16.43 Gbps after FEC+2% margin
		const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
		const auto t144 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 144u, 352000u, 1420000000ULL);
		const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const auto p120 = rdna4modeset::planMode(t120, dHbr2, kDispMax, kDppMax, true, true, 10u, 10u);
		const auto p144 = rdna4modeset::planMode(t144, dHbr2, kDispMax, kDppMax, true, true, 10u, 10u);
		const auto p160 = rdna4modeset::planMode(t160, dHbr2, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(p120.useDsc && p120.bpc == 10u && p120.dscBppX16 == 15u * 16u);
		assert(p144.useDsc && p144.bpc == 10u && p144.dscBppX16 == 12u * 16u);
		assert(p160.useDsc && p160.bpc == 10u && p160.dscBppX16 == 10u * 16u);

		// 2-lane HBR3 (~12.32 Gbps usable) at 4K@144Hz (~1278 MHz) steps down to 8 bpp!
		auto d2Lane = makeMiMonitorDpcd(0x1eu);
		d2Lane.maxLaneCount = 2u;
		d2Lane.curLaneCountSet = 2u;
		const auto p8 = rdna4modeset::planMode(t144, d2Lane, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(p8.useDsc && p8.bpc == 10u && p8.dscBppX16 == 8u * 16u);
	}

	// 2. HDR10 enter/exit with DPCD 0x2210 bit 3 = 1 vs 0, preserving PPS slots 11..14, and rollback restore.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		auto d = makeMiMonitorDpcd(0x14u);
		d.dprxFeature = 0x08u; // VSC SDP colorimetry supported
		const auto hw = mock.makeHw();
		const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const auto r160 = rdna4modeset::applyMode(hw, out, d, t160, kDispMax, kDppMax, true, true, false, 10u, 10u, 1);
		assert(r160.status == rdna4modeset::kOk && r160.bpcUsed == 10u && r160.dscBppX16 == 15u * 16u);
		uint8_t ppsBefore[128] {};
		memcpy(ppsBefore, mock.vpgPps, sizeof(ppsBefore));
		const uint32_t ppsWritesBefore = mock.vpgSlotWrites[11] + mock.vpgSlotWrites[12] +
		                                 mock.vpgSlotWrites[13] + mock.vpgSlotWrites[14];

		bool usedVsc = false;
		const auto meta = rdna4modeset::defaultBt2020HdrMeta();
		assert(rdna4modeset::enterHdr10Signaling(hw, out, d, 10u, meta, &usedVsc));
		assert(usedVsc);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] &
		        (rdna4modeset::kDpSecStreamEnable | rdna4modeset::kDpSecGsp3Enable | rdna4modeset::kDpSecGsp0Enable)) ==
		       (rdna4modeset::kDpSecStreamEnable | rdna4modeset::kDpSecGsp3Enable | rdna4modeset::kDpSecGsp0Enable));
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] & rdna4modeset::kDpMsaMiscVscColorimetry) != 0u);
		assert(mock.vpgSlots[0][1] == 0x07u && mock.vpgSlots[0][20] == 0x06u && mock.vpgSlots[0][21] == 0x02u);
		assert(mock.vpgSlots[3][1] == 0x87u && mock.vpgSlots[3][6] == 0x02u); // PQ EOTF=2
		assert(memcmp(ppsBefore, mock.vpgPps, sizeof(ppsBefore)) == 0);
		assert(mock.vpgSlotWrites[11] + mock.vpgSlotWrites[12] + mock.vpgSlotWrites[13] + mock.vpgSlotWrites[14] ==
		       ppsWritesBefore);

		// Snapshot rollback during a failed 8-bpc mode switch restores exact DP_SEC_CNTL and DP_MSA_MISC.
		const uint32_t secBefore = mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db];
		const uint32_t miscBefore = mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db];
		mock.injectFrameStall = true;
		const auto t60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
		const auto rFail = rdna4modeset::applyMode(hw, out, d, t60, kDispMax, kDppMax, true, true, false, 8u, 8u, 0);
		assert(rFail.status == rdna4modeset::kRateMismatch && rFail.rolledBack);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] == secBefore);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] == miscBefore);
		mock.injectFrameStall = false;

		// Exit HDR10 sends EOTF=0, clears GSP3/GSP0/MISC1 bit6, preserves STREAM_ENABLE + PPS slots.
		assert(rdna4modeset::exitHdr10Signaling(hw, out, 1000u));
		assert(mock.vpgSlots[3][6] == 0x00u); // EOTF=0
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] &
		        (rdna4modeset::kDpSecGsp3Enable | rdna4modeset::kDpSecGsp0Enable)) == 0u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] & rdna4modeset::kDpSecStreamEnable) != 0u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] & rdna4modeset::kDpMsaMiscVscColorimetry) == 0u);
		assert(memcmp(ppsBefore, mock.vpgPps, sizeof(ppsBefore)) == 0);
		assert(mock.deniedWrites == 0u);

		// Without DPCD 0x2210 bit 3: uploads HDR slot 3 only, omits VSC slot 0 and MISC1 bit 6.
		d.dprxFeature = 0x00u;
		const uint32_t slot0Before = mock.vpgSlotWrites[0];
		assert(rdna4modeset::enterHdr10Signaling(hw, out, d, 10u, meta, &usedVsc));
		assert(!usedVsc);
		assert(mock.vpgSlotWrites[0] == slot0Before);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] & rdna4modeset::kDpSecGsp0Enable) == 0u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SecCntl + db] & rdna4modeset::kDpSecGsp3Enable) != 0u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaMisc + db] & rdna4modeset::kDpMsaMiscVscColorimetry) == 0u);
		assert(mock.deniedWrites == 0u);
	}
}

void initUefiGop2kScaledState(MockDcn &mock, uint32_t otg) {
	mock.otg = otg;
	mock.initLiveMiMonitor4k60();
	const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
	const uint32_t hb = otg * rdna4modeset::kSeg2HubpStride;
	const uint32_t dp = otg * rdna4modeset::kSeg2DppStride;
	const uint32_t dpg = otg * rdna4modeset::kSeg2DpgStride;
	const uint32_t db = mock.dig * rdna4modeset::kSeg2DigStride;

	// Simulated dual-monitor UEFI GOP 2560x1440@60 boot with active DSCL scaling.
	mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase + otg * 4u] = 241500000u;
	mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Modulo + otg * 4u] = 720000000u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal + ob] = 2720u - 1u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HBlankSE + ob] = (80u << 16) | 2640u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotal + ob] = 1481u - 1u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VBlankSE + ob] = (38u << 16) | 1478u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0MsaParam4 + db] = (2560u << 16) | 1440u;

	mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions + dpg] = (2560u << 16) | 1440u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb] = 2560u - 1u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpStart + hb] = 0u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb] = (1440u << 16) | 2560u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SecVpDim + hb] = (720u << 16) | 1280u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0ReqSizeCfg + hb] = 0x00100100u;

	// Active UEFI GOP scaler state that must be reset to 1:1 bypass on modeset.
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Autocal + dp] = 0x00000001u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Control + dp] = 0x00000003u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0SclMode + dp] = 0x00000002u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0EasfHMode + dp] = 0x00000001u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0EasfVMode + dp] = 0x00000001u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0HRatio + dp] = 0x00800000u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0VRatio + dp] = 0x00800000u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutStart + dp] = (16u << 16) | 32u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dp] = (1440u << 16) | 2560u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0MpcSize + dp] = (1440u << 16) | 2560u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0LbMemoryCtrl + dp] = 0x00000501u;
}

__attribute__((noinline)) void testPhysicalResolutionSwitch2kTo4k160AndDownsize() {
	MockDcn mock;
	initUefiGop2kScaledState(mock, 0u);
	const auto hw = mock.makeHw();
	const auto out = makeOut();
	auto dpcd = makeMiMonitorDpcd(0x14u);

	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	rdna4dml::PipeHubpRegs dmlHubp {};
	dmlHubp.valid = true;
	dmlHubp.chunkSize = 3u;
	dmlHubp.minChunkSize = 1u;
	dmlHubp.dpteGroupSize = 2u;
	dmlHubp.mpteGroupSize = 1u;
	dmlHubp.swathHeight = 0u;
	dmlHubp.pteRowHeightLinear = 2u;
	dmlHubp.refcycHBlankEnd = 0x0050u;
	dmlHubp.dlgVBlankEnd = 0x0042u;
	dmlHubp.minDstYNextStart = 0x0900u;
	dmlHubp.refcycPerHTotal = 0x0180u;
	dmlHubp.refcycXAfterScaler = 0x0010u;
	dmlHubp.dstYAfterScaler = 0x0024u;
	dmlHubp.refFreqToPixFreq = 0x00004000u;
	dmlHubp.dstYPrefetch = 0x0100u;
	dmlHubp.vratioPrefetch = 0x00080000u;
	dmlHubp.dstYPerVmVblank = 0x0010u;
	dmlHubp.dstYPerRowVblank = 0x0014u;
	dmlHubp.refcycPerPteGroupVblankL = 0x0014u;
	dmlHubp.refcycPerMetaChunkVblankL = 0x0022u;
	dmlHubp.dstYPerVmFlip = 0x0012u;
	dmlHubp.dstYPerRowFlip = 0x0016u;
	dmlHubp.refcycPerPteGroupFlipL = 0x0016u;
	dmlHubp.refcycPerMetaChunkFlipL = 0x0018u;
	dmlHubp.dstYPerPteRowNomL = 0x0004u;
	dmlHubp.refcycPerPteGroupNomL = 0x001au;
	dmlHubp.dstYPerMetaRowNomL = 0x0006u;
	dmlHubp.refcycPerMetaChunkNomL = 0x0024u;
	dmlHubp.refcycPerLineDeliveryPreL = 0x01a0u;
	dmlHubp.refcycPerLineDeliveryL = 0x01b0u;
	dmlHubp.dstYDeltaDrqLimit = 0x7fffu;
	dmlHubp.minTtuVblank = 0x0100u;
	dmlHubp.qosLevelFlip = 3u;

	rdna4det::HubpTtuTiming dmlTtu { 180u, 320u, 1100u, 6u, true, 900u };
	rdna4dml::GlobalSync gs { 42u, 12u, 18u, 22u, 0u };

	rdna4modeset::ModeGeometry geom {};
	geom.enableResize = true;
	geom.pitchPixels = 3840u;
	geom.dchubRefClkKhz = 50000u;
	geom.compbufSegs = 5u;
	geom.detSegsPrimary = 16u;
	geom.hubpRegsPrimary = &dmlHubp;
	geom.ttuPrimary = &dmlTtu;
	geom.globalSync = &gs;

	const auto r4k = rdna4modeset::applyMode(
		hw, out, dpcd, t4k160, 1900000u, 1800000u, true, true, false, 8u, 8u, -1, &geom);
	assert(r4k.status == rdna4modeset::kOk && !r4k.rolledBack && !r4k.odmCombined);
	assert(r4k.tierUsed == rdna4modeset::LinkTier::Hbr3_Dsc12);
	assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
	assert(mock.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs);

	// Verify DPG unblanked and updated to 3840x2160.
	assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Control] & 1u) == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions] == ((3840u << 16) | 2160u));

	// Verify HUBP pitch, primary/secondary viewports, REQ_SIZE_CONFIG, DML2.1 DLG/TTU, and GlobalSync.
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch] == 3839u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpStart] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim] == ((2160u << 16) | 3840u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SecVpStart] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SecVpDim] == 0u);
	const uint32_t wantReqCfg =
		(dmlHubp.swathHeight & 0x7u) | ((dmlHubp.pteRowHeightLinear & 0x7u) << 4) |
		((dmlHubp.chunkSize & 0x7u) << 8) | ((dmlHubp.minChunkSize & 0x3u) << 11) |
		((dmlHubp.dpteGroupSize & 0x7u) << 20) | ((dmlHubp.mpteGroupSize & 0x7u) << 24);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0ReqSizeCfg] == wantReqCfg);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0TtuQosWm] == (180u | (320u << 16)));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfTtu1] == 900u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VStartup] == 42u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0VReady] == 22u);
	assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl] & 0x1fu) == 16u);
	assert((mock.regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] & 0x1fu) == 5u);

	// Verify DSCL reset to 1:1 bypass/unity clearing all UEFI GOP scaling state.
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Autocal] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Control] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0SclMode] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0EasfHMode] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0EasfVMode] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0HRatio] == rdna4modeset::kDsclUnityRatio);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0HRatioC] == rdna4modeset::kDsclUnityRatio);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0VRatio] == rdna4modeset::kDsclUnityRatio);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0VRatioC] == rdna4modeset::kDsclUnityRatio);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutStart] == 0u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize] == ((2160u << 16) | 3840u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0MpcSize] == ((2160u << 16) | 3840u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0LbMemoryCtrl] == rdna4modeset::kDsclLbMemoryCtrlDefault);

	// Downsize 3840x2160@160Hz -> 2560x1440@60Hz using conservative floor fallback (no DML2.1 structs).
	dpcd.curLinkBwSet = mock.dpcd[0x0100u];
	const auto t2k60 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
	rdna4modeset::ModeGeometry geom2k {};
	geom2k.enableResize = true;
	geom2k.pitchPixels = 2560u;
	const auto r2k = rdna4modeset::applyMode(
		hw, out, dpcd, t2k60, 1900000u, 1800000u, true, true, false, 8u, 8u, -1, &geom2k);
	assert(r2k.status == rdna4modeset::kOk && !r2k.rolledBack && !r2k.odmCombined);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions] == ((2560u << 16) | 1440u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch] == 2559u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim] == ((1440u << 16) | 2560u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0ReqSizeCfg] == wantReqCfg); // preserves valid non-zero config
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize] == ((1440u << 16) | 2560u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0MpcSize] == ((1440u << 16) | 2560u));
	// Also verify zero REQ_SIZE_CONFIG receives conservative floor when DML2.1 is absent.
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0ReqSizeCfg] = 0u;
	const auto r2kFloor = rdna4modeset::applyMode(
		hw, out, dpcd, t2k60, 1900000u, 1800000u, true, true, false, 8u, 8u, -1, &geom2k);
	assert(r2kFloor.status == rdna4modeset::kOk);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0ReqSizeCfg] == rdna4modeset::kConservativeReqSizeCfg);
	assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
}

__attribute__((noinline)) void testOdmCombineSwitchTeardownAndNonOtg0() {
	// Verify non-contiguous DCN 4.01 DSCCLK3_DTO_PARAM mapping (0x0045, never 0x006f OTG_PIXEL_RATE_DIV).
	static_assert(rdna4modeset::seg1DscClkDtoParam(0u) == 0x006cu, "DSCCLK0_DTO_PARAM");
	static_assert(rdna4modeset::seg1DscClkDtoParam(1u) == 0x006du, "DSCCLK1_DTO_PARAM");
	static_assert(rdna4modeset::seg1DscClkDtoParam(2u) == 0x006eu, "DSCCLK2_DTO_PARAM");
	static_assert(rdna4modeset::seg1DscClkDtoParam(3u) == 0x0045u, "DSCCLK3_DTO_PARAM");
	static_assert(rdna4modeset::seg1DscClkDtoParam(3u) != rdna4modeset::kSeg1OtgPixRateDiv,
	              "DSCCLK3_DTO_PARAM must never alias OTG_PIXEL_RATE_DIV");
	static_assert(rdna4modeset::seg1DscClkDtoParam(4u) == 0xFFFFFFFFu, "invalid DSC instance fails closed");

	// Case A: pixClk > maxSinglePipeDppClk triggers 2:1 ODM combine on non-OTG0 (OTG2 + partner 3).
	{
		MockDcn mock;
		initUefiGop2kScaledState(mock, 2u);
		// Seed OTG0 DPDTO0_INT = 1 (bits [4:1]) to verify DSC3 enable/disable never clobbers OTG_PIXEL_RATE_DIV.
		mock.regs[kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv] = (1u << 1u);
		const auto hw = mock.makeHw();
		auto out = makeOut();
		out.otg = 2u;
		auto dpcd = makeMiMonitorDpcd(0x14u);

		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		constexpr uint32_t kDispMax = 1600000u;
		constexpr uint32_t kDppMax  = 1150000u; // < 1400 MHz -> requires 2:1 ODM combine!

		const auto pNoOdm = rdna4modeset::planMode(t4k160, dpcd, kDispMax, kDppMax, true, true, 8u, 8u, false);
		assert(pNoOdm.tier == rdna4modeset::LinkTier::Unsupported);
		const auto pOdm = rdna4modeset::planMode(t4k160, dpcd, kDispMax, kDppMax, true, true, 8u, 8u, true);
		assert(pOdm.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && pOdm.useOdmCombine);
		assert(pOdm.needDppClkKhz <= kDppMax);

		rdna4modeset::ModeGeometry geom {};
		geom.enableResize = true;
		geom.allowOdmCombine = true;
		geom.pitchPixels = 3840u;
		geom.partnerPipe = 3u;
		geom.compbufSegs = 5u;

		const auto rOdm = rdna4modeset::applyMode(
			hw, out, dpcd, t4k160, kDispMax, kDppMax, true, true, false, 8u, 8u, -1, &geom);
		assert(rOdm.status == rdna4modeset::kOk && !rOdm.rolledBack);
		assert(rOdm.odmCombined && rOdm.partnerPipe == 3u);
		assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
		assert(mock.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs);

		const uint32_t hb0 = 2u * rdna4modeset::kSeg2HubpStride;
		const uint32_t hb1 = 3u * rdna4modeset::kSeg2HubpStride;
		const uint32_t dp0 = 2u * rdna4modeset::kSeg2DppStride;
		const uint32_t dp1 = 3u * rdna4modeset::kSeg2DppStride;
		const uint32_t odmB = 2u * rdna4modeset::kSeg2OdmStride;
		const uint32_t ob = 2u * rdna4modeset::kSeg2OtgStride;

		// Primary pipe 2 = left half [0..1920), partner pipe 3 = right half [1920..3840).
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpStart + hb0] == 0u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb0] == ((2160u << 16) | 1920u));
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpStart + hb1] == 1920u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb1] == ((2160u << 16) | 1920u));
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb0] == 3839u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb1] == 3839u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PriAddrLo + hb1] ==
		       mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PriAddrLo + hb0]);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dp0] == ((2160u << 16) | 1920u));
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dp1] == ((2160u << 16) | 1920u));

		// Dual DSCC engines (DSC2 + DSC3) enabled with per-engine PIC_WIDTH = 1920, OPTC 2:1 combine + 21-seg DET split.
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2DscTop0Ctrl + 2u * rdna4modeset::kSeg2DscStride] & 1u) == 1u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2DscTop0Ctrl + 3u * rdna4modeset::kSeg2DscStride] & 1u) == 1u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Pps0 + 2u * rdna4modeset::kSeg2DscStride + 2u] & 0xFFFFu) == 1920u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dscc0Pps0 + 3u * rdna4modeset::kSeg2DscStride + 2u] & 0xFFFFu) == 1920u);
		assert(mock.regs[kSeg1 + rdna4modeset::seg1DscClkDtoParam(2u)] == ((1u << 16u) | 1u));
		assert(mock.regs[kSeg1 + rdna4modeset::kSeg1DscClk3DtoParam] == ((1u << 16u) | 1u));
		// Sibling OTG0 DPDTO0_INT=1 in OTG_PIXEL_RATE_DIV (0x006f) must remain intact (never clobbered by DSC3).
		assert(((mock.regs[kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv] >> 1u) & 0xFu) == 1u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] & 3u) == rdna4modeset::kOptcNumSeg2);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2OptcMemCfg + odmB] == 0x50u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTimingCntl + ob] & 3u) == 1u);
		assert(mock.regs[kSeg3 + rdna4modeset::kSeg3Mpcc0OppId + 3u * rdna4modeset::kSeg3MpccStride] == 3u);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 2u] & 0x1fu) == 8u);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 3u] & 0x1fu) == 8u);

		// Teardown back from 2:1 ODM -> 1-pipe 2560x1440@60Hz detaches partner cleanly.
		dpcd.curLinkBwSet = mock.dpcd[0x0100u];
		const auto t2k60 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
		rdna4modeset::ModeGeometry geom1p {};
		geom1p.enableResize = true;
		geom1p.allowOdmCombine = true;
		geom1p.pitchPixels = 2560u;
		geom1p.compbufSegs = 5u;

		const auto rDrop = rdna4modeset::applyMode(
			hw, out, dpcd, t2k60, kDispMax, kDppMax, true, true, false, 8u, 8u, -1, &geom1p);
		assert(rDrop.status == rdna4modeset::kOk && !rDrop.odmCombined && !rDrop.rolledBack);
		assert(mock.regs[kSeg1 + rdna4modeset::kSeg1DscClk3DtoParam] == 0u);
		assert(((mock.regs[kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv] >> 1u) & 0xFu) == 1u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb0] == ((1440u << 16) | 2560u));
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + dp0] == ((1440u << 16) | 2560u));
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + odmB] & 3u) == rdna4modeset::kOptcNumSeg1);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTimingCntl + ob] & 3u) == 0u);
		assert(mock.regs[kSeg3 + rdna4modeset::kSeg3Mpcc0OppId + 3u * rdna4modeset::kSeg3MpccStride] ==
		       rdna4modeset::kMpccSrcNone);
		assert((mock.regs[kSeg1 + rdna4modeset::kSeg1DppClkCtrl] & (1u << (3u * 8u))) == 0u);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 3u] & 0x1fu) == 0u);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 2u] & 0x1fu) == 16u);
		assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
	}

	// Case B: dscSlices > 4 (8-slice DSC-only sink) triggers 2:1 ODM + dual DSCC (4 slices each),
	// and applyOdmHook executes strictly OUTSIDE OTG_MASTER_UPDATE_LOCK.
	{
		MockDcn mock;
		initUefiGop2kScaledState(mock, 0u);
		const auto hw = mock.makeHw();
		const auto out = makeOut();
		auto dpcd = makeMiMonitorDpcd(0x14u);
		dpcd.dscSliceCap1 = 0x20u; // bit 5 = 8 slices ONLY (1/2/4 unsupported)

		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const auto pNoOdm = rdna4modeset::planMode(t4k160, dpcd, 1900000u, 1800000u, true, true, 8u, 8u, false);
		assert(pNoOdm.tier == rdna4modeset::LinkTier::Unsupported);
		const auto p8 = rdna4modeset::planMode(t4k160, dpcd, 1900000u, 1800000u, true, true, 8u, 8u, true);
		assert(p8.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && p8.useOdmCombine && p8.dscSlicesH == 8u);

		struct HookState {
			MockDcn *mock { nullptr };
			uint32_t calls { 0u };
			bool sawUnlocked { false };
			bool sawEnable { false };
			uint32_t slicesSeen { 0u };
		} hs { &mock };

		rdna4modeset::ModeGeometry geom {};
		geom.enableResize = true;
		geom.allowOdmCombine = true;
		geom.pitchPixels = 3840u;
		geom.applyOdmCookie = &hs;
		geom.applyOdmHook = [](void *c, uint32_t otg, uint32_t, uint32_t,
		                       bool en, uint32_t, uint32_t, bool,
		                       uint32_t slicesTotal, uint32_t) -> bool {
			auto *s = static_cast<HookState *>(c);
			++s->calls;
			const uint32_t lockReg = s->mock->regs[kSeg2 + rdna4modeset::kSeg2Otg0MasterLock +
			                                       otg * rdna4modeset::kSeg2OtgStride];
			s->sawUnlocked = ((lockReg & 1u) == 0u);
			s->sawEnable = en;
			s->slicesSeen = slicesTotal;
			return true;
		};

		const auto r8 = rdna4modeset::applyMode(
			hw, out, dpcd, t4k160, 1900000u, 1800000u, true, true, false, 8u, 8u, -1, &geom);
		assert(r8.status == rdna4modeset::kOk && r8.odmCombined);
		assert(hs.calls == 1u && hs.sawUnlocked && hs.sawEnable && hs.slicesSeen == 8u);
		assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
	}
}

__attribute__((noinline)) void testResizeAndOdmRollbackOnFailure() {
	for (int mode = 0; mode < 2; ++mode) {
		MockDcn mock;
		initUefiGop2kScaledState(mock, 0u);
		const auto hw = mock.makeHw();
		const auto out = makeOut();
		const auto dpcd = makeMiMonitorDpcd(0x14u);

		const uint32_t dpgDimBefore   = mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions];
		const uint32_t pitchBefore    = mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch];
		const uint32_t vpDimBefore    = mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim];
		const uint32_t autocalBefore  = mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Autocal];
		const uint32_t dsclCtrlBefore = mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Control];
		const uint32_t recoutBefore   = mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize];
		const uint32_t det0Before     = mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl];
		const uint32_t compBefore     = mock.regs[kSeg2 + rdna4det::kSeg2CompbufCtrl];
		const uint32_t optcSrcBefore  = mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel];
		const uint32_t hDivBefore     = mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTimingCntl];

		if (mode == 0) mock.injectUnderflow = true;
		else mock.injectFrameStall = true;

		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		rdna4modeset::ModeGeometry geom {};
		geom.enableResize = true;
		geom.allowOdmCombine = true;
		geom.pitchPixels = 3840u;

		const auto rFail = rdna4modeset::applyMode(
			hw, out, dpcd, t4k160, 1600000u, 1150000u, true, true, false, 8u, 8u, -1, &geom);
		assert(rFail.status != rdna4modeset::kOk && rFail.rolledBack);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions] == dpgDimBefore);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Control] & 1u) == 0u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch] == pitchBefore);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim] == vpDimBefore);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Autocal] == autocalBefore);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0Control] == dsclCtrlBefore);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize] == recoutBefore);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl] & 0x1fu) == (det0Before & 0x1fu));
		assert((mock.regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] & 0x1fu) == (compBefore & 0x1fu));
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel] == optcSrcBefore);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0HTimingCntl] == hDivBefore);
		assert((mock.regs[kSeg1 + rdna4modeset::kSeg1DppClkCtrl] & (1u << 8u)) == 0u);
		assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
	}
}

enum class ResizeFault { None, DetTimeout, HubpCommit };

__attribute__((noinline)) void testDscDownsizeWithLiveDetUpdates(bool odm, ResizeFault fault) {
	using namespace rdna4modeset;
	MockDcn mock;
	initUefiGop2kScaledState(mock, odm ? 2u : 0u);
	const auto hw = mock.makeHw();
	auto out = makeOut();
	out.otg = mock.otg;
	auto dpcd = makeMiMonitorDpcd(0x14u);
	const auto high = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const uint32_t maxDpp = odm ? 1150000u : 1800000u;
	ModeGeometry geom {};
	geom.enableResize = true;
	geom.allowOdmCombine = true;
	geom.partnerPipe = 3u;
	geom.pitchPixels = 3840u;
	geom.compbufSegs = 3u;
	geom.detSegsPrimary = 9u;
	geom.detSegsPartner = odm ? 9u : 0u;
	const auto before = applyMode(hw, out, dpcd, high, 1900000u, maxDpp, true, true, false, 10u, 10u, 0, &geom);
	assert(before.status == kOk && before.odmCombined == odm && mock.dpcd[0x0160u] == 1u);
	const uint32_t db = out.dig * kSeg2DigStride;
	const uint32_t hb = out.otg * kSeg2HubpStride;
	const uint32_t ob = out.otg * kSeg2OdmStride;
	const uint32_t dpg = out.otg * kSeg2DpgStride;
	const uint32_t priorClock = mock.lastDppClkKhz;
	const uint32_t priorOptc = mock.regs[kSeg2 + kSeg2OptcDataSrcSel + ob];
	const uint32_t priorDsc = mock.regs[kSeg2 + kSeg2Dscrm0Forward + out.otg];
	const uint32_t priorPpsWidth = mock.regs[kSeg2 + kSeg2Dscc0Pps0 + out.otg * kSeg2DscStride + 2u];
	const uint32_t runningDsc = mock.regs[kSeg2 + kSeg2Dp0Gsp11Cntl + db];
	dpcd.curLinkBwSet = mock.dpcd[0x0100u];
	dpcd.curDscEnable = mock.dpcd[0x0160u];
	const auto low = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
	geom.pitchPixels = 2560u;
	geom.compbufSegs = 1u;
	geom.detSegsPrimary = 20u;
	geom.detSegsPartner = 0u;
	mock.detLatchesOnVupdate = true;
	mock.holdDetCurrent = fault == ResizeFault::DetTimeout;
	if (fault == ResizeFault::HubpCommit) mock.rejectNextWrite = kSeg2 + kSeg2HubpReq0SurfPitch + hb;
	const auto result = applyMode(hw, out, dpcd, low, 1900000u, maxDpp, true, true, false, 10u, 10u, 0, &geom);
	if (fault == ResizeFault::None) {
		assert(result.status == kOk && !result.odmCombined);
		assert(mock.dpcd[0x0160u] == 0u);
		assert(mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + out.otg] == 0x1414u);
		assert(mock.regs[kSeg2 + kSeg2Hubp0PriVpDim + hb] == ((1440u << 16) | 2560u));
	} else {
		assert(result.status == kResyncFailed && result.rolledBack && mock.rejectNextWrite == 0u);
		assert(result.crbStatus == (fault == ResizeFault::DetTimeout ? rdna4det::kPollTimeout : rdna4det::kOk));
		assert(mock.dpcd[0x0160u] == 1u && mock.dpcd[0x0120u] == 1u);
		assert(mock.regs[kSeg2 + kSeg2Dscrm0Forward + out.otg] == priorDsc);
		assert(mock.regs[kSeg2 + kSeg2Dscc0Pps0 + out.otg * kSeg2DscStride + 2u] == priorPpsWidth);
		assert(mock.regs[kSeg2 + kSeg2Dp0Gsp11Cntl + db] == runningDsc);
		assert(mock.regs[kSeg2 + kSeg2OptcDataSrcSel + ob] == priorOptc);
		assert(mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + out.otg] == 0x0909u);
		assert(mock.regs[kSeg2 + kSeg2Hubp0PriVpDim + hb] == ((2160u << 16) | (odm ? 1920u : 3840u)));
		assert(mock.regs[kSeg2 + kSeg2HubpReq0SurfPitch + hb] == 3839u);
		if (odm) {
			assert(mock.regs[kSeg2 + kSeg2Dscrm0Forward + 3u] == 0x31u);
			assert(mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 3u] == 0x0909u);
		}
		assert(mock.lastDppClkKhz >= priorClock);
	}
	assert((mock.regs[kSeg2 + kSeg2Dp0VidStreamCntl + db] & 0x10001u) == 0x10001u);
	assert(mock.regs[kSeg2 + kSeg2Dpg0Control + dpg] == 0u);
	assert(mock.deniedWrites == 0u && mock.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs);
}

}  // namespace

void testCrossMappedPlaneSnapshotApplyAndRollback() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;

	// 1. Cross-mapped OTG2 -> HUBP1: captureSnapshot, resizeActive applyMode (depth=1), and
	//    post-commit rollback must target HUBP1/CNVC1 and leave HUBP2/CNVC2 untouched.
	{
		MockDcn mock;
		mock.otg = 2u;
		mock.initLiveMiMonitor4k60();
		auto out = makeOut();
		out.otg = 2u;
		const auto dpcd = makeMiMonitorDpcd(0x14u);

		const uint32_t hb1 = 1u * rdna4modeset::kSeg2HubpStride;
		const uint32_t cb1 = 1u * rdna4modeset::kSeg2CnvcStride;
		const uint32_t hb2 = 2u * rdna4modeset::kSeg2HubpStride;
		const uint32_t cb2 = 2u * rdna4modeset::kSeg2CnvcStride;
		mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb1] = 0x00000032u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb1] = 8u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb1] = 8u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb1] = 0x100u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb1] = 0x11223344u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0Blank0 + hb1] = 0x00200040u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb2] = 0x08u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb2] = 0x08u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel + 2u * rdna4modeset::kSeg2OdmStride] = 0xFFF10000u;

		rdna4modeset::Snapshot snap {};
		assert(rdna4modeset::captureSnapshot(mock.makeHw(), out, dpcd, &snap));
		assert(snap.planePipeCount == 1u && snap.planeSnaps[0].pipe == 1u);
		assert(snap.planeSnaps[0].hubpSurfCfg == 8u && snap.planeSnaps[0].cnvcPixFmt == 8u);
		assert(snap.planeSnaps[0].cnvcAlpha2BitLut == 0x11223344u);
		assert(snap.hubpBlank0 == 0x00200040u);

		// Resize-active modeset with planeDepth=1 must update HUBP1/CNVC1 (not HUBP2/CNVC2).
		const auto t10 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
		rdna4modeset::ModeGeometry geom {};
		geom.pitchPixels = 2560u;
		geom.enableResize = true;
		geom.allowOdmCombine = false;
		const auto arOk = rdna4modeset::applyMode(
		    mock.makeHw(), out, dpcd, t10, kDispMax, kDppMax,
		    /*allowRetrain=*/true, /*allowDsc=*/true, /*forceRetrain=*/false,
		    /*sinkMaxBpc=*/10u, /*capBpc=*/10u, /*planeDepth=*/1, &geom);
		assert(arOk.status == rdna4modeset::kOk);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb1] & 0x7fu) == 10u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb1] & 0x17fu) == 10u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb1] == 0xffaa5500u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb2] & 0x7fu) == 8u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb2] & 0x17fu) == 8u);

		// Rollback on post-commit underflow restores HUBP1/CNVC1 back to 10-bit (pre-switch state).
		mock.injectUnderflow = true;
		const auto arFail = rdna4modeset::applyMode(
		    mock.makeHw(), out, dpcd, t10, kDispMax, kDppMax,
		    /*allowRetrain=*/true, /*allowDsc=*/true, /*forceRetrain=*/false,
		    /*sinkMaxBpc=*/10u, /*capBpc=*/10u, /*planeDepth=*/0, nullptr);
		assert(arFail.status != rdna4modeset::kOk && arFail.rolledBack);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb1] & 0x7fu) == 10u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb1] & 0x17fu) == 10u);
		assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb1] == 0xffaa5500u);
		assert(mock.deniedWrites == 0u);
	}

	// 2. 2:1 ODM combine (OTG0 -> HUBP0 + HUBP3): captureSnapshot and rollback must preserve
	//    BOTH primary and partner plane format registers atomically.
	{
		MockDcn mock;
		mock.otg = 0u;
		mock.initLiveMiMonitor4k60();
		const auto out = makeOut();
		const auto dpcd = makeMiMonitorDpcd(0x14u);

		const uint32_t hb0 = 0u;
		const uint32_t cb0 = 0u;
		const uint32_t hb3 = 3u * rdna4modeset::kSeg2HubpStride;
		const uint32_t cb3 = 3u * rdna4modeset::kSeg2CnvcStride;
		mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb3] = 0x00000032u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb0] = 10u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb0] = 10u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb0] = 0x100u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb0] = 0xffaa5500u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb3] = 10u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb3] = 10u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb3] = 0x100u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb3] = 0xffaa5500u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel] = 0xFF300001u;

		rdna4modeset::Snapshot snap {};
		assert(rdna4modeset::captureSnapshot(mock.makeHw(), out, dpcd, &snap));
		assert(snap.planePipeCount == 2u &&
		       snap.planeSnaps[0].pipe == 0u && snap.planeSnaps[1].pipe == 3u);

		const auto t8 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
		mock.injectUnderflow = true;
		const auto arFail = rdna4modeset::applyMode(
		    mock.makeHw(), out, dpcd, t8, kDispMax, kDppMax,
		    /*allowRetrain=*/true, /*allowDsc=*/true, /*forceRetrain=*/false,
		    /*sinkMaxBpc=*/10u, /*capBpc=*/10u, /*planeDepth=*/0, nullptr);
		assert(arFail.status != rdna4modeset::kOk && arFail.rolledBack);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb0] & 0x7fu) == 10u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb0] & 0x17fu) == 10u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb3] & 0x7fu) == 10u);
		assert((mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb3] & 0x17fu) == 10u);
		assert(mock.deniedWrites == 0u);
	}
}

void testDpRefClkCrystalRejectionAndDscGranularThroughput() {
	const auto out = makeOut();
	auto dpcd = makeMiMonitorDpcd(0x14u);
	// DP 1.4/2.1 DSC granular throughput delta (DPCD 0x0062[7:3]*2 MP/s added to Mode 0):
	// 0x01 (340 MP/s) + 10*2 = 360 MP/s * 4 slices = 1440 MHz -> admits 4K@160Hz (1408 MHz)!
	dpcd.dscPeakThroughput0 = 0x01u;
	dpcd.dscRcBufBlkSize = static_cast<uint8_t>((10u << 3) | 0x01u); // 4 KiB blocks + 20 MP/s delta
	const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
	const auto plan = rdna4modeset::planMode(t160, dpcd, 1900000u, 1800000u);
	assert(plan.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && plan.useDsc);

	// Pure DPREFCLK resolution helper rejects 0, 0xFFFFFFFF, and 100 MHz UEFI crystal fallback.
	assert(rdna4modeset::resolveDpDtoModuloHz(0u, 100000000u) == rdna4modeset::kDefaultDprefClkHz);
	assert(rdna4modeset::resolveDpDtoModuloHz(0u, 0u) == rdna4modeset::kDefaultDprefClkHz);
	assert(rdna4modeset::resolveDpDtoModuloHz(0u, 0xffffffffu) == rdna4modeset::kDefaultDprefClkHz);
	assert(rdna4modeset::resolveDpDtoModuloHz(720000000u, 100000000u) == 720000000u);
	assert(rdna4modeset::resolveDpDtoModuloHz(0u, 600000000u) == 600000000u);

	// Live applyMode() when UEFI left DP_DTO0_MODULO at 100 MHz crystal must NOT fail with dtoInt > 15!
	MockDcn mock;
	mock.initLiveMiMonitor4k60();
	mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Modulo + out.otg * 4u] = 100000000u; // 100 MHz crystal!
	mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase + out.otg * 4u]  = 33250000u;
	mock.regs[kSeg1 + rdna4modeset::kSeg1OtgPixRateDiv]               = (5u << (1u + out.otg * 5u));
	auto hw = mock.makeHw();
	hw.dpRefClkHz = 720000000u;
	const auto r = rdna4modeset::applyMode(hw, out, dpcd, t160, 1900000u, 1800000u);
	assert(r.status == rdna4modeset::kOk && !r.rolledBack);
	assert(mock.regs[kSeg1 + rdna4modeset::kSeg1DpDto0Modulo + out.otg * 4u] == 720000000u);
	assert(r.measuredMilliHz >= 155000u && r.measuredMilliHz <= 165000u);
	assert(mock.deniedWrites == 0u);
}

void testTenBitDscBeforeEightBitUncompAndLockBudget() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;

	// 1. Parameterized sweep: timings in (rawBw/30, rawBw/24] must select bpc>=10 + DSC
	//    rather than silently degrading to 8-bpc uncompressed when allowDsc && topBpc >= 10.
	struct BandCase {
		uint8_t rateCode;
		uint32_t width;
		uint32_t height;
		uint32_t refreshHz;
	};
	const BandCase cases[] = {
		{ 0x1eu, 3840u, 2160u, 100u }, // ~888 MHz on HBR3 (26.64 Gbps @10bpc > 25.92, 21.31 Gbps @8bpc <= 25.92)
		{ 0x1eu, 3840u, 2160u, 120u }, // ~1066 MHz on HBR3 (31.98 Gbps @10bpc > 25.92, 25.58 Gbps @8bpc <= 25.92)
		{ 0x14u, 3840u, 2160u,  75u }, // ~666 MHz on HBR2 (19.98 Gbps @10bpc > 17.28, 15.98 Gbps @8bpc <= 17.28)
	};
	for (const auto &c : cases) {
		auto dpcd = makeMiMonitorDpcd(c.rateCode);
		dpcd.maxLinkRate = c.rateCode;
		dpcd.extMaxLinkRate = c.rateCode;
		dpcd.curLinkBwSet = c.rateCode;
		const auto t = rdna4edidmodes::makeCvtRb2Timing(c.width, c.height, c.refreshHz, 352000u, 1420000000ULL);

		// 10-bpc sink + allowDsc=true -> prefers 10-bpc + DSC over 8-bpc uncompressed.
		const auto p10Dsc = rdna4modeset::planMode(t, dpcd, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(p10Dsc.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && p10Dsc.useDsc && p10Dsc.bpc == 10u);

		// 12-bpc sink + allowDsc=true -> prefers 12-bpc + DSC over 8-bpc uncompressed.
		const auto p12Dsc = rdna4modeset::planMode(t, dpcd, kDispMax, kDppMax, true, true, 12u, 12u);
		assert(p12Dsc.tier == rdna4modeset::LinkTier::Hbr3_Dsc12 && p12Dsc.useDsc && p12Dsc.bpc == 12u);

		// allowDsc=false -> falls back to 8-bpc uncompressed cleanly.
		const auto pNoDsc = rdna4modeset::planMode(t, dpcd, kDispMax, kDppMax, true, false, 10u, 10u);
		assert(!pNoDsc.useDsc && pNoDsc.bpc == 8u && pNoDsc.tier != rdna4modeset::LinkTier::Unsupported);

		// 8-bpc cap -> stays 8-bpc uncompressed.
		const auto p8Cap = rdna4modeset::planMode(t, dpcd, kDispMax, kDppMax, true, true, 10u, 8u);
		assert(!p8Cap.useDsc && p8Cap.bpc == 8u && p8Cap.tier != rdna4modeset::LinkTier::Unsupported);

		// Sink DSC supporting only 8 bpc (0x02) -> falls back to 8-bpc uncompressed rather than rejecting.
		auto d8Only = dpcd;
		d8Only.dscColorDepthCap = 0x02u;
		const auto pSink8Dsc = rdna4modeset::planMode(t, d8Only, kDispMax, kDppMax, true, true, 10u, 10u);
		assert(!pSink8Dsc.useDsc && pSink8Dsc.bpc == 8u && pSink8Dsc.tier != rdna4modeset::LinkTier::Unsupported);
	}

	// 2. Fallback ladder below a UHBR primary also keeps HBR3 10-bpc+DSC before 8-bpc uncompressed,
	//    and allowUhbr=false strictly excludes UHBR from both maxSupportedPixelClockHz and ladder.
	{
		auto dUhbr = makeMiMonitorDpcd(0x1eu);
		dUhbr.dpcdRev = 0x14u;
		dUhbr.extCapPresent = 1u;
		dUhbr.extDpcdRev = 0x14u;
		dUhbr.extMaxLinkRate = 0x1eu;
		dUhbr.extMaxLaneCountRaw = 0x84u;
		dUhbr.extMaxLaneCount = 4u;
		dUhbr.codingCap = 0x03u;
		dUhbr.uhbrValid = true;
		dUhbr.uhbrRates = 0x07u; // UHBR10 + UHBR13.5 + UHBR20
		const auto t4k100 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 100u, 352000u, 1420000000ULL);
		const auto ladder = rdna4modeset::buildLinkFallbackLadder(
			t4k100, dUhbr, kDispMax, kDppMax, true, true, 10u, 10u, false, /*allowUhbr=*/true);
		assert(ladder.count >= 2u);
		assert(ladder.rungs[0].useUhbr && !ladder.rungs[0].useDsc && ladder.rungs[0].bpc == 10u);
		bool foundHbr3TenBitDsc = false;
		for (size_t i = 1u; i < ladder.count; ++i) {
			if (!ladder.rungs[i].useUhbr && ladder.rungs[i].targetLinkRate == 0x1eu) {
				assert(ladder.rungs[i].useDsc && ladder.rungs[i].bpc == 10u);
				foundHbr3TenBitDsc = true;
			}
		}
		assert(foundHbr3TenBitDsc);

		// allowUhbr=false propagates cleanly to maxSupportedPixelClockHz (non-DSC UHBR20 vs HBR3 ceiling).
		const uint64_t pclkUhbrOn  = rdna4modeset::maxSupportedPixelClockHz(dUhbr, 1900000u, 1800000u, true, false, false, true);
		const uint64_t pclkUhbrOff = rdna4modeset::maxSupportedPixelClockHz(dUhbr, 1900000u, 1800000u, true, false, false, false);
		assert(pclkUhbrOn > 1700000000ULL && pclkUhbrOff < 1200000000ULL);
		const uint64_t pclkUhbrOdmOn  = rdna4modeset::maxSupportedPixelClockHz(dUhbr, 1900000u, 1800000u, true, false, true, true);
		const uint64_t pclkUhbrOdmOff = rdna4modeset::maxSupportedPixelClockHz(dUhbr, 1900000u, 1800000u, true, false, true, false);
		assert(pclkUhbrOdmOn > 2500000000ULL && pclkUhbrOdmOff == pclkUhbrOff);
		const auto ladderNoUhbr = rdna4modeset::buildLinkFallbackLadder(
			t4k100, dUhbr, kDispMax, kDppMax, true, true, 10u, 10u, false, /*allowUhbr=*/false);
		assert(ladderNoUhbr.count >= 1u && !ladderNoUhbr.rungs[0].useUhbr &&
		       ladderNoUhbr.rungs[0].useDsc && ladderNoUhbr.rungs[0].bpc == 10u);
	}

	// 3. programPlaneFormat handles transient OTG_MASTER_UPDATE_LOCK contention > 5 ms (e.g. 8 ms)
	//    without failing, and still fails cleanly when wedged past 25 ms.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.otgLockDelayPolls = 800u; // 8.0 ms at 10 us/poll (> old 5 ms timeout, < 25 ms budget)
		const auto hw = mock.makeHw();
		assert(rdna4modeset::programPlaneFormat(hw, 0u, 1));
		assert(mock.otgLockPollsSeen >= 800u);

		MockDcn stuck;
		stuck.initLiveMiMonitor4k60();
		stuck.otgLockStuck = true;
		assert(!rdna4modeset::programPlaneFormat(stuck.makeHw(), 0u, 1));
	}
}

void testCrossMappedResizeAndOdmRollback() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;

	// Cross-mapped OTG0 fed by HUBP2 (OPTC_DATA_SOURCE_SELECT = 0xFFF20000):
	// resize + FMT + DPG + DET + rollback must target pipe 2 and leave pipe 0 untouched!
	MockDcn mock;
	mock.otg = 0u;
	mock.initLiveMiMonitor4k60();
	const auto out = makeOut();
	const auto dpcd = makeMiMonitorDpcd(0x14u);

	const uint32_t hb0 = 0u;
	const uint32_t hb2 = 2u * rdna4modeset::kSeg2HubpStride;
	const uint32_t ds0 = 0u;
	const uint32_t ds2 = 2u * rdna4modeset::kSeg2DppStride;
	const uint32_t dp0 = 0u;
	const uint32_t dp2 = 2u * rdna4modeset::kSeg2DpgStride;
	const uint32_t fb0 = 0u;
	const uint32_t fb2 = 2u * rdna4modeset::kSeg2FmtStride;
	const uint32_t cb2 = 2u * rdna4modeset::kSeg2CnvcStride;

	// Seed pipe 2 as the active cross-mapped pipe feeding OTG0, and put sentinels on pipe 0.
	mock.regs[kSeg2 + rdna4modeset::kSeg2OptcDataSrcSel] = 0xFFF20000u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfPitch + hb2] = 3839u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0SurfCtrl + hb2] = 1u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PriAddrLo + hb2] = 0x00100000u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2HubpReq0PriAddrHi + hb2] = 0x0000007cu;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb2] = (2160u << 16) | 3840u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0SurfConfig + hb2] = 8u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2HubpRet0Control + hb2] = 0x3210u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0PixFmt + cb2] = 8u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0FmtCntl + cb2] = 0x100u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Cnvc0Alpha2BitLut + cb2] = 0xffaa5500u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + ds2] = (2160u << 16) | 3840u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0MpcSize + ds2] = (2160u << 16) | 3840u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Control + dp2] = 0u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions + dp2] = (3840u << 16) | 2160u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb2] = 0x0000d100u;
	mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 0u] = 0x00000000u;
	mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 2u] = 0x00000303u;
	mock.regs[kSeg3 + rdna4modeset::kSeg3Mpcc0TopSel + 2u * rdna4modeset::kSeg3MpccStride] = 2u;
	mock.regs[kSeg3 + rdna4modeset::kSeg3Mpcc0BotSel + 2u * rdna4modeset::kSeg3MpccStride] = rdna4modeset::kMpccSrcNone;
	mock.regs[kSeg3 + rdna4modeset::kSeg3Mpcc0OppId + 2u * rdna4modeset::kSeg3MpccStride] = 2u;

	// Sentinels on pipe 0 (must remain untouched by OTG0<-HUBP2 resize & rollback).
	mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb0] = 0x04380780u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + ds0] = 0x04380780u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions + dp0] = 0x07800438u;
	mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb0] = 0xCAFEBEEFu;

	const auto t2k = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
	rdna4modeset::ModeGeometry geom {};
	geom.pitchPixels = 2560u;
	geom.enableResize = true;
	geom.allowOdmCombine = false;
	const auto rOk = rdna4modeset::applyMode(
		mock.makeHw(), out, dpcd, t2k, kDispMax, kDppMax,
		true, true, false, 10u, 10u, 0, &geom);
	assert(rOk.status == rdna4modeset::kOk && !rOk.rolledBack);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb2] == ((1440u << 16) | 2560u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + ds2] == ((1440u << 16) | 2560u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions + dp2] == ((2560u << 16) | 1440u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb0] == 0x04380780u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + ds0] == 0x04380780u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions + dp0] == 0x07800438u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb0] == 0xCAFEBEEFu);

	// Failure rollback on cross-mapped resize must restore pipe 2 geometry and keep pipe 0 sentinels intact.
	const auto t4k = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
	geom.pitchPixels = 3840u;
	mock.injectUnderflow = true;
	const auto rFail = rdna4modeset::applyMode(
		mock.makeHw(), out, dpcd, t4k, kDispMax, kDppMax,
		true, true, false, 10u, 10u, 1, &geom);
	assert(rFail.status != rdna4modeset::kOk && rFail.rolledBack);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb2] == ((1440u << 16) | 2560u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dscl0RecoutSize + ds2] == ((1440u << 16) | 2560u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Dpg0Dimensions + dp2] == ((2560u << 16) | 1440u));
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Hubp0PriVpDim + hb0] == 0x04380780u);
	assert(mock.regs[kSeg2 + rdna4modeset::kSeg2Fmt0BitDepthCntl + fb0] == 0xCAFEBEEFu);
	assert(mock.deniedWrites == 0u);
}

void testBoundedTrainingAndRollbackBudget() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;

	// 1. Failing forward ladder + failing rollback retrain must stay bounded by kModesetTotalBudgetUs (1.5 s).
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.failLinkCr = true;
		const auto out = makeOut();
		const auto dpcd = makeMiMonitorDpcd(0x14u);
		const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const uint64_t t0 = mock.nowUs;
		const auto r = rdna4modeset::applyMode(
			mock.makeHw(), out, dpcd, t160, kDispMax, kDppMax,
			true, true, /*forceRetrain=*/false, 10u, 10u);
		const uint64_t elapsedUs = mock.nowUs - t0;
		assert(r.status == rdna4modeset::kLinkTrainFailed && !r.rolledBack);
		assert(elapsedUs <= rdna4modeset::kModesetTotalBudgetUs + 50000ULL);
		assert(mock.deniedWrites == 0u);
	}

	// 2. Failing forward HBR3 ladder with healthy prior HBR2 recovers inside rollback reserve budget.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.failEqMinRate = 0x1eu; // fail HBR3 only; prior HBR2 (0x14) rollback succeeds
		const auto out = makeOut();
		const auto dpcd = makeMiMonitorDpcd(0x14u);
		// 4K@120Hz uncompressed requires HBR3 (exceeds HBR2 17.28 Gbps), so with allowDsc=false
		// failing HBR3 exhausts the forward ladder and must roll back cleanly to prior HBR2.
		const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
		const uint64_t t0 = mock.nowUs;
		const auto r = rdna4modeset::applyMode(
			mock.makeHw(), out, dpcd, t120, kDispMax, kDppMax,
			true, /*allowDsc=*/false, /*forceRetrain=*/false, 8u, 8u);
		const uint64_t elapsedUs = mock.nowUs - t0;
		assert(r.status == rdna4modeset::kLinkTrainFailed && r.rolledBack);
		assert(elapsedUs <= rdna4modeset::kModesetTotalBudgetUs + 50000ULL);
		assert(mock.deniedWrites == 0u);
	}

	// 3. Unplugged HPD during rollback must fast-abort retrain cleanly without burning budget.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.failLinkCr = true;
		// Drop HPD sense on HPD1 to simulate cable pull mid-modeset.
		mock.regs[kSeg2 + rdna4aux::kHpdStatus0 + mock.hpd * rdna4aux::kHpdStride] = 0u;
		const auto out = makeOut();
		const auto dpcd = makeMiMonitorDpcd(0x14u);
		const auto t160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		const uint64_t t0 = mock.nowUs;
		const auto r = rdna4modeset::applyMode(
			mock.makeHw(), out, dpcd, t160, kDispMax, kDppMax,
			true, true, /*forceRetrain=*/false, 10u, 10u);
		const uint64_t elapsedUs = mock.nowUs - t0;
		assert(r.status == rdna4modeset::kLinkTrainFailed && !r.rolledBack);
		assert(elapsedUs < rdna4modeset::kModesetTotalBudgetUs);
		assert(mock.deniedWrites == 0u);
	}
}

void testPconLinkPlanningAndClockCeiling() {
	constexpr uint32_t kDispMax = 1900000u;
	constexpr uint32_t kDppMax  = 1800000u;

	auto dpcd = makeMiMonitorDpcd(0x1eu); // HBR3 + DSC 1.2a capable DP link
	const uint64_t nativeMax = rdna4modeset::maxSupportedPixelClockHz(dpcd, kDispMax, kDppMax, true, true, false, true);
	assert(nativeMax > 1400000000ULL);

	// 600 MHz 10-bpc DP-to-HDMI 2.0 TMDS PCON: disables DSC and caps max pixel clock to 600 MHz.
	auto pcon600 = dpcd;
	pcon600.downstreamPortPresent = true;
	pcon600.downstreamPortType = 2u;
	pcon600.downstreamDetailedCap = true;
	pcon600.dfpCapsValid = true;
	pcon600.dfpType = rdna4aux::kDfpTypeHdmi;
	pcon600.dfpMaxTmdsClockKhz = 600000u;
	pcon600.dfpMaxBpc = 10u;
	pcon600.pconMaxFrlBwCode = 0u;
	assert(rdna4modeset::maxSupportedPixelClockHz(pcon600, kDispMax, kDppMax, true, true, false, true) == 600000000ULL);

	// 4K@60Hz (533.25 MHz) exceeds 10-bpc TMDS (480 MHz) so ladder must drop to 8-bpc uncompressed (<= 600 MHz), no DSC!
	const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
	const auto p4k60 = rdna4modeset::planMode(t4k60, pcon600, kDispMax, kDppMax, true, true, 10u, 10u);
	assert(p4k60.tier != rdna4modeset::LinkTier::Unsupported && !p4k60.useDsc && p4k60.bpc == 8u);

	// 4K@120Hz (> 600 MHz) must be rejected on a 600 MHz TMDS-only PCON even though DP side supports HBR3+DSC.
	const auto t4k120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u);
	const auto p4k120 = rdna4modeset::planMode(t4k120, pcon600, kDispMax, kDppMax, true, true, 10u, 10u);
	assert(p4k120.tier == rdna4modeset::LinkTier::Unsupported);

	// 340 MHz 8-bpc DP-to-HDMI 1.4 TMDS PCON caps ceiling to 340 MHz and rejects 4K60.
	auto pcon340 = pcon600;
	pcon340.dfpMaxTmdsClockKhz = 340000u;
	pcon340.dfpMaxBpc = 8u;
	assert(rdna4modeset::maxSupportedPixelClockHz(pcon340, kDispMax, kDppMax, true, true, false, true) == 340000000ULL);
	assert(rdna4modeset::planMode(t4k60, pcon340, kDispMax, kDppMax, true, true, 10u, 10u).tier == rdna4modeset::LinkTier::Unsupported);

	// HDMI 2.1 FRL PCON (FRL code 5 = 40 Gbps) is NOT TMDS-limited and keeps DSC/high-clock support.
	auto pconFrl = pcon600;
	pconFrl.pconMaxFrlBwCode = 5u;
	pconFrl.dfpMaxBpc = 12u;
	assert(rdna4modeset::maxSupportedPixelClockHz(pconFrl, kDispMax, kDppMax, true, true, false, true) == nativeMax);
	const auto pFrl120 = rdna4modeset::planMode(t4k120, pconFrl, kDispMax, kDppMax, true, true, 10u, 10u);
	assert(pFrl120.tier != rdna4modeset::LinkTier::Unsupported && pFrl120.useDsc && pFrl120.bpc == 10u);
}

void testBlankDeferredFallbackAndDpDtoRestore() {
	MockDcn mock;
	mock.initLiveMiMonitor4k60();
	mock.wedgeDeferredBlank = true;
	// Simulate corrupted PHYPLL OTG0_PIXEL_RATE_CNTL (DP_DTO0_ENABLE=0, DIO_ERROR_COUNT=0x0fe2).
	mock.regs[kSeg1 + rdna4modeset::kSeg1Otg0PixRateCntl + mock.otg * 4u] = 0x0fe20000u;

	const auto dpcd = makeMiMonitorDpcd(0x1eu);
	const auto out = makeOut();
	const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u, 352000u, 1420000000ULL);
	const auto ar = rdna4modeset::applyMode(
	    mock.makeHw(), out, dpcd, t4k60, 1900000u, 1800000u,
	    /*allowRetrain=*/true, /*allowDsc=*/true, /*forceRetrain=*/false, 10u, 10u);
	assert(ar.status == rdna4modeset::kOk);
	assert(mock.blankDeferredAttempts >= 1u && mock.blankImmediateAttempts >= 1u);
	assert((mock.regs[kSeg1 + rdna4modeset::kSeg1Otg0PixRateCntl + mock.otg * 4u] & 0x1090u) == 0x1090u);
}

void testPrimaryResizePreservesSiblingOdmPartnerDetAndTrimsCompbuf() {
	using namespace rdna4modeset;
	// Regression: dual 4K@160Hz (primary DP OTG0 + secondary HDMI OTG2 2:1 ODM HUBP2+HUBP3).
	// When primary DP switches 4K@60 -> 4K@160 with single-head DML CRB values, OTG3_CONTROL is 0
	// (HUBP3 is OPTC2's ODM partner), so applyMode MUST preserve BOTH DET2 and DET3 and trim
	// DET0 / COMPBUF to stay within 21 segments instead of zeroing DET3.
	auto runCase = [](uint32_t reqComp, uint32_t reqDet0, uint32_t expectComp, uint32_t expectDet0) {
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto hw = mock.makeHw();
		const auto out = makeOut();
		auto dpcd = makeMiMonitorDpcd(0x14u);

		// Live sibling secondary display on OTG2 in 2:1 ODM (HUBP2=7, HUBP3=7, OTG3 disabled).
		mock.regs[kSeg2 + kSeg2Otg0Control + 2u * kSeg2OtgStride] = rdna4det::kOtgActiveMask;
		mock.regs[kSeg2 + kSeg2Otg0Control + 3u * kSeg2OtgStride] = 0u;
		mock.regs[kSeg2 + kSeg2OptcDataSrcSel + 2u * kSeg2OdmStride] = (1u) | (2u << 16u) | (3u << 20u);
		mock.regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] = 0x00040101u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 0u] = 0x00000606u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 1u] = 0u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 2u] = 0x00000707u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 3u] = 0x00000707u;

		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		ModeGeometry geom {};
		geom.enableResize = true;
		geom.allowOdmCombine = false;
		geom.pitchPixels = 3840u;
		geom.compbufSegs = reqComp;
		geom.detSegsPrimary = reqDet0;
		const auto res = applyMode(hw, out, dpcd, t4k160, 1900000u, 1800000u,
		                           /*allowRetrain=*/true, /*allowDsc=*/true, /*forceRetrain=*/false,
		                           10u, 10u, 1, &geom);
		assert(res.status == kOk && !res.odmCombined);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 2u] & rdna4det::kDetSizeMask) == 7u);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 3u] & rdna4det::kDetSizeMask) == 7u);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 0u] & rdna4det::kDetSizeMask) == expectDet0);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] & rdna4det::kDetSizeMask) == expectComp);
		assert(mock.deniedWrites == 0u && mock.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs);
	};

	// (a) Single-head linear DML (comp=1, det0=20) clamps det0 to 6, keeping DET2=7 & DET3=7.
	runCase(1u, 20u, 1u, 6u);
	// (b) High compbuf request (comp=6, det0=15) trims compbuf down to 4 and det0 to 3.
	runCase(6u, 15u, 4u, 3u);
	// (c) 1080p Inline DCC DML2.1 minimum (comp=19, det0=2) trims compbuf to 5 while preserving det0=2.
	runCase(19u, 2u, 5u, 2u);

	// (d) Single-head 1080p@300Hz DML2.1 minimum (comp=19, det0=2) commits cleanly without single-crb-plan rejection.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto hw = mock.makeHw();
		const auto out = makeOut();
		auto dpcd = makeMiMonitorDpcd(0x14u);
		mock.regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] = 0x00040101u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 0u] = 0x00001414u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 1u] = 0u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 2u] = 0u;
		mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 3u] = 0u;
		const auto t1080p300 = rdna4edidmodes::makeCvtRb2Timing(1920u, 1080u, 300u);
		ModeGeometry geom {};
		geom.enableResize = true;
		geom.allowOdmCombine = false;
		geom.pitchPixels = 1920u;
		geom.compbufSegs = 19u;
		geom.detSegsPrimary = 2u;
		const auto res = applyMode(hw, out, dpcd, t1080p300, 1900000u, 1800000u,
		                           /*allowRetrain=*/true, /*allowDsc=*/true, /*forceRetrain=*/false,
		                           8u, 8u, 1, &geom);
		if (res.status != kOk) {
			fprintf(stderr, "1080p300 det=2 fail: status=%u stage=%s crb=%u\n",
			        static_cast<unsigned>(res.status), res.failedStage ? res.failedStage : "?",
			        static_cast<unsigned>(res.crbStatus));
		}
		assert(res.status == kOk && !res.odmCombined);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 0u] & rdna4det::kDetSizeMask) == 2u);
		assert((mock.regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] & rdna4det::kDetSizeMask) == 19u);
		assert(mock.deniedWrites == 0u && mock.maxLiveCrbSum <= rdna4det::kHardwareCrbBudgetSegs);
	}
}

__attribute__((noinline)) void testOddHorizontalTimingManualDivModeAndRollback() {
	using namespace rdna4modeset;

	// Generic 2560x1440@144Hz with odd HFP=21 (Htotal=2720, HblankStart=2699, HblankEnd=139, Hsync=32).
	rdna4edidmodes::DetailedTiming tOddHfp = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 144u);
	tOddHfp.hBlank = 160u;
	tOddHfp.hSyncOffset = 21u;
	tOddHfp.hSyncWidth = 32u;
	tOddHfp.pixelClockHz = 592000000ULL;

	rdna4edidmodes::DetailedTiming tOddSync = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 120u);
	tOddSync.hSyncWidth = 33u;

	rdna4edidmodes::DetailedTiming tOddTotal = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 120u);
	tOddTotal.hBlank = 81u;

	const auto tEven60 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
	const auto tEven120 = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 120u);

	assert(!h_timing_divisible_by_2(tOddHfp));
	assert(otg_h_timing_manual_bit(tOddHfp) == kOtgHDivModeManualBit);
	assert(!h_timing_divisible_by_2(tOddSync));
	assert(otg_h_timing_manual_bit(tOddSync) == kOtgHDivModeManualBit);
	assert(!h_timing_divisible_by_2(tOddTotal));
	assert(otg_h_timing_manual_bit(tOddTotal) == kOtgHDivModeManualBit);
	assert(h_timing_divisible_by_2(tEven60));
	assert(otg_h_timing_manual_bit(tEven60) == 0u);
	assert(h_timing_divisible_by_2(tEven120));
	assert(otg_h_timing_manual_bit(tEven120) == 0u);

	TimingRegs trOdd {}, trEven {};
	assert(computeTimingRegs(tOddHfp, 720000000u, 0u, 0u, &trOdd));
	assert(trOdd.hTimingManualBit == kOtgHDivModeManualBit);
	assert(computeTimingRegs(tEven60, 720000000u, 0u, 0u, &trEven));
	assert(trEven.hTimingManualBit == 0u);

	// Odd horizontal timing forbids 2:1 ODM combine (matches DML2.1 PMO divisibility-by-2 gate).
	const auto dpcd = makeMiMonitorDpcd(0x14u);
	rdna4edidmodes::DetailedTiming tOddHigh = tOddHfp;
	tOddHigh.pixelClockHz = 1350000000ULL;
	const auto pNoOdm = planMode(tOddHigh, dpcd, 1000000u, 1000000u, true, true, 8u, 8u, true);
	assert(pNoOdm.tier == LinkTier::Unsupported);

	// Even -> Odd -> Even -> Odd round-trip + rollback restore on DP modeset (no resize/topology change).
	MockDcn mock;
	initUefiGop2kScaledState(mock, 0u);
	const auto hw = mock.makeHw();
	const auto out = makeOut();
	const uint32_t hTimingKey = kSeg2 + kSeg2Otg0HTimingCntl;

	const auto rOdd = applyMode(hw, out, dpcd, tOddHfp, 1900000u, 1800000u, true, true, false, 8u, 8u);
	assert(rOdd.status == kOk && !rOdd.rolledBack);
	assert((mock.regs[hTimingKey] & kOtgHDivModeManualBit) == kOtgHDivModeManualBit);

	// Odd -> failed Even rolls back and restores bit 8 cleanly.
	mock.injectUnderflow = true;
	const auto rOddRb = applyMode(hw, out, dpcd, tEven60, 1900000u, 1800000u, true, true, false, 8u, 8u);
	assert(rOddRb.status != kOk && rOddRb.rolledBack);
	assert((mock.regs[hTimingKey] & kOtgHDivModeManualBit) == kOtgHDivModeManualBit);
	mock.injectUnderflow = false;

	// Odd -> Even clears bit 8.
	const auto rEven = applyMode(hw, out, dpcd, tEven60, 1900000u, 1800000u, true, true, false, 8u, 8u);
	assert(rEven.status == kOk && !rEven.rolledBack);
	assert((mock.regs[hTimingKey] & kOtgHDivModeManualBit) == 0u);

	// Even -> failed Odd rolls back and leaves bit 8 cleared.
	mock.injectUnderflow = true;
	const auto rEvenRb = applyMode(hw, out, dpcd, tOddHfp, 1900000u, 1800000u, true, true, false, 8u, 8u);
	assert(rEvenRb.status != kOk && rEvenRb.rolledBack);
	assert((mock.regs[hTimingKey] & kOtgHDivModeManualBit) == 0u);
	mock.injectUnderflow = false;

	// Even -> Odd re-sets bit 8 cleanly.
	const auto rOdd2 = applyMode(hw, out, dpcd, tOddHfp, 1900000u, 1800000u, true, true, false, 8u, 8u);
	assert(rOdd2.status == kOk && !rOdd2.rolledBack);
	assert((mock.regs[hTimingKey] & kOtgHDivModeManualBit) == kOtgHDivModeManualBit);
	assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
}

void testAtomicPreUnblankHdr10ModesetAndRollback() {
	using namespace rdna4modeset;
	const auto out = makeOut();
	auto dpcd = makeMiMonitorDpcd(0x14u);
	dpcd.dprxFeature = 0x08u; // VSC SDP colorimetry supported
	const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u);
	const auto meta = defaultBt2020HdrMeta(1000u, 50u, 1000u, 400u);
	const uint32_t db = out.dig * kSeg2DigStride;

	// 1. 4K60 SDR -> 4K160 10-bpc DSC HDR10 programs VPG0 (VSC) + VPG3 (HDR SMD) + MSA_MISC[6] +
	//    DP_SEC_CNTL (GSP0|GSP3) STRICTLY BEFORE DP_VID_STREAM_CNTL unblank.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto r = applyMode(mock.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
		                         /*allowRetrain=*/true, /*allowDsc=*/true, /*forceRetrain=*/false,
		                         /*sinkMaxBpc=*/10u, /*capBpc=*/10u, /*planeDepth=*/1,
		                         nullptr, /*allowUhbr=*/false, nullptr, &meta);
		assert(r.status == kOk && !r.rolledBack && r.bpcUsed == 10u && r.dscBppX16 != 0u);
		assert(r.hdr10Applied && r.hdr10UsedVsc);
		assert(mock.vpgSlotWrites[0] >= 1u && mock.vpgSlotWrites[3] >= 1u);
		assert(mock.vpgSlots[3][6] == kHdrEotfPq);
		assert((mock.regs[kSeg2 + kSeg2Dp0MsaMisc + db] & kDpMsaMiscVscColorimetry) != 0u);
		assert((mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] &
		        (kDpSecStreamEnable | kDpSecGsp0Enable | kDpSecGsp3Enable)) ==
		       (kDpSecStreamEnable | kDpSecGsp0Enable | kDpSecGsp3Enable));
		assert(mock.lastHdrSecWriteSeq > 0u && mock.lastVidStreamEnableSeq > mock.lastHdrSecWriteSeq);
		assert(mock.deniedWrites == 0u && mock.hazard52efTouches == 0u);
	}

	// 2. 8-bpc cap fallback refuses pre-unblank HDR10 cleanly (hdr10Applied == false) and leaves GSP0/GSP3 off.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		const auto r = applyMode(mock.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
		                         true, true, false, /*sinkMaxBpc=*/10u, /*capBpc=*/8u, /*planeDepth=*/0,
		                         nullptr, false, nullptr, &meta);
		assert(r.status == kOk && r.bpcUsed == 8u && !r.hdr10Applied && !r.hdr10UsedVsc);
		assert((mock.regs[kSeg2 + kSeg2Dp0MsaMisc + db] & kDpMsaMiscVscColorimetry) == 0u);
		assert((mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] & (kDpSecGsp0Enable | kDpSecGsp3Enable)) == 0u);
		assert(mock.deniedWrites == 0u);
	}

	// 3. Frame stall during HDR10 modeset rolls back DP_MSA_MISC and DP_SEC_CNTL to pre-modeset SDR values.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.injectFrameStall = true;
		const auto r = applyMode(mock.makeHw(), out, dpcd, t4k160, 1900000u, 1800000u,
		                         true, true, false, 10u, 10u, 1, nullptr, false, nullptr, &meta);
		assert(r.status == kRateMismatch && r.rolledBack && !r.hdr10Applied);
		assert((mock.regs[kSeg2 + kSeg2Dp0MsaMisc + db] & kDpMsaMiscVscColorimetry) == 0u);
		assert((mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] & (kDpSecGsp0Enable | kDpSecGsp3Enable)) == 0u);
		assert(mock.deniedWrites == 0u);
	}
}

void testCmHardeningFmtBpcAndDpHdrBlankDwell() {
	using namespace rdna4modeset;
	const auto out = makeOut();
	auto dpcd = makeMiMonitorDpcd(0x14u);
	dpcd.dprxFeature = 0x08u;
	const uint32_t db = out.dig * kSeg2DigStride;

	// 1. normalizeLinkBpc preserves 6-bpc and fmtBitDepthControl omits RGB_RANDOM when !isRgb.
	assert(normalizeLinkBpc(6u) == 6u);
	assert(normalizeLinkBpc(0u) == 8u);
	assert(normalizeLinkBpc(8u) == 8u);
	assert(normalizeLinkBpc(10u) == 10u);
	assert(normalizeLinkBpc(12u) == 12u);
	assert(fmtBitDepthControl(8u, true) == 0x0000c900u);
	assert(fmtBitDepthControl(8u, false) == 0x00008900u);
	assert(fmtBitDepthControl(10u, true) == 0x0000d100u);
	assert(fmtBitDepthControl(10u, false) == 0x00009100u);
	assert(fmtBitDepthControl(12u, false) == 0u);
	assert((fmtBitDepthControl(6u, true) & (1u << 14)) != 0u);
	assert((fmtBitDepthControl(6u, false) & (1u << 14)) == 0u);

	// 2. 19-bit S1.6.12 CM_HDR_MULT_COEF sign-bit clear, CM_COEF_FORMAT reset, fail-closed 0xffffffff,
	//    and programPlaneFormat 2:1 ODM rollback of CM_CONTROL.
	{
		for (uint32_t pipe : { 0u, 2u }) {
			MockDcn mock;
			mock.otg = pipe;
			mock.initLiveMiMonitor4k60();
			const uint32_t cb = pipe * kSeg2CnvcStride;
			const uint32_t fb = pipe * kSeg2FmtStride;
			// Seed negative S1.6.12 sign bit (bit 18 = 0x40000), upper bits [31:19], dirty CM_COEF_FORMAT=0x10.
			mock.regs[kSeg2 + kSeg2DppCmControl + cb] = 0x00000101u;
			mock.regs[kSeg2 + kSeg2DppCmHdrMultCoef + cb] = 0xfffc0000u;
			mock.regs[kSeg2 + kSeg2DppCmCoefFormat + cb] = 0x00000010u;
			assert(programPlaneFormat(mock.makeHw(), pipe, 0, normalizeLinkBpc(6u), false, false));
			assert(mock.regs[kSeg2 + kSeg2DppCmHdrMultCoef + cb] == 0xfff9f000u); // sign bit 18 cleared!
			assert(mock.regs[kSeg2 + kSeg2DppCmCoefFormat + cb] == 0u);
			assert(mock.regs[kSeg2 + kSeg2DppCmControl + cb] == 0x00000100u);
			assert(mock.regs[kSeg2 + kSeg2Fmt0BitDepthCntl + fb] == fmtBitDepthControl(6u, false));
			assert(mock.regs[kSeg2 + kSeg2Fmt0DynExpCntl + fb] == 0u);

			// Dead CM_CONTROL == 0xffffffff fails closed in both ensureCmEnabledLocked and programPlaneFormat.
			mock.regs[kSeg2 + kSeg2DppCmControl + cb] = 0xffffffffu;
			assert(!ensureCmEnabledLocked(mock.makeHw(), pipe));
			assert(!programPlaneFormat(mock.makeHw(), pipe, 1, 10u));
			assert(mock.deniedWrites == 0u);
		}

		// 2:1 ODM rollback restores pipe 0 CM_CONTROL when pipe 1 fails after pipe 0 cleared CM_BYPASS.
		MockDcn mock;
		mock.otg = 0u;
		mock.initLiveMiMonitor4k60();
		const uint32_t cb0 = 0u;
		const uint32_t hb1 = 1u * kSeg2HubpStride;
		const uint32_t cb1 = 1u * kSeg2CnvcStride;
		mock.regs[kSeg2 + kSeg2OptcDataSrcSel] = 1u | (0u << 16u) | (1u << 20u);
		mock.regs[kSeg2 + kSeg2DppCmControl + cb0] = 0x1u;
		mock.regs[kSeg2 + kSeg2DppCmHdrMultCoef + cb0] = 0x00040000u;
		mock.regs[kSeg2 + kSeg2HubpRet0Control + hb1] = 0x00e40000u;
		mock.regs[kSeg2 + kSeg2Hubp0SurfConfig + hb1] = 8u;
		mock.regs[kSeg2 + kSeg2Cnvc0PixFmt + cb1] = 8u;
		mock.regs[kSeg2 + kSeg2Cnvc0FmtCntl + cb1] = 0x24000100u;
		mock.regs[kSeg2 + kSeg2DppCmControl + cb1] = 0x1u;
		mock.regs[kSeg2 + kSeg2DppCmHdrMultCoef + cb1] = 0xffffffffu; // fails pipe 1 after pipe 0 cleared CM_BYPASS
		assert(!programPlaneFormat(mock.makeHw(), 0u, 1, 10u));
		assert(mock.regs[kSeg2 + kSeg2DppCmControl + cb0] == 0x1u);
		assert(mock.regs[kSeg2 + kSeg2Otg0MasterLock] == 0u);
		assert(mock.deniedWrites == 0u);
	}

	// 3. applyMode with planeDepth < 0 still initializes identity CM and clears CM_BYPASS (and rolls back on failure).
	{
		const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.regs[kSeg2 + kSeg2DppCmControl] = 0x1u;
		mock.regs[kSeg2 + kSeg2DppCmPostCscCntl] = 0x3u;
		mock.regs[kSeg2 + kSeg2DppCmCoefFormat] = 0x10u;
		mock.regs[kSeg2 + kSeg2DppCmHdrMultCoef] = 0x00040000u;
		const auto ok = applyMode(mock.makeHw(), out, dpcd, t4k60, 1900000u, 1800000u,
		                          true, true, false, 8u, 8u, /*planeDepth=*/-1);
		assert(ok.status == kOk && !ok.rolledBack);
		assert((mock.regs[kSeg2 + kSeg2DppCmControl] & 1u) == 0u);
		assert(mock.regs[kSeg2 + kSeg2DppCmPostCscCntl] == 0u);
		assert(mock.regs[kSeg2 + kSeg2DppCmCoefFormat] == 0u);
		assert(mock.regs[kSeg2 + kSeg2DppCmHdrMultCoef] == 0x0001f000u);

		mock.regs[kSeg2 + kSeg2DppCmControl] = 0x1u;
		mock.injectFrameStall = true;
		const auto rb = applyMode(mock.makeHw(), out, dpcd, t4k60, 1900000u, 1800000u,
		                          true, true, false, 8u, 8u, /*planeDepth=*/-1);
		assert(rb.status == kRateMismatch && rb.rolledBack);
		assert(mock.regs[kSeg2 + kSeg2DppCmControl] == 0x1u);
		assert(mock.deniedWrites == 0u);
	}

	// 4. Failed 2:1 ODM -> 2:1 ODM switch restores partner pipe FMT_BIT_DEPTH_CONTROL & FMT_DYNAMIC_EXP_CNTL.
	{
		MockDcn mock;
		initUefiGop2kScaledState(mock, 2u);
		auto out2 = out;
		out2.otg = 2u;
		auto dpcd2 = makeMiMonitorDpcd(0x14u);
		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
		ModeGeometry geom {};
		geom.enableResize = true;
		geom.allowOdmCombine = true;
		geom.partnerPipe = 3u;
		geom.pitchPixels = 3840u;
		geom.compbufSegs = 3u;
		geom.detSegsPrimary = 9u;
		geom.detSegsPartner = 9u;
		const auto enter10 = applyMode(mock.makeHw(), out2, dpcd2, t4k160, 1900000u, 1150000u,
		                               true, true, false, 10u, 10u, 1, &geom);
		assert(enter10.status == kOk && enter10.odmCombined && enter10.partnerPipe == 3u && enter10.bpcUsed == 10u);
		const uint32_t fb2 = 2u * kSeg2FmtStride;
		const uint32_t fb3 = 3u * kSeg2FmtStride;
		assert(mock.regs[kSeg2 + kSeg2Fmt0BitDepthCntl + fb2] == fmtBitDepthControl(10u));
		assert(mock.regs[kSeg2 + kSeg2Fmt0BitDepthCntl + fb3] == fmtBitDepthControl(10u));
		assert(mock.regs[kSeg2 + kSeg2Fmt0DynExpCntl + fb3] == fmtDynamicExpControl(10u));

		// Now attempt 10-bpc -> 8-bpc 2:1 ODM switch with same partner=3 and inject frame stall -> rollback!
		dpcd2.curLinkBwSet = mock.dpcd[0x0100u];
		dpcd2.curDscEnable = mock.dpcd[0x0160u];
		mock.injectFrameStall = true;
		const auto fail8 = applyMode(mock.makeHw(), out2, dpcd2, t4k160, 1900000u, 1150000u,
		                             true, true, false, 8u, 8u, 0, &geom);
		assert(fail8.status == kRateMismatch && fail8.rolledBack);
		assert(mock.regs[kSeg2 + kSeg2Fmt0BitDepthCntl + fb2] == fmtBitDepthControl(10u));
		assert(mock.regs[kSeg2 + kSeg2Fmt0DynExpCntl + fb2] == fmtDynamicExpControl(10u));
		assert(mock.regs[kSeg2 + kSeg2Fmt0BitDepthCntl + fb3] == fmtBitDepthControl(10u));
		assert(mock.regs[kSeg2 + kSeg2Fmt0DynExpCntl + fb3] == fmtDynamicExpControl(10u));
		assert(mock.deniedWrites == 0u);
	}

	// 5. enterHdr10Signaling clears DP_MSA_MISC bit 7 (and HPO msa7 bit 31), and real applyMode()
	//    transitions use standard blank_idle_us(sameLinkNoDsc) (no 60 ms dwell) while still
	//    programming pre-unblank HDR enter/exit cleanly without forcing link retrain.
	{
		const auto t4k60 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
		const auto meta = defaultBt2020HdrMeta();
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		// Pre-train link to HBR3 so 4K60 10-bpc fits without link retrain, and seed DP_MSA_MISC bit 7 = 1.
		dpcd.curLinkBwSet = 0x1eu;
		dpcd.curLaneCountSet = 4u;
		mock.dpcd[0x0100u] = 0x1eu;
		mock.regs[kSeg2 + kSeg2Dp0MsaMisc + db] = 0x00000081u;

		const auto rEnter = applyMode(mock.makeHw(), out, dpcd, t4k60, 1900000u, 1800000u,
		                              true, true, false, 10u, 10u, 1, nullptr, false, nullptr,
		                              &meta, /*hdrStateChanged=*/true);
		assert(rEnter.status == kOk && !rEnter.rolledBack && rEnter.hdr10Applied && rEnter.hdr10UsedVsc);
		assert(rEnter.blankIdleUs == blank_idle_us(/*sameLinkNoDsc=*/true));
		assert(mock.phyEnableCalls == 0u); // no link retrain on matching link!
		assert(mock.maxSingleDelayUs < 60000u);
		assert(mock.firstVidStreamDisableSeq > 0u &&
		       mock.lastHdrSecWriteSeq > mock.firstVidStreamDisableSeq &&
		       mock.lastVidStreamEnableSeq > mock.lastHdrSecWriteSeq);
		assert(mock.regs[kSeg2 + kSeg2Dp0MsaMisc + db] == 0x00000041u); // bit 7 cleared, bit 6 set, bit 0 kept

		// Real applyMode 10-bpc HDR10 -> 10-bpc SDR exit with hdrStateChanged=true:
		// standard blank_idle_us(sameLinkNoDsc), zero link retrain, EOTF=0 + MISC[6]=0 + GSP0=0 + GSP3=1 BEFORE unblank.
		mock.maxSingleDelayUs = 0u;
		mock.lastHdrSecWriteSeq = 0u;
		mock.firstVidStreamDisableSeq = 0u;
		mock.lastVidStreamEnableSeq = 0u;
		const auto rExit = applyMode(mock.makeHw(), out, dpcd, t4k60, 1900000u, 1800000u,
		                             true, true, false, 10u, 10u, 1, nullptr, false, nullptr,
		                             /*hdrMeta=*/nullptr, /*hdrStateChanged=*/true);
		assert(rExit.status == kOk && !rExit.rolledBack && !rExit.hdr10Applied && !rExit.hdr10UsedVsc);
		assert(rExit.blankIdleUs == blank_idle_us(/*sameLinkNoDsc=*/true));
		assert(mock.phyEnableCalls == 0u);
		assert(mock.maxSingleDelayUs < 60000u);
		assert(mock.vpgSlots[3][6] == kHdrEotfSdr);
		assert((mock.regs[kSeg2 + kSeg2Dp0MsaMisc + db] & kDpMsaMiscVscColorimetry) == 0u);
		assert((mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] & kDpSecGsp0Enable) == 0u);
		assert((mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] & (kDpSecStreamEnable | kDpSecGsp3Enable)) ==
		       (kDpSecStreamEnable | kDpSecGsp3Enable));
		assert(mock.firstVidStreamDisableSeq > 0u &&
		       mock.lastHdrSecWriteSeq > mock.firstVidStreamDisableSeq &&
		       mock.lastVidStreamEnableSeq > mock.lastHdrSecWriteSeq);

		// HPO UHBR applyMode with hdrStateChanged=true: standard blank_idle_us(false) without 60 ms dwell,
		// zero HPO link retrain, pre-unblank enter + exit + frame-stall rollback restoring prior HPO msa7/GSP0/GSP3/SdpCntl.
		{
			const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u, 352000u, 1420000000ULL);
			MockDcn hpoMock;
			hpoMock.initLiveMiMonitor4k60();
			rdna4aux::ActiveOutput hpoOut = out;
			hpoOut.isHpo = true;
			hpoOut.outMux = rdna4uhbr::kOtgOutMuxHpoDp;
			hpoOut.hpoStreamEnc = 0u;
			hpoOut.hpoLinkEnc = 0u;
			rdna4aux::DpcdCaps uhbrDpcd = dpcd;
			uhbrDpcd.dpcdRev = 0x14u;
			uhbrDpcd.codingCap = 0x03u; // 128b/132b supported
			uhbrDpcd.extCapPresent = 1u;
			uhbrDpcd.extDpcdRev = 0x14u;
			uhbrDpcd.extMaxLinkRate = 0x1eu;
			uhbrDpcd.extMaxLaneCountRaw = 0xc4u;
			uhbrDpcd.extMaxLaneCount = 4u;
			uhbrDpcd.uhbrValid = true;
			uhbrDpcd.uhbrRates = 0x07u; // UHBR10/13.5/20
			uhbrDpcd.uhbrAuxRdInt = 0x81u;
			uhbrDpcd.curLinkBwSet = rdna4aux::kDpLinkRateUhbr13_5;
			uhbrDpcd.curLaneCountSet = 4u;
			hpoMock.dpcd[0x0100u] = rdna4aux::kDpLinkRateUhbr13_5;
			const uint32_t msa7Reg = rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + 7u;
			const uint32_t sdpReg = rdna4uhbr::kSeg2DpSym32Enc0SdpCntl;
			const uint32_t gsp0Reg = rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + 0u;
			const uint32_t gsp3Reg = rdna4uhbr::kSeg2DpSym32Enc0SdpGsp0 + 3u;
			hpoMock.regs[kSeg2 + msa7Reg] = 0x80000001u;
			hpoMock.regs[kSeg2 + rdna4uhbr::kSeg2Vpg5MemPwr] = 0u;
			hpoMock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidStream] = 0x101u;
			hpoMock.regs[kSeg2 + sdpReg] = 0u;
			hpoMock.regs[kSeg2 + gsp0Reg] = 0u;
			hpoMock.regs[kSeg2 + gsp3Reg] = 0u;

			// The link already carries 4K@160 10 bpc: only the HDR state changes below.
			TimingRegs live160 {};
			const uint32_t vUpd = hpoMock.regs[kSeg2 + kSeg2Otg0VUpdate], vRdy = hpoMock.regs[kSeg2 + kSeg2Otg0VReady];
			assert(computeTimingRegs(t4k160, resolveDpDtoModuloHz(hpoMock.makeHw().dpRefClkHz,
			                         hpoMock.regs[kSeg1 + kSeg1DpDto0Modulo]), vUpd, vRdy, &live160));
			hpoMock.regs[kSeg1 + kSeg1DpDto0Phase] = live160.dtoPhase;
			hpoMock.regs[kSeg1 + kSeg1DpDto0Modulo] = live160.dtoModulo;
			hpoMock.regs[kSeg2 + kSeg2Otg0HTotal] = live160.hTotal;
			hpoMock.regs[kSeg2 + kSeg2Otg0VTotal] = live160.vTotal;
			hpoMock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0PixFmt] = 0x200u;

			const auto rHpoEnter = applyMode(hpoMock.makeHw(), hpoOut, uhbrDpcd, t4k160, 1900000u, 1800000u,
			                                 true, true, false, 10u, 10u, 1, nullptr, /*allowUhbr=*/true,
			                                 nullptr, &meta, /*hdrStateChanged=*/true);
			assert(rHpoEnter.status == kOk && !rHpoEnter.rolledBack && rHpoEnter.uhbrActive);
			assert(rHpoEnter.hdr10Applied && rHpoEnter.hdr10UsedVsc);
			assert(rHpoEnter.blankIdleUs == blank_idle_us(/*sameLinkNoDsc=*/false));
			assert(hpoMock.hpoPhyEnableCalls == 0u && hpoMock.phyEnableCalls == 0u);
			assert(hpoMock.maxSingleDelayUs < 60000u);
			assert(hpoMock.firstHpoStreamDisableSeq > 0u &&
			       hpoMock.lastHpoHdrGspSeq > hpoMock.firstHpoStreamDisableSeq &&
			       hpoMock.lastHpoStreamEnableSeq > hpoMock.lastHpoHdrGspSeq);
			assert((hpoMock.regs[kSeg2 + msa7Reg] & (0xc0u << 24)) == (0x40u << 24));
			assert((hpoMock.regs[kSeg2 + gsp0Reg] & 1u) == 1u && (hpoMock.regs[kSeg2 + gsp3Reg] & 1u) == 1u);
			assert((hpoMock.regs[kSeg2 + sdpReg] & 1u) == 1u);

			// HPO HDR10 -> 10-bpc SDR exit with hdrStateChanged=true: clears msa7[30] + GSP0 while keeping GSP3 armed.
			hpoMock.maxSingleDelayUs = 0u;
			hpoMock.lastHpoHdrGspSeq = 0u;
			hpoMock.firstHpoStreamDisableSeq = 0u;
			hpoMock.lastHpoStreamEnableSeq = 0u;
			const auto rHpoExit = applyMode(hpoMock.makeHw(), hpoOut, uhbrDpcd, t4k160, 1900000u, 1800000u,
			                                true, true, false, 10u, 10u, 1, nullptr, /*allowUhbr=*/true,
			                                nullptr, /*hdrMeta=*/nullptr, /*hdrStateChanged=*/true);
			assert(rHpoExit.status == kOk && !rHpoExit.rolledBack && rHpoExit.uhbrActive);
			assert(!rHpoExit.hdr10Applied && !rHpoExit.hdr10UsedVsc);
			assert(rHpoExit.blankIdleUs == blank_idle_us(/*sameLinkNoDsc=*/false));
			assert(hpoMock.hpoPhyEnableCalls == 0u);
			assert(hpoMock.maxSingleDelayUs < 60000u);
			assert((hpoMock.regs[kSeg2 + msa7Reg] & (0x40u << 24)) == 0u);
			assert((hpoMock.regs[kSeg2 + gsp0Reg] & 1u) == 0u && (hpoMock.regs[kSeg2 + gsp3Reg] & 1u) == 1u);
			assert((hpoMock.regs[kSeg2 + sdpReg] & 1u) == 1u);
			assert(hpoMock.firstHpoStreamDisableSeq > 0u &&
			       hpoMock.lastHpoHdrGspSeq > hpoMock.firstHpoStreamDisableSeq &&
			       hpoMock.lastHpoStreamEnableSeq > hpoMock.lastHpoHdrGspSeq);

			// HPO frame stall during HDR10 enter rolls back msa7, GSP0, GSP3, and SDP_CNTL cleanly.
			hpoMock.regs[kSeg2 + msa7Reg] = 0x00000001u;
			hpoMock.regs[kSeg2 + gsp0Reg] = 0u;
			hpoMock.regs[kSeg2 + gsp3Reg] = 0u;
			hpoMock.regs[kSeg2 + sdpReg] = 0u;
			hpoMock.injectFrameStall = true;
			const auto rHpoRb = applyMode(hpoMock.makeHw(), hpoOut, uhbrDpcd, t4k160, 1900000u, 1800000u,
			                              true, true, false, 10u, 10u, 1, nullptr, /*allowUhbr=*/true,
			                              nullptr, &meta, /*hdrStateChanged=*/true);
			assert(rHpoRb.status == kRateMismatch && rHpoRb.rolledBack && !rHpoRb.hdr10Applied);
			assert(hpoMock.regs[kSeg2 + msa7Reg] == 0x00000001u);
			assert(hpoMock.regs[kSeg2 + gsp0Reg] == 0u && hpoMock.regs[kSeg2 + gsp3Reg] == 0u);
			assert(hpoMock.regs[kSeg2 + sdpReg] == 0u);
			assert(hpoMock.deniedWrites == 0u);
		}

		// Direct HPO enterHdr10Signaling clears msa7 bit 31 while setting bit 30.
		rdna4aux::ActiveOutput hpoOut = out;
		hpoOut.isHpo = true;
		hpoOut.hpoStreamEnc = 0u;
		hpoOut.hpoLinkEnc = 0u;
		const uint32_t msa7Reg = rdna4uhbr::kSeg2DpSym32Enc0VidMsa0 + 7u;
		mock.regs[kSeg2 + msa7Reg] = 0x80000001u;
		mock.regs[kSeg2 + rdna4uhbr::kSeg2Vpg5MemPwr] = 0u;
		assert(enterHdr10Signaling(mock.makeHw(), hpoOut, dpcd, 10u, meta));
		assert(mock.regs[kSeg2 + msa7Reg] == 0x40000001u);

		// hdr_exit_sdr_hold_us bounds across refresh rates and post-retrain GSP3 arming.
		assert(hdr_exit_sdr_hold_us(240000u) == kHdrExitMinSdrHoldUs);
		assert(hdr_exit_sdr_hold_us(60000u) >= 2u * frame_period_us(60000u));
		assert(hdr_exit_sdr_hold_us(24000u) >= 2u * frame_period_us(24000u));
		assert(hdr_exit_sdr_hold_us(0u) == kHdrExitMaxSdrHoldUs);
		mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] = 0u; // simulate freshly retrained link with GSP3 off
		mock.maxSingleDelayUs = 0u;
		assert(exitHdr10Signaling(mock.makeHw(), out, hdr_exit_sdr_hold_us(60000u)));
		assert(mock.maxSingleDelayUs == hdr_exit_sdr_hold_us(60000u));
		assert((mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] & (kDpSecGsp3Enable | kDpSecGsp0Enable)) == 0u);
		assert((mock.regs[kSeg2 + kSeg2Dp0SecCntl + db] & kDpSecStreamEnable) != 0u);
		assert(mock.deniedWrites == 0u);
	}
}

void testLiveOtgPixRateDivRmwPreservesSiblingNibble() {
	using namespace rdna4modeset;
	constexpr uint32_t kSiblingOtg = 2u;
	constexpr uint32_t kSiblingShift = 1u + kSiblingOtg * 5u;
	constexpr uint32_t kSiblingMask = 0x0fu << kSiblingShift;
	constexpr uint32_t kSiblingBefore = 3u;
	constexpr uint32_t kSiblingAfter = 7u;

	const auto out = makeOut();
	const auto dpcd = makeMiMonitorDpcd(0x1eu);
	const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
	const uint32_t priShift = 1u + out.otg * 5u;
	const uint32_t priMask = 0x0fu << priShift;

	struct SiblingMutator {
		MockDcn *mock;
		rdna4modeset::Hw orig;
		bool mutated { false };
	};
	auto makeWrappedHw = [](SiblingMutator &mut) {
		rdna4modeset::Hw hw = mut.orig;
		hw.cookie = &mut;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) {
			auto *m = static_cast<SiblingMutator *>(c);
			return m->orig.rdSeg(m->mock, seg, off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) {
			auto *m = static_cast<SiblingMutator *>(c);
			return m->orig.wrSeg(m->mock, seg, off, val);
		};
		hw.nowUs = [](void *c) {
			auto *m = static_cast<SiblingMutator *>(c);
			return m->orig.nowUs(m->mock);
		};
		hw.delayUs = [](void *c, uint32_t us) {
			auto *m = static_cast<SiblingMutator *>(c);
			if (!m->mutated && us >= 1000u) {
				auto &reg = m->mock->regs[kSeg1 + kSeg1OtgPixRateDiv];
				reg = (reg & ~kSiblingMask) | (kSiblingAfter << kSiblingShift);
				m->mutated = true;
			}
			m->orig.delayUs(m->mock, us);
		};
		hw.raiseClocks = [](void *c, uint32_t d, uint32_t p) {
			auto *m = static_cast<SiblingMutator *>(c);
			return m->orig.raiseClocks(m->mock, d, p);
		};
		hw.phyControl = [](void *c, uint32_t action, uint8_t rate, uint8_t lanes, uint8_t sw, uint8_t pre) {
			auto *m = static_cast<SiblingMutator *>(c);
			return m->orig.phyControl(m->mock, action, rate, lanes, sw, pre);
		};
		hw.hpoPhyControl = [](void *c, uint32_t action, uint8_t rate, uint8_t lanes, uint8_t sw, uint8_t pre) {
			auto *m = static_cast<SiblingMutator *>(c);
			return m->orig.hpoPhyControl(m->mock, action, rate, lanes, sw, pre);
		};
		return hw;
	};

	// 1. Forward modeset preserves live sibling OTG nibble written after snapshot capture.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.regs[kSeg1 + kSeg1OtgPixRateDiv] = (kSiblingBefore << kSiblingShift);
		SiblingMutator mut { &mock, mock.makeHw(), false };
		const auto hw = makeWrappedHw(mut);
		const auto res = applyMode(hw, out, dpcd, t120, 1900000u, 1800000u, true, true);
		assert(res.status == kOk);
		assert(mut.mutated);
		const uint32_t finalDiv = mock.regs[kSeg1 + kSeg1OtgPixRateDiv];
		assert(((finalDiv & kSiblingMask) >> kSiblingShift) == kSiblingAfter);
		assert(((finalDiv & priMask) >> priShift) == 1u);
	}

	// 2. Rollback restores primary OTG nibble while preserving live sibling OTG nibble.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		mock.injectFrameStall = true;
		const uint32_t origPriNibble = 0u;
		mock.regs[kSeg1 + kSeg1OtgPixRateDiv] = (origPriNibble << priShift) | (kSiblingBefore << kSiblingShift);
		SiblingMutator mut { &mock, mock.makeHw(), false };
		const auto hw = makeWrappedHw(mut);
		const auto res = applyMode(hw, out, dpcd, t120, 1900000u, 1800000u, true, true);
		assert(res.status == kRateMismatch && res.rolledBack);
		assert(mut.mutated);
		const uint32_t finalDiv = mock.regs[kSeg1 + kSeg1OtgPixRateDiv];
		assert(((finalDiv & kSiblingMask) >> kSiblingShift) == kSiblingAfter);
		assert(((finalDiv & priMask) >> priShift) == origPriNibble);
	}
}

static void testMmioAllOnesFailsClosedWithoutSpin() {
	using namespace rdna4modeset;
	const auto out = makeOut();
	const auto dpcd = makeMiMonitorDpcd(0x1eu);
	const auto t120 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 120u, 352000u, 1420000000ULL);
	const uint32_t db = out.dig * kSeg2DigStride;
	const uint32_t ob = out.otg * kSeg2OtgStride;

	enum class DropPoint { BlankStream, UnblankFifo, FrameVerify };
	struct LinkLossInjector {
		MockDcn *mock;
		Hw orig;
		DropPoint point;
		bool dropped;
		uint32_t vidStreamReads;
		uint32_t fifoCtrlReads;
		uint32_t frameReads;
		uint64_t totalDelayUs;
		uint32_t db;
		uint32_t ob;
	};
	auto makeHw = [](LinkLossInjector &inj) -> Hw {
		Hw hw = inj.orig;
		hw.cookie = &inj;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *inj = static_cast<LinkLossInjector *>(c);
			if (seg == 2u && off == kSeg2Dp0VidStreamCntl + inj->db) ++inj->vidStreamReads;
			if (seg == 2u && off == kSeg2Dig0FifoCtrl0 + inj->db) ++inj->fifoCtrlReads;
			if (seg == 2u && off == kSeg2Otg0StatusFrame + inj->ob) {
				++inj->frameReads;
				if (inj->point == DropPoint::FrameVerify) inj->dropped = true;
			}
			if (inj->dropped) return 0xffffffffu;
			return inj->orig.rdSeg(inj->mock, seg, off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			auto *inj = static_cast<LinkLossInjector *>(c);
			if (inj->dropped) return true;
			const bool ok = inj->orig.wrSeg(inj->mock, seg, off, val);
			if (seg == 2u && inj->point == DropPoint::BlankStream &&
			    off == kSeg2Dp0VidStreamCntl + inj->db && (val & 1u) == 0u) {
				inj->dropped = true;
			} else if (seg == 2u && inj->point == DropPoint::UnblankFifo &&
			           off == kSeg2Dig0FifoCtrl0 + inj->db && (val & 2u) != 0u) {
				inj->dropped = true;
			}
			return ok;
		};
		hw.nowUs = [](void *c) {
			auto *inj = static_cast<LinkLossInjector *>(c);
			return inj->orig.nowUs(inj->mock);
		};
		hw.delayUs = [](void *c, uint32_t us) {
			auto *inj = static_cast<LinkLossInjector *>(c);
			inj->totalDelayUs += us;
			inj->orig.delayUs(inj->mock, us);
		};
		hw.raiseClocks = [](void *c, uint32_t d, uint32_t p) {
			auto *inj = static_cast<LinkLossInjector *>(c);
			return inj->orig.raiseClocks(inj->mock, d, p);
		};
		hw.phyControl = [](void *c, uint32_t a, uint8_t r, uint8_t l, uint8_t s, uint8_t p) {
			auto *inj = static_cast<LinkLossInjector *>(c);
			return inj->orig.phyControl(inj->mock, a, r, l, s, p);
		};
		hw.hpoPhyControl = [](void *c, uint32_t a, uint8_t r, uint8_t l, uint8_t s, uint8_t p) {
			auto *inj = static_cast<LinkLossInjector *>(c);
			return inj->orig.hpoPhyControl(inj->mock, a, r, l, s, p);
		};
		return hw;
	};

	// 1. Link loss during blankStream() exits on the first 0xFFFFFFFF read (never 5000+2000 spins).
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		LinkLossInjector inj { &mock, mock.makeHw(), DropPoint::BlankStream, false, 0u, 0u, 0u, 0ULL, db, ob };
		const auto res = applyMode(makeHw(inj), out, dpcd, t120, 1900000u, 1800000u, true, true);
		assert(inj.dropped);
		assert(res.status == kBlankTimeout);
		assert(inj.vidStreamReads <= 8u);
		assert(inj.totalDelayUs < 20000ULL);
	}

	// 2. Link loss during resyncAndUnblank() DIG FIFO reset exits immediately (never 2000+1000 spins).
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		LinkLossInjector inj { &mock, mock.makeHw(), DropPoint::UnblankFifo, false, 0u, 0u, 0u, 0ULL, db, ob };
		const auto res = applyMode(makeHw(inj), out, dpcd, t120, 1900000u, 1800000u, true, true);
		assert(inj.dropped);
		assert(res.status == kUnblankTimeout);
		assert(inj.fifoCtrlReads <= 8u);
	}

	// 3. Link loss during frame_verify exits immediately without burning budgetUs.
	{
		MockDcn mock;
		mock.initLiveMiMonitor4k60();
		LinkLossInjector inj { &mock, mock.makeHw(), DropPoint::FrameVerify, false, 0u, 0u, 0u, 0ULL, db, ob };
		const auto res = applyMode(makeHw(inj), out, dpcd, t120, 1900000u, 1800000u, true, true);
		assert(inj.dropped);
		assert(res.status == kRateMismatch);
		assert(inj.frameReads <= 2u);
	}
}

int main() {
	testPlanModeTiers();
	testDscParamsAndPps();
	testTimingRegsMatchesHardware4k60Golden();
	testEndToEndSwitchesAndAllowlist();
	testFailureRollbacksRestoreExactState();
	testDscCapabilityGating();
	testDscRejectBeforeTeardownAndBlockPredHw();
	testLineBufDepthDecodeAndOverflowFix();
	testModesetWaitPureAndBlankIdle();
	testParameterizedLinkAndDowngradeFallback();
	testTenBitSdrLinkAndPlaneFormat();
	testMultiBppDscAndHdr10Signaling();
	testPhysicalResolutionSwitch2kTo4k160AndDownsize();
	testOdmCombineSwitchTeardownAndNonOtg0();
	testResizeAndOdmRollbackOnFailure();
	testDscDownsizeWithLiveDetUpdates(false, ResizeFault::None);
	testDscDownsizeWithLiveDetUpdates(false, ResizeFault::DetTimeout);
	testDscDownsizeWithLiveDetUpdates(false, ResizeFault::HubpCommit);
	testDscDownsizeWithLiveDetUpdates(true, ResizeFault::None);
	testDscDownsizeWithLiveDetUpdates(true, ResizeFault::HubpCommit);
	testCrossMappedPlaneSnapshotApplyAndRollback();
	testDpRefClkCrystalRejectionAndDscGranularThroughput();
	testTenBitDscBeforeEightBitUncompAndLockBudget();
	testCrossMappedResizeAndOdmRollback();
	testBoundedTrainingAndRollbackBudget();
	testPconLinkPlanningAndClockCeiling();
	testBlankDeferredFallbackAndDpDtoRestore();
	testPrimaryResizePreservesSiblingOdmPartnerDetAndTrimsCompbuf();
	testOddHorizontalTimingManualDivModeAndRollback();
	testAtomicPreUnblankHdr10ModesetAndRollback();
	testCmHardeningFmtBpcAndDpHdrBlankDwell();
	testLiveOtgPixRateDivRmwPreservesSiblingNibble();
	testMmioAllOnesFailsClosedWithoutSpin();
	printf("dcn41_modeset_test: ALL PASS\n");
	return 0;
}
