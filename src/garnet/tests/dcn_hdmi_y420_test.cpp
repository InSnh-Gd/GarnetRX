// dcn_hdmi_y420_test.cpp: Host ASan+UBSan tests for HDMI TMDS YCbCr 4:2:0 support:
//   1. CTA-861 EDID Y420VDB (0x0E), Y420CMDB (0x0F), HF-VSDB/HF-SCDB DC_30/36/48bit_420,
//      edid_modes_pure.h Y420VDB mode discovery, and CTA VIC matching (60.00 / 59.94 Hz).
//   2. Pure TMDS pixel-encoding planner & HDMI modeset policy (RGB preference, 4K60 over
//      340 MHz HDMI 1.4 / 300 MHz Type-2 DP++, 4K60 10-bpc HDR10 over 600 MHz HDMI 2.0,
//      Y420-only enforcement, garnet-hdmi-y420=0 kill-switch, FRL RGB preference).
//   3. CTA-861 AVI InfoFrame Y=3 packing (BT.709 SDR & BT.2020 HDR10, Limited Range Q=0/YQ=0).
//   4. Full DCN 4.01 MMIO simulation with strict dcn41_allow_ranges.h & ODM_MEM_PWR_CTRL2
//      verification: MPC_OUT_CSC RAMA/RAMB swap, OPP FMT 4:2:0, OPTC_DATA_FORMAT=2,
//      OTG_H_TIMING_DIV_MODE=1, DCCG OTG_PIXEL_RATE_DIV, DIG_FIFO_CTRL0 PIX_PER_CYCLE=1,
//      DIG_HDMI_CONTROL, DMUB SET_PIXEL_CLOCK (half-rate + miscInfo=0x04), in-place HDR10
//      CSC toggle, Y420->RGB cleanup, atomic rollback, and DPMS off/wake preservation.
//   5. DML 2.1 rdna4dml::solve verification for 4K@60Hz 8-bpc and 10-bpc YCbCr 4:2:0.
#include "dcn41_allow_ranges.h"
#include "dcn/dcn_hdmi_y420_pure.h"
#include "dcn/dcn_hdmi_modeset_pure.h"
#include "dcn/dcn41_dpms_pure.h"
#include "dcn/dcn41_dml21_bridge.h"
#include "dcn/edid_modes_pure.h"
#include "dcn/primary_fb_pure.h"
#include "dml21-oracle/fixture.h"

#include <array>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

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

void fixChecksum(uint8_t block[128]) {
	uint32_t sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += block[i];
	block[127] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

void initBaseEdid(uint8_t edid[256], uint8_t extCount) {
	std::memset(edid, 0, 256u);
	static constexpr uint8_t kHdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	std::memcpy(edid, kHdr, 8u);
	edid[18] = 1u;
	edid[19] = 4u;
	edid[20] = 0xA5u;
	edid[126] = extCount;
	fixChecksum(edid);
}

void initCtaExt(uint8_t ext[128], const std::vector<uint8_t> &db) {
	std::memset(ext, 0, 128u);
	ext[0] = 0x02u;
	ext[1] = 0x03u;
	ext[2] = static_cast<uint8_t>(4u + db.size());
	ext[3] = 0x01u;
	if (!db.empty()) std::memcpy(ext + 4u, db.data(), db.size());
	fixChecksum(ext);
}

void appendCtaVics(std::vector<uint8_t> &db, const std::vector<uint8_t> &vics) {
	db.push_back(static_cast<uint8_t>((2u << 5) | static_cast<uint8_t>(vics.size())));
	for (uint8_t v : vics) db.push_back(v);
}

void appendY420Vdb(std::vector<uint8_t> &db, const std::vector<uint8_t> &vics) {
	db.push_back(static_cast<uint8_t>((7u << 5) | static_cast<uint8_t>(1u + vics.size())));
	db.push_back(0x0Eu);
	for (uint8_t v : vics) db.push_back(v);
}

void appendY420Cmdb(std::vector<uint8_t> &db, const std::vector<uint8_t> &bitmap) {
	db.push_back(static_cast<uint8_t>((7u << 5) | static_cast<uint8_t>(1u + bitmap.size())));
	db.push_back(0x0Fu);
	for (uint8_t b : bitmap) db.push_back(b);
}

void appendHdmi14Vsdb(std::vector<uint8_t> &db, uint8_t maxTmdsDiv5Mhz) {
	db.push_back(static_cast<uint8_t>((3u << 5) | 7u));
	db.push_back(0x03u); db.push_back(0x0Cu); db.push_back(0x00u);
	db.push_back(0x10u); db.push_back(0x00u); db.push_back(0x00u);
	db.push_back(maxTmdsDiv5Mhz);
}

void appendHfVsdb(std::vector<uint8_t> &db, uint8_t maxTmdsDiv5Mhz, bool scdc,
                  uint8_t frlCode, uint8_t b7Dc420Flags) {
	db.push_back(static_cast<uint8_t>((3u << 5) | 7u));
	db.push_back(0xD8u); db.push_back(0x5Du); db.push_back(0xC4u);
	db.push_back(0x01u);
	db.push_back(maxTmdsDiv5Mhz);
	db.push_back(scdc ? 0x80u : 0x00u);
	db.push_back(static_cast<uint8_t>(((frlCode & 0x0Fu) << 4) | (b7Dc420Flags & 0x07u)));
}

void appendHfScdb(std::vector<uint8_t> &db, uint8_t maxTmdsDiv5Mhz, bool scdc,
                  uint8_t frlCode, uint8_t b5Dc420Flags) {
	db.push_back(static_cast<uint8_t>((7u << 5) | 7u));
	db.push_back(0x79u);
	db.push_back(0x00u); db.push_back(0x00u); // HF-SCDB reserved bytes before the version
	db.push_back(0x01u);
	db.push_back(maxTmdsDiv5Mhz);
	db.push_back(scdc ? 0x80u : 0x00u);
	db.push_back(static_cast<uint8_t>(((frlCode & 0x0Fu) << 4) | (b5Dc420Flags & 0x07u)));
}

rdna4edidmodes::DetailedTiming make_4k60(uint64_t pclkHz = 594000000ULL) {
	rdna4edidmodes::DetailedTiming t {};
	t.width = 3840u; t.height = 2160u;
	t.hBlank = 560u; t.vBlank = 90u;
	t.hSyncOffset = 176u; t.hSyncWidth = 88u;
	t.vSyncOffset = 8u; t.vSyncWidth = 10u;
	t.pixelClockHz = pclkHz;
	t.hPositive = true; t.vPositive = true;
	return t;
}

rdna4edidmodes::DetailedTiming make_1080p60() {
	rdna4edidmodes::DetailedTiming t {};
	t.width = 1920u; t.height = 1080u;
	t.hBlank = 280u; t.vBlank = 45u;
	t.hSyncOffset = 88u; t.hSyncWidth = 44u;
	t.vSyncOffset = 4u; t.vSyncWidth = 5u;
	t.pixelClockHz = 148500000ULL;
	t.hPositive = true; t.vPositive = true;
	return t;
}

void test_edid_y420_parsing_and_discovery() {
	// Boot-arg helper: default ON, =0 disables.
	expect(rdna4hdmi420::boot_arg_enabled(false, 0u), "garnet-hdmi-y420 absent -> ON");
	expect(rdna4hdmi420::boot_arg_enabled(true, 1u), "garnet-hdmi-y420=1 -> ON");
	expect(!rdna4hdmi420::boot_arg_enabled(true, 0u), "garnet-hdmi-y420=0 -> OFF");

	// CTA VIC matching (exact 60.00 Hz + NTSC 59.94 Hz).
	expect(rdna4edidmodes::matchCtaVic(make_4k60(594000000ULL)) == 97u, "4K@60.00Hz matches VIC 97");
	expect(rdna4edidmodes::matchCtaVic(make_4k60(593406593ULL)) == 97u, "4K@59.94Hz matches VIC 97");
	expect(rdna4edidmodes::matchCtaVic(make_1080p60()) == 16u, "1080p@60Hz matches VIC 16");

	// Case 1: Y420VDB exclusive (VIC 97) + Y420VDB overlapping VDB (VIC 96) + Y420CMDB bitmap (SVD 1 = VIC 16).
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 1u);
		std::vector<uint8_t> db;
		appendCtaVics(db, { 96u, static_cast<uint8_t>(0x80u | 16u), 4u }); // SVD0=96, SVD1=16(native), SVD2=4
		appendY420Vdb(db, { 97u, 96u });                                    // 97=Y420Only, 96=AlsoY420 (in VDB too)
		appendY420Cmdb(db, { 0x02u });                                      // bit 1 -> SVD1 (VIC 16) AlsoY420
		appendHdmi14Vsdb(db, 68u);                                          // 340 MHz
		appendHfVsdb(db, 120u, true, 0u, 0x03u);                            // DC_30bit_420 + DC_36bit_420
		initCtaExt(edid + 128u, db);

		rdna4hdmi420::HdmiY420Caps y {};
		expect(rdna4hdmi420::parse_cta_y420_caps(edid, sizeof(edid), &y), "parse_cta_y420_caps succeeds");
		expect(y.valid && y.ycbcr420Supported, "Y420 supported");
		expect(y.dc30bit420 && y.dc36bit420 && !y.dc48bit420, "HF-VSDB DC_30/36bit_420 parsed");
		expect(rdna4hdmi420::classify_timing_y420(make_4k60(), y) == rdna4hdmi420::TimingY420Support::Y420Only,
		       "VIC 97 exclusive in Y420VDB classified Y420Only");
		expect(rdna4hdmi420::classify_timing_y420(make_1080p60(), y) == rdna4hdmi420::TimingY420Support::AlsoY420,
		       "VIC 16 selected by Y420CMDB bitmap classified AlsoY420");

		rdna4edidmodes::DetailedTiming m4k50 = make_4k60();
		m4k50.hBlank = 1440u; // VIC 96: 3840+1440=5280 * 2250 * 50 = 594 MHz
		m4k50.hSyncOffset = 1056u;
		expect(rdna4edidmodes::matchCtaVic(m4k50) == 96u, "4K@50Hz matches VIC 96");
		expect(rdna4hdmi420::classify_timing_y420(m4k50, y) == rdna4hdmi420::TimingY420Support::AlsoY420,
		       "VIC 96 in both VDB and Y420VDB classified AlsoY420");

		// edid_modes_pure.h::build() must discover VIC 97 from Y420VDB!
		rdna4edidmodes::ModeList modes {};
		rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 3840u * 4u, modes);
		bool found4k60 = false;
		for (size_t i = 0u; i < modes.count; ++i) {
			if (modes.modes[i].timing.width == 3840u && modes.modes[i].timing.height == 2160u &&
			    modes.modes[i].timing.refreshMilliHz() >= 59000u) {
				found4k60 = true;
			}
		}
		expect(found4k60, "edid_modes_pure::build discovers 4K@60Hz VIC 97 from Y420VDB");
	}

	// Case 2: Empty Y420CMDB (dbLen == 1 -> ALL SVDs support Y420) + HF-SCDB (0x79) DC_30bit_420.
	{
		uint8_t edid[256] {};
		initBaseEdid(edid, 1u);
		std::vector<uint8_t> db;
		appendCtaVics(db, { 97u, 16u });
		appendY420Cmdb(db, {}); // empty bitmap -> all SVDs in block
		appendHdmi14Vsdb(db, 68u);
		appendHfScdb(db, 120u, true, 0u, 0x01u); // DC_30bit_420 via HF-SCDB
		initCtaExt(edid + 128u, db);

		rdna4hdmiauto::HdmiSinkCaps caps {};
		expect(rdna4hdmiauto::parse_hdmi_cta_caps(edid, sizeof(edid), &caps), "parse_hdmi_cta_caps ok");
		expect(caps.y420.y420CmdbAllSvds && caps.y420.ycbcr420Supported && caps.y420.dc30bit420,
		       "empty Y420CMDB + HF-SCDB DC_30bit_420 parsed into HdmiSinkCaps");
		expect(rdna4hdmi420::classify_timing_y420(make_4k60(), caps.y420) ==
		           rdna4hdmi420::TimingY420Support::AlsoY420,
		       "empty Y420CMDB marks VIC 97 as AlsoY420");
	}
}

void test_planner_and_policy() {
	const auto m4k60 = make_4k60();
	const auto m1080 = make_1080p60();

	rdna4hdmiauto::ScdcProbe scdcOk {};
	scdcOk.attempted = true; scdcOk.readable = true; scdcOk.sinkVersion = 1u;
	rdna4hdmiauto::ScdcProbe scdcNone {};

	// Sink 1: HDMI 1.4 340 MHz sink with Y420CMDB for 4K60 (no SCDC).
	rdna4hdmiauto::HdmiSinkCaps hdmi14Y420 {};
	hdmi14Y420.valid = true; hdmi14Y420.isHdmi = true; hdmi14Y420.maxTmdsClockKhz = 340000u;
	hdmi14Y420.y420.valid = true; hdmi14Y420.y420.ycbcr420Supported = true;
	hdmi14Y420.y420.y420AlsoVics[0] = 97u; hdmi14Y420.y420.y420AlsoCount = 1u;

	{
		// 1080p60 fits in RGB 4:4:4 -> MUST stay RGB 4:4:4.
		const auto p1080 = rdna4hdmi::plan_hdmi_mode(
		    m1080, hdmi14Y420, scdcNone, 8u, false, false, 0u, false, 0u, true, true);
		expect(p1080.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           p1080.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::Rgb444 &&
		           p1080.tmdsCharRateKhz == 148500u && !p1080.scrambling,
		       "1080p60 prefers RGB 4:4:4 over Y420");

		// 4K60 8-bpc exceeds 340 MHz RGB -> selects YCbCr 4:2:0 at 297 MHz TMDS, no scrambling!
		const auto p4k = rdna4hdmi::plan_hdmi_mode(
		    m4k60, hdmi14Y420, scdcNone, 8u, false, false, 0u, false, 0u, true, true);
		expect(p4k.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           p4k.transport == rdna4hdmi::HdmiTransport::HdmiTmds &&
		           p4k.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420 &&
		           p4k.tmdsCharRateKhz == 297000u && !p4k.scrambling && p4k.scdcTmdsConfig == 0u,
		       "4K60 8-bpc on 340 MHz HDMI 1.4 selects YCbCr 4:2:0 at 297 MHz (no scrambling)");

		// Kill-switch garnet-hdmi-y420=0 rejects 4K60 on 340 MHz sink honestly.
		const auto pOff = rdna4hdmi::plan_hdmi_mode(
		    m4k60, hdmi14Y420, scdcNone, 8u, false, false, 0u, false, 0u, true, /*allowY420=*/false);
		expect(pOff.status != rdna4hdmi::HdmiPlanStatus::Ok,
		       "garnet-hdmi-y420=0 rejects 4K60 on 340 MHz sink");
	}

	// Sink 2: HDMI 2.0 600 MHz sink with SCDC + Y420CMDB + DC_30bit_420.
	rdna4hdmiauto::HdmiSinkCaps hdmi20Y420 = hdmi14Y420;
	hdmi20Y420.hasHfVsdb = true; hdmi20Y420.scdcPresent = true;
	hdmi20Y420.maxTmdsClockKhz = 600000u;
	hdmi20Y420.y420.dc30bit420 = true;

	{
		// 4K60 8-bpc fits in 594 MHz RGB 4:4:4 -> MUST prefer RGB 4:4:4!
		const auto p8 = rdna4hdmi::plan_hdmi_mode(
		    m4k60, hdmi20Y420, scdcOk, 8u, false, false, 0u, false, 0u, true, true);
		expect(p8.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           p8.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::Rgb444 &&
		           p8.tmdsCharRateKhz == 594000u && p8.scrambling && p8.scdcTmdsConfig == 0x03u,
		       "4K60 8-bpc on 600 MHz HDMI 2.0 prefers RGB 4:4:4 (594 MHz + scrambling)");

		// 4K60 10-bpc SDR desktop request with fallback: prefers crisp 8-bpc RGB 4:4:4 BEFORE 10-bpc Y420!
		const auto pSdr10 = rdna4hdmi::plan_hdmi_mode_with_sdr_fallback(
		    m4k60, hdmi20Y420, scdcOk, 10u, /*hdr10=*/false, /*allowFrl=*/false, 0u,
		    /*allowDualDsc=*/false, 0u, true, true);
		expect(pSdr10.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           pSdr10.bpc == 8u && pSdr10.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::Rgb444,
		       "4K60 10-bpc SDR desktop chooses 8-bpc RGB 4:4:4 before 10-bpc YCbCr 4:2:0");

		// 4K60 10-bpc HDR10 on 600 MHz HDMI 2.0: 742.5 MHz RGB fails -> 371.25 MHz 10-bpc YCbCr 4:2:0!
		const auto pHdr10 = rdna4hdmi::plan_hdmi_mode_with_sdr_fallback(
		    m4k60, hdmi20Y420, scdcOk, 10u, /*hdr10=*/true, /*allowFrl=*/false, 0u,
		    /*allowDualDsc=*/false, 0u, true, true);
		expect(pHdr10.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           pHdr10.bpc == 10u &&
		           pHdr10.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420 &&
		           pHdr10.tmdsCharRateKhz == 371250u && pHdr10.scrambling && pHdr10.scdcTmdsConfig == 0x03u,
		       "4K60 10-bpc HDR10 on 600 MHz HDMI 2.0 selects 10-bpc YCbCr 4:2:0 (371.25 MHz + SCDC)");

		// Without DC_30bit_420, 10-bpc Y420 MUST be rejected!
		rdna4hdmiauto::HdmiSinkCaps noDc30 = hdmi20Y420;
		noDc30.y420.dc30bit420 = false;
		const auto pNoDc30 = rdna4hdmi::plan_hdmi_mode(
		    m4k60, noDc30, scdcOk, 10u, true, false, 0u, false, 0u, true, true);
		expect(pNoDc30.status != rdna4hdmi::HdmiPlanStatus::Ok,
		       "4K60 10-bpc HDR10 Y420 rejected when DC_30bit_420 is absent");

		// Without SCDC, 371.25 MHz (>340 MHz) 10-bpc Y420 MUST be rejected!
		const auto pNoScdc = rdna4hdmi::plan_hdmi_mode(
		    m4k60, hdmi20Y420, scdcNone, 10u, true, false, 0u, false, 0u, true, true);
		expect(pNoScdc.status != rdna4hdmi::HdmiPlanStatus::Ok,
		       "4K60 10-bpc HDR10 Y420 (371.25 MHz) rejected when SCDC is unavailable");
	}

	// Sink 3: HDMI 2.1 FRL sink with AlsoY420 vs Y420Only.
	{
		rdna4hdmiauto::HdmiSinkCaps frlSink = hdmi20Y420;
		frlSink.maxFrlRateCode = 6u; // 4x12 Gbps

		// 4K60 10-bpc HDR10 on FRL-capable AlsoY420 sink: prefers FRL RGB 4:4:4 over TMDS Y420!
		const auto pFrl = rdna4hdmi::plan_hdmi_mode(
		    m4k60, frlSink, scdcOk, 10u, true, /*allowFrl=*/true, 0u, false, 0u, true, true);
		expect(pFrl.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           pFrl.transport == rdna4hdmi::HdmiTransport::HdmiFrl &&
		           pFrl.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::Rgb444,
		       "FRL-enabled AlsoY420 sink prefers FRL RGB 4:4:4 over TMDS YCbCr 4:2:0");

		// Y420-only VIC MUST use TMDS YCbCr 4:2:0 even on a 600 MHz / FRL sink!
		rdna4hdmiauto::HdmiSinkCaps yOnly = frlSink;
		yOnly.y420.y420AlsoCount = 0u;
		yOnly.y420.y420OnlyVics[0] = 97u;
		yOnly.y420.y420OnlyCount = 1u;
		const auto pOnly = rdna4hdmi::plan_hdmi_mode(
		    m4k60, yOnly, scdcOk, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, true);
		expect(pOnly.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           pOnly.transport == rdna4hdmi::HdmiTransport::HdmiTmds &&
		           pOnly.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420 &&
		           pOnly.tmdsCharRateKhz == 297000u,
		       "Y420Only VIC forces TMDS YCbCr 4:2:0 even when sink supports 600 MHz / FRL");

		// Y420Only VIC fails closed when allowY420=false.
		const auto pOnlyOff = rdna4hdmi::plan_hdmi_mode(
		    m4k60, yOnly, scdcOk, 8u, false, /*allowFrl=*/true, 0u, false, 0u, true, /*allowY420=*/false);
		expect(pOnlyOff.status != rdna4hdmi::HdmiPlanStatus::Ok,
		       "Y420Only VIC fails closed when garnet-hdmi-y420=0");
	}

	// Guard: DVI never uses Y420; odd horizontal width fails DCN 4.01 FMT 4:2:0 check.
	{
		rdna4hdmiauto::HdmiSinkCaps dviCaps = hdmi14Y420;
		dviCaps.isHdmi = false;
		const auto pDvi = rdna4hdmi::plan_hdmi_mode(
		    m4k60, dviCaps, scdcNone, 8u, false, false, 0u, false, 0u, true, true);
		expect(pDvi.status != rdna4hdmi::HdmiPlanStatus::Ok, "DVI mode never uses YCbCr 4:2:0");

		rdna4edidmodes::DetailedTiming oddW = m4k60;
		oddW.width = 3841u;
		expect(!rdna4hdmi420::timing_supports_dcn41_y420(oddW), "odd width rejected for DCN 4.01 FMT 4:2:0");
		rdna4edidmodes::DetailedTiming wide5k = m4k60;
		wide5k.width = 5120u;
		expect(!rdna4hdmi420::timing_supports_dcn41_y420(wide5k), "width > 4096 rejected for single-pipe FMT 4:2:0");
	}

	// Timing-range admission helper doubles pixel-clock limit on 340 MHz HDMI 1.4 Y420 sink to 600 MHz.
	{
		uint64_t maxPclk = 0ULL, bwBps = 0ULL;
		bool dscCap = false;
		rdna4fbprimary::hdmiFrlTimingLimits(hdmi14Y420, 0u, 0u, false, false, false,
		                                    &maxPclk, &bwBps, &dscCap, /*allowY420=*/true);
		expect(maxPclk == 600000000ULL, "340 MHz Y420 sink timing range admits 4K60 (600 MHz)");
		rdna4fbprimary::hdmiFrlTimingLimits(hdmi14Y420, 0u, 0u, false, false, false,
		                                    &maxPclk, &bwBps, &dscCap, /*allowY420=*/false);
		expect(maxPclk == 340000000ULL, "340 MHz sink with Y420 disabled stays capped at 340 MHz");
	}
}

void test_avi_infoframe_y420() {
	// SDR YCbCr 4:2:0 BT.709 (even if caller passes quantRange=Full, YCbCr forces Q=0 & YQ=0!).
	// Layout of out[36]: [0]=HB0(0x82), [1]=HB1(0x02), [2]=HB2(13), [3]=0, [4]=PB0(chk), [5]=PB1..
	{
		rdna4hdmi::AviInfoParams p {};
		p.encoding = rdna4hdmi::HdmiPixelEncoding::YCbCr420;
		p.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
		p.quantRange = rdna4hdmi::HdmiQuantRange::Full;
		p.vic = 97u;
		uint8_t pkt[36] {};
		rdna4hdmi::pack_hdmi_avi_infoframe(p, pkt);
		expect(pkt[0] == 0x82u && pkt[1] == 0x02u && pkt[2] == 13u, "Y420 SDR AVI header valid");
		expect(((pkt[5] >> 5u) & 3u) == 3u, "AVI PB1 Y = 3 (YCbCr 4:2:0)");
		expect(((pkt[6] >> 6u) & 3u) == 2u, "AVI PB2 C = 2 (BT.709)");
		expect(((pkt[7] >> 2u) & 3u) == 0u, "AVI PB3 Q = 0 (never RGB full-range on YCbCr)");
		expect(pkt[8] == 97u, "AVI PB4 VIC = 97");
		expect(((pkt[9] >> 6u) & 3u) == 0u, "AVI PB5 YQ = 0 (Limited Range YCbCr)");
		uint32_t sum = pkt[0] + pkt[1] + pkt[2];
		for (uint32_t i = 4u; i < 18u; ++i) sum += pkt[i];
		expect((sum & 0xFFu) == 0u, "Y420 SDR AVI checksum == 0 mod 256");
	}

	// HDR10 YCbCr 4:2:0 BT.2020.
	{
		rdna4hdmi::AviInfoParams p {};
		p.encoding = rdna4hdmi::HdmiPixelEncoding::YCbCr420;
		p.colorimetry = rdna4hdmi::HdmiColorimetry::Bt2020Rgb;
		p.quantRange = rdna4hdmi::HdmiQuantRange::Limited;
		p.vic = 97u;
		uint8_t pkt[36] {};
		rdna4hdmi::pack_hdmi_avi_infoframe(p, pkt);
		expect(((pkt[5] >> 5u) & 3u) == 3u, "HDR10 Y420 AVI PB1 Y = 3");
		expect(((pkt[6] >> 6u) & 3u) == 3u, "HDR10 Y420 AVI PB2 C = 3 (extended colorimetry)");
		expect(((pkt[7] >> 4u) & 7u) == 6u, "HDR10 Y420 AVI PB3 EC = 6 (BT.2020)");
		expect(((pkt[7] >> 2u) & 3u) == 0u && ((pkt[9] >> 6u) & 3u) == 0u,
		       "HDR10 Y420 AVI Limited Range Q=0, YQ=0");
		uint32_t sum = pkt[0] + pkt[1] + pkt[2];
		for (uint32_t i = 4u; i < 18u; ++i) sum += pkt[i];
		expect((sum & 0xFFu) == 0u, "Y420 HDR10 AVI checksum == 0 mod 256");
	}
}

// ---- Strict DCN 4.01 MMIO Harness ----
struct FakeDcn41Hw {
	static constexpr uint32_t kSegBase[4] = { 0x0000u, 0x00c0u, 0x34c0u, 0x9000u };

	std::map<uint32_t, uint32_t> regs;
	std::map<uint8_t, uint8_t> scdc;
	std::vector<std::array<uint32_t, 16>> dmubCmds;
	uint32_t vpgSlots[16][9] {};
	uint32_t vpgIdx { 0u };
	uint32_t otg { 1u };
	uint32_t pipe { 1u };
	uint32_t dig { 2u };
	uint32_t link { 2u };
	uint64_t nowUsVal { 1000000ULL };
	uint32_t frameCounter { 50u };
	bool sawDisallowed { false };
	bool sawHazard { false };
	uint32_t firstDisallowedAbs { 0u };
	uint32_t failDmubOnCall { 0u };
	uint32_t dmubCallCount { 0u };
	uint32_t dentistWrites { 0u };

	static uint32_t absReg(uint32_t seg, uint32_t off) {
		return (seg < 4u ? kSegBase[seg] : 0u) + off;
	}

	void initRgbLive(uint32_t otgIdx, uint32_t pipeIdx, uint32_t digIdx) {
		otg = otgIdx;
		pipe = pipeIdx;
		dig = digIdx;
		link = digIdx;
		regs.clear();
		scdc.clear();
		dmubCmds.clear();
		std::memset(vpgSlots, 0, sizeof(vpgSlots));
		vpgIdx = 0u;
		sawDisallowed = false;
		sawHazard = false;
		firstDisallowedAbs = 0u;
		failDmubOnCall = 0u;
		dmubCallCount = 0u;
		dentistWrites = 0u;

		// Seed segment 1 (DCCG) live RGB state: TMDS div bit = 1 (div-by-4), DENTIST non-zero + CHG_DONE=1.
		regs[absReg(1u, rdna4hdmi420::kSeg1DentistDispclkCntl)] =
		    0x00001818u | rdna4hdmi420::kDentistDispclkChgDoneBit;
		regs[absReg(1u, rdna4hdmi420::kSeg1OtgPixRateDiv)] = rdna4hdmi420::otg_tmds_div_bit(otg);

		// Seed segment 2 (OTG / OPTC / FMT / DIG / VPG).
		const uint32_t otgBase = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmBase = otg * rdna4modeset::kSeg2OdmStride;
		const uint32_t digBase = dig * rdna4modeset::kSeg2DigStride;
		const uint32_t fmtBase = pipe * rdna4hdmi420::kSeg2FmtStride;
		regs[absReg(2u, rdna4modeset::kSeg2Otg0Control + otgBase)] = 0x00010001u; // enabled, mux=DIO
		regs[absReg(2u, rdna4modeset::kSeg2Otg0Status + otgBase)] = 0x00000000u;
		regs[absReg(2u, rdna4modeset::kSeg2Otg0MasterLock + otgBase)] = 0x00000000u;
		regs[absReg(2u, rdna4modeset::kSeg2Otg0StatusFrame + otgBase)] = frameCounter;
		regs[absReg(2u, rdna4modeset::kSeg2Otg0ClkCtrl + otgBase)] = 0x00000101u;
		regs[absReg(2u, rdna4modeset::kSeg2OptcInClkCtrl + odmBase)] = 0x00000007u;
		regs[absReg(2u, rdna4modeset::kSeg2OptcDataSrcSel + odmBase)] = (pipe << 16u);
		regs[absReg(2u, rdna4hdmi420::kSeg2Optc0DataFmt + odmBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi420::kSeg2Otg0HTimingCntl + otgBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi420::kSeg2Fmt0Control + fmtBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi420::kSeg2Fmt0ClampCntl + fmtBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi420::kSeg2Fmt0Map420MemCtrl + fmtBase)] = 0x00000003u;
		regs[absReg(2u, rdna4hdmi420::kSeg2Fmt0422Ctrl + fmtBase)] = 0x00000000u;
		regs[absReg(2u, rdna4modeset::kSeg2Dig0FeCntl + digBase)] = (otg & 7u) | (1u << 24);
		regs[absReg(2u, rdna4modeset::kSeg2Dig0FeClkCntl + digBase)] = (1u << 11) | 0x13u;
		regs[absReg(2u, rdna4modeset::kSeg2Dig0FeEnCntl + digBase)] = 0x00000001u;
		regs[absReg(2u, rdna4modeset::kSeg2Dig0StreamMap + dig)] = (link & 7u);
		regs[absReg(2u, rdna4hdmi::kSeg2Dig0HdmiControl + digBase)] = 0x00000001u; // HDMI mode, 8bpc
		regs[absReg(2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase)] = 0x00000001u;
		regs[absReg(2u, rdna4modeset::kSeg2Dig0BeCntl + digBase)] = 0x00000001u;
		regs[absReg(2u, rdna4modeset::kSeg2Dig0ClockPattern + digBase)] = 0x000003E0u;
		regs[absReg(2u, rdna4hdmi::kSeg2Dig0HdmiVbiPktCtrl + digBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi::kSeg2Dig0HdmiInfoCtrl0 + digBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi::kSeg2Dig0HdmiInfoCtrl1 + digBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl0 + digBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl1 + digBase)] = 0x00000000u;
		regs[absReg(2u, rdna4hdmi::kSeg2Dig0HdmiGenPktCtrl2 + digBase)] = 0x00000000u;
		regs[absReg(2u, rdna4modeset::kSeg2Dig0AfmtCntl + digBase)] = 0x00000000u;
		regs[absReg(1u, rdna4modeset::kSeg1Otg0PhyPllPixRateCntl + otg * 4u)] = 1u;

		// Seed segment 3 (MPC Output CSC).
		const uint32_t cscOff = pipe * rdna4hdmi420::kSeg3MpcOutCscStride;
		regs[absReg(3u, rdna4hdmi420::kSeg3MpcOutCscCoefFormat)] = 0x0000000Fu;
		regs[absReg(3u, rdna4hdmi420::kSeg3MpcOut0CscMode + cscOff)] = 0x00000000u;
	}

	uint32_t rd(uint32_t seg, uint32_t off) {
		const uint32_t absDw = absReg(seg, off);
		const uint32_t otgBase = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t odmBase = otg * rdna4modeset::kSeg2OdmStride;
		if (seg == 2u && off == rdna4modeset::kSeg2Otg0StatusFrame + otgBase) {
			return ++frameCounter;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Otg0DbCtrl + otgBase) {
			return 0u;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Otg0ClkCtrl + otgBase) {
			const uint32_t cur = regs[absDw];
			return (cur & 1u) ? (cur | (1u << 8)) : (cur & ~(1u << 8));
		}
		if (seg == 2u && off == rdna4modeset::kSeg2OptcInClkCtrl + odmBase) {
			const uint32_t cur = regs[absDw];
			return (cur & 2u) ? (cur | 4u) : (cur & ~4u);
		}
		auto it = regs.find(absDw);
		return it != regs.end() ? it->second : 0u;
	}

	bool wr(uint32_t seg, uint32_t off, uint32_t val) {
		const uint32_t absDw = absReg(seg, off);
		if (rdna4dcn_hazard::is_odm_mem_pwr_ctrl2_seg(seg, off)) {
			sawHazard = true;
			return false;
		}
		if (!abs_in_allowlist(absDw)) {
			sawDisallowed = true;
			if (firstDisallowedAbs == 0u) firstDisallowedAbs = absDw;
			return false;
		}
		const uint32_t otgBase = otg * rdna4modeset::kSeg2OtgStride;
		const uint32_t digBase = dig * rdna4modeset::kSeg2DigStride;
		if (seg == 1u && off == rdna4hdmi420::kSeg1DentistDispclkCntl) {
			++dentistWrites;
			regs[absDw] = val | rdna4hdmi420::kDentistDispclkChgDoneBit;
			return true;
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Otg0Control + otgBase) {
			val = (val & ~(1u << 16)) | ((val & 1u) ? (1u << 16) : 0u);
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Otg0MasterLock + otgBase) {
			val = (val & ~rdna4modeset::kOtgLockStatusMask) |
			      ((val & 1u) ? rdna4modeset::kOtgLockStatusMask : 0u);
		}
		if (seg == 2u && off == rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase) {
			val = (val & ~(1u << 20)) | ((val & 2u) ? (1u << 20) : 0u);
		}
		// Mirror MPC_OUT_CSC_MODE[1:0] into CURRENT[8:7] to model double-buffered latch at VUPDATE.
		const uint32_t cscModeOff = rdna4hdmi420::kSeg3MpcOut0CscMode + pipe * rdna4hdmi420::kSeg3MpcOutCscStride;
		if (seg == 3u && off == cscModeOff) {
			const uint32_t mode = val & 3u;
			regs[absDw] = (val & ~rdna4hdmi420::kMpcOcscModeCurrentMask) |
			              (mode << rdna4hdmi420::kMpcOcscModeCurrentShift);
			return true;
		}
		// Capture VPG InfoFrame packet RAM writes (VPG instance matches DIG index).
		if (seg == 2u && off == rdna4modeset::kSeg2Vpg0AccessCtrl + digBase) {
			vpgIdx = val & 0xFFu;
		} else if (seg == 2u && off == rdna4modeset::kSeg2Vpg0PacketData + digBase) {
			const uint32_t slot = vpgIdx / 9u;
			const uint32_t dw = vpgIdx % 9u;
			if (slot < 16u && dw < 9u) vpgSlots[slot][dw] = val;
			++vpgIdx;
		}
		regs[absDw] = val;
		return true;
	}

	static uint32_t rdSegCb(void *c, uint32_t seg, uint32_t off) {
		return static_cast<FakeDcn41Hw *>(c)->rd(seg, off);
	}
	static bool wrSegCb(void *c, uint32_t seg, uint32_t off, uint32_t val) {
		return static_cast<FakeDcn41Hw *>(c)->wr(seg, off, val);
	}
	static uint64_t nowUsCb(void *c) {
		auto *s = static_cast<FakeDcn41Hw *>(c);
		s->nowUsVal += 100ULL;
		return s->nowUsVal;
	}
	static void delayUsCb(void *c, uint32_t us) {
		static_cast<FakeDcn41Hw *>(c)->nowUsVal += us;
	}
	static bool dmubCb(void *c, const uint32_t cmd[16]) {
		auto *s = static_cast<FakeDcn41Hw *>(c);
		++s->dmubCallCount;
		if (s->failDmubOnCall != 0u && s->dmubCallCount == s->failDmubOnCall) return false;
		std::array<uint32_t, 16> copy {};
		std::memcpy(copy.data(), cmd, sizeof(copy));
		s->dmubCmds.push_back(copy);
		return true;
	}
	static bool scdcRdCb(void *c, uint32_t, uint8_t off, uint8_t *dst, uint32_t len) {
		auto *s = static_cast<FakeDcn41Hw *>(c);
		for (uint32_t i = 0u; i < len; ++i) dst[i] = s->scdc[static_cast<uint8_t>(off + i)];
		return true;
	}
	static bool scdcWrCb(void *c, uint32_t, uint8_t off, const uint8_t *src, uint32_t len) {
		auto *s = static_cast<FakeDcn41Hw *>(c);
		for (uint32_t i = 0u; i < len; ++i) s->scdc[static_cast<uint8_t>(off + i)] = src[i];
		return true;
	}

	rdna4hdmi::HdmiHw hdmiHw() {
		rdna4hdmi::HdmiHw h {};
		h.cookie = this;
		h.rdSeg = &rdSegCb;
		h.wrSeg = &wrSegCb;
		h.nowUs = &nowUsCb;
		h.delayUs = &delayUsCb;
		h.dmubSubmit = &dmubCb;
		h.scdcRead = &scdcRdCb;
		h.scdcWrite = &scdcWrCb;
		return h;
	}

	rdna4modeset::Hw modesetHw() {
		rdna4modeset::Hw h {};
		h.cookie = this;
		h.rdSeg = &rdSegCb;
		h.wrSeg = &wrSegCb;
		h.nowUs = &nowUsCb;
		h.delayUs = &delayUsCb;
		h.dmubSubmit = &dmubCb;
		return h;
	}
};

void test_dcn41_hw_programming_switch_hdr_rollback_dpms() {
	FakeDcn41Hw hw {};
	hw.initRgbLive(/*otg=*/1u, /*pipe=*/1u, /*dig=*/2u);

	const auto m4k60 = make_4k60();
	const auto m1080 = make_1080p60();

	rdna4hdmiauto::HdmiSinkCaps caps {};
	caps.valid = true; caps.isHdmi = true; caps.hasHfVsdb = true;
	caps.scdcPresent = true; caps.maxTmdsClockKhz = 340000u;
	caps.y420.valid = true; caps.y420.ycbcr420Supported = true; caps.y420.dc30bit420 = true;
	caps.y420.y420AlsoVics[0] = 97u; caps.y420.y420AlsoCount = 1u;

	rdna4hdmiauto::ScdcProbe scdc {};
	scdc.attempted = true; scdc.readable = true; scdc.sinkVersion = 1u;

	rdna4hdmi::HdmiRoute route {};
	route.otg = 1u; route.dig = 2u; route.link = 2u; route.hpd = 2u; route.ddcLine = 2u; route.pllIdx = 1u;

	rdna4hdmi::HdmiPriorLink priorRgb {};
	priorRgb.transport = rdna4hdmi::HdmiTransport::HdmiTmds;
	priorRgb.pixelClockKhz = 148500u;
	priorRgb.bpc = 8u;
	priorRgb.pixelEncoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
	priorRgb.scdcPresent = true;

	// 1. Live switch: 1080p60 RGB 4:4:4 -> 4K@60Hz 8-bpc YCbCr 4:2:0 SDR (BT.709).
	{
		rdna4hdmi::HdmiModePlan plan = rdna4hdmi::plan_hdmi_mode(
		    m4k60, caps, scdc, 8u, false, false, 0u, false, 0u, true, true);
		expect(plan.status == rdna4hdmi::HdmiPlanStatus::Ok &&
		           plan.pixelEncoding == rdna4hdmi::HdmiPixelEncoding::YCbCr420,
		       "plan selected 4K60 8-bpc YCbCr 4:2:0");
		plan.detachedPlane = true;

		rdna4hdmi::AviInfoParams avi {};
		avi.encoding = plan.pixelEncoding;
		avi.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
		avi.quantRange = rdna4hdmi::HdmiQuantRange::Limited;
		avi.vic = rdna4edidmodes::matchCtaVic(m4k60);

		const auto res = rdna4hdmi::switch_hdmi_mode(
		    hw.hdmiHw(), route, m4k60, plan, priorRgb, avi, nullptr, /*coldStart=*/false);
		expect(res.status == rdna4hdmi::HdmiSwitchStatus::Ok, "switch RGB -> Y420 SDR succeeded");
		expect(!hw.sawDisallowed && !hw.sawHazard,
		       "every DCN 4.01 Y420 MMIO write passed dcn41_allow_ranges & never touched ODM_MEM_PWR_CTRL2");

		// Verify MPC Output CSC (BT.709 S2.13 in RAMA).
		const uint32_t cscOff = hw.pipe * rdna4hdmi420::kSeg3MpcOutCscStride;
		const uint32_t coefFmt = hw.regs[FakeDcn41Hw::absReg(3u, rdna4hdmi420::kSeg3MpcOutCscCoefFormat)];
		expect((coefFmt & (1u << hw.pipe)) == 0u, "MPC_OUT_CSC_COEF_FORMAT bit pipe == 0 (S2.13)");
		const uint32_t cscMode = hw.regs[FakeDcn41Hw::absReg(3u, rdna4hdmi420::kSeg3MpcOut0CscMode + cscOff)];
		expect((cscMode & 3u) == rdna4hdmi420::kMpcOcscCoefA, "MPC_OUT_CSC_MODE selected RAMA");
		for (uint32_t i = 0u; i < 6u; ++i) {
			const uint32_t got = hw.regs[FakeDcn41Hw::absReg(3u, rdna4hdmi420::kSeg3MpcOut0CscRamaBase + cscOff + i)];
			const uint32_t want = static_cast<uint32_t>(rdna4hdmi420::kOcscBt709Limited[2u * i]) |
			                      (static_cast<uint32_t>(rdna4hdmi420::kOcscBt709Limited[2u * i + 1u]) << 16u);
			expect(got == want, "MPC_OUT_CSC RAMA matches verified BT.709 limited-range matrix");
		}

		// Verify OPP FMT 4:2:0 registers.
		const uint32_t fmtBase = hw.pipe * rdna4hdmi420::kSeg2FmtStride;
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Fmt0Map420MemCtrl + fmtBase)] & 3u) == 0u,
		       "FMT_MAP420_MEMORY_CONTROL powered on");
		const uint32_t fmtClamp = hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Fmt0ClampCntl + fmtBase)];
		expect((fmtClamp & 1u) == 1u && ((fmtClamp >> 16u) & 7u) == 1u,
		       "FMT_CLAMP_CNTL enabled with 8-bpc color format");
		const uint32_t fmtCtrl = hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Fmt0Control + fmtBase)];
		expect((fmtCtrl & rdna4hdmi420::kFmtControlY420ClearMask) == rdna4hdmi420::kFmtControlY420SetBits,
		       "FMT_CONTROL programmed for Y420 3-tap subsampling + CbCr bypass");

		// Verify OPTC / OTG / DCCG / DIG_FIFO / DIG_HDMI_CONTROL.
		const uint32_t odmBase = hw.otg * rdna4hdmi420::kSeg2OdmStride;
		const uint32_t otgBase = hw.otg * rdna4hdmi420::kSeg2OtgStride;
		const uint32_t digBase = hw.dig * rdna4modeset::kSeg2DigStride;
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Optc0DataFmt + odmBase)] & 3u) == 2u,
		       "OPTC_DATA_FORMAT == 2 (YCbCr 4:2:0)");
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Otg0HTimingCntl + otgBase)] & 3u) == 1u,
		       "OTG_H_TIMING_DIV_MODE == 1 (div-by-2)");
		expect((hw.regs[FakeDcn41Hw::absReg(1u, rdna4hdmi420::kSeg1OtgPixRateDiv)] &
		        rdna4hdmi420::otg_tmds_div_bit(hw.otg)) == 0u,
		       "DCCG OTG_PIXEL_RATE_DIV TMDS bit cleared to 0 (div-by-2)");
		expect(hw.dentistWrites >= 1u, "DCCG DENTIST_DISPCLK_CNTL write-back executed on divider change");
		const uint32_t digFifo = hw.regs[FakeDcn41Hw::absReg(2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase)];
		expect(((digFifo & rdna4hdmi420::kDigFifoPixPerCycleMask) >> rdna4hdmi420::kDigFifoPixPerCycleShift) == 1u,
		       "DIG_FIFO_CTRL0 PIX_PER_CYCLE == 1 (2 pixels/cycle)");
		const uint32_t hdmiCtrl = hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi::kSeg2Dig0HdmiControl + digBase)];
		expect((hdmiCtrl & rdna4hdmi::kHdmiCtrlPixelEncMask) == 0u &&
		           (hdmiCtrl & rdna4hdmi::kHdmiCtrlColorFmtMask) == 0u,
		       "DIG_HDMI_CONTROL TMDS_PIXEL_ENCODING=0 & TMDS_COLOR_FORMAT=0 (Linux DCN401 convention)");

		// Verify DMUB SET_PIXEL_CLOCK sent half-rate 297 MHz (2970000 in 100 Hz units) + miscInfo=0x04!
		bool foundSetPixClk = false;
		for (const auto &cmd : hw.dmubCmds) {
			if (cmd[0] == rdna4dpms::kDmubHdrPclk) {
				const uint32_t clk100Hz = cmd[1];
				const uint8_t miscInfo = static_cast<uint8_t>((cmd[2] >> 24u) & 0xFFu);
				const uint8_t dcRatio = static_cast<uint8_t>((cmd[3] >> 8u) & 0xFFu);
				if (clk100Hz == 2970000u && miscInfo == rdna4hdmi420::kDmubPixClkMiscYuv420 && dcRatio == 0u) {
					foundSetPixClk = true;
				}
			}
		}
		expect(foundSetPixClk, "DMUB SET_PIXEL_CLOCK received 297 MHz (half-rate) + miscInfo=0x04 (YUV420_MODE)");

		// Verify VPG AVI InfoFrame slot carries Y=3 and VIC=97.
		const uint32_t aviSlot0 = hw.vpgSlots[0][0]; // header
		const uint32_t aviSlot1 = hw.vpgSlots[0][1]; // PB0..PB3
		const uint32_t aviSlot2 = hw.vpgSlots[0][2]; // PB4..PB7
		expect((aviSlot0 & 0xFFu) == 0x82u, "VPG slot 0 carries AVI InfoFrame");
		expect((((aviSlot1 >> 8u) & 0xFFu) >> 5u) == 3u, "VPG AVI PB1 Y=3 (YCbCr 4:2:0)");
		expect((aviSlot2 & 0xFFu) == 97u, "VPG AVI PB4 VIC=97");
	}

	// 2. In-place HDR10 signaling toggle while active in YCbCr 4:2:0: swaps MPC_OUT_CSC RAMA -> RAMB (BT.2020)
	//    and preserves AVI Y=3 + VIC=97, then toggles back to SDR (BT.709 RAMA).
	{
		const auto hdrMeta = rdna4modeset::defaultBt2020HdrMeta();
		expect(rdna4hdmi::sync_hdmi_hdr10_signaling(
		           hw.modesetHw(), hw.otg, hw.dig, /*enableHdr10=*/true, hdrMeta,
		           rdna4hdmi::HdmiPixelEncoding::YCbCr420, hw.pipe, 97u),
		       "sync_hdmi_hdr10_signaling Y420 -> HDR10 succeeded");
		const uint32_t cscOff = hw.pipe * rdna4hdmi420::kSeg3MpcOutCscStride;
		const uint32_t cscMode = hw.regs[FakeDcn41Hw::absReg(3u, rdna4hdmi420::kSeg3MpcOut0CscMode + cscOff)];
		expect((cscMode & 3u) == rdna4hdmi420::kMpcOcscCoefB, "HDR10 toggle ping-ponged MPC_OUT_CSC RAMA -> RAMB");
		for (uint32_t i = 0u; i < 6u; ++i) {
			const uint32_t got = hw.regs[FakeDcn41Hw::absReg(3u, rdna4hdmi420::kSeg3MpcOut0CscRambBase + cscOff + i)];
			const uint32_t want = static_cast<uint32_t>(rdna4hdmi420::kOcscBt2020Limited[2u * i]) |
			                      (static_cast<uint32_t>(rdna4hdmi420::kOcscBt2020Limited[2u * i + 1u]) << 16u);
			expect(got == want, "MPC_OUT_CSC RAMB matches verified BT.2020 limited-range matrix");
		}
		const uint32_t aviSlot1 = hw.vpgSlots[0][1];
		expect((((aviSlot1 >> 8u) & 0xFFu) >> 5u) == 3u, "HDR10 sync preserved AVI Y=3 (YCbCr 4:2:0)");
		expect((((aviSlot1 >> 16u) & 0xFFu) >> 6u) == 3u, "HDR10 sync updated AVI C=3 (BT.2020)");

		// Toggle back to SDR -> ping-pongs back to RAMA (BT.709).
		expect(rdna4hdmi::sync_hdmi_hdr10_signaling(
		           hw.modesetHw(), hw.otg, hw.dig, /*enableHdr10=*/false, hdrMeta,
		           rdna4hdmi::HdmiPixelEncoding::YCbCr420, hw.pipe, 97u),
		       "sync_hdmi_hdr10_signaling Y420 -> SDR succeeded");
		expect((hw.regs[FakeDcn41Hw::absReg(3u, rdna4hdmi420::kSeg3MpcOut0CscMode + cscOff)] & 3u) ==
		           rdna4hdmi420::kMpcOcscCoefA,
		       "SDR toggle ping-ponged MPC_OUT_CSC RAMB -> RAMA");
	}

	// 3. DPMS off + wake while active in YCbCr 4:2:0 preserves half-rate TMDS clock, miscInfo=0x04, and DIG_FIFO PIX_PER_CYCLE=1!
	{
		hw.dmubCmds.clear();
		rdna4aux::ActiveOutput out {};
		out.found = true; out.isDp = false; out.otg = hw.otg; out.dig = hw.dig;
		out.link = hw.link; out.digMode = rdna4dpms::kDigModeHdmiTmds;
		rdna4dpms::HdmiSavedState saved {};
		const auto offRes = rdna4dpms::hdmiTmdsOff(hw.modesetHw(), out, /*pixelClockKhz=*/594000u, &saved);
		expect(offRes.streamBlanked && saved.valid && saved.isYCbCr420 && saved.deepColorRatio == 0u,
		       "DPMS hdmiTmdsOff detected active YCbCr 4:2:0 from OPTC_DATA_FORMAT");
		hw.dmubCmds.clear();
		const auto wakeRes = rdna4dpms::hdmiTmdsWake(hw.modesetHw(), out, saved);
		expect(wakeRes.ok, "DPMS hdmiTmdsWake succeeded");
		bool wakeSawY420Clk = false;
		for (const auto &cmd : hw.dmubCmds) {
			if (cmd[0] == rdna4dpms::kDmubHdrPclk) {
				const uint32_t clk100Hz = cmd[1];
				const uint8_t miscInfo = static_cast<uint8_t>((cmd[2] >> 24u) & 0xFFu);
				if (clk100Hz == 2970000u && miscInfo == rdna4hdmi420::kDmubPixClkMiscYuv420) {
					wakeSawY420Clk = true;
				}
			}
		}
		expect(wakeSawY420Clk, "DPMS hdmiTmdsWake restored 297 MHz half-rate clock + miscInfo=0x04");
		const uint32_t digFifo = hw.regs[FakeDcn41Hw::absReg(2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + hw.dig * rdna4modeset::kSeg2DigStride)];
		expect(((digFifo & rdna4hdmi420::kDigFifoPixPerCycleMask) >> rdna4hdmi420::kDigFifoPixPerCycleShift) == 1u,
		       "DPMS hdmiTmdsWake restored DIG_FIFO_CTRL0 PIX_PER_CYCLE=1");
	}

	// 4. Atomic rollback on mid-switch failure restores prior YCbCr 4:2:0 register state!
	{
		rdna4hdmi::HdmiPriorLink priorY420 {};
		priorY420.transport = rdna4hdmi::HdmiTransport::HdmiTmds;
		priorY420.pixelClockKhz = 594000u;
		priorY420.bpc = 8u;
		priorY420.pixelEncoding = rdna4hdmi::HdmiPixelEncoding::YCbCr420;
		priorY420.scdcPresent = true;

		rdna4hdmi::HdmiModePlan rgbPlan = rdna4hdmi::plan_hdmi_mode(
		    m1080, caps, scdc, 8u, false, false, 0u, false, 0u, true, true);
		rgbPlan.detachedPlane = true;
		rdna4hdmi::AviInfoParams rgbAvi {};
		rgbAvi.encoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
		rgbAvi.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
		rgbAvi.quantRange = rdna4hdmi::HdmiQuantRange::Full;
		rgbAvi.vic = 16u;

		// Fail DMUB call #2 (SET_PIXEL_CLOCK for target RGB mode) so rollback runs!
		hw.dmubCallCount = 0u;
		hw.failDmubOnCall = 2u;
		const auto res = rdna4hdmi::switch_hdmi_mode(
		    hw.hdmiHw(), route, m1080, rgbPlan, priorY420, rgbAvi, nullptr, /*coldStart=*/false);
		hw.failDmubOnCall = 0u;
		expect(res.status != rdna4hdmi::HdmiSwitchStatus::Ok && res.rolledBack,
		       "mid-switch DMUB failure triggered rollback");
		const uint32_t odmBase = hw.otg * rdna4hdmi420::kSeg2OdmStride;
		const uint32_t otgBase = hw.otg * rdna4hdmi420::kSeg2OtgStride;
		const uint32_t fmtBase = hw.pipe * rdna4hdmi420::kSeg2FmtStride;
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Optc0DataFmt + odmBase)] & 3u) == 2u,
		       "rollback restored OPTC_DATA_FORMAT=2");
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Otg0HTimingCntl + otgBase)] & 3u) == 1u,
		       "rollback restored OTG_H_TIMING_DIV_MODE=1");
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Fmt0Control + fmtBase)] &
		        rdna4hdmi420::kFmtControlY420ClearMask) == rdna4hdmi420::kFmtControlY420SetBits,
		       "rollback restored FMT_CONTROL Y420 bits");
	}

	// 5. Clean transition: YCbCr 4:2:0 -> 1080p60 RGB 4:4:4 clears EVERY Y420 register!
	{
		hw.dmubCmds.clear();
		rdna4hdmi::HdmiPriorLink priorY420 {};
		priorY420.transport = rdna4hdmi::HdmiTransport::HdmiTmds;
		priorY420.pixelClockKhz = 594000u;
		priorY420.bpc = 8u;
		priorY420.pixelEncoding = rdna4hdmi::HdmiPixelEncoding::YCbCr420;
		priorY420.scdcPresent = true;

		rdna4hdmi::HdmiModePlan rgbPlan = rdna4hdmi::plan_hdmi_mode(
		    m1080, caps, scdc, 8u, false, false, 0u, false, 0u, true, true);
		rgbPlan.detachedPlane = true;
		rdna4hdmi::AviInfoParams rgbAvi {};
		rgbAvi.encoding = rdna4hdmi::HdmiPixelEncoding::Rgb444;
		rgbAvi.colorimetry = rdna4hdmi::HdmiColorimetry::Bt709;
		rgbAvi.quantRange = rdna4hdmi::HdmiQuantRange::Full;
		rgbAvi.vic = 16u;

		const auto res = rdna4hdmi::switch_hdmi_mode(
		    hw.hdmiHw(), route, m1080, rgbPlan, priorY420, rgbAvi, nullptr, /*coldStart=*/false);
		expect(res.status == rdna4hdmi::HdmiSwitchStatus::Ok, "switch Y420 -> RGB 4:4:4 succeeded");
		expect(!hw.sawDisallowed && !hw.sawHazard, "Y420 -> RGB 4:4:4 passed allowlist");

		const uint32_t cscOff = hw.pipe * rdna4hdmi420::kSeg3MpcOutCscStride;
		const uint32_t fmtBase = hw.pipe * rdna4hdmi420::kSeg2FmtStride;
		const uint32_t odmBase = hw.otg * rdna4hdmi420::kSeg2OdmStride;
		const uint32_t otgBase = hw.otg * rdna4hdmi420::kSeg2OtgStride;
		const uint32_t digBase = hw.dig * rdna4modeset::kSeg2DigStride;

		expect((hw.regs[FakeDcn41Hw::absReg(3u, rdna4hdmi420::kSeg3MpcOut0CscMode + cscOff)] & 3u) == 0u,
		       "Y420 -> RGB disabled MPC_OUT_CSC");
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Fmt0Control + fmtBase)] &
		        rdna4hdmi420::kFmtControlY420ClearMask) == 0u,
		       "Y420 -> RGB cleared FMT_CONTROL Y420 bits");
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Fmt0ClampCntl + fmtBase)] &
		        rdna4hdmi420::kFmtClampClearMask) == 0u,
		       "Y420 -> RGB cleared FMT_CLAMP_CNTL");
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Optc0DataFmt + odmBase)] & 3u) == 0u,
		       "Y420 -> RGB cleared OPTC_DATA_FORMAT to 0");
		expect((hw.regs[FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Otg0HTimingCntl + otgBase)] & 3u) == 0u,
		       "Y420 -> RGB cleared OTG_H_TIMING_DIV_MODE to 0");
		expect((hw.regs[FakeDcn41Hw::absReg(1u, rdna4hdmi420::kSeg1OtgPixRateDiv)] &
		        rdna4hdmi420::otg_tmds_div_bit(hw.otg)) != 0u,
		       "Y420 -> RGB restored DCCG OTG_PIXEL_RATE_DIV TMDS bit to 1 (div-by-4)");
		const uint32_t digFifo = hw.regs[FakeDcn41Hw::absReg(2u, rdna4modeset::kSeg2Dig0FifoCtrl0 + digBase)];
		expect(((digFifo & rdna4hdmi420::kDigFifoPixPerCycleMask) >> rdna4hdmi420::kDigFifoPixPerCycleShift) == 0u,
		       "Y420 -> RGB restored DIG_FIFO_CTRL0 PIX_PER_CYCLE=0");
		bool foundRgbPixClk = false;
		for (const auto &cmd : hw.dmubCmds) {
			if (cmd[0] == rdna4dpms::kDmubHdrPclk) {
				const uint32_t clk100Hz = cmd[1];
				const uint8_t miscInfo = static_cast<uint8_t>((cmd[2] >> 24u) & 0xFFu);
				if (clk100Hz == 1485000u && miscInfo == 0u) foundRgbPixClk = true;
			}
		}
		expect(foundRgbPixClk, "Y420 -> RGB sent 148.5 MHz DMUB SET_PIXEL_CLOCK with miscInfo=0");
	}

	// 4. Snapshot/restore preserves and restores OTG_H_TIMING_DIV_MODE_MANUAL (bit 8) alongside DIV_MODE[1:0].
	{
		FakeDcn41Hw hw;
		hw.initRgbLive(0u, 0u, 0u);
		const uint32_t otgBase = hw.otg * rdna4hdmi420::kSeg2OtgStride;
		const uint32_t regKey = FakeDcn41Hw::absReg(2u, rdna4hdmi420::kSeg2Otg0HTimingCntl + otgBase);
		hw.regs[regKey] = rdna4hdmi420::kOtgHTimingDivModeManualBit; // odd prior mode (0x100)
		rdna4hdmi420::PipeY420Snapshot snap {};
		rdna4hdmi420::capture_pipe_y420_snapshot(hw.hdmiHw(), hw.pipe, hw.otg, &snap);
		expect(snap.valid && snap.otgHTimingCntl == rdna4hdmi420::kOtgHTimingDivModeManualBit,
		       "Y420 snapshot captures OTG_H_TIMING_DIV_MODE_MANUAL bit 8");
		// Simulate mutating to even Y420 (bit 8 cleared, DIV_MODE=1).
		hw.regs[regKey] = 0x00000001u;
		rdna4hdmi420::restore_pipe_y420_snapshot(hw.hdmiHw(), hw.pipe, hw.otg, snap);
		expect(hw.regs[regKey] == rdna4hdmi420::kOtgHTimingDivModeManualBit,
		       "Y420 restore restores OTG_H_TIMING_DIV_MODE_MANUAL bit 8 alongside DIV_MODE[1:0]");
	}
}

template <size_t Count>
rdna4dml::ClockTable makeClockTable(const uint32_t (&values)[Count]) {
	rdna4dml::ClockTable t { Count, {} };
	std::memcpy(t.kHz, values, sizeof(values));
	return t;
}

void test_dml21_y420_solve() {
	auto makeInput = [](uint8_t bpc, bool y420) {
		rdna4dml::Input in {};
		in.count = 1u;
		rdna4dml::Stream &s = in.streams[0];
		s.hActive = 3840u; s.hTotal = 4400u; s.hFront = 176u; s.hSync = 88u;
		s.vActive = 2160u; s.vTotal = 2250u; s.vFront = 8u; s.vSync = 10u;
		s.pixelKHz = 594000u;
		s.pitchPixels = 3840u;
		s.link = rdna4dml::Link::HdmiTmds;
		s.bpc = bpc;
		s.cursorWidth = 64u;
		s.srcBytesPerPixel = 4u;
		s.outputYCbCr420 = y420;
		in.enableFams2 = true;
		in.enableSubVp = true;
		in.soc.mallMiB = fixture_socs[0].mall_mib;
		in.soc.dramChannels = fixture_socs[0].dram_channels;
		in.soc.dramChannelWidthBytes = FIXTURE_DRAM_CHANNEL_WIDTH_BYTES;
		in.soc.dramTransactionsPerClock = FIXTURE_DRAM_TRANSACTIONS_PER_CLOCK;
		in.soc.uclk = makeClockTable(fixture_uclk_khz);
		in.soc.fclk = makeClockTable(fixture_fclk_khz);
		in.soc.dcfclk = makeClockTable(fixture_dcfclk_khz);
		in.soc.dispclk = makeClockTable(fixture_dispclk_khz);
		in.soc.dppclk = makeClockTable(fixture_dppclk_khz);
		in.soc.dtbclk = makeClockTable(fixture_dtbclk_khz);
		in.soc.socclk = makeClockTable(fixture_socclk_khz);
		in.soc.uclkBlackoutNs = FIXTURE_UCLK_BLACKOUT_NS;
		in.soc.fclkBlackoutNs = FIXTURE_FCLK_BLACKOUT_NS;
		in.soc.stutterEnterExitNs = FIXTURE_STUTTER_ENTER_EXIT_NS;
		in.soc.stutterExitNs = FIXTURE_STUTTER_EXIT_NS;
		return in;
	};

	// 1. 4K@60Hz 8-bpc HDMI TMDS YCbCr 4:2:0 solves cleanly in DML 2.1!
	{
		const auto in = makeInput(8u, true);
		rdna4dml::Result res {};
		expect(rdna4dml::solve(in, res) && res.compbufSegments > 0u && res.streams[0].detSegments[0] > 0u,
		       "DML 2.1 solve succeeds for 4K@60Hz 8-bpc HDMI TMDS YCbCr 4:2:0");
	}

	// 2. 4K@60Hz 10-bpc HDR10 HDMI TMDS YCbCr 4:2:0 solves cleanly in DML 2.1!
	{
		const auto in = makeInput(10u, true);
		rdna4dml::Result res {};
		expect(rdna4dml::solve(in, res) && res.compbufSegments > 0u && res.streams[0].detSegments[0] > 0u,
		       "DML 2.1 solve succeeds for 4K@60Hz 10-bpc HDR10 HDMI TMDS YCbCr 4:2:0");
	}

	// 3. Contrast: 4K@60Hz 10-bpc HDMI TMDS RGB 4:4:4 (742.5 MHz > 600 MHz) is rejected by bridge validation!
	{
		const auto in = makeInput(10u, false);
		rdna4dml::Result res {};
		expect(!rdna4dml::solve(in, res),
		       "DML 2.1 bridge rejects impossible 4K@60Hz 10-bpc RGB HDMI TMDS (742.5 MHz)");
	}
}

} // namespace

int main() {
	test_edid_y420_parsing_and_discovery();
	test_planner_and_policy();
	test_avi_infoframe_y420();
	test_dcn41_hw_programming_switch_hdr_rollback_dpms();
	test_dml21_y420_solve();

	std::printf("dcn_hdmi_y420_test: %d checks, %d failed\n", gChecks, gFailed);
	return gFailed == 0 ? 0 : 1;
}
