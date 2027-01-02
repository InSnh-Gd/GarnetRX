// Host tests for DCN 4.01 CRB/DET/WM/TTU programming, DML2.1 runtime solve,
// FAMS2 v2.1 ring control, SubVP phantom-pipe MALL, cursor MALL eligibility,
// 32 MiB vs 64 MiB MALL budgets, and underflow/sleep disarm order.
#include "dcn/dcn41_fams2_runtime_pure.h"
#include "dml21-oracle/fixture.h"
#include "../../../dcn41/dcn41_allow_ranges.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

int gChecks = 0;
int gFails = 0;

void expect(bool cond, const char *msg) {
	++gChecks;
	if (!cond) {
		++gFails;
		std::printf("FAIL: %s\n", msg);
	}
}

bool dcn41_abs_allowed(uint32_t abs) {
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		if (abs >= dcn41_hard_deny[i].abs_lo && abs <= dcn41_hard_deny[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
		if (abs >= dcn41_deny_blocks[i].abs_lo && abs <= dcn41_deny_blocks[i].abs_hi) return false;
	}
	for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i) {
		if (abs >= dcn41_allow_ranges[i].abs_lo && abs <= dcn41_allow_ranges[i].abs_hi) return true;
	}
	return false;
}

bool seg1_write_allowed(uint32_t seg1Off) {
	return dcn41_abs_allowed(dcn41_allow_expected_segs[1] + seg1Off);
}

bool seg2_write_allowed(uint32_t seg2Off) {
	return dcn41_abs_allowed(dcn41_allow_expected_segs[2] + seg2Off);
}

bool seg3_write_allowed(uint32_t seg3Off) {
	return dcn41_abs_allowed(0x9000u + seg3Off);
}

struct MockRuntime {
	struct AccessEntry {
		uint32_t off;
		uint32_t val;
		bool isWrite;
	};
	std::map<uint32_t, uint32_t> regs;
	std::map<uint32_t, uint32_t> seg1Regs;
	std::map<uint32_t, uint32_t> seg3Regs;
	std::vector<uint32_t> writeLog;
	std::vector<uint32_t> seg1WriteLog;
	std::vector<uint32_t> seg3WriteLog;
	std::vector<AccessEntry> accessLog;
	std::vector<std::string> events;
	std::vector<dcn41_dmub_cmd> dmubCmds;
	bool allowlistViolation = false;
	bool touchedOdmMemPwrCtrl2 = false;
	bool touchedSubVpRegs = false;
	bool crbBudgetOverflow = false;
	bool dalActive = true;
	bool dalFaulted = false;
	uint8_t dalFams2Ver = rdna4pwr::kFams21Version;
	bool failDmubSubmit = false;
	bool failUclkPin = false;
	bool failDalsmcArm = false;
	bool uclkPinned = false;
	bool dmubFams2Noted = false;
	bool flipRouteActive = false;
	uint32_t flipRouteMainPipe = rdna4fams2rt::kNoPipe;
	uint32_t flipRoutePhantomPipe = rdna4fams2rt::kNoPipe;
	uint32_t flipRouteUpdates = 0u;
	uint32_t pinCalls = 0u;
	uint32_t dmubBatches = 0u;
	uint32_t dalsmcArmCalls = 0u;
	uint32_t dalsmcDisarmCalls = 0u;
	uint8_t  lastDalsmcCabWays = 0u;
	bool     lastDalsmcDisarmHadCab = false;
	uint32_t otgBusyDelayPolls = 0u;
	uint32_t otgBusyPending[rdna4det::kNumPipes] {};
	uint32_t otgBusyPollCount[rdna4det::kNumPipes] {};
	uint32_t dpgPendingDelayPolls = 0u;
	uint32_t dpgPending[rdna4det::kNumPipes] {};
	uint32_t dpgPollCount[rdna4det::kNumPipes] {};
	uint32_t otgUpdatePendingDelayPolls = 0u;
	uint32_t otgUpdatePending[rdna4det::kNumPipes] {};
	uint32_t otgUpdatePollCount[rdna4det::kNumPipes] {};
	uint32_t otgVActivePending[rdna4det::kNumPipes] {};
	uint32_t otgVActivePollCount[rdna4det::kNumPipes] {};
	bool stallOtgMasterLock = false;
	bool stallOtgUpdatePending = false;
	bool stallOtgVActive = false;
	uint32_t inbox0AckDelayPolls = 0u;
	uint32_t inbox0AckPending = 0u;
	uint32_t inbox0AckPollCount = 0u;
	bool stallInbox0Lock = false;
	bool stallInbox0Unlock = false;
	uint32_t inbox0LockCalls = 0u;
	uint32_t inbox0UnlockCalls = 0u;
	std::vector<uint32_t> inbox0Writes;

	static constexpr uint32_t kSeg2OdmMemPwrCtrl2 = 0x1e2fu; // abs 0x52ef: Navi 44 bus-freeze hazard
	static constexpr uint32_t kHwDefaultSubVp0    = 0x03fffffcu;
	static constexpr uint32_t kHwDefaultSubVp1    = 0x00000000u;
	static constexpr uint32_t kHwDefaultSubVp2    = 0x00ffffffu;

	explicit MockRuntime(uint32_t mainPipe = 0u) {
		reset_single_pipe(mainPipe);
	}

	void seed_main_hubp_surface(uint32_t mainPipe, uint32_t width = 3840u, uint32_t height = 2160u,
	                            uint32_t pitch = 3840u) {
		const uint32_t mh = mainPipe * rdna4det::kSeg2HubpStride;
		regs[rdna4fams2rt::kSeg2Hubp0SurfConfig + mh] = 0x00000008u; // ARGB8888
		regs[rdna4fams2rt::kSeg2Hubp0AddrConfig + mh] = 0u;
		regs[rdna4fams2rt::kSeg2Hubp0TilingConfig + mh] = 0x00000080u; // SW_LINEAR (bits 2:0 == 0)
		regs[rdna4fams2rt::kSeg2Hubp0PriVpStart + mh] = 0u;
		regs[rdna4fams2rt::kSeg2Hubp0PriVpDim + mh] = ((height & 0xffffu) << 16) | (width & 0xffffu);
		regs[rdna4fams2rt::kSeg2Hubp0SecVpDim + mh] = ((height & 0xffffu) << 16) | (width & 0xffffu);
		regs[rdna4fams2rt::kSeg2Hubp0ReqSizeCfg + mh] = 0x05500300u;
		regs[rdna4fams2rt::kSeg2Hubp0ClkCntl + mh] = rdna4fams2rt::kHubpClkEnableBit;
		regs[rdna4fams2rt::kSeg2HubpReq0SurfPitch + mh] = (pitch > 0u) ? (pitch - 1u) : 0u;
		regs[rdna4fams2rt::kSeg2HubpReq0Vmid + mh] = 0x00000002u;
		regs[rdna4fams2rt::kSeg2HubpReq0PriAddrLo + mh] = 0x10000000u;
		regs[rdna4fams2rt::kSeg2HubpReq0PriAddrHi + mh] = 0x00000080u;
		regs[rdna4fams2rt::kSeg2HubpReq0SurfCtrl + mh] = 0u; // non-TMZ, non-DCC
		regs[rdna4fams2rt::kSeg2HubpReq0ExpMode + mh] = 0x00000055u;
		regs[rdna4fams2rt::kSeg2HubpReq0GlobalTtu + mh] = 0xe00050aau;
		regs[rdna4modeset::kSeg2HubpReq0Blank0 + mh] = (54u << 16) | 0x0017u;
		regs[rdna4modeset::kSeg2HubpReq0Blank1 + mh] = 0x00001136u;
		regs[rdna4modeset::kSeg2HubpReq0DstDim + mh] = 0x0001e641u;
		regs[rdna4modeset::kSeg2HubpReq0AfterSc + mh] = 0x00000010u;
		regs[rdna4fams2rt::kSeg2HubpReq0Prefetch + mh] = 0x28080000u;
		regs[rdna4fams2rt::kSeg2HubpReq0PrefetchC + mh] = 0x00080000u;
		regs[rdna4fams2rt::kSeg2HubpReq0Vblank0 + mh] = 0x00000301u;
		regs[rdna4modeset::kSeg2HubpReq0Vblank1 + mh] = 0x000001a4u;
		regs[rdna4fams2rt::kSeg2HubpReq0Vblank3 + mh] = 0x000001a4u;
		regs[rdna4fams2rt::kSeg2HubpReq0Nom0 + mh] = 0x00000200u;
		regs[rdna4modeset::kSeg2HubpReq0Nom1 + mh] = 0x0000d249u;
		regs[rdna4fams2rt::kSeg2HubpReq0Nom4 + mh] = 0x00000020u;
		regs[rdna4fams2rt::kSeg2HubpReq0Nom5 + mh] = 0x00000d24u;
		regs[rdna4modeset::kSeg2HubpReq0PerLineP + mh] = 0x00000200u;
		regs[rdna4modeset::kSeg2HubpReq0PerLine + mh] = 0x00000200u;
		regs[rdna4modeset::kSeg2HubpReq0RefToPix + mh] = 0x00014e5eu;
		regs[rdna4fams2rt::kSeg2HubpReq0DrqLimit + mh] = 0x00003fffu;
		regs[rdna4fams2rt::kSeg2HubpRet0Control + mh] = 0x00e40000u;
	}

	void activate_live_pipe(uint32_t pipe, const rdna4fams2rt::PrimaryModeInput &m,
	                        uint32_t partnerPipe = rdna4fams2rt::kNoPipe) {
		const uint32_t ob = pipe * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = pipe * rdna4modeset::kSeg2OdmStride;
		const uint32_t mb = pipe * rdna4fams2rt::kSeg3MpccStride;
		const uint32_t hBlankStart = m.hTotal - m.hFront;
		const uint32_t hBlankEnd = hBlankStart - m.hActive;
		const uint32_t vBlankStart = m.vTotal - m.vFront;
		const uint32_t vBlankEnd = vBlankStart - m.vActive;
		regs[rdna4det::kSeg2Otg0Control + ob] = rdna4det::kOtgActiveMask;
		regs[rdna4modeset::kSeg2Otg0Status + ob] = rdna4fams2rt::kOtgStatusVActiveMask;
		regs[rdna4modeset::kSeg2Otg0HTimingCntl + ob] = 0x00000101u;
		regs[rdna4modeset::kSeg2Otg0HTotal + ob] = m.hTotal - 1u;
		regs[rdna4modeset::kSeg2Otg0HBlankSE + ob] = (hBlankEnd << 16) | hBlankStart;
		regs[rdna4modeset::kSeg2Otg0HSyncA + ob] = m.hSync << 16;
		regs[rdna4modeset::kSeg2Otg0HSyncACntl + ob] = m.hPositive ? 0u : 1u;
		regs[rdna4modeset::kSeg2Otg0VTotal + ob] = m.vTotal - 1u;
		regs[rdna4modeset::kSeg2Otg0VBlankSE + ob] = (vBlankEnd << 16) | vBlankStart;
		regs[rdna4modeset::kSeg2Otg0VSyncA + ob] = m.vSync << 16;
		regs[rdna4modeset::kSeg2Otg0VSyncACntl + ob] = m.vPositive ? 0u : 1u;
		regs[rdna4modeset::kSeg2Otg0VStartup + ob] = 35u;
		regs[rdna4modeset::kSeg2Otg0VUpdate + ob] = 0x014003e8u;
		regs[rdna4modeset::kSeg2Otg0VReady + ob] = 0x0000012cu;
		regs[rdna4fams2rt::kSeg2Otg0GlobalCtrl2 + ob] = 0x00010400u;
		regs[rdna4modeset::kSeg2Otg0PstateReg + ob] = 0x05100022u;
		regs[rdna4fams2rt::kSeg2Otg0VTotalControl + ob] = 0u;
		regs[rdna4modeset::kSeg2Vtg0Control + pipe] = (1u << 31) | (vBlankStart << 16);
		regs[DCN41_HUBP_DCHUBP_CNTL(pipe)] =
		    (pipe << DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL__SHIFT) &
		    DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL_MASK;
		seg1Regs[rdna4modeset::kSeg1Otg0PixRateCntl + pipe * 4u] = 0x0000d010u;
		seg3Regs[rdna4fams2rt::kSeg3Mpcc0Control + mb] = 0xff000001u;
		seg3Regs[rdna4fams2rt::kSeg3MpcOut0Mux + pipe * rdna4fams2rt::kSeg3MpcOutStride] = pipe;
		seed_main_hubp_surface(pipe, m.hActive, m.vActive, m.pitchPixels);
		const uint32_t mh = pipe * rdna4det::kSeg2HubpStride;
		regs[rdna4fams2rt::kSeg2HubpReq0PriAddrLo + mh] = 0x10000000u + pipe * 0x04000000u;
		regs[rdna4fams2rt::kSeg2Hubp0TilingConfig + mh] = (m.swizzleMode & 0x7u) | 0x80u;
		regs[rdna4fams2rt::kSeg2HubpReq0SurfCtrl + mh] =
		    m.dccEnable ? DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK : 0u;
		regs[rdna4modeset::kSeg2Cnvc0PixFmt + pipe * rdna4modeset::kSeg2CnvcStride] =
		    (m.srcBytesPerPixel == 8u) ? rdna4fams2rt::kCnvcPixFmtArgb16161616F : 8u;
		if (partnerPipe != rdna4fams2rt::kNoPipe) {
			regs[rdna4modeset::kSeg2OptcDataSrcSel + odmB] =
			    1u | (pipe << 16) | (partnerPipe << 20);
			regs[DCN41_HUBP_DCHUBP_CNTL(partnerPipe)] =
			    (pipe << DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL__SHIFT) &
			    DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL_MASK;
			seed_main_hubp_surface(partnerPipe, m.hActive / 2u, m.vActive, m.pitchPixels);
		} else {
			regs[rdna4modeset::kSeg2OptcDataSrcSel + odmB] =
			    rdna4fams2rt::kOptcDataSrcBypassMask | (pipe << 16);
		}
	}

	void reset_single_pipe(uint32_t mainPipe = 0u) {
		regs.clear();
		seg1Regs.clear();
		seg3Regs.clear();
		writeLog.clear();
		seg1WriteLog.clear();
		seg3WriteLog.clear();
		accessLog.clear();
		events.clear();
		dmubCmds.clear();
		allowlistViolation = false;
		touchedOdmMemPwrCtrl2 = false;
		touchedSubVpRegs = false;
		crbBudgetOverflow = false;
		failUclkPin = false;
		failDalsmcArm = false;
		uclkPinned = false;
		dmubFams2Noted = false;
		flipRouteActive = false;
		flipRouteMainPipe = rdna4fams2rt::kNoPipe;
		flipRoutePhantomPipe = rdna4fams2rt::kNoPipe;
		flipRouteUpdates = 0u;
		pinCalls = 0u;
		dmubBatches = 0u;
		dalsmcArmCalls = 0u;
		dalsmcDisarmCalls = 0u;
		lastDalsmcCabWays = 0u;
		lastDalsmcDisarmHadCab = false;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			otgBusyPending[p] = 0u;
			otgBusyPollCount[p] = 0u;
			dpgPending[p] = 0u;
			dpgPollCount[p] = 0u;
			otgUpdatePending[p] = 0u;
			otgUpdatePollCount[p] = 0u;
			otgVActivePending[p] = 0u;
			otgVActivePollCount[p] = 0u;
		}
		stallOtgMasterLock = false;
		stallOtgUpdatePending = false;
		stallOtgVActive = false;
		inbox0AckPending = 0u;
		inbox0AckPollCount = 0u;
		stallInbox0Lock = false;
		stallInbox0Unlock = false;
		inbox0LockCalls = 0u;
		inbox0UnlockCalls = 0u;
		inbox0Writes.clear();

		regs[DCN41_CC_DC_PIPE_DIS] = 0u;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			const uint32_t hb = p * rdna4det::kSeg2HubpStride;
			const uint32_t ob = p * rdna4modeset::kSeg2OtgStride;
			const uint32_t mb = p * rdna4fams2rt::kSeg3MpccStride;
			regs[rdna4fams2rt::kSeg2Domain0PgStatus + p * rdna4fams2rt::kSeg2DomainPgStride] = 0x10000000u;
			regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP0(p)] = kHwDefaultSubVp0;
			regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP1(p)] = kHwDefaultSubVp1;
			regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP2(p)] = kHwDefaultSubVp2;
			seg3Regs[rdna4fams2rt::kSeg3Mpcc0Control + mb] = 0xff000000u;
			seg3Regs[rdna4fams2rt::kSeg3MpcOut0Mux + p * rdna4fams2rt::kSeg3MpcOutStride] = 0x0000000fu;
			if (p == mainPipe) {
				regs[rdna4det::kSeg2Otg0Control + ob] = rdna4det::kOtgActiveMask;
				regs[rdna4modeset::kSeg2Otg0Status + ob] = rdna4fams2rt::kOtgStatusVActiveMask;
				regs[rdna4modeset::kSeg2Otg0HTimingCntl + ob] = 0x00000101u;
				regs[rdna4modeset::kSeg2Otg0VStartup + ob] = 35u;
				regs[rdna4modeset::kSeg2Otg0VUpdate + ob] = 0x014003e8u;
				regs[rdna4modeset::kSeg2Otg0VReady + ob] = 0x0000012cu;
				regs[rdna4fams2rt::kSeg2Otg0GlobalCtrl2 + ob] = 0x00010400u;
				regs[rdna4modeset::kSeg2Otg0PstateReg + ob] = 0x05100022u;
				regs[rdna4modeset::kSeg2Vtg0Control + p] = (1u << 31) | (2197u << 16);
				regs[DCN41_HUBP_DCHUBP_CNTL(p)] =
				    (p << DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL__SHIFT) &
				    DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL_MASK;
				seg1Regs[rdna4modeset::kSeg1Otg0PixRateCntl + p * 4u] = 0x0000d010u;
				seg3Regs[rdna4fams2rt::kSeg3Mpcc0Control + mb] = 0xff000001u;
				seg3Regs[rdna4fams2rt::kSeg3MpcOut0Mux + p * rdna4fams2rt::kSeg3MpcOutStride] = p;
			} else {
				// Cold dark pipe reset values (HUBP_BLANK_EN=0, IN_BLANK=1, NO_OUTSTANDING_REQ=1,
				// HUBP_CLOCK_ENABLE=0, OTG_DISABLE_POINT_CNTL=2, DOMAIN_PG_STATUS[31:30]=0).
				regs[rdna4det::kSeg2Otg0Control + ob] = 0x00000200u;
				regs[DCN41_HUBP_DCHUBP_CNTL(p)] = 0x000f000au | (p << 4u);
				regs[rdna4fams2rt::kSeg2Hubp0ClkCntl + hb] = 0x00500000u;
				regs[rdna4fams2rt::kSeg2HubpReq0FlipCtrl2 + hb] = rdna4fams2rt::kHubpFlipCtrl2GslBit;
				seg1Regs[rdna4modeset::kSeg1Otg0PixRateCntl + p * 4u] = 0x0000c000u;
			}
		}
		seed_main_hubp_surface(mainPipe);
		// Firmware boot CRB layout: COMPBUF=4, DET0..2=3, DET3=0 (13 total <= 21).
		regs[rdna4det::kSeg2CompbufCtrl] = 4u | (4u << rdna4det::kDetCurShift) | rdna4det::kCompbufIntEnable;
		regs[rdna4det::kSeg2Det0Ctrl + 0u] = 3u | (3u << rdna4det::kDetCurShift);
		regs[rdna4det::kSeg2Det0Ctrl + 1u] = 3u | (3u << rdna4det::kDetCurShift);
		regs[rdna4det::kSeg2Det0Ctrl + 2u] = 3u | (3u << rdna4det::kDetCurShift);
		regs[rdna4det::kSeg2Det0Ctrl + 3u] = 0u;
		regs[rdna4det::kSeg2TimeoutDetect2] = 0x0fffffffu; // DETECTION_EN=1, 2.684 s power-on default
		regs[rdna4det::kSeg2CtrlStatus] = 0x80000000u;
		regs[DCN41_DCHUBBUB_ARB_MALL_CNTL] = 0u;
	}

	uint32_t total_crb_segs() const {
		uint32_t sum = 0u;
		for (uint32_t block = 0u; block <= rdna4det::kNumPipes; ++block) {
			const uint32_t reg = (block == rdna4det::kNumPipes)
			                         ? rdna4det::kSeg2CompbufCtrl
			                         : (rdna4det::kSeg2Det0Ctrl + block);
			auto it = regs.find(reg);
			const uint32_t v = (it != regs.end()) ? it->second : 0u;
			const uint32_t req = v & rdna4det::kDetSizeMask;
			const uint32_t cur = (v & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift;
			sum += (req > cur) ? req : cur;
		}
		return sum;
	}

	static uint32_t rd_seg1(void *cookie, uint32_t off) {
		auto *self = static_cast<MockRuntime *>(cookie);
		auto it = self->seg1Regs.find(off);
		return (it != self->seg1Regs.end()) ? it->second : 0u;
	}

	static bool wr_seg1(void *cookie, uint32_t off, uint32_t val) {
		auto *self = static_cast<MockRuntime *>(cookie);
		if (!seg1_write_allowed(off)) {
			self->allowlistViolation = true;
			return false;
		}
		self->seg1WriteLog.push_back(off);
		self->seg1Regs[off] = val;
		return true;
	}

	static uint32_t rd_seg3(void *cookie, uint32_t off) {
		auto *self = static_cast<MockRuntime *>(cookie);
		auto it = self->seg3Regs.find(off);
		return (it != self->seg3Regs.end()) ? it->second : 0u;
	}

	static bool wr_seg3(void *cookie, uint32_t off, uint32_t val) {
		auto *self = static_cast<MockRuntime *>(cookie);
		if (!seg3_write_allowed(off)) {
			self->allowlistViolation = true;
			return false;
		}
		self->seg3WriteLog.push_back(off);
		self->seg3Regs[off] = val;
		return true;
	}

	static uint32_t rd_seg2(void *cookie, uint32_t off) {
		auto *self = static_cast<MockRuntime *>(cookie);
		if (off == kSeg2OdmMemPwrCtrl2) self->touchedOdmMemPwrCtrl2 = true;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			if (off == rdna4modeset::kSeg2Otg0ClkCtrl + p * rdna4modeset::kSeg2OtgStride) {
				if (self->otgBusyPending[p] > 0u) {
					++self->otgBusyPollCount[p];
					--self->otgBusyPending[p];
					if (self->otgBusyPending[p] == 0u) {
						self->regs[off] &= ~rdna4fams2rt::kOtgBusyMask;
					}
				} else if ((self->regs[off] & rdna4fams2rt::kOtgBusyMask) == 0u &&
				           (self->regs[off] & (1u << 8)) != 0u) {
					++self->otgBusyPollCount[p];
				}
			} else if (off == rdna4fams2rt::kSeg2Dpg0Status + p * rdna4fams2rt::kSeg2DpgStride) {
				++self->dpgPollCount[p];
				if (self->dpgPending[p] > 0u) {
					--self->dpgPending[p];
					if (self->dpgPending[p] == 0u) {
						self->regs[off] &= ~rdna4fams2rt::kDpgPendingMask;
					}
				}
			} else if (off == rdna4modeset::kSeg2Otg0PipeUpd + p * rdna4modeset::kSeg2OtgStride) {
				++self->otgUpdatePollCount[p];
				if (!self->stallOtgUpdatePending && self->otgUpdatePending[p] > 0u) {
					--self->otgUpdatePending[p];
					if (self->otgUpdatePending[p] == 0u) {
						self->regs[off] &= ~rdna4fams2rt::kOtgDcRegUpdatePendingMask;
					}
				}
			} else if (off == rdna4modeset::kSeg2Otg0Status + p * rdna4modeset::kSeg2OtgStride) {
				++self->otgVActivePollCount[p];
				if (self->stallOtgVActive) {
					self->regs[off] &= ~rdna4fams2rt::kOtgStatusVActiveMask;
				} else if (self->otgVActivePending[p] > 0u) {
					--self->otgVActivePending[p];
					if (self->otgVActivePending[p] == 0u) {
						self->regs[off] |= rdna4fams2rt::kOtgStatusVActiveMask;
					}
				}
			}
		}
		if (off == rdna4fams2::kSeg2DmubScratch17) {
			++self->inbox0AckPollCount;
			if (self->inbox0AckPending > 0u) {
				--self->inbox0AckPending;
				if (self->inbox0AckPending == 0u) {
					self->regs[off] = 1u;
				}
			}
		}
		auto it = self->regs.find(off);
		const uint32_t val = (it != self->regs.end()) ? it->second : 0u;
		self->accessLog.push_back(AccessEntry { off, val, false });
		return val;
	}

	static bool wr_seg2(void *cookie, uint32_t off, uint32_t val) {
		auto *self = static_cast<MockRuntime *>(cookie);
		if (off == kSeg2OdmMemPwrCtrl2) self->touchedOdmMemPwrCtrl2 = true;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			if (off == DCN41_HUBP_DCHUBP_MALL_SUB_VP0(p) ||
			    off == DCN41_HUBP_DCHUBP_MALL_SUB_VP1(p) ||
			    off == DCN41_HUBP_DCHUBP_MALL_SUB_VP2(p)) {
				self->touchedSubVpRegs = true;
			}
		}
		if (!seg2_write_allowed(off)) {
			self->allowlistViolation = true;
			return false;
		}
		self->writeLog.push_back(off);
		self->accessLog.push_back(AccessEntry { off, val, true });

		// Enforce CRB shrink-before-grow hardware budget across every write.
		if (off == rdna4det::kSeg2CompbufCtrl ||
		    (off >= rdna4det::kSeg2Det0Ctrl && off < rdna4det::kSeg2Det0Ctrl + rdna4det::kNumPipes)) {
			const uint32_t req = val & rdna4det::kDetSizeMask;
			const uint32_t committed = (val & ~rdna4det::kDetCurMask) | (req << rdna4det::kDetCurShift);
			self->regs[off] = committed;
			if (self->total_crb_segs() > rdna4det::kHardwareCrbBudgetSegs) {
				self->crbBudgetOverflow = true;
				self->regs[rdna4det::kSeg2CompbufCtrl] |= rdna4det::kCompbufCfgErrMask;
			}
			return true;
		}

		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			const uint32_t ob = p * rdna4modeset::kSeg2OtgStride;
			const uint32_t odmB = p * rdna4modeset::kSeg2OdmStride;
			const uint32_t dpgB = p * rdna4fams2rt::kSeg2DpgStride;
			if (off == rdna4modeset::kSeg2Otg0ClkCtrl + ob) {
				if ((val & 1u) != 0u) val |= (1u << 8);
				else val &= ~(1u << 8);
			} else if (off == rdna4modeset::kSeg2OptcInClkCtrl + odmB) {
				if ((val & 2u) != 0u) val |= rdna4fams2rt::kOptcInClkOnBit;
				else val &= ~rdna4fams2rt::kOptcInClkOnBit;
			} else if (off == rdna4fams2rt::kSeg2Dpg0Control + dpgB) {
				if ((val & 1u) != 0u && self->dpgPendingDelayPolls > 0u) {
					self->regs[rdna4fams2rt::kSeg2Dpg0Status + dpgB] |= rdna4fams2rt::kDpgPendingMask;
					self->dpgPending[p] = self->dpgPendingDelayPolls;
				} else {
					self->regs[rdna4fams2rt::kSeg2Dpg0Status + dpgB] &= ~rdna4fams2rt::kDpgPendingMask;
					self->dpgPending[p] = 0u;
				}
			} else if (off == rdna4modeset::kSeg2Otg0Control + ob) {
				const uint32_t clkOff = rdna4modeset::kSeg2Otg0ClkCtrl + ob;
				if ((val & 1u) == 0u) {
					val &= ~(1u << 16);
					if (self->otgBusyDelayPolls > 0u) {
						self->regs[clkOff] |= rdna4fams2rt::kOtgBusyMask;
						self->otgBusyPending[p] = self->otgBusyDelayPolls;
					} else {
						self->regs[clkOff] &= ~rdna4fams2rt::kOtgBusyMask;
					}
				} else {
					val |= (1u << 16);
					self->regs[clkOff] |= rdna4fams2rt::kOtgBusyMask;
				}
			} else if (off == rdna4modeset::kSeg2Otg0MasterLock + ob) {
				if ((val & 1u) != 0u) {
					if (!self->stallOtgMasterLock) {
						val |= rdna4fams2rt::kOtgUpdateLockStatusMask;
					}
				} else {
					val &= ~rdna4fams2rt::kOtgUpdateLockStatusMask;
					if (self->stallOtgUpdatePending || self->otgUpdatePendingDelayPolls > 0u) {
						self->regs[rdna4modeset::kSeg2Otg0PipeUpd + ob] |=
						    rdna4fams2rt::kOtgDcRegUpdatePendingMask;
						self->otgUpdatePending[p] = self->otgUpdatePendingDelayPolls;
					} else {
						self->regs[rdna4modeset::kSeg2Otg0PipeUpd + ob] &=
						    ~rdna4fams2rt::kOtgDcRegUpdatePendingMask;
						self->otgUpdatePending[p] = 0u;
					}
				}
			} else if (off == DCN41_HUBP_DCHUBP_CNTL(p)) {
				if ((val & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u) {
					val |= rdna4fams2rt::kHubpNoOutstandingReqMask | rdna4fams2rt::kHubpInBlankMask;
				}
			}
		}

		if (off == rdna4fams2::kSeg2DmubInbox0Wptr) {
			self->inbox0Writes.push_back(val);
			const bool isLock = (val == rdna4fams2::encode_inbox0_hw_lock(true));
			const bool isUnlock = (val == rdna4fams2::encode_inbox0_hw_lock(false));
			if (isLock) {
				++self->inbox0LockCalls;
				self->events.push_back("inbox0_lock");
			} else if (isUnlock) {
				++self->inbox0UnlockCalls;
				self->events.push_back("inbox0_unlock");
			}
			const bool stall = (isLock && self->stallInbox0Lock) || (isUnlock && self->stallInbox0Unlock);
			if (stall) {
				self->inbox0AckPending = 0u;
				self->regs[rdna4fams2::kSeg2DmubScratch17] = 0u;
			} else if (self->inbox0AckDelayPolls > 0u) {
				self->inbox0AckPending = self->inbox0AckDelayPolls;
				self->regs[rdna4fams2::kSeg2DmubScratch17] = 0u;
			} else {
				self->inbox0AckPending = 0u;
				self->regs[rdna4fams2::kSeg2DmubScratch17] = 1u;
			}
		}

		if (off == DCN41_DCHUBBUB_ARB_MALL_CNTL ||
		    off == DCN41_HUBP_DCHUBP_MALL_CONFIG(0u) ||
		    off == DCN41_HUBP_DCHUBP_MALL_CONFIG(1u) ||
		    off == DCN41_HUBP_DCHUBP_MALL_CONFIG(2u) ||
		    off == DCN41_HUBP_DCHUBP_MALL_CONFIG(3u)) {
			self->events.push_back("mall_write");
		}
		self->regs[off] = val;
		return true;
	}

	static void delay_us(void *, uint32_t) {}

	static bool ops_dal_active(void *c) { return static_cast<MockRuntime *>(c)->dalActive; }
	static bool ops_dal_faulted(void *c) { return static_cast<MockRuntime *>(c)->dalFaulted; }
	static uint8_t ops_dal_fams2_ver(void *c) { return static_cast<MockRuntime *>(c)->dalFams2Ver; }
	static void ops_note_fams2_armed(void *c, bool armed) {
		static_cast<MockRuntime *>(c)->dmubFams2Noted = armed;
	}
	static void ops_publish_flip_route(void *c, bool active, uint32_t mainPipe, uint32_t phantomPipe) {
		auto *self = static_cast<MockRuntime *>(c);
		self->flipRouteActive = active;
		self->flipRouteMainPipe = mainPipe;
		self->flipRoutePhantomPipe = phantomPipe;
		++self->flipRouteUpdates;
	}
	static bool ops_pin_uclk_top(void *c) {
		auto *self = static_cast<MockRuntime *>(c);
		++self->pinCalls;
		self->events.push_back("pin_uclk_top");
		if (self->failUclkPin) return false;
		self->uclkPinned = true;
		return true;
	}
	static bool ops_submit_dmub(void *c, const dcn41_dmub_cmd *cmds, uint32_t count) {
		auto *self = static_cast<MockRuntime *>(c);
		if (!cmds || count == 0u || self->failDmubSubmit) return false;
		++self->dmubBatches;
		self->events.push_back("dmub_submit");
		for (uint32_t i = 0u; i < count; ++i) self->dmubCmds.push_back(cmds[i]);
		return true;
	}
	static bool ops_arm_dalsmc(void *c, uint8_t cabWays) {
		auto *self = static_cast<MockRuntime *>(c);
		++self->dalsmcArmCalls;
		self->lastDalsmcCabWays = cabWays;
		self->events.push_back("dalsmc_arm");
		return !self->failDalsmcArm;
	}
	static bool ops_disarm_dalsmc(void *c, bool hadCab) {
		auto *self = static_cast<MockRuntime *>(c);
		++self->dalsmcDisarmCalls;
		self->lastDalsmcDisarmHadCab = hadCab;
		self->events.push_back("dalsmc_disarm");
		return true;
	}

	rdna4fams2rt::RuntimeOps ops() {
		rdna4fams2rt::RuntimeOps o {};
		o.hw = { this, rd_seg2, wr_seg2, delay_us, rd_seg1, wr_seg1, rd_seg3, wr_seg3 };
		o.cookie = this;
		o.dalActive = ops_dal_active;
		o.dalFaulted = ops_dal_faulted;
		o.dalFams2Ver = ops_dal_fams2_ver;
		o.submitDmubBatch = ops_submit_dmub;
		o.pinUclkTop = ops_pin_uclk_top;
		o.noteFams2Armed = ops_note_fams2_armed;
		o.publishFlipRoute = ops_publish_flip_route;
		o.armDalsmcSubvp = ops_arm_dalsmc;
		o.disarmDalsmcSubvp = ops_disarm_dalsmc;
		return o;
	}
};

template <size_t Count>
rdna4dal::ClockSnapshotRow make_row(const uint32_t (&kHz)[Count], uint32_t dcMaxMHz = 0u) {
	rdna4dal::ClockSnapshotRow r { Count, Count, {}, dcMaxMHz, dcMaxMHz * 1000u, false };
	for (size_t i = 0u; i < Count; ++i) r.kHz[i] = kHz[i];
	return r;
}

rdna4dal::ClockSnapshot make_clocks(uint32_t umcChannels) {
	return rdna4dal::ClockSnapshot {
		make_row(fixture_dcfclk_khz, 1300u),
		make_row(fixture_socclk_khz),
		make_row(fixture_dtbclk_khz),
		make_row(fixture_dispclk_khz),
		make_row(fixture_dppclk_khz),
		make_row(fixture_uclk_khz, 1000u),
		make_row(fixture_fclk_khz),
		umcChannels,
		{ 0x1234002du, 0x19u, 0x1002u },
	};
}

rdna4atom::Board make_board(uint32_t channels) {
	return rdna4atom::Board { channels, 2u, 100000u, 4000u, 410u, 540u };
}

rdna4fams2rt::PrimaryModeInput mode_standard_non_dsc() {
	rdna4fams2rt::PrimaryModeInput m {};
	m.hActive = 3840u; m.hTotal = 4000u; m.hFront = 48u; m.hSync = 32u;
	m.vActive = 2160u; m.vTotal = 2222u; m.vFront = 3u;  m.vSync = 5u;
	m.pixelKHz = 533250u; m.pitchPixels = 3840u;
	m.isDp = true; m.dpLinkRateCode = 0x1eu; m.lanes = 4u;
	m.dscEnabled = false; m.bpc = 8u;
	return m;
}

rdna4fams2rt::PrimaryModeInput mode_short_vblank_dsc(uint32_t hActive, uint32_t hTotal,
                                                     uint32_t vActive, uint32_t vTotal,
                                                     uint32_t pixelKHz, uint32_t pitchPixels,
                                                     uint8_t dscSlices, uint16_t dscBppX16) {
	rdna4fams2rt::PrimaryModeInput m {};
	m.hActive = hActive; m.hTotal = hTotal; m.hFront = 48u; m.hSync = 32u;
	m.vActive = vActive; m.vTotal = vTotal; m.vFront = 3u;  m.vSync = 5u;
	m.pixelKHz = pixelKHz; m.pitchPixels = pitchPixels;
	m.isDp = true; m.dpLinkRateCode = 0x1eu; m.lanes = 4u;
	m.dscEnabled = dscSlices != 0u; m.dscSlices = dscSlices; m.dscBppX16 = dscBppX16; m.bpc = 8u;
	return m;
}

rdna4fams2rt::PrimaryModeInput mode_uhd_high_refresh_dsc() {
	return mode_short_vblank_dsc(3840u, 4000u, 2160u, 2222u, 1279872u, 3840u, 4u, 192u);
}

rdna4fams2rt::PrimaryModeInput mode_uwqhd_high_refresh_dsc() {
	return mode_short_vblank_dsc(3440u, 3600u, 1440u, 1495u, 941850u, 3456u, 4u, 192u);
}

rdna4fams2rt::PrimaryModeInput mode_uhd_120_non_dsc() {
	return mode_short_vblank_dsc(3840u, 4000u, 2160u, 2222u, 1066500u, 3840u, 0u, 0u);
}

rdna4fams2rt::SolveRequest make_req(amdgpu::AsicId asic, uint32_t channels,
                                    const rdna4fams2rt::PrimaryModeInput &mode) {
	rdna4fams2rt::SolveRequest r {};
	r.asic = asic;
	r.boardValid = true;
	r.board = make_board(channels);
	r.clocksValid = true;
	r.clocks = make_clocks(channels);
	r.powerSource = rdna4dml::PowerSource::AC;
	r.mode = mode;
	r.fams2Allowed = true;
	r.mallAllowed = true;
	r.dalActive = true;
	r.dalFaulted = false;
	r.dalFams2Ver = rdna4pwr::kFams21Version;
	return r;
}

rdna4fams2rt::ArmContext make_ctx(const rdna4fams2rt::PrimaryModeInput &mode,
                                  uint32_t mainPipe = 0u, uint64_t gen = 1u) {
	rdna4fams2rt::ArmContext ctx {};
	ctx.ownerId = 0x1001ull;
	ctx.modeGeneration = gen;
	ctx.mainPipe = mainPipe;
	ctx.softwareOccupiedPipeMask = 0u;
	ctx.det0Allowed = true;
	ctx.disp2Active = false;
	ctx.fams2Allowed = true;
	ctx.mallAllowed = true;
	ctx.mode = mode;
	return ctx;
}

void test_non_dsc_crb_and_allowlist() {
	const uint32_t pipes[] = { 0u, 1u, 2u };
	const auto mode = mode_standard_non_dsc();
	for (uint32_t mainPipe : pipes) {
		MockRuntime hw(mainPipe);
		rdna4fams2rt::SolvePlan plan {};
		const auto req = make_req(amdgpu::AsicId::Navi44, 8u, mode);
		expect(rdna4fams2rt::prepare_and_solve(req, &rdna4dml::solve, plan) && plan.valid,
		       "non-DSC live board and PMFW snapshot solve via DML2.1");

		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, mainPipe, 1u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only ||
		       arm.outcome == rdna4fams2rt::ArmOutcome::kFams2Armed,
		       "non-DSC mode applies 21-segment CRB/DET on active main pipe");
		expect(!hw.allowlistViolation && !hw.touchedOdmMemPwrCtrl2 && !hw.crbBudgetOverflow,
		       "non-DSC writes stay inside allowlist without touching ODM_MEM_PWR_CTRL2 or overflowing CRB");
		expect((hw.regs[rdna4det::kSeg2CompbufCtrl] & rdna4det::kCompbufCfgErrMask) == 0u,
		       "COMPBUF CONFIG_ERROR remains clear");
		expect(state.a3Applied && state.mainPipe == mainPipe &&
		       state.mainDetSegs == 20u && state.compbufSegs == 1u &&
		       (hw.regs[rdna4det::kSeg2Det0Ctrl + mainPipe] & rdna4det::kDetSizeMask) == 20u,
		       "CRB allocation targets the active main pipe DET register");
		expect(hw.regs[rdna4det::kSeg2CompbufRsvSpace] == rdna4det::kCompbufRsvSpaceDcn401,
		       "COMPBUF_RESERVED_SPACE is initialized to 256 (64B units)");
		expect(hw.regs[rdna4det::kSeg2WmUrgA] == plan.solved.watermarks[0].urgent &&
		       hw.regs[rdna4det::kSeg2WmUrgB] == plan.solved.watermarks[1].urgent,
		       "HUBBUB watermark sets A and B match solved cycles");
		const uint32_t hb = mainPipe * rdna4det::kSeg2HubpStride;
		const uint32_t ob = mainPipe * rdna4modeset::kSeg2OtgStride;
		const auto &mainRegs = plan.solved.streams[0].mainHubpRegs[0];
		const auto &gs = plan.solved.streams[0].globalSync;
		const uint32_t vBlankStart = mode.vTotal - mode.vFront;
		const uint32_t vBlankEnd = vBlankStart - mode.vActive;
		const uint32_t wantFp2 = (gs.vstartupLines > vBlankEnd + 1u) ? (gs.vstartupLines - (vBlankEnd + 1u)) : 0u;
		expect(mainRegs.valid &&
		       hw.regs[rdna4modeset::kSeg2Otg0VStartup + ob] == gs.vstartupLines &&
		       hw.regs[rdna4modeset::kSeg2Otg0VUpdate + ob] ==
		           (gs.vupdateOffsetPixels | (gs.vupdateWidthPixels << 16)) &&
		       hw.regs[rdna4modeset::kSeg2Otg0VReady + ob] == gs.vreadyOffsetPixels &&
		       hw.regs[rdna4modeset::kSeg2Vtg0Control + mainPipe] ==
		           ((1u << 31) | (vBlankStart << 16) | wantFp2) &&
		       hw.regs[rdna4det::kSeg2HubpReq0Ttu0 + hb] != 0u &&
		       hw.regs[rdna4det::kSeg2HubpReq0Ttu1 + hb] != 0u &&
		       hw.regs[rdna4fams2rt::kSeg2Hubp0DebugDb + hb] == rdna4fams2rt::kHubpDebugDbMissionMode &&
		       hw.regs[rdna4modeset::kSeg2HubpReq0DstDim + hb] == (mainRegs.refcycPerHTotal & 0x1fffffu) &&
		       hw.regs[rdna4modeset::kSeg2HubpReq0RefToPix + hb] == (mainRegs.refFreqToPixFreq & 0x1fffffu) &&
		       (hw.regs[rdna4fams2rt::kSeg2HubpRet0Control + hb] & ~rdna4fams2rt::kHubpRetPlane1BaseMask) ==
		           0x00e40000u &&
		       (hw.regs[rdna4modeset::kSeg2Otg0MasterLock + ob] & 1u) == 0u,
		       "main HUBP RQ/DLG/TTU/DEBUG_DB are programmed under OTG_MASTER_UPDATE_LOCK while preserving HUBPRET crossbar bits");
		expect((hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(mainPipe)] & rdna4cursor::kMallUseForCursorBit) == 0u &&
		       (hw.regs[DCN41_DCHUBBUB_ARB_MALL_CNTL] & DCN41_DCHUBBUB_ARB_MALL_CNTL__GLOBAL_USE_MALL_FOR_SS_MASK) == 0u,
		       "USE_MALL_FOR_CURSOR and Static Screen CAB stay off when SubVP is inactive");
	}
}

void test_short_vblank_dsc_subvp_and_underflow_circuit_breaker() {
	struct TopologyCase {
		amdgpu::AsicId asic;
		uint32_t channels;
		uint32_t mainPipe;
		uint32_t expectedPhantom;
		rdna4fams2rt::PrimaryModeInput mode;
	};
	const TopologyCase cases[] = {
		{ amdgpu::AsicId::Navi44, 8u,  0u, 1u, mode_uhd_high_refresh_dsc() },
		{ amdgpu::AsicId::Navi48, 16u, 1u, 2u, mode_uwqhd_high_refresh_dsc() },
		{ amdgpu::AsicId::Navi44, 8u,  2u, 1u, mode_uhd_120_non_dsc() },
	};

	for (const auto &tc : cases) {
		MockRuntime hw(tc.mainPipe);
		hw.otgBusyDelayPolls = 2u;
		hw.dpgPendingDelayPolls = 2u;
		hw.otgUpdatePendingDelayPolls = 2u;
		hw.otgVActivePending[tc.mainPipe] = 2u;
		hw.regs[rdna4modeset::kSeg2Otg0Status + tc.mainPipe * rdna4modeset::kSeg2OtgStride] = 0u;
		rdna4fams2rt::SolvePlan plan {};
		const auto req = make_req(tc.asic, tc.channels, tc.mode);
		expect(rdna4fams2rt::prepare_and_solve(req, &rdna4dml::solve, plan) && plan.valid,
		       "short-VBLANK DSC profile solves via DML2.1");
		expect(plan.solved.uclkPstateSupported && plan.solved.fams2Required,
		       "short-VBLANK DSC profile reports FAMS2-backed UCLK P-state support");

		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(tc.mode, tc.mainPipe, 7u), plan);
		const bool expectSubvp = plan.solved.streams[0].phantom;
		expect(arm.outcome == (expectSubvp ? rdna4fams2rt::ArmOutcome::kSubvpArmed
		                                   : rdna4fams2rt::ArmOutcome::kFams2Armed),
		       "short-VBLANK DSC profile arms FAMS2 (and SubVP when required by DML2.1)");
		expect(!hw.allowlistViolation && !hw.touchedOdmMemPwrCtrl2 && !hw.crbBudgetOverflow &&
		       !hw.touchedSubVpRegs,
		       "FAMS2/SubVP arm stays inside allowlist without touching ODM_MEM_PWR_CTRL2, CRB overflow, or DMUB-owned SUB_VP0..2");
		expect(hw.dmubBatches == 1u && arm.fams2CmdCount > 0u &&
		       hw.dmubCmds.size() == arm.fams2CmdCount &&
		       rdna4fams2rt::verify_fams21_ring_commands(hw.dmubCmds.data(), arm.fams2CmdCount),
		       "FAMS2 v2.1 ring commands use only subtypes 4/5/6 (never IB_CONFIG=7)");
		expect((hw.dmubCmds[0].payload[rdna4fams2::mapping::kFeatureOffset] &
		        rdna4fams2::kFeatureEnableOffloadFlip) != 0u,
		       "FAMS2 v2.1 CONFIG unconditionally enables offload_flip even before scanout acquires");
		expect(hw.regs[rdna4det::kSeg2TimeoutDetect2] ==
		           (0x08000000u | plan.solved.pstateStallThreshold) &&
		       plan.solved.pstateStallThreshold == 5000000u &&
		       ((hw.regs[rdna4det::kSeg2CtrlStatus] & rdna4det::kCtrlStatusHwDebugSdpifRateLimitBit) != 0u) ==
		           plan.solved.allowSdpifRateLimitWhenCstateReq,
		       "arm_hardware programs TIMEOUT_DETECTION_CTRL2 (100 ms, preserving DETECTION_EN) and CTRL_STATUS.HW_DEBUG[5]");
		expect(hw.inbox0LockCalls == 1u && hw.inbox0UnlockCalls == 1u &&
		       hw.inbox0Writes.size() == 2u &&
		       hw.inbox0Writes[0] == rdna4fams2::encode_inbox0_hw_lock(true) &&
		       hw.inbox0Writes[1] == rdna4fams2::encode_inbox0_hw_lock(false),
		       "arm_hardware brackets FAMS2_CONFIG with INBOX0 HW lock acquire and release");
		expect(hw.dalsmcArmCalls == 1u && state.dalsmcArmed && state.uclkUnpinAllowed &&
		       (!expectSubvp || (arm.cabWays > 0u && hw.lastDalsmcCabWays == arm.cabWays)),
		       "arm_hardware completes DALSMC FAMS2/CAB handshake with valid CAB ways");
		expect(hw.flipRouteActive && hw.flipRouteMainPipe == tc.mainPipe &&
		       hw.flipRoutePhantomPipe == (expectSubvp ? tc.expectedPhantom : rdna4fams2rt::kNoPipe),
		       "arm_hardware publishes active flip route for main and phantom pipes");

		if (expectSubvp) {
			expect(arm.phantomPipe == tc.expectedPhantom,
			       "SubVP selects the first non-conflicting idle phantom pipe");
			const uint32_t phPipe = tc.expectedPhantom;
			const uint32_t phOb = phPipe * rdna4modeset::kSeg2OtgStride;
			const uint32_t phOdm = phPipe * rdna4modeset::kSeg2OdmStride;
			const uint32_t phDpg = phPipe * rdna4fams2rt::kSeg2DpgStride;
			const uint32_t phMpcc = phPipe * rdna4fams2rt::kSeg3MpccStride;
			const uint32_t mh = tc.mainPipe * rdna4det::kSeg2HubpStride;
			const uint32_t ph = phPipe * rdna4det::kSeg2HubpStride;
			const auto &pv = plan.solved.streams[0].phantomVertical;
			const auto &mainRegs = plan.solved.streams[0].mainHubpRegs[0];
			const auto &phRegs = plan.solved.streams[0].phantomHubpRegs[0];
			const uint32_t mainOb = tc.mainPipe * rdna4modeset::kSeg2OtgStride;
			const uint32_t wantMainReqSize =
				(mainRegs.swathHeight & 0x7u) |
				((mainRegs.pteRowHeightLinear & 0x7u) << 4) |
				((mainRegs.chunkSize & 0x7u) << 8) |
				((mainRegs.minChunkSize & 0x3u) << 11) |
				((mainRegs.dpteGroupSize & 0x7u) << 20) |
				((mainRegs.mpteGroupSize & 0x7u) << 24);
			const uint32_t wantMainExp =
				(mainRegs.drqExpansionMode & 0x3u) |
				((mainRegs.crqExpansionMode & 0x3u) << 2) |
				((mainRegs.mrqExpansionMode & 0x3u) << 4) |
				((mainRegs.prqExpansionMode & 0x3u) << 6);
			expect(mainRegs.valid &&
			       hw.regs[rdna4fams2rt::kSeg2Hubp0ReqSizeCfg + mh] == wantMainReqSize &&
			       hw.regs[rdna4fams2rt::kSeg2Hubp0ReqSizeCfg + mh] ==
			           hw.regs[rdna4fams2rt::kSeg2Hubp0ReqSizeCfg + ph] &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0ExpMode + mh] == wantMainExp &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0ExpMode + mh] ==
			           hw.regs[rdna4fams2rt::kSeg2HubpReq0ExpMode + ph] &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0Blank0 + mh] ==
			           ((mainRegs.refcycHBlankEnd & 0x1fffu) | ((mainRegs.dlgVBlankEnd & 0x7fffu) << 16)) &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0Blank1 + mh] == (mainRegs.minDstYNextStart & 0x3ffffu) &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0DstDim + mh] == (mainRegs.refcycPerHTotal & 0x1fffffu) &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0RefToPix + mh] == (mainRegs.refFreqToPixFreq & 0x1fffffu) &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0PerLineP + mh] ==
			           ((mainRegs.refcycPerLineDeliveryPreL & 0x1fffu) |
			            ((mainRegs.refcycPerLineDeliveryPreC & 0x1fffu) << 16)) &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0PerLine + mh] ==
			           ((mainRegs.refcycPerLineDeliveryL & 0x1fffu) |
			            ((mainRegs.refcycPerLineDeliveryC & 0x1fffu) << 16)) &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0Prefetch + mh] ==
			           ((mainRegs.vratioPrefetch & 0x3fffffu) | ((mainRegs.dstYPrefetch & 0xffu) << 24)) &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0GlobalTtu + mh] ==
			           ((mainRegs.minTtuVblank & 0x00ffffffu) | ((mainRegs.qosLevelFlip & 0xfu) << 28)) &&
			       hw.regs[rdna4fams2rt::kSeg2Hubp0DebugDb + mh] == rdna4fams2rt::kHubpDebugDbMissionMode &&
			       (hw.regs[rdna4fams2rt::kSeg2HubpRet0Control + mh] & ~rdna4fams2rt::kHubpRetPlane1BaseMask) ==
			           0x00e40000u &&
			       hw.regs[rdna4modeset::kSeg2Otg0PstateReg + mainOb] ==
			           (0x05100000u | (plan.solved.streams[0].globalSync.pstateKeepoutStartLines &
			                           rdna4fams2rt::kOtgPstateKeepoutMask)) &&
			       ((hw.regs[rdna4fams2rt::kSeg2Otg0GlobalCtrl2 + mainOb] &
			         rdna4fams2rt::kOtgMasterLockSelMask) >>
			        rdna4fams2rt::kOtgMasterLockSelShift) == tc.mainPipe &&
			       (hw.regs[rdna4fams2rt::kSeg2Otg0GlobalCtrl2 + mainOb] &
			        ~rdna4fams2rt::kOtgMasterLockSelMask) == 0x00010400u &&
			       (hw.regs[rdna4modeset::kSeg2Otg0MasterLock + mainOb] & 1u) == 0u &&
			       hw.otgUpdatePending[tc.mainPipe] == 0u && hw.otgUpdatePollCount[tc.mainPipe] >= 2u,
			       "main HUBP DML2.1 RQ/DLG/GLOBAL_TTU and OTG_PSTATE_KEEPOUT latch under OTG_MASTER_UPDATE_LOCK and match phantom chunk/expansion geometry");
			const auto &gs = plan.solved.streams[0].globalSync;
			const uint32_t mainVBlankStart = tc.mode.vTotal - tc.mode.vFront;
			const uint32_t mainVBlankEnd = mainVBlankStart - tc.mode.vActive;
			const uint32_t wantMainFp2 =
				(gs.vstartupLines > mainVBlankEnd + 1u) ? (gs.vstartupLines - (mainVBlankEnd + 1u)) : 0u;
			const bool wantMainVready = rdna4fams2rt::compute_vready_at_or_after_vsync(
				gs.vstartupLines, gs.vupdateOffsetPixels, gs.vupdateWidthPixels,
				gs.vreadyOffsetPixels, tc.mode.hTotal, mainVBlankEnd);
			expect(hw.regs[rdna4det::kSeg2CompbufRsvSpace] == rdna4det::kCompbufRsvSpaceDcn401 &&
			       hw.regs[rdna4modeset::kSeg2Otg0VStartup + mainOb] == gs.vstartupLines &&
			       hw.regs[rdna4modeset::kSeg2Otg0VUpdate + mainOb] ==
			           (gs.vupdateOffsetPixels | (gs.vupdateWidthPixels << 16)) &&
			       hw.regs[rdna4modeset::kSeg2Otg0VReady + mainOb] == gs.vreadyOffsetPixels &&
			       hw.regs[rdna4modeset::kSeg2Vtg0Control + tc.mainPipe] ==
			           ((1u << 31) | (mainVBlankStart << 16) | wantMainFp2) &&
			       ((hw.regs[DCN41_HUBP_DCHUBP_CNTL(tc.mainPipe)] & rdna4fams2rt::kHubpVreadyAtOrAfterBit) != 0u) ==
			           wantMainVready &&
			       hw.otgVActivePending[tc.mainPipe] == 0u && hw.otgVActivePollCount[tc.mainPipe] >= 2u,
			       "main OTG global sync, VTG (after VACTIVE poll), HUBP VREADY_AT_OR_AFTER_VSYNC, and COMPBUF_RESERVED_SPACE=256 are programmed from DML2.1");
			size_t idxMainLockSel = SIZE_MAX, idxMainLockOn = SIZE_MAX, idxMainVStartWr = SIZE_MAX;
			size_t idxMainVActiveRd = SIZE_MAX, idxMainVtgWr = SIZE_MAX, idxMainHubpCntlWr = SIZE_MAX;
			size_t idxMainReqWr = SIZE_MAX;
			size_t idxMainLockOff = SIZE_MAX, idxMainUpdPoll = SIZE_MAX, idxPhantomBlank = SIZE_MAX;
			size_t idxPhClkOn = SIZE_MAX, idxForceWmProp = SIZE_MAX, idxInbox0Lock = SIZE_MAX;
			for (size_t i = 0u; i < hw.accessLog.size(); ++i) {
				const auto &a = hw.accessLog[i];
				if (a.isWrite && a.off == rdna4fams2rt::kSeg2Otg0GlobalCtrl2 + mainOb &&
				    idxMainLockSel == SIZE_MAX) {
					idxMainLockSel = i;
				}
				if (a.isWrite && a.off == rdna4modeset::kSeg2Otg0MasterLock + mainOb) {
					if ((a.val & 1u) != 0u && idxMainLockOn == SIZE_MAX) idxMainLockOn = i;
					else if ((a.val & 1u) == 0u && idxMainLockOn != SIZE_MAX && idxMainLockOff == SIZE_MAX)
						idxMainLockOff = i;
				}
				if (a.isWrite && a.off == rdna4modeset::kSeg2Otg0VStartup + mainOb &&
				    idxMainVStartWr == SIZE_MAX) {
					idxMainVStartWr = i;
				}
				if (!a.isWrite && a.off == rdna4modeset::kSeg2Otg0Status + mainOb &&
				    idxMainVStartWr != SIZE_MAX && idxMainVActiveRd == SIZE_MAX) {
					idxMainVActiveRd = i;
				}
				if (a.isWrite && a.off == rdna4modeset::kSeg2Vtg0Control + tc.mainPipe &&
				    idxMainVtgWr == SIZE_MAX) {
					idxMainVtgWr = i;
				}
				if (a.isWrite && a.off == DCN41_HUBP_DCHUBP_CNTL(tc.mainPipe) &&
				    idxMainHubpCntlWr == SIZE_MAX) {
					idxMainHubpCntlWr = i;
				}
				if (a.isWrite && a.off == rdna4fams2rt::kSeg2Hubp0ReqSizeCfg + mh &&
				    idxMainReqWr == SIZE_MAX) {
					idxMainReqWr = i;
				}
				if (!a.isWrite && a.off == rdna4modeset::kSeg2Otg0PipeUpd + mainOb &&
				    idxMainLockOff != SIZE_MAX && idxMainUpdPoll == SIZE_MAX) {
					idxMainUpdPoll = i;
				}
				if (a.isWrite && a.off == DCN41_HUBP_DCHUBP_CNTL(phPipe) &&
				    idxPhantomBlank == SIZE_MAX) {
					idxPhantomBlank = i;
				}
				if (a.isWrite && a.off == rdna4fams2rt::kSeg2Hubp0ClkCntl + ph &&
				    (a.val & rdna4fams2rt::kHubpClkEnableBit) != 0u && idxPhClkOn == SIZE_MAX) {
					idxPhClkOn = i;
				}
				if (a.isWrite && a.off == rdna4det::kSeg2WmUrgA && idxPhClkOn != SIZE_MAX &&
				    idxForceWmProp == SIZE_MAX) {
					idxForceWmProp = i;
				}
				if (a.isWrite && a.off == rdna4fams2::kSeg2DmubInbox0Wptr && idxInbox0Lock == SIZE_MAX) {
					idxInbox0Lock = i;
				}
			}
			expect(idxMainLockSel < idxMainLockOn && idxMainLockOn < idxMainVStartWr &&
			       idxMainVStartWr < idxMainVActiveRd && idxMainVActiveRd < idxMainVtgWr &&
			       idxMainVtgWr < idxMainHubpCntlWr && idxMainHubpCntlWr < idxMainReqWr &&
			       idxMainReqWr < idxMainLockOff && idxMainLockOff < idxMainUpdPoll &&
			       idxMainUpdPoll < idxPhantomBlank && idxPhantomBlank < idxPhClkOn &&
			       idxPhClkOn < idxForceWmProp && idxForceWmProp < idxInbox0Lock &&
			       idxInbox0Lock != SIZE_MAX,
			       "main global-sync/VTG/HUBP update latches before phantom bringup, and force_wm_propagate runs after phantom HUBP clock-on before FAMS2_CONFIG");
			const uint64_t pixHz = static_cast<uint64_t>(tc.mode.pixelKHz) * 1000ull;
			const uint64_t refHz = static_cast<uint64_t>(plan.input.soc.references.dpRefKHz) * 1000ull;
			const uint32_t wantDtoInt = static_cast<uint32_t>(pixHz / refHz);
			const uint32_t wantDtoPhase = static_cast<uint32_t>(pixHz - wantDtoInt * refHz);
			const uint32_t wantDtoMod = static_cast<uint32_t>(refHz);
			const uint32_t dtbShift = 3u * phPipe;
			const uint32_t divShift = 1u + 5u * phPipe;

			expect((hw.seg1Regs[rdna4fams2rt::kSeg1DccgGateDisable5] & (1u << phPipe)) != 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2DccgGateDisable3] &
			        rdna4fams2rt::dccg_gate_disable3_mask(phPipe)) == 0u &&
			       ((hw.seg1Regs[rdna4fams2rt::kSeg1DtbclkPCntl] >> dtbShift) & 0x7u) == 0x4u &&
			       hw.seg1Regs[rdna4modeset::kSeg1DpDto0Phase + phPipe * 4u] == wantDtoPhase &&
			       hw.seg1Regs[rdna4modeset::kSeg1DpDto0Modulo + phPipe * 4u] == wantDtoMod &&
			       ((hw.seg1Regs[rdna4modeset::kSeg1OtgPixRateDiv] >> divShift) & 0xfu) == wantDtoInt &&
			       (hw.seg1Regs[rdna4modeset::kSeg1Otg0PixRateCntl + phPipe * 4u] &
			        rdna4fams2rt::kOtgPixRateDpDtoBits) == rdna4fams2rt::kOtgPixRateDpDtoBits,
			       "phantom virtual DP DTO, DCCG_GATE_DISABLE_CNTL5, and DTBCLK_P pixel clock registers are programmed without touching DP-HPO DCCG3");
			// Verify exact upstream DCN 4.01 cold-phantom bringup sequence:
			//   HUBP_BLANK_EN=1 -> NO_OUTSTANDING_REQ poll -> HUBP_CLK_CNTL -> surface/DML2.1 DLG ->
			//   MALL_CONFIG -> DPG blank -> VTG_ENABLE=1 -> OTG_MASTER_EN=1 -> DPG_PENDING==0 ->
			//   OTG_MASTER_EN=0 -> OTG_BUSY==0.
			size_t idxBlankWr = SIZE_MAX, idxNoReqRd = SIZE_MAX, idxHubpClkWr = SIZE_MAX;
			size_t idxSurfWr = SIZE_MAX, idxMallWr = SIZE_MAX, idxDpgWr = SIZE_MAX, idxVtgWr = SIZE_MAX;
			size_t idxOtgPulseOn = SIZE_MAX, idxDpgPoll = SIZE_MAX, idxOtgPulseOff = SIZE_MAX, idxOtgBusyPoll = SIZE_MAX;
			for (size_t i = 0u; i < hw.accessLog.size(); ++i) {
				const auto &a = hw.accessLog[i];
				if (a.isWrite && a.off == DCN41_HUBP_DCHUBP_CNTL(phPipe) &&
				    (a.val & DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u &&
				    idxBlankWr == SIZE_MAX) {
					idxBlankWr = i;
				}
				if (!a.isWrite && a.off == DCN41_HUBP_DCHUBP_CNTL(phPipe) &&
				    idxBlankWr != SIZE_MAX && idxNoReqRd == SIZE_MAX) {
					idxNoReqRd = i;
				}
				if (a.isWrite && a.off == rdna4fams2rt::kSeg2Hubp0ClkCntl + ph &&
				    (a.val & rdna4fams2rt::kHubpClkEnableBit) != 0u &&
				    idxHubpClkWr == SIZE_MAX) {
					idxHubpClkWr = i;
				}
				if (a.isWrite && a.off == rdna4fams2rt::kSeg2Hubp0SurfConfig + ph &&
				    idxSurfWr == SIZE_MAX) {
					idxSurfWr = i;
				}
				if (a.isWrite && a.off == DCN41_HUBP_DCHUBP_MALL_CONFIG(phPipe) &&
				    (a.val & DCN41_HUBP_DCHUBP_MALL_CONFIG__USE_MALL_SEL_MASK) != 0u &&
				    idxMallWr == SIZE_MAX) {
					idxMallWr = i;
				}
				if (a.isWrite && a.off == rdna4fams2rt::kSeg2Dpg0Control + phDpg &&
				    a.val == rdna4fams2rt::kDpgSolidBlankCtrl && idxDpgWr == SIZE_MAX) {
					idxDpgWr = i;
				}
				if (a.isWrite && a.off == rdna4modeset::kSeg2Vtg0Control + phPipe &&
				    (a.val & (1u << 31)) != 0u && idxVtgWr == SIZE_MAX) {
					idxVtgWr = i;
				}
				if (a.isWrite && a.off == rdna4modeset::kSeg2Otg0Control + phOb) {
					if ((a.val & rdna4fams2rt::kOtgCtrlClearMask) ==
					        (rdna4fams2rt::kOtgDisablePointEndFrame | 1u) &&
					    idxOtgPulseOn == SIZE_MAX) {
						idxOtgPulseOn = i;
					} else if (idxOtgPulseOn != SIZE_MAX &&
					           (a.val & rdna4fams2rt::kOtgCtrlClearMask) == 0u &&
					           idxOtgPulseOff == SIZE_MAX) {
						idxOtgPulseOff = i;
					}
				}
				if (!a.isWrite && a.off == rdna4fams2rt::kSeg2Dpg0Status + phDpg &&
				    idxOtgPulseOn != SIZE_MAX && idxDpgPoll == SIZE_MAX) {
					idxDpgPoll = i;
				}
				if (!a.isWrite && a.off == rdna4modeset::kSeg2Otg0ClkCtrl + phOb &&
				    idxOtgPulseOff != SIZE_MAX && idxOtgBusyPoll == SIZE_MAX) {
					idxOtgBusyPoll = i;
				}
			}
			expect(idxBlankWr < idxNoReqRd && idxNoReqRd < idxHubpClkWr &&
			       idxHubpClkWr < idxSurfWr && idxSurfWr < idxMallWr &&
			       idxMallWr < idxDpgWr && idxDpgWr < idxVtgWr &&
			       idxVtgWr < idxOtgPulseOn && idxOtgPulseOn < idxDpgPoll &&
			       idxDpgPoll < idxOtgPulseOff && idxOtgPulseOff < idxOtgBusyPoll &&
			       idxOtgBusyPoll != SIZE_MAX && hw.dpgPending[phPipe] == 0u &&
			       hw.dpgPollCount[phPipe] >= 2u && hw.otgBusyPending[phPipe] == 0u &&
			       hw.otgBusyPollCount[phPipe] >= 2u,
			       "program_subvp_pipes enforces BLANK_EN/drain -> HUBP_CLK -> DML2.1 DLG -> MALL -> DPG -> VTG -> OTG_ON -> DPG_PENDING=0 -> OTG_OFF -> OTG_BUSY=0 order");
			expect((hw.regs[rdna4modeset::kSeg2OptcInClkCtrl + phOdm] &
			        (3u | rdna4fams2rt::kOptcInClkOnBit)) == (3u | rdna4fams2rt::kOptcInClkOnBit) &&
			       hw.regs[rdna4modeset::kSeg2OptcDataSrcSel + phOdm] ==
			           (rdna4fams2rt::kOptcDataSrcBypassMask | (phPipe << 16)) &&
			       hw.regs[rdna4modeset::kSeg2OptcMemCfg + phOdm] == 0u &&
			       hw.regs[rdna4modeset::kSeg2Otg0HTimingCntl + phOb] == 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2OppPipe0Control + phPipe * rdna4fams2rt::kSeg2OppPipeStride] &
			        rdna4fams2rt::kOppPipeClockEnableBit) != 0u &&
			       hw.regs[rdna4fams2rt::kSeg2Dpg0Control + phDpg] == rdna4fams2rt::kDpgSolidBlankCtrl &&
			       hw.regs[rdna4fams2rt::kSeg2Dpg0Dimensions + phDpg] ==
			           (((tc.mode.hActive & 0x3fffu) << 16) | (pv.active & 0x3fffu)) &&
			       hw.seg3Regs[rdna4fams2rt::kSeg3Mpcc0TopSel + phMpcc] == phPipe &&
			       hw.seg3Regs[rdna4fams2rt::kSeg3Mpcc0BotSel + phMpcc] == rdna4fams2rt::kMpccSelDisconnected &&
			       hw.seg3Regs[rdna4fams2rt::kSeg3Mpcc0OppId + phMpcc] == phPipe &&
			       hw.seg3Regs[rdna4fams2rt::kSeg3Mpcc0Control + phMpcc] == 0xff000001u &&
			       (hw.seg3Regs[rdna4fams2rt::kSeg3MpcOut0Mux + phPipe * rdna4fams2rt::kSeg3MpcOutStride] & 0xfu) == phPipe &&
			       (hw.regs[rdna4modeset::kSeg2Vtg0Control + phPipe] & (1u << 31)) != 0u &&
			       hw.regs[rdna4modeset::kSeg2Otg0VTotal + phOb] == pv.total - 1u &&
			       (hw.regs[rdna4modeset::kSeg2Otg0Control + phOb] &
			        (rdna4det::kOtgActiveMask | rdna4fams2rt::kOtgCtrlClearMask)) == 0u,
			       "phantom ODM/OPTC/OPP/DPG/MPCC/VTG_EN=1 and OTG timing (OTG_H_TIMING_CNTL=0) are programmed with MASTER_EN=0");
			expect((hw.seg1Regs[rdna4fams2rt::kSeg1DccgGateDisable6] & (1u << phPipe)) != 0u &&
			       hw.seg1Regs[rdna4fams2rt::kSeg1DppClk0DtoParam + phPipe] == rdna4fams2rt::kDppClkDtoUnit &&
			       (hw.seg1Regs[rdna4fams2rt::kSeg1DppClkCtrl] & (1u << (3u * phPipe))) != 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2DppTop0Control + phPipe * rdna4fams2rt::kSeg2DppStride] &
			        rdna4fams2rt::kDppClockEnableBit) != 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2HubpReq0FlipCtrl2 + ph] & rdna4fams2rt::kHubpFlipCtrl2GslBit) == 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2Hubp0VmpgConfig + mh] & rdna4fams2rt::kHubpForceOneRowBit) != 0u &&
			       (hw.regs[rdna4cursor::hubp_reg(tc.mainPipe, rdna4cursor::kSeg2HubpCursorControl)] &
			        rdna4fams2rt::kCursorReqModeBit) != 0u,
			       "phantom DPPCLK/FLIP_CONTROL2 and main VMPG/CURSOR_REQ_MODE SubVP flags are programmed");
			expect((hw.regs[rdna4fams2rt::kSeg2Hubp0ClkCntl + ph] & rdna4fams2rt::kHubpClkEnableBit) != 0u &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrLo + ph] == hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrLo + mh] &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrHi + ph] == hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrHi + mh] &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0Vmid + ph] == hw.regs[rdna4fams2rt::kSeg2HubpReq0Vmid + mh] &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfPitch + ph] == hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfPitch + mh] &&
			       hw.regs[rdna4fams2rt::kSeg2Hubp0SurfConfig + ph] == hw.regs[rdna4fams2rt::kSeg2Hubp0SurfConfig + mh] &&
			       hw.regs[rdna4fams2rt::kSeg2Hubp0TilingConfig + ph] == hw.regs[rdna4fams2rt::kSeg2Hubp0TilingConfig + mh] &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfCtrl + ph] == hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfCtrl + mh] &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0FlipCtrl + ph] == 0u &&
			       hw.regs[rdna4fams2rt::kSeg2Hubp0DebugDb + ph] == rdna4fams2rt::kHubpDebugDbMissionMode &&
			       hw.regs[rdna4fams2rt::kSeg2Hubp0ReqSizeCfgC + ph] == 0u &&
			       ((hw.regs[rdna4fams2rt::kSeg2Hubp0PriVpDim + ph] >> 16) & 0xffffu) == pv.active &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0Blank0 + ph] ==
			           ((phRegs.refcycHBlankEnd & 0x1fffu) | ((phRegs.dlgVBlankEnd & 0x7fffu) << 16)) &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0Blank1 + ph] == (phRegs.minDstYNextStart & 0x3ffffu) &&
			       hw.regs[rdna4modeset::kSeg2HubpReq0DstDim + ph] == (phRegs.refcycPerHTotal & 0x1fffffu) &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0Prefetch + ph] ==
			           ((phRegs.vratioPrefetch & 0x3fffffu) | ((phRegs.dstYPrefetch & 0xffu) << 24)) &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0GlobalTtu + ph] ==
			           ((phRegs.minTtuVblank & 0x00ffffffu) | ((phRegs.qosLevelFlip & 0xfu) << 28)) &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0DrqLimit + ph] == (phRegs.dstYDeltaDrqLimit & 0x7fffu) &&
			       hw.regs[rdna4fams2rt::kSeg2HubpRet0Control + ph] ==
			           ((hw.regs[rdna4fams2rt::kSeg2HubpRet0Control + mh] & ~rdna4fams2rt::kHubpRetPlane1BaseMask) |
			            ((phRegs.plane1BaseAddress << 4) & rdna4fams2rt::kHubpRetPlane1BaseMask)),
			       "phantom HUBP mirrors surface/VMID and programs DML2.1 phantom RQ/DLG/TTU-global and DEBUG_DB");
			expect((hw.regs[DCN41_HUBP_DCHUBP_CNTL(phPipe)] &
			        DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK) != 0u &&
			       (hw.regs[DCN41_HUBP_DCHUBP_CNTL(phPipe)] &
			        (rdna4fams2rt::kHubpTtuDisableMask | rdna4fams2rt::kHubpUnboundedReqMask)) == 0u &&
			       (hw.regs[DCN41_HUBP_DCHUBP_CNTL(phPipe)] & rdna4fams2rt::kHubpNoOutstandingReqMask) != 0u &&
			       ((hw.regs[DCN41_HUBP_DCHUBP_CNTL(phPipe)] &
			         DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL_MASK) >>
			        DCN41_HUBP_DCHUBP_CNTL__HUBP_VTG_SEL__SHIFT) == phPipe,
			       "phantom HUBP binds to its phantom VTG while blanked with TTU/UNBOUNDED cleared");
			expect((hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(phPipe)] &
			        DCN41_HUBP_DCHUBP_MALL_CONFIG__USE_MALL_SEL_MASK) ==
			           (1u << DCN41_HUBP_DCHUBP_MALL_CONFIG__USE_MALL_SEL__SHIFT) &&
			       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(phPipe)] &
			        rdna4cursor::kMallUseForCursorBit) == 0u &&
			       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(tc.mainPipe)] &
			        DCN41_HUBP_DCHUBP_MALL_CONFIG__USE_MALL_SEL_MASK) == 0u &&
			       (hw.regs[DCN41_DCHUBBUB_ARB_MALL_CNTL] &
			        DCN41_DCHUBBUB_ARB_MALL_CNTL__GLOBAL_USE_MALL_FOR_SS_MASK) == 0u,
			       "MALL_CONFIG sets USE_MALL_SEL=1 on phantom, 0 on main (CAB off), USE_MALL_FOR_CURSOR=0");
			expect(hw.regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP0(tc.mainPipe)] == MockRuntime::kHwDefaultSubVp0 &&
			       hw.regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP1(tc.mainPipe)] == MockRuntime::kHwDefaultSubVp1 &&
			       hw.regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP2(tc.mainPipe)] == MockRuntime::kHwDefaultSubVp2 &&
			       hw.regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP0(phPipe)] == MockRuntime::kHwDefaultSubVp0 &&
			       hw.regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP1(phPipe)] == MockRuntime::kHwDefaultSubVp1 &&
			       hw.regs[DCN41_HUBP_DCHUBP_MALL_SUB_VP2(phPipe)] == MockRuntime::kHwDefaultSubVp2,
			       "DMUB-owned HUBP*_DCHUBP_MALL_SUB_VP0..2 remain untouched at hardware defaults");
		}
		expect(hw.dmubFams2Noted, "DMUB suspend guard records live FAMS2 state");

		const auto proof = state.build_proof(true, hw.dalActive, hw.dalFaulted, hw.dalFams2Ver, 7u, false);
		expect(rdna4pwr::fams2_proof_valid(proof) &&
		       rdna4pwr::uclk_unpin_safe_for_mode(false, false, true, 100u, 108u, proof),
		       "generation-bound Fams2ModeProof permits DSC UCLK unpin");
		const auto staleProof = state.build_proof(true, hw.dalActive, hw.dalFaulted, hw.dalFams2Ver, 8u, false);
		expect(!rdna4pwr::uclk_unpin_safe_for_mode(false, false, true, 100u, 108u, staleProof),
		       "stale mode generation invalidates Fams2ModeProof");

		// Underflow circuit breaker: pin UCLK -> INBOX0 lock -> DMUB disable -> INBOX0 unlock -> clear phantom/MALL -> DALSMC disarm -> latch sticky.
		hw.events.clear();
		hw.dmubCmds.clear();
		hw.inbox0Writes.clear();
		const auto dr = rdna4fams2rt::disarm(state, hw.ops(), rdna4fams2rt::DisarmReason::Underflow, /*smuAwake=*/true);
		expect(dr.uclkPinAttempted && dr.uclkPinned && dr.dmubDisabled &&
		       (!expectSubvp || dr.pipesCleared) && dr.dalsmcDisarmed &&
		       hw.dalsmcDisarmCalls == 1u && hw.lastDalsmcDisarmHadCab == expectSubvp,
		       "underflow disarm reports exact DisarmResult status including DALSMC disarm");
		expect(hw.uclkPinned && hw.pinCalls == 1u && hw.dmubCmds.size() == 1u &&
		       hw.events.size() >= 5u && hw.events[0] == "pin_uclk_top" &&
		       hw.events[1] == "inbox0_lock" && hw.events[2] == "dmub_submit" &&
		       hw.events[3] == "inbox0_unlock" &&
		       (!expectSubvp || hw.events[4] == "mall_write") &&
		       hw.events.back() == "dalsmc_disarm" &&
		       hw.inbox0Writes.size() == 2u &&
		       hw.inbox0Writes[0] == rdna4fams2::encode_inbox0_hw_lock(true) &&
		       hw.inbox0Writes[1] == rdna4fams2::encode_inbox0_hw_lock(false),
		       "underflow disarm runs pin_uclk_top -> inbox0_lock -> DMUB disable -> inbox0_unlock -> MALL/SubVP clear -> dalsmc_disarm in strict order");
		const dcn41_dmub_cmd expectedDisable = rdna4fams2::build_disable_config();
		expect(rdna4fams2rt::verify_fams21_ring_commands(hw.dmubCmds.data(), 1u) &&
		       std::memcmp(&hw.dmubCmds[0], &expectedDisable, sizeof(expectedDisable)) == 0,
		       "underflow disarm emits byte-exact FAMS2 disable (sub-type 4, enable=0)");
		expect(!state.fams2Armed && !state.subvpArmed && !state.dalsmcArmed && !state.uclkUnpinAllowed &&
		       state.underflowLatched && !hw.dmubFams2Noted &&
		       !hw.flipRouteActive && hw.flipRouteMainPipe == rdna4fams2rt::kNoPipe &&
		       hw.flipRoutePhantomPipe == rdna4fams2rt::kNoPipe,
		       "underflow disarm clears armed/DALSMC flags, flip route, and latches underflowLatched");
		if (expectSubvp) {
			const uint32_t phPipe = tc.expectedPhantom;
			const uint32_t mh = tc.mainPipe * rdna4det::kSeg2HubpStride;
			const uint32_t ph = phPipe * rdna4det::kSeg2HubpStride;
			const uint32_t phOb = phPipe * rdna4modeset::kSeg2OtgStride;
			const uint32_t phOdm = phPipe * rdna4modeset::kSeg2OdmStride;
			const uint32_t phDpg = phPipe * rdna4fams2rt::kSeg2DpgStride;
			const uint32_t phMpcc = phPipe * rdna4fams2rt::kSeg3MpccStride;
			expect((hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(tc.mainPipe)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u &&
			       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(phPipe)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrLo + ph] == 0u &&
			       hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrHi + ph] == 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2Hubp0ClkCntl + ph] & rdna4fams2rt::kHubpClkEnableBit) == 0u &&
			       (hw.regs[rdna4modeset::kSeg2Vtg0Control + phPipe] & (1u << 31)) == 0u &&
			       hw.regs[rdna4fams2rt::kSeg2Dpg0Control + phDpg] == 0u &&
			       hw.seg3Regs[rdna4fams2rt::kSeg3Mpcc0TopSel + phMpcc] == rdna4fams2rt::kMpccSelDisconnected &&
			       hw.seg3Regs[rdna4fams2rt::kSeg3Mpcc0OppId + phMpcc] == rdna4fams2rt::kMpccSelDisconnected &&
			       (hw.seg3Regs[rdna4fams2rt::kSeg3Mpcc0Control + phMpcc] & rdna4fams2rt::kMpccModeMask) == 0u &&
			       (hw.seg3Regs[rdna4fams2rt::kSeg3MpcOut0Mux + phPipe * rdna4fams2rt::kSeg3MpcOutStride] & 0xfu) ==
			           rdna4fams2rt::kMpccSelDisconnected &&
			       hw.regs[rdna4modeset::kSeg2OptcDataSrcSel + phOdm] == rdna4fams2rt::kOptcDataSrcDisabled &&
			       (hw.regs[rdna4fams2rt::kSeg2OppPipe0Control + phPipe * rdna4fams2rt::kSeg2OppPipeStride] &
			        rdna4fams2rt::kOppPipeClockEnableBit) == 0u &&
			       (hw.regs[rdna4modeset::kSeg2Otg0ClkCtrl + phOb] & 3u) == 0u &&
			       (hw.regs[rdna4modeset::kSeg2OptcInClkCtrl + phOdm] & 3u) == 0u &&
			       (hw.seg1Regs[rdna4modeset::kSeg1Otg0PixRateCntl + phPipe * 4u] &
			        rdna4fams2rt::kOtgPixRateDpDtoBits) == 0u &&
			       (hw.seg1Regs[rdna4fams2rt::kSeg1DtbclkPCntl] & (1u << (3u * phPipe + 2u))) == 0u &&
			       (hw.seg1Regs[rdna4fams2rt::kSeg1DccgGateDisable5] & (1u << phPipe)) != 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2DccgGateDisable3] &
			        rdna4fams2rt::dccg_gate_disable3_mask(phPipe)) == 0u &&
			       hw.seg1Regs[rdna4modeset::kSeg1DpDto0Phase + phPipe * 4u] == 0u &&
			       hw.seg1Regs[rdna4modeset::kSeg1DpDto0Modulo + phPipe * 4u] == 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2DppTop0Control + phPipe * rdna4fams2rt::kSeg2DppStride] &
			        rdna4fams2rt::kDppClockEnableBit) == 0u &&
			       (hw.seg1Regs[rdna4fams2rt::kSeg1DppClkCtrl] & (1u << (3u * phPipe))) == 0u &&
			       hw.seg1Regs[rdna4fams2rt::kSeg1DppClk0DtoParam + phPipe] == 0u &&
			       (hw.seg1Regs[rdna4fams2rt::kSeg1DccgGateDisable6] & (1u << phPipe)) != 0u &&
			       (hw.regs[rdna4fams2rt::kSeg2Hubp0VmpgConfig + mh] & rdna4fams2rt::kHubpForceOneRowBit) == 0u &&
			       !hw.allowlistViolation && !hw.touchedOdmMemPwrCtrl2 && !hw.touchedSubVpRegs,
			       "underflow disarm tears down phantom DTO/DTBCLK_P/ODM/OPP/DPG/MPCC/VTG/DPP/HUBP/VMPG and MALL state without touching SUB_VP0..2");
		}

		const auto rearm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(tc.mode, tc.mainPipe, 8u), plan);
		expect(rearm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed && !state.fams2Armed && !state.subvpArmed,
		       "latched underflow blocks FAMS2/SubVP re-arming");
		const auto afterProof = state.build_proof(true, hw.dalActive, hw.dalFaulted, hw.dalFams2Ver, 8u, false);
		expect(!rdna4pwr::uclk_unpin_safe_for_mode(false, true, false, 300u, 500u, afterProof),
		       "latched underflow keeps UCLK pinned");
	}
}

void test_kill_switches_and_disp2_invariants() {
	const auto mode = mode_uhd_high_refresh_dsc();

	// garnet-fams2=0 kill-switch blocks FAMS2 and SubVP; DSC UCLK stays pinned.
	{
		MockRuntime hw;
		auto req = make_req(amdgpu::AsicId::Navi44, 8u, mode);
		req.fams2Allowed = false;
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(req, &rdna4dml::solve, plan) && plan.valid,
		       "garnet-fams2=0 still solves DML2.1 for CRB/watermarks");
		auto ctx = make_ctx(mode, 0u, 2u);
		ctx.fams2Allowed = false;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only && hw.dmubBatches == 0u &&
		       !state.fams2Armed && !state.subvpArmed,
		       "garnet-fams2=0 applies CRB/WM/TTU only without DMUB or SubVP programming");
		const auto proof = state.build_proof(false, true, false, rdna4pwr::kFams21Version, 2u, false);
		expect(!rdna4pwr::uclk_unpin_safe_for_mode(false, true, true, 100u, 108u, proof),
		       "garnet-fams2=0 keeps short-VBLANK DSC UCLK pinned");
	}

	// Default mallAllowed=false (without garnet-subvp=1) refuses SubVP and writes zero phantom registers.
	{
		MockRuntime hw;
		rdna4fams2rt::SolveRequest defaultReq {};
		defaultReq.asic = amdgpu::AsicId::Navi44;
		defaultReq.boardValid = true;
		defaultReq.board = make_board(8u);
		defaultReq.clocksValid = true;
		defaultReq.clocks = make_clocks(8u);
		defaultReq.powerSource = rdna4dml::PowerSource::AC;
		defaultReq.mode = mode;
		defaultReq.dalActive = true;
		defaultReq.dalFams2Ver = rdna4pwr::kFams21Version;
		expect(!defaultReq.mallAllowed, "SolveRequest defaults mallAllowed to false");
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(defaultReq, &rdna4dml::solve, plan) && plan.valid &&
		       !plan.input.enableSubVp,
		       "default mallAllowed=false solves DML2.1 with SubVP disabled");
		rdna4fams2rt::ArmContext defaultCtx {};
		defaultCtx.ownerId = 0x1001ull;
		defaultCtx.modeGeneration = 3u;
		defaultCtx.mainPipe = 0u;
		defaultCtx.mode = mode;
		expect(!defaultCtx.mallAllowed, "ArmContext defaults mallAllowed to false");
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), defaultCtx, plan);
		bool touchedPhantom = !hw.seg1WriteLog.empty();
		for (uint32_t off : hw.writeLog) {
			if (off == rdna4fams2rt::kSeg2DccgGateDisable3 ||
			    off == DCN41_HUBP_DCHUBP_CNTL(1u) ||
			    off == DCN41_HUBP_DCHUBP_MALL_CONFIG(1u) ||
			    off == rdna4modeset::kSeg2Vtg0Control + 1u ||
			    off == rdna4modeset::kSeg2Otg0Control + rdna4modeset::kSeg2OtgStride) {
				touchedPhantom = true;
			}
		}
		expect(!state.subvpArmed && arm.phantomPipe == rdna4fams2rt::kNoPipe && !touchedPhantom &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(0u)] & rdna4cursor::kMallUseForCursorBit) == 0u,
		       "default mallAllowed=false writes zero phantom registers and leaves USE_MALL_FOR_CURSOR=0");
	}

	// disarm_subvp_pipes polls OTG_CLOCK_CONTROL.OTG_BUSY to 0 when shutting down an active phantom OTG.
	{
		MockRuntime hw(0u);
		hw.otgBusyDelayPolls = 2u;
		const uint32_t phOb = 1u * rdna4modeset::kSeg2OtgStride;
		hw.regs[rdna4modeset::kSeg2Otg0Control + phOb] = rdna4det::kOtgActiveMask;
		hw.regs[rdna4modeset::kSeg2Otg0ClkCtrl + phOb] = 3u | (1u << 8) | rdna4fams2rt::kOtgBusyMask;
		rdna4fams2rt::disarm_subvp_pipes(hw.ops().hw, 0u, 1u, /*hadSubvp=*/true);
		expect(hw.otgBusyPending[1u] == 0u && hw.otgBusyPollCount[1u] >= 2u &&
		       (hw.regs[rdna4modeset::kSeg2Otg0ClkCtrl + phOb] & rdna4fams2rt::kOtgBusyMask) == 0u,
		       "disarm_subvp_pipes polls OTG_CLOCK_CONTROL.OTG_BUSY to 0 after OTG_MASTER_EN=0");
	}

	// garnet-disp2 active preserves DET0=0x303, DET1/2=3 with no register writes.
	{
		MockRuntime hw;
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan),
		       "prepare plan for disp2 refusal check");
		auto ctx = make_ctx(mode, 0u, 4u);
		ctx.disp2Active = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
		       hw.writeLog.empty() && hw.dmubBatches == 0u &&
		       hw.regs[rdna4det::kSeg2Det0Ctrl + 0u] == 0x303u &&
		       (hw.regs[rdna4det::kSeg2Det0Ctrl + 1u] & rdna4det::kDetSizeMask) == 3u &&
		       (hw.regs[rdna4det::kSeg2Det0Ctrl + 2u] & rdna4det::kDetSizeMask) == 3u,
		       "garnet-disp2 active preserves DET0=0x303 and DET1/2=3 untouched");
	}
}

void test_occupied_pipes() {
	const auto mode = mode_uhd_high_refresh_dsc();
	rdna4fams2rt::SolvePlan plan {};
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan),
	       "prepare plan for pipe occupancy checks");

	// Software-occupied pipe 1 causes phantom selection to skip pipe 1 and pick pipe 2.
	{
		MockRuntime hw(0u);
		auto ctx = make_ctx(mode, 0u, 10u);
		ctx.softwareOccupiedPipeMask = (1u << 1u);
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && arm.phantomPipe == 2u &&
		       !hw.allowlistViolation && !hw.touchedOdmMemPwrCtrl2,
		       "occupied pipe 1 is skipped in favor of idle phantom pipe 2");
	}

	// Main pipe 1 with pipe 2 software-occupied picks phantom pipe 3.
	{
		MockRuntime hw(1u);
		auto ctx = make_ctx(mode, 1u, 10u);
		ctx.softwareOccupiedPipeMask = (1u << 2u);
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && arm.phantomPipe == 3u,
		       "main pipe 1 with occupied pipe 2 picks idle phantom pipe 3");
	}

	// All non-main pipes occupied refuses SubVP with no phantom or DMUB writes.
	{
		MockRuntime hw(0u);
		auto ctx = make_ctx(mode, 0u, 11u);
		ctx.softwareOccupiedPipeMask = (1u << 1u) | (1u << 2u) | (1u << 3u);
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only && !state.subvpArmed &&
		       arm.phantomPipe == rdna4fams2rt::kNoPipe && hw.dmubBatches == 0u,
		       "all non-main pipes occupied refuses SubVP without DMUB submission");
	}

	// Lit secondary hardware OTG fails closed without touching CRB/DET/SubVP.
	{
		MockRuntime hw(0u);
		hw.regs[rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride] = rdna4det::kOtgActiveMask;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 12u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
		       hw.writeLog.empty() && hw.dmubBatches == 0u,
		       "lit secondary hardware OTG fails closed with no CRB/DET/SubVP writes");
	}

	// Power-gated DOMAIN1_PG_STATUS=0x80000000 (bits [31:30]=2) skips pipe 1 WITHOUT reading HUBP1
	// and selects powered idle pipe 2 (0x10000000).
	{
		MockRuntime hw(0u);
		hw.regs[rdna4fams2rt::kSeg2Domain0PgStatus + 1u * rdna4fams2rt::kSeg2DomainPgStride] = 0x80000000u;
		hw.regs[rdna4fams2rt::kSeg2Domain0PgStatus + 2u * rdna4fams2rt::kSeg2DomainPgStride] = 0x10000000u;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 13u), plan);
		bool readGatedHubp1 = false;
		for (const auto &a : hw.accessLog) {
			if (!a.isWrite && (a.off == DCN41_HUBP_DCHUBP_CNTL(1u) ||
			                   a.off == rdna4fams2rt::kSeg2Hubp0ClkCntl + 1u * rdna4det::kSeg2HubpStride)) {
				readGatedHubp1 = true;
			}
		}
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && arm.phantomPipe == 2u &&
		       !readGatedHubp1 && !hw.allowlistViolation && !hw.touchedOdmMemPwrCtrl2,
		       "power-gated DOMAIN1_PG_STATUS=0x80000000 skips pipe 1 without reading HUBP1 and selects pipe 2");
	}
	// Non-zero low bits (0x00000002 with [31:30]=0) must NOT falsely treat powered pipe 1 as gated.
	{
		MockRuntime hw(0u);
		hw.regs[rdna4fams2rt::kSeg2Domain0PgStatus + 1u * rdna4fams2rt::kSeg2DomainPgStride] = 0x10000002u;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 131u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && arm.phantomPipe == 1u,
		       "DOMAIN1_PG_STATUS bits [31:30]==0 (0x10000002) is accepted as powered on");
	}

	// Active unblanked secondary HUBP1 (clock enabled, BLANK_EN=0, IN_BLANK=0) skips pipe 1.
	{
		MockRuntime hw(0u);
		hw.regs[rdna4fams2rt::kSeg2Hubp0ClkCntl + 1u * rdna4det::kSeg2HubpStride] = rdna4fams2rt::kHubpClkEnableBit;
		hw.regs[DCN41_HUBP_DCHUBP_CNTL(1u)] = 0x000f0012u;
		hw.regs[DCN41_HUBP_DCHUBP_CNTL(2u)] |=
		    rdna4fams2rt::kHubpTtuDisableMask | rdna4fams2rt::kHubpUnboundedReqMask;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 14u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && arm.phantomPipe == 2u &&
		       (hw.regs[DCN41_HUBP_DCHUBP_CNTL(2u)] &
		        (rdna4fams2rt::kHubpTtuDisableMask | rdna4fams2rt::kHubpUnboundedReqMask)) == 0u,
		       "active secondary HUBP1 is skipped and selected phantom pipe clears TTU_DISABLE/UNBOUNDED_REQ");
	}

	// Missing seg1 or seg3 callbacks refuse SubVP admission and degrade cleanly to A3-only.
	{
		MockRuntime hw(0u);
		auto ops = hw.ops();
		ops.hw.rdSeg1 = nullptr;
		ops.hw.wrSeg1 = nullptr;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, ops, make_ctx(mode, 0u, 15u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only && !state.subvpArmed &&
		       arm.phantomPipe == rdna4fams2rt::kNoPipe && hw.dmubBatches == 0u,
		       "missing seg1 callbacks refuse SubVP cleanly without DMUB submission");
	}
	{
		MockRuntime hw(0u);
		auto ops = hw.ops();
		ops.hw.rdSeg3 = nullptr;
		ops.hw.wrSeg3 = nullptr;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, ops, make_ctx(mode, 0u, 16u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only && !state.subvpArmed &&
		       arm.phantomPipe == rdna4fams2rt::kNoPipe && hw.dmubBatches == 0u,
		       "missing seg3 MPC callbacks refuse SubVP cleanly without DMUB submission");
	}
}

void test_sleep_dpms_and_faulted_dmub_disarm() {
	const auto mode = mode_uhd_high_refresh_dsc();
	rdna4fams2rt::SolvePlan plan {};
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan),
	       "prepare plan for sleep/DPMS disarm tests");

	MockRuntime hw(0u);
	rdna4fams2rt::RuntimeState state {};
	expect(rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 20u), plan).outcome ==
	       rdna4fams2rt::ArmOutcome::kSubvpArmed, "arm SubVP before faulted DMUB disarm");

	hw.dalFaulted = true;
	hw.events.clear();
	hw.dmubCmds.clear();
	rdna4fams2rt::disarm(state, hw.ops(), rdna4fams2rt::DisarmReason::SleepOrShutdown, /*smuAwake=*/true);
	expect(hw.pinCalls == 1u && hw.dmubCmds.empty() && !state.fams2Armed && !state.subvpArmed &&
	       !state.underflowLatched &&
	       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(1u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u,
	       "sleep disarm with faulted DMUB skips CW4 submit, pins UCLK, and clears phantom/MALL");

	hw.reset_single_pipe(0u);
	hw.dalFaulted = false;
	hw.dalActive = true;
	state = {};
	expect(rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 21u), plan).outcome ==
	       rdna4fams2rt::ArmOutcome::kSubvpArmed, "arm SubVP before suspended DMUB disarm");
	hw.dalActive = false;
	hw.dmubCmds.clear();
	rdna4fams2rt::disarm(state, hw.ops(), rdna4fams2rt::DisarmReason::DpmsOff, /*smuAwake=*/false);
	expect(hw.pinCalls == 0u && hw.dmubCmds.empty() && !state.fams2Armed && !state.subvpArmed &&
	       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(1u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u,
	       "DPMS-off disarm with suspended DMUB clears phantom/MALL without DMUB or SMU traffic");
}

void test_cursor_mall_eligibility() {
	// 32x32 cursor fits 16 KiB cursor SRAM: SubVP allowed with USE_MALL_FOR_CURSOR=0.
	{
		MockRuntime hw(0u);
		auto mode = mode_uhd_high_refresh_dsc();
		mode.cursorEnabled = true;
		mode.cursorWidth = 32u;
		mode.cursorHeight = 32u;
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan),
		       "32x32 SRAM-fitting cursor solves cleanly");
		expect(plan.cursorMallBytes == 0u && plan.cursorSubvpEligible,
		       "32x32 cursor needs 0 MALL bytes and stays SubVP-eligible");
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 30u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && !state.cursorMallActive &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(0u)] & rdna4cursor::kMallUseForCursorBit) == 0u,
		       "32x32 cursor arms SubVP with USE_MALL_FOR_CURSOR=0");
	}

	// 64x64 HiDPI cursor fits 16 KiB cursor SRAM at 64-px pitch: SubVP admitted with USE_MALL_FOR_CURSOR=0.
	{
		MockRuntime hw(0u);
		auto mode = mode_uhd_high_refresh_dsc();
		mode.cursorEnabled = true;
		mode.cursorWidth = 64u;
		mode.cursorHeight = 64u;
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan),
		       "64x64 HiDPI cursor solves with SubVP enabled");
		expect(plan.cursorMallBytes == 0u && plan.cursorSubvpEligible && plan.input.enableSubVp,
		       "64x64 cursor fits 16 KiB SRAM and enables SubVP");
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 31u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && state.subvpArmed &&
		       !state.cursorMallActive &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(0u)] & rdna4cursor::kMallUseForCursorBit) == 0u,
		       "64x64 HiDPI cursor arms SubVP with USE_MALL_FOR_CURSOR=0");
	}

	// 128x64 and 128x128 cursors overflow 16 KiB cursor SRAM: SubVP refused cleanly.
	const uint32_t overflowHeights[] = { 64u, 128u };
	for (uint32_t h : overflowHeights) {
		MockRuntime hw(0u);
		auto mode = mode_uhd_high_refresh_dsc();
		mode.cursorEnabled = true;
		mode.cursorWidth = 128u;
		mode.cursorHeight = h;
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan),
		       "oversized 128-wide cursor solves without SubVP");
		expect(plan.cursorMallBytes == 131072u && !plan.cursorSubvpEligible && !plan.input.enableSubVp,
		       "oversized 128-wide cursor fails mall_cursor_subvp_eligible and disables SubVP");
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 32u + h), plan);
		expect(!state.subvpArmed && arm.phantomPipe == rdna4fams2rt::kNoPipe &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(0u)] & rdna4cursor::kMallUseForCursorBit) == 0u,
		       "oversized 128-wide cursor refuses SubVP and keeps USE_MALL_FOR_CURSOR=0");
	}
}

void test_mall_budget_profiles_and_rollback() {
	const auto mode = mode_uhd_high_refresh_dsc();

	// 32 MiB (Navi 44, <=16 ch) vs 64 MiB (Navi 48, <=32 ch) MALL budgets.
	rdna4fams2rt::SolvePlan plan32 {}, plan64 {};
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan32) &&
	       plan32.mallBudgetBytes == 32ull * 1024ull * 1024ull,
	       "Navi 44 8-channel profile computes 32 MiB MALL budget");
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi48, 16u, mode), &rdna4dml::solve, plan64) &&
	       plan64.mallBudgetBytes == 64ull * 1024ull * 1024ull,
	       "Navi 48 16-channel profile computes 64 MiB MALL budget");

	// 40 MiB SubVP demand exceeds 32 MiB profile but fits 64 MiB profile.
	auto over32 = plan32;
	over32.solved.streams[0].svpMallBytes = 40u * 1024u * 1024u;
	{
		MockRuntime hw(0u);
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 40u), over32);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only && !state.subvpArmed,
		       "40 MiB SubVP demand exceeds 32 MiB MALL budget and refuses SubVP");
	}
	auto fits64 = plan64;
	fits64.solved.streams[0].svpMallBytes = 40u * 1024u * 1024u;
	{
		MockRuntime hw(0u);
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 41u), fits64);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && state.subvpArmed,
		       "40 MiB SubVP demand fits 64 MiB MALL budget and arms SubVP");
	}

	// Missing board or PMFW snapshot fails closed before solve.
	{
		auto badReq = make_req(amdgpu::AsicId::Navi44, 8u, mode);
		badReq.boardValid = false;
		rdna4fams2rt::SolvePlan badPlan {};
		expect(!rdna4fams2rt::prepare_and_solve(badReq, &rdna4dml::solve, badPlan) && !badPlan.valid,
		       "missing VFCT board fails closed");
		badReq.boardValid = true;
		badReq.clocksValid = false;
		expect(!rdna4fams2rt::prepare_and_solve(badReq, &rdna4dml::solve, badPlan) && !badPlan.valid,
		       "missing PMFW clock snapshot fails closed");
	}

	// Mode without DML2.1 UCLK P-state support applies A3 CRB/WM/TTU only and keeps UCLK pinned.
	{
		MockRuntime hw(0u);
		const auto noPstateMode = mode_short_vblank_dsc(2560u, 2640u, 1440u, 1498u, 949133u, 2560u, 4u, 192u);
		rdna4fams2rt::SolvePlan noPstatePlan {};
		expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, noPstateMode),
		                                       &rdna4dml::solve, noPstatePlan) &&
		       noPstatePlan.valid && !noPstatePlan.solved.uclkPstateSupported,
		       "high-refresh QHD DSC without P-state support solves for scanout with uclkPstateSupported=false");
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(noPstateMode, 0u, 43u), noPstatePlan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only && !state.fams2Armed && !state.subvpArmed &&
		       hw.dmubBatches == 0u,
		       "mode lacking DML2.1 UCLK P-state support stays A3-only with no FAMS2/SubVP arming");
		const auto proof = state.build_proof(true, true, false, rdna4pwr::kFams21Version, 43u, false);
		expect(!rdna4pwr::uclk_unpin_safe_for_mode(false, true, true, 100u, 108u, proof),
		       "mode lacking DML2.1 UCLK P-state support keeps UCLK pinned");
	}

	// 2-ODM (8-slice DSC) solve is refused cleanly for single-pipe runtime.
	{
		const auto twoOdmMode = mode_short_vblank_dsc(3840u, 4000u, 2160u, 2222u, 1422080u, 3840u, 8u, 128u);
		rdna4fams2rt::SolvePlan twoOdmPlan {};
		expect(!rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, twoOdmMode),
		                                        &rdna4dml::solve, twoOdmPlan) && !twoOdmPlan.valid,
		       "2-ODM/2-DPP solution fails closed cleanly for single-pipe runtime");
	}

	// Failed DMUB submission rolls back phantom/MALL registers.
	{
		MockRuntime hw(0u);
		hw.failDmubSubmit = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 42u), plan32);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       !state.fams2Armed && !state.subvpArmed && !state.mallTouched &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(0u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(1u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u,
		       "DMUB submit failure rolls back phantom and MALL registers");
	}
}

void test_surface_validation_scanout_and_pin_failure() {
	const auto mode = mode_uhd_high_refresh_dsc();
	rdna4fams2rt::SolvePlan plan {};
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan),
	       "prepare plan for surface validation and scanout guard tests");

	// Incompatible main HUBP surfaces (zero addr, TMZ, DCC, tiled SW_MODE, narrow pitch) fail closed.
	for (int defect = 0; defect < 5; ++defect) {
		MockRuntime hw(0u);
		if (defect == 0) {
			hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrLo] = 0u;
			hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrHi] = 0u;
		} else if (defect == 1) {
			hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfCtrl] =
			    DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_TMZ_MASK;
		} else if (defect == 2) {
			hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfCtrl] =
			    DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_DCC_EN_MASK;
		} else if (defect == 3) {
			hw.regs[rdna4fams2rt::kSeg2Hubp0TilingConfig] = 1u; // non-linear SW_MODE
		} else {
			hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfPitch] = 1919u; // narrower than 3840 active width
		}
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 50u + defect), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       !state.fams2Armed && !state.subvpArmed && hw.dmubBatches == 0u &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0PriAddrLo + rdna4det::kSeg2HubpStride] == 0u,
		       "invalid main HUBP surface fails closed without arming SubVP or DMUB");
	}

	// Active display pipe with a valid linear HUBP0 admits SubVP with offload_flip and flip route.
	{
		MockRuntime hw(0u);
		auto ctx = make_ctx(mode, 0u, 60u);
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed &&
		       state.subvpArmed && state.fams2Armed && hw.dmubBatches == 1u &&
		       (hw.dmubCmds[0].payload[12] & rdna4fams2::kFeatureEnableOffloadFlip) != 0u &&
		       hw.flipRouteActive && hw.flipRouteMainPipe == 0u && hw.flipRoutePhantomPipe == 1u,
		       "valid linear HUBP0 admits SubVP and publishes offload flip route");
	}

	// Phase 1 failure diagnostics classify missing board/clocks, bad SoC/stream, and multi-pipe solves.
	{
		rdna4fams2rt::SolvePlan badPlan {};
		rdna4fams2rt::Phase1Fail fail = rdna4fams2rt::Phase1Fail::kNone;
		auto badReq = make_req(amdgpu::AsicId::Navi44, 8u, mode);
		badReq.boardValid = false;
		expect(!rdna4fams2rt::prepare_and_solve(badReq, &rdna4dml::solve, badPlan, &fail) &&
		       fail == rdna4fams2rt::Phase1Fail::kNoBoard,
		       "Phase1Fail reports kNoBoard when VFCT board is absent");
		badReq.boardValid = true;
		badReq.clocksValid = false;
		expect(!rdna4fams2rt::prepare_and_solve(badReq, &rdna4dml::solve, badPlan, &fail) &&
		       fail == rdna4fams2rt::Phase1Fail::kNoClocks,
		       "Phase1Fail reports kNoClocks when PMFW snapshot is absent");
		badReq.clocksValid = true;
		badReq.asic = amdgpu::AsicId::Unknown;
		expect(!rdna4fams2rt::prepare_and_solve(badReq, &rdna4dml::solve, badPlan, &fail) &&
		       fail == rdna4fams2rt::Phase1Fail::kBadSoc,
		       "Phase1Fail reports kBadSoc on unknown ASIC");
		const auto twoOdmMode = mode_short_vblank_dsc(3840u, 4000u, 2160u, 2222u, 1422080u, 3840u, 8u, 128u);
		expect(!rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, twoOdmMode),
		                                        &rdna4dml::solve, badPlan, &fail) &&
		       fail == rdna4fams2rt::Phase1Fail::kMultiPipe,
		       "Phase1Fail reports kMultiPipe on 2-ODM solve");
	}

	// DisarmReason::Modeset disarms live SubVP and propagates failed UCLK pin status honestly.
	{
		MockRuntime hw(0u);
		rdna4fams2rt::RuntimeState state {};
		expect(rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 61u), plan).outcome ==
		       rdna4fams2rt::ArmOutcome::kSubvpArmed, "arm SubVP before modeset disarm");
		hw.failUclkPin = true;
		hw.dmubCmds.clear();
		const auto dr = rdna4fams2rt::disarm(state, hw.ops(), rdna4fams2rt::DisarmReason::Modeset, true);
		expect(dr.uclkPinAttempted && !dr.uclkPinned && dr.dmubDisabled && dr.pipesCleared &&
		       dr.dalsmcDisarmed && !state.fams2Armed && !state.subvpArmed &&
		       !state.dalsmcArmed && !state.underflowLatched,
		       "Modeset disarm propagates failed UCLK pin status while still disarming DMUB, phantom pipes, and DALSMC");
	}
}

void test_navi48_uhd_stage4() {
	struct Profile { uint32_t channels, mallMiB; };
	const Profile profiles[] = {{16u, 64u}, {12u, 32u}};
	for (const auto &profile : profiles) {
		for (const uint32_t refresh : {160u, 240u}) {
			const auto mode = mode_short_vblank_dsc(3840u, 4000u, 2160u, 2222u,
			                                        4000u * 2222u * refresh / 1000u, 3840u, 4u, 128u);
			rdna4fams2rt::SolvePlan plan {};
			const auto req = make_req(amdgpu::AsicId::Navi48, profile.channels, mode);
			rdna4fams2rt::Phase1Fail phase;
			const bool solved = rdna4fams2rt::prepare_and_solve(req, &rdna4dml::solve, plan, &phase);
			MockRuntime hw(1u);
			auto ctx = make_ctx(mode, 1u);
			ctx.subvpStage = rdna4pwr::SubvpStage::kFullUnpin;
			rdna4fams2rt::RuntimeState state {};
			const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
			if (refresh == 160u) {
				expect(solved && plan.valid && plan.input.soc.mallMiB == profile.mallMiB &&
				       plan.solved.uclkPstateSupported && plan.solved.streams[0].phantom,
				       "Navi 48 4K160 DSC solves with a SubVP phantom");
				expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && state.uclkUnpinAllowed &&
				       hw.dmubBatches == 1u && hw.dalsmcArmCalls == 1u && arm.cabWays > 0u &&
				       !hw.allowlistViolation, "Navi 48 4K160 DSC Stage 4 arms SubVP and permits UCLK unpin");
			} else {
				expect(!solved && !plan.valid && phase == rdna4fams2rt::Phase1Fail::kMultiPipe &&
				       arm.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback && !state.uclkUnpinAllowed &&
				       hw.dmubBatches == 0u && hw.dalsmcArmCalls == 0u,
				       "Navi 48 4K240 DSC solves for multiple pipes and Stage 4 keeps UCLK pinned");
			}
		}
	}
}

void test_staged_subvp_isolation_and_dalsmc_rollback() {
	const auto mode = mode_uhd_high_refresh_dsc();
	rdna4fams2rt::SolvePlan plan {};
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan) &&
	       plan.valid && plan.solved.streams[0].phantom,
	       "prepare SubVP plan for staged isolation checks");

	// Stage 0 (kOff): A3 only, zero phantom MMIO, zero DMUB, zero DALSMC, UCLK stays pinned.
	{
		MockRuntime hw(0u);
		auto ctx = make_ctx(mode, 0u, 70u);
		ctx.subvpStage = rdna4pwr::SubvpStage::kOff;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		const auto proof = state.build_proof(true, true, false, rdna4pwr::kFams21Version, 70u, false);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kA3Only && !state.subvpArmed &&
		       !state.fams2Armed && !state.dalsmcArmed && hw.seg1WriteLog.empty() &&
		       hw.seg3WriteLog.empty() && hw.dmubBatches == 0u && hw.dalsmcArmCalls == 0u &&
		       !rdna4pwr::uclk_unpin_safe_for_mode(false, true, true, 100u, 108u, proof),
		       "SubVP stage 0 (kOff) touches zero phantom/MPC/DMUB/DALSMC state and keeps UCLK pinned");
	}

	// Stage 1 (kPhantomMmioOnly): A3 + phantom MMIO only, zero DMUB, zero DALSMC, UCLK stays pinned.
	{
		MockRuntime hw(0u);
		auto ctx = make_ctx(mode, 0u, 71u);
		ctx.subvpStage = rdna4pwr::SubvpStage::kPhantomMmioOnly;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		const auto proof = state.build_proof(true, true, false, rdna4pwr::kFams21Version, 71u, false);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage1Mmio && state.subvpArmed &&
		       !state.fams2Armed && !state.dalsmcArmed && !state.uclkUnpinAllowed &&
		       !hw.seg1WriteLog.empty() && !hw.seg3WriteLog.empty() &&
		       hw.dmubBatches == 0u && hw.dalsmcArmCalls == 0u &&
		       !rdna4pwr::uclk_unpin_safe_for_mode(false, true, true, 100u, 108u, proof),
		       "SubVP stage 1 programs phantom MMIO + MPC only without DMUB/DALSMC and keeps UCLK pinned");
		const auto dr = rdna4fams2rt::disarm(state, hw.ops(), rdna4fams2rt::DisarmReason::Modeset, false);
		expect(dr.pipesCleared && !dr.dmubDisabled && !dr.dalsmcDisarmed && !state.subvpArmed,
		       "SubVP stage 1 disarm tears down phantom pipes without DMUB or DALSMC traffic");
	}

	// Stage 2 (kFams2Config): Stage 1 + DMUB FAMS2_CONFIG, zero DALSMC, UCLK stays pinned.
	{
		MockRuntime hw(0u);
		auto ctx = make_ctx(mode, 0u, 72u);
		ctx.subvpStage = rdna4pwr::SubvpStage::kFams2Config;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		const auto proof = state.build_proof(true, true, false, rdna4pwr::kFams21Version, 72u, false);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage2Dmub && state.subvpArmed &&
		       state.fams2Armed && !state.dalsmcArmed && !state.uclkUnpinAllowed &&
		       hw.dmubBatches == 1u && hw.dalsmcArmCalls == 0u &&
		       !rdna4pwr::uclk_unpin_safe_for_mode(false, true, true, 100u, 108u, proof),
		       "SubVP stage 2 submits DMUB FAMS2_CONFIG without DALSMC and keeps UCLK pinned");
	}

	// Stage 3 (kDalsmcCab): Stage 2 + DALSMC handshake, UCLK STILL stays pinned.
	{
		MockRuntime hw(0u);
		auto ctx = make_ctx(mode, 0u, 73u);
		ctx.subvpStage = rdna4pwr::SubvpStage::kDalsmcCab;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		const auto proof = state.build_proof(true, true, false, rdna4pwr::kFams21Version, 73u, false);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpStage3Dalsmc && state.subvpArmed &&
		       state.fams2Armed && state.dalsmcArmed && !state.uclkUnpinAllowed &&
		       hw.dmubBatches == 1u && hw.dalsmcArmCalls == 1u && arm.cabWays > 0u &&
		       !rdna4pwr::uclk_unpin_safe_for_mode(false, true, true, 100u, 108u, proof),
		       "SubVP stage 3 completes DALSMC CAB handshake while keeping UCLK pinned");
	}

	// Deferred kernel Phase 3 (armDalsmcSubvp == nullptr): fails closed until commit_dalsmc_arm runs.
	{
		MockRuntime hw(0u);
		auto ops = hw.ops();
		ops.armDalsmcSubvp = nullptr;
		auto ctx = make_ctx(mode, 0u, 74u);
		ctx.subvpStage = rdna4pwr::SubvpStage::kFullUnpin;
		rdna4fams2rt::RuntimeState state {};
		auto arm = rdna4fams2rt::arm_hardware(state, ops, ctx, plan);
		const auto preProof = state.build_proof(true, true, false, rdna4pwr::kFams21Version, 74u, false);
		expect(arm.dalsmcPending && arm.cabWays > 0u && !state.dalsmcArmed &&
		       !state.uclkUnpinAllowed && !rdna4pwr::fams2_proof_valid(preProof),
		       "deferred DALSMC arm keeps Fams2ModeProof invalid until commit_dalsmc_arm completes");
		rdna4fams2rt::commit_dalsmc_arm(state, arm, ctx.subvpStage, state.requiresSubvp);
		const auto postProof = state.build_proof(true, true, false, rdna4pwr::kFams21Version, 74u, false);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && !arm.dalsmcPending &&
		       state.dalsmcArmed && state.uclkUnpinAllowed && rdna4pwr::fams2_proof_valid(postProof),
		       "commit_dalsmc_arm unlocks SubVP Fams2ModeProof");
	}

	// Failed DALSMC arm rolls back DMUB FAMS2 and phantom pipes completely.
	{
		MockRuntime hw(0u);
		hw.failDalsmcArm = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 75u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       !state.fams2Armed && !state.subvpArmed && !state.dalsmcArmed && !state.uclkUnpinAllowed &&
		       hw.dmubBatches == 2u && !hw.flipRouteActive && !hw.dmubFams2Noted &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(1u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u,
		       "failed DALSMC arm disarms DMUB FAMS2 and tears down phantom pipes fail-closed");
	}
}

void test_arbiter_inbox0_lock_and_flip_route_guards() {
	const auto mode = mode_uhd_high_refresh_dsc();
	rdna4fams2rt::SolvePlan plan {};
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan) &&
	       plan.valid && plan.solved.streams[0].phantom,
	       "prepare SubVP plan for INBOX0 lock and arbiter guard checks");

	// Multi-poll SCRATCH17 ACK ordering: SCRATCH17=0 -> INBOX0_WPTR -> SCRATCH17!=0 around FAMS2_CONFIG.
	{
		MockRuntime hw(0u);
		hw.inbox0AckDelayPolls = 2u;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 80u), plan);
		size_t idxLockClr = SIZE_MAX, idxLockWr = SIZE_MAX, idxLockAck = SIZE_MAX;
		size_t idxUnlockClr = SIZE_MAX, idxUnlockWr = SIZE_MAX, idxUnlockAck = SIZE_MAX;
		for (size_t i = 0u; i < hw.accessLog.size(); ++i) {
			const auto &a = hw.accessLog[i];
			if (a.isWrite && a.off == rdna4fams2::kSeg2DmubScratch17 && a.val == 0u) {
				if (idxLockClr == SIZE_MAX) idxLockClr = i;
				else if (idxLockAck != SIZE_MAX && idxUnlockClr == SIZE_MAX) idxUnlockClr = i;
			}
			if (a.isWrite && a.off == rdna4fams2::kSeg2DmubInbox0Wptr) {
				if (a.val == rdna4fams2::encode_inbox0_hw_lock(true) && idxLockWr == SIZE_MAX) idxLockWr = i;
				if (a.val == rdna4fams2::encode_inbox0_hw_lock(false) && idxUnlockWr == SIZE_MAX) idxUnlockWr = i;
			}
			if (!a.isWrite && a.off == rdna4fams2::kSeg2DmubScratch17 && a.val != 0u) {
				if (idxLockWr != SIZE_MAX && idxLockAck == SIZE_MAX) idxLockAck = i;
				else if (idxUnlockWr != SIZE_MAX && idxUnlockAck == SIZE_MAX) idxUnlockAck = i;
			}
		}
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && !hw.allowlistViolation &&
		       idxLockClr < idxLockWr && idxLockWr < idxLockAck &&
		       idxLockAck < idxUnlockClr && idxUnlockClr < idxUnlockWr &&
		       idxUnlockWr < idxUnlockAck && idxUnlockAck != SIZE_MAX &&
		       hw.inbox0AckPollCount >= 4u,
		       "INBOX0 HW lock clears SCRATCH17, writes WPTR, and polls SCRATCH17!=0 on both acquire and release");
	}

	// INBOX0 lock timeout fails closed before DMUB submit, rolls back phantom/MALL, and publishes no flip route.
	{
		MockRuntime hw(0u);
		hw.stallInbox0Lock = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 81u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       hw.inbox0LockCalls == 1u && hw.inbox0UnlockCalls == 0u &&
		       hw.dmubBatches == 0u && !state.fams2Armed && !state.subvpArmed &&
		       !hw.flipRouteActive &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(1u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u,
		       "INBOX0 HW lock timeout aborts before FAMS2_CONFIG submit, rolls back phantom/MALL, and publishes no flip route");
	}

	// INBOX0 unlock timeout fails closed, rolls back phantom/MALL, and publishes no flip route.
	{
		MockRuntime hw(0u);
		hw.stallInbox0Unlock = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 82u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       hw.inbox0LockCalls == 1u && hw.inbox0UnlockCalls == 1u &&
		       hw.dmubBatches == 1u && !state.fams2Armed && !state.subvpArmed &&
		       !hw.flipRouteActive &&
		       (hw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(1u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u,
		       "INBOX0 HW unlock timeout fails closed, rolls back phantom/MALL, and leaves flip route inactive");
	}

	// Failed DMUB submit still releases INBOX0 HW lock and keeps flip route inactive.
	{
		MockRuntime hw(0u);
		hw.failDmubSubmit = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 83u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       hw.inbox0LockCalls == 1u && hw.inbox0UnlockCalls == 1u &&
		       !hw.flipRouteActive && !state.fams2Armed,
		       "failed DMUB FAMS2_CONFIG submit still releases INBOX0 HW lock and publishes no flip route");
	}

	// Disarm with INBOX0 lock timeout reports dmubDisabled=false without submitting, while still tearing down pipes/DALSMC.
	{
		MockRuntime hw(0u);
		rdna4fams2rt::RuntimeState state {};
		expect(rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 84u), plan).outcome ==
		       rdna4fams2rt::ArmOutcome::kSubvpArmed, "arm SubVP before disarm lock timeout check");
		hw.stallInbox0Lock = true;
		hw.dmubBatches = 0u;
		const auto dr = rdna4fams2rt::disarm(state, hw.ops(), rdna4fams2rt::DisarmReason::Modeset, false);
		expect(!dr.dmubDisabled && hw.dmubBatches == 0u && dr.pipesCleared && dr.dalsmcDisarmed &&
		       !state.fams2Armed && !state.subvpArmed && !hw.flipRouteActive,
		       "disarm with INBOX0 lock timeout fails closed on DMUB submit while still clearing pipes, flip route, and DALSMC");
	}

	// OTG_MASTER_UPDATE_LOCK status timeout unlocks OTG0 and fails closed without arming SubVP/FAMS2.
	{
		MockRuntime hw(0u);
		hw.stallOtgMasterLock = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 85u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       (hw.regs[rdna4modeset::kSeg2Otg0MasterLock] & 1u) == 0u &&
		       hw.dmubBatches == 0u && !state.fams2Armed && !state.subvpArmed,
		       "OTG_MASTER_UPDATE_LOCK status timeout unlocks OTG and fails closed without arming SubVP/FAMS2");
	}

	// OTG_DC_REG_UPDATE_PENDING stall after unlock fails closed without arming SubVP/FAMS2.
	{
		MockRuntime hw(0u);
		hw.stallOtgUpdatePending = true;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 86u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       (hw.regs[rdna4modeset::kSeg2Otg0MasterLock] & 1u) == 0u &&
		       hw.dmubBatches == 0u && !state.fams2Armed && !state.subvpArmed,
		       "OTG_DC_REG_UPDATE_PENDING stall fails closed before arming SubVP/FAMS2");
	}

	// OTG_STATUS.VACTIVE stall before VTG write unlocks OTG and fails closed without mutating VTG0.
	{
		MockRuntime hw(0u);
		hw.stallOtgVActive = true;
		const uint32_t vtgBefore = hw.regs[rdna4modeset::kSeg2Vtg0Control];
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 87u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       (hw.regs[rdna4modeset::kSeg2Otg0MasterLock] & 1u) == 0u &&
		       hw.regs[rdna4modeset::kSeg2Vtg0Control] == vtgBefore &&
		       hw.dmubBatches == 0u && !state.fams2Armed && !state.subvpArmed,
		       "OTG VACTIVE timeout unlocks OTG, leaves VTG unchanged, and fails closed");
	}
}

void test_vm_mirror_compbuf_rsv_and_subvp_status() {
	// (1) Conditional VM register mirroring: zero on main -> zero writes to phantom;
	//     non-zero on main -> exact mirror to phantom.
	const auto mode = mode_uhd_high_refresh_dsc();
	rdna4fams2rt::SolvePlan plan {};
	expect(rdna4fams2rt::prepare_and_solve(make_req(amdgpu::AsicId::Navi44, 8u, mode), &rdna4dml::solve, plan) &&
	       plan.valid && plan.solved.compbufReservedSpace64B > 0u,
	       "DML2.1 plan exports non-zero compbufReservedSpace64B");

	auto wroteSeg2 = [](const MockRuntime &hw, uint32_t off) {
		for (uint32_t w : hw.writeLog) {
			if (w == off) return true;
		}
		return false;
	};

	{
		MockRuntime hw(0u);
		rdna4fams2rt::RuntimeState state {};
		plan.solved.compbufReservedSpace64B = 320u;
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 91u), plan);
		const uint32_t ph = arm.phantomPipe * rdna4det::kSeg2HubpStride;
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed &&
		       (hw.regs[rdna4det::kSeg2CompbufRsvSpace] & rdna4det::kCompbufRsvSpaceMask) == 320u &&
		       !wroteSeg2(hw, rdna4fams2rt::kSeg2HubpReq0VmSysAperLow + ph) &&
		       !wroteSeg2(hw, rdna4fams2rt::kSeg2HubpReq0VmSysAperHigh + ph) &&
		       !wroteSeg2(hw, rdna4fams2rt::kSeg2HubpReq0VmL1TlbCntl + ph) &&
		       !hw.allowlistViolation,
		       "DML2.1 compbufReservedSpace64B programs hardware and skips zero main VM regs");
	}
	{
		MockRuntime hw(0u);
		hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperLow]  = 0x00800000u;
		hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperHigh] = 0x0083ffffu;
		hw.regs[rdna4fams2rt::kSeg2HubpReq0VmL1TlbCntl]   = 0x00000015u;
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 92u), plan);
		const uint32_t ph = arm.phantomPipe * rdna4det::kSeg2HubpStride;
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperLow + ph]  == 0x00800000u &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperHigh + ph] == 0x0083ffffu &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0VmL1TlbCntl + ph]   == 0x00000015u &&
		       !hw.allowlistViolation,
		       "non-zero main HUBP VM aperture/L1 TLB regs mirror cleanly onto phantom HUBP");
	}

	// (2) IORegistry Garnet,SubVP status contract strings.
	expect(std::strcmp(rdna4fams2rt::subvp_status_string(rdna4pwr::SubvpStage::kOff, rdna4fams2rt::ArmOutcome::kA3Only), "off") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_status_string(rdna4pwr::SubvpStage::kFullUnpin, rdna4fams2rt::ArmOutcome::kSubvpArmed), "active") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_status_string(rdna4pwr::SubvpStage::kPhantomMmioOnly, rdna4fams2rt::ArmOutcome::kSubvpStage1Mmio), "staged:1") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_status_string(rdna4pwr::SubvpStage::kFams2Config, rdna4fams2rt::ArmOutcome::kSubvpStage2Dmub), "staged:2") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_status_string(rdna4pwr::SubvpStage::kDalsmcCab, rdna4fams2rt::ArmOutcome::kSubvpStage3Dalsmc), "staged:3") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_status_string(rdna4pwr::SubvpStage::kFullUnpin, rdna4fams2rt::ArmOutcome::kA3Only), "not-needed") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_status_string(rdna4pwr::SubvpStage::kFullUnpin, rdna4fams2rt::ArmOutcome::kSubvpArmed, true), "fallback:underflow") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_disarm_status_string(rdna4pwr::SubvpStage::kFullUnpin, rdna4fams2rt::DisarmReason::CursorIneligible), "fallback:cursor") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_disarm_status_string(rdna4pwr::SubvpStage::kFullUnpin, rdna4fams2rt::DisarmReason::VrrActive), "fallback:vrr") == 0 &&
	       std::strcmp(rdna4fams2rt::subvp_disarm_status_string(rdna4pwr::SubvpStage::kOff, rdna4fams2rt::DisarmReason::Underflow), "off") == 0,
	       "subvp_status_string matches Garnet.app IORegistry contract");
	{
		// Verify DisarmReason::VrrActive pins UCLK and disarms active SubVP/FAMS2 cleanly.
		MockRuntime hw(0u);
		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), make_ctx(mode, 0u, 93u), plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed && state.fams2Armed,
		       "SubVP/FAMS2 arms cleanly before VRR mutual-exclusion disarm test");
		hw.uclkPinned = false;
		const uint32_t pinsBefore = hw.pinCalls;
		const auto dis = rdna4fams2rt::disarm(
		    state, hw.ops(), rdna4fams2rt::DisarmReason::VrrActive, true);
		expect(dis.uclkPinned && !state.fams2Armed && !state.subvpArmed && hw.uclkPinned &&
		       hw.pinCalls > pinsBefore && !hw.allowlistViolation,
		       "DisarmReason::VrrActive pins UCLK and cleanly disarms FAMS2/SubVP before VRR arm");
	}
	rdna4dml::Link rbrLink = rdna4dml::Link::HdmiTmds;
	expect(rdna4fams2rt::map_dp_link_rate(0x06u, rbrLink) && rbrLink == rdna4dml::Link::DpRbr,
	       "map_dp_link_rate maps DPCD 0x06 (RBR 1.62 Gbps) to Link::DpRbr");

	// Verify HUBP GPUVM aperture/L1-TLB/VMPG, DCN_VM_CONTEXT15 ordering, VM DLG regs, and DCN VM fault read/clear.
	{
		MockRuntime hw(0u);
		rdna4det::Hw detHw = hw.ops().hw;
		const uint32_t pipe = 2u;
		const uint32_t hb = pipe * rdna4det::kSeg2HubpStride;
		hw.regs[rdna4fams2rt::kSeg2Hubp0VmpgConfig + hb] = rdna4fams2rt::kHubpForceOneRowBit;
		hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperLow + hb] = 0x1111u;
		hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperHigh + hb] = 0x2222u;
		hw.regs[rdna4fams2rt::kSeg2HubpReq0VmL1TlbCntl + hb] = 0u;

		rdna4fams2rt::HubpVmRegsSnapshot saved {};
		const uint64_t sysLow  = 0x0000008000000000ULL;
		const uint64_t sysHigh = 0x00000083FFFFFFFFULL;
		expect(rdna4fams2rt::program_hubp_vm_aperture_and_tlb(detHw, pipe, sysLow, sysHigh, true, 6u, &saved) &&
		       saved.valid && !hw.allowlistViolation,
		       "program_hubp_vm_aperture_and_tlb passes DCN allowlist and snapshots prior regs");
		expect(hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperLow + hb] == static_cast<uint32_t>((sysLow >> 18) & 0x3fffffffu) &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0VmSysAperHigh + hb] == static_cast<uint32_t>((sysHigh >> 18) & 0x3fffffffu) &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0VmL1TlbCntl + hb] == rdna4fams2rt::kHubpVmL1TlbEnableVal &&
		       hw.regs[rdna4fams2rt::kSeg2Hubp0VmpgConfig + hb] == (rdna4fams2rt::kHubpForceOneRowBit | (6u << 2)),
		       "HUBP VM aperture (>>18), L1 TLB (0x19), and VMPG BIGK_FRAGMENT_SIZE=6 preserve FORCE_ONE_ROW");
		expect(rdna4fams2rt::restore_hubp_vm_regs(detHw, pipe, saved) &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0VmL1TlbCntl + hb] == 0u &&
		       hw.regs[rdna4fams2rt::kSeg2Hubp0VmpgConfig + hb] == rdna4fams2rt::kHubpForceOneRowBit,
		       "restore_hubp_vm_regs restores exact original HUBP VM registers");

		hw.writeLog.clear();
		const uint64_t rootPa = 0x0000000123456000ULL;
		const uint64_t endPfn = 0x0000000FFFFFFFFFULL;
		expect(rdna4fams2rt::program_dcn_vm_context15(detHw, rootPa, 0ull, endPfn, 3u, 0u, true) &&
		       !hw.allowlistViolation && !hw.writeLog.empty() &&
		       hw.writeLog.back() == rdna4fams2rt::kSeg2DcnVmCtx15BaseLo,
		       "program_dcn_vm_context15 writes BASE_LO last inside DCN allowlist");
		expect(hw.regs[rdna4fams2rt::kSeg2DcnVmCtx15Cntl] == (3u << 1) &&
		       hw.regs[rdna4fams2rt::kSeg2DcnVmCtx15BaseLo] == ((static_cast<uint32_t>(rootPa) & 0xfffff000u) | 1u) &&
		       hw.regs[rdna4fams2rt::kSeg2DcnVmCtx15BaseHi] == static_cast<uint32_t>(rootPa >> 32),
		       "DCN_VM_CONTEXT15 CNTL (depth=3, blockSize=0) and BASE_HI/LO encoded accurately");

		rdna4dml::PipeHubpRegs vmRegs {};
		vmRegs.valid = true;
		vmRegs.dpteGroupSize = 5u;
		vmRegs.refcycPerVmGroupVblank = 0x1234u;
		vmRegs.refcycPerVmReqVblank = 0x2345u;
		vmRegs.refcycPerVmGroupFlip = 0x3456u;
		vmRegs.refcycPerVmReqFlip = 0x4567u;
		vmRegs.pteBufferMode = 1u;
		vmRegs.vmpgBigkFragSize = 6u;
		expect(rdna4fams2rt::program_hubp_rq_dlg(detHw, pipe, 0x00e40000u, vmRegs) && !hw.allowlistViolation &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0Vblank5 + hb] == 0x1234u &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0Vblank6 + hb] == 0x2345u &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0Flip3 + hb] == 0x3456u &&
		       hw.regs[rdna4fams2rt::kSeg2HubpReq0Flip4 + hb] == 0x4567u &&
		       hw.regs[rdna4fams2rt::kSeg2Hubp0VmpgConfig + hb] == (rdna4fams2rt::kHubpForceOneRowBit | (1u << 1) | (6u << 2)),
		       "program_hubp_rq_dlg writes VBLANK_5/6, FLIP_3/4, and VMPG_CONFIG inside allowlist");

		hw.regs[rdna4fams2rt::kSeg2DcnVmFaultStatus] = 0x840F0001u;
		hw.regs[rdna4fams2rt::kSeg2DcnVmFaultAddrMsb] = 0x00000010u;
		hw.regs[rdna4fams2rt::kSeg2DcnVmFaultAddrLsb] = 0x08000000u;
		rdna4fams2rt::DcnVmFaultSnapshot flt {};
		expect(rdna4fams2rt::read_dcn_vm_fault_status(detHw, &flt, true) && !hw.allowlistViolation &&
		       flt.status == 0x840F0001u && flt.addr == 0x0000001008000000ULL,
		       "read_dcn_vm_fault_status reads status/addr and pulses fault clear cleanly");
	}
}

void test_multistream_fams2_v21_dual_4k_and_invariants() {
	// Helper: 4K120 HDMI 2.1 FRL stream matching dual 4K160 DP DSC + 4K120 HDMI 2.1 FRL desktop.
	auto mode_4k120_hdmi_frl = []() {
		rdna4fams2rt::PrimaryModeInput m {};
		m.hActive = 3840u; m.hTotal = 4000u; m.hFront = 48u; m.hSync = 32u;
		m.vActive = 2160u; m.vTotal = 2222u; m.vFront = 3u;  m.vSync = 5u;
		m.pixelKHz = 1066500u; m.pitchPixels = 3840u;
		m.isDp = false; m.isHdmiFrl = true; m.bpc = 8u;
		return m;
	};
	auto mode_4k60_hdmi = []() {
		rdna4fams2rt::PrimaryModeInput m {};
		m.hActive = 3840u; m.hTotal = 4400u; m.hFront = 176u; m.hSync = 88u;
		m.vActive = 2160u; m.vTotal = 2250u; m.vFront = 8u;   m.vSync = 10u;
		m.pixelKHz = 594000u; m.pitchPixels = 3840u;
		m.isDp = false; m.isHdmiFrl = false; m.bpc = 8u;
		return m;
	};

	// 1. Live OTG timing decode & negative validation (blanked HUBP, TMZ, bad swizzle, 2:1 ODM).
	{
		MockRuntime hw(0u);
		auto m0 = mode_uhd_high_refresh_dsc();
		m0.srcBytesPerPixel = 8u; // FP16
		m0.swizzleMode = 3u;
		m0.dccEnable = true;
		hw.activate_live_pipe(0u, m0, /*partnerPipe=*/1u);
		rdna4fams2rt::PrimaryModeInput decoded {};
		uint32_t partner = rdna4fams2rt::kNoPipe;
		expect(rdna4fams2rt::read_live_otg_timing(hw.ops().hw, 0u, m0.pixelKHz, decoded, &partner) &&
		       decoded.hActive == 3840u && decoded.hTotal == 4000u && decoded.hFront == 48u &&
		       decoded.hSync == 32u && decoded.vActive == 2160u && decoded.vTotal == 2222u &&
		       decoded.vFront == 3u && decoded.vSync == 5u && decoded.pitchPixels == 3840u &&
		       decoded.odmCombined && partner == 1u && decoded.srcBytesPerPixel == 8u &&
		       decoded.swizzleMode == 3u && decoded.dccEnable,
		       "read_live_otg_timing decodes exact timing, FP16, DCC/SW_64KB_2D, and 2:1 ODM partner");

		// Blanked partner HUBP fails closed.
		hw.regs[DCN41_HUBP_DCHUBP_CNTL(1u)] |= DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK;
		expect(!rdna4fams2rt::read_live_otg_timing(hw.ops().hw, 0u, m0.pixelKHz, decoded, &partner),
		       "read_live_otg_timing rejects blanked ODM partner pipe");

		// TMZ surface fails closed.
		hw.regs[DCN41_HUBP_DCHUBP_CNTL(1u)] &= ~DCN41_HUBP_DCHUBP_CNTL__HUBP_BLANK_EN_MASK;
		hw.regs[rdna4fams2rt::kSeg2HubpReq0SurfCtrl] |=
		    DCN41_HUBPREQ_DCSURF_SURFACE_CONTROL__PRIMARY_SURFACE_TMZ_MASK;
		expect(!rdna4fams2rt::read_live_otg_timing(hw.ops().hw, 0u, m0.pixelKHz, decoded, &partner),
		       "read_live_otg_timing rejects TMZ surface");
	}

	// 2. Dual 4K160 DP DSC + 4K120 HDMI 2.1 FRL across BOTH Navi 44 (32 MiB) & Navi 48 (64 MiB)!
	struct SkuCase {
		amdgpu::AsicId asic;
		uint32_t channels;
		const char *label;
	};
	const SkuCase skus[] = {
		{ amdgpu::AsicId::Navi44, 8u,  "Navi44 (32 MiB MALL)" },
		{ amdgpu::AsicId::Navi48, 16u, "Navi48 (64 MiB MALL)" },
	};
	for (const auto &sc : skus) {
		const auto m0 = mode_uhd_high_refresh_dsc(); // 4K ~144/160Hz DP DSC
		const auto m1 = mode_4k120_hdmi_frl();       // 4K120 HDMI 2.1 FRL

		auto req = make_req(sc.asic, sc.channels, m0);
		req.extraStreamCount = 1u;
		req.extraModes[0] = m1;
		rdna4fams2rt::SolvePlan plan {};
		rdna4fams2rt::Phase1Fail fail = rdna4fams2rt::Phase1Fail::kNone;
		expect(rdna4fams2rt::prepare_and_solve(req, &rdna4dml::solve, plan, &fail) &&
		       plan.valid && plan.input.count == 2u && plan.solved.uclkPstateSupported &&
		       plan.solved.fams2Required,
		       "dual 4K160 DP DSC + 4K120 HDMI 2.1 FRL solves cleanly via real DML 2.1");

		MockRuntime hw(0u);
		hw.activate_live_pipe(0u, m0);
		hw.activate_live_pipe(1u, m1);

		auto ctx = make_ctx(m0, 0u, 201u);
		ctx.disp2Active = true;
		ctx.requireCommittedOtgTiming = true;
		ctx.extraStreamCount = 1u;
		ctx.extraStreams[0].otg = 1u;
		ctx.extraStreams[0].mode = m1;

		rdna4fams2rt::RuntimeState state {};
		const auto arm = rdna4fams2rt::arm_hardware(state, hw.ops(), ctx, plan);
		const bool expectSubvp = plan.solved.streams[0].phantom || plan.solved.streams[1].phantom;
		expect((arm.outcome == (expectSubvp ? rdna4fams2rt::ArmOutcome::kSubvpArmed
		                                    : rdna4fams2rt::ArmOutcome::kFams2Armed)) &&
		       arm.streamCount == 2u && arm.activeOtgMask == 0x3u &&
		       arm.fams2CmdCount == 5u && hw.dmubCmds.size() == 5u &&
		       rdna4fams2rt::verify_fams21_ring_commands(hw.dmubCmds.data(), 5u) &&
		       state.fams2Armed && state.dalsmcArmed && state.uclkUnpinAllowed &&
		       state.armedStreamCount == 2u && state.activeOtgMask == 0x3u &&
		       state.mainPipeMask == 0x3u && (state.phantomPipeMask & state.mainPipeMask) == 0u &&
		       !hw.allowlistViolation && !hw.touchedOdmMemPwrCtrl2 && !hw.crbBudgetOverflow,
		       "dual 4K FAMS2 v2.1 arms 2-stream DML2.1 config with 5-cmd DMUB batch, disjoint phantoms, and valid CRB");

		// Verify generation-bound proof allows dual-display UCLK unpin, stale gen invalidates.
		const auto proof = state.build_proof(true, hw.dalActive, hw.dalFaulted, hw.dalFams2Ver, 201u, false);
		expect(rdna4pwr::fams2_proof_valid(proof), "dual-display Fams2ModeProof valid for matching gen");
		const auto stale = state.build_proof(true, hw.dalActive, hw.dalFaulted, hw.dalFams2Ver, 202u, false);
		expect(!rdna4pwr::fams2_proof_valid(stale), "dual-display Fams2ModeProof invalidated on gen mismatch");

		// Verify clean multi-stream disarm tears down ALL armed phantoms & resets multi-stream state.
		hw.dmubCmds.clear();
		hw.inbox0Writes.clear();
		const auto dr = rdna4fams2rt::disarm(state, hw.ops(), rdna4fams2rt::DisarmReason::Modeset, true);
		expect(dr.uclkPinned && dr.dmubDisabled && dr.dalsmcDisarmed &&
		       (!expectSubvp || dr.pipesCleared) &&
		       !state.fams2Armed && !state.subvpArmed &&
		       state.armedStreamCount == 0u && state.activeOtgMask == 0u &&
		       state.mainPipeMask == 0u && state.phantomPipeMask == 0u &&
		       !hw.allowlistViolation,
		       "dual 4K disarm cleanly tears down DMUB, all phantom pipes, DALSMC, and multi-stream state");

		// Strict FAMS2 <-> VRR mutual exclusion across ALL active pipes:
		// (a) HW VRR on SECONDARY OTG1 blocks arming with ZERO writes!
		{
			MockRuntime vrrHw(0u);
			vrrHw.activate_live_pipe(0u, m0);
			vrrHw.activate_live_pipe(1u, m1);
			vrrHw.regs[rdna4fams2rt::kSeg2Otg0VTotalControl + 1u * rdna4modeset::kSeg2OtgStride] = 0x3u;
			vrrHw.writeLog.clear();
			rdna4fams2rt::RuntimeState vrrSt {};
			const auto r = rdna4fams2rt::arm_hardware(vrrSt, vrrHw.ops(), ctx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
			       !vrrSt.fams2Armed && vrrHw.dmubBatches == 0u && vrrHw.writeLog.empty(),
			       "HW VRR active on secondary OTG1 blocks dual-stream FAMS2 with zero writes");
		}
		// (b) HW VRR on PRIMARY OTG0 blocks arming with ZERO writes!
		{
			MockRuntime vrrHw(0u);
			vrrHw.activate_live_pipe(0u, m0);
			vrrHw.activate_live_pipe(1u, m1);
			vrrHw.regs[rdna4fams2rt::kSeg2Otg0VTotalControl] = 0x1u;
			vrrHw.writeLog.clear();
			rdna4fams2rt::RuntimeState vrrSt {};
			const auto r = rdna4fams2rt::arm_hardware(vrrSt, vrrHw.ops(), ctx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
			       !vrrSt.fams2Armed && vrrHw.dmubBatches == 0u && vrrHw.writeLog.empty(),
			       "HW VRR active on primary OTG0 blocks dual-stream FAMS2 with zero writes");
		}
		// (c) SW garnet-fams2=0 or SW VRR (fams2Allowed=false) blocks dual-stream FAMS2 with ZERO writes!
		{
			MockRuntime offHw(0u);
			offHw.activate_live_pipe(0u, m0);
			offHw.activate_live_pipe(1u, m1);
			offHw.writeLog.clear();
			auto offCtx = ctx;
			offCtx.fams2Allowed = false;
			rdna4fams2rt::RuntimeState offSt {};
			const auto r = rdna4fams2rt::arm_hardware(offSt, offHw.ops(), offCtx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
			       !offSt.fams2Armed && offHw.dmubBatches == 0u && offHw.writeLog.empty(),
			       "garnet-fams2=0 / SW VRR leaves dual-display CRB/DET untouched and emits zero DMUB cmds");
		}
		// (d) Safe transition ordering: live OTG1 timing drift fails closed with ZERO writes!
		{
			MockRuntime driftHw(0u);
			driftHw.activate_live_pipe(0u, m0);
			driftHw.activate_live_pipe(1u, m1);
			driftHw.regs[rdna4modeset::kSeg2Otg0VTotal + 1u * rdna4modeset::kSeg2OtgStride] = 2299u; // drifted!
			driftHw.writeLog.clear();
			rdna4fams2rt::RuntimeState driftSt {};
			const auto r = rdna4fams2rt::arm_hardware(driftSt, driftHw.ops(), ctx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
			       !driftSt.fams2Armed && driftHw.dmubBatches == 0u && driftHw.writeLog.empty(),
			       "secondary OTG timing drift fails closed with zero writes before arming");
		}
		// (e) Unaccounted 3rd lit OTG (OTG2) fails closed with ZERO writes!
		{
			MockRuntime extraHw(0u);
			extraHw.activate_live_pipe(0u, m0);
			extraHw.activate_live_pipe(1u, m1);
			extraHw.activate_live_pipe(2u, mode_4k60_hdmi());
			extraHw.writeLog.clear();
			rdna4fams2rt::RuntimeState extraSt {};
			const auto r = rdna4fams2rt::arm_hardware(extraSt, extraHw.ops(), ctx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kLegacyFallback &&
			       !extraSt.fams2Armed && extraHw.dmubBatches == 0u && extraHw.writeLog.empty(),
			       "unaccounted 3rd lit OTG fails closed with zero writes");
		}
		// (f) SubVP pipe exhaustion (pipes 2+3 fused off in CC_DC_PIPE_DIS) fails closed before mutating CRB!
		if (expectSubvp) {
			MockRuntime exhHw(0u);
			exhHw.activate_live_pipe(0u, m0);
			exhHw.activate_live_pipe(1u, m1);
			exhHw.regs[DCN41_CC_DC_PIPE_DIS] = 0xCu; // fuse pipes 2 and 3
			exhHw.writeLog.clear();
			rdna4fams2rt::RuntimeState exhSt {};
			const auto r = rdna4fams2rt::arm_hardware(exhSt, exhHw.ops(), ctx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
			       !exhSt.fams2Armed && exhHw.dmubBatches == 0u && exhHw.writeLog.empty(),
			       "SubVP phantom pipe exhaustion fails closed with zero CRB/DET writes");
		}
		// (g) Tiled/DCC surface on secondary stream needing SubVP fails closed before mutating CRB!
		if (plan.solved.streams[1].phantom) {
			MockRuntime tileHw(0u);
			tileHw.activate_live_pipe(0u, m0);
			tileHw.activate_live_pipe(1u, m1);
			tileHw.regs[rdna4fams2rt::kSeg2Hubp0TilingConfig + 1u * rdna4det::kSeg2HubpStride] = 3u;
			tileHw.writeLog.clear();
			rdna4fams2rt::RuntimeState tileSt {};
			const auto r = rdna4fams2rt::arm_hardware(tileSt, tileHw.ops(), ctx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
			       !tileSt.fams2Armed && tileHw.dmubBatches == 0u && tileHw.writeLog.empty(),
			       "tiled secondary SubVP surface fails closed before mutating live dual-display CRB/DET");
		}
		// (h) DMUB submit failure / NACK rolls back ALL phantom pipes and leaves FAMS2 disarmed!
		{
			MockRuntime nackHw(0u);
			nackHw.activate_live_pipe(0u, m0);
			nackHw.activate_live_pipe(1u, m1);
			nackHw.failDmubSubmit = true;
			rdna4fams2rt::RuntimeState nackSt {};
			const auto r = rdna4fams2rt::arm_hardware(nackSt, nackHw.ops(), ctx, plan);
			expect(r.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
			       !nackSt.fams2Armed && !nackSt.subvpArmed && nackSt.phantomPipeMask == 0u &&
			       nackHw.inbox0LockCalls == 1u && nackHw.inbox0UnlockCalls == 1u &&
			       (nackHw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(2u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u &&
			       (nackHw.regs[DCN41_HUBP_DCHUBP_MALL_CONFIG(3u)] & rdna4fams2rt::kMallOwnedFieldsMask) == 0u,
			       "DMUB NACK during dual-stream arm releases INBOX0 lock and rolls back all phantoms");
		}
		(void)sc.label;
	}

	// 3. Combined dual-SubVP MALL budget: overflow fails closed on Navi 44 (32 MiB) BEFORE CRB write,
	//    while fitting cleanly within Navi 48 (64 MiB)!
	{
		const auto m0 = mode_uhd_high_refresh_dsc();
		const auto m1 = mode_4k120_hdmi_frl();
		auto reqN44 = make_req(amdgpu::AsicId::Navi44, 8u, m0);
		reqN44.extraStreamCount = 1u;
		reqN44.extraModes[0] = m1;
		rdna4fams2rt::SolvePlan planN44 {};
		expect(rdna4fams2rt::prepare_and_solve(reqN44, &rdna4dml::solve, planN44) && planN44.valid,
		       "solve dual 4K plan for MALL budget overflow comparison");
		// Force combined SubVP MALL demand to 40 MiB (20 MiB + 20 MiB): exceeds Navi 44 32 MiB, fits Navi 48 64 MiB.
		planN44.solved.streams[0].phantom = true;
		planN44.solved.streams[1].phantom = true;
		planN44.solved.streams[0].svpMallBytes = 20u * 1024u * 1024u;
		planN44.solved.streams[1].svpMallBytes = 20u * 1024u * 1024u;
		MockRuntime hw(0u);
		hw.activate_live_pipe(0u, m0);
		hw.activate_live_pipe(1u, m1);
		hw.writeLog.clear();
		auto ctx = make_ctx(m0, 0u, 301u);
		ctx.disp2Active = true;
		ctx.requireCommittedOtgTiming = true;
		ctx.extraStreamCount = 1u;
		ctx.extraStreams[0].otg = 1u;
		ctx.extraStreams[0].mode = m1;
		rdna4fams2rt::RuntimeState st {};
		const auto r = rdna4fams2rt::arm_hardware(st, hw.ops(), ctx, planN44);
		expect(r.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       !st.fams2Armed && hw.dmubBatches == 0u && hw.writeLog.empty(),
		       "40 MiB dual-SubVP MALL demand fails closed on 32 MiB Navi 44 with zero CRB writes");
	}

	// 4. Dual non-DSC 4K60 (VActive/VBlank) arms cleanly without allocating any phantom pipes.
	{
		const auto m0 = mode_standard_non_dsc();
		const auto m1 = mode_4k60_hdmi();
		auto req = make_req(amdgpu::AsicId::Navi44, 8u, m0);
		req.extraStreamCount = 1u;
		req.extraModes[0] = m1;
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(req, &rdna4dml::solve, plan) &&
		       plan.valid && plan.input.count == 2u,
		       "dual 4K60 DP + HDMI solves cleanly via DML 2.1");
		MockRuntime hw(0u);
		hw.activate_live_pipe(0u, m0);
		hw.activate_live_pipe(1u, m1);
		auto ctx = make_ctx(m0, 0u, 401u);
		ctx.disp2Active = true;
		ctx.requireCommittedOtgTiming = true;
		ctx.extraStreamCount = 1u;
		ctx.extraStreams[0].otg = 1u;
		ctx.extraStreams[0].mode = m1;
		rdna4fams2rt::RuntimeState st {};
		const auto arm = rdna4fams2rt::arm_hardware(st, hw.ops(), ctx, plan);
		expect((arm.outcome == rdna4fams2rt::ArmOutcome::kFams2Armed ||
		        arm.outcome == rdna4fams2rt::ArmOutcome::kSubvpArmed) &&
		       arm.streamCount == 2u && st.fams2Armed && !hw.allowlistViolation && !hw.crbBudgetOverflow,
		       "dual 4K60 DP + HDMI arms multi-stream FAMS2 v2.1 cleanly");
	}

	// 5. Phase-2 live HUBP surface-mode mismatch guard: never latch tiled/DCC RQ/DLG/TTU or
	//    shrink live DET onto a SW_LINEAR HUBP (or overwrite live tiled+DCC HUBP with SW_LINEAR).
	{
		auto m0 = mode_standard_non_dsc();
		m0.swizzleMode = 3u;
		m0.dccEnable = true;
		auto req = make_req(amdgpu::AsicId::Navi44, 8u, m0);
		rdna4fams2rt::SolvePlan plan {};
		expect(rdna4fams2rt::prepare_and_solve(req, &rdna4dml::solve, plan) && plan.valid,
		       "SW_64KB_2D + DCC single-head solves cleanly");
		MockRuntime hw(0u);
		auto liveLinear = mode_standard_non_dsc();
		liveLinear.swizzleMode = 0u;
		liveLinear.dccEnable = false;
		hw.activate_live_pipe(0u, liveLinear);
		hw.writeLog.clear();
		auto ctx = make_ctx(m0, 0u, 501u);
		rdna4fams2rt::RuntimeState st {};
		const auto arm = rdna4fams2rt::arm_hardware(st, hw.ops(), ctx, plan);
		expect(arm.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       !st.a3Applied && !st.fams2Armed && hw.writeLog.empty(),
		       "arm_hardware fails closed with zero DET/HUBP writes when Phase-1 plan is tiled+DCC but live HUBP is SW_LINEAR");

		// Reverse direction: Phase-1 solved SW_LINEAR, but live HUBP already flipped to SW_64KB_2D + DCC.
		auto reqLin = make_req(amdgpu::AsicId::Navi44, 8u, liveLinear);
		rdna4fams2rt::SolvePlan planLin {};
		expect(rdna4fams2rt::prepare_and_solve(reqLin, &rdna4dml::solve, planLin) && planLin.valid,
		       "SW_LINEAR single-head solves cleanly");
		MockRuntime hwDcc(0u);
		hwDcc.activate_live_pipe(0u, m0);
		hwDcc.writeLog.clear();
		auto ctxLin = make_ctx(liveLinear, 0u, 502u);
		rdna4fams2rt::RuntimeState stLin {};
		const auto armLin = rdna4fams2rt::arm_hardware(stLin, hwDcc.ops(), ctxLin, planLin);
		expect(armLin.outcome == rdna4fams2rt::ArmOutcome::kFailedClosed &&
		       !stLin.a3Applied && !stLin.fams2Armed && hwDcc.writeLog.empty(),
		       "arm_hardware fails closed with zero COMPBUF/HUBP writes when Phase-1 plan is SW_LINEAR but live HUBP is tiled+DCC");

		// Phantom bringup/teardown preserves pre-existing sibling DP-HPO SYMCLK32_SE/LE bits in DCCG3.
		MockRuntime hwPh(0u);
		const uint32_t siblingDccg3 = rdna4fams2rt::dccg_gate_disable3_mask(1u);
		hwPh.regs[rdna4fams2rt::kSeg2DccgGateDisable3] = siblingDccg3;
		expect(rdna4fams2rt::enable_phantom_dtbclk_p(hwPh.ops().hw, 1u) &&
		       hwPh.regs[rdna4fams2rt::kSeg2DccgGateDisable3] == siblingDccg3,
		       "enable_phantom_dtbclk_p preserves sibling DP-HPO DCCG3 bits");
		rdna4fams2rt::disable_phantom_pixel_clock(hwPh.ops().hw, 1u);
		expect(hwPh.regs[rdna4fams2rt::kSeg2DccgGateDisable3] == siblingDccg3,
		       "disable_phantom_pixel_clock never clears sibling DP-HPO SYMCLK32 bits in DCCG3");
	}
}

} // namespace

int main() {
	test_non_dsc_crb_and_allowlist();
	test_short_vblank_dsc_subvp_and_underflow_circuit_breaker();
	test_kill_switches_and_disp2_invariants();
	test_occupied_pipes();
	test_sleep_dpms_and_faulted_dmub_disarm();
	test_cursor_mall_eligibility();
	test_mall_budget_profiles_and_rollback();
	test_surface_validation_scanout_and_pin_failure();
	test_staged_subvp_isolation_and_dalsmc_rollback();
	test_navi48_uhd_stage4();
	test_arbiter_inbox0_lock_and_flip_route_guards();
	test_vm_mirror_compbuf_rsv_and_subvp_status();
	test_multistream_fams2_v21_dual_4k_and_invariants();
	std::printf("dcn41_fams2_runtime_test: %d checks, %d failed\n", gChecks, gFails);
	return gFails ? 1 : 0;
}
