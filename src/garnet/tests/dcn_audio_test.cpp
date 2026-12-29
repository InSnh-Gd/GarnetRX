// Offline host tests for DCN 4.01 DP/HDMI display audio:
// EDID CTA-861 SAD/SADB/monitor-name parsing, HDA ELD v2 builder, integer HDMI ACR (N/CTS)
// and DP M_aud/N_aud accuracy across generic timings & sample rates, Audio InfoFrame/SDP
// encoding, DCN 4.01 Azalia/AFMT/DIG/DP/HDMI register programming & teardown across DIG0..3,
// and strict register allowlist enforcement.

#include "dcn/dcn_audio_pure.h"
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

void initBaseEdid(uint8_t edid[256], uint8_t extCount, const char *monName,
                  uint8_t mfg0 = 0x10u, uint8_t mfg1 = 0xacu,
                  uint8_t prod0 = 0x34u, uint8_t prod1 = 0x12u) {
	memset(edid, 0, 256u);
	static constexpr uint8_t kHdr[8] = { 0x00u, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0x00u };
	memcpy(edid, kHdr, 8u);
	edid[8] = mfg0;
	edid[9] = mfg1;
	edid[10] = prod0;
	edid[11] = prod1;
	edid[18] = 1u;
	edid[19] = 4u;
	edid[20] = 0xa5u;
	edid[126] = extCount;
	if (monName) {
		uint8_t *d = edid + 54u;
		d[0] = 0u; d[1] = 0u; d[2] = 0u; d[3] = 0xfcu; d[4] = 0u;
		size_t n = strlen(monName);
		if (n > 13u) n = 13u;
		memcpy(d + 5u, monName, n);
		if (n < 13u) {
			d[5u + n] = 0x0au;
			for (size_t i = n + 1u; i < 13u; ++i) d[5u + i] = 0x20u;
		}
	}
	fixChecksum(edid);
}

void buildCtaAudioExt(uint8_t ext[128], bool basicAudio,
                      const uint8_t *sads, size_t sadBytes,
                      bool withSpeakerAlloc, uint8_t speakerAlloc) {
	memset(ext, 0, 128u);
	ext[0] = 0x02u;
	ext[1] = 0x03u;
	ext[3] = basicAudio ? 0x40u : 0x00u;
	size_t pos = 4u;
	if (sads && sadBytes > 0u) {
		ext[pos++] = static_cast<uint8_t>((1u << 5) | (sadBytes & 0x1fu));
		memcpy(ext + pos, sads, sadBytes);
		pos += sadBytes;
	}
	if (withSpeakerAlloc) {
		ext[pos++] = static_cast<uint8_t>((4u << 5) | 3u);
		ext[pos++] = speakerAlloc;
		ext[pos++] = 0u;
		ext[pos++] = 0u;
	}
	ext[2] = static_cast<uint8_t>(pos);
	fixChecksum(ext);
}

void testBootArgGate() {
	assert(rdna4audio::boot_arg_enabled(false, 0u));
	assert(rdna4audio::boot_arg_enabled(false, 1u));
	assert(!rdna4audio::boot_arg_enabled(true, 0u));
	assert(rdna4audio::boot_arg_enabled(true, 1u));
	assert(rdna4audio::boot_arg_enabled(true, 2u));
}

void testMalformedEdidFailClosed() {
	rdna4audio::EdidAudioCaps caps {};
	rdna4audio::EldPacket eld {};
	assert(!rdna4audio::parseEdidAudioCaps(nullptr, 256u, &caps));
	assert(!caps.valid && !caps.audioSupported);

	uint8_t bad[256] {};
	assert(!rdna4audio::parseEdidAudioCaps(bad, 64u, &caps));
	assert(!rdna4audio::parseEdidAudioCaps(bad, 256u, &caps));

	// Valid header but corrupted base checksum.
	initBaseEdid(bad, 1u, "TestDisp");
	bad[127] ^= 0x01u;
	assert(!rdna4audio::parseEdidAudioCaps(bad, 256u, &caps));
	assert(!caps.valid);
	assert(!rdna4audio::buildEld(caps, 1u, 0x1234ULL, &eld));
	assert(!eld.valid);

	// Valid base, corrupted CTA extension checksum -> base valid, audio unsupported.
	initBaseEdid(bad, 1u, "NoAudio");
	const uint8_t sad2ch[3] = { 0x09u, 0x07u, 0x07u };
	buildCtaAudioExt(bad + 128u, true, sad2ch, sizeof(sad2ch), true, 0x01u);
	bad[255] ^= 0xffu;
	assert(rdna4audio::parseEdidAudioCaps(bad, 256u, &caps));
	assert(caps.valid && !caps.audioSupported && caps.sadCount == 0u);
	assert(!rdna4audio::buildEld(caps, 1u, 0x1234ULL, &eld));
}

void testEdidParsingAndEldBuilder() {
	// 1. Stereo LPCM 32/44.1/48 kHz + 16/20/24-bit + FL/FR speaker alloc.
	uint8_t edid[256] {};
	initBaseEdid(edid, 1u, "GenericDP");
	const uint8_t sadStereo[3] = { 0x09u, 0x07u, 0x07u }; // LPCM 2ch, 32/44.1/48k, 16/20/24b
	buildCtaAudioExt(edid + 128u, true, sadStereo, sizeof(sadStereo), true, 0x01u);

	rdna4audio::EdidAudioCaps caps {};
	assert(rdna4audio::parseEdidAudioCaps(edid, sizeof(edid), &caps));
	assert(caps.valid && caps.audioSupported && caps.basicAudio);
	assert(caps.sadCount == 1u);
	assert(caps.sads[0].format == rdna4audio::kFormatLpcm);
	assert(caps.sads[0].maxChannels == 2u);
	assert(caps.lpcmRateMask == 0x07u);
	assert(caps.lpcmBitMask == 0x07u);
	assert(caps.speakerAlloc == 0x01u);
	assert(strcmp(caps.monitorName, "GenericDP") == 0);
	assert(rdna4audio::choosePreferredSampleRate(caps) == 48000u);

	rdna4audio::EldPacket eld {};
	const uint64_t portId = 0x0102030405060708ULL;
	assert(rdna4audio::buildEld(caps, /*connType=DP*/1u, portId, &eld));
	assert(eld.valid);
	assert((eld.length % 4u) == 0u);
	assert(eld.bytes[0] == (2u << 3)); // ELD v2
	assert(eld.bytes[2] == static_cast<uint8_t>((eld.length - 4u) / 4u));
	assert((eld.bytes[4] >> 5) == 3u); // CEA v3
	assert((eld.bytes[4] & 0x1fu) == 9u); // strlen("GenericDP")
	assert((eld.bytes[5] >> 4) == 1u); // 1 SAD
	assert(((eld.bytes[5] >> 2) & 3u) == 1u); // DisplayPort
	assert(eld.bytes[7] == 0x01u); // Speaker alloc
	assert(eld.bytes[8] == 0x08u && eld.bytes[15] == 0x01u); // Port ID LE64
	assert(eld.bytes[16] == 0x10u && eld.bytes[17] == 0xacu);
	assert(eld.bytes[18] == 0x34u && eld.bytes[19] == 0x12u);
	assert(memcmp(eld.bytes + 20u, "GenericDP", 9u) == 0);
	assert(memcmp(eld.bytes + 29u, sadStereo, 3u) == 0);

	// 2. 7.1 surround LPCM (up to 192 kHz) + AC3 + DTS SADs on HDMI.
	initBaseEdid(edid, 1u, "AvReceiver");
	const uint8_t sadMulti[9] = {
		0x0fu, 0x7fu, 0x07u, // LPCM 8ch, all 7 rates (32..192k), 16/20/24-bit
		0x15u, 0x07u, 0x50u, // AC3 6ch, 32/44.1/48k
		0x3du, 0x1fu, 0xc0u, // DTS 6ch, 32..96k
	};
	buildCtaAudioExt(edid + 128u, true, sadMulti, sizeof(sadMulti), true, 0x4fu);
	assert(rdna4audio::parseEdidAudioCaps(edid, sizeof(edid), &caps));
	assert(caps.sadCount == 3u && caps.maxChannels == 8u && caps.lpcmRateMask == 0x7fu);
	assert(rdna4audio::buildEld(caps, /*connType=HDMI*/0u, 0x42ULL, &eld));
	assert((eld.bytes[5] >> 4) == 3u && ((eld.bytes[5] >> 2) & 3u) == 0u);
	assert(eld.bytes[7] == 0x4fu);

	char rateStr[96] {};
	rdna4audio::formatSampleRates(caps.lpcmRateMask, rateStr, sizeof(rateStr));
	assert(strcmp(rateStr, "32000,44100,48000,88200,96000,176400,192000") == 0);

	// 3. Basic audio flag without explicit SADs.
	initBaseEdid(edid, 1u, "BasicSink");
	buildCtaAudioExt(edid + 128u, true, nullptr, 0u, false, 0u);
	assert(rdna4audio::parseEdidAudioCaps(edid, sizeof(edid), &caps));
	assert(caps.audioSupported && caps.maxChannels == 2u && caps.speakerAlloc == 0x01u);
	assert(caps.lpcmRateMask == (rdna4audio::kRateBit32k | rdna4audio::kRateBit44k1 | rdna4audio::kRateBit48k));
}

void testHdmiAcrAndDpMnIntegerAccuracy() {
	// Test standard CEA/HDMI clocks + generic high-refresh clocks across 32..192 kHz.
	static constexpr uint64_t kPixelClocks[] = {
		25174825ULL,    // 480p59.94
		74175824ULL,    // 720p59.94
		74250000ULL,    // 720p60
		148351648ULL,   // 1080p59.94
		148500000ULL,   // 1080p60
		296703297ULL,   // 1080p119.88 / 4K29.97
		297000000ULL,   // 1080p120 / 4K30
		586000000ULL,   // 1440p144 CVT-RB2
		593406593ULL,   // 4K59.94
		594000000ULL,   // 4K60
		1188000000ULL,  // 4K120
		1408000000ULL,  // 4K160 CVT-RB2
	};
	static constexpr uint32_t kRates[] = { 32000u, 44100u, 48000u, 88200u, 96000u, 176400u, 192000u };

	for (uint64_t pclk : kPixelClocks) {
		for (uint32_t fs : kRates) {
			const rdna4audio::AcrParams acr = rdna4audio::computeHdmiAcr(pclk, fs);
			assert(acr.valid);
			assert(acr.n > 0u && acr.n <= rdna4audio::kHdmiAcrNMask);
			assert(acr.cts > 0u && acr.cts <= rdna4audio::kHdmiAcrCtsMask);

			// Verify integer accuracy: |pclk * N - 128 * fs * CTS| / (128 * fs * CTS) < 50 ppm.
			// Split with 64-bit safe quotient/remainder check.
			const uint64_t target128Fs = 128ULL * fs;
			const uint64_t recovered = rdna4audio::mulDivRoundU64(pclk, acr.n, acr.cts);
			const uint64_t err = (recovered >= target128Fs) ? (recovered - target128Fs) : (target128Fs - recovered);
			// 50 ppm of target128Fs
			assert(err * 1000000ULL <= target128Fs * 50ULL);
		}
	}

	// Verify exact HDMI Table 7-1..7-3 canonical values for 148.5 MHz and 297 MHz at 48 kHz.
	const auto acr1080p48 = rdna4audio::computeHdmiAcr(148500000ULL, 48000u);
	assert(acr1080p48.n == 6144u && acr1080p48.cts == 148500u);
	const auto acr4k30_44 = rdna4audio::computeHdmiAcr(297000000ULL, 44100u);
	assert(acr4k30_44.n == 6272u && acr4k30_44.cts == 330000u);
	const auto acrNtsc48 = rdna4audio::computeHdmiAcr(148351648ULL, 48000u);
	assert(acrNtsc48.n == 5824u && acrNtsc48.cts == 140625u);

	// Invalid rates / pixel clocks fail closed.
	assert(!rdna4audio::computeHdmiAcr(0ULL, 48000u).valid);
	assert(!rdna4audio::computeHdmiAcr(148500000ULL, 22050u).valid);

	// DisplayPort M_aud / N_aud across RBR/HBR/HBR2/HBR3.
	static constexpr uint8_t kDpCodes[] = { 0x06u, 0x0au, 0x14u, 0x1eu };
	for (uint8_t code : kDpCodes) {
		const uint64_t symClkHz = static_cast<uint64_t>(rdna4aux::linkCodeToRateKbps(code)) * 100ULL;
		for (uint32_t fs : kRates) {
			const auto mn = rdna4audio::computeDpAudioMN(symClkHz, fs);
			assert(mn.valid && mn.nAud == rdna4audio::kDpSecAudNDefault && mn.mAud > 0u);
			// Verify M_aud / N_aud matches (512 * fs) / symClkHz within 1 LSB.
			const uint64_t expected = rdna4audio::mulDivRoundU64(512ULL * fs, mn.nAud, symClkHz);
			assert(mn.mAud == expected);
		}
	}
}

void testPacketsAndIec60958() {
	rdna4audio::AudioInfoFrame af {};
	rdna4audio::packHdmiAudioInfoFrame(2u, 0x01u, &af);
	assert(af.bytes[0] == 0x84u && af.bytes[1] == 0x01u && af.bytes[2] == 0x0au);
	assert(af.bytes[4] == 1u && af.bytes[7] == 0x00u);
	uint32_t sum = 0u;
	for (uint8_t b : af.bytes) sum += b;
	assert((sum & 0xffu) == 0u);

	rdna4audio::packHdmiAudioInfoFrame(6u, 0x0fu, &af);
	assert(af.bytes[4] == 5u && af.bytes[7] == 0x0bu);
	sum = 0u;
	for (uint8_t b : af.bytes) sum += b;
	assert((sum & 0xffu) == 0u);

	uint8_t dpSdp[36] {};
	rdna4audio::packDpAudioInfoFrameSdp(8u, 0x4fu, dpSdp);
	assert(dpSdp[0] == 0x00u && dpSdp[1] == 0x84u && dpSdp[2] == 0x1bu && dpSdp[3] == 0x44u);
	assert(dpSdp[4] == 7u && dpSdp[7] == 0x13u);

	uint32_t cs0 = 0u, cs1 = 0u;
	rdna4audio::buildIec60958Status(48000u, 24u, &cs0, &cs1);
	assert(((cs0 >> 24) & 0x0fu) == 0x02u);
	assert(((cs0 >> 20) & 0x0fu) == 1u);
	assert(cs1 == (rdna4audio::kAfmt60958ChannelR | 0x0bu));
	rdna4audio::buildIec60958Status(192000u, 16u, &cs0, &cs1);
	assert(((cs0 >> 24) & 0x0fu) == 0x0eu);
	assert(cs1 == (rdna4audio::kAfmt60958ChannelR | 0x02u));
}

void testAzaliaAllowlistBoundaries() {
	// Accept all 12 valid DMU seg2 AZF0ENDPOINT0..5 INDEX/DATA registers.
	for (uint32_t ep = 0u; ep < rdna4audio::kMaxAzaliaEndpoints; ++ep) {
		assert(rdna4audio::isAzaliaEndpointSeg2(rdna4audio::azaliaEpIndexReg(ep)));
		assert(rdna4audio::isAzaliaEndpointSeg2(rdna4audio::azaliaEpDataReg(ep)));
		// Adjacent gaps inside stride 6 must be rejected.
		assert(!rdna4audio::isAzaliaEndpointSeg2(rdna4audio::azaliaEpIndexReg(ep) + 2u));
		assert(!rdna4audio::isAzaliaEndpointSeg2(rdna4audio::azaliaEpIndexReg(ep) + 5u));
	}
	// Reject endpoint 6+, seg0 low-page overlaps, ODM hazard, SMU, PSP.
	assert(!rdna4audio::isAzaliaEndpointSeg2(rdna4audio::azaliaEpIndexReg(6u)));
	assert(!rdna4audio::isAzaliaEndpointSeg2(0x0012u));
	assert(!rdna4audio::isAzaliaEndpointSeg2(0x0014u));
	assert(!rdna4audio::isAzaliaEndpointSeg2(0x0020u));
	assert(!rdna4audio::isAzaliaEndpointSeg2(rdna4modeset::kSeg2OdmMemPwrCtrl2));
	assert(!rdna4audio::isAzaliaEndpointSeg2(0x16282u));
}

struct MockAudioRegs {
	std::unordered_map<uint32_t, uint32_t> regs;
	std::unordered_map<uint32_t, uint32_t> seg1Regs;
	std::unordered_map<uint32_t, uint32_t> azData[rdna4audio::kMaxAzaliaEndpoints];
	uint32_t azIndices[rdna4audio::kMaxAzaliaEndpoints] {};
	std::vector<std::pair<uint32_t, uint32_t>> seg1Writes;
	std::vector<std::pair<uint32_t, uint32_t>> seg2Writes;
	std::vector<std::pair<uint32_t, uint32_t>> azWrites;
	bool denyUnlisted { true };
};

uint32_t mockRdSeg1(void *c, uint32_t off) {
	auto *m = static_cast<MockAudioRegs *>(c);
	auto it = m->seg1Regs.find(off);
	return (it != m->seg1Regs.end()) ? it->second : 0u;
}

bool mockWrSeg1(void *c, uint32_t off, uint32_t val) {
	auto *m = static_cast<MockAudioRegs *>(c);
	const uint32_t absDw = dcn41_allow_expected_segs[1] + off;
	if (m->denyUnlisted && !absAllowed(absDw)) return false;
	m->seg1Regs[off] = val;
	m->seg1Writes.push_back({ off, val });
	return true;
}

uint32_t mockRdSeg2(void *c, uint32_t off) {
	auto *m = static_cast<MockAudioRegs *>(c);
	assert(off != rdna4modeset::kSeg2OdmMemPwrCtrl2);
	if (rdna4audio::isAzaliaEndpointSeg2(off)) {
		const uint32_t rel = off - rdna4audio::kSeg2AzEp0Index;
		const uint32_t ep = rel / rdna4audio::kSeg2AzEpStride;
		if (ep < rdna4audio::kMaxAzaliaEndpoints &&
		    (rel % rdna4audio::kSeg2AzEpStride) == 1u) {
			auto it = m->azData[ep].find(m->azIndices[ep]);
			return (it != m->azData[ep].end()) ? it->second : 0u;
		}
	}
	auto it = m->regs.find(off);
	return (it != m->regs.end()) ? it->second : 0u;
}

bool mockWrSeg2(void *c, uint32_t off, uint32_t val) {
	auto *m = static_cast<MockAudioRegs *>(c);
	const uint32_t absDw = dcn41_allow_expected_segs[2] + off;
	if (m->denyUnlisted && !absAllowed(absDw)) return false;
	m->regs[off] = val;
	m->seg2Writes.push_back({ off, val });
	return true;
}

bool mockWrAzalia(void *c, uint32_t off, uint32_t val) {
	auto *m = static_cast<MockAudioRegs *>(c);
	if (!rdna4audio::isAzaliaEndpointSeg2(off)) return false;
	const uint32_t absDw = dcn41_allow_expected_segs[2] + off;
	// Verify Azalia seg2 offsets never collide with hard-deny or named deny blocks.
	for (uint32_t i = 0u; i < DCN41_HARD_DENY_COUNT; ++i) {
		assert(!(absDw >= dcn41_hard_deny[i].abs_lo && absDw <= dcn41_hard_deny[i].abs_hi));
	}
	for (uint32_t i = 0u; i < DCN41_DENY_BLOCK_COUNT; ++i) {
		assert(!(absDw >= dcn41_deny_blocks[i].abs_lo && absDw <= dcn41_deny_blocks[i].abs_hi));
	}
	const uint32_t rel = off - rdna4audio::kSeg2AzEp0Index;
	const uint32_t ep = rel / rdna4audio::kSeg2AzEpStride;
	if (ep < rdna4audio::kMaxAzaliaEndpoints) {
		if ((rel % rdna4audio::kSeg2AzEpStride) == 0u) {
			m->azIndices[ep] = val;
		} else {
			m->azData[ep][m->azIndices[ep]] = val;
		}
	}
	m->regs[off] = val;
	m->azWrites.push_back({ off, val });
	return true;
}

void testHardwareProgramAndTeardownMatrix() {
	// Verify real dcn_4_1_0_sh_mask.h register & bitfield constants.
	static_assert(rdna4audio::kAzIxSpeakerAlloc == 0x0025u, "CHANNEL_SPEAKER index");
	static_assert(rdna4audio::kAzIxAudioDesc0 == 0x0028u, "AUDIO_DESCRIPTOR0 index");
	static_assert(rdna4audio::kAzIxSinkInfo0 == 0x003au, "SINK_INFO0 index");
	static_assert(rdna4audio::kAzIxHotPlugCtrl == 0x0054u, "HOT_PLUG_CONTROL index");
	static_assert(rdna4audio::kAfmtAudioInfoUpdate == 0x00000080u, "AFMT_AUDIO_INFO_UPDATE bit 7");
	static_assert(rdna4audio::kHdmiAcrAutoSend == 0x00001000u, "HDMI_ACR_AUTO_SEND bit 12");
	static_assert(rdna4audio::kHdmiAcrAudioPriority == 0x80000000u, "HDMI_ACR_AUDIO_PRIORITY bit 31");
	static_assert(rdna4audio::kHdmiAcrCtsShift == 12u, "HDMI_ACR_CTS bits [31:12]");

	uint8_t edid[256] {};
	initBaseEdid(edid, 1u, "MatrixSink");
	const uint8_t sad[3] = { 0x09u, 0x07u, 0x07u };
	buildCtaAudioExt(edid + 128u, true, sad, sizeof(sad), true, 0x01u);
	rdna4audio::EdidAudioCaps caps {};
	assert(rdna4audio::parseEdidAudioCaps(edid, sizeof(edid), &caps));

	// Exercise EVERY DIG (0..3) in both DP (with existing HDR10+VRR+DSC bits!) and HDMI TMDS modes.
	for (uint32_t dig = 0u; dig < 4u; ++dig) {
		for (int isDp = 0; isDp <= 1; ++isDp) {
			MockAudioRegs mock {};
			const uint32_t db = dig * rdna4audio::kSeg2DigStride;
			// Pre-populate DP_SEC_CNTL with HDR10 (GSP0/GSP3) + VRR (GSP4/GSP5 bits 24/25) + STREAM_EN.
			const uint32_t preSec = rdna4modeset::kDpSecStreamEnable |
			                        rdna4modeset::kDpSecGsp0Enable |
			                        rdna4modeset::kDpSecGsp3Enable |
			                        (1u << 24) | (1u << 25);
			mock.regs[rdna4audio::kSeg2Dp0SecCntl + db] = preSec;
			// Pre-populate HDMI_AUDIO_PACKET_CONTROL upper bits to verify they are preserved.
			mock.regs[rdna4audio::kSeg2Dig0HdmiAudPktCtrl + db] = 0x00aa0000u;
			// Pre-populate HDMI_ACR_SELECT non-zero to verify auto-select clears bits [5:4].
			mock.regs[rdna4audio::kSeg2Dig0HdmiAcrPktCtrl + db] = 0x00000010u;
			mock.regs[rdna4audio::kSeg2Afmt0PktCtrl2 + db] = 0x10000001u;
			mock.regs[rdna4audio::kSeg2Afmt0MemPwr + db] = 0x00000130u;
			mock.azData[dig][rdna4audio::kAzIxHotPlugCtrl] =
			    rdna4audio::kAzHotPlugClockOnState;
			mock.seg1Regs[rdna4audio::kSeg1AudioDtoSource] = 0x10000030u;

			rdna4aux::ActiveOutput out {};
			out.found = true;
			out.isDp = (isDp != 0);
			out.otg = dig;
			out.dig = dig;
			out.link = dig;

			const rdna4audio::AudioHw hw {
				&mock, mockRdSeg1, mockWrSeg1, mockRdSeg2, mockWrSeg2,
				mockWrAzalia, 600000u
			};
			const uint64_t pclk = isDp ? 1408000000ULL : 594000000ULL;
			const auto res = rdna4audio::configureDisplayAudio(hw, out, caps, pclk, 0x1eu);
			assert(res.ok);
			assert(res.azaliaProgrammed && res.afmtProgrammed && res.transportProgrammed);
			assert(res.dig == dig && res.endpoint == dig && res.sampleRateHz == 48000u);
			assert(!mock.seg2Writes.empty() && mock.azWrites.size() == 37u);

			// DCCG wall clock: source first, then module and phase.
			const uint32_t dtoSource = isDp ? 0x10000010u : (0x10000000u | dig);
			const uint32_t dtoModule = isDp ? 6000000u : 5940000u;
			assert(mock.seg1Writes.size() == 3u);
			assert(mock.seg1Writes[0].first == rdna4audio::kSeg1AudioDtoSource &&
			       mock.seg1Writes[0].second == dtoSource);
			assert(mock.seg1Writes[1].first ==
			       (isDp ? rdna4audio::kSeg1AudioDto1Module : rdna4audio::kSeg1AudioDto0Module) &&
			       mock.seg1Writes[1].second == dtoModule);
			assert(mock.seg1Writes[2].first ==
			       (isDp ? rdna4audio::kSeg1AudioDto1Phase : rdna4audio::kSeg1AudioDto0Phase) &&
			       mock.seg1Writes[2].second == rdna4audio::kAudioDtoPhase100Hz);

			// Verify exact Azalia indirect index/data pairs (NO bogus bit-8 shift!).
			const uint32_t azIdxReg = rdna4audio::azaliaEpIndexReg(dig);
			const uint32_t azDatReg = rdna4audio::azaliaEpDataReg(dig);
			const uint32_t conn = isDp ? rdna4audio::kAzSpeakerDpConnection
			                           : rdna4audio::kAzSpeakerHdmiConnection;
			assert(mock.azWrites[0].first == azIdxReg && mock.azWrites[0].second == 0x0054u);
			assert(mock.azWrites[1].first == azIdxReg && mock.azWrites[1].second == 0x0054u);
			assert(mock.azWrites[2].first == azDatReg &&
			       mock.azWrites[2].second ==
			           (rdna4audio::kAzHotPlugClockOnState |
			            rdna4audio::kAzHotPlugClockGatingDis));
			assert(mock.azWrites[3].first == azIdxReg && mock.azWrites[3].second == 0x0025u);
			assert(mock.azWrites[4].first == azIdxReg && mock.azWrites[4].second == 0x0025u);
			assert(mock.azWrites[5].first == azDatReg && mock.azWrites[5].second == (1u | conn));
			assert(mock.azWrites[6].first == azIdxReg && mock.azWrites[6].second == 0x0028u);
			assert(mock.azWrites[7].first == azDatReg && mock.azWrites[7].second == 0x07070701u);
			assert(mock.azWrites[8].second == 0x0029u && mock.azWrites[9].second == 0u);
			assert(mock.azWrites[34].first == azIdxReg && mock.azWrites[34].second == 0x0054u);
			assert(mock.azWrites[35].first == azIdxReg && mock.azWrites[35].second == 0x0054u);
			assert(mock.azWrites[36].first == azDatReg &&
			       mock.azWrites[36].second ==
			           (rdna4audio::kAzHotPlugClockOnState |
			            rdna4audio::kAzHotPlugAudioEnabled));

			// Verify DIG_AFMT_CNTL clock bit, AFMT source binding, and AFMT_AUDIO_INFO_UPDATE bit 7.
			assert((mock.regs[rdna4audio::kSeg2Dig0AfmtCntl + db] & rdna4audio::kDigAfmtAudioClockEn) != 0u);
			assert((mock.regs[rdna4audio::kSeg2Afmt0SrcCtrl + db] & rdna4audio::kAfmtAudioSrcSelectMask) == dig);
			assert(mock.regs[rdna4audio::kSeg2Afmt0MemPwr + db] == 0x00000101u);
			assert((mock.regs[rdna4audio::kSeg2Afmt0PktCtrl2 + db] & 0x10000001u) == 0u);
			assert(((mock.regs[rdna4audio::kSeg2Afmt0PktCtrl2 + db] >> 8) & 0xffu) == 0x03u);
			assert(mock.regs[rdna4audio::kSeg2Afmt0Iec60958_0 + db] == 0x02100004u);
			assert(mock.regs[rdna4audio::kSeg2Afmt0Iec60958_1 + db] == 0x00200002u);
			assert((mock.regs[rdna4audio::kSeg2Afmt0PktCtrl + db] & rdna4audio::kAfmtAudioSampleSend) != 0u);
			assert((mock.regs[rdna4audio::kSeg2Afmt0InfoCtrl0 + db] & 0x00000080u) == 0x00000080u);
			assert((mock.regs[rdna4audio::kSeg2Afmt0InfoCtrl0 + db] & 0x00000002u) == 0u);

			if (isDp) {
				const uint32_t sec = mock.regs[rdna4audio::kSeg2Dp0SecCntl + db];
				assert((sec & preSec) == preSec); // Preserved HDR/VRR/STREAM_EN
				assert((sec & rdna4audio::kDpSecAspEnable) != 0u);
				assert((sec & rdna4audio::kDpSecAtpEnable) != 0u);
				assert((sec & rdna4audio::kDpSecAipEnable) != 0u);
				assert(mock.regs[rdna4audio::kSeg2Dp0SecAudN + db] == rdna4audio::kDpSecAudNDefault);
			} else {
				// HDMI ACR CTS must live in bits [31:12] (<< 12), low 12 bits zero.
				assert(mock.regs[rdna4audio::kSeg2Dig0HdmiAcr48_1 + db] == 6144u);
				assert(mock.regs[rdna4audio::kSeg2Dig0HdmiAcr48_0 + db] == (594000u << 12));
				assert((mock.regs[rdna4audio::kSeg2Dig0HdmiAcr48_0 + db] & 0xfffu) == 0u);
				assert((mock.regs[rdna4audio::kSeg2Dig0HdmiAcr32_0 + db] & 0xfffu) == 0u);
				assert((mock.regs[rdna4audio::kSeg2Dig0HdmiAcr44_0 + db] & 0xfffu) == 0u);

				// HDMI_ACR_PACKET_CONTROL: AUTO_SEND=bit12, AUDIO_PRIORITY=bit31, SELECT[5:4]=0, SEND[0]=0.
				const uint32_t acrCtrl = mock.regs[rdna4audio::kSeg2Dig0HdmiAcrPktCtrl + db];
				assert((acrCtrl & 0x00001000u) == 0x00001000u);
				assert((acrCtrl & 0x80000000u) == 0x80000000u);
				assert((acrCtrl & 0x00000031u) == 0u);

				// HDMI_AUDIO_PACKET_CONTROL: only DELAY_EN[5:4] updated, upper bits preserved.
				assert(mock.regs[rdna4audio::kSeg2Dig0HdmiAudPktCtrl + db] == 0x00aa0010u);
				assert((mock.regs[rdna4audio::kSeg2Dig0HdmiInfoCtrl0 + db] & rdna4audio::kHdmiAudioInfoSend) != 0u);
			}

			// Teardown must clear audio bits while leaving preSec (HDR/VRR/DSC stream) untouched!
			assert(rdna4audio::disableDisplayAudio(hw, out, res.endpoint));
			assert((mock.regs[rdna4audio::kSeg2Afmt0PktCtrl + db] & rdna4audio::kAfmtAudioSampleSend) == 0u);
			if (isDp) {
				assert(mock.regs[rdna4audio::kSeg2Dp0SecCntl + db] == preSec);
			} else {
				assert((mock.regs[rdna4audio::kSeg2Dig0HdmiInfoCtrl0 + db] & rdna4audio::kHdmiAudioInfoSend) == 0u);
				assert((mock.regs[rdna4audio::kSeg2Dig0HdmiAcrPktCtrl + db] & 0x00001000u) == 0u);
			}
		}
	}

	// Verify 4-channel override enables all 4 channels (0x0f << 8) and 16-bit IEC 60958 word length.
	{
		MockAudioRegs mock {};
		rdna4aux::ActiveOutput out {};
		out.found = true;
		out.isDp = true;
		out.otg = 1u;
		out.dig = 1u;
		out.link = 1u;
		const uint32_t db = 1u * rdna4audio::kSeg2DigStride;
		const rdna4audio::AudioHw hw {
			&mock, mockRdSeg1, mockWrSeg1, mockRdSeg2, mockWrSeg2,
			mockWrAzalia, 600000u
		};
		rdna4audio::AudioConfig cfg4 {};
		cfg4.sampleRateHz = 96000u;
		cfg4.channels = 4u;
		cfg4.bitsPerSample = 16u;
		cfg4.speakerAlloc = 0x07u;
		cfg4.endpoint = 1u;
		const auto r4 = rdna4audio::configureDisplayAudio(hw, out, caps, 594000000ULL, 0x1eu, &cfg4);
		assert(r4.ok && r4.sampleRateHz == 96000u);
		assert(((mock.regs[rdna4audio::kSeg2Afmt0PktCtrl2 + db] >> 8) & 0xffu) == 0x0fu);
		assert(mock.regs[rdna4audio::kSeg2Afmt0Iec60958_1 + db] == 0x00200002u);
	}
}

void testAudioRateCacheAndReplay() {
	rdna4audio::EdidAudioCaps caps {};
	caps.valid = true;
	caps.audioSupported = true;
	caps.maxChannels = 6u;
	caps.lpcmRateMask = rdna4audio::kRateBit44k1 | rdna4audio::kRateBit48k | rdna4audio::kRateBit96k;

	rdna4audio::AudioRateCache cache {};
	uint32_t ep = 99u;
	assert(!rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 1u, &ep));

	// Wildcard endpoint follows active endpoint across modeset/HPD.
	assert(rdna4audio::recordAudioRateRequest(cache, 96000u, 2u, 0xFFFFFFFFu));
	assert(rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 0u, &ep) && ep == 0u);
	assert(rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 2u, &ep) && ep == 2u);

	// Gate off, output absent, or unsupported sink suppresses replay without clearing cache.
	assert(!rdna4audio::shouldReplayAudioRate(cache, false, true, caps, 2u));
	assert(!rdna4audio::shouldReplayAudioRate(cache, true, false, caps, 2u));
	rdna4audio::EdidAudioCaps noAudio = caps;
	noAudio.audioSupported = false;
	assert(!rdna4audio::shouldReplayAudioRate(cache, true, true, noAudio, 2u));
	// Once gate/output/sink return, cached request replays again.
	assert(rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 2u, &ep) && ep == 2u);

	// Explicit endpoint matches only its own endpoint.
	assert(rdna4audio::recordAudioRateRequest(cache, 44100u, 6u, 1u));
	assert(rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 1u, &ep) && ep == 1u);
	assert(!rdna4audio::shouldReplayAudioRate(cache, true, true, caps, 2u));

	// Sink downgrade (maxChannels 6 -> 2 or missing rate) declines replay safely.
	rdna4audio::EdidAudioCaps stereoOnly = caps;
	stereoOnly.maxChannels = 2u;
	assert(!rdna4audio::shouldReplayAudioRate(cache, true, true, stereoOnly, 1u));

	// Invalid request must fail closed and leave prior valid cache intact.
	assert(!rdna4audio::recordAudioRateRequest(cache, 22050u, 2u, 1u));
	assert(!rdna4audio::recordAudioRateRequest(cache, 48000u, 3u, 1u));
	assert(!rdna4audio::recordAudioRateRequest(cache, 48000u, 2u, rdna4audio::kMaxAzaliaEndpoints));
	assert(cache.valid && cache.requestedRateHz == 44100u &&
	       cache.requestedChannels == 6u && cache.requestedEndpoint == 1u);
}

void testLiveAudioIdempotency() {
	rdna4aux::ActiveOutput out {};
	out.found = true;
	out.isDp = false;
	out.isHpo = false;
	out.dig = 2u;
	out.link = 2u;

	rdna4audio::EdidAudioCaps caps {};
	caps.audioSupported = true;
	caps.lpcmRateMask = 0x07u;  // 32/44.1/48 kHz
	caps.maxChannels = 2u;
	caps.speakerAlloc = 0x01u;

	const rdna4audio::AudioConfig cfg =
	    rdna4audio::resolveEffectiveAudioConfig(out, caps, nullptr);
	assert(cfg.sampleRateHz == 48000u && cfg.channels == 2u && cfg.endpoint == 2u);

	rdna4audio::LiveAudioKey live {
		/*active=*/true,
		/*azaliaProgrammed=*/true,
		/*isDp=*/false,
		/*isHpo=*/false,
		/*dig=*/2u,
		/*hpoStreamEnc=*/0u,
		/*endpoint=*/2u,
		/*sampleRateHz=*/48000u,
		/*channels=*/2u,
		/*bitsPerSample=*/16u,
		/*speakerAlloc=*/0x01u,
		/*dpLinkRateCode=*/0x1eu,
		/*pixelClockHz=*/594000000ULL,
	};

	// Identical live HDMI re-apply must match (avoid mid-stream HDMI A/V re-sync blank).
	assert(rdna4audio::liveAudioMatches(live, out, cfg, 594000000ULL, 0x1eu, true));
	assert(rdna4audio::liveAudioMatches(live, out, cfg, 594000000ULL, 0x1eu, false));

	// Rate, channel, pixelClock, endpoint, DIG, output type, or inactive state must force reprogram.
	rdna4audio::AudioConfig rateChanged = cfg;
	rateChanged.sampleRateHz = 44100u;
	assert(!rdna4audio::liveAudioMatches(live, out, rateChanged, 594000000ULL, 0x1eu, true));

	rdna4audio::AudioConfig chChanged = cfg;
	chChanged.channels = 6u;
	assert(!rdna4audio::liveAudioMatches(live, out, chChanged, 594000000ULL, 0x1eu, true));

	assert(!rdna4audio::liveAudioMatches(live, out, cfg, 297000000ULL, 0x1eu, true));

	rdna4aux::ActiveOutput otherDig = out;
	otherDig.dig = 1u;
	assert(!rdna4audio::liveAudioMatches(live, otherDig, cfg, 594000000ULL, 0x1eu, true));

	rdna4audio::LiveAudioKey noAzalia = live;
	noAzalia.azaliaProgrammed = false;
	assert(!rdna4audio::liveAudioMatches(noAzalia, out, cfg, 594000000ULL, 0x1eu, true));
	assert(rdna4audio::liveAudioMatches(noAzalia, out, cfg, 594000000ULL, 0x1eu, false));

	rdna4audio::LiveAudioKey inactive = live;
	inactive.active = false;
	assert(!rdna4audio::liveAudioMatches(inactive, out, cfg, 594000000ULL, 0x1eu, true));

	// DP link rate change must force DP audio M/N reprogram.
	rdna4aux::ActiveOutput dpOut = out;
	dpOut.isDp = true;
	rdna4audio::LiveAudioKey dpLive = live;
	dpLive.isDp = true;
	assert(rdna4audio::liveAudioMatches(dpLive, dpOut, cfg, 594000000ULL, 0x1eu, true));
	assert(!rdna4audio::liveAudioMatches(dpLive, dpOut, cfg, 594000000ULL, 0x14u, true));
}

void testMultiheadAudioEdidEndpointAndWallDto() {
	// Scenario: primary DP (DIG0/OTG0/EP0) has no audio SADs; secondary HDMI (DIG2/OTG2/EP2)
	// has CEA-861 LPCM SAD + speaker allocation + monitor name.
	uint8_t edidPrimaryNoAudio[128] {};
	edidPrimaryNoAudio[0] = 0x00u;
	for (uint32_t i = 1u; i <= 6u; ++i) edidPrimaryNoAudio[i] = 0xFFu;
	edidPrimaryNoAudio[7] = 0x00u;
	uint8_t sum0 = 0u;
	for (uint32_t i = 0u; i < 127u; ++i) sum0 = static_cast<uint8_t>(sum0 + edidPrimaryNoAudio[i]);
	edidPrimaryNoAudio[127] = static_cast<uint8_t>(0u - sum0);

	rdna4audio::EdidAudioCaps priCaps {};
	assert(rdna4audio::parseEdidAudioCaps(edidPrimaryNoAudio, sizeof(edidPrimaryNoAudio), &priCaps));
	assert(!priCaps.audioSupported && priCaps.maxChannels == 0u && priCaps.sadCount == 0u);

	// Secondary HDMI EDID: 128-byte base + 128-byte CEA-861 extension with 2ch 32/44.1/48/96 kHz SAD.
	uint8_t edidSecHdmi[256] {};
	memcpy(edidSecHdmi, edidPrimaryNoAudio, 128u);
	edidSecHdmi[126] = 1u; // 1 extension block
	// Monitor name descriptor at 0x36: "Mi Monitor"
	edidSecHdmi[0x36 + 3] = 0xFCu;
	const char *name = "Mi Monitor";
	memcpy(edidSecHdmi + 0x36 + 5, name, 10u);
	edidSecHdmi[0x36 + 5 + 10] = '\n';
	sum0 = 0u;
	for (uint32_t i = 0u; i < 127u; ++i) sum0 = static_cast<uint8_t>(sum0 + edidSecHdmi[i]);
	edidSecHdmi[127] = static_cast<uint8_t>(0u - sum0);

	uint8_t *cea = edidSecHdmi + 128u;
	cea[0] = 0x02u; // CEA-861 tag
	cea[1] = 0x03u; // rev 3
	cea[2] = 12u;   // DTD offset -> 8 bytes of data blocks at [4..11]
	cea[3] = 0x40u; // basic audio
	// Audio Data Block (tag 1, len 3): 2ch LPCM, 32/44.1/48/96 kHz, 16/20/24-bit
	cea[4] = static_cast<uint8_t>((1u << 5) | 3u);
	cea[5] = 0x09u; // format 1 (LPCM), 2ch (ch-1 = 1)
	cea[6] = 0x17u; // 32/44.1/48/96 kHz
	cea[7] = 0x07u; // 16/20/24-bit
	// Speaker Allocation Data Block (tag 4, len 3): FL/FR
	cea[8] = static_cast<uint8_t>((4u << 5) | 3u);
	cea[9] = 0x01u;
	cea[10] = 0x00u;
	cea[11] = 0x00u;
	uint8_t sum1 = 0u;
	for (uint32_t i = 0u; i < 127u; ++i) sum1 = static_cast<uint8_t>(sum1 + cea[i]);
	cea[127] = static_cast<uint8_t>(0u - sum1);

	rdna4audio::EdidAudioCaps secCaps {};
	assert(rdna4audio::parseEdidAudioCaps(edidSecHdmi, sizeof(edidSecHdmi), &secCaps));
	assert(secCaps.audioSupported && secCaps.maxChannels == 2u && secCaps.sadCount == 1u);
	assert((secCaps.lpcmRateMask & 0x17u) == 0x17u);
	assert(strcmp(secCaps.monitorName, "Mi Monitor") == 0);

	rdna4audio::EldPacket eld {};
	assert(rdna4audio::buildEld(secCaps, /*connType=*/0u, /*portId=*/2u, &eld));
	assert(eld.valid && eld.length >= 20u && eld.bytes[0] == 0x10u);

	// Program secondary HDMI on DIG2/OTG2/EP2 and verify EP0 stays untouched (presence=0)
	// while EP2 gets AUDIO_ENABLED=1 (presence=1) + HDMI ACR + InfoFrame.
	MockAudioRegs mock {};
	mock.azData[2][rdna4audio::kAzIxHotPlugCtrl] = rdna4audio::kAzHotPlugClockOnState;
	mock.seg1Regs[rdna4audio::kSeg1AudioDtoSource] = 0x10000010u; // previously DP DTO1

	rdna4aux::ActiveOutput secOut {};
	secOut.found = true;
	secOut.isDp = false;
	secOut.otg = 2u;
	secOut.dig = 2u;
	secOut.link = 2u;

	const rdna4audio::AudioHw hw {
		&mock, mockRdSeg1, mockWrSeg1, mockRdSeg2, mockWrSeg2,
		mockWrAzalia, 600000u
	};
	const auto secRes = rdna4audio::configureDisplayAudio(hw, secOut, secCaps, 594000000ULL, 0u);
	assert(secRes.ok && secRes.dig == 2u && secRes.endpoint == 2u);
	assert((mock.azData[2][rdna4audio::kAzIxHotPlugCtrl] & rdna4audio::kAzHotPlugAudioEnabled) != 0u);
	assert((mock.azData[0][rdna4audio::kAzIxHotPlugCtrl] & rdna4audio::kAzHotPlugAudioEnabled) == 0u);
	assert(rdna4audio::wallDtoMatches(hw, secOut, 594000000ULL));

	// Now bring up primary DP audio on DIG0/OTG0/EP0 simultaneously -> shared DCCG wall DTO switches to DTO1.
	rdna4aux::ActiveOutput priDpOut {};
	priDpOut.found = true;
	priDpOut.isDp = true;
	priDpOut.otg = 0u;
	priDpOut.dig = 0u;
	priDpOut.link = 0u;
	mock.azData[0][rdna4audio::kAzIxHotPlugCtrl] = rdna4audio::kAzHotPlugClockOnState;
	const auto priRes = rdna4audio::configureDisplayAudio(hw, priDpOut, secCaps, 1408000000ULL, 0x1eu);
	assert(priRes.ok && priRes.dig == 0u && priRes.endpoint == 0u);
	assert((mock.azData[0][rdna4audio::kAzIxHotPlugCtrl] & rdna4audio::kAzHotPlugAudioEnabled) != 0u);
	assert((mock.azData[2][rdna4audio::kAzIxHotPlugCtrl] & rdna4audio::kAzHotPlugAudioEnabled) != 0u);
	assert(rdna4audio::wallDtoMatches(hw, priDpOut, 1408000000ULL));
	// Secondary HDMI's wall DTO no longer matches because primary DP re-aimed shared DCCG_AUDIO_DTO_SOURCE!
	assert(!rdna4audio::wallDtoMatches(hw, secOut, 594000000ULL));

	// Re-aiming wall DTO for secondary HDMI restores wallDtoMatches(secOut) cleanly.
	assert(rdna4audio::programWallDto(hw, secOut, 594000000ULL));
	assert(rdna4audio::wallDtoMatches(hw, secOut, 594000000ULL));
	assert(!rdna4audio::wallDtoMatches(hw, priDpOut, 1408000000ULL));

	// Secondary HDMI teardown clears EP2 presence=0 while leaving primary DP EP0 untouched!
	assert(rdna4audio::disableDisplayAudio(hw, secOut, secRes.endpoint));
	assert((mock.azData[2][rdna4audio::kAzIxHotPlugCtrl] & rdna4audio::kAzHotPlugAudioEnabled) == 0u);
	assert((mock.azData[0][rdna4audio::kAzIxHotPlugCtrl] & rdna4audio::kAzHotPlugAudioEnabled) != 0u);
}

void testWallDtoFollowsRemainingDisplay() {
	MockAudioRegs mock {};
	const rdna4audio::AudioHw hw {
		&mock, mockRdSeg1, mockWrSeg1, mockRdSeg2, mockWrSeg2, mockWrAzalia, 600000u
	};
	rdna4aux::ActiveOutput dp {}, hdmiA {}, hdmiB {};
	dp.found = hdmiA.found = hdmiB.found = true;
	dp.isDp = true;
	hdmiA.otg = 1u;
	hdmiB.otg = 2u;
	int a = 0, b = 0, d = 0;

	rdna4audio::WallDtoClients c {};
	rdna4audio::wallDtoAdd(c, &d, dp, 1408000000ULL);
	rdna4audio::wallDtoAdd(c, &a, hdmiA, 148500000ULL);
	rdna4audio::wallDtoAdd(c, &b, hdmiB, 594000000ULL);
	assert(rdna4audio::programWallDto(hw, hdmiB, 594000000ULL));

	// Another display stops: the DTO keeps the display it follows.
	rdna4audio::wallDtoRemove(c, &d);
	assert(rdna4audio::wallDtoRetarget(hw, c));
	assert(rdna4audio::wallDtoMatches(hw, hdmiB, 594000000ULL));

	// The followed display stops: HDMI is preferred over DP.
	rdna4audio::wallDtoAdd(c, &d, dp, 1408000000ULL);
	rdna4audio::wallDtoRemove(c, &b);
	assert(rdna4audio::wallDtoRetarget(hw, c));
	assert(rdna4audio::wallDtoMatches(hw, hdmiA, 148500000ULL));

	rdna4audio::wallDtoRemove(c, &a);
	assert(rdna4audio::wallDtoRetarget(hw, c));
	assert(rdna4audio::wallDtoMatches(hw, dp, 1408000000ULL));

	// A mode change replaces the entry; the last display leaves the DTO alone.
	rdna4audio::wallDtoAdd(c, &d, dp, 594000000ULL);
	rdna4audio::wallDtoRemove(c, &d);
	assert(rdna4audio::wallDtoRetarget(hw, c));
	for (const auto &e : c.entries) assert(e.owner == nullptr);
}

void testHdmiY420AudioClockIsHalved() {
	MockAudioRegs mock {};
	const rdna4audio::AudioHw hw {
		&mock, mockRdSeg1, mockWrSeg1, mockRdSeg2, mockWrSeg2, mockWrAzalia, 600000u
	};
	rdna4aux::ActiveOutput out {};
	out.found = true;
	out.otg = 1u;
	const uint32_t fmtReg = rdna4hdmi420::kSeg2Optc0DataFmt + rdna4hdmi420::kSeg2OdmStride;
	assert(rdna4audio::liveAudioPixelClockHz(hw, out, 594000000ULL) == 594000000ULL);
	mock.regs[fmtReg] = 2u;
	assert(rdna4audio::liveAudioPixelClockHz(hw, out, 594000000ULL) == 297000000ULL);
	mock.regs[fmtReg] = 0xffffffffu;
	assert(rdna4audio::liveAudioPixelClockHz(hw, out, 594000000ULL) == 594000000ULL);
	mock.regs[fmtReg] = 2u;
	out.isDp = true;
	assert(rdna4audio::liveAudioPixelClockHz(hw, out, 594000000ULL) == 594000000ULL);
	out.isDp = false;
	out.isHpo = true;
	assert(rdna4audio::liveAudioPixelClockHz(hw, out, 594000000ULL) == 594000000ULL);
	out.isHpo = false;
	out.otg = 4u;
	mock.regs[rdna4hdmi420::kSeg2Optc0DataFmt + 4u * rdna4hdmi420::kSeg2OdmStride] = 2u;
	assert(rdna4audio::liveAudioPixelClockHz(hw, out, 594000000ULL) == 594000000ULL);
	out.otg = 0xffffffffu;
	assert(rdna4audio::liveAudioPixelClockHz(hw, out, 594000000ULL) == 594000000ULL);
}

void testHdmiFrlTeardownSkipsUnclockedDio() {
	// Case 1: Explicit out.isHpo = true on HDMI 2.1 FRL must skip DIO HDMI/AFMT registers
	// and still clear Azalia HPD presence.
	{
		MockAudioRegs mock {};
		rdna4aux::ActiveOutput frlOut {};
		frlOut.found = true;
		frlOut.isDp = false;
		frlOut.isHpo = true;
		frlOut.otg = 2u;
		frlOut.dig = 2u;
		frlOut.link = 2u;

		const uint32_t db = frlOut.dig * rdna4audio::kSeg2DigStride;
		const uint32_t sentinelInfo = 0x00000011u;
		const uint32_t sentinelAcr  = 0x80001000u;
		const uint32_t sentinelAfmt = 0x00010001u;
		mock.regs[rdna4audio::kSeg2Dig0HdmiInfoCtrl0 + db] = sentinelInfo;
		mock.regs[rdna4audio::kSeg2Dig0HdmiAcrPktCtrl + db] = sentinelAcr;
		mock.regs[rdna4audio::kSeg2Afmt0PktCtrl + db] = sentinelAfmt;
		mock.azData[2][rdna4audio::kAzIxHotPlugCtrl] = rdna4audio::kAzHotPlugAudioEnabled;

		const rdna4audio::AudioHw hw {
			&mock, mockRdSeg1, mockWrSeg1, mockRdSeg2, mockWrSeg2, mockWrAzalia, 600000u
		};
		assert(rdna4audio::disableDisplayAudio(hw, frlOut, 2u));
		assert(mock.regs[rdna4audio::kSeg2Dig0HdmiInfoCtrl0 + db] == sentinelInfo);
		assert(mock.regs[rdna4audio::kSeg2Dig0HdmiAcrPktCtrl + db] == sentinelAcr);
		assert(mock.regs[rdna4audio::kSeg2Afmt0PktCtrl + db] == sentinelAfmt);
		assert(mock.azData[2][rdna4audio::kAzIxHotPlugCtrl] == 0u);
	}

	// Case 2: Secondary HDMI FRL where ActiveOutput did not set isHpo, but live PHY_MUX
	// selects HDMI FRL (1) and DIO FE SYMCLK bit 4 is off -> must also skip DIO HDMI/AFMT writes.
	{
		MockAudioRegs mock {};
		rdna4aux::ActiveOutput secFrlOut {};
		secFrlOut.found = true;
		secFrlOut.isDp = false;
		secFrlOut.isHpo = false;
		secFrlOut.otg = 1u;
		secFrlOut.dig = 1u;
		secFrlOut.link = 1u;

		const uint32_t db = secFrlOut.dig * rdna4audio::kSeg2DigStride;
		const uint32_t sentinelInfo = 0x00000011u;
		const uint32_t sentinelAcr  = 0x80001000u;
		const uint32_t sentinelAfmt = 0x00010001u;
		mock.regs[rdna4audio::kSeg2Dig0HdmiInfoCtrl0 + db] = sentinelInfo;
		mock.regs[rdna4audio::kSeg2Dig0HdmiAcrPktCtrl + db] = sentinelAcr;
		mock.regs[rdna4audio::kSeg2Afmt0PktCtrl + db] = sentinelAfmt;
		mock.regs[0x179au + secFrlOut.link * 0x0003u] = 1u; // PHY_MUX -> HDMI_FRL
		mock.seg1Regs[rdna4modeset::kSeg1SymClkAClkEn + secFrlOut.dig] = 0u; // DIO FE clock off
		mock.azData[1][rdna4audio::kAzIxHotPlugCtrl] = rdna4audio::kAzHotPlugAudioEnabled;

		const rdna4audio::AudioHw hw {
			&mock, mockRdSeg1, mockWrSeg1, mockRdSeg2, mockWrSeg2, mockWrAzalia, 600000u
		};
		assert(rdna4audio::disableDisplayAudio(hw, secFrlOut, 1u));
		assert(mock.regs[rdna4audio::kSeg2Dig0HdmiInfoCtrl0 + db] == sentinelInfo);
		assert(mock.regs[rdna4audio::kSeg2Dig0HdmiAcrPktCtrl + db] == sentinelAcr);
		assert(mock.regs[rdna4audio::kSeg2Afmt0PktCtrl + db] == sentinelAfmt);
		assert(mock.azData[1][rdna4audio::kAzIxHotPlugCtrl] == 0u);
	}
}

}  // namespace

int main() {
	testBootArgGate();
	testMalformedEdidFailClosed();
	testEdidParsingAndEldBuilder();
	testHdmiAcrAndDpMnIntegerAccuracy();
	testPacketsAndIec60958();
	testAzaliaAllowlistBoundaries();
	testHardwareProgramAndTeardownMatrix();
	testAudioRateCacheAndReplay();
	testLiveAudioIdempotency();
	testMultiheadAudioEdidEndpointAndWallDto();
	testWallDtoFollowsRemainingDisplay();
	testHdmiY420AudioClockIsHalved();
	testHdmiFrlTeardownSkipsUnclockedDio();
	printf("dcn_audio_test: ALL PASS\n");
	return 0;
}
