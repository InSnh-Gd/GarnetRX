#include "dcn/dcn41_det_pure.h"

#include "dcn41_allow_ranges.h"

#include <cstdio>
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

constexpr uint32_t kSeg2 = 0x34c0u;

bool absAllowed(uint32_t absDw) {
	for (uint32_t i = 0; i < DCN41_HARD_DENY_COUNT; ++i)
		if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
	for (uint32_t i = 0; i < DCN41_DENY_BLOCK_COUNT; ++i)
		if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
	for (uint32_t i = 0; i < DCN41_ALLOW_RANGE_COUNT; ++i)
		if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
	return false;
}

struct MockDet {
	std::unordered_map<uint32_t, uint32_t> regs;
	std::vector<uint32_t> writeOrder;
	uint32_t deniedWrites = 0u;
	uint32_t rejectOffset = UINT32_MAX;
	uint32_t invalidRead = UINT32_MAX;
	uint32_t compErrorOnWrite = UINT32_MAX;
	bool stallDet2 = false;
	bool injectUnderflow = false;
	uint32_t maxLiveCrbSum = 0u;

	void initLiveRx9060Xt() {
		regs.clear();
		writeOrder.clear();
		deniedWrites = 0u;
		rejectOffset = invalidRead = compErrorOnWrite = UINT32_MAX;
		stallDet2 = false;
		injectUnderflow = false;
		maxLiveCrbSum = 0u;
		// Reference Navi 44 boot readings:
		regs[kSeg2 + rdna4det::kSeg2Otg0Control] = 0x00010001u;
		regs[kSeg2 + rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride] = 0u;
		regs[kSeg2 + rdna4det::kSeg2Otg0Control + 2u * rdna4det::kSeg2OtgStride] = 0u;
		regs[kSeg2 + rdna4det::kSeg2Otg0Control + 3u * rdna4det::kSeg2OtgStride] = 0u;
		regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] = 0x00040101u;
		regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 0u] = 0x00000303u;
		regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 1u] = 0x00000003u;
		regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 2u] = 0x00000003u;
		regs[kSeg2 + rdna4det::kSeg2Det0Ctrl + 3u] = 0x00000003u;
		regs[kSeg2 + rdna4det::kSeg2Optc0Global] = 0x00000000u;
	}

	uint32_t liveCrbSum() const {
		uint32_t s = (regs.at(kSeg2 + rdna4det::kSeg2CompbufCtrl) >> 8) & 0x1fu;
		for (uint32_t p = 0; p < 4u; ++p) {
			s += (regs.at(kSeg2 + rdna4det::kSeg2Det0Ctrl + p) & 0x1fu);
		}
		return s;
	}

	uint32_t rd(uint32_t seg2Off) {
		if (seg2Off == invalidRead) return UINT32_MAX;
		const uint32_t absDw = kSeg2 + seg2Off;
		if (injectUnderflow && seg2Off == rdna4det::kSeg2Optc0Global) {
			return regs[absDw] | 0x2000u; // bit 13 UNDERFLOW_OCCURRED_CURRENT
		}
		auto it = regs.find(absDw);
		return (it != regs.end()) ? it->second : 0u;
	}

	bool wr(uint32_t seg2Off, uint32_t val) {
		const uint32_t absDw = kSeg2 + seg2Off;
		if (!absAllowed(absDw)) {
			++deniedWrites;
			return false;
		}
		writeOrder.push_back(seg2Off);
		if (seg2Off == rejectOffset) return false;
		if (seg2Off == compErrorOnWrite) regs[kSeg2 + rdna4det::kSeg2CompbufCtrl] |= rdna4det::kCompbufCfgErrMask;
		if (seg2Off == rdna4det::kSeg2CompbufCtrl ||
		    (seg2Off >= rdna4det::kSeg2Det0Ctrl && seg2Off < rdna4det::kSeg2Det0Ctrl + 4u)) {
			const bool isComp = (seg2Off == rdna4det::kSeg2CompbufCtrl);
			const uint32_t pipe = isComp ? 0u : (seg2Off - rdna4det::kSeg2Det0Ctrl);
			const uint32_t req = val & rdna4det::kDetSizeMask;
			if (!isComp && stallDet2 && pipe == 2u) {
				regs[absDw] = (regs[absDw] & ~rdna4det::kDetSizeMask) | req;
				// Simulate stuck DET2_SIZE_CURRENT != 0
				regs[absDw] |= (3u << 8);
			} else {
				const uint32_t status = isComp ? regs[absDw] & 0x80040000u : 0u;
				regs[absDw] = status | (val & 0x0001001fu) | (req << rdna4det::kDetCurShift);
			}
			const uint32_t sum = liveCrbSum();
			if (sum > maxLiveCrbSum) maxLiveCrbSum = sum;
			return true;
		}
		regs[absDw] = val;
		return true;
	}

	rdna4det::Hw makeHw() {
		return rdna4det::Hw {
			this,
			[](void *c, uint32_t off) -> uint32_t { return static_cast<MockDet *>(c)->rd(off); },
			[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockDet *>(c)->wr(off, val); },
			[](void *, uint32_t) {},
		};
	}
};

}  // namespace

int main() {
	using namespace rdna4det;

	// 1. Reference Navi 44 boot state expands DET0 3 -> 9 (576 KiB), shrinking DET1..3 first.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		const auto r = expand_single_pipe_det0(m.makeHw());
		expect(r.status == kOk && r.det0Before == 3u && r.det0After == 9u && r.compbufCur == 1u,
		       "single-pipe DET0 expands 3 -> 9 segments (576 KiB)");
		expect(m.regs[kSeg2 + kSeg2Det0Ctrl + 0u] == 0x00000909u, "DET0_CTRL commits 0x909");
		expect(m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] == 0u &&
		       m.regs[kSeg2 + kSeg2Det0Ctrl + 2u] == 0u &&
		       m.regs[kSeg2 + kSeg2Det0Ctrl + 3u] == 0u,
		       "DET1..3 zeroed cleanly");
		expect(m.writeOrder.size() == 4u && m.writeOrder[3] == kSeg2Det0Ctrl,
		       "DET1..3 shrunk BEFORE DET0 grows");
		expect(m.maxLiveCrbSum <= kUefiCrbBudgetSegs,
		       "live CRB sum never exceeds UEFI 13-segment budget at any write step");
		expect(m.deniedWrites == 0u, "all DET writes pass DCN41 allowlist");

		// Second call is idempotent (kAlreadyExpanded, zero writes).
		m.writeOrder.clear();
		const auto r2 = expand_single_pipe_det0(m.makeHw());
		expect(r2.status == kAlreadyExpanded && m.writeOrder.empty(),
		       "repeat call detects already-expanded DET0 without writing");
	}

	// 2. Multi-pipe active (OTG1 lit) skips safely with zero writes.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		m.regs[kSeg2 + kSeg2Otg0Control + 1u * kSeg2OtgStride] = 0x00010001u;
		const auto r = expand_single_pipe_det0(m.makeHw());
		expect(r.status == kSkippedMultiPipe && m.writeOrder.empty(),
		       "multi-pipe OTG1 active skips DET0 expansion untouched");
	}

	// 3. Budget overrun (e.g. compbufCur = 6 or programmed compbuf = 6 -> 6 + 9 = 15 > 13) skips safely.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		m.regs[kSeg2 + kSeg2CompbufCtrl] = 0x00040606u;
		const auto r = expand_single_pipe_det0(m.makeHw());
		expect(r.status == kSkippedBudget && m.writeOrder.empty(),
		       "CRB budget overrun skips DET0 expansion untouched");

		m.initLiveRx9060Xt();
		m.regs[kSeg2 + kSeg2CompbufCtrl] = 0x00040106u; // programmed=6, current=1
		const auto rProg = expand_single_pipe_det0(m.makeHw());
		expect(rProg.status == kSkippedBudget && m.writeOrder.empty(),
		       "programmed COMPBUF_SIZE budget overrun skips DET0 expansion untouched");
	}

	// 3b. COMPBUF CONFIG_ERROR bit 31 after DET0 commit reports kIoError.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		m.regs[kSeg2 + kSeg2CompbufCtrl] = 0x80040101u;
		const auto r = expand_single_pipe_det0(m.makeHw());
		expect(r.status == kIoError, "COMPBUF CONFIG_ERROR bit 31 flags kIoError");
	}

	// 4. Stalled DET2 shrink aborts BEFORE touching DET0.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		m.stallDet2 = true;
		const auto r = expand_single_pipe_det0(m.makeHw());
		expect(r.status == kPollTimeout && m.regs[kSeg2 + kSeg2Det0Ctrl] == 0x00000303u,
		       "DET2 shrink timeout aborts before modifying DET0");
	}

	// 4b. Parameterized single-pipe DET expansion on non-OTG0 active pipes (OTG1, OTG2, OTG3).
	for (uint32_t activeOtg = 1u; activeOtg < kNumPipes; ++activeOtg) {
		MockDet m;
		m.initLiveRx9060Xt();
		// Light ONLY activeOtg; turn OTG0 off and initialize DET<activeOtg> = 0x303.
		for (uint32_t p = 0u; p < kNumPipes; ++p) {
			m.regs[kSeg2 + kSeg2Otg0Control + p * kSeg2OtgStride] = (p == activeOtg) ? 0x00010001u : 0u;
			m.regs[kSeg2 + kSeg2Det0Ctrl + p] = (p == activeOtg) ? 0x00000303u : 0x00000003u;
		}
		const auto r = expand_single_pipe_det(m.makeHw(), activeOtg);
		expect(r.status == kOk && r.det0Before == 3u && r.det0After == 9u && r.compbufCur == 1u,
		       "expand_single_pipe_det expands active non-OTG0 pipe 3 -> 9");
		expect(m.regs[kSeg2 + kSeg2Det0Ctrl + activeOtg] == 0x00000909u,
		       "DET<activeOtg> commits 0x909");
		for (uint32_t p = 0u; p < kNumPipes; ++p) {
			if (p != activeOtg) {
				expect(m.regs[kSeg2 + kSeg2Det0Ctrl + p] == 0u,
				       "inactive peer DET pipe zeroed cleanly");
			}
		}
		expect(m.writeOrder.size() == 4u && m.writeOrder[3] == kSeg2Det0Ctrl + activeOtg,
		       "all 3 inactive DET pipes shrunk BEFORE active DET grows");
		expect(m.maxLiveCrbSum <= kUefiCrbBudgetSegs && m.deniedWrites == 0u,
		       "non-OTG0 DET expansion stays within UEFI budget and allowlist");

		// Multi-pipe safety: if OTG0 is also lit alongside activeOtg, skip untouched.
		m.regs[kSeg2 + kSeg2Otg0Control] = 0x00010001u;
		m.writeOrder.clear();
		const auto rMulti = expand_single_pipe_det(m.makeHw(), activeOtg);
		expect(rMulti.status == kSkippedMultiPipe && m.writeOrder.empty(),
		       "multi-pipe OTG0 + activeOtg skips expansion untouched");
	}
	{
		MockDet m;
		m.initLiveRx9060Xt();
		const auto rBad = expand_single_pipe_det(m.makeHw(), kNumPipes);
		expect(rBad.status == kIoError && m.writeOrder.empty(),
		       "out-of-range activeOtg >= 4 fails closed with kIoError");
	}

	// 5. OPTC0 underflow probe: clean vs underflowed vs soft-reset hazard guard.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		uint32_t reg = 0u;
		expect(!probe_optc0_underflow(m.makeHw(), 250000u, &reg) && reg == 0u,
		       "clean OPTC0 returns no underflow");
		expect((m.regs[kSeg2 + kSeg2Optc0Global] & kOptcSoftResetBit) == 0u,
		       "OPTC0 probe never touches soft-reset bit 0");
		expect(m.deniedWrites == 0u, "OPTC0 clear writes pass DCN41 allowlist");

		m.injectUnderflow = true;
		expect(probe_optc0_underflow(m.makeHw(), 250000u, &reg) && (reg & kOptcUnderflowMask) != 0u,
		       "latched OPTC0 bit 13 underflow is detected");
		m.injectUnderflow = false;
		m.writeOrder.clear();
		m.regs[kSeg2 + kSeg2Optc0Global] = 0x400u;
		expect(probe_optc0_underflow(m.makeHw(), 250000u, &reg) && m.writeOrder.empty(),
		       "an underflow already latched at the clock transition must not be cleared or missed");
		m.regs[kSeg2 + kSeg2Optc0Global] = 0u;
		auto hw = m.makeHw();
		hw.delayUs = nullptr;
		expect(probe_optc0_underflow(hw, 250000u, &reg), "a missing dwell cannot certify the transition");
	}

	// 6. DCN 4.01 21-segment CRB planner + multi-pipe DET programmer + disp2 preservation.
	{
		const auto single21 = plan_crb_distribution(0x1u, 5u, { 16u, 0u, 0u, 0u });
		expect(single21.status == kOk && single21.compbufSegs == 5u &&
		       single21.detSegs[0] == 16u && single21.detSegs[1] == 0u,
		       "21-seg single-pipe CRB gives 5 compbuf + 16 DET0 (1024 KiB)");

		MockDet m;
		m.initLiveRx9060Xt();
		m.regs[kSeg2 + kSeg2CompbufRsvSpace] = 173u;
		expect(program_multi_pipe_det(m.makeHw(), single21) == kOk,
		       "program_multi_pipe_det commits 21-seg distribution");
		expect(m.regs[kSeg2 + kSeg2CompbufCtrl] == 0x00040505u &&
		       m.regs[kSeg2 + kSeg2Det0Ctrl + 0u] == 0x00001010u &&
		       m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] == 0u &&
		       m.regs[kSeg2 + kSeg2CompbufRsvSpace] == 173u,
		       "COMPBUF=5, DET0=16, DET1..3=0 with the firmware chunk reservation intact");
		expect(m.maxLiveCrbSum <= kHardwareCrbBudgetSegs && m.deniedWrites == 0u,
		       "21-seg multi-pipe programming never exceeds 21 segments and passes allowlist");

		// Multi-pipe DP+HDMI+HDMI with disp2 active preserves DET0=3 (0x303) / DET1=3 / DET2=3.
		const auto disp2Plan = plan_crb_distribution(0x3u, 5u, { 3u, 3u, 0u, 0u }, true);
		expect(disp2Plan.status == kOk && disp2Plan.disp2Preserved &&
		       disp2Plan.detSegs[0] == 3u && disp2Plan.detSegs[1] == 3u && disp2Plan.detSegs[2] == 3u,
		       "disp2 active preserves exactly 3 DET segments on pipes 0, 1, and 2");
		m.writeOrder.clear();
		expect(program_multi_pipe_det(m.makeHw(), disp2Plan) == kSkippedMultiPipe && m.writeOrder.empty(),
		       "a disp2 plan never takes ownership of mismatched protected pipes");
		m.initLiveRx9060Xt();
		expect(program_multi_pipe_det(m.makeHw(), disp2Plan) == kOk,
		       "a disp2 plan leaves BIOS-sized DET0/1/2 alone");
		expect(m.regs[kSeg2 + kSeg2Det0Ctrl] == 0x00000303u &&
		       m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] == 3u &&
		       m.regs[kSeg2 + kSeg2Det0Ctrl + 2u] == 3u && m.writeOrder.size() == 2u,
		       "disp2's state stays bitwise intact while DET3 and COMPBUF change");

		m.initLiveRx9060Xt();
		const auto oversized = plan_crb_distribution(0x1u, 5u, { 17u, 0u, 0u, 0u });
		expect(oversized.status == kSkippedBudget, "cannot plan beyond the hardware CRB limit");
		const auto incompatible = plan_crb_distribution(0x1u, 5u, { 4u, 0u, 0u, 0u }, true);
		expect(incompatible.status == kSkippedMultiPipe, "disp2 refuses a mode that needs more than its preserved pipe reservation");
		m.regs[kSeg2 + kSeg2CompbufCtrl] |= kCompbufCfgErrMask;
		expect(program_multi_pipe_det(m.makeHw(), single21) == kIoError && m.writeOrder.empty(),
		       "a pre-existing COMPBUF error blocks every write");
		m.initLiveRx9060Xt();
		m.stallDet2 = true;
		expect(program_multi_pipe_det(m.makeHw(), single21) == kPollTimeout &&
		       (m.regs[kSeg2 + kSeg2CompbufCtrl] & kDetSizeMask) == 1u &&
		       (m.regs[kSeg2 + kSeg2Det0Ctrl] & kDetSizeMask) == 3u,
		       "a CRB shrink without hardware acknowledgment cannot grow any allocation");
		m.initLiveRx9060Xt();
		m.compErrorOnWrite = kSeg2Det0Ctrl + 1u;
		expect(program_multi_pipe_det(m.makeHw(), single21) == kIoError && m.writeOrder.size() == 1u,
		       "a CRB configuration error during a DET change stops the next write");
	}

	// 7. DCHUBBUB_ARB watermark sets A/B and HUBPREQ TTU programming.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		HubbubWatermarks wm {};
		wm.setA = { 410u, 110u, 120u, 90u, 22u, 24u, 320u, 850u, 950u, 2400u, 2600u, 1800u, 2000u };
		wm.setB = { 520u, 140u, 150u, 100u, 26u, 28u, 380u, 920u, 1040u, 3100u, 3300u, 2200u, 2400u };
		m.regs[kSeg2 + kSeg2WmChangeCntl] = 0x01000010u;
		expect(program_hubbub_watermarks(m.makeHw(), wm),
		       "program_hubbub_watermarks writes both hardware sets");
		expect(m.regs[kSeg2 + kSeg2WmUrgA] == 410u &&
		       m.regs[kSeg2 + kSeg2WmUrgB] == 520u &&
		       m.regs[kSeg2 + kSeg2WmUclkPstateA] == 2400u &&
		       m.regs[kSeg2 + kSeg2WmUclkPstateA + 0x13u] == 3100u &&
		       m.regs[kSeg2 + kSeg2WmFclkPstateA] == 1800u &&
		       m.regs[kSeg2 + kSeg2WmChangeCntl] == 0x01000010u,
		       "A/B settings are written without taking control of the firmware's bank selection");
		m.writeOrder.clear();
		wm.setB.urgent = 0x4000u;
		expect(!program_hubbub_watermarks(m.makeHw(), wm) && m.writeOrder.empty(),
		       "an out-of-range set B field cannot truncate or leave set A partly updated");
		wm.setB.urgent = 520u;
		m.rejectOffset = kSeg2WmUrgA;
		expect(!program_hubbub_watermarks(m.makeHw(), wm) && m.writeOrder.size() == 1u,
		       "watermark programming stops after the first failed write");

		const HubpTtuTiming ttu { 180u, 320u, 1280u, 5u, true, 960u };
		expect(program_hubp_ttu(m.makeHw(), 0u, ttu), "program_hubp_ttu writes HUBPREQ0 TTU");
		expect(m.regs[kSeg2 + kSeg2HubpReq0TtuQosWm] == (180u | (320u << 16)) &&
		       m.regs[kSeg2 + kSeg2HubpReq0Ttu1] == 960u,
		       "HUBPREQ0 TTU QoS and pre-delivery match");
		expect(m.deniedWrites == 0u, "all watermark/TTU writes pass DCN41 allowlist");
		m.writeOrder.clear();
		m.invalidRead = kSeg2HubpReq0Ttu1;
		expect(!program_hubp_ttu(m.makeHw(), 0u, ttu) && m.writeOrder.empty(),
		       "unreadable TTU registers cannot be updated");
	}

	// 8. DCHUBBUB arbiter programming (TIMEOUT_DETECTION_CTRL2 + CTRL_STATUS.HW_DEBUG[5]).
	{
		MockDet m;
		m.initLiveRx9060Xt();
		m.regs[kSeg2 + kSeg2TimeoutDetect2] = 0x0fffffffu; // DETECTION_EN=1, stale 2.684 s threshold
		m.regs[kSeg2 + kSeg2CtrlStatus] = 0x8000000au;     // CSTATE_SWATH_CHK=1, ROB_OVERFLOW_CLEAR=1, ROB_UNDERFLOW=1
		expect(program_hubbub_arbiter(m.makeHw(), 0x004c4b40u, true),
		       "program_hubbub_arbiter updates P-state stall threshold and HW_DEBUG[5]");
		expect(m.regs[kSeg2 + kSeg2TimeoutDetect2] == 0x084c4b40u,
		       "TIMEOUT_DETECTION_CTRL2 updates [26:0] to 100 ms while preserving upper DETECTION_EN bit");
		expect(m.regs[kSeg2 + kSeg2CtrlStatus] == 0x80000202u,
		       "CTRL_STATUS sets HW_DEBUG[5] (bit 9), preserves status/high bits, and clears W1C bit 3");
		expect(program_hubbub_arbiter(m.makeHw(), 0x004c4b40u, false),
		       "program_hubbub_arbiter clears HW_DEBUG[5] when SDPIF rate limit is disabled");
		expect(m.regs[kSeg2 + kSeg2CtrlStatus] == 0x80000002u,
		       "CTRL_STATUS clears HW_DEBUG[5] (bit 9) cleanly");
		expect(m.deniedWrites == 0u, "arbiter register writes pass DCN41 allowlist");

		m.writeOrder.clear();
		expect(!program_hubbub_arbiter(m.makeHw(), 0u, false) &&
		       !program_hubbub_arbiter(m.makeHw(), kTimeoutPstateStallMask + 1u, false) &&
		       m.writeOrder.empty(),
		       "zero or out-of-range P-state stall thresholds fail closed with zero writes");
		m.invalidRead = kSeg2TimeoutDetect2;
		expect(!program_hubbub_arbiter(m.makeHw(), 0x004c4b40u, true) && m.writeOrder.empty(),
		       "unreadable TIMEOUT_DETECTION_CTRL2 fails closed with zero writes");
	}

	// 9. COMPBUF_RESERVED_SPACE (256 x 64B) and force_wm_propagate_to_pipes.
	{
		MockDet m;
		m.initLiveRx9060Xt();
		m.regs[kSeg2 + kSeg2CompbufRsvSpace] = 0xabcd0000u;
		expect(program_compbuf_reserved_space(m.makeHw()) &&
		       m.regs[kSeg2 + kSeg2CompbufRsvSpace] == 0xabcd0100u && m.deniedWrites == 0u,
		       "program_compbuf_reserved_space writes 256 while preserving upper bits");
		m.writeOrder.clear();
		expect(!program_compbuf_reserved_space(m.makeHw(), 0u) &&
		       !program_compbuf_reserved_space(m.makeHw(), kCompbufRsvSpaceMask + 1u) &&
		       m.writeOrder.empty(),
		       "out-of-range COMPBUF_RESERVED_SPACE fails closed with zero writes");

		m.regs[kSeg2 + kSeg2WmUrgA] = 0x00000321u;
		m.writeOrder.clear();
		expect(force_wm_propagate_to_pipes(m.makeHw()) &&
		       m.writeOrder.size() == 1u && m.writeOrder[0] == kSeg2WmUrgA &&
		       m.regs[kSeg2 + kSeg2WmUrgA] == 0x00000321u && m.deniedWrites == 0u,
		       "force_wm_propagate_to_pipes re-writes DATA_URGENCY_WATERMARK_A unchanged");
		m.writeOrder.clear();
		m.invalidRead = kSeg2WmUrgA;
		expect(!force_wm_propagate_to_pipes(m.makeHw()) && m.writeOrder.empty(),
		       "unreadable DATA_URGENCY_WATERMARK_A fails closed");
	}

	// 10. Single-pipe 21-seg CRB and 2-pipe ODM DET split/teardown transitions.
	{
		for (uint32_t pipe = 0u; pipe < kNumPipes; ++pipe) {
			const auto sp = plan_single_pipe_crb(pipe, 5u);
			expect(sp.status == kOk && sp.compbufSegs == 5u && sp.detSegs[pipe] == 16u,
			       "plan_single_pipe_crb allocates 16 DET + 5 COMPBUF = 21 segs on any pipe");
			const uint32_t partner = (pipe + 1u) % kNumPipes;
			const auto odm = plan_odm_split_crb(pipe, partner, 5u);
			expect(odm.status == kOk && odm.compbufSegs == 5u &&
			       odm.detSegs[pipe] == 8u && odm.detSegs[partner] == 8u,
			       "plan_odm_split_crb splits remaining 16 segs symmetrically (8+8)");
		}
		expect(plan_single_pipe_crb(0u, 5u, 17u).status == kSkippedBudget,
		       "plan_single_pipe_crb rejects target > 21 - compbuf");
		const auto dml2MinSingle = plan_single_pipe_crb(0u, 19u, 2u);
		expect(dml2MinSingle.status == kOk && dml2MinSingle.compbufSegs == 19u &&
		       dml2MinSingle.detSegs[0] == 2u,
		       "plan_single_pipe_crb accepts legal DML2.1 2-segment (128 KiB) DET floor with COMPBUF=19");
		expect(plan_single_pipe_crb(0u, 20u, 1u).status == kSkippedBudget,
		       "plan_single_pipe_crb rejects 1-segment DET below kMinDmlDetSegs");
		const auto dml2MinOdm = plan_odm_split_crb(0u, 1u, 17u, 2u, 2u);
		expect(dml2MinOdm.status == kOk && dml2MinOdm.compbufSegs == 17u &&
		       dml2MinOdm.detSegs[0] == 2u && dml2MinOdm.detSegs[1] == 2u,
		       "plan_odm_split_crb accepts legal DML2.1 2+2 segment ODM DET floor with COMPBUF=17");
		expect(plan_odm_split_crb(0u, 1u, 18u, 1u, 2u).status == kSkippedBudget,
		       "plan_odm_split_crb rejects 1-segment ODM DET below kMinDmlDetSegs");
		{
			MockDet m2;
			m2.initLiveRx9060Xt();
			m2.regs[kSeg2 + kSeg2CompbufCtrl] = 0x00041010u; // COMPBUF=16
			m2.regs[kSeg2 + kSeg2Det0Ctrl + 0u] = 0x00000202u; // DET0=2
			expect(can_coexist_with_secondary(m2.makeHw(), 0u, 1u),
			       "can_coexist_with_secondary accepts live primary DET=2 when 16 + 2 + 3 <= 21");
			m2.regs[kSeg2 + kSeg2Det0Ctrl + 0u] = 0x00000101u; // DET0=1
			expect(!can_coexist_with_secondary(m2.makeHw(), 0u, 1u),
			       "can_coexist_with_secondary rejects live primary DET=1 below kMinDmlDetSegs");
		}
		expect(plan_odm_split_crb(1u, 1u, 5u).status == kSkippedBudget,
		       "plan_odm_split_crb rejects identical primary/partner pipes");
		expect(plan_odm_split_crb(0u, 1u, 5u, 9u, 8u).status == kSkippedBudget,
		       "plan_odm_split_crb rejects primary+partner+compbuf > 21");

		// Live 1-pipe (16+5=21) -> 2-pipe ODM (8+8+5=21) -> 1-pipe (16+5=21) shrink-before-grow proof.
		MockDet m;
		m.initLiveRx9060Xt();
		const auto singlePlan = plan_single_pipe_crb(2u, 5u);
		const auto odmPlan    = plan_odm_split_crb(2u, 3u, 5u);
		expect(program_multi_pipe_det(m.makeHw(), singlePlan) == kOk,
		       "initial 1-pipe 21-seg commit on pipe 2 succeeds");
		expect(m.maxLiveCrbSum <= kHardwareCrbBudgetSegs,
		       "initial 1-pipe commit stays <= 21 CRB segments");

		m.writeOrder.clear();
		m.maxLiveCrbSum = 0u;
		expect(program_multi_pipe_det(m.makeHw(), odmPlan) == kOk,
		       "1-pipe -> 2-pipe ODM DET split (pipe 2 + pipe 3) commits cleanly");
		expect(m.writeOrder.size() == 2u &&
		       m.writeOrder[0] == kSeg2Det0Ctrl + 2u &&
		       m.writeOrder[1] == kSeg2Det0Ctrl + 3u,
		       "ODM enter shrinks pipe 2 (16->8) BEFORE growing pipe 3 (0->8)");
		expect(m.maxLiveCrbSum <= kHardwareCrbBudgetSegs && m.deniedWrites == 0u,
		       "ODM enter never exceeds 21 CRB segments");

		m.writeOrder.clear();
		m.maxLiveCrbSum = 0u;
		expect(program_multi_pipe_det(m.makeHw(), singlePlan) == kOk,
		       "2-pipe ODM -> 1-pipe DET teardown commits cleanly");
		expect(m.writeOrder.size() == 2u &&
		       m.writeOrder[0] == kSeg2Det0Ctrl + 3u &&
		       m.writeOrder[1] == kSeg2Det0Ctrl + 2u,
		       "ODM exit shrinks partner pipe 3 (8->0) BEFORE growing pipe 2 (8->16)");
		expect(m.maxLiveCrbSum <= kHardwareCrbBudgetSegs && m.deniedWrites == 0u,
		       "ODM exit never exceeds 21 CRB segments");
	}

	// 11. Inactive secondary pipe DET programming (Phase 0 & Phase 1), 2:1 ODM partner pipe
	//     detection, 60 Hz delayed active shrink (25 ms within 50 ms budget), and DetDiag.
	{
		struct DualDisplayMock {
			std::unordered_map<uint32_t, uint32_t> regs;
			uint32_t elapsedUs = 0u;
			uint32_t delayCalls = 0u;
			uint32_t pendingPipe = UINT32_MAX;
			uint32_t pendingTarget = 0u;
			uint32_t latchAtUs = 0u;
			bool inactiveKeepsZeroCur = true;

			void init() {
				regs.clear();
				elapsedUs = 0u;
				delayCalls = 0u;
				pendingPipe = UINT32_MAX;
				pendingTarget = 0u;
				latchAtUs = 0u;
				inactiveKeepsZeroCur = true;
				regs[kSeg2Otg0Control + 0u * kSeg2OtgStride] = kOtgActiveMask;
				regs[kSeg2Otg0Control + 1u * kSeg2OtgStride] = 0u;
				regs[kSeg2Otg0Control + 2u * kSeg2OtgStride] = 0u;
				regs[kSeg2Otg0Control + 3u * kSeg2OtgStride] = 0u;
				regs[kSeg2Optc0DataSrcSel + 0u * kSeg2OdmStride] = 0u;
				regs[kSeg2CompbufCtrl] = 0x00040505u;
				regs[kSeg2Det0Ctrl + 0u] = 0x00001010u; // active primary 16 segs
				regs[kSeg2Det0Ctrl + 1u] = 0x00000000u; // cold-off secondary
				regs[kSeg2Det0Ctrl + 2u] = 0x00000000u;
				regs[kSeg2Det0Ctrl + 3u] = 0x00000000u;
			}

			uint32_t rd(uint32_t off) {
				if (pendingPipe < kNumPipes && off == kSeg2Det0Ctrl + pendingPipe &&
				    elapsedUs >= latchAtUs) {
					regs[off] = (pendingTarget << kDetCurShift) | pendingTarget;
					pendingPipe = UINT32_MAX;
				}
				auto it = regs.find(off);
				return (it != regs.end()) ? it->second : 0u;
			}

			bool wr(uint32_t off, uint32_t val) {
				if (off == kSeg2CompbufCtrl) {
					const uint32_t req = val & kDetSizeMask;
					const uint32_t st = regs[off] & 0x80040000u;
					regs[off] = st | (val & 0x0001001fu) | (req << kDetCurShift);
					return true;
				}
				if (off >= kSeg2Det0Ctrl && off < kSeg2Det0Ctrl + kNumPipes) {
					const uint32_t pipe = off - kSeg2Det0Ctrl;
					const uint32_t req = val & kDetSizeMask;
					const bool otgOn = (regs[kSeg2Otg0Control + pipe * kSeg2OtgStride] & kOtgActiveMask) != 0u;
					if (pipe == pendingPipe) {
						// Active pipe shrink latches only after latchAtUs (simulating 60 Hz VUPDATE).
						regs[off] = (regs[off] & kDetCurMask) | req;
						pendingTarget = req;
						return true;
					}
					if (!otgOn && inactiveKeepsZeroCur) {
						// Real DCN 4.01 silicon: inactive pipe accepts SIZE while SIZE_CURRENT stays 0.
						regs[off] = req;
						return true;
					}
					regs[off] = (req << kDetCurShift) | req;
					return true;
				}
				regs[off] = val;
				return true;
			}

			Hw hw() {
				return Hw {
					this,
					[](void *c, uint32_t off) -> uint32_t { return static_cast<DualDisplayMock *>(c)->rd(off); },
					[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<DualDisplayMock *>(c)->wr(off, val); },
					[](void *c, uint32_t us) {
						auto *m = static_cast<DualDisplayMock *>(c);
						m->elapsedUs += us;
						++m->delayCalls;
					},
				};
			}
		};

		// (a1) Phase-1 grow on inactive secondary pipe (0 -> 6) with DET1_SIZE_CURRENT staying 0,
		//      combined with 60 Hz active primary shrink (16 -> 10) latching at 25 ms.
		{
			DualDisplayMock dm;
			dm.init();
			dm.pendingPipe = 0u;
			dm.latchAtUs = 25000u; // 25 ms (> old 20 ms limit, within new 50 ms budget)
			const auto dualPlan = plan_crb_distribution(0x3u, 5u, { 10u, 6u, 0u, 0u });
			DetDiag diag {};
			expect(program_multi_pipe_det(dm.hw(), dualPlan, kDetPollBudgetUs, &diag) == kOk,
			       "60 Hz primary shrink at 25 ms + inactive secondary grow (0->6, cur==0) succeeds");
			expect(dm.regs[kSeg2Det0Ctrl + 0u] == 0x00000A0Au &&
			       dm.regs[kSeg2Det0Ctrl + 1u] == 0x00000006u,
			       "primary DET0 latched 0xA0A and inactive secondary DET1 accepted 0x0006");
			expect(dm.delayCalls < 200u, "adaptive 10 us -> 1000 us stepping avoids 2500 busy-spin ticks");
		}

		// (a2) Phase-0 inactive secondary pipe: UEFI 0x0003 -> target=3 and 0x0008 -> target=6.
		{
			DualDisplayMock dm;
			dm.init();
			dm.regs[kSeg2Det0Ctrl + 0u] = 0x00000909u;
			dm.regs[kSeg2Det0Ctrl + 1u] = 0x00000003u; // UEFI inactive size=3, cur=0
			const auto keep3 = plan_crb_distribution(0x3u, 5u, { 13u, 3u, 0u, 0u });
			expect(program_multi_pipe_det(dm.hw(), keep3) == kOk &&
			       dm.regs[kSeg2Det0Ctrl + 1u] == 0x00000003u,
			       "Phase-0 inactive pipe 0x0003 -> target=3 succeeds without timeout");

			dm.init();
			dm.regs[kSeg2Det0Ctrl + 0u] = 0x00000808u;
			dm.regs[kSeg2Det0Ctrl + 1u] = 0x00000008u; // inactive size=8, cur=0 -> shrink to 6
			const auto shrink6 = plan_crb_distribution(0x3u, 5u, { 10u, 6u, 0u, 0u });
			expect(program_multi_pipe_det(dm.hw(), shrink6) == kOk &&
			       dm.regs[kSeg2Det0Ctrl + 1u] == 0x00000006u,
			       "Phase-0 inactive pipe 0x0008 -> target=6 succeeds with cur=0 <= target");
		}

		// (b) 2:1 ODM partner pipe: OTG1==0, ODM0_OPTC_DATA_SOURCE_SELECT routes pipe 1 ->
		//     pipe 1 MUST be treated as active and fail closed if DET1_SIZE_CURRENT stalls at 0!
		{
			DualDisplayMock dm;
			dm.init();
			dm.regs[kSeg2Optc0DataSrcSel + 0u * kSeg2OdmStride] = 1u | (0u << 16u) | (1u << 20u);
			const auto odmPlan = plan_odm_split_crb(0u, 1u, 5u);
			DetDiag diag {};
			expect(program_multi_pipe_det(dm.hw(), odmPlan, kDetPollBudgetUs, &diag) == kPollTimeout,
			       "2:1 ODM partner pipe (OTG1=0) is treated as active and fails closed when DET1_CUR stalls");
			expect(diag.failedBlock == 1u && diag.growPhase && diag.targetSegs == 8u &&
			       diag.rawBefore == 0u && diag.rawAfter == 8u && diag.otgCtrl == 0u &&
			       diag.compbufAfter == 0x00040505u,
			       "DetDiag captures exact ODM partner failure block, phase, target, raw regs, and otgCtrl");
		}

		// (c) Stalled inactive target=0 shrink (cur=3 > target=0) still fails closed before grow
		//     and populates DetDiag accurately.
		{
			MockDet m;
			m.initLiveRx9060Xt();
			m.stallDet2 = true;
			const auto single21 = plan_crb_distribution(0x1u, 5u, { 16u, 0u, 0u, 0u });
			DetDiag diag {};
			expect(program_multi_pipe_det(m.makeHw(), single21, kDetPollBudgetUs, &diag) == kPollTimeout,
			       "stalled inactive DET2 target=0 (cur=3) fails closed with kPollTimeout");
			expect(diag.failedBlock == 2u && !diag.growPhase && diag.targetSegs == 0u &&
			       diag.rawBefore == 0x00000003u && diag.rawAfter == 0x00000300u &&
			       diag.otgCtrl == 0u,
			       "DetDiag records exact shrink-phase failure metadata on stalled DET2");
		}

		// (d) expand_single_pipe_det respects cross-mapped HUBP != OTG and refuses 2:1 ODM combine.
		{
			MockDet m;
			m.initLiveRx9060Xt();
			for (uint32_t p = 0u; p < kNumPipes; ++p) {
				m.regs[kSeg2 + kSeg2Otg0Control + p * kSeg2OtgStride] = (p == 2u) ? 0x00010001u : 0u;
				m.regs[kSeg2 + kSeg2Det0Ctrl + p] = (p == 1u) ? 0x00000303u : 0x00000003u;
			}
			// OTG2 fed by HUBP1 -> must grow DET1 to 9 and shrink DET0/2/3 to 0.
			m.regs[kSeg2 + kSeg2Optc0DataSrcSel + 2u * kSeg2OdmStride] = 0xFFF10000u;
			const auto rCross = expand_single_pipe_det(m.makeHw(), 2u);
			expect(rCross.status == kOk && rCross.det0Before == 3u && rCross.det0After == 9u &&
			       m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] == 0x00000909u &&
			       m.regs[kSeg2 + kSeg2Det0Ctrl + 2u] == 0u,
			       "expand_single_pipe_det grows cross-mapped DET1 instead of OTG2's index");

			// 2:1 ODM combine active on OTG0 -> must skip untouched (never zero ODM partner DET1).
			MockDet odm;
			odm.initLiveRx9060Xt();
			odm.regs[kSeg2 + kSeg2Optc0DataSrcSel] = 1u | (0u << 16u) | (1u << 20u);
			const auto rOdm = expand_single_pipe_det(odm.makeHw(), 0u);
			expect(rOdm.status == kSkippedMultiPipe && odm.writeOrder.empty(),
			       "expand_single_pipe_det refuses active 2:1 ODM combine without touching partner DET");
		}

		// (e) program_multi_pipe_det recognizes cross-mapped single-pipe OTG2 -> HUBP1 as active on pipe 1.
		{
			DualDisplayMock dm;
			dm.init();
			dm.regs[kSeg2Otg0Control + 0u * kSeg2OtgStride] = 0u;
			dm.regs[kSeg2Otg0Control + 2u * kSeg2OtgStride] = 0x00010001u;
			dm.regs[kSeg2Optc0DataSrcSel + 2u * kSeg2OdmStride] = 0xFFF10000u; // OTG2 -> HUBP1
			dm.regs[kSeg2Det0Ctrl + 0u] = 0u;
			dm.regs[kSeg2Det0Ctrl + 1u] = 0x00000303u;
			dm.regs[kSeg2Det0Ctrl + 2u] = 0u;
			// Grow DET1 to 10 while DET1_SIZE_CURRENT stalls at 3 (DualDisplayMock does not commit pipe 1).
			const auto planCross = plan_crb_distribution(0x2u, 5u, { 0u, 10u, 0u, 0u });
			DetDiag diag {};
			expect(program_multi_pipe_det(dm.hw(), planCross, kDetPollBudgetUs, &diag) == kPollTimeout &&
			       diag.failedBlock == 1u && diag.growPhase,
			       "cross-mapped single-pipe HUBP1 (OTG2 lit, OTG1 off) is strictly polled as active");
		}

		// (f) expand_single_pipe_det clears leaked inactive DET1 even when DET0 >= targetSegs (e.g. 17 >= 9),
		//     and zero_inactive_pipe_det safely rolls back an inactive pipe while refusing live/ODM pipes.
		{
			MockDet m;
			m.initLiveRx9060Xt();
			m.regs[kSeg2 + kSeg2Det0Ctrl + 0u] = 0x00001111u; // DET0 = 17 (>= 9)
			m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] = 0x00000303u; // leaked DET1 = 3
			m.regs[kSeg2 + kSeg2Det0Ctrl + 2u] = 0u;
			m.regs[kSeg2 + kSeg2Det0Ctrl + 3u] = 0u;
			const auto rLeak = expand_single_pipe_det(m.makeHw(), 0u, kTargetDet0Segs);
			expect(rLeak.status == kOk && rLeak.det0Before == 17u && rLeak.det0After == 17u &&
			       m.regs[kSeg2 + kSeg2Det0Ctrl + 0u] == 0x00001111u &&
			       m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] == 0u &&
			       m.writeOrder.size() == 1u && m.writeOrder[0] == kSeg2Det0Ctrl + 1u &&
			       m.deniedWrites == 0u,
			       "expand_single_pipe_det clears leaked inactive DET1 while preserving DET0=17");

			m.writeOrder.clear();
			const auto rClean = expand_single_pipe_det(m.makeHw(), 0u, kTargetDet0Segs);
			expect(rClean.status == kAlreadyExpanded && m.writeOrder.empty(),
			       "subsequent expand_single_pipe_det is a zero-write no-op once inactive DETs are 0");

			// Direct zero_inactive_pipe_det rollback on inactive pipe 1.
			m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] = 0x00000303u;
			m.writeOrder.clear();
			expect(zero_inactive_pipe_det(m.makeHw(), 1u) == kOk &&
			       m.regs[kSeg2 + kSeg2Det0Ctrl + 1u] == 0u && m.writeOrder.size() == 1u &&
			       m.deniedWrites == 0u,
			       "zero_inactive_pipe_det zeroes leaked DET1 cleanly");
			m.writeOrder.clear();
			expect(zero_inactive_pipe_det(m.makeHw(), 1u) == kOk && m.writeOrder.empty(),
			       "zero_inactive_pipe_det is a zero-write no-op when pipe DET is already 0");

			// Refuses live primary pipe 0 and live 2:1 ODM partner pipe 1.
			expect(zero_inactive_pipe_det(m.makeHw(), 0u) == kSkippedMultiPipe,
			       "zero_inactive_pipe_det refuses active primary pipe 0");
			m.regs[kSeg2 + kSeg2Optc0DataSrcSel] = 1u | (0u << 16u) | (1u << 20u);
			expect(zero_inactive_pipe_det(m.makeHw(), 1u) == kSkippedMultiPipe,
			       "zero_inactive_pipe_det refuses active 2:1 ODM combine partner pipe 1");
			expect(zero_inactive_pipe_det(m.makeHw(), kNumPipes) == kIoError,
			       "zero_inactive_pipe_det rejects out-of-range pipe index");
		}

		// (g) Cold secondary pipe whose OTG is active before HUBP unblank: deferredCurMask
		//     allows DET_SIZE programming with DET_CUR == 0 while still enforcing strict shrink
		//     on active primary pipe 0 and strict failure when deferredCurMask == 0.
		{
			struct DeferredMock {
				std::unordered_map<uint32_t, uint32_t> regs;
				uint32_t rd(uint32_t off) {
					auto it = regs.find(off);
					return (it != regs.end()) ? it->second : 0u;
				}
				bool wr(uint32_t off, uint32_t val) {
					if (off == kSeg2Det0Ctrl + 1u) {
						regs[off] = val & kDetSizeMask;
						return true;
					}
					if (off == kSeg2CompbufCtrl || (off >= kSeg2Det0Ctrl && off < kSeg2Det0Ctrl + 4u)) {
						const uint32_t req = val & kDetSizeMask;
						regs[off] = (val & 0x0001001fu) | (req << kDetCurShift);
						return true;
					}
					regs[off] = val;
					return true;
				}
				Hw hw() {
					return Hw {
						this,
						[](void *c, uint32_t o) -> uint32_t { return static_cast<DeferredMock *>(c)->rd(o); },
						[](void *c, uint32_t o, uint32_t v) -> bool { return static_cast<DeferredMock *>(c)->wr(o, v); },
						[](void *, uint32_t) {},
					};
				}
			} dm;
			dm.regs[kSeg2Otg0Control + 0u * kSeg2OtgStride] = kOtgActiveMask;
			dm.regs[kSeg2Otg0Control + 1u * kSeg2OtgStride] = kOtgActiveMask;
			dm.regs[kSeg2CompbufCtrl] = 0x00000101u;
			dm.regs[kSeg2Det0Ctrl + 0u] = 0x00001010u;
			dm.regs[kSeg2Det0Ctrl + 1u] = 0u;

			CrbPlan plan {};
			plan.status = kOk;
			plan.compbufSegs = 1u;
			plan.detSegs[0] = 10u;
			plan.detSegs[1] = 7u;

			DetDiag diag {};
			expect(program_multi_pipe_det(dm.hw(), plan, kDetPollBudgetUs, &diag, 0u) == kPollTimeout &&
			       diag.failedBlock == 1u && diag.growPhase,
			       "without deferredCurMask, active-OTG unblank-pending pipe 1 fails with kPollTimeout");

			dm.regs[kSeg2Det0Ctrl + 0u] = 0x00001010u;
			dm.regs[kSeg2Det0Ctrl + 1u] = 0u;
			expect(program_multi_pipe_det(dm.hw(), plan, kDetPollBudgetUs, &diag, 1u << 1u) == kOk &&
			       dm.regs[kSeg2Det0Ctrl + 0u] == 0x00000a0au &&
			       dm.regs[kSeg2Det0Ctrl + 1u] == 7u,
			       "with deferredCurMask, primary pipe 0 shrinks strictly and cold pipe 1 programs DET_SIZE=7");
		}
	}

	// 12. Power-domain and OTG guarded HUBP0..3 sticky underflow telemetry (read + clear pulse).
	{
		struct HubpUfMock {
			std::unordered_map<uint32_t, uint32_t> regs;
			std::vector<uint32_t> readRegs;
			std::vector<std::pair<uint32_t, uint32_t>> writes;
			uint32_t deniedWrites = 0u;

			void init() {
				regs.clear();
				readRegs.clear();
				writes.clear();
				deniedWrites = 0u;
			}
			uint32_t rd(uint32_t off) {
				readRegs.push_back(off);
				auto it = regs.find(off);
				return (it != regs.end()) ? it->second : 0u;
			}
			bool wr(uint32_t off, uint32_t val) {
				if (!absAllowed(kSeg2 + off)) {
					++deniedWrites;
					return false;
				}
				writes.push_back({ off, val });
				if ((val & kHubpUnderflowClear) != 0u) {
					// Simulate hardware clearing sticky [30:28] when bit 31 pulses high.
					regs[off] = (val & ~kHubpUnderflowMask);
				} else {
					regs[off] = val;
				}
				return true;
			}
			Hw hw() {
				return Hw {
					this,
					[](void *c, uint32_t o) -> uint32_t { return static_cast<HubpUfMock *>(c)->rd(o); },
					[](void *c, uint32_t o, uint32_t v) -> bool { return static_cast<HubpUfMock *>(c)->wr(o, v); },
					[](void *, uint32_t) {},
				};
			}
		} hm;
		hm.init();

		// Pipe 0: powered ON (PG=0), OTG active, sticky underflow bits [30:28] = 0b101 (5) + cfg 0x20.
		hm.regs[kSeg2Domain0PgStatus + 0u * kSeg2DomainPgStride] = 0x00000000u;
		hm.regs[kSeg2Otg0Control + 0u * kSeg2OtgStride] = kOtgActiveMask;
		hm.regs[kSeg2Hubp0Cntl + 0u * kSeg2HubpStride] = (5u << kHubpUnderflowShift) | 0x00000020u;

		// Pipe 1: power-gated OFF (PGFSM_PWR_STATUS=2 -> 0x80000000) -> MUST NOT touch HUBP1_CNTL.
		hm.regs[kSeg2Domain0PgStatus + 1u * kSeg2DomainPgStride] = 0x80000000u;
		hm.regs[kSeg2Otg0Control + 1u * kSeg2OtgStride] = kOtgActiveMask;
		hm.regs[kSeg2Hubp0Cntl + 1u * kSeg2HubpStride] = (7u << kHubpUnderflowShift);

		// Pipe 2: powered ON (PG=0), OTG active, clean (underflow = 0) + cfg 0x40.
		hm.regs[kSeg2Domain0PgStatus + 2u * kSeg2DomainPgStride] = 0x00000000u;
		hm.regs[kSeg2Otg0Control + 2u * kSeg2OtgStride] = kOtgActiveMask;
		hm.regs[kSeg2Hubp0Cntl + 2u * kSeg2HubpStride] = 0x00000040u;

		// Pipe 3: powered ON (PG=0), OTG disabled -> MUST NOT touch HUBP3_CNTL.
		hm.regs[kSeg2Domain0PgStatus + 3u * kSeg2DomainPgStride] = 0x00000000u;
		hm.regs[kSeg2Otg0Control + 3u * kSeg2OtgStride] = 0x00000000u;
		hm.regs[kSeg2Hubp0Cntl + 3u * kSeg2HubpStride] = (3u << kHubpUnderflowShift);

		// (a) Read-only snapshot: skips power-gated pipe 1 and inactive OTG pipe 3 with zero writes.
		const auto ro = read_active_hubp_underflows(hm.hw(), /*clear=*/false);
		bool touchedPgPipe1 = false;
		bool touchedOffPipe3 = false;
		for (uint32_t r : hm.readRegs) {
			if (r == kSeg2Hubp0Cntl + 1u * kSeg2HubpStride) touchedPgPipe1 = true;
			if (r == kSeg2Hubp0Cntl + 3u * kSeg2HubpStride) touchedOffPipe3 = true;
		}
		expect(ro.activeMask == 0x5u && ro.underflowMask == 0x1u && ro.clearedMask == 0u &&
		       ro.flags[0] == 5u && ro.flags[1] == 0u && ro.flags[2] == 0u && ro.flags[3] == 0u &&
		       !touchedPgPipe1 && !touchedOffPipe3 && hm.writes.empty(),
		       "read_active_hubp_underflows skips power-gated/inactive pipes and decodes active [30:28]");
		const uint64_t packed = pack_hubp_underflow_word(ro);
		expect((packed & 0xfu) == 0x5u && ((packed >> 4) & 0xfu) == 0x1u &&
		       ((packed >> 8) & 0xfu) == 0x0u && ((packed >> 16) & 0x7u) == 5u &&
		       ((packed >> 20) & 0x7u) == 0u && ((packed >> 24) & 0x7u) == 0u &&
		       ((packed >> 28) & 0x7u) == 0u,
		       "pack_hubp_underflow_word encodes active/uf/clr masks and per-pipe flags accurately");

		// (b) Clear mode: pulses bit 31 (1 -> 0) ONLY on active pipe 0 with sticky flags, preserves [27:0].
		hm.readRegs.clear();
		hm.writes.clear();
		const auto clr = read_active_hubp_underflows(hm.hw(), /*clear=*/true);
		expect(clr.activeMask == 0x5u && clr.underflowMask == 0x1u && clr.clearedMask == 0x1u &&
		       hm.deniedWrites == 0u && hm.writes.size() == 2u &&
		       hm.writes[0].first == kSeg2Hubp0Cntl &&
		       hm.writes[0].second == (0x00000020u | kHubpUnderflowClear) &&
		       hm.writes[1].first == kSeg2Hubp0Cntl &&
		       hm.writes[1].second == 0x00000020u &&
		       hm.regs[kSeg2Hubp0Cntl] == 0x00000020u,
		       "clear mode pulses HUBP0 bit 31 (1->0) through allowlist while preserving config bits");

		// (c) Subsequent read-only snapshot reports zero underflows cleanly.
		const auto after = read_active_hubp_underflows(hm.hw(), /*clear=*/false);
		expect(after.activeMask == 0x5u && after.underflowMask == 0u && after.flags[0] == 0u,
		       "post-clear snapshot reports zero sticky underflows on pipe 0");

		// (c2) 2:1 ODM combine partner pipe (OTG2 active mapping HUBP2+HUBP3 while OTG3=0):
		//      collect_live_peer_hubp_mask and read_active_hubp_underflows both discover HUBP3.
		hm.regs[kSeg2Optc0DataSrcSel + 2u * kSeg2OdmStride] = (1u) | (2u << 16u) | (3u << 20u);
		const uint32_t peerExcl0 = collect_live_peer_hubp_mask(
		    [&](uint32_t reg) { return hm.rd(reg); }, /*excludeOtg=*/0u);
		const uint32_t peerExcl2 = collect_live_peer_hubp_mask(
		    [&](uint32_t reg) { return hm.rd(reg); }, /*excludeOtg=*/2u);
		expect(peerExcl0 == ((1u << 1u) | (1u << 2u) | (1u << 3u)) &&
		       peerExcl2 == ((1u << 0u) | (1u << 1u)),
		       "collect_live_peer_hubp_mask includes sibling 2:1 ODM partner pipe 3 and excludes own OTG");
		const auto odmUf = read_active_hubp_underflows(hm.hw(), /*clear=*/true);
		expect(odmUf.activeMask == 0xdu && odmUf.underflowMask == 0x8u &&
		       odmUf.clearedMask == 0x8u && odmUf.flags[3] == 3u,
		       "read_active_hubp_underflows detects and clears sticky underflow on 2:1 ODM partner pipe 3");
		hm.regs[kSeg2Optc0DataSrcSel + 2u * kSeg2OdmStride] = 0u;

		// (d) Unreadable DOMAIN_PG_STATUS (0xFFFFFFFF) fails closed without touching HUBP_CNTL.
		hm.readRegs.clear();
		hm.regs[kSeg2Domain0PgStatus + 0u * kSeg2DomainPgStride] = 0xFFFFFFFFu;
		hm.regs[kSeg2Otg0Control + 2u * kSeg2OtgStride] = 0xFFFFFFFFu;
		const auto bad = read_active_hubp_underflows(hm.hw(), /*clear=*/true);
		bool touchedAnyHubp = false;
		for (uint32_t r : hm.readRegs) {
			if (r == kSeg2Hubp0Cntl + 0u * kSeg2HubpStride ||
			    r == kSeg2Hubp0Cntl + 1u * kSeg2HubpStride ||
			    r == kSeg2Hubp0Cntl + 2u * kSeg2HubpStride ||
			    r == kSeg2Hubp0Cntl + 3u * kSeg2HubpStride) {
				touchedAnyHubp = true;
			}
		}
		expect(bad.activeMask == 0u && bad.underflowMask == 0u && bad.clearedMask == 0u && !touchedAnyHubp,
		       "unreadable DOMAIN_PG_STATUS or OTG_CONTROL fails closed without touching HUBP_CNTL");
	}

	// 13. DCN 4.01 DPPCLK root-clock gating regression for zero_blanked_pipe_det:
	//     When DPPCLK2 is gated off, DET2_SIZE_CURRENT stalls at 0xd even with HUBP2_CLK_CNTL
	//     re-enabled; wiring rdSeg1/wrSeg1 temporarily restores DPPCLK2_DTO + DPPCLK_CTRL bit 6,
	//     drains DET2 to 0, and symmetrically restores both DPPCLK and HUBP_CLK.
	{
		struct DppClkDetMock {
			std::unordered_map<uint32_t, uint32_t> seg1;
			std::unordered_map<uint32_t, uint32_t> seg2;
			bool sawDppAndHubpOn = false;
			uint32_t rd1(uint32_t off) const {
				auto it = seg1.find(off);
				return (it != seg1.end()) ? it->second : 0u;
			}
			bool wr1(uint32_t off, uint32_t val) {
				seg1[off] = val;
				return true;
			}
			uint32_t rd2(uint32_t off) const {
				auto it = seg2.find(off);
				return (it != seg2.end()) ? it->second : 0u;
			}
			bool wr2(uint32_t off, uint32_t val) {
				if (off == kSeg2Det0Ctrl + 2u) {
					const uint32_t req = val & kDetSizeMask;
					const bool dppOn = ((rd1(kSeg1DppClkCtrl) & (1u << (3u * 2u))) != 0u) &&
					                   ((rd1(kSeg1DppClk0DtoParam + 2u) & 0xFFFFu) != 0u);
					const bool hubpOn = (rd2(kSeg2Hubp0ClkCntl + 2u * kSeg2HubpStride) & kHubpClkEnableMask) == kHubpClkEnableMask;
					const bool otgOn = (rd2(kSeg2Otg0Control + 2u * kSeg2OtgStride) & kOtgActiveMask) != 0u;
					if (dppOn && hubpOn && otgOn) {
						sawDppAndHubpOn = true;
						seg2[off] = req | (req << kDetCurShift);
					} else {
						seg2[off] = (seg2[off] & kDetCurMask) | req;
					}
					return true;
				}
				seg2[off] = val;
				return true;
			}
			Hw hw(bool withSeg1) {
				Hw h {};
				h.cookie = this;
				h.rdSeg2 = [](void *c, uint32_t o) -> uint32_t { return static_cast<DppClkDetMock *>(c)->rd2(o); };
				h.wrSeg2 = [](void *c, uint32_t o, uint32_t v) -> bool { return static_cast<DppClkDetMock *>(c)->wr2(o, v); };
				h.delayUs = [](void *, uint32_t) {};
				if (withSeg1) {
					h.rdSeg1 = [](void *c, uint32_t o) -> uint32_t { return static_cast<DppClkDetMock *>(c)->rd1(o); };
					h.wrSeg1 = [](void *c, uint32_t o, uint32_t v) -> bool { return static_cast<DppClkDetMock *>(c)->wr1(o, v); };
				}
				return h;
			}
		} dm;
		dm.seg1[kSeg1DppClkCtrl] = 0x00000001u; // pipe 0 on, pipe 2 off
		dm.seg1[kSeg1DppClk0DtoParam + 2u] = 0u;
		dm.seg2[kSeg2CompbufCtrl] = 0x00040101u;
		dm.seg2[kSeg2Otg0Control + 0u * kSeg2OtgStride] = kOtgActiveMask;
		dm.seg2[kSeg2Otg0Control + 2u * kSeg2OtgStride] = kOtgActiveMask;
		dm.seg2[kSeg2Det0Ctrl + 0u] = 0x00000707u;
		dm.seg2[kSeg2Det0Ctrl + 2u] = 0x00000d0du;
		dm.seg2[kSeg2Hubp0Cntl + 2u * kSeg2HubpStride] = kHubpBlankEnBit | kHubpNoOutstandingBit | 0x20u;
		dm.seg2[kSeg2Hubp0ClkCntl + 2u * kSeg2HubpStride] = 0u;

		// Without seg1 DPPCLK restore, DET2 stalls at 0xd00 -> kPollTimeout (matches live status=4).
		expect(zero_blanked_pipe_det(dm.hw(/*withSeg1=*/false), 2u, 2000u) == kPollTimeout &&
		       dm.seg2[kSeg2Det0Ctrl + 2u] == 0x00000d00u,
		       "without DPPCLK2 enabled, DET2_SIZE_CURRENT stalls at 0xd and returns kPollTimeout");

		// With seg1 wired, zero_blanked_pipe_det restores DPPCLK2+HUBP2_CLK, drains DET2 to 0,
		// and symmetrically restores DPPCLK_CTRL, DPPCLK2_DTO_PARAM, and HUBP2_CLK_CNTL.
		expect(zero_blanked_pipe_det(dm.hw(/*withSeg1=*/true), 2u, 2000u) == kOk &&
		       dm.sawDppAndHubpOn &&
		       dm.seg2[kSeg2Det0Ctrl + 2u] == 0u &&
		       dm.seg2[kSeg2Hubp0ClkCntl + 2u * kSeg2HubpStride] == 0u &&
		       dm.seg1[kSeg1DppClkCtrl] == 0x00000001u &&
		       dm.seg1[kSeg1DppClk0DtoParam + 2u] == 0u,
		       "zero_blanked_pipe_det restores DPPCLK2+HUBP2_CLK to drain DET2->0 and restores clocks");
	}

	std::printf("dcn41_det_test: %d checks, %d failed\n", gChecks, gFail);
	return gFail ? 1 : 0;
}
