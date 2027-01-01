// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host unit and simulated-DCN4.01 tests for secondary DisplayPort 8b/10b + 128b/132b UHBR,
// DSC 1.2a (single-engine + detached-plane 2:1 ODM Dual-DSC), dual-HPO coexistence,
// 128b/132b IRQ_HPD link checks, and DPMS D3 link sleep/wake.

#include "dcn/dcn41_sec_dp_pure.h"
#include "dcn/dcn41_hpd_pure.h"
#include "dcn41_allow.h"
#include "dcn41_dmub.h"

#include <memory>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>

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

rdna4edidmodes::DetailedTiming makeTiming(uint32_t w, uint32_t h, uint32_t hBlank, uint32_t vBlank,
                                          uint64_t pclkHz) {
	rdna4edidmodes::DetailedTiming t {};
	t.width = static_cast<uint16_t>(w);
	t.height = static_cast<uint16_t>(h);
	t.hBlank = static_cast<uint16_t>(hBlank);
	t.vBlank = static_cast<uint16_t>(vBlank);
	t.hSyncOffset = 48u;
	t.hSyncWidth = 32u;
	t.vSyncOffset = 3u;
	t.vSyncWidth = 5u;
	t.pixelClockHz = pclkHz;
	t.hPositive = true;
	t.vPositive = false;
	return t;
}

rdna4aux::DpcdCaps makeSecUhbrDpcd(uint8_t uhbrMask = 0x07u, bool dsc = true, bool eightSlices = true) {
	rdna4aux::DpcdCaps d {};
	d.valid = true;
	d.dpcdRev = 0x14u;
	d.maxLinkRate = 0x1eu;
	d.maxLaneCount = 4u;
	d.enhancedFraming = true;
	d.tps3Supported = true;
	d.tps4Supported = true;
	d.maxDownspread = 0x01u;
	d.codingCap = 0x03u;
	d.trainingAuxRdInt = 0x00u;
	d.extCapPresent = (uhbrMask != 0u);
	d.extDpcdRev = 0x14u;
	d.extMaxLinkRate = 0x1eu;
	d.extMaxLaneCountRaw = 0xc4u;
	d.extMaxLaneCount = 4u;
	d.uhbrValid = (uhbrMask != 0u);
	d.uhbrRates = uhbrMask;
	d.uhbrAuxRdInt = 0x80u;
	d.fecCap = 0x01u;
	d.dscSupported = dsc;
	if (dsc) {
		d.dscRev = 0x21u;
		d.dscRcBufBlkSize = 0x01u;
		d.dscRcBufSize = 0x18u;
		d.dscSliceCap1 = static_cast<uint8_t>(0x0bu | (eightSlices ? 0x20u : 0x00u)); // 1,2,4,(8) slices
		d.dscLineBufDepth = 0x04u;
		d.dscBlockPred = 0x01u;
		d.dscColorFormatCap = 0x01u;
		d.dscColorDepthCap = 0x0eu;
		d.dscPeakThroughput0 = 0x0au;
		d.dscMaxSliceWidth = 0x08u; // 2560 px
		d.dscMinBppInc = 0x03u;     // 1/16 bpp
	}
	return d;
}

void buildEdidWithDisplayIdType1(uint8_t edid[256], const rdna4edidmodes::DetailedTiming &t) {
	memset(edid, 0, 256u);
	static constexpr uint8_t kHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
	memcpy(edid, kHdr, sizeof(kHdr));
	edid[18] = 1u;
	edid[19] = 4u;
	edid[20] = 0xa5u; // Digital DP, 10 bpc
	edid[126] = 1u;   // 1 extension block
	uint8_t sum0 = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum0 = static_cast<uint8_t>(sum0 + edid[i]);
	edid[127] = static_cast<uint8_t>(0u - sum0);

	uint8_t *ext = edid + 128u;
	ext[0] = 0x70u; // DisplayID extension tag
	ext[1] = 0x13u; // DisplayID v1.3
	ext[2] = 23u;   // 3-byte data block header + 20-byte Type I detailed timing
	ext[5] = 0x03u; // Type I Detailed Timing Data Block
	ext[6] = 0x00u;
	ext[7] = 20u;
	uint8_t *e = ext + 8u;
	const uint32_t pclkUnits = static_cast<uint32_t>((t.pixelClockHz / 10000ULL) - 1ULL);
	e[0] = static_cast<uint8_t>(pclkUnits & 0xffu);
	e[1] = static_cast<uint8_t>((pclkUnits >> 8) & 0xffu);
	e[2] = static_cast<uint8_t>((pclkUnits >> 16) & 0xffu);
	e[3] = 0x80u; // Preferred progressive mono timing
	auto putLe16 = [](uint8_t *dst, uint16_t v) {
		dst[0] = static_cast<uint8_t>(v & 0xffu);
		dst[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
	};
	putLe16(e + 4, static_cast<uint16_t>(t.width - 1u));
	putLe16(e + 6, static_cast<uint16_t>(t.hBlank - 1u));
	putLe16(e + 8, static_cast<uint16_t>((t.hSyncOffset - 1u) | (t.hPositive ? 0x8000u : 0u)));
	putLe16(e + 10, static_cast<uint16_t>(t.hSyncWidth - 1u));
	putLe16(e + 12, static_cast<uint16_t>(t.height - 1u));
	putLe16(e + 14, static_cast<uint16_t>(t.vBlank - 1u));
	putLe16(e + 16, static_cast<uint16_t>((t.vSyncOffset - 1u) | (t.vPositive ? 0x8000u : 0u)));
	putLe16(e + 18, static_cast<uint16_t>(t.vSyncWidth - 1u));
	uint8_t inner = 0u;
	for (size_t i = 1u; i < 28u; ++i) inner = static_cast<uint8_t>(inner + ext[i]);
	ext[28] = static_cast<uint8_t>(0u - inner);
	uint8_t sum1 = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum1 = static_cast<uint8_t>(sum1 + ext[i]);
	ext[127] = static_cast<uint8_t>(0u - sum1);
}

struct MultiHeadMockDcn {
	std::unordered_map<uint32_t, uint32_t> regs;
	std::unordered_map<uint32_t, uint8_t> dpcd[4];

	uint64_t nowUs = 1000000ULL;
	uint32_t frameCount[4] = { 100u, 100u, 100u, 100u };
	uint32_t deniedWrites = 0u;
	uint32_t stoppedClockAccesses = 0u;
	uint32_t phyD32Mask = 0u; // bit p = PHY p running in 128b/132b mode
	uint32_t dphyStatus[4] {};
	uint32_t dphyStopReads[4] {};

	bool failUhbrRatesMask = false;
	uint8_t failUhbrCode = 0u;

	uint8_t auxTx[4][20] {};
	uint32_t auxTxIdx[4] {};
	uint8_t auxRx[4][20] {};
	uint32_t auxRxLen[4] {};
	uint32_t auxRxIdx[4] {};
	uint32_t auxSw[4] {};
	uint32_t auxSts[4] {};
	uint32_t hpoVpg[4][15][9] {};
	uint32_t hpoVpgIdx[4] {};

	void initPrimaryUhbrOnOtg0Phy1() {
		regs.clear();
		for (uint32_t a = 0u; a < 4u; ++a) dpcd[a].clear();
		deniedWrites = 0u;
		stoppedClockAccesses = 0u;
		phyD32Mask = (1u << 1); // PHY1 running primary UHBR13.5
		memset(dphyStatus, 0, sizeof(dphyStatus));
		memset(dphyStopReads, 0, sizeof(dphyStopReads));
		dphyStatus[1] = 1u;

		// Primary OTG0 -> HPO SE0 -> HPO LE1 -> PHY1 (non-identity board routing)
		regs[kSeg3 + rdna4uhbr::kSeg3HpoTopClkCntl] = rdna4uhbr::kHpoTopClkUngateMask;
		regs[kSeg3 + rdna4uhbr::kSeg3HpoTopHwCntl]  = 1u;
		regs[kSeg3 + rdna4uhbr::kSeg3DpStreamMapper0 + 0u] = 1u;

		regs[kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl]      = 4u; // DTBCLK_P0 enabled on DPREFCLK
		regs[kSeg1 + rdna4uhbr::kSeg1DpstreamclkCntl]  = 0x00000008u; // DPSTREAMCLK0 -> DTBCLK_P0
		regs[kSeg1 + rdna4uhbr::kSeg1Symclk32SeCntl]   = 0x00000009u; // SE0 -> PHYD32CLK1 (src=1, en=1)
		regs[kSeg1 + rdna4uhbr::kSeg1Symclk32LeCntl]   = 0x00000090u; // LE1 -> PHYD32CLK1 (src=1, en=1)
		regs[kSeg2 + rdna4uhbr::kSeg2PhyASymclkCntl + 1u] = 0x21u;

		regs[kSeg2 + rdna4modeset::kSeg2Otg0ClkCtrl] = 0x00000103u;
		regs[kSeg2 + rdna4det::kSeg2Otg0Control]     = (rdna4uhbr::kOtgOutMuxHpoDp << 20) | 0x00010001u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0HTotal]  = 3999u;
		regs[kSeg2 + rdna4modeset::kSeg2Otg0VTotal]  = 2221u;
		regs[kSeg1 + rdna4modeset::kSeg1DpDto0Phase] = 594000000u;
		regs[kSeg1 + rdna4modeset::kSeg1DpDto0Modulo] = 720000000u;

		regs[kSeg2 + rdna4uhbr::kSeg2DpStreamEnc0ClkCntl]  = 1u;
		regs[kSeg2 + rdna4uhbr::kSeg2DpStreamEnc0InputMux] = 0u;
		regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0Control]   = 1u;
		regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0PixFmt]    = (2u << 8); // 10 bpc uncompressed
		regs[kSeg2 + rdna4uhbr::kSeg2DpSym32Enc0VidStream] = 0x101u;
		regs[kSeg2 + rdna4uhbr::kSeg2DpLinkEnc0ClkCntl + rdna4uhbr::kSeg2HpoStride]   = 0x11u;
		regs[kSeg2 + rdna4uhbr::kSeg2DpDphySym320Control + rdna4uhbr::kSeg2HpoStride] = 0x0325u;

		for (uint32_t p = 0u; p < 4u; ++p) {
			regs[kSeg2 + rdna4aux::kHpdStatus0 + p * rdna4aux::kHpdStride] = 0x00000012u;
			const uint32_t ab = kSeg2 + rdna4aux::kAuxBase0 + p * rdna4aux::kAuxStride;
			regs[ab + rdna4aux::kAuxRegControl] = 0x00000001u | (p << 20);
			regs[ab + rdna4aux::kAuxRegArb]     = 0x00010004u;
			dpcd[p][0x0000u] = 0x14u;
			dpcd[p][0x0001u] = 0x1eu;
			dpcd[p][0x0002u] = 0xc4u;
			dpcd[p][0x0003u] = 0x41u;
			dpcd[p][0x0006u] = 0x03u;
			dpcd[p][0x000du] = 0x00u;
			dpcd[p][0x000eu] = 0x80u; // Extended receiver capability field present
			dpcd[p][0x0060u] = 0x01u; // DSC 1.2 supported
			dpcd[p][0x0061u] = 0x21u;
			dpcd[p][0x0062u] = 0x01u;
			dpcd[p][0x0063u] = 0x18u;
			dpcd[p][0x0064u] = 0x1bu;
			dpcd[p][0x0065u] = 0x04u;
			dpcd[p][0x0066u] = 0x01u;
			dpcd[p][0x0069u] = 0x01u;
			dpcd[p][0x006au] = 0x0eu;
			dpcd[p][0x006bu] = 0x0au;
			dpcd[p][0x006cu] = 0x08u;
			dpcd[p][0x006fu] = 0x03u;
			dpcd[p][0x0090u] = 0x01u; // FEC capable
			dpcd[p][0x0600u] = 0x01u; // D0
			dpcd[p][0x2200u] = 0x14u;
			dpcd[p][0x2201u] = 0x1eu;
			dpcd[p][0x2202u] = 0xc4u;
			dpcd[p][0x2206u] = 0x03u;
			dpcd[p][0x2215u] = 0x07u; // UHBR10 | UHBR13.5 | UHBR20
			dpcd[p][0x2216u] = 0x80u;
			dpcd[p][0x2217u] = 0x03u; // UHBR20-capable cable
			dpcd[p][0x0206u] = 0x22u;
			dpcd[p][0x0207u] = 0x22u;
		}
	}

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
		if (!clkCntl && (sym & 8u) != 0u && ((phyD32Mask & (1u << (sym & 7u))) == 0u)) {
			++stoppedClockAccesses;
		}
		if (linkSide) return;
		const uint32_t dps = regs[kSeg1 + rdna4uhbr::kSeg1DpstreamclkCntl] >> field;
		if ((dps & 8u) == 0u) return;
		const uint32_t dtb = regs[kSeg1 + rdna4uhbr::kSeg1DtbclkPCntl] >> ((dps & 7u) * 3u);
		if ((dtb & 7u) != 4u) ++stoppedClockAccesses;
	}

	void handleAuxGo(uint32_t a, uint32_t swVal) {
		const uint32_t numBytes = (swVal >> 16) & 0x1fu;
		auxRxLen[a] = 0u;
		auxRxIdx[a] = 0u;
		if (numBytes < 3u) {
			auxSts[a] = 0x100u;
			return;
		}
		const uint8_t cmd = (auxTx[a][0] >> 4) & 0x0fu;
		const uint32_t addr = (static_cast<uint32_t>(auxTx[a][0] & 0x0fu) << 16) |
		                      (static_cast<uint32_t>(auxTx[a][1]) << 8) | auxTx[a][2];
		const uint32_t len = (numBytes >= 4u) ? (static_cast<uint32_t>(auxTx[a][3]) + 1u) : 0u;
		if (cmd == 0x8u) {
			for (uint32_t i = 0u; i < len && (4u + i) < 20u; ++i) {
				const uint32_t curAddr = addr + i;
				const uint8_t v = auxTx[a][4u + i];
				if (curAddr == 0x0600u && v == 0x02u) {
					// Real DP sinks reset volatile DSC enable (0x0160) when entering D3 sleep.
					dpcd[a][0x0160u] = 0u;
				}
				if (dpcd[a][0x0600u] == 0x02u && curAddr != 0x0600u) continue;
				dpcd[a][curAddr] = v;
			}
			if (addr <= 0x01c2u && addr + len > 0x01c0u) {
				dpcd[a][0x02c0u] = 0x03u;
			}
			if (addr == 0x02c0u && (dpcd[a][0x02c0u] & 1u) != 0u) {
				dpcd[a][0x02c0u] = 0x00u;
			}
			if (addr <= 0x0102u && addr + len > 0x0102u) {
				const uint8_t pat = dpcd[a][0x0102u] & 0x0fu;
				const bool is128 = (dpcd[a][0x0108u] == 0x02u);
				const bool shouldFail = is128 &&
				                        (failUhbrRatesMask ||
				                         (failUhbrCode != 0u && dpcd[a][0x0100u] == failUhbrCode));
				if (is128) {
					if (pat == 0x01u) {
						dpcd[a][0x0202u] = 0u;
						dpcd[a][0x0203u] = 0u;
						dpcd[a][0x0204u] = 0u;
						dpcd[a][0x0205u] = 0x08u;
					} else if (pat == 0x02u) {
						dpcd[a][0x0202u] = shouldFail ? 0x00u : 0x22u;
						dpcd[a][0x0203u] = shouldFail ? 0x00u : 0x22u;
						dpcd[a][0x0204u] = shouldFail ? 0x10u : 0x04u;
					} else if (pat == 0x03u) {
						dpcd[a][0x0202u] = shouldFail ? 0x00u : 0x66u;
						dpcd[a][0x0203u] = shouldFail ? 0x00u : 0x66u;
						dpcd[a][0x0204u] = shouldFail ? 0x10u : 0x0cu;
					} else if (pat == 0x00u) {
						dpcd[a][0x0205u] = 0x00u;
					}
				} else {
					if (pat == 1u) {
						dpcd[a][0x0202u] = 0x11u;
						dpcd[a][0x0203u] = 0x11u;
						dpcd[a][0x0204u] = 0x00u;
					} else if (pat == 2u || pat == 3u || pat == 7u) {
						dpcd[a][0x0202u] = 0x77u;
						dpcd[a][0x0203u] = 0x77u;
						dpcd[a][0x0204u] = 0x01u;
					}
				}
			}
			auxRx[a][0] = 0x00u;
			auxRxLen[a] = 1u;
		} else if (cmd == 0x9u) {
			auxRx[a][0] = 0x00u;
			for (uint32_t i = 0u; i < len && (1u + i) < 20u; ++i) {
				auxRx[a][1u + i] = dpcd[a].count(addr + i) ? dpcd[a][addr + i] : 0u;
			}
			auxRxLen[a] = 1u + len;
		} else {
			auxRx[a][0] = 0x10u;
			auxRxLen[a] = 1u;
		}
		auxSts[a] = 0x1u | ((auxRxLen[a] & 0x1fu) << 24);
	}

	uint32_t rdSeg(uint32_t seg, uint32_t off) {
		const uint32_t absDw = segBase(seg) + off;
		checkHpoClock(seg, off);
		if (seg == 2u) {
			for (uint32_t p = 0u; p < 4u; ++p) {
				// Domain PG status: Domain{0..3} (HUBP/DPP) and Domain{16..19} (DSC0..3) powered on.
				if (off == rdna4hdmiauto::kSeg2Domain0PgStatus + p * 2u ||
				    off == rdna4modeset::kSeg2Domain16PgStat + p * 2u) {
					return 0u;
				}
				if (off == rdna4modeset::kSeg2Otg0ClkCtrl + p * rdna4modeset::kSeg2OtgStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 1u) ? (cur | (1u << 8)) : (cur & ~(1u << 8));
				}
				if (off == rdna4modeset::kSeg2OptcInClkCtrl + p * rdna4modeset::kSeg2OdmStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 3u) ? (cur | 4u | (1u << 16)) : (cur & ~(4u | (1u << 16)));
				}
				if (off == rdna4det::kSeg2Otg0Control + p * rdna4modeset::kSeg2OtgStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 1u) ? (cur | (1u << 16)) : (cur & ~(1u << 16));
				}
				if (off == rdna4modeset::kSeg2Otg0MasterLock + p * rdna4modeset::kSeg2OtgStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 1u) ? (cur | (1u << 8)) : cur;
				}
				if (off == rdna4modeset::kSeg2Otg0StatusFrame + p * rdna4modeset::kSeg2OtgStride) {
					return frameCount[p];
				}
				if (off == rdna4modeset::kSeg2Dig0FifoCtrl0 + p * rdna4modeset::kSeg2DigStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 2u) ? (cur | (1u << 20)) : (cur & ~(1u << 20));
				}
				if (off == rdna4uhbr::kSeg2DpLinkEnc0ClkCntl + p * rdna4uhbr::kSeg2HpoStride) {
					const uint32_t sym = regs[kSeg1 + rdna4uhbr::kSeg1Symclk32LeCntl] >> (p * 4u);
					const bool runs = (sym & 8u) == 0u || ((phyD32Mask & (1u << (sym & 7u))) != 0u);
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & ~0x10u) | (((cur & 1u) != 0u && runs) ? 0x10u : 0u);
				}
				if (off == rdna4uhbr::kSeg2DpDphySym320SatUpdate + p * rdna4uhbr::kSeg2HpoStride) {
					uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					cur &= ~3u;
					regs[absDw] = cur;
					return cur;
				}
				if (off == rdna4uhbr::kSeg2DpDphySym320Status + p * rdna4uhbr::kSeg2HpoStride) {
					if (dphyStopReads[p] != 0u && --dphyStopReads[p] == 0u) dphyStatus[p] &= ~1u;
					return (regs.count(absDw) ? regs[absDw] : 0u) | dphyStatus[p];
				}
				if (off == rdna4uhbr::kSeg2Vpg5MemPwr + p * rdna4uhbr::kSeg2HpoStride) {
					return regs.count(absDw) ? (regs[absDw] & ~0x300u) : 0u;
				}
				if (off == rdna4modeset::kSeg2Vpg0MemPwr + p * rdna4modeset::kSeg2DigStride) {
					return regs.count(absDw) ? (regs[absDw] & ~0x300u) : 0u;
				}
				if (off == rdna4modeset::kSeg2Dp0VidStreamCntl + p * rdna4modeset::kSeg2DigStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 1u) ? (cur | (1u << 16)) : (cur & ~(1u << 16));
				}
				if (off == rdna4uhbr::kSeg2DpSym32Enc0VidStream + p * rdna4uhbr::kSeg2HpoStride) {
					const uint32_t cur = regs.count(absDw) ? regs[absDw] : 0u;
					return (cur & 1u) ? (cur | 0x100u) : (cur & ~0x100u);
				}
				const uint32_t ab = rdna4aux::kAuxBase0 + p * rdna4aux::kAuxStride;
				if (off == ab + rdna4aux::kAuxRegSwStat) return auxSts[p];
				if (off == ab + rdna4aux::kAuxRegSwCntl) return auxSw[p] & ~1u;
				if (off == ab + rdna4aux::kAuxRegSwData) {
					const uint8_t b = (auxRxIdx[p] < auxRxLen[p]) ? auxRx[p][auxRxIdx[p]++] : 0u;
					return static_cast<uint32_t>(b) << 8;
				}
			}
		}
		return regs.count(absDw) ? regs[absDw] : 0u;
	}

	bool wrSeg(uint32_t seg, uint32_t off, uint32_t val) {
		const uint32_t absDw = segBase(seg) + off;
		checkHpoClock(seg, off);
		if (dcn41_allow_classify(absDw, 0x100000u, nullptr, nullptr) != DCN41_ALLOW_OK) {
			++deniedWrites;
			return false;
		}
		if (seg == 2u) {
			for (uint32_t p = 0u; p < 4u; ++p) {
				if (off == rdna4uhbr::kSeg2DpDphySym320Control + p * rdna4uhbr::kSeg2HpoStride) {
					if ((val & 2u) != 0u) dphyStatus[p] = 2u;
					else if ((val & 1u) != 0u) dphyStatus[p] = 1u;
					else { dphyStatus[p] &= 1u; dphyStopReads[p] = 2u; }
				}
				if (off == rdna4uhbr::kSeg2Vpg5AccessCtrl + p * rdna4uhbr::kSeg2HpoStride) {
					hpoVpgIdx[p] = val & 0xffu;
				}
				if (off == rdna4uhbr::kSeg2Vpg5Data + p * rdna4uhbr::kSeg2HpoStride) {
					const uint32_t slot = hpoVpgIdx[p] / 9u;
					const uint32_t w = hpoVpgIdx[p] % 9u;
					if (slot < 15u) hpoVpg[p][slot][w] = val;
					++hpoVpgIdx[p];
				}
				const uint32_t ab = rdna4aux::kAuxBase0 + p * rdna4aux::kAuxStride;
				if (off == ab + rdna4aux::kAuxRegSwData) {
					if (val & 1u) {
						auxRxIdx[p] = 0u;
					} else {
						if (val & 0x80000000u) auxTxIdx[p] = 0u;
						if (auxTxIdx[p] < 20u) {
							auxTx[p][auxTxIdx[p]++] = static_cast<uint8_t>((val >> 8) & 0xffu);
						}
					}
					return true;
				}
				if (off == ab + rdna4aux::kAuxRegSwCntl) {
					auxSw[p] = val;
					if (val & 1u) handleAuxGo(p, val);
					return true;
				}
				if (off == ab + rdna4aux::kAuxRegIntAck) {
					if (val & 0x2u) auxSts[p] &= ~0x1u;
					return true;
				}
				if (off == ab + rdna4aux::kAuxRegArb) {
					if (val & 0x10000u) regs[absDw] = 0x00010004u;
					else if (val & 0x20000u) regs[absDw] = 0u;
					return true;
				}
			}
		}
		regs[absDw] = val;
		return true;
	}

	void delayUs(uint32_t us) {
		nowUs += us;
		if (us >= 500u) {
			for (uint32_t p = 0u; p < 4u; ++p) frameCount[p] += 2u;
		}
	}

	rdna4modeset::Hw makeHw(uint32_t phyForDio) {
		struct Ctx {
			MultiHeadMockDcn *m;
			uint32_t phy;
		};
		// Static per-phy context table avoids heap leaks in pure callbacks.
		static Ctx sCtx[4];
		const uint32_t idx = phyForDio & 3u;
		sCtx[idx] = Ctx { this, idx };

		rdna4modeset::Hw hw {};
		hw.cookie = &sCtx[idx];
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) {
			return static_cast<Ctx *>(c)->m->rdSeg(seg, off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) {
			return static_cast<Ctx *>(c)->m->wrSeg(seg, off, val);
		};
		hw.raiseClocks = [](void *, uint32_t, uint32_t) { return true; };
		hw.nowUs = [](void *c) { return static_cast<Ctx *>(c)->m->nowUs; };
		hw.delayUs = [](void *c, uint32_t us) { static_cast<Ctx *>(c)->m->delayUs(us); };
		hw.phyControl = [](void *c, uint32_t action, uint8_t, uint8_t, uint8_t, uint8_t) {
			auto *ctx = static_cast<Ctx *>(c);
			if (action == 1u || action == 2u) {
				ctx->m->phyD32Mask &= ~(1u << ctx->phy);
			}
			return true;
		};
		hw.hpoPhyControl = [](void *c, uint32_t action, uint8_t rate, uint8_t, uint8_t, uint8_t hpoInst) {
			auto *ctx = static_cast<Ctx *>(c);
			const uint32_t phy = hpoInst & 3u;
			if (action == 1u && rdna4aux::isUhbrRateCode(rate)) {
				ctx->m->phyD32Mask |= (1u << phy);
			} else if (action == 2u) {
				ctx->m->phyD32Mask &= ~(1u << phy);
			}
			return true;
		};
		hw.auxIo = rdna4aux::Io {
			&sCtx[idx],
			[](void *c, uint32_t off) { return static_cast<Ctx *>(c)->m->rdSeg(2u, off); },
			[](void *c, uint32_t off, uint32_t val) { return static_cast<Ctx *>(c)->m->wrSeg(2u, off, val); },
			[](void *c) { return static_cast<Ctx *>(c)->m->nowUs; },
			[](void *c, uint32_t us) { static_cast<Ctx *>(c)->m->delayUs(us); },
			[](void *c, uint32_t seg, uint32_t off) { return static_cast<Ctx *>(c)->m->rdSeg(seg, off); },
		};
		return hw;
	}
};

void testBootArgAndBoardCaps() {
	expect(rdna4uhbr::dp_dsc_boot_arg_enabled(false, 0u), "garnet-dp-dsc defaults ON when absent");
	expect(rdna4uhbr::dp_dsc_boot_arg_enabled(true, 1u), "garnet-dp-dsc=1 enables DP DSC");
	expect(!rdna4uhbr::dp_dsc_boot_arg_enabled(true, 0u), "garnet-dp-dsc=0 disables DP DSC");
	expect(rdna4secdp::dp_dsc_boot_arg_enabled(false, 0u) && !rdna4secdp::dp_dsc_boot_arg_enabled(true, 0u),
	       "rdna4secdp::dp_dsc_boot_arg_enabled matches rdna4uhbr");

	const rdna4aux::DpcdCaps full = makeSecUhbrDpcd(0x07u);
	const rdna4aux::DpcdCaps cap8100 = rdna4secdp::apply_board_cap_to_dpcd(full, 8100u);
	expect(rdna4aux::validatedUhbrRatesMask(cap8100) == 0u, "board cap 8100 Mbps blocks all UHBR rates");
	expect(rdna4modeset::effectiveMax8b10bRate(cap8100) == 0x1eu, "board cap 8100 Mbps keeps HBR3");

	const rdna4aux::DpcdCaps cap5400 = rdna4secdp::apply_board_cap_to_dpcd(full, 5400u);
	expect(rdna4aux::validatedUhbrRatesMask(cap5400) == 0u &&
	           rdna4modeset::effectiveMax8b10bRate(cap5400) == 0x14u,
	       "board cap 5400 Mbps clamps 8b/10b max rate to HBR2");

	const rdna4aux::DpcdCaps cap13500 = rdna4secdp::apply_board_cap_to_dpcd(full, 13500u);
	expect(rdna4aux::dpcdSupportsUhbrRate(cap13500, rdna4aux::kDpLinkRateUhbr10) &&
	           rdna4aux::dpcdSupportsUhbrRate(cap13500, rdna4aux::kDpLinkRateUhbr13_5) &&
	           !rdna4aux::dpcdSupportsUhbrRate(cap13500, rdna4aux::kDpLinkRateUhbr20),
	       "board cap 13500 Mbps allows UHBR10/13.5 and blocks UHBR20");
}

void testOnDemandRateSelectionAndDscPolicy() {
	const rdna4aux::DpcdCaps uhbr20Sink = makeSecUhbrDpcd(0x07u, /*dsc=*/true, /*eightSlices=*/true);
	const rdna4aux::DpcdCaps uhbr10OnlySink = makeSecUhbrDpcd(0x01u, /*dsc=*/true, /*eightSlices=*/true);

	// 1. 8b/10b modes stay on DIO and step up on demand within 8b/10b (HBR2 -> HBR3) without forcing UHBR.
	const auto tQhd120 = makeTiming(2560u, 1440u, 160u, 85u, 497750000ULL);
	const auto pHbr2 = rdna4secdp::plan_sec_dp_mode(
	    tQhd120, uhbr20Sink, 0u, 1600000u, 1600000u, 10u, false, true, true, false);
	expect(pHbr2.ok && !pHbr2.useUhbr && !pHbr2.useDsc && pHbr2.linkRate == 0x14u && pHbr2.bpc == 10u,
	       "on-demand step-up keeps 2560x1440@120 10bpc on 8b/10b HBR2 DIO");
	const auto tQhd180 = makeTiming(2560u, 1440u, 160u, 100u, 730000000ULL);
	const auto pHbr3 = rdna4secdp::plan_sec_dp_mode(
	    tQhd180, uhbr20Sink, 0u, 1600000u, 1600000u, 10u, false, true, true, false);
	expect(pHbr3.ok && !pHbr3.useUhbr && !pHbr3.useDsc && pHbr3.linkRate == 0x1eu && pHbr3.bpc == 10u,
	       "on-demand step-up steps up 2560x1440@180 10bpc to 8b/10b HBR3 DIO without forcing UHBR");

	// 2. 3840x2160@120Hz (~1098 MHz) 10bpc exceeds HBR3 (25.92 Gbps < 32.94 Gbps) -> uncompressed UHBR10.
	const auto tUhd120 = makeTiming(3840u, 2160u, 160u, 128u, 1098240000ULL);
	const auto pUhbr10 = rdna4secdp::plan_sec_dp_mode(
	    tUhd120, uhbr20Sink, 0u, 1600000u, 1600000u, 10u, false, true, true, false);
	expect(pUhbr10.ok && pUhbr10.useUhbr && !pUhbr10.useDsc &&
	           pUhbr10.linkRate == rdna4aux::kDpLinkRateUhbr10 && pUhbr10.bpc == 10u,
	       "on-demand step-up selects uncompressed UHBR10 before UHBR13.5/20");

	// 3. Higher pixel clock (~1420 MHz) 10bpc exceeds UHBR10 (38.69 Gbps < 42.6 Gbps) -> uncompressed UHBR13.5.
	const auto tHighRefresh = makeTiming(3840u, 2160u, 160u, 150u, 1420000000ULL);
	const auto pUhbr135 = rdna4secdp::plan_sec_dp_mode(
	    tHighRefresh, uhbr20Sink, 0u, 1600000u, 1600000u, 10u, false, true, true, false);
	expect(pUhbr135.ok && pUhbr135.useUhbr && !pUhbr135.useDsc &&
	           pUhbr135.linkRate == rdna4aux::kDpLinkRateUhbr13_5,
	       "on-demand step-up selects uncompressed UHBR13.5 when UHBR10 is insufficient");

	// 4. Same ~1420 MHz 10bpc on a UHBR10-only sink -> UHBR10 + single-engine DSC 1.2a; refused when allowDsc=false.
	const auto pUhbr10Dsc = rdna4secdp::plan_sec_dp_mode(
	    tHighRefresh, uhbr10OnlySink, 0u, 1600000u, 1600000u, 10u, false, true, /*allowDsc=*/true, false);
	expect(pUhbr10Dsc.ok && pUhbr10Dsc.useUhbr && pUhbr10Dsc.useDsc && !pUhbr10Dsc.useOdmCombine &&
	           pUhbr10Dsc.linkRate == rdna4aux::kDpLinkRateUhbr10,
	       "UHBR10-only sink uses UHBR10 + single-engine DSC 1.2a when uncompressed UHBR10 is exceeded");
	const auto pUhbr10NoDsc = rdna4secdp::plan_sec_dp_mode(
	    tHighRefresh, uhbr10OnlySink, 0u, 1600000u, 1600000u, 10u, false, true, /*allowDsc=*/false, false);
	expect(!pUhbr10NoDsc.ok, "garnet-dp-dsc=0 refuses compressed UHBR10+DSC cleanly");

	// 5. Cold-start DisplayID selection uses 8bpc SDR single-pipe and picks uncompressed UHBR10 for ~1420 MHz.
	uint8_t edid[256] {};
	buildEdidWithDisplayIdType1(edid, tHighRefresh);
	const auto coldMode = rdna4secdp::probe_and_select_sec_dp_mode(
	    edid, sizeof(edid), uhbr10OnlySink, 0u, /*allowUhbr=*/true, /*allowDsc=*/true, 1600000u, 1600000u);
	expect(coldMode.ok && coldMode.bpc == 8u && !coldMode.hdrEnabled &&
	           coldMode.dpLinkRate == rdna4aux::kDpLinkRateUhbr10 && !coldMode.dscEnabled,
	       "cold-start 8bpc SDR selects uncompressed UHBR10 without allocating dual-pipe ODM");

	// 6. 7680x4320@60Hz (~2170 MHz): rejected on single-pipe cold-start; uncompressed UHBR20 2:1 ODM on UHBR20;
	//    8-slice 2:1 ODM Dual-DSC on UHBR10.
	const auto t8k60 = makeTiming(7680u, 4320u, 320u, 200u, 2170000000ULL);
	const auto p8kCold = rdna4secdp::plan_sec_dp_mode(
	    t8k60, uhbr20Sink, 0u, 1600000u, 1600000u, 8u, true, true, true, /*allowDualDsc=*/false);
	expect(!p8kCold.ok, "7680x4320@60 rejected when allowDualDsc is false");
	const auto p8kUhbr20 = rdna4secdp::plan_sec_dp_mode(
	    t8k60, uhbr20Sink, 0u, 1600000u, 1600000u, 10u, false, true, true, /*allowDualDsc=*/true);
	expect(p8kUhbr20.ok && p8kUhbr20.useUhbr && !p8kUhbr20.useDsc && p8kUhbr20.useOdmCombine &&
	           p8kUhbr20.linkRate == rdna4aux::kDpLinkRateUhbr20,
	       "7680x4320@60 10bpc uses uncompressed UHBR20 + 2:1 ODM when UHBR20 fits without DSC");
	const auto p8kOdmDsc = rdna4secdp::plan_sec_dp_mode(
	    t8k60, uhbr10OnlySink, 0u, 1600000u, 1600000u, 10u, false, true, true, /*allowDualDsc=*/true);
	expect(p8kOdmDsc.ok && p8kOdmDsc.useUhbr && p8kOdmDsc.useDsc && p8kOdmDsc.useOdmCombine &&
	           p8kOdmDsc.linkRate == rdna4aux::kDpLinkRateUhbr10 && p8kOdmDsc.dscSlicesH == 8u,
	       "7680x4320@60 10bpc succeeds via 8-slice 2:1 ODM Dual-DSC on UHBR10 when allowDualDsc is true");
}

void testPrimaryHpoFormatAndEncoderExclusion() {
	uint8_t bpc = 0u;
	bool dsc = true;
	// Primary on HPO DP (10bpc + DSC enabled) while stale DIO DP_PIXEL_FORMAT still says 8bpc uncompressed.
	rdna4secdp::decode_primary_dp_stream_format(
	    /*priIsHpo=*/true, /*priHpoPixFmt=*/(2u << 8) | 1u, /*priDioPixFmt=*/(1u << 8), &bpc, &dsc);
	expect(bpc == 10u && dsc, "decode_primary_dp_stream_format reads HPO DP_SYM32_ENC_VID_PIXEL_FORMAT");

	rdna4secdp::HpoEncoderExclusion excl {};
	rdna4secdp::note_hpo_encoder_in_use(&excl, /*se=*/0u, /*le=*/1u);
	uint32_t se = 99u, le = 99u;
	expect(rdna4secdp::resolve_secondary_hpo_encoders(2u, 3u, excl, &se, &le) && se == 2u && le == 3u,
	       "secondary OTG2/PHY3 resolves HPO SE2/LE3 alongside primary SE0/LE1");
	expect(!rdna4secdp::resolve_secondary_hpo_encoders(0u, 3u, excl),
	       "HPO SE0 collision refused");
	expect(!rdna4secdp::resolve_secondary_hpo_encoders(2u, 1u, excl),
	       "HPO LE1 collision refused");
}

void testDualHpoCoexistenceDscOdmAndDpms() {
	auto mock = std::make_unique<MultiHeadMockDcn>();
	mock->initPrimaryUhbrOnOtg0Phy1();

	rdna4hdmiauto::SecondaryRoute sec {};
	sec.otg = 2u;
	sec.dig = 2u;
	sec.link = 3u;
	sec.pll = 3u;
	sec.hpd = 3u;
	sec.ddcLine = 3u;
	sec.auxLine = 3u;
	sec.isDp = true;
	sec.displayIndex = 1u;

	const rdna4modeset::Hw hw = mock->makeHw(sec.link);
	const rdna4ddcpad::DdcPadHw padHw {
		hw.cookie,
		hw.auxIo.read,
		hw.auxIo.write,
		[](void *, uint32_t) {},
	};
	const rdna4aux::DpcdCaps dpcd = makeSecUhbrDpcd(0x07u, /*dsc=*/true, /*eightSlices=*/true);

	rdna4secdp::HpoEncoderExclusion hpoExcl {};
	rdna4secdp::note_hpo_encoder_in_use(&hpoExcl, /*se=*/0u, /*le=*/1u);

	// 1. Bring up uncompressed UHBR10 on secondary OTG2 / PHY3 / AUX3 alongside primary OTG0 / SE0 / LE1 / PHY1.
	const auto tUhd120 = makeTiming(3840u, 2160u, 160u, 128u, 1098240000ULL);
	const auto plan1 = rdna4secdp::plan_sec_dp_mode(
	    tUhd120, dpcd, 0u, 1600000u, 1600000u, 10u, false, true, true, false);
	rdna4hdmiauto::HdmiNegotiatedMode mode1 {};
	rdna4secdp::apply_plan_to_negotiated_mode(tUhd120, plan1, true, &mode1);

	rdna4secdp::SecDpBringupOptions opts1 {};
	opts1.primaryPipe = 2u;
	opts1.hpoExclusion = hpoExcl;
	uint8_t trained1 = 0u;
	rdna4hdmiauto::SecondaryDpBringupDiag diag1 {};
	const bool ok1 = rdna4secdp::bringup_secondary_dp_link_ex(
	    hw, sec, dpcd, mode1, 720000000u, &trained1, &diag1, nullptr, &opts1);
	expect(ok1 && trained1 == rdna4aux::kDpLinkRateUhbr10,
	       "secondary uncompressed UHBR10 bringup on OTG2/PHY3 succeeds");
	expect(mock->deniedWrites == 0u && mock->stoppedClockAccesses == 0u,
	       "secondary UHBR10 bringup obeys DCN 4.01 allowlist and HPO clock ordering");
	expect(((mock->rdSeg(2u, rdna4det::kSeg2Otg0Control + 2u * rdna4modeset::kSeg2OtgStride) >> 20) & 3u) ==
	           rdna4uhbr::kOtgOutMuxHpoDp,
	       "secondary OTG2 routed to HPO DP mux");
	expect(mock->rdSeg(3u, rdna4uhbr::kSeg3DpStreamMapper0 + 0u) == 1u &&
	           mock->rdSeg(3u, rdna4uhbr::kSeg3DpStreamMapper0 + 2u) == 3u,
	       "dual-HPO stream mapper preserves primary SE0->LE1 and maps secondary SE2->LE3");

	// 2. Verify 128b/132b IRQ_HPD link health check distinguishes 128b/132b vs 8b/10b bits.
	uint8_t laneSt[3] {};
	expect(rdna4secdp::probe_secondary_dp_link_status_ex(hw.auxIo, sec.auxLine, sec.hpd, 4u, /*isUhbr=*/true, laneSt) ==
	           rdna4hdmiauto::SecondaryDpLinkCheck::Healthy,
	       "128b/132b link status 0x66/0x66/0x0C reported Healthy");
	expect(rdna4hpd::dpcd_link_ok(laneSt, 4u, /*isUhbr=*/true) &&
	           !rdna4hpd::dpcd_link_ok(laneSt, 4u, /*isUhbr=*/false),
	       "rdna4hpd::dpcd_link_ok separates 128b/132b (0x06+0x0C) from 8b/10b (0x07+0x01)");
	mock->dpcd[sec.auxLine][0x0204u] = 0x1cu; // LT_FAILED asserted
	expect(rdna4secdp::probe_secondary_dp_link_status_ex(hw.auxIo, sec.auxLine, sec.hpd, 4u, /*isUhbr=*/true) ==
	           rdna4hdmiauto::SecondaryDpLinkCheck::LinkLost,
	       "128b/132b LT_FAILED bit triggers LinkLost");
	mock->dpcd[sec.auxLine][0x0204u] = 0x0cu;

	// 3. True secondary DP DPMS D3 sleep -> wake (uncompressed UHBR keeps OTG2 running and preserves primary HPO).
	const auto secOut1 = rdna4secdp::make_secondary_dp_output(sec, true, 2u, 3u);
	rdna4dpms::DpSavedState saved1 {};
	const rdna4dpms::OffResult off1 = rdna4dpms::dpStreamOff(hw, secOut1, &saved1);
	expect(off1.sinkD3Written && off1.phyDisabled && mock->dpcd[sec.auxLine][0x0600u] == 0x02u,
	       "DPMS sleep puts secondary UHBR sink into D3 and disables PHY3");
	expect((mock->phyD32Mask & (1u << 1)) != 0u && (mock->phyD32Mask & (1u << 3)) == 0u,
	       "DPMS sleep on secondary PHY3 leaves primary PHY1 128b/132b clock untouched");

	uint8_t wokeRate1 = 0u;
	const bool woke1 = rdna4secdp::wake_secondary_dp_link_hw(
	    hw, &padHw, sec, dpcd, mode1, saved1, 720000000u, &opts1, &wokeRate1);
	expect(woke1 && wokeRate1 == rdna4aux::kDpLinkRateUhbr10 &&
	           mock->dpcd[sec.auxLine][0x0600u] == 0x01u,
	       "DPMS wake restores secondary UHBR10 link to D0 in place");
	expect(mock->deniedWrites == 0u && mock->stoppedClockAccesses == 0u,
	       "DPMS sleep/wake produces zero unallowed or unclocked register accesses");

	// 4. Switch secondary to UHBR10 + single-engine DSC 1.2a, then test DPMS D3 sleep + DSC wake restore.
	expect(rdna4secdp::disable_secondary_dp_or_tmds_hw(hw, sec, /*primaryOtg=*/0u, trained1, 4u, false, 2u),
	       "teardown before DSC switch succeeds");
	const rdna4aux::DpcdCaps uhbr10DscCaps = makeSecUhbrDpcd(0x01u, /*dsc=*/true, /*eightSlices=*/true);
	const auto tHigh = makeTiming(3840u, 2160u, 160u, 150u, 1420000000ULL);
	const auto planDsc = rdna4secdp::plan_sec_dp_mode(
	    tHigh, uhbr10DscCaps, 0u, 1600000u, 1600000u, 10u, false, true, true, false);
	rdna4hdmiauto::HdmiNegotiatedMode modeDsc {};
	rdna4secdp::apply_plan_to_negotiated_mode(tHigh, planDsc, true, &modeDsc);
	uint8_t trainedDsc = 0u;
	const bool okDsc = rdna4secdp::bringup_secondary_dp_link_ex(
	    hw, sec, uhbr10DscCaps, modeDsc, 720000000u, &trainedDsc, &diag1, nullptr, &opts1);
	expect(okDsc && modeDsc.dscEnabled && mock->dpcd[sec.auxLine][0x0160u] == 0x01u,
	       "secondary UHBR10 + DSC 1.2a enables sink DPCD 0x0160 and HPO DSC PPS");

	rdna4dpms::DpSavedState savedDsc {};
	(void)rdna4dpms::dpStreamOff(hw, secOut1, &savedDsc);
	expect(mock->dpcd[sec.auxLine][0x0600u] == 0x02u && mock->dpcd[sec.auxLine][0x0160u] == 0x00u,
	       "entering D3 clears volatile sink DPCD 0x0160");
	uint8_t wokeRateDsc = 0u;
	const bool wokeDsc = rdna4secdp::wake_secondary_dp_link_hw(
	    hw, &padHw, sec, uhbr10DscCaps, modeDsc, savedDsc, 720000000u, &opts1, &wokeRateDsc);
	expect(wokeDsc && wokeRateDsc == rdna4aux::kDpLinkRateUhbr10 &&
	           mock->dpcd[sec.auxLine][0x0160u] == 0x01u,
	       "DPMS wake on DSC link restores sink DPCD 0x0160 and DSC framing");

	// 5. Switch secondary to 7680x4320@60 2:1 ODM Dual-DSC (detached HUBP1 + partner HUBP3 feeding OTG2),
	//    then tear down cleanly and verify primary OTG0/SE0/LE1/HPO_TOP remain intact.
	expect(rdna4secdp::disable_secondary_dp_or_tmds_hw(hw, sec, 0u, wokeRateDsc, 4u, /*dscEnabled=*/true, 2u),
	       "teardown of single-engine DSC secondary head clears DSC state");
	expect(mock->dpcd[sec.auxLine][0x0160u] == 0x00u, "DSC teardown writes DPCD 0x0160 = 0");

	const auto t8k60 = makeTiming(7680u, 4320u, 320u, 200u, 2170000000ULL);
	const auto planOdm = rdna4secdp::plan_sec_dp_mode(
	    t8k60, uhbr10DscCaps, 0u, 1600000u, 1600000u, 10u, false, true, true, /*allowDualDsc=*/true);
	rdna4hdmiauto::HdmiNegotiatedMode modeOdm {};
	rdna4secdp::apply_plan_to_negotiated_mode(t8k60, planOdm, true, &modeOdm);
	rdna4secdp::SecDpBringupOptions optsOdm {};
	optsOdm.primaryPipe = 1u;
	optsOdm.partnerPipe = 3u;
	optsOdm.odmCombine = true;
	optsOdm.hpoExclusion = hpoExcl;
	uint8_t trainedOdm = 0u;
	const bool okOdm = rdna4secdp::bringup_secondary_dp_link_ex(
	    hw, sec, uhbr10DscCaps, modeOdm, 720000000u, &trainedOdm, &diag1, nullptr, &optsOdm);
	expect(okOdm && planOdm.useOdmCombine && planOdm.useDsc && planOdm.dscSlicesH == 8u &&
	           trainedOdm == rdna4aux::kDpLinkRateUhbr10,
	       "secondary 7680x4320@60 2:1 ODM Dual-DSC UHBR10 bringup succeeds on detached HUBP1+HUBP3->OTG2");
	expect((mock->rdSeg(2u, rdna4modeset::kSeg2Otg0HTimingCntl + 2u * rdna4modeset::kSeg2OtgStride) & 1u) != 0u &&
	           (mock->rdSeg(2u, rdna4modeset::kSeg2OppPipe0Control + 3u * rdna4modeset::kSeg2OppPipeStride) & 1u) != 0u &&
	           (mock->rdSeg(2u, rdna4modeset::kSeg2DscTop0Ctrl + 1u * rdna4modeset::kSeg2DscStride) & 1u) != 0u &&
	           (mock->rdSeg(2u, rdna4modeset::kSeg2DscTop0Ctrl + 3u * rdna4modeset::kSeg2DscStride) & 1u) != 0u,
	       "2:1 ODM Dual-DSC enables OTG2_H_TIMING_DIV_MODE, partner OPP3, and both DSCC1 + DSCC3");

	expect(rdna4secdp::disable_secondary_dp_or_tmds_hw(
	           hw, sec, /*primaryOtg=*/0u, trainedOdm, 4u, modeOdm.dscEnabled, /*priPipe=*/1u, /*partnerPipe=*/3u),
	       "2:1 ODM Dual-DSC secondary teardown succeeds");
	expect((mock->rdSeg(2u, rdna4modeset::kSeg2DscTop0Ctrl + 1u * rdna4modeset::kSeg2DscStride) & 1u) == 0u &&
	           (mock->rdSeg(2u, rdna4modeset::kSeg2DscTop0Ctrl + 3u * rdna4modeset::kSeg2DscStride) & 1u) == 0u,
	       "2:1 ODM Dual-DSC teardown disables both DSCC1 and DSCC3");
	expect((mock->rdSeg(2u, rdna4modeset::kSeg2OppPipe0Control + 3u * rdna4modeset::kSeg2OppPipeStride) & 1u) == 0u,
	       "2:1 ODM teardown disables partner OPP3");
	expect((mock->rdSeg(2u, rdna4det::kSeg2Otg0Control) & 1u) != 0u &&
	           (mock->rdSeg(3u, rdna4uhbr::kSeg3HpoTopHwCntl) & 1u) != 0u &&
	           (mock->rdSeg(1u, rdna4uhbr::kSeg1Symclk32SeCntl) & 0x0fu) == 0x09u &&
	           (mock->rdSeg(1u, rdna4uhbr::kSeg1Symclk32LeCntl) & 0xf0u) == 0x90u &&
	           (mock->phyD32Mask & (1u << 1)) != 0u,
	       "secondary HPO teardown never clobbers primary OTG0, SE0, LE1, PHY1, or shared HPO_TOP");

	// 6. UHBR training failure fallback: UHBR10 fails LT_FAILED -> falls back to 8b/10b DIO cleanly.
	const auto t4k60 = makeTiming(3840u, 2160u, 160u, 62u, 533250000ULL);
	rdna4hdmiauto::HdmiNegotiatedMode modeFb {};
	modeFb.ok = true;
	modeFb.isDp = true;
	modeFb.timing = t4k60;
	modeFb.pixelClockKhz = 533250u;
	modeFb.bpc = 8u;
	modeFb.dpLinkRate = rdna4aux::kDpLinkRateUhbr10;
	modeFb.dpLanes = 4u;
	mock->failUhbrRatesMask = true;
	uint8_t trainedFb = 0u;
	const bool okFb = rdna4secdp::bringup_secondary_dp_link_ex(
	    hw, sec, dpcd, modeFb, 720000000u, &trainedFb, &diag1, nullptr, &opts1);
	expect(okFb && !rdna4aux::isUhbrRateCode(trainedFb) &&
	           mock->dpcd[sec.auxLine][0x0108u] == 0x01u &&
	           ((mock->rdSeg(2u, rdna4det::kSeg2Otg0Control + 2u * rdna4modeset::kSeg2OtgStride) >> 20) & 3u) ==
	               rdna4uhbr::kOtgOutMuxDio,
	       "UHBR LT_FAILED resets DPCD 0x0108=0x01 and OTG_OUT_MUX=DIO before training 8b/10b fallback");
	mock->failUhbrRatesMask = false;
	expect(mock->deniedWrites == 0u && mock->stoppedClockAccesses == 0u,
	       "zero allowlist denials or stopped-clock accesses across entire suite");

	// 7. MMIO 0xFFFFFFFF link loss exits secondary DP bringup immediately without spinning.
	struct DropCtx {
		rdna4modeset::Hw base;
		bool dropped;
		uint32_t fifoReads;
		uint64_t delayTotalUs;
		uint32_t fifoOff;
	} drop { hw, false, 0u, 0ULL, rdna4modeset::kSeg2Dig0FifoCtrl0 + sec.dig * rdna4modeset::kSeg2DigStride };
	rdna4modeset::Hw dropHw = hw;
	dropHw.cookie = &drop;
	dropHw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
		auto *d = static_cast<DropCtx *>(c);
		if (seg == 2u && off == d->fifoOff) ++d->fifoReads;
		if (d->dropped) return 0xffffffffu;
		return d->base.rdSeg(d->base.cookie, seg, off);
	};
	dropHw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
		auto *d = static_cast<DropCtx *>(c);
		if (d->dropped) return true;
		const bool ok = d->base.wrSeg(d->base.cookie, seg, off, val);
		if (seg == 2u && off == d->fifoOff && (val & 2u) != 0u) d->dropped = true;
		return ok;
	};
	dropHw.delayUs = [](void *c, uint32_t us) {
		auto *d = static_cast<DropCtx *>(c);
		d->delayTotalUs += us;
		d->base.delayUs(d->base.cookie, us);
	};
	dropHw.nowUs = [](void *c) {
		auto *d = static_cast<DropCtx *>(c);
		return d->base.nowUs(d->base.cookie);
	};
	dropHw.raiseClocks = [](void *c, uint32_t disp, uint32_t dpp) {
		auto *d = static_cast<DropCtx *>(c);
		return d->base.raiseClocks(d->base.cookie, disp, dpp);
	};
	dropHw.phyControl = [](void *c, uint32_t a, uint8_t r, uint8_t l, uint8_t s, uint8_t p) {
		auto *d = static_cast<DropCtx *>(c);
		return d->base.phyControl(d->base.cookie, a, r, l, s, p);
	};
	dropHw.hpoPhyControl = [](void *c, uint32_t a, uint8_t r, uint8_t l, uint8_t s, uint8_t p) {
		auto *d = static_cast<DropCtx *>(c);
		return d->base.hpoPhyControl(d->base.cookie, a, r, l, s, p);
	};
	rdna4hdmiauto::HdmiNegotiatedMode modeDio = modeFb;
	modeDio.dpLinkRate = 0x14u;
	const bool okDrop = rdna4secdp::bringup_secondary_dp_link_ex(
	    dropHw, sec, dpcd, modeDio, 720000000u, nullptr, &diag1, nullptr, &opts1);
	expect(!okDrop && drop.dropped && drop.fifoReads <= 4u && drop.delayTotalUs < 20000ULL,
	       "0xFFFFFFFF MMIO link loss exits secondary DP bringup on first poll without spinning");
}

} // namespace

int main() {
	testBootArgAndBoardCaps();
	testOnDemandRateSelectionAndDscPolicy();
	testPrimaryHpoFormatAndEncoderExclusion();
	testDualHpoCoexistenceDscOdmAndDpms();

	if (gFail != 0) {
		fprintf(stderr, "dcn41_sec_dp_test: %d/%d checks FAILED\n", gFail, gChecks);
		return 1;
	}
	printf("dcn41_sec_dp_test: all %d checks passed\n", gChecks);
	return 0;
}
