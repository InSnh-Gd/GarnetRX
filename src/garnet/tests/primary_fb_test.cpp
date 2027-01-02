// primary_fb_test.cpp — Host tests for AMDGarnetPrimaryFramebuffer pure helpers.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

#include "amd/rebar_pure.h"
#include "dcn/dcn_audio_pure.h"
#include "dcn/primary_fb_pure.h"

namespace {

int gRun = 0;
int gFail = 0;

void expect(bool cond, const char *what) {
	++gRun;
	if (!cond) {
		++gFail;
		std::printf("FAIL: %s\n", what);
	}
}

void expect_u(const char *what, uint64_t got, uint64_t want) {
	++gRun;
	if (got != want) {
		++gFail;
		std::printf("FAIL: %s (got=%llu want=%llu)\n", what,
		            static_cast<unsigned long long>(got),
		            static_cast<unsigned long long>(want));
	}
}

void fix_checksum(uint8_t blk[128]) {
	uint32_t sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += blk[i];
	blk[127] = static_cast<uint8_t>(0u - sum);
}

void make_sample_edid(uint8_t edid[256]) {
	std::memset(edid, 0, 256);
	static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	std::memcpy(edid, kHdr, 8);
	edid[18] = 1;
	edid[19] = 4;
	// DTD #0: 1920x1080@60 preferred (148.5 MHz, 2200x1125)
	uint8_t *d = edid + 54;
	const uint16_t clk10 = 14850u;
	d[0] = static_cast<uint8_t>(clk10 & 0xffu);
	d[1] = static_cast<uint8_t>(clk10 >> 8);
	d[2] = 1920u & 0xffu;
	d[3] = 280u & 0xffu;
	d[4] = ((1920u >> 8) << 4) | (280u >> 8);
	d[5] = 1080u & 0xffu;
	d[6] = 45u & 0xffu;
	d[7] = ((1080u >> 8) << 4) | (45u >> 8);
	d[8] = 88u;
	d[9] = 44u;
	d[10] = (4u << 4) | 5u;
	d[17] = 0x1eu;
	// DTD #1: 1280x720@60 (74.25 MHz, 1650x750)
	uint8_t *d2 = edid + 72;
	const uint16_t clk720 = 7425u;
	d2[0] = static_cast<uint8_t>(clk720 & 0xffu);
	d2[1] = static_cast<uint8_t>(clk720 >> 8);
	d2[2] = 1280u & 0xffu;
	d2[3] = 370u & 0xffu;
	d2[4] = ((1280u >> 8) << 4) | (370u >> 8);
	d2[5] = 720u & 0xffu;
	d2[6] = 30u & 0xffu;
	d2[7] = ((720u >> 8) << 4) | (30u >> 8);
	d2[8] = 110u;
	d2[9] = 40u;
	d2[10] = (5u << 4) | 5u;
	d2[17] = 0x1eu;
	edid[126] = 1u;
	fix_checksum(edid);

	edid[128] = 0x02u;
	edid[129] = 0x03u;
	edid[130] = 4u;
	fix_checksum(edid + 128);
}

}  // namespace

int main() {
	using namespace rdna4fbprimary;

	// IOFramebuffer/CoreDisplay gamma capability published before start().
	const GammaPublication gamma = gammaPublication();
	expect_u("IOFramebuffer gamma sample width", gamma.dataWidthBits, 16u);
	expect_u("IOFramebuffer gamma entry count", gamma.entryCount, 256u);
	expect(gamma.entryCount > 0u && gamma.entryCount <= 1024u,
	       "gamma entry count is accepted by IOFramebuffer::extSetGammaTable");
	expect_u("IOFramebuffer gamma header bytes", gamma.headerBytes, 0u);
	expect_u("default per-channel gamma scale is 1.0 in 16.16", gamma.scaleOneQ16, 0x10000u);
	expect_u("raw 3x256x16-bit gamma payload bytes",
	         static_cast<uint64_t>(gamma.dataWidthBits / 8u) * gamma.entryCount * 3u, 1536u);
	expect(((0xffffu * static_cast<uint64_t>(gamma.scaleOneQ16)) >> 16) == 0xffffu,
	       "1.0 gamma scale preserves full-scale 16-bit samples");

	expect_u("physical console flag is excluded from scanout address",
	         consolePhysicalAddress(0xa0000001ull), 0xa0000000ull);
	expect_u("both console address flag bits are excluded",
	         consolePhysicalAddress(0x840000003ull), 0x840000000ull);
	expect_u("unflagged console preserves its subpage address",
	         consolePhysicalAddress(0x840000100ull), 0x840000100ull);
	expect_u("flagged empty console has no physical address",
	         consolePhysicalAddress(1ull), 0ull);

	// 1. validateApertureRange checks containment and overflow safety.
	expect(validateApertureRange(0x100000000ull, 0x10000000ull, 0x100000000ull, 2560ull * 1440ull * 4ull),
	       "console scanout inside BAR0 is valid");
	expect(!validateApertureRange(0x100000000ull, 0x10000000ull, 0x0f0000000ull, 0x100000ull),
	       "console below BAR0 rejected");
	expect(!validateApertureRange(0x100000000ull, 0x01000000ull, 0x100800000ull, 0x01000000ull),
	       "console extending past BAR0 rejected");
	expect(!validateApertureRange(0x100000000ull, 0x10000000ull, 0x100000000ull, 0xfffffffffffffff0ull),
	       "overflowing console length rejected");
	expect(!validateApertureRange(0ull, 0x10000000ull, 0x100000000ull, 0x100000ull),
	       "zero BAR0 rejected");

	// 2. buildModeTable + pixel/timing helpers on console + EDID.
	uint8_t edid[256] {};
	make_sample_edid(edid);

	ModeTable tbl {};
	buildModeTable(edid, 256u, 1920u, 1080u, 8192u, &tbl);
	expect(tbl.fromEdid, "EDID mode table marked fromEdid");
	expect(tbl.list.count >= 2u, "EDID builds multiple modes");
	expect_u("active modeId matches console geometry", tbl.activeModeId, 1u);

	ModeInfoSummary mi {};
	expect(modeInfoForId(tbl, static_cast<int32_t>(tbl.activeModeId), &mi), "modeInfoForId succeeds");
	expect_u("modeInfo width", mi.nominalWidth, 1920u);
	expect_u("modeInfo height", mi.nominalHeight, 1080u);
	expect((mi.flags & 0x02000000u) != 0u, "preferred/console mode has native flag");
	expect(!modeInfoForId(tbl, 0, &mi) && !modeInfoForId(tbl, 999, &mi), "invalid mode IDs rejected");

	PixelSpec px {};
	expect(pixelSpecForMode(tbl, static_cast<int32_t>(tbl.activeModeId), 0, true, &px),
	       "pixelSpecForMode succeeds for console mode");
	expect_u("console mode preserves consoleRowBytes", px.bytesPerRow, 8192u);
	expect_u("console mode bitsPerPixel", px.bitsPerPixel, 32u);
	expect_u("console mode pixelType is kIORGBDirectPixels", px.pixelType, 2u);
	expect_u("red component mask", px.componentMasks[0], 0x00ff0000u);
	expect_u("green component mask", px.componentMasks[1], 0x0000ff00u);
	expect_u("blue component mask", px.componentMasks[2], 0x000000ffu);
	expect(std::strcmp(px.pixelFormat, "--------RRRRRRRRGGGGGGGGBBBBBBBB") == 0,
	       "pixel format string is IO32BitDirectPixels");
	expect(!pixelSpecForMode(tbl, static_cast<int32_t>(tbl.activeModeId), 1, true, &px),
	       "depth != 0 rejected");
	expect(!pixelSpecForMode(tbl, static_cast<int32_t>(tbl.activeModeId), 0, false, &px),
	       "non-system aperture rejected");

	// Non-console mode rounds pitch up to 256 bytes.
	uint32_t secondId = 0u;
	for (size_t i = 0u; i < tbl.list.count; ++i) {
		if (tbl.list.modes[i].timing.width == 1280u && tbl.list.modes[i].timing.height == 720u) {
			secondId = tbl.list.modes[i].modeId;
			break;
		}
	}
	expect(secondId != 0u, "found 1280x720 mode");
	expect(pixelSpecForMode(tbl, static_cast<int32_t>(secondId), 0, true, &px),
	       "pixelSpecForMode succeeds for 1280x720");
	expect_u("1280x720 rowBytes aligned to 256B", px.bytesPerRow, 5120u);

	TimingSpec ts {};
	expect(timingSpecForMode(tbl, static_cast<int32_t>(tbl.activeModeId), &ts),
	       "timingSpecForMode succeeds");
	expect_u("timing pixelClockHz", ts.pixelClockHz, 148500000ull);
	expect_u("timing hActive", ts.hActive, 1920u);
	expect_u("timing hBlank", ts.hBlank, 280u);
	expect(ts.hPositive && ts.vPositive, "timing polarity preserved");

	// 3. sliceDdcBlock validates 1-based block numbers, bounds, and checksums.
	uint8_t blk[128] {};
	expect(!sliceDdcBlock(edid, 256u, 0u, blk), "block 0 invalid");
	expect(sliceDdcBlock(edid, 256u, 1u, blk) && blk[0] == 0x00u && blk[1] == 0xffu,
	       "block 1 returns base EDID");
	expect(sliceDdcBlock(edid, 256u, 2u, blk) && blk[0] == 0x02u,
	       "block 2 returns CTA-861 block");
	expect(!sliceDdcBlock(edid, 256u, 3u, blk), "out-of-range block 3 rejected");
	edid[255] ^= 0xffu;
	expect(!sliceDdcBlock(edid, 256u, 2u, blk), "corrupt extension block checksum rejected");

	// 4. makePrimaryView populates a PrimaryView accepted by rdna4peer::validate_primary.
	rdna4peer::Snapshot snap {};
	snap.version = rdna4peer::kVersion;
	snap.state = rdna4peer::kStateReady;
	snap.asic = 2u;
	snap.vendor = 0x1002u;
	snap.device = 0x7590u;
	snap.generation = 3u;
	snap.providerEntryID = 0x100000300ull;
	snap.bar0Phys = 0x100000000ull;
	snap.bar0Size = 0x10000000ull;
	snap.consolePhysBase = 0x100000000ull;
	snap.console.offset = 0ull;
	snap.console.length = 8192ull * 1080ull;
	snap.consoleWidth = 1920u;
	snap.consoleHeight = 1080u;
	snap.consoleRowBytes = 8192u;
	snap.consoleDepth = 32u;
	const rdna4peer::PrimaryView pv = makePrimaryView(snap, 0x100000400ull);
	expect_u("makePrimaryView passes validate_primary",
	         rdna4peer::validate_primary(snap, pv), rdna4peer::kOk);

	// 5. High 64-bit 16 GiB BAR0 aperture & snapshot agreement checks.
	{
		const uint64_t hiBar = 0x7C00000000ull;
		const uint64_t bar16G = 16ull << 30;
		const uint64_t vram16304M = 16304ull << 20;
		const uint64_t lim15472M = 15472ull << 20;
		const uint64_t consLen = 8192ull * 1080ull;

		expect(validateApertureRange(hiBar, bar16G, hiBar, consLen),
		       "16 GiB high BAR0 accepts console at offset 0");
		expect(!validateApertureRange(hiBar, bar16G, 0xD0000000ull, consLen),
		       "stale 32-bit console phys outside 64-bit BAR0 rejected");
		expect(!validateApertureRange(0xFFFFFFFFFFFF0000ull, 0x20000ull, 0xFFFFFFFFFFFF0000ull, 4096ull),
		       "wrapping bar0Phys + bar0Size rejected");

		rdna4peer::Snapshot hiSnap = snap;
		hiSnap.bar0Phys = hiBar;
		hiSnap.bar0Size = bar16G;
		hiSnap.vramBytes = vram16304M;
		hiSnap.vramLimit = lim15472M;
		hiSnap.consolePhysBase = hiBar;
		hiSnap.console.offset = 0ull;
		hiSnap.console.length = consLen;
		expect(primaryMatchesSnapshot(hiBar, bar16G, hiBar, consLen, hiSnap),
		       "primaryMatchesSnapshot accepts matching 64-bit 16 GiB snapshot");
		expect(!primaryMatchesSnapshot(0xD0000000ull, bar16G, hiBar, consLen, hiSnap),
		       "primaryMatchesSnapshot rejects BAR0 physical mismatch");
		expect(!primaryMatchesSnapshot(hiBar, 1ull << 30, hiBar, consLen, hiSnap),
		       "primaryMatchesSnapshot rejects truncated BAR0 size mismatch");
		expect(!primaryMatchesSnapshot(hiBar, bar16G, hiBar + 4096ull, consLen, hiSnap),
		       "primaryMatchesSnapshot rejects stale console physical address");
		rdna4peer::Snapshot badLim = hiSnap;
		badLim.console.offset = lim15472M;
		badLim.consolePhysBase = hiBar + lim15472M;
		expect(!primaryMatchesSnapshot(hiBar, bar16G, badLim.consolePhysBase, consLen, badLim),
		       "primaryMatchesSnapshot rejects console above vramLimit");
		rdna4peer::Snapshot notReady = hiSnap;
		notReady.state = rdna4peer::kStateStarting;
		expect(!primaryMatchesSnapshot(hiBar, bar16G, hiBar, consLen, notReady),
		       "primaryMatchesSnapshot rejects non-READY snapshot");
	}

	// 6. garnet-synth-modes boot-arg opt-out (default ON unless explicit =0).
	expect(synth_modes_enabled(false, 0u), "garnet-synth-modes absent defaults ON");
	expect(synth_modes_enabled(true, 1u), "garnet-synth-modes=1 keeps synthesized refresh steps ON");
	expect(!synth_modes_enabled(true, 0u), "garnet-synth-modes=0 disables synthesized refresh steps");

	// 7. 10-bit SDR link bpc cap, fb30 gate, pixel format strings, depth 1 pixel spec, and V2 colorimetry.
	{
		expect_u("garnet-linkbpc absent defaults 10", link_bpc_cap(false, 0u), 10u);
		expect_u("garnet-linkbpc=8 caps at 8", link_bpc_cap(true, 8u), 8u);
		expect_u("garnet-linkbpc=6 clamps to 8", link_bpc_cap(true, 6u), 8u);
		expect_u("garnet-linkbpc=10 returns 10", link_bpc_cap(true, 10u), 10u);
		expect_u("garnet-linkbpc=12 opts into 12", link_bpc_cap(true, 12u), 12u);
		expect_u("garnet-linkbpc=16 clamps to 12", link_bpc_cap(true, 16u), 12u);

		expect(fb30_enabled(false, 0u), "garnet-fb30 absent defaults ON");
		expect(!fb30_enabled(true, 0u), "garnet-fb30=0 opts OUT");
		expect(fb30_enabled(true, 1u), "garnet-fb30=1 stays ON");

		expect(!fb30_allowed(false, 10u, 10u), "fb30_allowed false when gate off");
		expect(!fb30_allowed(true, 8u, 10u), "fb30_allowed false when sink is 8 bpc");
		expect(!fb30_allowed(true, 10u, 8u), "fb30_allowed false when active link is 8 bpc");
		expect(fb30_allowed(true, 10u, 10u), "fb30_allowed true when gate on and sink/link >= 10 bpc");
		expect(fb30_allowed(true, 12u, 10u), "fb30_allowed true for 12 bpc sink on 10 bpc link");

		const char *fmtOnly32 = pixelFormatsList(false);
		expect(std::strcmp(fmtOnly32, kPixelFmt32) == 0 && fmtOnly32[std::strlen(fmtOnly32) + 1] == '\0',
		       "pixelFormatsList(false) is double-NUL-terminated 32-bit list");
		const char *fmtWith30 = pixelFormatsList(true);
		const size_t len0 = std::strlen(fmtWith30);
		const char *second = fmtWith30 + len0 + 1;
		const size_t len1 = std::strlen(second);
		expect(std::strcmp(fmtWith30, kPixelFmt32) == 0 &&
		       std::strcmp(second, "--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB") == 0 &&
		       len1 == 32u && second[len1 + 1] == '\0',
		       "pixelFormatsList(true) exposes IO32BitDirectPixels + kIO30BitDirectPixels + double-NUL");

		ModeInfoSummary mi0 {}, mi1 {};
		expect(modeInfoForId(tbl, static_cast<int32_t>(tbl.activeModeId), &mi0, false) && mi0.maxDepthIndex == 0u,
		       "modeInfoForId(allow30=false) caps maxDepthIndex at 0");
		expect(modeInfoForId(tbl, static_cast<int32_t>(tbl.activeModeId), &mi1, true) && mi1.maxDepthIndex == 1u,
		       "modeInfoForId(allow30=true) exposes maxDepthIndex = 1");

		PixelSpec px30 {};
		expect(!pixelSpecForMode(tbl, static_cast<int32_t>(tbl.activeModeId), 1, true, &px30, false),
		       "depth 1 rejected when allow30=false");
		expect(pixelSpecForMode(tbl, static_cast<int32_t>(tbl.activeModeId), 1, true, &px30, true),
		       "depth 1 accepted when allow30=true");
		expect_u("depth 1 bitsPerPixel", px30.bitsPerPixel, 32u);
		expect_u("depth 1 bitsPerComponent", px30.bitsPerComponent, 10u);
		expect_u("depth 1 red mask", px30.componentMasks[0], 0x3ff00000u);
		expect_u("depth 1 green mask", px30.componentMasks[1], 0x000ffc00u);
		expect_u("depth 1 blue mask", px30.componentMasks[2], 0x000003ffu);
		expect(std::strcmp(px30.pixelFormat, kPixelFmt30) == 0, "depth 1 pixelFormat matches kIO30BitDirectPixels");
		expect(!pixelSpecForMode(tbl, static_cast<int32_t>(tbl.activeModeId), 2, true, &px30, true),
		       "depth 2 rejected even when allow30=true");

		PlaneFormatSpec pf {};
		expect(planeFormatForDepth(0, &pf) && pf.hubpFmt == 8u && pf.cnvcFmt == 8u && !pf.is2bit,
		       "planeFormatForDepth(0) -> ARGB8888 fmt 8");
		expect(planeFormatForDepth(1, &pf) && pf.hubpFmt == 10u && pf.cnvcFmt == 10u && pf.is2bit,
		       "planeFormatForDepth(1) -> ARGB2101010 fmt 10 + 2-bit alpha LUT");
		expect(!planeFormatForDepth(2, &pf), "planeFormatForDepth rejects depth 2");

		const TimingColorInfo ci8 = timingColorInfoForBpc(8u);
		const TimingColorInfo ci10 = timingColorInfoForBpc(10u);
		const TimingColorInfo ci12 = timingColorInfoForBpc(12u);
		expect(ci8.pixelEncoding == 0x0001u && ci8.bitsPerColorComponent == 0x0002u &&
		       ci8.colorimetry == 0x0002u && ci8.dynamicRange == 0x0001u,
		       "timingColorInfoForBpc(8) -> RGB444 8bpc sRGB SDR");
		expect(ci10.bitsPerColorComponent == 0x0004u && ci12.bitsPerColorComponent == 0x0008u,
		       "timingColorInfoForBpc(10/12) -> 10bpc / 12bpc SDR bitmasks");

		const TimingColorInfo ciHdr = timingColorInfoForBpc(10u, true);
		expect(ciHdr.pixelEncoding == 0x0001u && ciHdr.bitsPerColorComponent == 0x0004u &&
		       ciHdr.colorimetry == 0x0100u && ciHdr.dynamicRange == 0x0002u,
		       "timingColorInfoForBpc(10, hdrActive=true) -> RGB444 10bpc BT2020 HDR10");

		// HDR opt-out boot-arg gates default ON (explicit =0 opts OUT).
		expect(hdradv_enabled(false, 0u) && !hdradv_enabled(true, 0u) && hdradv_enabled(true, 1u),
		       "garnet-hdradv defaults ON, opts OUT on =0, stays ON on non-zero");
		expect(hdr10_enabled(false, 0u) && !hdr10_enabled(true, 0u) && hdr10_enabled(true, 1u),
		       "garnet-hdr10 defaults ON, opts OUT on =0, stays ON on non-zero");

		// Connection color attributes ('cyuv', 'colr', ' bpc', '\0grd', '\0dpd'):
		// 'cyuv' must always report kIODisplayColorModeRGB (0x1), never Reserved (0x0).
		expect_u("connectionColorMode always returns RGB (0x1)", connectionColorMode(), kColorModeRGB);
		expect_u("connectionColorModesSupported returns RGB (0x1)", connectionColorModesSupported(), kColorModeRGB);
		expect_u("connectionColorDepthsSupported(8,10) -> 8bpc only", connectionColorDepthsSupported(8u, 10u), kRgbBpcBits8);
		expect_u("connectionColorDepthsSupported(10,10) -> 8|10bpc", connectionColorDepthsSupported(10u, 10u),
		         kRgbBpcBits8 | kRgbBpcBits10);
		expect_u("connectionColorDepthsSupported(12,10) -> 8|10bpc", connectionColorDepthsSupported(12u, 10u),
		         kRgbBpcBits8 | kRgbBpcBits10);
		expect_u("connectionColorDepthsSupported(12,12) -> 8|10|12bpc", connectionColorDepthsSupported(12u, 12u),
		         kRgbBpcBits8 | kRgbBpcBits10 | kRgbBpcBits12);
		expect_u("connectionColorDepthsSupported(10,8) -> 8bpc only", connectionColorDepthsSupported(10u, 8u), kRgbBpcBits8);
		expect_u("gatedColorLinkBpcCap(false, 10) caps at 8 bpc for garnet-fb30=0",
		         gatedColorLinkBpcCap(false, 10u), 8u);
		expect_u("gatedColorLinkBpcCap(false, 12) caps at 8 bpc for garnet-fb30=0",
		         gatedColorLinkBpcCap(false, 12u), 8u);
		expect_u("gatedColorLinkBpcCap(true, 10) preserves 10 bpc",
		         gatedColorLinkBpcCap(true, 10u), 10u);
		expect_u("garnet-fb30=0 caps ' bpc' at 8bpc on 10bpc DP monitor",
		         connectionColorDepthsSupported(10u, effective30BitLinkBpc(true, 8u, gatedColorLinkBpcCap(false, 10u))),
		         kRgbBpcBits8);
		expect_u("controllerDepthsSupported(8) -> 8bpc", controllerDepthsSupported(8u), kRgbBpcBits8);
		expect_u("controllerDepthsSupported(10) -> 8|10bpc", controllerDepthsSupported(10u),
		         kRgbBpcBits8 | kRgbBpcBits10);
		expect_u("controllerDepthsSupported(12) -> 8|10|12bpc", controllerDepthsSupported(12u),
		         kRgbBpcBits8 | kRgbBpcBits10 | kRgbBpcBits12);
		expect_u("controllerColorDepth(8) -> 8bpc bit", controllerColorDepth(8u), kRgbBpcBits8);
		expect_u("controllerColorDepth(10) -> 10bpc bit", controllerColorDepth(10u), kRgbBpcBits10);
		expect_u("controllerColorDepth(12) -> 12bpc bit", controllerColorDepth(12u), kRgbBpcBits12);
		expect(connectionColorModeRequestAllowed(kColorModeRGB) &&
		       connectionColorModeRequestAllowed(kColorModeAuto) &&
		       !connectionColorModeRequestAllowed(kColorModeReserved) &&
		       !connectionColorModeRequestAllowed(0x00000010u) &&
		       !connectionColorModeRequestAllowed(0x00000100u),
		       "setAttributeForConnection('cyuv') accepts RGB/Auto and rejects Reserved/YCbCr");
		expect(connectionColorDepthRequestAllowed(kRgbBpcBits8, kRgbBpcBits8 | kRgbBpcBits10) &&
		       connectionColorDepthRequestAllowed(kRgbBpcBits10, kRgbBpcBits8 | kRgbBpcBits10) &&
		       !connectionColorDepthRequestAllowed(0u, kRgbBpcBits8 | kRgbBpcBits10) &&
		       !connectionColorDepthRequestAllowed(kRgbBpcBits12, kRgbBpcBits8 | kRgbBpcBits10),
		       "setAttributeForConnection(' bpc'/'\\0dpd') accepts supported bits and rejects unsupported");

		// IOFBTimingRange capability builder honors EDID bpc, link cap, CTA 0x05 BT.2020, CTA 0x06 PQ + SMD Type 1.
		rdna4edidmodes::CtaColorCaps ctaNone {};
		const TimingRangeCaps trSdr = buildTimingRangeCaps(8u, 10u, ctaNone, 600000000ULL, 17280000000ULL);
		expect(trSdr.supportedPixelEncoding == 0x0001u &&
		       trSdr.supportedBitsPerColorComponent == 0x0002u &&
		       trSdr.supportedColorimetryModes == kRangeColorimetrySdrBase &&
		       trSdr.supportedDynamicRangeModes == 0x0001u,
		       "8 bpc SDR sink TimingRange exposes RGB444 / 8bpc / NativeRGB|sRGB|BT709 / SDR only");

		rdna4edidmodes::CtaColorCaps ctaHdr { true, 0x05u, 0x01u, 0x60u, 0x60u, 0x04u };
		const TimingRangeCaps trHdr8bpcSink = buildTimingRangeCaps(8u, 10u, ctaHdr, 600000000ULL, 17280000000ULL);
		expect(trHdr8bpcSink.supportedDynamicRangeModes == 0x0001u,
		       "8 bpc sink never advertises HDR10 even if CTA block lists PQ");
		rdna4edidmodes::CtaColorCaps ctaNoSmd { true, 0x05u, 0x00u, 0x60u, 0x60u, 0x04u };
		expect(buildTimingRangeCaps(10u, 10u, ctaNoSmd, 600000000ULL, 17280000000ULL).supportedDynamicRangeModes == 0x0001u,
		       "missing CTA-861 SMD Type 1 keeps TimingRange SDR-only");
		rdna4edidmodes::CtaColorCaps ctaNoBt2020 { false, 0x05u, 0x01u, 0x60u, 0x60u, 0x04u };
		expect(buildTimingRangeCaps(10u, 10u, ctaNoBt2020, 600000000ULL, 17280000000ULL).supportedDynamicRangeModes == 0x0001u,
		       "missing CTA-861 BT.2020 RGB keeps TimingRange SDR-only");
		expect(buildTimingRangeCaps(10u, 10u, ctaHdr, 600000000ULL, 17280000000ULL, /*allowHdr10=*/false)
		           .supportedDynamicRangeModes == 0x0001u,
		       "allowHdr10=false escape hatch keeps TimingRange SDR-only");

		const TimingRangeCaps trHdr10 = buildTimingRangeCaps(12u, 10u, ctaHdr, 2720000000ULL, 25920000000ULL);
		expect(trHdr10.supportedPixelEncoding == 0x0001u &&
		       trHdr10.supportedBitsPerColorComponent == (0x0002u | 0x0004u) &&
		       trHdr10.supportedColorimetryModes == (kRangeColorimetrySdrBase | 0x0100u) &&
		       trHdr10.supportedDynamicRangeModes == (0x0001u | 0x0002u),
		       "12 bpc HDR sink with cap=10 TimingRange exposes RGB444 / 8|10bpc / Native|sRGB|BT709|BT2020 / SDR|HDR10");
		const TimingRangeCaps trHdr12 = buildTimingRangeCaps(12u, 12u, ctaHdr, 2720000000ULL, 25920000000ULL);
		expect(trHdr12.supportedBitsPerColorComponent == (0x0002u | 0x0004u | 0x0008u),
		       "12 bpc HDR sink with cap=12 exposes 8|10|12 bpc");

		// Complete IODisplayTimingRangeV2 spec verification (CoreDisplay fbRange_b + CheckTimingWithRange / fbRange_a).
		{
			auto verifyCommonRange = [&](const TimingRangeV2Spec &s, const char *tag) {
				expect(s.version == 2u, tag);
				expect(s.minPixelClock == 25000000ULL && s.maxPixelClock >= s.minPixelClock, tag);
				expect((s.supportedSyncFlags & 0x00000001u) != 0u && (s.supportedSyncFlags & 0x00000010u) == 0u, tag);
				expect(s.supportedSignalLevels == 0x00000001u && s.supportedSignalConfigs == 0u, tag);
				expect(s.minFrameRate == 20u && s.maxFrameRate >= 240u, tag);
				expect(s.minLineRate == 10000u && s.maxLineRate == 1000000u, tag);
				expect(s.maxHorizontalTotal == 16384u && s.maxVerticalTotal == 8192u, tag);
				// All 14 charSize* divisors MUST be non-zero (CoreDisplay x86 div without zero checks).
				expect(s.charSizeHorizontalActive == 1u && s.charSizeHorizontalBlanking == 1u &&
				       s.charSizeHorizontalSyncOffset == 1u && s.charSizeHorizontalSyncPulse == 1u &&
				       s.charSizeVerticalActive == 1u && s.charSizeVerticalBlanking == 1u &&
				       s.charSizeVerticalSyncOffset == 1u && s.charSizeVerticalSyncPulse == 1u &&
				       s.charSizeHorizontalBorderLeft == 1u && s.charSizeHorizontalBorderRight == 1u &&
				       s.charSizeVerticalBorderTop == 1u && s.charSizeVerticalBorderBottom == 1u &&
				       s.charSizeHorizontalTotal == 1u && s.charSizeVerticalTotal == 1u, tag);
				expect(s.minHorizontalActiveClocks == 320u && s.maxHorizontalActiveClocks == 7680u &&
				       s.minHorizontalBlankingClocks == 16u && s.maxHorizontalBlankingClocks == 4096u &&
				       s.minHorizontalSyncOffsetClocks == 0u && s.maxHorizontalSyncOffsetClocks == 4096u &&
				       s.minHorizontalPulseWidthClocks == 1u && s.maxHorizontalPulseWidthClocks == 4096u, tag);
				expect(s.minVerticalActiveClocks == 200u && s.maxVerticalActiveClocks == 4320u &&
				       s.minVerticalBlankingClocks == 4u && s.maxVerticalBlankingClocks == 2048u &&
				       s.minVerticalSyncOffsetClocks == 0u && s.maxVerticalSyncOffsetClocks == 2048u &&
				       s.minVerticalPulseWidthClocks == 1u && s.maxVerticalPulseWidthClocks == 2048u, tag);
				const uint32_t wantLinks = (s.maxPixelClock > 165000000ULL) ? 2u : 1u;
				expect(s.maxNumLinks == wantLinks &&
				       s.minLink0PixelClock == 25000u &&
				       s.maxLink0PixelClock == static_cast<uint32_t>(s.maxPixelClock / 1000ULL) &&
				       s.minLink1PixelClock == ((wantLinks >= 2u) ? 25000u : 0u) &&
				       s.maxLink1PixelClock == ((wantLinks >= 2u) ? s.maxLink0PixelClock : 0u), tag);
			};

			// Mirror CoreDisplay InstallTimingWithOneWireFormat (fbRange_b) + InstallTimingImpl (numLinks) +
			// CheckTimingWithRange (fbRange_a, 0x7ff805366b58 -> ValidateTiming 0xe00002e2).
			// singleLinkMaxPclkHz mirrors connect+0x118: 165 MHz on DP/DVI (0x7ff805368eb7), HDMI VSDB max_tmds on HDMI.
			auto simCoreDisplayRangeCheck = [](const TimingRangeV2Spec &r, DetailedTimingCandidate t,
			                                   uint64_t singleLinkMaxPclkHz = 165000000ULL) -> int {
				// fbRange_b wire-format bitmask checks (InstallTimingWithOneWireFormat 0x7ff80536df64..0x7ff80536e02c).
				if ((t.pixelEncoding & r.supportedPixelEncoding) == 0u) return -1;
				if ((t.bitsPerColorComponent & r.supportedBitsPerColorComponent) == 0u) return -2;
				if ((t.colorimetry & r.supportedColorimetryModes) == 0u) return -3;
				if ((t.dynamicRange & r.supportedDynamicRangeModes) == 0u) return -4;
				// InstallTimingImpl (0x7ff80536cd75..0x7ff80536cdb2): assigns numLinks=2 whenever pixelClock > singleLinkMaxPclk.
				if (singleLinkMaxPclkHz == 0ull) {
					t.numLinks = 0u;
				} else {
					t.numLinks = (t.pixelClockHz > singleLinkMaxPclkHz) ? 2u : 1u;
				}
				// CheckTimingWithRange (0x7ff805366b58): signalConfig, links, totals, pclk, line/frame rate, bounds, 14 charSize divs.
				if ((t.signalConfig & 0x1u) != 0u) return 0x01;
				if ((t.signalConfig & 0x4u) != 0u && (r.supportedSignalConfigs & 0x0cu) == 0u) return 0x22;
				if (t.numLinks >= 2u && r.maxNumLinks != 0u && t.numLinks > r.maxNumLinks) return 0x23;
				const uint64_t hTot = static_cast<uint64_t>(t.hActive) + static_cast<uint64_t>(t.hBlank);
				const uint64_t vTot = static_cast<uint64_t>(t.vActive) + static_cast<uint64_t>(t.vBlank);
				if (hTot == 0ull || vTot == 0ull) return 0x24;
				if (t.pixelClockHz > r.maxPixelClock && r.dscMaxSlicePerLine == 0u) return 0x04;
				if (t.pixelClockHz < r.minPixelClock) return 0x04;
				const uint64_t lineRate = t.pixelClockHz / hTot;
				if (lineRate > r.maxLineRate || lineRate < r.minLineRate) return 0x05;
				const uint64_t frameRate = t.pixelClockHz / (hTot * vTot);
				if (frameRate > r.maxFrameRate || frameRate < r.minFrameRate) return 0x06;
				if (hTot > r.maxHorizontalTotal) return 0x07;
				if (vTot > r.maxVerticalTotal) return 0x08;
				if (t.hActive > r.maxHorizontalActiveClocks || t.hActive < r.minHorizontalActiveClocks) return 0x09;
				if (t.vActive > r.maxVerticalActiveClocks || t.vActive < r.minVerticalActiveClocks) return 0x0a;
				if (t.hSyncOffset > r.maxHorizontalSyncOffsetClocks || t.hSyncOffset < r.minHorizontalSyncOffsetClocks) return 0x0d;
				if (t.hSyncWidth > r.maxHorizontalPulseWidthClocks || t.hSyncWidth < r.minHorizontalPulseWidthClocks) return 0x0e;
				if (t.vSyncOffset > r.maxVerticalSyncOffsetClocks || t.vSyncOffset < r.minVerticalSyncOffsetClocks) return 0x0f;
				if (t.vSyncWidth > r.maxVerticalPulseWidthClocks || t.vSyncWidth < r.minVerticalPulseWidthClocks) return 0x10;
				if (r.charSizeHorizontalActive == 0u || r.charSizeHorizontalBlanking == 0u ||
				    r.charSizeHorizontalSyncOffset == 0u || r.charSizeHorizontalSyncPulse == 0u ||
				    r.charSizeVerticalActive == 0u || r.charSizeVerticalBlanking == 0u ||
				    r.charSizeVerticalSyncOffset == 0u || r.charSizeVerticalSyncPulse == 0u ||
				    r.charSizeHorizontalBorderLeft == 0u || r.charSizeHorizontalBorderRight == 0u ||
				    r.charSizeVerticalBorderTop == 0u || r.charSizeVerticalBorderBottom == 0u ||
				    r.charSizeHorizontalTotal == 0u || r.charSizeVerticalTotal == 0u) return -99; // SIGFPE!
				if ((t.hActive % r.charSizeHorizontalActive) != 0u) return 0x15;
				if ((t.hBlank % r.charSizeHorizontalBlanking) != 0u) return 0x16;
				if ((t.hSyncOffset % r.charSizeHorizontalSyncOffset) != 0u) return 0x17;
				if ((t.hSyncWidth % r.charSizeHorizontalSyncPulse) != 0u) return 0x18;
				if ((t.vActive % r.charSizeVerticalActive) != 0u) return 0x22;
				if ((t.vBlank % r.charSizeVerticalBlanking) != 0u) return 0x19;
				if ((t.vSyncOffset % r.charSizeVerticalSyncOffset) != 0u) return 0x1a;
				if ((t.vSyncWidth % r.charSizeVerticalSyncPulse) != 0u) return 0x1b;
				if ((hTot % r.charSizeHorizontalTotal) != 0u) return 0x20;
				if ((vTot % r.charSizeVerticalTotal) != 0u) return 0x21;
				return 0;
			};

			// 1. 8-bit SDR non-DSC sink.
			rdna4edidmodes::Limits limSdr {};
			const TimingRangeV2Spec specSdr = buildTimingRangeV2Spec(
				trSdr, limSdr, /*dscSupported=*/false, 8u, 10u, 0u, false);
			verifyCommonRange(specSdr, "8-bit SDR non-DSC TimingRangeV2Spec complete");
			expect(specSdr.dscMaxSlicePerLine == 0u && specSdr.dscMaxBPC == 0u &&
			       specSdr.supportedBitsPerColorComponent == 0x0002u &&
			       specSdr.supportedDynamicRangeModes == 0x0001u &&
			       specSdr.maxFrameRate == 480u,
			       "8-bit SDR non-DSC leaves DSC zeroed, advertises 8bpc SDR only, and allows up to 480Hz when 0xFD absent");

			// 2. 10-bit HDR10 DP+DSC sink (e.g. 4K@160Hz, EDID VRR range 48-160Hz).
			rdna4edidmodes::Limits lim4k160 {};
			lim4k160.valid = true; lim4k160.minRefreshMilliHz = 48000u;
			lim4k160.maxRefreshMilliHz = 160000u; lim4k160.maxPixelClockHz = 1420000000ULL;
			const TimingRangeV2Spec specHdrDsc = buildTimingRangeV2Spec(
				trHdr10, lim4k160, /*dscSupported=*/true, 10u, 10u, 2560u, true);
			verifyCommonRange(specHdrDsc, "10-bit HDR10 DSC TimingRangeV2Spec complete");
			expect(specHdrDsc.dscMinSliceHeight == 8u && specHdrDsc.dscMaxSliceHeight == 120u &&
			       specHdrDsc.dscMinSliceWidth == 320u && specHdrDsc.dscMaxSliceWidth == 2560u &&
			       specHdrDsc.dscMinSlicePerLine == 1u && specHdrDsc.dscMaxSlicePerLine == 4u &&
			       specHdrDsc.dscMinBPC == 8u && specHdrDsc.dscMaxBPC == 10u &&
			       specHdrDsc.dscMinBPP == 8u && specHdrDsc.dscMaxBPP == 15u &&
			       specHdrDsc.dscVBR == 0u && specHdrDsc.dscBlockPredEnable == 1u,
			       "10-bit HDR10 DSC populates all VESA DSC slice/BPC/BPP/BP bounds");

			// 3. garnet-fb30=0 escape hatch caps TimingRangeV2Spec bpc/HDR10/dscMaxBPC to 8bpc SDR.
			const uint8_t capNo30 = gatedColorLinkBpcCap(false, 10u);
			const TimingRangeCaps trNo30 = buildTimingRangeCaps(10u, capNo30, ctaHdr, 2720000000ULL, 25920000000ULL, false);
			const TimingRangeV2Spec specNo30 = buildTimingRangeV2Spec(
				trNo30, lim4k160, /*dscSupported=*/true, 10u, capNo30, 2560u, true);
			verifyCommonRange(specNo30, "garnet-fb30=0 TimingRangeV2Spec complete");
			expect(specNo30.supportedBitsPerColorComponent == 0x0002u &&
			       specNo30.supportedDynamicRangeModes == 0x0001u &&
			       specNo30.dscMaxBPC == 8u,
			       "garnet-fb30=0 strictly caps TimingRangeV2Spec bpc, HDR10, and dscMaxBPC at 8");

			// 4. High-refresh monitor (>240Hz) raises maxFrameRate cleanly and caps at 480Hz.
			rdna4edidmodes::Limits lim360 {};
			lim360.valid = true; lim360.minRefreshMilliHz = 48000u;
			lim360.maxRefreshMilliHz = 360000u; lim360.maxPixelClockHz = 1800000000ULL;
			expect_u("360Hz monitor raises maxFrameRate to 362Hz",
			         buildTimingRangeV2Spec(trHdr10, lim360, true, 10u, 10u, 2560u, true).maxFrameRate, 362u);
			rdna4edidmodes::Limits lim600 {};
			lim600.valid = true; lim600.minRefreshMilliHz = 48000u;
			lim600.maxRefreshMilliHz = 600000u; lim600.maxPixelClockHz = 2000000000ULL;
			expect_u("extreme refresh capped at 480Hz",
			         buildTimingRangeV2Spec(trHdr10, lim600, true, 10u, 10u, 2560u, true).maxFrameRate, 480u);

			// 4b. Non-FRL HDMI / DVI TMDS limit helper (165 MHz DVI -> 1 link, 340 MHz HDMI 1.4 -> 2 links, 600 MHz HDMI 2.0 -> 2 links).
			uint64_t pclkOut = 0ull, bwOut = 0ull;
			hdmiNonFrlTimingLimits(true, 165000u, &pclkOut, &bwOut);
			expect(pclkOut == 165000000ULL && bwOut == 3960000000ULL, "DVI 165MHz TMDS limits");
			const TimingRangeCaps trDvi = buildTimingRangeCaps(8u, 8u, rdna4edidmodes::CtaColorCaps {}, pclkOut, bwOut, false);
			const TimingRangeV2Spec specDvi = buildTimingRangeV2Spec(trDvi, limSdr, false, 8u, 8u, 0u, false);
			verifyCommonRange(specDvi, "DVI 165MHz TimingRangeV2Spec reports maxNumLinks=1");
			expect_u("DVI 165MHz maxNumLinks is 1", specDvi.maxNumLinks, 1u);

			hdmiNonFrlTimingLimits(true, 340000u, &pclkOut, &bwOut);
			expect(pclkOut == 340000000ULL && bwOut == 8160000000ULL, "HDMI 1.4 340MHz TMDS limits");
			hdmiNonFrlTimingLimits(true, 600000u, &pclkOut, &bwOut);
			expect(pclkOut == 600000000ULL && bwOut == 14400000000ULL, "HDMI 2.0 600MHz TMDS limits");
			hdmiNonFrlTimingLimits(false, 0u, &pclkOut, &bwOut);
			expect(pclkOut == 600000000ULL && bwOut == 14400000000ULL, "Unparsed HDMI fallback defaults to 600MHz / 14.4Gbps");

			// 4c. HDMI 2.1 FRL + DSC 1.2a TimingRange limits (both HF-VSDB and HF-SCDB) + garnet-hdmi-frl=0 kill-switch.
			{
				struct MockHdmiCaps {
					bool valid { true };
					bool isHdmi { true };
					bool hasHfVsdb { false };
					bool hasHfScdb { false };
					uint32_t maxTmdsClockKhz { 600000u };
					uint8_t maxFrlRateCode { 6u };
					bool dsc12Supported { false };
					bool dscTotalChunkKBytesValid { false };
					uint8_t dscMaxFrlRateCode { 0u };
					uint8_t dscMaxSlicesCode { 0u };
				};
				MockHdmiCaps frl6 {};
				frl6.hasHfVsdb = true;
				uint64_t fPclk = 0ULL, fBw = 0ULL;
				bool fDsc = false;
				// Kill-switch (allowFrl=false) stays capped to TMDS 600 MHz
				hdmiFrlTimingLimits(frl6, 1500000u, 1500000u, false, true, false, &fPclk, &fBw, &fDsc);
				expect(fPclk == 600000000ULL && !fDsc, "FRL kill-switch caps HDMI 2.1 sink to 600 MHz TMDS");
				// Uncompressed FRL6 (48 Gbps -> ~1724 MHz, clamped by 1500 MHz DISPCLK / 1.05 = ~1428 MHz)
				hdmiFrlTimingLimits(frl6, 1500000u, 1500000u, true, true, false, &fPclk, &fBw, &fDsc);
				expect(fPclk > 1400000000ULL && fPclk <= 1430000000ULL && fBw > 40000000000ULL && !fDsc,
				       "Uncompressed FRL6 advertises DISPCLK-clamped ~1.43 GHz / 41.3 Gbps");
				// FRL6 + HF-SCDB DSC 1.2a (8 slices @ 400 MHz = 3.2 GHz, 4-slice single-DSCC = 1.6 GHz; dual-DSCC raises with 2x DISPCLK)
				MockHdmiCaps frl6Dsc {};
				frl6Dsc.hasHfScdb = true;
				frl6Dsc.dsc12Supported = true;
				frl6Dsc.dscTotalChunkKBytesValid = true;
				frl6Dsc.dscMaxFrlRateCode = 6u;
				frl6Dsc.dscMaxSlicesCode = 5u; // 8 slices @ 400 MHz
				hdmiFrlTimingLimits(frl6Dsc, 1600000u, 1600000u, true, true, false, &fPclk, &fBw, &fDsc);
				expect(fDsc && fPclk >= 1520000000ULL, "HF-SCDB FRL6+DSC enables dscCap and raises pixel clock ceiling");
				hdmiFrlTimingLimits(frl6Dsc, 1600000u, 1600000u, true, true, true, &fPclk, &fBw, &fDsc);
				expect(fDsc && fPclk >= 3000000000ULL, "FRL6+DSC with 2:1 ODM dual-DSCC reaches 3.0+ GHz (4K240/8K60)");
			}

			// 4d. Multi-block DDC block slicing up to 8 blocks (1024 B) + bounds rejection
			{
				uint8_t edid8[1024] {};
				edid8[0] = 0x00u; edid8[1] = 0xFFu; edid8[2] = 0xFFu; edid8[3] = 0xFFu;
				edid8[4] = 0xFFu; edid8[5] = 0xFFu; edid8[6] = 0xFFu; edid8[7] = 0x00u;
				edid8[126] = 7u;
				for (size_t blk = 0u; blk < 8u; ++blk) {
					uint8_t *p = edid8 + blk * 128u;
					if (blk > 0u) p[0] = static_cast<uint8_t>(0xB0u + blk);
					uint8_t sum = 0u;
					for (size_t i = 0u; i < 127u; ++i) sum = static_cast<uint8_t>(sum + p[i]);
					p[127] = static_cast<uint8_t>(0u - sum);
				}
				uint8_t slice[128] {};
				expect(!sliceDdcBlock(edid8, sizeof(edid8), 0u, slice), "sliceDdcBlock rejects block 0");
				expect(!sliceDdcBlock(edid8, sizeof(edid8), 9u, slice), "sliceDdcBlock rejects block 9 (>MaxBlocks)");
				for (uint32_t b = 1u; b <= 8u; ++b) {
					const uint8_t wantByte0 = (b == 1u) ? 0x00u : static_cast<uint8_t>(0xB0u + (b - 1u));
					expect(sliceDdcBlock(edid8, sizeof(edid8), b, slice) && slice[0] == wantByte0,
					       "sliceDdcBlock extracts blocks 1..8 cleanly");
				}
			}

			// 5. Simulate CoreDisplay fbRange_b + InstallTimingImpl (numLinks) + CheckTimingWithRange (fbRange_a)
			//    + validateDetailedTimingCandidate across the live 148.5 vs 297 MHz boundary up to 4K@240 & 5120x2160!
			auto mkCand = [](uint32_t w, uint32_t hb, uint32_t hso, uint32_t hsp,
			                 uint32_t h, uint32_t vb, uint32_t vso, uint32_t vsp,
			                 uint64_t pclk, uint16_t bpc, uint16_t col, uint16_t dyn,
			                 uint16_t dscBpp = 0u) {
				DetailedTimingCandidate c {};
				c.modeId = 0x80001000u;
				c.signalConfig = 0u;
				c.pixelClockHz = pclk;
				c.hActive = w; c.hBlank = hb; c.hSyncOffset = hso; c.hSyncWidth = hsp;
				c.vActive = h; c.vBlank = vb; c.vSyncOffset = vso; c.vSyncWidth = vsp;
				c.pixelEncoding = 0x0001u;
				c.bitsPerColorComponent = bpc;
				c.colorimetry = col;
				c.dynamicRange = dyn;
				c.dscCompressedBitsPerPixel = dscBpp;
				return c;
			};

			// Regression proof: maxNumLinks=1 reproduces the exact CoreDisplay 165 MHz single-link boundary:
			// 1080p@60 (148.5 MHz, numLinks=1) PASS vs 1080p@100 (297.0 MHz, numLinks=2) FAIL 0x23 (fbRange_a 0xe00002e2)!
			TimingRangeV2Spec brokenSingleLink = specHdrDsc;
			brokenSingleLink.maxNumLinks = 1u;
			const DetailedTimingCandidate t1080p60 = mkCand(1920, 280, 88, 44, 1080, 45, 4, 5, 148500000ULL, 0x0004u, 0x0001u, 0x0002u);
			const DetailedTimingCandidate t1080p100 = mkCand(1920, 720, 528, 44, 1080, 45, 4, 5, 297000000ULL, 0x0004u, 0x0001u, 0x0002u);
			expect_u("Broken maxNumLinks=1 passes 1920x1080@60 (148.5 MHz, numLinks=1)",
			         simCoreDisplayRangeCheck(brokenSingleLink, t1080p60), 0u);
			expect_u("Broken maxNumLinks=1 reproduces fbRange_a (0x23) failure on 1920x1080@100 (297 MHz, numLinks=2)",
			         simCoreDisplayRangeCheck(brokenSingleLink, t1080p100), 0x23u);

			// Full validation caps matching Navi 44 + 64 MiB console aperture + 4K@160/240 DSC.
			DetailedTimingValidationCaps vcapsHdr {};
			vcapsHdr.maxPixelClockHz        = trHdr10.maxPixelClockHz;
			vcapsHdr.maxApertureBytes       = 67043328ULL; // live 64 MiB console VRAM aperture
			vcapsHdr.consoleWidth           = 3840u;
			vcapsHdr.consoleHeight          = 2160u;
			vcapsHdr.consoleRowBytes        = 3840u * 4u;
			vcapsHdr.limits                 = lim4k160;
			vcapsHdr.supportedPixelEncoding = trHdr10.supportedPixelEncoding;
			vcapsHdr.supportedBpc           = trHdr10.supportedBitsPerColorComponent;
			vcapsHdr.supportedColorimetry   = trHdr10.supportedColorimetryModes;
			vcapsHdr.supportedDynamicRange  = trHdr10.supportedDynamicRangeModes;
			vcapsHdr.allow30Bit             = true;
			vcapsHdr.dscSupported           = true;

			auto checkBoth = [&](const TimingRangeV2Spec &spec, const DetailedTimingValidationCaps &vc,
			                     const DetailedTimingCandidate &cand, uint64_t slMax, const char *label) {
				expect_u(label, simCoreDisplayRangeCheck(spec, cand, slMax), 0u);
				DetailedTimingCandidate drvCand = cand;
				drvCand.numLinks = (cand.pixelClockHz > slMax) ? 2u : 1u;
				InstalledMode out {};
				expect(validateDetailedTimingCandidate(drvCand, vc, &out), label);
			};

			checkBoth(specHdrDsc, vcapsHdr, mkCand(640, 160, 16, 96, 480, 45, 10, 2, 25175000ULL, 0x0002u, 0x0001u, 0x0001u),
			          165000000ULL, "CoreDisplay+Driver accept 640x480@60 SDR_RGB__8_Native");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(1920, 830, 638, 44, 1080, 45, 4, 5, 74250000ULL, 0x0002u, 0x0001u, 0x0001u),
			          165000000ULL, "CoreDisplay+Driver accept 1920x1080@24 CTA SDR_RGB__8_Native despite 48Hz VRR min");
			checkBoth(specHdrDsc, vcapsHdr, t1080p60, 165000000ULL, "CoreDisplay+Driver accept 1920x1080@60 HDR10_RGB_10_Native");
			checkBoth(specHdrDsc, vcapsHdr, t1080p100, 165000000ULL, "CoreDisplay+Driver accept 1920x1080@100 (297 MHz, numLinks=2) HDR10_RGB_10_Native");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(1920, 280, 88, 44, 1080, 45, 4, 5, 297000000ULL, 0x0004u, 0x0001u, 0x0002u),
			          165000000ULL, "CoreDisplay+Driver accept 1920x1080@120 (297 MHz, numLinks=2) HDR10_RGB_10_Native");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(2560, 160, 48, 32, 1440, 85, 3, 5, 497750000ULL, 0x0004u, 0x0001u, 0x0002u),
			          165000000ULL, "CoreDisplay+Driver accept 2560x1440@120 (497.75 MHz) HDR10_RGB_10_Native");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 160, 48, 32, 2160, 62, 3, 5, 533250000ULL, 0x0002u, 0x0001u, 0x0001u),
			          165000000ULL, "CoreDisplay+Driver accept 3840x2160@60 (533.25 MHz) SDR_RGB__8_Native");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 160, 48, 32, 2160, 62, 3, 5, 533250000ULL, 0x0004u, 0x0001u, 0x0002u),
			          165000000ULL, "CoreDisplay+Driver accept 3840x2160@60 (533.25 MHz) HDR10_RGB_10_Native (DP)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 560, 176, 88, 2160, 90, 8, 10, 1188000000ULL, 0x0004u, 0x0001u, 0x0002u),
			          165000000ULL, "CoreDisplay+Driver accept 3840x2160@120 (1188 MHz) HDR10_RGB_10_Native (DP)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 160, 48, 32, 2160, 40, 3, 5, 1408000000ULL, 0x0004u, 0x0001u, 0x0002u),
			          165000000ULL, "CoreDisplay+Driver accept 3840x2160@160 DSC (1408 MHz, bpp=0) HDR10_RGB_10_Native (DP)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 160, 48, 32, 2160, 40, 3, 5, 1408000000ULL, 0x0004u, 0x0001u, 0x0002u, 128u),
			          165000000ULL, "CoreDisplay+Driver accept 3840x2160@160 DSC (1408 MHz, bpp=8.0) HDR10_RGB_10_Native (DP)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 80, 8, 32, 2160, 122, 3, 5, 2145600000ULL, 0x0004u, 0x0001u, 0x0002u, 128u),
			          165000000ULL, "CoreDisplay+Driver accept 3840x2160@240 DSC (2.15 GHz) HDR10_RGB_10_Native (DP)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(5120, 160, 48, 32, 2160, 62, 3, 5, 1407000000ULL, 0x0004u, 0x0001u, 0x0002u, 128u),
			          165000000ULL, "CoreDisplay+Driver accept 5120x2160@120 ultrawide DSC HDR10_RGB_10_Native (DP)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 560, 176, 88, 2160, 90, 8, 10, 594000000ULL, 0x0002u, 0x0080u, 0x0001u),
			          340000000ULL, "CoreDisplay+Driver accept 3840x2160@60 (594 MHz, numLinks=2) SDR_RGB__8_BT709 (HDMI)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 560, 176, 88, 2160, 90, 8, 10, 594000000ULL, 0x0004u, 0x0100u, 0x0002u),
			          340000000ULL, "CoreDisplay+Driver accept 3840x2160@60 (594 MHz, numLinks=2) HDR10_RGB_10_BT2020 (HDMI)");
			checkBoth(specHdrDsc, vcapsHdr, mkCand(3840, 560, 176, 88, 2160, 90, 8, 10, 1188000000ULL, 0x0004u, 0x0100u, 0x0002u),
			          340000000ULL, "CoreDisplay+Driver accept 3840x2160@120 (1188 MHz) HDR10_RGB_10_BT2020 (HDMI 2.1 FRL)");

			// DisplayID-only 360Hz monitor (limits.valid == false) accepted by both TimingRange and validator.
			rdna4edidmodes::Limits noFdLimits {};
			DetailedTimingValidationCaps vcapsNoFd = vcapsHdr;
			vcapsNoFd.limits = noFdLimits;
			const TimingRangeV2Spec specNoFd = buildTimingRangeV2Spec(trHdr10, noFdLimits, true, 10u, 10u, 2560u, true);
			checkBoth(specNoFd, vcapsNoFd, mkCand(1920, 160, 48, 32, 1080, 112, 3, 5, 892000000ULL, 0x0004u, 0x0001u, 0x0002u),
			          165000000ULL, "DisplayID-only 360Hz timing accepted without Block 0 0xFD range limits");

			expect(simCoreDisplayRangeCheck(specNo30, mkCand(3840, 160, 48, 32, 2160, 62, 3, 5, 533250000ULL, 0x0004u, 0x0001u, 0x0002u)) != 0,
			       "CoreDisplay range declines HDR10_RGB_10_Native when garnet-fb30=0");
			expect_u("CoreDisplay range still accepts 4K@160 SDR_RGB__8_Native (numLinks=2) when garnet-fb30=0",
			         simCoreDisplayRangeCheck(specNo30, mkCand(3840, 160, 48, 32, 2160, 40, 3, 5, 1408000000ULL, 0x0002u, 0x0001u, 0x0001u)), 0u);
		}

		// Exhaustive truth table for hdr10_preconditions_met (gate, bt2020, PQ EOTF, SMD Type 1, bpc, depth, req).
		// Both depth=0 and depth=1 are admitted when linkBpc>=10u; invalid depths (-1, 2) fail closed.
		static constexpr int32_t kTestDepths[] = { -1, 0, 1, 2 };
		for (int g = 0; g < 2; ++g) {
			for (int c20 = 0; c20 < 2; ++c20) {
				for (int e = 0; e < 2; ++e) {
					for (int smd = 0; smd < 2; ++smd) {
						for (int b = 0; b < 2; ++b) {
							for (int32_t d : kTestDepths) {
								for (int r = 0; r < 2; ++r) {
									rdna4edidmodes::CtaColorCaps c {};
									c.bt2020rgb = (c20 != 0);
									c.eotfMask  = e ? 0x04u : 0x01u;
									c.smdMask   = smd ? 0x01u : 0x00u;
									const bool got = hdr10_preconditions_met(g != 0, c, b ? 10u : 8u, d, r != 0);
									const bool want = (g && c20 && e && smd && b && (d == 0 || d == 1) && r);
									expect(got == want, "hdr10_preconditions_met matches exact conjunction");
								}
							}
						}
					}
				}
			}
		}

		// Programmable detailed timing validation & installation (CoreDisplay IOFBInstallMode / HDR10 protocol).
		{
			DetailedTimingValidationCaps hdrCaps {};
			hdrCaps.maxPixelClockHz        = 1600000000ULL;
			hdrCaps.maxApertureBytes       = kMaxFullBarConsoleApertureBytes;
			hdrCaps.consoleWidth           = 3840u;
			hdrCaps.consoleHeight          = 2160u;
			hdrCaps.consoleRowBytes        = 3840u * 4u;
			hdrCaps.limits.valid           = true;
			hdrCaps.limits.minRefreshMilliHz = 48000u;
			hdrCaps.limits.maxRefreshMilliHz = 160000u;
			hdrCaps.limits.maxPixelClockHz = 1600000000ULL;
			hdrCaps.supportedPixelEncoding = trHdr10.supportedPixelEncoding;
			hdrCaps.supportedBpc           = trHdr10.supportedBitsPerColorComponent;
			hdrCaps.supportedColorimetry   = trHdr10.supportedColorimetryModes;
			hdrCaps.supportedDynamicRange  = trHdr10.supportedDynamicRangeModes;
			hdrCaps.allow30Bit             = true;
			hdrCaps.dscSupported           = true;

			DetailedTimingCandidate hdrCand {};
			hdrCand.modeId                 = 0x80000005u;
			hdrCand.signalConfig           = 0u;
			hdrCand.pixelClockHz           = 533250000ULL;
			hdrCand.hActive                = 3840u;
			hdrCand.hBlank                 = 160u;
			hdrCand.hSyncOffset            = 48u;
			hdrCand.hSyncWidth             = 32u;
			hdrCand.vActive                = 2160u;
			hdrCand.vBlank                 = 62u;
			hdrCand.vSyncOffset            = 3u;
			hdrCand.vSyncWidth             = 5u;
			hdrCand.hSyncConfig            = 1u;
			hdrCand.vSyncConfig            = 0u;
			hdrCand.pixelEncoding          = 0x0001u;
			hdrCand.bitsPerColorComponent  = 0x0004u;
			hdrCand.colorimetry            = 0x0100u;
			hdrCand.dynamicRange           = 0x0002u;

			InstalledMode hdrMode {};
			expect(validateDetailedTimingCandidate(hdrCand, hdrCaps, &hdrMode) &&
			       hdrMode.isHdr10() && hdrMode.modeId == 0x80000005u &&
			       hdrMode.signalConfig == 0u &&
			       hdrMode.color.colorimetry == 0x0100u && hdrMode.color.bitsPerColorComponent == 0x0004u,
			       "valid 4K60 10bpc BT2020 HDR10 programmable timing accepted and preserves signalConfig=0");

			// DP HDR10_RGB_10_Native (CoreDisplay DP wire format: colorimetry=NativeRGB 0x0001, dynamicRange=HDR10 0x0002).
			DetailedTimingCandidate dpHdrCand = hdrCand;
			dpHdrCand.modeId = 0x80000006u;
			dpHdrCand.colorimetry = 0x0001u;
			InstalledMode dpHdrMode {};
			expect(validateDetailedTimingCandidate(dpHdrCand, hdrCaps, &dpHdrMode) &&
			       dpHdrMode.isHdr10() && dpHdrMode.color.colorimetry == 0x0001u,
			       "DP HDR10_RGB_10_Native programmable timing accepted on BT2020 HDR10 sink");

			// 4K@160Hz DSC DP HDR10_RGB_10_Native + CTA 24Hz SDR (below 48Hz VRR min) both accepted.
			DetailedTimingCandidate dsc4k160Hdr = dpHdrCand;
			dsc4k160Hdr.pixelClockHz = 1408000000ULL;
			dsc4k160Hdr.vBlank = 40u;
			expect(validateDetailedTimingCandidate(dsc4k160Hdr, hdrCaps, nullptr),
			       "4K@160Hz DSC HDR10_RGB_10_Native accepted");
			DetailedTimingCandidate cta1080p24 = hdrCand;
			cta1080p24.hActive = 1920u; cta1080p24.hBlank = 830u; cta1080p24.hSyncOffset = 638u; cta1080p24.hSyncWidth = 44u;
			cta1080p24.vActive = 1080u; cta1080p24.vBlank = 45u; cta1080p24.vSyncOffset = 4u; cta1080p24.vSyncWidth = 5u;
			cta1080p24.pixelClockHz = 74250000ULL;
			cta1080p24.bitsPerColorComponent = 0x0002u;
			cta1080p24.colorimetry = 0x0080u; // HDMI SDR_RGB__8_BT709
			cta1080p24.dynamicRange = 0x0001u;
			expect(validateDetailedTimingCandidate(cta1080p24, hdrCaps, nullptr),
			       "HDMI CTA 1080p@24 SDR_RGB__8_BT709 accepted even when Block0 0xFD minRefresh=48Hz");

			// Negative rejections: SDR-only sink, allow30Bit=false, 8bpc HDR10, sRGB/BT709 HDR10, interlaced, rotated, scaled, YCbCr, 8K aperture overflow.
			DetailedTimingValidationCaps sdrCaps = hdrCaps;
			sdrCaps.supportedDynamicRange = 0x0001u;
			expect(!validateDetailedTimingCandidate(hdrCand, sdrCaps, nullptr) &&
			       !validateDetailedTimingCandidate(dpHdrCand, sdrCaps, nullptr),
			       "HDR10 timing (BT2020 and NativeRGB) rejected when sink is SDR-only");
			DetailedTimingValidationCaps noBt2020Caps = hdrCaps;
			noBt2020Caps.supportedColorimetry = kRangeColorimetrySdrBase;
			expect(!validateDetailedTimingCandidate(dpHdrCand, noBt2020Caps, nullptr),
			       "DP HDR10_RGB_10_Native rejected if sink lacks BT2020 colorimetry");
			DetailedTimingValidationCaps no30Caps = hdrCaps;
			no30Caps.allow30Bit = false;
			no30Caps.supportedBpc = buildTimingRangeCaps(10u, gatedColorLinkBpcCap(false, 10u), ctaHdr, 2720000000ULL, 0ULL, false).supportedBitsPerColorComponent;
			no30Caps.supportedDynamicRange = 0x0001u;
			expect(!validateDetailedTimingCandidate(hdrCand, no30Caps, nullptr),
			       "HDR10 timing rejected when allow30Bit=false");
			DetailedTimingCandidate sdr10Cand = hdrCand;
			sdr10Cand.colorimetry = 0x0001u;
			sdr10Cand.dynamicRange = 0x0001u;
			sdr10Cand.bitsPerColorComponent = 0x0004u;
			expect(!validateDetailedTimingCandidate(sdr10Cand, no30Caps, nullptr),
			       "10bpc SDR timing rejected when garnet-fb30=0 caps TimingRange to 8bpc");

			DetailedTimingCandidate bad = hdrCand;
			bad.bitsPerColorComponent = 0x0002u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "8bpc HDR10 timing rejected");
			bad = hdrCand; bad.colorimetry = 0x0002u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "sRGB HDR10 timing rejected");
			bad = hdrCand; bad.colorimetry = 0x0080u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "BT709 HDR10 timing rejected");
			bad = hdrCand; bad.colorimetry = 0x0101u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "multi-bit colorimetry rejected");
			bad = hdrCand; bad.signalConfig = 0x00000005u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "interlaced timing rejected");
			bad = hdrCand; bad.scalerFlags = 0x00000030u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "rotated timing rejected");
			bad = hdrCand; bad.horizontalScaled = 1920u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "hardware-scaled timing rejected");
			bad = hdrCand; bad.pixelEncoding = 0x0004u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "YCbCr pixelEncoding rejected");
			bad = hdrCand; bad.dynamicRange = 0x0004u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "unsupported dynamicRange rejected");
			bad = hdrCand; bad.hActive = 7680u; bad.vActive = 4320u;
			expect(!validateDetailedTimingCandidate(bad, hdrCaps, nullptr), "8K timing rejected on 64 MiB aperture");
			bad = hdrCand; bad.dscCompressedBitsPerPixel = 128u;
			DetailedTimingValidationCaps noDsc = hdrCaps; noDsc.dscSupported = false;
			expect(!validateDetailedTimingCandidate(bad, noDsc, nullptr), "DSC timing rejected when link has no DSC");

			// Install SDR + HDR10 programmable modes (with bit 31 set, negative as int32_t!) into ModeTable.
			DetailedTimingCandidate sdrCand = hdrCand;
			sdrCand.modeId = 0x80000001u;
			sdrCand.bitsPerColorComponent = 0x0002u;
			sdrCand.colorimetry = 0x0002u;
			sdrCand.dynamicRange = 0x0001u;
			InstalledMode sdrMode {};
			expect(validateDetailedTimingCandidate(sdrCand, hdrCaps, &sdrMode) && !sdrMode.isHdr10(),
			       "valid 4K60 SDR programmable timing accepted");

			ModeTable ptbl = tbl;
			size_t slot0 = 99u, slot1 = 99u, slotDup = 99u;
			expect(upsertInstalledMode(ptbl, sdrMode, &slot0) && upsertInstalledMode(ptbl, hdrMode, &slot1) &&
			       slot0 == 0u && slot1 == 1u && ptbl.installedCount == 2u,
			       "upsertInstalledMode stores SDR and HDR10 programmable modes at sequential slots");
			expect(upsertInstalledMode(ptbl, hdrMode, &slotDup) && slotDup == 1u && ptbl.installedCount == 2u,
			       "upsertInstalledMode deduplicates existing modeId in-place");

			const int32_t hdrId = static_cast<int32_t>(0x80000005u);
			const int32_t sdrId = static_cast<int32_t>(0x80000001u);
			expect(hdrId < 0, "programmable mode ID has bit 31 set (negative as SInt32)");
			expect(modeIsHdr10(ptbl, hdrId) && !modeIsHdr10(ptbl, sdrId) && !modeIsHdr10(ptbl, 1),
			       "modeIsHdr10 identifies only installed HDR10 programmable modes");

			rdna4edidmodes::DetailedTiming resolved {};
			expect(modeForId(ptbl, hdrId, &resolved) && resolved.width == 3840u && resolved.height == 2160u,
			       "modeForId resolves negative SInt32 programmable mode ID");
			ModeInfoSummary hdrInfo {};
			expect(modeInfoForId(ptbl, hdrId, &hdrInfo, /*allow30=*/true) &&
			       hdrInfo.maxDepthIndex == 1u && (hdrInfo.flags & 0x4u) == 0u,
			       "HDR10 programmable mode exposes depth 1 and never claims Default flag");
			PixelSpec hdrPx {};
			expect(pixelSpecForMode(ptbl, hdrId, 1, true, &hdrPx, /*allow30=*/true) &&
			       hdrPx.bitsPerComponent == 10u && hdrPx.activeWidth == 3840u,
			       "pixelSpecForMode resolves 30-bit pixel spec for HDR10 programmable mode");
			expect(!modeForId(ptbl, static_cast<int32_t>(0x80000099u), &resolved),
			       "unknown negative mode ID still rejected");

			clearInstalledModes(ptbl);
			expect(ptbl.installedCount == 0u && !modeForId(ptbl, hdrId, &resolved) &&
			       modeForId(ptbl, static_cast<int32_t>(ptbl.activeModeId), &resolved),
			       "clearInstalledModes removes programmable modes while preserving base EDID modes");
		}

		// Effective 30-bit link bpc: DP and HDMI outputs can upgrade from GOP 8 bpc up to linkBpcCap;
		// DVI and undetected outputs stay clamped to min(activeLinkBpc, linkBpcCap).
		expect(canUpgradeLinkBpc(true, true, true, false), "DP output can upgrade link bpc");
		expect(canUpgradeLinkBpc(true, false, true, true), "HDMI sink can upgrade link bpc");
		expect(canUpgradeLinkBpc(true, false, false, false), "unparsed non-DP output stays upgradable");
		expect(!canUpgradeLinkBpc(true, false, true, false), "DVI sink cannot upgrade link bpc");
		expect(!canUpgradeLinkBpc(false, true, true, true), "missing output cannot upgrade link bpc");
		expect_u("DP GOP 8 bpc allows 10 bpc upgrade cap", effective30BitLinkBpc(true, 8u, 10u), 10u);
		expect_u("DP 12 bpc cap preserved", effective30BitLinkBpc(true, 8u, 12u), 12u);
		expect_u("non-upgradable GOP 8 bpc stays 8 bpc", effective30BitLinkBpc(false, 8u, 10u), 8u);
		expect_u("non-upgradable 10 bpc active clamped by cap", effective30BitLinkBpc(false, 10u, 8u), 8u);
		{
			// 10-bit HDMI sink booted at 8-bpc must advertise and accept 10-bpc on kConnectionColorDepthsSupported.
			const bool hdmiUp = canUpgradeLinkBpc(true, false, true, true);
			const uint8_t hdmiEff = effective30BitLinkBpc(hdmiUp, 8u, gatedColorLinkBpcCap(true, 10u));
			const uint32_t hdmiMask = connectionColorDepthsSupported(10u, hdmiEff);
			expect_u("10-bit HDMI sink booted at 8 bpc advertises 8+10 bpc",
			         hdmiMask, kRgbBpcBits8 | kRgbBpcBits10);
			expect(connectionColorDepthRequestAllowed(kRgbBpcBits10, hdmiMask),
			       "10-bit HDMI sink accepts 10-bpc kConnectionColorDepthsSupported request");

			// DVI sink stays 8-bpc only and rejects 10-bpc requests.
			const bool dviUp = canUpgradeLinkBpc(true, false, true, false);
			const uint8_t dviEff = effective30BitLinkBpc(dviUp, 8u, gatedColorLinkBpcCap(false, 10u));
			const uint32_t dviMask = connectionColorDepthsSupported(10u, dviEff);
			expect_u("DVI sink booted at 8 bpc advertises 8 bpc only", dviMask, kRgbBpcBits8);
			expect(!connectionColorDepthRequestAllowed(kRgbBpcBits10, dviMask),
			       "DVI sink rejects 10-bpc kConnectionColorDepthsSupported request");
		}

		// Privileged OSData HDR metadata payload classification (exact 64B apply, 0B/false clear, reject others).
		expect(classifyHdrMetaPayload(true, 64u, false) == HdrMetaPayloadAction::Apply,
		       "exact 64-byte OSData applies HDR metadata");
		expect(classifyHdrMetaPayload(true, 0u, false) == HdrMetaPayloadAction::Clear,
		       "0-byte OSData clears HDR metadata");
		expect(classifyHdrMetaPayload(false, 0u, true) == HdrMetaPayloadAction::Clear,
		       "kOSBooleanFalse clears HDR metadata");
		expect(classifyHdrMetaPayload(true, 63u, false) == HdrMetaPayloadAction::Invalid,
		       "short 63-byte OSData rejected");
		expect(classifyHdrMetaPayload(true, 65u, false) == HdrMetaPayloadAction::Invalid,
		       "oversized 65-byte OSData rejected");
		expect(classifyHdrMetaPayload(false, 64u, false) == HdrMetaPayloadAction::Invalid,
		       "non-OSData object rejected");

		// Deduplicated FB telemetry ring + overflow wrap + formatting (zero raw kernel byte dump).
		FbTelemetryState tel {};
		fbTelemetryRecordAttr(tel, 'G', 0x6864726du, 0u);
		fbTelemetryRecordAttr(tel, 'G', 0x6864726du, 1u);
		expect_u("attr dedup keeps single slot", tel.attrCount, 1u);
		expect_u("attr dedup increments count", tel.attrs[0].count, 2u);
		for (uint32_t i = 0u; i < 40u; ++i) fbTelemetryRecordAttr(tel, 'S', 0x41414100u + i, i);
		expect_u("attr ring bounds count at kMaxAttrs", tel.attrCount, FbTelemetryState::kMaxAttrs);
		fbTelemetryRecordHdrm(tel, false);
		fbTelemetryRecordHdrm(tel, true);
		fbTelemetryRecordTiming(tel, 'D', 3840u, 2160u, 533250u, 1u, 4u, 0x0100u, 2u);
		fbTelemetryRecordGamma(tel, 3u, 256u, 16u, true, 0x0000u, 0xffffu);
		char fbBuf[768] {};
		const size_t fbLen = formatFbAttrSeen(tel, fbBuf, sizeof(fbBuf));
		expect(fbLen > 0u && std::strstr(fbBuf, "timings=D:3840x2160") != nullptr &&
		       std::strstr(fbBuf, "gamma=1:3x256x16[0000..ffff]") != nullptr &&
		       std::strstr(fbBuf, "hdrm=2:v1") != nullptr,
		       "formatFbAttrSeen renders attr/timing/gamma/hdrm telemetry without raw bytes");

		// Deduplicated AGDC unknown command ring + 16 B input head capture.
		AgdcUnknownRing ag {};
		const uint8_t inHead[20] = { 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
		agdcRecordUnknown(ag, 0x0999u, 20u, 64u, inHead, sizeof(inHead));
		agdcRecordUnknown(ag, 0x0999u, 20u, 64u, inHead, sizeof(inHead));
		expect_u("AGDC unknown dedup count", ag.count, 1u);
		expect_u("AGDC unknown repeat tally", ag.entries[0].count, 2u);
		expect_u("AGDC unknown head capped at 16 B", ag.entries[0].inHeadLen, 16u);
		for (uint32_t i = 0u; i < 20u; ++i) agdcRecordUnknown(ag, 0x1000u + i, 4u, 8u, inHead, 4u);
		expect_u("AGDC unknown ring bounded at kMaxEntries", ag.count, AgdcUnknownRing::kMaxEntries);
		char agBuf[512] {};
		const size_t agLen = formatAgdcSeen(ag, agBuf, sizeof(agBuf));
		expect(agLen > 0u && std::strstr(agBuf, "head=aabbccdd") != nullptr,
		       "formatAgdcSeen renders cmd, sizes, and input head");
	}

	// K-P0-4 & Full-BAR 64 MiB vs Small-BAR 16 MiB early linear display aperture:
	// NEVER borrow another GPU's PE_state.video geometry into RDNA 4 BAR0; preserve
	// cursor guard strictly below vramBase (16 MiB Small-BAR, 64 MiB Full-BAR).
	{
		const uint64_t rdna4Bar0 = 0x7C00000000ull;
		const uint64_t rdna4Bar0Full = 16ull << 30;
		const uint64_t rdna4Bar0Small = 256ull << 20;
		const uint64_t otherGpuFb = 0x4000000000ull; // Foreign iGPU or non-RDNA4 dGPU EFI console

		// Small-BAR (256 MiB): foreign 5K EFI console must stay strictly < 16 MiB vramBase.
		const BootConsolePlan sec5kSmall = planBootConsole(
			rdna4Bar0, rdna4Bar0Small, otherGpuFb, 5120u, 2880u, 5120u * 4u);
		expect(sec5kSmall.valid && !sec5kSmall.ownsBootConsole,
		       "Small-BAR: foreign 5K EFI console does not claim boot console ownership");
		expect_u("Small-BAR: fallback binds BAR0 base", sec5kSmall.consolePhys, rdna4Bar0);
		expect(sec5kSmall.consoleLen < kNonConsoleWorkspaceBaseBytes &&
		       sec5kSmall.consoleLen <= kMaxNonConsoleApertureBytes,
		       "Small-BAR: fallback aperture strictly < 16 MiB vramBase");
		expect_u("Small-BAR: fallback keeps safe 1920 width", sec5kSmall.width, 1920u);
		expect_u("Small-BAR: fallback keeps safe 1080 height", sec5kSmall.height, 1080u);
		expect_u("Small-BAR: non-console vramBase stays 16 MiB",
		         computeEarlyVramBase(rdna4Bar0Small, false, 0ull, 0ull), 16ull << 20);

		// Full-BAR (16 GiB): non-console secondary GPU reserves 64 MiB early aperture (63.9375 MiB
		// usable + 64 KiB cursor guard strictly below 64 MiB vramBase) without borrowing foreign geometry.
		const BootConsolePlan sec5kFull = planBootConsole(
			rdna4Bar0, rdna4Bar0Full, otherGpuFb, 5120u, 2880u, 5120u * 4u);
		expect(sec5kFull.valid && !sec5kFull.ownsBootConsole,
		       "Full-BAR: foreign 5K EFI console does not claim boot console ownership");
		expect_u("Full-BAR: fallback binds BAR0 base", sec5kFull.consolePhys, rdna4Bar0);
		expect_u("Full-BAR: fallback aperture is 64 MiB - 128 KiB", sec5kFull.consoleLen, kMaxFullBarConsoleApertureBytes);
		expect_u("Full-BAR: fallback never borrows foreign width", sec5kFull.width, 1920u);
		expect_u("Full-BAR: fallback never borrows foreign height", sec5kFull.height, 1080u);
		const uint64_t fullNonConsBase = computeEarlyVramBase(rdna4Bar0Full, false, 0ull, 0ull);
		expect_u("Full-BAR: non-console vramBase is 64 MiB", fullNonConsBase, 64ull << 20);
		expect(sec5kFull.consoleLen + kConsoleCursorGuardBytes <= fullNonConsBase,
		       "Full-BAR: non-console aperture + 128 KiB cursor guard fits <= 64 MiB vramBase");

		// Full-BAR (16 GiB) with small 1024x768 CSM GOP console: expands consoleLen to 64 MiB - 128 KiB
		// so 4K/5K linear scanout modes fit cleanly below vramBase = 64 MiB AND rdna4rebar::layout_ok passes.
		const BootConsolePlan ownCsmFull = planBootConsole(
			rdna4Bar0, rdna4Bar0Full, rdna4Bar0, 1024u, 768u, 1024u * 4u);
		expect(ownCsmFull.valid && ownCsmFull.ownsBootConsole,
		       "Full-BAR: in-BAR0 1024x768 CSM console retains ownership");
		expect_u("Full-BAR: CSM consoleLen expands to 64 MiB - 128 KiB",
		         ownCsmFull.consoleLen, kMaxFullBarConsoleApertureBytes);
		const uint64_t csmVramBase = computeEarlyVramBase(rdna4Bar0Full, true, 0ull, ownCsmFull.consoleLen);
		expect_u("Full-BAR: CSM vramBase is 64 MiB", csmVramBase, 64ull << 20);
		uint64_t pts[3] {};
		expect(rdna4rebar::aperture_points(csmVramBase, 15472ull << 20, rdna4Bar0Full, pts) &&
		       rdna4rebar::layout_ok(0ull, ownCsmFull.consoleLen, csmVramBase, pts,
		                             csmVramBase + rdna4rebar::kVisAllocOffset, 15472ull << 20),
		       "Full-BAR: 64 MiB early aperture + 128 KiB cursor guard satisfies rdna4rebar::layout_ok");

		// When RDNA4 itself owns a 4K EFI console inside its BAR0 at +1 MiB, preserve phys/geometry
		// and ensure vramBase >= 64 MiB with cursor guard strictly below vramBase.
		const BootConsolePlan own4k = planBootConsole(
			rdna4Bar0, rdna4Bar0Full, rdna4Bar0 + 0x100000ull, 3840u, 2160u, 3840u * 4u);
		expect(own4k.valid && own4k.ownsBootConsole,
		       "Full-BAR: in-BAR0 4K EFI console retains ownership");
		expect_u("Full-BAR: own 4K consolePhys preserved", own4k.consolePhys, rdna4Bar0 + 0x100000ull);
		expect_u("Full-BAR: own 4K width preserved", own4k.width, 3840u);
		expect_u("Full-BAR: own 4K height preserved", own4k.height, 2160u);
		expect_u("Full-BAR: own 4K at +1 MiB expands up to 64 MiB - 128 KiB - 1 MiB",
		         own4k.consoleLen, kMaxFullBarConsoleApertureBytes - 0x100000ull);
		const uint64_t own4kBase = computeEarlyVramBase(rdna4Bar0Full, true, 0x100000ull, own4k.consoleLen);
		expect_u("Full-BAR: own 4K at +1 MiB vramBase stays 64 MiB", own4kBase, 64ull << 20);
	}

	// Full-BAR 64 MiB vs Small-BAR 16 MiB mode admission on a 1024x768 GOP console.
	{
		uint8_t edidMulti[128] {};
		static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
		std::memcpy(edidMulti, kHdr, 8);
		edidMulti[18] = 1; edidMulti[19] = 4;
		// DTD #0: 3840x2160@60 (533.25 MHz, linear = 33.18 MiB)
		uint8_t *d0 = edidMulti + 54;
		const uint16_t clk4k = 53325u;
		d0[0] = static_cast<uint8_t>(clk4k & 0xffu);
		d0[1] = static_cast<uint8_t>(clk4k >> 8);
		d0[2] = 3840u & 0xffu; d0[3] = 160u & 0xffu;
		d0[4] = ((3840u >> 8) << 4) | (160u >> 8);
		d0[5] = 2160u & 0xffu; d0[6] = 62u & 0xffu;
		d0[7] = ((2160u >> 8) << 4) | (62u >> 8);
		d0[8] = 48u; d0[9] = 32u; d0[10] = (3u << 4) | 5u; d0[17] = 0x1au;
		// DTD #1: 3440x1440@60 (319.75 MHz, linear ~19.01 MiB)
		uint8_t *d1 = edidMulti + 72;
		const uint16_t clkUw = 31975u;
		d1[0] = static_cast<uint8_t>(clkUw & 0xffu);
		d1[1] = static_cast<uint8_t>(clkUw >> 8);
		d1[2] = 3440u & 0xffu; d1[3] = 160u & 0xffu;
		d1[4] = ((3440u >> 8) << 4) | (160u >> 8);
		d1[5] = 1440u & 0xffu; d1[6] = 41u & 0xffu;
		d1[7] = ((1440u >> 8) << 4) | (41u >> 8);
		d1[8] = 48u; d1[9] = 32u; d1[10] = (3u << 4) | 10u; d1[17] = 0x1au;
		// DTD #2: 2560x1440@60 (241.50 MHz, linear = 14.06 MiB)
		uint8_t *d2 = edidMulti + 90;
		const uint16_t clk1440 = 24150u;
		d2[0] = static_cast<uint8_t>(clk1440 & 0xffu);
		d2[1] = static_cast<uint8_t>(clk1440 >> 8);
		d2[2] = 2560u & 0xffu; d2[3] = 160u & 0xffu;
		d2[4] = ((2560u >> 8) << 4) | (160u >> 8);
		d2[5] = 1440u & 0xffu; d2[6] = 41u & 0xffu;
		d2[7] = ((1440u >> 8) << 4) | (41u >> 8);
		d2[8] = 48u; d2[9] = 32u; d2[10] = (3u << 4) | 5u; d2[17] = 0x1au;
		fix_checksum(edidMulti);

		auto hasMode = [](const ModeTable &t, uint32_t w, uint32_t h) {
			for (size_t i = 0u; i < t.list.count; ++i) {
				if (t.list.modes[i].timing.width == w && t.list.modes[i].timing.height == h) return true;
			}
			return false;
		};

		// Full-BAR aperture (64 MiB - 64 KiB): admits 4K (33.18 MiB), ultrawide (19.01 MiB), 1440p (14.06 MiB),
		// and surfaceFitsAperture admits 5K (56.25 MiB) while rejecting 8K (126.56 MiB).
		ModeTable fullTbl {};
		buildModeTable(edidMulti, sizeof(edidMulti), 1024u, 768u, 4096u, &fullTbl,
		               rdna4edidmodes::MaxPixelClockHz, false, false, /*capToFramebuffer=*/true,
		               /*maxApertureBytes=*/kMaxFullBarConsoleApertureBytes);
		expect(hasMode(fullTbl, 3840u, 2160u) && hasMode(fullTbl, 3440u, 1440u) && hasMode(fullTbl, 2560u, 1440u),
		       "Full-BAR 64 MiB aperture admits 4K, ultrawide 3440x1440, and 1440p on 1024x768 GOP console");
		expect(rdna4edidmodes::surfaceFitsAperture(5120u, 2880u, kMaxFullBarConsoleApertureBytes, 1024u, 768u, 4096u),
		       "Full-BAR 64 MiB aperture admits 5K (5120x2880 = 56.25 MiB)");
		expect(!rdna4edidmodes::surfaceFitsAperture(7680u, 4320u, kMaxFullBarConsoleApertureBytes, 1024u, 768u, 4096u),
		       "Full-BAR 64 MiB aperture rejects 8K (7680x4320 = 126.56 MiB)");

		// Small-BAR aperture (16 MiB - 64 KiB): admits 1440p (14.06 MiB), strictly rejects 4K & ultrawide!
		ModeTable smallTbl {};
		buildModeTable(edidMulti, sizeof(edidMulti), 1024u, 768u, 4096u, &smallTbl,
		               rdna4edidmodes::MaxPixelClockHz, false, false, /*capToFramebuffer=*/true,
		               /*maxApertureBytes=*/kMaxNonConsoleApertureBytes);
		expect(hasMode(smallTbl, 2560u, 1440u), "Small-BAR 16 MiB aperture admits 2560x1440 (14.06 MiB)");
		expect(!hasMode(smallTbl, 3840u, 2160u) && !hasMode(smallTbl, 3440u, 1440u),
		       "Small-BAR 16 MiB aperture strictly rejects 4K (33.18 MiB) and 3440x1440 (19.01 MiB)");

		// Uncapped mode table still exposes 4K and ultrawide when maxApertureBytes == 0.
		ModeTable uncapped {};
		buildModeTable(edidMulti, sizeof(edidMulti), 1024u, 768u, 4096u, &uncapped,
		               rdna4edidmodes::MaxPixelClockHz, false, false, /*capToFramebuffer=*/false);
		expect(hasMode(uncapped, 3840u, 2160u) && hasMode(uncapped, 3440u, 1440u),
		       "K-P1-5: uncapped mode table exposes 4K and 3440x1440 EDID modes on 1024x768 GOP console");
	}

	// K-P1-7: DML2.1 HDMI-primary lanes, ultrawide 3440x1440 32-px pitch alignment, and DET clamp.
	{
		expect_u("K-P1-7: HDMI stream lanes forced to 0", dmlStreamLanes(false, 4u), 0u);
		expect_u("K-P1-7: DP stream preserves 4 lanes", dmlStreamLanes(true, 4u), 4u);
		expect_u("K-P1-7: DP stream defaults invalid 0 lanes to 4", dmlStreamLanes(true, 0u), 4u);
		expect_u("K-P1-7: ultrawide 3440 aligns up to 3456 (32-px)", dmlAlignedPitchPixels(3440u, 3440u), 3456u);
		expect_u("K-P1-7: upscaled 3840 overrides smaller 1920 console pitch", dmlAlignedPitchPixels(1920u, 3840u), 3840u);
		expect_u("K-P1-7: dmlSinglePipeDetTarget default 0 -> 6", dmlSinglePipeDetTarget(0u), 6u);
		expect_u("K-P1-7: dmlSinglePipeDetTarget preserves solved 8", dmlSinglePipeDetTarget(8u), 8u);
		expect_u("K-P1-7: dmlSinglePipeDetTarget clamps 20 to single-pipe budget 9", dmlSinglePipeDetTarget(20u), 9u);
	}

	// 2560x1440 UEFI GOP boot -> 3840x2160@160Hz physical resolution switch bounds:
	// Full-BAR admits 4K + synthesized refresh tiers when sameSizeOnly=false; Small-BAR and
	// explicit sameSizeOnly=true reject 4K cleanly.
	{
		uint8_t edid4k160[128] {};
		static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
		std::memcpy(edid4k160, kHdr, 8);
		edid4k160[18] = 1; edid4k160[19] = 4;
		// DTD #0 (preferred): 3840x2160@60 (533.25 MHz)
		uint8_t *d0 = edid4k160 + 54;
		const uint16_t clk4k = 53325u;
		d0[0] = static_cast<uint8_t>(clk4k & 0xffu); d0[1] = static_cast<uint8_t>(clk4k >> 8);
		d0[2] = 3840u & 0xffu; d0[3] = 160u & 0xffu; d0[4] = ((3840u >> 8) << 4) | (160u >> 8);
		d0[5] = 2160u & 0xffu; d0[6] = 62u & 0xffu;  d0[7] = ((2160u >> 8) << 4) | (62u >> 8);
		d0[8] = 48u; d0[9] = 32u; d0[10] = (3u << 4) | 5u; d0[17] = 0x1au;
		// DTD #1: 2560x1440@60 (241.50 MHz)
		uint8_t *d1 = edid4k160 + 72;
		const uint16_t clk2k = 24150u;
		d1[0] = static_cast<uint8_t>(clk2k & 0xffu); d1[1] = static_cast<uint8_t>(clk2k >> 8);
		d1[2] = 2560u & 0xffu; d1[3] = 160u & 0xffu; d1[4] = ((2560u >> 8) << 4) | (160u >> 8);
		d1[5] = 1440u & 0xffu; d1[6] = 41u & 0xffu;  d1[7] = ((1440u >> 8) << 4) | (41u >> 8);
		d1[8] = 48u; d1[9] = 32u; d1[10] = (3u << 4) | 5u; d1[17] = 0x1au;
		// Descriptor #2: Display Range Limits (0xFD): 48..160 Hz, 30..255 kHz (plus offset), maxClk 1600 MHz
		uint8_t *rl = edid4k160 + 90;
		rl[3] = 0xfdu;
		rl[4] = 0x0cu; // H max +255 kHz (bits[3:2]=11 -> maxH = 97 + 255 = 352 kHz)
		rl[5] = 48u;
		rl[6] = 160u;
		rl[7] = 30u;
		rl[8] = 97u;
		rl[9] = 160u; // 1600 MHz
		fix_checksum(edid4k160);

		const uint64_t bar0 = 0x7C00000000ull;
		const BootConsolePlan fullPlan = planBootConsole(
			bar0, 16ull << 30, bar0, 2560u, 1440u, 2560u * 4u);
		const BootConsolePlan smallPlan = planBootConsole(
			bar0, 256ull << 20, bar0, 2560u, 1440u, 2560u * 4u);
		expect(fullPlan.valid && fullPlan.consoleLen == kMaxFullBarConsoleApertureBytes,
		       "2560x1440 Full-BAR boot console reserves 64 MiB - 64 KiB aperture");
		expect(smallPlan.valid && smallPlan.consoleLen < (16ull << 20),
		       "2560x1440 Small-BAR boot console stays below 16 MiB");

		ModeTable fullResize {};
		buildModeTable(edid4k160, sizeof(edid4k160), fullPlan.width, fullPlan.height, fullPlan.rowBytes,
		               &fullResize, 1600000000ULL, /*sameSizeOnly=*/false,
		               /*synthesizeRefreshSteps=*/true, /*capToFramebuffer=*/true,
		               /*maxApertureBytes=*/fullPlan.consoleLen);
		uint32_t mode4k160 = 0u;
		bool saw2k = false;
		for (size_t i = 0u; i < fullResize.list.count; ++i) {
			const auto &m = fullResize.list.modes[i];
			if (m.timing.width == 2560u && m.timing.height == 1440u) saw2k = true;
			if (m.timing.width == 3840u && m.timing.height == 2160u &&
			    m.timing.refreshMilliHz() >= 158000u) {
				mode4k160 = m.modeId;
			}
		}
		expect(saw2k && mode4k160 != 0u,
		       "Full-BAR 2560x1440 GOP console exposes both 2560x1440 and 3840x2160@160Hz when sameSizeOnly=false");
		rdna4edidmodes::DetailedTiming bootAct {};
		expect(modeForId(fullResize, static_cast<int32_t>(fullResize.activeModeId), &bootAct) &&
		       bootAct.width == 2560u && bootAct.height == 1440u,
		       "startup activeModeId stays anchored to 2560x1440 UEFI GOP raster until switch");
		PixelSpec px4k {};
		expect(pixelSpecForMode(fullResize, static_cast<int32_t>(mode4k160), 0, true, &px4k) &&
		       px4k.activeWidth == 3840u && px4k.activeHeight == 2160u &&
		       px4k.bytesPerRow == 15360u &&
		       static_cast<uint64_t>(px4k.bytesPerRow) * px4k.activeHeight <= fullPlan.consoleLen,
		       "3840x2160 PixelSpec pitch (15360 B) and plane bytes fit strictly inside Full-BAR consoleLen");

		ModeTable lockedSize {};
		buildModeTable(edid4k160, sizeof(edid4k160), fullPlan.width, fullPlan.height, fullPlan.rowBytes,
		               &lockedSize, 1600000000ULL, /*sameSizeOnly=*/true,
		               /*synthesizeRefreshSteps=*/true, /*capToFramebuffer=*/true,
		               /*maxApertureBytes=*/fullPlan.consoleLen);
		bool lockedHas4k = false;
		for (size_t i = 0u; i < lockedSize.list.count; ++i) {
			if (lockedSize.list.modes[i].timing.width == 3840u) lockedHas4k = true;
		}
		expect(!lockedHas4k, "sameSizeOnly=true opt-out drops 3840x2160 on 2560x1440 GOP console");

		ModeTable smallResize {};
		buildModeTable(edid4k160, sizeof(edid4k160), smallPlan.width, smallPlan.height, smallPlan.rowBytes,
		               &smallResize, 1600000000ULL, /*sameSizeOnly=*/false,
		               /*synthesizeRefreshSteps=*/true, /*capToFramebuffer=*/true,
		               /*maxApertureBytes=*/smallPlan.consoleLen);
		bool smallHas4k = false, smallHas2k = false;
		for (size_t i = 0u; i < smallResize.list.count; ++i) {
			if (smallResize.list.modes[i].timing.width == 3840u) smallHas4k = true;
			if (smallResize.list.modes[i].timing.width == 2560u) smallHas2k = true;
		}
		expect(smallHas2k && !smallHas4k,
		       "Small-BAR 2560x1440 GOP console strictly rejects 3840x2160 even with sameSizeOnly=false");
	}

	// Physical display dimensions from EDID DTD (mm) and base-block bytes 21..22 (cm) fallback.
	{
		uint8_t physEdid[256] {};
		make_sample_edid(physEdid);
		// Base block: 60 cm x 34 cm = 600 x 340 mm; DTD #0: 597 x 336 mm.
		physEdid[21] = 60u;
		physEdid[22] = 34u;
		uint8_t *d = physEdid + 54;
		d[12] = 597u & 0xffu;
		d[13] = 336u & 0xffu;
		d[14] = static_cast<uint8_t>(((597u >> 8) << 4) | (336u >> 8));
		fix_checksum(physEdid);

		ModeTable pt {};
		buildModeTable(physEdid, sizeof(physEdid), 1920u, 1080u, 8192u, &pt);
		ModeInfoSummary pmi {};
		expect(modeInfoForId(pt, static_cast<int32_t>(pt.activeModeId), &pmi), "phys modeInfoForId succeeds");
		expect_u("DTD physical width mm", pmi.imageWidthMm, 597u);
		expect_u("DTD physical height mm", pmi.imageHeightMm, 336u);

		// Zero DTD mm -> falls back to base-block cm * 10.
		d[12] = 0u;
		d[13] = 0u;
		d[14] = 0u;
		fix_checksum(physEdid);
		ModeTable cmTbl {};
		buildModeTable(physEdid, sizeof(physEdid), 1920u, 1080u, 8192u, &cmTbl);
		ModeInfoSummary cmMi {};
		expect(modeInfoForId(cmTbl, static_cast<int32_t>(cmTbl.activeModeId), &cmMi), "cm fallback modeInfoForId succeeds");
		expect_u("EDID base cm width -> mm", cmMi.imageWidthMm, 600u);
		expect_u("EDID base cm height -> mm", cmMi.imageHeightMm, 340u);
	}

	// Built-in HDR10 sibling mode IDs for DisplayID 2.0 (4K@160Hz) and synthesized CVT-RB2 (4K@144Hz):
	// positive non-colliding IDs (bit 31 = 0), strictly gated on HDR10 caps + 30-bit depth,
	// never marking HDR10 siblings Default, with exact DP/HDMI colorimetry and >165 MHz numLinks=2.
	{
		uint8_t edid3[384] {};
		static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
		std::memcpy(edid3, kHdr, 8);
		edid3[18] = 1; edid3[19] = 4;
		edid3[20] = 0xb5u; // Digital DP, 10 bpc
		edid3[126] = 2u;   // 2 extension blocks: CTA (block 1) + DisplayID 2.0 (block 2)
		// Block 0 DTD #0 (preferred): 3840x2160@60 (533.25 MHz)
		uint8_t *d0 = edid3 + 54;
		const uint16_t clk4k60 = 53325u;
		d0[0] = static_cast<uint8_t>(clk4k60 & 0xffu); d0[1] = static_cast<uint8_t>(clk4k60 >> 8);
		d0[2] = 3840u & 0xffu; d0[3] = 160u & 0xffu; d0[4] = ((3840u >> 8) << 4) | (160u >> 8);
		d0[5] = 2160u & 0xffu; d0[6] = 62u & 0xffu;  d0[7] = ((2160u >> 8) << 4) | (62u >> 8);
		d0[8] = 48u; d0[9] = 32u; d0[10] = (3u << 4) | 5u; d0[17] = 0x1au;
		// Block 0 Range Limits (0xFD): 48..160 Hz, maxH = 352 kHz, maxClk = 1600 MHz
		uint8_t *rl = edid3 + 72;
		rl[3] = 0xfdu; rl[4] = 0x0cu; rl[5] = 48u; rl[6] = 160u;
		rl[7] = 30u;   rl[8] = 97u;   rl[9] = 160u;
		fix_checksum(edid3);

		// Block 1 CTA-861: VIC 118 (4K@120Hz) + BT.2020 RGB + HDR10 Static Metadata (PQ + SMD Type 1).
		uint8_t *cta = edid3 + 128;
		cta[0] = 0x02u; cta[1] = 0x03u; cta[3] = 0xf1u;
		size_t p = 4u;
		cta[p++] = 0x41u; cta[p++] = 118u;                                   // Video DB: VIC 118
		cta[p++] = 0xe3u; cta[p++] = 0x05u; cta[p++] = 0xc0u; cta[p++] = 0u; // Colorimetry DB: BT2020 RGB
		cta[p++] = 0xe6u; cta[p++] = 0x06u; cta[p++] = 0x05u; cta[p++] = 0x01u;
		cta[p++] = 0x60u; cta[p++] = 0x60u; cta[p++] = 0x04u;                // HDR SMD DB: PQ + SMD1
		cta[2] = static_cast<uint8_t>(p);
		fix_checksum(cta);

		// Block 2 DisplayID 2.0 Type VII (0x22): 3840x2160@160Hz (1408 MHz = 4000*2200*160).
		uint8_t *did = edid3 + 256;
		did[0] = 0x70u; did[1] = 0x20u; did[2] = 23u; did[3] = 0x05u; did[4] = 0x00u;
		did[5] = 0x22u; did[6] = 0x02u; did[7] = 20u;
		const uint32_t pclkUnits = 1408000u - 1u;
		did[8]  = static_cast<uint8_t>(pclkUnits & 0xffu);
		did[9]  = static_cast<uint8_t>((pclkUnits >> 8) & 0xffu);
		did[10] = static_cast<uint8_t>((pclkUnits >> 16) & 0xffu);
		did[11] = 0x04u; // progressive
		const uint32_t wM1 = 3839u, hbM1 = 159u, hsoPol = 47u | 0x8000u, hswM1 = 31u;
		const uint32_t hM1 = 2159u, vbM1 = 39u,  vsoPol = 2u,            vswM1 = 4u;
		did[12] = wM1 & 0xffu;    did[13] = (wM1 >> 8) & 0xffu;
		did[14] = hbM1 & 0xffu;   did[15] = (hbM1 >> 8) & 0xffu;
		did[16] = hsoPol & 0xffu; did[17] = (hsoPol >> 8) & 0xffu;
		did[18] = hswM1 & 0xffu;  did[19] = (hswM1 >> 8) & 0xffu;
		did[20] = hM1 & 0xffu;    did[21] = (hM1 >> 8) & 0xffu;
		did[22] = vbM1 & 0xffu;   did[23] = (vbM1 >> 8) & 0xffu;
		did[24] = vsoPol & 0xffu; did[25] = (vsoPol >> 8) & 0xffu;
		did[26] = vswM1 & 0xffu;  did[27] = (vswM1 >> 8) & 0xffu;
		uint32_t innerSum = 0u;
		for (size_t k = 1u; k < 28u; ++k) innerSum += did[k];
		did[28] = static_cast<uint8_t>((256u - (innerSum & 0xffu)) & 0xffu);
		fix_checksum(did);

		rdna4edidmodes::CtaColorCaps ctaCaps {};
		rdna4edidmodes::parseCtaColorCaps(edid3, sizeof(edid3), &ctaCaps);
		const uint8_t sinkBpc = rdna4edidmodes::edidMaxBpc(edid3, sizeof(edid3));
		expect_u("3-block EDID reports 10 bpc", sinkBpc, 10u);
		expect(ctaHdr10Supported(ctaCaps), "3-block EDID parses CTA HDR10 caps");

		// Capability gate matrix: only full HDR10 + 30-bit + >=10 bpc enables built-in HDR10 siblings.
		const rdna4edidmodes::CtaColorCaps sdrCta {};
		rdna4edidmodes::CtaColorCaps noPqCta = ctaCaps; noPqCta.eotfMask = 0x01u;
		rdna4edidmodes::CtaColorCaps noBtCta = ctaCaps; noBtCta.bt2020rgb = false;
		rdna4edidmodes::CtaColorCaps noSmdCta = ctaCaps; noSmdCta.smdMask = 0u;
		expect(allowBuiltinHdr10ForCaps(true, true, true, ctaCaps, 10u, 10u),
		       "allowBuiltinHdr10ForCaps enables when all HDR10 + 30-bit gates pass");
		expect(!allowBuiltinHdr10ForCaps(true, true, true, sdrCta, 10u, 10u),
		       "10-bit SDR-only sink emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(true, true, true, noPqCta, 10u, 10u),
		       "missing PQ EOTF emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(true, true, true, noBtCta, 10u, 10u),
		       "missing BT.2020 RGB emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(true, true, true, noSmdCta, 10u, 10u),
		       "missing SMD Type 1 emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(true, true, true, ctaCaps, 8u, 10u),
		       "8-bit sink emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(true, true, true, ctaCaps, 10u, 8u),
		       "garnet-linkbpc=8 emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(true, true, false, ctaCaps, 10u, 10u),
		       "garnet-fb30=0 emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(false, true, true, ctaCaps, 10u, 10u),
		       "garnet-hdradv=0 emits 0 built-in HDR10 siblings");
		expect(!allowBuiltinHdr10ForCaps(true, false, true, ctaCaps, 10u, 10u),
		       "garnet-hdr10=0 emits 0 built-in HDR10 siblings");

		ModeTable hdrTbl {};
		buildModeTable(edid3, sizeof(edid3), 3840u, 2160u, 3840u * 4u, &hdrTbl,
		               1600000000ULL, /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/true,
		               /*capToFramebuffer=*/true, kMaxFullBarConsoleApertureBytes,
		               /*allowBuiltinHdr10=*/true);

		uint32_t idEdid60 = 0u, idVic120 = 0u, idDid160 = 0u, idCvt144 = 0u;
		size_t eligibleCount = 0u;
		for (size_t i = 0u; i < hdrTbl.list.count; ++i) {
			const auto &m = hdrTbl.list.modes[i];
			if (modeEligibleForBuiltinHdr10(m.timing)) ++eligibleCount;
			const uint32_t hz = m.timing.refreshMilliHz();
			if (m.timing.source == rdna4edidmodes::SourceEdid && hz >= 59000u && hz <= 61000u) idEdid60 = m.modeId;
			if (m.timing.source == rdna4edidmodes::SourceCtaVic && hz >= 119000u && hz <= 121000u) idVic120 = m.modeId;
			if (m.timing.source == rdna4edidmodes::SourceDisplayId && hz >= 159000u && hz <= 161000u) idDid160 = m.modeId;
			if (m.timing.source == rdna4edidmodes::SourceCvtRb2 && hz >= 143000u && hz <= 145000u) idCvt144 = m.modeId;
		}
		expect(idEdid60 != 0u && idVic120 != 0u && idDid160 != 0u && idCvt144 != 0u,
		       "3-block EDID table contains 4K@60 (EDID), 4K@120 (CTA VIC), 4K@160 (DisplayID), and 4K@144 (CVT-RB2)");

		const size_t totalCnt = displayModeCount(hdrTbl);
		expect_u("displayModeCount = base + eligible DisplayID/CVT-RB2 HDR10 siblings",
		         totalCnt, hdrTbl.list.count + eligibleCount);

		int32_t ids[128] {};
		const size_t copied = copyDisplayModeIds(hdrTbl, ids, 128u);
		expect_u("copyDisplayModeIds writes exact displayModeCount entries", copied, totalCnt);
		bool sawHdr160 = false, sawHdr144 = false, sawHdr60 = false, sawHdr120 = false, allPositiveUnique = true;
		for (size_t i = 0u; i < copied; ++i) {
			if (ids[i] <= 0 || (static_cast<uint32_t>(ids[i]) & kDetailedTimingModeIdBit) != 0u) {
				allPositiveUnique = false;
			}
			for (size_t j = i + 1u; j < copied; ++j) {
				if (ids[i] == ids[j]) allPositiveUnique = false;
			}
			if (static_cast<uint32_t>(ids[i]) == builtinHdr10SiblingId(idDid160)) sawHdr160 = true;
			if (static_cast<uint32_t>(ids[i]) == builtinHdr10SiblingId(idCvt144)) sawHdr144 = true;
			if (static_cast<uint32_t>(ids[i]) == builtinHdr10SiblingId(idEdid60)) sawHdr60 = true;
			if (static_cast<uint32_t>(ids[i]) == builtinHdr10SiblingId(idVic120)) sawHdr120 = true;
		}
		expect(allPositiveUnique, "all built-in SDR and HDR10 mode IDs are positive, unique, and bit31=0");
		expect(sawHdr160 && sawHdr144, "4K@160Hz (DisplayID) and 4K@144Hz (CVT-RB2) emit HDR10 sibling IDs");
		expect(!sawHdr60 && !sawHdr120, "Block 0 EDID and Block 1 CTA VIC modes do NOT emit duplicate built-in HDR10 siblings");

		// Probe non-eligible sibling IDs: must fail closed across all lookup helpers.
		const int32_t badEdidHdr = static_cast<int32_t>(builtinHdr10SiblingId(idEdid60));
		const int32_t badVicHdr  = static_cast<int32_t>(builtinHdr10SiblingId(idVic120));
		expect(!modeForId(hdrTbl, badEdidHdr, nullptr) && !modeIsHdr10(hdrTbl, badEdidHdr) &&
		       !modeForId(hdrTbl, badVicHdr, nullptr) && !modeIsHdr10(hdrTbl, badVicHdr),
		       "non-DisplayID/non-CVT sibling IDs fail closed");

		// Verify 4K@160Hz and 4K@144Hz HDR10 sibling pairing (geometry match + flags + depth + pixelSpec).
		const uint32_t checkPairs[2] = { idDid160, idCvt144 };
		for (uint32_t baseId : checkPairs) {
			const int32_t sdrId = static_cast<int32_t>(baseId);
			const int32_t hdrId = static_cast<int32_t>(builtinHdr10SiblingId(baseId));
			expect(!modeIsHdr10(hdrTbl, sdrId) && modeIsHdr10(hdrTbl, hdrId),
			       "built-in SDR base is non-HDR10 and sibling is HDR10");

			TimingSpec tsSdr {}, tsHdr {};
			expect(timingSpecForMode(hdrTbl, sdrId, &tsSdr) && timingSpecForMode(hdrTbl, hdrId, &tsHdr),
			       "timingSpecForMode resolves both SDR base and HDR10 sibling");
			expect(tsSdr.pixelClockHz == tsHdr.pixelClockHz &&
			       tsSdr.hActive == tsHdr.hActive && tsSdr.hBlank == tsHdr.hBlank &&
			       tsSdr.hSyncOffset == tsHdr.hSyncOffset && tsSdr.hSyncWidth == tsHdr.hSyncWidth &&
			       tsSdr.vActive == tsHdr.vActive && tsSdr.vBlank == tsHdr.vBlank &&
			       tsSdr.vSyncOffset == tsHdr.vSyncOffset && tsSdr.vSyncWidth == tsHdr.vSyncWidth &&
			       tsSdr.hPositive == tsHdr.hPositive && tsSdr.vPositive == tsHdr.vPositive,
			       "HDR10 sibling timing is bit-identical to SDR base for DetailedTimingsEqual");
			expect_u("4K high-refresh built-in timing uses numLinks=2", builtinTimingNumLinks(tsHdr.pixelClockHz), 2u);

			ModeInfoSummary miHdr {};
			expect(modeInfoForId(hdrTbl, hdrId, &miHdr, /*allow30=*/true),
			       "modeInfoForId resolves HDR10 sibling");
			expect_u("HDR10 sibling nominalWidth = 3840", miHdr.nominalWidth, 3840u);
			expect_u("HDR10 sibling nominalHeight = 2160", miHdr.nominalHeight, 2160u);
			expect_u("HDR10 sibling maxDepthIndex = 1", miHdr.maxDepthIndex, 1u);
			expect((miHdr.flags & 0x4u) == 0u, "HDR10 sibling NEVER sets kDisplayModeDefaultFlag");
			expect((miHdr.flags & 0x02000000u) == 0u, "HDR10 sibling NEVER sets kDisplayModeNativeFlag");

			PixelSpec pxHdr {};
			expect(pixelSpecForMode(hdrTbl, hdrId, 1, true, &pxHdr, /*allow30=*/true) &&
			       pxHdr.bitsPerComponent == 10u && pxHdr.activeWidth == 3840u && pxHdr.activeHeight == 2160u,
			       "pixelSpecForMode accepts 10-bit depth=1 on HDR10 sibling");
		}
		expect_u("<=165 MHz built-in timing uses numLinks=1", builtinTimingNumLinks(148500000ULL), 1u);
		expect_u("165 MHz exact boundary uses numLinks=1", builtinTimingNumLinks(165000000ULL), 1u);
		expect_u(">165 MHz built-in timing uses numLinks=2", builtinTimingNumLinks(165000001ULL), 2u);

		// Verify both DP and HDMI built-in DisplayID/CVT-RB2 wire colorimetry emit NativeRGB (0x0001)
		// for both SDR and HDR10 so macOS CoreDisplay preserves the monitor's native EDID ICC profile
		// (never forcing kCGColorSpaceITUR_2020/709), while physical HDMI AVI/DRM InfoFrames stay driven
		// by modeIsHdr10() (dynamicRange == 0x0002).
		const TimingColorInfo dpSdr10   = builtinTimingColorInfo(10u, /*isDp=*/true,  /*hdr10=*/false);
		const TimingColorInfo dpHdr10   = builtinTimingColorInfo(10u, /*isDp=*/true,  /*hdr10=*/true);
		const TimingColorInfo hdmiSdr8  = builtinTimingColorInfo(8u,  /*isDp=*/false, /*hdr10=*/false);
		const TimingColorInfo hdmiSdr10 = builtinTimingColorInfo(10u, /*isDp=*/false, /*hdr10=*/false);
		const TimingColorInfo hdmiHdr   = builtinTimingColorInfo(10u, /*isDp=*/false, /*hdr10=*/true);
		expect(dpSdr10.pixelEncoding == 0x0001u && dpSdr10.bitsPerColorComponent == 0x0004u &&
		       dpSdr10.colorimetry == 0x0001u && dpSdr10.dynamicRange == 0x0001u,
		       "DP 10-bit built-in SDR reports RGB444 / 10bpc / NativeRGB / SDR");
		expect(dpHdr10.pixelEncoding == 0x0001u && dpHdr10.bitsPerColorComponent == 0x0004u &&
		       dpHdr10.colorimetry == 0x0001u && dpHdr10.dynamicRange == 0x0002u,
		       "DP built-in HDR10 reports RGB444 / 10bpc / NativeRGB / HDR10");
		expect(hdmiSdr8.pixelEncoding == 0x0001u && hdmiSdr8.bitsPerColorComponent == 0x0002u &&
		       hdmiSdr8.colorimetry == 0x0001u && hdmiSdr8.dynamicRange == 0x0001u,
		       "HDMI 8-bit built-in SDR reports RGB444 / 8bpc / NativeRGB / SDR (preserves native EDID ICC)");
		expect(hdmiSdr10.pixelEncoding == 0x0001u && hdmiSdr10.bitsPerColorComponent == 0x0004u &&
		       hdmiSdr10.colorimetry == 0x0001u && hdmiSdr10.dynamicRange == 0x0001u,
		       "HDMI 10-bit built-in SDR reports RGB444 / 10bpc / NativeRGB / SDR (preserves native EDID ICC)");
		expect(hdmiHdr.pixelEncoding == 0x0001u && hdmiHdr.bitsPerColorComponent == 0x0004u &&
		       hdmiHdr.colorimetry == 0x0001u && hdmiHdr.dynamicRange == 0x0002u,
		       "HDMI built-in HDR10 reports RGB444 / 10bpc / NativeRGB / HDR10 (matches DP, avoids forced BT.2020 ICC)");

		// Disabled gate (SDR monitor / escape hatch): 0 HDR10 siblings exposed and sibling lookup rejected.
		ModeTable sdrOnlyTbl {};
		buildModeTable(edid3, sizeof(edid3), 3840u, 2160u, 3840u * 4u, &sdrOnlyTbl,
		               1600000000ULL, /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/true,
		               /*capToFramebuffer=*/true, kMaxFullBarConsoleApertureBytes,
		               /*allowBuiltinHdr10=*/false);
		expect_u("disabled gate emits 0 built-in HDR10 siblings",
		         displayModeCount(sdrOnlyTbl), sdrOnlyTbl.list.count);
		expect(!modeForId(sdrOnlyTbl, static_cast<int32_t>(builtinHdr10SiblingId(idDid160)), nullptr) &&
		       !modeIsHdr10(sdrOnlyTbl, static_cast<int32_t>(builtinHdr10SiblingId(idDid160))),
		       "disabled gate rejects built-in HDR10 sibling ID");

		// Built-in timing wire-info gating: only DisplayID / CVT-RB2 modes (when allowBuiltinHdr10 is active)
		// emit CoreDisplay wire colorimetry (NativeRGB/BT709/BT2020) and >165 MHz numLinks=2. Standard
		// EDID/CTA/Console built-in modes keep legacy numLinks=1 + SDR/sRGB (0x0002) from live linkBpc so
		// they never shadow CoreDisplay's installed 0x80001xxx catalog (including Default 0x80001000).
		expect_u("activeModeId selects Block 0 4K@60Hz DTD", hdrTbl.activeModeId, idEdid60);
		ModeInfoSummary miActive {};
		expect(modeInfoForId(hdrTbl, static_cast<int32_t>(idEdid60), &miActive, /*allow30=*/true) &&
		       (miActive.flags & 0x4u) != 0u && (miActive.flags & 0x02000000u) != 0u,
		       "activeModeId carries Default (0x4) and Native flags in modeInfoForId");

		BuiltinTimingWireInfo wEdid60Dp {}, wEdid60Hdmi {}, wVic120Dp {}, wEdid60Link10 {};
		expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(idEdid60),
		                                    10u, 8u, 10u, /*canUpgradeLinkBpc=*/true, /*isDp=*/true, &wEdid60Dp),
		       "builtinTimingWireInfoForMode resolves Block 0 EDID 4K@60Hz (DP)");
		expect(wEdid60Dp.numLinks == 1u &&
		       wEdid60Dp.color.pixelEncoding == 0x0001u &&
		       wEdid60Dp.color.bitsPerColorComponent == 0x0002u &&
		       wEdid60Dp.color.colorimetry == 0x0002u &&
		       wEdid60Dp.color.dynamicRange == 0x0001u,
		       "Block 0 EDID 4K@60Hz keeps legacy numLinks=1 / 8bpc / sRGB / SDR (never shadows 0x80001000)");
		expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(idEdid60),
		                                    10u, 8u, 10u, /*canUpgradeLinkBpc=*/true, /*isDp=*/false, &wEdid60Hdmi) &&
		       wEdid60Hdmi.numLinks == 1u && wEdid60Hdmi.color.colorimetry == 0x0002u,
		       "Block 0 EDID 4K@60Hz on HDMI also keeps legacy numLinks=1 / sRGB (never shadows HDMI BT709)");
		expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(idEdid60),
		                                    10u, 10u, 10u, /*canUpgradeLinkBpc=*/true, /*isDp=*/true, &wEdid60Link10) &&
		       wEdid60Link10.numLinks == 1u && wEdid60Link10.color.bitsPerColorComponent == 0x0004u &&
		       wEdid60Link10.color.colorimetry == 0x0002u,
		       "Block 0 EDID 4K@60Hz at 10-bpc link still keeps numLinks=1 / sRGB");
		expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(idVic120),
		                                    10u, 8u, 10u, /*canUpgradeLinkBpc=*/true, /*isDp=*/true, &wVic120Dp) &&
		       wVic120Dp.numLinks == 1u && wVic120Dp.color.bitsPerColorComponent == 0x0002u &&
		       wVic120Dp.color.colorimetry == 0x0002u && wVic120Dp.color.dynamicRange == 0x0001u,
		       "CTA VIC 118 4K@120Hz keeps legacy numLinks=1 / sRGB (preserves installed 4K@120Hz SDR+HDR10)");

		// Console-fallback built-in mode also keeps legacy numLinks=1 / sRGB.
		ModeTable consTbl {};
		buildModeTable(nullptr, 0u, 3840u, 2160u, 3840u * 4u, &consTbl,
		               1600000000ULL, false, false, true, kMaxFullBarConsoleApertureBytes,
		               /*allowBuiltinHdr10=*/true);
		BuiltinTimingWireInfo wCons {};
		expect(builtinTimingWireInfoForMode(consTbl, 1, 10u, 8u, 10u, true, true, &wCons) &&
		       wCons.numLinks == 1u && wCons.color.colorimetry == 0x0002u && wCons.color.dynamicRange == 0x0001u,
		       "console fallback mode keeps legacy numLinks=1 / sRGB");

		// DisplayID 2.0 (4K@160Hz) and CVT-RB2 (4K@144Hz) SDR + HDR10 siblings populate full wire format.
		const uint32_t wirePairs[2] = { idDid160, idCvt144 };
		for (uint32_t baseId : wirePairs) {
			BuiltinTimingWireInfo wSdrDp {}, wHdrDp {}, wSdrHdmi {}, wHdrHdmi {};
			expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(baseId),
			                                    10u, 8u, 10u, true, true, &wSdrDp) &&
			       wSdrDp.numLinks == 2u && wSdrDp.color.pixelEncoding == 0x0001u &&
			       wSdrDp.color.bitsPerColorComponent == 0x0004u &&
			       wSdrDp.color.colorimetry == 0x0001u && wSdrDp.color.dynamicRange == 0x0001u,
			       "DisplayID/CVT-RB2 SDR base populates DP numLinks=2 / 10bpc / NativeRGB / SDR");
			expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(builtinHdr10SiblingId(baseId)),
			                                    10u, 8u, 10u, true, true, &wHdrDp) &&
			       wHdrDp.numLinks == 2u && wHdrDp.color.pixelEncoding == 0x0001u &&
			       wHdrDp.color.bitsPerColorComponent == 0x0004u &&
			       wHdrDp.color.colorimetry == 0x0001u && wHdrDp.color.dynamicRange == 0x0002u,
			       "DisplayID/CVT-RB2 HDR10 sibling populates DP numLinks=2 / 10bpc / NativeRGB / HDR10");
			expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(baseId),
			                                    10u, 8u, 10u, true, false, &wSdrHdmi) &&
			       wSdrHdmi.numLinks == 2u && wSdrHdmi.color.colorimetry == 0x0001u &&
			       wSdrHdmi.color.dynamicRange == 0x0001u,
			       "DisplayID/CVT-RB2 SDR base populates HDMI numLinks=2 / NativeRGB / SDR");
			expect(builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(builtinHdr10SiblingId(baseId)),
			                                    10u, 8u, 10u, true, false, &wHdrHdmi) &&
			       wHdrHdmi.numLinks == 2u && wHdrHdmi.color.colorimetry == 0x0001u &&
			       wHdrHdmi.color.dynamicRange == 0x0002u,
			       "DisplayID/CVT-RB2 HDR10 sibling populates HDMI numLinks=2 / NativeRGB / HDR10");
		}

		// Verify IODisplayTimingRangeV2 retains NativeRGB|sRGB|BT709|BT2020 (8726cd31 fbRange_b invariant)
		// AND CoreDisplay-derived scaled 5120x2880@160Hz HDMI HDR10 with NativeRGB validates cleanly.
		{
			rdna4edidmodes::CtaColorCaps hdmiCtaHdr {};
			hdmiCtaHdr.bt2020rgb = true;
			hdmiCtaHdr.eotfMask  = 0x04u;
			hdmiCtaHdr.smdMask   = 0x01u;
			const TimingRangeCaps hdmiRange = buildTimingRangeCaps(
			    10u, 10u, hdmiCtaHdr, 1600000000ULL, 41386666000ULL, /*allowHdr10=*/true);
			expect((hdmiRange.supportedColorimetryModes & (0x0001u | 0x0002u | 0x0080u | 0x0100u)) ==
			           (0x0001u | 0x0002u | 0x0080u | 0x0100u) &&
			       (hdmiRange.supportedDynamicRangeModes & 0x0003u) == 0x0003u,
			       "TimingRangeV2 keeps NativeRGB|sRGB|BT709|BT2020 and SDR|HDR10 for HDMI CTA+DisplayID modes");
			DetailedTimingValidationCaps hdmiValCaps {};
			hdmiValCaps.maxPixelClockHz        = 1600000000ULL;
			hdmiValCaps.maxApertureBytes       = kMaxFullBarConsoleApertureBytes;
			hdmiValCaps.consoleWidth           = 3840u;
			hdmiValCaps.consoleHeight          = 2160u;
			hdmiValCaps.consoleRowBytes        = 3840u * 4u;
			hdmiValCaps.supportedPixelEncoding = hdmiRange.supportedPixelEncoding;
			hdmiValCaps.supportedBpc           = hdmiRange.supportedBitsPerColorComponent;
			hdmiValCaps.supportedColorimetry   = hdmiRange.supportedColorimetryModes;
			hdmiValCaps.supportedDynamicRange  = hdmiRange.supportedDynamicRangeModes;
			hdmiValCaps.allow30Bit             = true;
			hdmiValCaps.dscSupported           = true;
			hdmiValCaps.allowScaledModes       = true;
			DetailedTimingCandidate cand {};
			cand.modeId                = 0x80001234u;
			cand.horizontalScaled      = 5120u;
			cand.verticalScaled        = 2880u;
			cand.pixelClockHz          = 1408000000ULL;
			cand.hActive               = 3840u;
			cand.hBlank                = 160u;
			cand.hSyncOffset           = 48u;
			cand.hSyncWidth            = 32u;
			cand.vActive               = 2160u;
			cand.vBlank                = 40u;
			cand.vSyncOffset           = 3u;
			cand.vSyncWidth            = 5u;
			cand.numLinks              = 2u;
			cand.pixelEncoding         = 0x0001u;
			cand.bitsPerColorComponent = 0x0004u;
			cand.colorimetry           = 0x0001u; // NativeRGB from builtinTimingColorInfo
			cand.dynamicRange          = 0x0002u; // HDR10
			InstalledMode parsed {};
			expect(validateDetailedTimingCandidate(cand, hdmiValCaps, &parsed) &&
			       parsed.color.colorimetry == 0x0001u && parsed.color.dynamicRange == 0x0002u &&
			       parsed.horizontalScaled == 5120u && parsed.verticalScaled == 2880u,
			       "CoreDisplay scaled 5120x2880@160Hz HDMI HDR10 NativeRGB mode validates and preserves NativeRGB");
		}

		// When allowBuiltinHdr10 is disabled, DisplayID/CVT-RB2 also stay on pre-sibling legacy wire format;
		// installed mode IDs (0x80001xxx) and unknown IDs fail closed.
		BuiltinTimingWireInfo wDidSdrOnly {};
		expect(builtinTimingWireInfoForMode(sdrOnlyTbl, static_cast<int32_t>(idDid160),
		                                    10u, 8u, 10u, true, true, &wDidSdrOnly) &&
		       wDidSdrOnly.numLinks == 1u && wDidSdrOnly.color.colorimetry == 0x0002u &&
		       wDidSdrOnly.color.bitsPerColorComponent == 0x0002u,
		       "allowBuiltinHdr10=false keeps DisplayID modes on legacy numLinks=1 / sRGB");

		InstalledMode inst4k60 {};
		inst4k60.modeId = 0x80001000u;
		inst4k60.timing = hdrTbl.list.modes[0].timing;
		expect(upsertInstalledMode(hdrTbl, inst4k60), "upsert installed 0x80001000");
		BuiltinTimingWireInfo wUnused {};
		expect(!builtinTimingWireInfoForMode(hdrTbl, static_cast<int32_t>(0x80001000u),
		                                     10u, 8u, 10u, true, true, &wUnused) &&
		       !builtinTimingWireInfoForMode(hdrTbl, 9999, 10u, 8u, 10u, true, true, &wUnused),
		       "builtinTimingWireInfoForMode rejects installed and unknown mode IDs");
	}

	// Default-on garnet-scaler (kIOFBScalerInfoKey + scaled InstalledMode validation & echo):
	// enabled by default when desktop Metal is backed (`garnet-scaler=0` disables), exposes 7680x4320
	// up/down-sample caps without StretchOnly, accepts CoreDisplay scale-resolutions-4k modes
	// (3008x1692..6720x3780) on 3840x2160 wire timing, reports scaled nominalWidth/Height while
	// keeping pixelSpecForMode bound to physical hActive x vActive.
	{
		expect(scaler_enabled(false, 0u), "garnet-scaler default ON when absent (val=0)");
		expect(scaler_enabled(false, 1u), "garnet-scaler default ON when absent (val=1)");
		expect(!scaler_enabled(true, 0u), "garnet-scaler=0 disables scaler");
		expect(scaler_enabled(true, 1u), "garnet-scaler=1 keeps scaler enabled");

		const ScalerInfoSpec sc = buildScalerInfoSpec();
		expect_u("IODisplayScalerInformation version == 0", sc.version, 0u);
		expect_u("IODisplayScalerInformation features == UpSample|DownSample (0x6)", sc.scalerFeatures, 0x6u);
		expect((sc.scalerFeatures & 0x1u) == 0u, "IODisplayScalerInformation never sets StretchOnly (0x1)");
		expect((sc.scalerFeatures & 0x30u) == 0u, "IODisplayScalerInformation never advertises Inset/Rotate");
		expect_u("IODisplayScalerInformation maxHorizontalPixels == 7680", sc.maxHorizontalPixels, 7680u);
		expect_u("IODisplayScalerInformation maxVerticalPixels == 4320", sc.maxVerticalPixels, 4320u);
		expect_u("kMaxInstalledModes raised to 1024", kMaxInstalledModes, 1024u);

		DetailedTimingValidationCaps vcaps {};
		vcaps.maxPixelClockHz        = 2720000000ULL;
		vcaps.maxApertureBytes       = kMaxFullBarConsoleApertureBytes; // 63.875 MiB (< 6016x3384 77.66 MiB!)
		vcaps.consoleWidth           = 3840u;
		vcaps.consoleHeight          = 2160u;
		vcaps.consoleRowBytes        = 3840u * 4u;
		vcaps.supportedPixelEncoding = 0x0001u;
		vcaps.supportedBpc           = 0x0006u;
		vcaps.supportedColorimetry   = kRangeColorimetrySdrBase | 0x0100u;
		vcaps.supportedDynamicRange  = 0x0003u;
		vcaps.allow30Bit             = true;
		vcaps.dscSupported           = true;
		vcaps.allowScaledModes       = false;

		DetailedTimingCandidate sc5k {};
		sc5k.modeId                = 0x80001100u;
		sc5k.horizontalScaled      = 5120u;
		sc5k.verticalScaled        = 2880u;
		sc5k.scalerFlags           = 0u;
		sc5k.pixelClockHz          = 1188000000ULL;
		sc5k.hActive               = 3840u; sc5k.hBlank = 560u; sc5k.hSyncOffset = 176u; sc5k.hSyncWidth = 88u;
		sc5k.vActive               = 2160u; sc5k.vBlank = 90u;  sc5k.vSyncOffset = 8u;   sc5k.vSyncWidth = 10u;
		sc5k.hSyncConfig           = 1u;    sc5k.vSyncConfig = 1u;
		sc5k.numLinks              = 2u;
		sc5k.pixelEncoding         = 0x0001u;
		sc5k.bitsPerColorComponent = 0x0004u;
		sc5k.colorimetry           = 0x0001u; // DP NativeRGB
		sc5k.dynamicRange          = 0x0001u; // SDR

		InstalledMode im {};
		expect(!validateDetailedTimingCandidate(sc5k, vcaps, &im),
		       "garnet-scaler=0 (kill switch) rejects 5120x2880 scaled mode on 3840x2160");

		// Default-on enabled: accept 3008x1692 (upsample), 5120x2880, 6016x3384, 6720x3780 (downsample)
		// including HDR10 scaled variants, while still binding aperture & pixelSpec to 3840x2160!
		vcaps.allowScaledModes = true;
		const uint32_t scaledPairs[][2] = {
			{ 3008u, 1692u },
			{ 5120u, 2880u },
			{ 6016u, 3384u },
			{ 6720u, 3780u },
		};
		ModeTable scTbl {};
		uint8_t dummyEdid[128] {};
		buildModeTable(dummyEdid, 0u, 3840u, 2160u, 3840u * 4u, &scTbl,
		               2720000000ULL, false, false, true, kMaxFullBarConsoleApertureBytes,
		               false, /*allowScaledModes=*/true);
		expect(scTbl.allowScaledModes, "buildModeTable stores allowScaledModes=true");

		uint32_t nextId = 0x80001100u;
		for (const auto &pair : scaledPairs) {
			DetailedTimingCandidate c = sc5k;
			c.modeId = nextId++;
			c.horizontalScaled = pair[0];
			c.verticalScaled   = pair[1];
			InstalledMode outSdr {};
			expect(validateDetailedTimingCandidate(c, vcaps, &outSdr),
			       "garnet-scaler=1 accepts scale-resolutions-4k SDR scaled mode within 64 MiB physical aperture");
			expect(outSdr.isScaled() &&
			       outSdr.horizontalScaled == pair[0] && outSdr.verticalScaled == pair[1] &&
			       outSdr.nominalWidth() == pair[0] && outSdr.nominalHeight() == pair[1] &&
			       outSdr.timing.width == 3840u && outSdr.timing.height == 2160u,
			       "scaled InstalledMode preserves horizontalScaled/verticalScaled and physical 3840x2160 timing");
			expect(upsertInstalledMode(scTbl, outSdr), "upsert scaled SDR InstalledMode succeeds");

			ModeInfoSummary mi {};
			expect(modeInfoForId(scTbl, static_cast<int32_t>(outSdr.modeId), &mi, /*allow30=*/true),
			       "modeInfoForId resolves scaled InstalledMode");
			expect_u("scaled modeInfoForId nominalWidth matches horizontalScaled", mi.nominalWidth, pair[0]);
			expect_u("scaled modeInfoForId nominalHeight matches verticalScaled", mi.nominalHeight, pair[1]);
			expect((mi.flags & 0x02000000u) == 0u && (mi.flags & 0x4u) == 0u,
			       "scaled InstalledMode is neither Native nor Default");

			PixelSpec px {};
			expect(pixelSpecForMode(scTbl, static_cast<int32_t>(outSdr.modeId), 1, true, &px, /*allow30=*/true),
			       "pixelSpecForMode resolves scaled InstalledMode");
			expect_u("scaled pixelSpec activeWidth stays physical 3840", px.activeWidth, 3840u);
			expect_u("scaled pixelSpec activeHeight stays physical 2160", px.activeHeight, 2160u);
			const uint32_t effW = (pair[0] > 3840u) ? pair[0] : 3840u;
			const uint32_t wantRow = ((effW * 4u) + 255u) & ~255u;
			expect_u("scaled pixelSpec bytesPerRow covers max(physical, nominal) aligned to 256B",
			         px.bytesPerRow, wantRow);
			expect(static_cast<uint64_t>(px.bytesPerPlane) <= kMaxFullBarConsoleApertureBytes,
			       "scaled pixelSpec plane bytes stay within 64 MiB physical aperture");
			PixelSpec physPx {};
			expect(pixelSpecForMode(scTbl, static_cast<int32_t>(outSdr.modeId), 1, true, &physPx,
			                        /*allow30=*/true, /*physicalConsoleOnly=*/true),
			       "physicalConsoleOnly pixelSpecForMode resolves physical console pitch");
			expect_u("physicalConsoleOnly bytesPerRow stays physical 3840*4", physPx.bytesPerRow, 3840u * 4u);

			// Paired scaled HDR10 variant (dynamicRange=2) also accepted and marked HDR10.
			c.modeId = nextId++;
			c.dynamicRange = 0x0002u;
			InstalledMode outHdr {};
			expect(validateDetailedTimingCandidate(c, vcaps, &outHdr) && outHdr.isHdr10() &&
			       upsertInstalledMode(scTbl, outHdr) &&
			       modeIsHdr10(scTbl, static_cast<int32_t>(outHdr.modeId)) &&
			       !modeIsHdr10(scTbl, static_cast<int32_t>(outSdr.modeId)),
			       "scaled HDR10 variant validated and distinguished from scaled SDR");
		}

		// Reject rotation, non-zero insets, half-scaled axes, out-of-range scaled dimensions, and interlaced.
		DetailedTimingCandidate bad = sc5k;
		bad.scalerFlags = 0x10u; // kIOScaleSwapAxes / rotate
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects rotation flags");
		bad = sc5k; bad.scalerFlags = 0x20u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects invertX rotation flag");
		bad = sc5k; bad.horizontalScaledInset = 16u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects horizontalScaledInset");
		bad = sc5k; bad.verticalScaledInset = 8u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects verticalScaledInset");
		bad = sc5k; bad.verticalScaled = 0u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects half-specified verticalScaled=0");
		bad = sc5k; bad.horizontalScaled = 8192u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects horizontalScaled > 7680");
		bad = sc5k; bad.verticalScaled = 4800u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects verticalScaled > 4320");
		bad = sc5k; bad.signalConfig = 0x4u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im), "scaled mode rejects interlaced timing");
		// 1:1 horizontalScaled==hActive with kIOScaleStretchToFit allowed when scaler enabled, rejected when off or unscaled 0x0.
		DetailedTimingCandidate oneToOne = sc5k;
		oneToOne.horizontalScaled = 3840u; oneToOne.verticalScaled = 2160u; oneToOne.scalerFlags = 0x1u;
		expect(validateDetailedTimingCandidate(oneToOne, vcaps, &im) && !im.isScaled(),
		       "garnet-scaler=1 accepts 1:1 stretch flag as unscaled mode");
		DetailedTimingValidationCaps vcapsOff = vcaps;
		vcapsOff.allowScaledModes = false;
		expect(!validateDetailedTimingCandidate(oneToOne, vcapsOff, &im),
		       "garnet-scaler=0 rejects 1:1 stretch flag");
		bad = sc5k; bad.horizontalScaled = 0u; bad.verticalScaled = 0u; bad.scalerFlags = 0x1u;
		expect(!validateDetailedTimingCandidate(bad, vcaps, &im),
		       "scalerFlags=0x1 rejected when horizontalScaled/verticalScaled are 0");

		// Verify installed table capacity beyond 256 without truncation.
		clearInstalledModes(scTbl);
		for (uint32_t k = 0u; k < 320u; ++k) {
			InstalledMode m {};
			m.modeId = 0x80002000u + k;
			m.timing.width = 3840u; m.timing.height = 2160u;
			expect(upsertInstalledMode(scTbl, m), "upsertInstalledMode accepts >256 scaled+HDR modes");
		}
		expect_u("installedCount reaches 320 without 256 truncation", scTbl.installedCount, 320u);

		// Small-BAR (256 MiB ReBAR OFF, fullBar == false) scaled HiDPI backing guard:
		// Full-BAR stays unchanged; Small-BAR suppresses scaled backing stores with
		// sw * 4 > 16384 or backing dimensions exceeding DisplayPipe copy/aperture bounds.
		expect(!isFullBarDisplayAperture(kSmallBarMaxBytes), "256 MiB BAR0 is Small-BAR");
		expect(isFullBarDisplayAperture(512ull << 20), "512 MiB BAR0 is Full-BAR");
		expect(scaledBackingAllowedForBar(true, 6720u, 3780u, 3840u, 2160u, 3840u, 2160u, kMaxFullBarConsoleApertureBytes),
		       "Full-BAR allows 6720x3780 scaled HiDPI backing unchanged");
		expect(scaledBackingAllowedForBar(false, 4096u, 2160u, 4096u, 2160u, 4096u, 2160u, 64ull << 20),
		       "Small-BAR allows exact 4096*4 == 16384 row boundary when within copy bounds");
		expect(!scaledBackingAllowedForBar(false, 4097u, 2160u, 5120u, 2880u, 5120u, 2880u, 64ull << 20),
		       "Small-BAR rejects 4097*4 == 16388 exceeding DisplayPipe 16384-byte scratch row");

		const ScalerInfoSpec scFull = buildScalerInfoSpec(true, 2560u, 1440u);
		expect_u("Full-BAR ScalerInfoSpec keeps full 7680 horizontal cap", scFull.maxHorizontalPixels, 7680u);
		expect_u("Full-BAR ScalerInfoSpec keeps full 4320 vertical cap", scFull.maxVerticalPixels, 4320u);
		const ScalerInfoSpec scSmall = buildScalerInfoSpec(false, 3840u, 2160u);
		expect_u("Small-BAR ScalerInfoSpec caps horizontal pixels to console/4096", scSmall.maxHorizontalPixels, 3840u);
		expect_u("Small-BAR ScalerInfoSpec caps vertical pixels to console", scSmall.maxVerticalPixels, 2160u);
		const ScalerInfoSpec scSmall5k = buildScalerInfoSpec(false, 5120u, 2880u);
		expect_u("Small-BAR ScalerInfoSpec clamps >4096 console width to 4096", scSmall5k.maxHorizontalPixels, 4096u);
		expect_u("Small-BAR ScalerInfoSpec preserves 2880 vertical cap", scSmall5k.maxVerticalPixels, 2880u);
		const ScalerInfoSpec scSmallZero = buildScalerInfoSpec(false, 0u, 0u);
		expect_u("Small-BAR ScalerInfoSpec defaults 0 console width to 4096", scSmallZero.maxHorizontalPixels, 4096u);
		expect_u("Small-BAR ScalerInfoSpec defaults 0 console height to 4320", scSmallZero.maxVerticalPixels, 4320u);

		// 4K panel (3840x2160, 33.18 MiB boot console) on 256 MiB Small-BAR:
		// 5120x2880 / 6016x3384 / 6720x3780 rejected; 3008x1692 accepted; unscaled 3840x2160 accepted.
		DetailedTimingValidationCaps vcapsSmall4k = vcaps;
		vcapsSmall4k.smallBar = true;
		vcapsSmall4k.maxApertureBytes = ((3840ull * 4ull * 2160ull) + 0xFFFFull) & ~0xFFFFull;
		{
			DetailedTimingCandidate c = sc5k;
			c.horizontalScaled = 5120u; c.verticalScaled = 2880u;
			expect(!validateDetailedTimingCandidate(c, vcapsSmall4k, &im),
			       "Small-BAR 4K rejects 5120x2880 scaled HiDPI (sw*4 > 16384)");
			c.horizontalScaled = 6016u; c.verticalScaled = 3384u;
			expect(!validateDetailedTimingCandidate(c, vcapsSmall4k, &im),
			       "Small-BAR 4K rejects 6016x3384 scaled HiDPI (sw*4 > 16384)");
			c.horizontalScaled = 6720u; c.verticalScaled = 3780u;
			expect(!validateDetailedTimingCandidate(c, vcapsSmall4k, &im),
			       "Small-BAR 4K rejects 6720x3780 scaled HiDPI (sw*4 > 16384)");
			c.horizontalScaled = 3008u; c.verticalScaled = 1692u;
			expect(validateDetailedTimingCandidate(c, vcapsSmall4k, &im),
			       "Small-BAR 4K accepts 3008x1692 within 16384-byte row and 4K console bounds");
			c.horizontalScaled = 0u; c.verticalScaled = 0u;
			expect(validateDetailedTimingCandidate(c, vcapsSmall4k, &im),
			       "Small-BAR 4K keeps native unscaled 3840x2160 mode accepted");
		}

		// 1440p panel (2560x1440, ~14.75 MiB console) on 256 MiB Small-BAR:
		// 3840x2160 (sw*4 <= 16384 but exceeds 2560x1440 copy bounds) rejected; 2048x1152 accepted.
		{
			DetailedTimingValidationCaps vcapsSmall1440 = vcaps;
			vcapsSmall1440.smallBar         = true;
			vcapsSmall1440.consoleWidth     = 2560u;
			vcapsSmall1440.consoleHeight    = 1440u;
			vcapsSmall1440.consoleRowBytes  = 2560u * 4u;
			vcapsSmall1440.maxApertureBytes = kMaxNonConsoleApertureBytes;

			DetailedTimingCandidate c = sc5k;
			c.hActive = 2560u; c.hBlank = 160u; c.hSyncOffset = 48u; c.hSyncWidth = 32u;
			c.vActive = 1440u; c.vBlank = 41u;  c.vSyncOffset = 3u;  c.vSyncWidth = 5u;
			c.pixelClockHz = 241500000ULL;
			c.horizontalScaled = 3840u; c.verticalScaled = 2160u;
			expect(!validateDetailedTimingCandidate(c, vcapsSmall1440, &im),
			       "Small-BAR 1440p rejects 3840x2160 scaled backing exceeding DisplayPipe copy bounds");
			c.horizontalScaled = 2048u; c.verticalScaled = 1152u;
			expect(validateDetailedTimingCandidate(c, vcapsSmall1440, &im),
			       "Small-BAR 1440p accepts 2048x1152 within copy and aperture bounds");
		}
	}

	// Desktop Metal acceleration gate (desktop_metal_accel_allowed):
	// gates 30-bit FB (allow30BitLocked) and kDisplayModeAcceleratorBackedFlag so non-Metal
	// software WindowServer stays on 8-bit depth=0 IO32BitDirectPixels (preventing R<->B swap).
	{
		const DesktopMetalGateIn defaultFullMetal {};
		expect(desktop_metal_accel_allowed(defaultFullMetal),
		       "default Full-Metal boot (all kill switches absent) permits desktop Metal acceleration");

		DesktopMetalGateIn explicitOn {};
		explicitOn.garnetMetalPresent     = true; explicitOn.garnetMetalVal     = 1u;
		explicitOn.garnetAuxPresent       = true; explicitOn.garnetAuxVal       = 1u;
		explicitOn.garnetMetalDispPresent = true; explicitOn.garnetMetalDispVal = 1u;
		explicitOn.garnetMetalWsPresent   = true; explicitOn.garnetMetalWsVal   = 1u;
		explicitOn.garnetStagePresent     = true; explicitOn.garnetStageVal     = kDesktopMetalMinStage;
		explicitOn.garnetNativePresent    = true; explicitOn.garnetNativeVal    = 1u;
		expect(desktop_metal_accel_allowed(explicitOn),
		       "explicitly enabled Metal/aux/disp/ws/stage=17/native permits desktop Metal acceleration");

		DesktopMetalGateIn stageAbove = explicitOn;
		stageAbove.garnetStageVal = kDesktopMetalMinStage + 1u;
		expect(desktop_metal_accel_allowed(stageAbove),
		       "garnet-stage > ComputeDispatch (17) still permits desktop Metal acceleration");

		DesktopMetalGateIn g = explicitOn;
		g.safeMode = true;
		expect(!desktop_metal_accel_allowed(g), "safe mode (-x) disables desktop Metal gate");

		g = explicitOn; g.garnetMetalVal = 0u;
		expect(!desktop_metal_accel_allowed(g), "garnet-metal=0 disables desktop Metal gate");

		g = explicitOn; g.garnetAuxVal = 0u;
		expect(!desktop_metal_accel_allowed(g), "garnet-aux=0 disables desktop Metal gate");

		g = explicitOn; g.garnetMetalDispVal = 0u;
		expect(!desktop_metal_accel_allowed(g), "garnet-metal-disp=0 disables desktop Metal gate");

		g = explicitOn; g.garnetMetalWsVal = 0u;
		expect(!desktop_metal_accel_allowed(g), "garnet-metal-ws=0 disables desktop Metal gate");

		g = explicitOn; g.garnetStageVal = 0u;
		expect(!desktop_metal_accel_allowed(g), "garnet-stage=0 disables desktop Metal gate");

		g = explicitOn; g.garnetStageVal = kDesktopMetalMinStage - 1u;
		expect(!desktop_metal_accel_allowed(g),
		       "garnet-stage=16 (< ComputeDispatch=17) disables desktop Metal gate");

		g = explicitOn; g.garnetNativeVal = 0u;
		expect(!desktop_metal_accel_allowed(g), "garnet-native=0 disables desktop Metal gate");

		g = explicitOn; g.accelUnavailable = true;
		expect(!desktop_metal_accel_allowed(g),
		       "runtime bootseq accelUnavailable=true disables desktop Metal gate");

		// Verify absent boot-args with zero values in unused fields still evaluate true.
		DesktopMetalGateIn absentZeros {};
		absentZeros.garnetMetalVal     = 0u;
		absentZeros.garnetAuxVal       = 0u;
		absentZeros.garnetMetalDispVal = 0u;
		absentZeros.garnetMetalWsVal   = 0u;
		absentZeros.garnetStageVal     = 0u;
		absentZeros.garnetNativeVal    = 0u;
		expect(desktop_metal_accel_allowed(absentZeros),
		       "absent boot-args ignore zero default values and remain enabled");

		// End-to-end FB 30-bit/8-bit and scaled HiDPI coupling when desktopMetal is gated off.
		const bool allow30WhenMetalOff = desktop_metal_accel_allowed(g) && fb30_allowed(true, 10u, 10u);
		expect(!allow30WhenMetalOff, "gated-off desktop Metal forces allow30=false even on 10-bpc sink/link");
		expect_u("gated-off desktop Metal caps color link bpc at 8",
		         gatedColorLinkBpcCap(allow30WhenMetalOff, 10u), 8u);
		expect(std::strcmp(pixelFormatsList(allow30WhenMetalOff), kPixelFmt32) == 0 &&
		       pixelFormatsList(allow30WhenMetalOff)[std::strlen(kPixelFmt32) + 1u] == '\0',
		       "gated-off desktop Metal exposes only IO32BitDirectPixels");

		const bool allowScaledFullMetal =
		    desktop_metal_accel_allowed(defaultFullMetal) && scaler_enabled(false, 1u);
		const bool allowScaledMetalOffDefault =
		    desktop_metal_accel_allowed(g) && scaler_enabled(false, 1u);
		const bool allowScaledMetalOffExplicit =
		    desktop_metal_accel_allowed(g) && scaler_enabled(true, 1u);
		const bool allowScaledKillSwitch =
		    desktop_metal_accel_allowed(defaultFullMetal) && scaler_enabled(true, 0u);
		expect(allowScaledFullMetal,
		       "default Full-Metal boot with absent garnet-scaler permits scaled HiDPI");
		expect(!allowScaledMetalOffDefault && !allowScaledMetalOffExplicit,
		       "gated-off desktop Metal disables scaled HiDPI even with default-on or garnet-scaler=1");
		expect(!allowScaledKillSwitch,
		       "garnet-scaler=0 disables scaled HiDPI on Full-Metal boot");

		ModeTable metalOffTbl {};
		uint8_t dummyEdid2[128] {};
		buildModeTable(dummyEdid2, 0u, 3840u, 2160u, 3840u * 4u, &metalOffTbl,
		               2720000000ULL, false, false, true, kMaxFullBarConsoleApertureBytes,
		               false, allowScaledMetalOffDefault);
		expect(!metalOffTbl.allowScaledModes,
		       "buildModeTable keeps allowScaledModes=false when desktop Metal is gated off");
	}

	// 8. Framebuffer audio rate-cache replay across modeset, HPD recovery, and gate re-enable.
	{
		rdna4audio::EdidAudioCaps caps {};
		caps.valid = true;
		caps.audioSupported = true;
		caps.maxChannels = 8u;
		caps.lpcmRateMask = rdna4audio::kRateBit44k1 | rdna4audio::kRateBit48k |
		                    rdna4audio::kRateBit96k | rdna4audio::kRateBit192k;

		rdna4audio::AudioRateCache cache {};
		expect(!rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 0u),
		       "empty FB audio rate cache does not replay on modeset");

		// Cache successful set-rate request with wildcard endpoint.
		expect(rdna4audio::recordAudioRateRequest(cache, 96000u, 2u, 0xFFFFFFFFu),
		       "FB audio rate cache records valid 96 kHz stereo request");
		uint32_t replayEp = 99u;
		expect(rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 1u, &replayEp) &&
		           replayEp == 1u,
		       "FB replays cached rate after modeset on active endpoint 1");

		// HPD unplug / audio gate off suppress replay; HPD reconnect / gate re-enable replay it.
		expect(!rdna4audio::shouldReplayAudioRate(cache, true, false, caps, 1u),
		       "FB suppresses audio rate replay while HPD disconnected");
		expect(!rdna4audio::shouldReplayAudioRate(cache, false, true, caps, 1u),
		       "FB suppresses audio rate replay while audio gate disabled");
		expect(rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 3u, &replayEp) &&
		           replayEp == 3u,
		       "FB replays cached wildcard rate after HPD reconnect on new endpoint 3");

		// Explicit endpoint stays bound to its endpoint across reconnect.
		expect(rdna4audio::recordAudioRateRequest(cache, 192000u, 8u, 2u),
		       "FB audio rate cache records pinned 192 kHz 8ch endpoint 2");
		expect(rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 2u, &replayEp) &&
		           replayEp == 2u,
		       "FB replays pinned endpoint 2 when active endpoint matches");
		expect(!rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 0u),
		       "FB does not replay pinned endpoint 2 onto unrelated endpoint 0");
	}

	// 9. depth_supported_on_link invariant: 10-bit ARGB2101010 plane is supported on >=8-bpc links
	//    (DCN FMT spatially dithers to 8-bpc wire), rejected on <8-bpc; HDR10 still requires >=10 bpc.
	{
		expect(rdna4fbprimary::depth_supported_on_link(0, 6u), "depth 0 valid on 6-bpc link");
		expect(rdna4fbprimary::depth_supported_on_link(0, 8u), "depth 0 valid on 8-bpc link");
		expect(rdna4fbprimary::depth_supported_on_link(0, 10u), "depth 0 valid on 10-bpc link");
		expect(rdna4fbprimary::depth_supported_on_link(0, 12u), "depth 0 valid on 12-bpc link");
		expect(!rdna4fbprimary::depth_supported_on_link(1, 6u), "depth 1 rejected on 6-bpc link");
		expect(rdna4fbprimary::depth_supported_on_link(1, 8u), "depth 1 accepted on 8-bpc link via FMT spatial dithering");
		expect(rdna4fbprimary::depth_supported_on_link(1, 10u), "depth 1 accepted on 10-bpc link");
		expect(rdna4fbprimary::depth_supported_on_link(1, 12u), "depth 1 accepted on 12-bpc link");
		expect(!rdna4fbprimary::depth_supported_on_link(-1, 10u), "negative depth rejected");
		expect(!rdna4fbprimary::depth_supported_on_link(2, 10u), "out-of-range depth rejected");
		rdna4edidmodes::CtaColorCaps ctaHdr { true, 0x05u, 0x01u, 0x60u, 0x60u, 0x04u };
		expect(!rdna4fbprimary::hdr10_preconditions_met(true, ctaHdr, 8u, 1, true),
		       "HDR10 signaling still strictly requires >=10-bpc wire link");
		expect(rdna4fbprimary::hdr10_preconditions_met(true, ctaHdr, 10u, 1, true),
		       "HDR10 signaling admitted on 10-bpc wire link");
	}

	// 10. DisplayID 2.0 Type X high-refresh mode catalog + UHBR TimingRange bandwidth reporting.
	{
		// Build a 2-block EDID with 4K@60 base DTD + DisplayID 2.0 Type X (0x2A) 4K@240Hz RB2.
		uint8_t edid[256] {};
		edid[0] = 0x00; edid[1] = 0xFF; edid[2] = 0xFF; edid[3] = 0xFF;
		edid[4] = 0xFF; edid[5] = 0xFF; edid[6] = 0xFF; edid[7] = 0x00;
		edid[18] = 1; edid[19] = 4; edid[20] = 0xA5; // digital 10bpc DP
		edid[126] = 1;
		// Base DTD 0: 3840x2160@60 CVT-RB2 (533.25 MHz)
		uint8_t *d = edid + 54;
		d[0] = static_cast<uint8_t>(53325u & 0xFFu); d[1] = static_cast<uint8_t>(53325u >> 8);
		d[2] = static_cast<uint8_t>(3840u & 0xFFu); d[3] = static_cast<uint8_t>(160u & 0xFFu);
		d[4] = static_cast<uint8_t>(((3840u >> 8) << 4) | (160u >> 8));
		d[5] = static_cast<uint8_t>(2160u & 0xFFu); d[6] = static_cast<uint8_t>(62u & 0xFFu);
		d[7] = static_cast<uint8_t>(((2160u >> 8) << 4) | (62u >> 8));
		d[8] = 48u; d[9] = 32u; d[10] = static_cast<uint8_t>((3u << 4) | 5u);
		d[11] = 0u; d[17] = 0x1Au;
		uint32_t s0 = 0u; for (size_t i = 0u; i < 127u; ++i) s0 += edid[i];
		edid[127] = static_cast<uint8_t>((256u - (s0 & 0xFFu)) & 0xFFu);

		uint8_t *did = edid + 128;
		did[0] = 0x70; did[1] = 0x20; did[2] = 9u; did[3] = 0x03; did[4] = 0x00;
		did[5] = 0x2A; did[6] = 0x00; did[7] = 6u; // Type X rev=0 (6B)
		did[8] = 0x01; // RB2
		did[9] = static_cast<uint8_t>((3840u - 1u) & 0xFFu); did[10] = static_cast<uint8_t>((3840u - 1u) >> 8);
		did[11] = static_cast<uint8_t>((2160u - 1u) & 0xFFu); did[12] = static_cast<uint8_t>((2160u - 1u) >> 8);
		did[13] = 240u - 1u;
		uint32_t ds = 0u; for (size_t i = 1u; i < 14u; ++i) ds += did[i];
		did[14] = static_cast<uint8_t>((256u - (ds & 0xFFu)) & 0xFFu);
		uint32_t s1 = 0u; for (size_t i = 0u; i < 127u; ++i) s1 += did[i];
		did[127] = static_cast<uint8_t>((256u - (s1 & 0xFFu)) & 0xFFu);

		// UHBR20 4-lane payload is ~77.37 Gbps (~2.58 GHz @ 10bpc uncompressed); TimingRange admits 4K@240Hz!
		const uint64_t uhbr20PayloadBps = rdna4aux::payloadKbps128b132b(rdna4aux::kDpLinkRateUhbr20, 4u) * 1000ULL;
		expect(uhbr20PayloadBps > 70000000000ULL && uhbr20PayloadBps < 80000000000ULL,
		       "UHBR20 4-lane effective 128b/132b payload is ~77.37 Gbps");

		rdna4edidmodes::ModeList ml {};
		(void)rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 15360u, ml,
		                            2500000000ULL, /*sameSizeOnly=*/true, /*synthesizeRefreshSteps=*/true);
		bool has240 = false;
		for (size_t i = 0u; i < ml.count; ++i) {
			if ((ml.modes[i].timing.refreshMilliHz() + 500u) / 1000u == 240u) has240 = true;
		}
		expect(has240, "DisplayID 2.0 Type X 4K@240Hz admitted into primary FB mode catalog under UHBR20 clock cap");

		rdna4edidmodes::CtaColorCaps ctaHdr { true, 0x05u, 0x01u, 0x60u, 0x60u, 0x04u };
		const TimingRangeCaps trUhbr20 = buildTimingRangeCaps(10u, 10u, ctaHdr, 2500000000ULL, uhbr20PayloadBps);
		expect(trUhbr20.maxPixelClockHz == 2500000000ULL &&
		       trUhbr20.supportedBitsPerColorComponent == (0x0002u | 0x0004u) &&
		       trUhbr20.supportedDynamicRangeModes == (0x0001u | 0x0002u),
		       "UHBR20 TimingRange exposes 2.5 GHz pixel clock and 10bpc HDR10");
	}

	// 11. Parameterized DSC maxBandwidth scaling across HBR2/HBR3/UHBR + 8/10/12 bpc.
	{
		struct LinkProfile {
			uint64_t rawBwBps;
			uint64_t dscMaxPclkHz;
		};
		const LinkProfile profiles[] = {
			{ rdna4aux::payloadKbps8b10b(0x14u, 4u) * 1000ULL, 1720000000ULL }, // HBR2 4L
			{ rdna4aux::payloadKbps8b10b(0x1eu, 4u) * 1000ULL, 2720000000ULL }, // HBR3 4L
			{ rdna4aux::payloadKbps128b132b(rdna4aux::kDpLinkRateUhbr10, 4u) * 1000ULL, 2720000000ULL },
			{ rdna4aux::payloadKbps128b132b(rdna4aux::kDpLinkRateUhbr13_5, 4u) * 1000ULL, 2720000000ULL },
			{ rdna4aux::payloadKbps128b132b(rdna4aux::kDpLinkRateUhbr20, 4u) * 1000ULL, 2000000000ULL }, // raw > pclk*24
		};
		const uint8_t bpcs[] = { 8u, 10u, 12u };
		for (const auto &lp : profiles) {
			for (uint8_t sinkBpc : bpcs) {
				for (uint8_t capBpc : bpcs) {
					expect(effectiveMaxBandwidthBps(lp.rawBwBps, lp.dscMaxPclkHz, false, sinkBpc, capBpc) == lp.rawBwBps,
					       "non-DSC keeps raw link bandwidth untouched");
					const uint8_t effBpc = (sinkBpc < capBpc) ? sinkBpc : capBpc;
					const uint64_t scaled = effectiveMaxBandwidthBps(lp.rawBwBps, lp.dscMaxPclkHz, true, sinkBpc, capBpc);
					const uint64_t wantMin = lp.dscMaxPclkHz * static_cast<uint64_t>(effBpc) * 3ULL;
					expect(scaled >= lp.rawBwBps && scaled >= wantMin,
					       "DSC effectiveMaxBandwidthBps covers max(rawBw, maxPclk * effBpc * 3)");
					expect(scaled == ((wantMin > lp.rawBwBps) ? wantMin : lp.rawBwBps),
					       "DSC effectiveMaxBandwidthBps equals exact bounded ceiling");
				}
			}
		}
		// HBR3 + DSC + 10 bpc admits high-refresh 4K timings (100/120/144/160/240Hz) when dscBpp == 0.
		const uint64_t hbr3Raw = rdna4aux::payloadKbps8b10b(0x1eu, 4u) * 1000ULL;
		const uint64_t hbr3Dsc10 = effectiveMaxBandwidthBps(hbr3Raw, 2720000000ULL, true, 10u, 10u);
		expect(hbr3Dsc10 >= 1398400000ULL * 30ULL && hbr3Dsc10 >= 2200000000ULL * 30ULL,
		       "HBR3+DSC 10-bpc maxBandwidth covers 4K@160Hz and 4K@240Hz at 30 bpp");
	}

	// 12. Upscaled HiDPI rowBytes across 5K base timing (7680x4320 HiDPI on 5120x2880 physical):
	//     CoreDisplay gets nominal-width rowBytes while physicalConsoleOnly keeps aperture <= 64 MiB.
	{
		ModeTable tbl5k {};
		uint8_t dummyEdid[128] {};
		buildModeTable(dummyEdid, 0u, 5120u, 2880u, 5120u * 4u, &tbl5k,
		               2720000000ULL, false, false, true, kMaxFullBarConsoleApertureBytes,
		               false, /*allowScaledModes=*/true);
		DetailedTimingValidationCaps vcaps {};
		vcaps.maxPixelClockHz        = 2720000000ULL;
		vcaps.maxApertureBytes       = kMaxFullBarConsoleApertureBytes;
		vcaps.consoleWidth           = 5120u;
		vcaps.consoleHeight          = 2880u;
		vcaps.consoleRowBytes        = 5120u * 4u;
		vcaps.supportedPixelEncoding = 0x0001u;
		vcaps.supportedBpc           = 0x0006u;
		vcaps.supportedColorimetry   = kRangeColorimetrySdrBase;
		vcaps.supportedDynamicRange  = 0x0001u;
		vcaps.allow30Bit             = true;
		vcaps.dscSupported           = true;
		vcaps.allowScaledModes       = true;

		DetailedTimingCandidate c8kOn5k {};
		c8kOn5k.modeId                = 0x80001200u;
		c8kOn5k.horizontalScaled      = 7680u;
		c8kOn5k.verticalScaled        = 4320u;
		c8kOn5k.pixelClockHz          = 940000000ULL;
		c8kOn5k.hActive               = 5120u; c8kOn5k.hBlank = 160u; c8kOn5k.hSyncOffset = 48u; c8kOn5k.hSyncWidth = 32u;
		c8kOn5k.vActive               = 2880u; c8kOn5k.vBlank = 82u;  c8kOn5k.vSyncOffset = 3u;  c8kOn5k.vSyncWidth = 5u;
		c8kOn5k.hSyncConfig           = 1u;    c8kOn5k.vSyncConfig = 1u;
		c8kOn5k.numLinks              = 2u;
		c8kOn5k.pixelEncoding         = 0x0001u;
		c8kOn5k.bitsPerColorComponent = 0x0004u;
		c8kOn5k.colorimetry           = 0x0001u;
		c8kOn5k.dynamicRange          = 0x0001u;
		InstalledMode im {};
		expect(validateDetailedTimingCandidate(c8kOn5k, vcaps, &im) && upsertInstalledMode(tbl5k, im),
		       "7680x4320 HiDPI on 5120x2880 physical timing validates and installs");
		PixelSpec cdPx {}, physPx {};
		expect(pixelSpecForMode(tbl5k, static_cast<int32_t>(im.modeId), 1, true, &cdPx, true, false),
		       "CoreDisplay pixelSpecForMode resolves 7680x4320 on 5K");
		expect_u("CoreDisplay rowBytes >= 7680*4 (30720)", cdPx.bytesPerRow, 7680u * 4u);
		expect(pixelSpecForMode(tbl5k, static_cast<int32_t>(im.modeId), 1, true, &physPx, true, true),
		       "physicalConsoleOnly pixelSpecForMode resolves 5K physical surface");
		expect_u("physicalConsoleOnly rowBytes stays 5120*4", physPx.bytesPerRow, 5120u * 4u);
		expect(static_cast<uint64_t>(physPx.bytesPerPlane) <= kMaxFullBarConsoleApertureBytes,
		       "5K physical plane fits 64 MiB console aperture even when scaled to 7680x4320");
	}

	// 13. HDMI 2.1 FRL sameSizeOnly & CVT-RB2 refresh synthesis policy (all 8 boolean combinations).
	{
		for (int f = 0; f <= 1; ++f) {
			for (int dp = 0; dp <= 1; ++dp) {
				for (int hdmi = 0; hdmi <= 1; ++hdmi) {
					const bool got = mode_table_same_size_only(f != 0, dp != 0, hdmi != 0);
					const bool want = (f != 0) || (dp == 0 && hdmi == 0);
					expect(got == want, "mode_table_same_size_only unlocks DP and HDMI unless forced");
				}
			}
		}
		for (int s = 0; s <= 1; ++s) {
			for (int dp = 0; dp <= 1; ++dp) {
				for (int hdmi = 0; hdmi <= 1; ++hdmi) {
					const bool got = mode_table_synth_enabled(s != 0, dp != 0, hdmi != 0);
					const bool want = (s != 0) && (dp != 0 || hdmi != 0);
					expect(got == want, "mode_table_synth_enabled unlocks CVT-RB2 refresh synthesis on both DP and HDMI");
				}
			}
		}
	}

	// 14. AccelLatchState: boot-timeout fAccelUnavailable recovers cleanly on late GarnetAccel bind,
	//     while runtime GPU hang or DisplayPipe auto-disarm remains permanently latched.
	{
		AccelLatchState st {};
		expect(!sync_accel_latch(&st, false, false, false) && !st.unavailable && !st.runtimeDegraded,
		       "healthy boot starts with accel available");
		expect(sync_accel_latch(&st, true, false, false) && st.unavailable && !st.runtimeDegraded,
		       "boot HoldTimeout/AccelTimeout sets unavailable without runtimeDegraded");
		expect(!sync_accel_latch(&st, true, false, false) && st.unavailable,
		       "repeated bootUnavailable poll is idempotent");
		expect(sync_accel_latch(&st, false, false, false) && !st.unavailable && !st.runtimeDegraded,
		       "late GarnetAccel bind clears fAccelUnavailable cleanly");

		// Runtime GPU hang stays latched even after bootUnavailable clears.
		AccelLatchState hung {};
		expect(sync_accel_latch(&hung, true, false, false) && hung.unavailable,
		       "boot timeout followed by runtime hang transitions cleanly");
		expect(!sync_accel_latch(&hung, true, true, false) && hung.unavailable && hung.runtimeDegraded,
		       "runtime GPU hang sets runtimeDegraded even when already unavailable from boot timeout");
		expect(!sync_accel_latch(&hung, false, false, false) && hung.unavailable && hung.runtimeDegraded,
		       "runtime GPU hang never clears on late accel bind");

		// Bounded WindowServer respawn soft-disarm (wsRearmPending=true, armed=false) must NOT
		// latch runtimeDegraded or drop scaled/30-bit modes before the respawned WindowServer re-arms.
		AccelLatchState softDisarm {};
		auto computeRuntimeDispDisarm = [](bool runtimeHung, bool adopted, bool armed, bool wsRearmPending) {
			return !runtimeHung && adopted && !armed && !wsRearmPending;
		};
		expect(!sync_accel_latch(&softDisarm, false, false,
		                         computeRuntimeDispDisarm(false, true, false, true)) &&
		           !softDisarm.unavailable && !softDisarm.runtimeDegraded,
		       "ws_rearm_pending soft-disarm does not latch fAccelRuntimeDegraded");
		// Once re-arm budget exhausts (wsRearmPending=false, armed=false), permanent disarm latches.
		expect(sync_accel_latch(&softDisarm, false, false,
		                        computeRuntimeDispDisarm(false, true, false, false)) &&
		           softDisarm.unavailable && softDisarm.runtimeDegraded,
		       "exhausted ws_rearm_pending latches permanent DisplayPipe disarm");

		// Runtime DisplayPipe auto-disarm stays permanently latched too.
		AccelLatchState disarm {};
		expect(sync_accel_latch(&disarm, false, false, true) && disarm.unavailable && disarm.runtimeDegraded,
		       "DisplayPipe auto-disarm latches runtimeDegraded");
		expect(!sync_accel_latch(&disarm, false, false, false) && disarm.unavailable && disarm.runtimeDegraded,
		       "DisplayPipe auto-disarm never clears");
	}

	// 15. Unlit-GOP discovery & fail-closed primary cold-bringup policy (exhaustive parameter sweep).
	{
		for (int lit = 0; lit <= 1; ++lit) {
			for (uint32_t mask = 0u; mask < 16u; ++mask) {
				const bool got = dcn_discovery_has_display_candidate(lit != 0, mask);
				const bool want = (lit != 0) || (mask != 0u);
				expect(got == want, "dcn_discovery_has_display_candidate == anyLitOtg || hpdSenseMask != 0");
			}
		}

		expect(decide_primary_bringup_action(true, false) == PrimaryBringupAction::KeepLive,
		       "lit GOP OTG stays KeepLive even without HPD mask");
		expect(decide_primary_bringup_action(true, true) == PrimaryBringupAction::KeepLive,
		       "lit GOP OTG + HPD stays KeepLive");
		expect(decide_primary_bringup_action(false, true) == PrimaryBringupAction::ColdBringup,
		       "unlit GOP + HPD sense triggers ColdBringup");
		expect(decide_primary_bringup_action(false, false) == PrimaryBringupAction::HeadlessDisconnected,
		       "unlit GOP + zero HPD sense stays HeadlessDisconnected");

		expect(primary_connected_after_bringup(true, false), "live output keeps fDisplayConnected=true");
		expect(primary_connected_after_bringup(false, true), "successful cold-bringup sets fDisplayConnected=true");
		expect(!primary_connected_after_bringup(false, false), "failed cold-bringup fails closed to fDisplayConnected=false");
	}

	// 16. Shutdown/sleep DPMS hardware fencing (exhaustive 16-state truth table).
	{
		for (int stopping = 0; stopping <= 1; ++stopping) {
			for (int sleeping = 0; sleeping <= 1; ++sleeping) {
				for (int blocked = 0; blocked <= 1; ++blocked) {
					for (int mmio = 0; mmio <= 1; ++mmio) {
						const bool got = dpms_hw_allowed(stopping != 0, sleeping != 0, blocked != 0, mmio != 0);
						const bool want = (stopping == 0) && (sleeping == 0) && (blocked == 0) && (mmio != 0);
						expect(got == want, "dpms_hw_allowed permits HW DPMS only when running, awake, unblocked, and MMIO-accessible");
					}
				}
			}
		}
	}

	// 17. OS-level VRR range advertisement, 4-way rotation (0/90/180/270), and scanout admission.
	{
		// Boot-arg policy: default-ON with explicit =0 kill-switch.
		expect(rotate_boot_arg_enabled(false, 0u), "garnet-rotate absent defaults ON");
		expect(rotate_boot_arg_enabled(true, 1u), "garnet-rotate=1 enabled");
		expect(!rotate_boot_arg_enabled(true, 0u), "garnet-rotate=0 disables rotation");

		// Valid vs invalid 4-way rotation flag masks.
		expect(rotate_flags_valid(kRotate0) && !rotate_swaps_axes(kRotate0) && rotate_degrees(kRotate0) == 0u,
		       "0-degree rotation flags valid and unswapped");
		expect(rotate_flags_valid(kRotate90) && rotate_swaps_axes(kRotate90) && rotate_degrees(kRotate90) == 90u,
		       "90-degree rotation flags valid and swap axes");
		expect(rotate_flags_valid(kRotate180) && !rotate_swaps_axes(kRotate180) && rotate_degrees(kRotate180) == 180u,
		       "180-degree rotation flags valid and unswapped");
		expect(rotate_flags_valid(kRotate270) && rotate_swaps_axes(kRotate270) && rotate_degrees(kRotate270) == 270u,
		       "270-degree rotation flags valid and swap axes");
		const uint32_t badRots[] = { 0x10u, 0x20u, 0x40u, 0x70u, 0x80u, 0xf0u, 0x01u, 0x100u };
		for (uint32_t bad : badRots) {
			expect(!rotate_flags_valid(bad), "malformed rotation flag mask rejected");
		}

		// TimingRangeV2 VRR bit (0x10) gated strictly on vrrSupported.
		rdna4edidmodes::CtaColorCaps cta {};
		const TimingRangeCaps trCaps = buildTimingRangeCaps(10u, 10u, cta, 1188000000ull, 0ull, false);
		rdna4edidmodes::Limits lim {};
		lim.valid = true; lim.minRefreshMilliHz = 48000u; lim.maxRefreshMilliHz = 144000u;
		lim.maxPixelClockHz = 1188000000ull;
		const TimingRangeV2Spec trNoVrr = buildTimingRangeV2Spec(trCaps, lim, false, 10u, 10u, 0u, false, false);
		const TimingRangeV2Spec trVrr   = buildTimingRangeV2Spec(trCaps, lim, false, 10u, 10u, 0u, false, true);
		expect((trNoVrr.supportedSyncFlags & kRangeSupportsVariableRefreshRate) == 0u &&
		       (trNoVrr.supportedSyncFlags & kRangeSupportsSeparateSyncs) != 0u,
		       "TimingRangeV2 omits VRR sync flag when display lacks VRR");
		expect((trVrr.supportedSyncFlags & kRangeSupportsVariableRefreshRate) != 0u &&
		       (trVrr.supportedSyncFlags & kRangeSupportsSeparateSyncs) != 0u,
		       "TimingRangeV2 advertises kRangeSupportsVariableRefreshRate when VRR is supported");

		// ScalerInfoSpec: allowRotate advertises kScalerFeatureRotate and symmetric 7680 portrait ceiling.
		const ScalerInfoSpec scNoRot = buildScalerInfoSpec(true, 3840u, 2160u, false);
		const ScalerInfoSpec scRot   = buildScalerInfoSpec(true, 3840u, 2160u, true);
		expect((scNoRot.scalerFeatures & kScalerFeatureRotate) == 0u && scNoRot.maxVerticalPixels == 4320u,
		       "ScalerInfoSpec keeps rotation off when allowRotate=false");
		expect((scRot.scalerFeatures & kScalerFeatureRotate) != 0u &&
		       scRot.maxHorizontalPixels == kScalerMaxRotatedDimension &&
		       scRot.maxVerticalPixels == kScalerMaxRotatedDimension,
		       "ScalerInfoSpec advertises kScalerFeatureRotate with symmetric 7680 portrait bounds");

		// IOFBProbeOptions (kIOFBSetTransform = 0x400): enabled iff scaler is published with kScalerFeatureRotate.
		expect(kProbeOptionSetTransform == 0x00000400u,
		       "kProbeOptionSetTransform matches IOGraphics kIOFBSetTransform bit 10 (0x400)");
		expect(probe_options_for_scaler(true, scRot.scalerFeatures) == kProbeOptionSetTransform,
		       "probe_options_for_scaler advertises kIOFBSetTransform when publishScaler=true and allowRotate=true");
		expect(probe_options_for_scaler(true, scNoRot.scalerFeatures) == 0u,
		       "probe_options_for_scaler returns 0 when allowRotate=false");
		expect(probe_options_for_scaler(false, scRot.scalerFeatures) == 0u &&
		       probe_options_for_scaler(false, scNoRot.scalerFeatures) == 0u,
		       "probe_options_for_scaler fails closed to 0 when publishScaler=false");

		// DetailedTimingCandidate 4-way rotation across diverse arbitrary resolutions (zero hardcoding).
		struct ResCase { uint32_t w; uint32_t h; uint32_t hz; };
		const ResCase cases[] = {
			{ 1920u, 1080u, 60u },
			{ 3440u, 1440u, 100u },
			{ 3840u, 2160u, 120u },
			{ 5120u, 2880u, 60u },
			{ 7680u, 4320u, 60u },
		};
		const uint32_t validRots[] = { kRotate0, kRotate90, kRotate180, kRotate270 };
		for (const auto &rc : cases) {
			const auto dt = rdna4edidmodes::makeCvtRb2Timing(rc.w, rc.h, rc.hz);
			DetailedTimingValidationCaps vcaps {};
			vcaps.maxPixelClockHz = dt.pixelClockHz + 50000000ull;
			vcaps.maxApertureBytes = 256ull * 1024ull * 1024ull;
			vcaps.consoleWidth = rc.w;
			vcaps.consoleHeight = rc.h;
			vcaps.consoleRowBytes = rc.w * 4u;
			vcaps.limits.valid = true;
			vcaps.limits.minRefreshMilliHz = 48000u;
			vcaps.limits.maxRefreshMilliHz = 240000u;
			vcaps.limits.maxPixelClockHz = dt.pixelClockHz + 50000000ull;
			vcaps.supportedPixelEncoding = trCaps.supportedPixelEncoding;
			vcaps.supportedBpc = trCaps.supportedBitsPerColorComponent;
			vcaps.supportedColorimetry = trCaps.supportedColorimetryModes;
			vcaps.supportedDynamicRange = trCaps.supportedDynamicRangeModes;
			vcaps.allow30Bit = true;
			vcaps.allowScaledModes = true;
			vcaps.allowRotate = true;
			vcaps.allowVrr = true;

			for (uint32_t rot : validRots) {
				DetailedTimingCandidate cand {};
				cand.modeId = 0x80000100u + rot;
				cand.scalerFlags = rot;
				cand.horizontalScaled = rotate_swaps_axes(rot) ? rc.h : rc.w;
				cand.verticalScaled = rotate_swaps_axes(rot) ? rc.w : rc.h;
				cand.pixelClockHz = dt.pixelClockHz;
				cand.hActive = dt.width;
				cand.hBlank = dt.hBlank;
				cand.hSyncOffset = dt.hSyncOffset;
				cand.hSyncWidth = dt.hSyncWidth;
				cand.vActive = dt.height;
				cand.vBlank = dt.vBlank;
				cand.vSyncOffset = dt.vSyncOffset;
				cand.vSyncWidth = dt.vSyncWidth;
				cand.numLinks = 1u;
				cand.verticalBlankingExtension = 1200u;

				InstalledMode im {};
				expect(validateDetailedTimingCandidate(cand, vcaps, &im),
				       "4-way rotated + VRR timing validates across arbitrary resolutions");
				expect(im.rotateFlags() == rot && im.isRotated() == (rot != kRotate0) &&
				       im.isSwappedAxes() == rotate_swaps_axes(rot) && im.isVrr(),
				       "InstalledMode preserves rotation flags and VRR flag");
				expect(im.nominalWidth() == (rotate_swaps_axes(rot) ? rc.h : rc.w) &&
				       im.nominalHeight() == (rotate_swaps_axes(rot) ? rc.w : rc.h),
				       "InstalledMode reports swapped nominal dimensions for 90/270 portrait modes");

				// Reject rotated mode when allowRotate=false.
				if (rot != kRotate0) {
					DetailedTimingValidationCaps noRotCaps = vcaps;
					noRotCaps.allowRotate = false;
					expect(!validateDetailedTimingCandidate(cand, noRotCaps, &im),
					       "rotated candidate rejected when allowRotate=false");
				}
				// Reject VRR verticalBlankingExtension when allowVrr=false or exceeding 15-bit OTG ceiling.
				DetailedTimingValidationCaps noVrrCaps = vcaps;
				noVrrCaps.allowVrr = false;
				expect(!validateDetailedTimingCandidate(cand, noVrrCaps, &im),
				       "verticalBlankingExtension rejected when allowVrr=false");
				DetailedTimingCandidate badExt = cand;
				badExt.verticalBlankingExtension = 40000u;
				expect(!validateDetailedTimingCandidate(badExt, vcaps, &im),
				       "verticalBlankingExtension exceeding 32768 OTG_V_TOTAL_MAX rejected");
			}
		}

		// Scanout admission under rotation: linear vs tiled, compositor-rotated vs transposed.
		expect(evalRotationScanoutAdmission(kRotate0, 0u, true, 3840u, 2160u, 3840u, 2160u, false) ==
		       RotationScanoutMode::CompositorTransform,
		       "0-degree matching geometry uses CompositorTransform (0 deg HW scanout)");
		expect(evalRotationScanoutAdmission(kRotate90, 0u, true, 3840u, 2160u, 3840u, 2160u, false) ==
		       RotationScanoutMode::CompositorTransform,
		       "90-degree WindowServer-rotated physical 3840x2160 linear IOSurface admitted cleanly");
		expect(evalRotationScanoutAdmission(kRotate270, 3u, true, 3840u, 2160u, 3840u, 2160u, true) ==
		       RotationScanoutMode::CompositorTransform,
		       "270-degree WindowServer-rotated physical 3840x2160 tiled IOSurface admitted cleanly");
		expect(evalRotationScanoutAdmission(kRotate90, 0u, true, 2160u, 3840u, 3840u, 2160u, false) ==
		       RotationScanoutMode::FallbackCompositor,
		       "linear 90-degree transposed surface fails closed to FallbackCompositor (DCN HUBP forbids linear vertical rotation)");
		expect(evalRotationScanoutAdmission(kRotate90, 3u, true, 2160u, 3840u, 3840u, 2160u, false) ==
		       RotationScanoutMode::FallbackCompositor,
		       "unsolved DML tiled 90-degree transposed surface fails closed to FallbackCompositor");
		expect(evalRotationScanoutAdmission(kRotate90, 3u, true, 2160u, 3840u, 3840u, 2160u, true) ==
		       RotationScanoutMode::HwRotation,
		       "DML-solved tiled 90-degree transposed surface admits HwRotation");
		expect(evalRotationScanoutAdmission(kRotate90, 3u, false, 2160u, 3840u, 3840u, 2160u, true) ==
		       RotationScanoutMode::FallbackCompositor,
		       "unsupported pixel format fails closed to FallbackCompositor");
		expect(evalRotationScanoutAdmission(0x70u, 0u, true, 3840u, 2160u, 3840u, 2160u, false) ==
		       RotationScanoutMode::InvalidFlags,
		       "invalid rotation flags rejected by scanout admission");
		expect(evalRotationScanoutAdmission(kRotate0, 0u, true, 1920u, 1080u, 3840u, 2160u, false) ==
		       RotationScanoutMode::GeometryMismatch,
		       "mismatched surface dimensions return GeometryMismatch");

		// Modeset DML resize trigger must cover refresh-rate/pixel-clock changes at identical geometry.
		expect(need_modeset_dml_resize(false, true, false, false, 1140000000ull, 268500000ull),
		       "same-geometry 60Hz->240Hz DP pixel clock increase triggers DML resize");
		expect(need_modeset_dml_resize(false, true, false, false, 268500000ull, 1140000000ull),
		       "same-geometry 240Hz->60Hz DP pixel clock decrease triggers DML resize");
		expect(need_modeset_dml_resize(true, false, false, false, 148500000ull, 148500000ull),
		       "geometry change triggers DML resize");
		expect(need_modeset_dml_resize(false, true, true, false, 148500000ull, 148500000ull),
		       "DP ODM entry triggers DML resize");
		expect(need_modeset_dml_resize(false, false, true, false, 2227200000ull, 2227200000ull),
		       "HDMI 2:1 ODM Dual-DSC entry triggers DML resize at unchanged geometry/clock");
		expect(need_modeset_dml_resize(false, false, false, true, 2227200000ull, 2227200000ull),
		       "HDMI 2:1 ODM Dual-DSC exit triggers DML resize at unchanged geometry/clock");
		expect(!need_modeset_dml_resize(false, true, false, false, 268500000ull, 268500000ull),
		       "identical geometry/clock non-ODM skips resize path");
		expect(!need_modeset_dml_resize(false, true, false, false, 268500000ull, 0ull),
		       "unknown prior pixel clock does not spuriously trigger resize");
		expect(need_modeset_dml_resize(false, true, false, false, 1140000000ull, 1140000000ull, /*forceDmlResize=*/true),
		       "post-D3cold cold-bringup restore forces DML resize even at matching pixel clock");
		expect(need_modeset_dml_resize(false, true, false, false, 533250000ull, 0ull, /*forceDmlResize=*/true),
		       "post-D3cold cold-bringup restore forces DML resize even when prior pixel clock is unknown");
		// Simulate post-D3cold sequence: cold-bringup commits activeModeId (60Hz) before restoring
		// savedInstalled (e.g. high-refresh installed mode), so curPixClkHz reflects 60Hz and triggers DML.
		{
			ModeTable wakeDmlTbl {};
			buildModeTable(nullptr, 0u, 3840u, 2160u, 3840u * 4u, &wakeDmlTbl,
			               1600000000ULL, false, false, true, kMaxFullBarConsoleApertureBytes,
			               false, true);
			const int32_t committedAfterCold = static_cast<int32_t>(wakeDmlTbl.activeModeId);
			InstalledMode hiRefresh {};
			hiRefresh.modeId = 0x80001112u;
			hiRefresh.timing = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 144u);
			expect(upsertInstalledMode(wakeDmlTbl, hiRefresh), "restore savedInstalled high-refresh mode");
			rdna4edidmodes::DetailedTiming curCommitted {};
			expect(modeForId(wakeDmlTbl, committedAfterCold, &curCommitted),
			       "cold-brought-up activeModeId remains resolvable after restoring installed modes");
			expect(need_modeset_dml_resize(false, true, false, false,
			                               hiRefresh.timing.pixelClockHz, curCommitted.pixelClockHz),
			       "committed cold-bringup 60Hz -> restored high-refresh mode triggers DML resize");
		}

		// Dual-DSC timing range advertises up to 8 slices/line when explicitly requested, keeping 4 default.
		{
			const TimingRangeCaps dscCaps = buildTimingRangeCaps(10u, 10u, cta, 2400000000ull, 41386666000ull, true);
			const TimingRangeV2Spec spec4 = buildTimingRangeV2Spec(dscCaps, lim, true, 10u, 10u, 2720u, true, false);
			const TimingRangeV2Spec spec8 = buildTimingRangeV2Spec(dscCaps, lim, true, 10u, 10u, 2720u, true, false, 8u);
			expect(spec4.dscMaxSlicePerLine == 4u && spec8.dscMaxSlicePerLine == 8u,
			       "buildTimingRangeV2Spec defaults dscMaxSlicePerLine to 4 and supports 8 for 2:1 ODM Dual-DSC");
		}

		// Post-D3cold primary S3 wake decision & pre-S3 mode restoration helpers.
		{
			expect(decide_primary_s3_wake_action(/*liveFound=*/false, false, true) == PrimaryS3WakeAction::ColdBringup,
			       "cold DCN (!liveFound) selects ColdBringup instead of live applyMode");
			expect(decide_primary_s3_wake_action(/*liveFound=*/false, true, true) == PrimaryS3WakeAction::ColdBringup,
			       "cold DCN with dpmsBlanked still selects ColdBringup");
			expect(decide_primary_s3_wake_action(/*liveFound=*/false, true, false) == PrimaryS3WakeAction::ColdBringup,
			       "cold DCN before setAttribute(kIOPowerAttribute,2) runs ColdBringup cleanly");
			expect(decide_primary_s3_wake_action(/*liveFound=*/true, true, true) == PrimaryS3WakeAction::DpmsUnblankLive,
			       "live DCN + dpmsBlanked + shouldBeOn selects DpmsUnblankLive");
			expect(decide_primary_s3_wake_action(/*liveFound=*/true, false, true) == PrimaryS3WakeAction::FastWakeLive,
			       "live DCN + unblanked + shouldBeOn selects FastWakeLive");
			expect(decide_primary_s3_wake_action(/*liveFound=*/true, true, false) == PrimaryS3WakeAction::StayBlankedLive,
			       "live DCN + shouldBeOn=false selects StayBlankedLive");

			ModeTable wakeTbl {};
			buildModeTable(nullptr, 0u, 3840u, 2160u, 3840u * 4u, &wakeTbl,
			               1200000000ULL, false, false, true, kMaxFullBarConsoleApertureBytes,
			               false, true);
			InstalledMode custom {};
			custom.modeId = 0x80001000u;
			custom.timing = rdna4edidmodes::makeConsoleTiming(3840u, 2160u, 120u);
			expect(upsertInstalledMode(wakeTbl, custom), "upsert pre-S3 CoreDisplay installed mode");
			expect_u("same EDID preserves pre-S3 CoreDisplay installed mode ID",
			         resolve_s3_wake_target_mode(wakeTbl, static_cast<int32_t>(0x80001000u), true, custom.timing, true),
			         0x80001000u);
			expect_u("swapped EDID falls back to activeModeId when 120Hz timing absent",
			         resolve_s3_wake_target_mode(wakeTbl, static_cast<int32_t>(0x80001000u), true, custom.timing, false),
			         wakeTbl.activeModeId);
			rdna4edidmodes::DetailedTiming t60a = rdna4edidmodes::makeConsoleTiming(3840u, 2160u, 60u);
			rdna4edidmodes::DetailedTiming t60b = t60a;
			t60b.pixelClockHz += 5000ull;
			expect(timing_matches_for_wake(t60a, t60b), "timing_matches_for_wake tolerates <=10 kHz rounding");
			expect(!timing_matches_for_wake(t60a, custom.timing), "timing_matches_for_wake distinguishes 60Hz vs 120Hz");
		}
	}

	// 18. Same-timing classification for rapid 4-way rotation & HiDPI scaled switches.
	{
		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u);
		auto sameMetaDiff = t4k160;
		sameMetaDiff.preferred = !t4k160.preferred;
		sameMetaDiff.source    = t4k160.source ^ 1u;
		expect(same_physical_timing(t4k160, sameMetaDiff),
		       "same_physical_timing matches identical wire waveform regardless of EDID metadata");

		auto diffW = t4k160; diffW.width = 2560u;
		auto diffH = t4k160; diffH.height = 1440u;
		auto diffPclk = t4k160; diffPclk.pixelClockHz += 1000ull;
		auto diffHB = t4k160; diffHB.hBlank += 8u;
		auto diffVB = t4k160; diffVB.vBlank += 2u;
		auto diffHSO = t4k160; diffHSO.hSyncOffset += 4u;
		auto diffHSW = t4k160; diffHSW.hSyncWidth += 4u;
		auto diffVSO = t4k160; diffVSO.vSyncOffset += 1u;
		auto diffVSW = t4k160; diffVSW.vSyncWidth += 1u;
		auto diffInt = t4k160; diffInt.interlaced = !t4k160.interlaced;
		auto diffHP  = t4k160; diffHP.hPositive = !t4k160.hPositive;
		auto diffVP  = t4k160; diffVP.vPositive = !t4k160.vPositive;
		expect(!same_physical_timing(t4k160, diffW) &&
		       !same_physical_timing(t4k160, diffH) &&
		       !same_physical_timing(t4k160, diffPclk) &&
		       !same_physical_timing(t4k160, diffHB) &&
		       !same_physical_timing(t4k160, diffVB) &&
		       !same_physical_timing(t4k160, diffHSO) &&
		       !same_physical_timing(t4k160, diffHSW) &&
		       !same_physical_timing(t4k160, diffVSO) &&
		       !same_physical_timing(t4k160, diffVSW) &&
		       !same_physical_timing(t4k160, diffInt) &&
		       !same_physical_timing(t4k160, diffHP) &&
		       !same_physical_timing(t4k160, diffVP),
		       "same_physical_timing rejects any wire timing, sync, polarity, or interlace mismatch");

		// Rapid 4-way rotation (0->90->180->270->0) and HiDPI scaled mode-ID switches with
		// identical physical timing/geometry/depth/link/VRR classify as NoHwChange.
		expect(classify_primary_modeset(true, false, false, false, false, true) == PrimaryModesetKind::NoHwChange,
		       "same-timing rotation / HiDPI mode switch classifies as NoHwChange");
		expect(classify_primary_modeset(true, false, true, false, false, true) == PrimaryModesetKind::DepthOnly,
		       "same-timing depth change without link upgrade classifies as DepthOnly");
		expect(classify_primary_modeset(false, false, false, false, false, true) == PrimaryModesetKind::FullModeset &&
		       classify_primary_modeset(true, true, false, false, false, true) == PrimaryModesetKind::FullModeset &&
		       classify_primary_modeset(true, false, true, true, false, true) == PrimaryModesetKind::FullModeset &&
		       classify_primary_modeset(true, false, false, false, true, true) == PrimaryModesetKind::FullModeset &&
		       classify_primary_modeset(true, false, false, false, false, false) == PrimaryModesetKind::FullModeset,
		       "timing, geometry, link-bpc upgrade, VRR change, or inactive output requires FullModeset");
	}

	// 19. Primary rotation cursor gate, IOFBTransform normalization, and 1024-mode catalog ceiling.
	{
		// Cursor rotation-gate policy keeps rotation strictly independent of DPMS blanking.
		const uint32_t rotAngles[] = { kRotate90, kRotate180, kRotate270 };
		expect(cursor_hw_advertised(true, false, kRotate0),
		       "HW cursor advertised at 0 degrees when ready and running");
		expect(eval_cursor_request_action(true, false, kRotate0, false) == CursorRequestAction::ProgramHardware,
		       "unrotated awake cursor request programs HW cursor");
		expect(cursor_hw_restore_allowed(true, false, kRotate0, false),
		       "unrotated awake cursor restore allowed");

		// DPMS blank while unrotated suspends without conflating rotation; wake restores HW cursor.
		expect(eval_cursor_request_action(true, false, kRotate0, true) == CursorRequestAction::DeferDpmsBlanked,
		       "DPMS blank while unrotated defers HW writes without returning unsupported");
		expect(!cursor_hw_restore_allowed(true, false, kRotate0, true),
		       "cursor restore blocked while DPMS-blanked");

		for (uint32_t rot : rotAngles) {
			expect(!cursor_hw_advertised(true, false, rot),
			       "HW cursor attribute reports 0 while rotated");
			expect(eval_cursor_request_action(true, false, rot, false) == CursorRequestAction::RejectUnsupported,
			       "rotated cursor request returns RejectUnsupported so WindowServer draws rotated SW cursor");
			expect(eval_cursor_request_action(true, false, rot, true) == CursorRequestAction::RejectUnsupported,
			       "rotated + DPMS-blanked cursor request still returns RejectUnsupported");
			expect(!cursor_hw_restore_allowed(true, false, rot, false),
			       "DPMS wake / post-modeset restore refuses HW cursor while display remains rotated");
			expect(!cursor_hw_restore_allowed(true, false, rot, true),
			       "rotated + DPMS-blanked restore stays disabled");
		}

		// Rotate back to 0 degrees: awake allows HW cursor again; still-blanked stays deferred.
		expect(eval_cursor_request_action(true, false, kRotate0, false) == CursorRequestAction::ProgramHardware &&
		       cursor_hw_restore_allowed(true, false, kRotate0, false),
		       "rotating back to 0 degrees re-enables HW cursor when awake");
		expect(eval_cursor_request_action(true, false, kRotate0, true) == CursorRequestAction::DeferDpmsBlanked &&
		       !cursor_hw_restore_allowed(true, false, kRotate0, true),
		       "rotating back to 0 degrees while DPMS-blanked stays deferred until DPMS wake");

		// Not-ready or stopping fails closed to RejectUnsupported.
		expect(!cursor_hw_advertised(false, false, kRotate0) &&
		       !cursor_hw_advertised(true, true, kRotate0) &&
		       eval_cursor_request_action(false, false, kRotate0, false) == CursorRequestAction::RejectUnsupported &&
		       eval_cursor_request_action(true, true, kRotate0, false) == CursorRequestAction::RejectUnsupported &&
		       !cursor_hw_restore_allowed(false, false, kRotate0, false) &&
		       !cursor_hw_restore_allowed(true, true, kRotate0, false),
		       "not-ready or stopping cursor requests and restores fail closed");

		// Cursor DPMS suspension restore visibility:
		// - When suspended (pre-S3 DPMS blank), restore saved pre-blank / deferred visibility.
		// - When not suspended (e.g. coldWakePrimaryLocked already cleared suspension before
		//   applyDpmsLocked calls restoreCursorAfterDpms), preserve live fCursorVisible.
		expect(cursor_restore_visible_after_dpms(/*wasDpmsSuspended=*/true, /*curVisible=*/false, /*dpmsSavedVisible=*/true),
		       "DPMS-suspended cursor restores saved visible=true on D3cold S3 / DPMS wake");
		expect(!cursor_restore_visible_after_dpms(/*wasDpmsSuspended=*/true, /*curVisible=*/true, /*dpmsSavedVisible=*/false),
		       "DPMS-suspended cursor honors deferred hidden state on wake");
		expect(cursor_restore_visible_after_dpms(/*wasDpmsSuspended=*/false, /*curVisible=*/true, /*dpmsSavedVisible=*/false),
		       "non-suspended cursor preserves live visible=true instead of stale saved=false");
		expect(!cursor_restore_visible_after_dpms(/*wasDpmsSuspended=*/false, /*curVisible=*/false, /*dpmsSavedVisible=*/true),
		       "non-suspended cursor preserves live visible=false instead of stale saved=true");

		// Full DPMS-blank -> D3cold S3 wake -> reprogram / setCursorState transition:
		// once clearCursorDpmsSuspended clears suspension, restore and subsequent moves proceed.
		{
			bool cursorDpmsSuspended = false;
			bool cursorVisible = true;
			bool dpmsSavedVisible = false;

			// Pre-S3 DPMS blank suspends cursor and saves visibility.
			dpmsSavedVisible = cursorVisible;
			cursorDpmsSuspended = true;
			cursorVisible = false;
			expect(eval_cursor_request_action(true, false, kRotate0, cursorDpmsSuspended) == CursorRequestAction::DeferDpmsBlanked &&
			       !cursor_hw_restore_allowed(true, false, kRotate0, cursorDpmsSuspended),
			       "pre-S3 DPMS blank defers cursor updates and blocks HW restore");

			// Post-D3cold coldWakePrimaryLocked clears fDpmsBlanked + fCursorDpmsSuspended.
			const bool wasSuspended = cursorDpmsSuspended;
			cursorDpmsSuspended = false;
			cursorVisible = cursor_restore_visible_after_dpms(wasSuspended, cursorVisible, dpmsSavedVisible);
			expect(cursorVisible &&
			       cursor_hw_restore_allowed(true, false, kRotate0, cursorDpmsSuspended) &&
			       eval_cursor_request_action(true, false, kRotate0, cursorDpmsSuspended) == CursorRequestAction::ProgramHardware,
			       "post-D3cold wake clears cursor DPMS suspension so reprogram and moves resume");
		}

		// IOFBTransform normalization across low-nibble (0x3/0x5/0x6) and high-nibble (0x30/0x50/0x60).
		struct TransformCase { uint32_t raw; bool valid; uint32_t want; };
		const TransformCase tfCases[] = {
			{ 0x0u, true, kRotate0 },
			{ 0x3u, true, kRotate90 },
			{ 0x5u, true, kRotate270 },
			{ 0x6u, true, kRotate180 },
			{ 0x30u, true, kRotate90 },
			{ 0x50u, true, kRotate270 },
			{ 0x60u, true, kRotate180 },
			{ 0x33u, true, kRotate90 },
			{ 0x1u, false, kRotate0 },
			{ 0x2u, false, kRotate0 },
			{ 0x4u, false, kRotate0 },
			{ 0x7u, false, kRotate0 },
			{ 0x10u, false, kRotate0 },
			{ 0x12u, false, kRotate0 },
			{ 0x35u, false, kRotate0 },
			{ 0x70u, false, kRotate0 },
			{ 0x80u, false, kRotate0 },
			{ 0x100u, false, kRotate0 },
			{ 0x130u, false, kRotate0 },
			{ 0xFFFFFFFFu, false, kRotate0 },
		};
		for (const auto &tc : tfCases) {
			uint32_t out = 0xDEADBEEFu;
			const bool ok = normalize_iofb_transform_checked(tc.raw, &out);
			expect(ok == tc.valid && (!ok || out == tc.want),
			       "normalize_iofb_transform_checked validates and canonicalizes low/high nibble encodings");
			expect_u("normalize_iofb_transform returns canonical flags or kRotate0",
			         normalize_iofb_transform(tc.raw), tc.want);
		}

		// resolve_display_mode_transform: installed modes stay authoritative; built-in modes adopt registry transform.
		expect_u("installed rotated mode overrides stale registry transform",
		         resolve_display_mode_transform(true, kRotate270, true, kRotate0, kRotate0, true), kRotate270);
		expect_u("installed unrotated mode clears prior rotation",
		         resolve_display_mode_transform(true, kRotate0, true, kRotate90, kRotate90, true), kRotate0);
		expect_u("built-in mode picks up normalized registry transform from requestProbe",
		         resolve_display_mode_transform(false, kRotate0, true, kRotate90, kRotate0, true), kRotate90);
		expect_u("built-in mode clears rotation when registry transform returns to 0",
		         resolve_display_mode_transform(false, kRotate0, true, kRotate0, kRotate90, true), kRotate0);
		expect_u("built-in mode keeps current transform when registry property absent",
		         resolve_display_mode_transform(false, kRotate0, false, kRotate0, kRotate180, true), kRotate180);
		expect_u("built-in mode ignores non-zero registry transform when rotation disabled",
		         resolve_display_mode_transform(false, kRotate0, true, kRotate90, kRotate0, false), kRotate0);
		expect_u("built-in mode still allows returning to 0 even when rotation gate drops",
		         resolve_display_mode_transform(false, kRotate0, true, kRotate0, kRotate90, false), kRotate0);

		// kMaxInstalledModes == 1024u capacity: >512 rotated HiDPI/HDR modes install cleanly up to 1024.
		std::unique_ptr<ModeTable> bigTbl(new ModeTable {});
		buildModeTable(nullptr, 0u, 2560u, 1440u, 2560u * 4u, bigTbl.get(),
		               1200000000ULL, false, false, true, kMaxFullBarConsoleApertureBytes,
		               false, /*allowScaledModes=*/true);
		const uint32_t allRots[4] = { kRotate0, kRotate90, kRotate180, kRotate270 };
		bool allInserted = true;
		for (uint32_t k = 0u; k < kMaxInstalledModes; ++k) {
			InstalledMode m {};
			const uint32_t rot = allRots[k & 3u];
			m.modeId = 0x80003000u + k;
			m.timing = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u + (k % 60u));
			m.scalerFlags = rot;
			m.horizontalScaled = rotate_swaps_axes(rot) ? (1440u + (k & 7u) * 8u) : (2560u + (k & 7u) * 8u);
			m.verticalScaled   = rotate_swaps_axes(rot) ? (2560u + (k & 7u) * 8u) : (1440u + (k & 7u) * 8u);
			m.color.dynamicRange = (k & 4u) ? 0x0002u : 0x0001u;
			size_t slot = 0u;
			if (!upsertInstalledMode(*bigTbl, m, &slot) || slot != k) {
				allInserted = false;
				break;
			}
		}
		expect(allInserted, "upsertInstalledMode accepts 1024 distinct rotated HiDPI/HDR modes (>512)");
		expect_u("installedCount reaches full kMaxInstalledModes (1024)", bigTbl->installedCount, 1024u);

		// Verify lookup past slot 512 preserves rotated nominal dimensions and in-place dedup works at full capacity.
		InstalledMode probe700 {};
		expect(installedModeForId(*bigTbl, static_cast<int32_t>(0x80003000u + 701u), &probe700) &&
		       probe700.rotateFlags() == kRotate90 && probe700.isSwappedAxes(),
		       "installedModeForId resolves rotated HiDPI mode beyond old 512 ceiling");
		size_t dedupSlot = 0u;
		expect(upsertInstalledMode(*bigTbl, probe700, &dedupSlot) && dedupSlot == 701u &&
		       bigTbl->installedCount == kMaxInstalledModes,
		       "upsertInstalledMode deduplicates existing mode in-place at 1024 capacity");
		InstalledMode overflow {};
		overflow.modeId = 0x80009999u;
		overflow.timing = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 60u);
		expect(!upsertInstalledMode(*bigTbl, overflow) && bigTbl->installedCount == kMaxInstalledModes,
		       "upsertInstalledMode rejects 1025th distinct mode cleanly at kMaxInstalledModes");
	}

	// Idempotent HDR10 sync classification, pre-depth-switch HDR exit gating, and boot console clear dedup.
	{
		// Already-active HDR10 with matching gamma and clean payload must be a complete no-op (zero VPG re-uploads).
		expect(classify_hdr10_sync_action(/*want=*/true, /*hwActive=*/true, /*gamma=*/true,
		                                  /*dirty=*/false, /*force=*/false) == HdrSyncAction::NoOp,
		       "classify_hdr10_sync_action returns NoOp when HDR10 and gamma lock already match");
		// Drifted gamma lock on already-active HDR10 reconciles gamma only without touching wire VPG/SDP.
		expect(classify_hdr10_sync_action(true, true, false, false, false) == HdrSyncAction::SyncGammaOnly,
		       "classify_hdr10_sync_action returns SyncGammaOnly when only gamma lock drifted");
		// Metadata update or wake force-reprogram re-uploads wire HDR10 packets.
		expect(classify_hdr10_sync_action(true, true, true, /*dirty=*/true, false) == HdrSyncAction::ProgramHardware,
		       "classify_hdr10_sync_action reprograms wire when HDR metadata payload changed");
		expect(classify_hdr10_sync_action(true, true, true, false, /*force=*/true) == HdrSyncAction::ProgramHardware,
		       "classify_hdr10_sync_action reprograms wire when wake/retrain forces HDR10 refresh");
		// Entering or exiting HDR10 always programs wire hardware.
		expect(classify_hdr10_sync_action(true, false, false, false, false) == HdrSyncAction::ProgramHardware,
		       "classify_hdr10_sync_action programs wire on HDR10 enter");
		expect(classify_hdr10_sync_action(false, true, true, false, false) == HdrSyncAction::ProgramHardware,
		       "classify_hdr10_sync_action programs wire on HDR10 exit");
		// Already SDR must never emit spurious EOTF=0 exit even with forceReprogram or dirty flags.
		expect(classify_hdr10_sync_action(false, false, false, true, true) == HdrSyncAction::NoOp,
		       "classify_hdr10_sync_action stays NoOp on SDR display even when forceReprogram=true");
		expect(classify_hdr10_sync_action(false, false, true, false, false) == HdrSyncAction::SyncGammaOnly,
		       "classify_hdr10_sync_action unlocks stale gamma on SDR without touching wire");

		// Pre-depth-switch HDR exit only fires when leaving HDR10 (!hdrRequested) to depth=0.
		expect(!should_exit_hdr10_before_depth_switch(0, /*hdrActive=*/true, /*hdrRequested=*/true),
		       "depth=0 switch while hdrRequested=true must not trigger bogus pre-depth HDR10 sync");
		expect(should_exit_hdr10_before_depth_switch(0, true, false),
		       "depth=0 switch while leaving HDR10 (!hdrRequested) exits HDR10 before plane switch");
		expect(!should_exit_hdr10_before_depth_switch(1, true, false),
		       "depth=1 switch does not trigger pre-depth HDR10 exit");
		expect(!should_exit_hdr10_before_depth_switch(0, false, false),
		       "depth=0 switch when already SDR does not trigger pre-depth HDR10 exit");

		// Boot console VRAM clear runs once on first depth switch, always on geometry change or SW fallback,
		// and skips repeated 33 MB WC clears once already clean while DisplayPipe owns scanout.
		expect(should_clear_console_vram(/*geomChanged=*/false, /*clean=*/false, /*pipeArmed=*/true),
		       "first boot depth switch clears dirty boot console VRAM");
		expect(!should_clear_console_vram(false, /*clean=*/true, /*pipeArmed=*/true),
		       "subsequent depth switch skips redundant clear while console is clean and DisplayPipe armed");
		expect(should_clear_console_vram(/*geomChanged=*/true, true, true),
		       "geometry change always clears console VRAM");
		expect(should_clear_console_vram(false, true, /*pipeArmed=*/false),
		       "SW fallback (!DisplayPipe armed) always clears console VRAM on depth change");
	}

	// Native IOGraphicsFamily boot-display / 'vrsv' handoff, WSAA transactional Defer state
	// machine ('wsrv' / 'wsaa'), HDR10/Defer silent gamma no-op, and installed HDR10 Native-flag exclusion.
	{
		expect(should_publish_boot_display(/*ownsBootConsole=*/true, 0xe0000000ull),
		       "boot-console primary FB publishes AAPL,boot-display");
		expect(!should_publish_boot_display(/*ownsBootConsole=*/false, 0xe0000000ull),
		       "non-console GPU does not publish AAPL,boot-display");
		expect(!should_publish_boot_display(/*ownsBootConsole=*/true, 0ull),
		       "null console phys does not publish AAPL,boot-display");

		expect_u("boot-console connected FB reports vrsv=1",
		         vram_save_attribute_value(true, true), 1u);
		expect_u("disconnected or non-console FB reports vrsv=0",
		         vram_save_attribute_value(true, false) | vram_save_attribute_value(false, true), 0u);

		expect(wsaa_state_valid(0x00u) && wsaa_state_valid(0x11u) && wsaa_state_valid(0x14u),
		       "WSAA states 0..4 (with transactional bit 0x10) are valid");
		expect(!wsaa_state_valid(0x05u) && !wsaa_state_valid(0x15u),
		       "WSAA state > 4 fails closed");
		expect(!wsaa_state_is_defer(0x00u) && !wsaa_state_is_defer(0x11u) &&
		       wsaa_state_is_defer(0x12u) && wsaa_state_is_defer(0x13u) && wsaa_state_is_defer(0x14u),
		       "WSAA Defer covers states {2, 3, 4} only");

		expect(classify_wsaa_transition(0x00u, 0x14u) == WsaaTransitionAction::EnterDefer,
		       "Unaccelerated -> DeferToOpen|Transactional enters Defer");
		expect(classify_wsaa_transition(0x14u, 0x12u) == WsaaTransitionAction::EnterDefer,
		       "DeferToOpen -> DeferStart remains in Defer");
		expect(classify_wsaa_transition(0x12u, 0x13u) == WsaaTransitionAction::EnterDefer,
		       "DeferStart -> DeferEnd remains in Defer");
		expect(classify_wsaa_transition(0x13u, 0x11u) == WsaaTransitionAction::CommitFlush,
		       "DeferEnd -> Accelerated|Transactional flushes one coalesced commit");
		expect(classify_wsaa_transition(0x12u, 0x01u) == WsaaTransitionAction::CommitFlush &&
		       classify_wsaa_transition(0x14u, 0x11u) == WsaaTransitionAction::CommitFlush,
		       "DeferStart/DeferToOpen -> Accelerated flushes one coalesced commit");
		expect(classify_wsaa_transition(0x14u, 0x00u) == WsaaTransitionAction::AbortDefer,
		       "DeferToOpen -> Unaccelerated aborts Defer instead of committing crashed client state");
		expect(classify_wsaa_transition(0x12u, 0x00u) == WsaaTransitionAction::AbortDefer &&
		       classify_wsaa_transition(0x12u, 0x10u) == WsaaTransitionAction::AbortDefer &&
		       classify_wsaa_transition(0x13u, 0x00u) == WsaaTransitionAction::AbortDefer &&
		       classify_wsaa_transition(0x02u, 0x400u) == WsaaTransitionAction::AbortDefer,
		       "all Defer -> Unaccelerated transitions return AbortDefer");
		expect(classify_wsaa_transition(0x11u, 0x10u) == WsaaTransitionAction::ActiveOnly,
		       "Accelerated -> Unaccelerated outside Defer does not trigger Defer flush");
		expect(classify_wsaa_transition(0x00u, 0x10u) == WsaaTransitionAction::NoChange,
		       "same low nibble (0x00 -> 0x10) is NoChange");
		expect(classify_wsaa_transition(0x11u, 0x15u) == WsaaTransitionAction::Invalid,
		       "out-of-range WSAA state 5 returns Invalid");

		// Bounded monotonic WSAA Defer hold watchdog.
		expect(!wsaa_defer_expired(/*deferred=*/false, 1000ull, 1000ull + kWsaaDeferMaxHoldNs),
		       "wsaa_defer_expired stays false when Defer is not active");
		expect(!wsaa_defer_expired(true, /*enterNs=*/0ull, kWsaaDeferMaxHoldNs + 1000ull),
		       "wsaa_defer_expired stays false when entry timestamp is zero");
		expect(!wsaa_defer_expired(true, 10000ull, 5000ull),
		       "wsaa_defer_expired tolerates non-monotonic timestamps safely");
		expect(!wsaa_defer_expired(true, 1000ull, 1000ull + kWsaaDeferMaxHoldNs - 1ull),
		       "wsaa_defer_expired stays false strictly below 5s deadline");
		expect(wsaa_defer_expired(true, 1000ull, 1000ull + kWsaaDeferMaxHoldNs),
		       "wsaa_defer_expired triggers at exact 5s deadline");
		expect(wsaa_defer_expired(true, 1000ull, 1000ull + kWsaaDeferMaxHoldNs + 500000000ull),
		       "wsaa_defer_expired triggers past 5s deadline");
		expect(wsaa_watchdog_may_reset(kWsaaDeferStart, /*modeStaged=*/false,
		                               1000ull, 1000ull + kWsaaDeferMaxHoldNs),
		       "WSAA watchdog resets an expired Defer with no staged mode");
		expect(!wsaa_watchdog_may_reset(kWsaaDeferStart, /*modeStaged=*/true,
		                                1000ull, 1000ull + kWsaaDeferMaxHoldNs),
		       "WSAA watchdog keeps an expired Defer whose staged mode is not on hardware yet");
		expect(!wsaa_watchdog_may_reset(kWsaaUnaccelerated, /*modeStaged=*/false,
		                                1000ull, 1000ull + kWsaaDeferMaxHoldNs),
		       "WSAA watchdog ignores a state that is not Defer");

		// Lock-free WsaaDeferMirror state machine: single-word timestamp, non-extending
		// re-entry, one-shot CAS expiration, zero-stamp clamping, and clean reset.
		{
			WsaaDeferMirror mirror {};
			bool expired = true;
			uint64_t elapsedMs = 99ull;
			expect(!mirror.active() && !mirror.queryAndEnforceWatchdog(1000ull, &expired, &elapsedMs) &&
			       !expired && elapsedMs == 0ull,
			       "WsaaDeferMirror starts inactive with zero watchdog expiry");

			const uint64_t t0 = 1000000000ull;
			mirror.set(true, t0);
			mirror.set(true, t0 + 3000000000ull); // repeated Defer transitions must not extend deadline
			expect(mirror.active() &&
			       mirror.queryAndEnforceWatchdog(t0 + kWsaaDeferMaxHoldNs - 1ull, &expired, &elapsedMs) &&
			       !expired,
			       "WsaaDeferMirror stays active up to original deadline without extension");
			expect(!mirror.queryAndEnforceWatchdog(t0 + kWsaaDeferMaxHoldNs + 250000000ull, &expired, &elapsedMs) &&
			       expired && elapsedMs == 5250ull && !mirror.active(),
			       "WsaaDeferMirror clears once via CAS at watchdog expiry and reports elapsed ms");
			expect(!mirror.queryAndEnforceWatchdog(t0 + kWsaaDeferMaxHoldNs + 500000000ull, &expired, &elapsedMs) &&
			       !expired && elapsedMs == 0ull,
			       "WsaaDeferMirror subsequent query after CAS clear does not re-fire expiry");

			// Zero entry timestamp clamps to 1ns so watchdog remains armed.
			mirror.set(true, 0ull);
			expect(mirror.active() &&
			       mirror.queryAndEnforceWatchdog(kWsaaDeferMaxHoldNs, &expired, &elapsedMs) && !expired,
			       "WsaaDeferMirror clamps zero uptime stamp to 1ns");
			expect(!mirror.queryAndEnforceWatchdog(kWsaaDeferMaxHoldNs + 1ull, &expired, &elapsedMs) &&
			       expired && !mirror.active(),
			       "WsaaDeferMirror zero-stamp entry still expires at 5s deadline");

			// Explicit exit / clear releases immediately before deadline.
			mirror.set(true, t0);
			mirror.set(false, 0ull);
			expect(!mirror.active() && !mirror.queryAndEnforceWatchdog(t0 + 1000ull, &expired, &elapsedMs) &&
			       !expired,
			       "WsaaDeferMirror set(false) clears active state immediately");
		}

		// Same-timing DP and HDMI SDR<->HDR10 switches stay on continuous DepthOnly/NoHwChange
		// (zero DP stream blanking); only real timing/link-upgrade/VRR changes use FullModeset.
		expect(classify_primary_modeset(true, false, false, false, false, true,
		                                /*hdrReqChanged=*/false, /*isDp=*/true) ==
		       PrimaryModesetKind::NoHwChange,
		       "DP same-timing without HDR change stays NoHwChange");
		expect(classify_primary_modeset(true, false, false, false, false, true,
		                                /*hdrReqChanged=*/true, /*isDp=*/true) ==
		       PrimaryModesetKind::NoHwChange,
		       "DP same-timing SDR<->HDR10 stays NoHwChange for online VSC/HDR-SMD without stream blanking");
		expect(classify_primary_modeset(true, false, true, false, false, true,
		                                /*hdrReqChanged=*/true, /*isDp=*/true) ==
		       PrimaryModesetKind::DepthOnly,
		       "DP same-timing depth+HDR10 change stays DepthOnly without stream blanking");
		expect(classify_primary_modeset(true, false, false, /*needLinkUpgrade=*/true, false, true,
		                                /*hdrReqChanged=*/true, /*isDp=*/true) ==
		       PrimaryModesetKind::FullModeset,
		       "DP HDR10 requiring 8->10 bpc link upgrade still routes through FullModeset");
		expect(classify_primary_modeset(true, false, false, false, false, true,
		                                /*hdrReqChanged=*/true, /*isDp=*/false) ==
		       PrimaryModesetKind::NoHwChange,
		       "HDMI same-timing HDR10 change preserves NoHwChange path");
		expect(classify_primary_modeset(true, false, true, false, false, true,
		                                /*hdrReqChanged=*/true, /*isDp=*/false) ==
		       PrimaryModesetKind::DepthOnly,
		       "HDMI same-timing depth+HDR10 change preserves DepthOnly path");

		// GOP-lit DVI / passive DP++-DVI classification helper.
		expect(!output_is_dvi_tmds(/*isDp=*/true, true, true, true, true, true, false),
		       "DisplayPort output never reports DVI-TMDS");
		expect(output_is_dvi_tmds(false, /*priorKnown=*/true, /*priorIsDvi=*/true, false, false, true, true),
		       "recorded DviTmds prior transport reports DVI-TMDS");
		expect(!output_is_dvi_tmds(false, /*priorKnown=*/true, /*priorIsDvi=*/false, true, true, true, false),
		       "recorded non-DVI prior transport overrides fallback hints");
		expect(output_is_dvi_tmds(false, /*priorKnown=*/false, false, /*digModeIsDvi=*/true, false, false, false),
		       "GOP-lit DVI DIG mode reports DVI-TMDS before first modeset");
		expect(output_is_dvi_tmds(false, /*priorKnown=*/false, false, false, /*dpDualForceDvi=*/true, false, false),
		       "passive DP++ forceDvi reports DVI-TMDS before first modeset");
		expect(output_is_dvi_tmds(false, /*priorKnown=*/false, false, false, false, /*hdmiCapsValid=*/true, /*isHdmi=*/false),
		       "non-HDMI EDID reports DVI-TMDS before first modeset");
		expect(!output_is_dvi_tmds(false, /*priorKnown=*/false, false, false, false, /*hdmiCapsValid=*/true, /*isHdmi=*/true),
		       "HDMI sink with no prior modeset does not report DVI-TMDS");

		// FMT RGB vs HDMI YCbCr 4:2:0 classification helper.
		expect(output_is_rgb(/*isDp=*/true, /*hdmiY420Active=*/true),
		       "DisplayPort output always uses RGB FMT dithering even if HDMI Y420 bit was stale");
		expect(output_is_rgb(/*isDp=*/false, /*hdmiY420Active=*/false),
		       "HDMI/DVI RGB444 output uses RGB FMT dithering");
		expect(!output_is_rgb(/*isDp=*/false, /*hdmiY420Active=*/true),
		       "HDMI YCbCr 4:2:0 output clears RGB FMT random dithering");

		expect(!gamma_should_noop_success(/*hdrActive=*/false, /*wsaaState=*/0x11u),
		       "SDR outside WSAA Defer programs hardware gamma");
		expect(gamma_should_noop_success(/*hdrActive=*/true, /*wsaaState=*/0x11u),
		       "HDR10 returns silent kIOReturnSuccess no-op for legacy gamma/CLUT");
		expect(gamma_should_noop_success(/*hdrActive=*/false, /*wsaaState=*/0x12u),
		       "WSAA Defer suppresses legacy gamma/CLUT hardware writes silently");

		expect(!primary_pipe_should_hold_flips(/*displayTransitionBusy=*/false, /*wsaaDeferActive=*/false),
		       "primary DisplayPipe flips proceed outside transition and WSAA Defer");
		expect(primary_pipe_should_hold_flips(/*displayTransitionBusy=*/true, /*wsaaDeferActive=*/false),
		       "primary DisplayPipe flips hold during active display transition");
		expect(primary_pipe_should_hold_flips(/*displayTransitionBusy=*/false, /*wsaaDeferActive=*/true),
		       "primary DisplayPipe flips hold during WSAA Defer until plane+HDR10 commit");
		expect(primary_pipe_should_hold_flips(/*displayTransitionBusy=*/true, /*wsaaDeferActive=*/true),
		       "primary DisplayPipe flips hold when both transition and WSAA Defer are active");

		// Installed unscaled 4K@60Hz HDR10 mode (CoreDisplay 0x80003001 pattern) must NEVER
		// stamp kDisplayModeNativeFlag, while its SDR twin keeps kDisplayModeNativeFlag.
		ModeTable tbl {};
		buildModeTable(nullptr, 0u, 3840u, 2160u, 3840u * 4u, &tbl, 1600000000ULL,
		               /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/false,
		               /*capToFramebuffer=*/true, kMaxFullBarConsoleApertureBytes);
		InstalledMode imSdr {};
		imSdr.modeId = 0x80001001u;
		imSdr.timing = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 60u);
		imSdr.color.dynamicRange = 0x0001u;
		InstalledMode imHdr = imSdr;
		imHdr.modeId = 0x80003001u;
		imHdr.color.dynamicRange = 0x0002u;
		expect(upsertInstalledMode(tbl, imSdr) && upsertInstalledMode(tbl, imHdr),
		       "upsert installed 4K@60Hz SDR and HDR10 modes");
		ModeInfoSummary miSdr {}, miHdrInst {};
		expect(modeInfoForId(tbl, static_cast<int32_t>(imSdr.modeId), &miSdr, /*allow30=*/true) &&
		       (miSdr.flags & 0x02000000u) != 0u,
		       "installed unscaled 4K@60Hz SDR mode keeps kDisplayModeNativeFlag");
		expect(modeInfoForId(tbl, static_cast<int32_t>(imHdr.modeId), &miHdrInst, /*allow30=*/true) &&
		       (miHdrInst.flags & 0x02000000u) == 0u && (miHdrInst.flags & 0x4u) == 0u,
		       "installed unscaled 4K@60Hz HDR10 mode omits kDisplayModeNativeFlag and Default");

		// Unified isNativeSdrMode() policy: EDID preferred dims win over smaller GOP boot console
		// (e.g., 1024x768 console on 1920x1080 panel), rotated/scaled/HDR10 modes are excluded,
		// and non-EDID fallback uses console dims.
		uint8_t edidNative[256] {};
		make_sample_edid(edidNative); // DTD #0 preferred = 1920x1080@60
		ModeTable edidTbl {};
		buildModeTable(edidNative, sizeof(edidNative), 1024u, 768u, 1024u * 4u, &edidTbl,
		               600000000ULL, /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/false,
		               /*capToFramebuffer=*/true, kMaxFullBarConsoleApertureBytes);
		uint32_t natW = 0u, natH = 0u;
		nativeModeDimensions(edidTbl, &natW, &natH);
		expect_u("nativeModeDimensions prefers EDID preferred width over 1024x768 console", natW, 1920u);
		expect_u("nativeModeDimensions prefers EDID preferred height over 1024x768 console", natH, 1080u);
		expect(isNativeSdrMode(edidTbl, 1920u, 1080u, false, false, false),
		       "isNativeSdrMode accepts unscaled unrotated EDID preferred SDR mode");
		expect(!isNativeSdrMode(edidTbl, 1024u, 768u, false, false, false),
		       "isNativeSdrMode rejects boot-console size when EDID preferred differs");
		expect(!isNativeSdrMode(edidTbl, 1920u, 1080u, /*isScaled=*/true, false, false),
		       "isNativeSdrMode excludes scaled native-timing modes");
		expect(!isNativeSdrMode(edidTbl, 1920u, 1080u, false, /*isRotated=*/true, false),
		       "isNativeSdrMode excludes unscaled rotated modes");
		expect(!isNativeSdrMode(edidTbl, 1920u, 1080u, false, false, /*isHdr10=*/true),
		       "isNativeSdrMode excludes HDR10 modes");

		InstalledMode imNativeSdr {};
		imNativeSdr.modeId = 0x80002001u;
		imNativeSdr.timing = rdna4edidmodes::makeCvtRb2Timing(1920u, 1080u, 60u);
		imNativeSdr.color.dynamicRange = 0x0001u;
		InstalledMode imRotSdr = imNativeSdr;
		imRotSdr.modeId = 0x80002002u;
		imRotSdr.scalerFlags = kRotate90;
		expect(upsertInstalledMode(edidTbl, imNativeSdr) && upsertInstalledMode(edidTbl, imRotSdr),
		       "upsert installed unrotated and 90-deg rotated 1080p SDR modes on 1024x768 console");
		ModeInfoSummary miNat {}, miRot {};
		expect(modeInfoForId(edidTbl, static_cast<int32_t>(imNativeSdr.modeId), &miNat, true) &&
		       (miNat.flags & 0x02000000u) != 0u,
		       "modeInfoForId stamps kDisplayModeNativeFlag on EDID-preferred SDR mode despite 1024x768 console");
		expect(modeInfoForId(edidTbl, static_cast<int32_t>(imRotSdr.modeId), &miRot, true) &&
		       (miRot.flags & 0x02000000u) == 0u,
		       "modeInfoForId omits kDisplayModeNativeFlag on rotated unscaled SDR mode");
		expect(isNativeSdrMode(tbl, 3840u, 2160u, false, false, false) &&
		       !isNativeSdrMode(tbl, 3840u, 2160u, false, true, false),
		       "non-EDID ModeTable falls back to console dimensions while excluding rotation");
	}

	{
		// Primary modeset DML2.1 surface hint preserves live SW_64KB_2D tiling + Inline DCC + 8-BPP,
		// and fails closed to SW_LINEAR without DCC for linear or unknown swizzle modes.
		const ModesetSurfaceHint tiledDcc = resolve_modeset_dml_surface(4u, 3u, true);
		expect(tiledDcc.srcBytesPerPixel == 4u && tiledDcc.swizzleMode == 3u && tiledDcc.dccEnable,
		       "resolve_modeset_dml_surface preserves 4-BPP SW_64KB_2D + Inline DCC");

		const ModesetSurfaceHint tiledFp16 = resolve_modeset_dml_surface(8u, 3u, false);
		expect(tiledFp16.srcBytesPerPixel == 8u && tiledFp16.swizzleMode == 3u && !tiledFp16.dccEnable,
		       "resolve_modeset_dml_surface preserves 8-BPP FP16 SW_64KB_2D without DCC");

		const ModesetSurfaceHint linearRejectDcc = resolve_modeset_dml_surface(4u, 0u, true);
		expect(linearRejectDcc.srcBytesPerPixel == 4u && linearRejectDcc.swizzleMode == 0u &&
		       !linearRejectDcc.dccEnable,
		       "resolve_modeset_dml_surface clears dccEnable on SW_LINEAR");

		const ModesetSurfaceHint invalidSw = resolve_modeset_dml_surface(0u, 7u, true);
		expect(invalidSw.srcBytesPerPixel == 4u && invalidSw.swizzleMode == 0u && !invalidSw.dccEnable,
		       "resolve_modeset_dml_surface falls back to 4-BPP SW_LINEAR on invalid swizzle");

		const ModesetSurfaceHint consoleRestore = resolve_modeset_dml_surface(8u, 3u, true, true);
		expect(consoleRestore.srcBytesPerPixel == 4u && consoleRestore.swizzleMode == 0u &&
		       !consoleRestore.dccEnable,
		       "resolve_modeset_dml_surface forces 4-BPP SW_LINEAR non-DCC when modeset restores console VRAM");

		expect(dmlAlignedPitchPixels(1920u, 1920u, 0u) == 1920u,
		       "dmlAlignedPitchPixels aligns SW_LINEAR to 32 px");
		expect(dmlAlignedPitchPixels(1920u, 1920u, 3u) == 1920u,
		       "dmlAlignedPitchPixels keeps 128-aligned 1920 px for SW_64KB_2D");
		expect(dmlAlignedPitchPixels(2560u, 2560u, 3u) == 2560u &&
		       dmlAlignedPitchPixels(3440u, 3440u, 3u) == 3456u,
		       "dmlAlignedPitchPixels aligns SW_64KB_2D to 128 px");
	}

	{
		// Secondary/primary display head accel-unavailable gating: healthy desktop Metal keeps
		// 30-bit FB, HDR10, scaled HiDPI, and accelerator-backed mode flag ON; GPU HUNG,
		// DisplayPipe permanent disarm, safe mode, or boot-accel-unavailable gates all four OFF.
		DesktopMetalGateIn healthy {};
		const DisplayAccelModeGates gOk = effective_display_accel_gates(
		    healthy, /*fb30ArgOn=*/true, /*scalerArgOn=*/true, /*hdrAdvOn=*/true, /*hdr10GateOn=*/true);
		expect(gOk.metalBacked && gOk.allow30Bit && gOk.allowScaledModes && gOk.allowHdr10,
		       "effective_display_accel_gates keeps 30-bit/HDR10/scaled/metalBacked ON when healthy");

		AccelLatchState latch {};
		expect(sync_accel_latch(&latch, /*bootUnavailable=*/false, /*runtimeHung=*/true, /*runtimeDispDisarm=*/false) &&
		       latch.unavailable && latch.runtimeDegraded,
		       "sync_accel_latch latches runtimeDegraded on GPU HUNG");
		DesktopMetalGateIn hungGate = healthy;
		hungGate.accelUnavailable = latch.unavailable;
		const DisplayAccelModeGates gHung = effective_display_accel_gates(
		    hungGate, /*fb30ArgOn=*/true, /*scalerArgOn=*/true, /*hdrAdvOn=*/true, /*hdr10GateOn=*/true);
		expect(!gHung.metalBacked && !gHung.allow30Bit && !gHung.allowScaledModes && !gHung.allowHdr10,
		       "effective_display_accel_gates gates 30-bit/HDR10/scaled/metalBacked OFF on GPU HUNG");

		expect_u("gatedColorLinkBpcCap clamps to 8 bpc when allow30Bit gated off",
		         gatedColorLinkBpcCap(gHung.allow30Bit, 10u), 8u);

		ModeTable secTbl {};
		uint8_t secEdid[256] {};
		make_sample_edid(secEdid);
		buildModeTable(secEdid, sizeof(secEdid), 1920u, 1080u, 1920u * 4u, &secTbl,
		               600000000ULL, /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/false,
		               /*capToFramebuffer=*/true, kMaxFullBarConsoleApertureBytes,
		               /*allowHdr10=*/gHung.allowHdr10, /*allowScaledModes=*/gHung.allowScaledModes);
		ModeInfoSummary secInfo {};
		expect(!secTbl.allowScaledModes &&
		       modeInfoForId(secTbl, static_cast<int32_t>(secTbl.activeModeId), &secInfo, gHung.allow30Bit) &&
		       secInfo.maxDepthIndex == 0u,
		       "secondary ModeTable drops scaled modes and depth=1 when GPU HUNG");
		PixelSpec secPx {};
		expect(!pixelSpecForMode(secTbl, static_cast<int32_t>(secTbl.activeModeId), 1, true, &secPx, gHung.allow30Bit) &&
		       pixelSpecForMode(secTbl, static_cast<int32_t>(secTbl.activeModeId), 0, true, &secPx, gHung.allow30Bit),
		       "secondary pixelSpecForMode rejects depth=1 and keeps depth=0 when GPU HUNG");

		DesktopMetalGateIn safeGate = healthy;
		safeGate.safeMode = true;
		const DisplayAccelModeGates gSafe = effective_display_accel_gates(
		    safeGate, /*fb30ArgOn=*/true, /*scalerArgOn=*/true, /*hdrAdvOn=*/true, /*hdr10GateOn=*/true);
		expect(!gSafe.metalBacked && !gSafe.allow30Bit && !gSafe.allowScaledModes && !gSafe.allowHdr10,
		       "effective_display_accel_gates gates 30-bit/HDR10/scaled/metalBacked OFF in safe mode");
	}

	{
		// Live HW pipe geometry mismatch detection and boot OTG pixel-clock inference:
		// UEFI GOP can hand off a 1920x1080 PE_Video console while OTG0/DSCL0/OPTC0
		// scan out 3840x2160@60Hz (2x DSCL upscaling). Targeting 1920x1080 must detect
		// the mismatch and force DML2.1 resize instead of running resized=0.
		LivePipeGeom uefiScaled4k {};
		uefiScaled4k.valid = true;
		uefiScaled4k.hActive = 3840u;
		uefiScaled4k.vActive = 2160u;
		uefiScaled4k.hTotal = 4400u;
		uefiScaled4k.vTotal = 2250u;
		uefiScaled4k.optcWidth = 3840u;
		uefiScaled4k.dsclSclMode = 1u;
		uefiScaled4k.dsclRecoutW = 3840u;
		uefiScaled4k.dsclRecoutH = 2160u;
		uefiScaled4k.hubpVpW = 1920u;
		uefiScaled4k.hubpVpH = 1080u;
		uefiScaled4k.odmCombined = false;

		expect(live_hw_pipe_geom_mismatch(uefiScaled4k, 1920u, 1080u, 2200u, 1125u, false),
		       "UEFI 4K OTG + 2x DSCL targeting 1920x1080 forces DML2.1 resize");
		expect(live_hw_pipe_geom_mismatch(uefiScaled4k, 3840u, 2160u, 4400u, 2250u, false),
		       "UEFI 4K OTG + 2x DSCL targeting 3840x2160 forces DML2.1 resize (DSCL/HUBP mismatch)");

		LivePipeGeom clean1080 {};
		clean1080.valid = true;
		clean1080.hActive = 1920u;
		clean1080.vActive = 1080u;
		clean1080.hTotal = 2200u;
		clean1080.vTotal = 1125u;
		clean1080.optcWidth = 1920u;
		clean1080.dsclSclMode = 0u;
		clean1080.dsclRecoutW = 1920u;
		clean1080.dsclRecoutH = 1080u;
		clean1080.hubpVpW = 1920u;
		clean1080.hubpVpH = 1080u;
		clean1080.odmCombined = false;
		expect(!live_hw_pipe_geom_mismatch(clean1080, 1920u, 1080u, 2200u, 1125u, false),
		       "clean 1:1 1920x1080 hardware pipe does not force unnecessary resize");

		LivePipeGeom staleOptc = clean1080;
		staleOptc.optcWidth = 3840u;
		expect(live_hw_pipe_geom_mismatch(staleOptc, 1920u, 1080u, 2200u, 1125u, false),
		       "stale OPTC_WIDTH_CONTROL mismatch forces DML2.1 resize");

		LivePipeGeom invalidHw {};
		expect(!live_hw_pipe_geom_mismatch(invalidHw, 1920u, 1080u, 2200u, 1125u, false),
		       "invalid probe does not falsely report geometry mismatch");

		ModeTable tvTbl {};
		tvTbl.list.count = 2u;
		tvTbl.list.modes[0].modeId = 1u;
		tvTbl.list.modes[0].timing = rdna4edidmodes::DetailedTiming {
			594000000ULL, 3840u, 2160u, 560u, 90u, 176u, 88u, 8u, 10u, true, true, false, true, 0u
		};
		tvTbl.list.modes[1].modeId = 2u;
		tvTbl.list.modes[1].timing = rdna4edidmodes::DetailedTiming {
			148500000ULL, 1920u, 1080u, 280u, 45u, 88u, 44u, 4u, 5u, true, true, false, false, 0u
		};
		expect_u("infer_live_otg_pixel_clock_khz matches 4K60 UEFI OTG from EDID",
		         infer_live_otg_pixel_clock_khz(tvTbl, uefiScaled4k), 594000u);
		expect_u("infer_live_otg_pixel_clock_khz matches 1080p60 UEFI OTG from EDID",
		         infer_live_otg_pixel_clock_khz(tvTbl, clean1080), 148500u);

		expect(!uclk_unpin_otg_geom_matches(true, 3840u, 2160u, 1920u, 1080u),
		       "uclk_unpin_otg_geom_matches blocks UCLK unpin when UEFI OTG 4K diverges from 1080p PE_Video");
		expect(uclk_unpin_otg_geom_matches(true, 3840u, 2160u, 3840u, 2160u),
		       "uclk_unpin_otg_geom_matches allows UCLK unpin once OTG and timing match");
		expect(uclk_unpin_otg_geom_matches(false, 0u, 0u, 1920u, 1080u),
		       "uclk_unpin_otg_geom_matches passes through when live probe unavailable");
	}

	{
		// IOFramebuffer::handleEvent() power-state transition plan (IOGraphicsFamily S3 contract).
		const auto noop2 = plan_fb_power_events(2u, 2u);
		const auto noop1 = plan_fb_power_events(1u, 1u);
		const auto noop0 = plan_fb_power_events(0u, 0u);
		expect(!noop2.preWillPowerOff && !noop2.preWillSleep && !noop2.preWillPowerOn &&
		       !noop2.postDidPowerOff && !noop2.postDidWake && !noop2.postDidPowerOn &&
		       !noop1.postDidWake && !noop0.postDidWake,
		       "plan_fb_power_events is a no-op when state does not change");

		const auto dpmsOff = plan_fb_power_events(2u, 1u);
		expect(dpmsOff.preWillPowerOff && !dpmsOff.preWillSleep && !dpmsOff.preWillPowerOn &&
		       !dpmsOff.postDidPowerOff && !dpmsOff.postDidWake && !dpmsOff.postDidPowerOn,
		       "plan_fb_power_events(2->1) emits WillPowerOff only (no WillSleep/DidPowerOff)");

		const auto dpmsOn = plan_fb_power_events(1u, 2u);
		expect(!dpmsOn.preWillPowerOff && !dpmsOn.preWillSleep && !dpmsOn.preWillPowerOn &&
		       !dpmsOn.postDidPowerOff && !dpmsOn.postDidWake && dpmsOn.postDidPowerOn,
		       "plan_fb_power_events(1->2) emits DidPowerOn only (no duplicate DidWake)");

		const auto sleepFromDoze = plan_fb_power_events(1u, 0u);
		expect(sleepFromDoze.preWillPowerOff && sleepFromDoze.preWillSleep && !sleepFromDoze.preWillPowerOn &&
		       sleepFromDoze.postDidPowerOff && !sleepFromDoze.postDidWake && !sleepFromDoze.postDidPowerOn,
		       "plan_fb_power_events(1->0) emits WillPowerOff + WillSleep(1) + DidPowerOff");

		const auto sleepFromOn = plan_fb_power_events(2u, 0u);
		expect(sleepFromOn.preWillPowerOff && sleepFromOn.preWillSleep && sleepFromOn.postDidPowerOff &&
		       !sleepFromOn.postDidWake && !sleepFromOn.postDidPowerOn,
		       "plan_fb_power_events(2->0) emits WillPowerOff + WillSleep(1) + DidPowerOff");

		const auto wakeToDoze = plan_fb_power_events(0u, 1u);
		expect(!wakeToDoze.preWillPowerOff && !wakeToDoze.preWillSleep && wakeToDoze.preWillPowerOn &&
		       !wakeToDoze.postDidPowerOff && wakeToDoze.postDidWake && wakeToDoze.postDidPowerOn,
		       "plan_fb_power_events(0->1) emits WillPowerOn + DidWake(1) + DidPowerOn");

		const auto wakeToOn = plan_fb_power_events(0u, 2u);
		expect(!wakeToOn.preWillPowerOff && !wakeToOn.preWillSleep && wakeToOn.preWillPowerOn &&
		       !wakeToOn.postDidPowerOff && wakeToOn.postDidWake && wakeToOn.postDidPowerOn,
		       "plan_fb_power_events(0->2) emits WillPowerOn + DidWake(1) + DidPowerOn");

		const auto clamped = plan_fb_power_events(0u, 9u);
		expect(clamped.preWillPowerOn && clamped.postDidWake && clamped.postDidPowerOn,
		       "plan_fb_power_events clamps states > 2 to active wake");
		const auto clampedNoop = plan_fb_power_events(2u, 5u);
		expect(!clampedNoop.preWillPowerOff && !clampedNoop.postDidWake && !clampedNoop.postDidPowerOn,
		       "plan_fb_power_events treats 2 -> >2 as unchanged active state");
	}

	{
		// Non-DSC secondary DP 10bpc HDR10 bandwidth gating (built-in siblings + CoreDisplay validation).
		// HBR3 4-lane uncompressed payload = 25.92 Gbps -> 10bpc ceiling = 864 MHz, 8bpc ceiling ~ 1076.77 MHz.
		constexpr uint64_t kHbr3BwBps = 25920000000ULL;
		constexpr uint64_t kHbr3Hdr10MaxClkHz = kHbr3BwBps / 30ULL; // 864,000,000 Hz
		constexpr uint64_t k4k120ClkHz = 1075804800ULL;
		constexpr uint64_t k4k60ClkHz  = 533250000ULL;

		ModeTable tbl {};
		tbl.allowBuiltinHdr10 = true;
		tbl.allowScaledModes = true;
		tbl.maxBuiltinHdr10PixelClockHz = kHbr3Hdr10MaxClkHz;
		tbl.consoleWidth = 3840u;
		tbl.consoleHeight = 2160u;
		tbl.consoleRowBytes = 3840u * 4u;
		tbl.list.count = 2u;
		tbl.list.modes[0].modeId = 1u;
		tbl.list.modes[0].timing = {
			k4k60ClkHz, 3840u, 2160u, 160u, 62u, 48u, 32u, 3u, 5u,
			true, false, false, true, rdna4edidmodes::SourceDisplayId
		};
		tbl.list.modes[1].modeId = 2u;
		tbl.list.modes[1].timing = {
			k4k120ClkHz, 3840u, 2160u, 160u, 82u, 48u, 32u, 3u, 5u,
			true, false, false, false, rdna4edidmodes::SourceDisplayId
		};

		// Only 4K@60Hz (533.25 MHz <= 864 MHz) gets a built-in HDR10 sibling; 4K@120Hz (1075.8 MHz) does not.
		expect_u("non-DSC HBR3 displayModeCount publishes 2 SDR + 1 reachable HDR10 sibling",
		         static_cast<uint32_t>(displayModeCount(tbl)), 3u);
		int32_t ids[8] {};
		const size_t nIds = copyDisplayModeIds(tbl, ids, 8u);
		expect_u("non-DSC HBR3 copyDisplayModeIds count matches displayModeCount",
		         static_cast<uint32_t>(nIds), 3u);
		expect(modeForId(tbl, static_cast<int32_t>(builtinHdr10SiblingId(1u)), nullptr) &&
		       modeIsHdr10(tbl, static_cast<int32_t>(builtinHdr10SiblingId(1u))),
		       "4K@60Hz built-in HDR10 sibling remains reachable under HBR3 10bpc cap");
		expect(!modeForId(tbl, static_cast<int32_t>(builtinHdr10SiblingId(2u)), nullptr) &&
		       !modeIsHdr10(tbl, static_cast<int32_t>(builtinHdr10SiblingId(2u))),
		       "4K@120Hz built-in HDR10 sibling is pruned when pixel clock exceeds non-DSC 10bpc cap");
		BuiltinTimingWireInfo sdr120Wire {};
		expect(builtinTimingWireInfoForMode(tbl, 2, 10u, 8u, 10u, true, true, &sdr120Wire) &&
		       sdr120Wire.numLinks == 2u && sdr120Wire.color.dynamicRange == 0x0001u,
		       "4K@120Hz SDR base mode retains numLinks=2 and SDR wire color info");

		DetailedTimingValidationCaps vcaps {};
		vcaps.maxPixelClockHz        = 1076769690ULL;
		vcaps.maxApertureBytes       = 256ULL << 20;
		vcaps.consoleWidth           = 3840u;
		vcaps.consoleHeight          = 2160u;
		vcaps.consoleRowBytes        = 3840u * 4u;
		vcaps.supportedPixelEncoding = 0x0001u;
		vcaps.supportedBpc           = 0x0002u | 0x0004u;
		vcaps.supportedColorimetry   = kRangeColorimetrySdrBase | 0x0100u;
		vcaps.supportedDynamicRange  = 0x0001u | 0x0002u;
		vcaps.allow30Bit             = true;
		vcaps.dscSupported           = false;
		vcaps.allowScaledModes       = true;
		vcaps.maxNonDscBandwidthBps  = kHbr3BwBps;

		DetailedTimingCandidate c120 {};
		c120.modeId                = 0x80003129u;
		c120.horizontalScaled      = 5120u;
		c120.verticalScaled        = 2880u;
		c120.pixelClockHz          = k4k120ClkHz;
		c120.hActive               = 3840u; c120.hBlank = 160u; c120.hSyncOffset = 48u; c120.hSyncWidth = 32u;
		c120.vActive               = 2160u; c120.vBlank = 82u;  c120.vSyncOffset = 3u;  c120.vSyncWidth = 5u;
		c120.hSyncConfig           = 1u;    c120.vSyncConfig = 0u;
		c120.pixelEncoding         = 0x0001u;
		c120.bitsPerColorComponent = 0x0004u;
		c120.colorimetry           = 0x0100u;
		c120.dynamicRange          = 0x0002u;

		InstalledMode outIm {};
		expect(!validateDetailedTimingCandidate(c120, vcaps, &outIm),
		       "non-DSC HBR3 rejects 4K@120Hz 10bpc HDR10 (32.27 Gbps > 25.92 Gbps)");

		DetailedTimingCandidate c120Sdr = c120;
		c120Sdr.dynamicRange = 0x0001u;
		c120Sdr.colorimetry  = 0x0001u;
		expect(validateDetailedTimingCandidate(c120Sdr, vcaps, &outIm) && !outIm.isHdr10(),
		       "non-DSC HBR3 still accepts 4K@120Hz SDR (25.82 Gbps <= 25.92 Gbps)");

		DetailedTimingCandidate c60Hdr = c120;
		c60Hdr.modeId       = 0x80003141u;
		c60Hdr.pixelClockHz = k4k60ClkHz;
		expect(validateDetailedTimingCandidate(c60Hdr, vcaps, &outIm) && outIm.isHdr10(),
		       "non-DSC HBR3 accepts 4K@60Hz 10bpc HDR10 (16.00 Gbps <= 25.92 Gbps)");

		vcaps.dscSupported = true;
		expect(validateDetailedTimingCandidate(c120, vcaps, &outIm) && outIm.isHdr10(),
		       "DSC-capable link preserves 4K@120Hz 10bpc HDR10 validation");
	}

	// PM domain overrides, 'pwrs'/'spwr', DarkWake & Hibernate/Boot handoff,
	// strictly validated 'dsdp', additive 'vrrs'/'fsrt'/'txni'/'tgst', CLUT/gamma no-ops,
	// and HDR10 depth 0/1 + 4K@160Hz DSC HDR10 preservation.
	{
		// PM domain state mappings.
		expect_u("max_capability_for_domain_state(0) == 0",
		         max_capability_for_domain_state(0u), kPmStateOff);
		expect_u("max_capability_for_domain_state(kPmFlagPowerOn) == 2",
		         max_capability_for_domain_state(kPmFlagPowerOn), kPmStateOn);
		expect_u("max_capability_for_domain_state(kPmFlagPowerOn|kPmFlagDoze) == 1",
		         max_capability_for_domain_state(kPmFlagPowerOn | kPmFlagDoze), kPmStateDoze);

		expect_u("initial_power_state_for_domain_state off -> 0",
		         initial_power_state_for_domain_state(0u, false), kPmStateOff);
		expect_u("initial_power_state_for_domain_state on -> 2",
		         initial_power_state_for_domain_state(kPmFlagPowerOn, false), kPmStateOn);
		expect_u("initial_power_state_for_domain_state DarkWake -> 1 (doze)",
		         initial_power_state_for_domain_state(kPmFlagPowerOn, true), kPmStateDoze);
		expect_u("initial_power_state_for_domain_state kPmFlagDoze -> 1",
		         initial_power_state_for_domain_state(kPmFlagPowerOn | kPmFlagDoze, false), kPmStateDoze);

		expect_u("power_state_for_domain_state off -> 0 regardless of current state",
		         power_state_for_domain_state(0u, 2u, false), kPmStateOff);
		expect_u("power_state_for_domain_state preserves doze (1) when awake",
		         power_state_for_domain_state(kPmFlagPowerOn, 1u, false), kPmStateDoze);
		expect_u("power_state_for_domain_state promotes stale 0 -> 2 when domain turns on",
		         power_state_for_domain_state(kPmFlagPowerOn, 0u, false), kPmStateOn);
		expect_u("power_state_for_domain_state clamps DarkWake to 1",
		         power_state_for_domain_state(kPmFlagPowerOn, 2u, true), kPmStateDoze);
		expect_u("power_state_for_domain_state clamps out-of-range >2 to 2",
		         power_state_for_domain_state(kPmFlagPowerOn, 9u, false), kPmStateOn);

		// 'spwr' classification and WSAA Defer auto-clear rules on power transitions.
		expect(classify_system_power_attr(0ull) == SystemPowerAttrAction::ShutdownQuiesce &&
		       classify_system_power_attr(kSysPowerMsgWillPowerOff) == SystemPowerAttrAction::ShutdownQuiesce &&
		       classify_system_power_attr(kSysPowerMsgWillRestart) == SystemPowerAttrAction::ShutdownQuiesce,
		       "spwr 0 / WillPowerOff / WillRestart classify as ShutdownQuiesce");
		expect(classify_system_power_attr(kSysPowerMsgWillSleep) == SystemPowerAttrAction::SleepQuiesce,
		       "spwr WillSleep classifies as SleepQuiesce");
		expect(classify_system_power_attr(1ull) == SystemPowerAttrAction::WakeResume &&
		       classify_system_power_attr(kSysPowerMsgHasPoweredOn) == SystemPowerAttrAction::WakeResume,
		       "spwr 1 / HasPoweredOn classify as WakeResume");
		expect(classify_system_power_attr(0x12345678ull) == SystemPowerAttrAction::ForwardBase,
		       "unknown spwr code forwards to base class");

		expect(wsaa_defer_should_clear_on_power_attr(kFbAttrPowerState, 0ull) &&
		       wsaa_defer_should_clear_on_power_attr(kFbAttrPower, 0ull) &&
		       wsaa_defer_should_clear_on_power_attr(kFbAttrSystemPower, kSysPowerMsgWillPowerOff) &&
		       wsaa_defer_should_clear_on_power_attr(kFbAttrSystemPower, kSysPowerMsgWillSleep),
		       "WSAA Defer clears on powr/pwrs=0 and spwr shutdown/sleep");
		expect(!wsaa_defer_should_clear_on_power_attr(kFbAttrPowerState, 2ull) &&
		       !wsaa_defer_should_clear_on_power_attr(kFbAttrPower, 1ull) &&
		       !wsaa_defer_should_clear_on_power_attr(kFbAttrSystemPower, kSysPowerMsgHasPoweredOn),
		       "WSAA Defer is not spuriously cleared on active/wake power attributes");

		// DarkWake / Hibernate / startup-handoff boot state.
		expect(!is_hibernate_resuming(kHibernateStateInactive) &&
		       !is_hibernate_resuming(kHibernateStateHibernating) &&
		       is_hibernate_resuming(kHibernateStateWaking),
		       "is_hibernate_resuming matches kHibernateStateWaking (2) only");
		expect_u("resolve_boot_gray_value defaults black theme to 0x0",
		         resolve_boot_gray_value(false, 0x123456u, true), kBootGrayBlackTheme);
		expect_u("resolve_boot_gray_value defaults light theme to 0xbfbfbf",
		         resolve_boot_gray_value(false, 0x123456u, false), kBootGrayLightTheme);
		expect_u("resolve_boot_gray_value preserves explicit platform gray",
		         resolve_boot_gray_value(true, 0x00102030u, true), 0x00102030u);

		const HibernateBootState hbsBoot = classify_hibernate_boot_state(
		    kHibernateStateWaking, 0x01u, true, true, true, 0xe0000000ull, true, false, 0u, true);
		expect(hbsBoot.hibernateState == kHibernateStateWaking && hbsBoot.efiGfxStatus == 0x01u &&
		       hbsBoot.previewActive && hbsBoot.darkWake && hbsBoot.hasStartupTiming &&
		       hbsBoot.publishGrayValue && hbsBoot.grayValue == kBootGrayBlackTheme,
		       "classify_hibernate_boot_state captures hibernate, DarkWake, startup-timing, and gray value");
		const HibernateBootState hbsHeadless = classify_hibernate_boot_state(
		    0u, 0u, false, false, false, 0ull, false, false, 0u, true);
		expect(!hbsHeadless.publishGrayValue,
		       "headless / non-console framebuffer does not publish AAPL,gray-value");

		// Strictly validated/bounded 'dsdp' SDP ingestion.
		SdpPacketRecord sdpRec {};
		uint8_t validSdp[kSdpTotalBytes] {};
		validSdp[0] = 0x00u; validSdp[1] = kSdpTypeDpVsc; validSdp[2] = 0x05u; validSdp[3] = 0x13u;
		validSdp[4] = 0xAAu;
		expect(validate_sdp_packet(validSdp, sizeof(validSdp), &sdpRec) &&
		       sdpRec.valid && sdpRec.packetType == kSdpTypeDpVsc && sdpRec.payloadLen == 32u &&
		       sdpRec.bytes[4] == 0xAAu,
		       "validate_sdp_packet accepts bounded 36-byte DP VSC SDP");

		uint8_t hdrSdp[30] {};
		hdrSdp[0] = 0x00u; hdrSdp[1] = kSdpTypeHdrDrm; hdrSdp[2] = 0x01u; hdrSdp[3] = 26u;
		expect(validate_sdp_packet(hdrSdp, sizeof(hdrSdp), &sdpRec) &&
		       sdpRec.valid && sdpRec.packetType == kSdpTypeHdrDrm && sdpRec.payloadLen == 26u,
		       "validate_sdp_packet accepts compact 30-byte HDR DRM SDP");

		uint8_t badTypeSdp[16] { 0x00u, 0xFEu, 0x01u, 0x02u };
		uint8_t zeroHdrSdp[16] {};
		uint8_t bigSdp[40] { 0x00u, kSdpTypeAvi, 0x02u, 0x0Du };
		expect(!validate_sdp_packet(nullptr, 36u, &sdpRec) &&
		       !validate_sdp_packet(validSdp, 3u, &sdpRec) &&
		       !validate_sdp_packet(bigSdp, sizeof(bigSdp), &sdpRec) &&
		       !validate_sdp_packet(badTypeSdp, sizeof(badTypeSdp), &sdpRec) &&
		       !validate_sdp_packet(zeroHdrSdp, sizeof(zeroHdrSdp), &sdpRec),
		       "validate_sdp_packet rejects null, undersized, oversized, unknown-type, and zero-header SDPs");

		const uint64_t dsdpEncoded = encode_dsdp_attr_value(true, kSdpTypeDpVsc, 7u);
		expect((dsdpEncoded & 1ull) == 1ull && ((dsdpEncoded >> 8u) & 0xFFull) == kSdpTypeDpVsc &&
		       ((dsdpEncoded >> 16u) & 0xFFFFull) == 7ull,
		       "encode_dsdp_attr_value packs valid, type, and ingest count");

		// Additive 'vrrs', 'fsrt', 'txni', 'tgst', and triage formatter.
		expect_u("encode_vrrs_state reports 0 when VRR unsupported",
		         static_cast<uint32_t>(encode_vrrs_state(true, true, false, true, true, false)), 0u);
		expect_u("encode_vrrs_state encodes supported|osEnabled|active without FAMS2",
		         static_cast<uint32_t>(encode_vrrs_state(true, true, true, true, true, false)),
		         kVrrsBitSupported | kVrrsBitOsEnabled | kVrrsBitActive);
		expect_u("encode_vrrs_state exposes FAMS2 diagnostic bit cleanly",
		         static_cast<uint32_t>(encode_vrrs_state(true, true, true, false, false, true)),
		         kVrrsBitSupported | kVrrsBitFams2Armed);

		const uint64_t fsrt = encode_fsrt_rate_info(48u, 160u, 160u, true);
		expect(fsrt_min_hz(fsrt) == 48u && fsrt_max_hz(fsrt) == 160u &&
		       fsrt_nominal_hz(fsrt) == 160u && fsrt_active(fsrt),
		       "encode_fsrt_rate_info round-trips min/max/nominal/active");
		expect(!fsrt_active(encode_fsrt_rate_info(48u, 144u, 60u, false)),
		       "encode_fsrt_rate_info clears active bit when VRR inactive");

		const uint64_t txni = encode_txni_info(1u, 1u, true, false, true, true, false, true, true, true, 42ull);
		expect((txni & 0xFu) == 1u && ((txni >> 4u) & 0xFu) == 1u &&
		       ((txni >> 8u) & 0xFFu) == (0x01u | 0x04u | 0x08u | 0x20u | 0x40u | 0x80u) &&
		       ((txni >> 16u) & 0xFFFFu) == 42u,
		       "encode_txni_info encodes otg, depth, status flags, and mode generation");

		PrimaryFbTriageData td {};
		td.gpuIndex = 0u;
		td.activeOtg = 2u;
		td.powerState = 2u;
		td.wsaaState = 0x11u;
		td.currentMode = 0x80003001u;
		td.currentDepth = 1;
		td.flags = kTriageFlagConnected | kTriageFlagHdrActive | kTriageFlagDscOn | kTriageFlagPipeArmed;
		td.vblCount = 12345ull;
		td.modeGeneration = 9ull;
		const uint64_t tgstWord = encode_triage_state_word(td);
		expect((tgstWord & 0xFu) == 2u && ((tgstWord >> 4u) & 0x3u) == 2u &&
		       ((tgstWord >> 6u) & 0x1Fu) == 0x11u &&
		       ((tgstWord >> 16u) & 0xFFFFu) == td.flags,
		       "encode_triage_state_word encodes otg, powerState, wsaaState, and flags");

		char triageBuf[128] {};
		const size_t tLen = format_triage_summary(td, triageBuf, sizeof(triageBuf));
		expect(tLen > 0u && tLen < sizeof(triageBuf) &&
		       std::strstr(triageBuf, "otg=2") != nullptr &&
		       std::strstr(triageBuf, "mode=0x80003001") != nullptr &&
		       std::strstr(triageBuf, "vbl=12345") != nullptr,
		       "format_triage_summary formats bounded diagnostic string");
		char tinyBuf[12] {};
		const size_t tinyLen = format_triage_summary(td, tinyBuf, sizeof(tinyBuf));
		expect(tinyLen == 11u && tinyBuf[11] == '\0',
		       "format_triage_summary truncates safely with NUL termination on tiny buffers");

		// CLUT direct-color no-op and gamma armed+HDR10 no-op.
		expect(clut_should_noop_direct_color(32u, 0) && clut_should_noop_direct_color(32u, 1) &&
		       !clut_should_noop_direct_color(8u, 2),
		       "clut_should_noop_direct_color returns true on 32-bit direct-color modes");
		expect(gamma_should_noop_success(true, 0x11u, true) &&
		       !gamma_should_noop_success(false, 0x11u, true) &&
		       gamma_should_noop_success(false, 0x12u, false),
		       "gamma_should_noop_success handles armed+HDR10 and WSAA Defer cleanly");

		// Explicit invariant checks: hdr10_preconditions_met stays depth 0/1,
		// and 4K@160Hz DSC HDR10 validates cleanly without Native/Default flags.
		rdna4edidmodes::CtaColorCaps ctaHdr10 { true, 0x05u, 0x01u, 0x60u, 0x60u, 0x04u };
		expect(hdr10_preconditions_met(true, ctaHdr10, 10u, 0, true) &&
		       hdr10_preconditions_met(true, ctaHdr10, 10u, 1, true) &&
		       !hdr10_preconditions_met(true, ctaHdr10, 10u, 2, true),
		       "hdr10_preconditions_met preserves depth 0/1 invariant");

		const auto t4k160 = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u);
		DetailedTimingValidationCaps dsc160Caps {};
		dsc160Caps.maxPixelClockHz        = 2720000000ULL;
		dsc160Caps.maxApertureBytes       = kMaxFullBarConsoleApertureBytes;
		dsc160Caps.consoleWidth           = 3840u;
		dsc160Caps.consoleHeight          = 2160u;
		dsc160Caps.consoleRowBytes        = 3840u * 4u;
		dsc160Caps.supportedPixelEncoding = 0x0001u;
		dsc160Caps.supportedBpc           = 0x0002u | 0x0004u;
		dsc160Caps.supportedColorimetry   = kRangeColorimetrySdrBase | 0x0100u;
		dsc160Caps.supportedDynamicRange  = 0x0001u | 0x0002u;
		dsc160Caps.allow30Bit             = true;
		dsc160Caps.dscSupported           = true;
		dsc160Caps.allowScaledModes       = true;
		DetailedTimingCandidate c4k160Hdr {};
		c4k160Hdr.modeId                = 0x80003160u;
		c4k160Hdr.pixelClockHz          = t4k160.pixelClockHz;
		c4k160Hdr.hActive               = t4k160.width;
		c4k160Hdr.hBlank                = t4k160.hBlank;
		c4k160Hdr.hSyncOffset           = t4k160.hSyncOffset;
		c4k160Hdr.hSyncWidth            = t4k160.hSyncWidth;
		c4k160Hdr.vActive               = t4k160.height;
		c4k160Hdr.vBlank                = t4k160.vBlank;
		c4k160Hdr.vSyncOffset           = t4k160.vSyncOffset;
		c4k160Hdr.vSyncWidth            = t4k160.vSyncWidth;
		c4k160Hdr.pixelEncoding         = 0x0001u;
		c4k160Hdr.bitsPerColorComponent = 0x0004u;
		c4k160Hdr.colorimetry           = 0x0100u;
		c4k160Hdr.dynamicRange          = 0x0002u;
		InstalledMode im160Hdr {};
		ModeTable tbl160 {};
		buildModeTable(nullptr, 0u, 3840u, 2160u, 3840u * 4u, &tbl160, 2720000000ULL,
		               false, false, true, kMaxFullBarConsoleApertureBytes);
		ModeInfoSummary mi160Hdr {};
		expect(validateDetailedTimingCandidate(c4k160Hdr, dsc160Caps, &im160Hdr) &&
		       im160Hdr.isHdr10() && upsertInstalledMode(tbl160, im160Hdr) &&
		       modeInfoForId(tbl160, static_cast<int32_t>(im160Hdr.modeId), &mi160Hdr, true) &&
		       (mi160Hdr.flags & 0x02000000u) == 0u && (mi160Hdr.flags & 0x4u) == 0u,
		       "4K@160Hz DSC HDR10 remains valid and selectable without Native/Default flags");
	}

	std::printf("primary_fb_test: %d checks, %d failed\n", gRun, gFail);
	return gFail ? 1 : 0;
}
