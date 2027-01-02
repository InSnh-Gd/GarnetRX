// Host unit tests for automatic DP + HDMI dual-display policy, EDID/CTA/SCDC
// mode negotiation, dynamic CRB/DET dual-pipe arbitration, parameterized HDMI
// DPMS/HPD/S3 state machine, and primary-DP isolation on every failure path.
#include "amd/garnet_s3_driver_pure.h"
#include "dcn/dcn41_hdmi_auto_pure.h"
#include "dcn/dispread_flow.h"
#include "dcn41_allow_ranges.h"

#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool cond, const char *msg) {
	++gRun;
	if (!cond) {
		++gFail;
		std::printf("FAIL: %s\n", msg);
	}
}

void fixChecksum(uint8_t block[128]) {
	uint32_t sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += block[i];
	block[127] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

void writeDtd(uint8_t *d, uint32_t pclk10k, uint32_t w, uint32_t hb,
              uint32_t h, uint32_t vb, uint32_t hso, uint32_t hsw,
              uint32_t vso, uint32_t vsw, bool hPos, bool vPos, bool interlaced = false) {
	std::memset(d, 0, 18u);
	d[0] = static_cast<uint8_t>(pclk10k & 0xFFu);
	d[1] = static_cast<uint8_t>((pclk10k >> 8) & 0xFFu);
	d[2] = static_cast<uint8_t>(w & 0xFFu);
	d[3] = static_cast<uint8_t>(hb & 0xFFu);
	d[4] = static_cast<uint8_t>((((w >> 8) & 0x0Fu) << 4) | ((hb >> 8) & 0x0Fu));
	d[5] = static_cast<uint8_t>(h & 0xFFu);
	d[6] = static_cast<uint8_t>(vb & 0xFFu);
	d[7] = static_cast<uint8_t>((((h >> 8) & 0x0Fu) << 4) | ((vb >> 8) & 0x0Fu));
	d[8] = static_cast<uint8_t>(hso & 0xFFu);
	d[9] = static_cast<uint8_t>(hsw & 0xFFu);
	d[10] = static_cast<uint8_t>(((vso & 0x0Fu) << 4) | (vsw & 0x0Fu));
	d[11] = static_cast<uint8_t>((((hso >> 8) & 0x03u) << 6) |
	                             (((hsw >> 8) & 0x03u) << 4) |
	                             (((vso >> 4) & 0x03u) << 2) |
	                             ((vsw >> 4) & 0x03u));
	d[17] = static_cast<uint8_t>(0x18u | (vPos ? 0x04u : 0u) | (hPos ? 0x02u : 0u) |
	                             (interlaced ? 0x80u : 0u));
}

void initBaseEdid(uint8_t edid[256], uint8_t extCount) {
	std::memset(edid, 0, 256u);
	static constexpr uint8_t kHdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	std::memcpy(edid, kHdr, 8u);
	edid[18] = 1u;
	edid[19] = 4u;
	edid[20] = 0xA5u; // digital, 10 bpc panel (secondary HDMI must still cap to 8 bpc SDR)
	edid[126] = extCount;
}

void initCtaExt(uint8_t ext[128], const std::vector<uint8_t> &dataBlocks,
                const uint8_t *extraDtd = nullptr) {
	std::memset(ext, 0, 128u);
	ext[0] = 0x02u;
	ext[1] = 0x03u;
	const size_t dtdStart = 4u + dataBlocks.size();
	ext[2] = static_cast<uint8_t>(dtdStart);
	ext[3] = 0x01u;
	if (!dataBlocks.empty()) {
		std::memcpy(ext + 4u, dataBlocks.data(), dataBlocks.size());
	}
	if (extraDtd && dtdStart + 18u <= 127u) {
		std::memcpy(ext + dtdStart, extraDtd, 18u);
	}
	fixChecksum(ext);
}

void appendHdmi14Vsdb(std::vector<uint8_t> &db, uint8_t maxTmdsDiv5Mhz) {
	const uint8_t len = (maxTmdsDiv5Mhz != 0u) ? 7u : 5u;
	db.push_back(static_cast<uint8_t>((3u << 5) | len));
	db.push_back(0x03u);
	db.push_back(0x0Cu);
	db.push_back(0x00u);
	db.push_back(0x10u);
	db.push_back(0x00u);
	if (maxTmdsDiv5Mhz != 0u) {
		db.push_back(0x00u);
		db.push_back(maxTmdsDiv5Mhz);
	}
}

void appendHfVsdb(std::vector<uint8_t> &db, uint8_t maxTmdsDiv5Mhz, bool scdc, uint8_t frlCode) {
	db.push_back(static_cast<uint8_t>((3u << 5) | 7u));
	db.push_back(0xD8u);
	db.push_back(0x5Du);
	db.push_back(0xC4u);
	db.push_back(0x01u); // version 1
	db.push_back(maxTmdsDiv5Mhz);
	db.push_back(scdc ? 0x80u : 0x00u);
	db.push_back(static_cast<uint8_t>((frlCode & 0x0Fu) << 4));
}

void appendCtaVics(std::vector<uint8_t> &db, const std::vector<uint8_t> &vics) {
	db.push_back(static_cast<uint8_t>((2u << 5) | static_cast<uint8_t>(vics.size())));
	for (uint8_t v : vics) db.push_back(v);
}

struct MockCrbHw {
	std::unordered_map<uint32_t, uint32_t> regs;
	uint32_t maxLiveSum = 0u;
	uint32_t deniedWrites = 0u;
	static constexpr uint32_t kSeg2 = 0x34c0u;

	void init(uint32_t compSegs, uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3,
	          uint32_t activeOtg = 0u) {
		regs.clear();
		maxLiveSum = 0u;
		deniedWrites = 0u;
		for (uint32_t p = 0u; p < rdna4det::kNumPipes; ++p) {
			regs[rdna4det::kSeg2Otg0Control + p * rdna4det::kSeg2OtgStride] =
				(p == activeOtg) ? rdna4det::kOtgActiveMask : 0u;
		}
		regs[rdna4det::kSeg2CompbufCtrl] = 0x00040000u | (compSegs << 8) | compSegs;
		regs[rdna4det::kSeg2Det0Ctrl + 0u] = (d0 << 8) | d0;
		regs[rdna4det::kSeg2Det0Ctrl + 1u] = (d1 << 8) | d1;
		regs[rdna4det::kSeg2Det0Ctrl + 2u] = (d2 << 8) | d2;
		regs[rdna4det::kSeg2Det0Ctrl + 3u] = (d3 << 8) | d3;
	}

	uint32_t liveSum() const {
		uint32_t s = (regs.at(rdna4det::kSeg2CompbufCtrl) >> 8) & 0x1Fu;
		for (uint32_t p = 0u; p < 4u; ++p) s += regs.at(rdna4det::kSeg2Det0Ctrl + p) & 0x1Fu;
		return s;
	}

	static bool allowed(uint32_t absDw) {
		for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i)
			if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
		for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i)
			if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
		for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i)
			if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
		return false;
	}

	rdna4det::Hw hw() {
		return rdna4det::Hw {
			this,
			[](void *c, uint32_t off) -> uint32_t {
				auto *m = static_cast<MockCrbHw *>(c);
				auto it = m->regs.find(off);
				return (it != m->regs.end()) ? it->second : 0u;
			},
			[](void *c, uint32_t off, uint32_t val) -> bool {
				auto *m = static_cast<MockCrbHw *>(c);
				if (!allowed(kSeg2 + off)) {
					++m->deniedWrites;
					return false;
				}
				const bool isComp = (off == rdna4det::kSeg2CompbufCtrl);
				const uint32_t req = val & rdna4det::kDetSizeMask;
				const uint32_t hi = isComp ? (m->regs[off] & 0x80040000u) : 0u;
				m->regs[off] = hi | (val & 0x0001001Fu) | (req << rdna4det::kDetCurShift);
				const uint32_t sum = m->liveSum();
				if (sum > m->maxLiveSum) m->maxLiveSum = sum;
				return true;
			},
			[](void *, uint32_t) {},
		};
	}
};

void test_unified_policy() {
	using namespace rdna4hdmiauto;

	// Canonical garnet-multi-display + legacy garnet-dual-display alias precedence (default ON; =0 disables).
	expect(multi_display_boot_enabled(false, 0u, false, 0u), "absent garnet-multi-display and legacy defaults ON");
	expect(!multi_display_boot_enabled(true, 0u, false, 0u), "garnet-multi-display=0 disables");
	expect(multi_display_boot_enabled(true, 1u, true, 0u), "garnet-multi-display=1 overrides legacy garnet-dual-display=0");
	expect(!multi_display_boot_enabled(true, 0u, true, 1u), "garnet-multi-display=0 overrides legacy garnet-dual-display=1");
	expect(!multi_display_boot_enabled(false, 0u, true, 0u), "legacy garnet-dual-display=0 disables when canonical absent");
	expect(multi_display_boot_enabled(false, 0u, true, 1u), "legacy garnet-dual-display=1 stays ON");
	expect(multi_display_latch_value(false, 0u, false, 0u) == kLatchOn &&
	       multi_display_latch_value(true, 0u, false, 0u) == kLatchOff &&
	       multi_display_latch_value(true, 1u, true, 0u) == kLatchOn &&
	       multi_display_latch_value(false, 0u, true, 0u) == kLatchOff &&
	       multi_display_latch_is_on(kLatchOn) &&
	       !multi_display_latch_is_on(kLatchOff) &&
	       !multi_display_latch_is_on(kLatchUnset),
	       "multi-display latch transitions match canonical-first default-ON / =0 policy");

	// Legacy helper wrapper continues to work identically.
	expect(dual_display_boot_enabled(false, 0u), "absent garnet-dual-display defaults ON");
	expect(dual_display_boot_enabled(false, 1u), "absent with stale value 1 defaults ON");
	expect(!dual_display_boot_enabled(true, 0u), "garnet-dual-display=0 disables");
	expect(dual_display_boot_enabled(true, 2u), "garnet-dual-display=2 stays ON");
	expect(dual_display_boot_enabled(true, 0xFFFFFFFFu), "garnet-dual-display=0xFFFFFFFF stays ON");
	expect(dual_display_boot_enabled(true, 1u), "garnet-dual-display=1 is ON");

	expect(dual_display_latch_value(false, 0u) == kLatchOn &&
	       dual_display_latch_value(true, 0u) == kLatchOff &&
	       dual_display_latch_value(true, 1u) == kLatchOn &&
	       dual_display_latch_is_on(kLatchOn) &&
	       !dual_display_latch_is_on(kLatchOff) &&
	       !dual_display_latch_is_on(kLatchUnset),
	       "dual-display latch transitions strictly match default-ON / =0 policy");

	// Independent garnet-dmubcmd=0 override beats default-ON garnet-dual-display.
	expect(dmub_cmd_effective(false, 0u, true), "absent garnet-dmubcmd enabled when dual-display ON");
	expect(!dmub_cmd_effective(false, 0u, false), "absent garnet-dmubcmd off when dual-display OFF");
	expect(!dmub_cmd_effective(true, 0u, true), "explicit garnet-dmubcmd=0 disables even with dual-display ON");
	expect(!dmub_cmd_effective(true, 0u, false), "explicit garnet-dmubcmd=0 stays off when dual-display OFF");
	expect(dmub_cmd_effective(true, 1u, false), "explicit garnet-dmubcmd=1 enables even when dual-display OFF");
	expect(dmub_cmd_effective(true, 1u, true), "explicit garnet-dmubcmd=1 enables when dual-display ON");

	// Disabled (garnet-dual-display=0): zero legacy flags implied, DET0/FAMS2 untouched.
	const auto offFlags = effective_dual_flags(false, false, false, false, false, false, false);
	expect(!offFlags.dualDisplay && !offFlags.disp2 && !offFlags.fb2 && !offFlags.m6 &&
	       !offFlags.m6Flip && !offFlags.m6Flip1 && !offFlags.dmubCmd &&
	       !offFlags.suppressSinglePipeDet0 && !offFlags.suppressSinglePipeFams2,
	       "garnet-dual-display=0 keeps secondary pipelines off and leaves primary DET0/FAMS2 untouched");

	// Legacy manual flags still pass through unchanged when garnet-dual-display is OFF.
	const auto legacyFlags = effective_dual_flags(false, true, false, true, false, true, false);
	expect(!legacyFlags.dualDisplay && legacyFlags.disp2 && !legacyFlags.fb2 &&
	       legacyFlags.m6 && !legacyFlags.m6Flip && legacyFlags.m6Flip1 && !legacyFlags.dmubCmd &&
	       legacyFlags.suppressSinglePipeDet0 && legacyFlags.suppressSinglePipeFams2,
	       "legacy manual boot-args preserve exact per-arg behavior when unified flag is OFF");

	// Default-ON single-monitor (no active secondary): preserves single-pipe DET0/FAMS2 and keeps m6 decoupled.
	const auto singleOnFlags = effective_dual_flags(true, false, false, false, false, false, false,
	                                                /*dmubCmdExplicitOff=*/false, /*secondaryActive=*/false);
	expect(singleOnFlags.dualDisplay && singleOnFlags.disp2 && singleOnFlags.fb2 && !singleOnFlags.m6 &&
	       singleOnFlags.m6Flip && singleOnFlags.m6Flip1 && singleOnFlags.dmubCmd &&
	       !singleOnFlags.suppressSinglePipeDet0 && !singleOnFlags.suppressSinglePipeFams2,
	       "default-ON dual-display with no active secondary preserves single-pipe DET0/FAMS2 and keeps m6 decoupled");

	// Explicit garnet-dmubcmd=0 overrides dmubCmd while dual-display is active.
	const auto dmubOffFlags = effective_dual_flags(true, false, false, false, false, false, false,
	                                               /*dmubCmdExplicitOff=*/true, /*secondaryActive=*/true);
	expect(!dmubOffFlags.dmubCmd && dmubOffFlags.suppressSinglePipeDet0 && dmubOffFlags.suppressSinglePipeFams2,
	       "explicit garnet-dmubcmd=0 overrides dmubCmd; active secondary suppresses single-pipe DET0/FAMS2");
}

void test_edid_scdc_mode_negotiation() {
	using namespace rdna4hdmiauto;

	// 1. 1080p60 HDMI 1.4 sink (no SCDC): negotiates 1920x1080@60 8-bit SDR TMDS.
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 1u);
		writeDtd(edid + 54u, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, true, true);
		fixChecksum(edid);
		std::vector<uint8_t> db;
		appendCtaVics(db, { 16u, 4u });
		appendHdmi14Vsdb(db, 60u); // 300 MHz
		initCtaExt(edid + 128u, db);

		ScdcProbe scdc {};
		scdc.attempted = true;
		scdc.readable = false;
		const auto m = probe_and_select_hdmi_mode(edid, sizeof(edid), scdc, true);
		expect(m.ok && m.reason == Reason::Ok && m.timing.width == 1920u && m.timing.height == 1080u &&
		       m.pixelClockKhz == 148500u && m.bpc == 8u && !m.hdrEnabled && !m.dscEnabled &&
		       m.isHdmiMode && !m.needsTmdsScrambling && !m.frlDowngraded && m.matchedAbi2Index == 2u,
		       "1080p60 HDMI 1.4 sink negotiates 8bpc SDR RGB 4:4:4 TMDS (ABI2 index 2)");
	}

	// 2. 1440p60 HDMI sink (241.5 MHz DTD + 1080p VIC): selects 1440p60 & verifies OTG register math.
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 1u);
		writeDtd(edid + 54u, 24150u, 2560u, 160u, 1440u, 41u, 48u, 32u, 3u, 5u, true, false);
		fixChecksum(edid);
		std::vector<uint8_t> db;
		appendCtaVics(db, { 16u });
		appendHdmi14Vsdb(db, 68u); // 340 MHz
		initCtaExt(edid + 128u, db);

		ScdcProbe scdc {};
		const auto m = probe_and_select_hdmi_mode(edid, sizeof(edid), scdc, true);
		expect(m.ok && m.timing.width == 2560u && m.timing.height == 1440u &&
		       m.pixelClockKhz == 241500u && m.bpc == 8u && !m.hdrEnabled && m.matchedAbi2Index == 1u,
		       "1440p60 HDMI sink negotiates 2560x1440@60 8bpc SDR TMDS (ABI2 index 1)");

		OtgTimingWords otg {};
		expect(otg_timing_from_mode(m.timing, &otg) &&
		       otg.hTotal == 2719u && otg.vTotal == 1480u &&
		       otg.hSyncA == (32u << 16) && otg.vSyncA == (5u << 16) &&
		       otg.hBlankStartEnd == ((112u << 16) | 2672u) &&
		       otg.vBlankStartEnd == ((38u << 16) | 1478u) &&
		       otg.hSyncPol == 0u && otg.vSyncPol == 1u && otg.hDiv2 == 1u,
		       "otg_timing_from_mode matches exact DCN 4.1 1440p60 register arithmetic");
	}

	// 3. 4K60 TMDS (594 MHz) + 4K120 FRL (1188 MHz) + 1080p60:
	//    - With SCDC version >= 1 -> allows 4K60 TMDS (594 MHz, scrambling=true), refuses 4K120 FRL.
	//    - Without readable SCDC -> caps at 340 MHz and falls back cleanly to 1080p60!
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 1u);
		writeDtd(edid + 54u, 59400u, 3840u, 560u, 2160u, 90u, 176u, 88u, 8u, 10u, true, true);
		fixChecksum(edid);
		std::vector<uint8_t> db;
		appendCtaVics(db, { 118u, 97u, 16u }); // 4K120 (1188 MHz), 4K60 (594 MHz), 1080p60 (148.5 MHz)
		appendHdmi14Vsdb(db, 60u);             // 300 MHz
		appendHfVsdb(db, 120u, true, 6u);      // 600 MHz TMDS + SCDC + 48G FRL
		initCtaExt(edid + 128u, db);

		ScdcProbe scdcOk { true, true, 1u, 0u, 0u };
		const auto m4k = probe_and_select_hdmi_mode(edid, sizeof(edid), scdcOk, /*preferAbi2Profile=*/false);
		expect(m4k.ok && m4k.timing.width == 3840u && m4k.timing.height == 2160u &&
		       m4k.pixelClockKhz == 594000u && m4k.needsTmdsScrambling && m4k.frlDowngraded &&
		       m4k.bpc == 8u && !m4k.hdrEnabled && !m4k.dscEnabled,
		       "HDMI 2.0/2.1 sink with live SCDC selects 4K60 TMDS (594 MHz, scrambling) and rejects 4K120 FRL");

		// With preferAbi2Profile=true, same 4K monitor selects its ABI2-compatible 1080p60 CTA VIC cleanly.
		const auto mAbi = probe_and_select_hdmi_mode(edid, sizeof(edid), scdcOk, /*preferAbi2Profile=*/true);
		expect(mAbi.ok && mAbi.timing.width == 1920u && mAbi.timing.height == 1080u &&
		       mAbi.matchedAbi2Index == 2u && mAbi.frlDowngraded,
		       "4K monitor with CTA VIC 16 cleanly selects ABI2-compatible 1080p60 when requested");

		// SCDC unreadable -> ceiling drops to 340 MHz -> 4K60 refused -> falls back to 1080p60.
		ScdcProbe scdcFail { true, false, 0u, 0u, 0u };
		const auto mFallback = probe_and_select_hdmi_mode(edid, sizeof(edid), scdcFail, false);
		expect(mFallback.ok && mFallback.tmdsCeilingKhz == kHdmi14TmdsCeilingKhz &&
		       mFallback.timing.width == 1920u && mFallback.timing.height == 1080u &&
		       !mFallback.needsTmdsScrambling,
		       "unreadable SCDC drops ceiling to 340 MHz and falls back cleanly from 4K60 to 1080p60");
	}

	// 4. FRL-only sink (only 4K120 VIC 118, no TMDS fallback) -> fails closed with FrlUnsupported.
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 1u);
		fixChecksum(edid);
		std::vector<uint8_t> db;
		appendCtaVics(db, { 118u }); // 1188 MHz only
		appendHfVsdb(db, 120u, true, 6u);
		initCtaExt(edid + 128u, db);

		ScdcProbe scdcOk { true, true, 1u, 0u, 0u };
		const auto m = probe_and_select_hdmi_mode(edid, sizeof(edid), scdcOk, false);
		expect(!m.ok && m.reason == Reason::FrlUnsupported,
		       "FRL-only sink with no <=600 MHz TMDS mode fails closed with FrlUnsupported");
	}

	// 5. DVI sink (no CTA block -> 165 MHz baseline): accepts 1080p60 (148.5 MHz), refuses 1440p60 (241.5 MHz).
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 0u);
		writeDtd(edid + 54u, 24150u, 2560u, 160u, 1440u, 41u, 48u, 32u, 3u, 5u, true, false);
		writeDtd(edid + 72u, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, true, true);
		fixChecksum(edid);

		ScdcProbe scdc {};
		const auto m = probe_and_select_hdmi_mode(edid, 128u, scdc, false);
		expect(m.ok && !m.isHdmiMode && m.tmdsCeilingKhz == kDviBaselineTmdsKhz &&
		       m.timing.width == 1920u && m.timing.height == 1080u,
		       "DVI sink caps at 165 MHz, skips 241.5 MHz 1440p, and selects 1080p60 DVI-TMDS");
	}

	// 6. Bad EDID (bad header, bad checksum, null, interlaced-only) fails closed cleanly.
	{
		uint8_t bad[256] {};
		ScdcProbe scdc {};
		expect(probe_and_select_hdmi_mode(nullptr, 256u, scdc).reason == Reason::BadEdid, "null EDID -> BadEdid");
		expect(probe_and_select_hdmi_mode(bad, 64u, scdc).reason == Reason::BadEdid, "truncated EDID -> BadEdid");

		initBaseEdid(bad, 0u);
		writeDtd(bad + 54u, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, true, true);
		fixChecksum(bad);
		bad[127] ^= 0x01u; // corrupt checksum
		expect(probe_and_select_hdmi_mode(bad, 128u, scdc).reason == Reason::BadEdid, "bad checksum -> BadEdid");

		// Interlaced-only EDID -> rejected -> NoSafeMode.
		initBaseEdid(bad, 0u);
		writeDtd(bad + 54u, 7425u, 1920u, 280u, 540u, 22u, 88u, 44u, 2u, 5u, true, true, /*interlaced=*/true);
		fixChecksum(bad);
		expect(probe_and_select_hdmi_mode(bad, 128u, scdc).reason == Reason::NoSafeMode,
		       "interlaced-only EDID fails closed with NoSafeMode");
	}

	// 7. 5K ultrawide (5120x1440@60Hz, 467.7 MHz TMDS w/ SCDC) and 144Hz HDMI (1920x1080@144Hz, 325.1 MHz):
	//    must NOT be rejected by an artificial 3840x2160 or 125 Hz ceiling.
	{
		// 5120x1440@60Hz CVT-RB via DisplayID 1.3 Type I DTD (5280 x 1481 x 59.98 Hz = 469.00 MHz).
		uint8_t edid[256] {};
		initBaseEdid(edid, 2u);
		fixChecksum(edid);
		// Build a 3-block EDID: block 0 base, block 1 CTA HF-VSDB (600 MHz + SCDC), block 2 DisplayID 5120x1440@60.
		uint8_t edid3[384] {};
		std::memcpy(edid3, edid, 128u);
		std::vector<uint8_t> db;
		appendHfVsdb(db, 120u, true, 0u); // 600 MHz TMDS + SCDC
		initCtaExt(edid3 + 128u, db);
		uint8_t *did = edid3 + 256u;
		did[0] = 0x70u; // DisplayID ext
		did[1] = 0x12u; // v1.2
		did[2] = 23u;   // payload len: 3-byte block hdr + 20-byte Type I timing
		did[3] = 0x00u;
		did[4] = 0x00u;
		did[5] = 0x03u; // Type I detailed timing tag
		did[6] = 0x00u;
		did[7] = 20u;
		uint8_t *t = did + 8u;
		// pclk in 10 kHz minus 1: 46900 - 1 = 46899 (0x00B733)
		const uint32_t pclkM1 = 46900u - 1u;
		t[0] = static_cast<uint8_t>(pclkM1 & 0xFFu);
		t[1] = static_cast<uint8_t>((pclkM1 >> 8) & 0xFFu);
		t[2] = static_cast<uint8_t>((pclkM1 >> 16) & 0xFFu);
		t[3] = 0x80u; // preferred
		auto put16 = [](uint8_t *p, uint16_t v) { p[0] = static_cast<uint8_t>(v & 0xFFu); p[1] = static_cast<uint8_t>(v >> 8); };
		put16(t + 4, 5120u - 1u);
		put16(t + 6, 160u - 1u);
		put16(t + 8, (48u - 1u) | 0x8000u);
		put16(t + 10, 32u - 1u);
		put16(t + 12, 1440u - 1u);
		put16(t + 14, 41u - 1u);
		put16(t + 16, 3u - 1u);
		put16(t + 18, 5u - 1u);
		uint32_t inner = 0u;
		for (size_t i = 1u; i < 28u; ++i) inner += did[i];
		did[28] = static_cast<uint8_t>(0u - inner);
		fixChecksum(did);

		ScdcProbe scdcOk { true, true, 1u, 0u, 0u };
		const auto m5k = probe_and_select_hdmi_mode(edid3, sizeof(edid3), scdcOk, false);
		expect(m5k.ok && m5k.timing.width == 5120u && m5k.timing.height == 1440u &&
		       m5k.pixelClockKhz == 469000u && m5k.needsTmdsScrambling,
		       "5K ultrawide (5120x1440@60Hz, 469 MHz TMDS w/ SCDC) is accepted without 3840x2160 cap");

		// 1920x1080@144Hz (325.08 MHz, 2080 x 1085? -> 2080 x 1119 x 144 Hz ~= 335.16 MHz <= 340 MHz)
		uint8_t edid144[256] {};
		initBaseEdid(edid144, 1u);
		// 2080 * 1119 * 144 = 335,162,880 Hz -> 33516 * 10 kHz
		writeDtd(edid144 + 54u, 33516u, 1920u, 160u, 1080u, 39u, 48u, 32u, 3u, 5u, true, true);
		fixChecksum(edid144);
		std::vector<uint8_t> db144;
		appendHdmi14Vsdb(db144, 68u); // 340 MHz
		initCtaExt(edid144 + 128u, db144);

		const auto m144 = probe_and_select_hdmi_mode(edid144, sizeof(edid144), ScdcProbe {}, false);
		expect(m144.ok && m144.timing.width == 1920u && m144.timing.height == 1080u &&
		       m144.timing.refreshMilliHz() >= 143000u && m144.timing.refreshMilliHz() <= 145000u,
		       "144Hz HDMI mode (1920x1080@144Hz, 335.16 MHz) is accepted without 125 Hz cap");

		// Generalized secondary candidate builder enumerates all non-primary ports (0..3), not just 2 fixed monitors.
		SecondaryRoute cands[4] {};
		const uint32_t nCands = build_secondary_routes(/*primaryOtg=*/1u, /*primaryDig=*/2u,
		                                               /*primaryLink=*/2u, /*primaryHpd=*/2u, cands);
		bool hasPort0 = false;
		for (uint32_t i = 0u; i < nCands; ++i) {
			expect(!route_conflicts_primary(cands[i], 1u, 2u, 2u, 2u),
			       "built secondary route never collides with primary");
			if (cands[i].dig == 0u) hasPort0 = true;
		}
		expect(nCands == 3u && hasPort0,
		       "build_secondary_routes enumerates all 3 non-primary DIG/HPD/DDC routes including DIG0");
	}
}

void test_route_isolation_and_dmub_builders() {
	using namespace rdna4hdmiauto;

	// Non-colliding route builds exact parameterized DMUB packets; colliding routes refused.
	SecondaryRoute sec { 2u, 3u, 3u, 3u, 3u, 3u, 2u };
	expect(!route_conflicts_primary(sec, /*priOtg=*/0u, /*priDig=*/1u, /*priLink=*/1u, /*priHpd=*/1u),
	       "OTG2/DIG3/PHYD/HPD3 does not collide with primary OTG0/DIG1/PHYB/HPD1");
	expect(route_conflicts_primary(sec, 2u, 1u, 1u, 1u), "shared OTG detected as primary collision");
	expect(route_conflicts_primary(sec, 0u, 3u, 1u, 1u), "shared DIG detected as primary collision");
	expect(route_conflicts_primary(sec, 0u, 1u, 3u, 1u), "shared link detected as primary collision");
	expect(route_conflicts_primary(sec, 0u, 1u, 1u, 3u), "shared HPD detected as primary collision");

	// Non-default topology: primary on OTG1/DIG0/PHY0/HPD0, secondary on OTG0/DIG2/PHY2/HPD2.
	SecondaryRoute altSec { 0u, 2u, 2u, 2u, 2u, 2u, 0u };
	expect(!route_conflicts_primary(altSec, 1u, 0u, 0u, 0u),
	       "arbitrary non-OTG0 primary topology allows secondary on OTG0");

	HdmiNegotiatedMode mode {};
	mode.ok = true;
	mode.pixelClockKhz = 241500u;
	mode.isHdmiMode = false; // DVI TMDS (mode 2)
	rdna4dpms::DmubCmd pclk {}, enc {}, xmit {};
	expect(build_hdmi_auto_dmub_bringup(sec, mode, &pclk, &enc, &xmit) &&
	       pclk.dw[0] == 0x10000280u && pclk.dw[1] == 0x0024D998u &&
	       pclk.dw[2] == 0x00022017u && pclk.dw[3] == 0x00000002u &&
	       enc.dw[0] == 0x0C000080u && enc.dw[1] == 0x04020F03u && enc.dw[2] == 0x00005E56u &&
	       xmit.dw[0] == 0x3C000180u && xmit.dw[1] == 0x04020103u &&
	       xmit.dw[2] == 0x00005E56u && xmit.dw[3] == 0x000C0804u,
	       "build_hdmi_auto_dmub_bringup generates exact 1440p60 DMUB commands with digFeSel=1<<dig");

	// Refuses >600 MHz FRL pixel clock.
	mode.pixelClockKhz = 1188000u;
	expect(!build_hdmi_auto_dmub_bringup(sec, mode, &pclk, &enc, &xmit),
	       "DMUB builder refuses unproven >600 MHz FRL clock");
}

void test_dynamic_crb_det_arbitration() {
	using namespace rdna4hdmiauto;

	// 1. Relaxed DET0 coexistence check accepts 0x303 AND expanded 0x909 within 21-seg budget.
	expect(det0_compatible_for_secondary(0x00000303u, 0x00040101u, 3u, 3u),
	       "UEFI DET0=3 + compbuf=1 + sec=3 fits 21-seg budget");
	expect(det0_compatible_for_secondary(0x00000909u, 0x00040101u, 3u, 3u),
	       "expanded DET0=9 + compbuf=1 + sec=3 (13 <= 21) accepted safely");
	expect(det0_compatible_for_secondary(0x00000D0Du, 0x00040505u, 3u, 3u),
	       "exact 21-seg boundary (5 + 13 + 3 = 21) accepted");
	expect(!det0_compatible_for_secondary(0x00000E0Eu, 0x00040505u, 3u, 3u),
	       "over-budget (5 + 14 + 3 = 22 > 21) rejected");
	expect(!det0_compatible_for_secondary(0x00000309u, 0x00040101u, 3u, 3u),
	       "in-flight DET transition (req != cur) rejected");
	expect(!det0_compatible_for_secondary(0x00000909u, 0x80040101u, 3u, 3u),
	       "COMPBUF CONFIG_ERROR bit 31 rejected");
	expect(!det0_compatible_for_secondary(0x00000202u, 0x00040101u, 3u, 3u),
	       "under-minimum primary DET (< explicit 3 segs) rejected");
	expect(det0_compatible_for_secondary(0x00000202u, 0x00041010u),
	       "default kMinPrimaryDetSegs=2 accepts 1080p DML2.1 primary DET0=2 with compbuf=16 + sec=3");
	expect(!det0_compatible_for_secondary(0x00000101u, 0x00040101u),
	       "primary DET0=1 below kMinPrimaryDetSegs=2 rejected");

	// 2. Arbitrate dual-pipe CRB on non-OTG0 topology (primary=1, secondary=3) and program live mock HW.
	{
		DualCrbRequest req {};
		req.primaryPipe = 1u;
		req.secondaryPipe = 3u;
		req.compbufSegs = 5u;
		req.primaryMinSegs = 6u;
		req.primaryPreferredSegs = 10u;
		req.secondaryMinSegs = 3u;
		req.secondaryPreferredSegs = 6u;
		const auto alloc = arbitrate_dual_display_crb(req);
		expect(alloc.ok && alloc.reason == Reason::Ok &&
		       alloc.plan.compbufSegs == 5u &&
		       alloc.plan.detSegs[0] == 0u && alloc.plan.detSegs[1] == 10u &&
		       alloc.plan.detSegs[2] == 0u && alloc.plan.detSegs[3] == 6u &&
		       alloc.suppressSinglePipeDet0 && alloc.suppressFams2,
		       "dynamic CRB arbitration partitions 21 segments across arbitrary primary=1 + secondary=3");

		MockCrbHw hw;
		hw.init(1u, 3u, 9u, 3u, 3u, /*activeOtg=*/1u);
		expect(rdna4det::can_coexist_with_secondary(hw.hw(), 1u, 3u, 3u, 6u),
		       "dcn41_det_pure::can_coexist_with_secondary validates live non-OTG0 primary");
		expect(rdna4det::program_multi_pipe_det(hw.hw(), alloc.plan) == rdna4det::kOk &&
		       hw.maxLiveSum <= rdna4det::kHardwareCrbBudgetSegs && hw.deniedWrites == 0u &&
		       hw.regs[rdna4det::kSeg2Det0Ctrl + 1u] == 0x00000A0Au &&
		       hw.regs[rdna4det::kSeg2Det0Ctrl + 3u] == 0x00000606u &&
		       hw.regs[rdna4det::kSeg2Det0Ctrl + 0u] == 0u &&
		       hw.regs[rdna4det::kSeg2Det0Ctrl + 2u] == 0u,
		       "program_multi_pipe_det commits dual-pipe plan without exceeding 21 segs or allowlist");
	}

	// 3. Primary starvation prevention: primaryMin=14 + compbuf=5 + secMin=3 = 22 > 21 -> fails closed!
	{
		DualCrbRequest starve {};
		starve.primaryPipe = 0u;
		starve.secondaryPipe = 2u;
		starve.compbufSegs = 5u;
		starve.primaryMinSegs = 14u;
		starve.primaryPreferredSegs = 16u;
		starve.secondaryMinSegs = 3u;
		starve.secondaryPreferredSegs = 3u;
		const auto alloc = arbitrate_dual_display_crb(starve);
		expect(!alloc.ok && alloc.reason == Reason::CrbBudgetInsufficient,
		       "CRB arbitration fails closed instead of starving primary DP below primaryMinSegs");
	}

	// 4. Primary/secondary pipe collision rejected.
	{
		DualCrbRequest col {};
		col.primaryPipe = 2u;
		col.secondaryPipe = 2u;
		expect(!arbitrate_dual_display_crb(col).ok &&
		       arbitrate_dual_display_crb(col).reason == Reason::PrimaryCollision,
		       "same primary and secondary pipe rejected as PrimaryCollision");
	}

	// 5. Primary 2:1 ODM topology decode and dual-DET CRB coexistence budget check.
	{
		const auto idTopo = decode_primary_pipe_topology(0u, 0u);
		expect(idTopo.primaryPipe == 0u && !idTopo.odmActive && idTopo.partnerPipe == 0xFFFFFFFFu,
		       "zero OPTC_DATA_SOURCE_SELECT decodes as 1:1 identity primary");

		const auto crossTopo = decode_primary_pipe_topology(2u, 0xFFF10000u);
		expect(crossTopo.primaryPipe == 1u && !crossTopo.odmActive,
		       "cross-mapped OTG2 -> HUBP1 decodes primaryPipe=1");

		const auto odmTopo = decode_primary_pipe_topology(0u, 1u | (0u << 16u) | (1u << 20u));
		expect(odmTopo.primaryPipe == 0u && odmTopo.odmActive && odmTopo.partnerPipe == 1u,
		       "live 2:1 ODM on OTG0 decodes primaryPipe=0 partnerPipe=1");

		uint32_t priCur = 0u, partnerCur = 0u;
		// compbuf=5 + pri=6 + partner=6 + sec=3 = 20 <= 21 -> fits!
		expect(primary_det_compatible_for_secondary(0x00000606u, true, 0x00000606u, 0x00040505u,
		                                            3u, 3u, &priCur, &partnerCur) &&
		       priCur == 6u && partnerCur == 6u,
		       "2:1 ODM primary (6+6) + compbuf(5) + secondary(3) = 20 <= 21 accepted");
		// compbuf=5 + pri=7 + partner=7 + sec=3 = 22 > 21 -> rejected fail-closed!
		expect(!primary_det_compatible_for_secondary(0x00000707u, true, 0x00000707u, 0x00040505u,
		                                             3u, 3u, &priCur, &partnerCur),
		       "2:1 ODM primary (7+7) + compbuf(5) + secondary(3) = 22 > 21 rejected");
		// Unstable partner DET (req != cur) -> rejected fail-closed!
		expect(!primary_det_compatible_for_secondary(0x00000606u, true, 0x00000306u, 0x00040505u, 3u, 3u),
		       "in-flight ODM partner DET transition rejected");
	}
}

void test_dpms_hpd_s3_state_machine_and_isolation() {
	using namespace rdna4hdmiauto;

	// 1. Default OFF: completely inert across boot, HPD, DPMS, S3.
	{
		DualDisplayStateMachine sm {};
		sm.init(false);
		expect(sm.state == DualDisplayState::Off && sm.reason == Reason::Disabled, "init(false) -> Off");
		expect(!sm.begin_boot_probe(true, true) && sm.state == DualDisplayState::Off, "boot probe inert when OFF");
		expect(sm.on_hpd_event(true, 1000u) == HpdAction::None && sm.state == DualDisplayState::Off, "HPD inert when OFF");
		expect(!sm.on_s3_suspend() && sm.on_s3_resume(true, 2000u) == HpdAction::None && sm.state == DualDisplayState::Off,
		       "S3 suspend/resume inert when OFF");
	}

	// 2. Parameterized HDMI auto DPMS admission policy.
	{
		SecondaryRoute sec { 2u, 3u, 3u, 3u, 3u, 3u, 2u };
		const auto hdmiOut = active_output_for_route(sec, true);
		const auto pOff = rdna4dpms::plan_hdmi_auto_dpms(true, hdmiOut, 0x00010001u, 241500u,
		                                                 true, true, /*wantOn=*/false, /*currentlyOff=*/false, 0u);
		expect(pOff.action == rdna4dpms::SecondaryDpmsAction::Off, "HDMI TMDS off admitted on non-primary OTG2");
		const auto pWake = rdna4dpms::plan_hdmi_auto_dpms(true, hdmiOut, 0x00010001u, 241500u,
		                                                  true, true, /*wantOn=*/true, /*currentlyOff=*/true, 0u);
		expect(pWake.action == rdna4dpms::SecondaryDpmsAction::Wake, "HDMI TMDS wake admitted on non-primary OTG2");
		const auto pFrl = rdna4dpms::plan_hdmi_auto_dpms(true, hdmiOut, 0x00010001u, 1188000u,
		                                                 true, true, false, false, 0u);
		expect(pFrl.action == rdna4dpms::SecondaryDpmsAction::Refuse, "unproven >600 MHz HDMI FRL refused by DPMS planner");
		const auto pPri = rdna4dpms::plan_hdmi_auto_dpms(true, hdmiOut, 0x00010001u, 241500u,
		                                                 true, true, false, false, /*primaryOtg=*/2u);
		expect(pPri.action == rdna4dpms::SecondaryDpmsAction::Refuse, "DPMS planner refuses touching active primary OTG");
	}

	// 3. Full lifecycle: boot unplugged -> debounced HPD plug -> Active -> DPMS off/on ->
	//    HPD unplug teardown -> replug recovery -> S3 suspend/resume.
	{
		DualDisplayStateMachine sm {};
		sm.init(true);
		expect(!sm.begin_boot_probe(true, /*hpdHigh=*/false) &&
		       sm.state == DualDisplayState::Unplugged && sm.reason == Reason::Unplugged,
		       "boot with HDMI unplugged stays Unplugged without faulting primary DP");

		// Hotplug in at t=1000 ms -> debounced 150 ms.
		expect(sm.on_hpd_event(true, 1000u) == HpdAction::ScheduleReprobe, "HPD high schedules debounced reprobe");
		expect(!sm.poll_reprobe_due(1149u), "reprobe does not fire before debounce deadline");
		expect(sm.poll_reprobe_due(1150u) && sm.state == DualDisplayState::Probing, "reprobe fires at debounce deadline");

		SecondaryRoute sec { 2u, 3u, 3u, 3u, 3u, 3u, 2u };
		HdmiNegotiatedMode okMode {};
		okMode.ok = true;
		okMode.reason = Reason::Ok;
		okMode.pixelClockKhz = 241500u;
		sm.complete_probe(sec, okMode, true, true);
		expect(sm.state == DualDisplayState::Active && sm.reason == Reason::Ok, "probe completes -> Active");

		// Redundant HPD high while already Active is a no-op (no glitch).
		expect(sm.on_hpd_event(true, 2000u) == HpdAction::None && sm.state == DualDisplayState::Active,
		       "spurious HPD high while Active is ignored cleanly");

		// Parameterized DPMS off -> on cycle.
		expect(sm.on_dpms_off() && sm.state == DualDisplayState::DpmsOff && sm.reason == Reason::DpmsOff,
		       "DPMS off transitions Active -> DpmsOff");
		expect(sm.on_dpms_on(true) && sm.state == DualDisplayState::Active && sm.reason == Reason::Ok,
		       "DPMS on transitions DpmsOff -> Active");

		// HPD unplug tears down cleanly -> Unplugged; replug recovers -> Active.
		expect(sm.on_hpd_event(false, 3000u) == HpdAction::Teardown &&
		       sm.state == DualDisplayState::Unplugged && sm.reason == Reason::Unplugged,
		       "HPD unplug from Active requests Teardown and transitions to Unplugged");
		expect(sm.on_hpd_event(true, 4000u) == HpdAction::ScheduleReprobe &&
		       sm.poll_reprobe_due(4150u),
		       "HPD replug triggers fresh debounced probe");
		sm.complete_probe(sec, okMode, true, true);
		expect(sm.state == DualDisplayState::Active, "HPD replug recovers cleanly to Active");

		// S3 suspend while Active -> returns true, blocks HPD/DPMS while asleep.
		expect(sm.on_s3_suspend() && sm.state == DualDisplayState::DpmsOff &&
		       sm.reason == Reason::S3Suspended && sm.s3Suspended,
		       "S3 suspend from Active requests HDMI teardown and enters S3Suspended");
		expect(sm.on_hpd_event(false, 5000u) == HpdAction::None && !sm.on_dpms_on(true),
		       "HPD and DPMS wake blocked while S3 suspended");

		// S3 resume with monitor still connected -> schedules reprobe -> re-arms Active.
		expect(sm.on_s3_resume(/*hpdHigh=*/true, 6000u) == HpdAction::ScheduleReprobe &&
		       !sm.s3Suspended && sm.poll_reprobe_due(6150u),
		       "S3 resume with HPD high schedules bounded re-probe");
		sm.complete_probe(sec, okMode, true, true);
		expect(sm.state == DualDisplayState::Active, "S3 resume re-arms HDMI cleanly");

		// S3 suspend -> resume with monitor unplugged during sleep -> Unplugged (no fault).
		expect(sm.on_s3_suspend(), "second S3 suspend succeeds");
		expect(sm.on_s3_resume(/*hpdHigh=*/false, 7000u) == HpdAction::None &&
		       sm.state == DualDisplayState::Unplugged && sm.reason == Reason::Unplugged,
		       "S3 resume with HDMI unplugged transitions cleanly to Unplugged");
	}

	// 4. Primary DP isolation across EVERY secondary failure path + bounded failure cap.
	{
		const Reason failures[] = {
			Reason::BadEdid, Reason::NoSafeMode, Reason::FrlUnsupported,
			Reason::CrbBudgetInsufficient, Reason::PrimaryCollision,
			Reason::DmubFailed, Reason::PipeBringupFailed, Reason::NubPublishFailed,
		};
		for (Reason r : failures) {
			DualDisplayStateMachine sm {};
			sm.init(true);
			expect(sm.begin_boot_probe(true, true), "boot probe enters Probing");
			HdmiNegotiatedMode badMode {};
			badMode.ok = false;
			badMode.reason = r;
			sm.complete_probe({}, badMode, false, false, r);
			expect(sm.state == DualDisplayState::Faulted && sm.reason == r,
			       "secondary failure isolates cleanly in Faulted with exact reason");
		}

		// Failure storm cap: after maxConsecutiveFailures (3), HPD high stops retrying until unplug.
		DualDisplayStateMachine sm {};
		sm.init(true);
		for (uint32_t i = 0u; i < kDefaultMaxFailures; ++i) {
			expect(sm.on_hpd_event(true, 1000u * (i + 1u)) == HpdAction::ScheduleReprobe, "retry under cap");
			expect(sm.poll_reprobe_due(1000u * (i + 1u) + 200u), "reprobe due");
			sm.complete_probe({}, {}, false, false, Reason::DmubFailed);
		}
		expect(sm.consecutiveFailures == kDefaultMaxFailures &&
		       sm.on_hpd_event(true, 9000u) == HpdAction::None,
		       "consecutive failure cap suppresses infinite retry storm");
		expect(sm.on_hpd_event(false, 9500u) == HpdAction::None && sm.consecutiveFailures == 0u &&
		       sm.on_hpd_event(true, 10000u) == HpdAction::ScheduleReprobe,
		       "physical unplug resets failure counter so new monitor can probe cleanly");
	}

	// 5. Distinct state and reason tokens for IORegistry telemetry.
	{
		std::set<std::string> states;
		for (uint8_t s = 0u; s <= static_cast<uint8_t>(DualDisplayState::Faulted); ++s) {
			const char *n = state_name(static_cast<DualDisplayState>(s));
			expect(n && n[0] != '\0' && std::strcmp(n, "unknown") != 0, "valid state name");
			states.insert(n);
		}
		expect(states.size() == 6u, "all 6 DualDisplayState names are distinct");

		std::set<std::string> reasons;
		for (uint8_t r = 0u; r <= static_cast<uint8_t>(Reason::Busy); ++r) {
			const char *n = reason_name(static_cast<Reason>(r));
			expect(n && n[0] != '\0' && std::strcmp(n, "unknown") != 0, "valid reason name");
			reasons.insert(n);
		}
		expect(reasons.size() == 15u, "all 15 Reason names are distinct");
	}

	// 6. K-P1-8: Live primary timing normalization + nubOk=false fail-closed state transition.
	{
		const auto hdmi4k = normalize_primary_live_timing(
		    /*isDp=*/false, 3840u, 2160u, 4400u, 2250u, 594000000ULL, 8u);
		expect(hdmi4k.fromHardware && !hdmi4k.isDp &&
		       hdmi4k.width == 3840u && hdmi4k.height == 2160u &&
		       hdmi4k.hTotal == 4400u && hdmi4k.vTotal == 2250u &&
		       hdmi4k.pixelClockKhz == 594000u && hdmi4k.bpc == 8u,
		       "K-P1-8: 4K60 HDMI-primary live timing populates reqs[0] accurately");

		const auto uwDp = normalize_primary_live_timing(
		    /*isDp=*/true, 3440u, 1440u, 3600u, 1481u, 319750000ULL, 10u);
		expect(uwDp.fromHardware && uwDp.isDp &&
		       uwDp.width == 3440u && uwDp.height == 1440u &&
		       uwDp.pixelClockKhz == 319750u && uwDp.bpc == 10u,
		       "K-P1-8: ultrawide 3440x1440 10-bpc DP-primary live timing preserved");

		const auto fallback = normalize_primary_live_timing(true, 0u, 0u, 0u, 0u, 0ULL, 0u);
		expect(!fallback.fromHardware && fallback.width == 1920u && fallback.height == 1080u &&
		       fallback.pixelClockKhz == 148500u && fallback.bpc == 8u,
		       "K-P1-8: unreadable primary OTG falls back safely to 1080p60");

		DualDisplayStateMachine sm {};
		sm.init(true);
		HdmiNegotiatedMode okMode {};
		okMode.ok = true;
		okMode.reason = Reason::Ok;
		SecondaryRoute rt {};
		sm.complete_probe(rt, okMode, /*hwBringupOk=*/true, /*nubOk=*/false, Reason::NubPublishFailed);
		expect(sm.state == DualDisplayState::Faulted && sm.reason == Reason::NubPublishFailed,
		       "K-P1-8: hwBringupOk=true with nubOk=false never falsely reports Active");
	}
}

struct MockSecDpHw {
	static constexpr uint32_t kSegBases[5] = {
		0x00000012u, 0x000000c0u, 0x000034c0u, 0x00009000u, 0x02403c00u
	};
	std::unordered_map<uint64_t, uint32_t> regs;
	uint8_t dpcdMem[0x700] {};
	uint32_t auxInst = 2u;
	uint32_t hpdInst = 2u;
	uint32_t digInst = 2u;
	uint32_t linkInst = 2u;
	uint32_t otgInst = 2u;
	uint8_t cmdBuf[32] {};
	uint32_t cmdPos = 0u;
	uint8_t replyBuf[32] {};
	uint32_t replyLen = 0u;
	uint32_t replyPos = 0u;
	uint32_t deniedWrites = 0u;
	uint32_t phyEnableCalls = 0u;
	uint32_t phyDisableCalls = 0u;
	uint32_t dmubEncCalls = 0u;
	uint32_t raiseClockCalls = 0u;
	uint32_t lastDispClkKhz = 0u;
	uint32_t lastDppClkKhz = 0u;
	uint32_t lastDmubEncDw[4] {};
	bool digBeReadyBeforeFirstPhyEnable = false;
	bool dmubEncBeforeFirstPhyEnable = false;
	bool otgMasterReadyBeforeFifoReset = false;
	bool failRaiseClocks = false;
	bool failDomainPg = false;
	uint64_t faultAt = UINT64_MAX;
	bool faulted = false;
	bool lateAccess = false;
	bool missingRoot = false;
	bool failDmubEnc = false;
	bool failOptcClkOn = false;
	bool failOtgClkOn = false;
	bool failOtgMasterEn = false;
	bool failDigFifoReset = false;
	bool failUnblank = false;
	bool failAux = false;
	uint8_t failRateAbove = 0u;

	static uint64_t key(uint32_t seg, uint32_t off) {
		return (static_cast<uint64_t>(seg) << 32) | off;
	}
	static bool allowed(uint32_t seg, uint32_t off) {
		if (seg >= 5u) return false;
		const uint32_t absDw = kSegBases[seg] + off;
		for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i)
			if (absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi) return false;
		for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i)
			if (absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi) return false;
		for (uint32_t i = 0u; i < DCN41_ALLOW_RANGE_COUNT; ++i)
			if (absDw >= dcn41_allow_ranges[i].abs_lo && absDw <= dcn41_allow_ranges[i].abs_hi) return true;
		return false;
	}
	void init(uint32_t aux, uint32_t hpd, uint32_t dig, uint32_t link = UINT32_MAX, uint32_t otg = UINT32_MAX) {
		regs.clear();
		std::memset(dpcdMem, 0, sizeof(dpcdMem));
		std::memset(lastDmubEncDw, 0, sizeof(lastDmubEncDw));
		auxInst = aux;
		hpdInst = hpd;
		digInst = dig;
		linkInst = (link == UINT32_MAX) ? dig : link;
		otgInst = (otg == UINT32_MAX) ? dig : otg;
		cmdPos = replyLen = replyPos = 0u;
		deniedWrites = phyEnableCalls = phyDisableCalls = dmubEncCalls = raiseClockCalls = 0u;
		lastDispClkKhz = lastDppClkKhz = 0u;
		digBeReadyBeforeFirstPhyEnable = false;
		dmubEncBeforeFirstPhyEnable = false;
		otgMasterReadyBeforeFifoReset = false;
		failRaiseClocks = failDomainPg = failDmubEnc = false;
		failOptcClkOn = failOtgClkOn = failOtgMasterEn = failDigFifoReset = failUnblank = failAux = false;
		failRateAbove = 0u;
		dpcdMem[0x202] = 0x77u; // lane 0+1 CR+EQ+SYM
		dpcdMem[0x203] = 0x77u; // lane 2+3 CR+EQ+SYM
		dpcdMem[0x204] = 0x01u; // INTERLANE_ALIGN_DONE
		regs[key(2u, rdna4aux::kHpdStatus0 + hpdInst * rdna4aux::kHpdStride)] = 0x12u;
		regs[key(2u, rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegControl))] = 1u | (hpdInst << 20);
		regs[key(2u, rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegArb))] = 0u;
		regs[key(2u, rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwCntl))] = 0u;
		regs[key(2u, rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwStat))] = 0u;
	}
	uint32_t rd(uint32_t seg, uint32_t off) {
		if (faulted) lateAccess = true;
		if (key(seg, off) == faultAt) {
			faulted = true;
			return UINT32_MAX;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Dig0BeClkCntl + linkInst * rdna4modeset::kSeg2DigStride) {
			const uint32_t roots = (1u << (18u + linkInst)) | (1u << (24u + digInst));
			const bool symOnPhyBeforePll = ((regs[key(1u, 0xa0u + linkInst)] & 1u) != 0u) &&
			                               (phyEnableCalls == 0u);
			missingRoot |= (regs[key(1u, 0x69u)] & roots) != roots || symOnPhyBeforePll;
		}
		if (seg == 2u && off == rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwData)) {
			const uint8_t b = (replyPos < replyLen) ? replyBuf[replyPos++] : 0u;
			return static_cast<uint32_t>(b) << 8;
		}
		auto it = regs.find(key(seg, off));
		return (it != regs.end()) ? it->second : 0u;
	}
	bool wr(uint32_t seg, uint32_t off, uint32_t val) {
		if (faulted) lateAccess = true;
		if (seg == 2u && off == rdna4hdmiauto::kSeg2Domain0PgConfig + otgInst * 2u)
			missingRoot |= !(regs[key(1u, 0xa9u)] & (1u << otgInst));
		if (!allowed(seg, off)) {
			++deniedWrites;
			return false;
		}
		if (seg == 2u && off == rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegArb)) {
			uint32_t next = val & ~0xcu;
			if ((val & 0x10000u) != 0u) next |= 0x4u;
			regs[key(seg, off)] = next;
			return true;
		}
		if (seg == 2u && off == rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegIntAck)) {
			if ((val & 2u) != 0u) {
				regs[key(2u, rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwStat))] = 0u;
			}
			return true;
		}
		if (seg == 2u && off == rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwData)) {
			if ((val & 1u) != 0u) {
				if ((val & 0x80000000u) != 0u) replyPos = 0u;
			} else {
				if ((val & 0x80000000u) != 0u) cmdPos = 0u;
				if (cmdPos < sizeof(cmdBuf)) cmdBuf[cmdPos++] = static_cast<uint8_t>((val >> 8) & 0xFFu);
			}
			return true;
		}
		if (seg == 2u && off == rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwCntl)) {
			if ((val & 1u) != 0u && cmdPos >= 4u) {
				if (failAux) {
					// Simulate AUX timeout / error so dpcdRead returns false.
					replyLen = 0u;
					replyPos = 0u;
					regs[key(2u, rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwStat))] = 1u | (1u << 2);
					regs[key(seg, off)] = val & ~1u;
					return true;
				}
				const uint8_t act = static_cast<uint8_t>(cmdBuf[0] & 0xF0u);
				const uint32_t addr = (static_cast<uint32_t>(cmdBuf[0] & 0x0Fu) << 16) |
				                      (static_cast<uint32_t>(cmdBuf[1]) << 8) | cmdBuf[2];
				const uint32_t len = static_cast<uint32_t>(cmdBuf[3]) + 1u;
				replyBuf[0] = 0u; // ACK
				replyLen = 1u;
				if ((act & 0x10u) != 0u) { // read (0x90)
					const bool rateFail = (failRateAbove != 0u && dpcdMem[0x100] > failRateAbove);
					for (uint32_t i = 0u; i < len && (addr + i) < sizeof(dpcdMem); ++i) {
						const uint32_t a = addr + i;
						replyBuf[1u + i] = (rateFail && a >= 0x202u && a <= 0x204u) ? 0u : dpcdMem[a];
					}
					replyLen = 1u + len;
				} else { // write (0x80)
					for (uint32_t i = 0u; i < len && (4u + i) < cmdPos && (addr + i) < sizeof(dpcdMem); ++i) {
						dpcdMem[addr + i] = cmdBuf[4u + i];
					}
				}
				replyPos = 0u;
				regs[key(2u, rdna4aux::auxReg(auxInst, rdna4aux::kAuxRegSwStat))] =
				    1u | ((replyLen & 0x1Fu) << 24);
			}
			regs[key(seg, off)] = val & ~1u;
			return true;
		}
		if (seg == 2u && off == rdna4hdmiauto::kSeg2Domain0PgConfig + otgInst * 2u) {
			regs[key(seg, off)] = val;
			if (!failDomainPg && (val & 1u) != 0u && (val & (1u << 8)) == 0u) {
				regs[key(2u, rdna4hdmiauto::kSeg2Domain0PgStatus + otgInst * 2u)] = 0u;
			}
			return true;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2OptcInClkCtrl + otgInst * rdna4modeset::kSeg2OdmStride) {
			uint32_t next = val & ~4u;
			if ((val & 3u) == 3u && !failOptcClkOn) next |= 4u;
			regs[key(seg, off)] = next;
			return true;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Otg0ClkCtrl + otgInst * rdna4modeset::kSeg2OtgStride) {
			uint32_t next = val & ~(1u << 8);
			if ((val & 3u) == 3u && !failOtgClkOn) next |= (1u << 8);
			regs[key(seg, off)] = next;
			return true;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Otg0Control + otgInst * rdna4modeset::kSeg2OtgStride) {
			uint32_t next = val & ~(1u << 16);
			if ((val & 1u) != 0u && !failOtgMasterEn) next |= (1u << 16);
			regs[key(seg, off)] = next;
			return true;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Dp0VidStreamCntl + digInst * rdna4modeset::kSeg2DigStride) {
			uint32_t next = val & ~(1u << 16);
			if ((val & 1u) != 0u && !failUnblank) next |= (1u << 16);
			regs[key(seg, off)] = next;
			return true;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Dig0FifoCtrl0 + digInst * rdna4modeset::kSeg2DigStride) {
			if ((val & 2u) != 0u) {
				const uint32_t oc = rd(2u, rdna4modeset::kSeg2Otg0Control + otgInst * rdna4modeset::kSeg2OtgStride);
				if ((oc & (1u << 16)) != 0u) otgMasterReadyBeforeFifoReset = true;
			}
			uint32_t next = val & ~(1u << 20);
			if ((val & 2u) != 0u && !failDigFifoReset) next |= (1u << 20);
			regs[key(seg, off)] = next;
			return true;
		}
		regs[key(seg, off)] = val;
		return true;
	}
	rdna4modeset::Hw makeHw() {
		rdna4modeset::Hw hw {};
		hw.cookie = this;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			return static_cast<MockSecDpHw *>(c)->rd(seg, off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			return static_cast<MockSecDpHw *>(c)->wr(seg, off, val);
		};
		hw.raiseClocks = [](void *c, uint32_t dispKhz, uint32_t dppKhz) -> bool {
			auto *m = static_cast<MockSecDpHw *>(c);
			++m->raiseClockCalls;
			m->lastDispClkKhz = dispKhz;
			m->lastDppClkKhz = dppKhz;
			return !m->failRaiseClocks;
		};
		hw.phyControl = [](void *c, uint32_t action, uint8_t, uint8_t, uint8_t, uint8_t) -> bool {
			auto *m = static_cast<MockSecDpHw *>(c);
			if (action == 1u) {
				if (m->phyEnableCalls == 0u) {
					const uint32_t be = m->linkInst * rdna4modeset::kSeg2DigStride;
					const uint32_t beClk = m->rd(2u, rdna4modeset::kSeg2Dig0BeClkCntl + be);
					const uint32_t beEn = m->rd(2u, rdna4modeset::kSeg2Dig0BeEnCntl + be);
					const uint32_t beCntl = m->rd(2u, rdna4modeset::kSeg2Dig0BeCntl + be);
					const uint32_t symLink = m->rd(1u, rdna4modeset::kSeg1SymClkAClkEn + m->linkInst);
					m->digBeReadyBeforeFirstPhyEnable =
					    ((beClk & 0x17u) == 0x10u) && ((beEn & 1u) == 1u) &&
					    ((beCntl & 7u) == 0u) && (((beCntl >> 28) & 7u) == m->hpdInst) &&
					    ((beCntl & (0x100u << m->digInst)) != 0u) &&
					    ((symLink & 1u) == 0u);
					m->dmubEncBeforeFirstPhyEnable = (m->dmubEncCalls >= 1u);
				}
				++m->phyEnableCalls;
			} else if (action == 2u) {
				++m->phyDisableCalls;
			}
			return true;
		};
		hw.dmubSubmit = [](void *c, const uint32_t cmd[16]) -> bool {
			auto *m = static_cast<MockSecDpHw *>(c);
			if (cmd && cmd[0] == rdna4dpms::kDmubHdrDigEnc) {
				++m->dmubEncCalls;
				for (uint32_t i = 0u; i < 4u; ++i) m->lastDmubEncDw[i] = cmd[i];
				return !m->failDmubEnc;
			}
			return true;
		};
		hw.nowUs = [](void *) -> uint64_t { return 1000ULL; };
		hw.delayUs = [](void *, uint32_t) {};
		hw.auxIo = rdna4aux::Io {
			this,
			[](void *c, uint32_t off) -> uint32_t { return static_cast<MockSecDpHw *>(c)->rd(2u, off); },
			[](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockSecDpHw *>(c)->wr(2u, off, val); },
			[](void *) -> uint64_t { return 1000ULL; },
			[](void *, uint32_t) {},
		};
		return hw;
	}
};

void test_atombios_routing_dp_and_frl_budget() {
	using namespace rdna4hdmiauto;

	// 1. Navi 48 2xDP (13500 Mbps) + 2xHDMI (12000 Mbps) AtomBIOS topology.
	{
		rdna4atom::DisplayTopology topo {};
		topo.valid = true;
		topo.hasGpioLut = true;
		topo.count = 4u;
		topo.dpCount = 2u;
		topo.hdmiCount = 2u;
		topo.connectors[0].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[0].dig = 0u; topo.connectors[0].phy = 0u;
		topo.connectors[0].ddcLine = 0u; topo.connectors[0].hpdIndex = 0u;
		topo.connectors[0].maxLinkRateMbps = 13500u;

		topo.connectors[1].kind = rdna4atom::ConnectorKind::Hdmi;
		topo.connectors[1].dig = 1u; topo.connectors[1].phy = 1u;
		topo.connectors[1].ddcLine = 1u; topo.connectors[1].hpdIndex = 1u;
		topo.connectors[1].maxLinkRateMbps = 12000u;

		topo.connectors[2].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[2].dig = 2u; topo.connectors[2].phy = 2u;
		topo.connectors[2].ddcLine = 2u; topo.connectors[2].hpdIndex = 2u;
		topo.connectors[2].maxLinkRateMbps = 13500u;

		topo.connectors[3].kind = rdna4atom::ConnectorKind::Hdmi;
		topo.connectors[3].dig = 3u; topo.connectors[3].phy = 3u;
		topo.connectors[3].ddcLine = 3u; topo.connectors[3].hpdIndex = 3u;
		topo.connectors[3].maxLinkRateMbps = 12000u;

		SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t n = build_secondary_routes_from_topology(&topo, 0u, 0u, 0u, 0u, routes);
		expect(n == 3u, "Navi 48 2xDP+2xHDMI topology yields 3 secondary routes");
		expect(routes[0].fromAtomBios && !routes[0].isDp && routes[0].dig == 1u && routes[0].otg == 1u &&
		       routes[0].ddcLine == 1u && routes[0].hpd == 1u && routes[0].maxLinkRateMbps == 12000u,
		       "route[0] maps HDMI DIG1/DDC1/HPD1 -> OTG1");
		expect(routes[1].fromAtomBios && routes[1].isDp && routes[1].dig == 2u && routes[1].otg == 2u &&
		       routes[1].auxLine == 2u && routes[1].hpd == 2u && routes[1].maxLinkRateMbps == 13500u,
		       "route[1] maps secondary DP DIG2/AUX2/HPD2 -> OTG2");
		expect(routes[2].fromAtomBios && !routes[2].isDp && routes[2].dig == 3u && routes[2].otg == 3u &&
		       routes[2].ddcLine == 3u && routes[2].hpd == 3u && routes[2].maxLinkRateMbps == 12000u,
		       "route[2] maps HDMI DIG3/DDC3/HPD3 -> OTG3");

		const auto dpOut = active_output_for_route(routes[1], false);
		expect(dpOut.found && dpOut.isDp && dpOut.auxValid && dpOut.aux == 2u &&
		       dpOut.digMode == rdna4dpms::kDigModeDp,
		       "active_output_for_route populates DP AUX fields for secondary DP");
	}

	// 2. Navi 44 1xDP + 2xHDMI with non-identity DDC/HPD/PHY remapping.
	{
		rdna4atom::DisplayTopology topo {};
		topo.valid = true;
		topo.hasGpioLut = true;
		topo.count = 3u;
		topo.dpCount = 1u;
		topo.hdmiCount = 2u;
		topo.connectors[0].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[0].dig = 0u; topo.connectors[0].phy = 0u;
		topo.connectors[0].ddcLine = 2u; topo.connectors[0].hpdIndex = 0u;

		topo.connectors[1].kind = rdna4atom::ConnectorKind::Hdmi;
		topo.connectors[1].dig = 2u; topo.connectors[1].phy = 2u;
		topo.connectors[1].ddcLine = 0u; topo.connectors[1].hpdIndex = 3u;

		topo.connectors[2].kind = rdna4atom::ConnectorKind::Hdmi;
		topo.connectors[2].dig = 1u; topo.connectors[2].phy = 1u;
		topo.connectors[2].ddcLine = 3u; topo.connectors[2].hpdIndex = 1u;

		SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t n = build_secondary_routes_from_topology(&topo, 0u, 0u, 0u, 0u, routes);
		expect(n == 2u, "Navi 44 1xDP+2xHDMI yields 2 secondary HDMI routes");
		expect(routes[0].dig == 2u && routes[0].ddcLine == 0u && routes[0].hpd == 3u && routes[0].fromAtomBios,
		       "non-identity HDMI routing DIG2 -> DDC0/HPD3 preserved");
		expect(routes[1].dig == 1u && routes[1].ddcLine == 3u && routes[1].hpd == 1u && routes[1].fromAtomBios,
		       "non-identity HDMI routing DIG1 -> DDC3/HPD1 preserved");
	}

	// 3. Fallback when AtomBIOS topology is absent or invalid.
	{
		SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t n = build_secondary_routes_from_topology(nullptr, 0u, 0u, 0u, 0u, routes);
		expect(n == 3u && !routes[0].fromAtomBios && !routes[0].isDp,
		       "null AtomBIOS topology falls back cleanly to conservative probe");
	}

	// 4. Single HDMI FRL encoder budget (max_num_hdmi_frl_outputs = 1).
	{
		rdna4atom::FrlEncoderBudget b1 {};
		expect(allow_secondary_hdmi_frl(b1, /*primaryIsHdmiFrl=*/false, 0u, 1u, /*frlOptIn=*/true),
		       "first HDMI output acquires sole FRL encoder when primary is DP");
		expect(!allow_secondary_hdmi_frl(b1, /*primaryIsHdmiFrl=*/false, 0u, 3u, /*frlOptIn=*/true),
		       "second simultaneous HDMI output cannot claim a second FRL encoder");

		rdna4atom::FrlEncoderBudget b2 {};
		expect(!allow_secondary_hdmi_frl(b2, /*primaryIsHdmiFrl=*/true, 1u, 3u, /*frlOptIn=*/true),
		       "secondary HDMI drops to TMDS when primary already holds the sole FRL encoder");

		rdna4atom::FrlEncoderBudget b3 {};
		expect(!allow_secondary_hdmi_frl(b3, /*primaryIsHdmiFrl=*/false, 0u, 1u, /*frlOptIn=*/false),
		       "secondary HDMI stays TMDS when FRL opt-in is off");

		const uint32_t none[2] = { 0xFFFFFFFFu, 0xFFFFFFFFu };
		const uint32_t one[2] = { 0xFFFFFFFFu, 3u };
		expect(hdmi_frl_free_for(1u, none, 2u), "a mode change may use FRL when no display runs it");
		expect(hdmi_frl_free_for(3u, one, 2u), "the display that runs FRL may keep it");
		expect(!hdmi_frl_free_for(1u, one, 2u), "another display running FRL leaves only TMDS");

		expect(hdmi_frl_free_for_masks(1u, 0xFFFFFFFFu, 0u),
		       "mask arbitration allows FRL when no head holds the FRL encoder");
		expect(hdmi_frl_free_for_masks(2u, 2u, 0u),
		       "mask arbitration allows primary FRL head to keep FRL on its own DIG");
		expect(!hdmi_frl_free_for_masks(1u, 2u, 0u),
		       "mask arbitration blocks secondary DIG when primary holds FRL");
		expect(hdmi_frl_free_for_masks(3u, 0xFFFFFFFFu, (1u << 3u)),
		       "mask arbitration allows secondary FRL head to keep FRL on its own DIG");
		expect(!hdmi_frl_free_for_masks(1u, 0xFFFFFFFFu, (1u << 3u)),
		       "mask arbitration blocks other DIG when secondary mask holds FRL");
		expect(!hdmi_frl_free_for_masks(4u, 0xFFFFFFFFu, 0u),
		       "mask arbitration rejects out-of-range DIG");
	}

	// 5. Secondary DP mode negotiation + board maxLinkRateMbps cap.
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 0u);
		// 2560x1440@60 (241.5 MHz)
		writeDtd(edid + 54u, 24150u, 2560u, 160u, 1440u, 41u, 48u, 32u, 3u, 5u, true, false);
		// 1920x1080@60 (148.5 MHz)
		writeDtd(edid + 72u, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, true, true);
		fixChecksum(edid);

		rdna4aux::DpcdCaps dpcd {};
		dpcd.valid = true;
		dpcd.dpcdRev = 0x14u;
		dpcd.maxLinkRate = 0x1eu; // HBR3
		dpcd.maxLaneCount = 4u;
		dpcd.enhancedFraming = true;
		dpcd.tps3Supported = true;
		dpcd.tps4Supported = true;

		const auto m1 = probe_and_select_dp_mode(edid, 128u, dpcd, 13500u);
		expect(m1.ok && m1.isDp && m1.timing.width == 2560u && m1.timing.height == 1440u &&
		       m1.bpc == 8u && !m1.dscEnabled && m1.dpLinkRate == 0x0au && m1.dpLanes == 4u,
		       "secondary DP negotiates 1440p60 8bpc SDR at minimum sufficient HBR1 4-lane rate");

		// Cap to RBR (1620 Mbps) via AtomBIOS maxLinkRateMbps -> 1440p60 doesn't fit RBR 4-lane, selects 1080p60.
		const auto m2 = probe_and_select_dp_mode(edid, 128u, dpcd, 1620u);
		expect(m2.ok && m2.isDp && m2.timing.width == 1920u && m2.timing.height == 1080u &&
		       m2.dpLinkRate == 0x06u,
		       "AtomBIOS maxLinkRateMbps cap downgrades secondary DP mode cleanly to RBR 1080p60");

		// 6. Cold-start secondary DP link bringup on mock hardware with allowlist enforcement.
		MockSecDpHw mock;
		mock.init(/*aux=*/2u, /*hpd=*/2u, /*dig=*/2u);
		const rdna4modeset::Hw hw = mock.makeHw();

		SecondaryRoute dpSec {};
		dpSec.otg = 2u; dpSec.dig = 2u; dpSec.link = 2u; dpSec.pll = 2u;
		dpSec.hpd = 2u; dpSec.ddcLine = 2u; dpSec.isDp = true; dpSec.auxLine = 2u;
		dpSec.fromAtomBios = true;

		uint8_t trainedRate = 0u;
		SecondaryDpBringupDiag diag {};
		const bool dpOk = bringup_secondary_dp_link(hw, dpSec, dpcd, m1, kDefaultDprefClkHz, &trainedRate, &diag);
		expect(dpOk && diag.stage == SecondaryDpFailStage::None && trainedRate == 0x0au &&
		       mock.deniedWrites == 0u && mock.phyEnableCalls >= 1u &&
		       mock.raiseClockCalls == 1u && mock.digBeReadyBeforeFirstPhyEnable &&
		       mock.dmubEncBeforeFirstPhyEnable && mock.otgMasterReadyBeforeFifoReset,
		       "secondary DP cold-start bringup sequences clocks/DIG-BE/DMUB/training/OTG/FIFO cleanly");
		expect((mock.regs[MockSecDpHw::key(1u, rdna4modeset::kSeg1Otg0PixRateCntl + 2u * 4u)] & 0x1090u) == 0x1090u,
		       "secondary DP enables DP_DTO pixel clock mode on OTG2");
		expect((mock.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Otg0Control + 2u * rdna4modeset::kSeg2OtgStride)] & 0x10001u) == 0x10001u,
		       "secondary DP starts OTG2 MASTER_EN and verifies CURRENT_MASTER_EN_STATE");

		// 6b. 10-bpc DP secondary mode (2560x1600@60Hz, 293.76 MHz -> 8.81 Gbps) must NOT downgrade to HBR1 (8.64 Gbps).
		{
			MockSecDpHw mock10;
			mock10.init(/*aux=*/2u, /*hpd=*/2u, /*dig=*/2u);
			mock10.failRateAbove = 0x0au; // force downgrade attempt from HBR2 -> HBR1
			HdmiNegotiatedMode m10 = m1;
			m10.timing.width = 2560u;
			m10.timing.height = 1600u;
			m10.timing.hBlank = 160u;
			m10.timing.vBlank = 52u;
			m10.timing.pixelClockHz = 293760000ULL;
			m10.pixelClockKhz = 293760u;
			m10.bpc = 10u;
			m10.dpLinkRate = 0x14u;
			m10.dpLanes = 4u;
			uint8_t rate10 = 0u;
			SecondaryDpBringupDiag diag10 {};
			expect(!bringup_secondary_dp_link(mock10.makeHw(), dpSec, dpcd, m10, kDefaultDprefClkHz, &rate10, &diag10) &&
			       diag10.stage == SecondaryDpFailStage::LinkTrain,
			       "10-bpc 2560x1600@60Hz refuses HBR1 downgrade that would under-provision link bandwidth");
			mock10.failRateAbove = 0x14u;
			expect(bringup_secondary_dp_link(mock10.makeHw(), dpSec, dpcd, m10, kDefaultDprefClkHz, &rate10, &diag10) &&
			       rate10 == 0x14u,
			       "10-bpc 2560x1600@60Hz trains cleanly at HBR2");
		}

		// Failure path: stream unblank timeout reports stage + cleans up PHY and all OTG2/DIG2/DCCG regs.
		mock.failUnblank = true;
		const uint32_t disBefore = mock.phyDisableCalls;
		const bool dpFail = bringup_secondary_dp_link(hw, dpSec, dpcd, m1, kDefaultDprefClkHz, &trainedRate, &diag);
		expect(!dpFail && diag.stage == SecondaryDpFailStage::VidStreamUnblankTimeout &&
		       mock.phyDisableCalls > disBefore &&
		       (mock.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Otg0Control + 2u * rdna4modeset::kSeg2OtgStride)] & 1u) == 0u,
		       "secondary DP unblank failure reports exact stage and fails closed by disabling PHY and OTG2");
	}
}

void test_dynamic_det_handoff_roundtrip() {
	using namespace rdna4hdmiauto;

	auto detReg = [](uint32_t segs) -> uint32_t {
		return (segs & rdna4det::kDetSizeMask) | ((segs & rdna4det::kDetSizeMask) << rdna4det::kDetCurShift);
	};

	// 1. Single-monitor DML2.1 expanded DET0=17 + compbuf=4 needs shrink to 14 for secondary=3.
	{
		const auto plan = plan_primary_det_shrink_for_secondary(
		    0u, detReg(17u), false, 0xFFFFFFFFu, 0u, detReg(4u), 3u, 3u);
		expect(plan.feasible && plan.needsShrink && plan.targetPrimarySegs == 14u &&
		       plan.targetPartnerSegs == 0u && plan.compbufSegs == 4u &&
		       plan.crbPlan.status == rdna4det::kOk && plan.crbPlan.detSegs[0] == 14u &&
		       plan.crbPlan.detSegs[1] == 0u,
		       "DET0=17 + compbuf=4 plans shrink to 14 segs for secondary=3");
	}

	// 2. Legacy 9-seg DET0 + compbuf=4 already fits secondary=3 without shrink.
	{
		const auto plan = plan_primary_det_shrink_for_secondary(
		    0u, detReg(9u), false, 0xFFFFFFFFu, 0u, detReg(4u), 3u, 3u);
		expect(plan.feasible && !plan.needsShrink && plan.targetPrimarySegs == 9u,
		       "DET0=9 + compbuf=4 fits secondary=3 with zero shrink writes");
	}

	// 3. 2:1 ODM combine (DET0=8, DET1=8, compbuf=4) shrinks symmetrically to 7+7 to fit secondary=3.
	{
		const auto plan = plan_primary_det_shrink_for_secondary(
		    0u, detReg(8u), true, 1u, detReg(8u), detReg(4u), 3u, 3u);
		expect(plan.feasible && plan.needsShrink && plan.targetPrimarySegs == 7u &&
		       plan.targetPartnerSegs == 7u && plan.crbPlan.status == rdna4det::kOk &&
		       plan.crbPlan.detSegs[0] == 7u && plan.crbPlan.detSegs[1] == 7u,
		       "2:1 ODM DET0=8+DET1=8 + compbuf=4 shrinks symmetrically to 7+7 for secondary=3");
	}

	// 4. Single-head Inline DCC COMPBUF=17 + DET0=4 shrinks COMPBUF cleanly to host secondary
	//    (5 or 14 segs) without starving DET0, while impossible CRB budgets & CONFIG_ERROR fail closed.
	{
		const auto dcc5 = plan_primary_det_shrink_for_secondary(
		    0u, detReg(4u), false, 0xFFFFFFFFu, 0u, detReg(17u), 5u, 3u);
		expect(dcc5.feasible && dcc5.needsShrink && dcc5.targetPrimarySegs == 4u &&
		       dcc5.compbufSegs == 12u && dcc5.crbPlan.status == rdna4det::kOk &&
		       dcc5.crbPlan.compbufSegs == 12u && dcc5.crbPlan.detSegs[0] == 4u,
		       "single-head DCC COMPBUF=17 + DET0=4 shrinks COMPBUF to 12 for secondary=5 keeping DET0=4");
		const auto dcc14 = plan_primary_det_shrink_for_secondary(
		    0u, detReg(4u), false, 0xFFFFFFFFu, 0u, detReg(17u), 14u, 3u);
		expect(dcc14.feasible && dcc14.needsShrink && dcc14.targetPrimarySegs == 4u &&
		       dcc14.compbufSegs == 3u && dcc14.crbPlan.status == rdna4det::kOk &&
		       dcc14.crbPlan.compbufSegs == 3u && dcc14.crbPlan.detSegs[0] == 4u,
		       "single-head DCC COMPBUF=17 + DET0=4 shrinks COMPBUF to 3 for 2:1 ODM secondary=14");
		const auto dml1080p = plan_primary_det_shrink_for_secondary(
		    0u, detReg(2u), false, 0xFFFFFFFFu, 0u, detReg(19u));
		expect(dml1080p.feasible && dml1080p.needsShrink && dml1080p.targetPrimarySegs == 2u &&
		       dml1080p.compbufSegs == 16u && dml1080p.crbPlan.status == rdna4det::kOk &&
		       dml1080p.crbPlan.compbufSegs == 16u && dml1080p.crbPlan.detSegs[0] == 2u,
		       "1080p primary at DET0=2 + COMPBUF=19 shrinks COMPBUF to 16 and coexists with secondary=3");
		expect(primary_det_compatible_for_secondary(detReg(2u), false, 0u, detReg(16u)),
		       "post-shrink 1080p primary DET0=2 + COMPBUF=16 is compatible with secondary=3");
		const auto noRoom = plan_primary_det_shrink_for_secondary(
		    0u, detReg(3u), false, 0xFFFFFFFFu, 0u, detReg(17u), 18u, 3u);
		expect(!noRoom.feasible, "minCompbuf(1) + minPrimary(3) + secondary(18) > 21 fails closed");
		const auto cfgErr = plan_primary_det_shrink_for_secondary(
		    0u, detReg(17u), false, 0xFFFFFFFFu, 0u, detReg(4u) | rdna4det::kCompbufCfgErrMask, 3u, 3u);
		expect(!cfgErr.feasible, "COMPBUF CONFIG_ERROR fails closed");
	}

	// 5. Full single -> dual shrink -> dual CRB -> unplug OTG disable -> single re-expand round-trip.
	struct MockCrbHw {
		std::unordered_map<uint32_t, uint32_t> regs;
		uint32_t rd(uint32_t off) const {
			auto it = regs.find(off);
			return (it != regs.end()) ? it->second : 0u;
		}
		bool wr(uint32_t off, uint32_t val) {
			if (off == rdna4det::kSeg2CompbufCtrl ||
			    (off >= rdna4det::kSeg2Det0Ctrl && off < rdna4det::kSeg2Det0Ctrl + rdna4det::kNumPipes)) {
				const uint32_t req = val & rdna4det::kDetSizeMask;
				val = (val & ~rdna4det::kDetCurMask) | (req << rdna4det::kDetCurShift);
			} else if (off >= rdna4det::kSeg2Otg0Control &&
			           ((off - rdna4det::kSeg2Otg0Control) % rdna4det::kSeg2OtgStride) == 0u) {
				if ((val & 1u) != 0u) val |= (1u << 16);
				else val &= ~(1u << 16);
			}
			regs[off] = val;
			return true;
		}
	} hwState;

	hwState.regs[rdna4det::kSeg2Otg0Control + 0u * rdna4det::kSeg2OtgStride] = rdna4det::kOtgActiveMask;
	hwState.regs[rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride] = 0u;
	hwState.regs[rdna4det::kSeg2Optc0DataSrcSel + 0u * rdna4det::kSeg2OdmStride] = 0xfff00000u;
	hwState.regs[rdna4det::kSeg2CompbufCtrl] = detReg(4u);
	hwState.regs[rdna4det::kSeg2Det0Ctrl + 0u] = detReg(17u);
	hwState.regs[rdna4det::kSeg2Det0Ctrl + 1u] = detReg(0u);

	rdna4det::Hw hw {};
	hw.cookie = &hwState;
	hw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t { return static_cast<MockCrbHw *>(c)->rd(off); };
	hw.wrSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<MockCrbHw *>(c)->wr(off, val); };
	hw.delayUs = [](void *, uint32_t) {};

	// Step A: Pre-shrink primary DET0 (17 -> 14) before bringing up secondary OTG1.
	expect(!primary_det_compatible_for_secondary(hwState.rd(rdna4det::kSeg2Det0Ctrl), false, 0u,
	                                             hwState.rd(rdna4det::kSeg2CompbufCtrl), 3u, 3u),
	       "expanded DET0=17 is not directly compatible with secondary before shrink");
	const auto shrink = plan_primary_det_shrink_for_secondary(
	    0u, hwState.rd(rdna4det::kSeg2Det0Ctrl), false, 0xFFFFFFFFu, 0u,
	    hwState.rd(rdna4det::kSeg2CompbufCtrl), 3u, 3u);
	expect(shrink.feasible && shrink.needsShrink &&
	       rdna4det::program_multi_pipe_det(hw, shrink.crbPlan) == rdna4det::kOk,
	       "program_multi_pipe_det shrinks DET0 17 -> 14 cleanly");
	uint32_t priCur = 0u;
	expect(primary_det_compatible_for_secondary(hwState.rd(rdna4det::kSeg2Det0Ctrl), false, 0u,
	                                            hwState.rd(rdna4det::kSeg2CompbufCtrl), 3u, 3u, &priCur) &&
	       priCur == 14u,
	       "post-shrink DET0=14 passes primary_det_compatible_for_secondary");

	// Step B: Bring up secondary CRB (DET0=14, DET1=3, COMPBUF=4) and light OTG1.
	DualCrbRequest dreq {};
	dreq.primaryPipe = 0u;
	dreq.secondaryPipe = 1u;
	dreq.compbufSegs = 4u;
	dreq.primaryPreferredSegs = priCur;
	dreq.secondaryPreferredSegs = 3u;
	const auto alloc = arbitrate_dual_display_crb(dreq);
	expect(alloc.ok && rdna4det::program_multi_pipe_det(hw, alloc.plan) == rdna4det::kOk,
	       "dual-pipe CRB bringup commits DET0=14 + DET1=3");
	hwState.wr(rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride, (2u << 8) | 1u);
	expect((hwState.rd(rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride) & rdna4det::kOtgActiveMask) != 0u,
	       "secondary OTG1 is active");

	// Step C: Unplug secondary -> refuse touching primary OTG0, cleanly disable OTG1.
	expect(!disable_secondary_otg(hw, 0u, 0u), "disable_secondary_otg refuses touching primary OTG");
	expect(disable_secondary_otg(hw, 1u, 0u), "disable_secondary_otg cleanly turns off secondary OTG1");
	expect((hwState.rd(rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride) & rdna4det::kOtgActiveMask) == 0u &&
	       (hwState.rd(rdna4det::kSeg2Otg0Control + 0u * rdna4det::kSeg2OtgStride) & rdna4det::kOtgActiveMask) != 0u,
	       "secondary OTG1 disabled while primary OTG0 stays lit");

	// Step D: Re-expand primary DET0 back to full single-monitor 17-seg budget (reclaiming DET1 -> 0).
	const auto reclaimPlan = rdna4det::plan_single_pipe_crb(0u, 4u, 17u);
	expect(reclaimPlan.status == rdna4det::kOk &&
	       rdna4det::program_multi_pipe_det(hw, reclaimPlan) == rdna4det::kOk &&
	       ((hwState.rd(rdna4det::kSeg2Det0Ctrl + 0u) & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 17u &&
	       ((hwState.rd(rdna4det::kSeg2Det0Ctrl + 1u) & rdna4det::kDetCurMask) >> rdna4det::kDetCurShift) == 0u,
	       "unplug reclaims DET1->0 and restores primary single-monitor DET0=17");

	// Step E: Mid-probe unplug, unplug+replug, and S3 suspend races must prevent stale Active commit.
	{
		DualDisplayStateMachine sm {};
		sm.init(true);
		expect(sm.begin_boot_probe(true, true), "boot probe enters Probing");
		const uint32_t gen1 = sm.probeGen;
		expect(sm.can_commit_probe(gen1), "live probe generation may commit");

		// Mid-probe unplug: on_hpd_event(false) transitions to Unplugged and blocks stale commit.
		expect(sm.on_hpd_event(false, 1000ULL) == HpdAction::None,
		       "unplug while Probing returns None (worker handles abort teardown)");
		expect(sm.state == DualDisplayState::Unplugged && !sm.lastHpdHigh && !sm.can_commit_probe(gen1),
		       "mid-probe unplug blocks stale probe from committing Active");

		// Rapid replug before old worker finishes: schedules reprobe, old gen1 still cannot commit.
		expect(sm.on_hpd_event(true, 1020ULL) == HpdAction::ScheduleReprobe,
		       "replug after mid-probe unplug schedules debounced reprobe");
		expect(!sm.can_commit_probe(gen1),
		       "stale probe gen1 stays blocked even after rapid replug sets lastHpdHigh");
		expect(sm.poll_reprobe_due(1020ULL + sm.debounceMs), "debounced reprobe enters Probing");
		const uint32_t gen2 = sm.probeGen;
		expect(gen2 != gen1 && !sm.can_commit_probe(gen1) && sm.can_commit_probe(gen2),
		       "new probe generation gen2 supersedes gen1");

		// S3 suspend mid-probe blocks commit as well.
		(void)sm.on_s3_suspend();
		expect(!sm.can_commit_probe(gen2), "S3 suspend mid-probe blocks stale commit");
	}
}

void test_secondary_dp_cold_start_and_rollback() {
	using namespace rdna4hdmiauto;

	// 1. resolve_dpref_clk_hz derives real DPREFCLK from CLK0 PLL/DFS or primary DP_DTO_MODULO,
	//    rejecting 100 MHz crystal values and falling back to 720 MHz.
	{
		// VCO = 2880 MHz (int=28, frac=0.8 -> 0xCCCC), DID=0x10 (div=16) -> 2880 * 4 / 16 = 720 MHz.
		const uint32_t pll2880 = 28u | (0xCCCCu << 16);
		const uint32_t hz720 = resolve_dpref_clk_hz(pll2880, 0x10u, 0u);
		expect(hz720 >= 719900000u && hz720 <= 720100000u,
		       "resolve_dpref_clk_hz decodes live 720 MHz DPREFCLK from CLK0 PLL + DFS");

		// VCO = 2400 MHz (int=24, frac=0), DID=0x10 (div=16) -> 600 MHz.
		expect(resolve_dpref_clk_hz(24u, 0x10u, 0u) == 600000000u,
		       "resolve_dpref_clk_hz decodes live 600 MHz DPREFCLK from CLK0 PLL + DFS");

		// Missing PLL/DFS falls back to live primary DP_DTO_MODULO (720 MHz).
		expect(resolve_dpref_clk_hz(0u, 0u, 720000000u) == 720000000u,
		       "resolve_dpref_clk_hz falls back to live primary DP_DTO_MODULO");

		// Bogus 100 MHz crystal or invalid readings fall back to kDefaultDprefClkHz (720 MHz).
		expect(resolve_dpref_clk_hz(0xFFFFFFFFu, 0xFFFFFFFFu, 100000000u) == kDefaultDprefClkHz &&
		       resolve_dpref_clk_hz(0u, 0u, 0u) == kDefaultDprefClkHz,
		       "resolve_dpref_clk_hz rejects 100 MHz crystal and falls back to 720 MHz");
	}

	// Build a standard 2560x1440@60 (241.5 MHz) secondary DP mode.
	uint8_t edid[256] {};
	initBaseEdid(edid, 0u);
	writeDtd(edid + 54u, 24150u, 2560u, 160u, 1440u, 41u, 48u, 32u, 3u, 5u, true, false);
	fixChecksum(edid);
	rdna4aux::DpcdCaps dpcd {};
	dpcd.valid = true;
	dpcd.dpcdRev = 0x14u;
	dpcd.maxLinkRate = 0x1eu;
	dpcd.maxLaneCount = 4u;
	dpcd.enhancedFraming = true;
	dpcd.tps3Supported = true;
	dpcd.tps4Supported = true;
	const auto mode1440 = probe_and_select_dp_mode(edid, 128u, dpcd, 13500u);
	expect(mode1440.ok && mode1440.isDp && mode1440.dpLinkRate == 0x0au && mode1440.dpLanes == 4u,
	       "1440p60 DP mode negotiates HBR1 4-lane");

	auto seedLivePrimary = [](MockSecDpHw &m, uint32_t priOtg, uint32_t priDig, uint32_t priLink) {
		m.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Otg0Control + priOtg * rdna4modeset::kSeg2OtgStride)] = 0x00010201u;
		m.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Otg0ClkCtrl + priOtg * rdna4modeset::kSeg2OtgStride)] = 0x00000103u;
		m.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2OptcInClkCtrl + priOtg * rdna4modeset::kSeg2OdmStride)] = 0x00000007u;
		m.regs[MockSecDpHw::key(2u, kSeg2DccgGateDisable3)] = dccg_gate_disable3_mask(priOtg);
		m.regs[MockSecDpHw::key(1u, kSeg1DccgGateDisable5)] = (1u << priOtg);
		m.regs[MockSecDpHw::key(1u, kSeg1DtbclkPCntl)] = (1u << (3u * priOtg + 2u));
		m.regs[MockSecDpHw::key(1u, rdna4modeset::kSeg1OtgPixRateDiv)] = (2u << (1u + priOtg * 5u));
		m.regs[MockSecDpHw::key(1u, rdna4modeset::kSeg1SymClkAClkEn + priLink)] = 0x00000001u;
		m.regs[MockSecDpHw::key(1u, rdna4modeset::kSeg1SymClkAClkEn + priDig)] |= ((priLink << 8) | 0x10u);
		m.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Dig0BeEnCntl + priLink * rdna4modeset::kSeg2DigStride)] = 1u;
		m.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Dig0FeEnCntl + priDig * rdna4modeset::kSeg2DigStride)] = 1u;
	};

	// 2. Parameterized cold-start bringup from power-gated domain across multiple topologies
	//    including non-identity dig != link (primary on OTG0/DIG0/LINK1).
	struct TopoCase { uint32_t otg, dig, link, hpd, aux; };
	const TopoCase cases[] = {
		{ 1u, 1u, 0u, 1u, 0u },
		{ 2u, 2u, 2u, 2u, 2u },
		{ 3u, 3u, 3u, 3u, 3u },
	};
	for (const auto &tc : cases) {
		MockSecDpHw mock;
		mock.init(tc.aux, tc.hpd, tc.dig, tc.link, tc.otg);
		seedLivePrimary(mock, /*priOtg=*/0u, /*priDig=*/0u, /*priLink=*/1u);
		// Start secondary pipe power-gated (PGFSM_PWR_STATUS[31:30] = 2).
		mock.regs[MockSecDpHw::key(2u, kSeg2Domain0PgStatus + tc.otg * 2u)] = 0x80000000u;

		SecondaryRoute sec {};
		sec.otg = static_cast<uint8_t>(tc.otg);
		sec.dig = static_cast<uint8_t>(tc.dig);
		sec.link = static_cast<uint8_t>(tc.link);
		sec.pll = static_cast<uint8_t>(tc.link);
		sec.hpd = static_cast<uint8_t>(tc.hpd);
		sec.ddcLine = static_cast<uint8_t>(tc.aux);
		sec.auxLine = static_cast<uint8_t>(tc.aux);
		sec.isDp = true;
		sec.fromAtomBios = true;

		uint8_t trainedRate = 0u;
		SecondaryDpBringupDiag diag {};
		const bool ok = bringup_secondary_dp_link(
		    mock.makeHw(), sec, dpcd, mode1440, kDefaultDprefClkHz, &trainedRate, &diag);
		expect(ok && diag.stage == SecondaryDpFailStage::None && mock.deniedWrites == 0u,
		       "cold-start DP bringup succeeds from power-gated domain with zero denied writes");
		expect(!mock.missingRoot && mock.digBeReadyBeforeFirstPhyEnable && mock.dmubEncBeforeFirstPhyEnable,
		       "DIG BE, SYMCLK, DIG_BE_CNTL (HPD/MODE=0), and DMUB encoder setup precede PHY enable");
		MockSecDpHw lost {};
		lost.init(tc.aux, sec.hpd, sec.dig, sec.link, sec.otg);
		lost.faultAt = MockSecDpHw::key(2u, rdna4modeset::kSeg2Dig0BeCntl + sec.link * rdna4modeset::kSeg2DigStride);
		expect(!bringup_secondary_dp_link(lost.makeHw(), sec, dpcd, mode1440, kDefaultDprefClkHz, nullptr, &diag) &&
		       lost.faulted && !lost.lateAccess && !lost.dmubEncCalls && !lost.phyDisableCalls && !lost.phyEnableCalls,
		       "DP does not probe gated blocks or call firmware after a failed BE read");
		expect(mock.otgMasterReadyBeforeFifoReset,
		       "OTG_CURRENT_MASTER_EN_STATE == 1 verified before DIG FIFO reset");
		expect(((mock.rd(2u, kSeg2Domain0PgStatus + tc.otg * 2u) >> 30) & 3u) == 0u,
		       "secondary pipe power domain ungated cleanly");
		expect(mock.rd(2u, kSeg2DccgGateDisable3) == dccg_gate_disable3_mask(0u) &&
		       (mock.rd(1u, kSeg1DccgGateDisable5) & (1u << tc.otg)) != 0u &&
		       (mock.rd(1u, kSeg1DtbclkPCntl) & (1u << (3u * tc.otg + 2u))) != 0u,
		       "8b/10b DIO bringup enables DCCG_GATE_DISABLE_CNTL5 and DTBCLK_P_CNTL without touching HPO SYMCLK32 bits in CNTL3");
		expect(mock.rd(2u, rdna4modeset::kSeg2OptcMemCfg + tc.otg * rdna4modeset::kSeg2OdmStride) == 0u &&
		       mock.rd(2u, rdna4modeset::kSeg2Otg0HTimingCntl + tc.otg * rdna4modeset::kSeg2OtgStride) == 0u &&
		       (mock.rd(2u, kSeg2OppPipe0Control + tc.otg * kSeg2OppPipeStride) & 1u) == 1u,
		       "OPTC_MEMORY_CONFIG, OTG_H_TIMING_CNTL, and OPP_PIPE_CONTROL programmed");
		// At 241.5 MHz / 720 MHz DPREFCLK, pixPerCycle must be 0 (not 2 as with bogus 100 MHz!).
		const uint32_t db = tc.dig * rdna4modeset::kSeg2DigStride;
		const uint32_t vidTiming = mock.rd(2u, rdna4modeset::kSeg2Dp0VidTiming + db);
		const uint32_t digFifo = mock.rd(2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db);
		expect(((vidTiming >> 14) & 3u) == 0u && ((digFifo >> 8) & 3u) == 0u,
		       "true 720 MHz DPREFCLK keeps pixPerCycle == 0 for 241.5 MHz 1440p60");
		expect(mock.rd(1u, rdna4modeset::kSeg1DpDto0Modulo + tc.otg * 4u) == kDefaultDprefClkHz,
		       "DP_DTO_MODULO reflects true 720 MHz DPREFCLK");
		// Primary OTG0/DIG0/LINK1 bits stay strictly intact.
		expect(mock.rd(2u, rdna4modeset::kSeg2Otg0Control) == 0x00010201u &&
		       (mock.rd(2u, kSeg2DccgGateDisable3) & dccg_gate_disable3_mask(0u)) == dccg_gate_disable3_mask(0u) &&
		       (mock.rd(1u, kSeg1DccgGateDisable5) & 1u) == 1u &&
		       (mock.rd(1u, kSeg1DtbclkPCntl) & (1u << 2)) != 0u &&
		       ((mock.rd(1u, rdna4modeset::kSeg1OtgPixRateDiv) >> 1) & 0xfu) == 2u,
		       "primary OTG0 registers and shared clock slices untouched during secondary bringup");

		// Explicit DML 2.1 GlobalSync overrides OTG VSTARTUP/VUPDATE/VREADY/PSTATE on secondary DP bringup.
		{
			MockSecDpHw syncMock;
			syncMock.init(tc.aux, tc.hpd, tc.dig, tc.link, tc.otg);
			seedLivePrimary(syncMock, /*priOtg=*/0u, /*priDig=*/0u, /*priLink=*/1u);
			rdna4dml::GlobalSync gs {};
			gs.vstartupLines = 24u;
			gs.vupdateOffsetPixels = 440u;
			gs.vupdateWidthPixels = 160u;
			gs.vreadyOffsetPixels = 128u;
			gs.pstateKeepoutStartLines = 9u;
			uint8_t gsRate = 0u;
			SecondaryDpBringupDiag gsDiag {};
			const bool gsOk = bringup_secondary_dp_link(
			    syncMock.makeHw(), sec, dpcd, mode1440, kDefaultDprefClkHz, &gsRate, &gsDiag, &gs);
			const uint32_t ob = tc.otg * rdna4modeset::kSeg2OtgStride;
			expect(gsOk && syncMock.deniedWrites == 0u && gsDiag.stage == SecondaryDpFailStage::None &&
			       syncMock.rd(2u, rdna4modeset::kSeg2Otg0VStartup + ob) == 24u &&
			       syncMock.rd(2u, rdna4modeset::kSeg2Otg0VUpdate + ob) == ((160u << 16) | 440u) &&
			       syncMock.rd(2u, rdna4modeset::kSeg2Otg0VReady + ob) == 128u &&
			       (syncMock.rd(2u, rdna4modeset::kSeg2Otg0PstateReg + ob) & 0x7FFFu) == 9u,
			       "bringup_secondary_dp_link programs explicit DML 2.1 GlobalSync onto secondary OTG");
		}

		// Odd-HFP secondary DP timing (2560x1440@144Hz HFP=21) sets OTG_H_TIMING_DIV_MODE_MANUAL (bit 8).
		{
			MockSecDpHw oddMock;
			oddMock.init(tc.aux, tc.hpd, tc.dig, tc.link, tc.otg);
			seedLivePrimary(oddMock, /*priOtg=*/0u, /*priDig=*/0u, /*priLink=*/1u);
			HdmiNegotiatedMode oddMode = mode1440;
			oddMode.timing.hBlank = 160u;
			oddMode.timing.hSyncOffset = 21u;
			oddMode.timing.hSyncWidth = 32u;
			oddMode.timing.pixelClockHz = 592000000ULL;
			oddMode.dpLinkRate = 0x1Eu;
			uint8_t oddRate = 0u;
			SecondaryDpBringupDiag oddDiag {};
			const bool oddOk = bringup_secondary_dp_link(
			    oddMock.makeHw(), sec, dpcd, oddMode, kDefaultDprefClkHz, &oddRate, &oddDiag);
			const uint32_t ob = tc.otg * rdna4modeset::kSeg2OtgStride;
			expect(oddOk && oddMock.deniedWrites == 0u &&
			       oddMock.rd(2u, rdna4modeset::kSeg2Otg0HTimingCntl + ob) == rdna4modeset::kOtgHDivModeManualBit,
			       "bringup_secondary_dp_link sets OTG_H_TIMING_DIV_MODE_MANUAL (0x100) for odd-HFP timing");
		}
	}

	// 3. Failure injection across every critical stage verifies exact SecondaryDpFailStage,
	//    complete teardown of all secondary clocks/regs, and zero disturbance to live primary OTG0.
	const SecondaryDpFailStage injectStages[] = {
		SecondaryDpFailStage::RaiseClocks,
		SecondaryDpFailStage::PowerDomainUngate,
		SecondaryDpFailStage::DmubEncoderSetup,
		SecondaryDpFailStage::OptcInputClkOn,
		SecondaryDpFailStage::OtgClkOn,
		SecondaryDpFailStage::OtgMasterEnTimeout,
		SecondaryDpFailStage::DigFifoResetTimeout,
		SecondaryDpFailStage::VidStreamUnblankTimeout,
	};
	for (SecondaryDpFailStage wantStage : injectStages) {
		MockSecDpHw mock;
		mock.init(/*aux=*/0u, /*hpd=*/1u, /*dig=*/1u, /*link=*/0u, /*otg=*/1u);
		seedLivePrimary(mock, /*priOtg=*/0u, /*priDig=*/0u, /*priLink=*/1u);
		if (wantStage == SecondaryDpFailStage::PowerDomainUngate) {
			mock.regs[MockSecDpHw::key(2u, kSeg2Domain0PgStatus + 1u * 2u)] = 0x80000000u;
			mock.failDomainPg = true;
		}
		mock.failRaiseClocks = (wantStage == SecondaryDpFailStage::RaiseClocks);
		mock.failDmubEnc = (wantStage == SecondaryDpFailStage::DmubEncoderSetup);
		mock.failOptcClkOn = (wantStage == SecondaryDpFailStage::OptcInputClkOn);
		mock.failOtgClkOn = (wantStage == SecondaryDpFailStage::OtgClkOn);
		mock.failOtgMasterEn = (wantStage == SecondaryDpFailStage::OtgMasterEnTimeout);
		mock.failDigFifoReset = (wantStage == SecondaryDpFailStage::DigFifoResetTimeout);
		mock.failUnblank = (wantStage == SecondaryDpFailStage::VidStreamUnblankTimeout);

		SecondaryRoute sec {};
		sec.otg = 1u; sec.dig = 1u; sec.link = 0u; sec.pll = 0u;
		sec.hpd = 1u; sec.ddcLine = 0u; sec.auxLine = 0u;
		sec.isDp = true; sec.fromAtomBios = true;

		SecondaryDpBringupDiag diag {};
		const bool ok = bringup_secondary_dp_link(
		    mock.makeHw(), sec, dpcd, mode1440, kDefaultDprefClkHz, nullptr, &diag);
		const char *stName = sec_dp_fail_stage_name(diag.stage);
		expect(!ok && diag.stage == wantStage && stName && std::strcmp(stName, "unknown") != 0 &&
		       mock.deniedWrites == 0u,
		       "failure stage injection reports exact SecondaryDpFailStage with zero denied writes");

		const uint32_t ob = 1u * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmB = 1u * rdna4modeset::kSeg2OdmStride;
		const uint32_t db = 1u * rdna4modeset::kSeg2DigStride;
		const uint32_t be = 0u * rdna4modeset::kSeg2DigStride;
		// Verify complete secondary teardown:
		expect((mock.rd(2u, rdna4modeset::kSeg2Dp0VidStreamCntl + db) & 1u) == 0u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + db) & 3u) == 0u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Otg0Control + ob) & 1u) == 0u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Vtg0Control + 1u) & (1u << 31)) == 0u &&
		       (mock.rd(2u, kSeg2OppPipe0Control + 1u * kSeg2OppPipeStride) & 1u) == 0u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Otg0ClkCtrl + ob) & 3u) == 0u &&
		       (mock.rd(2u, rdna4modeset::kSeg2OptcInClkCtrl + odmB) & 3u) == 0u &&
		       (mock.rd(1u, rdna4modeset::kSeg1Otg0PixRateCntl + 1u * 4u) & 0x1090u) == 0u &&
		       mock.rd(1u, rdna4modeset::kSeg1DpDto0Modulo + 1u * 4u) == 0u &&
		       (mock.rd(1u, kSeg1DtbclkPCntl) & (1u << 5)) == 0u &&
		       ((mock.rd(1u, kSeg1DccgGateDisable5) & (1u << 1)) != 0u) ==
		           (wantStage != SecondaryDpFailStage::RaiseClocks &&
		            wantStage != SecondaryDpFailStage::PowerDomainUngate &&
		            wantStage != SecondaryDpFailStage::DmubEncoderSetup) &&
		       (mock.rd(2u, kSeg2DccgGateDisable3) & dccg_gate_disable3_mask(1u)) == 0u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Dig0FeEnCntl + db) & 1u) == 0u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Dig0BeEnCntl + be) & 1u) == 0u &&
		       (mock.rd(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u) & 0x710u) == 0u &&
		       (mock.rd(1u, rdna4modeset::kSeg1SymClkAClkEn + 0u) & 1u) == 0u,
		       "failCleanup tears down every secondary register and clock cleanly");

		// Verify live primary OTG0 / DIG0 / LINK1 bits remain 100% intact!
		expect(mock.rd(2u, rdna4modeset::kSeg2Otg0Control) == 0x00010201u &&
		       mock.rd(2u, rdna4modeset::kSeg2Otg0ClkCtrl) == 0x00000103u &&
		       mock.rd(2u, rdna4modeset::kSeg2OptcInClkCtrl) == 0x00000007u &&
		       mock.rd(2u, kSeg2DccgGateDisable3) == dccg_gate_disable3_mask(0u) &&
		       (mock.rd(1u, kSeg1DccgGateDisable5) & 1u) == 1u &&
		       mock.rd(1u, kSeg1DtbclkPCntl) == (1u << 2) &&
		       ((mock.rd(1u, rdna4modeset::kSeg1OtgPixRateDiv) >> 1) & 0xfu) == 2u &&
		       (mock.rd(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u) & 1u) == 1u &&
		       (mock.rd(1u, rdna4modeset::kSeg1SymClkAClkEn + 0u) & 0x710u) == ((1u << 8) | 0x10u) &&
		       mock.rd(2u, rdna4modeset::kSeg2Dig0BeEnCntl + 1u * rdna4modeset::kSeg2DigStride) == 1u &&
		       mock.rd(2u, rdna4modeset::kSeg2Dig0FeEnCntl) == 1u,
		       "failCleanup never disturbs primary OTG0, DIG0, LINK1, or shared DCCG/SYMCLK bits");
	}

	// 4. Short-pulse IRQ_HPD vs long plug/unplug handling in DualDisplayStateMachine.
	{
		DualDisplayStateMachine sm {};
		sm.init(true);
		// Short pulse while Unplugged or Faulted must NOT trigger a redundant reprobe.
		expect(sm.on_hpd_event(/*senseHigh=*/true, 1000ULL, /*isShortPulse=*/true) == HpdAction::None &&
		       !sm.reprobePending,
		       "short-pulse IRQ_HPD while Unplugged does not schedule spurious reprobe");

		expect(sm.begin_boot_probe(true, true), "boot probe starts");
		sm.complete_probe({}, {}, false, false, Reason::PipeBringupFailed);
		expect(sm.state == DualDisplayState::Faulted && sm.consecutiveFailures == 1u, "fault recorded");
		expect(sm.on_hpd_event(/*senseHigh=*/true, 1050ULL, /*isShortPulse=*/true) == HpdAction::None &&
		       !sm.reprobePending && sm.consecutiveFailures == 1u,
		       "post-failure short-pulse IRQ_HPD does not trigger redundant reprobe or burn retries");

		// Long plug while Faulted (under retry cap) still schedules debounced reprobe.
		expect(sm.on_hpd_event(/*senseHigh=*/true, 1200ULL, /*isShortPulse=*/false) == HpdAction::ScheduleReprobe &&
		       sm.poll_reprobe_due(1400ULL),
		       "long HPD plug schedules debounced reprobe");
		SecondaryRoute rt {};
		rt.otg = 1u; rt.dig = 1u; rt.link = 0u; rt.hpd = 1u; rt.isDp = true;
		sm.complete_probe(rt, mode1440, true, true);
		expect(sm.state == DualDisplayState::Active, "secondary becomes Active");

		// Short pulse while Active requests CheckLink without tearing down the live display.
		expect(sm.on_hpd_event(/*senseHigh=*/true, 2000ULL, /*isShortPulse=*/true) == HpdAction::CheckLink &&
		       sm.state == DualDisplayState::Active,
		       "short-pulse IRQ_HPD while Active requests CheckLink and keeps display Active");

		// Disconnect (senseHigh=false) still tears down even if flagged short.
		expect(sm.on_hpd_event(/*senseHigh=*/false, 2500ULL, /*isShortPulse=*/true) == HpdAction::Teardown &&
		       sm.state == DualDisplayState::Unplugged,
		       "HPD sense low always tears down live secondary display");
	}

	// 5. Bug #2 regression: DPCD read polarity in probe_secondary_dp_link_status and captureDiag.
	{
		MockSecDpHw mock;
		mock.init(/*aux=*/2u, /*hpd=*/2u, /*dig=*/2u);
		const rdna4modeset::Hw hw = mock.makeHw();
		uint8_t st[3] {};

		// Healthy 4-lane link -> Healthy (not falsely treated as AUX error).
		mock.dpcdMem[0x202] = 0x77u;
		mock.dpcdMem[0x203] = 0x77u;
		mock.dpcdMem[0x204] = 0x01u;
		expect(probe_secondary_dp_link_status(hw.auxIo, 2u, 2u, 4u, st) == SecondaryDpLinkCheck::Healthy &&
		       st[0] == 0x77u && st[1] == 0x77u && st[2] == 0x01u,
		       "probe_secondary_dp_link_status returns Healthy on valid locked DPCD");

		// Real link loss (lane 3 dropped symbol lock) -> LinkLost.
		mock.dpcdMem[0x203] = 0x17u;
		expect(probe_secondary_dp_link_status(hw.auxIo, 2u, 2u, 4u, st) == SecondaryDpLinkCheck::LinkLost &&
		       st[1] == 0x17u,
		       "probe_secondary_dp_link_status detects real lane loss for IRQ_HPD recovery");

		// Lost interlane alignment -> LinkLost.
		mock.dpcdMem[0x203] = 0x77u;
		mock.dpcdMem[0x204] = 0x00u;
		expect(probe_secondary_dp_link_status(hw.auxIo, 2u, 2u, 4u, st) == SecondaryDpLinkCheck::LinkLost,
		       "probe_secondary_dp_link_status detects INTERLANE_ALIGN_DONE loss");

		// Transient AUX failure -> AuxError (never triggers spurious teardown).
		mock.failAux = true;
		expect(probe_secondary_dp_link_status(hw.auxIo, 2u, 2u, 4u, st) == SecondaryDpLinkCheck::AuxError,
		       "probe_secondary_dp_link_status returns AuxError on AUX failure instead of spurious teardown");

		// captureDiag on bringup failure: real DPCD read sets dpcdStatusValid=true with real bytes,
		// while AUX error leaves dpcdStatusValid=false.
		SecondaryRoute dpSec {};
		dpSec.otg = 2u; dpSec.dig = 2u; dpSec.link = 2u; dpSec.pll = 2u;
		dpSec.hpd = 2u; dpSec.ddcLine = 2u; dpSec.isDp = true; dpSec.auxLine = 2u;
		dpSec.fromAtomBios = true;

		mock.init(/*aux=*/2u, /*hpd=*/2u, /*dig=*/2u);
		mock.dpcdMem[0x202] = 0x77u;
		mock.dpcdMem[0x203] = 0x37u; // lane 3 missing SYMBOL_LOCKED -> LinkTrain failure
		mock.dpcdMem[0x204] = 0x01u;
		SecondaryDpBringupDiag diagTrainFail {};
		expect(!bringup_secondary_dp_link(mock.makeHw(), dpSec, dpcd, mode1440, kDefaultDprefClkHz, nullptr, &diagTrainFail) &&
		       diagTrainFail.stage == SecondaryDpFailStage::LinkTrain &&
		       diagTrainFail.dpcdStatusValid &&
		       diagTrainFail.dpcdLane01Status == 0x77u && diagTrainFail.dpcdLane23Status == 0x37u &&
		       diagTrainFail.dpcdLaneAlignStatus == 0x01u,
		       "captureDiag records real DPCD lane status when LinkTrain fails with working AUX");

		mock.init(/*aux=*/2u, /*hpd=*/2u, /*dig=*/2u);
		mock.dpcdMem[0x202] = 0x77u;
		mock.dpcdMem[0x203] = 0x77u;
		mock.dpcdMem[0x204] = 0x01u;
		mock.failUnblank = true;
		SecondaryDpBringupDiag diagUnblankFail {};
		expect(!bringup_secondary_dp_link(mock.makeHw(), dpSec, dpcd, mode1440, kDefaultDprefClkHz, nullptr, &diagUnblankFail) &&
		       diagUnblankFail.stage == SecondaryDpFailStage::VidStreamUnblankTimeout &&
		       diagUnblankFail.dpcdStatusValid &&
		       diagUnblankFail.dpcdLane01Status == 0x77u && diagUnblankFail.dpcdLane23Status == 0x77u &&
		       diagUnblankFail.dpcdLaneAlignStatus == 0x01u,
		       "captureDiag records real DPCD lane status when VidStreamUnblankTimeout occurs");

		mock.init(/*aux=*/2u, /*hpd=*/2u, /*dig=*/2u);
		mock.failAux = true;
		SecondaryDpBringupDiag diagAuxFail {};
		expect(!bringup_secondary_dp_link(mock.makeHw(), dpSec, dpcd, mode1440, kDefaultDprefClkHz, nullptr, &diagAuxFail) &&
		       diagAuxFail.stage == SecondaryDpFailStage::LinkTrain &&
		       !diagAuxFail.dpcdStatusValid,
		       "captureDiag leaves dpcdStatusValid=false when AUX read fails");
	}

	// 6. Bug #4 regression: pin-filtered HPD ignores unrelated 3rd/4th port bounce while Active/DpmsOff/Probing.
	{
		DualDisplayStateMachine sm {};
		sm.init(true);
		SecondaryRoute rt {};
		rt.otg = 1u; rt.dig = 1u; rt.link = 1u; rt.pll = 1u;
		rt.hpd = 1u; rt.ddcLine = 1u; rt.auxLine = 1u; rt.isDp = true; rt.fromAtomBios = true;

		// While Probing HPD1, unplug on unused HPD2 or HPD3 must not cancel probe.
		expect(sm.begin_boot_probe(true, true), "boot probe enters Probing");
		sm.set_probing_hpd(1u);
		const uint32_t gen = sm.probeGen;
		expect(sm.on_hpd_event_for_pin(/*hpd=*/2u, /*senseHigh=*/false, 1000ULL, false) == HpdAction::None &&
		       sm.state == DualDisplayState::Probing && sm.can_commit_probe(gen),
		       "unplug on unrelated HPD2 does not cancel active probe on HPD1");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/3u, /*senseHigh=*/false, 1010ULL, true) == HpdAction::None &&
		       sm.can_commit_probe(gen),
		       "short-pulse low on unrelated HPD3 does not cancel active probe on HPD1");

		// Commit Active on HPD1.
		sm.complete_probe(rt, mode1440, true, true);
		expect(sm.state == DualDisplayState::Active && sm.activeRoute.hpd == 1u,
		       "secondary Active on HPD1");

		// Unplug and short-pulse on HPD2/HPD3 must be ignored while HPD1 is Active.
		expect(sm.on_hpd_event_for_pin(/*hpd=*/2u, /*senseHigh=*/false, 2000ULL, false) == HpdAction::None &&
		       sm.state == DualDisplayState::Active && sm.lastHpdHigh,
		       "unplug on unused HPD2 does not tear down active secondary on HPD1");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/3u, /*senseHigh=*/true, 2010ULL, true) == HpdAction::None &&
		       sm.state == DualDisplayState::Active,
		       "short-pulse IRQ_HPD on unused HPD3 does not trigger CheckLink for HPD1");

		// Short-pulse on actual HPD1 still triggers CheckLink.
		expect(sm.on_hpd_event_for_pin(/*hpd=*/1u, /*senseHigh=*/true, 2020ULL, true) == HpdAction::CheckLink &&
		       sm.state == DualDisplayState::Active,
		       "short-pulse IRQ_HPD on active HPD1 triggers CheckLink");

		// While DpmsOff on HPD1, unplug on HPD2 is ignored; unplug on HPD1 tears down.
		expect(sm.on_dpms_off() && sm.state == DualDisplayState::DpmsOff, "enters DpmsOff");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/2u, /*senseHigh=*/false, 2100ULL, false) == HpdAction::None &&
		       sm.state == DualDisplayState::DpmsOff,
		       "unplug on unused HPD2 ignored during DpmsOff");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/1u, /*senseHigh=*/false, 2200ULL, false) == HpdAction::Teardown &&
		       sm.state == DualDisplayState::Unplugged,
		       "unplug on actual HPD1 during DpmsOff tears down cleanly");

		// Pending debounced reprobe on HPD1 is not cancelled by HPD2 low, only by HPD1 low.
		expect(sm.on_hpd_event_for_pin(/*hpd=*/1u, /*senseHigh=*/true, 3000ULL, false) == HpdAction::ScheduleReprobe &&
		       sm.reprobePending,
		       "plug on HPD1 schedules debounced reprobe");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/2u, /*senseHigh=*/false, 3050ULL, false) == HpdAction::None &&
		       sm.reprobePending,
		       "unplug on unrelated HPD2 does not cancel HPD1 pending reprobe");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/1u, /*senseHigh=*/false, 3060ULL, false) == HpdAction::None &&
		       !sm.reprobePending,
		       "unplug on HPD1 cancels HPD1 pending reprobe");

		// Probing before candidate pin is selected respects otherNonPrimaryHigh.
		expect(sm.begin_boot_probe(true, true), "boot probe enters Probing without candidate pin");
		const uint32_t genUnbound = sm.probeGen;
		expect(sm.on_hpd_event_for_pin(/*hpd=*/2u, /*senseHigh=*/false, 4000ULL, false,
		                               /*otherNonPrimaryHigh=*/true) == HpdAction::None &&
		       sm.can_commit_probe(genUnbound),
		       "unbound Probing ignores HPD2 low while another non-primary pin is still high");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/2u, /*senseHigh=*/false, 4010ULL, false,
		                               /*otherNonPrimaryHigh=*/false) == HpdAction::None &&
		       !sm.can_commit_probe(genUnbound),
		       "unbound Probing cancels when no other non-primary pin remains high");
	}

	// 7. Bug #5 regression: S3/S5 secondary teardown must disable OTG1 and zero DET1 BEFORE
	//    transitions are blocked so aborted S3 can reclaim single-pipe DET0 and re-probe cleanly.
	{
		struct S3CrbHw {
			std::unordered_map<uint32_t, uint32_t> regs;
			bool transitionsBlocked { false };
			uint32_t rd(uint32_t off) const {
				auto it = regs.find(off);
				return (it != regs.end()) ? it->second : 0u;
			}
			bool wr(uint32_t off, uint32_t val) {
				if (transitionsBlocked) return false;
				if (off == rdna4det::kSeg2CompbufCtrl ||
				    (off >= rdna4det::kSeg2Det0Ctrl && off < rdna4det::kSeg2Det0Ctrl + rdna4det::kNumPipes)) {
					const uint32_t req = val & rdna4det::kDetSizeMask;
					val = (val & ~rdna4det::kDetCurMask) | (req << rdna4det::kDetCurShift);
				} else if (off >= rdna4det::kSeg2Otg0Control &&
				           ((off - rdna4det::kSeg2Otg0Control) % rdna4det::kSeg2OtgStride) == 0u) {
					if ((val & 1u) != 0u) val |= (1u << 16);
					else val &= ~(1u << 16);
				}
				regs[off] = val;
				return true;
			}
		} s3hw;

		auto detVal = [](uint32_t segs) -> uint32_t {
			return (segs & rdna4det::kDetSizeMask) | ((segs & rdna4det::kDetSizeMask) << rdna4det::kDetCurShift);
		};
		s3hw.regs[rdna4det::kSeg2Otg0Control + 0u * rdna4det::kSeg2OtgStride] = rdna4det::kOtgActiveMask;
		s3hw.regs[rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride] = rdna4det::kOtgActiveMask;
		s3hw.regs[rdna4det::kSeg2CompbufCtrl] = detVal(4u);
		s3hw.regs[rdna4det::kSeg2Det0Ctrl + 0u] = detVal(14u);
		s3hw.regs[rdna4det::kSeg2Det0Ctrl + 1u] = detVal(3u);

		rdna4det::Hw dhw {};
		dhw.cookie = &s3hw;
		dhw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t { return static_cast<S3CrbHw *>(c)->rd(off); };
		dhw.wrSeg2 = [](void *c, uint32_t off, uint32_t val) -> bool { return static_cast<S3CrbHw *>(c)->wr(off, val); };
		dhw.delayUs = [](void *, uint32_t) {};

		// Negative proof: if transitions are blocked first, OTG1 stays lit and DET1 stays allocated.
		s3hw.transitionsBlocked = true;
		expect(!disable_secondary_otg(dhw, 1u, 0u) &&
		       rdna4det::zero_inactive_pipe_det(dhw, 1u) != rdna4det::kOk &&
		       (s3hw.rd(rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride) & rdna4det::kOtgActiveMask) != 0u,
		       "blocking transitions before secondary suspend leaves OTG1 lit and DET1 leaked");

		// Correct ordering: suspend secondary BEFORE blocking system transitions.
		s3hw.transitionsBlocked = false;
		DualDisplayStateMachine sm {};
		sm.init(true);
		SecondaryRoute rt {};
		rt.otg = 1u; rt.dig = 1u; rt.link = 1u; rt.pll = 1u; rt.hpd = 1u; rt.isDp = true; rt.fromAtomBios = true;
		expect(sm.begin_boot_probe(true, true), "S3 test enters Probing");
		sm.complete_probe(rt, mode1440, true, true);
		expect(sm.on_s3_suspend() && sm.s3Suspended, "on_s3_suspend marks s3Suspended and requests teardown");
		expect(disable_secondary_otg(dhw, 1u, 0u) &&
		       rdna4det::zero_inactive_pipe_det(dhw, 1u) == rdna4det::kOk,
		       "secondary OTG1 disable and DET1 zeroing succeed before transitions are blocked");
		s3hw.transitionsBlocked = true;
		expect((s3hw.rd(rdna4det::kSeg2Otg0Control + 1u * rdna4det::kSeg2OtgStride) & rdna4det::kOtgActiveMask) == 0u &&
		       s3hw.rd(rdna4det::kSeg2Det0Ctrl + 1u) == 0u,
		       "OTG1 is off and DET1 is zeroed before S3 suspend proceeds");

		// Aborted S3 resumes transitions: OTG1 is cleanly off so single-pipe DET0 expansion and reprobe work.
		s3hw.transitionsBlocked = false;
		const auto expPlan = rdna4det::plan_single_pipe_crb(0u, 4u, 17u);
		expect(expPlan.status == rdna4det::kOk &&
		       rdna4det::program_multi_pipe_det(dhw, expPlan) == rdna4det::kOk &&
		       sm.on_s3_resume(/*hpdHigh=*/true, 5000ULL) == HpdAction::ScheduleReprobe,
		       "aborted S3 reclaims DET0 cleanly and schedules secondary reprobe onto dark OTG1");
	}
}

void test_multidisplay_fallback_and_agdc_metadata() {
	using namespace rdna4hdmiauto;

	// 1. Multi-display route builder assigns distinct displayIndex (1, 2, 3) across connectors.
	{
		rdna4atom::DisplayTopology topo {};
		topo.valid = true;
		topo.count = 4u;
		topo.dpCount = 2u;
		topo.hdmiCount = 2u;
		for (uint8_t i = 0u; i < 4u; ++i) {
			topo.connectors[i].kind = (i < 2u) ? rdna4atom::ConnectorKind::DisplayPort
			                                   : rdna4atom::ConnectorKind::Hdmi;
			topo.connectors[i].dig = i;
			topo.connectors[i].phy = i;
			topo.connectors[i].hpdIndex = i;
			topo.connectors[i].ddcLine = i;
			topo.connectors[i].maxLinkRateMbps = 8100u;
		}
		SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t n = build_secondary_routes_from_topology(&topo, /*priOtg=*/0u, /*priDig=*/0u,
		                                                        /*priLink=*/0u, /*priHpd=*/0u, routes);
		expect(n == 3u &&
		       routes[0].displayIndex == 1u && routes[1].displayIndex == 2u && routes[2].displayIndex == 3u &&
		       routes[0].otg != routes[1].otg && routes[1].otg != routes[2].otg && routes[0].otg != routes[2].otg,
		       "multi-display topology yields 3 distinct secondary displayIndex & OTG assignments");
	}

	// 2. Dynamic EDID+DPCD/CTA fallback ladder (strictly sink-derived, descending pixel clock, zero hardcoding).
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 1u);
		edid[20] = 0xB5u; // EDID 1.4 digital 10 bpc panel (bits 6:4 = 011)
		// DTD0: 3840x2160@60 (533.25 MHz), DTD1: 2560x1440@60 (241.50 MHz), DTD2: 1920x1080@60 (148.50 MHz).
		writeDtd(edid + 54u, 53325u, 3840u, 160u, 2160u, 62u, 48u, 32u, 3u, 5u, true, false);
		writeDtd(edid + 72u, 24150u, 2560u, 160u, 1440u, 41u, 48u, 32u, 3u, 5u, true, false);
		writeDtd(edid + 90u, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, true, true);
		fixChecksum(edid);

		std::vector<uint8_t> db;
		appendHdmi14Vsdb(db, 60u); // 300 MHz TMDS cap
		appendCtaVics(db, { 16u, 4u }); // 1080p60 + 720p60
		// Colorimetry DB (BT2020RGB) + HDR Static Metadata DB (SMPTE ST 2084 EOTF)
		db.push_back(static_cast<uint8_t>((7u << 5) | 3u)); // Extended tag: Colorimetry (5)
		db.push_back(0x05u);
		db.push_back(0xC0u); // BT2020_YCC | BT2020_RGB
		db.push_back(0x00u);
		db.push_back(static_cast<uint8_t>((7u << 5) | 3u)); // Extended tag: HDR Static Metadata (6)
		db.push_back(0x06u);
		db.push_back(0x05u); // SDR + PQ (bit 2 = 0x04)
		db.push_back(0x01u);
		initCtaExt(edid + 128u, db);

		// DP fallback ladder: HBR3 4-lane supports all 3 DTD timings in descending pixel clock order.
		rdna4aux::DpcdCaps dpcd {};
		dpcd.valid = true;
		dpcd.dpcdRev = 0x14u;
		dpcd.maxLinkRate = 0x1Eu;
		dpcd.maxLaneCount = 4u;
		dpcd.dscSupported = true;
		const SecondaryFallbackLadder dpLad = build_dp_fallback_ladder(edid, 256u, dpcd, 8100u);
		expect(dpLad.count >= 3u &&
		       dpLad.modes[0].timing.width == 3840u &&
		       dpLad.modes[1].timing.width == 2560u &&
		       dpLad.modes[2].timing.width == 1920u &&
		       dpLad.modes[0].pixelClockKhz > dpLad.modes[1].pixelClockKhz &&
		       dpLad.modes[1].pixelClockKhz > dpLad.modes[2].pixelClockKhz,
		       "DP dynamic fallback ladder orders sink EDID timings strictly descending by pixel clock");

		// Narrower DPCD sink (HBR 2-lane) dynamically filters out modes exceeding link bandwidth.
		rdna4aux::DpcdCaps narrowDpcd = dpcd;
		narrowDpcd.maxLinkRate = 0x0Au;
		narrowDpcd.maxLaneCount = 2u;
		const SecondaryFallbackLadder narrowLad = build_dp_fallback_ladder(edid, 256u, narrowDpcd, 8100u);
		expect(narrowLad.count >= 1u && narrowLad.modes[0].timing.width == 1920u,
		       "DP dynamic fallback ladder filters out modes exceeding sink DPCD link capacity");

		// HDMI fallback ladder under 300 MHz TMDS cap filters out 533 MHz 4K and orders 1440p -> 1080p -> 720p.
		ScdcProbe scdc {};
		scdc.attempted = true;
		scdc.readable = false;
		const SecondaryFallbackLadder hdmiLad = build_hdmi_fallback_ladder(edid, 256u, scdc, false);
		expect(hdmiLad.count >= 2u &&
		       hdmiLad.modes[0].pixelClockKhz <= 300000u &&
		       hdmiLad.modes[0].pixelClockKhz > hdmiLad.modes[1].pixelClockKhz,
		       "HDMI dynamic fallback ladder respects sink TMDS cap and orders rungs descending");

		// Fallback abort policy: immediate abort on HPD drop, dead bus/budget/stopping/budget timeout;
		// continues stepping down on recoverable link/mode failures within budget.
		expect(!should_abort_secondary_fallback(true, Reason::PipeBringupFailed, 400ULL, kSecondaryFallbackBudgetMs, false),
		       "fallback continues stepping down on PipeBringupFailed within budget with HPD high");
		expect(!should_abort_secondary_fallback(true, Reason::FrlUnsupported, 400ULL, kSecondaryFallbackBudgetMs, false),
		       "fallback continues stepping down on FrlUnsupported within budget with HPD high");
		expect(should_abort_secondary_fallback(false, Reason::PipeBringupFailed, 100ULL, kSecondaryFallbackBudgetMs, false),
		       "fallback aborts immediately when HPD drops");
		expect(should_abort_secondary_fallback(true, Reason::BadEdid, 100ULL, kSecondaryFallbackBudgetMs, false),
		       "fallback aborts immediately on AUX/DDC BadEdid failure");
		expect(should_abort_secondary_fallback(true, Reason::CrbBudgetInsufficient, 100ULL, kSecondaryFallbackBudgetMs, false),
		       "fallback aborts immediately on CRB/DET budget exhaustion");
		expect(should_abort_secondary_fallback(true, Reason::PipeBringupFailed, kSecondaryFallbackBudgetMs, kSecondaryFallbackBudgetMs, false),
		       "fallback aborts immediately when monotonic time budget is reached");
		expect(should_abort_secondary_fallback(true, Reason::PipeBringupFailed, 100ULL, kSecondaryFallbackBudgetMs, true),
		       "fallback aborts immediately on driver stop/S3 transition");

		// 3. Per-display AGDC port state reflects real sink EDID/DPCD/HDR/bpc metadata instead of static 8bpc SDR.
		SecondaryRoute dpRt {};
		dpRt.otg = 1u; dpRt.dig = 1u; dpRt.link = 1u; dpRt.hpd = 1u; dpRt.auxLine = 1u; dpRt.isDp = true;
		const rdna4_agdc_port_state dpAgdc =
		    build_secondary_agdc_port_state(dpRt, dpLad.modes[0], edid, 256u, &dpcd, 0x1Eu, 4u);
		expect(dpAgdc.valid == 1u && dpAgdc.connected == 1u && dpAgdc.is_dp == 1u &&
		       dpAgdc.has_aux == 1u && dpAgdc.has_ddc == 0u &&
		       dpAgdc.sink_max_bpc == 10u && dpAgdc.hdr_capable == 1u &&
		       dpAgdc.dsc_supported == 1u && dpAgdc.trained_link_rate == 0x1Eu &&
		       dpAgdc.trained_lanes == dpLad.modes[0].dpLanes &&
		       dpAgdc.h_positive == 1u && dpAgdc.v_positive == 0u && dpAgdc.max_pipes == 4u,
		       "DP secondary AGDC state publishes real sink max_bpc, HDR capability, DSC, link rate, and sync polarity");

		SecondaryRoute hdmiRt {};
		hdmiRt.otg = 2u; hdmiRt.dig = 2u; hdmiRt.link = 2u; hdmiRt.hpd = 2u; hdmiRt.ddcLine = 2u; hdmiRt.isDp = false;
		const rdna4_agdc_port_state hdmiAgdc =
		    build_secondary_agdc_port_state(hdmiRt, hdmiLad.modes[0], edid, 256u, nullptr, 0u, 4u);
		expect(hdmiAgdc.valid == 1u && hdmiAgdc.connected == 1u && hdmiAgdc.is_dp == 0u &&
		       hdmiAgdc.has_aux == 0u && hdmiAgdc.has_ddc == 1u &&
		       hdmiAgdc.sink_max_bpc == 10u && hdmiAgdc.hdr_capable == 1u &&
		       hdmiAgdc.dsc_supported == 0u && hdmiAgdc.trained_link_rate == 0u,
		       "HDMI secondary AGDC state distinguishes HDMI/DDC transport and sink capabilities");
	}

	// 4. DualDisplayStateMachine: short-pulse wake from Faulted after cooldown + 3rd display plug while Active.
	{
		DualDisplayStateMachine sm {};
		sm.init(true);
		expect(sm.begin_boot_probe(true, true), "wake test enters Probing");
		sm.complete_probe({}, {}, false, false, Reason::PipeBringupFailed, /*nowMs=*/1000ULL);
		expect(sm.state == DualDisplayState::Faulted && sm.faultedAtMs == 1000ULL, "faultedAtMs recorded");
		// Short pulse before cooldown is suppressed (prevents post-PHY-disable bounce storms).
		expect(sm.on_hpd_event(true, 1000ULL + kShortPulseWakeCooldownMs - 1ULL, true) == HpdAction::None &&
		       !sm.reprobePending,
		       "short-pulse wake before cooldown stays suppressed");
		// Short pulse at/after cooldown schedules debounced reprobe so sleeping monitor wakes without replug.
		expect(sm.on_hpd_event(true, 1000ULL + kShortPulseWakeCooldownMs, true) == HpdAction::ScheduleReprobe &&
		       sm.reprobePending && sm.poll_reprobe_due(1000ULL + kShortPulseWakeCooldownMs + sm.debounceMs),
		       "short-pulse wake after cooldown wakes sleeping Faulted display without cable replug");

		// Exhaust consecutive failure cap: further short-pulse wakes are bounded and refused.
		sm.complete_probe({}, {}, false, false, Reason::PipeBringupFailed, 4000ULL);
		expect(sm.on_hpd_event(true, 7000ULL, true) == HpdAction::ScheduleReprobe &&
		       sm.poll_reprobe_due(7300ULL), "2nd bounded wake permitted");
		sm.complete_probe({}, {}, false, false, Reason::PipeBringupFailed, 8000ULL);
		expect(sm.consecutiveFailures >= sm.maxConsecutiveFailures, "retry cap reached");
		expect(sm.on_hpd_event(true, 20000ULL, true) == HpdAction::None,
		       "short-pulse wake stops once maxConsecutiveFailures is reached");

		// Reset on unplug, bring up HPD1 Active, then long-plug HPD2 schedules reprobe for 3rd display.
		expect(sm.on_hpd_event(false, 21000ULL, false) == HpdAction::None && sm.consecutiveFailures == 0u,
		       "unplug resets failure counter");
		expect(sm.begin_boot_probe(true, true), "re-probe after replug");
		SecondaryRoute rt1 {};
		rt1.otg = 1u; rt1.dig = 1u; rt1.link = 1u; rt1.pll = 1u; rt1.hpd = 1u; rt1.isDp = true; rt1.fromAtomBios = true;
		HdmiNegotiatedMode okMode {};
		okMode.ok = true; okMode.isDp = true; okMode.dpLanes = 4u;
		sm.complete_probe(rt1, okMode, true, true, Reason::Ok, 22000ULL);
		expect(sm.state == DualDisplayState::Active, "HPD1 Active");
		expect(sm.on_hpd_event_for_pin(/*hpd=*/2u, /*senseHigh=*/true, 23000ULL, /*isShortPulse=*/false) == HpdAction::ScheduleReprobe &&
		       sm.reprobePending && sm.reprobeHpd == 2u,
		       "long HPD plug on additional free port while Active schedules multi-display reprobe");
	}

	// 5. disable_secondary_link_hw rolls back Step 1 PHY/DIG/SYMCLK/DCCG/DTO/OPTC/OTG without touching primary OTG0.
	{
		struct RollbackHw {
			std::unordered_map<uint64_t, uint32_t> regs;
			uint32_t phyDisableCount = 0u;
			uint32_t dmubOffCount = 0u;
			static uint64_t key(uint32_t seg, uint32_t off) { return (static_cast<uint64_t>(seg) << 32) | off; }
			uint32_t rd(uint32_t seg, uint32_t off) const {
				auto it = regs.find(key(seg, off));
				return (it != regs.end()) ? it->second : 0u;
			}
			bool wr(uint32_t seg, uint32_t off, uint32_t val) {
				if (seg == 2u && off >= rdna4modeset::kSeg2Otg0Control &&
				    ((off - rdna4modeset::kSeg2Otg0Control) % rdna4modeset::kSeg2OtgStride) == 0u) {
					if ((val & 1u) == 0u) val &= ~(1u << 16);
				}
				regs[key(seg, off)] = val;
				return true;
			}
		} hwState;

		// Primary active on OTG0/DIG0/LINK0, secondary live on OTG1/DIG1/LINK1.
		hwState.regs[RollbackHw::key(2u, rdna4modeset::kSeg2Otg0Control)] = 0x10001u;
		hwState.regs[RollbackHw::key(2u, rdna4modeset::kSeg2Otg0Control + rdna4modeset::kSeg2OtgStride)] = 0x10001u;
		hwState.regs[RollbackHw::key(2u, rdna4modeset::kSeg2Dig0BeEnCntl)] = 1u;
		hwState.regs[RollbackHw::key(2u, rdna4modeset::kSeg2Dig0BeEnCntl + rdna4modeset::kSeg2DigStride)] = 1u;
		hwState.regs[RollbackHw::key(2u, rdna4modeset::kSeg2Dig0FeEnCntl)] = 1u;
		hwState.regs[RollbackHw::key(2u, rdna4modeset::kSeg2Dig0FeEnCntl + rdna4modeset::kSeg2DigStride)] = 1u;
		hwState.regs[RollbackHw::key(2u, kSeg2DccgGateDisable3)] =
		    dccg_gate_disable3_mask(0u) | dccg_gate_disable3_mask(1u);
		hwState.regs[RollbackHw::key(1u, kSeg1DccgGateDisable5)] = (1u << 0) | (1u << 1);
		hwState.regs[RollbackHw::key(1u, rdna4modeset::kSeg1SymClkAClkEn + 0u)] = 0x111u;
		hwState.regs[RollbackHw::key(1u, rdna4modeset::kSeg1SymClkAClkEn + 1u)] = 0x111u;

		rdna4modeset::Hw hw {};
		hw.cookie = &hwState;
		hw.rdSeg = [](void *c, uint32_t s, uint32_t o) -> uint32_t { return static_cast<RollbackHw *>(c)->rd(s, o); };
		hw.wrSeg = [](void *c, uint32_t s, uint32_t o, uint32_t v) -> bool { return static_cast<RollbackHw *>(c)->wr(s, o, v); };
		hw.delayUs = [](void *, uint32_t) {};
		hw.phyControl = [](void *c, uint32_t action, uint8_t, uint8_t, uint8_t, uint8_t) -> bool {
			if (action == 2u) ++static_cast<RollbackHw *>(c)->phyDisableCount;
			return true;
		};

		SecondaryRoute secRt {};
		secRt.otg = 1u; secRt.dig = 1u; secRt.link = 1u; secRt.pll = 1u; secRt.hpd = 1u; secRt.isDp = true;

		expect(!disable_secondary_link_hw(hw, secRt, /*primaryOtg=*/1u),
		       "disable_secondary_link_hw refuses colliding primaryOtg");
		expect(disable_secondary_link_hw(hw, secRt, /*primaryOtg=*/0u) &&
		       hwState.phyDisableCount == 1u &&
		       hwState.rd(2u, rdna4modeset::kSeg2Dig0BeEnCntl + rdna4modeset::kSeg2DigStride) == 0u &&
		       hwState.rd(2u, rdna4modeset::kSeg2Dig0FeEnCntl + rdna4modeset::kSeg2DigStride) == 0u &&
		       (hwState.rd(2u, rdna4modeset::kSeg2Otg0Control + rdna4modeset::kSeg2OtgStride) & 0x10001u) == 0u &&
		       hwState.rd(2u, kSeg2DccgGateDisable3) ==
		           (dccg_gate_disable3_mask(0u) | dccg_gate_disable3_mask(1u)) &&
		       hwState.rd(1u, kSeg1DccgGateDisable5) == ((1u << 0) | (1u << 1)) &&
		       hwState.rd(2u, rdna4modeset::kSeg2Otg0Control) == 0x10001u &&
		       hwState.rd(2u, rdna4modeset::kSeg2Dig0BeEnCntl) == 1u &&
		       hwState.rd(2u, rdna4modeset::kSeg2Dig0FeEnCntl) == 1u,
		       "8b/10b disable_secondary_link_hw disables secondary PHY/DIG/OTG without touching HPO CNTL3 bits");

		// UHBR teardown with resolved non-identity (hpoSe=2, hpoLe=1) on otg=2/link=2 must
		// clear DTBCLK_P2 + DPSTREAMCLK2 + SYMCLK32_SE2/LE1 while leaving DCCG_GATE_DISABLE_CNTL3
		// SYMCLK32 root-gate disables ungated (DCN 4.01 root_clock_optimization=0).
		{
			RollbackHw uhbrHw;
			const uint32_t priMask = dccg_gate_disable3_hpo_mask(/*se=*/0u, /*le=*/2u);
			const uint32_t secMask = dccg_gate_disable3_hpo_mask(/*se=*/2u, /*le=*/1u);
			uhbrHw.regs[RollbackHw::key(2u, kSeg2DccgGateDisable3)] = priMask | secMask;
			uhbrHw.regs[RollbackHw::key(1u, kSeg1DccgGateDisable5)] = (1u << 0) | (1u << 2) | (3u << 10);
			uhbrHw.regs[RollbackHw::key(1u, rdna4uhbr::kSeg1DpstreamclkCntl)] = (2u | 8u) << 8;
			uhbrHw.regs[RollbackHw::key(1u, rdna4uhbr::kSeg1Symclk32SeCntl)] = (1u | 8u) << 8;
			uhbrHw.regs[RollbackHw::key(1u, rdna4uhbr::kSeg1Symclk32LeCntl)] = (1u | 8u) << 4;
			rdna4modeset::Hw uhw {};
			uhw.cookie = &uhbrHw;
			uhw.rdSeg = [](void *c, uint32_t s, uint32_t o) -> uint32_t { return static_cast<RollbackHw *>(c)->rd(s, o); };
			uhw.wrSeg = [](void *c, uint32_t s, uint32_t o, uint32_t v) -> bool { return static_cast<RollbackHw *>(c)->wr(s, o, v); };
			uhw.delayUs = [](void *, uint32_t) {};
			uhw.phyControl = [](void *, uint32_t, uint8_t, uint8_t, uint8_t, uint8_t) -> bool { return true; };
			SecondaryRoute uhbrRt {};
			uhbrRt.otg = 2u; uhbrRt.dig = 2u; uhbrRt.link = 2u; uhbrRt.pll = 2u; uhbrRt.hpd = 2u; uhbrRt.isDp = true;
			expect(disable_secondary_link_hw(uhw, uhbrRt, /*primaryOtg=*/0u, /*dpRateCode=*/0x01u,
			                                 /*dpLanes=*/4u, false, 0xFFFFFFFFu, 0xFFFFFFFFu,
			                                 /*hpoSe=*/2u, /*hpoLe=*/1u) &&
			       uhbrHw.rd(2u, kSeg2DccgGateDisable3) == (priMask | secMask) &&
			       uhbrHw.rd(1u, kSeg1DccgGateDisable5) == ((1u << 0) | (1u << 2) | (3u << 10)) &&
			       uhbrHw.rd(1u, rdna4uhbr::kSeg1DpstreamclkCntl) == 0u &&
			       uhbrHw.rd(1u, rdna4uhbr::kSeg1Symclk32SeCntl) == 0u &&
			       uhbrHw.rd(1u, rdna4uhbr::kSeg1Symclk32LeCntl) == 0u,
			       "UHBR disable_secondary_link_hw stops HPO stream/symbol clocks without root-gating CNTL3/5");
		}
	}
}

void test_primary_cold_routes_pcon_and_dp_plus_fallback() {
	using namespace rdna4hdmiauto;

	// 1. Primary cold-bringup routes from AtomBIOS topology (unlit GPU): displayIndex==0,
	//    OTG0/pipe0 allocated, and preferredHpd rotated to slot 0.
	{
		rdna4atom::DisplayTopology topo {};
		topo.valid = true;
		topo.hasGpioLut = true;
		topo.count = 3u;
		topo.dpCount = 2u;
		topo.hdmiCount = 1u;
		topo.connectors[0].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[0].dig = 0u; topo.connectors[0].phy = 0u;
		topo.connectors[0].ddcLine = 0u; topo.connectors[0].hpdIndex = 0u;
		topo.connectors[1].kind = rdna4atom::ConnectorKind::Hdmi;
		topo.connectors[1].dig = 1u; topo.connectors[1].phy = 1u;
		topo.connectors[1].ddcLine = 1u; topo.connectors[1].hpdIndex = 1u;
		topo.connectors[2].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[2].dig = 2u; topo.connectors[2].phy = 2u;
		topo.connectors[2].ddcLine = 2u; topo.connectors[2].hpdIndex = 2u;

		SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t n = build_primary_cold_routes_from_topology(&topo, routes, /*preferredHpd=*/2u);
		expect(n == 3u, "primary cold-bringup discovers all 3 AtomBIOS connectors");
		expect(routes[0].hpd == 2u && routes[0].dig == 2u && routes[0].isDp &&
		       routes[0].displayIndex == 0u && routes[0].otg == 0u,
		       "preferredHpd=2 rotated to slot 0 with displayIndex=0 and OTG0");
		for (uint32_t i = 0u; i < n; ++i) {
			expect(routes[i].displayIndex == 0u && routes[i].otg == 0u,
			       "all primary cold-bringup routes target displayIndex=0 / OTG0");
		}

		// Null topology fallback still synthesizes primary DP/HDMI candidates and honors preferredHpd.
		SecondaryRoute fb[rdna4det::kNumPipes] {};
		const uint32_t nFb = build_primary_cold_routes_from_topology(nullptr, fb, /*preferredHpd=*/1u);
		expect(nFb == rdna4det::kNumPipes && fb[0].hpd == 1u && fb[0].displayIndex == 0u && !fb[0].fromAtomBios,
		       "null topology primary cold-bringup fallback honors preferredHpd");
	}

	// 2. Passive DP++ route conversion preserves DIG/link/OTG/HPD while switching to HDMI/I2C DDC.
	{
		SecondaryRoute dpRt {};
		dpRt.otg = 1u; dpRt.dig = 2u; dpRt.link = 2u; dpRt.pll = 2u;
		dpRt.hpd = 2u; dpRt.auxLine = 2u; dpRt.ddcLine = 2u; dpRt.isDp = true;
		const SecondaryRoute dpp = route_as_passive_dp_plus_hdmi(dpRt);
		expect(!dpp.isDp && dpp.otg == 1u && dpp.dig == 2u && dpp.link == 2u &&
		       dpp.hpd == 2u && dpp.ddcLine == 2u,
		       "route_as_passive_dp_plus_hdmi converts DP route to passive DP++ HDMI/I2C route");
	}

	// 3. PCON DPCD caps in secondary DP probe & fallback ladder.
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 0u);
		// 3840x2160@60 (533.25 MHz)
		writeDtd(edid + 54u, 53325u, 3840u, 160u, 2160u, 62u, 48u, 32u, 3u, 5u, true, false);
		// 1920x1080@60 (148.5 MHz)
		writeDtd(edid + 72u, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u, true, true);
		fixChecksum(edid);

		rdna4aux::DpcdCaps pcon {};
		pcon.valid = true;
		pcon.dpcdRev = 0x14u;
		pcon.maxLinkRate = 0x1eu;
		pcon.maxLaneCount = 4u;
		pcon.enhancedFraming = true;
		pcon.downstreamPortPresent = true;
		pcon.downstreamPortType = 2u;
		pcon.downstreamDetailedCap = true;
		pcon.dfpCapsValid = true;
		pcon.dfpType = rdna4aux::kDfpTypeHdmi; // HDMI (3)
		pcon.dfpMaxTmdsClockKhz = 340000u; // HDMI 1.4 TMDS PCON
		pcon.dfpMaxBpc = 8u;
		pcon.sinkCountValid = true;
		pcon.sinkCount = 0u;

		// Empty branch (SINK_COUNT=0) -> Reason::Unplugged.
		const auto empty = probe_and_select_dp_mode(edid, 128u, pcon, 13500u);
		expect(!empty.ok && empty.reason == Reason::Unplugged,
		       "PCON branch with SINK_COUNT=0 fails closed with Reason::Unplugged");

		// Connected 340 MHz HDMI 1.4 TMDS PCON caps 4K60 (533 MHz) down to 1080p60 (148.5 MHz).
		pcon.sinkCount = 1u;
		const auto cap340 = probe_and_select_dp_mode(edid, 128u, pcon, 13500u);
		expect(cap340.ok && cap340.timing.width == 1920u && cap340.timing.height == 1080u,
		       "340 MHz TMDS PCON rejects 533 MHz 4K60 and selects 1080p60");

		// Connected 600 MHz HDMI 2.0 TMDS PCON admits 4K60 (533 MHz) cleanly.
		pcon.dfpMaxTmdsClockKhz = 600000u;
		const auto cap600 = probe_and_select_dp_mode(edid, 128u, pcon, 13500u);
		expect(cap600.ok && cap600.timing.width == 3840u && cap600.timing.height == 2160u,
		       "600 MHz TMDS PCON admits 533 MHz 4K60 cleanly");
	}
	// 4. Tri-state HPD sense classification and persistent secondary slot sizing.
	{
		expect(classify_hpd_sense(0xFFFFFFFFu) == HpdSenseSample::Unavailable,
		       "0xFFFFFFFF unreadable HPD sense classifies as Unavailable (never Disconnected)");
		expect(classify_hpd_sense(0x00000000u) == HpdSenseSample::Disconnected,
		       "0x00000000 HPD sense classifies as Disconnected");
		expect(classify_hpd_sense(rdna4hpd::kHpdConnectedMask) == HpdSenseSample::Connected,
		       "HPD sense connected bits (0x12) classify as Connected");
		expect(kUnplugSettleMs >= 1000u && kUnplugSettlePollMs > 0u && kUnplugSettlePollMs <= kUnplugSettleMs,
		       "unplug confirmation debounce bounds are valid");
		expect(persistent_secondary_slot_count(0u) == 0u &&
		       persistent_secondary_slot_count(2u) == 2u &&
		       persistent_secondary_slot_count(3u) == 3u &&
		       persistent_secondary_slot_count(6u) == 4u &&
		       persistent_secondary_slot_count(3u, 2u) == 2u,
		       "persistent_secondary_slot_count clamps non-primary routes to slot capacity");
		expect(secondary_det_reserve_segs(0u, false, 1u) == 0u &&
		       secondary_det_reserve_segs(1u, false, 1u) == 10u &&
		       secondary_det_reserve_segs(2u, false, 1u) == 12u &&
		       secondary_det_reserve_segs(3u, false, 1u) == 15u &&
		       secondary_det_reserve_segs(1u, true, 1u) == 6u &&
		       secondary_det_reserve_segs(2u, true, 1u) == 10u,
		       "secondary_det_reserve_segs splits CRB fairly across active pipes");
	}
	// 5. PrimaryLiveTiming preserves explicit porch/sync/pitch fields and aligns pitch when omitted.
	{
		const auto lt = normalize_primary_live_timing(
		    false, 3840u, 2160u, 4400u, 2250u, 594000000ULL, 8u, 176u, 88u, 8u, 10u, 0u);
		expect(lt.fromHardware && !lt.isDp && lt.width == 3840u && lt.height == 2160u &&
		       lt.hFront == 176u && lt.hSync == 88u && lt.vFront == 8u && lt.vSync == 10u &&
		       lt.pitchPixels == 3840u && lt.pixelClockKhz == 594000u,
		       "normalize_primary_live_timing preserves explicit HDMI porch/sync and aligns pitch");
		const auto ltPitch = normalize_primary_live_timing(
		    true, 2560u, 1600u, 2720u, 1646u, 268500000ULL, 10u, 48u, 32u, 3u, 6u, 2624u);
		expect(ltPitch.fromHardware && ltPitch.isDp && ltPitch.pitchPixels == 2624u && ltPitch.bpc == 10u,
		       "normalize_primary_live_timing preserves live HUBP pitch and bpc");

		// Standard OTG register decode + non-zero sync start offset.
		const auto decStd = decode_primary_otg_timing(
		    /*hTotalReg=*/2719u,
		    /*hBlankSeReg=*/(112u << 16) | 2672u,
		    /*hSyncAReg=*/(42u << 16) | 10u,
		    /*vTotalReg=*/1799u,
		    /*vBlankSeReg=*/(197u << 16) | 1797u,
		    /*vSyncAReg=*/(8u << 16) | 2u);
		expect(decStd.hTotal == 2720u && decStd.hActive == 2560u &&
		       decStd.hFront == 48u && decStd.hSync == 32u &&
		       decStd.vTotal == 1800u && decStd.vActive == 1600u &&
		       decStd.vFront == 3u && decStd.vSync == 6u,
		       "decode_primary_otg_timing decodes standard registers and non-zero sync starts");

		// Wrapped blanking interval (blank_start < blank_end) still yields exact active/front/sync.
		const auto decWrap = decode_primary_otg_timing(
		    /*hTotalReg=*/2199u,
		    /*hBlankSeReg=*/(300u << 16) | 20u,
		    /*hSyncAReg=*/(152u << 16) | 108u,
		    /*vTotalReg=*/1124u,
		    /*vBlankSeReg=*/(55u << 16) | 10u,
		    /*vSyncAReg=*/(19u << 16) | 14u);
		expect(decWrap.hTotal == 2200u && decWrap.hActive == 1920u &&
		       decWrap.hFront == 88u && decWrap.hSync == 44u &&
		       decWrap.vTotal == 1125u && decWrap.vActive == 1080u &&
		       decWrap.vFront == 4u && decWrap.vSync == 5u,
		       "decode_primary_otg_timing handles wrapped blanking intervals cleanly");

		// Implausible DTO clocks (>2.5 GHz, <20 Hz, or >540 Hz) fall back to 60 Hz estimate;
		// legitimate high-refresh clocks (e.g. 240 Hz) are preserved.
		expect(!primary_pixel_clock_plausible_hz(3000000000ULL, 2720u, 1800u) &&
		       !primary_pixel_clock_plausible_hz(50000000ULL, 2720u, 1800u) &&
		       !primary_pixel_clock_plausible_hz(2400000000ULL, 2200u, 1125u) &&
		       primary_pixel_clock_plausible_hz(1175050000ULL, 2720u, 1800u),
		       "primary_pixel_clock_plausible_hz rejects scaled/over-range DTO clocks and admits 240Hz");
		const auto ltBadClk = normalize_primary_live_timing(
		    true, 2560u, 1600u, 2720u, 1800u, 3200000000ULL, 10u, 48u, 32u, 3u, 6u, 2560u);
		expect(ltBadClk.fromHardware && ltBadClk.pixelClockKhz == 293760u,
		       "normalize_primary_live_timing replaces >2.5 GHz DTO clock with 60 Hz estimate");
	}
}

void test_multiblock_hfeeodb_hfscdb_and_eddc_i2c() {
	using namespace rdna4hdmiauto;

	auto fixCsum = [](uint8_t blk[128]) {
		uint8_t s = 0u;
		for (size_t i = 0u; i < 127u; ++i) s = static_cast<uint8_t>(s + blk[i]);
		blk[127] = static_cast<uint8_t>(0u - s);
	};

	// 1. 4-block (512 B) HF-EEODB EDID with HF-VSDB (FRL6 + VRR + ALLM/FVA/QMS + DSC 1.2a) in Block 2
	//    and HDR10 + BT.2020 + >16 VICs spread across Blocks 1 and 3.
	uint8_t edid4[512] {};
	edid4[0] = 0x00u; edid4[1] = 0xFFu; edid4[2] = 0xFFu; edid4[3] = 0xFFu;
	edid4[4] = 0xFFu; edid4[5] = 0xFFu; edid4[6] = 0xFFu; edid4[7] = 0x00u;
	edid4[18] = 1u; edid4[19] = 4u; edid4[20] = 0xA5u;
	edid4[126] = 1u; // Overridden by HF-EEODB=3 -> 4 blocks total
	fixCsum(edid4);

	// Block 1: CTA with HF-EEODB=3 + HDMI 1.4 VSDB (300 MHz) + 18 SVDs (filling >16)
	uint8_t *b1 = edid4 + 128u;
	b1[0] = 0x02u; b1[1] = 0x03u;
	size_t p1 = 4u;
	b1[p1++] = 0xE2u; b1[p1++] = 0x78u; b1[p1++] = 3u; // HF-EEODB: 3 ext blocks (4 total)
	b1[p1++] = 0x67u; b1[p1++] = 0x03u; b1[p1++] = 0x0Cu; b1[p1++] = 0x00u;
	b1[p1++] = 0x10u; b1[p1++] = 0x00u; b1[p1++] = 0x38u; b1[p1++] = 60u; // 300 MHz TMDS
	b1[p1++] = static_cast<uint8_t>((2u << 5) | 18u);
	static constexpr uint8_t kVics1[18] = {
		1u, 2u, 3u, 4u, 16u, 17u, 18u, 19u, 31u, 32u, 33u, 34u, 60u, 61u, 62u, 63u, 64u, 93u
	};
	for (uint8_t v : kVics1) b1[p1++] = v;
	b1[2] = static_cast<uint8_t>(p1);
	fixCsum(b1);

	// Block 2: CTA with full 13-byte HF-VSDB (0xC45DD8) carrying FRL6, VRR 48..160Hz, ALLM/FVA/QMS, DSC 1.2a (4 slices@400MHz or 8@340MHz, 10/12bpc, FRL6, 8KB chunk)
	uint8_t *b2 = edid4 + 256u;
	b2[0] = 0x02u; b2[1] = 0x03u;
	size_t p2 = 4u;
	b2[p2++] = static_cast<uint8_t>((3u << 5) | 13u); // VSDB len=13
	b2[p2++] = 0xD8u; b2[p2++] = 0x5Du; b2[p2++] = 0xC4u; // HDMI Forum OUI
	b2[p2++] = 0x01u; // Version 1
	b2[p2++] = 120u;  // Max_TMDS_Character_Rate = 600 MHz
	b2[p2++] = 0x80u; // SCDC_Present
	b2[p2++] = 0x60u; // Max_FRL_Rate = 6 (48 Gbps)
	b2[p2++] = 0x82u; // FVA(bit7) | ALLM(bit1)
	b2[p2++] = 48u;   // VRRmin = 48 Hz (bits [5:0])
	b2[p2++] = 160u;  // VRRmax[7:0] = 160 Hz
	b2[p2++] = 0x83u; // DSC_1p2(bit7) | DSC_10bpc(bit0) | DSC_12bpc(bit1)
	b2[p2++] = 0x65u; // DSC_Max_FRL_Rate=6 (bits[7:4]) | DSC_Max_Slices=5 (8@400MHz, bits[3:0])
	b2[p2++] = 0x47u; // QMS(bit6) | DSC_TotalChunkKBytes=7 -> (7+1)*1024 = 8192 B
	b2[2] = static_cast<uint8_t>(p2);
	fixCsum(b2);

	// Block 3: CTA with 4K60 VIC 97 (TMDS 594 MHz) & 4K120 VIC 118 (>600 MHz FRL)
	uint8_t *b3 = edid4 + 384u;
	b3[0] = 0x02u; b3[1] = 0x03u;
	b3[4] = static_cast<uint8_t>((2u << 5) | 2u);
	b3[5] = 97u;  // 3840x2160@60Hz (594 MHz)
	b3[6] = 118u; // 3840x2160@120Hz (1188 MHz)
	b3[2] = 7u;
	fixCsum(b3);

	HdmiSinkCaps caps {};
	expect(parse_hdmi_cta_caps(edid4, sizeof(edid4), &caps), "4-block HF-EEODB caps parsed");
	expect(caps.isHdmi && caps.hasHfVsdb && caps.scdcPresent && caps.maxFrlRateCode == 6u,
	       "Block 2 HF-VSDB FRL6 & SCDC parsed");
	expect(caps.fvaSupported && caps.allmSupported && caps.qmsSupported &&
	       caps.vrrMinHz == 48u && caps.vrrMaxHz == 160u,
	       "Block 2 HF-VSDB VRR/ALLM/FVA/QMS parsed");
	expect(caps.dsc12Supported && caps.dsc10bpc && caps.dsc12bpc &&
	       caps.dscMaxFrlRateCode == 6u && caps.dscMaxSlicesCode == 5u &&
	       caps.dscTotalChunkKBytesValid && caps.dscTotalChunkKBytes == 7u,
	       "Block 2 HF-VSDB DSC 1.2a capabilities parsed");

	// Streaming >16 VICs across Blocks 1 & 3 selects 4K60 VIC 97 from Block 3!
	ScdcProbe scdcOk {};
	scdcOk.attempted = true; scdcOk.readable = true; scdcOk.sinkVersion = 1u;
	const HdmiNegotiatedMode neg = probe_and_select_hdmi_mode(edid4, sizeof(edid4), scdcOk);
	expect(neg.ok && neg.timing.width == 3840u && neg.timing.height == 2160u &&
	       ((neg.timing.refreshMilliHz() + 500u) / 1000u) == 60u,
	       "probe_and_select_hdmi_mode discovers Block 3 VIC 97 (>16 SVDs) on 4-block HF-EEODB");

	// 2. CTA-861-H HF-SCDB (extended tag 0x79) without HF-VSDB in Block 2 parses identically.
	memset(b2, 0, 128u);
	b2[0] = 0x02u; b2[1] = 0x03u;
	p2 = 4u;
	b2[p2++] = static_cast<uint8_t>((7u << 5) | 13u); // Ext tag 7, len=13 (ext byte + 2 reserved + 10 body bytes)
	b2[p2++] = 0x79u; // HF-SCDB
	b2[p2++] = 0x00u; // reserved
	b2[p2++] = 0x00u; // reserved
	b2[p2++] = 0x01u; // Version 1
	b2[p2++] = 120u;  // 600 MHz TMDS
	b2[p2++] = 0x80u; // SCDC_Present
	b2[p2++] = 0x50u; // Max_FRL_Rate = 5 (40 Gbps)
	b2[p2++] = 0x82u; // FVA | ALLM
	b2[p2++] = 40u;   // VRRmin = 40
	b2[p2++] = 144u;  // VRRmax = 144
	b2[p2++] = 0x81u; // DSC_1p2 | DSC_10bpc
	b2[p2++] = 0x53u; // DSC_Max_FRL_Rate=5 | DSC_Max_Slices=3 (4@340MHz)
	b2[p2++] = 0x03u; // DSC_TotalChunkKBytes=3 -> 4096 B
	b2[2] = static_cast<uint8_t>(p2);
	fixCsum(b2);

	HdmiSinkCaps scdbCaps {};
	expect(parse_hdmi_cta_caps(edid4, sizeof(edid4), &scdbCaps) &&
	       scdbCaps.hasHfScdb && !scdbCaps.hasHfVsdb &&
	       scdbCaps.scdcPresent && scdbCaps.maxFrlRateCode == 5u &&
	       scdbCaps.vrrMinHz == 40u && scdbCaps.vrrMaxHz == 144u &&
	       scdbCaps.dsc12Supported && scdbCaps.dsc10bpc && !scdbCaps.dsc12bpc &&
	       scdbCaps.dscMaxFrlRateCode == 5u && scdbCaps.dscMaxSlicesCode == 3u &&
	       scdbCaps.dscTotalChunkKBytesValid && scdbCaps.dscTotalChunkKBytes == 3u,
	       "CTA-861-H HF-SCDB (ext 0x79) in Block 2 parses FRL5 + VRR + DSC 1.2a");

	// 3. Mock DC_I2C hardware test for rdna4dr::ddc_read_edid_multiblock (4-block E-DDC + segment 0x60 NACK fallback).
	struct MockEddcBus {
		const uint8_t *edid { nullptr };
		size_t totalBlocks { 0u };
		bool nackSegPtr { false };
		uint8_t curSeg { 0u };
		uint8_t curOff { 0u };
		uint32_t dataIdx { 0u };
		bool reading { false };
		bool gotNack { false };
		uint32_t segWrites { 0u };
		uint32_t lastTxCount { 0u };
		uint8_t txBuf[16] {};
		uint32_t txLen { 0u };

		uint32_t arbState { 0u };

		uint32_t rd(uint32_t seg, uint32_t off) {
			if (seg == 1u && off == RDNA4DR_MICROSECOND_TIME_BASE_DIV) return 24u;
			if (seg != 2u) return 0u;
			if (off == RDNA4DR_I2C_ARBITRATION) return arbState;
			if (off == RDNA4DR_I2C_SW_STATUS) {
				uint32_t st = RDNA4DR_ST_DONE;
				if (gotNack) st |= RDNA4DR_ST_NACK;
				return st;
			}
			if (off == RDNA4DR_I2C_DATA) {
				const size_t blk = static_cast<size_t>(curSeg) * 2u + ((curOff >= 128u) ? 1u : 0u);
				const size_t byteIdx = (curOff & 0x7Fu) + dataIdx;
				++dataIdx;
				if (blk < totalBlocks && byteIdx < 128u) {
					return static_cast<uint32_t>(edid[blk * 128u + byteIdx]) << RDNA4DR_DATA_SHIFT;
				}
				return 0u;
			}
			return 0u;
		}
		void wr2(uint32_t off, uint32_t val) {
			if (off == RDNA4DR_I2C_ARBITRATION) {
				if ((val & RDNA4DR_ARB_SW_DONE_USING) != 0u) {
					arbState = 0u;
				} else if ((val & RDNA4DR_ARB_SW_USE_REQ) != 0u) {
					arbState = (1u << RDNA4DR_ARB_RW_STATUS_SHIFT);
				}
			} else if (off == RDNA4DR_I2C_CONTROL) {
				if ((val & RDNA4DR_CTL_GO) != 0u) {
					gotNack = false;
					if (txLen >= 2u && txBuf[0] == 0x60u) {
						++segWrites;
						if (nackSegPtr) {
							gotNack = true;
						} else {
							curSeg = txBuf[1];
						}
					} else if (txLen >= 2u && txBuf[0] == 0xA0u) {
						curSeg = 0u;
						curOff = txBuf[1];
					}
					if (txLen >= 4u && txBuf[0] == 0x60u && txBuf[2] == 0xA0u) {
						curOff = txBuf[3];
					}
					dataIdx = 0u;
				} else if ((val & RDNA4DR_CTL_SOFT_RESET) != 0u) {
					txLen = 0u;
				}
			} else if (off == RDNA4DR_I2C_DATA) {
				if ((val & RDNA4DR_DATA_INDEX_WRITE) != 0u) {
					if ((val & RDNA4DR_DATA_READ) != 0u) {
						dataIdx = 0u;
					} else {
						txLen = 0u;
						txBuf[txLen++] = static_cast<uint8_t>((val >> RDNA4DR_DATA_SHIFT) & 0xFFu);
					}
				} else if ((val & RDNA4DR_DATA_READ) == 0u) {
					if (txLen < sizeof(txBuf)) {
						txBuf[txLen++] = static_cast<uint8_t>((val >> RDNA4DR_DATA_SHIFT) & 0xFFu);
					}
				}
			}
		}
		bool refused() const { return false; }
		void delay_us(uint32_t) {}
	};

	uint8_t i2cOut[1024] {};
	size_t i2cLen = 0u;
	bool i2cWrapped = false;
	bool i2cSegNack = false;
	MockEddcBus busOk {};
	busOk.edid = edid4;
	busOk.totalBlocks = 4u;
	expect(rdna4dr::ddc_read_edid_multiblock(busOk, /*line=*/0u, i2cOut, 8u, &i2cLen, &i2cWrapped, &i2cSegNack) == RDNA4DR_OK &&
	       i2cLen == 512u && !i2cWrapped && !i2cSegNack && busOk.segWrites >= 2u &&
	       memcmp(i2cOut, edid4, 512u) == 0,
	       "ddc_read_edid_multiblock reads 4-block HF-EEODB over line 0 with segment 0x60 writes");

	MockEddcBus busNack {};
	busNack.edid = edid4;
	busNack.totalBlocks = 4u;
	busNack.nackSegPtr = true;
	memset(i2cOut, 0, sizeof(i2cOut));
	expect(rdna4dr::ddc_read_edid_multiblock(busNack, /*line=*/2u, i2cOut, 8u, &i2cLen, &i2cWrapped, &i2cSegNack) == RDNA4DR_OK &&
	       i2cLen == 256u && !i2cWrapped && i2cSegNack && memcmp(i2cOut, edid4, 256u) == 0,
	       "ddc_read_edid_multiblock falls back cleanly to 256 B on segment 0x60 NACK");
}

void test_primary_hotplug_secondary_isolation_and_otg_reset() {
	using namespace rdna4hdmiauto;

	// 1. build_primary_cold_routes_from_topology must strictly exclude active secondary HPD/DIG/link/OTG.
	{
		rdna4atom::DisplayTopology topo {};
		topo.valid = true;
		topo.count = 3u;
		topo.connectors[0].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[0].dig = 1u; topo.connectors[0].phy = 1u;
		topo.connectors[0].hpdIndex = 1u; topo.connectors[0].ddcLine = 1u;
		topo.connectors[1].kind = rdna4atom::ConnectorKind::Hdmi;
		topo.connectors[1].dig = 2u; topo.connectors[1].phy = 2u;
		topo.connectors[1].hpdIndex = 2u; topo.connectors[1].ddcLine = 2u;
		topo.connectors[2].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[2].dig = 0u; topo.connectors[2].phy = 0u;
		topo.connectors[2].hpdIndex = 0u; topo.connectors[2].ddcLine = 0u;

		SecondaryRoute out[rdna4det::kNumPipes] {};
		// Secondary owns HPD2/DIG2/LINK2/OTG2; even if preferredHpd=2, primary must NEVER select DIG2/HPD2!
		const uint32_t n = build_primary_cold_routes_from_topology(
		    &topo, out, /*preferredHpd=*/2u,
		    /*excludedHpdMask=*/(1u << 2u),
		    /*excludedDigMask=*/(1u << 2u),
		    /*excludedLinkMask=*/(1u << 2u),
		    /*excludedOtgMask=*/(1u << 2u));
		bool sawExcluded = false;
		for (uint32_t i = 0u; i < n; ++i) {
			if (out[i].hpd == 2u || out[i].dig == 2u || out[i].link == 2u || out[i].otg == 2u) {
				sawExcluded = true;
			}
		}
		expect(n == 2u && !sawExcluded && out[0].otg == 0u && out[0].hpd == 1u && out[1].hpd == 0u,
		       "primary cold routes strictly exclude active secondary HPD2/DIG2/LINK2/OTG2");

		// If secondary owns OTG0 as well, primary selects free OTG1 instead of colliding on OTG0.
		SecondaryRoute out2[rdna4det::kNumPipes] {};
		const uint32_t n2 = build_primary_cold_routes_from_topology(
		    &topo, out2, /*preferredHpd=*/1u,
		    /*excludedHpdMask=*/(1u << 2u),
		    /*excludedDigMask=*/(1u << 2u),
		    /*excludedLinkMask=*/(1u << 2u),
		    /*excludedOtgMask=*/(1u << 0u) | (1u << 2u));
		expect(n2 == 2u && out2[0].otg == 1u && out2[0].hpd == 1u,
		       "primary cold routes pick free OTG1 when OTG0 and OTG2 are occupied");
	}

	// 2. plan_primary_cold_crb_preserving_siblings preserves live sibling DET2 instead of clobbering it to 0.
	{
		struct MockDet {
			uint32_t otg2Ctrl { 0x00010201u };
			uint32_t optc2Src { 0xFFF20000u };
			uint32_t compbuf { 0x00040101u }; // COMPBUF=1
			uint32_t det2 { 0x00000D0Du };    // DET2=13 active
		} md {};
		rdna4det::Hw dhw {};
		dhw.cookie = &md;
		dhw.rdSeg2 = [](void *c, uint32_t off) -> uint32_t {
			const auto *m = static_cast<const MockDet *>(c);
			if (off == rdna4det::kSeg2Otg0Control + 2u * rdna4det::kSeg2OtgStride) return m->otg2Ctrl;
			if (off == rdna4det::kSeg2Optc0DataSrcSel + 2u * rdna4det::kSeg2OdmStride) return m->optc2Src;
			if (off == rdna4det::kSeg2CompbufCtrl) return m->compbuf;
			if (off == rdna4det::kSeg2Det0Ctrl + 2u) return m->det2;
			return 0u;
		};
		const rdna4det::CrbPlan crb = plan_primary_cold_crb_preserving_siblings(dhw, /*primaryPipe=*/0u, 4u);
		expect(crb.status == rdna4det::kOk && crb.compbufSegs == 1u &&
		       crb.detSegs[2] == 13u && crb.detSegs[0] == 7u &&
		       (crb.compbufSegs + crb.detSegs[0] + crb.detSegs[2]) == rdna4det::kHardwareCrbBudgetSegs,
		       "primary cold CRB preserves active sibling DET2=13 and allocates remaining DET0=7");

		// Without any active sibling, uses full single-pipe budget (COMPBUF=4, DET0=17).
		md.otg2Ctrl = 0x00000200u;
		const rdna4det::CrbPlan single = plan_primary_cold_crb_preserving_siblings(dhw, /*primaryPipe=*/0u, 4u);
		expect(single.status == rdna4det::kOk && single.compbufSegs == 4u &&
		       single.detSegs[0] == 17u && single.detSegs[2] == 0u,
		       "primary cold CRB keeps full 4+17 single-pipe budget when no sibling is active");
	}

	// 3. bringup_secondary_dp_link cleanly stops an already-running reused OTG0 (from prior HDMI PHYPLL)
	//    before switching OTG0_PIXEL_RATE_CNTL to DP_DTO (0x1090).
	{
		MockSecDpHw mock;
		mock.init(/*aux=*/1u, /*hpd=*/1u, /*dig=*/1u);
		mock.otgInst = 0u;
		mock.regs[MockSecDpHw::key(2u, rdna4hdmiauto::kSeg2Domain0PgStatus + 0u)] = 0u; // DOMAIN0 already ON
		mock.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Otg0ClkCtrl)] = 0x00000103u; // OTG0_CLK_ON already set
		mock.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Otg0Control)] = 0x00010201u; // OTG0 already running (HDMI)
		mock.regs[MockSecDpHw::key(1u, rdna4modeset::kSeg1Otg0PixRateCntl)] = 0x0fe20000u; // PHYPLL mode (DP_DTO off)

		SecondaryRoute route {};
		route.otg = 0u; route.dig = 1u; route.link = 1u; route.pll = 1u;
		route.hpd = 1u; route.ddcLine = 1u; route.auxLine = 1u; route.isDp = true;

		rdna4aux::DpcdCaps caps {};
		caps.valid = true; caps.maxLinkRate = 0x1eu; caps.maxLaneCount = 4u; caps.enhancedFraming = true;

		HdmiNegotiatedMode mode {};
		mode.ok = true; mode.isDp = true; mode.dpLinkRate = 0x1eu; mode.dpLanes = 4u; mode.bpc = 8u;
		mode.timing = rdna4edidmodes::makeCvtRb2Timing(2560u, 1600u, 60u);
		mode.pixelClockKhz = static_cast<uint32_t>((mode.timing.pixelClockHz + 500ULL) / 1000ULL);

		uint8_t trainedRate = 0u;
		SecondaryDpBringupDiag diag {};
		const bool ok = bringup_secondary_dp_link(
		    mock.makeHw(), route, caps, mode, 720000000u, &trainedRate, &diag);
		expect(ok &&
		       (mock.rd(1u, rdna4modeset::kSeg1Otg0PixRateCntl) & 0x1090u) == 0x1090u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Otg0Control) & 0x00010001u) == 0x00010001u &&
		       (mock.rd(2u, rdna4modeset::kSeg2Dig0FeCntl + 1u * rdna4modeset::kSeg2DigStride) & 7u) == 0u,
		       "bringup_secondary_dp_link cleanly resets already-active OTG0 and activates DP_DTO (0x1090)");
	}

	// Transport label reported in Garnet,MultiDisplayMode distinguishes HDMI-FRL from HDMI-TMDS.
	expect(std::strcmp(secondary_transport_label(true, false, false), "DP") == 0 &&
	       std::strcmp(secondary_transport_label(false, true, true), "HDMI-FRL") == 0 &&
	       std::strcmp(secondary_transport_label(false, true, false), "HDMI-TMDS") == 0 &&
	       std::strcmp(secondary_transport_label(false, false, false), "DVI-TMDS") == 0 &&
	       std::strcmp(secondary_short_transport_label(true, false), "DP") == 0 &&
	       std::strcmp(secondary_short_transport_label(false, true), "HDMI-FRL") == 0 &&
	       std::strcmp(secondary_short_transport_label(false, false), "HDMI") == 0,
	       "MultiDisplayMode transport labels accurately report HDMI-FRL vs HDMI-TMDS/DVI-TMDS/DP");

	// Secondary HDMI AGDC port state propagates HF-VSDB DSC support and active DSC BPP.
	{
		SecondaryRoute r {};
		r.isDp = false;
		r.ddcLine = 2u;
		HdmiNegotiatedMode m {};
		m.caps.valid = true;
		m.caps.isHdmi = true;
		m.caps.dsc12Supported = true;
		m.bpc = 10u;
		m.dscEnabled = true;
		m.dscSlices = 4u;
		m.dscBppX16 = 192u;
		const rdna4_agdc_port_state st = build_secondary_agdc_port_state(r, m, nullptr, 0u, nullptr, 0u, 4u);
		expect(st.dsc_supported == 1u && st.dsc_active == 1u && st.dsc_bpp_x16 == 192u,
		       "build_secondary_agdc_port_state exposes HDMI DSC support, active flag, and BPP");
	}
}

void test_secondary_scanout_lit_dpms_and_runpm() {
	using namespace rdna4hdmiauto;

	// 1. Single-display (no secondary active): DPMS blank immediately allows UCLK unpin & RunPM.
	SecondaryScanoutTracker tr {};
	expect(!tr.any_active() && !tr.any_scanout_lit(),
	       "empty SecondaryScanoutTracker reports neither active nor scanout-lit");
	expect(garnets3::dpms_may_unpin_uclk(/*primaryBlanked=*/true, tr.any_scanout_lit()) &&
	       garnets3::gpu_active_display_count(/*primaryActive=*/false, tr.any_scanout_lit()) == 0u &&
	       runpm_may_suspend_displays(/*primaryActive=*/false, tr.any_scanout_lit()),
	       "single-display DPMS blank unpins UCLK and allows RunPM");

	// 2. Dual-display DPMS blank (primary blanks FIRST, then secondary retires flips + asserts HUBP_BLANK_EN):
	tr.set_slot_active(0u);
	expect(tr.any_active() && tr.any_scanout_lit(),
	       "newly brought-up secondary slot is both active and scanout-lit");

	// Primary blanks while secondary is still scanning out (or audio stopped without HUBP_BLANK_EN).
	expect(!garnets3::dpms_may_unpin_uclk(/*primaryBlanked=*/true, tr.any_scanout_lit()) &&
	       garnets3::gpu_active_display_count(/*primaryActive=*/false, tr.any_scanout_lit()) == 1u &&
	       !runpm_may_suspend_displays(/*primaryActive=*/false, tr.any_scanout_lit()),
	       "unblanked secondary keeps UCLK pinned and refuses RunPM even when primary is blanked");

	// Fail closed if flips retired without HUBP_BLANK_EN or HUBP_BLANK_EN without flip retirement.
	tr.record_blank_result(0u, /*flipsRetired=*/true, /*hubpBlankedOk=*/false);
	expect(tr.any_active() && tr.any_scanout_lit() &&
	       !garnets3::dpms_may_unpin_uclk(true, tr.any_scanout_lit()),
	       "failed HUBP_BLANK_EN keeps secondary scanout-lit fail-closed");
	tr.record_blank_result(0u, /*flipsRetired=*/false, /*hubpBlankedOk=*/true);
	expect(tr.any_active() && tr.any_scanout_lit() &&
	       !garnets3::dpms_may_unpin_uclk(true, tr.any_scanout_lit()),
	       "unretired flips keep secondary scanout-lit fail-closed");

	// Both flips retired AND HUBP_BLANK_EN drained -> scanout_lit drops false while any_active() stays true!
	tr.record_blank_result(0u, /*flipsRetired=*/true, /*hubpBlankedOk=*/true);
	expect(tr.any_active() && !tr.any_scanout_lit(),
	       "completed secondary DPMS blank clears scanout-lit while keeping pipe ownership active");
	expect(garnets3::dpms_may_unpin_uclk(/*primaryBlanked=*/true, tr.any_scanout_lit()) &&
	       garnets3::gpu_active_display_count(/*primaryActive=*/false, tr.any_scanout_lit()) == 0u &&
	       runpm_may_suspend_displays(/*primaryActive=*/false, tr.any_scanout_lit()),
	       "dual-display DPMS blank unpins UCLK and clears RunPM display-active once secondary HUBP blank completes");

	// 3. Reverse transition: secondary wakes FIRST while primary remains DPMS-blanked.
	//    Order: begin_unblank() -> scanout_lit=true (RunPM refused, UCLK pin required) -> pin UCLK -> clear HUBP_BLANK_EN -> finish_unblank().
	expect(secondary_unblank_requires_uclk_pin(tr.slots[0].active),
	       "secondary unblank requires UCLK re-pin before clearing HUBP_BLANK_EN");
	expect(tr.begin_unblank(0u), "begin_unblank succeeds on active blanked slot");
	expect(tr.any_scanout_lit() &&
	       !garnets3::dpms_may_unpin_uclk(/*primaryBlanked=*/true, tr.any_scanout_lit()) &&
	       garnets3::gpu_active_display_count(/*primaryActive=*/false, tr.any_scanout_lit()) == 1u &&
	       !runpm_may_suspend_displays(/*primaryActive=*/false, tr.any_scanout_lit()),
	       "begin_unblank immediately marks slot lit and blocks DPMS UCLK unpin / RunPM before HUBP unblanks");

	// Failed UCLK pin or failed HUBP unblank rolls back cleanly to blanked state.
	tr.finish_unblank(0u, /*ok=*/false);
	expect(tr.any_active() && !tr.any_scanout_lit(),
	       "failed secondary unblank restores prior blanked scanout state");

	// Successful secondary unblank keeps slot lit after finish_unblank(true).
	expect(tr.begin_unblank(0u), "retry begin_unblank succeeds");
	tr.finish_unblank(0u, /*ok=*/true);
	expect(tr.any_active() && tr.any_scanout_lit() &&
	       !garnets3::dpms_may_unpin_uclk(true, tr.any_scanout_lit()),
	       "completed secondary unblank stays scanout-lit");

	// 4. Triple-display DPMS & hotplug: blanking slot 0 while slot 1 stays unblanked keeps scanout-lit true.
	tr.set_slot_active(1u);
	tr.record_blank_result(0u, true, true);
	expect(tr.any_scanout_lit() &&
	       !runpm_may_suspend_displays(false, tr.any_scanout_lit()) &&
	       !garnets3::dpms_may_unpin_uclk(true, tr.any_scanout_lit()),
	       "one remaining unblanked secondary slot keeps UCLK pinned and refuses RunPM");
	tr.record_blank_result(1u, true, true);
	expect(tr.any_active() && !tr.any_scanout_lit() &&
	       garnets3::dpms_may_unpin_uclk(true, tr.any_scanout_lit()),
	       "blanking all active secondary slots clears scanout-lit");

	// Hotplug probe or active teardown while displays are blank immediately fails closed (scanout-lit = true).
	tr.probing = true;
	expect(tr.any_scanout_lit() && !runpm_may_suspend_displays(false, tr.any_scanout_lit()),
	       "secondary hotplug probe immediately marks scanout-lit and refuses RunPM");
	tr.probing = false;
	tr.teardownInProgress = true;
	expect(tr.any_scanout_lit() && !runpm_may_suspend_displays(false, tr.any_scanout_lit()),
	       "in-progress secondary teardown fails closed on DPMS UCLK unpin and RunPM");
	tr.teardownInProgress = false;
	tr.clear_slot(0u);
	tr.clear_slot(1u);
	expect(!tr.any_active() && !tr.any_scanout_lit(),
	       "clearing all secondary slots leaves tracker inactive and unlit");

	// 5. S3 suspend clears both active and scanout-lit.
	tr.set_slot_active(0u);
	tr.s3Suspended = true;
	expect(!tr.any_active() && !tr.any_scanout_lit(),
	       "S3 suspend suppresses secondary active and scanout-lit predicates");
}

void test_secondary_same_timing_fmt_and_dp_hdr_exit_hold() {
	using namespace rdna4hdmiauto;

	// 1. Secondary same-timing programPlaneFormat preserves 6-bpc, honors DVI dynamic-expansion disable,
	//    and omits FMT_RGB_RANDOM_ENABLE on YCbCr 4:2:0.
	{
		struct MockFmtHw {
			std::unordered_map<uint64_t, uint32_t> regs;
			uint32_t deniedWrites = 0u;
			static uint64_t key(uint32_t seg, uint32_t off) {
				return (static_cast<uint64_t>(seg) << 32) | off;
			}
			uint32_t rd(uint32_t seg, uint32_t off) {
				if (seg == 2u && off == rdna4modeset::kSeg2Otg0MasterLock + 2u * rdna4modeset::kSeg2OtgStride) {
					const uint32_t v = regs[key(seg, off)];
					return (v & 1u) ? (v | rdna4modeset::kOtgLockStatusMask) : v;
				}
				return regs[key(seg, off)];
			}
			bool wr(uint32_t seg, uint32_t off, uint32_t val) {
				if (!MockSecDpHw::allowed(seg, off)) {
					++deniedWrites;
					return false;
				}
				regs[key(seg, off)] = val;
				return true;
			}
			rdna4modeset::Hw makeHw() {
				rdna4modeset::Hw hw {};
				hw.cookie = this;
				hw.rdSeg = [](void *c, uint32_t s, uint32_t o) { return static_cast<MockFmtHw *>(c)->rd(s, o); };
				hw.wrSeg = [](void *c, uint32_t s, uint32_t o, uint32_t v) { return static_cast<MockFmtHw *>(c)->wr(s, o, v); };
				hw.delayUs = [](void *, uint32_t) {};
				return hw;
			}
		} fmtHw;

		constexpr uint32_t kPipe = 2u;
		const uint32_t hb = kPipe * rdna4modeset::kSeg2HubpStride;
		const uint32_t cb = kPipe * rdna4modeset::kSeg2CnvcStride;
		const uint32_t fb = kPipe * rdna4modeset::kSeg2FmtStride;
		fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2OptcDataSrcSel + kPipe * rdna4modeset::kSeg2OdmStride)] =
		    0xFFF00000u | (kPipe << 16);
		fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2HubpRet0Control + hb)] = 0x00e40000u;
		fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Hubp0SurfConfig + hb)] = 8u;
		fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Cnvc0PixFmt + cb)] = 8u;
		fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Cnvc0FmtCntl + cb)] = 0x24000100u;

		// DVI TMDS 8-bpc: dynamic expansion disabled (0u), RGB spatial dither kept.
		expect(rdna4modeset::programPlaneFormat(
		           fmtHw.makeHw(), kPipe, 0, rdna4modeset::normalizeLinkBpc(8u), /*fmtIsDvi=*/true, /*fmtIsRgb=*/true),
		       "secondary DVI TMDS same-timing programPlaneFormat succeeds");
		expect(fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + fb)] ==
		           rdna4modeset::fmtBitDepthControl(8u, true) &&
		       fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Fmt0DynExpCntl + fb)] == 0u,
		       "secondary DVI TMDS sets FMT_DYNAMIC_EXP_CNTL=0 while synchronizing 8-bpc FMT");

		// HDMI YCbCr 4:2:0 10-bpc: clears FMT_RGB_RANDOM_ENABLE bit 14.
		expect(rdna4modeset::programPlaneFormat(
		           fmtHw.makeHw(), kPipe, 1, rdna4modeset::normalizeLinkBpc(10u), /*fmtIsDvi=*/false, /*fmtIsRgb=*/false),
		       "secondary HDMI Y420 same-timing programPlaneFormat succeeds");
		expect(fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + fb)] ==
		           rdna4modeset::fmtBitDepthControl(10u, false) &&
		       (fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + fb)] & (1u << 14)) == 0u,
		       "secondary HDMI Y420 same-timing programPlaneFormat clears FMT_RGB_RANDOM_ENABLE");

		// Secondary DP 6-bpc: normalizeLinkBpc(6u) stays 6-bpc instead of upgrading to 8-bpc.
		expect(rdna4modeset::programPlaneFormat(
		           fmtHw.makeHw(), kPipe, 0, rdna4modeset::normalizeLinkBpc(6u), /*fmtIsDvi=*/false, /*fmtIsRgb=*/true),
		       "secondary DP 6-bpc same-timing programPlaneFormat succeeds");
		expect(fmtHw.regs[MockFmtHw::key(2u, rdna4modeset::kSeg2Fmt0BitDepthCntl + fb)] ==
		           rdna4modeset::fmtBitDepthControl(6u, true) &&
		       fmtHw.deniedWrites == 0u,
		       "secondary DP same-timing programPlaneFormat preserves 6-bpc FMT encoding");
	}

	// 2. Secondary DP HDR10 exit hold uses bounded >=2-frame hdr_exit_sdr_hold_us and yields/re-acquires
	//    the exclusive display lease cleanly across sleeps >= 1 ms.
	{
		struct LeaseDelayMock {
			MockSecDpHw dp {};
			bool leaseHeld = true;
			uint32_t leaseReleases = 0u;
			uint32_t leaseReacquires = 0u;
			uint32_t sleepUsTotal = 0u;
			bool mmioWithoutLease = false;
			bool sleptWhileHoldingLease = false;
		} ld {};
		ld.dp.init(/*aux=*/2u, /*hpd=*/2u, /*dig=*/2u);
		const uint32_t db = 2u * rdna4modeset::kSeg2DigStride;
		ld.dp.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Dp0MsaMisc + db)] = rdna4modeset::kDpMsaMiscVscColorimetry;
		ld.dp.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Dp0SecCntl + db)] =
		    rdna4modeset::kDpSecStreamEnable | rdna4modeset::kDpSecGsp0Enable | rdna4modeset::kDpSecGsp3Enable;

		rdna4modeset::Hw hw {};
		hw.cookie = &ld;
		hw.rdSeg = [](void *c, uint32_t seg, uint32_t off) -> uint32_t {
			auto *m = static_cast<LeaseDelayMock *>(c);
			if (!m->leaseHeld) {
				m->leaseHeld = true;
				++m->leaseReacquires;
			}
			return m->dp.rd(seg, off);
		};
		hw.wrSeg = [](void *c, uint32_t seg, uint32_t off, uint32_t val) -> bool {
			auto *m = static_cast<LeaseDelayMock *>(c);
			if (!m->leaseHeld) {
				m->leaseHeld = true;
				++m->leaseReacquires;
			}
			return m->dp.wr(seg, off, val);
		};
		hw.delayUs = [](void *c, uint32_t us) {
			auto *m = static_cast<LeaseDelayMock *>(c);
			if (us >= 1000u) {
				if (m->leaseHeld) {
					m->leaseHeld = false;
					++m->leaseReleases;
				}
				if (m->leaseHeld) m->sleptWhileHoldingLease = true;
				m->sleepUsTotal += us;
			}
		};

		rdna4aux::ActiveOutput dpOut {};
		dpOut.found = true;
		dpOut.isDp = true;
		dpOut.otg = 2u;
		dpOut.dig = 2u;
		dpOut.link = 2u;
		dpOut.aux = 2u;
		dpOut.hpd = 2u;

		const uint32_t hold60Us = rdna4modeset::hdr_exit_sdr_hold_us(60000u);
		expect(hold60Us >= 2u * rdna4modeset::frame_period_us(60000u) &&
		       hold60Us <= rdna4modeset::kHdrExitMaxSdrHoldUs,
		       "hdr_exit_sdr_hold_us(60Hz) enforces bounded >=2-frame CTA-861.3 SDR hold");
		expect(rdna4modeset::exitHdr10Signaling(hw, dpOut, hold60Us),
		       "secondary DP exitHdr10Signaling with bounded SDR hold succeeds");
		expect(ld.sleepUsTotal >= hold60Us && ld.leaseReleases >= 1u && ld.leaseReacquires >= 1u &&
		       !ld.sleptWhileHoldingLease && !ld.mmioWithoutLease && ld.dp.deniedWrites == 0u,
		       "secondary DP HDR10 exit hold yields display lease across >=1 ms sleep and re-acquires cleanly");
		expect((ld.dp.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Dp0MsaMisc + db)] &
		        rdna4modeset::kDpMsaMiscVscColorimetry) == 0u &&
		       (ld.dp.regs[MockSecDpHw::key(2u, rdna4modeset::kSeg2Dp0SecCntl + db)] &
		        (rdna4modeset::kDpSecGsp0Enable | rdna4modeset::kDpSecGsp3Enable)) == 0u,
		       "secondary DP HDR10 exit clears VSC colorimetry and GSP0/GSP3 after bounded SDR hold");
	}
}

void test_darkwake_primary_exclusion_and_dpms_deferral() {
	using namespace rdna4hdmiauto;

	// 1. Pack/unpack + resolve_primary_exclusion: live overrides reserved; DPMS-blanked
	//    (liveFound=false) falls back to primary FB's reserved output so secondary never
	//    hijacks primary's DIG/link/HPD during DarkWake or display sleep.
	{
		const uint32_t packed = pack_reserved_primary_output(/*otg=*/0u, /*dig=*/1u, /*link=*/1u, /*hpd=*/1u);
		PrimaryExclusion unp {};
		expect(unpack_reserved_primary_output(packed, &unp) && unp.valid &&
		       unp.otg == 0u && unp.dig == 1u && unp.link == 1u && unp.hpd == 1u,
		       "pack/unpack reserved primary output round-trips exact OTG/DIG/link/HPD");

		PrimaryExclusion empty {};
		expect(!unpack_reserved_primary_output(0xFFFFFFFFu, &empty) && !empty.valid &&
		       empty.otg == 0xFFu && empty.dig == 0xFFu && empty.link == 0xFFu && empty.hpd == 0xFFu,
		       "0xFFFFFFFF packed reserved output decodes as invalid");

		const PrimaryExclusion blankedEx = resolve_primary_exclusion(
		    /*liveFound=*/false, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
		    /*reservedValid=*/true, unp.otg, unp.dig, unp.link, unp.hpd);
		expect(blankedEx.valid && blankedEx.otg == 0u && blankedEx.dig == 1u &&
		       blankedEx.link == 1u && blankedEx.hpd == 1u,
		       "DPMS-blanked primary falls back to reserved OTG/DIG/link/HPD");

		const PrimaryExclusion liveEx = resolve_primary_exclusion(
		    /*liveFound=*/true, /*liveOtg=*/0u, /*liveDig=*/2u, /*liveLink=*/2u, /*liveHpd=*/2u,
		    /*reservedValid=*/true, 0u, 1u, 1u, 1u);
		expect(liveEx.valid && liveEx.dig == 2u && liveEx.link == 2u && liveEx.hpd == 2u,
		       "live primary detection takes precedence over stale reserved output");

		// Verify AtomBIOS secondary route builder excludes reserved primary DP (DIG1/PHY1/HPD1)
		// when primary OTG0 is DPMS-blanked and keeps HDMI (DIG2/PHY2/HPD2) available.
		rdna4atom::DisplayTopology topo {};
		topo.valid = true;
		topo.count = 3u;
		topo.connectors[0].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[0].dig = 0u; topo.connectors[0].phy = 0u; topo.connectors[0].hpdIndex = 0u; topo.connectors[0].ddcLine = 0u; topo.connectors[0].maxLinkRateMbps = 8100u;
		topo.connectors[1].kind = rdna4atom::ConnectorKind::DisplayPort;
		topo.connectors[1].dig = 1u; topo.connectors[1].phy = 1u; topo.connectors[1].hpdIndex = 1u; topo.connectors[1].ddcLine = 1u; topo.connectors[1].maxLinkRateMbps = 8100u;
		topo.connectors[2].kind = rdna4atom::ConnectorKind::Hdmi;
		topo.connectors[2].dig = 2u; topo.connectors[2].phy = 2u; topo.connectors[2].hpdIndex = 2u; topo.connectors[2].ddcLine = 2u; topo.connectors[2].maxLinkRateMbps = 12000u;
		SecondaryRoute routes[rdna4det::kNumPipes] {};
		const uint32_t n = build_secondary_routes_from_topology(
		    &topo, /*primaryOtg=*/0u, blankedEx.dig, blankedEx.link, blankedEx.hpd, routes);
		expect(n == 2u, "topology builder yields 2 non-primary routes while primary is DPMS-blanked");
		bool sawPrimaryDp = false;
		bool sawSecondaryHdmi = false;
		for (uint32_t i = 0u; i < n; ++i) {
			if (routes[i].dig == 1u || routes[i].link == 1u || routes[i].hpd == 1u) sawPrimaryDp = true;
			if (!routes[i].isDp && routes[i].dig == 2u && routes[i].hpd == 2u) sawSecondaryHdmi = true;
			expect(!route_conflicts_primary(routes[i], 0u, blankedEx.dig, blankedEx.link, blankedEx.hpd),
			       "every secondary route avoids DPMS-blanked primary resources");
		}
		expect(!sawPrimaryDp && sawSecondaryHdmi,
		       "DPMS-blanked primary DP connector is excluded and HDMI secondary route is preserved");
	}

	// 2. DarkWake S3 resume while primary is already DPMS-blanked -> defers cleanly
	//    until primary DPMS unblanks (FullWake).
	{
		DualDisplayStateMachine sm {};
		sm.init(true);
		SecondaryRoute r {};
		r.otg = 2u; r.dig = 2u; r.link = 2u; r.pll = 2u; r.hpd = 2u; r.ddcLine = 2u;
		HdmiNegotiatedMode m {};
		m.ok = true; m.isHdmiMode = true;
		expect(sm.begin_boot_probe(true, true), "boot probe enters Probing");
		sm.complete_probe(r, m, true, true);
		expect(sm.state == DualDisplayState::Active, "secondary active before S3");
		expect(sm.on_s3_suspend() && sm.wasActiveBeforeS3, "S3 suspend records active secondary");

		// DarkWake: primary already DPMS-blanked when autoSecondaryResumeFromS3 runs.
		expect(sm.on_s3_resume(/*hpdHigh=*/false, 1000ULL, /*primaryDpmsBlanked=*/true) == HpdAction::None &&
		       sm.deferredForPrimaryDpms && sm.state == DualDisplayState::DpmsOff && !sm.s3Suspended,
		       "DarkWake S3 resume with blanked primary defers secondary instead of probing");

		// FullWake: primary DPMS unblanks -> schedules deferred secondary reprobe.
		expect(sm.on_primary_dpms_unblank(2000ULL) == HpdAction::ScheduleReprobe &&
		       !sm.deferredForPrimaryDpms && sm.reprobePending && sm.state == DualDisplayState::Unplugged,
		       "primary DPMS unblank triggers deferred secondary reprobe");
		expect(sm.poll_reprobe_due(2000ULL + sm.debounceMs) && sm.state == DualDisplayState::Probing,
		       "deferred reprobe enters Probing after debounce");
		expect(sm.on_primary_dpms_unblank(3000ULL) == HpdAction::None,
		       "subsequent primary DPMS unblank is a no-op when nothing is deferred");
	}

	// 3. DarkWake race: autoSecondaryResumeFromS3 schedules reprobe before primary blanks,
	//    then primary DPMS-blanks during the 150 ms debounce -> run_probe_and_bringup defers,
	//    and later FullWake (or DarkWake -> S3 -> FullWake) recovers cleanly.
	{
		DualDisplayStateMachine sm {};
		sm.init(true);
		SecondaryRoute r {};
		r.otg = 2u; r.dig = 2u; r.link = 2u; r.pll = 2u; r.hpd = 2u; r.ddcLine = 2u;
		HdmiNegotiatedMode m {};
		m.ok = true; m.isHdmiMode = true;
		expect(sm.begin_boot_probe(true, true), "boot probe enters Probing (race case)");
		sm.complete_probe(r, m, true, true);
		expect(sm.on_s3_suspend(), "S3 suspend before DarkWake race");
		expect(sm.on_s3_resume(/*hpdHigh=*/true, 5000ULL, /*primaryDpmsBlanked=*/false) == HpdAction::ScheduleReprobe,
		       "S3 resume initially schedules reprobe before primary blanks");

		// Primary DPMS-blanks during debounce; worker defers cleanly.
		sm.defer_probe_for_primary_dpms();
		expect(sm.deferredForPrimaryDpms && !sm.reprobePending && sm.state == DualDisplayState::DpmsOff,
		       "mid-debounce primary DPMS blank defers secondary cleanly without faulting");

		// DarkWake goes straight back to S3 without FullWake -> wasActiveBeforeS3 preserved.
		expect(sm.on_s3_suspend() && sm.wasActiveBeforeS3 && !sm.deferredForPrimaryDpms,
		       "DarkWake re-sleep preserves wasActiveBeforeS3 across deferred state");

		// Next wake is FullWake -> schedules reprobe immediately.
		expect(sm.on_s3_resume(/*hpdHigh=*/true, 9000ULL, /*primaryDpmsBlanked=*/false) == HpdAction::ScheduleReprobe &&
		       !sm.deferredForPrimaryDpms,
		       "FullWake after DarkWake re-sleep schedules secondary reprobe");
	}
}

void test_secondary_dp_ext_link_rate_hbr3() {
	using namespace rdna4hdmiauto;

	// 1. effectiveMax8b10bRate / effectiveMaxLanes honor DPCD extended caps (0x2201/0x2202)
	//    while guarding 0xFF garbage bytes and LTTPR lane limits.
	rdna4aux::DpcdCaps dpcd {};
	dpcd.valid = true;
	dpcd.maxLinkRate = 0x14u;     // HBR2 in base DPCD 0x0001
	dpcd.maxLaneCount = 4u;
	dpcd.extMaxLinkRate = 0x1eu;  // HBR3 in extended DPCD 0x2201 (e.g. DP 1.4 4K@120+ monitors)
	dpcd.extMaxLaneCount = 4u;
	expect(rdna4modeset::effectiveMax8b10bRate(dpcd) == 0x1eu &&
	       rdna4modeset::effectiveMaxLanes(dpcd) == 4u,
	       "effectiveMax8b10bRate upgrades HBR2 base DPCD to HBR3 via extMaxLinkRate");

	rdna4aux::DpcdCaps badExt = dpcd;
	badExt.extMaxLinkRate = 0xffu;
	badExt.extMaxLaneCount = 0xffu;
	expect(rdna4modeset::effectiveMax8b10bRate(badExt) == 0x14u &&
	       rdna4modeset::effectiveMaxLanes(badExt) == 4u,
	       "effectiveMax8b10bRate/Lanes ignore 0xFF garbage extended DPCD bytes");

	rdna4aux::DpcdCaps lttpr = dpcd;
	lttpr.lttprPresent = true;
	lttpr.lttprMaxLaneCount = 2u;
	expect(rdna4modeset::effectiveMaxLanes(lttpr) == 2u,
	       "effectiveMaxLanes clamps to LTTPR max lane count when present");
	lttpr.lttprMaxLinkRate = 0x14u;
	expect(rdna4modeset::effectiveMax8b10bRate(lttpr) == 0x14u,
	       "effectiveMax8b10bRate clamps to LTTPR max link rate when present");
	rdna4aux::DpcdCaps noRepeater = lttpr;
	noRepeater.lttprPresent = false;
	expect(rdna4modeset::maxSupportedPixelClockHz(lttpr, 0u, 0u) <
	       rdna4modeset::maxSupportedPixelClockHz(noRepeater, 0u, 0u),
	       "a slower repeater lowers the highest pixel clock the display offers");

	// 2. Build a 2-block EDID: Block 0 DTD1 (non-preferred) has 4K@60Hz (533.25 MHz),
	//    Block 1 DisplayID 2.0 Type VII has 5K@60Hz (5120x2880@60Hz, 940 MHz — fits HBR3 8bpc,
	//    exceeds HBR2). Also test a DisplayID-only 4K@120Hz (1075.8 MHz) EDID directly.
	auto fixCsum = [](uint8_t blk[128]) {
		uint8_t s = 0u;
		for (size_t i = 0u; i < 127u; ++i) s = static_cast<uint8_t>(s + blk[i]);
		blk[127] = static_cast<uint8_t>(0u - s);
	};
	auto fillDisplayIdType7 = [&](uint8_t b1[128], uint32_t pclkKhz,
	                              uint16_t w, uint16_t hbIn, uint16_t hsoIn, uint16_t hswIn,
	                              uint16_t h, uint16_t vbIn, uint16_t vsoIn, uint16_t vswIn) {
		memset(b1, 0, 128u);
		b1[0] = 0x70u; // DisplayID extension tag
		b1[1] = 0x20u; // DisplayID v2.0
		b1[2] = 23u;   // section bytes: 3-byte Type VII header + 20-byte timing descriptor
		b1[3] = 0x00u;
		b1[4] = 0x00u;
		b1[5] = 0x22u; b1[6] = 0x00u; b1[7] = 20u;
		const uint32_t pclkEnc = pclkKhz - 1u;
		uint8_t *t7 = b1 + 8u;
		t7[0] = static_cast<uint8_t>(pclkEnc & 0xFFu);
		t7[1] = static_cast<uint8_t>((pclkEnc >> 8) & 0xFFu);
		t7[2] = static_cast<uint8_t>((pclkEnc >> 16) & 0xFFu);
		t7[3] = 0x00u;
		const uint16_t ha = w - 1u, hb = hbIn - 1u, hso = hsoIn - 1u, hsw = hswIn - 1u;
		const uint16_t va = h - 1u, vb = vbIn - 1u, vso = vsoIn - 1u, vsw = vswIn - 1u;
		t7[4]  = static_cast<uint8_t>(ha & 0xFFu);  t7[5]  = static_cast<uint8_t>(ha >> 8);
		t7[6]  = static_cast<uint8_t>(hb & 0xFFu);  t7[7]  = static_cast<uint8_t>(hb >> 8);
		t7[8]  = static_cast<uint8_t>(hso & 0xFFu); t7[9]  = static_cast<uint8_t>((hso >> 8) | 0x80u);
		t7[10] = static_cast<uint8_t>(hsw & 0xFFu); t7[11] = static_cast<uint8_t>(hsw >> 8);
		t7[12] = static_cast<uint8_t>(va & 0xFFu);  t7[13] = static_cast<uint8_t>(va >> 8);
		t7[14] = static_cast<uint8_t>(vb & 0xFFu);  t7[15] = static_cast<uint8_t>(vb >> 8);
		t7[16] = static_cast<uint8_t>(vso & 0xFFu); t7[17] = static_cast<uint8_t>(vso >> 8);
		t7[18] = static_cast<uint8_t>(vsw & 0xFFu); t7[19] = static_cast<uint8_t>(vsw >> 8);
		uint8_t dsum = 0u;
		for (size_t i = 1u; i < 28u; ++i) dsum = static_cast<uint8_t>(dsum + b1[i]);
		b1[28] = static_cast<uint8_t>(0u - dsum);
		fixCsum(b1);
	};

	uint8_t edid[256] {};
	edid[0] = 0x00u; edid[1] = 0xFFu; edid[2] = 0xFFu; edid[3] = 0xFFu;
	edid[4] = 0xFFu; edid[5] = 0xFFu; edid[6] = 0xFFu; edid[7] = 0x00u;
	edid[18] = 1u; edid[19] = 4u; edid[20] = 0xA5u;
	// DTD1 (offset 72, non-preferred): 3840x2160@60Hz CVT-RB2 (533.25 MHz)
	uint8_t *d = edid + 72u;
	d[0] = 0x4Du; d[1] = 0xD0u;
	d[2] = static_cast<uint8_t>(3840u & 0xFFu);
	d[3] = static_cast<uint8_t>(160u & 0xFFu);
	d[4] = static_cast<uint8_t>(((3840u >> 8) << 4) | (160u >> 8));
	d[5] = static_cast<uint8_t>(2160u & 0xFFu);
	d[6] = static_cast<uint8_t>(62u & 0xFFu);
	d[7] = static_cast<uint8_t>(((2160u >> 8) << 4) | (62u >> 8));
	d[8] = 48u; d[9] = 32u; d[10] = (3u << 4) | 5u; d[11] = 0u;
	d[17] = 0x1Au;
	edid[126] = 1u;
	fixCsum(edid);
	fillDisplayIdType7(edid + 128u, 940000u, 5120u, 160u, 48u, 32u, 2880u, 82u, 3u, 5u);

	const HdmiNegotiatedMode hbr3Sel = probe_and_select_dp_mode(edid, sizeof(edid), dpcd, 8100u);
	expect(hbr3Sel.ok && hbr3Sel.dpLinkRate == 0x1eu && hbr3Sel.dpLanes == 4u &&
	       hbr3Sel.timing.width == 5120u && hbr3Sel.timing.height == 2880u,
	       "probe_and_select_dp_mode uses extMaxLinkRate=HBR3 to select >HBR2 5K@60Hz mode");

	SecondaryFallbackLadder ladder {};
	build_dp_fallback_ladder_into(edid, sizeof(edid), dpcd, 8100u, &ladder);
	expect(ladder.count >= 2u && ladder.modes[0].dpLinkRate == 0x1eu &&
	       ladder.modes[0].timing.width == 5120u &&
	       ladder.modes[1].dpLinkRate == 0x14u &&
	       ladder.modes[1].timing.width == 3840u,
	       "build_dp_fallback_ladder_into starts at HBR3 5K@60Hz and steps down to HBR2 4K@60Hz");

	// Without extMaxLinkRate, HBR2-only sink still caps cleanly at 4K@60Hz on HBR2.
	rdna4aux::DpcdCaps hbr2Only = dpcd;
	hbr2Only.extMaxLinkRate = 0u;
	const HdmiNegotiatedMode hbr2Sel = probe_and_select_dp_mode(edid, sizeof(edid), hbr2Only, 8100u);
	expect(hbr2Sel.ok && hbr2Sel.dpLinkRate == 0x14u && hbr2Sel.timing.width == 3840u &&
	       ((hbr2Sel.timing.refreshMilliHz() + 500u) / 1000u) == 60u,
	       "HBR2-only DP sink stays capped at 4K@60Hz");

	// 3. DisplayID 4K@120Hz (1,075.8 MHz) fits HBR3 via extMaxLinkRate and is rejected on HBR2-only.
	uint8_t edid120[256] {};
	edid120[0] = 0x00u; edid120[1] = 0xFFu; edid120[2] = 0xFFu; edid120[3] = 0xFFu;
	edid120[4] = 0xFFu; edid120[5] = 0xFFu; edid120[6] = 0xFFu; edid120[7] = 0x00u;
	edid120[18] = 1u; edid120[19] = 4u; edid120[20] = 0xA5u;
	edid120[126] = 1u;
	fixCsum(edid120);
	fillDisplayIdType7(edid120 + 128u, 1075800u, 3840u, 160u, 48u, 32u, 2160u, 82u, 3u, 5u);
	const HdmiNegotiatedMode hbr3_4k120 = probe_and_select_dp_mode(edid120, sizeof(edid120), dpcd, 8100u);
	expect(hbr3_4k120.ok && hbr3_4k120.dpLinkRate == 0x1eu &&
	       hbr3_4k120.timing.width == 3840u &&
	       ((hbr3_4k120.timing.refreshMilliHz() + 500u) / 1000u) == 120u,
	       "probe_and_select_dp_mode admits 4K@120Hz SDR over HBR3 extMaxLinkRate");
	const HdmiNegotiatedMode hbr2_4k120 = probe_and_select_dp_mode(edid120, sizeof(edid120), hbr2Only, 8100u);
	expect(!hbr2_4k120.ok && hbr2_4k120.reason == Reason::NoSafeMode,
	       "HBR2-only sink rejects 4K@120Hz SDR that requires HBR3");

	// SW_LINEAR -> non-DCC SW_64KB_2D skips shrinking live DET (single- or multi-head)
	// while HUBP is still scanning SW_LINEAR; DCC and DET growth still rebalance.
	expect(should_skip_linear_to_tiled_det_shrink(1u, true, 0u, 3u, false, 20u, 4u),
	       "single-head SW_LINEAR -> non-DCC SW_64KB_2D keeps larger live DET instead of shrinking");
	expect(!should_skip_linear_to_tiled_det_shrink(1u, true, 0u, 3u, true, 20u, 4u),
	       "Inline DCC still rebalances CRB/COMPBUF before tiled DCC flip");
	expect(should_skip_linear_to_tiled_det_shrink(2u, true, 0u, 3u, false, 12u, 4u),
	       "multi-head SW_LINEAR -> non-DCC SW_64KB_2D also skips shrinking live SW_LINEAR DET");
	expect(!should_skip_linear_to_tiled_det_shrink(1u, true, 0u, 3u, false, 3u, 4u),
	       "single-head still grows DET when live DET is smaller than solved DET");
	expect(!should_skip_linear_to_tiled_det_shrink(1u, true, 3u, 3u, false, 20u, 4u),
	       "already-tiled HUBP is not treated as SW_LINEAR -> SW_64KB_2D");

	// Peer live DET floor preserves live SW_LINEAR and 8-BPP peer DET segments during
	// another head's DML rebalance while allowing tiled 4-BPP peers to shrink cleanly.
	expect(peer_live_det_floor_for_crb(true, 4u, 0u, 14u, 4u) == 14u,
	       "peer_live_det_floor_for_crb preserves live SW_LINEAR peer DET (14 vs solved 4)");
	expect(peer_live_det_floor_for_crb(true, 8u, 3u, 10u, 4u) == 10u,
	       "peer_live_det_floor_for_crb preserves live 8-BPP FP16 peer DET (10 vs solved 4)");
	expect(peer_live_det_floor_for_crb(true, 4u, 3u, 10u, 4u) == 4u,
	       "peer_live_det_floor_for_crb allows already-tiled 4-BPP peer to shrink to solved DET");
	expect(peer_live_det_floor_for_crb(true, 4u, 0u, 4u, 8u) == 8u,
	       "peer_live_det_floor_for_crb still grows live SW_LINEAR peer when solved DET is larger");
}

} // namespace

int main() {
	test_unified_policy();
	test_edid_scdc_mode_negotiation();
	test_route_isolation_and_dmub_builders();
	test_dynamic_crb_det_arbitration();
	test_dpms_hpd_s3_state_machine_and_isolation();
	test_atombios_routing_dp_and_frl_budget();
	test_dynamic_det_handoff_roundtrip();
	test_secondary_dp_cold_start_and_rollback();
	test_multidisplay_fallback_and_agdc_metadata();
	test_primary_cold_routes_pcon_and_dp_plus_fallback();
	test_multiblock_hfeeodb_hfscdb_and_eddc_i2c();
	test_primary_hotplug_secondary_isolation_and_otg_reset();
	test_secondary_scanout_lit_dpms_and_runpm();
	test_secondary_same_timing_fmt_and_dp_hdr_exit_hold();
	test_darkwake_primary_exclusion_and_dpms_deferral();
	test_secondary_dp_ext_link_rate_hbr3();
	std::printf("dcn_hdmi_auto_test: %d checks, %d failed\n", gRun, gFail);
	return gFail ? 1 : 0;
}
