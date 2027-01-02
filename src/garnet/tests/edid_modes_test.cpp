// edid_modes_test.cpp — Host tests for EDID 1.4 / CTA-861 / DisplayID mode extraction.
#include <cstdint>
#include <cstring>
#include <cstdio>

#include "dcn/edid_modes_pure.h"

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

void write_dtd(uint8_t *dtd, uint32_t pixClockKhz, uint32_t hActive, uint32_t hBlank,
               uint32_t hSyncOff, uint32_t hSyncW, uint32_t vActive, uint32_t vBlank,
               uint32_t vSyncOff, uint32_t vSyncW, bool hPos, bool vPos) {
	const uint16_t clk10 = static_cast<uint16_t>(pixClockKhz / 10u);
	dtd[0] = static_cast<uint8_t>(clk10 & 0xffu);
	dtd[1] = static_cast<uint8_t>((clk10 >> 8) & 0xffu);
	dtd[2] = static_cast<uint8_t>(hActive & 0xffu);
	dtd[3] = static_cast<uint8_t>(hBlank & 0xffu);
	dtd[4] = static_cast<uint8_t>(((hActive >> 8) << 4) | ((hBlank >> 8) & 0xfu));
	dtd[5] = static_cast<uint8_t>(vActive & 0xffu);
	dtd[6] = static_cast<uint8_t>(vBlank & 0xffu);
	dtd[7] = static_cast<uint8_t>(((vActive >> 8) << 4) | ((vBlank >> 8) & 0xfu));
	dtd[8] = static_cast<uint8_t>(hSyncOff & 0xffu);
	dtd[9] = static_cast<uint8_t>(hSyncW & 0xffu);
	dtd[10] = static_cast<uint8_t>(((vSyncOff & 0xfu) << 4) | (vSyncW & 0xfu));
	dtd[11] = static_cast<uint8_t>((((hSyncOff >> 8) & 0x3u) << 6) |
	                               (((hSyncW >> 8) & 0x3u) << 4) |
	                               (((vSyncOff >> 4) & 0x3u) << 2) |
	                               ((vSyncW >> 4) & 0x3u));
	dtd[17] = static_cast<uint8_t>(0x18u | (vPos ? 0x04u : 0u) | (hPos ? 0x02u : 0u));
}

void make_base_edid(uint8_t edid[256], uint8_t extCount) {
	std::memset(edid, 0, 256);
	static constexpr uint8_t kHdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	std::memcpy(edid, kHdr, 8);
	edid[18] = 1;
	edid[19] = 4;
	// DTD #0: 2560x1440@60 (241.5 MHz, 2720x1481)
	write_dtd(edid + 54, 241500u, 2560u, 160u, 48u, 32u, 1440u, 41u, 3u, 5u, true, false);
	// DTD #1: 1920x1080@60 (148.5 MHz, 2200x1125)
	write_dtd(edid + 72, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 4u, 5u, true, true);
	edid[126] = extCount;
	fix_checksum(edid);
}

bool contains_mode(const rdna4edidmodes::ModeList &list, uint32_t w, uint32_t h) {
	for (size_t i = 0u; i < list.count; ++i) {
		if (list.modes[i].timing.width == w && list.modes[i].timing.height == h) return true;
	}
	return false;
}

}  // namespace

// One DisplayID data block in an EDID extension, parsed back into timings.
static size_t parse_one_displayid(uint8_t version, uint8_t tag, uint8_t rev,
                                  const uint8_t *body, uint8_t bytes,
                                  rdna4edidmodes::DetailedTiming *out, size_t maxOut) {
	uint8_t ext[128] {};
	ext[0] = 0x70u;
	ext[1] = version;
	ext[2] = static_cast<uint8_t>(bytes + 3u);
	ext[5] = tag;
	ext[6] = rev;
	ext[7] = bytes;
	std::memcpy(ext + 8, body, bytes);
	uint32_t sum = 0u;
	for (size_t i = 1u; i < 8u + bytes; ++i) sum += ext[i];
	ext[8u + bytes] = static_cast<uint8_t>(0u - sum);
	sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += ext[i];
	ext[127] = static_cast<uint8_t>(0u - sum);
	return rdna4edidmodes::parseDisplayIdBlock(ext, out, maxOut);
}

// Descriptor layouts as decoded by edid-decode (parse-displayid-block.cpp).
static void test_displayid_descriptor_layouts() {
	rdna4edidmodes::DetailedTiming t[4] {};

	// Type II: 2560x1440, hfp/hsync in the high/low nibble, likewise vfp/vsync.
	const uint8_t type2[11] = { 0x55u, 0x5Eu, 0x00u, 0x08u, 0x3Fu, 0x27u, 0x53u, 0x9Fu, 0x05u, 40u, 0x24u };
	expect_u("Type II count", parse_one_displayid(0x13u, 0x04u, 0u, type2, 11u, t, 4u), 1u);
	expect_u("Type II width", t[0].width, 2560u);
	expect_u("Type II hblank", t[0].hBlank, 160u);
	expect_u("Type II hfront", t[0].hSyncOffset, 48u);
	expect_u("Type II hsync", t[0].hSyncWidth, 32u);
	expect_u("Type II vfront", t[0].vSyncOffset, 3u);
	expect_u("Type II vsync", t[0].vSyncWidth, 5u);

	// Type VI: bit 7 of the width word is hsync polarity (not interlace) and bit 6 of the third
	// byte adds 3 size bytes. 5120x2880, the second descriptor 17 bytes long.
	const uint8_t type6[14 + 17 + 14] = {
		0xF9u, 0x50u, 0x8Eu, 0xFFu, 0x93u, 0x3Fu, 0x0Bu, 79u, 7u, 0u, 31u, 81u, 7u, 0x07u,
		0xF9u, 0x50u, 0x4Eu, 0xFFu, 0x13u, 0x3Fu, 0x0Bu, 79u, 7u, 0u, 31u, 81u, 7u, 0x07u, 0u, 0u, 0u,
		0xF9u, 0x50u, 0x0Eu, 0xFFu, 0x13u, 0x3Fu, 0x0Bu, 79u, 7u, 0u, 31u, 81u, 7u, 0x87u, // interlaced
	};
	expect_u("Type VI count", parse_one_displayid(0x13u, 0x13u, 0u, type6, sizeof(type6), t, 4u), 2u);
	expect_u("Type VI width", t[0].width, 5120u);
	expect_u("Type VI height", t[0].height, 2880u);
	expect_u("Type VI clock", t[0].pixelClockHz, 938234000ULL);
	expect_u("Type VI hblank", t[0].hBlank, 80u);
	expect_u("Type VI hfront", t[0].hSyncOffset, 8u);
	expect_u("Type VI hsync", t[0].hSyncWidth, 32u);
	expect_u("Type VI vblank", t[0].vBlank, 82u);
	expect_u("Type VI vfront", t[0].vSyncOffset, 8u);
	expect_u("Type VI vsync", t[0].vSyncWidth, 8u);
	expect(t[0].hPositive && !t[0].vPositive && t[0].preferred, "Type VI polarity and preferred bits");
	expect(!t[1].preferred && t[1].width == 5120u, "Type VI 17-byte descriptor keeps the stride");

	// Type V: a reserved byte precedes the active size.
	const uint8_t type5[7] = { 0x00u, 0x00u, 0xFFu, 0x09u, 0x9Fu, 0x05u, 59u };
	expect_u("Type V count", parse_one_displayid(0x13u, 0x11u, 0u, type5, 7u, t, 4u), 1u);
	expect_u("Type V width", t[0].width, 2560u);
	expect_u("Type V height", t[0].height, 1440u);
	expect_u("Type V refresh", (t[0].refreshMilliHz() + 500u) / 1000u, 60u);

	// Type X, 7-byte CVT-RB3 descriptor: 300 Hz (bits 9:8 in byte 6), delta-hblank 2 -> 96 px,
	// 1 x 35 us extra vblank. The second has YCbCr 4:2:0 (bit 7) set, which is not stereo.
	const uint8_t type10[14] = {
		0x03u, 0x7Fu, 0x07u, 0x37u, 0x04u, 0x2Bu, 0x29u,
		0x82u, 0x7Fu, 0x07u, 0x37u, 0x04u, 59u, 0x00u,
	};
	expect_u("Type X count", parse_one_displayid(0x20u, 0x2Au, 0x10u, type10, 14u, t, 4u), 2u);
	expect_u("Type X RB3 hblank", t[0].hBlank, 96u);
	expect_u("Type X RB3 refresh", (t[0].refreshMilliHz() + 500u) / 1000u, 300u);
	const auto plain = rdna4edidmodes::makeCvtRbTiming(1920u, 1080u, 300u, false, 16u, 35u);
	expect_u("RB2 vertical back porch is 6 lines", plain.vBlank - plain.vSyncOffset - plain.vSyncWidth, 6u);
	expect_u("RB2 vertical sync is 8 lines", plain.vSyncWidth, 8u);
	const auto rb2 = rdna4edidmodes::makeCvtRb2Timing(4096u, 2160u, 60u);
	expect_u("RB2 4096x2160@60 vtotal matches DMT 0x57", static_cast<uint32_t>(rb2.vTotal()), 2222u);
	expect_u("RB2 4096x2160@60 vfront matches DMT 0x57", rb2.vSyncOffset, 48u);
	const auto rb1 = rdna4edidmodes::makeCvtRbTiming(1920u, 1200u, 60u, true);
	expect_u("RB1 vfront", rb1.vSyncOffset, 3u);
	expect_u("RB1 16:10 vsync", rb1.vSyncWidth, 6u);
	const struct { uint16_t id; uint32_t w, h, hTotal, vTotal, hz; } dmt[] = {
		{ 0x44u, 1920u, 1200u, 2080u, 1235u, 59950u }, { 0x45u, 1920u, 1200u, 2592u, 1245u, 59885u },
		{ 0x4cu, 2560u, 1600u, 2720u, 1646u, 59972u }, { 0x4du, 2560u, 1600u, 3504u, 1658u, 59987u },
		{ 0x57u, 4096u, 2160u, 4176u, 2222u, 60000u }, { 0x58u, 4096u, 2160u, 4176u, 2222u, 59940u },
	};
	for (const auto &d : dmt) {
		rdna4edidmodes::DetailedTiming dt {};
		expect(rdna4edidmodes::dmtTiming(d.id, dt), "DMT id known");
		expect(dt.width == d.w && dt.height == d.h && dt.hTotal() == d.hTotal && dt.vTotal() == d.vTotal,
		       "DMT geometry matches the VESA table");
		expect(dt.refreshMilliHz() / 10u == d.hz / 10u, "DMT refresh matches the VESA table");
	}
	expect_u("Type X RB3 vblank", t[0].vBlank, plain.vBlank);
	expect_u("Type X 4:2:0 entry refresh", (t[1].refreshMilliHz() + 500u) / 1000u, 60u);

	// Every DisplayID 1.x revision is read, not only 1.2 and 1.3.
	const uint8_t type1[20] = { 0x01u, 0xE7u, 0x00u, 0x80u, 0xFFu, 0x09u, 0x4Fu, 0x00u, 0x07u, 0x80u,
	                            0x1Fu, 0x00u, 0x3Fu, 0x0Bu, 0x51u, 0x00u, 0x07u, 0x00u, 0x07u, 0x00u };
	expect_u("DisplayID 1.0", parse_one_displayid(0x10u, 0x03u, 0u, type1, 20u, t, 4u), 1u);
	expect_u("DisplayID 1.1", parse_one_displayid(0x11u, 0x03u, 0u, type1, 20u, t, 4u), 1u);
}

int main() {
	test_displayid_descriptor_layouts();
	// CTA-861 8K and DCI 4Kp100 timings (values as listed by Linux drm_edid.c and edid-decode).
	{
		struct Row { uint8_t vic; uint32_t hb, hfp, vb, vfp, htotal, vtotal, hz; };
		static const Row rows[] = {
			{ 195u, 3120u, 2352u, 80u, 16u, 10800u, 4400u, 25u },
			{ 196u, 1320u,  552u, 80u, 16u,  9000u, 4400u, 30u },
			{ 198u, 3120u, 2352u, 80u, 16u, 10800u, 4400u, 50u },
			{ 199u, 1320u,  552u, 80u, 16u,  9000u, 4400u, 60u },
			{ 218u, 1184u,  800u, 90u,  8u,  5280u, 2250u, 100u },
		};
		for (const Row &r : rows) {
			rdna4edidmodes::DetailedTiming t {};
			expect(rdna4edidmodes::ctaVicTiming(r.vic, t), "8K / DCI 4K VIC is known");
			expect_u("hBlank", t.hBlank, r.hb);
			expect_u("hSyncOffset", t.hSyncOffset, r.hfp);
			expect_u("vBlank", t.vBlank, r.vb);
			expect_u("vSyncOffset", t.vSyncOffset, r.vfp);
			expect_u("pixel clock = htotal * vtotal * refresh", t.pixelClockHz,
			         static_cast<uint64_t>(r.htotal) * r.vtotal * r.hz);
			expect_u("htotal", t.width + t.hBlank, r.htotal);
			expect_u("vtotal", t.height + t.vBlank, r.vtotal);
		}
	}

	// Null / short / corrupt EDID falls back cleanly to console geometry.
	{
		rdna4edidmodes::ModeList list {};
		const size_t n = rdna4edidmodes::build(nullptr, 0u, 2560u, 1440u, 10240u, list);
		expect_u("null EDID yields single console fallback mode", n, 1u);
		expect_u("fallback mode width", list.modes[0].timing.width, 2560u);
		expect_u("fallback mode height", list.modes[0].timing.height, 1440u);
		expect_u("fallback refresh1616 == 60Hz", list.modes[0].timing.refresh1616(), 60u << 16);
	}

	// Corrupt checksum fails baseBlockValid and triggers console fallback.
	{
		uint8_t bad[256] {};
		make_base_edid(bad, 0u);
		bad[127] ^= 0x01u;
		expect(!rdna4edidmodes::baseBlockValid(bad), "bad checksum rejected");
		rdna4edidmodes::ModeList list {};
		const size_t n = rdna4edidmodes::build(bad, 128u, 1920u, 1080u, 7680u, list);
		expect_u("bad checksum falls back to console mode", n, 1u);
		expect_u("bad checksum fallback width", list.modes[0].timing.width, 1920u);
	}

	// Base EDID 1.4 DTDs + CTA-861 DTD extraction + console bounds enforcement.
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		edid[128] = 0x02u;
		edid[129] = 0x03u;
		edid[130] = 4u;  // DTD start
		// CTA DTD #0: 1280x720@60 (fits inside 2560x1440 console)
		write_dtd(edid + 132, 74250u, 1280u, 370u, 110u, 40u, 720u, 30u, 5u, 5u, true, true);
		// CTA DTD #1: 3840x2160@60 (exceeds 2560x1440 console -> filtered out)
		write_dtd(edid + 150, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		fix_checksum(edid + 128);

		rdna4edidmodes::ModeList list {};
		const size_t n = rdna4edidmodes::build(edid, 256u, 2560u, 1440u, 10240u, list);
		expect_u("EDID + CTA yields 3 bounded DTD modes", n, 3u);
		expect(contains_mode(list, 2560u, 1440u), "contains 2560x1440 preferred DTD");
		expect(contains_mode(list, 1920u, 1080u), "contains 1920x1080 base DTD #1");
		expect(contains_mode(list, 1280u, 720u), "contains 1280x720 CTA DTD");
		expect(!contains_mode(list, 3840u, 2160u), "3840x2160 exceeding console bounds filtered out");
		expect(list.modes[0].timing.preferred, "first DTD marked preferred");
		expect_u("2560x1440 hActive", list.modes[0].timing.width, 2560u);
		expect_u("2560x1440 hBlank", list.modes[0].timing.hBlank, 160u);
		expect(list.modes[0].timing.hPositive && !list.modes[0].timing.vPositive,
		       "2560x1440 sync polarities preserved");
	}

	// DisplayID 1.2/1.3 extension block Type I detailed timing (1440x900@60).
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		uint8_t *did = edid + 128;
		did[0] = 0x70u;  // DisplayID extension tag
		did[1] = 0x12u;  // version 1.2
		did[2] = 23u;    // payload bytes (end = 5 + 23 = 28)
		did[3] = 0x00u;  // display product type
		did[4] = 0x00u;  // extension count
		// Data block: Type I timing (tag=0x03, rev=0, len=20)
		did[5] = 0x03u;
		did[6] = 0x00u;
		did[7] = 20u;
		uint8_t *t = did + 8;
		const uint32_t clkMinus1 = 10649u;  // 106.50 MHz
		t[0] = static_cast<uint8_t>(clkMinus1 & 0xffu);
		t[1] = static_cast<uint8_t>((clkMinus1 >> 8) & 0xffu);
		t[2] = static_cast<uint8_t>((clkMinus1 >> 16) & 0xffu);
		t[3] = 0x80u;  // preferred
		auto put16m1 = [](uint8_t *p, uint16_t v) {
			const uint16_t m = static_cast<uint16_t>(v - 1u);
			p[0] = static_cast<uint8_t>(m & 0xffu);
			p[1] = static_cast<uint8_t>(m >> 8);
		};
		put16m1(t + 4, 1440u);   // hActive
		put16m1(t + 6, 464u);    // hBlank
		put16m1(t + 8, 80u);     // hSyncOffset (+hPol in bit 15)
		t[9] |= 0x80u;
		put16m1(t + 10, 152u);   // hSyncWidth
		put16m1(t + 12, 900u);   // vActive
		put16m1(t + 14, 34u);    // vBlank
		put16m1(t + 16, 3u);     // vSyncOffset
		put16m1(t + 18, 6u);     // vSyncWidth
		// Inner DisplayID checksum at did[28] covering did[1..27] (so sum(did[1..28]) == 0 mod 256)
		uint32_t inner = 0u;
		for (size_t i = 1u; i < 28u; ++i) inner += did[i];
		did[28] = static_cast<uint8_t>(0u - inner);
		fix_checksum(did);

		rdna4edidmodes::ModeList list {};
		(void)rdna4edidmodes::build(edid, 256u, 2560u, 1440u, 10240u, list);
		expect(contains_mode(list, 1440u, 900u), "DisplayID Type I detailed timing extracted");
	}

	// DisplayID 2.0 extension block with Type VII rev 2 (3840x2160@160Hz, 1408 MHz high-refresh profile) + zero padding.
	{
		uint8_t did[128] {};
		did[0] = 0x70u; // DisplayID extension tag
		did[1] = 0x20u; // version 2.0
		did[2] = 0x79u; // 121 payload bytes (end = 126, zero-padded to end!)
		did[3] = 0x05u;
		did[4] = 0x00u;
		// Type VII timing (tag=0x22, rev=0x02, len=20) — 3840x2160@160Hz, 1408 MHz CVT-RB2 descriptor
		static constexpr uint8_t kType7[23] = {
			0x22u, 0x02u, 0x14u,
			0xffu, 0x7bu, 0x15u, 0x04u,
			0xffu, 0x0eu, 0x9fu, 0x00u,
			0x2fu, 0x80u, 0x1fu, 0x00u,
			0x6fu, 0x08u, 0x27u, 0x00u,
			0x02u, 0x00u, 0x04u, 0x00u,
		};
		memcpy(did + 5, kType7, sizeof(kType7));
		uint32_t inner = 0u;
		for (size_t i = 1u; i < 126u; ++i) inner += did[i];
		did[126] = static_cast<uint8_t>(0u - inner);
		fix_checksum(did);

		rdna4edidmodes::DetailedTiming out[4] {};
		const size_t n = rdna4edidmodes::parseDisplayIdBlock(did, out, 4u);
		expect_u("DisplayID 2.0 zero-padded block extracts 1 timing", n, 1u);
		expect_u("DisplayID 2.0 4K width", out[0].width, 3840u);
		expect_u("DisplayID 2.0 4K height", out[0].height, 2160u);
		expect_u("DisplayID 2.0 4K@160Hz exact mHz", out[0].refreshMilliHz(), 160000u);
		expect(out[0].pixelClockHz == 1408000000ULL, "DisplayID 2.0 1408 MHz pixel clock");
	}

	// Exhaustive 256-value EDID byte 20 color bit depth decode + malformed fallbacks.
	{
		expect_u("edidMaxBpc null -> 8", rdna4edidmodes::edidMaxBpc(nullptr, 0u), 8u);
		uint8_t base[128] {};
		base[0] = 0x00u;
		for (size_t i = 1u; i <= 6u; ++i) base[i] = 0xffu;
		base[7] = 0x00u;
		base[20] = 0x80u | (3u << 4);
		expect_u("edidMaxBpc short buffer -> 8", rdna4edidmodes::edidMaxBpc(base, 127u), 8u);
		base[127] = 0x55u; // bad checksum
		expect_u("edidMaxBpc bad checksum -> 8", rdna4edidmodes::edidMaxBpc(base, 128u), 8u);

		static constexpr uint8_t kExpectedDigital[8] = { 8u, 6u, 8u, 10u, 12u, 14u, 16u, 8u };
		for (uint32_t v = 0u; v < 256u; ++v) {
			base[20] = static_cast<uint8_t>(v);
			fix_checksum(base);
			const uint8_t want = ((v & 0x80u) == 0u) ? 8u : kExpectedDigital[(v >> 4) & 7u];
			const uint8_t got = rdna4edidmodes::edidMaxBpc(base, 128u);
			expect(got == want, "edidMaxBpc matches EDID 1.4 byte 20 spec for every byte value");
		}

		// CTA-861 HDMI 1.4 VSDB (OUI 0x000C03) Deep Color fallback when EDID byte 20 depth is undefined (0).
		uint8_t hdmiEdid[256] {};
		hdmiEdid[0] = 0x00u;
		for (size_t i = 1u; i <= 6u; ++i) hdmiEdid[i] = 0xffu;
		hdmiEdid[7] = 0x00u;
		hdmiEdid[20] = 0x80u; // Digital, color bit depth undefined (common on HDMI sinks)
		hdmiEdid[126] = 1u;
		fix_checksum(hdmiEdid);
		uint8_t *cta = hdmiEdid + 128u;
		cta[0] = 0x02u;
		cta[1] = 0x03u;
		cta[2] = 12u; // dtdStart = 4 + (1 + 7)
		// HDMI 1.4 VSDB: tag=3, len=7, OUI=0x000C03 (LE: 03 0C 00), PA=10 00, byte 6 = DC flags, byte 7 = max TMDS
		cta[4] = (3u << 5) | 7u;
		cta[5] = 0x03u; cta[6] = 0x0Cu; cta[7] = 0x00u;
		cta[8] = 0x10u; cta[9] = 0x00u;
		cta[10] = 0x10u; // DC_30bit (10 bpc)
		cta[11] = 68u;   // 340 MHz
		fix_checksum(cta);
		expect_u("HDMI VSDB DC_30bit yields 10 bpc when byte 20 depth is undefined",
		         rdna4edidmodes::edidMaxBpc(hdmiEdid, sizeof(hdmiEdid)), 10u);

		cta[10] = 0x30u; // DC_30bit | DC_36bit (12 bpc)
		fix_checksum(cta);
		expect_u("HDMI VSDB DC_36bit yields 12 bpc",
		         rdna4edidmodes::edidMaxBpc(hdmiEdid, sizeof(hdmiEdid)), 12u);

		cta[10] = 0x70u; // DC_48bit (16 bpc)
		fix_checksum(cta);
		expect_u("HDMI VSDB DC_48bit yields 16 bpc",
		         rdna4edidmodes::edidMaxBpc(hdmiEdid, sizeof(hdmiEdid)), 16u);

		// Analog base input ignores CTA HDMI VSDB Deep Color flags.
		hdmiEdid[20] = 0x00u;
		fix_checksum(hdmiEdid);
		expect_u("analog EDID ignores HDMI VSDB Deep Color",
		         rdna4edidmodes::edidMaxBpc(hdmiEdid, sizeof(hdmiEdid)), 8u);
	}

	// CTA-861 extended data blocks 0x05 (Colorimetry) and 0x06 (HDR Static Metadata).
	{
		rdna4edidmodes::CtaColorCaps caps {};
		rdna4edidmodes::parseCtaColorCaps(nullptr, 0u, &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u && caps.smdMask == 0u, "null EDID yields zero CTA color caps");

		uint8_t edid[256] {};
		edid[0] = 0x00u;
		for (size_t i = 1u; i <= 6u; ++i) edid[i] = 0xffu;
		edid[7] = 0x00u;
		edid[126] = 1u;
		fix_checksum(edid);

		// 1-block EDID only -> zero caps.
		rdna4edidmodes::parseCtaColorCaps(edid, 128u, &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u, "base-only EDID yields zero CTA color caps");

		// Valid CTA block with 0x05 (BT2020_RGB + BT2020_YCC = 0xc0) and 6-byte 0x06 (PQ + Type1 + lum).
		uint8_t *cta = edid + 128u;
		cta[0] = 0x02u;
		cta[1] = 0x03u;
		size_t p = 4u;
		// Colorimetry DB: tag=7, len=3, ext=0x05, flags=0xc0 (BT2020RGB|BT2020YCC), md=0x00
		cta[p++] = 0xe3u; cta[p++] = 0x05u; cta[p++] = 0xc0u; cta[p++] = 0x00u;
		// HDR Static Metadata DB: tag=7, len=6, ext=0x06, eotf=0x05 (SDR|PQ), smd=0x01, lum=0x60/0x60/0x04
		cta[p++] = 0xe6u; cta[p++] = 0x06u; cta[p++] = 0x05u; cta[p++] = 0x01u;
		cta[p++] = 0x60u; cta[p++] = 0x60u; cta[p++] = 0x04u;
		cta[2] = static_cast<uint8_t>(p);
		fix_checksum(cta);

		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(caps.bt2020rgb, "CTA 0x05 byte2 bit7 sets bt2020rgb");
		expect_u("CTA 0x06 eotfMask", caps.eotfMask, 0x05u);
		expect_u("CTA 0x06 smdMask", caps.smdMask, 0x01u);
		expect_u("CTA 0x06 maxLum", caps.maxLum, 0x60u);
		expect_u("CTA 0x06 maxFall", caps.maxFall, 0x60u);
		expect_u("CTA 0x06 minLum", caps.minLum, 0x04u);

		// Bad CTA checksum must be rejected fail-closed.
		cta[127] ^= 0x01u;
		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u && caps.smdMask == 0u, "bad CTA checksum yields zero caps");

		// BT2020_YCC only (0x40) without BT2020_RGB + minimal 3-byte HDR DB (no optional lum bytes).
		memset(cta, 0, 128u);
		cta[0] = 0x02u;
		cta[1] = 0x03u;
		p = 4u;
		cta[p++] = 0xe3u; cta[p++] = 0x05u; cta[p++] = 0x40u; cta[p++] = 0x00u;
		cta[p++] = 0xe3u; cta[p++] = 0x06u; cta[p++] = 0x04u; cta[p++] = 0x01u;
		cta[2] = static_cast<uint8_t>(p);
		fix_checksum(cta);
		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(!caps.bt2020rgb, "BT2020_YCC without BT2020_RGB keeps bt2020rgb false");
		expect_u("minimal 3B CTA 0x06 eotfMask", caps.eotfMask, 0x04u);
		expect_u("minimal 3B CTA 0x06 smdMask", caps.smdMask, 0x01u);
		expect_u("minimal 3B CTA 0x06 optional lum stay 0", caps.maxLum | caps.maxFall | caps.minLum, 0u);

		// Truncated data block (declares len overflowing dtdStart) stops cleanly without OOB read.
		cta[2] = 7u; // cuts mid-block
		fix_checksum(cta);
		rdna4edidmodes::parseCtaColorCaps(edid, sizeof(edid), &caps);
		expect(!caps.bt2020rgb && caps.eotfMask == 0u, "truncated CTA block fails closed safely");
	}

	// K-P1-8: Malformed EDID DTDs with zero sync width or sync overflowing blanking are rejected.
	{
		uint8_t dtd[18] {};
		rdna4edidmodes::DetailedTiming out {};

		// Zero hSyncW rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 88u, 0u, 1080u, 45u, 4u, 5u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with hSyncW==0 rejected");

		// Zero vSyncW rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 4u, 0u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with vSyncW==0 rejected");

		// hSyncOff + hSyncW > hBlank rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 250u, 44u, 1080u, 45u, 4u, 5u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with hSyncOff+hSyncW > hBlank rejected");

		// vSyncOff + vSyncW > vBlank rejected
		write_dtd(dtd, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 42u, 5u, true, true);
		expect(!rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD with vSyncOff+vSyncW > vBlank rejected");

		// Exact boundary hSyncOff + hSyncW == hBlank && vSyncOff + vSyncW == vBlank accepted
		write_dtd(dtd, 148500u, 1920u, 280u, 236u, 44u, 1080u, 45u, 40u, 5u, true, true);
		expect(rdna4edidmodes::parseDtd(dtd, true, out), "K-P1-8: DTD at exact sync==blank boundary accepted");
	}

	// K-P1-5: Uncapped build() keeps 4K and ultrawide modes even when boot console is 1024x768.
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		edid[128] = 0x02u; edid[129] = 0x03u; edid[130] = 4u;
		write_dtd(edid + 132, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		write_dtd(edid + 150, 319750u, 3440u, 160u, 48u, 32u, 1440u, 41u, 3u, 10u, true, false);
		fix_checksum(edid + 128);

		rdna4edidmodes::ModeList uncapped {};
		(void)rdna4edidmodes::build(edid, 256u, 1024u, 768u, 4096u, uncapped,
		                            rdna4edidmodes::MaxPixelClockHz, false, false, /*capToFramebuffer=*/false);
		expect(contains_mode(uncapped, 3840u, 2160u) && contains_mode(uncapped, 3440u, 1440u) &&
		       contains_mode(uncapped, 2560u, 1440u),
		       "K-P1-5: capToFramebuffer=false retains 4K, 3440x1440, and 2560x1440 on 1024x768 console");
	}

	// DisplayID 1.2 Type I rev=1 (4K@160) + 0xFD 255 kHz saturation sentinel (0xFF/0xFF).
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		// Base DTD 0: 3840x2160@60
		write_dtd(edid + 54, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		// Descriptor 1: 0xFD range limits with v=48..160Hz, h=255..255kHz (saturated 0xFF/0xFF), maxPclk=1400MHz
		uint8_t *fd = edid + 72;
		std::memset(fd, 0, 18);
		fd[3] = 0xFDu; fd[4] = 0x00u; fd[5] = 48u; fd[6] = 160u;
		fd[7] = 0xFFu; fd[8] = 0xFFu; fd[9] = 140u; fd[10] = 0x01u;
		fix_checksum(edid);

		// Block 1: DisplayID v1.2 (0x70 0x12) with Type I (tag=0x03) rev=1 3840x2160@160Hz (1380.21MHz)
		uint8_t *did = edid + 128;
		did[0] = 0x70u; did[1] = 0x12u; did[2] = 23u; did[3] = 0x03u; did[4] = 0x00u;
		did[5] = 0x03u; did[6] = 0x01u; did[7] = 20u; // tag=0x03, rev=1, 20 bytes
		uint8_t *e = did + 8;
		const uint32_t pclkU = 138021u - 1u; // 1380.21 MHz in 10 kHz units
		e[0] = static_cast<uint8_t>(pclkU & 0xFFu);
		e[1] = static_cast<uint8_t>((pclkU >> 8) & 0xFFu);
		e[2] = static_cast<uint8_t>((pclkU >> 16) & 0xFFu);
		e[3] = 0x84u; // preferred, progressive
		const uint16_t ha = 3840u - 1u, hb = 90u - 1u, hso = 48u - 1u, hsw = 32u - 1u;
		const uint16_t va = 2160u - 1u, vb = 35u - 1u, vso = 3u - 1u, vsw = 5u - 1u;
		e[4] = static_cast<uint8_t>(ha); e[5] = static_cast<uint8_t>(ha >> 8);
		e[6] = static_cast<uint8_t>(hb); e[7] = static_cast<uint8_t>(hb >> 8);
		e[8] = static_cast<uint8_t>(hso); e[9] = static_cast<uint8_t>((hso >> 8) | 0x80u);
		e[10] = static_cast<uint8_t>(hsw); e[11] = static_cast<uint8_t>(hsw >> 8);
		e[12] = static_cast<uint8_t>(va); e[13] = static_cast<uint8_t>(va >> 8);
		e[14] = static_cast<uint8_t>(vb); e[15] = static_cast<uint8_t>(vb >> 8);
		e[16] = static_cast<uint8_t>(vso); e[17] = static_cast<uint8_t>(vso >> 8);
		e[18] = static_cast<uint8_t>(vsw); e[19] = static_cast<uint8_t>(vsw >> 8);
		uint32_t didSum = 0u;
		for (size_t i = 1u; i < 5u + 23u; ++i) didSum += did[i];
		did[5u + 23u] = static_cast<uint8_t>((256u - (didSum & 0xFFu)) & 0xFFu);
		fix_checksum(did);

		rdna4edidmodes::ModeList ml {};
		(void)rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 15360u, ml,
		                            1500000000ULL, /*sameSizeOnly=*/true, /*synthesizeRefreshSteps=*/true);
		expect(ml.limits.valid && ml.limits.maxHHz == 0u,
		       "0xFD 0xFF/0xFF saturated H-rate does not cap 4K at 255 kHz");
		bool has160 = false, has120 = false;
		for (size_t i = 0u; i < ml.count; ++i) {
			const uint32_t hz = (ml.modes[i].timing.refreshMilliHz() + 500u) / 1000u;
			if (ml.modes[i].timing.width == 3840u && hz == 160u &&
			    ml.modes[i].timing.source == rdna4edidmodes::SourceDisplayId) has160 = true;
			if (ml.modes[i].timing.width == 3840u && hz == 120u) has120 = true;
		}
		expect(has160, "DisplayID v1.2 Type I rev=1 3840x2160@160Hz parsed directly");
		expect(has120, "synthesized 3840x2160@120Hz admitted when 0xFD H-rate is saturated 0xFF");
	}

	// 11. DisplayID 2.0 Type X (0x2A) CVT-RB1/RB2/RB3 formula timings, Type VIII (0x23) DMT,
	// Type IX (0x24) formula, rev >= 3 & unknown sub-block tolerance, options mono+stereo (0x40),
	// 0xFD d[8]==0xFF maxH saturation with d[7]!=0xFF, >600 MHz CVT-RB2 synthesis, and no-0xFD synthesis.
	{
		uint8_t edid[256] {};
		make_base_edid(edid, 1u);
		write_dtd(edid + 54, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		// 0xFD with d[7]=30 (minH != 0xFF), d[8]=0xFF (maxH saturated), d[9]=60 (legacy 600 MHz cap).
		uint8_t *fd = edid + 72;
		fd[0] = 0; fd[1] = 0; fd[2] = 0; fd[3] = 0xFD; fd[4] = 0x00;
		fd[5] = 48; fd[6] = 240; fd[7] = 30; fd[8] = 0xFF; fd[9] = 60; fd[10] = 0x0A;
		fix_checksum(edid);

		uint8_t *did = edid + 128;
		did[0] = 0x70;
		did[1] = 0x21; // DisplayID 2.1 (>= 0x20)
		// Sub-blocks:
		//  (a) Unknown vendor block (tag 0x7F, len 4) -> must skip cleanly without aborting!
		//  (b) Type X (0x2A), revision byte 0x10 (bits 6:4 = 1: 7-byte descriptors): 3840x2160@144Hz CVT-RB2 (alg=1) + 2560x1440@240Hz RB2
		//  (c) Type IX (0x24) rev=0 (6-byte descriptors): 3840x2160@120Hz RB2 (alg=1)
		//  (d) Type VIII (0x23) rev=0 (1-byte DMT code): 0x52 (1920x1080@60)
		//  (e) Type VII (0x22) rev=4 (>2, tolerated!) with 2 entries:
		//      entry 0: options=0x40 (mono+stereo progressive) -> 3840x2160@240Hz MUST BE ACCEPTED
		//      entry 1: options=0x20 (stereo-only) -> 3840x2160@200Hz MUST BE REJECTED
		size_t pos = 5u;
		// (a) Unknown block
		did[pos++] = 0x7Fu; did[pos++] = 0x00u; did[pos++] = 4u;
		did[pos++] = 0x11u; did[pos++] = 0x22u; did[pos++] = 0x33u; did[pos++] = 0x44u;
		// (b) Type X (0x2A), revision bits 6:4 = 1 -> 7B entries (2 entries = 14B)
		did[pos++] = 0x2Au; did[pos++] = 0x10u; did[pos++] = 14u;
		// Entry 0: 3840x2160@144Hz CVT-RB2 (alg=1 -> opt=0x01)
		did[pos++] = 0x01u;
		did[pos++] = static_cast<uint8_t>((3840u - 1u) & 0xFFu);
		did[pos++] = static_cast<uint8_t>((3840u - 1u) >> 8);
		did[pos++] = static_cast<uint8_t>((2160u - 1u) & 0xFFu);
		did[pos++] = static_cast<uint8_t>((2160u - 1u) >> 8);
		did[pos++] = 144u - 1u;
		did[pos++] = 0u; // 7th byte: refresh bits 9:8 and CVT-RB3 adjustments
		// Entry 1: 2560x1440@240Hz CVT-RB2 (alg=1)
		did[pos++] = 0x01u;
		did[pos++] = static_cast<uint8_t>((2560u - 1u) & 0xFFu);
		did[pos++] = static_cast<uint8_t>((2560u - 1u) >> 8);
		did[pos++] = static_cast<uint8_t>((1440u - 1u) & 0xFFu);
		did[pos++] = static_cast<uint8_t>((1440u - 1u) >> 8);
		did[pos++] = 240u - 1u;
		did[pos++] = 0u;
		// (c) Type IX (0x24), rev=0 -> 6B entry: 3840x2160@120Hz CVT-RB2
		did[pos++] = 0x24u; did[pos++] = 0x00u; did[pos++] = 6u;
		did[pos++] = 0x01u;
		did[pos++] = static_cast<uint8_t>((3840u - 1u) & 0xFFu);
		did[pos++] = static_cast<uint8_t>((3840u - 1u) >> 8);
		did[pos++] = static_cast<uint8_t>((2160u - 1u) & 0xFFu);
		did[pos++] = static_cast<uint8_t>((2160u - 1u) >> 8);
		did[pos++] = 120u - 1u;
		// (d) Type VIII (0x23), rev=0 (1B DMT code): 0x52 = 1920x1080@60
		did[pos++] = 0x23u; did[pos++] = 0x00u; did[pos++] = 1u;
		did[pos++] = 0x52u;
		// (e) Type VII (0x22), rev=4 (>2, tolerated), 2 x 20B entries
		did[pos++] = 0x22u; did[pos++] = 0x04u; did[pos++] = 40u;
		auto writeDid2Type7 = [&](uint8_t *e, uint64_t pclkHz, uint8_t opts, uint16_t ha, uint16_t hb,
		                          uint16_t hso, uint16_t hsw, uint16_t va, uint16_t vb, uint16_t vso, uint16_t vsw) {
			const uint32_t pc = static_cast<uint32_t>(pclkHz / 1000ULL) - 1u;
			e[0] = static_cast<uint8_t>(pc); e[1] = static_cast<uint8_t>(pc >> 8); e[2] = static_cast<uint8_t>(pc >> 16);
			e[3] = opts;
			e[4] = static_cast<uint8_t>(ha - 1u); e[5] = static_cast<uint8_t>((ha - 1u) >> 8);
			e[6] = static_cast<uint8_t>(hb - 1u); e[7] = static_cast<uint8_t>((hb - 1u) >> 8);
			e[8] = static_cast<uint8_t>(hso - 1u); e[9] = static_cast<uint8_t>(((hso - 1u) >> 8) | 0x80u);
			e[10] = static_cast<uint8_t>(hsw - 1u); e[11] = static_cast<uint8_t>((hsw - 1u) >> 8);
			e[12] = static_cast<uint8_t>(va - 1u); e[13] = static_cast<uint8_t>((va - 1u) >> 8);
			e[14] = static_cast<uint8_t>(vb - 1u); e[15] = static_cast<uint8_t>((vb - 1u) >> 8);
			e[16] = static_cast<uint8_t>(vso - 1u); e[17] = static_cast<uint8_t>((vso - 1u) >> 8);
			e[18] = static_cast<uint8_t>(vsw - 1u); e[19] = static_cast<uint8_t>((vsw - 1u) >> 8);
		};
		// Entry 0: 3840x2160@240Hz, options=0x40 (mono+stereo progressive) -> accepted!
		writeDid2Type7(did + pos, 2124000000ULL, 0x40u, 3840u, 80u, 8u, 32u, 2160u, 98u, 12u, 8u);
		pos += 20u;
		// Entry 1: 3840x2160@200Hz, options=0x20 (stereo-only) -> rejected!
		writeDid2Type7(did + pos, 1770000000ULL, 0x20u, 3840u, 80u, 8u, 32u, 2160u, 98u, 12u, 8u);
		pos += 20u;

		did[2] = static_cast<uint8_t>(pos - 5u);
		did[3] = 0x03u;
		did[4] = 0x00u;
		uint32_t didSum = 0u;
		for (size_t i = 1u; i < pos; ++i) didSum += did[i];
		did[pos] = static_cast<uint8_t>((256u - (didSum & 0xFFu)) & 0xFFu);
		fix_checksum(did);

		rdna4edidmodes::ModeList ml {};
		(void)rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 15360u, ml,
		                            2500000000ULL, /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/true);
		expect(ml.limits.valid && ml.limits.maxHHz == 0u,
		       "0xFD d[7]=30 + d[8]=0xFF treated as saturated maxHHz==0");
		bool has4k144 = false, has4k120 = false, has4k240 = false, has4k200 = false;
		bool has1440p240 = false, has1080p60 = false, has4k165Synth = false;
		for (size_t i = 0u; i < ml.count; ++i) {
			const auto &tm = ml.modes[i].timing;
			const uint32_t hz = (tm.refreshMilliHz() + 500u) / 1000u;
			if (tm.width == 3840u && tm.height == 2160u && hz == 144u) has4k144 = true;
			if (tm.width == 3840u && tm.height == 2160u && hz == 120u) has4k120 = true;
			if (tm.width == 3840u && tm.height == 2160u && hz == 240u &&
			    tm.source == rdna4edidmodes::SourceDisplayId) has4k240 = true;
			if (tm.width == 3840u && tm.height == 2160u && hz == 200u &&
			    tm.source == rdna4edidmodes::SourceDisplayId) has4k200 = true;
			if (tm.width == 2560u && tm.height == 1440u && hz == 240u) has1440p240 = true;
			if (tm.width == 1920u && tm.height == 1080u && hz == 60u) has1080p60 = true;
			if (tm.width == 3840u && tm.height == 2160u && hz == 165u) has4k165Synth = true;
		}
		expect(has4k144, "DisplayID 2.0 Type X (0x2A) rev=1 3840x2160@144Hz CVT-RB2 decoded after unknown block");
		expect(has1440p240, "DisplayID 2.0 Type X (0x2A) 2560x1440@240Hz CVT-RB2 decoded");
		expect(has4k120, "DisplayID 2.0 Type IX (0x24) 3840x2160@120Hz CVT-RB2 decoded");
		expect(has1080p60, "DisplayID 2.0 Type VIII (0x23) DMT 0x52 1920x1080@60Hz decoded");
		expect(has4k240, "DisplayID 2.0 Type VII rev=4 mono+stereo (0x40) 3840x2160@240Hz accepted");
		expect(!has4k200, "DisplayID 2.0 Type VII stereo-only (0x20) 3840x2160@200Hz rejected");
		expect(has4k165Synth, "CVT-RB2 >600 MHz synthesis (4K@165Hz) not clamped by legacy 600 MHz 0xFD");

		// Also verify CVT-RB2 synthesis works even when Base Block 0 omits 0xFD entirely!
		std::memset(edid + 72, 0, 18);
		edid[72 + 3] = 0x10u; // dummy descriptor instead of 0xFD
		fix_checksum(edid);
		rdna4edidmodes::ModeList mlNoFd {};
		(void)rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 15360u, mlNoFd,
		                            2500000000ULL, /*sameSizeOnly=*/true, /*synthesizeRefreshSteps=*/true);
		bool hasNoFd165 = false;
		for (size_t i = 0u; i < mlNoFd.count; ++i) {
			const uint32_t hz = (mlNoFd.modes[i].timing.refreshMilliHz() + 500u) / 1000u;
			if (mlNoFd.modes[i].timing.width == 3840u && hz == 165u) hasNoFd165 = true;
		}
		expect(!mlNoFd.limits.valid && hasNoFd165,
		       "CVT-RB2 synthesis emits intermediate >60Hz steps even when Base Block 0 omits 0xFD");
	}

	// 12. DisplayID 1.x Types II (0x04), III (0x05), V (0x11), VI (0x13) + HF-EEODB (0x78) 6-block EDID + CTA VIC 118.
	{
		uint8_t edid[768] {}; // 6 blocks (base + 5 extensions via HF-EEODB)
		make_base_edid(edid, 1u); // legacy ext count = 1, overridden to 5 by HF-EEODB in block 1!
		write_dtd(edid + 54, 533250u, 3840u, 160u, 48u, 32u, 2160u, 62u, 3u, 5u, true, false);
		fix_checksum(edid);

		// Block 1: CTA-861 with HF-EEODB (ext tag 0x78 -> 5 extension blocks) + VIC 118 (4K@120)
		uint8_t *b1 = edid + 128;
		b1[0] = 0x02; b1[1] = 0x03; b1[2] = 10u; b1[3] = 0x00;
		b1[4] = (7u << 5) | 2u; b1[5] = 0x78u; b1[6] = 5u; // HF-EEODB: 5 extension blocks (6 total)
		b1[7] = (2u << 5) | 2u; b1[8] = 118u; b1[9] = 63u; // CTA VIC 118 (4K@120), VIC 63 (1080p@120)
		fix_checksum(b1);

		// Blocks 2..4: valid empty CTA blocks
		for (size_t blk = 2u; blk <= 4u; ++blk) {
			uint8_t *b = edid + blk * 128u;
			b[0] = 0x02; b[1] = 0x03; b[2] = 4u; b[3] = 0x00;
			fix_checksum(b);
		}
		// Block 5 (6th block, index 5 — only reachable with MaxBlocks >= 6 & HF-EEODB!):
		// DisplayID 1.3 with Type III (0x05) 3840x2160@120Hz RB2 + Type V (0x11) 2560x1440@144Hz RB2.
		uint8_t *b5 = edid + 5u * 128u;
		b5[0] = 0x70; b5[1] = 0x13;
		size_t p = 5u;
		// Type III (0x05): 3 bytes: opt (alg=2 RB2 -> bits[6:4]=2 -> 0x20, aspect=4 16:9 -> 0x04), (hActive/8)-1, vFreq-1 (bits[6:0])
		b5[p++] = 0x05u; b5[p++] = 0x00u; b5[p++] = 3u;
		b5[p++] = 0x24u; // RB2 (2<<4) | 16:9 (4)
		b5[p++] = static_cast<uint8_t>((1920u / 8u) - 1u); // 1920x1080
		b5[p++] = 100u - 1u; // 100 Hz (bit 7 = 0 progressive)
		// Type V (0x11): 7 bytes: opt=0 (progressive RB2), reserved, ha-1(2B), va-1(2B), vFreq-1(1B)
		b5[p++] = 0x11u; b5[p++] = 0x00u; b5[p++] = 7u;
		b5[p++] = 0x00u; b5[p++] = 0x00u;
		b5[p++] = static_cast<uint8_t>((2560u - 1u) & 0xFFu); b5[p++] = static_cast<uint8_t>((2560u - 1u) >> 8);
		b5[p++] = static_cast<uint8_t>((1440u - 1u) & 0xFFu); b5[p++] = static_cast<uint8_t>((1440u - 1u) >> 8);
		b5[p++] = 165u - 1u;
		b5[2] = static_cast<uint8_t>(p - 5u);
		b5[3] = 0x03u;
		b5[4] = 0x00u;
		uint32_t s5 = 0u;
		for (size_t i = 1u; i < p; ++i) s5 += b5[i];
		b5[p] = static_cast<uint8_t>((256u - (s5 & 0xFFu)) & 0xFFu);
		fix_checksum(b5);

		expect(rdna4edidmodes::readExtensions(edid, sizeof(edid)) == 6u,
		       "HF-EEODB (0x78) raises readExtensions block count to 6");
		rdna4edidmodes::ModeList ml {};
		(void)rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 15360u, ml,
		                            2500000000ULL, /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/false);
		bool hasVic118 = false, hasVic63 = false, hasType3 = false, hasType5 = false;
		for (size_t i = 0u; i < ml.count; ++i) {
			const auto &tm = ml.modes[i].timing;
			const uint32_t hz = (tm.refreshMilliHz() + 500u) / 1000u;
			if (tm.width == 3840u && tm.height == 2160u && hz == 120u) hasVic118 = true;
			if (tm.width == 1920u && tm.height == 1080u && hz == 120u) hasVic63 = true;
			if (tm.width == 1920u && tm.height == 1080u && hz == 100u) hasType3 = true;
			if (tm.width == 2560u && tm.height == 1440u && hz == 165u) hasType5 = true;
		}
		expect(hasVic118, "CTA-861-H VIC 118 (3840x2160@120Hz) parsed");
		expect(hasVic63, "CTA-861-H VIC 63 (1920x1080@120Hz) parsed");
		expect(hasType3, "DisplayID 1.x Type III (0x05) 1920x1080@100Hz in HF-EEODB block 5 parsed");
		expect(hasType5, "DisplayID 1.x Type V (0x11) 2560x1440@165Hz in HF-EEODB block 5 parsed");
	}

	// CTA-861 Video Data Block with >16 SVDs must not truncate trailing high-refresh VICs.
	{
		uint8_t edid[256] {};
		edid[0] = 0x00; edid[1] = 0xFF; edid[2] = 0xFF; edid[3] = 0xFF;
		edid[4] = 0xFF; edid[5] = 0xFF; edid[6] = 0xFF; edid[7] = 0x00;
		edid[18] = 1; edid[19] = 4; edid[20] = 0xA5;
		edid[126] = 1;
		// Base DTD 0: 3840x2160@60
		uint8_t *d = edid + 54;
		d[0] = static_cast<uint8_t>(53325u & 0xFFu); d[1] = static_cast<uint8_t>(53325u >> 8);
		d[2] = static_cast<uint8_t>(3840u & 0xFFu); d[3] = static_cast<uint8_t>(160u & 0xFFu);
		d[4] = static_cast<uint8_t>(((3840u >> 8) << 4) | (160u >> 8));
		d[5] = static_cast<uint8_t>(2160u & 0xFFu); d[6] = static_cast<uint8_t>(62u & 0xFFu);
		d[7] = static_cast<uint8_t>(((2160u >> 8) << 4) | (62u >> 8));
		d[8] = 48u; d[9] = 32u; d[10] = static_cast<uint8_t>((3u << 4) | 5u);
		d[17] = 0x1Au;
		fix_checksum(edid);

		// 24 distinct CTA SVDs with high-refresh 4K VICs (117 = 4K@100, 118 = 4K@120) placed at slots 22 & 23 (>16).
		static constexpr uint8_t kVics[24] = {
			1u, 2u, 3u, 4u, 16u, 17u, 18u, 19u,
			31u, 32u, 33u, 34u, 60u, 61u, 62u, 63u,
			64u, 93u, 94u, 95u, 96u, 97u, 117u, 118u
		};
		uint8_t *cta = edid + 128;
		cta[0] = 0x02; cta[1] = 0x03; cta[2] = static_cast<uint8_t>(4u + 1u + sizeof(kVics)); cta[3] = 0x00;
		cta[4] = static_cast<uint8_t>((2u << 5) | sizeof(kVics));
		for (size_t i = 0u; i < sizeof(kVics); ++i) cta[5u + i] = kVics[i];
		fix_checksum(cta);

		rdna4edidmodes::ModeList ml {};
		(void)rdna4edidmodes::build(edid, sizeof(edid), 3840u, 2160u, 15360u, ml,
		                            2500000000ULL, /*sameSizeOnly=*/false, /*synthesizeRefreshSteps=*/false);
		bool has4k100 = false, has4k120 = false;
		for (size_t i = 0u; i < ml.count; ++i) {
			const auto &tm = ml.modes[i].timing;
			const uint32_t hz = (tm.refreshMilliHz() + 500u) / 1000u;
			if (tm.width == 3840u && tm.height == 2160u && hz == 100u) has4k100 = true;
			if (tm.width == 3840u && tm.height == 2160u && hz == 120u) has4k120 = true;
		}
		expect(has4k100 && has4k120,
		       "CTA-861 VDB with >16 SVDs preserves trailing 4K@100 (VIC 117) and 4K@120 (VIC 118)");
	}

	// Multi-block HF-EEODB (3-block, 4-block, 8-block / 1024 B) reader + segment pointer 0x30 NACK/wrap fallback + 8K VICs.
	{
		// Build a valid 8-block (1024 B) HF-EEODB EDID:
		//   Block 0: Base EDID (extCount=1; HF-EEODB overrides to 7 extensions = 8 blocks total)
		//   Block 1: CTA-861 with HF-EEODB (tag 7, ext 0x78, override=7)
		//   Block 2: CTA-861 with 3840x2160@160Hz DTD (CVT-RB2, pclk=1456.00 MHz -> DisplayID/DTD test)
		//            Wait: 18-byte DTD max pixel clock is 655.35 MHz, so place 3840x2160@60 DTD in Block 2,
		//            8K60 (VIC 199) in Block 3 CTA VDB, and 3840x2160@160Hz in Block 7 DisplayID Type VII!
		uint8_t edid8[1024] {};
		edid8[0] = 0x00; edid8[1] = 0xFF; edid8[2] = 0xFF; edid8[3] = 0xFF;
		edid8[4] = 0xFF; edid8[5] = 0xFF; edid8[6] = 0xFF; edid8[7] = 0x00;
		edid8[18] = 1; edid8[19] = 4; edid8[20] = 0xA5; // Digital 10bpc
		edid8[126] = 1; // Legacy extCount=1 (overridden by HF-EEODB=7)
		write_dtd(edid8 + 54, 148500u, 1920u, 280u, 88u, 44u, 1080u, 45u, 4u, 5u, true, true);
		fix_checksum(edid8);

		// Block 1: CTA with HF-EEODB declaring 7 extension blocks (8 blocks total = 1024 B).
		uint8_t *b1 = edid8 + 128u;
		b1[0] = 0x02u; b1[1] = 0x03u; b1[2] = 7u; b1[3] = 0x00u;
		b1[4] = 0xE2u; b1[5] = 0x78u; b1[6] = 7u; // HF-EEODB: 7 extension blocks
		fix_checksum(b1);

		// Block 2: CTA with 2560x1440@120Hz DTD (497.75 MHz)
		uint8_t *b2 = edid8 + 256u;
		b2[0] = 0x02u; b2[1] = 0x03u; b2[2] = 4u; b2[3] = 0x00u;
		write_dtd(b2 + 4, 497750u, 2560u, 160u, 48u, 32u, 1440u, 85u, 3u, 5u, true, false);
		fix_checksum(b2);

		// Block 3: CTA with HDMI 2.1 8K60 VIC 199 (7680x4320@60Hz) and 4K48 VIC 114
		uint8_t *b3 = edid8 + 384u;
		b3[0] = 0x02u; b3[1] = 0x03u; b3[2] = 7u; b3[3] = 0x00u;
		b3[4] = static_cast<uint8_t>((2u << 5) | 2u); // Video DB, len 2
		b3[5] = 199u; // 7680x4320@60
		b3[6] = 114u; // 3840x2160@48
		fix_checksum(b3);

		// Blocks 4..6: valid empty CTA blocks
		for (size_t blk = 4u; blk <= 6u; ++blk) {
			uint8_t *bx = edid8 + blk * 128u;
			bx[0] = 0x02u; bx[1] = 0x03u; bx[2] = 4u; bx[3] = 0x00u;
			fix_checksum(bx);
		}

		// Block 7 (offset 896..1023): DisplayID 2.0 Type VII (0x22) carrying 3840x2160@160Hz (1456.00 MHz)
		uint8_t *b7 = edid8 + 7u * 128u;
		b7[0] = 0x70u; // DisplayID extension tag
		b7[1] = 0x20u; // Version 2.0
		b7[2] = 23u;   // Section length (3B header + 20B Type VII descriptor)
		b7[3] = 0x00u; // Product type
		b7[4] = 0x00u; // Extension count
		b7[5] = 0x22u; // Type VII Detailed Timing DB
		b7[6] = 0x00u; // Rev
		b7[7] = 20u;   // Payload length = 20 bytes
		// Pixel clock = (val + 1) * 1000 Hz -> 1456000000 Hz -> val = 1455999 = 0x16377F
		const uint32_t pclkRaw = 1456000u - 1u;
		b7[8]  = static_cast<uint8_t>(pclkRaw & 0xFFu);
		b7[9]  = static_cast<uint8_t>((pclkRaw >> 8) & 0xFFu);
		b7[10] = static_cast<uint8_t>((pclkRaw >> 16) & 0xFFu);
		b7[11] = 0x00u;
		// hActive-1=3839, hBlank-1=159, hSyncOff-1=47 (+pol bit15), hSyncW-1=31
		b7[12] = static_cast<uint8_t>(3839u & 0xFFu); b7[13] = static_cast<uint8_t>(3839u >> 8);
		b7[14] = static_cast<uint8_t>(159u & 0xFFu);  b7[15] = static_cast<uint8_t>(159u >> 8);
		b7[16] = static_cast<uint8_t>(47u & 0xFFu);   b7[17] = static_cast<uint8_t>(0x80u | (47u >> 8));
		b7[18] = static_cast<uint8_t>(31u & 0xFFu);   b7[19] = static_cast<uint8_t>(31u >> 8);
		// vActive-1=2159, vBlank-1=114, vSyncOff-1=2, vSyncW-1=4
		b7[20] = static_cast<uint8_t>(2159u & 0xFFu); b7[21] = static_cast<uint8_t>(2159u >> 8);
		b7[22] = static_cast<uint8_t>(114u & 0xFFu);  b7[23] = static_cast<uint8_t>(114u >> 8);
		b7[24] = static_cast<uint8_t>(2u & 0xFFu);    b7[25] = 0x00u;
		b7[26] = static_cast<uint8_t>(4u & 0xFFu);    b7[27] = 0x00u;
		// DisplayID section checksum covers bytes 1..(4 + secLen) = bytes 1..27
		uint8_t didSum = 0u;
		for (size_t i = 1u; i < 28u; ++i) didSum = static_cast<uint8_t>(didSum + b7[i]);
		b7[28] = static_cast<uint8_t>(0u - didSum);
		fix_checksum(b7);

		expect_u("HF-EEODB expected block count = 8",
		         static_cast<uint32_t>(rdna4edidmodes::edidExpectedBlockCount(edid8, sizeof(edid8))), 8u);

		// 1. Full 8-block read via readEdidMultiBlock
		struct MockSink {
			const uint8_t *src;
			size_t totalBlocks;
			bool nackSegPtr;
			bool wrapSegPtr;
			size_t corruptBlock;
			uint8_t maxSegSeen;
		};
		auto makeReader = [](MockSink &ms) {
			return [&ms](uint32_t blkIdx, uint8_t dst[128]) -> rdna4edidmodes::MultiBlockReadStatus {
				const uint8_t seg = static_cast<uint8_t>(blkIdx >> 1);
				if (seg > ms.maxSegSeen) ms.maxSegSeen = seg;
				if (seg > 0u && ms.nackSegPtr) return rdna4edidmodes::MultiBlockNack;
				size_t blk = blkIdx;
				if (seg > 0u && ms.wrapSegPtr) blk %= 2u;
				if (blk >= ms.totalBlocks) return rdna4edidmodes::MultiBlockNack;
				memcpy(dst, ms.src + blk * 128u, 128u);
				if (ms.corruptBlock == blk && blk > 0u) dst[127] ^= 0xFFu;
				return rdna4edidmodes::MultiBlockOk;
			};
		};

		uint8_t outBuf[1024] {};
		size_t outLen = 0u;
		bool extWrapped = false;
		bool segNack = false;
		MockSink s8 { edid8, 8u, false, false, 99u, 0u };
		expect(rdna4edidmodes::readEdidMultiBlock(outBuf, 8u, makeReader(s8), &outLen, &extWrapped, &segNack) &&
		       outLen == 1024u && !extWrapped && !segNack && s8.maxSegSeen == 3u &&
		       memcmp(outBuf, edid8, 1024u) == 0,
		       "readEdidMultiBlock reads all 8 HF-EEODB blocks (1024 B) across segments 0..3");

		// Verify build() surfaces Block 2 DTD (1440p120), Block 3 8K60 VIC 199, and Block 7 4K160 DisplayID!
		rdna4edidmodes::ModeList ml8 {};
		(void)rdna4edidmodes::build(outBuf, outLen, 3840u, 2160u, 15360u, ml8,
		                            3000000000ULL, /*sameSizeOnly=*/false,
		                            /*synthesizeRefreshSteps=*/false, /*capToFramebuffer=*/false);
		bool has1440p120 = false, has8k60 = false, has4k160 = false;
		for (size_t i = 0u; i < ml8.count; ++i) {
			const auto &tm = ml8.modes[i].timing;
			const uint32_t hz = (tm.refreshMilliHz() + 500u) / 1000u;
			if (tm.width == 2560u && tm.height == 1440u && hz == 120u) has1440p120 = true;
			if (tm.width == 7680u && tm.height == 4320u && hz == 60u) has8k60 = true;
			if (tm.width == 3840u && tm.height == 2160u && hz == 160u) has4k160 = true;
		}
		expect(has1440p120, "8-block HF-EEODB Block 2 DTD (2560x1440@120Hz) surfaced");
		expect(has8k60, "8-block HF-EEODB Block 3 HDMI 2.1 VIC 199 (7680x4320@60Hz) surfaced");
		expect(has4k160, "8-block HF-EEODB Block 7 DisplayID 2.0 (3840x2160@160Hz) surfaced");

		// 2. Segment pointer 0x30 NACK -> safe fail-closed fallback to 256 B (Blocks 0..1 preserved)
		MockSink sNack { edid8, 8u, true, false, 99u, 0u };
		memset(outBuf, 0, sizeof(outBuf));
		expect(rdna4edidmodes::readEdidMultiBlock(outBuf, 8u, makeReader(sNack), &outLen, &extWrapped, &segNack) &&
		       outLen == 256u && segNack && !extWrapped && memcmp(outBuf, edid8, 256u) == 0,
		       "segment pointer 0x30 NACK falls back cleanly to 256 B");

		// 3. Wrap-around sink (returns Block 0 bytes when reading segment 1) -> stops at 256 B
		MockSink sWrap { edid8, 8u, false, true, 99u, 0u };
		memset(outBuf, 0, sizeof(outBuf));
		expect(rdna4edidmodes::readEdidMultiBlock(outBuf, 8u, makeReader(sWrap), &outLen, &extWrapped, &segNack) &&
		       outLen == 256u && extWrapped && !segNack,
		       "segment wrap-around detected and stops cleanly at 256 B");

		// 4. Corrupt Block 3 checksum -> preserves valid Blocks 0..2 (384 B) and stops fail-closed
		MockSink sCorrupt { edid8, 8u, false, false, 3u, 0u };
		memset(outBuf, 0, sizeof(outBuf));
		expect(rdna4edidmodes::readEdidMultiBlock(outBuf, 8u, makeReader(sCorrupt), &outLen, &extWrapped, &segNack) &&
		       outLen == 384u && !segNack && !extWrapped,
		       "corrupt Block 3 checksum stops cleanly preserving Blocks 0..2 (384 B)");

		// 5. 3-block (384 B) and 4-block (512 B) HF-EEODB reads
		b1[6] = 2u; fix_checksum(b1); // 3 blocks total
		MockSink s3 { edid8, 3u, false, false, 99u, 0u };
		expect(rdna4edidmodes::readEdidMultiBlock(outBuf, 8u, makeReader(s3), &outLen, &extWrapped, &segNack) &&
		       outLen == 384u && !segNack && !extWrapped,
		       "3-block HF-EEODB reads exact 384 B");

		b1[6] = 3u; fix_checksum(b1); // 4 blocks total
		MockSink s4 { edid8, 4u, false, false, 99u, 0u };
		expect(rdna4edidmodes::readEdidMultiBlock(outBuf, 8u, makeReader(s4), &outLen, &extWrapped, &segNack) &&
		       outLen == 512u && !segNack && !extWrapped,
		       "4-block HF-EEODB reads exact 512 B");
	}

	// ---- 5120x1440 DisplayID preference & checksum-invariant Base Block DTD swap ----
	{
		// 1. 5120x1440 super-ultrawide: Base Block DTD#0 holds fallback 3840x1080@60 (since
		//    EDID 1.4 12-bit DTD caps at 4095 px), while DisplayID 2.0 Type VII holds preferred
		//    5120x1440@120. build() must promote 5120x1440@120 to modes[0] and synthesize
		//    additional refresh tiers at 5120x1440.
		uint8_t edid5120[256] {};
		static const uint8_t kHdr[8] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
		memcpy(edid5120, kHdr, 8u);
		edid5120[18] = 1u;
		edid5120[19] = 4u;
		edid5120[126] = 1u; // 1 DisplayID extension block

		// Base Block DTD#0: 3840x1080@60 (pclk = 266.50 MHz -> 26650 * 10 kHz)
		uint8_t *dtd0 = edid5120 + 54u;
		const uint16_t pclk10k = 26650u;
		dtd0[0] = static_cast<uint8_t>(pclk10k & 0xFFu);
		dtd0[1] = static_cast<uint8_t>(pclk10k >> 8);
		dtd0[2] = static_cast<uint8_t>(3840u & 0xFFu);
		dtd0[3] = static_cast<uint8_t>(160u & 0xFFu);
		dtd0[4] = static_cast<uint8_t>(((3840u >> 8) << 4) | ((160u >> 8) & 0xFu));
		dtd0[5] = static_cast<uint8_t>(1080u & 0xFFu);
		dtd0[6] = static_cast<uint8_t>(31u & 0xFFu);
		dtd0[7] = static_cast<uint8_t>(((1080u >> 8) << 4) | ((31u >> 8) & 0xFu));
		dtd0[8] = 48u; dtd0[9] = 32u; dtd0[10] = 0x35u; dtd0[11] = 0u;
		dtd0[17] = 0x1Au;

		// Base Block DTD#1: 2560x1440@60 (pclk = 241.50 MHz -> 24150 * 10 kHz)
		uint8_t *dtd1 = edid5120 + 72u;
		const uint16_t pclk2 = 24150u;
		dtd1[0] = static_cast<uint8_t>(pclk2 & 0xFFu);
		dtd1[1] = static_cast<uint8_t>(pclk2 >> 8);
		dtd1[2] = static_cast<uint8_t>(2560u & 0xFFu);
		dtd1[3] = static_cast<uint8_t>(160u & 0xFFu);
		dtd1[4] = static_cast<uint8_t>(((2560u >> 8) << 4) | ((160u >> 8) & 0xFu));
		dtd1[5] = static_cast<uint8_t>(1440u & 0xFFu);
		dtd1[6] = static_cast<uint8_t>(41u & 0xFFu);
		dtd1[7] = static_cast<uint8_t>(((1440u >> 8) << 4) | ((41u >> 8) & 0xFu));
		dtd1[8] = 48u; dtd1[9] = 32u; dtd1[10] = 0x35u; dtd1[11] = 0u;
		dtd1[17] = 0x1Au;
		fix_checksum(edid5120);

		// Extension Block 1: DisplayID 2.0 Type VII (0x22) preferred 5120x1440@120Hz
		// pclk = 947,000 kHz -> (947000 - 1) = 946999 = 0x0E7337 (1 kHz units)
		uint8_t *did = edid5120 + 128u;
		did[0] = 0x70u; // DisplayID extension tag
		did[1] = 0x20u; // DisplayID 2.0
		did[2] = 23u;   // section payload bytes (3 header + 20 timing)
		did[3] = 0x03u; // product type
		did[4] = 0x00u; // ext count
		did[5] = 0x22u; // Type VII Detailed Timing Data Block
		did[6] = 0x00u; // rev
		did[7] = 20u;   // 1 entry = 20 bytes
		const uint32_t clkMinus1 = 946999u;
		did[8]  = static_cast<uint8_t>(clkMinus1 & 0xFFu);
		did[9]  = static_cast<uint8_t>((clkMinus1 >> 8) & 0xFFu);
		did[10] = static_cast<uint8_t>((clkMinus1 >> 16) & 0xFFu);
		did[11] = 0x80u; // preferred = 1
		const uint16_t hAct = 5120u - 1u, hBlk = 160u - 1u, hOff = 48u - 1u, hSw = 32u - 1u;
		const uint16_t vAct = 1440u - 1u, vBlk = 56u - 1u, vOff = 3u - 1u, vSw = 10u - 1u;
		did[12] = static_cast<uint8_t>(hAct & 0xFFu); did[13] = static_cast<uint8_t>(hAct >> 8);
		did[14] = static_cast<uint8_t>(hBlk & 0xFFu); did[15] = static_cast<uint8_t>(hBlk >> 8);
		did[16] = static_cast<uint8_t>(hOff & 0xFFu); did[17] = static_cast<uint8_t>((hOff >> 8) | 0x80u);
		did[18] = static_cast<uint8_t>(hSw & 0xFFu);  did[19] = static_cast<uint8_t>(hSw >> 8);
		did[20] = static_cast<uint8_t>(vAct & 0xFFu); did[21] = static_cast<uint8_t>(vAct >> 8);
		did[22] = static_cast<uint8_t>(vBlk & 0xFFu); did[23] = static_cast<uint8_t>(vBlk >> 8);
		did[24] = static_cast<uint8_t>(vOff & 0xFFu); did[25] = static_cast<uint8_t>(vOff >> 8);
		did[26] = static_cast<uint8_t>(vSw & 0xFFu);  did[27] = static_cast<uint8_t>(vSw >> 8);
		// DisplayID section checksum at did[5 + 23] = did[28]
		uint32_t didSum = 0u;
		for (size_t i = 1u; i < 28u; ++i) didSum += did[i];
		did[28] = static_cast<uint8_t>((256u - (didSum & 0xFFu)) & 0xFFu);
		fix_checksum(did);

		rdna4edidmodes::ModeList ml5120 {};
		(void)rdna4edidmodes::build(edid5120, sizeof(edid5120), 1920u, 1080u, 7680u, ml5120,
		                            3000000000ULL, /*sameSizeOnly=*/false,
		                            /*synthesizeRefreshSteps=*/true, /*capToFramebuffer=*/false);
		expect(ml5120.count >= 3u &&
		       ml5120.modes[0].timing.width == 5120u &&
		       ml5120.modes[0].timing.height == 1440u &&
		       ml5120.modes[0].timing.preferred &&
		       ml5120.modes[0].timing.source == rdna4edidmodes::SourceDisplayId &&
		       ml5120.modes[0].modeId == 1u,
		       "5120x1440 DisplayID preferred mode promoted to modes[0]");
		bool has5120_60 = false;
		for (size_t i = 0u; i < ml5120.count; ++i) {
			const auto &t = ml5120.modes[i].timing;
			const uint32_t hz = (t.refreshMilliHz() + 500u) / 1000u;
			if (t.width == 5120u && t.height == 1440u && hz == 60u) has5120_60 = true;
		}
		expect(has5120_60, "refresh-tier synthesis targets promoted 5120x1440 native resolution");

		// 2. Checksum-invariant Base Block DTD swap: put smaller DTD in slot 0 and larger
		//    DTD in slot 1, then verify byte 127 checksum is strictly invariant across swap.
		uint8_t swapEdid[128] {};
		memcpy(swapEdid, edid5120, 128u);
		const uint8_t origCsum = swapEdid[127];
		expect(rdna4edidmodes::swapBaseDtdsChecksumInvariant(swapEdid, 0u, 1u) &&
		       swapEdid[127] == origCsum && rdna4edidmodes::baseBlockValid(swapEdid),
		       "swapBaseDtdsChecksumInvariant preserves exact byte-127 checksum");
		// Slot 0 now holds 2560x1440 (3.68M px), slot 1 holds 3840x1080 (4.14M px).
		// promotePreferredBaseDtdChecksumInvariant must swap 3840x1080 back into slot 0
		// without changing byte 127.
		expect(rdna4edidmodes::promotePreferredBaseDtdChecksumInvariant(swapEdid, sizeof(swapEdid)) &&
		       swapEdid[127] == origCsum && rdna4edidmodes::baseBlockValid(swapEdid),
		       "promotePreferredBaseDtdChecksumInvariant promotes larger DTD with invariant checksum");
		rdna4edidmodes::DetailedTiming t0 {};
		expect(rdna4edidmodes::parseDtd(swapEdid + 54u, true, t0) && t0.width == 3840u && t0.height == 1080u,
		       "promoted base DTD slot 0 holds 3840x1080");
		// Rejects empty/monitor-descriptor slot (slot 2 is zero) fail-closed.
		expect(!rdna4edidmodes::swapBaseDtdsChecksumInvariant(swapEdid, 0u, 2u),
		       "swapBaseDtdsChecksumInvariant rejects empty descriptor slot");
	}

	// CoreDisplay installs type I timings only; type VII blocks are rewritten before macOS reads them.
	{
		auto seal = [](uint8_t *b) {
			const size_t end = 5u + b[2];
			uint32_t sum = 0u;
			for (size_t i = 1u; i < end; ++i) sum += b[i];
			b[end] = static_cast<uint8_t>(0u - sum);
			sum = 0u;
			for (size_t i = 0u; i < 127u; ++i) sum += b[i];
			b[127] = static_cast<uint8_t>(0u - sum);
		};
		uint8_t v2[128] = {
			0x70u, 0x20u, 0x79u, 0x05u, 0x00u,
			// Type VII: 3840x2160@160Hz, 1408 MHz, blank 160x40
			0x22u, 0x02u, 0x14u,
			0xFFu, 0x7Bu, 0x15u, 0x04u, 0xFFu, 0x0Eu, 0x9Fu, 0x00u, 0x2Fu, 0x80u,
			0x1Fu, 0x00u, 0x6Fu, 0x08u, 0x27u, 0x00u, 0x02u, 0x00u, 0x04u, 0x00u,
			// Vendor block that must survive
			0x7Eu, 0x00u, 0x04u, 0x00u, 0x10u, 0xFAu, 0x55u,
		};
		seal(v2);
		uint8_t os[128];
		memcpy(os, v2, sizeof(os));
		expect(rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(os), "type VII block is rewritten");
		expect(os[1] == 0x13u && os[5] == 0x03u && os[7] == 0x14u &&
		           os[8] == 0xFFu && os[9] == 0x25u && os[10] == 0x02u,
		       "type I tag and 10 kHz clock units");
		expect(memcmp(os + 11u, v2 + 11u, 24u) == 0, "raster and other data blocks are unchanged");
		rdna4edidmodes::DetailedTiming a[4] {}, b[4] {};
		expect(rdna4edidmodes::parseDisplayIdBlock(v2, a, 4u) == 1u &&
		           rdna4edidmodes::parseDisplayIdBlock(os, b, 4u) == 1u &&
		           a[0].pixelClockHz == 1408000000ULL && b[0].pixelClockHz == a[0].pixelClockHz &&
		           b[0].width == a[0].width && b[0].height == a[0].height &&
		           b[0].hBlank == a[0].hBlank && b[0].vBlank == a[0].vBlank &&
		           b[0].hSyncOffset == a[0].hSyncOffset && b[0].vSyncOffset == a[0].vSyncOffset &&
		           b[0].hPositive == a[0].hPositive && b[0].vPositive == a[0].vPositive,
		       "both forms describe the same timing with valid checksums");
		uint8_t again[128];
		memcpy(again, os, sizeof(again));
		expect(!rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(again) &&
		           memcmp(again, os, sizeof(os)) == 0, "a 1.x section is left alone");

		uint8_t bad[128];
		memcpy(bad, v2, sizeof(bad));
		bad[127] ^= 1u;
		expect(!rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(bad), "bad block checksum is left alone");
		memcpy(bad, v2, sizeof(bad));
		bad[6] = 0x12u;
		seal(bad);
		expect(!rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(bad), "longer descriptors are left alone");
		memcpy(bad, v2, sizeof(bad));
		bad[7] = 0xFFu;
		seal(bad);
		expect(!rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(bad), "a data block past the section is left alone");
		uint8_t cta[128] = {0x02u, 0x03u, 0x04u};
		expect(!rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(cta) &&
		           !rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(nullptr), "other blocks are left alone");

		// Type VII rev 2+ bit 7 is YCbCr 4:2:0 only (must be cleared on Type I where bit 7 means Preferred);
		// Type VII rev 1 bit 7 IS Preferred (must be preserved).
		uint8_t rev2y420[128];
		memcpy(rev2y420, v2, sizeof(rev2y420));
		rev2y420[6] = 0x02u;
		rev2y420[11] = 0x84u;
		seal(rev2y420);
		expect(rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(rev2y420) &&
		           rev2y420[5] == 0x03u && rev2y420[11] == 0x04u,
		       "type VII rev 2+ clears bit 7 (YCbCr 4:2:0) when rewritten to type I");

		uint8_t rev1pref[128];
		memcpy(rev1pref, v2, sizeof(rev1pref));
		rev1pref[6] = 0x01u;
		rev1pref[11] = 0x84u;
		seal(rev1pref);
		expect(rdna4edidmodes::rewriteDisplayId2TimingsForCoreDisplay(rev1pref) &&
		           rev1pref[5] == 0x03u && rev1pref[11] == 0x84u,
		       "type VII rev 1 preserves bit 7 (Preferred) when rewritten to type I");
	}

	std::printf("edid_modes_test: %d checks, %d failed\n", gRun, gFail);
	return gFail ? 1 : 0;
}
