// Offline host tests for DCN 4.01 VRR / FreeSync:
// EDID 0xFD Display Range Limits, AMD FreeSync VSDB, and CTA-861 HDMI Forum VSDB parsing,
// generic OTG_V_TOTAL_MIN / OTG_V_TOTAL_MAX integer clamping across diverse display timings,
// DP Adaptive-Sync SDP and AMD FreeSync SPD packet encoders, DCN 4.01 OTG/VPG hardware
// programming & teardown across OTG0..3 / DIG0..3, VPG SRAM fail-closed handling, and
// dcn41_allow_ranges enforcement.

#include "dcn/dcn_vrr_pure.h"
#include "dcn41_allow_ranges.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unordered_map>
#include <vector>

namespace {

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

void fixChecksum(uint8_t block[128]) {
	uint32_t sum = 0u;
	for (size_t i = 0u; i < 127u; ++i) sum += block[i];
	block[127] = static_cast<uint8_t>((256u - (sum & 0xffu)) & 0xffu);
}

void initEdidWithRange(uint8_t edid[256], uint8_t extCount, uint32_t minV, uint32_t maxV,
                       bool continuousFreq) {
	memset(edid, 0, 256u);
	static constexpr uint8_t kHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
	memcpy(edid, kHdr, 8u);
	edid[18] = 1u;
	edid[19] = 4u;
	edid[20] = 0xa5u;
	edid[24] = continuousFreq ? 0x01u : 0x00u;
	edid[126] = extCount;

	if (minV > 0u || maxV > 0u) {
		uint8_t *d = edid + 54u;
		d[0] = 0u; d[1] = 0u; d[2] = 0u; d[3] = 0xfdu;
		uint8_t offFlags = 0u;
		uint32_t encMin = minV;
		uint32_t encMax = maxV;
		if (encMin > 255u) { offFlags |= 0x01u; encMin -= 255u; }
		if (encMax > 255u) { offFlags |= 0x02u; encMax -= 255u; }
		d[4] = offFlags;
		d[5] = static_cast<uint8_t>(encMin & 0xffu);
		d[6] = static_cast<uint8_t>(encMax & 0xffu);
		d[7] = 30u;
		d[8] = 250u;
		d[9] = 150u;
		d[10] = 0x01u;
	}
	fixChecksum(edid);
}

void buildCtaVsdbExt(uint8_t ext[128], const uint8_t *payload, size_t payloadLen) {
	memset(ext, 0, 128u);
	ext[0] = 0x02u;
	ext[1] = 0x03u;
	size_t pos = 4u;
	if (payload && payloadLen > 0u) {
		ext[pos++] = static_cast<uint8_t>((3u << 5) | (payloadLen & 0x1fu));
		memcpy(ext + pos, payload, payloadLen);
		pos += payloadLen;
	}
	ext[2] = static_cast<uint8_t>(pos);
	fixChecksum(ext);
}

rdna4edidmodes::DetailedTiming makeTiming(uint32_t w, uint32_t h, uint32_t hb, uint32_t vb,
                                          uint64_t pclkHz) {
	rdna4edidmodes::DetailedTiming t {};
	t.width = w;
	t.height = h;
	t.hBlank = hb;
	t.vBlank = vb;
	t.pixelClockHz = pclkHz;
	return t;
}

void testBootArgGate() {
	assert(rdna4vrr::boot_arg_enabled(false, 0u));
	assert(rdna4vrr::boot_arg_enabled(false, 1u));
	assert(!rdna4vrr::boot_arg_enabled(true, 0u));
	assert(rdna4vrr::boot_arg_enabled(true, 1u));
	assert(rdna4vrr::boot_arg_enabled(true, 2u));

	assert(!rdna4vrr::boot_arg_force_arm(false, 2u));
	assert(!rdna4vrr::boot_arg_force_arm(true, 0u));
	assert(!rdna4vrr::boot_arg_force_arm(true, 1u));
	assert(rdna4vrr::boot_arg_force_arm(true, 2u));

	// Default-ON capability stays in standby (zero FAMS2/UCLK impact) until OS enables VRR or forceArm=2.
	assert(!rdna4vrr::should_arm_hardware(true, false, false));
	assert(rdna4vrr::should_arm_hardware(true, true, false));
	assert(rdna4vrr::should_arm_hardware(true, false, true));
	assert(!rdna4vrr::should_arm_hardware(false, true, true));
}

void testMalformedEdidFailClosed() {
	rdna4vrr::VrrCaps caps {};
	assert(!rdna4vrr::parseEdidVrrCaps(nullptr, 256u, &caps));
	assert(!caps.valid && !caps.supported);

	uint8_t bad[256] {};
	assert(!rdna4vrr::parseEdidVrrCaps(bad, 64u, &caps));
	assert(!rdna4vrr::parseEdidVrrCaps(bad, 256u, &caps));

	// Bad base checksum fails closed.
	initEdidWithRange(bad, 0u, 48u, 144u, true);
	bad[127] ^= 0x80u;
	assert(!rdna4vrr::parseEdidVrrCaps(bad, 256u, &caps));

	// Inverted range (min > max) rejected.
	initEdidWithRange(bad, 0u, 120u, 60u, true);
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps));
	assert(caps.valid && !caps.supported);

	// Too narrow range (58..60 Hz, span < 5 Hz) rejected.
	initEdidWithRange(bad, 0u, 58u, 60u, true);
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps));
	assert(caps.valid && !caps.supported);

	// Base 0xFD without continuous-frequency flag and without DPCD Adaptive-Sync rejected.
	initEdidWithRange(bad, 0u, 48u, 144u, false);
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps, /*dpcdMsaTimingParIgnore=*/false));
	assert(caps.valid && !caps.supported);

	// Same EDID WITH DPCD 0x0007 bit 6 set -> accepted via EdidRangeLimits!
	assert(rdna4vrr::parseEdidVrrCaps(bad, 128u, &caps, /*dpcdMsaTimingParIgnore=*/true));
	assert(caps.supported && caps.source == rdna4vrr::VrrSource::EdidRangeLimits);
	assert(caps.vMinHz == 48u && caps.vMaxHz == 144u);
}

void testEdidVrrSources() {
	uint8_t edid[256] {};
	rdna4vrr::VrrCaps caps {};

	// 1. AMD FreeSync VSDB (OUI 0x00001A) v2: 48-160 Hz on DP requires DPCD 0x0007[6].
	initEdidWithRange(edid, 1u, 48u, 160u, true);
	const uint8_t amdVsdb[10] = { 0x1au, 0x00u, 0x00u, 0x02u, 0x01u, 48u, 160u, 0u, 0u, 0u };
	buildCtaVsdbExt(edid + 128u, amdVsdb, sizeof(amdVsdb));

	// DP without DPCD 0x0007[6] MUST fail closed even with AMD FreeSync VSDB present!
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps,
	                                  /*dpcdMsaTimingParIgnore=*/false,
	                                  /*dpcdAdaptiveSyncSdp=*/false,
	                                  /*isDpOutput=*/true));
	assert(caps.valid && !caps.supported && caps.hasAmdVsdb && !caps.dpAdaptiveSyncCapable);
	assert(!caps.dpAdaptiveSyncSdpSupported);

	// DP 1.4 sink with DPCD 0x0007[6]=1 and DPCD 0x2214[0]=0: supported, NO AS-SDP.
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps,
	                                  /*dpcdMsaTimingParIgnore=*/true,
	                                  /*dpcdAdaptiveSyncSdp=*/false,
	                                  /*isDpOutput=*/true));
	assert(caps.supported && caps.hasAmdVsdb && caps.source == rdna4vrr::VrrSource::AmdFreeSyncVsdb);
	assert(caps.amdVsdbVersion == 2u && caps.vMinHz == 48u && caps.vMaxHz == 160u);
	assert(caps.dpAdaptiveSyncCapable && !caps.dpAdaptiveSyncSdpSupported);

	// DP 2.0 sink with DPCD 0x0007[6]=1 and DPCD 0x2214[0]=1: supported WITH AS-SDP.
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps,
	                                  /*dpcdMsaTimingParIgnore=*/true,
	                                  /*dpcdAdaptiveSyncSdp=*/true,
	                                  /*isDpOutput=*/true));
	assert(caps.supported && caps.dpAdaptiveSyncCapable && caps.dpAdaptiveSyncSdpSupported);

	// HDMI with AMD FreeSync VSDB succeeds without DPCD bits.
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps, false, false, /*isDpOutput=*/false));
	assert(caps.supported && caps.hasAmdVsdb && caps.source == rdna4vrr::VrrSource::AmdFreeSyncVsdb);

	// 2. CTA-861 HDMI Forum VSDB (OUI 0xC45DD8): 40-240 Hz (10-bit VRRmax = 240).
	initEdidWithRange(edid, 1u, 0u, 0u, false);
	const uint8_t hfVsdb[10] = { 0xd8u, 0x5du, 0xc4u, 0x01u, 0x78u, 0x80u, 0x00u, 0x00u, 40u, 240u };
	buildCtaVsdbExt(edid + 128u, hfVsdb, sizeof(hfVsdb));
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps, false, false, /*isDpOutput=*/false));
	assert(caps.supported && caps.hasHdmiForumVrr && caps.source == rdna4vrr::VrrSource::HdmiForumVsdb);
	assert(caps.vMinHz == 40u && caps.vMaxHz == 240u);

	// HDMI Forum SCDB (extended tag 0x79): 2 reserved bytes, then the same body as the VSDB.
	const uint8_t hfScdb[10] = { 0x79u, 0x00u, 0x00u, 0x01u, 0x78u, 0x80u, 0x00u, 0x00u, 48u, 144u };
	initEdidWithRange(edid, 1u, 0u, 0u, false);
	buildCtaVsdbExt(edid + 128u, hfScdb, sizeof(hfScdb));
	edid[128u + 4u] = static_cast<uint8_t>((7u << 5) | sizeof(hfScdb)); // extended tag, not vendor
	fixChecksum(edid + 128u);
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps, false, false, /*isDpOutput=*/false));
	assert(caps.hasHdmiForumVrr && caps.vMinHz == 48u && caps.vMaxHz == 144u);
	initEdidWithRange(edid, 1u, 0u, 0u, false);
	buildCtaVsdbExt(edid + 128u, hfVsdb, sizeof(hfVsdb));
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps, false, false, /*isDpOutput=*/false));

	// HDMI Forum VSDB alone on DP (no 0xFD range limits) must not misclassify as HDMI VRR.
	assert(rdna4vrr::parseEdidVrrCaps(edid, sizeof(edid), &caps, true, false, /*isDpOutput=*/true));
	assert(caps.valid && !caps.supported);

	// 3. EDID 1.4 0xFD with >255 Hz offset (48-360 Hz continuous frequency display).
	initEdidWithRange(edid, 0u, 48u, 360u, true);
	assert(rdna4vrr::parseEdidVrrCaps(edid, 128u, &caps, false, false, /*isDpOutput=*/false));
	assert(caps.supported && caps.source == rdna4vrr::VrrSource::EdidRangeLimits);
	assert(caps.vMinHz == 48u && caps.vMaxHz == 360u);
	// Same 0xFD on DP requires dpcdMsaTimingParIgnore=true.
	assert(rdna4vrr::parseEdidVrrCaps(edid, 128u, &caps, false, false, /*isDpOutput=*/true));
	assert(caps.valid && !caps.supported);
	assert(rdna4vrr::parseEdidVrrCaps(edid, 128u, &caps, true, false, /*isDpOutput=*/true));
	assert(caps.supported && caps.source == rdna4vrr::VrrSource::EdidRangeLimits);
	assert(caps.vMinHz == 48u && caps.vMaxHz == 360u);
}

void testVrrTimingBoundsMatrix() {
	struct Case {
		const char *label;
		rdna4edidmodes::DetailedTiming timing;
		uint32_t edidMinHz;
		uint32_t edidMaxHz;
		uint32_t expectEffMinHz;
		uint32_t expectEffMaxHz;
		bool expectLfc;
	};
	const Case cases[] = {
		// 1080p60 on 40-75 Hz FreeSync monitor (clamped to active 60 Hz).
		{ "1080p60", makeTiming(1920u, 1080u, 280u, 45u, 148500000ULL), 40u, 75u, 40u, 60u, false },
		// 1440p144 CVT-RB2 on 48-144 Hz monitor (LFC eligible: 144 >= 2*48).
		{ "1440p144", rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 144u), 48u, 144u, 48u, 144u, true },
		// 4K120 CTA VIC 118 on 48-160 Hz monitor (clamped to active 120 Hz, LFC eligible).
		{ "4K120", makeTiming(3840u, 2160u, 560u, 90u, 1188000000ULL), 48u, 160u, 48u, 120u, true },
		// 4K160 CVT-RB2 on 48-160 Hz monitor (full 48-160 Hz span, LFC eligible).
		{ "4K160", rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u), 48u, 160u, 48u, 160u, true },
		// 4K160 on 24-240 Hz wide-range panel: verifies 15-bit hardware vTotalMax clamp <= 32768.
		{ "4K160-wide", rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 160u), 24u, 240u, 24u, 160u, true },
	};

	for (const auto &c : cases) {
		rdna4vrr::VrrCaps caps {};
		caps.valid = true;
		caps.supported = true;
		caps.source = rdna4vrr::VrrSource::AmdFreeSyncVsdb;
		caps.vMinHz = c.edidMinHz;
		caps.vMaxHz = c.edidMaxHz;

		const auto b = rdna4vrr::computeVrrTimingBounds(c.timing, caps);
		assert(b.valid);
		assert(b.effectiveMinHz == c.expectEffMinHz);
		assert(b.effectiveMaxHz == c.expectEffMaxHz);
		assert(b.lfcEligible == c.expectLfc);
		assert(b.vTotalMin >= static_cast<uint32_t>(c.timing.vTotal()));
		assert(b.vTotalMax > b.vTotalMin);
		assert(b.vTotalMax <= rdna4vrr::kOtgVTotalMaxLines);
		assert(b.vTotalMinReg == b.vTotalMin - 1u);
		assert(b.vTotalMaxReg == b.vTotalMax - 1u);
		assert(b.achievedMinMilliHz < b.achievedMaxMilliHz);
	}

	// Interlaced timing and mode below vMinHz fail closed.
	rdna4vrr::VrrCaps caps {};
	caps.valid = true;
	caps.supported = true;
	caps.vMinHz = 48u;
	caps.vMaxHz = 144u;
	auto inter = makeTiming(1920u, 1080u, 280u, 45u, 148500000ULL);
	inter.interlaced = true;
	assert(!rdna4vrr::computeVrrTimingBounds(inter, caps).valid);

	auto low30 = makeTiming(1920u, 1080u, 280u, 45u, 74250000ULL); // 30 Hz < 48 Hz vMin
	assert(!rdna4vrr::computeVrrTimingBounds(low30, caps).valid);
}

void testPackets() {
	rdna4vrr::VrrTimingBounds b {};
	b.valid = true;
	b.effectiveMinHz = 48u;
	b.effectiveMaxHz = 144u;
	b.vTotalMin = 1525u;
	b.vTotalMax = 4575u;

	// VESA DP 2.0 Adaptive-Sync SDP rev 2: HB2=0x02, HB3=0x09, DB0=mode, DB1..2=vTotalMin LE, DB3..6=0.
	uint8_t asPkt[36] {};
	rdna4vrr::packDpAdaptiveSyncSdp(b, true, asPkt);
	assert(asPkt[0] == 0x00u && asPkt[1] == 0x22u && asPkt[2] == 0x02u && asPkt[3] == 0x09u);
	assert(asPkt[4] == 0x01u); // DB0 = AVT
	assert((static_cast<uint32_t>(asPkt[5]) | (static_cast<uint32_t>(asPkt[6]) << 8)) == 1525u);
	for (size_t i = 7u; i < 36u; ++i) assert(asPkt[i] == 0x00u);

	rdna4vrr::packDpAdaptiveSyncSdp(b, false, asPkt);
	assert(asPkt[4] == 0x00u); // DB0 = FAVT

	// DP AMD FreeSync SPD (SDP 1.2 v1): HB2=0x1B, HB3=0x04, DB0=checksum, DB1..3=1A 00 00, DB6..8=flags/min/max.
	uint8_t fsDp[36] {};
	rdna4vrr::packFreeSyncSpdSdp(b, true, true, true, fsDp);
	assert(fsDp[0] == 0x00u && fsDp[1] == 0x83u && fsDp[2] == 0x1bu && fsDp[3] == 0x04u);
	assert(fsDp[5] == 0x1au && fsDp[6] == 0x00u && fsDp[7] == 0x00u);
	assert(fsDp[8] == 0x00u && fsDp[9] == 0x00u);
	assert(fsDp[10] == 0x07u && fsDp[11] == 48u && fsDp[12] == 144u);
	uint32_t dpSum = 0u;
	for (size_t i = 0u; i < 32u; ++i) dpSum += fsDp[i];
	assert((dpSum & 0xffu) == 0u);

	// High-refresh >255 Hz must saturate to 255 rather than wrap modulo 256.
	rdna4vrr::VrrTimingBounds b360 = b;
	b360.effectiveMaxHz = 360u;
	rdna4vrr::packFreeSyncSpdSdp(b360, true, true, true, fsDp);
	assert(fsDp[12] == 255u);
	dpSum = 0u;
	for (size_t i = 0u; i < 32u; ++i) dpSum += fsDp[i];
	assert((dpSum & 0xffu) == 0u);

	uint8_t fsHdmi[36] {};
	rdna4vrr::packHdmiFreeSyncSpd(b, true, true, true, fsHdmi);
	assert(fsHdmi[0] == 0x83u && fsHdmi[1] == 0x01u && fsHdmi[2] == 0x09u);
	assert(fsHdmi[5] == 0x1au && fsHdmi[6] == 0x00u && fsHdmi[7] == 0x00u);
	assert(fsHdmi[10] == 0x07u && fsHdmi[11] == 48u && fsHdmi[12] == 144u);
	uint32_t sum = fsHdmi[0] + fsHdmi[1] + fsHdmi[2] + fsHdmi[4];
	for (size_t i = 5u; i <= 12u; ++i) sum += fsHdmi[i];
	assert((sum & 0xffu) == 0u);
}

struct MockVrrHw {
	struct WriteEvent {
		uint32_t seg2Off; // 0xffffffffu marks a DPCD 0x0107 write event
		uint32_t val;
	};
	std::unordered_map<uint32_t, uint32_t> regs;
	std::vector<WriteEvent> events;
	std::vector<uint32_t> vpgDataWords;
	bool vpgStuckAsleep { false };
	bool stallMasterLock { false };
	uint32_t failWriteSeg2Off { 0xffffffffu };

	// Simulated DP AUX controller & DPCD 0x0107 (DOWNSPREAD_CTRL) sink state.
	uint8_t dpcdDownspread { 0x10u }; // SPREAD_AMP=1, IGNORE_MSA_TIMING_PARAM=0
	bool failDpcdRead { false };
	bool failDpcdWrite { false };
	uint32_t dpcdReadCount { 0u };
	uint32_t dpcdWriteCount { 0u };
	uint32_t auxArb[4] {};
	uint32_t auxSwCntl[4] {};
	uint32_t auxSwStat[4] {};
	uint8_t auxTx[24] {};
	uint32_t auxTxPos { 0u };
	uint8_t auxRx[24] {};
	uint32_t auxRxLen { 0u };
	uint32_t auxRxPos { 0u };
	uint64_t timeUs { 1000u };

	int findEvent(uint32_t seg2Off, size_t start = 0u) const {
		for (size_t i = start; i < events.size(); ++i) {
			if (events[i].seg2Off == seg2Off) return static_cast<int>(i);
		}
		return -1;
	}

	int findEventVal(uint32_t seg2Off, uint32_t val, size_t start = 0u) const {
		for (size_t i = start; i < events.size(); ++i) {
			if (events[i].seg2Off == seg2Off && events[i].val == val) return static_cast<int>(i);
		}
		return -1;
	}

	void handleAuxGo(uint32_t inst) {
		const uint32_t totalBytes = (auxSwCntl[inst] >> 16) & 0x1fu;
		auxSwCntl[inst] &= ~1u;
		if (totalBytes < 4u || totalBytes > 20u) {
			auxSwStat[inst] = 0x1u | 0x400u;
			return;
		}
		const uint8_t cmd = auxTx[0] & 0xf0u;
		const uint32_t addr = (static_cast<uint32_t>(auxTx[0] & 0x0fu) << 16) |
		                      (static_cast<uint32_t>(auxTx[1]) << 8) | auxTx[2];
		const uint8_t len = static_cast<uint8_t>(auxTx[3] + 1u);
		if (cmd == 0x90u && addr == rdna4vrr::kDpcdDownspreadCtrl && len == 1u) {
			++dpcdReadCount;
			if (failDpcdRead) {
				auxRx[0] = 0x10u; // NACK
				auxRxLen = 1u;
			} else {
				auxRx[0] = 0x00u; // ACK
				auxRx[1] = dpcdDownspread;
				auxRxLen = 2u;
			}
		} else if (cmd == 0x80u && addr == rdna4vrr::kDpcdDownspreadCtrl && len == 1u) {
			++dpcdWriteCount;
			if (failDpcdWrite) {
				auxRx[0] = 0x10u; // NACK
				auxRxLen = 1u;
			} else {
				dpcdDownspread = auxTx[4];
				events.push_back(WriteEvent { 0xffffffffu, dpcdDownspread });
				auxRx[0] = 0x00u; // ACK
				auxRxLen = 1u;
			}
		} else {
			auxRx[0] = 0x10u;
			auxRxLen = 1u;
		}
		auxRxPos = 0u;
		auxSwStat[inst] = 1u | (auxRxLen << 24);
	}
};

uint32_t mockAuxRd(void *c, uint32_t off) {
	auto *m = static_cast<MockVrrHw *>(c);
	for (uint32_t i = 0u; i < 4u; ++i) {
		if (off == rdna4aux::kHpdStatus0 + i * rdna4aux::kHpdStride) return 0x12u; // connected + sensed
		const uint32_t base = rdna4aux::auxReg(i, 0u);
		if (off >= base && off < base + 7u) {
			const uint32_t r = off - base;
			if (r == rdna4aux::kAuxRegControl) return 1u | (i << 20);
			if (r == rdna4aux::kAuxRegSwCntl) return m->auxSwCntl[i];
			if (r == rdna4aux::kAuxRegArb) return m->auxArb[i];
			if (r == rdna4aux::kAuxRegSwStat) return m->auxSwStat[i];
			if (r == rdna4aux::kAuxRegSwData) {
				if (m->auxRxPos >= m->auxRxLen) return 0u;
				return static_cast<uint32_t>(m->auxRx[m->auxRxPos++]) << 8;
			}
		}
	}
	return 0xffffffffu;
}

bool mockAuxWr(void *c, uint32_t off, uint32_t val) {
	auto *m = static_cast<MockVrrHw *>(c);
	const uint32_t absDw = dcn41_allow_expected_segs[2] + off;
	assert(absAllowed(absDw));
	for (uint32_t i = 0u; i < 4u; ++i) {
		const uint32_t base = rdna4aux::auxReg(i, 0u);
		if (off >= base && off < base + 7u) {
			const uint32_t r = off - base;
			if (r == rdna4aux::kAuxRegArb) {
				if (val & 0x10000u) m->auxArb[i] = 0x10004u;
				if (val & 0x20000u) m->auxArb[i] = 0x00000u;
				return true;
			}
			if (r == rdna4aux::kAuxRegIntAck) {
				if (val & 2u) m->auxSwStat[i] &= ~1u;
				return true;
			}
			if (r == rdna4aux::kAuxRegSwCntl) {
				m->auxSwCntl[i] = val;
				if (val & 1u) m->handleAuxGo(i);
				return true;
			}
			if (r == rdna4aux::kAuxRegSwData) {
				if (val & 0x80000000u) {
					if (val & 1u) m->auxRxPos = 0u;
					else { m->auxTxPos = 0u; m->auxTx[m->auxTxPos++] = static_cast<uint8_t>(val >> 8); }
				} else if (m->auxTxPos < sizeof(m->auxTx)) {
					m->auxTx[m->auxTxPos++] = static_cast<uint8_t>(val >> 8);
				}
				return true;
			}
		}
	}
	return false;
}

uint64_t mockNowUs(void *c) { return static_cast<MockVrrHw *>(c)->timeUs; }
void mockDelayUs(void *c, uint32_t us) { static_cast<MockVrrHw *>(c)->timeUs += us; }

uint32_t mockRdSeg(void *c, uint32_t segIdx, uint32_t off) {
	auto *m = static_cast<MockVrrHw *>(c);
	assert(!rdna4modeset::is_read_hazard_seg(segIdx, off));
	const uint32_t absDw = dcn41_allow_expected_segs[segIdx] + off;
	if (segIdx == 2u) {
		for (uint32_t d = 0u; d < 4u; ++d) {
			if (off == rdna4modeset::kSeg2Vpg0MemPwr + d * rdna4modeset::kSeg2DigStride) {
				if (m->vpgStuckAsleep) return rdna4modeset::kVpgMemPwrState;
				auto it = m->regs.find(absDw);
				return (it != m->regs.end()) ? (it->second & ~rdna4modeset::kVpgMemPwrState) : 0u;
			}
		}
		for (uint32_t p = 0u; p < 4u; ++p) {
			if (off == rdna4vrr::kSeg2Otg0MasterLock + p * rdna4vrr::kSeg2OtgStride) {
				auto it = m->regs.find(absDw);
				const uint32_t v = (it != m->regs.end()) ? it->second : 0u;
				if ((v & 1u) != 0u && !m->stallMasterLock) return v | rdna4vrr::kOtgMasterLockStatusMask;
				return v & ~rdna4vrr::kOtgMasterLockStatusMask;
			}
		}
	}
	auto it = m->regs.find(absDw);
	return (it != m->regs.end()) ? it->second : 0u;
}

bool mockWrSeg(void *c, uint32_t segIdx, uint32_t off, uint32_t val) {
	auto *m = static_cast<MockVrrHw *>(c);
	assert(segIdx >= 1u && segIdx <= 3u);
	if (segIdx == 2u && off == m->failWriteSeg2Off) return false;
	const uint32_t absDw = dcn41_allow_expected_segs[segIdx] + off;
	assert(absAllowed(absDw));
	m->regs[absDw] = val;
	if (segIdx == 2u) {
		m->events.push_back(MockVrrHw::WriteEvent { off, val });
		for (uint32_t d = 0u; d < 4u; ++d) {
			if (off == rdna4modeset::kSeg2Vpg0PacketData + d * rdna4modeset::kSeg2DigStride) {
				m->vpgDataWords.push_back(val);
			}
		}
	}
	return true;
}

rdna4modeset::Hw makeMockHw(MockVrrHw *m) {
	rdna4modeset::Hw hw {};
	hw.cookie = m;
	hw.rdSeg = mockRdSeg;
	hw.wrSeg = mockWrSeg;
	hw.delayUs = mockDelayUs;
	hw.auxIo = rdna4aux::Io { m, mockAuxRd, mockAuxWr, mockNowUs, mockDelayUs };
	return hw;
}

void testHardwareProgramTeardownAndVpgSafety() {
	// Pin exact dcn_4_1_0_offset.h & dcn_4_1_0_sh_mask.h register/bitfield constants.
	static_assert(rdna4vrr::kDpSecGsp2Enable == 0x00400000u, "DP_SEC_GSP2_ENABLE bit 22");
	static_assert(rdna4vrr::kDpSecGsp5Enable == 0x02000000u, "DP_SEC_GSP5_ENABLE bit 25");
	static_assert(rdna4vrr::kSeg2Dp0SecCntl1 == 0x2142u, "DP_SEC_CNTL1");
	static_assert(rdna4vrr::kSeg2Dp0SecCntl5 == 0x216cu, "DP_SEC_CNTL5");
	static_assert(rdna4vrr::kDpSecCntl1Gsp5LineRef == 0x00002000u, "DP_SEC_GSP5_LINE_REFERENCE bit 13");
	static_assert(rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 == 0x20a5u, "HDMI_GENERIC_PACKET_CONTROL0");
	static_assert(rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 == 0x20abu, "HDMI_GENERIC_PACKET_CONTROL3");
	static_assert(rdna4vrr::kHdmiGeneric4Send == 0x00010000u, "HDMI_GENERIC4_SEND bit 16");
	static_assert(rdna4vrr::kHdmiGeneric4Cont == 0x00020000u, "HDMI_GENERIC4_CONT bit 17");
	static_assert(rdna4vrr::kSeg2Otg0TrigaCntl == 0x1b3bu, "OTG_TRIGA_CNTL");
	static_assert(rdna4vrr::kSeg2Otg0GlobalCtrl2 == 0x1b90u, "OTG_GLOBAL_CONTROL2");
	static_assert(rdna4vrr::kOtgForceLockOnEvent == 0x00000010u, "OTG_FORCE_LOCK_ON_EVENT bit 4");
	static_assert(rdna4vrr::kOtgSetVTotalMinMaskBits == 0xffff0000u, "OTG_SET_V_TOTAL_MIN_MASK [31:16]");
	static_assert(rdna4vrr::kOtgSetVTotalMinMaskTrigA == 0x00020000u, "OTG_SET_V_TOTAL_MIN_MASK TRIGA bit 17");

	const auto timing = rdna4edidmodes::makeCvtRb2Timing(2560u, 1440u, 144u);
	const uint32_t nomVTotal = static_cast<uint32_t>(timing.vTotal());
	const uint32_t nomVTotalReg = nomVTotal - 1u;
	rdna4vrr::VrrCaps baseCaps {};
	baseCaps.valid = true;
	baseCaps.supported = true;
	baseCaps.hasAmdVsdb = true;
	baseCaps.source = rdna4vrr::VrrSource::AmdFreeSyncVsdb;
	baseCaps.vMinHz = 48u;
	baseCaps.vMaxHz = 144u;
	baseCaps.dpAdaptiveSyncCapable = true;
	const auto bounds = rdna4vrr::computeVrrTimingBounds(timing, baseCaps);
	assert(bounds.valid);

	// Test every OTG (0..3) paired with a distinct DIG (3 - otg) for:
	//   mode 0 = HDMI FreeSync, mode 1 = DP 1.4 FreeSync (no AS-SDP), mode 2 = DP 2.0 (FreeSync + AS-SDP).
	for (uint32_t otg = 0u; otg < 4u; ++otg) {
		const uint32_t dig = 3u - otg;
		for (int mode = 0; mode <= 2; ++mode) {
			const bool isDp = (mode != 0);
			const bool hasAsSdp = (mode == 2);
			rdna4vrr::VrrCaps caps = baseCaps;
			caps.dpAdaptiveSyncCapable = isDp;
			caps.dpAdaptiveSyncSdpSupported = hasAsSdp;

			MockVrrHw mock {};
			const uint32_t ob = otg * rdna4vrr::kSeg2OtgStride;
			const uint32_t db = dig * rdna4vrr::kSeg2DigStride;
			const uint32_t base2 = dcn41_allow_expected_segs[2];
			const uint32_t preSec = rdna4modeset::kDpSecStreamEnable |
			                        (1u << 4) | (1u << 8) | (1u << 12) |
			                        rdna4modeset::kDpSecGsp0Enable |
			                        rdna4modeset::kDpSecGsp3Enable;
			const uint32_t unrelatedOtgBits = 0x00000504u;
			const uint32_t unrelatedGlob2Bits = (3u << 25) | (1u << 10); // preserve MASTER_UPDATE_LOCK_SEL & GLOBAL_LOCK_EN
			const uint32_t unrelatedSec1Bits = 0x00000005u;
			const uint32_t unrelatedSec5Bits = 0x00420000u;
			const uint32_t unrelatedGen3Bits = 0x00330000u;
			mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl + db] = preSec;
			mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl1 + db] = unrelatedSec1Bits;
			mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl5 + db] = unrelatedSec5Bits;
			mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] = unrelatedGen3Bits;
			mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotal + ob] = nomVTotalReg;
			mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] = nomVTotalReg;
			mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] = nomVTotalReg;
			mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] = unrelatedOtgBits | 0x12340000u;
			mock.regs[base2 + rdna4vrr::kSeg2Otg0GlobalCtrl2 + ob] = unrelatedGlob2Bits | (5u << 16);

			const rdna4modeset::Hw hw = makeMockHw(&mock);
			rdna4aux::ActiveOutput out {};
			out.found = true;
			out.isDp = isDp;
			out.otg = otg;
			out.dig = dig;
			out.aux = dig;
			out.hpd = dig;
			out.auxValid = isDp;

			const auto r = rdna4vrr::configureVrrHardware(hw, out, caps, bounds);
			assert(r.ok && r.otgProgrammed && r.sdpUploaded);
			assert(r.dpcdMsaIgnored == isDp);
			assert(r.otg == otg && r.dig == dig);

			// Initial OTG bounds MUST be ACTIVE_FIXED (MAX == MIN == vTotalMinReg), NEVER wide-open vTotalMaxReg!
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] == bounds.vTotalMinReg);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] == bounds.vTotalMinReg);
			const uint32_t ctrl = mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob];
			assert(ctrl == (unrelatedOtgBits | rdna4vrr::kOtgVTotalMinSel | rdna4vrr::kOtgVTotalMaxSel |
			                rdna4vrr::kOtgSetVTotalMinMaskTrigA));
			assert((ctrl & rdna4vrr::kOtgForceLockOnEvent) == 0u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0TrigaCntl + ob] ==
			       (rdna4vrr::kOtgTrigaSourceManual | (otg << rdna4vrr::kOtgTrigaPipeShift) |
			        rdna4vrr::kOtgTrigaRisingEdge | rdna4vrr::kOtgTrigaClear));
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0GlobalCtrl2 + ob] ==
			       (unrelatedGlob2Bits | (otg << rdna4vrr::kOtgGlobalCtrl2ManualFlowSelShift)));
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0MasterLock + ob] == 0u);

			// Verify strict write ordering:
			//   - On DP: DPCD 0x0107 |= 0x80 strictly BEFORE OTG_MASTER_UPDATE_LOCK=1.
			//   - OTG_MASTER_UPDATE_LOCK=1 -> OTG_V_TOTAL_MAX -> OTG_V_TOTAL_MIN -> OTG_V_TOTAL_CONTROL -> LOCK=0.
			const int iLock = mock.findEventVal(rdna4vrr::kSeg2Otg0MasterLock + ob, 1u);
			const int iMax = mock.findEvent(rdna4vrr::kSeg2Otg0VTotalMax + ob);
			const int iMin = mock.findEvent(rdna4vrr::kSeg2Otg0VTotalMin + ob);
			const int iCtrl = mock.findEvent(rdna4vrr::kSeg2Otg0VTotalControl + ob);
			const int iUnlock = mock.findEventVal(rdna4vrr::kSeg2Otg0MasterLock + ob, 0u, static_cast<size_t>(iLock + 1));
			assert(iLock >= 0 && iMax > iLock && iMin > iMax && iCtrl > iMin && iUnlock > iCtrl);

			if (isDp) {
				// DPCD 0x0107 bit 7 set while preserving bit 4 (SPREAD_AMP=0x10 -> 0x90) strictly before OTG lock.
				assert(mock.dpcdDownspread == 0x90u);
				const int iDpcdEn = mock.findEventVal(0xffffffffu, 0x90u);
				assert(iDpcdEn >= 0 && iDpcdEn < iLock);

				const uint32_t sec = mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl + db];
				assert((sec & preSec) == preSec);
				assert((sec & rdna4vrr::kDpSecGsp2Enable) != 0u); // FreeSync SPD on GSP2 (bit 22)
				assert((sec & (1u << 24)) == 0u);                // MUST NEVER use reserved GSP4 (bit 24)!
				const uint32_t imm = mock.regs[base2 + rdna4modeset::kSeg2Vpg0ImmUpdate + db];
				assert((imm & (1u << 2)) != 0u);                 // VPG slot 2 used
				assert((imm & (1u << 4)) == 0u);                 // VPG slot 4 NEVER used on DP
				assert((imm & ((1u << 0) | (1u << 3) | (0xfu << 11))) == 0u);
				if (hasAsSdp) {
					assert(mock.vpgDataWords.size() == 18u); // slots 2 & 5
					assert((sec & rdna4vrr::kDpSecGsp5Enable) != 0u);
					assert((imm & (1u << 5)) != 0u);
					assert(mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl1 + db] ==
					       (unrelatedSec1Bits | rdna4vrr::kDpSecCntl1Gsp5LineRef));
					assert(mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl5 + db] ==
					       (unrelatedSec5Bits | rdna4vrr::kDpSecGsp5LineNum));
				} else {
					// DP 1.4 sink with DPCD 0x2214[0]==0 MUST NOT touch GSP5, CNTL1, or CNTL5!
					assert(mock.vpgDataWords.size() == 9u); // slot 2 only
					assert((sec & rdna4vrr::kDpSecGsp5Enable) == 0u);
					assert((imm & (1u << 5)) == 0u);
					assert(mock.findEvent(rdna4vrr::kSeg2Dp0SecCntl1 + db) < 0);
					assert(mock.findEvent(rdna4vrr::kSeg2Dp0SecCntl5 + db) < 0);
				}
			} else {
				assert(mock.vpgDataWords.size() == 9u); // HDMI slot 4
				assert(mock.dpcdWriteCount == 0u);
				const uint32_t gen0 = mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db];
				const uint32_t gen3 = mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db];
				assert((gen0 & 0x00030000u) == 0x00030000u);
				assert(gen3 == (unrelatedGen3Bits | rdna4vrr::kHdmiGeneric4LineNum));
				const int iGen3 = mock.findEvent(rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db);
				const int iGen0 = mock.findEvent(rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db);
				assert(iGen3 >= 0 && iGen0 > iGen3);
				assert(mock.regs.find(base2 + 0x20aau + db) == mock.regs.end());
			}

			// Teardown must restore fixed VTotal, clear DRR/TRIGA/SDPs, and clear DPCD 0x0107[7] AFTER OTG disable.
			const size_t evBeforeOff = mock.events.size();
			assert(rdna4vrr::disableVrrHardware(hw, out, nomVTotal));
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] == nomVTotalReg);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] == nomVTotalReg);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] == unrelatedOtgBits);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0TrigaCntl + ob] == 0u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Otg0MasterLock + ob] == 0u);

			const int iOffCtrl = mock.findEvent(rdna4vrr::kSeg2Otg0VTotalControl + ob, evBeforeOff);
			const int iOffMax = mock.findEvent(rdna4vrr::kSeg2Otg0VTotalMax + ob, evBeforeOff);
			const int iOffMin = mock.findEvent(rdna4vrr::kSeg2Otg0VTotalMin + ob, evBeforeOff);
			const int iOffUnlock = mock.findEventVal(rdna4vrr::kSeg2Otg0MasterLock + ob, 0u, evBeforeOff);
			assert(iOffCtrl >= 0 && iOffMax > iOffCtrl && iOffMin > iOffMax && iOffUnlock > iOffMin);

			if (isDp) {
				assert(mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl + db] == preSec);
				assert(mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl1 + db] == unrelatedSec1Bits);
				assert(mock.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl5 + db] == unrelatedSec5Bits);
				assert(mock.dpcdDownspread == 0x10u); // bit 7 cleared, SPREAD_AMP bit 4 preserved
				const int iDpcdDis = mock.findEventVal(0xffffffffu, 0x10u, evBeforeOff);
				assert(iDpcdDis > iOffUnlock); // DPCD clear STRICTLY AFTER OTG DRR disable!
			} else {
				assert((mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db] &
				        rdna4vrr::kHdmiGeneric4Mask) == 0u);
				assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] == unrelatedGen3Bits);
			}
		}
	}

	// HDMI Forum VRR sinks also get a VTEM: GENERIC6 on TMDS, VPG4 slot 12 on FRL.
	{
		uint8_t vtem[36] {};
		rdna4vrr::packHdmiVtem(bounds, vtem);
		const uint8_t want[15] = { 0x7f, 0xc0, 0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x01, 0x00, 0x04,
		                           0x01, static_cast<uint8_t>(timing.vSyncOffset), 0x00, 144u };
		assert(memcmp(vtem, want, sizeof(want)) == 0);
		rdna4edidmodes::DetailedTiming vicTiming {};
		assert(rdna4edidmodes::ctaVicTiming(118u, vicTiming)); // 3840x2160@120
		const auto vicBounds = rdna4vrr::computeVrrTimingBounds(vicTiming, baseCaps);
		assert(vicBounds.valid && vicBounds.baseVFront == 0u && vicBounds.baseRefreshHz == 0u);

		rdna4vrr::VrrCaps caps = baseCaps;
		caps.hasHdmiForumVrr = true;
		rdna4aux::ActiveOutput out {};
		out.found = true;
		out.otg = 1u;
		out.dig = 2u;
		const uint32_t base2 = dcn41_allow_expected_segs[2];
		const uint32_t base3 = dcn41_allow_expected_segs[3];
		const uint32_t db = out.dig * rdna4vrr::kSeg2DigStride;
		{
			MockVrrHw mock {};
			const rdna4modeset::Hw hw = makeMockHw(&mock);
			mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] = 0x00440000u;
			mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl4 + db] = 0x00550000u;
			assert(rdna4vrr::configureVrrHardware(hw, out, caps, bounds).ok);
			assert(mock.vpgDataWords.size() == 18u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db] == 0x03030000u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] == 0x00440002u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl4 + db] == 0x00550002u);
			assert(rdna4vrr::disableVrrHardware(hw, out, nomVTotal));
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db] == 0u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] == 0x00440000u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl4 + db] == 0x00550000u);
		}
		// TMDS rollback: if writing Ctrl0 fails after Ctrl3 + Ctrl4 succeeded, both Ctrl3 and Ctrl4 restore.
		{
			MockVrrHw mock {};
			const rdna4modeset::Hw hw = makeMockHw(&mock);
			mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] = 0x00440011u;
			mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl4 + db] = 0x00550022u;
			mock.failWriteSeg2Off = rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db;
			const auto r = rdna4vrr::configureVrrHardware(hw, out, caps, bounds);
			assert(!r.ok && !r.otgProgrammed);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] == 0x00440011u);
			assert(mock.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl4 + db] == 0x00550022u);
		}
		// FRL with both AMD VSDB + HF-VRR: VTEM in slot 12 (EMP bit set) and FreeSync SPD in slot 10 (non-EMP).
		{
			MockVrrHw mock {};
			const rdna4modeset::Hw hw = makeMockHw(&mock);
			mock.regs[base2 + rdna4modeset::kSeg2Otg0Control + out.otg * rdna4vrr::kSeg2OtgStride] =
			    DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT;
			assert(rdna4vrr::configureVrrHardware(hw, out, caps, bounds).ok);
			assert(mock.regs[base3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1] == 0x00030300u);
			assert(mock.regs[base3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + (rdna4vrr::kVpg4SlotVtem / 2u)] ==
			       (0x8000u | rdna4vrr::kHdmiVrrPacketLine));
			assert(mock.regs[base3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + (rdna4vrr::kVpg4SlotFreeSyncSpd / 2u)] ==
			       rdna4vrr::kHdmiVrrPacketLine);
			assert(mock.findEvent(rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db) < 0);
			assert(mock.vpgDataWords.empty());
			assert(rdna4vrr::disableVrrHardware(hw, out, nomVTotal));
			assert(mock.regs[base3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1] == 0u);
			assert(mock.findEvent(rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db) < 0);
		}
		// Non-AMD HDMI Forum VRR sink (hasAmdVsdb=false, hasHdmiForumVrr=true): VTEM only, no FreeSync SPD.
		{
			rdna4vrr::VrrCaps hfOnly = baseCaps;
			hfOnly.hasAmdVsdb = false;
			hfOnly.hasHdmiForumVrr = true;
			hfOnly.source = rdna4vrr::VrrSource::HdmiForumVsdb;

			// TMDS path: only GENERIC6 (VTEM), never GENERIC4 (FreeSync SPD).
			MockVrrHw mockTmds {};
			const rdna4modeset::Hw hwTmds = makeMockHw(&mockTmds);
			mockTmds.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] = 0x00440000u;
			mockTmds.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl4 + db] = 0x00550000u;
			assert(rdna4vrr::configureVrrHardware(hwTmds, out, hfOnly, bounds).ok);
			assert(mockTmds.vpgDataWords.size() == 9u);
			assert(mockTmds.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl0 + db] == rdna4vrr::kHdmiGeneric6Mask);
			assert(mockTmds.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl3 + db] == 0x00440000u);
			assert(mockTmds.regs[base2 + rdna4vrr::kSeg2Dig0HdmiGenPktCtrl4 + db] == 0x00550002u);

			// FRL path: only VPG4 slot 12 (VTEM, is_emp=true), never slot 10 (FreeSync SPD).
			MockVrrHw mockFrl {};
			const rdna4modeset::Hw hwFrl = makeMockHw(&mockFrl);
			mockFrl.regs[base2 + rdna4modeset::kSeg2Otg0Control + out.otg * rdna4vrr::kSeg2OtgStride] =
			    DCN41_OTG_OUT_MUX_HPO << DCN41_OTG_OUT_MUX_SHIFT;
			assert(rdna4vrr::configureVrrHardware(hwFrl, out, hfOnly, bounds).ok);
			assert(mockFrl.regs[base3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT_CONTROL1] == 0x00030000u);
			assert(mockFrl.regs[base3 + DCN41_SEG3_HDMI_TB_ENC_GEN_PKT0_1_LINE + (rdna4vrr::kVpg4SlotVtem / 2u)] ==
			       (0x8000u | rdna4vrr::kHdmiVrrPacketLine));
		}
	}

	// Negative 1: DP sink with dpAdaptiveSyncCapable == false fails closed with ZERO MMIO/AUX writes.
	{
		MockVrrHw noMsa {};
		const rdna4modeset::Hw hw = makeMockHw(&noMsa);
		rdna4vrr::VrrCaps caps = baseCaps;
		caps.dpAdaptiveSyncCapable = false;
		rdna4aux::ActiveOutput out {};
		out.found = true; out.isDp = true; out.otg = 0u; out.dig = 0u; out.aux = 0u; out.hpd = 0u; out.auxValid = true;
		const auto r = rdna4vrr::configureVrrHardware(hw, out, caps, bounds);
		assert(!r.ok && !r.sdpUploaded && !r.otgProgrammed && !r.dpcdMsaIgnored);
		assert(noMsa.events.empty() && noMsa.dpcdReadCount == 0u && noMsa.dpcdWriteCount == 0u);
	}

	// Negative 2: DPCD 0x0107 AUX write failure fails closed BEFORE touching any OTG register.
	{
		MockVrrHw auxFail {};
		auxFail.failDpcdWrite = true;
		const uint32_t base2 = dcn41_allow_expected_segs[2];
		auxFail.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin] = nomVTotalReg;
		auxFail.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax] = nomVTotalReg;
		auxFail.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl] = 0u;
		const rdna4modeset::Hw hw = makeMockHw(&auxFail);
		rdna4aux::ActiveOutput out {};
		out.found = true; out.isDp = true; out.otg = 0u; out.dig = 0u; out.aux = 0u; out.hpd = 0u; out.auxValid = true;
		const auto r = rdna4vrr::configureVrrHardware(hw, out, baseCaps, bounds);
		assert(!r.ok && !r.otgProgrammed && !r.dpcdMsaIgnored);
		assert(auxFail.dpcdWriteCount == 1u && auxFail.dpcdDownspread == 0x10u);
		assert(auxFail.findEvent(rdna4vrr::kSeg2Otg0MasterLock) < 0);
		assert(auxFail.findEvent(rdna4vrr::kSeg2Otg0VTotalControl) < 0);
	}

	// Negative 3: VPG SRAM stuck asleep fails closed BEFORE touching DPCD or OTG.
	{
		MockVrrHw stuck {};
		stuck.vpgStuckAsleep = true;
		const uint32_t base2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = 1u * rdna4vrr::kSeg2OtgStride;
		stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] = 1524u;
		stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] = 1524u;
		stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] = 0u;
		const rdna4modeset::Hw hw = makeMockHw(&stuck);
		rdna4aux::ActiveOutput out {};
		out.found = true; out.isDp = true; out.otg = 1u; out.dig = 2u; out.aux = 2u; out.hpd = 2u; out.auxValid = true;
		const auto failRes = rdna4vrr::configureVrrHardware(hw, out, baseCaps, bounds);
		assert(!failRes.ok && !failRes.sdpUploaded && !failRes.otgProgrammed && !failRes.dpcdMsaIgnored);
		assert(stuck.vpgDataWords.empty() && stuck.dpcdWriteCount == 0u);
		assert(stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] == 1524u);
		assert(stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] == 1524u);
		assert(stuck.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] == 0u);
	}

	// Negative 4: OTG_MASTER_UPDATE_LOCK stall fails closed and rolls back DPCD 0x0107.
	{
		MockVrrHw lockStall {};
		lockStall.stallMasterLock = true;
		const rdna4modeset::Hw hw = makeMockHw(&lockStall);
		rdna4aux::ActiveOutput out {};
		out.found = true; out.isDp = true; out.otg = 0u; out.dig = 0u; out.aux = 0u; out.hpd = 0u; out.auxValid = true;
		const auto failRes = rdna4vrr::configureVrrHardware(hw, out, baseCaps, bounds);
		assert(!failRes.ok && !failRes.otgProgrammed && !failRes.dpcdMsaIgnored);
		assert(lockStall.dpcdDownspread == 0x10u); // rolled back!
		assert(lockStall.regs[dcn41_allow_expected_segs[2] + rdna4vrr::kSeg2Otg0MasterLock] == 0u);
	}

	// Negative 5: Partial failure when DP_SEC_CNTL write fails rolls back CNTL1/CNTL5, OTG, AND DPCD 0x0107.
	{
		MockVrrHw partial {};
		const uint32_t base2 = dcn41_allow_expected_segs[2];
		const uint32_t ob = 2u * rdna4vrr::kSeg2OtgStride;
		const uint32_t db = 1u * rdna4vrr::kSeg2DigStride;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] = 2249u;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] = 2249u;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] = 0x00000100u;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0TrigaCntl + ob] = 0u;
		partial.regs[base2 + rdna4vrr::kSeg2Otg0GlobalCtrl2 + ob] = 0x04000000u;
		partial.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl1 + db] = 0x00000003u;
		partial.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl5 + db] = 0x00100000u;
		partial.failWriteSeg2Off = rdna4vrr::kSeg2Dp0SecCntl + db;
		rdna4vrr::VrrCaps dp2Caps = baseCaps;
		dp2Caps.dpAdaptiveSyncSdpSupported = true;
		const rdna4modeset::Hw hw = makeMockHw(&partial);
		rdna4aux::ActiveOutput out {};
		out.found = true; out.isDp = true; out.otg = 2u; out.dig = 1u; out.aux = 1u; out.hpd = 1u; out.auxValid = true;
		const auto failRes = rdna4vrr::configureVrrHardware(hw, out, dp2Caps, bounds);
		assert(!failRes.ok && !failRes.otgProgrammed && !failRes.dpcdMsaIgnored);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMin + ob] == 2249u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalMax + ob] == 2249u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0VTotalControl + ob] == 0x00000100u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0TrigaCntl + ob] == 0u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Otg0GlobalCtrl2 + ob] == 0x04000000u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl1 + db] == 0x00000003u);
		assert(partial.regs[base2 + rdna4vrr::kSeg2Dp0SecCntl5 + db] == 0x00100000u);
		assert(partial.dpcdDownspread == 0x10u);
	}
}

void testLiveOtgMatchAndSafePacingUpdates() {
	MockVrrHw mock {};
	const uint32_t base2 = dcn41_allow_expected_segs[2];
	const rdna4modeset::Hw hw = makeMockHw(&mock);

	// 1. Live OTG_V_TOTAL match guard (rejects boot firmware 60 Hz 2222 when expected 160 Hz 2200).
	mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotal] = 2221u; // live 2222 lines
	assert(rdna4vrr::liveOtgVTotalMatches(hw, 0u, 2222u));
	assert(!rdna4vrr::liveOtgVTotalMatches(hw, 0u, 2200u));
	assert(!rdna4vrr::liveOtgVTotalMatches(hw, 4u, 2222u));
	mock.regs[base2 + rdna4vrr::kSeg2Otg0VTotal] = 0xffffffffu;
	assert(!rdna4vrr::liveOtgVTotalMatches(hw, 0u, 2222u));

	// 2. updateVrrFixedTargetVTotal: increasing writes MAX before MIN; decreasing writes MIN before MAX.
	const uint32_t ob = 1u * rdna4vrr::kSeg2OtgStride;
	mock.events.clear();
	assert(rdna4vrr::updateVrrFixedTargetVTotal(hw, 1u, 2199u, 3500u));
	{
		const int iLock = mock.findEventVal(rdna4vrr::kSeg2Otg0MasterLock + ob, 1u);
		const int iMax = mock.findEventVal(rdna4vrr::kSeg2Otg0VTotalMax + ob, 3500u);
		const int iMin = mock.findEventVal(rdna4vrr::kSeg2Otg0VTotalMin + ob, 3500u);
		const int iUnlock = mock.findEventVal(rdna4vrr::kSeg2Otg0MasterLock + ob, 0u, static_cast<size_t>(iLock + 1));
		assert(iLock >= 0 && iMax > iLock && iMin > iMax && iUnlock > iMin);
	}

	mock.events.clear();
	assert(rdna4vrr::updateVrrFixedTargetVTotal(hw, 1u, 3500u, 2199u));
	{
		const int iLock = mock.findEventVal(rdna4vrr::kSeg2Otg0MasterLock + ob, 1u);
		const int iMin = mock.findEventVal(rdna4vrr::kSeg2Otg0VTotalMin + ob, 2199u);
		const int iMax = mock.findEventVal(rdna4vrr::kSeg2Otg0VTotalMax + ob, 2199u);
		const int iUnlock = mock.findEventVal(rdna4vrr::kSeg2Otg0MasterLock + ob, 0u, static_cast<size_t>(iLock + 1));
		assert(iLock >= 0 && iMin > iLock && iMax > iMin && iUnlock > iMax);
	}
}

void testFams2VrrMutualExclusionAndOsToggle() {
	// 1. Strict FAMS2 <-> VRR mutual-exclusion state machine across multiple pipes.
	rdna4vrr::Fams2VrrArbiterState st {};
	assert(rdna4vrr::arbiterInvariantHolds(st));
	assert(rdna4vrr::fams2PermittedWithVrr(st.vrrActiveMask));

	// Arm FAMS2 cleanly while VRR is off on all pipes.
	{
		const auto d = rdna4vrr::planFams2Arm(st);
		assert(d.action == rdna4vrr::Fams2VrrAction::AllowDirect && d.allowFams2Arm);
		assert(rdna4vrr::commitFams2Armed(st));
		st.uclkUnpinned = true;
		assert(st.fams2Armed && rdna4vrr::arbiterInvariantHolds(st));
	}

	// Arming VRR on pipe 0 while FAMS2 is armed & UCLK unpinned MUST require UCLK pin + FAMS2 disarm first.
	{
		const auto d = rdna4vrr::planVrrArmForPipe(st, 0u);
		assert(d.action == rdna4vrr::Fams2VrrAction::DisarmFams2ThenArmVrr);
		assert(d.disarmFams2First && d.pinUclkFirst && d.allowVrrArm);
		// Hard guard: commitVrrArmed MUST fail closed while FAMS2 is still armed!
		assert(!rdna4vrr::commitVrrArmed(st, 0u));
		assert(st.vrrActiveMask == 0u && st.fams2Armed);
		assert(rdna4vrr::arbiterInvariantHolds(st));

		// Disarm FAMS2 -> now commitVrrArmed succeeds on pipe 0.
		rdna4vrr::commitFams2Disarmed(st);
		assert(!st.fams2Armed && !st.uclkUnpinned);
		assert(rdna4vrr::commitVrrArmed(st, 0u));
		assert(st.vrrActiveMask == (1u << 0u));
		assert(rdna4vrr::arbiterInvariantHolds(st));
	}

	// While pipe 0 has VRR active, FAMS2 re-arm MUST be refused.
	{
		assert(!rdna4vrr::fams2PermittedWithVrr(st.vrrActiveMask));
		const auto d = rdna4vrr::planFams2Arm(st);
		assert(d.action == rdna4vrr::Fams2VrrAction::DenyFams2VrrActive && !d.allowFams2Arm);
		assert(!rdna4vrr::commitFams2Armed(st));
		assert(!st.fams2Armed && rdna4vrr::arbiterInvariantHolds(st));
	}

	// Arm VRR on secondary pipe 2 while pipe 0 is active (FAMS2 already disarmed).
	{
		const auto d = rdna4vrr::planVrrArmForPipe(st, 2u);
		assert(d.action == rdna4vrr::Fams2VrrAction::AllowDirect);
		assert(!d.disarmFams2First && !d.pinUclkFirst && d.allowVrrArm);
		assert(rdna4vrr::commitVrrArmed(st, 2u));
		assert(st.vrrActiveMask == ((1u << 0u) | (1u << 2u)));
		assert(rdna4vrr::arbiterInvariantHolds(st));
	}

	// Disarming pipe 0 while pipe 2 is still active MUST keep FAMS2 off.
	{
		const auto d = rdna4vrr::planVrrDisarmForPipe(st, 0u);
		assert(d.action == rdna4vrr::Fams2VrrAction::DisarmVrrKeepFams2Off && !d.allowFams2Arm);
		assert(rdna4vrr::commitVrrDisarmed(st, 0u));
		assert(st.vrrActiveMask == (1u << 2u));
		assert(!rdna4vrr::fams2PermittedWithVrr(st.vrrActiveMask));
		assert(!rdna4vrr::commitFams2Armed(st));
		assert(rdna4vrr::arbiterInvariantHolds(st));
	}

	// Disarming final VRR pipe 2 permits FAMS2 re-arm.
	{
		const auto d = rdna4vrr::planVrrDisarmForPipe(st, 2u);
		assert(d.action == rdna4vrr::Fams2VrrAction::DisarmVrrAllowFams2 && d.allowFams2Arm);
		assert(rdna4vrr::commitVrrDisarmed(st, 2u));
		assert(st.vrrActiveMask == 0u);
		assert(rdna4vrr::fams2PermittedWithVrr(st.vrrActiveMask));
		assert(rdna4vrr::planFams2Arm(st).action == rdna4vrr::Fams2VrrAction::AllowDirect);
		assert(rdna4vrr::commitFams2Armed(st));
		assert(st.fams2Armed && rdna4vrr::arbiterInvariantHolds(st));
	}

	// A secondary head that turned FAMS2 off but did not get VRR gives FAMS2 back.
	assert(rdna4vrr::secondaryVrrNeedsFams2Rearm(false, true, false, 0u));
	assert(rdna4vrr::secondaryVrrNeedsFams2Rearm(true, false, false, 0u));
	assert(!rdna4vrr::secondaryVrrNeedsFams2Rearm(false, false, false, 0u));
	assert(!rdna4vrr::secondaryVrrNeedsFams2Rearm(true, true, true, 1u << 2u));
	assert(!rdna4vrr::secondaryVrrNeedsFams2Rearm(true, true, false, 1u << 0u));

	// Invalid pipe index (>= 4) fails closed everywhere.
	{
		assert(rdna4vrr::planVrrArmForPipe(st, 4u).action == rdna4vrr::Fams2VrrAction::InvalidPipe);
		assert(rdna4vrr::planVrrDisarmForPipe(st, 4u).action == rdna4vrr::Fams2VrrAction::InvalidPipe);
		assert(!rdna4vrr::commitVrrArmed(st, 4u));
		assert(!rdna4vrr::commitVrrDisarmed(st, 4u));
		assert(rdna4vrr::arbiterInvariantHolds(st));
	}

	// 2. OS-level VRR attribute & verticalBlankingExtension helpers.
	{
		const auto timing = rdna4edidmodes::makeCvtRb2Timing(3840u, 2160u, 144u);
		rdna4vrr::VrrCaps caps {};
		caps.valid = true;
		caps.supported = true;
		caps.vMinHz = 48u;
		caps.vMaxHz = 144u;
		caps.dpAdaptiveSyncCapable = true;
		const auto bounds = rdna4vrr::computeVrrTimingBounds(timing, caps);
		assert(bounds.valid);
		const uint32_t ext = rdna4vrr::vrrVBlankExtensionLines(timing, caps);
		assert(ext == bounds.vTotalMax - bounds.nominalVTotal && ext > 0u);

		uint64_t val = 99ull;
		bool nextOn = false;
		// Gate off -> unsupported.
		assert(!rdna4vrr::vrrAttributeGet(false, caps, true, true, &val));
		assert(!rdna4vrr::vrrAttributeSetAllowed(false, caps, 1ull, &nextOn));
		// Gate on + supported -> 0 when off, 1 when enabled or active.
		assert(rdna4vrr::vrrAttributeGet(true, caps, false, false, &val) && val == 0ull);
		assert(rdna4vrr::vrrAttributeGet(true, caps, true, false, &val) && val == 1ull);
		assert(rdna4vrr::vrrAttributeGet(true, caps, false, true, &val) && val == 1ull);
		assert(rdna4vrr::vrrAttributeSetAllowed(true, caps, 0ull, &nextOn) && !nextOn);
		assert(rdna4vrr::vrrAttributeSetAllowed(true, caps, 1ull, &nextOn) && nextOn);
		assert(!rdna4vrr::vrrAttributeSetAllowed(true, caps, 2ull, &nextOn));

		// Non-VRR panel: allow clean 0 (disable) while rejecting 1 (enable).
		rdna4vrr::VrrCaps noVrr {};
		noVrr.valid = true;
		noVrr.supported = false;
		assert(!rdna4vrr::vrrAttributeGet(true, noVrr, false, false, &val));
		assert(rdna4vrr::vrrAttributeSetAllowed(true, noVrr, 0ull, &nextOn) && !nextOn);
		assert(!rdna4vrr::vrrAttributeSetAllowed(true, noVrr, 1ull, &nextOn));
	}
}

}  // namespace

int main() {
	testBootArgGate();
	testMalformedEdidFailClosed();
	testEdidVrrSources();
	testVrrTimingBoundsMatrix();
	testPackets();
	testHardwareProgramTeardownAndVpgSafety();
	testLiveOtgMatchAndSafePacingUpdates();
	testFams2VrrMutualExclusionAndOsToggle();
	printf("dcn_vrr_test: ALL PASS\n");
	return 0;
}
