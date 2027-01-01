// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Host unit tests for dcn_secondary_plane_pure.h: VRAM A/B buffer validation,
// allowlist-verified secondary plane bringup order, verification gates,
// fail-closed rollback with HUBP_NO_OUTSTANDING_REQ drain, and hazard guard.
#include "dcn/dcn_secondary_plane_pure.h"
#include "dcn41_allow_ranges.h"

#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace {

int gChecks = 0;
int gFailed = 0;

void expect(bool cond, const char *label) {
	++gChecks;
	if (!cond) {
		++gFailed;
		std::fprintf(stderr, "FAIL: %s\n", label);
	}
}

struct WriteEvent {
	uint32_t seg;
	uint32_t off;
	uint32_t val;
};

struct MockPlaneHw {
	static constexpr uint32_t kSegBases[5] = {
		0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
	};

	std::unordered_map<uint64_t, uint32_t> regs;
	std::vector<WriteEvent> writes;
	uint32_t deniedWrites = 0u;
	uint32_t hazardTouches = 0u;
	uint32_t optcSoftResetWrites = 0u;
	uint32_t gatedDppReads = 0u;
	uint32_t pipe = 1u;
	uint32_t otg = 1u;

	// Fault injection knobs
	bool flipStuck = false;
	bool earliestMismatch = false;
	bool detOverflow = false;
	bool compbufCfgErr = false;
	bool hubpUnderflow = false;
	bool optcUnderflow = false;
	bool dpgPendingStuck = false;
	bool drainTimeout = false;
	bool domainStartsOff = false;
	uint32_t detLatchDelayUs = 0u;
	uint32_t flipLatchDelayUs = 0u;
	uint32_t earliestLatchDelayUs = 0u;
	uint32_t dpgLatchDelayUs = 0u;
	uint32_t detSecSegs = 3u;
	uint32_t elapsedUs = 0u;
	uint32_t sleepStepCount = 0u;
	uint64_t pendingFlipTargetMc = 0ULL;
	uint32_t flipWriteStartUs = 0u;
	uint32_t dpgWriteStartUs = 0u;

	static uint64_t key(uint32_t seg, uint32_t off) {
		return (static_cast<uint64_t>(seg) << 32) | off;
	}

	static bool allowedWrite(uint32_t seg, uint32_t off) {
		if (seg >= 5u) return false;
		const uint32_t absDw = kSegBases[seg] + off;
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

	void init(uint32_t p, uint32_t o, uint32_t primaryPipe = 0u, uint32_t detPri = 14u, uint32_t detSec = 3u) {
		using namespace rdna4secplane;
		regs.clear();
		writes.clear();
		deniedWrites = 0u;
		hazardTouches = 0u;
		optcSoftResetWrites = 0u;
		gatedDppReads = 0u;
		pipe = p;
		otg = o;

		const uint32_t priHb = primaryPipe * kSeg2HubpStride;
		const uint32_t hb = pipe * kSeg2HubpStride;
		const uint32_t mb = pipe * kSeg3MpccStride;
		const uint32_t odmB = otg * rdna4det::kSeg2OdmStride;

		regs[key(1u, kSeg1DccgGateDisable6)] = 0x1u;
		regs[key(1u, kSeg1DppClkCtrl)] = 0x1u;
		regs[key(2u, kSeg2DcIpReqCntl)] = 0u;
		regs[key(2u, kSeg2Domain0PgConfig + pipe * 2u)] = domainStartsOff ? (1u << 8) : 1u;
		regs[key(2u, kSeg2Domain0PgStatus + pipe * 2u)] = domainStartsOff ? (2u << 30) : 0u;

		regs[key(2u, kSeg2HubpReq0VmAperLo + priHb)] = 0x00800000u;
		regs[key(2u, kSeg2HubpReq0VmAperHi + priHb)] = 0x0080ffffu;
		regs[key(2u, kSeg2HubpReq0VmL1Tlb + priHb)] = 0x00000010u;

		regs[key(2u, rdna4det::kSeg2WmUrgA)] = 0x00001234u;
		const uint32_t compVal = compbufCfgErr ? (rdna4det::kCompbufCfgErrMask | 0x101u) : 0x101u;
		regs[key(2u, rdna4det::kSeg2CompbufCtrl)] = compVal;
		const uint32_t priSegs = detOverflow ? 18u : detPri;
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + primaryPipe)] = (priSegs << 8) | priSegs;
		detSecSegs = detSec;
		elapsedUs = 0u;
		sleepStepCount = 0u;
		pendingFlipTargetMc = 0ULL;
		flipWriteStartUs = 0u;
		dpgWriteStartUs = 0u;
		regs[key(2u, rdna4det::kSeg2Det0Ctrl + pipe)] = (detLatchDelayUs > 0u) ? detSec : ((detSec << 8) | detSec);

		regs[key(2u, kSeg2Hubp0Cntl + hb)] = kHubpNoOutstandingReq;
		regs[key(2u, kSeg2Hubp0ClkCntl + hb)] = 0u;
		regs[key(2u, kSeg2HubpReq0FlipCtrl + hb)] = flipStuck ? kFlipPendingMask : 0u;
		regs[key(2u, rdna4det::kSeg2Optc0Global + odmB)] = optcUnderflow ? rdna4det::kOptcUnderflowMask : 0u;
		regs[key(3u, kSeg3Mpcc0Status + mb)] = kMpccStatusIdleDisVal;
		regs[key(3u, kSeg3MpcOut0Mux + otg * kSeg3MpcOutStride)] = 0x400fu;
	}

	rdna4secplane::PlaneHw hw() {
		return rdna4secplane::PlaneHw {
			this,
			[](void *c, uint32_t seg, uint32_t off) -> uint32_t {
				using namespace rdna4secplane;
				auto *m = static_cast<MockPlaneHw *>(c);
				if (seg == 2u && off == rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) {
					++m->hazardTouches;
					return 0xFFFFFFFFu;
				}
				const uint32_t hb = m->pipe * kSeg2HubpStride;
				const uint32_t db = m->pipe * kSeg2DppStride;
				const uint32_t dpgB = m->otg * kSeg2DpgStride;
				if (seg == 2u && (off == kSeg2Dscl0LbMemCtrl + db || off == kSeg2Cm0Control + db)) {
					const uint32_t dppTop = m->regs[key(2u, kSeg2DppTop0Control + db)];
					if ((dppTop & kDppClockEnableBit) == 0u) ++m->gatedDppReads;
				}
				if (seg == 2u && off == rdna4det::kSeg2Det0Ctrl + m->pipe &&
				    m->detLatchDelayUs > 0u && m->elapsedUs >= m->detLatchDelayUs) {
					m->regs[key(seg, off)] = (m->detSecSegs << 8) | m->detSecSegs;
				}
				if (seg == 2u && off == kSeg2HubpReq0FlipCtrl + hb &&
				    !m->flipStuck && m->flipLatchDelayUs > 0u &&
				    m->elapsedUs >= m->flipWriteStartUs + m->flipLatchDelayUs) {
					m->regs[key(seg, off)] &= ~kFlipPendingMask;
				}
				if (seg == 2u && (off == kSeg2HubpReq0EarliestLo + hb || off == kSeg2HubpReq0EarliestHi + hb) &&
				    !m->earliestMismatch && m->earliestLatchDelayUs > 0u &&
				    m->elapsedUs >= m->flipWriteStartUs + m->earliestLatchDelayUs) {
					m->regs[key(2u, kSeg2HubpReq0EarliestLo + hb)] =
					    static_cast<uint32_t>(m->pendingFlipTargetMc & 0xFFFFFFFFULL);
					m->regs[key(2u, kSeg2HubpReq0EarliestHi + hb)] =
					    static_cast<uint32_t>((m->pendingFlipTargetMc >> 32) & 0xFFFFULL);
				}
				if (seg == 2u && off == kSeg2Dpg0Status + dpgB &&
				    !m->dpgPendingStuck && m->dpgLatchDelayUs > 0u &&
				    m->elapsedUs >= m->dpgWriteStartUs + m->dpgLatchDelayUs) {
					m->regs[key(seg, off)] = 0u;
				}
				auto it = m->regs.find(key(seg, off));
				return (it != m->regs.end()) ? it->second : 0u;
			},
			[](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
				using namespace rdna4secplane;
				auto *m = static_cast<MockPlaneHw *>(c);
				if (seg == 2u && off == rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) {
					++m->hazardTouches;
					return false;
				}
				if (!allowedWrite(seg, off)) {
					++m->deniedWrites;
					return false;
				}
				m->writes.push_back(WriteEvent { seg, off, val });

				const uint32_t ob = m->otg * kSeg2OtgStride;
				const uint32_t odmB = m->otg * rdna4det::kSeg2OdmStride;

				// Simulate hardware register side effects accurately across all 4 pipes/OPPs.
				for (uint32_t p = 0u; p < kNumPipes; ++p) {
					const uint32_t phb = p * kSeg2HubpStride;
					const uint32_t pmb = p * kSeg3MpccStride;
					const uint32_t pdpg = p * kSeg2DpgStride;
					if (seg == 2u && off == rdna4det::kSeg2Det0Ctrl + p) {
						const uint32_t req = val & rdna4det::kDetSizeMask;
						m->regs[key(seg, off)] = (req << rdna4det::kDetCurShift) | req;
						return true;
					}
					if (seg == 2u && off == kSeg2Domain0PgConfig + p * 2u) {
						m->regs[key(seg, off)] = val;
						if ((val & 1u) != 0u && (val & (1u << 8)) == 0u) {
							m->regs[key(2u, kSeg2Domain0PgStatus + p * 2u)] = 0u;
						}
						return true;
					}
					if (seg == 2u && off == kSeg2Hubp0Cntl + phb) {
						uint32_t next = val & ~kHubpUnderflowClear;
						if ((val & kHubpBlankEnMask) != 0u) {
							if (!m->drainTimeout) next |= kHubpNoOutstandingReq | kHubpInBlankMask;
							else next &= ~kHubpNoOutstandingReq;
						} else {
							next &= ~(kHubpNoOutstandingReq | kHubpInBlankMask);
							if (m->hubpUnderflow) next |= (1u << 28);
						}
						m->regs[key(seg, off)] = next;
						return true;
					}
					if (seg == 2u && off == kSeg2Hubp0ClkCntl + phb) {
						uint32_t next = val & ~kHubpClkStatusMask;
						if ((val & kHubpClkEnableMask) != 0u) next |= kHubpClkStatusMask;
						m->regs[key(seg, off)] = next;
						return true;
					}
					if (seg == 2u && off == kSeg2HubpReq0PriAddrLo + phb) {
						m->regs[key(seg, off)] = val;
						const uint32_t hi = m->regs[key(2u, kSeg2HubpReq0PriAddrHi + phb)];
						if (p == m->pipe) {
							m->pendingFlipTargetMc = (static_cast<uint64_t>(hi & 0xFFFFu) << 32) | val;
							m->flipWriteStartUs = m->elapsedUs;
						}
						if (m->flipStuck || m->flipLatchDelayUs > 0u) {
							m->regs[key(2u, kSeg2HubpReq0FlipCtrl + phb)] |= kFlipPendingMask;
						} else {
							m->regs[key(2u, kSeg2HubpReq0FlipCtrl + phb)] &= ~kFlipPendingMask;
						}
						if (!m->flipStuck && m->earliestLatchDelayUs == 0u) {
							if (m->earliestMismatch) {
								m->regs[key(2u, kSeg2HubpReq0EarliestLo + phb)] = val ^ 0x10000u;
								m->regs[key(2u, kSeg2HubpReq0EarliestHi + phb)] = hi;
							} else {
								m->regs[key(2u, kSeg2HubpReq0EarliestLo + phb)] = val;
								m->regs[key(2u, kSeg2HubpReq0EarliestHi + phb)] = hi;
							}
						}
						return true;
					}
					if (seg == 2u && off == kSeg2Dpg0Control + pdpg) {
						m->regs[key(seg, off)] = val;
						if (p == m->otg) m->dpgWriteStartUs = m->elapsedUs;
						m->regs[key(2u, kSeg2Dpg0Status + pdpg)] =
						    (m->dpgPendingStuck || (val == 0u && m->dpgLatchDelayUs > 0u)) ? kDpgPendingMask : 0u;
						return true;
					}
					if (seg == 3u && off == kSeg3Mpcc0Control + pmb) {
						m->regs[key(seg, off)] = val;
						m->regs[key(3u, kSeg3Mpcc0Status + pmb)] = ((val & 3u) == 0u) ? kMpccStatusIdleDisVal : 0u;
						return true;
					}
				}
				if (seg == 2u && off == kSeg2Otg0MasterLock + ob) {
					m->regs[key(seg, off)] = (val & 1u) ? (1u | kOtgLockStatusMask) : 0u;
					return true;
				}
				if (seg == 2u && off == rdna4det::kSeg2Optc0Global + odmB) {
					if ((val & rdna4det::kOptcSoftResetBit) != 0u) ++m->optcSoftResetWrites;
					uint32_t next = val & ~rdna4det::kOptcWriteClearMask;
					if (m->optcUnderflow) next |= rdna4det::kOptcUnderflowMask;
					m->regs[key(seg, off)] = next;
					return true;
				}
				m->regs[key(seg, off)] = val;
				return true;
			},
			[](void *c, uint32_t us) {
				auto *m = static_cast<MockPlaneHw *>(c);
				m->elapsedUs += us;
				if (us >= 1000u) ++m->sleepStepCount;
			},
		};
	}

	int findWriteIndex(uint32_t seg, uint32_t off, int after = -1) const {
		for (size_t i = static_cast<size_t>(after + 1); i < writes.size(); ++i) {
			if (writes[i].seg == seg && writes[i].off == off) return static_cast<int>(i);
		}
		return -1;
	}
};

rdna4secplane::BringupConfig makeValidConfig(uint32_t pipe = 1u, uint32_t otg = 1u) {
	rdna4secplane::BringupConfig cfg {};
	cfg.pipe = pipe;
	cfg.otg = otg;
	cfg.primaryPipe = 0u;
	cfg.width = 1920u;
	cfg.height = 1080u;
	cfg.pitchPx = rdna4secplane::aligned_pitch_px(cfg.width);
	cfg.hTotal = 2200u;
	cfg.vTotal = 1125u;
	cfg.hBlankStart = 2112u;
	cfg.hBlankEnd = 192u;
	cfg.vBlankStart = 1121u;
	cfg.vBlankEnd = 41u;
	cfg.pixelClockKhz = 148500u;
	cfg.refClkKhz = 100000u;
	cfg.plannedDetSegs = 3u;

	const uint64_t frameBytes = (static_cast<uint64_t>(cfg.pitchPx) * 4ULL * cfg.height + 0xFFFFULL) & ~0xFFFFULL;
	cfg.buffers.vramMcBase = 0x8000000000ULL;
	cfg.buffers.bar0LimitBytes = 256ULL << 20;
	cfg.buffers.primaryMc = cfg.buffers.vramMcBase + 0x00100000ULL;
	cfg.buffers.primaryBytes = 32ULL << 20;
	cfg.buffers.mcA = cfg.buffers.vramMcBase + 0x04000000ULL;
	cfg.buffers.mcB = cfg.buffers.mcA + frameBytes;
	cfg.buffers.frameBytes = frameBytes;
	return cfg;
}

void test_buffer_validation() {
	using namespace rdna4secplane;
	const BringupConfig base = makeValidConfig();
	expect(validate_secondary_buffers(base.buffers) == Status::Ok, "valid 64 KiB aligned A/B layout passes");

	{
		BufferLayout b = base.buffers;
		b.mcA += 4096ULL;
		expect(validate_secondary_buffers(b) == Status::BufferUnaligned, "unaligned mcA rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB += 4096ULL;
		expect(validate_secondary_buffers(b) == Status::BufferUnaligned, "unaligned mcB rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB = b.vramMcBase + b.bar0LimitBytes - 65536ULL;
		expect(validate_secondary_buffers(b) == Status::BufferOutsideBar0, "mcB exceeding BAR0 limit rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcA = b.vramMcBase - 65536ULL;
		expect(validate_secondary_buffers(b) == Status::BufferOutsideBar0, "mcA below VRAM base rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB = b.mcA + 65536ULL;
		expect(validate_secondary_buffers(b) == Status::BufferOverlapAB, "overlapping A/B buffers rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcA = b.primaryMc + (16ULL << 20);
		expect(validate_secondary_buffers(b) == Status::BufferPrimaryOverlap, "mcA overlapping primary HUBP rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.mcB = b.primaryMc;
		expect(validate_secondary_buffers(b) == Status::BufferPrimaryOverlap, "mcB overlapping primary HUBP rejected");
	}
	{
		BufferLayout b = base.buffers;
		b.frameBytes = kMaxFrameBytes + 65536ULL;
		expect(validate_secondary_buffers(b) == Status::InvalidArgs, "oversized frameBytes rejected");
	}
}

void test_vram_mc_bar0_conversions() {
	using namespace rdna4secplane;

	constexpr uint64_t kVramStart = 0x8000000000ULL;
	constexpr uint64_t kAllocOff  = 24ULL << 20;
	constexpr uint64_t kFrameBytes = 8ULL << 20;
	constexpr uint64_t kVramBases[2] = { 16ULL << 20, 64ULL << 20 };
	constexpr uint64_t kBar0Limits[2] = { 256ULL << 20, 16ULL << 30 };

	for (uint64_t vramBase : kVramBases) {
		for (uint64_t bar0Limit : kBar0Limits) {
			const uint64_t gpuVaA = kVramStart + vramBase + kAllocOff;
			const uint64_t gpuVaB = gpuVaA + kFrameBytes;

			uint64_t priMc = 0ULL;
			expect(bar0_off_to_mc(kVramStart, 0x00100000ULL, bar0Limit, &priMc) &&
			       priMc == kVramStart + 0x00100000ULL,
			       "console BAR0 offset converts to MC using vram_start");

			BufferLayout good {};
			good.mcA = gpuVaA;
			good.mcB = gpuVaB;
			good.frameBytes = kFrameBytes;
			good.vramMcBase = kVramStart;
			good.bar0LimitBytes = bar0Limit;
			good.primaryMc = priMc;
			good.primaryBytes = 8ULL << 20;
			expect(validate_secondary_buffers(good) == Status::Ok,
			       "real RDNA4 vram_start layout passes validate_secondary_buffers");

			// Passing BAR0 workspace offset (vramBase) as vramMcBase must fail with BufferOutsideBar0.
			BufferLayout buggy = good;
			buggy.vramMcBase = vramBase;
			expect(validate_secondary_buffers(buggy) == Status::BufferOutsideBar0,
			       "BAR0 workspace offset passed as vramMcBase fails with BufferOutsideBar0");

			// Roundtrip BAR0 offset <-> MC address using vram_start.
			uint64_t offA = 0ULL, offB = 0ULL, rtMcA = 0ULL, rtMcB = 0ULL;
			expect(mc_to_bar0_off(kVramStart, gpuVaA, kFrameBytes, bar0Limit, &offA) &&
			       offA == vramBase + kAllocOff,
			       "mc_to_bar0_off extracts exact BAR0 offset for buffer A");
			expect(mc_to_bar0_off(kVramStart, gpuVaB, kFrameBytes, bar0Limit, &offB) &&
			       offB == vramBase + kAllocOff + kFrameBytes,
			       "mc_to_bar0_off extracts exact BAR0 offset for buffer B");
			expect(bar0_off_to_mc(kVramStart, offA, bar0Limit, &rtMcA) && rtMcA == gpuVaA,
			       "bar0_off_to_mc roundtrips buffer A MC");
			expect(bar0_off_to_mc(kVramStart, offB, bar0Limit, &rtMcB) && rtMcB == gpuVaB,
			       "bar0_off_to_mc roundtrips buffer B MC");

			// Using vramBase instead of vram_start fails closed on reverse conversion.
			uint64_t badOff = 0xDEADBEEFULL;
			expect(!mc_to_bar0_off(vramBase, gpuVaA, kFrameBytes, bar0Limit, &badOff) && badOff == 0ULL,
			       "mc_to_bar0_off rejects vramBase as MC base");

			// Exact upper boundary of BAR0 succeeds; 1 byte past fails closed.
			const uint64_t endOff = bar0Limit - kFrameBytes;
			uint64_t endMc = 0ULL, endRt = 0ULL;
			expect(bar0_off_to_mc(kVramStart, endOff, bar0Limit, &endMc) &&
			       mc_to_bar0_off(kVramStart, endMc, kFrameBytes, bar0Limit, &endRt) &&
			       endRt == endOff,
			       "exact BAR0 upper boundary roundtrips cleanly");
			uint64_t overOff = 0xCAFEULL;
			expect(!mc_to_bar0_off(kVramStart, endMc + 1ULL, kFrameBytes, bar0Limit, &overOff) &&
			       overOff == 0ULL,
			       "mc_to_bar0_off fails closed 1 byte past BAR0 limit");
		}
	}

	// Fail-closed guards: zero vramMcBase, zero limit/bytes, null outputs, out-of-bounds, overflow.
	uint64_t out = 0x1234ULL;
	expect(!bar0_off_to_mc(0ULL, 0ULL, 256ULL << 20, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects vramMcBase==0");
	out = 0x1234ULL;
	expect(!bar0_off_to_mc(kVramStart, 0ULL, 0ULL, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects bar0Limit==0");
	expect(!bar0_off_to_mc(kVramStart, 0ULL, 256ULL << 20, nullptr),
	       "bar0_off_to_mc rejects null output");
	out = 0x1234ULL;
	expect(!bar0_off_to_mc(kVramStart, 256ULL << 20, 256ULL << 20, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects bar0Off == bar0Limit");
	out = 0x1234ULL;
	expect(!bar0_off_to_mc(UINT64_MAX - (1ULL << 20), 65536ULL, 256ULL << 20, &out) && out == 0ULL,
	       "bar0_off_to_mc rejects vramMcBase + bar0Limit overflow");

	out = 0x1234ULL;
	expect(!mc_to_bar0_off(0ULL, kVramStart, 65536ULL, 256ULL << 20, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects vramMcBase==0");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(kVramStart, kVramStart, 0ULL, 256ULL << 20, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects bytes==0");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(kVramStart, kVramStart, 65536ULL, 0ULL, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects bar0Limit==0");
	expect(!mc_to_bar0_off(kVramStart, kVramStart, 65536ULL, 256ULL << 20, nullptr),
	       "mc_to_bar0_off rejects null output");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(kVramStart, kVramStart - 65536ULL, 65536ULL, 256ULL << 20, &out) && out == 0ULL,
	       "mc_to_bar0_off rejects mc < vramMcBase");
	out = 0x1234ULL;
	expect(!mc_to_bar0_off(UINT64_MAX - (1ULL << 20), UINT64_MAX - 4096ULL, 65536ULL, 256ULL << 20, &out) &&
	       out == 0ULL,
	       "mc_to_bar0_off rejects mc + bytes overflow");
}

void test_hazard_guard() {
	using namespace rdna4secplane;
	MockPlaneHw mock;
	mock.init(1u, 1u);
	const PlaneHw hw = mock.hw();
	expect(is_hazard_seg(2u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2), "is_hazard_seg flags ODM_MEM_PWR_CTRL2");
	expect(!is_hazard_seg(1u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2), "is_hazard_seg ignores non-seg2");
	expect(safe_rd(hw, 2u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2) == 0xFFFFFFFFu, "safe_rd blocks ODM_MEM_PWR_CTRL2");
	expect(!safe_wr(hw, 2u, rdna4dcn_hazard::kSeg2OdmMemPwrCtrl2, 0u), "safe_wr blocks ODM_MEM_PWR_CTRL2");
	expect(mock.hazardTouches == 0u, "underlying MMIO callback never invoked for ODM_MEM_PWR_CTRL2");
}

void test_happy_bringup_all_secondary_pipes() {
	using namespace rdna4secplane;
	for (uint32_t pipe = 1u; pipe < kNumPipes; ++pipe) {
		const uint32_t otg = pipe;
		MockPlaneHw mock;
		mock.domainStartsOff = (pipe == 2u);
		mock.init(pipe, otg, /*primaryPipe=*/0u, /*detPri=*/14u, /*detSec=*/3u);
		const BringupConfig cfg = makeValidConfig(pipe, otg);

		const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
		expect(r.status == Status::Ok, "secondary plane bringup succeeds");
		expect(!r.rolledBack && r.drainedOk, "happy path does not roll back");
		expect(r.observedEarliestMc == cfg.buffers.mcA, "EARLIEST_INUSE matches mcA");
		expect(r.observedDetCur == 3u, "DET_CUR verified at planned 3 segments");
		expect(mock.deniedWrites == 0u, "zero allowlist-denied writes during secondary bringup");
		expect(mock.hazardTouches == 0u, "zero hazard register touches");
		expect(mock.optcSoftResetWrites == 0u, "OPTC SOFT_RESET bit 0 never touched");
		expect(mock.gatedDppReads == 0u, "DSCL/CM never read before DPP_TOP_CONTROL clock enable");

		const uint32_t hb = pipe * kSeg2HubpStride;
		const uint32_t db = pipe * kSeg2DppStride;
		const uint32_t ob = otg * kSeg2OtgStride;
		const uint32_t dpgB = otg * kSeg2DpgStride;
		const uint32_t mb = pipe * kSeg3MpccStride;
		const uint32_t muxReg = kSeg3MpcOut0Mux + otg * kSeg3MpcOutStride;
		const uint32_t cscReg = kSeg3MpcOut0CscMode + otg * kSeg3MpcOutCscStride;

		// Verify exact bringup sequence ordering.
		const int iDppClk = mock.findWriteIndex(1u, kSeg1DppClkCtrl);
		const int iBlank  = mock.findWriteIndex(2u, kSeg2Hubp0Cntl + hb);
		const int iHubpClk = mock.findWriteIndex(2u, kSeg2Hubp0ClkCntl + hb);
		const int iDppTop = mock.findWriteIndex(2u, kSeg2DppTop0Control + db);
		const int iLbMem  = mock.findWriteIndex(2u, kSeg2Dscl0LbMemCtrl + db);
		const int iCmCtl  = mock.findWriteIndex(2u, kSeg2Cm0Control + db);
		const int iOppCtl = mock.findWriteIndex(2u, kSeg2OppPipe0Control + dpgB);
		const int iDpgR   = mock.findWriteIndex(2u, kSeg2Dpg0ColourR + dpgB);
		const int iLock   = mock.findWriteIndex(2u, kSeg2Otg0MasterLock + ob);
		const int iAddrHi = mock.findWriteIndex(2u, kSeg2HubpReq0PriAddrHi + hb);
		const int iAddrLo = mock.findWriteIndex(2u, kSeg2HubpReq0PriAddrLo + hb);
		const int iMpcc   = mock.findWriteIndex(3u, kSeg3Mpcc0Control + mb);
		const int iMux    = mock.findWriteIndex(3u, muxReg);
		const int iCsc    = mock.findWriteIndex(3u, cscReg);
		const int iUnblank = mock.findWriteIndex(2u, kSeg2Hubp0Cntl + hb, iLock);
		const int iUnlock = mock.findWriteIndex(2u, kSeg2Otg0MasterLock + ob, iLock);
		const int iDpgOff = mock.findWriteIndex(2u, kSeg2Dpg0Control + dpgB, iUnlock);

		expect(iDppClk >= 0 && iBlank > iDppClk && iHubpClk > iBlank,
		       "order: DPPCLK -> BLANK_EN=1 -> HUBP_CLK");
		expect(iDppTop > iHubpClk && iLbMem > iDppTop && iCmCtl > iDppTop && iOppCtl > iCmCtl && iDpgR > iOppCtl,
		       "order: DPP_TOP clock -> DSCL/CM -> OPP clock -> DPG");
		expect(iLock > iDpgR && iAddrHi > iLock && iAddrLo == iAddrHi + 1,
		       "order: atomic OTG lock -> ADDR HI immediately before ADDR LO");
		expect(iMpcc > iAddrLo && iMux > iMpcc && iCsc > iMux && iUnblank > iCsc && iUnlock > iUnblank,
		       "order: MPCC + MPC_OUT_MUX + MPC_OUT_CSC (stride 0x0d) + UNBLANK inside OTG lock");
		expect(iDpgOff > iUnlock && mock.writes[static_cast<size_t>(iDpgOff)].val == 0u,
		       "order: DPG disabled only after unlock + verification");
	}
}

void test_verification_failures_and_rollback() {
	using namespace rdna4secplane;
	{
		MockPlaneHw lost;
		lost.init(1u, 1u);
		const uint32_t hclk = kSeg2Hubp0ClkCntl + kSeg2HubpStride;
		lost.regs[MockPlaneHw::key(2u, hclk)] = UINT32_MAX;
		const auto result = bringup_secondary_plane(lost.hw(), makeValidConfig(1u, 1u));
		expect(result.status == Status::MmioUnavailable && !result.rolledBack && !result.drainedOk &&
		       !lost.writes.empty() && lost.writes.back().off == kSeg2Hubp0Cntl + kSeg2HubpStride,
		       "unreadable HUBP clock stops plane programming without rollback or freeing live storage");
	}

	auto runCase = [&](const char *name, auto configureFault, Status wantStatus, bool wantDrained) {
		MockPlaneHw mock;
		configureFault(mock);
		mock.init(2u, 2u, /*primaryPipe=*/0u, /*detPri=*/14u, /*detSec=*/3u);
		const BringupConfig cfg = makeValidConfig(2u, 2u);
		const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
		expect(r.status == wantStatus, name);
		expect(r.rolledBack, "failure triggers fail-closed rollback");
		expect(r.drainedOk == wantDrained, "rollback reports exact NO_OUTSTANDING_REQ drain status");
		expect(mock.deniedWrites == 0u, "rollback writes stay 100% allowlisted");
		expect(mock.hazardTouches == 0u, "rollback never touches ODM_MEM_PWR_CTRL2");

		const uint32_t hb = 2u * kSeg2HubpStride;
		const uint32_t dpgB = 2u * kSeg2DpgStride;
		const uint32_t mb = 2u * kSeg3MpccStride;
		expect(mock.regs[MockPlaneHw::key(2u, kSeg2Dpg0Control + dpgB)] == kDpgSolidBlankCtrl,
		       "rollback restores DPG solid blank");
		expect((mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + hb)] & kHubpBlankEnMask) != 0u,
		       "rollback blanks HUBP");
		expect((mock.regs[MockPlaneHw::key(3u, kSeg3Mpcc0TopSel + mb)] & 0x0fu) == 0x0fu,
		       "rollback detaches MPCC");
		expect((mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0ClkCntl + hb)] & kHubpClkEnableMask) == 0u,
		       "rollback gates HUBP clock");
		expect((mock.regs[MockPlaneHw::key(1u, kSeg1DppClkCtrl)] & (1u << 6)) == 0u,
		       "rollback disables DPPCLK");
		if (wantDrained) {
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PriAddrLo + hb)] == 0u &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PriAddrHi + hb)] == 0u,
			       "drained rollback zeroes primary surface address");
		} else {
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PriAddrLo + hb)] != 0u,
			       "undrained rollback preserves surface address rather than zeroing live DMA");
		}
	};

	runCase("FLIP_PENDING stuck triggers rollback",
	        [](MockPlaneHw &m) { m.flipStuck = true; },
	        Status::FlipPendingTimeout, true);
	runCase("EARLIEST_INUSE mismatch triggers rollback",
	        [](MockPlaneHw &m) { m.earliestMismatch = true; },
	        Status::EarliestMismatch, true);
	runCase("DET over 21-segment CRB budget triggers rollback",
	        [](MockPlaneHw &m) { m.detOverflow = true; },
	        Status::DetBudgetMismatch, true);
	runCase("COMPBUF CONFIG_ERROR triggers rollback",
	        [](MockPlaneHw &m) { m.compbufCfgErr = true; },
	        Status::DetBudgetMismatch, true);
	runCase("HUBP underflow triggers rollback",
	        [](MockPlaneHw &m) { m.hubpUnderflow = true; },
	        Status::UnderflowDetected, true);
	runCase("OPTC underflow triggers rollback",
	        [](MockPlaneHw &m) { m.optcUnderflow = true; },
	        Status::UnderflowDetected, true);
	runCase("DPG pending stuck triggers rollback",
	        [](MockPlaneHw &m) { m.dpgPendingStuck = true; },
	        Status::DpgPendingTimeout, true);
	runCase("NO_OUTSTANDING_REQ timeout escalates to RollbackDrainTimeout",
	        [](MockPlaneHw &m) { m.earliestMismatch = true; m.drainTimeout = true; },
	        Status::RollbackDrainTimeout, false);
}

void test_flip_and_blank() {
	using namespace rdna4secplane;
	MockPlaneHw mock;
	mock.init(1u, 1u);
	const BringupConfig cfg = makeValidConfig(1u, 1u);
	const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
	expect(r.status == Status::Ok, "bringup before flip/blank succeeds");

	expect(flip_secondary_plane(mock.hw(), 1u, cfg.buffers.mcB), "flip A -> B succeeds");
	expect(!flip_secondary_plane(mock.hw(), 1u, cfg.buffers.mcB + 4096ULL), "unaligned flip rejected");
	expect(set_secondary_plane_blank(mock.hw(), 1u, true), "blank waits for NO_OUTSTANDING_REQ");
	expect(set_secondary_plane_blank(mock.hw(), 1u, false), "unblank succeeds");

	mock.drainTimeout = true;
	expect(!set_secondary_plane_blank(mock.hw(), 1u, true), "blank fails closed if NO_OUTSTANDING_REQ times out");

	// Steps 6a/6b/6c/7 and flip_secondary_plane: 25 ms delayed VUPDATE latches (> old 20 ms cap)
	// must all succeed within the 50 ms adaptive budget using 1 ms sleep steps.
	MockPlaneHw delayed;
	delayed.flipLatchDelayUs = 25000u;
	delayed.earliestLatchDelayUs = 28000u;
	delayed.detLatchDelayUs = 30000u;
	delayed.dpgLatchDelayUs = 25000u;
	delayed.init(1u, 1u, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/6u);
	BringupConfig delayedCfg = makeValidConfig(1u, 1u);
	delayedCfg.plannedDetSegs = 6u;
	const BringupResult dr = bringup_secondary_plane(delayed.hw(), delayedCfg);
	expect(dr.status == Status::Ok && dr.observedDetCur == 6u &&
	       dr.observedEarliestMc == delayedCfg.buffers.mcA && delayed.sleepStepCount >= 40u,
	       "Steps 6a/6b/6c/7 adaptively poll delayed 25+ ms VUPDATE latches within 50 ms budget");

	const uint32_t sleepsBeforeFlip = delayed.sleepStepCount;
	expect(flip_secondary_plane(delayed.hw(), 1u, delayedCfg.buffers.mcB) &&
	       delayed.sleepStepCount > sleepsBeforeFlip,
	       "flip_secondary_plane adaptively polls delayed 28 ms flip within 50 ms budget");
}

void test_power_domain_ip_request_rmw() {
	using namespace rdna4secplane;

	struct IpReqMock {
		uint32_t ipReq { 0u };
		uint32_t pgCfg { 1u << 8 };
		uint32_t pgStat { 0x80000000u };
		uint32_t gates { 8u };
		bool failPgCfg { false };
		static uint32_t rd(void *c, uint32_t seg, uint32_t off) {
			auto *m = static_cast<IpReqMock *>(c);
			if (seg == 1u && off == kSeg1DccgGateDisable6) return m->gates;
			if (seg != 2u) return 0u;
			if (off == kSeg2DcIpReqCntl) return m->ipReq;
			if (off == kSeg2Domain0PgConfig + 2u) return m->failPgCfg ? 0xFFFFFFFFu : m->pgCfg;
			if (off == kSeg2Domain0PgStatus + 2u) return m->pgStat;
			return 0u;
		}
		static bool wr(void *c, uint32_t seg, uint32_t off, uint32_t val) {
			auto *m = static_cast<IpReqMock *>(c);
			if (seg == 1u && off == kSeg1DccgGateDisable6) {
				m->gates = val;
				return true;
			}
			if (seg != 2u) return false;
			if (off == kSeg2DcIpReqCntl) {
				m->ipReq = val;
				return true;
			}
			if (off == kSeg2Domain0PgConfig + 2u) {
				if (m->gates != 10u || !(m->ipReq & 1u)) return false;
				m->pgCfg = val;
				if ((val & 1u) != 0u && (val & (1u << 8)) == 0u) {
					m->pgStat = 0u;
					// Simulate another power-domain bit toggling concurrently while IP_REQUEST_EN=1.
					m->ipReq |= (1u << 4);
				}
				return true;
			}
			return true;
		}
	};

	IpReqMock okMock {};
	PlaneHw hwOk { &okMock, IpReqMock::rd, IpReqMock::wr, nullptr };
	expect(ensure_pipe_power_domain_on(hwOk, 1u) && okMock.ipReq == (1u << 4),
	       "ensure_pipe_power_domain_on restores DC_IP_REQUEST_CNTL bit 0 via RMW preserving concurrent bits");

	IpReqMock failMock {};
	failMock.failPgCfg = true;
	PlaneHw hwFail { &failMock, IpReqMock::rd, IpReqMock::wr, nullptr };
	expect(!ensure_pipe_power_domain_on(hwFail, 1u) && (failMock.ipReq & 1u) == 0u,
	       "unreadable PG_CONFIG aborts before raising DC_IP_REQUEST_CNTL");
}

void test_cold_start_primary_plane_bringup() {
	using namespace rdna4secplane;

	constexpr uint64_t kVramStart = 0x8000000000ULL;
	constexpr uint64_t kConsoleOff = 0x00100000ULL;

	BringupConfig cfg = makeValidConfig(0u, 0u);
	cfg.primaryPipe = kNoPrimaryPipe;
	cfg.coldStartPrimary = true;
	cfg.plannedDetSegs = 14u;
	cfg.buffers.vramMcBase = kVramStart;
	cfg.buffers.bar0LimitBytes = 256ULL << 20;
	cfg.buffers.primaryMc = 0ULL;
	cfg.buffers.primaryBytes = 0ULL;
	expect(bar0_off_to_mc(kVramStart, kConsoleOff, cfg.buffers.bar0LimitBytes, &cfg.buffers.mcA) &&
	       cfg.buffers.mcA == kVramStart + kConsoleOff,
	       "cold-start primary derives console MC from vram_start + console BAR0 offset");
	cfg.buffers.mcB = 0ULL;

	// Single-buffer validation: accepted iff allowSingleBuffer == true.
	expect(validate_secondary_buffers(cfg.buffers, false) == Status::BufferUnaligned,
	       "secondary plane still requires distinct A/B buffers when allowSingleBuffer=false");
	expect(validate_secondary_buffers(cfg.buffers, true) == Status::Ok,
	       "primary cold-start accepts single boot console buffer when allowSingleBuffer=true");

	// Full primary cold-start on pipe=0, otg=0 with zeroed HUBP VM aperture registers:
	// must synthesize VM aperture from vram_start/bar0LimitBytes and succeed allowlisted.
	MockPlaneHw mock;
	mock.domainStartsOff = true;
	mock.init(0u, 0u, /*primaryPipe=*/0u, /*detPri=*/0u, /*detSec=*/14u);
	// Simulate unlit GOP: clear all HUBP VM aperture registers across every pipe.
	for (uint32_t p = 0u; p < 4u; ++p) {
		const uint32_t hb = p * kSeg2HubpStride;
		mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperLo + hb)] = 0u;
		mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperHi + hb)] = 0u;
		mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmL1Tlb + hb)] = 0u;
	}

	const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
	expect(r.status == Status::Ok && !r.rolledBack,
	       "cold-start primary plane bringup succeeds on pipe0/otg0 with zeroed GOP VM state");
	expect(mock.deniedWrites == 0u && mock.hazardTouches == 0u,
	       "cold-start primary plane bringup stays 100% allowlisted and hazard-free");
	const uint32_t wantVmLo = static_cast<uint32_t>((kVramStart >> 18) & 0x3FFFFFFFu);
	const uint32_t wantVmHi =
	    static_cast<uint32_t>(((kVramStart + cfg.buffers.bar0LimitBytes - 1ULL) >> 18) & 0x3FFFFFFFu);
	expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperLo)] == wantVmLo &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0VmAperHi)] == wantVmHi,
	       "cold-start primary synthesizes HUBP0 VM_APER_LO/HI from vram_start + BAR0 limit");
	expect(r.observedDetCur == 14u && r.observedEarliestMc == cfg.buffers.mcA,
	       "cold-start primary verifies DET segments and earliest in-use console MC address");
	expect((r.observedHubpCntl & kHubpUnderflowClear) == 0u &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2Dpg0Control)] == 0u,
	       "HUBP underflow clear bit is pulsed (not left set) and DPG is disabled before live underflow check");
}

struct TimingProfile {
	const char *name;
	uint32_t width;
	uint32_t height;
	uint32_t hTotal;
	uint32_t vTotal;
	uint32_t hBlankStart;
	uint32_t hBlankEnd;
	uint32_t vBlankStart;
	uint32_t vBlankEnd;
	uint32_t pixelClockKhz;
	uint32_t pipe;
	uint32_t otg;
	uint32_t detSegs;
	uint32_t dchubRefKhz;
	int32_t  planeDepth;
};

rdna4secplane::BringupConfig makeProfileConfig(const TimingProfile &p) {
	rdna4secplane::BringupConfig cfg = makeValidConfig(p.pipe, p.otg);
	cfg.width = p.width;
	cfg.height = p.height;
	cfg.pitchPx = rdna4secplane::aligned_pitch_px(p.width);
	cfg.hTotal = p.hTotal;
	cfg.vTotal = p.vTotal;
	cfg.hBlankStart = p.hBlankStart;
	cfg.hBlankEnd = p.hBlankEnd;
	cfg.vBlankStart = p.vBlankStart;
	cfg.vBlankEnd = p.vBlankEnd;
	cfg.pixelClockKhz = p.pixelClockKhz;
	cfg.dchubRefClkKhz = p.dchubRefKhz;
	cfg.plannedDetSegs = p.detSegs;
	cfg.planeDepth = p.planeDepth;
	const uint64_t frameBytes =
	    (static_cast<uint64_t>(cfg.pitchPx) * 4ULL * static_cast<uint64_t>(cfg.height) + 0xFFFFULL) & ~0xFFFFULL;
	cfg.buffers.frameBytes = frameBytes;
	cfg.buffers.mcA = cfg.buffers.vramMcBase + 0x04000000ULL;
	cfg.buffers.mcB = cfg.buffers.mcA + frameBytes;
	return cfg;
}

void buildDmlRegsForProfile(const TimingProfile &p,
                            rdna4dml::PipeHubpRegs &hubp,
                            rdna4det::HubpTtuTiming &ttu) {
	hubp = rdna4dml::PipeHubpRegs {};
	ttu = rdna4det::HubpTtuTiming {};
	const uint32_t refKhz = p.dchubRefKhz ? p.dchubRefKhz : 50000u;
	const uint32_t perLine = static_cast<uint32_t>(
	    (static_cast<uint64_t>(p.hTotal) * refKhz) / p.pixelClockKhz);
	const uint32_t reqsPerLine = (p.width + 63u) / 64u;
	const uint32_t refPerReq = static_cast<uint32_t>(
	    ((static_cast<uint64_t>(p.hTotal) * refKhz) << 10) /
	    (static_cast<uint64_t>(p.pixelClockKhz) * reqsPerLine));

	hubp.valid = true;
	hubp.plane1BaseAddress = 0x12u;
	hubp.drqExpansionMode = 0u; // 32 KiB chunk
	hubp.prqExpansionMode = 1u;
	hubp.mrqExpansionMode = 1u;
	hubp.crqExpansionMode = 1u;
	hubp.chunkSize = 4u;          // 32 KiB pixel chunk
	hubp.minChunkSize = 0u;
	hubp.dpteGroupSize = 2u;      // 4 KiB dPTE group
	hubp.mpteGroupSize = 1u;
	hubp.swathHeight = 0u;        // linear 1-line swath
	hubp.pteRowHeightLinear = 3u;
	hubp.refcycHBlankEnd = static_cast<uint32_t>((static_cast<uint64_t>(p.hBlankEnd) * refKhz) / p.pixelClockKhz);
	hubp.dlgVBlankEnd = p.vBlankEnd;
	hubp.minDstYNextStart = (p.height + 4u) << 2; // U16.2
	hubp.refcycPerHTotal = static_cast<uint32_t>(((static_cast<uint64_t>(p.hTotal) * refKhz) << 8) / p.pixelClockKhz);
	hubp.refcycXAfterScaler = 12u;
	hubp.dstYAfterScaler = 1u;
	hubp.refFreqToPixFreq = static_cast<uint32_t>((static_cast<uint64_t>(refKhz) << 19) / p.pixelClockKhz);
	hubp.dstYPrefetch = 48u;             // 12.0 lines in U6.2
	hubp.vratioPrefetch = 0x000a0000u;   // 1.25 in U3.19
	hubp.vratioPrefetchC = 0u;
	hubp.dstYPerVmVblank = 8u;
	hubp.dstYPerRowVblank = 12u;
	hubp.refcycPerPteGroupVblankL = 320u;
	hubp.refcycPerMetaChunkVblankL = 0u;
	hubp.dstYPerVmFlip = 4u;
	hubp.dstYPerRowFlip = 8u;
	hubp.refcycPerPteGroupFlipL = 160u;
	hubp.refcycPerMetaChunkFlipL = 0u;
	hubp.dstYPerPteRowNomL = 64u;
	hubp.refcycPerPteGroupNomL = 640u;
	hubp.dstYPerMetaRowNomL = 0u;
	hubp.refcycPerMetaChunkNomL = 0u;
	hubp.refcycPerLineDeliveryPreL = (perLine > 4u) ? (perLine - 2u) : perLine;
	hubp.refcycPerLineDeliveryPreC = 0u;
	hubp.refcycPerLineDeliveryL = perLine;
	hubp.refcycPerLineDeliveryC = 0u;
	hubp.dstYDeltaDrqLimit = 0x7fffu;
	hubp.minTtuVblank = perLine * 2u;
	hubp.qosLevelFlip = 14u;

	ttu.qosLevelLowWm = 0u;
	ttu.qosLevelHighWm = (perLine * 4u > 0x3fffu) ? 0x3fffu : (perLine * 4u);
	ttu.refcycPerReqDelivery = refPerReq;
	ttu.qosLevelFixed = 8u;
	ttu.qosRampDisable = false;
	ttu.refcycPerReqDeliveryPre = (refPerReq > 8u) ? (refPerReq - 8u) : refPerReq;
}

void test_dml21_and_fallback_across_profiles() {
	using namespace rdna4secplane;

	static const TimingProfile kProfiles[] = {
		{ "3840x2160@60-8b",  3840u, 2160u, 4400u, 2250u, 4016u, 384u, 2242u, 82u, 594000u, 2u, 2u, 10u, 50000u, 0 },
		{ "2560x1440@120-10b", 2560u, 1440u, 2720u, 1525u, 2640u,  80u, 1517u, 77u, 497750u, 1u, 1u,  6u, 50000u, 1 },
		{ "1920x1080@60-8b",  1920u, 1080u, 2200u, 1125u, 2112u, 192u, 1121u, 41u, 148500u, 3u, 3u,  2u, 24000u, 0 },
		{ "2560x1600@60-10b", 2560u, 1600u, 2720u, 1646u, 2640u,  80u, 1640u, 40u, 268627u, 2u, 1u,  5u, 50000u, 1 },
	};

	for (const TimingProfile &prof : kProfiles) {
		const uint32_t hb = prof.pipe * kSeg2HubpStride;
		const uint32_t db = prof.pipe * kSeg2DppStride;
		const uint32_t wantFmt = (prof.planeDepth == 1) ? 10u : 8u;

		// A. DML 2.1 solved path.
		{
			MockPlaneHw mock;
			mock.init(prof.pipe, prof.otg, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/prof.detSegs);
			BringupConfig cfg = makeProfileConfig(prof);
			rdna4dml::PipeHubpRegs dmlHubp {};
			rdna4det::HubpTtuTiming dmlTtu {};
			buildDmlRegsForProfile(prof, dmlHubp, dmlTtu);
			cfg.dmlHubp = &dmlHubp;
			cfg.dmlTtu = &dmlTtu;

			const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
			expect(r.status == Status::Ok && !r.rolledBack && r.observedDetCur == prof.detSegs,
			       "DML 2.1 secondary bringup succeeds across generic timing profiles");
			expect(mock.deniedWrites == 0u && mock.hazardTouches == 0u && mock.gatedDppReads == 0u,
			       "DML 2.1 secondary bringup stays allowlisted, hazard-free, and clock-safe");

			// Pixel format (8-bit vs 10-bit) + CNVC alpha LUT + HUBPRET crossbar + plane1Base.
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0SurfConfig + hb)] == wantFmt &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2Cnvc0PixFmt + db)] == wantFmt,
			       "HUBP and CNVC pixel format match planeDepth (8=ARGB8888, 10=ARGB2101010)");
			const uint32_t alphaLut = mock.regs[MockPlaneHw::key(2u, kSeg2Cnvc0Alpha2BitLut + db)];
			expect(prof.planeDepth == 1 ? (alphaLut == 0xffaa5500u) : (alphaLut == 0u),
			       "10-bit planeDepth programs CNVC 2-bit alpha LUT while 8-bit leaves it untouched");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpRet0Control + hb)] ==
			           (0x00e40000u | ((dmlHubp.plane1BaseAddress << 4) & rdna4modeset::kHubpRetPlane1BaseMask)),
			       "HUBPRET_CONTROL preserves ARGB crossbar and applies DML plane1BaseAddress");

			// DML 2.1 REQ_SIZE_CONFIG, EXP_MODE, DLG (24.8 REFCYC_PER_HTOTAL, 0x0651/0x0652), FLIP/NOM, TTU.
			const uint32_t wantReqCfg =
			    (dmlHubp.swathHeight & 0x7u) | ((dmlHubp.pteRowHeightLinear & 0x7u) << 4) |
			    ((dmlHubp.chunkSize & 0x7u) << 8) | ((dmlHubp.minChunkSize & 0x3u) << 11) |
			    ((dmlHubp.dpteGroupSize & 0x7u) << 20) | ((dmlHubp.mpteGroupSize & 0x7u) << 24);
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0ReqSizeCfg + hb)] == wantReqCfg,
			       "REQ_SIZE_CONFIG matches DML 2.1 output rather than hardcoded constant");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0ExpMode + hb)] == 0x54u,
			       "EXP_MODE matches DML 2.1 expansion settings");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0DstDim + hb)] == dmlHubp.refcycPerHTotal &&
			       dmlHubp.refcycPerHTotal ==
			           (((static_cast<uint64_t>(prof.hTotal) * prof.dchubRefKhz) << 8) / prof.pixelClockKhz),
			       "DST_DIMENSIONS (0x063d) carries exact 24.8 fixed-point REFCYC_PER_HTOTAL");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0Blank1 + hb)] == dmlHubp.minDstYNextStart &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0Blank1 + hb)] > 1u,
			       "BLANK_OFFSET_1 programs DML 2.1 minDstYNextStart");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PerLinePre + hb)] == dmlHubp.refcycPerLineDeliveryPreL &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PerLine + hb)] == dmlHubp.refcycPerLineDeliveryL,
			       "PER_LINE_DELIVERY_PRE (0x0651) and PER_LINE_DELIVERY (0x0652) match DML 2.1");
			expect(mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2HubpReq0Flip0 + hb)] ==
			           (dmlHubp.dstYPerVmFlip | (dmlHubp.dstYPerRowFlip << 8)) &&
			       mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2HubpReq0Nom0 + hb)] == dmlHubp.dstYPerPteRowNomL,
			       "FLIP and NOM DLG registers are programmed from DML 2.1");
			const uint32_t gTtu = mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0GlobalTtu + hb)];
			expect((gTtu >> 28) == 14u && (gTtu & 0x00ffffffu) == dmlHubp.minTtuVblank,
			       "GLOBAL_TTU_CNTL programs QOS_LEVEL_FLIP=14 and DML minTtuVblank");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0TtuQosWm + hb)] ==
			           (dmlTtu.qosLevelLowWm | (dmlTtu.qosLevelHighWm << 16)) &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0SurfTtu0 + hb)] ==
			           (dmlTtu.refcycPerReqDelivery | (dmlTtu.qosLevelFixed << 24)) &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0SurfTtu1 + hb)] == dmlTtu.refcycPerReqDeliveryPre,
			       "TTU_QOS_WM and SURF0_TTU_CNTL0/1 programmed via rdna4det::program_hubp_ttu");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2Dscl0SclMode + db)] == 0u &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2Dscl0RecoutSize + db)] == ((prof.height << 16) | prof.width) &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2Dscl0LbMemCtrl + db)] == rdna4modeset::kDsclLbMemoryCtrlDefault,
			       "DSCL unity bypass configured cleanly via programDsclUnityBypass");
		}

		// B. Timing-derived fallback path (dmlHubp == nullptr, dmlTtu == nullptr).
		{
			MockPlaneHw mock;
			mock.init(prof.pipe, prof.otg, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/prof.detSegs);
			BringupConfig cfg = makeProfileConfig(prof);
			cfg.dmlHubp = nullptr;
			cfg.dmlTtu = nullptr;

			const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
			expect(r.status == Status::Ok && !r.rolledBack,
			       "timing-derived fallback secondary bringup succeeds across generic profiles");
			expect(mock.deniedWrites == 0u && mock.hazardTouches == 0u && mock.gatedDppReads == 0u,
			       "fallback secondary bringup stays allowlisted, hazard-free, and clock-safe");

			const uint32_t effRef = prof.dchubRefKhz ? prof.dchubRefKhz : 50000u;
			const uint32_t wantRefHTotal = static_cast<uint32_t>(
			    ((static_cast<uint64_t>(prof.hTotal) * effRef) << 8) / prof.pixelClockKhz);
			const uint32_t wantPerLine = static_cast<uint32_t>(
			    (static_cast<uint64_t>(prof.hTotal) * effRef) / prof.pixelClockKhz);
			const uint32_t reqsPerLine = (prof.width + 63u) / 64u;
			const uint32_t wantRefPerReq = static_cast<uint32_t>(
			    ((static_cast<uint64_t>(prof.hTotal) * effRef) << 10) /
			    (static_cast<uint64_t>(prof.pixelClockKhz) * reqsPerLine));
			const uint32_t wantHighWm = (wantPerLine * 4u > 0x3fffu) ? 0x3fffu : (wantPerLine * 4u);

			expect(mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0ReqSizeCfg + hb)] == rdna4modeset::kConservativeReqSizeCfg,
			       "fallback uses conservative REQ_SIZE_CONFIG on reset HUBP");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0ExpMode + hb)] == 0x56u,
			       "fallback programs 4x DRQ expansion matching 8 KiB chunk");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0DstDim + hb)] == wantRefHTotal,
			       "fallback DST_DIMENSIONS (0x063d) carries 24.8 fixed-point << 8 scaling");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0Blank1 + hb)] == ((prof.height << 2) & 0x3ffffu),
			       "fallback BLANK_OFFSET_1 derives U16.2 min_dst_y_next_start from height");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PerLinePre + hb)] == wantPerLine &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0PerLine + hb)] == wantPerLine,
			       "fallback programs 0x0651 and 0x0652 per-line delivery cycles");
			const uint32_t gTtu = mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0GlobalTtu + hb)];
			expect((gTtu >> 28) == 14u && (gTtu & 0x00ffffffu) == wantPerLine,
			       "fallback GLOBAL_TTU_CNTL sets QOS_LEVEL_FLIP=14 and timing-derived minTtuVblank");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0TtuQosWm + hb)] == (wantHighWm << 16) &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0SurfTtu0 + hb)] == (wantRefPerReq | (8u << 24)) &&
			       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0SurfTtu1 + hb)] == wantRefPerReq,
			       "fallback programs timing-derived TTU watermarks and request delivery cycles");
			expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpRet0Control + hb)] == 0x00e40000u,
			       "fallback preserves ARGB crossbar in HUBPRET_CONTROL");
		}
	}

	// Fail-closed validation: invalid planeDepth and out-of-range plannedDetSegs rejected before MMIO.
	{
		MockPlaneHw mock;
		mock.init(1u, 1u);
		BringupConfig badDepth = makeValidConfig(1u, 1u);
		badDepth.planeDepth = 2;
		expect(bringup_secondary_plane(mock.hw(), badDepth).status == Status::InvalidArgs && mock.writes.empty(),
		       "invalid planeDepth=2 rejected before any MMIO write");
		badDepth.planeDepth = -1;
		expect(bringup_secondary_plane(mock.hw(), badDepth).status == Status::InvalidArgs && mock.writes.empty(),
		       "invalid planeDepth=-1 rejected before any MMIO write");

		BringupConfig badDet = makeValidConfig(1u, 1u);
		badDet.plannedDetSegs = 0u;
		expect(bringup_secondary_plane(mock.hw(), badDet).status == Status::InvalidArgs && mock.writes.empty(),
		       "plannedDetSegs=0 rejected before any MMIO write");
		badDet.plannedDetSegs = rdna4det::kHardwareCrbBudgetSegs + 1u;
		expect(bringup_secondary_plane(mock.hw(), badDet).status == Status::InvalidArgs && mock.writes.empty(),
		       "plannedDetSegs > CRB budget rejected before any MMIO write");
	}

	// dmlHubp != nullptr with dmlTtu == nullptr must still program timing-derived fallback TTU.
	{
		const TimingProfile &prof = kProfiles[0]; // 3840x2160@60 on pipe 2
		const uint32_t hb = prof.pipe * kSeg2HubpStride;
		MockPlaneHw mock;
		mock.init(prof.pipe, prof.otg, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/prof.detSegs);
		BringupConfig cfg = makeProfileConfig(prof);
		rdna4dml::PipeHubpRegs dmlHubp {};
		rdna4det::HubpTtuTiming unusedTtu {};
		buildDmlRegsForProfile(prof, dmlHubp, unusedTtu);
		cfg.dmlHubp = &dmlHubp;
		cfg.dmlTtu = nullptr;

		const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
		expect(r.status == Status::Ok && !r.rolledBack,
		       "dmlHubp without dmlTtu succeeds and populates timing-derived fallback TTU");
		const uint32_t wantPerLine = static_cast<uint32_t>(
		    (static_cast<uint64_t>(prof.hTotal) * prof.dchubRefKhz) / prof.pixelClockKhz);
		const uint32_t reqsPerLine = (prof.width + 63u) / 64u;
		const uint32_t wantRefPerReq = static_cast<uint32_t>(
		    ((static_cast<uint64_t>(prof.hTotal) * prof.dchubRefKhz) << 10) /
		    (static_cast<uint64_t>(prof.pixelClockKhz) * reqsPerLine));
		expect(mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0TtuQosWm + hb)] == ((wantPerLine * 4u) << 16) &&
		       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0SurfTtu0 + hb)] == (wantRefPerReq | (8u << 24)) &&
		       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0SurfTtu1 + hb)] == wantRefPerReq,
		       "dmlHubp != nullptr && dmlTtu == nullptr never leaves TTU registers at 0");
	}

	// HUBP_VREADY_AT_OR_AFTER_VSYNC (bit 8 of DCHUBP_CNTL) must match live OTG global sync
	// and be preserved through both unblank and post-DPG underflow-clear writes.
	{
		const TimingProfile &prof = kProfiles[0]; // vBlankEnd = 82, hTotal = 4400
		const uint32_t ob = prof.otg * kSeg2OtgStride;

		// Case 1: vStartup = 40 <= vBlankEnd (82) -> vreadyAfterVsync == true -> bit 8 SET.
		{
			MockPlaneHw mock;
			mock.init(prof.pipe, prof.otg, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/prof.detSegs);
			mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2Otg0VStartup + ob)] = 40u;
			mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2Otg0VUpdate + ob)] = (100u << 16) | 200u;
			mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2Otg0VReady + ob)] = 300u;
			const BringupResult r = bringup_secondary_plane(mock.hw(), makeProfileConfig(prof));
			expect(r.status == Status::Ok &&
			       (r.observedHubpCntl & kHubpVreadyAtOrAfterBit) != 0u &&
			       ((r.observedHubpCntl & kHubpVtgSelMask) >> kHubpVtgSelShift) == prof.otg,
			       "vreadyAfterVsync=true sets and preserves DCHUBP_CNTL bit 8 after post-DPG clear");
		}

		// Case 2: vStartup = 90 > vBlankEnd (82) with linesDelta = 0 -> vreadyAfterVsync == false -> bit 8 CLEAR.
		{
			MockPlaneHw mock;
			mock.init(prof.pipe, prof.otg, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/prof.detSegs);
			mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2Otg0VStartup + ob)] = 90u;
			mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2Otg0VUpdate + ob)] = (100u << 16) | 200u;
			mock.regs[MockPlaneHw::key(2u, rdna4modeset::kSeg2Otg0VReady + ob)] = 300u;
			const BringupResult r = bringup_secondary_plane(mock.hw(), makeProfileConfig(prof));
			expect(r.status == Status::Ok &&
			       (r.observedHubpCntl & kHubpVreadyAtOrAfterBit) == 0u &&
			       ((r.observedHubpCntl & kHubpVtgSelMask) >> kHubpVtgSelShift) == prof.otg,
			       "vreadyAfterVsync=false clears DCHUBP_CNTL bit 8 while keeping VTG_SEL");
		}
	}

	// DCSURF_FLIP_CONTROL bringup RMW must preserve SURFACE_FLIP_PENDING_DELAY[29:20]
	// (hardware reset 0x04100000) while clearing SURFACE_FLIP_TYPE and SURFACE_UPDATE_LOCK.
	{
		const TimingProfile &prof = kProfiles[0];
		const uint32_t hb = prof.pipe * kSeg2HubpStride;
		MockPlaneHw mock;
		mock.init(prof.pipe, prof.otg, /*primaryPipe=*/0u, /*detPri=*/10u, /*detSec=*/prof.detSegs);
		mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0FlipCtrl + hb)] = 0x04100011u;
		const BringupResult r = bringup_secondary_plane(mock.hw(), makeProfileConfig(prof));
		bool sawFlipCtrlWrite = false;
		uint32_t flipCtrlWritten = 0u;
		for (const auto &w : mock.writes) {
			if (w.seg == 2u && w.off == kSeg2HubpReq0FlipCtrl + hb) {
				sawFlipCtrlWrite = true;
				flipCtrlWritten = w.val;
			}
		}
		expect(r.status == Status::Ok && sawFlipCtrlWrite &&
		       flipCtrlWritten == 0x04100000u &&
		       mock.regs[MockPlaneHw::key(2u, kSeg2HubpReq0FlipCtrl + hb)] == 0x04100000u,
		       "DCSURF_FLIP_CONTROL preserves SURFACE_FLIP_PENDING_DELAY while clearing flip/lock bits");
	}
}

void test_secondary_odm_2to1_bringup_blank_and_rollback() {
	using namespace rdna4secplane;

	const TimingProfile prof {
		"3840x2160@160-10b-odm", 3840u, 2160u, 4000u, 2275u, 3920u, 80u, 2260u, 100u,
		1462630u, 2u, 2u, 6u, 50000u, 1
	};
	constexpr uint32_t kPartner = 3u;
	MockPlaneHw mock;
	mock.init(prof.pipe, prof.otg, /*primaryPipe=*/0u, /*detPri=*/6u, /*detSec=*/6u);
	// Seed partner PIPE3 DET and power/clock status identically to PIPE2.
	mock.regs[MockPlaneHw::key(2u, rdna4det::kSeg2Det0Ctrl + kPartner)] =
	    (6u << rdna4det::kDetCurShift) | 6u;
	mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + kPartner * kSeg2HubpStride)] =
	    kHubpBlankEnMask | kHubpNoOutstandingReq;
	mock.regs[MockPlaneHw::key(2u, kSeg2OppPipe0Control + kPartner * kSeg2DpgStride)] = 0u;
	mock.regs[MockPlaneHw::key(3u, kSeg3Mpcc0Status + kPartner * kSeg3MpccStride)] = kMpccStatusIdleDisVal;
	mock.regs[MockPlaneHw::key(2u, kSeg2Domain0PgStatus + kPartner * 2u)] = 0u;

	BringupConfig cfg = makeProfileConfig(prof);
	cfg.partnerPipe = kPartner;
	cfg.plannedDetSegs = 6u;
	cfg.plannedDetSegsPartner = 6u;
	rdna4dml::PipeHubpRegs dmlHubp {};
	rdna4det::HubpTtuTiming dmlTtu {};
	buildDmlRegsForProfile(prof, dmlHubp, dmlTtu);
	cfg.dmlHubp = &dmlHubp;
	cfg.dmlTtu = &dmlTtu;
	cfg.dmlHubpPartner = &dmlHubp;
	cfg.dmlTtuPartner = &dmlTtu;

	const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
	const uint32_t hb2 = prof.pipe * kSeg2HubpStride;
	const uint32_t hb3 = kPartner * kSeg2HubpStride;
	const uint32_t m2 = prof.pipe * kSeg3MpccStride;
	const uint32_t m3 = kPartner * kSeg3MpccStride;
	expect(r.status == Status::Ok && !r.rolledBack && r.drainedOk &&
	       mock.deniedWrites == 0u && mock.hazardTouches == 0u && mock.gatedDppReads == 0u,
	       "2:1 ODM secondary plane bringup (PIPE2+PIPE3 on OTG2) succeeds cleanly within allowlist");
	expect(mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0PriVpStart + hb2)] == 0u &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0PriVpDim + hb2)] == ((2160u << 16) | 1920u) &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0PriVpStart + hb3)] == 1920u &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0PriVpDim + hb3)] == ((2160u << 16) | 1920u),
	       "2:1 ODM secondary plane programs left (0..1920) on HUBP2 and right (1920..3840) on HUBP3");
	expect(mock.regs[MockPlaneHw::key(3u, kSeg3Mpcc0OppId + m2)] == 2u &&
	       mock.regs[MockPlaneHw::key(3u, kSeg3Mpcc0OppId + m3)] == 3u &&
	       mock.regs[MockPlaneHw::key(3u, kSeg3MpcOut0Mux + 2u * kSeg3MpcOutStride)] == 0x4102u &&
	       mock.regs[MockPlaneHw::key(3u, kSeg3MpcOut0Mux + 3u * kSeg3MpcOutStride)] == 0x4103u &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2Dpg0Control + 2u * kSeg2DpgStride)] == 0u &&
	       mock.regs[MockPlaneHw::key(2u, kSeg2Dpg0Control + 3u * kSeg2DpgStride)] == 0u,
	       "2:1 ODM secondary plane wires MPCC2->OPP2, MPCC3->OPP3, and unblanks both DPG2 & DPG3");

	expect(set_secondary_plane_blank(mock.hw(), prof.pipe, true, kPartner) &&
	       (mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + hb2)] & kHubpBlankEnMask) != 0u &&
	       (mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + hb3)] & kHubpBlankEnMask) != 0u,
	       "set_secondary_plane_blank(true) blanks both HUBP2 and partner HUBP3");
	expect(set_secondary_plane_blank(mock.hw(), prof.pipe, false, kPartner) &&
	       (mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + hb2)] & kHubpBlankEnMask) == 0u &&
	       (mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + hb3)] & kHubpBlankEnMask) == 0u,
	       "set_secondary_plane_blank(false) unblanks both HUBP2 and partner HUBP3");

	const RollbackResult rb = rollback_secondary_plane(mock.hw(), prof.pipe, prof.otg,
	                                                   prof.width, prof.height, kPartner);
	expect(rb.drainedOk && rb.detZeroed && rb.mpccIdle && rb.hubpClkOff &&
	       mock.regs[MockPlaneHw::key(2u, rdna4det::kSeg2Det0Ctrl + prof.pipe)] == 0u &&
	       mock.regs[MockPlaneHw::key(2u, rdna4det::kSeg2Det0Ctrl + kPartner)] == 0u &&
	       (mock.regs[MockPlaneHw::key(2u, kSeg2OppPipe0Control + kPartner * kSeg2DpgStride)] & 1u) == 0u,
	       "rollback_secondary_plane drains, zeroes DET, detaches MPCC, and gates clocks on both PIPE2 and PIPE3");
}

void test_secondary_plane_cm_identity_init_and_fail_closed() {
	using namespace rdna4secplane;

	auto seedDirtyCm = [](MockPlaneHw &m, uint32_t pipe) {
		const uint32_t db = pipe * kSeg2DppStride;
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0Control + db)] = 0x00000101u; // CM_BYPASS=1 + upper bits
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0PostCscCntl + db)] = 0x3u;
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0BiasCrR + db)] = 0x1234u;
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0BiasYgCbB + db)] = 0x5678u;
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0Dealpha + db)] = 0x3u;
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0CoefFormat + db)] = 0x10u;
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0GamcorCntl + db)] = 0x2u;
		// S1.6.12 negative sign bit (bit 18) + upper reserved bits [31:19] set
		m.regs[MockPlaneHw::key(2u, kSeg2Cm0HdrMultCoef + db)] = 0xfffc0000u;
	};

	auto verifyIdentityCmEnabled = [](const MockPlaneHw &m, uint32_t pipe, const char *label) {
		const uint32_t db = pipe * kSeg2DppStride;
		expect(m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0Control + db)) == 0x00000100u &&
		       m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0PostCscCntl + db)) == 0u &&
		       m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0BiasCrR + db)) == 0u &&
		       m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0BiasYgCbB + db)) == 0u &&
		       m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0Dealpha + db)) == 0u &&
		       m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0CoefFormat + db)) == 0u &&
		       m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0GamcorCntl + db)) == 0u &&
		       m.regs.at(MockPlaneHw::key(2u, kSeg2Cm0HdrMultCoef + db)) == 0xfff9f000u,
		       label);
		const int iCmCtl = m.findWriteIndex(2u, kSeg2Cm0Control + db);
		const uint32_t subs[7] = {
			kSeg2Cm0PostCscCntl + db, kSeg2Cm0BiasCrR + db, kSeg2Cm0BiasYgCbB + db,
			kSeg2Cm0Dealpha + db, kSeg2Cm0CoefFormat + db, kSeg2Cm0GamcorCntl + db,
			kSeg2Cm0HdrMultCoef + db
		};
		bool allBefore = (iCmCtl >= 0);
		for (uint32_t off : subs) {
			const int idx = m.findWriteIndex(2u, off);
			if (idx < 0 || idx >= iCmCtl) allBefore = false;
		}
		expect(allBefore, "all 7 DPP CM sub-blocks initialized strictly before clearing CM_BYPASS");
	};

	// 1. Single-pipe secondary bringup initializes identity CM and clears CM_BYPASS=0.
	{
		MockPlaneHw mock;
		mock.init(1u, 1u, /*primaryPipe=*/0u, /*detPri=*/14u, /*detSec=*/3u);
		seedDirtyCm(mock, 1u);
		const BringupResult r = bringup_secondary_plane(mock.hw(), makeValidConfig(1u, 1u));
		expect(r.status == Status::Ok && mock.deniedWrites == 0u && mock.gatedDppReads == 0u,
		       "single-pipe secondary bringup with dirty CM succeeds");
		verifyIdentityCmEnabled(mock, 1u,
		    "single-pipe secondary bringup resets all 7 CM sub-blocks (19-bit HDR_MULT sign bit) and clears CM_BYPASS");
	}

	// 2. 2:1 ODM secondary bringup initializes identity CM on BOTH lead PIPE2 and partner PIPE3.
	{
		const TimingProfile prof {
			"3840x2160@160-cm-odm", 3840u, 2160u, 4000u, 2275u, 3920u, 80u, 2260u, 100u,
			1462630u, 2u, 2u, 6u, 50000u, 1
		};
		MockPlaneHw mock;
		mock.init(2u, 2u, /*primaryPipe=*/0u, /*detPri=*/6u, /*detSec=*/6u);
		mock.regs[MockPlaneHw::key(2u, rdna4det::kSeg2Det0Ctrl + 3u)] = (6u << rdna4det::kDetCurShift) | 6u;
		mock.regs[MockPlaneHw::key(2u, kSeg2Hubp0Cntl + 3u * kSeg2HubpStride)] =
		    kHubpBlankEnMask | kHubpNoOutstandingReq;
		mock.regs[MockPlaneHw::key(3u, kSeg3Mpcc0Status + 3u * kSeg3MpccStride)] = kMpccStatusIdleDisVal;
		seedDirtyCm(mock, 2u);
		seedDirtyCm(mock, 3u);
		BringupConfig cfg = makeProfileConfig(prof);
		cfg.partnerPipe = 3u;
		cfg.plannedDetSegs = 6u;
		cfg.plannedDetSegsPartner = 6u;
		const BringupResult r = bringup_secondary_plane(mock.hw(), cfg);
		expect(r.status == Status::Ok && mock.deniedWrites == 0u,
		       "2:1 ODM secondary bringup with dirty CM succeeds");
		verifyIdentityCmEnabled(mock, 2u, "2:1 ODM lead PIPE2 CM initialized to identity with CM_BYPASS=0");
		verifyIdentityCmEnabled(mock, 3u, "2:1 ODM partner PIPE3 CM initialized to identity with CM_BYPASS=0");
	}

	// 3. Dead CM_CONTROL (0xFFFFFFFF) and dead CM_HDR_MULT_COEF (0xFFFFFFFF) fail closed without clearing CM_BYPASS.
	{
		MockPlaneHw deadCtl;
		deadCtl.init(1u, 1u);
		const uint32_t db = 1u * kSeg2DppStride;
		deadCtl.regs[MockPlaneHw::key(2u, kSeg2Cm0Control + db)] = 0xFFFFFFFFu;
		const BringupResult rCtl = bringup_secondary_plane(deadCtl.hw(), makeValidConfig(1u, 1u));
		expect(rCtl.status == Status::MmioUnavailable && !rCtl.rolledBack &&
		       deadCtl.regs[MockPlaneHw::key(2u, kSeg2Cm0Control + db)] == 0xFFFFFFFFu,
		       "dead CM_CONTROL (0xFFFFFFFF) fails closed with MmioUnavailable");

		MockPlaneHw deadMult;
		deadMult.init(1u, 1u);
		deadMult.regs[MockPlaneHw::key(2u, kSeg2Cm0Control + db)] = 0x1u;
		deadMult.regs[MockPlaneHw::key(2u, kSeg2Cm0HdrMultCoef + db)] = 0xFFFFFFFFu;
		const BringupResult rMult = bringup_secondary_plane(deadMult.hw(), makeValidConfig(1u, 1u));
		expect(rMult.status == Status::MmioUnavailable && !rMult.rolledBack &&
		       deadMult.regs[MockPlaneHw::key(2u, kSeg2Cm0Control + db)] == 0x1u,
		       "dead CM_HDR_MULT_COEF (0xFFFFFFFF) fails closed without clearing CM_BYPASS");
	}
}

void test_secondary_aperture_hidpi_sizing_and_asymmetric_buffers() {
	using namespace rdna4secplane;

	constexpr uint64_t kFullBar = 16ULL << 30;
	constexpr uint64_t kSmallBar = 256ULL << 20;
	constexpr uint64_t k4kRaw = 3840ULL * 4ULL * 2160ULL; // 33,177,600 B
	constexpr uint64_t k5kScaledOn4k = 20480ULL * 2160ULL; // 44,236,800 B (5120x2880 HiDPI)
	constexpr uint64_t k8kScaledOn4k = 30720ULL * 2160ULL; // 66,355,200 B (7680x4320 HiDPI)

	const uint64_t full4k = secondary_aperture_alloc_bytes(k4kRaw, 2160u, kFullBar);
	expect(full4k >= kFullBarMinApertureBytes && full4k >= k5kScaledOn4k &&
	       full4k >= k8kScaledOn4k && (full4k & (kBufferAlignBytes - 1ULL)) == 0ULL,
	       "Full-BAR 4K secondary aperture covers 5120x2880 and 7680x4320 HiDPI planes");

	const uint64_t full1080 = secondary_aperture_alloc_bytes(1920ULL * 4ULL * 1080ULL, 1080u, kFullBar);
	expect(full1080 == kFullBarMinApertureBytes,
	       "Full-BAR 1080p secondary aperture floors at 64 MiB for direct 4K HiDPI upgrades");

	const uint64_t full5k = secondary_aperture_alloc_bytes(5120ULL * 4ULL * 2880ULL, 2880u, kFullBar);
	expect(full5k >= 30720ULL * 2880ULL && full5k <= kMaxFrameBytes &&
	       (full5k & (kBufferAlignBytes - 1ULL)) == 0ULL,
	       "Full-BAR 5K secondary aperture covers 7680x4320 HiDPI on 2880 physical lines");

	const uint64_t small4k = secondary_aperture_alloc_bytes(k4kRaw, 2160u, kSmallBar);
	const uint64_t raw4kAligned = (k4kRaw + (kBufferAlignBytes - 1ULL)) & ~(kBufferAlignBytes - 1ULL);
	expect(small4k == raw4kAligned,
	       "Small-BAR 4K secondary aperture stays bounded to aligned raw physical frame");

	// Asymmetric allocA (64 MiB aperture) + allocB (aligned physical frame) validates cleanly.
	BufferLayout b {};
	b.vramMcBase = 0x8000000000ULL;
	b.bar0LimitBytes = kFullBar;
	b.frameBytes = full4k;
	b.frameBytesB = raw4kAligned;
	b.mcA = b.vramMcBase + (128ULL << 20);
	b.mcB = b.mcA + full4k; // Immediately adjacent to allocA; overlap check uses exact A/B sizes.
	expect(validate_secondary_buffers(b) == Status::Ok,
	       "asymmetric allocA/allocB secondary buffers validate without false overlap");

	MockPlaneHw mock;
	mock.init(1u, 1u);
	BringupConfig cfg = makeValidConfig(1u, 1u);
	cfg.buffers.frameBytes = full4k;
	cfg.buffers.frameBytesB = 4096ULL; // Too small for 1920x1080 physical scanout
	expect(bringup_secondary_plane(mock.hw(), cfg).status == Status::InvalidArgs && mock.writes.empty(),
	       "undersized allocB frameBytesB rejected fail-closed before MMIO");
}

void test_mmio_link_loss_early_exit() {
	using namespace rdna4secplane;

	for (uint32_t pipe = 1u; pipe < kNumPipes; ++pipe) {
		const uint32_t hb = pipe * kSeg2HubpStride;
		struct LossPlane {
			uint32_t hubpCntlOff;
			uint32_t cntlReads { 0u };
			uint32_t delays { 0u };
		} ctx { kSeg2Hubp0Cntl + hb };

		PlaneHw hw {
			&ctx,
			[](void *c, uint32_t seg, uint32_t off) -> uint32_t {
				auto *st = static_cast<LossPlane *>(c);
				if (seg == 2u && off == st->hubpCntlOff) {
					return (st->cntlReads++ == 0u) ? 0u : 0xFFFFFFFFu;
				}
				return 0xFFFFFFFFu;
			},
			[](void *, uint32_t, uint32_t, uint32_t) -> bool { return true; },
			[](void *c, uint32_t) { ++static_cast<LossPlane *>(c)->delays; },
		};

		expect(!set_secondary_plane_blank(hw, pipe, true) && ctx.delays == 0u,
		       "set_secondary_plane_blank exits drain poll immediately on 0xFFFFFFFF without 50ms spin");

		ctx.cntlReads = 0u;
		ctx.delays = 0u;
		const RollbackResult rb = rollback_secondary_plane(hw, pipe, pipe, 1920u, 1080u);
		expect(!rb.drainedOk && !rb.mpccIdle && !rb.hubpClkOff && ctx.delays == 0u,
		       "rollback_secondary_plane exits HUBP/MPCC/clock polls immediately on 0xFFFFFFFF with zero delays");

		ctx.delays = 0u;
		expect(!flip_secondary_plane(hw, pipe, 0x8004000000ULL) && ctx.delays == 0u,
		       "flip_secondary_plane exits adaptive VUPDATE poll immediately on 0xFFFFFFFF with zero delays");
	}
}

} // namespace

int main() {
	test_buffer_validation();
	test_vram_mc_bar0_conversions();
	test_hazard_guard();
	test_happy_bringup_all_secondary_pipes();
	test_verification_failures_and_rollback();
	test_flip_and_blank();
	test_power_domain_ip_request_rmw();
	test_cold_start_primary_plane_bringup();
	test_dml21_and_fallback_across_profiles();
	test_secondary_odm_2to1_bringup_blank_and_rollback();
	test_secondary_plane_cm_identity_init_and_fail_closed();
	test_secondary_aperture_hidpi_sizing_and_asymmetric_buffers();
	test_mmio_link_loss_early_exit();
	std::printf("dcn_secondary_plane_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed ? 1 : 0;
}
