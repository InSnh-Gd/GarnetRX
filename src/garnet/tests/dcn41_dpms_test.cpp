#include "dcn/dcn41_dpms_pure.h"

#include "dcn41_allow_ranges.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

int gChecks = 0;
int gFail = 0;

void expect(bool cond, const char *msg) {
	++gChecks;
	if (!cond) {
		++gFail;
		std::printf("FAIL: %s\n", msg);
	}
}

constexpr uint32_t kSeg1 = 0x00c0u;
constexpr uint32_t kSeg2 = 0x34c0u;
constexpr uint32_t kAbsOdmMemPwrCtrl2 = kSeg2 + rdna4modeset::kSeg2OdmMemPwrCtrl2; // 0x52ef

bool absAllowed(uint32_t absDw) {
	for (uint32_t i = 0; i < DCN41_HARD_DENY_COUNT; ++i)
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	for (uint32_t i = 0; i < DCN41_DENY_BLOCK_COUNT; ++i)
		if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
	for (uint32_t i = 0; i < DCN41_ALLOW_RANGE_COUNT; ++i)
		if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
	return false;
}

struct MockDpms {
	std::unordered_map<uint32_t, uint32_t> regs;
	std::vector<rdna4dpms::DmubCmd> dmubLog;
	std::vector<uint32_t> writeLog;
	uint8_t dpcd[0x1000] {};
	uint8_t auxTx[32] {};
	uint8_t auxRx[32] {};
	uint32_t auxTxIdx = 0u;
	uint32_t auxRxIdx = 0u;
	uint32_t auxSts = 0u;
	uint32_t auxSw = 0u;
	uint32_t aux = 1u;
	uint32_t dig = 1u;
	uint32_t otg = 0u;
	uint64_t nowUs = 1000u;
	uint32_t deniedWrites = 0u;
	uint32_t hazardReads = 0u;
	uint32_t phyDisableCalls = 0u;
	uint32_t phyEnableCalls = 0u;
	uint32_t auxFailAttempts = 0u;
	bool sawD3BeforePhyDisable = false;
	bool failDmub = false;
	bool injectUnderflow = false;
	uint32_t underflowOtg = 0u;

	void initLiveDp(uint32_t otgIdx = 0u, uint32_t digIdx = 1u, uint32_t auxIdx = 1u) {
		otg = otgIdx;
		dig = digIdx;
		aux = auxIdx;
		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		const uint32_t ab = rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0Control + ob] = 0x00010001u;
		regs[kSeg2 + rdna4modeset::kSeg2OptcInGlobal + otg * rdna4modeset::kSeg2OdmStride] = 0u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeCntl + db] = otg;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db] = 0x00000810u; // DP mode=0, CLK_EN, SYMCLK_ON
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] = 1u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0StreamMap + dig] = dig;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeClkCntl + db] = 0x00000010u; // DP mode=0, CLK_EN
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeCntl + db] = (aux << 28) | (1u << (8u + dig));
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + db] = 1u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] = 0x00010201u; // active & enabled
		regs[kSeg2 + rdna4modeset::kSeg2Dp0SteerFifo + db] = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0LinkCntl + db] = 0x00000011u;      // trained bit 4
		regs[kSeg2 + rdna4modeset::kSeg2Dp0TrainPatSel + db] = 0x00000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dp0DphyCntl + db] = 0u;
		regs[kSeg2 + rdna4aux::kHpdStatus0 + aux * rdna4aux::kHpdStride] = 0x00000012u; // connected + sensed
		regs[kSeg2 + ab + rdna4aux::kAuxRegControl] = (aux << 20) | 0x00000001u;
		regs[kSeg2 + rdna4ddcpad::ddc_mask_reg(static_cast<uint8_t>(aux))] = 0u;
		regs[kSeg2 + rdna4ddcpad::kSeg2GpioAuxCtrl5] = rdna4ddcpad::ddc_i2c_mode_bit(static_cast<uint8_t>(aux));
		dpcd[0x0000] = 0x14u; // DP 1.4
		dpcd[0x0001] = 0x14u; // HBR2 max
		dpcd[0x0002] = 0xC4u; // 4 lanes + TPS3 + enhanced framing
		dpcd[0x0003] = 0x01u;
		dpcd[0x000e] = 0x00u;
		dpcd[0x0100] = 0x14u; // current HBR2
		dpcd[0x0101] = 0x84u; // 4 lanes + enhanced framing
		dpcd[0x0202] = 0x77u; // CR + EQ + symbol lock lanes 0/1
		dpcd[0x0203] = 0x77u; // CR + EQ + symbol lock lanes 2/3
		dpcd[0x0204] = 0x01u; // interlane align done
		dpcd[rdna4dpms::kDpcdSetPowerState] = rdna4dpms::kDpPowerStateD0;
	}

	void initLiveHdmiTmds(uint32_t otgIdx, uint32_t digIdx, uint32_t linkIdx,
	                      uint32_t hpdIdx, uint32_t pllIdx, uint32_t digMode = 3u,
	                      uint32_t otgOutMux = 0u) {
		const uint32_t ob = otgIdx * rdna4modeset::kSeg2OtgStride;
		const uint32_t db = digIdx * rdna4modeset::kSeg2DigStride;
		const uint32_t be = linkIdx * rdna4modeset::kSeg2DigStride;
		regs[kSeg1 + rdna4modeset::kSeg1Otg0PhyPllPixRateCntl + otgIdx * 4u] = pllIdx;
		regs[kSeg1 + rdna4modeset::kSeg1SymClkAClkEn + digIdx] = ((linkIdx & 7u) << 8) | 0x10u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0Control + ob] = 0x00010001u | ((otgOutMux & 3u) << 20);
		regs[kSeg2 + rdna4modeset::kSeg2OptcInGlobal + otgIdx * rdna4modeset::kSeg2OdmStride] = 0u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeCntl + db] = otgIdx | (otgIdx << 4) | 0x100u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db] = (digMode & 7u) | 0x10u | (1u << 11); // SYMCLK_ON
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] = 1u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0ClockPattern + db] = 0x1fu;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] = (7u << 2) | 1u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0HdmiControl + db] = 0x01000001u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0StreamMap + digIdx] = linkIdx;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeClkCntl + be] = (digMode & 7u) | 0x10u;
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeCntl + be] = (hpdIdx << 28) | (1u << (8u + digIdx)) | (digMode & 7u);
		regs[kSeg2 + rdna4modeset::kSeg2Dig0BeEnCntl + be] = 1u;
		regs[kSeg2 + rdna4aux::kHpdStatus0 + hpdIdx * rdna4aux::kHpdStride] = 0x00000012u;
	}

	void handleAuxGo(uint32_t swVal) {
		if (auxFailAttempts > 0u) {
			--auxFailAttempts;
			auxSts = 0x00000005u; // done + timeout
			return;
		}
		if (auxTxIdx < 4u) { auxSts = 0x00000001u; return; }
		const uint8_t cmd = static_cast<uint8_t>(auxTx[0] >> 4);
		const uint32_t addr = (static_cast<uint32_t>(auxTx[0] & 0x0fu) << 16) |
		                      (static_cast<uint32_t>(auxTx[1]) << 8) | auxTx[2];
		const uint32_t len = static_cast<uint32_t>(auxTx[3]) + 1u;
		(void)swVal;
		auxRxIdx = 0u;
		if (cmd == 0x8u) { // native AUX write
			for (uint32_t i = 0u; i < len && (4u + i) < auxTxIdx; ++i) {
				if (addr + i < sizeof(dpcd)) dpcd[addr + i] = auxTx[4u + i];
			}
			auxRx[0] = 0x00u; // ACK
			auxSts = 0x00000001u | (1u << 24);
		} else if (cmd == 0x9u) { // native AUX read
			auxRx[0] = 0x00u; // ACK
			uint32_t rxLen = 1u;
			for (uint32_t i = 0u; i < len && rxLen < sizeof(auxRx); ++i) {
				auxRx[rxLen++] = (addr + i < sizeof(dpcd)) ? dpcd[addr + i] : 0u;
			}
			auxSts = 0x00000001u | (rxLen << 24);
		} else {
			auxRx[0] = 0x00u;
			auxSts = 0x00000001u | (1u << 24);
		}
	}

	uint32_t rdAbs(uint32_t absDw) {
		if (absDw == kAbsOdmMemPwrCtrl2) {
			++hazardReads;
			return 0xffffffffu;
		}
		const uint32_t ab = kSeg2 + rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
		if (absDw == ab + rdna4aux::kAuxRegSwStat) return auxSts;
		if (absDw == ab + rdna4aux::kAuxRegSwCntl) return auxSw & ~1u;
		if (absDw == ab + rdna4aux::kAuxRegSwData) {
			const uint8_t b = (auxRxIdx < sizeof(auxRx)) ? auxRx[auxRxIdx++] : 0u;
			return static_cast<uint32_t>(b) << 8;
		}
		if (injectUnderflow &&
		    absDw == kSeg2 + rdna4modeset::kSeg2OptcInGlobal + underflowOtg * rdna4modeset::kSeg2OdmStride) {
			return regs[absDw] | 0x0400u;
		}
		auto it = regs.find(absDw);
		return (it != regs.end()) ? it->second : 0u;
	}

	bool wrAbs(uint32_t absDw, uint32_t val) {
		if (!absAllowed(absDw)) {
			++deniedWrites;
			return false;
		}
		writeLog.push_back(absDw);
		const uint32_t ab = kSeg2 + rdna4aux::kAuxBase0 + aux * rdna4aux::kAuxStride;
		if (absDw == ab + rdna4aux::kAuxRegSwData) {
			if (val & 1u) {
				auxRxIdx = 0u;
			} else {
				if (val & 0x80000000u) auxTxIdx = 0u;
				if (auxTxIdx < sizeof(auxTx)) auxTx[auxTxIdx++] = static_cast<uint8_t>((val >> 8) & 0xffu);
			}
			return true;
		}
		if (absDw == ab + rdna4aux::kAuxRegSwCntl) {
			auxSw = val;
			if (val & 1u) handleAuxGo(val);
			return true;
		}
		if (absDw == ab + rdna4aux::kAuxRegIntAck) {
			if (val & 2u) auxSts &= ~1u;
			return true;
		}
		if (absDw == ab + rdna4aux::kAuxRegArb) {
			if (val & 0x10000u) regs[absDw] = 0x00010004u;
			else if (val & 0x20000u) regs[absDw] = 0u;
			return true;
		}
		for (uint32_t d = 0u; d < 4u; ++d) {
			const uint32_t db = d * rdna4modeset::kSeg2DigStride;
			if (absDw == kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db) {
				regs[absDw] = (val & 1u) ? (val | 0x00010000u) : (val & ~0x00010000u);
				return true;
			}
			if (absDw == kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db) {
				regs[absDw] = (val & 2u) ? (val | (1u << 20)) : (val & ~(1u << 20));
				return true;
			}
		}
		regs[absDw] = val;
		return true;
	}

	rdna4modeset::Hw makeHw() {
		rdna4modeset::Hw hw {};
		hw.cookie = this;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			return static_cast<MockDpms *>(c)->rdAbs((seg == 1u ? kSeg1 : kSeg2) + off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			return static_cast<MockDpms *>(c)->wrAbs((seg == 1u ? kSeg1 : kSeg2) + off, val);
		};
		hw.phyControl = [](void *c, uint32_t action, uint8_t, uint8_t, uint8_t, uint8_t) -> bool {
			auto *m = static_cast<MockDpms *>(c);
			if (action == 1u) m->phyEnableCalls++;
			if (action == 2u) {
				m->phyDisableCalls++;
				m->sawD3BeforePhyDisable = (m->dpcd[rdna4dpms::kDpcdSetPowerState] == rdna4dpms::kDpPowerStateD3);
			}
			return !m->failDmub;
		};
		hw.dmubSubmit = [](void *c, const uint32_t dw[16]) -> bool {
			auto *m = static_cast<MockDpms *>(c);
			if (m->failDmub) return false;
			rdna4dpms::DmubCmd pkt {};
			std::memcpy(pkt.dw, dw, sizeof(pkt.dw));
			m->dmubLog.push_back(pkt);
			return true;
		};
		hw.nowUs = [](void *c) -> uint64_t { return static_cast<MockDpms *>(c)->nowUs; };
		hw.delayUs = [](void *c, uint32_t us) { static_cast<MockDpms *>(c)->nowUs += us; };
		hw.auxIo = rdna4aux::Io {
			this,
			[](void *c, uint32_t off) -> uint32_t { return static_cast<MockDpms *>(c)->rdAbs(kSeg2 + off); },
			[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockDpms *>(c)->wrAbs(kSeg2 + off, val); },
			[](void *c) -> uint64_t { return static_cast<MockDpms *>(c)->nowUs; },
			[](void *c, uint32_t us) { static_cast<MockDpms *>(c)->nowUs += us; },
		};
		return hw;
	}

	rdna4ddcpad::DdcPadHw makePadHw() {
		return rdna4ddcpad::DdcPadHw {
			this,
			[](void *c, uint32_t off) -> uint32_t { return static_cast<MockDpms *>(c)->rdAbs(kSeg2 + off); },
			[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockDpms *>(c)->wrAbs(kSeg2 + off, val); },
			[](void *c, uint32_t ms) { static_cast<MockDpms *>(c)->nowUs += static_cast<uint64_t>(ms) * 1000ULL; },
		};
	}

	bool wroteRange(uint32_t lo, uint32_t hi) const {
		for (uint32_t a : writeLog) {
			if (a >= lo && a <= hi) return true;
		}
		return false;
	}
};

}  // namespace

int main() {
	using namespace rdna4dpms;

	// ---- Boot-arg kill-switch & effective power policy ----
	expect(boot_arg_enabled(false, 0u), "absent garnet-dpms defaults ON");
	expect(boot_arg_enabled(true, 1u), "garnet-dpms=1 enables HW DPMS");
	expect(!boot_arg_enabled(true, 0u), "garnet-dpms=0 disables HW DPMS");

	expect(should_be_on(2u, 1u), "power=2 & conn=1 -> display ON");
	expect(!should_be_on(1u, 1u), "power=1 -> display OFF");
	expect(!should_be_on(0u, 1u), "power=0 -> display OFF");
	expect(!should_be_on(2u, 0u), "conn=0 -> display OFF");
	expect(!should_be_on(0u, 0u), "power=0 & conn=0 -> display OFF");

	// ---- Pure parameterized DMUB VBIOS command builders ----
	{
		// Exact match against hardware-verified HDMI TMDS 1080p@60 (OTG1/DIG2/PHYC/HPD3/PLL2)
		DmubCmd pclk {}, enc {}, xmitEn {}, xmitDis {};
		build_dmub_set_pixel_clock(&pclk, 148500u, pll_id_for_index(2u), encoder_obj_id_for_phy(2u),
		                           static_cast<uint8_t>(kDigModeDviTmds), 0u, 1u, 0u);
		expect(pclk.dw[0] == 0x10000280u && pclk.dw[1] == 0x0016A8C8u &&
		       pclk.dw[2] == 0x00022016u && pclk.dw[3] == 0x00000001u,
		       "SET_PIXEL_CLOCK OTG1 148.5 MHz PLL2 matches hardware template");

		build_dmub_encoder_control(&enc, 2u, kAtomEncStreamSetup, static_cast<uint8_t>(kDigModeDviTmds),
		                           4u, 148500u, 0u, 0u);
		expect(enc.dw[0] == 0x0C000080u && enc.dw[1] == 0x04020F02u &&
		       enc.dw[2] == 0x00003A02u && enc.dw[3] == 0x00000000u,
		       "DIGX_ENCODER_CONTROL DIG2 148.5 MHz matches hardware template");

		rdna4aux::ActiveOutput hdmiC {};
		hdmiC.found = true; hdmiC.isDp = false; hdmiC.otg = 1u; hdmiC.dig = 2u;
		hdmiC.link = 2u; hdmiC.digMode = 2u; hdmiC.hpd = 2u;
		expect(build_phy_control_cmd(&xmitEn, hdmiC, 1u, 0u, 4u, 0u, 0u, 148500u),
		       "HDMI TMDS PHY enable command builds cleanly");
		expect(xmitEn.dw[0] == 0x3C000180u && xmitEn.dw[1] == 0x04020102u &&
		       xmitEn.dw[2] == 0x00003A02u && xmitEn.dw[3] == 0x000C0403u,
		       "HDMI TMDS PHY enable matches connObjId=0x0C, mode=2, lanes=4, HPD3, digFeSel=1<<dig");

		expect(build_phy_control_cmd(&xmitDis, hdmiC, 2u, 0u, 4u, 0u, 0u, 0u),
		       "HDMI TMDS PHY disable command builds cleanly");
		expect(xmitDis.dw[0] == 0x3C000180u && xmitDis.dw[1] == 0x04020002u &&
		       xmitDis.dw[2] == 0x00000000u && xmitDis.dw[3] == 0x000C0003u,
		       "HDMI TMDS PHY disable carries action=0, mode=2, lanes=4, connObjId=0x0C");

		// 1440p@60 241.5 MHz on OTG2/DIG3/PHYD/HPD4/PLL3
		build_dmub_set_pixel_clock(&pclk, 241500u, pll_id_for_index(3u), encoder_obj_id_for_phy(3u),
		                           static_cast<uint8_t>(kDigModeDviTmds), 0u, 2u, 0u);
		expect(pclk.dw[0] == 0x10000280u && pclk.dw[1] == 0x0024D998u &&
		       pclk.dw[2] == 0x00022017u && pclk.dw[3] == 0x00000002u,
		       "SET_PIXEL_CLOCK OTG2 241.5 MHz PLL3 matches hardware template");
		expect(encoder_obj_id_for_phy(0u) == 0x1Eu && encoder_obj_id_for_phy(1u) == 0x1Eu &&
		       encoder_obj_id_for_phy(2u) == 0x20u && encoder_obj_id_for_phy(3u) == 0x20u,
		       "PHY A/B map to UNIPHY0 (0x1E) and PHY C/D map to UNIPHY1 (0x20)");

		// DP PHY command builder non-regression (connObjId=0x13, mode=0)
		rdna4aux::ActiveOutput dpOut {};
		dpOut.found = true; dpOut.isDp = true; dpOut.otg = 0u; dpOut.dig = 1u;
		dpOut.link = 1u; dpOut.digMode = 0u; dpOut.hpd = 1u; dpOut.aux = 1u; dpOut.auxValid = true;
		DmubCmd dpDis {}, dpEn {}, dpDrv {};
		expect(build_phy_control_cmd(&dpDis, dpOut, 2u, 0u, 0u, 0u, 0u), "DP disable builds");
		expect(dpDis.dw[1] == 0x00000001u && dpDis.dw[2] == 0u && dpDis.dw[3] == 0x00130002u,
		       "DP disable uses mode=0, lanes=0, connObjId=0x13, HPD2");
		expect(build_phy_control_cmd(&dpEn, dpOut, 1u, 0x14u, 4u, 0u, 0u), "DP enable builds");
		expect(dpEn.dw[1] == 0x04000101u && dpEn.dw[2] == 54000u && dpEn.dw[3] == 0x00130202u,
		       "DP HBR2 enable uses mode=0, lanes=4, symclk=54000, connObjId=0x13, digFeSel=1<<dig");
		for (uint32_t d = 0u; d < 4u; ++d) {
			rdna4aux::ActiveOutput alt = dpOut;
			alt.dig = d; alt.link = (d + 1u) & 3u; alt.hpd = (d + 2u) & 3u;
			DmubCmd cmd {};
			expect(build_phy_control_cmd(&cmd, alt, 1u, 0x0au, 4u, 0u, 0u), "DP enable builds for all DIGs");
			const uint32_t wantDw3 = static_cast<uint32_t>(alt.hpd + 1u) |
			                         (static_cast<uint32_t>(1u << d) << 8) |
			                         (static_cast<uint32_t>(kConnObjIdDp) << 16);
			expect(cmd.dw[3] == wantDw3, "DP enable encodes exact hpdSel, digFeSel=1<<dig, connObjId=0x13");
		}
		expect(build_phy_control_cmd(&dpDrv, dpOut, 3u, 0x14u, 4u, 2u, 1u), "DP setDrive builds");
		expect(dpDrv.dw[1] == 0x040A0B01u && dpDrv.dw[3] == 0x00130002u,
		       "DP setDrive packs swing/preEmph and connObjId=0x13");
	}

	// ---- DP non-regression (primary OTG0/DIG1) ----
	{
		rdna4aux::ActiveOutput out {};
		out.found = true; out.isDp = true; out.otg = 0u; out.dig = 1u;
		out.link = 1u; out.hpd = 1u; out.aux = 1u; out.auxValid = true;

		MockDpms mock;
		mock.initLiveDp(0u, 1u, 1u);
		const auto off = dpmsOff(mock.makeHw(), out);
		const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
		expect(off.streamBlanked && off.phyDisabled && off.sinkD3Written && off.kind == OutputKind::Dp,
		       "dpmsOff blanks DP stream, disables PHY via DMUB, and writes DPCD D3");
		expect((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db] & 0x10001u) == 0u,
		       "DP_VID_STREAM_CNTL enable and status bits cleared");
		expect((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SteerFifo + db] & 2u) != 0u,
		       "DP_STEER_FIFO reset asserted after blank");
		expect((mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0LinkCntl + db] & (1u << 4)) == 0u,
		       "DP_LINK_CNTL trained bit cleared");
		expect(mock.phyDisableCalls == 1u, "DMUB PHY disable invoked once");
		expect(mock.sawD3BeforePhyDisable, "DPCD 0x0600=D3 written BEFORE DMUB PHY disable");
		expect(mock.dpcd[kDpcdSetPowerState] == kDpPowerStateD3, "DPCD 0x0600 set to D3 (0x02)");
		expect(mock.deniedWrites == 0u && mock.hazardReads == 0u, "all dpmsOff writes pass DCN41 allowlist");

		mock.auxFailAttempts = 1u;
		const auto padHw = mock.makePadHw();
		const auto wake = dpmsWakePrepare(mock.makeHw(), out, &padHw);
		expect(wake.auxPadRestored && wake.sinkD0Written,
		       "dpmsWakePrepare restores AUX pads and retries DPCD D0 wake");
		expect(mock.dpcd[kDpcdSetPowerState] == kDpPowerStateD0, "DPCD 0x0600 restored to D0 (0x01)");
		expect((mock.regs[kSeg2 + rdna4ddcpad::ddc_mask_reg(static_cast<uint8_t>(out.aux))] &
		        rdna4ddcpad::kGpioDdcAuxPadMode) != 0u &&
		       (mock.regs[kSeg2 + rdna4ddcpad::kSeg2GpioAuxCtrl5] &
		        rdna4ddcpad::ddc_i2c_mode_bit(static_cast<uint8_t>(out.aux))) == 0u,
		       "AUX pad registers returned to AUX mode");
		expect(mock.deniedWrites == 0u && mock.hazardReads == 0u, "all dpmsWakePrepare writes pass DCN41 allowlist");

		// Malformed non-DP output (digMode=0, isDp=false) safely no-ops.
		rdna4aux::ActiveOutput bad = out;
		bad.isDp = false;
		const auto badOff = dpmsOff(mock.makeHw(), bad);
		expect(!badOff.streamBlanked && !badOff.phyDisabled && !badOff.sinkD3Written,
		       "non-DP output safely skips DP dpmsOff");
	}

	// ---- Primary HDMI TMDS off & wake (OTG0 / DIG2 / PHYC / HPD2 / PLL2) ----
	{
		MockDpms mock;
		mock.initLiveHdmiTmds(/*otg=*/0u, /*dig=*/2u, /*link=*/2u, /*hpd=*/2u, /*pll=*/2u, /*digMode=*/3u);
		const auto hw = mock.makeHw();
		const rdna4aux::ActiveOutput out = rdna4aux::detectOutputForOtg(hw.auxIo, 0u);
		expect(out.found && !out.isDp && out.otg == 0u && out.dig == 2u && out.link == 2u &&
		       out.digMode == 3u && out.hpd == 2u && !out.auxValid,
		       "detectOutputForOtg identifies live primary HDMI TMDS without DP AUX");
		expect(classify_output(out, 0x00010001u, 297000u) == OutputKind::HdmiTmds &&
		       can_hw_dpms(out, 0x00010001u, 297000u),
		       "primary HDMI TMDS is admitted without requiring isDp or auxValid");

		HdmiSavedState saved {};
		const OffResult off = hdmiTmdsOff(hw, out, 297000u, &saved);
		const uint32_t db = out.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t be = out.link * rdna4modeset::kSeg2DigStride;
		expect(off.streamBlanked && off.phyDisabled && !off.refusedFrl && off.kind == OutputKind::HdmiTmds,
		       "hdmiTmdsOff blanks TMDS stream and disables PHY via DMUB");
		expect(saved.valid && saved.pllIdx == 2u && saved.digMode == 3u &&
		       saved.pixelClockKhz == 297000u && saved.hdmiControlValid && saved.hdmiControl == 0x01000001u,
		       "hdmiTmdsOff saves PLL, digMode, pixelClockKhz, and HDMI_CONTROL");
		expect((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] & 1u) == 0u &&
		       (mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] & 1u) == 0u &&
		       (mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db] & 0x10u) == 0u &&
		       (mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0BeCntl + be] & (1u << (8u + out.dig))) == 0u &&
		       (mock.regs[kSeg1 + rdna4modeset::kSeg1SymClkAClkEn + out.dig] & 0x710u) == 0u,
		       "HDMI TMDS FIFO, DIG FE, BE route, and SYMCLK FE are disabled on DPMS off");
		expect(mock.dmubLog.size() == 1u &&
		       mock.dmubLog[0].dw[0] == kDmubHdrXmit &&
		       mock.dmubLog[0].dw[1] == 0x04030002u &&
		       mock.dmubLog[0].dw[3] == 0x000C0003u,
		       "hdmiTmdsOff submits DMUB DIG1_TRANSMITTER_CONTROL disable preserving mode=3, connObjId=0x0C, lanes=4");
		expect((mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0Control] & 1u) == 1u,
		       "hdmiTmdsOff keeps OTG MASTER_EN intact");
		expect(mock.deniedWrites == 0u && mock.hazardReads == 0u,
		       "hdmiTmdsOff touches zero denied registers and never reads ODM_MEM_PWR_CTRL2");

		// Pre-seed stale upper FIFO_READ_START_LEVEL bits [6:5] (0x60) to verify mask 0x37f clears them.
		mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] |= 0x60u;

		// Wake HDMI TMDS (digMode=3 must stay mode=3 across PCLK/DIGENC/XMIT, never downgraded to DVI=2)
		mock.dmubLog.clear();
		const HdmiWakeResult wake = hdmiTmdsWake(hw, out, saved);
		expect(wake.ok && wake.pixelClockSet && wake.encoderSetup && wake.phyEnabled &&
		       wake.streamUnblanked && wake.underflowFree && !wake.refusedFrl,
		       "hdmiTmdsWake reprograms PCLK, DIGENC, PHY, unblanks stream, and confirms zero underflows");
		expect(mock.dmubLog.size() == 3u &&
		       mock.dmubLog[0].dw[0] == kDmubHdrPclk &&
		       mock.dmubLog[0].dw[1] == 2970000u &&
		       mock.dmubLog[0].dw[2] == 0x00032016u &&
		       mock.dmubLog[0].dw[3] == 0x00000000u &&
		       mock.dmubLog[1].dw[0] == kDmubHdrDigEnc &&
		       mock.dmubLog[1].dw[1] == 0x04030F02u &&
		       mock.dmubLog[1].dw[2] == 29700u &&
		       mock.dmubLog[2].dw[0] == kDmubHdrXmit &&
		       mock.dmubLog[2].dw[1] == 0x04030102u &&
		       mock.dmubLog[2].dw[2] == 29700u &&
		       mock.dmubLog[2].dw[3] == 0x000C0403u,
		       "hdmiTmdsWake preserves HDMI mode=3 across SET_PIXEL_CLOCK -> DIGX_ENCODER_CONTROL -> DIG1_TRANSMITTER_CONTROL");
		expect((mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] & 0x37fu) == ((7u << 2) | 1u) &&
		       (mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FeEnCntl + db] & 1u) == 1u &&
		       (mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FeClkCntl + db] & 0x17u) == 0x13u &&
		       (mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0BeCntl + be] & (1u << (8u + out.dig))) != 0u &&
		       mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0HdmiControl + db] == 0x01000001u,
		       "hdmiTmdsWake clears stale FIFO_READ_START_LEVEL[6:5] and restores DIG FE/BE/HDMI/FIFO cleanly");
		expect(mock.deniedWrites == 0u && mock.hazardReads == 0u,
		       "hdmiTmdsWake touches zero denied registers and never reads ODM_MEM_PWR_CTRL2");

		// Injected OPTC0 underflow must fail hdmiTmdsWake cleanly.
		mock.injectUnderflow = true;
		mock.underflowOtg = 0u;
		const HdmiWakeResult ufWake = hdmiTmdsWake(hw, out, saved);
		expect(!ufWake.ok && !ufWake.underflowFree && ufWake.streamUnblanked,
		       "hdmiTmdsWake detects OPTC underflow and reports failure");
	}

	// ---- HDMI wake: above 340 MHz TMDS the fast wake is not enough (SCDC must be rewritten) ----
	{
		auto saved = [](uint32_t pclkKhz, uint8_t deepColorRatio, bool y420) {
			HdmiSavedState s {};
			s.valid = true;
			s.pixelClockKhz = pclkKhz;
			s.deepColorRatio = deepColorRatio;
			s.isYCbCr420 = y420;
			return s;
		};
		expect(hdmi_saved_tmds_khz(saved(297000u, 2u, false)) == 445500u &&
		       hdmi_saved_tmds_khz(saved(297000u, 1u, false)) == 371250u &&
		       hdmi_saved_tmds_khz(saved(594000u, 0u, true)) == 297000u,
		       "saved HDMI TMDS clock follows deep color and 4:2:0");
		expect(hdmi_wake_requires_full_retrain(saved(594000u, 0u, false)),
		       "594 MHz 8 bpc wake needs the full modeset");
		expect(!hdmi_wake_requires_full_retrain(saved(297000u, 0u, false)) &&
		       !hdmi_wake_requires_full_retrain(saved(340000u, 0u, false)),
		       "TMDS up to 340 MHz keeps the fast wake");
		expect(hdmi_wake_requires_full_retrain(saved(297000u, 2u, false)),
		       "297 MHz 12 bpc (445.5 MHz TMDS) wake needs the full modeset");
		expect(!hdmi_wake_requires_full_retrain(saved(594000u, 0u, true)),
		       "594 MHz 4:2:0 8 bpc (297 MHz TMDS) keeps the fast wake");
		expect(!hdmi_wake_requires_full_retrain(HdmiSavedState {}),
		       "no saved state asks for nothing: the fast wake refuses it by itself");
	}

	// ---- Primary DPMS OFF: ask first, touch second, undo every touch on failure ----
	{
		auto run = [](PrimaryOffResult gate, bool blankOk, std::string &log) {
			return run_primary_dpms_off(
			    [&]() { log += "gate "; return gate; },
			    [&]() { log += "quiesce "; },
			    [&]() { log += "blank "; return blankOk; },
			    [&]() { log += "restore "; });
		};
		std::string log;
		expect(run(PrimaryOffResult::Unsupported, true, log) == PrimaryOffResult::Unsupported &&
		       log == "gate ",
		       "an output that cannot be blanked (FRL) is refused with no side effects");
		log.clear();
		expect(run(PrimaryOffResult::Busy, true, log) == PrimaryOffResult::Busy && log == "gate ",
		       "a busy display lease at the gate leaves no side effects");
		log.clear();
		expect(run(PrimaryOffResult::Off, false, log) == PrimaryOffResult::Failed &&
		       log == "gate quiesce blank restore ",
		       "a failed blank is followed by a restore of what was quiesced");
		log.clear();
		expect(run(PrimaryOffResult::Off, true, log) == PrimaryOffResult::Off &&
		       log == "gate quiesce blank ",
		       "a successful blank restores nothing");
		expect(primary_dpms_off_gate(OutputKind::Dp) == PrimaryOffResult::Off &&
		       primary_dpms_off_gate(OutputKind::HdmiTmds) == PrimaryOffResult::Off &&
		       primary_dpms_off_gate(OutputKind::HdmiFrl) == PrimaryOffResult::Unsupported &&
		       primary_dpms_off_gate(OutputKind::Unknown) == PrimaryOffResult::Unsupported,
		       "only DP and HDMI TMDS pass the DPMS OFF gate");
	}

	// ---- Primary DPMS wake: a busy display lease never counts as lit ----
	{
		expect(primary_wake_needs_retrain(/*leaseHeld=*/false, /*needRetrain=*/false) &&
		       !primary_wake_needs_retrain(true, false) && primary_wake_needs_retrain(true, true),
		       "without the lease nothing was reprogrammed, so the full modeset is needed");
		expect(!primary_wake_is_lit(/*leaseHeld=*/false, /*needRetrain=*/false, /*retrainOk=*/false),
		       "lease busy and modeset failed: not lit");
		expect(primary_wake_is_lit(false, false, true) && primary_wake_is_lit(true, false, false) &&
		       primary_wake_is_lit(true, true, true) && !primary_wake_is_lit(true, true, false),
		       "lit only after the fast wake ran or the full modeset succeeded");

		expect(primary_wake_retry_due(true, false, false, false, true, true),
		       "a pending retry runs while the display is still wanted on");
		expect(!primary_wake_retry_due(false, false, false, false, true, true) &&
		       !primary_wake_retry_due(true, true, false, false, true, true) &&
		       !primary_wake_retry_due(true, false, true, false, true, true) &&
		       !primary_wake_retry_due(true, false, false, true, true, true) &&
		       !primary_wake_retry_due(true, false, false, false, false, true) &&
		       !primary_wake_retry_due(true, false, false, false, true, false),
		       "stop, sleep, blocked transitions, unplug and power off each cancel the retry");
	}

	// ---- HDMI 2.1 FRL fail-closed refusal (zero HPO / register / DMUB writes) ----
	{
		MockDpms mock;
		// Case A: HPO OTG_OUT_MUX == 2
		mock.initLiveHdmiTmds(/*otg=*/0u, /*dig=*/2u, /*link=*/2u, /*hpd=*/2u, /*pll=*/2u, /*digMode=*/3u, /*outMux=*/2u);
		const auto hw = mock.makeHw();
		rdna4aux::ActiveOutput frlOut = rdna4aux::detectOutputForOtg(hw.auxIo, 0u);
		mock.writeLog.clear();
		mock.dmubLog.clear();
		HdmiSavedState saved {};
		const OffResult frlMuxOff = hdmiTmdsOff(hw, frlOut, 594000u, &saved);
		expect(frlMuxOff.refusedFrl && frlMuxOff.kind == OutputKind::HdmiFrl &&
		       !frlMuxOff.streamBlanked && !frlMuxOff.phyDisabled && !saved.valid &&
		       mock.writeLog.empty() && mock.dmubLog.empty(),
		       "HDMI 2.1 FRL (OTG_OUT_MUX=2) fails closed with zero register or DMUB writes");

		// Case B: >600 MHz pixel clock (e.g. 4K@120 HDMI 2.1 FRL 1188 MHz) with DIO mux
		mock.initLiveHdmiTmds(/*otg=*/0u, /*dig=*/2u, /*link=*/2u, /*hpd=*/2u, /*pll=*/2u, /*digMode=*/3u, /*outMux=*/0u);
		mock.writeLog.clear();
		mock.dmubLog.clear();
		const OffResult frlClkOff = hdmiTmdsOff(hw, frlOut, 1188000u, &saved);
		expect(frlClkOff.refusedFrl && frlClkOff.kind == OutputKind::HdmiFrl &&
		       mock.writeLog.empty() && mock.dmubLog.empty(),
		       "HDMI 2.1 FRL (>600 MHz pclk) fails closed with zero register or DMUB writes");

		// Case C: Explicit FRL mode (digMode=6)
		frlOut.digMode = kDigModeHdmiFrl;
		expect(classify_output(frlOut, 0x00010001u, 297000u) == OutputKind::HdmiFrl &&
		       !can_hw_dpms(frlOut, 0x00010001u, 297000u),
		       "FRL digMode fails closed back to software blanking");
	}

	// ---- Secondary multi-OTG (OTG1..3) policy + primary OTG0 isolation ----
	{
		expect(plan_secondary_dpms(false, 2u, true, true, true, true, false, false).action ==
		       SecondaryDpmsAction::Refuse, "secondary DPMS refuses under garnet-dpms=0");
		expect(plan_secondary_dpms(true, 0u, true, true, true, true, false, false).action ==
		       SecondaryDpmsAction::Refuse, "secondary DPMS refuses primary OTG0");
		expect(plan_secondary_dpms(true, 4u, true, true, true, true, false, false).action ==
		       SecondaryDpmsAction::Refuse, "secondary DPMS refuses out-of-range OTG4");
		expect(plan_secondary_dpms(true, 2u, false, true, true, true, false, false).action ==
		       SecondaryDpmsAction::Refuse, "secondary DPMS refuses missing snapshot");
		expect(plan_secondary_dpms(true, 2u, true, true, false, true, false, false).action ==
		       SecondaryDpmsAction::Refuse, "secondary DPMS refuses unheld plane");
		expect(plan_secondary_dpms(true, 2u, true, true, true, true, true, true).action ==
		       SecondaryDpmsAction::Wake, "secondary DPMS allows Wake recovery");
		expect(plan_secondary_dpms(true, 2u, true, true, true, true, true, false).action ==
		       SecondaryDpmsAction::NoOp, "secondary DPMS deduplicates already-ON");
		expect(plan_secondary_dpms(true, 2u, true, true, true, true, false, true).action ==
		       SecondaryDpmsAction::NoOp, "secondary DPMS deduplicates already-OFF");
		expect(plan_secondary_dpms(true, 1u, true, true, true, true, false, false).action ==
		       SecondaryDpmsAction::Off, "secondary DPMS admits OTG1 OFF");
		expect(plan_secondary_dpms(true, 2u, true, true, true, true, false, false).action ==
		       SecondaryDpmsAction::Off, "secondary DPMS admits OTG2 OFF");

		// Live dual-head simulation: Primary DP on OTG0/DIG1 + Secondary HDMI TMDS on OTG2/DIG3/PHYD
		MockDpms mock;
		mock.initLiveDp(/*otg=*/0u, /*dig=*/1u, /*aux=*/1u);
		mock.initLiveHdmiTmds(/*otg=*/2u, /*dig=*/3u, /*link=*/3u, /*hpd=*/3u, /*pll=*/3u, /*digMode=*/2u);
		const auto hw = mock.makeHw();
		const rdna4aux::ActiveOutput secOut = rdna4aux::detectOutputForOtg(hw.auxIo, 2u);
		expect(secOut.found && !secOut.isDp && secOut.otg == 2u && secOut.dig == 3u &&
		       secOut.link == 3u && secOut.hpd == 3u,
		       "detectOutputForOtg finds secondary OTG2/DIG3 without confusing primary OTG0/DIG1");

		mock.writeLog.clear();
		mock.dmubLog.clear();
		HdmiSavedState secSaved {};
		const OffResult secOff = hdmiTmdsOff(hw, secOut, 241500u, &secSaved);
		const HdmiWakeResult secWake = hdmiTmdsWake(hw, secOut, secSaved);
		expect(secOff.streamBlanked && secOff.phyDisabled && secWake.ok,
		       "secondary OTG2 HDMI TMDS 1440p@60 completes full OFF + WAKE cycle");
		expect(mock.dmubLog.size() == 4u &&
		       mock.dmubLog[0].dw[1] == 0x04020003u &&
		       mock.dmubLog[1].dw[0] == kDmubHdrPclk && mock.dmubLog[1].dw[1] == 0x0024D998u &&
		       mock.dmubLog[1].dw[2] == 0x00022017u && mock.dmubLog[1].dw[3] == 0x00000002u &&
		       mock.dmubLog[2].dw[0] == kDmubHdrDigEnc && mock.dmubLog[2].dw[1] == 0x04020F03u &&
		       mock.dmubLog[2].dw[2] == 0x00005E56u &&
		       mock.dmubLog[3].dw[0] == kDmubHdrXmit && mock.dmubLog[3].dw[1] == 0x04020103u &&
		       mock.dmubLog[3].dw[2] == 0x00005E56u && mock.dmubLog[3].dw[3] == 0x000C0804u,
		       "secondary DVI/TMDS (digMode=2) emits exact mode=2 DMUB packets with digFeSel=1<<dig");
		// Verify ZERO writes hit primary OTG0/ODM0 (0x4f8a..0x5060) or primary DIG1/DP1 (0x564c..0x5770).
		expect(!mock.wroteRange(kSeg2 + rdna4modeset::kSeg2OptcInGlobal,
		                        kSeg2 + rdna4modeset::kSeg2OptcInGlobal + 0x0fu),
		       "secondary OTG2 DPMS never touches primary ODM0/OPTC0");
		expect(!mock.wroteRange(kSeg2 + rdna4modeset::kSeg2Otg0HTotal,
		                        kSeg2 + rdna4modeset::kSeg2Otg0PstateReg),
		       "secondary OTG2 DPMS never touches primary OTG0");
		expect(!mock.wroteRange(kSeg2 + rdna4modeset::kSeg2Dig0FeCntl + rdna4modeset::kSeg2DigStride,
		                        kSeg2 + rdna4modeset::kSeg2Dp0Gsp11Cntl + rdna4modeset::kSeg2DigStride),
		       "secondary OTG2 DPMS never touches primary DIG1/DP1");
		expect(mock.deniedWrites == 0u && mock.hazardReads == 0u,
		       "secondary OTG2 DPMS stays strictly within DCN41 allowlist and never touches ODM_MEM_PWR_CTRL2");

		// Live dual-head mixed DP secondary: Primary HDMI on OTG0/DIG0 + Secondary DP on OTG1/DIG2/AUX2
		MockDpms mix;
		mix.initLiveHdmiTmds(/*otg=*/0u, /*dig=*/0u, /*link=*/0u, /*hpd=*/0u, /*pll=*/0u, /*digMode=*/3u);
		mix.initLiveDp(/*otg=*/1u, /*dig=*/2u, /*aux=*/2u);
		const auto mhw = mix.makeHw();
		const rdna4aux::ActiveOutput secDp = rdna4aux::detectOutputForOtg(mhw.auxIo, 1u);
		expect(secDp.found && secDp.isDp && secDp.auxValid && secDp.otg == 1u && secDp.dig == 2u && secDp.aux == 2u,
		       "detectOutputForOtg finds secondary DP output on OTG1/DIG2/AUX2");
		mix.writeLog.clear();
		DpSavedState dpSaved {};
		const OffResult dpOff = dpStreamOff(mhw, secDp, &dpSaved);
		expect(dpOff.streamBlanked && dpOff.phyDisabled && dpOff.sinkD3Written &&
		       dpSaved.valid && dpSaved.linkRate == 0x14u && dpSaved.laneCount == 4u,
		       "secondary DP stream off saves live DPCD rate/lanes and blanks cleanly");
		const auto padHw = mix.makePadHw();
		const DpWakeResult dpWake = dpStreamWake(mhw, secDp, &padHw, dpSaved);
		expect(dpWake.ok && dpWake.auxPadRestored && dpWake.sinkD0Written &&
		       dpWake.linkTrained && dpWake.streamUnblanked && dpWake.underflowFree,
		       "secondary DP stream wake retrains link, unblanks stream, and confirms zero OPTC1 underflows");
		expect(!mix.wroteRange(kSeg2 + rdna4modeset::kSeg2OptcInGlobal,
		                       kSeg2 + rdna4modeset::kSeg2OptcInGlobal + 0x0fu) &&
		       !mix.wroteRange(kSeg2 + rdna4modeset::kSeg2Dig0FeCntl,
		                       kSeg2 + rdna4modeset::kSeg2Dp0Gsp11Cntl),
		       "secondary DP OTG1 DPMS never touches primary OTG0/ODM0/DIG0");
		expect(mix.deniedWrites == 0u && mix.hazardReads == 0u,
		       "secondary DP OTG1 DPMS stays strictly within DCN41 allowlist");
	}

	// Non-OTG0 primary: when primary display is on OTG1, secondary DPMS on OTG0 is admitted
	// and secondary DPMS on OTG1 is refused.
	{
		const SecondaryDpmsPlan allowOtg0 = plan_secondary_dpms(
		    /*dpmsAllowed=*/true, /*otg=*/0u, /*snapValid=*/true, /*devOk=*/true,
		    /*held=*/true, /*pinned=*/true,
		    /*wantOn=*/false, /*currentlyOff=*/false, /*primaryOtg=*/1u);
		expect(allowOtg0.action == SecondaryDpmsAction::Off,
		       "secondary DPMS admits OTG0 when primary display is on OTG1");
		const SecondaryDpmsPlan refuseOtg1 = plan_secondary_dpms(
		    /*dpmsAllowed=*/true, /*otg=*/1u, /*snapValid=*/true, /*devOk=*/true,
		    /*held=*/true, /*pinned=*/true,
		    /*wantOn=*/false, /*currentlyOff=*/false, /*primaryOtg=*/1u);
		expect(refuseOtg1.action == SecondaryDpmsAction::Refuse,
		       "secondary DPMS refuses active primary OTG1");
	}

	// ---- DP 2.0/2.1 UHBR HPO DP (OTG_OUT_MUX=2) classification & DMUB PHY command builder ----
	{
		rdna4aux::ActiveOutput hpoOut {};
		hpoOut.found = true; hpoOut.isDp = true; hpoOut.isHpo = true;
		hpoOut.outMux = kOtgOutMuxHpoDp; hpoOut.otg = 0u;
		hpoOut.hpoStreamEnc = 0u; hpoOut.hpoLinkEnc = 1u;
		hpoOut.dig = 0u; hpoOut.link = 1u; hpoOut.digMode = 5u;
		hpoOut.hpd = 1u; hpoOut.aux = 1u; hpoOut.auxValid = true;
		const uint32_t otgCtrlHpo = (kOtgOutMuxHpoDp << kOtgOutMuxShift) | 1u;
		expect(classify_output(hpoOut, otgCtrlHpo, 1408000u) == OutputKind::Dp &&
		       can_hw_dpms(hpoOut, otgCtrlHpo, 1408000u),
		       "HPO DP (OTG_OUT_MUX=2, isDp=true) is classified as DP and admitted for HW DPMS");

		// UHBR10 / UHBR13.5 / UHBR20 DMUB transmitter control: digmode=5, 0-based hpoInstance,
		// symclk_10khz is a tenth of the lane bit rate for 128b/132b too: 100000 / 135000 / 200000.
		const uint8_t uhbrCodes[3] = {
			rdna4aux::kDpLinkRateUhbr10,
			rdna4aux::kDpLinkRateUhbr13_5,
			rdna4aux::kDpLinkRateUhbr20,
		};
		const uint32_t wantSym[3] = { 100000u, 135000u, 200000u };
		for (uint32_t i = 0u; i < 3u; ++i) {
			DmubCmd en {};
			expect(build_phy_control_cmd(&en, hpoOut, 1u, uhbrCodes[i], 4u, 0u, 0u),
			       "UHBR DMUB PHY enable command builds cleanly");
			expect((en.dw[1] & 0xFFu) == 1u && ((en.dw[1] >> 8) & 0xFFu) == 1u &&
			       ((en.dw[1] >> 16) & 0xFFu) == 5u && ((en.dw[1] >> 24) & 0xFFu) == 4u &&
			       en.dw[2] == wantSym[i] &&
			       ((en.dw[3] >> 16) & 0xFFu) == kConnObjIdDp &&
			       ((en.dw[3] >> 24) & 0xFFu) == 1u && // 0-based hpoLinkEnc=1
			       en.dw[4] == 0u,
			       "UHBR DMUB PHY enable encodes phy=1, mode=5, lanes=4, rate/10 symclk, 0-based hpoInstance, zero txffe");
		}
		// TX FFE preset (action=3): parameterized across lane counts {1,2,4} and rates {UHBR10,13.5,20};
		// packs preset[3:0] in mode_laneset, rate/10 symclk in dw[2], and lane bitmask in payload[12] (dw[4]).
		const uint8_t laneCounts[3] = { 1u, 2u, 4u };
		const uint8_t wantLaneSel[3] = { 0x01u, 0x03u, 0x0fu };
		for (uint32_t ri = 0u; ri < 3u; ++ri) {
			for (uint32_t li = 0u; li < 3u; ++li) {
				const uint8_t preset = static_cast<uint8_t>((ri * 5u + li * 3u + 1u) & 0x0fu);
				DmubCmd ffe {};
				expect(build_phy_control_cmd(&ffe, hpoOut, 3u, uhbrCodes[ri], laneCounts[li], preset, 0u),
				       "UHBR TX FFE drive command builds cleanly");
				expect(((ffe.dw[1] >> 8) & 0xFFu) == 0x0Bu &&
				       ((ffe.dw[1] >> 16) & 0xFFu) == preset &&
				       ((ffe.dw[1] >> 24) & 0xFFu) == laneCounts[li] &&
				       ffe.dw[2] == wantSym[ri] &&
				       ((ffe.dw[3] >> 24) & 0xFFu) == 1u &&
				       (ffe.dw[4] & 0xFFu) == wantLaneSel[li],
				       "UHBR TX FFE action=3 packs preset, rate/10 symclk, hpoInstance, and txffe_lane_sel");
			}
		}
		// 8b/10b DP rates retain rate_kbps / 100 symbol clock and txffe_lane_sel == 0.
		const uint8_t dp8bCodes[4] = { 0x06u, 0x0au, 0x14u, 0x1eu };
		const uint32_t want8bSym[4] = { 16200u, 27000u, 54000u, 81000u };
		rdna4aux::ActiveOutput dioOut = hpoOut;
		dioOut.isHpo = false;
		dioOut.outMux = kOtgOutMuxDio;
		for (uint32_t i = 0u; i < 4u; ++i) {
			DmubCmd cmd {};
			expect(build_phy_control_cmd(&cmd, dioOut, 1u, dp8bCodes[i], 4u, 0u, 0u) &&
			       cmd.dw[2] == want8bSym[i] && cmd.dw[4] == 0u,
			       "8b/10b DP PHY enable preserves rate/100 symclk and zero txffe_lane_sel");
		}

		// HPO DP stream off blanks DP_SYM32_ENC_VID_STREAM_CONTROL and disables PHY cleanly.
		MockDpms mock;
		mock.initLiveDp(0u, 0u, 1u);
		const uint32_t seOff = hpoOut.hpoStreamEnc * rdna4uhbr::kSeg2HpoStride;
		const uint32_t leOff = hpoOut.hpoLinkEnc * rdna4uhbr::kSeg2HpoStride;
		mock.regs[kSeg2 + rdna4modeset::kSeg2Otg0Control] = otgCtrlHpo;
		mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidStream + seOff] = 0x00010001u;
		mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0Control + seOff] = 0x00000001u;
		mock.regs[kSeg2 + rdna4uhbr::kSeg2DpDphySym320Control + leOff] = 0x00000007u;
		mock.dpcd[0x0100u] = rdna4aux::kDpLinkRateUhbr20;
		mock.dpcd[0x0101u] = 0x84u;
		DpSavedState saved {};
		const OffResult off = dpStreamOff(mock.makeHw(), hpoOut, &saved);
		expect(off.streamBlanked && off.phyDisabled && off.sinkD3Written &&
		       saved.valid && saved.linkRate == rdna4aux::kDpLinkRateUhbr20 && saved.laneCount == 4u,
		       "HPO DP dpStreamOff blanks DP_SYM32_ENC stream, disables PHY, and writes D3");
		expect((mock.regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidStream + seOff] & 1u) == 0u,
		       "HPO DP_SYM32_ENC_VID_STREAM_CONTROL enable cleared on dpStreamOff");
		expect(mock.deniedWrites == 0u && mock.hazardReads == 0u,
		       "HPO DP dpStreamOff stays strictly within DCN41 allowlist");
	}

	// ---- DP wake DSC full-retrain policy & DIO FIFO/steer-FIFO unblank sequence ----
	{
		expect(dp_wake_requires_full_retrain(true),
		       "DSC-active DP stream wake routes to full retrain after DPCD D3 -> D0");
		expect(!dp_wake_requires_full_retrain(false),
		       "uncompressed DP stream wake uses fast dpStreamWake path");

		MockDpms mock;
		mock.initLiveDp(/*otg=*/0u, /*dig=*/1u, /*aux=*/1u);
		const uint32_t db = 1u * rdna4modeset::kSeg2DigStride;
		// Simulate high-pixel-clock 2 px/cycle DIG FIFO setting + sticky OPTC underflow prior to wake.
		mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db] = (1u << 8) | (7u << 2) | 1u;
		mock.regs[kSeg2 + rdna4modeset::kSeg2OptcInGlobal] = 0x00000400u;
		const auto hw = mock.makeHw();
		const auto padHw = mock.makePadHw();
		const rdna4aux::ActiveOutput out = rdna4aux::detectOutputForOtg(hw.auxIo, 0u);
		DpSavedState saved {};
		const OffResult off = dpStreamOff(hw, out, &saved);
		expect(off.streamBlanked && off.phyDisabled && off.sinkD3Written && saved.valid,
		       "DP primary stream off saves link state cleanly");
		const DpWakeResult wake = dpStreamWake(hw, out, &padHw, saved);
		expect(wake.ok && wake.streamUnblanked && wake.underflowFree,
		       "DP primary dpStreamWake resets steer/DIG FIFOs, unblanks stream, and clears sticky underflow");
		const uint32_t steer = mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0SteerFifo + db];
		const uint32_t fifo = mock.regs[kSeg2 + rdna4modeset::kSeg2Dig0FifoCtrl0 + db];
		const uint32_t vid = mock.regs[kSeg2 + rdna4modeset::kSeg2Dp0VidStreamCntl + db];
		const uint32_t optc = mock.regs[kSeg2 + rdna4modeset::kSeg2OptcInGlobal];
		expect((steer & 3u) == 1u,
		       "dpStreamWake leaves DP_STEER_FIFO enabled with reset deasserted");
		expect((fifo & ((3u << 8) | 3u)) == ((1u << 8) | 1u),
		       "dpStreamWake resets and enables DIG_FIFO_CTRL0 while preserving PIXEL_PER_CYCLE [9:8]");
		expect((vid & 0x10301u) == 0x10201u,
		       "dpStreamWake enables DP_VID_STREAM_CNTL with DIS_DEFER=2 and active status");
		expect((optc & (0x2400u | (1u << 12) | 1u)) == 0u,
		       "verify_optc_no_underflow pulses and releases bit 12 clear without touching bit 0 soft reset");
		expect(mock.deniedWrites == 0u && mock.hazardReads == 0u,
		       "DP primary dpStreamWake stays strictly within DCN41 allowlist");
	}

	// ---- MMIO 0xFFFFFFFF link-loss immediate poll exit (zero spin delays) ----
	for (uint32_t dig = 0u; dig < 4u; ++dig) {
		const uint32_t otg = (dig + 1u) & 3u;
		const uint32_t db = dig * rdna4modeset::kSeg2DigStride;
		const uint32_t ob = otg * rdna4modeset::kSeg2OtgStride;

		struct LossHw {
			uint32_t vidOff;
			uint32_t fifoOff;
			uint32_t otgOff;
			uint32_t feClkOff;
			uint32_t vidReads { 0u };
			uint32_t fifoReads { 0u };
			uint32_t pollTenUsDelays { 0u };
		} loss {
			rdna4modeset::kSeg2Dp0VidStreamCntl + db,
			rdna4modeset::kSeg2Dig0FifoCtrl0 + db,
			rdna4modeset::kSeg2Otg0Control + ob,
			rdna4modeset::kSeg2Dig0FeClkCntl + db,
		};

		rdna4modeset::Hw hw {};
		hw.cookie = &loss;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *st = static_cast<LossHw *>(c);
			if (seg == 2u && off == st->vidOff) {
				return (st->vidReads++ == 0u) ? 0x00010201u : 0xffffffffu;
			}
			if (seg == 2u && off == st->fifoOff) {
				return (st->fifoReads++ < 2u) ? ((7u << 2) | 1u) : 0xffffffffu;
			}
			if (seg == 2u && off == st->otgOff) return 0x00010001u;
			if (seg == 2u && off == st->feClkOff) return (3u) | 0x10u | (1u << 11);
			return 0u;
		};
		hw.wrSeg = [](void *, uint32_t, uint32_t, uint32_t) -> bool { return true; };
		hw.delayUs = [](void *c, uint32_t us) {
			if (us == 10u) ++static_cast<LossHw *>(c)->pollTenUsDelays;
		};
		hw.dmubSubmit = [](void *, const uint32_t[16]) -> bool { return true; };

		rdna4aux::ActiveOutput dpOut {};
		dpOut.found = true;
		dpOut.isDp = true;
		dpOut.otg = otg;
		dpOut.dig = dig;
		dpOut.link = dig;
		const OffResult offRes = dpStreamOff(hw, dpOut, nullptr);
		expect(!offRes.streamBlanked && loss.pollTenUsDelays == 0u,
		       "dpStreamOff exits DP_VID_STREAM_CNTL poll immediately on 0xFFFFFFFF without 10us spin");

		rdna4aux::ActiveOutput hdmiOut {};
		hdmiOut.found = true;
		hdmiOut.isDp = false;
		hdmiOut.otg = otg;
		hdmiOut.dig = dig;
		hdmiOut.link = dig;
		hdmiOut.hpd = dig;
		hdmiOut.digMode = kDigModeHdmiTmds;
		HdmiSavedState hSaved {};
		hSaved.valid = true;
		hSaved.pllIdx = static_cast<uint8_t>(dig);
		hSaved.digMode = kDigModeHdmiTmds;
		hSaved.pixelClockKhz = 148500u;
		loss.pollTenUsDelays = 0u;
		const HdmiWakeResult hWake = hdmiTmdsWake(hw, hdmiOut, hSaved);
		expect(!hWake.ok && !hWake.streamUnblanked && loss.pollTenUsDelays == 0u,
		       "hdmiTmdsWake exits DIG_FIFO_CTRL0 reset poll immediately on 0xFFFFFFFF without 10us spin");
	}

	std::printf("dcn41_dpms_test: %d checks, %d failed\n", gChecks, gFail);
	return gFail ? 1 : 0;
}
